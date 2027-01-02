#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <boost/capy/cond.hpp>
#include <boost/capy/ex/await_context.hpp>
#include <boost/capy/io/any_stream.hpp>
#include <boost/capy/io/write.hpp>
#include <boost/corosio/timeout.hpp>
#include <boost/corosio/tls_context.hpp>

#include "simple_http/client/config.h"
#include "simple_http/client/detail/client_observation.h"
#include "simple_http/client/detail/h2_protocol.h"
#include "simple_http/client/errors.h"
#include "simple_http/client/stream.h"
#include "simple_http/core/async_types.h"
#include "simple_http/core/base64.h"
#include "simple_http/core/ip.h"
#include "simple_http/core/openssl_init.h"
#include "simple_http/core/url_parse.h"
#include "simple_http/encoding/content_encoding.h"
#include "simple_http/sse/stream.h"
#include "simple_http/websocket/websocket.h"

namespace simple_http::detail {

// One Accept-Encoding value: gzip by default (Go's transport), or the caller's
// explicit list canonicalised the way the decoder later compares it. Coding
// names are case-insensitive, so "GZIP" is advertised as "gzip"; unsupported
// codings are dropped rather than advertised and then passed through raw.
inline std::string accept_encoding_value(const ClientConfig &config) {
    if (config.accept_encodings.empty()) {
        return "gzip";
    }
    std::vector<std::string> canonical;
    for (const auto &coding : config.accept_encodings) {
        const auto parsed = parse_content_coding(coding);
        std::string name;
        if (parsed == ContentCoding::Gzip) {
            name = "gzip";
        } else if (parsed == ContentCoding::Brotli) {
            name = "br";
        } else {
            continue;
        }
        if (std::find(canonical.begin(), canonical.end(), name) == canonical.end()) {
            canonical.push_back(std::move(name));
        }
    }
    if (canonical.empty()) {
        return {};
    }
    std::string out;
    for (const auto &coding : canonical) {
        if (!out.empty()) {
            out += ", ";
        }
        out += coding;
    }
    return out;
}

// Decodes a gzip/br response body the client asked for. Unknown or chained
// codings are left alone (the caller sees the raw bytes), matching Go's
// transport: it only decodes what it negotiated.
inline Error decode_response_body(ClientResponse &response, Method method, std::size_t max_body_bytes) {
    if (method == Method::Head || response.status == 204 || response.status == 304 ||
        (response.status >= 100 && response.status < 200)) {
        return {};
    }
    if (response.headers.count(field::content_encoding) != 1) {
        return {};
    }
    const auto encoding = response.headers.get(field::content_encoding);
    if (!encoding.has_value()) {
        return {};
    }
    const auto coding = parse_content_coding(*encoding);
    if (coding != ContentCoding::Gzip && coding != ContentCoding::Brotli) {
        return {};
    }
    auto decoder = make_decoder(coding == ContentCoding::Gzip ? kEncodingGzip : kEncodingBrotli);
    if (!decoder) {
        return {};
    }
    // The wire body was already bounded by max_body_bytes, but compression
    // ratios are unbounded: a small gzip stream can expand to gigabytes. Bound
    // the decoded bytes as well (0 = no extra limit, the library-wide meaning).
    const std::size_t cap = max_body_bytes == 0 ? std::numeric_limits<std::size_t>::max() : max_body_bytes;
    auto bounded = decoder->write_bounded(response.body, cap);
    std::string out = std::move(bounded.data);
    if (!bounded.limit_exceeded) {
        auto tail = decoder->finish_bounded(cap - out.size());
        out += tail.data;
        bounded.limit_exceeded = tail.limit_exceeded;
    }
    // Keep the representation consistent even on a truncated/corrupt stream:
    // the body is the decoded prefix and the wire encoding fields no longer
    // describe it.
    response.body = std::move(out);
    response.uncompressed = true;
    response.headers.erase(field::content_encoding);
    response.headers.erase(field::content_length);
    if (bounded.limit_exceeded) {
        return make_error_code(std::errc::message_size);
    }
    if (decoder->failed()) {
        return make_error_code(std::errc::protocol_error);
    }
    return {};
}

inline Error configure_client_tls(corosio::tls_context &tls, const ClientConfig &config) {
    if (auto ec =
            tls.set_verify_mode(config.verify_peer ? corosio::tls_verify_mode::peer : corosio::tls_verify_mode::none)) {
        return ec;
    }
    if (!config.ca_file.empty()) {
        // A configured bundle that cannot be read is a configuration error, not
        // "fall back to the system roots": silently doing the latter widens what
        // the caller asked to trust.
        std::ifstream input(config.ca_file, std::ios::binary);
        if (!input) {
            return make_error_code(std::errc::no_such_file_or_directory);
        }
        const std::string ca((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
        if (ca.empty()) {
            return make_error_code(std::errc::invalid_argument);
        }
        if (auto ec = tls.add_certificate_authority(ca)) {
            return ec;
        }
    } else if (config.verify_peer) {
        // The corosio default context loads no trust anchors; without this every
        // public HTTPS connection would fail verification.
        if (auto ec = tls.set_default_verify_paths()) {
            return ec;
        }
    }
    if (!config.certificate_chain_file.empty()) {
        if (auto ec = tls.use_certificate_chain_file(config.certificate_chain_file)) {
            return ec;
        }
    }
    if (!config.private_key_file.empty()) {
        if (auto ec = tls.use_private_key_file(config.private_key_file, corosio::tls_file_format::pem)) {
            return ec;
        }
    }
    return Error{};
}

// Whether `url` bypasses the configured proxy, following Go's httpproxy
// matchers: CIDR, IP, domain suffix, *.domain and host:port; "*" bypasses all.
inline bool no_proxy_is_ip(std::string_view host) { return is_ip_literal(host); }

inline bool no_proxy_ip_equal(std::string_view entry, std::string_view host) {
    in_addr a4{};
    in_addr b4{};
    if (inet_pton_view(AF_INET, entry, &a4) && inet_pton_view(AF_INET, host, &b4)) {
        return a4.s_addr == b4.s_addr;
    }
    in6_addr a6{};
    in6_addr b6{};
    return inet_pton_view(AF_INET6, entry, &a6) && inet_pton_view(AF_INET6, host, &b6) &&
           std::memcmp(&a6, &b6, sizeof(a6)) == 0;
}

inline bool no_proxy_cidr_match(std::string_view cidr, std::string_view host) {
    if (cidr.find('/') == std::string_view::npos) {
        return false;
    }
    const auto ip = parse_ip(host);
    return ip && cidr_contains(cidr, host, *ip);
}

// Go's httpproxy matchers: CIDR and IP entries only match IP-literal hosts;
// domain entries match the host and its subdomains (a leading '.' or '*.'
// restricts them to subdomains); an optional :port narrows the match.
inline bool proxy_bypassed(const ClientConfig &config, const ParsedUrl &url) {
    if (config.proxy.kind == ProxyKind::None) {
        return true;
    }
    if (config.no_proxy.empty()) {
        return false;
    }
    const std::string host = ascii_lower_copy(url.host);
    const std::string port = std::to_string(url.port);
    const bool host_is_ip = no_proxy_is_ip(host);
    for (const auto &raw : config.no_proxy) {
        const std::string entry = ascii_lower_copy(trim_ows(raw));
        if (entry.empty()) {
            continue;
        }
        if (entry == "*") {
            return true;
        }
        if (entry.find('/') != std::string::npos) {
            if (host_is_ip && no_proxy_cidr_match(entry, host)) {
                return true;
            }
            continue;
        }
        const auto [entry_host, entry_port] = split_host_port(entry);
        if (entry_host.empty() || (!entry_port.empty() && entry_port != port)) {
            continue;
        }
        if (no_proxy_is_ip(entry_host)) {
            if (host_is_ip && no_proxy_ip_equal(entry_host, host)) {
                return true;
            }
            continue;
        }
        if (host_is_ip) {
            continue;
        }
        std::string_view domain = entry_host;
        if (domain.starts_with("*.")) {
            domain.remove_prefix(1);
        }
        const bool match_host = !domain.starts_with(".");
        const std::string suffix = domain.starts_with(".") ? std::string(domain) : "." + std::string(domain);
        if (host.size() >= suffix.size() && host.compare(host.size() - suffix.size(), suffix.size(), suffix) == 0) {
            return true;
        }
        if (match_host && host == suffix.substr(1)) {
            return true;
        }
    }
    return false;
}

// RFC 3986 §5.2.4.
inline void pop_last_segment(std::string &path) {
    const auto slash = path.rfind('/');
    path.erase(slash == std::string::npos ? 0 : slash);
}

inline std::string remove_dot_segments(std::string_view input) {
    std::string out;
    while (!input.empty()) {
        if (input.starts_with("../")) {
            input.remove_prefix(3);
        } else if (input.starts_with("./")) {
            input.remove_prefix(2);
        } else if (input.starts_with("/./")) {
            input.remove_prefix(2);
        } else if (input == "/.") {
            input = "/";
        } else if (input.starts_with("/../")) {
            input.remove_prefix(3);
            pop_last_segment(out);
        } else if (input == "/..") {
            input = "/";
            pop_last_segment(out);
        } else if (input == "." || input == "..") {
            input = {};
        } else {
            const auto end = input.find('/', input.front() == '/' ? 1 : 0);
            out.append(input.substr(0, end));
            input.remove_prefix(end == std::string_view::npos ? input.size() : end);
        }
    }
    return out;
}

inline bool has_uri_scheme(std::string_view reference) noexcept {
    const auto is_alpha = [](char c) noexcept { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'); };
    if (reference.empty() || !is_alpha(reference.front())) {
        return false;
    }
    for (std::size_t i = 1; i < reference.size(); ++i) {
        const char c = reference[i];
        if (c == ':') {
            return true;
        }
        if (!is_alpha(c) && (c < '0' || c > '9') && c != '+' && c != '-' && c != '.') {
            return false;
        }
    }
    return false;
}

// Normalizes the path component of a hierarchical reference while keeping its
// query string verbatim.
inline std::string normalize_reference_path(std::string_view prefix, std::string_view rest) {
    std::string_view path = rest;
    std::string_view query;
    if (const auto question = rest.find('?'); question != std::string_view::npos) {
        path = rest.substr(0, question);
        query = rest.substr(question);
    }
    std::string out;
    out.reserve(prefix.size() + path.size() + query.size());
    out.append(prefix);
    out += remove_dot_segments(path);
    out.append(query);
    return out;
}

// Resolves a Location reference against the request URL (RFC 3986 §5.2.2).
inline std::string resolve_redirect_location(const ParsedUrl &base, std::string_view reference) {
    if (const auto fragment = reference.find('#'); fragment != std::string_view::npos) {
        reference = reference.substr(0, fragment);
    }
    if (has_uri_scheme(reference)) {
        const auto scheme_end = reference.find("://");
        if (scheme_end == std::string_view::npos) {
            return std::string(reference);
        }
        const auto split = reference.find_first_of("/?", scheme_end + 3);
        if (split == std::string_view::npos) {
            return std::string(reference);
        }
        return normalize_reference_path(reference.substr(0, split), reference.substr(split));
    }
    if (reference.starts_with("//")) {
        const auto split = reference.find_first_of("/?", 2);
        if (split == std::string_view::npos) {
            return base.scheme + ":" + std::string(reference);
        }
        std::string prefix = base.scheme + ":";
        prefix.append(reference.substr(0, split));
        return normalize_reference_path(prefix, reference.substr(split));
    }

    std::string_view base_path = base.path_query;
    std::string_view base_query;
    if (const auto query = base_path.find('?'); query != std::string_view::npos) {
        base_query = base_path.substr(query);
        base_path = base_path.substr(0, query);
    }
    std::string_view ref_path = reference;
    std::string_view ref_query;
    if (const auto query = ref_path.find('?'); query != std::string_view::npos) {
        ref_query = ref_path.substr(query);
        ref_path = ref_path.substr(0, query);
    }

    std::string path;
    if (reference.empty()) {
        path = std::string(base_path);
        ref_query = base_query;
    } else if (reference.starts_with("?")) {
        path = std::string(base_path);
    } else if (ref_path.starts_with("/")) {
        path = remove_dot_segments(ref_path);
    } else {
        std::string merged;
        if (base_path.empty()) {
            merged = "/" + std::string(ref_path);
        } else {
            const auto slash = base_path.rfind('/');
            merged.assign(base_path.substr(0, slash == std::string_view::npos ? 0 : slash + 1));
            merged += ref_path;
        }
        path = remove_dot_segments(merged);
    }
    std::string out = base.scheme + "://" + base.authority + path;
    out += ref_query;
    return out;
}

template <ByteStream Stream> capy::task<Result<std::string>> proxy_read_exact(Stream &stream, std::size_t size) {
    std::string out(size, '\0');
    std::size_t have = 0;
    while (have < size) {
        auto [ec, n] = co_await stream.read_some(capy::mutable_buffer(out.data() + have, size - have));
        if (ec) {
            co_return Result<std::string>{ec, {}};
        }
        if (n == 0) {
            co_return Result<std::string>{make_error_code(std::errc::connection_reset), {}};
        }
        have += n;
    }
    co_return Result<std::string>{Error{}, std::move(out)};
}

// HTTP CONNECT tunnel (RFC 9110 §9.3.6). The proxy answers with a complete
// response head and then becomes a byte pipe; anything after the head is
// already the upstream's bytes.
// Preserve cancellation so a connect budget reports a timeout, not a proxy
// failure.
inline Error proxy_failure(Error ec) {
    return ec == capy::cond::canceled ? ec : make_client_error(ClientErrc::proxy_error);
}

template <ByteStream Stream> capy::task<Error> proxy_write_all(Stream &stream, std::string_view bytes) {
    co_return co_await stream_write_all(stream, bytes);
}

inline std::string join_host_port(std::string_view host, std::uint16_t port) {
    std::string out;
    if (host.find(':') != std::string_view::npos) {
        out.reserve(host.size() + 9);
        out.push_back('[');
        out.append(host);
        out.push_back(']');
    } else {
        out.reserve(host.size() + 7);
        out.append(host);
    }
    out.push_back(':');
    out.append(std::to_string(port));
    return out;
}

inline std::string authority_with_port(const ParsedUrl &url) { return join_host_port(url.host, url.port); }

template <ByteStream Stream>
capy::task<Error> http_connect_tunnel(Stream &stream, std::string_view authority, const ProxyConfig &proxy) {
    std::string request = "CONNECT ";
    request += authority;
    request += " HTTP/1.1\r\nhost: ";
    request += authority;
    request += "\r\n";
    if (!proxy.username.empty()) {
        request += "proxy-authorization: Basic ";
        request += base64_encode(proxy.username + ":" + proxy.password);
        request += "\r\n";
    }
    request += "\r\n";
    if (const auto ec = co_await proxy_write_all(stream, request)) {
        co_return proxy_failure(ec);
    }
    std::string head;
    // Read the CONNECT response head one byte at a time: anything after
    // CRLFCRLF already belongs to the tunnel (for example an h2c server's
    // SETTINGS coalesced with the proxy's 200), and the generic stream has no
    // pushback buffer to return an over-read.
    std::size_t head_match = 0;
    while (head_match < 4) {
        if (head.size() >= 16 * 1024) {
            co_return make_client_error(ClientErrc::proxy_error);
        }
        char byte = 0;
        auto [ec, n] = co_await stream.read_some(capy::mutable_buffer(&byte, 1));
        if (ec) {
            co_return proxy_failure(ec);
        }
        if (n == 0) {
            co_return make_client_error(ClientErrc::proxy_error);
        }
        head.push_back(byte);
        static constexpr std::string_view kHeadEnd = "\r\n\r\n";
        if (byte == kHeadEnd[head_match]) {
            ++head_match;
        } else {
            head_match = byte == '\r' ? 1 : 0;
        }
    }
    const auto line_end = head.find("\r\n");
    const std::string_view status_line{head.data(), line_end == std::string::npos ? head.size() : line_end};
    // "HTTP/1.1 200 ..." -> status 200.
    const auto space = status_line.find(' ');
    const auto status = space == std::string_view::npos ? std::nullopt : parse_int(status_line.substr(space + 1, 3));
    if (!status.has_value() || *status < 200 || *status >= 300) {
        co_return make_client_error(ClientErrc::proxy_error);
    }
    co_return Error{};
}

// SOCKS5 CONNECT (RFC 1928), no authentication and username/password (RFC
// 1929) only when the proxy offers it.
template <ByteStream Stream>
capy::task<Error> socks5_tunnel(Stream &stream, const ParsedUrl &url, const ProxyConfig &proxy) {
    // RFC 1928/1929 lengths are one byte.
    constexpr std::size_t kMaxSocksLength = 255;
    if (url.host.size() > kMaxSocksLength || proxy.username.size() > kMaxSocksLength ||
        proxy.password.size() > kMaxSocksLength) {
        co_return make_client_error(ClientErrc::proxy_error);
    }
    const bool with_auth = !proxy.username.empty();
    std::string greeting;
    greeting.push_back(0x05);
    if (with_auth) {
        greeting.push_back(0x02);
        greeting.push_back(0x00);
        greeting.push_back(0x02);
    } else {
        greeting.push_back(0x01);
        greeting.push_back(0x00);
    }
    if (const auto ec = co_await proxy_write_all(stream, greeting)) {
        co_return proxy_failure(ec);
    }
    auto [method_ec, method] = co_await proxy_read_exact(stream, 2);
    if (method_ec) {
        co_return proxy_failure(method_ec);
    }
    if (method.size() != 2 || static_cast<unsigned char>(method[0]) != 0x05) {
        co_return make_client_error(ClientErrc::proxy_error);
    }
    const auto chosen = static_cast<unsigned char>(method[1]);
    if (chosen == 0x02) {
        if (!with_auth) {
            co_return make_client_error(ClientErrc::proxy_error);
        }
        std::string auth;
        auth.push_back(0x01);
        auth.push_back(static_cast<char>(proxy.username.size()));
        auth += proxy.username;
        auth.push_back(static_cast<char>(proxy.password.size()));
        auth += proxy.password;
        if (const auto ec = co_await proxy_write_all(stream, auth)) {
            co_return proxy_failure(ec);
        }
        auto [auth_ec, reply] = co_await proxy_read_exact(stream, 2);
        if (auth_ec) {
            co_return proxy_failure(auth_ec);
        }
        if (reply.size() != 2 || static_cast<unsigned char>(reply[0]) != 0x01 ||
            static_cast<unsigned char>(reply[1]) != 0x00) {
            co_return make_client_error(ClientErrc::proxy_error);
        }
    } else if (chosen != 0x00) {
        co_return make_client_error(ClientErrc::proxy_error);
    }

    std::string request;
    request.push_back(0x05);
    request.push_back(0x01); // CONNECT
    request.push_back(0x00); // reserved
    in_addr v4{};
    in6_addr v6{};
    if (::inet_pton(AF_INET, url.host.c_str(), &v4) == 1) {
        request.push_back(0x01);
        request.append(reinterpret_cast<const char *>(&v4), 4);
    } else if (::inet_pton(AF_INET6, url.host.c_str(), &v6) == 1) {
        request.push_back(0x04);
        request.append(reinterpret_cast<const char *>(&v6), 16);
    } else {
        request.push_back(0x03);
        request.push_back(static_cast<char>(url.host.size()));
        request += url.host;
    }
    request.push_back(static_cast<char>((url.port >> 8) & 0xFF));
    request.push_back(static_cast<char>(url.port & 0xFF));
    if (const auto ec = co_await proxy_write_all(stream, request)) {
        co_return proxy_failure(ec);
    }
    auto [reply_ec, reply] = co_await proxy_read_exact(stream, 4);
    if (reply_ec) {
        co_return proxy_failure(reply_ec);
    }
    if (reply.size() != 4 || static_cast<unsigned char>(reply[0]) != 0x05 ||
        static_cast<unsigned char>(reply[1]) != 0x00) {
        co_return make_client_error(ClientErrc::proxy_error);
    }
    const auto atyp = static_cast<unsigned char>(reply[3]);
    std::size_t address_len = 0;
    if (atyp == 0x01) {
        address_len = 4;
    } else if (atyp == 0x04) {
        address_len = 16;
    } else if (atyp == 0x03) {
        auto [len_ec, len] = co_await proxy_read_exact(stream, 1);
        if (len_ec) {
            co_return proxy_failure(len_ec);
        }
        if (len.size() != 1) {
            co_return make_client_error(ClientErrc::proxy_error);
        }
        address_len = static_cast<unsigned char>(len[0]);
    } else {
        co_return make_client_error(ClientErrc::proxy_error);
    }
    auto [skip_ec, skipped] = co_await proxy_read_exact(stream, address_len + 2);
    if (skip_ec) {
        co_return proxy_failure(skip_ec);
    }
    if (skipped.size() != address_len + 2) {
        co_return make_client_error(ClientErrc::proxy_error);
    }
    co_return Error{};
}

// RFC 6455 §4.1: the server may select at most one of the client's offered
// subprotocols. A missing response field means "none selected"; a field with
// an unoffered/multiple token or more than one field line is a handshake error.
inline Error websocket_response_subprotocol(const Headers &offer, const Headers &response, std::string &selected) {
    selected.clear();
    const auto values = response.get_all(field::sec_websocket_protocol);
    if (values.empty()) {
        return Error{};
    }
    if (values.size() != 1) {
        return make_error_code(std::errc::protocol_error);
    }
    const std::string_view token = trim_ows(values.front());
    if (token.empty() || !is_http_token(token)) {
        return make_error_code(std::errc::protocol_error);
    }
    bool offered = false;
    offer.for_each(field::sec_websocket_protocol, [&](std::string_view value) {
        std::size_t pos = 0;
        while (pos <= value.size()) {
            const std::size_t comma = value.find(',', pos);
            const std::string_view item =
                trim_ows(value.substr(pos, comma == std::string_view::npos ? std::string_view::npos : comma - pos));
            if (item == token) {
                offered = true;
            }
            if (comma == std::string_view::npos) {
                break;
            }
            pos = comma + 1;
        }
    });
    if (!offered) {
        return make_error_code(std::errc::protocol_error);
    }
    selected.assign(token);
    return Error{};
}

// Keeps a cancellable concrete stream alive across capy::any_stream type
// erasure so WebSocket::cancel() can wake a parked frame read/write.
template <typename Stream> class SharedWebSocketStream {
  public:
    explicit SharedWebSocketStream(std::shared_ptr<Stream> stream) : m_stream(std::move(stream)) {}

    template <typename Buffers>
    auto read_some(Buffers buffers) -> decltype(std::declval<Stream &>().read_some(std::move(buffers))) {
        return m_stream->read_some(std::move(buffers));
    }
    template <typename Buffers>
    auto write_some(Buffers buffers) -> decltype(std::declval<Stream &>().write_some(std::move(buffers))) {
        return m_stream->write_some(std::move(buffers));
    }

  private:
    std::shared_ptr<Stream> m_stream;
};

template <ByteStream Stream>
capy::task<Result<std::unique_ptr<WebSocket>>>
websocket_handshake(Stream stream, const ParsedUrl &url, WebSocketOptions options, Headers headers,
                    std::size_t max_header_bytes = 64 * 1024, std::chrono::milliseconds handshake_timeout = {},
                    std::shared_ptr<ClientObservation> observation = nullptr) {
    // The budget starts after dial/TLS, mirroring gorilla's Dialer.
    const detail::Deadline handshake_deadline = detail::deadline_after(handshake_timeout);

    std::array<unsigned char, 16> nonce{};
    simple_http::detail::ensure_openssl_initialized();
    if (RAND_bytes(nonce.data(), static_cast<int>(nonce.size())) != 1) {
        co_return Result<std::unique_ptr<WebSocket>>{make_error_code(std::errc::io_error), nullptr};
    }
    const std::string key = base64_encode(std::string_view{reinterpret_cast<const char *>(nonce.data()), nonce.size()});

    std::string request;
    request.reserve(256);
    request += "GET ";
    request += url.path_query;
    request += " HTTP/1.1\r\nhost: ";
    request += url.authority;
    request += "\r\nupgrade: websocket\r\nconnection: Upgrade\r\nsec-websocket-key: ";
    request += key;
    request += "\r\nsec-websocket-version: 13\r\n";
    if (options.deflate.enabled) {
        // Gorilla's offer: both no-context-takeover modes.
        request += "sec-websocket-extensions: permessage-deflate; server_no_context_takeover; "
                   "client_no_context_takeover\r\n";
    }
    const auto skip = [](std::string_view name) {
        return is_hop_by_hop_field(name) || name == field::host || name == field::upgrade ||
               name == field::connection || name == field::sec_websocket_key || name == field::sec_websocket_version ||
               name == field::sec_websocket_extensions;
    };
    if (!append_serialized_headers(request, headers, skip)) {
        co_return Result<std::unique_ptr<WebSocket>>{make_error_code(std::errc::invalid_argument), nullptr};
    }
    request += "\r\n";
    if (handshake_deadline.has_value()) {
        if (std::chrono::steady_clock::now() >= *handshake_deadline) {
            co_return Result<std::unique_ptr<WebSocket>>{make_client_error(ClientErrc::websocket_handshake_timeout),
                                                         nullptr};
        }
        auto [ec, written] = co_await corosio::timeout(
            capy::write(stream, capy::const_buffer(request.data(), request.size())), *handshake_deadline);
        (void)written;
        if (ec == capy::cond::timeout) {
            co_return Result<std::unique_ptr<WebSocket>>{make_client_error(ClientErrc::websocket_handshake_timeout),
                                                         nullptr};
        }
        if (ec) {
            co_return Result<std::unique_ptr<WebSocket>>{ec, nullptr};
        }
    } else if (const auto write_ec = co_await stream_write_all(stream, request)) {
        co_return Result<std::unique_ptr<WebSocket>>{write_ec, nullptr};
    }
    if (observation) {
        observation->note_wrote_headers();
        observation->note_wrote_request(Error{});
    }

    auto head_timeout = std::chrono::milliseconds{0};
    if (handshake_deadline.has_value()) {
        if (std::chrono::steady_clock::now() >= *handshake_deadline) {
            co_return Result<std::unique_ptr<WebSocket>>{make_client_error(ClientErrc::websocket_handshake_timeout),
                                                         nullptr};
        }
        head_timeout = remaining_budget(handshake_deadline);
    }
    h1::H1ResponseParser parser;
    const H1HeadReadOptions head_options{.max_header_bytes = max_header_bytes,
                                         .head_timeout = head_timeout,
                                         .skip_informational = true,
                                         .reset_on_read_error = true,
                                         .observation = observation};
    if (const auto head_ec = co_await read_h1_response_head(stream, parser, head_options)) {
        if (handshake_deadline.has_value() && head_ec == make_client_error(ClientErrc::response_head_timeout)) {
            co_return Result<std::unique_ptr<WebSocket>>{make_client_error(ClientErrc::websocket_handshake_timeout),
                                                         nullptr};
        }
        co_return Result<std::unique_ptr<WebSocket>>{head_ec, nullptr};
    }
    if (observation) {
        observation->note_response_head(parser.head().status, parser.head().version, parser.head().headers);
    }
    if (parser.head().status != 101) {
        co_return Result<std::unique_ptr<WebSocket>>{make_error_code(std::errc::protocol_error), nullptr};
    }
    const auto accept = parser.head().headers.get(field::sec_websocket_accept);
    const auto expected_accept = websocket_accept_key(key);
    if (!accept.has_value() || !expected_accept.has_value() || *accept != *expected_accept) {
        co_return Result<std::unique_ptr<WebSocket>>{make_error_code(std::errc::protocol_error), nullptr};
    }
    bool connection_upgrade = false;
    parser.head().headers.for_each(field::connection, [&connection_upgrade](std::string_view value) {
        connection_upgrade = connection_upgrade || value_has_token(value, "upgrade");
    });
    bool upgrade_websocket = false;
    parser.head().headers.for_each(field::upgrade, [&upgrade_websocket](std::string_view value) {
        upgrade_websocket = upgrade_websocket || value_has_token(value, "websocket");
    });
    if (!connection_upgrade || !upgrade_websocket) {
        // RFC 6455 §4.1: a 101 without these tokens is not a WebSocket upgrade.
        co_return Result<std::unique_ptr<WebSocket>>{make_error_code(std::errc::protocol_error), nullptr};
    }

    {
        const auto negotiation =
            detail::websocket_client_deflate_negotiation_headers(parser.head().headers, options.deflate.enabled);
        if (negotiation == WebSocketDeflateClientNegotiation::invalid) {
            co_return Result<std::unique_ptr<WebSocket>>{make_error_code(std::errc::protocol_error), nullptr};
        }
        if (negotiation == WebSocketDeflateClientNegotiation::accepted) {
            // The class names fields from the server's view: server_* drives
            // our encoder, client_* our decoder. Both modes were negotiated.
            options.deflate.enabled = true;
            options.deflate.server_no_context_takeover = true;
            options.deflate.client_no_context_takeover = true;
        } else {
            options.deflate.enabled = false;
        }
    }

    std::string selected_protocol;
    if (const auto sub_ec = websocket_response_subprotocol(headers, parser.head().headers, selected_protocol)) {
        co_return Result<std::unique_ptr<WebSocket>>{sub_ec, nullptr};
    }

    std::string initial(parser.remainder());
    options.expect_masked = false;
    options.mask_frames = true;
    std::function<void()> cancel_transport;
    auto owned = [&]() -> capy::any_stream {
        using S = std::decay_t<Stream>;
        if constexpr (requires(S &stream_ref) { stream_ref.cancel(); }) {
            auto shared = std::make_shared<S>(std::move(stream));
            cancel_transport = [shared]() noexcept { shared->cancel(); };
            return capy::any_stream(SharedWebSocketStream<S>{std::move(shared)});
        } else {
            return capy::any_stream(std::move(stream));
        }
    }();
    co_return Result<std::unique_ptr<WebSocket>>{
        Error{}, std::make_unique<WebSocket>(std::move(owned), options, std::move(initial),
                                             std::move(selected_protocol), std::move(cancel_transport))};
}

template <ByteStream Stream>
capy::task<Result<std::unique_ptr<SseStream>>>
sse_handshake(Stream stream, const ParsedUrl &url, SseOptions options, std::size_t max_header_bytes = 64 * 1024,
              std::string_view absolute_target = {}, std::string_view proxy_authorization = {},
              std::chrono::milliseconds head_timeout = {}, std::shared_ptr<H1StreamLease> lease = nullptr,
              std::shared_ptr<ClientObservation> observation = nullptr, bool head_timeout_is_request_cap = false) {
    std::string host{url.authority};
    if (const auto explicit_host = options.headers.get(field::host); explicit_host.has_value()) {
        if (!valid_request_authority(*explicit_host)) {
            co_return Result<std::unique_ptr<SseStream>>{make_error_code(std::errc::invalid_argument), nullptr};
        }
        if (!explicit_host->empty()) {
            host.assign(*explicit_host);
        }
    }
    std::string request;
    request.reserve(256);
    request += "GET ";
    request += absolute_target.empty() ? url.path_query : absolute_target;
    request += " HTTP/1.1\r\nhost: ";
    request += host;
    request += "\r\naccept: text/event-stream\r\ncache-control: no-cache\r\n";
    if (!options.last_event_id.empty()) {
        if (contains_invalid_field_value(options.last_event_id)) {
            co_return Result<std::unique_ptr<SseStream>>{make_error_code(std::errc::invalid_argument), nullptr};
        }
        request += "last-event-id: ";
        request += options.last_event_id;
        request += "\r\n";
    }
    const auto skip = [](std::string_view name) {
        return is_hop_by_hop_field(name) || name == field::host || name == field::accept ||
               name == field::cache_control || name == "last-event-id";
    };
    if (!append_serialized_headers(request, options.headers, skip)) {
        co_return Result<std::unique_ptr<SseStream>>{make_error_code(std::errc::invalid_argument), nullptr};
    }
    if (!proxy_authorization.empty()) {
        request += "proxy-authorization: ";
        request += proxy_authorization;
        request += "\r\n";
    }
    request += "\r\n";
    // One absolute budget covers the head and body, like http.Client.Timeout.
    // Start it before the request write so a peer that stops reading cannot
    // park the handshake (the timer only covers the read side).
    const detail::Deadline request_deadline =
        options.deadline.has_value()
            ? options.deadline
            : (options.request_timeout.count() > 0 ? detail::deadline_after(options.request_timeout)
                                                   : detail::Deadline{});
    if (request_deadline.has_value()) {
        if (remaining_budget(request_deadline).count() <= 0) {
            co_return Result<std::unique_ptr<SseStream>>{make_error_code(std::errc::timed_out), nullptr};
        }
        auto [ec, written] = co_await corosio::timeout(
            capy::write(stream, capy::const_buffer(request.data(), request.size())), *request_deadline);
        (void)written;
        if (ec == capy::cond::timeout) {
            co_return Result<std::unique_ptr<SseStream>>{make_error_code(std::errc::timed_out), nullptr};
        }
        if (ec) {
            co_return Result<std::unique_ptr<SseStream>>{ec, nullptr};
        }
    } else if (const auto write_ec = co_await stream_write_all(stream, request)) {
        co_return Result<std::unique_ptr<SseStream>>{write_ec, nullptr};
    }
    if (observation) {
        observation->note_wrote_headers();
        observation->note_wrote_request(Error{});
    }

    h1::H1ResponseParser parser;
    auto effective_head_timeout = head_timeout;
    bool head_limited_by_request = false;
    if (request_deadline.has_value()) {
        const auto left = remaining_budget(request_deadline);
        if (left.count() <= 0) {
            co_return Result<std::unique_ptr<SseStream>>{make_error_code(std::errc::timed_out), nullptr};
        }
        if (effective_head_timeout.count() <= 0 || left < effective_head_timeout) {
            effective_head_timeout = left;
            head_limited_by_request = true;
        }
    }
    const H1HeadReadOptions head_options{.max_header_bytes = max_header_bytes,
                                         .head_timeout = effective_head_timeout,
                                         .skip_informational = true,
                                         .reset_on_read_error = true,
                                         .observation = observation};
    if (const auto head_ec = co_await read_h1_response_head(stream, parser, head_options)) {
        // The whole-request budget, not ResponseHeaderTimeout, produced this.
        if (head_ec == make_client_error(ClientErrc::response_head_timeout) &&
            (head_limited_by_request || head_timeout_is_request_cap)) {
            co_return Result<std::unique_ptr<SseStream>>{make_error_code(std::errc::timed_out), nullptr};
        }
        co_return Result<std::unique_ptr<SseStream>>{head_ec, nullptr};
    }
    const auto &head = parser.head();
    if (observation) {
        observation->note_response_head(head.status, head.version, head.headers);
    }
    if (head.status != 200) {
        co_return Result<std::unique_ptr<SseStream>>{make_error_code(std::errc::protocol_error), nullptr};
    }
    const auto content_type = head.headers.get(field::content_type);
    if (options.require_event_stream) {
        const std::string_view media_type =
            content_type.has_value() ? trim_ows(content_type->substr(0, content_type->find(';'))) : std::string_view{};
        if (!iequals_ci(media_type, "text/event-stream")) {
            co_return Result<std::unique_ptr<SseStream>>{make_error_code(std::errc::protocol_error), nullptr};
        }
    }

    SseStream::Mode mode = SseStream::Mode::eof;
    std::uint64_t length = 0;
    const auto cl = head.headers.get(field::content_length);
    if (head.version == Version::Http11 && head.headers.contains(field::transfer_encoding)) {
        const auto te = head.headers.get(field::transfer_encoding);
        if (head.headers.count(field::transfer_encoding) != 1 || cl.has_value() || !te.has_value() ||
            !transfer_encoding_is_chunked(*te)) {
            co_return Result<std::unique_ptr<SseStream>>{make_error_code(std::errc::protocol_error), nullptr};
        }
        mode = SseStream::Mode::chunked;
    } else if (cl.has_value()) {
        if (head.headers.count(field::content_length) != 1) {
            co_return Result<std::unique_ptr<SseStream>>{make_error_code(std::errc::protocol_error), nullptr};
        }
        std::uint64_t parsed = 0;
        const auto [ptr, ec] = std::from_chars(cl->data(), cl->data() + cl->size(), parsed);
        if (ec != std::errc{} || ptr != cl->data() + cl->size()) {
            co_return Result<std::unique_ptr<SseStream>>{make_error_code(std::errc::protocol_error), nullptr};
        }
        mode = SseStream::Mode::length;
        length = parsed;
    }

    Headers headers = head.headers;
    std::string initial(parser.remainder());
    auto owned = ClientByteStream(std::move(stream));
    // Carry the remaining part of the entry-time budget into the body instead
    // of restarting a fresh request_timeout after the head.
    auto body_budget = options.request_timeout;
    if (request_deadline.has_value()) {
        const auto left = remaining_budget(request_deadline);
        if (left.count() <= 0) {
            co_return Result<std::unique_ptr<SseStream>>{make_error_code(std::errc::timed_out), nullptr};
        }
        body_budget = left;
    }
    const bool connection_close = header_has_token(head.headers, field::connection, "close");
    const bool connection_keep_alive = header_has_token(head.headers, field::connection, "keep-alive");
    const bool response_keep_alive = head.version == Version::Http11 ? !connection_close : connection_keep_alive;
    co_return Result<std::unique_ptr<SseStream>>{
        Error{}, std::make_unique<SseStream>(std::move(owned), mode, length, head.status, std::move(headers),
                                             std::move(initial), body_budget, std::move(lease), response_keep_alive,
                                             std::move(observation), request_deadline)};
}

// Set-Cookie field name (the first "name=value" pair), or empty when malformed.
inline std::string set_cookie_field_name(std::string_view header) {
    const std::size_t semi = header.find(';');
    const std::string_view first = trim_ows(header.substr(0, semi));
    const std::size_t eq = first.find('=');
    if (eq == std::string_view::npos) {
        return {};
    }
    const std::string_view name = trim_ows(first.substr(0, eq));
    return is_http_token(name) ? std::string{name} : std::string{};
}

// Removes a caller-supplied Cookie header entry by name after a redirect
// response sets the same cookie (Go net/http issue 17494).
inline void erase_manual_cookie(std::string &cookie_header, std::string_view name) {
    std::string out;
    std::size_t pos = 0;
    for (;;) {
        const std::size_t semi = cookie_header.find(';', pos);
        const std::string_view cookie_view{cookie_header};
        const std::string_view item =
            trim_ows(cookie_view.substr(pos, semi == std::string::npos ? std::string::npos : semi - pos));
        if (!item.empty()) {
            const std::size_t eq = item.find('=');
            const std::string_view item_name = trim_ows(item.substr(0, eq));
            if (item_name != name) {
                if (!out.empty()) {
                    out += "; ";
                }
                out.append(item);
            }
        }
        if (semi == std::string::npos) {
            break;
        }
        pos = semi + 1;
    }
    cookie_header = std::move(out);
}

} // namespace simple_http::detail

// Coroutine-native C++ client driver for the client differential.
//
// Mirrors test/diff/client/cpp/driver.cpp but uses the `next` coroutine Client.
// The Python runner starts one reference server and builds one Go probe per
// group; both probes read the same case files and the runner compares their
// JSONL observations.
//
// Groups are separate binaries built from this file (DIFF_GROUP_* defines), the
// same scheme the Asio driver uses.
//
//   DIFF_GROUP_BASIC   methods / query / headers / auth / HEAD / versions
//   DIFF_GROUP_BODY    multipart / file upload / Expect / trailers / SSE / limits
//   DIFF_GROUP_POLICY  redirects / compression / cookies / timeouts / proxies
//   DIFF_GROUP_WS      WebSocket text/binary/large
//   DIFF_GROUP_H3      declarative cases over QUIC (TLS, ALPN h3)

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <boost/capy/cond.hpp>
#include <glaze/glaze.hpp>
#include <simple_http.h>
#include <simple_http/client/errors.h>
#include <simple_http/core/url_encoding.h>

namespace http = simple_http;
namespace capy = boost::capy;
namespace corosio = boost::corosio;

namespace diff_client {

struct HeaderKV {
    std::string name;
    std::string value;
};

struct BodyPart {
    std::string name;
    std::string filename;
    std::string content_type;
    std::string data;
};

struct BodySpec {
    std::string kind;
    std::string value;
    std::size_t size{};
    std::vector<BodyPart> parts;
};

struct RetrySpec {
    int max_retries{};
    std::vector<int> retry_statuses;
};

struct ClientSpec {
    std::string version{"h1"};
    int max_redirects{};
    std::optional<bool> auto_decompress;
    std::vector<std::string> accept_encodings;
    int request_timeout_ms{};
    int tls_handshake_timeout_ms{};
    std::size_t max_body_bytes{};
    bool cookie_jar{};
    std::optional<RetrySpec> retry;
    std::optional<bool> tls_verify;
    std::string ca_file;
    std::string cert_chain_file;
    std::string private_key_file;
};

struct RequestSpec {
    std::string method{"GET"};
    std::string path{"/"};
    std::vector<HeaderKV> headers;
    std::vector<HeaderKV> query;
    std::optional<BodySpec> body;
};

struct ExpectSpec {
    int status{};
    std::vector<int> status_in;
    std::string body_mode{"exact"};
    std::vector<std::string> compare_headers;
    std::vector<std::string> ignore_headers;
    bool compare_version{};
    bool compare_framing{};
    bool capture_trailers{};
};

struct TestCase {
    std::string id;
    std::string mode{"compare"};
    ClientSpec client;
    RequestSpec request;
    std::string probe_method;
    std::string probe_path;
    ExpectSpec expect;
};

} // namespace diff_client

namespace {

using diff_client::TestCase;

constexpr std::string_view kBoundary = "DIFFBOUNDARY";

// ---------------------------------------------------------------------------
// observation / JSON output (same shape as the Asio driver)
// ---------------------------------------------------------------------------

struct Observation {
    std::string case_id;
    std::string target{"cpp"};
    std::string mode;
    std::optional<int> status;
    std::string version;
    std::map<std::string, std::vector<std::string>> headers;
    std::string body;
    std::string body_encoding;
    std::string framing;
    std::optional<std::string> error;
    std::map<std::string, std::string> notes;
};

void json_escape(std::string &out, std::string_view text) {
    out.push_back('"');
    for (const unsigned char c : text) {
        switch (c) {
        case '"':
            out += "\\\"";
            break;
        case '\\':
            out += "\\\\";
            break;
        case '\n':
            out += "\\n";
            break;
        case '\r':
            out += "\\r";
            break;
        case '\t':
            out += "\\t";
            break;
        default:
            if (c < 0x20) {
                constexpr std::string_view hex = "0123456789abcdef";
                out += "\\u00";
                out.push_back(hex[c >> 4]);
                out.push_back(hex[c & 0xF]);
            } else {
                out.push_back(static_cast<char>(c));
            }
        }
    }
    out.push_back('"');
}

std::string quote(std::string_view text) {
    std::string out;
    json_escape(out, text);
    return out;
}

std::string headers_json(const std::map<std::string, std::vector<std::string>> &headers) {
    std::string out = "{";
    bool first = true;
    for (const auto &[name, values] : headers) {
        if (!first) {
            out.push_back(',');
        }
        first = false;
        out += quote(name);
        out.push_back(':');
        out.push_back('[');
        for (std::size_t i = 0; i < values.size(); ++i) {
            if (i != 0) {
                out.push_back(',');
            }
            out += quote(values[i]);
        }
        out.push_back(']');
    }
    out.push_back('}');
    return out;
}

std::string to_json(const Observation &o) {
    std::string out = "{";
    out += "\"case\":" + quote(o.case_id);
    out += ",\"target\":" + quote(o.target);
    if (!o.mode.empty()) {
        out += ",\"mode\":" + quote(o.mode);
    }
    if (o.status) {
        out += ",\"status\":" + std::to_string(*o.status);
    }
    out += ",\"version\":" + quote(o.version);
    out += ",\"headers\":" + headers_json(o.headers);
    out += ",\"body\":" + quote(o.body);
    out += ",\"body_encoding\":" + quote(o.body_encoding);
    if (!o.framing.empty()) {
        out += ",\"framing\":" + quote(o.framing);
    }
    if (o.error) {
        out += ",\"error\":" + quote(*o.error);
    }
    if (!o.notes.empty()) {
        out += ",\"notes\":{";
        bool first = true;
        for (const auto &[name, value] : o.notes) {
            if (!first) {
                out.push_back(',');
            }
            first = false;
            out += quote(name) + ":" + quote(value);
        }
        out.push_back('}');
    }
    out.push_back('}');
    return out;
}

void emit(Observation obs) {
    std::cout << to_json(obs) << '\n';
    std::cout.flush();
}

// ---------------------------------------------------------------------------
// helpers
// ---------------------------------------------------------------------------

bool valid_utf8(std::string_view text) {
    std::size_t i = 0;
    while (i < text.size()) {
        const auto c = static_cast<unsigned char>(text[i]);
        std::size_t extra = 0;
        if (c < 0x80) {
            ++i;
            continue;
        } else if ((c & 0xE0) == 0xC0) {
            extra = 1;
        } else if ((c & 0xF0) == 0xE0) {
            extra = 2;
        } else if ((c & 0xF8) == 0xF0) {
            extra = 3;
        } else {
            return false;
        }
        if (i + extra >= text.size()) {
            return false;
        }
        for (std::size_t j = 1; j <= extra; ++j) {
            if ((static_cast<unsigned char>(text[i + j]) & 0xC0) != 0x80) {
                return false;
            }
        }
        i += extra + 1;
    }
    return true;
}

void set_body(Observation &obs, std::string body) {
    if (valid_utf8(body)) {
        obs.body = std::move(body);
        obs.body_encoding = "utf8";
    } else {
        obs.body = http::base64_encode(body);
        obs.body_encoding = "base64";
    }
}

// The coroutine client reports standard/capy errors plus its own client
// category. Map them onto the stable slugs the Go probe uses.
std::string classify(std::error_code ec) {
    if (!ec) {
        return {};
    }
    if (ec.category() == http::client_category()) {
        switch (static_cast<http::ClientErrc>(ec.value())) {
        case http::ClientErrc::too_many_redirects:
            return "too_many_redirects";
        case http::ClientErrc::expectation_failed:
            return "expectation_failed";
        case http::ClientErrc::response_head_timeout:
            return "response_head_timeout";
        case http::ClientErrc::body_idle_timeout:
            return "body_idle_timeout";
        case http::ClientErrc::proxy_error:
            return "proxy_error";
        case http::ClientErrc::bad_url:
            return "bad_url";
        case http::ClientErrc::zero_rtt_rejected:
            return "zero_rtt_rejected";
        }
    }
    if (ec == std::errc::invalid_argument) {
        return "bad_url";
    }
    if (ec == std::errc::protocol_error) {
        return "protocol_error";
    }
    if (ec == std::errc::message_size) {
        return "body_too_large";
    }
    if (ec == std::errc::host_unreachable || ec == std::errc::connection_refused) {
        return "connect";
    }
    if (ec == capy::cond::timeout || ec == std::errc::timed_out) {
        return "timeout";
    }
    if (ec == std::errc::connection_reset || ec == std::errc::broken_pipe) {
        return "connection_reset";
    }
    return "other";
}

std::string framing(const std::map<std::string, std::vector<std::string>> &headers) {
    if (auto it = headers.find("transfer-encoding"); it != headers.end()) {
        for (const auto &value : it->second) {
            if (value.find("chunked") != std::string::npos) {
                return "chunked";
            }
        }
    }
    if (headers.contains("content-length")) {
        return "content-length";
    }
    return "none";
}

http::Method method_for(std::string_view name) {
    const auto method = http::method_from_string(name);
    return method == http::Method::Unknown ? http::Method::Get : method;
}

struct Endpoint {
    std::string base;
    http::HttpVersionPolicy policy{http::HttpVersionPolicy::Http11};
    bool tls{};
};

Endpoint endpoint_for(std::string_view version) {
    using http::HttpVersionPolicy;
    if (version == "h2") {
        return {"https://127.0.0.1:7811", HttpVersionPolicy::Http2, true};
    }
    if (version == "tls") {
        return {"https://127.0.0.1:7811", HttpVersionPolicy::Http11, true};
    }
    if (version == "silent-tls") {
        return {"https://127.0.0.1:7818", HttpVersionPolicy::Http11, true};
    }
    if (version == "h2c-raw") {
        return {"http://127.0.0.1:7819", HttpVersionPolicy::Http2, false};
    }
    if (version == "h2c") {
        return {"http://127.0.0.1:7812", HttpVersionPolicy::Http2, false};
    }
    if (version == "h2c-upgrade") {
        return {"http://127.0.0.1:7812", HttpVersionPolicy::Http2Upgrade, false};
    }
    if (version == "h2c-upgrade-fallback") {
        return {"http://127.0.0.1:7810", HttpVersionPolicy::Http2Upgrade, false};
    }
    if (version == "h3") {
        return {"https://127.0.0.1:7813", HttpVersionPolicy::Http3, true};
    }
    if (version == "mtls") {
        return {"https://127.0.0.1:7814", HttpVersionPolicy::Http11, true};
    }
    return {"http://127.0.0.1:7810", HttpVersionPolicy::Http11, false};
}

std::string append_query(std::string path, const std::vector<diff_client::HeaderKV> &query) {
    if (query.empty()) {
        return path;
    }
    path += path.find('?') == std::string::npos ? '?' : '&';
    bool first = true;
    for (const auto &pair : query) {
        if (!first) {
            path.push_back('&');
        }
        first = false;
        path += http::query_escape(pair.name);
        path.push_back('=');
        path += http::query_escape(pair.value);
    }
    return path;
}

http::ClientConfig make_config(const diff_client::ClientSpec &spec) {
    const auto endpoint = endpoint_for(spec.version);
    http::ClientConfig cfg;
    cfg.default_version = endpoint.policy;
    cfg.max_redirects = std::max(0, spec.max_redirects);
    cfg.auto_decompress = spec.auto_decompress.value_or(true);
    if (!spec.accept_encodings.empty()) {
        cfg.accept_encodings = spec.accept_encodings;
    }
    cfg.cookies = spec.cookie_jar;
    if (spec.retry) {
        cfg.max_retries = std::max(0, spec.retry->max_retries);
        cfg.retry_statuses = spec.retry->retry_statuses;
        cfg.retry_initial_backoff = std::chrono::milliseconds{1};
    }
    if (spec.tls_handshake_timeout_ms > 0) {
        cfg.tls_handshake_timeout = std::chrono::milliseconds{spec.tls_handshake_timeout_ms};
    }
    if (spec.request_timeout_ms > 0) {
        cfg.request_timeout = std::chrono::milliseconds{spec.request_timeout_ms};
    }
    if (endpoint.tls) {
        const bool verify = spec.tls_verify.value_or(false);
        cfg.verify_peer = verify;
        if (!spec.ca_file.empty()) {
            cfg.ca_file = spec.ca_file;
        }
        cfg.certificate_chain_file = spec.cert_chain_file;
        cfg.private_key_file = spec.private_key_file;
    }
    if (spec.max_body_bytes != 0) {
        cfg.max_body_bytes = spec.max_body_bytes;
    }
    return cfg;
}

Observation base_observation(const TestCase &c) {
    Observation obs;
    obs.case_id = c.id;
    obs.mode = c.mode;
    return obs;
}

Observation observe(const http::ClientResponse &response) {
    Observation obs;
    obs.status = response.status;
    obs.version = std::string{http::to_string(response.version)};
    for (const auto &[name, value] : response.headers) {
        obs.headers[name].push_back(value);
    }
    obs.framing = framing(obs.headers);
    set_body(obs, response.body);
    return obs;
}

Observation observe_head(const http::StreamHead &head) {
    Observation obs;
    obs.status = head.status;
    obs.version = std::string{http::to_string(head.version)};
    for (const auto &[name, value] : head.headers) {
        obs.headers[name].push_back(value);
    }
    obs.framing = framing(obs.headers);
    return obs;
}

// The exact multipart/form-data encoding Go's multipart.Writer produces for
// the case model: field parts carry only Content-Disposition, file parts add
// their Content-Type.
std::string build_multipart(const diff_client::BodySpec &spec) {
    std::string out;
    for (const auto &part : spec.parts) {
        out += "--";
        out += kBoundary;
        out += "\r\nContent-Disposition: form-data; name=\"";
        out += part.name;
        out += "\"";
        if (!part.filename.empty()) {
            out += "; filename=\"";
            out += part.filename;
            out += "\"";
        }
        out += "\r\n";
        if (!part.content_type.empty()) {
            out += "Content-Type: ";
            out += part.content_type;
            out += "\r\n";
        }
        out += "\r\n";
        out += part.data;
        out += "\r\n";
    }
    out += "--";
    out += kBoundary;
    out += "--\r\n";
    return out;
}

std::string multipart_content_type() { return "multipart/form-data; boundary=" + std::string(kBoundary); }

// ---------------------------------------------------------------------------
// declarative cases (basic + policy)
// ---------------------------------------------------------------------------

capy::task<Observation> run_stream_trailers(corosio::io_context &ioc, const TestCase &c, std::string url) {
    Observation obs = base_observation(c);
    http::Client client{ioc, make_config(c.client)};
    http::StreamOptions options;
    options.method = method_for(c.request.method);
    // open_stream selects its protocol from the options, not ClientConfig.
    options.version = endpoint_for(c.client.version).policy;
    bool has_user_agent = false;
    for (const auto &header : c.request.headers) {
        options.headers.add(header.name, header.value);
        has_user_agent = has_user_agent || http::iequals_ci(header.name, "user-agent");
    }
    if (!has_user_agent) {
        options.headers.add("user-agent", "diff-probe");
    }
    auto [open_ec, stream] = co_await client.open_stream(url, std::move(options));
    if (open_ec || !stream) {
        obs.error = classify(open_ec ? open_ec : std::make_error_code(std::errc::connection_reset));
        co_return obs;
    }
    (void)co_await stream->finish();
    if (auto ec = co_await stream->read_head()) {
        obs.error = classify(ec);
        co_return obs;
    }
    obs = observe_head(stream->head());
    obs.case_id = c.id;
    obs.mode = c.mode;
    auto [body_ec, body] = co_await stream->read_all();
    if (body_ec) {
        obs.error = classify(body_ec);
        co_return obs;
    }
    set_body(obs, std::move(body));
    for (const auto &[name, value] : stream->trailers()) {
        obs.notes["trailer." + name] = value;
    }
    co_return obs;
}

capy::task<Observation> run_case(corosio::io_context &ioc, const TestCase &c) {
    const auto endpoint = endpoint_for(c.client.version);
    const std::string url = endpoint.base + append_query(c.request.path, c.request.query);

    if (c.expect.capture_trailers) {
        co_return co_await run_stream_trailers(ioc, c, url);
    }

    Observation obs = base_observation(c);
    http::Client client{ioc, make_config(c.client)};

    auto builder = client.request(method_for(c.request.method), url);
    bool has_content_type = false;
    bool has_user_agent = false;
    for (const auto &header : c.request.headers) {
        builder.header(header.name, header.value);
        has_content_type = has_content_type || http::iequals_ci(header.name, "content-type");
        has_user_agent = has_user_agent || http::iequals_ci(header.name, "user-agent");
    }
    if (!has_user_agent) {
        builder.header("user-agent", "diff-probe");
    }
    if (c.request.body && c.request.body->kind == "multipart") {
        builder.body(build_multipart(*c.request.body));
        if (!has_content_type) {
            builder.content_type(multipart_content_type());
        }
    } else if (c.request.body && c.request.body->kind == "repeat") {
        const std::string unit = c.request.body->value.empty() ? std::string(1, 'x') : c.request.body->value;
        std::string repeated;
        repeated.reserve(c.request.body->size);
        while (repeated.size() < c.request.body->size) {
            repeated += unit;
        }
        repeated.resize(c.request.body->size);
        builder.body(std::move(repeated));
    } else if (c.request.body && c.request.body->kind != "none") {
        builder.body(c.request.body->value);
        if (c.request.body->kind == "json" && !has_content_type) {
            builder.content_type(http::mime::app_json);
        }
    }
    auto [ec, response] = co_await builder.send();
    if (ec) {
        // net/http hands back resp together with a Body.Read error; a zero
        // status means the head never arrived, so only a parsed head is
        // reported.
        if (response.status != 0) {
            obs = observe(response);
        }
        obs.error = classify(ec);
        obs.case_id = c.id;
        obs.mode = c.mode;
        co_return obs;
    }
    obs = observe(response);
    obs.case_id = c.id;
    obs.mode = c.mode;
    if (!c.probe_path.empty()) {
        auto probe = client.request(method_for(c.probe_method), endpoint.base + c.probe_path);
        probe.header("user-agent", "diff-probe");
        auto [probe_ec, probe_response] = co_await probe.send();
        obs.notes["probe.error"] = probe_ec ? classify(probe_ec) : "";
        obs.notes["probe.status"] = std::to_string(probe_response.status);
        obs.notes["probe.body"] = probe_response.body;
    }
    co_return obs;
}

capy::task<> run_declarative(corosio::io_context &ioc, const std::string &path) {
    std::ifstream input{path, std::ios::binary};
    if (!input) {
        std::cerr << "cannot open cases file: " << path << '\n';
        co_return;
    }
    const std::string text{std::istreambuf_iterator<char>{input}, std::istreambuf_iterator<char>{}};
    auto parsed = glz::read_json<std::vector<TestCase>>(text);
    if (!parsed) {
        std::cerr << "cannot parse cases file: " << path << '\n';
        co_return;
    }
    for (const auto &c : *parsed) {
        if (c.mode == "go-only") {
            continue;
        }
        auto obs = co_await run_case(ioc, c);
        if (c.mode == "cpp-only" && !obs.error && c.expect.status != 0 && obs.status != c.expect.status) {
            obs.error = "assert_failed";
        }
        emit(std::move(obs));
    }
}

// ---------------------------------------------------------------------------
// body group
// ---------------------------------------------------------------------------

capy::task<Observation> body_request(corosio::io_context &ioc, std::string url, http::StreamOptions options,
                                     std::string_view payload, bool trailers) {
    Observation obs;
    http::ClientConfig cfg;
    cfg.default_version = http::HttpVersionPolicy::Http11;
    http::Client client{ioc, cfg};
    auto [open_ec, stream] = co_await client.open_stream(std::move(url), std::move(options));
    if (open_ec || !stream) {
        obs.error = classify(open_ec ? open_ec : std::make_error_code(std::errc::connection_reset));
        co_return obs;
    }
    bool expect_rejected = false;
    if (!payload.empty()) {
        if (auto ec = co_await stream->write(payload)) {
            if (http::is_client_error(ec, http::ClientErrc::expectation_failed)) {
                expect_rejected = true;
            } else {
                obs.error = classify(ec);
                co_return obs;
            }
        }
    }
    if (trailers) {
        http::Headers fields;
        fields.add("x-check", "yes");
        (void)co_await stream->finish_trailers(std::move(fields));
    } else {
        auto ec = co_await stream->finish();
        const bool refused_after_expect = expect_rejected && ec == std::errc::operation_not_permitted;
        if (ec && !http::is_client_error(ec, http::ClientErrc::expectation_failed) && !refused_after_expect) {
            obs.error = classify(ec);
            co_return obs;
        }
    }
    if (auto ec = co_await stream->read_head()) {
        obs.error = classify(ec);
        co_return obs;
    }
    obs = observe_head(stream->head());
    auto [body_ec, body] = co_await stream->read_all();
    if (body_ec) {
        obs.error = classify(body_ec);
        co_return obs;
    }
    set_body(obs, std::move(body));
    for (const auto &[name, value] : stream->trailers()) {
        obs.notes["trailer." + name] = value;
    }
    co_return obs;
}

capy::task<> run_body_group(corosio::io_context &ioc) {
    const std::string base = "http://127.0.0.1:7810";

    // 1. Streaming multipart: field + in-memory file part.
    {
        Observation obs;
        obs.case_id = "body.streaming_multipart";
        http::ClientConfig cfg;
        cfg.default_version = http::HttpVersionPolicy::Http11;
        http::Client client{ioc, cfg};
        http::MultipartStreamOptions writer_options;
        writer_options.spec.method = http::Method::Post;
        writer_options.spec.headers.add("user-agent", "diff-probe");
        writer_options.boundary = std::string{kBoundary};
        auto [open_ec, writer] =
            co_await http::MultipartStreamWriter::open(client, base + "/multipart", std::move(writer_options));
        if (open_ec || !writer) {
            obs.error = classify(open_ec ? open_ec : std::make_error_code(std::errc::connection_reset));
        } else if (auto ec = co_await writer->field("title", "hello")) {
            obs.error = classify(ec);
        } else if (auto ec = co_await writer->file_data("upload", "notes.txt", "text/plain", "file data")) {
            obs.error = classify(ec);
        } else if (auto ec = co_await writer->finish()) {
            obs.error = classify(ec);
        } else {
            auto *stream = writer->stream();
            if (auto ec = co_await stream->read_head()) {
                obs.error = classify(ec);
            } else {
                obs = observe_head(stream->head());
                obs.case_id = "body.streaming_multipart";
                auto [body_ec, body] = co_await stream->read_all();
                if (body_ec) {
                    obs.error = classify(body_ec);
                } else {
                    set_body(obs, std::move(body));
                }
            }
        }
        emit(std::move(obs));
    }

    // 2. Raw file-body upload (200000 deterministic bytes, chunked).
    {
        std::string payload(200000, 'a');
        for (std::size_t i = 0; i < payload.size(); ++i) {
            payload[i] = static_cast<char>('a' + (i % 26));
        }
        http::StreamOptions options;
        options.method = http::Method::Put;
        options.headers.add("user-agent", "diff-probe");
        auto obs = co_await body_request(ioc, base + "/echo", std::move(options), payload, false);
        obs.case_id = "body.file_upload";
        emit(std::move(obs));
    }

    // 2b. Large h2 upload: exceeds the default 65535-byte flow-control window.
    {
        http::ClientConfig cfg;
        cfg.default_version = http::HttpVersionPolicy::Http2;
        cfg.auto_decompress = false;
        http::Client client{ioc, cfg};
        std::string payload(200000, 'a');
        for (std::size_t i = 0; i < payload.size(); ++i) {
            payload[i] = static_cast<char>('a' + (i % 26));
        }
        auto [ec, response] = co_await client.post("http://127.0.0.1:7812/echo")
                                  .header("user-agent", "diff-probe")
                                  .body(std::move(payload))
                                  .send();
        Observation obs;
        if (ec) {
            obs.error = classify(ec);
        } else {
            obs = observe(response);
        }
        obs.case_id = "body.h2_large_upload";
        emit(std::move(obs));
    }

    // 2c. Large h2c upload through open_stream (dedicated h2 stream).
    {
        Observation obs;
        obs.case_id = "body.streaming_h2_upload";
        http::ClientConfig cfg;
        cfg.auto_decompress = false;
        http::Client client{ioc, cfg};
        std::string payload(200000, 'a');
        for (std::size_t i = 0; i < payload.size(); ++i) {
            payload[i] = static_cast<char>('a' + (i % 26));
        }
        http::StreamOptions options;
        options.method = http::Method::Post;
        options.version = http::HttpVersionPolicy::Http2;
        options.headers.add("user-agent", "diff-probe");
        auto [open_ec, stream] = co_await client.open_stream("http://127.0.0.1:7812/echo", std::move(options));
        if (open_ec || !stream) {
            obs.error = classify(open_ec ? open_ec : std::make_error_code(std::errc::connection_reset));
        } else if (auto ec = co_await stream->write(payload)) {
            obs.error = classify(ec);
        } else if (auto ec = co_await stream->finish()) {
            obs.error = classify(ec);
        } else if (auto ec = co_await stream->read_head()) {
            obs.error = classify(ec);
        } else {
            obs = observe_head(stream->head());
            obs.case_id = "body.streaming_h2_upload";
            auto [body_ec, body] = co_await stream->read_all();
            if (body_ec) {
                obs.error = classify(body_ec);
            } else {
                set_body(obs, std::move(body));
            }
        }
        emit(std::move(obs));
    }

    // 3. Expect: 100-continue accepted.
    {
        http::StreamOptions options;
        options.method = http::Method::Post;
        options.auto_expect_continue = true;
        options.headers.add("user-agent", "diff-probe");
        auto obs = co_await body_request(ioc, base + "/expect-ok", std::move(options), "hello!", false);
        obs.case_id = "body.expect_ok";
        emit(std::move(obs));
    }

    // 4. Expect rejected by a final response.
    {
        http::StreamOptions options;
        options.method = http::Method::Post;
        options.auto_expect_continue = true;
        options.headers.add("user-agent", "diff-probe");
        auto obs = co_await body_request(ioc, base + "/expect-reject", std::move(options), "body", false);
        obs.case_id = "body.expect_reject";
        emit(std::move(obs));
    }

    // 5. Request trailers.
    {
        http::StreamOptions options;
        options.method = http::Method::Post;
        options.headers.add("trailer", "x-check");
        options.headers.add("user-agent", "diff-probe");
        auto obs = co_await body_request(ioc, base + "/request-trailer", std::move(options), "body", true);
        obs.case_id = "body.request_trailers";
        emit(std::move(obs));
    }

    // 6. Response trailers.
    {
        http::StreamOptions options;
        options.headers.add("user-agent", "diff-probe");
        auto obs = co_await body_request(ioc, base + "/trailers", std::move(options), {}, false);
        obs.case_id = "body.response_trailers";
        emit(std::move(obs));
    }

    // 7. SSE.
    for (const bool resume : {false, true}) {
        Observation obs;
        obs.case_id = resume ? "body.sse_resume" : "body.sse";
        http::ClientConfig cfg;
        cfg.default_version = http::HttpVersionPolicy::Http11;
        http::Client client{ioc, cfg};
        http::SseOptions options;
        options.headers.add("user-agent", "diff-probe");
        if (resume) {
            options.last_event_id = "2";
        }
        auto [open_ec, sse] = co_await client.open_sse(base + (resume ? "/sse-resume" : "/sse"), std::move(options));
        if (open_ec || !sse) {
            obs.error = classify(open_ec ? open_ec : std::make_error_code(std::errc::connection_reset));
        } else {
            std::string data;
            for (;;) {
                auto [read_ec, event] = co_await sse->read();
                if (read_ec) {
                    obs.error = classify(read_ec);
                    break;
                }
                if (!event) {
                    break;
                }
                if (!data.empty()) {
                    data.push_back('|');
                }
                std::string value = event->data;
                while (!value.empty() && value.back() == '\n') {
                    value.pop_back();
                }
                data += value;
            }
            if (!obs.error) {
                obs.status = sse->status();
                set_body(obs, std::move(data));
            }
        }
        emit(std::move(obs));
    }

    // 9. max_body_bytes.
    {
        TestCase c;
        c.id = "body.max_body_bytes";
        c.client.max_body_bytes = 1024;
        c.request.path = "/large?n=100000";
        emit(co_await run_case(ioc, c));
    }
}

// ---------------------------------------------------------------------------
// policy group (redirects / compression / JWKS are declarative; the rest here)
// ---------------------------------------------------------------------------

capy::task<Observation> get_observation(corosio::io_context &ioc, http::Client &client, const std::string &url,
                                        const std::string &case_id) {
    Observation obs;
    obs.case_id = case_id;
    auto [ec, response] = co_await client.get(url).header("user-agent", "diff-probe").send();
    if (ec) {
        obs.error = classify(ec);
        co_return obs;
    }
    obs = observe(response);
    obs.case_id = case_id;
    co_return obs;
}

capy::task<> run_policy_group(corosio::io_context &ioc) {
    const std::string base = "http://127.0.0.1:7810";

    // CookieJar across requests.
    {
        http::ClientConfig cfg;
        cfg.default_version = http::HttpVersionPolicy::Http11;
        cfg.cookies = true;
        http::Client client{ioc, cfg};
        (void)co_await client.get(base + "/cookies/set").header("user-agent", "diff-probe").send();
        emit(co_await get_observation(ioc, client, base + "/cookies", "policy.cookies"));
    }

    // Domain trailing dots must not widen cookie scope.
    {
        http::CookieJar jar;
        http::Headers headers;
        headers.add("set-cookie", std::string{"x=1; Domain=com..; Path=/"});
        jar.store("http://evil.com./", headers);
        Observation obs;
        obs.case_id = "policy.cookie_domain_trailing_dots";
        obs.body = jar.cookie_header("http://victim.com./");
        obs.body_encoding = "utf8";
        emit(std::move(obs));
    }

    // RFC 6265 §5.1.4: a cookie-path ending in "/" matches descendants.
    {
        http::CookieJar jar;
        http::Headers headers;
        headers.add("set-cookie", std::string{"g=1; Path=/deep/"});
        jar.store("http://example.com/deep/set", headers);
        Observation obs;
        obs.case_id = "policy.cookie_path_trailing_slash";
        obs.mode = "cpp-only";
        if (jar.cookie_header("https://example.com/deep/wider").find("g=1") == std::string::npos) {
            obs.error = "trailing-slash cookie path did not match a descendant";
        }
        emit(std::move(obs));
    }

    // A Secure cookie received over plaintext http is discarded.
    {
        http::CookieJar jar;
        http::Headers headers;
        headers.add("set-cookie", std::string{"s=1; Secure; Path=/"});
        jar.store("http://example.com/", headers);
        Observation obs;
        obs.case_id = "policy.cookie_secure_from_http";
        obs.mode = "cpp-only";
        if (!jar.cookie_header("https://example.com/").empty()) {
            obs.error = "Secure cookie received over http was stored";
        }
        emit(std::move(obs));
    }

    // RFC 3986: SP/TAB/DEL and a raw backslash are not URI bytes.
    {
        http::ClientConfig cfg;
        cfg.default_version = http::HttpVersionPolicy::Http11;
        http::Client client{ioc, cfg};
        auto [ec, response] = co_await client.get("http://127.0.0.1:7810/a\tb").send();
        (void)response;
        Observation obs;
        obs.case_id = "policy.url_control_byte";
        obs.mode = "cpp-only";
        if (!ec) {
            obs.error = "URL with a TAB in the target was accepted";
        } else if (ec != std::errc::invalid_argument) {
            obs.error = std::string{"wrong_error: "} + ec.message();
        }
        emit(std::move(obs));
    }

    // The injected Accept-Encoding is normalised; the decode path compares the
    // response coding case-insensitively.
    {
        http::ClientConfig cfg;
        cfg.default_version = http::HttpVersionPolicy::Http11;
        cfg.auto_decompress = true;
        cfg.accept_encodings = {"GZIP"};
        http::Client client{ioc, cfg};
        auto [ec, response] = co_await client.get(base + "/compress/gzip?body=hello-compressed")
                                  .header("user-agent", "diff-probe")
                                  .send();
        Observation obs;
        obs.case_id = "policy.accept_encoding_case";
        obs.mode = "cpp-only";
        if (ec) {
            obs.error = std::string{"request failed: "} + ec.message();
        } else if (!response.uncompressed || response.body != "hello-compressed") {
            obs.error = "response was not decompressed";
        }
        emit(std::move(obs));
    }

    // Request timeout.
    {
        http::ClientConfig cfg;
        cfg.default_version = http::HttpVersionPolicy::Http11;
        cfg.request_timeout = std::chrono::milliseconds{200};
        http::Client client{ioc, cfg};
        emit(co_await get_observation(ioc, client, base + "/slow?ms=2000", "policy.timeout"));
    }

    // RequestBuilder::timeout(head, idle).
    {
        http::ClientConfig cfg;
        cfg.default_version = http::HttpVersionPolicy::Http11;
        http::Client client{ioc, cfg};
        auto [ec, response] = co_await client.get(base + "/slow?ms=2000")
                                  .header("user-agent", "diff-probe")
                                  .timeout(std::chrono::milliseconds{100}, {})
                                  .send();
        (void)response;
        Observation obs;
        obs.case_id = "policy.builder_head_timeout";
        obs.mode = "cpp-only";
        if (!ec) {
            obs.error = "expected_timeout_response_succeeded";
        } else if (!http::is_client_error(ec, http::ClientErrc::response_head_timeout)) {
            obs.error = std::string{"wrong_error: "} + ec.message();
        }
        emit(std::move(obs));
    }
    {
        http::ClientConfig cfg;
        cfg.default_version = http::HttpVersionPolicy::Http11;
        http::Client client{ioc, cfg};
        auto [ec, response] = co_await client.get(base + "/stall?ms=2000")
                                  .header("user-agent", "diff-probe")
                                  .timeout({}, std::chrono::milliseconds{100})
                                  .send();
        (void)response;
        Observation obs;
        obs.case_id = "policy.builder_body_idle_timeout";
        obs.mode = "cpp-only";
        if (!ec) {
            obs.error = "expected_timeout_response_succeeded";
        } else if (!http::is_client_error(ec, http::ClientErrc::body_idle_timeout)) {
            obs.error = std::string{"wrong_error: "} + ec.message();
        }
        emit(std::move(obs));
    }

    // Outbound proxies: CONNECT, SOCKS5, and a NO_PROXY bypass. The origin is
    // the TLS reference listener.
    auto proxy_case = [&](std::string case_id, http::ProxyKind kind, std::uint16_t proxy_port,
                          std::vector<std::string> no_proxy, std::string url, std::string username = {},
                          std::string password = {}) -> capy::task<> {
        http::ClientConfig cfg;
        cfg.default_version = http::HttpVersionPolicy::Http11;
        cfg.proxy.kind = kind;
        cfg.proxy.host = "127.0.0.1";
        cfg.proxy.port = proxy_port;
        cfg.proxy.username = std::move(username);
        cfg.proxy.password = std::move(password);
        cfg.no_proxy = std::move(no_proxy);
        cfg.verify_peer = false;
        http::Client client{ioc, cfg};
        emit(co_await get_observation(ioc, client, std::move(url), case_id));
    };
    co_await proxy_case("policy.proxy_connect", http::ProxyKind::Http, 7816, {}, "https://127.0.0.1:7811/echo");
    co_await proxy_case("policy.proxy_socks5", http::ProxyKind::Socks5, 7817, {}, "https://127.0.0.1:7811/echo");
    co_await proxy_case("policy.no_proxy", http::ProxyKind::Http, 7816, {"127.0.0.1"}, "https://127.0.0.1:7811/echo");
    co_await proxy_case("policy.proxy_absolute", http::ProxyKind::Http, 7816, {}, "http://127.0.0.1:7810/echo");
    co_await proxy_case("policy.proxy_absolute_auth", http::ProxyKind::Http, 7816, {}, "http://127.0.0.1:7810/echo",
                        "user", "pass");
    {
        // Streaming requests use absolute-form too.
        http::ClientConfig cfg;
        cfg.default_version = http::HttpVersionPolicy::Http11;
        cfg.proxy.kind = http::ProxyKind::Http;
        cfg.proxy.host = "127.0.0.1";
        cfg.proxy.port = 7816;
        http::Client client{ioc, cfg};
        Observation obs;
        obs.case_id = "policy.proxy_absolute_stream";
        http::StreamOptions options;
        options.method = http::Method::Get;
        options.headers.add("user-agent", "diff-probe");
        auto [open_ec, stream] = co_await client.open_stream("http://127.0.0.1:7810/echo", std::move(options));
        if (open_ec || !stream) {
            obs.error = classify(open_ec ? open_ec : std::make_error_code(std::errc::connection_reset));
        } else {
            (void)co_await stream->finish();
            if (auto head_ec = co_await stream->read_head()) {
                obs.error = classify(head_ec);
            } else {
                obs = observe_head(stream->head());
                obs.case_id = "policy.proxy_absolute_stream";
                auto [body_ec, body] = co_await stream->read_all();
                if (body_ec) {
                    obs.error = classify(body_ec);
                } else {
                    set_body(obs, std::move(body));
                }
            }
        }
        emit(std::move(obs));
    }
    {
        // SSE through the proxy also uses absolute-form.
        http::ClientConfig cfg;
        cfg.default_version = http::HttpVersionPolicy::Http11;
        cfg.proxy.kind = http::ProxyKind::Http;
        cfg.proxy.host = "127.0.0.1";
        cfg.proxy.port = 7816;
        http::Client client{ioc, cfg};
        Observation obs;
        obs.case_id = "policy.proxy_absolute_sse";
        auto [open_ec, sse] = co_await client.open_sse("http://127.0.0.1:7810/sse");
        if (open_ec || !sse) {
            obs.error = classify(open_ec ? open_ec : std::make_error_code(std::errc::connection_reset));
        } else {
            obs.status = sse->status();
            obs.version = "HTTP/1.1";
            for (const auto &[name, value] : sse->headers()) {
                obs.headers[name].push_back(value);
            }
            obs.framing = framing(obs.headers);
            std::string data;
            for (;;) {
                auto [read_ec, event] = co_await sse->read();
                if (read_ec) {
                    obs.error = classify(read_ec);
                    break;
                }
                if (!event) {
                    break;
                }
                data += event->data;
            }
            if (!obs.error) {
                set_body(obs, std::move(data));
            }
        }
        emit(std::move(obs));
    }
    {
        // A second request on the same pooled proxy connection must use its own
        // path in the absolute target.
        http::ClientConfig cfg;
        cfg.default_version = http::HttpVersionPolicy::Http11;
        cfg.proxy.kind = http::ProxyKind::Http;
        cfg.proxy.host = "127.0.0.1";
        cfg.proxy.port = 7816;
        http::Client client{ioc, cfg};
        auto obs = co_await get_observation(ioc, client, "http://127.0.0.1:7810/echo", "policy.proxy_absolute_reuse");
        auto [second_ec, second] =
            co_await client.get("http://127.0.0.1:7810/echo?two=1").header("user-agent", "diff-probe").send();
        if (second_ec) {
            obs.error = classify(second_ec);
        } else {
            obs.notes["second.body"] = second.body;
        }
        emit(std::move(obs));
    }

    // Default: no retry; the 429 reaches the caller.
    {
        http::ClientConfig cfg;
        cfg.default_version = http::HttpVersionPolicy::Http11;
        http::Client client{ioc, cfg};
        (void)co_await client.get(base + "/retry/reset").send();
        emit(co_await get_observation(ioc, client, base + "/retry/2", "policy.retry_default_off"));
    }

    // Non-idempotent requests are not replayed by default, like Go.
    {
        http::ClientConfig cfg;
        cfg.default_version = http::HttpVersionPolicy::Http11;
        cfg.max_retries = 2;
        cfg.retry_statuses = {429};
        cfg.retry_initial_backoff = std::chrono::milliseconds{1};
        http::Client client{ioc, cfg};
        (void)co_await client.get(base + "/retry/reset").send();
        auto [ec, response] = co_await client.post(base + "/retry/2").body("x").send();
        Observation obs;
        obs.case_id = "policy.retry_post_no_replay";
        if (ec) {
            obs.error = classify(ec);
        } else {
            obs = observe(response);
            obs.case_id = "policy.retry_post_no_replay";
        }
        emit(std::move(obs));
    }

    // C++ extension: opt-in status retries (Go net/http has no equivalent).
    {
        http::ClientConfig cfg;
        cfg.default_version = http::HttpVersionPolicy::Http11;
        cfg.max_retries = 2;
        cfg.retry_statuses = {429};
        cfg.retry_initial_backoff = std::chrono::milliseconds{1};
        http::Client client{ioc, cfg};
        (void)co_await client.get(base + "/retry/reset").send();
        auto obs = co_await get_observation(ioc, client, base + "/retry/2", "policy.retry_opt_in");
        obs.mode = "cpp-only";
        if (!obs.error && (obs.status != 200 || obs.body != "ok")) {
            obs.error = "assert_failed";
        }
        emit(std::move(obs));
    }

    // A connection built for the h2c upgrade must not be reused for a request
    // that did not ask for it (this client dials per request, so the second
    // call simply must not carry HTTP2-Settings).
    {
        http::ClientConfig cfg;
        cfg.default_version = http::HttpVersionPolicy::Auto;
        http::Client client{ioc, cfg};
        Observation obs;
        obs.case_id = "policy.h2c_upgrade_not_reused";
        obs.mode = "cpp-only";
        auto [first_ec, first] =
            co_await client.get(base + "/echo").version(http::HttpVersionPolicy::Http2Upgrade).send();
        auto [second_ec, second] = co_await client.get(base + "/echo").send();
        if (first_ec) {
            obs.error = classify(first_ec);
        } else if (second_ec) {
            obs.error = classify(second_ec);
        } else if (first.body.find("\"http2-settings\":") == std::string::npos) {
            obs.error = "the h2c-upgrade request did not carry HTTP2-Settings";
        } else if (second.body.find("\"http2-settings\":") != std::string::npos) {
            obs.error = "a plain request reused the cached upgrade connection and sent Upgrade: h2c";
        }
        emit(std::move(obs));
    }
}

// ---------------------------------------------------------------------------
// WebSocket group
// ---------------------------------------------------------------------------

capy::task<> run_ws_read_case(http::Client &client, std::string_view case_id, std::string url) {
    Observation obs;
    obs.case_id = std::string(case_id);
    auto [open_ec, ws_ptr] = co_await client.open_websocket(std::move(url));
    if (open_ec || !ws_ptr) {
        obs.error = classify(open_ec ? open_ec : std::make_error_code(std::errc::connection_reset));
    } else {
        auto [read_ec, message] = co_await ws_ptr->read();
        if (read_ec || !message) {
            obs.error = classify(read_ec ? read_ec : std::make_error_code(std::errc::connection_reset));
        } else {
            set_body(obs, message->data);
        }
    }
    emit(std::move(obs));
    co_return;
}

capy::task<> run_ws_group(corosio::io_context &ioc) {
    http::ClientConfig cfg;
    cfg.default_version = http::HttpVersionPolicy::Http11;
    http::Client client{ioc, cfg};
    auto [open_ec, ws_ptr] = co_await client.open_websocket("ws://127.0.0.1:7810/ws");
    if (open_ec || !ws_ptr) {
        const auto error = open_ec ? open_ec : std::make_error_code(std::errc::connection_reset);
        for (const char *name : {"ws.text", "ws.binary", "ws.large"}) {
            Observation obs;
            obs.case_id = name;
            obs.error = classify(error);
            emit(std::move(obs));
        }
        co_return;
    }
    auto &ws = *ws_ptr;

    auto round_trip = [&](std::string_view case_id, auto &&write) -> capy::task<> {
        Observation obs;
        obs.case_id = std::string(case_id);
        if (auto ec = co_await write()) {
            obs.error = classify(ec);
        } else {
            auto [read_ec, message] = co_await ws.read();
            if (read_ec || !message) {
                obs.error = classify(read_ec ? read_ec : std::make_error_code(std::errc::connection_reset));
            } else {
                set_body(obs, message->data);
            }
        }
        emit(std::move(obs));
        co_return;
    };

    co_await round_trip("ws.text", [&ws]() -> capy::task<http::Error> { return ws.write_text("hello"); });
    co_await round_trip("ws.binary", [&ws]() -> capy::task<http::Error> {
        return ws.write_binary(std::string{"\x00\x01\xff\xfe", 4});
    });
    co_await round_trip("ws.large",
                        [&ws]() -> capy::task<http::Error> { return ws.write_text(std::string(64 * 1024, 'x')); });

    {
        auto [bad_ec, bad_ptr] = co_await client.open_websocket("ws://127.0.0.1:7820/ws/bad-101");
        Observation obs;
        obs.case_id = "ws.bad_upgrade";
        if (bad_ec || !bad_ptr) {
            // Distinguish "the server answered a malformed 101" from "we never
            // reached the server", so a connection failure cannot pass.
            obs.error = bad_ec == make_error_code(std::errc::protocol_error) ? "bad_upgrade" : "connect_error";
        } else {
            set_body(obs, "connected");
        }
        emit(std::move(obs));
    }

    {
        // The raw fixture reports whether the client actually sent RSV1.
        http::WebSocketOptions options;
        options.deflate.enabled = true;
        auto [open_ec, ws_ptr] = co_await client.open_websocket("ws://127.0.0.1:7820/ws", options);
        Observation obs;
        obs.case_id = "ws.compressed";
        if (open_ec || !ws_ptr) {
            obs.error = classify(open_ec ? open_ec : std::make_error_code(std::errc::connection_reset));
        } else if (const auto write_ec = co_await ws_ptr->write_text(std::string(1024, 'x'))) {
            obs.error = classify(write_ec);
        } else {
            auto [read_ec, message] = co_await ws_ptr->read();
            if (read_ec || !message) {
                obs.error = classify(read_ec ? read_ec : std::make_error_code(std::errc::connection_reset));
            } else {
                set_body(obs, message->data);
            }
        }
        emit(std::move(obs));
    }

    co_await run_ws_read_case(client, "ws.fragmented", "ws://127.0.0.1:7810/ws/fragmented");
    co_await run_ws_read_case(client, "ws.ping_pong", "ws://127.0.0.1:7810/ws/ping");
}

// ---------------------------------------------------------------------------
// entry point
// ---------------------------------------------------------------------------

#ifdef DIFF_GROUP_BASIC
constexpr std::string_view kGroup = "basic";
#elif defined(DIFF_GROUP_BODY)
constexpr std::string_view kGroup = "body";
#elif defined(DIFF_GROUP_POLICY)
constexpr std::string_view kGroup = "policy";
#elif defined(DIFF_GROUP_WS)
constexpr std::string_view kGroup = "ws";
#elif defined(DIFF_GROUP_H3)
constexpr std::string_view kGroup = "h3";
#else
constexpr std::string_view kGroup = "basic";
#endif

// Several concurrent requests over one h2c session: the reference server
// reports HTTP/2.0 for each, and the client is expected to multiplex them on a
// single connection. The Go probe runs the same case through x/net/http2.
capy::task<> h2_concurrent_worker(http::Client &client, int &ok, int &remaining, capy::async_event &done) {
    auto [ec, response] =
        co_await client.get("http://127.0.0.1:7812/version").header("user-agent", "diff-probe").send();
    if (!ec && response.status == 200 && response.body == "HTTP/2.0") {
        ++ok;
    }
    if (--remaining == 0) {
        done.set();
    }
}

capy::task<> run_basic_extra(corosio::io_context &ioc) {
    http::ClientConfig cfg;
    cfg.default_version = http::HttpVersionPolicy::Http2;
    http::Client client{ioc, cfg};
    constexpr int kCount = 8;
    int ok = 0;
    int remaining = kCount;
    capy::async_event done;
    for (int i = 0; i < kCount; ++i) {
        capy::run_async(ioc.get_executor())(h2_concurrent_worker(client, ok, remaining, done));
    }
    co_await done.wait();
    Observation obs;
    obs.case_id = "basic.h2_concurrent";
    obs.status = 200;
    obs.version = "HTTP/2";
    obs.body_encoding = "utf8";
    obs.body = "HTTP/2.0";
    obs.notes["responses"] = std::to_string(ok) + "/" + std::to_string(kCount);
    if (ok != kCount) {
        obs.error = "only " + std::to_string(ok) + "/" + std::to_string(kCount) + " concurrent h2 requests succeeded";
    }
    emit(std::move(obs));
}

capy::task<> run_group(corosio::io_context &ioc, std::string cases_path) {
    if (kGroup == "body") {
        co_await run_body_group(ioc);
    } else if (kGroup == "ws") {
        co_await run_ws_group(ioc);
    } else if (kGroup == "policy") {
        if (!cases_path.empty()) {
            co_await run_declarative(ioc, cases_path);
        }
        co_await run_policy_group(ioc);
    } else {
        co_await run_declarative(ioc, cases_path);
        if (kGroup == "basic") {
            co_await run_basic_extra(ioc);
        }
    }
}

} // namespace

int main(int argc, char **argv) {
    std::string cases_path;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg == "--cases" && i + 1 < argc) {
            cases_path = argv[++i];
        }
    }
    corosio::io_context ioc(1);
    capy::run_async(ioc.get_executor())(run_group(ioc, std::move(cases_path)));
    ioc.run();
    return 0;
}

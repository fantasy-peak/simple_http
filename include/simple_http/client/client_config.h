#pragma once

// Client-side configuration, targets and error codes for the outbound HTTP
// client (client/ layer).
//
// The split mirrors the server side: ClientTarget says *where* to connect and
// which HTTP version to speak there (so one HttpClient can serve many origins),
// ClientConfig carries the policy that applies to every connection it opens
// (TLS knobs, timeouts, protocol limits, connection-pool sizing, hooks).
//
// Fallible synchronous client helpers report failure as result<T>
// (never exceptions), like the rest of the library. Transport failures surface
// as the underlying asio error_code; failures the client itself decides on use
// client_errc below.

#include <charconv>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "../core/asio_ssl.h"
#include "../core/http_date.h"
#include "../core/http_method.h" // RetryPolicy::condition names Method
#include "../core/limits.h"
#include "../core/resolve.h"     // ResolveFn (shared with the WebSocket proxy)
#include "../core/tls_version.h" // TlsMinVersion (shared with the server)
#include "../core/types.h"

namespace simple_http {

namespace detail {
// "host:port", bracketing IPv6 literals. Defined below; shared by Url,
// ClientTarget and ProxyConfig.
inline std::string format_authority(std::string_view host, std::uint16_t port);
} // namespace detail

// Feeds ClientConfig::cookie_jar; defined in client/cookie_jar.h.
class CookieJar;

// Which HTTP version to use on the wire.
enum class HttpVersionPolicy : std::uint8_t {
    // https: ALPN decides — h2 when the peer selects it, HTTP/1.1 when the
    // peer selects it or sends no ALPN extension.
    // http:  HTTP/1.1 only. There is no automatic h2c probe; use Http2 below
    // for prior knowledge or Http2Upgrade for the explicit Upgrade handshake.
    Auto = 0,
    // Force HTTP/1.1: no ALPN h2 offer, no h2c attempt.
    Http11 = 1,
    // Require HTTP/2. TLS needs ALPN to select "h2"; plaintext sends the
    // connection preface directly (h2c prior knowledge, RFC 9113 §3.4). A peer
    // that will not speak h2 fails with client_errc::version_not_negotiated.
    //
    // This matches Go: net/http uses HTTP/1.1 for plaintext, and
    // x/net/http2.Transport{AllowHTTP: true} is the prior-knowledge h2c mode.
    Http2 = 2,
    // Plaintext only: send the request with `Upgrade: h2c` (RFC 9113 §3.2). On
    // 101 the request becomes HTTP/2 stream 1 (no second copy is sent); on any
    // other final response the connection stays HTTP/1.1 and that response is
    // returned normally. TLS rejects this policy — ALPN already negotiates h2.
    // A streamed request body is rejected: the upgrade handshake needs the
    // complete request on the wire before the 101.
    Http2Upgrade = 4,
    // Require HTTP/3. The target must be an https:// URL: QUIC carries its own
    // TLS 1.3, so there is no plaintext form. A peer that does not negotiate
    // the `h3` ALPN fails with client_errc::version_not_negotiated.
    //
    // This is explicit, not discovered: the client does not read Alt-Svc or
    // HTTPS resource records. Compiling without SIMPLE_HTTP_ENABLE_HTTP3 keeps
    // the enumerator (source compatibility) but every dial fails with
    // version_not_negotiated.
    Http3 = 3,
};

// TlsMinVersion lives in core/tls_version.h so the server's TlsConfig can share
// it. The client's default is 1.2; the server's default is 1.3 (see TlsConfig).

// Configurable request retry. Off by default: a `Client` still replays a
// request once when its kept connection turned out stale (a transport loss on
// the single kept connection, provably before any response byte), exactly as
// it always has; `retry` extends that to more attempts, with a backoff and a
// caller-chosen condition.
//
// Retries always dial a fresh connection — the one that failed is never
// reused. The budget is shared across the whole request: at most `max_retries`
// retries total, whether the failure happened while opening the exchange
// (dialing, a stale kept connection) or while reading the response. Retries
// are skipped for a request that cannot be re-sent (a streamed body has
// already been consumed) unless require_replayable is turned off. Each attempt
// still runs under its own time budget (request_timeout on the buffered path),
// so the total wall time is (1 + max_retries) × the per-attempt budget plus
// the backoff sleeps.
struct RetryPolicy {
    // How many retries after the first attempt. 0 = the historical behavior
    // (at most the one free stale-kept-connection replay).
    std::size_t max_retries{0};

    // Delay before the first retry; each further retry multiplies it by
    // backoff_multiplier, capped at max_backoff (0 = no cap). 0 = no delay.
    std::chrono::milliseconds initial_backoff{0};
    std::chrono::milliseconds max_backoff{0};
    double backoff_multiplier{2.0};
    // A retry re-sends the request from its saved body (Request::clone_for_replay),
    // so only an up-front body or no body is replayable. A streamed body has
    // already been handed to the connection and cannot be built again, and a
    // duplicate carrying no body would be silently wrong — so streamed-body
    // requests are never retried unless this is false.
    bool require_replayable{true};
    // Decides whether a failed attempt may be retried. When set, it replaces
    // the default rule. Signature: (error_code, Method, bool kept).
    // Default: the peer provably did not process the request
    // (client_errc::stream_refused), the method is idempotent (RFC 9110
    // §9.2.2), the request was replayed on the kept connection (which was
    // idle, so nothing of this request was in flight), or dialing failed
    // before anything reached the wire.
    std::function<bool(error_code, Method, bool)> condition;

    // Successful responses with these statuses are retried when the request is
    // replayable and (unless retry_status_on_non_idempotent is set) idempotent.
    // Empty by default: Go net/http and reqwest do not retry 429/503 unless the
    // caller opts in, and a policy retry should not silently duplicate a
    // request. Set {429, 503} to enable the common policy. A Retry-After header
    // (seconds or IMF-fixdate) replaces the backoff for that attempt; the
    // response body is consumed before retrying.
    std::vector<int> retry_statuses{};
    bool retry_status_on_non_idempotent{false};
};

// The delay before retry number `ordinal` (1-based): the initial backoff
// multiplied by backoff_multiplier per retry, capped at max_backoff.
inline std::chrono::milliseconds retry_delay(const RetryPolicy &policy, std::size_t ordinal) {
    if (policy.initial_backoff.count() <= 0)
        return {};
    double ms = static_cast<double>(policy.initial_backoff.count());
    for (std::size_t i = 1; i < ordinal; ++i)
        ms *= policy.backoff_multiplier;
    // Guard before the cast to int64_t: a long chain with a multiplier > 1 can
    // push `ms` to +inf (or a negative multiplier can make it non-positive), and
    // converting either to int64_t is undefined behavior.
    if (!(ms > 0.0))
        return {};
    if (policy.max_backoff.count() > 0 && ms > static_cast<double>(policy.max_backoff.count()))
        ms = static_cast<double>(policy.max_backoff.count());
    const auto max_count = std::chrono::milliseconds::max().count();
    if (ms >= static_cast<double>(max_count))
        return std::chrono::milliseconds{max_count};
    return std::chrono::milliseconds{static_cast<std::int64_t>(ms)};
}

// Parses a Retry-After value: either delta-seconds or an IMF-fixdate. A
// hostile value is capped at one hour.
inline std::chrono::milliseconds retry_after_delay(std::string_view value) {
    while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) {
        value.remove_prefix(1);
    }
    while (!value.empty() && (value.back() == ' ' || value.back() == '\t')) {
        value.remove_suffix(1);
    }
    if (value.empty()) {
        return {};
    }
    std::int64_t seconds = 0;
    const auto [ptr, ec] = std::from_chars(value.data(), value.data() + value.size(), seconds);
    if (ec == std::errc{} && ptr == value.data() + value.size() && seconds >= 0) {
        constexpr std::int64_t kMaxSeconds = 3600;
        seconds = std::min(seconds, kMaxSeconds);
        return std::chrono::milliseconds{seconds * 1000};
    }
    if (auto date = parse_http_date(value); date && *date > now_unix()) {
        constexpr std::int64_t kMaxSeconds = 3600;
        const std::int64_t delta = std::min(*date - now_unix(), kMaxSeconds);
        return std::chrono::milliseconds{delta * 1000};
    }
    return {};
}

// TLS knobs for a client connection.
struct TlsClientConfig {
    // Verify the peer's certificate chain.
    bool verify_peer{true};
    // Additionally verify that the certificate matches the host name asked for
    // (SAN, falling back to CN). Turn off for certificates without a usable
    // name (the library's own test certificate, for instance).
    bool verify_host{true};
    // CA bundle used for verification; empty = OpenSSL's system defaults.
    std::string ca_file;
    // Optional client certificate + key for mutual TLS. Both must be set.
    std::string cert_chain_file;
    std::string private_key_file;
    TlsMinVersion min_version{TlsMinVersion::Tls12};
    // Name sent as SNI and verified against when the target does not name one.
    // Needed when a target is reached by address but its certificate is issued
    // for a name (a load-balancer VIP, a tunnelled origin, …).
    std::string sni_override;
    // ALPN protocol list override. Empty = derived from the HTTP version policy
    // (Auto: {"h2", "http/1.1"}; Http11: {"http/1.1"}; Http2: {"h2"}).
    std::vector<std::string> alpn;
    // Customization hook, invoked on the fresh ssl::context before the library
    // applies the settings above — so those fields win over anything the hook
    // sets for the same knob. (`verify_host` is ignored unless `verify_peer` is
    // set: without chain verification a name check proves nothing.)
    std::function<void(asio::ssl::context &)> setup;
    // Optional pre-built client context. When set, the Client uses it as-is
    // instead of building one, and the fields above (including `setup`) are
    // ignored for origin connections. The caller owns its configuration and
    // lifetime. An SSL_CTX is reference-counted and thread-safe once fully
    // configured, so the same context may be shared by many Clients, including
    // Clients constructed on different threads. Proxy connections always build
    // their own context (the client certificate must not be presented to a
    // proxy).
    std::shared_ptr<asio::ssl::context> shared_context;
};

// An outbound proxy. A configured proxy tunnels every TCP-based connection the
// client opens - HTTP/1.1, HTTP/2 (including h2c) and WebSocket alike - by
// connecting to the proxy first and asking it for a byte tunnel to the target.
//
// HTTP/3 is deliberately not proxied: QUIC cannot travel through a plain
// CONNECT tunnel (it needs CONNECT-UDP/MASQUE or SOCKS5 UDP ASSOCIATE), so an
// h3 request still dials its origin directly.
enum class ProxyKind : std::uint8_t {
    Http = 0,  // plaintext CONNECT to the proxy
    Https = 1, // TLS to the proxy itself, then CONNECT inside it
    Socks5 = 2 // SOCKS5 CONNECT (RFC 1928), optional user/password (RFC 1929)
};

struct ProxyConfig {
    ProxyKind kind{ProxyKind::Http};
    std::string host;
    std::uint16_t port{0}; // 0 = the kind's default (80 / 443 / 1080)

    // Credentials. An empty username means no authentication. An HTTP proxy
    // gets a preemptive `Proxy-Authorization: Basic ...` (RFC 7617); SOCKS5
    // uses the RFC 1929 sub-negotiation.
    std::string username;
    std::string password;

    // Https only: verification and the name to send as SNI (empty = host).
    // The origin's client certificate is deliberately not presented to the
    // proxy; the engine builds a separate proxy ssl::context for this leg.
    bool verify_peer{true};
    bool verify_host{true};
    std::string server_name;
    std::string ca_file; // empty = ClientConfig::tls.ca_file (or system store)

    std::uint16_t effective_port() const {
        if (port != 0)
            return port;
        switch (kind) {
        case ProxyKind::Https:
            return 443;
        case ProxyKind::Socks5:
            return 1080;
        case ProxyKind::Http:
        default:
            return 80;
        }
    }

    // "host:port", bracketing IPv6 literals.
    std::string authority() const { return detail::format_authority(host, effective_port()); }
};

// Where to connect and how to speak there. A `Client` keeps one connection per
// (origin, version policy, tag) — the target fully decides that key. Internal
// engine type — hidden in http::detail, since connection policy is not public
// API.
namespace detail {

// Asio's make_address parses both IPv4 and IPv6 literals; anything else is a
// host name. Shared by the TLS SNI check and the NO_PROXY rules.
inline bool is_ip_literal(std::string_view host) {
    error_code ec;
    (void)asio::ip::make_address(std::string{host}, ec);
    return !ec;
}

inline std::string format_authority(std::string_view host, std::uint16_t port) {
    std::string out;
    if (host.find(':') != std::string_view::npos) {
        out.push_back('[');
        out.append(host);
        out.push_back(']');
    } else {
        out.append(host);
    }
    out.push_back(':');
    out.append(std::to_string(port));
    return out;
}

struct ClientTarget {
    std::string host{"127.0.0.1"};
    std::uint16_t port{0}; // 0 = the scheme default (80 for http, 443 for https)
    bool use_tls{false};
    HttpVersionPolicy version{HttpVersionPolicy::Auto};
    // TLS SNI / host-name verification override; empty = `host`.
    std::string sni;

    // The port actually dialed.
    std::uint16_t effective_port() const {
        if (port != 0)
            return port;
        return use_tls ? 443 : 80;
    }

    // The name used for SNI and host-name verification.
    std::string_view sni_host() const { return sni.empty() ? std::string_view{host} : std::string_view{sni}; }

    // "host:port" as it appears in the Host header / :authority. IPv6 literals
    // are bracketed, as the authority grammar requires.
    std::string authority() const { return format_authority(host, effective_port()); }
};

} // namespace detail

// Policy shared by every connection the client opens.
struct ClientConfig {
    TlsClientConfig tls{};

    // Outbound proxy policy. When set, every TCP-based connection this client
    // opens is tunnelled through it - including WebSocket. HTTP/3 is dialed
    // directly regardless (see ProxyKind).
    //
    // Selection: `proxy` wins when set. Otherwise, with proxy_from_env (default
    // true), HTTPS_PROXY / HTTP_PROXY - chosen by the target's scheme - and then
    // ALL_PROXY are consulted; NO_PROXY is applied first and bypasses the proxy.
    // The environment is read at dial time, not cached; mutating it from another
    // thread while requests are in flight is not supported.
    //
    // `no_proxy` entries bypass the proxy. When the proxy comes from the
    // environment and this list is empty, the environment's NO_PROXY is used
    // instead. Grammar: "*", an exact host, a bare or leading-dot domain suffix,
    // and host:port; CIDR and glob forms are not supported. Names are matched
    // case-insensitively against the target host (the name as written, before
    // any DNS lookup).
    std::optional<ProxyConfig> proxy{};
    bool proxy_from_env{true};
    std::vector<std::string> no_proxy{};

    // Defaults for requests that name only a URL (which cannot express a version
    // policy). A ClientTarget passed explicitly overrides them. Plaintext Auto
    // is HTTP/1.1; plaintext Http2 is h2c prior knowledge, mirroring Go's
    // x/net/http2 AllowHTTP mode; Http2Upgrade performs the explicit h2c
    // Upgrade handshake.
    HttpVersionPolicy default_version{HttpVersionPolicy::Auto};
    // Largest UDP datagram the HTTP/3 client asks ngtcp2 to build. QUIC's
    // minimum MTU is 1200, which is the safe choice for paths that clamp below
    // Ethernet (VPNs, tunnels, WSL2 — a 1472-byte datagram was observed to be
    // truncated to 1416 there); raise it toward 1472 on a clean Ethernet path.
    std::uint32_t quic_max_udp_payload_size{1200};

    // Whole-connection connect budget (DNS + TCP + TLS handshake).
    std::chrono::milliseconds connect_timeout{10000};
    // How long a session may sit idle before it is closed: a stalled read on a
    // live exchange, or the kept connection sitting unused for a long time
    // (which would otherwise hold its socket for the process's lifetime).
    // This is the client's own knob — EngineLimits::idle_timeout is the server's
    // and is not consulted here.
    std::chrono::milliseconds idle_timeout{120000};
    // Budget for one convenience request (head + body, both directions).
    // 0 = no limit. The session layer leaves the budget to its caller.
    std::chrono::milliseconds request_timeout{60000};
    // Layered streaming budgets (the explicit http:: Stream path):
    //   response_head_timeout — from the request being sent to the first
    //     response byte (TTFB). A slow service and an endless download are
    //     now separate concerns; this never cuts a large body off mid-stream.
    //   body_idle_timeout — silence between body reads. 0 = a body may idle
    //     forever (the downloader's pace decides).
    // A StreamSpec may override both per request; 0 there means "use these".
    std::chrono::milliseconds response_head_timeout{30000};
    std::chrono::milliseconds body_idle_timeout{0};

    // Protocol limits. The HTTP/2 receive window is larger than the server's
    // default: a client is usually the one waiting on data, so a bigger window
    // keeps a fast link busy while still bounding per-stream memory (credit is
    // returned only as the application consumes, see h2_client.h).
    EngineLimits limits = [] {
        EngineLimits value;
        value.h2_initial_window = 1 << 20;
        return value;
    }();

    // Request retry policy (see RetryPolicy). 0 retries = the historical
    // behavior.
    RetryPolicy retry{};
    // One `Client` keeps a single TCP connection to its first target origin
    // (the "each client, one connection" model): requests reuse it, HTTP/1.1
    // concurrently queue on it, HTTP/2 multiplex over it, and a transport
    // failure redials it transparently. Requests to a *different* origin dial
    // a throwaway connection that closes after the exchange. This obsoletes
    // connection pools, per-host limits and idle-connection timers entirely.
    // (Removed in the simplification: max_idle_per_target, idle_pool_ttl,
    // max_conns_per_host.)

    bool tcp_nodelay{true};
    bool tcp_keepalive{false};

    // Automatic response decompression, matching Go's http.Transport: on by
    // default, but only when the client itself added Accept-Encoding (the
    // caller did not set it), the method is not HEAD, and the request has no
    // Range header. Set false for Go's DisableCompression behaviour, or set
    // Accept-Encoding yourself to keep the response opaque.
    bool auto_decompress{true};
    // Offer HTTP/3 0-RTT for requests that opt in (GET/HEAD sentinels or
    // allow_0rtt) when a resumed session exists. Requires a client-owned TLS
    // context; shared_context disables it because the new-session callback is
    // installed on the context.
    bool h3_enable_0rtt{true};
    // Encodings advertised when auto_decompress is on, most preferred first.
    // Go's Transport only negotiates gzip, so gzip is the default. Add "br" to
    // opt into brotli (a simple_http extension). Only encodings this build can
    // decode are sent; a caller that sets accept-encoding itself keeps full
    // control (nothing is injected and nothing is decoded).
    std::vector<std::string> accept_encodings{"gzip"};

    // Redirect handling for the convenience level (get/post/put/…):
    //   * max_redirects — how many 3xx (301/302/303/307/308) with a Location to
    //     follow. The default is 10, matching Go's http.Client; 0 means "return
    //     the redirect response itself", like the session level.
    //   * cookie_jar — when set, Set-Cookie from followed responses is stored
    //     and a matching Cookie header is sent on later requests (Go's
    //     http.Client CookieJar). The jar is shared across redirect hops.
    //
    // Redirect policies are Go-like: 301/302/303 turn a POST/PUT/DELETE into a
    // GET without a body; 307/308 keep the method and body; an https → http
    // hop is refused (redirect_to_insecure).
    std::size_t max_redirects{10};
    std::shared_ptr<CookieJar> cookie_jar{};

    // Optional name-resolution override: return the endpoints to try, in order.
    // Lets an application plug in its own DNS (cache, DoH, c-ares, a private
    // upstream, …) instead of the built-in asio resolver. Empty =
    // asio::ip::tcp::resolver. The same hook is accepted by WsProxyTarget.
    // With a proxy selected it resolves the *proxy* host; the origin name is
    // handed to the proxy and never looked up here.
    ResolveFn resolve;

    // Applied to the freshly-connected socket, before TLS starts — including the
    // connection to a proxy.
    std::function<void(asio::ip::tcp::socket &)> socket_setup;
};

// Failures the client itself decides on. Everything the transport reports stays
// an asio error_code.
enum class client_errc : int {
    bad_url = 1,            // malformed URL (parse_url)
    unsupported_scheme,     // scheme is neither http nor https
    protocol_error,         // peer violated the protocol (malformed head/frame)
    version_not_negotiated, // the required HTTP version was not available
    header_too_large,       // head exceeded EngineLimits::max_header_bytes
    body_too_large,         // body exceeded the caller's cap
    body_decode_failed,     // the body was compressed but did not decode
    session_busy,           // HTTP/1.1 session already has an exchange in flight
    session_closed,         // the session/connection is gone
    body_not_streaming,     // write() on a request whose body was sent up front
    half_duplex,            // read the response before the request body ended (HTTP/1.1
                            // only — the response cannot begin until the request is complete)
    too_many_streams,       // the peer's MAX_CONCURRENT_STREAMS is exhausted
    stream_reset,           // the peer reset the stream (RST_STREAM)
    stream_refused,         // the peer did not process the request (REFUSED_STREAM, or a
                            // GOAWAY covering it)
    goaway,                 // the peer is draining the connection (GOAWAY)
    connect_timeout,
    request_timeout,
    invalid_spec,           // the caller's Request contradicts itself (body +
                            // stream_body)
    redirect_to_insecure,   // a redirect would downgrade https -> http
    too_many_redirects,     // the redirect chain exceeded ClientConfig::max_redirects
    http_status,            // error_for_status(): the response status was not 2xx
    response_head_timeout,  // no response head within ClientConfig::response_head_timeout
    body_idle_timeout,      // silence between body reads exceeded body_idle_timeout
    expectation_failed,     // the peer answered Expect: 100-continue with a final response
    trailers_not_supported, // request trailers are not implemented for this protocol
    proxy_error,            // the proxy refused the tunnel, or its reply was malformed
    proxy_auth_failed,      // the proxy rejected the configured credentials
    invalid_header,         // a request header name/value is not a valid HTTP field
    zero_rtt_rejected,      // the server refused the early data; retry is safe for GET/HEAD
};

} // namespace simple_http

// Lets `error_code ec = client_errc::bad_url;` work. Both std::error_code and
// boost::system::error_code enable that converting constructor only when their
// is_error_code_enum trait is specialized, so the trait follows the active
// error type. It must be visible before the first conversion — a non-template
// function's body is compiled where it is defined — hence its position here
// rather than at the end of the header.
#if defined(SIMPLE_HTTP_USE_STANDALONE_ASIO)
namespace std {

template <> struct is_error_code_enum<simple_http::client_errc> : true_type {};

} // namespace std
#else
namespace boost::system {

template <> struct is_error_code_enum<simple_http::client_errc> {
    static const bool value = true;
};

} // namespace boost::system
#endif

namespace simple_http {

class ClientErrorCategory : public error_category {
  public:
    const char *name() const noexcept override { return "simple_http.client"; }

    std::string message(int ev) const override {
        switch (static_cast<client_errc>(ev)) {
        case client_errc::bad_url:
            return "malformed URL";
        case client_errc::unsupported_scheme:
            return "unsupported URL scheme (expected http or https)";
        case client_errc::protocol_error:
            return "peer violated the HTTP protocol";
        case client_errc::version_not_negotiated:
            return "the required HTTP version was not negotiated";
        case client_errc::header_too_large:
            return "response head exceeded the configured limit";
        case client_errc::body_too_large:
            return "response body exceeded the configured limit";
        case client_errc::body_decode_failed:
            return "the response body could not be decompressed";
        case client_errc::session_busy:
            return "HTTP/1.1 session already has an exchange in flight";
        case client_errc::session_closed:
            return "the session is closed";
        case client_errc::body_not_streaming:
            return "the request body is not streamable here (already sent or sent "
                   "up front)";
        case client_errc::half_duplex:
            return "HTTP/1.1 is half-duplex: finish the request body before reading the "
                   "response";
        case client_errc::too_many_streams:
            return "the peer's concurrent-stream limit is exhausted";
        case client_errc::stream_reset:
            return "the peer reset the stream";
        case client_errc::stream_refused:
            return "the peer did not process the request";
        case client_errc::goaway:
            return "the peer is draining the connection (GOAWAY)";
        case client_errc::connect_timeout:
            return "connection attempt timed out";
        case client_errc::request_timeout:
            return "request timed out";
        case client_errc::invalid_spec:
            return "the request spec sets both body and stream_body";
        case client_errc::redirect_to_insecure:
            return "a redirect would downgrade https to http";
        case client_errc::too_many_redirects:
            return "the redirect chain exceeded the configured limit";
        case client_errc::http_status:
            return "response status was not 2xx";
        case client_errc::response_head_timeout:
            return "no response head within the configured TTFB budget";
        case client_errc::body_idle_timeout:
            return "the response body was silent past the idle budget";
        case client_errc::expectation_failed:
            return "the peer answered Expect: 100-continue with a final response";
        case client_errc::trailers_not_supported:
            return "request trailers are not supported by this protocol implementation";
        case client_errc::proxy_error:
            return "the proxy refused the tunnel or its reply was malformed";
        case client_errc::proxy_auth_failed:
            return "the proxy rejected the configured credentials";
        case client_errc::invalid_header:
            return "a request header name or value is invalid";
        case client_errc::zero_rtt_rejected:
            return "the server rejected the early data; retry the idempotent request";
        default:
            return "unknown client error";
        }
    }
};

inline const error_category &client_category() {
    static const ClientErrorCategory instance;
    return instance;
}

inline error_code make_error_code(client_errc e) noexcept { return error_code{static_cast<int>(e), client_category()}; }

// Whether a failed request may be sent again on a fresh connection without
// risking a second side effect. The peer provably did not process it: the
// stream was refused before any response, or a GOAWAY covered it. Everything
// else — a truncation, a reset after the response started, a timeout — might
// have been acted on, so retrying is the caller's decision, not ours.
inline bool is_retryable(const error_code &ec) noexcept { return ec == make_error_code(client_errc::stream_refused); }

} // namespace simple_http

#pragma once

// Configuration for the streaming HTTP reverse proxy and unified Upgrade
// (WebSocket / RFC 8441) handler.

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <system_error>
#include <vector>

#include "simple_http/client_stream.h"
#include "simple_http/core/async_types.h"
#include "simple_http/core/client_byte_stream.h"
#include "simple_http/core/http_version.h"
#include "simple_http/core/resolve.h"
#include "simple_http/core/types.h"
#include "simple_http/proto/headers.h"

namespace simple_http {

class Request;
class Response;

namespace proxy {

using DialContext =
    std::function<capy::task<Result<ClientByteStream>>(std::string_view network, std::string_view address)>;

struct UpstreamTarget {
    std::string scheme = "http";
    std::string host;
    std::uint16_t port = 0;
    std::string base_path;

    bool tls = false;
    bool verify_peer = true;
    std::string ca_file;
    std::string certificate_chain_file;
    std::string private_key_file;

    HttpVersionPolicy version = HttpVersionPolicy::Http11;
    ResolveFn resolve;
    DialContext dial_context;
    std::size_t max_response_header_bytes = 64 * 1024;

    std::chrono::milliseconds connect_timeout{10'000};
    std::chrono::milliseconds tls_handshake_timeout{10'000};
    std::chrono::milliseconds response_header_timeout{60'000};
    std::chrono::milliseconds body_idle_timeout{60'000};
    std::chrono::milliseconds write_byte_timeout{60'000};
    std::chrono::milliseconds total_timeout{0};
};

struct PoolConfig {
    std::size_t max_idle_connections_per_host = 32;
    std::size_t max_connections_per_host = 128;
    std::size_t max_inflight_exchanges = 4096;
    std::size_t max_active_tunnels = 1024;
    std::chrono::milliseconds idle_connection_timeout{90'000};
    bool enable_http2 = false;
};

enum class ForwardedPolicy { Rewrite, Append, Preserve };

enum class UpgradePolicy { Forward, Allowlist, Reject };

enum class UpgradeTransport { Auto, Http1, Http2 };

struct RetryPolicy {
    int max_attempts_on_stale_connection = 1;
    bool retry_idempotent_on_connect_failure = true;
};

struct ProxyExchangeInfo {
    Method method = Method::Get;
    std::string method_token;
    std::string target;
    std::string peer;
    Version version = Version::Http11;
    bool secure = false;
    std::string upstream_host;
    std::uint16_t upstream_port = 0;
};

struct ProxyExchangeResult {
    int status = 0;
    Error error{};
    bool upgraded = false;
    bool aborted = false;
    std::size_t request_bytes = 0;
    std::size_t response_bytes = 0;
    std::chrono::milliseconds duration{0};
};

struct ProxyObserver {
    virtual ~ProxyObserver() = default;
    virtual void on_exchange_start(const ProxyExchangeInfo &) {}
    virtual void on_upstream_attempt(const ProxyExchangeInfo &, bool reused) { (void)reused; }
    virtual void on_request_committed(const ProxyExchangeInfo &) {}
    virtual void on_response_committed(const ProxyExchangeInfo &) {}
    virtual void on_upgraded(const ProxyExchangeInfo &, std::string_view protocol) { (void)protocol; }
    virtual void on_trailers(const ProxyExchangeInfo &) {}
    virtual void on_exchange_finish(const ProxyExchangeInfo &, const ProxyExchangeResult &) {}
};

// Go's Transport/RoundTripper seam: a custom opener replaces the built-in
// Client-based transport for ordinary HTTP and h2 extended CONNECT streams.
// One instance is created per worker io_context and used on that executor.
class ProxyTransport {
  public:
    virtual ~ProxyTransport() = default;
    virtual capy::task<Result<std::unique_ptr<ClientStream>>> open_stream(std::string url, StreamOptions options) = 0;
    virtual void shutdown() noexcept {}
};

using ProxyTransportFactory = std::function<std::unique_ptr<ProxyTransport>(corosio::io_context &context)>;

struct ProxyConfig {
    UpstreamTarget target;
    bool preserve_host = false;
    std::string host_header;
    std::string rewrite_path;
    ForwardedPolicy forwarded = ForwardedPolicy::Rewrite;

    std::size_t copy_buffer_bytes = 32 * 1024;
    std::size_t max_request_body_bytes = 0;
    std::size_t max_response_body_bytes = 0;

    std::chrono::milliseconds flush_interval{0};

    bool forward_trailers = true;
    bool forward_informational = true;

    UpgradePolicy upgrade = UpgradePolicy::Forward;
    std::vector<std::string> allowed_upgrades;
    UpgradeTransport upgrade_transport = UpgradeTransport::Http1;
    std::chrono::milliseconds upgrade_idle_timeout{0};

    PoolConfig pool;
    RetryPolicy retry;

    std::function<void(const Request &, Request &)> rewrite_request;
    std::function<Error(int &, Headers &, const Request &)> modify_response;
    std::function<Error(Headers &, const Request &)> modify_trailers;
    // Streaming response body transform: called per upstream chunk and once
    // with eof=true at end; `out` is forwarded to the client.
    std::function<Error(std::string_view chunk, bool eof, std::string &out, const Request &)> modify_response_chunk;
    std::function<bool(const Request &)> upgrade_guard;
    std::shared_ptr<ProxyObserver> observer;
    ProxyTransportFactory transport_factory;
    std::function<capy::task<void>(Response &, const Request &, Error)> error_response;
};

} // namespace proxy
} // namespace simple_http

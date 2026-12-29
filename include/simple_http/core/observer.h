#pragma once

// Optional observability seam. The library invokes these callbacks on the
// connection's executor when an observer is installed on ServerConfig or
// ClientConfig. No OpenTelemetry type appears here; OTel adapters are separate
// optional libraries. Callbacks must be quick, must not block or suspend, and
// are invoked on the owner thread only.

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include "simple_http/core/async_types.h"
#include "simple_http/core/cancel.h"
#include "simple_http/core/http_method.h"
#include "simple_http/core/http_version.h"
#include "simple_http/core/types.h"
#include "simple_http/proto/headers.h"

namespace simple_http {

// Identifiers of the local server span created by an observability adapter.
// Empty when tracing is disabled or no local span was created; this is kept
// separate from user_context(), which carries the propagation context.
struct ServerLocalSpan {
    std::string trace_id;
    std::string span_id;
    std::string trace_flags;
};

struct ServerExchangeInfo {
    Method method = Method::Get;
    std::string_view method_token;
    Version version = Version::Http11;
    std::string_view scheme;
    std::string_view authority;
    std::string_view path;
    std::string_view query;
    std::string_view target;
    std::string_view peer_address;
    std::uint16_t peer_port = 0;
    const Headers *request_headers = nullptr;
    std::string_view route_pattern;
    std::shared_ptr<void> user_context;
    // Local span identity for log correlation (not propagation).
    std::shared_ptr<ServerLocalSpan> local_span;
    // Adapter-owned exchange state, set during on_server_start and returned
    // unchanged on finish/body hooks.
    std::shared_ptr<void> observer_state;
    std::chrono::steady_clock::time_point started;
};

struct ServerExchangeResult {
    int status = 0;
    bool started = false;
    bool upgraded = false;
    std::uint64_t request_body_bytes = 0;
    std::uint64_t response_body_bytes = 0;
    Error read_error;
    Error write_error;
    bool cancelled = false;
    CancelReason cancel_reason = CancelReason::None;
    std::string_view route_pattern;
    std::chrono::steady_clock::time_point finished;
};

class ServerObserver {
  public:
    virtual ~ServerObserver() = default;
    virtual bool wants_body_events() const noexcept { return false; }
    // Return false to skip instrumentation of this exchange entirely.
    virtual bool on_server_start(ServerExchangeInfo &) { return true; }
    virtual void on_server_finish(const ServerExchangeInfo &, const ServerExchangeResult &) {}
    virtual void on_request_body_read(const ServerExchangeInfo &, std::size_t) {}
    virtual void on_response_write(const ServerExchangeInfo &, std::size_t) {}
};

struct ClientExchangeInfo {
    Method method = Method::Get;
    std::string_view method_token;
    std::string_view scheme;
    std::string_view authority;
    std::string_view path_query;
    Version version = Version::Http11;
    bool via_proxy = false;
    bool reused_connection = false;
    int redirect_hop = 0;
    int retry_attempt = 0;
    // Mutable on on_exchange_start only (propagator injection).
    Headers *request_headers = nullptr;
    std::shared_ptr<void> user_context;
    // Adapter-owned exchange state, set during on_exchange_start and returned
    // unchanged on response/body/finish hooks.
    std::shared_ptr<void> observer_state;
    std::chrono::steady_clock::time_point started;
};

struct ClientExchangeResult {
    int status = 0;
    Version version = Version::Http11;
    Error error;
    bool headers_received = false;
    bool response_eof = false;
    bool cancelled = false;
    CancelReason cancel_reason = CancelReason::None;
    bool upgraded = false;
    std::uint64_t request_body_bytes = 0;
    std::uint64_t response_body_bytes = 0;
    std::chrono::steady_clock::time_point finished;
};

class ClientObserver {
  public:
    virtual ~ClientObserver() = default;
    virtual bool wants_body_events() const noexcept { return false; }
    // Return false to skip instrumentation/propagation for this exchange.
    virtual bool on_exchange_start(ClientExchangeInfo &) { return true; }
    virtual void on_response_head(const ClientExchangeInfo &, int, const Headers &) {}
    virtual void on_exchange_finish(const ClientExchangeInfo &, const ClientExchangeResult &) {}
    virtual void on_request_body_write(const ClientExchangeInfo &, std::size_t) {}
    virtual void on_response_body_read(const ClientExchangeInfo &, std::size_t) {}
    // Connection phases (Go httptrace.ClientTrace equivalents). During a
    // phase info.observer_state is available and info.version may still be
    // the requested version until on_response_head.
    virtual void on_get_conn(const ClientExchangeInfo &) {}
    virtual void on_got_conn(const ClientExchangeInfo &, bool reused) { (void)reused; }
    virtual void on_put_idle_conn(const ClientExchangeInfo &, Error error) { (void)error; }
    virtual void on_dns_start(const ClientExchangeInfo &) {}
    virtual void on_dns_done(const ClientExchangeInfo &, Error error) { (void)error; }
    virtual void on_connect_start(const ClientExchangeInfo &) {}
    virtual void on_connect_done(const ClientExchangeInfo &, Error error) { (void)error; }
    virtual void on_tls_handshake_start(const ClientExchangeInfo &) {}
    virtual void on_tls_handshake_done(const ClientExchangeInfo &, Error error) { (void)error; }
    virtual void on_wrote_headers(const ClientExchangeInfo &) {}
    virtual void on_wrote_request(const ClientExchangeInfo &, Error error) { (void)error; }
    virtual void on_got_first_response_byte(const ClientExchangeInfo &) {}
};

} // namespace simple_http

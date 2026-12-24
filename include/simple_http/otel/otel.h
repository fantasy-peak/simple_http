#pragma once

// Optional OpenTelemetry adapter for simple_http. This header is intentionally
// free of opentelemetry/* includes: applications that do not use OTel pay no
// dependency or compile-time cost. The adapter stays header-only: business
// code includes this thin header, and exactly one application translation unit
// includes simple_http/otel/otel_impl.h. Use otel_sdk.h only in that setup TU
// when supplying an existing OTel SDK provider.

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "simple_http/core/logging.h"
#include "simple_http/core/observer.h"

namespace simple_http {
class Request;
}

namespace simple_http::otel {

struct MessageEvents {
    bool read = false;
    bool write = false;
};

using AttributeValue = std::variant<bool, std::int64_t, double, std::string>;

struct Attribute {
    std::string key;
    AttributeValue value;
};

// Go WithClientTrace equivalent. `phase` is one of:
// get_conn, got_conn, put_idle_conn, dns_start, dns_done, connect_start,
// connect_done, tls_handshake_start, tls_handshake_done, wrote_headers,
// wrote_request, got_first_response_byte.
// Coverage: pooled and streaming HTTP/1.1, and the persistent HTTP/2 client
// emit the full phase set. Buffered one-shot connections (keep_alive=false,
// h2c upgrade, and non-pooled HTTP/2) currently emit connection phases and
// got_first_response_byte only when the response head arrives.
struct ClientTraceEvent {
    std::string_view phase;
    bool reused = false;
    Error error;
};

// Options mirror the Go otelhttp knobs that are meaningful for this adapter.
// Filters are evaluated first: a rejected exchange creates no span, injects no
// propagation headers and records no body events.
struct OTelOptions {
    std::string service_name = "simple_http";
    std::string service_version;
    std::vector<std::pair<std::string, std::string>> resource_attributes;

    // Optional OTLP/HTTP traces endpoint (e.g. http://127.0.0.1:4318/v1/traces).
    // When empty, the default runtime uses an in-process discarding exporter so
    // spans still carry valid W3C context for propagation. External providers
    // are supplied through otel_sdk.h.
    std::string otlp_endpoint;

    bool enable_trace = true;
    bool propagate_trace_context = true;
    bool propagate_baggage = true;
    bool trust_x_forwarded_for = false;
    MessageEvents message_events;

    // SDK provider knobs used when the adapter creates its own SDK provider.
    double trace_sample_ratio = 1.0;
    std::size_t max_queue_size = 2048;
    std::chrono::milliseconds schedule_delay{5000};
    std::size_t max_export_batch_size = 512;

    // Filters (Go WithFilter): return false to skip instrumentation.
    std::function<bool(const ServerExchangeInfo &)> server_filter;
    std::function<bool(const ClientExchangeInfo &)> client_filter;

    // Go WithPublicEndpointFn: a true result starts a new root server span and
    // records any valid incoming remote span context as a link.
    std::function<bool(const ServerExchangeInfo &)> public_endpoint_fn;
    // Go WithClientIP / client.address override; empty/absent falls back to
    // X-Forwarded-For (when trust_x_forwarded_for) then the peer address.
    std::function<std::string(const ServerExchangeInfo &)> client_address_fn;
    // Go WithServerName: reserved for server metrics (Phase 3).
    std::string server_name;

    // Go SpanNameFormatter: server formatter is called at start and again at
    // finish when a route template is available; client formatter at start.
    std::function<std::string(const ServerExchangeInfo &)> server_span_name;
    std::function<std::string(const ClientExchangeInfo &)> client_span_name;

    // Go WithSpanOptions equivalent: append arbitrary span attributes.
    std::function<void(const ServerExchangeInfo &, std::vector<Attribute> &)> server_attributes;
    std::function<void(const ClientExchangeInfo &, std::vector<Attribute> &)> client_attributes;
    // Go WithClientTrace equivalent (phase callbacks on the client executor).
    std::function<void(const ClientExchangeInfo &, const ClientTraceEvent &)> client_trace;
    // OTel log bridge: append source location attributes (Go WithSource).
    bool log_include_source = true;

    // Go Labeler equivalent for metrics attributes (evaluated at exchange
    // start like the Go Labeler; spans use the separate callbacks above).
    std::function<void(const ServerExchangeInfo &, std::vector<Attribute> &)> server_metric_attributes;
    std::function<void(const ClientExchangeInfo &, std::vector<Attribute> &)> client_metric_attributes;

    // Go OTEL_GO_X_HTTP_METRICS_OPTIN equivalents (independently opt-in).
    bool enable_server_request_body_size_metrics = false;
    bool enable_server_response_body_size_metrics = false;
    bool enable_client_active_requests = false;
    bool enable_client_request_body_size_metrics = false;
    // Go OTEL_GO_X_HTTP_METRIC_ATTRIBUTES_OPTIN=url.scheme equivalent.
    bool record_url_scheme = false;
};

class SdkHandles;

class OTelRuntime {
  public:
    struct Impl;

    explicit OTelRuntime(OTelOptions options = {});
    ~OTelRuntime();
    OTelRuntime(const OTelRuntime &) = delete;
    OTelRuntime &operator=(const OTelRuntime &) = delete;
    OTelRuntime(OTelRuntime &&) = delete;
    OTelRuntime &operator=(OTelRuntime &&) = delete;

    [[nodiscard]] std::shared_ptr<ServerObserver> server_observer();
    [[nodiscard]] std::shared_ptr<ClientObserver> client_observer();
    [[nodiscard]] std::shared_ptr<LogSink> log_sink();

    // Flush/shutdown the underlying SDK tracer provider (explicit lifecycle,
    // like the application calling provider.ForceFlush/Shutdown in Go).
    void flush() noexcept;
    void shutdown() noexcept;

  private:
    explicit OTelRuntime(std::shared_ptr<Impl> impl);
    std::shared_ptr<Impl> m_impl;
    friend std::shared_ptr<OTelRuntime> make_runtime(OTelOptions options, SdkHandles handles);
};

[[nodiscard]] std::shared_ptr<OTelRuntime> make_runtime(OTelOptions options = {});
[[nodiscard]] std::shared_ptr<ServerObserver> make_server_observer(OTelOptions options = {});
[[nodiscard]] std::shared_ptr<ClientObserver> make_client_observer(OTelOptions options = {});
[[nodiscard]] std::shared_ptr<LogSink> make_log_sink(OTelOptions options = {});

struct TraceFields {
    std::string trace_id;
    std::string span_id;
    std::string trace_flags;
    [[nodiscard]] bool valid() const noexcept { return !trace_id.empty() && !span_id.empty(); }
};

// Reads the local server span identifiers populated by the OTel server
// observer. Returns nullopt when tracing is disabled or no local span was
// created; Request::user_context() carries the propagation context separately.
[[nodiscard]] std::optional<TraceFields> trace_fields(const Request &req) noexcept;
// Adds trace_id/span_id/trace_flags to the request's LogFields state so
// access_log and OtelLogSink can correlate records with the active trace.
void attach_trace_log_fields(Request &req);

// Opt-in equivalent of Go's OTEL_GO_X_HTTP_METRICS_OPTIN /
// OTEL_GO_X_HTTP_METRIC_ATTRIBUTES_OPTIN environment variables. Unset variables
// leave the explicit OTelOptions unchanged.
inline OTelOptions &apply_environment_opt_ins(OTelOptions &options,
                                              const char *metrics_env = "OTEL_GO_X_HTTP_METRICS_OPTIN",
                                              const char *attributes_env = "OTEL_GO_X_HTTP_METRIC_ATTRIBUTES_OPTIN") {
    const auto for_each_token = [](const char *value, const auto &fn) {
        if (value == nullptr) {
            return;
        }
        std::string_view text(value);
        std::size_t pos = 0;
        while (pos <= text.size()) {
            const std::size_t comma = text.find(',', pos);
            std::string_view token =
                text.substr(pos, comma == std::string_view::npos ? std::string_view::npos : comma - pos);
            while (!token.empty() && (token.front() == ' ' || token.front() == '\t')) {
                token.remove_prefix(1);
            }
            while (!token.empty() && (token.back() == ' ' || token.back() == '\t')) {
                token.remove_suffix(1);
            }
            if (!token.empty()) {
                fn(token);
            }
            if (comma == std::string_view::npos) {
                break;
            }
            pos = comma + 1;
        }
    };
    for_each_token(metrics_env != nullptr ? std::getenv(metrics_env) : nullptr, [&options](std::string_view token) {
        if (token == "http.server.request.body.size") {
            options.enable_server_request_body_size_metrics = true;
        } else if (token == "http.server.response.body.size") {
            options.enable_server_response_body_size_metrics = true;
        } else if (token == "http.client.request.body.size") {
            options.enable_client_request_body_size_metrics = true;
        } else if (token == "http.client.active_requests") {
            options.enable_client_active_requests = true;
        }
    });
    for_each_token(attributes_env != nullptr ? std::getenv(attributes_env) : nullptr,
                   [&options](std::string_view token) {
                       if (token == "url.scheme") {
                           options.record_url_scheme = true;
                       }
                   });
    return options;
}

// Go otelhttp/filters equivalents (request-level predicates).
namespace filters {

inline std::string_view method_name(const ServerExchangeInfo &info) noexcept {
    return info.method_token.empty() ? to_string(info.method) : info.method_token;
}
inline std::string_view method_name(const ClientExchangeInfo &info) noexcept {
    return info.method_token.empty() ? to_string(info.method) : info.method_token;
}

inline std::function<bool(const ServerExchangeInfo &)> server_method(std::string method) {
    return [method = std::move(method)](const ServerExchangeInfo &info) { return method_name(info) == method; };
}
inline std::function<bool(const ClientExchangeInfo &)> client_method(std::string method) {
    return [method = std::move(method)](const ClientExchangeInfo &info) { return method_name(info) == method; };
}
inline std::function<bool(const ServerExchangeInfo &)> server_path(std::string path) {
    return [path = std::move(path)](const ServerExchangeInfo &info) { return info.path == path; };
}
inline std::function<bool(const ClientExchangeInfo &)> client_path(std::string path) {
    return [path = std::move(path)](const ClientExchangeInfo &info) {
        const std::string_view target(info.path_query);
        return target.substr(0, target.find('?')) == path;
    };
}
inline std::function<bool(const ServerExchangeInfo &)> server_host(std::string host) {
    return [host = std::move(host)](const ServerExchangeInfo &info) { return info.authority == host; };
}
inline std::function<bool(const ClientExchangeInfo &)> client_host(std::string host) {
    return [host = std::move(host)](const ClientExchangeInfo &info) { return info.authority == host; };
}
inline std::function<bool(const ServerExchangeInfo &)> server_query(std::string query) {
    return [query = std::move(query)](const ServerExchangeInfo &info) { return info.query == query; };
}
inline std::function<bool(const ClientExchangeInfo &)> client_query(std::string query) {
    return [query = std::move(query)](const ClientExchangeInfo &info) {
        const std::string_view target(info.path_query);
        const std::size_t q = target.find('?');
        return (q == std::string_view::npos ? std::string_view{} : target.substr(q + 1)) == query;
    };
}

} // namespace filters

} // namespace simple_http::otel

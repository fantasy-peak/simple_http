#pragma once

// Optional OpenTelemetry adapter implementation (single-TU header-only, like
// stb/doctest). Include this header in exactly one application translation
// unit. It is the only place that parses the OTel C++ API/SDK headers; public
// simple_http headers and applications that do not use OTel never see them.
//
// To enable the built-in OTLP/HTTP exporter branch, define
// SIMPLE_HTTP_OTEL_OTLP_HTTP=1 before including this header and link the OTel
// OTLP HTTP exporter libraries. Without it, supply a TracerProvider through
// simple_http/otel/otel_sdk.h or use an empty otlp_endpoint.

#include "simple_http/http/request.h"
#include "simple_http/otel/otel.h"
#include "simple_http/otel/otel_sdk.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <typeinfo>
#include <utility>
#include <vector>

#include <opentelemetry/baggage/propagation/baggage_propagator.h>
#include <opentelemetry/common/key_value_iterable_view.h>
#include <opentelemetry/context/context.h>
#include <opentelemetry/context/propagation/composite_propagator.h>
#include <opentelemetry/context/propagation/text_map_propagator.h>
#include <opentelemetry/logs/log_record.h>
#include <opentelemetry/logs/logger.h>
#include <opentelemetry/logs/logger_provider.h>
#include <opentelemetry/logs/noop.h>
#include <opentelemetry/logs/severity.h>
#include <opentelemetry/metrics/meter.h>
#include <opentelemetry/metrics/meter_provider.h>
#include <opentelemetry/metrics/noop.h>
#include <opentelemetry/metrics/sync_instruments.h>
#include <opentelemetry/sdk/common/attribute_utils.h>
#include <opentelemetry/sdk/common/exporter_utils.h>
#include <opentelemetry/sdk/logs/batch_log_record_processor_factory.h>
#include <opentelemetry/sdk/logs/batch_log_record_processor_options.h>
#include <opentelemetry/sdk/logs/exporter.h>
#include <opentelemetry/sdk/logs/logger_provider.h>
#include <opentelemetry/sdk/logs/logger_provider_factory.h>
#include <opentelemetry/sdk/logs/read_write_log_record.h>
#include <opentelemetry/sdk/metrics/aggregation/aggregation_config.h>
#include <opentelemetry/sdk/metrics/instruments.h>
#include <opentelemetry/sdk/metrics/meter_provider.h>
#include <opentelemetry/sdk/metrics/meter_provider_factory.h>
#include <opentelemetry/sdk/metrics/view/instrument_selector.h>
#include <opentelemetry/sdk/metrics/view/meter_selector.h>
#include <opentelemetry/sdk/metrics/view/view.h>
#include <opentelemetry/sdk/metrics/view/view_registry.h>
#include <opentelemetry/sdk/resource/resource.h>
#include <opentelemetry/sdk/trace/batch_span_processor_factory.h>
#include <opentelemetry/sdk/trace/batch_span_processor_options.h>
#include <opentelemetry/sdk/trace/exporter.h>
#include <opentelemetry/sdk/trace/processor.h>
#include <opentelemetry/sdk/trace/sampler.h>
#include <opentelemetry/sdk/trace/samplers/always_off_factory.h>
#include <opentelemetry/sdk/trace/samplers/always_on_factory.h>
#include <opentelemetry/sdk/trace/samplers/parent_factory.h>
#include <opentelemetry/sdk/trace/samplers/trace_id_ratio_factory.h>
#include <opentelemetry/sdk/trace/simple_processor_factory.h>
#include <opentelemetry/sdk/trace/span_data.h>
#include <opentelemetry/sdk/trace/tracer_provider.h>
#include <opentelemetry/sdk/trace/tracer_provider_factory.h>
#include <opentelemetry/trace/context.h>
#include <opentelemetry/trace/propagation/http_trace_context.h>
#include <opentelemetry/trace/span.h>
#include <opentelemetry/trace/span_context_kv_iterable_view.h>
#include <opentelemetry/trace/span_metadata.h>
#include <opentelemetry/trace/span_startoptions.h>
#include <opentelemetry/trace/tracer.h>
#include <opentelemetry/trace/tracer_provider.h>
#include <opentelemetry/version.h>

#if defined(SIMPLE_HTTP_OTEL_OTLP_HTTP) && SIMPLE_HTTP_OTEL_OTLP_HTTP
#define SIMPLE_HTTP_OTEL_HAVE_OTLP_HTTP 1
#include <opentelemetry/exporters/otlp/otlp_http_exporter_factory.h>
#include <opentelemetry/exporters/otlp/otlp_http_exporter_options.h>
#endif

#include "simple_http/core/http_field.h"
#include "simple_http/core/http_version.h"
#include "simple_http/core/url_parse.h"
#include "simple_http/core/version.h"

namespace simple_http::otel {

namespace {

namespace ot = opentelemetry;
using ot::common::AttributeValue;
using ot::common::KeyValueIterableView;
using ot::common::SteadyTimestamp;
using ot::common::SystemTimestamp;
using ot::context::Context;
using ot::context::propagation::TextMapCarrier;
using ot::context::propagation::TextMapPropagator;
using ot::metrics::Histogram;
using ot::metrics::Meter;
using ot::metrics::MeterProvider;
using ot::metrics::UpDownCounter;
using ot::trace::EndSpanOptions;
using ot::trace::Span;
using ot::trace::SpanContext;
using ot::trace::SpanContextKeyValueIterableView;
using ot::trace::SpanKind;
using ot::trace::StartSpanOptions;
using ot::trace::StatusCode;
using ot::trace::Tracer;
using ot::trace::TracerProvider;

using AttrPair = std::pair<ot::nostd::string_view, AttributeValue>;
using LinkAttrs = std::vector<AttrPair>;
using LinkPair = std::pair<SpanContext, LinkAttrs>;

constexpr std::array<std::string_view, 9> kStandardMethods{"GET",     "HEAD",    "POST",  "PUT",  "DELETE",
                                                           "CONNECT", "OPTIONS", "TRACE", "PATCH"};

bool is_standard_method(std::string_view token) noexcept {
    return std::find(kStandardMethods.begin(), kStandardMethods.end(), token) != kStandardMethods.end();
}

struct NormalizedMethod {
    std::string token;
    std::string attribute;
    std::string original;
    bool has_original = false;
    bool known = false;
};

std::string ascii_upper(std::string_view value) {
    std::string out;
    out.reserve(value.size());
    for (const char c : value) {
        const unsigned char u = static_cast<unsigned char>(c);
        out.push_back((u >= 'a' && u <= 'z') ? static_cast<char>(u - 'a' + 'A') : c);
    }
    return out;
}

NormalizedMethod normalize_method(Method method, std::string_view token) {
    NormalizedMethod out;
    if (token.empty()) {
        token = to_string(method);
    }
    out.token = std::string(token);
    if (is_standard_method(token)) {
        out.known = true;
        out.attribute = out.token;
        return out;
    }
    const std::string upper = ascii_upper(token);
    if (is_standard_method(upper)) {
        // Go semconv: lowercase spellings of standard methods normalize to the
        // canonical token while preserving http.request.method_original.
        out.known = true;
        out.attribute = upper;
        out.original = out.token;
        out.has_original = true;
        return out;
    }
    out.attribute = "_OTHER";
    if (!out.token.empty()) {
        out.original = out.token;
        out.has_original = true;
    }
    return out;
}

std::string_view trim_ows(std::string_view value) noexcept {
    while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) {
        value.remove_prefix(1);
    }
    while (!value.empty() && (value.back() == ' ' || value.back() == '\t')) {
        value.remove_suffix(1);
    }
    return value;
}

bool is_sensitive_query_key(std::string_view key) noexcept {
    static constexpr std::array<std::string_view, 5> kSensitive{"x-amz-signature", "x-amz-credential",
                                                                "x-amz-security-token", "sig", "x-goog-signature"};
    for (const auto item : kSensitive) {
        if (key.size() == item.size()) {
            bool equal = true;
            for (std::size_t i = 0; i < key.size(); ++i) {
                const unsigned char c = static_cast<unsigned char>(key[i]);
                const char lower = (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : static_cast<char>(c);
                if (lower != item[i]) {
                    equal = false;
                    break;
                }
            }
            if (equal) {
                return true;
            }
        }
    }
    return false;
}

std::string redact_query(std::string_view query) {
    std::string out;
    std::size_t pos = 0;
    bool first = true;
    while (pos <= query.size()) {
        const std::size_t amp = query.find('&', pos);
        const std::string_view part =
            query.substr(pos, amp == std::string_view::npos ? std::string_view::npos : amp - pos);
        if (!first) {
            out.push_back('&');
        }
        first = false;
        const std::size_t eq = part.find('=');
        const std::string_view key = trim_ows(part.substr(0, eq));
        if (is_sensitive_query_key(key) && eq != std::string_view::npos) {
            out.append(key);
            out += "=REDACTED";
        } else {
            out.append(part);
        }
        if (amp == std::string_view::npos) {
            break;
        }
        pos = amp + 1;
    }
    return out;
}

std::string redact_path_query(std::string_view path_query) {
    const std::size_t q = path_query.find('?');
    if (q == std::string_view::npos) {
        return std::string(path_query);
    }
    std::string out(path_query.substr(0, q + 1));
    out += redact_query(path_query.substr(q + 1));
    return out;
}

struct SplitHostPort {
    std::string host;
    std::uint16_t port = 0;
    bool has_port = false;
};

SplitHostPort split_host_port(std::string_view value, std::uint16_t default_port) {
    SplitHostPort out;
    if (value.empty()) {
        out.port = default_port;
        return out;
    }
    std::string_view host = value;
    std::string_view port;
    if (value.front() == '[') {
        const std::size_t close = value.find(']');
        if (close != std::string_view::npos) {
            host = value.substr(1, close - 1);
            if (close + 1 < value.size() && value[close + 1] == ':') {
                port = value.substr(close + 2);
            }
        }
    } else if (const std::size_t colon = value.rfind(':');
               colon != std::string_view::npos && value.find(':') == colon) {
        host = value.substr(0, colon);
        port = value.substr(colon + 1);
    }
    out.host = std::string(host);
    if (!port.empty()) {
        std::uint32_t parsed = 0;
        const auto [ptr, ec] = std::from_chars(port.data(), port.data() + port.size(), parsed);
        if (ec == std::errc{} && ptr == port.data() + port.size() && parsed > 0 && parsed <= 65535) {
            out.port = static_cast<std::uint16_t>(parsed);
            out.has_port = true;
        }
    }
    if (!out.has_port) {
        out.port = default_port;
    }
    return out;
}

std::uint16_t default_port_for(std::string_view scheme, bool tls) noexcept {
    return (tls || scheme == "https" || scheme == "wss") ? 443 : 80;
}

bool scheme_is_tls(std::string_view scheme) noexcept { return scheme == "https" || scheme == "wss"; }

// Go semconv's requiredHTTPPort: default ports are omitted from span/metric
// server.port attributes; only explicit non-default ports are kept.
std::uint16_t required_http_port(bool tls, const SplitHostPort &host_port) noexcept {
    if (!host_port.has_port || host_port.port == 0) {
        return 0;
    }
    const std::uint16_t default_port = tls ? 443 : 80;
    return host_port.port == default_port ? 0 : host_port.port;
}

std::string protocol_version(Version version) {
    switch (version) {
    case Version::Http1:
        return "1.0";
    case Version::Http11:
        return "1.1";
    case Version::Http2:
        return "2";
    case Version::Http3:
        return "3";
    }
    return "1.1";
}

// Owns strings referenced by nostd::string_view attribute entries during
// StartSpan. The SDK copies all attributes synchronously.
class AttributeBuilder {
  public:
    void str(std::string_view key, std::string_view value) {
        values_.emplace_back(value);
        const std::string &stored = values_.back();
        entries_.emplace_back(ot::nostd::string_view(key.data(), key.size()),
                              ot::nostd::string_view(stored.data(), stored.size()));
    }
    void i64(std::string_view key, std::int64_t value) {
        entries_.emplace_back(ot::nostd::string_view(key.data(), key.size()), value);
    }
    void boolean(std::string_view key, bool value) {
        entries_.emplace_back(ot::nostd::string_view(key.data(), key.size()), value);
    }
    void real(std::string_view key, double value) {
        entries_.emplace_back(ot::nostd::string_view(key.data(), key.size()), value);
    }

    std::deque<std::string> values_;
    LinkAttrs entries_;
};

void set_attribute(Span &span, const Attribute &attribute) noexcept {
    try {
        const ot::nostd::string_view key(attribute.key.data(), attribute.key.size());
        if (const auto *value = std::get_if<bool>(&attribute.value)) {
            span.SetAttribute(key, *value);
        } else if (const auto *value = std::get_if<std::int64_t>(&attribute.value)) {
            span.SetAttribute(key, *value);
        } else if (const auto *value = std::get_if<double>(&attribute.value)) {
            span.SetAttribute(key, *value);
        } else if (const auto *value = std::get_if<std::string>(&attribute.value)) {
            span.SetAttribute(key, ot::nostd::string_view(value->data(), value->size()));
        }
    } catch (...) {
    }
}

void apply_custom_attributes(Span &span, const std::vector<Attribute> &attributes) noexcept {
    for (const auto &attribute : attributes) {
        set_attribute(span, attribute);
    }
}

// Reuses the same storage-view approach as AttributeBuilder for metrics APIs.
class MetricsAttributeBuilder : public AttributeBuilder {
  public:
    void append(const std::vector<Attribute> &attributes) {
        for (const auto &attribute : attributes) {
            if (const auto *value = std::get_if<bool>(&attribute.value)) {
                boolean(attribute.key, *value);
            } else if (const auto *value = std::get_if<std::int64_t>(&attribute.value)) {
                i64(attribute.key, *value);
            } else if (const auto *value = std::get_if<double>(&attribute.value)) {
                real(attribute.key, *value);
            } else if (const auto *value = std::get_if<std::string>(&attribute.value)) {
                str(attribute.key, *value);
            }
        }
    }
};

template <class T>
void record_histogram(Histogram<T> *histogram, T value, const AttributeBuilder &attributes) noexcept {
    if (histogram == nullptr) {
        return;
    }
    try {
        const KeyValueIterableView<LinkAttrs> view{attributes.entries_};
        const Context context;
        histogram->Record(value, view, context);
    } catch (...) {
    }
}

void add_updown(UpDownCounter<std::int64_t> *counter, std::int64_t delta, const AttributeBuilder &attributes) noexcept {
    if (counter == nullptr) {
        return;
    }
    try {
        const KeyValueIterableView<LinkAttrs> view{attributes.entries_};
        const Context context;
        counter->Add(delta, view, context);
    } catch (...) {
    }
}

constexpr std::array<double, 14> kDurationBuckets{0.005, 0.01, 0.025, 0.05, 0.075, 0.1, 0.25,
                                                  0.5,   0.75, 1,     2.5,  5,     7.5, 10};

std::unique_ptr<ot::sdk::metrics::ViewRegistry> make_metric_views() {
    auto views = std::make_unique<ot::sdk::metrics::ViewRegistry>();
    const auto add_duration_view = [&views](const char *name, const char *description) {
        auto config = std::make_shared<ot::sdk::metrics::HistogramAggregationConfig>();
        config->boundaries_.assign(kDurationBuckets.begin(), kDurationBuckets.end());
        views->AddView(std::make_unique<ot::sdk::metrics::InstrumentSelector>(
                           ot::sdk::metrics::InstrumentType::kHistogram, name, "s"),
                       std::make_unique<ot::sdk::metrics::MeterSelector>("simple_http", SIMPLE_HTTP_VERSION_STR, ""),
                       std::make_unique<ot::sdk::metrics::View>(name, description,
                                                                ot::sdk::metrics::AggregationType::kHistogram, config));
    };
    add_duration_view("http.server.request.duration", "Duration of HTTP server requests.");
    add_duration_view("http.client.request.duration", "Duration of HTTP client requests.");
    return views;
}

// Maps a shared_ptr<void> created by this adapter back to its box. The custom
// deleter acts as a safe runtime tag: get_deleter only succeeds for pointers
// that this adapter allocated, so arbitrary application user_context values
// are ignored rather than reinterpret-cast.
struct OtelContextBox {
    Context context;
};
struct OtelContextDeleter {
    void operator()(void *ptr) const noexcept { delete static_cast<OtelContextBox *>(ptr); }
};

std::shared_ptr<void> make_context_token(Context context) {
    auto box = std::make_unique<OtelContextBox>(OtelContextBox{std::move(context)});
    // Release before handing ownership to shared_ptr: if control-block
    // allocation throws, shared_ptr invokes the deleter, and the unique_ptr
    // must no longer own the same pointer.
    void *raw = box.release();
    return std::shared_ptr<void>(raw, OtelContextDeleter{});
}

OtelContextBox *context_box(const std::shared_ptr<void> &token) noexcept {
    if (!token || std::get_deleter<OtelContextDeleter>(token) == nullptr) {
        return nullptr;
    }
    return static_cast<OtelContextBox *>(token.get());
}

class HeadersCarrier final : public TextMapCarrier {
  public:
    explicit HeadersCarrier(const Headers &headers) noexcept : m_read(&headers), m_write(nullptr) {}
    explicit HeadersCarrier(Headers &headers) noexcept : m_read(&headers), m_write(&headers) {}

    ot::nostd::string_view Get(ot::nostd::string_view key) const noexcept override {
        const std::string_view name(key.data(), key.size());
        const auto value = m_read->get(name);
        if (!value.has_value()) {
            return {};
        }
        return ot::nostd::string_view(value->data(), value->size());
    }

    void Set(ot::nostd::string_view key, ot::nostd::string_view value) noexcept override {
        if (m_write == nullptr) {
            return;
        }
        try {
            std::string name(key.data(), key.size());
            const std::string_view name_view(name);
            m_write->erase(name_view);
            m_write->add(std::move(name), std::string(value.data(), value.size()));
        } catch (...) {
        }
    }

  private:
    const Headers *m_read;
    Headers *m_write;
};

void apply_parent_and_times(StartSpanOptions &options, SpanKind kind, const std::optional<SpanContext> &parent,
                            std::chrono::steady_clock::time_point started) {
    options.kind = kind;
    if (parent.has_value() && parent->IsValid()) {
        options.parent = *parent;
    } else {
        Context root;
        root = root.SetValue(ot::trace::kIsRootSpanKey, true);
        options.parent = root;
    }
    const auto now_system = std::chrono::system_clock::now();
    const auto now_steady = std::chrono::steady_clock::now();
    if (started <= now_steady) {
        const auto elapsed = now_steady - started;
        const auto elapsed_system = std::chrono::duration_cast<std::chrono::system_clock::duration>(elapsed);
        options.start_system_time = SystemTimestamp(now_system - elapsed_system);
        options.start_steady_time = SteadyTimestamp(started);
    }
}

template <typename T>
void invoke_user_attributes(const std::function<void(const T &, std::vector<Attribute> &)> &fn, const T &info,
                            std::vector<Attribute> &out) noexcept {
    if (!fn) {
        return;
    }
    try {
        fn(info, out);
    } catch (...) {
    }
}

std::string error_type_for(const Error &ec) {
    if (!ec) {
        return {};
    }
    if (ec == std::errc::timed_out) {
        return "timeout";
    }
    if (ec == std::errc::operation_canceled) {
        return "canceled";
    }
    if (ec == std::errc::connection_refused) {
        return "connection_refused";
    }
    if (ec == std::errc::connection_reset) {
        return "connection_reset";
    }
    if (ec == std::errc::connection_aborted) {
        return "connection_aborted";
    }
    if (ec == std::errc::host_unreachable) {
        return "host_unreachable";
    }
    if (ec == std::errc::network_unreachable) {
        return "network_unreachable";
    }
    if (ec == std::errc::broken_pipe) {
        return "broken_pipe";
    }
    return std::string(ec.category().name()) + ":" + std::to_string(ec.value());
}

} // namespace

struct OTelRuntime::Impl {
    OTelOptions options;
    std::shared_ptr<TracerProvider> provider;
    ot::nostd::shared_ptr<Tracer> tracer;
    std::unique_ptr<TextMapPropagator> propagator;
    std::shared_ptr<MeterProvider> meter_provider;
    ot::nostd::shared_ptr<Meter> meter;
    std::shared_ptr<ot::logs::LoggerProvider> logger_provider;
    ot::nostd::shared_ptr<ot::logs::Logger> logger;
    ot::nostd::unique_ptr<Histogram<double>> server_request_duration;
    ot::nostd::unique_ptr<Histogram<double>> client_request_duration;
    ot::nostd::unique_ptr<Histogram<std::uint64_t>> server_request_body_size;
    ot::nostd::unique_ptr<Histogram<std::uint64_t>> server_response_body_size;
    ot::nostd::unique_ptr<Histogram<std::uint64_t>> client_request_body_size;
    ot::nostd::unique_ptr<UpDownCounter<std::int64_t>> client_active_requests;
    bool owns_provider = false;
    bool owns_meter_provider = false;
    bool owns_logger_provider = false;
    std::atomic<bool> shut_down{false};
    std::mutex lifecycle_mutex;
    // Observer/log callbacks take a short shared activity lease. shutdown()
    // waits for in-flight leases before calling provider Shutdown(), closing
    // the TOCTOU between the shut_down check and the SDK call.
    std::mutex callback_mutex;
    std::condition_variable callback_cv;
    std::uint32_t callback_inflight{0};

    void flush() noexcept {
        try {
            std::lock_guard lock(lifecycle_mutex);
            if (shut_down.load(std::memory_order_acquire)) {
                return;
            }
            if (auto *sdk = dynamic_cast<ot::sdk::trace::TracerProvider *>(provider.get())) {
                (void)sdk->ForceFlush();
            }
            if (auto *sdk = dynamic_cast<ot::sdk::metrics::MeterProvider *>(meter_provider.get())) {
                (void)sdk->ForceFlush();
            }
            if (auto *sdk = dynamic_cast<ot::sdk::logs::LoggerProvider *>(logger_provider.get())) {
                (void)sdk->ForceFlush();
            }
        } catch (...) {
        }
    }

    void shutdown() noexcept {
        try {
            std::lock_guard lock(lifecycle_mutex);
            if (shut_down.exchange(true, std::memory_order_acq_rel)) {
                return;
            }
            {
                std::unique_lock callback_lock(callback_mutex);
                callback_cv.wait(callback_lock, [this] { return callback_inflight == 0; });
            }
            if (auto *sdk = dynamic_cast<ot::sdk::trace::TracerProvider *>(provider.get())) {
                (void)sdk->Shutdown();
            }
            if (auto *sdk = dynamic_cast<ot::sdk::metrics::MeterProvider *>(meter_provider.get())) {
                (void)sdk->Shutdown();
            }
            if (auto *sdk = dynamic_cast<ot::sdk::logs::LoggerProvider *>(logger_provider.get())) {
                (void)sdk->Shutdown();
            }
        } catch (...) {
            shut_down.store(true, std::memory_order_release);
        }
    }

    ~Impl() {
        if (owns_provider || owns_meter_provider || owns_logger_provider) {
            shutdown();
        }
    }
};

class OtelCallbackGuard {
  public:
    explicit OtelCallbackGuard(OTelRuntime::Impl &impl) noexcept {
        std::lock_guard lock(impl.callback_mutex);
        if (!impl.shut_down.load(std::memory_order_acquire)) {
            ++impl.callback_inflight;
            m_impl = &impl;
        }
    }
    OtelCallbackGuard(const OtelCallbackGuard &) = delete;
    OtelCallbackGuard &operator=(const OtelCallbackGuard &) = delete;
    ~OtelCallbackGuard() {
        if (m_impl != nullptr) {
            std::lock_guard lock(m_impl->callback_mutex);
            if (--m_impl->callback_inflight == 0) {
                m_impl->callback_cv.notify_all();
            }
        }
    }
    [[nodiscard]] explicit operator bool() const noexcept { return m_impl != nullptr; }

  private:
    OTelRuntime::Impl *m_impl = nullptr;
};

namespace {

class DiscardLogExporter final : public ot::sdk::logs::LogRecordExporter {
  public:
    std::unique_ptr<ot::sdk::logs::Recordable> MakeRecordable() noexcept override {
        return std::make_unique<ot::sdk::logs::ReadWriteLogRecord>();
    }
    ot::sdk::common::ExportResult
    Export(const ot::nostd::span<std::unique_ptr<ot::sdk::logs::Recordable>> &) noexcept override {
        return ot::sdk::common::ExportResult::kSuccess;
    }
    bool ForceFlush(std::chrono::microseconds) noexcept override { return true; }
    bool Shutdown(std::chrono::microseconds) noexcept override { return true; }
};

class DiscardSpanExporter final : public ot::sdk::trace::SpanExporter {
  public:
    std::unique_ptr<ot::sdk::trace::Recordable> MakeRecordable() noexcept override {
        return std::unique_ptr<ot::sdk::trace::Recordable>(new ot::sdk::trace::SpanData());
    }
    ot::sdk::common::ExportResult
    Export(const ot::nostd::span<std::unique_ptr<ot::sdk::trace::Recordable>> &) noexcept override {
        return ot::sdk::common::ExportResult::kSuccess;
    }
    bool ForceFlush(std::chrono::microseconds) noexcept override { return true; }
    bool Shutdown(std::chrono::microseconds) noexcept override { return true; }
};

ot::sdk::resource::Resource build_resource(const OTelOptions &options) {
    ot::sdk::resource::ResourceAttributes attributes;
    attributes["service.name"] = options.service_name;
    if (!options.service_version.empty()) {
        attributes["service.version"] = options.service_version;
    }
    for (const auto &[key, value] : options.resource_attributes) {
        attributes[key] = value;
    }
    return ot::sdk::resource::Resource::Create(attributes);
}

std::unique_ptr<ot::sdk::trace::Sampler> build_sampler(double ratio) {
    std::unique_ptr<ot::sdk::trace::Sampler> root;
    if (ratio >= 1.0) {
        root = ot::sdk::trace::AlwaysOnSamplerFactory::Create();
    } else if (ratio <= 0.0) {
        root = ot::sdk::trace::AlwaysOffSamplerFactory::Create();
    } else {
        root = ot::sdk::trace::TraceIdRatioBasedSamplerFactory::Create(ratio);
    }
    // OTel's default is ParentBased(AlwaysOn): respect a valid parent's
    // sampling decision and use `ratio` only for root spans.
    return ot::sdk::trace::ParentBasedSamplerFactory::Create(std::shared_ptr<ot::sdk::trace::Sampler>(std::move(root)));
}

std::unique_ptr<TextMapPropagator> build_propagator(const OTelOptions &options) {
    if (!options.propagate_trace_context && !options.propagate_baggage) {
        return nullptr;
    }
    if (options.propagate_trace_context && options.propagate_baggage) {
        std::vector<std::unique_ptr<TextMapPropagator>> propagators;
        propagators.push_back(std::make_unique<ot::trace::propagation::HttpTraceContext>());
        propagators.push_back(std::make_unique<ot::baggage::propagation::BaggagePropagator>());
        return std::make_unique<ot::context::propagation::CompositePropagator>(std::move(propagators));
    }
    if (options.propagate_trace_context) {
        return std::make_unique<ot::trace::propagation::HttpTraceContext>();
    }
    return std::make_unique<ot::baggage::propagation::BaggagePropagator>();
}

void init_metric_instruments(OTelRuntime::Impl &impl) {
    if (!impl.meter_provider) {
        return;
    }
    impl.meter = impl.meter_provider->GetMeter("simple_http", SIMPLE_HTTP_VERSION_STR);
    if (!impl.meter) {
        return;
    }
    const auto &opts = impl.options;
    impl.server_request_duration =
        impl.meter->CreateDoubleHistogram("http.server.request.duration", "Duration of HTTP server requests.", "s");
    impl.client_request_duration =
        impl.meter->CreateDoubleHistogram("http.client.request.duration", "Duration of HTTP client requests.", "s");
    if (opts.enable_server_request_body_size_metrics) {
        impl.server_request_body_size = impl.meter->CreateUInt64Histogram("http.server.request.body.size",
                                                                          "Size of HTTP server request bodies.", "By");
    }
    if (opts.enable_server_response_body_size_metrics) {
        impl.server_response_body_size = impl.meter->CreateUInt64Histogram(
            "http.server.response.body.size", "Size of HTTP server response bodies.", "By");
    }
    if (opts.enable_client_request_body_size_metrics) {
        impl.client_request_body_size = impl.meter->CreateUInt64Histogram("http.client.request.body.size",
                                                                          "Size of HTTP client request bodies.", "By");
    }
    if (opts.enable_client_active_requests) {
        impl.client_active_requests = impl.meter->CreateInt64UpDownCounter(
            "http.client.active_requests", "Number of active HTTP requests.", "{request}");
    }
}

void init_logger(OTelRuntime::Impl &impl) {
    if (!impl.logger_provider) {
        return;
    }
    impl.logger = impl.logger_provider->GetLogger("simple_http", "simple_http", SIMPLE_HTTP_VERSION_STR);
}

std::shared_ptr<OTelRuntime::Impl> make_default_impl(OTelOptions options) {
    auto impl = std::make_shared<OTelRuntime::Impl>();
    impl->options = std::move(options);
    const auto &opts = impl->options;

    std::unique_ptr<ot::sdk::trace::SpanProcessor> processor;
    if (!opts.otlp_endpoint.empty()) {
#ifdef SIMPLE_HTTP_OTEL_HAVE_OTLP_HTTP
        ot::exporter::otlp::OtlpHttpExporterOptions exporter_options;
        exporter_options.url = opts.otlp_endpoint;
        auto exporter = ot::exporter::otlp::OtlpHttpExporterFactory::Create(exporter_options);
        ot::sdk::trace::BatchSpanProcessorOptions batch;
        batch.max_queue_size = std::max<std::size_t>(1, opts.max_queue_size);
        batch.schedule_delay_millis = opts.schedule_delay;
        batch.max_export_batch_size =
            std::clamp<std::size_t>(std::max<std::size_t>(1, opts.max_export_batch_size), 1, batch.max_queue_size);
        processor = ot::sdk::trace::BatchSpanProcessorFactory::Create(std::move(exporter), batch);
#else
        throw std::runtime_error(
            "simple_http otel: OTLP HTTP exporter was not available when opentelemetry-cpp was built");
#endif
    } else {
        processor = ot::sdk::trace::SimpleSpanProcessorFactory::Create(std::make_unique<DiscardSpanExporter>());
    }
    auto provider = ot::sdk::trace::TracerProviderFactory::Create(std::move(processor), build_resource(opts),
                                                                  build_sampler(opts.trace_sample_ratio));
    impl->provider = std::shared_ptr<TracerProvider>(std::move(provider));
    impl->owns_provider = true;
    impl->tracer = impl->provider->GetTracer("simple_http", SIMPLE_HTTP_VERSION_STR);
    auto meter_provider = ot::sdk::metrics::MeterProviderFactory::Create(make_metric_views(), build_resource(opts));
    impl->meter_provider = std::shared_ptr<MeterProvider>(std::move(meter_provider));
    impl->owns_meter_provider = true;
    init_metric_instruments(*impl);
    {
        auto exporter = std::make_unique<DiscardLogExporter>();
        ot::sdk::logs::BatchLogRecordProcessorOptions batch;
        batch.max_queue_size = std::max<std::size_t>(1, opts.max_queue_size);
        batch.schedule_delay_millis = opts.schedule_delay;
        batch.max_export_batch_size =
            std::clamp<std::size_t>(std::max<std::size_t>(1, opts.max_export_batch_size), 1, batch.max_queue_size);
        auto processor = ot::sdk::logs::BatchLogRecordProcessorFactory::Create(std::move(exporter), batch);
        auto logger_provider = ot::sdk::logs::LoggerProviderFactory::Create(std::move(processor), build_resource(opts));
        impl->logger_provider = std::shared_ptr<ot::logs::LoggerProvider>(std::move(logger_provider));
        impl->owns_logger_provider = true;
        init_logger(*impl);
    }
    impl->propagator = build_propagator(opts);
    return impl;
}

std::shared_ptr<OTelRuntime::Impl> make_sdk_impl(OTelOptions options, SdkHandles handles) {
    auto impl = std::make_shared<OTelRuntime::Impl>();
    impl->options = std::move(options);
    impl->provider = std::move(handles.tracer_provider);
    impl->owns_provider = false;
    if (impl->provider) {
        impl->tracer = impl->provider->GetTracer("simple_http", SIMPLE_HTTP_VERSION_STR);
    } else {
        static const auto noop = std::make_shared<ot::trace::NoopTracerProvider>();
        impl->provider = noop;
        impl->tracer = impl->provider->GetTracer("simple_http", SIMPLE_HTTP_VERSION_STR);
    }
    impl->meter_provider = std::move(handles.meter_provider);
    impl->owns_meter_provider = false;
    if (!impl->meter_provider) {
        static const auto noop_meter = std::make_shared<ot::metrics::NoopMeterProvider>();
        impl->meter_provider = noop_meter;
    }
    init_metric_instruments(*impl);
    impl->logger_provider = std::move(handles.logger_provider);
    impl->owns_logger_provider = false;
    if (!impl->logger_provider) {
        static const auto noop_logger = std::make_shared<ot::logs::NoopLoggerProvider>();
        impl->logger_provider = noop_logger;
    }
    init_logger(*impl);
    impl->propagator = build_propagator(impl->options);
    return impl;
}

struct ServerOtelState {
    std::shared_ptr<OTelRuntime::Impl> impl;
    ot::nostd::shared_ptr<Span> span;
    std::string method_attribute;
    std::string method_original;
    std::string base_span_name;
    std::string route_pattern;
    std::string url_query;
    std::vector<Attribute> metric_custom;
    bool span_ended = false;
};

struct ClientOtelState {
    std::shared_ptr<OTelRuntime::Impl> impl;
    ot::nostd::shared_ptr<Span> span;
    std::string metric_method_attribute;
    std::string metric_host;
    std::uint16_t metric_port = 0;
    std::vector<Attribute> metric_custom;
    std::vector<Attribute> active_metric_attributes;
    bool active_counted = false;
    bool span_ended = false;
};

class OtelServerObserver final : public ServerObserver {
  public:
    explicit OtelServerObserver(std::shared_ptr<OTelRuntime::Impl> impl) : m_impl(std::move(impl)) {}

    bool wants_body_events() const noexcept override {
        return !m_impl->shut_down.load(std::memory_order_acquire) &&
               (m_impl->options.message_events.read || m_impl->options.message_events.write);
    }

    bool on_server_start(ServerExchangeInfo &info) override {
        OtelCallbackGuard callback_guard{*m_impl};
        if (!callback_guard) {
            return false;
        }
        const auto &opts = m_impl->options;
        if (opts.server_filter) {
            try {
                if (!opts.server_filter(info)) {
                    return false;
                }
            } catch (...) {
                return false;
            }
        }

        auto state = std::make_shared<ServerOtelState>();
        state->impl = m_impl;
        struct StartAbortGuard {
            ServerOtelState &state;
            bool committed = false;
            ~StartAbortGuard() {
                if (!committed && state.span && !state.span_ended) {
                    try {
                        if (!state.impl->shut_down.load(std::memory_order_acquire)) {
                            state.span->SetStatus(StatusCode::kError, "observer start failed");
                            state.span->End();
                        }
                    } catch (...) {
                    }
                    state.span_ended = true;
                    state.span = nullptr;
                }
            }
        } abort_guard{*state};
        Context extracted;
        if (m_impl->propagator && info.request_headers != nullptr) {
            HeadersCarrier carrier(*info.request_headers);
            extracted = m_impl->propagator->Extract(carrier, extracted);
        }
        const SpanContext remote = ot::trace::GetSpan(extracted)->GetContext();
        bool public_endpoint = false;
        if (opts.public_endpoint_fn) {
            try {
                public_endpoint = opts.public_endpoint_fn(info);
            } catch (...) {
                public_endpoint = false;
            }
        }

        const auto method = normalize_method(info.method, info.method_token);
        state->method_attribute = method.attribute;
        state->method_original = method.original;
        state->route_pattern = std::string(info.route_pattern);
        state->url_query = redact_query(info.query);
        invoke_user_attributes(opts.server_metric_attributes, info, state->metric_custom);
        const bool has_remote = remote.IsValid();
        const bool use_remote_parent = has_remote && !public_endpoint;
        const bool link_remote = has_remote && public_endpoint;

        if (opts.enable_trace && m_impl->tracer) {
            std::string span_name = method.known ? method.attribute : std::string("HTTP");
            if (opts.server_span_name) {
                try {
                    const auto formatted = opts.server_span_name(info);
                    if (!formatted.empty()) {
                        span_name = formatted;
                    }
                } catch (...) {
                }
            }
            state->base_span_name = span_name;

            AttributeBuilder builder;
            builder.str("http.request.method", method.attribute);
            if (method.has_original) {
                builder.str("http.request.method_original", method.original);
            }
            if (!info.path.empty()) {
                builder.str("url.path", info.path);
            }
            if (!state->url_query.empty()) {
                builder.str("url.query", state->url_query);
            }
            if (!info.scheme.empty()) {
                builder.str("url.scheme", info.scheme);
            }
            if (!info.authority.empty()) {
                const auto authority = split_host_port(info.authority, default_port_for(info.scheme, false));
                if (!authority.host.empty()) {
                    builder.str("server.address", authority.host);
                    const auto port = required_http_port(scheme_is_tls(info.scheme), authority);
                    if (port != 0) {
                        builder.i64("server.port", port);
                    }
                }
            }

            std::string client_address;
            if (opts.client_address_fn) {
                try {
                    client_address = opts.client_address_fn(info);
                } catch (...) {
                    client_address.clear();
                }
            }
            if (client_address.empty() && opts.trust_x_forwarded_for && info.request_headers != nullptr) {
                if (const auto forwarded = info.request_headers->get(field::x_forwarded_for); forwarded.has_value()) {
                    const auto first = forwarded->substr(0, forwarded->find(','));
                    client_address = std::string(trim_ows(first));
                }
            }
            const auto peer = split_host_port(info.peer_address, info.peer_port);
            if (client_address.empty()) {
                client_address = peer.host;
            }
            if (!client_address.empty()) {
                builder.str("client.address", client_address);
            }
            if (!peer.host.empty()) {
                builder.str("network.peer.address", peer.host);
                if (peer.port != 0) {
                    builder.i64("network.peer.port", peer.port);
                }
            }
            builder.str("network.protocol.version", protocol_version(info.version));
            if (info.request_headers != nullptr) {
                if (const auto user_agent = info.request_headers->get(field::user_agent); user_agent.has_value()) {
                    builder.str("user_agent.original", *user_agent);
                }
            }

            StartSpanOptions start_options;
            std::optional<SpanContext> parent;
            if (use_remote_parent) {
                parent = remote;
            }
            apply_parent_and_times(start_options, SpanKind::kServer, parent, info.started);

            std::vector<LinkPair> links;
            if (link_remote) {
                links.emplace_back(remote, LinkAttrs{});
            }
            const KeyValueIterableView<LinkAttrs> attrs_view{builder.entries_};
            const SpanContextKeyValueIterableView<std::vector<LinkPair>> links_view{links};
            state->span = m_impl->tracer->StartSpan(ot::nostd::string_view(span_name.data(), span_name.size()),
                                                    attrs_view, links_view, start_options);
            if (state->span) {
                std::vector<Attribute> custom;
                invoke_user_attributes(opts.server_attributes, info, custom);
                apply_custom_attributes(*state->span, custom);
            }
        }

        Context downstream = extracted;
        if (state->span) {
            const auto span_context = state->span->GetContext();
            if (span_context.IsValid()) {
                downstream = ot::trace::SetSpan(downstream, state->span);
                auto local_span = std::make_shared<ServerLocalSpan>();
                std::array<char, 32> trace_buffer{};
                std::array<char, 16> span_buffer{};
                std::array<char, 2> flags_buffer{};
                span_context.trace_id().ToLowerBase16(ot::nostd::span<char, 32>{trace_buffer});
                span_context.span_id().ToLowerBase16(ot::nostd::span<char, 16>{span_buffer});
                span_context.trace_flags().ToLowerBase16(ot::nostd::span<char, 2>{flags_buffer});
                local_span->trace_id.assign(trace_buffer.data(), trace_buffer.size());
                local_span->span_id.assign(span_buffer.data(), span_buffer.size());
                local_span->trace_flags.assign(flags_buffer.data(), flags_buffer.size());
                info.local_span = std::move(local_span);
            }
        }
        info.user_context = make_context_token(std::move(downstream));
        info.observer_state = state;
        abort_guard.committed = true;
        return true;
    }

    void on_server_finish(const ServerExchangeInfo &info, const ServerExchangeResult &result) override {
        OtelCallbackGuard callback_guard{*m_impl};
        if (!callback_guard) {
            return;
        }
        auto state = std::static_pointer_cast<ServerOtelState>(info.observer_state);
        if (!state || state->span_ended || m_impl->shut_down.load(std::memory_order_acquire)) {
            return;
        }
        state->span_ended = true;
        if (!info.route_pattern.empty()) {
            state->route_pattern = std::string(info.route_pattern);
        }
        if (state->span) {
            auto &span = state->span;
            const auto &opts = state->impl->options;
            // Update the name once the route is known. The formatter may be called
            // a second time (Go RouteMiddleware's late update); default naming
            // follows semconv's "METHOD route".
            if (!info.route_pattern.empty()) {
                if (opts.server_span_name) {
                    try {
                        const auto formatted = opts.server_span_name(info);
                        if (!formatted.empty()) {
                            span->UpdateName(ot::nostd::string_view(formatted.data(), formatted.size()));
                        }
                    } catch (...) {
                    }
                } else if (!state->base_span_name.empty()) {
                    std::string full = state->base_span_name;
                    full.push_back(' ');
                    full.append(info.route_pattern);
                    span->UpdateName(ot::nostd::string_view(full.data(), full.size()));
                }
            }
            if (!state->route_pattern.empty()) {
                span->SetAttribute("http.route",
                                   ot::nostd::string_view(state->route_pattern.data(), state->route_pattern.size()));
            }
            if (result.status != 0) {
                span->SetAttribute("http.response.status_code", static_cast<std::int64_t>(result.status));
            }
            if (result.request_body_bytes > 0) {
                span->SetAttribute("http.request.body.size", static_cast<std::int64_t>(result.request_body_bytes));
            }
            if (result.response_body_bytes > 0) {
                span->SetAttribute("http.response.body.size", static_cast<std::int64_t>(result.response_body_bytes));
            }

            if (result.status == 0) {
                if (result.cancelled || !result.started) {
                    const std::string_view description =
                        result.cancelled ? std::string_view{"canceled"} : std::string_view{"no response"};
                    span->SetStatus(StatusCode::kError, ot::nostd::string_view(description.data(), description.size()));
                } else {
                    span->SetStatus(StatusCode::kUnset);
                }
            } else if (result.status < 100 || result.status >= 600) {
                const std::string description = "Invalid HTTP status code " + std::to_string(result.status);
                span->SetStatus(StatusCode::kError, ot::nostd::string_view(description.data(), description.size()));
            } else if (result.status >= 500) {
                span->SetStatus(StatusCode::kError);
            } else {
                span->SetStatus(StatusCode::kUnset);
            }

            EndSpanOptions end_options;
            end_options.end_steady_time = SteadyTimestamp(result.finished);
            span->End(end_options);
            span = nullptr;
        }
        record_server_metrics(info, result, *state);
    }

    void on_request_body_read(const ServerExchangeInfo &info, std::size_t) override {
        OtelCallbackGuard callback_guard{*m_impl};
        if (!callback_guard) {
            return;
        }
        auto state = std::static_pointer_cast<ServerOtelState>(info.observer_state);
        if (state && state->span && !state->span_ended && !state->impl->shut_down.load(std::memory_order_acquire) &&
            state->impl->options.message_events.read) {
            state->span->AddEvent("read");
        }
    }

    void on_response_write(const ServerExchangeInfo &info, std::size_t) override {
        OtelCallbackGuard callback_guard{*m_impl};
        if (!callback_guard) {
            return;
        }
        auto state = std::static_pointer_cast<ServerOtelState>(info.observer_state);
        if (state && state->span && !state->span_ended && !state->impl->shut_down.load(std::memory_order_acquire) &&
            state->impl->options.message_events.write) {
            state->span->AddEvent("write");
        }
    }

  private:
    void record_server_metrics(const ServerExchangeInfo &info, const ServerExchangeResult &result,
                               const ServerOtelState &state) {
        auto &impl = *state.impl;
        if (impl.shut_down.load(std::memory_order_acquire)) {
            return;
        }
        const auto &opts = impl.options;
        MetricsAttributeBuilder attributes;
        attributes.str("http.request.method", state.method_attribute);
        if (!info.scheme.empty()) {
            attributes.str("url.scheme", info.scheme);
        }
        if (!opts.server_name.empty()) {
            const auto server = split_host_port(opts.server_name, 0);
            if (!server.host.empty()) {
                attributes.str("server.address", server.host);
            }
            if (const auto port = required_http_port(scheme_is_tls(info.scheme), server); port != 0) {
                attributes.i64("server.port", port);
            }
        }
        attributes.str("network.protocol.version", protocol_version(info.version));
        if (result.status > 0) {
            attributes.i64("http.response.status_code", result.status);
        }
        if (!state.route_pattern.empty()) {
            attributes.str("http.route", state.route_pattern);
        }
        // User metric attributes are appended last so they override standard
        // keys, matching the trace attribute order.
        attributes.append(state.metric_custom);
        const double seconds = result.finished > info.started
                                   ? std::chrono::duration<double>(result.finished - info.started).count()
                                   : 0.0;
        record_histogram(impl.server_request_duration.get(), seconds, attributes);
        if (impl.server_request_body_size) {
            record_histogram(impl.server_request_body_size.get(), result.request_body_bytes, attributes);
        }
        if (impl.server_response_body_size) {
            record_histogram(impl.server_response_body_size.get(), result.response_body_bytes, attributes);
        }
    }

    std::shared_ptr<OTelRuntime::Impl> m_impl;
};

void release_active_requests(ClientOtelState &state) {
    if (!state.active_counted) {
        return;
    }
    state.active_counted = false;
    if (!state.impl || state.impl->shut_down.load(std::memory_order_acquire)) {
        return;
    }
    MetricsAttributeBuilder attributes;
    attributes.append(state.active_metric_attributes);
    add_updown(state.impl->client_active_requests.get(), -1, attributes);
}

class OtelClientObserver final : public ClientObserver {
  public:
    explicit OtelClientObserver(std::shared_ptr<OTelRuntime::Impl> impl) : m_impl(std::move(impl)) {}

    bool wants_body_events() const noexcept override {
        return !m_impl->shut_down.load(std::memory_order_acquire) &&
               (m_impl->options.message_events.read || m_impl->options.message_events.write);
    }

    bool on_exchange_start(ClientExchangeInfo &info) override {
        OtelCallbackGuard callback_guard{*m_impl};
        if (!callback_guard) {
            return false;
        }
        const auto &opts = m_impl->options;
        if (opts.client_filter) {
            try {
                if (!opts.client_filter(info)) {
                    return false;
                }
            } catch (...) {
                return false;
            }
        }

        auto state = std::make_shared<ClientOtelState>();
        state->impl = m_impl;
        struct StartAbortGuard {
            ClientOtelState &state;
            bool committed = false;
            ~StartAbortGuard() {
                if (!committed) {
                    try {
                        release_active_requests(state);
                        if (state.span && !state.span_ended && !state.impl->shut_down.load(std::memory_order_acquire)) {
                            state.span->End();
                        }
                    } catch (...) {
                    }
                    state.span_ended = true;
                    state.span = nullptr;
                }
            }
        } abort_guard{*state};

        Context parent_context;
        if (auto *box = context_box(info.user_context)) {
            parent_context = box->context;
        }
        const SpanContext remote = ot::trace::GetSpan(parent_context)->GetContext();
        const bool has_parent = remote.IsValid();

        const auto method = normalize_method(info.method, info.method_token);
        state->metric_method_attribute = method.attribute;
        if (!info.authority.empty()) {
            const auto authority = split_host_port(info.authority, default_port_for(info.scheme, false));
            state->metric_host = authority.host;
            if (!state->metric_host.empty()) {
                state->metric_port = authority.port;
            }
        }
        invoke_user_attributes(opts.client_metric_attributes, info, state->metric_custom);
        if (opts.enable_client_active_requests && m_impl->client_active_requests) {
            state->active_metric_attributes.clear();
            state->active_metric_attributes.push_back(Attribute{"http.request.method", state->metric_method_attribute});
            if (!state->metric_host.empty()) {
                state->active_metric_attributes.push_back(Attribute{"server.address", state->metric_host});
                if (state->metric_port != 0) {
                    state->active_metric_attributes.push_back(
                        Attribute{"server.port", static_cast<std::int64_t>(state->metric_port)});
                }
            }
            if (opts.record_url_scheme && !info.scheme.empty()) {
                state->active_metric_attributes.push_back(Attribute{"url.scheme", std::string(info.scheme)});
            }
            state->active_metric_attributes.insert(state->active_metric_attributes.end(), state->metric_custom.begin(),
                                                   state->metric_custom.end());
            MetricsAttributeBuilder attributes;
            attributes.append(state->active_metric_attributes);
            add_updown(m_impl->client_active_requests.get(), 1, attributes);
            state->active_counted = true;
        }
        if (opts.enable_trace && m_impl->tracer) {
            std::string span_name;
            if (opts.client_span_name) {
                try {
                    span_name = opts.client_span_name(info);
                } catch (...) {
                    span_name.clear();
                }
            }
            if (span_name.empty()) {
                span_name = method.known ? method.attribute : std::string("HTTP");
            }

            AttributeBuilder builder;
            builder.str("http.request.method", method.attribute);
            if (method.has_original) {
                builder.str("http.request.method_original", method.original);
            }
            std::string url_full =
                std::string(info.scheme) + "://" + std::string(info.authority) + redact_path_query(info.path_query);
            builder.str("url.full", url_full);
            if (!info.authority.empty()) {
                const auto authority = split_host_port(info.authority, default_port_for(info.scheme, false));
                if (!authority.host.empty()) {
                    builder.str("server.address", authority.host);
                    const auto port = required_http_port(scheme_is_tls(info.scheme), authority);
                    if (port != 0) {
                        builder.i64("server.port", port);
                    }
                }
            }
            const auto version = protocol_version(info.version);
            builder.str("network.protocol.version", version);
            if (info.request_headers != nullptr) {
                if (const auto user_agent = info.request_headers->get(field::user_agent); user_agent.has_value()) {
                    builder.str("user_agent.original", *user_agent);
                }
            }

            StartSpanOptions start_options;
            std::optional<SpanContext> parent;
            if (has_parent) {
                parent = remote;
            }
            apply_parent_and_times(start_options, SpanKind::kClient, parent, info.started);

            const std::vector<LinkPair> links;
            const KeyValueIterableView<LinkAttrs> attrs_view{builder.entries_};
            const SpanContextKeyValueIterableView<std::vector<LinkPair>> links_view{links};
            state->span = m_impl->tracer->StartSpan(ot::nostd::string_view(span_name.data(), span_name.size()),
                                                    attrs_view, links_view, start_options);
            if (state->span) {
                std::vector<Attribute> custom;
                invoke_user_attributes(opts.client_attributes, info, custom);
                apply_custom_attributes(*state->span, custom);
            }
        }

        // Propagate the active client context (and any baggage inherited from
        // the explicit user context) into request headers before the client
        // serializes them. Configured propagator fields are replaced.
        Context outgoing = parent_context;
        if (state->span && state->span->GetContext().IsValid()) {
            outgoing = ot::trace::SetSpan(outgoing, state->span);
        }
        if (m_impl->propagator && info.request_headers != nullptr) {
            // HeadersCarrier::Set replaces any existing header of the same
            // name; do not erase propagator fields up front, or manual
            // traceparent/tracestate/baggage headers vanish when the
            // outgoing context has no span/baggage to inject.
            HeadersCarrier carrier(*info.request_headers);
            m_impl->propagator->Inject(carrier, outgoing);
        }

        info.observer_state = state;
        abort_guard.committed = true;
        return true;
    }

    void on_get_conn(const ClientExchangeInfo &info) override { trace_phase(info, "get_conn"); }
    void on_got_conn(const ClientExchangeInfo &info, bool reused) override { trace_phase(info, "got_conn", reused); }
    void on_put_idle_conn(const ClientExchangeInfo &info, Error error) override {
        trace_phase(info, "put_idle_conn", false, error);
    }
    void on_dns_start(const ClientExchangeInfo &info) override { trace_phase(info, "dns_start"); }
    void on_dns_done(const ClientExchangeInfo &info, Error error) override {
        trace_phase(info, "dns_done", false, error);
    }
    void on_connect_start(const ClientExchangeInfo &info) override { trace_phase(info, "connect_start"); }
    void on_connect_done(const ClientExchangeInfo &info, Error error) override {
        trace_phase(info, "connect_done", false, error);
    }
    void on_tls_handshake_start(const ClientExchangeInfo &info) override { trace_phase(info, "tls_handshake_start"); }
    void on_tls_handshake_done(const ClientExchangeInfo &info, Error error) override {
        trace_phase(info, "tls_handshake_done", false, error);
    }
    void on_wrote_headers(const ClientExchangeInfo &info) override { trace_phase(info, "wrote_headers"); }
    void on_wrote_request(const ClientExchangeInfo &info, Error error) override {
        trace_phase(info, "wrote_request", false, error);
    }
    void on_got_first_response_byte(const ClientExchangeInfo &info) override {
        trace_phase(info, "got_first_response_byte");
    }

    void on_response_head(const ClientExchangeInfo &info, int status, const Headers &) override {
        OtelCallbackGuard callback_guard{*m_impl};
        if (!callback_guard) {
            return;
        }
        auto state = std::static_pointer_cast<ClientOtelState>(info.observer_state);
        if (!state || state->impl->shut_down.load(std::memory_order_acquire)) {
            return;
        }
        release_active_requests(*state);
        if (!state->span || state->span_ended) {
            return;
        }
        if (status != 0) {
            state->span->SetAttribute("http.response.status_code", static_cast<std::int64_t>(status));
        }
        const auto version = protocol_version(info.version);
        state->span->SetAttribute("network.protocol.version", ot::nostd::string_view(version.data(), version.size()));
    }

    void on_exchange_finish(const ClientExchangeInfo &info, const ClientExchangeResult &result) override {
        OtelCallbackGuard callback_guard{*m_impl};
        if (!callback_guard) {
            return;
        }
        auto state = std::static_pointer_cast<ClientOtelState>(info.observer_state);
        if (!state || state->span_ended || m_impl->shut_down.load(std::memory_order_acquire)) {
            return;
        }
        state->span_ended = true;
        release_active_requests(*state);

        if (state->span) {
            auto &span = state->span;
            if (result.status != 0) {
                span->SetAttribute("http.response.status_code", static_cast<std::int64_t>(result.status));
            }
            const auto version = protocol_version(result.version);
            span->SetAttribute("network.protocol.version", ot::nostd::string_view(version.data(), version.size()));
            if (result.request_body_bytes > 0) {
                span->SetAttribute("http.request.body.size", static_cast<std::int64_t>(result.request_body_bytes));
            }
            if (result.response_body_bytes > 0) {
                span->SetAttribute("http.response.body.size", static_cast<std::int64_t>(result.response_body_bytes));
            }

            std::string error_type;
            if (result.status >= 400 || (result.status > 0 && result.status < 100)) {
                error_type = std::to_string(result.status);
            } else if (result.error) {
                error_type = error_type_for(result.error);
            } else if (result.cancelled) {
                error_type = "canceled";
            }
            if (!error_type.empty()) {
                span->SetAttribute("error.type", ot::nostd::string_view(error_type.data(), error_type.size()));
            }

            const bool invalid_status = result.status > 0 && (result.status < 100 || result.status >= 600);
            if (result.status >= 400 || result.error || result.cancelled || invalid_status) {
                if (invalid_status) {
                    const std::string description = "Invalid HTTP status code " + std::to_string(result.status);
                    span->SetStatus(StatusCode::kError, ot::nostd::string_view(description.data(), description.size()));
                } else if (result.status <= 0 && result.error) {
                    const std::string message = result.error.message();
                    span->SetStatus(StatusCode::kError, ot::nostd::string_view(message.data(), message.size()));
                } else {
                    span->SetStatus(StatusCode::kError);
                }
            } else {
                span->SetStatus(StatusCode::kUnset);
            }

            EndSpanOptions end_options;
            end_options.end_steady_time = SteadyTimestamp(result.finished);
            span->End(end_options);
            span = nullptr;
        }
        record_client_metrics(info, result, *state);
    }

    void on_request_body_write(const ClientExchangeInfo &info, std::size_t) override {
        OtelCallbackGuard callback_guard{*m_impl};
        if (!callback_guard) {
            return;
        }
        auto state = std::static_pointer_cast<ClientOtelState>(info.observer_state);
        if (state && state->span && !state->span_ended && !state->impl->shut_down.load(std::memory_order_acquire) &&
            state->impl->options.message_events.write) {
            state->span->AddEvent("write");
        }
    }

    void on_response_body_read(const ClientExchangeInfo &info, std::size_t) override {
        OtelCallbackGuard callback_guard{*m_impl};
        if (!callback_guard) {
            return;
        }
        auto state = std::static_pointer_cast<ClientOtelState>(info.observer_state);
        if (state && state->span && !state->span_ended && !state->impl->shut_down.load(std::memory_order_acquire) &&
            state->impl->options.message_events.read) {
            state->span->AddEvent("read");
        }
    }

  private:
    void trace_phase(const ClientExchangeInfo &info, std::string_view phase, bool reused = false,
                     Error error = {}) noexcept {
        OtelCallbackGuard callback_guard{*m_impl};
        if (!callback_guard || !m_impl->options.client_trace) {
            return;
        }
        try {
            ClientTraceEvent event;
            event.phase = phase;
            event.reused = reused;
            event.error = error;
            m_impl->options.client_trace(info, event);
        } catch (...) {
        }
    }

    void record_client_metrics(const ClientExchangeInfo &info, const ClientExchangeResult &result,
                               const ClientOtelState &state) {
        auto &impl = *state.impl;
        if (impl.shut_down.load(std::memory_order_acquire)) {
            return;
        }
        const auto &opts = impl.options;
        MetricsAttributeBuilder attributes;
        attributes.str("http.request.method", state.metric_method_attribute);
        if (!state.metric_host.empty()) {
            attributes.str("server.address", state.metric_host);
            if (state.metric_port != 0) {
                attributes.i64("server.port", state.metric_port);
            }
        }
        if (opts.record_url_scheme && !info.scheme.empty()) {
            attributes.str("url.scheme", info.scheme);
        }
        attributes.str("network.protocol.version", protocol_version(result.version));
        if (result.status > 0) {
            attributes.i64("http.response.status_code", result.status);
        }
        if (result.status >= 400 || (result.status > 0 && result.status < 100)) {
            attributes.str("error.type", std::to_string(result.status));
        } else if (result.error) {
            attributes.str("error.type", error_type_for(result.error));
        } else if (result.cancelled) {
            attributes.str("error.type", "canceled");
        }
        attributes.append(state.metric_custom);
        const double seconds = result.finished > info.started
                                   ? std::chrono::duration<double>(result.finished - info.started).count()
                                   : 0.0;
        record_histogram(impl.client_request_duration.get(), seconds, attributes);
        if (impl.client_request_body_size) {
            record_histogram(impl.client_request_body_size.get(), result.request_body_bytes, attributes);
        }
    }

    std::shared_ptr<OTelRuntime::Impl> m_impl;
};

ot::logs::Severity severity_for(LogLevel level) noexcept {
    switch (level) {
    case LogLevel::Trace:
        return ot::logs::Severity::kTrace;
    case LogLevel::Debug:
        return ot::logs::Severity::kDebug;
    case LogLevel::Info:
        return ot::logs::Severity::kInfo;
    case LogLevel::Warn:
        return ot::logs::Severity::kWarn;
    case LogLevel::Error:
        return ot::logs::Severity::kError;
    case LogLevel::Critical:
        return ot::logs::Severity::kFatal;
    }
    return ot::logs::Severity::kInvalid;
}

bool is_hex_chars(std::string_view value) noexcept {
    if (value.empty()) {
        return false;
    }
    for (const char c : value) {
        const bool digit = c >= '0' && c <= '9';
        const bool lower = c >= 'a' && c <= 'f';
        const bool upper = c >= 'A' && c <= 'F';
        if (!digit && !lower && !upper) {
            return false;
        }
    }
    return true;
}

class OtelLogSink final : public LogSink {
  public:
    explicit OtelLogSink(std::shared_ptr<OTelRuntime::Impl> impl) : m_impl(std::move(impl)) {}

    bool enabled(LogLevel) const noexcept override { return true; }

    void log(const LogRecord &record) override {
        try {
            if (!m_impl) {
                return;
            }
            OtelCallbackGuard callback_guard{*m_impl};
            if (!callback_guard || !m_impl->logger) {
                return;
            }
            auto log_record = m_impl->logger->CreateLogRecord();
            if (!log_record) {
                return;
            }
            const auto now = std::chrono::system_clock::now();
            log_record->SetTimestamp(ot::common::SystemTimestamp(now));
            log_record->SetObservedTimestamp(ot::common::SystemTimestamp(now));
            log_record->SetSeverity(severity_for(record.level));
            log_record->SetBody(ot::nostd::string_view(record.message.data(), record.message.size()));
            if (!record.category.empty()) {
                log_record->SetAttribute("log.category",
                                         ot::nostd::string_view(record.category.data(), record.category.size()));
            }
            if (m_impl->options.log_include_source) {
                const char *file = record.where.file_name();
                const char *function = record.where.function_name();
                if (file != nullptr && file[0] != '\0') {
                    log_record->SetAttribute("code.file.path", ot::nostd::string_view(file));
                }
                log_record->SetAttribute("code.line.number", static_cast<std::int64_t>(record.where.line()));
                log_record->SetAttribute("code.column.number", static_cast<std::int64_t>(record.where.column()));
                if (function != nullptr && function[0] != '\0') {
                    log_record->SetAttribute("code.function.name", ot::nostd::string_view(function));
                }
            }
            for (const Attr &attr : record.attrs) {
                const auto key = ot::nostd::string_view(attr.key.data(), attr.key.size());
                std::visit(
                    [&](const auto &value) {
                        using T = std::decay_t<decltype(value)>;
                        if constexpr (std::is_same_v<T, std::string_view>) {
                            log_record->SetAttribute(key, ot::nostd::string_view(value.data(), value.size()));
                        } else {
                            log_record->SetAttribute(key, value);
                        }
                    },
                    attr.value);
                if (attr.key == "trace_id") {
                    if (const auto *text = std::get_if<std::string_view>(&attr.value);
                        text != nullptr && text->size() == 32 && is_hex_chars(*text)) {
                        const auto trace_id = ot::trace::propagation::HttpTraceContext::TraceIdFromHex(
                            ot::nostd::string_view(text->data(), text->size()));
                        if (trace_id.IsValid()) {
                            log_record->SetTraceId(trace_id);
                        }
                    }
                } else if (attr.key == "span_id") {
                    if (const auto *text = std::get_if<std::string_view>(&attr.value);
                        text != nullptr && text->size() == 16 && is_hex_chars(*text)) {
                        const auto span_id = ot::trace::propagation::HttpTraceContext::SpanIdFromHex(
                            ot::nostd::string_view(text->data(), text->size()));
                        if (span_id.IsValid()) {
                            log_record->SetSpanId(span_id);
                        }
                    }
                } else if (attr.key == "trace_flags") {
                    if (const auto *text = std::get_if<std::string_view>(&attr.value);
                        text != nullptr && text->size() == 2 && is_hex_chars(*text)) {
                        log_record->SetTraceFlags(ot::trace::propagation::HttpTraceContext::TraceFlagsFromHex(
                            ot::nostd::string_view(text->data(), text->size())));
                    }
                }
            }
            m_impl->logger->EmitLogRecord(std::move(log_record));
        } catch (...) {
        }
    }

  private:
    std::shared_ptr<OTelRuntime::Impl> m_impl;
};

} // namespace

OTelRuntime::OTelRuntime(OTelOptions options) : m_impl(make_default_impl(std::move(options))) {}
OTelRuntime::OTelRuntime(std::shared_ptr<Impl> impl) : m_impl(std::move(impl)) {}
OTelRuntime::~OTelRuntime() = default;

std::shared_ptr<ServerObserver> OTelRuntime::server_observer() { return std::make_shared<OtelServerObserver>(m_impl); }

std::shared_ptr<ClientObserver> OTelRuntime::client_observer() { return std::make_shared<OtelClientObserver>(m_impl); }

std::shared_ptr<LogSink> OTelRuntime::log_sink() { return std::make_shared<OtelLogSink>(m_impl); }

void OTelRuntime::flush() noexcept {
    if (m_impl) {
        m_impl->flush();
    }
}

void OTelRuntime::shutdown() noexcept {
    if (m_impl) {
        m_impl->shutdown();
    }
}

std::shared_ptr<OTelRuntime> make_runtime(OTelOptions options) {
    return std::make_shared<OTelRuntime>(std::move(options));
}

std::shared_ptr<OTelRuntime> make_runtime(OTelOptions options, SdkHandles handles) {
    return std::shared_ptr<OTelRuntime>(new OTelRuntime(make_sdk_impl(std::move(options), std::move(handles))));
}

std::optional<TraceFields> trace_fields(const Request &req) noexcept {
    try {
        const auto local_span = req.get_request_state<ServerLocalSpan>();
        if (!local_span || local_span->trace_id.empty() || local_span->span_id.empty()) {
            return std::nullopt;
        }
        TraceFields fields;
        fields.trace_id = local_span->trace_id;
        fields.span_id = local_span->span_id;
        fields.trace_flags = local_span->trace_flags;
        return fields;
    } catch (...) {
        return std::nullopt;
    }
}

void attach_trace_log_fields(Request &req) {
    const auto fields = trace_fields(req);
    if (!fields.has_value()) {
        return;
    }
    auto log_fields = req.get_request_state<LogFields>();
    if (!log_fields) {
        log_fields = std::make_shared<LogFields>();
        req.set_request_state(log_fields);
    }
    const auto add_once = [&log_fields](std::string key, std::string value) {
        for (const auto &[existing, ignored] : log_fields->kv) {
            if (existing == key) {
                return;
            }
        }
        log_fields->add(std::move(key), std::move(value));
    };
    add_once("trace_id", fields->trace_id);
    add_once("span_id", fields->span_id);
    add_once("trace_flags", fields->trace_flags);
}

std::shared_ptr<LogSink> make_log_sink(OTelOptions options) {
    auto runtime = make_runtime(std::move(options));
    return runtime->log_sink();
}

std::shared_ptr<ServerObserver> make_server_observer(OTelOptions options) {
    auto runtime = make_runtime(std::move(options));
    return runtime->server_observer();
}

std::shared_ptr<ClientObserver> make_client_observer(OTelOptions options) {
    auto runtime = make_runtime(std::move(options));
    return runtime->client_observer();
}

std::shared_ptr<ServerObserver> make_server_observer(OTelOptions options, SdkHandles handles) {
    auto runtime = make_runtime(std::move(options), std::move(handles));
    return runtime->server_observer();
}

std::shared_ptr<ClientObserver> make_client_observer(OTelOptions options, SdkHandles handles) {
    auto runtime = make_runtime(std::move(options), std::move(handles));
    return runtime->client_observer();
}

std::shared_ptr<LogSink> make_log_sink(OTelOptions options, SdkHandles handles) {
    auto runtime = make_runtime(std::move(options), std::move(handles));
    return runtime->log_sink();
}

} // namespace simple_http::otel

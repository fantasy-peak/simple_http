// OpenTelemetry adapter integration tests (optional target/package).
// Uses an in-memory SDK span exporter to verify W3C propagation, route naming,
// attributes, message events, filters, public-endpoint links and status mapping.

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include <boost/capy/ex/run_async.hpp>
#include <boost/corosio/delay.hpp>
#include <boost/corosio/io_context.hpp>
#include <boost/corosio/ipv4_address.hpp>

#include <opentelemetry/exporters/memory/in_memory_metric_data.h>
#include <opentelemetry/exporters/memory/in_memory_metric_exporter_factory.h>
#include <opentelemetry/exporters/memory/in_memory_span_exporter.h>
#include <opentelemetry/logs/log_record.h>
#include <opentelemetry/logs/logger_provider.h>
#include <opentelemetry/logs/severity.h>
#include <opentelemetry/metrics/meter_provider.h>
#include <opentelemetry/nostd/variant.h>
#include <opentelemetry/sdk/logs/exporter.h>
#include <opentelemetry/sdk/logs/logger_provider.h>
#include <opentelemetry/sdk/logs/logger_provider_factory.h>
#include <opentelemetry/sdk/logs/read_write_log_record.h>
#include <opentelemetry/sdk/logs/readable_log_record.h>
#include <opentelemetry/sdk/logs/simple_log_record_processor_factory.h>
#include <opentelemetry/sdk/metrics/aggregation/aggregation_config.h>
#include <opentelemetry/sdk/metrics/data/point_data.h>
#include <opentelemetry/sdk/metrics/export/periodic_exporting_metric_reader_factory.h>
#include <opentelemetry/sdk/metrics/export/periodic_exporting_metric_reader_options.h>
#include <opentelemetry/sdk/metrics/meter_provider.h>
#include <opentelemetry/sdk/metrics/meter_provider_factory.h>
#include <opentelemetry/sdk/metrics/view/instrument_selector.h>
#include <opentelemetry/sdk/metrics/view/meter_selector.h>
#include <opentelemetry/sdk/metrics/view/view.h>
#include <opentelemetry/sdk/metrics/view/view_registry.h>
#include <opentelemetry/sdk/resource/resource.h>
#include <opentelemetry/sdk/trace/simple_processor_factory.h>
#include <opentelemetry/sdk/trace/span_data.h>
#include <opentelemetry/sdk/trace/tracer_provider_factory.h>
#include <opentelemetry/trace/span_context.h>
#include <opentelemetry/trace/span_id.h>
#include <opentelemetry/trace/trace_id.h>

#include <simple_http/client/client.h>
#include <simple_http/core/logging.h>
#include <simple_http/core/source_location.h>
#include <simple_http/core/version.h>
#include <simple_http/otel/otel.h>
#include <simple_http/otel/otel_impl.h>
#include <simple_http/otel/otel_sdk.h>
#include <simple_http/server/server.h>

namespace {

using namespace std::chrono_literals;
namespace ot = opentelemetry;
using ot::sdk::trace::SpanData;
using ot::sdk::trace::SpanDataEvent;
using ot::sdk::trace::SpanDataLink;
using simple_http::Client;
using simple_http::ClientConfig;
using simple_http::Error;
using simple_http::Headers;
using simple_http::Method;
using simple_http::Request;
using simple_http::Response;
using simple_http::Server;
using simple_http::ServerConfig;
using simple_http::Task;
using simple_http::Version;
using simple_http::otel::Attribute;
using simple_http::otel::OTelOptions;
using simple_http::otel::OTelRuntime;
using simple_http::otel::SdkHandles;

const std::vector<double> kGoDurationBuckets{0.005, 0.01, 0.025, 0.05, 0.075, 0.1, 0.25, 0.5, 0.75, 1, 2.5, 5, 7.5, 10};

std::unique_ptr<ot::sdk::metrics::ViewRegistry> make_test_metric_views() {
    auto views = std::make_unique<ot::sdk::metrics::ViewRegistry>();
    const auto add_duration = [&](const char *name, const char *description) {
        auto config = std::make_shared<ot::sdk::metrics::HistogramAggregationConfig>();
        config->boundaries_ = kGoDurationBuckets;
        views->AddView(std::make_unique<ot::sdk::metrics::InstrumentSelector>(
                           ot::sdk::metrics::InstrumentType::kHistogram, name, "s"),
                       std::make_unique<ot::sdk::metrics::MeterSelector>("simple_http", SIMPLE_HTTP_VERSION_STR, ""),
                       std::make_unique<ot::sdk::metrics::View>(name, description,
                                                                ot::sdk::metrics::AggregationType::kHistogram, config));
    };
    add_duration("http.server.request.duration", "Duration of HTTP server requests.");
    add_duration("http.client.request.duration", "Duration of HTTP client requests.");
    return views;
}

struct CapturedLog {
    ot::logs::Severity severity = ot::logs::Severity::kInvalid;
    std::string severity_text;
    std::string body;
    std::string scope_name;
    std::string scope_version;
    std::unordered_map<std::string, ot::sdk::common::OwnedAttributeValue> attributes;
    ot::trace::TraceId trace_id;
    ot::trace::SpanId span_id;
    ot::trace::TraceFlags trace_flags;
};

class CaptureLogExporter final : public ot::sdk::logs::LogRecordExporter {
  public:
    explicit CaptureLogExporter(std::shared_ptr<std::vector<CapturedLog>> output, std::shared_ptr<std::mutex> mutex)
        : m_output(std::move(output)), m_mutex(std::move(mutex)) {}

    std::unique_ptr<ot::sdk::logs::Recordable> MakeRecordable() noexcept override {
        return std::make_unique<ot::sdk::logs::ReadWriteLogRecord>();
    }

    ot::sdk::common::ExportResult
    Export(const ot::nostd::span<std::unique_ptr<ot::sdk::logs::Recordable>> &records) noexcept override {
        std::lock_guard lock(*m_mutex);
        for (auto &recordable : records) {
            auto *record = dynamic_cast<ot::sdk::logs::ReadableLogRecord *>(recordable.get());
            if (record == nullptr) {
                continue;
            }
            CapturedLog out;
            out.severity = record->GetSeverity();
            out.scope_name = record->GetInstrumentationScope().GetName();
            out.scope_version = record->GetInstrumentationScope().GetVersion();
            const auto text = record->GetSeverityText();
            out.severity_text.assign(text.data(), text.size());
            const auto &body = record->GetBody();
            if (const auto *value = ot::nostd::get_if<std::string>(&body)) {
                out.body = *value;
            }
            out.attributes = record->GetAttributes();
            out.trace_id = record->GetTraceId();
            out.span_id = record->GetSpanId();
            out.trace_flags = record->GetTraceFlags();
            m_output->push_back(std::move(out));
        }
        return ot::sdk::common::ExportResult::kSuccess;
    }

    bool ForceFlush(std::chrono::microseconds) noexcept override { return true; }
    bool Shutdown(std::chrono::microseconds) noexcept override { return true; }

  private:
    std::shared_ptr<std::vector<CapturedLog>> m_output;
    std::shared_ptr<std::mutex> m_mutex;
};

struct CollectedMetricPoint {
    std::string metric;
    std::string unit;
    ot::sdk::metrics::PointAttributes attributes;
    ot::sdk::metrics::PointType point;
};

struct TestHarness {
    std::shared_ptr<ot::exporter::memory::InMemorySpanData> data;
    std::shared_ptr<ot::trace::TracerProvider> provider;
    std::shared_ptr<ot::exporter::memory::CircularBufferInMemoryMetricData> metric_data;
    std::shared_ptr<ot::metrics::MeterProvider> meter_provider;
    std::shared_ptr<std::vector<CapturedLog>> logs{std::make_shared<std::vector<CapturedLog>>()};
    std::shared_ptr<std::mutex> logs_mutex{std::make_shared<std::mutex>()};
    std::shared_ptr<ot::logs::LoggerProvider> logger_provider;
    std::shared_ptr<OTelRuntime> runtime;

    explicit TestHarness(OTelOptions options) {
        auto exporter = std::make_unique<ot::exporter::memory::InMemorySpanExporter>(256);
        data = exporter->GetData();
        auto processor = ot::sdk::trace::SimpleSpanProcessorFactory::Create(std::move(exporter));
        ot::sdk::resource::ResourceAttributes resource_attrs;
        resource_attrs["service.name"] = std::string{"otel-test-service"};
        auto resource = ot::sdk::resource::Resource::Create(resource_attrs);
        auto sdk_provider = ot::sdk::trace::TracerProviderFactory::Create(std::move(processor), resource);
        provider = std::shared_ptr<ot::trace::TracerProvider>(std::move(sdk_provider));

        metric_data = std::make_shared<ot::exporter::memory::CircularBufferInMemoryMetricData>(128);
        auto metric_exporter = ot::exporter::memory::InMemoryMetricExporterFactory::Create(metric_data);
        ot::sdk::metrics::PeriodicExportingMetricReaderOptions reader_options;
        reader_options.export_interval_millis = std::chrono::milliseconds{60000};
        reader_options.export_timeout_millis = std::chrono::milliseconds{30000};
        auto reader =
            ot::sdk::metrics::PeriodicExportingMetricReaderFactory::Create(std::move(metric_exporter), reader_options);
        auto sdk_meter_provider = ot::sdk::metrics::MeterProviderFactory::Create(make_test_metric_views(), resource);
        sdk_meter_provider->AddMetricReader(std::move(reader));
        meter_provider = std::shared_ptr<ot::metrics::MeterProvider>(std::move(sdk_meter_provider));

        auto log_exporter = std::make_unique<CaptureLogExporter>(logs, logs_mutex);
        auto log_processor = ot::sdk::logs::SimpleLogRecordProcessorFactory::Create(std::move(log_exporter));
        auto sdk_logger_provider = ot::sdk::logs::LoggerProviderFactory::Create(std::move(log_processor), resource);
        logger_provider = std::shared_ptr<ot::logs::LoggerProvider>(std::move(sdk_logger_provider));

        SdkHandles handles;
        handles.tracer_provider = provider;
        handles.meter_provider = meter_provider;
        handles.logger_provider = logger_provider;
        runtime = simple_http::otel::make_runtime(std::move(options), std::move(handles));
    }

    std::vector<std::unique_ptr<SpanData>> take_spans() {
        runtime->flush();
        return data->GetSpans();
    }

    std::shared_ptr<std::vector<CapturedLog>> take_logs() {
        runtime->flush();
        auto out = std::make_shared<std::vector<CapturedLog>>();
        {
            std::lock_guard lock(*logs_mutex);
            out->swap(*logs);
        }
        return out;
    }

    std::vector<CollectedMetricPoint> take_metrics() {
        std::vector<CollectedMetricPoint> out;
        for (auto &resource_metrics : metric_data->Get()) {
            if (!resource_metrics) {
                continue;
            }
            for (const auto &scope : resource_metrics->scope_metric_data_) {
                for (const auto &metric : scope.metric_data_) {
                    for (const auto &point : metric.point_data_attr_) {
                        out.push_back(CollectedMetricPoint{metric.instrument_descriptor.name_,
                                                           metric.instrument_descriptor.unit_, point.attributes,
                                                           point.point_data});
                    }
                }
            }
        }
        return out;
    }
};

std::string_view as_view(ot::nostd::string_view value) noexcept { return std::string_view(value.data(), value.size()); }

std::string trace_hex(const ot::trace::TraceId &id) {
    std::array<char, 32> buffer{};
    id.ToLowerBase16(ot::nostd::span<char, 32>{buffer});
    return std::string(buffer.data(), buffer.size());
}

std::string span_hex(const ot::trace::SpanId &id) {
    std::array<char, 16> buffer{};
    id.ToLowerBase16(ot::nostd::span<char, 16>{buffer});
    return std::string(buffer.data(), buffer.size());
}

SpanData *find_span(const std::vector<std::unique_ptr<SpanData>> &spans, ot::trace::SpanKind kind,
                    std::string_view name) {
    for (const auto &span : spans) {
        if (span && span->GetSpanKind() == kind && as_view(span->GetName()) == name) {
            return span.get();
        }
    }
    return nullptr;
}

SpanData *find_span_by_path(const std::vector<std::unique_ptr<SpanData>> &spans, std::string_view path) {
    for (const auto &span : spans) {
        if (!span) {
            continue;
        }
        const auto &attrs = span->GetAttributes();
        const auto it = attrs.find("url.path");
        if (it != attrs.end()) {
            if (const auto *value = ot::nostd::get_if<std::string>(&it->second); value != nullptr && *value == path) {
                return span.get();
            }
        }
    }
    return nullptr;
}

bool has_attr(const SpanData &span, std::string_view key) {
    return span.GetAttributes().find(std::string(key)) != span.GetAttributes().end();
}

std::string string_attr(const SpanData &span, std::string_view key) {
    const auto &attrs = span.GetAttributes();
    const auto it = attrs.find(std::string(key));
    REQUIRE(it != attrs.end());
    const auto *value = ot::nostd::get_if<std::string>(&it->second);
    REQUIRE(value != nullptr);
    return *value;
}

std::int64_t int_attr(const SpanData &span, std::string_view key) {
    const auto &attrs = span.GetAttributes();
    const auto it = attrs.find(std::string(key));
    REQUIRE(it != attrs.end());
    if (const auto *value = ot::nostd::get_if<std::int64_t>(&it->second)) {
        return *value;
    }
    if (const auto *value = ot::nostd::get_if<std::int32_t>(&it->second)) {
        return *value;
    }
    FAIL("attribute is not integral");
    return 0;
}

bool point_has_attr(const ot::sdk::metrics::PointAttributes &attributes, std::string_view key) {
    return attributes.find(std::string(key)) != attributes.end();
}

std::string point_string_attr(const ot::sdk::metrics::PointAttributes &attributes, std::string_view key) {
    const auto it = attributes.find(std::string(key));
    REQUIRE(it != attributes.end());
    const auto *value = ot::nostd::get_if<std::string>(&it->second);
    REQUIRE(value != nullptr);
    return *value;
}

std::int64_t point_int_attr(const ot::sdk::metrics::PointAttributes &attributes, std::string_view key) {
    const auto it = attributes.find(std::string(key));
    REQUIRE(it != attributes.end());
    if (const auto *value = ot::nostd::get_if<std::int64_t>(&it->second)) {
        return *value;
    }
    if (const auto *value = ot::nostd::get_if<std::int32_t>(&it->second)) {
        return *value;
    }
    if (const auto *value = ot::nostd::get_if<std::uint64_t>(&it->second)) {
        return static_cast<std::int64_t>(*value);
    }
    if (const auto *value = ot::nostd::get_if<std::uint32_t>(&it->second)) {
        return static_cast<std::int64_t>(*value);
    }
    FAIL("metric attribute is not integral");
    return 0;
}

double point_sum(const ot::sdk::metrics::HistogramPointData &point) {
    if (const auto *value = ot::nostd::get_if<double>(&point.sum_)) {
        return *value;
    }
    if (const auto *value = ot::nostd::get_if<std::int64_t>(&point.sum_)) {
        return static_cast<double>(*value);
    }
    FAIL("histogram sum has unexpected type");
    return 0.0;
}

double point_value(const ot::sdk::metrics::SumPointData &point) {
    if (const auto *value = ot::nostd::get_if<double>(&point.value_)) {
        return *value;
    }
    if (const auto *value = ot::nostd::get_if<std::int64_t>(&point.value_)) {
        return static_cast<double>(*value);
    }
    FAIL("sum value has unexpected type");
    return 0.0;
}

bool matches_attrs(const CollectedMetricPoint &point, std::string metric,
                   std::vector<std::pair<std::string, std::string>> expected) {
    if (point.metric != metric) {
        return false;
    }
    for (const auto &[key, value] : expected) {
        if (!point_has_attr(point.attributes, key)) {
            return false;
        }
        if (point_string_attr(point.attributes, key) != value) {
            return false;
        }
    }
    return true;
}

bool has_event(const SpanData &span, std::string_view name) {
    for (const auto &event : span.GetEvents()) {
        if (event.GetName() == name) {
            return true;
        }
    }
    return false;
}

template <class Fn> void run_client(simple_http::corosio::io_context &ioc, Fn fn) {
    auto task = fn();
    std::atomic<bool> done{false};
    auto wrapper = [&]() -> Task {
        co_await std::move(task);
        done.store(true);
        ioc.stop();
        co_return;
    };
    auto watchdog = [&]() -> Task {
        co_await simple_http::corosio::delay(5000ms);
        ioc.stop();
        co_return;
    };
    simple_http::capy::run_async(ioc.get_executor())(wrapper());
    simple_http::capy::run_async(ioc.get_executor())(watchdog());
    ioc.run();
    REQUIRE(done.load());
}

struct GetResult {
    Error ec;
    int status = 0;
    std::string body;
    Headers headers;
};

Headers make_headers(std::string name, std::string value) {
    Headers headers;
    headers.add(std::move(name), std::move(value));
    return headers;
}

GetResult external_get(const std::string &url, Headers headers = {}) {
    simple_http::corosio::io_context ioc{1};
    GetResult result;
    ClientConfig cfg;
    cfg.default_version = simple_http::HttpVersionPolicy::Http11;
    run_client(ioc, [&]() -> Task {
        Client client{ioc, cfg};
        auto request = client.get(url);
        for (const auto &[name, value] : headers.fields()) {
            request.header(name, value);
        }
        auto [ec, response] = co_await request.send();
        result.ec = ec;
        result.status = response.status;
        result.body = std::move(response.body);
        result.headers = std::move(response.headers);
        client.shutdown();
        co_return;
    });
    return result;
}

} // namespace

// 模块: otel；层级: 适配层集成测试（内存 exporter，本机回环）
TEST_CASE("otel: server/client spans propagate context and inherit route/body attrs", "[otel][client][server]") {
    OTelOptions options;
    options.service_name = "otel-test-service";
    options.message_events = simple_http::otel::MessageEvents{true, true};
    options.server_attributes = [](const simple_http::ServerExchangeInfo &, std::vector<Attribute> &attrs) {
        attrs.push_back(Attribute{"test.server_attr", std::string{"yes"}});
    };
    options.client_attributes = [](const simple_http::ClientExchangeInfo &, std::vector<Attribute> &attrs) {
        attrs.push_back(Attribute{"test.client_attr", std::string{"yes"}});
    };
    options.server_metric_attributes = [](const simple_http::ServerExchangeInfo &, std::vector<Attribute> &attrs) {
        attrs.push_back(Attribute{"test.server_metric_attr", std::string{"yes"}});
    };
    options.client_metric_attributes = [](const simple_http::ClientExchangeInfo &, std::vector<Attribute> &attrs) {
        attrs.push_back(Attribute{"test.client_metric_attr", std::string{"yes"}});
    };
    TestHarness harness{options};
    auto server_observer = harness.runtime->server_observer();
    auto client_observer = harness.runtime->client_observer();

    std::mutex capture_mutex;
    std::string captured_traceparent;
    std::string captured_baggage;
    std::string captured_trace_id;
    std::string captured_span_id;
    std::string captured_trace_flags;
    std::string captured_log_trace_id;

    ServerConfig server_cfg;
    server_cfg.observer = server_observer;
    server_cfg.listen = simple_http::corosio::endpoint{simple_http::corosio::ipv4_address::loopback(), 0};
    server_cfg.shutdown_grace = 100ms;
    Server server{server_cfg};
    std::string base_url;
    server.router().get("/leaf", [&](Request &req, Response &res) -> Task {
        {
            std::lock_guard lock(capture_mutex);
            captured_traceparent = std::string(req.header("traceparent").value_or(""));
            captured_baggage = std::string(req.header("baggage").value_or(""));
        }
        res.status(200).content_type("text/plain");
        co_await res.send("leaf");
    });
    server.router().get("/downstream", [&](Request &req, Response &res) -> Task {
        if (const auto fields = simple_http::otel::trace_fields(req)) {
            std::lock_guard lock(capture_mutex);
            captured_trace_id = fields->trace_id;
            captured_span_id = fields->span_id;
            captured_trace_flags = fields->trace_flags;
        }
        simple_http::otel::attach_trace_log_fields(req);
        if (const auto log_fields = req.get_request_state<simple_http::LogFields>()) {
            for (const auto &[key, value] : log_fields->kv) {
                if (key == "trace_id") {
                    std::lock_guard lock(capture_mutex);
                    captured_log_trace_id = value;
                }
            }
        }
        ClientConfig client_cfg;
        client_cfg.observer = client_observer;
        client_cfg.default_version = simple_http::HttpVersionPolicy::Http11;
        Client downstream{*req.io_context(), client_cfg};
        auto [ec, response] = co_await downstream.get(base_url + "/leaf").user_context(req.user_context()).send();
        downstream.shutdown();
        if (ec) {
            res.status(502);
            co_await res.send("upstream failed");
            co_return;
        }
        res.status(201).content_type("text/plain");
        co_await res.send("down");
    });
    REQUIRE(server.start() == Error{});
    const auto server_port = server.port();
    base_url = "http://127.0.0.1:" + std::to_string(server_port);

    auto response = external_get(base_url + "/downstream", make_headers("baggage", "tenant=abc"));
    CHECK_FALSE(response.ec);
    CHECK(response.status == 201);
    CHECK(response.body == "down");
    server.stop();

    auto spans = harness.take_spans();
    REQUIRE(spans.size() == 3);
    auto *root = find_span(spans, ot::trace::SpanKind::kServer, "GET /downstream");
    auto *client = find_span(spans, ot::trace::SpanKind::kClient, "GET");
    auto *leaf = find_span(spans, ot::trace::SpanKind::kServer, "GET /leaf");
    REQUIRE(root != nullptr);
    REQUIRE(client != nullptr);
    REQUIRE(leaf != nullptr);

    const auto root_trace = root->GetTraceId();
    const auto root_span_id = root->GetSpanId();
    const auto client_span_id = client->GetSpanId();
    REQUIRE(root_trace.IsValid());
    CHECK_FALSE(root->GetParentSpanId().IsValid());
    CHECK(client->GetTraceId() == root_trace);
    CHECK(client->GetParentSpanId() == root_span_id);
    CHECK(leaf->GetTraceId() == root_trace);
    CHECK(leaf->GetParentSpanId() == client_span_id);

    CHECK(leaf->GetSpanKind() == ot::trace::SpanKind::kServer);
    CHECK(string_attr(*root, "http.request.method") == "GET");
    CHECK(string_attr(*root, "url.path") == "/downstream");
    CHECK(string_attr(*root, "url.scheme") == "http");
    CHECK(string_attr(*root, "server.address") == "127.0.0.1");
    CHECK(int_attr(*root, "server.port") == static_cast<std::int64_t>(server_port));
    CHECK(string_attr(*root, "client.address") == "127.0.0.1");
    CHECK_FALSE(has_attr(*root, "network.protocol.name"));
    CHECK(string_attr(*root, "network.protocol.version") == "1.1");
    CHECK(string_attr(*root, "http.route") == "/downstream");
    CHECK(int_attr(*root, "http.response.status_code") == 201);
    CHECK(int_attr(*root, "http.response.body.size") == 4);
    CHECK(string_attr(*root, "test.server_attr") == "yes");
    CHECK(root->GetStatus() == ot::trace::StatusCode::kUnset);
    CHECK(has_event(*root, "write"));

    CHECK(string_attr(*client, "http.request.method") == "GET");
    CHECK(string_attr(*client, "url.full") == base_url + "/leaf");
    CHECK(string_attr(*client, "server.address") == "127.0.0.1");
    CHECK(int_attr(*client, "server.port") == static_cast<std::int64_t>(server_port));
    CHECK_FALSE(has_attr(*client, "network.protocol.name"));
    CHECK(int_attr(*client, "http.response.status_code") == 200);
    CHECK(int_attr(*client, "http.response.body.size") == 4);
    CHECK(string_attr(*client, "test.client_attr") == "yes");
    CHECK(client->GetStatus() == ot::trace::StatusCode::kUnset);
    CHECK(has_event(*client, "read"));

    CHECK(string_attr(*leaf, "http.route") == "/leaf");
    CHECK(int_attr(*leaf, "http.response.status_code") == 200);
    CHECK(leaf->GetStatus() == ot::trace::StatusCode::kUnset);
    CHECK(has_event(*leaf, "write"));

    {
        std::lock_guard lock(capture_mutex);
        const std::string prefix = "00-" + trace_hex(root_trace) + "-" + span_hex(client_span_id) + "-";
        REQUIRE(captured_traceparent.starts_with(prefix));
        const std::string flags = captured_traceparent.substr(prefix.size());
        REQUIRE(flags.size() == 2);
        CHECK((std::stoi(flags, nullptr, 16) & 0x01) == 0x01);
        CHECK(captured_trace_id == trace_hex(root_trace));
        CHECK(captured_span_id == span_hex(root_span_id));
        CHECK(captured_trace_flags == flags);
        CHECK(captured_log_trace_id == trace_hex(root_trace));
        CHECK(captured_baggage == "tenant=abc");
    }
    auto metrics = harness.take_metrics();
    const auto find_metric = [&](std::string name, std::vector<std::pair<std::string, std::string>> attrs) {
        const CollectedMetricPoint *found = nullptr;
        for (const auto &point : metrics) {
            if (matches_attrs(point, name, attrs)) {
                found = &point;
            }
        }
        return found;
    };

    const auto *server_duration = find_metric("http.server.request.duration", {{"http.route", "/downstream"}});
    REQUIRE(server_duration != nullptr);
    CHECK(server_duration->unit == "s");
    const auto *server_hist = ot::nostd::get_if<ot::sdk::metrics::HistogramPointData>(&server_duration->point);
    REQUIRE(server_hist != nullptr);
    CHECK(server_hist->boundaries_ == kGoDurationBuckets);
    CHECK(server_hist->count_ == 1);
    CHECK(point_int_attr(server_duration->attributes, "http.response.status_code") == 201);
    CHECK(point_string_attr(server_duration->attributes, "http.request.method") == "GET");
    CHECK(point_string_attr(server_duration->attributes, "url.scheme") == "http");
    CHECK(point_string_attr(server_duration->attributes, "network.protocol.version") == "1.1");
    CHECK(point_string_attr(server_duration->attributes, "test.server_metric_attr") == "yes");
    CHECK_FALSE(point_has_attr(server_duration->attributes, "server.address"));
    CHECK_FALSE(point_has_attr(server_duration->attributes, "server.port"));

    const auto *client_duration = find_metric("http.client.request.duration", {{"http.request.method", "GET"}});
    REQUIRE(client_duration != nullptr);
    CHECK(client_duration->unit == "s");
    const auto *client_hist = ot::nostd::get_if<ot::sdk::metrics::HistogramPointData>(&client_duration->point);
    REQUIRE(client_hist != nullptr);
    CHECK(client_hist->boundaries_ == kGoDurationBuckets);
    CHECK(client_hist->count_ == 1);
    CHECK(point_int_attr(client_duration->attributes, "http.response.status_code") == 200);
    CHECK(point_string_attr(client_duration->attributes, "server.address") == "127.0.0.1");
    CHECK(point_int_attr(client_duration->attributes, "server.port") == static_cast<std::int64_t>(server_port));
    CHECK(point_string_attr(client_duration->attributes, "network.protocol.version") == "1.1");
    CHECK(point_string_attr(client_duration->attributes, "test.client_metric_attr") == "yes");
    CHECK_FALSE(point_has_attr(client_duration->attributes, "url.scheme"));
    for (const auto &point : metrics) {
        CHECK(point.metric != "http.client.active_requests");
        CHECK(point.metric != "http.client.request.body.size");
        CHECK(point.metric != "http.server.request.body.size");
        CHECK(point.metric != "http.server.response.body.size");
    }

    const auto &resource_attrs = root->GetResource().GetAttributes();
    const auto service_it = resource_attrs.find("service.name");
    REQUIRE(service_it != resource_attrs.end());
    REQUIRE(ot::nostd::holds_alternative<std::string>(service_it->second));
    CHECK(ot::nostd::get<std::string>(service_it->second) == "otel-test-service");

    harness.runtime->shutdown();
}

// 模块: otel；层级: 适配层集成测试（内存 exporter，本机回环）
TEST_CASE("otel: filters, public endpoint links and server status mapping", "[otel][server]") {
    OTelOptions options;
    options.public_endpoint_fn = [](const simple_http::ServerExchangeInfo &info) { return info.path == "/public"; };
    const auto skip_path = simple_http::otel::filters::server_path("/skip");
    options.server_filter = [skip_path](const simple_http::ServerExchangeInfo &info) { return !skip_path(info); };
    TestHarness harness{options};
    auto observer = harness.runtime->server_observer();

    ServerConfig server_cfg;
    server_cfg.observer = observer;
    server_cfg.listen = simple_http::corosio::endpoint{simple_http::corosio::ipv4_address::loopback(), 0};
    server_cfg.shutdown_grace = 100ms;
    Server server{server_cfg};
    server.router().get("/public", [](Request &, Response &res) -> Task {
        res.status(200);
        co_await res.send("pub");
    });
    server.router().get("/fail", [](Request &, Response &) -> Task { throw std::runtime_error("boom"); });
    server.router().get("/skip", [](Request &, Response &res) -> Task {
        res.status(200);
        co_await res.send("skip");
    });
    REQUIRE(server.start() == Error{});
    const std::string base_url = "http://127.0.0.1:" + std::to_string(server.port());

    const std::string incoming_trace = "0123456789abcdef0123456789abcdef";
    const std::string incoming_span = "0123456789abcdef";
    const std::string traceparent = "00-" + incoming_trace + "-" + incoming_span + "-01";

    auto public_resp = external_get(base_url + "/public", make_headers("traceparent", traceparent));
    CHECK(public_resp.status == 200);
    auto fail_resp = external_get(base_url + "/fail", make_headers("traceparent", traceparent));
    CHECK(fail_resp.status == 500);
    auto skip_resp = external_get(base_url + "/skip", make_headers("traceparent", traceparent));
    CHECK(skip_resp.status == 200);
    auto missing_resp = external_get(base_url + "/missing", make_headers("traceparent", traceparent));
    CHECK(missing_resp.status == 404);
    server.stop();

    auto spans = harness.take_spans();
    CHECK(spans.size() == 3);
    CHECK(find_span_by_path(spans, "/skip") == nullptr);

    auto *public_span = find_span(spans, ot::trace::SpanKind::kServer, "GET /public");
    REQUIRE(public_span != nullptr);
    CHECK(trace_hex(public_span->GetTraceId()) != incoming_trace);
    CHECK_FALSE(public_span->GetParentSpanId().IsValid());
    REQUIRE(public_span->GetLinks().size() == 1);
    CHECK(trace_hex(public_span->GetLinks().front().GetSpanContext().trace_id()) == incoming_trace);
    CHECK(span_hex(public_span->GetLinks().front().GetSpanContext().span_id()) == incoming_span);
    CHECK(public_span->GetStatus() == ot::trace::StatusCode::kUnset);
    CHECK(string_attr(*public_span, "http.route") == "/public");

    auto *fail_span = find_span(spans, ot::trace::SpanKind::kServer, "GET /fail");
    REQUIRE(fail_span != nullptr);
    CHECK(trace_hex(fail_span->GetTraceId()) == incoming_trace);
    CHECK(span_hex(fail_span->GetParentSpanId()) == incoming_span);
    CHECK(fail_span->GetStatus() == ot::trace::StatusCode::kError);
    CHECK(int_attr(*fail_span, "http.response.status_code") == 500);

    auto *missing_span = find_span(spans, ot::trace::SpanKind::kServer, "GET");
    REQUIRE(missing_span != nullptr);
    CHECK(int_attr(*missing_span, "http.response.status_code") == 404);
    CHECK(missing_span->GetStatus() == ot::trace::StatusCode::kUnset);
    CHECK_FALSE(has_attr(*missing_span, "http.route"));

    harness.runtime->shutdown();
}

// 模块: otel；层级: 适配层集成测试（内存 exporter，本机回环）
TEST_CASE("otel: client filter, custom span name and error status attributes", "[otel][client]") {
    OTelOptions options;
    const auto skip_path = simple_http::otel::filters::client_path("/skip");
    options.client_filter = [skip_path](const simple_http::ClientExchangeInfo &info) { return !skip_path(info); };
    options.client_span_name = [](const simple_http::ClientExchangeInfo &info) {
        return "client " + std::string(info.path_query);
    };
    TestHarness harness{options};

    ServerConfig server_cfg;
    server_cfg.listen = simple_http::corosio::endpoint{simple_http::corosio::ipv4_address::loopback(), 0};
    server_cfg.shutdown_grace = 100ms;
    Server server{server_cfg};
    server.router().get("/err", [](Request &, Response &res) -> Task {
        res.status(500);
        co_await res.send("fail");
    });
    server.router().get("/ok", [](Request &, Response &res) -> Task {
        res.status(200);
        co_await res.send("ok");
    });
    server.router().get("/skip", [](Request &, Response &res) -> Task {
        res.status(200);
        co_await res.send("skip");
    });
    REQUIRE(server.start() == Error{});
    const std::string base_url = "http://127.0.0.1:" + std::to_string(server.port());

    simple_http::corosio::io_context ioc{1};
    ClientConfig cfg;
    cfg.observer = harness.runtime->client_observer();
    cfg.default_version = simple_http::HttpVersionPolicy::Http11;
    int err_status = 0;
    int ok_status = 0;
    int skip_status = 0;
    Error err_ec;
    Error ok_ec;
    Error skip_ec;
    run_client(ioc, [&]() -> Task {
        Client client{ioc, cfg};
        auto [e1, r1] = co_await client.get(base_url + "/err").send();
        err_ec = e1;
        err_status = r1.status;
        auto [e2, r2] = co_await client.get(base_url + "/skip").send();
        skip_ec = e2;
        skip_status = r2.status;
        auto [e3, r3] = co_await client.get(base_url + "/ok").send();
        ok_ec = e3;
        ok_status = r3.status;
        client.shutdown();
        co_return;
    });
    server.stop();
    CHECK_FALSE(err_ec);
    CHECK(err_status == 500);
    CHECK_FALSE(skip_ec);
    CHECK(skip_status == 200);
    CHECK_FALSE(ok_ec);
    CHECK(ok_status == 200);

    auto spans = harness.take_spans();
    REQUIRE(spans.size() == 2);
    auto *err_span = find_span(spans, ot::trace::SpanKind::kClient, "client /err");
    auto *ok_span = find_span(spans, ot::trace::SpanKind::kClient, "client /ok");
    REQUIRE(err_span != nullptr);
    REQUIRE(ok_span != nullptr);
    CHECK(err_span->GetStatus() == ot::trace::StatusCode::kError);
    CHECK(string_attr(*err_span, "error.type") == "500");
    CHECK(int_attr(*err_span, "http.response.status_code") == 500);
    CHECK(ok_span->GetStatus() == ot::trace::StatusCode::kUnset);
    CHECK_FALSE(has_attr(*ok_span, "error.type"));
    CHECK(int_attr(*ok_span, "http.response.status_code") == 200);

    harness.runtime->shutdown();
}

// 模块: otel；层级: 适配层集成测试（内存 metrics exporter，本机回环）
TEST_CASE("otel: Go opt-in metrics, buckets, attributes and labeler", "[otel][metrics][client][server]") {
    OTelOptions options;
    options.server_name = "metrics.example:8443";
    options.enable_server_request_body_size_metrics = true;
    options.enable_server_response_body_size_metrics = true;
    options.enable_client_active_requests = true;
    options.enable_client_request_body_size_metrics = true;
    options.record_url_scheme = true;
    options.server_metric_attributes = [](const simple_http::ServerExchangeInfo &, std::vector<Attribute> &attrs) {
        attrs.push_back(Attribute{"test.server_label", std::string{"srv"}});
    };
    options.client_metric_attributes = [](const simple_http::ClientExchangeInfo &, std::vector<Attribute> &attrs) {
        attrs.push_back(Attribute{"test.client_label", std::string{"cli"}});
    };
    TestHarness harness{options};

    ServerConfig server_cfg;
    server_cfg.observer = harness.runtime->server_observer();
    server_cfg.listen = simple_http::corosio::endpoint{simple_http::corosio::ipv4_address::loopback(), 0};
    server_cfg.shutdown_grace = 100ms;
    Server server{server_cfg};
    server.router().post("/metrics", [](Request &req, Response &res) -> Task {
        auto [ec, body] = co_await req.body().read_all();
        res.status(ec ? 400 : 200).content_type("text/plain");
        co_await res.send("world!");
    });
    REQUIRE(server.start() == Error{});
    const auto server_port = server.port();
    const std::string url = "http://127.0.0.1:" + std::to_string(server_port) + "/metrics";

    simple_http::corosio::io_context ioc{1};
    ClientConfig client_cfg;
    client_cfg.observer = harness.runtime->client_observer();
    client_cfg.default_version = simple_http::HttpVersionPolicy::Http11;
    Error out_ec;
    simple_http::ClientResponse response;
    run_client(ioc, [&]() -> Task {
        Client client{ioc, client_cfg};
        auto [ec, r] = co_await client.post(url).body("hello").send();
        out_ec = ec;
        response = std::move(r);
        client.shutdown();
        co_return;
    });
    server.stop();
    CHECK_FALSE(out_ec);
    CHECK(response.status == 200);
    CHECK(response.body == "world!");

    auto spans = harness.take_spans();
    CHECK(spans.size() == 2);
    auto metrics = harness.take_metrics();
    const auto find_metric = [&](std::string name, std::vector<std::pair<std::string, std::string>> attrs) {
        const CollectedMetricPoint *found = nullptr;
        for (const auto &point : metrics) {
            if (matches_attrs(point, name, attrs)) {
                found = &point;
            }
        }
        return found;
    };

    const auto *server_duration =
        find_metric("http.server.request.duration", {{"http.route", "/metrics"}, {"test.server_label", "srv"}});
    REQUIRE(server_duration != nullptr);
    CHECK(server_duration->unit == "s");
    const auto *server_duration_hist = ot::nostd::get_if<ot::sdk::metrics::HistogramPointData>(&server_duration->point);
    REQUIRE(server_duration_hist != nullptr);
    CHECK(server_duration_hist->boundaries_ == kGoDurationBuckets);
    CHECK(server_duration_hist->count_ == 1);
    CHECK(point_string_attr(server_duration->attributes, "http.request.method") == "POST");
    CHECK(point_string_attr(server_duration->attributes, "url.scheme") == "http");
    CHECK(point_string_attr(server_duration->attributes, "network.protocol.version") == "1.1");
    CHECK(point_string_attr(server_duration->attributes, "server.address") == "metrics.example");
    CHECK(point_int_attr(server_duration->attributes, "server.port") == 8443);
    CHECK(point_int_attr(server_duration->attributes, "http.response.status_code") == 200);

    const auto *server_req_size =
        find_metric("http.server.request.body.size", {{"http.route", "/metrics"}, {"test.server_label", "srv"}});
    REQUIRE(server_req_size != nullptr);
    CHECK(server_req_size->unit == "By");
    const auto *server_req_hist = ot::nostd::get_if<ot::sdk::metrics::HistogramPointData>(&server_req_size->point);
    REQUIRE(server_req_hist != nullptr);
    CHECK(server_req_hist->count_ == 1);
    CHECK(point_sum(*server_req_hist) == 5.0);

    const auto *server_resp_size =
        find_metric("http.server.response.body.size", {{"http.route", "/metrics"}, {"test.server_label", "srv"}});
    REQUIRE(server_resp_size != nullptr);
    CHECK(server_resp_size->unit == "By");
    const auto *server_resp_hist = ot::nostd::get_if<ot::sdk::metrics::HistogramPointData>(&server_resp_size->point);
    REQUIRE(server_resp_hist != nullptr);
    CHECK(server_resp_hist->count_ == 1);
    CHECK(point_sum(*server_resp_hist) == 6.0);

    const auto *client_duration =
        find_metric("http.client.request.duration", {{"http.request.method", "POST"}, {"test.client_label", "cli"}});
    REQUIRE(client_duration != nullptr);
    CHECK(client_duration->unit == "s");
    const auto *client_duration_hist = ot::nostd::get_if<ot::sdk::metrics::HistogramPointData>(&client_duration->point);
    REQUIRE(client_duration_hist != nullptr);
    CHECK(client_duration_hist->boundaries_ == kGoDurationBuckets);
    CHECK(client_duration_hist->count_ == 1);
    CHECK(point_int_attr(client_duration->attributes, "http.response.status_code") == 200);
    CHECK(point_string_attr(client_duration->attributes, "server.address") == "127.0.0.1");
    CHECK(point_int_attr(client_duration->attributes, "server.port") == static_cast<std::int64_t>(server_port));
    CHECK(point_string_attr(client_duration->attributes, "url.scheme") == "http");
    CHECK(point_string_attr(client_duration->attributes, "network.protocol.version") == "1.1");
    CHECK_FALSE(point_has_attr(client_duration->attributes, "error.type"));

    const auto *client_req_size =
        find_metric("http.client.request.body.size", {{"http.request.method", "POST"}, {"test.client_label", "cli"}});
    REQUIRE(client_req_size != nullptr);
    CHECK(client_req_size->unit == "By");
    const auto *client_req_hist = ot::nostd::get_if<ot::sdk::metrics::HistogramPointData>(&client_req_size->point);
    REQUIRE(client_req_hist != nullptr);
    CHECK(client_req_hist->count_ == 1);
    CHECK(point_sum(*client_req_hist) == 5.0);
    CHECK(point_int_attr(client_req_size->attributes, "http.response.status_code") == 200);
    CHECK(point_string_attr(client_req_size->attributes, "url.scheme") == "http");

    const auto *active =
        find_metric("http.client.active_requests", {{"http.request.method", "POST"}, {"test.client_label", "cli"}});
    REQUIRE(active != nullptr);
    CHECK(active->unit == "{request}");
    const auto *active_sum = ot::nostd::get_if<ot::sdk::metrics::SumPointData>(&active->point);
    REQUIRE(active_sum != nullptr);
    CHECK(point_value(*active_sum) == 0.0);
    CHECK(point_string_attr(active->attributes, "server.address") == "127.0.0.1");
    CHECK(point_int_attr(active->attributes, "server.port") == static_cast<std::int64_t>(server_port));
    CHECK(point_string_attr(active->attributes, "url.scheme") == "http");
    CHECK_FALSE(point_has_attr(active->attributes, "http.response.status_code"));

    harness.runtime->shutdown();
}

// 模块: otel；层级: 适配层单元测试
TEST_CASE("otel: opt-in environment helper and filter predicates", "[otel]") {
    ::setenv("OTEL_GO_X_HTTP_METRICS_OPTIN",
             "http.client.active_requests, http.client.request.body.size,http.server.request.body.size,"
             "http.server.response.body.size,unknown",
             1);
    ::setenv("OTEL_GO_X_HTTP_METRIC_ATTRIBUTES_OPTIN", "url.scheme", 1);
    OTelOptions options;
    simple_http::otel::apply_environment_opt_ins(options);
    CHECK(options.enable_client_active_requests);
    CHECK(options.enable_client_request_body_size_metrics);
    CHECK(options.enable_server_request_body_size_metrics);
    CHECK(options.enable_server_response_body_size_metrics);
    CHECK(options.record_url_scheme);
    ::unsetenv("OTEL_GO_X_HTTP_METRICS_OPTIN");
    ::unsetenv("OTEL_GO_X_HTTP_METRIC_ATTRIBUTES_OPTIN");

    simple_http::ServerExchangeInfo server_info;
    server_info.method = Method::Post;
    server_info.method_token = "POST";
    server_info.path = "/items";
    server_info.query = "a=1";
    server_info.authority = "example.test";
    CHECK(simple_http::otel::filters::server_method("POST")(server_info));
    CHECK(simple_http::otel::filters::server_path("/items")(server_info));
    CHECK(simple_http::otel::filters::server_host("example.test")(server_info));
    CHECK(simple_http::otel::filters::server_query("a=1")(server_info));

    simple_http::ClientExchangeInfo client_info;
    client_info.method = Method::Get;
    client_info.method_token = "GET";
    client_info.path_query = "/items?a=1";
    client_info.authority = "example.test";
    CHECK(simple_http::otel::filters::client_method("GET")(client_info));
    CHECK(simple_http::otel::filters::client_path("/items")(client_info));
    CHECK(simple_http::otel::filters::client_host("example.test")(client_info));
    CHECK(simple_http::otel::filters::client_query("a=1")(client_info));
}

// 模块: otel；层级: 适配层集成测试（内存 logs exporter）
TEST_CASE("otel: log sink maps severity, attrs, source and trace fields", "[otel][logs]") {
    TestHarness harness{OTelOptions{}};
    auto sink = harness.runtime->log_sink();
    REQUIRE(sink != nullptr);

    const std::string message = "hello log";
    const std::string trace_id = "0123456789abcdef0123456789abcdef";
    const std::string span_id = "0123456789abcdef";
    const std::string trace_flags = "01";
    std::vector<simple_http::Attr> attrs;
    attrs.emplace_back("custom.str", std::string_view{"value"});
    attrs.emplace_back("custom.int", static_cast<std::int64_t>(42));
    attrs.emplace_back("custom.double", 1.5);
    attrs.emplace_back("custom.bool", true);
    attrs.emplace_back("trace_id", std::string_view{trace_id});
    attrs.emplace_back("span_id", std::string_view{span_id});
    attrs.emplace_back("trace_flags", std::string_view{trace_flags});
    const simple_http::LogRecord record{simple_http::LogLevel::Warn, "testcat", simple_http::source_location::current(),
                                        message,
                                        simple_http::span<const simple_http::Attr>{attrs.data(), attrs.size()}};
    sink->log(record);

    auto logs = harness.take_logs();
    REQUIRE(logs->size() == 1);
    const auto &captured = logs->front();
    CHECK(captured.severity == ot::logs::Severity::kWarn);
    CHECK(captured.severity_text == "WARN");
    CHECK(captured.body == "hello log");
    CHECK(captured.scope_name == "simple_http");
    CHECK(captured.scope_version == SIMPLE_HTTP_VERSION_STR);
    CHECK(span_hex(captured.span_id) == span_id);
    CHECK(trace_hex(captured.trace_id) == trace_id);
    CHECK(captured.trace_flags.flags() == 0x01);
    auto attr_string = [&](std::string_view key) {
        const auto it = captured.attributes.find(std::string(key));
        REQUIRE(it != captured.attributes.end());
        const auto *value = ot::nostd::get_if<std::string>(&it->second);
        REQUIRE(value != nullptr);
        return *value;
    };
    CHECK(attr_string("log.category") == "testcat");
    CHECK(attr_string("custom.str") == "value");
    CHECK(attr_string("trace_id") == trace_id);
    CHECK(attr_string("code.file.path").find("test_otel.cpp") != std::string::npos);
    CHECK_FALSE(attr_string("code.function.name").empty());
    const auto line_it = captured.attributes.find("code.line.number");
    REQUIRE(line_it != captured.attributes.end());
    const auto *line = ot::nostd::get_if<std::int64_t>(&line_it->second);
    REQUIRE(line != nullptr);
    CHECK(*line > 0);
    const auto int_it = captured.attributes.find("custom.int");
    REQUIRE(int_it != captured.attributes.end());
    const auto *int_value = ot::nostd::get_if<std::int64_t>(&int_it->second);
    REQUIRE(int_value != nullptr);
    CHECK(*int_value == 42);

    harness.runtime->shutdown();
}

struct CapturedPhase {
    std::string phase;
    bool reused = false;
    Error error;
};

// 模块: otel；层级: 适配层集成测试（ClientTrace 阶段回调）
TEST_CASE("otel: client trace phase callbacks cover new and reused H1 connections", "[otel][client][trace]") {
    std::mutex mutex;
    std::vector<CapturedPhase> phases;
    OTelOptions options;
    options.client_trace = [&](const simple_http::ClientExchangeInfo &,
                               const simple_http::otel::ClientTraceEvent &event) {
        std::lock_guard lock(mutex);
        phases.push_back(CapturedPhase{std::string(event.phase), event.reused, event.error});
    };
    TestHarness harness{options};

    ServerConfig server_cfg;
    server_cfg.listen = simple_http::corosio::endpoint{simple_http::corosio::ipv4_address::loopback(), 0};
    server_cfg.shutdown_grace = 100ms;
    Server server{server_cfg};
    server.router().get("/trace", [](Request &, Response &res) -> Task {
        res.status(200);
        co_await res.send("ok");
    });
    REQUIRE(server.start() == Error{});
    const std::string url = "http://127.0.0.1:" + std::to_string(server.port()) + "/trace";

    simple_http::corosio::io_context ioc{1};
    ClientConfig cfg;
    cfg.observer = harness.runtime->client_observer();
    cfg.default_version = simple_http::HttpVersionPolicy::Http11;
    int first_status = 0;
    int second_status = 0;
    run_client(ioc, [&]() -> Task {
        Client client{ioc, cfg};
        auto [ec1, r1] = co_await client.get(url).send();
        if (!ec1) {
            first_status = r1.status;
        }
        auto [ec2, r2] = co_await client.get(url).send();
        if (!ec2) {
            second_status = r2.status;
        }
        client.shutdown();
        co_return;
    });
    server.stop();
    CHECK(first_status == 200);
    CHECK(second_status == 200);

    auto count_phase = [&](std::string_view name) {
        std::lock_guard lock(mutex);
        return static_cast<int>(std::count_if(phases.begin(), phases.end(),
                                              [&](const CapturedPhase &phase) { return phase.phase == name; }));
    };
    auto got_conn_reused = [&]() {
        std::lock_guard lock(mutex);
        std::vector<bool> reused;
        for (const auto &phase : phases) {
            if (phase.phase == "got_conn") {
                reused.push_back(phase.reused);
            }
        }
        return reused;
    };
    CHECK(count_phase("get_conn") == 2);
    CHECK(got_conn_reused() == std::vector<bool>{false, true});
    CHECK(count_phase("dns_start") >= 1);
    CHECK(count_phase("dns_done") >= 1);
    CHECK(count_phase("connect_start") >= 1);
    CHECK(count_phase("connect_done") >= 1);
    CHECK(count_phase("tls_handshake_start") == 0);
    CHECK(count_phase("wrote_headers") == 2);
    CHECK(count_phase("wrote_request") == 2);
    CHECK(count_phase("got_first_response_byte") == 2);
    {
        std::lock_guard lock(mutex);
        for (const auto &phase : phases) {
            CHECK_FALSE(static_cast<bool>(phase.error));
        }
    }
    harness.runtime->shutdown();
}

// 模块: otel；层级: 适配层集成测试（H2 ClientTrace 语义阶段）
TEST_CASE("otel: client trace emits H2 semantic phases once per stream", "[otel][client][trace][h2]") {
    std::mutex mutex;
    std::vector<std::string> phases;
    OTelOptions options;
    options.client_trace = [&](const simple_http::ClientExchangeInfo &,
                               const simple_http::otel::ClientTraceEvent &event) {
        std::lock_guard lock(mutex);
        phases.emplace_back(event.phase);
    };
    TestHarness harness{options};

    ServerConfig server_cfg;
    server_cfg.listen = simple_http::corosio::endpoint{simple_http::corosio::ipv4_address::loopback(), 0};
    server_cfg.h2_only = true;
    server_cfg.shutdown_grace = 100ms;
    Server server{server_cfg};
    server.router().get("/trace", [](Request &, Response &res) -> Task {
        res.status(200);
        co_await res.send("ok");
    });
    REQUIRE(server.start() == Error{});
    const std::string url = "http://127.0.0.1:" + std::to_string(server.port()) + "/trace";

    simple_http::corosio::io_context ioc{1};
    ClientConfig cfg;
    cfg.observer = harness.runtime->client_observer();
    cfg.enable_http2 = true;
    int status = 0;
    run_client(ioc, [&]() -> Task {
        Client client{ioc, cfg};
        auto [ec, response] = co_await client.get(url).version(simple_http::HttpVersionPolicy::Http2).send();
        if (!ec) {
            status = response.status;
        }
        client.shutdown();
        co_return;
    });
    server.stop();
    CHECK(status == 200);

    std::lock_guard lock(mutex);
    const auto has = [&](std::string_view name) {
        return std::find(phases.begin(), phases.end(), name) != phases.end();
    };
    CHECK(has("get_conn"));
    CHECK(has("got_conn"));
    CHECK(has("connect_start"));
    CHECK(has("connect_done"));
    CHECK(has("wrote_headers"));
    CHECK(has("wrote_request"));
    CHECK(has("got_first_response_byte"));
    CHECK(std::count(phases.begin(), phases.end(), "wrote_headers") == 1);
    CHECK(std::count(phases.begin(), phases.end(), "wrote_request") == 1);
    CHECK(std::count(phases.begin(), phases.end(), "got_first_response_byte") == 1);
    const auto headers_it = std::find(phases.begin(), phases.end(), "wrote_headers");
    const auto request_it = std::find(phases.begin(), phases.end(), "wrote_request");
    const auto first_byte_it = std::find(phases.begin(), phases.end(), "got_first_response_byte");
    CHECK(headers_it < request_it);
    CHECK(request_it < first_byte_it);
    harness.runtime->shutdown();
}

// 模块: otel；层级: 错误路径与客户端/dev 细节回归（2026-12-22 review）
TEST_CASE("otel: client body error keeps error.type and failed request omits body size", "[otel][client]") {
    OTelOptions options;
    TestHarness harness{options};

    ServerConfig server_cfg;
    server_cfg.listen = simple_http::corosio::endpoint{simple_http::corosio::ipv4_address::loopback(), 0};
    server_cfg.shutdown_grace = 100ms;
    Server server{server_cfg};
    server.router().get("/trunc", [](Request &, Response &res) -> Task {
        co_await res.begin();
        co_await res.write("partial");
        throw std::runtime_error("abort");
    });
    REQUIRE(server.start() == Error{});
    const std::string base_url = "http://127.0.0.1:" + std::to_string(server.port());

    simple_http::corosio::io_context ioc{1};
    ClientConfig cfg;
    cfg.observer = harness.runtime->client_observer();
    cfg.default_version = simple_http::HttpVersionPolicy::Http11;
    Error trunc_ec;
    int trunc_status = 0;
    run_client(ioc, [&]() -> Task {
        Client client{ioc, cfg};
        auto [ec, response] = co_await client.get(base_url + "/trunc").send();
        trunc_ec = ec;
        trunc_status = response.status;
        client.shutdown();
        co_return;
    });
    server.stop();
    CHECK(static_cast<bool>(trunc_ec));
    CHECK(trunc_status == 200);

    auto spans = harness.take_spans();
    REQUIRE(spans.size() == 1);
    const auto *span = spans.front().get();
    REQUIRE(span != nullptr);
    CHECK(span->GetStatus() == ot::trace::StatusCode::kError);
    CHECK(has_attr(*span, "error.type"));
    CHECK(int_attr(*span, "http.response.status_code") == 200);

    server.stop();
    // A dial failure before any response must not report the full request body.
    ServerConfig dead_cfg;
    dead_cfg.listen = simple_http::corosio::endpoint{simple_http::corosio::ipv4_address::loopback(), 0};
    Server dead_server{dead_cfg};
    REQUIRE(dead_server.start() == Error{});
    const std::string dead_url = "http://127.0.0.1:" + std::to_string(dead_server.port()) + "/down";
    dead_server.stop();
    simple_http::corosio::io_context ioc2{1};
    run_client(ioc2, [&]() -> Task {
        Client client{ioc2, cfg};
        auto [ec, response] = co_await client.post(dead_url).body(std::string(4096, 'x')).send();
        (void)ec;
        (void)response;
        client.shutdown();
        co_return;
    });
    auto spans2 = harness.take_spans();
    for (const auto &candidate : spans2) {
        if (candidate && candidate->GetSpanKind() == ot::trace::SpanKind::kClient) {
            CHECK_FALSE(has_attr(*candidate, "http.request.body.size"));
        }
    }
    harness.runtime->shutdown();
}

TEST_CASE("otel: cancelled server exchange without response is not an invalid status", "[otel][server]") {
    OTelOptions options;
    TestHarness harness{options};

    ServerConfig server_cfg;
    server_cfg.observer = harness.runtime->server_observer();
    server_cfg.listen = simple_http::corosio::endpoint{simple_http::corosio::ipv4_address::loopback(), 0};
    server_cfg.shutdown_grace = 100ms;
    Server server{server_cfg};
    server.router().get("/cancel", [](Request &req, Response &) -> Task {
        req.cancel();
        throw std::runtime_error("cancelled");
    });
    REQUIRE(server.start() == Error{});
    const std::string base_url = "http://127.0.0.1:" + std::to_string(server.port());
    auto response = external_get(base_url + "/cancel");
    CHECK(static_cast<bool>(response.ec));
    server.stop();

    auto spans = harness.take_spans();
    auto *span = find_span(spans, ot::trace::SpanKind::kServer, "GET /cancel");
    REQUIRE(span != nullptr);
    CHECK(span->GetStatus() == ot::trace::StatusCode::kError);
    CHECK_FALSE(has_attr(*span, "http.response.status_code"));
    harness.runtime->shutdown();
}

// 模块: otel；层级: trace_fields 与传播上下文解耦（2026-12-22 review U2）
TEST_CASE("otel: disabled tracing keeps propagation but exposes no local trace_fields", "[otel][server]") {
    OTelOptions options;
    options.enable_trace = false;
    options.propagate_trace_context = true;
    options.propagate_baggage = true;
    TestHarness harness{options};

    std::mutex mutex;
    bool handler_had_local_fields = true;
    bool handler_log_fields_had_trace = true;
    std::string leaf_traceparent;
    bool leaf_had_local_fields = true;

    ServerConfig server_cfg;
    server_cfg.observer = harness.runtime->server_observer();
    server_cfg.listen = simple_http::corosio::endpoint{simple_http::corosio::ipv4_address::loopback(), 0};
    server_cfg.shutdown_grace = 100ms;
    Server server{server_cfg};
    server.router().get("/leaf", [&](Request &req, Response &res) -> Task {
        std::lock_guard lock(mutex);
        leaf_traceparent = std::string(req.header("traceparent").value_or(""));
        leaf_had_local_fields = simple_http::otel::trace_fields(req).has_value();
        res.status(200);
        co_await res.send("leaf");
    });
    server.router().get("/handler", [&](Request &req, Response &res) -> Task {
        const auto fields = simple_http::otel::trace_fields(req);
        simple_http::otel::attach_trace_log_fields(req);
        {
            std::lock_guard lock(mutex);
            handler_had_local_fields = fields.has_value();
            handler_log_fields_had_trace = false;
            if (const auto log_fields = req.get_request_state<simple_http::LogFields>()) {
                for (const auto &[key, value] : log_fields->kv) {
                    if (key == "trace_id" || key == "span_id" || key == "trace_flags") {
                        handler_log_fields_had_trace = true;
                    }
                }
            }
        }
        ClientConfig downstream_cfg;
        downstream_cfg.observer = harness.runtime->client_observer();
        Client downstream{*req.io_context(), downstream_cfg};
        const std::string base = "http://127.0.0.1:" + std::to_string(server.port());
        auto [ec, response] = co_await downstream.get(base + "/leaf").user_context(req.user_context()).send();
        downstream.shutdown();
        res.status(ec ? 502 : response.status);
        co_await res.send("handler");
    });
    REQUIRE(server.start() == Error{});
    const std::string base = "http://127.0.0.1:" + std::to_string(server.port());
    const std::string incoming_trace = "0123456789abcdef0123456789abcdef";
    const std::string incoming_span = "0123456789abcdef";
    const std::string traceparent = "00-" + incoming_trace + "-" + incoming_span + "-01";
    auto response = external_get(base + "/handler", make_headers("traceparent", traceparent));
    CHECK(response.status == 200);
    server.stop();

    CHECK_FALSE(handler_had_local_fields);
    CHECK_FALSE(handler_log_fields_had_trace);
    CHECK_FALSE(leaf_had_local_fields);
    CHECK(leaf_traceparent.find(incoming_trace) != std::string::npos);
    CHECK(harness.take_spans().empty());
    harness.runtime->shutdown();
}

// 模块: otel；层级: 适配层单元测试
TEST_CASE("otel: manual propagation headers survive when nothing is injected", "[otel]") {
    simple_http::otel::OTelOptions options;
    options.enable_trace = false;
    auto observer = simple_http::otel::make_client_observer(options);
    Headers headers;
    const std::string manual_traceparent = "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01";
    headers.add("traceparent", manual_traceparent);
    headers.add("baggage", "tenant=abc");
    simple_http::ClientExchangeInfo info;
    info.method = Method::Get;
    info.method_token = "GET";
    info.scheme = "http";
    info.authority = "example.test";
    info.path_query = "/";
    info.request_headers = &headers;
    REQUIRE(observer->on_exchange_start(info));
    CHECK(headers.get("traceparent").value_or("") == manual_traceparent);
    CHECK(headers.get("baggage").value_or("") == "tenant=abc");
}

TEST_CASE("otel: custom metric attributes override standard metric keys", "[otel][metrics]") {
    OTelOptions options;
    const auto server_custom = [](const simple_http::ServerExchangeInfo &, std::vector<Attribute> &attrs) {
        attrs.push_back(Attribute{"http.request.method", std::string{"CUSTOM"}});
    };
    const auto client_custom = [](const simple_http::ClientExchangeInfo &, std::vector<Attribute> &attrs) {
        attrs.push_back(Attribute{"http.request.method", std::string{"CUSTOM"}});
    };
    options.server_metric_attributes = server_custom;
    options.server_attributes = server_custom;
    options.client_metric_attributes = client_custom;
    options.client_attributes = client_custom;
    TestHarness harness{options};

    ServerConfig server_cfg;
    server_cfg.observer = harness.runtime->server_observer();
    server_cfg.listen = simple_http::corosio::endpoint{simple_http::corosio::ipv4_address::loopback(), 0};
    server_cfg.shutdown_grace = 100ms;
    Server server{server_cfg};
    server.router().get("/attr", [](Request &, Response &res) -> Task {
        res.status(200).content_type("text/plain");
        co_await res.send("ok");
    });
    REQUIRE(server.start() == Error{});
    const std::string url = "http://127.0.0.1:" + std::to_string(server.port()) + "/attr";

    simple_http::corosio::io_context ioc{1};
    ClientConfig client_cfg;
    client_cfg.observer = harness.runtime->client_observer();
    client_cfg.default_version = simple_http::HttpVersionPolicy::Http11;
    run_client(ioc, [&]() -> Task {
        Client client{ioc, client_cfg};
        auto [ec, response] = co_await client.get(url).send();
        CHECK(!ec);
        CHECK(response.status == 200);
        client.shutdown();
        co_return;
    });
    server.stop();

    const auto spans = harness.take_spans();
    const auto *server_span = find_span(spans, ot::trace::SpanKind::kServer, "GET /attr");
    REQUIRE(server_span != nullptr);
    CHECK(string_attr(*server_span, "http.request.method") == "CUSTOM");
    const auto metrics = harness.take_metrics();
    const CollectedMetricPoint *server_duration = nullptr;
    const CollectedMetricPoint *client_duration = nullptr;
    for (const auto &point : metrics) {
        if (point.metric == "http.server.request.duration") {
            server_duration = &point;
        } else if (point.metric == "http.client.request.duration") {
            client_duration = &point;
        }
    }
    REQUIRE(server_duration != nullptr);
    REQUIRE(client_duration != nullptr);
    CHECK(point_string_attr(server_duration->attributes, "http.request.method") == "CUSTOM");
    CHECK(point_string_attr(client_duration->attributes, "http.request.method") == "CUSTOM");
}

TEST_CASE("otel: shutdown and flush are serialized and idempotent across threads", "[otel][lifecycle]") {
    auto runtime = simple_http::otel::make_runtime();
    std::thread first([&] { runtime->shutdown(); });
    std::thread second([&] {
        runtime->flush();
        runtime->shutdown();
    });
    first.join();
    second.join();
    runtime->flush();
    SUCCEED();
}

TEST_CASE("otel: callbacks after shutdown do not touch the closed provider", "[otel][lifecycle]") {
    OTelOptions options;
    options.enable_trace = true;
    auto runtime = simple_http::otel::make_runtime(options);
    auto observer = runtime->server_observer();
    runtime->shutdown();
    simple_http::ServerExchangeInfo info;
    CHECK_FALSE(observer->on_server_start(info));
    SUCCEED();
}

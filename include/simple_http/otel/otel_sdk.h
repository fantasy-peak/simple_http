#pragma once

// Advanced setup header. Applications that already own an OpenTelemetry C++
// SDK provider include this in their setup translation unit and pass the
// provider handle to the adapter. Ordinary application code only needs otel.h.

#include <memory>

#include "simple_http/otel/otel.h"

#include <opentelemetry/logs/logger_provider.h>
#include <opentelemetry/metrics/meter_provider.h>
#include <opentelemetry/trace/tracer_provider.h>

namespace simple_http::otel {

struct SdkHandles {
    // Optional providers; the adapter does not take ownership and never shuts
    // them down on destruction. If meter_provider is null metrics are no-ops.
    std::shared_ptr<opentelemetry::trace::TracerProvider> tracer_provider;
    std::shared_ptr<opentelemetry::metrics::MeterProvider> meter_provider;
    std::shared_ptr<opentelemetry::logs::LoggerProvider> logger_provider;
};

[[nodiscard]] std::shared_ptr<OTelRuntime> make_runtime(OTelOptions options, SdkHandles handles);
[[nodiscard]] std::shared_ptr<ServerObserver> make_server_observer(OTelOptions options, SdkHandles handles);
[[nodiscard]] std::shared_ptr<ClientObserver> make_client_observer(OTelOptions options, SdkHandles handles);
[[nodiscard]] std::shared_ptr<LogSink> make_log_sink(OTelOptions options, SdkHandles handles);

} // namespace simple_http::otel

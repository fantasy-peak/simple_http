#pragma once

// Request/exchange cancellation cause. Distinct from the transport error
// (always operation_canceled) so logs, observers and retry policy can tell an
// intentional handler abort from a timeout, peer reset or server shutdown.

#include <cstdint>
#include <string_view>

namespace simple_http {

enum class CancelReason : std::uint8_t {
    None = 0,
    HandlerAbort,       // handler called Request::cancel()/abort()
    HandlerDone,        // handler scope ended; framework canceled background work
    ClientDisconnected, // peer connection closed or reset
    PeerReset,          // RAD stream reset / protocol reset by peer
    ServerShutdown,     // Server is stopping
    ShutdownGraceExpired,
    CallerCanceled, // caller's coroutine stop token was requested
    ClientShutdown, // Client::shutdown()/close_idle canceled this request
    RequestTimeout,
    ReadTimeout,
    WriteTimeout,
    IdleTimeout,
};

[[nodiscard]] inline constexpr std::string_view to_string(CancelReason reason) noexcept {
    switch (reason) {
    case CancelReason::None:
        return "none";
    case CancelReason::HandlerAbort:
        return "handler_abort";
    case CancelReason::HandlerDone:
        return "handler_done";
    case CancelReason::ClientDisconnected:
        return "client_disconnected";
    case CancelReason::PeerReset:
        return "peer_reset";
    case CancelReason::ServerShutdown:
        return "server_shutdown";
    case CancelReason::ShutdownGraceExpired:
        return "shutdown_grace_expired";
    case CancelReason::CallerCanceled:
        return "caller_canceled";
    case CancelReason::ClientShutdown:
        return "client_shutdown";
    case CancelReason::RequestTimeout:
        return "request_timeout";
    case CancelReason::ReadTimeout:
        return "read_timeout";
    case CancelReason::WriteTimeout:
        return "write_timeout";
    case CancelReason::IdleTimeout:
        return "idle_timeout";
    }
    return "unknown";
}

} // namespace simple_http

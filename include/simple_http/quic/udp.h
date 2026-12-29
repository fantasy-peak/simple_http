#pragma once

// QUIC UDP socket facade. It owns a corosio::udp_socket for lifecycle and
// readiness waits, and delegates non-blocking batched send/receive to the
// selected platform backend (see detail/udp_platform.h). Protocol code only
// sees UdpDatagram / ReceivedDatagram; no OS socket structs or syscalls leak
// here.

#if defined(unix) || defined(__unix__) || defined(__APPLE__)

#include "simple_http/core/async_types.h"
#include "simple_http/core/span.h"
#include "simple_http/quic/datagram.h"
#include "simple_http/quic/detail/udp_platform.h"
#include "simple_http/quic/detail/udp_types.h"
#include "simple_http/quic/endpoint_type.h"

#include <boost/capy/ex/run.hpp>
#include <boost/corosio/endpoint.hpp>
#include <boost/corosio/family.hpp>
#include <boost/corosio/io_context.hpp>
#include <boost/corosio/socket_option.hpp>
#include <boost/corosio/udp_socket.hpp>
#include <boost/corosio/wait_type.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <stop_token>
#include <system_error>
#include <vector>

namespace simple_http {

class QuicUdp {
  public:
    // Throws std::system_error on open/bind failure (startup-time error).
    QuicUdp(corosio::io_context &context, corosio::endpoint bind_address, bool reuse_port = true,
            QuicUdpOptions options = {})
        : m_socket(context) {
        const corosio::family family = bind_address.is_v4() ? corosio::family::v4 : corosio::family::v6;
        if (auto ec = m_socket.open(family)) {
            throw std::system_error(ec);
        }
        if (reuse_port) {
            (void)m_socket.set_option(corosio::socket_option::reuse_port{true});
        }
        if (auto ec = m_socket.bind(bind_address)) {
            m_socket.close();
            throw std::system_error(ec);
        }
        m_platform.emplace(m_socket, options);
        m_caps = m_platform->capabilities();
        m_recv_slot_size = std::max<std::size_t>(1, options.max_datagram_size);
        if (m_caps.max_gro_segments > 1) {
            m_recv_slot_size *= m_caps.max_gro_segments;
        }
        m_recv_scratch.resize(m_caps.max_receive_batch * m_recv_slot_size);
        m_received.resize(m_caps.max_receive_batch);
    }

    QuicUdp(const QuicUdp &) = delete;
    QuicUdp &operator=(const QuicUdp &) = delete;
    QuicUdp(QuicUdp &&) = delete;
    QuicUdp &operator=(QuicUdp &&) = delete;

    ~QuicUdp() {
        m_platform.reset();
        m_socket.close();
    }

    [[nodiscard]] UdpCapabilities capabilities() const noexcept { return m_caps; }
    [[nodiscard]] corosio::endpoint local_endpoint() const noexcept { return m_socket.local_endpoint(); }

    [[nodiscard]] Error set_receive_buffer(std::size_t bytes) noexcept {
        return quic::detail::UdpPlatform::set_receive_buffer(m_socket, bytes);
    }

    // Non-blocking prefix send. Returns the number of leading logical items
    // accepted; a zero count with ec == udp_would_block_error() means retry
    // after writability. If a GSO item has to be split because segmentation
    // was unavailable/failed, a WouldBlock mid-split reports the item as
    // unsent, so a retry can duplicate already-sent segments; QUIC deduplicates
    // by packet number.
    [[nodiscard]] Result<std::size_t> try_send(span<const UdpDatagram> items) noexcept {
        if (items.empty()) {
            return Result<std::size_t>{Error{}, 0};
        }
        const std::size_t limit = std::min(items.size(), m_caps.max_send_batch);
        if (limit == 0) {
            return Result<std::size_t>{Error{}, 0};
        }
        bool any_segmented = false;
        for (std::size_t i = 0; i < limit; ++i) {
            if (items[i].segment_size != 0) {
                any_segmented = true;
                break;
            }
        }
        if (any_segmented && !m_caps.supports_segmentation()) {
            return try_send_split(items, limit);
        }

        Error ec;
        const std::size_t sent = m_platform->send(items.subspan(0, limit), ec);
        if (ec && any_segmented && m_platform->should_disable_gso(ec)) {
            m_platform->disable_gso();
            m_caps.max_gso_segments = 1;
            return try_send_split(items, limit);
        }
        if (sent > 0) {
            return Result<std::size_t>{Error{}, sent};
        }
        return Result<std::size_t>{ec ? ec : udp_would_block_error(), 0};
    }

    // Async send: only WouldBlock retries after waiting for writability.
    capy::task<Result<std::size_t>> send(span<const UdpDatagram> items) { co_return co_await send_impl(items); }

    // As above, with the writability wait also cancelled by `token`.
    capy::task<Result<std::size_t>> send(span<const UdpDatagram> items, std::stop_token token) {
        if (token.stop_requested()) {
            co_return Result<std::size_t>{make_error_code(std::errc::operation_canceled), 0};
        }
        co_return co_await capy::run(token)(send_impl(items));
    }

    // Waits for readability, then returns up to one platform receive batch.
    // The returned span points into internal scratch and is valid until the
    // next receive() call.
    capy::task<Result<span<const ReceivedDatagram>>> receive() {
        for (;;) {
            auto [wait_ec] = co_await m_socket.wait(corosio::wait_type::read);
            if (wait_ec) {
                co_return Result<span<const ReceivedDatagram>>{wait_ec, span<const ReceivedDatagram>{}};
            }
            Error ec;
            span<std::uint8_t> scratch{m_recv_scratch.data(), m_recv_scratch.size()};
            span<ReceivedDatagram> output{m_received.data(), m_received.size()};
            const std::size_t count = m_platform->receive(scratch, m_recv_slot_size, output, ec);
            if (count > 0) {
                co_return Result<span<const ReceivedDatagram>>{Error{},
                                                               span<const ReceivedDatagram>{m_received.data(), count}};
            }
            if (ec && ec != udp_would_block_error()) {
                co_return Result<span<const ReceivedDatagram>>{ec, span<const ReceivedDatagram>{}};
            }
        }
    }

    // As above, with the readability wait interruptible by `token`.
    capy::task<Result<span<const ReceivedDatagram>>> receive(std::stop_token token) {
        if (token.stop_requested()) {
            co_return Result<span<const ReceivedDatagram>>{make_error_code(std::errc::operation_canceled),
                                                           span<const ReceivedDatagram>{}};
        }
        co_return co_await capy::run(token)(receive());
    }

  private:
    capy::task<Result<std::size_t>> send_impl(span<const UdpDatagram> items) {
        for (;;) {
            auto [ec, sent] = try_send(items);
            if (!ec) {
                co_return Result<std::size_t>{Error{}, sent};
            }
            if (sent > 0) {
                co_return Result<std::size_t>{Error{}, sent};
            }
            if (ec != udp_would_block_error()) {
                co_return Result<std::size_t>{ec, 0};
            }
            auto [wait_ec] = co_await m_socket.wait(corosio::wait_type::write);
            if (wait_ec) {
                co_return Result<std::size_t>{wait_ec, 0};
            }
        }
    }

    // Fallback for a platform/socket without segmentation: send each
    // segment_size chunk as an independent datagram. Returns the number of
    // complete logical items sent; if at least one completed, a later failure
    // is left for the next call so callers can consume the prefix.
    Result<std::size_t> try_send_split(span<const UdpDatagram> items, std::size_t limit) noexcept {
        std::size_t completed = 0;
        for (; completed < limit; ++completed) {
            const UdpDatagram &item = items[completed];
            if (item.destination == nullptr) {
                return completed > 0 ? Result<std::size_t>{Error{}, completed}
                                     : Result<std::size_t>{make_error_code(std::errc::invalid_argument), 0};
            }
            if (item.segment_size == 0 || item.segment_size >= item.data.size()) {
                Error ec;
                const std::size_t sent = m_platform->send(span<const UdpDatagram>{&item, 1}, ec);
                if (sent == 1) {
                    continue;
                }
                if (!ec) {
                    ec = udp_would_block_error();
                }
                return completed > 0 ? Result<std::size_t>{Error{}, completed} : Result<std::size_t>{ec, 0};
            }
            std::size_t offset = 0;
            Error failure{};
            bool complete = true;
            while (offset < item.data.size()) {
                const std::size_t len = std::min<std::size_t>(item.segment_size, item.data.size() - offset);
                UdpDatagram part{};
                part.destination = item.destination;
                part.data = item.data.subspan(offset, len);
                part.segment_size = 0;
                Error ec;
                const std::size_t sent = m_platform->send(span<const UdpDatagram>{&part, 1}, ec);
                if (sent == 1) {
                    offset += len;
                    continue;
                }
                failure = ec ? ec : udp_would_block_error();
                complete = false;
                break;
            }
            if (!complete) {
                return completed > 0 ? Result<std::size_t>{Error{}, completed} : Result<std::size_t>{failure, 0};
            }
        }
        return Result<std::size_t>{Error{}, completed};
    }

    corosio::udp_socket m_socket;
    std::optional<quic::detail::UdpPlatform> m_platform;
    UdpCapabilities m_caps;
    std::size_t m_recv_slot_size{0};
    std::vector<std::uint8_t> m_recv_scratch;
    std::vector<ReceivedDatagram> m_received;
};

} // namespace simple_http

#endif // POSIX

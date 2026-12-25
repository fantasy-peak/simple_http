#pragma once

// Generic POSIX UDP backend: one datagram per sendmsg/recvmsg call, no
// segmentation offload. Used on BSD/macOS and as a fallback test target on
// Linux.

#include "simple_http/core/async_types.h"
#include "simple_http/quic/detail/udp_types.h"

#include <boost/corosio/udp_socket.hpp>

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <system_error>
#include <vector>

#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/uio.h>

namespace simple_http::quic::detail {

class UdpPlatform {
  public:
    UdpPlatform(corosio::udp_socket &socket, const QuicUdpOptions &options) : m_fd(socket.native_handle()) {
        m_caps.max_send_batch = 1;
        m_caps.max_receive_batch = 1;
        m_caps.max_gso_segments = 1;
        m_caps.max_gro_segments = 1;
        (void)options;
    }

    [[nodiscard]] UdpCapabilities capabilities() const noexcept { return m_caps; }

    std::size_t send(std::span<const UdpDatagram> items, Error &ec) noexcept {
        ec.clear();
        if (items.empty()) {
            return 0;
        }
        const UdpDatagram &item = items.front();
        if (item.destination == nullptr) {
            ec = make_error_code(std::errc::invalid_argument);
            return 0;
        }
        const std::size_t segment_size =
            (item.segment_size != 0 && item.segment_size < item.data.size()) ? item.segment_size : item.data.size();
        if (segment_size == 0) {
            // A zero-length UDP datagram is still a datagram; sendmsg with an
            // empty iovec is valid, so handle it through the same loop.
            return send_range(item, 0, 0, ec) ? 1 : 0;
        }
        for (std::size_t offset = 0; offset < item.data.size(); offset += segment_size) {
            const std::size_t len = std::min(segment_size, item.data.size() - offset);
            if (!send_range(item, offset, len, ec)) {
                return 0;
            }
        }
        return 1;
    }

    std::size_t receive(std::span<std::uint8_t> scratch, std::size_t slot_size, std::span<ReceivedDatagram> out,
                        Error &ec) noexcept {
        ec.clear();
        if (out.empty() || scratch.size() < slot_size) {
            return 0;
        }
        msghdr message{};
        iovec iov{scratch.data(), slot_size};
        out[0] = ReceivedDatagram{};
        message.msg_name = out[0].from.data();
        message.msg_namelen = static_cast<socklen_t>(out[0].from.capacity());
        message.msg_iov = &iov;
        message.msg_iovlen = 1;

        int flags = 0;
#if defined(MSG_DONTWAIT)
        flags |= MSG_DONTWAIT;
#endif
        ssize_t received = -1;
        for (;;) {
            received = ::recvmsg(m_fd, &message, flags);
            if (received >= 0 || errno != EINTR) {
                break;
            }
        }
        if (received < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                ec = udp_would_block_error();
            } else {
                ec = Error(errno, std::generic_category());
            }
            return 0;
        }
        out[0].from.resize(static_cast<std::size_t>(message.msg_namelen));
        const std::size_t len = std::min<std::size_t>(static_cast<std::size_t>(received), slot_size);
        out[0].data = span<const std::uint8_t>{scratch.data(), len};
        out[0].stride = len;
        return 1;
    }

    [[nodiscard]] bool should_disable_gso(const Error &) const noexcept { return false; }

    void disable_gso() noexcept {}

    static Error set_receive_buffer(corosio::udp_socket &socket, std::size_t bytes) noexcept {
        const int value =
            static_cast<int>(std::min<std::size_t>(bytes, static_cast<std::size_t>(std::numeric_limits<int>::max())));
        if (::setsockopt(socket.native_handle(), SOL_SOCKET, SO_RCVBUF, &value, sizeof value) != 0) {
            return Error(errno, std::generic_category());
        }
        return {};
    }

  private:
    bool send_range(const UdpDatagram &item, std::size_t offset, std::size_t len, Error &ec) noexcept {
        msghdr message{};
        iovec iov{const_cast<std::uint8_t *>(item.data.data() + offset), len};
        message.msg_name = const_cast<void *>(item.destination->data());
        message.msg_namelen = static_cast<socklen_t>(item.destination->size());
        message.msg_iov = &iov;
        message.msg_iovlen = 1;

        int flags = 0;
#if defined(MSG_DONTWAIT)
        flags |= MSG_DONTWAIT;
#endif
#if defined(MSG_NOSIGNAL)
        flags |= MSG_NOSIGNAL;
#endif
        for (;;) {
            const ssize_t sent = ::sendmsg(m_fd, &message, flags);
            if (sent >= 0) {
                return true;
            }
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                ec = udp_would_block_error();
            } else {
                ec = Error(errno, std::generic_category());
            }
            return false;
        }
    }

    int m_fd;
    UdpCapabilities m_caps;
};

} // namespace simple_http::quic::detail

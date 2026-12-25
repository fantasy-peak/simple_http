#pragma once

// Linux/Android UDP backend: batched sendmmsg/recvmmsg with optional UDP GSO
// and GRO. All OS-specific headers and syscalls for the QUIC data plane live
// here (and in udp_address.h); the rest of the transport is platform-neutral.

#if !defined(__linux__) && !defined(__ANDROID__)
#error "udp_linux.h is only for Linux/Android"
#endif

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

#include <linux/udp.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/utsname.h>

namespace simple_http::quic::detail {

namespace linux_udp {

inline constexpr std::size_t kMaxSendBatch = 32;
inline constexpr std::size_t kMaxReceiveBatch = 64;
inline constexpr std::size_t kMaxGsoSegments = 1 << 6; // UDP_MAX_SEGMENTS on Linux
inline constexpr std::size_t kMaxGroSegments = 64;     // UDP_GRO_CNT_MAX

#if defined(SOL_UDP)
inline constexpr int kUdpProtocolLevel = SOL_UDP;
#else
inline constexpr int kUdpProtocolLevel = IPPROTO_UDP;
#endif

struct alignas(cmsghdr) SendCmsg {
    std::byte storage[CMSG_SPACE(sizeof(std::uint16_t))]{};
};

// Large enough for UDP_GRO (and any small ancillary messages the kernel may
// attach), aligned for cmsghdr traversal.
struct alignas(cmsghdr) RecvCmsg {
    std::byte storage[128]{};
};

inline bool would_block_errno(int error) noexcept { return error == EAGAIN || error == EWOULDBLOCK; }

inline Error errno_error(int error) noexcept { return Error(error, std::generic_category()); }

inline bool kernel_supports_gso() noexcept {
#if defined(UDP_SEGMENT)
    static const bool supported = [] {
        utsname info{};
        if (::uname(&info) != 0) {
            return false;
        }
        const char *p = info.release;
        const auto read_number = [&p]() -> int {
            while (*p != '\0' && (*p < '0' || *p > '9')) {
                ++p;
            }
            if (*p == '\0') {
                return -1;
            }
            int value = 0;
            while (*p >= '0' && *p <= '9') {
                value = value * 10 + (*p - '0');
                ++p;
            }
            return value;
        };
        const int major = read_number();
        const int minor = read_number();
        return major > 4 || (major == 4 && minor >= 18);
    }();
    return supported;
#else
    return false;
#endif
}

inline std::size_t probe_gso_segments(int fd) noexcept {
#if defined(UDP_SEGMENT)
    if (!kernel_supports_gso()) {
        return 1;
    }
    int size = 1500;
    if (::setsockopt(fd, kUdpProtocolLevel, UDP_SEGMENT, &size, sizeof size) != 0) {
        return 1;
    }
    // Disable the socket-wide default again so GSO is enabled selectively via
    // the per-message UDP_SEGMENT control message.
    int zero = 0;
    (void)::setsockopt(fd, kUdpProtocolLevel, UDP_SEGMENT, &zero, sizeof zero);
    return kMaxGsoSegments;
#else
    (void)fd;
    return 1;
#endif
}

inline bool try_enable_gro(int fd) noexcept {
#if defined(UDP_GRO)
    int enabled = 1;
    return ::setsockopt(fd, kUdpProtocolLevel, UDP_GRO, &enabled, sizeof enabled) == 0;
#else
    (void)fd;
    return false;
#endif
}

} // namespace linux_udp

class UdpPlatform {
  public:
    UdpPlatform(corosio::udp_socket &socket, const QuicUdpOptions &options) : m_fd(socket.native_handle()) {
        m_caps.max_send_batch = linux_udp::kMaxSendBatch;
        m_caps.max_receive_batch = linux_udp::kMaxReceiveBatch;
        if (options.send_batch != 0) {
            m_caps.max_send_batch = std::clamp<std::size_t>(options.send_batch, 1, linux_udp::kMaxSendBatch);
        }
        if (options.receive_batch != 0) {
            m_caps.max_receive_batch = std::clamp<std::size_t>(options.receive_batch, 1, linux_udp::kMaxReceiveBatch);
        }
        m_caps.max_gso_segments = options.disable_gso ? 1 : linux_udp::probe_gso_segments(m_fd);
        if (options.enable_gro && linux_udp::try_enable_gro(m_fd)) {
            m_caps.max_gro_segments = linux_udp::kMaxGroSegments;
        }
        m_send_messages.reserve(m_caps.max_send_batch);
        m_send_iovecs.reserve(m_caps.max_send_batch);
        m_send_control.reserve(m_caps.max_send_batch);
        m_recv_messages.resize(m_caps.max_receive_batch);
        m_recv_iovecs.resize(m_caps.max_receive_batch);
        m_recv_control.resize(m_caps.max_receive_batch);
    }

    [[nodiscard]] UdpCapabilities capabilities() const noexcept { return m_caps; }

    // Non-blocking prefix send. Returns the number of logical items accepted;
    // on failure with nothing accepted sets `ec` (WouldBlock maps to
    // udp_would_block_error()).
    std::size_t send(std::span<const UdpDatagram> items, Error &ec) noexcept {
        ec.clear();
        const std::size_t count = std::min(items.size(), m_caps.max_send_batch);
        if (count == 0) {
            return 0;
        }
        for (std::size_t i = 0; i < count; ++i) {
            if (items[i].destination == nullptr) {
                ec = make_error_code(std::errc::invalid_argument);
                return 0;
            }
        }

        m_send_messages.resize(count);
        m_send_iovecs.resize(count);
        m_send_control.resize(count);
        for (std::size_t i = 0; i < count; ++i) {
            m_send_iovecs[i] = iovec{const_cast<std::uint8_t *>(items[i].data.data()), items[i].data.size()};
            std::memset(&m_send_messages[i], 0, sizeof(m_send_messages[i]));
            m_send_messages[i].msg_hdr.msg_name = const_cast<void *>(items[i].destination->data());
            m_send_messages[i].msg_hdr.msg_namelen = static_cast<socklen_t>(items[i].destination->size());
            m_send_messages[i].msg_hdr.msg_iov = &m_send_iovecs[i];
            m_send_messages[i].msg_hdr.msg_iovlen = 1;
            if (items[i].segment_size != 0 && m_caps.max_gso_segments > 1) {
                auto &buffer = m_send_control[i];
                std::memset(buffer.storage, 0, sizeof buffer.storage);
                m_send_messages[i].msg_hdr.msg_control = buffer.storage;
                m_send_messages[i].msg_hdr.msg_controllen = sizeof buffer.storage;
                cmsghdr *cmsg = CMSG_FIRSTHDR(&m_send_messages[i].msg_hdr);
                cmsg->cmsg_level = linux_udp::kUdpProtocolLevel;
                cmsg->cmsg_type = UDP_SEGMENT;
                cmsg->cmsg_len = CMSG_LEN(sizeof(std::uint16_t));
                std::memcpy(CMSG_DATA(cmsg), &items[i].segment_size, sizeof(std::uint16_t));
            }
        }

        for (;;) {
            const int sent = ::sendmmsg(m_fd, m_send_messages.data(), static_cast<unsigned int>(count), MSG_DONTWAIT);
            if (sent >= 0) {
                return static_cast<std::size_t>(sent);
            }
            if (errno == EINTR) {
                continue;
            }
            if (linux_udp::would_block_errno(errno)) {
                ec = udp_would_block_error();
                return 0;
            }
            ec = linux_udp::errno_error(errno);
            return 0;
        }
    }

    // Non-blocking batch receive. `out` is pre-sized to the socket's receive
    // batch; fills out[0..count) with views into `scratch`.
    std::size_t receive(std::span<std::uint8_t> scratch, std::size_t slot_size, std::span<ReceivedDatagram> out,
                        Error &ec) noexcept {
        ec.clear();
        const std::size_t count = std::min(out.size(), m_caps.max_receive_batch);
        if (count == 0) {
            return 0;
        }
        for (std::size_t i = 0; i < count; ++i) {
            auto &message = m_recv_messages[i];
            m_recv_iovecs[i] = iovec{scratch.data() + (i * slot_size), slot_size};
            message.msg_hdr.msg_name = out[i].from.data();
            message.msg_hdr.msg_namelen = static_cast<socklen_t>(out[i].from.capacity());
            message.msg_hdr.msg_iov = &m_recv_iovecs[i];
            message.msg_hdr.msg_iovlen = 1;
            message.msg_hdr.msg_control = m_recv_control[i].storage;
            message.msg_hdr.msg_controllen = sizeof m_recv_control[i].storage;
            message.msg_hdr.msg_flags = 0;
        }

        int received = -1;
        for (;;) {
            received =
                ::recvmmsg(m_fd, m_recv_messages.data(), static_cast<unsigned int>(count), MSG_DONTWAIT, nullptr);
            if (received >= 0 || errno != EINTR) {
                break;
            }
        }
        if (received < 0) {
            if (linux_udp::would_block_errno(errno)) {
                ec = udp_would_block_error();
            } else {
                ec = linux_udp::errno_error(errno);
            }
            return 0;
        }

        const std::size_t n = static_cast<std::size_t>(received);
        for (std::size_t i = 0; i < n; ++i) {
            auto &message = m_recv_messages[i];
            const std::size_t len = std::min<std::size_t>(static_cast<std::size_t>(message.msg_len), slot_size);
            out[i].from.resize(static_cast<std::size_t>(message.msg_hdr.msg_namelen));
            out[i].data = span<const std::uint8_t>{scratch.data() + (i * slot_size), len};
            out[i].stride = len;
#if defined(UDP_GRO)
            if (m_caps.max_gro_segments > 1) {
                for (cmsghdr *cmsg = CMSG_FIRSTHDR(&message.msg_hdr); cmsg != nullptr;
                     cmsg = CMSG_NXTHDR(&message.msg_hdr, cmsg)) {
                    if (cmsg->cmsg_level != linux_udp::kUdpProtocolLevel || cmsg->cmsg_type != UDP_GRO ||
                        cmsg->cmsg_len < CMSG_LEN(sizeof(int))) {
                        continue;
                    }
                    int stride = 0;
                    std::memcpy(&stride, CMSG_DATA(cmsg), sizeof stride);
                    if (stride > 0) {
                        out[i].stride = static_cast<std::size_t>(stride);
                    }
                }
            }
#endif
        }
        return n;
    }

    [[nodiscard]] bool should_disable_gso(const Error &ec) const noexcept {
        if (!m_caps.supports_segmentation()) {
            return false;
        }
        return ec.value() == EIO || ec.value() == EINVAL;
    }

    void disable_gso() noexcept { m_caps.max_gso_segments = 1; }

    static Error set_receive_buffer(corosio::udp_socket &socket, std::size_t bytes) noexcept {
        const int value =
            static_cast<int>(std::min<std::size_t>(bytes, static_cast<std::size_t>(std::numeric_limits<int>::max())));
        if (::setsockopt(socket.native_handle(), SOL_SOCKET, SO_RCVBUF, &value, sizeof value) != 0) {
            return linux_udp::errno_error(errno);
        }
        return {};
    }

  private:
    int m_fd;
    UdpCapabilities m_caps;
    std::vector<mmsghdr> m_send_messages;
    std::vector<iovec> m_send_iovecs;
    std::vector<linux_udp::SendCmsg> m_send_control;
    std::vector<mmsghdr> m_recv_messages;
    std::vector<iovec> m_recv_iovecs;
    std::vector<linux_udp::RecvCmsg> m_recv_control;
};

} // namespace simple_http::quic::detail

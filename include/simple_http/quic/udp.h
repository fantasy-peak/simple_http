#pragma once

#if defined(__linux__)

// QUIC UDP data plane on corosio: readiness from udp_socket::wait(), with raw
// batching and GSO (sendmmsg + UDP_SEGMENT, recvmmsg). POSIX only.

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <stop_token>
#include <system_error>
#include <vector>

#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/uio.h>

#if defined(__linux__)
#include <linux/udp.h>
#endif

#include "simple_http/core/async_types.h"
#include <boost/capy/ex/run.hpp>
#include <boost/corosio/endpoint.hpp>
#include <boost/corosio/family.hpp>
#include <boost/corosio/io_context.hpp>
#include <boost/corosio/socket_option.hpp>
#include <boost/corosio/udp_socket.hpp>
#include <boost/corosio/wait_type.hpp>

namespace simple_http {

struct UdpSendItem {
    sockaddr_storage address{};
    socklen_t address_length = 0;
    iovec iov{};
    std::uint16_t segment_size = 0; // 0 = no GSO
};

class QuicUdp {
  public:
    // Throws std::system_error on open/bind failure (startup-time error).
    QuicUdp(corosio::io_context &context, corosio::endpoint bind_address, bool reuse_port = true) : m_socket(context) {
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
    }

    QuicUdp(const QuicUdp &) = delete;
    QuicUdp &operator=(const QuicUdp &) = delete;
    QuicUdp(QuicUdp &&) = delete;
    QuicUdp &operator=(QuicUdp &&) = delete;

    ~QuicUdp() { m_socket.close(); }

    [[nodiscard]] int native_handle() const noexcept { return m_socket.native_handle(); }
    [[nodiscard]] corosio::endpoint local_endpoint() const noexcept { return m_socket.local_endpoint(); }

    // Waits for readability, then drains up to `count` datagrams.
    capy::task<Result<std::size_t>> receive(mmsghdr *messages, std::size_t count) {
        for (;;) {
            auto [wait_ec] = co_await m_socket.wait(corosio::wait_type::read);
            if (wait_ec) {
                co_return Result<std::size_t>{wait_ec, 0};
            }
            const int n =
                ::recvmmsg(native_handle(), messages, static_cast<unsigned int>(count), MSG_DONTWAIT, nullptr);
            if (n >= 0) {
                co_return Result<std::size_t>{Error{}, static_cast<std::size_t>(n)};
            }
            if (errno != EAGAIN && errno != EWOULDBLOCK) {
                co_return Result<std::size_t>{std::error_code(errno, std::generic_category()), 0};
            }
        }
    }

    // Sends up to `count` datagrams. On EAGAIN it waits for writability once and
    // retries the same batch; the caller keeps unsent items.
    capy::task<Result<std::size_t>> send(const UdpSendItem *items, std::size_t count) {
        co_return co_await send_impl(items, count);
    }

    // As above, but the writability wait is also cancelled by `token`. The
    // send loop uses this so shutdown() can wake it while the socket buffer is
    // full.
    capy::task<Result<std::size_t>> send(const UdpSendItem *items, std::size_t count, std::stop_token token) {
        if (token.stop_requested()) {
            co_return Result<std::size_t>{make_error_code(std::errc::operation_canceled), 0};
        }
        co_return co_await capy::run(token)(send_impl(items, count));
    }

  private:
    capy::task<Result<std::size_t>> send_impl(const UdpSendItem *items, std::size_t count) {
        m_send_messages.resize(count);
        m_send_iovecs.resize(count);
        auto &messages = m_send_messages;
        auto &iovecs = m_send_iovecs;
#if defined(__linux__)
        m_send_control.resize(count);
        auto &control = m_send_control;
#endif
        for (std::size_t i = 0; i < count; ++i) {
            iovecs[i] = items[i].iov;
            std::memset(&messages[i], 0, sizeof(messages[i]));
            messages[i].msg_hdr.msg_name =
                const_cast<sockaddr *>(reinterpret_cast<const sockaddr *>(&items[i].address));
            messages[i].msg_hdr.msg_namelen = items[i].address_length;
            messages[i].msg_hdr.msg_iov = &iovecs[i];
            messages[i].msg_hdr.msg_iovlen = 1;
#if defined(__linux__)
            if (items[i].segment_size != 0) {
                messages[i].msg_hdr.msg_control = control[i].data();
                messages[i].msg_hdr.msg_controllen = control[i].size();
                cmsghdr *cmsg = CMSG_FIRSTHDR(&messages[i].msg_hdr);
                cmsg->cmsg_level = IPPROTO_UDP;
                cmsg->cmsg_type = UDP_SEGMENT;
                cmsg->cmsg_len = CMSG_LEN(sizeof(std::uint16_t));
                std::memcpy(CMSG_DATA(cmsg), &items[i].segment_size, sizeof(std::uint16_t));
            }
#else
            (void)items[i].segment_size;
#endif
        }

        for (;;) {
            int n = 0;
#if defined(__linux__)
            n = ::sendmmsg(native_handle(), messages.data(), static_cast<unsigned int>(count), MSG_DONTWAIT);
#else
            for (std::size_t i = 0; i < count; ++i) {
                const int r = ::sendmsg(native_handle(), &messages[i].msg_hdr, MSG_DONTWAIT);
                if (r < 0) {
                    break;
                }
                ++n;
            }
#endif
            if (n >= 0) {
                co_return Result<std::size_t>{Error{}, static_cast<std::size_t>(n)};
            }
            if (errno != EAGAIN && errno != EWOULDBLOCK) {
                co_return Result<std::size_t>{std::error_code(errno, std::generic_category()), 0};
            }
            auto [wait_ec] = co_await m_socket.wait(corosio::wait_type::write);
            if (wait_ec) {
                co_return Result<std::size_t>{wait_ec, 0};
            }
        }
    }

    corosio::udp_socket m_socket;
    // Reused across batches; send_loop is the only sender on one QuicUdp.
    std::vector<mmsghdr> m_send_messages;
    std::vector<iovec> m_send_iovecs;
#if defined(__linux__)
    std::vector<std::array<char, CMSG_SPACE(sizeof(std::uint16_t))>> m_send_control;
#endif
};

} // namespace simple_http

#endif // __linux__

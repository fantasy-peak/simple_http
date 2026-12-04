#pragma once

// The address value the corosio QUIC transport hands to ngtcp2 and the kernel.
//
// ngtcp2 and ngtcp2_crypto speak raw `sockaddr`, and the batched send/receive
// paths (sendmmsg/recvmmsg) exchange `sockaddr_storage` with the kernel.
// corosio::endpoint is the opposite shape: a family-tagged address plus a
// host-order port with no native storage. This wrapper keeps one
// zero-initialised sockaddr_storage and exposes the few operations the endpoint
// and connection need, with lossless conversion in both directions.
//
// It replaces asio::ip::udp::endpoint one-for-one. The old connection also used
// asio::ip::tcp::endpoint for `peer()` (the rest of the library models a peer
// as a TCP endpoint); QUIC has no port of its own to report, so the same type
// carries the UDP address there too.

#include <boost/corosio/endpoint.hpp>
#include <boost/corosio/ip_address.hpp>
#include <boost/corosio/ipv4_address.hpp>
#include <boost/corosio/ipv6_address.hpp>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace simple_http::quic {

class Endpoint {
  public:
    Endpoint() noexcept = default;

    // The native address storage, laid out exactly as `sockaddr_storage`.
    // recvmmsg writes into it; ngtcp2_path_storage_init reads from it.
    [[nodiscard]] void *data() noexcept { return &m_storage; }
    [[nodiscard]] const void *data() const noexcept { return &m_storage; }

    // How many bytes data() can hold. Matches the old asio endpoint's
    // capacity(), which the receive setup used to bound msg_namelen.
    [[nodiscard]] std::size_t capacity() const noexcept { return sizeof(m_storage); }

    // Set the length of the address actually stored in data(). Values past
    // capacity() are clamped rather than corrupting the storage.
    void resize(std::size_t length) noexcept {
        m_length = static_cast<socklen_t>(std::min<std::size_t>(length, capacity()));
    }

    // The native length of the stored address, as `socklen_t`.
    [[nodiscard]] std::size_t size() const noexcept { return m_length; }
    [[nodiscard]] bool empty() const noexcept { return m_length == 0; }

    [[nodiscard]] int family() const noexcept { return m_storage.ss_family; }

    [[nodiscard]] std::uint16_t port() const noexcept {
        if (m_storage.ss_family == AF_INET) {
            return ntohs(reinterpret_cast<const sockaddr_in *>(&m_storage)->sin_port);
        }
        if (m_storage.ss_family == AF_INET6) {
            return ntohs(reinterpret_cast<const sockaddr_in6 *>(&m_storage)->sin6_port);
        }
        return 0;
    }

    friend bool operator==(const Endpoint &lhs, const Endpoint &rhs) noexcept { return equal(lhs, rhs); }
    friend bool operator!=(const Endpoint &lhs, const Endpoint &rhs) noexcept { return !equal(lhs, rhs); }

    // Build from corosio's portable endpoint. Never throws: the family is
    // taken from the endpoint itself, and only the IPv6 accessor can throw
    // when called on IPv4 — which this branches around.
    [[nodiscard]] static Endpoint from(corosio::endpoint endpoint) noexcept {
        Endpoint out;
        if (endpoint.is_v4()) {
            sockaddr_in address{};
            address.sin_family = AF_INET;
            address.sin_port = htons(endpoint.port());
            const auto bytes = endpoint.address().to_v4().to_bytes();
            std::memcpy(&address.sin_addr, bytes.data(), bytes.size());
            std::memcpy(&out.m_storage, &address, sizeof address);
            out.m_length = sizeof address;
        } else {
            sockaddr_in6 address{};
            address.sin6_family = AF_INET6;
            address.sin6_port = htons(endpoint.port());
            const auto v6 = endpoint.address().to_v6();
            const auto bytes = v6.to_bytes();
            std::memcpy(&address.sin6_addr, bytes.data(), bytes.size());
            address.sin6_scope_id = v6.scope_id();
            std::memcpy(&out.m_storage, &address, sizeof address);
            out.m_length = sizeof address;
        }
        return out;
    }

    // Convert back to corosio's endpoint. An empty or unsupported address
    // yields a default-constructed endpoint.
    [[nodiscard]] corosio::endpoint to_corosio() const noexcept {
        if (m_storage.ss_family == AF_INET) {
            const auto *address = reinterpret_cast<const sockaddr_in *>(&m_storage);
            corosio::ipv4_address::bytes_type bytes{};
            std::memcpy(bytes.data(), &address->sin_addr, bytes.size());
            return corosio::endpoint(corosio::ip_address(corosio::ipv4_address(bytes)), ntohs(address->sin_port));
        }
        if (m_storage.ss_family == AF_INET6) {
            const auto *address = reinterpret_cast<const sockaddr_in6 *>(&m_storage);
            corosio::ipv6_address::bytes_type bytes{};
            std::memcpy(bytes.data(), &address->sin6_addr, bytes.size());
            return corosio::endpoint(corosio::ip_address(corosio::ipv6_address(bytes, address->sin6_scope_id)),
                                     ntohs(address->sin6_port));
        }
        return corosio::endpoint{};
    }

  private:
    // Compare by family and the meaningful fields rather than by memcmp:
    // sockaddr_in carries sin_zero padding that is not part of the address.
    [[nodiscard]] static bool equal(const Endpoint &lhs, const Endpoint &rhs) noexcept {
        if (lhs.m_storage.ss_family != rhs.m_storage.ss_family) {
            return false;
        }
        if (lhs.m_storage.ss_family == AF_INET) {
            const auto *a = reinterpret_cast<const sockaddr_in *>(&lhs.m_storage);
            const auto *b = reinterpret_cast<const sockaddr_in *>(&rhs.m_storage);
            return a->sin_port == b->sin_port && a->sin_addr.s_addr == b->sin_addr.s_addr;
        }
        if (lhs.m_storage.ss_family == AF_INET6) {
            const auto *a = reinterpret_cast<const sockaddr_in6 *>(&lhs.m_storage);
            const auto *b = reinterpret_cast<const sockaddr_in6 *>(&rhs.m_storage);
            return a->sin6_port == b->sin6_port && a->sin6_scope_id == b->sin6_scope_id &&
                   std::memcmp(&a->sin6_addr, &b->sin6_addr, sizeof a->sin6_addr) == 0;
        }
        const std::size_t common = std::min<std::size_t>(lhs.m_length, sizeof(sockaddr_storage));
        return lhs.m_length == rhs.m_length && std::memcmp(&lhs.m_storage, &rhs.m_storage, common) == 0;
    }

    sockaddr_storage m_storage{};
    socklen_t m_length{0};
};

} // namespace simple_http::quic

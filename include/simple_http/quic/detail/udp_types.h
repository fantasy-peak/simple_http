#pragma once

// Platform-independent UDP data types shared by the protocol layer and the
// per-OS UDP backends.

#include "simple_http/core/async_types.h"
#include "simple_http/core/span.h"
#include "simple_http/quic/endpoint_type.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <system_error>

namespace simple_http {

// What the active platform backend can do for one UDP socket.
//
// The protocol layer uses these to size batches and decide whether one
// logical send item may contain multiple QUIC packets (`segment_size`).
struct UdpCapabilities {
    std::size_t max_send_batch{1};    // logical items accepted by one send attempt
    std::size_t max_receive_batch{1}; // slots returned by one receive attempt
    std::size_t max_gso_segments{1};  // segments per item; 1 means no segmentation
    std::size_t max_gro_segments{1};  // datagrams coalesced per receive slot; 1 means none
    bool supports_ecn{false};
    bool supports_pktinfo{false};
    bool supports_transport_errors{false};
    bool may_fragment{true};

    [[nodiscard]] constexpr bool supports_segmentation() const noexcept { return max_gso_segments > 1; }
};

// A borrowed view handed to the platform backend. The referenced address and
// bytes must stay alive until the send operation completes.
struct UdpDatagram {
    const quic::Endpoint *destination{nullptr};
    span<const std::uint8_t> data{};
    std::uint16_t segment_size{0}; // 0 = one datagram; otherwise the segment size
};

// One received slot. `data` points into QuicUdp's internal receive scratch and
// is valid only until the next receive() call.
struct ReceivedDatagram {
    quic::Endpoint from{};
    span<const std::uint8_t> data{};
    // 0 or >= data.size(): one datagram. Smaller: a GRO/URO-coalesced buffer
    // containing datagrams of this stride (the last one may be shorter).
    std::size_t stride{0};
};

// Visit each logical datagram in a received slot.
template <class Fn> void for_each_datagram(const ReceivedDatagram &received, Fn &&fn) {
    if (received.stride == 0 || received.stride >= received.data.size()) {
        fn(received.data);
        return;
    }
    for (std::size_t offset = 0; offset < received.data.size(); offset += received.stride) {
        fn(received.data.subspan(offset, std::min(received.stride, received.data.size() - offset)));
    }
}

struct QuicUdpOptions {
    std::size_t max_datagram_size{1500}; // largest datagram this socket must receive
    bool enable_gro{false};
    bool disable_gso{false};   // testing/compatibility: force max_gso_segments = 1
    std::size_t send_batch{0}; // 0 = backend default; tests may force 1
    std::size_t receive_batch{0};
};

// Portable WouldBlock sentinel used between the facade and platform backends.
[[nodiscard]] inline Error udp_would_block_error() noexcept {
    return std::make_error_code(std::errc::resource_unavailable_try_again);
}

} // namespace simple_http

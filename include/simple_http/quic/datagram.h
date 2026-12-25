#pragma once

// Protocol output of the QUIC transport: an owned datagram or GSO segment
// waiting for the UDP socket. Kept separate from the socket implementation so
// connection code does not depend on any OS-specific Udp layer.

#include "simple_http/quic/endpoint_type.h"

#include <cstdint>
#include <functional>
#include <vector>

namespace simple_http::quic {

// One datagram in flight, and where it goes.
//
// When `segment_size` is nonzero, `data` is a GSO segment: several QUIC packets
// written back to back, which the platform splits into separate datagrams on
// the wire. The connection allocates the buffer; from here on the endpoint or
// client owns it, and it is *moved* into the send queue, never copied.
struct SendItem {
    std::vector<std::uint8_t> data;
    Endpoint to;
    std::uint16_t segment_size{0};
};

// The connection hands finished datagrams to its owner (server endpoint or
// client exchange), which owns the socket.
using DatagramSink = std::function<void(SendItem &&)>;

} // namespace simple_http::quic

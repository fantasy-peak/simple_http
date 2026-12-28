#pragma once

// One HTTP/3 request stream's application-side state. nghttp3 owns the
// protocol state machine (field sections, QPACK, writability); what lives here
// is the two queues this layer is uniquely responsible for:
//
//   * `body` — a bounded ByteQueue of request DATA the handler has not read.
//     Credit is returned to the peer only as the handler consumes, so an
//     un-reading handler throttles the sender.
//
//   * `out_q` — response body bytes the handler produced but QUIC has not
//     acknowledged. nghttp3 hands slices out of this queue and a slice must stay
//     put until acknowledged, because QUIC retransmits from the same memory.
//     `out_bytes` (enqueued but unacknowledged) is the backpressure watermark;
//     `out_write - out_ack` would miss the bytes nghttp3 has not pulled yet.

#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <string>

#include <boost/capy/ex/async_event.hpp>

#include "simple_http/core/cancel.h"
#include "simple_http/core/http_method.h"
#include "simple_http/detail/async_queue.h"
#include "simple_http/detail/deadline.h"
#include "simple_http/proto/headers.h"

namespace simple_http {
class Request;
} // namespace simple_http

namespace simple_http::h3 {

using simple_http::detail::Deadline;

// The largest slice of a response body handed to nghttp3 in one go. nghttp3
// puts whatever it is given into a DATA frame, so this caps frame size and
// bounds how much of the queue one write pass visits.
inline constexpr std::size_t kMaxBodyPerRead = 32 * 1024;

// Outbound backpressure watermarks, matching the h2 engine's.
inline constexpr std::uint64_t kOutHighWatermark = 1u << 20;  // 1 MiB: park the producer
inline constexpr std::uint64_t kOutLowWatermark = 256u << 10; // 256 KiB: wake it again

// Bounded request-body queue depth, in frames.
inline constexpr std::size_t kBodyQueueFrames = 16;
// Bound frames paused behind the ByteQueue so tiny DATA frames cannot amplify
// the byte-oriented flow-control window into unbounded queue overhead.
inline constexpr std::size_t kMaxPausedBodyFrames = 1024;

struct H3Stream {
    // --- request lifecycle --------------------------------------------------
    // Non-null only while the handler coroutine is executing; the engine uses
    // it to cancel the handler's Request stop token on peer reset / connection
    // close, matching the h2 session.
    Request *active_request = nullptr;
    CancelReason cancel_reason = CancelReason::PeerReset;

    // --- request head -------------------------------------------------------
    Method method{Method::Unknown};
    std::string method_token;
    std::string target;
    Headers headers;
    std::string authority;
    std::string scheme;
    bool is_head{false};
    bool seen_authority{false};
    // Sum of decoded name+value+32 over the current header section.
    std::size_t decoded_field_bytes{0};
    bool headers_rejected{false};
    std::uint64_t reject_code{0};
    bool headers_done{false};
    bool dispatched{false};
    bool handler_done{false};
    bool queued{false};
    bool request_complete{false};
    // The request's header section (or body) arrived in QUIC 0-RTT data.
    bool used_zero_rtt{false};
    bool reset{false};
    bool read_stopped{false};

    // --- inbound body -------------------------------------------------------
    std::shared_ptr<ByteQueue> body;
    std::uint64_t body_received{0};
    std::uint64_t body_consumed{0};
    bool body_credit_closed{false};
    // DATA frames that arrived while the ByteQueue was full. Moved in as the
    // handler reads; END_STREAM is deferred until they drain.
    std::deque<std::string> paused_frames;
    bool finish_pending{false};

    // --- outbound body ------------------------------------------------------
    std::deque<std::string> out_q;
    // The stream offset of `out_q.front()`'s first byte.
    std::uint64_t out_base{0};
    // Sum of the sizes still in `out_q`.
    std::uint64_t out_bytes{0};
    // Bytes handed to nghttp3 (advanced in read_response_data) and acknowledged
    // by the peer (advanced in on_acked).
    std::uint64_t out_write{0};
    std::uint64_t out_ack{0};
    // All bytes handed to QUIC on this stream (HEADERS + DATA + trailers) and
    // acknowledged by ngtcp2, used for the post-END_STREAM ACK progress bound.
    std::uint64_t wire_written{0};
    std::uint64_t wire_acked{0};
    bool out_eof{false};
    // A trailer section was submitted: the body's EOF must not carry
    // END_STREAM, and nghttp3 emits the trailers after the last DATA.
    bool trailers_pending{false};
    bool out_aborted{false};
    // The response's HEADERS carried END_STREAM (bodyless or HEAD).
    bool end_stream_sent{false};
    // Body writes park here while out_bytes is above the high mark; the ack
    // callback sets it once the queue drains below the low mark.
    capy::async_event out_space;

    // net/http per-stream deadlines mapped onto a QUIC stream. The read
    // deadline closes the body; the write deadline resets only this stream.
    Deadline read_deadline;
    Deadline write_deadline;
    bool write_timed_out{false};
    std::uint64_t write_timer{0};
    // Post-EOF no-ACK-progress timer (H3Limits::write_byte_timeout).
    std::uint64_t ack_timer{0};

    [[nodiscard]] std::uint64_t out_end() const noexcept { return out_base + out_bytes; }
};

} // namespace simple_http::h3

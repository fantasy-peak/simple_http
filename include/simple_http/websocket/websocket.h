#pragma once

// Coroutine-native WebSocket over a byte stream. Reuses the strict frame
// parser/encoder from proto/websocket_frame.h; transport is type-erased so the same
// class serves plaintext and TLS upgrades.

#include <boost/capy/buffers.hpp>
#include <boost/capy/cond.hpp>
#include <boost/capy/ex/async_mutex.hpp>
#include <boost/capy/io/any_stream.hpp>
#include <boost/corosio/timeout.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>

#include "simple_http/core/async_types.h"
#include "simple_http/core/cancel_token.h"
#include "simple_http/core/deadline.h"
#include "simple_http/detail/deadline.h"
#include "simple_http/detail/stream_cancel.h"
#include "simple_http/websocket/deflate.h"
#include "simple_http/websocket/frame.h"

namespace simple_http {

namespace websocket_close {
inline constexpr std::uint16_t normal = 1000;
inline constexpr std::uint16_t protocol_error = 1002;
inline constexpr std::uint16_t invalid_payload = 1007;
inline constexpr std::uint16_t message_too_big = 1009;
inline constexpr std::uint16_t internal_error = 1011;
} // namespace websocket_close

inline constexpr std::size_t websocket_read_buffer_size = 8192;
inline constexpr std::size_t websocket_default_max_message_bytes = 16 * 1024 * 1024;

struct WebSocketOptions {
    std::size_t max_message_bytes = 16 * 1024 * 1024;
    // Server semantics by default: client frames are masked, server frames are
    // not. The HTTP/1.1 client flips both.
    bool expect_masked = true;
    bool mask_frames = false;
    // permessage-deflate. Disabled unless a handshake negotiated it.
    WebSocketDeflateConfig deflate{};
    // Compress outbound non-empty messages once deflate is negotiated.
    bool write_compression = true;
    // Read timeout for the next frame; 0 disables. Independent of
    // write_timeout. Servers inherit H1Limits/H2Limits::websocket_read_timeout.
    std::chrono::milliseconds read_timeout{30000};
    // Per-write timeout for outbound frames; 0 disables. Independent of
    // read_timeout: a slow reader must not be able to park a write for the
    // whole read period. Servers inherit
    // H1Limits/H2Limits::websocket_write_timeout.
    std::chrono::milliseconds write_timeout{30000};
    // Client only: budget for writing the upgrade request and reading the 101
    // response, measured after dial/TLS. 45s matches gorilla's
    // DefaultDialer.HandshakeTimeout; 0 disables. The server side uses
    // H1Limits/H2Limits::websocket_handshake_timeout instead.
    std::chrono::milliseconds handshake_timeout{45000};
    // Explicit request-scoped context for observers.
    std::shared_ptr<void> user_context;
    // Explicit cancellation token bound to the handshake and the returned
    // WebSocket; absolute deadline caps reads/writes on the returned WebSocket.
    CancelToken cancel_token;
    Deadline deadline;
};

struct WebSocketMessage {
    std::string data;
    bool text = true;
};

class WebSocket {
  public:
    // `stream` must outlive this object (any_stream is a non-owning wrapper).
    explicit WebSocket(capy::any_stream stream, WebSocketOptions options = {}, std::string initial = {},
                       std::string subprotocol = {}, std::function<void()> cancel_transport = {})
        : m_stream(std::move(stream)),
          m_parser(options.max_message_bytes != 0 ? options.max_message_bytes : websocket_default_max_message_bytes,
                   options.expect_masked, options.deflate.enabled),
          m_options(std::move(options)), m_subprotocol(std::move(subprotocol)),
          m_cancel_transport(std::move(cancel_transport)) {
        if (m_options.max_message_bytes == 0) {
            m_options.max_message_bytes = websocket_default_max_message_bytes;
        }
        if (m_options.deflate.enabled) {
            m_deflater = std::make_unique<WebSocketDeflater>(m_options.deflate.server_window_bits);
            m_inflater = std::make_unique<WebSocketInflater>(m_options.deflate.client_window_bits);
            m_compress_active = m_deflater->ok() && m_inflater->ok();
            if (!m_compress_active) {
                m_deflater.reset();
                m_inflater.reset();
                m_options.deflate.enabled = false;
            }
        }
        if (!initial.empty()) {
            m_parser.append(initial);
        }
    }

    ~WebSocket() { m_cancel_binding.clear(); }

    // Keeps a shared lifetime guard (e.g. connection-budget permit) until
    // after the WebSocket transport is destroyed.
    void hold_resource(std::shared_ptr<void> resource) noexcept { m_resource_guard = std::move(resource); }

    WebSocket(const WebSocket &) = delete;
    WebSocket &operator=(const WebSocket &) = delete;
    WebSocket(WebSocket &&) = delete;
    WebSocket &operator=(WebSocket &&) = delete;

    [[nodiscard]] bool is_open() const noexcept { return !m_closed; }
    [[nodiscard]] std::string_view subprotocol() const noexcept { return m_subprotocol; }

    // nullopt means the peer closed the connection. The overload's `timeout`
    // overrides WebSocketOptions::read_timeout for this call (per underlying
    // read); <= 0 disables it for this call.
    capy::task<Result<std::optional<WebSocketMessage>>> read() { co_return co_await read_impl(m_options.read_timeout); }
    capy::task<Result<std::optional<WebSocketMessage>>> read(std::chrono::milliseconds timeout) {
        co_return co_await read_impl(timeout);
    }

  private:
    capy::task<Result<std::optional<WebSocketMessage>>> read_impl(std::chrono::milliseconds timeout) {
        if (m_closed) {
            co_return Result<std::optional<WebSocketMessage>>{m_pending_error.value_or(Error{}), std::nullopt};
        }
        for (;;) {
            if (m_closed) {
                co_return Result<std::optional<WebSocketMessage>>{m_pending_error.value_or(Error{}), std::nullopt};
            }
            WebSocketFrame frame;
            const auto status = m_parser.next(frame);
            if (status == WebSocketFrameParser::Status::TooLarge) {
                co_await fail(websocket_close::message_too_big, make_error_code(std::errc::message_size));
                continue;
            }
            if (status == WebSocketFrameParser::Status::Error) {
                co_await fail(websocket_close::protocol_error, make_error_code(std::errc::protocol_error));
                continue;
            }
            if (status == WebSocketFrameParser::Status::NeedMore) {
                // RFC 6455 §8.1: fail as soon as an invalid octet arrives, not
                // after the whole frame. The parser hands out the payload of
                // the in-flight frame; validate text incrementally. Compressed
                // payloads (RSV1, or a continuation of one) stay deflated, so
                // their octets are not UTF-8 and must not be inspected here.
                {
                    const auto opcode = m_parser.pending_opcode();
                    if (opcode.has_value()) {
                        // RFC 6455 §5.4: a new data frame while a fragmented
                        // message is active, or a continuation without one, is
                        // an opcode-sequence protocol error -- report 1002
                        // before inspecting any payload bytes as UTF-8.
                        const bool new_data_during_fragment =
                            (*opcode == WebSocketOpcode::Text || *opcode == WebSocketOpcode::Binary) &&
                            m_fragment_active;
                        const bool stray_continuation = *opcode == WebSocketOpcode::Continuation && !m_fragment_active;
                        if (new_data_during_fragment || stray_continuation) {
                            co_await fail(websocket_close::protocol_error, make_error_code(std::errc::protocol_error));
                            continue;
                        }
                    }
                }
                if (!m_parser.pending_rsv1() && !m_fragment_compressed) {
                    const auto opcode = m_parser.pending_opcode();
                    if (opcode.has_value() &&
                        (*opcode == WebSocketOpcode::Text ||
                         (*opcode == WebSocketOpcode::Continuation && m_fragment_active && m_fragment_text))) {
                        auto partial = m_parser.take_partial_payload();
                        if (!partial.bytes.empty()) {
                            if (*opcode == WebSocketOpcode::Text && partial.first) {
                                m_utf8 = Utf8Validator{};
                            }
                            if (!m_utf8.feed(partial.bytes)) {
                                co_await fail(websocket_close::invalid_payload,
                                              make_error_code(std::errc::invalid_argument));
                                continue;
                            }
                        }
                    }
                }
                std::array<char, websocket_read_buffer_size> buffer{};
                auto [ec, n] =
                    co_await read_some(capy::mutable_buffer(buffer.data(), buffer.size()), effective_deadline(timeout));
                if (ec) {
                    if (m_closed && m_pending_error.has_value()) {
                        // cancel()/fail() already recorded the public error
                        // and canceled the transport. Do not replace it with
                        // the transport-level capy::cond::canceled.
                        co_return Result<std::optional<WebSocketMessage>>{*m_pending_error, std::nullopt};
                    }
                    if (ec != make_error_code(std::errc::timed_out)) {
                        m_pending_error = ec;
                        m_closed = true;
                    }
                    co_return Result<std::optional<WebSocketMessage>>{ec, std::nullopt};
                }
                if (n == 0) {
                    const Error reset = make_error_code(std::errc::connection_reset);
                    m_pending_error = reset;
                    m_closed = true;
                    co_return Result<std::optional<WebSocketMessage>>{reset, std::nullopt};
                }
                m_parser.append(buffer.data(), n);
                continue;
            }

            switch (frame.opcode) {
            case WebSocketOpcode::Ping:
                if (auto ec =
                        co_await write_frame(WebSocketOpcode::Pong, frame.payload, false, m_options.write_timeout)) {
                    co_return Result<std::optional<WebSocketMessage>>{ec, std::nullopt};
                }
                continue;
            case WebSocketOpcode::Pong:
                continue;
            case WebSocketOpcode::Close: {
                co_await acknowledge_close(frame.payload);
                co_return Result<std::optional<WebSocketMessage>>{m_pending_error.value_or(Error{}), std::nullopt};
            }
            case WebSocketOpcode::Text:
            case WebSocketOpcode::Binary: {
                if (m_fragment_active) {
                    co_await fail(websocket_close::protocol_error, make_error_code(std::errc::protocol_error));
                    continue;
                }
                const bool text = frame.opcode == WebSocketOpcode::Text;
                if (frame.rsv1 && !m_compress_active) { // no compression negotiated
                    co_await fail(websocket_close::protocol_error, make_error_code(std::errc::protocol_error));
                    continue;
                }
                const bool compressed = m_compress_active && frame.rsv1;
                if (frame.fin) {
                    if (compressed) {
                        std::string message;
                        const WebSocketInflateStatus inflate_status =
                            inflate_message(frame.payload, message, /*finalize=*/true);
                        if (inflate_status != WebSocketInflateStatus::Ok) {
                            co_await fail(inflate_close_code(inflate_status), inflate_error(inflate_status));
                            continue;
                        }
                        if (text && !valid_utf8(message)) {
                            co_await fail(websocket_close::invalid_payload,
                                          make_error_code(std::errc::invalid_argument));
                            continue;
                        }
                        co_return Result<std::optional<WebSocketMessage>>{Error{},
                                                                          WebSocketMessage{std::move(message), text}};
                    }
                    if (text && !valid_utf8(frame.payload)) {
                        co_await fail(websocket_close::invalid_payload, make_error_code(std::errc::invalid_argument));
                        continue;
                    }
                    co_return Result<std::optional<WebSocketMessage>>{Error{},
                                                                      WebSocketMessage{std::move(frame.payload), text}};
                }
                m_fragment_text = text;
                m_fragment_active = true;
                m_fragment_compressed = compressed;
                if (compressed) {
                    m_fragment.clear();
                    const WebSocketInflateStatus inflate_status =
                        m_inflater->feed(frame.payload, m_fragment, m_options.max_message_bytes);
                    if (inflate_status != WebSocketInflateStatus::Ok) {
                        co_await fail(inflate_close_code(inflate_status), inflate_error(inflate_status));
                        continue;
                    }
                } else {
                    m_fragment = std::move(frame.payload);
                    m_utf8 = Utf8Validator{};
                    if (text && !m_utf8.feed(m_fragment)) {
                        co_await fail(websocket_close::invalid_payload, make_error_code(std::errc::invalid_argument));
                        continue;
                    }
                }
                continue;
            }
            case WebSocketOpcode::Continuation: {
                if (!m_fragment_active) {
                    co_await fail(websocket_close::protocol_error, make_error_code(std::errc::protocol_error));
                    continue;
                }
                if (frame.rsv1) { // RSV1 belongs to the first frame only
                    co_await fail(websocket_close::protocol_error, make_error_code(std::errc::protocol_error));
                    continue;
                }
                if (m_fragment_compressed) {
                    const WebSocketInflateStatus inflate_status =
                        m_inflater->feed(frame.payload, m_fragment, m_options.max_message_bytes);
                    if (inflate_status != WebSocketInflateStatus::Ok) {
                        co_await fail(inflate_close_code(inflate_status), inflate_error(inflate_status));
                        continue;
                    }
                } else {
                    if (m_fragment.size() + frame.payload.size() > m_options.max_message_bytes) {
                        co_await fail(websocket_close::message_too_big, make_error_code(std::errc::message_size));
                        continue;
                    }
                    m_fragment.append(frame.payload);
                    if (m_fragment_text) {
                        const std::size_t skip = std::min(frame.already_delivered, frame.payload.size());
                        if (!m_utf8.feed(std::string_view{frame.payload}.substr(skip))) {
                            co_await fail(websocket_close::invalid_payload,
                                          make_error_code(std::errc::invalid_argument));
                            continue;
                        }
                    }
                }
                if (!frame.fin) {
                    continue;
                }
                if (m_fragment_compressed) {
                    const WebSocketInflateStatus inflate_status = m_inflater->finish(
                        m_fragment, m_options.max_message_bytes, m_options.deflate.client_no_context_takeover);
                    if (inflate_status != WebSocketInflateStatus::Ok) {
                        co_await fail(inflate_close_code(inflate_status), inflate_error(inflate_status));
                        continue;
                    }
                }
                // Text is validated on the decompressed message, never on the
                // still-deflated octets.
                if (m_fragment_text && (m_fragment_compressed ? !valid_utf8(m_fragment) : !m_utf8.complete())) {
                    co_await fail(websocket_close::invalid_payload, make_error_code(std::errc::invalid_argument));
                    continue;
                }
                WebSocketMessage message{std::move(m_fragment), m_fragment_text};
                m_fragment.clear();
                m_fragment_active = false;
                m_fragment_compressed = false;
                m_fragment_text = false;
                co_return Result<std::optional<WebSocketMessage>>{Error{}, std::move(message)};
            }
            }
        }
    }

  public:
    // The overload's `timeout` overrides WebSocketOptions::write_timeout for
    // this call (per underlying write); <= 0 disables it for this call.
    capy::task<Error> write_text(std::string message) {
        co_return co_await write_text(std::move(message), m_options.write_timeout);
    }

    capy::task<Error> write_text(std::string message, std::chrono::milliseconds timeout) {
        if (!valid_utf8(message)) {
            co_return make_error_code(std::errc::invalid_argument);
        }
        co_return co_await write_message(WebSocketOpcode::Text, std::move(message), timeout);
    }

    capy::task<Error> write_binary(std::string message) {
        co_return co_await write_binary(std::move(message), m_options.write_timeout);
    }

    capy::task<Error> write_binary(std::string message, std::chrono::milliseconds timeout) {
        co_return co_await write_message(WebSocketOpcode::Binary, std::move(message), timeout);
    }

    // Writes one binary frame without copying the payload. `message` is
    // borrowed: it must stay valid until the returned task completes. The
    // server path (no mask) turns this into a single scatter/gather write;
    // masked client frames and compressed messages still need a copy.
    capy::task<Error> write_binary_view(std::string_view message) {
        co_return co_await write_binary_view(message, m_options.write_timeout);
    }

    capy::task<Error> write_binary_view(std::string_view message, std::chrono::milliseconds timeout) {
        co_return co_await write_message_view(WebSocketOpcode::Binary, message, timeout);
    }

    // Cancel immediately without sending a Close frame: wakes a parked
    // read/write through the transport cancel hook and makes subsequent reads
    // return operation_canceled. Idempotent; distinct from graceful close().
    void cancel() noexcept {
        m_close_sent = true;
        m_closed = true;
        m_pending_error = make_error_code(std::errc::operation_canceled);
        if (m_cancel_transport) {
            auto cancel = std::move(m_cancel_transport);
            m_cancel_transport = {};
            cancel();
        }
    }

    // Bind a CancelToken to cancel() for the lifetime of this WebSocket.
    void bind_cancel_token(const CancelToken &token, corosio::io_context &io) {
        m_cancel_binding.bind(token, io, [this] { cancel(); });
    }

    capy::task<Error> close(std::uint16_t code = websocket_close::normal, std::string_view reason = {}) {
        if (m_close_sent) {
            m_closed = true;
            co_return Error{};
        }
        if (!websocket_valid_close_code(code) || !valid_utf8(reason)) {
            co_return make_error_code(std::errc::invalid_argument);
        }
        if (reason.size() > 123) {
            reason = truncate_utf8(reason, 123);
        }
        std::string payload = websocket_close_payload(code);
        payload.append(reason);
        const auto ec = co_await send_close(payload, m_options.write_timeout);
        m_closed = true;
        co_return ec;
    }

  private:
    [[nodiscard]] detail::Deadline effective_deadline(std::chrono::milliseconds timeout) const noexcept {
        const detail::Deadline budget = timeout.count() > 0 ? detail::deadline_after(timeout) : detail::Deadline{};
        return detail::earliest(budget, m_options.deadline);
    }

    capy::task<std::tuple<Error, std::size_t>> read_some(capy::mutable_buffer buffer, detail::Deadline deadline) {
        if (!deadline.has_value()) {
            co_return co_await m_stream.read_some(buffer);
        }
        if (detail::expired(deadline)) {
            co_return std::tuple<Error, std::size_t>{make_error_code(std::errc::timed_out), 0};
        }
        auto [ec, n] = co_await corosio::timeout(m_stream.read_some(buffer), *deadline);
        if (ec == capy::cond::timeout) {
            co_return std::tuple<Error, std::size_t>{make_error_code(std::errc::timed_out), 0};
        }
        co_return std::tuple<Error, std::size_t>{ec, n};
    }

    template <capy::ConstBufferSequence Buffers>
    capy::task<std::tuple<Error, std::size_t>> write_some(Buffers buffers, detail::Deadline deadline) {
        if (!deadline.has_value()) {
            co_return co_await m_stream.write_some(buffers);
        }
        if (detail::expired(deadline)) {
            co_return std::tuple<Error, std::size_t>{make_error_code(std::errc::timed_out), 0};
        }
        auto [ec, n] = co_await corosio::timeout(m_stream.write_some(buffers), *deadline);
        if (ec == capy::cond::timeout) {
            co_return std::tuple<Error, std::size_t>{make_error_code(std::errc::timed_out), 0};
        }
        co_return std::tuple<Error, std::size_t>{ec, n};
    }

    Error poison_write(Error ec) noexcept {
        m_pending_error = ec;
        m_closed = true;
        return ec;
    }

    capy::task<Error> write_locked(WebSocketOpcode opcode, std::string message, bool rsv1,
                                   std::chrono::milliseconds timeout) {
        if ((m_closed || m_close_sent) && opcode != WebSocketOpcode::Close) {
            co_return make_error_code(std::errc::not_connected);
        }
        auto [lock_ec, guard] = co_await m_write_mutex.scoped_lock();
        if (lock_ec) {
            co_return lock_ec;
        }
        if ((m_closed || m_close_sent) && opcode != WebSocketOpcode::Close) {
            co_return make_error_code(std::errc::not_connected);
        }
        bool rsv1_actual = rsv1;
        if (m_compress_active && m_options.write_compression && opcode != WebSocketOpcode::Close) {
            std::string compressed;
            bool compressed_flag = false;
            if (!m_deflater->compress(message, compressed, m_options.deflate.server_no_context_takeover,
                                      compressed_flag)) {
                co_return make_error_code(std::errc::invalid_argument);
            }
            message = std::move(compressed);
            rsv1_actual = compressed_flag;
        }
        co_return co_await write_frame_locked(opcode, message, rsv1_actual, timeout);
    }

    static bool valid_utf8(std::string_view bytes) {
        Utf8Validator validator;
        return validator.feed(bytes) && validator.complete();
    }

    // Longest prefix of `text` no longer than `max`, ending on a codepoint.
    static std::string_view truncate_utf8(std::string_view text, std::size_t max) {
        if (text.size() <= max) {
            return text;
        }
        std::size_t end = max;
        while (end > 0 && (static_cast<unsigned char>(text[end]) & 0xC0) == 0x80) {
            --end;
        }
        return text.substr(0, end);
    }

    static std::uint16_t inflate_close_code(WebSocketInflateStatus status) {
        return status == WebSocketInflateStatus::Overflow ? websocket_close::message_too_big
                                                          : websocket_close::protocol_error;
    }

    static Error inflate_error(WebSocketInflateStatus status) {
        return make_error_code(status == WebSocketInflateStatus::Overflow ? std::errc::message_size
                                                                          : std::errc::invalid_argument);
    }

    // Feeds one frame's payload, optionally ending the message (re-feeds the
    // stripped sync-flush tail and applies no-context-takeover).
    WebSocketInflateStatus inflate_message(std::string_view in, std::string &out, bool finalize) {
        WebSocketInflateStatus status = m_inflater->feed(in, out, m_options.max_message_bytes);
        if (status == WebSocketInflateStatus::Ok && finalize) {
            status = m_inflater->finish(out, m_options.max_message_bytes, m_options.deflate.client_no_context_takeover);
        }
        return status;
    }

    // Compresses a whole message when negotiated, setting RSV1 for a non-empty
    // message, then writes it as one frame. Compression runs under the write
    // lock so deflate-context order matches wire frame order (RFC 7692 §7.2.1).
    capy::task<Error> write_message(WebSocketOpcode opcode, std::string message, std::chrono::milliseconds timeout) {
        co_return co_await write_locked(opcode, std::move(message), false, timeout);
    }

    // Borrowing variant of write_message. The caller's bytes must outlive the
    // returned task; only the compression path allocates.
    capy::task<Error> write_message_view(WebSocketOpcode opcode, std::string_view message,
                                         std::chrono::milliseconds timeout) {
        if ((m_closed || m_close_sent) && opcode != WebSocketOpcode::Close) {
            co_return make_error_code(std::errc::not_connected);
        }
        auto [lock_ec, guard] = co_await m_write_mutex.scoped_lock();
        if (lock_ec) {
            co_return lock_ec;
        }
        if ((m_closed || m_close_sent) && opcode != WebSocketOpcode::Close) {
            co_return make_error_code(std::errc::not_connected);
        }
        if (m_compress_active && m_options.write_compression) {
            std::string compressed;
            bool compressed_flag = false;
            if (!m_deflater->compress(message, compressed, m_options.deflate.server_no_context_takeover,
                                      compressed_flag)) {
                co_return make_error_code(std::errc::invalid_argument);
            }
            co_return co_await write_frame_buffers_view(opcode, compressed, compressed_flag, timeout);
        }
        co_return co_await write_frame_view_locked(opcode, message, false, timeout);
    }

    capy::task<Error> write_frame(WebSocketOpcode opcode, std::string_view payload, bool rsv1,
                                  std::chrono::milliseconds timeout) {
        if ((m_closed || m_close_sent) && opcode != WebSocketOpcode::Close) {
            co_return make_error_code(std::errc::not_connected);
        }
        auto [lock_ec, guard] = co_await m_write_mutex.scoped_lock();
        if (lock_ec) {
            co_return lock_ec;
        }
        if ((m_closed || m_close_sent) && opcode != WebSocketOpcode::Close) {
            co_return make_error_code(std::errc::not_connected);
        }
        co_return co_await write_frame_locked(opcode, payload, rsv1, timeout);
    }

    capy::task<Error> write_frame_locked(WebSocketOpcode opcode, std::string_view payload, bool rsv1,
                                         std::chrono::milliseconds timeout) {
        const detail::Deadline deadline = effective_deadline(timeout);
        std::string frame;
        frame.reserve(14 + payload.size());
        std::array<char, 10> header{};
        const std::size_t header_size = websocket_encode_header(header.data(), opcode, payload.size(), rsv1);
        frame.append(header.data(), header_size);
        if (m_options.mask_frames) {
            unsigned char key[4]{};
            if (!websocket_fill_mask_key(key)) {
                co_return make_error_code(std::errc::io_error);
            }
            frame[1] = static_cast<char>(static_cast<unsigned char>(frame[1]) | 0x80U);
            frame.append(reinterpret_cast<const char *>(key), sizeof(key));
            std::string masked(payload);
            websocket_unmask(masked.data(), masked.size(), key);
            frame.append(masked);
        } else {
            frame.append(payload);
        }

        std::string_view bytes{frame};
        while (!bytes.empty()) {
            auto [ec, written] = co_await write_some(capy::const_buffer(bytes.data(), bytes.size()), deadline);
            if (ec) {
                co_return poison_write(ec);
            }
            if (written == 0) {
                co_return poison_write(make_error_code(std::errc::broken_pipe));
            }
            bytes.remove_prefix(written);
        }
        co_return Error{};
    }

    // One frame without owning the payload. Masked client frames still copy
    // (the wire bytes differ); the server path writes header and payload as one
    // scatter/gather operation. The caller must keep `payload` alive until the
    // returned task completes.
    capy::task<Error> write_frame_view(WebSocketOpcode opcode, std::string_view payload, bool rsv1,
                                       std::chrono::milliseconds timeout) {
        if ((m_closed || m_close_sent) && opcode != WebSocketOpcode::Close) {
            co_return make_error_code(std::errc::not_connected);
        }
        auto [lock_ec, guard] = co_await m_write_mutex.scoped_lock();
        if (lock_ec) {
            co_return lock_ec;
        }
        if ((m_closed || m_close_sent) && opcode != WebSocketOpcode::Close) {
            co_return make_error_code(std::errc::not_connected);
        }
        co_return co_await write_frame_view_locked(opcode, payload, rsv1, timeout);
    }

    capy::task<Error> write_frame_view_locked(WebSocketOpcode opcode, std::string_view payload, bool rsv1,
                                              std::chrono::milliseconds timeout) {
        // 10-byte frame header plus the 4-byte client mask key.
        std::array<char, 14> header{};
        std::size_t header_size = websocket_encode_header(header.data(), opcode, payload.size(), rsv1);
        std::string masked;
        std::string_view body = payload;
        if (m_options.mask_frames) {
            unsigned char key[4]{};
            if (!websocket_fill_mask_key(key)) {
                co_return make_error_code(std::errc::io_error);
            }
            header[1] = static_cast<char>(static_cast<unsigned char>(header[1]) | 0x80U);
            std::memcpy(header.data() + header_size, key, sizeof(key));
            header_size += sizeof(key);
            masked.assign(payload);
            websocket_unmask(masked.data(), masked.size(), key);
            body = masked;
        }
        co_return co_await write_frame_buffers(std::string_view(header.data(), header_size), body, timeout);
    }

    // Borrowed compressed payload helper; holds the lock already.
    capy::task<Error> write_frame_buffers_view(WebSocketOpcode opcode, std::string_view payload, bool rsv1,
                                               std::chrono::milliseconds timeout) {
        return write_frame_view_locked(opcode, payload, rsv1, timeout);
    }

    // Writes header then payload as one logical frame, resuming after a short
    // write. The caller holds the write lock, so no other frame can interleave.
    capy::task<Error> write_frame_buffers(std::string_view header, std::string_view payload,
                                          std::chrono::milliseconds timeout) {
        const detail::Deadline deadline = effective_deadline(timeout);
        std::size_t header_sent = 0;
        std::size_t payload_sent = 0;
        while (header_sent < header.size() || payload_sent < payload.size()) {
            const std::array<capy::const_buffer, 2> buffers{
                capy::const_buffer(header.data() + header_sent, header.size() - header_sent),
                capy::const_buffer(payload.data() + payload_sent, payload.size() - payload_sent)};
            auto [ec, written] = co_await write_some(buffers, deadline);
            if (ec) {
                co_return poison_write(ec);
            }
            if (written == 0) {
                co_return poison_write(make_error_code(std::errc::broken_pipe));
            }
            const std::size_t header_left = header.size() - header_sent;
            const std::size_t from_header = std::min(written, header_left);
            header_sent += from_header;
            payload_sent += written - from_header;
        }
        co_return Error{};
    }

    capy::task<Error> send_close(std::string_view payload, std::chrono::milliseconds timeout) {
        m_close_sent = true;
        co_return co_await write_frame(WebSocketOpcode::Close, payload, false, timeout);
    }

    capy::task<void> acknowledge_close(std::string_view payload) {
        std::uint16_t code = websocket_close::normal;
        if (payload.size() == 1) {
            co_await fail(websocket_close::protocol_error, make_error_code(std::errc::protocol_error));
            co_return;
        }
        if (payload.size() >= 2) {
            code = static_cast<std::uint16_t>((static_cast<unsigned char>(payload[0]) << 8) |
                                              static_cast<unsigned char>(payload[1]));
            if (!websocket_valid_close_code(code)) {
                co_await fail(websocket_close::protocol_error, make_error_code(std::errc::protocol_error));
                co_return;
            }
            const std::string_view reason = payload.substr(2);
            if (!reason.empty() && !valid_utf8(reason)) {
                co_await fail(websocket_close::invalid_payload, make_error_code(std::errc::invalid_argument));
                co_return;
            }
        }
        if (!m_close_sent) {
            (void)co_await send_close(websocket_close_payload(code), m_options.write_timeout);
        }
        m_closed = true;
    }

    // Sends Close and marks the connection closed, matching gorilla's Close:
    // the underlying transport is not held open waiting for the peer's Close.
    capy::task<void> fail(std::uint16_t code, Error error) {
        if (!m_close_sent) {
            (void)co_await send_close(websocket_close_payload(code), m_options.write_timeout);
        }
        m_pending_error = error;
        m_closed = true;
    }

    std::shared_ptr<void> m_resource_guard;
    capy::any_stream m_stream;
    WebSocketFrameParser m_parser;
    WebSocketOptions m_options;
    std::string m_subprotocol;
    std::unique_ptr<WebSocketDeflater> m_deflater;
    std::unique_ptr<WebSocketInflater> m_inflater;
    bool m_compress_active = false;
    capy::async_mutex m_write_mutex;
    Utf8Validator m_utf8;
    std::string m_fragment;
    bool m_fragment_text = false;
    bool m_fragment_active = false;
    bool m_fragment_compressed = false;
    bool m_close_sent = false;
    bool m_closed = false;
    std::optional<Error> m_pending_error;
    std::function<void()> m_cancel_transport;
    detail::StreamCancelBinding m_cancel_binding;
};

} // namespace simple_http
#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>

#include <boost/capy/cond.hpp>
#include <boost/capy/ex/await_context.hpp>
#include <boost/corosio/timeout.hpp>

#include "simple_http/client/detail/h1.h"
#include "simple_http/client/detail/h1_head_read.h"
#include "simple_http/core/async_types.h"
#include "simple_http/core/base64.h"
#include "simple_http/core/http_field.h"
#include "simple_http/core/http_status.h"
#include "simple_http/core/http_version.h"
#include "simple_http/engine/h2/frame.h"
#include "simple_http/engine/h2/hpack_decoder.h"
#include "simple_http/engine/h2/hpack_encoder.h"
#include "simple_http/proto/headers.h"

namespace simple_http::detail {

template <ByteStream Stream>
capy::task<Error> write_frame_error(Stream &stream, h2::H2FrameType type, std::uint8_t flags, std::uint32_t id,
                                    std::string_view payload) {
    std::string frame;
    frame.reserve(h2::kH2FrameHeaderSize + payload.size());
    h2::serialize_frame_header(frame, static_cast<std::uint32_t>(payload.size()), static_cast<std::uint8_t>(type),
                               flags, id);
    frame.append(payload);
    // stream_write_all preserves cancellation/deadline errors and only maps a
    // zero-byte write to broken_pipe.
    co_return co_await stream_write_all(stream, frame);
}

template <ByteStream Stream>
capy::task<bool> write_frame(Stream &stream, h2::H2FrameType type, std::uint8_t flags, std::uint32_t id,
                             std::string_view payload) {
    co_return !static_cast<bool>(co_await write_frame_error(stream, type, flags, id, payload));
}

// Injects an operation-owned stop source into an inner stream awaitable while
// forwarding cancellation from the parent coroutine's stop token into the same
// source. Used to abort an in-flight socket write when an H2 session closes.
template <class Awaiter> class client_stop_operation {
  public:
    client_stop_operation(Awaiter &&awaiter, std::stop_source &source)
        : m_source(&source), m_inner(std::move(awaiter)) {}
    client_stop_operation(const client_stop_operation &) = delete;
    client_stop_operation &operator=(const client_stop_operation &) = delete;
    client_stop_operation(client_stop_operation &&other) noexcept(std::is_nothrow_move_constructible_v<Awaiter>)
        : m_source(other.m_source), m_inner_env(other.m_inner_env), m_inner(std::move(other.m_inner)) {}
    client_stop_operation &operator=(client_stop_operation &&) = delete;
    ~client_stop_operation() { destroy_parent_callback(); }

    [[nodiscard]] bool await_ready() { return m_inner.await_ready(); }

    auto await_suspend(std::coroutine_handle<> handle, capy::await_context const *env) {
        new (m_cb_storage) parent_callback(env->stop_token, parent_forwarder{m_source});
        m_cb_active = true;
        m_inner_env = {env->executor, m_source->get_token(), env->frame_allocator, env->chain};
        return m_inner.await_suspend(handle, &m_inner_env);
    }

    decltype(auto) await_resume() {
        decltype(auto) result = m_inner.await_resume();
        destroy_parent_callback();
        return result;
    }

  private:
    struct parent_forwarder {
        std::stop_source *source;
        void operator()() const noexcept { source->request_stop(); }
    };
    using parent_callback = std::stop_callback<parent_forwarder>;

    void destroy_parent_callback() noexcept {
        if (m_cb_active) {
            std::launder(reinterpret_cast<parent_callback *>(m_cb_storage))->~parent_callback();
            m_cb_active = false;
        }
    }

    std::stop_source *m_source;
    capy::await_context m_inner_env{};
    Awaiter m_inner;
    alignas(parent_callback) unsigned char m_cb_storage[sizeof(parent_callback)];
    bool m_cb_active = false;
};

// Write a frame with a progress budget: every positive write re-arms the
// deadline, matching Go http2.Transport.WriteByteTimeout. A timeout closes the
// connection because a partially written frame cannot be resynchronised.
template <ByteStream Stream>
capy::task<Error> write_all_progress_error(Stream &stream, std::string_view bytes, std::chrono::milliseconds progress,
                                           Deadline absolute = {}, std::stop_source *cancel_source = nullptr) {
    if (progress.count() <= 0 && !absolute.has_value() && cancel_source == nullptr) {
        co_return co_await stream_write_all(stream, bytes);
    }
    while (!bytes.empty()) {
        const Deadline deadline = operation_deadline(absolute, progress);
        if (deadline.has_value() && expired(deadline)) {
            co_return make_error_code(std::errc::timed_out);
        }
        const auto buffer = capy::const_buffer(bytes.data(), bytes.size());
        std::size_t n = 0;
        if (cancel_source == nullptr) {
            if (!deadline.has_value()) {
                co_return co_await stream_write_all(stream, bytes);
            }
            auto [ec, written] = co_await corosio::timeout(stream.write_some(buffer), *deadline);
            if (ec == capy::cond::timeout) {
                co_return make_error_code(std::errc::timed_out);
            }
            if (ec) {
                co_return ec;
            }
            if (written == 0) {
                co_return make_error_code(std::errc::broken_pipe);
            }
            n = written;
        } else if (!deadline.has_value()) {
            auto [ec, written] = co_await client_stop_operation{stream.write_some(buffer), *cancel_source};
            if (ec) {
                co_return ec;
            }
            if (written == 0) {
                co_return make_error_code(std::errc::broken_pipe);
            }
            n = written;
        } else {
            auto [ec, written] =
                co_await corosio::timeout(client_stop_operation{stream.write_some(buffer), *cancel_source}, *deadline);
            if (ec == capy::cond::timeout) {
                co_return make_error_code(std::errc::timed_out);
            }
            if (ec) {
                co_return ec;
            }
            if (written == 0) {
                co_return make_error_code(std::errc::broken_pipe);
            }
            n = written;
        }
        bytes.remove_prefix(n);
    }
    co_return Error{};
}

template <ByteStream Stream>
capy::task<bool> write_all_progress(Stream &stream, std::string_view bytes, std::chrono::milliseconds progress,
                                    Deadline absolute = {}, std::stop_source *cancel_source = nullptr) {
    co_return !static_cast<bool>(co_await write_all_progress_error(stream, bytes, progress, absolute, cancel_source));
}

template <ByteStream Stream>
capy::task<Error> write_frame_progress_error(Stream &stream, h2::H2FrameType type, std::uint8_t flags, std::uint32_t id,
                                             std::string_view payload, std::chrono::milliseconds progress,
                                             Deadline absolute = {}, std::stop_source *cancel_source = nullptr) {
    if (progress.count() <= 0 && !absolute.has_value() && cancel_source == nullptr) {
        co_return co_await write_frame_error(stream, type, flags, id, payload);
    }
    std::string frame;
    frame.reserve(h2::kH2FrameHeaderSize + payload.size());
    h2::serialize_frame_header(frame, static_cast<std::uint32_t>(payload.size()), static_cast<std::uint8_t>(type),
                               flags, id);
    frame.append(payload);
    co_return co_await write_all_progress_error(stream, frame, progress, absolute, cancel_source);
}

template <ByteStream Stream>
capy::task<bool> write_frame_progress(Stream &stream, h2::H2FrameType type, std::uint8_t flags, std::uint32_t id,
                                      std::string_view payload, std::chrono::milliseconds progress,
                                      Deadline absolute = {}, std::stop_source *cancel_source = nullptr) {
    co_return !static_cast<bool>(
        co_await write_frame_progress_error(stream, type, flags, id, payload, progress, absolute, cancel_source));
}

// SETTINGS_ENABLE_PUSH = 0: this client cannot consume a promised stream.
inline std::string h2_client_settings() {
    std::string settings;
    settings.push_back(0);
    settings.push_back(static_cast<char>(h2::H2_SETTINGS_ENABLE_PUSH));
    h2::append_u32(settings, 0);
    return settings;
}

// Runs one boolean write with an optional deadline. A peer that stops reading
// while we upload must not park the client forever.
template <ByteStream Stream>
capy::task<Result<bool>> write_frame_result(Stream &stream, h2::H2FrameType type, std::uint8_t flags, std::uint32_t id,
                                            std::string_view payload, std::stop_source *cancel_source = nullptr) {
    Error ec;
    if (cancel_source == nullptr) {
        ec = co_await write_frame_error(stream, type, flags, id, payload);
    } else {
        std::string frame;
        frame.reserve(h2::kH2FrameHeaderSize + payload.size());
        h2::serialize_frame_header(frame, static_cast<std::uint32_t>(payload.size()), static_cast<std::uint8_t>(type),
                                   flags, id);
        frame.append(payload);
        ec = co_await write_all_progress_error(stream, frame, std::chrono::milliseconds{0}, {}, cancel_source);
    }
    co_return Result<bool>{ec, !ec};
}

template <typename Awaitable>
capy::task<Result<bool>> io_with_timeout(Awaitable op, std::chrono::milliseconds timeout) {
    if (timeout.count() <= 0) {
        co_return co_await std::move(op);
    }
    auto [ec, ok] = co_await corosio::timeout(std::move(op), timeout);
    if (ec == capy::cond::timeout) {
        co_return Result<bool>{make_client_error(ClientErrc::body_idle_timeout), false};
    }
    co_return Result<bool>{ec, ok};
}

// Reads h2 frames from a connection, preferring bytes already buffered (the
// h2c-Upgrade path reads the 101 head first, so the server preface may already
// be in that buffer).
template <ByteStream Stream> class H2FrameReader {
  public:
    H2FrameReader(Stream &stream, std::string initial, std::chrono::milliseconds head_timeout = {},
                  std::chrono::milliseconds idle_timeout = {})
        : m_stream(stream), m_buf(std::move(initial)), m_head_timeout(head_timeout), m_idle_timeout(idle_timeout) {
        if (head_timeout.count() > 0) {
            m_head_deadline = deadline_after(head_timeout);
        }
    }

    capy::task<Result<std::string>> read_exact(std::size_t size) {
        while (m_buf.size() - m_read_offset < size) {
            compact();
            std::array<char, io_buffer_size> buffer{};
            auto [ec, n] = co_await read_some(buffer);
            if (ec) {
                co_return Result<std::string>{ec, {}};
            }
            if (n == 0) {
                co_return Result<std::string>{make_error_code(std::errc::connection_reset), {}};
            }
            m_buf.append(buffer.data(), n);
        }
        std::string out{m_buf.data() + m_read_offset, size};
        m_read_offset += size;
        if (m_read_offset == m_buf.size()) {
            m_buf.clear();
            m_read_offset = 0;
        }
        co_return Result<std::string>{Error{}, std::move(out)};
    }

    void head_done() noexcept {
        m_head_done = true;
        m_head_deadline.reset();
    }

    // Arms the absolute head budget. Used by the one-shot h2 path, where Go
    // starts ResponseHeaderTimeout only after the request body is written.
    void start_head_timeout(std::chrono::milliseconds timeout) {
        if (m_head_done || timeout.count() <= 0) {
            return;
        }
        m_head_timeout = timeout;
        m_head_deadline = deadline_after(timeout);
    }

  private:
    capy::task<Result<std::size_t>> read_some(std::array<char, io_buffer_size> &buffer) {
        if (m_head_done) {
            if (m_idle_timeout.count() <= 0) {
                co_return co_await m_stream.read_some(capy::mutable_buffer(buffer.data(), buffer.size()));
            }
            auto [ec, n] = co_await corosio::timeout(
                m_stream.read_some(capy::mutable_buffer(buffer.data(), buffer.size())), m_idle_timeout);
            if (ec == capy::cond::timeout) {
                co_return Result<std::size_t>{make_client_error(ClientErrc::body_idle_timeout), 0};
            }
            co_return Result<std::size_t>{ec, n};
        }
        if (m_head_deadline.has_value()) {
            if (expired(m_head_deadline)) {
                co_return Result<std::size_t>{make_client_error(ClientErrc::response_head_timeout), 0};
            }
            auto [ec, n] = co_await corosio::timeout(
                m_stream.read_some(capy::mutable_buffer(buffer.data(), buffer.size())), *m_head_deadline);
            if (ec == capy::cond::timeout) {
                co_return Result<std::size_t>{make_client_error(ClientErrc::response_head_timeout), 0};
            }
            co_return Result<std::size_t>{ec, n};
        }
        if (m_idle_timeout.count() > 0) {
            // Bounded wait while uploading/waiting for WINDOW_UPDATE or the
            // first response frame before ResponseHeaderTimeout starts.
            auto [ec, n] = co_await corosio::timeout(
                m_stream.read_some(capy::mutable_buffer(buffer.data(), buffer.size())), m_idle_timeout);
            if (ec == capy::cond::timeout) {
                co_return Result<std::size_t>{make_error_code(std::errc::timed_out), 0};
            }
            co_return Result<std::size_t>{ec, n};
        }
        co_return co_await m_stream.read_some(capy::mutable_buffer(buffer.data(), buffer.size()));
    }

    // Drop consumed bytes in one move per 4 KiB instead of on every frame.
    void compact() {
        if (m_read_offset < 4096) {
            return;
        }
        m_buf.erase(0, m_read_offset);
        m_read_offset = 0;
    }

    Stream &m_stream;
    std::string m_buf;
    std::size_t m_read_offset{0};
    std::chrono::milliseconds m_head_timeout;
    std::chrono::milliseconds m_idle_timeout;
    Deadline m_head_deadline;
    bool m_head_done{false};
};

// HTTP/2 ignores a malformed or repeated Content-Length (Go does the same);
// HTTP/1 keeps its strict rejection.
inline std::optional<std::size_t> h2_response_content_length(const Headers &headers) {
    if (headers.count(field::content_length) != 1) {
        return std::nullopt;
    }
    const auto value = headers.get(field::content_length);
    std::uint64_t parsed = 0;
    const auto [ptr, ec] = std::from_chars(value->data(), value->data() + value->size(), parsed);
    if (ec != std::errc{} || ptr != value->data() + value->size() ||
        parsed > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        return std::nullopt;
    }
    return static_cast<std::size_t>(parsed);
}

inline bool h2_response_has_body(Method method, int status) noexcept {
    // RFC 9113 §8.5: only a 2xx response to CONNECT is a tunnel with no HTTP
    // body; a non-2xx CONNECT response is an ordinary response with a body.
    if (method == Method::Connect && status / 100 == 2) {
        return false;
    }
    return method != Method::Head && status != 204 && status != 304;
}

// std::nullopt: the data seen so far is consistent with Content-Length.
inline std::optional<Error> h2_body_length_error(std::size_t received, std::optional<std::size_t> expected,
                                                 bool end_stream, Method method, int status) {
    if (!expected.has_value() || !h2_response_has_body(method, status)) {
        return std::nullopt;
    }
    if (received > *expected) {
        return make_error_code(std::errc::protocol_error);
    }
    if (end_stream && received < *expected) {
        return make_error_code(std::errc::connection_reset);
    }
    return std::nullopt;
}

// Accumulates the response to stream 1 from HEADERS/CONTINUATION/DATA frames.
// Shared by the plain reader below and by the request-sending loop, which may
// see the response while it is still waiting for window credit.
class H2ResponseReader {
  public:
    H2ResponseReader(std::size_t max_header_bytes, std::size_t max_body_bytes, Method method = Method::Get)
        : m_max_header_bytes(max_header_bytes), m_max_body_bytes(max_body_bytes), m_method(method) {
        m_response.version = Version::Http2;
        m_decoder.set_max_list_size(max_header_bytes != 0 ? max_header_bytes : std::numeric_limits<std::size_t>::max());
    }

    [[nodiscard]] bool headers_done() const noexcept { return m_headers_done; }
    [[nodiscard]] bool in_header_block() const noexcept { return m_header_partial; }
    [[nodiscard]] int status() const noexcept { return m_status; }

    // 0 = need more, 1 = complete, -1 = error (error()).
    int on_headers(const h2::H2FrameHeader &frame, std::string_view payload) {
        const bool is_continuation = frame.type == static_cast<std::uint8_t>(h2::H2FrameType::Continuation);
        if (is_continuation) {
            // RFC 9113 §6.10: CONTINUATION must belong to the open header block
            // on the same stream.
            if (!m_header_partial || frame.stream_id != 1) {
                m_error = make_error_code(std::errc::protocol_error);
                return -1;
            }
            ++m_continuation_frames;
            const std::size_t limit_bytes = m_max_header_bytes != 0 ? m_max_header_bytes : 64 * 1024;
            const std::size_t max_continuations = std::max<std::size_t>(16, (limit_bytes + 16384 - 1) / 16384 + 8);
            if (m_continuation_frames > max_continuations) {
                m_error = make_error_code(std::errc::resource_unavailable_try_again);
                return -1;
            }
        } else {
            if (frame.stream_id != 1) {
                return 0;
            }
            m_continuation_frames = 0;
            // END_STREAM belongs to the HEADERS frame; END_STREAM on a
            // CONTINUATION frame is undefined and MUST be ignored (RFC 9113
            // §6.2/§6.10).
            m_pending_end_stream = (frame.flags & h2::H2_FLAG_END_STREAM) != 0;
        }
        std::string_view block = payload;
        if (frame.type == static_cast<std::uint8_t>(h2::H2FrameType::Headers)) {
            // PADDED/PRIORITY are undefined on CONTINUATION and must be ignored.
            if ((frame.flags & h2::H2_FLAG_PADDED) != 0) {
                if (block.empty()) {
                    m_error = make_error_code(std::errc::protocol_error);
                    return -1;
                }
                const std::size_t padding = static_cast<unsigned char>(block.front());
                block.remove_prefix(1);
                if (block.size() < padding) {
                    m_error = make_error_code(std::errc::protocol_error);
                    return -1;
                }
                block.remove_suffix(padding);
            }
            if ((frame.flags & h2::H2_FLAG_PRIORITY) != 0) {
                if (block.size() < 5) {
                    m_error = make_error_code(std::errc::protocol_error);
                    return -1;
                }
                block.remove_prefix(5);
            }
        }
        m_header_block.append(block);
        // A compressed block is not a body: bound it before the next read so
        // an endless HEADERS/CONTINUATION run cannot grow the buffer.
        if (m_max_header_bytes != 0 && m_header_block.size() > m_max_header_bytes) {
            m_error = make_error_code(std::errc::message_size);
            return -1;
        }
        if ((frame.flags & h2::H2_FLAG_END_HEADERS) == 0) {
            m_header_partial = true;
            return 0;
        }
        m_header_partial = false;
        const bool end_stream = m_pending_end_stream;
        m_pending_end_stream = false;
        std::vector<h2::HpackHeader> fields;
        if (!m_decoder.decode(m_header_block, fields)) {
            m_error = make_error_code(std::errc::protocol_error);
            return -1;
        }
        m_header_block.clear();
        // 1xx, final and trailing header blocks share one per-stream budget so
        // an endless 1xx stream cannot bypass max_header_bytes.
        if (m_max_header_bytes != 0) {
            std::size_t block_bytes = 0;
            for (const auto &field : fields) {
                block_bytes += field.name.size() + field.value.size() + 32;
            }
            if (m_header_list_bytes >= m_max_header_bytes || block_bytes > m_max_header_bytes - m_header_list_bytes) {
                m_error = make_error_code(std::errc::message_size);
                return -1;
            }
            m_header_list_bytes += block_bytes;
        }
        if (m_headers_done) {
            // Trailing HEADERS MUST carry END_STREAM and contain regular fields only.
            if (!end_stream) {
                m_error = make_error_code(std::errc::protocol_error);
                return -1;
            }
            for (const auto &field : fields) {
                if (field.name.empty() || field.name.front() == ':' || !is_http_token(field.name) ||
                    contains_invalid_field_value(field.value) || is_connection_specific_field(field.name) ||
                    field.name == field::te || is_forbidden_trailer_field(field.name) ||
                    std::any_of(field.name.begin(), field.name.end(),
                                [](unsigned char c) { return c >= 'A' && c <= 'Z'; })) {
                    m_error = make_error_code(std::errc::protocol_error);
                    return -1;
                }
            }
            if (const auto err =
                    h2_body_length_error(m_response.body.size(), m_content_length, true, m_method, m_response.status)) {
                m_error = *err;
                return -1;
            }
            m_complete = true;
            return 1;
        }
        int status = -1;
        bool status_seen = false;
        bool regular_seen = false;
        for (const auto &field : fields) {
            if (field.name.empty()) {
                m_error = make_error_code(std::errc::protocol_error);
                return -1;
            }
            if (field.name.front() == ':') {
                if (regular_seen || field.name != ":status" || status_seen) {
                    m_error = make_error_code(std::errc::protocol_error);
                    return -1;
                }
                const auto parsed = parse_int(field.value);
                if (!parsed.has_value() || *parsed < 100 || *parsed > 999) {
                    m_error = make_error_code(std::errc::protocol_error);
                    return -1;
                }
                status = *parsed;
                status_seen = true;
                continue;
            }
            regular_seen = true;
            if (!is_http_token(field.name) || contains_invalid_field_value(field.value) ||
                is_connection_specific_field(field.name) || field.name == field::te ||
                std::any_of(field.name.begin(), field.name.end(),
                            [](unsigned char c) { return c >= 'A' && c <= 'Z'; })) {
                m_error = make_error_code(std::errc::protocol_error);
                return -1;
            }
        }
        if (!status_seen) {
            m_error = make_error_code(std::errc::protocol_error);
            return -1;
        }
        // 101 is not a valid HTTP/2 response status (RFC 9113 §8.1).
        if (status == 101) {
            m_error = make_error_code(std::errc::protocol_error);
            return -1;
        }
        // 1xx is informational, but END_STREAM on it is malformed.
        if (status < 200) {
            if (end_stream) {
                m_error = make_error_code(std::errc::protocol_error);
                return -1;
            }
            return 0;
        }
        m_response.status = status;
        m_status = status;
        for (const auto &field : fields) {
            if (!field.name.empty() && field.name.front() == ':') {
                continue;
            }
            m_response.headers.add(field.name, field.value);
        }
        m_response_headers = true;
        m_headers_done = true;
        m_content_length = h2_response_content_length(m_response.headers);
        if (end_stream) {
            if (const auto err =
                    h2_body_length_error(m_response.body.size(), m_content_length, true, m_method, m_response.status)) {
                m_error = *err;
                return -1;
            }
            m_complete = true;
            return 1;
        }
        return 0;
    }

    int on_data(const h2::H2FrameHeader &frame, std::string_view payload) {
        if (frame.stream_id != 1) {
            return 0;
        }
        if (!m_response_headers) {
            m_error = make_error_code(std::errc::protocol_error);
            return -1;
        }
        if (!h2_response_has_body(m_method, m_response.status)) {
            m_error = make_error_code(std::errc::protocol_error);
            return -1;
        }
        std::string_view data = payload;
        if ((frame.flags & h2::H2_FLAG_PADDED) != 0) {
            if (data.empty()) {
                m_error = make_error_code(std::errc::protocol_error);
                return -1;
            }
            const std::size_t padding = static_cast<unsigned char>(data.front());
            data.remove_prefix(1);
            if (data.size() < padding) {
                m_error = make_error_code(std::errc::protocol_error);
                return -1;
            }
            data.remove_suffix(padding);
        }
        if (m_max_body_bytes != 0 && m_response.body.size() + data.size() > m_max_body_bytes) {
            m_error = make_error_code(std::errc::message_size);
            return -1;
        }
        if (const auto err = h2_body_length_error(m_response.body.size() + data.size(), m_content_length, false,
                                                  m_method, m_response.status)) {
            m_error = *err;
            return -1;
        }
        m_response.body.append(data);
        if ((frame.flags & h2::H2_FLAG_END_STREAM) != 0) {
            if (!m_response_headers) {
                m_error = make_error_code(std::errc::protocol_error);
                return -1;
            }
            if (const auto err =
                    h2_body_length_error(m_response.body.size(), m_content_length, true, m_method, m_response.status)) {
                m_error = *err;
                return -1;
            }
            m_complete = true;
            return 1;
        }
        return 0;
    }

    [[nodiscard]] bool complete() const noexcept { return m_complete; }
    [[nodiscard]] Error error() const noexcept { return m_error; }
    [[nodiscard]] ClientResponse take() { return std::move(m_response); }

  private:
    std::size_t m_max_header_bytes;
    std::size_t m_max_body_bytes;
    Method m_method;
    std::optional<std::size_t> m_content_length;
    h2::HpackDecoder m_decoder;
    ClientResponse m_response;
    std::string m_header_block;
    std::size_t m_header_list_bytes{0};
    bool m_header_partial{false};
    bool m_pending_end_stream{false};
    bool m_response_headers{false};
    bool m_headers_done{false};
    int m_status{0};
    bool m_complete{false};
    std::size_t m_continuation_frames{0};
    Error m_error{};
};

// One frame read off the wire, with its payload already read.
struct H2ReadFrame {
    h2::H2FrameHeader header;
    std::string payload;
};

// Reads one frame and applies the connection-wide framing checks both response
// drivers share: CONTINUATION ordering and the stream-id rules of RFC 9113 §6.
template <class Reader>
capy::task<Result<H2ReadFrame>> read_h2_frame(Reader &reader, const H2ResponseReader &response) {
    auto [head_ec, head] = co_await reader.read_exact(h2::kH2FrameHeaderSize);
    if (head_ec) {
        co_return Result<H2ReadFrame>{head_ec, {}};
    }
    h2::H2FrameHeader frame;
    if (!h2::parse_frame_header(head, frame) || frame.length > max_h2_recv_frame_size) {
        co_return Result<H2ReadFrame>{make_error_code(std::errc::protocol_error), {}};
    }
    auto [payload_ec, payload] = co_await reader.read_exact(frame.length);
    if (payload_ec) {
        co_return Result<H2ReadFrame>{payload_ec, {}};
    }
    const auto type = static_cast<h2::H2FrameType>(frame.type);
    if (response.in_header_block() && type != h2::H2FrameType::Continuation) {
        co_return Result<H2ReadFrame>{make_error_code(std::errc::protocol_error), {}};
    }
    if ((type == h2::H2FrameType::Ping || type == h2::H2FrameType::Settings || type == h2::H2FrameType::Goaway) &&
        frame.stream_id != 0) {
        co_return Result<H2ReadFrame>{make_error_code(std::errc::protocol_error), {}};
    }
    // The one-shot exchange owns exactly one client stream (stream 1). Frames
    // that belong to another client stream target an idle stream and are a
    // connection error (RFC 9113 §5.1).
    if ((type == h2::H2FrameType::Data || type == h2::H2FrameType::Headers || type == h2::H2FrameType::RstStream ||
         type == h2::H2FrameType::PushPromise || type == h2::H2FrameType::Continuation) &&
        frame.stream_id != 1) {
        co_return Result<H2ReadFrame>{make_error_code(std::errc::protocol_error), {}};
    }
    if (type == h2::H2FrameType::Priority && frame.stream_id == 0) {
        co_return Result<H2ReadFrame>{make_error_code(std::errc::protocol_error), {}};
    }
    if (type == h2::H2FrameType::WindowUpdate && frame.stream_id != 0 && frame.stream_id != 1) {
        co_return Result<H2ReadFrame>{make_error_code(std::errc::protocol_error), {}};
    }
    // Fixed-length and ACK-payload checks from RFC 9113 §6.4/§6.5/§6.7/§6.9.
    if (type == h2::H2FrameType::Ping && frame.length != 8) {
        co_return Result<H2ReadFrame>{make_error_code(std::errc::protocol_error), {}};
    }
    if (type == h2::H2FrameType::RstStream && frame.length != 4) {
        co_return Result<H2ReadFrame>{make_error_code(std::errc::protocol_error), {}};
    }
    if (type == h2::H2FrameType::WindowUpdate && frame.length != 4) {
        co_return Result<H2ReadFrame>{make_error_code(std::errc::protocol_error), {}};
    }
    if (type == h2::H2FrameType::Settings) {
        if ((frame.flags & h2::H2_FLAG_ACK) != 0) {
            if (frame.length != 0) {
                co_return Result<H2ReadFrame>{make_error_code(std::errc::protocol_error), {}};
            }
        } else if (frame.length % 6 != 0) {
            co_return Result<H2ReadFrame>{make_error_code(std::errc::protocol_error), {}};
        }
    }
    co_return Result<H2ReadFrame>{Error{}, H2ReadFrame{frame, std::move(payload)}};
}

inline Error h2_rst_stream_error(std::string_view payload);

// Handles the frames that drive the response state machine (HEADERS, DATA,
// RST_STREAM, GOAWAY). Returns the completed response when one of them ends the
// exchange, or nullopt when the caller should keep reading.
template <ByteStream Stream, class Reader>
capy::task<std::optional<Result<ClientResponse>>>
handle_h2_response_frame(Stream &stream, Reader &reader, H2ResponseReader &response, const h2::H2FrameHeader &frame,
                         std::string_view payload) {
    switch (static_cast<h2::H2FrameType>(frame.type)) {
    case h2::H2FrameType::Headers:
    case h2::H2FrameType::Continuation: {
        const int rc = response.on_headers(frame, payload);
        if (rc < 0) {
            co_return std::make_optional(Result<ClientResponse>{response.error(), response.take()});
        }
        if (rc > 0) {
            co_return std::make_optional(Result<ClientResponse>{Error{}, response.take()});
        }
        if (response.headers_done()) {
            reader.head_done();
        }
        break;
    }
    case h2::H2FrameType::Data: {
        const int rc = response.on_data(frame, payload);
        if (rc < 0) {
            co_return std::make_optional(Result<ClientResponse>{response.error(), response.take()});
        }
        if (frame.stream_id == 1 && !payload.empty()) {
            std::string increment;
            h2::append_u32(increment, static_cast<std::uint32_t>(payload.size()));
            (void)co_await write_frame(stream, h2::H2FrameType::WindowUpdate, 0, 0, increment);
            (void)co_await write_frame(stream, h2::H2FrameType::WindowUpdate, 0, 1, increment);
        }
        if (rc > 0) {
            co_return std::make_optional(Result<ClientResponse>{Error{}, response.take()});
        }
        break;
    }
    case h2::H2FrameType::RstStream:
        if (frame.stream_id == 1) {
            co_return std::make_optional(Result<ClientResponse>{h2_rst_stream_error(payload), response.take()});
        }
        break;
    case h2::H2FrameType::PushPromise:
        // This client advertises SETTINGS_ENABLE_PUSH=0; a promised stream is
        // never valid for it (RFC 9113 §6.5.2 / §8.4).
        co_return std::make_optional(
            Result<ClientResponse>{make_error_code(std::errc::protocol_error), response.take()});
    case h2::H2FrameType::Goaway: {
        // RFC 9113 §6.8: a GOAWAY with last-stream-id >= 1 (this exchange's
        // only stream) leaves the stream eligible to complete; only a smaller
        // last-stream-id means stream 1 was not processed. Malformed GOAWAY is
        // a protocol error.
        if (frame.stream_id != 0 || payload.size() < 8) {
            co_return std::make_optional(
                Result<ClientResponse>{make_error_code(std::errc::protocol_error), response.take()});
        }
        if ((h2::read_u32(payload, 0) & 0x7fffffffu) < 1) {
            co_return std::make_optional(
                Result<ClientResponse>{make_error_code(std::errc::connection_reset), response.take()});
        }
        break;
    }
    case h2::H2FrameType::Priority:
    case h2::H2FrameType::Settings:
    case h2::H2FrameType::Ping:
    case h2::H2FrameType::WindowUpdate:
        break;
    default:
        break;
    }
    co_return std::nullopt;
}

// Reads the response to stream 1. Used by the h2c-Upgrade path (where the
// request was already sent as HTTP/1.1 and became stream 1, so no HEADERS frame
// is written here).
template <ByteStream Stream, class Reader>
capy::task<Result<ClientResponse>> read_h2_stream1(Stream &stream, Reader &reader, std::size_t max_header_bytes,
                                                   std::size_t max_body_bytes, Method method = Method::Get,
                                                   std::shared_ptr<ClientObservation> observation = nullptr,
                                                   std::chrono::milliseconds write_progress = {}) {
    H2ResponseReader response(max_header_bytes, max_body_bytes, method);
    bool first_frame = true;
    for (;;) {
        auto [frame_ec, f] = co_await read_h2_frame(reader, response);
        if (frame_ec) {
            co_return Result<ClientResponse>{frame_ec, {}};
        }
        if (observation) {
            observation->note_got_first_response_byte();
        }
        const auto frame_type = static_cast<h2::H2FrameType>(f.header.type);
        if (first_frame) {
            first_frame = false;
            if (frame_type != h2::H2FrameType::Settings || (f.header.flags & h2::H2_FLAG_ACK) != 0) {
                co_return Result<ClientResponse>{make_error_code(std::errc::protocol_error), {}};
            }
        }
        switch (frame_type) {
        case h2::H2FrameType::Settings:
            if ((f.header.flags & h2::H2_FLAG_ACK) == 0) {
                const auto settings = h2::parse_settings_result(f.payload);
                if (!settings.values || settings.error != h2::H2SettingsError::None ||
                    (settings.values->enable_push.has_value() && *settings.values->enable_push != 0)) {
                    co_return Result<ClientResponse>{make_error_code(std::errc::protocol_error), {}};
                }
                if (const auto ec = co_await write_frame_progress_error(stream, h2::H2FrameType::Settings,
                                                                        h2::H2_FLAG_ACK, 0, {}, write_progress)) {
                    co_return Result<ClientResponse>{ec, {}};
                }
            }
            break;
        case h2::H2FrameType::Ping:
            if ((f.header.flags & h2::H2_FLAG_ACK) == 0) {
                if (const auto ec = co_await write_frame_progress_error(stream, h2::H2FrameType::Ping, h2::H2_FLAG_ACK,
                                                                        0, f.payload, write_progress)) {
                    co_return Result<ClientResponse>{ec, {}};
                }
            }
            break;
        case h2::H2FrameType::WindowUpdate:
            break;
        case h2::H2FrameType::Headers:
        case h2::H2FrameType::Continuation:
        case h2::H2FrameType::Data:
        case h2::H2FrameType::RstStream:
        case h2::H2FrameType::Goaway: {
            auto outcome = co_await handle_h2_response_frame(stream, reader, response, f.header, f.payload);
            if (outcome) {
                co_return std::move(*outcome);
            }
            break;
        }
        case h2::H2FrameType::Priority:
            break;
        case h2::H2FrameType::PushPromise:
            co_return Result<ClientResponse>{make_error_code(std::errc::protocol_error), {}};
        default:
            break;
        }
    }
}

// A peer may advertise a larger SETTINGS_MAX_FRAME_SIZE, but 16384 is the
// default every peer must accept before its SETTINGS arrive.
inline constexpr std::size_t h2_default_max_frame_payload = 16384;

// Splits a header block into HEADERS + CONTINUATION frames, none larger than
// the default frame size. END_STREAM belongs to the first frame only, because a
// CONTINUATION cannot carry it.
template <ByteStream Stream>
capy::task<Error> write_header_block_progress_error(Stream &stream, std::string_view block, std::uint32_t id,
                                                    bool end_stream, std::chrono::milliseconds progress,
                                                    Deadline absolute = {}, std::stop_source *cancel_source = nullptr) {
    std::size_t offset = 0;
    bool first = true;
    do {
        const std::size_t chunk = std::min(h2_default_max_frame_payload, block.size() - offset);
        std::uint8_t flags = 0;
        if (first && end_stream) {
            flags |= h2::H2_FLAG_END_STREAM;
        }
        if (offset + chunk == block.size()) {
            flags |= h2::H2_FLAG_END_HEADERS;
        }
        const auto type = first ? h2::H2FrameType::Headers : h2::H2FrameType::Continuation;
        if (const auto ec = co_await write_frame_progress_error(stream, type, flags, id, block.substr(offset, chunk),
                                                                progress, absolute, cancel_source)) {
            co_return ec;
        }
        first = false;
        offset += chunk;
    } while (offset < block.size());
    co_return Error{};
}

template <ByteStream Stream>
capy::task<bool> write_header_block_progress(Stream &stream, std::string_view block, std::uint32_t id, bool end_stream,
                                             std::chrono::milliseconds progress, Deadline absolute = {},
                                             std::stop_source *cancel_source = nullptr) {
    co_return !static_cast<bool>(
        co_await write_header_block_progress_error(stream, block, id, end_stream, progress, absolute, cancel_source));
}

template <ByteStream Stream>
capy::task<Error> write_header_block_error(Stream &stream, std::string_view block, std::uint32_t id, bool end_stream) {
    co_return co_await write_header_block_progress_error(stream, block, id, end_stream, std::chrono::milliseconds{0});
}

template <ByteStream Stream>
capy::task<bool> write_header_block(Stream &stream, std::string_view block, std::uint32_t id, bool end_stream) {
    co_return !static_cast<bool>(co_await write_header_block_error(stream, block, id, end_stream));
}

template <ByteStream Stream>
capy::task<Result<ClientResponse>> h2_exchange(Stream &stream, Method method, const ParsedUrl &url, Headers headers,
                                               const std::string &body, const ClientConfig &config,
                                               const RequestOptions &options = {},
                                               std::shared_ptr<ClientObservation> observation = nullptr) {
    if (const auto ec = co_await write_all_progress_error(stream, h2::kH2ClientPreface, config.write_byte_timeout)) {
        if (observation) {
            observation->note_wrote_request(ec);
        }
        co_return Result<ClientResponse>{ec, {}};
    }
    if (const auto ec = co_await write_frame_progress_error(stream, h2::H2FrameType::Settings, 0, 0,
                                                            h2_client_settings(), config.write_byte_timeout)) {
        if (observation) {
            observation->note_wrote_request(ec);
        }
        co_return Result<ClientResponse>{ec, {}};
    }

    const auto authority = h2_request_authority(headers, url.authority);
    if (!authority.has_value()) {
        co_return Result<ClientResponse>{make_error_code(std::errc::invalid_argument), {}};
    }
    std::string block;
    h2::hpack_append_literal(block, ":method",
                             options.method_token.empty() ? std::string{to_string(method)} : options.method_token);
    h2::hpack_append_literal(block, ":path", url.path_query);
    h2::hpack_append_literal(block, ":scheme", url.tls ? "https" : "http");
    h2::hpack_append_literal(block, ":authority", *authority);
    for (const auto &header : headers.fields()) {
        if (is_hop_by_hop_field(header.first) || header.first == field::host || header.first == field::content_length) {
            continue;
        }
        // HPACK cannot split a field, but an invalid name/value is still a
        // request the peer would reject; refuse it here instead of emitting it.
        if (!is_http_token(header.first) || contains_invalid_field_value(header.second)) {
            co_return Result<ClientResponse>{make_error_code(std::errc::invalid_argument), {}};
        }
        h2::hpack_append_literal(block, header.first, header.second);
    }
    if (!body.empty()) {
        h2::hpack_append_literal(block, field::content_length, std::to_string(body.size()));
    }
    if (const auto ec =
            co_await write_header_block_progress_error(stream, block, 1, body.empty(), config.write_byte_timeout)) {
        if (observation) {
            observation->note_wrote_request(ec);
        }
        co_return Result<ClientResponse>{ec, {}};
    }
    if (observation) {
        observation->note_wrote_headers();
        if (body.empty()) {
            observation->note_wrote_request(Error{});
        }
    }

    // Send the body within the peer's flow-control windows, reading the frames
    // that grant more credit. A body larger than the initial 65535-byte window
    // must not be pushed out in one burst: the peer would answer with
    // FLOW_CONTROL_ERROR.
    const auto head_budget = (options.head_timeout_set || options.head_timeout.count() > 0)
                                 ? options.head_timeout
                                 : config.response_header_timeout;
    const auto frame_progress = options.idle_timeout.count() > 0 ? options.idle_timeout : config.write_byte_timeout;
    H2FrameReader<Stream> reader(stream, {}, std::chrono::milliseconds{0}, frame_progress);
    H2ResponseReader response(config.max_header_bytes, effective_max_body_bytes(config, options), method);
    constexpr std::int64_t kDefaultWindow = 65535;
    constexpr std::int64_t kMaxWindow = 0x7fffffff;
    std::int64_t conn_window = kDefaultWindow;
    std::int64_t stream_window = kDefaultWindow;
    std::int64_t peer_initial_window = kDefaultWindow;
    std::uint32_t peer_max_frame = h2_default_max_frame_payload;
    std::size_t offset = 0;
    bool body_sent = body.empty();
    bool upload_aborted = false;
    bool head_timer_started = false;
    bool first_frame = true;
    for (;;) {
        while (!body_sent && !upload_aborted) {
            const auto allowed = std::min({conn_window, stream_window, static_cast<std::int64_t>(peer_max_frame)});
            if (allowed <= 0) {
                break;
            }
            const std::size_t chunk = std::min<std::size_t>(static_cast<std::size_t>(allowed), body.size() - offset);
            const bool last = offset + chunk == body.size();
            auto [write_ec, written] = co_await io_with_timeout(
                write_frame_result(stream, h2::H2FrameType::Data, last ? h2::H2_FLAG_END_STREAM : 0, 1,
                                   std::string_view{body}.substr(offset, chunk)),
                frame_progress);
            if (write_ec) {
                if (observation) {
                    observation->note_wrote_request(write_ec);
                }
                co_return Result<ClientResponse>{write_ec, {}};
            }
            if (!written) {
                if (observation) {
                    observation->note_wrote_request(make_error_code(std::errc::broken_pipe));
                }
                co_return Result<ClientResponse>{make_error_code(std::errc::broken_pipe), {}};
            }
            conn_window -= static_cast<std::int64_t>(chunk);
            stream_window -= static_cast<std::int64_t>(chunk);
            offset += chunk;
            if (last) {
                body_sent = true;
                if (observation) {
                    observation->note_wrote_request(Error{});
                }
            }
        }
        if (body_sent && !head_timer_started) {
            // Go starts ResponseHeaderTimeout once the request body is written.
            reader.start_head_timeout(head_budget);
            head_timer_started = true;
        }
        // A complete early response ends the exchange; keep uploading only the
        // bytes already granted by the current windows.
        if (response.complete()) {
            co_return Result<ClientResponse>{Error{}, response.take()};
        }

        auto [frame_ec, f] = co_await read_h2_frame(reader, response);
        if (frame_ec) {
            co_return Result<ClientResponse>{frame_ec, {}};
        }
        if (observation) {
            observation->note_got_first_response_byte();
        }
        const auto frame_type = static_cast<h2::H2FrameType>(f.header.type);
        if (first_frame) {
            first_frame = false;
            if (frame_type != h2::H2FrameType::Settings || (f.header.flags & h2::H2_FLAG_ACK) != 0) {
                co_return Result<ClientResponse>{make_error_code(std::errc::protocol_error), {}};
            }
        }
        switch (frame_type) {
        case h2::H2FrameType::Settings:
            if ((f.header.flags & h2::H2_FLAG_ACK) == 0) {
                if (const auto ec = co_await write_frame_progress_error(
                        stream, h2::H2FrameType::Settings, h2::H2_FLAG_ACK, 0, {}, config.write_byte_timeout)) {
                    co_return Result<ClientResponse>{ec, {}};
                }
                const auto settings = h2::parse_settings(f.payload);
                if (!settings) {
                    co_return Result<ClientResponse>{make_error_code(std::errc::protocol_error), {}};
                }
                if (settings->enable_push.has_value() && *settings->enable_push != 0) {
                    co_return Result<ClientResponse>{make_error_code(std::errc::protocol_error), {}};
                }
                if (settings->initial_window_size) {
                    const std::uint32_t value = *settings->initial_window_size;
                    if (value > kMaxWindow) {
                        co_return Result<ClientResponse>{make_error_code(std::errc::protocol_error), {}};
                    }
                    stream_window += static_cast<std::int64_t>(value) - peer_initial_window;
                    peer_initial_window = value;
                    if (stream_window > kMaxWindow) {
                        co_return Result<ClientResponse>{make_error_code(std::errc::protocol_error), {}};
                    }
                }
                if (settings->max_frame_size) {
                    const std::uint32_t value = *settings->max_frame_size;
                    if (value < h2_default_max_frame_payload || value > h2_max_frame_size_setting) {
                        co_return Result<ClientResponse>{make_error_code(std::errc::protocol_error), {}};
                    }
                    peer_max_frame = value;
                }
            }
            break;
        case h2::H2FrameType::Ping:
            if ((f.header.flags & h2::H2_FLAG_ACK) == 0) {
                if (const auto ec = co_await write_frame_progress_error(stream, h2::H2FrameType::Ping, h2::H2_FLAG_ACK,
                                                                        0, f.payload, config.write_byte_timeout)) {
                    co_return Result<ClientResponse>{ec, {}};
                }
            }
            break;
        case h2::H2FrameType::WindowUpdate: {
            if (f.header.length != 4) {
                co_return Result<ClientResponse>{make_error_code(std::errc::protocol_error), {}};
            }
            const std::uint32_t increment = h2::read_u32(f.payload, 0) & 0x7fffffffu;
            if (increment == 0) {
                co_return Result<ClientResponse>{make_error_code(std::errc::protocol_error), {}};
            }
            if (f.header.stream_id == 0) {
                conn_window += increment;
                if (conn_window > kMaxWindow) {
                    co_return Result<ClientResponse>{make_error_code(std::errc::protocol_error), {}};
                }
            } else if (f.header.stream_id == 1) {
                stream_window += increment;
                if (stream_window > kMaxWindow) {
                    co_return Result<ClientResponse>{make_error_code(std::errc::protocol_error), {}};
                }
            }
            break;
        }
        case h2::H2FrameType::Headers:
        case h2::H2FrameType::Continuation:
        case h2::H2FrameType::Data:
        case h2::H2FrameType::RstStream:
        case h2::H2FrameType::Goaway: {
            auto outcome = co_await handle_h2_response_frame(stream, reader, response, f.header, f.payload);
            if (outcome) {
                // Only a normally completed early response leaves the request
                // side open for us to reset. Error outcomes (RST_STREAM, GOAWAY,
                // protocol errors) already closed the stream; sending another
                // RST_STREAM would violate RFC 9113 §5.1.
                if (!body_sent && response.complete() && response.status() >= 300) {
                    // Go stops uploading on an early non-2xx response and
                    // resets the unread request side with NO_ERROR.
                    std::string rst;
                    h2::append_u32(rst, h2::H2_NO_ERROR);
                    auto [rst_ec, rst_written] = co_await io_with_timeout(
                        write_frame_result(stream, h2::H2FrameType::RstStream, 0, 1, rst), frame_progress);
                    (void)rst_ec;
                    (void)rst_written;
                }
                co_return std::move(*outcome);
            }
            break;
        }
        case h2::H2FrameType::Priority:
            break;
        case h2::H2FrameType::PushPromise:
            co_return Result<ClientResponse>{make_error_code(std::errc::protocol_error), {}};
        default:
            break;
        }
        if (response.headers_done() && response.status() >= 300) {
            upload_aborted = true;
        }
    }
}

// Maps an RST_STREAM error code to the client taxonomy. Shared by the
// streaming transport and the buffered session so a reset is not always
// reported as connection_reset.
inline Error h2_rst_stream_error(std::string_view payload) {
    if (payload.size() != 4) {
        return make_error_code(std::errc::protocol_error);
    }
    switch (h2::read_u32(payload, 0)) {
    case h2::H2_REFUSED_STREAM:
        return make_error_code(std::errc::connection_refused);
    case h2::H2_CANCEL:
        return make_error_code(std::errc::operation_canceled);
    case h2::H2_PROTOCOL_ERROR:
    case h2::H2_FLOW_CONTROL_ERROR:
    case h2::H2_STREAM_CLOSED:
    case h2::H2_FRAME_SIZE_ERROR:
    case h2::H2_COMPRESSION_ERROR:
        return make_error_code(std::errc::protocol_error);
    case h2::H2_ENHANCE_YOUR_CALM:
        return make_error_code(std::errc::resource_unavailable_try_again);
    default:
        return make_error_code(std::errc::connection_reset);
    }
}

// Dedicated-connection streaming transport (used by keep_alive=false and by
// the unit tests that script a single h2 connection). Defined after
// H2SessionStreamTransport and implemented over the same session state machine
// so there is only one HTTP/2 client stream implementation.
class H2StreamTransport;

// RFC 9113 §3.2 h2c Upgrade: send the request as HTTP/1.1 with `Upgrade: h2c`
// and `HTTP2-Settings`, then either read the ordinary HTTP/1.1 answer (the peer
// ignored Upgrade) or, after 101, continue with the original request as
// HTTP/2 stream 1. No HEADERS frame is sent for stream 1.
template <ByteStream Stream>
capy::task<Result<ClientResponse>> h2c_upgrade_exchange(Stream &stream, Method method, const ParsedUrl &url,
                                                        Headers headers, const std::string &body,
                                                        const ClientConfig &config, const RequestOptions &options = {},
                                                        std::shared_ptr<ClientObservation> observation = nullptr) {
    const auto authority = h2_request_authority(headers, url.authority);
    if (!authority.has_value()) {
        co_return Result<ClientResponse>{make_error_code(std::errc::invalid_argument), {}};
    }
    std::string request;
    request.reserve(320);
    request += options.method_token.empty() ? std::string{to_string(method)} : options.method_token;
    request.push_back(' ');
    request += url.path_query;
    request += " HTTP/1.1\r\nhost: ";
    request += *authority;
    request += "\r\n";
    const auto skip = [](std::string_view name) {
        return is_hop_by_hop_field(name) || name == field::host || name == field::content_length ||
               name == field::transfer_encoding || name == field::http2_settings || name == field::connection ||
               name == field::upgrade;
    };
    if (!append_serialized_headers(request, headers, skip)) {
        co_return Result<ClientResponse>{make_error_code(std::errc::invalid_argument), {}};
    }
    if (!body.empty() || method == Method::Post || method == Method::Put || method == Method::Patch) {
        request += "content-length: ";
        request += std::to_string(body.size());
        request += "\r\n";
    }
    request += "connection: Upgrade, HTTP2-Settings\r\nupgrade: h2c\r\nhttp2-settings: ";
    request += base64_url_encode(detail::h2_client_settings());
    request += "\r\n\r\n";
    if (const auto ec = co_await write_all_progress_error(stream, request, config.write_byte_timeout)) {
        if (observation) {
            observation->note_wrote_request(ec);
        }
        co_return Result<ClientResponse>{ec, {}};
    }
    if (observation) {
        observation->note_wrote_headers();
    }
    if (!body.empty()) {
        if (const auto ec = co_await write_all_progress_error(stream, body, config.write_byte_timeout)) {
            if (observation) {
                observation->note_wrote_request(ec);
            }
            co_return Result<ClientResponse>{ec, {}};
        }
    }
    if (observation) {
        observation->note_wrote_request(Error{});
    }

    const auto head_budget = (options.head_timeout_set || options.head_timeout.count() > 0)
                                 ? options.head_timeout
                                 : config.response_header_timeout;
    h1::H1ResponseParser parser{true};
    const H1HeadReadOptions head_options{.max_header_bytes = config.max_header_bytes,
                                         .head_timeout = head_budget,
                                         .skip_informational = true,
                                         .reset_on_read_error = true};
    if (const auto head_ec = co_await read_h1_response_head(stream, parser, head_options)) {
        co_return Result<ClientResponse>{head_ec, {}};
    }
    if (observation) {
        observation->note_got_first_response_byte();
    }

    std::string initial(parser.remainder());
    const std::size_t max_body_bytes = effective_max_body_bytes(config, options);
    if (parser.head().status != status::switching_protocols) {
        co_return co_await detail::finish_h1_response(stream, parser.head(), std::move(initial), method, max_body_bytes,
                                                      config.max_header_bytes, options.idle_timeout);
    }
    bool upgrade_h2c = false;
    parser.head().headers.for_each(
        field::upgrade, [&upgrade_h2c](std::string_view value) { upgrade_h2c = value_has_token(value, "h2c"); });
    if (!upgrade_h2c || parser.head().version != Version::Http11 ||
        !header_has_token(parser.head().headers, field::connection, field::upgrade)) {
        co_return Result<ClientResponse>{make_error_code(std::errc::protocol_error), {}};
    }

    if (const auto ec = co_await write_all_progress_error(stream, h2::kH2ClientPreface, config.write_byte_timeout)) {
        co_return Result<ClientResponse>{ec, {}};
    }
    if (const auto ec = co_await write_frame_progress_error(stream, h2::H2FrameType::Settings, 0, 0,
                                                            h2_client_settings(), config.write_byte_timeout)) {
        co_return Result<ClientResponse>{ec, {}};
    }
    H2FrameReader<Stream> reader(stream, std::move(initial), head_budget, options.idle_timeout);
    co_return co_await read_h2_stream1(stream, reader, config.max_header_bytes, max_body_bytes, method,
                                       std::move(observation), config.write_byte_timeout);
}

} // namespace simple_http::detail

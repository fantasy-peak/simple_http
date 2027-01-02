#pragma once

// CompressingSink: a ResponseSink decorator installed by middleware::compress.
// It sits between Response and the engine's framing sink, so it sees the whole
// response regardless of protocol.
//
// Two body shapes:
//   * a fixed-length response is buffered until finish_body(), which keeps the
//     "did compression actually help" check possible before any header goes
//     out (min_bytes and the incompressible pass-through);
//   * an unknown-length response (begin/write/finish) is compressed as it
//     streams, because its length is only known at the end.

#include <algorithm>
#include <cstddef>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include "simple_http/core/async_types.h"
#include "simple_http/core/http_field.h"
#include "simple_http/core/http_status.h"
#include "simple_http/encoding/compression.h"
#include "simple_http/encoding/content_encoding.h"
#include "simple_http/http/response.h"
#include "simple_http/proto/headers.h"

namespace simple_http {

class CompressingSink final : public ResponseSink {
  public:
    using ResponseSink::finish_body;
    using ResponseSink::send_head;

    CompressingSink(ResponseSink &inner, CompressionConfig config, std::string encoding, bool require_encoding = false)
        : m_inner(inner), m_config(std::move(config)), m_encoding(std::move(encoding)),
          m_require_encoding(require_encoding) {}

    [[nodiscard]] static bool response_eligible(int status_code, const Headers &headers,
                                                const CompressionConfig &config) {
        if (status_code == status::no_content || status_code == status::not_modified ||
            status_code == status::partial_content) {
            return false;
        }
        if (headers.contains(field::content_encoding) || headers.contains(field::content_range)) {
            return false;
        }
        if (config.respect_no_transform) {
            if (headers.any_value(field::cache_control,
                                  [](std::string_view value) { return value_has_token(value, "no-transform"); })) {
                return false;
            }
        }
        const auto content_type = headers.get(field::content_type);
        return content_type.has_value() && is_compressible_type(*content_type, config);
    }

    static void add_vary_header(Headers &headers) { merge_vary(headers); }

    capy::task<Error> send_head(int status, Headers headers, std::optional<std::size_t> content_length, bool bodyless,
                                const Headers &trailers) override {
        if (bodyless) {
            // A HEAD response has no body to decide on, but when GET would
            // stream-compress by known length (or has no length at all) the
            // headers do not depend on the body. Match that decision; the
            // buffered case is handled by head_representation_body_limit()
            // and the one-shot send_head_and_body() path.
            bool streamed_compress = false;
            if (eligible(status, headers)) {
                if (!content_length.has_value()) {
                    streamed_compress = m_config.compress_streamed || m_require_encoding;
                } else if (m_require_encoding && *content_length == 0 &&
                           !(m_config.max_buffer_bytes != 0 && *content_length > m_config.max_buffer_bytes)) {
                    // GET's buffered path compresses an empty required-encoding
                    // body; compute the same compressed empty stream length for
                    // HEAD so Content-Encoding/Content-Length match GET.
                    if (auto encoder = make_encoder(m_encoding, m_config)) {
                        std::string packed = encoder->write({});
                        packed += encoder->finish();
                        if (encoder->ok()) {
                            m_mode = Mode::Passthrough;
                            decorate(headers);
                            co_return co_await m_inner.send_head(status, std::move(headers), packed.size(), bodyless,
                                                                 trailers);
                        }
                    }
                    streamed_compress = false;
                } else {
                    streamed_compress =
                        (m_config.max_buffer_bytes != 0 && *content_length > m_config.max_buffer_bytes) &&
                        (*content_length >= m_config.min_bytes || m_require_encoding) &&
                        (m_config.compress_streamed || m_require_encoding);
                    if (!streamed_compress && *content_length > 0) {
                        // GET's buffered path would compress this body; without
                        // the body we cannot know the packed length, so advertise
                        // the coding and drop the misleading identity length.
                        // compress_streamed only gates streaming; GET's buffered
                        // send() path compresses regardless, so HEAD must too.
                        const bool buffered_compress =
                            (*content_length >= m_config.min_bytes || m_require_encoding) &&
                            (m_config.max_buffer_bytes == 0 || *content_length <= m_config.max_buffer_bytes);
                        if (buffered_compress) {
                            if (auto encoder = make_encoder(m_encoding, m_config)) {
                                m_mode = Mode::Passthrough;
                                decorate(headers);
                                headers.erase(field::content_length);
                                co_return co_await m_inner.send_head(status, std::move(headers), std::nullopt, bodyless,
                                                                     trailers);
                            }
                        }
                    }
                }
            }
            m_mode = Mode::Passthrough;
            if (streamed_compress && make_encoder(m_encoding, m_config) != nullptr) {
                // The encoder is only a capability probe here: HEAD has no body
                // to stream, and the framing sink drops any later writes.

                decorate(headers);
                headers.erase(field::content_length);
                co_return co_await m_inner.send_head(status, std::move(headers), std::nullopt, bodyless, trailers);
            }
            maybe_vary(headers, status);
            co_return co_await m_inner.send_head(status, std::move(headers), content_length, bodyless, trailers);
        }

        if (!content_length.has_value()) {
            if ((m_config.compress_streamed || m_require_encoding) && eligible(status, headers)) {
                if (auto encoder = make_encoder(m_encoding, m_config)) {
                    m_encoder = std::move(encoder);
                    m_mode = Mode::Compressing;
                    decorate(headers);
                    headers.erase(field::content_length);
                    co_return co_await m_inner.send_head(status, std::move(headers), std::nullopt, bodyless, trailers);
                }
            }
            m_mode = Mode::Passthrough;
            maybe_vary(headers, status);
            co_return co_await m_inner.send_head(status, std::move(headers), content_length, bodyless, trailers);
        }

        if ((*content_length < m_config.min_bytes && !m_require_encoding) || !eligible(status, headers)) {
            m_mode = Mode::Passthrough;
            maybe_vary(headers, status);
            co_return co_await m_inner.send_head(status, std::move(headers), content_length, bodyless, trailers);
        }

        // A large known-length body (e.g. a streamed file) is not buffered
        // whole; stream it compressed, or pass it through when streaming
        // compression is disabled.
        if (m_config.max_buffer_bytes != 0 && *content_length > m_config.max_buffer_bytes) {
            if (m_config.compress_streamed || m_require_encoding) {
                if (auto encoder = make_encoder(m_encoding, m_config)) {
                    m_encoder = std::move(encoder);
                    m_mode = Mode::Compressing;
                    decorate(headers);
                    headers.erase(field::content_length);
                    co_return co_await m_inner.send_head(status, std::move(headers), std::nullopt, bodyless, trailers);
                }
            }
            m_mode = Mode::Passthrough;
            maybe_vary(headers, status);
            co_return co_await m_inner.send_head(status, std::move(headers), content_length, bodyless, trailers);
        }

        // Buffered: the header is held back until finish_body() so an
        // incompressible body can still go out untouched.
        m_mode = Mode::Buffering;
        m_status = status;
        m_headers = std::move(headers);
        m_content_length = content_length;
        m_bodyless = bodyless;
        m_trailers = trailers;
        co_return Error{};
    }

    // HEAD: the body is never written, but the response head must describe
    // what GET would send. Run the same compression decision and hand the inner
    // sink the exact bytes a GET would write (the engine discards them because
    // the head is bodyless), so Content-Length, Content-Encoding and any
    // body-derived validator match GET.
    capy::task<Error> send_head_and_body(int status, Headers headers, std::optional<std::size_t> content_length,
                                         bool bodyless, const Headers &trailers, std::string body) override {
        if (!bodyless || !m_inner.head_request() || !content_length.has_value() || body.empty()) {
            co_return co_await ResponseSink::send_head_and_body(status, std::move(headers), content_length, bodyless,
                                                                trailers, std::move(body));
        }

        const std::size_t length = *content_length;
        if (body.size() != length) {
            m_inner.close_after();
            co_return make_error_code(std::errc::message_size);
        }
        const bool streamed = m_config.max_buffer_bytes != 0 && length > m_config.max_buffer_bytes;
        if (!eligible(status, headers) || (streamed ? (!m_config.compress_streamed && !m_require_encoding)
                                                    : (length < m_config.min_bytes && !m_require_encoding))) {
            maybe_vary(headers, status);
            co_return co_await m_inner.send_head_and_body(status, std::move(headers), content_length, true, trailers,
                                                          std::move(body));
        }
        if (auto encoder = make_encoder(m_encoding, m_config)) {
            std::string packed = encoder->write(body);
            packed += encoder->finish();
            if (encoder->ok() && (streamed || packed.size() < body.size() || m_require_encoding)) {
                decorate(headers);
                if (streamed) {
                    headers.erase(field::content_length); // GET's streaming path sends none
                    co_return co_await m_inner.send_head_and_body(status, std::move(headers), std::nullopt, true,
                                                                  trailers, std::move(packed));
                }
                const std::size_t packed_size = packed.size();
                co_return co_await m_inner.send_head_and_body(status, std::move(headers), packed_size, true, trailers,
                                                              std::move(packed));
            }
        }
        maybe_vary(headers, status);
        co_return co_await m_inner.send_head_and_body(status, std::move(headers), content_length, true, trailers,
                                                      std::move(body));
    }

    capy::task<Error> write_body(std::string_view data) override {
        switch (m_mode) {
        case Mode::Passthrough:
            if (data.empty()) {
                co_return Error{}; // h1 would treat an empty chunk as the terminator
            }
            co_return co_await m_inner.write_body(data);
        case Mode::Compressing: {
            std::string out = m_encoder->write(data);
            // An empty string can mean "buffering", but a failed codec also
            // returns empty. Either way, do not end the response normally with a
            // truncated Content-Encoding stream.
            if (!m_encoder->ok()) {
                co_return make_error_code(std::errc::io_error);
            }
            if (out.empty()) {
                co_return Error{}; // codec is buffering, not finished
            }
            co_return co_await m_inner.write_body(out);
        }
        case Mode::Buffering: {
            const std::size_t limit = m_content_length.has_value() && (m_config.max_buffer_bytes == 0 ||
                                                                       *m_content_length <= m_config.max_buffer_bytes)
                                          ? *m_content_length
                                          : m_config.max_buffer_bytes;
            if ((m_content_length.has_value() &&
                 (m_buffer.size() > *m_content_length || data.size() > *m_content_length - m_buffer.size())) ||
                (limit != 0 && (m_buffer.size() > limit || data.size() > limit - m_buffer.size()))) {
                m_inner.close_after();
                co_return make_error_code(std::errc::message_size);
            }
            m_buffer.append(data);
            co_return Error{};
        }
        }
        co_return Error{};
    }

    capy::task<Error> finish_body(std::string_view last, Headers trailers) override {
        switch (m_mode) {
        case Mode::Passthrough:
            co_return co_await m_inner.finish_body(last, std::move(trailers));
        case Mode::Compressing: {
            std::string out = m_encoder->write(last);
            if (!m_encoder->ok()) {
                co_return make_error_code(std::errc::io_error);
            }
            out += m_encoder->finish();
            if (!m_encoder->ok()) {
                co_return make_error_code(std::errc::io_error);
            }
            // Even an empty tail must reach the sink: HTTP/1.x needs it to
            // write the chunked terminator, HTTP/2 to mark the stream end.
            const auto ec = co_await m_inner.finish_body(out, std::move(trailers));
            if (!ec) {
                m_mode = Mode::Passthrough;
            }
            co_return ec;
        }
        case Mode::Buffering: {
            const auto ec = co_await finish_buffered(last, std::move(trailers));
            if (!ec) {
                m_mode = Mode::Passthrough;
                m_buffer.clear();
            }
            co_return ec;
        }
        }
        co_return Error{};
    }

    capy::task<Error> flush() override {
        if (m_mode == Mode::Buffering) {
            // A fixed-length response has not emitted its head yet. Flush the
            // held representation without ending the message: streaming
            // compression continues in Compressing, identity passthrough keeps
            // the declared length and continues in Passthrough.
            if (m_config.compress_streamed || m_require_encoding) {
                if (auto encoder = make_encoder(m_encoding, m_config)) {
                    m_encoder = std::move(encoder);
                    m_mode = Mode::Compressing;
                    decorate(m_headers);
                    m_headers.erase(field::content_length);
                    if (auto ec = co_await m_inner.send_head(m_status, std::move(m_headers), std::nullopt, m_bodyless,
                                                             m_trailers)) {
                        co_return ec;
                    }
                    std::string buffered = std::move(m_buffer);
                    m_buffer.clear();
                    std::string out = m_encoder->write(buffered);
                    if (!m_encoder->ok()) {
                        co_return make_error_code(std::errc::io_error);
                    }
                    out += m_encoder->flush();
                    if (!m_encoder->ok()) {
                        co_return make_error_code(std::errc::io_error);
                    }
                    if (!out.empty()) {
                        if (auto ec = co_await m_inner.write_body(out)) {
                            co_return ec;
                        }
                    }
                    co_return co_await m_inner.flush();
                }
            }
            m_mode = Mode::Passthrough;
            if (m_config.vary) {
                merge_vary(m_headers);
            }
            if (auto ec = co_await m_inner.send_head(m_status, std::move(m_headers), m_content_length, m_bodyless,
                                                     m_trailers)) {
                co_return ec;
            }
            std::string buffered = std::move(m_buffer);
            m_buffer.clear();
            if (!buffered.empty()) {
                if (auto ec = co_await m_inner.write_body(buffered)) {
                    co_return ec;
                }
            }
            co_return co_await m_inner.flush();
        }
        if (m_mode == Mode::Compressing && m_encoder) {
            if (!m_encoder->ok()) {
                co_return make_error_code(std::errc::io_error);
            }
            std::string out = m_encoder->flush();
            if (!m_encoder->ok()) {
                co_return make_error_code(std::errc::io_error);
            }
            if (!out.empty()) {
                if (auto ec = co_await m_inner.write_body(out)) {
                    co_return ec;
                }
            }
            co_return co_await m_inner.flush();
        }
        co_return co_await m_inner.flush();
    }

    [[nodiscard]] bool supports_trailers() const noexcept override { return m_inner.supports_trailers(); }
    [[nodiscard]] bool head_request() const noexcept override { return m_inner.head_request(); }
    [[nodiscard]] std::optional<std::size_t> head_representation_body_limit() const noexcept override {
        auto inner = m_inner.head_representation_body_limit();
        constexpr std::size_t kMaxHeadRepresentationBytes = 1024 * 1024;
        const std::size_t configured =
            m_config.max_buffer_bytes == 0 ? kMaxHeadRepresentationBytes : m_config.max_buffer_bytes;
        const std::size_t own = std::min(configured, kMaxHeadRepresentationBytes);
        if (!inner.has_value() || *inner < own) {
            return own;
        }
        return inner;
    }
    [[nodiscard]] bool keep_alive() const noexcept override { return m_inner.keep_alive(); }
    void close_after() noexcept override { m_inner.close_after(); }
    capy::task<Error> abort() override {
        m_buffer.clear();
        m_mode = Mode::Passthrough;
        co_return co_await m_inner.abort();
    }
    capy::task<Error> send_informational(int status, Headers headers) override {
        co_return co_await m_inner.send_informational(status, std::move(headers));
    }
    [[nodiscard]] UpgradeCapability *upgrade_capability() noexcept override { return m_inner.upgrade_capability(); }
    Error set_read_deadline(Deadline deadline) override { return m_inner.set_read_deadline(deadline); }
    Error set_write_deadline(Deadline deadline) override { return m_inner.set_write_deadline(deadline); }

  private:
    enum class Mode { Passthrough, Buffering, Compressing };

    bool eligible(int status_code, const Headers &headers) const {
        return response_eligible(status_code, headers, m_config);
    }

    // Identity passthrough still depends on Accept-Encoding whenever the
    // response could have been compressed.
    void maybe_vary(Headers &headers, int status_code) const {
        if (m_config.vary && eligible(status_code, headers)) {
            merge_vary(headers);
        }
    }

    capy::task<Error> finish_buffered(std::string_view last, Headers trailers) {
        {
            const std::size_t limit = m_content_length.has_value() && (m_config.max_buffer_bytes == 0 ||
                                                                       *m_content_length <= m_config.max_buffer_bytes)
                                          ? *m_content_length
                                          : m_config.max_buffer_bytes;
            if ((m_content_length.has_value() &&
                 (m_buffer.size() > *m_content_length || last.size() > *m_content_length - m_buffer.size())) ||
                (limit != 0 && (m_buffer.size() > limit || last.size() > limit - m_buffer.size()))) {
                m_buffer.clear();
                m_inner.close_after();
                co_return make_error_code(std::errc::message_size);
            }
        }
        m_buffer.append(last);
        if (m_content_length.has_value() && m_buffer.size() != *m_content_length) {
            m_buffer.clear();
            m_inner.close_after();
            co_return make_error_code(std::errc::message_size);
        }
        if (m_buffer.size() >= m_config.min_bytes || m_require_encoding) {
            if (auto encoder = make_encoder(m_encoding, m_config)) {
                std::string packed = encoder->write(m_buffer);
                packed += encoder->finish();
                if (encoder->ok() && (packed.size() < m_buffer.size() || m_require_encoding)) {
                    decorate(m_headers);
                    if (auto ec = co_await m_inner.send_head(m_status, std::move(m_headers), packed.size(), false,
                                                             m_trailers)) {
                        co_return ec;
                    }
                    if (!packed.empty()) {
                        if (auto ec = co_await m_inner.write_body(packed)) {
                            co_return ec;
                        }
                    }
                    co_return co_await m_inner.finish_body({}, std::move(trailers));
                }
            }
        }

        if (m_config.vary) {
            merge_vary(m_headers);
        }
        if (auto ec =
                co_await m_inner.send_head(m_status, std::move(m_headers), m_content_length, m_bodyless, m_trailers)) {
            co_return ec;
        }
        if (!m_buffer.empty()) {
            if (auto ec = co_await m_inner.write_body(m_buffer)) {
                co_return ec;
            }
        }
        co_return co_await m_inner.finish_body({}, std::move(trailers));
    }

    void decorate(Headers &headers) const {
        headers.add_lower(std::string{field::content_encoding}, m_encoding);
        if (m_config.vary) {
            merge_vary(headers);
        }
        if (m_config.weaken_etag) {
            weaken_etag(headers);
        }
    }

    // Vary is list-valued and may be split over several fields; merge into one
    // so a cache sees every dimension.
    static void merge_vary(Headers &headers) {
        bool seen = false;
        bool has_star = false;
        bool has_accept_encoding = false;
        std::string merged;
        headers.for_each(field::vary, [&](std::string_view value) {
            seen = true;
            if (value_has_token(value, "*")) {
                has_star = true;
            }
            if (value_has_token(value, "accept-encoding")) {
                has_accept_encoding = true;
            }
            if (!merged.empty()) {
                merged += ", ";
            }
            merged += value;
        });
        if (!seen) {
            headers.add_lower(std::string{field::vary}, "Accept-Encoding");
        } else if (!has_star && !has_accept_encoding) {
            merged += ", Accept-Encoding";
            headers.erase(field::vary);
            headers.add_lower(std::string{field::vary}, std::move(merged));
        }
    }

    // The compressed body is a different representation, so the strong
    // validator no longer identifies it.
    static void weaken_etag(Headers &headers) {
        const auto etag = headers.get(field::etag);
        if (!etag || etag->empty() || *etag == "*" || starts_with_ci(*etag, "W/")) {
            return;
        }
        std::string weak = "W/";
        weak += *etag;
        headers.erase(field::etag);
        headers.add_lower(std::string{field::etag}, std::move(weak));
    }

    ResponseSink &m_inner;
    CompressionConfig m_config;
    std::string m_encoding;
    bool m_require_encoding{false};
    Mode m_mode{Mode::Passthrough};

    // Buffering state (fixed-length response held until finish_body).
    int m_status{0};
    Headers m_headers;
    std::optional<std::size_t> m_content_length;
    bool m_bodyless{false};
    Headers m_trailers;
    std::string m_buffer;
    std::unique_ptr<ContentEncoder> m_encoder;
};

} // namespace simple_http

#pragma once

// Response-body ETag middleware, modelled on Fiber's middleware/etag: a strong
// validator by default, computed from length + CRC-32 of the bytes actually
// sent. Only known-length responses are buffered; streamed responses pass
// through without an ETag.

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "simple_http/core/http_field.h"
#include "simple_http/core/http_method.h"
#include "simple_http/core/http_status.h"
#include "simple_http/http/conditional.h"
#include "simple_http/http/handler_types.h"
#include "simple_http/http/header_util.h"
#include "simple_http/http/request.h"
#include "simple_http/http/response.h"

namespace simple_http {
namespace middleware {

struct EtagConfig {
    // Weak validators are cheaper to compare but cannot back If-Range.
    // Fiber's middleware defaults to strong; so does this one.
    bool weak{false};
    // Responses above this size pass through without an ETag. Streamed
    // responses (no Content-Length) are never buffered.
    std::size_t max_bytes{1024 * 1024};
};

namespace detail {

inline std::uint32_t crc32_ieee(std::string_view data) noexcept {
    static constexpr auto table = [] {
        std::array<std::uint32_t, 256> out{};
        for (std::uint32_t i = 0; i < 256; ++i) {
            std::uint32_t c = i;
            for (int bit = 0; bit < 8; ++bit) {
                c = (c & 1u) != 0 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            }
            out[i] = c;
        }
        return out;
    }();
    std::uint32_t crc = 0xFFFFFFFFu;
    for (const unsigned char byte : data) {
        crc = table[(crc ^ byte) & 0xFFu] ^ (crc >> 8);
    }
    return crc ^ 0xFFFFFFFFu;
}

class EtagSink final : public ResponseSink {
  public:
    using ResponseSink::finish_body;
    using ResponseSink::send_head;

    EtagSink(ResponseSink &inner, const Request &req, EtagConfig config) : m_inner(inner), m_config(config) {
        // Copy the field: handlers and middleware may mutate the request header
        // map while this sink is alive, invalidating a stored view. Repeated
        // field lines are combined per RFC 9110 §5.3.
        if (auto inm = simple_http::detail::combined_header_value(req.headers(), field::if_none_match)) {
            m_if_none_match.emplace(std::move(*inm));
        }
    }

    capy::task<Error> send_head(int status_code, Headers headers, std::optional<std::size_t> content_length,
                                bool bodyless) override {
        co_return co_await send_head(status_code, std::move(headers), content_length, bodyless, Headers{});
    }

    capy::task<Error> send_head(int status_code, Headers headers, std::optional<std::size_t> content_length,
                                bool bodyless, const Headers &trailers) override {
        const bool eligible = status_code == status::ok && !bodyless && content_length.has_value() &&
                              *content_length <= m_config.max_bytes && !headers.contains(field::etag);
        if (!eligible) {
            m_mode = Mode::passthrough;
            co_return co_await m_inner.send_head(status_code, std::move(headers), content_length, bodyless, trailers);
        }
        m_mode = Mode::buffering;
        m_status = status_code;
        m_headers = std::move(headers);
        m_length = content_length;
        m_trailers = trailers;
        co_return Error{};
    }

    // A bodyless one-shot response still hands the body to the sink (the
    // facade does this for HEAD). Hash it so HEAD advertises the validator a
    // GET would; the inner sink drops the payload because the head is bodyless.
    capy::task<Error> send_head_and_body(int status_code, Headers headers, std::optional<std::size_t> content_length,
                                         bool bodyless, const Headers &trailers, std::string body) override {
        if (!bodyless || !m_inner.head_request() || status_code != status::ok || body.empty() ||
            !content_length.has_value() || *content_length > m_config.max_bytes || body.size() > m_config.max_bytes ||
            headers.contains(field::etag)) {
            co_return co_await ResponseSink::send_head_and_body(status_code, std::move(headers), content_length,
                                                                bodyless, trailers, std::move(body));
        }
        if (body.size() != *content_length) {
            m_inner.close_after();
            co_return make_error_code(std::errc::message_size);
        }
        std::string value = "\"" + std::to_string(body.size()) + "-" + std::to_string(crc32_ieee(body)) + "\"";
        if (m_config.weak) {
            value.insert(0, "W/");
        }
        if (m_if_none_match.has_value() && etag_matches(*m_if_none_match, value)) {
            headers.erase(field::content_type);
            headers.erase(field::content_length);
            headers.erase(field::content_encoding);
            headers.erase(field::last_modified);
            headers.add_lower(std::string{field::etag}, value);
            m_mode = Mode::passthrough;
            co_return co_await m_inner.send_head(status::not_modified, std::move(headers), std::nullopt, true,
                                                 Headers{});
        }
        headers.add_lower(std::string{field::etag}, value);
        m_mode = Mode::passthrough;
        co_return co_await m_inner.send_head_and_body(status_code, std::move(headers), content_length, true, trailers,
                                                      std::move(body));
    }

    capy::task<Error> write_body(std::string_view data) override {
        if (m_mode == Mode::passthrough) {
            co_return co_await m_inner.write_body(data);
        }
        m_body.append(data);
        if (m_body.size() > m_config.max_bytes) {
            co_return co_await flush_without_etag();
        }
        co_return Error{};
    }

    capy::task<Error> finish_body(std::string_view last) override { co_return co_await finish_body(last, Headers{}); }

    capy::task<Error> finish_body(std::string_view last, Headers trailers) override {
        if (m_mode == Mode::passthrough) {
            co_return co_await m_inner.finish_body(last, std::move(trailers));
        }
        m_body.append(last);
        if (m_body.empty() || m_body.size() > m_config.max_bytes) {
            if (auto ec = co_await flush_without_etag()) {
                co_return ec;
            }
            co_return co_await m_inner.finish_body({}, std::move(trailers));
        }

        std::string value = "\"" + std::to_string(m_body.size()) + "-" + std::to_string(crc32_ieee(m_body)) + "\"";
        if (m_config.weak) {
            value.insert(0, "W/");
        }

        if (m_if_none_match.has_value() && etag_matches(*m_if_none_match, value)) {
            // Go's writeNotModified: drop representation metadata, and drop
            // Last-Modified once an ETag is present (it is, below).
            m_headers.erase(field::content_type);
            m_headers.erase(field::content_length);
            m_headers.erase(field::content_encoding);
            m_headers.erase(field::last_modified);
            m_headers.add_lower(std::string{field::etag}, value);
            if (auto ec = co_await m_inner.send_head(status::not_modified, std::move(m_headers), std::nullopt, true,
                                                     Headers{})) {
                co_return ec;
            }
            co_return co_await m_inner.finish_body({}, {});
        }

        if (m_length.has_value() && m_body.size() != *m_length) {
            m_body.clear();
            m_inner.close_after();
            co_return make_error_code(std::errc::message_size);
        }
        m_headers.add_lower(std::string{field::etag}, value);
        if (auto ec = co_await m_inner.send_head(m_status, std::move(m_headers), m_length, false, m_trailers)) {
            co_return ec;
        }
        if (!m_body.empty()) {
            if (auto ec = co_await m_inner.write_body(m_body)) {
                co_return ec;
            }
        }
        co_return co_await m_inner.finish_body({}, std::move(trailers));
    }

    [[nodiscard]] bool supports_trailers() const noexcept override { return m_inner.supports_trailers(); }
    [[nodiscard]] bool head_request() const noexcept override { return m_inner.head_request(); }
    [[nodiscard]] std::optional<std::size_t> head_representation_body_limit() const noexcept override {
        auto inner = m_inner.head_representation_body_limit();
        if (!inner.has_value() || *inner < m_config.max_bytes) {
            return m_config.max_bytes;
        }
        return inner;
    }
    capy::task<Error> flush() override {
        if (m_mode == Mode::buffering) {
            // Send what has been held so far and continue as a passthrough:
            // flush() pushes bytes but does not end the message.
            m_mode = Mode::passthrough;
            if (auto ec = co_await m_inner.send_head(m_status, std::move(m_headers), m_length, false, m_trailers)) {
                co_return ec;
            }
            if (!m_body.empty()) {
                if (auto ec = co_await m_inner.write_body(m_body)) {
                    co_return ec;
                }
                m_body.clear();
            }
        }
        co_return co_await m_inner.flush();
    }
    capy::task<Error> abort() override {
        m_body.clear();
        m_mode = Mode::passthrough;
        co_return co_await m_inner.abort();
    }
    capy::task<Error> send_informational(int status_code, Headers headers) override {
        co_return co_await m_inner.send_informational(status_code, std::move(headers));
    }
    [[nodiscard]] bool keep_alive() const noexcept override { return m_inner.keep_alive(); }
    void close_after() noexcept override { m_inner.close_after(); }
    [[nodiscard]] UpgradeCapability *upgrade_capability() noexcept override { return m_inner.upgrade_capability(); }
    Error set_read_deadline(Deadline deadline) override { return m_inner.set_read_deadline(deadline); }
    Error set_write_deadline(Deadline deadline) override { return m_inner.set_write_deadline(deadline); }

  private:
    enum class Mode { idle, buffering, passthrough };

    capy::task<Error> flush_without_etag() {
        m_mode = Mode::passthrough;
        if (auto ec = co_await m_inner.send_head(m_status, std::move(m_headers), m_length, false, m_trailers)) {
            co_return ec;
        }
        if (!m_body.empty()) {
            if (auto ec = co_await m_inner.write_body(m_body)) {
                co_return ec;
            }
            m_body.clear();
        }
        co_return Error{};
    }

    ResponseSink &m_inner;
    std::optional<std::string> m_if_none_match;
    EtagConfig m_config;
    Mode m_mode{Mode::idle};
    int m_status{0};
    Headers m_headers;
    std::optional<std::size_t> m_length;
    Headers m_trailers;
    std::string m_body;
};

} // namespace detail

// Generates an ETag for known-length 200 responses that do not already carry
// one, and answers If-None-Match with 304. HEAD gets the validator GET would:
// the one-shot body is hashed, then dropped. Mount before compression to hash
// the representation the client receives.
inline Middleware etag(EtagConfig config = {}) {
    return [config](Request &req, Response &res, Next next) -> capy::task<void> {
        if (req.method() != Method::Get && req.method() != Method::Head) {
            co_await next();
            co_return;
        }
        ResponseSink &previous_sink = res.sink();
        detail::EtagSink sink(previous_sink, req, config);
        res.set_sink(sink);
        struct Restore {
            Response &res;
            ResponseSink &previous;
            ~Restore() { res.set_sink(previous); }
        } restore{res, previous_sink};
        co_await next();
    };
}

} // namespace middleware
} // namespace simple_http

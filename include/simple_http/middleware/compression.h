#pragma once

#include <functional>
#include <optional>

#include "simple_http/encoding/accept_encoding.h"
#include "simple_http/encoding/compression.h"
#include "simple_http/encoding/content_encoding.h"
#include "simple_http/http/handler_types.h"
#include "simple_http/http/request.h"
#include "simple_http/http/response.h"
#include "simple_http/middleware/detail/compressing_sink.h"
#include "simple_http/middleware/detail/path.h"

namespace simple_http {
namespace middleware {

namespace detail {
// Adds Vary: Accept-Encoding to compressible responses that are sent
// unconverted (identity/negotiation passthrough), without changing the body.
class ConditionalVarySink final : public ForwardingSink {
  public:
    using ForwardingSink::send_head;

    ConditionalVarySink(ResponseSink &inner, const CompressionConfig &config, bool add) noexcept
        : ForwardingSink(inner), m_config(&config), m_add(add) {}

    capy::task<Error> send_head(int status_code, Headers headers, std::optional<std::size_t> content_length,
                                bool bodyless) override {
        maybe_vary(status_code, headers);
        co_return co_await m_inner.send_head(status_code, std::move(headers), content_length, bodyless);
    }
    capy::task<Error> send_head(int status_code, Headers headers, std::optional<std::size_t> content_length,
                                bool bodyless, const Headers &trailers) override {
        maybe_vary(status_code, headers);
        co_return co_await m_inner.send_head(status_code, std::move(headers), content_length, bodyless, trailers);
    }

  private:
    void maybe_vary(int status_code, Headers &headers) const {
        if (m_add && m_config->vary && CompressingSink::response_eligible(status_code, headers, *m_config)) {
            CompressingSink::add_vary_header(headers);
        }
    }

    const CompressionConfig *m_config;
    bool m_add;
};
} // namespace detail

// Compresses the response when the client's Accept-Encoding negotiates a codec
// this build produces. The decorator is installed on the Response for the
// duration of the chain, so streaming responses compress too.
inline Middleware compression(CompressionConfig config = {}, std::function<bool(const Request &)> skip = {}) {
    config.enabled = true;
    return [config = std::move(config), skip = std::move(skip)](Request &req, Response &res,
                                                                Next next) -> capy::task<void> {
        bool covered = !detail::path_is_excluded(config.excluded_paths, req.path());
        if (covered && skip && skip(req)) {
            covered = false;
        }
        if (!covered) {
            co_await next();
            co_return;
        }

        const auto accept_values = req.headers().get_all(field::accept_encoding);
        const bool has_accept = !accept_values.empty();
        const AcceptEncoding ae = parse_accept_encoding(accept_values);
        auto encoding = has_accept ? negotiate_encoding(ae, config) : std::nullopt;
        if (!encoding) {
            if (has_accept && identity_q(ae) == 0.0) {
                if (config.vary) {
                    res.header(field::vary, "Accept-Encoding");
                }
                res.status(status::not_acceptable).content_type("text/plain");
                co_await res.send("not acceptable");
                co_return;
            }
            if (has_accept && config.vary) {
                ResponseSink &previous_sink = res.sink();
                detail::ConditionalVarySink vary_sink{previous_sink, config, true};
                res.set_sink(vary_sink);
                struct Restore {
                    Response &res;
                    ResponseSink &previous;
                    ~Restore() { res.set_sink(previous); }
                } restore{res, previous_sink};
                co_await next();
                co_return;
            }
            co_await next();
            co_return;
        }
        // HEAD still goes through the sink: CompressingSink's one-shot path
        // runs the same representation decision (and hashes the would-be body
        // for validators) but sends only the head, so HEAD advertises the same
        // Content-Encoding/Content-Length/ETag as GET.
        ResponseSink &previous_sink = res.sink();
        CompressingSink sink{previous_sink, config, std::move(*encoding), has_accept && identity_q(ae) == 0.0};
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

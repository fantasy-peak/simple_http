#pragma once

#include <functional>
#include <optional>

#include "simple_http/core/accept_encoding.h"
#include "simple_http/core/compression.h"
#include "simple_http/core/content_encoding.h"
#include "simple_http/detail/compressing_sink.h"
#include "simple_http/middleware/detail/path.h"
#include "simple_http/request.h"
#include "simple_http/response.h"
#include "simple_http/router.h"

namespace simple_http {
namespace middleware {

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
                res.status(status::not_acceptable).content_type("text/plain");
                co_await res.send("not acceptable");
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

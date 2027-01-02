#pragma once

#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <utility>

#include "simple_http/core/http_field.h"
#include "simple_http/core/http_status.h"
#include "simple_http/encoding/compression.h"
#include "simple_http/encoding/content_encoding.h"
#include "simple_http/http/body.h"
#include "simple_http/http/handler_types.h"
#include "simple_http/http/request.h"
#include "simple_http/http/response.h"
#include "simple_http/middleware/detail/path.h"

namespace simple_http {
namespace middleware {

// ---------------------------------------------------------------------------
// request_decompression / compression
// ---------------------------------------------------------------------------

// Decodes a single gzip/br request body before the handler runs and removes the
// now-stale encoding fields. A coding list is refused with 415: guessing the
// layer order would corrupt bytes. The decoded body is buffered and replaces
// the request's Body, bounded by config.max_decoded_bytes (413).
inline Middleware request_decompression(RequestDecompressionConfig config = {},
                                        std::function<bool(const Request &)> skip = {}) {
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

        const auto values = req.headers().get_all(field::content_encoding);
        if (values.empty()) {
            co_await next();
            co_return;
        }
        const ContentCoding coding =
            values.size() == 1 ? parse_content_coding(values.front()) : ContentCoding::Unsupported;
        if (coding == ContentCoding::Identity) {
            co_await next();
            co_return;
        }

        const bool allowed =
            (coding == ContentCoding::Gzip && config.gzip) || (coding == ContentCoding::Brotli && config.brotli);
        if (!allowed) {
            std::string accept;
            if (config.gzip) {
                accept = "gzip";
            }
            if (config.brotli) {
                if (!accept.empty()) {
                    accept += ", ";
                }
                accept += "br";
            }
            res.status(status::unsupported_media_type);
            if (!accept.empty()) {
                res.header(std::string{field::accept_encoding}, std::move(accept));
            }
            co_await res.send("unsupported content-encoding");
            co_return;
        }

        std::optional<int> fail_status;
        std::string fail_body;
        {
            // The route body limit applies to the decoded representation the
            // handler sees; the wire body is bounded by the protocol-level
            // max_body_bytes. Suspend the limit while buffering the wire body,
            // then restore it so decoded reads are counted from zero
            // (replace_reader resets the counter).
            const auto route_limit = req.body_limit();
            if (route_limit) {
                req.set_body_limit(std::nullopt);
            }
            auto [read_ec, wire] = co_await req.body().read_all();
            if (route_limit) {
                req.set_body_limit(route_limit);
            }
            std::unique_ptr<ContentDecoder> decoder;
            if (read_ec) {
                fail_status = read_ec == std::errc::message_size ? status::payload_too_large : status::bad_request;
                fail_body =
                    read_ec == std::errc::message_size ? "request body too large" : "could not read request body";
            } else if ((decoder = make_decoder(coding == ContentCoding::Gzip ? kEncodingGzip : kEncodingBrotli))) {
                const std::size_t configured_cap =
                    config.max_decoded_bytes == 0 ? std::numeric_limits<std::size_t>::max() : config.max_decoded_bytes;
                const std::size_t cap = route_limit ? std::min(configured_cap, *route_limit) : configured_cap;
                auto bounded = decoder->write_bounded(wire, cap);
                std::string decoded = std::move(bounded.data);
                if (!bounded.limit_exceeded) {
                    auto tail = decoder->finish_bounded(cap - decoded.size());
                    decoded += tail.data;
                    bounded.limit_exceeded = tail.limit_exceeded;
                }
                if (bounded.limit_exceeded) {
                    fail_status = status::payload_too_large;
                    fail_body = "decoded body too large";
                } else if (decoder->failed()) {
                    fail_status = status::bad_request;
                    fail_body = "malformed content-encoding";
                } else {
                    // Replace the body with the decoded bytes. Trailers decoded
                    // while the wire body was consumed are carried over. The
                    // wire bytes were already reported by the Body read
                    // callback; the replay must not report them a second time.
                    auto payload = std::make_shared<std::string>(std::move(decoded));
                    auto consumed = std::make_shared<bool>(false);
                    auto trailers = std::make_shared<Headers>(req.body().trailers());
                    req.body().set_read_callback({});
                    req.body().replace_reader(
                        [payload, consumed]() -> capy::task<Result<ReadResult>> {
                            if (*consumed) {
                                co_return Result<ReadResult>{Error{}, ReadResult::end()};
                            }
                            *consumed = true;
                            co_return Result<ReadResult>{Error{}, ReadResult::chunk(std::move(*payload))};
                        },
                        std::move(trailers));
                }
            } else {
                fail_status = status::unsupported_media_type;
                fail_body = "unsupported content-encoding";
            }
        }
        if (fail_status) {
            res.status(*fail_status);
            co_await res.send(std::move(fail_body));
            co_return;
        }

        req.headers().erase(field::content_encoding);
        req.headers().erase(field::content_length);
        req.headers().erase("content-md5");
        req.headers().erase("content-digest");
        co_await next();
    };
}

} // namespace middleware
} // namespace simple_http

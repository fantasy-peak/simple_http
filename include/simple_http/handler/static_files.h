#pragma once

// Static file serving: the handler-layer half of a document root turned into a
// lookup table. core/static_table.h does the scanning, the security-relevant
// path handling and the representation choice; this half decides what to
// actually answer with, and is the only part that touches Request/Response.
//
// The contract callers depend on is narrow and worth stating twice:
//
//   * try_serve() returns true only after writing a **complete** response —
//     200/206/304/400/405/406/416. It never writes a head and leaves the body
//     to someone else.
//   * try_serve() returns false having written **nothing at all**, and always
//     means "this path is not mine". A miss therefore cannot become a 200: the
//     caller's own 404 handling takes over, and if the caller has none, it must
//     supply one (Router::static_files registers the built-in 404 behind the
//     stage, so a registered site cannot leave a request unanswered).
//
// Several header values below are set by hand rather than left to the engines,
// and each is load-bearing:
//
//   * HEAD must carry the Content-Length a GET would have produced. The engines
//     write headers only, and the one-shot send() would compute the length of
//     the empty body instead.
//   * An empty file needs an explicit `content-length: 0`, because HTTP/1.1
//     would frame it as chunked while HTTP/2 frames it as END_STREAM — two
//     different byte sequences for one file.
//   * A 304 must not carry Content-Length at all (RFC 9110 §15.4.5), so it goes
//     through send_bodyless().
//   * A 416 must *not* use send_bodyless(): only 204/304 and HEAD responses are
//     body-less by rule, so a 416 that omits Content-Length and has no
//     transfer-encoding is delimited by connection close in HTTP/1.1 — the
//     client then waits for the idle watchdog instead of reading a response
//     that was already complete. It sends an empty body with an explicit zero
//     length.
//
// Interaction with response compression (CompressionConfig): safe, and for
// reasons that are worth knowing. The compressing writer declines a response
// that already carries `content-encoding` (a pre-compressed sibling passes
// through untouched), declines 204/304/206 and HEAD, and merges rather than
// duplicates `Vary`. The one case to understand is identity: with compression
// enabled globally, an identity representation may be compressed in flight
// while the pre-compressed siblings sit unused — correct, just not the cheapest
// path.

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "../core/asio_compat.h"
#include "../core/http_date.h"   // http_date
#include "../core/http_field.h"  // field::
#include "../core/http_status.h" // status::
#include "../core/static_table.h"
#include "../core/url_path.h" // decode_and_normalize, under_prefix
#include "../proto/request.h"
#include "../proto/response.h"
#include "file_response.h" // async_send_file: stream on-demand representations
#include "handler.h"       // RequestPtr, ResponsePtr

namespace simple_http {

struct StaticFilesConfig {
    // The table this server answers from. Nested rather than flattened so the
    // scan limits stay in one place and cannot be half-copied.
    StaticTableConfig table{};
    // Overrides the library's own `simple-http-server/x.y.z` Server header, which
    // names the exact software the server is built from. Empty keeps the library
    // default: a library should not claim to be something else by default, so a
    // deployment that wants a different name has to say so.
    std::string server_header{};
    // Path prefixes the site must never answer, even when a file exists under the
    // root at that path. Defense in depth: it is what stops a stray file from
    // shadowing a real route if registration order ever changes.
    std::vector<std::string> reserved_prefixes{};
    // Root-relative key to answer with when a GET/HEAD misses the table, which is
    // what a single-page app needs: its client-side router owns paths like
    // /user/123 that do not exist on disk. Empty disables the fallback entirely,
    // and then a miss is just a miss.
    std::string spa_fallback{};
    // Only answer a miss from spa_fallback when the path's last segment carries
    // no '.' — so /user/123 falls back but /missing.js cleanly 404s. A 200 with
    // an HTML body where a script was expected produces a MIME error in the
    // console that reads as a broken build rather than a missing file, which is
    // considerably harder to diagnose than a 404.
    bool spa_fallback_extensionless_only{true};
};

namespace detail {

// Applies the headers every response from this module carries, each exactly
// once. Response::header() and content_type() *append*, so a second call for
// the same name puts a duplicate on the wire — worse than omitting it.
//
// `etag` and `last_modified` are passed as optionals rather than derived here
// because the SPA fallback must omit them: see try_serve.
inline void apply_common_headers(const std::string &server_header, const ResponsePtr &res,
                                 const std::string &content_type, std::string_view cache_control,
                                 std::optional<std::string_view> etag, std::int64_t mtime, bool not_modified = false) {
    if (!server_header.empty()) {
        res->header(field::server, server_header);
    }
    res->header(field::date, std::string{http_date_now()});
    res->header(field::cache_control, std::string{cache_control});
    if (etag)
        res->header(field::etag, std::string{*etag});
    // RFC 9110 §15.4.5 does not require Content-Type or Last-Modified on a 304,
    // and Go's writeNotModified deliberately strips both (along with
    // Content-Length and Content-Encoding) so a revalidating cache cannot pick
    // up metadata for a body it is not receiving. Match that behavior.
    if (mtime > 0 && !not_modified)
        res->header(field::last_modified, http_date(mtime));
    res->header(field::vary, "Accept-Encoding");
    if (!not_modified)
        res->content_type(content_type);
}

} // namespace detail

class StaticFiles {
  public:
    using Stats = StaticTable::Stats;

    explicit StaticFiles(StaticFilesConfig config) : m_config(std::move(config)), m_table(m_config.table) {}

    // Forwards to the table. Must complete before the server serves anything.
    bool load(std::string &error) { return m_table.load(error); }

    bool enabled() const noexcept { return m_table.enabled(); }
    const Stats &stats() const noexcept { return m_table.stats(); }
    const std::string &root() const noexcept { return m_table.root(); }

    // Read-only table lookup, exposed for tests and for callers that want to
    // answer a miss their own way.
    const StaticEntry *find(std::string_view key) const { return m_table.find(key); }

    bool reserved(std::string_view normalized_path) const {
        for (const auto &p : m_config.reserved_prefixes) {
            if (under_prefix(normalized_path, p))
                return true;
        }
        return false;
    }

    // Serves the request when it names something this table knows. Returns true
    // once a complete response has been written; false — with nothing written —
    // when the path is not ours, so the caller's 404 path takes it.
    void try_serve(const RequestPtr &req, const ResponsePtr &res, asio::any_completion_handler<void(bool)> done) const;

    // The site's own 404 page when there is one, a plain-text body otherwise.
    // Always writes a response.
    void serve_not_found(const RequestPtr &req, const ResponsePtr &res, HandlerCompletion done) const;

  private:
    // Whether an unmatched path may be answered from spa_fallback.
    bool spa_eligible(std::string_view normalized) const;

    StaticFilesConfig m_config;
    StaticTable m_table;
};

inline bool StaticFiles::spa_eligible(std::string_view normalized) const {
    if (m_config.spa_fallback.empty())
        return false;
    if (!m_config.spa_fallback_extensionless_only)
        return true;
    const auto slash = normalized.rfind('/');
    const std::string_view last = slash == std::string_view::npos ? normalized : normalized.substr(slash + 1);
    return last.find('.') == std::string_view::npos;
}

inline void StaticFiles::try_serve(const RequestPtr &req, const ResponsePtr &res,
                                   asio::any_completion_handler<void(bool)> done) const {
    PathError err{};
    auto normalized = decode_and_normalize(req->path(), err);
    if (!normalized) {
        // A malformed or traversal path never reaches the filesystem, and never
        // reaches the router either: it is answered here with a 400. A request
        // target this shape says the peer is not a browser.
        SIMPLE_HTTP_WARN_LOG("static: rejecting path [{}] from {} (err={})", std::string{req->path()},
                             req->peer_address(), static_cast<int>(err));
        res->status(status::bad_request);
        detail::apply_common_headers(m_config.server_header, res, "text/plain; charset=utf-8", "no-store", std::nullopt,
                                     0);
        // Do NOT close here: an unread request body makes close() send RST,
        // which can discard this response; the engine drains it.
        res->async_send("400 Bad Request", [done = std::move(done)](error_code) mutable { std::move(done)(true); });
        return;
    }

    // A decoded form that looks reserved steps aside rather than serving, even
    // when a file exists at that path.
    if (reserved(*normalized)) {
        std::move(done)(false);
        return;
    }

    const auto method = req->method();
    const bool method_ok = method == Method::Get || method == Method::Head;
    const StaticEntry *entry = m_table.find(*normalized);
    bool spa_hit = false;
    // SPA fallback only answers GET/HEAD. Applying it before the method check
    // turned a POST to a path that does not exist into 405 (or, worse, would
    // serve index.html) instead of letting the router produce its 404.
    if (entry == nullptr && method_ok && spa_eligible(*normalized)) {
        // Keys are normalized with a leading '/', so a caller-supplied
        // "/index.html" must not become "//index.html" (which never matches).
        entry =
            m_table.find(m_config.spa_fallback.front() == '/' ? m_config.spa_fallback : "/" + m_config.spa_fallback);
        spa_hit = entry != nullptr;
    }
    if (entry == nullptr) {
        std::move(done)(false); // not ours: the caller renders 404
        return;
    }

    if (!method_ok) {
        // Resolved first, then rejected: a POST to a path that does not exist is
        // a 404, not a 405, which is what a static file server does. Without this
        // ordering a POST to "/" would be answered with the whole index page.
        res->status(status::method_not_allowed);
        if (!m_config.server_header.empty())
            res->header(field::server, m_config.server_header);
        res->header(field::date, std::string{http_date_now()});
        res->header(field::allow, "GET, HEAD");
        res->header(field::cache_control, "no-store");
        res->content_type("text/plain; charset=utf-8");
        res->async_send("405 Method Not Allowed",
                        [done = std::move(done)](error_code) mutable { std::move(done)(true); });
        return;
    }

    const auto accept_encoding = parse_accept_encoding(req->header(field::accept_encoding).value_or(""));

    // A Range request is answered from the identity representation. Ranges over a
    // content-encoded body are well-defined, but the size in Content-Range would
    // then describe compressed bytes, which is a permanent source of confusion
    // for no gain: browsers do not range-request scripts or stylesheets. Falling
    // back to identity keeps the whole path trivially correct.
    const bool is_get = method == Method::Get;
    const bool is_head = method == Method::Head;
    const bool wants_range = is_get && req->header(field::range).has_value();

    const StaticRepresentation *rep = nullptr;
    if (wants_range) {
        rep = &entry->identity;
    } else {
        rep = detail::choose_representation(*entry, accept_encoding);
        if (rep == nullptr) {
            // Every encoding present is refused, identity included.
            res->status(status::not_acceptable);
            detail::apply_common_headers(m_config.server_header, res, "text/plain; charset=utf-8", "no-store",
                                         std::nullopt, 0);
            res->async_send("406 Not Acceptable",
                            [done = std::move(done)](error_code) mutable { std::move(done)(true); });
            return;
        }
    }

    // The SPA fallback answers with the fallback page's own bytes under the URL
    // that missed, so its validators must not come along: a client that cached
    // this URL with index.html's ETag would revalidate later, be told 304 by a
    // URL that is still the fallback, and never see the file once it exists.
    // Omitting them leaves nothing to revalidate against, so the page is fetched
    // every time — which is what `no-cache` means anyway.
    const std::string cache_control = spa_hit ? "no-cache" : m_table.cache_control_for(*entry);
    const std::optional<std::string_view> etag = spa_hit ? std::nullopt : std::optional<std::string_view>{rep->etag};
    const std::int64_t mtime = spa_hit ? 0 : entry->mtime;

    const std::string_view encoding = wants_range ? std::string_view{} : detail::content_encoding_of(*entry, *rep);

    auto apply_headers = [&](bool not_modified = false) {
        detail::apply_common_headers(m_config.server_header, res, entry->content_type, cache_control, etag, mtime,
                                     not_modified);
        // A 304 carries no representation metadata for a body it is not sending
        // (Go's writeNotModified removes Content-Encoding too); Accept-Ranges
        // stays, matching the Go static handler.
        if (!not_modified && !encoding.empty())
            res->header(field::content_encoding, std::string{encoding});
        res->header(field::accept_ranges, "bytes");
    };

    // --- conditional requests (RFC 9110 §13.2.2 order) ---
    if (!spa_hit) {
        if (auto inm = req->header(field::if_none_match)) {
            if (etag_matches(*inm, rep->etag)) {
                res->status(status::not_modified);
                apply_headers(/*not_modified=*/true);
                // No content-length on a 304 (RFC 9110 §15.4.5), and no body: the
                // response ends at the header block.
                res->async_send_bodyless([done = std::move(done)](error_code) mutable { std::move(done)(true); });
                return;
            }
        } else if (auto ims = req->header(field::if_modified_since)) {
            if (auto t = parse_http_date(*ims); t && entry->mtime <= *t) {
                res->status(status::not_modified);
                apply_headers(/*not_modified=*/true);
                res->async_send_bodyless([done = std::move(done)](error_code) mutable { std::move(done)(true); });
                return;
            }
        }
    }

    // --- range ---
    std::optional<ByteRange> range;
    if (wants_range) {
        bool unsatisfiable = false;
        range = parse_range(*req->header(field::range), rep->size, unsatisfiable);
        if (range) {
            // If-Range: only honour the range when the client's validator still
            // describes this representation; otherwise send the whole thing.
            if (auto ir = req->header(field::if_range)) {
                // RFC 9110 §13.1.5: If-Range needs a *strong* validator. A weak
                // ETag (W/"...") must not match even when its opaque tag is the
                // same, or a range is served from a representation whose bytes
                // may differ; use strong comparison and fall back to the full
                // representation otherwise.
                const bool matches = starts_with(*ir, "W/")
                                         ? false
                                         : (starts_with(*ir, "\"") ? etag_strong_match(*ir, rep->etag)
                                                                   : parse_http_date(*ir).value_or(-1) == entry->mtime);
                if (!matches)
                    range.reset();
            }
        } else if (unsatisfiable) {
            res->status(status::range_not_satisfiable);
            apply_headers();
            res->header(field::content_range, "bytes */" + std::to_string(rep->size));
            // send() with an empty body, NOT send_bodyless(): only 204/304 and
            // responses to HEAD are body-less *by rule*, so only those may omit
            // the length. A 416 that omits content-length and has no
            // transfer-encoding is delimited by connection close in HTTP/1.1 --
            // the client waits for the idle watchdog to fire instead of reading
            // a response that is already complete.
            res->header(field::content_length, "0");
            res->async_send("", [done = std::move(done)](error_code) mutable { std::move(done)(true); });
            return;
        }
        // Otherwise parse_range declined (multi-range or a malformed spec): fall
        // through and send the full representation, which RFC 9110 permits.
    }

    // Preloaded representations are already in memory. Everything else is
    // streamed from disk below: reading a large file into one std::string made
    // every request (and every 1-byte Range) allocate the whole file.
    std::optional<std::string> body;
    if (rep->body) {
        body = m_table.read_body(*rep);
        if (!body) {
            // The preloaded copy cannot normally vanish; keep the miss path for
            // a table that was mutated by a future refactor.
            SIMPLE_HTTP_WARN_LOG("static: {} vanished after startup scan", rep->disk_path);
            std::move(done)(false);
            return;
        }
    }

    res->status(range ? status::partial_content : status::ok);
    apply_headers();
    if (range) {
        res->header(field::content_range, "bytes " + std::to_string(range->first) + "-" + std::to_string(range->last) +
                                              "/" + std::to_string(rep->size));
        // A 206 describes only the bytes being sent, including when the
        // representation is the SPA fallback page: the full-file length here
        // makes HTTP/2/3 clients wait for bytes that never come.
        res->header(field::content_length, std::to_string(range->length()));
    } else if (spa_hit) {
        // The fallback page is answered under a URL that may later name a real
        // file; revalidating it is the only way to notice. Its own ETag is
        // deliberately absent (see above), so the length is the only thing to
        // state.
        res->header(field::content_length, std::to_string(rep->size));
    } else if (rep->size == 0) {
        // An empty file still needs an explicit length: HTTP/2 forwards our
        // headers verbatim and never computes one, and a response without
        // content-length is framed by END_STREAM there and by chunked transfer
        // coding in HTTP/1.1 -- two different shapes for one file.
        res->header(field::content_length, "0");
    } else if (is_head) {
        // HEAD carries the headers a GET would produce, and no body. Its length
        // must be set by hand: the engine writes headers only, and the one-shot
        // send() would compute the length of the empty body instead.
        res->header(field::content_length, std::to_string(rep->size));
    } else if (!encoding.empty()) {
        // HTTP/1.1 recomputes content-length from the body we hand it; HTTP/2
        // forwards the header block untouched. Setting it makes both protocols
        // emit the same bytes.
        res->header(field::content_length, std::to_string(rep->size));
    } else if (body) {
        // Plain GET from a preloaded body: state the length here, exactly as a
        // one-shot send would. The on-demand path below lets SendFileOp write
        // Content-Length from the descriptor it actually opened, so a file
        // replaced since the scan cannot produce a header/body mismatch.
        res->header(field::content_length, std::to_string(rep->size));
    }

    if (is_head) {
        res->async_send_bodyless([done = std::move(done)](error_code) mutable { std::move(done)(true); });
        return;
    }

    if (!body) {
        // On-demand representation: stream it in 64 KiB chunks. A Range streams
        // only [first, last], not the whole file followed by substr().
        SendFileOptions opts;
        opts.apply_content_type = false; // already set by apply_headers()
        opts.set_content_length = false; // range/encoded branches wrote it above
        // Open relative to the scanned root, one component at a time with
        // O_NOFOLLOW: the path came from a directory scan, and a symlink planted
        // after it must not redirect the read outside the document root.
        opts.root = m_table.root();
        if (range) {
            opts.offset = range->first;
            opts.length = range->length();
        } else if (encoding.empty() && !spa_hit) {
            // Plain on-demand GET: no length was written above, so let the
            // opener derive it from the descriptor it actually opened. A
            // spa_hit already wrote rep->size above, so keep it single.
            opts.set_content_length = true;
        }
        async_send_file(*res, rep->disk_path, std::move(opts), [res, done = std::move(done)](error_code ec) mutable {
            if (!ec) {
                std::move(done)(true);
                return;
            }
            if (ec == make_errc_code(std::errc::no_such_file_or_directory) && res->reset_for_error()) {
                // Vanished since the scan: the normal 404 path answers.
                std::move(done)(false);
                return;
            }
            if (!res->reset_for_error()) {
                // The head is already on the wire; closing is the
                // only remaining option.
                std::move(done)(true);
                return;
            }
            res->status(status::internal_server_error);
            res->async_send("", [done = std::move(done)](error_code) mutable { std::move(done)(true); });
        });
        return;
    }

    if (range) {
        res->async_send(body->substr(static_cast<std::size_t>(range->first), static_cast<std::size_t>(range->length())),
                        [done = std::move(done)](error_code) mutable { std::move(done)(true); });
    } else {
        res->async_send(std::move(*body), [done = std::move(done)](error_code) mutable { std::move(done)(true); });
    }
}

inline void StaticFiles::serve_not_found(const RequestPtr &req, const ResponsePtr &res, HandlerCompletion done) const {
    res->status(status::not_found);
    if (!m_config.server_header.empty())
        res->header(field::server, m_config.server_header);
    res->header(field::date, std::string{http_date_now()});
    res->header(field::cache_control, "no-cache");

    const StaticEntry *page = m_table.not_found_entry();
    std::string payload;
    bool have_page = false;
    // The 404 page is preloaded by load() regardless of the size cap, so this is
    // a copy rather than a blocking read on an io_context thread.
    if (page != nullptr && page->identity.body) {
        payload = *page->identity.body;
        have_page = true;
    }

    // content_type() appends, so it must be called exactly once per response:
    // setting it here and again in a branch would emit two.
    res->content_type(have_page ? page->content_type : std::string{"text/plain; charset=utf-8"});
    if (!have_page)
        payload = "404 Not Found";

    if (req->method() == Method::Head) {
        res->header(field::content_length, std::to_string(payload.size()));
        res->async_send_bodyless(finish_with(std::move(done)));
        return;
    }
    res->async_send(std::move(payload), finish_with(std::move(done)));
}

} // namespace simple_http

#pragma once

// CompressionConfig: whether and how the server compresses response bodies.
//
// This lives on its own (rather than inside content_encoding.h) so that
// middleware::compression() can take it without pulling in the codec headers.
//
// Compiled in unconditionally; `enabled` is the runtime decision to use it.

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace simple_http {

struct CompressionConfig {
    // Whether to compress. middleware::compression() enables it for its scope.
    bool enabled{false};

    // Paths (exact request targets) this policy does not apply to, the
    // middleware::compress counterpart of gin/gziphandler ExcludedPaths. An
    // entry ending in '/' is a prefix match, so "/assets/" excludes a whole
    // subtree.
    std::vector<std::string> excluded_paths{};

    // Responses smaller than this are sent as-is, because compression overhead
    // can make a small body bigger. Only the one-shot send() path can honour
    // this: a streamed response's length is not known when it starts.
    std::uint64_t min_bytes{1024};

    // A known-length body larger than this is streamed compressed instead of
    // buffered whole. 0 disables the cap (buffer everything, e.g. for tests).
    std::size_t max_buffer_bytes{1024 * 1024};

    int gzip_level{6};     // zlib's Z_DEFAULT_COMPRESSION
    int brotli_quality{5}; // 0..11; 5 is the usual speed/ratio knee

    // Content types to compress. Empty means "use the built-in rule" (see
    // is_compressible_type); non-empty *replaces* that rule, so an application
    // can compress exactly what it means to and nothing else.
    std::vector<std::string> types{};

    // Emit (and merge into any existing) `Vary: Accept-Encoding`. Leave this on
    // unless something downstream already handles it: without it a shared cache
    // can hand a gzipped body to a client that only understands identity.
    bool vary{true};

    // Demote a strong ETag to a weak one on a compressed response. The body
    // changed, so the original validator no longer identifies this
    // representation; `W/` keeps conditional requests working under the weaker
    // comparison rather than lying.
    bool weaken_etag{true};

    // Honour `Cache-Control: no-transform` (RFC 9110 §7.7), which forbids
    // intermediaries and servers from changing the representation.
    bool respect_no_transform{true};

    // Compress streamed responses (begin/write/finish) too. Their length is not
    // known up front, so min_bytes cannot apply and even a short stream gets
    // compressed - which can make it a few bytes larger. Turn this off to have
    // only responses whose full length is known (send()) compressed.
    bool compress_streamed{true};
};

// RequestDecompressionConfig: the server-side counterpart, used by
// middleware::request_decompression(). The server does nothing automatically -
// this policy only exists while that middleware is mounted for a scope, just
// like CompressionConfig only applies while middleware::compress is mounted.
struct RequestDecompressionConfig {
    // Cap on the decoded (not wire) body size. 0 means no extra cap; the
    // engine's max_body_bytes still bounds the compressed input.
    std::size_t max_decoded_bytes{64ull * 1024 * 1024};

    // Codings this policy accepts. Any other Content-Encoding is answered with
    // 415 by the middleware.
    bool gzip{true};
    bool brotli{true};

    // Exact request targets, or prefixes when the entry ends in '/', that the
    // middleware leaves alone. This is how a globally mounted policy can keep
    // reverse-proxy routes on the raw compressed body (Go's ReverseProxy
    // behaviour).
    std::vector<std::string> excluded_paths{};
};

} // namespace simple_http

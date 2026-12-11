#pragma once

// Explicit protocol selection for client requests and streams. Kept in core so
// the streaming value types (ClientStream, SseOptions) can name it without
// depending on client.h.

namespace simple_http {

enum class HttpVersionPolicy {
    Auto,   // TLS: ALPN (h2 when `enable_http2` is set); plaintext: h2 prior knowledge when `enable_http2` is set, else
            // HTTP/1.1
    Http11, // always HTTP/1.1
    Http2,  // h2 prior knowledge (plaintext) / ALPN h2 (TLS)
    Http2Upgrade, // plaintext h2c Upgrade, RFC 9113 §3.2
    Http3,        // explicit HTTP/3 (Linux builds with SIMPLE_HTTP_ENABLE_HTTP3)
};

} // namespace simple_http

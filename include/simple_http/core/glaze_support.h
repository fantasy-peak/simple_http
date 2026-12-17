#pragma once

// Feature gate for the glaze-backed helpers in the coroutine-native tree
// (JWT/JWKS today). glaze needs C++23 and its headers on the include path, so
// the helpers are only compiled when both hold.
//
// Override with -DSIMPLE_HTTP_HAS_GLAZE=0 to opt out, or =1 to force enablement
// (the caller then guarantees the headers are reachable).

#if !defined(SIMPLE_HTTP_HAS_GLAZE)
#if defined(__cplusplus) && __cplusplus > 202002L && defined(__has_include)
#if __has_include(<glaze/glaze.hpp>)
#define SIMPLE_HTTP_HAS_GLAZE 1
#else
#define SIMPLE_HTTP_HAS_GLAZE 0
#endif
#else
#define SIMPLE_HTTP_HAS_GLAZE 0
#endif
#endif

#if SIMPLE_HTTP_HAS_GLAZE
#include <glaze/glaze.hpp>

namespace simple_http::detail {

// Default glaze parsing stops at the end of the first JSON value and accepts
// trailing garbage. Request/header/query scalar parsing must require a
// complete JSON text (RFC 8259); keep glaze's default unknown-key policy.
struct StrictJsonOpts : glz::opts {
    bool validate_trailing_whitespace = true;
    constexpr StrictJsonOpts() : glz::opts{} {}
};

} // namespace simple_http::detail
#endif

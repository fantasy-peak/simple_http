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
#include <cstddef>
#include <optional>
#include <span>
#include <string_view>
#include <type_traits>
#include <utility>

#include <glaze/glaze.hpp>

namespace simple_http::detail {

// Default glaze parsing stops at the end of the first JSON value and accepts
// trailing garbage. Request/header/query scalar parsing must require a
// complete JSON text (RFC 8259); keep glaze's default unknown-key policy.
struct StrictJsonOpts : glz::opts {
    bool validate_trailing_whitespace = true;
    // Callers pass string_views (query/header/cookie/path values) that are not
    // guaranteed NUL-terminated; never let glaze read past the view.
    constexpr StrictJsonOpts() : glz::opts{.null_terminated = false} {}
};

// Request JSON bodies enforce glaze's requiredness rule: every non-nullable
// field must be present unless meta<T>::requires_key overrides it. Missing
// keys are reported by the extractor as a 422 validation failure.
struct StrictBodyJsonOpts : glz::opts {
    bool validate_trailing_whitespace = true;
    constexpr StrictBodyJsonOpts() : glz::opts{.null_terminated = false, .error_on_missing_keys = true} {}
};

template <class T> struct is_non_owning_view : std::false_type {};
template <> struct is_non_owning_view<std::string_view> : std::true_type {};
template <class T, std::size_t N> struct is_non_owning_view<std::span<T, N>> : std::true_type {};
template <> struct is_non_owning_view<glz::raw_json_view> : std::true_type {};
template <> struct is_non_owning_view<glz::text_view> : std::true_type {};
template <class T> struct is_non_owning_view<std::optional<T>> : is_non_owning_view<T> {};

// True when a reflected type has a field that borrows from the parse buffer.
// Returning such a value from a helper whose buffer is local would leave a
// dangling view, so the JSON/parameter helpers reject it at compile time.
template <class T> constexpr bool has_non_owning_view_fields() {
    if constexpr (!requires { glz::reflect<T>::size; }) {
        return false;
    } else {
        return []<std::size_t... I>(std::index_sequence<I...>) {
            return (is_non_owning_view<std::remove_cvref_t<typename glz::reflect<T>::template type<I>>>::value || ...);
        }(std::make_index_sequence<glz::reflect<T>::size>{});
    }
}

} // namespace simple_http::detail
#endif

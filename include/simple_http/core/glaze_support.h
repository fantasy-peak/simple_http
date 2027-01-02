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
#include <array>
#include <cstddef>
#include <deque>
#include <forward_list>
#include <list>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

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

namespace view_fields_detail {

template <class... Ts> struct type_list {};

template <class T, class List> struct contains_type : std::false_type {};
template <class T, class... Ts>
struct contains_type<T, type_list<Ts...>> : std::bool_constant<(std::is_same_v<T, Ts> || ...)> {};

template <class T, class List> struct append_type;
template <class T, class... Ts> struct append_type<T, type_list<Ts...>> {
    using type = type_list<T, Ts...>;
};

template <class T> struct is_std_optional : std::false_type {};
template <class T> struct is_std_optional<std::optional<T>> : std::true_type {};

template <class T> struct is_pointer_like : std::false_type {};
template <class T, class D> struct is_pointer_like<std::unique_ptr<T, D>> : std::true_type {};
template <class T> struct is_pointer_like<std::shared_ptr<T>> : std::true_type {};
template <class T> struct is_pointer_like<std::weak_ptr<T>> : std::true_type {};

template <class T> struct is_element_container : std::false_type {};
template <class T, class A> struct is_element_container<std::vector<T, A>> : std::true_type {};
template <class T, class A> struct is_element_container<std::deque<T, A>> : std::true_type {};
template <class T, class A> struct is_element_container<std::list<T, A>> : std::true_type {};
template <class T, class A> struct is_element_container<std::forward_list<T, A>> : std::true_type {};
template <class T, class C, class A> struct is_element_container<std::set<T, C, A>> : std::true_type {};
template <class T, class C, class A> struct is_element_container<std::multiset<T, C, A>> : std::true_type {};
template <class T, class H, class E, class A>
struct is_element_container<std::unordered_set<T, H, E, A>> : std::true_type {};
template <class T, class H, class E, class A>
struct is_element_container<std::unordered_multiset<T, H, E, A>> : std::true_type {};
template <class T, std::size_t N> struct is_element_container<std::array<T, N>> : std::true_type {};

template <class T> struct is_map_container : std::false_type {};
template <class K, class V, class C, class A> struct is_map_container<std::map<K, V, C, A>> : std::true_type {};
template <class K, class V, class C, class A> struct is_map_container<std::multimap<K, V, C, A>> : std::true_type {};
template <class K, class V, class H, class E, class A>
struct is_map_container<std::unordered_map<K, V, H, E, A>> : std::true_type {};
template <class K, class V, class H, class E, class A>
struct is_map_container<std::unordered_multimap<K, V, H, E, A>> : std::true_type {};

template <class T> struct is_variant : std::false_type {};
template <class... Ts> struct is_variant<std::variant<Ts...>> : std::true_type {};

// Conservative bound for pathological nesting; recursive types are already
// handled by the visited set.
inline constexpr std::size_t kMaxViewFieldsDepth = 32;

template <class T, class Visited, std::size_t Depth> constexpr bool check();

template <class T, class Visited, std::size_t Depth> constexpr bool check_element_sequence(std::index_sequence<>) {
    return false;
}

template <class T, class Visited, std::size_t Depth, std::size_t I, std::size_t... Rest>
constexpr bool check_element_sequence(std::index_sequence<I, Rest...>) {
    using Next = typename append_type<T, Visited>::type;
    return check<typename std::tuple_element_t<I, T>, Next, Depth + 1>() ||
           check_element_sequence<T, Visited, Depth>(std::index_sequence<Rest...>{});
}

template <class T, class Visited, std::size_t Depth> constexpr bool check_variant(std::index_sequence<>) {
    return false;
}

template <class T, class Visited, std::size_t Depth, std::size_t I, std::size_t... Rest>
constexpr bool check_variant(std::index_sequence<I, Rest...>) {
    using Next = typename append_type<T, Visited>::type;
    return check<typename std::variant_alternative_t<I, T>, Next, Depth + 1>() ||
           check_variant<T, Visited, Depth>(std::index_sequence<Rest...>{});
}

template <class T, class Visited, std::size_t Depth> constexpr bool check_reflected(std::index_sequence<>) {
    return false;
}

template <class T, class Visited, std::size_t Depth, std::size_t I, std::size_t... Rest>
constexpr bool check_reflected(std::index_sequence<I, Rest...>) {
    using Next = typename append_type<T, Visited>::type;
    return check<typename glz::reflect<T>::template type<I>, Next, Depth + 1>() ||
           check_reflected<T, Visited, Depth>(std::index_sequence<Rest...>{});
}

template <class T, class Visited, std::size_t Depth> constexpr bool check() {
    using D = std::remove_cvref_t<T>;
    if constexpr (is_non_owning_view<D>::value) {
        return true;
    } else if constexpr (contains_type<D, Visited>::value) {
        return false;
    } else if constexpr (Depth >= kMaxViewFieldsDepth) {
        return true;
    } else if constexpr (is_std_optional<D>::value) {
        using Next = typename append_type<D, Visited>::type;
        return check<typename D::value_type, Next, Depth + 1>();
    } else if constexpr (is_pointer_like<D>::value) {
        using Next = typename append_type<D, Visited>::type;
        return check<typename D::element_type, Next, Depth + 1>();
    } else if constexpr (is_element_container<D>::value) {
        using Next = typename append_type<D, Visited>::type;
        return check<typename D::value_type, Next, Depth + 1>();
    } else if constexpr (is_map_container<D>::value) {
        using Next = typename append_type<D, Visited>::type;
        return check<typename D::key_type, Next, Depth + 1>() || check<typename D::mapped_type, Next, Depth + 1>();
    } else if constexpr (is_variant<D>::value) {
        return check_variant<D, Visited, Depth>(std::make_index_sequence<std::variant_size_v<D>>{});
    } else if constexpr (requires { std::tuple_size<D>::value; }) {
        return check_element_sequence<D, Visited, Depth>(std::make_index_sequence<std::tuple_size_v<D>>{});
    } else if constexpr (requires { glz::reflect<D>::size; }) {
        return check_reflected<D, Visited, Depth>(std::make_index_sequence<glz::reflect<D>::size>{});
    } else {
        return false;
    }
}

} // namespace view_fields_detail

// True when a type contains (at any nesting depth, including through
// containers/wrappers) a field that borrows from the parse buffer. Returning
// such a value from a helper whose buffer is local would leave a dangling
// view, so the JSON/parameter helpers reject it at compile time.
template <class T> constexpr bool has_non_owning_view_fields() {
    return view_fields_detail::check<T, view_fields_detail::type_list<>, 0>();
}

} // namespace simple_http::detail
#endif

#pragma once

// A deliberately small `{}` formatter.
//
// The only format strings this library writes are log messages and a couple of
// protocol strings, and they use the unannotated `{}` placeholder exclusively
// (no width, precision, index or type specifier). When the standard library
// provides std::format (C++20+ with __cpp_lib_format), eligible scalar/string
// arguments are formatted through it; older C++20 toolchains without <format>
// use the self-contained fallback below. Override feature detection with
// -DSIMPLE_HTTP_HAS_STD_FORMAT=0 (force fallback) or =1 (force std::format).
//
// Supported: `{}` (next argument), `{{` / `}}` (literal braces). Arguments may
// be arithmetic, bool, char, any string-like type, or anything streamable via
// operator<<. Anything else renders as `<value>`.

#include <array>
#include <charconv>
#include <cstddef>
#include <sstream>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

#if !defined(SIMPLE_HTTP_HAS_STD_FORMAT)
#if defined(__has_include)
#if __has_include(<version>)
#include <version>
#endif
#if defined(__cplusplus) && __cplusplus >= 202002L && defined(__cpp_lib_format) && __cpp_lib_format >= 201907L
#define SIMPLE_HTTP_HAS_STD_FORMAT 1
#else
#define SIMPLE_HTTP_HAS_STD_FORMAT 0
#endif
#else
#define SIMPLE_HTTP_HAS_STD_FORMAT 0
#endif
#endif

#if SIMPLE_HTTP_HAS_STD_FORMAT
#if defined(__has_include)
#if __has_include(<format>)
#include <format>
#include <iterator>
#else
#undef SIMPLE_HTTP_HAS_STD_FORMAT
#define SIMPLE_HTTP_HAS_STD_FORMAT 0
#endif
#else
#include <format>
#include <iterator>
#endif
#endif

namespace simple_http {
namespace detail {

template <typename T> using remove_cvref_t = std::remove_cv_t<std::remove_reference_t<T>>;

// The fallback overload set. It is always available (and always used for
// floating point, char pointers/arrays, and user streamable types) so
// behaviour stays stable across standard libraries.
inline void append_arg_fallback(std::string &out, std::string_view value) { out.append(value.data(), value.size()); }
inline void append_arg_fallback(std::string &out, const std::string &value) { out.append(value); }
inline void append_arg_fallback(std::string &out, const char *value) {
    if (value)
        out.append(value);
}
inline void append_arg_fallback(std::string &out, char value) { out.push_back(value); }
inline void append_arg_fallback(std::string &out, bool value) { out.append(value ? "true" : "false"); }

template <std::size_t N> void append_arg_fallback(std::string &out, const char (&value)[N]) {
    std::size_t len = 0;
    while (len < N && value[len] != '\0') {
        ++len;
    }
    out.append(value, len);
}

template <typename T, typename = std::enable_if_t<std::is_arithmetic_v<T> && !std::is_same_v<T, bool>>>
void append_arg_fallback(std::string &out, T value) {
    if constexpr (std::is_integral_v<T>) {
        std::array<char, 64> buffer{};
        const auto result = std::to_chars(buffer.data(), buffer.data() + buffer.size(), value);
        out.append(buffer.data(), static_cast<std::size_t>(result.ptr - buffer.data()));
    } else {
        std::ostringstream stream;
        stream << value;
        out.append(stream.str());
    }
}

template <typename T> struct is_streamable {
    template <typename U>
    static auto test(int) -> decltype(std::declval<std::ostream &>() << std::declval<const U &>(), std::true_type{});
    template <typename> static std::false_type test(...);
    static constexpr bool value = decltype(test<T>(0))::value;
};

template <typename T, typename = std::enable_if_t<
                          !std::is_arithmetic_v<std::decay_t<T>> && !std::is_same_v<std::decay_t<T>, bool> &&
                          !std::is_same_v<std::decay_t<T>, std::string> &&
                          !std::is_convertible_v<const T &, std::string_view> && is_streamable<T>::value>>
void append_arg_fallback(std::string &out, const T &value) {
    std::ostringstream stream;
    stream << value;
    out.append(stream.str());
}

template <
    typename T,
    typename = std::enable_if_t<!std::is_arithmetic_v<std::decay_t<T>> && !std::is_same_v<std::decay_t<T>, bool> &&
                                !std::is_same_v<std::decay_t<T>, std::string> &&
                                !std::is_convertible_v<const T &, std::string_view> && !is_streamable<T>::value>,
    typename = void>
void append_arg_fallback(std::string &out, const T &) {
    out.append("<value>");
}

template <bool UseStdFormat> struct format_backend {
    template <typename T> static void append(std::string &out, T &&value) {
        append_arg_fallback(out, std::forward<T>(value));
    }
};

#if SIMPLE_HTTP_HAS_STD_FORMAT
// Only formats whose std::format rendering is identical to the fallback go
// through <format>; floating point keeps the historical ostream precision and
// arbitrary streamable types have no std::formatter specialization.
template <typename T>
inline constexpr bool std_format_eligible_v =
    std::is_same_v<T, bool> || std::is_same_v<T, char> || std::is_same_v<T, short> ||
    std::is_same_v<T, unsigned short> || std::is_same_v<T, int> || std::is_same_v<T, unsigned int> ||
    std::is_same_v<T, long> || std::is_same_v<T, unsigned long> || std::is_same_v<T, long long> ||
    std::is_same_v<T, unsigned long long> || std::is_same_v<T, std::string> || std::is_same_v<T, std::string_view>;

template <> struct format_backend<true> {
    template <typename T> static void append(std::string &out, T &&value) {
        using U = remove_cvref_t<T>;
        if constexpr (std_format_eligible_v<U>) {
            std::format_to(std::back_inserter(out), "{}", value);
        } else {
            append_arg_fallback(out, std::forward<T>(value));
        }
    }
};
#endif

// Appends the literal run before the next `{}` placeholder, expanding `{{` and
// `}}`. Returns the placeholder's offset, or fmt.size() when there is none
// (stop_at_placeholder=false never stops, so the no-argument overload keeps a
// literal "{}" verbatim, as before).
inline std::size_t append_literal(std::string &out, std::string_view fmt, bool stop_at_placeholder) {
    for (std::size_t i = 0; i < fmt.size(); ++i) {
        const char c = fmt[i];
        if (c == '{' && i + 1 < fmt.size() && fmt[i + 1] == '{') {
            out.push_back('{');
            ++i;
        } else if (c == '}' && i + 1 < fmt.size() && fmt[i + 1] == '}') {
            out.push_back('}');
            ++i;
        } else if (stop_at_placeholder && c == '{' && i + 1 < fmt.size() && fmt[i + 1] == '}') {
            return i;
        } else {
            out.push_back(c);
        }
    }
    return fmt.size();
}

template <bool UseStdFormat> void format_into_impl(std::string &out, std::string_view fmt) {
    (void)append_literal(out, fmt, /*stop_at_placeholder=*/false);
}

template <bool UseStdFormat, typename T, typename... Rest>
void format_into_impl(std::string &out, std::string_view fmt, T &&value, Rest &&...rest) {
    const std::size_t pos = append_literal(out, fmt, /*stop_at_placeholder=*/true);
    if (pos == fmt.size()) {
        // More arguments than placeholders: the extras are intentionally
        // ignored, matching the lenient behaviour the old hand-written
        // messages assumed.
        return;
    }
    format_backend<UseStdFormat>::append(out, std::forward<T>(value));
    format_into_impl<UseStdFormat>(out, fmt.substr(pos + 2), std::forward<Rest>(rest)...);
}

template <typename... Args> void format_into(std::string &out, std::string_view fmt, Args &&...args) {
    format_into_impl<(SIMPLE_HTTP_HAS_STD_FORMAT != 0)>(out, fmt, std::forward<Args>(args)...);
}

template <bool UseStdFormat, typename... Args> std::string format_impl(std::string_view fmt, Args &&...args) {
    std::string out;
    out.reserve(fmt.size() + 32);
    format_into_impl<UseStdFormat>(out, fmt, std::forward<Args>(args)...);
    return out;
}

} // namespace detail

template <typename... Args> std::string format(std::string_view fmt, Args &&...args) {
    return detail::format_impl<(SIMPLE_HTTP_HAS_STD_FORMAT != 0)>(fmt, std::forward<Args>(args)...);
}

} // namespace simple_http

#pragma once

// Request-body / parameter validation: the glaze-free core.
//
// This header provides the result types, the ValidationContext, the sidecar
// `Rules<T>` customization point, and the built-in field rule predicates.
// Types opt into declarative validation with glaze `glz::schema` annotations
// plus, for rules JSON Schema cannot express, a `Rules<T>` specialization.
// The glaze-aware traversal and `validate<T>()` live in validation_rules.h;
// builds without glaze can still use `validate_rules<T>()` for sidecar rules.
//
//     struct CreateUser {
//         std::string password;
//         std::string confirm;
//     };
//     template <> struct simple_http::Rules<CreateUser> {
//         static constexpr auto fields = std::tuple{
//             simple_http::rule(&CreateUser::confirm, "confirm",
//                               simple_http::must_match(&CreateUser::password)),
//         };
//     };
//
// Validation is synchronous CPU work on the connection's executor thread and
// must not perform blocking I/O. Custom rules and schema callbacks run under
// the same concurrency model as handlers: callbacks are shared by all worker
// threads, so they must be stateless or synchronize any shared mutable state,
// and must not retain the ValidationContext or Request across calls.

#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <initializer_list>
#include <list>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include "simple_http/core/ip.h"
#include "simple_http/core/json_escape.h"

namespace simple_http {

struct Request;

// One field-level validation failure. `path` is a dotted/indexed JSON path
// ("items[0].sku", "meta[key]"), `code` is a stable machine-readable token,
// `message` is a human-readable English default, and `params` carries rule
// thresholds/parameters (never the submitted value by default).
struct FieldError {
    std::string path;
    std::string code;
    std::string message;
    std::vector<std::pair<std::string, std::string>> params;
};

// The result of a validation: an empty error list means success. `truncated`
// is set when the configured maximum error count dropped further errors.
struct ValidationResult {
    std::vector<FieldError> errors;
    bool truncated = false;
    std::size_t max_errors = 100;

    [[nodiscard]] bool ok() const noexcept { return errors.empty() && !truncated; }
    [[nodiscard]] bool has_value() const noexcept { return ok(); }
    [[nodiscard]] explicit operator bool() const noexcept { return ok(); }

    void add(std::string path, std::string code, std::string message,
             std::vector<std::pair<std::string, std::string>> params = {}) {
        if (errors.size() >= max_errors) {
            truncated = true;
            return;
        }
        errors.push_back(FieldError{std::move(path), std::move(code), std::move(message), std::move(params)});
    }

    void merge(ValidationResult other) {
        truncated = truncated || other.truncated;
        for (auto &error : other.errors) {
            add(std::move(error.path), std::move(error.code), std::move(error.message), std::move(error.params));
        }
    }
};

// Runtime knobs for one validation pass. `request` is the request currently
// being extracted (null when validating outside a request); it is only valid
// on the connection's executor thread and must not be retained.
struct ValidationContext {
    Request *request = nullptr;
    std::size_t max_errors = 100;
    std::size_t max_depth = 24;
    std::size_t max_items = 10000;
};

namespace detail {

template <typename T> inline constexpr bool always_false_v = false;

inline std::string join_path(std::string_view prefix, std::string_view name) {
    if (prefix.empty()) {
        return std::string{name};
    }
    std::string out{prefix};
    out.push_back('.');
    out += name;
    return out;
}

inline std::string index_path(const std::string &prefix, std::size_t index) {
    std::string out = prefix;
    out.push_back('[');
    out += std::to_string(index);
    out.push_back(']');
    return out;
}

inline std::string key_path(const std::string &prefix, std::string_view key) {
    std::string out = prefix;
    out.push_back('[');
    out += key;
    out.push_back(']');
    return out;
}

inline void push_error(ValidationResult &result, const FieldError &error) {
    if (result.errors.size() >= result.max_errors) {
        result.truncated = true;
        return;
    }
    result.errors.push_back(error);
}

// --- type traits used by rules and the glaze traversal -----------------------

template <typename T> struct is_std_optional : std::false_type {};
template <typename T> struct is_std_optional<std::optional<T>> : std::true_type {};
template <typename T> struct is_std_unique_ptr : std::false_type {};
template <typename T, typename D> struct is_std_unique_ptr<std::unique_ptr<T, D>> : std::true_type {};
template <typename T> struct is_std_shared_ptr : std::false_type {};
template <typename T> struct is_std_shared_ptr<std::shared_ptr<T>> : std::true_type {};

template <typename T> struct nullable_traits {
    static constexpr bool value = false;
};
template <typename T> struct nullable_traits<std::optional<T>> {
    static constexpr bool value = true;
    using type = T;
};
template <typename T, typename D> struct nullable_traits<std::unique_ptr<T, D>> {
    static constexpr bool value = true;
    using type = T;
};
template <typename T> struct nullable_traits<std::shared_ptr<T>> {
    static constexpr bool value = true;
    using type = T;
};
template <typename T> struct nullable_traits<T *> {
    static constexpr bool value = true;
    using type = T;
};

template <typename T>
inline constexpr bool is_string_like_v =
    std::is_same_v<std::remove_cvref_t<T>, std::string> || std::is_same_v<std::remove_cvref_t<T>, std::string_view>;

template <typename T> struct is_std_vector : std::false_type {};
template <typename T, typename A> struct is_std_vector<std::vector<T, A>> : std::true_type {};
template <typename T> struct is_validation_array : std::false_type {};
template <typename T, std::size_t N> struct is_validation_array<std::array<T, N>> : std::true_type {};
template <typename T> struct is_std_deque : std::false_type {};
template <typename T, typename A> struct is_std_deque<std::deque<T, A>> : std::true_type {};
template <typename T> struct is_std_list : std::false_type {};
template <typename T, typename A> struct is_std_list<std::list<T, A>> : std::true_type {};
template <typename T> struct is_std_set : std::false_type {};
template <typename T, typename C, typename A> struct is_std_set<std::set<T, C, A>> : std::true_type {};
template <typename T> struct is_std_unordered_set : std::false_type {};
template <typename T, typename H, typename E, typename A>
struct is_std_unordered_set<std::unordered_set<T, H, E, A>> : std::true_type {};
template <typename T> struct is_std_map : std::false_type {};
template <typename K, typename V, typename C, typename A> struct is_std_map<std::map<K, V, C, A>> : std::true_type {};
template <typename T> struct is_std_unordered_map : std::false_type {};
template <typename K, typename V, typename H, typename E, typename A>
struct is_std_unordered_map<std::unordered_map<K, V, H, E, A>> : std::true_type {};
template <typename T> struct is_std_pair : std::false_type {};
template <typename A, typename B> struct is_std_pair<std::pair<A, B>> : std::true_type {};
template <typename T> struct is_std_variant : std::false_type {};
template <typename... A> struct is_std_variant<std::variant<A...>> : std::true_type {};

template <typename T> struct is_map_like : std::false_type {};
template <typename K, typename V, typename C, typename A> struct is_map_like<std::map<K, V, C, A>> : std::true_type {};
template <typename K, typename V, typename H, typename E, typename A>
struct is_map_like<std::unordered_map<K, V, H, E, A>> : std::true_type {};

template <typename T> struct is_set_like : std::false_type {};
template <typename T, typename C, typename A> struct is_set_like<std::set<T, C, A>> : std::true_type {};
template <typename T, typename H, typename E, typename A>
struct is_set_like<std::unordered_set<T, H, E, A>> : std::true_type {};

template <typename T>
inline constexpr bool is_sequence_v = is_std_vector<T>::value || is_validation_array<T>::value ||
                                      is_std_deque<T>::value || is_std_list<T>::value || is_set_like<T>::value;

template <typename T> inline constexpr bool is_map_v = is_map_like<T>::value;

// --- UTF-8 helpers -----------------------------------------------------------

inline bool utf8_valid(std::string_view text) noexcept {
    std::size_t i = 0;
    while (i < text.size()) {
        const auto c0 = static_cast<unsigned char>(text[i]);
        if (c0 < 0x80) {
            ++i;
            continue;
        }
        std::size_t length = 0;
        std::uint32_t cp = 0;
        if ((c0 & 0xE0) == 0xC0) {
            length = 2;
            cp = c0 & 0x1F;
            if (cp == 0) {
                return false;
            }
        } else if ((c0 & 0xF0) == 0xE0) {
            length = 3;
            cp = c0 & 0x0F;
        } else if ((c0 & 0xF8) == 0xF0) {
            length = 4;
            cp = c0 & 0x07;
        } else {
            return false;
        }
        if (i + length > text.size()) {
            return false;
        }
        for (std::size_t k = 1; k < length; ++k) {
            const auto c = static_cast<unsigned char>(text[i + k]);
            if ((c & 0xC0) != 0x80) {
                return false;
            }
            cp = (cp << 6) | (c & 0x3F);
        }
        if ((length == 2 && cp < 0x80) || (length == 3 && cp < 0x800) || (length == 4 && cp < 0x10000) ||
            cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
            return false;
        }
        i += length;
    }
    return true;
}

inline std::size_t utf8_codepoint_count(std::string_view text) noexcept {
    std::size_t count = 0;
    for (const char c : text) {
        if ((static_cast<unsigned char>(c) & 0xC0) != 0x80) {
            ++count;
        }
    }
    return count;
}

template <typename Fn> bool utf8_for_each(std::string_view text, Fn &&fn) noexcept {
    std::size_t i = 0;
    while (i < text.size()) {
        const auto c0 = static_cast<unsigned char>(text[i]);
        std::size_t length = 0;
        std::uint32_t cp = 0;
        if (c0 < 0x80) {
            length = 1;
            cp = c0;
        } else if ((c0 & 0xE0) == 0xC0) {
            length = 2;
            cp = c0 & 0x1F;
            if (cp == 0) {
                return false;
            }
        } else if ((c0 & 0xF0) == 0xE0) {
            length = 3;
            cp = c0 & 0x0F;
        } else if ((c0 & 0xF8) == 0xF0) {
            length = 4;
            cp = c0 & 0x07;
        } else {
            return false;
        }
        if (i + length > text.size()) {
            return false;
        }
        for (std::size_t k = 1; k < length; ++k) {
            const auto c = static_cast<unsigned char>(text[i + k]);
            if ((c & 0xC0) != 0x80) {
                return false;
            }
            cp = (cp << 6) | (c & 0x3F);
        }
        if ((length == 2 && cp < 0x80) || (length == 3 && cp < 0x800) || (length == 4 && cp < 0x10000) ||
            cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
            return false;
        }
        if (!fn(cp)) {
            return true;
        }
        i += length;
    }
    return true;
}

// Returns true when the container has `key`; string keys and sets/maps are
// supported, other key types fall back to a linear scan when comparable.
template <typename Container> bool container_has_key(const Container &container, std::string_view key) {
    using Key = typename Container::key_type;
    if constexpr (std::is_constructible_v<Key, std::string_view>) {
        return container.find(Key{key}) != container.end();
    } else if constexpr (requires { container.find(key); }) {
        return container.find(key) != container.end();
    } else {
        for (const auto &item : container) {
            if constexpr (requires { item.first; }) {
                if constexpr (requires { item.first == key; }) {
                    if (item.first == key) {
                        return true;
                    }
                }
            } else {
                if constexpr (requires { item == key; }) {
                    if (item == key) {
                        return true;
                    }
                }
            }
        }
        return false;
    }
}

// --- RFC 3986 / host / URL helpers (glaze-free) -------------------------------

inline bool is_ascii_alnum(unsigned char c) noexcept {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

inline bool is_ascii_digit(unsigned char c) noexcept { return c >= '0' && c <= '9'; }

inline bool ascii_iequals(std::string_view lhs, std::string_view rhs) noexcept {
    if (lhs.size() != rhs.size()) {
        return false;
    }
    for (std::size_t i = 0; i < lhs.size(); ++i) {
        char a = lhs[i];
        char b = rhs[i];
        if (a >= 'A' && a <= 'Z') {
            a = static_cast<char>(a - 'A' + 'a');
        }
        if (b >= 'A' && b <= 'Z') {
            b = static_cast<char>(b - 'A' + 'a');
        }
        if (a != b) {
            return false;
        }
    }
    return true;
}

inline bool parse_uint_digits(std::string_view text, std::size_t pos, std::size_t count, unsigned &out) {
    if (pos + count > text.size()) {
        return false;
    }
    unsigned value = 0;
    for (std::size_t i = 0; i < count; ++i) {
        const char c = text[pos + i];
        if (c < '0' || c > '9') {
            return false;
        }
        value = value * 10 + static_cast<unsigned>(c - '0');
    }
    out = value;
    return true;
}

inline bool valid_hostname(std::string_view text, bool allow_non_ascii) {
    if (text.empty() || text.size() > 253) {
        return false;
    }
    if (text.back() == '.') {
        text.remove_suffix(1);
    }
    if (text.empty()) {
        return false;
    }
    std::size_t label_length = 0;
    bool label_ends_hyphen = false;
    for (const char raw : text) {
        const auto c = static_cast<unsigned char>(raw);
        if (c == '.') {
            if (label_length == 0 || label_length > 63 || label_ends_hyphen) {
                return false;
            }
            label_length = 0;
            label_ends_hyphen = false;
            continue;
        }
        if (c == '-') {
            if (label_length == 0) {
                return false;
            }
            ++label_length;
            label_ends_hyphen = true;
        } else if (c >= 0x80) {
            if (!allow_non_ascii) {
                return false;
            }
            ++label_length;
            label_ends_hyphen = false;
        } else if (is_ascii_alnum(c)) {
            ++label_length;
            label_ends_hyphen = false;
        } else {
            return false;
        }
        if (label_length > 63) {
            return false;
        }
    }
    return !(label_length == 0 || label_length > 63 || label_ends_hyphen);
}

inline bool valid_pct_encoded(std::string_view text, std::size_t &pos) {
    if (pos + 2 >= text.size()) {
        return false;
    }
    const auto hi = static_cast<unsigned char>(text[pos + 1]);
    const auto lo = static_cast<unsigned char>(text[pos + 2]);
    const auto is_hex = [](unsigned char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
    };
    if (!is_hex(hi) || !is_hex(lo)) {
        return false;
    }
    pos += 3;
    return true;
}

inline bool valid_uri_chars(std::string_view text, bool allow_non_ascii) {
    if (!utf8_valid(text)) {
        return false;
    }
    std::size_t pos = 0;
    while (pos < text.size()) {
        const auto c = static_cast<unsigned char>(text[pos]);
        if (c == '%') {
            if (!valid_pct_encoded(text, pos)) {
                return false;
            }
            continue;
        }
        if (c >= 0x80) {
            if (!allow_non_ascii) {
                return false;
            }
            ++pos;
            continue;
        }
        const bool unreserved = is_ascii_alnum(c) || c == '-' || c == '.' || c == '_' || c == '~';
        const bool gen_delim = c == ':' || c == '/' || c == '?' || c == '#' || c == '[' || c == ']' || c == '@';
        const bool sub_delim = c == '!' || c == '$' || c == '&' || c == '\'' || c == '(' || c == ')' || c == '*' ||
                               c == '+' || c == ',' || c == ';' || c == '=';
        if (!(unreserved || gen_delim || sub_delim)) {
            return false;
        }
        ++pos;
    }
    return true;
}

inline bool valid_uri_authority(std::string_view authority, bool allow_non_ascii) {
    const std::size_t at = authority.find('@');
    if (at != std::string_view::npos && authority.find('@', at + 1) != std::string_view::npos) {
        return false;
    }
    if (at != std::string_view::npos) {
        const std::string_view userinfo = authority.substr(0, at);
        for (std::size_t i = 0; i < userinfo.size();) {
            const auto c = static_cast<unsigned char>(userinfo[i]);
            if (c == '%') {
                if (!valid_pct_encoded(userinfo, i)) {
                    return false;
                }
                continue;
            }
            if (c >= 0x80) {
                if (!allow_non_ascii) {
                    return false;
                }
                ++i;
                continue;
            }
            const bool allowed = is_ascii_alnum(c) || c == '-' || c == '.' || c == '_' || c == '~' || c == '!' ||
                                 c == '$' || c == '&' || c == '\'' || c == '(' || c == ')' || c == '*' || c == '+' ||
                                 c == ',' || c == ';' || c == '=' || c == ':';
            if (!allowed) {
                return false;
            }
            ++i;
        }
    }
    const std::string_view hostport = at == std::string_view::npos ? authority : authority.substr(at + 1);
    if (hostport.empty()) {
        return true;
    }
    if (hostport.front() == '[') {
        const std::size_t close = hostport.find(']');
        if (close == std::string_view::npos) {
            return false;
        }
        const std::string_view inner = hostport.substr(1, close - 1);
        bool literal_ok = false;
        if (const auto ip = parse_ip(inner); ip.has_value() && ip->size == 16) {
            literal_ok = true;
        } else if (inner.size() >= 4 && (inner[0] == 'v' || inner[0] == 'V')) {
            // IPvFuture = "v" 1*HEXDIG "." 1*( unreserved / sub-delims / ":" )
            std::size_t dot = 1;
            while (dot < inner.size()) {
                const auto c = static_cast<unsigned char>(inner[dot]);
                const bool hex = is_ascii_digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
                if (!hex) {
                    break;
                }
                ++dot;
            }
            if (dot > 1 && dot < inner.size() && inner[dot] == '.' && dot + 1 < inner.size()) {
                literal_ok = true;
                for (std::size_t i = dot + 1; i < inner.size(); ++i) {
                    const auto c = static_cast<unsigned char>(inner[i]);
                    const bool allowed = is_ascii_alnum(c) || c == '-' || c == '.' || c == '_' || c == '~' ||
                                         c == '!' || c == '$' || c == '&' || c == '\'' || c == '(' || c == ')' ||
                                         c == '*' || c == '+' || c == ',' || c == ';' || c == '=' || c == ':';
                    if (!allowed) {
                        literal_ok = false;
                        break;
                    }
                }
            }
        }
        if (!literal_ok) {
            return false;
        }
        const std::string_view rest = hostport.substr(close + 1);
        if (!rest.empty()) {
            if (rest.front() != ':') {
                return false;
            }
            for (const char c : rest.substr(1)) {
                if (!is_ascii_digit(static_cast<unsigned char>(c))) {
                    return false;
                }
            }
        }
        return true;
    }
    if (hostport.find('[') != std::string_view::npos || hostport.find(']') != std::string_view::npos) {
        return false;
    }
    std::string_view host = hostport;
    if (const std::size_t colon = hostport.rfind(':'); colon != std::string_view::npos) {
        const std::string_view port = hostport.substr(colon + 1);
        for (const char c : port) {
            if (!is_ascii_digit(static_cast<unsigned char>(c))) {
                return false;
            }
        }
        host = hostport.substr(0, colon);
    }
    for (std::size_t i = 0; i < host.size();) {
        const auto c = static_cast<unsigned char>(host[i]);
        if (c == '%') {
            if (!valid_pct_encoded(host, i)) {
                return false;
            }
            continue;
        }
        if (c >= 0x80) {
            if (!allow_non_ascii) {
                return false;
            }
            ++i;
            continue;
        }
        const bool allowed = is_ascii_alnum(c) || c == '-' || c == '.' || c == '_' || c == '~' || c == '!' ||
                             c == '$' || c == '&' || c == '\'' || c == '(' || c == ')' || c == '*' || c == '+' ||
                             c == ',' || c == ';' || c == '=';
        if (!allowed) {
            return false;
        }
        ++i;
    }
    return true;
}

// scheme ":" is required for URI, optional for URI-reference.
inline bool valid_uri_reference(std::string_view text, bool require_scheme, bool allow_non_ascii) {
    if (!valid_uri_chars(text, allow_non_ascii)) {
        return false;
    }
    const std::size_t hash = text.find('#');
    if (hash != std::string_view::npos && text.find('#', hash + 1) != std::string_view::npos) {
        return false;
    }
    const std::string_view before_fragment = text.substr(0, hash == std::string_view::npos ? text.size() : hash);
    const std::string_view fragment = hash == std::string_view::npos ? std::string_view{} : text.substr(hash + 1);
    if (fragment.find('[') != std::string_view::npos || fragment.find(']') != std::string_view::npos) {
        return false;
    }
    // Locate the first delimiter; a ':' before it introduces a scheme.
    const std::size_t first_delim = text.find_first_of("/?#");
    const std::size_t colon = text.find(':');
    const bool has_scheme =
        colon != std::string_view::npos && (first_delim == std::string_view::npos || colon < first_delim);
    if (require_scheme && !has_scheme) {
        return false;
    }
    if (has_scheme) {
        if (colon == 0) {
            return false;
        }
        const std::string_view scheme = text.substr(0, colon);
        const auto first = static_cast<unsigned char>(scheme[0]);
        if (!((first >= 'a' && first <= 'z') || (first >= 'A' && first <= 'Z'))) {
            return false;
        }
        for (std::size_t i = 1; i < scheme.size(); ++i) {
            const auto c = static_cast<unsigned char>(scheme[i]);
            if (!(is_ascii_alnum(c) || c == '+' || c == '-' || c == '.')) {
                return false;
            }
        }
    } else if (require_scheme) {
        return false;
    }
    const std::string_view rest = has_scheme ? before_fragment.substr(colon + 1) : before_fragment;
    std::string_view tail = rest;
    if (rest.size() >= 2 && rest[0] == '/' && rest[1] == '/') {
        const std::size_t auth_end = rest.find_first_of("/?", 2);
        const std::string_view authority =
            rest.substr(2, auth_end == std::string_view::npos ? std::string_view::npos : auth_end - 2);
        if (!valid_uri_authority(authority, allow_non_ascii)) {
            return false;
        }
        tail = auth_end == std::string_view::npos ? std::string_view{} : rest.substr(auth_end);
    }
    if (tail.find('[') != std::string_view::npos || tail.find(']') != std::string_view::npos) {
        return false;
    }
    if (!has_scheme) {
        // A relative reference's first path segment must not contain a ':'.
        const std::size_t end = first_delim == std::string_view::npos ? text.size() : first_delim;
        return text.substr(0, end).find(':') == std::string_view::npos;
    }
    return true;
}

inline bool valid_absolute_url(std::string_view text) {
    if (!valid_uri_reference(text, /*require_scheme=*/true, /*allow_non_ascii=*/false)) {
        return false;
    }
    const std::size_t colon = text.find(':');
    if (colon == std::string_view::npos || colon == 0) {
        return false;
    }
    const std::string_view scheme = text.substr(0, colon);
    const bool special = ascii_iequals(scheme, "http") || ascii_iequals(scheme, "https") ||
                         ascii_iequals(scheme, "ws") || ascii_iequals(scheme, "wss") || ascii_iequals(scheme, "ftp") ||
                         ascii_iequals(scheme, "ftps");
    if (!special) {
        return true; // opaque absolute URLs such as mailto: or urn:
    }
    if (colon + 2 >= text.size() || text[colon + 1] != '/' || text[colon + 2] != '/') {
        return false;
    }
    const std::string_view rest = text.substr(colon + 3);
    const std::size_t end = rest.find_first_of("/?#");
    const std::string_view authority = rest.substr(0, end);
    if (authority.empty()) {
        return false;
    }
    std::string_view hostport = authority;
    if (const auto at = authority.rfind('@'); at != std::string_view::npos) {
        hostport = authority.substr(at + 1);
    }
    if (hostport.empty()) {
        return false;
    }
    const auto valid_port = [](std::string_view port) {
        if (port.empty() || port.size() > 5) {
            return false;
        }
        unsigned value = 0;
        if (!parse_uint_digits(port, 0, port.size(), value)) {
            return false;
        }
        return value <= 65535;
    };
    if (hostport.front() == '[') {
        const std::size_t close = hostport.find(']');
        if (close == std::string_view::npos) {
            return false;
        }
        const auto ip = parse_ip(hostport.substr(1, close - 1));
        if (!ip.has_value() || ip->size != 16) {
            return false;
        }
        if (close + 1 < hostport.size()) {
            if (hostport[close + 1] != ':' || !valid_port(hostport.substr(close + 2))) {
                return false;
            }
        }
        return true;
    }
    std::string_view host = hostport;
    if (const auto port_sep = hostport.rfind(':'); port_sep != std::string_view::npos) {
        if (!valid_port(hostport.substr(port_sep + 1))) {
            return false;
        }
        host = hostport.substr(0, port_sep);
    }
    return !host.empty() && valid_hostname(host, false);
}

} // namespace detail

// --- Rules<T> sidecar rules --------------------------------------------------

// Primary template is empty: a type opts in by specializing it with `fields`
// (a tuple of `rule(...)` values) and/or a static `schema(value, ctx, out)`
// callback. Callbacks run on the connection's executor thread and may be
// invoked concurrently from multiple workers; keep them stateless or
// synchronized and never store the context/request.
template <typename T> struct Rules {};

namespace detail {

template <typename T>
concept has_rules_fields = requires { Rules<T>::fields; };

template <typename T>
concept has_rules_schema = requires(const T &value, const ValidationContext &ctx, ValidationResult &out) {
    Rules<T>::schema(value, ctx, out);
};

} // namespace detail

// --- built-in field rules ----------------------------------------------------

// Rule callable contract: `operator()(const Owner &, const Value &, const ValidationContext &)`
// returning `std::optional<FieldError>`. A returned error with an empty `path`
// gets the field's path filled in by the framework.

struct RuleContains {
    std::string value;

    template <typename Owner, typename Value>
    std::optional<FieldError> operator()(const Owner &, const Value &field_value, const ValidationContext &) const {
        using D = std::remove_cvref_t<Value>;
        if constexpr (detail::is_string_like_v<D>) {
            if (std::string_view{field_value}.find(value) == std::string_view::npos) {
                return FieldError{"", "contains", "must contain the required value", {{"value", value}}};
            }
            return std::nullopt;
        } else if constexpr (detail::is_map_like<D>::value || detail::is_set_like<D>::value) {
            if (!detail::container_has_key(field_value, value)) {
                return FieldError{"", "contains", "must contain the required key", {{"key", value}}};
            }
            return std::nullopt;
        } else {
            static_assert(detail::always_false_v<D>, "contains rule requires a string, map or set field");
        }
    }
};

constexpr RuleContains contains(std::string value) { return RuleContains{std::move(value)}; }

struct RuleDoesNotContain {
    std::string value;

    template <typename Owner, typename Value>
    std::optional<FieldError> operator()(const Owner &, const Value &field_value, const ValidationContext &) const {
        using D = std::remove_cvref_t<Value>;
        if constexpr (detail::is_string_like_v<D>) {
            if (std::string_view{field_value}.find(value) != std::string_view::npos) {
                return FieldError{"", "does_not_contain", "must not contain the forbidden value", {{"value", value}}};
            }
            return std::nullopt;
        } else if constexpr (detail::is_map_like<D>::value || detail::is_set_like<D>::value) {
            if (detail::container_has_key(field_value, value)) {
                return FieldError{"", "does_not_contain", "must not contain the forbidden key", {{"key", value}}};
            }
            return std::nullopt;
        } else {
            static_assert(detail::always_false_v<D>, "does_not_contain rule requires a string, map or set field");
        }
    }
};

constexpr RuleDoesNotContain does_not_contain(std::string value) { return RuleDoesNotContain{std::move(value)}; }

template <typename MemberPtr> struct RuleMustMatch {
    MemberPtr other;

    template <typename Owner, typename Value>
    std::optional<FieldError> operator()(const Owner &owner, const Value &field_value,
                                         const ValidationContext &) const {
        const auto &expected = owner.*other;
        if constexpr (detail::nullable_traits<std::remove_cvref_t<decltype(expected)>>::value) {
            if (!static_cast<bool>(expected) || !(field_value == *expected)) {
                return FieldError{"", "must_match", "must match the referenced field", {}};
            }
        } else if (!(field_value == expected)) {
            return FieldError{"", "must_match", "must match the referenced field", {}};
        }
        return std::nullopt;
    }
};

template <typename MemberPtr> constexpr auto must_match(MemberPtr member) { return RuleMustMatch<MemberPtr>{member}; }

struct RuleNonControlCharacter {
    template <typename Owner, typename Value>
    std::optional<FieldError> operator()(const Owner &, const Value &field_value, const ValidationContext &) const {
        using D = std::remove_cvref_t<Value>;
        if constexpr (detail::is_string_like_v<D>) {
            bool has_control = false;
            const bool valid = detail::utf8_for_each(std::string_view{field_value}, [&](std::uint32_t cp) {
                if (cp <= 0x1F || (cp >= 0x7F && cp <= 0x9F)) {
                    has_control = true;
                    return false;
                }
                return true;
            });
            if (!valid) {
                return FieldError{"", "invalid_utf8", "must be valid UTF-8", {}};
            }
            if (has_control) {
                return FieldError{"", "non_control_character", "must not contain control characters", {}};
            }
            return std::nullopt;
        } else {
            static_assert(detail::always_false_v<D>, "non_control_character rule requires a string field");
        }
    }
};

inline constexpr RuleNonControlCharacter non_control_character{};

struct RuleCreditCard {
    template <typename Owner, typename Value>
    std::optional<FieldError> operator()(const Owner &, const Value &field_value, const ValidationContext &) const {
        using D = std::remove_cvref_t<Value>;
        if constexpr (detail::is_string_like_v<D>) {
            std::string digits;
            for (const char c : std::string_view{field_value}) {
                if (c == ' ' || c == '-') {
                    continue;
                }
                if (c < '0' || c > '9') {
                    return FieldError{"", "credit_card", "must be a valid credit card number", {}};
                }
                digits.push_back(c);
            }
            if (digits.size() < 12 || digits.size() > 19) {
                return FieldError{"", "credit_card", "must be a valid credit card number", {}};
            }
            int sum = 0;
            bool double_digit = false;
            for (auto it = digits.rbegin(); it != digits.rend(); ++it) {
                int digit = *it - '0';
                if (double_digit) {
                    digit *= 2;
                    if (digit > 9) {
                        digit -= 9;
                    }
                }
                sum += digit;
                double_digit = !double_digit;
            }
            if (sum % 10 != 0) {
                return FieldError{"", "credit_card", "must be a valid credit card number", {}};
            }
            return std::nullopt;
        } else {
            static_assert(detail::always_false_v<D>, "credit_card rule requires a string field");
        }
    }
};

inline constexpr RuleCreditCard credit_card{};

// Sidecar absolute-URL rule (RFC 3986 + host/port checks for special
// schemes). JSON Schema `format = uri` / `uri-reference` remain separate.
struct RuleUrl {
    template <typename Owner, typename Value>
    std::optional<FieldError> operator()(const Owner &, const Value &field_value, const ValidationContext &) const {
        using D = std::remove_cvref_t<Value>;
        if constexpr (detail::is_string_like_v<D>) {
            if (!detail::valid_absolute_url(std::string_view{field_value})) {
                return FieldError{"", "url", "must be a valid URL", {}};
            }
            return std::nullopt;
        } else {
            static_assert(detail::always_false_v<D>, "url rule requires a string field");
        }
    }
};

inline constexpr RuleUrl url{};

template <typename Fn> struct RuleCustom {
    Fn fn;

    template <typename Owner, typename Value>
    std::optional<FieldError> operator()(const Owner &owner, const Value &field_value,
                                         const ValidationContext &ctx) const {
        if constexpr (requires {
                          { fn(field_value, ctx) } -> std::convertible_to<std::optional<FieldError>>;
                      }) {
            return fn(field_value, ctx);
        } else if constexpr (requires {
                                 { fn(owner, field_value, ctx) } -> std::convertible_to<std::optional<FieldError>>;
                             }) {
            return fn(owner, field_value, ctx);
        } else {
            static_assert(detail::always_false_v<Fn>,
                          "custom rule callback must return std::optional<FieldError> and accept "
                          "(value, ctx) or (owner, value, ctx)");
        }
    }
};

template <typename Fn> constexpr auto custom(Fn fn) { return RuleCustom<std::decay_t<Fn>>{std::move(fn)}; }

// One field rule binding: member pointer + explicit JSON field name + rules.
template <typename Owner, typename Value, typename... Rs> struct FieldRule {
    Value Owner::*member;
    std::string_view name;
    std::tuple<Rs...> rules;
    std::string code_override;
    std::string message_override;

    [[nodiscard]] constexpr FieldRule code(std::string value) const {
        FieldRule copy = *this;
        copy.code_override = std::move(value);
        return copy;
    }

    [[nodiscard]] constexpr FieldRule message(std::string value) const {
        FieldRule copy = *this;
        copy.message_override = std::move(value);
        return copy;
    }
};

template <typename Owner, typename Value, typename... Rs>
constexpr auto rule(Value Owner::*member, std::string_view name, Rs... rules) {
    return FieldRule<Owner, Value, std::decay_t<Rs>...>{
        member, name, std::tuple<std::decay_t<Rs>...>{std::move(rules)...}, {}, {}};
}

namespace detail {

template <typename Owner, typename Value, typename... Rs>
void apply_field_rule(const FieldRule<Owner, Value, Rs...> &field_rule, const Owner &owner,
                      const ValidationContext &ctx, ValidationResult &out, const std::string &path) {
    const Value &field_value = owner.*(field_rule.member);
    const std::string field_path = join_path(path, field_rule.name);
    const auto run_rules = [&](const auto &value) {
        const auto apply_one = [&](const auto &rule_value) {
            using R = std::decay_t<decltype(rule_value)>;
            if constexpr (requires { rule_value(owner, value, ctx); }) {
                auto error = rule_value(owner, value, ctx);
                if (error) {
                    if (error->path.empty()) {
                        error->path = field_path;
                    }
                    if (!field_rule.code_override.empty()) {
                        error->code = field_rule.code_override;
                    }
                    if (!field_rule.message_override.empty()) {
                        error->message = field_rule.message_override;
                    }
                    if (error->code.empty()) {
                        error->code = "custom";
                    }
                    if (error->message.empty()) {
                        error->message = "invalid value";
                    }
                    push_error(out, *error);
                }
            } else {
                static_assert(always_false_v<R>, "rule callable does not accept (owner, value, context)");
            }
        };
        std::apply([&](const auto &...rule_value) { (apply_one(rule_value), ...); }, field_rule.rules);
    };
    if constexpr (nullable_traits<std::remove_cvref_t<Value>>::value) {
        if (!static_cast<bool>(field_value)) {
            return; // absent nullable field: internal rules are skipped
        }
        run_rules(*field_value);
    } else {
        run_rules(field_value);
    }
}

template <typename T>
void apply_rules_fields(const T &value, const ValidationContext &ctx, ValidationResult &out, const std::string &path) {
    if constexpr (has_rules_fields<T>) {
        const auto &fields = Rules<T>::fields;
        using Fields = std::remove_cvref_t<decltype(fields)>;
        constexpr std::size_t count = std::tuple_size_v<Fields>;
        [&]<std::size_t... I>(std::index_sequence<I...>) {
            (apply_field_rule(std::get<I>(fields), value, ctx, out, path), ...);
        }(std::make_index_sequence<count>{});
    }
}

template <typename T>
void apply_rules_schema(const T &value, const ValidationContext &ctx, ValidationResult &out, const std::string &path) {
    if constexpr (has_rules_schema<T>) {
        ValidationResult nested;
        const std::size_t remaining = out.errors.size() < out.max_errors ? out.max_errors - out.errors.size() : 0;
        if (remaining == 0) {
            out.truncated = true;
            return;
        }
        nested.max_errors = remaining;
        Rules<T>::schema(value, ctx, nested);
        if (nested.truncated) {
            out.truncated = true;
        }
        for (auto &error : nested.errors) {
            if (!path.empty()) {
                error.path = error.path.empty() ? path : join_path(path, error.path);
            }
            push_error(out, error);
        }
    }
}

} // namespace detail

// Glaze-free validation entry point: applies `Rules<T>` only. With glaze,
// `validation_rules.h` additionally exposes `validate<T>()`, which also walks
// `glz::schema` annotations through reflection.
template <typename T> ValidationResult validate_rules(const T &value, const ValidationContext &ctx = {}) {
    ValidationResult out;
    out.max_errors = ctx.max_errors;
    if constexpr (detail::has_rules_fields<T> || detail::has_rules_schema<T>) {
        const std::size_t before = out.errors.size();
        detail::apply_rules_fields(value, ctx, out, {});
        if (out.errors.size() == before && !out.truncated) {
            detail::apply_rules_schema(value, ctx, out, {});
        }
    }
    return out;
}

// Renders field errors as the `details` JSON value of the error envelope:
// an array of {"path","code","message","params"} objects, with `params`
// omitted when empty. When the error cap was reached a final
// too_many_errors marker is appended.
inline std::string field_errors_json(const ValidationResult &result) {
    std::string out = "[";
    bool first = true;
    const auto emit = [&](const FieldError &error) {
        if (!first) {
            out.push_back(',');
        }
        first = false;
        out += "{\"path\":\"";
        detail::json_escape_into(out, error.path);
        out += "\",\"code\":\"";
        detail::json_escape_into(out, error.code);
        out += "\",\"message\":\"";
        detail::json_escape_into(out, error.message);
        out.push_back('"');
        if (!error.params.empty()) {
            out += ",\"params\":{";
            bool first_param = true;
            for (const auto &[key, value] : error.params) {
                if (!first_param) {
                    out.push_back(',');
                }
                first_param = false;
                out.push_back('"');
                detail::json_escape_into(out, key);
                out += "\":\"";
                detail::json_escape_into(out, value);
                out.push_back('"');
            }
            out.push_back('}');
        }
        out.push_back('}');
    };
    for (const auto &error : result.errors) {
        emit(error);
    }
    if (result.truncated) {
        emit(FieldError{"", "too_many_errors", "additional errors omitted", {}});
    }
    out.push_back(']');
    return out;
}

inline std::string field_errors_json(const std::vector<FieldError> &errors) {
    ValidationResult result;
    result.errors = errors;
    return field_errors_json(result);
}

} // namespace simple_http

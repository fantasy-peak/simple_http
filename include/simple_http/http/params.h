#pragma once

// Typed request-parameter extraction for the coroutine-native backend: turn a
// struct's field names into the template route's `{name}` captures (Path) or the
// query-string keys (Query), parsing each value into its field's type with glaze
// reflection.
//
//     struct Params { std::string id; std::int64_t page; };
//     const auto p = simple_http::path_params<Params>(req);
//     const auto q = simple_http::query_params<Params>(req);
//
// A missing required or unparsable value yields nullopt; std::optional fields
// may be absent (yielding nullopt) and are parsed only when present. Names are
// read as JSON scalars, so numeric and boolean fields parse exactly like their
// JSON spellings and std::string fields take the raw text.
//
// Repeated keys bind to sequence containers (std::vector/deque/list/set and
// unordered_set); `name[key]=value` binds std::map/unordered_map (recursively
// for struct values) and `name[field]=value` binds nested reflected structs.
// `name[0]=a&name[1]=b` is accepted as an indexed sequence form, and a single
// JSON array/object value remains accepted for containers/structs/maps.
//
// Everything here is gated on SIMPLE_HTTP_HAS_GLAZE (core/glaze_support.h).

#include "simple_http/core/glaze_support.h"

#if SIMPLE_HTTP_HAS_GLAZE

#include <algorithm>
#include <array>
#include <cstddef>
#include <deque>
#include <limits>
#include <list>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "simple_http/core/types.h"
#include "simple_http/http/request.h"

namespace simple_http {

// Parsed query-string / urlencoded-form parameters, kept in appearance order.
// Values are decoded (`+` -> space, `%XX` -> byte) and owned; getters return
// views into this object, so it must outlive them.
class QueryParams {
  public:
    // Parses `raw` ("a=1&b=2&a=3&flag"). An empty string is no pairs; a segment
    // with no '=' is a flag with an empty value. A malformed escape is kept
    // verbatim rather than refused: one bad byte should not turn a request into
    // a 400.
    static QueryParams parse(std::string_view raw) {
        QueryParams out;
        std::size_t pos = 0;
        for (;;) {
            const std::size_t amp = raw.find('&', pos);
            const std::size_t end = amp == std::string_view::npos ? raw.size() : amp;
            if (end > pos) {
                const std::string_view segment = raw.substr(pos, end - pos);
                const std::size_t eq = segment.find('=');
                if (eq == std::string_view::npos) {
                    out.m_items.emplace_back(decode(segment), std::string{});
                } else {
                    out.m_items.emplace_back(decode(segment.substr(0, eq)), decode(segment.substr(eq + 1)));
                }
            }
            if (amp == std::string_view::npos) {
                break;
            }
            pos = amp + 1;
        }
        return out;
    }

    // The first value for `name`, or nullopt. Comparison is exact.
    [[nodiscard]] std::optional<std::string_view> get(std::string_view name) const {
        for (const auto &[key, value] : m_items) {
            if (key == name) {
                return value;
            }
        }
        return std::nullopt;
    }

    [[nodiscard]] bool contains(std::string_view name) const { return get(name).has_value(); }

    // Every value for a repeated name, in order of appearance.
    [[nodiscard]] std::vector<std::string_view> get_all(std::string_view name) const {
        std::vector<std::string_view> out;
        for (const auto &[key, value] : m_items) {
            if (key == name) {
                out.push_back(value);
            }
        }
        return out;
    }

    [[nodiscard]] bool empty() const { return m_items.empty(); }

    using Item = std::pair<std::string, std::string>;
    [[nodiscard]] const std::vector<Item> &items() const { return m_items; }

  private:
    // '+' is a space under form encoding; '%XX' decodes a byte. A '%' that is
    // not a valid escape is kept verbatim (advisory data, not framing).
    static std::string decode(std::string_view s) {
        std::string out;
        out.reserve(s.size());
        for (std::size_t i = 0; i < s.size(); ++i) {
            const char c = s[i];
            if (c == '+') {
                out.push_back(' ');
                continue;
            }
            if (c == '%' && i + 2 < s.size()) {
                const int hi = hex_digit_value(s[i + 1]);
                const int lo = hex_digit_value(s[i + 2]);
                if (hi >= 0 && lo >= 0) {
                    out.push_back(static_cast<char>((hi << 4) | lo));
                    i += 2;
                    continue;
                }
            }
            out.push_back(c);
        }
        return out;
    }

    std::vector<Item> m_items;
};

namespace params_detail {

using ParamItems = std::vector<std::pair<std::string, std::string>>;

template <typename T> struct is_optional : std::false_type {};
template <typename T> struct is_optional<std::optional<T>> : std::true_type {};

template <typename T> struct is_std_string : std::false_type {};
template <> struct is_std_string<std::string> : std::true_type {};

template <typename T> struct is_std_array : std::false_type {};
template <typename T, std::size_t N> struct is_std_array<std::array<T, N>> : std::true_type {};

template <typename T> struct is_sequence : std::false_type {};
template <typename T, typename A> struct is_sequence<std::vector<T, A>> : std::true_type {};
template <typename T, typename A> struct is_sequence<std::deque<T, A>> : std::true_type {};
template <typename T, typename A> struct is_sequence<std::list<T, A>> : std::true_type {};
template <typename T, typename C, typename A> struct is_sequence<std::set<T, C, A>> : std::true_type {};
template <typename T, typename H, typename E, typename A>
struct is_sequence<std::unordered_set<T, H, E, A>> : std::true_type {};

template <typename T> struct is_map : std::false_type {};
template <typename K, typename V, typename C, typename A> struct is_map<std::map<K, V, C, A>> : std::true_type {};
template <typename K, typename V, typename H, typename E, typename A>
struct is_map<std::unordered_map<K, V, H, E, A>> : std::true_type {};

template <typename T>
        struct is_reflected_struct : std::bool_constant < std::is_class_v<T> &&
    !is_std_string<T>::value && !is_optional<T>::value && !is_sequence<T>::value && !is_map<T>::value &&
    !is_std_array<T>::value && requires {
    glz::reflect<T>::size;
}>{};

// Parses one present wire value into a non-optional scalar/struct value:
// strings take the raw text; numbers/booleans/objects arrive as JSON-like
// scalars and are read with glaze.
template <typename Field> bool parse_present_field(Field &field, std::string_view value) {
    if constexpr (std::is_same_v<Field, std::string>) {
        field = std::string{value}; // a segment / query value is a bare string
        return true;
    } else {
        constexpr simple_http::detail::StrictJsonOpts strict_json{};
        return !glz::read<strict_json>(field, value);
    }
}

template <typename Key> bool parse_map_key(Key &key, std::string_view raw) {
    if constexpr (std::is_same_v<Key, std::string>) {
        key = std::string{raw};
        return true;
    } else {
        constexpr simple_http::detail::StrictJsonOpts strict_json{};
        return !glz::read<strict_json>(key, raw);
    }
}

inline bool has_exact(const ParamItems &items, std::string_view key) {
    for (const auto &[item_key, item_value] : items) {
        (void)item_value;
        if (item_key == key) {
            return true;
        }
    }
    return false;
}

inline bool has_children(const ParamItems &items, std::string_view prefix) {
    for (const auto &[item_key, item_value] : items) {
        (void)item_value;
        const std::string_view key = item_key;
        if (key.size() > prefix.size() && key.starts_with(prefix) && key[prefix.size()] == '[') {
            return true;
        }
    }
    return false;
}

inline std::vector<std::string_view> exact_values(const ParamItems &items, std::string_view key) {
    std::vector<std::string_view> out;
    for (const auto &[item_key, item_value] : items) {
        if (item_key == key) {
            out.emplace_back(item_value);
        }
    }
    return out;
}

inline std::vector<std::pair<std::size_t, std::string_view>> indexed_values(const ParamItems &items,
                                                                            std::string_view key) {
    std::vector<std::pair<std::size_t, std::string_view>> out;
    const std::string open = std::string{key} + "[";
    for (const auto &[item_key, item_value] : items) {
        const std::string_view candidate = item_key;
        if (candidate.size() <= open.size() + 1 || !candidate.starts_with(open)) {
            continue;
        }
        const std::string_view rest = candidate.substr(open.size());
        const std::size_t close = rest.find(']');
        if (close == std::string_view::npos || close == 0 || close + 1 != rest.size()) {
            continue;
        }
        std::size_t index = 0;
        bool digits_ok = true;
        for (const char c : rest.substr(0, close)) {
            if (c < '0' || c > '9' || index > (std::numeric_limits<std::size_t>::max() - 9) / 10) {
                digits_ok = false;
                break;
            }
            index = index * 10 + static_cast<std::size_t>(c - '0');
        }
        if (digits_ok) {
            out.emplace_back(index, std::string_view{item_value});
        }
    }
    std::stable_sort(out.begin(), out.end(),
                     [](const auto &left, const auto &right) { return left.first < right.first; });
    return out;
}

template <typename Field> bool bind_field(Field &out, const ParamItems &items, const std::string &key);
template <typename Struct> bool bind_struct(Struct &out, const ParamItems &items, const std::string &prefix);
template <typename Seq> bool bind_sequence(Seq &out, const ParamItems &items, const std::string &key);
template <typename Map> bool bind_map(Map &out, const ParamItems &items, const std::string &key);

template <typename T> bool has_data(const ParamItems &items, std::string_view key) {
    if constexpr (is_sequence<T>::value || is_map<T>::value || is_reflected_struct<T>::value) {
        return has_exact(items, key) || has_children(items, key);
    } else {
        return has_exact(items, key);
    }
}

template <typename Seq, typename Elem> void append_element(Seq &out, Elem &&elem) {
    if constexpr (requires { out.push_back(std::forward<Elem>(elem)); }) {
        out.push_back(std::forward<Elem>(elem));
    } else {
        out.insert(std::forward<Elem>(elem));
    }
}

template <typename Struct> bool bind_struct(Struct &out, const ParamItems &items, const std::string &prefix) {
    bool complete = true;
    std::size_t i = 0;
    glz::for_each_field(out, [&](auto &field) {
        using Field = std::remove_cvref_t<decltype(field)>;
        const std::string_view name = glz::reflect<Struct>::keys[i++];
        std::string key;
        if (prefix.empty()) {
            key.assign(name);
        } else {
            key.assign(prefix);
            key.push_back('[');
            key.append(name);
            key.push_back(']');
        }
        if (!bind_field(field, items, key)) {
            complete = false;
        }
    });
    return complete;
}

template <typename Seq> bool bind_sequence(Seq &out, const ParamItems &items, const std::string &key) {
    using Elem = typename Seq::value_type;
    auto values = exact_values(items, key);
    if (values.size() == 1 && values.front().starts_with('[')) {
        Seq parsed{};
        if (parse_present_field(parsed, values.front())) {
            out = std::move(parsed);
            return true;
        }
    }
    if (!values.empty()) {
        for (const auto value : values) {
            Elem elem{};
            if (!parse_present_field(elem, value)) {
                return false;
            }
            append_element(out, std::move(elem));
        }
        return true;
    }
    const auto indexed = indexed_values(items, key);
    if (!indexed.empty()) {
        for (const auto &[index, value] : indexed) {
            (void)index;
            Elem elem{};
            if (!parse_present_field(elem, value)) {
                return false;
            }
            append_element(out, std::move(elem));
        }
        return true;
    }
    return !has_children(items, key); // absent required sequence stays empty
}

template <typename Map> bool bind_map(Map &out, const ParamItems &items, const std::string &key) {
    const std::string open = key + "[";
    std::vector<std::string_view> tokens;
    bool malformed = false;
    for (const auto &[item_key, item_value] : items) {
        (void)item_value;
        const std::string_view candidate = item_key;
        if (candidate.size() <= open.size() || !candidate.starts_with(open)) {
            continue;
        }
        const std::string_view rest = candidate.substr(open.size());
        const std::size_t close = rest.find(']');
        if (close == std::string_view::npos || close == 0) {
            malformed = true;
            continue;
        }
        const std::string_view after = rest.substr(close + 1);
        if (!after.empty() && after.front() != '[') {
            malformed = true;
            continue;
        }
        const std::string_view token = rest.substr(0, close);
        bool seen = false;
        for (const auto existing : tokens) {
            if (existing == token) {
                seen = true;
                break;
            }
        }
        if (!seen) {
            tokens.push_back(token);
        }
    }
    if (malformed || tokens.empty()) {
        return false;
    }
    for (const auto token : tokens) {
        using Key = typename Map::key_type;
        using Mapped = typename Map::mapped_type;
        Key map_key{};
        if (!parse_map_key(map_key, token)) {
            return false;
        }
        std::string child = open;
        child.append(token);
        child.push_back(']');
        Mapped mapped{};
        if (!bind_field(mapped, items, child)) {
            return false;
        }
        out.insert_or_assign(std::move(map_key), std::move(mapped));
    }
    return true;
}

template <typename Field> bool bind_field(Field &out, const ParamItems &items, const std::string &key) {
    using D = std::remove_cvref_t<Field>;
    if constexpr (is_optional<D>::value) {
        using Inner = typename D::value_type;
        if (!has_data<Inner>(items, key)) {
            out.reset();
            return true;
        }
        Inner parsed{};
        if (!bind_field(parsed, items, key)) {
            out.reset();
            return false;
        }
        out = std::move(parsed);
        return true;
    } else if constexpr (is_std_string<D>::value) {
        const auto values = exact_values(items, key);
        if (values.empty()) {
            return false;
        }
        out = std::string{values.front()};
        return true;
    } else if constexpr (is_sequence<D>::value) {
        return bind_sequence(out, items, key);
    } else if constexpr (is_map<D>::value) {
        const auto values = exact_values(items, key);
        if (!values.empty()) {
            if (values.size() > 1) {
                return false;
            }
            return parse_present_field(out, values.front());
        }
        if (has_children(items, key)) {
            return bind_map(out, items, key);
        }
        return true; // absent required map stays empty
    } else if constexpr (is_reflected_struct<D>::value) {
        if (has_children(items, key)) {
            return bind_struct(out, items, key);
        }
        const auto values = exact_values(items, key);
        if (values.empty()) {
            return false;
        }
        return parse_present_field(out, values.front());
    } else {
        const auto values = exact_values(items, key);
        if (values.empty()) {
            return false;
        }
        return parse_present_field(out, values.front());
    }
}

} // namespace params_detail

// Parses any QueryParams into T -- the shared engine behind query_params, so an
// application/x-www-form-urlencoded form body parses the same way.
template <typename T> std::optional<T> parse_params(const QueryParams &query) {
    static_assert(!simple_http::detail::has_non_owning_view_fields<T>(),
                  "params<T>: non-owning view fields (string_view/span) would dangle; use std::string");
    T out{};
    if (!params_detail::bind_struct<T>(out, query.items(), "")) {
        return std::nullopt;
    }
    return out;
}

// The captures of a template route, parsed into T by field name (the axum
// Path<T> contract: field name == `{name}`). Presence is checked against the
// parameter list so an empty capture is still a present (empty) value.
template <typename T> std::optional<T> path_params(const Request &req) {
    static_assert(!simple_http::detail::has_non_owning_view_fields<T>(),
                  "params<T>: non-owning view fields (string_view/span) would dangle; use std::string");
    T out{};
    if (!params_detail::bind_struct<T>(out, req.path_params(), "")) {
        return std::nullopt;
    }
    return out;
}

// The URL query, parsed into T by field name (the axum Query<T> contract).
template <typename T> std::optional<T> query_params(const Request &req) {
    const QueryParams query = QueryParams::parse(req.query());
    return parse_params<T>(query);
}

// Parses a raw application/x-www-form-urlencoded payload into T.
template <typename T> std::optional<T> form_params(std::string_view raw) {
    const QueryParams form = QueryParams::parse(raw);
    return parse_params<T>(form);
}

} // namespace simple_http

#endif // SIMPLE_HTTP_HAS_GLAZE

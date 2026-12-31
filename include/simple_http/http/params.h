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
// Everything here is gated on SIMPLE_HTTP_HAS_GLAZE (core/glaze_support.h).

#include "simple_http/core/glaze_support.h"

#if SIMPLE_HTTP_HAS_GLAZE

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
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

template <typename T> struct is_optional : std::false_type {};
template <typename T> struct is_optional<std::optional<T>> : std::true_type {};

// Parses one present wire value into a non-optional field value: strings take
// the raw text; numbers and booleans arrive bare and are read as JSON scalars.
template <typename Field> bool parse_present_field(Field &field, std::string_view value) {
    if constexpr (std::is_same_v<Field, std::string>) {
        field = std::string{value}; // a segment / query value is a bare string
        return true;
    } else {
        constexpr simple_http::detail::StrictJsonOpts strict_json{};
        return !glz::read<strict_json>(field, value);
    }
}

// Fills `out` field by field from `get(name)`: glaze reflection names the
// fields, the getter supplies the values. Required fields must be present and
// parsable; std::optional fields may be absent (left empty) and are only
// parsed when present. Any missing required or unparsable present value marks
// the parse incomplete (nullopt upstream).
template <typename T, typename Getter> bool params_from(T &out, const Getter &get) {
    static_assert(!simple_http::detail::has_non_owning_view_fields<T>(),
                  "params<T>: non-owning view fields (string_view/span) would dangle; use std::string");
    bool complete = true;
    std::size_t i = 0;
    glz::for_each_field(out, [&](auto &field) {
        using Field = std::remove_cvref_t<decltype(field)>;
        const std::string_view name = glz::reflect<T>::keys[i++];
        const auto value = get(name);
        if constexpr (is_optional<Field>::value) {
            if (!value) {
                field.reset();
                return;
            }
            using Inner = typename Field::value_type;
            if constexpr (std::is_same_v<Inner, std::string>) {
                field.emplace(*value); // present empty value is still present
            } else {
                Inner parsed{};
                if (!parse_present_field(parsed, *value)) {
                    field.reset();
                    complete = false;
                    return;
                }
                field = std::move(parsed);
            }
        } else {
            if (!value) {
                complete = false;
                return;
            }
            if (!parse_present_field(field, *value)) {
                complete = false;
            }
        }
    });
    return complete;
}

} // namespace params_detail

// Parses any QueryParams into T -- the shared engine behind query_params, so an
// application/x-www-form-urlencoded form body parses the same way.
template <typename T> std::optional<T> parse_params(const QueryParams &query) {
    T out{};
    if (!params_detail::params_from<T>(out, [&](std::string_view name) { return query.get(name); })) {
        return std::nullopt;
    }
    return out;
}

// The captures of a template route, parsed into T by field name (the axum
// Path<T> contract: field name == `{name}`). Presence is checked against the
// parameter list so an empty capture is still a present (empty) value.
template <typename T> std::optional<T> path_params(const Request &req) {
    const auto get = [&req](std::string_view name) -> std::optional<std::string_view> {
        for (const auto &[key, value] : req.path_params()) {
            if (key == name) {
                return std::string_view{value};
            }
        }
        return std::nullopt;
    };
    T out{};
    if (!params_detail::params_from<T>(out, get)) {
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

#pragma once

// Declarative request validation (glaze-backed).
//
// Walks a value through glaze reflection, applying `glz::schema` annotations
// (`glz::json_schema_v<T>` / a local `glaze_json_schema` struct) and the
// sidecar `Rules<T>` from validation.h. This is the same annotation source
// the OpenAPI emitter reads, so documented constraints and runtime checks
// cannot drift apart. Regex patterns use RE2 (linear time, no backtracking);
// the sidecar `url` rule and JSON Schema `uri` / `uri-reference` use local
// RFC 3986 helpers from validation.h.
//
// Include this header directly (or through http/extract.h) when glaze is
// available; `validate<T>()` is defined here. Without glaze, use the
// `validate_rules<T>()` fallback in validation.h.

#include "simple_http/core/glaze_support.h"

#if SIMPLE_HTTP_HAS_GLAZE

#include <algorithm>
#include <array>
#include <cmath>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include <re2/re2.h>

#include "simple_http/core/ip.h"
#include "simple_http/http/validation.h"

namespace simple_http {

namespace detail {

// Mirrors the JSON body parser's missing-key policy: non-nullable fields are
// required unless meta<T>::requires_key overrides the decision per field.
struct ValidationReadOpts : glz::opts {
    constexpr ValidationReadOpts() : glz::opts{.error_on_missing_keys = true} {}
};

// Whether the struct field at index I participates in request validation.
// Matches the parser: fields skipped on parse are absent from the parsed value.
template <typename T, std::size_t I> constexpr bool field_is_validated() {
    using F = std::remove_cvref_t<glz::refl_t<T, I>>;
    if constexpr (glz::always_skipped<F> || glz::skipped_by_meta<T, I, glz::operation::parse>) {
        return false;
    } else {
        return true;
    }
}

template <typename T, std::size_t I> constexpr decltype(auto) const_field(const T &value) {
    if constexpr (glz::glaze_object_t<T>) {
        return glz::get_member(value, glz::get<I>(glz::reflect<T>::values));
    } else {
        auto tie = glz::to_tie(value);
        return glz::get<I>(tie);
    }
}

template <typename T, std::size_t I> constexpr std::string_view original_field_name() {
    if constexpr (glz::modify_t<T> && I < glz::detail::count_members<T>) {
        return glz::member_names<T>[I];
    } else {
        return {};
    }
}

// Finds the annotation for a field, matching glaze's own rules: by serialized
// key, and for modify_t types also by the original C++ member name.
template <typename T> const glz::schema *find_field_annotation(std::string_view key, std::string_view original_key) {
    if constexpr (glz::json_schema_t<T>) {
        using Ann = std::decay_t<decltype(glz::json_schema_v<T>)>;
        const Ann &ann = glz::json_schema_v<T>;
        const glz::schema *found = nullptr;
        std::size_t index = 0;
        glz::for_each_field(ann, [&](const auto &annotation) {
            if (found == nullptr && index < glz::reflect<Ann>::size) {
                const std::string_view annotation_key{glz::reflect<Ann>::keys[index]};
                if (annotation_key == key || (!original_key.empty() && annotation_key == original_key)) {
                    if constexpr (std::is_same_v<std::decay_t<decltype(annotation)>, glz::schema>) {
                        found = &annotation;
                    }
                }
            }
            ++index;
        });
        return found;
    } else {
        return nullptr;
    }
}

template <typename T>
inline constexpr bool is_reflectable_struct_v =
    (glz::glaze_object_t<T> || glz::reflectable<T>) && !std::is_enum_v<T> && !std::is_arithmetic_v<T> &&
    !std::is_same_v<std::remove_cvref_t<T>, std::monostate> && !nullable_traits<T>::value && !is_sequence_v<T> &&
    !is_map_v<T> && !is_std_pair<T>::value && !is_std_variant<T>::value && !is_string_like_v<T>;

// --- regex cache -------------------------------------------------------------

struct TransparentStringHash {
    using is_transparent = void;
    std::size_t operator()(std::string_view text) const noexcept { return std::hash<std::string_view>{}(text); }
};

struct TransparentStringEqual {
    using is_transparent = void;
    bool operator()(std::string_view lhs, std::string_view rhs) const noexcept { return lhs == rhs; }
};

inline RE2::Options re2_options() {
    RE2::Options options;
    options.set_log_errors(false);
    options.set_encoding(RE2::Options::EncodingUTF8);
    return options;
}

class RegexCache {
  public:
    static std::shared_ptr<const RE2> get(std::string_view pattern, bool &valid) {
        static constexpr std::size_t capacity = 256;
        static std::mutex mutex;
        static std::unordered_map<std::string, std::shared_ptr<const RE2>, TransparentStringHash,
                                  TransparentStringEqual>
            cache;
        static std::deque<std::string> insertion_order;

        std::lock_guard lock{mutex};
        if (const auto found = cache.find(pattern); found != cache.end()) {
            valid = found->second != nullptr;
            return found->second;
        }
        std::shared_ptr<const RE2> compiled;
        const std::string owned{pattern};
        auto re = std::make_shared<RE2>(owned, re2_options());
        if (re->ok()) {
            compiled = std::move(re);
        }
        valid = compiled != nullptr;
        if (cache.size() >= capacity && !insertion_order.empty()) {
            cache.erase(insertion_order.front());
            insertion_order.pop_front();
        }
        insertion_order.push_back(owned);
        cache.emplace(owned, compiled);
        return compiled;
    }
};

inline bool regex_compiles(std::string_view pattern, std::size_t max_length) {
    if (pattern.size() > max_length) {
        return false;
    }
    RE2 re{std::string(pattern), re2_options()};
    return re.ok();
}

// --- format validators -------------------------------------------------------

inline bool valid_email(std::string_view text, bool allow_non_ascii) {
    if (text.empty() || text.size() > 254) {
        return false;
    }
    const std::size_t at = text.rfind('@');
    if (at == std::string_view::npos || at == 0 || at + 1 >= text.size()) {
        return false;
    }
    const std::string_view local = text.substr(0, at);
    const std::string_view domain = text.substr(at + 1);
    if (local.size() > 64) {
        return false;
    }
    if (local.front() == '.' || local.back() == '.' || local.find("..") != std::string_view::npos) {
        return false;
    }
    for (const char raw : local) {
        const auto c = static_cast<unsigned char>(raw);
        if (c >= 0x80) {
            if (!allow_non_ascii) {
                return false;
            }
            continue;
        }
        if (is_ascii_alnum(c) || c == '.' || c == '!' || c == '#' || c == '$' || c == '%' || c == '&' || c == '\'' ||
            c == '*' || c == '+' || c == '-' || c == '/' || c == '=' || c == '?' || c == '^' || c == '_' || c == '`' ||
            c == '{' || c == '|' || c == '}' || c == '~') {
            continue;
        }
        return false;
    }
    if (domain.size() >= 3 && domain.front() == '[' && domain.back() == ']') {
        const std::string_view inner = domain.substr(1, domain.size() - 2);
        if (inner.size() >= 5 && ascii_iequals(inner.substr(0, 5), "IPv6:")) {
            const auto parsed = parse_ip(inner.substr(5));
            return parsed.has_value() && parsed->size == 16;
        }
        const auto parsed = parse_ip(inner);
        return parsed.has_value() && parsed->size == 4;
    }
    return valid_hostname(domain, allow_non_ascii);
}

inline bool valid_uuid(std::string_view text) {
    if (text.size() != 36) {
        return false;
    }
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (c != '-') {
                return false;
            }
        } else {
            const bool hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
            if (!hex) {
                return false;
            }
        }
    }
    return true;
}

inline bool valid_date(std::string_view text) {
    if (text.size() != 10 || text[4] != '-' || text[7] != '-') {
        return false;
    }
    unsigned year = 0;
    unsigned month = 0;
    unsigned day = 0;
    if (!parse_uint_digits(text, 0, 4, year) || !parse_uint_digits(text, 5, 2, month) ||
        !parse_uint_digits(text, 8, 2, day)) {
        return false;
    }
    if (month < 1 || month > 12 || day < 1) {
        return false;
    }
    static constexpr std::array<unsigned, 12> days_in_month{31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    unsigned limit = days_in_month[month - 1];
    if (month == 2) {
        const bool leap = (year % 4 == 0 && year % 100 != 0) || (year % 400 == 0);
        limit = leap ? 29 : 28;
    }
    return day <= limit;
}

inline bool valid_time(std::string_view text, bool require_offset) {
    if (text.size() < 8 || text[2] != ':' || text[5] != ':') {
        return false;
    }
    unsigned hour = 0;
    unsigned minute = 0;
    unsigned second = 0;
    if (!parse_uint_digits(text, 0, 2, hour) || !parse_uint_digits(text, 3, 2, minute) ||
        !parse_uint_digits(text, 6, 2, second)) {
        return false;
    }
    if (hour > 23 || minute > 59 || second > 60) {
        return false;
    }
    std::size_t pos = 8;
    if (pos < text.size() && text[pos] == '.') {
        ++pos;
        const std::size_t start = pos;
        while (pos < text.size() && is_ascii_digit(static_cast<unsigned char>(text[pos]))) {
            ++pos;
        }
        if (pos == start) {
            return false;
        }
    }
    if (pos == text.size()) {
        return !require_offset;
    }
    const char zone = text[pos];
    if (zone == 'Z' || zone == 'z') {
        return pos + 1 == text.size();
    }
    if (zone != '+' && zone != '-') {
        return false;
    }
    if (pos + 6 != text.size() || text[pos + 3] != ':') {
        return false;
    }
    unsigned zh = 0;
    unsigned zm = 0;
    if (!parse_uint_digits(text, pos + 1, 2, zh) || !parse_uint_digits(text, pos + 4, 2, zm)) {
        return false;
    }
    return zh <= 23 && zm <= 59;
}

inline bool valid_datetime(std::string_view text) {
    if (text.size() < 10) {
        return false;
    }
    if (!valid_date(text.substr(0, 10))) {
        return false;
    }
    if (text.size() < 20) {
        return false;
    }
    const char sep = text[10];
    if (sep != 'T' && sep != 't') {
        return false;
    }
    return valid_time(text.substr(11), true);
}

inline bool valid_duration(std::string_view text) {
    if (text.size() < 2 || text[0] != 'P') {
        return false;
    }
    std::size_t pos = 1;
    bool in_time = false;
    bool any = false;
    int last_date_order = -1; // Y=0, M=1, D=2, W=3
    int last_time_order = -1; // H=0, M=1, S=2
    while (pos < text.size()) {
        if (text[pos] == 'T') {
            if (in_time || last_date_order == 3) {
                return false;
            }
            in_time = true;
            ++pos;
            if (pos == text.size()) {
                return false;
            }
            continue;
        }
        const std::size_t start = pos;
        while (pos < text.size() && is_ascii_digit(static_cast<unsigned char>(text[pos]))) {
            ++pos;
        }
        if (pos == start) {
            return false;
        }
        if (pos < text.size() && text[pos] == '.') {
            ++pos;
            const std::size_t frac_start = pos;
            while (pos < text.size() && is_ascii_digit(static_cast<unsigned char>(text[pos]))) {
                ++pos;
            }
            if (pos == frac_start) {
                return false;
            }
        }
        if (pos >= text.size()) {
            return false;
        }
        const char unit = text[pos++];
        if (!in_time) {
            if (unit == 'W') {
                // dur-week is a standalone branch: it cannot be combined with
                // any date component, a time part, or trailing input.
                if (last_date_order != -1 || pos != text.size()) {
                    return false;
                }
                any = true;
                last_date_order = 3;
                continue;
            }
            int order = -1;
            if (unit == 'Y') {
                order = 0;
            } else if (unit == 'M') {
                order = 1;
            } else if (unit == 'D') {
                order = 2;
            } else {
                return false;
            }
            if (order <= last_date_order || (last_date_order == 3)) {
                return false;
            }
            last_date_order = order;
        } else {
            int order = -1;
            if (unit == 'H') {
                order = 0;
            } else if (unit == 'M') {
                order = 1;
            } else if (unit == 'S') {
                order = 2;
            } else {
                return false;
            }
            if (order <= last_time_order) {
                return false;
            }
            last_time_order = order;
        }
        any = true;
    }
    return any;
}

inline bool valid_json_pointer(std::string_view text) {
    if (text.empty()) {
        return true;
    }
    if (text.front() != '/') {
        return false;
    }
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '~') {
            if (i + 1 >= text.size() || (text[i + 1] != '0' && text[i + 1] != '1')) {
                return false;
            }
            ++i;
        }
    }
    return true;
}

inline bool valid_relative_json_pointer(std::string_view text) {
    std::size_t pos = 0;
    while (pos < text.size() && is_ascii_digit(static_cast<unsigned char>(text[pos]))) {
        ++pos;
    }
    if (pos == 0 || (pos > 1 && text[0] == '0')) {
        return false;
    }
    const std::string_view rest = text.substr(pos);
    return rest.empty() || rest.front() == '/' ? valid_json_pointer(rest) : false;
}

inline bool valid_uri_template(std::string_view text) {
    bool in_expression = false;
    bool expression_has_content = false;
    for (const unsigned char uc : text) {
        const char c = static_cast<char>(uc);
        if (c == '{') {
            if (in_expression) {
                return false;
            }
            in_expression = true;
            expression_has_content = false;
        } else if (c == '}') {
            if (!in_expression || !expression_has_content) {
                return false;
            }
            in_expression = false;
        } else if (in_expression) {
            if (uc <= 0x20 || uc == 0x7F || uc >= 0x80) {
                return false;
            }
            expression_has_content = true;
        } else if (uc <= 0x20 || uc == 0x7F) {
            return false;
        }
    }
    return !in_expression;
}

inline std::string_view defined_format_name(glz::detail::defined_formats format) {
    constexpr const auto &keys = glz::meta<glz::detail::defined_formats>::keys;
    constexpr const auto &values = glz::meta<glz::detail::defined_formats>::value;
    for (std::size_t i = 0; i < values.size(); ++i) {
        if (values[i] == format) {
            return keys[i];
        }
    }
    return {};
}

inline bool validate_format_value(glz::detail::defined_formats format, std::string_view value) {
    using enum glz::detail::defined_formats;
    switch (format) {
    case datetime:
        return valid_datetime(value);
    case date:
        return valid_date(value);
    case time:
        return valid_time(value, true);
    case duration:
        return valid_duration(value);
    case email:
        return valid_email(value, false);
    case idn_email:
        return valid_email(value, true);
    case hostname:
        return valid_hostname(value, false);
    case idn_hostname:
        return valid_hostname(value, true);
    case ipv4: {
        const auto parsed = parse_ip(value);
        return parsed.has_value() && parsed->size == 4;
    }
    case ipv6: {
        const auto parsed = parse_ip(value);
        return parsed.has_value() && parsed->size == 16;
    }
    case uri:
        return valid_uri_reference(value, true, false);
    case uri_reference:
        return valid_uri_reference(value, false, false);
    case iri:
        return valid_uri_reference(value, true, true);
    case iri_reference:
        return valid_uri_reference(value, false, true);
    case uuid:
        return valid_uuid(value);
    case uri_template:
        return valid_uri_template(value);
    case json_pointer:
        return valid_json_pointer(value);
    case relative_json_pointer:
        return valid_relative_json_pointer(value);
    case regex:
        return regex_compiles(value, 4096);
    }
    return true;
}

inline void format_error_info(glz::detail::defined_formats format, std::string &code, std::string &message,
                              std::vector<std::pair<std::string, std::string>> &params) {
    using enum glz::detail::defined_formats;
    switch (format) {
    case email:
    case idn_email:
        code = "email";
        message = "must be a valid email address";
        return;
    case ipv4:
    case ipv6:
        code = "ip";
        message = "must be a valid IP address";
        params.emplace_back("format", defined_format_name(format));
        return;
    case uuid:
        code = "uuid";
        message = "must be a valid UUID";
        return;
    case uri:
    case uri_reference:
    case iri:
    case iri_reference:
        code = "url";
        message = "must be a valid URI";
        params.emplace_back("format", defined_format_name(format));
        return;
    case regex:
        code = "regex";
        message = "must be a valid regular expression";
        return;
    default:
        code = "format";
        message = "must match the required format";
        params.emplace_back("format", defined_format_name(format));
        return;
    }
}

// --- numeric comparisons -----------------------------------------------------

inline std::string bound_to_string(const glz::schema::schema_number &bound) {
    if (bound.ptr == nullptr) {
        return {};
    }
    return std::visit(
        [](const auto &value) -> std::string {
            using V = std::decay_t<decltype(value)>;
            if constexpr (std::is_floating_point_v<V>) {
                return std::to_string(value);
            } else {
                return std::to_string(value);
            }
        },
        *bound.ptr);
}

template <typename V> int compare_value_to_bound(const V &value, const glz::schema::schema_number &bound) {
    return std::visit(
        [&value](const auto &b) -> int {
            using B = std::decay_t<decltype(b)>;
            if constexpr (std::is_integral_v<V> && std::is_integral_v<B>) {
                if constexpr (std::is_signed_v<V> == std::is_signed_v<B>) {
                    return value < b ? -1 : (value > b ? 1 : 0);
                } else {
                    if (std::cmp_less(value, b)) {
                        return -1;
                    }
                    if (std::cmp_greater(value, b)) {
                        return 1;
                    }
                    return 0;
                }
            } else if constexpr (std::is_floating_point_v<V> || std::is_floating_point_v<B>) {
                const long double lv = static_cast<long double>(value);
                const long double lb = static_cast<long double>(b);
                return lv < lb ? -1 : (lv > lb ? 1 : 0);
            } else {
                return 0;
            }
        },
        *bound.ptr);
}

inline bool schema_any_number_matches(const glz::schema::schema_any &constant, long double value) {
    return std::visit(
        [value](const auto &held) -> bool {
            using H = std::decay_t<decltype(held)>;
            if constexpr (std::is_same_v<H, bool> || std::is_same_v<H, std::monostate> ||
                          std::is_same_v<H, std::string_view>) {
                return false;
            } else {
                return static_cast<long double>(held) == value;
            }
        },
        constant);
}

// --- schema constraint application -------------------------------------------

template <typename Out>
void add_param(std::vector<std::pair<std::string, std::string>> &params, const char *key, const Out &value) {
    params.emplace_back(key, std::to_string(value));
}

inline void apply_string_constraints(const glz::schema &schema, std::string_view text, const ValidationContext &ctx,
                                     ValidationResult &out, const std::string &path) {
    if (!utf8_valid(text)) {
        push_error(out, FieldError{path, "invalid_utf8", "must be valid UTF-8", {}});
        return;
    }
    const std::size_t length = utf8_codepoint_count(text);
    const bool has_min = schema.minLength.ptr != nullptr;
    const bool has_max = schema.maxLength.ptr != nullptr;
    if (has_min || has_max) {
        const bool too_short = has_min && length < static_cast<std::size_t>(*schema.minLength);
        const bool too_long = has_max && length > static_cast<std::size_t>(*schema.maxLength);
        if (too_short || too_long) {
            std::vector<std::pair<std::string, std::string>> params;
            if (has_min) {
                add_param(params, "min", *schema.minLength);
            }
            if (has_max) {
                add_param(params, "max", *schema.maxLength);
            }
            push_error(out, FieldError{path, "length", "length is outside the allowed bounds", std::move(params)});
        }
    }
    if (schema.pattern.has_value()) {
        const std::string_view pattern = *schema.pattern;
        bool valid = false;
        auto re = RegexCache::get(pattern, valid);
        if (!valid) {
            push_error(out, FieldError{path, "pattern", "invalid regular expression pattern configuration", {}});
        } else if (!RE2::PartialMatch(text, *re)) {
            push_error(out, FieldError{path, "pattern", "must match the required pattern", {}});
        }
    }
    if (schema.format.has_value()) {
        if (!validate_format_value(*schema.format, text)) {
            std::string code;
            std::string message;
            std::vector<std::pair<std::string, std::string>> params;
            format_error_info(*schema.format, code, message, params);
            push_error(out, FieldError{path, std::move(code), std::move(message), std::move(params)});
        }
    }
    if (schema.enumeration.ptr != nullptr) {
        bool matched = false;
        for (const auto candidate : *schema.enumeration) {
            if (candidate == text) {
                matched = true;
                break;
            }
        }
        if (!matched) {
            push_error(out, FieldError{path, "one_of", "must be one of the allowed values", {}});
        }
    }
    if (schema.constant.ptr != nullptr) {
        bool matched = false;
        if (const auto *str = std::get_if<std::string_view>(&*schema.constant)) {
            matched = *str == text;
        }
        if (!matched) {
            push_error(out, FieldError{path, "const", "must equal the required value", {}});
        }
    }
    (void)ctx;
}

template <typename V>
void apply_numeric_constraints(const glz::schema &schema, const V &value, const ValidationContext &ctx,
                               ValidationResult &out, const std::string &path) {
    if constexpr (std::is_floating_point_v<V>) {
        if (!std::isfinite(value)) {
            push_error(out, FieldError{path, "range", "must be a finite number", {}});
            return;
        }
    }
    const bool has_min = schema.minimum.ptr != nullptr;
    const bool has_max = schema.maximum.ptr != nullptr;
    const bool has_excl_min = schema.exclusiveMinimum.ptr != nullptr;
    const bool has_excl_max = schema.exclusiveMaximum.ptr != nullptr;
    if (has_min || has_max || has_excl_min || has_excl_max) {
        bool failed = false;
        if (has_min && compare_value_to_bound(value, schema.minimum) < 0) {
            failed = true;
        }
        if (has_max && compare_value_to_bound(value, schema.maximum) > 0) {
            failed = true;
        }
        if (has_excl_min && compare_value_to_bound(value, schema.exclusiveMinimum) <= 0) {
            failed = true;
        }
        if (has_excl_max && compare_value_to_bound(value, schema.exclusiveMaximum) >= 0) {
            failed = true;
        }
        if (failed) {
            std::vector<std::pair<std::string, std::string>> params;
            if (has_min) {
                params.emplace_back("minimum", bound_to_string(schema.minimum));
            }
            if (has_max) {
                params.emplace_back("maximum", bound_to_string(schema.maximum));
            }
            if (has_excl_min) {
                params.emplace_back("exclusiveMinimum", bound_to_string(schema.exclusiveMinimum));
            }
            if (has_excl_max) {
                params.emplace_back("exclusiveMaximum", bound_to_string(schema.exclusiveMaximum));
            }
            push_error(out, FieldError{path, "range", "must be within the allowed range", std::move(params)});
        }
    }
    if (schema.multipleOf.ptr != nullptr) {
        const long double multiple = std::visit(
            [](const auto &bound) -> long double { return static_cast<long double>(bound); }, *schema.multipleOf.ptr);
        if (multiple > 0) {
            bool failed = false;
            const auto tolerance_multiple = [&](long double quotient) {
                const long double nearest = std::round(quotient);
                const long double tolerance = 1e-9L * std::max(1.0L, std::fabs(quotient));
                return std::fabs(quotient - nearest) > tolerance;
            };
            if constexpr (std::is_integral_v<V>) {
                if (const auto *int_bound = std::get_if<std::int64_t>(&*schema.multipleOf.ptr)) {
                    if (*int_bound > 0) {
                        if constexpr (std::is_signed_v<V>) {
                            failed = value % *int_bound != 0;
                        } else {
                            failed = static_cast<std::uint64_t>(value) % static_cast<std::uint64_t>(*int_bound) != 0;
                        }
                    }
                } else if (const auto *uint_bound = std::get_if<std::uint64_t>(&*schema.multipleOf.ptr)) {
                    if (*uint_bound > 0) {
                        if constexpr (std::is_signed_v<V>) {
                            failed = value < 0 || static_cast<std::uint64_t>(value) % *uint_bound != 0;
                        } else {
                            failed = static_cast<std::uint64_t>(value) % *uint_bound != 0;
                        }
                    }
                } else {
                    failed = tolerance_multiple(static_cast<long double>(value) / multiple);
                }
            } else {
                failed = tolerance_multiple(static_cast<long double>(value) / multiple);
            }
            if (failed) {
                push_error(out, FieldError{
                                    path,
                                    "range",
                                    "must be a multiple of the allowed value",
                                    {{"multipleOf", bound_to_string(schema.multipleOf)}},
                                });
            }
        }
    }
    if (schema.constant.ptr != nullptr) {
        const long double as_number =
            std::is_floating_point_v<V>
                ? static_cast<long double>(value)
                : (std::is_signed_v<V> ? static_cast<long double>(static_cast<std::int64_t>(value))
                                       : static_cast<long double>(static_cast<std::uint64_t>(value)));
        if (!schema_any_number_matches(*schema.constant, as_number)) {
            push_error(out, FieldError{path, "const", "must equal the required value", {}});
        }
    }
    (void)ctx;
}

template <typename V>
void apply_bool_constraints(const glz::schema &schema, const V &value, const ValidationContext &, ValidationResult &out,
                            const std::string &path) {
    if (schema.constant.ptr != nullptr) {
        const auto *held = std::get_if<bool>(&*schema.constant);
        if (held == nullptr || *held != value) {
            push_error(out, FieldError{path, "const", "must equal the required value", {}});
        }
    }
}

template <typename E>
concept hashable_equality = requires(const E &a, const E &b) {
    { a == b } -> std::convertible_to<bool>;
    { std::hash<E>{}(a) } -> std::convertible_to<std::size_t>;
};

template <typename E>
concept equality_comparable = requires(const E &a, const E &b) {
    { a == b } -> std::convertible_to<bool>;
};

template <typename E>
concept ordered_copyable = std::is_copy_constructible_v<E> && requires(const E &a, const E &b) {
    { a < b } -> std::convertible_to<bool>;
};

template <typename Container>
void check_unique_items(const Container &container, const ValidationContext &, ValidationResult &out,
                        const std::string &path) {
    using E = typename Container::value_type;
    if constexpr (std::is_same_v<Container, std::vector<bool>>) {
        bool seen_true = false;
        bool seen_false = false;
        bool duplicate = false;
        for (const bool item : container) {
            bool &seen = item ? seen_true : seen_false;
            if (seen) {
                duplicate = true;
                break;
            }
            seen = true;
        }
        if (duplicate) {
            push_error(out, FieldError{path, "unique_items", "must not contain duplicate items", {}});
        }
    } else if constexpr (hashable_equality<E>) {
        std::unordered_set<E> seen;
        seen.reserve(container.size());
        for (const auto &item : container) {
            if (!seen.insert(item).second) {
                push_error(out, FieldError{path, "unique_items", "must not contain duplicate items", {}});
                return;
            }
        }
    } else if constexpr (ordered_copyable<E>) {
        std::vector<E> copy(container.begin(), container.end());
        std::sort(copy.begin(), copy.end());
        for (std::size_t i = 1; i < copy.size(); ++i) {
            if (copy[i] == copy[i - 1]) {
                push_error(out, FieldError{path, "unique_items", "must not contain duplicate items", {}});
                return;
            }
        }
    } else if constexpr (equality_comparable<E>) {
        if (container.size() > 512) {
            push_error(out, FieldError{path, "too_many_items", "collection too large for unique_items validation", {}});
            return;
        }
        std::size_t index = 0;
        for (const auto &item : container) {
            std::size_t other_index = 0;
            for (const auto &other : container) {
                if (other_index >= index) {
                    break;
                }
                if (item == other) {
                    push_error(out, FieldError{path, "unique_items", "must not contain duplicate items", {}});
                    return;
                }
                ++other_index;
            }
            ++index;
        }
    }
}

template <typename Container>
void apply_sequence_constraints(const glz::schema &schema, const Container &value, const ValidationContext &ctx,
                                ValidationResult &out, const std::string &path) {
    const std::size_t size = static_cast<std::size_t>(value.size());
    if (schema.minItems.ptr != nullptr && size < static_cast<std::size_t>(*schema.minItems)) {
        push_error(out, FieldError{
                            path,
                            "min_items",
                            "must contain at least the required number of items",
                            {{"min", std::to_string(*schema.minItems)}},
                        });
    }
    if (schema.maxItems.ptr != nullptr && size > static_cast<std::size_t>(*schema.maxItems)) {
        push_error(out, FieldError{
                            path,
                            "max_items",
                            "must contain at most the allowed number of items",
                            {{"max", std::to_string(*schema.maxItems)}},
                        });
    }
    if (schema.uniqueItems.has_value() && *schema.uniqueItems && !is_set_like<Container>::value &&
        size <= ctx.max_items) {
        check_unique_items(value, ctx, out, path);
    }
}

template <typename Map>
void apply_map_constraints(const glz::schema &schema, const Map &value, const ValidationContext &,
                           ValidationResult &out, const std::string &path) {
    const std::size_t size = static_cast<std::size_t>(value.size());
    if (schema.minProperties.ptr != nullptr && size < static_cast<std::size_t>(*schema.minProperties)) {
        push_error(out, FieldError{
                            path,
                            "min_properties",
                            "must contain at least the required number of properties",
                            {{"min", std::to_string(*schema.minProperties)}},
                        });
    }
    if (schema.maxProperties.ptr != nullptr && size > static_cast<std::size_t>(*schema.maxProperties)) {
        push_error(out, FieldError{
                            path,
                            "max_properties",
                            "must contain at most the allowed number of properties",
                            {{"max", std::to_string(*schema.maxProperties)}},
                        });
    }
}

template <typename Enum>
void apply_enum_constraints(const glz::schema &schema, const Enum &value, const ValidationContext &,
                            ValidationResult &out, const std::string &path) {
    if (schema.enumeration.ptr == nullptr && schema.constant.ptr == nullptr) {
        return;
    }
    // Compare against glaze's serialized JSON spelling: enums with
    // glz::enumerate meta produce quoted names; plain enums serialize as
    // numbers. A serialization failure must fail closed.
    const auto serialized = glz::write_json(value);
    if (!serialized) {
        if (schema.enumeration.ptr != nullptr) {
            push_error(out, FieldError{path, "one_of", "must be one of the allowed values", {}});
        } else {
            push_error(out, FieldError{path, "const", "must equal the required value", {}});
        }
        return;
    }
    std::string_view text = *serialized;
    if (text.size() >= 2 && text.front() == '"' && text.back() == '"') {
        text = text.substr(1, text.size() - 2);
    }
    if (schema.enumeration.ptr != nullptr) {
        bool matched = false;
        for (const auto candidate : *schema.enumeration) {
            if (candidate == text) {
                matched = true;
                break;
            }
        }
        if (!matched) {
            push_error(out, FieldError{path, "one_of", "must be one of the allowed values", {}});
        }
    }
    if (schema.constant.ptr != nullptr) {
        bool matched = false;
        if (const auto *str = std::get_if<std::string_view>(&*schema.constant)) {
            matched = *str == text;
        }
        if (!matched) {
            push_error(out, FieldError{path, "const", "must equal the required value", {}});
        }
    }
}

template <typename U>
void apply_schema_constraints(const glz::schema &schema, const U &value, const ValidationContext &ctx,
                              ValidationResult &out, const std::string &path) {
    using D = std::remove_cvref_t<U>;
    if constexpr (is_string_like_v<D>) {
        apply_string_constraints(schema, std::string_view{value}, ctx, out, path);
    } else if constexpr (std::is_same_v<D, bool>) {
        apply_bool_constraints(schema, value, ctx, out, path);
    } else if constexpr (std::is_arithmetic_v<D>) {
        apply_numeric_constraints(schema, value, ctx, out, path);
    } else if constexpr (is_sequence_v<D>) {
        apply_sequence_constraints(schema, value, ctx, out, path);
    } else if constexpr (is_map_v<D>) {
        apply_map_constraints(schema, value, ctx, out, path);
    } else if constexpr (std::is_enum_v<D>) {
        apply_enum_constraints(schema, value, ctx, out, path);
    } else {
        (void)schema;
        (void)value;
        (void)ctx;
        (void)out;
        (void)path;
    }
}

// --- reflection traversal ----------------------------------------------------

template <typename T>
void validate_value(const T &value, const ValidationContext &ctx, ValidationResult &out, const std::string &path,
                    std::size_t depth);

template <typename F>
void validate_field_value(const glz::schema *annotation, const F &field, const ValidationContext &ctx,
                          ValidationResult &out, const std::string &path, std::size_t depth) {
    using D = std::remove_cvref_t<F>;
    if constexpr (nullable_traits<D>::value) {
        if (!static_cast<bool>(field)) {
            return;
        }
        using Inner = typename nullable_traits<D>::type;
        const Inner &inner = *field;
        if (annotation != nullptr) {
            apply_schema_constraints(*annotation, inner, ctx, out, path);
        }
        validate_value<Inner>(inner, ctx, out, path, depth);
    } else {
        if (annotation != nullptr) {
            apply_schema_constraints(*annotation, field, ctx, out, path);
        }
        validate_value<D>(field, ctx, out, path, depth);
    }
}

template <typename T> struct is_glaze_custom : std::false_type {};
template <typename T, typename From, typename To>
struct is_glaze_custom<glz::custom_t<T, From, To>> : std::true_type {};

template <typename F>
inline constexpr bool is_glaze_field_wrapper_v =
    glz::glaze_wrapper<std::remove_cvref_t<F>> || is_glaze_custom<std::remove_cvref_t<F>>::value;

template <typename F>
inline constexpr bool can_unwrap_glaze_field_v = [] {
    using D = std::remove_cvref_t<F>;
    if constexpr (is_glaze_custom<D>::value) {
        return requires(const D &field) { std::invoke(field.to, field.val); };
    } else if constexpr (glz::glaze_wrapper<D>) {
        return requires(const D &field) { field.val; };
    } else {
        return false;
    }
}();

template <typename F> constexpr decltype(auto) unwrap_glaze_field(const F &field) {
    using D = std::remove_cvref_t<F>;
    if constexpr (is_glaze_custom<D>::value) {
        return std::invoke(field.to, field.val);
    } else {
        return (field.val);
    }
}

template <typename T, std::size_t I>
void validate_struct_field(const T &value, const ValidationContext &ctx, ValidationResult &out, const std::string &path,
                           std::size_t depth, bool required) {
    if constexpr (!field_is_validated<T, I>()) {
        return;
    } else {
        constexpr std::string_view key = glz::reflect<T>::keys[I];
        const std::string field_path = join_path(path, key);
        const glz::schema *annotation = find_field_annotation<T>(key, original_field_name<T, I>());
        const auto validate_field = [&](const auto &field) {
            using F = std::remove_cvref_t<decltype(field)>;
            if constexpr (nullable_traits<F>::value) {
                if (!static_cast<bool>(field)) {
                    if (required) {
                        push_error(out, FieldError{field_path, "required", "required", {}});
                    }
                    return;
                }
            }
            validate_field_value(annotation, field, ctx, out, field_path, depth + 1);
        };
        const auto &raw_field = const_field<T, I>(value);
        if constexpr (is_glaze_field_wrapper_v<decltype(raw_field)>) {
            if constexpr (can_unwrap_glaze_field_v<decltype(raw_field)>) {
                validate_field(unwrap_glaze_field(raw_field));
            }
        } else {
            validate_field(raw_field);
        }
    }
}

inline std::string key_to_string_impl(std::string_view key) { return std::string{key}; }
inline std::string key_to_string_impl(const std::string &key) { return key; }

template <typename K> std::string map_key_to_string(const K &key) {
    if constexpr (std::is_convertible_v<const K &, std::string_view>) {
        return std::string{std::string_view{key}};
    } else if constexpr (std::is_arithmetic_v<K>) {
        return std::to_string(key);
    } else if constexpr (std::is_enum_v<K>) {
        return std::to_string(static_cast<std::underlying_type_t<K>>(key));
    } else {
        return "?";
    }
}

template <typename T>
void validate_value(const T &value, const ValidationContext &ctx, ValidationResult &out, const std::string &path,
                    std::size_t depth) {
    using D = std::remove_cvref_t<T>;
    if (depth > ctx.max_depth) {
        push_error(out, FieldError{path, "max_depth", "maximum validation nesting depth exceeded", {}});
        return;
    }
    const std::size_t before = out.errors.size();

    if constexpr (nullable_traits<D>::value) {
        if (!static_cast<bool>(value)) {
            return;
        }
        using Inner = typename nullable_traits<D>::type;
        validate_value<Inner>(*value, ctx, out, path, depth);
        return;
    } else if constexpr (is_std_variant<D>::value) {
        std::visit(
            [&](const auto &alternative) {
                using A = std::decay_t<decltype(alternative)>;
                validate_value<A>(alternative, ctx, out, path, depth + 1);
            },
            value);
    } else if constexpr (is_std_pair<D>::value) {
        validate_value<typename D::first_type>(value.first, ctx, out, index_path(path, 0), depth + 1);
        validate_value<typename D::second_type>(value.second, ctx, out, index_path(path, 1), depth + 1);
    } else if constexpr (is_map_v<D>) {
        if (value.size() > ctx.max_items) {
            push_error(out, FieldError{path, "too_many_items", "collection exceeds validation item limit", {}});
        } else if constexpr (is_std_unordered_map<D>::value &&
                             std::is_convertible_v<const typename D::key_type &, std::string_view>) {
            std::vector<const typename D::key_type *> keys;
            keys.reserve(value.size());
            for (const auto &entry : value) {
                keys.push_back(&entry.first);
            }
            std::sort(keys.begin(), keys.end(), [](const auto *a, const auto *b) { return *a < *b; });
            for (const auto *key : keys) {
                const auto found = value.find(*key);
                if (found != value.end()) {
                    validate_value<typename D::mapped_type>(found->second, ctx, out,
                                                            key_path(path, map_key_to_string(*key)), depth + 1);
                }
            }
        } else {
            for (const auto &entry : value) {
                validate_value<typename D::mapped_type>(entry.second, ctx, out,
                                                        key_path(path, map_key_to_string(entry.first)), depth + 1);
            }
        }
    } else if constexpr (is_sequence_v<D>) {
        if (value.size() > ctx.max_items) {
            push_error(out, FieldError{path, "too_many_items", "collection exceeds validation item limit", {}});
        } else if constexpr (std::is_same_v<D, std::vector<bool>>) {
            std::size_t index = 0;
            for (const auto &item : value) {
                const bool element = item;
                validate_value<bool>(element, ctx, out, index_path(path, index), depth + 1);
                ++index;
            }
        } else if constexpr (is_std_unordered_set<D>::value) {
            using E = typename D::value_type;
            std::vector<const E *> ordered;
            ordered.reserve(value.size());
            for (const auto &item : value) {
                ordered.push_back(&item);
            }
            if constexpr (requires(const E &a, const E &b) { a < b; }) {
                std::sort(ordered.begin(), ordered.end(), [](const E *a, const E *b) { return *a < *b; });
            } else if constexpr (glz::glaze_object_t<E> || glz::reflectable<E>) {
                std::vector<std::pair<std::string, const E *>> keyed;
                keyed.reserve(ordered.size());
                for (const E *item : ordered) {
                    const auto serialized = glz::write_json(*item);
                    keyed.emplace_back(serialized ? std::string{*serialized} : std::string{}, item);
                }
                std::sort(keyed.begin(), keyed.end(),
                          [](const auto &lhs, const auto &rhs) { return lhs.first < rhs.first; });
                ordered.clear();
                for (const auto &entry : keyed) {
                    ordered.push_back(entry.second);
                }
            }
            std::size_t index = 0;
            for (const E *item : ordered) {
                validate_value<E>(*item, ctx, out, index_path(path, index), depth + 1);
                ++index;
            }
        } else {
            using E = typename D::value_type;
            std::size_t index = 0;
            for (const auto &item : value) {
                validate_value<E>(item, ctx, out, index_path(path, index), depth + 1);
                ++index;
            }
        }
    } else if constexpr (is_reflectable_struct_v<D>) {
        constexpr auto required_bits = glz::required_fields<D, ValidationReadOpts{}>();
        [&]<std::size_t... I>(std::index_sequence<I...>) {
            (validate_struct_field<D, I>(value, ctx, out, path, depth, required_bits[I]), ...);
        }(std::make_index_sequence<glz::reflect<D>::size>{});
    } else {
        // Leaf value (string, number, enum, custom-serialized type).
    }

    if constexpr (has_rules_fields<D>) {
        apply_rules_fields(value, ctx, out, path);
    }
    if (out.errors.size() == before && !out.truncated) {
        if constexpr (has_rules_schema<D>) {
            apply_rules_schema(value, ctx, out, path);
        }
    }
}

} // namespace detail

// Glaze-aware validation entry point: applies glz::schema annotations through
// reflection plus any Rules<T> sidecar rules, recursively.
template <typename T> ValidationResult validate(const T &value, const ValidationContext &ctx = {}) {
    ValidationResult out;
    out.max_errors = ctx.max_errors;
    detail::validate_value<std::remove_cvref_t<T>>(value, ctx, out, {}, 0);
    return out;
}

namespace detail {} // namespace detail

} // namespace simple_http

#endif // SIMPLE_HTTP_HAS_GLAZE

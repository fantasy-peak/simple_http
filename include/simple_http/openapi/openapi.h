#pragma once

#include "simple_http/core/glaze_support.h"

#if SIMPLE_HTTP_HAS_GLAZE

// OpenAPI integration glue: JSON Schemas from C++ types via glaze's
// compile-time reflection. An aggregate struct is reflected with no metadata
// and `schema_json<T>()` returns its JSON Schema, which router.h records into
// the document model (openapi_doc.h).
//
// This header is compiled only when SIMPLE_HTTP_HAS_GLAZE is set (C++23 with
// glaze available); within it there is no per-route on/off switch. glaze backs
// proto/json.h, and documentation is per-route metadata:
// every route may carry an optional `openapi::doc()...` descriptor as its
// trailing argument (see Operation below), and a route without one is not
// documented and pays nothing. Collecting is always on, serving is opt-in via
// Router::serve_openapi().

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <glaze/json/schema.hpp>
#include <iterator>
#include <list>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include "simple_http/http/params.h"         // simple_http::path_params (openapi:: aliases it)
#include "simple_http/http/request.h"        // Request::param / Request::body for read_body
#include "simple_http/openapi/openapi_doc.h" // OpenApiSpec / OperationInfo, the model schema_json feeds

namespace simple_http {
namespace openapi {

// --- swagger-safe schema generation
// ------------------------------------------- glaze's write_json_schema emits
// JSON Schema 2020-12 with a `$defs` block and
// `#/$defs/...` references. Spliced into an OpenAPI document those references
// resolve against the document root, where no `$defs` exists — swagger-ui's
// resolver fails loudly on every `$ref`. So schemas are generated here by hand
// from glaze's reflection: nested types inline, top-level models hoisted into
// components.schemas under their C++ type name and referenced from the
// document root. Object properties emit `required` for every non-nullable
// field, matching glaze's error_on_missing_keys rule; glz::schema annotations
// supply formats, bounds, examples and enum values.

namespace schema_detail {
// Glaze writes named/meta enums as strings and plain enums as underlying ints.
template <typename T> consteval bool is_string_enum() noexcept {
    return std::is_enum_v<std::remove_cvref_t<T>> &&
           (glz::glaze_enum_t<std::remove_cvref_t<T>> || glz::meta_keys<std::remove_cvref_t<T>>);
}

template <typename T> struct is_optional : std::false_type {};
template <typename U> struct is_optional<std::optional<U>> : std::true_type {};
template <typename T> struct is_vector : std::false_type {};
template <typename U, typename A> struct is_vector<std::vector<U, A>> : std::true_type {};

inline void emit_schema_number(JsonOut &j, std::string_view key, const glz::schema::schema_number &value) {
    if (value.ptr == nullptr) {
        return;
    }
    bool finite = true;
    std::visit(
        [&finite](auto number) {
            using V = std::decay_t<decltype(number)>;
            if constexpr (std::is_floating_point_v<V>) {
                finite = std::isfinite(static_cast<double>(number));
            }
        },
        *value.ptr);
    if (!finite) {
        return;
    }
    j.key(key);
    std::visit(
        [&j](auto number) {
            using V = std::decay_t<decltype(number)>;
            if constexpr (std::is_same_v<V, std::int64_t>) {
                j.integer(number);
            } else if constexpr (std::is_same_v<V, std::uint64_t>) {
                j.uinteger(number);
            } else {
                j.number(static_cast<double>(number));
            }
        },
        *value.ptr);
}

// defaultValue / constant accept any JSON scalar.
inline void emit_schema_any(JsonOut &j, std::string_view key, const glz::schema::schema_any &value) {
    if (value.index() == 0) { // monostate = not set
        return;
    }
    if (const auto *number = std::get_if<double>(&value); number != nullptr && !std::isfinite(*number)) {
        return;
    }
    j.key(key);
    std::visit(
        [&j](auto scalar) {
            using V = std::decay_t<decltype(scalar)>;
            if constexpr (std::is_same_v<V, bool>) {
                j.boolean(scalar);
            } else if constexpr (std::is_same_v<V, std::int64_t>) {
                j.integer(scalar);
            } else if constexpr (std::is_same_v<V, std::uint64_t>) {
                j.uinteger(scalar);
            } else if constexpr (std::is_same_v<V, double>) {
                j.number(scalar);
            } else if constexpr (std::is_same_v<V, std::string_view>) {
                j.str(scalar);
            }
        },
        value);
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

// A field's glaze_json_schema decoration: the annotation struct may name a
// subset of the data fields, so the match is by member name, not by index.
// Mirrors the metadata/validation keywords glz::schema exposes; utoipa's field
// attributes cover the same ground.
template <typename T, typename F> void render_field_annotations(JsonOut &j, std::string_view field_name) {
    if constexpr (glz::json_schema_t<T>) {
        using Ann = std::decay_t<decltype(glz::json_schema_v<T>)>;
        Ann ann = glz::json_schema_v<T>;
        std::size_t i = 0;
        glz::for_each_field(ann, [&](auto &a) {
            if (std::string_view{glz::reflect<Ann>::keys[i]} != field_name) {
                ++i;
                return;
            }
            if constexpr (requires { a.title; }) {
                if (a.title.has_value()) {
                    j.key("title");
                    j.str(a.title.value());
                }
            }
            if constexpr (requires { a.description; }) {
                if (a.description.has_value()) {
                    j.key("description");
                    j.str(a.description.value());
                }
            }
            if constexpr (requires { a.defaultValue; }) {
                if (a.defaultValue.ptr) {
                    emit_schema_any(j, "default", *a.defaultValue);
                }
            }
            if constexpr (requires { a.deprecated; }) {
                if (a.deprecated.has_value()) {
                    j.key("deprecated");
                    j.boolean(*a.deprecated);
                }
            }
            if constexpr (requires { a.readOnly; }) {
                if (a.readOnly.has_value()) {
                    j.key("readOnly");
                    j.boolean(*a.readOnly);
                }
            }
            if constexpr (requires { a.writeOnly; }) {
                if (a.writeOnly.has_value()) {
                    j.key("writeOnly");
                    j.boolean(*a.writeOnly);
                }
            }
            if constexpr (requires { a.constant; }) {
                if (a.constant.ptr) {
                    emit_schema_any(j, "const", *a.constant);
                }
            }
            if constexpr (requires { a.examples; }) {
                if (a.examples.ptr) {
                    j.key("examples");
                    j.begin_array();
                    for (const auto example : *a.examples) {
                        j.str(example);
                    }
                    j.end_array();
                }
            }
            if constexpr (requires { a.format; }) {
                if (a.format.has_value()) {
                    const std::string_view format = defined_format_name(*a.format);
                    if (!format.empty()) {
                        j.key("format");
                        j.str(format);
                    }
                }
            }
            if constexpr (requires { a.minLength; }) {
                if (a.minLength.ptr) {
                    j.key("minLength");
                    j.uinteger(*a.minLength);
                }
            }
            if constexpr (requires { a.maxLength; }) {
                if (a.maxLength.ptr) {
                    j.key("maxLength");
                    j.uinteger(*a.maxLength);
                }
            }
            if constexpr (requires { a.pattern; }) {
                if (a.pattern.has_value()) {
                    j.key("pattern");
                    j.str(a.pattern.value());
                }
            }
            if constexpr (requires { a.minimum; }) {
                emit_schema_number(j, "minimum", a.minimum);
            }
            if constexpr (requires { a.maximum; }) {
                emit_schema_number(j, "maximum", a.maximum);
            }
            if constexpr (requires { a.exclusiveMinimum; }) {
                emit_schema_number(j, "exclusiveMinimum", a.exclusiveMinimum);
            }
            if constexpr (requires { a.exclusiveMaximum; }) {
                emit_schema_number(j, "exclusiveMaximum", a.exclusiveMaximum);
            }
            if constexpr (requires { a.multipleOf; }) {
                emit_schema_number(j, "multipleOf", a.multipleOf);
            }
            if constexpr (requires { a.minProperties; }) {
                if (a.minProperties.ptr) {
                    j.key("minProperties");
                    j.uinteger(*a.minProperties);
                }
            }
            if constexpr (requires { a.maxProperties; }) {
                if (a.maxProperties.ptr) {
                    j.key("maxProperties");
                    j.uinteger(*a.maxProperties);
                }
            }
            if constexpr (requires { a.minItems; }) {
                if (a.minItems.ptr) {
                    j.key("minItems");
                    j.uinteger(*a.minItems);
                }
            }
            if constexpr (requires { a.maxItems; }) {
                if (a.maxItems.ptr) {
                    j.key("maxItems");
                    j.uinteger(*a.maxItems);
                }
            }
            if constexpr (requires { a.uniqueItems; }) {
                if (a.uniqueItems.has_value()) {
                    j.key("uniqueItems");
                    j.boolean(*a.uniqueItems);
                }
            }
            if constexpr (requires { a.enumeration; }) {
                if (a.enumeration.ptr) {
                    j.key("enum");
                    j.begin_array();
                    for (const auto value : *a.enumeration.ptr) {
                        j.str(value);
                    }
                    j.end_array();
                }
            }
            ++i;
        });
    }
}

// The types already on the current expansion path. A recursive type
// (`struct Node { std::vector<Node> children; }`) would otherwise expand until
// the stack dies; stopping at the first repeat emits the permissive `{}` for
// the self-reference instead. The list is a template parameter, so this is
// decided at compile time and costs nothing at runtime.
template <typename... Ts> struct type_list {};

template <typename T, typename List> struct type_in_list;
template <typename T, typename... Ts>
struct type_in_list<T, type_list<Ts...>> : std::bool_constant<(std::is_same_v<T, Ts> || ...)> {};

template <typename T> struct is_shared_ptr : std::false_type {};
template <typename T> struct is_shared_ptr<std::shared_ptr<T>> : std::true_type {};
template <typename T> struct is_unique_ptr : std::false_type {};
template <typename T> struct is_unique_ptr<std::unique_ptr<T>> : std::true_type {};

template <typename T> struct is_std_array : std::false_type {};
template <typename E, std::size_t N> struct is_std_array<std::array<E, N>> : std::true_type {};

template <typename T> struct is_map : std::false_type {};
template <typename K, typename V, typename C, typename A> struct is_map<std::map<K, V, C, A>> : std::true_type {};
template <typename K, typename V, typename H, typename E, typename A>
struct is_map<std::unordered_map<K, V, H, E, A>> : std::true_type {};

template <typename T> struct is_set : std::false_type {};
template <typename T, typename C, typename A> struct is_set<std::set<T, C, A>> : std::true_type {};
template <typename T, typename H, typename E, typename A>
struct is_set<std::unordered_set<T, H, E, A>> : std::true_type {};

template <typename T> struct is_sequence : std::false_type {};
template <typename T, typename A> struct is_sequence<std::deque<T, A>> : std::true_type {};
template <typename T, typename A> struct is_sequence<std::list<T, A>> : std::true_type {};

template <typename T> struct is_pair : std::false_type {};
template <typename A, typename B> struct is_pair<std::pair<A, B>> : std::true_type {};

template <typename T> struct is_variant : std::false_type {};
template <typename... A> struct is_variant<std::variant<A...>> : std::true_type {};

template <typename T> struct is_time_point : std::false_type {};
template <typename Clock, typename Duration>
struct is_time_point<std::chrono::time_point<Clock, Duration>> : std::true_type {};

// glaze's requiredness rule: with error_on_missing_keys a member is required
// unless it is nullable; meta<T>::requires_key may override it per field.
template <typename T, typename F> constexpr bool field_required(std::string_view key) {
    if constexpr (requires { glz::meta<T>::requires_key(key, glz::nullable_like<F>); }) {
        return glz::meta<T>::requires_key(key, glz::nullable_like<F>);
    } else if constexpr (requires { glz::meta<T>::required; }) {
        for (const auto value : glz::meta<T>::required) {
            if (std::string_view{value} == key) {
                return true;
            }
        }
        return !glz::nullable_like<F>;
    } else {
        return !glz::nullable_like<F>;
    }
}

// Whether a field's annotation declares `format`, so emit_type leaves its
// type-derived format out and the annotation wins (no duplicate key).
template <typename T> bool annotation_has_format(std::string_view field_name) {
    if constexpr (glz::json_schema_t<T>) {
        using Ann = std::decay_t<decltype(glz::json_schema_v<T>)>;
        Ann ann = glz::json_schema_v<T>;
        bool found = false;
        std::size_t i = 0;
        glz::for_each_field(ann, [&](auto &a) {
            if (std::string_view{glz::reflect<Ann>::keys[i]} == field_name) {
                if constexpr (requires { a.format; }) {
                    found = a.format.has_value();
                }
            }
            ++i;
        });
        return found;
    } else {
        return false;
    }
}

template <typename T> bool annotation_has_enumeration(std::string_view field_name) {
    if constexpr (glz::json_schema_t<T>) {
        using Ann = std::decay_t<decltype(glz::json_schema_v<T>)>;
        Ann ann = glz::json_schema_v<T>;
        bool found = false;
        std::size_t i = 0;
        glz::for_each_field(ann, [&](auto &a) {
            if (std::string_view{glz::reflect<Ann>::keys[i]} == field_name) {
                if constexpr (requires { a.enumeration; }) {
                    found = a.enumeration.ptr != nullptr;
                }
            }
            ++i;
        });
        return found;
    } else {
        return false;
    }
}

template <typename T, typename... Seen>
void emit_type(JsonOut &j, type_list<Seen...> seen = {}, std::size_t depth = 0, bool skip_default_format = false,
               bool skip_string_enum = false);

// The value-or-null shape used by optional and the owning pointers.
template <typename V, typename... Seen>
void emit_nullable(JsonOut &j, type_list<Seen...> seen, std::size_t depth, bool skip_default_format = false,
                   bool skip_string_enum = false) {
    j.key("anyOf");
    j.begin_array();
    j.begin_object();
    emit_type<V>(j, seen, depth + 1, skip_default_format, skip_string_enum);
    j.end_object();
    j.begin_object();
    j.key("type");
    j.str("null");
    j.end_object();
    j.end_array();
}

template <typename D, typename... Seen, std::size_t... I>
void emit_variant(JsonOut &j, type_list<Seen...> seen, std::size_t depth, std::index_sequence<I...>,
                  bool skip_default_format = false, bool skip_string_enum = false) {
    j.key("anyOf");
    j.begin_array();
    ((j.begin_object(),
      emit_type<std::variant_alternative_t<I, D>>(j, seen, depth + 1, skip_default_format, skip_string_enum),
      j.end_object()),
     ...);
    j.end_array();
}

// OpenAPI's standard integer formats, the same int32/int64 split utoipa emits.
template <typename D> constexpr std::string_view integer_format() {
    if constexpr (std::is_signed_v<D>) {
        return sizeof(D) <= 4 ? std::string_view{"int32"} : std::string_view{"int64"};
    } else {
        return sizeof(D) <= 4 ? std::string_view{"uint32"} : std::string_view{"uint64"};
    }
}

// Writes the JSON Schema *content* of an already-open object for type T: the
// "type"/"anyOf"/"items"/"properties" keys, never the enclosing braces.
// Nothing here relies on glaze's schema output — only its reflection.
template <typename T, typename... Seen>
void emit_type(JsonOut &j, type_list<Seen...>, std::size_t depth, bool skip_default_format, bool skip_string_enum) {
    using D = std::remove_cvref_t<T>;
    // A type already on this path is recursive: close it as "any" rather than
    // expanding forever. The depth check is a backstop for pathologically deep
    // (but non-cyclic) types.
    if constexpr (type_in_list<D, type_list<Seen...>>::value) {
        // Must be an `else`, not a plain `return`: `if constexpr` only discards
        // the branch it is in, and the rest of the body would still instantiate
        // the recursive emit_type<> call.
        return;
    } else {
        if (depth > 64)
            return;

        using next_list = type_list<Seen..., D>;
        if constexpr (std::is_same_v<D, bool>) {
            j.key("type");
            j.str("boolean");
        } else if constexpr (std::is_same_v<D, char>) {
            j.key("type");
            j.str("string");
        } else if constexpr (std::is_integral_v<D>) {
            j.key("type");
            j.str("integer");
            constexpr std::string_view format = integer_format<D>();
            if constexpr (!format.empty()) {
                if (!skip_default_format) {
                    j.key("format");
                    j.str(format);
                }
            }
        } else if constexpr (std::is_floating_point_v<D>) {
            j.key("type");
            j.str("number");
            if (!skip_default_format) {
                j.key("format");
                j.str(std::is_same_v<D, float> ? "float" : "double");
            }
        } else if constexpr (std::is_same_v<D, std::string> || std::is_same_v<D, std::string_view> ||
                             std::is_same_v<D, std::u8string>) {
            j.key("type");
            j.str("string");
        } else if constexpr (std::is_enum_v<D>) {
            if constexpr (is_string_enum<D>()) {
                j.key("type");
                j.str("string");
                // glz::meta<T> enumerate(...) makes the wire values recoverable.
                if constexpr (glz::glaze_enum_t<D> || glz::meta_keys<D>) {
                    if (!skip_string_enum) {
                        j.key("enum");
                        j.begin_array();
                        for (std::size_t i = 0; i < glz::reflect<D>::size; ++i) {
                            j.str(std::string_view{glz::reflect<D>::keys[i]});
                        }
                        j.end_array();
                    }
                }
            } else {
                // Glaze writes a plain enum through its underlying integer type.
                emit_type<std::underlying_type_t<D>>(j, next_list{}, depth + 1, skip_default_format);
            }
        } else if constexpr (is_time_point<D>::value) {
            if constexpr (glz::is_calendar_time_point<D>) {
                j.key("type");
                j.str("string");
                if (!skip_default_format) {
                    j.key("format");
                    j.str("date-time");
                }
            } else {
                // steady_clock/high_resolution_clock serialize as their count.
                emit_type<typename D::rep>(j, next_list{}, depth + 1, skip_default_format);
            }
        } else if constexpr (is_optional<D>::value) {
            emit_nullable<typename D::value_type>(j, next_list{}, depth, skip_default_format, skip_string_enum);
        } else if constexpr (is_shared_ptr<D>::value || is_unique_ptr<D>::value) {
            emit_nullable<typename D::element_type>(j, next_list{}, depth, skip_default_format, skip_string_enum);
        } else if constexpr (glz::array_char_t<D>) {
            // std::array<char,N> is serialized as a JSON string by Glaze.
            j.key("type");
            j.str("string");
        } else if constexpr (is_vector<D>::value || is_std_array<D>::value) {
            j.key("type");
            j.str("array");
            j.key("items");
            j.begin_object();
            emit_type<typename D::value_type>(j, next_list{}, depth + 1);
            j.end_object();
            if constexpr (is_std_array<D>::value) {
                j.key("minItems");
                j.uinteger(std::tuple_size_v<D>);
                j.key("maxItems");
                j.uinteger(std::tuple_size_v<D>);
            }
        } else if constexpr (is_set<D>::value) {
            j.key("type");
            j.str("array");
            j.key("uniqueItems");
            j.boolean(true);
            j.key("items");
            j.begin_object();
            emit_type<typename D::value_type>(j, next_list{}, depth + 1);
            j.end_object();
        } else if constexpr (is_sequence<D>::value) {
            j.key("type");
            j.str("array");
            j.key("items");
            j.begin_object();
            emit_type<typename D::value_type>(j, next_list{}, depth + 1);
            j.end_object();
        } else if constexpr (is_map<D>::value) {
            j.key("type");
            j.str("object");
            j.key("additionalProperties");
            j.begin_object();
            emit_type<typename D::mapped_type>(j, next_list{}, depth + 1);
            j.end_object();
        } else if constexpr (is_pair<D>::value) {
            j.key("type");
            j.str("array");
            j.key("prefixItems");
            j.begin_array();
            j.begin_object();
            emit_type<typename D::first_type>(j, next_list{}, depth + 1);
            j.end_object();
            j.begin_object();
            emit_type<typename D::second_type>(j, next_list{}, depth + 1);
            j.end_object();
            j.end_array();
            j.key("minItems");
            j.uinteger(2);
            j.key("maxItems");
            j.uinteger(2);
        } else if constexpr (is_variant<D>::value) {
            emit_variant<D>(j, next_list{}, depth, std::make_index_sequence<std::variant_size_v<D>>{},
                            skip_default_format, skip_string_enum);
        } else if constexpr (std::is_aggregate_v<D> || glz::glaze_object_t<D>) {
            j.key("type");
            j.str("object");
            if constexpr (std::is_default_constructible_v<D>) {
                // One property per serialized reflected field; glaze's own
                // requiredness rule is mirrored so the document matches
                // error_on_missing_keys (non-nullable fields are required).
                std::vector<std::string_view> required_fields;
                j.key("properties");
                j.begin_object();
                D dummy{};
                const auto visit = [&]<std::size_t... I>(std::index_sequence<I...>) {
                    (([&] {
                         if constexpr (!glz::skipped_by_meta<D, I, glz::operation::serialize>) {
                             auto &field = [&]() -> decltype(auto) {
                                 if constexpr (glz::glaze_object_t<D>) {
                                     return glz::get_member(dummy, glz::get<I>(glz::reflect<D>::values));
                                 } else {
                                     auto tie = glz::to_tie(dummy);
                                     return glz::get_member(dummy, glz::get<I>(tie));
                                 }
                             }();
                             using F = std::remove_cvref_t<decltype(field)>;
                             if constexpr (!glz::always_skipped<F>) {
                                 const std::string_view field_name{glz::reflect<D>::keys[I]};
                                 j.key(field_name);
                                 j.begin_object();
                                 emit_type<F>(j, next_list{}, depth + 1, annotation_has_format<D>(field_name),
                                              annotation_has_enumeration<D>(field_name));
                                 render_field_annotations<D, F>(j, field_name);
                                 j.end_object();
                                 if (field_required<D, F>(field_name)) {
                                     required_fields.push_back(field_name);
                                 }
                             }
                         }
                     }()),
                     ...);
                };
                visit(std::make_index_sequence<glz::reflect<D>::size>{});
                j.end_object();
                if (!required_fields.empty()) {
                    j.key("required");
                    j.begin_array();
                    for (const auto field_name : required_fields) {
                        j.str(field_name);
                    }
                    j.end_array();
                }
                j.key("additionalProperties");
                j.boolean(false);
            }
            // A non-default-constructible aggregate is documented as an open object:
            // reflection needs an instance, and refusing to compile would be worse.
        } else {
            // A type whose JSON shape only glaze's serializer knows (a custom
            // to_json, a chrono type, ...): the permissive schema is the honest one.
            // Emitting nothing here leaves `{}` inside the caller's object.
        }
    }
}
} // namespace schema_detail

// The inline, ref-free JSON Schema for a serializable type as a raw JSON
// string.
template <typename T> std::string schema_json() {
    JsonOut j;
    j.begin_object();
    schema_detail::emit_type<T>(j);
    j.end_object();
    return std::move(j).take();
}

// The type's glaze name ("ns::Pet", "std::vector<...>"). OpenApiSpec turns it
// into a components.schemas key; utoipa/swaggo name components after the type
// the same way.
template <typename T> std::string schema_name() { return std::string{glz::name_v<std::remove_cvref_t<T>>}; }

// --- request-body validation (400 / 422)
// -------------------------------------- The outcome of validating a request
// body against its declared type: the status an API should answer — 400 when
// the body is unreadable, malformed, or type-mismatched; 422 when it is valid
// JSON but violates the declared required fields — and a message the handler
// can put in its error body. The response shape (which JSON / which headers)
// stays the handler's call.
struct BodyReadError {
    int status{simple_http::status::bad_request};
    std::string message;
};

namespace detail {
struct StrictBodyOpts : glz::opts {
    bool validate_trailing_whitespace = true;
    constexpr StrictBodyOpts() : glz::opts{.error_on_missing_keys = true} {}
};
} // namespace detail

// Reads and validates the body against the declared Req type. Returns nullopt
// and fills `err` on failure; the handler chooses the error response shape.
template <typename TReq> capy::task<std::optional<TReq>> async_read_body(Request &req, BodyReadError &err) {
    static_assert(!simple_http::detail::has_non_owning_view_fields<TReq>(),
                  "async_read_body<T>: non-owning view fields (string_view/span) would dangle; use std::string");
    auto [ec, raw] = co_await req.body().read_all();
    if (ec) {
        err = {ec == std::errc::message_size ? 413 : 400, "request body unreadable"};
        co_return std::nullopt;
    }
    constexpr detail::StrictBodyOpts strict_body{};
    TReq out{};
    if (auto read_ec = glz::read<strict_body>(out, raw); !read_ec) {
        co_return std::optional<TReq>(std::move(out));
    }
    constexpr simple_http::detail::StrictJsonOpts lenient_opts{};
    TReq lenient{};
    if (auto lax = glz::read<lenient_opts>(lenient, raw); !lax) {
        err = {422, "request body violates the declared required fields"};
    } else {
        err = {400, "request body is malformed for the declared type"};
    }
    co_return std::nullopt;
}

// Marker: "no request body". A route that takes no body simply omits
// `.request_body<T>()`; NoBody is kept as the explicit second type where a
// path-parameter struct is present but no body — the axum `Path(params)`
// handler:
//     server.route({Method::Get}, "/orders/{order_id}/items/{item_id}", handler,
//                  openapi::doc().path_params<OrderItemParams>().response<Order>());
struct NoBody {};

// The axum `Path<Params>` extractor, kept out of the handler signature: the
// captures of a template route are deserialized into `Params` by field name
// (glaze reflection), exactly the same "field name == {name}" contract. A
// missing or unparsable capture yields nullopt, and the handler decides (404).
// Forwards to the always-on proto/params.h version — OpenAPI just re-exports
// it so typed routes read the same as the untyped ones.
template <typename T> std::optional<T> path_params(const Request &req) { return simple_http::path_params<T>(req); }

// The `Params` field names, from glaze reflection — the set a route template's
// `{name}` segments must equal at registration.
template <typename T> std::vector<std::string> param_field_names() {
    std::vector<std::string> out;
    T dummy{};
    std::size_t i = 0;
    glz::for_each_field(dummy, [&](auto &) { out.emplace_back(glz::reflect<T>::keys[i++]); });
    return out;
}

// Whether a template's `{name}` set equals `Params`'s field-name set (both
// compared as sorted sets, order irrelevant — matching is by name).
inline bool params_match_template_names(const std::vector<std::string> &fields_in,
                                        const std::vector<std::string> &template_names_in) {
    if (fields_in.size() != template_names_in.size()) {
        return false;
    }
    auto fields = fields_in;
    auto template_names = template_names_in;
    std::sort(fields.begin(), fields.end());
    std::sort(template_names.begin(), template_names.end());
    return fields == template_names;
}

// The path-parameter declarations for a `Params`-typed route: one per field,
// name + the field's own schema + required, in field order. utoipa/axum derive
// path parameters from the struct; this is that derivation.
template <typename T> std::vector<Param> path_params_schema() {
    std::vector<Param> out;
    T dummy{};
    std::size_t i = 0;
    glz::for_each_field(dummy, [&](auto &field) {
        const std::string_view name = std::string_view{glz::reflect<T>::keys[i++]};
        using Field = std::remove_cvref_t<decltype(field)>;
        out.push_back(Param{std::string{name}, ParamIn::Path, true, {}, schema_json<Field>()});
    });
    return out;
}

// A response-header declaration (OAS `responses.<code>.headers`), with the
// value type's inline schema:
//     openapi::Response rl = openapi::resp<ErrorBody>(429, "rate limited");
//     rl.headers = {{"Retry-After",
//     openapi::response_header<std::uint64_t>("seconds to wait")}};
// Success responses attach theirs via Operation::response_header<T>.
template <typename T> ResponseHeader response_header(std::string description = {}) {
    return {std::move(description), schema_json<T>()};
}

// Declares one response of an operation beyond the success one — an error
// body, a redirect, a status the handler answers. `T` is the body type (glaze
// schema captured now), `status` and `description` are what the document says.
// Pass as many as the handler may produce, via Operation::error<T>(...) (or
// hand a customised one to Operation::response(Response)):
//     openapi::doc().error<BadRequest>(status::bad_request, "invalid body")
//                   .error<Conflict>(status::conflict, "name taken"));
template <typename T>
Response resp(int status, std::string description = {}, std::string content_type = "application/json") {
    return Response{status, std::move(description), std::move(content_type), schema_json<T>(), {}, schema_name<T>()};
}

// utoipa's params(IntoParams): a parameter declaration. The name and location
// are explicit (C++23 reflection cannot derive member names into parameters),
// but the schema still comes from the type automatically:
//     openapi::query<std::string>("q", {.description = "search term"}),
//     openapi::path<std::int64_t>("id"),  // path params are always required
//     openapi::header<std::string>("x-token", {.required = true})
struct ParamOptions {
    bool required{false};
    std::string description;
};

namespace detail {
template <typename T> Param make_param(std::string name, ParamIn in, ParamOptions opts) {
    return {std::move(name), in, opts.required, std::move(opts.description), schema_json<T>()};
}
} // namespace detail

template <typename T> Param query(std::string name, ParamOptions opts = {}) {
    return detail::make_param<T>(std::move(name), ParamIn::Query, std::move(opts));
}
template <typename T> Param path(std::string name, ParamOptions opts = {}) {
    // OAS requires every path parameter to be required; a caller cannot
    // accidentally emit an invalid document.
    opts.required = true;
    return detail::make_param<T>(std::move(name), ParamIn::Path, std::move(opts));
}
template <typename T> Param header(std::string name, ParamOptions opts = {}) {
    return detail::make_param<T>(std::move(name), ParamIn::Header, std::move(opts));
}
template <typename T> Param cookie(std::string name, ParamOptions opts = {}) {
    return detail::make_param<T>(std::move(name), ParamIn::Cookie, std::move(opts));
}

// Security scheme factories for OpenApiSpec::security_scheme(name, scheme):
//     server.openapi().security_scheme("bearer", openapi::bearer());
//     server.openapi().security_scheme("key",   openapi::api_key("X-Api-Key"));
// An operation declares it is behind one or more of these via
// OperationInfo::security = {"bearer"} — utoipa's security(("bearer" = [])).
inline SecurityScheme bearer() { return {"http", "bearer", {}, {}}; }
inline SecurityScheme basic() { return {"http", "basic", {}, {}}; }
inline SecurityScheme api_key(std::string name, std::string in = "header") {
    return {"apiKey", {}, std::move(in), std::move(name)};
}

// --- per-route operation descriptor -----------------------------------------
// A route annotates its OAS operation with a value built here, passed as the
// optional trailing argument of route(). A route with no descriptor is not
// documented and pays nothing; there is no per-route on/off switch and no
// template-arity overload set — every setter below reduces its type to runtime
// data (a schema string, capured field names) at the call site, so the router
// only ever sees one plain object.
//
//     server.route({Method::Post}, "/pets", handler,
//         openapi::doc()
//             .request_body<CreatePetReq>()
//             .response<Pet>(status::created)
//             .error<ErrorBody>(status::bad_request, "invalid body")
//             .summary("create a pet")
//             .security({"bearer"}));
//
// The `path_params<P>()` form is the axum `Path<P>` contract: P's field names
// must equal the route template's `{name}`s (checked at registration) and each
// field's type is that path parameter's schema.

class Operation {
  public:
    // --- typed slots: the type is reduced to its schema string right here ---
    template <typename T> Operation &request_body() {
        m_request_schema = schema_json<T>();
        m_request_schema_name = schema_name<T>();
        return *this;
    }
    // The success response body and status (200 unless declared otherwise).
    template <typename T> Operation &response(int status = 200) {
        m_response_schema = schema_json<T>();
        m_response_schema_name = schema_name<T>();
        m_info.success_status = status;
        return *this;
    }
    // A whole response declared by value — openapi::resp<T>() customised (e.g.
    // with headers) before being handed over. An error, a redirect, anything.
    Operation &response(Response r) {
        m_extras.push_back(std::move(r));
        return *this;
    }
    template <typename T> Operation &error(int status, std::string description = {}) {
        m_extras.push_back(resp<T>(status, std::move(description)));
        return *this;
    }

    // --- parameters ---
    template <typename T> Operation &query(std::string name, ParamOptions opts = {}) {
        m_params.push_back(openapi::query<T>(std::move(name), opts));
        return *this;
    }
    template <typename T> Operation &header(std::string name, ParamOptions opts = {}) {
        m_params.push_back(openapi::header<T>(std::move(name), opts));
        return *this;
    }
    template <typename T> Operation &cookie(std::string name, ParamOptions opts = {}) {
        m_params.push_back(openapi::cookie<T>(std::move(name), opts));
        return *this;
    }
    // Declare/override one path parameter by name (the template already implies
    // the rest).
    template <typename T> Operation &path_param(std::string name, ParamOptions opts = {}) {
        m_params.push_back(openapi::path<T>(std::move(name), opts));
        return *this;
    }
    // The path-parameter struct: one document parameter per field, and the
    // binding to the route template checked at registration.
    template <typename P> Operation &path_params() {
        for (auto &p : path_params_schema<P>()) {
            m_params.push_back(std::move(p));
        }
        m_path_field_names = param_field_names<P>();
        m_has_path_params = true;
        return *this;
    }
    // A response header on the success response.
    template <typename T> Operation &response_header(std::string name, std::string description = {}) {
        m_info.response_headers.emplace_back(std::move(name), openapi::response_header<T>(std::move(description)));
        return *this;
    }

    // --- free-text metadata (OperationInfo fields) ---
    Operation &summary(std::string v) {
        m_info.summary = std::move(v);
        return *this;
    }
    Operation &tag(std::string v) {
        m_info.tag = std::move(v);
        return *this;
    }
    Operation &description(std::string v) {
        m_info.description = std::move(v);
        return *this;
    }
    Operation &operation_id(std::string v) {
        m_info.operation_id = std::move(v);
        return *this;
    }
    Operation &deprecated(bool v = true) {
        m_info.deprecated = v;
        return *this;
    }
    // The names of components.securitySchemes this operation is behind.
    Operation &security(std::vector<std::string> names) {
        m_info.security.insert(m_info.security.end(), std::make_move_iterator(names.begin()),
                               std::make_move_iterator(names.end()));
        return *this;
    }
    Operation &request_required(bool v = true) {
        m_info.request_required = v;
        return *this;
    }
    Operation &request_content_type(std::string v) {
        m_info.request_content_type = std::move(v);
        return *this;
    }
    Operation &response_content_type(std::string v) {
        m_info.response_content_type = std::move(v);
        return *this;
    }

    // --- read-back: the router's record step and the registration check ---
    const OperationInfo &info() const { return m_info; }
    const std::string &request_schema() const { return m_request_schema; }
    const std::string &response_schema() const { return m_response_schema; }
    const std::string &request_schema_name() const { return m_request_schema_name; }
    const std::string &response_schema_name() const { return m_response_schema_name; }
    const std::vector<Param> &params() const { return m_params; }
    const std::vector<Response> &extras() const { return m_extras; }
    // Whether the path-parameter struct (when one was declared) matches the
    // route template's `{name}`s — the registration-time binding check.
    bool path_params_match(std::string_view path) const {
        return !m_has_path_params || params_match_template_names(m_path_field_names, template_param_names(path));
    }

  private:
    OperationInfo m_info;
    std::string m_request_schema;
    std::string m_response_schema;
    std::string m_request_schema_name;
    std::string m_response_schema_name;
    std::vector<Param> m_params;
    std::vector<Response> m_extras;
    std::vector<std::string> m_path_field_names;
    bool m_has_path_params{false};
};

// A fresh descriptor: openapi::doc().response<Pet>()...
inline Operation doc() { return {}; }

// Records a route's descriptor into the document, the router's registration
// step. Path parameters the operation did not declare are filled from the
// template (string schema), a declared one winning.
inline void record_operation(OpenApiSpec &spec, const Operation &op, const std::vector<Method> &methods,
                             const std::string &path) {
    const std::vector<Param> template_params = template_path_params(path);
    std::vector<Param> params;
    for (const auto &param : op.params()) {
        if (param.in == ParamIn::Path) {
            const bool in_template = std::any_of(template_params.begin(), template_params.end(),
                                                 [&](const Param &candidate) { return candidate.name == param.name; });
            if (!in_template) {
                continue; // path parameter that names no template segment is invalid
            }
        }
        const auto existing = std::find_if(params.begin(), params.end(), [&](const Param &candidate) {
            return candidate.name == param.name && candidate.in == param.in;
        });
        if (existing != params.end()) {
            *existing = param; // last declaration wins, no duplicate parameters
        } else {
            params.push_back(param);
        }
    }
    merge_path_params(params, path);
    spec.add_operation(methods, path, op.info(), op.request_schema(), op.response_schema(), std::move(params),
                       op.extras(), op.request_schema_name(), op.response_schema_name());
}

} // namespace openapi
} // namespace simple_http

#endif // SIMPLE_HTTP_HAS_GLAZE

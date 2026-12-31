#pragma once

// Typed request extractors for the coroutine-native backend (axum
// `FromRequest`, but compile-time typed).
//
// An extractor declares one value a handler needs -- path parameters, query,
// JSON body, form body, application state, a header, a cookie -- and knows how
// to parse it and how to reject it. `extract<...>(handler)` wraps an ordinary
// coroutine handler: the extractors run first, the first failure is answered as
// a 400/422/500 JSON error, and the handler is never entered. The wrapper is a
// normal Handler, so Router registration and middleware are unchanged.
//
//     router.post("/users/{id}",
//         simple_http::extract<simple_http::Path<UserParams>, simple_http::Json<CreateUser>>(
//             [](const UserParams &p, CreateUser in, Request &req, Response &res) -> Task {
//                 res.status(simple_http::status::created);
//                 co_await res.send("ok");
//             }));
//
// Extracted values are passed first, then Request& and Response&. At most one
// body extractor (Json/Form/Text/Bytes) may appear: the body stream can be
// consumed only once. Use Valid<E> around an extractor to run validate<T>()
// (validation.h / validation_rules.h).
//
// Path/Query/Json/Form use glaze reflection and are gated on
// SIMPLE_HTTP_HAS_GLAZE (core/glaze_support.h); Text, Bytes, State, Header,
// Cookie and Valid<...> work in a plain build.

#include <array>
#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>

#include "simple_http/core/async_types.h"
#include "simple_http/core/glaze_support.h"
#include "simple_http/core/http_status.h"
#include "simple_http/http/error_body.h"
#include "simple_http/http/handler.h" // Handler
#include "simple_http/http/json.h"
#include "simple_http/http/params.h"
#include "simple_http/http/request.h"
#include "simple_http/http/response.h"
#include "simple_http/http/validation.h"

#if SIMPLE_HTTP_HAS_GLAZE
#include <glaze/json/generic.hpp>

#include "simple_http/http/validation_rules.h"
#endif

namespace simple_http {

// Extractors share HttpError with handler error returns so both layers render
// the same JSON error envelope.
using ExtractError = HttpError;

namespace detail {
inline ExtractError extract_ok() { return HttpError{}; }

#if SIMPLE_HTTP_HAS_GLAZE
// Walks a lenient JSON DOM together with T's requiredness metadata to recover
// the full field path for a missing required key (glaze itself only reports the
// leaf key in `custom_error_message`). Returns false when no required key is
// missing, e.g. when `missing_key` came from a variant discriminator or another
// non-object shape error, so the caller keeps the 400 invalid_json response.
template <typename T>
bool locate_missing_required(const glz::generic &json, const std::string &path, std::string &missing_path,
                             std::size_t depth) {
    using D = std::remove_cvref_t<T>;
    if (depth > 24) {
        return false;
    }
    if constexpr (nullable_traits<D>::value) {
        if (json.holds<std::nullptr_t>()) {
            return false;
        }
        using Inner = typename nullable_traits<D>::type;
        return locate_missing_required<Inner>(json, path, missing_path, depth + 1);
    } else if constexpr (is_std_variant<D>::value || is_std_pair<D>::value) {
        return false;
    } else if constexpr (is_map_v<D>) {
        using K = typename D::key_type;
        if constexpr (std::is_convertible_v<const K &, std::string_view>) {
            const auto *object = json.template get_if<typename glz::generic::object_t>();
            if (object == nullptr) {
                return false;
            }
            for (const auto &entry : *object) {
                const std::string child_path = key_path(path, std::string_view{entry.first});
                if (locate_missing_required<typename D::mapped_type>(entry.second, child_path, missing_path,
                                                                     depth + 1)) {
                    return true;
                }
            }
        }
        return false;
    } else if constexpr (is_sequence_v<D>) {
        const auto *array = json.template get_if<typename glz::generic::array_t>();
        if (array == nullptr) {
            return false;
        }
        for (std::size_t i = 0; i < array->size(); ++i) {
            if (locate_missing_required<typename D::value_type>((*array)[i], index_path(path, i), missing_path,
                                                                depth + 1)) {
                return true;
            }
        }
        return false;
    } else if constexpr (is_reflectable_struct_v<D>) {
        const auto *object = json.template get_if<typename glz::generic::object_t>();
        if (object == nullptr) {
            return false;
        }
        constexpr auto required_bits = glz::required_fields<D, simple_http::detail::StrictBodyJsonOpts{}>();
        bool found = false;
        [&]<std::size_t... I>(std::index_sequence<I...>) {
            (
                [&] {
                    if (found) {
                        return;
                    }
                    if constexpr (field_is_validated<D, I>()) {
                        constexpr std::string_view key = glz::reflect<D>::keys[I];
                        const auto entry = object->find(key);
                        if (entry == object->end()) {
                            if (required_bits[I]) {
                                missing_path = join_path(path, key);
                                found = true;
                            }
                            return;
                        }
                        using F = std::remove_cvref_t<glz::refl_t<D, I>>;
                        if constexpr (!is_glaze_field_wrapper_v<F>) {
                            if (locate_missing_required<F>(entry->second, join_path(path, key), missing_path,
                                                           depth + 1)) {
                                found = true;
                            }
                        }
                    }
                }(),
                ...);
        }(std::make_index_sequence<glz::reflect<D>::size>{});
        return found;
    } else {
        return false;
    }
}
#endif

} // namespace detail

// A body read can fail because it was malformed/truncated (400) or because the
// decoded representation exceeded the configured limit (413).
inline int body_error_status(const Error &ec) {
    return ec == std::errc::message_size ? status::payload_too_large : status::bad_request;
}

// A structural string usable as a non-type template parameter, so a header or
// cookie extractor can carry its name in the type:
//     extract<Header<int, "x-page">, Cookie<std::string, "sid">>(...)
//
// Class-type non-type template parameters need C++20; the coroutine tree's
// minimum standard is C++20, so this is always available.
template <std::size_t N> struct FixedString {
    std::array<char, N> value{};
    constexpr FixedString(const char (&s)[N]) {
        for (std::size_t i = 0; i < N; ++i) {
            value[i] = s[i];
        }
    }
    [[nodiscard]] constexpr std::string_view view() const { return {value.data(), N - 1}; }
};
template <std::size_t N> FixedString(const char (&)[N]) -> FixedString<N>;

// --- extractor declarations -------------------------------------------------

template <typename T> struct Path {
    using value_type = T;
};
template <typename T> struct Query {
    using value_type = T;
};
template <typename T> struct Json {
    using value_type = T;
};
template <typename T> struct Form {
    using value_type = T;
};
// Raw body extractors: Text reads the whole body and requires valid UTF-8;
// Bytes returns the raw bytes without UTF-8 validation.
struct Text {
    using value_type = std::string;
};
struct Bytes {
    using value_type = std::string;
};
template <typename T> struct State {
    using value_type = std::shared_ptr<T>;
};
template <typename T, FixedString Name> struct Header {
    using value_type = T;
    static constexpr std::string_view name = Name.view();
};
template <typename T, FixedString Name> struct Cookie {
    using value_type = T;
    static constexpr std::string_view name = Name.view();
};
// Runs declarative validation (glaze annotations + Rules<T>) after the inner
// extractor succeeds. Use it around the extractor that produced the value:
// Valid<Json<CreateUser>>.
template <typename E> struct Valid {
    using inner = E;
};

template <typename E> struct Extractor {
    static_assert(sizeof(E) == 0, "no extractor is defined for this type");
};

// The result of one extractor step. status == 0 means success.
template <typename T> struct ExtractionResult {
    ExtractError error;
    T value;

    [[nodiscard]] bool ok() const noexcept { return error.status == 0; }
};

// --- extractor implementations ----------------------------------------------
//
// Every extractor implements:
//     static capy::task<ExtractionResult<value_type>> run(Request &);

#if SIMPLE_HTTP_HAS_GLAZE
template <typename T> struct Extractor<Path<T>> {
    using value_type = T;

    static capy::task<ExtractionResult<T>> run(Request &req) {
        auto value = path_params<T>(req);
        if (!value) {
            co_return ExtractionResult<T>{
                ExtractError{status::bad_request, "invalid_path", "invalid or missing path parameters", {}}, T{}};
        }
        co_return ExtractionResult<T>{detail::extract_ok(), std::move(*value)};
    }
};

template <typename T> struct Extractor<Query<T>> {
    using value_type = T;

    static capy::task<ExtractionResult<T>> run(Request &req) {
        auto value = query_params<T>(req);
        if (!value) {
            co_return ExtractionResult<T>{
                ExtractError{status::bad_request, "invalid_query", "invalid or missing query parameters", {}}, T{}};
        }
        co_return ExtractionResult<T>{detail::extract_ok(), std::move(*value)};
    }
};

template <typename T> struct Extractor<Json<T>> {
    using value_type = T;

    static capy::task<ExtractionResult<T>> run(Request &req) {
        static_assert(!detail::has_non_owning_view_fields<T>(),
                      "Json<T>: non-owning view fields (string_view/span) would dangle; use std::string");
        auto [ec, raw] = co_await req.body().read_all();
        if (ec) {
            co_return ExtractionResult<T>{
                ExtractError{body_error_status(ec), "invalid_json", "malformed JSON request body", ec.message()}, T{}};
        }
        constexpr simple_http::detail::StrictBodyJsonOpts strict_json{};
        T value{};
        glz::context context{};
        const auto parsed = glz::read<strict_json>(value, raw, context);
        if (parsed) {
            if (parsed.ec == glz::error_code::missing_key) {
                glz::generic document{};
                constexpr simple_http::detail::StrictJsonOpts lenient_json{};
                std::string missing_path;
                if (!glz::read<lenient_json>(document, raw) &&
                    detail::locate_missing_required<T>(document, {}, missing_path, 0)) {
                    ValidationResult result;
                    result.add(std::move(missing_path), "required", "missing required field");
                    co_return ExtractionResult<T>{ExtractError{status::unprocessable_content, "validation_failed",
                                                               "request validation failed", field_errors_json(result),
                                                               true},
                                                  T{}};
                }
            }
            const Error parse_error = make_error_code(std::errc::invalid_argument);
            co_return ExtractionResult<T>{
                ExtractError{status::bad_request, "invalid_json", "malformed JSON request body", parse_error.message()},
                T{}};
        }
        co_return ExtractionResult<T>{detail::extract_ok(), std::move(value)};
    }
};

template <typename T> struct Extractor<Form<T>> {
    using value_type = T;

    static capy::task<ExtractionResult<T>> run(Request &req) {
        auto [ec, raw] = co_await req.body().read_all();
        if (ec) {
            co_return ExtractionResult<T>{
                ExtractError{body_error_status(ec), "invalid_form", "malformed URL-encoded request body", ec.message()},
                T{}};
        }
        auto value = form_params<T>(raw);
        if (!value) {
            co_return ExtractionResult<T>{
                ExtractError{status::bad_request, "invalid_form", "invalid form field types", {}}, T{}};
        }
        co_return ExtractionResult<T>{detail::extract_ok(), std::move(*value)};
    }
};
#endif // SIMPLE_HTTP_HAS_GLAZE

template <> struct Extractor<Text> {
    using value_type = std::string;

    static capy::task<ExtractionResult<std::string>> run(Request &req) {
        auto [ec, raw] = co_await req.body().read_all();
        if (ec) {
            co_return ExtractionResult<std::string>{
                ExtractError{body_error_status(ec), "invalid_body", "request body read failed", ec.message()},
                std::string{}};
        }
        if (!detail::utf8_valid(raw)) {
            co_return ExtractionResult<std::string>{
                ExtractError{status::bad_request, "invalid_utf8", "request body is not valid UTF-8", {}},
                std::string{}};
        }
        co_return ExtractionResult<std::string>{detail::extract_ok(), std::move(raw)};
    }
};

template <> struct Extractor<Bytes> {
    using value_type = std::string;

    static capy::task<ExtractionResult<std::string>> run(Request &req) {
        auto [ec, raw] = co_await req.body().read_all();
        if (ec) {
            co_return ExtractionResult<std::string>{
                ExtractError{body_error_status(ec), "invalid_body", "request body read failed", ec.message()},
                std::string{}};
        }
        co_return ExtractionResult<std::string>{detail::extract_ok(), std::move(raw)};
    }
};

template <typename T> struct Extractor<State<T>> {
    using value_type = std::shared_ptr<T>;

    static capy::task<ExtractionResult<value_type>> run(Request &req) {
        auto state = req.get_request_state<T>();
        if (!state) {
            co_return ExtractionResult<value_type>{ExtractError{status::internal_server_error,
                                                                "state_missing",
                                                                "application state is not configured for this route",
                                                                {}},
                                                   nullptr};
        }
        co_return ExtractionResult<value_type>{detail::extract_ok(), std::move(state)};
    }
};

namespace detail {

// A header/cookie value is a plain string; numeric and boolean types are parsed
// as their JSON scalar spelling. Strings are taken verbatim (they are not
// JSON-quoted on the wire).
template <typename T> std::optional<T> parse_scalar(std::string_view value) {
    if constexpr (std::is_same_v<T, std::string>) {
        return std::string{value};
    } else {
#if SIMPLE_HTTP_HAS_GLAZE
        constexpr simple_http::detail::StrictJsonOpts strict_json{};
        T out{};
        if (glz::read<strict_json>(out, value)) {
            return std::nullopt;
        }
        return out;
#else
        static_assert(std::is_same_v<T, std::string>, "non-string Header/Cookie extractors require the glaze feature");
        return std::nullopt;
#endif
    }
}

} // namespace detail

template <typename T, FixedString Name> struct Extractor<Header<T, Name>> {
    using value_type = T;

    static capy::task<ExtractionResult<T>> run(Request &req) {
        const auto value = req.header(Name.view());
        if (!value) {
            co_return ExtractionResult<T>{ExtractError{status::bad_request, "missing_header", "missing required header",
                                                       std::string{Name.view()}},
                                          T{}};
        }
        auto parsed = detail::parse_scalar<T>(*value);
        if (!parsed) {
            co_return ExtractionResult<T>{
                ExtractError{status::bad_request, "invalid_header", "invalid header value", std::string{Name.view()}},
                T{}};
        }
        co_return ExtractionResult<T>{detail::extract_ok(), std::move(*parsed)};
    }
};

template <typename T, FixedString Name> struct Extractor<Cookie<T, Name>> {
    using value_type = T;

    static capy::task<ExtractionResult<T>> run(Request &req) {
        const auto value = req.cookie(Name.view());
        if (!value) {
            co_return ExtractionResult<T>{ExtractError{status::bad_request, "missing_cookie", "missing required cookie",
                                                       std::string{Name.view()}},
                                          T{}};
        }
        auto parsed = detail::parse_scalar<T>(*value);
        if (!parsed) {
            co_return ExtractionResult<T>{
                ExtractError{status::bad_request, "invalid_cookie", "invalid cookie value", std::string{Name.view()}},
                T{}};
        }
        co_return ExtractionResult<T>{detail::extract_ok(), std::move(*parsed)};
    }
};

template <typename E> struct Extractor<Valid<E>> {
    using value_type = typename Extractor<E>::value_type;

    static capy::task<ExtractionResult<value_type>> run(Request &req) {
        auto result = co_await Extractor<E>::run(req);
        if (!result.ok()) {
            co_return ExtractionResult<value_type>{std::move(result.error), value_type{}};
        }
        const ValidationContext validation_context{.request = &req};
#if SIMPLE_HTTP_HAS_GLAZE
        auto valid = validate<value_type>(result.value, validation_context);
#else
        auto valid = validate_rules<value_type>(result.value, validation_context);
#endif
        if (!valid) {
            co_return ExtractionResult<value_type>{ExtractError{status::unprocessable_content, "validation_failed",
                                                                "request validation failed", field_errors_json(valid),
                                                                true},
                                                   value_type{}};
        }
        co_return ExtractionResult<value_type>{detail::extract_ok(), std::move(result.value)};
    }
};

// --- extraction driver ------------------------------------------------------

namespace detail {

template <typename E> struct is_body_extractor : std::false_type {};
template <typename T> struct is_body_extractor<Json<T>> : std::true_type {};
template <typename T> struct is_body_extractor<Form<T>> : std::true_type {};
template <> struct is_body_extractor<Text> : std::true_type {};
template <> struct is_body_extractor<Bytes> : std::true_type {};
template <typename E> struct is_body_extractor<Valid<E>> : is_body_extractor<E> {};

template <std::size_t I, typename... Es> struct type_at;
template <typename E, typename... Rest> struct type_at<0, E, Rest...> {
    using type = E;
};
template <std::size_t I, typename E, typename... Rest> struct type_at<I, E, Rest...> : type_at<I - 1, Rest...> {};

template <typename... Es> using extracted_values = std::tuple<typename Extractor<Es>::value_type...>;

// Supported extract handler return shapes: coroutine tasks returning void,
// HttpError, or JsonResult<T>. Synchronous callables are rejected.
template <class R> struct extract_result_supported {
    using inner = typename handler_return_traits<R>::inner;
    static constexpr bool value =
        handler_return_traits<R>::is_task &&
        (std::is_void_v<inner> || std::is_same_v<inner, HttpError> || is_json_result_type<inner>::value);
};

// Arity of an extract handler: 2 = (values..., Request&, Response&),
// 1 = (values..., Request&), 0 = (values...). Request/Response are optional
// trailing parameters so handlers that do not touch them can omit them.
template <typename Fn, typename... Vs> constexpr int extract_call_arity() noexcept {
    if constexpr (std::is_invocable_v<Fn &, Vs &&..., Request &, Response &>) {
        if constexpr (extract_result_supported<std::invoke_result_t<Fn &, Vs &&..., Request &, Response &>>::value) {
            return 2;
        }
    }
    if constexpr (std::is_invocable_v<Fn &, Vs &&..., Request &>) {
        if constexpr (extract_result_supported<std::invoke_result_t<Fn &, Vs &&..., Request &>>::value) {
            return 1;
        }
    }
    if constexpr (std::is_invocable_v<Fn &, Vs &&...>) {
        if constexpr (extract_result_supported<std::invoke_result_t<Fn &, Vs &&...>>::value) {
            return 0;
        }
    }
    return -1;
}

template <typename F, typename Tuple> struct extract_handler_arity;
template <typename F, typename... Vs>
struct extract_handler_arity<F, std::tuple<Vs...>> : std::integral_constant<int, extract_call_arity<F, Vs...>()> {};

template <typename F, typename Tuple>
struct is_extract_handler : std::bool_constant<(extract_handler_arity<F, Tuple>::value >= 0)> {};

// Runs the extractors in order, stopping at the first failure.
template <std::size_t I, typename Tuple, typename... Es>
capy::task<std::optional<ExtractError>> run_extractors(Tuple &values, Request &req) {
    if constexpr (I == sizeof...(Es)) {
        co_return std::nullopt;
    } else {
        using E = typename type_at<I, Es...>::type;
        auto result = co_await Extractor<E>::run(req);
        if (!result.ok()) {
            co_return std::move(result.error);
        }
        std::get<I>(values) = std::move(result.value);
        co_return co_await run_extractors<I + 1, Tuple, Es...>(values, req);
    }
}

template <typename Fn, typename Tuple, std::size_t... Is>
capy::task<void> invoke_extracted(Fn &fn, Tuple values, Request &req, Response &res, std::index_sequence<Is...>) {
    constexpr int arity = extract_call_arity<Fn, std::tuple_element_t<Is, Tuple>...>();
    if constexpr (arity == 2) {
        co_await invoke_adapted_callable(fn, res, std::move(std::get<Is>(values))..., req, res);
    } else if constexpr (arity == 1) {
        co_await invoke_adapted_callable(fn, res, std::move(std::get<Is>(values))..., req);
    } else {
        static_assert(arity == 0,
                      "extract handler must be callable as (extracted..., [Request&, Response&]) with a supported "
                      "return type");
        co_await invoke_adapted_callable(fn, res, std::move(std::get<Is>(values))...);
    }
}

} // namespace detail

// Wraps a coroutine handler with extractors. The handler receives the
// extracted values first; Request& and Response& are optional trailing
// parameters. It must return capy::task<void>, capy::task<HttpError>, or
// capy::task<JsonResult<T>>; synchronous callables are rejected.
//
// Extracted values are forwarded as rvalues: take read-only values as
// `const T&` (zero copy/move) and values you mutate or consume as `T` by
// value (moved). Non-const `T&` is intentionally not supported; Request and
// Response are always mutable references. Both `const T&` and by-value forms
// are accepted.
template <typename... Es, typename F> Handler extract(F &&fn) {
    static_assert((std::size_t{0} + ... + (detail::is_body_extractor<Es>::value ? std::size_t{1} : std::size_t{0})) <=
                      std::size_t{1},
                  "at most one body extractor (Json/Form/Text/Bytes) may be used in one extract<...>");

    using Fn = std::decay_t<F>;
    using Values = detail::extracted_values<Es...>;
    static_assert(detail::is_extract_handler<Fn, Values>::value,
                  "extract handler must be callable as (extracted..., [Request&, Response&]) and return "
                  "capy::task<void | HttpError | JsonResult<T>>");

    auto function = std::make_shared<Fn>(std::forward<F>(fn));
    return [function](Request &req, Response &res) -> capy::task<void> {
        Values values{};
        if (auto error = co_await detail::run_extractors<0, Values, Es...>(values, req)) {
            co_await render_http_error(res, *error);
            co_return;
        }
        co_await detail::invoke_extracted(*function, std::move(values), req, res, std::index_sequence_for<Es...>{});
    };
}

} // namespace simple_http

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
// body extractor (Json/Form) may appear: the body stream can be consumed only
// once. Use Valid<E> around an extractor to run Validator<T> (validation.h).
//
// Path/Query/Json/Form use glaze reflection and are gated on
// SIMPLE_HTTP_HAS_GLAZE (core/glaze_support.h); State, Header, Cookie and
// Valid<...> work in a plain build.

#include <array>
#include <cstddef>
#include <functional>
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
#include "simple_http/core/types.h"
#include "simple_http/error_body.h"
#include "simple_http/json.h"
#include "simple_http/params.h"
#include "simple_http/request.h"
#include "simple_http/response.h"
#include "simple_http/router.h" // Handler
#include "simple_http/validation.h"

namespace simple_http {

// A failure an extractor decides on, rendered by render_http_error() unless the
// caller installs its own wrapper. `status` is the HTTP status, `code`/`message`
// populate the JsonError body, and `details` is an optional JSON fragment (the
// validation extractor puts the field-error array there). status == 0 is the
// internal "success" marker used between extraction steps.
struct ExtractError {
    int status{status::bad_request};
    std::string code;
    std::string message;
    std::string details;
    // True when `details` is an already-serialized JSON value (the validation
    // extractor's field-error array); false when it is a plain string.
    bool details_is_json{false};
};

namespace detail {
inline ExtractError extract_ok() {
    return ExtractError{0, {}, {}, {}};
}
} // namespace detail

// A body read can fail because it was malformed/truncated (400) or because the
// decoded representation exceeded the configured limit (413).
inline int body_error_status(const Error &ec) {
    return ec == std::errc::message_size ? status::payload_too_large : status::bad_request;
}

// Renders an ExtractError as the standard JSON error body.
inline capy::task<Error> render_http_error(Response &res, const ExtractError &error) {
    JsonError body{
        .code = error.code.empty() ? std::string{"error"} : error.code,
        .message = error.message.empty() ? std::string{"request failed"} : error.message,
        .details = std::nullopt,
        .details_json = std::nullopt,
    };
    if (!error.details.empty()) {
        if (error.details_is_json) {
            body.details_json = error.details;
        } else {
            body.details = error.details;
        }
    }
    co_return co_await async_write_error(res, error.status, std::move(body));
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
// Runs Validator<T> after the inner extractor succeeds. Use it around the
// extractor that produced the value: Valid<Json<CreateUser>>.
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
        auto [ec, raw] = co_await req.body().read_all();
        if (ec) {
            co_return ExtractionResult<T>{
                ExtractError{body_error_status(ec), "invalid_json", "malformed JSON request body", ec.message()}, T{}};
        }
        auto value = glz::read_json<T>(raw);
        if (!value) {
            const Error parse_error = make_error_code(std::errc::invalid_argument);
            co_return ExtractionResult<T>{
                ExtractError{status::bad_request, "invalid_json", "malformed JSON request body", parse_error.message()},
                T{}};
        }
        co_return ExtractionResult<T>{detail::extract_ok(), std::move(*value)};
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
        T out{};
        if (glz::read_json(out, value)) {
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
        auto valid = Validator<value_type>::validate(result.value);
        if (!valid) {
            co_return ExtractionResult<value_type>{ExtractError{status::unprocessable_content, "validation_failed",
                                                                "request validation failed",
                                                                field_errors_json(valid.error()), true},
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
template <typename E> struct is_body_extractor<Valid<E>> : is_body_extractor<E> {};

template <std::size_t I, typename... Es> struct type_at;
template <typename E, typename... Rest> struct type_at<0, E, Rest...> {
    using type = E;
};
template <std::size_t I, typename E, typename... Rest> struct type_at<I, E, Rest...> : type_at<I - 1, Rest...> {};

template <typename... Es> using extracted_values = std::tuple<typename Extractor<Es>::value_type...>;

// Whether F is callable as (extracted..., Request&, Response&) and returns
// either nothing or a coroutine task.
template <typename F, typename Tuple, typename = void> struct is_extract_handler : std::false_type {};
template <typename F, typename... Vs>
struct is_extract_handler<
    F, std::tuple<Vs...>,
    std::enable_if_t<std::is_void_v<std::invoke_result_t<F &, Vs &&..., Request &, Response &>> ||
                     std::is_same_v<std::invoke_result_t<F &, Vs &&..., Request &, Response &>, capy::task<void>>>>
    : std::true_type {};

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
    using Result = std::invoke_result_t<Fn &, decltype(std::move(std::get<Is>(values)))..., Request &, Response &>;
    if constexpr (std::is_same_v<Result, capy::task<void>>) {
        co_await fn(std::move(std::get<Is>(values))..., req, res);
    } else {
        static_assert(std::is_void_v<Result>, "extract handler must return void or capy::task<void>");
        fn(std::move(std::get<Is>(values))..., req, res);
        co_return;
    }
}

} // namespace detail

// Wraps a handler with extractors. The handler receives the extracted values
// first, then Request& and Response&.
template <typename... Es, typename F> Handler extract(F &&fn) {
    static_assert((std::size_t{0} + ... + (detail::is_body_extractor<Es>::value ? std::size_t{1} : std::size_t{0})) <=
                      std::size_t{1},
                  "at most one body extractor (Json/Form) may be used in one extract<...>");

    using Fn = std::decay_t<F>;
    using Values = detail::extracted_values<Es...>;
    static_assert(detail::is_extract_handler<Fn, Values>::value,
                  "extract handler must be callable as (extracted..., Request&, Response&)");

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

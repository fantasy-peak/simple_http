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
// body extractor (Json/Form/Text/Bytes/Multipart/UploadFile/StreamingMultipart/
// UploadFileTo/TypedMultipart) may appear: the body stream can be consumed only
// once. Use Valid<E> around an
// extractor to run validate<T>() (validation.h / validation_rules.h).
//
// Path/Query/Json/Form/TypedMultipart use glaze reflection and are gated on
// SIMPLE_HTTP_HAS_GLAZE (core/glaze_support.h); Text, Bytes, Multipart,
// UploadFile, StreamingMultipart, UploadFileTo, State, Header, Cookie and
// Valid<...> work in a plain build.

#include <array>
#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#include "simple_http/core/async_types.h"
#include "simple_http/core/glaze_support.h"
#include "simple_http/core/http_field.h"
#include "simple_http/core/http_status.h"
#include "simple_http/core/types.h"
#include "simple_http/http/error_body.h"
#include "simple_http/http/handler.h" // Handler
#include "simple_http/http/json.h"
#include "simple_http/http/multipart.h"
#include "simple_http/http/multipart_stream.h"
#include "simple_http/http/params.h"
#include "simple_http/http/request.h"
#include "simple_http/http/response.h"
#include "simple_http/http/temp_file.h"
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
// Typed multipart/form-data binding: maps text parts (including repeated keys,
// nested structs and maps) onto T via glaze reflection, and file parts onto
// UploadedFile / std::optional<UploadedFile> / sequence<UploadedFile> fields.
// Buffered in memory; use UploadFileTo/StreamingMultipart for large files.
template <typename T> struct TypedMultipart {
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
// Parses a multipart/form-data body into all parts (fields and files). The
// body is buffered in memory and bounded by parse_multipart's limits (16 MiB
// per part, 100 parts) plus the protocol/route body limits; use
// StreamingMultipart (or MultipartStreamParser) for large uploads.
struct Multipart {
    using value_type = MultipartData;
};
// Pull-style multipart extractor: validates Content-Type/boundary, then yields
// a MultipartStream the handler consumes by value with co_await
// stream.next_field() and co_await field->chunk()/bytes()/text() without
// buffering the whole body. 0 disables the per-part / part-count cap (the
// protocol max_body_bytes and body_limit middleware still bound the body).
template <std::size_t MaxPartBytes = 0, std::size_t MaxParts = 0> struct StreamingMultipartLimits {
    using value_type = MultipartStream;
};
using StreamingMultipart = StreamingMultipartLimits<0, 0>;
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
// Extracts the first file part named Name from a multipart/form-data body.
// Yields UploadedFile (an alias of MultipartPart); a plain field with the
// same name is not a file and is rejected as missing_file.
template <FixedString Name> struct UploadFile {
    using value_type = UploadedFile;
    static constexpr std::string_view field_name = Name.view();
};
// Streams the first file part named Name straight to a TempFile (Rocket
// TempFile style, no whole-body buffering). The temp file is removed on
// destruction unless commit() renamed it away. The rest of the multipart body
// is still drained and validated so malformed trailing parts fail extraction.
template <FixedString Name> struct UploadFileTo {
    using value_type = TempFile;
    static constexpr std::string_view field_name = Name.view();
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

namespace detail {

// Validates Content-Type/boundary for multipart extractors without reading the
// body. Shared by the buffered and streaming paths.
inline ExtractionResult<std::string> multipart_request_boundary(const Request &req) {
    const auto content_type = req.header(field::content_type);
    if (!content_type) {
        return ExtractionResult<std::string>{
            ExtractError{status::unsupported_media_type, "invalid_multipart", "request is not multipart/form-data", {}},
            {}};
    }
    std::string_view media = *content_type;
    const std::size_t semi = media.find(';');
    if (semi != std::string_view::npos) {
        media = media.substr(0, semi);
    }
    media = trim_ows(media);
    if (!iequals_ci(media, "multipart/form-data")) {
        return ExtractionResult<std::string>{
            ExtractError{status::unsupported_media_type, "invalid_multipart", "request is not multipart/form-data", {}},
            {}};
    }
    const auto boundary = multipart_boundary(*content_type);
    if (!boundary) {
        return ExtractionResult<std::string>{
            ExtractError{status::bad_request, "invalid_multipart", "invalid multipart boundary", {}}, {}};
    }
    return ExtractionResult<std::string>{detail::extract_ok(), std::move(*boundary)};
}

// Shared multipart read/parse for Multipart and UploadFile. Content-Type and
// boundary are validated before the body is consumed.
inline capy::task<ExtractionResult<std::vector<MultipartPart>>> read_multipart_parts(Request &req) {
    auto boundary = multipart_request_boundary(req);
    if (!boundary.ok()) {
        co_return ExtractionResult<std::vector<MultipartPart>>{std::move(boundary.error), {}};
    }
    auto [ec, raw] = co_await req.body().read_all();
    if (ec) {
        co_return ExtractionResult<std::vector<MultipartPart>>{ExtractError{body_error_status(ec), "invalid_multipart",
                                                                            "multipart request body read failed",
                                                                            ec.message()},
                                                               {}};
    }
    Error parse_ec;
    auto parts =
        parse_multipart(raw, boundary.value, kDefaultMultipartMaxPartBytes, kDefaultMultipartMaxParts, &parse_ec);
    if (!parts) {
        const bool too_large = parse_ec == std::errc::message_size;
        co_return ExtractionResult<std::vector<MultipartPart>>{
            ExtractError{body_error_status(parse_ec),
                         "invalid_multipart",
                         too_large ? "multipart body exceeds size or part count limit"
                                   : "malformed multipart/form-data body",
                         {}},
            {}};
    }
    co_return ExtractionResult<std::vector<MultipartPart>>{detail::extract_ok(), std::move(*parts)};
}

} // namespace detail

template <> struct Extractor<Multipart> {
    using value_type = MultipartData;

    static capy::task<ExtractionResult<MultipartData>> run(Request &req) {
        auto parsed = co_await detail::read_multipart_parts(req);
        if (!parsed.ok()) {
            co_return ExtractionResult<MultipartData>{std::move(parsed.error), MultipartData{}};
        }
        co_return ExtractionResult<MultipartData>{detail::extract_ok(), MultipartData{std::move(parsed.value)}};
    }
};

template <std::size_t MaxPartBytes, std::size_t MaxParts>
struct Extractor<StreamingMultipartLimits<MaxPartBytes, MaxParts>> {
    using value_type = MultipartStream;

    static capy::task<ExtractionResult<MultipartStream>> run(Request &req) {
        auto boundary = detail::multipart_request_boundary(req);
        if (!boundary.ok()) {
            co_return ExtractionResult<MultipartStream>{std::move(boundary.error), MultipartStream{}};
        }
        co_return ExtractionResult<MultipartStream>{
            detail::extract_ok(), MultipartStream{req.body(), std::move(boundary.value), MaxPartBytes, MaxParts}};
    }
};

template <FixedString Name> struct Extractor<UploadFile<Name>> {
    using value_type = UploadedFile;

    static capy::task<ExtractionResult<UploadedFile>> run(Request &req) {
        auto parsed = co_await detail::read_multipart_parts(req);
        if (!parsed.ok()) {
            co_return ExtractionResult<UploadedFile>{std::move(parsed.error), UploadedFile{}};
        }
        for (auto &part : parsed.value) {
            if (part.is_file && part.name == Name.view()) {
                co_return ExtractionResult<UploadedFile>{detail::extract_ok(), std::move(part)};
            }
        }
        co_return ExtractionResult<UploadedFile>{
            ExtractError{status::bad_request, "missing_file", "missing multipart file field", std::string{Name.view()}},
            UploadedFile{}};
    }
};

template <FixedString Name> struct Extractor<UploadFileTo<Name>> {
    using value_type = TempFile;

    static capy::task<ExtractionResult<TempFile>> run(Request &req) {
        auto boundary = detail::multipart_request_boundary(req);
        if (!boundary.ok()) {
            co_return ExtractionResult<TempFile>{std::move(boundary.error), TempFile{}};
        }
        MultipartStream stream{req.body(), std::move(boundary.value)};
        for (;;) {
            auto [fec, field] = co_await stream.next_field();
            if (fec) {
                co_return ExtractionResult<TempFile>{ExtractError{body_error_status(fec), "invalid_multipart",
                                                                  "malformed multipart/form-data body", fec.message()},
                                                     TempFile{}};
            }
            if (!field) {
                break;
            }
            if (!field->is_file() || field->name() != Name.view()) {
                continue;
            }
            auto [create_ec, temp] = co_await TempFile::create(std::string{Name.view()}, std::string{field->filename()},
                                                               std::string{field->content_type()});
            if (create_ec) {
                co_return ExtractionResult<TempFile>{ExtractError{status::internal_server_error, "temp_file_error",
                                                                  "could not create temporary upload file",
                                                                  create_ec.message()},
                                                     TempFile{}};
            }
            for (;;) {
                auto [cec, chunk] = co_await field->chunk();
                if (cec) {
                    co_return ExtractionResult<TempFile>{ExtractError{body_error_status(cec), "invalid_multipart",
                                                                      "multipart request body read failed",
                                                                      cec.message()},
                                                         TempFile{}};
                }
                if (!chunk) {
                    break;
                }
                if (const auto wec = co_await temp.write(*chunk)) {
                    co_return ExtractionResult<TempFile>{ExtractError{status::internal_server_error, "temp_file_error",
                                                                      "could not write temporary upload file",
                                                                      wec.message()},
                                                         TempFile{}};
                }
            }
            if (const auto close_ec = temp.close()) {
                co_return ExtractionResult<TempFile>{ExtractError{status::internal_server_error, "temp_file_error",
                                                                  "could not close temporary upload file",
                                                                  close_ec.message()},
                                                     TempFile{}};
            }
            // The handler receives only the file, not the stream, so drain the
            // rest of the multipart body here: a malformed trailing part or a
            // missing closing boundary must fail extraction instead of
            // succeeding with a truncated request.
            for (;;) {
                auto [rest_ec, ignored] = co_await stream.next_field();
                if (rest_ec) {
                    co_return ExtractionResult<TempFile>{ExtractError{body_error_status(rest_ec), "invalid_multipart",
                                                                      "malformed multipart/form-data body",
                                                                      rest_ec.message()},
                                                         TempFile{}};
                }
                if (!ignored) {
                    break;
                }
            }
            co_return ExtractionResult<TempFile>{detail::extract_ok(), std::move(temp)};
        }
        co_return ExtractionResult<TempFile>{
            ExtractError{status::bad_request, "missing_file", "missing multipart file field", std::string{Name.view()}},
            TempFile{}};
    }
};

#if SIMPLE_HTTP_HAS_GLAZE

namespace detail {

template <typename T, typename = void> struct is_upload_file_sequence : std::false_type {};
template <typename T>
struct is_upload_file_sequence<T, std::void_t<typename T::value_type>>
    : std::bool_constant<params_detail::is_sequence<T>::value && std::is_same_v<typename T::value_type, UploadedFile>> {
};

template <typename T> struct is_optional_file_sequence : std::false_type {};
template <typename T> struct is_optional_file_sequence<std::optional<T>> : is_upload_file_sequence<T> {};

template <typename T>
inline constexpr bool is_file_field_v =
    std::is_same_v<T, UploadedFile> || std::is_same_v<T, std::optional<UploadedFile>> ||
    is_upload_file_sequence<T>::value || is_optional_file_sequence<T>::value;

template <typename Field> bool bind_file_field(Field &out, std::vector<MultipartPart> &files, std::string_view name) {
    using D = std::remove_cvref_t<Field>;
    if constexpr (std::is_same_v<D, UploadedFile>) {
        for (auto &file : files) {
            if (file.name == name) {
                out = std::move(file);
                return true;
            }
        }
        return false;
    } else if constexpr (std::is_same_v<D, std::optional<UploadedFile>>) {
        for (auto &file : files) {
            if (file.name == name) {
                out.emplace(std::move(file));
                return true;
            }
        }
        out.reset();
        return true;
    } else if constexpr (is_optional_file_sequence<D>::value) {
        using Seq = typename D::value_type;
        Seq seq{};
        bool any = false;
        for (auto &file : files) {
            if (file.name == name) {
                any = true;
                params_detail::append_element(seq, std::move(file));
            }
        }
        if (any) {
            out.emplace(std::move(seq));
        } else {
            out.reset();
        }
        return true;
    } else {
        for (auto &file : files) {
            if (file.name == name) {
                params_detail::append_element(out, std::move(file));
            }
        }
        return true;
    }
}

template <typename T> bool bind_typed_multipart(T &out, std::vector<MultipartPart> &parts) {
    params_detail::ParamItems text_items;
    std::vector<MultipartPart> files;
    for (auto &part : parts) {
        if (part.is_file) {
            files.push_back(std::move(part));
        } else {
            text_items.emplace_back(std::move(part.name), std::move(part.data));
        }
    }
    bool complete = true;
    std::size_t i = 0;
    glz::for_each_field(out, [&](auto &field) {
        using Field = std::remove_cvref_t<decltype(field)>;
        const std::string_view name = glz::reflect<T>::keys[i++];
        if constexpr (is_file_field_v<Field>) {
            if (!bind_file_field(field, files, name)) {
                complete = false;
            }
        } else {
            if (!params_detail::bind_field(field, text_items, std::string{name})) {
                complete = false;
            }
        }
    });
    return complete;
}

} // namespace detail

template <typename T> struct Extractor<TypedMultipart<T>> {
    using value_type = T;

    static capy::task<ExtractionResult<T>> run(Request &req) {
        static_assert(!simple_http::detail::has_non_owning_view_fields<T>(),
                      "TypedMultipart<T>: non-owning view fields (string_view/span) would dangle; use std::string");
        auto parsed = co_await detail::read_multipart_parts(req);
        if (!parsed.ok()) {
            co_return ExtractionResult<T>{std::move(parsed.error), T{}};
        }
        T out{};
        if (!detail::bind_typed_multipart(out, parsed.value)) {
            co_return ExtractionResult<T>{
                ExtractError{status::bad_request, "invalid_multipart", "invalid or missing multipart fields", {}}, T{}};
        }
        co_return ExtractionResult<T>{detail::extract_ok(), std::move(out)};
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
        static_assert(!simple_http::detail::has_non_owning_view_fields<T>(),
                      "Header/Cookie<T>: non-owning view fields (string_view/span) would dangle; use std::string");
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
template <typename T> struct is_body_extractor<TypedMultipart<T>> : std::true_type {};
template <> struct is_body_extractor<Text> : std::true_type {};
template <> struct is_body_extractor<Bytes> : std::true_type {};
template <> struct is_body_extractor<Multipart> : std::true_type {};
template <std::size_t MaxPartBytes, std::size_t MaxParts>
struct is_body_extractor<StreamingMultipartLimits<MaxPartBytes, MaxParts>> : std::true_type {};
template <FixedString Name> struct is_body_extractor<UploadFile<Name>> : std::true_type {};
template <FixedString Name> struct is_body_extractor<UploadFileTo<Name>> : std::true_type {};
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
                  "at most one body extractor (Json/Form/TypedMultipart/Text/Bytes/Multipart/UploadFile/"
                  "StreamingMultipart/UploadFileTo) may be used in one extract<...>");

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

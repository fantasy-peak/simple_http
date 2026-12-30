#pragma once

// Shared pieces for the authentication middleware (basic_auth, key_auth,
// jwt). Kept narrow: credential lookup syntax, urlencoded form buffering,
// uniform JSON rejection and the shared auth error category.

#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "simple_http/core/async_types.h"
#include "simple_http/core/base64.h" // not used directly but keeps standalone include set explicit
#include "simple_http/core/http_field.h"
#include "simple_http/core/http_status.h"
#include "simple_http/core/json_escape.h"
#include "simple_http/core/types.h"
#include "simple_http/http/body.h"
#include "simple_http/http/handler_types.h"
#include "simple_http/http/request.h"
#include "simple_http/http/response.h"

namespace simple_http {

// Failures shared by the authentication middleware. Callers with a
// middleware-specific error (JWT) still see their own codes from that layer;
// the HTTP-facing contract is 401/403 plus WWW-Authenticate.
enum class AuthErrc : int {
    missing_credentials = 1,
    malformed_credentials,
    invalid_credentials,
    key_unavailable,
};

namespace detail {

class AuthErrorCategory final : public std::error_category {
  public:
    [[nodiscard]] const char *name() const noexcept override { return "simple_http.auth"; }

    [[nodiscard]] std::string message(int condition) const override {
        switch (static_cast<AuthErrc>(condition)) {
        case AuthErrc::missing_credentials:
            return "missing credentials";
        case AuthErrc::malformed_credentials:
            return "malformed credentials";
        case AuthErrc::invalid_credentials:
            return "invalid credentials";
        case AuthErrc::key_unavailable:
            return "verification key unavailable";
        }
        return "unknown auth error";
    }
};

} // namespace detail

inline const std::error_category &auth_category() noexcept {
    static const detail::AuthErrorCategory category;
    return category;
}

inline std::error_code make_error_code(AuthErrc err) noexcept { return {static_cast<int>(err), auth_category()}; }

namespace detail {

// Go Echo's Skipper / Fiber's Next: a per-request predicate that bypasses the
// middleware entirely.
using SkipPredicate = std::function<bool(const Request &)>;

// Custom error response hook used by key_auth/jwt/basic_auth. Receives the
// underlying error code; returns true when the hook wrote a response (the
// chain stops), false to let the middleware produce its default rejection.
using AuthErrorHandler = std::function<capy::task<bool>(Request &, Response &, const Error &)>;

enum class AuthSource { Header, Query, Cookie, Form };

// A credential lookup in Echo's `<source>:<name>[:<prefix>]` form. `prefix`
// is only meaningful for Header (e.g. "Bearer ").
struct AuthLookup {
    AuthSource source{AuthSource::Header};
    std::string name;
    std::string prefix;
};

inline std::string_view auth_source_name(AuthSource source) noexcept {
    switch (source) {
    case AuthSource::Header:
        return "header";
    case AuthSource::Query:
        return "query";
    case AuthSource::Cookie:
        return field::cookie;
    case AuthSource::Form:
        return "form";
    }
    return "header";
}

// Parses a comma-separated lookup spec:
//   header:<name>[:<prefix>] | query:<name> | cookie:<name> | form:<name>
// Throws std::invalid_argument at middleware construction on malformed input.
inline std::vector<AuthLookup> parse_auth_lookups(std::string_view spec) {
    std::vector<AuthLookup> out;
    if (spec.empty()) {
        return out;
    }
    std::size_t pos = 0;
    for (;;) {
        const std::size_t comma = spec.find(',', pos);
        const std::string_view item =
            spec.substr(pos, comma == std::string_view::npos ? std::string_view::npos : comma - pos);
        if (item.empty()) {
            throw std::invalid_argument("empty credential lookup entry");
        }
        const std::size_t first = item.find(':');
        if (first == std::string_view::npos) {
            throw std::invalid_argument("credential lookup must be <source>:<name>");
        }
        const std::string_view source_text = item.substr(0, first);
        AuthLookup lookup;
        if (iequals_ci(source_text, "header")) {
            lookup.source = AuthSource::Header;
        } else if (iequals_ci(source_text, "query")) {
            lookup.source = AuthSource::Query;
        } else if (iequals_ci(source_text, field::cookie)) {
            lookup.source = AuthSource::Cookie;
        } else if (iequals_ci(source_text, "form")) {
            lookup.source = AuthSource::Form;
        } else {
            throw std::invalid_argument("unsupported credential lookup source");
        }
        const std::string_view rest = item.substr(first + 1);
        if (lookup.source == AuthSource::Header) {
            const std::size_t second = rest.find(':');
            lookup.name = std::string{second == std::string_view::npos ? rest : rest.substr(0, second)};
            if (second != std::string_view::npos) {
                // Keep the prefix verbatim: trailing spaces are part of
                // "Bearer " and must not be trimmed.
                lookup.prefix = std::string{rest.substr(second + 1)};
            }
        } else {
            lookup.name = std::string{rest};
        }
        if (lookup.name.empty()) {
            throw std::invalid_argument("credential lookup name must not be empty");
        }
        out.push_back(std::move(lookup));
        if (comma == std::string_view::npos) {
            break;
        }
        pos = comma + 1;
    }
    return out;
}

// Quotes a value for an auth-parameter (realm, charset, ...): backslashes and
// double quotes are escaped; control bytes cannot appear in a token/param.
inline std::string quote_auth_param(std::string_view value) {
    std::string out;
    out.reserve(value.size() + 2);
    out.push_back('"');
    for (const char c : value) {
        if (c == '"' || c == '\\') {
            out.push_back('\\');
        }
        if (static_cast<unsigned char>(c) < 0x20 || c == 0x7F) {
            continue;
        }
        out.push_back(c);
    }
    out.push_back('"');
    return out;
}

// A buffered body replay reader: yields the already-read bytes once, then EOF.
// Used when a credential lookup (form) had to consume the request body; the
// downstream handler still sees the complete payload.
inline Body::Reader replay_reader(std::string data) {
    struct State {
        std::string data;
        bool sent{false};
    };
    auto state = std::make_shared<State>(State{std::move(data)});
    return [state]() -> capy::task<Result<ReadResult>> {
        if (state->sent) {
            co_return Result<ReadResult>{Error{}, ReadResult::end()};
        }
        state->sent = true;
        if (state->data.empty()) {
            co_return Result<ReadResult>{Error{}, ReadResult::end()};
        }
        co_return Result<ReadResult>{Error{}, ReadResult::chunk(std::move(state->data))};
    };
}

using FormFields = std::vector<std::pair<std::string, std::string>>;

// Form-urlencoded decoding (`+` -> space, `%XX` -> byte, malformed escapes
// kept verbatim). Matches QueryParams::parse used by typed extraction.
inline std::string decode_form_component(std::string_view s) {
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

inline FormFields parse_urlencoded(std::string_view raw) {
    FormFields out;
    std::size_t pos = 0;
    for (;;) {
        const std::size_t amp = raw.find('&', pos);
        const std::size_t end = amp == std::string_view::npos ? raw.size() : amp;
        if (end > pos) {
            const std::string_view segment = raw.substr(pos, end - pos);
            const std::size_t eq = segment.find('=');
            if (eq == std::string_view::npos) {
                out.emplace_back(decode_form_component(segment), std::string{});
            } else {
                out.emplace_back(decode_form_component(segment.substr(0, eq)),
                                 decode_form_component(segment.substr(eq + 1)));
            }
        }
        if (amp == std::string_view::npos) {
            break;
        }
        pos = amp + 1;
    }
    return out;
}

inline std::optional<std::string> form_first(const FormFields &fields, std::string_view name) {
    for (const auto &[key, value] : fields) {
        if (key == name) {
            return value;
        }
    }
    return std::nullopt;
}

inline bool is_urlencoded_content_type(const Request &req) {
    const auto ct = req.header(field::content_type);
    if (!ct) {
        return false;
    }
    std::string_view media = *ct;
    const std::size_t semi = media.find(';');
    if (semi != std::string_view::npos) {
        media = media.substr(0, semi);
    }
    while (!media.empty() && (media.front() == ' ' || media.front() == '\t')) {
        media.remove_prefix(1);
    }
    while (!media.empty() && (media.back() == ' ' || media.back() == '\t')) {
        media.remove_suffix(1);
    }
    return iequals_ci(media, "application/x-www-form-urlencoded");
}

// Reads the request body (bounded), parses it as a urlencoded form and
// installs a replay reader so downstream handlers still observe the body.
struct FormBody {
    FormFields fields;
};

inline capy::task<Result<FormBody>> read_urlencoded_form_body(Request &req, std::size_t max_bytes) {
    auto [ec, raw] = co_await req.body().read_all(max_bytes);
    if (ec) {
        co_return Result<FormBody>{ec, FormBody{}};
    }
    FormBody out{parse_urlencoded(raw)};
    // The wire body was fully consumed and reported through the Body read
    // callback (server observers count it there). The replay reader is the
    // same payload seen by downstream handlers; do not report those bytes a
    // second time.
    req.body().set_read_callback({});
    req.body().replace_reader(replay_reader(std::move(raw)));
    co_return Result<FormBody>{Error{}, std::move(out)};
}

struct LookupResult {
    enum class Status { Missing, Found, Malformed };
    Status status{Status::Missing};
    std::string value;
};

// Extracts one configured lookup. Form lookups buffer and replay the body, so
// they work even when a later handler reads it.
inline capy::task<Result<LookupResult>> extract_lookup(Request &req, const AuthLookup &lookup,
                                                       std::size_t max_form_bytes) {
    switch (lookup.source) {
    case AuthSource::Header: {
        const auto value = req.header(lookup.name);
        if (!value || value->empty()) {
            // Go's Header.Get cannot distinguish an absent header from an empty
            // one; treat both as missing so later lookup sources still apply.
            co_return Result<LookupResult>{Error{}, LookupResult{LookupResult::Status::Missing, {}}};
        }
        if (lookup.prefix.empty()) {
            co_return Result<LookupResult>{Error{}, LookupResult{LookupResult::Status::Found, std::string{*value}}};
        }
        if (value->size() <= lookup.prefix.size() ||
            !iequals_ci(value->substr(0, lookup.prefix.size()), lookup.prefix)) {
            co_return Result<LookupResult>{Error{}, LookupResult{LookupResult::Status::Malformed, std::string{*value}}};
        }
        co_return Result<LookupResult>{
            Error{}, LookupResult{LookupResult::Status::Found, std::string{value->substr(lookup.prefix.size())}}};
    }
    case AuthSource::Query: {
        const auto fields = parse_urlencoded(req.query());
        if (const auto value = form_first(fields, lookup.name)) {
            co_return Result<LookupResult>{Error{}, LookupResult{LookupResult::Status::Found, *value}};
        }
        co_return Result<LookupResult>{Error{}, LookupResult{LookupResult::Status::Missing, {}}};
    }
    case AuthSource::Cookie: {
        const auto value = req.cookie(lookup.name);
        if (!value) {
            co_return Result<LookupResult>{Error{}, LookupResult{LookupResult::Status::Missing, {}}};
        }
        co_return Result<LookupResult>{Error{}, LookupResult{LookupResult::Status::Found, std::string{*value}}};
    }
    case AuthSource::Form: {
        if (!is_urlencoded_content_type(req)) {
            co_return Result<LookupResult>{Error{}, LookupResult{LookupResult::Status::Missing, {}}};
        }
        auto [ec, form] = co_await read_urlencoded_form_body(req, max_form_bytes);
        if (ec) {
            co_return Result<LookupResult>{ec, LookupResult{}};
        }
        if (const auto value = form_first(form.fields, lookup.name)) {
            co_return Result<LookupResult>{Error{}, LookupResult{LookupResult::Status::Found, *value}};
        }
        co_return Result<LookupResult>{Error{}, LookupResult{LookupResult::Status::Missing, {}}};
    }
    }
    co_return Result<LookupResult>{Error{}, LookupResult{}};
}

struct CredentialLookup {
    LookupResult::Status status{LookupResult::Status::Missing};
    std::string value;
    std::string source;
    std::string name;
};

// Walks lookups in order. A missing source falls through to the next one; a
// present-but-malformed value stops immediately (a wrong `Bearer` scheme must
// not be rescued by a stale cookie).
inline capy::task<Result<CredentialLookup>> find_credential(Request &req, const std::vector<AuthLookup> &lookups,
                                                            std::size_t max_form_bytes) {
    for (const auto &lookup : lookups) {
        auto [ec, found] = co_await extract_lookup(req, lookup, max_form_bytes);
        if (ec) {
            co_return Result<CredentialLookup>{ec, CredentialLookup{}};
        }
        if (found.status == LookupResult::Status::Missing) {
            continue;
        }
        CredentialLookup out{found.status, std::move(found.value), std::string{auth_source_name(lookup.source)},
                             lookup.name};
        co_return Result<CredentialLookup>{Error{}, std::move(out)};
    }
    co_return Result<CredentialLookup>{Error{}, CredentialLookup{LookupResult::Status::Missing, {}, {}, {}}};
}

// Uniform JSON rejection; mirrors middleware::jwt_reject's shape so all auth
// middleware produce the same error envelope.
inline capy::task<void> send_auth_reject(Response &res, int http_status, std::string_view code,
                                         std::string_view message, std::string_view challenge = {},
                                         std::string_view challenge_field = field::www_authenticate) {
    if (!challenge.empty()) {
        res.header(std::string{challenge_field}, std::string{challenge});
    }
    res.status(http_status).content_type("application/json");
    std::string body = "{\"code\":\"";
    body.append(code);
    body += "\",\"message\":\"";
    json_escape_into(body, message);
    body += "\"}";
    co_await res.send(std::move(body));
}

} // namespace detail

using AuthErrorHandler = detail::AuthErrorHandler;
using AuthSkip = detail::SkipPredicate;

} // namespace simple_http

namespace std {

template <> struct is_error_code_enum<simple_http::AuthErrc> : true_type {};

} // namespace std

#pragma once

// OAuth 2.0 client primitives (RFC 6749 + PKCE RFC 7636), matching the Go
// ecosystem stack golang.org/x/oauth2 + go-oidc:
//
//   * authorization-code URL generation with state, nonce and S256 PKCE;
//   * token exchange, refresh-token grant and client-credentials grant over
//     the coroutine HTTP client (Basic or client_secret_post auth);
//   * typed token response parsing with expires_at tracking.
//
// The login middleware built on these primitives lives in
// middleware/oidc.h. Gated on glaze (core/glaze_support.h) for the token
// endpoint JSON parser and the HTTP client.

#include "simple_http/core/glaze_support.h"

#if SIMPLE_HTTP_HAS_GLAZE

#include <array>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <openssl/evp.h>
#include <openssl/rand.h>

#include "simple_http/client/client.h"
#include "simple_http/core/async_types.h"
#include "simple_http/core/base64.h"
#include "simple_http/core/http_date.h"
#include "simple_http/core/http_field.h"
#include "simple_http/core/openssl_init.h"
#include "simple_http/core/types.h"
#include "simple_http/core/url_encoding.h"
#include "simple_http/core/url_parse.h"

namespace simple_http {

enum class OAuth2Errc : int {
    invalid_config = 1,
    http_error,
    token_endpoint_error,
    invalid_response,
    discovery_failed,
    issuer_mismatch,
    invalid_id_token,
    userinfo_failed,
    http_client_error,
};

namespace detail {

class OAuth2ErrorCategory final : public std::error_category {
  public:
    [[nodiscard]] const char *name() const noexcept override { return "simple_http.oauth2"; }

    [[nodiscard]] std::string message(int condition) const override {
        switch (static_cast<OAuth2Errc>(condition)) {
        case OAuth2Errc::invalid_config:
            return "invalid OAuth2 configuration";
        case OAuth2Errc::http_error:
            return "OAuth2 endpoint returned an error status";
        case OAuth2Errc::token_endpoint_error:
            return "OAuth2 token endpoint returned an error";
        case OAuth2Errc::invalid_response:
            return "malformed OAuth2 response";
        case OAuth2Errc::discovery_failed:
            return "OIDC discovery failed";
        case OAuth2Errc::issuer_mismatch:
            return "OIDC issuer mismatch";
        case OAuth2Errc::invalid_id_token:
            return "invalid OIDC ID token";
        case OAuth2Errc::userinfo_failed:
            return "OIDC userinfo request failed";
        case OAuth2Errc::http_client_error:
            return "OAuth2 endpoint rejected the request";
        }
        return "unknown OAuth2 error";
    }
};

inline std::string oauth_random_token(std::size_t bytes = 32) {
    simple_http::detail::ensure_openssl_initialized();
    std::string raw(bytes, '\0');
    if (RAND_bytes(reinterpret_cast<unsigned char *>(raw.data()), static_cast<int>(bytes)) != 1) {
        std::random_device rd;
        for (char &c : raw) {
            c = static_cast<char>(rd() & 0xFF);
        }
    }
    return base64_url_encode(raw);
}

inline bool oauth_loopback_host(std::string_view host) {
    return host == "localhost" || host == "127.0.0.1" || host == "::1";
}

// Credentials and codes must not travel over plaintext except to localhost
// (development / test IdPs).
inline bool oauth_secure_or_loopback_url(std::string_view url) {
    const auto parsed = parse_url(url);
    if (!parsed.has_value()) {
        return false;
    }
    // parse_url also accepts ws/wss (for the WebSocket client); OAuth/OIDC
    // endpoints are HTTP only, so a TLS WebSocket URL must not pass.
    if (parsed->scheme == "https") {
        return true;
    }
    return parsed->scheme == "http" && oauth_loopback_host(parsed->host);
}

// RFC 6749 §2.3.1: HTTP Basic client authentication form-urlencodes the client
// id and secret before Base64 encoding (Go x/oauth2 does the same). A generic
// HTTP Basic header must not be used for OAuth.
inline std::string oauth_basic_auth_value(std::string_view client_id, std::string_view client_secret) {
    return base64_encode(query_escape(client_id) + ":" + query_escape(client_secret));
}

inline std::string oauth_pkce_challenge(std::string_view verifier) {
    unsigned char digest[EVP_MAX_MD_SIZE]{};
    unsigned int length = 0;
    if (EVP_Digest(verifier.data(), verifier.size(), digest, &length, EVP_sha256(), nullptr) != 1) {
        return {};
    }
    return base64_url_encode(std::string_view{reinterpret_cast<const char *>(digest), length});
}

inline void oauth_append_query(std::string &url, std::string_view name, std::string_view value) {
    url.push_back(url.find('?') == std::string::npos ? '?' : '&');
    url += query_escape(name);
    url.push_back('=');
    url += query_escape(value);
}

// Token endpoints routinely return extension fields; unknown keys are ignored
// while the JSON text must still end cleanly. A JSON null for an optional
// field (for example refresh_token/id_token on code-less grants) means absent.
struct OAuth2JsonOpts : glz::opts {
    bool validate_trailing_whitespace = true;
    bool skip_null_members_on_read = true;
    constexpr OAuth2JsonOpts() : glz::opts{.null_terminated = false, .error_on_unknown_keys = false} {}
};

inline std::string oauth_form_encode(const std::vector<std::pair<std::string, std::string>> &fields) {
    std::string out;
    for (const auto &[name, value] : fields) {
        if (!out.empty()) {
            out.push_back('&');
        }
        out += query_escape(name);
        out.push_back('=');
        out += query_escape(value);
    }
    return out;
}

} // namespace detail

inline const std::error_category &oauth2_category() noexcept {
    static const detail::OAuth2ErrorCategory category;
    return category;
}

inline std::error_code make_error_code(OAuth2Errc err) noexcept { return {static_cast<int>(err), oauth2_category()}; }

struct OAuth2Config {
    std::string client_id;
    std::string client_secret;
    std::string authorization_endpoint;
    std::string token_endpoint;
    std::string redirect_uri;
    std::vector<std::string> scopes;
    enum class ClientAuthStyle { Basic, Post } client_auth{ClientAuthStyle::Basic};
};

struct OAuth2Token {
    std::string access_token;
    std::string token_type{"Bearer"};
    std::string refresh_token;
    std::string id_token;
    std::string scope;
    // 0 when the token endpoint omitted expires_in.
    std::int64_t expires_at_unix{0};

    [[nodiscard]] bool is_expired(std::int64_t now, std::chrono::seconds leeway = std::chrono::seconds{30}) const {
        if (expires_at_unix <= 0) {
            return false;
        }
        const std::int64_t margin = leeway.count() > 0 ? leeway.count() : 0;
        if (now >= expires_at_unix) {
            return true;
        }
        // Unsigned difference of a positive gap is exact even at the int64
        // extremes (unlike signed `expires_at_unix - now`, which can overflow).
        const auto remaining = static_cast<std::uint64_t>(expires_at_unix) - static_cast<std::uint64_t>(now);
        return remaining <= static_cast<std::uint64_t>(margin);
    }
};

struct OAuth2AuthorizationRequest {
    std::string url;
    std::string state;
    std::string nonce;
    std::string code_verifier;
};

// Builds the authorization-code redirect URL. `state` (and `nonce` when
// requested) are fresh random values; `code_verifier` is the PKCE verifier to
// keep in the session until the callback exchange.
inline Result<OAuth2AuthorizationRequest> oauth2_authorization_request(const OAuth2Config &config, bool use_pkce = true,
                                                                       bool include_nonce = true) {
    if (config.client_id.empty() || config.authorization_endpoint.empty() || config.redirect_uri.empty() ||
        !detail::oauth_secure_or_loopback_url(config.authorization_endpoint)) {
        return Result<OAuth2AuthorizationRequest>{make_error_code(OAuth2Errc::invalid_config),
                                                  OAuth2AuthorizationRequest{}};
    }
    OAuth2AuthorizationRequest out;
    out.state = detail::oauth_random_token();
    out.nonce = include_nonce ? detail::oauth_random_token() : std::string{};
    out.url = config.authorization_endpoint;
    detail::oauth_append_query(out.url, "response_type", "code");
    detail::oauth_append_query(out.url, "client_id", config.client_id);
    detail::oauth_append_query(out.url, "redirect_uri", config.redirect_uri);
    if (!config.scopes.empty()) {
        std::string scope;
        for (const auto &item : config.scopes) {
            if (!scope.empty()) {
                scope.push_back(' ');
            }
            scope += item;
        }
        detail::oauth_append_query(out.url, "scope", scope);
    }
    detail::oauth_append_query(out.url, "state", out.state);
    if (include_nonce) {
        detail::oauth_append_query(out.url, "nonce", out.nonce);
    }
    if (use_pkce) {
        out.code_verifier = detail::oauth_random_token();
        const std::string challenge = detail::oauth_pkce_challenge(out.code_verifier);
        detail::oauth_append_query(out.url, "code_challenge", challenge);
        detail::oauth_append_query(out.url, "code_challenge_method", "S256");
    }
    return Result<OAuth2AuthorizationRequest>{Error{}, std::move(out)};
}

namespace oauth2_detail {

// Glaze reflection needs a namespace-scope type; GCC 13 rejects local classes
// as reflected types (the other compilers happen to accept them).
struct TokenWire {
    std::string error;
    std::string error_description;
    std::string access_token;
    std::string token_type;
    std::string refresh_token;
    std::string id_token;
    std::string scope;
    std::optional<std::int64_t> expires_in;
};

} // namespace oauth2_detail

// Parses a token endpoint response (exposed for tests and custom transports).
inline Result<OAuth2Token> parse_oauth2_token_response(int http_status, std::string_view body,
                                                       std::int64_t now = now_unix()) {
    constexpr detail::OAuth2JsonOpts opts{};
    oauth2_detail::TokenWire wire{};
    const bool parsed = !glz::read<opts>(wire, body);
    // RFC 6749 §5.2: an OAuth error response (including invalid_grant on an
    // ordinary HTTP 400) carries an `error` member; parse it before the status
    // check so callers can distinguish grant failures from upstream outages.
    if (parsed && !wire.error.empty()) {
        return Result<OAuth2Token>{make_error_code(OAuth2Errc::token_endpoint_error), OAuth2Token{}};
    }
    if (http_status < 200 || http_status >= 300) {
        const OAuth2Errc status_error =
            http_status >= 400 && http_status < 500 ? OAuth2Errc::http_client_error : OAuth2Errc::http_error;
        return Result<OAuth2Token>{make_error_code(status_error), OAuth2Token{}};
    }
    if (!parsed) {
        return Result<OAuth2Token>{make_error_code(OAuth2Errc::invalid_response), OAuth2Token{}};
    }
    if (wire.access_token.empty()) {
        return Result<OAuth2Token>{make_error_code(OAuth2Errc::invalid_response), OAuth2Token{}};
    }
    OAuth2Token token;
    token.access_token = std::move(wire.access_token);
    if (!wire.token_type.empty()) {
        token.token_type = std::move(wire.token_type);
    }
    token.refresh_token = std::move(wire.refresh_token);
    token.id_token = std::move(wire.id_token);
    token.scope = std::move(wire.scope);
    if (wire.expires_in.has_value()) {
        if (*wire.expires_in < 0) {
            // RFC 6749 §5.1: expires_in is a positive lifetime. A negative
            // value must not become the "unknown, never expires" sentinel (0).
            return Result<OAuth2Token>{make_error_code(OAuth2Errc::invalid_response), OAuth2Token{}};
        }
        if (*wire.expires_in > 0) {
            constexpr std::int64_t kMax = std::numeric_limits<std::int64_t>::max();
            const std::int64_t base = now > 0 ? now : 0;
            token.expires_at_unix = *wire.expires_in > kMax - base ? kMax : base + *wire.expires_in;
        }
    }
    return Result<OAuth2Token>{Error{}, std::move(token)};
}

namespace oauth2_detail {

inline capy::task<Result<OAuth2Token>> token_request(Client &client, const OAuth2Config &config,
                                                     std::vector<std::pair<std::string, std::string>> fields) {
    if (config.client_id.empty() || config.token_endpoint.empty() ||
        !detail::oauth_secure_or_loopback_url(config.token_endpoint)) {
        co_return Result<OAuth2Token>{make_error_code(OAuth2Errc::invalid_config), OAuth2Token{}};
    }
    if (config.client_auth == OAuth2Config::ClientAuthStyle::Post) {
        fields.emplace_back("client_id", config.client_id);
        fields.emplace_back("client_secret", config.client_secret);
    }
    RequestBuilder builder = client.post(config.token_endpoint);
    builder.content_type("application/x-www-form-urlencoded")
        .header(field::accept, "application/json")
        .body(detail::oauth_form_encode(fields))
        .max_redirects(0)
        .max_body_bytes(std::size_t{1} << 20)
        .timeout(std::chrono::milliseconds{10000}, std::chrono::milliseconds{30000});
    if (config.client_auth == OAuth2Config::ClientAuthStyle::Basic) {
        builder.header(field::authorization,
                       "Basic " + detail::oauth_basic_auth_value(config.client_id, config.client_secret));
    }
    auto [ec, response] = co_await builder.send();
    if (ec) {
        co_return Result<OAuth2Token>{ec, OAuth2Token{}};
    }
    co_return parse_oauth2_token_response(response.status, response.body);
}

} // namespace oauth2_detail

// Exchanges an authorization code (with the PKCE verifier saved at login).
inline capy::task<Result<OAuth2Token>> oauth2_exchange_code(Client &client, const OAuth2Config &config,
                                                            std::string_view code,
                                                            std::string_view code_verifier = {}) {
    std::vector<std::pair<std::string, std::string>> fields;
    fields.emplace_back("grant_type", "authorization_code");
    fields.emplace_back("code", std::string{code});
    fields.emplace_back("redirect_uri", config.redirect_uri);
    if (!code_verifier.empty()) {
        fields.emplace_back("code_verifier", std::string{code_verifier});
    }
    co_return co_await oauth2_detail::token_request(client, config, std::move(fields));
}

inline capy::task<Result<OAuth2Token>> oauth2_refresh_token(Client &client, const OAuth2Config &config,
                                                            std::string_view refresh_token) {
    std::vector<std::pair<std::string, std::string>> fields;
    fields.emplace_back("grant_type", "refresh_token");
    fields.emplace_back("refresh_token", std::string{refresh_token});
    co_return co_await oauth2_detail::token_request(client, config, std::move(fields));
}

inline capy::task<Result<OAuth2Token>> oauth2_client_credentials(Client &client, const OAuth2Config &config) {
    std::vector<std::pair<std::string, std::string>> fields;
    fields.emplace_back("grant_type", "client_credentials");
    if (!config.scopes.empty()) {
        std::string scope;
        for (const auto &item : config.scopes) {
            if (!scope.empty()) {
                scope.push_back(' ');
            }
            scope += item;
        }
        fields.emplace_back("scope", std::move(scope));
    }
    co_return co_await oauth2_detail::token_request(client, config, std::move(fields));
}

} // namespace simple_http

namespace std {

template <> struct is_error_code_enum<simple_http::OAuth2Errc> : true_type {};

} // namespace std

#endif // SIMPLE_HTTP_HAS_GLAZE

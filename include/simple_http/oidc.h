#pragma once

// OpenID Connect discovery, ID token verification and UserInfo, matching the
// go-oidc (coreos/go-oidc) surface used by Go web applications:
//
//   * async_discover_oidc() fetches `.well-known/openid-configuration` and
//     enforces the issuer match;
//   * OidcVerifier checks the ID token signature (through the local JWKS
//     cache), issuer, audience, exp and nonce/azp;
//   * async_fetch_oidc_userinfo() calls the userinfo endpoint with the access
//     token.
//
// The session-based login/callback/logout middleware built on this lives in
// middleware/oidc.h. Gated on glaze (core/glaze_support.h).

#include "simple_http/core/glaze_support.h"

#if SIMPLE_HTTP_HAS_GLAZE

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "simple_http/client/client.h"
#include "simple_http/core/async_types.h"
#include "simple_http/core/http_date.h"
#include "simple_http/core/http_field.h"
#include "simple_http/core/http_status.h"
#include "simple_http/core/types.h"
#include "simple_http/core/url_parse.h"
#include "simple_http/jwks.h"
#include "simple_http/jwt.h"
#include "simple_http/oauth2.h"

namespace simple_http {

struct OidcDiscovery {
    std::string issuer;
    std::string authorization_endpoint;
    std::string token_endpoint;
    std::string userinfo_endpoint;
    std::string jwks_uri;
    std::string end_session_endpoint;
};

namespace oidc_detail {

inline bool secure_or_loopback_url(std::string_view url) {
    return simple_http::detail::oauth_secure_or_loopback_url(url);
}

// Glaze reflection needs namespace-scope types; GCC 13 rejects local classes
// as reflected types.
struct IdTokenExtra {
    std::string nonce;
    std::string azp;
    std::string name;
    std::string email;
    std::string preferred_username;
    std::string picture;
    std::optional<bool> email_verified;
};

struct UserInfoWire {
    std::string sub;
    std::string name;
    std::string email;
    std::string preferred_username;
    std::string picture;
    std::optional<bool> email_verified;
};

} // namespace oidc_detail

// Parses a discovery document and requires its `issuer` to equal the issuer
// that was queried (OIDC Discovery §4.3).
inline Result<OidcDiscovery> parse_oidc_discovery(std::string_view json, std::string_view expected_issuer) {
    constexpr detail::StrictJwtJsonOpts opts{};
    OidcDiscovery discovery{};
    if (glz::read<opts>(discovery, json)) {
        return Result<OidcDiscovery>{make_error_code(OAuth2Errc::discovery_failed), OidcDiscovery{}};
    }
    if (discovery.issuer.empty() || discovery.authorization_endpoint.empty() || discovery.token_endpoint.empty() ||
        discovery.jwks_uri.empty()) {
        return Result<OidcDiscovery>{make_error_code(OAuth2Errc::discovery_failed), OidcDiscovery{}};
    }
    const auto secure_endpoint = [](std::string_view url) {
        return url.empty() || simple_http::detail::oauth_secure_or_loopback_url(url);
    };
    if (!secure_endpoint(discovery.issuer) || !secure_endpoint(discovery.authorization_endpoint) ||
        !secure_endpoint(discovery.token_endpoint) || !secure_endpoint(discovery.jwks_uri) ||
        !secure_endpoint(discovery.userinfo_endpoint)) {
        return Result<OidcDiscovery>{make_error_code(OAuth2Errc::discovery_failed), OidcDiscovery{}};
    }
    if (discovery.issuer != expected_issuer) {
        return Result<OidcDiscovery>{make_error_code(OAuth2Errc::issuer_mismatch), OidcDiscovery{}};
    }
    return Result<OidcDiscovery>{Error{}, std::move(discovery)};
}

// Fetches `<issuer>/.well-known/openid-configuration` over the coroutine
// client. Plaintext is only accepted for loopback issuers.
inline capy::task<Result<OidcDiscovery>>
async_discover_oidc(Client &client, std::string issuer,
                    std::chrono::milliseconds timeout = std::chrono::milliseconds{10000},
                    std::size_t max_bytes = std::size_t{1} << 20) {
    if (issuer.empty()) {
        co_return Result<OidcDiscovery>{make_error_code(OAuth2Errc::invalid_config), OidcDiscovery{}};
    }
    const std::string expected_issuer = issuer;
    std::string url = issuer;
    if (url.back() == '/') {
        url += ".well-known/openid-configuration";
    } else {
        url += "/.well-known/openid-configuration";
    }
    if (!oidc_detail::secure_or_loopback_url(url)) {
        co_return Result<OidcDiscovery>{make_error_code(OAuth2Errc::invalid_config), OidcDiscovery{}};
    }
    RequestBuilder request = client.get(url);
    request.header(field::accept, "application/json").max_body_bytes(max_bytes).max_redirects(0);
    request.timeout(timeout, std::chrono::milliseconds{30000});
    auto [ec, response] = co_await request.send();
    if (ec) {
        co_return Result<OidcDiscovery>{make_error_code(OAuth2Errc::discovery_failed), OidcDiscovery{}};
    }
    if (response.status < 200 || response.status >= 300) {
        co_return Result<OidcDiscovery>{make_error_code(OAuth2Errc::discovery_failed), OidcDiscovery{}};
    }
    co_return parse_oidc_discovery(response.body, expected_issuer);
}

inline OAuth2Config oidc_oauth2_config(const OidcDiscovery &discovery, std::string client_id, std::string client_secret,
                                       std::string redirect_uri,
                                       std::vector<std::string> scopes = {"openid", "profile", "email"}) {
    OAuth2Config config;
    config.client_id = std::move(client_id);
    config.client_secret = std::move(client_secret);
    config.authorization_endpoint = discovery.authorization_endpoint;
    config.token_endpoint = discovery.token_endpoint;
    config.redirect_uri = std::move(redirect_uri);
    config.scopes = std::move(scopes);
    return config;
}

struct OidcIdTokenClaims {
    JwtClaims claims;
    std::string nonce;
    std::string azp;
    std::string name;
    std::string email;
    std::string preferred_username;
    std::string picture;
    bool email_verified{false};
    bool has_email_verified{false};
};

// Verifies ID tokens through a JwtVerifier configured with issuer/client_id
// and a (possibly remote) JWKS.
class OidcVerifier {
  public:
    // Enforces `issuer` and `client_id` on every verified ID token regardless
    // of what the supplied JwtConfig contained.
    OidcVerifier(std::string issuer, std::string client_id, JwtConfig config)
        : m_issuer(std::move(issuer)), m_client_id(std::move(client_id)),
          m_verifier(bind_config(m_issuer, m_client_id, std::move(config))) {}

    static OidcVerifier from_discovery(const OidcDiscovery &discovery, std::string client_id, JwksFetcher fetcher,
                                       std::vector<std::string> algorithms = default_algorithms()) {
        JwtConfig config;
        config.algorithms = std::move(algorithms);
        config.issuer = discovery.issuer;
        config.audience = client_id;
        config.jwks_url = discovery.jwks_uri;
        config.jwks_fetcher = std::move(fetcher);
        return OidcVerifier(discovery.issuer, std::move(client_id), std::move(config));
    }

    static std::vector<std::string> default_algorithms() {
        return {"RS256", "RS384", "RS512", "PS256", "PS384", "PS512", "ES256", "ES384", "ES512", "EdDSA"};
    }

    capy::task<Result<OidcIdTokenClaims>> verify_async(Request &req, std::string_view id_token,
                                                       std::string_view expected_nonce,
                                                       std::int64_t now = now_unix()) const {
        if (id_token.empty()) {
            co_return Result<OidcIdTokenClaims>{make_error_code(OAuth2Errc::invalid_id_token), OidcIdTokenClaims{}};
        }
        auto [ec, claims] = co_await m_verifier.verify_async(req, id_token, now);
        if (ec) {
            co_return Result<OidcIdTokenClaims>{ec, OidcIdTokenClaims{}};
        }
        if (claims.issuer != m_issuer) {
            co_return Result<OidcIdTokenClaims>{make_error_code(JwtErrc::issuer_mismatch), OidcIdTokenClaims{}};
        }
        bool audience_ok = false;
        for (const auto &candidate : claims.audiences) {
            audience_ok = audience_ok || candidate == m_client_id;
        }
        if (!audience_ok) {
            co_return Result<OidcIdTokenClaims>{make_error_code(JwtErrc::audience_mismatch), OidcIdTokenClaims{}};
        }
        if (claims.subject.empty()) {
            co_return Result<OidcIdTokenClaims>{make_error_code(OAuth2Errc::invalid_id_token), OidcIdTokenClaims{}};
        }
        constexpr detail::StrictJwtJsonOpts opts{};
        oidc_detail::IdTokenExtra extra{};
        if (glz::read<opts>(extra, claims.raw_payload_json)) {
            co_return Result<OidcIdTokenClaims>{make_error_code(OAuth2Errc::invalid_id_token), OidcIdTokenClaims{}};
        }
        if (!expected_nonce.empty() && !constant_time_equal(extra.nonce, expected_nonce)) {
            co_return Result<OidcIdTokenClaims>{make_error_code(OAuth2Errc::invalid_id_token), OidcIdTokenClaims{}};
        }
        if (claims.audiences.size() > 1) {
            if (extra.azp.empty() || extra.azp != m_client_id) {
                co_return Result<OidcIdTokenClaims>{make_error_code(OAuth2Errc::invalid_id_token), OidcIdTokenClaims{}};
            }
        } else if (!extra.azp.empty() && extra.azp != m_client_id) {
            co_return Result<OidcIdTokenClaims>{make_error_code(OAuth2Errc::invalid_id_token), OidcIdTokenClaims{}};
        }
        OidcIdTokenClaims out;
        out.claims = std::move(claims);
        out.nonce = std::move(extra.nonce);
        out.azp = std::move(extra.azp);
        out.name = std::move(extra.name);
        out.email = std::move(extra.email);
        out.preferred_username = std::move(extra.preferred_username);
        out.picture = std::move(extra.picture);
        out.has_email_verified = extra.email_verified.has_value();
        out.email_verified = extra.email_verified.value_or(false);
        co_return Result<OidcIdTokenClaims>{Error{}, std::move(out)};
    }

    [[nodiscard]] const std::string &issuer() const noexcept { return m_issuer; }
    [[nodiscard]] const std::string &client_id() const noexcept { return m_client_id; }

  private:
    static JwtConfig bind_config(const std::string &issuer, const std::string &client_id, JwtConfig config) {
        if (issuer.empty() || client_id.empty()) {
            throw std::invalid_argument("OidcVerifier requires a non-empty issuer and client_id");
        }
        if (!config.issuer.empty() && config.issuer != issuer) {
            throw std::invalid_argument("OidcVerifier issuer conflicts with JwtConfig::issuer");
        }
        if (!config.audience.empty() && config.audience != client_id) {
            throw std::invalid_argument("OidcVerifier client_id conflicts with JwtConfig::audience");
        }
        config.issuer = issuer;
        config.audience = client_id;
        config.issuers.clear();
        config.audiences.clear();
        return config;
    }

    std::string m_issuer;
    std::string m_client_id;
    JwtVerifier m_verifier;
};

struct OidcUserInfo {
    std::string subject;
    std::string name;
    std::string email;
    std::string preferred_username;
    std::string picture;
    bool email_verified{false};
    std::string raw_json;
};

inline capy::task<Result<OidcUserInfo>>
async_fetch_oidc_userinfo(Client &client, const OidcDiscovery &discovery, std::string_view access_token,
                          std::string_view expected_subject = {},
                          std::chrono::milliseconds timeout = std::chrono::milliseconds{10000}) {
    if (discovery.userinfo_endpoint.empty() || access_token.empty() ||
        !oidc_detail::secure_or_loopback_url(discovery.userinfo_endpoint)) {
        co_return Result<OidcUserInfo>{make_error_code(OAuth2Errc::invalid_config), OidcUserInfo{}};
    }
    RequestBuilder request = client.get(discovery.userinfo_endpoint);
    request.header(field::accept, "application/json")
        .bearer_auth(access_token)
        .max_body_bytes(std::size_t{1} << 20)
        .max_redirects(0)
        .timeout(timeout, std::chrono::milliseconds{30000});
    auto [ec, response] = co_await request.send();
    if (ec) {
        co_return Result<OidcUserInfo>{make_error_code(OAuth2Errc::userinfo_failed), OidcUserInfo{}};
    }
    if (response.status < 200 || response.status >= 300) {
        co_return Result<OidcUserInfo>{make_error_code(OAuth2Errc::userinfo_failed), OidcUserInfo{}};
    }
    constexpr detail::StrictJwtJsonOpts opts{};
    oidc_detail::UserInfoWire wire{};
    if (glz::read<opts>(wire, response.body)) {
        co_return Result<OidcUserInfo>{make_error_code(OAuth2Errc::userinfo_failed), OidcUserInfo{}};
    }
    if (!expected_subject.empty() && wire.sub != expected_subject) {
        co_return Result<OidcUserInfo>{make_error_code(OAuth2Errc::userinfo_failed), OidcUserInfo{}};
    }
    OidcUserInfo out;
    out.subject = std::move(wire.sub);
    out.name = std::move(wire.name);
    out.email = std::move(wire.email);
    out.preferred_username = std::move(wire.preferred_username);
    out.picture = std::move(wire.picture);
    out.email_verified = wire.email_verified.value_or(false);
    out.raw_json = std::move(response.body);
    co_return Result<OidcUserInfo>{Error{}, std::move(out)};
}

} // namespace simple_http

#endif // SIMPLE_HTTP_HAS_GLAZE

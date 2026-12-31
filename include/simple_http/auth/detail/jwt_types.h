#pragma once

// Public JWT value types and configuration. Re-exported by auth/jwt.h.

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "simple_http/auth/detail/jwks_fetcher.h"

namespace simple_http {

// Why a token was rejected (or could not be signed). The values are stable;
// compare with make_error_code(JwtErrc::...) or directly against the
// enumerator.
enum class JwtErrc : int {
    malformed = 1,
    disallowed_algorithm,
    invalid_signature,
    missing_exp,
    expired,
    not_yet_valid,
    issuer_mismatch,
    audience_mismatch,
    key_unavailable,
    unknown_key,
    signing_failed,
};

namespace detail {

class JwtErrorCategory final : public std::error_category {
  public:
    [[nodiscard]] const char *name() const noexcept override { return "simple_http.jwt"; }

    [[nodiscard]] std::string message(int condition) const override {
        switch (static_cast<JwtErrc>(condition)) {
        case JwtErrc::malformed:
            return "malformed JWT";
        case JwtErrc::disallowed_algorithm:
            return "disallowed JWT algorithm";
        case JwtErrc::invalid_signature:
            return "invalid JWT signature";
        case JwtErrc::missing_exp:
            return "JWT has no exp claim";
        case JwtErrc::expired:
            return "JWT has expired";
        case JwtErrc::not_yet_valid:
            return "JWT is not valid yet";
        case JwtErrc::issuer_mismatch:
            return "JWT issuer mismatch";
        case JwtErrc::audience_mismatch:
            return "JWT audience mismatch";
        case JwtErrc::key_unavailable:
            return "JWT key set unavailable";
        case JwtErrc::unknown_key:
            return "unknown JWT key";
        case JwtErrc::signing_failed:
            return "JWT signing failed";
        }
        return "unknown JWT error";
    }
};

} // namespace detail

inline const std::error_category &jwt_category() noexcept {
    static const detail::JwtErrorCategory category;
    return category;
}

inline std::error_code make_error_code(JwtErrc err) noexcept { return {static_cast<int>(err), jwt_category()}; }

// The verified identity published by the jwt() middleware.
struct JwtClaims {
    std::string subject;
    std::string issuer;
    std::string audience;
    std::vector<std::string> scopes;
    std::vector<std::string> roles;
    std::int64_t expires_unix{0};
    std::int64_t not_before_unix{0};
    std::int64_t issued_at_unix{0};
    std::vector<std::string> audiences; // full `aud` claim (string or array)
    std::string jti;
    // Original decoded payload JSON; custom claims can be parsed from here.
    std::string raw_payload_json;
};

// Short alias for JwtClaims.
using Principal = JwtClaims;

// A verification key: HMAC secret, a PEM/certificate public key, or both.
struct JwtKey {
    std::string kid;
    std::string secret;
    std::string public_key_pem;
};

// Builds a JWT payload JSON object from claims (for sign_jwt(claims, options)).
struct JwtSignOptions {
    std::string alg{"HS256"};
    std::string kid;
    std::string typ{"JWT"};
    std::string secret;          // HS256/384/512
    std::string private_key_pem; // RS*/PS*/ES*/EdDSA
};

// Verification configuration shared by server middleware, OAuth2/OIDC and
// direct callers. HTTP token extraction/lookup/skip hooks are middleware
// concerns and live in middleware/auth/jwt.h.
struct JwtConfig {
    // Allowed JWS algorithms. An unknown or disallowed token algorithm is
    // rejected even if the signature would pass.
    std::vector<std::string> algorithms{"HS256"};
    // HS256/384/512 shared secret (single-key legacy configuration).
    std::string secret;
    // PEM public key (or certificate) for RS*/PS*/ES*/EdDSA.
    std::string public_key_pem;
    // A static JWKS document (RFC 7517). When non-empty it takes precedence
    // over public_key_pem and keys; keys are selected by the token's `kid`
    // (or the single candidate when there is exactly one).
    std::string jwks_json;
    // Claim checks. Empty issuer/audience/audiences/issuers disables them.
    std::string issuer;
    std::string audience;
    std::chrono::seconds leeway{60};
    // Require an exp claim. Tokens without one would otherwise be valid forever.
    bool require_exp{true};
    // Static multi-key list (kid -> secret/public key); consulted after
    // jwks_json/jwks_url and key_resolver.
    std::vector<JwtKey> keys;
    // Additional accepted audiences and issuers (any match passes).
    std::vector<std::string> audiences;
    std::vector<std::string> issuers;
    // Dynamic key lookup from the token's kid/alg (Echo KeyFunc equivalent).
    std::function<std::optional<JwtKey>(std::string_view kid, std::string_view alg)> key_resolver;
    // Remote JWKS endpoint with lazy refresh. Requires jwks_fetcher (for
    // example make_jwks_fetcher() from auth/jwks_fetch.h).
    std::string jwks_url;
    std::chrono::seconds jwks_ttl{300};
    std::chrono::seconds jwks_refresh_interval{30};
    std::size_t jwks_max_bytes{std::size_t{1} << 20};
    JwksFetcher jwks_fetcher;
};

} // namespace simple_http

namespace std {

template <> struct is_error_code_enum<simple_http::JwtErrc> : true_type {};

} // namespace std

#pragma once

// JWT bearer verification (HS256 / RS256 / ES256) for the coroutine-native
// backend, plus scope/role middleware.
//
// This is a verifier, not an authorization server: it validates a compact JWS,
// checks the standard time/issuer/audience claims, and publishes the claims on
// the request. Token issuance, OIDC discovery and JWKS refreshing are separate
// concerns.
//
//     router.use(simple_http::middleware::jwt(simple_http::JwtConfig{
//         .algorithms = {"RS256"},
//         .public_key_pem = read_file("public.pem"),
//         .issuer = "https://issuer.example",
//         .audience = "my-api",
//     }));
//     router.use(simple_http::middleware::require_scope("users:write"));
//
// Enforced properties:
//   * the token's `alg` must be on the configured allowlist; "none" is always
//     rejected;
//   * the signature is verified with OpenSSL (HMAC / RSA-PKCS1 / ECDSA P-256);
//   * HMAC comparison is constant-time;
//   * `exp` is required by default and checked with a small leeway, as are
//     `nbf`, `iss` and `aud` when configured.
//
// Failures are std::error_code values from the "simple_http.jwt" category; the
// verifier never throws.
//
// Gated on glaze (core/glaze_support.h): the header/payload parser uses glaze
// reflection.

#include "simple_http/core/glaze_support.h"

#if SIMPLE_HTTP_HAS_GLAZE

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <openssl/bn.h>
#include <openssl/crypto.h>
#include <openssl/ecdsa.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/pem.h>

#include "simple_http/core/async_types.h"
#include "simple_http/core/base64.h"
#include "simple_http/core/http_date.h"
#include "simple_http/core/http_field.h"
#include "simple_http/core/http_status.h"
#include "simple_http/core/types.h"
#include "simple_http/http/request.h"
#include "simple_http/http/response.h"
#include "simple_http/http/router.h" // Middleware, Next
#include "simple_http/jwks.h"

namespace simple_http {

// Why a token was rejected. The values are stable; compare with
// make_error_code(JwtErrc::...) or directly against the enumerator.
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
};

// Backwards-compatible name from the Asio tree.
using Principal = JwtClaims;

inline const JwtClaims *claims(const Request &req) {
    auto state = req.get_request_state<JwtClaims>();
    return state ? state.get() : nullptr;
}

inline const JwtClaims *principal(const Request &req) { return claims(req); }

struct JwtConfig {
    // Allowed JWS algorithms. An unknown or disallowed token algorithm is
    // rejected even if the signature would pass.
    std::vector<std::string> algorithms{"HS256"};
    // HS256 shared secret.
    std::string secret;
    // PEM public key for RS256 / ES256.
    std::string public_key_pem;
    // A static JWKS document (RFC 7517). When non-empty it takes precedence
    // over public_key_pem and keys are selected by the token's `kid` (or the
    // single key when there is exactly one).
    std::string jwks_json;
    // Claim checks. Empty issuer/audience disables that check.
    std::string issuer;
    std::string audience;
    std::chrono::seconds leeway{60};
    // Require an exp claim. Tokens without one would otherwise be valid forever.
    bool require_exp{true};
    // Where the compact JWS arrives, and the scheme to strip.
    std::string header_name{field::authorization};
    std::string scheme{"Bearer"};
    // When true, a request without the header passes through anonymously;
    // require_scope/require_role can still reject it later. An invalid token is
    // always 401.
    bool optional{false};
};

namespace jwt_detail {

struct Header {
    std::string alg;
    std::string typ;
    std::string kid;
    std::optional<std::vector<std::string>> crit;
};

struct Payload {
    std::string sub;
    std::string scope; // space-separated OAuth scope string
    std::vector<std::string> roles;
    std::string iss;
    std::string aud;
    std::optional<std::int64_t> exp;
    std::optional<std::int64_t> nbf;
    std::int64_t iat{0};
};

inline std::vector<std::string> split_space(std::string_view value) {
    std::vector<std::string> out;
    std::size_t pos = 0;
    while (pos < value.size()) {
        while (pos < value.size() && (value[pos] == ' ' || value[pos] == '\t')) {
            ++pos;
        }
        const std::size_t start = pos;
        while (pos < value.size() && value[pos] != ' ' && value[pos] != '\t') {
            ++pos;
        }
        if (pos > start) {
            out.emplace_back(value.substr(start, pos - start));
        }
    }
    return out;
}

inline bool allowed_algorithm(const JwtConfig &config, std::string_view alg) {
    for (const auto &allowed : config.algorithms) {
        if (allowed == alg) {
            return true;
        }
    }
    return false;
}

inline bool supported_algorithm(std::string_view alg) { return alg == "HS256" || alg == "RS256" || alg == "ES256"; }

inline bool verify_hmac(std::string_view secret, std::string_view input, std::string_view signature) {
    std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
    unsigned int length = 0;
    if (!HMAC(EVP_sha256(), secret.data(), static_cast<int>(secret.size()),
              reinterpret_cast<const unsigned char *>(input.data()), input.size(), digest.data(), &length)) {
        return false;
    }
    return constant_time_equal(std::string_view{reinterpret_cast<const char *>(digest.data()), length}, signature);
}

using SharedKey = std::shared_ptr<EVP_PKEY>;

inline SharedKey load_public_key(const std::string &pem) {
    BIO *bio = BIO_new_mem_buf(pem.data(), static_cast<int>(pem.size()));
    if (!bio) {
        return nullptr;
    }
    EVP_PKEY *key = PEM_read_bio_PUBKEY(bio, nullptr, nullptr, nullptr);
    BIO_free(bio);
    return SharedKey(key, EVP_PKEY_free);
}

inline bool verify_openssl(EVP_PKEY *key, std::string_view input, std::string_view signature) {
    if (!key) {
        return false;
    }
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    if (!ctx) {
        return false;
    }
    bool ok = false;
    if (EVP_DigestVerifyInit(ctx, nullptr, EVP_sha256(), nullptr, key) == 1 &&
        EVP_DigestVerifyUpdate(ctx, input.data(), input.size()) == 1) {
        ok = EVP_DigestVerifyFinal(ctx, reinterpret_cast<const unsigned char *>(signature.data()), signature.size()) ==
             1;
    }
    EVP_MD_CTX_free(ctx);
    return ok;
}

// JWS ES256 signs the raw 32-byte R || 32-byte S pair; OpenSSL's EVP verifier
// expects a DER-encoded ECDSA_SIG. Convert before verifying.
inline std::string ecdsa_raw_to_der(std::string_view raw) {
    if (raw.size() != 64) {
        return {};
    }
    BIGNUM *r = BN_bin2bn(reinterpret_cast<const unsigned char *>(raw.data()), 32, nullptr);
    BIGNUM *s = BN_bin2bn(reinterpret_cast<const unsigned char *>(raw.data() + 32), 32, nullptr);
    if (!r || !s) {
        BN_free(r);
        BN_free(s);
        return {};
    }
    ECDSA_SIG *sig = ECDSA_SIG_new();
    if (!sig) {
        BN_free(r);
        BN_free(s);
        return {};
    }
    if (ECDSA_SIG_set0(sig, r, s) != 1) {
        BN_free(r);
        BN_free(s);
        ECDSA_SIG_free(sig);
        return {};
    }
    unsigned char *der = nullptr;
    const int length = i2d_ECDSA_SIG(sig, &der);
    std::string out;
    if (length > 0) {
        out.assign(reinterpret_cast<const char *>(der), static_cast<std::size_t>(length));
    }
    OPENSSL_free(der);
    ECDSA_SIG_free(sig);
    return out;
}

inline bool is_ec_p256(EVP_PKEY *key) {
    if (key == nullptr || EVP_PKEY_is_a(key, "EC") != 1) {
        return false;
    }
    std::array<char, 64> group{};
    std::size_t group_len = 0;
    if (EVP_PKEY_get_utf8_string_param(key, OSSL_PKEY_PARAM_GROUP_NAME, group.data(), group.size(), &group_len) != 1) {
        return false;
    }
    return std::string_view{group.data(), group_len} == "prime256v1";
}

inline bool verify_signature(std::string_view secret, EVP_PKEY *public_key, std::string_view alg,
                             std::string_view input, std::string_view signature) {
    if (alg == "HS256") {
        return !secret.empty() && verify_hmac(secret, input, signature);
    }
    if (alg == "RS256") {
        return public_key != nullptr && EVP_PKEY_is_a(public_key, "RSA") == 1 &&
               verify_openssl(public_key, input, signature);
    }
    if (alg == "ES256") {
        const std::string der = ecdsa_raw_to_der(signature);
        return is_ec_p256(public_key) && !der.empty() && verify_openssl(public_key, input, der);
    }
    return false;
}

inline bool has_scope(const JwtClaims &identity, std::string_view scope) {
    for (const auto &candidate : identity.scopes) {
        if (candidate == scope) {
            return true;
        }
    }
    return false;
}

inline bool has_role(const JwtClaims &identity, std::string_view role) {
    for (const auto &candidate : identity.roles) {
        if (candidate == role) {
            return true;
        }
    }
    return false;
}

// Splits a compact JWS into its three base64url segments. Returns false for
// anything other than exactly two dots with all three parts non-empty.
struct Parts {
    std::string_view header;
    std::string_view payload;
    std::string_view signature;
    std::size_t signing_end{0}; // offset of the second dot
};

inline bool split_parts(std::string_view token, Parts &parts) {
    const std::size_t first = token.find('.');
    if (first == std::string_view::npos) {
        return false;
    }
    const std::size_t second = token.find('.', first + 1);
    if (second == std::string_view::npos || token.find('.', second + 1) != std::string_view::npos) {
        return false;
    }
    parts.header = token.substr(0, first);
    parts.payload = token.substr(first + 1, second - first - 1);
    parts.signature = token.substr(second + 1);
    parts.signing_end = second;
    return !parts.header.empty() && !parts.payload.empty() && !parts.signature.empty();
}

} // namespace jwt_detail

// A verifier built once from a config: the PEM key is loaded and the JWKS
// document parsed in the constructor, not per request. Instances are read-only
// and safe to share between connections.
class JwtVerifier {
  public:
    explicit JwtVerifier(JwtConfig config) : m_config(std::move(config)) {
        if (!m_config.public_key_pem.empty()) {
            m_public_key = jwt_detail::load_public_key(m_config.public_key_pem);
        }
        m_jwks_configured = !m_config.jwks_json.empty();
        if (m_jwks_configured) {
            if (auto parsed = Jwks::parse(m_config.jwks_json)) {
                m_jwks = std::make_shared<Jwks>(std::move(*parsed));
            } else {
                m_jwks = std::make_shared<Jwks>(); // reject with key_unavailable
            }
        }
    }

    [[nodiscard]] const JwtConfig &config() const noexcept { return m_config; }

    // Verifies a compact JWS. `now` is Unix seconds; callers that need a
    // deterministic clock (tests) pass it explicitly.
    [[nodiscard]] Result<JwtClaims> verify(std::string_view token, std::int64_t now) const {
        const auto reject = [](JwtErrc err) { return Result<JwtClaims>{make_error_code(err), JwtClaims{}}; };

        jwt_detail::Parts parts;
        if (!jwt_detail::split_parts(token, parts)) {
            return reject(JwtErrc::malformed);
        }

        // Strict decoding: a token with trailing junk must not verify as the
        // same compact JWS another implementation would reject.
        const auto header_json = base64_url_decode_strict(parts.header);
        const auto payload_json = base64_url_decode_strict(parts.payload);
        const auto signature = base64_url_decode_strict(parts.signature);
        if (!header_json || !payload_json || !signature || header_json->empty() || payload_json->empty()) {
            return reject(JwtErrc::malformed);
        }

        // Real tokens carry claims this verifier does not need (`jti`, `azp`,
        // `nonce`, ...) and headers such as `cty`/`x5c`. Rejecting unknown keys
        // would reject valid tokens; every key that matters is checked below.
        constexpr detail::StrictJwtJsonOpts jwt_opts{};
        jwt_detail::Header header{};
        jwt_detail::Payload payload{};
        if (glz::read<jwt_opts>(header, *header_json)) {
            return reject(JwtErrc::malformed);
        }
        if (header.crit.has_value()) {
            return reject(JwtErrc::malformed);
        }
        if (glz::read<jwt_opts>(payload, *payload_json)) {
            return reject(JwtErrc::malformed);
        }

        if (header.alg == "none" || !jwt_detail::allowed_algorithm(m_config, header.alg) ||
            !jwt_detail::supported_algorithm(header.alg)) {
            return reject(JwtErrc::disallowed_algorithm);
        }

        std::string_view secret = m_config.secret;
        EVP_PKEY *signing_key = m_public_key.get();
        if (m_jwks_configured) {
            if (!m_jwks || m_jwks->empty()) {
                return reject(JwtErrc::key_unavailable);
            }
            const JwkKey *key = m_jwks->find(header.kid, header.alg);
            if (!key) {
                return reject(JwtErrc::unknown_key);
            }
            if (!key->secret.empty()) {
                secret = key->secret;
                signing_key = nullptr;
            } else {
                secret = {};
                signing_key = key->public_key.get();
            }
        }
        if (!jwt_detail::verify_signature(secret, signing_key, header.alg, token.substr(0, parts.signing_end),
                                          *signature)) {
            return reject(JwtErrc::invalid_signature);
        }

        // A negative leeway is meaningless and would wrap to 2^64-1 when cast
        // to unsigned, disabling the time checks entirely. Clamp to zero.
        const std::int64_t leeway_seconds = m_config.leeway.count();
        const std::uint64_t leeway = leeway_seconds > 0 ? static_cast<std::uint64_t>(leeway_seconds) : std::uint64_t{0};
        if (m_config.require_exp && !payload.exp.has_value()) {
            return reject(JwtErrc::missing_exp);
        }
        // Differences, not sums: `exp`/`nbf` are attacker-controlled, and
        // `exp + leeway` can overflow. Unsigned subtraction of the two values
        // yields the correct positive distance even at the int64 extremes.
        if (payload.exp.has_value() && now >= *payload.exp) {
            const auto elapsed = static_cast<std::uint64_t>(now) - static_cast<std::uint64_t>(*payload.exp);
            // RFC 7519 §4.1.4: current time must be before exp. With no
            // leeway even now == exp is expired.
            if ((leeway == 0 && elapsed == 0) || elapsed > leeway) {
                return reject(JwtErrc::expired);
            }
        }
        if (payload.nbf.has_value() && *payload.nbf > now) {
            const auto early = static_cast<std::uint64_t>(*payload.nbf) - static_cast<std::uint64_t>(now);
            if (early > leeway) {
                return reject(JwtErrc::not_yet_valid);
            }
        }
        if (!m_config.issuer.empty() && payload.iss != m_config.issuer) {
            return reject(JwtErrc::issuer_mismatch);
        }
        if (!m_config.audience.empty() && payload.aud != m_config.audience) {
            return reject(JwtErrc::audience_mismatch);
        }

        JwtClaims claims{payload.sub,
                         payload.iss,
                         payload.aud,
                         jwt_detail::split_space(payload.scope),
                         payload.roles,
                         payload.exp.value_or(0),
                         payload.nbf.value_or(0),
                         payload.iat};
        return Result<JwtClaims>{Error{}, std::move(claims)};
    }

  private:
    JwtConfig m_config;
    jwt_detail::SharedKey m_public_key;
    std::shared_ptr<Jwks> m_jwks;
    bool m_jwks_configured{false};
};

// One-shot convenience wrapper: builds a verifier for this call. Middleware
// constructs the verifier once instead, so per-request PEM parsing is avoided.
inline Result<JwtClaims> verify_jwt(std::string_view token, const JwtConfig &config, std::int64_t now = now_unix()) {
    const JwtVerifier verifier(config);
    return verifier.verify(token, now);
}

namespace middleware {

// Writes the 401/403 JSON body and the RFC 6750 challenge. `challenge` is the
// WWW-Authenticate value: a plain "Bearer" when credentials were absent
// (RFC 6750 §3.1 says not to include an error code then), otherwise the
// matching error code. The message comes from the fixed library error
// category, so it needs no JSON escaping.
inline capy::task<void> jwt_reject(Response &res, int code, std::string_view message, std::string_view challenge) {
    if (!challenge.empty()) {
        res.header(std::string{field::www_authenticate}, std::string{challenge});
    }
    res.status(code).content_type("application/json");
    std::string body = "{\"code\":\"";
    body += code == status::unauthorized ? "unauthorized" : "forbidden";
    body += "\",\"message\":\"";
    body += message;
    body += "\"}";
    co_await res.send(std::move(body));
}

// Verifies the bearer token and publishes JwtClaims on the request. The
// verifier (PEM key import, JWKS parse) is built once, when the middleware is
// constructed.
inline Middleware jwt(JwtConfig config = {}) {
    auto verifier = std::make_shared<JwtVerifier>(config);
    std::string header_name = config.header_name;
    std::string scheme = config.scheme;
    const bool optional = config.optional;

    return [verifier = std::move(verifier), header_name = std::move(header_name), scheme = std::move(scheme),
            optional](Request &req, Response &res, Next next) -> capy::task<void> {
        const auto header = req.header(header_name);
        if (!header) {
            if (optional) {
                co_await next();
            } else {
                co_await jwt_reject(res, status::unauthorized, "missing bearer token", "Bearer");
            }
            co_return;
        }

        std::string_view token = *header;
        if (!scheme.empty()) {
            const std::string prefix = scheme + " ";
            if (token.size() <= prefix.size() || !iequals_ci(token.substr(0, prefix.size()), prefix)) {
                co_await jwt_reject(res, status::unauthorized, "invalid authorization scheme", "Bearer");
                co_return;
            }
            token.remove_prefix(prefix.size());
        }

        auto result = verifier->verify(token, now_unix());
        auto &[ec, verified] = result;
        if (ec) {
            co_await jwt_reject(res, status::unauthorized, ec.message(), "Bearer error=\"invalid_token\"");
            co_return;
        }
        req.set_request_state(std::make_shared<JwtClaims>(std::move(verified)));
        co_await next();
    };
}

inline Middleware require_scope(std::string scope) {
    return [scope = std::move(scope)](Request &req, Response &res, Next next) -> capy::task<void> {
        const JwtClaims *identity = claims(req);
        if (!identity) {
            co_await jwt_reject(res, status::unauthorized, "authentication required", "Bearer");
            co_return;
        }
        if (!jwt_detail::has_scope(*identity, scope)) {
            co_await jwt_reject(res, status::forbidden, "insufficient scope", "Bearer error=\"insufficient_scope\"");
            co_return;
        }
        co_await next();
    };
}

inline Middleware require_role(std::string role) {
    return [role = std::move(role)](Request &req, Response &res, Next next) -> capy::task<void> {
        const JwtClaims *identity = claims(req);
        if (!identity) {
            co_await jwt_reject(res, status::unauthorized, "authentication required", "Bearer");
            co_return;
        }
        if (!jwt_detail::has_role(*identity, role)) {
            co_await jwt_reject(res, status::forbidden, "insufficient role", "Bearer error=\"insufficient_scope\"");
            co_return;
        }
        co_await next();
    };
}

} // namespace middleware

} // namespace simple_http

namespace std {

template <> struct is_error_code_enum<simple_http::JwtErrc> : true_type {};

} // namespace std

#endif // SIMPLE_HTTP_HAS_GLAZE

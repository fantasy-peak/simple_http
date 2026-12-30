#pragma once

// JWT bearer verification and issuance for the coroutine-native backend, plus
// scope/role middleware.
//
// Verification covers the Go framework / golang-jwt common algorithm set:
// HS256/384/512, RS256/384/512, PS256/384/512, ES256/384/512 and EdDSA
// (Ed25519/Ed448). Keys come from a static secret/public key, a key list,
// a static JWKS document, an explicit `kid` resolver, or a JWKS URL with lazy
// refresh (TTL + unknown-kid refresh with a cooldown; refresh uses
// `jwks_fetcher`, e.g. make_jwks_fetcher() in jwks_fetch.h).
//
// Token extraction supports Echo-style TokenLookup specs
// (`header:Authorization:Bearer ,cookie:jwt,query:token`), a custom Skip
// predicate, an ErrorHandler hook, and an optional anonymous mode.
//
// Issuance is provided by JwtSigner / sign_jwt() for the same algorithm set
// with PEM private keys or HMAC secrets.
//
// The middleware entry points (jwt(), require_scope(), require_role()) live in
// middleware/jwt.h; this header carries the verifier/signer primitives shared
// with OAuth2/OIDC and other callers.
//
//     router.use(simple_http::middleware::jwt(simple_http::JwtConfig{
//         .algorithms = {"RS256"},
//         .public_key_pem = read_file("public.pem"),
//         .issuer = "https://issuer.example",
//         .audience = "my-api",
//     }));
//     router.use(simple_http::middleware::require_scope("users:write"));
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
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

#include <openssl/bn.h>
#include <openssl/core_names.h>
#include <openssl/crypto.h>
#include <openssl/ecdsa.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/pem.h>
#include <openssl/rsa.h>
#include <openssl/x509.h>

#include "simple_http/core/async_types.h"
#include "simple_http/core/base64.h"
#include "simple_http/core/http_date.h"
#include "simple_http/core/http_field.h"
#include "simple_http/core/http_status.h"
#include "simple_http/core/json_escape.h"
#include "simple_http/core/types.h"
#include "simple_http/detail/auth.h"
#include "simple_http/http/handler_types.h" // Middleware, Next
#include "simple_http/http/request.h"
#include "simple_http/http/response.h"
#include "simple_http/jwks.h"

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

inline const JwtClaims *claims(const Request &req) {
    auto state = req.get_request_state<JwtClaims>();
    return state ? state.get() : nullptr;
}

inline const JwtClaims *principal(const Request &req) { return claims(req); }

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

using JwksFetcher =
    std::function<capy::task<Result<std::string>>(Request &, std::string_view url, std::size_t max_bytes)>;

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
    // Where the compact JWS arrives, and the scheme to strip. Used when
    // token_lookup is empty.
    std::string header_name{field::authorization};
    std::string scheme{"Bearer"};
    // When true, a request without credentials passes through anonymously;
    // require_scope/require_role can still reject it later. An invalid token is
    // always 401.
    bool optional{false};

    // --- extended configuration (Go framework parity) ----------------------
    // Static multi-key list (kid -> secret/public key); consulted after
    // jwks_json/jwks_url and key_resolver.
    std::vector<JwtKey> keys;
    // Echo-style lookup spec; when non-empty overrides header_name/scheme.
    // Example: "header:Authorization:Bearer ,cookie:jwt,query:token".
    std::string token_lookup;
    // Additional accepted audiences and issuers (any match passes).
    std::vector<std::string> audiences;
    std::vector<std::string> issuers;
    // Dynamic key lookup from the token's kid/alg (Echo KeyFunc equivalent).
    std::function<std::optional<JwtKey>(std::string_view kid, std::string_view alg)> key_resolver;
    // Remote JWKS endpoint with lazy refresh. Requires jwks_fetcher (for
    // example make_jwks_fetcher() from jwks_fetch.h).
    std::string jwks_url;
    std::chrono::seconds jwks_ttl{300};
    std::chrono::seconds jwks_refresh_interval{30};
    std::size_t jwks_max_bytes{std::size_t{1} << 20};
    JwksFetcher jwks_fetcher;
    // Per-request bypass (Echo Skipper / Fiber Next).
    AuthSkip skip;
    // Custom failure response. Return true if the hook wrote the response.
    AuthErrorHandler error_handler;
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
    std::optional<std::variant<std::string, std::vector<std::string>>> aud;
    // NumericDate (RFC 7519 §2) is a JSON number and may be fractional; keep
    // the parsed number and convert to whole seconds when validating/claiming.
    std::optional<double> exp;
    std::optional<double> nbf;
    std::optional<double> iat;
    std::string jti;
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

inline std::vector<std::string> claim_audiences(const Payload &payload) {
    if (!payload.aud.has_value()) {
        return {};
    }
    if (const auto *single = std::get_if<std::string>(&*payload.aud)) {
        return {*single};
    }
    return std::get<std::vector<std::string>>(*payload.aud);
}

// JSON NumericDate (RFC 7519 §2) is a number and may be fractional. Convert a
// parsed value to whole seconds; ceil keeps integer-`now` comparisons aligned
// with sub-second semantics (a fractional exp stays valid through its second,
// a fractional nbf is not valid until that second completes). Out-of-range
// values saturate so the existing unsigned-difference checks stay overflow-free.
inline bool numeric_date_to_seconds(double value, std::int64_t &out) noexcept {
    if (!std::isfinite(value)) {
        return false;
    }
    constexpr double kTwoTo63 = 9223372036854775808.0;
    if (value >= kTwoTo63) {
        out = std::numeric_limits<std::int64_t>::max();
        return true;
    }
    if (value <= -kTwoTo63) {
        out = std::numeric_limits<std::int64_t>::min();
        return true;
    }
    out = static_cast<std::int64_t>(std::ceil(value));
    return true;
}

inline bool numeric_dates(const Payload &payload, std::int64_t &expires_unix, std::int64_t &not_before_unix,
                          std::int64_t &issued_at_unix) noexcept {
    expires_unix = 0;
    not_before_unix = 0;
    issued_at_unix = 0;
    if (payload.exp.has_value() && !numeric_date_to_seconds(*payload.exp, expires_unix)) {
        return false;
    }
    if (payload.nbf.has_value() && !numeric_date_to_seconds(*payload.nbf, not_before_unix)) {
        return false;
    }
    if (payload.iat.has_value() && !numeric_date_to_seconds(*payload.iat, issued_at_unix)) {
        return false;
    }
    return true;
}

inline JwtClaims make_claims(const Payload &payload, std::string_view raw_payload_json, std::int64_t expires_unix,
                             std::int64_t not_before_unix, std::int64_t issued_at_unix) {
    const auto audiences = claim_audiences(payload);
    JwtClaims verified;
    verified.subject = payload.sub;
    verified.issuer = payload.iss;
    verified.audience = audiences.empty() ? std::string{} : audiences.front();
    verified.audiences = audiences;
    verified.scopes = split_space(payload.scope);
    verified.roles = payload.roles;
    verified.expires_unix = expires_unix;
    verified.not_before_unix = not_before_unix;
    verified.issued_at_unix = issued_at_unix;
    verified.jti = payload.jti;
    verified.raw_payload_json = std::string{raw_payload_json};
    return verified;
}

// Rebuilds JwtClaims from a payload JSON that was already signature- and
// claim-verified (for example one persisted in an OIDC session). The input
// must never be an unverified token payload.
inline std::optional<JwtClaims> claims_from_verified_payload_json(std::string_view payload_json) {
    constexpr detail::StrictJwtJsonOpts opts{};
    Payload payload{};
    if (glz::read<opts>(payload, payload_json)) {
        return std::nullopt;
    }
    std::int64_t expires_unix = 0;
    std::int64_t not_before_unix = 0;
    std::int64_t issued_at_unix = 0;
    if (!numeric_dates(payload, expires_unix, not_before_unix, issued_at_unix)) {
        return std::nullopt;
    }
    return make_claims(payload, payload_json, expires_unix, not_before_unix, issued_at_unix);
}

inline bool allowed_algorithm(const JwtConfig &config, std::string_view alg) {
    for (const auto &allowed : config.algorithms) {
        if (allowed == alg) {
            return true;
        }
    }
    return false;
}

inline bool supported_algorithm(std::string_view alg) {
    return alg == "HS256" || alg == "HS384" || alg == "HS512" || alg == "RS256" || alg == "RS384" || alg == "RS512" ||
           alg == "PS256" || alg == "PS384" || alg == "PS512" || alg == "ES256" || alg == "ES384" || alg == "ES512" ||
           alg == "EdDSA";
}

inline bool hmac_algorithm(std::string_view alg) { return alg == "HS256" || alg == "HS384" || alg == "HS512"; }

inline bool rsa_algorithm(std::string_view alg) {
    return alg == "RS256" || alg == "RS384" || alg == "RS512" || alg == "PS256" || alg == "PS384" || alg == "PS512";
}

inline bool pss_algorithm(std::string_view alg) { return alg == "PS256" || alg == "PS384" || alg == "PS512"; }

inline bool ecdsa_algorithm(std::string_view alg) { return alg == "ES256" || alg == "ES384" || alg == "ES512"; }

inline bool eddsa_algorithm(std::string_view alg) { return alg == "EdDSA"; }

inline const EVP_MD *jws_md(std::string_view alg) {
    if (alg.ends_with("256")) {
        return EVP_sha256();
    }
    if (alg.ends_with("384")) {
        return EVP_sha384();
    }
    if (alg.ends_with("512")) {
        return EVP_sha512();
    }
    return nullptr;
}

inline std::size_t ecdsa_component_bytes(std::string_view alg) {
    if (alg == "ES256") {
        return 32;
    }
    if (alg == "ES384") {
        return 48;
    }
    if (alg == "ES512") {
        return 66;
    }
    return 0;
}

inline std::string_view ec_curve_for_alg(std::string_view alg) {
    if (alg == "ES256") {
        return "prime256v1";
    }
    if (alg == "ES384") {
        return "secp384r1";
    }
    if (alg == "ES512") {
        return "secp521r1";
    }
    return {};
}

using SharedKey = std::shared_ptr<EVP_PKEY>;

inline SharedKey load_public_key(const std::string &pem) {
    BIO *bio = BIO_new_mem_buf(pem.data(), static_cast<int>(pem.size()));
    if (!bio) {
        return nullptr;
    }
    EVP_PKEY *key = PEM_read_bio_PUBKEY(bio, nullptr, nullptr, nullptr);
    BIO_free(bio);
    if (!key) {
        // Accept a PEM certificate as Go's tls/x509 key loaders do.
        bio = BIO_new_mem_buf(pem.data(), static_cast<int>(pem.size()));
        if (!bio) {
            return nullptr;
        }
        X509 *cert = PEM_read_bio_X509(bio, nullptr, nullptr, nullptr);
        BIO_free(bio);
        if (cert) {
            key = X509_get_pubkey(cert);
            X509_free(cert);
        }
    }
    return SharedKey(key, EVP_PKEY_free);
}

inline SharedKey load_private_key(const std::string &pem) {
    BIO *bio = BIO_new_mem_buf(pem.data(), static_cast<int>(pem.size()));
    if (!bio) {
        return nullptr;
    }
    EVP_PKEY *key = PEM_read_bio_PrivateKey(bio, nullptr, nullptr, nullptr);
    BIO_free(bio);
    return SharedKey(key, EVP_PKEY_free);
}

inline std::string key_curve_label(EVP_PKEY *key) {
    if (!key) {
        return {};
    }
    if (EVP_PKEY_is_a(key, "ED25519") == 1) {
        return "Ed25519";
    }
    if (EVP_PKEY_is_a(key, "ED448") == 1) {
        return "Ed448";
    }
    return jwks_detail::ec_group_name(key);
}

inline bool key_matches_alg(EVP_PKEY *key, std::string_view crv, std::string_view alg) {
    if (!key) {
        return false;
    }
    if (rsa_algorithm(alg)) {
        return EVP_PKEY_is_a(key, "RSA") == 1;
    }
    if (ecdsa_algorithm(alg)) {
        return crv == ec_curve_for_alg(alg);
    }
    if (eddsa_algorithm(alg)) {
        return crv == "Ed25519" || crv == "Ed448";
    }
    return false;
}

inline bool verify_hmac(std::string_view secret, std::string_view alg, std::string_view input,
                        std::string_view signature) {
    const EVP_MD *md = jws_md(alg);
    if (!md || secret.empty()) {
        return false;
    }
    std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
    unsigned int length = 0;
    if (!HMAC(md, secret.data(), static_cast<int>(secret.size()), reinterpret_cast<const unsigned char *>(input.data()),
              input.size(), digest.data(), &length)) {
        return false;
    }
    return constant_time_equal(std::string_view{reinterpret_cast<const char *>(digest.data()), length}, signature);
}

// JWS ECDSA signatures are the raw fixed-width R || S pair; OpenSSL's EVP
// verifier expects a DER-encoded ECDSA_SIG. Convert in both directions.
inline std::string ecdsa_raw_to_der(std::string_view raw, std::size_t component) {
    if (component == 0 || raw.size() != component * 2) {
        return {};
    }
    BIGNUM *r = BN_bin2bn(reinterpret_cast<const unsigned char *>(raw.data()), static_cast<int>(component), nullptr);
    BIGNUM *s = BN_bin2bn(reinterpret_cast<const unsigned char *>(raw.data() + component), static_cast<int>(component),
                          nullptr);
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

inline std::string ecdsa_der_to_raw(std::string_view der, std::size_t component) {
    if (component == 0) {
        return {};
    }
    const unsigned char *cursor = reinterpret_cast<const unsigned char *>(der.data());
    ECDSA_SIG *sig = d2i_ECDSA_SIG(nullptr, &cursor, static_cast<long>(der.size()));
    if (!sig) {
        return {};
    }
    const BIGNUM *r = nullptr;
    const BIGNUM *s = nullptr;
    ECDSA_SIG_get0(sig, &r, &s);
    std::string raw(component * 2, '\0');
    const bool ok = BN_bn2binpad(r, reinterpret_cast<unsigned char *>(raw.data()), static_cast<int>(component)) ==
                        static_cast<int>(component) &&
                    BN_bn2binpad(s, reinterpret_cast<unsigned char *>(raw.data() + component),
                                 static_cast<int>(component)) == static_cast<int>(component);
    ECDSA_SIG_free(sig);
    return ok ? raw : std::string{};
}

inline bool verify_evp(EVP_PKEY *key, std::string_view alg, std::string_view input, std::string_view signature) {
    if (!key) {
        return false;
    }
    if (eddsa_algorithm(alg)) {
        EVP_MD_CTX *ctx = EVP_MD_CTX_new();
        if (!ctx) {
            return false;
        }
        const bool ok =
            EVP_DigestVerifyInit(ctx, nullptr, nullptr, nullptr, key) == 1 &&
            EVP_DigestVerify(ctx, reinterpret_cast<const unsigned char *>(signature.data()), signature.size(),
                             reinterpret_cast<const unsigned char *>(input.data()), input.size()) == 1;
        EVP_MD_CTX_free(ctx);
        return ok;
    }
    const EVP_MD *md = jws_md(alg);
    if (!md) {
        return false;
    }
    std::string der;
    std::string_view verified_signature = signature;
    if (ecdsa_algorithm(alg)) {
        der = ecdsa_raw_to_der(signature, ecdsa_component_bytes(alg));
        if (der.empty()) {
            return false;
        }
        verified_signature = der;
    }
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    if (!ctx) {
        return false;
    }
    EVP_PKEY_CTX *pctx = nullptr;
    bool ok = EVP_DigestVerifyInit(ctx, &pctx, md, nullptr, key) == 1;
    if (ok && pss_algorithm(alg)) {
        ok = pctx != nullptr && EVP_PKEY_CTX_set_rsa_padding(pctx, RSA_PKCS1_PSS_PADDING) > 0 &&
             EVP_PKEY_CTX_set_rsa_pss_saltlen(pctx, EVP_MD_get_size(md)) > 0 &&
             EVP_PKEY_CTX_set_rsa_mgf1_md(pctx, md) > 0;
    } else if (ok && rsa_algorithm(alg) && pctx != nullptr) {
        ok = EVP_PKEY_CTX_set_rsa_padding(pctx, RSA_PKCS1_PADDING) > 0;
    }
    if (ok) {
        ok = EVP_DigestVerifyUpdate(ctx, input.data(), input.size()) == 1 &&
             EVP_DigestVerifyFinal(ctx, reinterpret_cast<const unsigned char *>(verified_signature.data()),
                                   verified_signature.size()) == 1;
    }
    EVP_MD_CTX_free(ctx);
    return ok;
}

inline bool verify_signature(std::string_view secret, EVP_PKEY *public_key, std::string_view crv, std::string_view alg,
                             std::string_view input, std::string_view signature) {
    if (hmac_algorithm(alg)) {
        return verify_hmac(secret, alg, input, signature);
    }
    if (!key_matches_alg(public_key, crv, alg)) {
        return false;
    }
    return verify_evp(public_key, alg, input, signature);
}

inline bool sign_bytes(std::string_view secret, EVP_PKEY *private_key, std::string_view crv, std::string_view alg,
                       std::string_view input, std::string &signature) {
    if (hmac_algorithm(alg)) {
        const EVP_MD *md = jws_md(alg);
        if (!md || secret.empty()) {
            return false;
        }
        std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
        unsigned int length = 0;
        if (!HMAC(md, secret.data(), static_cast<int>(secret.size()),
                  reinterpret_cast<const unsigned char *>(input.data()), input.size(), digest.data(), &length)) {
            return false;
        }
        signature.assign(reinterpret_cast<const char *>(digest.data()), length);
        return true;
    }
    if (!key_matches_alg(private_key, crv, alg)) {
        return false;
    }
    if (eddsa_algorithm(alg)) {
        EVP_MD_CTX *ctx = EVP_MD_CTX_new();
        if (!ctx) {
            return false;
        }
        const int max_len = EVP_PKEY_get_size(private_key);
        if (max_len <= 0 || EVP_DigestSignInit(ctx, nullptr, nullptr, nullptr, private_key) != 1) {
            EVP_MD_CTX_free(ctx);
            return false;
        }
        signature.assign(static_cast<std::size_t>(max_len), '\0');
        std::size_t length = signature.size();
        const bool ok = EVP_DigestSign(ctx, reinterpret_cast<unsigned char *>(signature.data()), &length,
                                       reinterpret_cast<const unsigned char *>(input.data()), input.size()) == 1;
        EVP_MD_CTX_free(ctx);
        if (ok) {
            signature.resize(length);
        }
        return ok;
    }
    const EVP_MD *md = jws_md(alg);
    if (!md) {
        return false;
    }
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    if (!ctx) {
        return false;
    }
    EVP_PKEY_CTX *pctx = nullptr;
    bool ok = EVP_DigestSignInit(ctx, &pctx, md, nullptr, private_key) == 1;
    if (ok && pss_algorithm(alg)) {
        ok = pctx != nullptr && EVP_PKEY_CTX_set_rsa_padding(pctx, RSA_PKCS1_PSS_PADDING) > 0 &&
             EVP_PKEY_CTX_set_rsa_pss_saltlen(pctx, EVP_MD_get_size(md)) > 0 &&
             EVP_PKEY_CTX_set_rsa_mgf1_md(pctx, md) > 0;
    } else if (ok && rsa_algorithm(alg) && pctx != nullptr) {
        ok = EVP_PKEY_CTX_set_rsa_padding(pctx, RSA_PKCS1_PADDING) > 0;
    }
    std::string raw;
    if (ok && EVP_DigestSignUpdate(ctx, input.data(), input.size()) == 1) {
        std::size_t length = 0;
        if (EVP_DigestSignFinal(ctx, nullptr, &length) == 1) {
            raw.resize(length);
            if (EVP_DigestSignFinal(ctx, reinterpret_cast<unsigned char *>(raw.data()), &length) == 1) {
                raw.resize(length);
            } else {
                ok = false;
            }
        } else {
            ok = false;
        }
    } else {
        ok = false;
    }
    EVP_MD_CTX_free(ctx);
    if (!ok) {
        return false;
    }
    if (ecdsa_algorithm(alg)) {
        const std::size_t component = ecdsa_component_bytes(alg);
        signature = ecdsa_der_to_raw(raw, component);
        return signature.size() == component * 2;
    }
    signature = std::move(raw);
    return true;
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

struct LoadedKey {
    std::string kid;
    std::string secret;
    SharedKey public_key;
    std::string crv;
};

inline LoadedKey load_jwt_key(const JwtKey &source) {
    LoadedKey out;
    out.kid = source.kid;
    out.secret = source.secret;
    if (!source.public_key_pem.empty()) {
        out.public_key = load_public_key(source.public_key_pem);
        out.crv = key_curve_label(out.public_key.get());
    }
    return out;
}

inline bool loaded_key_matches_alg(const LoadedKey &key, std::string_view alg) {
    if (hmac_algorithm(alg)) {
        return !key.secret.empty();
    }
    return key_matches_alg(key.public_key.get(), key.crv, alg);
}

// Lazy remote JWKS cache. Refreshes on TTL expiry or an explicit force
// (unknown kid), with a minimum interval between attempts. One shared state is
// accessed from every worker thread; requests that arrive while a refresh is
// already running use the cached keys instead of stampeding the endpoint.
class RemoteJwks {
  public:
    RemoteJwks(std::string url, std::size_t max_bytes, std::chrono::seconds ttl, std::chrono::seconds min_interval,
               JwksFetcher fetcher)
        : m_url(std::move(url)), m_max_bytes(max_bytes), m_ttl(ttl), m_min_interval(min_interval),
          m_fetcher(std::move(fetcher)) {}

    [[nodiscard]] std::shared_ptr<const Jwks> snapshot() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_jwks;
    }

    capy::task<Result<std::shared_ptr<const Jwks>>> ensure(Request &req, std::int64_t now, bool force) {
        if (!m_fetcher) {
            co_return Result<std::shared_ptr<const Jwks>>{make_error_code(JwtErrc::key_unavailable), nullptr};
        }
        std::shared_ptr<const Jwks> cached;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            cached = m_jwks;
            const bool fresh =
                cached && m_last_success > 0 && now >= m_last_success && now - m_last_success < m_ttl.count();
            if (!force && fresh) {
                co_return Result<std::shared_ptr<const Jwks>>{Error{}, std::move(cached)};
            }
            if (m_active_refreshes > 0) {
                // A background refresh is already running. Serve cached keys
                // when available; on a cold start (no cache yet) let this
                // request fetch concurrently instead of rejecting a valid token
                // with 401 or blocking the event-loop thread.
                if (cached) {
                    co_return Result<std::shared_ptr<const Jwks>>{Error{}, std::move(cached)};
                }
            } else {
                const bool cooling =
                    m_last_attempt > 0 && now >= m_last_attempt && now - m_last_attempt < m_min_interval.count();
                if (cooling) {
                    // Rate-limit repeated failed refreshes; an in-flight refresh
                    // above is exempt so cold-start waiters still make progress.
                    if (cached) {
                        co_return Result<std::shared_ptr<const Jwks>>{Error{}, std::move(cached)};
                    }
                    co_return Result<std::shared_ptr<const Jwks>>{make_error_code(JwtErrc::key_unavailable), nullptr};
                }
            }
            ++m_active_refreshes;
            m_last_attempt = now;
        }
        struct Reset {
            RemoteJwks *self;
            ~Reset() {
                std::lock_guard<std::mutex> lock(self->m_mutex);
                --self->m_active_refreshes;
            }
        } reset{this};

        auto [ec, body] = co_await m_fetcher(req, m_url, m_max_bytes);
        if (!ec) {
            if (auto parsed = Jwks::parse(body)) {
                auto next = std::make_shared<Jwks>(std::move(*parsed));
                std::lock_guard<std::mutex> lock(m_mutex);
                m_jwks = next;
                m_last_success = now;
            }
        }
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_jwks) {
            co_return Result<std::shared_ptr<const Jwks>>{Error{}, m_jwks};
        }
        co_return Result<std::shared_ptr<const Jwks>>{make_error_code(JwtErrc::key_unavailable), nullptr};
    }

  private:
    std::string m_url;
    std::size_t m_max_bytes{0};
    std::chrono::seconds m_ttl{300};
    std::chrono::seconds m_min_interval{30};
    JwksFetcher m_fetcher;
    mutable std::mutex m_mutex;
    std::shared_ptr<const Jwks> m_jwks;
    std::int64_t m_last_success{0};
    std::int64_t m_last_attempt{0};
    std::size_t m_active_refreshes{0};
};

// Ensures the header JSON is escaped as a JSON string in the payload builder.
inline void append_json_string(std::string &out, std::string_view value) {
    out.push_back('"');
    simple_http::detail::json_escape_into(out, value);
    out.push_back('"');
}

} // namespace jwt_detail

// A verifier built once from a config: PEM keys are loaded and static JWKS
// documents parsed in the constructor, not per request. Instances are
// read-only (remote JWKS state is internally synchronized) and safe to share
// between connections.
class JwtVerifier {
  public:
    explicit JwtVerifier(JwtConfig config) : m_config(std::move(config)) {
        if (!m_config.jwks_json.empty()) {
            m_mode = KeyMode::StaticJwks;
            if (auto parsed = Jwks::parse(m_config.jwks_json)) {
                m_static_jwks = std::make_shared<Jwks>(std::move(*parsed));
            } else {
                m_static_jwks = std::make_shared<Jwks>(); // reject with key_unavailable
            }
        } else if (!m_config.jwks_url.empty()) {
            m_mode = KeyMode::RemoteJwks;
            m_remote =
                std::make_shared<jwt_detail::RemoteJwks>(m_config.jwks_url, m_config.jwks_max_bytes, m_config.jwks_ttl,
                                                         m_config.jwks_refresh_interval, m_config.jwks_fetcher);
        } else if (m_config.key_resolver) {
            m_mode = KeyMode::Resolver;
        } else if (!m_config.keys.empty()) {
            m_mode = KeyMode::Keys;
            for (const auto &key : m_config.keys) {
                auto loaded = jwt_detail::load_jwt_key(key);
                if (loaded.public_key || !loaded.secret.empty()) {
                    m_loaded_keys.push_back(std::move(loaded));
                }
            }
        } else {
            m_mode = KeyMode::Legacy;
            if (!m_config.public_key_pem.empty()) {
                m_public_key = jwt_detail::load_public_key(m_config.public_key_pem);
                m_public_key_crv = jwt_detail::key_curve_label(m_public_key.get());
            }
        }
    }

    [[nodiscard]] const JwtConfig &config() const noexcept { return m_config; }

    // Verifies a compact JWS using the currently loaded keys. `now` is Unix
    // seconds; callers that need a deterministic clock (tests) pass it
    // explicitly. For a remote JWKS configuration this does not fetch; use
    // verify_async() (or the jwt() middleware) to trigger a refresh.
    [[nodiscard]] Result<JwtClaims> verify(std::string_view token, std::int64_t now) const {
        return verify_impl(token, now, m_remote ? m_remote->snapshot() : nullptr);
    }

    // Async variant used by the middleware: refreshes a remote JWKS when the
    // cache is empty/stale or the token names an unknown kid, then verifies.
    capy::task<Result<JwtClaims>> verify_async(Request &req, std::string_view token, std::int64_t now) const {
        if (m_mode != KeyMode::RemoteJwks) {
            co_return verify_impl(token, now, nullptr);
        }
        auto [ec, snapshot] = co_await m_remote->ensure(req, now, /*force=*/false);
        if (ec) {
            co_return Result<JwtClaims>{make_error_code(JwtErrc::key_unavailable), JwtClaims{}};
        }
        auto first = verify_impl(token, now, snapshot);
        if (std::get<0>(first) != make_error_code(JwtErrc::unknown_key)) {
            co_return first;
        }
        auto [refresh_ec, refreshed] = co_await m_remote->ensure(req, now, /*force=*/true);
        if (refresh_ec || !refreshed) {
            co_return first;
        }
        co_return verify_impl(token, now, refreshed);
    }

  private:
    enum class KeyMode { Legacy, Keys, StaticJwks, RemoteJwks, Resolver };

    [[nodiscard]] const jwt_detail::LoadedKey *select_loaded_key(std::string_view kid, std::string_view alg) const {
        const jwt_detail::LoadedKey *candidate = nullptr;
        for (const auto &key : m_loaded_keys) {
            if (!kid.empty()) {
                if (key.kid == kid) {
                    return &key;
                }
                continue;
            }
            if (!jwt_detail::loaded_key_matches_alg(key, alg)) {
                continue;
            }
            if (candidate) {
                return nullptr; // ambiguous: no kid and more than one candidate
            }
            candidate = &key;
        }
        return candidate;
    }

    [[nodiscard]] Result<JwtClaims> verify_impl(std::string_view token, std::int64_t now,
                                                const std::shared_ptr<const Jwks> &remote_jwks) const {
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

        std::string secret;
        EVP_PKEY *verification_key = nullptr;
        std::string crv;
        std::shared_ptr<EVP_PKEY> dynamic_key;
        switch (m_mode) {
        case KeyMode::StaticJwks:
        case KeyMode::RemoteJwks: {
            const std::shared_ptr<const Jwks> &jwks = m_mode == KeyMode::StaticJwks ? m_static_jwks : remote_jwks;
            if (!jwks || jwks->empty()) {
                return reject(JwtErrc::key_unavailable);
            }
            const JwkKey *key = jwks->find(header.kid, header.alg);
            if (!key) {
                return reject(JwtErrc::unknown_key);
            }
            secret = key->secret;
            verification_key = key->public_key.get();
            crv = key->crv;
            break;
        }
        case KeyMode::Resolver: {
            auto resolved = m_config.key_resolver(header.kid, header.alg);
            if (!resolved) {
                return reject(JwtErrc::unknown_key);
            }
            auto loaded = jwt_detail::load_jwt_key(*resolved);
            secret = loaded.secret;
            dynamic_key = loaded.public_key;
            verification_key = dynamic_key.get();
            crv = loaded.crv;
            break;
        }
        case KeyMode::Keys: {
            const auto *key = select_loaded_key(header.kid, header.alg);
            if (!key) {
                return reject(JwtErrc::unknown_key);
            }
            secret = key->secret;
            verification_key = key->public_key.get();
            crv = key->crv;
            break;
        }
        case KeyMode::Legacy:
            if (jwt_detail::hmac_algorithm(header.alg)) {
                secret = m_config.secret;
            } else {
                verification_key = m_public_key.get();
                crv = m_public_key_crv;
            }
            break;
        }

        if (!jwt_detail::verify_signature(secret, verification_key, crv, header.alg, token.substr(0, parts.signing_end),
                                          *signature)) {
            return reject(JwtErrc::invalid_signature);
        }

        std::int64_t expires_unix = 0;
        std::int64_t not_before_unix = 0;
        std::int64_t issued_at_unix = 0;
        if (!jwt_detail::numeric_dates(payload, expires_unix, not_before_unix, issued_at_unix)) {
            return reject(JwtErrc::malformed);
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
        if (payload.exp.has_value() && now >= expires_unix) {
            const auto elapsed = static_cast<std::uint64_t>(now) - static_cast<std::uint64_t>(expires_unix);
            // RFC 7519 §4.1.4: current time must be before exp. With no
            // leeway even now == exp is expired.
            if ((leeway == 0 && elapsed == 0) || elapsed > leeway) {
                return reject(JwtErrc::expired);
            }
        }
        if (payload.nbf.has_value() && not_before_unix > now) {
            const auto early = static_cast<std::uint64_t>(not_before_unix) - static_cast<std::uint64_t>(now);
            if (early > leeway) {
                return reject(JwtErrc::not_yet_valid);
            }
        }
        if (!m_config.issuer.empty() || !m_config.issuers.empty()) {
            bool issuer_ok = !m_config.issuer.empty() && payload.iss == m_config.issuer;
            for (const auto &allowed : m_config.issuers) {
                issuer_ok = issuer_ok || payload.iss == allowed;
            }
            if (!issuer_ok) {
                return reject(JwtErrc::issuer_mismatch);
            }
        }
        const auto token_audiences = jwt_detail::claim_audiences(payload);
        if (!m_config.audience.empty() || !m_config.audiences.empty()) {
            bool audience_ok = false;
            for (const auto &candidate : token_audiences) {
                if (!m_config.audience.empty() && candidate == m_config.audience) {
                    audience_ok = true;
                }
                for (const auto &allowed : m_config.audiences) {
                    audience_ok = audience_ok || candidate == allowed;
                }
            }
            if (!audience_ok) {
                return reject(JwtErrc::audience_mismatch);
            }
        }

        JwtClaims verified =
            jwt_detail::make_claims(payload, *payload_json, expires_unix, not_before_unix, issued_at_unix);
        return Result<JwtClaims>{Error{}, std::move(verified)};
    }

    JwtConfig m_config;
    KeyMode m_mode{KeyMode::Legacy};
    jwt_detail::SharedKey m_public_key;
    std::string m_public_key_crv;
    std::vector<jwt_detail::LoadedKey> m_loaded_keys;
    std::shared_ptr<Jwks> m_static_jwks;
    std::shared_ptr<jwt_detail::RemoteJwks> m_remote;
};

// One-shot convenience wrapper: builds a verifier for this call. Middleware
// constructs the verifier once instead, so per-request PEM parsing is avoided.
inline Result<JwtClaims> verify_jwt(std::string_view token, const JwtConfig &config, std::int64_t now = now_unix()) {
    const JwtVerifier verifier(config);
    return verifier.verify(token, now);
}

// Builds the JWT payload JSON object from claims. Empty optional-ish fields
// (zero timestamps, empty vectors/strings) are omitted; audiences is emitted
// as an array when present, otherwise `audience` as a string.
inline std::string jwt_claims_to_json(const JwtClaims &claims) {
    std::string out{"{"};
    bool first = true;
    const auto separator = [&]() {
        if (!first) {
            out.push_back(',');
        }
        first = false;
    };
    const auto add_string = [&](std::string_view name, std::string_view value) {
        if (value.empty()) {
            return;
        }
        separator();
        jwt_detail::append_json_string(out, name);
        out.push_back(':');
        jwt_detail::append_json_string(out, value);
    };
    const auto add_int = [&](std::string_view name, std::int64_t value) {
        if (value <= 0) {
            return;
        }
        separator();
        jwt_detail::append_json_string(out, name);
        out.push_back(':');
        out += std::to_string(value);
    };
    add_string("iss", claims.issuer);
    add_string("sub", claims.subject);
    if (!claims.audiences.empty()) {
        separator();
        out += "\"aud\":[";
        bool first_aud = true;
        for (const auto &aud : claims.audiences) {
            if (!first_aud) {
                out.push_back(',');
            }
            first_aud = false;
            jwt_detail::append_json_string(out, aud);
        }
        out.push_back(']');
    } else if (!claims.audience.empty()) {
        add_string("aud", claims.audience);
    }
    add_int("exp", claims.expires_unix);
    add_int("nbf", claims.not_before_unix);
    add_int("iat", claims.issued_at_unix);
    add_string("jti", claims.jti);
    if (!claims.scopes.empty()) {
        std::string scope;
        for (const auto &item : claims.scopes) {
            if (!scope.empty()) {
                scope.push_back(' ');
            }
            scope += item;
        }
        add_string("scope", scope);
    }
    if (!claims.roles.empty()) {
        separator();
        out += "\"roles\":[";
        bool first_role = true;
        for (const auto &role : claims.roles) {
            if (!first_role) {
                out.push_back(',');
            }
            first_role = false;
            jwt_detail::append_json_string(out, role);
        }
        out.push_back(']');
    }
    out.push_back('}');
    return out;
}

// Signs a JWT with the configured algorithm/key. The key is loaded once, so
// reuse the signer when issuing many tokens.
class JwtSigner {
  public:
    explicit JwtSigner(JwtSignOptions options) : m_options(std::move(options)) {
        if (!jwt_detail::supported_algorithm(m_options.alg)) {
            m_error = make_error_code(JwtErrc::signing_failed);
            return;
        }
        if (jwt_detail::hmac_algorithm(m_options.alg)) {
            if (m_options.secret.empty()) {
                m_error = make_error_code(JwtErrc::signing_failed);
                return;
            }
        } else {
            if (m_options.private_key_pem.empty()) {
                m_error = make_error_code(JwtErrc::signing_failed);
                return;
            }
            m_private_key = jwt_detail::load_private_key(m_options.private_key_pem);
            m_crv = jwt_detail::key_curve_label(m_private_key.get());
            if (!jwt_detail::key_matches_alg(m_private_key.get(), m_crv, m_options.alg)) {
                m_private_key.reset();
                m_error = make_error_code(JwtErrc::signing_failed);
                return;
            }
        }
        std::string header{"{\"alg\":"};
        jwt_detail::append_json_string(header, m_options.alg);
        if (!m_options.typ.empty()) {
            header += ",\"typ\":";
            jwt_detail::append_json_string(header, m_options.typ);
        }
        if (!m_options.kid.empty()) {
            header += ",\"kid\":";
            jwt_detail::append_json_string(header, m_options.kid);
        }
        header.push_back('}');
        m_encoded_header = base64_url_encode(header);
        m_encoded_header.push_back('.');
    }

    [[nodiscard]] Result<std::string> sign(std::string_view payload_json) const {
        if (m_error) {
            return Result<std::string>{m_error, {}};
        }
        if (payload_json.empty()) {
            return Result<std::string>{make_error_code(JwtErrc::signing_failed), {}};
        }
        const std::string signing_input = m_encoded_header + base64_url_encode(payload_json);
        std::string signature;
        if (!jwt_detail::sign_bytes(m_options.secret, m_private_key.get(), m_crv, m_options.alg, signing_input,
                                    signature)) {
            return Result<std::string>{make_error_code(JwtErrc::signing_failed), {}};
        }
        std::string token = signing_input;
        token.push_back('.');
        token += base64_url_encode(signature);
        return Result<std::string>{Error{}, std::move(token)};
    }

    [[nodiscard]] Result<std::string> sign(const JwtClaims &claims) const { return sign(jwt_claims_to_json(claims)); }

    [[nodiscard]] const JwtSignOptions &options() const noexcept { return m_options; }

  private:
    JwtSignOptions m_options;
    jwt_detail::SharedKey m_private_key;
    std::string m_crv;
    std::string m_encoded_header;
    Error m_error;
};

inline Result<std::string> sign_jwt(std::string_view payload_json, const JwtSignOptions &options) {
    const JwtSigner signer(options);
    return signer.sign(payload_json);
}

inline Result<std::string> sign_jwt(const JwtClaims &claims, const JwtSignOptions &options) {
    const JwtSigner signer(options);
    return signer.sign(claims);
}

} // namespace simple_http

namespace std {

template <> struct is_error_code_enum<simple_http::JwtErrc> : true_type {};

} // namespace std

#endif // SIMPLE_HTTP_HAS_GLAZE

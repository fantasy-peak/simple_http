// JWT/JWKS verification tests for the coroutine-native backend.
//
// The verifier is pure logic, so this test drives it directly (no socket):
// a known HS256 vector plus RSA/EC keys generated at runtime with OpenSSL.
// Covers valid tokens, expiry, bad signatures, "alg":"none", claim checks and
// JWKS key selection.

#include <simple_http/auth/jwks.h>
#include <simple_http/middleware/auth/jwt.h>

#include <openssl/bn.h>
#include <openssl/core_names.h>
#include <openssl/ecdsa.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/pem.h>

#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

namespace sh = simple_http;

namespace {

int g_failures = 0;

void check(bool ok, const char *what) {
    if (ok) {
        std::printf("ok: %s\n", what);
    } else {
        std::fprintf(stderr, "FAIL: %s\n", what);
        ++g_failures;
    }
}

bool is_error(const sh::Error &ec, sh::JwtErrc expected) { return ec == sh::make_error_code(expected); }

// The canonical jwt.io HS256 example: secret "your-256-bit-secret".
constexpr std::string_view kJwtIoToken = "eyJhbGciOiJIUzI1NiIsInR5cCI6IkpXVCJ9."
                                         "eyJzdWIiOiIxMjM0NTY3ODkwIiwibmFtZSI6IkpvaG4gRG9lIiwiaWF0IjoxNTE2MjM5MDIyfQ."
                                         "SflKxwRJSMeKKF2QT4fwpMeJf36POk6yJV_adQssw5c";

std::string hs256_signature(std::string_view input, std::string_view secret) {
    unsigned char digest[EVP_MAX_MD_SIZE]{};
    unsigned int length = 0;
    HMAC(EVP_sha256(), secret.data(), static_cast<int>(secret.size()),
         reinterpret_cast<const unsigned char *>(input.data()), input.size(), digest, &length);
    return std::string{reinterpret_cast<const char *>(digest), length};
}

using PkeyPtr = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;

std::string sign_evp(EVP_PKEY *key, std::string_view input) {
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    if (!ctx) {
        return {};
    }
    std::string signature;
    if (EVP_DigestSignInit(ctx, nullptr, EVP_sha256(), nullptr, key) == 1 &&
        EVP_DigestSignUpdate(ctx, input.data(), input.size()) == 1) {
        std::size_t length = 0;
        if (EVP_DigestSignFinal(ctx, nullptr, &length) == 1) {
            signature.resize(length);
            if (EVP_DigestSignFinal(ctx, reinterpret_cast<unsigned char *>(signature.data()), &length) == 1) {
                signature.resize(length);
            } else {
                signature.clear();
            }
        }
    }
    EVP_MD_CTX_free(ctx);
    return signature;
}

// JWS ES256 wants the raw 32-byte R || S pair, not the DER signing output.
std::string ecdsa_der_to_raw(std::string_view der) {
    const unsigned char *cursor = reinterpret_cast<const unsigned char *>(der.data());
    ECDSA_SIG *sig = d2i_ECDSA_SIG(nullptr, &cursor, static_cast<long>(der.size()));
    if (!sig) {
        return {};
    }
    const BIGNUM *r = nullptr;
    const BIGNUM *s = nullptr;
    ECDSA_SIG_get0(sig, &r, &s);
    std::string raw(64, '\0');
    const bool ok = BN_bn2binpad(r, reinterpret_cast<unsigned char *>(raw.data()), 32) == 32 &&
                    BN_bn2binpad(s, reinterpret_cast<unsigned char *>(raw.data()) + 32, 32) == 32;
    ECDSA_SIG_free(sig);
    return ok ? raw : std::string{};
}

std::string make_token(std::string_view header_json, std::string_view payload_json, std::string_view alg, EVP_PKEY *key,
                       std::string_view secret) {
    const std::string input = sh::base64_url_encode(header_json) + "." + sh::base64_url_encode(payload_json);
    std::string signature;
    if (alg == "HS256") {
        signature = hs256_signature(input, secret);
    } else if (alg == "RS256") {
        signature = sign_evp(key, input);
    } else if (alg == "ES256") {
        signature = ecdsa_der_to_raw(sign_evp(key, input));
    }
    return input + "." + sh::base64_url_encode(signature);
}

std::string header_json(std::string_view alg, std::string_view kid = {}) {
    std::string out = "{\"alg\":\"";
    out += alg;
    out += "\",\"typ\":\"JWT\"";
    if (!kid.empty()) {
        out += ",\"kid\":\"";
        out += kid;
        out += "\"";
    }
    out += "}";
    return out;
}

std::string payload_json(std::int64_t exp, std::string_view sub = "alice", std::string_view scope = "read write",
                         std::string_view iss = "iss", std::string_view aud = "aud",
                         std::string_view roles = "\"admin\"") {
    return std::string{"{\"sub\":\""} + std::string{sub} + "\",\"scope\":\"" + std::string{scope} + "\",\"roles\":[" +
           std::string{roles} + "],\"iss\":\"" + std::string{iss} + "\",\"aud\":\"" + std::string{aud} +
           "\",\"exp\":" + std::to_string(exp) + ",\"nbf\":0,\"iat\":0}";
}

PkeyPtr make_rsa_key() {
    EVP_PKEY_CTX *ctx = EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, nullptr);
    if (!ctx) {
        return {nullptr, EVP_PKEY_free};
    }
    EVP_PKEY *raw = nullptr;
    if (EVP_PKEY_keygen_init(ctx) != 1 || EVP_PKEY_CTX_set_rsa_keygen_bits(ctx, 2048) != 1 ||
        EVP_PKEY_keygen(ctx, &raw) != 1) {
        raw = nullptr;
    }
    EVP_PKEY_CTX_free(ctx);
    return {raw, EVP_PKEY_free};
}

PkeyPtr make_ec_key() {
    EVP_PKEY_CTX *ctx = EVP_PKEY_CTX_new_id(EVP_PKEY_EC, nullptr);
    if (!ctx) {
        return {nullptr, EVP_PKEY_free};
    }
    EVP_PKEY *raw = nullptr;
    if (EVP_PKEY_keygen_init(ctx) != 1 || EVP_PKEY_CTX_set_ec_paramgen_curve_nid(ctx, NID_X9_62_prime256v1) != 1 ||
        EVP_PKEY_keygen(ctx, &raw) != 1) {
        raw = nullptr;
    }
    EVP_PKEY_CTX_free(ctx);
    return {raw, EVP_PKEY_free};
}

std::string public_pem(EVP_PKEY *key) {
    BIO *bio = BIO_new(BIO_s_mem());
    if (!bio) {
        return {};
    }
    std::string pem;
    if (PEM_write_bio_PUBKEY(bio, key) == 1) {
        BUF_MEM *memory = nullptr;
        BIO_get_mem_ptr(bio, &memory);
        if (memory) {
            pem.assign(memory->data, memory->length);
        }
    }
    BIO_free(bio);
    return pem;
}

std::string bn_bytes(const BIGNUM *bn) {
    std::string out(static_cast<std::size_t>(BN_num_bytes(bn)), '\0');
    BN_bn2bin(bn, reinterpret_cast<unsigned char *>(out.data()));
    return out;
}

// Builds a single-key JWKS document for the given key type.
std::string jwks_rsa(std::string_view kid, EVP_PKEY *key) {
    BIGNUM *n = nullptr;
    BIGNUM *e = nullptr;
    EVP_PKEY_get_bn_param(key, OSSL_PKEY_PARAM_RSA_N, &n);
    EVP_PKEY_get_bn_param(key, OSSL_PKEY_PARAM_RSA_E, &e);
    std::string json;
    if (n && e) {
        json = "{\"keys\":[{\"kty\":\"RSA\",\"kid\":\"" + std::string{kid} + "\",\"alg\":\"RS256\",\"n\":\"" +
               sh::base64_url_encode(bn_bytes(n)) + "\",\"e\":\"" + sh::base64_url_encode(bn_bytes(e)) + "\"}]}";
    }
    BN_free(n);
    BN_free(e);
    return json;
}

std::string jwks_ec(std::string_view kid, EVP_PKEY *key) {
    std::size_t length = 0;
    std::string point;
    if (EVP_PKEY_get_octet_string_param(key, OSSL_PKEY_PARAM_PUB_KEY, nullptr, 0, &length) == 1 && length == 65) {
        point.resize(length);
        if (EVP_PKEY_get_octet_string_param(key, OSSL_PKEY_PARAM_PUB_KEY,
                                            reinterpret_cast<unsigned char *>(point.data()), length, &length) != 1) {
            point.clear();
        }
    }
    if (point.size() != 65 || point[0] != '\x04') {
        return {};
    }
    const std::string x = sh::base64_url_encode(std::string_view{point}.substr(1, 32));
    const std::string y = sh::base64_url_encode(std::string_view{point}.substr(33, 32));
    return "{\"keys\":[{\"kty\":\"EC\",\"kid\":\"" + std::string{kid} +
           "\",\"alg\":\"ES256\",\"crv\":\"P-256\",\"x\":\"" + x + "\",\"y\":\"" + y + "\"}]}";
}

std::string jwks_oct(std::string_view kid, std::string_view secret) {
    return "{\"keys\":[{\"kty\":\"oct\",\"kid\":\"" + std::string{kid} + "\",\"alg\":\"HS256\",\"k\":\"" +
           sh::base64_url_encode(secret) + "\"}]}";
}

} // namespace

int main() {
    const std::int64_t now = 1'700'000'000;

    // --- Known HS256 vector ---------------------------------------------------
    {
        sh::JwtConfig config;
        config.secret = "your-256-bit-secret";
        config.require_exp = false; // the vector carries no exp
        auto [ec, verified] = sh::verify_jwt(kJwtIoToken, config, now);
        check(!ec && verified.subject == "1234567890", "known HS256 vector verifies");
        check(!ec && verified.issued_at_unix == 1'516'239'022, "known HS256 vector claims parse");
    }

    // --- Generated HS256 ------------------------------------------------------
    const std::string hs_header = header_json("HS256");
    const std::string valid_payload = payload_json(now + 3600);
    const std::string hs_token = make_token(hs_header, valid_payload, "HS256", nullptr, "secret");

    sh::JwtConfig hs_config;
    hs_config.secret = "secret";
    hs_config.issuer = "iss";
    hs_config.audience = "aud";

    {
        auto [ec, verified] = sh::verify_jwt(hs_token, hs_config, now);
        check(!ec && verified.subject == "alice", "HS256 valid token verifies");
        check(!ec && verified.scopes.size() == 2 && verified.scopes[0] == "read" && verified.scopes[1] == "write",
              "HS256 scope string splits");
        check(!ec && verified.roles.size() == 1 && verified.roles[0] == "admin", "HS256 roles parse");
        check(!ec && verified.expires_unix == now + 3600, "HS256 exp is published");
    }

    {
        const std::string expired = make_token(hs_header, payload_json(now - 3600), "HS256", nullptr, "secret");
        sh::JwtConfig config = hs_config;
        config.leeway = std::chrono::seconds{0};
        auto [ec, verified] = sh::verify_jwt(expired, config, now);
        (void)verified;
        check(is_error(ec, sh::JwtErrc::expired), "HS256 expired token rejected");
    }

    {
        // A negative leeway must clamp to zero, not wrap and disable expiry.
        const std::string expired = make_token(hs_header, payload_json(now - 3600), "HS256", nullptr, "secret");
        sh::JwtConfig config = hs_config;
        config.leeway = std::chrono::seconds{-1};
        auto [ec, verified] = sh::verify_jwt(expired, config, now);
        (void)verified;
        check(is_error(ec, sh::JwtErrc::expired), "negative leeway does not disable expiry");
    }

    {
        const std::string bad = make_token(hs_header, valid_payload, "HS256", nullptr, "wrong");
        auto [ec, verified] = sh::verify_jwt(bad, hs_config, now);
        (void)verified;
        check(is_error(ec, sh::JwtErrc::invalid_signature), "HS256 bad signature rejected");
    }

    {
        const std::string none_header = header_json("none");
        // Non-empty garbage signature so the token is well-formed and reaches
        // the algorithm allowlist rather than failing as malformed.
        const std::string token =
            sh::base64_url_encode(none_header) + "." + sh::base64_url_encode(valid_payload) + ".AAAA";
        auto [ec, verified] = sh::verify_jwt(token, hs_config, now);
        (void)verified;
        check(is_error(ec, sh::JwtErrc::disallowed_algorithm), "\"alg\":\"none\" rejected");
    }

    {
        sh::JwtConfig config = hs_config;
        config.algorithms = {"none"};
        auto [ec, verified] = sh::verify_jwt(hs_token, config, now);
        (void)verified;
        check(is_error(ec, sh::JwtErrc::disallowed_algorithm), "\"alg\":\"none\" rejected even if allowlisted");
    }

    {
        const std::string no_exp = make_token(hs_header, R"({"sub":"alice"})", "HS256", nullptr, "secret");
        auto [ec, verified] = sh::verify_jwt(no_exp, hs_config, now);
        (void)verified;
        check(is_error(ec, sh::JwtErrc::missing_exp), "missing exp rejected by default");
    }

    {
        const std::string wrong_iss = make_token(hs_header, payload_json(now + 3600, "alice", "read", "other", "aud"),
                                                 "HS256", nullptr, "secret");
        auto [ec, verified] = sh::verify_jwt(wrong_iss, hs_config, now);
        (void)verified;
        check(is_error(ec, sh::JwtErrc::issuer_mismatch), "issuer mismatch rejected");
    }

    {
        const std::string wrong_aud = make_token(hs_header, payload_json(now + 3600, "alice", "read", "iss", "other"),
                                                 "HS256", nullptr, "secret");
        auto [ec, verified] = sh::verify_jwt(wrong_aud, hs_config, now);
        (void)verified;
        check(is_error(ec, sh::JwtErrc::audience_mismatch), "audience mismatch rejected");
    }

    {
        auto [ec, verified] = sh::verify_jwt("not-a-jwt", hs_config, now);
        (void)verified;
        check(is_error(ec, sh::JwtErrc::malformed), "malformed token rejected");
    }

    // --- RS256 ---------------------------------------------------------------
    PkeyPtr rsa = make_rsa_key();
    check(static_cast<bool>(rsa), "generated RSA key");
    if (rsa) {
        sh::JwtConfig config;
        config.algorithms = {"RS256"};
        config.public_key_pem = public_pem(rsa.get());
        config.issuer = "iss";
        config.audience = "aud";

        const std::string rs_header = header_json("RS256");
        const std::string token = make_token(rs_header, valid_payload, "RS256", rsa.get(), {});
        {
            auto [ec, verified] = sh::verify_jwt(token, config, now);
            check(!ec && verified.subject == "alice", "RS256 valid token verifies");
        }
        {
            PkeyPtr other = make_rsa_key();
            const std::string bad = make_token(rs_header, valid_payload, "RS256", other.get(), {});
            auto [ec, verified] = sh::verify_jwt(bad, config, now);
            (void)verified;
            check(is_error(ec, sh::JwtErrc::invalid_signature), "RS256 bad signature rejected");
        }
        {
            // Algorithm confusion: an HS256 token MACed with the printed key is
            // still rejected by an RS256-only verifier.
            auto [ec, verified] = sh::verify_jwt(hs_token, config, now);
            (void)verified;
            check(is_error(ec, sh::JwtErrc::disallowed_algorithm), "RS256 verifier rejects HS256");
        }
    }

    // --- ES256 ---------------------------------------------------------------
    PkeyPtr ec = make_ec_key();
    check(static_cast<bool>(ec), "generated EC key");
    if (ec) {
        sh::JwtConfig config;
        config.algorithms = {"ES256"};
        config.public_key_pem = public_pem(ec.get());
        config.issuer = "iss";
        config.audience = "aud";

        const std::string es_header = header_json("ES256");
        const std::string token = make_token(es_header, valid_payload, "ES256", ec.get(), {});
        {
            auto [result_ec, verified] = sh::verify_jwt(token, config, now);
            check(!result_ec && verified.subject == "alice", "ES256 valid token verifies");
        }
        {
            PkeyPtr other = make_ec_key();
            const std::string bad = make_token(es_header, valid_payload, "ES256", other.get(), {});
            auto [result_ec, verified] = sh::verify_jwt(bad, config, now);
            (void)verified;
            check(is_error(result_ec, sh::JwtErrc::invalid_signature), "ES256 bad signature rejected");
        }
    }

    // --- JWKS ----------------------------------------------------------------
    {
        sh::JwtConfig config;
        config.algorithms = {"HS256"};
        config.jwks_json = jwks_oct("hmac-1", "jwks-secret");
        config.issuer = "iss";
        config.audience = "aud";

        const std::string token =
            make_token(header_json("HS256", "hmac-1"), valid_payload, "HS256", nullptr, "jwks-secret");
        auto [ec, verified] = sh::verify_jwt(token, config, now);
        check(!ec && verified.subject == "alice", "JWKS oct key verifies by kid");

        const std::string unknown =
            make_token(header_json("HS256", "missing"), valid_payload, "HS256", nullptr, "jwks-secret");
        auto [unknown_ec, unknown_claims] = sh::verify_jwt(unknown, config, now);
        (void)unknown_claims;
        check(is_error(unknown_ec, sh::JwtErrc::unknown_key), "JWKS unknown kid rejected");

        // No kid and exactly one candidate: the key is selected.
        const std::string no_kid = make_token(header_json("HS256"), valid_payload, "HS256", nullptr, "jwks-secret");
        auto [no_kid_ec, no_kid_claims] = sh::verify_jwt(no_kid, config, now);
        check(!no_kid_ec && no_kid_claims.subject == "alice", "JWKS single key selected without kid");
    }

    if (rsa) {
        sh::JwtConfig config;
        config.algorithms = {"RS256"};
        config.jwks_json = jwks_rsa("rsa-1", rsa.get());
        config.issuer = "iss";
        config.audience = "aud";

        const std::string token = make_token(header_json("RS256", "rsa-1"), valid_payload, "RS256", rsa.get(), {});
        auto [ec, verified] = sh::verify_jwt(token, config, now);
        check(!ec && verified.subject == "alice", "JWKS RSA key verifies by kid");
    }

    if (ec) {
        sh::JwtConfig config;
        config.algorithms = {"ES256"};
        config.jwks_json = jwks_ec("ec-1", ec.get());
        config.issuer = "iss";
        config.audience = "aud";

        const std::string token = make_token(header_json("ES256", "ec-1"), valid_payload, "ES256", ec.get(), {});
        auto [result_ec, verified] = sh::verify_jwt(token, config, now);
        check(!result_ec && verified.subject == "alice", "JWKS EC key verifies by kid");
    }

    {
        // Malformed JWKS parses to no key and fails closed.
        sh::JwtConfig config;
        config.secret = "secret";
        config.jwks_json = "{not json}";
        auto [ec, verified] = sh::verify_jwt(hs_token, config, now);
        (void)verified;
        check(is_error(ec, sh::JwtErrc::key_unavailable), "malformed JWKS fails closed");
    }

    // --- Middleware construction (compile + non-empty) -----------------------
    {
        auto jwt_middleware = sh::middleware::jwt(sh::JwtMiddlewareConfig{.verification = hs_config});
        auto scope_middleware = sh::middleware::require_scope("read");
        auto role_middleware = sh::middleware::require_role("admin");
        check(static_cast<bool>(jwt_middleware) && static_cast<bool>(scope_middleware) &&
                  static_cast<bool>(role_middleware),
              "jwt/require_scope/require_role construct");
    }

    if (g_failures != 0) {
        std::fprintf(stderr, "%d JWT test(s) failed\n", g_failures);
        return 1;
    }
    std::printf("all JWT tests passed\n");
    return 0;
}

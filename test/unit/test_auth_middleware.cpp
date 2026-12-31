// Authentication middleware: basic_auth config surface, key_auth (API keys),
// JWT algorithms/issuance/lookup/JWKS refresh and JWKS key types. Driven
// through Router where the middleware behavior matters.

#include <catch2/catch_test_macros.hpp>

#include <openssl/bn.h>
#include <openssl/core_names.h>
#include <openssl/evp.h>
#include <openssl/pem.h>

#include <chrono>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include <simple_http/auth/jwks.h>
#include <simple_http/core/async_types.h>
#include <simple_http/core/base64.h>
#include <simple_http/core/http_date.h>
#include <simple_http/core/http_field.h>
#include <simple_http/core/http_status.h>
#include <simple_http/http/request.h>
#include <simple_http/http/response.h>
#include <simple_http/http/router.h>
#include <simple_http/middleware/auth/basic_auth.h>
#include <simple_http/middleware/auth/jwt.h>
#include <simple_http/middleware/auth/key_auth.h>

#include "coro_test_support.h"

using namespace simple_http;
using namespace simple_http::coro_test;

namespace {

std::string digest_base64(const EVP_MD *md, std::string_view input) {
    unsigned char digest[EVP_MAX_MD_SIZE]{};
    unsigned int length = 0;
    REQUIRE(EVP_Digest(input.data(), input.size(), digest, &length, md, nullptr) == 1);
    return base64_encode(std::string_view{reinterpret_cast<const char *>(digest), length});
}

std::string bio_string(BIO *bio) {
    BUF_MEM *memory = nullptr;
    BIO_get_mem_ptr(bio, &memory);
    REQUIRE(memory != nullptr);
    return std::string(memory->data, memory->length);
}

using PkeyPtr = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;

struct KeyPair {
    PkeyPtr key{nullptr, EVP_PKEY_free};
    std::string private_pem;
    std::string public_pem;
};

KeyPair finish_key(EVP_PKEY *raw) {
    REQUIRE(raw != nullptr);
    KeyPair out{};
    out.key = PkeyPtr(raw, EVP_PKEY_free);
    BIO *private_bio = BIO_new(BIO_s_mem());
    REQUIRE(PEM_write_bio_PrivateKey(private_bio, raw, nullptr, nullptr, 0, nullptr, nullptr) == 1);
    out.private_pem = bio_string(private_bio);
    BIO_free(private_bio);
    BIO *public_bio = BIO_new(BIO_s_mem());
    REQUIRE(PEM_write_bio_PUBKEY(public_bio, raw) == 1);
    out.public_pem = bio_string(public_bio);
    BIO_free(public_bio);
    return out;
}

KeyPair gen_rsa_key() {
    EVP_PKEY_CTX *ctx = EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, nullptr);
    REQUIRE(ctx != nullptr);
    REQUIRE(EVP_PKEY_keygen_init(ctx) == 1);
    REQUIRE(EVP_PKEY_CTX_set_rsa_keygen_bits(ctx, 2048) == 1);
    EVP_PKEY *raw = nullptr;
    REQUIRE(EVP_PKEY_keygen(ctx, &raw) == 1);
    EVP_PKEY_CTX_free(ctx);
    return finish_key(raw);
}

KeyPair gen_ec_key(int nid) {
    EVP_PKEY_CTX *ctx = EVP_PKEY_CTX_new_id(EVP_PKEY_EC, nullptr);
    REQUIRE(ctx != nullptr);
    REQUIRE(EVP_PKEY_keygen_init(ctx) == 1);
    REQUIRE(EVP_PKEY_CTX_set_ec_paramgen_curve_nid(ctx, nid) == 1);
    EVP_PKEY *raw = nullptr;
    REQUIRE(EVP_PKEY_keygen(ctx, &raw) == 1);
    EVP_PKEY_CTX_free(ctx);
    return finish_key(raw);
}

KeyPair gen_ed25519_key() {
    EVP_PKEY_CTX *ctx = EVP_PKEY_CTX_new_id(EVP_PKEY_ED25519, nullptr);
    REQUIRE(ctx != nullptr);
    REQUIRE(EVP_PKEY_keygen_init(ctx) == 1);
    EVP_PKEY *raw = nullptr;
    REQUIRE(EVP_PKEY_keygen(ctx, &raw) == 1);
    EVP_PKEY_CTX_free(ctx);
    return finish_key(raw);
}

std::string b64_bn(const BIGNUM *value) {
    std::string bytes(static_cast<std::size_t>(BN_num_bytes(value)), '\0');
    BN_bn2bin(value, reinterpret_cast<unsigned char *>(bytes.data()));
    return base64_url_encode(bytes);
}

std::string rsa_jwk(EVP_PKEY *key, std::string_view kid, std::string_view alg) {
    BIGNUM *n = nullptr;
    BIGNUM *e = nullptr;
    REQUIRE(EVP_PKEY_get_bn_param(key, OSSL_PKEY_PARAM_RSA_N, &n) == 1);
    REQUIRE(EVP_PKEY_get_bn_param(key, OSSL_PKEY_PARAM_RSA_E, &e) == 1);
    std::string json = "{\"kty\":\"RSA\",\"kid\":\"" + std::string{kid} + "\",\"alg\":\"" + std::string{alg} +
                       "\",\"n\":\"" + b64_bn(n) + "\",\"e\":\"" + b64_bn(e) + "\"}";
    BN_free(n);
    BN_free(e);
    return json;
}

std::string ec_jwk(EVP_PKEY *key, std::string_view kid, std::string_view crv, std::string_view alg,
                   std::size_t coordinate) {
    std::vector<unsigned char> point(1 + coordinate * 2, 0);
    std::size_t length = 0;
    REQUIRE(EVP_PKEY_get_octet_string_param(key, OSSL_PKEY_PARAM_PUB_KEY, point.data(), point.size(), &length) == 1);
    REQUIRE(length == 1 + coordinate * 2);
    REQUIRE(point[0] == 0x04);
    const std::string_view x{reinterpret_cast<const char *>(point.data() + 1), coordinate};
    const std::string_view y{reinterpret_cast<const char *>(point.data() + 1 + coordinate), coordinate};
    return "{\"kty\":\"EC\",\"kid\":\"" + std::string{kid} + "\",\"crv\":\"" + std::string{crv} + "\",\"alg\":\"" +
           std::string{alg} + "\",\"x\":\"" + base64_url_encode(x) + "\",\"y\":\"" + base64_url_encode(y) + "\"}";
}

std::string ed25519_jwk(EVP_PKEY *key, std::string_view kid) {
    unsigned char raw[32]{};
    std::size_t length = sizeof(raw);
    REQUIRE(EVP_PKEY_get_raw_public_key(key, raw, &length) == 1);
    REQUIRE(length == sizeof(raw));
    return "{\"kty\":\"OKP\",\"kid\":\"" + std::string{kid} + "\",\"crv\":\"Ed25519\",\"alg\":\"EdDSA\",\"x\":\"" +
           base64_url_encode(std::string_view{reinterpret_cast<const char *>(raw), length}) + "\"}";
}

std::string oct_jwks(std::string_view kid, std::string_view alg, std::string_view secret) {
    return R"({"keys":[{"kty":"oct","kid":")" + std::string{kid} + R"(","alg":")" + std::string{alg} + R"(","k":")" +
           base64_url_encode(secret) + R"("}]})";
}

JwtClaims sample_claims(std::int64_t now) {
    JwtClaims claims;
    claims.subject = "alice";
    claims.issuer = "iss";
    claims.audience = "aud";
    claims.scopes = {"read", "write"};
    claims.roles = {"admin"};
    claims.expires_unix = now + 3600;
    claims.not_before_unix = now - 10;
    claims.issued_at_unix = now;
    return claims;
}

} // namespace

TEST_CASE("auth: basic_auth config supports hashed users, realm, proxy and hooks", "[auth][basic]") {
    const std::string sha256_hash = "{SHA256}" + digest_base64(EVP_sha256(), "s3cret");
    const std::string sha512_hash = "{SHA512}" + digest_base64(EVP_sha512(), "other");

    Router router;
    router.use(middleware::basic_auth(BasicAuthConfig{
        .realm = "Admin\\Area",
        .charset = "UTF-8",
        .users = {{"svc", sha256_hash}, {"legacy", "plain"}, {"other", sha512_hash}},
    }));
    router.get("/who", [](Request &req, Response &res) -> Task {
        const BasicAuthIdentity *identity = basic_auth_user(req);
        co_await res.status(status::ok).send(identity ? identity->username : std::string{"none"});
    });

    auto sink = dispatch(
        router, make_request("/who", Method::Get, {{"authorization", "Basic " + base64_encode("svc:s3cret")}}));
    CHECK(sink->last_status == status::ok);
    CHECK(sink->last_body == "svc");

    sink = dispatch(router,
                    make_request("/who", Method::Get, {{"authorization", "Basic " + base64_encode("legacy:plain")}}));
    CHECK(sink->last_body == "legacy");
    sink = dispatch(router,
                    make_request("/who", Method::Get, {{"authorization", "Basic " + base64_encode("other:other")}}));
    CHECK(sink->last_body == "other");

    sink = dispatch(router, make_request("/who"));
    CHECK(sink->last_status == status::unauthorized);
    CHECK(sink->header(field::www_authenticate) == "Basic realm=\"Admin\\\\Area\", charset=\"UTF-8\"");
    CHECK(sink->header(field::cache_control) == "no-store");

    sink =
        dispatch(router, make_request("/who", Method::Get, {{"authorization", "Basic " + base64_encode("svc:wrong")}}));
    CHECK(sink->last_status == status::unauthorized);
    sink = dispatch(router, make_request("/who", Method::Get, {{"authorization", "Basic !!!bad"}}));
    CHECK(sink->last_status == status::unauthorized);

    // Proxy mode uses Proxy-Authorization and 407.
    Router proxy_router;
    proxy_router.use(middleware::basic_auth(BasicAuthConfig{
        .realm = "Proxy",
        .users = {{"u", "p"}},
        .proxy = true,
    }));
    proxy_router.get("/x", [](Request &, Response &res) -> Task { co_await res.send("ok"); });
    auto proxy_sink = dispatch(proxy_router, make_request("/x"));
    CHECK(proxy_sink->last_status == status::proxy_authentication_required);
    CHECK(proxy_sink->header(field::proxy_authenticate) == "Basic realm=\"Proxy\"");
    CHECK_FALSE(proxy_sink->has_header(field::www_authenticate));
    proxy_sink = dispatch(proxy_router,
                          make_request("/x", Method::Get, {{"proxy-authorization", "Basic " + base64_encode("u:p")}}));
    CHECK(proxy_sink->last_body == "ok");

    // Async validator, Skip predicate and ErrorHandler.
    Router hooks;
    hooks.use(middleware::basic_auth(BasicAuthConfig{
        .realm = "DB",
        .validator = [](const Request &, std::string_view user, std::string_view pass) -> capy::task<bool> {
            co_return user == "dbuser" && pass == "dbpass";
        },
        .skip = [](const Request &req) { return req.path() == "/health"; },
        .error_handler = [](Request &, Response &res, const Error &ec) -> capy::task<bool> {
            if (ec != make_error_code(AuthErrc::invalid_credentials)) {
                co_return false;
            }
            res.status(418).content_type("text/plain");
            co_await res.send("teapot");
            co_return true;
        },
    }));
    hooks.get("/health",
              [](Request &req, Response &res) -> Task { co_await res.send(basic_auth_user(req) ? "user" : "anon"); });
    hooks.get("/db", [](Request &req, Response &res) -> Task {
        const BasicAuthIdentity *identity = basic_auth_user(req);
        co_await res.send(identity ? identity->username : std::string{"none"});
    });
    CHECK(dispatch(hooks, make_request("/health"))->last_body == "anon");
    CHECK(dispatch(hooks,
                   make_request("/db", Method::Get, {{"authorization", "Basic " + base64_encode("dbuser:dbpass")}}))
              ->last_body == "dbuser");
    auto custom =
        dispatch(hooks, make_request("/db", Method::Get, {{"authorization", "Basic " + base64_encode("dbuser:no")}}));
    CHECK(custom->last_status == 418);
    CHECK(custom->last_body == "teapot");

    CHECK_THROWS_AS(middleware::basic_auth(BasicAuthConfig{}), std::invalid_argument);
}

TEST_CASE("auth: key_auth supports lookup sources, static keys, validators and optional", "[auth][apikey]") {
    Router router;
    router.use(middleware::key_auth(KeyAuthConfig{
        .key_lookup = "header:X-API-Key,query:api_key,cookie:api_cookie",
        .keys = {"key-one", "key-two"},
    }));
    router.get("/api", [](Request &req, Response &res) -> Task {
        const ApiKeyIdentity *identity = api_key(req);
        if (!identity) {
            co_await res.send("none");
            co_return;
        }
        co_await res.send(identity->key + "|" + identity->source + "|" + identity->name);
    });

    CHECK(dispatch(router, make_request("/api", Method::Get, {{"x-api-key", "key-one"}}))->last_body ==
          "key-one|header|X-API-Key");
    CHECK(dispatch(router, make_request("/api?api_key=key-two"))->last_body == "key-two|query|api_key");
    CHECK(dispatch(router, make_request("/api", Method::Get, {{"cookie", "api_cookie=key-one"}}))->last_body ==
          "key-one|cookie|api_cookie");

    auto missing = dispatch(router, make_request("/api"));
    CHECK(missing->last_status == status::unauthorized);
    CHECK(missing->header(field::www_authenticate) == "ApiKey realm=\"Restricted\"");
    auto invalid = dispatch(router, make_request("/api?api_key=wrong"));
    CHECK(invalid->last_status == status::unauthorized);
    CHECK(invalid->header(field::www_authenticate) == "ApiKey realm=\"Restricted\"");

    // Default bearer lookup keeps RFC 6750 challenges.
    Router bearer;
    bearer.use(middleware::key_auth(KeyAuthConfig{.keys = {"secret-key"}}));
    bearer.get("/api", [](Request &req, Response &res) -> Task {
        const ApiKeyIdentity *identity = api_key(req);
        co_await res.send(identity ? identity->source : std::string{"none"});
    });
    CHECK(dispatch(bearer, make_request("/api", Method::Get, {{"authorization", "Bearer secret-key"}}))->last_body ==
          "header");
    auto bearer_missing = dispatch(bearer, make_request("/api"));
    CHECK(bearer_missing->header(field::www_authenticate) == "Bearer realm=\"Restricted\"");
    auto bearer_invalid = dispatch(bearer, make_request("/api", Method::Get, {{"authorization", "Bearer nope"}}));
    CHECK(bearer_invalid->header(field::www_authenticate) == "Bearer realm=\"Restricted\", error=\"invalid_token\"");

    // Form lookup consumes the body but replays it for the handler.
    Router form;
    form.use(middleware::key_auth(KeyAuthConfig{
        .key_lookup = "form:api_key,header:X-API-Key",
        .keys = {"form-key"},
    }));
    form.post("/form", [](Request &req, Response &res) -> Task {
        auto [ec, body] = co_await req.body().read_all();
        const ApiKeyIdentity *identity = api_key(req);
        co_await res.send((identity ? identity->key : std::string{"none"}) + "|" + (ec ? std::string{"err"} : body));
    });
    auto form_sink =
        dispatch(form, make_request("/form", Method::Post, {{"content-type", "application/x-www-form-urlencoded"}},
                                    body_from("name=bob&api_key=form-key")));
    CHECK(form_sink->last_status == status::ok);
    CHECK(form_sink->last_body == "form-key|name=bob&api_key=form-key");
    // Header fallback still works for a form request.
    auto form_header =
        dispatch(form, make_request("/form", Method::Post,
                                    {{"content-type", "application/x-www-form-urlencoded"}, {"x-api-key", "form-key"}},
                                    body_from("name=bob")));
    CHECK(form_header->last_body == "form-key|name=bob");

    // Optional mode lets missing keys through; an invalid key still 401s.
    Router optional;
    optional.use(middleware::key_auth(KeyAuthConfig{
        .keys = {"yes"},
        .optional = true,
    }));
    optional.get("/api", [](Request &req, Response &res) -> Task { co_await res.send(api_key(req) ? "key" : "anon"); });
    CHECK(dispatch(optional, make_request("/api"))->last_body == "anon");
    CHECK(dispatch(optional, make_request("/api", Method::Get, {{"authorization", "Bearer yes"}}))->last_body == "key");
    CHECK(dispatch(optional, make_request("/api", Method::Get, {{"authorization", "Bearer no"}}))->last_status ==
          status::unauthorized);

    // Validator receives the combined source:name and can reject/skip/handle errors.
    Router validator_router;
    validator_router.use(middleware::key_auth(KeyAuthConfig{
        .key_lookup = "header:X-Key",
        .validator = [](const Request &, std::string_view key, std::string_view source) -> capy::task<bool> {
            co_return key == "dyn" && source == "header:X-Key";
        },
        .skip = [](const Request &req) { return req.path() == "/health"; },
        .error_handler = [](Request &, Response &res, const Error &) -> capy::task<bool> {
            res.status(status::forbidden).content_type("text/plain");
            co_await res.send("custom");
            co_return true;
        },
    }));
    validator_router.get("/health", [](Request &, Response &res) -> Task { co_await res.send("ok"); });
    validator_router.get("/x",
                         [](Request &req, Response &res) -> Task { co_await res.send(api_key(req) ? "ok" : "none"); });
    CHECK(dispatch(validator_router, make_request("/health"))->last_body == "ok");
    CHECK(dispatch(validator_router, make_request("/x", Method::Get, {{"x-key", "dyn"}}))->last_body == "ok");
    auto handled = dispatch(validator_router, make_request("/x", Method::Get, {{"x-key", "bad"}}));
    CHECK(handled->last_status == status::forbidden);
    CHECK(handled->last_body == "custom");

    CHECK_THROWS_AS(middleware::key_auth(KeyAuthConfig{}), std::invalid_argument);
    CHECK_THROWS_AS(middleware::key_auth(KeyAuthConfig{.key_lookup = "bogus:x", .keys = {"a"}}), std::invalid_argument);
}

TEST_CASE("auth: JWT signs and verifies every supported algorithm", "[auth][jwt]") {
    const std::int64_t now = now_unix();
    JwtClaims claims = sample_claims(now);

    const auto roundtrip = [&](std::string_view alg, std::string_view secret, std::string_view private_pem,
                               std::string_view expected_pub) {
        JwtSignOptions options;
        options.alg = std::string{alg};
        options.secret = std::string{secret};
        options.private_key_pem = std::string{private_pem};
        auto [sign_ec, token] = sign_jwt(claims, options);
        INFO("algorithm " << alg);
        REQUIRE_FALSE(sign_ec);
        JwtConfig config;
        config.algorithms = {std::string{alg}};
        if (!secret.empty()) {
            config.secret = std::string{secret};
        } else {
            config.public_key_pem = std::string{expected_pub};
        }
        config.issuer = "iss";
        config.audience = "aud";
        auto [verify_ec, verified] = verify_jwt(token, config, now);
        CHECK_FALSE(verify_ec);
        CHECK(verified.subject == "alice");
        CHECK(verified.issuer == "iss");
        CHECK(verified.scopes == std::vector<std::string>{"read", "write"});
        CHECK(verified.roles == std::vector<std::string>{"admin"});
        CHECK(verified.raw_payload_json == jwt_claims_to_json(claims));

        // A token signed under a different key must fail.
        JwtConfig wrong = config;
        if (!secret.empty()) {
            wrong.secret = "different";
        } else {
            wrong.public_key_pem = "not a pem";
        }
        CHECK(std::get<0>(verify_jwt(token, wrong, now)) == make_error_code(JwtErrc::invalid_signature));
    };

    for (const std::string alg : {"HS256", "HS384", "HS512"}) {
        roundtrip(alg, "secret", {}, {});
    }

    KeyPair rsa = gen_rsa_key();
    for (const std::string alg : {"RS256", "RS384", "RS512", "PS256", "PS384", "PS512"}) {
        roundtrip(alg, {}, rsa.private_pem, rsa.public_pem);
    }

    KeyPair p256 = gen_ec_key(NID_X9_62_prime256v1);
    KeyPair p384 = gen_ec_key(NID_secp384r1);
    KeyPair p521 = gen_ec_key(NID_secp521r1);
    roundtrip("ES256", {}, p256.private_pem, p256.public_pem);
    roundtrip("ES384", {}, p384.private_pem, p384.public_pem);
    roundtrip("ES512", {}, p521.private_pem, p521.public_pem);
    {
        // A P-256 key cannot verify ES384.
        JwtSignOptions options;
        options.alg = "ES256";
        options.private_key_pem = p256.private_pem;
        auto [sign_ec, token] = sign_jwt(claims, options);
        REQUIRE_FALSE(sign_ec);
        JwtConfig config;
        config.algorithms = {"ES384"};
        config.public_key_pem = p256.public_pem;
        CHECK(std::get<0>(verify_jwt(token, config, now)) == make_error_code(JwtErrc::disallowed_algorithm));
    }

    KeyPair ed = gen_ed25519_key();
    roundtrip("EdDSA", {}, ed.private_pem, ed.public_pem);

    // JwtSigner loads the key once and can sign multiple payloads.
    JwtSignOptions signer_options;
    signer_options.alg = "HS256";
    signer_options.secret = "secret";
    signer_options.kid = "k1";
    JwtSigner signer(signer_options);
    auto [ec1, token1] = signer.sign(claims);
    auto [ec2, token2] = signer.sign(R"({"sub":"bob"})");
    REQUIRE_FALSE(ec1);
    REQUIRE_FALSE(ec2);
    CHECK(token1 != token2);
    CHECK(base64_url_decode_strict(token1.substr(0, token1.find('.'))).has_value());
    {
        JwtConfig loose;
        loose.algorithms = {"HS256"};
        loose.secret = "secret";
        loose.require_exp = false;
        auto [ec, verified] = verify_jwt(token2, loose, now);
        REQUIRE_FALSE(ec);
        CHECK(verified.subject == "bob");
    }

    // Missing key material fails signing with signing_failed.
    JwtSignOptions broken;
    broken.alg = "RS256";
    auto [broken_ec, broken_token] = sign_jwt(claims, broken);
    CHECK(broken_ec == make_error_code(JwtErrc::signing_failed));
    CHECK(broken_token.empty());
    JwtSignOptions bad_alg;
    bad_alg.alg = "HS1024";
    bad_alg.secret = "s";
    CHECK(std::get<0>(sign_jwt(claims, bad_alg)) == make_error_code(JwtErrc::signing_failed));
}

TEST_CASE("auth: JWT claims support audience arrays and multiple issuers", "[auth][jwt]") {
    const std::int64_t now = now_unix();
    JwtClaims claims = sample_claims(now);
    claims.audiences = {"frontend", "api"};
    claims.audience.clear();
    claims.jti = "token-1";

    JwtSignOptions options;
    options.alg = "HS256";
    options.secret = "secret";
    options.kid = "kid-1";
    auto [sign_ec, token] = sign_jwt(claims, options);
    REQUIRE_FALSE(sign_ec);

    JwtConfig config;
    config.algorithms = {"HS256"};
    config.secret = "secret";
    config.issuers = {"other", "iss"};
    config.audiences = {"api", "mobile"};
    auto [ec, verified] = verify_jwt(token, config, now);
    REQUIRE_FALSE(ec);
    CHECK(verified.audience == "frontend");
    CHECK(verified.audiences == std::vector<std::string>{"frontend", "api"});
    CHECK(verified.jti == "token-1");

    config.audiences = {"mobile"};
    config.issuers = {"other"};
    CHECK(std::get<0>(verify_jwt(token, config, now)) == make_error_code(JwtErrc::issuer_mismatch));
    config.issuers = {"iss"};
    CHECK(std::get<0>(verify_jwt(token, config, now)) == make_error_code(JwtErrc::audience_mismatch));
}

TEST_CASE("auth: JWT middleware supports lookup sources, key lists and hooks", "[auth][jwt]") {
    const std::int64_t now = now_unix();
    JwtClaims claims = sample_claims(now);

    JwtSignOptions sign_options;
    sign_options.alg = "HS256";
    sign_options.secret = "secret";
    auto [sign_ec, token] = sign_jwt(claims, sign_options);
    REQUIRE_FALSE(sign_ec);

    Router router;
    router.use(middleware::jwt(JwtMiddlewareConfig{
        .verification = JwtConfig{.algorithms = {"HS256"}, .secret = "secret", .issuer = "iss", .audience = "aud"},
        .token_lookup = "query:token,cookie:jwt"}));
    router.get("/me", [](Request &req, Response &res) -> Task {
        const JwtClaims *identity = principal(req);
        co_await res.send(identity ? identity->subject : std::string{"none"});
    });

    CHECK(dispatch(router, make_request("/me?token=" + token))->last_body == "alice");
    CHECK(dispatch(router, make_request("/me", Method::Get, {{"cookie", "jwt=" + token}}))->last_body == "alice");
    CHECK(dispatch(router, make_request("/me", Method::Get, {{"authorization", "Bearer " + token}}))->last_status ==
          status::unauthorized);

    // An empty Authorization header is treated as missing, so a cookie lookup
    // still applies; a wrong scheme is malformed and stops the search.
    Router fallback;
    fallback.use(middleware::jwt(JwtMiddlewareConfig{
        .verification = JwtConfig{.algorithms = {"HS256"}, .secret = "secret", .issuer = "iss", .audience = "aud"},
        .token_lookup = "header:Authorization:Bearer ,cookie:jwt"}));
    fallback.get("/me", [](Request &req, Response &res) -> Task {
        const JwtClaims *identity = principal(req);
        co_await res.send(identity ? identity->subject : std::string{"none"});
    });
    CHECK(dispatch(fallback, make_request("/me", Method::Get, {{"authorization", ""}, {"cookie", "jwt=" + token}}))
              ->last_body == "alice");
    CHECK(
        dispatch(fallback, make_request("/me", Method::Get, {{"authorization", "Basic x"}, {"cookie", "jwt=" + token}}))
            ->last_status == status::unauthorized);

    // Skip predicate + custom error handler + custom scheme.
    Router custom;
    custom.use(middleware::jwt(JwtMiddlewareConfig{
        .verification = JwtConfig{.algorithms = {"HS256"}, .secret = "secret", .issuer = "iss", .audience = "aud"},
        .scheme = "Token",
        .skip = [](const Request &req) { return req.path() == "/public"; },
        .error_handler = [](Request &, Response &res, const Error &) -> capy::task<bool> {
            res.status(status::gateway_timeout).content_type("text/plain");
            co_await res.send("pay");
            co_return true;
        }}));
    custom.get("/public", [](Request &, Response &res) -> Task { co_await res.send("public"); });
    custom.get("/me", [](Request &req, Response &res) -> Task { co_await res.send(principal(req) ? "ok" : "none"); });
    custom.route(Method::Get, "/scope", {middleware::require_scope("missing")},
                 [](Request &, Response &res) -> Task { co_await res.send("scope"); });
    CHECK(dispatch(custom, make_request("/public"))->last_body == "public");
    CHECK(dispatch(custom, make_request("/me", Method::Get, {{"authorization", "Token " + token}}))->last_body == "ok");
    auto custom_fail = dispatch(custom, make_request("/me", Method::Get, {{"authorization", "Bearer " + token}}));
    CHECK(custom_fail->last_status == status::gateway_timeout);
    CHECK(custom_fail->last_body == "pay");
    auto scope_fail = dispatch(custom, make_request("/scope", Method::Get, {{"authorization", "Token " + token}}));
    CHECK(scope_fail->last_status == status::forbidden);
    CHECK(scope_fail->header(field::www_authenticate) == "Token error=\"insufficient_scope\"");

    // Static multi-key list with kid selection and resolver.
    JwtSignOptions key_a_sign;
    key_a_sign.alg = "HS256";
    key_a_sign.kid = "a";
    key_a_sign.secret = "secret-a";
    auto [ec_a, token_a] = sign_jwt(claims, key_a_sign);
    REQUIRE_FALSE(ec_a);

    Router keys;
    keys.use(middleware::jwt(
        JwtMiddlewareConfig{.verification = JwtConfig{.algorithms = {"HS256"},
                                                      .issuer = "iss",
                                                      .audience = "aud",
                                                      .keys = {{"a", "secret-a", {}}, {"b", "secret-b", {}}}}}));
    keys.get("/me", [](Request &, Response &res) -> Task { co_await res.send("ok"); });
    CHECK(dispatch(keys, make_request("/me", Method::Get, {{"authorization", "Bearer " + token_a}}))->last_body ==
          "ok");
    // Token without kid is ambiguous across two keys.
    auto [ec_nokid, token_nokid] = sign_jwt(claims, JwtSignOptions{.alg = "HS256", .secret = "secret-a"});
    REQUIRE_FALSE(ec_nokid);
    CHECK(dispatch(keys, make_request("/me", Method::Get, {{"authorization", "Bearer " + token_nokid}}))->last_status ==
          status::unauthorized);

    Router resolver;
    resolver.use(middleware::jwt(JwtMiddlewareConfig{
        .verification = JwtConfig{.algorithms = {"HS256"},
                                  .issuer = "iss",
                                  .audience = "aud",
                                  .key_resolver = [](std::string_view kid, std::string_view) -> std::optional<JwtKey> {
                                      if (kid == "a") {
                                          return JwtKey{"a", "secret-a", {}};
                                      }
                                      return std::nullopt;
                                  }}}));
    resolver.get("/me", [](Request &, Response &res) -> Task { co_await res.send("ok"); });
    CHECK(dispatch(resolver, make_request("/me", Method::Get, {{"authorization", "Bearer " + token_a}}))->last_body ==
          "ok");
    CHECK(dispatch(resolver, make_request("/me", Method::Get, {{"authorization", "Bearer " + token_nokid}}))
              ->last_status == status::unauthorized);
}

TEST_CASE("auth: JWKS supports additional curves/EdDSA and metadata filters", "[auth][jwt][jwks]") {
    const std::int64_t now = now_unix();
    JwtClaims claims = sample_claims(now);

    KeyPair p384 = gen_ec_key(NID_secp384r1);
    KeyPair p521 = gen_ec_key(NID_secp521r1);
    KeyPair ed = gen_ed25519_key();
    KeyPair rsa = gen_rsa_key();

    const std::string jwks = R"({"keys":[)" + ec_jwk(p384.key.get(), "ec384", "P-384", "ES384", 48) + "," +
                             ec_jwk(p521.key.get(), "ec521", "P-521", "ES512", 66) + "," +
                             ed25519_jwk(ed.key.get(), "ed1") + "," + rsa_jwk(rsa.key.get(), "rsa1", "PS512") + "]}";

    JwtConfig config;
    config.algorithms = {"ES384", "ES512", "EdDSA", "PS512"};
    config.jwks_json = jwks;
    config.issuer = "iss";
    config.audience = "aud";

    struct Case {
        std::string alg;
        std::string kid;
        std::string private_pem;
    };
    const std::vector<Case> cases{
        {"ES384", "ec384", p384.private_pem},
        {"ES512", "ec521", p521.private_pem},
        {"EdDSA", "ed1", ed.private_pem},
        {"PS512", "rsa1", rsa.private_pem},
    };
    for (const auto &item : cases) {
        JwtSignOptions options;
        options.alg = item.alg;
        options.kid = item.kid;
        options.private_key_pem = item.private_pem;
        auto [sign_ec, token] = sign_jwt(claims, options);
        REQUIRE_FALSE(sign_ec);
        auto [ec, verified] = verify_jwt(token, config, now);
        INFO("jwk algorithm " << item.alg);
        CHECK_FALSE(ec);
        CHECK(verified.subject == "alice");
    }

    // Wrong curve for the algorithm is rejected even though kid matches.
    {
        JwtSignOptions options;
        options.alg = "ES512";
        options.kid = "ec384";
        options.private_key_pem = p521.private_pem;
        auto [sign_ec, token] = sign_jwt(claims, options);
        REQUIRE_FALSE(sign_ec);
        CHECK(std::get<0>(verify_jwt(token, config, now)) == make_error_code(JwtErrc::unknown_key));
    }

    // Keys marked for encryption or without "verify" in key_ops are skipped.
    const std::string enc_doc =
        R"({"keys":[{"kty":"oct","kid":"k","use":"enc","k":")" + base64_url_encode("secret") + R"("}]})";
    const std::string ops_doc =
        R"({"keys":[{"kty":"oct","kid":"k","key_ops":["encrypt"],"k":")" + base64_url_encode("secret") + R"("}]})";
    CHECK_FALSE(Jwks::parse(enc_doc).has_value());
    CHECK_FALSE(Jwks::parse(ops_doc).has_value());
    const std::string verify_doc =
        R"({"keys":[{"kty":"oct","kid":"k","key_ops":["verify"],"k":")" + base64_url_encode("secret") + R"("}]})";
    CHECK(Jwks::parse(verify_doc).has_value());
}

TEST_CASE("auth: JWT remote JWKS refreshes on TTL/unknown kid with cooldown", "[auth][jwt][jwks]") {
    const std::int64_t now = now_unix();
    JwtClaims claims = sample_claims(now);

    const std::string jwks1 = oct_jwks("k1", "HS256", "s1");
    const std::string jwks2 = R"({"keys":[{"kty":"oct","kid":"k1","alg":"HS256","k":")" + base64_url_encode("s1") +
                              R"("},{"kty":"oct","kid":"k2","alg":"HS256","k":")" + base64_url_encode("s2") + R"("}]})";

    auto calls = std::make_shared<int>(0);
    auto fetch_mode = std::make_shared<int>(0); // 0 ok, 1 fail
    corosio::io_context context{1};
    Router router;
    router.use(middleware::jwt(JwtMiddlewareConfig{
        .verification = JwtConfig{
            .algorithms = {"HS256"},
            .jwks_url = "https://idp.example/jwks",
            .jwks_ttl = std::chrono::seconds{300},
            .jwks_refresh_interval = std::chrono::seconds{0},
            .jwks_fetcher = [calls, fetch_mode, jwks1, jwks2](corosio::io_context &, std::string_view url,
                                                              std::size_t) -> capy::task<Result<std::string>> {
                ++*calls;
                CHECK(url == "https://idp.example/jwks");
                if (*fetch_mode != 0) {
                    co_return Result<std::string>{make_error_code(std::errc::connection_refused), {}};
                }
                co_return Result<std::string>{Error{}, *calls >= 2 ? jwks2 : jwks1};
            }}}));
    router.get("/me", [](Request &req, Response &res) -> Task {
        const JwtClaims *identity = principal(req);
        co_await res.send(identity ? identity->subject : std::string{"none"});
    });

    const auto make = [&](std::string secret, std::string kid) {
        JwtSignOptions options;
        options.alg = "HS256";
        options.kid = std::move(kid);
        options.secret = std::move(secret);
        auto [ec, token] = sign_jwt(claims, options);
        REQUIRE_FALSE(ec);
        return token;
    };
    const std::string token_k1 = make("s1", "k1");
    const std::string token_k2 = make("s2", "k2");

    // First request fetches and verifies.
    CHECK(dispatch(router, make_request("/me", Method::Get, {{"authorization", "Bearer " + token_k1}},
                                        Body(Body::Reader{}), std::string{}, false, nullptr, &context))
              ->last_body == "alice");
    CHECK(*calls == 1);
    // TTL is fresh: no second fetch.
    CHECK(dispatch(router, make_request("/me", Method::Get, {{"authorization", "Bearer " + token_k1}},
                                        Body(Body::Reader{}), std::string{}, false, nullptr, &context))
              ->last_body == "alice");
    CHECK(*calls == 1);
    // Unknown kid forces a refresh; the retry verifies k2.
    CHECK(dispatch(router, make_request("/me", Method::Get, {{"authorization", "Bearer " + token_k2}},
                                        Body(Body::Reader{}), std::string{}, false, nullptr, &context))
              ->last_body == "alice");
    CHECK(*calls == 2);
    // Unknown kid after refresh fails without breaking cached keys.
    const std::string token_bad = make("s3", "k3");
    CHECK(dispatch(router, make_request("/me", Method::Get, {{"authorization", "Bearer " + token_bad}},
                                        Body(Body::Reader{}), std::string{}, false, nullptr, &context))
              ->last_status == status::unauthorized);
    CHECK(dispatch(router, make_request("/me", Method::Get, {{"authorization", "Bearer " + token_k1}},
                                        Body(Body::Reader{}), std::string{}, false, nullptr, &context))
              ->last_body == "alice");
}

TEST_CASE("auth: JWT remote JWKS cold-start reentrant fetch does not reject", "[auth][jwt][jwks]") {
    const std::int64_t now = now_unix();
    JwtClaims claims = sample_claims(now);
    JwtSignOptions options;
    options.alg = "HS256";
    options.kid = "k1";
    options.secret = "s1";
    auto [sign_ec, token] = sign_jwt(claims, options);
    REQUIRE_FALSE(sign_ec);
    const std::string jwks = oct_jwks("k1", "HS256", "s1");

    struct State {
        int calls{0};
        bool nested_ok{false};
        JwtVerifier *verifier{nullptr};
        std::string token;
        std::int64_t now{0};
    };
    corosio::io_context context{1};
    auto state = std::make_shared<State>();
    state->token = token;
    state->now = now;
    JwtConfig config;
    config.algorithms = {"HS256"};
    config.issuer = "iss";
    config.audience = "aud";
    config.jwks_url = "https://idp.example/jwks";
    config.jwks_ttl = std::chrono::seconds{300};
    config.jwks_refresh_interval = std::chrono::seconds{30};
    config.jwks_fetcher = [state, jwks, &context](corosio::io_context &, std::string_view,
                                                  std::size_t) -> capy::task<Result<std::string>> {
        ++state->calls;
        if (state->calls == 1) {
            // Simulate a second worker arriving while the first cold-start
            // fetch is still in flight (same thread, nested coroutine).
            auto nested_request =
                make_request("/nested", Method::Get, {}, Body(Body::Reader{}), std::string{}, false, nullptr, &context);
            auto [ec, verified] = co_await state->verifier->verify_async(context, state->token, state->now);
            state->nested_ok = !ec && verified.subject == "alice";
        }
        co_return Result<std::string>{Error{}, jwks};
    };
    JwtVerifier verifier(config);
    state->verifier = &verifier;
    auto request = make_request("/me", Method::Get, {}, Body(Body::Reader{}), std::string{}, false, nullptr, &context);
    bool outer_ok = false;
    run_task([&]() -> capy::task<> {
        auto [ec, verified] = co_await verifier.verify_async(context, token, now);
        outer_ok = !ec && verified.subject == "alice";
        co_return;
    }());
    CHECK(state->nested_ok);
    CHECK(outer_ok);
    CHECK(state->calls == 2);
}

TEST_CASE("auth: JWT accepts fractional NumericDate and null optional claims", "[auth][jwt]") {
    const std::int64_t now = 1'700'000'000;
    JwtSignOptions options;
    options.alg = "HS256";
    options.secret = "secret";
    const std::string payload =
        R"({"sub":"alice","iss":"iss","aud":"aud","exp":1700003600.5,"nbf":1700000000.5,"iat":1700000000.5,"scope":null,"roles":null,"jti":null})";
    auto [sign_ec, token] = sign_jwt(payload, options);
    REQUIRE_FALSE(sign_ec);

    JwtConfig config;
    config.algorithms = {"HS256"};
    config.secret = "secret";
    config.issuer = "iss";
    config.audience = "aud";
    auto [ec, claims] = verify_jwt(token, config, now);
    REQUIRE_FALSE(ec);
    CHECK(claims.subject == "alice");
    CHECK(claims.expires_unix == 1'700'003'601);
    CHECK(claims.not_before_unix == 1'700'000'001);
    CHECK(claims.issued_at_unix == 1'700'000'001);
    CHECK(claims.scopes.empty());
    CHECK(claims.roles.empty());
}

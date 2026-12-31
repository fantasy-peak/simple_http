// JWT middleware: bearer extraction, claim checks, scope/role enforcement,
// RS256/ES256 and JWKS key selection. Ported from the JWT half of
// test/unit/test_framework.cpp; the pure verifier is covered by
// next/test/jwt_test.cpp, this file drives middleware through the Router.

#include <catch2/catch_test_macros.hpp>

#include <openssl/bn.h>
#include <openssl/core_names.h>
#include <openssl/ec.h>
#include <openssl/ecdsa.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/pem.h>
#include <openssl/rsa.h>

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

#include <simple_http/core/async_types.h>
#include <simple_http/core/base64.h>
#include <simple_http/core/http_date.h>
#include <simple_http/core/http_field.h>
#include <simple_http/core/http_status.h>
#include <simple_http/http/request.h>
#include <simple_http/http/response.h>
#include <simple_http/http/router.h>
#include <simple_http/middleware/auth/jwt.h>

#include "coro_test_support.h"

using namespace simple_http;
using namespace simple_http::coro_test;

namespace {

std::string hs256_token(std::string_view header, std::string_view payload, std::string_view secret) {
    const std::string input = base64_url_encode(header) + "." + base64_url_encode(payload);
    unsigned char digest[EVP_MAX_MD_SIZE]{};
    unsigned int length = 0;
    HMAC(EVP_sha256(), secret.data(), static_cast<int>(secret.size()),
         reinterpret_cast<const unsigned char *>(input.data()), input.size(), digest, &length);
    return input + "." +
           base64_url_encode(
               std::string_view{reinterpret_cast<const char *>(digest), static_cast<std::size_t>(length)});
}

std::string jwt_payload(std::string_view subject, std::string_view scope, std::int64_t exp) {
    return std::string{"{\"sub\":\""} + std::string{subject} + "\",\"scope\":\"" + std::string{scope} +
           "\",\"roles\":[\"admin\"],\"iss\":\"iss\",\"aud\":\"aud\",\"exp\":" + std::to_string(exp) +
           ",\"nbf\":0,\"iat\":0}";
}

using PkeyPtr = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;

struct TestKey {
    PkeyPtr key{nullptr, EVP_PKEY_free};
    std::string public_pem;
};

std::string public_pem(EVP_PKEY *key) {
    BIO *bio = BIO_new(BIO_s_mem());
    REQUIRE(bio != nullptr);
    REQUIRE(PEM_write_bio_PUBKEY(bio, key) == 1);
    BUF_MEM *memory = nullptr;
    BIO_get_mem_ptr(bio, &memory);
    std::string pem(memory->data, memory->length);
    BIO_free(bio);
    return pem;
}

TestKey make_rsa_key() {
    EVP_PKEY_CTX *ctx = EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, nullptr);
    REQUIRE(ctx != nullptr);
    REQUIRE(EVP_PKEY_keygen_init(ctx) == 1);
    REQUIRE(EVP_PKEY_CTX_set_rsa_keygen_bits(ctx, 2048) == 1);
    EVP_PKEY *raw = nullptr;
    REQUIRE(EVP_PKEY_keygen(ctx, &raw) == 1);
    EVP_PKEY_CTX_free(ctx);
    TestKey out{PkeyPtr{raw, EVP_PKEY_free}, {}};
    out.public_pem = public_pem(raw);
    return out;
}

TestKey make_ec_key() {
    EVP_PKEY_CTX *ctx = EVP_PKEY_CTX_new_id(EVP_PKEY_EC, nullptr);
    REQUIRE(ctx != nullptr);
    REQUIRE(EVP_PKEY_keygen_init(ctx) == 1);
    REQUIRE(EVP_PKEY_CTX_set_ec_paramgen_curve_nid(ctx, NID_X9_62_prime256v1) == 1);
    EVP_PKEY *raw = nullptr;
    REQUIRE(EVP_PKEY_keygen(ctx, &raw) == 1);
    EVP_PKEY_CTX_free(ctx);
    TestKey out{PkeyPtr{raw, EVP_PKEY_free}, {}};
    out.public_pem = public_pem(raw);
    return out;
}

std::string sign_evp(EVP_PKEY *key, std::string_view input) {
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    REQUIRE(ctx != nullptr);
    REQUIRE(EVP_DigestSignInit(ctx, nullptr, EVP_sha256(), nullptr, key) == 1);
    REQUIRE(EVP_DigestSignUpdate(ctx, input.data(), input.size()) == 1);
    std::size_t length = 0;
    REQUIRE(EVP_DigestSignFinal(ctx, nullptr, &length) == 1);
    std::string signature(length, '\0');
    REQUIRE(EVP_DigestSignFinal(ctx, reinterpret_cast<unsigned char *>(signature.data()), &length) == 1);
    signature.resize(length);
    EVP_MD_CTX_free(ctx);
    return signature;
}

std::string ecdsa_der_to_raw(std::string_view der) {
    const unsigned char *cursor = reinterpret_cast<const unsigned char *>(der.data());
    ECDSA_SIG *sig = d2i_ECDSA_SIG(nullptr, &cursor, static_cast<long>(der.size()));
    REQUIRE(sig != nullptr);
    const BIGNUM *r = nullptr;
    const BIGNUM *s = nullptr;
    ECDSA_SIG_get0(sig, &r, &s);
    std::string raw(64, '\0');
    REQUIRE(BN_bn2binpad(r, reinterpret_cast<unsigned char *>(raw.data()), 32) == 32);
    REQUIRE(BN_bn2binpad(s, reinterpret_cast<unsigned char *>(raw.data()) + 32, 32) == 32);
    ECDSA_SIG_free(sig);
    return raw;
}

std::string jws(std::string_view header, std::string_view payload, std::string_view signature) {
    return base64_url_encode(header) + "." + base64_url_encode(payload) + "." + base64_url_encode(signature);
}

std::string b64_bn(const BIGNUM *value) {
    std::string bytes(BN_num_bytes(value), '\0');
    BN_bn2bin(value, reinterpret_cast<unsigned char *>(bytes.data()));
    return base64_url_encode(bytes);
}

std::string rsa_jwk(EVP_PKEY *key, std::string_view kid) {
    BIGNUM *n = nullptr;
    BIGNUM *e = nullptr;
    REQUIRE(EVP_PKEY_get_bn_param(key, OSSL_PKEY_PARAM_RSA_N, &n) == 1);
    REQUIRE(EVP_PKEY_get_bn_param(key, OSSL_PKEY_PARAM_RSA_E, &e) == 1);
    std::string json = "{\"kty\":\"RSA\",\"kid\":\"" + std::string{kid} + "\",\"alg\":\"RS256\",\"n\":\"" + b64_bn(n) +
                       "\",\"e\":\"" + b64_bn(e) + "\"}";
    BN_free(n);
    BN_free(e);
    return json;
}

std::string ec_jwk(EVP_PKEY *key, std::string_view kid) {
    unsigned char point[65]{};
    std::size_t length = 0;
    REQUIRE(EVP_PKEY_get_octet_string_param(key, OSSL_PKEY_PARAM_PUB_KEY, point, sizeof(point), &length) == 1);
    REQUIRE((length == 65 && point[0] == 0x04));
    const std::string_view x{reinterpret_cast<const char *>(point + 1), 32};
    const std::string_view y{reinterpret_cast<const char *>(point + 33), 32};
    return "{\"kty\":\"EC\",\"kid\":\"" + std::string{kid} + "\",\"alg\":\"ES256\",\"crv\":\"P-256\",\"x\":\"" +
           base64_url_encode(x) + "\",\"y\":\"" + base64_url_encode(y) + "\"}";
}

std::shared_ptr<Request> bearer_request(std::string token, std::string path = "/me") {
    return make_request(std::move(path), Method::Get, {{"authorization", "Bearer " + std::move(token)}});
}

} // namespace

TEST_CASE("framework: JWT verifies HS256, claims and scopes", "[framework][jwt]") {
    Router router;
    router.use(middleware::jwt(JwtMiddlewareConfig{
        .verification = JwtConfig{.algorithms = {"HS256"}, .secret = "secret", .issuer = "iss", .audience = "aud"}}));
    router.get("/me", [](Request &req, Response &res) -> Task {
        const JwtClaims *identity = principal(req);
        if (identity == nullptr) {
            co_await res.status(status::internal_server_error).send("no principal");
            co_return;
        }
        std::string scopes;
        for (const auto &scope : identity->scopes) {
            scopes += (scopes.empty() ? "" : ",") + scope;
        }
        co_await res.status(status::ok).send(identity->subject + ":" + scopes);
    });
    router.route({Method::Get}, "/write", {middleware::require_scope("write")},
                 [](Request &, Response &res) -> Task { co_await res.status(status::no_content).send(""); });

    const std::string header = R"({"alg":"HS256","typ":"JWT"})";
    const std::string payload = jwt_payload("alice", "read write", now_unix() + 3600);
    const std::string token = hs256_token(header, payload, "secret");

    CHECK(dispatch(router, bearer_request(token))->last_body == "alice:read,write");

    auto missing_sink = dispatch(router, make_request("/me"));
    CHECK(missing_sink->last_status == status::unauthorized);
    // RFC 6750 §3.1: no credentials means no error code in the challenge.
    CHECK(missing_sink->header(field::www_authenticate) == "Bearer");

    auto bad_key_sink = dispatch(router, bearer_request(hs256_token(header, payload, "wrong")));
    CHECK(bad_key_sink->last_status == status::unauthorized);
    CHECK(bad_key_sink->header(field::www_authenticate).find("error=\"invalid_token\"") != std::string::npos);

    CHECK(dispatch(router, bearer_request(hs256_token(header, payload, "wrong")))->last_status == status::unauthorized);
    CHECK(
        dispatch(router, bearer_request(hs256_token(header, jwt_payload("alice", "read", now_unix() - 3600), "secret")))
            ->last_status == status::unauthorized);

    auto forbidden_sink =
        dispatch(router, bearer_request(hs256_token(header, jwt_payload("alice", "read", now_unix() + 3600), "secret"),
                                        "/write"));
    CHECK(forbidden_sink->last_status == status::forbidden);
    CHECK(forbidden_sink->header(field::www_authenticate).find("error=\"insufficient_scope\"") != std::string::npos);
    CHECK(dispatch(router, bearer_request(token, "/write"))->last_status == status::no_content);
}

TEST_CASE("framework: JWT treats a negative leeway as zero", "[framework][jwt]") {
    // A negative leeway must be clamped rather than wrapping to 2^64-1 (which
    // accepted every expired token).
    Router router;
    JwtConfig config;
    config.secret = "secret";
    config.leeway = std::chrono::seconds{-1};
    router.use(middleware::jwt(JwtMiddlewareConfig{.verification = config}));
    router.get("/me", [](Request &, Response &res) -> Task { co_await res.send("ok"); });

    const std::string header = R"({"alg":"HS256","typ":"JWT"})";
    CHECK(
        dispatch(router, bearer_request(hs256_token(header, jwt_payload("alice", "read", now_unix() - 3600), "secret")))
            ->last_status == status::unauthorized);
}

TEST_CASE("framework: JWT rejects malformed, unsigned and mismatched tokens", "[framework][jwt]") {
    const std::string header = R"({"alg":"HS256","typ":"JWT"})";
    const auto now = now_unix();

    const auto claims = [](std::string_view iss, std::string_view aud, std::int64_t exp, std::int64_t nbf,
                           std::string_view roles) {
        return "{\"sub\":\"alice\",\"scope\":\"read\",\"roles\":[" + std::string{roles} + "],\"iss\":\"" +
               std::string{iss} + "\",\"aud\":\"" + std::string{aud} + "\",\"exp\":" + std::to_string(exp) +
               ",\"nbf\":" + std::to_string(nbf) + "}";
    };

    Router router;
    router.use(middleware::jwt(JwtMiddlewareConfig{
        .verification = JwtConfig{.algorithms = {"HS256"}, .secret = "secret", .issuer = "iss", .audience = "aud"}}));
    router.get("/me", [](Request &req, Response &res) -> Task {
        const JwtClaims *identity = principal(req);
        co_await res.status(status::ok).send(identity ? identity->subject : std::string{"none"});
    });
    router.route({Method::Get}, "/admin", {middleware::require_role("admin")},
                 [](Request &, Response &res) -> Task { co_await res.send("admin"); });

    const std::string admin_roles = R"("admin")";
    const std::string user_roles = R"("user")";
    const std::string valid = hs256_token(header, claims("iss", "aud", now + 3600, 0, admin_roles), "secret");
    CHECK(dispatch(router, bearer_request(valid))->last_body == "alice");

    // exp / nbf / iss / aud claims.
    CHECK(dispatch(router,
                   bearer_request(hs256_token(header, claims("iss", "aud", now - 3600, 0, admin_roles), "secret")))
              ->last_status == status::unauthorized);
    CHECK(dispatch(router, bearer_request(hs256_token(header, claims("iss", "aud", now + 3600, now + 3600, admin_roles),
                                                      "secret")))
              ->last_status == status::unauthorized);
    CHECK(dispatch(router,
                   bearer_request(hs256_token(header, claims("other", "aud", now + 3600, 0, admin_roles), "secret")))
              ->last_status == status::unauthorized);
    CHECK(dispatch(router,
                   bearer_request(hs256_token(header, claims("iss", "other", now + 3600, 0, admin_roles), "secret")))
              ->last_status == status::unauthorized);
    // require_exp is on by default.
    CHECK(dispatch(router, bearer_request(hs256_token(header, R"({"sub":"alice","iss":"iss","aud":"aud"})", "secret")))
              ->last_status == status::unauthorized);

    // Signature and algorithm allowlist.
    CHECK(
        dispatch(router, bearer_request(hs256_token(header, claims("iss", "aud", now + 3600, 0, admin_roles), "wrong")))
            ->last_status == status::unauthorized);
    const std::string unsigned_token = base64_url_encode(R"({"alg":"none"})") + "." +
                                       base64_url_encode(claims("iss", "aud", now + 3600, 0, admin_roles)) + ".";
    CHECK(dispatch(router, bearer_request(unsigned_token))->last_status == status::unauthorized);

    TestKey rsa = make_rsa_key();
    Router rs_only;
    rs_only.use(middleware::jwt(JwtMiddlewareConfig{
        .verification =
            JwtConfig{.algorithms = {"RS256"}, .public_key_pem = rsa.public_pem, .issuer = "iss", .audience = "aud"}}));
    rs_only.get("/me", [](Request &, Response &res) -> Task { co_await res.send("rs"); });
    // Algorithm confusion: an HS256 token must not be accepted by an RS256-only
    // verifier even though its MAC would verify.
    CHECK(dispatch(rs_only, bearer_request(valid))->last_status == status::unauthorized);

    // Malformed compact JWS and a non-Bearer scheme.
    CHECK(dispatch(router, bearer_request("not-a-jwt"))->last_status == status::unauthorized);
    CHECK(dispatch(router, bearer_request("a.b"))->last_status == status::unauthorized);
    CHECK(dispatch(router, make_request("/me", Method::Get, {{"authorization", "Basic abc"}}))->last_status ==
          status::unauthorized);

    // require_role: a valid but under-privileged token is 403, not 401.
    const std::string user_token = hs256_token(header, claims("iss", "aud", now + 3600, 0, user_roles), "secret");
    CHECK(dispatch(router, bearer_request(user_token, "/admin"))->last_status == status::forbidden);
    CHECK(dispatch(router, bearer_request(valid, "/admin"))->last_body == "admin");

    // optional=true: no header passes through anonymously; an invalid token is
    // still rejected.
    Router optional;
    optional.use(middleware::jwt(JwtMiddlewareConfig{
        .verification = JwtConfig{.algorithms = {"HS256"}, .secret = "secret", .issuer = "iss", .audience = "aud"},
        .optional = true}));
    optional.get("/me", [](Request &req, Response &res) -> Task {
        const JwtClaims *identity = principal(req);
        co_await res.status(status::ok).send(identity ? identity->subject : std::string{"none"});
    });
    CHECK(dispatch(optional, make_request("/me"))->last_body == "none");
    CHECK(dispatch(optional,
                   bearer_request(hs256_token(header, claims("iss", "aud", now + 3600, 0, admin_roles), "wrong")))
              ->last_status == status::unauthorized);
}

TEST_CASE("framework: JWT verifies RS256 and ES256 signatures", "[framework][jwt]") {
    const std::string payload = jwt_payload("alice", "read", now_unix() + 3600);

    TestKey rsa = make_rsa_key();
    const std::string rs_header = R"({"alg":"RS256","typ":"JWT"})";
    const std::string rs_input = base64_url_encode(rs_header) + "." + base64_url_encode(payload);
    const std::string rs_token = jws(rs_header, payload, sign_evp(rsa.key.get(), rs_input));

    Router rs_router;
    rs_router.use(middleware::jwt(JwtMiddlewareConfig{
        .verification =
            JwtConfig{.algorithms = {"RS256"}, .public_key_pem = rsa.public_pem, .issuer = "iss", .audience = "aud"}}));
    rs_router.get("/me", [](Request &, Response &res) -> Task { co_await res.send("rs"); });
    CHECK(dispatch(rs_router, bearer_request(rs_token))->last_body == "rs");

    TestKey ec = make_ec_key();
    const std::string es_header = R"({"alg":"ES256","typ":"JWT"})";
    const std::string es_input = base64_url_encode(es_header) + "." + base64_url_encode(payload);
    const std::string es_token = jws(es_header, payload, ecdsa_der_to_raw(sign_evp(ec.key.get(), es_input)));

    Router es_router;
    es_router.use(middleware::jwt(JwtMiddlewareConfig{
        .verification =
            JwtConfig{.algorithms = {"ES256"}, .public_key_pem = ec.public_pem, .issuer = "iss", .audience = "aud"}}));
    es_router.get("/me", [](Request &, Response &res) -> Task { co_await res.send("es"); });
    CHECK(dispatch(es_router, bearer_request(es_token))->last_body == "es");
}

TEST_CASE("framework: JWKS selects RSA/EC keys by kid", "[framework][jwt][jwks]") {
    TestKey rsa = make_rsa_key();
    TestKey ec = make_ec_key();
    const std::string payload = jwt_payload("alice", "read", now_unix() + 3600);
    const std::string jwks = R"({"keys":[)" + rsa_jwk(rsa.key.get(), "rsa1") + "," + ec_jwk(ec.key.get(), "ec1") + "]}";

    const auto sign = [](EVP_PKEY *key, std::string_view alg, std::string_view input) {
        std::string signature = sign_evp(key, input);
        return alg == "ES256" ? ecdsa_der_to_raw(signature) : signature;
    };
    const auto make_token = [&](EVP_PKEY *key, std::string alg, std::string kid) {
        std::string header = R"({"alg":")" + alg + R"(","typ":"JWT","kid":")" + kid + R"("})";
        const std::string input = base64_url_encode(header) + "." + base64_url_encode(payload);
        return jws(header, payload, sign(key, alg, input));
    };
    const auto make_no_kid_token = [&](EVP_PKEY *key, std::string alg) {
        std::string header = R"({"alg":")" + alg + R"(","typ":"JWT"})";
        const std::string input = base64_url_encode(header) + "." + base64_url_encode(payload);
        return jws(header, payload, sign(key, alg, input));
    };

    Router router;
    router.use(middleware::jwt(JwtMiddlewareConfig{
        .verification =
            JwtConfig{.algorithms = {"RS256", "ES256"}, .jwks_json = jwks, .issuer = "iss", .audience = "aud"}}));
    router.get("/me", [](Request &, Response &res) -> Task { co_await res.send("ok"); });

    CHECK(dispatch(router, bearer_request(make_token(rsa.key.get(), "RS256", "rsa1")))->last_body == "ok");
    CHECK(dispatch(router, bearer_request(make_token(ec.key.get(), "ES256", "ec1")))->last_body == "ok");
    CHECK(dispatch(router, bearer_request(make_token(rsa.key.get(), "RS256", "nope")))->last_status ==
          status::unauthorized);
    // No kid is fine when the algorithm leaves exactly one candidate.
    CHECK(dispatch(router, bearer_request(make_no_kid_token(rsa.key.get(), "RS256")))->last_body == "ok");
    {
        const std::string header = R"({"alg":"ES256","typ":"JWT","kid":"rsa1"})";
        const std::string input = base64_url_encode(header) + "." + base64_url_encode(payload);
        CHECK(dispatch(router, bearer_request(jws(header, payload, sign_evp(rsa.key.get(), input))))->last_status ==
              status::unauthorized);
    }

    // ...but is rejected when several keys share the algorithm.
    Router ambiguous;
    ambiguous.use(middleware::jwt(
        JwtMiddlewareConfig{.verification = JwtConfig{.algorithms = {"RS256"},
                                                      .jwks_json = R"({"keys":[)" + rsa_jwk(rsa.key.get(), "rsa1") +
                                                                   "," + rsa_jwk(rsa.key.get(), "rsa2") + "]}",
                                                      .issuer = "iss",
                                                      .audience = "aud"}}));
    ambiguous.get("/me", [](Request &, Response &res) -> Task { co_await res.send("ambiguous"); });
    CHECK(dispatch(ambiguous, bearer_request(make_no_kid_token(rsa.key.get(), "RS256")))->last_status ==
          status::unauthorized);

    // A single key is usable without a kid.
    Router single;
    single.use(middleware::jwt(JwtMiddlewareConfig{
        .verification = JwtConfig{.algorithms = {"RS256"},
                                  .jwks_json = R"({"keys":[)" + rsa_jwk(rsa.key.get(), "rsa1") + "]}",
                                  .issuer = "iss",
                                  .audience = "aud"}}));
    single.get("/me", [](Request &, Response &res) -> Task { co_await res.send("single"); });
    CHECK(dispatch(single, bearer_request(make_no_kid_token(rsa.key.get(), "RS256")))->last_body == "single");
}

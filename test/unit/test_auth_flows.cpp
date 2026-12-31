// Session/cookie-session/CSRF/OAuth2/OIDC authentication flows.

#include <catch2/catch_test_macros.hpp>

#include <openssl/bn.h>
#include <openssl/core_names.h>
#include <openssl/evp.h>
#include <openssl/pem.h>

#include <chrono>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <simple_http/auth/oauth2.h>
#include <simple_http/auth/oidc.h>
#include <simple_http/core/async_types.h>
#include <simple_http/core/base64.h>
#include <simple_http/core/http_date.h>
#include <simple_http/core/http_field.h>
#include <simple_http/core/http_status.h>
#include <simple_http/detail/auth.h>
#include <simple_http/http/request.h>
#include <simple_http/http/response.h>
#include <simple_http/http/router.h>
#include <simple_http/middleware/auth/oidc.h>
#include <simple_http/middleware/cookie_session.h>
#include <simple_http/middleware/csrf.h>
#include <simple_http/middleware/session.h>

#include "coro_test_support.h"

using namespace simple_http;
using namespace simple_http::coro_test;

namespace {

std::string bio_string(BIO *bio) {
    BUF_MEM *memory = nullptr;
    BIO_get_mem_ptr(bio, &memory);
    REQUIRE(memory != nullptr);
    return std::string(memory->data, memory->length);
}

struct RsaKey {
    std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key{nullptr, EVP_PKEY_free};
    std::string private_pem;
    std::string public_pem;
};

RsaKey gen_rsa_key() {
    EVP_PKEY_CTX *ctx = EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, nullptr);
    REQUIRE(ctx != nullptr);
    REQUIRE(EVP_PKEY_keygen_init(ctx) == 1);
    REQUIRE(EVP_PKEY_CTX_set_rsa_keygen_bits(ctx, 2048) == 1);
    EVP_PKEY *raw = nullptr;
    REQUIRE(EVP_PKEY_keygen(ctx, &raw) == 1);
    EVP_PKEY_CTX_free(ctx);
    RsaKey out{};
    out.key.reset(raw);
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

std::string b64_bn(const BIGNUM *value) {
    std::string bytes(static_cast<std::size_t>(BN_num_bytes(value)), '\0');
    BN_bn2bin(value, reinterpret_cast<unsigned char *>(bytes.data()));
    return base64_url_encode(bytes);
}

std::string rsa_jwks(EVP_PKEY *key, std::string_view kid) {
    BIGNUM *n = nullptr;
    BIGNUM *e = nullptr;
    REQUIRE(EVP_PKEY_get_bn_param(key, OSSL_PKEY_PARAM_RSA_N, &n) == 1);
    REQUIRE(EVP_PKEY_get_bn_param(key, OSSL_PKEY_PARAM_RSA_E, &e) == 1);
    const std::string json = R"({"keys":[{"kty":"RSA","kid":")" + std::string{kid} + R"(","alg":"RS256","n":")" +
                             b64_bn(n) + R"(","e":")" + b64_bn(e) + R"("}]})";
    BN_free(n);
    BN_free(e);
    return json;
}

template <typename T> Result<T> run_result(capy::task<Result<T>> task) {
    auto holder = std::make_shared<std::optional<Result<T>>>();
    run_task([holder, task = std::move(task)]() mutable -> capy::task<> {
        *holder = co_await std::move(task);
        co_return;
    }());
    REQUIRE(holder->has_value());
    return std::move(**holder);
}

} // namespace

TEST_CASE("auth: session supports flash, fresh, destroy and domain cookies", "[auth][session]") {
    auto store = std::make_shared<MemorySessionStore>();
    Router router;
    router.use(middleware::session(store, SessionConfig{
                                              .cookie_name = "sid",
                                              .secure = false,
                                              .domain = "example.com",
                                          }));
    router.get("/login", [](Request &req, Response &res) -> Task {
        auto *state = session(req);
        REQUIRE(state != nullptr);
        state->set("uid", "7");
        state->set_flash("notice", "welcome");
        co_await res.send("ok");
    });
    router.get("/read", [](Request &req, Response &res) -> Task {
        auto *state = session(req);
        const std::string flash = state ? state->take_flash("notice").value_or("") : std::string{};
        const std::string uid = state ? std::string{state->get("uid").value_or("")} : std::string{};
        const std::string fresh = state && state->fresh() ? "fresh" : "loaded";
        co_await res.send(flash + "|" + uid + "|" + fresh);
    });
    router.get("/destroy", [](Request &req, Response &res) -> Task {
        auto *state = session(req);
        if (state != nullptr) {
            state->destroy();
        }
        co_await res.send("bye");
    });

    auto login_sink = dispatch(router, make_request("/login"));
    REQUIRE(login_sink->has_header(field::set_cookie));
    const std::string set_cookie = login_sink->header(field::set_cookie);
    CHECK(set_cookie.find("Domain=example.com") != std::string::npos);
    const std::string id = cookie_value(set_cookie);
    REQUIRE_FALSE(id.empty());

    auto read_sink = dispatch(router, make_request("/read", Method::Get, {{"cookie", "sid=" + id}}));
    CHECK(read_sink->last_body == "welcome|7|loaded");
    auto read2 = dispatch(router, make_request("/read", Method::Get, {{"cookie", "sid=" + id}}));
    CHECK(read2->last_body == "|7|loaded");

    auto fresh_sink = dispatch(router, make_request("/read"));
    CHECK(fresh_sink->last_body == "||fresh");

    auto destroy_sink = dispatch(router, make_request("/destroy", Method::Get, {{"cookie", "sid=" + id}}));
    CHECK(destroy_sink->last_body == "bye");
    const auto cookies_after_destroy = destroy_sink->last_headers.get_all(field::set_cookie);
    REQUIRE(cookies_after_destroy.size() == 1);
    CHECK(cookies_after_destroy.front().find("Max-Age=0") != std::string_view::npos);
    CHECK(store->size() == 0);
    auto after_destroy = dispatch(router, make_request("/read", Method::Get, {{"cookie", "sid=" + id}}));
    CHECK(after_destroy->last_body == "||fresh");
}

TEST_CASE("auth: cookie_session encrypts, rotates keys and expires on destroy", "[auth][session][cookie]") {
    const std::string key1 = "0123456789abcdef0123456789abcdef";
    const std::string key2 = "fedcba9876543210fedcba9876543210";

    const auto make_router = [](std::vector<std::string> keys) {
        Router router;
        router.use(middleware::cookie_session(CookieSessionConfig{
            .cookie = SessionConfig{.cookie_name = "csid", .secure = false, .rolling = false},
            .keys = std::move(keys),
            .skip_empty = true,
        }));
        router.get("/set", [](Request &req, Response &res) -> Task {
            auto *state = session(req);
            const auto uid = req.query() == "43" ? std::string{"43"} : std::string{"42"};
            if (state != nullptr) {
                state->set("uid", uid);
            }
            co_await res.send("set");
        });
        router.get("/get", [](Request &req, Response &res) -> Task {
            auto *state = session(req);
            co_await res.send(state ? std::string{state->get("uid").value_or("none")} : std::string{"nosession"});
        });
        router.get("/destroy", [](Request &req, Response &res) -> Task {
            if (auto *state = session(req)) {
                state->destroy();
            }
            co_await res.send("bye");
        });
        return router;
    };

    Router router = make_router({key1});
    auto untouched = dispatch(router, make_request("/get"));
    CHECK(untouched->last_body == "none");
    CHECK_FALSE(untouched->has_header(field::set_cookie));

    auto set_sink = dispatch(router, make_request("/set"));
    REQUIRE(set_sink->has_header(field::set_cookie));
    const std::string cookie = cookie_value(set_sink->header(field::set_cookie));
    REQUIRE_FALSE(cookie.empty());
    CHECK(cookie.find("42") == std::string::npos);

    auto get_sink = dispatch(router, make_request("/get", Method::Get, {{"cookie", "csid=" + cookie}}));
    CHECK(get_sink->last_body == "42");

    // Tampering with the ciphertext fails closed and starts a fresh session.
    std::string tampered = cookie;
    tampered[tampered.size() - 1] = tampered.back() == 'A' ? 'B' : 'A';
    auto tampered_sink = dispatch(router, make_request("/get", Method::Get, {{"cookie", "csid=" + tampered}}));
    CHECK(tampered_sink->last_body == "none");

    // A different key cannot decrypt the cookie.
    Router other_key = make_router({key2});
    CHECK(dispatch(other_key, make_request("/get", Method::Get, {{"cookie", "csid=" + cookie}}))->last_body == "none");

    // Key rotation: old key still decrypts, new writes use the first key.
    Router rotated = make_router({key2, key1});
    auto rotated_get = dispatch(rotated, make_request("/get", Method::Get, {{"cookie", "csid=" + cookie}}));
    CHECK(rotated_get->last_body == "42");
    auto rotated_set = dispatch(rotated, make_request("/set?43", Method::Get, {{"cookie", "csid=" + cookie}}));
    // query() is "43"; handler compares req.query() == "43".
    REQUIRE(rotated_set->has_header(field::set_cookie));
    const std::string new_cookie = cookie_value(rotated_set->header(field::set_cookie));
    CHECK(dispatch(other_key, make_request("/get", Method::Get, {{"cookie", "csid=" + new_cookie}}))->last_body ==
          "43");
    CHECK(dispatch(router, make_request("/get", Method::Get, {{"cookie", "csid=" + new_cookie}}))->last_body == "none");

    // Expired payloads are rejected even when authenticated.
    SessionData expired_data;
    expired_data.values["uid"] = "old";
    std::string sealed;
    REQUIRE(detail::seal_cookie_session(key1, "id", expired_data, now_unix() - 10, sealed));
    CHECK(dispatch(router, make_request("/get", Method::Get, {{"cookie", "csid=" + sealed}}))->last_body == "none");

    // Destroy emits an expired cookie.
    auto destroy_sink = dispatch(router, make_request("/destroy", Method::Get, {{"cookie", "csid=" + cookie}}));
    CHECK(destroy_sink->last_body == "bye");
    auto destroy_cookies = destroy_sink->last_headers.get_all(field::set_cookie);
    REQUIRE(destroy_cookies.size() == 1);
    CHECK(destroy_cookies.front().find("Max-Age=0") != std::string_view::npos);

    CHECK_THROWS_AS(middleware::cookie_session(CookieSessionConfig{}), std::invalid_argument);
    CHECK_THROWS_AS(middleware::cookie_session(CookieSessionConfig{.keys = {"short"}}), std::invalid_argument);
}

TEST_CASE("auth: CSRF accepts form and query tokens and replays the form body", "[auth][csrf]") {
    Router router;
    router.use(middleware::csrf(CsrfConfig{
        .cookie_name = "csrf",
        .header_name = "x-csrf-token",
        .secure = false,
        .query_param = "csrf_token",
    }));
    router.get("/token", [](Request &req, Response &res) -> Task { co_await res.send(std::string{csrf_token(req)}); });
    router.post("/submit", [](Request &req, Response &res) -> Task {
        auto [ec, body] = co_await req.body().read_all();
        co_await res.send(ec ? std::string{"err"} : body);
    });

    auto token_sink = dispatch(router, make_request("/token"));
    const std::string token = cookie_value(token_sink->header(field::set_cookie));
    REQUIRE_FALSE(token.empty());

    // Header missing, token in urlencoded form.
    auto form_sink = dispatch(
        router, make_request("/submit", Method::Post,
                             {{"cookie", "csrf=" + token}, {"content-type", "application/x-www-form-urlencoded"}},
                             body_from("name=bob&_csrf=" + token)));
    CHECK(form_sink->last_status == status::ok);
    CHECK(form_sink->last_body == "name=bob&_csrf=" + token);

    // Wrong form token is rejected.
    auto bad_form = dispatch(
        router, make_request("/submit", Method::Post,
                             {{"cookie", "csrf=" + token}, {"content-type", "application/x-www-form-urlencoded"}},
                             body_from("_csrf=wrong")));
    CHECK(bad_form->last_status == status::forbidden);

    // Query parameter fallback.
    auto query_sink =
        dispatch(router, make_request("/submit?csrf_token=" + token, Method::Post, {{"cookie", "csrf=" + token}}));
    CHECK(query_sink->last_status == status::ok);

    // Header wins over a bad form token.
    auto both_sink = dispatch(router, make_request("/submit", Method::Post,
                                                   {{"cookie", "csrf=" + token},
                                                    {"x-csrf-token", token},
                                                    {"content-type", "application/x-www-form-urlencoded"}},
                                                   body_from("_csrf=wrong")));
    CHECK(both_sink->last_status == status::ok);
    CHECK(both_sink->last_body == "_csrf=wrong");

    // A form body that exceeds the limit is rejected rather than letting a
    // valid query token authorize a partially consumed body.
    Router limited;
    bool ran = false;
    limited.use(middleware::csrf(CsrfConfig{
        .cookie_name = "csrf",
        .header_name = "x-csrf-token",
        .secure = false,
        .query_param = "csrf_token",
        .max_form_bytes = 8,
    }));
    limited.get("/token", [](Request &req, Response &res) -> Task { co_await res.send(std::string{csrf_token(req)}); });
    limited.post("/submit", [&ran](Request &, Response &res) -> Task {
        ran = true;
        co_await res.send("ok");
    });
    auto limited_token_sink = dispatch(limited, make_request("/token"));
    const std::string limited_token = cookie_value(limited_token_sink->header(field::set_cookie));
    REQUIRE_FALSE(limited_token.empty());
    auto too_large = dispatch(limited, make_request("/submit?csrf_token=" + limited_token, Method::Post,
                                                    {{"cookie", "csrf=" + limited_token},
                                                     {"content-type", "application/x-www-form-urlencoded"}},
                                                    body_from("_csrf=wrong&padding=0123456789")));
    CHECK(too_large->last_status == status::payload_too_large);
    CHECK_FALSE(ran);
}

TEST_CASE("auth: OAuth2 PKCE authorization requests and token responses", "[auth][oauth2]") {
    OAuth2Config config;
    config.client_id = "client-1";
    config.client_secret = "shh";
    config.authorization_endpoint = "https://idp.example/authorize?prompt=login";
    config.token_endpoint = "https://idp.example/token";
    config.redirect_uri = "https://app.example/callback";
    config.scopes = {"openid", "profile", "email"};

    auto [ec, request] = oauth2_authorization_request(config, /*use_pkce=*/true, /*include_nonce=*/true);
    REQUIRE_FALSE(ec);
    CHECK(request.url.starts_with("https://idp.example/authorize?prompt=login&"));
    CHECK(request.url.find("response_type=code") != std::string::npos);
    CHECK(request.url.find("client_id=client-1") != std::string::npos);
    CHECK(request.url.find("redirect_uri=https%3A%2F%2Fapp.example%2Fcallback") != std::string::npos);
    CHECK(request.url.find("scope=openid+profile+email") != std::string::npos);
    CHECK(request.url.find("state=" + request.state) != std::string::npos);
    CHECK(request.url.find("nonce=" + request.nonce) != std::string::npos);
    CHECK(request.url.find("code_challenge_method=S256") != std::string::npos);
    CHECK(request.url.find("code_challenge=" + detail::oauth_pkce_challenge(request.code_verifier)) !=
          std::string::npos);
    CHECK_FALSE(request.state.empty());
    CHECK_FALSE(request.nonce.empty());
    CHECK_FALSE(request.code_verifier.empty());

    OAuth2Config incomplete;
    CHECK(std::get<0>(oauth2_authorization_request(incomplete)) == make_error_code(OAuth2Errc::invalid_config));
    OAuth2Config cleartext = config;
    cleartext.authorization_endpoint = "http://idp.example/authorize";
    CHECK(std::get<0>(oauth2_authorization_request(cleartext)) == make_error_code(OAuth2Errc::invalid_config));
    cleartext.authorization_endpoint = "http://127.0.0.1:8080/authorize";
    CHECK_FALSE(std::get<0>(oauth2_authorization_request(cleartext)));
    // RFC 6749 §2.3.1 form-encodes client credentials before Base64.
    CHECK(detail::oauth_basic_auth_value("a b", "c+d:e") == base64_encode("a+b:c%2Bd%3Ae"));

    const std::int64_t now = 1'700'000'000;
    auto [tok_ec, token] = parse_oauth2_token_response(
        200,
        R"({"access_token":"at","token_type":"Bearer","expires_in":3600,"refresh_token":"rt","id_token":"idt","scope":"openid"})",
        now);
    REQUIRE_FALSE(tok_ec);
    CHECK(token.access_token == "at");
    CHECK(token.refresh_token == "rt");
    CHECK(token.id_token == "idt");
    CHECK(token.scope == "openid");
    CHECK(token.expires_at_unix == now + 3600);
    CHECK_FALSE(token.is_expired(now));
    CHECK(token.is_expired(now + 3600));

    CHECK(std::get<0>(parse_oauth2_token_response(200, R"({"error":"invalid_grant"})", now)) ==
          make_error_code(OAuth2Errc::token_endpoint_error));
    CHECK(std::get<0>(parse_oauth2_token_response(400, R"({"error":"invalid_grant"})", now)) ==
          make_error_code(OAuth2Errc::token_endpoint_error));
    CHECK(std::get<0>(parse_oauth2_token_response(400, R"({"access_token":"at"})", now)) ==
          make_error_code(OAuth2Errc::http_client_error));
    CHECK(std::get<0>(parse_oauth2_token_response(500, R"({"access_token":"at"})", now)) ==
          make_error_code(OAuth2Errc::http_error));
    CHECK(std::get<0>(parse_oauth2_token_response(500, "oops", now)) == make_error_code(OAuth2Errc::http_error));
    CHECK(std::get<0>(parse_oauth2_token_response(200, "{not json", now)) ==
          make_error_code(OAuth2Errc::invalid_response));
    CHECK(std::get<0>(parse_oauth2_token_response(200, R"({"token_type":"Bearer"})", now)) ==
          make_error_code(OAuth2Errc::invalid_response));

    // expires_in must not overflow int64.
    auto [big_ec, big_token] =
        parse_oauth2_token_response(200, R"({"access_token":"at","expires_in":9223372036854775807})", now);
    REQUIRE_FALSE(big_ec);
    CHECK(big_token.expires_at_unix == std::numeric_limits<std::int64_t>::max());
}

TEST_CASE("auth: OIDC discovery and ID token verification", "[auth][oidc]") {
    const std::string issuer = "https://idp.example";
    const std::string discovery_json = R"({
        "issuer": "https://idp.example",
        "authorization_endpoint": "https://idp.example/auth",
        "token_endpoint": "https://idp.example/token",
        "userinfo_endpoint": "https://idp.example/userinfo",
        "jwks_uri": "https://idp.example/jwks",
        "end_session_endpoint": "https://idp.example/logout"
    })";
    auto [disc_ec, discovery] = parse_oidc_discovery(discovery_json, issuer);
    REQUIRE_FALSE(disc_ec);
    CHECK(discovery.jwks_uri == "https://idp.example/jwks");
    CHECK(std::get<0>(parse_oidc_discovery(discovery_json, "https://other.example")) ==
          make_error_code(OAuth2Errc::issuer_mismatch));
    CHECK(std::get<0>(parse_oidc_discovery("{bad", issuer)) == make_error_code(OAuth2Errc::discovery_failed));
    {
        const std::string insecure = R"({
            "issuer": "https://idp.example",
            "authorization_endpoint": "https://idp.example/auth",
            "token_endpoint": "http://idp.example/token",
            "jwks_uri": "https://idp.example/jwks"
        })";
        CHECK(std::get<0>(parse_oidc_discovery(insecure, issuer)) == make_error_code(OAuth2Errc::discovery_failed));
    }

    RsaKey rsa = gen_rsa_key();
    JwtConfig jwt_config;
    jwt_config.algorithms = {"RS256"};
    jwt_config.jwks_json = rsa_jwks(rsa.key.get(), "kid-1");
    jwt_config.issuer = issuer;
    jwt_config.audience = "client-1";
    OidcVerifier verifier(issuer, "client-1", jwt_config);
    CHECK_THROWS_AS(OidcVerifier("", "client-1", jwt_config), std::invalid_argument);
    CHECK_THROWS_AS(OidcVerifier(issuer, "", jwt_config), std::invalid_argument);
    {
        JwtConfig conflicting = jwt_config;
        conflicting.issuer = "https://other.example";
        CHECK_THROWS_AS(OidcVerifier(issuer, "client-1", conflicting), std::invalid_argument);
    }
    {
        // The constructor enforces issuer/client_id even when JwtConfig omitted them.
        JwtConfig bare;
        bare.algorithms = {"RS256"};
        bare.jwks_json = rsa_jwks(rsa.key.get(), "kid-1");
        OidcVerifier bound(issuer, "client-1", bare);
        CHECK(bound.issuer() == issuer);
        CHECK(bound.client_id() == "client-1");
    }

    const std::int64_t now = 1'700'000'000;
    const auto sign_payload = [&](const std::string &payload) {
        JwtSignOptions options;
        options.alg = "RS256";
        options.kid = "kid-1";
        options.private_key_pem = rsa.private_pem;
        auto [ec, token] = sign_jwt(payload, options);
        REQUIRE_FALSE(ec);
        return token;
    };
    const auto make_payload = [&](std::string_view nonce, std::string_view sub, std::string_view aud_json,
                                  std::string_view azp) {
        return R"({"iss":")" + issuer + R"(","sub":")" + std::string{sub} + R"(","aud":)" + std::string{aud_json} +
               R"(,"exp":)" + std::to_string(now + 600) + R"(,"iat":)" + std::to_string(now) + R"(,"nonce":")" +
               std::string{nonce} + R"(","azp":")" + std::string{azp} +
               R"(","name":"Ada","email":"ada@example.com","email_verified":true})";
    };
    const auto make_id_token = [&](std::string_view nonce, std::string_view aud, std::string_view azp) {
        return sign_payload(make_payload(nonce, "user-1", "\"" + std::string{aud} + "\"", azp));
    };

    corosio::io_context context{1};
    const std::string token = make_id_token("nonce-1", "client-1", "client-1");
    auto [ec, verified] = run_result(verifier.verify_async(context, token, "nonce-1", now));
    REQUIRE_FALSE(ec);
    CHECK(verified.claims.subject == "user-1");
    CHECK(verified.nonce == "nonce-1");
    CHECK(verified.name == "Ada");
    CHECK(verified.email == "ada@example.com");
    CHECK(verified.email_verified);

    auto [nonce_ec, nonce_claims] = run_result(verifier.verify_async(context, token, "wrong", now));
    (void)nonce_claims;
    CHECK(nonce_ec == make_error_code(OAuth2Errc::invalid_id_token));

    const std::string bad_azp = make_id_token("nonce-1", "client-1", "someone-else");
    auto [azp_ec, azp_claims] = run_result(verifier.verify_async(context, bad_azp, "nonce-1", now));
    (void)azp_claims;
    CHECK(azp_ec == make_error_code(OAuth2Errc::invalid_id_token));

    const std::string bad_aud = make_id_token("nonce-1", "other-client", "other-client");
    auto [aud_ec, aud_claims] = run_result(verifier.verify_async(context, bad_aud, "nonce-1", now));
    (void)aud_claims;
    CHECK(aud_ec == make_error_code(JwtErrc::audience_mismatch));

    // Missing/empty subject is rejected (OIDC Core requires sub).
    const std::string empty_sub = sign_payload(make_payload("nonce-1", "", "\"client-1\"", "client-1"));
    auto [sub_ec, sub_claims] = run_result(verifier.verify_async(context, empty_sub, "nonce-1", now));
    (void)sub_claims;
    CHECK(sub_ec == make_error_code(OAuth2Errc::invalid_id_token));

    // Multiple audiences require azp == client_id.
    const std::string multi_no_azp = sign_payload(make_payload("nonce-1", "user-1", "[\"client-1\",\"other\"]", ""));
    auto [multi_ec, multi_claims] = run_result(verifier.verify_async(context, multi_no_azp, "nonce-1", now));
    (void)multi_claims;
    CHECK(multi_ec == make_error_code(OAuth2Errc::invalid_id_token));
    const std::string multi_ok =
        sign_payload(make_payload("nonce-1", "user-1", "[\"client-1\",\"other\"]", "client-1"));
    auto [multi_ok_ec, multi_ok_claims] = run_result(verifier.verify_async(context, multi_ok, "nonce-1", now));
    REQUIRE_FALSE(multi_ok_ec);
    CHECK(multi_ok_claims.claims.audiences.size() == 2);

    // from_discovery wires the JWKS URI through the async fetcher.
    auto fetch_count = std::make_shared<int>(0);
    const std::string jwks = rsa_jwks(rsa.key.get(), "kid-1");
    OidcVerifier remote =
        OidcVerifier::from_discovery(discovery, "client-1",
                                     [fetch_count, jwks](corosio::io_context &, std::string_view url,
                                                         std::size_t) -> capy::task<Result<std::string>> {
                                         ++*fetch_count;
                                         CHECK(url == "https://idp.example/jwks");
                                         co_return Result<std::string>{Error{}, jwks};
                                     });
    auto [remote_ec, remote_claims] = run_result(remote.verify_async(context, token, "nonce-1", now));
    REQUIRE_FALSE(remote_ec);
    CHECK(remote_claims.claims.subject == "user-1");
    CHECK(*fetch_count == 1);
}

TEST_CASE("auth: OIDC login middleware drives login, require_oidc and logout", "[auth][oidc][middleware]") {
    const std::string issuer = "https://idp.example";
    OidcDiscovery discovery;
    discovery.issuer = issuer;
    discovery.authorization_endpoint = "https://idp.example/auth";
    discovery.token_endpoint = "https://idp.example/token";
    discovery.jwks_uri = "https://idp.example/jwks";

    auto store = std::make_shared<MemorySessionStore>();
    Router router;
    router.use(middleware::session(store, SessionConfig{.cookie_name = "sid", .secure = false}));
    router.use(middleware::oidc_login(OidcLoginConfig{
        .discovery = discovery,
        .client_id = "client-1",
        .client_secret = "secret",
        .redirect_uri = "https://app.example/auth/callback",
    }));
    router.get("/fake-login", [](Request &req, Response &res) -> Task {
        if (auto *state = session(req)) {
            state->set("oidc_subject", "user-1");
            state->set("oidc_name", "Ada");
        }
        co_await res.send("faked");
    });
    router.get("/session-probe", [](Request &req, Response &res) -> Task {
        const Session *state = session(req);
        if (state == nullptr) {
            co_await res.send("nosession");
            co_return;
        }
        std::string out;
        out += state->get("oidc_state").value_or("");
        out += "|";
        out += state->get("oidc_nonce").value_or("");
        out += "|";
        out += state->get("oidc_verifier").value_or("");
        out += "|";
        out += state->get("oidc_return_to").value_or("");
        co_await res.send(std::move(out));
    });
    router.route(Method::Get, "/private", {middleware::require_oidc()}, [](Request &req, Response &res) -> Task {
        const OidcIdentity *identity = oidc_identity(req);
        co_await res.send(identity ? identity->subject + ":" + identity->name : std::string{"none"});
    });

    auto login_sink = dispatch(router, make_request("/auth/login?return_to=%2Fdashboard"));
    CHECK(login_sink->last_status == status::found);
    const std::string location = login_sink->header(field::location);
    CHECK(location.starts_with("https://idp.example/auth?"));
    CHECK(location.find("code_challenge_method=S256") != std::string::npos);
    const std::string sid = cookie_value(login_sink->header(field::set_cookie));
    REQUIRE_FALSE(sid.empty());

    // The state/nonce/verifier were stored in the session.
    auto probe = dispatch(router, make_request("/session-probe", Method::Get, {{"cookie", "sid=" + sid}}));
    REQUIRE(probe->last_body.find('|') != std::string::npos);
    const std::size_t first = probe->last_body.find('|');
    const std::size_t second = probe->last_body.find('|', first + 1);
    const std::size_t third = probe->last_body.find('|', second + 1);
    CHECK(first > 0);
    CHECK(second > first + 1);
    CHECK(third > second + 1);
    CHECK(probe->last_body.substr(third + 1) == "/dashboard");

    const std::string stored_state = probe->last_body.substr(0, first);
    REQUIRE_FALSE(stored_state.empty());

    // Callback with a wrong state is rejected and does not consume the flow.
    auto bad_callback =
        dispatch(router, make_request("/auth/callback?state=wrong&code=abc", Method::Get, {{"cookie", "sid=" + sid}}));
    CHECK(bad_callback->last_status == status::bad_request);
    auto probe_after_bad = dispatch(router, make_request("/session-probe", Method::Get, {{"cookie", "sid=" + sid}}));
    CHECK(probe_after_bad->last_body == probe->last_body);

    // An error callback without a matching state does not consume the flow either.
    auto err_callback =
        dispatch(router, make_request("/auth/callback?error=access_denied", Method::Get, {{"cookie", "sid=" + sid}}));
    CHECK(err_callback->last_status == status::bad_request);
    auto err_wrong_state = dispatch(router, make_request("/auth/callback?error=access_denied&state=wrong", Method::Get,
                                                         {{"cookie", "sid=" + sid}}));
    CHECK(err_wrong_state->last_status == status::bad_request);
    auto probe_after_err = dispatch(router, make_request("/session-probe", Method::Get, {{"cookie", "sid=" + sid}}));
    CHECK(probe_after_err->last_body == probe->last_body);

    // A matching state on an error callback consumes the pending flow.
    auto err_matching_state = dispatch(router, make_request("/auth/callback?error=access_denied&state=" + stored_state,
                                                            Method::Get, {{"cookie", "sid=" + sid}}));
    CHECK(err_matching_state->last_status == status::bad_request);
    auto probe_after_consumed =
        dispatch(router, make_request("/session-probe", Method::Get, {{"cookie", "sid=" + sid}}));
    CHECK(probe_after_consumed->last_body == "|||");

    // require_oidc redirects unauthenticated browsers to the login path.
    auto private_sink = dispatch(router, make_request("/private?tab=1", Method::Get));
    CHECK(private_sink->last_status == status::found);
    CHECK(private_sink->header(field::location) == "/auth/login?return_to=%2Fprivate%3Ftab%3D1");

    // A logged-in session publishes the identity and passes require_oidc.
    auto fake_sink = dispatch(router, make_request("/fake-login"));
    const std::string user_sid = cookie_value(fake_sink->header(field::set_cookie));
    REQUIRE_FALSE(user_sid.empty());
    auto private_ok = dispatch(router, make_request("/private", Method::Get, {{"cookie", "sid=" + user_sid}}));
    CHECK(private_ok->last_body == "user-1:Ada");

    // JSON mode for APIs.
    Router api;
    api.use(middleware::session(store, SessionConfig{.cookie_name = "sid", .secure = false}));
    api.use(middleware::oidc_login(OidcLoginConfig{
        .discovery = discovery,
        .client_id = "client-1",
        .client_secret = "secret",
        .redirect_uri = "https://app.example/auth/callback",
    }));
    api.route(Method::Get, "/api", {middleware::require_oidc(RequireOidcConfig{.json_response = true})},
              [](Request &, Response &res) -> Task { co_await res.send("ok"); });
    auto api_sink = dispatch(api, make_request("/api"));
    CHECK(api_sink->last_status == status::unauthorized);
    CHECK(api_sink->last_body.find("authentication required") != std::string::npos);

    // Logout destroys the session and redirects locally (never off-origin).
    auto logout_sink = dispatch(router, make_request("/auth/logout?return_to=https%3A%2F%2Fevil.example%2F",
                                                     Method::Get, {{"cookie", "sid=" + user_sid}}));
    CHECK(logout_sink->last_status == status::see_other);
    CHECK(logout_sink->header(field::location) == "/");
    const auto logout_cookies = logout_sink->last_headers.get_all(field::set_cookie);
    REQUIRE(logout_cookies.size() == 1);
    CHECK(logout_cookies.front().find("Max-Age=0") != std::string_view::npos);
    auto after_logout = dispatch(router, make_request("/private", Method::Get, {{"cookie", "sid=" + user_sid}}));
    CHECK(after_logout->last_status == status::found);

    CHECK_THROWS_AS(middleware::oidc_login(OidcLoginConfig{}), std::invalid_argument);
}

TEST_CASE("auth: OIDC ID token tolerates null optional profile claims", "[auth][oidc]") {
    const std::string issuer = "https://idp.example";
    RsaKey rsa = gen_rsa_key();
    JwtConfig jwt_config;
    jwt_config.algorithms = {"RS256"};
    jwt_config.jwks_json = rsa_jwks(rsa.key.get(), "kid-1");
    OidcVerifier verifier(issuer, "client-1", jwt_config);

    const std::int64_t now = 1'700'000'000;
    const std::string payload =
        R"({"iss":")" + issuer +
        R"(","sub":"user-1","aud":"client-1","exp":1700000600,"iat":1700000000,"nonce":"nonce-1","azp":"client-1","name":null,"email":null,"preferred_username":null,"picture":null})";
    JwtSignOptions options;
    options.alg = "RS256";
    options.kid = "kid-1";
    options.private_key_pem = rsa.private_pem;
    auto [sign_ec, token] = sign_jwt(payload, options);
    REQUIRE_FALSE(sign_ec);

    corosio::io_context context{1};
    auto [ec, verified] = run_result(verifier.verify_async(context, token, "nonce-1", now));
    REQUIRE_FALSE(ec);
    CHECK(verified.name.empty());
    CHECK(verified.email.empty());
    CHECK(verified.preferred_username.empty());
    CHECK(verified.picture.empty());
}

TEST_CASE("auth: OAuth2 token response tolerates null fields and rejects negative expires_in", "[auth][oauth2]") {
    const std::int64_t now = 1'700'000'000;
    auto [ec, token] = parse_oauth2_token_response(
        200, R"({"access_token":"at","token_type":"Bearer","refresh_token":null,"id_token":null,"scope":null})", now);
    REQUIRE_FALSE(ec);
    CHECK(token.access_token == "at");
    CHECK(token.refresh_token.empty());
    CHECK(token.id_token.empty());
    CHECK(token.scope.empty());

    auto [neg_ec, neg_token] = parse_oauth2_token_response(200, R"({"access_token":"at","expires_in":-1})", now);
    CHECK(neg_ec == make_error_code(OAuth2Errc::invalid_response));
    (void)neg_token;

    OAuth2Token far_future;
    far_future.expires_at_unix = std::numeric_limits<std::int64_t>::max();
    CHECK_FALSE(far_future.is_expired(std::numeric_limits<std::int64_t>::min()));
}

TEST_CASE("auth: OIDC discovery rejects ws/wss endpoints", "[auth][oidc]") {
    const std::string issuer = "https://idp.example";
    const std::string doc = R"({
        "issuer":"https://idp.example",
        "authorization_endpoint":"wss://idp.example/auth",
        "token_endpoint":"wss://idp.example/token",
        "jwks_uri":"wss://idp.example/jwks"
    })";
    CHECK(std::get<0>(parse_oidc_discovery(doc, issuer)) == make_error_code(OAuth2Errc::discovery_failed));
    CHECK_FALSE(detail::oauth_secure_or_loopback_url("wss://idp.example/jwks"));
    CHECK_FALSE(detail::oauth_secure_or_loopback_url("ws://localhost/jwks"));
    CHECK(detail::oauth_secure_or_loopback_url("https://idp.example/jwks"));
    CHECK(detail::oauth_secure_or_loopback_url("http://127.0.0.1:8080/jwks"));
}

TEST_CASE("auth: cookie_session saturates huge max_age", "[auth][session][cookie]") {
    const std::string key = "0123456789abcdef0123456789abcdef";
    Router router;
    router.use(middleware::cookie_session(CookieSessionConfig{
        .cookie = SessionConfig{.cookie_name = "csid",
                                .secure = false,
                                .rolling = false,
                                .max_age = std::chrono::seconds{std::numeric_limits<std::int64_t>::max()}},
        .keys = {key},
    }));
    router.get("/set", [](Request &req, Response &res) -> Task {
        if (auto *state = session(req)) {
            state->set("uid", "1");
        }
        co_await res.send("ok");
    });
    auto sink = dispatch(router, make_request("/set"));
    CHECK(sink->last_status == status::ok);
    REQUIRE(sink->has_header(field::set_cookie));
}

TEST_CASE("auth: cookie_session commits when the handler never sends", "[auth][session][cookie]") {
    const std::string key = "0123456789abcdef0123456789abcdef";
    Router router;
    router.use(middleware::cookie_session(CookieSessionConfig{
        .cookie = SessionConfig{.cookie_name = "csid", .secure = false, .rolling = false},
        .keys = {key},
        .skip_empty = true,
    }));
    router.get("/touch", [](Request &req, Response &) -> Task {
        if (auto *state = session(req)) {
            state->set("uid", "42");
        }
        co_return;
    });
    router.get("/read", [](Request &req, Response &res) -> Task {
        auto *state = session(req);
        co_await res.send(state ? std::string{state->get("uid").value_or("none")} : std::string{"none"});
    });
    auto sink = dispatch(router, make_request("/touch"));
    CHECK(sink->last_status == status::internal_server_error);
    REQUIRE(sink->has_header(field::set_cookie));
    const std::string cookie = cookie_value(sink->header(field::set_cookie));
    CHECK(dispatch(router, make_request("/read", Method::Get, {{"cookie", "csid=" + cookie}}))->last_body == "42");
}

TEST_CASE("auth: form body replay does not double-count body reads", "[auth][observer]") {
    const std::string raw = "name=bob&_csrf=token";
    auto request =
        make_request("/form", Method::Post, {{"content-type", "application/x-www-form-urlencoded"}}, body_from(raw));
    std::size_t bytes = 0;
    request->body().set_read_callback([&](Error ec, std::size_t n) {
        if (!ec) {
            bytes += n;
        }
    });
    auto [form_ec, form] = run_result(detail::read_urlencoded_form_body(*request, 1024));
    REQUIRE_FALSE(form_ec);
    auto [read_ec, replayed] = run_result(request->body().read_all());
    REQUIRE_FALSE(read_ec);
    CHECK(replayed == raw);
    CHECK(bytes == raw.size());
}

TEST_CASE("auth: oidc_login reconstructs claims from the persisted payload", "[auth][oidc][middleware]") {
    OidcDiscovery discovery;
    discovery.issuer = "https://idp.example";
    discovery.authorization_endpoint = "https://idp.example/auth";
    discovery.token_endpoint = "https://idp.example/token";
    discovery.jwks_uri = "https://idp.example/jwks";

    auto store = std::make_shared<MemorySessionStore>();
    Router router;
    router.use(middleware::session(store, SessionConfig{.cookie_name = "sid", .secure = false}));
    router.use(middleware::oidc_login(OidcLoginConfig{
        .discovery = discovery,
        .client_id = "client-1",
        .client_secret = "secret",
        .redirect_uri = "https://app.example/auth/callback",
    }));
    router.get("/fake-login", [](Request &req, Response &res) -> Task {
        if (auto *state = session(req)) {
            state->set("oidc_subject", "user-1");
            state->set(
                "oidc_payload_json",
                R"({"iss":"https://issuer.example","sub":"user-1","aud":"client-1","exp":1700000600,"scope":"read write","roles":["admin"]})");
        }
        co_await res.send("ok");
    });
    router.get("/claims", [](Request &req, Response &res) -> Task {
        const OidcIdentity *identity = oidc_identity(req);
        if (!identity) {
            co_await res.send("none");
            co_return;
        }
        const std::string role = identity->claims.roles.empty() ? std::string{} : identity->claims.roles.front();
        co_await res.send(identity->claims.issuer + "|" + std::to_string(identity->claims.scopes.size()) + "|" + role);
    });

    auto login_sink = dispatch(router, make_request("/fake-login"));
    const std::string sid = cookie_value(login_sink->header(field::set_cookie));
    REQUIRE_FALSE(sid.empty());
    auto claims_sink = dispatch(router, make_request("/claims", Method::Get, {{"cookie", "sid=" + sid}}));
    CHECK(claims_sink->last_body == "https://issuer.example|2|admin");
}

// End-to-end OAuth2/OIDC login flow: discovery, authorization redirect with
// state/nonce/PKCE, token exchange against a local mock IdP, ID token
// verification through JWKS, session identity, userinfo and logout.

#include <simple_http.h>
#include <simple_http/detail/auth.h>

#include <openssl/bn.h>
#include <openssl/core_names.h>
#include <openssl/evp.h>
#include <openssl/pem.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>

namespace http = simple_http;
namespace capy = boost::capy;
namespace corosio = boost::corosio;

namespace {

struct IdpState {
    std::mutex mutex;
    std::string issuer;
    std::string nonce;
    std::string challenge;
    bool verifier_ok{false};
    bool token_requested{false};
};

std::string bio_string(BIO *bio) {
    BUF_MEM *memory = nullptr;
    BIO_get_mem_ptr(bio, &memory);
    return memory ? std::string(memory->data, memory->length) : std::string{};
}

std::string b64_bn(const BIGNUM *value) {
    std::string bytes(static_cast<std::size_t>(BN_num_bytes(value)), '\0');
    BN_bn2bin(value, reinterpret_cast<unsigned char *>(bytes.data()));
    return http::base64_url_encode(bytes);
}

std::string make_jwks(EVP_PKEY *key) {
    BIGNUM *n = nullptr;
    BIGNUM *e = nullptr;
    (void)EVP_PKEY_get_bn_param(key, OSSL_PKEY_PARAM_RSA_N, &n);
    (void)EVP_PKEY_get_bn_param(key, OSSL_PKEY_PARAM_RSA_E, &e);
    const std::string json =
        R"({"keys":[{"kty":"RSA","kid":"kid-1","alg":"RS256","n":")" + b64_bn(n) + R"(","e":")" + b64_bn(e) + R"("}]})";
    BN_free(n);
    BN_free(e);
    return json;
}

std::string sha256_b64url(std::string_view input) {
    unsigned char digest[EVP_MAX_MD_SIZE]{};
    unsigned int length = 0;
    (void)EVP_Digest(input.data(), input.size(), digest, &length, EVP_sha256(), nullptr);
    return http::base64_url_encode(std::string_view{reinterpret_cast<const char *>(digest), length});
}

std::string cookie_from_set_cookie(std::string_view set_cookie, std::string_view name) {
    const std::string prefix = std::string{name} + "=";
    if (!set_cookie.starts_with(prefix)) {
        return {};
    }
    const std::size_t semi = set_cookie.find(';', prefix.size());
    return std::string{set_cookie.substr(prefix.size(), semi == std::string_view::npos ? std::string_view::npos
                                                                                       : semi - prefix.size())};
}

capy::task<> run_flow(corosio::io_context &ioc, std::uint16_t app_port, std::uint16_t idp_port,
                      std::shared_ptr<IdpState> idp_state, bool &ok) {
    const std::string app_base = "http://127.0.0.1:" + std::to_string(app_port);
    const std::string idp_base = "http://127.0.0.1:" + std::to_string(idp_port);
    http::Client client{ioc};

    // Discovery.
    auto [disc_ec, discovery] = co_await http::async_discover_oidc(client, idp_base);
    if (disc_ec || discovery.issuer != idp_base || discovery.jwks_uri != idp_base + "/jwks" ||
        discovery.authorization_endpoint != idp_base + "/authorize" ||
        discovery.token_endpoint != idp_base + "/token") {
        std::fprintf(stderr, "discovery failed: %s\n", disc_ec.message().c_str());
        ok = false;
    }

    // Begin login: 302 to the IdP with state/nonce/PKCE.
    auto login_builder = client.get(app_base + "/auth/login?return_to=%2Fprivate");
    login_builder.max_redirects(0);
    auto [login_ec, login_resp] = co_await login_builder.send();
    std::string state;
    std::string sid;
    if (login_ec || login_resp.status != 302) {
        std::fprintf(stderr, "login failed: ec=%s status=%d\n", login_ec.message().c_str(), login_resp.status);
        ok = false;
    } else {
        const auto location = login_resp.headers.get(http::field::location);
        sid = cookie_from_set_cookie(login_resp.headers.get(http::field::set_cookie).value_or(""), "sid");
        if (!location || !location->starts_with(idp_base + "/authorize?")) {
            std::fprintf(stderr, "bad login redirect: %s\n", location ? std::string{*location}.c_str() : "(none)");
            ok = false;
        } else {
            const std::size_t q = location->find('?');
            const auto fields = http::detail::parse_urlencoded(location->substr(q + 1));
            state = http::detail::form_first(fields, "state").value_or("");
            const std::string nonce = http::detail::form_first(fields, "nonce").value_or("");
            const std::string challenge = http::detail::form_first(fields, "code_challenge").value_or("");
            const std::string method = http::detail::form_first(fields, "code_challenge_method").value_or("");
            if (state.empty() || nonce.empty() || challenge.empty() || method != "S256") {
                std::fprintf(stderr, "login URL missing state/nonce/pkce\n");
                ok = false;
            }
            std::lock_guard<std::mutex> lock(idp_state->mutex);
            idp_state->nonce = nonce;
            idp_state->challenge = challenge;
        }
    }

    // Complete the callback: token exchange + ID token verification.
    auto callback_builder = client.get(app_base + "/auth/callback?code=code-1&state=" + state);
    callback_builder.max_redirects(0).header("cookie", "sid=" + sid);
    auto [cb_ec, cb_resp] = co_await callback_builder.send();
    std::string session_id = sid;
    if (cb_ec || cb_resp.status != 303) {
        std::fprintf(stderr, "callback failed: ec=%s status=%d body=%s\n", cb_ec.message().c_str(), cb_resp.status,
                     cb_resp.body.c_str());
        ok = false;
    } else {
        if (cb_resp.headers.get(http::field::location).value_or("") != "/private") {
            std::fprintf(stderr, "callback redirect mismatch\n");
            ok = false;
        }
        if (const auto set_cookie = cb_resp.headers.get(http::field::set_cookie)) {
            const std::string updated = cookie_from_set_cookie(*set_cookie, "sid");
            if (updated.empty() || updated == sid) {
                std::fprintf(stderr, "callback did not rotate the session id\n");
                ok = false;
            } else {
                session_id = updated;
            }
        } else {
            std::fprintf(stderr, "callback emitted no session cookie\n");
            ok = false;
        }
    }
    {
        std::lock_guard<std::mutex> lock(idp_state->mutex);
        if (!idp_state->token_requested || !idp_state->verifier_ok) {
            std::fprintf(stderr, "token exchange/PKCE check failed\n");
            ok = false;
        }
    }

    // The pre-login session id must not authenticate after rotation.
    if (!sid.empty() && session_id != sid) {
        auto old_builder = client.get(app_base + "/private");
        old_builder.max_redirects(0).header("cookie", "sid=" + sid);
        auto [old_ec, old_resp] = co_await old_builder.send();
        if (old_ec || old_resp.status != 302) {
            std::fprintf(stderr, "old session id still authenticates: status=%d\n", old_resp.status);
            ok = false;
        }
    }

    // The session now carries the identity.
    auto private_builder = client.get(app_base + "/private");
    private_builder.max_redirects(0).header("cookie", "sid=" + session_id);
    auto [private_ec, private_resp] = co_await private_builder.send();
    if (private_ec || private_resp.status != 200 || private_resp.body != "alice:Ada") {
        std::fprintf(stderr, "private failed: ec=%s status=%d body=%s\n", private_ec.message().c_str(),
                     private_resp.status, private_resp.body.c_str());
        ok = false;
    }

    // The verified ID-token claims survive the redirect into later requests.
    auto claims_builder = client.get(app_base + "/claims");
    claims_builder.max_redirects(0).header("cookie", "sid=" + session_id);
    auto [claims_ec, claims_resp] = co_await claims_builder.send();
    if (claims_ec || claims_resp.status != 200 || claims_resp.body != idp_base + "|alice") {
        std::fprintf(stderr, "claims failed: ec=%s status=%d body=%s\n", claims_ec.message().c_str(),
                     claims_resp.status, claims_resp.body.c_str());
        ok = false;
    }

    // Userinfo uses the access token returned by the token endpoint.
    auto [ui_ec, userinfo] = co_await http::async_fetch_oidc_userinfo(client, discovery, "at-1", "alice");
    if (ui_ec || userinfo.name != "Ada" || userinfo.email != "ada@example.com" ||
        userinfo.preferred_username != "ada") {
        std::fprintf(stderr, "userinfo failed: %s\n", ui_ec.message().c_str());
        ok = false;
    }

    // Logout destroys the session.
    auto logout_builder = client.get(app_base + "/auth/logout");
    logout_builder.max_redirects(0).header("cookie", "sid=" + session_id);
    auto [logout_ec, logout_resp] = co_await logout_builder.send();
    if (logout_ec || logout_resp.status != 303 || logout_resp.headers.get(http::field::location).value_or("") != "/") {
        std::fprintf(stderr, "logout failed\n");
        ok = false;
    }
    auto after_builder = client.get(app_base + "/private");
    after_builder.max_redirects(0).header("cookie", "sid=" + session_id);
    auto [after_ec, after_resp] = co_await after_builder.send();
    if (after_ec || after_resp.status != 302) {
        std::fprintf(stderr, "session survived logout: status=%d\n", after_resp.status);
        ok = false;
    }

    // A standard HTTP 400 invalid_grant from the token endpoint must surface as
    // 401 (not 502) and must not establish a session.
    auto login2_builder = client.get(app_base + "/auth/login?return_to=%2Fprivate");
    login2_builder.max_redirects(0);
    auto [login2_ec, login2_resp] = co_await login2_builder.send();
    if (!login2_ec && login2_resp.status == 302) {
        const auto location2 = login2_resp.headers.get(http::field::location);
        const std::string sid2 =
            cookie_from_set_cookie(login2_resp.headers.get(http::field::set_cookie).value_or(""), "sid");
        std::string state2;
        if (location2) {
            const std::size_t q = location2->find('?');
            const auto fields2 = http::detail::parse_urlencoded(location2->substr(q + 1));
            state2 = http::detail::form_first(fields2, "state").value_or("");
        }
        auto bad_callback = client.get(app_base + "/auth/callback?code=bad-code&state=" + state2);
        bad_callback.max_redirects(0).header("cookie", "sid=" + sid2);
        auto [bad_ec, bad_resp] = co_await bad_callback.send();
        if (bad_ec || bad_resp.status != 401) {
            std::fprintf(stderr, "invalid_grant callback mapped to status=%d\n", bad_resp.status);
            ok = false;
        }
    } else {
        std::fprintf(stderr, "second login failed\n");
        ok = false;
    }

    ioc.stop();
    co_return;
}

} // namespace

int main() {
    // Generate the IdP's RS256 key.
    EVP_PKEY_CTX *ctx = EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, nullptr);
    if (!ctx || EVP_PKEY_keygen_init(ctx) != 1 || EVP_PKEY_CTX_set_rsa_keygen_bits(ctx, 2048) != 1) {
        std::fprintf(stderr, "rsa init failed\n");
        return 1;
    }
    EVP_PKEY *raw_key = nullptr;
    if (EVP_PKEY_keygen(ctx, &raw_key) != 1) {
        std::fprintf(stderr, "rsa keygen failed\n");
        return 1;
    }
    EVP_PKEY_CTX_free(ctx);
    std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key{raw_key, EVP_PKEY_free};

    BIO *private_bio = BIO_new(BIO_s_mem());
    (void)PEM_write_bio_PrivateKey(private_bio, key.get(), nullptr, nullptr, 0, nullptr, nullptr);
    const std::string private_pem = bio_string(private_bio);
    BIO_free(private_bio);
    const std::string jwks = make_jwks(key.get());

    auto state = std::make_shared<IdpState>();

    // Mock IdP.
    http::ServerConfig idp_config;
    idp_config.listen = corosio::endpoint(corosio::ipv4_address::loopback(), 0);
    idp_config.worker_threads = 1;
    http::Server idp{idp_config};
    idp.router()
        .get("/.well-known/openid-configuration",
             [state, &idp](http::Request &, http::Response &res) -> http::Task {
                 const std::string base = "http://127.0.0.1:" + std::to_string(idp.port());
                 {
                     std::lock_guard<std::mutex> lock(state->mutex);
                     state->issuer = base;
                 }
                 res.content_type("application/json");
                 const std::string body = std::string{"{\"issuer\":\""} + base + "\",\"authorization_endpoint\":\"" +
                                          base + "/authorize\",\"token_endpoint\":\"" + base +
                                          "/token\",\"userinfo_endpoint\":\"" + base + "/userinfo\",\"jwks_uri\":\"" +
                                          base + "/jwks\"}";
                 co_await res.send(body);
             })
        .get("/jwks",
             [jwks](http::Request &, http::Response &res) -> http::Task {
                 res.content_type("application/json");
                 co_await res.send(std::string{jwks});
             })
        .post("/token",
              [state, private_pem](http::Request &req, http::Response &res) -> http::Task {
                  auto [ec, body] = co_await req.body().read_all(4096);
                  if (ec) {
                      res.status(http::status::bad_request);
                      co_await res.send("bad body");
                      co_return;
                  }
                  const auto fields = http::detail::parse_urlencoded(body);
                  const std::string grant = http::detail::form_first(fields, "grant_type").value_or("");
                  const std::string code = http::detail::form_first(fields, "code").value_or("");
                  const std::string verifier = http::detail::form_first(fields, "code_verifier").value_or("");
                  bool ok = false;
                  std::string nonce;
                  std::string issuer;
                  {
                      std::lock_guard<std::mutex> lock(state->mutex);
                      state->token_requested = true;
                      ok = !verifier.empty() && sha256_b64url(verifier) == state->challenge;
                      state->verifier_ok = ok;
                      nonce = state->nonce;
                      issuer = state->issuer;
                  }
                  if (code == "bad-code") {
                      res.status(http::status::bad_request).content_type("application/json");
                      co_await res.send(R"({"error":"invalid_grant"})");
                      co_return;
                  }
                  if (grant != "authorization_code" || code.empty() || !ok) {
                      res.status(http::status::bad_request).content_type("application/json");
                      co_await res.send(R"({"error":"invalid_grant"})");
                      co_return;
                  }
                  const std::int64_t now = http::now_unix();
                  const std::string payload = R"({"iss":")" + issuer + R"(","sub":"alice","aud":"client-1","exp":)" +
                                              std::to_string(now + 600) + R"(,"iat":)" + std::to_string(now) +
                                              R"(,"nonce":")" + nonce +
                                              R"(","name":"Ada","email":"ada@example.com","preferred_username":"ada"})";
                  http::JwtSignOptions sign;
                  sign.alg = "RS256";
                  sign.kid = "kid-1";
                  sign.private_key_pem = private_pem;
                  auto [sign_ec, id_token] = http::sign_jwt(payload, sign);
                  if (sign_ec) {
                      res.status(http::status::internal_server_error);
                      co_await res.send("sign failed");
                      co_return;
                  }
                  res.content_type("application/json");
                  co_await res.send(
                      std::string{"{\"access_token\":\"at-1\",\"token_type\":\"Bearer\",\"expires_in\":3600,"
                                  "\"refresh_token\":\"rt-1\",\"id_token\":\""} +
                      id_token + "\"}");
              })
        .get("/userinfo", [](http::Request &req, http::Response &res) -> http::Task {
            if (req.header(http::field::authorization).value_or("") != "Bearer at-1") {
                res.status(http::status::unauthorized);
                co_await res.send("unauthorized");
                co_return;
            }
            res.content_type("application/json");
            co_await res.send(R"({"sub":"alice","name":"Ada","email":"ada@example.com","preferred_username":"ada"})");
        });

    if (auto ec = idp.start()) {
        std::fprintf(stderr, "idp start: %s\n", ec.message().c_str());
        return 1;
    }

    const std::string idp_base = "http://127.0.0.1:" + std::to_string(idp.port());
    http::OidcDiscovery discovery;
    discovery.issuer = idp_base;
    discovery.authorization_endpoint = idp_base + "/authorize";
    discovery.token_endpoint = idp_base + "/token";
    discovery.userinfo_endpoint = idp_base + "/userinfo";
    discovery.jwks_uri = idp_base + "/jwks";

    // Application server with session + OIDC login middleware.
    const auto store = std::make_shared<http::MemorySessionStore>();
    http::ServerConfig app_config;
    app_config.listen = corosio::endpoint(corosio::ipv4_address::loopback(), 0);
    app_config.worker_threads = 1;
    http::Server app{app_config};
    app.router().use(
        http::middleware::session(store, http::SessionConfig{.cookie_name = "sid", .secure = false, .rolling = false}));
    app.router().use(http::middleware::oidc_login(http::OidcLoginConfig{
        .discovery = discovery,
        .client_id = "client-1",
        .client_secret = "secret",
        .redirect_uri = "http://app.local/auth/callback",
    }));
    app.router().route(http::Method::Get, "/private", {http::middleware::require_oidc()},
                       [](http::Request &req, http::Response &res) -> http::Task {
                           const http::OidcIdentity *identity = http::oidc_identity(req);
                           co_await res.send(identity ? identity->subject + ":" + identity->name : std::string{"none"});
                       });
    app.router().route(http::Method::Get, "/claims", {http::middleware::require_oidc()},
                       [](http::Request &req, http::Response &res) -> http::Task {
                           const http::OidcIdentity *identity = http::oidc_identity(req);
                           co_await res.send(identity ? identity->claims.issuer + "|" + identity->claims.subject
                                                      : std::string{"none"});
                       });

    if (auto ec = app.start()) {
        std::fprintf(stderr, "app start: %s\n", ec.message().c_str());
        idp.stop();
        return 1;
    }

    bool ok = true;
    {
        corosio::io_context ioc(1);
        capy::run_async(ioc.get_executor())(run_flow(ioc, app.port(), idp.port(), state, ok));
        ioc.run();
    }
    app.stop();
    idp.stop();

    if (!ok) {
        std::fprintf(stderr, "auth e2e tests FAILED\n");
        return 1;
    }
    std::printf("auth e2e tests PASSED\n");
    return 0;
}

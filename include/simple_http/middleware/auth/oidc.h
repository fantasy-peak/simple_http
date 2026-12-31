#pragma once

// Session-backed OpenID Connect login middleware: authorization-code flow with
// state + nonce + PKCE, callback token exchange/ID-token verification and
// logout. The surface mirrors the common Go stack (x/oauth2 + go-oidc +
// gorilla/sessions + goth's begin/auth handlers) while staying a single
// mountable middleware:
//
//     router.use(middleware::session(store, ...));   // or cookie_session(...)
//     router.use(middleware::oidc_login(OidcLoginConfig{
//         .discovery = discovery,
//         .client_id = "...",
//         .client_secret = "...",
//         .redirect_uri = "https://app.example/auth/callback",
//     }));
//     router.route(Method::Get, "/me", {middleware::require_oidc()}, handler);
//
// `oidc_login` intercepts login_path (redirect to the IdP), callback_path
// (exchange code, verify ID token, store identity in the session, redirect to
// the saved local return_to) and logout_path (destroy the session). Other
// requests get the stored identity published on the request; read it with
// oidc_identity(req). require_oidc() rejects unauthenticated requests with a
// login redirect (or 401 JSON when json_response is set).
//
// Needs a session middleware mounted before it (memory or encrypted cookie
// sessions both work; cookie sessions make the flow stateless across workers).
// The discovery document must be fetched at startup with
// async_discover_oidc(client, issuer) — middleware registration is
// synchronous. Gated on glaze (core/glaze_support.h).

#include "simple_http/core/glaze_support.h"

#if SIMPLE_HTTP_HAS_GLAZE

#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "simple_http/auth/jwks_fetch.h"
#include "simple_http/auth/oauth2.h"
#include "simple_http/auth/oidc.h"
#include "simple_http/client/client.h"
#include "simple_http/core/async_types.h"
#include "simple_http/core/http_field.h"
#include "simple_http/core/http_status.h"
#include "simple_http/core/json_escape.h"
#include "simple_http/core/types.h"
#include "simple_http/core/url_encoding.h"
#include "simple_http/detail/auth.h"
#include "simple_http/http/handler_types.h"
#include "simple_http/http/request.h"
#include "simple_http/http/response.h"
#include "simple_http/middleware/session.h"

namespace simple_http {

// The logged-in OIDC identity published by oidc_login().
struct OidcIdentity {
    std::string subject;
    std::string name;
    std::string email;
    std::string preferred_username;
    std::string picture;
    bool email_verified{false};
    std::string nonce;
    std::string access_token;
    std::string refresh_token;
    std::string id_token;
    JwtClaims claims;
};

inline const OidcIdentity *oidc_identity(const Request &req) {
    auto state = req.get_request_state<OidcIdentity>();
    return state ? state.get() : nullptr;
}

struct OidcLoginConfig {
    OidcDiscovery discovery;
    std::string client_id;
    std::string client_secret;
    std::string redirect_uri;
    std::vector<std::string> scopes{"openid", "profile", "email"};
    std::string login_path{"/auth/login"};
    std::string callback_path{"/auth/callback"};
    std::string logout_path{"/auth/logout"};
    // Local path to send the browser to after login/logout when no valid
    // return_to was saved.
    std::string default_after_login{"/"};
    std::string return_to_param{"return_to"};
    bool use_pkce{true};
    // Persist access/refresh/id tokens in the session (off by default; large
    // tokens do not belong in a cookie session unless necessary).
    bool store_tokens{false};
    OAuth2Config::ClientAuthStyle client_auth{OAuth2Config::ClientAuthStyle::Basic};
    ClientConfig client_config{};
};

struct RequireOidcConfig {
    std::string login_path{"/auth/login"};
    std::string return_to_param{"return_to"};
    // API mode: answer 401 JSON instead of redirecting to the login path.
    bool json_response{false};
};

namespace oidc_login_detail {

inline std::optional<std::string> query_field(const Request &req, std::string_view name) {
    const auto fields = simple_http::detail::parse_urlencoded(req.query());
    return simple_http::detail::form_first(fields, name);
}

// Only same-origin relative paths are accepted as post-login targets; anything
// else falls back to the configured default (open-redirect defense).
inline std::string local_return_to(std::string_view candidate, std::string_view fallback) {
    if (candidate.empty() || candidate.front() != '/' || (candidate.size() > 1 && candidate[1] == '/')) {
        return std::string{fallback};
    }
    for (const char c : candidate) {
        if (static_cast<unsigned char>(c) < 0x20 || c == '\x7F' || c == '\\') {
            return std::string{fallback};
        }
    }
    return std::string{candidate};
}

inline capy::task<void> send_text(Response &res, int code, std::string text) {
    res.status(code).content_type("text/plain; charset=utf-8");
    co_await res.send(std::move(text));
}

inline capy::task<void> send_redirect(Response &res, int code, std::string location) {
    res.status(code)
        .header(std::string{field::location}, std::move(location))
        .header(std::string{field::cache_control}, "no-store");
    co_await res.send({});
}

inline void clear_flow_keys(Session &session) {
    session.erase("oidc_state");
    session.erase("oidc_nonce");
    session.erase("oidc_verifier");
    session.erase("oidc_return_to");
}

} // namespace oidc_login_detail

namespace middleware {

inline Middleware oidc_login(OidcLoginConfig config) {
    if (config.discovery.issuer.empty() || config.discovery.authorization_endpoint.empty() ||
        config.discovery.token_endpoint.empty() || config.discovery.jwks_uri.empty() || config.client_id.empty() ||
        config.redirect_uri.empty()) {
        throw std::invalid_argument("oidc_login requires discovery endpoints, client_id and redirect_uri");
    }
    OAuth2Config oauth = oidc_oauth2_config(config.discovery, config.client_id, config.client_secret,
                                            config.redirect_uri, config.scopes);
    oauth.client_auth = config.client_auth;
    auto verifier = std::make_shared<OidcVerifier>(
        OidcVerifier::from_discovery(config.discovery, config.client_id, make_jwks_fetcher(config.client_config)));

    const OidcDiscovery discovery = config.discovery;
    const std::string login_path = config.login_path;
    const std::string callback_path = config.callback_path;
    const std::string logout_path = config.logout_path;
    const std::string default_after_login = config.default_after_login;
    const std::string return_to_param = config.return_to_param;
    const bool use_pkce = config.use_pkce;
    const bool store_tokens = config.store_tokens;
    ClientConfig client_config = config.client_config;

    return [oauth, verifier, discovery, login_path, callback_path, logout_path, default_after_login, return_to_param,
            use_pkce, store_tokens, client_config](Request &req, Response &res, Next next) -> capy::task<void> {
        const std::string_view path = req.path();
        Session *session = simple_http::session(req);
        if (path == login_path) {
            if (session == nullptr) {
                co_await oidc_login_detail::send_text(res, status::internal_server_error,
                                                      "session middleware is required");
                co_return;
            }
            std::string return_to = default_after_login;
            if (const auto requested = oidc_login_detail::query_field(req, return_to_param)) {
                return_to = oidc_login_detail::local_return_to(*requested, default_after_login);
            }
            auto [ec, auth] = oauth2_authorization_request(oauth, use_pkce, /*include_nonce=*/true);
            if (ec) {
                co_await oidc_login_detail::send_text(res, status::internal_server_error, "oauth2 configuration error");
                co_return;
            }
            session->set("oidc_state", auth.state);
            session->set("oidc_nonce", auth.nonce);
            if (!auth.code_verifier.empty()) {
                session->set("oidc_verifier", auth.code_verifier);
            } else {
                session->erase("oidc_verifier");
            }
            session->set("oidc_return_to", std::move(return_to));
            co_await oidc_login_detail::send_redirect(res, status::found, std::move(auth.url));
            co_return;
        }

        if (path == callback_path) {
            if (session == nullptr) {
                co_await oidc_login_detail::send_text(res, status::internal_server_error,
                                                      "session middleware is required");
                co_return;
            }
            const auto oauth_error = oidc_login_detail::query_field(req, "error");
            const auto code = oidc_login_detail::query_field(req, "code");
            const auto state = oidc_login_detail::query_field(req, "state");
            const auto stored_state = session->get("oidc_state");
            const bool state_ok = state && !state->empty() && stored_state && !stored_state->empty() &&
                                  constant_time_equal(*stored_state, *state);
            if (oauth_error && !oauth_error->empty()) {
                // Only a callback that proves knowledge of the pending state
                // may consume the flow; an unsolicited error URL must not be
                // able to cancel another pending login.
                if (state_ok) {
                    oidc_login_detail::clear_flow_keys(*session);
                }
                co_await oidc_login_detail::send_text(res, status::bad_request, "oauth2 authorization failed");
                co_return;
            }
            if (!state_ok) {
                co_await oidc_login_detail::send_text(res, status::bad_request, "invalid oauth2 state");
                co_return;
            }
            if (!code || code->empty()) {
                oidc_login_detail::clear_flow_keys(*session);
                co_await oidc_login_detail::send_text(res, status::bad_request, "invalid oauth2 state");
                co_return;
            }
            std::string nonce;
            if (const auto stored = session->get("oidc_nonce")) {
                nonce.assign(*stored);
            }
            if (nonce.empty()) {
                oidc_login_detail::clear_flow_keys(*session);
                co_await oidc_login_detail::send_text(res, status::bad_request, "invalid oauth2 state");
                co_return;
            }
            std::string code_verifier;
            if (const auto stored = session->get("oidc_verifier")) {
                code_verifier.assign(*stored);
            }
            std::string saved_return_to;
            if (const auto stored = session->get("oidc_return_to")) {
                saved_return_to.assign(*stored);
            }
            const std::string return_to = oidc_login_detail::local_return_to(saved_return_to, default_after_login);
            oidc_login_detail::clear_flow_keys(*session);

            if (req.io_context() == nullptr) {
                co_await oidc_login_detail::send_text(res, status::internal_server_error,
                                                      "request executor unavailable");
                co_return;
            }
            Client client(*req.io_context(), client_config);
            auto [token_ec, token] = co_await oauth2_exchange_code(client, oauth, *code, code_verifier);
            if (token_ec) {
                const bool rejected = token_ec == make_error_code(OAuth2Errc::token_endpoint_error) ||
                                      token_ec == make_error_code(OAuth2Errc::http_client_error);
                const int code_status =
                    rejected ? status::unauthorized
                             : (token_ec == make_error_code(OAuth2Errc::invalid_config) ? status::internal_server_error
                                                                                        : status::bad_gateway);
                co_await oidc_login_detail::send_text(res, code_status, "oauth2 token exchange failed");
                co_return;
            }
            if (token.id_token.empty()) {
                co_await oidc_login_detail::send_text(res, status::unauthorized, "token response has no id_token");
                co_return;
            }
            auto [id_ec, id_claims] = co_await verifier->verify_async(*req.io_context(), token.id_token, nonce);
            if (id_ec) {
                co_await oidc_login_detail::send_text(res, status::unauthorized, "invalid id_token");
                co_return;
            }

            // The authenticated session must get a fresh id (session fixation
            // defense; store entries for the old id are removed at commit).
            session->regenerate_id();
            auto identity = std::make_shared<OidcIdentity>();
            identity->subject = id_claims.claims.subject;
            identity->name = id_claims.name;
            identity->email = id_claims.email;
            identity->preferred_username = id_claims.preferred_username;
            identity->picture = id_claims.picture;
            identity->email_verified = id_claims.email_verified;
            identity->nonce = id_claims.nonce;
            identity->claims = id_claims.claims;
            if (store_tokens) {
                identity->access_token = token.access_token;
                identity->refresh_token = token.refresh_token;
                identity->id_token = token.id_token;
            }
            session->set("oidc_subject", identity->subject);
            session->set("oidc_name", identity->name);
            session->set("oidc_email", identity->email);
            session->set("oidc_preferred_username", identity->preferred_username);
            session->set("oidc_picture", identity->picture);
            session->set("oidc_email_verified", identity->email_verified ? "1" : "0");
            // Persist the verified payload so post-redirect requests can
            // rebuild the JwtClaims (roles/scopes/custom claims) that callback
            // handlers never observe because the callback itself redirects.
            session->set("oidc_payload_json", id_claims.claims.raw_payload_json);
            if (store_tokens) {
                session->set("oidc_access_token", token.access_token);
                session->set("oidc_refresh_token", token.refresh_token);
                session->set("oidc_id_token", token.id_token);
            } else {
                session->erase("oidc_access_token");
                session->erase("oidc_refresh_token");
                session->erase("oidc_id_token");
            }
            req.set_request_state(identity);
            co_await oidc_login_detail::send_redirect(res, status::see_other, return_to);
            co_return;
        }

        if (path == logout_path) {
            std::string return_to = default_after_login;
            if (const auto requested = oidc_login_detail::query_field(req, return_to_param)) {
                return_to = oidc_login_detail::local_return_to(*requested, default_after_login);
            }
            if (session != nullptr) {
                session->destroy();
            }
            co_await oidc_login_detail::send_redirect(res, status::see_other, std::move(return_to));
            co_return;
        }

        // Regular request: publish the session identity when logged in.
        if (session != nullptr) {
            if (const auto subject = session->get("oidc_subject"); subject && !subject->empty()) {
                auto identity = std::make_shared<OidcIdentity>();
                identity->subject = std::string{*subject};
                identity->name = std::string{session->get("oidc_name").value_or("")};
                identity->email = std::string{session->get("oidc_email").value_or("")};
                identity->preferred_username = std::string{session->get("oidc_preferred_username").value_or("")};
                identity->picture = std::string{session->get("oidc_picture").value_or("")};
                identity->email_verified = session->get("oidc_email_verified").value_or("") == "1";
                if (const auto payload_json = session->get("oidc_payload_json");
                    payload_json && !payload_json->empty()) {
                    if (auto rebuilt = jwt_detail::claims_from_verified_payload_json(*payload_json)) {
                        identity->claims = std::move(*rebuilt);
                    }
                }
                if (store_tokens) {
                    identity->access_token = std::string{session->get("oidc_access_token").value_or("")};
                    identity->refresh_token = std::string{session->get("oidc_refresh_token").value_or("")};
                    identity->id_token = std::string{session->get("oidc_id_token").value_or("")};
                }
                req.set_request_state(identity);
            }
        }
        co_await next();
    };
}

inline Middleware require_oidc(RequireOidcConfig config = {}) {
    return [config = std::move(config)](Request &req, Response &res, Next next) -> capy::task<void> {
        if (oidc_identity(req) != nullptr) {
            co_await next();
            co_return;
        }
        if (config.json_response) {
            co_return co_await simple_http::detail::send_auth_reject(res, status::unauthorized, "unauthorized",
                                                                     "authentication required");
        }
        std::string location = config.login_path;
        location.push_back('?');
        location += query_escape(config.return_to_param);
        location.push_back('=');
        location += query_escape(req.target());
        co_await oidc_login_detail::send_redirect(res, status::found, std::move(location));
    };
}

} // namespace middleware
} // namespace simple_http

#endif // SIMPLE_HTTP_HAS_GLAZE

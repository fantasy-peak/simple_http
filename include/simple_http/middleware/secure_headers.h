#pragma once

#include <chrono>
#include <string>

#include "simple_http/core/http_field.h"
#include "simple_http/http/handler_types.h"
#include "simple_http/http/request.h"
#include "simple_http/http/response.h"

namespace simple_http {
namespace middleware {

// ---------------------------------------------------------------------------
// secure_headers
// ---------------------------------------------------------------------------

// The policy. Empty string = "do not emit this header at all" for the string
// fields; no_sniff turns the nosniff header off.
struct SecureHeadersConfig {
    // Content-Security-Policy value ("default-src 'self'; ..."). Empty = off.
    // CSP is a per-site policy, not a baseline — it must be configured, not
    // guessed.
    std::string content_security_policy{};
    // X-Frame-Options: "DENY" / "SAMEORIGIN". Empty = off.
    std::string frame_options{"DENY"};
    // X-Content-Type-Options: nosniff.
    bool no_sniff{true};
    // Referrer-Policy.
    std::string referrer_policy{"strict-origin-when-cross-origin"};
    // X-XSS-Protection. Empty = off (the header is deprecated).
    std::string x_xss_protection{};
    // Permissions-Policy. Empty = off.
    std::string permissions_policy{};
    // Strict-Transport-Security. max_age == 0 = off; emitted only on TLS
    // requests (Request::secure()).
    std::chrono::seconds hsts_max_age{0};
    bool hsts_include_subdomains{false};
    bool hsts_preload{false};
};

// Headers are written before the chain runs so the handler's send() carries
// them (a one-shot send moves the headers away; writing after next() would be
// too late).
inline Middleware secure_headers(SecureHeadersConfig cfg = {}) {
    return [cfg = std::move(cfg)](Request &req, Response &res, Next next) -> capy::task<void> {
        if (!cfg.content_security_policy.empty()) {
            res.header(std::string{field::content_security_policy}, cfg.content_security_policy);
        }
        if (!cfg.frame_options.empty()) {
            res.header(std::string{field::x_frame_options}, cfg.frame_options);
        }
        if (cfg.no_sniff) {
            res.header(std::string{field::x_content_type_options}, "nosniff");
        }
        if (!cfg.referrer_policy.empty()) {
            res.header(std::string{field::referrer_policy}, cfg.referrer_policy);
        }
        if (!cfg.x_xss_protection.empty()) {
            res.header(std::string{field::x_xss_protection}, cfg.x_xss_protection);
        }
        if (!cfg.permissions_policy.empty()) {
            res.header(std::string{field::permissions_policy}, cfg.permissions_policy);
        }
        if (cfg.hsts_max_age.count() > 0 && req.secure()) {
            std::string value = "max-age=" + std::to_string(cfg.hsts_max_age.count());
            if (cfg.hsts_include_subdomains) {
                value += "; includeSubDomains";
            }
            if (cfg.hsts_preload) {
                value += "; preload";
            }
            res.header(std::string{field::strict_transport_security}, std::move(value));
        }
        co_await next();
    };
}

} // namespace middleware
} // namespace simple_http

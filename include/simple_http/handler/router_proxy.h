#pragma once

// Definitions of Router's HTTP reverse-proxy registration API.
//
// Router is declared in router.h, which deliberately does not include the
// client stack: net/server.h includes router.h, and a server-only translation
// unit must not compile client/http.h. The two registration functions are
// therefore declared in router.h and defined here, next to the runtime
// (handler/http_proxy.h -> client/http.h); installing the runner is what makes
// the two halves meet.
//
// <simple_http.h> includes this header, so umbrella users need no extra
// include. A translation unit that includes handler/router.h directly and
// calls Router::http_proxy()/http_proxy_regex() (or Server::http_proxy()) must
// include this header as well.

#include "http_proxy.h"
#include "router.h"

namespace simple_http {

template <typename Deferred>
inline Router &Router::http_proxy(std::string path, HttpProxyTarget target, ClientConfig client_cfg) {
    // Do not forward Deferred: it would instantiate a separate run_http_proxy
    // (and client stack) per distinct type for no benefit.
    m_http_proxy_runner = &run_http_proxy<>;
    auto scoped_registration = scoped(std::move(path), {});
    m_http_proxy_exact.emplace(
        std::move(scoped_registration.first),
        HttpProxyRoute{std::move(target), std::move(client_cfg), std::move(scoped_registration.second)});
    return *this;
}

template <typename Deferred>
inline Router &Router::http_proxy_regex(const std::string &pattern, HttpProxyTarget target, ClientConfig client_cfg) {
    m_http_proxy_runner = &run_http_proxy<>;
    auto scoped_registration = scoped(pattern, {});
    const std::string full_pattern = m_scopes.empty() ? pattern : scope_regex(pattern);
    try {
        m_http_proxy_regex.emplace_back(
            RegexRoute{simple_http_regex::regex{full_pattern}},
            HttpProxyRoute{std::move(target), std::move(client_cfg), std::move(scoped_registration.second)});
    } catch (const std::exception &e) {
        SIMPLE_HTTP_ERROR_LOG("invalid http proxy regex [{}]: {}", pattern, e.what());
    }
    return *this;
}

} // namespace simple_http

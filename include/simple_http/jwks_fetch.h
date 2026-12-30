#pragma once

// Fetch a JWKS document over the coroutine client: GET, require a 2xx status,
// cap the body, and return the raw JSON. Parsing/validation lives in jwks.h;
// callers decide when to refresh (there is no background cache).

#include "simple_http/client/client.h"
#include "simple_http/core/url_parse.h"
#include "simple_http/http/request.h"
#include <boost/capy/ex/run.hpp>
#include <boost/corosio/io_context.hpp>

#include <chrono>
#include <cstddef>
#include <functional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace simple_http {

namespace detail {

inline bool jwks_loopback_host(std::string_view host) {
    return host == "localhost" || host == "127.0.0.1" || host == "::1";
}

} // namespace detail

inline capy::task<Result<std::string>> async_fetch_jwks_json(Client &client, std::string url,
                                                             std::size_t max_bytes = std::size_t{1} << 20) {
    // Trust anchors fetched over plaintext defeat the purpose; allow loopback
    // for local development. parse_url also accepts ws/wss for the WebSocket
    // client, but JWKS endpoints must be HTTP(S).
    const auto parsed = detail::parse_url(url);
    const bool secure_http =
        parsed.has_value() &&
        (parsed->scheme == "https" || (parsed->scheme == "http" && detail::jwks_loopback_host(parsed->host)));
    if (!secure_http) {
        co_return Result<std::string>{make_error_code(std::errc::invalid_argument), {}};
    }
    RequestBuilder request = client.get(std::move(url));
    request.header(field::accept, "application/json").max_body_bytes(max_bytes).max_redirects(0);
    request.timeout(std::chrono::seconds{10}, std::chrono::seconds{30});
    auto [ec, response] = co_await request.send();
    if (ec) {
        co_return Result<std::string>{ec, {}};
    }
    if (response.status < 200 || response.status >= 300) {
        co_return Result<std::string>{make_error_code(std::errc::protocol_error), {}};
    }
    if (response.body.size() > max_bytes) {
        // Safety net for protocol paths that ignore the per-call body limit.
        co_return Result<std::string>{make_error_code(std::errc::message_size), {}};
    }
    co_return Result<std::string>{Error{}, std::move(response.body)};
}

namespace detail {

inline capy::task<Result<std::string>> fetch_jwks_with_owned_client(corosio::io_context &context, ClientConfig config,
                                                                    std::string url, std::size_t max_bytes) {
    Client client(context, std::move(config));
    auto [ec, body] = co_await async_fetch_jwks_json(client, std::move(url), max_bytes);
    co_return Result<std::string>{ec, std::move(body)};
}

} // namespace detail

// Convenience overload that owns the client for the duration of the fetch.
// The whole client lifetime runs on the target io_context's executor, even when
// the caller awaits it from a different executor.
inline capy::task<Result<std::string>> async_fetch_jwks_json(corosio::io_context &context, ClientConfig config,
                                                             std::string url,
                                                             std::size_t max_bytes = std::size_t{1} << 20) {
    co_return co_await capy::run(context.get_executor())(
        detail::fetch_jwks_with_owned_client(context, std::move(config), std::move(url), max_bytes));
}

// Middleware adapter for JwtConfig::jwks_url / jwks_fetcher. The fetch is
// performed on the request's executor with an owned Client built from
// `config`, so no pool or session is shared across worker threads.
inline std::function<capy::task<Result<std::string>>(Request &, std::string_view, std::size_t)>
make_jwks_fetcher(ClientConfig config = {}) {
    return [config = std::move(config)](Request &req, std::string_view url,
                                        std::size_t max_bytes) -> capy::task<Result<std::string>> {
        if (req.io_context() == nullptr) {
            co_return Result<std::string>{make_error_code(std::errc::operation_not_supported), {}};
        }
        Client client(*req.io_context(), config);
        co_return co_await async_fetch_jwks_json(client, std::string{url}, max_bytes);
    };
}

} // namespace simple_http

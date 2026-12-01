#pragma once

// Fetching a JWKS document over the HTTP client.
//
// Split from jwks.h so the JWT verifier does not depend on client/http.h.
// <simple_http.h> includes both.

#include "jwks.h"

#if SIMPLE_HTTP_HAS_GLAZE

#include <memory>
#include <string>
#include <utility>

#include "../client/http.h"
#include "../core/asio_compat.h"

namespace simple_http {

namespace detail {

struct FetchJwksOp {
    Client &client;
    std::string url;
    std::size_t max_bytes;
    std::shared_ptr<Response> response;

    asio::any_io_executor get_executor() const noexcept { return client.executor(); }

    // Initiation: start the buffered send. Completion arrives in the Response
    // overload below.
    template <typename Self> void operator()(Self &self) { client.get(url).send(std::move(self)); }

    template <typename Self> void operator()(Self &self, error_code ec, Response sent) {
        if (ec) {
            self.complete(ec, std::string{});
            return;
        }
        response = std::make_shared<Response>(std::move(sent));
        response->async_read_all(max_bytes, std::move(self));
    }

    template <typename Self> void operator()(Self &self, error_code ec, std::string body) {
        self.complete(ec, std::move(body));
    }
};

} // namespace detail

// Fetches a JWKS document. The caller decides when to refresh it and how to
// react to a fetch failure; this is intentionally not a background cache.
// Completion signature: void(error_code, std::string).
template <typename Token>
auto async_fetch_jwks_json(Client &client, std::string url, std::size_t max_bytes, Token &&token) {
    return asio::async_compose<Token, void(error_code, std::string)>(
        detail::FetchJwksOp{client, std::move(url), max_bytes}, token, client.executor());
}

template <typename Token> auto async_fetch_jwks_json(Client &client, std::string url, Token &&token) {
    return async_fetch_jwks_json(client, std::move(url), 1 << 20, std::forward<Token>(token));
}

} // namespace simple_http

#endif // SIMPLE_HTTP_HAS_GLAZE

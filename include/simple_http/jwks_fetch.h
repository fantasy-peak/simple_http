#pragma once

// Fetch a JWKS document over the coroutine client: GET, require a 2xx status,
// cap the body, and return the raw JSON. Parsing/validation lives in jwks.h;
// callers decide when to refresh (there is no background cache).

#include "simple_http/client.h"
#include <boost/corosio/io_context.hpp>

#include <cstddef>
#include <string>
#include <system_error>
#include <utility>

namespace simple_http {

inline capy::task<Result<std::string>> async_fetch_jwks_json(Client &client, std::string url,
                                                             std::size_t max_bytes = std::size_t{1} << 20) {
    RequestBuilder request = client.get(std::move(url));
    request.header("accept", "application/json").max_body_bytes(max_bytes);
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

// Convenience overload that owns the client for the duration of the fetch.
inline capy::task<Result<std::string>> async_fetch_jwks_json(corosio::io_context &context, const ClientConfig &config,
                                                             std::string url,
                                                             std::size_t max_bytes = std::size_t{1} << 20) {
    Client client(context, config);
    auto [ec, body] = co_await async_fetch_jwks_json(client, std::move(url), max_bytes);
    co_return Result<std::string>{ec, std::move(body)};
}

} // namespace simple_http

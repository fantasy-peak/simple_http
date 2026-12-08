#pragma once

// Name-resolution hook for the client and reverse proxy (default: getaddrinfo).

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "simple_http/core/async_types.h"
#include <boost/corosio/endpoint.hpp>
#include <boost/corosio/io_context.hpp>
#include <boost/corosio/resolver.hpp>

namespace simple_http {

// (host, port) -> (error_code, endpoints). The task runs on the client's
// io_context; an empty endpoint list without an error means host not found.
using ResolveFn =
    std::function<capy::task<capy::results<std::vector<corosio::endpoint>>>(std::string host, std::uint16_t port)>;

inline capy::task<capy::results<std::vector<corosio::endpoint>>>
resolve_endpoints(corosio::io_context &context, const ResolveFn &resolve, std::string host, std::uint16_t port) {
    if (resolve) {
        co_return co_await resolve(std::move(host), port);
    }
    corosio::resolver resolver(context);
    co_return co_await resolver.resolve(host, std::to_string(port));
}

} // namespace simple_http

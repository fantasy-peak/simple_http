#pragma once

// Type of the pluggable remote JWKS fetcher. The context is the executor on
// which the fetch must run; callers await it on that executor (Model A).
// auth/ itself does not depend on HTTP Request or on the middleware layer.

#include <cstddef>
#include <functional>
#include <string>
#include <string_view>

#include <boost/corosio/io_context.hpp>

#include "simple_http/core/async_types.h"

namespace simple_http {

using JwksFetcher =
    std::function<capy::task<Result<std::string>>(corosio::io_context &, std::string_view url, std::size_t max_bytes)>;

} // namespace simple_http

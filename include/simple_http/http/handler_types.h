#pragma once

// Lightweight handler/middleware vocabulary. Headers that only accept or store
// Handler / Middleware / Next (for example middleware and proxy facades) include
// this instead of pulling the complete handler adapters and Router.

#include <functional>

#include "simple_http/core/async_types.h"

namespace simple_http {

class Request;
class Response;

using Handler = std::function<capy::task<void>(Request &, Response &)>;
using RouteGuard = std::function<bool(const Request &)>;
using Next = std::function<capy::task<void>()>;
using Middleware = std::function<capy::task<void>(Request &, Response &, Next)>;

} // namespace simple_http

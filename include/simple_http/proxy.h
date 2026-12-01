#pragma once

// Server-side HTTP reverse proxy. Pulls in the client stack, so it is not part
// of simple_http/server.h.

#include "simple_http/handler/http_proxy.h"
#include "simple_http/handler/router_proxy.h"

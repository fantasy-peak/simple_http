#pragma once

// simple_http umbrella: the whole library.
//
// Layer aggregates:
//   <simple_http/server.h>   core/proto/transport + engine + handler + net
//   <simple_http/client.h>   HTTP/1.1, HTTP/2, HTTP/3 clients and helpers
// Optional bridges kept out of the aggregates:
//   <simple_http/proxy.h>              server-side HTTP reverse proxy
//   <simple_http/handler/jwt.h>        JWT/JWKS verification
//   <simple_http/handler/jwks_fetch.h> JWKS fetching over the client
//   <simple_http/openapi/openapi.h>    glaze-backed schema generation

#include "simple_http/server.h"

#include "simple_http/client.h"

#include "simple_http/proxy.h"

#include "simple_http/handler/jwks_fetch.h"
#include "simple_http/handler/jwt.h"

#include "simple_http/openapi/openapi.h"

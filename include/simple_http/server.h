#pragma once

// Server-only aggregate: core/proto/transport, the h1/h2/h3 engines, routing,
// middleware, static files, sessions/CSRF, TLS listeners and net/server.
//
// Optional server features that pull in the client stack or glaze schemas are
// not included here:
//   * reverse proxy      -> <simple_http/proxy.h>
//   * JWT/JWKS           -> <simple_http/handler/jwt.h>
//   * JWKS fetching      -> <simple_http/handler/jwks_fetch.h>
//   * OpenAPI generation -> <simple_http/openapi/openapi.h>
// For everything use <simple_http.h>; for the client side use
// <simple_http/client.h>.

// --- core ---
#include "simple_http/core/accept_encoding.h"
#include "simple_http/core/address.h"
#include "simple_http/core/base64.h"
#include "simple_http/core/compat.h"
#include "simple_http/core/compression.h"
#include "simple_http/core/content_encoding.h"
#include "simple_http/core/format.h"
#include "simple_http/core/glaze_support.h"
#include "simple_http/core/http_date.h"
#include "simple_http/core/http_field.h"
#include "simple_http/core/http_method.h"
#include "simple_http/core/http_status.h"
#include "simple_http/core/io_pool.h"
#include "simple_http/core/limits.h"
#include "simple_http/core/logging.h"
#include "simple_http/core/mime.h"
#include "simple_http/core/resolve.h"
#include "simple_http/core/result.h"
#include "simple_http/core/source_location.h"
#include "simple_http/core/static_table.h"
#include "simple_http/core/tls_version.h"
#include "simple_http/core/types.h"
#include "simple_http/core/url_encoding.h"
#include "simple_http/core/url_path.h"
#include "simple_http/core/validators.h"
#include "simple_http/core/version.h"

// --- proto ---
#include "simple_http/proto/body.h"
#include "simple_http/proto/compressing_writer.h"
#include "simple_http/proto/error_body.h"
#include "simple_http/proto/form.h"
#include "simple_http/proto/headers.h"
#include "simple_http/proto/json.h"
#include "simple_http/proto/multipart.h"
#include "simple_http/proto/multipart_stream.h"
#include "simple_http/proto/params.h"
#include "simple_http/proto/query.h"
#include "simple_http/proto/request.h"
#include "simple_http/proto/response.h"
#include "simple_http/proto/response_writer.h"
#include "simple_http/proto/websocket.h"
#include "simple_http/proto/ws_deflate.h"
#include "simple_http/proto/ws_frame.h"

// --- transport ---
#include "simple_http/transport/tcp_transport.h"
#include "simple_http/transport/tls_context.h"
#include "simple_http/transport/tls_transport.h"
#include "simple_http/transport/transport.h"

// --- engine/handler ---
#include "simple_http/engine/dispatcher.h"
#include "simple_http/engine/h1/ws_proxy.h"
#include "simple_http/engine/ws_proxy_common.h"
#include "simple_http/handler/builtin_middleware.h"
#include "simple_http/handler/conditionals.h"
#include "simple_http/handler/cors.h"
#include "simple_http/handler/csrf.h"
#include "simple_http/handler/extract.h"
#include "simple_http/handler/file_response.h"
#include "simple_http/handler/handler.h"
#include "simple_http/handler/rate_limit.h"
#include "simple_http/handler/router.h"
#include "simple_http/handler/router_static.h"
#include "simple_http/handler/secure_headers.h"
#include "simple_http/handler/session.h"
#include "simple_http/handler/static_files.h"
#include "simple_http/handler/upload.h"
#include "simple_http/handler/validation.h"

// --- OpenAPI document model (schema generation is opt-in) ---
#include "simple_http/openapi/openapi_doc.h"

// --- net ---
#include "simple_http/net/connection.h"
#include "simple_http/net/server.h"

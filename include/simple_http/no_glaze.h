#pragma once

// Glaze-free aggregate: server, client, routing and middleware without the
// JSON / OpenAPI / JWT layer. Prefer this over <simple_http.h> when a
// translation unit does not need typed JSON; it avoids pulling glaze.

#include "simple_http/access_log.h"
#include "simple_http/body.h"
#include "simple_http/client.h"
#include "simple_http/client/multipart_stream.h"
#include "simple_http/core/async_types.h"
#include "simple_http/csrf.h"
#include "simple_http/error_body.h"
#include "simple_http/file_response.h"
#include "simple_http/http_reverse_proxy.h"
#include "simple_http/middleware.h"
#include "simple_http/multipart.h"
#include "simple_http/multipart_stream.h"
#include "simple_http/quic/udp.h"
#include "simple_http/rate_limit.h"
#include "simple_http/request.h"
#include "simple_http/response.h"
#include "simple_http/router.h"
#include "simple_http/server.h"
#include "simple_http/session.h"
#include "simple_http/sse_writer.h"
#include "simple_http/upload.h"
#include "simple_http/validation.h"
#include "simple_http/websocket.h"
#include "simple_http/websocket_reverse_proxy.h"
#include "simple_http/websocket_upgrade.h"

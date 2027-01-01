#pragma once

// Glaze-free aggregate: server, client, routing and middleware without the
// JSON / OpenAPI / JWT layer. Prefer this over <simple_http.h> when a
// translation unit does not need typed JSON; it avoids pulling glaze.

#include "simple_http/client/client.h"
#include "simple_http/client/multipart_stream.h"
#include "simple_http/core/async_types.h"
#include "simple_http/http/body.h"
#include "simple_http/http/cookie.h"
#include "simple_http/http/error_body.h"
#include "simple_http/http/file_response.h"
#include "simple_http/http/hijack.h"
#include "simple_http/http/multipart.h"
#include "simple_http/http/multipart_stream.h"
#include "simple_http/http/request.h"
#include "simple_http/http/response.h"
#include "simple_http/http/router.h"
#include "simple_http/http/temp_file.h"
#include "simple_http/http/upload.h"
#include "simple_http/http/validation.h"
#include "simple_http/middleware/middleware.h"
#include "simple_http/proxy/proxy.h"
#include "simple_http/quic/udp.h"
#include "simple_http/server/server.h"
#include "simple_http/sse/writer.h"
#include "simple_http/websocket/upgrade.h"
#include "simple_http/websocket/websocket.h"

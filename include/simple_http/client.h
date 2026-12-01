#pragma once

// Client-only aggregate: HTTP/1.1, HTTP/2 and HTTP/3 clients, streaming
// bodies, cookies, SSE, multipart uploads, WebSocket and outbound proxies.
// For the full library use <simple_http.h>; for the server side use
// <simple_http/server.h>.

#include "simple_http/client/client_config.h"
#include "simple_http/client/client_stream.h"
#include "simple_http/client/cookie_jar.h"
#include "simple_http/client/decompressing_stream.h"
#include "simple_http/client/h1_client.h"
#include "simple_http/client/h2_client.h"
#include "simple_http/client/http.h"
#include "simple_http/client/multipart_stream.h"
#include "simple_http/client/multiplexed_session.h"
#include "simple_http/client/proxy.h"
#include "simple_http/client/sse.h"
#include "simple_http/client/tls_client.h"
#include "simple_http/client/url.h"
#include "simple_http/client/ws_client.h"

#pragma once

// Version-agnostic HTTP model aggregate: core value types, Headers, HTTP
// conditionals and simple helpers. Content codings (zlib/brotli), WebSocket
// framing/deflate and JSON/OpenAPI stay in their own domain headers so this
// aggregate stays lightweight.
//
// It does not pull core/glaze_support.h: that header includes <glaze/glaze.hpp>,
// and no protocol value type here needs it. Include it explicitly for the
// SIMPLE_HTTP_HAS_GLAZE feature gate.

#include "simple_http/core/base64.h"
#include "simple_http/core/format.h"
#include "simple_http/core/http_date.h"
#include "simple_http/core/http_field.h"
#include "simple_http/core/http_method.h"
#include "simple_http/core/http_status.h"
#include "simple_http/core/limits.h"
#include "simple_http/core/logging.h"
#include "simple_http/core/mime.h"
#include "simple_http/core/source_location.h"
#include "simple_http/core/span.h"
#include "simple_http/core/types.h"
#include "simple_http/core/url_encoding.h"
#include "simple_http/core/url_path.h"
#include "simple_http/core/version.h"
#include "simple_http/http/conditional.h"
#include "simple_http/proto/headers.h"

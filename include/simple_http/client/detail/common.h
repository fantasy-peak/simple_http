#pragma once

// Coroutine-native client: HTTP/1.1, h2c/ALPN h2 and HTTP/3 (Linux builds with
// SIMPLE_HTTP_ENABLE_HTTP3), buffered requests and responses with redirects.
// Idle HTTP/1.1 connections are kept per (scheme, authority, proxy) and reused,
// mirroring Go's net/http Transport and hyper-util's legacy pool: a request
// takes one connection exclusively, concurrent requests open more, and at most
// `max_idle_connections_per_host` are retained once they go idle.

#include <boost/capy/cond.hpp>
#include <boost/capy/ex/async_event.hpp>
#include <boost/capy/ex/async_mutex.hpp>
#include <boost/capy/ex/await_context.hpp>
#include <boost/capy/ex/run_async.hpp>
#include <boost/capy/io/write.hpp>
#include <boost/corosio/timeout.hpp>
#include <variant>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <concepts>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <fstream>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

#include <arpa/inet.h>
#include <netinet/in.h>

#include "simple_http/client/cookie_jar.h"
#include "simple_http/client/detail/client_observation.h"
#include "simple_http/client/detail/h1_head_read.h"
#include "simple_http/client/errors.h"
#include "simple_http/client/stream.h"
#include "simple_http/core/async_types.h"
#include "simple_http/core/base64.h"
#include "simple_http/core/http_field.h"
#include "simple_http/core/http_method.h"
#include "simple_http/core/http_status.h"
#include "simple_http/core/http_version.h"
#include "simple_http/core/ip.h"
#include "simple_http/core/limits.h"
#include "simple_http/core/observer.h"
#include "simple_http/core/resolve.h"
#include "simple_http/core/types.h"
#include "simple_http/core/url_parse.h"
#include "simple_http/detail/deadline.h"
#include "simple_http/detail/stream_util.h"
#include "simple_http/encoding/content_encoding.h"
#include "simple_http/engine/h1/parser.h"
#include "simple_http/engine/h2/frame.h"
#include "simple_http/engine/h2/hpack_decoder.h"
#include "simple_http/engine/h2/hpack_encoder.h"
#include "simple_http/proto/headers.h"
#include "simple_http/sse/stream.h"
#include "simple_http/websocket/websocket.h"
#include <boost/capy/io/any_stream.hpp>
#include <boost/corosio/delay.hpp>
#include <boost/corosio/io_context.hpp>
#include <boost/corosio/openssl_stream.hpp>
#include <boost/corosio/socket_option.hpp>
#include <boost/corosio/tcp_socket.hpp>
#include <boost/corosio/tls_context.hpp>
#include <boost/corosio/tls_stream.hpp>

#if defined(SIMPLE_HTTP_ENABLE_HTTP3) && defined(__linux__)
#include "simple_http/engine/h3/client.h"
#endif

#include "simple_http/client/config.h"

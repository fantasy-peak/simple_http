#pragma once

// Compile-time selection of the UDP platform backend. Each backend defines
// `simple_http::quic::detail::UdpPlatform` with the same interface.

#include "simple_http/quic/detail/udp_types.h"

#if defined(__linux__) || defined(__ANDROID__)
#include "simple_http/quic/detail/udp_linux.h"
#elif defined(__unix__) || defined(__APPLE__)
#include "simple_http/quic/detail/udp_posix.h"
#else
#error "simple_http QUIC UDP: no backend implemented for this platform yet"
#endif

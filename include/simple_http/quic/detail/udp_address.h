#pragma once

// Native socket address storage for the QUIC transport.
//
// Only this header (and the selected UDP platform backend) may include OS
// socket headers. Everything above sees `Endpoint` plus `void*`/length views
// into this storage.

#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <netinet/in.h>
#include <sys/socket.h>
#endif

#include <cstddef>

namespace simple_http::quic::detail {

#if defined(_WIN32)
using native_sockaddr_storage = SOCKADDR_STORAGE;
using native_socklen = int;
#else
using native_sockaddr_storage = sockaddr_storage;
using native_socklen = socklen_t;
#endif

inline constexpr std::size_t kNativeSockaddrCapacity = sizeof(native_sockaddr_storage);

} // namespace simple_http::quic::detail

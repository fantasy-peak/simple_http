#pragma once

// Server worker backend selection.
//
// Availability is corosio's compile-time feature macro, not a project copy:
//
//   BOOST_COROSIO_HAS_EPOLL
//   BOOST_COROSIO_HAS_URING
//
// They are 0/1 in <boost/corosio/backend.hpp>. IoBackend always names both
// choices so user code stays source-compatible; selecting a backend that this
// corosio build lacks makes Server::start() return
// std::errc::operation_not_supported. A backend that exists but cannot be
// initialized (kernel or seccomp restrictions) propagates the io_context
// construction error instead.

namespace simple_http {

enum class IoBackend {
    Epoll,
    Uring,
};

} // namespace simple_http

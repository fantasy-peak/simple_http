#pragma once

// Absolute deadline value shared by request/client options and protocol
// helpers. Deadlines are plain data; an enforcing scope (timeout middleware or
// a client operation) owns any timer.

#include <chrono>
#include <optional>

namespace simple_http {

using Deadline = std::optional<std::chrono::steady_clock::time_point>;

} // namespace simple_http

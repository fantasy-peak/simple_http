#pragma once

// Non-owning byte/object view: alias for std::span.

#include <span>

namespace simple_http {

template <typename T> using span = std::span<T>;

} // namespace simple_http

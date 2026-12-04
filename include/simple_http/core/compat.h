#pragma once

// Minimal compatibility helpers for the coroutine tree.

#include <string_view>

namespace simple_http {

inline bool starts_with(std::string_view value, std::string_view prefix) noexcept { return value.starts_with(prefix); }

} // namespace simple_http

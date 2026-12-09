#pragma once

// Shared path-exclusion matching (compression / decompression / CORS).

#include <string>
#include <string_view>
#include <vector>

namespace simple_http {
namespace middleware {
namespace detail {

// Whether `path` matches an excluded entry. A trailing '/' marks a subtree:
// "/assets/" excludes "/assets/app.js" but not "/assetsx".
inline bool path_is_excluded(const std::vector<std::string> &excluded, std::string_view path) {
    for (const auto &entry : excluded) {
        if (entry.empty()) {
            continue;
        }
        if (entry.back() == '/') {
            const std::string_view prefix{entry.data(), entry.size() - 1};
            if (path == prefix || (path.size() > entry.size() && path.substr(0, entry.size()) == entry)) {
                return true;
            }
        } else if (path == entry) {
            return true;
        }
    }
    return false;
}

} // namespace detail
} // namespace middleware
} // namespace simple_http

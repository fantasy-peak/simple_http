#pragma once

// Per-io_context shutdown hooks. Components that cache objects bound to a
// worker io_context (for example the reverse proxy's per-context Client) register
// a hook so the Server can tear them down while the context is still alive,
// before stop_workers()/m_workers.clear() destroys it.

#include <functional>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

#include <boost/corosio/io_context.hpp>

namespace simple_http::detail {

inline std::mutex &context_hook_mutex() {
    static std::mutex mutex;
    return mutex;
}

inline std::unordered_map<corosio::io_context *, std::vector<std::function<void()>>> &context_hooks() {
    static std::unordered_map<corosio::io_context *, std::vector<std::function<void()>>> hooks;
    return hooks;
}

inline void add_context_shutdown_hook(corosio::io_context *context, std::function<void()> hook) {
    if (context == nullptr) {
        return;
    }
    const std::lock_guard lock{context_hook_mutex()};
    context_hooks()[context].push_back(std::move(hook));
}

inline void run_context_shutdown_hooks(corosio::io_context *context) noexcept {
    if (context == nullptr) {
        return;
    }
    std::vector<std::function<void()>> hooks;
    {
        const std::lock_guard lock{context_hook_mutex()};
        auto &all = context_hooks();
        const auto it = all.find(context);
        if (it == all.end()) {
            return;
        }
        hooks = std::move(it->second);
        all.erase(it);
    }
    for (auto &hook : hooks) {
        try {
            hook();
        } catch (...) {
        }
    }
}

} // namespace simple_http::detail

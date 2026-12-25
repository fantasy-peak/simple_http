#pragma once

// Shared lifetime binding for stream objects (ClientStream / SseStream /
// WebSocket): binds a CancelToken (or raw stop_token) to a cancel callback and
// posts the callback back to the owning io_context via StopTokenBinding.

#include <memory>
#include <stop_token>
#include <utility>

#include <boost/corosio/io_context.hpp>

#include "simple_http/core/cancel_token.h"
#include "simple_http/detail/stop_cancel.h"

namespace simple_http::detail {

class StreamCancelBinding {
  public:
    StreamCancelBinding() = default;
    ~StreamCancelBinding() { clear(); }

    StreamCancelBinding(const StreamCancelBinding &) = delete;
    StreamCancelBinding &operator=(const StreamCancelBinding &) = delete;
    StreamCancelBinding(StreamCancelBinding &&) = delete;
    StreamCancelBinding &operator=(StreamCancelBinding &&) = delete;

    template <typename CancelFn> void bind(const CancelToken &token, corosio::io_context &io, CancelFn cancel_fn) {
        if (!token.valid()) {
            clear();
            return;
        }
        bind(token.stop_token(), io, std::move(cancel_fn), token);
    }

    template <typename CancelFn>
    void bind(std::stop_token token, corosio::io_context &io, CancelFn cancel_fn, CancelToken saved = {}) {
        if (!token.stop_possible() && !token.stop_requested()) {
            clear();
            return;
        }
        clear();
        auto state = std::make_shared<StopCancelState>();
        state->set(std::forward<CancelFn>(cancel_fn));
        auto binding = std::make_shared<StopTokenBinding>(std::move(token), io, state);
        m_token = std::move(saved);
        m_state = std::move(state);
        m_binding = std::move(binding);
    }

    void clear() noexcept {
        if (m_state) {
            m_state->clear();
        }
        m_binding.reset();
        m_state.reset();
        m_token = CancelToken{};
    }

  private:
    // Keep the CancelToken state alive so parent cancellation keeps
    // propagating even after the caller's handle leaves scope.
    CancelToken m_token;
    std::shared_ptr<StopCancelState> m_state;
    std::shared_ptr<StopTokenBinding> m_binding;
};

} // namespace simple_http::detail

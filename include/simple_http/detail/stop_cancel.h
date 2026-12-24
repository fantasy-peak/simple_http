#pragma once

// Binds a caller-owned std::stop_token to a stream object's cancel/abort
// operation. The token callback may run on any thread, so the actual
// cancellation is posted to the owning io_context (Model A: stream state is
// only touched on its connection/client executor).

#include <functional>
#include <memory>
#include <mutex>
#include <stop_token>
#include <utility>

#include <boost/capy/ex/run_async.hpp>
#include <boost/corosio/io_context.hpp>

#include "simple_http/core/async_types.h"

namespace simple_http::detail {

struct StopCancelState {
    std::mutex mutex;
    std::function<void()> cancel;

    void set(std::function<void()> fn) {
        std::lock_guard<std::mutex> lock(mutex);
        cancel = std::move(fn);
    }

    void clear() noexcept {
        std::lock_guard<std::mutex> lock(mutex);
        cancel = {};
    }

    void invoke() noexcept {
        std::function<void()> fn;
        {
            std::lock_guard<std::mutex> lock(mutex);
            fn = cancel;
        }
        if (fn) {
            try {
                fn();
            } catch (...) {
            }
        }
    }
};

class StopTokenBinding {
  public:
    StopTokenBinding(std::stop_token token, corosio::io_context &context, std::shared_ptr<StopCancelState> state)
        : m_state(std::move(state)) {
        if (token.stop_requested()) {
            // Constructed from the owning client's call path, on its executor.
            m_state->invoke();
            return;
        }
        if (!token.stop_possible()) {
            return;
        }
        m_callback =
            std::make_unique<callback_type>(token, callback{std::weak_ptr<StopCancelState>(m_state), &context});
    }

    StopTokenBinding(const StopTokenBinding &) = delete;
    StopTokenBinding &operator=(const StopTokenBinding &) = delete;
    StopTokenBinding(StopTokenBinding &&) = delete;
    StopTokenBinding &operator=(StopTokenBinding &&) = delete;

  private:
    static capy::task<void> post_cancel(std::shared_ptr<StopCancelState> state) {
        state->invoke();
        co_return;
    }

    struct callback {
        std::weak_ptr<StopCancelState> state;
        corosio::io_context *context;

        void operator()() const noexcept {
            if (auto locked = state.lock()) {
                capy::run_async(context->get_executor())(post_cancel(std::move(locked)));
            }
        }
    };

    // Destruction order: callback first (unregisters and waits for an in-flight
    // callback), then the shared state.
    std::shared_ptr<StopCancelState> m_state;
    using callback_type = std::stop_callback<callback>;
    std::unique_ptr<callback_type> m_callback;
};

} // namespace simple_http::detail

#pragma once

// Links two stop tokens into one std::stop_source. Used when a client request
// binds an explicit caller token in addition to the awaiting coroutine's own
// cancellation. A std::stop_callback runs its callback immediately when the
// token is already stopped, so pre-canceled inputs latch m_source at once.

#include <functional>
#include <stop_token>
#include <utility>

namespace simple_http::detail {

class LinkedStopSource {
  public:
    LinkedStopSource(std::stop_token first, std::stop_token second)
        : m_first(std::move(first), [this] { m_source.request_stop(); }),
          m_second(std::move(second), [this] { m_source.request_stop(); }) {}

    LinkedStopSource(const LinkedStopSource &) = delete;
    LinkedStopSource &operator=(const LinkedStopSource &) = delete;
    LinkedStopSource(LinkedStopSource &&) = delete;
    LinkedStopSource &operator=(LinkedStopSource &&) = delete;

    [[nodiscard]] std::stop_token get_token() const noexcept { return m_source.get_token(); }

  private:
    // Member order matters: the source outlives the callbacks, whose callbacks
    // may still run while the destructor blocks on them.
    std::stop_source m_source;
    std::stop_callback<std::function<void()>> m_first;
    std::stop_callback<std::function<void()>> m_second;
};

} // namespace simple_http::detail

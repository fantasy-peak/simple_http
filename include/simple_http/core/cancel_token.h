#pragma once

// Explicit cancellation token (Rust CancellationToken discipline): shared
// cancellation state, first-cause-wins, parent/child propagation and
// std::stop_token interop. No values, deadlines, timers, transport or executor
// state live here.
//
// Model A: the caller guarantees every cancel()/child() call runs on the
// owning executor. No locks or cross-thread dispatch are added.

#include <atomic>
#include <functional>
#include <memory>
#include <stop_token>
#include <utility>

#include "simple_http/core/cancel.h"

namespace simple_http {

class CancelToken {
    struct State {
        std::stop_source source;
        std::atomic<CancelReason> cause{CancelReason::None};
        std::shared_ptr<State> parent;
        std::unique_ptr<std::stop_callback<std::function<void()>>> parent_callback;

        void cancel_direct(CancelReason reason) noexcept {
            if (reason == CancelReason::None) {
                reason = CancelReason::CallerCanceled;
            }
            if (source.stop_requested()) {
                return;
            }
            cause.store(reason, std::memory_order_release);
            source.request_stop();
        }
    };

  public:
    class CancelGuard;

    CancelToken() = default;

    [[nodiscard]] static CancelToken root() {
        CancelToken token;
        token.m_state = std::make_shared<State>();
        return token;
    }

    // Copy semantics: clones share the same cancellation state.
    [[nodiscard]] CancelToken clone() const noexcept { return *this; }

    // Child token: cancelling the parent cancels the child; cancelling the
    // child does not affect the parent. An invalid parent still derives a
    // valid independent child.
    [[nodiscard]] CancelToken child() const {
        CancelToken result;
        result.m_state = std::make_shared<State>();
        if (!m_state) {
            return result;
        }
        result.m_state->parent = m_state;
        std::weak_ptr<State> weak_child = result.m_state;
        std::weak_ptr<State> weak_parent = m_state;
        const std::stop_token parent_token = m_state->source.get_token();
        result.m_state->parent_callback =
            std::make_unique<std::stop_callback<std::function<void()>>>(parent_token, [weak_child, weak_parent]() {
                if (auto child_state = weak_child.lock()) {
                    CancelReason reason = CancelReason::CallerCanceled;
                    if (auto parent_state = weak_parent.lock()) {
                        reason = parent_state->cause.load(std::memory_order_acquire);
                        if (reason == CancelReason::None) {
                            reason = CancelReason::CallerCanceled;
                        }
                    }
                    child_state->cancel_direct(reason);
                }
            });
        return result;
    }

    [[nodiscard]] bool valid() const noexcept { return static_cast<bool>(m_state); }
    [[nodiscard]] bool cancelled() const noexcept { return m_state && m_state->source.stop_requested(); }

    [[nodiscard]] CancelReason cause() const noexcept {
        return m_state ? m_state->cause.load(std::memory_order_acquire) : CancelReason::None;
    }

    [[nodiscard]] std::stop_token stop_token() const noexcept {
        return m_state ? m_state->source.get_token() : std::stop_token{};
    }

    // Idempotent; first cause wins. Must be called on the owning executor.
    void cancel(CancelReason reason = CancelReason::CallerCanceled) const noexcept {
        // Hold a local reference: a stop callback may release the last external
        // CancelToken while cancel_direct() is still executing.
        auto state = m_state;
        if (state) {
            state->cancel_direct(reason);
        }
    }

    [[nodiscard]] CancelGuard drop_guard(CancelReason reason = CancelReason::CallerCanceled) const noexcept;

  private:
    std::shared_ptr<State> m_state;
};

// Drop guard: cancels the token on scope exit unless dismissed.
class CancelToken::CancelGuard {
  public:
    CancelGuard() = default;
    CancelGuard(CancelToken token, CancelReason reason) noexcept
        : m_token(std::move(token)), m_reason(reason), m_active(true) {}
    ~CancelGuard() {
        if (m_active) {
            m_token.cancel(m_reason);
        }
    }
    CancelGuard(const CancelGuard &) = delete;
    CancelGuard &operator=(const CancelGuard &) = delete;
    CancelGuard(CancelGuard &&other) noexcept
        : m_token(std::move(other.m_token)), m_reason(other.m_reason), m_active(other.m_active) {
        other.m_active = false;
    }
    CancelGuard &operator=(CancelGuard &&other) noexcept {
        if (this != &other) {
            if (m_active) {
                m_token.cancel(m_reason);
            }
            m_token = std::move(other.m_token);
            m_reason = other.m_reason;
            m_active = other.m_active;
            other.m_active = false;
        }
        return *this;
    }
    void dismiss() noexcept { m_active = false; }

  private:
    CancelToken m_token;
    CancelReason m_reason{CancelReason::CallerCanceled};
    bool m_active{false};
};

inline CancelToken::CancelGuard CancelToken::drop_guard(CancelReason reason) const noexcept {
    return CancelGuard{*this, reason};
}

} // namespace simple_http

#pragma once

// Absolute-deadline helpers shared by the protocol engines. Thread affinity is
// the connection's executor, so these are plain values, not atomics.

#include <chrono>
#include <optional>

#include "simple_http/core/deadline.h"

namespace simple_http::detail {

using Deadline = simple_http::Deadline;

inline Deadline deadline_from(std::chrono::steady_clock::time_point start, std::chrono::milliseconds budget) noexcept {
    if (budget.count() <= 0) {
        return std::nullopt;
    }
    // A very large configured budget must not overflow the time point.
    const auto max = std::chrono::steady_clock::time_point::max();
    if (budget > std::chrono::duration_cast<std::chrono::milliseconds>(max - start)) {
        return max;
    }
    return start + budget;
}

inline Deadline deadline_after(std::chrono::milliseconds budget) noexcept {
    if (budget.count() <= 0) {
        return std::nullopt;
    }
    return deadline_from(std::chrono::steady_clock::now(), budget);
}

inline bool expired(Deadline deadline) noexcept {
    return deadline.has_value() && *deadline <= std::chrono::steady_clock::now();
}

inline std::chrono::milliseconds remaining(Deadline deadline) noexcept {
    if (!deadline.has_value()) {
        return std::chrono::milliseconds{0};
    }
    const auto left =
        std::chrono::duration_cast<std::chrono::milliseconds>(*deadline - std::chrono::steady_clock::now());
    return left.count() > 0 ? left : std::chrono::milliseconds{0};
}

// Remaining budget for call sites where 0 means "timeout disabled". A deadline
// that is still in the future by less than a millisecond must not truncate to
// 0 and silently drop the bound.
inline std::chrono::milliseconds remaining_budget(Deadline deadline) noexcept {
    if (!deadline.has_value()) {
        return std::chrono::milliseconds{0};
    }
    const auto now = std::chrono::steady_clock::now();
    if (*deadline <= now) {
        return std::chrono::milliseconds{0};
    }
    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(*deadline - now);
    return left.count() > 0 ? left : std::chrono::milliseconds{1};
}

// The earlier of two deadlines; a missing deadline means "unbounded".
inline Deadline earliest(Deadline a, Deadline b) noexcept {
    if (!a.has_value()) {
        return b;
    }
    if (!b.has_value()) {
        return a;
    }
    return *a < *b ? a : b;
}

// The deadline that a single operation should observe: the absolute request
// deadline or the progress budget, whichever comes first.
inline Deadline operation_deadline(Deadline absolute, std::chrono::milliseconds progress) noexcept {
    return earliest(absolute, deadline_after(progress));
}

// The smaller enabled (positive) budget; 0 when neither is enabled.
inline std::chrono::milliseconds min_positive(std::chrono::milliseconds a, std::chrono::milliseconds b) noexcept {
    if (a.count() <= 0) {
        return b.count() > 0 ? b : std::chrono::milliseconds{0};
    }
    if (b.count() <= 0) {
        return a;
    }
    return a < b ? a : b;
}

} // namespace simple_http::detail

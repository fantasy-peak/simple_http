#pragma once

// RFC 7519 §2 NumericDate conversion. JSON numbers may be fractional; the
// claim/check representation is whole Unix seconds.

#include <cmath>
#include <cstdint>
#include <limits>

namespace simple_http::jwt_detail {

// Convert a parsed NumericDate to whole seconds. ceil keeps integer-`now`
// comparisons aligned with sub-second semantics (a fractional exp stays valid
// through its second, a fractional nbf is not valid until that second
// completes). Out-of-range values saturate so the existing unsigned-difference
// time checks stay overflow-free.
inline bool numeric_date_to_seconds(double value, std::int64_t &out) noexcept {
    if (!std::isfinite(value)) {
        return false;
    }
    constexpr double kTwoTo63 = 9223372036854775808.0;
    if (value >= kTwoTo63) {
        out = std::numeric_limits<std::int64_t>::max();
        return true;
    }
    if (value <= -kTwoTo63) {
        out = std::numeric_limits<std::int64_t>::min();
        return true;
    }
    out = static_cast<std::int64_t>(std::ceil(value));
    return true;
}

} // namespace simple_http::jwt_detail

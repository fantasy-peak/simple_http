#pragma once

// JWT header/payload wire models and claim conversion. Internal to auth/.

#include "simple_http/core/glaze_support.h"

#if SIMPLE_HTTP_HAS_GLAZE

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "simple_http/auth/detail/json.h"
#include "simple_http/auth/detail/jwt_types.h"
#include "simple_http/auth/detail/numeric_date.h"
#include "simple_http/core/json_escape.h"

namespace simple_http {
namespace jwt_detail {

struct Header {
    std::string alg;
    std::string typ;
    std::string kid;
    std::optional<std::vector<std::string>> crit;
};

struct Payload {
    std::string sub;
    std::string scope; // space-separated OAuth scope string
    std::vector<std::string> roles;
    std::string iss;
    std::optional<std::variant<std::string, std::vector<std::string>>> aud;
    // NumericDate (RFC 7519 §2) is a JSON number and may be fractional; keep
    // the parsed number and convert to whole seconds when validating/claiming.
    std::optional<double> exp;
    std::optional<double> nbf;
    std::optional<double> iat;
    std::string jti;
};

inline std::vector<std::string> split_space(std::string_view value) {
    std::vector<std::string> out;
    std::size_t pos = 0;
    while (pos < value.size()) {
        while (pos < value.size() && (value[pos] == ' ' || value[pos] == '\t')) {
            ++pos;
        }
        const std::size_t start = pos;
        while (pos < value.size() && value[pos] != ' ' && value[pos] != '\t') {
            ++pos;
        }
        if (pos > start) {
            out.emplace_back(value.substr(start, pos - start));
        }
    }
    return out;
}

inline std::vector<std::string> claim_audiences(const Payload &payload) {
    if (!payload.aud.has_value()) {
        return {};
    }
    if (const auto *single = std::get_if<std::string>(&*payload.aud)) {
        return {*single};
    }
    return std::get<std::vector<std::string>>(*payload.aud);
}

// JSON NumericDate (RFC 7519 §2) is a number and may be fractional. Convert a
// parsed value to whole seconds; ceil keeps integer-`now` comparisons aligned
// with sub-second semantics (a fractional exp stays valid through its second,
// a fractional nbf is not valid until that second completes). Out-of-range
// values saturate so the existing unsigned-difference checks stay overflow-free.
inline bool allowed_algorithm(const JwtConfig &config, std::string_view alg) {
    for (const auto &allowed : config.algorithms) {
        if (allowed == alg) {
            return true;
        }
    }
    return false;
}

inline bool numeric_dates(const Payload &payload, std::int64_t &expires_unix, std::int64_t &not_before_unix,
                          std::int64_t &issued_at_unix) noexcept {
    expires_unix = 0;
    not_before_unix = 0;
    issued_at_unix = 0;
    if (payload.exp.has_value() && !numeric_date_to_seconds(*payload.exp, expires_unix)) {
        return false;
    }
    if (payload.nbf.has_value() && !numeric_date_to_seconds(*payload.nbf, not_before_unix)) {
        return false;
    }
    if (payload.iat.has_value() && !numeric_date_to_seconds(*payload.iat, issued_at_unix)) {
        return false;
    }
    return true;
}

inline JwtClaims make_claims(const Payload &payload, std::string_view raw_payload_json, std::int64_t expires_unix,
                             std::int64_t not_before_unix, std::int64_t issued_at_unix) {
    const auto audiences = claim_audiences(payload);
    JwtClaims verified;
    verified.subject = payload.sub;
    verified.issuer = payload.iss;
    verified.audience = audiences.empty() ? std::string{} : audiences.front();
    verified.audiences = audiences;
    verified.scopes = split_space(payload.scope);
    verified.roles = payload.roles;
    verified.expires_unix = expires_unix;
    verified.not_before_unix = not_before_unix;
    verified.issued_at_unix = issued_at_unix;
    verified.jti = payload.jti;
    verified.raw_payload_json = std::string{raw_payload_json};
    return verified;
}

// Rebuilds JwtClaims from a payload JSON that was already signature- and
// claim-verified (for example one persisted in an OIDC session). The input
// must never be an unverified token payload.
inline std::optional<JwtClaims> claims_from_verified_payload_json(std::string_view payload_json) {
    constexpr detail::StrictJwtJsonOpts opts{};
    Payload payload{};
    if (glz::read<opts>(payload, payload_json)) {
        return std::nullopt;
    }
    std::int64_t expires_unix = 0;
    std::int64_t not_before_unix = 0;
    std::int64_t issued_at_unix = 0;
    if (!numeric_dates(payload, expires_unix, not_before_unix, issued_at_unix)) {
        return std::nullopt;
    }
    return make_claims(payload, payload_json, expires_unix, not_before_unix, issued_at_unix);
}

inline bool has_scope(const JwtClaims &identity, std::string_view scope) {
    for (const auto &candidate : identity.scopes) {
        if (candidate == scope) {
            return true;
        }
    }
    return false;
}

inline bool has_role(const JwtClaims &identity, std::string_view role) {
    for (const auto &candidate : identity.roles) {
        if (candidate == role) {
            return true;
        }
    }
    return false;
}

// Splits a compact JWS into its three base64url segments. Returns false for
// anything other than exactly two dots with all three parts non-empty.
struct Parts {
    std::string_view header;
    std::string_view payload;
    std::string_view signature;
    std::size_t signing_end{0}; // offset of the second dot
};

inline bool split_parts(std::string_view token, Parts &parts) {
    const std::size_t first = token.find('.');
    if (first == std::string_view::npos) {
        return false;
    }
    const std::size_t second = token.find('.', first + 1);
    if (second == std::string_view::npos || token.find('.', second + 1) != std::string_view::npos) {
        return false;
    }
    parts.header = token.substr(0, first);
    parts.payload = token.substr(first + 1, second - first - 1);
    parts.signature = token.substr(second + 1);
    parts.signing_end = second;
    return !parts.header.empty() && !parts.payload.empty() && !parts.signature.empty();
}

inline void append_json_string(std::string &out, std::string_view value) {
    out.push_back('"');
    simple_http::detail::json_escape_into(out, value);
    out.push_back('"');
}

} // namespace jwt_detail
} // namespace simple_http

#endif // SIMPLE_HTTP_HAS_GLAZE

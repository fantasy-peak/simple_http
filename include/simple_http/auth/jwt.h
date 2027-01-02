#pragma once

// JWT verification and issuance primitives for the coroutine-native backend.
//
// Verification covers the Go framework / golang-jwt common algorithm set:
// HS256/384/512, RS256/384/512, PS256/384/512, ES256/384/512 and EdDSA
// (Ed25519/Ed448). Keys come from a static secret/public key, a key list,
// a static JWKS document, an explicit `kid` resolver, or a JWKS URL with lazy
// refresh (TTL + unknown-kid refresh with a cooldown; refresh uses
// `jwks_fetcher`, e.g. make_jwks_fetcher() in auth/jwks_fetch.h).
//
// Issuance is provided by JwtSigner / sign_jwt() for the same algorithm set
// with PEM private keys or HMAC secrets.
//
// HTTP token extraction, Skip/ErrorHandler hooks and scope/role middleware
// live in middleware/auth/jwt.h; this header is the transport-independent
// verifier/signer shared with OAuth2/OIDC and direct callers.
//
// Failures are std::error_code values from the "simple_http.jwt" category; the
// verifier never throws.
//
// Gated on glaze (core/glaze_support.h): the header/payload parser uses glaze
// reflection.

#include "simple_http/core/glaze_support.h"

#if SIMPLE_HTTP_HAS_GLAZE

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <boost/corosio/io_context.hpp>

#include "simple_http/auth/detail/jwt_crypto.h"
#include "simple_http/auth/detail/jwt_payload.h"
#include "simple_http/auth/detail/jwt_types.h"
#include "simple_http/auth/detail/remote_jwks.h"
#include "simple_http/auth/jwks.h"
#include "simple_http/core/async_types.h"
#include "simple_http/core/base64.h"
#include "simple_http/core/http_date.h"

namespace simple_http {

class JwtVerifier {
  public:
    explicit JwtVerifier(JwtConfig config) : m_config(std::move(config)) {
        if (!m_config.jwks_json.empty()) {
            m_mode = KeyMode::StaticJwks;
            if (auto parsed = Jwks::parse(m_config.jwks_json)) {
                m_static_jwks = std::make_shared<Jwks>(std::move(*parsed));
            } else {
                m_static_jwks = std::make_shared<Jwks>(); // reject with key_unavailable
            }
        } else if (!m_config.jwks_url.empty()) {
            m_mode = KeyMode::RemoteJwks;
            m_remote =
                std::make_shared<jwt_detail::RemoteJwks>(m_config.jwks_url, m_config.jwks_max_bytes, m_config.jwks_ttl,
                                                         m_config.jwks_refresh_interval, m_config.jwks_fetcher);
        } else if (m_config.key_resolver) {
            m_mode = KeyMode::Resolver;
        } else if (!m_config.keys.empty()) {
            m_mode = KeyMode::Keys;
            for (const auto &key : m_config.keys) {
                auto loaded = jwt_detail::load_jwt_key(key);
                if (loaded.public_key || !loaded.secret.empty()) {
                    m_loaded_keys.push_back(std::move(loaded));
                }
            }
        } else {
            m_mode = KeyMode::Legacy;
            if (!m_config.public_key_pem.empty()) {
                m_public_key = jwt_detail::load_public_key(m_config.public_key_pem);
                m_public_key_crv = jwt_detail::key_curve_label(m_public_key.get());
            }
        }
    }

    [[nodiscard]] const JwtConfig &config() const noexcept { return m_config; }

    // Verifies a compact JWS using the currently loaded keys. `now` is Unix
    // seconds; callers that need a deterministic clock (tests) pass it
    // explicitly. For a remote JWKS configuration this does not fetch; use
    // verify_async() (or the jwt() middleware) to trigger a refresh.
    [[nodiscard]] Result<JwtClaims> verify(std::string_view token, std::int64_t now) const {
        return verify_impl(token, now, m_remote ? m_remote->snapshot() : nullptr);
    }

    // Async variant: refreshes a remote JWKS when the cache is empty/stale or
    // the token names an unknown kid, then verifies. Must be awaited on
    // `context`'s executor (Model A); for a server request that is the
    // connection executor from `req.io_context()`. Remote JWKS refresh uses
    // the configured jwks_fetcher on that executor (local/static
    // configurations never touch it).
    capy::task<Result<JwtClaims>> verify_async(corosio::io_context &context, std::string_view token,
                                               std::int64_t now) const {
        if (m_mode != KeyMode::RemoteJwks) {
            co_return verify_impl(token, now, nullptr);
        }
        auto [ec, snapshot] = co_await m_remote->ensure(context, now, /*force=*/false);
        if (ec) {
            co_return Result<JwtClaims>{make_error_code(JwtErrc::key_unavailable), JwtClaims{}};
        }
        auto first = verify_impl(token, now, snapshot);
        if (std::get<0>(first) != make_error_code(JwtErrc::unknown_key)) {
            co_return first;
        }
        auto [refresh_ec, refreshed] = co_await m_remote->ensure(context, now, /*force=*/true);
        if (refresh_ec || !refreshed) {
            co_return first;
        }
        co_return verify_impl(token, now, refreshed);
    }

  private:
    enum class KeyMode { Legacy, Keys, StaticJwks, RemoteJwks, Resolver };

    [[nodiscard]] const jwt_detail::LoadedKey *select_loaded_key(std::string_view kid, std::string_view alg) const {
        const jwt_detail::LoadedKey *candidate = nullptr;
        for (const auto &key : m_loaded_keys) {
            if (!kid.empty()) {
                if (key.kid == kid) {
                    return &key;
                }
                continue;
            }
            if (!jwt_detail::loaded_key_matches_alg(key, alg)) {
                continue;
            }
            if (candidate) {
                return nullptr; // ambiguous: no kid and more than one candidate
            }
            candidate = &key;
        }
        return candidate;
    }

    [[nodiscard]] Result<JwtClaims> verify_impl(std::string_view token, std::int64_t now,
                                                const std::shared_ptr<const Jwks> &remote_jwks) const {
        const auto reject = [](JwtErrc err) { return Result<JwtClaims>{make_error_code(err), JwtClaims{}}; };

        jwt_detail::Parts parts;
        if (!jwt_detail::split_parts(token, parts)) {
            return reject(JwtErrc::malformed);
        }

        // Strict decoding: a token with trailing junk must not verify as the
        // same compact JWS another implementation would reject.
        const auto header_json = base64_url_decode_strict(parts.header);
        const auto payload_json = base64_url_decode_strict(parts.payload);
        const auto signature = base64_url_decode_strict(parts.signature);
        if (!header_json || !payload_json || !signature || header_json->empty() || payload_json->empty()) {
            return reject(JwtErrc::malformed);
        }

        // Real tokens carry claims this verifier does not need (`jti`, `azp`,
        // `nonce`, ...) and headers such as `cty`/`x5c`. Rejecting unknown keys
        // would reject valid tokens; every key that matters is checked below.
        constexpr detail::StrictJwtJsonOpts jwt_opts{};
        jwt_detail::Header header{};
        jwt_detail::Payload payload{};
        if (glz::read<jwt_opts>(header, *header_json)) {
            return reject(JwtErrc::malformed);
        }
        if (header.crit.has_value()) {
            return reject(JwtErrc::malformed);
        }
        if (glz::read<jwt_opts>(payload, *payload_json)) {
            return reject(JwtErrc::malformed);
        }

        if (header.alg == "none" || !jwt_detail::allowed_algorithm(m_config, header.alg) ||
            !jwt_detail::supported_algorithm(header.alg)) {
            return reject(JwtErrc::disallowed_algorithm);
        }

        std::string secret;
        EVP_PKEY *verification_key = nullptr;
        std::string crv;
        std::shared_ptr<EVP_PKEY> dynamic_key;
        switch (m_mode) {
        case KeyMode::StaticJwks:
        case KeyMode::RemoteJwks: {
            const std::shared_ptr<const Jwks> &jwks = m_mode == KeyMode::StaticJwks ? m_static_jwks : remote_jwks;
            if (!jwks || jwks->empty()) {
                return reject(JwtErrc::key_unavailable);
            }
            const JwkKey *key = jwks->find(header.kid, header.alg);
            if (!key) {
                return reject(JwtErrc::unknown_key);
            }
            secret = key->secret;
            verification_key = key->public_key.get();
            crv = key->crv;
            break;
        }
        case KeyMode::Resolver: {
            auto resolved = m_config.key_resolver(header.kid, header.alg);
            if (!resolved) {
                return reject(JwtErrc::unknown_key);
            }
            auto loaded = jwt_detail::load_jwt_key(*resolved);
            secret = loaded.secret;
            dynamic_key = loaded.public_key;
            verification_key = dynamic_key.get();
            crv = loaded.crv;
            break;
        }
        case KeyMode::Keys: {
            const auto *key = select_loaded_key(header.kid, header.alg);
            if (!key) {
                return reject(JwtErrc::unknown_key);
            }
            secret = key->secret;
            verification_key = key->public_key.get();
            crv = key->crv;
            break;
        }
        case KeyMode::Legacy:
            if (jwt_detail::hmac_algorithm(header.alg)) {
                secret = m_config.secret;
            } else {
                verification_key = m_public_key.get();
                crv = m_public_key_crv;
            }
            break;
        }

        if (!jwt_detail::verify_signature(secret, verification_key, crv, header.alg, token.substr(0, parts.signing_end),
                                          *signature)) {
            return reject(JwtErrc::invalid_signature);
        }

        std::int64_t expires_unix = 0;
        std::int64_t not_before_unix = 0;
        std::int64_t issued_at_unix = 0;
        if (!jwt_detail::numeric_dates(payload, expires_unix, not_before_unix, issued_at_unix)) {
            return reject(JwtErrc::malformed);
        }

        // A negative leeway is meaningless and would wrap to 2^64-1 when cast
        // to unsigned, disabling the time checks entirely. Clamp to zero.
        const std::int64_t leeway_seconds = m_config.leeway.count();
        const std::uint64_t leeway = leeway_seconds > 0 ? static_cast<std::uint64_t>(leeway_seconds) : std::uint64_t{0};
        if (m_config.require_exp && !payload.exp.has_value()) {
            return reject(JwtErrc::missing_exp);
        }
        // Differences, not sums: `exp`/`nbf` are attacker-controlled, and
        // `exp + leeway` can overflow. Unsigned subtraction of the two values
        // yields the correct positive distance even at the int64 extremes.
        if (payload.exp.has_value() && now >= expires_unix) {
            const auto elapsed = static_cast<std::uint64_t>(now) - static_cast<std::uint64_t>(expires_unix);
            // RFC 7519 §4.1.4: current time must be before exp. With no
            // leeway even now == exp is expired.
            if ((leeway == 0 && elapsed == 0) || elapsed > leeway) {
                return reject(JwtErrc::expired);
            }
        }
        if (payload.nbf.has_value() && not_before_unix > now) {
            const auto early = static_cast<std::uint64_t>(not_before_unix) - static_cast<std::uint64_t>(now);
            if (early > leeway) {
                return reject(JwtErrc::not_yet_valid);
            }
        }
        if (!m_config.issuer.empty() || !m_config.issuers.empty()) {
            bool issuer_ok = !m_config.issuer.empty() && payload.iss == m_config.issuer;
            for (const auto &allowed : m_config.issuers) {
                issuer_ok = issuer_ok || payload.iss == allowed;
            }
            if (!issuer_ok) {
                return reject(JwtErrc::issuer_mismatch);
            }
        }
        const auto token_audiences = jwt_detail::claim_audiences(payload);
        if (!m_config.audience.empty() || !m_config.audiences.empty()) {
            bool audience_ok = false;
            for (const auto &candidate : token_audiences) {
                if (!m_config.audience.empty() && candidate == m_config.audience) {
                    audience_ok = true;
                }
                for (const auto &allowed : m_config.audiences) {
                    audience_ok = audience_ok || candidate == allowed;
                }
            }
            if (!audience_ok) {
                return reject(JwtErrc::audience_mismatch);
            }
        }

        JwtClaims verified =
            jwt_detail::make_claims(payload, *payload_json, expires_unix, not_before_unix, issued_at_unix);
        return Result<JwtClaims>{Error{}, std::move(verified)};
    }

    JwtConfig m_config;
    KeyMode m_mode{KeyMode::Legacy};
    jwt_detail::SharedKey m_public_key;
    std::string m_public_key_crv;
    std::vector<jwt_detail::LoadedKey> m_loaded_keys;
    std::shared_ptr<Jwks> m_static_jwks;
    std::shared_ptr<jwt_detail::RemoteJwks> m_remote;
};

// One-shot convenience wrapper: builds a verifier for this call. Middleware
// constructs the verifier once instead, so per-request PEM parsing is avoided.
inline Result<JwtClaims> verify_jwt(std::string_view token, const JwtConfig &config, std::int64_t now = now_unix()) {
    const JwtVerifier verifier(config);
    return verifier.verify(token, now);
}

// Builds the JWT payload JSON object from claims. Empty optional-ish fields
// (zero timestamps, empty vectors/strings) are omitted; audiences is emitted
// as an array when present, otherwise `audience` as a string.
inline std::string jwt_claims_to_json(const JwtClaims &claims) {
    std::string out{"{"};
    bool first = true;
    const auto separator = [&]() {
        if (!first) {
            out.push_back(',');
        }
        first = false;
    };
    const auto add_string = [&](std::string_view name, std::string_view value) {
        if (value.empty()) {
            return;
        }
        separator();
        jwt_detail::append_json_string(out, name);
        out.push_back(':');
        jwt_detail::append_json_string(out, value);
    };
    const auto add_int = [&](std::string_view name, std::int64_t value) {
        if (value <= 0) {
            return;
        }
        separator();
        jwt_detail::append_json_string(out, name);
        out.push_back(':');
        out += std::to_string(value);
    };
    add_string("iss", claims.issuer);
    add_string("sub", claims.subject);
    if (!claims.audiences.empty()) {
        separator();
        out += "\"aud\":[";
        bool first_aud = true;
        for (const auto &aud : claims.audiences) {
            if (!first_aud) {
                out.push_back(',');
            }
            first_aud = false;
            jwt_detail::append_json_string(out, aud);
        }
        out.push_back(']');
    } else if (!claims.audience.empty()) {
        add_string("aud", claims.audience);
    }
    add_int("exp", claims.expires_unix);
    add_int("nbf", claims.not_before_unix);
    add_int("iat", claims.issued_at_unix);
    add_string("jti", claims.jti);
    if (!claims.scopes.empty()) {
        std::string scope;
        for (const auto &item : claims.scopes) {
            if (!scope.empty()) {
                scope.push_back(' ');
            }
            scope += item;
        }
        add_string("scope", scope);
    }
    if (!claims.roles.empty()) {
        separator();
        out += "\"roles\":[";
        bool first_role = true;
        for (const auto &role : claims.roles) {
            if (!first_role) {
                out.push_back(',');
            }
            first_role = false;
            jwt_detail::append_json_string(out, role);
        }
        out.push_back(']');
    }
    out.push_back('}');
    return out;
}

// Signs a JWT with the configured algorithm/key. The key is loaded once, so
// reuse the signer when issuing many tokens.
class JwtSigner {
  public:
    explicit JwtSigner(JwtSignOptions options) : m_options(std::move(options)) {
        if (!jwt_detail::supported_algorithm(m_options.alg)) {
            m_error = make_error_code(JwtErrc::signing_failed);
            return;
        }
        if (jwt_detail::hmac_algorithm(m_options.alg)) {
            if (m_options.secret.empty()) {
                m_error = make_error_code(JwtErrc::signing_failed);
                return;
            }
        } else {
            if (m_options.private_key_pem.empty()) {
                m_error = make_error_code(JwtErrc::signing_failed);
                return;
            }
            m_private_key = jwt_detail::load_private_key(m_options.private_key_pem);
            m_crv = jwt_detail::key_curve_label(m_private_key.get());
            if (!jwt_detail::key_matches_alg(m_private_key.get(), m_crv, m_options.alg)) {
                m_private_key.reset();
                m_error = make_error_code(JwtErrc::signing_failed);
                return;
            }
        }
        std::string header{"{\"alg\":"};
        jwt_detail::append_json_string(header, m_options.alg);
        if (!m_options.typ.empty()) {
            header += ",\"typ\":";
            jwt_detail::append_json_string(header, m_options.typ);
        }
        if (!m_options.kid.empty()) {
            header += ",\"kid\":";
            jwt_detail::append_json_string(header, m_options.kid);
        }
        header.push_back('}');
        m_encoded_header = base64_url_encode(header);
        m_encoded_header.push_back('.');
    }

    [[nodiscard]] Result<std::string> sign(std::string_view payload_json) const {
        if (m_error) {
            return Result<std::string>{m_error, {}};
        }
        if (payload_json.empty()) {
            return Result<std::string>{make_error_code(JwtErrc::signing_failed), {}};
        }
        const std::string signing_input = m_encoded_header + base64_url_encode(payload_json);
        std::string signature;
        if (!jwt_detail::sign_bytes(m_options.secret, m_private_key.get(), m_crv, m_options.alg, signing_input,
                                    signature)) {
            return Result<std::string>{make_error_code(JwtErrc::signing_failed), {}};
        }
        std::string token = signing_input;
        token.push_back('.');
        token += base64_url_encode(signature);
        return Result<std::string>{Error{}, std::move(token)};
    }

    [[nodiscard]] Result<std::string> sign(const JwtClaims &claims) const { return sign(jwt_claims_to_json(claims)); }

    [[nodiscard]] const JwtSignOptions &options() const noexcept { return m_options; }

  private:
    JwtSignOptions m_options;
    jwt_detail::SharedKey m_private_key;
    std::string m_crv;
    std::string m_encoded_header;
    Error m_error;
};

inline Result<std::string> sign_jwt(std::string_view payload_json, const JwtSignOptions &options) {
    const JwtSigner signer(options);
    return signer.sign(payload_json);
}

inline Result<std::string> sign_jwt(const JwtClaims &claims, const JwtSignOptions &options) {
    const JwtSigner signer(options);
    return signer.sign(claims);
}

} // namespace simple_http

#endif // SIMPLE_HTTP_HAS_GLAZE

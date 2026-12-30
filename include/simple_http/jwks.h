#pragma once

// JSON Web Key Set (RFC 7517) support for the coroutine-native JWT verifier.
//
// A JWKS document is parsed once (at middleware construction, or after an
// explicit refresh) and keys are selected by the token's `kid` plus algorithm.
// Supported key types / curves:
//
//   * RSA  -- kty:"RSA", n, e (RS256/384/512 and PS256/384/512)
//   * EC   -- kty:"EC", crv:"P-256" / "P-384" / "P-521", x, y
//   * OKP  -- kty:"OKP", crv:"Ed25519" / "Ed448", x (EdDSA)
//   * oct  -- kty:"oct", k (an HS256/384/512 shared secret)
//
// Keys marked `"use":"enc"` or without a `"verify"` key_ops entry are skipped.
//
// There is no fetching here: remote JWKS refresh is layered on top by the JWT
// middleware (`JwtConfig::jwks_url` + `jwks_fetcher` in middleware/jwt.h), with
// async_fetch_jwks_json in jwks_fetch.h supplying the HTTP fetch.
//
// Gated on glaze (core/glaze_support.h): the document parser uses glaze
// reflection, so a translation unit without glaze on its include path does not
// see this header.

#include "simple_http/core/glaze_support.h"

#if SIMPLE_HTTP_HAS_GLAZE

#include <array>
#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <openssl/bn.h>
#include <openssl/core_names.h>
#include <openssl/evp.h>
#include <openssl/param_build.h>

#include "simple_http/core/base64.h"

namespace simple_http {

// The wire shape of a JWKS document. Members this verifier does not consume
// (`x5c`, ...) are ignored by the parser below.
struct JwkDocument {
    struct Key {
        std::string kty;
        std::string kid;
        std::string alg;
        std::string use;
        std::optional<std::vector<std::string>> key_ops;
        std::string n;
        std::string e;
        std::string crv;
        std::string x;
        std::string y;
        std::string k;
    };
    std::vector<Key> keys;
};

// A key ready for signature verification. Exactly one of public_key / secret
// is set; `alg` empty means "usable for any algorithm matching this key type".
struct JwkKey {
    std::string kty;
    std::string kid;
    std::string alg;
    std::string crv;                      // normalized curve name for EC / OKP
    std::shared_ptr<EVP_PKEY> public_key; // RSA / EC / OKP
    std::string secret;                   // oct
};

namespace detail {

// JWT/JWKS allow unknown extension members, but the JSON document itself must
// end after the object; reject trailing garbage that another parser would see.
// JSON `null` for an optional string/array member is treated as absent (Go's
// encoding/json behavior); fields that are actually required are validated
// after parsing by the callers.
struct StrictJwtJsonOpts : glz::opts {
    bool validate_trailing_whitespace = true;
    bool skip_null_members_on_read = true;
    // `Jwks::parse(std::string_view)` must not assume data()[size()] is NUL.
    constexpr StrictJwtJsonOpts() : glz::opts{.null_terminated = false, .error_on_unknown_keys = false} {}
};

} // namespace detail

namespace jwks_detail {

// OpenSSL's canonical curve name ("prime256v1", "secp384r1", "secp521r1"), or
// empty when the key is not an EC key.
inline std::string ec_group_name(EVP_PKEY *key) {
    if (key == nullptr || EVP_PKEY_is_a(key, "EC") != 1) {
        return {};
    }
    std::array<char, 64> group{};
    std::size_t group_len = 0;
    if (EVP_PKEY_get_utf8_string_param(key, OSSL_PKEY_PARAM_GROUP_NAME, group.data(), group.size(), &group_len) != 1) {
        return {};
    }
    return std::string{group.data(), group_len};
}

inline std::string_view ec_group_for_jwk(std::string_view crv) {
    if (crv == "P-256" || crv == "prime256v1") {
        return "prime256v1";
    }
    if (crv == "P-384" || crv == "secp384r1") {
        return "secp384r1";
    }
    if (crv == "P-521" || crv == "secp521r1") {
        return "secp521r1";
    }
    return {};
}

inline std::size_t ec_coordinate_bytes(std::string_view group) {
    if (group == "prime256v1") {
        return 32;
    }
    if (group == "secp384r1") {
        return 48;
    }
    if (group == "secp521r1") {
        return 66;
    }
    return 0;
}

inline std::string_view okp_curve(std::string_view crv) {
    if (crv == "Ed25519") {
        return "Ed25519";
    }
    if (crv == "Ed448") {
        return "Ed448";
    }
    return {};
}

} // namespace jwks_detail

class Jwks {
  public:
    Jwks() = default;

    // Parses and imports every usable key. Returns nullopt for malformed JSON
    // or a document with no usable key.
    static std::optional<Jwks> parse(std::string_view json) {
        // An IdP routinely publishes members this verifier does not use;
        // rejecting unknown keys would make the whole document unparseable.
        constexpr detail::StrictJwtJsonOpts jwks_opts{};
        JwkDocument document{};
        if (glz::read<jwks_opts>(document, json)) {
            return std::nullopt;
        }

        Jwks out;
        for (auto &jwk : document.keys) {
            // Honor RFC 7517 key usage metadata when present: encryption keys
            // (or keys restricted to other operations) must not verify JWS.
            if (!jwk.use.empty() && jwk.use != "sig") {
                continue;
            }
            if (jwk.key_ops.has_value()) {
                bool can_verify = false;
                for (const auto &op : *jwk.key_ops) {
                    if (op == "verify") {
                        can_verify = true;
                        break;
                    }
                }
                if (!can_verify) {
                    continue;
                }
            }
            JwkKey key;
            key.kty = jwk.kty;
            key.kid = jwk.kid;
            key.alg = jwk.alg;
            if (jwk.kty == "RSA") {
                key.public_key = make_rsa(jwk.n, jwk.e);
            } else if (jwk.kty == "EC") {
                const auto group = jwks_detail::ec_group_for_jwk(jwk.crv);
                key.public_key = group.empty() ? nullptr : make_ec(group, jwk.x, jwk.y);
                if (key.public_key) {
                    key.crv = std::string{group};
                }
            } else if (jwk.kty == "OKP") {
                const auto crv = jwks_detail::okp_curve(jwk.crv);
                key.public_key = crv.empty() ? nullptr : make_okp(crv, jwk.x);
                if (key.public_key) {
                    key.crv = std::string{crv};
                }
            } else if (jwk.kty == "oct") {
                if (auto secret = base64_url_decode_strict(jwk.k); secret && !secret->empty()) {
                    key.secret = std::move(*secret);
                }
            }
            if (!key.public_key && key.secret.empty()) {
                continue; // unusable key type or import failure
            }
            out.m_keys.push_back(std::move(key));
        }
        if (out.m_keys.empty()) {
            return std::nullopt;
        }
        return std::optional<Jwks>(std::move(out));
    }

    // Selects a key for a token. A non-empty kid must match exactly; an empty
    // kid is only accepted when exactly one key can speak `alg`. A key with an
    // explicit `alg` must match the token's algorithm, and the key type/curve
    // must match the algorithm family.
    const JwkKey *find(std::string_view kid, std::string_view alg) const {
        const auto compatible = [alg](const JwkKey &key) {
            if (!key.alg.empty() && key.alg != alg) {
                return false;
            }
            if (alg == "HS256" || alg == "HS384" || alg == "HS512") {
                return !key.secret.empty();
            }
            if (alg == "RS256" || alg == "RS384" || alg == "RS512" || alg == "PS256" || alg == "PS384" ||
                alg == "PS512") {
                return key.kty == "RSA" && key.public_key != nullptr;
            }
            if (alg == "ES256") {
                return key.kty == "EC" && key.crv == "prime256v1" && key.public_key != nullptr;
            }
            if (alg == "ES384") {
                return key.kty == "EC" && key.crv == "secp384r1" && key.public_key != nullptr;
            }
            if (alg == "ES512") {
                return key.kty == "EC" && key.crv == "secp521r1" && key.public_key != nullptr;
            }
            if (alg == "EdDSA") {
                return key.kty == "OKP" && (key.crv == "Ed25519" || key.crv == "Ed448") && key.public_key != nullptr;
            }
            return false;
        };
        const JwkKey *candidate = nullptr;
        for (const auto &key : m_keys) {
            if (!compatible(key)) {
                continue;
            }
            if (!kid.empty()) {
                if (key.kid == kid) {
                    return &key;
                }
                continue;
            }
            if (candidate) {
                return nullptr; // ambiguous: no kid and more than one candidate
            }
            candidate = &key;
        }
        return candidate;
    }

    [[nodiscard]] bool empty() const noexcept { return m_keys.empty(); }
    [[nodiscard]] std::size_t size() const noexcept { return m_keys.size(); }

  private:
    static std::shared_ptr<EVP_PKEY> make_rsa(std::string_view n, std::string_view e) {
        const auto modulus = base64_url_decode_strict(n);
        const auto exponent = base64_url_decode_strict(e);
        if (!modulus || !exponent || modulus->empty() || exponent->empty()) {
            return nullptr;
        }

        BIGNUM *bn_n = BN_bin2bn(reinterpret_cast<const unsigned char *>(modulus->data()),
                                 static_cast<int>(modulus->size()), nullptr);
        BIGNUM *bn_e = BN_bin2bn(reinterpret_cast<const unsigned char *>(exponent->data()),
                                 static_cast<int>(exponent->size()), nullptr);
        if (!bn_n || !bn_e) {
            BN_free(bn_n);
            BN_free(bn_e);
            return nullptr;
        }
        // Reject weak keys: RSA < 2048 bits, or an even/one exponent.
        if (BN_num_bits(bn_n) < 2048 || !BN_is_odd(bn_e) || BN_cmp(bn_e, BN_value_one()) <= 0) {
            BN_free(bn_n);
            BN_free(bn_e);
            return nullptr;
        }

        OSSL_PARAM_BLD *builder = OSSL_PARAM_BLD_new();
        if (!builder || OSSL_PARAM_BLD_push_BN(builder, OSSL_PKEY_PARAM_RSA_N, bn_n) != 1 ||
            OSSL_PARAM_BLD_push_BN(builder, OSSL_PKEY_PARAM_RSA_E, bn_e) != 1) {
            OSSL_PARAM_BLD_free(builder);
            BN_free(bn_n);
            BN_free(bn_e);
            return nullptr;
        }
        // The builder references the BIGNUMs until to_param copies them, so
        // they must stay alive through that call.
        OSSL_PARAM *params = OSSL_PARAM_BLD_to_param(builder);
        OSSL_PARAM_BLD_free(builder);
        BN_free(bn_n);
        BN_free(bn_e);
        return from_params("RSA", params);
    }

    static std::shared_ptr<EVP_PKEY> make_ec(std::string_view group, std::string_view x, std::string_view y) {
        const std::size_t coordinate = jwks_detail::ec_coordinate_bytes(group);
        if (coordinate == 0) {
            return nullptr;
        }
        const auto xb = base64_url_decode_strict(x);
        const auto yb = base64_url_decode_strict(y);
        if (!xb || !yb || xb->size() != coordinate || yb->size() != coordinate) {
            return nullptr;
        }
        std::string point;
        point.reserve(1 + coordinate * 2);
        point.push_back('\x04'); // uncompressed point
        point += *xb;
        point += *yb;

        OSSL_PARAM_BLD *builder = OSSL_PARAM_BLD_new();
        const std::string group_string{group};
        if (!builder ||
            OSSL_PARAM_BLD_push_utf8_string(builder, OSSL_PKEY_PARAM_GROUP_NAME, group_string.c_str(), 0) != 1 ||
            OSSL_PARAM_BLD_push_octet_string(builder, OSSL_PKEY_PARAM_PUB_KEY, point.data(), point.size()) != 1) {
            OSSL_PARAM_BLD_free(builder);
            return nullptr;
        }
        OSSL_PARAM *params = OSSL_PARAM_BLD_to_param(builder);
        OSSL_PARAM_BLD_free(builder);
        return from_params("EC", params);
    }

    static std::shared_ptr<EVP_PKEY> make_okp(std::string_view crv, std::string_view x) {
        const auto raw = base64_url_decode_strict(x);
        if (!raw) {
            return nullptr;
        }
        const int type = crv == "Ed25519" ? EVP_PKEY_ED25519 : (crv == "Ed448" ? EVP_PKEY_ED448 : 0);
        if (type == 0 || (crv == "Ed25519" && raw->size() != 32) || (crv == "Ed448" && raw->size() != 57)) {
            return nullptr;
        }
        EVP_PKEY *key = EVP_PKEY_new_raw_public_key(type, nullptr, reinterpret_cast<const unsigned char *>(raw->data()),
                                                    raw->size());
        if (!key) {
            return nullptr;
        }
        return std::shared_ptr<EVP_PKEY>(key, EVP_PKEY_free);
    }

    static std::shared_ptr<EVP_PKEY> from_params(const char *type, OSSL_PARAM *params) {
        if (!params) {
            return nullptr;
        }
        EVP_PKEY_CTX *ctx = EVP_PKEY_CTX_new_from_name(nullptr, type, nullptr);
        EVP_PKEY *pkey = nullptr;
        const bool ok =
            ctx && EVP_PKEY_fromdata_init(ctx) == 1 && EVP_PKEY_fromdata(ctx, &pkey, EVP_PKEY_PUBLIC_KEY, params) == 1;
        EVP_PKEY_CTX_free(ctx);
        OSSL_PARAM_free(params);
        if (!ok) {
            EVP_PKEY_free(pkey);
            return nullptr;
        }
        return std::shared_ptr<EVP_PKEY>(pkey, EVP_PKEY_free);
    }

    std::vector<JwkKey> m_keys;
};

} // namespace simple_http

#endif // SIMPLE_HTTP_HAS_GLAZE

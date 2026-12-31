#pragma once

// OpenSSL-backed JWS algorithm/key/signature helpers. Internal to auth/.

#include "simple_http/core/glaze_support.h"

#if SIMPLE_HTTP_HAS_GLAZE

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

#include <openssl/bn.h>
#include <openssl/core_names.h>
#include <openssl/crypto.h>
#include <openssl/ecdsa.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/pem.h>
#include <openssl/rsa.h>
#include <openssl/x509.h>

#include "simple_http/auth/detail/jwt_types.h"
#include "simple_http/auth/jwks.h"
#include "simple_http/core/types.h"

namespace simple_http {
namespace jwt_detail {

inline bool supported_algorithm(std::string_view alg) {
    return alg == "HS256" || alg == "HS384" || alg == "HS512" || alg == "RS256" || alg == "RS384" || alg == "RS512" ||
           alg == "PS256" || alg == "PS384" || alg == "PS512" || alg == "ES256" || alg == "ES384" || alg == "ES512" ||
           alg == "EdDSA";
}

inline bool hmac_algorithm(std::string_view alg) { return alg == "HS256" || alg == "HS384" || alg == "HS512"; }

inline bool rsa_algorithm(std::string_view alg) {
    return alg == "RS256" || alg == "RS384" || alg == "RS512" || alg == "PS256" || alg == "PS384" || alg == "PS512";
}

inline bool pss_algorithm(std::string_view alg) { return alg == "PS256" || alg == "PS384" || alg == "PS512"; }

inline bool ecdsa_algorithm(std::string_view alg) { return alg == "ES256" || alg == "ES384" || alg == "ES512"; }

inline bool eddsa_algorithm(std::string_view alg) { return alg == "EdDSA"; }

inline const EVP_MD *jws_md(std::string_view alg) {
    if (alg.ends_with("256")) {
        return EVP_sha256();
    }
    if (alg.ends_with("384")) {
        return EVP_sha384();
    }
    if (alg.ends_with("512")) {
        return EVP_sha512();
    }
    return nullptr;
}

inline std::size_t ecdsa_component_bytes(std::string_view alg) {
    if (alg == "ES256") {
        return 32;
    }
    if (alg == "ES384") {
        return 48;
    }
    if (alg == "ES512") {
        return 66;
    }
    return 0;
}

inline std::string_view ec_curve_for_alg(std::string_view alg) {
    if (alg == "ES256") {
        return "prime256v1";
    }
    if (alg == "ES384") {
        return "secp384r1";
    }
    if (alg == "ES512") {
        return "secp521r1";
    }
    return {};
}

using SharedKey = std::shared_ptr<EVP_PKEY>;

inline SharedKey load_public_key(const std::string &pem) {
    BIO *bio = BIO_new_mem_buf(pem.data(), static_cast<int>(pem.size()));
    if (!bio) {
        return nullptr;
    }
    EVP_PKEY *key = PEM_read_bio_PUBKEY(bio, nullptr, nullptr, nullptr);
    BIO_free(bio);
    if (!key) {
        // Accept a PEM certificate as Go's tls/x509 key loaders do.
        bio = BIO_new_mem_buf(pem.data(), static_cast<int>(pem.size()));
        if (!bio) {
            return nullptr;
        }
        X509 *cert = PEM_read_bio_X509(bio, nullptr, nullptr, nullptr);
        BIO_free(bio);
        if (cert) {
            key = X509_get_pubkey(cert);
            X509_free(cert);
        }
    }
    return SharedKey(key, EVP_PKEY_free);
}

inline SharedKey load_private_key(const std::string &pem) {
    BIO *bio = BIO_new_mem_buf(pem.data(), static_cast<int>(pem.size()));
    if (!bio) {
        return nullptr;
    }
    EVP_PKEY *key = PEM_read_bio_PrivateKey(bio, nullptr, nullptr, nullptr);
    BIO_free(bio);
    return SharedKey(key, EVP_PKEY_free);
}

inline std::string key_curve_label(EVP_PKEY *key) {
    if (!key) {
        return {};
    }
    if (EVP_PKEY_is_a(key, "ED25519") == 1) {
        return "Ed25519";
    }
    if (EVP_PKEY_is_a(key, "ED448") == 1) {
        return "Ed448";
    }
    return jwks_detail::ec_group_name(key);
}

inline bool key_matches_alg(EVP_PKEY *key, std::string_view crv, std::string_view alg) {
    if (!key) {
        return false;
    }
    if (rsa_algorithm(alg)) {
        return EVP_PKEY_is_a(key, "RSA") == 1;
    }
    if (ecdsa_algorithm(alg)) {
        return crv == ec_curve_for_alg(alg);
    }
    if (eddsa_algorithm(alg)) {
        return crv == "Ed25519" || crv == "Ed448";
    }
    return false;
}

inline bool verify_hmac(std::string_view secret, std::string_view alg, std::string_view input,
                        std::string_view signature) {
    const EVP_MD *md = jws_md(alg);
    if (!md || secret.empty()) {
        return false;
    }
    std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
    unsigned int length = 0;
    if (!HMAC(md, secret.data(), static_cast<int>(secret.size()), reinterpret_cast<const unsigned char *>(input.data()),
              input.size(), digest.data(), &length)) {
        return false;
    }
    return constant_time_equal(std::string_view{reinterpret_cast<const char *>(digest.data()), length}, signature);
}

// JWS ECDSA signatures are the raw fixed-width R || S pair; OpenSSL's EVP
// verifier expects a DER-encoded ECDSA_SIG. Convert in both directions.
inline std::string ecdsa_raw_to_der(std::string_view raw, std::size_t component) {
    if (component == 0 || raw.size() != component * 2) {
        return {};
    }
    BIGNUM *r = BN_bin2bn(reinterpret_cast<const unsigned char *>(raw.data()), static_cast<int>(component), nullptr);
    BIGNUM *s = BN_bin2bn(reinterpret_cast<const unsigned char *>(raw.data() + component), static_cast<int>(component),
                          nullptr);
    if (!r || !s) {
        BN_free(r);
        BN_free(s);
        return {};
    }
    ECDSA_SIG *sig = ECDSA_SIG_new();
    if (!sig) {
        BN_free(r);
        BN_free(s);
        return {};
    }
    if (ECDSA_SIG_set0(sig, r, s) != 1) {
        BN_free(r);
        BN_free(s);
        ECDSA_SIG_free(sig);
        return {};
    }
    unsigned char *der = nullptr;
    const int length = i2d_ECDSA_SIG(sig, &der);
    std::string out;
    if (length > 0) {
        out.assign(reinterpret_cast<const char *>(der), static_cast<std::size_t>(length));
    }
    OPENSSL_free(der);
    ECDSA_SIG_free(sig);
    return out;
}

inline std::string ecdsa_der_to_raw(std::string_view der, std::size_t component) {
    if (component == 0) {
        return {};
    }
    const unsigned char *cursor = reinterpret_cast<const unsigned char *>(der.data());
    ECDSA_SIG *sig = d2i_ECDSA_SIG(nullptr, &cursor, static_cast<long>(der.size()));
    if (!sig) {
        return {};
    }
    const BIGNUM *r = nullptr;
    const BIGNUM *s = nullptr;
    ECDSA_SIG_get0(sig, &r, &s);
    std::string raw(component * 2, '\0');
    const bool ok = BN_bn2binpad(r, reinterpret_cast<unsigned char *>(raw.data()), static_cast<int>(component)) ==
                        static_cast<int>(component) &&
                    BN_bn2binpad(s, reinterpret_cast<unsigned char *>(raw.data() + component),
                                 static_cast<int>(component)) == static_cast<int>(component);
    ECDSA_SIG_free(sig);
    return ok ? raw : std::string{};
}

inline bool verify_evp(EVP_PKEY *key, std::string_view alg, std::string_view input, std::string_view signature) {
    if (!key) {
        return false;
    }
    if (eddsa_algorithm(alg)) {
        EVP_MD_CTX *ctx = EVP_MD_CTX_new();
        if (!ctx) {
            return false;
        }
        const bool ok =
            EVP_DigestVerifyInit(ctx, nullptr, nullptr, nullptr, key) == 1 &&
            EVP_DigestVerify(ctx, reinterpret_cast<const unsigned char *>(signature.data()), signature.size(),
                             reinterpret_cast<const unsigned char *>(input.data()), input.size()) == 1;
        EVP_MD_CTX_free(ctx);
        return ok;
    }
    const EVP_MD *md = jws_md(alg);
    if (!md) {
        return false;
    }
    std::string der;
    std::string_view verified_signature = signature;
    if (ecdsa_algorithm(alg)) {
        der = ecdsa_raw_to_der(signature, ecdsa_component_bytes(alg));
        if (der.empty()) {
            return false;
        }
        verified_signature = der;
    }
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    if (!ctx) {
        return false;
    }
    EVP_PKEY_CTX *pctx = nullptr;
    bool ok = EVP_DigestVerifyInit(ctx, &pctx, md, nullptr, key) == 1;
    if (ok && pss_algorithm(alg)) {
        ok = pctx != nullptr && EVP_PKEY_CTX_set_rsa_padding(pctx, RSA_PKCS1_PSS_PADDING) > 0 &&
             EVP_PKEY_CTX_set_rsa_pss_saltlen(pctx, EVP_MD_get_size(md)) > 0 &&
             EVP_PKEY_CTX_set_rsa_mgf1_md(pctx, md) > 0;
    } else if (ok && rsa_algorithm(alg) && pctx != nullptr) {
        ok = EVP_PKEY_CTX_set_rsa_padding(pctx, RSA_PKCS1_PADDING) > 0;
    }
    if (ok) {
        ok = EVP_DigestVerifyUpdate(ctx, input.data(), input.size()) == 1 &&
             EVP_DigestVerifyFinal(ctx, reinterpret_cast<const unsigned char *>(verified_signature.data()),
                                   verified_signature.size()) == 1;
    }
    EVP_MD_CTX_free(ctx);
    return ok;
}

inline bool verify_signature(std::string_view secret, EVP_PKEY *public_key, std::string_view crv, std::string_view alg,
                             std::string_view input, std::string_view signature) {
    if (hmac_algorithm(alg)) {
        return verify_hmac(secret, alg, input, signature);
    }
    if (!key_matches_alg(public_key, crv, alg)) {
        return false;
    }
    return verify_evp(public_key, alg, input, signature);
}

inline bool sign_bytes(std::string_view secret, EVP_PKEY *private_key, std::string_view crv, std::string_view alg,
                       std::string_view input, std::string &signature) {
    if (hmac_algorithm(alg)) {
        const EVP_MD *md = jws_md(alg);
        if (!md || secret.empty()) {
            return false;
        }
        std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
        unsigned int length = 0;
        if (!HMAC(md, secret.data(), static_cast<int>(secret.size()),
                  reinterpret_cast<const unsigned char *>(input.data()), input.size(), digest.data(), &length)) {
            return false;
        }
        signature.assign(reinterpret_cast<const char *>(digest.data()), length);
        return true;
    }
    if (!key_matches_alg(private_key, crv, alg)) {
        return false;
    }
    if (eddsa_algorithm(alg)) {
        EVP_MD_CTX *ctx = EVP_MD_CTX_new();
        if (!ctx) {
            return false;
        }
        const int max_len = EVP_PKEY_get_size(private_key);
        if (max_len <= 0 || EVP_DigestSignInit(ctx, nullptr, nullptr, nullptr, private_key) != 1) {
            EVP_MD_CTX_free(ctx);
            return false;
        }
        signature.assign(static_cast<std::size_t>(max_len), '\0');
        std::size_t length = signature.size();
        const bool ok = EVP_DigestSign(ctx, reinterpret_cast<unsigned char *>(signature.data()), &length,
                                       reinterpret_cast<const unsigned char *>(input.data()), input.size()) == 1;
        EVP_MD_CTX_free(ctx);
        if (ok) {
            signature.resize(length);
        }
        return ok;
    }
    const EVP_MD *md = jws_md(alg);
    if (!md) {
        return false;
    }
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    if (!ctx) {
        return false;
    }
    EVP_PKEY_CTX *pctx = nullptr;
    bool ok = EVP_DigestSignInit(ctx, &pctx, md, nullptr, private_key) == 1;
    if (ok && pss_algorithm(alg)) {
        ok = pctx != nullptr && EVP_PKEY_CTX_set_rsa_padding(pctx, RSA_PKCS1_PSS_PADDING) > 0 &&
             EVP_PKEY_CTX_set_rsa_pss_saltlen(pctx, EVP_MD_get_size(md)) > 0 &&
             EVP_PKEY_CTX_set_rsa_mgf1_md(pctx, md) > 0;
    } else if (ok && rsa_algorithm(alg) && pctx != nullptr) {
        ok = EVP_PKEY_CTX_set_rsa_padding(pctx, RSA_PKCS1_PADDING) > 0;
    }
    std::string raw;
    if (ok && EVP_DigestSignUpdate(ctx, input.data(), input.size()) == 1) {
        std::size_t length = 0;
        if (EVP_DigestSignFinal(ctx, nullptr, &length) == 1) {
            raw.resize(length);
            if (EVP_DigestSignFinal(ctx, reinterpret_cast<unsigned char *>(raw.data()), &length) == 1) {
                raw.resize(length);
            } else {
                ok = false;
            }
        } else {
            ok = false;
        }
    } else {
        ok = false;
    }
    EVP_MD_CTX_free(ctx);
    if (!ok) {
        return false;
    }
    if (ecdsa_algorithm(alg)) {
        const std::size_t component = ecdsa_component_bytes(alg);
        signature = ecdsa_der_to_raw(raw, component);
        return signature.size() == component * 2;
    }
    signature = std::move(raw);
    return true;
}

struct LoadedKey {
    std::string kid;
    std::string secret;
    SharedKey public_key;
    std::string crv;
};

inline LoadedKey load_jwt_key(const JwtKey &source) {
    LoadedKey out;
    out.kid = source.kid;
    out.secret = source.secret;
    if (!source.public_key_pem.empty()) {
        out.public_key = load_public_key(source.public_key_pem);
        out.crv = key_curve_label(out.public_key.get());
    }
    return out;
}

inline bool loaded_key_matches_alg(const LoadedKey &key, std::string_view alg) {
    if (hmac_algorithm(alg)) {
        return !key.secret.empty();
    }
    return key_matches_alg(key.public_key.get(), key.crv, alg);
}

} // namespace jwt_detail
} // namespace simple_http

#endif // SIMPLE_HTTP_HAS_GLAZE

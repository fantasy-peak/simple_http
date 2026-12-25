#pragma once

// Process-wide OpenSSL initialization. OpenSSL 3 lazily loads providers and
// populates its property/DRBG tables on the first RAND/TLS call; doing that
// concurrently from several worker or client threads can race inside
// libcrypto. Run the one-time initialization (including a RAND warm-up) under
// std::call_once before any thread uses OpenSSL.

#include <mutex>

#include <openssl/crypto.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>

namespace simple_http::detail {

inline void ensure_openssl_initialized() noexcept {
    static std::once_flag once;
    std::call_once(once, [] {
        (void)OPENSSL_init_ssl(0, nullptr);
        (void)OPENSSL_init_crypto(OPENSSL_INIT_LOAD_CRYPTO_STRINGS | OPENSSL_INIT_LOAD_SSL_STRINGS, nullptr);
        unsigned char warmup = 0;
        (void)RAND_bytes(&warmup, 1);
    });
}

} // namespace simple_http::detail

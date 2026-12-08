#pragma once

// The SSL_CTX a QUIC listener needs, without Asio: raw SSL_CTX in an RAII
// wrapper, plus the ALPN and early-data policy HTTP/3 requires.

#include <openssl/ssl.h>

#include <array>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "simple_http/core/logging.h"
#include "simple_http/core/types.h"
#include "simple_http/quic/ngtcp2_crypto.h"

namespace simple_http::quic {

constexpr SSL_TICKET_RETURN ticket_return_code(SSL_TICKET_STATUS status, bool appdata_compatible) noexcept {
    if (status == SSL_TICKET_EMPTY || status == SSL_TICKET_NO_DECRYPT || !appdata_compatible) {
        return SSL_TICKET_RETURN_IGNORE_RENEW;
    }
    return status == SSL_TICKET_SUCCESS_RENEW ? SSL_TICKET_RETURN_USE_RENEW : SSL_TICKET_RETURN_USE;
}

inline constexpr std::string_view kHttp3Alpn = "h3";
inline constexpr std::array<unsigned char, 3> kHttp3AlpnWire{0x02, 'h', '3'};

struct QuicTlsConfig {
    std::string certificate_chain_file;
    std::string private_key_file;
    bool mutual{false};
    std::optional<std::string> ca_file;
    std::function<void(SSL_CTX *)> setup;
};

struct QuicEarlyDataConfig {
    bool enabled{false};
    std::string ticket_appdata;
    std::function<bool(std::string_view)> validate_ticket_appdata;
};

class QuicTlsContext {
  public:
    QuicTlsContext(QuicTlsConfig cfg, QuicEarlyDataConfig early = {})
        : m_ctx(nullptr, &SSL_CTX_free), m_early(std::move(early)) {
        ensure_openssl_initialized();
        m_ctx.reset(SSL_CTX_new(TLS_server_method()));
        if (!m_ctx) {
            throw std::runtime_error("QUIC SSL_CTX_new failed");
        }
        (void)SSL_CTX_set_min_proto_version(m_ctx.get(), TLS1_3_VERSION);
        (void)SSL_CTX_set_options(m_ctx.get(), SSL_OP_NO_COMPRESSION);
        configure(cfg);
        configure_early_data();
    }

    QuicTlsContext(const QuicTlsContext &) = delete;
    QuicTlsContext &operator=(const QuicTlsContext &) = delete;

    [[nodiscard]] SSL_CTX *native_handle() const noexcept { return m_ctx.get(); }

  private:
    static void ensure_openssl_initialized() {
        static std::once_flag once;
        std::call_once(once, [] { (void)OPENSSL_init_ssl(0, nullptr); });
    }

    static bool is_regular_file(const std::filesystem::path &path) {
        std::error_code error;
        return std::filesystem::is_regular_file(path, error) && !error;
    }

    static void require(bool condition, const char *message) {
        if (!condition) {
            throw std::runtime_error(message);
        }
    }

    void configure(const QuicTlsConfig &cfg) {
        if (!is_regular_file(cfg.certificate_chain_file)) {
            throw std::runtime_error("QUIC TLS certificate not found: " + cfg.certificate_chain_file);
        }
        if (!is_regular_file(cfg.private_key_file)) {
            throw std::runtime_error("QUIC TLS private key not found: " + cfg.private_key_file);
        }

        if (cfg.setup) {
            cfg.setup(m_ctx.get());
        }
        if (cfg.mutual) {
            SSL_CTX_set_verify(m_ctx.get(), SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT, nullptr);
            if (cfg.ca_file.has_value()) {
                require(SSL_CTX_load_verify_locations(m_ctx.get(), cfg.ca_file->c_str(), nullptr) == 1,
                        "QUIC SSL_CTX_load_verify_locations failed");
            } else {
                require(SSL_CTX_set_default_verify_paths(m_ctx.get()) == 1,
                        "QUIC SSL_CTX_set_default_verify_paths failed");
            }
        }

        require(SSL_CTX_use_certificate_chain_file(m_ctx.get(), cfg.certificate_chain_file.c_str()) == 1,
                "QUIC use_certificate_chain_file failed");
        require(SSL_CTX_use_PrivateKey_file(m_ctx.get(), cfg.private_key_file.c_str(), SSL_FILETYPE_PEM) == 1,
                "QUIC use_private_key_file failed");

        SSL_CTX_set_alpn_select_cb(m_ctx.get(), &QuicTlsContext::select_alpn, nullptr);
        SSL_CTX_set_client_hello_cb(m_ctx.get(), &QuicTlsContext::on_client_hello, nullptr);
    }

    void configure_early_data() {
        if (!m_early.enabled || m_early.ticket_appdata.empty()) {
            return;
        }
        SSL_CTX *ctx = m_ctx.get();
        static constexpr unsigned char kSessionIdContext[] = "simple_http h3";
        require(SSL_CTX_set_session_id_context(ctx, kSessionIdContext, sizeof(kSessionIdContext) - 1) == 1,
                "QUIC SSL_CTX_set_session_id_context failed");
        const auto max_early = std::numeric_limits<std::uint32_t>::max();
        require(SSL_CTX_set_max_early_data(ctx, max_early) == 1, "QUIC could not enable TLS early data");
        require(SSL_CTX_set_recv_max_early_data(ctx, max_early) == 1, "QUIC could not enable TLS early data");
        (void)SSL_CTX_set_options(ctx, SSL_OP_NO_ANTI_REPLAY);
        require(SSL_CTX_set_session_ticket_cb(ctx, &QuicTlsContext::generate_ticket, &QuicTlsContext::decrypt_ticket,
                                              this) == 1,
                "QUIC SSL_CTX_set_session_ticket_cb failed");
    }

    static int generate_ticket(SSL *ssl, void *arg) {
        auto *self = static_cast<QuicTlsContext *>(arg);
        SSL_SESSION *session = SSL_get0_session(ssl);
        if (session == nullptr) {
            return 0;
        }
        return SSL_SESSION_set1_ticket_appdata(session, self->m_early.ticket_appdata.data(),
                                               self->m_early.ticket_appdata.size())
                   ? 1
                   : 0;
    }

    static SSL_TICKET_RETURN decrypt_ticket(SSL *, SSL_SESSION *session, const unsigned char *, size_t,
                                            SSL_TICKET_STATUS status, void *arg) {
        auto *self = static_cast<QuicTlsContext *>(arg);
        if (status == SSL_TICKET_EMPTY || status == SSL_TICKET_NO_DECRYPT) {
            return ticket_return_code(status, false);
        }
        void *data = nullptr;
        size_t len = 0;
        const bool present = SSL_SESSION_get0_ticket_appdata(session, &data, &len) == 1 && data != nullptr;
        const bool compatible =
            present && self->m_early.validate_ticket_appdata &&
            self->m_early.validate_ticket_appdata(std::string_view{static_cast<const char *>(data), len});
        return ticket_return_code(status, compatible);
    }

    static int select_alpn(SSL *, const unsigned char **out, unsigned char *outlen, const unsigned char *in,
                           unsigned int inlen, void *) {
        if (SSL_select_next_proto(const_cast<unsigned char **>(out), outlen, kHttp3AlpnWire.data(),
                                  static_cast<unsigned int>(kHttp3AlpnWire.size()), in,
                                  inlen) != OPENSSL_NPN_NEGOTIATED) {
            return SSL_TLSEXT_ERR_ALERT_FATAL;
        }
        return SSL_TLSEXT_ERR_OK;
    }

    static constexpr unsigned int kTransportParamsExtension = 0x39;

    static int on_client_hello(SSL *ssl, int *, void *) {
        auto *ref = static_cast<ngtcp2_crypto_conn_ref *>(SSL_get_app_data(ssl));
        if (ref == nullptr || ref->get_conn == nullptr) {
            return SSL_CLIENT_HELLO_SUCCESS;
        }
        const unsigned char *data = nullptr;
        size_t len = 0;
        const bool present = SSL_client_hello_get0_ext(ssl, kTransportParamsExtension, &data, &len) == 1;
        static_cast<ConnectionCryptoBase *>(ref->user_data)->on_client_hello_tp(present);
        return SSL_CLIENT_HELLO_SUCCESS;
    }

    std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)> m_ctx;
    QuicEarlyDataConfig m_early;
};

} // namespace simple_http::quic

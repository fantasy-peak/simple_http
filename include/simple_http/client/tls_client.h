#pragma once

// Client-side TLS for the outbound HTTP client: the ssl::context builder and
// the client handshake.
//
// The byte stream itself is the server's TlsStreamTransport — a TLS connection
// is symmetric once the handshake is done, and the transport's async_read/
// async_write/alpn_selected/tls_handle are all role-agnostic. Only the
// handshake differs (asio::ssl::stream_base::client instead of ::server, plus
// SNI, ALPN and host-name verification on our side), so that is all this header
// adds; the server's own handshake() is left untouched.
//
// Configuration errors (unreadable CA file, unloadable client certificate) are
// reported by throwing std::runtime_error, matching the server's TlsContext —
// they are programming/configuration faults, not per-request failures.

#include <openssl/ssl.h>
#include <openssl/x509v3.h>

#include "../core/asio_ssl.h"
#include "../core/format.h"
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "../core/logging.h"
#include "../transport/openssl_init.h"
#include "../transport/tls_transport.h"
#include "client_config.h"
#ifdef SIMPLE_HTTP_ENABLE_HTTP3
#include "../quic/ngtcp2_crypto.h"
#endif

namespace simple_http::detail {

#ifdef SIMPLE_HTTP_ENABLE_HTTP3
// OpenSSL's new-session callback for the client SSL_CTX. Only QUIC SSLs carry a
// connection in ex-data; an h1/h2 SSL that shares this context is a no-op.
inline int client_new_session_cb(SSL *ssl, SSL_SESSION *session) {
    auto *owner = static_cast<quic::ConnectionCryptoBase *>(SSL_get_ex_data(ssl, quic::session_owner_ex_index()));
    if (owner != nullptr) {
        owner->on_new_session_ticket(session);
    }
    // The connection took its own reference; OpenSSL retains ownership of the
    // one it passed in.
    return 0;
}
#endif

// Whether `host` is an IP literal (an IPv4/IPv6 address rather than a name).
// Certificate matching for an IP goes through X509_VERIFY_PARAM_set1_ip_asc,
// not set1_host, so the two cases must be told apart.
inline bool is_ip_literal(std::string_view host) {
    error_code ec;
    (void)asio::ip::make_address(std::string{host}, ec);
    return !ec;
}

// The ALPN protocol list to offer, in TLS wire format (length-prefixed).
// TlsClientConfig::alpn overrides the policy-derived default.
inline std::vector<unsigned char> alpn_wire_list(const ClientTarget &target, const TlsClientConfig &cfg) {
    std::vector<std::string> protos = cfg.alpn;
    if (protos.empty()) {
        switch (target.version) {
        case HttpVersionPolicy::Http11:
            protos.emplace_back("http/1.1");
            break;
        case HttpVersionPolicy::Http2:
            protos.emplace_back("h2");
            break;
        case HttpVersionPolicy::Http3:
            // Only reachable through the QUIC path; there it is set explicitly
            // (see dial_h3). Kept here so the switch stays exhaustive.
            protos.emplace_back("h3");
            break;
        case HttpVersionPolicy::Http2Upgrade:
            // Rejected before the TLS handshake (h2c is plaintext-only). This
            // branch only keeps the switch exhaustive.
        case HttpVersionPolicy::Auto:
        default:
            // h2 first: the server picks the first protocol it supports.
            protos.emplace_back("h2");
            protos.emplace_back("http/1.1");
            break;
        }
    }
    std::vector<unsigned char> wire;
    for (const auto &proto : protos) {
        if (proto.empty() || proto.size() > 255) {
            throw std::runtime_error(simple_http::format("TLS ALPN protocol name out of range: '{}'", proto));
        }
        wire.push_back(static_cast<unsigned char>(proto.size()));
        wire.insert(wire.end(), proto.begin(), proto.end());
    }
    return wire;
}

// Builds and configures the client-side ssl::context: verification, CA bundle,
// optional client certificate (mTLS) and the TLS floor.
inline std::shared_ptr<asio::ssl::context> make_client_ssl_context(const TlsClientConfig &cfg) {
    // One-time OpenSSL warm-up: several Clients may be constructed on different
    // threads, and the first SSL_CTX_new would otherwise race in OpenSSL's
    // lazy tables (see transport/openssl_init.h).
    ensure_openssl_initialized();
    if (cfg.shared_context) {
        return cfg.shared_context;
    }
    auto ctx = std::make_shared<asio::ssl::context>(asio::ssl::context::tls_client);

    if (cfg.setup) {
        cfg.setup(*ctx); // user customizations first; the fields below still apply
    }

    std::uint64_t options =
        asio::ssl::context::default_workarounds | asio::ssl::context::no_tlsv1 | asio::ssl::context::no_tlsv1_1;
    if (cfg.min_version == TlsMinVersion::Tls13) {
        options |= asio::ssl::context::no_tlsv1_2;
    }
    ctx->set_options(options);

    ctx->set_verify_mode(cfg.verify_peer ? asio::ssl::verify_peer : asio::ssl::verify_none);
    if (cfg.verify_peer) {
        if (!cfg.ca_file.empty()) {
            error_code ec;
            ctx->load_verify_file(cfg.ca_file, ec);
            if (ec) {
                throw std::runtime_error(simple_http::format("client CA file '{}': {}", cfg.ca_file, ec.message()));
            }
        } else {
            error_code ec;
            ctx->set_default_verify_paths(ec); // best effort: no store means the handshake fails later
            if (ec) {
                SIMPLE_HTTP_ERROR_LOG("client TLS: no default verify paths: {}", ec.message());
            }
        }
    }

    if (!cfg.cert_chain_file.empty() || !cfg.private_key_file.empty()) {
        if (cfg.cert_chain_file.empty() || cfg.private_key_file.empty()) {
            throw std::runtime_error("mutual TLS needs both a client certificate and a private key");
        }
        error_code ec;
        ctx->use_certificate_chain_file(cfg.cert_chain_file, ec);
        if (ec) {
            throw std::runtime_error(
                simple_http::format("client certificate '{}': {}", cfg.cert_chain_file, ec.message()));
        }
        ctx->use_private_key_file(cfg.private_key_file, asio::ssl::context::pem, ec);
        if (ec) {
            throw std::runtime_error(
                simple_http::format("client private key '{}': {}", cfg.private_key_file, ec.message()));
        }
    }

#ifdef SIMPLE_HTTP_ENABLE_HTTP3
    // Capture TLS 1.3 session tickets so the HTTP/3 client can resume and, when
    // the ticket carries an early-data limit, attempt 0-RTT. The callback is
    // harmless for the h1/h2 connections that share this context.
    SSL_CTX_set_session_cache_mode(ctx->native_handle(), SSL_SESS_CACHE_CLIENT | SSL_SESS_CACHE_NO_INTERNAL);
    SSL_CTX_sess_set_new_cb(ctx->native_handle(), &client_new_session_cb);
#endif

    return ctx;
}

// The TLS policy for an HTTPS proxy leg. Deliberately separate from the origin
// context: the client certificate must not be presented to a proxy, and the
// proxy's CA/verification settings are its own. `base` supplies the fallback CA
// file (ProxyConfig::ca_file empty = ClientConfig::tls.ca_file).
inline std::shared_ptr<asio::ssl::context> make_proxy_ssl_context(const ProxyConfig &proxy,
                                                                  const TlsClientConfig &base) {
    ensure_openssl_initialized();
    auto ctx = std::make_shared<asio::ssl::context>(asio::ssl::context::tls_client);
    ctx->set_options(asio::ssl::context::default_workarounds | asio::ssl::context::no_tlsv1 |
                     asio::ssl::context::no_tlsv1_1);
    ctx->set_verify_mode(proxy.verify_peer ? asio::ssl::verify_peer : asio::ssl::verify_none);
    if (proxy.verify_peer) {
        const std::string &ca = proxy.ca_file.empty() ? base.ca_file : proxy.ca_file;
        error_code ec;
        if (!ca.empty()) {
            ctx->load_verify_file(ca, ec);
        } else {
            ctx->set_default_verify_paths(ec); // best effort: no store means the handshake fails later
        }
        if (ec) {
            throw std::runtime_error(simple_http::format("client proxy CA '{}': {}", ca, ec.message()));
        }
    }
    return ctx;
}

// What to negotiate in one handshake: the name to send as SNI / verify against,
// whether to verify it at all, and the ALPN list to offer (pre-encoded in TLS
// wire format by alpn_wire_list()).
struct ClientTlsHandshake {
    std::string sni;
    bool verify_host{true};
    std::vector<unsigned char> alpn_wire;
};

// Installs the client-side TLS policy on an SSL object: SNI, ALPN and
// (optionally) host-name verification. Shared by the TCP handshake below and
// the QUIC client (whose TLS handshake is driven by ngtcp2's helper, so it can
// share this half but not the asio::ssl::stream driver).
inline error_code apply_client_ssl_settings(SSL *ssl, const ClientTlsHandshake &hs) {
    // SNI: what the peer should match its certificate against.
    if (!hs.sni.empty() && !is_ip_literal(hs.sni)) {
        (void)SSL_set_tlsext_host_name(ssl, std::string{hs.sni}.c_str());
    }

    if (hs.verify_host) {
        X509_VERIFY_PARAM *param = SSL_get0_param(ssl);
        X509_VERIFY_PARAM_set_hostflags(param, X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);
        if (is_ip_literal(hs.sni)) {
            if (X509_VERIFY_PARAM_set1_ip_asc(param, std::string{hs.sni}.c_str()) != 1) {
                return make_error_code(asio::error::invalid_argument);
            }
        } else if (!hs.sni.empty()) {
            if (X509_VERIFY_PARAM_set1_host(param, hs.sni.data(), hs.sni.size()) != 1) {
                return make_error_code(asio::error::invalid_argument);
            }
        }
    }

    if (!hs.alpn_wire.empty()) {
        // SSL_set_alpn_protos copies the list.
        if (SSL_set_alpn_protos(ssl, hs.alpn_wire.data(), static_cast<unsigned int>(hs.alpn_wire.size())) != 0) {
            return make_error_code(asio::error::invalid_argument);
        }
    }
    return {};
}

// Performs the client-side TLS handshake on a ready transport: SNI, ALPN and
// (optionally) host-name verification are set here, then asio's client
// handshake runs. Returns the transport's error_code; a verification failure
// arrives as its own error (e.g. asio::error::certificate_verify_failed).
//
// Templated on the transport, not hard-coded to TlsStreamTransport: an HTTPS
// proxy needs a second TLS layer for the origin (NestedTlsTransport), and the
// handshake is identical there.
namespace tls_detail {

// A single composed operation for both the pre-flight failure and the real
// handshake. The previous two return statements produced different types for
// tokens such as asio::deferred (async_initiate vs. the ssl stream's own
// operation), so the function could not be instantiated with an arbitrary
// completion token. The pre-flight error is posted, not completed inline.
template <typename Transport> struct ClientHandshakeOp {
    Transport *transport;
    error_code pre;
    bool started{false};

    auto get_executor() { return transport->get_executor(); }

    template <typename Self> void operator()(Self &self, error_code ec = {}) {
        if (!started) {
            started = true;
            if (pre) {
                auto ex = self.get_executor();
                asio::post(ex, [self = std::move(self), ec = pre]() mutable { self.complete(ec); });
                return;
            }
            transport->stream().async_handshake(asio::ssl::stream_base::client, std::move(self));
            return;
        }
        self.complete(ec);
    }
};

} // namespace tls_detail

template <typename Transport, typename Token>
auto async_tls_client_handshake(Transport &transport, const ClientTlsHandshake &hs, Token &&token) {
    SSL *ssl = transport.stream().native_handle();
    const error_code pre = apply_client_ssl_settings(ssl, hs);
    return asio::async_compose<Token, void(error_code)>(tls_detail::ClientHandshakeOp<Transport>{&transport, pre},
                                                        token, transport.get_executor());
}

// Client TLS handshake bounded by the dial budget. Closing the transport on
// timeout unwinds the pending handshake; the aborted completion is mapped to
// connect_timeout. A peer that completes TCP and then never sends a
// ServerHello must not hang dial() forever.
template <typename Transport>
void async_tls_client_handshake_bounded(std::shared_ptr<Transport> transport, const ClientTlsHandshake &hs,
                                        std::chrono::milliseconds limit,
                                        asio::any_completion_handler<void(error_code)> done) {
    struct State {
        std::shared_ptr<Transport> transport;
        asio::steady_timer timer;
        asio::any_completion_handler<void(error_code)> done;
        bool finished{false};

        State(std::shared_ptr<Transport> t, asio::any_io_executor ex, asio::any_completion_handler<void(error_code)> d)
            : transport(std::move(t)), timer(ex), done(std::move(d)) {}
    };
    auto executor = transport->get_executor();
    auto state = std::make_shared<State>(std::move(transport), std::move(executor), std::move(done));
    auto finish = [state](error_code ec) {
        if (state->finished)
            return;
        state->finished = true;
        state->timer.cancel();
        auto completion = std::move(state->done);
        std::move(completion)(ec);
    };
    if (limit.count() > 0) {
        state->timer.expires_after(limit);
        state->timer.async_wait([state](error_code ec) {
            if (ec || state->finished)
                return;
            state->finished = true;
            state->transport->close();
            auto completion = std::move(state->done);
            std::move(completion)(make_error_code(client_errc::connect_timeout));
        });
    }
    async_tls_client_handshake(*state->transport, hs, [state, finish](error_code ec) mutable {
        if (state->finished)
            return;
        if (ec == asio::error::operation_aborted)
            ec = make_error_code(client_errc::connect_timeout);
        finish(ec);
    });
}

} // namespace simple_http::detail

// QUIC TLS policy smoke test: raw SSL_CTX construction, ALPN and ticket rules.

#include <simple_http/quic/tls.h>

#include <cstdio>

int main() {
    simple_http::quic::QuicTlsConfig config{
        .certificate_chain_file = "test/tls_certificates/server_cert.pem",
        .private_key_file = "test/tls_certificates/server_key.pem",
    };
    try {
        simple_http::quic::QuicTlsContext context(std::move(config));
        if (context.native_handle() == nullptr) {
            std::fprintf(stderr, "QUIC TLS context is null\n");
            return 1;
        }
    } catch (const std::exception &error) {
        std::fprintf(stderr, "QUIC TLS context failed: %s\n", error.what());
        return 1;
    }

    using simple_http::quic::ticket_return_code;
    if (ticket_return_code(SSL_TICKET_SUCCESS, true) != SSL_TICKET_RETURN_USE ||
        ticket_return_code(SSL_TICKET_SUCCESS_RENEW, true) != SSL_TICKET_RETURN_USE_RENEW ||
        ticket_return_code(SSL_TICKET_SUCCESS, false) != SSL_TICKET_RETURN_IGNORE_RENEW ||
        ticket_return_code(SSL_TICKET_EMPTY, true) != SSL_TICKET_RETURN_IGNORE_RENEW) {
        std::fprintf(stderr, "ticket_return_code failed\n");
        return 1;
    }

    std::printf("QUIC TLS policy PASSED\n");
    return 0;
}

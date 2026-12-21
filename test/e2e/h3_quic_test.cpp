// QUIC transport slice test (corosio tree).
//
// Two layers:
//   1. Compile/construct the pieces the HTTP/3 engine will stand on: the
//      Endpoint value type, a QuicTlsContext, a QuicEndpointConfig, a
//      QuicEndpoint, and both QuicConnection roles.
//   2. Drive a real loopback QUIC handshake between the server endpoint and a
//      client connection, without nghttp3. That proves CID routing, the
//      receive/send coroutines, the timer, TLS/ALPN and the Endpoint
//      conversions all work end to end. Retry and stateless-reset are not
//      exercised by a well-behaved handshake; they stay compile-level.

#include <simple_http/quic/endpoint.h>
#include <simple_http/quic/tls.h>

#include <boost/capy/ex/run_async.hpp>
#include <boost/corosio/delay.hpp>
#include <boost/corosio/io_context.hpp>

#include <openssl/ssl.h>

#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string_view>
#include <system_error>
#include <vector>

namespace http = simple_http;
namespace quic = simple_http::quic;
namespace corosio = boost::corosio;

namespace {

constexpr const char *kCertChain = "test/tls_certificates/server_cert.pem";
constexpr const char *kPrivateKey = "test/tls_certificates/server_key.pem";

// Client-side TLS for the loopback handshake. The real client policy lives in
// the (not yet migrated) h3 client; all this test needs is TLS 1.3 + ALPN h3.
class ClientTls {
  public:
    ClientTls() {
        m_ctx = SSL_CTX_new(TLS_client_method());
        if (m_ctx == nullptr) {
            return;
        }
        (void)SSL_CTX_set_min_proto_version(m_ctx, TLS1_3_VERSION);
        SSL_CTX_set_verify(m_ctx, SSL_VERIFY_NONE, nullptr);
    }

    ~ClientTls() {
        if (m_ctx != nullptr) {
            SSL_CTX_free(m_ctx);
        }
    }

    ClientTls(const ClientTls &) = delete;
    ClientTls &operator=(const ClientTls &) = delete;

    [[nodiscard]] SSL_CTX *native_handle() const noexcept { return m_ctx; }

  private:
    SSL_CTX *m_ctx{nullptr};
};

// Shared state for the client side of the loopback exchange: the UDP socket and
// the connection that consumes its datagrams. Heap-allocated because the
// receive coroutine outlives the setup function.
struct ClientIo {
    explicit ClientIo(corosio::io_context &context)
        : udp(context, corosio::endpoint(corosio::ipv4_address::loopback(), 0)) {}

    http::QuicUdp udp;
    std::shared_ptr<quic::QuicConnection> connection;
};

constexpr std::size_t kClientRecvBatch = 8;

// Pull datagrams from the client socket and hand them to the connection. Runs
// until the socket wait is cancelled (io_context teardown) or errors.
http::capy::task<> client_receive(std::shared_ptr<ClientIo> io) {
    const std::size_t datagram_size = quic::max_datagram_size(quic::QuicConnectionConfig{}.max_udp_payload_size);
    std::vector<std::uint8_t> scratch(kClientRecvBatch * datagram_size);
    std::array<quic::Endpoint, kClientRecvBatch> from{};
    std::array<iovec, kClientRecvBatch> iov{};
    std::array<mmsghdr, kClientRecvBatch> messages{};

    for (std::size_t i = 0; i < kClientRecvBatch; ++i) {
        iov[i].iov_base = scratch.data() + (i * datagram_size);
        iov[i].iov_len = datagram_size;
        messages[i].msg_hdr.msg_iov = &iov[i];
        messages[i].msg_hdr.msg_iovlen = 1;
        messages[i].msg_hdr.msg_name = from[i].data();
        messages[i].msg_hdr.msg_namelen = static_cast<socklen_t>(from[i].capacity());
    }

    for (;;) {
        auto [ec, count] = co_await io->udp.receive(messages.data(), kClientRecvBatch);
        if (ec) {
            co_return;
        }
        for (std::size_t i = 0; i < count; ++i) {
            if (messages[i].msg_len == 0) {
                continue;
            }
            from[i].resize(messages[i].msg_hdr.msg_namelen);
            io->connection->on_datagram(http::span<const std::uint8_t>{scratch.data() + (i * datagram_size),
                                                                       static_cast<std::size_t>(messages[i].msg_len)},
                                        from[i]);
            messages[i].msg_hdr.msg_namelen = static_cast<socklen_t>(from[i].capacity());
        }
    }
}

// Everything the exchange must keep alive for its lifetime.
struct Fixture {
    std::shared_ptr<quic::QuicTlsContext> tls;
    std::shared_ptr<quic::QuicEndpoint> endpoint;
    std::shared_ptr<ClientIo> io;
    std::shared_ptr<quic::QuicConnection> client;
};

bool construct_server(corosio::io_context &context, Fixture &fixture) {
    fixture.tls = std::make_shared<quic::QuicTlsContext>(
        quic::QuicTlsConfig{.certificate_chain_file = kCertChain, .private_key_file = kPrivateKey});
    if (fixture.tls->native_handle() == nullptr) {
        std::fprintf(stderr, "server QuicTlsContext is null\n");
        return false;
    }

    // A thread-safe registry is the SO_REUSEPORT cross-endpoint path; build one
    // even though this test has a single endpoint, to instantiate the type.
    auto shared_cids = std::make_shared<quic::SharedCidRegistry<quic::QuicConnection>>();

    quic::QuicEndpointConfig endpoint_config{};
    fixture.endpoint = std::make_shared<quic::QuicEndpoint>(
        context, fixture.tls->native_handle(), endpoint_config,
        [](std::shared_ptr<quic::QuicConnection> connection, std::function<void()> done) {
            // No HTTP/3 engine here: drive the transport directly. done() is
            // called immediately because the protocol side is trivially over;
            // the endpoint still waits for the connection itself to close.
            connection->run();
            done();
        },
        shared_cids);

    http::error_code ec;
    const quic::Endpoint bind_address = quic::Endpoint::from(corosio::endpoint(corosio::ipv4_address::loopback(), 0));
    if (!fixture.endpoint->open(bind_address, /*reuse_port=*/false, ec)) {
        std::fprintf(stderr, "endpoint open failed: %s\n", ec.message().c_str());
        return false;
    }
    if (fixture.endpoint->port() == 0) {
        std::fprintf(stderr, "endpoint did not report a bound port\n");
        return false;
    }
    return true;
}

// Construct + bind + start the server, connect a client connection, and arm the
// client receive coroutine. Returns false on a setup error.
bool start_exchange(corosio::io_context &context, Fixture &fixture, ClientTls &client_tls,
                    std::shared_ptr<quic::QuicConnection> &out_client) {
    if (!construct_server(context, fixture)) {
        return false;
    }
    fixture.endpoint->start();
    const std::uint16_t server_port = fixture.endpoint->port();
    const quic::Endpoint server_address =
        quic::Endpoint::from(corosio::endpoint(corosio::ipv4_address::loopback(), server_port));
    if (server_address.port() != server_port) {
        std::fprintf(stderr, "Endpoint port round-trip failed\n");
        return false;
    }

    fixture.io = std::make_shared<ClientIo>(context);
    quic::QuicClientOptions options{};
    options.version = quic::kQuicVersion1;
    options.configure_ssl = [](SSL *ssl) -> http::error_code {
        static constexpr std::array<unsigned char, 3> kAlpnH3{0x02, 'h', '3'};
        if (SSL_set_alpn_protos(ssl, kAlpnH3.data(), static_cast<unsigned int>(kAlpnH3.size())) != 0) {
            return std::make_error_code(std::errc::invalid_argument);
        }
        (void)SSL_set_tlsext_host_name(ssl, "localhost");
        return {};
    };

    const quic::Endpoint client_local = quic::Endpoint::from(fixture.io->udp.local_endpoint());
    // The sink sends inline: flush_writes() has already copied the bytes into
    // the SendItem, so a synchronous sendmsg is enough (what the old h3 client
    // did).
    const int client_fd = fixture.io->udp.native_handle();
    auto connection = std::make_shared<quic::QuicConnection>(
        context, client_tls.native_handle(), quic::QuicConnectionConfig{}, std::move(options), client_local,
        server_address, [client_fd](quic::SendItem &&item) { (void)quic::raw_send_datagram(client_fd, item); });
    fixture.io->connection = connection;
    if (connection->init_failed() || !connection->init()) {
        std::fprintf(stderr, "client connection init failed\n");
        return false;
    }

    // Arm the receive coroutine before the first flight leaves.
    http::capy::run_async(context.get_executor())(client_receive(fixture.io));
    connection->run();
    out_client = std::move(connection);
    return true;
}

http::capy::task<> run(corosio::io_context &context, bool &ok) {
    Fixture fixture;
    ClientTls client_tls;
    if (client_tls.native_handle() == nullptr) {
        std::fprintf(stderr, "client SSL_CTX is null\n");
        context.stop();
        co_return;
    }

    std::shared_ptr<quic::QuicConnection> client;
    if (!start_exchange(context, fixture, client_tls, client)) {
        context.stop();
        co_return;
    }

    bool completed = false;
    for (int attempt = 0; attempt < 300; ++attempt) {
        if (client->handshake_completed()) {
            completed = true;
            break;
        }
        auto [ec] = co_await corosio::delay(std::chrono::milliseconds(10));
        if (ec) {
            break;
        }
    }

    ok = completed && client->alpn_selected() == "h3";
    if (!ok) {
        std::fprintf(stderr, "handshake_completed=%d alpn=%.*s\n", completed ? 1 : 0,
                     static_cast<int>(client->alpn_selected().size()), client->alpn_selected().data());
    }

    client->close(0, "test done");
    fixture.endpoint->shutdown_on_executor();
    context.stop();
}

} // namespace

int main() {
    // Compile/construct layer: the TLS context, endpoint config, endpoint and
    // the Endpoint conversions must work without any peer.
    {
        corosio::io_context context(1);
        Fixture fixture;
        if (!construct_server(context, fixture)) {
            std::fprintf(stderr, "construction smoke FAILED\n");
            return 1;
        }
        const quic::Endpoint sample = quic::Endpoint::from(corosio::endpoint(corosio::ipv4_address::loopback(), 443));
        if (sample.port() != 443 || !(sample == quic::Endpoint::from(sample.to_corosio()))) {
            std::fprintf(stderr, "Endpoint conversion FAILED\n");
            return 1;
        }
        fixture.endpoint->shutdown_on_executor();
    }

    corosio::io_context context(1);
    bool ok = false;
    http::capy::run_async(context.get_executor())(run(context, ok));
    context.run();

    if (!ok) {
        std::fprintf(stderr, "QUIC transport slice FAILED\n");
        return 1;
    }
    std::printf("QUIC transport slice PASSED\n");
    return 0;
}

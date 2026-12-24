// Reproduction tests for the third follow-up batch of the 2026-12-15 review.
// Each test encodes expected behavior and fails before the corresponding fix.

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <openssl/ssl.h>

#include <boost/capy/ex/run_async.hpp>
#include <boost/corosio/delay.hpp>
#include <boost/corosio/io_context.hpp>

#include <simple_http/core/base64.h>
#include <simple_http/core/http_field.h>
#include <simple_http/engine/h1/session.h>
#include <simple_http/http/multipart.h>
#include <simple_http/http/multipart_stream.h>
#include <simple_http/quic/connection.h>
#include <simple_http/quic/tls.h>

#include "review_test_support.h"

using namespace simple_http;
using namespace simple_http::review_test;

namespace {

template <class Body> void drive_session(corosio::io_context &context, Body body) {
    capy::run_async(context.get_executor())(body());
    context.run();
}

std::string h1_exchange(const std::string &request, std::size_t max_read,
                        H1Limits limits = H1Limits{.idle_timeout = std::chrono::milliseconds{0},
                                                   .read_header_timeout = std::chrono::milliseconds{0},
                                                   .read_timeout = std::chrono::milliseconds{0},
                                                   .write_timeout = std::chrono::milliseconds{0},
                                                   .write_byte_timeout = std::chrono::milliseconds{0}}) {
    ScriptedStream stream;
    stream.in = request;
    stream.max_read = max_read;
    const auto out = stream.out;

    Router router;
    router.get("/", [](Request &, Response &res) -> capy::task<void> {
        res.status(200);
        co_await res.send("ok");
    });

    corosio::io_context context{1};
    auto task = [&]() -> capy::task<> {
        co_await h1::session(std::move(stream), router, limits, "peer", {}, false, std::nullopt, &context);
    };
    drive_session(context, task);
    return *out;
}

} // namespace

TEST_CASE("batch3: h1 header limit matches Go MaxHeaderBytes + bufio slop", "[review][h1][limits]") {
    // Go accepts a complete head up to MaxHeaderBytes + 4096 regardless of how
    // it was split across reads; our limit is deterministic now.
    H1Limits limits;
    limits.max_header_bytes = 64;
    limits.idle_timeout = std::chrono::milliseconds{0};
    limits.read_header_timeout = std::chrono::milliseconds{0};
    limits.read_timeout = std::chrono::milliseconds{0};
    limits.write_timeout = std::chrono::milliseconds{0};
    limits.write_byte_timeout = std::chrono::milliseconds{0};

    const std::string within_slop =
        "GET / HTTP/1.1\r\nHost: x\r\nConnection: close\r\nX-Big: " + std::string(300, 'a') + "\r\n\r\n";
    const auto ok = h1_exchange(within_slop, 100, limits);
    CHECK(ok.starts_with("HTTP/1.1 200"));

    const std::string over_slop =
        "GET / HTTP/1.1\r\nHost: x\r\nConnection: close\r\nX-Big: " + std::string(5000, 'a') + "\r\n\r\n";
    const auto too_large = h1_exchange(over_slop, 100, limits);
    CHECK(too_large.starts_with("HTTP/1.1 431"));
}

TEST_CASE("batch3: QUIC CONNECTION_CLOSE fits a configured jumbo payload", "[review][quic]") {
    // The close packet has to fit max_udp_payload_size, not a fixed 1500-byte
    // buffer. Handshake once first: before the handshake ngtcp2 refuses an
    // application close (INVALID_STATE), so the buffer only matters once the
    // connection is established. Both connections exchange datagrams in
    // memory, which keeps the test independent of the loopback MTU.
    corosio::io_context context{1};
    auto server_tls = std::make_shared<quic::QuicTlsContext>(
        quic::QuicTlsConfig{.certificate_chain_file = "test/tls_certificates/server_cert.pem",
                            .private_key_file = "test/tls_certificates/server_key.pem"});
    SSL_CTX *client_ssl = SSL_CTX_new(TLS_client_method());
    REQUIRE(client_ssl != nullptr);
    (void)SSL_CTX_set_min_proto_version(client_ssl, TLS1_3_VERSION);
    SSL_CTX_set_verify(client_ssl, SSL_VERIFY_NONE, nullptr);

    quic::QuicConnectionConfig config;
    config.max_udp_payload_size = 2000;
    quic::QuicClientOptions options;
    options.configure_ssl = [](SSL *ssl) -> error_code {
        static constexpr std::array<unsigned char, 3> kAlpn{0x02, 'h', '3'};
        if (SSL_set_alpn_protos(ssl, kAlpn.data(), static_cast<unsigned int>(kAlpn.size())) != 0) {
            return make_error_code(std::errc::invalid_argument);
        }
        return Error{};
    };
    const quic::Endpoint client_ep = quic::Endpoint::from(corosio::endpoint(corosio::ipv4_address::loopback(), 12345));
    const quic::Endpoint server_ep = quic::Endpoint::from(corosio::endpoint(corosio::ipv4_address::loopback(), 12346));

    std::shared_ptr<quic::QuicConnection> client;
    std::shared_ptr<quic::QuicConnection> server;
    std::vector<std::size_t> close_sizes;
    // A long reason phrase is what makes the close packet outgrow 1500 bytes;
    // with a short one the old fixed buffer happened to be enough.
    const std::string close_reason(1900, 'r');
    bool closing = false;
    bool handshook = false;
    std::string failure;

    client = std::make_shared<quic::QuicConnection>(
        context, client_ssl, config, std::move(options), client_ep, server_ep, [&](quic::SendItem &&item) {
            if (closing) {
                close_sizes.push_back(item.data.size());
                return;
            }
            if (!server) {
                ngtcp2_pkt_hd hd{};
                if (ngtcp2_accept(&hd, item.data.data(), item.data.size()) != 0) {
                    failure = "first client datagram is not an Initial";
                    closing = true;
                    return;
                }
                quic::QuicBootstrap bootstrap;
                bootstrap.client_scid_len = std::min<std::size_t>(hd.scid.datalen, bootstrap.client_scid.size());
                std::copy(hd.scid.data, hd.scid.data + bootstrap.client_scid_len, bootstrap.client_scid.begin());
                bootstrap.original_dcid_len = std::min<std::size_t>(hd.dcid.datalen, bootstrap.original_dcid.size());
                std::copy(hd.dcid.data, hd.dcid.data + bootstrap.original_dcid_len, bootstrap.original_dcid.begin());
                bootstrap.version = hd.version;

                const quic::Endpoint local = server_ep;
                const quic::Endpoint remote = client_ep;
                server = std::make_shared<quic::QuicConnection>(
                    context, server_tls->native_handle(), config, bootstrap,
                    std::vector<std::uint32_t>{quic::kQuicVersion1}, local, remote, span<const std::uint8_t>{},
                    [&](quic::SendItem &&out) {
                        if (!closing)
                            client->on_datagram(span<const std::uint8_t>{out.data.data(), out.data.size()}, server_ep);
                    });
                if (server->init_failed() || !server->init()) {
                    failure = "server QuicConnection init failed";
                    closing = true;
                    return;
                }
                server->run();
            }
            server->on_datagram(span<const std::uint8_t>{item.data.data(), item.data.size()}, client_ep);
        });
    REQUIRE_FALSE(client->init_failed());
    REQUIRE(client->init());

    auto task = [&]() -> capy::task<> {
        client->run();
        for (int attempt = 0; attempt < 2000; ++attempt) {
            if (server && server->handshake_completed() && client->handshake_completed()) {
                handshook = true;
                break;
            }
            auto [ec] = co_await corosio::delay(std::chrono::milliseconds{1});
            if (ec)
                break;
        }
        if (handshook) {
            closing = true;
            client->close(0, close_reason);
            if (server) {
                server->close(0, {});
            }
            // Let both run_loop coroutines observe the close wake before the
            // reactor is stopped, so their self-references unwind.
            co_await corosio::delay(std::chrono::milliseconds{10});
        }
        context.stop();
    };
    drive_session(context, task);

    client.reset();
    server.reset();
    SSL_CTX_free(client_ssl);

    CHECK(failure.empty());
    REQUIRE(handshook);
    REQUIRE(close_sizes.size() == 1);
    CHECK(close_sizes.front() >= 20);
    CHECK(close_sizes.front() <= config.max_udp_payload_size);
}

TEST_CASE("batch3: multipart stream accepts transport padding after boundaries", "[review][multipart]") {
    const std::string body = "--X  \t\r\n"
                             "Content-Disposition: form-data; name=\"a\"\r\n"
                             "\r\n"
                             "hello\r\n"
                             "--X \t\r\n"
                             "Content-Disposition: form-data; name=\"b\"\r\n"
                             "\r\n"
                             "world\r\n"
                             "--X  --\r\n";

    const auto whole = parse_multipart(body, "X");
    REQUIRE(whole.has_value());
    REQUIRE(whole->size() == 2);
    CHECK((*whole)[0].name == "a");
    CHECK((*whole)[1].data == "world");

    const auto run_stream = [&](bool byte_at_a_time) -> std::vector<MultipartPart> {
        MultipartStreamParser parser("X");
        MultipartStreamCallbacks callbacks;
        std::vector<MultipartPart> parts;
        callbacks.on_part_begin = [&](const MultipartPart &part) {
            parts.push_back(part);
            parts.back().data.clear();
            return true;
        };
        callbacks.on_part_data = [&](std::string_view bytes) {
            parts.back().data.append(bytes);
            return true;
        };
        bool ok = true;
        if (byte_at_a_time) {
            for (const char ch : body) {
                ok = ok && parser.feed(std::string_view{&ch, 1}, callbacks);
            }
        } else {
            ok = parser.feed(body, callbacks);
        }
        ok = ok && parser.finish(callbacks);
        if (!ok) {
            return {};
        }
        return parts;
    };

    for (const bool bytewise : {false, true}) {
        INFO("byte_at_a_time=" << bytewise);
        const auto parts = run_stream(bytewise);
        REQUIRE(parts.size() == 2);
        CHECK(parts[0].name == "a");
        CHECK(parts[0].data == "hello");
        CHECK(parts[1].name == "b");
        CHECK(parts[1].data == "world");
    }
}

TEST_CASE("batch3: strict base64 rejects non-canonical bits and url padding", "[review][base64]") {
    // Standard base64: canonical padding is required, unused bits must be zero.
    CHECK(base64_decode_strict("AA==").has_value());
    CHECK(base64_decode_strict("AAA=").has_value());
    CHECK_FALSE(base64_decode_strict("AB==").has_value()); // non-zero trailing bits
    CHECK_FALSE(base64_decode_strict("AAB=").has_value());
    CHECK_FALSE(base64_decode_strict("AA").has_value()); // missing padding

    // JWS/JWK base64url: unpadded and canonical.
    const auto a = base64_url_decode_strict("AA");
    REQUIRE(a.has_value());
    CHECK(a->size() == 1);
    CHECK((*a)[0] == '\0');
    const auto aaa = base64_url_decode_strict("AAA");
    REQUIRE(aaa.has_value());
    CHECK(aaa->size() == 2);
    CHECK_FALSE(base64_url_decode_strict("AB").has_value());
    CHECK_FALSE(base64_url_decode_strict("AAB").has_value());
    CHECK_FALSE(base64_url_decode_strict("AA==").has_value());
}

TEST_CASE("batch3: forbidden trailer fields follow Go ValidTrailerHeader", "[review][trailer]") {
    CHECK(is_forbidden_trailer_field(":path"));
    CHECK(is_forbidden_trailer_field("content-encoding"));
    CHECK(is_forbidden_trailer_field("Content-Type"));
    CHECK(is_forbidden_trailer_field("authorization"));
    CHECK(is_forbidden_trailer_field("if-match"));
    CHECK(is_forbidden_trailer_field("max-forwards"));
    CHECK(is_forbidden_trailer_field("pragma"));
    CHECK(is_forbidden_trailer_field("realm"));
    CHECK(is_forbidden_trailer_field("www-authenticate"));
    CHECK_FALSE(is_forbidden_trailer_field("x-checksum"));
    CHECK_FALSE(is_forbidden_trailer_field("grpc-status"));
}

TEST_CASE("batch3: h1 request trailers drop forbidden fields regardless of case", "[review][trailer][h1]") {
    const std::string request = "POST /t HTTP/1.1\r\n"
                                "Host: x\r\n"
                                "Connection: close\r\n"
                                "Transfer-Encoding: chunked\r\n"
                                "\r\n"
                                "5\r\nhello\r\n"
                                "0\r\n"
                                "Content-Encoding: gzip\r\n"
                                "X-Ok: yes\r\n"
                                "\r\n";

    ScriptedStream stream;
    stream.in = request;
    const auto out = stream.out;

    std::string seen_encoding;
    std::string seen_ok;
    Router router;
    router.post("/t", [&](Request &req, Response &res) -> capy::task<void> {
        (void)co_await req.body().read_all();
        seen_encoding = req.trailers().get("content-encoding").value_or("");
        seen_ok = req.trailers().get("x-ok").value_or("");
        res.status(200);
        co_await res.send("ok");
    });

    H1Limits limits;
    limits.idle_timeout = std::chrono::milliseconds{0};
    limits.read_header_timeout = std::chrono::milliseconds{0};
    limits.read_timeout = std::chrono::milliseconds{0};
    corosio::io_context context{1};
    auto task = [&]() -> capy::task<> {
        co_await h1::session(std::move(stream), router, limits, "peer", {}, false, std::nullopt, &context);
    };
    drive_session(context, task);

    CHECK(out->starts_with("HTTP/1.1 200"));
    CHECK(seen_encoding.empty());
    CHECK(seen_ok == "yes");
}

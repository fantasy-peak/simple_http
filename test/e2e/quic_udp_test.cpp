#include <boost/corosio/endpoint.hpp>
#include <boost/corosio/io_context.hpp>
#include <boost/corosio/ipv4_address.hpp>
#include <boost/corosio/timeout.hpp>

// Portable QUIC UDP data plane smoke test.

#include <simple_http/quic/udp.h>

#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>

namespace http = simple_http;
namespace quic = simple_http::quic;
namespace corosio = boost::corosio;

namespace {

constexpr auto kRecvTimeout = std::chrono::seconds(2);

http::capy::task<> run(corosio::io_context &ioc, bool &ok) {
    http::QuicUdp server(ioc, corosio::endpoint(corosio::ipv4_address::loopback(), 0));
    http::QuicUdp client(ioc, corosio::endpoint(corosio::ipv4_address::loopback(), 0));

    const quic::Endpoint destination = quic::Endpoint::from(server.local_endpoint());
    constexpr std::string_view payload = "hello";
    std::array<std::uint8_t, 5> bytes{};
    std::memcpy(bytes.data(), payload.data(), payload.size());

    http::UdpDatagram item{};
    item.destination = &destination;
    item.data = http::span<const std::uint8_t>{bytes.data(), bytes.size()};
    item.segment_size = 0;

    auto [send_ec, sent] = co_await client.send(http::span<const http::UdpDatagram>{&item, 1});
    if (send_ec || sent != 1) {
        std::fprintf(stderr, "send failed: %s\n", send_ec.message().c_str());
        ioc.stop();
        co_return;
    }

    auto [recv_ec, received] =
        co_await corosio::timeout(server.receive(), std::chrono::steady_clock::now() + kRecvTimeout);
    bool first_ok =
        !recv_ec && received.size() == 1 && received[0].data.size() == payload.size() &&
        std::string_view(reinterpret_cast<const char *>(received[0].data.data()), received[0].data.size()) == payload &&
        received[0].from.port() == client.local_endpoint().port();
    if (!first_ok) {
        std::fprintf(stderr, "receive failed: %s n=%zu len=%zu\n", recv_ec.message().c_str(), received.size(),
                     received.empty() ? 0 : received[0].data.size());
        ioc.stop();
        co_return;
    }

    // A socket with segmentation disabled must still deliver a multi-segment
    // send item by splitting it into independent datagrams.
    http::QuicUdp fallback_client(ioc, corosio::endpoint(corosio::ipv4_address::loopback(), 0), true,
                                  http::QuicUdpOptions{.disable_gso = true, .send_batch = 1, .receive_batch = 1});
    const quic::Endpoint fallback_destination = quic::Endpoint::from(server.local_endpoint());
    std::array<std::uint8_t, 8> split_bytes{'a', 'b', 'c', 'd', 'e', 'f', 'g', 'h'};
    http::UdpDatagram split_item{};
    split_item.destination = &fallback_destination;
    split_item.data = http::span<const std::uint8_t>{split_bytes.data(), split_bytes.size()};
    split_item.segment_size = 4;
    auto [split_send_ec, split_sent] =
        co_await fallback_client.send(http::span<const http::UdpDatagram>{&split_item, 1});
    if (split_send_ec || split_sent != 1) {
        std::fprintf(stderr, "fallback split send failed: %s sent=%zu\n", split_send_ec.message().c_str(), split_sent);
        ioc.stop();
        co_return;
    }

    std::string collected;
    std::size_t segments = 0;
    for (int attempt = 0; attempt < 4 && segments < 2; ++attempt) {
        auto [ec, batch] = co_await corosio::timeout(server.receive(), std::chrono::steady_clock::now() + kRecvTimeout);
        if (ec) {
            break;
        }
        for (const auto &datagram : batch) {
            http::for_each_datagram(datagram, [&](http::span<const std::uint8_t> part) {
                collected.append(reinterpret_cast<const char *>(part.data()), part.size());
                ++segments;
            });
        }
    }
    ok = segments == 2 && collected == "abcdefgh";
    if (!ok) {
        std::fprintf(stderr, "fallback split receive failed: segments=%zu data=%.*s\n", segments,
                     static_cast<int>(collected.size()), collected.data());
    }
    ioc.stop();
}

} // namespace

int main() {
    corosio::io_context ioc(1);
    bool ok = false;
    http::capy::run_async(ioc.get_executor())(run(ioc, ok));
    ioc.run();
    if (!ok) {
        std::fprintf(stderr, "QUIC UDP data plane FAILED\n");
        return 1;
    }
    std::printf("QUIC UDP data plane PASSED\n");
    return 0;
}

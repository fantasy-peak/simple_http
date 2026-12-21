#include <boost/corosio/endpoint.hpp>
#include <boost/corosio/io_context.hpp>
#include <boost/corosio/ipv4_address.hpp>

// corosio native-fd UDP batch/GSO data plane smoke test.

#include <simple_http/quic/udp.h>

#include <arpa/inet.h>

#include <cstdio>
#include <cstring>
#include <string_view>

namespace http = simple_http;
namespace corosio = boost::corosio;

namespace {

http::capy::task<> run(corosio::io_context &ioc, bool &ok) {
    http::QuicUdp server(ioc, corosio::endpoint(corosio::ipv4_address::loopback(), 0));
    http::QuicUdp client(ioc, corosio::endpoint(corosio::ipv4_address::loopback(), 0));

    sockaddr_in destination{};
    destination.sin_family = AF_INET;
    destination.sin_port = htons(server.local_endpoint().port());
    (void)::inet_pton(AF_INET, "127.0.0.1", &destination.sin_addr);

    constexpr std::string_view payload = "hello";
    http::UdpSendItem item;
    std::memcpy(&item.address, &destination, sizeof(destination));
    item.address_length = sizeof(destination);
    item.iov.iov_base = const_cast<char *>(payload.data());
    item.iov.iov_len = payload.size();
    item.segment_size = static_cast<std::uint16_t>(payload.size());

    auto [send_ec, sent] = co_await client.send(&item, 1);
    if (send_ec || sent != 1) {
        std::fprintf(stderr, "send failed: %s\n", send_ec.message().c_str());
        ioc.stop();
        co_return;
    }

    sockaddr_storage source{};
    char buffer[64]{};
    iovec iov{buffer, sizeof(buffer)};
    mmsghdr message{};
    message.msg_hdr.msg_name = &source;
    message.msg_hdr.msg_namelen = sizeof(source);
    message.msg_hdr.msg_iov = &iov;
    message.msg_hdr.msg_iovlen = 1;

    auto [recv_ec, received] = co_await server.receive(&message, 1);
    ok = !recv_ec && received == 1 && message.msg_len == payload.size() &&
         std::string_view(buffer, message.msg_len) == payload;
    if (!ok) {
        std::fprintf(stderr, "receive failed: %s n=%zu len=%u\n", recv_ec.message().c_str(), received, message.msg_len);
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

// Dependency / runtime smoke test for the coroutine-native backend.
//
// This test deliberately uses corosio directly, without any simple_http
// headers: it proves the pinned capy+corosio packages link, that the reactor
// runs, and that accept/connect/read/write coroutines resume correctly on this
// toolchain. The real server slice builds on top of this.

#include <boost/capy/buffers.hpp>
#include <boost/capy/ex/run_async.hpp>
#include <boost/capy/io/read.hpp>
#include <boost/capy/io/write.hpp>
#include <boost/capy/task.hpp>
#include <boost/corosio.hpp>

#include <cstdio>
#include <cstring>
#include <string>
#include <utility>

namespace corosio = boost::corosio;
namespace capy = boost::capy;

namespace {

constexpr char kMessage[] = "hello from corosio";

capy::task<> echo_session(corosio::tcp_socket socket) {
    char buffer[4096];
    for (;;) {
        auto [ec, n] = co_await socket.read_some(capy::mutable_buffer(buffer, sizeof(buffer)));
        if (ec || n == 0)
            break;
        auto [wec, written] = co_await capy::write(socket, capy::const_buffer(buffer, n));
        if (wec || written != n)
            break;
    }
    socket.close();
}

capy::task<> accept_loop(corosio::io_context &ioc, corosio::tcp_acceptor &acceptor) {
    for (;;) {
        auto [ec, peer] = co_await acceptor.accept();
        if (ec)
            break;
        capy::run_async(ioc.get_executor())(echo_session(std::move(peer)));
    }
}

capy::task<> client(corosio::io_context &ioc, std::uint16_t port, bool &ok) {
    corosio::tcp_socket socket(ioc);
    if (auto [ec] = co_await socket.connect(corosio::endpoint(corosio::ipv4_address::loopback(), port)); ec) {
        std::fprintf(stderr, "connect failed: %s\n", ec.message().c_str());
        ok = false;
        ioc.stop();
        co_return;
    }

    auto [wec, written] = co_await capy::write(socket, capy::const_buffer(kMessage, sizeof(kMessage) - 1));
    if (wec || written != sizeof(kMessage) - 1) {
        std::fprintf(stderr, "write failed: %s\n", wec.message().c_str());
        ok = false;
        ioc.stop();
        co_return;
    }

    std::string received;
    received.resize(sizeof(kMessage) - 1);
    auto [rec, n] = co_await socket.read_some(capy::mutable_buffer(received.data(), received.size()));
    if (rec)
        received.clear();
    else
        received.resize(n);

    ok = !rec && received == kMessage;
    socket.close();
    ioc.stop();
}

} // namespace

int main() {
    corosio::io_context ioc(1);
    corosio::tcp_acceptor acceptor(ioc, corosio::endpoint(corosio::ipv4_address::loopback(), 0));
    const std::uint16_t port = acceptor.local_endpoint().port();
    if (port == 0) {
        std::fprintf(stderr, "acceptor did not bind\n");
        return 1;
    }

    bool ok = false;
    capy::run_async(ioc.get_executor())(accept_loop(ioc, acceptor));
    capy::run_async(ioc.get_executor())(client(ioc, port, ok));
    ioc.run();

    if (!ok) {
        std::fprintf(stderr, "corosio smoke test FAILED\n");
        return 1;
    }
    std::printf("corosio smoke test PASSED (port %u)\n", static_cast<unsigned>(port));
    return 0;
}

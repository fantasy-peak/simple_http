// HTTP/3 0-RTT client: one normal request to obtain a ticket, then a GET_0RTT
// request on a fresh connection. Prints machine-readable observations for the
// Python differential runner.
//
// The optional fourth argument switches to rejection mode: the runner replaces
// the server with a fresh process (different ticket keys) while this client
// sleeps, so the second request's early data is refused and the client must
// report ClientErrc::zero_rtt_rejected.

#include <simple_http/client/client.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>

namespace http = simple_http;
namespace capy = boost::capy;
namespace corosio = boost::corosio;

namespace {

capy::task<> run(http::Client &client, std::string url, bool expect_early, bool expect_reject, int &ok) {
    {
        auto [ec, response] = co_await client.get(url).send();
        if (ec) {
            std::printf("first_error=%s\n", ec.message().c_str());
            co_return;
        }
        // Flush: the runner watches this line live to swap the server while
        // this process sleeps, and stdout to a pipe is buffered.
        std::printf("first=%s\n", response.body.c_str());
        std::fflush(stdout);
    }
    // Give the NewSessionTicket time to arrive and cache. In rejection mode
    // this is also the window in which the runner swaps in a server whose
    // ticket keys do not match.
    const auto wait = expect_reject ? std::chrono::milliseconds{15000} : std::chrono::milliseconds{1200};
    co_await corosio::delay(wait);

    auto [ec, response] = co_await client.get_zero_rtt(url).send();
    if (expect_reject) {
        if (http::is_client_error(ec, http::ClientErrc::zero_rtt_rejected)) {
            std::printf("second=rejected\n");
            ok = 1;
        } else if (ec) {
            std::printf("second_error=%s\n", ec.message().c_str());
        } else {
            // An accepted early request and a plain 1-RTT fallback both
            // complete without an error.
            std::printf("second=%s used_zero_rtt=%d\n", response.body.c_str(), response.used_zero_rtt ? 1 : 0);
        }
        co_return;
    }
    if (ec) {
        std::printf("second_error=%s\n", ec.message().c_str());
        co_return;
    }
    std::printf("second=%s\n", response.body.c_str());
    std::printf("used_zero_rtt=%d\n", response.used_zero_rtt ? 1 : 0);
    const bool early_ok = response.used_zero_rtt && response.body == "early";
    const bool normal_ok = !response.used_zero_rtt && response.body == "normal";
    ok = (expect_early ? early_ok : normal_ok) ? 1 : 0;
}

} // namespace

int main(int argc, char **argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: client <url> [expect_early=1] [client_zero_rtt=1] [expect_reject=0]\n");
        return 2;
    }
    const std::string url = argv[1];
    const bool expect_early = argc > 2 ? std::atoi(argv[2]) != 0 : true;
    const bool client_zero_rtt = argc > 3 ? std::atoi(argv[3]) != 0 : true;
    const bool expect_reject = argc > 4 ? std::atoi(argv[4]) != 0 : false;

    corosio::io_context context{1};
    http::ClientConfig config;
    config.default_version = http::HttpVersionPolicy::Http3;
    config.h3_enable_zero_rtt = client_zero_rtt;
    config.verify_peer = false;
    http::Client client{context, config};

    int ok = 0;
    capy::run_async(context.get_executor())(run(client, url, expect_early, expect_reject, ok));
    context.run();
    return ok != 0 ? 0 : 1;
}

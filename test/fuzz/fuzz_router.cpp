// Router pattern/path fuzz target.
//
// Builds a pattern and a request path from the input bytes, exercises
// registration-time validation and trie matching, and dispatches one request.
// No I/O or network is touched.

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include <simple_http/core/async_types.h>
#include <simple_http/core/http_status.h>
#include <simple_http/http/request.h>
#include <simple_http/http/response.h>
#include <simple_http/http/router.h>

using namespace simple_http;

namespace {

class NullSink final : public simple_http::ResponseSink {
  public:
    capy::task<Error> send_head(int, Headers, std::optional<std::size_t>, bool) override { co_return Error{}; }
    capy::task<Error> write_body(std::string_view) override { co_return Error{}; }
    capy::task<Error> finish_body(std::string_view) override { co_return Error{}; }
    [[nodiscard]] bool head_request() const noexcept override { return false; }
    [[nodiscard]] bool keep_alive() const noexcept override { return true; }
    void close_after() noexcept override {}
};

simple_http::Handler ok_handler() {
    return [](simple_http::Request &, simple_http::Response &res) -> capy::task<void> {
        res.status(simple_http::status::ok);
        co_await res.send("ok");
    };
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t *data, std::size_t size) {
    using namespace simple_http;
    if (size == 0 || size > (1u << 14)) {
        return 0;
    }

    static constexpr std::string_view pattern_tokens[] = {
        "a", "b", "{id}", "{*rest}", "{tail...}", "{$}", "{}", "{bad", "a{", ".", "*", "//",
    };
    static constexpr std::string_view path_tokens[] = {"a", "b", "c", "", "{id}", ".", "..", "%2e", "%2F", "x y"};

    std::size_t pos = 0;
    std::string pattern = "/";
    const std::size_t pattern_parts = 1 + (data[pos++] % 5);
    for (std::size_t i = 0; i < pattern_parts && pos < size; ++i) {
        const std::uint8_t byte = data[pos++];
        pattern.append(pattern_tokens[byte % (sizeof(pattern_tokens) / sizeof(pattern_tokens[0]))]);
        if (i + 1 < pattern_parts) {
            pattern.push_back('/');
        }
    }

    Router router;
    try {
        router.get(pattern, ok_handler());
    } catch (const std::exception &) {
        // Invalid or conflicting patterns are rejected at registration.
    }
    try {
        router.get("/a/{id}", ok_handler());
        router.route_regex(Method::Get, "/re/.*", ok_handler());
    } catch (const std::exception &) {
    }

    std::string path = "/";
    const std::size_t path_parts = 1 + (pos < size ? data[pos++] % 6 : 0);
    for (std::size_t i = 0; i < path_parts && pos < size; ++i) {
        const std::uint8_t byte = data[pos++];
        path.append(path_tokens[byte % (sizeof(path_tokens) / sizeof(path_tokens[0]))]);
        if (i + 1 < path_parts) {
            path.push_back('/');
        }
    }

    Headers headers;
    if (pos < size && (data[pos] & 1u) != 0) {
        headers.add("x-fuzz", "1");
    }
    Request request(Method::Get, "GET", Version::Http11, path, std::move(headers), Body(Body::Reader{}), "", true,
                    false, nullptr, nullptr);
    auto sink = std::make_shared<NullSink>();
    Response response(*sink, false);
    corosio::io_context context(1);
    auto dispatch_task = [&]() -> capy::task<void> { co_await router.dispatch(request, response); };
    capy::run_async(context.get_executor())(dispatch_task());
    context.run();
    return 0;
}

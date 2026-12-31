#pragma once

// Shared doubles for the coroutine unit tests: a recording ResponseSink, Body
// factories, a Router/middleware driver and a one-shot coroutine runner. Kept
// out of test_*.cpp so the glob does not build it.

#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <simple_http/core/async_types.h>
#include <simple_http/core/http_method.h>
#include <simple_http/http/body.h>
#include <simple_http/http/request.h>
#include <simple_http/http/response.h>
#include <simple_http/http/router.h>
#include <simple_http/proto/headers.h>

namespace simple_http::coro_test {

// Records what reached the engine sink. content_length is the framing length
// passed to send_head (not a header the handler wrote); it is also copied into
// last_headers so assertions can read it either way.
class CaptureSink final : public ResponseSink {
  public:
    int last_status = 0;
    Headers last_headers;
    std::string last_body;
    std::vector<std::string> chunks;
    std::optional<std::size_t> content_length;
    bool sent_bodyless = false;
    bool begun = false;
    bool finished = false;
    bool closed = false;
    bool head = false;

    capy::task<Error> send_head(int status, Headers headers, std::optional<std::size_t> length,
                                bool bodyless) override {
        last_status = status;
        last_headers = std::move(headers);
        content_length = length;
        sent_bodyless = bodyless;
        begun = true;
        if (length.has_value() && !last_headers.contains("content-length")) {
            last_headers.add_lower("content-length", std::to_string(*length));
        }
        co_return Error{};
    }
    capy::task<Error> write_body(std::string_view data) override {
        last_body.append(data);
        chunks.emplace_back(data);
        co_return Error{};
    }
    capy::task<Error> finish_body(std::string_view last) override {
        if (!last.empty()) {
            last_body.append(last);
            chunks.emplace_back(last);
        }
        finished = true;
        co_return Error{};
    }
    [[nodiscard]] bool head_request() const noexcept override { return head; }
    [[nodiscard]] bool keep_alive() const noexcept override { return !closed; }
    void close_after() noexcept override { closed = true; }

    [[nodiscard]] std::string header(std::string_view name) const {
        const auto value = last_headers.get(name);
        return value.has_value() ? std::string(*value) : std::string{};
    }
    [[nodiscard]] bool has_header(std::string_view name) const { return last_headers.contains(name); }
};

// A one-chunk body; the second read reports EOF.
inline Body body_from(std::string wire) {
    struct State {
        std::string data;
        bool sent{false};
    };
    auto state = std::make_shared<State>(State{std::move(wire), false});
    return Body([state]() -> capy::task<Result<ReadResult>> {
        if (state->sent) {
            co_return Result<ReadResult>{Error{}, ReadResult::end()};
        }
        state->sent = true;
        co_return Result<ReadResult>{Error{}, ReadResult::chunk(std::move(state->data))};
    });
}

// A body that yields each string in order, then EOF.
inline Body body_chunks(std::vector<std::string> chunks) {
    auto state = std::make_shared<std::vector<std::string>>(std::move(chunks));
    auto index = std::make_shared<std::size_t>(0);
    return Body([state, index]() -> capy::task<Result<ReadResult>> {
        if (*index >= state->size()) {
            co_return Result<ReadResult>{Error{}, ReadResult::end()};
        }
        co_return Result<ReadResult>{Error{}, ReadResult::chunk(std::move((*state)[(*index)++]))};
    });
}

// A body that yields `wire` and then fails with `error`.
inline Body body_then_error(std::string wire, Error error) {
    struct State {
        std::string data;
        std::size_t phase{0};
        Error error;
    };
    auto state = std::make_shared<State>(State{std::move(wire), 0, error});
    return Body([state]() -> capy::task<Result<ReadResult>> {
        if (state->phase == 0) {
            state->phase = 1;
            co_return Result<ReadResult>{Error{}, ReadResult::chunk(std::move(state->data))};
        }
        if (state->phase == 1) {
            state->phase = 2;
            co_return Result<ReadResult>{state->error, ReadResult{}};
        }
        co_return Result<ReadResult>{state->error, ReadResult{}};
    });
}

inline std::shared_ptr<Request> make_request(std::string target, Method method = Method::Get,
                                             std::vector<std::pair<std::string, std::string>> fields = {},
                                             Body body = Body(Body::Reader{}), std::string peer = {},
                                             bool secure = false, const AppStateRegistry *app_state = nullptr,
                                             corosio::io_context *context = nullptr) {
    Headers headers;
    for (auto &[name, value] : fields) {
        headers.add(std::move(name), std::move(value));
    }
    return std::make_shared<Request>(method, std::string(to_string(method)), Version::Http11, std::move(target),
                                     std::move(headers), std::move(body), std::move(peer), false, secure, context,
                                     app_state);
}

inline void run_task(capy::task<> task) {
    corosio::io_context context(1);
    capy::run_async(context.get_executor())(std::move(task));
    context.run();
}

inline capy::task<> run_dispatch(Router &router, Request &req, Response &res) { co_await router.dispatch(req, res); }

inline std::shared_ptr<CaptureSink> dispatch(Router &router, std::shared_ptr<Request> req, bool head = false) {
    auto sink = std::make_shared<CaptureSink>();
    sink->head = head;
    Response res(*sink, head);
    run_task(run_dispatch(router, *req, res));
    return sink;
}

// Runs one middleware with an optional terminal handler.
inline std::shared_ptr<CaptureSink> run_middleware(Middleware mw, std::shared_ptr<Request> req, Handler terminal = {},
                                                   bool head = false) {
    auto sink = std::make_shared<CaptureSink>();
    sink->head = head;
    Response res(*sink, head);
    Request &request = *req;
    auto task = [&]() -> capy::task<> {
        Next next = [&]() -> capy::task<> {
            if (terminal) {
                co_await terminal(request, res);
            }
        };
        co_await mw(request, res, std::move(next));
    };
    run_task(task());
    return sink;
}

// The value of the last Set-Cookie field (a rolling cookie may precede a
// regenerated one; a browser applies the last).
inline std::string last_cookie_value(const CaptureSink &sink) {
    const auto values = sink.last_headers.get_all("set-cookie");
    if (values.empty()) {
        return {};
    }
    const std::string_view header = values.back();
    const auto eq = header.find('=');
    if (eq == std::string_view::npos) {
        return {};
    }
    const auto semi = header.find(';', eq + 1);
    return std::string{header.substr(eq + 1, semi == std::string_view::npos ? std::string_view::npos : semi - eq - 1)};
}

inline std::string cookie_value(std::string_view header) {
    const auto eq = header.find('=');
    if (eq == std::string_view::npos) {
        return {};
    }
    const auto semi = header.find(';', eq + 1);
    return std::string{header.substr(eq + 1, semi == std::string_view::npos ? std::string_view::npos : semi - eq - 1)};
}

} // namespace simple_http::coro_test

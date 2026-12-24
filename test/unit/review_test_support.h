#pragma once

// Doubles used by the regression tests that drive the real HTTP/1 and HTTP/2
// code paths over an in-memory byte stream. Not matched by the test_*.cpp glob,
// so it is compiled only where included.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <coroutine>
#include <cstddef>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

#include <boost/capy/buffers.hpp>
#include <boost/capy/ex/await_context.hpp>
#include <boost/capy/ex/run_async.hpp>
#include <boost/capy/ex/this_coro.hpp>
#include <boost/corosio/delay.hpp>

#include <boost/corosio/io_context.hpp>
#include <simple_http/client/client.h>
#include <simple_http/core/async_types.h>
#include <simple_http/core/http_method.h>
#include <simple_http/http/body.h>
#include <simple_http/http/request.h>
#include <simple_http/http/response.h>
#include <simple_http/http/router.h>
#include <simple_http/proto/headers.h>

namespace simple_http::review_test {

// A byte stream backed by memory. Reads suspend and re-post, so the connection
// coroutine interleaves with handler coroutines exactly as it would on a socket;
// `max_read` forces one frame (or header) per read when a test needs that.
class ScriptedStream {
  public:
    ScriptedStream() = default;
    ScriptedStream(const ScriptedStream &) = delete;
    ScriptedStream &operator=(const ScriptedStream &) = delete;
    ScriptedStream(ScriptedStream &&) = default;
    ScriptedStream &operator=(ScriptedStream &&) = default;
    ~ScriptedStream() {
        if (destroyed) {
            destroyed->store(true);
        }
    }

    std::string in;
    std::shared_ptr<std::string> out = std::make_shared<std::string>();
    bool eof_is_clean = true;
    std::size_t max_read = std::numeric_limits<std::size_t>::max();
    // Recorded by read_some: call count and how much had been written to `out`
    // before the first read (used to prove flow control is observed before the
    // whole upload is pushed out).
    std::shared_ptr<std::size_t> read_calls = std::make_shared<std::size_t>(0);
    std::shared_ptr<std::size_t> bytes_before_first_read = std::make_shared<std::size_t>(0);
    std::shared_ptr<std::size_t> bytes_read = std::make_shared<std::size_t>(0);

    // Reads with an empty input park (without EOF) while this is true. Used to
    // keep a connection alive while a handler is parked.
    std::shared_ptr<std::atomic<bool>> hold_reads = std::make_shared<std::atomic<bool>>(false);
    // Once this many bytes have been read, reads wait until `out` reaches
    // `read_after_out_bytes`. Lets a test deliver a request head first, then
    // hold the next frame (e.g. RST_STREAM) until the handler parks on flow
    // control.
    std::shared_ptr<std::size_t> read_gate_after_bytes;
    std::shared_ptr<std::size_t> read_after_out_bytes;
    // When non-null and false, writes park until it becomes true.
    std::shared_ptr<std::atomic<bool>> write_gate;
    // At most this many bytes are accepted per write_some (capy::write loops);
    // `write_delay` is awaited before each call so a test can model a slow but
    // progressing peer whose total transfer outlives one write_byte_timeout.
    std::size_t max_write = std::numeric_limits<std::size_t>::max();
    std::chrono::milliseconds write_delay{0};
    // Counts write_some calls. When write_gate_after_calls is set, calls with
    // an index >= the value park, isolating one write in a multi-write setup
    // (e.g. preface/SETTINGS/request HEADERS).
    std::shared_ptr<std::size_t> write_calls = std::make_shared<std::size_t>(0);
    std::shared_ptr<std::size_t> write_gate_after_calls;
    // When set, writes fail with connection_reset.
    std::shared_ptr<std::atomic<bool>> write_fail;
    // When non-zero, a DATA frame for this stream id parks before writing
    // (holding the HTTP/2 client's write lock in the calling coroutine).
    std::shared_ptr<std::atomic<std::uint32_t>> block_data_stream_id = std::make_shared<std::atomic<std::uint32_t>>(0);
    // Bytes appended here are picked up by the next read, so a test can feed a
    // second request after the session has taken ownership of the stream.
    std::shared_ptr<std::string> feed = std::make_shared<std::string>();
    // Models corosio's stream.cancel(): blocked reads/writes abort.
    std::shared_ptr<std::atomic<bool>> cancel_requested = std::make_shared<std::atomic<bool>>(false);
    // Set by the destructor; write_impl records whether it observed destruction
    // before writing (proves the connection owns the stream across cancellation).
    std::shared_ptr<std::atomic<bool>> destroyed = std::make_shared<std::atomic<bool>>(false);
    std::shared_ptr<std::atomic<bool>> writer_saw_destroyed = std::make_shared<std::atomic<bool>>(false);
    std::shared_ptr<std::atomic<bool>> writer_exited = std::make_shared<std::atomic<bool>>(false);

    void cancel() noexcept { cancel_requested->store(true); }

    struct ShutdownOp {
        bool await_ready() const noexcept { return true; }
        void await_suspend(std::coroutine_handle<>, capy::await_context const * = nullptr) const noexcept {}
        std::error_code await_resume() const noexcept { return {}; }
    };

    capy::task<std::tuple<std::error_code, std::size_t>> read_some(capy::mutable_buffer buf) {
        return read_impl({buf});
    }
    capy::task<std::tuple<std::error_code, std::size_t>> read_some(std::span<capy::mutable_buffer const> bufs) {
        return read_impl(std::vector<capy::mutable_buffer>(bufs.begin(), bufs.end()));
    }
    capy::task<std::tuple<std::error_code, std::size_t>> write_some(capy::const_buffer buf) {
        return write_impl({buf});
    }
    capy::task<std::tuple<std::error_code, std::size_t>> write_some(std::span<capy::const_buffer const> bufs) {
        return write_impl(std::vector<capy::const_buffer>(bufs.begin(), bufs.end()));
    }
    // capy::write forwards a sliced sequence rather than a span; accept any
    // ConstBufferSequence, like the corosio streams do.
    template <capy::ConstBufferSequence Buffers>
    capy::task<std::tuple<std::error_code, std::size_t>> write_some(Buffers bufs) {
        return write_impl(std::vector<capy::const_buffer>(bufs.begin(), bufs.end()));
    }
    ShutdownOp shutdown() { return {}; }

  private:
    void note_read() {
        if ((*read_calls)++ == 0) {
            *bytes_before_first_read = out->size();
        }
    }

    capy::task<std::tuple<std::error_code, std::size_t>> read_impl(std::vector<capy::mutable_buffer> bufs) {
        note_read();
        if (in.empty() && feed && !feed->empty()) {
            in.swap(*feed);
        }
        for (;;) {
            if (in.empty() && feed && !feed->empty()) {
                in.swap(*feed);
            }
            if (cancel_requested->load()) {
                co_return std::tuple<std::error_code, std::size_t>{make_error_code(std::errc::operation_canceled), 0};
            }
            const bool hold = hold_reads && hold_reads->load() && in.empty();
            const bool gate = read_after_out_bytes && read_gate_after_bytes && *bytes_read >= *read_gate_after_bytes &&
                              out->size() < *read_after_out_bytes;
            if (!hold && !gate) {
                break;
            }
            if ((co_await capy::this_coro::stop_token).stop_requested()) {
                co_return std::tuple<std::error_code, std::size_t>{make_error_code(std::errc::operation_canceled), 0};
            }
            co_await corosio::delay(std::chrono::milliseconds{1});
        }
        // One executor turn per read: the old awaitable always posted, which is
        // what lets dispatch/writer coroutines interleave with a preloaded stream.
        co_await corosio::delay(std::chrono::milliseconds{1});
        if (in.empty() && feed && !feed->empty()) {
            in.swap(*feed);
        }
        if (in.empty()) {
            if (eof_is_clean) {
                co_return std::tuple<std::error_code, std::size_t>{std::error_code{}, 0};
            }
            co_return std::tuple<std::error_code, std::size_t>{make_error_code(std::errc::connection_reset), 0};
        }
        std::size_t total = 0;
        for (const auto buf : bufs) {
            const std::size_t budget = max_read - std::min(max_read, total);
            const std::size_t n = std::min({buf.size(), in.size(), budget});
            if (n == 0) {
                break;
            }
            std::memcpy(buf.data(), in.data(), n);
            in.erase(0, n);
            total += n;
        }
        *bytes_read += total;
        co_return std::tuple<std::error_code, std::size_t>{std::error_code{}, total};
    }

    capy::task<std::tuple<std::error_code, std::size_t>> write_impl(std::vector<capy::const_buffer> bufs) {
        auto destroyed_flag = destroyed; // survives a (buggy) stream destruction
        struct ExitFlag {
            std::shared_ptr<std::atomic<bool>> flag;
            ~ExitFlag() {
                if (flag) {
                    flag->store(true);
                }
            }
        } exit_flag{writer_exited};
        const std::size_t call_index = (*write_calls)++;
        const auto gated = [&] {
            return (write_gate && !write_gate->load()) ||
                   (write_gate_after_calls && call_index >= *write_gate_after_calls);
        };
        while (gated()) {
            if (cancel_requested->load() || (co_await capy::this_coro::stop_token).stop_requested()) {
                co_return std::tuple<std::error_code, std::size_t>{make_error_code(std::errc::operation_canceled), 0};
            }
            co_await corosio::delay(std::chrono::milliseconds{1});
        }
        if (destroyed_flag->load()) {
            writer_saw_destroyed->store(true);
        }
        if (cancel_requested->load()) {
            co_return std::tuple<std::error_code, std::size_t>{make_error_code(std::errc::operation_canceled), 0};
        }
        if (write_fail && write_fail->load()) {
            co_return std::tuple<std::error_code, std::size_t>{make_error_code(std::errc::connection_reset), 0};
        }
        if (block_data_stream_id) {
            const std::uint32_t blocked = block_data_stream_id->load();
            if (blocked != 0 && !bufs.empty() && bufs[0].size() >= 9) {
                const auto *p = static_cast<const unsigned char *>(bufs[0].data());
                const std::uint32_t id = (static_cast<std::uint32_t>(p[5] & 0x7fU) << 24) |
                                         (static_cast<std::uint32_t>(p[6]) << 16) |
                                         (static_cast<std::uint32_t>(p[7]) << 8) | p[8];
                if (p[3] == 0 && id == blocked) {
                    while (block_data_stream_id->load() == blocked) {
                        if (cancel_requested->load() || (co_await capy::this_coro::stop_token).stop_requested()) {
                            co_return std::tuple<std::error_code, std::size_t>{
                                make_error_code(std::errc::operation_canceled), 0};
                        }
                        co_await corosio::delay(std::chrono::milliseconds{1});
                    }
                }
            }
        }
        if (write_delay.count() > 0) {
            co_await corosio::delay(write_delay);
        }
        // Real socket writes abort when the interposed stop token fires (this
        // is what lets corosio::timeout interrupt a parked write).
        if ((co_await capy::this_coro::stop_token).stop_requested()) {
            co_return std::tuple<std::error_code, std::size_t>{make_error_code(std::errc::operation_canceled), 0};
        }
        std::size_t total = 0;
        std::size_t remaining = max_write;
        for (const auto buf : bufs) {
            const std::size_t n = std::min(buf.size(), remaining);
            if (n == 0) {
                break;
            }
            out->append(static_cast<const char *>(buf.data()), n);
            total += n;
            remaining -= n;
        }
        co_return std::tuple<std::error_code, std::size_t>{std::error_code{}, total};
    }
};

// Runs a task to completion on a private single-threaded context and returns its
// result (model A: one thread, one context).
template <class T> T run_result(capy::task<T> task) {
    corosio::io_context context{1};
    std::optional<T> out;
    auto wrapper = [&out, &task]() -> capy::task<> {
        out.emplace(co_await std::move(task));
        co_return;
    };
    auto body = wrapper();
    capy::run_async(context.get_executor())(std::move(body));
    context.run();
    if (!out.has_value()) {
        throw std::runtime_error("task did not produce a result");
    }
    return std::move(*out);
}

inline void run_void(capy::task<> task) {
    corosio::io_context context{1};
    capy::run_async(context.get_executor())(std::move(task));
    context.run();
}

// Runs one server session under a watchdog. Cancellation goes through the
// task's stop token, so a read parked in ScriptedStream unwinds before the
// context is stopped (a bare stop would leak the suspended coroutine frame).
inline void run_session_watched(corosio::io_context &context, std::chrono::milliseconds grace, capy::task<> session) {
    std::stop_source stop;
    capy::run_async(context.get_executor(), stop.get_token())(std::move(session));
    auto watchdog = [&context, &stop, grace]() -> capy::task<> {
        co_await corosio::delay(grace);
        stop.request_stop();
        co_await corosio::delay(std::chrono::milliseconds{20});
        context.stop();
    };
    capy::run_async(context.get_executor())(watchdog());
    context.run();
}

class CaptureSink final : public ResponseSink {
  public:
    int status = 0;
    Headers headers;
    std::string body;
    std::optional<std::size_t> content_length;
    bool started = false;
    bool finished = false;
    bool closed = false;
    bool head = false;

    capy::task<Error> send_head(int status_code, Headers fields, std::optional<std::size_t> length, bool) override {
        status = status_code;
        headers = std::move(fields);
        content_length = length;
        started = true;
        co_return Error{};
    }
    capy::task<Error> write_body(std::string_view data) override {
        body.append(data);
        co_return Error{};
    }
    capy::task<Error> finish_body(std::string_view last) override {
        body.append(last);
        finished = true;
        co_return Error{};
    }
    bool head_request() const noexcept override { return head; }
    bool keep_alive() const noexcept override { return !closed; }
    void close_after() noexcept override { closed = true; }
};

inline std::shared_ptr<Request> make_request(std::string target, Method method,
                                             std::vector<std::pair<std::string, std::string>> fields = {}) {
    Headers headers;
    for (auto &[name, value] : fields) {
        headers.add(std::move(name), std::move(value));
    }
    return std::make_shared<Request>(method, std::string(to_string(method)), Version::Http11, std::move(target),
                                     std::move(headers), Body(Body::Reader{}), "", false, false, nullptr, nullptr);
}

inline std::shared_ptr<CaptureSink> dispatch(Router &router, std::shared_ptr<Request> request) {
    auto sink = std::make_shared<CaptureSink>();
    Response response(*sink, false);
    auto body = [&]() -> capy::task<> { co_await router.dispatch(*request, response); };
    auto task = body();
    run_void(std::move(task));
    return sink;
}

inline std::string h2_frame_header(std::uint32_t length, std::uint8_t type, std::uint8_t flags, std::uint32_t id) {
    std::string frame(9, '\0');
    frame[0] = static_cast<char>((length >> 16) & 0xff);
    frame[1] = static_cast<char>((length >> 8) & 0xff);
    frame[2] = static_cast<char>(length & 0xff);
    frame[3] = static_cast<char>(type);
    frame[4] = static_cast<char>(flags);
    frame[5] = static_cast<char>((id >> 24) & 0x7f);
    frame[6] = static_cast<char>((id >> 16) & 0xff);
    frame[7] = static_cast<char>((id >> 8) & 0xff);
    frame[8] = static_cast<char>(id & 0xff);
    return frame;
}

inline std::string h2_frame(std::uint8_t type, std::uint8_t flags, std::uint32_t id, std::string_view payload) {
    std::string frame = h2_frame_header(static_cast<std::uint32_t>(payload.size()), type, flags, id);
    frame.append(payload);
    return frame;
}

} // namespace simple_http::review_test

#pragma once

// The client's request/response model (C++17 token-only port).
//
// The response side mirrors the server's: async_read_head() gives the status
// and headers, then async_read() yields body chunks until one reports
// end-of-body (the same ReadResult the server's Body uses). Whichever runs
// first parses and caches the head. Failures are error codes on the completion,
// so the caller's token decides whether they become values or exceptions.
//
// Version collapsing works as on the server: the caller never branches on
// HTTP/1.1 vs HTTP/2. HTTP/1.1 sessions serve one exchange at a time; HTTP/2
// sessions multiplex.

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "../core/asio_compat.h"
#include "../core/base64.h"
#include "../core/compat.h"
#include "../core/http_field.h"
#include "../core/http_method.h"
#include "../core/result.h"
#include "../core/types.h"
#include "../proto/body.h"
#include "../proto/headers.h"
#include "../proto/request.h"
#include "../proto/response_writer.h" // WriteCompletion
#include "client_config.h"

namespace simple_http::detail {

// A FIFO of body chunks, shared by the h2 and h3 client sessions.
//
// std::deque allocates its node map in the default constructor even when empty,
// which showed up as several allocations per stream; a vector with a read cursor
// allocates only once a chunk is actually queued. `begin()`/`end()` expose the
// live (unconsumed) range for the nghttp3 read callback.
//
// Do NOT use this for a queue whose elements' addresses are handed to an
// external consumer (e.g. nghttp3_vec). Growing the vector reallocates and moves
// the std::strings, and an SSO string's data() moves with the object, so a
// pointer taken before the push can dangle. h3_client's out_q therefore stays a
// std::deque; only queues read through begin()/end() or front() (in_queue) may
// use this.
class StringQueue {
  public:
    void push_back(std::string value) { m_items.push_back(std::move(value)); }
    template <typename... Args> void emplace_back(Args &&...args) { m_items.emplace_back(std::forward<Args>(args)...); }
    [[nodiscard]] bool empty() const { return m_head >= m_items.size(); }
    [[nodiscard]] std::size_t size() const { return m_items.size() - m_head; }
    std::string &front() { return m_items[m_head]; }
    const std::string &front() const { return m_items[m_head]; }
    void pop_front() {
        ++m_head;
        if (m_head == m_items.size()) {
            m_items.clear();
            m_head = 0;
        } else if (m_head >= 32 && m_head * 2 >= m_items.size()) {
            m_items.erase(m_items.begin(), m_items.begin() + static_cast<std::ptrdiff_t>(m_head));
            m_head = 0;
        }
    }
    void clear() {
        m_items.clear();
        m_head = 0;
    }

    using iterator = std::vector<std::string>::iterator;
    using const_iterator = std::vector<std::string>::const_iterator;
    iterator begin() { return m_items.begin() + static_cast<std::ptrdiff_t>(m_head); }
    iterator end() { return m_items.end(); }
    const_iterator begin() const { return m_items.begin() + static_cast<std::ptrdiff_t>(m_head); }
    const_iterator end() const { return m_items.end(); }

  private:
    std::vector<std::string> m_items;
    std::size_t m_head{0};
};

// Response field syntax shared by the h2 and h3 clients. RFC 9110 §5.5/§5.6.2
// applies through RFC 9113 §8.2.1 and RFC 9114 §4.1.2: a field value must not
// carry CR/LF/NUL and must not lead or trail with SP/HTAB, and a regular field
// name must be a lowercase HTTP token (pseudo-headers are the caller's job).
inline bool valid_response_field(std::string_view name, std::string_view value) noexcept {
    return !contains_ctl(name) && !contains_ctl(value) && !has_leading_or_trailing_ws(value);
}

inline bool valid_response_field_name(std::string_view name) noexcept {
    if (!is_http_token(name)) {
        return false;
    }
    for (char c : name) {
        if (c >= 'A' && c <= 'Z') {
            return false;
        }
    }
    return true;
}

// Request field syntax used when serializing an outbound message: a token name
// and a value with no CR/LF/NUL. is_http_token already rejects control bytes in
// the name.
inline bool valid_request_field(std::string_view name, std::string_view value) noexcept {
    return is_http_token(name) && !contains_ctl(value);
}

// RFC 9110 §15: status-code is exactly three digits. 100..599 are the defined
// classes; 600..999 are reserved and undefined. A client is lenient about the
// latter: Go's net/http ReadResponse accepts the whole three-digit range
// 100..999, and the differential suite pins that behaviour, so simple_http's
// clients accept it too. 0 is the callers' "malformed / no status seen"
// sentinel.
inline int parse_response_status(std::string_view value) noexcept {
    if (value.size() != 3) {
        return 0;
    }
    int status = 0;
    for (char c : value) {
        if (c < '0' || c > '9') {
            return 0;
        }
        status = status * 10 + (c - '0');
    }
    return (status >= 100 && status <= 999) ? status : 0;
}

// The response head, as async_read_head() returns it.
struct ResponseHead {
    int status{0};
    Version version{Version::Http11};
    Headers headers;
    bool bodyless{false};
    bool uncompressed{false};
    // The request was sent as HTTP/3 0-RTT and the server accepted it.
    bool used_0rtt{false};

    std::optional<std::string_view> header(std::string_view name) const { return headers.get(name); }
};

enum class StreamState : int {
    Open = 0,
    Eof,
    Reset,
    Disconnect,
    Failed,
};

struct StreamOutcome {
    std::atomic<int> state{static_cast<int>(StreamState::Open)};
    error_code ec;

    StreamState get() const { return static_cast<StreamState>(state.load(std::memory_order_acquire)); }

    void set(StreamState s, error_code e = {}) {
        if (state.load(std::memory_order_relaxed) != static_cast<int>(StreamState::Open))
            return;
        ec = std::move(e);
        state.store(static_cast<int>(s), std::memory_order_release);
    }

    error_code to_error() const { return ec ? ec : make_error_code(client_errc::session_closed); }
};

inline result<ReadResult> outcome_result(const StreamOutcome &outcome) {
    switch (outcome.get()) {
    case StreamState::Eof:
        return ReadResult::end();
    case StreamState::Reset:
        // Preserve the recorded cause: RST_STREAM(REFUSED_STREAM) is retryable,
        // a plain reset is not. Only fall back when no code was stored.
        return outcome.ec ? outcome.ec : make_error_code(client_errc::stream_reset);
    case StreamState::Disconnect:
        return make_error_code(asio::error::connection_reset);
    case StreamState::Failed:
        return outcome.to_error();
    case StreamState::Open:
    default:
        return make_error_code(client_errc::session_closed);
    }
}

inline error_code outcome_error(const StreamOutcome &outcome) {
    switch (outcome.get()) {
    case StreamState::Reset:
        return outcome.ec ? outcome.ec : make_error_code(client_errc::stream_reset);
    case StreamState::Disconnect:
        return make_error_code(asio::error::connection_reset);
    case StreamState::Failed:
        return outcome.to_error();
    case StreamState::Eof:
        return make_error_code(client_errc::protocol_error);
    case StreamState::Open:
    default:
        return make_error_code(client_errc::session_closed);
    }
}

using ReadCompletion = asio::any_completion_handler<void(error_code, ReadResult)>;
using OpenCompletion = asio::any_completion_handler<void(error_code, std::shared_ptr<class ClientStream>)>;

class ClientSession;

// A request that may be submitted as soon as the HTTP/3 0-RTT write keys are
// installed, before the handshake completes. The dial continuation checks
// `submitted`: when true the session already opened the stream and will invoke
// `done` itself; when false the caller falls back to open_stream() after the
// handshake.
struct EarlyOpen {
    std::shared_ptr<Request> request;
    OpenCompletion done;
    bool submitted{false};
};

// One request/response exchange. Completion signatures:
//   async_write / async_finish / async_finish_trailers / async_cancel -> void(error_code)
//   async_read -> void(error_code, ReadResult)
//   async_read_head -> void(error_code, ResponseHead)
class ClientStream {
  public:
    virtual ~ClientStream() { run_destroy_hook(); }

    void run_destroy_hook() {
        if (m_destroy_hook_fired.exchange(true, std::memory_order_acq_rel))
            return;
        if (m_on_destroy)
            m_on_destroy();
    }

    void set_on_destroy(std::function<void()> cb) { m_on_destroy = std::move(cb); }

    void set_gate_token(std::shared_ptr<void> tok) { m_gate_token = std::move(tok); }
    const std::shared_ptr<void> &gate_token() const { return m_gate_token; }

    // --- request side ---
    template <typename Token> auto async_write(std::string data, Token &&token) {
        auto initiation = [this, data = std::move(data)](auto handler) mutable {
            write(std::move(data), std::move(handler));
        };
        return asio::async_initiate<Token, void(error_code)>(
            detail::make_executor_initiation(std::move(initiation), head_executor()), token);
    }
    template <typename Token> auto async_finish(std::string data, Token &&token) {
        auto initiation = [this, data = std::move(data)](auto handler) mutable {
            finish(std::move(data), std::move(handler));
        };
        return asio::async_initiate<Token, void(error_code)>(
            detail::make_executor_initiation(std::move(initiation), head_executor()), token);
    }
    template <typename Token> auto async_finish_trailers(Headers trailers, Token &&token) {
        auto initiation = [this, trailers = std::move(trailers)](auto handler) mutable {
            finish_trailers(std::move(trailers), std::move(handler));
        };
        return asio::async_initiate<Token, void(error_code)>(
            detail::make_executor_initiation(std::move(initiation), head_executor()), token);
    }

    // --- response side ---
    template <typename Token> auto async_read_head(Token &&token) {
        return asio::async_compose<Token, void(error_code, ResponseHead)>(ReadHeadOp{*this, false}, token,
                                                                          head_executor());
    }

    // Buffered-send variant: the caller consumes the head and never reads the
    // stream's cached copy, so the head is moved out instead of copied. This
    // removes a header-vector + string copy per exchange.
    template <typename Token> auto async_read_head_take(Token &&token) {
        return asio::async_compose<Token, void(error_code, ResponseHead)>(ReadHeadOp{*this, true}, token,
                                                                          head_executor());
    }

    const ResponseHead &head() const { return m_head ? *m_head : m_no_head; }
    int status() const { return head().status; }

    [[nodiscard]] virtual const Headers &response_trailers() const noexcept { return m_trailers; }

    template <typename Token> auto async_read(Token &&token) {
        auto initiation = [this](auto handler) { read(std::move(handler)); };
        return asio::async_initiate<Token, void(error_code, ReadResult)>(
            detail::make_executor_initiation(std::move(initiation), head_executor()), token);
    }

    template <typename Token> auto async_read_all(std::size_t max_bytes, Token &&token) {
        return async_read_all(max_bytes, std::shared_ptr<void>{}, std::forward<Token>(token));
    }

    // `owner` keeps the object that owns this ClientStream (the public Stream
    // handle) alive for the whole read. The caller may drop its handle right
    // after starting the read; h2/h3 then deliver the next chunk later, from
    // the session, and a bare reference would call into freed memory.
    template <typename Token> auto async_read_all(std::size_t max_bytes, std::shared_ptr<void> owner, Token &&token) {
        return asio::async_compose<Token, void(error_code, std::string)>(ReadAllOp{*this, max_bytes, std::move(owner)},
                                                                         token, head_executor());
    }

    // --- state ---
    virtual bool finished() const = 0;
    virtual Version version() const = 0;
    virtual std::uint32_t id() const = 0;
    // The session that owns this stream. An HTTP/1.1 session returns itself
    // normally, or the HTTP/2 session after a successful h2c upgrade; the
    // Client uses it to refresh its cache entry once the stream is open.
    virtual std::shared_ptr<ClientSession> session() const = 0;
    // Set by the HTTP/3 session once the response head proves the exchange was
    // accepted 0-RTT. Other protocols never report it.
    virtual bool used_0rtt() const { return head().used_0rtt; }

    template <typename Token> auto async_cancel(Token &&token) {
        auto initiation = [this](auto handler) { cancel(std::move(handler)); };
        return asio::async_initiate<Token, void()>(
            detail::make_executor_initiation(std::move(initiation), head_executor()), token);
    }

    virtual void clear_head_cache() { reset_head(); }

    // True when a head has been published to this handle. Sessions use it to
    // deliver an interim 100 that arrived while a head read was parked, without
    // waiting for the final header block.
    bool head_ready() const { return m_head_ready; }

    // Token-level virtuals implemented by the session-specific stream.
    virtual void write(std::string data, WriteCompletion done) = 0;
    virtual void finish(std::string data, WriteCompletion done) = 0;
    virtual void finish_trailers(Headers trailers, WriteCompletion done) {
        (void)trailers;
        std::move(done)(make_error_code(client_errc::trailers_not_supported));
    }
    virtual void read(ReadCompletion done) = 0;
    virtual void cancel(WriteCompletion done) = 0;

    // Awaits and publishes the response head; runs on the session executor.
    // Public because decorators forward it through a ClientStream pointer.
    virtual void await_head(WriteCompletion done) = 0;
    virtual asio::any_io_executor head_executor() const = 0;

  protected:
    void set_head(ResponseHead head) {
        if (!m_head)
            m_head.emplace();
        *m_head = std::move(head);
        m_head_ready = true;
    }
    void reset_head() { m_head_ready = false; }
    void set_trailers(Headers trailers) { m_trailers = std::move(trailers); }

    const ResponseHead *head_ptr() const { return m_head ? &*m_head : nullptr; }

    // Moves the cached head out. Used only by async_read_head_take(): the plain
    // async_read_head() contract leaves the head readable through head().
    ResponseHead take_head() {
        m_head_ready = false;
        if (!m_head) {
            return ResponseHead{};
        }
        ResponseHead out = std::move(*m_head);
        m_head.reset();
        return out;
    }

  private:
    struct ReadHeadOp {
        ClientStream &stream;
        bool take{false};

        asio::any_io_executor get_executor() const noexcept { return stream.head_executor(); }

        template <typename Self> void complete_head(Self &self) {
            if (take) {
                self.complete(error_code{}, stream.take_head());
            } else {
                self.complete(error_code{}, *stream.head_ptr());
            }
        }

        template <typename Self> void operator()(Self &self, error_code ec = {}) {
            if (!started) {
                started = true;
                if (stream.head_ready()) {
                    complete_head(self);
                    return;
                }
                stream.await_head(WriteCompletion(std::move(self)));
                return;
            }
            if (ec) {
                self.complete(ec, ResponseHead{});
                return;
            }
            if (!stream.head_ptr()) {
                self.complete(make_error_code(client_errc::protocol_error), ResponseHead{});
                return;
            }
            complete_head(self);
        }
        bool started{false};
    };

    struct ReadAllOp {
        // A buffered read can complete synchronously and the session may hand
        // the next chunk over inline; yield periodically so one read-all does
        // not recurse once per chunk.
        static constexpr std::size_t kYieldAfter = 32;

        ReadAllOp(ClientStream &s, std::size_t max, std::shared_ptr<void> keep)
            : stream(s), max_bytes(max), owner(std::move(keep)) {}

        ClientStream &stream;
        std::size_t max_bytes;
        std::shared_ptr<void> owner;
        std::string out;
        bool started{false};
        std::size_t budget{kYieldAfter};

        asio::any_io_executor get_executor() const noexcept { return stream.head_executor(); }

        template <typename Self> void operator()(Self &self, error_code ec = {}, ReadResult chunk = {}) {
            if (!started) {
                started = true;
                stream.read(ReadCompletion(std::move(self)));
                return;
            }
            if (ec) {
                self.complete(ec, std::string{});
                return;
            }
            if (chunk.eof) {
                self.complete(error_code{}, std::move(out));
                return;
            }
            if (max_bytes != 0 && out.size() + chunk.data.size() > max_bytes) {
                // Release the stream instead of leaving it (and the unread DATA
                // it still owes connection-level flow control for) in the
                // session. A truncated large response used to hold the window
                // until the idle watchdog.
                stream.async_cancel(asio::detached);
                self.complete(make_error_code(client_errc::body_too_large), std::string{});
                return;
            }
            out.append(chunk.data);
            if (budget == 0) {
                ClientStream *next = &stream;
                budget = kYieldAfter;
                asio::post(stream.head_executor(),
                           [self = std::move(self), next]() mutable { next->read(ReadCompletion(std::move(self))); });
                return;
            }
            --budget;
            stream.read(ReadCompletion(std::move(self)));
        }
    };

    // Optional rather than shared_ptr: the head is only ever read on the
    // stream's executor, and one allocation per exchange is measurable on h2.
    std::optional<ResponseHead> m_head;
    bool m_head_ready{false};
    ResponseHead m_no_head{};
    Headers m_trailers;
    std::function<void()> m_on_destroy;
    std::atomic<bool> m_destroy_hook_fired{false};
    std::shared_ptr<void> m_gate_token;
};

class ClientSession {
  public:
    virtual ~ClientSession() = default;

    virtual void open_stream(std::shared_ptr<Request> request, OpenCompletion done) = 0;

    virtual bool alive() const = 0;
    virtual bool reusable() const = 0;
    virtual bool keepable() const = 0;
    virtual bool multiplexes() const = 0;
    // Whether an exchange is still in flight. A cached session that is merely
    // busy (H1) or draining (H2 after GOAWAY) must not be closed: the in-flight
    // request would fail with connection_reset. take_cached() uses this to dial
    // a throwaway connection instead.
    virtual bool has_active_exchange() const { return false; }
    virtual Version version() const = 0;
    // An HTTP/1.1 session built for `Http2Upgrade` can attempt the h2c
    // handshake; take_cached() uses this to decide whether the connection is
    // worth reusing for another upgrade request.
    virtual bool upgrade_capable() const { return false; }
    // HTTP/1.1 h2c upgrade only. open_stream() reads the response head itself
    // (to tell 101 from a normal fallback response) before returning, so the
    // Client's usual head-budget wrapper has not started yet. This carries the
    // per-request TTFB budget into that read. Other protocols ignore it.
    virtual void set_upgrade_head_timeout(std::chrono::milliseconds /*timeout*/) {}
    virtual std::string_view authority() const = 0;
    virtual asio::any_io_executor executor() const = 0;
    virtual void close() = 0;
};

} // namespace simple_http::detail

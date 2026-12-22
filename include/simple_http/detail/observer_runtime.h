#pragma once

// Internal glue that translates the small public observer seam into server
// exchange lifecycle events. Kept out of public headers' common path: only
// router/session translation units include it.

#include <chrono>
#include <cstdint>
#include <exception>
#include <memory>
#include <string_view>
#include <utility>

#include "simple_http/core/observer.h"
#include "simple_http/request.h"
#include "simple_http/response.h"

namespace simple_http::detail {

struct ServerObservationState;

class ObservingResponseSink final : public ForwardingSink {
  public:
    ObservingResponseSink(ResponseSink &inner, ServerObservationState &state) noexcept
        : ForwardingSink(inner), m_state(&state) {}

    capy::task<Error> send_head(int status, Headers headers, std::optional<std::size_t> content_length,
                                bool bodyless) override;
    capy::task<Error> send_head(int status, Headers headers, std::optional<std::size_t> content_length, bool bodyless,
                                const Headers &trailers) override;
    capy::task<Error> write_body(std::string_view data) override;
    capy::task<Error> finish_body(std::string_view last) override;
    capy::task<Error> finish_body(std::string_view last, Headers trailers) override;

  private:
    ServerObservationState *m_state;
};

struct ServerObservationState {
    std::shared_ptr<ServerObserver> observer;
    ServerExchangeInfo info;
    ServerExchangeResult result;
    std::shared_ptr<ObservingResponseSink> sink;
    ResponseSink *original_sink = nullptr;
    bool active = false;
    bool finished = false;
    bool wants_body_events = false;

    void note_head(int status, const Error &ec) {
        result.status = status;
        if (ec && !result.write_error) {
            result.write_error = ec;
        }
    }

    void note_write(std::size_t n, const Error &ec) {
        if (ec) {
            if (!result.write_error) {
                result.write_error = ec;
            }
            return;
        }
        if (n == 0) {
            return;
        }
        result.response_body_bytes += n;
        if (wants_body_events && observer) {
            try {
                observer->on_response_write(info, n);
            } catch (...) {
            }
        }
    }

    void note_request_bytes(Error ec, std::size_t n) {
        if (ec) {
            if (!result.read_error) {
                result.read_error = ec;
            }
            return;
        }
        if (n == 0) {
            return;
        }
        result.request_body_bytes += n;
        if (wants_body_events && observer) {
            try {
                observer->on_request_body_read(info, n);
            } catch (...) {
            }
        }
    }
};

inline capy::task<Error> ObservingResponseSink::send_head(int status, Headers headers,
                                                          std::optional<std::size_t> content_length, bool bodyless) {
    const Error ec = co_await m_inner.send_head(status, std::move(headers), content_length, bodyless);
    m_state->note_head(status, ec);
    co_return ec;
}

inline capy::task<Error> ObservingResponseSink::send_head(int status, Headers headers,
                                                          std::optional<std::size_t> content_length, bool bodyless,
                                                          const Headers &trailers) {
    const Error ec = co_await m_inner.send_head(status, std::move(headers), content_length, bodyless, trailers);
    m_state->note_head(status, ec);
    co_return ec;
}

inline capy::task<Error> ObservingResponseSink::write_body(std::string_view data) {
    const Error ec = co_await m_inner.write_body(data);
    m_state->note_write(data.size(), ec);
    co_return ec;
}

inline capy::task<Error> ObservingResponseSink::finish_body(std::string_view last) {
    const Error ec = co_await m_inner.finish_body(last);
    m_state->note_write(last.size(), ec);
    co_return ec;
}

inline capy::task<Error> ObservingResponseSink::finish_body(std::string_view last, Headers trailers) {
    const Error ec = co_await m_inner.finish_body(last, std::move(trailers));
    m_state->note_write(last.size(), ec);
    co_return ec;
}

inline std::shared_ptr<ServerObservationState> start_server_observation(std::shared_ptr<ServerObserver> observer,
                                                                        Request &req, Response &res) {
    if (!observer || req.get_request_state<ServerObservationState>()) {
        return nullptr;
    }
    auto state = std::make_shared<ServerObservationState>();
    state->observer = std::move(observer);
    state->wants_body_events = state->observer->wants_body_events();
    auto &info = state->info;
    info.method = req.method();
    info.method_token = req.method_token();
    info.version = req.version();
    info.scheme = req.secure() ? "https" : "http";
    if (const auto host = req.header(field::host)) {
        info.authority = *host;
    }
    info.path = req.path();
    info.query = req.query();
    info.target = req.target();
    info.peer_address = req.peer_address();
    info.request_headers = &req.headers();
    info.route_pattern = req.matched_route();
    info.user_context = req.user_context();
    info.started = std::chrono::steady_clock::now();
    state->result.started = false;
    bool enabled = true;
    try {
        enabled = state->observer->on_server_start(info);
    } catch (...) {
        enabled = false;
    }
    if (!enabled) {
        return nullptr;
    }
    // Let the observer publish its request context (e.g. an OTel span
    // context) to the handler so it can be passed explicitly downstream.
    req.set_user_context(info.user_context);
    state->active = true;
    state->original_sink = &res.sink();
    state->sink = std::make_shared<ObservingResponseSink>(res.sink(), *state);
    res.set_sink(*state->sink);
    auto keep = state;
    req.body().set_read_callback([keep](Error ec, std::size_t n) { keep->note_request_bytes(ec, n); });
    req.set_request_state(state);
    return state;
}

inline void finish_server_observation(Request &req, Response &res) {
    auto state = req.get_request_state<ServerObservationState>();
    if (!state || state->finished) {
        return;
    }
    state->finished = true;
    state->result.started = res.started();
    state->result.status = res.started() ? res.status_code() : 0;
    state->result.upgraded = res.upgraded();
    state->result.cancelled = req.cancelled();
    state->result.route_pattern = req.matched_route();
    state->result.finished = std::chrono::steady_clock::now();
    state->info.route_pattern = req.matched_route();
    if (state->observer) {
        try {
            state->observer->on_server_finish(state->info, state->result);
        } catch (...) {
        }
    }
    if (state->original_sink != nullptr && &res.sink() == state->sink.get()) {
        res.set_sink(*state->original_sink);
    }
}

// Calls finish_server_observation when the scope exits. Used by protocol
// sessions after the session's own fallback response has been produced.
struct ServerObservationFinishGuard {
    Request &req;
    Response &res;
    ~ServerObservationFinishGuard() { finish_server_observation(req, res); }
};

// Router-level guard: a thrown handler unwinds through Router::dispatch; the
// session catches it, writes its 500 fallback, and its own guard finishes the
// observation. Do not finish too early during unwinding.
struct RouterObservationGuard {
    Request &req;
    Response &res;
    int uncaught;
    RouterObservationGuard(Request &r, Response &response)
        : req(r), res(response), uncaught(std::uncaught_exceptions()) {}
    RouterObservationGuard(const RouterObservationGuard &) = delete;
    RouterObservationGuard &operator=(const RouterObservationGuard &) = delete;
    RouterObservationGuard(RouterObservationGuard &&) = delete;
    RouterObservationGuard &operator=(RouterObservationGuard &&) = delete;
    ~RouterObservationGuard() {
        if (std::uncaught_exceptions() == uncaught) {
            finish_server_observation(req, res);
        }
    }
};

} // namespace simple_http::detail

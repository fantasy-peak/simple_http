#pragma once

// Internal glue that translates the small public observer seam into server
// exchange lifecycle events. Kept out of public headers' common path: only
// router/session translation units include it.

#include <charconv>
#include <chrono>
#include <cstdint>
#include <exception>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

#include "simple_http/core/observer.h"
#include "simple_http/http/request.h"
#include "simple_http/http/response.h"

namespace simple_http::detail {

inline std::uint16_t parse_peer_port(std::string_view peer) noexcept {
    if (peer.empty() || peer.front() == '@') {
        return 0;
    }
    std::string_view port_text;
    if (peer.front() == '[') {
        const std::size_t close = peer.find(']');
        if (close == std::string_view::npos || close + 2 >= peer.size() || peer[close + 1] != ':') {
            return 0;
        }
        port_text = peer.substr(close + 2);
    } else {
        const std::size_t colon = peer.rfind(':');
        if (colon == std::string_view::npos || colon + 1 >= peer.size() ||
            peer.find(':') != colon) { // bare IPv6 has no port; only host:port has one colon
            return 0;
        }
        port_text = peer.substr(colon + 1);
    }
    std::uint32_t port = 0;
    const auto [ptr, ec] = std::from_chars(port_text.data(), port_text.data() + port_text.size(), port);
    if (ec != std::errc{} || ptr != port_text.data() + port_text.size() || port == 0 || port > 65535) {
        return 0;
    }
    return static_cast<std::uint16_t>(port);
}

struct ServerObservationState;

class ObservingResponseSink final : public ForwardingSink {
  public:
    ObservingResponseSink(ResponseSink &inner, ServerObservationState &state) noexcept
        : ForwardingSink(inner), m_state(&state) {}

    capy::task<Error> send_head(int status, Headers headers, std::optional<std::size_t> content_length,
                                bool bodyless) override;
    capy::task<Error> send_head(int status, Headers headers, std::optional<std::size_t> content_length, bool bodyless,
                                const Headers &trailers) override;
    capy::task<Error> send_head_and_body(int status, Headers headers, std::optional<std::size_t> content_length,
                                         bool bodyless, const Headers &trailers, std::string body) override;
    capy::task<Error> write_body(std::string_view data) override;
    capy::task<Error> finish_body(std::string_view last) override;
    capy::task<Error> finish_body(std::string_view last, Headers trailers) override;
    [[nodiscard]] bool finish_body_needed() const noexcept override { return m_inner.finish_body_needed(); }

  private:
    ServerObservationState *m_state;
};

struct ServerObservationState {
    std::shared_ptr<ServerObserver> observer;
    ServerExchangeInfo info;
    ServerExchangeResult result;
    // ServerExchangeInfo exposes string_views; own the backing strings here
    // because Request storage can be rewritten by routing/middleware while the
    // exchange is still live.
    std::string method_token_storage;
    std::string scheme_storage;
    std::string authority_storage;
    std::string path_storage;
    std::string query_storage;
    std::string target_storage;
    std::string peer_address_storage;
    std::string route_pattern_storage;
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
    const bool tracked = m_inner.reports_sent_response();
    const std::size_t before = tracked ? m_inner.sent_body_bytes() : 0;
    const Error ec = co_await m_inner.send_head(status, std::move(headers), content_length, bodyless);
    m_state->note_head(tracked && m_inner.sent_status() != 0 ? m_inner.sent_status() : status, ec);
    if (tracked) {
        m_state->note_write(m_inner.sent_body_bytes() - before, ec);
    }
    co_return ec;
}

inline capy::task<Error> ObservingResponseSink::send_head(int status, Headers headers,
                                                          std::optional<std::size_t> content_length, bool bodyless,
                                                          const Headers &trailers) {
    const bool tracked = m_inner.reports_sent_response();
    const std::size_t before = tracked ? m_inner.sent_body_bytes() : 0;
    const Error ec = co_await m_inner.send_head(status, std::move(headers), content_length, bodyless, trailers);
    m_state->note_head(tracked && m_inner.sent_status() != 0 ? m_inner.sent_status() : status, ec);
    if (tracked) {
        m_state->note_write(m_inner.sent_body_bytes() - before, ec);
    }
    co_return ec;
}

inline capy::task<Error> ObservingResponseSink::send_head_and_body(int status, Headers headers,
                                                                   std::optional<std::size_t> content_length,
                                                                   bool bodyless, const Headers &trailers,
                                                                   std::string body) {
    const bool tracked = m_inner.reports_sent_response();
    const std::size_t before = tracked ? m_inner.sent_body_bytes() : 0;
    const std::size_t body_size = bodyless ? 0 : body.size();
    const Error ec = co_await m_inner.send_head_and_body(status, std::move(headers), content_length, bodyless, trailers,
                                                         std::move(body));
    m_state->note_head(tracked && m_inner.sent_status() != 0 ? m_inner.sent_status() : status, ec);
    m_state->note_write(tracked ? m_inner.sent_body_bytes() - before : body_size, ec);
    co_return ec;
}

inline capy::task<Error> ObservingResponseSink::write_body(std::string_view data) {
    const bool tracked = m_inner.reports_sent_response();
    const std::size_t before = tracked ? m_inner.sent_body_bytes() : 0;
    const Error ec = co_await m_inner.write_body(data);
    m_state->note_write(tracked ? m_inner.sent_body_bytes() - before : data.size(), ec);
    co_return ec;
}

inline capy::task<Error> ObservingResponseSink::finish_body(std::string_view last) {
    const bool tracked = m_inner.reports_sent_response();
    const std::size_t before = tracked ? m_inner.sent_body_bytes() : 0;
    const Error ec = co_await m_inner.finish_body(last);
    m_state->note_write(tracked ? m_inner.sent_body_bytes() - before : last.size(), ec);
    co_return ec;
}

inline capy::task<Error> ObservingResponseSink::finish_body(std::string_view last, Headers trailers) {
    const bool tracked = m_inner.reports_sent_response();
    const std::size_t before = tracked ? m_inner.sent_body_bytes() : 0;
    const Error ec = co_await m_inner.finish_body(last, std::move(trailers));
    m_state->note_write(tracked ? m_inner.sent_body_bytes() - before : last.size(), ec);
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
    state->method_token_storage.assign(req.method_token());
    info.method_token = state->method_token_storage;
    info.version = req.version();
    state->scheme_storage = req.secure() ? "https" : "http";
    info.scheme = state->scheme_storage;
    if (const auto host = req.header(field::host)) {
        state->authority_storage.assign(*host);
        info.authority = state->authority_storage;
    }
    state->path_storage.assign(req.path());
    info.path = state->path_storage;
    state->query_storage.assign(req.query());
    info.query = state->query_storage;
    state->target_storage.assign(req.target());
    info.target = state->target_storage;
    state->peer_address_storage.assign(req.peer_address());
    info.peer_address = state->peer_address_storage;
    info.peer_port = parse_peer_port(state->peer_address_storage);
    info.request_headers = &req.headers();
    state->route_pattern_storage.assign(req.matched_route());
    info.route_pattern = state->route_pattern_storage;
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
    if (info.local_span) {
        req.set_request_state(info.local_span);
    }
    // Prepare the decorator before mutating req/res; install the sink last so
    // an allocation failure cannot leave Response pointing at a freed sink.
    state->original_sink = &res.sink();
    state->sink = std::make_shared<ObservingResponseSink>(res.sink(), *state);
    try {
        auto keep = state;
        req.body().set_read_callback([keep](Error ec, std::size_t n) {
            if (keep->active && !keep->finished) {
                keep->note_request_bytes(ec, n);
            }
        });
        req.set_request_state(state);
    } catch (...) {
        req.body().set_read_callback({});
        throw;
    }
    state->active = true;
    res.set_sink(*state->sink);
    return state;
}

inline void finish_server_observation(Request &req, Response &res) {
    auto state = req.get_request_state<ServerObservationState>();
    if (!state || state->finished) {
        return;
    }
    state->finished = true;
    state->active = false;
    state->result.started = res.started();
    state->result.status = res.started() ? res.status_code() : 0;
    state->result.upgraded = res.upgraded();
    const bool aborted = req.transport_cancelled();
    state->result.cancelled = aborted;
    state->result.cancel_reason = aborted ? req.transport_cancel_reason() : CancelReason::None;
    try {
        state->route_pattern_storage.assign(req.matched_route());
    } catch (...) {
        // Finish runs from noexcept destructor guards; keep the previously
        // captured route rather than terminating on an OOM during teardown.
    }
    state->result.route_pattern = state->route_pattern_storage;
    state->result.finished = std::chrono::steady_clock::now();
    state->info.route_pattern = state->route_pattern_storage;
    if (state->observer) {
        try {
            state->observer->on_server_finish(state->info, state->result);
        } catch (...) {
        }
    }
    state->info.request_headers = nullptr;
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

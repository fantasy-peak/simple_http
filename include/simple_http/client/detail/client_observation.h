#pragma once

// Internal client-exchange observation state. Owns the strings viewed by
// ClientExchangeInfo so callbacks may run after the originating request
// coroutine has moved on. Used by buffered and streaming client paths.

#include <chrono>
#include <cstdint>
#include <exception>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

#include "simple_http/core/observer.h"
#include "simple_http/proto/headers.h"

namespace simple_http::detail {

class ClientObservation {
  public:
    static std::shared_ptr<ClientObservation> start(std::shared_ptr<ClientObserver> observer, Method method,
                                                    std::string_view method_token, std::string_view scheme,
                                                    std::string_view authority, std::string_view path_query,
                                                    bool via_proxy, std::shared_ptr<void> user_context,
                                                    Headers &headers, Version version = Version::Http11,
                                                    int redirect_hop = 0) {
        if (!observer) {
            return nullptr;
        }
        auto state = std::shared_ptr<ClientObservation>(new ClientObservation());
        state->m_observer = std::move(observer);
        state->m_wants_body_events = state->m_observer->wants_body_events();
        state->m_method_token = method_token.empty() ? std::string{to_string(method)} : std::string{method_token};
        state->m_scheme = std::string{scheme};
        state->m_authority = std::string{authority};
        state->m_path_query = std::string{path_query};
        auto &info = state->m_info;
        info.method = method;
        info.method_token = state->m_method_token;
        info.scheme = state->m_scheme;
        info.authority = state->m_authority;
        info.path_query = state->m_path_query;
        info.version = version;
        info.via_proxy = via_proxy;
        info.redirect_hop = redirect_hop;
        info.user_context = std::move(user_context);
        info.started = std::chrono::steady_clock::now();
        info.request_headers = &headers;
        bool enabled = true;
        try {
            enabled = state->m_observer->on_exchange_start(info);
        } catch (...) {
            enabled = false;
        }
        info.request_headers = nullptr;
        if (!enabled) {
            return nullptr;
        }
        state->m_active = true;
        state->m_result.version = version;
        return state;
    }

    ~ClientObservation() { finish(); }

    ClientObservation(const ClientObservation &) = delete;
    ClientObservation &operator=(const ClientObservation &) = delete;

    [[nodiscard]] bool active() const noexcept { return m_active; }
    [[nodiscard]] bool finished() const noexcept { return m_finished; }
    [[nodiscard]] bool wants_body_events() const noexcept { return m_wants_body_events; }

    void set_retry_attempt(int attempt) noexcept { m_info.retry_attempt = attempt; }
    void set_redirect_hop(int hop) noexcept { m_info.redirect_hop = hop; }
    void set_reused_connection(bool reused) noexcept { m_info.reused_connection = reused; }

    void note_get_conn() { invoke_phase(&ClientObserver::on_get_conn); }
    void note_got_conn(bool reused) {
        if (!m_active || m_finished)
            return;
        m_info.reused_connection = reused;
        invoke([&] { m_observer->on_got_conn(m_info, reused); });
    }
    void note_put_idle_conn(Error ec) {
        if (!m_active || m_finished)
            return;
        invoke([&] { m_observer->on_put_idle_conn(m_info, ec); });
    }
    void note_dns_start() { invoke_phase(&ClientObserver::on_dns_start); }
    void note_dns_done(Error ec) { invoke_error_phase(&ClientObserver::on_dns_done, ec); }
    void note_connect_start() { invoke_phase(&ClientObserver::on_connect_start); }
    void note_connect_done(Error ec) { invoke_error_phase(&ClientObserver::on_connect_done, ec); }
    void note_tls_handshake_start() { invoke_phase(&ClientObserver::on_tls_handshake_start); }
    void note_tls_handshake_done(Error ec) { invoke_error_phase(&ClientObserver::on_tls_handshake_done, ec); }
    void note_wrote_headers() { invoke_phase(&ClientObserver::on_wrote_headers); }
    void note_wrote_request(Error ec) {
        if (!m_active || m_finished || m_wrote_request_noted) {
            return;
        }
        m_wrote_request_noted = true;
        invoke_error_phase(&ClientObserver::on_wrote_request, ec);
    }
    void note_got_first_response_byte() {
        if (!m_active || m_finished || m_first_byte_noted)
            return;
        m_first_byte_noted = true;
        invoke_phase(&ClientObserver::on_got_first_response_byte);
    }

    void note_response_head(int status, Version version, const Headers &headers) {
        if (!m_active || m_finished) {
            return;
        }
        if (m_head_noted) {
            // A status retry within the same hop replaces the transient head;
            // keep the callback single-shot but finish with the final status.
            m_result.status = status;
            m_result.version = version;
            m_result.headers_received = true;
            m_info.version = version;
            return;
        }
        note_got_first_response_byte();
        m_head_noted = true;
        m_result.status = status;
        m_result.version = version;
        m_result.headers_received = true;
        m_info.version = version;
        if (m_observer) {
            try {
                m_observer->on_response_head(m_info, status, headers);
            } catch (...) {
            }
        }
    }

    void note_request_body_write(std::size_t n) {
        if (!m_active || m_finished || n == 0) {
            return;
        }
        m_result.request_body_bytes += n;
        if (m_wants_body_events && m_observer) {
            try {
                m_observer->on_request_body_write(m_info, n);
            } catch (...) {
            }
        }
    }

    void note_response_body_read(std::size_t n) {
        if (!m_active || m_finished || n == 0) {
            return;
        }
        m_result.response_body_bytes += n;
        if (m_wants_body_events && m_observer) {
            try {
                m_observer->on_response_body_read(m_info, n);
            } catch (...) {
            }
        }
    }

    void set_request_body_bytes(std::uint64_t n) noexcept { m_result.request_body_bytes = n; }
    void set_response_body_bytes(std::uint64_t n) noexcept { m_result.response_body_bytes = n; }
    void note_cancelled(CancelReason reason = CancelReason::CallerCanceled) noexcept {
        m_result.cancelled = true;
        if (m_result.cancel_reason == CancelReason::None) {
            m_result.cancel_reason = reason;
        }
    }
    void note_upgraded() noexcept { m_result.upgraded = true; }
    void note_eof() noexcept { m_result.response_eof = true; }

    void finish(Error ec = {}, bool cancelled = false, bool upgraded = false, bool response_eof = false,
                CancelReason cancel_reason = CancelReason::CallerCanceled) {
        if (!m_active || m_finished) {
            return;
        }
        m_finished = true;
        if (ec) {
            m_result.error = ec;
        }
        if (cancelled) {
            m_result.cancelled = true;
            if (m_result.cancel_reason == CancelReason::None) {
                m_result.cancel_reason = cancel_reason;
            }
        }
        if (upgraded) {
            m_result.upgraded = true;
        }
        if (response_eof) {
            m_result.response_eof = true;
        }
        m_result.finished = std::chrono::steady_clock::now();
        if (m_observer) {
            try {
                m_observer->on_exchange_finish(m_info, m_result);
            } catch (...) {
            }
        }
    }

  private:
    ClientObservation() = default;

    template <typename Fn> void invoke(Fn &&fn) noexcept {
        if (m_observer) {
            try {
                fn();
            } catch (...) {
            }
        }
    }
    void invoke_phase(void (ClientObserver::*method)(const ClientExchangeInfo &)) {
        if (!m_active || m_finished)
            return;
        invoke([&] { (m_observer.get()->*method)(m_info); });
    }
    void invoke_error_phase(void (ClientObserver::*method)(const ClientExchangeInfo &, Error), Error ec) {
        if (!m_active || m_finished)
            return;
        invoke([&] { (m_observer.get()->*method)(m_info, ec); });
    }

    std::shared_ptr<ClientObserver> m_observer;
    ClientExchangeInfo m_info;
    ClientExchangeResult m_result;
    std::string m_method_token;
    std::string m_scheme;
    std::string m_authority;
    std::string m_path_query;
    bool m_active = false;
    bool m_finished = false;
    bool m_head_noted = false;
    bool m_first_byte_noted = false;
    bool m_wrote_request_noted = false;
    bool m_wants_body_events = false;
};

} // namespace simple_http::detail

#pragma once

// Coroutine-native server: one io_context thread, one acceptor, one coroutine
// per connection. Supports HTTP/1.x, WebSocket and h2c prior knowledge, plus
// HTTP/3 over QUIC when SIMPLE_HTTP_ENABLE_HTTP3 is defined.

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <semaphore>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#include <boost/capy/ex/async_event.hpp>
#include <boost/corosio/timeout.hpp>
#include <openssl/rand.h>
#include <utility>

#include "simple_http/core/async_types.h"
#include "simple_http/core/io_backend.h"
#include "simple_http/core/logging.h"
#include "simple_http/core/openssl_init.h"
#include "simple_http/detail/deadline.h"
#include "simple_http/engine/h1/session.h"
#include "simple_http/engine/h2/session.h"
#include "simple_http/http/router.h"
#include "simple_http/middleware/cors.h" // Server::cors()
#include <boost/capy/ex/run_async.hpp>
#include <boost/corosio/backend.hpp>
#include <boost/corosio/endpoint.hpp>
#include <boost/corosio/family.hpp>
#include <boost/corosio/io_context.hpp>
#include <boost/corosio/ipv4_address.hpp>
#include <boost/corosio/openssl_stream.hpp>
#include <boost/corosio/socket_option.hpp>
#include <boost/corosio/tcp_acceptor.hpp>
#include <boost/corosio/tcp_socket.hpp>
#include <boost/corosio/tls_context.hpp>
#include <boost/corosio/tls_stream.hpp>

#if defined(SIMPLE_HTTP_ENABLE_HTTP3)
#include "simple_http/engine/h3/engine.h"
#include "simple_http/quic/endpoint.h"
#include "simple_http/quic/tls.h"
#endif

#include "simple_http/detail/context_hooks.h"

namespace simple_http {

struct TlsConfig {
    std::string certificate_chain_file;
    std::string private_key_file;
    corosio::tls_version min_version = corosio::tls_version::tls_1_2;
    bool alpn_http2 = false;
    // Mutual TLS: require a client certificate signed by `ca_file`.
    bool mutual = false;
    std::string ca_file;
    // Last-chance tuning hook (cipher suites, groups, session settings) applied
    // after the fields above and before the listener starts. Exists so a
    // consumer can reach tls_context knobs this struct does not model.
    std::function<void(corosio::tls_context &)> setup;
    // Explicit TLS handshake override. 0 derives the budget from the
    // listener's H1Limits (Go's min positive ReadHeaderTimeout/ReadTimeout/
    // WriteTimeout); negative disables it. A peer that connects and sends
    // nothing must not hold a connection slot forever.
    std::chrono::milliseconds handshake_timeout{0};
};

#if defined(SIMPLE_HTTP_ENABLE_HTTP3)
// HTTP/3 listener options. The transport knobs (retry, 0-RTT, stream/window
// limits, versions) are `quic::QuicEndpointConfig`; TLS material is
// `quic::QuicTlsConfig`; the HTTP-level limits are H3Limits.
struct QuicServerConfig {
    bool enable = false;
    // UDP port to bind. 0 binds an ephemeral port (query it with quic_port()).
    std::uint16_t port = 0;
    quic::QuicEndpointConfig endpoint{};
    quic::QuicTlsConfig tls{};
    H3Limits h3_limits{};
    bool alt_svc = true;
    std::uint32_t alt_svc_max_age = 86400;
};
#endif

enum class PlaintextProtocols { Http1, Http2, Both, Http1WithH2cUpgrade };

struct TcpListenerConfig {
    std::string name;
    corosio::endpoint listen{};
    H1Limits h1_limits{};
    H2Limits h2_limits{};
    PlaintextProtocols plaintext = PlaintextProtocols::Http1;
    bool tcp_no_delay = true;
    std::size_t max_connections = 0;
    std::optional<TlsConfig> tls;
    std::function<void(corosio::tcp_acceptor &)> listener_setup;
    std::function<void(corosio::tcp_socket &)> socket_setup;
    // Per-listener observer override; null falls back to ServerConfig::observer.
    std::shared_ptr<ServerObserver> observer;
};

struct ServerConfig {
    corosio::endpoint listen{};
    H1Limits h1_limits{};
    H2Limits h2_limits{};
    bool tcp_no_delay = true;
    bool h2c = false;                        // sniff the HTTP/2 preface on plaintext connections
    bool h2_only = false;                    // plaintext: require the HTTP/2 preface, never fall back to h1
    unsigned worker_threads = 1;             // one io_context + acceptor per worker (SO_REUSEPORT)
    IoBackend io_backend = IoBackend::Epoll; // epoll or io_uring worker contexts
    // Blocking-I/O pool per worker context (files and DNS on POSIX). 1 keeps a
    // single background thread per worker; ignored by backends with native
    // asynchronous file I/O.
    unsigned thread_pool_size = 1;
    std::size_t max_connections = 0; // 0 = unlimited
    std::chrono::milliseconds shutdown_grace{5000};
    std::optional<TlsConfig> tls;
    std::vector<TcpListenerConfig> listeners;
#if defined(SIMPLE_HTTP_ENABLE_HTTP3)
    QuicServerConfig quic{};
#endif
    // Optional HTTP exchange observer; null means no observability work.
    std::shared_ptr<ServerObserver> observer;
};

struct ServerRuntime {
    std::atomic<std::size_t> active_connections{0};
    std::atomic<std::size_t> active_requests{0};
    std::atomic<bool> draining{false};
};

struct ListenerRuntime {
    TcpListenerConfig config;
    std::uint16_t bound_port{0};
    std::shared_ptr<corosio::tls_context> tls;
    std::shared_ptr<std::atomic<std::size_t>> active{std::make_shared<std::atomic<std::size_t>>(0)};
};

// Plaintext connection: dispatch on the HTTP/2 client preface, otherwise
// hand the already-read bytes to HTTP/1.1.
template <ByteStream Stream, class Config>
capy::task<> plain_session(Stream stream, Router &router, const Config &config, std::string peer,
                           corosio::io_context &context, const std::atomic<bool> *draining = nullptr) {
    Result<std::string> head;
    const auto sniff_start = std::chrono::steady_clock::now();
    // The preface sniff is the first request's header phase, not a keep-alive
    // idle wait: bound it with ReadHeaderTimeout, as net/http does.
    if (const auto sniff_timeout = config.h1_limits.effective_read_header_timeout(); sniff_timeout.count() > 0) {
        head = co_await corosio::timeout(h2::detail::h2_read_preface_prefix(stream), sniff_timeout);
    } else {
        head = co_await h2::detail::h2_read_preface_prefix(stream);
    }
    auto [ec, initial] = std::move(head);
    if (ec) {
        co_return;
    }
    if (initial == h2::kH2ClientPreface) {
        co_await h2::session(std::move(stream), router, config.h2_limits, std::move(peer), context, std::move(initial),
                             false, std::nullopt, config.observer);
    } else {
        co_await h1::session(std::move(stream), router, config.h1_limits, std::move(peer), std::move(initial), false,
                             h1::H2cUpgradeConfig{config.h2_limits, &context}, &context, sniff_start, config.observer,
                             draining);
    }
}

// Positive: explicit override; zero: derive from listener limits; negative: disabled.
inline std::chrono::milliseconds effective_handshake_timeout(const TlsConfig &tls, const H1Limits &limits) noexcept {
    if (tls.handshake_timeout.count() > 0) {
        return tls.handshake_timeout;
    }
    return tls.handshake_timeout.count() == 0 ? limits.effective_tls_handshake_timeout() : std::chrono::milliseconds{0};
}

template <ByteStream Stream, class Config>
inline capy::task<> tls_session(Stream socket, const corosio::tls_context &context, Router &router,
                                const Config &config, std::string peer, corosio::io_context &io_context,
                                const std::atomic<bool> *draining = nullptr) {
    corosio::openssl_stream tls(std::move(socket), context);
    const auto handshake_timeout = effective_handshake_timeout(*config.tls, config.h1_limits);
    Error ec{};
    if (handshake_timeout.count() > 0) {
        auto [handshake_ec] = co_await corosio::timeout(tls.handshake(corosio::tls_role::server), handshake_timeout);
        ec = handshake_ec;
    } else {
        auto [handshake_ec] = co_await tls.handshake(corosio::tls_role::server);
        ec = handshake_ec;
    }
    if (ec) {
        co_return;
    }
    const std::string_view alpn = tls.alpn_protocol();
    if (alpn == "h2" && config.tls.has_value() && config.tls->alpn_http2) {
        co_await h2::session(std::move(tls), router, config.h2_limits, std::move(peer), io_context, {}, true,
                             std::nullopt, config.observer);
    } else if (alpn.empty() || alpn == "http/1.1") {
        co_await h1::session(std::move(tls), router, config.h1_limits, std::move(peer), {}, true, std::nullopt,
                             &io_context, std::nullopt, config.observer, draining);
    }
}

template <ByteStream Stream, class Config>
capy::task<> dispatch_plain_session(Stream peer, Router &router, const Config &config, std::string peer_text,
                                    corosio::io_context &context, const std::atomic<bool> *draining = nullptr) {
    switch (config.plaintext) {
    case PlaintextProtocols::Http2:
        co_await h2::session(std::move(peer), router, config.h2_limits, std::move(peer_text), context, {}, false,
                             std::nullopt, config.observer);
        break;
    case PlaintextProtocols::Both:
        co_await plain_session(std::move(peer), router, config, std::move(peer_text), context, draining);
        break;
    case PlaintextProtocols::Http1WithH2cUpgrade:
        co_await h1::session(std::move(peer), router, config.h1_limits, std::move(peer_text), {}, false,
                             h1::H2cUpgradeConfig{config.h2_limits, &context}, &context, std::nullopt, config.observer,
                             draining);
        break;
    case PlaintextProtocols::Http1:
    default:
        co_await h1::session(std::move(peer), router, config.h1_limits, std::move(peer_text), {}, false, std::nullopt,
                             &context, std::nullopt, config.observer, draining);
        break;
    }
}

// Route an accepted connection to the listener's configured protocol stack.
inline capy::task<> dispatch_session(corosio::tcp_socket peer, Router &router, const ListenerRuntime &listener,
                                     std::string peer_text, corosio::io_context &context,
                                     const std::atomic<bool> *draining = nullptr) {
    const auto &config = listener.config;
    if (listener.tls != nullptr) {
        co_await tls_session(std::move(peer), *listener.tls, router, config, std::move(peer_text), context, draining);
        co_return;
    }
    co_await dispatch_plain_session(std::move(peer), router, config, std::move(peer_text), context, draining);
}

inline capy::task<> counted_session(capy::task<> session, ServerRuntime &runtime,
                                    std::atomic<std::size_t> &listener_active) {
    struct Guard {
        ServerRuntime &runtime;
        std::atomic<std::size_t> &listener_active;
        ~Guard() {
            runtime.active_connections.fetch_sub(1, std::memory_order_relaxed);
            listener_active.fetch_sub(1, std::memory_order_relaxed);
        }
    } guard{runtime, listener_active};
    co_await std::move(session);
}

inline capy::task<> accept_loop(corosio::io_context &context, corosio::tcp_acceptor &acceptor,
                                ListenerRuntime &listener, Router &router, ServerRuntime &runtime,
                                std::stop_token token) {
    const auto executor = context.get_executor();
    std::chrono::milliseconds backoff{5};
    for (;;) {
        auto [ec, peer] = co_await acceptor.accept();
        if (ec) {
            if (token.stop_requested() || ec == std::errc::operation_canceled || ec == std::errc::bad_file_descriptor) {
                co_return;
            }
            // Transient accept errors (EMFILE/ENFILE, ECONNABORTED, ...) must
            // not permanently disable this worker's listener.
            (void)co_await corosio::delay(backoff);
            backoff = std::min(backoff * 2, std::chrono::milliseconds{1000});
            continue;
        }
        backoff = std::chrono::milliseconds{5};
        if (runtime.draining.load(std::memory_order_relaxed)) {
            (void)peer.close();
            continue;
        }
        if (listener.config.max_connections != 0) {
            std::size_t current = listener.active->load(std::memory_order_relaxed);
            bool reserved = false;
            while (current < listener.config.max_connections) {
                if (listener.active->compare_exchange_weak(current, current + 1, std::memory_order_relaxed)) {
                    reserved = true;
                    break;
                }
            }
            if (!reserved) {
                (void)peer.close();
                continue;
            }
        } else {
            listener.active->fetch_add(1, std::memory_order_relaxed);
        }
        if (listener.config.tcp_no_delay) {
            (void)peer.set_option(corosio::socket_option::no_delay{true});
        }
        if (listener.config.socket_setup) {
            try {
                listener.config.socket_setup(peer);
            } catch (...) {
                listener.active->fetch_sub(1, std::memory_order_relaxed);
                (void)peer.close();
                continue;
            }
        }
        auto peer_text = h1::detail::peer_string(peer);
        runtime.active_connections.fetch_add(1, std::memory_order_relaxed);
        capy::run_async(executor, token)(counted_session(
            dispatch_session(std::move(peer), router, listener, std::move(peer_text), context, &runtime.draining),
            runtime, *listener.active));
    }
}

inline capy::task<> worker_keep_alive(capy::async_event &event) {
    auto [ec] = co_await event.wait();
    (void)ec;
    co_return;
}

struct UnixListenerConfig;
class Server;
namespace detail {
class ServerListenerExtension;
class UnixListenerExtension;
} // namespace detail

// Internal lifecycle hook for optional listener protocols implemented in
// separate opt-in headers (for example simple_http/server/unix_listener.h).
namespace detail {
class ServerListenerExtension {
  public:
    virtual ~ServerListenerExtension() = default;
    virtual Error prepare(Server &server) = 0;
    virtual Error start_worker(Server &server, unsigned worker_index, corosio::io_context &context) = 0;
    virtual void start_accept(Server &server) = 0;
    virtual void close_acceptors(Server &server) noexcept = 0;
    virtual void cleanup(Server &server) noexcept = 0;
};
} // namespace detail

class Server {
  public:
    explicit Server(ServerConfig config = {}, unsigned concurrency_hint = 0) : m_config(std::move(config)) {
        if (concurrency_hint != 0 && m_config.worker_threads == 1) {
            m_config.worker_threads = concurrency_hint;
        }
        m_router.set_server_observer(m_config.observer);
    }

    // Installs the HTTP exchange observer. Configure before start().
    Server &observer(std::shared_ptr<ServerObserver> value) {
        if (!m_started) {
            m_config.observer = std::move(value);
            m_router.set_server_observer(m_config.observer);
        }
        return *this;
    }

    Server(const Server &) = delete;
    Server &operator=(const Server &) = delete;
    Server(Server &&) = delete;
    Server &operator=(Server &&) = delete;

    ~Server() { stop(); }

    // Additional listener; must be called before start().
    Server &listen(TcpListenerConfig config) {
        if (!m_started) {
            m_config.listeners.push_back(std::move(config));
        }
        return *this;
    }

    // Unix-domain listener support; definitions live in
    // <simple_http/server/unix_listener.h>, which must be included to use them.
    Server &listen(UnixListenerConfig config);
    Server &listen_unix(std::string path);
    Server &listen_unix(std::string path, UnixListenerConfig config);

    [[nodiscard]] Error start() {
        const std::lock_guard<std::mutex> lifecycle_lock(m_lifecycle_mutex);
        if (m_started) {
            return make_error_code(std::errc::invalid_argument);
        }
        try {
            detail::ensure_openssl_initialized();
            build_listeners();
            for (auto &extension : m_listener_extensions) {
                if (auto ec = extension->prepare(*this)) {
                    cleanup_extensions();
                    return ec;
                }
            }
            if (auto ec = init_listener_tls()) {
                return ec;
            }
            reset_runtime();

            corosio::io_context_options worker_options;
            worker_options.thread_pool_size = std::max(1U, m_config.thread_pool_size);
            const unsigned count = std::max(1U, m_config.worker_threads);
            for (unsigned index = 0; index < count; ++index) {
                auto worker = make_worker(m_config.io_backend, worker_options);
                if (!worker) {
                    cleanup_workers();
                    return make_error_code(std::errc::operation_not_supported);
                }
                if (worker->context.stopped()) {
                    worker->context.restart();
                }
                worker->acceptors.resize(m_listeners.size());
                for (std::size_t li = 0; li < m_listeners.size(); ++li) {
                    auto &listener = m_listeners[li];
                    auto endpoint = listener.config.listen;
                    if (index != 0 && listener.bound_port != 0) {
                        endpoint = corosio::endpoint(endpoint.address(), listener.bound_port);
                    }
                    auto &acceptor = worker->acceptors[li];
                    acceptor.emplace(worker->context);
                    if (auto ec = open_acceptor(*acceptor, endpoint, count > 1)) {
                        cleanup_workers();
                        return ec;
                    }
                    if (listener.config.listener_setup) {
                        listener.config.listener_setup(*acceptor);
                    }
                    if (index == 0) {
                        listener.bound_port = acceptor->local_endpoint().port();
                    }
                    capy::run_async(worker->context.get_executor(), worker->stop.get_token())(accept_loop(
                        worker->context, *acceptor, listener, m_router, m_runtime, worker->stop.get_token()));
                }
                // Publish the worker before starting extensions: an extension
                // acceptor binds this io_context, and cleanup_extensions() must
                // run while that context is still alive if a later extension
                // throws or fails.
                m_workers.push_back(std::move(worker));
                auto &current = *m_workers.back();
                for (auto &extension : m_listener_extensions) {
                    if (auto ec = extension->start_worker(*this, index, current.context)) {
                        cleanup_workers();
                        return ec;
                    }
                }
                // Workers without a TCP acceptor still need a live context so
                // extension-transferred connections can run there.
                if (!m_listener_extensions.empty() && current.acceptors.empty()) {
                    capy::run_async(current.context.get_executor(),
                                    current.stop.get_token())(worker_keep_alive(current.keep_alive));
                }
            }

            for (auto &extension : m_listener_extensions) {
                extension->start_accept(*this);
            }

#if defined(SIMPLE_HTTP_ENABLE_HTTP3)
            if (auto ec = configure_quic()) {
                cleanup_workers();
                return ec;
            }
#endif
            m_router.freeze_state();
            m_router.freeze();
            for (auto &worker : m_workers) {
                worker->thread = std::thread([this, context = &worker->context] {
                    t_current_worker_server = this;
                    context->run();
                    t_current_worker_server = nullptr;
                });
            }
            // Publish only after all worker threads exist; lifecycle control
            // calls are serialized by m_lifecycle_mutex.
            m_started.store(true, std::memory_order_release);
        } catch (const std::system_error &error) {
            m_started.store(false, std::memory_order_release);
            cleanup_workers();
            m_router.thaw();
            return error.code();
        } catch (const std::exception &) {
            m_started.store(false, std::memory_order_release);
            cleanup_workers();
            m_router.thaw();
            return make_error_code(std::errc::io_error);
        } catch (...) {
            m_started.store(false, std::memory_order_release);
            cleanup_workers();
            m_router.thaw();
            return make_error_code(std::errc::io_error);
        }
        return Error{};
    }

    // Go net/http Server.Shutdown analogue: stop accepting, wait up to
    // `grace` for in-flight requests, then cancel keep-alive sessions and
    // tear down. Returns timed_out if requests were still running at the
    // deadline. Calling from a handler worker returns operation_not_permitted
    // without stopping the worker contexts: the current handler still needs
    // to finish and other workers may have in-flight requests.
    Error shutdown(std::chrono::milliseconds grace) noexcept {
        if (on_worker_thread()) {
            SIMPLE_HTTP_ERROR_LOG("Server::shutdown() from a worker thread; call from a non-worker thread");
            return make_error_code(std::errc::operation_not_permitted);
        }
        const std::lock_guard<std::mutex> lifecycle_lock(m_lifecycle_mutex);
        if (!m_started.load(std::memory_order_acquire)) {
            return Error{};
        }
        if (!m_started.exchange(false, std::memory_order_acq_rel)) {
            return Error{};
        }
        m_runtime.draining.store(true, std::memory_order_release);
        stop_accepting();
        const auto start = std::chrono::steady_clock::now();
        const auto deadline =
            detail::deadline_from(start, std::max(grace, std::chrono::milliseconds{0})).value_or(start);
        wait_until([this] { return m_runtime.active_requests.load(std::memory_order_relaxed) == 0; }, deadline);
        const bool drained = m_runtime.active_requests.load(std::memory_order_relaxed) == 0;
        // Cancel idle keep-alive sessions once the handler grace expires (or
        // immediately when already drained so idle sessions release frames).
        // Each worker requests its own stop token on its executor.
        signal_worker_stops();
        const auto connection_wait = std::min(grace, std::chrono::milliseconds{500});
        if (connection_wait.count() > 0) {
            wait_until([this] { return m_runtime.active_connections.load(std::memory_order_relaxed) == 0; },
                       std::chrono::steady_clock::now() + connection_wait);
        }
#if defined(SIMPLE_HTTP_ENABLE_HTTP3)
        shutdown_quic();
#endif
        for (auto &worker : m_workers) {
            detail::run_context_shutdown_hooks(&worker->context);
        }
        stop_workers();
#if defined(SIMPLE_HTTP_ENABLE_HTTP3)
        cleanup_quic();
#endif
        for (auto &worker : m_workers) {
            for (auto &acceptor : worker->acceptors) {
                if (acceptor.has_value()) {
                    acceptor->close();
                }
            }
        }
        cleanup_extensions();
        release_worker_contexts();
        m_workers.clear();
        m_listeners.clear();
        return drained ? Error{} : make_error_code(std::errc::timed_out);
    }

    // Go net/http Server.Close analogue: stop accepting and close connections
    // immediately without waiting for handlers. Like shutdown(), calls from a
    // handler worker return without stopping the contexts.
    void close() noexcept {
        if (on_worker_thread()) {
            SIMPLE_HTTP_ERROR_LOG("Server::close() from a worker thread; call from a non-worker thread");
            return;
        }
        const std::lock_guard<std::mutex> lifecycle_lock(m_lifecycle_mutex);
        if (!m_started.load(std::memory_order_acquire)) {
            return;
        }
        if (!m_started.exchange(false, std::memory_order_acq_rel)) {
            return;
        }
        m_runtime.draining.store(true, std::memory_order_release);
        stop_accepting();
        // Stop the worker tokens first so QUIC connection-close callbacks map
        // active handlers to ServerShutdown, then wind connections down while
        // the worker contexts are still running; stopping the contexts first
        // would make shutdown_quic skip them and skip the cancellation.
        signal_worker_stops();
#if defined(SIMPLE_HTTP_ENABLE_HTTP3)
        shutdown_quic();
#endif
        for (auto &worker : m_workers) {
            detail::run_context_shutdown_hooks(&worker->context);
        }
        // Give cancelled sessions a bounded window to unwind before the worker
        // contexts are stopped; otherwise idle H2/H1 coroutine frames would be
        // abandoned by context.stop() and leak their owned resources.
        wait_until([this] { return m_runtime.active_connections.load(std::memory_order_relaxed) == 0; },
                   std::chrono::steady_clock::now() + std::chrono::milliseconds{100});
        stop_workers();
#if defined(SIMPLE_HTTP_ENABLE_HTTP3)
        cleanup_quic();
#endif
        for (auto &worker : m_workers) {
            for (auto &acceptor : worker->acceptors) {
                if (acceptor.has_value()) {
                    acceptor->close();
                }
            }
        }
        cleanup_extensions();
        release_worker_contexts();
        m_workers.clear();
        m_listeners.clear();
    }

    // Backwards-compatible graceful stop using ServerConfig::shutdown_grace.
    void stop() noexcept { (void)shutdown(m_config.shutdown_grace); }

    [[nodiscard]] std::size_t active_connections() const noexcept {
        return m_runtime.active_connections.load(std::memory_order_relaxed);
    }

    [[nodiscard]] std::size_t active_requests() const noexcept {
        return m_runtime.active_requests.load(std::memory_order_relaxed);
    }

    [[nodiscard]] std::uint16_t port(std::size_t index = 0) const noexcept {
        if (!m_workers.empty() && index < m_workers.front()->acceptors.size() &&
            m_workers.front()->acceptors[index].has_value()) {
            return m_workers.front()->acceptors[index]->local_endpoint().port();
        }
        if (index < m_listeners.size()) {
            return m_listeners[index].bound_port != 0 ? m_listeners[index].bound_port
                                                      : m_listeners[index].config.listen.port();
        }
        return m_config.listen.port();
    }

    [[nodiscard]] std::uint16_t port(std::string_view name) const noexcept {
        for (std::size_t i = 0; i < m_listeners.size(); ++i) {
            if (m_listeners[i].config.name == name) {
                return port(i);
            }
        }
        return 0;
    }

    // The bound HTTP/3 UDP port, or 0 when no QUIC listener is running.
    [[nodiscard]] std::uint16_t quic_port() const noexcept {
#if defined(SIMPLE_HTTP_ENABLE_HTTP3)
        return m_quic.endpoints.empty() ? 0 : m_quic.endpoints.front()->port();
#else
        return 0;
#endif
    }

    [[nodiscard]] Router &router() noexcept { return m_router; }

    template <typename Doc = openapi::NoDoc>
    Server &route(Method method, std::string pattern, Handler handler, Doc doc = {}) {
        m_router.route(method, std::move(pattern), std::move(handler), std::move(doc));
        return *this;
    }

    template <typename Doc = openapi::NoDoc>
    Server &route(const std::vector<Method> &methods, std::string pattern, Handler handler, Doc doc = {}) {
        m_router.route(methods, std::move(pattern), std::move(handler), std::move(doc));
        return *this;
    }

    // Keeps `{Method::Get}` from binding to the scalar overload (and warning
    // -Wbraced-scalar-init); mirrors Router::route.
    template <typename Doc = openapi::NoDoc>
    Server &route(std::initializer_list<Method> methods, std::string pattern, Handler handler, Doc doc = {}) {
        m_router.route(methods, std::move(pattern), std::move(handler), std::move(doc));
        return *this;
    }

    // Auto-wrapped callables: void, HttpError, JsonResult<T>, or a task of
    // those, directly on Server like Router::route.
    template <typename F, typename Doc = openapi::NoDoc>
        requires(!std::is_convertible_v<std::decay_t<F>, Handler> &&
                 detail::is_adapted_callable<std::decay_t<F>>::value)
    Server &route(Method method, std::string pattern, F &&handler, Doc doc = {}) {
        m_router.route(method, std::move(pattern), std::forward<F>(handler), std::move(doc));
        return *this;
    }

    template <typename F, typename Doc = openapi::NoDoc>
        requires(!std::is_convertible_v<std::decay_t<F>, Handler> &&
                 detail::is_adapted_callable<std::decay_t<F>>::value)
    Server &route(std::initializer_list<Method> methods, std::string pattern, F &&handler, Doc doc = {}) {
        m_router.route(methods, std::move(pattern), std::forward<F>(handler), std::move(doc));
        return *this;
    }

    template <typename F, typename Doc = openapi::NoDoc>
        requires(!std::is_convertible_v<std::decay_t<F>, Handler> &&
                 detail::is_adapted_callable<std::decay_t<F>>::value)
    Server &route(const std::vector<Method> &methods, std::string pattern, F &&handler, Doc doc = {}) {
        m_router.route(methods, std::move(pattern), std::forward<F>(handler), std::move(doc));
        return *this;
    }

    template <typename Doc = openapi::NoDoc>
    Server &route(std::string_view method_token, std::string pattern, Handler handler, Doc doc = {}) {
        m_router.route(method_token, std::move(pattern), std::move(handler), std::move(doc));
        return *this;
    }

    template <typename F, typename Doc = openapi::NoDoc>
        requires(!std::is_convertible_v<std::decay_t<F>, Handler> &&
                 detail::is_adapted_callable<std::decay_t<F>>::value)
    Server &route(std::string_view method_token, std::string pattern, F &&handler, Doc doc = {}) {
        m_router.route(method_token, std::move(pattern), std::forward<F>(handler), std::move(doc));
        return *this;
    }

    Server &any(std::string pattern, Handler handler) {
        m_router.any(std::move(pattern), std::move(handler));
        return *this;
    }

    template <typename F>
        requires(!std::is_convertible_v<std::decay_t<F>, Handler> &&
                 detail::is_adapted_callable<std::decay_t<F>>::value)
    Server &any(std::string pattern, F &&handler) {
        m_router.any(std::move(pattern), std::forward<F>(handler));
        return *this;
    }

    Server &use(Middleware middleware) {
        m_router.use(std::move(middleware));
        return *this;
    }

    template <typename T> Server &state(std::shared_ptr<T> value) {
        if (m_started) {
            SIMPLE_HTTP_ERROR_LOG("Server::state() after start() ignored");
        } else {
            m_router.state<T>(std::move(value));
        }
        return *this;
    }

    Server &group(std::string prefix, std::vector<Middleware> middleware, std::function<void(Server &)> registrar) {
        m_router.group(std::move(prefix), std::move(middleware), [this, &registrar](Router &) { registrar(*this); });
        return *this;
    }

    Server &group(std::string prefix, std::function<void(Server &)> registrar) {
        return group(std::move(prefix), {}, std::move(registrar));
    }

    Server &merge(Router other) {
        m_router.merge(std::move(other));
        return *this;
    }

    Server &nest(std::string prefix, Router other) {
        m_router.nest(std::move(prefix), std::move(other));
        return *this;
    }

    Server &cors(middleware::CorsConfig config) {
        m_router.use(middleware::cors(std::move(config)));
        return *this;
    }

    Server &static_files(std::string prefix, std::filesystem::path root, std::size_t max_bytes = 64 * 1024 * 1024) {
        m_router.static_files(std::move(prefix), std::move(root), max_bytes);
        return *this;
    }

    Server &fallback(Handler handler) {
        m_router.fallback(std::move(handler));
        return *this;
    }

    [[nodiscard]] openapi::OpenApiSpec &openapi() noexcept { return m_router.openapi(); }

    Server &serve_openapi(std::string path = "/openapi.json") {
        m_router.serve_openapi(std::move(path));
        return *this;
    }

    Server &serve_swagger_ui(std::string path = "/swagger", std::string spec_url = "/openapi.json") {
        m_router.serve_swagger_ui(std::move(path), std::move(spec_url));
        return *this;
    }

    // The first worker's io_context. Valid after start(); with
    // worker_threads == 1 this is the executor handlers run on, which is what
    // a handler needs to construct a Client or timer without hopping threads.
    [[nodiscard]] corosio::io_context &context() {
        if (m_workers.empty()) {
            throw std::logic_error("Server::context() requires a started server");
        }
        return m_workers.front()->context;
    }

  private:
    friend class detail::UnixListenerExtension;

    [[nodiscard]] bool on_worker_thread() const noexcept { return t_current_worker_server == this; }

    // Hint only: one thread runs each context. 2 keeps the scheduler's
    // cross-thread dispatch path enabled so stop() can cancel idle sessions
    // from the owning thread; it does not create a second run thread.
    static constexpr unsigned kWorkerConcurrencyHint = 2;

    struct Worker {
        explicit Worker(const corosio::io_context_options &options) : context(options, kWorkerConcurrencyHint) {}
#if defined(BOOST_COROSIO_HAS_EPOLL) && BOOST_COROSIO_HAS_EPOLL
        Worker(corosio::epoll_t, const corosio::io_context_options &options)
            : context(corosio::epoll, options, kWorkerConcurrencyHint) {}
#endif
#if defined(BOOST_COROSIO_HAS_URING) && BOOST_COROSIO_HAS_URING
        Worker(corosio::uring_t, const corosio::io_context_options &options)
            : context(corosio::uring, options, kWorkerConcurrencyHint) {}
#endif

        corosio::io_context context;
        std::stop_source stop;
        std::atomic<bool> stop_signaled{false};
        std::vector<std::optional<corosio::tcp_acceptor>> acceptors;
        capy::async_event keep_alive;
        std::thread thread;
    };

    static std::unique_ptr<Worker> make_worker(IoBackend backend, const corosio::io_context_options &options) {
        switch (backend) {
        case IoBackend::Epoll:
#if defined(BOOST_COROSIO_HAS_EPOLL) && BOOST_COROSIO_HAS_EPOLL
            return std::make_unique<Worker>(corosio::epoll, options);
#else
            break;
#endif
        case IoBackend::Uring:
#if defined(BOOST_COROSIO_HAS_URING) && BOOST_COROSIO_HAS_URING
            return std::make_unique<Worker>(corosio::uring, options);
#else
            break;
#endif
        }
        return nullptr;
    }

    [[nodiscard]] static Error open_acceptor(corosio::tcp_acceptor &acceptor, corosio::endpoint endpoint,
                                             bool shared_port) {
        const auto family = endpoint.is_v4() ? corosio::family::v4 : corosio::family::v6;
        if (auto ec = acceptor.open(family)) {
            return ec;
        }
        (void)acceptor.set_option(corosio::socket_option::reuse_address{true});
        if (shared_port) {
            (void)acceptor.set_option(corosio::socket_option::reuse_port{true});
        }
        if (auto ec = acceptor.bind(endpoint)) {
            return ec;
        }
        return acceptor.listen(128);
    }

    [[nodiscard]] Error init_listener_tls() {
        for (auto &listener : m_listeners) {
            if (!listener.config.tls.has_value()) {
                continue;
            }
            listener.tls = std::make_shared<corosio::tls_context>();
            if (auto ec = configure_tls(*listener.config.tls, *listener.tls)) {
                m_listeners.clear();
                return ec;
            }
        }
        return Error{};
    }

    void reset_runtime() {
        m_workers.clear();
        m_runtime.active_connections.store(0, std::memory_order_relaxed);
        m_runtime.active_requests.store(0, std::memory_order_relaxed);
        m_runtime.draining.store(false, std::memory_order_relaxed);
        m_router.set_request_counter(&m_runtime.active_requests);
    }

    static capy::task<> request_worker_stop_task(std::stop_source *source) {
        source->request_stop();
        co_return;
    }

    static capy::task<> close_worker_acceptors_task(Worker *worker) {
        for (auto &acceptor : worker->acceptors) {
            if (acceptor.has_value()) {
                acceptor->close();
            }
        }
        co_return;
    }

    // Close TCP acceptors on their owning executors as soon as shutdown starts,
    // so the kernel no longer accepts new connections during the grace period.
    void stop_accepting() noexcept {
        for (auto &worker : m_workers) {
            if (!worker || worker->context.stopped() || !worker->thread.joinable()) {
                continue;
            }
            if (worker->context.get_executor().running_in_this_thread()) {
                for (auto &acceptor : worker->acceptors) {
                    if (acceptor.has_value()) {
                        acceptor->close();
                    }
                }
                continue;
            }
            capy::run_async(worker->context.get_executor())(close_worker_acceptors_task(worker.get()));
        }
    }

    // Ask every worker to request its own stop token from its executor so
    // coroutine/timer stop callbacks are touched only by their owner thread.
    void signal_worker_stops() noexcept {
        for (auto &worker : m_workers) {
            if (!worker || worker->stop_signaled.exchange(true, std::memory_order_acq_rel)) {
                continue;
            }
            if (worker->context.stopped() || !worker->thread.joinable() ||
                worker->context.get_executor().running_in_this_thread()) {
                worker->stop.request_stop();
                continue;
            }
            capy::run_async(worker->context.get_executor())(request_worker_stop_task(&worker->stop));
        }
    }

    void request_worker_stop() noexcept {
        m_runtime.draining.store(true, std::memory_order_relaxed);
        signal_worker_stops();
        for (auto &worker : m_workers) {
            worker->context.stop();
        }
    }

    void stop_workers() noexcept {
        request_worker_stop();
        for (auto &worker : m_workers) {
            if (worker->thread.joinable()) {
                worker->thread.join();
            }
        }
    }

    void cleanup_extensions() noexcept {
        for (auto &extension : m_listener_extensions) {
            extension->close_acceptors(*this);
            extension->cleanup(*this);
        }
    }

    // Called after workers stopped and before m_workers.clear() destroys the
    // io_contexts; components that cached raw context pointers drop them now.
    void release_worker_contexts() noexcept {
        for (auto &worker : m_workers) {
            detail::run_context_release_hooks(&worker->context);
        }
    }

    void cleanup_workers() noexcept {
        stop_workers();
#if defined(SIMPLE_HTTP_ENABLE_HTTP3)
        cleanup_quic();
#endif
        cleanup_extensions();
        release_worker_contexts();
        m_workers.clear();
    }

    template <typename Predicate>
    static void wait_until(Predicate &&predicate, std::chrono::steady_clock::time_point deadline) {
        while (!predicate() && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds{2});
        }
    }

    [[nodiscard]] static Error configure_tls(const TlsConfig &config, corosio::tls_context &tls) {
        if (auto ec = tls.set_min_protocol_version(config.min_version)) {
            return ec;
        }
        if (auto ec = tls.use_certificate_chain_file(config.certificate_chain_file)) {
            return ec;
        }
        if (auto ec = tls.use_private_key_file(config.private_key_file, corosio::tls_file_format::pem)) {
            return ec;
        }
        if (config.mutual) {
            std::ifstream input(config.ca_file, std::ios::binary);
            if (!input) {
                return make_error_code(std::errc::no_such_file_or_directory);
            }
            const std::string ca((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
            if (ca.empty()) {
                return make_error_code(std::errc::invalid_argument);
            }
            if (auto ec = tls.add_certificate_authority(ca)) {
                return ec;
            }
            if (auto ec = tls.set_verify_mode(corosio::tls_verify_mode::require_peer)) {
                return ec;
            }
        }
        if (auto ec = config.alpn_http2 ? tls.set_alpn({"h2", "http/1.1"}) : tls.set_alpn({"http/1.1"})) {
            return ec;
        }
        if (config.setup) {
            config.setup(tls);
        }
        return {};
    }

    // Effective listener set: explicit listeners win, else one synthesized from
    // the legacy single-listener fields.
    void build_listeners() {
        m_listeners.clear();
        if (!m_config.listeners.empty()) {
            for (const auto &config : m_config.listeners) {
                ListenerRuntime listener;
                listener.config = config;
                m_listeners.push_back(std::move(listener));
            }
        } else if (m_listener_extensions.empty()) {
            ListenerRuntime listener;
            listener.config.listen = m_config.listen;
            listener.config.h1_limits = m_config.h1_limits;
            listener.config.h2_limits = m_config.h2_limits;
            listener.config.tcp_no_delay = m_config.tcp_no_delay;
            listener.config.max_connections = m_config.max_connections;
            listener.config.tls = m_config.tls;
            listener.config.plaintext = m_config.h2_only
                                            ? PlaintextProtocols::Http2
                                            : (m_config.h2c ? PlaintextProtocols::Both : PlaintextProtocols::Http1);
            m_listeners.push_back(std::move(listener));
        }
        for (auto &listener : m_listeners) {
            if (listener.config.max_connections == 0) {
                listener.config.max_connections = m_config.max_connections;
            } else if (m_config.max_connections != 0) {
                listener.config.max_connections = std::min(listener.config.max_connections, m_config.max_connections);
            }
            if (!listener.config.observer) {
                listener.config.observer = m_config.observer;
            }
            // Go's ConfigureServer: h2 IdleTimeout 0 falls back to the HTTP/1
            // IdleTimeout, then to ReadTimeout.
            if (listener.config.h2_limits.idle_timeout.count() == 0) {
                const auto &h1 = listener.config.h1_limits;
                listener.config.h2_limits.idle_timeout =
                    h1.idle_timeout.count() != 0 ? h1.idle_timeout : h1.read_timeout;
            }
        }
        for (std::size_t i = 0; i < m_listeners.size(); ++i) {
            if (m_listeners[i].config.name.empty()) {
                m_listeners[i].config.name = "listener-" + std::to_string(i);
            }
            m_listeners[i].active->store(0, std::memory_order_relaxed);
        }
    }

#if defined(SIMPLE_HTTP_ENABLE_HTTP3)
    struct QuicState {
        H3Limits limits{};
        std::shared_ptr<quic::QuicTlsContext> tls;
        std::shared_ptr<quic::SharedCidRegistry<quic::QuicConnection>> cids;
        std::vector<std::shared_ptr<quic::QuicEndpoint>> endpoints;
        std::array<std::uint8_t, 32> secret{};
        std::shared_ptr<std::atomic<std::size_t>> active;
        std::shared_ptr<std::atomic<std::size_t>> global_active;
    };

    [[nodiscard]] Error configure_quic() {
        if (!m_config.quic.enable) {
            return Error{};
        }
        if (m_workers.empty()) {
            return make_error_code(std::errc::invalid_argument);
        }
        try {
            const h3::Settings settings = h3::make_settings(m_config.quic.h3_limits);
            quic::QuicEarlyDataConfig early;
            early.enabled = m_config.quic.endpoint.connection.enable_zero_rtt;
            early.ticket_appdata = h3::encode_ticket_settings(settings);
            early.validate_ticket_appdata = [settings](std::string_view ticket) {
                return h3::ticket_settings_compatible_for_zero_rtt(ticket, settings);
            };
            m_quic.tls = std::make_shared<quic::QuicTlsContext>(m_config.quic.tls, std::move(early));

            quic::QuicEndpointConfig endpoint_config = m_config.quic.endpoint;
            if (RAND_bytes(m_quic.secret.data(), static_cast<int>(m_quic.secret.size())) != 1) {
                m_quic.tls.reset();
                return make_error_code(std::errc::io_error);
            }
            endpoint_config.shared_secret = m_quic.secret;
            endpoint_config.use_shared_secret = true;
            m_quic.active = std::make_shared<std::atomic<std::size_t>>(0);
            // Share the global counter with TCP's active_connections so the
            // server-wide budget, stop() drain and active_connections() include
            // QUIC connections. The aliasing shared_ptr does not own the atomic.
            m_quic.global_active = std::shared_ptr<std::atomic<std::size_t>>(&m_runtime.active_connections,
                                                                             [](std::atomic<std::size_t> *) {});
            endpoint_config.active = m_quic.active;
            endpoint_config.global_active = m_quic.global_active;
            endpoint_config.draining = &m_runtime.draining;
            endpoint_config.max_connections = m_config.quic.endpoint.max_connections;
            endpoint_config.global_max_connections = m_config.max_connections;
            m_quic.cids = std::make_shared<quic::SharedCidRegistry<quic::QuicConnection>>();

            std::uint16_t port = m_config.quic.port;
            for (auto &worker : m_workers) {
                const std::stop_token worker_stop = worker->stop.get_token();
                const auto serve = [this, worker_stop](std::shared_ptr<quic::QuicConnection> connection,
                                                       std::function<void()> done) {
                    auto engine = std::make_shared<h3::H3Engine>(std::move(connection), m_quic.limits,
                                                                 m_config.observer, worker_stop);
                    engine->run(m_router, std::move(done));
                };
                auto endpoint = std::make_shared<quic::QuicEndpoint>(worker->context, m_quic.tls->native_handle(),
                                                                     endpoint_config, serve, m_quic.cids);
                const quic::Endpoint bind = quic::Endpoint::from(corosio::endpoint(corosio::ipv4_address::any(), port));
                error_code ec;
                if (!endpoint->open(bind, /*reuse_port=*/true, ec)) {
                    cleanup_quic();
                    return ec;
                }
                if (port == 0) {
                    port = endpoint->port();
                }
                m_quic.endpoints.push_back(std::move(endpoint));
            }

            // The Alt-Svc value needs the bound port, so it is rendered only
            // after open(). Every engine created from here on copies it.
            m_quic.limits = m_config.quic.h3_limits;
            m_quic.limits.h3_alt_svc = m_config.quic.alt_svc;
            m_quic.limits.h3_alt_svc_max_age = m_config.quic.alt_svc_max_age;
            m_quic.limits.alt_svc = m_quic.limits.render_alt_svc(port);
            // Every TCP listener advertises the QUIC endpoint, not just h3.
            for (auto &listener : m_listeners) {
                listener.config.h1_limits.alt_svc = m_quic.limits.alt_svc;
                listener.config.h2_limits.alt_svc = m_quic.limits.alt_svc;
            }
            for (auto &endpoint : m_quic.endpoints) {
                endpoint->start();
            }
            return Error{};
        } catch (const std::exception &) {
            cleanup_quic();
            return make_error_code(std::errc::invalid_argument);
        }
    }

    void cleanup_quic() noexcept {
        for (auto &endpoint : m_quic.endpoints) {
            endpoint->close();
        }
        m_quic.endpoints.clear();
        m_quic.cids.reset();
        m_quic.tls.reset();
    }

    void shutdown_quic() noexcept {
        for (std::size_t i = 0; i < m_quic.endpoints.size() && i < m_workers.size(); ++i) {
            if (m_workers[i]->context.stopped()) {
                continue;
            }
            auto done = std::make_shared<std::binary_semaphore>(0);
            capy::run_async(m_workers[i]->context.get_executor())(shutdown_quic_endpoint(m_quic.endpoints[i], done));
            (void)done->try_acquire_for(std::chrono::seconds(1));
        }
    }

    static capy::task<> shutdown_quic_endpoint(std::shared_ptr<quic::QuicEndpoint> endpoint,
                                               std::shared_ptr<std::binary_semaphore> done) {
        endpoint->shutdown_on_executor();
        done->release();
        co_return;
    }
#endif

    // Order matters: sessions reference the router and TLS context for as long
    // as the io_context may still destroy their frames, so both are declared
    // before it.
    ServerRuntime m_runtime;
    ServerConfig m_config;
    std::vector<ListenerRuntime> m_listeners;
    std::vector<std::shared_ptr<detail::ServerListenerExtension>> m_listener_extensions;
    Router m_router;
#if defined(SIMPLE_HTTP_ENABLE_HTTP3)
    QuicState m_quic;
#endif
    std::vector<std::unique_ptr<Worker>> m_workers;
    mutable std::mutex m_lifecycle_mutex;
    std::atomic<bool> m_started{false};
    inline static thread_local const Server *t_current_worker_server = nullptr;
};

} // namespace simple_http

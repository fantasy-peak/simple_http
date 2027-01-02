#pragma once

// Opt-in Unix-domain socket listener support. Include this header explicitly
// (after or instead of server.h) to enable UnixListenerConfig and
// Server::listen_unix without making regular builds parse corosio's
// local-stream headers.

#include <simple_http/server/server.h>

#include <cstdio>
#include <memory>
#include <string>
#include <sys/stat.h>
#include <utility>
#include <vector>

#include <boost/corosio/local_endpoint.hpp>
#include <boost/corosio/local_stream_acceptor.hpp>
#include <boost/corosio/local_stream_socket.hpp>

#if defined(_WIN32)
#include <winsock2.h>
#else
#include <unistd.h>
#endif

namespace simple_http {

// Unix-domain stream listener. `path` is a filesystem path, or an abstract
// name on Linux when it starts with '@' or '\0'. Abstract sockets have no
// file to unlink.
struct UnixListenerConfig {
    std::string name;
    std::string path;
    H1Limits h1_limits{};
    H2Limits h2_limits{};
    PlaintextProtocols plaintext = PlaintextProtocols::Http1;
    bool unlink_existing = false;
    bool unlink_on_stop = true;
    int backlog = 128;
    std::size_t max_connections = 0;
    std::optional<TlsConfig> tls;
    std::function<void(corosio::local_stream_acceptor &)> listener_setup;
    std::function<void(corosio::local_stream_socket &)> socket_setup;
    std::shared_ptr<ServerObserver> observer;
};

namespace detail {

struct UnixListenerRuntime {
    UnixListenerConfig config;
    corosio::local_endpoint endpoint;
    std::shared_ptr<corosio::tls_context> tls;
    std::shared_ptr<std::atomic<std::size_t>> active{std::make_shared<std::atomic<std::size_t>>(0)};
    bool bound{false};
    bool has_identity{false};
    std::uint64_t bound_dev{0};
    std::uint64_t bound_ino{0};
};

inline bool unix_path_is_bound_socket(std::string_view path, std::uint64_t dev, std::uint64_t ino) noexcept {
    struct stat st{};
#if defined(_WIN32)
    if (::stat(std::string{path}.c_str(), &st) != 0) {
        return false;
    }
#else
    if (::lstat(std::string{path}.c_str(), &st) != 0) {
        return false;
    }
#endif
#if defined(S_ISSOCK)
    if (!S_ISSOCK(st.st_mode)) {
        return false;
    }
#endif
    return static_cast<std::uint64_t>(st.st_dev) == dev && static_cast<std::uint64_t>(st.st_ino) == ino;
}

inline void close_unix_handle(corosio::native_handle_type handle) noexcept {
#if defined(_WIN32)
    if (handle != static_cast<corosio::native_handle_type>(~std::uintptr_t{0})) {
        (void)::closesocket(static_cast<SOCKET>(handle));
    }
#else
    if (handle >= 0) {
        (void)::close(handle);
    }
#endif
}

struct UnixPendingHandle {
    corosio::native_handle_type handle{};
    bool valid = false;

    UnixPendingHandle() = default;
    explicit UnixPendingHandle(corosio::native_handle_type value) noexcept : handle(value), valid(true) {}
    UnixPendingHandle(const UnixPendingHandle &) = delete;
    UnixPendingHandle &operator=(const UnixPendingHandle &) = delete;
    ~UnixPendingHandle() { reset(); }

    [[nodiscard]] corosio::native_handle_type take() noexcept {
        valid = false;
        return handle;
    }
    void restore(corosio::native_handle_type value) noexcept {
        handle = value;
        valid = true;
    }
    void reset() noexcept {
        if (valid) {
            close_unix_handle(handle);
            valid = false;
        }
    }
};

struct UnixActiveCounter {
    ServerRuntime &runtime;
    std::atomic<std::size_t> &listener_active;

    UnixActiveCounter(ServerRuntime &server_runtime, std::atomic<std::size_t> &active)
        : runtime(server_runtime), listener_active(active) {}
    UnixActiveCounter(const UnixActiveCounter &) = delete;
    UnixActiveCounter &operator=(const UnixActiveCounter &) = delete;
    ~UnixActiveCounter() {
        runtime.active_connections.fetch_sub(1, std::memory_order_relaxed);
        listener_active.fetch_sub(1, std::memory_order_relaxed);
    }
};

inline std::string unix_peer_string(const corosio::local_stream_socket &socket) {
    const auto endpoint = socket.remote_endpoint();
    const auto path = endpoint.path();
    if (path.empty()) {
        return "@";
    }
#if defined(__linux__)
    if (path.front() == '\0') {
        return "@" + std::string{path.substr(1)};
    }
#endif
    return std::string{path};
}

inline capy::task<> dispatch_unix_session(corosio::local_stream_socket peer, Router &router,
                                          const UnixListenerRuntime &listener, ServerRuntime &runtime,
                                          std::string peer_text, corosio::io_context &context) {
    const auto &config = listener.config;
    if (listener.tls != nullptr) {
        co_await tls_session(std::move(peer), *listener.tls, router, config, std::move(peer_text), context,
                             &runtime.draining);
        co_return;
    }
    co_await dispatch_plain_session(std::move(peer), router, config, std::move(peer_text), context, &runtime.draining);
}

inline capy::task<> dispatch_unix_local([[maybe_unused]] std::shared_ptr<UnixActiveCounter> active,
                                        corosio::local_stream_socket peer, Router &router,
                                        const UnixListenerRuntime &listener, ServerRuntime &runtime,
                                        std::string peer_text, corosio::io_context &context) {
    co_await dispatch_unix_session(std::move(peer), router, listener, runtime, std::move(peer_text), context);
}

inline capy::task<> dispatch_unix_remote([[maybe_unused]] std::shared_ptr<UnixActiveCounter> active,
                                         std::shared_ptr<UnixPendingHandle> pending, Router &router,
                                         const UnixListenerRuntime &listener, ServerRuntime &runtime,
                                         std::string peer_text, corosio::io_context &context) {
    corosio::local_stream_socket peer(context);
    const auto handle = pending->take();
    if (auto ec = peer.assign(handle)) {
        pending->restore(handle);
        co_return;
    }
    co_await dispatch_unix_session(std::move(peer), router, listener, runtime, std::move(peer_text), context);
}

inline capy::task<> unix_accept_loop(corosio::io_context &context, corosio::local_stream_acceptor &acceptor,
                                     UnixListenerRuntime &listener, Router &router, ServerRuntime &runtime,
                                     std::stop_token token,
                                     std::vector<std::pair<corosio::io_context *, std::stop_token>> targets) {
    const auto executor = context.get_executor();
    std::size_t next_target = 0;
    std::chrono::milliseconds backoff{5};
    for (;;) {
        auto [ec, peer] = co_await acceptor.accept();
        if (ec) {
            if (token.stop_requested() || ec == std::errc::operation_canceled || ec == std::errc::bad_file_descriptor) {
                co_return;
            }
            (void)co_await corosio::delay(backoff);
            backoff = std::min(backoff * 2, std::chrono::milliseconds{1000});
            continue;
        }
        backoff = std::chrono::milliseconds{5};
        if (runtime.draining.load(std::memory_order_relaxed)) {
            peer.close();
            continue;
        }
        if (listener.config.max_connections != 0 &&
            listener.active->load(std::memory_order_relaxed) >= listener.config.max_connections) {
            peer.close();
            continue;
        }
        if (listener.config.socket_setup) {
            try {
                listener.config.socket_setup(peer);
            } catch (...) {
                peer.close();
                continue;
            }
        }
        auto peer_text = unix_peer_string(peer);
        runtime.active_connections.fetch_add(1, std::memory_order_relaxed);
        listener.active->fetch_add(1, std::memory_order_relaxed);
        auto counter = std::make_shared<UnixActiveCounter>(runtime, *listener.active);
        corosio::io_context *target = &context;
        std::stop_token target_token = token;
        if (!targets.empty()) {
            target = targets[next_target % targets.size()].first;
            target_token = targets[next_target % targets.size()].second;
            ++next_target;
        }
        if (target == &context) {
            auto task = dispatch_unix_local(std::move(counter), std::move(peer), router, listener, runtime,
                                            std::move(peer_text), context);
            capy::run_async(executor, token)(std::move(task));
        } else {
            auto [release_ec, handle] = peer.release();
            if (release_ec) {
                counter.reset();
                continue;
            }
            auto pending = std::make_shared<UnixPendingHandle>(handle);
            auto task = dispatch_unix_remote(std::move(counter), std::move(pending), router, listener, runtime,
                                             std::move(peer_text), *target);
            capy::run_async(target->get_executor(), std::move(target_token))(std::move(task));
        }
    }
}

class UnixListenerExtension final : public ServerListenerExtension {
  public:
    explicit UnixListenerExtension(UnixListenerConfig config) { m_runtime.config = std::move(config); }

    Error prepare(Server &server) override {
        auto &runtime = m_runtime;
        runtime.endpoint = {};
        runtime.tls.reset();
        runtime.bound = false;
        runtime.has_identity = false;
        runtime.bound_dev = 0;
        runtime.bound_ino = 0;
        runtime.active->store(0, std::memory_order_relaxed);
        m_acceptor.reset();
        if (runtime.config.path.empty()) {
            return make_error_code(std::errc::invalid_argument);
        }
        std::string endpoint_path = runtime.config.path;
#if defined(__linux__)
        // Go net.UnixAddr convention: a leading '@' names an abstract socket.
        if (!endpoint_path.empty() && endpoint_path.front() == '@') {
            endpoint_path.front() = '\0';
        }
#endif
        if (!endpoint_path.empty() && endpoint_path.front() != '\0') {
            const std::filesystem::path configured{endpoint_path};
            if (configured.is_relative()) {
                std::error_code abs_ec;
                const auto absolute = std::filesystem::absolute(configured, abs_ec);
                if (!abs_ec) {
                    endpoint_path = absolute.string();
                }
            }
        }
        auto [ec, endpoint] = corosio::make_local_endpoint(endpoint_path);
        if (ec) {
            return ec;
        }
        runtime.endpoint = endpoint;
        if (runtime.config.max_connections == 0) {
            runtime.config.max_connections = server.m_config.max_connections;
        } else if (server.m_config.max_connections != 0) {
            runtime.config.max_connections = std::min(runtime.config.max_connections, server.m_config.max_connections);
        }
        if (!runtime.config.observer) {
            runtime.config.observer = server.m_config.observer;
        }
        if (runtime.config.name.empty()) {
            runtime.config.name = "unix";
        }
        if (runtime.config.h2_limits.idle_timeout.count() == 0) {
            const auto &h1 = runtime.config.h1_limits;
            runtime.config.h2_limits.idle_timeout = h1.idle_timeout.count() != 0 ? h1.idle_timeout : h1.read_timeout;
        }
        if (runtime.config.tls.has_value()) {
            runtime.tls = std::make_shared<corosio::tls_context>();
            if (auto ec = Server::configure_tls(*runtime.config.tls, *runtime.tls)) {
                runtime.tls.reset();
                return ec;
            }
        }
        return Error{};
    }

    Error start_worker(Server &, unsigned worker_index, corosio::io_context &context) override {
        if (worker_index != 0 || m_acceptor.has_value()) {
            return Error{};
        }
        auto &runtime = m_runtime;
        m_acceptor.emplace(context);
        auto &acceptor = *m_acceptor;
        if (auto ec = acceptor.open()) {
            m_acceptor.reset();
            return ec;
        }
        const auto bind_opt =
            runtime.config.unlink_existing ? corosio::bind_option::unlink_existing : corosio::bind_option::none;
        if (auto ec = acceptor.bind(runtime.endpoint, bind_opt)) {
            m_acceptor.reset();
            return ec;
        }
        runtime.bound = true;
        {
            struct stat st{};
#if defined(_WIN32)
            const int stat_rc = ::stat(std::string{runtime.endpoint.path()}.c_str(), &st);
#else
            const int stat_rc = ::lstat(std::string{runtime.endpoint.path()}.c_str(), &st);
#endif
            if (!runtime.endpoint.is_abstract() && !runtime.endpoint.empty() && stat_rc == 0) {
                runtime.has_identity = true;
                runtime.bound_dev = static_cast<std::uint64_t>(st.st_dev);
                runtime.bound_ino = static_cast<std::uint64_t>(st.st_ino);
            }
        }
        const int backlog = runtime.config.backlog > 0 ? runtime.config.backlog : 128;
        if (auto ec = acceptor.listen(backlog)) {
            return ec;
        }
        if (runtime.config.listener_setup) {
            try {
                runtime.config.listener_setup(acceptor);
            } catch (...) {
                // The acceptor references the worker's io_context. Start()
                // destroys that local worker while unwinding, before its catch
                // invokes cleanup_extensions(), so release the acceptor here
                // while the context is still alive.
                m_acceptor.reset();
                throw;
            }
        }
        return Error{};
    }

    void start_accept(Server &server) override {
        if (!m_acceptor.has_value() || server.m_workers.empty()) {
            return;
        }
        std::vector<std::pair<corosio::io_context *, std::stop_token>> targets;
        targets.reserve(server.m_workers.size());
        for (auto &worker : server.m_workers) {
            targets.emplace_back(&worker->context, worker->stop.get_token());
        }
        auto &first_worker = *server.m_workers.front();
        capy::run_async(first_worker.context.get_executor(), first_worker.stop.get_token())(
            unix_accept_loop(first_worker.context, *m_acceptor, m_runtime, server.m_router, server.m_runtime,
                             first_worker.stop.get_token(), std::move(targets)));
    }

    void close_acceptors(Server &) noexcept override {
        if (m_acceptor.has_value()) {
            m_acceptor->close();
            m_acceptor.reset();
        }
    }

    void cleanup(Server &) noexcept override {
        if (!m_runtime.bound) {
            return;
        }
        m_runtime.bound = false;
        if (!m_runtime.config.unlink_on_stop || m_runtime.endpoint.empty() || m_runtime.endpoint.is_abstract()) {
            return;
        }
        if (!m_runtime.has_identity) {
            return;
        }
        const std::string path{m_runtime.endpoint.path()};
        if (!path.empty() && unix_path_is_bound_socket(path, m_runtime.bound_dev, m_runtime.bound_ino)) {
            (void)::unlink(path.c_str());
        }
    }

  private:
    UnixListenerRuntime m_runtime;
    std::optional<corosio::local_stream_acceptor> m_acceptor;
};

} // namespace detail

inline Server &Server::listen(UnixListenerConfig config) {
    if (!m_started) {
        if (config.name.empty()) {
            config.name = "unix-" + std::to_string(m_listener_extensions.size());
        }
        m_listener_extensions.push_back(std::make_shared<detail::UnixListenerExtension>(std::move(config)));
    }
    return *this;
}

inline Server &Server::listen_unix(std::string path, UnixListenerConfig config) {
    config.path = std::move(path);
    return listen(std::move(config));
}

inline Server &Server::listen_unix(std::string path) { return listen_unix(std::move(path), UnixListenerConfig{}); }

} // namespace simple_http

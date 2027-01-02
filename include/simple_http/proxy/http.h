#pragma once

// Streaming HTTP/1.1 + HTTP/2 reverse proxy (with unified WebSocket Upgrade).
//
// Request and response bodies are forwarded incrementally with bounded
// per-exchange memory and end-to-end backpressure. Errors before the response
// head map to 502/504; errors after it abort the downstream connection/stream.

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

#include <boost/capy/ex/async_event.hpp>
#include <boost/capy/when_any.hpp>

#include "simple_http/client/client.h"
#include "simple_http/core/http_field.h"
#include "simple_http/core/http_status.h"
#include "simple_http/core/logging.h"
#include "simple_http/core/types.h"
#include "simple_http/core/url_parse.h"
#include "simple_http/detail/context_hooks.h"
#include "simple_http/http/handler_types.h"
#include "simple_http/http/hijack.h"
#include "simple_http/http/request.h"
#include "simple_http/http/response.h"
#include "simple_http/proxy/config.h"
#include "simple_http/proxy/websocket.h"

namespace simple_http::detail {

inline bool proxy_drops_request_field(std::string_view name) {
    return is_hop_by_hop_field(name) || name == field::forwarded || name == field::x_forwarded_for ||
           name == field::x_forwarded_host || name == field::x_forwarded_proto || name == field::host ||
           name == field::x_real_ip;
}

inline bool proxy_drops_response_field(std::string_view name) {
    return is_hop_by_hop_field(name) || name == field::content_length || name == field::transfer_encoding;
}

inline bool proxy_drops_by_token(std::string_view name, const std::vector<std::string> &tokens) {
    return std::find(tokens.begin(), tokens.end(), name) != tokens.end();
}

inline bool proxy_is_timeout(Error ec) {
    return ec == std::errc::timed_out || ec == capy::cond::timeout ||
           is_client_error(ec, ClientErrc::response_head_timeout) || is_client_error(ec, ClientErrc::body_idle_timeout);
}

// A cancelled downstream request must not be turned into a fresh upstream
// error response: the scope that cancelled it (timeout middleware, handler
// abort, server shutdown) owns the response/connection decision.
inline bool proxy_downstream_cancelled(const Request &req) noexcept {
    const CancelToken &token = req.cancel_token();
    return token.valid() && token.cancelled();
}

inline std::optional<std::size_t> proxy_parse_content_length(const Headers &headers, Error &ec) {
    ec.clear();
    const auto value = headers.get(field::content_length);
    if (!value.has_value()) {
        return std::nullopt;
    }
    if (headers.count(field::content_length) != 1 || value->empty()) {
        ec = make_error_code(std::errc::protocol_error);
        return std::nullopt;
    }
    std::size_t parsed = 0;
    const auto [ptr, parse_ec] = std::from_chars(value->data(), value->data() + value->size(), parsed);
    if (parse_ec != std::errc{} || ptr != value->data() + value->size()) {
        ec = make_error_code(std::errc::protocol_error);
        return std::nullopt;
    }
    return parsed;
}

inline std::string proxy_authority(std::string_view host, std::uint16_t port) {
    std::string out;
    if (host.find(':') != std::string_view::npos && (host.empty() || host.front() != '[')) {
        out.push_back('[');
        out.append(host);
        out.push_back(']');
    } else {
        out.append(host);
    }
    out.push_back(':');
    out.append(std::to_string(port));
    return out;
}

inline std::string proxy_join_path(std::string_view base, std::string_view path) {
    if (base.empty()) {
        return std::string(path);
    }
    std::string out(base);
    while (out.size() > 1 && out.back() == '/') {
        out.pop_back();
    }
    if (out == "/") {
        out.clear();
    }
    if (path.empty() || path.front() != '/') {
        out.push_back('/');
    }
    out.append(path);
    return out;
}

inline std::optional<std::string> proxy_upgrade_protocol(const Request &req) {
    if (req.is_websocket() && req.method() == Method::Connect) {
        return std::string{"websocket"};
    }
    if (req.version() != Version::Http11 && req.version() != Version::Http1) {
        return std::nullopt;
    }
    if (!header_has_token(req.headers(), field::connection, field::upgrade)) {
        return std::nullopt;
    }
    const auto value = req.header(field::upgrade);
    if (!value.has_value()) {
        return std::nullopt;
    }
    const std::string_view token = trim_ows(*value);
    if (token.empty() || !is_http_token(token)) {
        return std::nullopt;
    }
    return std::string(token);
}

inline bool proxy_upgrade_allowed(const proxy::ProxyConfig &cfg, std::string_view protocol) {
    switch (cfg.upgrade) {
    case proxy::UpgradePolicy::Reject:
        return false;
    case proxy::UpgradePolicy::Forward:
        return true;
    case proxy::UpgradePolicy::Allowlist:
        for (const auto &item : cfg.allowed_upgrades) {
            if (iequals_ci(item, protocol)) {
                return true;
            }
        }
        return false;
    }
    return false;
}

inline ClientConfig proxy_client_config(const proxy::ProxyConfig &cfg) {
    const auto &t = cfg.target;
    ClientConfig cc;
    cc.verify_peer = t.verify_peer;
    cc.ca_file = t.ca_file;
    cc.certificate_chain_file = t.certificate_chain_file;
    cc.private_key_file = t.private_key_file;
    cc.max_redirects = 0;
    cc.default_version = t.version;
    cc.enable_http2 =
        cfg.pool.enable_http2 || t.version == HttpVersionPolicy::Http2 || t.version == HttpVersionPolicy::Auto;
    cc.auto_decompress = false;
    cc.cookies = false;
    cc.max_retries = 0;
    cc.retry_statuses.clear();
    cc.request_timeout = t.total_timeout;
    cc.response_header_timeout = t.response_header_timeout;
    cc.connect_timeout = t.connect_timeout;
    cc.tls_handshake_timeout = t.tls_handshake_timeout;
    cc.read_idle_timeout = t.body_idle_timeout;
    cc.write_byte_timeout = t.write_byte_timeout;
    cc.max_header_bytes = t.max_response_header_bytes;
    cc.keep_alive = true;
    cc.max_idle_connections_per_host = cfg.pool.max_idle_connections_per_host;
    cc.max_connections_per_host = cfg.pool.max_connections_per_host;
    cc.idle_connection_timeout = cfg.pool.idle_connection_timeout;
    cc.tcp_no_delay = true;
    cc.resolve = t.resolve;
    cc.dial_context = t.dial_context;
    return cc;
}

inline capy::task<Result<std::unique_ptr<ClientStream>>>
proxy_open_stream(proxy::ProxyTransport &transport, const std::string &url, const StreamOptions &options,
                  const proxy::RetryPolicy &policy, bool idempotent) {
    const int stale_retries = std::max(0, policy.max_attempts_on_stale_connection);
    int stale_used = 0;
    bool connect_retry_used = false;
    for (;;) {
        auto [ec, stream] = co_await transport.open_stream(url, options);
        if (!ec) {
            co_return Result<std::unique_ptr<ClientStream>>{Error{}, std::move(stream)};
        }
        const bool stale = ec == std::errc::connection_reset || ec == std::errc::broken_pipe ||
                           ec == std::errc::connection_aborted || ec == std::errc::not_connected ||
                           ec == capy::cond::eof;
        if (stale && idempotent && stale_used < stale_retries) {
            ++stale_used;
            continue;
        }
        if (!stale && idempotent && policy.retry_idempotent_on_connect_failure && !connect_retry_used) {
            connect_retry_used = true;
            continue;
        }
        co_return Result<std::unique_ptr<ClientStream>>{ec, nullptr};
    }
}

inline capy::task<void> proxy_send_error(Request &req, Response &res, const proxy::ProxyConfig &cfg, int code,
                                         Error ec) {
    if (res.started() || res.finished()) {
        co_return;
    }
    if (cfg.error_response) {
        co_await cfg.error_response(res, req, ec ? ec : make_error_code(std::errc::io_error));
        co_return;
    }
    res.status(code).content_type("text/plain; charset=utf-8");
    std::string text{reason_phrase(code)};
    text.push_back('\n');
    co_await res.send(std::move(text));
}

struct ProxyRequestPlan {
    Headers headers;
    std::string path_query;
    std::string method_token;
    Method method = Method::Get;
    std::string host;
    std::size_t request_content_length = 0;
    bool has_content_length = false;
    bool has_body = false;
    bool expect_continue = false;
    bool te_trailers = false;
    Error ec;
};

inline ProxyRequestPlan proxy_plan_request(Request &req, const proxy::ProxyConfig &cfg) {
    ProxyRequestPlan plan;
    plan.method = req.method();
    plan.method_token = std::string(req.method_token());
    if (cfg.target.tls || cfg.target.scheme == "https") {
        // TLS is driven by UpstreamTarget::tls / scheme; keep both accepted.
    }
    const std::uint16_t default_port = (cfg.target.tls || cfg.target.scheme == "https") ? https_port : http_port;
    const std::uint16_t port = cfg.target.port == 0 ? default_port : cfg.target.port;
    plan.host = cfg.host_header;
    if (plan.host.empty() && cfg.preserve_host) {
        if (const auto inbound = req.header(field::host); inbound.has_value()) {
            plan.host.assign(*inbound);
        }
    }
    if (plan.host.empty()) {
        plan.host = proxy_authority(cfg.target.host, port);
    }

    std::string target_path;
    if (!cfg.rewrite_path.empty()) {
        target_path = cfg.rewrite_path;
        if (target_path.find('?') == std::string::npos && !req.query().empty()) {
            target_path.push_back('?');
            target_path.append(req.query());
        }
    } else if (!cfg.target.base_path.empty()) {
        // req.path() is already decoded; joining it would turn an encoded
        // %252e into %2e and let the upstream re-decode a traversal. Keep the
        // wire-escaped path from target instead.
        std::string_view escaped_path = req.target();
        if (const auto q = escaped_path.find('?'); q != std::string_view::npos) {
            escaped_path = escaped_path.substr(0, q);
        }
        if (escaped_path.empty() || escaped_path.front() != '/') {
            escaped_path = req.path();
        }
        target_path = proxy_join_path(cfg.target.base_path, escaped_path);
        if (!req.query().empty()) {
            target_path.push_back('?');
            target_path.append(req.query());
        }
    } else {
        target_path.assign(req.target());
    }
    plan.path_query = std::move(target_path);

    const auto inbound_tokens = connection_tokens(req.headers());
    const bool rewrite_forwarded = cfg.forwarded == proxy::ForwardedPolicy::Rewrite;
    const bool preserve_forwarded = cfg.forwarded == proxy::ForwardedPolicy::Preserve;
    const auto is_forwarding_field = [](std::string_view name) {
        return name == field::forwarded || name == field::x_forwarded_for || name == field::x_forwarded_host ||
               name == field::x_forwarded_proto;
    };
    for (const auto &[name, value] : req.headers().fields()) {
        if (proxy_drops_request_field(name)) {
            if (!(preserve_forwarded && is_forwarding_field(name))) {
                continue;
            }
        }
        if (name == field::content_length || name == field::transfer_encoding || name == field::expect) {
            continue;
        }
        if (proxy_drops_by_token(name, inbound_tokens)) {
            continue;
        }
        if (rewrite_forwarded && (name == field::forwarded || name == field::x_forwarded_for ||
                                  name == field::x_forwarded_host || name == field::x_forwarded_proto)) {
            continue;
        }
        if (!is_http_token(name) || contains_invalid_field_value(value)) {
            continue;
        }
        plan.headers.add(name, value);
    }
    plan.headers.add_lower(field::host, plan.host);
    if (!preserve_forwarded) {
        std::string xff;
        if (cfg.forwarded == proxy::ForwardedPolicy::Append) {
            for (const auto prior : req.headers().get_all(field::x_forwarded_for)) {
                if (prior.empty()) {
                    continue;
                }
                if (!xff.empty()) {
                    xff.append(", ");
                }
                xff.append(prior);
            }
        }
        if (!req.peer_address().empty()) {
            const std::string_view peer_host = split_host_port(req.peer_address()).host;
            if (!peer_host.empty()) {
                if (!xff.empty()) {
                    xff.append(", ");
                }
                xff.append(peer_host);
            }
        }
        if (!xff.empty()) {
            plan.headers.add_lower(field::x_forwarded_for, std::move(xff));
        }
        plan.headers.add_lower(field::x_forwarded_proto, req.secure() ? "https" : "http");
        if (const auto original_host = req.header(field::host); original_host.has_value()) {
            plan.headers.add_lower(field::x_forwarded_host, std::string(*original_host));
        }
    }

    bool expects_continue = false;
    req.headers().for_each(field::expect, [&expects_continue](std::string_view value) {
        expects_continue = expects_continue || value_has_token(value, "100-continue");
    });
    plan.expect_continue = expects_continue;
    req.headers().for_each(field::te, [&plan](std::string_view value) {
        plan.te_trailers = plan.te_trailers || value_has_token(value, "trailers");
    });

    Error cl_ec;
    const auto declared_cl = proxy_parse_content_length(req.headers(), cl_ec);
    if (cl_ec) {
        plan.ec = cl_ec;
        return plan;
    }
    const bool has_te = req.headers().contains(field::transfer_encoding);
    if (has_te) {
        plan.has_body = true;
    } else if (declared_cl.has_value()) {
        plan.request_content_length = *declared_cl;
        plan.has_content_length = true;
        plan.has_body = *declared_cl > 0;
    } else if (req.version() == Version::Http2 || req.version() == Version::Http3) {
        // h2/h3 bodies are delimited by END_STREAM. END_STREAM on HEADERS is
        // a known-empty body; otherwise the length is unknown and forwarded
        // with chunked framing like Go's Transport.
        plan.has_body = !req.body_known_empty();
    }

    if (cfg.rewrite_request) {
        Request outbound(plan.method, plan.method_token, Version::Http11, plan.path_query, plan.headers,
                         Body(Body::Reader{}), std::string(req.peer_address()), true, req.secure(), req.io_context());
        cfg.rewrite_request(req, outbound);
        plan.method = outbound.method();
        plan.method_token = std::string(outbound.method_token());
        plan.path_query = std::string(outbound.target());
        plan.headers = outbound.headers();
        if (!plan.headers.contains(field::host)) {
            plan.headers.add_lower(field::host, plan.host);
        }
    }
    if (!plan.has_body && !plan.has_content_length &&
        (plan.method == Method::Post || plan.method == Method::Put || plan.method == Method::Patch)) {
        // Go's Transport sends Content-Length: 0 for bodyless methods that
        // normally carry content, rather than omitting framing entirely.
        plan.has_content_length = true;
        plan.request_content_length = 0;
    }
    if (contains_ctl(plan.method_token) || contains_ctl(plan.path_query)) {
        plan.ec = make_error_code(std::errc::invalid_argument);
    }
    return plan;
}

class ClientTransport final : public proxy::ProxyTransport {
  public:
    ClientTransport(corosio::io_context &context, ClientConfig config) : m_client(context, std::move(config)) {}

    capy::task<Result<std::unique_ptr<ClientStream>>> open_stream(std::string url, StreamOptions options) override {
        co_return co_await m_client.open_stream(std::move(url), std::move(options));
    }

    void shutdown() noexcept override { m_client.shutdown(); }

  private:
    Client m_client;
};

class ProxyRuntime : public std::enable_shared_from_this<ProxyRuntime> {
  public:
    explicit ProxyRuntime(proxy::ProxyConfig config) : m_config(std::move(config)) {}
    ~ProxyRuntime() { shutdown_impl(/*post_to_contexts=*/false); }

    ProxyRuntime(const ProxyRuntime &) = delete;
    ProxyRuntime &operator=(const ProxyRuntime &) = delete;

    std::shared_ptr<proxy::ProxyTransport> transport_for(corosio::io_context &context) {
        const auto cc = proxy_client_config(m_config);
        const auto context_closed_locked = [&]() {
            return m_shutdown_done ||
                   (m_hooked.find(&context) != m_hooked.end() && m_clients.find(&context) == m_clients.end());
        };
        {
            std::lock_guard lock(m_mu);
            if (context_closed_locked()) {
                return nullptr;
            }
            if (const auto it = m_clients.find(&context); it != m_clients.end() && it->second) {
                return it->second;
            }
        }
        // Build user-provided transports outside m_mu so a re-entrant callback
        // cannot self-deadlock.
        std::shared_ptr<proxy::ProxyTransport> created;
        if (m_config.transport_factory) {
            created = std::shared_ptr<proxy::ProxyTransport>(m_config.transport_factory(context).release());
        }
        if (!created) {
            created = std::make_shared<ClientTransport>(context, cc);
        }
        std::lock_guard lock(m_mu);
        if (context_closed_locked()) {
            return nullptr;
        }
        auto &slot = m_clients[&context];
        if (!slot) {
            slot = std::move(created);
        }
        if (m_hooked.insert(&context).second) {
            std::weak_ptr<ProxyRuntime> weak = weak_from_this();
            detail::add_context_shutdown_hook(&context, [weak, context_ptr = &context]() {
                if (auto self = weak.lock()) {
                    self->shutdown_context(context_ptr);
                }
            });
            detail::add_context_release_hook(&context, [weak, context_ptr = &context]() {
                if (auto self = weak.lock()) {
                    self->release_context_pointer(context_ptr);
                }
            });
        }
        return slot;
    }

    bool try_enter_exchange(corosio::io_context &context) {
        std::lock_guard lock(m_mu);
        auto &count = m_inflight[&context];
        if (m_config.pool.max_inflight_exchanges != 0 && count >= m_config.pool.max_inflight_exchanges) {
            return false;
        }
        ++count;
        return true;
    }

    void leave_exchange(corosio::io_context &context) noexcept {
        std::lock_guard lock(m_mu);
        if (const auto it = m_inflight.find(&context); it != m_inflight.end() && it->second > 0) {
            if (--it->second == 0) {
                m_inflight.erase(it);
            }
        }
    }

    bool try_enter_tunnel(corosio::io_context &context) {
        std::lock_guard lock(m_mu);
        auto &count = m_tunnels[&context];
        if (m_config.pool.max_active_tunnels != 0 && count >= m_config.pool.max_active_tunnels) {
            return false;
        }
        ++count;
        return true;
    }

    void leave_tunnel(corosio::io_context &context) noexcept {
        std::lock_guard lock(m_mu);
        if (const auto it = m_tunnels.find(&context); it != m_tunnels.end() && it->second > 0) {
            if (--it->second == 0) {
                m_tunnels.erase(it);
            }
        }
    }

    void shutdown() noexcept { shutdown_impl(/*post_to_contexts=*/true); }

  private:
    // Called by the Server before it stops/destroys a worker io_context. The
    // cached transport is bound to that context, so it must be shut down while
    // the context is still alive and then dropped from the cache.
    void release_context_pointer(corosio::io_context *context) noexcept {
        if (context == nullptr) {
            return;
        }
        std::lock_guard lock(m_mu);
        m_hooked.erase(context);
    }

    void shutdown_context(corosio::io_context *context) noexcept {
        if (context == nullptr) {
            return;
        }
        std::shared_ptr<proxy::ProxyTransport> client;
        {
            std::lock_guard lock(m_mu);
            const auto it = m_clients.find(context);
            if (it != m_clients.end()) {
                client = std::move(it->second);
                m_clients.erase(it);
            }
            m_inflight.erase(context);
            m_tunnels.erase(context);
        }
        if (!client) {
            return;
        }
        if (context->get_executor().running_in_this_thread()) {
            client->shutdown();
            return;
        }
        auto wait = std::make_shared<ShutdownWait>();
        capy::run_async(context->get_executor())(shutdown_transport_task(std::move(client), wait));
        std::unique_lock wait_lock(wait->mutex);
        (void)wait->cv.wait_for(wait_lock, std::chrono::seconds{5}, [&] { return wait->done; });
    }

    struct ShutdownWait {
        std::mutex mutex;
        std::condition_variable cv;
        bool done{false};
    };

    static capy::task<> shutdown_transport_task(std::shared_ptr<proxy::ProxyTransport> client,
                                                std::shared_ptr<ShutdownWait> wait) {
        if (client) {
            client->shutdown();
        }
        {
            std::lock_guard lock(wait->mutex);
            wait->done = true;
        }
        wait->cv.notify_all();
        co_return;
    }

    void shutdown_impl(bool post_to_contexts) noexcept {
        std::vector<std::pair<corosio::io_context *, std::shared_ptr<proxy::ProxyTransport>>> clients;
        {
            std::lock_guard lock(m_mu);
            if (m_shutdown_done) {
                return;
            }
            m_shutdown_done = true;
            clients.reserve(m_clients.size());
            for (auto &[context, client] : m_clients) {
                if (client) {
                    clients.emplace_back(context, client);
                }
            }
        }
        for (auto &[context, client] : clients) {
            // Client is bound to one executor: calling shutdown() from another
            // thread races with its session loops. Post it back and wait when
            // the context is running somewhere else; a destructor runs after
            // the server's worker contexts stopped, so it can call directly.
            if (post_to_contexts && context != nullptr && !context->get_executor().running_in_this_thread()) {
                auto wait = std::make_shared<ShutdownWait>();
                capy::run_async(context->get_executor())(shutdown_transport_task(client, wait));
                std::unique_lock wait_lock(wait->mutex);
                (void)wait->cv.wait_for(wait_lock, std::chrono::seconds{5}, [&] { return wait->done; });
            } else {
                client->shutdown();
            }
        }
        {
            std::lock_guard lock(m_mu);
            m_clients.clear();
            m_inflight.clear();
            m_tunnels.clear();
            m_hooked.clear();
        }
        // Do not destroy transports here: in-flight handlers may still hold a
        // shared_ptr obtained from transport_for(). They release it on return.
    }

  public:
    proxy::ProxyConfig m_config;
    std::mutex m_mu;
    std::unordered_map<corosio::io_context *, std::shared_ptr<proxy::ProxyTransport>> m_clients;
    std::unordered_map<corosio::io_context *, std::size_t> m_inflight;
    std::unordered_map<corosio::io_context *, std::size_t> m_tunnels;
    std::set<corosio::io_context *> m_hooked;
    bool m_shutdown_done{false};
};

inline capy::task<void> splice_client_stream_tunnel(TunnelStream &front, ClientStream &backend,
                                                    std::chrono::milliseconds idle,
                                                    std::size_t copy_buffer_bytes = 32 * 1024) {
    std::chrono::steady_clock::time_point last_activity = std::chrono::steady_clock::now();
    const auto touch = [&last_activity] { last_activity = std::chrono::steady_clock::now(); };
    const std::size_t buffer_bytes = std::max<std::size_t>(1, copy_buffer_bytes);
    auto up = [&]() -> capy::task<capy::results<>> {
        std::vector<char> buffer(buffer_bytes);
        for (;;) {
            auto [ec, n] = co_await front.read_some(capy::mutable_buffer(buffer.data(), buffer.size()));
            if (ec || n == 0) {
                break;
            }
            touch();
            std::string_view data{buffer.data(), n};
            while (!data.empty()) {
                static constexpr std::size_t kChunk = 16 * 1024;
                const std::size_t size = std::min(data.size(), kChunk);
                if (const Error wec = co_await backend.write(data.substr(0, size))) {
                    (void)wec;
                    co_return capy::results<>{};
                }
                data.remove_prefix(size);
                touch();
            }
            touch();
        }
        co_return capy::results<>{};
    };
    auto down = [&]() -> capy::task<capy::results<>> {
        for (;;) {
            auto [ec, chunk] = co_await backend.read();
            if (ec || chunk.eof) {
                break;
            }
            if (chunk.data.empty()) {
                continue;
            }
            touch();
            std::string_view data = chunk.data;
            while (!data.empty()) {
                auto [wec, n] = co_await front.write_some(capy::const_buffer(data.data(), data.size()));
                if (wec || n == 0) {
                    co_return capy::results<>{};
                }
                data.remove_prefix(n);
                touch();
            }
            touch();
        }
        co_return capy::results<>{};
    };
    if (idle.count() <= 0) {
        (void)co_await capy::when_any(up(), down());
        co_return;
    }
    auto watchdog = [&]() -> capy::task<capy::results<>> {
        for (;;) {
            const auto elapsed = std::chrono::steady_clock::now() - last_activity;
            if (elapsed >= idle) {
                co_return capy::results<>{};
            }
            auto [ec] = co_await corosio::delay(idle - elapsed);
            if (ec) {
                co_return capy::results<>{};
            }
        }
    };
    (void)co_await capy::when_any(up(), down(), watchdog());
}

inline int proxy_ws_upgrade_error_status(Error ec) {
    if (ec == WebSocketErrc::not_websocket) {
        return status::upgrade_required;
    }
    if (ec == WebSocketErrc::origin_denied) {
        return status::forbidden;
    }
    if (ec == WebSocketErrc::unsupported_version) {
        return status::upgrade_required;
    }
    if (ec == WebSocketErrc::unsupported) {
        return status::not_implemented;
    }
    return status::bad_request;
}

template <typename Fn> inline void proxy_notify(const proxy::ProxyConfig &cfg, Fn &&fn) noexcept {
    if (!cfg.observer) {
        return;
    }
    try {
        fn(*cfg.observer);
    } catch (...) {
    }
}

inline capy::task<void> proxy_forward_exchange(Request &req, Response &res, const proxy::ProxyConfig &cfg,
                                               proxy::ProxyTransport &transport, ProxyRuntime *runtime = nullptr) {
    if (req.io_context() == nullptr) {
        co_await proxy_send_error(req, res, cfg, status::internal_server_error,
                                  make_error_code(std::errc::invalid_argument));
        co_return;
    }

    const bool cfg_tls = cfg.target.tls || cfg.target.scheme == "https";
    const std::uint16_t cfg_port = cfg.target.port == 0 ? (cfg_tls ? https_port : http_port) : cfg.target.port;
    proxy::ProxyExchangeInfo info;
    info.method = req.method();
    info.method_token = std::string(req.method_token());
    info.target = std::string(req.target());
    info.peer = std::string(req.peer_address());
    info.version = req.version();
    info.secure = req.secure();
    info.upstream_host = cfg.target.host;
    info.upstream_port = cfg_port;
    proxy::ProxyExchangeResult observe_result;
    const auto observe_start = std::chrono::steady_clock::now();
    proxy_notify(cfg, [&](proxy::ProxyObserver &observer) { observer.on_exchange_start(info); });
    struct FinishObserver {
        const proxy::ProxyConfig &cfg;
        const proxy::ProxyExchangeInfo &info;
        proxy::ProxyExchangeResult &result;
        std::chrono::steady_clock::time_point started;
        ~FinishObserver() {
            result.duration =
                std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started);
            proxy_notify(cfg, [&](proxy::ProxyObserver &observer) { observer.on_exchange_finish(info, result); });
        }
    } finish_observer{cfg, info, observe_result, observe_start};

    // Unified Upgrade: WebSocket (h1 Upgrade or h2 RFC 8441 extended CONNECT)
    // is relayed through a dedicated h1 socket or an upstream h2 extended
    // CONNECT stream (never the ordinary HTTP connection pool for h1).
    if (const auto upgrade = proxy_upgrade_protocol(req); upgrade.has_value()) {
        if (!proxy_upgrade_allowed(cfg, *upgrade)) {
            res.header(field::upgrade, "websocket");
            observe_result.error = make_error_code(std::errc::operation_not_supported);
            observe_result.status = status::upgrade_required;
            co_await proxy_send_error(req, res, cfg, status::upgrade_required,
                                      make_error_code(std::errc::operation_not_supported));
            co_return;
        }
        if (cfg.upgrade_guard && !cfg.upgrade_guard(req)) {
            observe_result.error = make_error_code(std::errc::permission_denied);
            observe_result.status = status::forbidden;
            co_await proxy_send_error(req, res, cfg, status::forbidden, make_error_code(std::errc::permission_denied));
            co_return;
        }
        // Upgrade requests are bodyless; a body would race the protocol switch.
        Error upgrade_cl_ec;
        const auto upgrade_cl = proxy_parse_content_length(req.headers(), upgrade_cl_ec);
        if (upgrade_cl_ec || (upgrade_cl.has_value() && *upgrade_cl > 0) ||
            req.headers().contains(field::transfer_encoding)) {
            observe_result.error = make_error_code(std::errc::invalid_argument);
            observe_result.status = status::bad_request;
            co_await proxy_send_error(req, res, cfg, status::bad_request, make_error_code(std::errc::invalid_argument));
            co_return;
        }
        if (!iequals_ci(*upgrade, "websocket")) {
            if (req.version() != Version::Http11 && req.version() != Version::Http1) {
                res.header(field::upgrade, std::string(*upgrade));
                observe_result.error = make_error_code(std::errc::operation_not_supported);
                observe_result.status = status::upgrade_required;
                co_await proxy_send_error(req, res, cfg, status::upgrade_required,
                                          make_error_code(std::errc::operation_not_supported));
                co_return;
            }
        }

        auto up_plan = proxy_plan_request(req, cfg);
        if (up_plan.ec) {
            observe_result.error = up_plan.ec;
            observe_result.status = status::bad_request;
            co_await proxy_send_error(req, res, cfg, status::bad_request, up_plan.ec);
            co_return;
        }
        if (up_plan.path_query.empty() || up_plan.path_query.front() != '/') {
            up_plan.path_query.insert(up_plan.path_query.begin(), '/');
        }
        Request outbound(up_plan.method, up_plan.method_token, Version::Http11, up_plan.path_query, up_plan.headers,
                         Body(Body::Reader{}), std::string(req.peer_address()), true, req.secure(), req.io_context());

        struct TunnelLimiter {
            ProxyRuntime *runtime = nullptr;
            corosio::io_context *context = nullptr;
            bool active = false;
            ~TunnelLimiter() {
                if (active) {
                    runtime->leave_tunnel(*context);
                }
            }
        } tunnel_limiter;
        if (runtime != nullptr) {
            if (!runtime->try_enter_tunnel(*req.io_context())) {
                observe_result.error = make_error_code(std::errc::device_or_resource_busy);
                observe_result.status = status::service_unavailable;
                co_await proxy_send_error(req, res, cfg, status::service_unavailable,
                                          make_error_code(std::errc::device_or_resource_busy));
                co_return;
            }
            tunnel_limiter.runtime = runtime;
            tunnel_limiter.context = req.io_context();
            tunnel_limiter.active = true;
        }

        const bool ws_protocol = iequals_ci(*upgrade, "websocket");
        if (ws_protocol) {
            WebSocketReverseProxyTarget wt;
            wt.host = cfg.target.host;
            wt.port = cfg_port;
            wt.tls = cfg_tls;
            wt.preserve_host = cfg.preserve_host;
            wt.host_header = cfg.host_header;
            wt.preserve_inbound_forwarding = cfg.forwarded != proxy::ForwardedPolicy::Rewrite;
            wt.verify_peer = cfg.target.verify_peer;
            wt.ca_file = cfg.target.ca_file;
            wt.certificate_chain_file = cfg.target.certificate_chain_file;
            wt.private_key_file = cfg.target.private_key_file;
            wt.resolve = cfg.target.resolve;
            wt.dial_context = cfg.target.dial_context;
            wt.connect_timeout = cfg.target.connect_timeout;
            wt.tls_handshake_timeout = cfg.target.tls_handshake_timeout;
            wt.max_response_header_bytes = cfg.target.max_response_header_bytes;
            wt.handshake_timeout = cfg.target.response_header_timeout;
            wt.idle_timeout = cfg.upgrade_idle_timeout;
            wt.on_upgraded = [&](std::string_view proto) {
                observe_result.upgraded = true;
                observe_result.status = res.status_code();
                proxy_notify(cfg, [&](proxy::ProxyObserver &observer) { observer.on_upgraded(info, proto); });
            };

            const bool h2_forced = cfg.upgrade_transport == proxy::UpgradeTransport::Http2;
            const bool h2_auto =
                cfg.upgrade_transport == proxy::UpgradeTransport::Auto &&
                (cfg.target.version == HttpVersionPolicy::Http2 || cfg.target.version == HttpVersionPolicy::Auto);
            bool attempted_h2 = false;
            if (h2_forced || h2_auto) {
                attempted_h2 = true;
                WebSocketUpgradeOptions ws_options;
                ws_options.compression = false;
                auto [upgrade_ec, prepared] = co_await WebSocketUpgrade::prepare(req, res, ws_options);
                if (upgrade_ec) {
                    if (upgrade_ec == WebSocketErrc::already_started) {
                        co_return;
                    }
                    const int code = proxy_ws_upgrade_error_status(upgrade_ec);
                    if (code == status::upgrade_required) {
                        res.header(field::upgrade, "websocket");
                        if (upgrade_ec == WebSocketErrc::unsupported_version) {
                            res.header(field::sec_websocket_version, "13");
                        }
                    }
                    observe_result.error = upgrade_ec;
                    observe_result.status = code;
                    co_await proxy_send_error(req, res, cfg, code, upgrade_ec);
                    co_return;
                }
                std::string url = cfg_tls ? "https://" : "http://";
                if (cfg.target.host.find(':') != std::string::npos &&
                    (cfg.target.host.empty() || cfg.target.host.front() != '[')) {
                    url.push_back('[');
                    url.append(cfg.target.host);
                    url.push_back(']');
                } else {
                    url.append(cfg.target.host);
                }
                url.push_back(':');
                url.append(std::to_string(cfg_port));
                url.append(up_plan.path_query);
                StreamOptions h2_options;
                h2_options.method = Method::Connect;
                h2_options.method_token = "CONNECT";
                h2_options.connect_protocol = "websocket";
                h2_options.host_header = up_plan.host;
                h2_options.headers = up_plan.headers;
                h2_options.headers.erase(field::sec_websocket_key);
                if (!h2_options.headers.contains(field::sec_websocket_version)) {
                    h2_options.headers.add(field::sec_websocket_version, "13");
                }
                h2_options.request_has_body = false;
                h2_options.version = h2_forced ? HttpVersionPolicy::Http2 : cfg.target.version;
                h2_options.auto_decompress = false;
                h2_options.request_timeout = cfg.target.total_timeout;
                h2_options.body_idle_timeout = cfg.target.body_idle_timeout;
                h2_options.user_context = req.user_context();
                h2_options.cancel_token = req.cancel_token();
                h2_options.deadline = req.deadline();
                auto [open_ec, h2_stream] = co_await proxy_open_stream(transport, url, h2_options, cfg.retry,
                                                                       /*idempotent=*/true);
                if (open_ec) {
                    if (proxy_downstream_cancelled(req)) {
                        observe_result.error = open_ec;
                        co_return;
                    }
                    if (h2_auto && (open_ec == std::errc::operation_not_supported ||
                                    (open_ec != std::errc::timed_out && open_ec != std::errc::connection_refused &&
                                     open_ec != std::errc::host_unreachable))) {
                        attempted_h2 = false;
                    } else {
                        const int code = proxy_is_timeout(open_ec) ? status::gateway_timeout : status::bad_gateway;
                        observe_result.error = open_ec;
                        observe_result.status = code;
                        co_await proxy_send_error(req, res, cfg, code, open_ec);
                        co_return;
                    }
                } else {
                    proxy_notify(cfg,
                                 [&](proxy::ProxyObserver &observer) { observer.on_upstream_attempt(info, false); });
                    if (const Error head_ec = co_await h2_stream->read_head()) {
                        observe_result.error = head_ec;
                        if (proxy_downstream_cancelled(req)) {
                            co_return;
                        }
                        const int code = proxy_is_timeout(head_ec) ? status::gateway_timeout : status::bad_gateway;
                        observe_result.status = code;
                        co_await proxy_send_error(req, res, cfg, code, head_ec);
                        co_return;
                    }
                    const int upstream_status = h2_stream->status();
                    if (upstream_status >= 200 && upstream_status < 300) {
                        Headers response_headers = h2_stream->head().headers;
                        auto [accept_ec, front] =
                            co_await prepared->accept_tunnel(std::move(response_headers), TunnelOptions{});
                        if (accept_ec || !front) {
                            observe_result.error = accept_ec;
                            co_return;
                        }
                        wt.on_upgraded("websocket");
                        observe_result.status = res.status_code();
                        co_await splice_client_stream_tunnel(*front, *h2_stream, cfg.upgrade_idle_timeout,
                                                             cfg.copy_buffer_bytes);
                        (void)co_await front->finish();
                        (void)co_await h2_stream->finish();
                        co_return;
                    }
                    // Refusal response (401/403/302 etc): relay as normal HTTP,
                    // through the same response-header hooks and limits pipeline.
                    int code = upstream_status >= 200 && upstream_status <= 599 ? upstream_status : status::bad_gateway;
                    std::optional<std::size_t> upstream_cl;
                    if (const auto cl_value = h2_stream->head().headers.get(field::content_length);
                        cl_value.has_value()) {
                        std::uint64_t parsed = 0;
                        const auto [ptr, parse_ec] =
                            std::from_chars(cl_value->data(), cl_value->data() + cl_value->size(), parsed);
                        if (parse_ec == std::errc{} && ptr == cl_value->data() + cl_value->size()) {
                            upstream_cl = static_cast<std::size_t>(parsed);
                        }
                    }
                    const auto nominated = connection_tokens(h2_stream->head().headers);
                    Headers filtered_headers;
                    for (const auto &[name, value] : h2_stream->head().headers.fields()) {
                        if (proxy_drops_response_field(name) || proxy_drops_by_token(name, nominated)) {
                            continue;
                        }
                        filtered_headers.add(name, value);
                    }
                    if (cfg.modify_response) {
                        if (const Error hook_ec = cfg.modify_response(code, filtered_headers, req)) {
                            observe_result.error = hook_ec;
                            observe_result.status = status::bad_gateway;
                            co_await proxy_send_error(req, res, cfg, status::bad_gateway, hook_ec);
                            co_return;
                        }
                        if (code < 200 || code > 599) {
                            const auto err = make_error_code(std::errc::protocol_error);
                            observe_result.error = err;
                            observe_result.status = status::bad_gateway;
                            co_await proxy_send_error(req, res, cfg, status::bad_gateway, err);
                            co_return;
                        }
                    }
                    std::vector<std::string> announced_trailers;
                    if (cfg.forward_trailers) {
                        filtered_headers.for_each(field::trailer, [&announced_trailers](std::string_view value) {
                            std::size_t pos = 0;
                            while (pos <= value.size()) {
                                const std::size_t comma = value.find(',', pos);
                                const auto token = trim_ows(value.substr(
                                    pos, comma == std::string_view::npos ? std::string_view::npos : comma - pos));
                                if (!token.empty() && is_http_token(token) && !is_forbidden_trailer_field(token)) {
                                    announced_trailers.emplace_back(token);
                                }
                                pos = comma == std::string_view::npos ? value.size() + 1 : comma + 1;
                            }
                        });
                    }
                    if (cfg.max_response_body_bytes != 0 && upstream_cl.has_value() && code != status::no_content &&
                        code != status::not_modified && *upstream_cl > cfg.max_response_body_bytes) {
                        const auto err = make_error_code(std::errc::message_size);
                        observe_result.error = err;
                        observe_result.status = status::bad_gateway;
                        co_await proxy_send_error(req, res, cfg, status::bad_gateway, err);
                        co_return;
                    }
                    res.status(code);
                    res.header(field::connection, "close");
                    std::set<std::pair<std::string, std::string>> seen;
                    for (const auto &[name, value] : filtered_headers.fields()) {
                        if (name != field::set_cookie && !seen.emplace(name, value).second) {
                            continue;
                        }
                        res.header(name, value);
                    }
                    if (code == status::no_content || code == status::not_modified) {
                        if (const Error send_ec = co_await res.send(std::string{})) {
                            observe_result.error = send_ec;
                            co_return;
                        }
                        observe_result.status = code;
                        proxy_notify(cfg,
                                     [&](proxy::ProxyObserver &observer) { observer.on_response_committed(info); });
                        co_return;
                    }
                    if (!announced_trailers.empty()) {
                        for (const auto &name : announced_trailers) {
                            res.trailer(name, std::string{});
                        }
                    }
                    if (const Error begin_ec = co_await res.begin()) {
                        observe_result.error = begin_ec;
                        co_return;
                    }
                    observe_result.status = code;
                    proxy_notify(cfg, [&](proxy::ProxyObserver &observer) { observer.on_response_committed(info); });
                    std::size_t copied = 0;
                    std::string transformed;
                    auto abort_refusal = [&]() -> capy::task<void> {
                        if (res.started() && !res.finished()) {
                            observe_result.aborted = true;
                            (void)co_await res.abort();
                        }
                        co_return;
                    };
                    for (;;) {
                        auto [rec, chunk] = co_await h2_stream->read();
                        if (rec) {
                            observe_result.error = rec;
                            co_await abort_refusal();
                            co_return;
                        }
                        if (chunk.eof) {
                            break;
                        }
                        if (chunk.data.empty()) {
                            continue;
                        }
                        if (cfg.max_response_body_bytes != 0 &&
                            (copied > cfg.max_response_body_bytes ||
                             chunk.data.size() > cfg.max_response_body_bytes - copied)) {
                            observe_result.error = make_error_code(std::errc::message_size);
                            co_await abort_refusal();
                            co_return;
                        }
                        copied += chunk.data.size();
                        std::string_view out_view = chunk.data;
                        if (cfg.modify_response_chunk) {
                            transformed.clear();
                            if (const Error transform_ec =
                                    cfg.modify_response_chunk(chunk.data, false, transformed, req)) {
                                observe_result.error = transform_ec;
                                co_await abort_refusal();
                                co_return;
                            }
                            out_view = transformed;
                        }
                        if (!out_view.empty()) {
                            if (const Error write_ec = co_await res.write(out_view)) {
                                observe_result.error = write_ec;
                                co_await abort_refusal();
                                co_return;
                            }
                            observe_result.response_bytes += out_view.size();
                        }
                    }
                    if (cfg.modify_response_chunk) {
                        transformed.clear();
                        if (const Error transform_ec = cfg.modify_response_chunk({}, true, transformed, req)) {
                            observe_result.error = transform_ec;
                            co_await abort_refusal();
                            co_return;
                        }
                        if (!transformed.empty()) {
                            if (const Error write_ec = co_await res.write(transformed)) {
                                observe_result.error = write_ec;
                                co_await abort_refusal();
                                co_return;
                            }
                            observe_result.response_bytes += transformed.size();
                        }
                    }
                    if (cfg.forward_trailers) {
                        const Headers &up_trailers = h2_stream->trailers();
                        Headers trailers_out;
                        bool any = false;
                        for (const auto &[name, value] : up_trailers.fields()) {
                            if (is_forbidden_trailer_field(name) || !is_http_token(name) ||
                                contains_invalid_field_value(value)) {
                                continue;
                            }
                            trailers_out.add(name, value);
                            any = true;
                        }
                        if (cfg.modify_trailers && any) {
                            if (const Error hook_ec = cfg.modify_trailers(trailers_out, req)) {
                                observe_result.error = hook_ec;
                                co_await abort_refusal();
                                co_return;
                            }
                        }
                        const bool downstream_h1 = req.version() == Version::Http11 || req.version() == Version::Http1;
                        if (any && (!downstream_h1 || !announced_trailers.empty())) {
                            res.replace_trailers(std::move(trailers_out));
                            proxy_notify(cfg, [&](proxy::ProxyObserver &observer) { observer.on_trailers(info); });
                        } else if (!announced_trailers.empty()) {
                            res.replace_trailers(Headers{});
                        }
                    }
                    if (const Error finish_ec = co_await res.finish()) {
                        observe_result.error = finish_ec;
                    }
                    co_return;
                }
            }
            if (!attempted_h2) {
                co_await forward_websocket_request(req, res, std::move(wt), false, &outbound);
                observe_result.upgraded = res.upgraded();
                observe_result.status = res.status_code();
                co_return;
            }
            co_return;
        }

        auto wt = WebSocketReverseProxyTarget{};
        wt.host = cfg.target.host;
        wt.port = cfg_port;
        wt.tls = cfg_tls;
        wt.preserve_host = cfg.preserve_host;
        wt.host_header = cfg.host_header;
        wt.preserve_inbound_forwarding = cfg.forwarded != proxy::ForwardedPolicy::Rewrite;
        wt.verify_peer = cfg.target.verify_peer;
        wt.ca_file = cfg.target.ca_file;
        wt.certificate_chain_file = cfg.target.certificate_chain_file;
        wt.private_key_file = cfg.target.private_key_file;
        wt.resolve = cfg.target.resolve;
        wt.dial_context = cfg.target.dial_context;
        wt.connect_timeout = cfg.target.connect_timeout;
        wt.tls_handshake_timeout = cfg.target.tls_handshake_timeout;
        wt.max_response_header_bytes = cfg.target.max_response_header_bytes;
        wt.handshake_timeout = cfg.target.response_header_timeout;
        wt.idle_timeout = cfg.upgrade_idle_timeout;
        const std::stop_token downstream = req.cancel_token().stop_token();
        if (downstream.stop_requested()) {
            co_return;
        }
        const auto parent_stop = co_await capy::this_coro::stop_token;
        detail::LinkedStopSource linked{parent_stop, downstream};
        auto open_tunnel = [&]() -> capy::task<WebSocketTunnel> {
            co_return co_await open_websocket_tunnel(*req.io_context(), outbound, wt, *upgrade, true);
        };
        auto tunnel = co_await capy::run(linked.get_token())(open_tunnel());
        if (tunnel.ec) {
            SIMPLE_HTTP_ERROR_LOG("http reverse proxy upgrade {} -> {}:{} failed: {}", req.path(), wt.host, wt.port,
                                  tunnel.ec.message());
            observe_result.error = tunnel.ec;
            if (proxy_downstream_cancelled(req)) {
                co_return;
            }
            const int code = proxy_is_timeout(tunnel.ec) ? status::gateway_timeout : status::bad_gateway;
            observe_result.status = code;
            co_await proxy_send_error(req, res, cfg, code, tunnel.ec);
            co_return;
        }
        if (tunnel.status != status::switching_protocols) {
            const int code = tunnel.status >= 200 && tunnel.status <= 599 ? tunnel.status : status::bad_gateway;
            res.status(code);
            res.header(field::connection, "close");
            const auto nominated = connection_tokens(tunnel.headers);
            for (const auto &[name, value] : tunnel.headers.fields()) {
                if (std::find(nominated.begin(), nominated.end(), name) != nominated.end()) {
                    continue;
                }
                if (websocket_tunnel_header_allowed(name, value)) {
                    res.header(name, value);
                }
            }
            observe_result.status = code;
            co_await res.send(std::move(tunnel.body));
            co_return;
        }
        auto [hijack_ec, front] = co_await hijack(req, res);
        if (hijack_ec || !front) {
            observe_result.error = hijack_ec;
            co_return;
        }
        std::string head = "HTTP/1.1 101 Switching Protocols\r\nconnection: Upgrade\r\nupgrade: ";
        head.append(*upgrade);
        head.append("\r\n");
        const auto nominated = connection_tokens(tunnel.headers);
        for (const auto &[name, value] : tunnel.headers.fields()) {
            if (std::find(nominated.begin(), nominated.end(), name) != nominated.end()) {
                continue;
            }
            if (!websocket_tunnel_header_allowed(name, value)) {
                continue;
            }
            head += name;
            head += ": ";
            head += value;
            head += "\r\n";
        }
        head += "\r\n";
        if (const Error write_ec = co_await tunnel_write_all(*front, head)) {
            observe_result.error = write_ec;
            co_return;
        }
        observe_result.upgraded = true;
        observe_result.status = status::switching_protocols;
        proxy_notify(cfg, [&](proxy::ProxyObserver &observer) { observer.on_upgraded(info, *upgrade); });
        std::shared_ptr<detail::StopCancelState> stop_state;
        std::shared_ptr<detail::StopTokenBinding> stop_binding;
        if (downstream.stop_possible()) {
            stop_state = std::make_shared<detail::StopCancelState>();
            stop_state->set([raw = front.get()] { raw->close(); });
            stop_binding = std::make_shared<detail::StopTokenBinding>(downstream, *req.io_context(), stop_state);
        }
        struct StopStateCleanup {
            std::shared_ptr<detail::StopCancelState> state;
            ~StopStateCleanup() {
                if (state) {
                    state->clear();
                }
            }
        } stop_state_cleanup{stop_state};
        co_await splice_websocket_tunnel(*front, *tunnel.backend, {}, std::move(tunnel.initial), wt.idle_timeout);
        if (stop_state) {
            stop_state->clear();
        }
        stop_binding.reset();
        (void)co_await front->finish();
        co_return;
    }

    auto plan = proxy_plan_request(req, cfg);
    if (plan.ec) {
        co_await proxy_send_error(req, res, cfg, status::bad_request, plan.ec);
        co_return;
    }
    if (plan.path_query.empty() || plan.path_query.front() != '/') {
        plan.path_query.insert(plan.path_query.begin(), '/');
    }

    const bool tls = cfg.target.tls || cfg.target.scheme == "https";
    const std::uint16_t port = cfg.target.port == 0 ? (tls ? https_port : http_port) : cfg.target.port;
    std::string url = tls ? "https://" : "http://";
    if (cfg.target.host.find(':') != std::string::npos && (cfg.target.host.empty() || cfg.target.host.front() != '[')) {
        url.push_back('[');
        url.append(cfg.target.host);
        url.push_back(']');
    } else {
        url.append(cfg.target.host);
    }
    url.push_back(':');
    url.append(std::to_string(port));
    url.append(plan.path_query);

    StreamOptions options;
    options.method = plan.method;
    options.method_token = plan.method_token;
    options.host_header = plan.host;
    options.headers = plan.headers;
    options.request_has_body = plan.has_body || plan.has_content_length;
    if (plan.has_content_length) {
        options.request_content_length = plan.request_content_length;
    }
    options.auto_decompress = false;
    options.auto_expect_continue = plan.expect_continue && plan.has_body;
    options.te_trailers = plan.te_trailers;
    options.version = cfg.target.version;
    options.request_timeout = cfg.target.total_timeout;
    options.body_idle_timeout = cfg.target.body_idle_timeout;
    options.user_context = req.user_context();
    // Downstream context cancellation (client disconnect, handler abort,
    // timeout middleware or server shutdown) cancels the upstream exchange
    // and its stream; the transport token stays separate for the 504 path.
    options.cancel_token = req.cancel_token();
    options.deadline = req.deadline();

    const bool idempotent_method =
        is_idempotent(plan.method) || plan.method == Method::Head || plan.method == Method::Get;
    auto [open_ec, upstream] = co_await proxy_open_stream(transport, url, options, cfg.retry, idempotent_method);
    if (open_ec) {
        SIMPLE_HTTP_ERROR_LOG("http reverse proxy {} -> {} failed: {}", req.path(), cfg.target.host, open_ec.message());
        observe_result.error = open_ec;
        if (proxy_downstream_cancelled(req)) {
            co_return;
        }
        const int code = proxy_is_timeout(open_ec) ? status::gateway_timeout : status::bad_gateway;
        observe_result.status = code;
        co_await proxy_send_error(req, res, cfg, code, open_ec);
        co_return;
    }
    proxy_notify(cfg, [&](proxy::ProxyObserver &observer) { observer.on_upstream_attempt(info, false); });

    struct ExchangeState {
        capy::async_event download_done;
        capy::async_event expect_resolved;
        Error upload_error{};
        Error download_error{};
        bool upload_failed = false;
        bool download_failed = false;
        bool upload_error_from_body = false;
        bool request_too_large = false;
        bool response_too_large = false;
        bool download_completed = false;
        bool upload_finished = false;
        bool expect_signal_sent = false;
        int downstream_status = 0;
        capy::async_mutex response_mutex;
    } state;

    ClientStream &stream = *upstream;
    const bool head_request = plan.method == Method::Head || plan.method_token == "HEAD";
    // Serialize every operation on the downstream Response/sink between the
    // download loop and the periodic flush task.
    auto with_response = [&state](auto &&operation) -> capy::task<Error> {
        auto [lock_ec, guard] = co_await state.response_mutex.scoped_lock();
        if (lock_ec) {
            co_return lock_ec;
        }
        Error result{};
        {
            auto held = std::move(guard);
            result = co_await operation();
        }
        co_return result;
    };
    auto notify_response_committed = [&](int status_code) {
        observe_result.status = status_code;
        proxy_notify(cfg, [&](proxy::ProxyObserver &observer) { observer.on_response_committed(info); });
    };
    struct InformationalRelay {
        std::deque<std::pair<int, Headers>> events;
        bool active = true;
    };
    auto informational = std::make_shared<InformationalRelay>();
    struct InformationalRelayGuard {
        std::shared_ptr<InformationalRelay> relay;
        ~InformationalRelayGuard() {
            relay->active = false;
            relay->events.clear();
        }
    } informational_guard{informational};
    if (cfg.forward_informational) {
        // The transport may invoke this after the exchange returned; only queue
        // under the shared relay (never touch Response from the callback).
        stream.set_informational_handler([relay = informational](int status, Headers headers) -> capy::task<Error> {
            if (relay->active) {
                relay->events.emplace_back(status, std::move(headers));
            }
            co_return Error{};
        });
    }

    bool request_committed_notified = false;
    auto notify_request_committed = [&]() {
        if (!request_committed_notified) {
            request_committed_notified = true;
            proxy_notify(cfg, [&](proxy::ProxyObserver &observer) { observer.on_request_committed(info); });
        }
    };
    auto signal_expect_resolved = [&state]() {
        if (!state.expect_signal_sent) {
            state.expect_signal_sent = true;
            state.expect_resolved.set();
        }
    };
    auto upload_task = [&]() -> capy::task<capy::results<>> {
        struct ExpectGuard {
            decltype(signal_expect_resolved) &signal;
            ~ExpectGuard() { signal(); }
        } expect_guard{signal_expect_resolved};
        try {
            if (plan.has_body) {
                std::size_t total = 0;
                for (;;) {
                    auto [bec, chunk] = co_await req.body().read();
                    if (bec) {
                        const bool sibling_cancelled =
                            (state.download_failed || state.download_completed) &&
                            (bec == std::errc::operation_canceled || bec == capy::cond::canceled);
                        if (!sibling_cancelled) {
                            state.upload_error = bec;
                            state.upload_error_from_body = true;
                            state.upload_failed = true;
                        }
                        co_return capy::results<>{};
                    }
                    if (chunk.eof) {
                        break;
                    }
                    if (chunk.data.empty()) {
                        continue;
                    }
                    if (cfg.max_request_body_bytes != 0 && (total > cfg.max_request_body_bytes ||
                                                            chunk.data.size() > cfg.max_request_body_bytes - total)) {
                        state.request_too_large = true;
                        state.upload_error = make_error_code(std::errc::message_size);
                        state.upload_error_from_body = true;
                        state.upload_failed = true;
                        co_return capy::results<>{};
                    }
                    total += chunk.data.size();
                    if (const Error wec = co_await stream.write(chunk.data)) {
                        if (is_client_error(wec, ClientErrc::expectation_failed)) {
                            // The upstream answered with a final response
                            // instead of 100 Continue; its head is already
                            // stored in the stream, let download relay it.
                            signal_expect_resolved();
                            state.upload_finished = true;
                            if (!state.download_completed) {
                                (void)co_await state.download_done.wait();
                            }
                            co_return capy::results<>{};
                        }
                        state.upload_error = wec;
                        state.upload_failed = true;
                        co_return capy::results<>{};
                    }
                    // The 100-continue wait (if any) is over once body bytes
                    // were accepted; let the download task start reading the
                    // final response head while the rest of the upload runs.
                    signal_expect_resolved();
                    observe_result.request_bytes += chunk.data.size();
                    notify_request_committed();
                }
            }
            Error finish_ec{};
            if (plan.has_body && cfg.forward_trailers && !req.trailers().empty() && !plan.has_content_length) {
                finish_ec = co_await stream.finish_trailers(req.trailers());
            } else {
                finish_ec = co_await stream.finish();
            }
            if (finish_ec) {
                if (is_client_error(finish_ec, ClientErrc::expectation_failed)) {
                    signal_expect_resolved();
                    state.upload_finished = true;
                    if (!state.download_completed) {
                        (void)co_await state.download_done.wait();
                    }
                    co_return capy::results<>{};
                }
                state.upload_error = finish_ec;
                state.upload_failed = true;
                co_return capy::results<>{};
            }
            signal_expect_resolved();
            notify_request_committed();
            state.upload_finished = true;
            if (!state.download_completed) {
                (void)co_await state.download_done.wait();
            }
        } catch (const std::exception &) {
            state.upload_error = make_error_code(std::errc::io_error);
            state.upload_failed = true;
        }
        co_return capy::results<>{};
    };

    auto download_task = [&]() -> capy::task<capy::results<>> {
        struct DoneGuard {
            ExchangeState &state;
            ~DoneGuard() {
                state.download_completed = true;
                state.download_done.set();
            }
        } done_guard{state};
        try {
            if (plan.expect_continue && plan.has_body && !state.expect_signal_sent) {
                (void)co_await state.expect_resolved.wait();
            }
            if (const Error head_ec = co_await stream.read_head()) {
                state.download_error = head_ec;
                state.download_failed = true;
                co_return capy::results<>{};
            }
            int code = stream.status();
            if (code < 200 || code > 599) {
                state.download_error = make_error_code(std::errc::protocol_error);
                state.download_failed = true;
                co_return capy::results<>{};
            }
            // Forward queued 1xx heads before the final response head; this is
            // the only place Response is touched for informational responses.
            while (!informational->events.empty()) {
                auto [info_status, info_headers] = std::move(informational->events.front());
                informational->events.pop_front();
                const Error info_ec = co_await with_response([&]() -> capy::task<Error> {
                    return res.send_informational(info_status, std::move(info_headers));
                });
                if (info_ec) {
                    state.download_error = info_ec;
                    state.download_failed = true;
                    co_return capy::results<>{};
                }
            }
            Headers headers = stream.head().headers;
            Error cl_ec;
            const auto upstream_cl = proxy_parse_content_length(headers, cl_ec);
            if (cl_ec) {
                state.download_error = cl_ec;
                state.download_failed = true;
                co_return capy::results<>{};
            }
            std::vector<std::string> announced_trailers;
            if (cfg.forward_trailers) {
                headers.for_each(field::trailer, [&announced_trailers](std::string_view value) {
                    std::size_t pos = 0;
                    while (pos <= value.size()) {
                        const std::size_t comma = value.find(',', pos);
                        const auto token = trim_ows(
                            value.substr(pos, comma == std::string_view::npos ? std::string_view::npos : comma - pos));
                        if (!token.empty() && is_http_token(token) && !is_forbidden_trailer_field(token)) {
                            announced_trailers.emplace_back(token);
                        }
                        pos = comma == std::string_view::npos ? value.size() + 1 : comma + 1;
                    }
                });
            }
            if (cfg.max_response_body_bytes != 0 && upstream_cl.has_value() && !head_request &&
                code != status::no_content && code != status::not_modified &&
                *upstream_cl > cfg.max_response_body_bytes) {
                state.response_too_large = true;
                state.download_error = make_error_code(std::errc::message_size);
                state.download_failed = true;
                co_return capy::results<>{};
            }

            // Go removes hop-by-hop fields before ModifyResponse so the hook
            // sees the headers that would actually be forwarded.
            Headers filtered_headers;
            const auto outbound_tokens = connection_tokens(headers);
            for (const auto &[name, value] : headers.fields()) {
                if (proxy_drops_response_field(name) || proxy_drops_by_token(name, outbound_tokens)) {
                    continue;
                }
                filtered_headers.add(name, value);
            }
            if (cfg.modify_response) {
                if (const Error hook_ec = cfg.modify_response(code, filtered_headers, req)) {
                    state.download_error = hook_ec;
                    state.download_failed = true;
                    co_return capy::results<>{};
                }
                if (code < 200 || code > 599) {
                    state.download_error = make_error_code(std::errc::protocol_error);
                    state.download_failed = true;
                    co_return capy::results<>{};
                }
            }
            res.status(code);
            std::set<std::pair<std::string, std::string>> seen;
            for (const auto &[name, value] : filtered_headers.fields()) {
                if (name != field::set_cookie && !seen.emplace(name, value).second) {
                    continue;
                }
                res.header(name, value);
            }

            if (head_request) {
                const Error send_ec = co_await with_response([&] { return res.send_head_only(upstream_cl); });
                if (send_ec) {
                    state.download_error = send_ec;
                    state.download_failed = true;
                    co_return capy::results<>{};
                }
                notify_response_committed(code);
                (void)co_await stream.read();
                co_return capy::results<>{};
            }
            if (code == status::no_content || code == status::not_modified) {
                const Error send_ec = co_await with_response([&] { return res.send(std::string{}); });
                if (send_ec) {
                    state.download_error = send_ec;
                    state.download_failed = true;
                    co_return capy::results<>{};
                }
                notify_response_committed(code);
                (void)co_await stream.read();
                co_return capy::results<>{};
            }

            if (!announced_trailers.empty()) {
                for (const auto &name : announced_trailers) {
                    res.trailer(name, std::string{});
                }
            }
            if (!state.upload_finished) {
                // The upstream answered before the request body finished; close
                // the downstream connection instead of blocking the response
                // head on draining a body the client may still be sending.
                res.header(field::connection, "close");
            }
            std::optional<std::size_t> downstream_cl;
            if (upstream_cl.has_value() && announced_trailers.empty() && !cfg.modify_response_chunk) {
                downstream_cl = upstream_cl;
            }
            if (const Error begin_ec = co_await with_response([&] { return res.begin(downstream_cl); })) {
                state.download_error = begin_ec;
                state.download_failed = true;
                co_return capy::results<>{};
            }
            state.downstream_status = code;
            notify_response_committed(code);

            std::size_t copied = 0;
            std::string transformed;
            for (;;) {
                auto [rec, chunk] = co_await stream.read();
                if (rec) {
                    state.download_error = rec;
                    state.download_failed = true;
                    (void)co_await with_response([&]() -> capy::task<Error> {
                        if (res.started() && !res.finished()) {
                            co_return co_await res.abort();
                        }
                        co_return Error{};
                    });
                    co_return capy::results<>{};
                }
                if (chunk.eof) {
                    break;
                }
                if (chunk.data.empty()) {
                    continue;
                }
                if (cfg.max_response_body_bytes != 0 && (copied > cfg.max_response_body_bytes ||
                                                         chunk.data.size() > cfg.max_response_body_bytes - copied)) {
                    state.response_too_large = true;
                    state.download_error = make_error_code(std::errc::message_size);
                    state.download_failed = true;
                    (void)co_await with_response([&]() -> capy::task<Error> {
                        if (res.started() && !res.finished()) {
                            co_return co_await res.abort();
                        }
                        co_return Error{};
                    });
                    co_return capy::results<>{};
                }
                copied += chunk.data.size();
                std::string_view out_view = chunk.data;
                if (cfg.modify_response_chunk) {
                    transformed.clear();
                    if (const Error transform_ec = cfg.modify_response_chunk(chunk.data, false, transformed, req)) {
                        state.download_error = transform_ec;
                        state.download_failed = true;
                        (void)co_await with_response([&]() -> capy::task<Error> {
                            if (res.started() && !res.finished()) {
                                co_return co_await res.abort();
                            }
                            co_return Error{};
                        });
                        co_return capy::results<>{};
                    }
                    out_view = transformed;
                }
                if (!out_view.empty()) {
                    const Error write_ec = co_await with_response([&] { return res.write(out_view); });
                    if (write_ec) {
                        state.download_error = write_ec;
                        state.download_failed = true;
                        co_return capy::results<>{};
                    }
                    observe_result.response_bytes += out_view.size();
                }
                const bool streaming = !downstream_cl.has_value();
                if (streaming || cfg.flush_interval.count() < 0) {
                    const Error flush_ec = co_await with_response([&] { return res.flush(); });
                    if (flush_ec) {
                        state.download_error = flush_ec;
                        state.download_failed = true;
                        co_return capy::results<>{};
                    }
                }
            }
            if (cfg.modify_response_chunk) {
                transformed.clear();
                if (const Error transform_ec = cfg.modify_response_chunk({}, true, transformed, req)) {
                    state.download_error = transform_ec;
                    state.download_failed = true;
                    (void)co_await with_response([&]() -> capy::task<Error> {
                        if (res.started() && !res.finished()) {
                            co_return co_await res.abort();
                        }
                        co_return Error{};
                    });
                    co_return capy::results<>{};
                }
                if (!transformed.empty()) {
                    const Error write_ec = co_await with_response([&] { return res.write(transformed); });
                    if (write_ec) {
                        state.download_error = write_ec;
                        state.download_failed = true;
                        co_return capy::results<>{};
                    }
                    observe_result.response_bytes += transformed.size();
                }
            }
            if (downstream_cl.has_value() && copied != *downstream_cl) {
                state.download_error = make_error_code(std::errc::protocol_error);
                state.download_failed = true;
                (void)co_await with_response([&]() -> capy::task<Error> {
                    if (res.started() && !res.finished()) {
                        co_return co_await res.abort();
                    }
                    co_return Error{};
                });
                co_return capy::results<>{};
            }

            Headers trailers_out;
            if (cfg.forward_trailers) {
                const Headers &up_trailers = stream.trailers();
                if (!up_trailers.empty()) {
                    const bool downstream_h1 = req.version() == Version::Http11 || req.version() == Version::Http1;
                    if (!downstream_h1 || !announced_trailers.empty()) {
                        for (const auto &[name, value] : up_trailers.fields()) {
                            if (is_forbidden_trailer_field(name) || !is_http_token(name) ||
                                contains_invalid_field_value(value)) {
                                continue;
                            }
                            trailers_out.add(name, value);
                        }
                        if (cfg.modify_trailers) {
                            if (const Error hook_ec = cfg.modify_trailers(trailers_out, req)) {
                                state.download_error = hook_ec;
                                state.download_failed = true;
                                (void)co_await with_response([&]() -> capy::task<Error> {
                                    if (res.started() && !res.finished()) {
                                        co_return co_await res.abort();
                                    }
                                    co_return Error{};
                                });
                                co_return capy::results<>{};
                            }
                        }
                        res.replace_trailers(std::move(trailers_out));
                        proxy_notify(cfg, [&](proxy::ProxyObserver &observer) { observer.on_trailers(info); });
                    }
                } else {
                    // Drop the empty placeholders announced for H1's Trailer
                    // header when upstream sent no trailer section at all.
                    res.replace_trailers(Headers{});
                }
            }
            const Error finish_ec = co_await with_response([&] { return res.finish(); });
            if (finish_ec) {
                state.download_error = finish_ec;
                state.download_failed = true;
            }
            if (!state.upload_finished) {
                // The response completed while the request upload is still in
                // flight; stop that upload so when_any() can unwind promptly.
                stream.cancel();
            }
        } catch (const std::exception &) {
            state.download_error = make_error_code(std::errc::io_error);
            state.download_failed = true;
        }
        co_return capy::results<>{};
    };

    if (cfg.flush_interval.count() > 0) {
        auto flush_task = [&]() -> capy::task<capy::results<>> {
            try {
                while (!state.download_completed) {
                    auto delay_task = [&]() -> capy::task<capy::results<>> {
                        auto [ec] = co_await corosio::delay(cfg.flush_interval);
                        (void)ec;
                        co_return capy::results<>{};
                    };
                    auto wait_task = [&]() -> capy::task<capy::results<>> {
                        if (!state.download_completed) {
                            (void)co_await state.download_done.wait();
                        }
                        co_return capy::results<>{};
                    };
                    (void)co_await capy::when_any(delay_task(), wait_task());
                    if (state.download_completed) {
                        break;
                    }
                    const Error flush_ec = co_await with_response([&]() -> capy::task<Error> {
                        if (!res.started() || res.finished()) {
                            co_return Error{};
                        }
                        co_return co_await res.flush();
                    });
                    if (flush_ec) {
                        // when_any cancellation winning against a completed
                        // download (or a canceled lock wait) is not a response
                        // failure.
                        if (state.download_completed || res.finished() || state.download_failed ||
                            flush_ec == std::errc::operation_canceled || flush_ec == capy::cond::canceled) {
                            break;
                        }
                        if (!state.download_error) {
                            state.download_error = flush_ec;
                        }
                        state.download_failed = true;
                        break;
                    }
                }
            } catch (...) {
            }
            co_return capy::results<>{};
        };
        (void)co_await capy::when_any(upload_task(), download_task(), flush_task());
    } else {
        (void)co_await capy::when_any(upload_task(), download_task());
    }

    if (!state.upload_finished) {
        req.body().cancel();
    }
    if (state.download_completed && !state.download_failed && res.finished()) {
        // Early upstream response may leave the upload incomplete; close the
        // upstream stream instead of returning a half-written exchange to the pool.
        if (!state.upload_finished) {
            stream.cancel();
        }
        observe_result.status = state.downstream_status != 0 ? state.downstream_status : res.status_code();
        co_return;
    }
    if (state.upload_failed && !res.started() && (state.request_too_large || state.upload_error_from_body) &&
        !proxy_downstream_cancelled(req)) {
        stream.cancel();
        const int code = state.request_too_large ? status::payload_too_large : status::bad_request;
        observe_result.error = state.upload_error;
        observe_result.status = code;
        co_await proxy_send_error(req, res, cfg, code, state.upload_error);
        co_return;
    }
    if (state.upload_failed && !res.started() && state.download_failed &&
        (state.download_error == std::errc::operation_canceled || state.download_error == capy::cond::canceled)) {
        // The download side was only stopped by when_any after the upload
        // failed; keep the real upload error/status instead of the sibling
        // cancellation.
        state.download_failed = false;
        state.download_error.clear();
    }
    if (state.download_failed) {
        stream.cancel();
        if (res.started() && !res.finished()) {
            observe_result.aborted = true;
            (void)co_await res.abort();
        }
        observe_result.error = state.download_error;
        if (!res.started() && !proxy_downstream_cancelled(req)) {
            int code = status::bad_gateway;
            if (proxy_is_timeout(state.download_error)) {
                code = status::gateway_timeout;
            } else if (state.response_too_large) {
                code = status::bad_gateway;
            }
            observe_result.status = code;
            co_await proxy_send_error(req, res, cfg, code, state.download_error);
        }
        co_return;
    }
    if (state.upload_failed) {
        stream.cancel();
        if (res.started() && !res.finished()) {
            observe_result.aborted = true;
            (void)co_await res.abort();
        }
        observe_result.error = state.upload_error;
        if (!res.started() && !proxy_downstream_cancelled(req)) {
            int code = status::bad_gateway;
            if (state.request_too_large) {
                code = status::payload_too_large;
            } else if (state.upload_error_from_body) {
                code = status::bad_request;
            } else if (proxy_is_timeout(state.upload_error)) {
                code = status::gateway_timeout;
            }
            observe_result.status = code;
            co_await proxy_send_error(req, res, cfg, code, state.upload_error);
        }
        co_return;
    }
    if (res.started() && !res.finished()) {
        observe_result.aborted = true;
        (void)co_await res.abort();
    }
}

} // namespace simple_http::detail

namespace simple_http {
namespace proxy {

class HttpReverseProxy {
  public:
    explicit HttpReverseProxy(ProxyConfig config, std::shared_ptr<ProxyObserver> observer = {})
        : m_config(std::move(config)), m_runtime(std::make_shared<detail::ProxyRuntime>(m_config)) {
        if (observer) {
            m_config.observer = std::move(observer);
        }
    }

    Handler handler() {
        auto config = m_config;
        auto runtime = m_runtime;
        return [config = std::move(config), runtime = std::move(runtime)](Request &req,
                                                                          Response &res) -> capy::task<void> {
            if (req.io_context() == nullptr) {
                co_await simple_http::detail::proxy_send_error(req, res, config, status::internal_server_error,
                                                               make_error_code(std::errc::invalid_argument));
                co_return;
            }
            auto &context = *req.io_context();
            if (!runtime->try_enter_exchange(context)) {
                co_await simple_http::detail::proxy_send_error(req, res, config, status::service_unavailable,
                                                               make_error_code(std::errc::device_or_resource_busy));
                co_return;
            }
            struct ExchangeGuard {
                detail::ProxyRuntime *runtime;
                corosio::io_context *context;
                ~ExchangeGuard() { runtime->leave_exchange(*context); }
            } guard{runtime.get(), &context};
            const auto transport = runtime->transport_for(context);
            if (!transport) {
                co_await simple_http::detail::proxy_send_error(req, res, config, status::service_unavailable,
                                                               make_error_code(std::errc::connection_reset));
                co_return;
            }
            co_await simple_http::detail::proxy_forward_exchange(req, res, config, *transport, runtime.get());
        };
    }

    void shutdown() { m_runtime->shutdown(); }

  private:
    ProxyConfig m_config;
    std::shared_ptr<detail::ProxyRuntime> m_runtime;
};

inline HttpReverseProxy make_http_reverse_proxy(ProxyConfig config) { return HttpReverseProxy{std::move(config)}; }

} // namespace proxy
} // namespace simple_http

#pragma once

// The UDP side: one socket, and every QUIC connection that arrives on it.
//
// QUIC has no accept. A connection is identified by the Connection IDs in its
// packets, so the listener's job is to demultiplex: read a datagram, work out
// which connection it belongs to, and hand it over. That is what makes a QUIC
// "listener" a routing table rather than a queue of sockets.
//
// Three things have to be answered without a connection, because they are
// exactly the cases where there is none (RFC 9000 §5.2, §7.2, §10.3):
//
//   * A version we do not speak — answer with a Version Negotiation packet.
//   * An Initial with no (or a stale) Retry token, when address validation is
//     on — answer with a Retry.
//   * A short-header packet for a connection we have never heard of — answer
//     with a stateless reset, so a peer whose connection died does not retry
//     forever.
//
// All three are forged-source hazards: each answer must be cheap and must not
// allocate state, or the listener becomes a memory amplifier. The stateless
// reset in particular is derived from the packet's own Destination Connection
// ID and a secret, so no table lookup is needed to produce it.
//
// The connection objects are keyed by Connection ID. A connection owns its IDs
// and tells us about new ones (ngtcp2 mints them); every ID it has ever
// advertised must keep routing here, because the client may switch to any of
// them at any time.
//
// Corosio shape: every endpoint of one server lives on the same single-threaded
// io_context (model A). Receive and send are coroutines started with
// `capy::run_async`; the socket is a QuicUdp (corosio udp_socket readiness plus
// the selected platform's batching/GSO). The send queue is drained by the send
// coroutine; a closed endpoint is signalled through a std::stop_source so a
// parked socket wait is cancelled instead of hanging on a socket that is
// deliberately not closed underneath its own awaitables.

#include <ngtcp2/ngtcp2.h>
#include <ngtcp2/ngtcp2_crypto.h>
#include <openssl/rand.h>

#include <boost/capy/ex/async_event.hpp>
#include <boost/capy/ex/run_async.hpp>
#include <boost/corosio/delay.hpp>
#include <boost/corosio/io_context.hpp>

#include "simple_http/core/async_types.h"
#include "simple_http/core/logging.h"
#include "simple_http/core/openssl_init.h"
#include "simple_http/core/span.h"
#include "simple_http/core/types.h"
#include "simple_http/quic/connection.h"
#include "simple_http/quic/datagram.h"
#include "simple_http/quic/endpoint_type.h"
#include "simple_http/quic/udp.h"
#include <boost/capy/cond.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <stop_token>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace simple_http::quic {

// How long a Retry token stays valid. Bounded because the token is what proves
// the client owned its address at some point, and "some point" has to expire.
inline constexpr ngtcp2_duration kRetryTokenTimeout = 30 * NGTCP2_SECONDS;

// Bound on queued outbound datagram bytes. A sender that stops reading or a
// flood of stateless replies must not grow the queue without limit; dropped
// datagrams are indistinguishable from network loss for QUIC.
inline constexpr std::size_t kMaxSendQueueBytes = 4 * 1024 * 1024;

// A Connection ID, for the endpoint's routing table.
//
// Keyed by its bytes rather than by a std::string: this lookup runs once per
// received datagram, and building a heap string per packet was a measurable
// share of a sustained-load profile. A CID is at most `NGTCP2_MAX_CIDLEN`
// bytes (20), so the key is a fixed block plus its length.
struct CidKey {
    bool operator==(const CidKey &other) const noexcept {
        if (len != other.len)
            return false;
        return std::equal(bytes.begin(), bytes.begin() + len, other.bytes.begin());
    }

    struct Hash {
        std::size_t operator()(const CidKey &k) const noexcept {
            // FNV-1a over the meaningful bytes only.
            std::size_t h = 14695981039346656037ull;
            for (std::size_t i = 0; i < k.len; ++i) {
                h ^= k.bytes[i];
                h *= 1099511628211ull;
            }
            return h;
        }
    };

    std::array<std::uint8_t, NGTCP2_MAX_CIDLEN> bytes{};
    std::uint8_t len{0};
};

// A UDP endpoint for QUIC. QUIC is another *transport*, not another address
// family.
struct QuicEndpointConfig {
    QuicConnectionConfig connection{};
    // Ask the client to prove it owns its address before any state is created.
    // Costs one round trip at connection setup and buys resistance to
    // spoofed-source floods.
    bool retry{false};
    // The versions we will speak, advertised in Version Negotiation and offered
    // to ngtcp2.
    std::vector<std::uint32_t> supported_versions{kQuicVersion1};

    // Connection admission, mirroring the TCP listener. Both counters are
    // shared across every endpoint that belongs to the same listener/server,
    // so SO_REUSEPORT fan-out does not multiply the budget. 0 means "no cap".
    //
    // QUIC has no accept queue to leave connections in: when an Initial
    // arrives while saturated it is dropped. The client's PTO retransmission
    // is admitted as soon as a slot frees, which is the transport's natural
    // backpressure. Both pointers are optional; when absent, admission is
    // unlimited and connections are not counted.
    std::size_t max_connections{0};        // this listener's own cap
    std::size_t global_max_connections{0}; // ServerConfig::max_connections
    std::shared_ptr<std::atomic<std::size_t>> active;
    std::shared_ptr<std::atomic<std::size_t>> global_active;
    // When non-null and true, new Initial packets are dropped (Server::shutdown
    // is draining); existing connections keep running.
    const std::atomic<bool> *draining{nullptr};
    // Called after a slot is released. The server uses it to re-arm TCP
    // acceptors that paused at max_connections (the QUIC path decrements the
    // shared counter itself, so Core::connection_released() cannot be called).
    std::function<void()> on_released;
    // Every endpoint of one SO_REUSEPORT listener must derive Retry and
    // stateless-reset tokens from the same secret: a client that migrates (or a
    // retried Initial) can land on a different socket, and a token issued by one
    // socket has to verify/resolve on whichever socket receives it.
    std::array<std::uint8_t, 32> shared_secret{};
    bool use_shared_secret{false};
};

// Cross-endpoint CID routing for a SO_REUSEPORT listener. A connection lives on
// the endpoint that accepted it, but a peer that migrates to a new 4-tuple can
// hash to a different socket. That socket forwards the datagram to the owning
// endpoint instead of answering with a stateless reset.
//
// The local per-endpoint table stays the fast path; this one is consulted only
// on a miss, so the common case pays no lock. In the corosio tree all endpoints
// share one io_context (model A), so forwarding is a direct call rather than a
// post; the mutex still exists because the route() caller may be a different
// thread than the one that registered the connection.
template <typename ConnectionType> class SharedCidRegistry {
  public:
    // Registers `conn` as the owner of `key`. An active connection may not be
    // silently displaced by a peer-chosen CID; returns false on conflict.
    bool add(const CidKey &key, const std::weak_ptr<ConnectionType> &conn, corosio::io_context &context) {
        auto live = conn.lock();
        if (!live) {
            return false;
        }
        std::lock_guard lock(m_mutex);
        if (const auto it = m_entries.find(key); it != m_entries.end()) {
            if (auto existing = it->second.conn.lock()) {
                if (existing.get() != live.get()) {
                    return false;
                }
            }
        }
        m_entries.insert_or_assign(key, Entry{conn, &context, live.get()});
        return true;
    }

    // Removes the entry only if it still belongs to `owner` (or is expired);
    // a delayed cleanup for an old connection must not delete its replacement.
    void remove(const CidKey &key, const ConnectionType *owner) {
        std::lock_guard lock(m_mutex);
        const auto it = m_entries.find(key);
        if (it == m_entries.end()) {
            return;
        }
        if (it->second.conn.expired() || (owner != nullptr && it->second.owner == owner)) {
            m_entries.erase(it);
        }
    }

    // Hands the datagram to the owning connection. False means no live
    // connection owns this CID (caller may answer a stateless reset).
    bool route(const CidKey &key, span<const std::uint8_t> datagram, const Endpoint &from) {
        std::shared_ptr<ConnectionType> conn;
        corosio::io_context *context = nullptr;
        {
            std::lock_guard lock(m_mutex);
            auto it = m_entries.find(key);
            if (it == m_entries.end())
                return false;
            conn = it->second.conn.lock();
            if (!conn) {
                m_entries.erase(it);
                return false;
            }
            context = it->second.context;
        }
        // Deliver on the owning endpoint's io_context: a migrated peer can hash
        // to a different SO_REUSEPORT socket. The datagram is copied because
        // the receive scratch is reused as soon as this returns.
        std::string data{reinterpret_cast<const char *>(datagram.data()), datagram.size()};
        capy::run_async(context->get_executor())(deliver(std::move(conn), std::move(data), from));
        return true;
    }

  private:
    struct Entry {
        std::weak_ptr<ConnectionType> conn;
        corosio::io_context *context;
        const ConnectionType *owner{nullptr};
    };

    static capy::task<void> deliver(std::shared_ptr<ConnectionType> conn, std::string data, Endpoint from) {
        conn->on_datagram(span<const std::uint8_t>{reinterpret_cast<const std::uint8_t *>(data.data()), data.size()},
                          from);
        co_return;
    }

    std::mutex m_mutex;
    std::unordered_map<CidKey, Entry, CidKey::Hash> m_entries;
};

class QuicEndpoint : public std::enable_shared_from_this<QuicEndpoint> {
  public:
    using Connection = QuicConnection;

    // What to do with a connection once it exists. The server supplies this; it
    // is where the HTTP/3 engine is built, which is what keeps this file free of
    // any knowledge of HTTP. `done` is called when the protocol engine has
    // finished; the endpoint then waits for the connection itself to close and
    // releases its bookkeeping.
    using ServeFn = std::function<void(std::shared_ptr<Connection>, std::function<void()>)>;

    QuicEndpoint(corosio::io_context &context, SSL_CTX *ssl_ctx, QuicEndpointConfig config, ServeFn serve,
                 std::shared_ptr<SharedCidRegistry<Connection>> shared_cids = nullptr)
        : m_context(context), m_ssl_ctx(ssl_ctx), m_config(std::move(config)), m_serve(std::move(serve)),
          m_shared_cids(std::move(shared_cids)) {
        simple_http::detail::ensure_openssl_initialized();
        if (m_config.use_shared_secret) {
            m_secret = m_config.shared_secret;
        } else if (RAND_bytes(m_secret.data(), static_cast<int>(m_secret.size())) != 1) {
            SIMPLE_HTTP_ERROR_LOG("quic: could not generate the endpoint secret");
        }
    }

    QuicEndpoint(const QuicEndpoint &) = delete;
    QuicEndpoint &operator=(const QuicEndpoint &) = delete;
    QuicEndpoint(QuicEndpoint &&) = delete;
    QuicEndpoint &operator=(QuicEndpoint &&) = delete;

    // Bind the socket. Returns false and reports why on failure.
    //
    // QuicUdp opens and binds in its constructor and reports failure by
    // throwing std::system_error (a startup-time error), so this adapter turns
    // that back into the error_code the old open() contract promised.
    bool open(const Endpoint &endpoint, bool reuse_port, error_code &ec) {
        try {
            QuicUdpOptions options{};
            options.max_datagram_size = max_datagram_size(m_config.connection.max_udp_payload_size);
            m_socket = std::make_unique<QuicUdp>(m_context, endpoint.to_corosio(), reuse_port, options);
        } catch (const std::system_error &error) {
            ec = error.code();
            return false;
        } catch (const std::exception &) {
            ec = make_errc_code(std::errc::io_error);
            return false;
        }
        // A generous receive buffer: QUIC's own flow control is the real limit,
        // and a small kernel buffer turns a burst into avoidable loss. The
        // socket is already open and bound, so this is a post-bind tuning
        // knob; the platform backend owns the OS socket option call.
        (void)m_socket->set_receive_buffer(8 * 1024 * 1024);
        return true;
    }

    [[nodiscard]] std::uint16_t port() const { return m_socket ? m_socket->local_endpoint().port() : 0; }

    // Start reading and sending. Returns immediately; both coroutines run
    // until close().
    void start() {
        if (m_started || !m_socket)
            return;
        m_started = true;
        // Each coroutine is launched with the endpoint's stop token, so close()
        // cancels whichever socket wait is parked instead of leaving it to the
        // io_context teardown.
        auto self = this->shared_from_this();
        capy::run_async(m_context.get_executor(), m_stop.get_token())(receive_loop(self));
        capy::run_async(m_context.get_executor(), m_stop.get_token())(send_loop(std::move(self)));
    }

    // Stop listening. Connections are left alone; use shutdown_connections()
    // first to wind them down. In model A this runs on the endpoint's
    // single-threaded io_context, like every other member.
    void close() { close_on_executor(); }

    // Ask every live connection to close. This is the shutdown path the Server
    // uses: it is not a connection error, so each connection gets a proper
    // application close rather than a silent socket drop.
    void shutdown_connections() { shutdown_connections_on_executor(); }

    // Both of the above, with the queued CONNECTION_CLOSE datagrams flushed
    // before the io_context stops. The Server calls this on the endpoint's
    // executor before tearing the pool down — otherwise receive_loop stays
    // parked on the UDP socket and every stop() pays the pool's full drain
    // grace.
    void shutdown_on_executor() {
        shutdown_connections_on_executor();
        close_on_executor();
    }

  private:
    void shutdown_connections_on_executor() {
        // RFC 9114 §8.1: H3_NO_ERROR (0x0100) is the graceful application close.
        static constexpr std::uint64_t kH3NoError = 0x100;
        // The CID table holds weak references, so each entry has to be promoted
        // — and a connection may legitimately be gone already.
        for (auto &[id, weak] : m_by_cid) {
            if (auto conn = weak.lock())
                conn->close(kH3NoError, "server stopping");
        }
    }

    void close_on_executor() {
        if (m_closed)
            return;
        m_closed = true;
        // Cancels the parked receive and send waits. The socket itself is not
        // closed here: its awaitables keep a reference, and destroying the
        // socket underneath them would be a use-after-free.
        m_stop.request_stop();
        // Connection::close() built CONNECTION_CLOSE synchronously and queued
        // it. Flush it best-effort, like every other send on this path: a full
        // socket buffer means the peer gets the timeout instead. If a send is
        // in flight its wait was just cancelled, and send_loop performs this
        // flush on the way out — touching the deque here would race the views
        // it handed to the platform backend.
        if (!m_send_inflight) {
            flush_send_queue();
        }
        m_send_wake.set();
    }

    using ConnectionPtr = std::shared_ptr<Connection>;

    // --- datagram in -------------------------------------------------------

    static capy::task<> receive_loop(std::shared_ptr<QuicEndpoint> self) {
        for (;;) {
            if (self->m_closed) {
                break;
            }
            // QuicUdp waits for readability, then drains one receive batch.
            // Looping here keeps a burst from costing one event-loop wake-up
            // per packet; the readiness wait is satisfied immediately while
            // the socket still has datagrams queued.
            auto [ec, received] = co_await self->m_socket->receive();
            if (ec) {
                // Cancellation / teardown ends the loop. Everything else is
                // transient and must not kill the listener: a previous send
                // can draw an ICMP port-unreachable, which surfaces here as
                // ECONNREFUSED on the next receive, and EINTR is likewise not
                // a reason to stop.
                if (self->m_closed || ec == capy::cond::canceled || ec == std::errc::bad_file_descriptor) {
                    break;
                }
                continue;
            }
            for (const auto &datagram : received) {
                for_each_datagram(datagram, [&](span<const std::uint8_t> payload) {
                    if (!payload.empty()) {
                        self->handle_datagram(payload, datagram.from);
                    }
                });
            }
        }
    }

    void handle_datagram(span<const std::uint8_t> data, const Endpoint &remote) {
        if (m_closed)
            return;
        ngtcp2_version_cid vc{};
        // RFC 9000 §17.2 caps a connection ID at NGTCP2_MAX_CIDLEN (20)
        // octets. The configured length is a public knob; passing an
        // unchecked one to ngtcp2_pkt_decode_version_cid lets vc.dcidlen
        // exceed the fixed ngtcp2_cid buffer used by send_stateless_reset.
        const std::size_t scid_len = std::min<std::size_t>(m_config.connection.connection_id_length, NGTCP2_MAX_CIDLEN);
        switch (ngtcp2_pkt_decode_version_cid(&vc, data.data(), data.size(), scid_len)) {
        case 0:
            break;
        case NGTCP2_ERR_VERSION_NEGOTIATION:
            // The client offered a version we do not speak. Tell it what we
            // do speak, and drop the packet: there is no connection yet and
            // creating one for a version we cannot complete would be worse
            // than saying so.
            send_version_negotiation(vc, remote);
            return;
        default:
            return;
        }
        // ngtcp2 accepts every version the library knows (including QUIC v2);
        // the listener's configured set is what governs. Answer unsupported
        // long-header versions of a valid Initial size with Version
        // Negotiation, and ignore a Version Negotiation packet itself.
        if ((data[0] & 0x80U) != 0) {
            if (vc.version == 0)
                return;
            const bool supported = std::find(m_config.supported_versions.begin(), m_config.supported_versions.end(),
                                             vc.version) != m_config.supported_versions.end();
            if (!supported) {
                if (data.size() >= NGTCP2_MAX_UDP_PAYLOAD_SIZE)
                    send_version_negotiation(vc, remote);
                return;
            }
        }

        const CidKey key = cid_key(vc.dcid, vc.dcidlen);
        auto it = m_by_cid.find(key);
        if (it != m_by_cid.end()) {
            if (auto conn = it->second.lock()) {
                conn->on_datagram(data, remote);
            } else {
                m_by_cid.erase(it);
            }
            return;
        }

        // Not ours locally. A migrating peer can hash to a different
        // SO_REUSEPORT socket even though the connection lives here; forward it
        // to the owning endpoint before treating the CID as unknown.
        if (m_shared_cids && m_shared_cids->route(key, data, remote)) {
            return;
        }

        // No connection owns this Destination Connection ID. Either it is a new
        // Initial (which is how connections are born), or it is a stale packet
        // for a connection that is gone.
        ngtcp2_pkt_hd hd{};
        if (ngtcp2_accept(&hd, data.data(), data.size()) != 0) {
            // A packet we cannot accept. If it is a short-header packet long
            // enough to be indistinguishable from a reset, answer with a
            // stateless reset — that is the only way a peer learns its
            // connection is dead (RFC 9000 §10.3).
            if (!(data[0] & 0x80) && data.size() >= NGTCP2_MIN_STATELESS_RESET_RANDLEN) {
                send_stateless_reset(data.size(), vc, remote);
            }
            return;
        }

        if (m_config.draining != nullptr && m_config.draining->load(std::memory_order_relaxed)) {
            return; // server is draining: refuse new connections
        }

        // hd is an Initial. Decide whether to validate the client's address.
        std::vector<std::uint8_t> token;
        ngtcp2_token_type token_type = NGTCP2_TOKEN_TYPE_UNKNOWN;
        std::array<std::uint8_t, NGTCP2_MAX_CIDLEN> original_dcid{};
        std::size_t original_dcid_len = 0;
        // After a Retry this is the Retry packet's SCID, which the client put in
        // the second Initial's DCID. It has to come back as
        // retry_source_connection_id (§7.3), separately from the ODCID the token
        // carried.
        std::array<std::uint8_t, NGTCP2_MAX_CIDLEN> retry_scid_bytes{};
        std::size_t retry_scid_len = 0;
        bool retried = false;

        if (m_config.retry) {
            if (hd.tokenlen == 0) {
                send_retry(hd, vc, remote);
                return;
            }
            ngtcp2_cid odcid{};
            // The Retry's SCID is the DCID of this (second) Initial. Passing
            // the Initial's *SCID* here makes the token's AAD differ from the
            // one the Retry was issued with, so every legitimate token fails.
            ngtcp2_cid retry_scid{};
            ngtcp2_cid_init(&retry_scid, vc.dcid, vc.dcidlen);
            const int vrv = ngtcp2_crypto_verify_retry_token2(
                &odcid, hd.token, hd.tokenlen, m_secret.data(), m_secret.size(), hd.version,
                reinterpret_cast<const ngtcp2_sockaddr *>(remote.data()), static_cast<ngtcp2_socklen>(remote.size()),
                &retry_scid, kRetryTokenTimeout,
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now().time_since_epoch())
                    .count());
            if (vrv != 0) {
                // The token is unreadable, expired, or was issued for a
                // different address. Ask again rather than guessing.
                send_retry(hd, vc, remote);
                return;
            }
            // After a Retry the client's DCID is the Retry's SCID, and the
            // *original* DCID is what the token carried.
            original_dcid_len = std::min<std::size_t>(odcid.datalen, original_dcid.size());
            std::copy(odcid.data, odcid.data + original_dcid_len, original_dcid.begin());
            retry_scid_len = std::min<std::size_t>(vc.dcidlen, retry_scid_bytes.size());
            std::copy(vc.dcid, vc.dcid + retry_scid_len, retry_scid_bytes.begin());
            retried = true;
            token.assign(hd.token, hd.token + hd.tokenlen);
            token_type = NGTCP2_TOKEN_TYPE_RETRY;
        } else {
            // Address validation off: the client's DCID is the original one.
            original_dcid_len = std::min<std::size_t>(vc.dcidlen, original_dcid.size());
            std::copy(vc.dcid, vc.dcid + original_dcid_len, original_dcid.begin());
            // Do not classify a client-supplied token as NEW_TOKEN. This server
            // never issues NEW_TOKEN frames, so it cannot have issued this one;
            // ngtcp2 treats a NEW_TOKEN as proof the address was validated and
            // lifts the 3x anti-amplification limit, which a forged source could
            // otherwise use to reflect traffic. Drop it and stay unvalidated.
            token.clear();
            token_type = NGTCP2_TOKEN_TYPE_UNKNOWN;
        }

        QuicBootstrap bootstrap;
        bootstrap.client_scid_len = std::min<std::size_t>(hd.scid.datalen, bootstrap.client_scid.size());
        std::copy(hd.scid.data, hd.scid.data + bootstrap.client_scid_len, bootstrap.client_scid.begin());
        bootstrap.original_dcid = original_dcid;
        bootstrap.original_dcid_len = original_dcid_len;
        bootstrap.retry_scid = retry_scid_bytes;
        bootstrap.retry_scid_len = retry_scid_len;
        bootstrap.retried = retried;
        bootstrap.version = hd.version;
        bootstrap.token = std::move(token);
        bootstrap.token_type = token_type;

        const Endpoint local = m_socket ? Endpoint::from(m_socket->local_endpoint()) : Endpoint{};

        // The Initial is well-formed and all stateless work is done: only now
        // does accepting it allocate connection state, so this is the point the
        // cap has to gate.
        if (!try_acquire_connection()) {
            SIMPLE_HTTP_DEBUG_LOG("quic: connection limit reached; dropping Initial");
            return;
        }

        std::shared_ptr<Connection> conn;
        try {
            auto self = this->shared_from_this();
            conn = std::make_shared<Connection>(
                m_context, m_ssl_ctx, m_config.connection, bootstrap, m_config.supported_versions, local, remote,
                span<const std::uint8_t>{m_secret.data(), m_secret.size()},
                [weak = std::weak_ptr<QuicEndpoint>(self)](SendItem &&item) {
                    if (auto endpoint = weak.lock()) {
                        endpoint->queue_datagram(std::move(item));
                    }
                },
                m_socket != nullptr ? m_socket->capabilities().max_gso_segments : 1);
        } catch (const std::bad_alloc &) {
            release_connection();
            SIMPLE_HTTP_ERROR_LOG("quic: allocation failed for a new connection");
            return;
        }
        if (conn->init_failed()) {
            release_connection();
            SIMPLE_HTTP_ERROR_LOG("quic: could not set up TLS for a new connection");
            return;
        }
        auto self = this->shared_from_this();
        try {
            // Every CID ngtcp2 may hand out later has to route here too. Without
            // this a client that migrates to a fresh connection ID becomes
            // unreachable — and its packets look exactly like those of a
            // connection that never existed.
            const std::weak_ptr<Connection> weak_conn = conn;
            conn->set_cid_callbacks(
                [self, weak = weak_conn](span<const std::uint8_t> cid, span<const std::uint8_t>) {
                    self->associate_cid(cid, weak);
                },
                [self, weak = weak_conn](span<const std::uint8_t> cid) {
                    if (auto live = weak.lock()) {
                        self->dissociate_cid(cid, live.get());
                    }
                });

            if (!conn->init()) {
                release_connection();
                SIMPLE_HTTP_ERROR_LOG("quic: ngtcp2 could not create a connection");
                return;
            }
            // The Initial itself still has to be delivered — it carries the
            // ClientHello. Our own Source Connection ID is already in the table:
            // `init()` walks the IDs ngtcp2 pre-allocated and registers each one.
            //
            // The client's initial DCID must route here too. A ClientHello that
            // carries a large PSK (or many extensions) is split across several
            // Initial packets; all of them — and any Initial retransmission —
            // use the same client-chosen DCID, not one of our server SCIDs yet.
            // Without this entry each fragment looks like a new connection, the
            // ClientHello is never reassembled, and no session ticket is ever
            // decrypted.
            associate_cid(span<const std::uint8_t>{vc.dcid, vc.dcidlen}, std::weak_ptr<Connection>(conn));
            conn->on_datagram(data, remote);

            serve(conn);
        } catch (const std::bad_alloc &) {
            release_connection();
            forget_cids(conn.get());
            SIMPLE_HTTP_ERROR_LOG("quic: allocation failed while starting a connection");
        }
    }

    // Wait for a connection to finish, then drop its bookkeeping. The old tree
    // used a token-based async_await_closed callback; the coroutine form keeps
    // the same "one waiter per finished connection" accounting.
    // A peer that has not yet processed our CONNECTION_CLOSE may send one more
    // packet. If its CIDs were forgotten already, that packet looks like an
    // unknown short-header packet and gets a stateless reset — which races with
    // (and at the client can replace) the transport error we just sent. Keep the
    // CID entries routable briefly after close; late packets reach the closed
    // connection, whose on_datagram drops them.
    static constexpr auto kClosedCidHold = std::chrono::seconds(1);

    static capy::task<> await_and_forget(std::shared_ptr<QuicEndpoint> self, std::shared_ptr<Connection> conn) {
        co_await conn->await_closed();
        self->release_connection();
        (void)co_await corosio::delay(kClosedCidHold);
        self->forget_cids(conn.get());
    }

    void serve(ConnectionPtr conn) {
        // The engine's own run() drives the connection; this wrapper exists to
        // keep the connection alive until it is finished and to drop the
        // bookkeeping entry afterwards.
        auto self = this->shared_from_this();
        m_serve(conn, [self, conn]() mutable {
            capy::run_async(self->m_context.get_executor())(await_and_forget(std::move(self), std::move(conn)));
        });
    }

    // --- connection admission ---------------------------------------------
    //
    // Mirrors the TCP accept loop: the server-wide budget and this listener's
    // own budget are checked against counters shared by every endpoint of the
    // same runtime. An Initial over the limit is dropped (no connection state,
    // no handshake) and the client retries on PTO.
    bool try_acquire_connection() {
        const auto &listener = m_config.active;
        const auto &global = m_config.global_active;
        if (!listener || !global)
            return true; // standalone endpoint: no budget configured
        for (;;) {
            std::size_t current = global->load(std::memory_order_acquire);
            if (m_config.global_max_connections != 0 && current >= m_config.global_max_connections)
                return false;
            if (global->compare_exchange_weak(current, current + 1, std::memory_order_acq_rel))
                break;
        }
        const std::size_t here = listener->fetch_add(1, std::memory_order_acq_rel);
        if (m_config.max_connections != 0 && here >= m_config.max_connections) {
            listener->fetch_sub(1, std::memory_order_acq_rel);
            global->fetch_sub(1, std::memory_order_acq_rel);
            return false;
        }
        return true;
    }

    void release_connection() {
        if (!m_config.active || !m_config.global_active)
            return;
        m_config.active->fetch_sub(1, std::memory_order_acq_rel);
        m_config.global_active->fetch_sub(1, std::memory_order_acq_rel);
        if (m_config.on_released)
            m_config.on_released();
    }

    // --- CID table ---------------------------------------------------------

    static CidKey cid_key(const std::uint8_t *data, std::size_t len) {
        CidKey key;
        key.len = static_cast<std::uint8_t>(std::min<std::size_t>(len, key.bytes.size()));
        std::copy_n(data, key.len, key.bytes.begin());
        return key;
    }

    void associate_cid(span<const std::uint8_t> cid, const std::weak_ptr<Connection> &conn) {
        if (cid.empty())
            return;
        auto live = conn.lock();
        if (!live)
            return;
        const CidKey key = cid_key(cid.data(), cid.size());
        if (const auto existing = m_by_cid.find(key); existing != m_by_cid.end()) {
            if (auto owner = existing->second.lock(); owner && owner.get() != live.get()) {
                // Another live connection owns this CID. Do not steal its
                // route entry for a peer-chosen (possibly colliding) ID.
                return;
            }
        }
        if (m_shared_cids && !m_shared_cids->add(key, conn, m_context)) {
            return;
        }
        m_by_cid[key] = conn;
        // Remember which keys this connection owns. ngtcp2 retires an ID through
        // its `remove_connection_id` callback, but it does not call that on
        // teardown — `ngtcp2_conn_del` only frees memory. Without this list every
        // connection that ever existed leaves its connection IDs in the table
        // for the life of the endpoint (an entry is only dropped when a datagram
        // happens to arrive for it, which for a random 18-byte ID never happens).
        auto &keys = m_cids_by_conn[live.get()];
        if (std::find(keys.begin(), keys.end(), key) == keys.end()) {
            keys.push_back(key);
        }
    }

    void dissociate_cid(span<const std::uint8_t> cid, const Connection *owner) {
        if (cid.empty())
            return;
        const CidKey key = cid_key(cid.data(), cid.size());
        if (m_shared_cids && owner != nullptr)
            m_shared_cids->remove(key, owner);
        auto it = m_by_cid.find(key);
        if (it == m_by_cid.end())
            return;
        auto live = it->second.lock();
        if (live && owner != nullptr && live.get() != owner) {
            return; // the route was reassigned to a different live connection
        }
        // Also drop it from the owning connection's list. Otherwise a
        // long-lived connection that rotates IDs leaves one vector entry per
        // retired CID until teardown.
        if (live) {
            if (auto owned = m_cids_by_conn.find(live.get()); owned != m_cids_by_conn.end()) {
                auto &keys = owned->second;
                keys.erase(std::remove(keys.begin(), keys.end(), key), keys.end());
                if (keys.empty())
                    m_cids_by_conn.erase(owned);
            }
        }
        m_by_cid.erase(it);
    }

    // Drop everything the CID table still holds for a finished connection.
    void forget_cids(const Connection *conn) {
        const auto it = m_cids_by_conn.find(conn);
        if (it == m_cids_by_conn.end())
            return;
        for (const CidKey &key : it->second) {
            const auto current = m_by_cid.find(key);
            if (current != m_by_cid.end()) {
                const auto live = current->second.lock();
                if (!live || live.get() == conn) {
                    m_by_cid.erase(current);
                    if (m_shared_cids) {
                        m_shared_cids->remove(key, conn);
                    }
                }
            }
        }
        m_cids_by_conn.erase(it);
    }

    // --- stateless answers --------------------------------------------------

    // These build their datagram in a stack buffer, so the payload is copied
    // into the queued item — the cheap move path is for the connection's
    // persistent send buffers; these are one-per-connection events at most.
    void queue_datagram_copy(span<const std::uint8_t> data, const Endpoint &to) {
        if (m_closed)
            return;
        SendItem item;
        item.data.assign(data.begin(), data.end());
        item.to = to;
        queue_datagram(std::move(item));
    }

    void send_version_negotiation(const ngtcp2_version_cid &vc, const Endpoint &remote) {
        std::array<std::uint8_t, kMaxDatagram> buf;
        // The server must swap the connection IDs in its answer (§6.1): the
        // client checks that its own SCID came back as the DCID, which is what
        // stops an off-path attacker from injecting a downgrade.
        const ngtcp2_ssize n = ngtcp2_pkt_write_version_negotiation(
            buf.data(), buf.size(), static_cast<std::uint8_t>(random_byte()), vc.scid, vc.scidlen, vc.dcid, vc.dcidlen,
            m_config.supported_versions.data(), m_config.supported_versions.size());
        if (n > 0)
            queue_datagram_copy(span<const std::uint8_t>{buf.data(), static_cast<std::size_t>(n)}, remote);
    }

    void send_retry(const ngtcp2_pkt_hd &hd, const ngtcp2_version_cid &vc, const Endpoint &remote) {
        std::array<std::uint8_t, kMaxDatagram> buf;
        std::array<std::uint8_t, NGTCP2_CRYPTO_MAX_RETRY_TOKENLEN2> token;
        // The Retry's own Source Connection ID, which the client will echo as
        // its DCID. Validating against it is what binds the token to the Retry.
        ngtcp2_cid retry_scid{};
        retry_scid.datalen = std::min<std::size_t>(m_config.connection.connection_id_length, NGTCP2_MAX_CIDLEN);
        if (RAND_bytes(retry_scid.data, static_cast<int>(retry_scid.datalen)) != 1)
            return;

        ngtcp2_cid odcid{};
        ngtcp2_cid_init(&odcid, vc.dcid, vc.dcidlen);

        const ngtcp2_ssize tokenlen = ngtcp2_crypto_generate_retry_token2(
            token.data(), m_secret.data(), m_secret.size(), hd.version,
            reinterpret_cast<const ngtcp2_sockaddr *>(remote.data()), static_cast<ngtcp2_socklen>(remote.size()),
            &retry_scid, &odcid,
            std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
                .count());
        if (tokenlen < 0)
            return;

        const ngtcp2_ssize n = ngtcp2_crypto_write_retry(buf.data(), buf.size(), hd.version, &hd.scid, &retry_scid,
                                                         &hd.dcid, token.data(), static_cast<std::size_t>(tokenlen));
        if (n > 0)
            queue_datagram_copy(span<const std::uint8_t>{buf.data(), static_cast<std::size_t>(n)}, remote);
    }

    void send_stateless_reset(std::size_t packet_len, const ngtcp2_version_cid &vc, const Endpoint &remote) {
        // RFC 9000 §10.3: a reset is at least 21 octets (token + 5 random) and
        // strictly smaller than the packet it answers. A packet too small to fit
        // a valid reset is simply dropped.
        constexpr std::size_t kTokenLen = NGTCP2_STATELESS_RESET_TOKENLEN;
        constexpr std::size_t kMinTotal = kTokenLen + NGTCP2_MIN_STATELESS_RESET_RANDLEN;
        // Reset output is 1 header byte + rand_len + token; it must be
        // strictly smaller than the triggering packet.
        if (packet_len <= kMinTotal + 1)
            return;
        std::array<std::uint8_t, kMaxDatagram> buf;
        std::array<std::uint8_t, NGTCP2_STATELESS_RESET_TOKENLEN> token;
        ngtcp2_cid cid{};
        // Derived from the DCID in the packet and our secret, so any observer of
        // that packet can compute it (RFC 9000 §10.3.1) — which is exactly what
        // makes it unforgeable by an attacker who cannot see the traffic, and
        // verifiable by the peer that can. conn::init advertises the same
        // derivation for the connection's own CIDs.
        // Defence in depth: even if a future decoder path reports a longer
        // DCID, never write past ngtcp2_cid::data.
        ngtcp2_cid_init(&cid, vc.dcid, std::min<std::size_t>(vc.dcidlen, NGTCP2_MAX_CIDLEN));
        if (ngtcp2_crypto_generate_stateless_reset_token(token.data(), m_secret.data(), m_secret.size(), &cid) != 0) {
            return;
        }
        std::array<std::uint8_t, kMaxDatagram> rand;
        const std::size_t rand_len =
            std::min(packet_len - 2 - kTokenLen, rand.size() - kTokenLen - 1); // >= 5 by the check above
        if (RAND_bytes(rand.data(), static_cast<int>(rand_len)) != 1)
            return;
        const ngtcp2_ssize n =
            ngtcp2_pkt_write_stateless_reset(buf.data(), buf.size(), token.data(), rand.data(), rand_len);
        if (n > 0)
            queue_datagram_copy(span<const std::uint8_t>{buf.data(), static_cast<std::size_t>(n)}, remote);
    }

    static std::uint8_t random_byte() {
        std::uint8_t b = 0;
        if (RAND_bytes(&b, 1) != 1)
            return 0;
        return b;
    }

    // --- datagram out -------------------------------------------------------
    //
    // Sends are queued and drained by one coroutine rather than issued inline.
    // The reason is that connections produce datagrams from inside ngtcp2
    // callbacks and from a send loop that must not block; a socket that is
    // briefly unwritable would otherwise either stall a connection or force it
    // to drop a packet it has already committed to retransmitting. Payloads are
    // moved in and out — the per-packet copy this used to do was a measurable
    // share of a sustained-load profile.

    void queue_datagram(SendItem &&item) {
        if (m_closed)
            return;
        const std::size_t bytes = item.data.size();
        if (bytes > kMaxSendQueueBytes || m_send_queue_bytes > kMaxSendQueueBytes - bytes)
            return;
        m_send_queue_bytes += bytes;
        m_send_queue.emplace_back(std::move(item));
        m_send_wake.set();
    }

    // Synchronous best-effort drain, used only when no send is in flight (or
    // after the in-flight one has returned). Returns nothing: a datagram the
    // kernel refuses is dropped, because QUIC retransmits and ngtcp2 owns the
    // deadline.
    void flush_send_queue() {
        if (!m_socket) {
            m_send_queue.clear();
            m_send_queue_bytes = 0;
            return;
        }
        while (!m_send_queue.empty()) {
            SendItem item = std::move(m_send_queue.front());
            const std::size_t bytes = item.data.size();
            m_send_queue.pop_front();
            m_send_queue_bytes = m_send_queue_bytes > bytes ? m_send_queue_bytes - bytes : 0;
            UdpDatagram view{};
            view.destination = &item.to;
            view.data = span<const std::uint8_t>{item.data.data(), item.data.size()};
            view.segment_size = item.segment_size;
            auto [ec, sent] = m_socket->try_send(span<const UdpDatagram>{&view, 1});
            if (ec || sent == 0) {
                break;
            }
        }
        // Best-effort shutdown flush: whatever the kernel would not take now
        // is dropped, like any other send failure on an unreliable transport.
        m_send_queue.clear();
        m_send_queue_bytes = 0;
    }

    static capy::task<> send_loop(std::shared_ptr<QuicEndpoint> self) {
        // Reused across batches to avoid per-batch allocations. The items must
        // stay alive and unmoved until send() completes: the platform views
        // point into them.
        const std::size_t send_batch = std::max<std::size_t>(1, self->m_socket->capabilities().max_send_batch);
        std::vector<SendItem> inflight;
        inflight.reserve(send_batch);
        std::vector<UdpDatagram> batch;
        batch.reserve(send_batch);
        for (;;) {
            if (self->m_closed && self->m_send_queue.empty())
                break;

            if (!self->m_send_queue.empty()) {
                inflight.clear();
                while (!self->m_send_queue.empty() && inflight.size() < send_batch) {
                    SendItem item = std::move(self->m_send_queue.front());
                    const std::size_t bytes = item.data.size();
                    self->m_send_queue.pop_front();
                    self->m_send_queue_bytes = self->m_send_queue_bytes > bytes ? self->m_send_queue_bytes - bytes : 0;
                    inflight.push_back(std::move(item));
                }

                batch.resize(inflight.size());
                for (std::size_t i = 0; i < inflight.size(); ++i) {
                    batch[i].destination = &inflight[i].to;
                    batch[i].data = span<const std::uint8_t>{inflight[i].data.data(), inflight[i].data.size()};
                    batch[i].segment_size = inflight[i].segment_size;
                }

                self->m_send_inflight = true;
                auto [ec, sent] = co_await self->m_socket->send(batch);
                self->m_send_inflight = false;

                if (self->m_closed) {
                    // close_on_executor() deferred the flush to us; return the
                    // part send did not take and flush the rest. This is the
                    // last chance for the CONNECTION_CLOSE datagrams.
                    for (std::size_t i = inflight.size(); i > sent; --i) {
                        self->m_send_queue_bytes += inflight[i - 1].data.size();
                        self->m_send_queue.push_front(std::move(inflight[i - 1]));
                    }
                    self->flush_send_queue();
                    break;
                }
                if (ec) {
                    // A send error is not fatal: QUIC retransmits and ngtcp2
                    // owns the deadline. Drop the batch and keep draining.
                    continue;
                }
                // The platform may have accepted only a prefix; return the
                // rest to the front, order preserved, and retry.
                for (std::size_t i = inflight.size(); i > sent; --i) {
                    self->m_send_queue_bytes += inflight[i - 1].data.size();
                    self->m_send_queue.push_front(std::move(inflight[i - 1]));
                }
                continue;
            }

            self->m_send_wake.clear();
            auto [ec] = co_await self->m_send_wake.wait();
            if (ec == capy::cond::canceled)
                break;
        }
    }

    corosio::io_context &m_context;
    std::unique_ptr<QuicUdp> m_socket;
    SSL_CTX *m_ssl_ctx;
    QuicEndpointConfig m_config;
    ServeFn m_serve;
    std::shared_ptr<SharedCidRegistry<Connection>> m_shared_cids;

    std::array<std::uint8_t, 32> m_secret{};

    std::unordered_map<CidKey, std::weak_ptr<Connection>, CidKey::Hash> m_by_cid;
    // Which keys in `m_by_cid` belong to which connection, so they can be
    // released when it ends (see associate_cid / forget_cids).
    std::unordered_map<const Connection *, std::vector<CidKey>> m_cids_by_conn;

    std::deque<SendItem> m_send_queue;
    std::size_t m_send_queue_bytes{0};
    capy::async_event m_send_wake;
    std::stop_source m_stop;
    // True while send_loop is parked inside QuicUdp::send(). close() must not
    // touch the queue then: the platform views handed to the kernel point into
    // it.
    bool m_send_inflight{false};
    bool m_started{false};
    bool m_closed{false};
};

} // namespace simple_http::quic

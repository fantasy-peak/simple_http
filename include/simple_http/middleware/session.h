#pragma once

// Server-side sessions for the coroutine-native backend.
//
// The middleware loads a session id from a cookie, awaits a SessionStore, and
// publishes a Session handle on the request. The handler mutates that handle;
// after the chain returns, the middleware awaits one save. The cookie carries
// only an opaque id - values stay in the store and are never trusted from the
// client. Ids come from RAND_bytes (OpenSSL) and are base64url-encoded.
//
//     auto store = std::make_shared<simple_http::MemorySessionStore>();
//     router.use(simple_http::middleware::session(store, {
//         .cookie_name = "__Host-sid",
//         .secure = true,
//         .http_only = true,
//         .same_site = "Lax",
//     }));
//
//     router.post("/login", [](Request &req, Response &res) -> Task {
//         if (auto *s = simple_http::session(req)) {
//             s->regenerate_id();       // session-fixation defense
//             s->set("uid", "42");
//         }
//         res.status(status::no_content);
//         co_await res.send({});
//     });
//
// A SessionStore implementation may be asynchronous (Redis/database): it is
// awaited from the connection coroutine, so it must complete without touching
// the request/response itself. One store is shared by every connection, which
// is why the in-process MemorySessionStore keeps its own mutex.

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

#include <openssl/rand.h>

#include "simple_http/core/async_types.h"
#include "simple_http/core/base64.h"
#include "simple_http/core/http_date.h"
#include "simple_http/core/http_field.h"
#include "simple_http/core/types.h"
#include "simple_http/request.h"
#include "simple_http/response.h"
#include "simple_http/router.h" // Middleware, Next

namespace simple_http {

// Bytes of entropy behind an opaque session/CSRF id. 32 bytes (256 bits) keeps
// collisions impossible in practice and the base64url encoding at 43 chars.
inline constexpr std::size_t kSessionTokenBytes = 32;

// A cryptographically random opaque token, base64url-encoded without padding.
// RAND_bytes is the primary source; a random_device fallback keeps a broken RNG
// from turning into a predictable id.
inline std::string random_token(std::size_t bytes = kSessionTokenBytes) {
    std::string raw(bytes, '\0');
    if (RAND_bytes(reinterpret_cast<unsigned char *>(raw.data()), static_cast<int>(bytes)) != 1) {
        std::random_device rd;
        for (char &c : raw) {
            c = static_cast<char>(rd() & 0xFF);
        }
    }
    return base64_url_encode(raw);
}

// The data a SessionStore persists. Deliberately plain (string keys and values)
// so a store can serialize it however it likes.
struct SessionData {
    std::map<std::string, std::string, std::less<>> values;
    std::int64_t expires_unix{0};
};

// The storage seam. All three operations are coroutines awaited from the
// connection coroutine; the caller owns the id/data for the duration of the
// await, so a store may only copy what it needs past that point.
//
// `load` reports "no such session" as a successful result holding nullopt;
// a non-zero error means the store itself failed. The middleware starts a
// fresh session in either case, matching the Asio implementation.
class SessionStore {
  public:
    using LoadResult = Result<std::optional<SessionData>>;

    SessionStore() = default;
    virtual ~SessionStore() = default;

    SessionStore(const SessionStore &) = delete;
    SessionStore &operator=(const SessionStore &) = delete;
    SessionStore(SessionStore &&) = delete;
    SessionStore &operator=(SessionStore &&) = delete;

    virtual capy::task<LoadResult> load(std::string_view id) = 0;
    virtual capy::task<Error> save(std::string_view id, SessionData data) = 0;
    virtual capy::task<Error> destroy(std::string_view id) = 0;

    // Refresh expiry without rewriting the payload. Stores with a cheaper
    // in-place update should override this.
    virtual capy::task<Error> touch(std::string_view id, std::int64_t expires_unix) {
        auto [ec, data] = co_await load(id);
        if (ec || !data.has_value()) {
            co_return ec;
        }
        data->expires_unix = expires_unix;
        co_return co_await save(id, std::move(*data));
    }
};

// In-process store. The mutex is the deliberate exception to the per-connection
// threading model: one store is shared by every connection (and possibly every
// worker). No lock is held across a suspension point - each operation does its
// map work and then co_returns.
class MemorySessionStore final : public SessionStore {
  public:
    explicit MemorySessionStore(std::size_t max_sessions = 100000) : m_max_sessions(max_sessions) {}

    capy::task<LoadResult> load(std::string_view id) override {
        std::optional<SessionData> out;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            const auto it = m_sessions.find(id);
            if (it != m_sessions.end()) {
                if (it->second.expires_unix != 0 && it->second.expires_unix <= now_unix()) {
                    m_sessions.erase(it);
                } else {
                    out = it->second;
                }
            }
        }
        co_return LoadResult{Error{}, std::move(out)};
    }

    capy::task<Error> save(std::string_view id, SessionData data) override {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            evict_expired();
            if (const auto it = m_sessions.find(id); it != m_sessions.end()) {
                it->second = std::move(data);
            } else {
                if (m_max_sessions != 0 && m_sessions.size() >= m_max_sessions) {
                    // Bounded memory: drop any entry. A session store is not a
                    // cache; this is a safety valve, not an LRU.
                    m_sessions.erase(m_sessions.begin());
                }
                m_sessions.emplace(std::string{id}, std::move(data));
            }
        }
        co_return Error{};
    }

    capy::task<Error> destroy(std::string_view id) override {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (const auto it = m_sessions.find(id); it != m_sessions.end()) {
                m_sessions.erase(it);
            }
        }
        co_return Error{};
    }

    capy::task<Error> touch(std::string_view id, std::int64_t expires_unix) override {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (const auto it = m_sessions.find(id); it != m_sessions.end()) {
                it->second.expires_unix = expires_unix;
            }
        }
        co_return Error{};
    }

    [[nodiscard]] std::size_t size() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_sessions.size();
    }

  private:
    void evict_expired() {
        const std::int64_t now = now_unix();
        for (auto it = m_sessions.begin(); it != m_sessions.end();) {
            if (it->second.expires_unix != 0 && it->second.expires_unix <= now) {
                it = m_sessions.erase(it);
            } else {
                ++it;
            }
        }
    }

    mutable std::mutex m_mutex;
    std::unordered_map<std::string, SessionData, StringHash, std::equal_to<>> m_sessions;
    std::size_t m_max_sessions{100000};
};

struct SessionConfig {
    std::string cookie_name{"sid"};
    std::string path{"/"};
    std::string same_site{"Lax"};
    bool secure{true};    // set false for plaintext development only
    bool http_only{true}; // the session id is never read by JavaScript
    bool rolling{true};   // refresh the cookie Max-Age on each request
    std::chrono::seconds max_age{86400};
};

namespace detail {

// RFC 6265 §4.1.1 cookie-octet. Quoting is not an escape, so anything outside
// this set (SP, DQUOTE, comma, semicolon, control bytes) is refused rather than
// emitted into a field an intermediary could split.
inline bool valid_cookie_value(std::string_view value) noexcept {
    for (const unsigned char c : value) {
        const bool ok = c == 0x21 || (c >= 0x23 && c <= 0x2B) || (c >= 0x2D && c <= 0x3A) || (c >= 0x3C && c <= 0x5B) ||
                        (c >= 0x5D && c <= 0x7E);
        if (!ok) {
            return false;
        }
    }
    return true;
}

// A Path allows SP; a Domain/host does not. Both exclude ';', ',' and control
// bytes, which would inject another cookie attribute.
inline bool valid_cookie_attribute(std::string_view value, bool allow_space) noexcept {
    for (const unsigned char c : value) {
        if (c < 0x20 || c == 0x7F || c == ';' || c == ',') {
            return false;
        }
        if (!allow_space && c == ' ') {
            return false;
        }
    }
    return true;
}

// Serializes a Set-Cookie field value, or nullopt when an attribute would let
// the value inject a second attribute. Callers skip the header on nullopt:
// failing closed beats emitting a split cookie.
inline std::optional<std::string> format_cookie(std::string_view name, std::string_view value,
                                                std::chrono::seconds max_age, std::string_view path, bool secure,
                                                bool http_only, std::string_view same_site) {
    if (!is_http_token(name) || !valid_cookie_value(value) || !valid_cookie_attribute(path, true) ||
        (!same_site.empty() && !is_http_token(same_site))) {
        return std::nullopt;
    }
    std::string field_value{name};
    field_value.push_back('=');
    field_value.append(value);
    if (!path.empty()) {
        field_value += "; Path=";
        field_value.append(path);
    }
    // Match gorilla/sessions' NewCookie and Go's Cookie.String order: Expires
    // before Max-Age, then HttpOnly/Secure. A negative Max-Age deletes the
    // cookie and also gets the epoch Expires.
    if (max_age.count() < 0) {
        field_value += "; Expires=";
        field_value += http_date(1);
        field_value += "; Max-Age=0";
    } else if (max_age.count() > 0) {
        field_value += "; Expires=";
        field_value += http_date(now_unix() + max_age.count());
        field_value += "; Max-Age=";
        field_value += std::to_string(max_age.count());
    }
    if (http_only) {
        field_value += "; HttpOnly";
    }
    if (secure) {
        field_value += "; Secure";
    }
    if (!same_site.empty()) {
        field_value += "; SameSite=";
        field_value.append(same_site);
    }
    return field_value;
}

} // namespace detail

// The handle a handler/middleware receives for the current request. It owns the
// loaded values and the dirty flag; the middleware persists it after next().
// The Set-Cookie callback writes through to the live Response, so it is only
// valid while the request is being served.
class Session {
  public:
    Session(std::string id, SessionData data, std::function<void(std::string_view)> set_cookie)
        : m_id(std::move(id)), m_data(std::move(data)), m_set_cookie(std::move(set_cookie)) {}

    [[nodiscard]] std::string_view id() const noexcept { return m_id; }
    [[nodiscard]] bool contains(std::string_view key) const { return m_data.values.find(key) != m_data.values.end(); }

    [[nodiscard]] std::optional<std::string_view> get(std::string_view key) const {
        const auto it = m_data.values.find(key);
        if (it == m_data.values.end()) {
            return std::nullopt;
        }
        return std::string_view{it->second};
    }

    void set(std::string key, std::string value) {
        m_data.values[std::move(key)] = std::move(value);
        m_dirty = true;
    }

    void erase(std::string_view key) {
        if (const auto it = m_data.values.find(key); it != m_data.values.end()) {
            m_data.values.erase(it);
            m_dirty = true;
        }
    }

    void clear() {
        if (!m_data.values.empty()) {
            m_data.values.clear();
            m_dirty = true;
        }
    }

    // Rotate the opaque id (call after a successful login) and write the new
    // cookie immediately. Must be called before the response head is sent.
    void regenerate_id() {
        m_id = random_token();
        m_dirty = true;
        if (m_set_cookie) {
            m_set_cookie(m_id);
        }
    }

    [[nodiscard]] bool dirty() const noexcept { return m_dirty; }
    void clear_dirty() noexcept { m_dirty = false; }
    [[nodiscard]] const SessionData &data() const noexcept { return m_data; }

  private:
    std::string m_id;
    SessionData m_data;
    bool m_dirty{false};
    std::function<void(std::string_view)> m_set_cookie;
};

namespace detail {

// Persists a session at the point the response head is about to go out, not
// after the response. A client that immediately follows up would otherwise be
// able to load an entry that has not been written yet (gorilla/sessions saves
// from inside the handler for the same reason).
class SessionCommit {
  public:
    SessionCommit(std::shared_ptr<SessionStore> store, std::shared_ptr<Session> session, std::string persisted_id,
                  std::int64_t expires)
        : m_store(std::move(store)), m_session(std::move(session)), m_persisted_id(std::move(persisted_id)),
          m_expires(expires) {}

    capy::task<void> commit() {
        if (!m_session->dirty()) {
            co_return;
        }
        const std::string current{m_session->id()};
        if (!m_persisted_id.empty() && current != m_persisted_id) {
            if (auto ec = co_await m_store->destroy(m_persisted_id)) {
                SIMPLE_HTTP_ERROR_LOG("session: destroy failed: {}", ec.message());
            }
        }
        SessionData out = m_session->data();
        out.expires_unix = m_expires;
        if (auto ec = co_await m_store->save(current, std::move(out))) {
            SIMPLE_HTTP_ERROR_LOG("session: save failed: {}", ec.message());
        }
        m_persisted_id = current;
        m_session->clear_dirty();
        m_committed = true;
        co_return;
    }

    [[nodiscard]] bool committed() const noexcept { return m_committed; }

  private:
    std::shared_ptr<SessionStore> m_store;
    std::shared_ptr<Session> m_session;
    std::string m_persisted_id;
    std::int64_t m_expires;
    bool m_committed{false};
};

// ResponseSink decorator that flushes pending session changes immediately
// before the head is handed to the engine. The head is the point of no return:
// everything the handler set before send()/begin() is durable by the time the
// client can see the response.
class SessionSink final : public ResponseSink {
  public:
    SessionSink(ResponseSink &inner, SessionCommit &commit) : m_inner(inner), m_commit(commit) {}

    capy::task<Error> send_head(int status, Headers headers, std::optional<std::size_t> content_length,
                                bool bodyless) override {
        co_return co_await send_head(status, std::move(headers), content_length, bodyless, Headers{});
    }

    capy::task<Error> send_head(int status, Headers headers, std::optional<std::size_t> content_length, bool bodyless,
                                const Headers &trailers) override {
        co_await m_commit.commit();
        co_return co_await m_inner.send_head(status, std::move(headers), content_length, bodyless, trailers);
    }

    capy::task<Error> send_head_and_body(int status, Headers headers, std::optional<std::size_t> content_length,
                                         bool bodyless, const Headers &trailers, std::string body) override {
        co_await m_commit.commit();
        co_return co_await m_inner.send_head_and_body(status, std::move(headers), content_length, bodyless, trailers,
                                                      std::move(body));
    }

    capy::task<Error> write_body(std::string_view data) override { co_return co_await m_inner.write_body(data); }
    capy::task<Error> finish_body(std::string_view last) override { co_return co_await m_inner.finish_body(last); }
    capy::task<Error> finish_body(std::string_view last, Headers trailers) override {
        co_return co_await m_inner.finish_body(last, std::move(trailers));
    }

    [[nodiscard]] bool supports_trailers() const noexcept override { return m_inner.supports_trailers(); }
    [[nodiscard]] bool head_request() const noexcept override { return m_inner.head_request(); }
    [[nodiscard]] bool keep_alive() const noexcept override { return m_inner.keep_alive(); }
    void close_after() noexcept override { m_inner.close_after(); }
    [[nodiscard]] UpgradeCapability *upgrade_capability() noexcept override { return m_inner.upgrade_capability(); }
    Error set_read_deadline(Deadline deadline) override { return m_inner.set_read_deadline(deadline); }
    Error set_write_deadline(Deadline deadline) override { return m_inner.set_write_deadline(deadline); }

  private:
    ResponseSink &m_inner;
    SessionCommit &m_commit;
};

} // namespace detail

// The current request's session, or nullptr when the middleware is not mounted.
inline Session *session(Request &req) {
    auto state = req.get_request_state<Session>();
    return state ? state.get() : nullptr;
}
inline const Session *session(const Request &req) {
    auto state = req.get_request_state<Session>();
    return state ? state.get() : nullptr;
}

namespace middleware {

// Loads/creates a session, publishes it on the request, and persists changes
// after the chain. The cookie is set before next() so it rides on the response
// head; data is saved afterwards. A store error is ignored: the head may
// already have gone out, so a failed save cannot become a 500.
inline Middleware session(std::shared_ptr<SessionStore> store, SessionConfig config = {}) {
    return [store = std::move(store), config = std::move(config)](Request &req, Response &res,
                                                                  Next next) -> capy::task<void> {
        if (!store) {
            co_await next();
            co_return;
        }

        // Resolve the cookie view before awaiting the store: the request (and
        // its header storage) is ours for the whole middleware.
        const auto cookie = req.cookie(config.cookie_name);

        std::string id;
        SessionData data;
        if (cookie && !cookie->empty()) {
            auto [ec, loaded] = co_await store->load(*cookie);
            // Stores are not required to enforce expiry; do it here as well.
            if (!ec && loaded && (loaded->expires_unix == 0 || loaded->expires_unix > now_unix())) {
                id.assign(*cookie);
                data = std::move(*loaded);
            }
            // An unknown id or a store failure starts a fresh session below.
        }
        const bool fresh = id.empty();
        if (fresh) {
            id = random_token();
        }
        const bool loaded_existing = !fresh;
        const std::int64_t expires = config.max_age.count() > 0 ? now_unix() + config.max_age.count() : 0;

        auto set_cookie = [&res, &config](std::string_view value) {
            if (auto field_value =
                    simple_http::detail::format_cookie(config.cookie_name, value, config.max_age, config.path,
                                                       config.secure, config.http_only, config.same_site)) {
                res.header(std::string{field::set_cookie}, std::move(*field_value));
            }
        };

        auto current = std::make_shared<Session>(std::move(id), std::move(data), set_cookie);
        req.set_request_state(current);
        if (fresh || config.rolling) {
            set_cookie(current->id());
        }

        // Persist when the head is about to go out, not after the response: a
        // client that immediately follows up must find the entry. A rotated id
        // destroys the id that was actually stored; a fresh session has none.
        simple_http::detail::SessionCommit commit{
            store, current, loaded_existing ? std::string{current->id()} : std::string{}, expires};
        {
            simple_http::detail::SessionSink sink{res.sink(), commit};
            res.set_sink(sink);
            struct Restore {
                Response &res;
                ~Restore() { res.reset_sink(); }
            } restore{res};
            co_await next();
        }
        // Covers a handler that never sent, or changed the session after the
        // head. A session committed at head time is clean, so this is a no-op.
        co_await commit.commit();
        if (!commit.committed() && config.rolling && loaded_existing) {
            // `rolling` refreshes only the expiry; the payload is unchanged.
            if (auto ec = co_await store->touch(current->id(), expires)) {
                SIMPLE_HTTP_ERROR_LOG("session: touch failed: {}", ec.message());
            }
        }
    };
}

} // namespace middleware
} // namespace simple_http

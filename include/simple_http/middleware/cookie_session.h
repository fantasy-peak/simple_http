#pragma once

// Stateless encrypted cookie sessions (gorilla/sessions CookieStore / Gin
// cookie store shape). The whole session payload travels in the cookie,
// authenticated and encrypted with AES-256-GCM; no server-side store is
// needed and any worker can serve any request.
//
//     router.use(simple_http::middleware::cookie_session(CookieSessionConfig{
//         .cookie = SessionConfig{.cookie_name = "__Host-sid", .secure = true},
//         .keys = {load_key_bytes("session.key")}, // 32 bytes
//     }));
//
// The request handle is the same Session type as the server-side session
// middleware (session(req), get/set/erase/clear/flash/destroy/regenerate_id).
// The first key encrypts new cookies; every key is tried when decrypting so
// keys can be rotated while old cookies remain valid. Keep old keys until the
// cookie max_age has elapsed.
//
// The cookie carries the data itself, so keep sessions small (browsers cap a
// cookie around 4 KiB) and never store secrets you would not put in a cookie.

#include <chrono>
#include <cstdint>
#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <openssl/evp.h>
#include <openssl/rand.h>

#include "simple_http/core/async_types.h"
#include "simple_http/core/base64.h"
#include "simple_http/core/http_date.h"
#include "simple_http/core/http_field.h"
#include "simple_http/core/http_status.h"
#include "simple_http/core/openssl_init.h"
#include "simple_http/core/types.h"
#include "simple_http/http/handler_types.h"
#include "simple_http/http/request.h"
#include "simple_http/http/response.h"
#include "simple_http/middleware/session.h"

namespace simple_http {

struct CookieSessionConfig {
    SessionConfig cookie{};
    // 32-byte AES-256-GCM keys. First encrypts, all decrypt (rotation).
    std::vector<std::string> keys;
    // Do not issue a cookie for an untouched fresh session.
    bool skip_empty{false};
};

namespace detail {

inline constexpr std::string_view kCookieSessionAad = "simple_http.cookie_session.v1";
inline constexpr std::size_t kCookieSessionKeyBytes = 32;
inline constexpr std::size_t kCookieSessionNonceBytes = 12;
inline constexpr std::size_t kCookieSessionTagBytes = 16;

inline void append_u32(std::string &out, std::uint32_t value) {
    for (int shift = 24; shift >= 0; shift -= 8) {
        out.push_back(static_cast<char>((value >> shift) & 0xFF));
    }
}

inline void append_u64(std::string &out, std::uint64_t value) {
    for (int shift = 56; shift >= 0; shift -= 8) {
        out.push_back(static_cast<char>((value >> shift) & 0xFF));
    }
}

inline bool read_u32(std::string_view data, std::size_t &pos, std::uint32_t &out) {
    if (data.size() - pos < 4) {
        return false;
    }
    std::uint32_t value = 0;
    for (int i = 0; i < 4; ++i) {
        value = (value << 8) | static_cast<unsigned char>(data[pos + static_cast<std::size_t>(i)]);
    }
    pos += 4;
    out = value;
    return true;
}

inline bool read_u64(std::string_view data, std::size_t &pos, std::uint64_t &out) {
    if (data.size() - pos < 8) {
        return false;
    }
    std::uint64_t value = 0;
    for (int i = 0; i < 8; ++i) {
        value = (value << 8) | static_cast<unsigned char>(data[pos + static_cast<std::size_t>(i)]);
    }
    pos += 8;
    out = value;
    return true;
}

inline void append_bytes(std::string &out, std::string_view value) {
    append_u32(out, static_cast<std::uint32_t>(value.size()));
    out.append(value);
}

inline bool read_bytes(std::string_view data, std::size_t &pos, std::string &out) {
    std::uint32_t length = 0;
    if (!read_u32(data, pos, length) || data.size() - pos < length) {
        return false;
    }
    out.assign(data.data() + pos, length);
    pos += length;
    return true;
}

inline std::string encode_cookie_session_plain(std::string_view id, const SessionData &data, std::int64_t expires) {
    std::string out;
    out.push_back('\x01'); // format version
    append_bytes(out, id);
    append_u64(out, static_cast<std::uint64_t>(expires));
    append_u32(out, static_cast<std::uint32_t>(data.values.size()));
    for (const auto &[key, value] : data.values) {
        append_bytes(out, key);
        append_bytes(out, value);
    }
    return out;
}

inline bool decode_cookie_session_plain(std::string_view plain, std::string &id, SessionData &data,
                                        std::int64_t &expires) {
    if (plain.empty() || static_cast<unsigned char>(plain.front()) != 0x01) {
        return false;
    }
    std::size_t pos = 1;
    if (!read_bytes(plain, pos, id)) {
        return false;
    }
    std::uint64_t expires_u = 0;
    if (!read_u64(plain, pos, expires_u)) {
        return false;
    }
    expires = static_cast<std::int64_t>(expires_u);
    std::uint32_t count = 0;
    if (!read_u32(plain, pos, count)) {
        return false;
    }
    SessionData out;
    for (std::uint32_t i = 0; i < count; ++i) {
        std::string key;
        std::string value;
        if (!read_bytes(plain, pos, key) || !read_bytes(plain, pos, value)) {
            return false;
        }
        out.values.emplace(std::move(key), std::move(value));
    }
    if (pos != plain.size()) {
        return false;
    }
    data = std::move(out);
    return true;
}

struct GcmEncryptResult {
    bool ok{false};
    std::string nonce;
    std::string ciphertext;
    std::string tag;
};

inline GcmEncryptResult gcm_encrypt(std::string_view key, std::string_view plaintext) {
    GcmEncryptResult out;
    if (key.size() != kCookieSessionKeyBytes) {
        return out;
    }
    simple_http::detail::ensure_openssl_initialized();
    out.nonce.assign(kCookieSessionNonceBytes, '\0');
    if (RAND_bytes(reinterpret_cast<unsigned char *>(out.nonce.data()), static_cast<int>(out.nonce.size())) != 1) {
        return out;
    }
    EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new();
    if (!ctx) {
        return out;
    }
    out.ciphertext.assign(plaintext.size() + 16, '\0');
    int length = 0;
    int total = 0;
    bool ok =
        EVP_EncryptInit_ex(ctx, EVP_aes_256_gcm(), nullptr, nullptr, nullptr) == 1 &&
        EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_IVLEN, static_cast<int>(kCookieSessionNonceBytes), nullptr) == 1 &&
        EVP_EncryptInit_ex(ctx, nullptr, nullptr, reinterpret_cast<const unsigned char *>(key.data()),
                           reinterpret_cast<const unsigned char *>(out.nonce.data())) == 1 &&
        EVP_EncryptUpdate(ctx, nullptr, &length, reinterpret_cast<const unsigned char *>(kCookieSessionAad.data()),
                          static_cast<int>(kCookieSessionAad.size())) == 1 &&
        EVP_EncryptUpdate(ctx, reinterpret_cast<unsigned char *>(out.ciphertext.data()), &length,
                          reinterpret_cast<const unsigned char *>(plaintext.data()),
                          static_cast<int>(plaintext.size())) == 1;
    total = ok ? length : 0;
    if (ok) {
        ok = EVP_EncryptFinal_ex(ctx, reinterpret_cast<unsigned char *>(out.ciphertext.data()) + total, &length) == 1;
        total += length;
    }
    out.tag.assign(kCookieSessionTagBytes, '\0');
    if (ok) {
        ok = EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_GET_TAG, static_cast<int>(kCookieSessionTagBytes), out.tag.data()) ==
             1;
    }
    EVP_CIPHER_CTX_free(ctx);
    if (!ok) {
        return {};
    }
    out.ciphertext.resize(static_cast<std::size_t>(total));
    out.ok = true;
    return out;
}

inline bool gcm_decrypt(std::string_view key, std::string_view nonce, std::string_view ciphertext, std::string_view tag,
                        std::string &plaintext) {
    if (key.size() != kCookieSessionKeyBytes || nonce.size() != kCookieSessionNonceBytes ||
        tag.size() != kCookieSessionTagBytes) {
        return false;
    }
    simple_http::detail::ensure_openssl_initialized();
    EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new();
    if (!ctx) {
        return false;
    }
    std::string out(ciphertext.size() + 16, '\0');
    int length = 0;
    int total = 0;
    bool ok =
        EVP_DecryptInit_ex(ctx, EVP_aes_256_gcm(), nullptr, nullptr, nullptr) == 1 &&
        EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_IVLEN, static_cast<int>(kCookieSessionNonceBytes), nullptr) == 1 &&
        EVP_DecryptInit_ex(ctx, nullptr, nullptr, reinterpret_cast<const unsigned char *>(key.data()),
                           reinterpret_cast<const unsigned char *>(nonce.data())) == 1 &&
        EVP_DecryptUpdate(ctx, nullptr, &length, reinterpret_cast<const unsigned char *>(kCookieSessionAad.data()),
                          static_cast<int>(kCookieSessionAad.size())) == 1 &&
        EVP_DecryptUpdate(ctx, reinterpret_cast<unsigned char *>(out.data()), &length,
                          reinterpret_cast<const unsigned char *>(ciphertext.data()),
                          static_cast<int>(ciphertext.size())) == 1;
    total = ok ? length : 0;
    if (ok) {
        std::string mutable_tag{tag};
        ok = EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_TAG, static_cast<int>(kCookieSessionTagBytes),
                                 mutable_tag.data()) == 1;
    }
    if (ok) {
        ok = EVP_DecryptFinal_ex(ctx, reinterpret_cast<unsigned char *>(out.data()) + total, &length) == 1;
        total += length;
    }
    EVP_CIPHER_CTX_free(ctx);
    if (!ok) {
        return false;
    }
    out.resize(static_cast<std::size_t>(total));
    plaintext = std::move(out);
    return true;
}

inline bool seal_cookie_session(std::string_view key, std::string_view id, const SessionData &data,
                                std::int64_t expires, std::string &value) {
    const std::string plain = encode_cookie_session_plain(id, data, expires);
    const GcmEncryptResult encrypted = gcm_encrypt(key, plain);
    if (!encrypted.ok) {
        return false;
    }
    std::string raw;
    raw.reserve(encrypted.nonce.size() + encrypted.ciphertext.size() + encrypted.tag.size());
    raw += encrypted.nonce;
    raw += encrypted.ciphertext;
    raw += encrypted.tag;
    value = base64_url_encode(raw);
    return true;
}

inline bool open_cookie_session(const std::vector<std::string> &keys, std::string_view value, std::string &id,
                                SessionData &data, std::int64_t &expires) {
    const auto raw = base64_url_decode_strict(value);
    if (!raw || raw->size() < kCookieSessionNonceBytes + kCookieSessionTagBytes) {
        return false;
    }
    const std::string_view view{*raw};
    const std::string_view nonce = view.substr(0, kCookieSessionNonceBytes);
    const std::string_view ciphertext =
        view.substr(kCookieSessionNonceBytes, view.size() - kCookieSessionNonceBytes - kCookieSessionTagBytes);
    const std::string_view tag = view.substr(view.size() - kCookieSessionTagBytes);
    for (const auto &key : keys) {
        std::string plain;
        if (!gcm_decrypt(key, nonce, ciphertext, tag, plain)) {
            continue;
        }
        if (decode_cookie_session_plain(plain, id, data, expires)) {
            return true;
        }
    }
    return false;
}

// ResponseSink decorator that flushes cookie-session changes immediately before
// the response head is written. The cookie must be added to the Headers object
// being sent (Response's own headers have already been moved into the sink call).
class CookieSessionSink final : public ForwardingSink {
  public:
    using ForwardingSink::finish_body;
    using ForwardingSink::send_head;

    CookieSessionSink(ResponseSink &inner, std::function<void(Headers &)> flush)
        : ForwardingSink(inner), m_flush(std::move(flush)) {}

    capy::task<Error> send_head(int status, Headers headers, std::optional<std::size_t> content_length,
                                bool bodyless) override {
        co_return co_await send_head(status, std::move(headers), content_length, bodyless, Headers{});
    }

    capy::task<Error> send_head(int status, Headers headers, std::optional<std::size_t> content_length, bool bodyless,
                                const Headers &trailers) override {
        if (!m_flushed) {
            m_flushed = true;
            m_flush(headers);
        }
        co_return co_await m_inner.send_head(status, std::move(headers), content_length, bodyless, trailers);
    }

    capy::task<Error> send_head_and_body(int status, Headers headers, std::optional<std::size_t> content_length,
                                         bool bodyless, const Headers &trailers, std::string body) override {
        if (!m_flushed) {
            m_flushed = true;
            m_flush(headers);
        }
        co_return co_await m_inner.send_head_and_body(status, std::move(headers), content_length, bodyless, trailers,
                                                      std::move(body));
    }

    [[nodiscard]] bool finish_body_needed() const noexcept override { return m_inner.finish_body_needed(); }

  private:
    std::function<void(Headers &)> m_flush;
    bool m_flushed{false};
};

} // namespace detail

namespace middleware {

inline Middleware cookie_session(CookieSessionConfig config) {
    if (config.keys.empty()) {
        throw std::invalid_argument("cookie_session requires at least one key");
    }
    for (const auto &key : config.keys) {
        if (key.size() != simple_http::detail::kCookieSessionKeyBytes) {
            throw std::invalid_argument("cookie_session keys must be 32 bytes (AES-256-GCM)");
        }
    }
    auto keys = std::move(config.keys);
    const SessionConfig cookie = config.cookie;
    const bool skip_empty = config.skip_empty;

    return [keys = std::move(keys), cookie, skip_empty](Request &req, Response &res, Next next) -> capy::task<void> {
        const auto raw_cookie = req.cookie(cookie.cookie_name);
        std::string id;
        SessionData data;
        std::int64_t loaded_expires = 0;
        bool loaded = false;
        if (raw_cookie && !raw_cookie->empty()) {
            if (simple_http::detail::open_cookie_session(keys, *raw_cookie, id, data, loaded_expires) &&
                (loaded_expires == 0 || loaded_expires > now_unix())) {
                loaded = true;
            }
        }
        const bool fresh = !loaded;
        if (fresh) {
            id = random_token();
            data = SessionData{};
        }
        const std::int64_t now = now_unix();
        const std::int64_t max_age = cookie.max_age.count();
        constexpr std::int64_t kMaxUnix = std::numeric_limits<std::int64_t>::max();
        const std::int64_t expires =
            max_age > 0 ? (max_age > kMaxUnix - now ? kMaxUnix : now + max_age) : std::int64_t{0};

        std::shared_ptr<Session> current;
        auto set_cookie = [](std::string_view) {};
        auto clear_cookie = []() {};
        current = std::make_shared<Session>(id, std::move(data), set_cookie, fresh, clear_cookie);
        struct CallbackDetach {
            std::shared_ptr<Session> session;
            ~CallbackDetach() {
                if (session) {
                    session->detach();
                }
            }
        } callback_detach{current};
        req.set_request_state(current);

        auto cookie_header = [&]() -> std::optional<std::string> {
            if (current->destroyed()) {
                return simple_http::detail::format_cookie(cookie.cookie_name, {}, std::chrono::seconds{-1}, cookie.path,
                                                          cookie.secure, cookie.http_only, cookie.same_site,
                                                          cookie.domain);
            }
            const bool should_write = current->dirty() || (fresh ? !skip_empty : cookie.rolling);
            if (!should_write) {
                return std::nullopt;
            }
            std::string sealed;
            if (!simple_http::detail::seal_cookie_session(keys.front(), current->id(), current->data(), expires,
                                                          sealed)) {
                return std::nullopt;
            }
            return simple_http::detail::format_cookie(cookie.cookie_name, sealed, cookie.max_age, cookie.path,
                                                      cookie.secure, cookie.http_only, cookie.same_site, cookie.domain);
        };
        bool flushed_at_head = false;
        auto flush = [&](Headers &headers) {
            flushed_at_head = true;
            if (auto field_value = cookie_header()) {
                headers.add(field::set_cookie, std::move(*field_value));
            }
        };

        {
            ResponseSink &previous_sink = res.sink();
            simple_http::detail::CookieSessionSink sink{previous_sink, flush};
            res.set_sink(sink);
            struct Restore {
                Response &res;
                ResponseSink &previous;
                ~Restore() { res.set_sink(previous); }
            } restore{res, previous_sink};
            co_await next();
        }
        // A handler that never sent (Router synthesizes a 500) or an outer
        // middleware that sends after next() returns still gets the session
        // cookie, matching the server-side session middleware's post-chain
        // commit.
        if (!flushed_at_head && !res.started()) {
            if (auto field_value = cookie_header()) {
                res.header(std::string{field::set_cookie}, std::move(*field_value));
            }
        }
    };
}

} // namespace middleware
} // namespace simple_http

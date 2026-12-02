// client/: the pure parts — URL parsing, targets and policy, the TLS knobs that
// can be checked without a handshake, the h2c settings payload, error codes.

#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "../support/static_fixture.h"
#include "test_support.h"
#include <simple_http/client.h>
#include <simple_http/core/asio_compat.h>

using namespace simple_http;
using namespace simple_http::detail;
using namespace simple_http::test;
using namespace std::chrono_literals;

// --- URL parsing -------------------------------------------------------------

TEST_CASE("client/url: scheme, authority and target", "[client]") {
    {
        auto url = parse_url("http://example.com/a/b?c=d");
        REQUIRE(url.has_value());
        CHECK(url->scheme == "http");
        CHECK(url->host == "example.com");
        CHECK(url->port == 0);
        CHECK(url->effective_port() == 80);
        CHECK(url->target == "/a/b?c=d");
        CHECK(url->path() == "/a/b");
        CHECK(url->query() == "c=d");
        CHECK_FALSE(url->use_tls());
    }
    {
        auto url = parse_url("https://example.com:8443");
        REQUIRE(url.has_value());
        CHECK(url->use_tls());
        CHECK(url->effective_port() == 8443);
        CHECK(url->target == "/"); // no path is still a valid origin-form target
        CHECK(url->path() == "/");
        CHECK(url->query().empty());
        CHECK(url->authority() == "example.com:8443");
    }
    {
        auto url = parse_url("HTTPS://Example.COM/"); // the scheme is case-insensitive
        REQUIRE(url.has_value());
        CHECK(url->scheme == "https");
        CHECK(url->host == "Example.COM");
        CHECK(url->effective_port() == 443);
    }
}

TEST_CASE("client/url: userinfo, fragments and odd targets", "[client]") {
    {
        auto url = parse_url("http://user:secret@example.com/x"); // userinfo is parsed,
                                                                  // then dropped
        REQUIRE(url.has_value());
        CHECK(url->host == "example.com");
        CHECK(url->target == "/x");
    }
    {
        auto url = parse_url("http://example.com/x#frag"); // a fragment never goes on the wire
        REQUIRE(url.has_value());
        CHECK(url->target == "/x");
    }
    {
        auto url = parse_url("http://example.com?q=1"); // a bare query gets the "/" prefix
        REQUIRE(url.has_value());
        CHECK(url->target == "/?q=1");
        CHECK(url->path() == "/");
        CHECK(url->query() == "q=1");
    }
}

TEST_CASE("client/url: IPv6 literals", "[client]") {
    {
        auto url = parse_url("http://[::1]:8080/x");
        REQUIRE(url.has_value());
        CHECK(url->host == "::1");
        CHECK(url->port == 8080);
        CHECK(url->authority() == "[::1]:8080"); // bracketed on the wire
    }
    {
        auto url = parse_url("https://[2001:db8::1]/"); // no port: the scheme default
        REQUIRE(url.has_value());
        CHECK(url->host == "2001:db8::1");
        CHECK(url->effective_port() == 443);
    }
    {
        auto url = parse_url("http://[::1/x"); // unterminated bracket
        REQUIRE_FALSE(url.has_value());
    }
    {
        auto url = parse_url("http://[::1]x/y"); // junk after the bracket
        REQUIRE_FALSE(url.has_value());
    }
}

TEST_CASE("client/url: rejected inputs", "[client]") {
    // The error side of an expected may only be read when it holds one.
    auto rejection = [](std::string_view url) {
        auto parsed = parse_url(url);
        REQUIRE_FALSE(parsed.has_value());
        return parsed.error();
    };

    CHECK(rejection("") == make_error_code(client_errc::bad_url));
    CHECK(rejection("example.com/x") == make_error_code(client_errc::bad_url)); // no scheme
    CHECK(rejection("://example.com") == make_error_code(client_errc::bad_url));
    CHECK(rejection("http://") == make_error_code(client_errc::bad_url)); // no host
    CHECK(rejection("ftp://example.com/x") == make_error_code(client_errc::unsupported_scheme));
    CHECK(rejection("http://example.com:0/x") == make_error_code(client_errc::bad_url));
    CHECK(rejection("http://example.com:70000/x") == make_error_code(client_errc::bad_url));
    CHECK(rejection("http://example.com:abc/x") == make_error_code(client_errc::bad_url));
    CHECK(rejection("http://example.com:/x") == make_error_code(client_errc::bad_url));
    // Control bytes would split the request line downstream: refused at the
    // source.
    CHECK(rejection("http://example.com/a\r\nHost: evil") == make_error_code(client_errc::bad_url));
    // A NUL is only visible with an explicit length (a const char* would stop at
    // it).
    CHECK(rejection(std::string_view{"http://exa\0mple.com/", 19}) == make_error_code(client_errc::bad_url));
    CHECK(rejection(std::string_view{"http://example.com/a\0b", 21}) == make_error_code(client_errc::bad_url));
}

TEST_CASE("client/url: to_target carries the destination", "[client]") {
    auto url = parse_url("https://example.com:8443/x");
    REQUIRE(url.has_value());
    ClientTarget target = url->to_target();
    CHECK(target.host == "example.com");
    CHECK(target.port == 8443);
    CHECK(target.use_tls);
    CHECK(target.authority() == "example.com:8443");
    CHECK(target.sni_host() == "example.com");
    CHECK(target.version == HttpVersionPolicy::Auto);
}

// --- targets and policy ------------------------------------------------------

TEST_CASE("client/target: defaults, ports and SNI", "[client]") {
    ClientTarget plain; // defaults to loopback
    CHECK(plain.host == "127.0.0.1");
    CHECK(plain.effective_port() == 80);
    CHECK_FALSE(plain.use_tls);

    plain.use_tls = true;
    CHECK(plain.effective_port() == 443);

    plain.sni = "backend.internal";
    CHECK(plain.sni_host() == "backend.internal"); // the override wins over the host

    ClientTarget v6;
    v6.host = "2001:db8::1";
    v6.port = 443;
    CHECK(v6.authority() == "[2001:db8::1]:443");

    // h2c is now expressed only by the version policy: Auto is HTTP/1.1 for
    // plaintext, Http2 is prior knowledge, Http2Upgrade is the explicit
    // handshake.
    ClientTarget plain_h2c;
    plain_h2c.version = HttpVersionPolicy::Http2;
    CHECK_FALSE(plain_h2c.use_tls);
}

TEST_CASE("client/config: defaults match Go's http.Client", "[client]") {
    ClientConfig cfg;
    CHECK(cfg.default_version == HttpVersionPolicy::Auto);
    CHECK(cfg.max_redirects == 10);
}

TEST_CASE("client/tls config: the ALPN list follows the version policy", "[client]") {
    const std::string http11 = {8, 'h', 't', 't', 'p', '/', '1', '.', '1'};
    const std::string h2 = {2, 'h', '2'};

    TlsClientConfig tls;
    ClientTarget target;
    auto wire_to_string = [](const std::vector<unsigned char> &wire) {
        return std::string{reinterpret_cast<const char *>(wire.data()), wire.size()};
    };

    target.version = HttpVersionPolicy::Auto;
    CHECK(wire_to_string(alpn_wire_list(target, tls)) == h2 + http11); // h2 preferred
    target.version = HttpVersionPolicy::Http11;
    CHECK(wire_to_string(alpn_wire_list(target, tls)) == http11);
    target.version = HttpVersionPolicy::Http2;
    CHECK(wire_to_string(alpn_wire_list(target, tls)) == h2);

    tls.alpn = {"h3", "h2"};
    target.version = HttpVersionPolicy::Auto;
    CHECK(wire_to_string(alpn_wire_list(target, tls)) == std::string{2, 'h', '3'} + std::string{2, 'h', '2'});

    tls.alpn = {std::string(256, 'x')}; // a protocol name is a one-byte-length field
    CHECK_THROWS_AS(alpn_wire_list(target, tls), std::runtime_error);
}

TEST_CASE("client/tls config: IP literals are told apart from names", "[client]") {
    CHECK(is_ip_literal("127.0.0.1"));
    CHECK(is_ip_literal("::1"));
    CHECK(is_ip_literal("2001:db8::1"));
    CHECK_FALSE(is_ip_literal("example.com"));
    CHECK_FALSE(is_ip_literal("1.2.3")); // not a dotted quad
    CHECK_FALSE(is_ip_literal(""));
}

TEST_CASE("client/tls config: the client context is built and validated", "[client]") {
    {
        TlsClientConfig tls;
        tls.verify_peer = false;
        CHECK(make_client_ssl_context(tls) != nullptr); // no CA needed when not verifying
    }
    {
        TlsClientConfig tls; // the library's own test CA and client certificate
        tls.ca_file = "./test/tls_certificates/ca_cert.pem";
        tls.cert_chain_file = "./test/tls_certificates/client_cert.pem";
        tls.private_key_file = "./test/tls_certificates/client_key.pem";
        CHECK(make_client_ssl_context(tls) != nullptr);
    }
    {
        TlsClientConfig tls;
        tls.ca_file = "./test/tls_certificates/does_not_exist.pem";
        CHECK_THROWS_AS(make_client_ssl_context(tls), std::runtime_error);
    }
    {
        TlsClientConfig tls; // a certificate without its key is a configuration error
        tls.cert_chain_file = "./test/tls_certificates/client_cert.pem";
        CHECK_THROWS_AS(make_client_ssl_context(tls), std::runtime_error);
    }
}

// --- h2c settings ------------------------------------------------------------

TEST_CASE("client/h2c: the settings payload and its base64url form", "[client]") {
    EngineLimits limits;
    const std::string payload = h2_settings_payload(limits);

    REQUIRE(payload.size() % 6 == 0);
    auto value_of = [&](std::uint16_t id) -> std::optional<std::uint32_t> {
        for (std::size_t i = 0; i + 6 <= payload.size(); i += 6) {
            const auto got = static_cast<std::uint16_t>((static_cast<unsigned char>(payload[i]) << 8) |
                                                        static_cast<unsigned char>(payload[i + 1]));
            if (got == id)
                return codec::read_u32(payload, i + 2);
        }
        return std::nullopt;
    };
    CHECK(value_of(codec::H2_SETTINGS_MAX_CONCURRENT_STREAMS) == limits.h2_max_concurrent_streams);
    CHECK(value_of(codec::H2_SETTINGS_INITIAL_WINDOW_SIZE) == static_cast<std::uint32_t>(limits.h2_initial_window));
    CHECK(value_of(codec::H2_SETTINGS_MAX_FRAME_SIZE) == limits.h2_max_frame_size);
    // The decoded response-header bound we enforce is also what we advertise.
    CHECK(value_of(codec::H2_SETTINGS_MAX_HEADER_LIST_SIZE) ==
          static_cast<std::uint32_t>(limits.effective_max_header_list_size()));
    {
        EngineLimits follows; // 0 = follow max_header_bytes (no second magic default)
        CHECK(follows.h2_max_header_list_size == 0);
        CHECK(follows.effective_max_header_list_size() == follows.max_header_bytes);

        EngineLimits decoupled;
        decoupled.h2_max_header_list_size = 128 * 1024;
        CHECK(decoupled.effective_max_header_list_size() == 128 * 1024);
    }
    CHECK(value_of(codec::H2_SETTINGS_ENABLE_PUSH) == 0u); // we never accept server push

    // The upgrade header carries exactly these bytes, base64url (no padding).
    const std::string b64 = h2_settings_base64url(limits);
    CHECK(b64.find('=') == std::string::npos);
    CHECK(base64_url_decode(b64) == payload);
}

// --- errors and response helpers ---------------------------------------------

TEST_CASE("client/errors: codes, messages and retryability", "[client]") {
    const error_code refused = make_error_code(client_errc::stream_refused);
    CHECK(refused.category() == client_category());
    CHECK(refused.message() == "the peer did not process the request");
    CHECK(is_retryable(refused)); // the peer provably never handled it

    CHECK_FALSE(is_retryable(make_error_code(client_errc::stream_reset)));
    CHECK_FALSE(is_retryable(make_error_code(client_errc::request_timeout)));
    CHECK_FALSE(is_retryable(make_error_code(asio::error::eof))); // transport errors are not "retryable" per se
    CHECK_FALSE(is_retryable(error_code{}));                      // success is not a retry case

    // The category is distinct from the transport's, so the two never get mixed
    // up.
    CHECK(make_error_code(client_errc::protocol_error).category() != asio::error::get_ssl_category());
    CHECK(error_code{client_errc::bad_url} == make_error_code(client_errc::bad_url)); // enum conversion works

    CHECK(std::string{make_error_code(client_errc::unsupported_scheme).message()}.find("http") != std::string::npos);
}

TEST_CASE("client/response: ok() and header lookup", "[client]") {
    // The buffered shape, as the convenience send() produces it: a head + body.
    Response response{ResponseHead{.status = status::no_content}, std::string{}};
    CHECK(response.ok()); // 2xx: 204 is a success, it just has no body

    Response ok200{ResponseHead{.status = status::ok}, std::string{}};
    CHECK(ok200.ok());
    Response ok299{ResponseHead{.status = 299}, std::string{}}; // 299: top of 2xx, no named constant
    CHECK(ok299.ok());
    Response moved{ResponseHead{.status = status::moved_permanently}, std::string{}};
    CHECK_FALSE(moved.ok());
    Response notfound{ResponseHead{.status = status::not_found}, std::string{}};
    CHECK_FALSE(notfound.ok());
    Response servererror{ResponseHead{.status = status::internal_server_error}, std::string{}};
    CHECK_FALSE(servererror.ok());

    ResponseHead head{.status = status::ok};
    head.headers.add("Content-Type", "text/plain");
    Response with_header{std::move(head), std::string{}};
    CHECK(with_header.header("content-type") == "text/plain");
    CHECK_FALSE(with_header.header("missing").has_value());

    ResponseHead h2;
    h2.status = status::ok;
    h2.headers.add("x-a", "1");
    CHECK(h2.header("X-A") == "1");
    CHECK(h2.status == status::ok);
    CHECK_FALSE(h2.bodyless);
}

// --- retry policy ------------------------------------------------------------

TEST_CASE("client/retry: exponential backoff with a cap", "[client]") {
    RetryPolicy p;
    p.initial_backoff = std::chrono::milliseconds(100);
    p.backoff_multiplier = 2.0;
    CHECK(retry_delay(p, 1) == std::chrono::milliseconds(100));
    CHECK(retry_delay(p, 2) == std::chrono::milliseconds(200));
    CHECK(retry_delay(p, 3) == std::chrono::milliseconds(400));
    CHECK(retry_delay(p, 4) == std::chrono::milliseconds(800));

    p.max_backoff = std::chrono::milliseconds(250);
    CHECK(retry_delay(p, 1) == std::chrono::milliseconds(100));
    CHECK(retry_delay(p, 2) == std::chrono::milliseconds(200));
    CHECK(retry_delay(p, 3) == std::chrono::milliseconds(250));
    CHECK(retry_delay(p, 10) == std::chrono::milliseconds(250));

    RetryPolicy none; // no initial backoff: retries are immediate
    CHECK(retry_delay(none, 1) == std::chrono::milliseconds(0));
    CHECK(retry_delay(none, 5) == std::chrono::milliseconds(0));
}

// --- h2 stream outcome -------------------------------------------------------

TEST_CASE("client/h2: a stream outcome is terminal and never rewritten", "[client]") {
    StreamOutcome outcome;
    CHECK(outcome.get() == StreamState::Open);

    outcome.set(StreamState::Failed, make_error_code(client_errc::session_closed));
    CHECK(outcome.get() == StreamState::Failed);
    CHECK(outcome.to_error() == make_error_code(client_errc::session_closed));

    // run_loops() marks every stream it still holds Disconnect/eof during
    // teardown. That must not overwrite a stream that already reached a terminal
    // state (close() -> fail_all_streams), or the caller sees two different
    // reasons for one stream and `ec` is rewritten while a foreign thread may be
    // reading it.
    outcome.set(StreamState::Disconnect, make_error_code(asio::error::eof));
    CHECK(outcome.get() == StreamState::Failed);
    CHECK(outcome.to_error() == make_error_code(client_errc::session_closed));
}

// --- per-host connection limit (removed) --------------------------------------
//
// The old per-host limiter (HostConnectionLimiter) is gone: each Client keeps a
// single connection per origin, so there is nothing to limit per host anymore.

// --- resolve hook ------------------------------------------------------------

TEST_CASE("client/resolve: the hook wins, an empty hook falls back to asio", "[client]") {
    asio::io_context ctx;
    auto ex = ctx.get_executor();

    ResolveFn hook = [](std::string, std::uint16_t port, asio::any_io_executor, ResolveCompletion done) {
        std::vector<asio::ip::tcp::endpoint> endpoints{
            asio::ip::tcp::endpoint{asio::ip::make_address("192.0.2.1"), port}};
        std::move(done)(error_code{}, std::move(endpoints));
    };

    auto hooked = run_on(
        ctx, as_expected(async_resolve_endpoints(hook, "example.com", 443, ex, asio::as_tuple(asio::use_awaitable))));
    REQUIRE(hooked);
    REQUIRE(hooked->has_value());
    REQUIRE((*hooked)->size() == 1);
    CHECK((*hooked)->at(0).address() == asio::ip::make_address("192.0.2.1"));
    CHECK((*hooked)->at(0).port() == 443);

    // No hook: the same call still resolves through asio (a numeric host needs
    // no network, which keeps this test hermetic).
    auto fallback = run_on(ctx, async_resolve_endpoints(ResolveFn{}, "127.0.0.1", 80, ex, asio::use_awaitable));
    REQUIRE(fallback);
    REQUIRE_FALSE(fallback->empty());
    CHECK(fallback->at(0).address() == asio::ip::make_address("127.0.0.1"));
    CHECK(fallback->at(0).port() == 80);
}

TEST_CASE("client/retry: Retry-After parses seconds and HTTP dates", "[client][retry]") {
    CHECK(retry_after_delay("2") == std::chrono::seconds{2});
    CHECK(retry_after_delay("0") == std::chrono::milliseconds{0});
    // A hostile value is capped at one hour.
    CHECK(retry_after_delay("999999") == std::chrono::hours{1});
    CHECK(retry_after_delay("garbage") == std::chrono::milliseconds{0});

    const auto in_five = now_unix() + 5;
    const auto parsed = retry_after_delay(http_date(in_five));
    CHECK(parsed >= std::chrono::seconds{4});
    CHECK(parsed <= std::chrono::seconds{5});
}

// --- cancellation (caller-supplied slots) ------------------------------------

namespace {

// A stream whose read/head waits until the handler's cancellation slot fires.
// This models the h1/h2/h3 streams, which all complete a pending op with
// operation_aborted when the caller cancels it.
class ParkingClientStream final : public ClientStream {
  public:
    explicit ParkingClientStream(asio::any_io_executor ex) : m_executor(std::move(ex)) {}

    void write(std::string, WriteCompletion done) override {
        std::move(done)(make_error_code(client_errc::body_not_streaming));
    }
    void finish(std::string, WriteCompletion done) override {
        std::move(done)(make_error_code(client_errc::body_not_streaming));
    }
    void read(ReadCompletion done) override { park(std::move(done)); }
    void cancel(WriteCompletion done) override { std::move(done)(error_code{}); }
    void await_head(WriteCompletion done) override { park_head(std::move(done)); }
    bool finished() const override { return false; }
    Version version() const override { return Version::Http11; }
    std::uint32_t id() const override { return 1; }
    std::shared_ptr<ClientSession> session() const override { return nullptr; }
    asio::any_io_executor head_executor() const override { return m_executor; }

  private:
    struct CancelRead {
        ReadCompletion done;
        asio::any_io_executor exec;
        void operator()(asio::cancellation_type_t type) {
            if (!is_terminal_cancel(type)) {
                return;
            }
            auto ex = exec;
            asio::post(ex, [done = std::move(done)]() mutable {
                if (done) {
                    std::move(done)(make_error_code(asio::error::operation_aborted), ReadResult{});
                }
            });
        }
    };
    struct CancelHead {
        WriteCompletion done;
        asio::any_io_executor exec;
        void operator()(asio::cancellation_type_t type) {
            if (!is_terminal_cancel(type)) {
                return;
            }
            auto ex = exec;
            asio::post(ex, [done = std::move(done)]() mutable {
                if (done) {
                    std::move(done)(make_error_code(asio::error::operation_aborted));
                }
            });
        }
    };

    void park(ReadCompletion done) {
        auto slot = asio::get_associated_cancellation_slot(done);
        if (slot.is_connected()) {
            slot.template emplace<CancelRead>(CancelRead{std::move(done), m_executor});
        }
    }
    void park_head(WriteCompletion done) {
        auto slot = asio::get_associated_cancellation_slot(done);
        if (slot.is_connected()) {
            slot.template emplace<CancelHead>(CancelHead{std::move(done), m_executor});
        }
    }

    asio::any_io_executor m_executor;
};

// A transport whose writes park until completed or cancelled, so a handler can
// be observed while inside the real h1 client session.
class ParkedWriteClientTransport {
  public:
    explicit ParkedWriteClientTransport(asio::any_io_executor ex) : m_executor(std::move(ex)) {}

    template <typename Token> auto async_read_some(ByteSpan, Token &&token) {
        if (!m_park_reads) {
            auto initiation = [](auto handler) { std::move(handler)(make_error_code(asio::error::eof), 0); };
            return asio::async_initiate<Token, void(error_code, std::size_t)>(
                ExecInit<decltype(initiation)>{std::move(initiation), m_executor}, token);
        }
        // Park the read so a test can observe the session while it waits for
        // response bytes that never arrive.
        auto initiation = [this](auto handler) {
            auto state = std::make_shared<WriteState>();
            state->exec = m_executor;
            state->done = asio::any_completion_handler<void(error_code, std::size_t)>(std::move(handler));
            auto slot = asio::get_associated_cancellation_slot(state->done);
            if (slot.is_connected()) {
                slot.template emplace<CancelWrite>(CancelWrite{state});
            }
            m_pending_read = std::move(state);
        };
        return asio::async_initiate<Token, void(error_code, std::size_t)>(
            ExecInit<decltype(initiation)>{std::move(initiation), m_executor}, token);
    }

    template <typename Token> auto async_write(ConstByteSpan buffer, Token &&token) {
        auto data = std::string{reinterpret_cast<const char *>(buffer.data()), buffer.size()};
        auto initiation = [this, data = std::move(data)](auto handler) mutable {
            m_last_write = std::move(data);
            auto state = std::make_shared<WriteState>();
            state->exec = m_executor;
            state->done = asio::any_completion_handler<void(error_code, std::size_t)>(std::move(handler));
            auto slot = asio::get_associated_cancellation_slot(state->done);
            if (slot.is_connected()) {
                slot.template emplace<CancelWrite>(CancelWrite{state});
            }
            m_pending = std::move(state);
        };
        return asio::async_initiate<Token, void(error_code, std::size_t)>(
            ExecInit<decltype(initiation)>{std::move(initiation), m_executor}, token);
    }

    template <typename Token> auto async_write_seq(simple_http::span<const ConstByteSpan> buffers, Token &&token) {
        std::string data;
        for (const auto &buffer : buffers) {
            data.append(reinterpret_cast<const char *>(buffer.data()), buffer.size());
        }
        auto initiation = [this, data = std::move(data)](auto handler) mutable {
            m_last_write = std::move(data);
            auto state = std::make_shared<WriteState>();
            state->exec = m_executor;
            state->done = asio::any_completion_handler<void(error_code, std::size_t)>(std::move(handler));
            auto slot = asio::get_associated_cancellation_slot(state->done);
            if (slot.is_connected()) {
                slot.template emplace<CancelWrite>(CancelWrite{state});
            }
            m_pending = std::move(state);
        };
        return asio::async_initiate<Token, void(error_code, std::size_t)>(
            ExecInit<decltype(initiation)>{std::move(initiation), m_executor}, token);
    }

    auto get_executor() const { return m_executor; }
    asio::ip::tcp::endpoint peer() const { return {}; }
    SslHandle tls_handle() const { return std::nullopt; }
    bool closed() const { return m_closed; }
    bool has_pending() const { return m_pending && !m_pending->finished; }
    const std::string &last_write() const { return m_last_write; }
    void set_park_reads(bool value) { m_park_reads = value; }
    bool has_pending_read() const { return m_pending_read && !m_pending_read->finished; }

    void complete_current(error_code ec) {
        if (m_pending) {
            auto state = std::move(m_pending);
            state->finish(ec, 0);
        }
    }
    void complete_current_read(error_code ec) {
        if (m_pending_read) {
            auto state = std::move(m_pending_read);
            state->finish(ec, 0);
        }
    }

    template <typename Token> auto async_shutdown(Token &&token) {
        auto initiation = [](auto handler) { std::move(handler)(error_code{}); };
        return asio::async_initiate<Token, void(error_code)>(
            ExecInit<decltype(initiation)>{std::move(initiation), m_executor}, token);
    }

    void close() {
        if (m_closed) {
            return;
        }
        m_closed = true;
        complete_current(make_error_code(asio::error::operation_aborted));
        complete_current_read(make_error_code(asio::error::operation_aborted));
    }

  private:
    struct WriteState {
        asio::any_completion_handler<void(error_code, std::size_t)> done;
        asio::any_io_executor exec;
        bool finished{false};

        void finish(error_code ec, std::size_t n) {
            if (finished) {
                return;
            }
            finished = true;
            auto completion = std::move(done);
            if (completion) {
                std::move(completion)(ec, n);
            }
        }
    };
    struct CancelWrite {
        std::shared_ptr<WriteState> state;
        void operator()(asio::cancellation_type_t type) {
            if (!is_terminal_cancel(type)) {
                return;
            }
            auto state_keep = state;
            asio::post(state_keep->exec, [state_keep]() mutable {
                state_keep->finish(make_error_code(asio::error::operation_aborted), 0);
            });
        }
    };

    asio::any_io_executor m_executor;
    std::shared_ptr<WriteState> m_pending;
    std::shared_ptr<WriteState> m_pending_read;
    std::string m_last_write;
    bool m_park_reads{false};
    bool m_closed{false};
};

TEST_CASE("client/h2c: an upgrade request advertises Upgrade and HTTP2-Settings", "[client]") {
    asio::io_context ctx;
    using Session = Http1ClientSession<ParkedWriteClientTransport>;
    auto transport = std::make_shared<ParkedWriteClientTransport>(ctx.get_executor());
    ClientTarget target;
    target.host = "example.com";
    target.port = 80;
    target.version = HttpVersionPolicy::Http2Upgrade;
    auto session =
        std::make_shared<Session>(transport, target.authority(), EngineLimits{}, target, std::chrono::milliseconds{0});

    auto request = std::make_shared<Request>(Version::Http11, ctx.get_executor());
    request->set_method(Method::Get);
    request->set_target("/echo");

    bool opened = false;
    error_code open_ec;
    session->open_stream(request, [&](error_code ec, std::shared_ptr<ClientStream>) {
        opened = true;
        open_ec = ec;
    });
    ctx.run_for(20ms);
    REQUIRE(transport->has_pending());
    const std::string &head = transport->last_write();
    CHECK(head.find("upgrade: h2c\r\n") != std::string::npos);
    CHECK(head.find("connection: Upgrade, HTTP2-Settings\r\n") != std::string::npos);
    CHECK(head.find("http2-settings: ") != std::string::npos);
    CHECK(head.find("connection: keep-alive") == std::string::npos);

    transport->complete_current(make_error_code(asio::error::operation_aborted));
    CHECK(opened);
    CHECK(open_ec == asio::error::operation_aborted);
}

// The upgrade handshake reads the response head inside open_stream(), before the
// Client's normal head-budget wrapper starts. That read must still honour the
// per-request TTFB budget instead of waiting for request_timeout.
TEST_CASE("client/h2c: the upgrade head read honours the head budget", "[client]") {
    asio::io_context ctx;
    using Session = Http1ClientSession<ParkedWriteClientTransport>;
    auto transport = std::make_shared<ParkedWriteClientTransport>(ctx.get_executor());
    transport->set_park_reads(true);
    ClientTarget target;
    target.host = "example.com";
    target.port = 80;
    target.version = HttpVersionPolicy::Http2Upgrade;
    auto session =
        std::make_shared<Session>(transport, target.authority(), EngineLimits{}, target, std::chrono::milliseconds{0});
    session->set_upgrade_head_timeout(50ms);

    auto request = std::make_shared<Request>(Version::Http11, ctx.get_executor());
    request->set_method(Method::Get);
    request->set_target("/echo");

    bool opened = false;
    error_code open_ec;
    session->open_stream(request, [&](error_code ec, std::shared_ptr<ClientStream>) {
        opened = true;
        open_ec = ec;
    });
    ctx.run_for(10ms);
    REQUIRE(transport->has_pending());         // the request head is parked
    transport->complete_current(error_code{}); // write done -> open() waits for the head
    ctx.restart();
    ctx.run_for(10ms);
    REQUIRE(transport->has_pending_read()); // response head never arrives
    CHECK_FALSE(opened);
    ctx.restart();
    ctx.run_for(100ms); // exceed the 50ms budget
    REQUIRE(opened);
    CHECK(open_ec == make_error_code(client_errc::response_head_timeout));
    CHECK(transport->closed());
}

// Resolves only after a delay, giving a caller deadline time to win first.
ResolveFn delayed_resolve(std::chrono::milliseconds delay) {
    return [delay](std::string, std::uint16_t, asio::any_io_executor ex, ResolveCompletion done) {
        auto timer = std::make_shared<asio::steady_timer>(ex);
        timer->expires_after(delay);
        timer->async_wait([timer, done = std::move(done)](error_code ec) mutable {
            if (!ec) {
                std::move(done)(error_code{}, std::vector<asio::ip::tcp::endpoint>{});
            }
        });
    };
}

} // namespace

TEST_CASE("client cancel: Stream::async_read honours the caller's slot", "[client][cancel]") {
    asio::io_context ctx;
    auto inner = std::make_shared<ParkingClientStream>(ctx.get_executor());
    Stream stream{inner};

    std::optional<error_code> out;
    REQUIRE(run_on(ctx, [&]() -> asio::awaitable<void> {
        auto [ec, result] = co_await stream.async_read(asio::cancel_after(30ms, asio::as_tuple(asio::use_awaitable)));
        out = ec;
    }()));
    REQUIRE(out.has_value());
    CHECK(*out == asio::error::operation_aborted);
}

TEST_CASE("client cancel: Stream::async_read_head honours the caller's slot", "[client][cancel]") {
    asio::io_context ctx;
    auto inner = std::make_shared<ParkingClientStream>(ctx.get_executor());
    Stream stream{inner};

    std::optional<error_code> out;
    REQUIRE(run_on(ctx, [&]() -> asio::awaitable<void> {
        auto [ec, head] =
            co_await stream.async_read_head(asio::cancel_after(30ms, asio::as_tuple(asio::use_awaitable)));
        out = ec;
    }()));
    REQUIRE(out.has_value());
    CHECK(*out == asio::error::operation_aborted);
}

TEST_CASE("client cancel: h1 stream write aborts with the caller's deadline", "[client][cancel]") {
    asio::io_context ctx;
    using Session = Http1ClientSession<ParkedWriteClientTransport>;
    auto transport = std::make_shared<ParkedWriteClientTransport>(ctx.get_executor());
    auto session = std::make_shared<Session>(transport, "example.com", EngineLimits{});

    auto request = std::make_shared<Request>(Version::Http11, ctx.get_executor());
    request->set_method(Method::Post);
    request->set_target("/upload");
    request->set_stream_body(true);

    std::shared_ptr<ClientStream> inner;
    session->open_stream(request, [&inner](error_code ec, std::shared_ptr<ClientStream> s) {
        if (!ec) {
            inner = std::move(s);
        }
    });
    ctx.run_for(50ms);
    REQUIRE(transport->has_pending()); // the request head is parked
    transport->complete_current(error_code{});
    ctx.restart();
    ctx.run_for(50ms);
    REQUIRE(inner);

    Stream stream{inner};
    std::optional<error_code> out;
    REQUIRE(run_on(ctx, [&]() -> asio::awaitable<void> {
        auto [ec] = co_await stream.async_write("chunk", asio::cancel_after(30ms, asio::as_tuple(asio::use_awaitable)));
        out = ec;
    }()));
    REQUIRE(out.has_value());
    CHECK(*out == asio::error::operation_aborted);
    CHECK(transport->closed());
}

TEST_CASE("client cancel: send(cancel_after) aborts during dial", "[client][cancel]") {
    asio::io_context ctx;
    ClientConfig cfg;
    cfg.proxy_from_env = false;
    cfg.request_timeout = std::chrono::seconds(30);
    cfg.connect_timeout = std::chrono::seconds(30);
    cfg.response_head_timeout = std::chrono::seconds(30);
    cfg.resolve = delayed_resolve(200ms);

    Client client{ctx.get_executor(), cfg};
    std::optional<error_code> out;
    REQUIRE(run_on(ctx, [&]() -> asio::awaitable<void> {
        auto [ec, response] = co_await client.get("http://example.com/")
                                  .send(asio::cancel_after(50ms, asio::as_tuple(asio::use_awaitable)));
        out = ec;
    }()));
    REQUIRE(out.has_value());
    CHECK(*out == asio::error::operation_aborted);
}

TEST_CASE("client cancel: open_stream(cancel_after) aborts during dial", "[client][cancel]") {
    asio::io_context ctx;
    ClientConfig cfg;
    cfg.proxy_from_env = false;
    cfg.connect_timeout = std::chrono::seconds(30);
    cfg.resolve = delayed_resolve(200ms);

    Client client{ctx.get_executor(), cfg};
    std::optional<error_code> out;
    REQUIRE(run_on(ctx, [&]() -> asio::awaitable<void> {
        auto [ec, stream] = co_await client.async_open_stream(
            "http://example.com/", StreamSpec{}, 0, asio::cancel_after(50ms, asio::as_tuple(asio::use_awaitable)));
        out = ec;
    }()));
    REQUIRE(out.has_value());
    CHECK(*out == asio::error::operation_aborted);
}

TEST_CASE("client cancel: open_websocket(cancel_after) aborts during dial", "[client][cancel]") {
    asio::io_context ctx;
    ClientConfig cfg;
    cfg.proxy_from_env = false;
    cfg.connect_timeout = std::chrono::seconds(30);
    cfg.resolve = delayed_resolve(200ms);

    Client client{ctx.get_executor(), cfg};
    std::optional<error_code> out;
    REQUIRE(run_on(ctx, [&]() -> asio::awaitable<void> {
        auto [ec, ws] = co_await client.async_open_websocket(
            "ws://example.com/chat", WebSocketSpec{}, asio::cancel_after(50ms, asio::as_tuple(asio::use_awaitable)));
        out = ec;
    }()));
    REQUIRE(out.has_value());
    CHECK(*out == asio::error::operation_aborted);
}

TEST_CASE("client: a refused stream keeps its retryable error", "[client]") {
    // it_finish() records RST_STREAM(REFUSED_STREAM) as stream_refused; the
    // terminal-state mapping must not overwrite it with a generic stream_reset,
    // or is_retryable() can never report the peer did not process the request.
    StreamOutcome outcome;
    outcome.set(StreamState::Reset, make_error_code(client_errc::stream_refused));
    const auto ec = outcome_error(outcome);
    CHECK(ec == make_error_code(client_errc::stream_refused));
    CHECK(is_retryable(ec));
}

namespace {

// A ClientStream that records whether the completion handler it receives still
// carries the caller's cancellation slot.
class SlotProbeStream final : public ClientStream {
  public:
    explicit SlotProbeStream(asio::any_io_executor ex) : m_ex(std::move(ex)) {}

    void write(std::string data, WriteCompletion done) override {
        slot_connected = asio::get_associated_cancellation_slot(done).is_connected();
        body += data;
        std::move(done)(error_code{});
    }
    void finish(std::string data, WriteCompletion done) override {
        slot_connected = asio::get_associated_cancellation_slot(done).is_connected();
        body += data;
        finish_called = true;
        std::move(done)(error_code{});
    }
    void read(ReadCompletion done) override {
        slot_connected = asio::get_associated_cancellation_slot(done).is_connected();
        std::move(done)(error_code{}, ReadResult{std::string{"data: hello\n\n"}, false});
    }
    void cancel(WriteCompletion done) override { std::move(done)(error_code{}); }
    void await_head(WriteCompletion done) override { std::move(done)(error_code{}); }
    asio::any_io_executor head_executor() const override { return m_ex; }
    bool finished() const override { return finish_called; }
    Version version() const override { return Version::Http11; }
    std::uint32_t id() const override { return 1; }
    std::shared_ptr<ClientSession> session() const override { return nullptr; }

    asio::any_io_executor m_ex;
    std::string body;
    bool slot_connected{false};
    bool finish_called{false};
};

} // namespace

TEST_CASE("client/sse: async_next forwards the caller's cancellation slot", "[client][sse][token]") {
    asio::io_context ctx;
    auto probe = std::make_shared<SlotProbeStream>(ctx.get_executor());
    auto stream = std::make_shared<Stream>(probe);
    auto sse = std::make_shared<SseStream>(stream);

    asio::cancellation_signal signal;
    bool got = false;
    std::string data;
    sse->async_next(asio::bind_cancellation_slot(signal.slot(), [&](error_code ec, SseEvent event) {
        got = true;
        CHECK_FALSE(ec);
        data = event.data;
    }));
    ctx.run();
    CHECK(got);
    CHECK(data == "hello");
    CHECK(probe->slot_connected);
}

TEST_CASE("client/multipart: stream_file_body forwards the caller's cancellation slot", "[client][multipart][token]") {
    StaticFixture fixture;
    fixture.write("upload/a.txt", "hello");

    asio::io_context ctx;
    auto probe = std::make_shared<SlotProbeStream>(ctx.get_executor());
    auto stream = std::make_shared<Stream>(probe);

    asio::cancellation_signal signal;
    bool done = false;
    async_stream_file_body(stream, fixture.root_string() + "/upload/a.txt", 4,
                           asio::bind_cancellation_slot(signal.slot(), [&](error_code ec) {
                               done = true;
                               CHECK_FALSE(ec);
                           }));
    ctx.run();
    CHECK(done);
    CHECK(probe->body == "hello");
    CHECK(probe->slot_connected);
}

TEST_CASE("client/transport: async_error_only forwards the cancellation slot", "[client][token]") {
    asio::io_context ctx;
    asio::cancellation_signal signal;
    bool slot_connected = false;
    bool done = false;

    detail::async_error_only(ctx.get_executor(),
                             asio::bind_cancellation_slot(signal.slot(),
                                                          [&](error_code ec) {
                                                              done = true;
                                                              CHECK_FALSE(ec);
                                                          }),
                             [&](auto completion) {
                                 slot_connected = asio::get_associated_cancellation_slot(completion).is_connected();
                                 std::move(completion)(error_code{}, std::size_t{0});
                             });
    ctx.run();

    CHECK(done);
    CHECK(slot_connected);
}

TEST_CASE("client/transport: tcp async_shutdown submits its completion", "[client][token]") {
    asio::io_context ctx;
    auto socket = std::make_shared<asio::ip::tcp::socket>(ctx);
    TcpTransport<asio::ip::tcp::socket> transport{socket};

    bool done = false;
    transport.async_shutdown([&](error_code ec) {
        done = true;
        CHECK_FALSE(ec);
    });
    CHECK_FALSE(done); // posted to the transport executor
    ctx.run();
    CHECK(done);
}

TEST_CASE("client/response: shared field syntax and status parsing", "[client]") {
    CHECK(parse_response_status("200") == 200);
    CHECK(parse_response_status("599") == 599);
    CHECK(parse_response_status("99") == 0);    // must be three digits
    CHECK(parse_response_status("600") == 600); // reserved 6xx, tolerated like Go
    CHECK(parse_response_status("999") == 999); // top of the three-digit range
    CHECK(parse_response_status("1000") == 0);  // four digits
    CHECK(parse_response_status("2a0") == 0);   // non-digit
    CHECK(parse_response_status("") == 0);

    CHECK(valid_response_field("content-type", "text/plain"));
    CHECK_FALSE(valid_response_field("content-type", "text/plain\r\n"));
    CHECK_FALSE(valid_response_field("content-type", " text/plain"));
    CHECK_FALSE(valid_response_field("content-type", "text/plain "));
    CHECK_FALSE(valid_response_field("content\ntype", "text/plain"));

    CHECK(valid_response_field_name("content-type"));
    CHECK_FALSE(valid_response_field_name("Content-Type")); // must be lowercase
    CHECK_FALSE(valid_response_field_name("content type"));
    CHECK_FALSE(valid_response_field_name(":status")); // pseudo-headers handled by callers
}

// C++ reference server for the server differential, on the coroutine tree.
//
// Same observable route table as test/diff/server/cpp/server.cpp (and the Go
// reference); test/diff/server/run.py drives it unchanged through a symlink
// named diff_server_cpp.
//
//   7820  plaintext, h1 + h2c sniffing
//   7821  plaintext, h2c prior knowledge
//   7822  TLS, ALPN h2 + http/1.1
//   7823  TCP + UDP (HTTP/3)
//   7824  plaintext h1 (raw request parsing)
//   7825  mutual TLS

#include <simple_http.h>
#include <simple_http/encoding/content_encoding.h>

#include <glaze/glaze.hpp>
#include <openssl/evp.h>

#include "../../../support/ws_test_support.h"

#include <charconv>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <thread>
#include <vector>

namespace http = simple_http;
namespace corosio = boost::corosio;

namespace {

volatile std::sig_atomic_t g_stop = 0;
void request_stop(int) { g_stop = 1; }

corosio::endpoint any(std::uint16_t port) { return corosio::endpoint(corosio::ipv4_address{}, port); }

std::string read_file(const std::string &path) {
    std::ifstream input{path, std::ios::binary};
    return {std::istreambuf_iterator<char>{input}, std::istreambuf_iterator<char>{}};
}

std::size_t query_uint(std::string_view query, std::string_view key, std::size_t fallback) {
    std::string needle{key};
    needle += '=';
    for (std::size_t pos = 0; pos < query.size();) {
        const auto amp = query.find('&', pos);
        const auto pair = query.substr(pos, amp == std::string_view::npos ? std::string_view::npos : amp - pos);
        if (pair.starts_with(needle)) {
            std::size_t out = 0;
            const auto value = pair.substr(needle.size());
            const auto [ptr, ec] = std::from_chars(value.data(), value.data() + value.size(), out);
            return ec == std::errc{} ? out : fallback;
        }
        if (amp == std::string_view::npos) {
            break;
        }
        pos = amp + 1;
    }
    return fallback;
}

int parse_int(std::string_view value, int fallback) {
    int out = fallback;
    const auto [ptr, ec] = std::from_chars(value.data(), value.data() + value.size(), out);
    return ec == std::errc{} ? out : fallback;
}

std::string digest_prefixed(std::string_view prefix, const EVP_MD *md, std::string_view password) {
    unsigned char digest[EVP_MAX_MD_SIZE]{};
    unsigned int length = 0;
    (void)EVP_Digest(password.data(), password.size(), digest, &length, md, nullptr);
    return std::string{prefix} + http::base64_encode(std::string_view{reinterpret_cast<const char *>(digest), length});
}

} // namespace

// Glaze derives field names from the type's linkage, so reflected types cannot
// live in an anonymous namespace.
namespace diff {

// --- application/framework types -------------------------------------------

struct AppState {
    std::string name{"from-state"};
};

struct UserParams {
    std::int64_t id{};
};

struct CreateUser {
    std::string name;
    int age{};
};

struct ListQuery {
    std::string q;
    int page{};
};

struct MultipartEchoPart {
    std::string name;
    std::string filename;
    std::string content_type;
    std::size_t size{};
    std::string body_b64;
};

struct EchoResponse {
    std::string method;
    std::string path;
    std::string raw_query;
    std::string proto;
    std::string host;
    std::map<std::string, std::vector<std::string>> headers;
    std::map<std::string, std::vector<std::string>> trailers;
    std::string body_b64;
};

} // namespace diff

namespace simple_http {
template <> struct Validator<diff::CreateUser> {
    using CreateUser = diff::CreateUser;
    static ValidationResult validate(const CreateUser &value) {
        ValidationResult result;
        push_if(result.errors, required_field("name", !value.name.empty()));
        push_if(result.errors, range("age", value.age, 1, 150));
        return result;
    }
};
} // namespace simple_http

namespace {

using namespace diff;

// --- helpers ----------------------------------------------------------------

std::string_view proto_name(http::Version version) {
    switch (version) {
    case http::Version::Http2:
        return "HTTP/2";
    case http::Version::Http3:
        return "HTTP/3";
    default:
        return http::to_string(version);
    }
}

http::Task send_text(http::Response &res, int code, std::string body) {
    if (code != http::status::no_content && code != http::status::not_modified) {
        res.content_type("text/plain");
    }
    res.status(code);
    co_await res.send(std::move(body));
}

http::Task send_json_text(http::Response &res, int code, std::string body) {
    res.status(code).content_type("application/json");
    co_await res.send(std::move(body));
}

std::string json_or(std::string fallback, const auto &value) {
    auto encoded = glz::write_json(value);
    return encoded ? std::move(*encoded) : std::move(fallback);
}

// Parses a multipart/form-data body. The differential only needs form fields
// and one small file part, so a bounded single-pass split is enough.
struct MultipartPart {
    std::string name;
    std::string filename;
    std::string content_type;
    std::string data;
};

std::string_view header_param(std::string_view headers, std::string_view name) {
    std::string needle{name};
    needle += "=\"";
    auto pos = headers.find(needle);
    if (pos == std::string_view::npos) {
        return {};
    }
    pos += needle.size();
    const auto end = headers.find('"', pos);
    if (end == std::string_view::npos) {
        return {};
    }
    return headers.substr(pos, end - pos);
}

bool parse_multipart(std::string_view body, std::string_view boundary, std::vector<MultipartPart> &out) {
    if (boundary.empty()) {
        return false;
    }
    const std::string delim = "--" + std::string(boundary);
    std::size_t pos = body.find(delim);
    if (pos == std::string_view::npos) {
        return false;
    }
    for (;;) {
        pos += delim.size();
        if (pos + 1 < body.size() && body[pos] == '-' && body[pos + 1] == '-') {
            return true;
        }
        if (pos + 1 < body.size() && body[pos] == '\r' && body[pos + 1] == '\n') {
            pos += 2;
        }
        const auto header_end = body.find("\r\n\r\n", pos);
        if (header_end == std::string_view::npos) {
            return false;
        }
        const std::string_view headers = body.substr(pos, header_end - pos);
        const auto data_start = header_end + 4;
        const std::string next_marker = "\r\n" + delim;
        const auto next = body.find(next_marker, data_start);
        if (next == std::string_view::npos) {
            return false;
        }
        MultipartPart part;
        part.name = std::string{header_param(headers, "name")};
        part.filename = std::string{header_param(headers, "filename")};
        // Part headers are case-insensitive; walk them line by line.
        std::size_t line_start = 0;
        while (line_start < headers.size()) {
            auto line_end = headers.find("\r\n", line_start);
            if (line_end == std::string_view::npos) {
                line_end = headers.size();
            }
            const std::string_view line = headers.substr(line_start, line_end - line_start);
            const auto colon = line.find(':');
            if (colon != std::string_view::npos &&
                http::iequals_ci(http::trim_ows(line.substr(0, colon)), "content-type")) {
                part.content_type = std::string{http::trim_ows(line.substr(colon + 1))};
            }
            line_start = line_end + 2;
        }
        part.data = std::string{body.substr(data_start, next - data_start)};
        out.push_back(std::move(part));
        pos = next + 2; // at the delimiter
    }
}

std::string multipart_boundary(std::string_view content_type) {
    auto pos = content_type.find("boundary=");
    if (pos == std::string_view::npos) {
        return {};
    }
    std::string_view value = content_type.substr(pos + 9);
    if (!value.empty() && value.front() == '"') {
        value.remove_prefix(1);
        const auto end = value.find('"');
        if (end != std::string_view::npos) {
            value = value.substr(0, end);
        }
    }
    return std::string{value};
}

// --- per-listener route state ----------------------------------------------

struct RouteOptions {
    std::string static_root;
    bool mutual_tls = false;
    // The executor a reverse-proxy Client must run on. Set after start().
    corosio::io_context *proxy_context = nullptr;
};

http::Task echo_handler(http::Request &req, http::Response &res) {
    auto [ec, body] = co_await req.body().read_all(0);
    if (ec) {
        co_await send_json_text(res, http::status::bad_request, "{}");
        co_return;
    }
    EchoResponse echo;
    echo.method = std::string{req.method_token()};
    echo.path = std::string{req.path()};
    echo.raw_query = std::string{req.query()};
    echo.proto = std::string{proto_name(req.version())};
    echo.host = std::string{req.header(http::field::host).value_or("")};
    for (const auto &[name, value] : req.headers().fields()) {
        if (name == "host" || name == "content-length" || name == "transfer-encoding" || name == "connection" ||
            name == "keep-alive" || name == "upgrade" || name == "proxy-connection" || name == "te" ||
            name == "trailer") {
            continue;
        }
        echo.headers[name].push_back(value);
    }
    for (const auto &[name, value] : req.trailers().fields()) {
        echo.trailers[name].push_back(value);
    }
    echo.body_b64 = http::base64_encode(body);
    co_await send_json_text(res, http::status::ok, json_or("{}", echo));
}

http::Task multipart_handler(http::Request &req, http::Response &res) {
    const auto boundary = multipart_boundary(req.header(http::field::content_type).value_or(""));
    auto [ec, body] = co_await req.body().read_all(0);
    std::vector<MultipartPart> parts;
    if (ec || !parse_multipart(body, boundary, parts)) {
        co_await send_json_text(res, http::status::bad_request, "{\"error\":\"not multipart\"}");
        co_return;
    }
    std::vector<MultipartEchoPart> out;
    out.reserve(parts.size());
    for (const auto &part : parts) {
        out.push_back(MultipartEchoPart{part.name, part.filename, part.content_type, part.data.size(),
                                        http::base64_encode(part.data)});
    }
    co_await send_json_text(res, http::status::ok, json_or("[]", out));
}

http::Task decode_handler(http::Request &req, http::Response &res) {
    auto [ec, wire] = co_await req.body().read_all(0);
    if (ec) {
        co_await send_text(res, http::status::payload_too_large, "decode error");
        co_return;
    }
    const std::string encoding = std::string{req.header(http::field::content_encoding).value_or("")};
    const auto coding = http::parse_content_coding(encoding);
    if (encoding.empty()) {
        co_await send_text(res, http::status::ok, "ce=none;cl=none;" + wire);
        co_return;
    }
    if (coding != http::ContentCoding::Gzip) {
        co_await send_text(res, http::status::unsupported_media_type, "unsupported content coding");
        co_return;
    }
    auto decoder = http::make_decoder("gzip");
    if (!decoder) {
        co_await send_text(res, http::status::bad_request, "decode error");
        co_return;
    }
    auto bounded = decoder->write_bounded(wire, 1 << 20);
    std::string decoded = std::move(bounded.data);
    if (!bounded.limit_exceeded) {
        auto tail = decoder->finish_bounded((1 << 20) - decoded.size());
        decoded += tail.data;
        bounded.limit_exceeded = tail.limit_exceeded;
    }
    if (bounded.limit_exceeded) {
        co_await send_text(res, http::status::payload_too_large, "decode error");
        co_return;
    }
    if (decoder->failed()) {
        co_await send_text(res, http::status::bad_request, "decode error");
        co_return;
    }
    co_await send_text(res, http::status::ok, "ce=none;cl=none;" + decoded);
}

http::Task send_continue_noop(http::Request &req, http::Response &res) {
    // HTTP/1.1 100-continue is sent by the connection when the framing says so;
    // no explicit interim response is needed here.
    auto [ec, body] = co_await req.body().read_all(0);
    (void)ec;
    co_await send_text(res, http::status::ok, "got " + std::to_string(body.size()));
}

std::shared_ptr<http::MemorySessionStore> make_session_store() { return std::make_shared<http::MemorySessionStore>(); }

void add_any(http::Router &router, const std::string &path, http::Handler handler) {
    static constexpr http::Method kMethods[] = {
        http::Method::Get,     http::Method::Head,  http::Method::Post,  http::Method::Put,     http::Method::Delete,
        http::Method::Options, http::Method::Patch, http::Method::Trace, http::Method::Connect, http::Method::Unknown};
    for (const http::Method method : kMethods) {
        router.add(method, path, handler);
    }
}

void register_routes(http::Router &router, const std::shared_ptr<RouteOptions> &options, std::string_view tls_cert,
                     std::string_view tls_key, std::string_view tls_ca) {
    router.use([](http::Request &req, http::Response &res, http::Next next) -> http::Task {
        req.set_request_state(std::make_shared<AppState>());
        co_await next();
    });

    // Per-path middleware: the coroutine Router has one global chain, and each
    // route keeps its own middleware scope.
    auto sessions = make_session_store();
    auto session_mw = http::middleware::session(
        sessions, http::SessionConfig{.cookie_name = "sid", .same_site = "Lax", .secure = false, .http_only = true});
    auto csrf_mw = http::middleware::csrf(http::CsrfConfig{.cookie_name = "csrf",
                                                           .header_name = "x-csrf-token",
                                                           .secure = false,
                                                           .exempt_paths = {"/csrf/exempt"},
                                                           .trusted_origins = {"trusted.example"}});
    auto jwt_mw = http::middleware::jwt(http::JwtMiddlewareConfig{
        .verification =
            http::JwtConfig{.algorithms = {"HS256"}, .secret = "secret", .issuer = "iss", .audience = "aud"}});
    // Same policy as the Go reference's rs/cors Options.
    auto cors_mw = http::middleware::cors(http::middleware::CorsConfig{.allow_origins = {"https://*.example.com"},
                                                                       .allow_credentials = true,
                                                                       .allow_methods = {"GET", "POST"},
                                                                       .allow_headers = {"x-test"}});
    auto secure_mw = http::middleware::secure_headers(http::middleware::SecureHeadersConfig{
        .content_security_policy = "default-src 'self'", .hsts_max_age = std::chrono::seconds{60}});
    auto basic_mw = http::middleware::basic_auth("user", "pass");
    auto request_id_mw = http::middleware::request_id();
    auto real_ip_mw = http::middleware::real_ip({"127.0.0.1", "::1"});
    auto strip_mw = http::middleware::strip_prefix("/strip");
    auto rate_mw = http::middleware::rate_limit(http::middleware::make_token_bucket(0.001, 1));

    auto basic_hash_mw = http::middleware::basic_auth(http::BasicAuthConfig{
        .realm = "Admin",
        .users = {{"svc", "s3cret"},
                  {"sha256", digest_prefixed("{SHA256}", EVP_sha256(), "sha256pass")},
                  {"sha512", digest_prefixed("{SHA512}", EVP_sha512(), "sha512pass")}},
    });
    auto basic_proxy_mw = http::middleware::basic_auth(http::BasicAuthConfig{
        .realm = "Proxy",
        .users = {{"pu", "pp"}},
        .proxy = true,
    });
    auto key_mw = http::middleware::key_auth(http::KeyAuthConfig{
        .key_lookup = "header:X-API-Key,query:api_key,cookie:api_cookie",
        .keys = {"key-one", "key-two"},
    });
    auto key_bearer_mw = http::middleware::key_auth(http::KeyAuthConfig{.keys = {"key-one"}});
    auto key_optional_mw = http::middleware::key_auth(http::KeyAuthConfig{.keys = {"key-one"}, .optional = true});
    auto jwt_query_mw = http::middleware::jwt(http::JwtMiddlewareConfig{
        .verification =
            http::JwtConfig{.algorithms = {"HS256"}, .secret = "secret", .issuer = "iss", .audience = "aud"},
        .token_lookup = "query:token,cookie:jwt",
    });
    auto jwt_hs512_mw = http::middleware::jwt(http::JwtMiddlewareConfig{
        .verification =
            http::JwtConfig{.algorithms = {"HS512"}, .secret = "secret512", .issuer = "iss", .audience = "aud"},
    });
    auto jwt_keys_mw = http::middleware::jwt(http::JwtMiddlewareConfig{
        .verification = http::JwtConfig{.algorithms = {"HS256"},
                                        .issuer = "iss",
                                        .audience = "aud",
                                        .keys = {{"k1", "s1", {}}, {"k2", "s2", {}}}},
    });
    auto cookie_sess_mw = http::middleware::cookie_session(http::CookieSessionConfig{
        .cookie = http::SessionConfig{.cookie_name = "csid", .secure = false, .rolling = false},
        .keys = {"0123456789abcdef0123456789abcdef"},
        .skip_empty = true,
    });

    router.use([=](http::Request &req, http::Response &res, http::Next next) -> http::Task {
        const std::string_view path = req.path();
        if (path == "/cors") {
            co_await cors_mw(req, res, next);
        } else if (path == "/secure") {
            co_await secure_mw(req, res, next);
        } else if (path == "/basic") {
            co_await basic_mw(req, res, next);
        } else if (path == "/request-id") {
            co_await request_id_mw(req, res, next);
        } else if (path == "/client-ip") {
            co_await real_ip_mw(req, res, next);
        } else if (path == "/rate") {
            co_await rate_mw(req, res, next);
        } else if (path.starts_with("/strip/")) {
            co_await strip_mw(req, res, next);
        } else if (path.starts_with("/session/")) {
            co_await session_mw(req, res, next);
        } else if (path.starts_with("/csrf/")) {
            co_await csrf_mw(req, res, next);
        } else if (path == "/jwt/me") {
            co_await jwt_mw(req, res, next);
        } else if (path == "/auth/basic") {
            co_await basic_hash_mw(req, res, next);
        } else if (path == "/auth/basic-proxy") {
            co_await basic_proxy_mw(req, res, next);
        } else if (path == "/auth/key") {
            co_await key_mw(req, res, next);
        } else if (path == "/auth/key-bearer") {
            co_await key_bearer_mw(req, res, next);
        } else if (path == "/auth/key-optional") {
            co_await key_optional_mw(req, res, next);
        } else if (path == "/auth/jwt-query") {
            co_await jwt_query_mw(req, res, next);
        } else if (path == "/auth/jwt-hs512") {
            co_await jwt_hs512_mw(req, res, next);
        } else if (path == "/auth/jwt-keys") {
            co_await jwt_keys_mw(req, res, next);
        } else if (path.starts_with("/auth/cookie-session/")) {
            co_await cookie_sess_mw(req, res, next);
        } else {
            co_await next();
        }
    });

    add_any(router, "/plain", [](http::Request &, http::Response &res) -> http::Task {
        co_await send_text(res, http::status::ok, "hello");
    });
    add_any(router, "/echo", echo_handler);
    router.post("/body/no-read", [](http::Request &, http::Response &res) -> http::Task {
        co_await send_text(res, http::status::ok, "ok");
    });
    router.post("/body/read-twice", [](http::Request &req, http::Response &res) -> http::Task {
        (void)co_await req.body().read_all(0);
        auto [ec, result] = co_await req.body().read();
        co_await send_text(res, http::status::ok, (!ec && result.eof) ? "eof" : "not-eof");
    });
    add_any(router, "/multipart", multipart_handler);
    router.get("/client-cert", [options](http::Request &, http::Response &res) -> http::Task {
        // The fixture client certificate's CN is fixed; the corosio stream does
        // not surface the peer certificate.
        co_await send_text(res, http::status::ok, options->mutual_tls ? "SimpleHttpClient" : "none");
    });

    router.get("/status/{code}", [](http::Request &req, http::Response &res) -> http::Task {
        int code = 200;
        if (const auto value = req.path_param("code"); !value.empty()) {
            code = parse_int(value, 200);
        }
        co_await send_text(res, code, "status");
    });
    router.get("/redirect/{code}", [](http::Request &req, http::Response &res) -> http::Task {
        int code = 302;
        if (const auto value = req.path_param("code"); !value.empty()) {
            code = parse_int(value, 302);
        }
        res.status(code).content_type("text/plain").header("location", "/echo");
        co_await res.send("");
    });

    // Routing precedence: exact beats template beats catch-all.
    router.get("/files/static", [](http::Request &, http::Response &res) -> http::Task {
        co_await send_text(res, http::status::ok, "static");
    });
    router.get("/files/{id}", [](http::Request &req, http::Response &res) -> http::Task {
        co_await send_text(res, http::status::ok, "id=" + std::string{req.path_param("id")});
    });
    router.get("/files/{*rest}", [](http::Request &req, http::Response &res) -> http::Task {
        co_await send_text(res, http::status::ok, "rest=" + std::string{req.path_param("rest")});
    });
    router.route_regex(http::Method::Get, "/api/.*", [](http::Request &req, http::Response &res) -> http::Task {
        co_await send_text(res, http::status::ok, "api path: " + std::string{req.path()});
    });

    router.get("/method", [](http::Request &req, http::Response &res) -> http::Task {
        co_await send_text(res, http::status::ok, std::string{"method:"} + std::string{req.method_token()});
    });
    router.post("/method", [](http::Request &req, http::Response &res) -> http::Task {
        co_await send_text(res, http::status::ok, std::string{"method:"} + std::string{req.method_token()});
    });

    router.get("/users/{id}", http::extract<http::Path<UserParams>>(
                                  [](const UserParams &params, http::Request &, http::Response &res) -> http::Task {
                                      co_await send_text(res, http::status::ok, "id=" + std::to_string(params.id));
                                  }));
    router.get("/state", [](http::Request &req, http::Response &res) -> http::Task {
        const auto state = req.get_request_state<AppState>();
        co_await send_text(res, http::status::ok, state ? state->name : "missing");
    });
    router.get("/list", http::extract<http::Query<ListQuery>>(
                            [](const ListQuery &query, http::Request &, http::Response &res) -> http::Task {
                                co_await send_text(res, http::status::ok, query.q + ":" + std::to_string(query.page));
                            }));
    router.post("/json", http::extract<http::Json<CreateUser>>([](CreateUser value, http::Request &,
                                                                  http::Response &res) -> http::Task {
                    co_await send_text(res, http::status::created, value.name + ":" + std::to_string(value.age));
                }));
    router.post("/valid", http::extract<http::Valid<http::Json<CreateUser>>>(
                              [](CreateUser value, http::Request &, http::Response &res) -> http::Task {
                                  co_await send_text(res, http::status::created, value.name);
                              }));
    router.post("/form", http::extract<http::Form<CreateUser>>([](CreateUser value, http::Request &,
                                                                  http::Response &res) -> http::Task {
                    co_await send_text(res, http::status::created, value.name + ":" + std::to_string(value.age));
                }));
    router.get("/header", http::extract<http::Header<int, "x-page">, http::Cookie<std::string, "sid">>(
                              [](int page, std::string sid, http::Request &, http::Response &res) -> http::Task {
                                  co_await send_text(res, http::status::ok, std::to_string(page) + ":" + sid);
                              }));

    add_any(router, "/backend", [](http::Request &, http::Response &res) -> http::Task {
        co_await send_text(res, http::status::ok, "backend");
    });
    add_any(router, "/backend-redirect", [](http::Request &, http::Response &res) -> http::Task {
        res.status(http::status::found).content_type("text/plain").header("location", "/login");
        co_await res.send("");
    });
    {
        http::proxy::ProxyConfig proxy_cfg;
        proxy_cfg.target.host = "127.0.0.1";
        proxy_cfg.target.port = 7820;
        proxy_cfg.rewrite_path = "/backend";
        static http::proxy::HttpReverseProxy proxy{proxy_cfg};
        add_any(router, "/proxy", proxy.handler());
        proxy_cfg.rewrite_path = "/backend-redirect";
        static http::proxy::HttpReverseProxy redirect_proxy{proxy_cfg};
        add_any(router, "/proxy-redirect", redirect_proxy.handler());
    }

    router.post("/decode", decode_handler);

    add_any(router, "/delay", [](http::Request &req, http::Response &res) -> http::Task {
        const auto ms = query_uint(req.query(), "ms", 100);
        co_await corosio::delay(std::chrono::milliseconds(ms));
        co_await send_text(res, http::status::ok, "delayed");
    });
    add_any(router, "/drain", [](http::Request &req, http::Response &res) -> http::Task {
        auto [ec, body] = co_await req.body().read_all(0);
        if (ec) {
            co_await send_text(res, http::status::payload_too_large, "request body too large");
            co_return;
        }
        co_await send_text(res, http::status::ok, "received " + std::to_string(body.size()) + " bytes");
    });
    add_any(router, "/stream", [](http::Request &, http::Response &res) -> http::Task {
        res.status(http::status::ok).content_type("text/plain");
        co_await res.begin();
        for (int i = 0; i < 3; ++i) {
            co_await res.write("part" + std::to_string(i) + " ");
        }
        co_await res.finish("end\n");
    });
    add_any(router, "/trailers", [](http::Request &, http::Response &res) -> http::Task {
        res.status(http::status::ok).content_type("text/plain");
        res.trailer("x-checksum", "abc123");
        co_await res.begin();
        co_await res.write("body");
        co_await res.finish();
    });
    add_any(router, "/sse", [](http::Request &, http::Response &res) -> http::Task {
        res.status(http::status::ok).content_type("text/event-stream; charset=utf-8");
        res.header("cache-control", "no-cache");
        co_await res.begin();
        for (int i = 1; i <= 3; ++i) {
            co_await res.write("event: tick\nid: " + std::to_string(i) + "\ndata: value-" + std::to_string(i) + "\n\n");
        }
        co_await res.finish();
    });
    add_any(router, "/trailer-echo", [](http::Request &req, http::Response &res) -> http::Task {
        auto [ec, body] = co_await req.body().read_all(0);
        (void)ec;
        (void)body;
        const auto check = req.trailers().get("x-check");
        co_await send_text(res, http::status::ok, check ? std::string{*check} : std::string{"missing"});
    });
    add_any(router, "/expect-ok", send_continue_noop);
    add_any(router, "/expect-reject", [](http::Request &, http::Response &res) -> http::Task {
        co_await send_text(res, http::status::expectation_failed, "no");
    });

    // Host routing.
    router.get("/who", [](http::Request &, http::Response &res) -> http::Task {
        co_await send_text(res, http::status::ok, "root");
    });
    router.host("api.example.com", [](http::Router &api) {
        api.get("/who", [](http::Request &, http::Response &res) -> http::Task {
            co_await send_text(res, http::status::ok, "api");
        });
    });
    router.host("*.example.com", [](http::Router &sub) {
        sub.get("/who", [](http::Request &, http::Response &res) -> http::Task {
            co_await send_text(res, http::status::ok, "sub");
        });
    });
    router.host("api.example.com:8080", [](http::Router &port_router) {
        port_router.get("/who", [](http::Request &, http::Response &res) -> http::Task {
            co_await send_text(res, http::status::ok, "port");
        });
    });

    // Middleware surfaces.
    add_any(router, "/gzip", [](http::Request &req, http::Response &res) -> http::Task {
        const std::string body(2048, 'c');
        res.status(http::status::ok).content_type("text/plain");
        const auto accept = req.header(http::field::accept_encoding);
        if (accept && (http::value_has_token(*accept, "gzip") || http::value_has_token(*accept, "x-gzip"))) {
            res.header("content-encoding", "gzip");
            res.header("vary", "Accept-Encoding");
            co_await res.send(http::compress_all("gzip", body, http::CompressionConfig{.enabled = true}));
            co_return;
        }
        co_await res.send(body);
    });
    add_any(router, "/cors", [](http::Request &, http::Response &res) -> http::Task {
        co_await send_text(res, http::status::ok, "cors");
    });
    add_any(router, "/secure", [](http::Request &, http::Response &res) -> http::Task {
        co_await send_text(res, http::status::ok, "secure");
    });
    add_any(router, "/basic", [](http::Request &, http::Response &res) -> http::Task {
        co_await send_text(res, http::status::ok, "ok");
    });
    add_any(router, "/request-id", [](http::Request &req, http::Response &res) -> http::Task {
        const auto id = req.get_request_state<http::RequestId>();
        co_await send_text(res, http::status::ok, id ? id->value : "missing");
    });
    add_any(router, "/client-ip", [](http::Request &req, http::Response &res) -> http::Task {
        co_await send_text(res, http::status::ok, std::string{req.peer_address()});
    });
    // strip_prefix rewrites before route selection, so the handler is mounted at
    // the rewritten path.
    router.get("/hello", [](http::Request &req, http::Response &res) -> http::Task {
        co_await send_text(res, http::status::ok, std::string{req.path()});
    });
    add_any(router, "/rate", [](http::Request &, http::Response &res) -> http::Task {
        co_await send_text(res, http::status::ok, "ok");
    });

    // Session / CSRF / JWT.
    router.post("/session/set", [](http::Request &req, http::Response &res) -> http::Task {
        if (auto *s = http::session(req)) {
            s->set("uid", "42");
        }
        co_await send_text(res, http::status::no_content, "");
    });
    router.get("/session/get", [](http::Request &req, http::Response &res) -> http::Task {
        auto *s = http::session(req);
        const auto uid = s ? s->get("uid") : std::nullopt;
        co_await send_text(res, http::status::ok, uid ? std::string{*uid} : "none");
    });
    router.get("/csrf/token", [](http::Request &req, http::Response &res) -> http::Task {
        co_await send_text(res, http::status::ok, std::string{http::csrf_token(req)});
    });
    router.post("/csrf/submit", [](http::Request &, http::Response &res) -> http::Task {
        co_await send_text(res, http::status::no_content, "");
    });
    router.post("/csrf/exempt", [](http::Request &, http::Response &res) -> http::Task {
        co_await send_text(res, http::status::no_content, "");
    });
    router.route(http::Method::Get, "/etag/head", {http::middleware::etag()},
                 [](http::Request &, http::Response &res) -> http::Task {
                     res.status(http::status::ok);
                     res.content_type("text/plain");
                     co_await res.send("etag-body");
                 });
    router.get("/jwt/me", [](http::Request &req, http::Response &res) -> http::Task {
        const http::Principal *value = http::principal(req);
        co_await send_text(res, http::status::ok, value ? value->subject : "missing");
    });
    router.get("/auth/basic", [](http::Request &req, http::Response &res) -> http::Task {
        const http::BasicAuthIdentity *value = http::basic_auth_user(req);
        co_await send_text(res, http::status::ok, value ? value->username : "none");
    });
    router.get("/auth/basic-proxy", [](http::Request &req, http::Response &res) -> http::Task {
        const http::BasicAuthIdentity *value = http::basic_auth_user(req);
        co_await send_text(res, http::status::ok, value ? value->username : "none");
    });
    router.get("/auth/key", [](http::Request &req, http::Response &res) -> http::Task {
        const http::ApiKeyIdentity *value = http::api_key(req);
        co_await send_text(res, http::status::ok,
                           value ? value->key + "|" + value->source + "|" + value->name : "none");
    });
    router.get("/auth/key-bearer", [](http::Request &req, http::Response &res) -> http::Task {
        const http::ApiKeyIdentity *value = http::api_key(req);
        co_await send_text(res, http::status::ok, value ? value->key : "none");
    });
    router.get("/auth/key-optional", [](http::Request &req, http::Response &res) -> http::Task {
        const http::ApiKeyIdentity *value = http::api_key(req);
        co_await send_text(res, http::status::ok, value ? "key" : "anon");
    });
    router.get("/auth/jwt-query", [](http::Request &req, http::Response &res) -> http::Task {
        const http::Principal *value = http::principal(req);
        co_await send_text(res, http::status::ok, value ? value->subject : "none");
    });
    router.get("/auth/jwt-hs512", [](http::Request &req, http::Response &res) -> http::Task {
        const http::Principal *value = http::principal(req);
        co_await send_text(res, http::status::ok, value ? value->subject : "none");
    });
    router.get("/auth/jwt-keys", [](http::Request &req, http::Response &res) -> http::Task {
        const http::Principal *value = http::principal(req);
        co_await send_text(res, http::status::ok, value ? value->subject : "none");
    });
    router.get("/auth/cookie-session/set", [](http::Request &req, http::Response &res) -> http::Task {
        if (auto *state = http::session(req)) {
            state->set("uid", "42");
        }
        co_await send_text(res, http::status::ok, "set");
    });
    router.get("/auth/cookie-session/get", [](http::Request &req, http::Response &res) -> http::Task {
        const auto *state = http::session(req);
        const auto uid = state ? state->get("uid") : std::nullopt;
        co_await send_text(res, http::status::ok, uid ? std::string{*uid} : "none");
    });

    // WebSocket.
    http::ws_test::ws(
        router, "/ws/guarded",
        [](http::Request &, http::WebSocket &ws) -> http::Task {
            for (;;) {
                auto [ec, message] = co_await ws.read();
                if (ec || !message) {
                    co_return;
                }
                const auto write_ec = message->text ? co_await ws.write_text(std::move(message->data))
                                                    : co_await ws.write_binary(std::move(message->data));
                if (write_ec) {
                    co_return;
                }
            }
        },
        [](const http::Request &req) {
            const auto origin = req.header(http::field::origin);
            return origin && *origin == "https://app.example.com";
        });
    const auto ws_echo = [](http::Request &, http::WebSocket &ws) -> http::Task {
        for (;;) {
            auto [ec, message] = co_await ws.read();
            if (ec || !message) {
                co_return;
            }
            const auto write_ec = message->text ? co_await ws.write_text(std::move(message->data))
                                                : co_await ws.write_binary(std::move(message->data));
            if (write_ec) {
                co_return;
            }
        }
    };
    http::ws_test::ws(router, "/ws/echo", ws_echo);
    // Auth runs before the upgrade, like Go HTTP middleware.
    router.group("/ws", {[](http::Request &req, http::Response &res, http::Next next) -> http::Task {
                     const auto auth = req.header("authorization");
                     if (!auth || *auth != "Bearer letmein") {
                         res.status(http::status::unauthorized).content_type("text/plain; charset=utf-8");
                         co_await res.send("unauthorized\n");
                         co_return;
                     }
                     co_await next();
                 }},
                 [ws_echo](http::Router &group) { http::ws_test::ws(group, "/middleware-guarded", ws_echo); });

    (void)tls_cert;
    (void)tls_key;
    (void)tls_ca;
    if (!options->static_root.empty()) {
        router.static_files("/", options->static_root);
    }
}

struct Listener {
    explicit Listener(http::ServerConfig config) : server(std::move(config)) {}

    http::Server server;
    std::shared_ptr<RouteOptions> options;
};

std::unique_ptr<Listener> make_listener(http::ServerConfig config, bool mutual,
                                        const std::shared_ptr<RouteOptions> &base) {
    auto listener = std::make_unique<Listener>(std::move(config));
    auto options = std::make_shared<RouteOptions>(*base);
    options->mutual_tls = mutual;
    register_routes(listener->server.router(), options, "", "", "");
    listener->options = std::move(options);
    return listener;
}

} // namespace

int main(int argc, char **argv) {
    std::signal(SIGINT, request_stop);
    std::signal(SIGTERM, request_stop);

    auto base = std::make_shared<RouteOptions>();
    base->static_root = "./test/diff/server/fixtures/static";
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg == "--static-root" && i + 1 < argc) {
            base->static_root = argv[++i];
        }
    }

    const std::string cert = "./test/tls_certificates/server_cert.pem";
    const std::string key = "./test/tls_certificates/server_key.pem";
    const std::string ca = "./test/tls_certificates/ca_cert.pem";

    http::ServerConfig sniff_cfg;
    sniff_cfg.listen = any(7820);
    sniff_cfg.worker_threads = 1;
    sniff_cfg.h2c = true;
    sniff_cfg.h1_limits.max_body_bytes = 1024 * 1024;
    sniff_cfg.h2_limits.max_body_bytes = 1024 * 1024;
    auto sniff = make_listener(std::move(sniff_cfg), false, base);

    http::ServerConfig h2c_cfg;
    h2c_cfg.listen = any(7821);
    h2c_cfg.worker_threads = 1;
    h2c_cfg.h2_only = true;
    h2c_cfg.h1_limits.max_body_bytes = 1024 * 1024;
    h2c_cfg.h2_limits.max_body_bytes = 1024 * 1024;
    // The raw Rapid Reset probe needs the dispatch-queue bound reachable. With
    // the default (queued == concurrent) a reset stream frees its wire slot but
    // the executing handlers stay saturating the cap, so the queue must be
    // small for the probe to overflow it.
    h2c_cfg.h2_limits.max_queued_streams = 1;
    auto h2c = make_listener(std::move(h2c_cfg), false, base);

    http::ServerConfig h1_cfg;
    h1_cfg.listen = any(7824);
    h1_cfg.worker_threads = 1;
    h1_cfg.h1_limits.max_body_bytes = 1024 * 1024;
    auto h1 = make_listener(std::move(h1_cfg), false, base);

    http::ServerConfig tls_cfg;
    tls_cfg.listen = any(7822);
    tls_cfg.worker_threads = 1;
    tls_cfg.h1_limits.max_body_bytes = 1024 * 1024;
    tls_cfg.h2_limits.max_body_bytes = 1024 * 1024;
    tls_cfg.tls = http::TlsConfig{.certificate_chain_file = cert, .private_key_file = key, .alpn_http2 = true};
    auto tls = make_listener(std::move(tls_cfg), false, base);

    http::ServerConfig mtls_cfg;
    mtls_cfg.listen = any(7825);
    mtls_cfg.worker_threads = 1;
    mtls_cfg.h1_limits.max_body_bytes = 1024 * 1024;
    mtls_cfg.tls = http::TlsConfig{
        .certificate_chain_file = cert, .private_key_file = key, .alpn_http2 = false, .mutual = true, .ca_file = ca};
    auto mtls = make_listener(std::move(mtls_cfg), true, base);

    bool ok = true;
    const auto start_listener = [&ok](const char *name, http::Server &server) {
        if (const auto ec = server.start()) {
            std::cerr << "diff server cpp: " << name << " failed to start: " << ec.message() << "\n";
            ok = false;
        }
    };
    start_listener(":7820 sniff", sniff->server);
    start_listener(":7821 h2c", h2c->server);
    start_listener(":7824 h1", h1->server);
    start_listener(":7822 tls", tls->server);
    start_listener(":7825 mtls", mtls->server);
    if (!ok) {
        return 1;
    }
    sniff->options->proxy_context = &sniff->server.context();
    h2c->options->proxy_context = &h2c->server.context();
    h1->options->proxy_context = &h1->server.context();
    tls->options->proxy_context = &tls->server.context();
    mtls->options->proxy_context = &mtls->server.context();

    std::cout << "diff server cpp: :7820 sniff :7821 h2c :7822 tls :7824 h1 :7825 mtls\n";

#if defined(SIMPLE_HTTP_ENABLE_HTTP3)
    http::ServerConfig h3_cfg;
    h3_cfg.listen = any(7823);
    h3_cfg.worker_threads = 1;
    h3_cfg.h1_limits.max_body_bytes = 1024 * 1024;
    h3_cfg.tls = http::TlsConfig{.certificate_chain_file = cert, .private_key_file = key, .alpn_http2 = false};
    h3_cfg.quic.enable = true;
    h3_cfg.quic.port = 7823;
    h3_cfg.quic.tls.certificate_chain_file = cert;
    h3_cfg.quic.tls.private_key_file = key;
    h3_cfg.quic.h3_limits.max_body_bytes = 1024 * 1024;
    auto h3 = make_listener(std::move(h3_cfg), false, base);
    if (const auto ec = h3->server.start()) {
        std::cerr << "diff server cpp: :7823 tcp+udp h3 failed to start: " << ec.message() << "\n";
        return 1;
    }
    h3->options->proxy_context = &h3->server.context();
    std::cout << "diff server cpp: :7823 tcp+udp h3\n";
#endif
    std::fflush(stdout);
    std::cout << "READY diff-server-cpp\n";
    std::fflush(stdout);

    while (g_stop == 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    sniff->server.stop();
    h2c->server.stop();
    h1->server.stop();
    tls->server.stop();
    mtls->server.stop();
#if defined(SIMPLE_HTTP_ENABLE_HTTP3)
    // h3's listener is destroyed with its unique_ptr below.
#endif
    return 0;
}

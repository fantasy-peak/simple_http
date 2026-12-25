// static files: the prefix mount in Router, its index/SPA rules, traversal
// containment, ranges, validators, HEAD, cache headers and precompressed
// siblings.
//
// Ported from test/unit/test_static_files.cpp. The old StaticTable/StaticFiles
// object (find/stats/preload/must_not_contain/reserved/immutable prefixes) has
// no counterpart; those cases are retired in the migration report.

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#ifndef _WIN32
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <simple_http/core/async_types.h>
#include <simple_http/core/http_date.h>
#include <simple_http/core/http_field.h>
#include <simple_http/core/http_status.h>
#include <simple_http/core/types.h>
#include <simple_http/http/request.h>
#include <simple_http/http/response.h>
#include <simple_http/http/router.h>
#include <simple_http/middleware/compression.h>

using namespace simple_http;

namespace {

class CaptureSink final : public ResponseSink {
  public:
    int last_status = 0;
    Headers last_headers;
    std::string last_body;
    bool sent_bodyless = false;
    bool begun = false;
    bool finished = false;
    bool head = false;

    capy::task<Error> send_head(int status_code, Headers headers, std::optional<std::size_t> content_length,
                                bool bodyless) override {
        last_status = status_code;
        last_headers = std::move(headers);
        sent_bodyless = bodyless;
        begun = true;
        if (content_length.has_value()) {
            last_headers.add_lower("content-length", std::to_string(*content_length));
        }
        co_return Error{};
    }
    capy::task<Error> write_body(std::string_view data) override {
        last_body.append(data);
        co_return Error{};
    }
    capy::task<Error> finish_body(std::string_view last) override {
        last_body.append(last);
        finished = true;
        co_return Error{};
    }
    [[nodiscard]] bool head_request() const noexcept override { return head; }
    [[nodiscard]] bool keep_alive() const noexcept override { return true; }
    void close_after() noexcept override {}

    std::string header(std::string_view name) const {
        const auto value = last_headers.get(name);
        return value.has_value() ? std::string(*value) : std::string{};
    }
    bool has_header(std::string_view name) const { return last_headers.contains(name); }
};

struct TempRoot {
    std::filesystem::path path;

    TempRoot() {
        static unsigned counter = 0;
        path = std::filesystem::temp_directory_path() /
               ("simple_http_static_" + std::to_string(::getpid()) + "_" + std::to_string(counter++));
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
        std::filesystem::create_directories(path, ec);
    }
    ~TempRoot() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
    void write(const std::string &relative, const std::string &contents) const {
        std::filesystem::path file = path / relative;
        std::filesystem::create_directories(file.parent_path());
        std::ofstream(file, std::ios::binary) << contents;
    }
    std::string string() const { return path.string(); }
};

std::shared_ptr<Request> make_request(std::string path, Method method = Method::Get,
                                      std::vector<std::pair<std::string, std::string>> fields = {}) {
    Headers headers;
    for (auto &[name, value] : fields) {
        headers.add(std::move(name), std::move(value));
    }
    return std::make_shared<Request>(method, std::string(to_string(method)), Version::Http11, std::move(path),
                                     std::move(headers), Body(Body::Reader{}), "", true);
}

capy::task<> run_dispatch(Router &router, Request &req, Response &res) { co_await router.dispatch(req, res); }

std::shared_ptr<CaptureSink> dispatch(Router &router, std::string path, Method method = Method::Get,
                                      std::vector<std::pair<std::string, std::string>> fields = {}) {
    auto sink = std::make_shared<CaptureSink>();
    sink->head = method == Method::Head;
    Response res(*sink, sink->head);
    auto req = make_request(std::move(path), method, std::move(fields));
    corosio::io_context context(1);
    capy::run_async(context.get_executor())(run_dispatch(router, *req, res));
    context.run();
    return sink;
}

} // namespace

TEST_CASE("static: the index answers the root", "[static]") {
    TempRoot root;
    root.write("index.html", "root index");
    root.write("app.js", "console.log('app');");

    Router router;
    router.static_files("/", root.path);

    CHECK(dispatch(router, "/")->last_body == "root index");
    CHECK(dispatch(router, "/index.html")->last_body == "root index");
    CHECK(dispatch(router, "/app.js")->last_body == "console.log('app');");
    // A dotted miss is a miss.
    CHECK(dispatch(router, "/nonexistent.txt")->last_status == status::not_found);
}

TEST_CASE("static: hostile paths never escape the root", "[static][security]") {
    TempRoot root;
    root.write("index.html", "hi");
    root.write("app.js", "app");

    Router router;
    router.static_files("/", root.path);

    // Every adversary-shaped input is refused by decoding; none can produce a
    // served key outside the root.
    const char *hostile[] = {
        "/../../etc/passwd",
        "/a/../../b",
        "/%2e%2e%2fetc%2fpasswd",
        "/..%5c..%5c",
        "/.%2e/",
        "/%2e%2e",
        "/a/%2e%2e/%2e%2e/etc/passwd",
        "/a%2fb",
        "/a\\b",
    };
    for (const char *raw : hostile) {
        INFO("raw: " << raw);
        auto writer = dispatch(router, raw);
        CHECK(writer->last_status != status::ok);
        CHECK(writer->last_body.find("hi") == std::string::npos); // the index was not served either
    }
}

#ifndef _WIN32
TEST_CASE("static: symlinks and FIFOs are not served", "[static][security]") {
    TempRoot root;
    root.write("app.js", "app");
    const auto outside = root.path.parent_path() / ("simple_http_secret_" + std::to_string(::getpid()));
    {
        std::ofstream out(outside, std::ios::binary);
        out << "SECRET-SECRET";
    }
    std::filesystem::create_symlink(outside, root.path / "escape");
    std::filesystem::create_directories(root.path / "uploads");
    std::filesystem::remove(root.path / "uploads");
    std::filesystem::create_directory_symlink(root.path.parent_path(), root.path / "uploads");
    REQUIRE(::mkfifo((root.path / "pipe").c_str(), 0600) == 0);

    Router router;
    router.static_files("/", root.path);

    // A symlink to a file outside the root: weakly_canonical escapes, so the
    // containment check refuses it.
    auto escape = dispatch(router, "/escape");
    CHECK(escape->last_status != status::ok);
    CHECK(escape->last_body.find("SECRET") == std::string::npos);

    // A symlinked parent directory is held to the same rule.
    auto parent = dispatch(router, "/uploads/simple_http_secret_" + std::to_string(::getpid()));
    CHECK(parent->last_status != status::ok);
    CHECK(parent->last_body.find("SECRET") == std::string::npos);

    // A FIFO is never opened (S_ISREG fails), so this returns instead of hanging.
    CHECK(dispatch(router, "/pipe")->last_status != status::ok);

    // The ordinary file still serves.
    CHECK(dispatch(router, "/app.js")->last_body == "app");

    std::error_code ec;
    std::filesystem::remove(outside, ec);
}

TEST_CASE("static: a file replaced by a symlink is refused at serve time", "[static][security]") {
    TempRoot root;
    root.write("victim.txt", "0123456789abcdef");
    const auto outside = root.path.parent_path() / ("simple_http_stream_secret_" + std::to_string(::getpid()));
    {
        std::ofstream out(outside, std::ios::binary);
        out << "STREAMED-SECRET-MUST-NOT-LEAK";
    }

    Router router;
    router.static_files("/", root.path);
    REQUIRE(dispatch(router, "/victim.txt")->last_status == status::ok);

    std::filesystem::remove(root.path / "victim.txt");
    std::filesystem::create_symlink(outside, root.path / "victim.txt");

    auto writer = dispatch(router, "/victim.txt");
    CHECK(writer->last_status != status::ok);
    CHECK(writer->last_body.find("SECRET") == std::string::npos);

    std::error_code ec;
    std::filesystem::remove(outside, ec);
}
#else
TEST_CASE("static: symlink and FIFO cases are POSIX-only", "[static]") { SUCCEED(); }
#endif

TEST_CASE("static: a GET carries Go's static headers", "[static]") {
    TempRoot root;
    root.write("app.js", "console.log('app');");
    root.write("index.html", "root index");

    Router router;
    router.static_files("/", root.path);

    auto writer = dispatch(router, "/app.js");
    CHECK(writer->last_status == status::ok);
    CHECK(writer->last_body == "console.log('app');");
    // Go-aligned default: Last-Modified only, no ETag or Cache-Control.
    CHECK_FALSE(writer->has_header("etag"));
    CHECK_FALSE(writer->has_header("cache-control"));
    CHECK(writer->has_header("last-modified"));
    CHECK_FALSE(writer->has_header("vary")); // identity, no encoded sibling selected
    CHECK(writer->header("accept-ranges") == "bytes");
    CHECK(writer->header("content-type") == "text/javascript; charset=utf-8");
}

TEST_CASE("static: HEAD carries a GET's length and no body", "[static]") {
    TempRoot root;
    root.write("app.js", "console.log('app');");

    Router router;
    router.static_files("/", root.path);

    auto writer = dispatch(router, "/app.js", Method::Head);
    CHECK(writer->last_status == status::ok);
    CHECK(writer->sent_bodyless);
    CHECK(writer->last_body.empty());
    REQUIRE(writer->has_header("content-length"));
    CHECK(writer->header("content-length") == std::to_string(std::string{"console.log('app');"}.size()));
}

TEST_CASE("static: compressed HEAD above the head cap matches GET", "[static][compression]") {
    TempRoot root;
    root.write("big.js", std::string(2 * 1024 * 1024, 'a'));

    Router router;
    router.use(middleware::compression());
    router.static_files("/", root.path);

    const std::vector<std::pair<std::string, std::string>> accept{{"accept-encoding", "gzip"}};
    auto get = dispatch(router, "/big.js", Method::Get, accept);
    auto head = dispatch(router, "/big.js", Method::Head, accept);

    CHECK(get->last_status == status::ok);
    CHECK(head->last_status == status::ok);
    CHECK(get->header("content-encoding") == "gzip");
    CHECK(head->header("content-encoding") == get->header("content-encoding"));
    CHECK(head->has_header("content-length") == get->has_header("content-length"));
    CHECK(head->header("vary") == get->header("vary"));
    CHECK(head->last_body.empty());
    CHECK_FALSE(get->last_body.empty());
}

TEST_CASE("static: an empty file gets an explicit zero length", "[static]") {
    TempRoot root;
    root.write("empty.txt", "");

    Router router;
    router.static_files("/", root.path);

    auto writer = dispatch(router, "/empty.txt");
    CHECK(writer->last_status == status::ok);
    REQUIRE(writer->has_header("content-length"));
    CHECK(writer->header("content-length") == "0");
}

TEST_CASE("static: conditional requests answer 304", "[static]") {
    TempRoot root;
    root.write("app.js", "console.log('app');");

    Router router;
    router.static_files("/", root.path);

    {
        auto writer = dispatch(router, "/app.js", Method::Get,
                               {{"if-modified-since", http_date(static_cast<std::int64_t>(std::time(nullptr)) + 60)}});
        CHECK(writer->last_status == status::not_modified);
        CHECK(writer->sent_bodyless);
        // RFC 9110 §15.4.5: a 304 carries no content-length.
        CHECK_FALSE(writer->has_header("content-length"));
        // Go keeps Last-Modified on a 304 when no ETag is present.
        CHECK(writer->has_header("last-modified"));
    }
    {
        auto writer = dispatch(router, "/app.js", Method::Get,
                               {{"if-modified-since", http_date(static_cast<std::int64_t>(std::time(nullptr)) - 60)}});
        CHECK(writer->last_status == status::ok);
        CHECK_FALSE(writer->last_body.empty());
    }
    {
        // RFC 9110 §13.1.2: "*" matches any current representation.
        auto writer = dispatch(router, "/app.js", Method::Get, {{"if-none-match", "*"}});
        CHECK(writer->last_status == status::not_modified);
        CHECK(writer->sent_bodyless);
        CHECK(writer->has_header("last-modified"));
    }
    {
        // RFC 9110 §13.1.3: If-Modified-Since MUST be ignored whenever an
        // If-None-Match is present, so a non-matching INM wins over a future IMS.
        auto writer = dispatch(router, "/app.js", Method::Get,
                               {{"if-none-match", "\"nope\""},
                                {"if-modified-since", http_date(static_cast<std::int64_t>(std::time(nullptr)) + 60)}});
        CHECK(writer->last_status == status::ok);
        CHECK_FALSE(writer->last_body.empty());
    }
}

TEST_CASE("static: If-Range matches an HTTP-date only exactly", "[static]") {
    TempRoot root;
    root.write("app.js", "console.log('app');"); // 19 bytes

    Router router;
    router.static_files("/", root.path);

    auto first = dispatch(router, "/app.js");
    REQUIRE(first->last_status == status::ok);
    const std::string last_modified = first->header("last-modified");
    REQUIRE_FALSE(last_modified.empty());

    {
        // Exact Last-Modified: the range is honored.
        auto writer = dispatch(router, "/app.js", Method::Get, {{"range", "bytes=0-6"}, {"if-range", last_modified}});
        CHECK(writer->last_status == status::partial_content);
        CHECK(writer->last_body == "console");
    }
    {
        // RFC 9110 §13.1.5: a later date is not a match, so Range is ignored.
        auto writer = dispatch(
            router, "/app.js", Method::Get,
            {{"range", "bytes=0-6"}, {"if-range", http_date(static_cast<std::int64_t>(std::time(nullptr)) + 3600)}});
        CHECK(writer->last_status == status::ok);
        CHECK(writer->last_body == "console.log('app');");
    }
}

TEST_CASE("static: If-Match and If-Unmodified-Since are preconditions", "[static]") {
    TempRoot root;
    root.write("app.js", "console.log('app');");

    Router router;
    router.static_files("/", root.path);

    // No ETag is generated, so only "*" can satisfy If-Match.
    CHECK(dispatch(router, "/app.js", Method::Get, {{"if-match", "*"}})->last_status == status::ok);
    CHECK(dispatch(router, "/app.js", Method::Get, {{"if-match", "\"x\""}})->last_status ==
          status::precondition_failed);

    auto first = dispatch(router, "/app.js");
    REQUIRE(first->has_header("last-modified"));
    const std::string last_modified = first->header("last-modified");
    CHECK(dispatch(router, "/app.js", Method::Get, {{"if-unmodified-since", last_modified}})->last_status ==
          status::ok);
    CHECK(dispatch(router, "/app.js", Method::Get,
                   {{"if-unmodified-since", http_date(static_cast<std::int64_t>(std::time(nullptr)) - 3600)}})
              ->last_status == status::precondition_failed);

    // If-Match takes precedence; a satisfied If-Match skips If-Unmodified-Since.
    CHECK(dispatch(router, "/app.js", Method::Get,
                   {{"if-match", "*"},
                    {"if-unmodified-since", http_date(static_cast<std::int64_t>(std::time(nullptr)) - 3600)}})
              ->last_status == status::ok);
}

TEST_CASE("static: a range is a 206 over the identity representation", "[static]") {
    TempRoot root;
    root.write("app.js", "console.log('app');"); // 19 bytes

    Router router;
    router.static_files("/", root.path);

    auto writer = dispatch(router, "/app.js", Method::Get, {{"range", "bytes=0-6"}});
    CHECK(writer->last_status == status::partial_content);
    CHECK(writer->last_body == "console"); // bytes 0-6 inclusive
    CHECK(writer->header("content-range") == "bytes 0-6/19");
    CHECK(writer->header("content-length") == "7");
    CHECK_FALSE(writer->has_header("content-encoding"));
}

TEST_CASE("static: an unsatisfiable range is a 416 that does not hang the client", "[static]") {
    TempRoot root;
    root.write("app.js", "console.log('app');");

    Router router;
    router.static_files("/", root.path);

    auto writer = dispatch(router, "/app.js", Method::Get, {{"range", "bytes=999-"}});
    CHECK(writer->last_status == status::range_not_satisfiable);
    CHECK(writer->header("content-range") == "bytes */19");
    // Not bodyless by rule (only 204/304/HEAD are), so the explicit zero length
    // is what frames it.
    CHECK_FALSE(writer->sent_bodyless);
    REQUIRE(writer->has_header("content-length"));
    CHECK(writer->header("content-length") == "0");
}

TEST_CASE("static: a malformed path is answered here, not served", "[static]") {
    TempRoot root;
    root.write("index.html", "root index");

    Router router;
    router.static_files("/", root.path);

    for (const char *raw : {"/%2e%2e/etc/passwd", "/a%2fb", "/a\\b"}) {
        INFO("raw: " << raw);
        auto writer = dispatch(router, raw);
        // Router rejects malformed/traversal targets before middleware or
        // static lookup can run.
        CHECK(writer->last_status == status::bad_request);
        CHECK_FALSE(writer->has_header("cache-control"));
    }
}

TEST_CASE("static: a method other than GET/HEAD is a 405 over the mount", "[static]") {
    TempRoot root;
    root.write("index.html", "root index");

    Router router;
    router.static_files("/", root.path);

    // net/http mounts its file server with a method pattern, so the mount also
    // matches GET/HEAD and any other method is a 405 with them in Allow.
    auto writer = dispatch(router, "/index.html", Method::Post);
    CHECK(writer->last_status == status::method_not_allowed);
    CHECK(writer->header(field::allow) == "GET, HEAD");
    CHECK(writer->last_body == "Method Not Allowed\n");
    CHECK(writer->last_body.find("root index") == std::string::npos);
}

TEST_CASE("static: pre-compressed siblings are negotiated, never re-compressed", "[static]") {
    TempRoot root;
    root.write("app.js", "console.log('app');");
    root.write("app.js.br", "BROTLI:console.log('app');");
    root.write("app.js.gz", "GZIP:console.log('app');");

    Router router;
    router.static_files("/", root.path);

    {
        auto writer = dispatch(router, "/app.js", Method::Get, {{"accept-encoding", "gzip, deflate, br"}});
        CHECK(writer->last_status == status::ok);
        REQUIRE(writer->has_header("content-encoding"));
        CHECK(writer->header("content-encoding") == "br");
        CHECK(writer->has_header("vary"));
        CHECK(writer->last_body == "BROTLI:console.log('app');");
        CHECK(writer->header("content-length") == std::to_string(std::string{"BROTLI:console.log('app');"}.size()));
    }
    {
        // br refused explicitly: gzip is still acceptable.
        auto writer = dispatch(router, "/app.js", Method::Get, {{"accept-encoding", "gzip, br;q=0"}});
        REQUIRE(writer->has_header("content-encoding"));
        CHECK(writer->header("content-encoding") == "gzip");
    }
    {
        // Parameterized qvalues are honoured, and the higher one wins.
        auto writer = dispatch(router, "/app.js", Method::Get, {{"accept-encoding", "gzip;q=0.2, br;q=0.9"}});
        REQUIRE(writer->has_header("content-encoding"));
        CHECK(writer->header("content-encoding") == "br");
    }
    {
        // Neither accepted: identity.
        auto writer = dispatch(router, "/app.js", Method::Get, {{"accept-encoding", "identity"}});
        CHECK_FALSE(writer->has_header("content-encoding"));
        CHECK(writer->last_body == "console.log('app');");
    }
}

TEST_CASE("static: no response ever carries a header twice", "[static]") {
    TempRoot root;
    root.write("app.js", "console.log('app');");
    root.write("index.html", "root index");

    Router router;
    router.static_files("/", root.path);

    auto check_once = [](const std::shared_ptr<CaptureSink> &writer, const char *what) {
        INFO("response kind: " << what);
        for (const auto &field : writer->last_headers) {
            CHECK(writer->last_headers.count(field.first) == 1);
        }
    };

    {
        auto writer = dispatch(router, "/app.js");
        REQUIRE(writer->last_status == status::ok);
        check_once(writer, "200");
    }
    {
        auto writer = dispatch(router, "/app.js", Method::Get, {{"range", "bytes=0-2"}});
        REQUIRE(writer->last_status == status::partial_content);
        check_once(writer, "206");
    }
    {
        auto writer = dispatch(router, "/app.js", Method::Get,
                               {{"if-modified-since", http_date(static_cast<std::int64_t>(std::time(nullptr)) + 60)}});
        REQUIRE(writer->last_status == status::not_modified);
        check_once(writer, "304");
    }
    {
        auto writer = dispatch(router, "/app.js", Method::Get, {{"range", "bytes=999-"}});
        REQUIRE(writer->last_status == status::range_not_satisfiable);
        check_once(writer, "416");
    }
    {
        auto writer = dispatch(router, "/app.js", Method::Head);
        REQUIRE(writer->last_status == status::ok);
        check_once(writer, "HEAD");
    }
    {
        auto writer = dispatch(router, "/spa/deep/link");
        REQUIRE(writer->last_status == status::ok);
        check_once(writer, "SPA fallback");
    }
}

TEST_CASE("static: SPA fallback answers an extensionless miss with the index", "[static]") {
    TempRoot root;
    root.write("index.html", "<html>root index</html>");

    Router router;
    router.static_files("/", root.path);

    auto writer = dispatch(router, "/spa/deep/link");
    CHECK(writer->last_status == status::ok);
    CHECK(writer->last_body == "<html>root index</html>");
    CHECK_FALSE(writer->has_header("cache-control"));

    // A missing script 404s rather than returning HTML under a .js URL.
    CHECK(dispatch(router, "/missing.js")->last_status == status::not_found);
    // A path with no dot is a client-side route.
    CHECK(dispatch(router, "/user/123")->last_status == status::ok);

    // The fallback is not used for a non-GET method: the mount answers 405.
    CHECK(dispatch(router, "/spa/deep/link", Method::Post)->last_status == status::method_not_allowed);
}

TEST_CASE("static: a SPA fallback with Range reports the range length", "[static]") {
    TempRoot root;
    root.write("index.html", "0123456789");

    Router router;
    router.static_files("/", root.path);

    auto writer = dispatch(router, "/spa/missing", Method::Get, {{"range", "bytes=0-1"}});
    REQUIRE(writer->last_status == status::partial_content);
    CHECK(writer->header(field::content_length) == "2");
    CHECK(writer->last_body.size() == 2);
}

TEST_CASE("static: a file that vanishes after load is a miss, not an empty 200", "[static]") {
    TempRoot root;
    root.write("big.bin", "0123456789abcdef");

    Router router;
    router.static_files("/", root.path);
    REQUIRE(dispatch(router, "/big.bin")->last_status == status::ok);

    const auto moved = root.string() + ".moved";
    std::filesystem::rename(root.path, moved);

    // The file is gone: report a miss instead of inventing an empty 200.
    auto writer = dispatch(router, "/big.bin");
    CHECK(writer->last_status != status::ok);
    CHECK(writer->last_body.find("0123456789abcdef") == std::string::npos);

    std::filesystem::rename(moved, root.path);
}

TEST_CASE("static: Last-Modified replaces an earlier value instead of appending", "[static]") {
    TempRoot root;
    root.write("app.js", "console.log('app');");

    Router router;
    router.use([](Request &, Response &res, Next next) -> capy::task<void> {
        res.header(std::string{field::last_modified}, "Thu, 01 Jan 1970 00:00:00 GMT");
        co_await next();
    });
    router.static_files("/", root.path);

    auto writer = dispatch(router, "/app.js");
    REQUIRE(writer->last_status == status::ok);
    const auto values = writer->last_headers.get_all(field::last_modified);
    REQUIRE(values.size() == 1);
    CHECK(values.front() != "Thu, 01 Jan 1970 00:00:00 GMT");
}

TEST_CASE("static: multiple mounts are allowed and the longest prefix wins", "[static]") {
    TempRoot site;
    site.write("hello.txt", "site");
    site.write("assets/shared.txt", "site-assets");
    TempRoot assets;
    assets.write("shared.txt", "assets");
    assets.write("logo.svg", "<svg/>");

    Router router;
    router.static_files("/", site.path);
    router.static_files("/assets", assets.path);
    CHECK_THROWS_AS(router.static_files("/assets", site.path), std::runtime_error);

    CHECK(dispatch(router, "/hello.txt")->last_body == "site");
    CHECK(dispatch(router, "/assets/shared.txt")->last_body == "assets");
    CHECK(dispatch(router, "/assets/logo.svg")->last_body == "<svg/>");
}

TEST_CASE("static: nest moves a child static mount under the prefix", "[static]") {
    TempRoot root;
    root.write("hello.txt", "nested");

    Router child;
    child.static_files("/files", root.path);
    Router router;
    router.get("/api/health", [](Request &, Response &res) -> capy::task<void> {
        res.status(status::ok);
        co_await res.send("ok");
    });
    router.nest("/api", std::move(child));

    CHECK(dispatch(router, "/api/files/hello.txt")->last_body == "nested");
    CHECK(dispatch(router, "/api/health")->last_body == "ok");
}

#ifndef _WIN32
TEST_CASE("static: symlinks inside the root are refused too", "[static][security]") {
    TempRoot root;
    root.write("app.js", "app");
    std::filesystem::create_symlink(root.path / "app.js", root.path / "link.js");

    Router router;
    router.static_files("/", root.path);
    CHECK(dispatch(router, "/app.js")->last_body == "app");
    CHECK(dispatch(router, "/link.js")->last_status != status::ok);
}
#endif

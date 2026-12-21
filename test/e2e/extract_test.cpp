// End-to-end test for typed extraction / validation on the coroutine-native
// HTTP/1.1 server slice. A raw POSIX client drives a real server so body
// framing, status codes and the JSON error envelope are exercised end to end.

#include <simple_http.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace coro = simple_http;

// --- request / response shapes ---------------------------------------------
//
// These live at namespace scope (not in an anonymous namespace): glaze derives
// aggregate field names from the type's mangled name, which requires external
// linkage.

struct UserPath {
    std::string id;
    std::int64_t count{};
};

struct SearchQuery {
    std::string q;
    std::int64_t page{};
};

struct CreateUser {
    std::string name;
    std::int64_t age{};
};

struct FormInput {
    std::string name;
    std::int64_t age{};
};

struct AppState {
    int value{};
};

namespace {

// --- raw HTTP/1.1 client ----------------------------------------------------

int connect_to(std::uint16_t port) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return -1;
    }
    timeval timeout{2, 0};
    (void)::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    (void)::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    (void)::inet_pton(AF_INET, "127.0.0.1", &address.sin_addr);
    if (::connect(fd, reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}

bool send_all(int fd, std::string_view data) {
    while (!data.empty()) {
        const ssize_t n = ::send(fd, data.data(), data.size(), 0);
        if (n <= 0) {
            return false;
        }
        data.remove_prefix(static_cast<std::size_t>(n));
    }
    return true;
}

struct ClientResponse {
    int status = 0;
    std::string headers;
    std::string body;
};

bool read_more(int fd, std::string &buffer) {
    char chunk[4096];
    const ssize_t n = ::recv(fd, chunk, sizeof(chunk), 0);
    if (n <= 0) {
        return false;
    }
    buffer.append(chunk, static_cast<std::size_t>(n));
    return true;
}

std::string lower(std::string_view text) {
    std::string out(text);
    for (char &c : out) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    return out;
}

std::optional<std::size_t> content_length(std::string_view headers) {
    const std::string lowered = lower(headers);
    const std::size_t pos = lowered.find("content-length:");
    if (pos == std::string::npos) {
        return std::nullopt;
    }
    const std::size_t begin = pos + std::string_view("content-length:").size();
    const std::size_t end = lowered.find("\r\n", begin);
    return static_cast<std::size_t>(std::stoul(lowered.substr(begin, end - begin)));
}

bool chunked(std::string_view headers) {
    return lower(headers).find("transfer-encoding: chunked") != std::string::npos;
}

bool read_response(int fd, bool expect_body, ClientResponse &response) {
    response = ClientResponse{};
    std::string buffer;
    std::size_t header_end = std::string::npos;
    while (header_end == std::string::npos) {
        header_end = buffer.find("\r\n\r\n");
        if (header_end != std::string::npos) {
            break;
        }
        if (!read_more(fd, buffer)) {
            return false;
        }
    }

    response.headers = buffer.substr(0, header_end + 2);
    const std::size_t space = response.headers.find(' ');
    if (space == std::string::npos) {
        return false;
    }
    response.status = std::stoi(response.headers.substr(space + 1, 3));

    std::string rest = buffer.substr(header_end + 4);
    if (!expect_body) {
        response.body = std::move(rest);
        return true;
    }

    if (chunked(response.headers)) {
        for (;;) {
            const std::size_t line_end = rest.find("\r\n");
            if (line_end == std::string::npos) {
                if (!read_more(fd, rest)) {
                    return false;
                }
                continue;
            }
            const std::size_t size = std::stoul(rest.substr(0, line_end), nullptr, 16);
            if (size == 0) {
                return true;
            }
            while (rest.size() < line_end + 2 + size + 2) {
                if (!read_more(fd, rest)) {
                    return false;
                }
            }
            response.body.append(rest.substr(line_end + 2, size));
            rest.erase(0, line_end + 2 + size + 2);
        }
    }

    const auto length = content_length(response.headers);
    if (!length.has_value()) {
        response.body = std::move(rest);
        char chunk[4096];
        for (;;) {
            const ssize_t n = ::recv(fd, chunk, sizeof(chunk), 0);
            if (n <= 0) {
                return true;
            }
            response.body.append(chunk, static_cast<std::size_t>(n));
        }
    }

    while (rest.size() < *length) {
        if (!read_more(fd, rest)) {
            return false;
        }
    }
    response.body = rest.substr(0, *length);
    return true;
}

bool exchange(std::uint16_t port, std::string_view request, bool expect_body, ClientResponse &response) {
    const int fd = connect_to(port);
    if (fd < 0) {
        return false;
    }
    const bool ok = send_all(fd, request) && read_response(fd, expect_body, response);
    ::close(fd);
    return ok;
}

int failures = 0;

void check(bool condition, const char *name) {
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", name);
        ++failures;
    } else {
        std::printf("PASS: %s\n", name);
    }
}

bool contains(std::string_view haystack, std::string_view needle) {
    return haystack.find(needle) != std::string_view::npos;
}

} // namespace

template <> struct simple_http::Validator<CreateUser> {
    static simple_http::ValidationResult validate(const CreateUser &user) {
        simple_http::ValidationResult result;
        simple_http::push_if(result.errors, simple_http::required_field("name", !user.name.empty()));
        simple_http::push_if(result.errors, simple_http::range("age", user.age, std::int64_t{1}, std::int64_t{150}));
        return result;
    }
};

namespace {

std::string json_post(std::string_view path, std::string_view content_type, std::string_view body) {
    std::string request = "POST ";
    request += path;
    request += " HTTP/1.1\r\nHost: test\r\nConnection: close\r\nContent-Type: ";
    request += content_type;
    request += "\r\nContent-Length: ";
    request += std::to_string(body.size());
    request += "\r\n\r\n";
    request += body;
    return request;
}

std::string get(std::string_view path, std::string extra_headers = {}) {
    std::string request = "GET ";
    request += path;
    request += " HTTP/1.1\r\nHost: test\r\nConnection: close\r\n";
    request += extra_headers;
    request += "\r\n";
    return request;
}

} // namespace

int main() {
    coro::Server server;
    auto &router = server.router();

    // Publishes application state for the State extractor only when the probe
    // asks for it, so the missing-state path is reachable too.
    router.use([](coro::Request &req, coro::Response &, coro::Next next) -> coro::Task {
        if (req.header("x-app-state")) {
            req.set_request_state(std::make_shared<AppState>(AppState{42}));
        }
        co_await next();
    });

    router
        .get("/users/{id}/orders/{count}", coro::extract<coro::Path<UserPath>>([](const UserPath &path, coro::Request &,
                                                                                  coro::Response &res) -> coro::Task {
                 co_await res.send("id=" + path.id + " count=" + std::to_string(path.count));
             }))
        .get("/search", coro::extract<coro::Query<SearchQuery>>(
                            [](const SearchQuery &query, coro::Request &, coro::Response &res) -> coro::Task {
                                co_await res.send("q=" + query.q + " page=" + std::to_string(query.page));
                            }))
        .post("/json", coro::extract<coro::Json<CreateUser>>(
                           [](CreateUser user, coro::Request &, coro::Response &res) -> coro::Task {
                               co_await res.send("name=" + user.name + " age=" + std::to_string(user.age));
                           }))
        .post("/validate", coro::extract<coro::Valid<coro::Json<CreateUser>>>(
                               [](const CreateUser &user, coro::Request &, coro::Response &res) -> coro::Task {
                                   co_await res.send("valid:" + user.name);
                               }))
        .get("/state", coro::extract<coro::State<AppState>>(
                           [](std::shared_ptr<AppState> state, coro::Request &, coro::Response &res) -> coro::Task {
                               co_await res.send("state=" + std::to_string(state->value));
                           }))
        .get("/header", coro::extract<coro::Header<std::int64_t, "x-page">>(
                            [](std::int64_t page, coro::Request &, coro::Response &res) -> coro::Task {
                                co_await res.send("page=" + std::to_string(page));
                            }))
        .post("/form", coro::extract<coro::Form<FormInput>>(
                           [](FormInput input, coro::Request &, coro::Response &res) -> coro::Task {
                               co_await res.send("name=" + input.name + " age=" + std::to_string(input.age));
                           }));

    if (auto ec = server.start()) {
        std::fprintf(stderr, "server start failed: %s\n", ec.message().c_str());
        return 1;
    }
    const std::uint16_t port = server.port();

    ClientResponse response;

    check(exchange(port, get("/users/abc/orders/7"), true, response) && response.status == 200 &&
              response.body == "id=abc count=7",
          "path parameters extract by field name");

    check(exchange(port, get("/users/abc/orders/xyz"), true, response) && response.status == 400 &&
              contains(response.body, "\"code\":\"invalid_path\""),
          "unparsable path parameter is a 400");

    check(exchange(port, get("/search?q=hello+world&page=3"), true, response) && response.status == 200 &&
              response.body == "q=hello world page=3",
          "query parameters decode '+' and parse integers");

    check(exchange(port, get("/search?q=hello"), true, response) && response.status == 400 &&
              contains(response.body, "\"code\":\"invalid_query\""),
          "missing query field is a 400");

    check(exchange(port, json_post("/json", "application/json", R"({"name":"alice","age":30})"), true, response) &&
              response.status == 200 && response.body == "name=alice age=30",
          "JSON body extracts");

    check(exchange(port, json_post("/json", "application/json", R"({"name":)"), true, response) &&
              response.status == 400 && contains(response.body, "\"code\":\"invalid_json\"") &&
              contains(response.body, "\"message\":\"malformed JSON request body\""),
          "malformed JSON is a 400 JSON error envelope");

    check(exchange(port, json_post("/validate", "application/json", R"({"name":"bob","age":40})"), true, response) &&
              response.status == 200 && response.body == "valid:bob",
          "valid request passes Validator");

    check(exchange(port, json_post("/validate", "application/json", R"({"name":"","age":200})"), true, response) &&
              response.status == 422 && contains(response.body, "\"code\":\"validation_failed\"") &&
              contains(response.body, "required") && contains(response.body, "range"),
          "validation failure is a 422 with field errors");

    check(exchange(port, get("/state", "X-App-State: 1\r\n"), true, response) && response.status == 200 &&
              response.body == "state=42",
          "state extractor receives app state");

    check(exchange(port, get("/state"), true, response) && response.status == 500 &&
              contains(response.body, "\"code\":\"state_missing\""),
          "missing app state is a 500");

    check(exchange(port, get("/header", "X-Page: 12\r\n"), true, response) && response.status == 200 &&
              response.body == "page=12",
          "header extractor parses a scalar");

    check(exchange(port, get("/header"), true, response) && response.status == 400 &&
              contains(response.body, "\"code\":\"missing_header\""),
          "missing header is a 400");

    check(exchange(port, json_post("/form", "application/x-www-form-urlencoded", "name=carol+smith&age=28"), true,
                   response) &&
              response.status == 200 && response.body == "name=carol smith age=28",
          "urlencoded form body extracts");

    server.stop();

    if (failures != 0) {
        std::fprintf(stderr, "%d coro extract test(s) FAILED\n", failures);
        return 1;
    }
    std::printf("coro extract tests PASSED\n");
    return 0;
}

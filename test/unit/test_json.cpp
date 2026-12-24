// proto/json: coroutine JSON read/write helpers (assertions preserved).

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>

#include <simple_http/core/async_types.h>
#include <simple_http/core/http_field.h>
#include <simple_http/core/http_status.h>
#include <simple_http/core/mime.h>
#include <simple_http/http/body.h>
#include <simple_http/http/json.h>
#include <simple_http/http/request.h>
#include <simple_http/http/response.h>

using namespace simple_http;

namespace json_types {

struct Pet {
    std::int64_t id{};
    std::string name;
};

} // namespace json_types

namespace {

using json_types::Pet;

Body body_from(std::string data) {
    auto state = std::make_shared<std::string>(std::move(data));
    auto sent = std::make_shared<bool>(false);
    return Body([state, sent]() -> capy::task<Result<ReadResult>> {
        if (*sent) {
            co_return Result<ReadResult>{Error{}, ReadResult::end()};
        }
        *sent = true;
        co_return Result<ReadResult>{Error{}, ReadResult::chunk(std::move(*state))};
    });
}

Request make_request(std::string body) {
    return Request(Method::Post, "POST", Version::Http11, "/pets", Headers{}, body_from(std::move(body)), "", false);
}

class CaptureSink final : public ResponseSink {
  public:
    int last_status = 0;
    Headers last_headers;
    std::string last_body;

    capy::task<Error> send_head(int status_code, Headers headers, std::optional<std::size_t> content_length,
                                bool) override {
        last_status = status_code;
        last_headers = std::move(headers);
        if (content_length.has_value()) {
            last_headers.add("content-length", std::to_string(*content_length));
        }
        co_return Error{};
    }
    capy::task<Error> write_body(std::string_view data) override {
        last_body.append(data);
        co_return Error{};
    }
    capy::task<Error> finish_body(std::string_view last) override {
        last_body.append(last);
        co_return Error{};
    }
    [[nodiscard]] bool head_request() const noexcept override { return false; }
    [[nodiscard]] bool keep_alive() const noexcept override { return true; }
    void close_after() noexcept override {}

    std::string header(std::string_view name) const {
        const auto value = last_headers.get(name);
        return value.has_value() ? std::string(*value) : std::string{};
    }
};

capy::task<> read_task(Request &req, std::optional<Result<Pet>> &out) {
    out = co_await async_read_json_body<Pet>(req);
    co_return;
}

std::optional<Result<Pet>> read_json(Request &req) {
    corosio::io_context context(1);
    std::optional<Result<Pet>> out;
    capy::run_async(context.get_executor())(read_task(req, out));
    context.run();
    return out;
}

capy::task<> write_task(Response &res, Error &ec) {
    ec = co_await async_write_json(res, Pet{3, "yuki"}, status::created);
    co_return;
}

} // namespace

TEST_CASE("proto/json: read_json_body parses a struct from the body", "[json]") {
    Request req = make_request(R"({"id":7,"name":"rex"})");
    auto pet = read_json(req);
    REQUIRE(pet.has_value());
    REQUIRE(!std::get<0>(*pet));
    CHECK(std::get<1>(*pet).id == 7);
    CHECK(std::get<1>(*pet).name == "rex");
}

TEST_CASE("proto/json: a malformed or type-mismatched body is std::unexpected", "[json]") {
    for (const char *bad : {R"({not json)", R"({"id":"seven","name":"x"})"}) {
        Request req = make_request(bad);
        auto pet = read_json(req);
        REQUIRE(pet.has_value());
        CHECK(static_cast<bool>(std::get<0>(*pet)));
    }
}

TEST_CASE("proto/json: write_json sends a one-shot JSON response", "[json]") {
    CaptureSink sink;
    Response res(sink, false);
    corosio::io_context context(1);
    Error ec;
    capy::run_async(context.get_executor())(write_task(res, ec));
    context.run();

    CHECK(!ec);
    CHECK(sink.last_status == status::created);
    CHECK(sink.header(field::content_type) == mime::app_json);
    CHECK(sink.last_body == R"({"id":3,"name":"yuki"})");
}

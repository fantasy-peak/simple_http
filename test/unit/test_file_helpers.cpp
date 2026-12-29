// Streaming file primitives: async_send_file and async_read_body_to_file.
// Ported from test/unit/test_file_helpers.cpp; SendFileOptions was replaced by
// the (content_type, ByteRange) signature and the request-level upload helper.

#include <catch2/catch_test_macros.hpp>

#include <cstddef>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <random>
#include <string>
#include <system_error>
#include <utility>

#include <simple_http/core/async_types.h>
#include <simple_http/core/http_field.h>
#include <simple_http/core/http_status.h>
#include <simple_http/http/conditional.h>
#include <simple_http/http/file_response.h>
#include <simple_http/http/request.h>
#include <simple_http/http/response.h>
#include <simple_http/http/upload.h>

#include "coro_test_support.h"

using namespace simple_http;
using namespace simple_http::coro_test;

namespace {

class TempDir {
  public:
    TempDir() {
        std::random_device nonce;
        m_path = std::filesystem::temp_directory_path() / ("simple_http_coro_" + std::to_string(nonce()));
        std::filesystem::create_directories(m_path);
    }
    ~TempDir() {
        std::error_code ignored;
        std::filesystem::remove_all(m_path, ignored);
    }
    TempDir(const TempDir &) = delete;
    TempDir &operator=(const TempDir &) = delete;

    [[nodiscard]] const std::filesystem::path &path() const noexcept { return m_path; }

    std::string write(std::string_view relative, std::string_view data) {
        const auto target = m_path / std::filesystem::path{relative};
        std::filesystem::create_directories(target.parent_path());
        std::ofstream out(target, std::ios::binary | std::ios::trunc);
        out.write(data.data(), static_cast<std::streamsize>(data.size()));
        return target.string();
    }

    [[nodiscard]] std::string file(std::string_view relative) const {
        return (m_path / std::filesystem::path{relative}).string();
    }

    [[nodiscard]] std::size_t entry_count() const {
        std::size_t count = 0;
        for (const auto &entry : std::filesystem::directory_iterator(m_path)) {
            (void)entry;
            ++count;
        }
        return count;
    }

  private:
    std::filesystem::path m_path;
};

std::string read_file(const std::string &path) {
    std::ifstream file{path, std::ios::binary};
    return {std::istreambuf_iterator<char>{file}, std::istreambuf_iterator<char>{}};
}

Error send_file(Response &res, const std::string &path, std::string content_type = {},
                std::optional<ByteRange> range = {}) {
    Error result;
    auto run_task_body_81 = [&]() -> Task {
        result = co_await async_send_file(res, path, std::move(content_type), range);
        co_return;
    };
    run_task(run_task_body_81());
    return result;
}

struct UploadResult {
    Error error;
    std::size_t written{0};
};

UploadResult upload(Request &req, const std::string &path, std::size_t max_bytes = 0) {
    UploadResult result;
    auto run_task_body_95 = [&]() -> Task {
        auto [ec, written] = co_await async_read_body_to_file(req, path, max_bytes);
        result.error = ec;
        result.written = written;
        co_return;
    };
    run_task(run_task_body_95());
    return result;
}

} // namespace

TEST_CASE("file: send_file streams content with a derived type and length", "[file]") {
    TempDir dir;
    const std::string path = dir.write("assets/a.txt", "hello file");

    CaptureSink sink;
    Response res(sink, false);
    const Error ec = send_file(res, path);

    CHECK_FALSE(ec);
    CHECK(sink.begun);
    CHECK(sink.finished);
    CHECK(sink.header(field::content_type) == "text/plain; charset=utf-8");
    CHECK(sink.header(field::content_length) == "10");
    CHECK(sink.header(field::accept_ranges) == "bytes");
    CHECK(sink.last_body == "hello file");
}

TEST_CASE("file: send_file errors before writing any head", "[file]") {
    TempDir dir;
    const std::string path = dir.write("a.txt", "hello file");

    {
        CaptureSink sink;
        Response res(sink, false);
        const Error ec = send_file(res, dir.file("missing.txt"));
        CHECK(ec == make_error_code(std::errc::no_such_file_or_directory));
        CHECK_FALSE(sink.begun);
        CHECK(sink.last_headers.empty());
        CHECK(sink.chunks.empty());
    }
    {
        // A directory is not a regular file.
        CaptureSink sink;
        Response res(sink, false);
        const Error ec = send_file(res, dir.path().string());
        CHECK(ec == make_error_code(std::errc::no_such_file_or_directory));
        CHECK_FALSE(sink.begun);
    }
    {
        // A range past the end is refused before the head.
        CaptureSink sink;
        Response res(sink, false);
        const Error ec = send_file(res, path, {}, ByteRange{2, 20});
        CHECK(ec == make_error_code(std::errc::invalid_argument));
        CHECK_FALSE(sink.begun);
        CHECK(sink.last_headers.empty());
    }
}

TEST_CASE("file: send_file honours a content-type override", "[file]") {
    TempDir dir;
    const std::string path = dir.write("a.txt", "hello file");

    CaptureSink sink;
    Response res(sink, false);
    const Error ec = send_file(res, path, "application/x-test");
    CHECK_FALSE(ec);
    CHECK(sink.header(field::content_type) == "application/x-test");
    CHECK(sink.header(field::content_length) == "10");
}

TEST_CASE("file: send_file streams a requested byte range", "[file]") {
    TempDir dir;
    const std::string path = dir.write("range.txt", "0123456789");

    CaptureSink sink;
    Response res(sink, false);
    const Error ec = send_file(res, path, {}, ByteRange{2, 4});
    CHECK_FALSE(ec);
    CHECK(sink.last_status == status::partial_content);
    CHECK(sink.last_body == "234");
    CHECK(sink.header(field::content_range) == "bytes 2-4/10");
    CHECK(sink.header(field::content_length) == "3");
    CHECK(sink.header(field::accept_ranges) == "bytes");
}

TEST_CASE("file: send_file answers HEAD without a body", "[file]") {
    TempDir dir;
    const std::string path = dir.write("a.txt", "hello file");

    CaptureSink sink;
    sink.head = true;
    Response res(sink, true);
    const Error ec = send_file(res, path);
    CHECK_FALSE(ec);

    CHECK(sink.sent_bodyless);
    CHECK(sink.last_body.empty());
    CHECK(sink.chunks.empty());
    // HEAD keeps the GET metadata, so a cache learns the size and type.
    CHECK(sink.header(field::content_type) == "text/plain; charset=utf-8");
    CHECK(sink.header(field::content_length) == "10");
}

TEST_CASE("file: read_body_to_file streams every chunk to disk", "[file]") {
    TempDir dir;
    const std::string path = dir.file("upload.bin");
    auto req = make_request("/up", Method::Post, {}, body_chunks({"hello ", "world"}));

    const UploadResult result = upload(*req, path);
    CHECK_FALSE(result.error);
    CHECK(result.written == 11);
    CHECK(read_file(path) == "hello world");
}

TEST_CASE("file: read_body_to_file caps the upload before it fills the disk", "[file]") {
    TempDir dir;
    const std::string path = dir.file("upload.bin");
    auto req = make_request("/up", Method::Post, {}, body_from("0123456789"));

    const UploadResult result = upload(*req, path, /*max_bytes=*/4);
    CHECK(result.error == make_error_code(std::errc::file_too_large));
    // The upload wrote to a temporary file, which is removed on failure; the
    // target is never created.
    CHECK_FALSE(std::filesystem::exists(path));
    CHECK(dir.entry_count() == 0);
}

TEST_CASE("file: a failed upload leaves an existing target untouched", "[file]") {
    TempDir dir;
    const std::string path = dir.write("upload.bin", "ORIGINAL-CONTENT");
    auto req = make_request("/up", Method::Post, {}, body_from("0123456789"));

    const UploadResult result = upload(*req, path, /*max_bytes=*/4);
    CHECK(result.error == make_error_code(std::errc::file_too_large));
    CHECK(read_file(path) == "ORIGINAL-CONTENT");
    // No temporary file is left behind.
    CHECK(dir.entry_count() == 1);
}

TEST_CASE("file: a read error removes the partial upload", "[file]") {
    TempDir dir;
    const std::string path = dir.file("upload.bin");
    auto req = make_request("/up", Method::Post, {}, body_then_error("partial", make_error_code(std::errc::io_error)));

    const UploadResult result = upload(*req, path);
    CHECK(result.error == make_error_code(std::errc::io_error));
    CHECK(result.written == 7);
    CHECK_FALSE(std::filesystem::exists(path));
    CHECK(dir.entry_count() == 0);
}

TEST_CASE("file: an empty body still creates the destination file", "[file]") {
    TempDir dir;
    const std::string path = dir.file("empty.bin");
    auto req = make_request("/up", Method::Post, {}, body_from(""));

    const UploadResult result = upload(*req, path);
    CHECK_FALSE(result.error);
    CHECK(result.written == 0);
    CHECK(std::filesystem::exists(path));
    CHECK(read_file(path).empty());
}

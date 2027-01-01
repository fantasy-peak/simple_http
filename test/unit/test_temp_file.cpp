// TempFile lifecycle: streaming writes, automatic cleanup and commit() moving
// the file to another directory (including across filesystems when the test
// runs from a mount different from the system temp directory).

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <random>
#include <string>
#include <system_error>

#include <simple_http/http/temp_file.h>

#include "coro_test_support.h"

using namespace simple_http;
using namespace simple_http::coro_test;

TEST_CASE("http/temp_file: commit moves the file into another directory", "[temp_file]") {
    std::random_device rd;
    const auto destination =
        std::filesystem::current_path() / ("simple_http-tempfile-commit-" + std::to_string(rd()) + ".bin");
    const std::string destination_str = destination.string();

    std::string source_path;
    std::string commit_error;
    auto task = [&]() -> Task {
        auto [create_ec, file] = co_await TempFile::create("upload", "a.txt", "text/plain");
        REQUIRE_FALSE(create_ec);
        source_path = std::string{file.path()};
        const auto write_ec = co_await file.write("commit-body");
        CHECK_FALSE(write_ec);
        if (const auto ec = file.commit(destination_str)) {
            commit_error = ec.message();
        }
    };
    run_task(task());

    INFO(commit_error);
    REQUIRE(commit_error.empty());
    REQUIRE(std::filesystem::exists(destination));
    {
        std::ifstream in{destination, std::ios::binary};
        const std::string data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        CHECK(data == "commit-body");
    }
    CHECK_FALSE(std::filesystem::exists(source_path));
    std::error_code cleanup_ec;
    std::filesystem::remove(destination, cleanup_ec);
}

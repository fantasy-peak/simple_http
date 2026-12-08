#pragma once

// Streaming file responses. The file is opened and stat'ed before any head
// field is written, so a missing/unreadable file leaves the Response untouched
// and the caller can still answer 404/500.
//
// File I/O is synchronous (std::ifstream), like the old implementation: a
// 64 KiB read blocks the connection's executor for its duration. Async file
// I/O would need an io_uring/IOCP backend; a slow filesystem is the caller's
// trade-off.

#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#if !defined(_WIN32)
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "simple_http/core/async_types.h"
#include "simple_http/core/conditional.h"
#include "simple_http/core/http_field.h"
#include "simple_http/core/mime.h"
#include "simple_http/core/types.h"
#include "simple_http/response.h"

namespace simple_http {

namespace detail {

// Injects a known Content-Length into the sink. Response::begin() always passes
// nullopt, which makes HTTP/1.1 fall back to chunked framing (and a HEAD
// response report no length); a file's length is known before the head.
class FixedLengthSink final : public ResponseSink {
  public:
    FixedLengthSink(ResponseSink &inner, std::size_t length) noexcept : m_inner(inner), m_length(length) {}

    capy::task<Error> send_head(int status, Headers headers, std::optional<std::size_t>, bool bodyless) override {
        co_return co_await m_inner.send_head(status, std::move(headers), m_length, bodyless, Headers{});
    }
    capy::task<Error> send_head(int status, Headers headers, std::optional<std::size_t>, bool bodyless,
                                const Headers &trailers) override {
        co_return co_await m_inner.send_head(status, std::move(headers), m_length, bodyless, trailers);
    }
    capy::task<Error> write_body(std::string_view data) override { co_return co_await m_inner.write_body(data); }
    capy::task<Error> finish_body(std::string_view last) override {
        co_return co_await m_inner.finish_body(last, Headers{});
    }
    capy::task<Error> finish_body(std::string_view last, Headers trailers) override {
        co_return co_await m_inner.finish_body(last, std::move(trailers));
    }
    [[nodiscard]] bool supports_trailers() const noexcept override { return m_inner.supports_trailers(); }
    [[nodiscard]] bool head_request() const noexcept override { return m_inner.head_request(); }
    [[nodiscard]] bool keep_alive() const noexcept override { return m_inner.keep_alive(); }
    void close_after() noexcept override { m_inner.close_after(); }
    [[nodiscard]] UpgradeCapability *upgrade_capability() noexcept override { return m_inner.upgrade_capability(); }

  private:
    ResponseSink &m_inner;
    std::size_t m_length;
};

// Restores the sink that was installed before a helper wrapped it.
class SinkRestore {
  public:
    SinkRestore(Response &response, ResponseSink &install) : m_response(response), m_previous(&response.sink()) {
        response.set_sink(install);
    }
    ~SinkRestore() { m_response.set_sink(*m_previous); }
    SinkRestore(const SinkRestore &) = delete;
    SinkRestore &operator=(const SinkRestore &) = delete;

  private:
    Response &m_response;
    ResponseSink *m_previous;
};

inline std::string content_range_value(std::uint64_t first, std::uint64_t last, std::uint64_t total) {
    return "bytes " + std::to_string(first) + "-" + std::to_string(last) + "/" + std::to_string(total);
}

} // namespace detail

// Streams `path` as the response body. `range` is an inclusive byte range
// (core/conditional.h); when set the status becomes 206 and Content-Range is
// sent. Errors are reported before the head is written: a missing or
// non-regular file is std::errc::no_such_file_or_directory, a range past the
// end is std::errc::invalid_argument, a read failure is std::errc::io_error.
inline capy::task<Error> async_send_file(Response &response, std::string path, std::string content_type = {},
                                         std::optional<ByteRange> range = {}) {
    // Regularity and size come from the same descriptor that is read, so a path
    // swapped between open and stat cannot announce a Content-Length that the
    // stream does not have.
    std::uint64_t total = 0;
#if !defined(_WIN32)
    struct FdGuard {
        int fd{-1};
        ~FdGuard() {
            if (fd >= 0) {
                ::close(fd);
            }
        }
    } guard;
    // O_NONBLOCK keeps a FIFO from blocking the executor before fstat can
    // reject it; it is a no-op for regular files.
    guard.fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (guard.fd < 0) {
        co_return make_error_code(std::errc::no_such_file_or_directory);
    }
    struct stat info{};
    if (::fstat(guard.fd, &info) != 0) {
        co_return make_error_code(std::errc::io_error);
    }
    if (!S_ISREG(info.st_mode) || info.st_size < 0) {
        co_return make_error_code(std::errc::no_such_file_or_directory);
    }
    total = static_cast<std::uint64_t>(info.st_size);
#else
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        co_return make_error_code(std::errc::no_such_file_or_directory);
    }
    std::error_code fs_ec;
    if (!std::filesystem::is_regular_file(path, fs_ec) || fs_ec) {
        co_return make_error_code(std::errc::no_such_file_or_directory);
    }
    total = std::filesystem::file_size(path, fs_ec);
    if (fs_ec) {
        co_return make_error_code(std::errc::io_error);
    }
#endif

    std::uint64_t first = 0;
    std::uint64_t remaining = total;
    if (range.has_value()) {
        if (range->first > range->last || range->last >= total) {
            co_return make_error_code(std::errc::invalid_argument);
        }
        first = range->first;
        remaining = range->length();
    }
    if (remaining > std::numeric_limits<std::size_t>::max()) {
        co_return make_error_code(std::errc::value_too_large);
    }
    if (first != 0) {
#if !defined(_WIN32)
        if (::lseek(guard.fd, static_cast<off_t>(first), SEEK_SET) < 0) {
            co_return make_error_code(std::errc::io_error);
        }
#else
        file.seekg(static_cast<std::streamoff>(first));
        if (!file) {
            co_return make_error_code(std::errc::io_error);
        }
#endif
    }

    if (content_type.empty()) {
        response.content_type(mime::by_extension(path));
    } else {
        response.content_type(content_type);
    }
    response.header(std::string{field::accept_ranges}, "bytes");
    if (range.has_value()) {
        response.status(206);
        response.header(std::string{field::content_range}, detail::content_range_value(first, range->last, total));
    }

    ResponseSink &inner = response.sink();
    detail::FixedLengthSink fixed(inner, static_cast<std::size_t>(remaining));
    detail::SinkRestore restore(response, fixed);
    if (auto ec = co_await response.begin()) {
        co_return ec;
    }
    // begin() marks a HEAD response finished without writing a body.
    if (response.sink().head_request()) {
        co_return Error{};
    }

    std::array<char, 64 * 1024> buffer{};
    while (remaining != 0) {
        const auto want = static_cast<std::size_t>(std::min<std::uint64_t>(buffer.size(), remaining));
#if !defined(_WIN32)
        ssize_t got = ::read(guard.fd, buffer.data(), want);
        while (got < 0 && errno == EINTR) {
            got = ::read(guard.fd, buffer.data(), want);
        }
        if (got <= 0) {
            // The file shrank after its size was announced.
            co_return make_error_code(std::errc::io_error);
        }
        const auto count = static_cast<std::size_t>(got);
#else
        file.read(buffer.data(), static_cast<std::streamsize>(want));
        const std::streamsize got = file.gcount();
        if (got <= 0) {
            co_return make_error_code(std::errc::io_error);
        }
        const auto count = static_cast<std::size_t>(got);
#endif
        remaining -= count;
        if (auto ec = co_await response.write(std::string_view(buffer.data(), count))) {
            co_return ec;
        }
    }
    co_return co_await response.finish();
}

} // namespace simple_http

#pragma once

// Streaming file responses. The file is opened and stat'ed before any head
// field is written, so a missing/unreadable file leaves the Response untouched
// and the caller can still answer 404/500.
//
// File I/O goes through corosio::stream_file. Its POSIX backend dispatches
// the blocking preadv() calls to corosio's thread pool and resumes the
// coroutine on the connection executor; the read loop no longer blocks the
// executor.

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include <boost/capy/ex/this_coro.hpp>
#include <boost/corosio/file_base.hpp>
#include <boost/corosio/stream_file.hpp>

#if !defined(_WIN32)
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#else
#include <filesystem>
#endif

#include "simple_http/core/async_types.h"
#include "simple_http/core/http_field.h"
#include "simple_http/core/mime.h"
#include "simple_http/http/conditional.h"
#include "simple_http/http/response.h"

namespace simple_http {

namespace detail {

// Injects a known Content-Length into the sink. Response::begin() always passes
// nullopt, which makes HTTP/1.1 fall back to chunked framing (and a HEAD
// response report no length); a file's length is known before the head.
class FixedLengthSink final : public ForwardingSink {
  public:
    using ForwardingSink::finish_body;
    using ForwardingSink::send_head;

    FixedLengthSink(ResponseSink &inner, std::size_t length) noexcept : ForwardingSink(inner), m_length(length) {}

    capy::task<Error> send_head(int status, Headers headers, std::optional<std::size_t>, bool bodyless) override {
        co_return co_await m_inner.send_head(status, std::move(headers), m_length, bodyless, Headers{});
    }
    capy::task<Error> send_head(int status, Headers headers, std::optional<std::size_t>, bool bodyless,
                                const Headers &trailers) override {
        co_return co_await m_inner.send_head(status, std::move(headers), m_length, bodyless, trailers);
    }
    capy::task<Error> finish_body(std::string_view last) override {
        co_return co_await m_inner.finish_body(last, Headers{});
    }

  private:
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

namespace detail {

// Streams an already-open regular file. `total` is the size from fstat on the
// same descriptor; ownership of the descriptor is in `file`.
inline capy::task<Error> send_open_file(Response &response, corosio::stream_file &file, std::uint64_t total,
                                        std::string path, std::string content_type, std::optional<ByteRange> range) {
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
        const auto [seek_ec, position] = file.seek(static_cast<std::int64_t>(first), corosio::file_base::seek_set);
        (void)position;
        if (seek_ec) {
            co_return seek_ec;
        }
    }

    if (content_type.empty()) {
        if (!response.headers().contains(field::content_type)) {
            response.content_type(mime::by_extension(path));
        }
    } else {
        response.replace_header(field::content_type, content_type);
    }
    response.replace_header(field::accept_ranges, "bytes");
    if (range.has_value()) {
        response.status(206);
        response.header(std::string{field::content_range}, content_range_value(first, range->last, total));
    }

    // HEAD must advertise the same middleware representation (compression,
    // body-derived ETag) as GET. For buffered-size files, feed the bytes
    // through the one-shot path so decorators make the identical decision; the
    // engine drops the body because the request is HEAD.
    constexpr std::uint64_t kHeadBufferLimit = 1024 * 1024;
    const auto head_body_limit = response.sink().head_representation_body_limit();
    const bool head_needs_body =
        head_body_limit.has_value() && remaining <= std::min<std::uint64_t>(*head_body_limit, kHeadBufferLimit);
    if (response.sink().head_request() && (remaining <= kHeadBufferLimit || head_needs_body)) {
        std::string body(static_cast<std::size_t>(remaining), '\0');
        std::size_t have = 0;
        while (have < body.size()) {
            const auto [read_ec, count] =
                co_await file.read_some(capy::mutable_buffer(body.data() + have, body.size() - have));
            if (read_ec) {
                co_return read_ec;
            }
            if (count == 0) {
                co_return make_error_code(std::errc::io_error);
            }
            have += count;
        }
        co_return co_await response.send(std::move(body));
    }

    ResponseSink &inner = response.sink();
    FixedLengthSink fixed(inner, static_cast<std::size_t>(remaining));
    SinkRestore restore(response, fixed);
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
        const auto [read_ec, count] = co_await file.read_some(capy::mutable_buffer(buffer.data(), want));
        if (read_ec) {
            co_return read_ec;
        }
        if (count == 0) {
            // The file shrank after its size was announced.
            co_return make_error_code(std::errc::io_error);
        }
        remaining -= count;
        if (auto ec = co_await response.write(std::string_view(buffer.data(), count))) {
            co_return ec;
        }
    }
    co_return co_await response.finish();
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
    // stream does not have. The descriptor is adopted by stream_file so the
    // reads run on corosio's file backend.
    corosio::stream_file file{co_await capy::this_coro::executor};
    std::uint64_t total = 0;
#if !defined(_WIN32)
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) {
        co_return make_error_code(std::errc::no_such_file_or_directory);
    }
    struct stat info{};
    if (::fstat(fd, &info) != 0) {
        ::close(fd);
        co_return make_error_code(std::errc::io_error);
    }
    if (!S_ISREG(info.st_mode) || info.st_size < 0) {
        ::close(fd);
        co_return make_error_code(std::errc::no_such_file_or_directory);
    }
    total = static_cast<std::uint64_t>(info.st_size);
    if (const auto assign_ec = file.assign(fd)) {
        ::close(fd);
        co_return assign_ec;
    }
#else
    std::error_code fs_ec;
    if (!std::filesystem::is_regular_file(path, fs_ec) || fs_ec) {
        co_return make_error_code(std::errc::no_such_file_or_directory);
    }
    if (const auto open_ec = file.open(path, corosio::file_base::read_only)) {
        co_return open_ec;
    }
    const auto [size_ec, file_size] = file.size();
    if (size_ec) {
        co_return size_ec;
    }
    total = file_size;
#endif
    co_return co_await detail::send_open_file(response, file, total, std::move(path), std::move(content_type), range);
}

#if !defined(_WIN32)
// Streams an already-open descriptor (takes ownership). Callers that need to
// verify the opened object against a directory boundary (e.g. static files)
// open and check the fd, then hand it here so no path is re-resolved.
inline capy::task<Error> async_send_file_fd(Response &response, int fd, std::string path, std::string content_type = {},
                                            std::optional<ByteRange> range = {}) {
    struct FdGuard {
        int fd;
        ~FdGuard() {
            if (fd >= 0) {
                ::close(fd);
            }
        }
    } guard{fd};
    struct stat info{};
    if (::fstat(fd, &info) != 0) {
        co_return make_error_code(std::errc::io_error);
    }
    if (!S_ISREG(info.st_mode) || info.st_size < 0) {
        co_return make_error_code(std::errc::no_such_file_or_directory);
    }
    const std::uint64_t total = static_cast<std::uint64_t>(info.st_size);
    corosio::stream_file file{co_await capy::this_coro::executor};
    if (const auto assign_ec = file.assign(fd)) {
        co_return assign_ec;
    }
    guard.fd = -1;
    co_return co_await detail::send_open_file(response, file, total, std::move(path), std::move(content_type), range);
}
#endif

} // namespace simple_http

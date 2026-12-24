#pragma once

// Streaming request-body uploads: pull the Body in bounded chunks and write
// them to a temporary file in the target's directory, renaming it over `path`
// only after a clean EOF. A failed or oversized upload therefore removes the
// partial file and leaves an existing target untouched.
//
// Writes go through corosio::stream_file, whose POSIX backend runs the blocking
// pwritev() calls on corosio's thread pool; the connection executor stays free
// while the disk is busy. Multipart framing stays in multipart_stream.h.

#include <cstddef>
#include <filesystem>
#include <random>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include <boost/capy/ex/this_coro.hpp>
#include <boost/corosio/file_base.hpp>
#include <boost/corosio/stream_file.hpp>

#if !defined(_WIN32)
#include <cerrno>
#include <fcntl.h>
#include <unistd.h>
#else
#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>
#endif

#include "simple_http/core/async_types.h"
#include "simple_http/http/body.h"
#include "simple_http/http/request.h"

namespace simple_http {

// Reads `request.body()` to EOF. `max_bytes` (0 = no cap) is enforced while
// streaming, before the disk fills. Returns the byte count written; on error
// the partial file is removed and the result carries the error.
inline capy::task<Result<std::size_t>> async_read_body_to_file(Request &request, std::string path,
                                                               std::size_t max_bytes = 0) {
    std::random_device nonce;
    std::string temp_path = path + ".tmp." + std::to_string(nonce());

    corosio::stream_file file{co_await capy::this_coro::executor};

#if !defined(_WIN32)
    // O_EXCL refuses an existing name; O_NOFOLLOW refuses a symlink planted at
    // that name. Without both, a writer to the target directory could redirect
    // the upload elsewhere.
    const int fd = ::open(temp_path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) {
        const int saved = errno;
        const auto ec =
            (saved == ENOENT || saved == ENOTDIR) ? std::errc::no_such_file_or_directory : std::errc::io_error;
        co_return Result<std::size_t>{make_error_code(ec), 0};
    }
    // Removes the partial file unless committed; stream_file owns the fd.
    struct TempFileGuard {
        int fd;
        std::string path;
        bool committed{false};

        TempFileGuard(int descriptor, std::string file_path) : fd(descriptor), path(std::move(file_path)) {}
        TempFileGuard(const TempFileGuard &) = delete;
        TempFileGuard &operator=(const TempFileGuard &) = delete;

        ~TempFileGuard() {
            if (fd >= 0) {
                ::close(fd);
            }
            if (!committed) {
                ::unlink(path.c_str());
            }
        }
    } guard{fd, temp_path};
    if (const auto assign_ec = file.assign(fd)) {
        co_return Result<std::size_t>{assign_ec, 0};
    }
    guard.fd = -1; // stream_file closes it.
#else
    if (const auto open_ec = file.open(temp_path, corosio::file_base::write_only | corosio::file_base::create |
                                                      corosio::file_base::exclusive)) {
        co_return Result<std::size_t>{open_ec, 0};
    }
    // Removes the partial file unless committed; stream_file owns the handle.
    struct TempFileGuard {
        std::string path;
        corosio::stream_file *owner{nullptr};
        bool committed{false};

        TempFileGuard(std::string file_path, corosio::stream_file *file_ptr)
            : path(std::move(file_path)), owner(file_ptr) {}
        TempFileGuard(const TempFileGuard &) = delete;
        TempFileGuard &operator=(const TempFileGuard &) = delete;

        ~TempFileGuard() {
            // Windows cannot unlink a file with an open handle; close first.
            if (owner != nullptr) {
                owner->close();
            }
            if (!committed) {
                ::_unlink(path.c_str());
            }
        }
    } guard{temp_path, &file};
#endif

    std::size_t written = 0;
    for (;;) {
        auto [ec, chunk] = co_await request.body().read();
        if (ec) {
            co_return Result<std::size_t>{ec, written};
        }
        if (chunk.eof) {
            break;
        }
        if (max_bytes != 0 && (written > max_bytes || chunk.data.size() > max_bytes - written)) {
            co_return Result<std::size_t>{make_error_code(std::errc::file_too_large), written};
        }
        for (std::string_view data = chunk.data; !data.empty();) {
            const auto [write_ec, count] = co_await file.write_some(capy::const_buffer(data.data(), data.size()));
            if (write_ec) {
                co_return Result<std::size_t>{write_ec, written};
            }
            if (count == 0) {
                co_return Result<std::size_t>{make_error_code(std::errc::io_error), written};
            }
            data.remove_prefix(count);
        }
        written += chunk.data.size();
    }

    file.close();
    std::error_code rename_ec;
    std::filesystem::rename(temp_path, path, rename_ec);
    if (rename_ec) {
        co_return Result<std::size_t>{make_error_code(std::errc::io_error), written};
    }
    guard.committed = true;
    co_return Result<std::size_t>{Error{}, written};
}

} // namespace simple_http

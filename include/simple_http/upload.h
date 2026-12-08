#pragma once

// Streaming request-body uploads: pull the Body in bounded chunks and write
// them to a temporary file in the target's directory, renaming it over `path`
// only after a clean EOF. A failed or oversized upload therefore removes the
// partial file and leaves an existing target untouched.
//
// File I/O is synchronous; each chunk is bounded, so the executor blocks for
// one write at a time. Multipart framing stays in multipart_stream.h.

#include <cstddef>
#include <filesystem>
#include <random>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#if !defined(_WIN32)
#include <cerrno>
#include <fcntl.h>
#include <unistd.h>
#else
#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>
#endif

#include "simple_http/body.h"
#include "simple_http/core/async_types.h"
#include "simple_http/core/types.h"
#include "simple_http/request.h"

namespace simple_http {

// Reads `request.body()` to EOF. `max_bytes` (0 = no cap) is enforced while
// streaming, before the disk fills. Returns the byte count written; on error
// the partial file is removed and the result carries the error.
inline capy::task<Result<std::size_t>> async_read_body_to_file(Request &request, std::string path,
                                                               std::size_t max_bytes = 0) {
    std::random_device nonce;
    std::string temp_path = path + ".tmp." + std::to_string(nonce());

#if !defined(_WIN32)
    // O_EXCL refuses an existing name; O_NOFOLLOW refuses a symlink planted at
    // that name. Without both, a writer to the target directory could redirect
    // the upload elsewhere.
    int fd = ::open(temp_path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) {
        const int saved = errno;
        const auto ec =
            (saved == ENOENT || saved == ENOTDIR) ? std::errc::no_such_file_or_directory : std::errc::io_error;
        co_return Result<std::size_t>{make_error_code(ec), 0};
    }
    // Owns the descriptor and removes the partial file unless committed.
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

    const auto write_chunk = [&guard](std::string_view data) {
        while (!data.empty()) {
            const ssize_t n = ::write(guard.fd, data.data(), data.size());
            if (n < 0) {
                if (errno == EINTR) {
                    continue;
                }
                return false;
            }
            if (n == 0) {
                return false;
            }
            data.remove_prefix(static_cast<std::size_t>(n));
        }
        return true;
    };
    const auto close_file = [&guard]() {
        if (guard.fd < 0) {
            return true;
        }
        const int open_fd = guard.fd;
        guard.fd = -1;
        return ::close(open_fd) == 0;
    };
#else
    const int fd =
        ::_open(temp_path.c_str(), _O_WRONLY | _O_CREAT | _O_EXCL | _O_BINARY | _O_NOINHERIT, _S_IREAD | _S_IWRITE);
    if (fd < 0) {
        co_return Result<std::size_t>{make_error_code(std::errc::io_error), 0};
    }
    // Owns the descriptor and removes the partial file unless committed.
    struct TempFileGuard {
        int fd;
        std::string path;
        bool committed{false};

        TempFileGuard(int descriptor, std::string file_path) : fd(descriptor), path(std::move(file_path)) {}
        TempFileGuard(const TempFileGuard &) = delete;
        TempFileGuard &operator=(const TempFileGuard &) = delete;

        ~TempFileGuard() {
            if (fd >= 0) {
                ::_close(fd);
            }
            if (!committed) {
                ::_unlink(path.c_str());
            }
        }
    } guard{fd, temp_path};

    const auto write_chunk = [&guard](std::string_view data) {
        while (!data.empty()) {
            const int n = ::_write(guard.fd, data.data(), static_cast<unsigned int>(data.size()));
            if (n <= 0) {
                return false;
            }
            data.remove_prefix(static_cast<std::size_t>(n));
        }
        return true;
    };
    const auto close_file = [&guard]() {
        if (guard.fd < 0) {
            return true;
        }
        const int open_fd = guard.fd;
        guard.fd = -1;
        return ::_close(open_fd) == 0;
    };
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
        if (!write_chunk(chunk.data)) {
            co_return Result<std::size_t>{make_error_code(std::errc::io_error), written};
        }
        written += chunk.data.size();
    }

    if (!close_file()) {
        co_return Result<std::size_t>{make_error_code(std::errc::io_error), written};
    }
    std::error_code rename_ec;
    std::filesystem::rename(temp_path, path, rename_ec);
    if (rename_ec) {
        co_return Result<std::size_t>{make_error_code(std::errc::io_error), written};
    }
    guard.committed = true;
    co_return Result<std::size_t>{Error{}, written};
}

} // namespace simple_http

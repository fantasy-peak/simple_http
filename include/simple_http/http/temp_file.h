#pragma once

// Temporary upload file (Rocket TempFile shape): bytes are streamed to a
// private temp file with async file I/O and the file is removed on destruction
// unless commit() renamed it away. Yielded by the UploadFileTo<"field">
// extractor; usable directly with TempFile::create().

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <random>
#include <span>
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
#endif

#include "simple_http/core/async_types.h"
#include "simple_http/core/types.h"

namespace simple_http {

namespace detail {

struct TempFileState {
    std::unique_ptr<corosio::stream_file> file;
    std::string path;
    std::string field_name;
    std::string filename;
    std::string content_type;
    std::size_t bytes{0};
    bool committed{false};

    TempFileState() = default;
    TempFileState(const TempFileState &) = delete;
    TempFileState &operator=(const TempFileState &) = delete;

    ~TempFileState() {
        if (file) {
            file->close();
            file.reset();
        }
        if (!committed && !path.empty()) {
            std::error_code ec;
            std::filesystem::remove(path, ec);
        }
    }
};

// rename() cannot cross filesystems. Copy into a private sibling of
// `destination` first, then rename that sibling into place so the final step
// stays on one filesystem and replaces atomically.
inline std::error_code move_file_across_filesystems(const std::string &source, const std::string &destination) {
    constexpr int kAttempts = 8;
    constexpr std::size_t kCopyBufferBytes = 64 * 1024;
#if !defined(_WIN32)
    constexpr int kPrivateFileMode = 0600;
#endif
    std::filesystem::path dst{destination};
    std::filesystem::path dir = dst.parent_path();
    if (dir.empty()) {
        dir = ".";
    }
    std::random_device rd;
    std::string sibling;
#if !defined(_WIN32)
    int out = -1;
    for (int attempt = 0; attempt < kAttempts; ++attempt) {
        const std::uint64_t nonce = (static_cast<std::uint64_t>(rd()) << 32) | static_cast<std::uint64_t>(rd());
        sibling = (dir / (".simple_http-commit-" + std::to_string(nonce) + ".tmp")).string();
        out = ::open(sibling.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, kPrivateFileMode);
        if (out >= 0) {
            break;
        }
        if (errno != EEXIST) {
            return std::error_code(errno, std::generic_category());
        }
    }
    if (out < 0) {
        return make_error_code(std::errc::file_exists);
    }
    const int in = ::open(source.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (in < 0) {
        const std::error_code ec(errno, std::generic_category());
        ::close(out);
        (void)::unlink(sibling.c_str());
        return ec;
    }
    std::error_code copy_ec;
    std::array<char, kCopyBufferBytes> buffer{};
    for (;;) {
        const ssize_t got = ::read(in, buffer.data(), buffer.size());
        if (got < 0) {
            if (errno == EINTR) {
                continue;
            }
            copy_ec = std::error_code(errno, std::generic_category());
            break;
        }
        if (got == 0) {
            break;
        }
        const std::span<const char> piece{buffer.data(), static_cast<std::size_t>(got)};
        std::size_t offset = 0;
        while (offset < piece.size()) {
            const ssize_t put = ::write(out, piece.data() + offset, piece.size() - offset);
            if (put < 0) {
                if (errno == EINTR) {
                    continue;
                }
                copy_ec = std::error_code(errno, std::generic_category());
                break;
            }
            if (put == 0) {
                copy_ec = make_error_code(std::errc::io_error);
                break;
            }
            offset += static_cast<std::size_t>(put);
        }
        if (copy_ec) {
            break;
        }
    }
    ::close(in);
    if (!copy_ec && ::close(out) != 0) {
        copy_ec = std::error_code(errno, std::generic_category());
    } else if (copy_ec) {
        ::close(out);
    }
    if (copy_ec) {
        (void)::unlink(sibling.c_str());
        return copy_ec;
    }
#else
    std::error_code copy_ec;
    for (int attempt = 0; attempt < kAttempts; ++attempt) {
        const std::uint64_t nonce = (static_cast<std::uint64_t>(rd()) << 32) | static_cast<std::uint64_t>(rd());
        sibling = (dir / (".simple_http-commit-" + std::to_string(nonce) + ".tmp")).string();
        copy_ec.clear();
        std::filesystem::copy_file(source, sibling, std::filesystem::copy_options::none, copy_ec);
        if (!copy_ec || copy_ec != std::errc::file_exists) {
            break;
        }
    }
    if (copy_ec) {
        if (copy_ec != std::errc::file_exists) {
            std::error_code ignored;
            std::filesystem::remove(sibling, ignored);
        }
        return copy_ec;
    }
#endif
    std::error_code rename_ec;
    std::filesystem::rename(sibling, destination, rename_ec);
    if (rename_ec) {
        std::error_code ignored;
        std::filesystem::remove(sibling, ignored);
    }
    return rename_ec;
}

} // namespace detail

class TempFile {
  public:
    TempFile() = default;
    TempFile(TempFile &&) noexcept = default;
    TempFile &operator=(TempFile &&) noexcept = default;
    TempFile(const TempFile &) = delete;
    TempFile &operator=(const TempFile &) = delete;

    // Creates a private temp file in the system temp directory (mode 0600 on
    // POSIX). Fails on directory/open errors.
    static capy::task<Result<TempFile>> create(std::string field_name, std::string filename, std::string content_type) {
        std::error_code dir_ec;
        const auto dir = std::filesystem::temp_directory_path(dir_ec);
        if (dir_ec) {
            co_return Result<TempFile>{Error{dir_ec}, TempFile{}};
        }
        std::random_device rd;
        const std::uint64_t nonce = (static_cast<std::uint64_t>(rd()) << 32) | static_cast<std::uint64_t>(rd());
        std::string path = (dir / ("simple_http-upload-" + std::to_string(nonce) + ".tmp")).string();
        auto file = std::make_unique<corosio::stream_file>(co_await capy::this_coro::executor);
#if !defined(_WIN32)
        const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd < 0) {
            co_return Result<TempFile>{make_error_code(std::errc::io_error), TempFile{}};
        }
        if (const auto assign_ec = file->assign(fd)) {
            ::close(fd);
            (void)::unlink(path.c_str());
            co_return Result<TempFile>{assign_ec, TempFile{}};
        }
#else
        if (const auto open_ec = file->open(path, corosio::file_base::write_only | corosio::file_base::create |
                                                      corosio::file_base::exclusive)) {
            co_return Result<TempFile>{open_ec, TempFile{}};
        }
#endif
        auto state = std::make_unique<detail::TempFileState>();
        state->file = std::move(file);
        state->path = std::move(path);
        state->field_name = std::move(field_name);
        state->filename = std::move(filename);
        state->content_type = std::move(content_type);
        TempFile out;
        out.m_state = std::move(state);
        co_return Result<TempFile>{Error{}, std::move(out)};
    }

    [[nodiscard]] bool valid() const noexcept { return m_state != nullptr; }
    // Form field name (the "field" in UploadFileTo<"field">).
    [[nodiscard]] std::string_view name() const noexcept {
        return m_state ? std::string_view{m_state->field_name} : std::string_view{};
    }
    [[nodiscard]] std::string_view filename() const noexcept {
        return m_state ? std::string_view{m_state->filename} : std::string_view{};
    }
    [[nodiscard]] std::string_view content_type() const noexcept {
        return m_state ? std::string_view{m_state->content_type} : std::string_view{};
    }
    [[nodiscard]] std::string_view path() const noexcept {
        return m_state ? std::string_view{m_state->path} : std::string_view{};
    }
    [[nodiscard]] std::size_t size() const noexcept { return m_state ? m_state->bytes : 0; }

    // Appends bytes to the temp file. Returns invalid_argument after close/commit.
    capy::task<Error> write(std::string_view data) {
        if (!m_state || !m_state->file) {
            co_return make_error_code(std::errc::invalid_argument);
        }
        while (!data.empty()) {
            const auto [ec, count] = co_await m_state->file->write_some(capy::const_buffer(data.data(), data.size()));
            if (ec) {
                co_return ec;
            }
            if (count == 0) {
                co_return make_error_code(std::errc::io_error);
            }
            m_state->bytes += count;
            data.remove_prefix(count);
        }
        co_return Error{};
    }

    // Closes the file handle; the temp file still exists until commit() or
    // destruction.
    Error close() {
        if (m_state && m_state->file) {
            m_state->file->close();
            m_state->file.reset();
        }
        return Error{};
    }

    // Closes and moves the temp file to `destination`, copying through a
    // sibling when the two paths are on different filesystems; after success
    // the destructor no longer removes it. On failure the temp file is still
    // cleaned up on destruction.
    Error commit(std::string destination) {
        if (!m_state || m_state->path.empty()) {
            return make_error_code(std::errc::invalid_argument);
        }
        if (const auto close_ec = close(); close_ec) {
            return close_ec;
        }
        std::error_code ec;
        std::filesystem::rename(m_state->path, destination, ec);
        if (ec == std::errc::cross_device_link) {
            ec = detail::move_file_across_filesystems(m_state->path, destination);
            if (!ec) {
                std::error_code remove_ec;
                std::filesystem::remove(m_state->path, remove_ec);
            }
        }
        if (ec) {
            return Error{ec};
        }
        m_state->path = std::move(destination);
        m_state->committed = true;
        return Error{};
    }

  private:
    std::unique_ptr<detail::TempFileState> m_state;
};

} // namespace simple_http

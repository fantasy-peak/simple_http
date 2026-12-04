#pragma once

// Streaming request-body uploads: pull the Body in bounded chunks and write
// them to a temporary file in the target's directory, renaming it over `path`
// only after a clean EOF. A failed or oversized upload therefore removes the
// partial file and leaves an existing target untouched.
//
// File I/O is synchronous (std::ofstream); each chunk is bounded, so the
// executor is blocked for one write at a time. Multipart framing stays in
// multipart_stream.h.

#include <cstddef>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <system_error>
#include <utility>

#include "simple_http/body.h"
#include "simple_http/config.h"
#include "simple_http/core/types.h"
#include "simple_http/request.h"

namespace simple_http {

// Reads `request.body()` to EOF. `max_bytes` (0 = no cap) is enforced while
// streaming, before the disk fills. On success returns the byte count written.
// On any error the temporary file is removed and the result carries the
// error (and 0 as the placeholder value).
inline capy::task<Result<std::size_t>> async_read_body_to_file(Request &request, std::string path,
                                                               std::size_t max_bytes = 0) {
    std::random_device nonce;
    std::string temp_path = path + ".tmp." + std::to_string(nonce());
    std::ofstream file(temp_path, std::ios::binary | std::ios::trunc);
    if (!file) {
        co_return Result<std::size_t>{make_error_code(std::errc::no_such_file_or_directory), 0};
    }

    const auto cleanup = [&file, &temp_path]() {
        if (file.is_open()) {
            file.close();
        }
        std::error_code ignored;
        std::filesystem::remove(temp_path, ignored);
    };

    std::size_t written = 0;
    for (;;) {
        auto [ec, chunk] = co_await request.body().read();
        if (ec) {
            cleanup();
            co_return Result<std::size_t>{ec, written};
        }
        if (chunk.eof) {
            break;
        }
        if (max_bytes != 0 && (written > max_bytes || chunk.data.size() > max_bytes - written)) {
            cleanup();
            co_return Result<std::size_t>{make_error_code(std::errc::file_too_large), written};
        }
        file.write(chunk.data.data(), static_cast<std::streamsize>(chunk.data.size()));
        if (!file) {
            cleanup();
            co_return Result<std::size_t>{make_error_code(std::errc::io_error), written};
        }
        written += chunk.data.size();
    }

    file.close();
    if (!file) {
        cleanup();
        co_return Result<std::size_t>{make_error_code(std::errc::io_error), written};
    }
    std::error_code rename_ec;
    std::filesystem::rename(temp_path, path, rename_ec);
    if (rename_ec) {
        cleanup();
        co_return Result<std::size_t>{make_error_code(std::errc::io_error), written};
    }
    co_return Result<std::size_t>{Error{}, written};
}

} // namespace simple_http

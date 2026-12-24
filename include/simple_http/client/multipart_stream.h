#pragma once

// Streaming multipart/form-data upload for the client. Each part is written as
// it is added; file parts are copied from disk in fixed-size chunks. The
// request is chunked (ClientStream), so the total size is never materialised.
//
//   auto [ec, writer] = co_await MultipartStreamWriter::open(client, url);
//   co_await writer->field("title", "hello");
//   co_await writer->file("upload", "notes.txt", "./notes.txt");
//   co_await writer->finish();
//   auto [rec, response] = co_await writer->stream()->read_all();
//
// File reads go through corosio::stream_file, which runs the blocking preadv()
// calls on corosio's thread pool instead of the client executor.

#include <cerrno>
#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <boost/capy/ex/this_coro.hpp>
#include <boost/corosio/file_base.hpp>
#include <boost/corosio/stream_file.hpp>

#if !defined(_WIN32)
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "simple_http/client/client.h"
#include "simple_http/client/stream.h"
#include "simple_http/core/async_types.h"
#include "simple_http/core/http_field.h"
#include "simple_http/core/mime.h"
#include "simple_http/http/multipart.h"

namespace simple_http {

struct MultipartStreamOptions {
    StreamOptions spec{.method = Method::Post, .headers = {}};
    std::string boundary; // empty = generate a per-request boundary
    std::size_t file_chunk_bytes{64 * 1024};
};

class MultipartStreamWriter {
  public:
    // Construction goes through open(); callers cannot build this key.
    struct FactoryKey {
      private:
        FactoryKey() = default;
        friend class MultipartStreamWriter;
    };

    MultipartStreamWriter(FactoryKey, std::unique_ptr<ClientStream> stream, std::string boundary, std::size_t chunk)
        : m_stream(std::move(stream)), m_boundary(std::move(boundary)), m_chunk_bytes(chunk) {}

    static capy::task<Result<std::unique_ptr<MultipartStreamWriter>>> open(Client &client, std::string url,
                                                                           MultipartStreamOptions options = {}) {
        std::string boundary = std::move(options.boundary);
        if (boundary.empty()) {
            boundary = MultipartForm{}.boundary();
        } else if (!multipart_detail::valid_param(boundary) || !multipart_detail::valid_boundary_token(boundary)) {
            co_return Result<std::unique_ptr<MultipartStreamWriter>>{make_error_code(std::errc::invalid_argument),
                                                                     nullptr};
        }
        const std::size_t chunk = options.file_chunk_bytes == 0 ? 64 * 1024 : options.file_chunk_bytes;
        StreamOptions spec = std::move(options.spec);
        spec.headers.erase(simple_http::field::content_type);
        spec.headers.add(std::string{simple_http::field::content_type},
                         multipart_detail::multipart_content_type(boundary));

        auto [ec, stream] = co_await client.open_stream(std::move(url), std::move(spec));
        if (ec) {
            co_return Result<std::unique_ptr<MultipartStreamWriter>>{ec, nullptr};
        }
        co_return Result<std::unique_ptr<MultipartStreamWriter>>{
            Error{},
            std::make_unique<MultipartStreamWriter>(FactoryKey{}, std::move(stream), std::move(boundary), chunk)};
    }

    MultipartStreamWriter(const MultipartStreamWriter &) = delete;
    MultipartStreamWriter &operator=(const MultipartStreamWriter &) = delete;

    [[nodiscard]] const std::string &boundary() const noexcept { return m_boundary; }
    [[nodiscard]] ClientStream *stream() noexcept { return m_stream.get(); }

    capy::task<Error> field(std::string name, std::string value) {
        if (!multipart_detail::valid_param(name)) {
            co_return make_error_code(std::errc::invalid_argument);
        }
        if (auto ec = co_await write_head(name, {}, {}, false)) {
            co_return ec;
        }
        co_return co_await m_stream->write(value);
    }

    capy::task<Error> file_data(std::string name, std::string filename, std::string content_type, std::string data) {
        if (!multipart_detail::valid_param(name) || !multipart_detail::valid_param(filename) ||
            !multipart_detail::valid_param(content_type)) {
            co_return make_error_code(std::errc::invalid_argument);
        }
        if (auto ec = co_await write_head(name, filename, content_type, true)) {
            co_return ec;
        }
        co_return co_await m_stream->write(data);
    }

    capy::task<Error> file_data(std::string name, std::string filename, std::string data) {
        std::string content_type{mime::by_extension(filename)};
        co_return co_await file_data(std::move(name), std::move(filename), std::move(content_type), std::move(data));
    }

    capy::task<Error> file(std::string name, std::string filename, std::string content_type, std::string path) {
        if (!multipart_detail::valid_param(name) || !multipart_detail::valid_param(filename) ||
            !multipart_detail::valid_param(content_type)) {
            co_return make_error_code(std::errc::invalid_argument);
        }
        // Open before writing the part head: a failed open must not leave a
        // half-written part in the request.
        corosio::stream_file in{co_await capy::this_coro::executor};
#if !defined(_WIN32)
        const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
        if (fd < 0) {
            const int saved = errno;
            if (saved == ENOENT || saved == ENOTDIR) {
                co_return make_error_code(std::errc::no_such_file_or_directory);
            }
            if (saved == EACCES || saved == EPERM) {
                co_return make_error_code(std::errc::permission_denied);
            }
            co_return make_error_code(std::errc::io_error);
        }
        struct stat info{};
        if (::fstat(fd, &info) != 0) {
            const int saved = errno;
            ::close(fd);
            co_return make_error_code(saved == ENOENT || saved == ENOTDIR ? std::errc::no_such_file_or_directory
                                                                          : std::errc::io_error);
        }
        if (!S_ISREG(info.st_mode)) {
            ::close(fd);
            co_return make_error_code(std::errc::invalid_argument);
        }
        if (const auto assign_ec = in.assign(fd)) {
            ::close(fd);
            co_return assign_ec;
        }
#else
        if (const auto open_ec = in.open(path, corosio::file_base::read_only)) {
            co_return open_ec;
        }
#endif
        if (auto ec = co_await write_head(name, filename, content_type, true)) {
            co_return ec;
        }
        std::vector<char> buffer(m_chunk_bytes);
        for (;;) {
            const auto [read_ec, got] = co_await in.read_some(capy::mutable_buffer(buffer.data(), buffer.size()));
            if (read_ec) {
                co_return read_ec;
            }
            if (got == 0) {
                co_return Error{};
            }
            if (auto ec = co_await m_stream->write(std::string_view(buffer.data(), got))) {
                co_return ec;
            }
        }
    }

    capy::task<Error> file(std::string name, std::string filename, std::string path) {
        std::string content_type{mime::by_extension(filename)};
        co_return co_await file(std::move(name), std::move(filename), std::move(content_type), std::move(path));
    }

    capy::task<Error> finish() {
        if (m_finished) {
            co_return Error{};
        }
        if (m_finish_error.has_value()) {
            co_return *m_finish_error;
        }
        if (!m_closing_sent) {
            std::string closing = m_first ? "--" + m_boundary + "--\r\n" : "\r\n--" + m_boundary + "--\r\n";
            if (auto ec = co_await m_stream->write(closing)) {
                m_finish_error = ec;
                co_return ec;
            }
            m_closing_sent = true;
            m_first = false;
        }
        if (auto ec = co_await m_stream->finish()) {
            m_finish_error = ec;
            co_return ec;
        }
        m_finished = true;
        co_return Error{};
    }

  private:
    capy::task<Error> write_head(std::string_view name, std::string_view filename, std::string_view content_type,
                                 bool is_file) {
        if (m_finished || m_closing_sent || m_finish_error.has_value()) {
            co_return make_error_code(std::errc::operation_not_permitted);
        }
        std::string out;
        if (m_first) {
            out = "--" + m_boundary + "\r\n";
        } else {
            out = "\r\n--" + m_boundary + "\r\n";
        }
        out += "Content-Disposition: form-data; name=\"";
        out += quote(name);
        out.push_back('"');
        if (is_file) {
            out += "; filename=\"";
            out += quote(filename);
            out.push_back('"');
        }
        out += "\r\n";
        if (!content_type.empty()) {
            out += "Content-Type: ";
            out += content_type;
            out += "\r\n";
        }
        out += "\r\n";
        if (auto ec = co_await m_stream->write(out)) {
            co_return ec;
        }
        m_first = false;
        co_return Error{};
    }

    // Go's escapeQuotes: backslash-escape `"` and `\` (RFC 7578 §4.2).
    static std::string quote(std::string_view s) {
        std::string out;
        out.reserve(s.size());
        for (const char c : s) {
            if (c == '\\' || c == '"') {
                out.push_back('\\');
            }
            out.push_back(c);
        }
        return out;
    }

    std::unique_ptr<ClientStream> m_stream;
    std::string m_boundary;
    std::size_t m_chunk_bytes{64 * 1024};
    std::optional<Error> m_finish_error;
    bool m_first{true};
    bool m_closing_sent{false};
    bool m_finished{false};
};

} // namespace simple_http

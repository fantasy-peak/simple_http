#pragma once

// Test-only helpers shared by the coroutine-tree unit tests: a recording
// ResponseSink, a blocking HTTP/1.x client over a raw socket, a blocking
// HTTP/2 client (for wire-level trailer assertions), and a one-shot raw
// server used to feed the public Client malformed responses.

#include <catch2/catch_test_macros.hpp>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <simple_http/core/async_types.h>
#include <simple_http/engine/h2/frame.h>
#include <simple_http/engine/h2/hpack_decoder.h>
#include <simple_http/engine/h2/hpack_encoder.h>
#include <simple_http/http/response.h>
#include <simple_http/proto/headers.h>

namespace next_test {

// --- recording sink ----------------------------------------------------------

class RecordingSink final : public simple_http::ResponseSink {
  public:
    simple_http::capy::task<simple_http::Error> send_head(int status, simple_http::Headers headers,
                                                          std::optional<std::size_t> content_length, bool bodyless,
                                                          const simple_http::Headers &trailers) override {
        this->status = status;
        this->headers = std::move(headers);
        this->content_length = content_length;
        this->bodyless = bodyless;
        announced_trailers = trailers;
        ++heads;
        co_return simple_http::Error{};
    }
    simple_http::capy::task<simple_http::Error> write_body(std::string_view data) override {
        chunks.emplace_back(data);
        co_return simple_http::Error{};
    }
    simple_http::capy::task<simple_http::Error> finish_body(std::string_view last,
                                                            simple_http::Headers trailers) override {
        last_chunk.assign(last);
        this->trailers = std::move(trailers);
        finished = true;
        co_return simple_http::Error{};
    }
    [[nodiscard]] bool head_request() const noexcept override { return head; }
    [[nodiscard]] bool keep_alive() const noexcept override { return keep; }
    void close_after() noexcept override { keep = false; }

    int status = 0;
    simple_http::Headers headers;
    std::optional<std::size_t> content_length;
    bool bodyless = false;
    simple_http::Headers announced_trailers;
    std::vector<std::string> chunks;
    std::string last_chunk;
    simple_http::Headers trailers;
    bool finished = false;
    bool head = false;
    bool keep = true;
    int heads = 0;
};

// --- blocking socket plumbing ------------------------------------------------

inline int connect_to(std::uint16_t port, std::chrono::milliseconds timeout = std::chrono::milliseconds{2000}) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return -1;
    }
    timeval tv{static_cast<long>(timeout.count() / 1000), static_cast<long>((timeout.count() % 1000) * 1000)};
    (void)::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    (void)::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    (void)::inet_pton(AF_INET, "127.0.0.1", &address.sin_addr);
    if (::connect(fd, reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}

inline bool send_all(int fd, std::string_view data) {
    while (!data.empty()) {
        const ssize_t n = ::send(fd, data.data(), data.size(), 0);
        if (n <= 0) {
            return false;
        }
        data.remove_prefix(static_cast<std::size_t>(n));
    }
    return true;
}

// --- blocking HTTP/1.x client ------------------------------------------------

struct H1Response {
    int status = 0;
    std::string headers;
    std::string body;
    simple_http::Headers trailers;
    bool connection_close = false;
};

class H1Conn {
  public:
    explicit H1Conn(std::uint16_t port) : m_fd(connect_to(port)) {}
    ~H1Conn() {
        if (m_fd >= 0) {
            ::close(m_fd);
        }
    }
    H1Conn(const H1Conn &) = delete;
    H1Conn &operator=(const H1Conn &) = delete;

    void close() noexcept {
        if (m_fd >= 0) {
            ::close(m_fd);
            m_fd = -1;
        }
    }

    [[nodiscard]] bool valid() const noexcept { return m_fd >= 0; }

    bool send(std::string_view data) { return send_all(m_fd, data); }

    // Half-close the send side; the peer sees EOF while we keep reading.
    void shutdown_write() const noexcept {
        if (m_fd >= 0) {
            (void)::shutdown(m_fd, SHUT_WR);
        }
    }

    // Reads one response. `expect_body` false covers HEAD/204/304. Returns
    // false on timeout/EOF before a complete head.
    bool read_response(bool expect_body, H1Response &response) {
        const std::size_t head_end = find_head_end();
        if (head_end == std::string::npos) {
            return false;
        }
        response = H1Response{};
        response.headers = m_buffer.substr(0, head_end + 2);
        const std::size_t space = response.headers.find(' ');
        if (space == std::string::npos || response.headers.size() < space + 4) {
            return false;
        }
        response.status = std::stoi(response.headers.substr(space + 1, 3));
        response.connection_close = lower(response.headers).find("connection: close") != std::string::npos;

        std::string rest = m_buffer.substr(head_end + 4);
        m_buffer.clear();
        if (!expect_body || response.status == 204 || response.status == 304) {
            m_buffer = std::move(rest);
            return true;
        }

        const std::string lowered = lower(response.headers);
        if (lowered.find("transfer-encoding: chunked") != std::string::npos) {
            return read_chunked(rest, response);
        }
        if (const auto length = content_length(response.headers); length.has_value()) {
            while (rest.size() < *length) {
                if (!recv_more()) {
                    return false;
                }
                rest += m_buffer;
                m_buffer.clear();
            }
            response.body = rest.substr(0, *length);
            m_buffer = rest.substr(*length);
            return true;
        }
        response.body = std::move(rest);
        while (recv_more()) {
            response.body += m_buffer;
            m_buffer.clear();
        }
        return true;
    }

    // Reads until the peer closes. Returns everything read after the buffered
    // bytes.
    std::string read_to_eof() {
        std::string out = std::move(m_buffer);
        m_buffer.clear();
        while (recv_more()) {
            out += m_buffer;
            m_buffer.clear();
        }
        return out;
    }

  private:
    static std::string lower(std::string_view text) {
        std::string out(text);
        for (char &c : out) {
            if (c >= 'A' && c <= 'Z') {
                c = static_cast<char>(c - 'A' + 'a');
            }
        }
        return out;
    }

    static std::optional<std::size_t> content_length(std::string_view headers) {
        const std::string lowered = lower(headers);
        const std::size_t pos = lowered.find("content-length:");
        if (pos == std::string::npos) {
            return std::nullopt;
        }
        const std::size_t begin = pos + std::string_view("content-length:").size();
        const std::size_t end = lowered.find("\r\n", begin);
        return static_cast<std::size_t>(std::stoul(lowered.substr(begin, end - begin)));
    }

    bool recv_more() {
        char chunk[4096];
        const ssize_t n = ::recv(m_fd, chunk, sizeof(chunk), 0);
        if (n <= 0) {
            return false;
        }
        m_buffer.append(chunk, static_cast<std::size_t>(n));
        return true;
    }

    std::size_t find_head_end() {
        for (;;) {
            const std::size_t pos = m_buffer.find("\r\n\r\n");
            if (pos != std::string::npos) {
                return pos;
            }
            if (!recv_more()) {
                return std::string::npos;
            }
        }
    }

    bool read_chunked(std::string &rest, H1Response &response) {
        for (;;) {
            std::size_t line_end = rest.find("\r\n");
            while (line_end == std::string::npos) {
                if (!recv_more()) {
                    return false;
                }
                rest += m_buffer;
                m_buffer.clear();
                line_end = rest.find("\r\n");
            }
            const std::size_t semi = rest.find(';');
            const std::string_view size_text =
                std::string_view{rest}.substr(0, semi != std::string::npos && semi < line_end ? semi : line_end);
            const std::size_t size = std::stoul(std::string(size_text), nullptr, 16);
            rest.erase(0, line_end + 2);
            if (size == 0) {
                // Trailer section through the blank line.
                for (;;) {
                    std::size_t trailer_end = rest.find("\r\n");
                    while (trailer_end == std::string::npos) {
                        if (!recv_more()) {
                            return false;
                        }
                        rest += m_buffer;
                        m_buffer.clear();
                        trailer_end = rest.find("\r\n");
                    }
                    const bool empty = trailer_end == 0;
                    if (!empty) {
                        const std::string line = rest.substr(0, trailer_end);
                        const std::size_t colon = line.find(':');
                        if (colon != std::string::npos) {
                            std::string value = line.substr(colon + 1);
                            while (!value.empty() && value.front() == ' ') {
                                value.erase(value.begin());
                            }
                            response.trailers.add(line.substr(0, colon), std::move(value));
                        }
                    }
                    rest.erase(0, trailer_end + 2);
                    if (empty) {
                        m_buffer = std::move(rest);
                        return true;
                    }
                }
            }
            while (rest.size() < size + 2) {
                if (!recv_more()) {
                    return false;
                }
                rest += m_buffer;
                m_buffer.clear();
            }
            response.body.append(rest, 0, size);
            rest.erase(0, size + 2);
        }
    }

    int m_fd;
    std::string m_buffer;
};

// --- blocking HTTP/2 client --------------------------------------------------

struct H2Frame {
    std::uint8_t type = 0;
    std::uint8_t flags = 0;
    std::uint32_t stream_id = 0;
    std::string payload;
};

class H2Conn {
  public:
    // `timeout` bounds every recv, so a test can assert "no frame arrives"
    // without waiting the default three seconds.
    explicit H2Conn(std::uint16_t port, std::chrono::milliseconds timeout = std::chrono::milliseconds{3000})
        : m_fd(connect_to(port, timeout)) {}
    ~H2Conn() {
        if (m_fd >= 0) {
            ::close(m_fd);
        }
    }
    H2Conn(const H2Conn &) = delete;
    H2Conn &operator=(const H2Conn &) = delete;

    void close() noexcept {
        if (m_fd >= 0) {
            ::close(m_fd);
            m_fd = -1;
        }
    }

    [[nodiscard]] bool valid() const noexcept { return m_fd >= 0; }

    bool handshake() {
        return send_all(m_fd, simple_http::h2::kH2ClientPreface) &&
               send_frame(simple_http::h2::H2FrameType::Settings, 0, 0, {});
    }

    bool send_frame(simple_http::h2::H2FrameType type, std::uint8_t flags, std::uint32_t stream_id,
                    std::string_view payload) {
        std::string out;
        simple_http::h2::serialize_frame_header(out, static_cast<std::uint32_t>(payload.size()),
                                                static_cast<std::uint8_t>(type), flags, stream_id);
        out.append(payload);
        return send_all(m_fd, out);
    }

    // Encodes every field as a literal (static/dynamic encoding is irrelevant
    // for a single request).
    bool send_headers(std::uint32_t stream_id, std::uint8_t flags,
                      const std::vector<std::pair<std::string, std::string>> &fields) {
        std::string block;
        for (const auto &[name, value] : fields) {
            simple_http::h2::hpack_append_literal(block, name, value);
        }
        return send_frame(simple_http::h2::H2FrameType::Headers, flags, stream_id, block);
    }

    bool read_frame(H2Frame &frame) {
        std::string head;
        if (!read_exact(9, head)) {
            return false;
        }
        simple_http::h2::H2FrameHeader hdr;
        if (!simple_http::h2::parse_frame_header(head, hdr)) {
            return false;
        }
        std::string payload;
        if (!read_exact(hdr.length, payload)) {
            return false;
        }
        frame.type = hdr.type;
        frame.flags = hdr.flags;
        frame.stream_id = hdr.stream_id;
        frame.payload = std::move(payload);
        return true;
    }

    // Reads frames until `stream_id` reaches END_STREAM. HEADERS blocks are
    // decoded into `fields` in wire order. When `frames` is given, the raw
    // stream frames are appended in wire order too.
    bool read_stream(std::uint32_t stream_id, std::vector<simple_http::h2::HpackHeader> &fields, std::string &data,
                     std::vector<H2Frame> *frames = nullptr) {
        for (;;) {
            H2Frame frame;
            if (!read_frame(frame)) {
                return false;
            }
            if (frame.stream_id != stream_id) {
                continue;
            }
            if (frames != nullptr) {
                frames->push_back(frame);
            }
            if (frame.type == static_cast<std::uint8_t>(simple_http::h2::H2FrameType::Headers)) {
                std::string_view block{frame.payload};
                if ((frame.flags & simple_http::h2::H2_FLAG_PADDED) != 0) {
                    const std::size_t pad = static_cast<unsigned char>(block.front());
                    block.remove_prefix(1);
                    block.remove_suffix(pad);
                }
                if ((frame.flags & simple_http::h2::H2_FLAG_PRIORITY) != 0) {
                    block.remove_prefix(5);
                }
                std::vector<simple_http::h2::HpackHeader> decoded;
                if (!m_decoder.decode(block, decoded)) {
                    return false;
                }
                fields.insert(fields.end(), decoded.begin(), decoded.end());
                if ((frame.flags & simple_http::h2::H2_FLAG_END_STREAM) != 0) {
                    return true;
                }
            } else if (frame.type == static_cast<std::uint8_t>(simple_http::h2::H2FrameType::Data)) {
                data += frame.payload;
                if ((frame.flags & simple_http::h2::H2_FLAG_END_STREAM) != 0) {
                    return true;
                }
            }
        }
    }

  private:
    bool read_exact(std::size_t count, std::string &out) {
        out.clear();
        if (!m_pending.empty()) {
            const std::size_t take = std::min(count, m_pending.size());
            out.append(m_pending, 0, take);
            m_pending.erase(0, take);
        }
        while (out.size() < count) {
            char chunk[4096];
            const ssize_t n = ::recv(m_fd, chunk, sizeof(chunk), 0);
            if (n <= 0) {
                return false;
            }
            const std::size_t want = count - out.size();
            const std::size_t take = std::min<std::size_t>(want, static_cast<std::size_t>(n));
            out.append(chunk, take);
            if (take < static_cast<std::size_t>(n)) {
                m_pending.append(chunk + take, static_cast<std::size_t>(n) - take);
            }
        }
        return true;
    }

    int m_fd;
    std::string m_pending;
    simple_http::h2::HpackDecoder m_decoder;
};

// --- one-shot raw server -----------------------------------------------------

// Accepts one connection, optionally drains the request head, writes `payload`
// and closes. Used to feed the public Client malformed/legacy responses that
// the real Server cannot produce.
class OneShotServer {
  public:
    explicit OneShotServer(std::string payload, bool drain_request = true) : m_payload(std::move(payload)) {
        m_listen = ::socket(AF_INET, SOCK_STREAM, 0);
        REQUIRE(m_listen >= 0);
        int reuse = 1;
        (void)::setsockopt(m_listen, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_port = 0;
        (void)::inet_pton(AF_INET, "127.0.0.1", &address.sin_addr);
        REQUIRE(::bind(m_listen, reinterpret_cast<sockaddr *>(&address), sizeof(address)) == 0);
        REQUIRE(::listen(m_listen, 4) == 0);
        socklen_t length = sizeof(address);
        REQUIRE(::getsockname(m_listen, reinterpret_cast<sockaddr *>(&address), &length) == 0);
        m_port = ntohs(address.sin_port);
        m_thread = std::thread([this, drain_request] {
            const int fd = ::accept(m_listen, nullptr, nullptr);
            if (fd < 0) {
                return;
            }
            if (drain_request) {
                std::string request;
                char chunk[4096];
                while (request.find("\r\n\r\n") == std::string::npos) {
                    const ssize_t n = ::recv(fd, chunk, sizeof(chunk), 0);
                    if (n <= 0) {
                        break;
                    }
                    request.append(chunk, static_cast<std::size_t>(n));
                }
            }
            (void)send_all(fd, m_payload);
            ::shutdown(fd, SHUT_WR);
            ::close(fd);
        });
    }
    ~OneShotServer() {
        if (m_thread.joinable()) {
            m_thread.join();
        }
        if (m_listen >= 0) {
            ::close(m_listen);
        }
    }
    OneShotServer(const OneShotServer &) = delete;
    OneShotServer &operator=(const OneShotServer &) = delete;

    [[nodiscard]] std::uint16_t port() const noexcept { return m_port; }

  private:
    int m_listen = -1;
    std::uint16_t m_port = 0;
    std::string m_payload;
    std::thread m_thread;
};

// Runs `task_factory()` on a fresh io_context and waits for it (the test's
// coroutine must stop the context when it is done).
template <typename Factory> void run_coro(Factory &&task_factory) {
    simple_http::corosio::io_context ioc(1);
    simple_http::capy::run_async(ioc.get_executor())(std::forward<Factory>(task_factory)());
    ioc.run();
}

} // namespace next_test

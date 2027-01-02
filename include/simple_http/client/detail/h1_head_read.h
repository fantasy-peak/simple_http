#pragma once

// Shared HTTP/1.1 response-head reader used by the one-shot client, the
// persistent connection, h2c upgrade, WebSocket/SSE handshakes and ClientStream.

#include <array>
#include <chrono>
#include <cstddef>
#include <memory>
#include <string_view>
#include <system_error>

#include <boost/capy/cond.hpp>
#include <boost/corosio/timeout.hpp>

#include "simple_http/client/detail/client_observation.h"
#include "simple_http/client/errors.h"
#include "simple_http/core/async_types.h"
#include "simple_http/detail/deadline.h"
#include "simple_http/engine/h1/parser.h"

namespace simple_http::detail {

struct H1HeadReadOptions {
    std::size_t max_header_bytes{0};
    // Bounds the whole head read; 0 disables it.
    std::chrono::milliseconds head_timeout{0};
    // Absolute deadline for a head phase that spans several calls (e.g. 1xx
    // responses); takes precedence over head_timeout.
    Deadline absolute_deadline = std::nullopt;
    // Skip 1xx responses and keep reading for the final head.
    bool skip_informational{false};
    // Some callers collapse any read failure to connection_reset.
    bool reset_on_read_error{false};
    // Optional observation state for the first-response-byte trace phase.
    std::shared_ptr<ClientObservation> observation;
    // When set, re-read every loop iteration so a deadline armed after the
    // request body finished writing can bound the remaining head.
    const Deadline *dynamic_deadline = nullptr;
    // With dynamic_deadline, an unset deadline means "not armed yet": wait
    // without a head timeout instead of starting one from head_timeout.
    bool defer_deadline_until_armed = false;
};

template <ByteStream Stream>
capy::task<Error> read_h1_response_head(Stream &stream, h1::H1ResponseParser &parser, H1HeadReadOptions options) {
    const auto current_deadline = [&]() -> Deadline {
        if (options.absolute_deadline.has_value()) {
            return options.absolute_deadline;
        }
        if (options.dynamic_deadline != nullptr) {
            if (options.dynamic_deadline->has_value()) {
                return *options.dynamic_deadline;
            }
            if (options.defer_deadline_until_armed) {
                return std::nullopt;
            }
        }
        return deadline_after(options.head_timeout);
    };
    std::size_t total_header_bytes = 0;
    const auto head_exceeds = [&](std::size_t extra) {
        if (options.max_header_bytes == 0) {
            return false;
        }
        return total_header_bytes >= options.max_header_bytes || extra > options.max_header_bytes - total_header_bytes;
    };
    for (;;) {
        auto state = parser.parse_head();
        while (state == h1::H1ResponseParser::State::NeedMore) {
            if (options.max_header_bytes != 0 && (total_header_bytes >= options.max_header_bytes ||
                                                  parser.buffered() >= options.max_header_bytes - total_header_bytes)) {
                co_return make_error_code(std::errc::message_size);
            }
            std::array<char, 8192> buffer{};
            std::size_t n = 0;
            const Deadline deadline = current_deadline();
            if (deadline.has_value()) {
                auto [ec, got] = co_await corosio::timeout(
                    stream.read_some(capy::mutable_buffer(buffer.data(), buffer.size())), *deadline);
                if (ec == capy::cond::timeout) {
                    co_return make_client_error(ClientErrc::response_head_timeout);
                }
                if (ec) {
                    if (ec == capy::cond::canceled) {
                        co_return ec;
                    }
                    co_return options.reset_on_read_error ? make_error_code(std::errc::connection_reset) : ec;
                }
                n = got;
            } else {
                auto [ec, got] = co_await stream.read_some(capy::mutable_buffer(buffer.data(), buffer.size()));
                if (ec) {
                    if (ec == capy::cond::canceled || ec == capy::cond::timeout) {
                        co_return ec;
                    }
                    co_return options.reset_on_read_error ? make_error_code(std::errc::connection_reset) : ec;
                }
                n = got;
            }
            if (n == 0) {
                co_return make_error_code(std::errc::connection_reset);
            }
            if (options.observation) {
                options.observation->note_got_first_response_byte();
            }
            parser.feed(std::string_view(buffer.data(), n));
            state = parser.parse_head();
        }
        if (head_exceeds(parser.consumed())) {
            co_return make_error_code(std::errc::message_size);
        }
        if (state == h1::H1ResponseParser::State::Error) {
            co_return make_error_code(std::errc::protocol_error);
        }
        if (options.skip_informational && parser.head().status < 200 && parser.head().status != 101) {
            total_header_bytes += parser.consumed();
            parser.reset_after_head();
            continue;
        }
        co_return Error{};
    }
}

} // namespace simple_http::detail

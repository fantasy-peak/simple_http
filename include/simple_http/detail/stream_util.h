#pragma once

// Shared full-write loop for byte streams.

#include <string_view>
#include <system_error>

#include "simple_http/core/async_types.h"

namespace simple_http::detail {

template <ByteStream Stream> capy::task<Error> stream_write_all(Stream &stream, std::string_view bytes) {
    while (!bytes.empty()) {
        auto [ec, written] = co_await stream.write_some(capy::const_buffer(bytes.data(), bytes.size()));
        if (ec) {
            co_return ec;
        }
        if (written == 0) {
            co_return make_error_code(std::errc::broken_pipe);
        }
        bytes.remove_prefix(written);
    }
    co_return Error{};
}

} // namespace simple_http::detail

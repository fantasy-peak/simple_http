#pragma once

// Core aliases for the coroutine API: capy tasks, std::error_code, and the
// Result<T...> shape used by fallible operations.

#include <boost/capy/buffers.hpp>
#include <boost/capy/ex/run_async.hpp>
#include <boost/capy/results.hpp>
#include <boost/capy/task.hpp>

#include <cstddef>
#include <system_error>

// Declared so the alias below compiles; include a concrete corosio header
// before using its types.
namespace boost::corosio {}

namespace simple_http {

namespace capy = boost::capy;
namespace corosio = boost::corosio;

using Task = capy::task<>;
using Error = std::error_code;

template <typename... Ts> using Result = capy::results<Ts...>;

template <typename Stream>
concept ByteStream = requires(Stream &stream, char *data, const char *const_data, std::size_t size) {
    stream.read_some(capy::mutable_buffer(data, size));
    stream.write_some(capy::const_buffer(const_data, size));
};

} // namespace simple_http

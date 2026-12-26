#pragma once

// Client-side byte stream with concrete alternatives for the transports the
// client owns directly. Keeping tcp_socket and openssl_stream as variant
// alternatives (instead of erasing everything into capy::any_stream) preserves
// their cancel() hook through TLS construction, connection pools and streaming
// responses. User streams supplied by dial_context use the erased arm.

#include <coroutine>
#include <cstddef>
#include <memory>
#include <system_error>
#include <type_traits>
#include <utility>
#include <variant>

#include <boost/capy/buffers.hpp>
#include <boost/capy/ex/await_context.hpp>
#include <boost/capy/io/any_stream.hpp>
#include <boost/capy/results.hpp>
#include <boost/corosio/openssl_stream.hpp>
#include <boost/corosio/tcp_socket.hpp>

#include "simple_http/core/async_types.h"

namespace simple_http {

class ClientByteStream {
  public:
    using Socket = corosio::tcp_socket;
    using TlsStream = corosio::openssl_stream;
    using ErasedStream = capy::any_stream;

    ClientByteStream() = default;
    ClientByteStream(Socket stream) : m_storage(std::in_place_index<1>, std::move(stream)) {}
    ClientByteStream(TlsStream stream) : m_storage(std::in_place_index<2>, std::move(stream)) {}
    ClientByteStream(ErasedStream stream) : m_storage(std::in_place_index<3>, std::move(stream)) {}
    ClientByteStream(std::unique_ptr<ErasedStream> stream) {
        if (stream) {
            m_storage.emplace<3>(std::move(*stream));
        }
    }
    template <ByteStream Stream>
        requires(!std::same_as<std::decay_t<Stream>, ClientByteStream> && !std::same_as<std::decay_t<Stream>, Socket> &&
                 !std::same_as<std::decay_t<Stream>, TlsStream> && !std::same_as<std::decay_t<Stream>, ErasedStream>)
    ClientByteStream(Stream &&stream) {
        m_storage.emplace<3>(ErasedStream(std::forward<Stream>(stream)));
    }

    ClientByteStream(ClientByteStream &&) noexcept = default;
    ClientByteStream &operator=(ClientByteStream &&) noexcept = default;
    ClientByteStream(const ClientByteStream &) = delete;
    ClientByteStream &operator=(const ClientByteStream &) = delete;

    [[nodiscard]] bool has_value() const noexcept { return m_storage.index() != 0; }
    [[nodiscard]] explicit operator bool() const noexcept { return has_value(); }
    // Concrete sockets/TLS streams support cancel(); erased user streams may not.
    [[nodiscard]] bool cancellable() const noexcept { return m_storage.index() == 1 || m_storage.index() == 2; }
    void reset() noexcept { m_storage = std::monostate{}; }

    [[nodiscard]] Socket *socket() noexcept { return std::get_if<1>(&m_storage); }
    [[nodiscard]] TlsStream *tls_stream() noexcept { return std::get_if<2>(&m_storage); }
    [[nodiscard]] ErasedStream *erased() noexcept { return std::get_if<3>(&m_storage); }

    void cancel() noexcept {
        if (auto *socket_stream = socket()) {
            socket_stream->cancel();
        } else if (auto *tls = tls_stream()) {
            tls->cancel();
        }
        // The erased arm has no cancel() surface.
    }

    // Moves the stream into the type-erased form required by WebSocket.
    [[nodiscard]] ErasedStream into_any() && {
        if (auto *socket_stream = socket()) {
            return ErasedStream(std::move(*socket_stream));
        }
        if (auto *tls = tls_stream()) {
            return ErasedStream(std::move(*tls));
        }
        if (auto *erased_stream = erased()) {
            return std::move(*erased_stream);
        }
        return ErasedStream{};
    }

    template <capy::MutableBufferSequence MB> capy::task<capy::results<std::size_t>> read_some(MB buffers) {
        if (auto *socket_stream = socket()) {
            co_return co_await socket_stream->read_some(std::move(buffers));
        }
        if (auto *tls = tls_stream()) {
            co_return co_await tls->read_some(std::move(buffers));
        }
        if (auto *erased_stream = erased()) {
            co_return co_await erased_stream->read_some(std::move(buffers));
        }
        co_return capy::results<std::size_t>{make_error_code(std::errc::bad_file_descriptor), 0};
    }

    template <capy::ConstBufferSequence CB> capy::task<capy::results<std::size_t>> write_some(CB buffers) {
        if (auto *socket_stream = socket()) {
            co_return co_await socket_stream->write_some(std::move(buffers));
        }
        if (auto *tls = tls_stream()) {
            co_return co_await tls->write_some(std::move(buffers));
        }
        if (auto *erased_stream = erased()) {
            co_return co_await erased_stream->write_some(std::move(buffers));
        }
        co_return capy::results<std::size_t>{make_error_code(std::errc::bad_file_descriptor), 0};
    }

  private:
    std::variant<std::monostate, Socket, TlsStream, ErasedStream> m_storage;
};

} // namespace simple_http

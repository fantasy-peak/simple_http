#pragma once

// Response body compression: gzip (zlib) and brotli, plus the Accept-Encoding
// negotiation and content-type rules that decide whether to use them.
//
// Compiled in unconditionally: zlib and brotli are dependencies of this
// library, like Boost.Corosio and OpenSSL. Whether compression actually takes
// effect is a runtime decision —
//   * server: a mounted middleware::compress config, evaluated per request
//     against the client's Accept-Encoding / Cache-Control: no-transform /
//     size / type rules;
//   * client: ClientConfig::auto_decompress and accept_encodings.
//
// Encoders and decoders share the wire-format code here; the policies are
// separate:
//   * server responses: middleware::compress (opt-in, per scope);
//   * server requests: middleware::request_decompression (opt-in, per scope);
//   * client responses: ClientConfig::auto_decompress (Go-like default).
// The server does not touch Content-Encoding unless that middleware is mounted.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include "simple_http/core/http_field.h"          // trim_ows / value_has_token
#include "simple_http/encoding/accept_encoding.h" // parse_accept_encoding / coding_q
#include "simple_http/encoding/compression.h"

#include <brotli/decode.h>
#include <brotli/encode.h>
#include <zlib.h>

namespace simple_http {

inline constexpr std::string_view kEncodingGzip = "gzip";
inline constexpr std::string_view kEncodingBrotli = "br";
inline constexpr std::string_view kEncodingIdentity = "identity";

// One Content-Encoding value, as far as this library understands it. A list of
// codings (gzip, br) is Unsupported: chaining decoders is deliberately out of
// scope, and treating a list as one coding would decode the wrong bytes.
enum class ContentCoding : std::uint8_t { Identity, Gzip, Brotli, Unsupported };

inline ContentCoding parse_content_coding(std::string_view value) {
    value = trim_ows(value);
    if (value.empty() || value.find(',') != std::string_view::npos) {
        return ContentCoding::Unsupported;
    }
    if (iequals_ci(value, kEncodingIdentity)) {
        return ContentCoding::Identity;
    }
    if (iequals_ci(value, kEncodingGzip) || iequals_ci(value, "x-gzip")) {
        return ContentCoding::Gzip;
    }
    if (iequals_ci(value, kEncodingBrotli)) {
        return ContentCoding::Brotli;
    }
    return ContentCoding::Unsupported;
}

// --- small text helpers ---------------------------------------------------

inline bool starts_with_ci(std::string_view s, std::string_view prefix) {
    return s.size() >= prefix.size() && iequals_ci(s.substr(0, prefix.size()), prefix);
}

inline bool ends_with_ci(std::string_view s, std::string_view suffix) {
    return s.size() >= suffix.size() && iequals_ci(s.substr(s.size() - suffix.size()), suffix);
}

// "text/html; charset=utf-8" -> "text/html"
inline std::string_view mime_essence(std::string_view content_type) {
    const auto semi = content_type.find(';');
    if (semi != std::string_view::npos) {
        content_type = content_type.substr(0, semi);
    }
    return trim_ows(content_type);
}

// `parse_qvalue` lives in core/qvalue.h so accept_encoding.h can use it without
// depending on this codec header.

// --- encoders -------------------------------------------------------------

// A streaming encoder. `write` may return an empty string (the codec is
// buffering) but never loses bytes; `finish` emits the tail and terminates the
// stream. One instance encodes exactly one response body.
class ContentEncoder {
  public:
    ContentEncoder() = default;
    virtual ~ContentEncoder() = default;
    ContentEncoder(const ContentEncoder &) = delete;
    ContentEncoder &operator=(const ContentEncoder &) = delete;
    ContentEncoder(ContentEncoder &&) = delete;
    ContentEncoder &operator=(ContentEncoder &&) = delete;
    virtual std::string write(std::string_view data) = 0;
    virtual std::string finish() = 0;
    // Emit bytes buffered by the codec without ending the stream (flush).
    virtual std::string flush() { return {}; }
    // False when the underlying codec failed to initialise (or failed while
    // streaming). Callers must not advertise Content-Encoding for an encoder
    // that cannot produce bytes: its write()/finish() return empty strings,
    // which look exactly like codec buffering.
    [[nodiscard]] virtual bool ok() const noexcept { return true; }
};

// One bounded decode step: at most `max_output` bytes of output plus whether
// this call hit the caller's cap.
struct BoundedDecodeResult {
    std::string data;
    bool limit_exceeded{false};
};

// The decoding counterpart, used by the client. `write` returns whatever could
// be decoded so far - empty is normal, since the codec may be waiting for more
// input - and never loses bytes. `finish` is called once at end-of-body and
// marks a truncated stream as failed; `failed` reports malformed input, so a
// caller can refuse half a body instead of passing it off as whole. One
// instance decodes exactly one body.
class ContentDecoder {
  public:
    ContentDecoder() = default;
    virtual ~ContentDecoder() = default;
    ContentDecoder(const ContentDecoder &) = delete;
    ContentDecoder &operator=(const ContentDecoder &) = delete;
    ContentDecoder(ContentDecoder &&) = delete;
    ContentDecoder &operator=(ContentDecoder &&) = delete;
    virtual std::string write(std::string_view data) = 0;
    virtual std::string finish() = 0;
    virtual bool failed() const = 0;

    // Bounded variants for untrusted input (the server's request
    // decompression). `max_output` is an absolute cap for this call; when the
    // codec would exceed it, the result carries at most that many bytes and
    // `limit_exceeded`. The stream is not usable afterwards - the caller is
    // expected to fail the body. The default cannot bound a third-party
    // codec's allocation; the bundled gzip/brotli decoders override it.
    virtual BoundedDecodeResult write_bounded(std::string_view data, std::size_t max_output) {
        auto out = write(data);
        if (out.size() > max_output) {
            out.resize(max_output);
            return {std::move(out), true};
        }
        return {std::move(out), false};
    }
    virtual BoundedDecodeResult finish_bounded(std::size_t max_output) {
        auto out = finish();
        if (out.size() > max_output) {
            out.resize(max_output);
            return {std::move(out), true};
        }
        return {std::move(out), false};
    }
};

namespace detail {

// Stack buffer used by every streaming codec step.
inline constexpr std::size_t kCodecChunkBytes = 16 * 1024;

inline std::string zlib_run(z_stream &zs, bool &ok, std::string_view data, int flush) {
    // zlib's avail_in is a 32-bit uInt. Feeding a longer view in one go
    // truncates it and produces a "valid" stream for a prefix only, so stream
    // the input in chunks zlib can represent.
    std::size_t remaining = data.size();
    const char *input = data.data();
    std::string out;
    do {
        const std::size_t feed = std::min<std::size_t>(remaining, std::numeric_limits<uInt>::max());
        zs.next_in = reinterpret_cast<Bytef *>(const_cast<char *>(input));
        zs.avail_in = static_cast<uInt>(feed);
        for (;;) {
            std::array<char, kCodecChunkBytes> buf;
            zs.next_out = reinterpret_cast<Bytef *>(buf.data());
            zs.avail_out = buf.size();
            const int rc = ::deflate(&zs, flush);
            out.append(buf.data(), buf.size() - zs.avail_out);
            if (rc == Z_STREAM_END) {
                return out;
            }
            // Z_BUF_ERROR is not a failure: with Z_NO_FLUSH it means "not
            // enough input to produce output yet", which is the normal state
            // after a small write. Treating it as fatal silently swallowed
            // everything that followed.
            if (rc == Z_BUF_ERROR) {
                break;
            }
            if (rc != Z_OK) {
                ok = false;
                return out;
            }
            // Z_OK: keep going while input remains, or the output buffer filled
            // up (which means the codec still has bytes to give us).
            if (zs.avail_in == 0 && zs.avail_out != 0) {
                break;
            }
        }
        input += feed;
        remaining -= feed;
    } while (remaining > 0);
    return out;
}

inline std::string brotli_run(BrotliEncoderState *st, bool &ok, std::string_view data, BrotliEncoderOperation op) {
    std::size_t avail_in = data.size();
    const std::uint8_t *next_in = reinterpret_cast<const std::uint8_t *>(data.data());
    std::string out;
    for (;;) {
        std::array<std::uint8_t, kCodecChunkBytes> buf;
        std::size_t avail_out = buf.size();
        std::uint8_t *next_out = buf.data();
        std::size_t total_out = 0;
        if (!::BrotliEncoderCompressStream(st, op, &avail_in, &next_in, &avail_out, &next_out, &total_out)) {
            ok = false;
            break;
        }
        out.append(reinterpret_cast<const char *>(buf.data()), buf.size() - avail_out);
        if (op == BROTLI_OPERATION_FINISH) {
            if (::BrotliEncoderIsFinished(st)) {
                break;
            }
        } else if (!::BrotliEncoderHasMoreOutput(st) && avail_in == 0) {
            break;
        }
    }
    return out;
}

class GzipEncoder final : public ContentEncoder {
  public:
    explicit GzipEncoder(int level) {
        // windowBits 15 + 16 selects the gzip container (RFC 1952) over a raw
        // deflate stream, which is what `Content-Encoding: gzip` promises.
        m_ok = ::deflateInit2(&m_zs, level, Z_DEFLATED, 15 + 16, 8, Z_DEFAULT_STRATEGY) == Z_OK;
        m_initialized = m_ok;
    }
    ~GzipEncoder() override {
        if (m_initialized) {
            ::deflateEnd(&m_zs);
        }
    }

    std::string write(std::string_view data) override {
        if (!m_ok || data.empty()) {
            return {};
        }
        return zlib_run(m_zs, m_ok, data, Z_NO_FLUSH);
    }
    std::string finish() override {
        if (!m_ok) {
            return {};
        }
        return zlib_run(m_zs, m_ok, {}, Z_FINISH);
    }
    std::string flush() override {
        if (!m_ok) {
            return {};
        }
        return zlib_run(m_zs, m_ok, {}, Z_SYNC_FLUSH);
    }
    [[nodiscard]] bool ok() const noexcept override { return m_ok; }

  private:
    z_stream m_zs{};
    bool m_ok{false};
    bool m_initialized{false};
};

class BrotliEncoderImpl final : public ContentEncoder {
  public:
    explicit BrotliEncoderImpl(int quality) {
        m_st = ::BrotliEncoderCreateInstance(nullptr, nullptr, nullptr);
        if (m_st) {
            ::BrotliEncoderSetParameter(m_st, BROTLI_PARAM_QUALITY, static_cast<std::uint32_t>(quality));
        }
    }
    ~BrotliEncoderImpl() override {
        if (m_st) {
            ::BrotliEncoderDestroyInstance(m_st);
        }
    }

    std::string write(std::string_view data) override {
        if (!m_st || !m_ok || data.empty()) {
            return {};
        }
        return brotli_run(m_st, m_ok, data, BROTLI_OPERATION_PROCESS);
    }
    std::string finish() override {
        if (!m_st || !m_ok) {
            return {};
        }
        return brotli_run(m_st, m_ok, {}, BROTLI_OPERATION_FINISH);
    }
    std::string flush() override {
        if (!m_st || !m_ok) {
            return {};
        }
        return brotli_run(m_st, m_ok, {}, BROTLI_OPERATION_FLUSH);
    }
    [[nodiscard]] bool ok() const noexcept override { return m_st != nullptr && m_ok; }

  private:
    BrotliEncoderState *m_st{nullptr};
    bool m_ok{true};
};

// --- decoders -------------------------------------------------------------

class GzipDecoder final : public ContentDecoder {
  public:
    GzipDecoder() {
        // windowBits 15 + 16: the gzip container, matching the encoder.
        if (::inflateInit2(&m_zs, 15 + 16) != Z_OK) {
            m_failed = true;
        }
    }
    ~GzipDecoder() override {
        if (m_zs.state != nullptr) { // only set once inflateInit2 succeeded
            ::inflateEnd(&m_zs);
        }
    }

    std::string write(std::string_view data) override {
        auto result = run(data, std::numeric_limits<std::size_t>::max());
        return std::move(result.data);
    }
    BoundedDecodeResult write_bounded(std::string_view data, std::size_t max_output) override {
        return run(data, max_output);
    }

    // inflate has no flush step: the stream ends where the data says it does,
    // so reaching here without Z_STREAM_END means the body was truncated.
    std::string finish() override {
        if (!m_stream_end) {
            m_failed = true;
        }
        return {};
    }

    bool failed() const override { return m_failed; }

  private:
    BoundedDecodeResult run(std::string_view data, std::size_t max_output) {
        if (m_failed) {
            return {};
        }
        std::string out;
        std::size_t offset = 0;
        while (offset < data.size()) {
            // zlib's avail_in is a 32-bit uInt; feeding a longer view in one go
            // truncates it and decodes only a prefix. Stream in representable
            // chunks, as the encoder does.
            if (m_stream_end) {
                // A member ended on an earlier call. Trailing zero padding is
                // ignored; the first non-zero byte starts another member.
                while (offset < data.size() && data[offset] == '\0') {
                    ++offset;
                }
                if (offset == data.size()) {
                    break;
                }
                if (::inflateReset(&m_zs) != Z_OK) {
                    m_failed = true;
                    return {std::move(out), false};
                }
                m_stream_end = false;
            }
            const std::size_t feed = std::min<std::size_t>(data.size() - offset, std::numeric_limits<uInt>::max());
            m_zs.next_in = reinterpret_cast<Bytef *>(const_cast<char *>(data.data() + offset));
            m_zs.avail_in = static_cast<uInt>(feed);
            bool padding_tail = false;
            for (;;) {
                std::array<char, kCodecChunkBytes> buf;
                m_zs.next_out = reinterpret_cast<Bytef *>(buf.data());
                m_zs.avail_out = buf.size();
                const int rc = ::inflate(&m_zs, Z_NO_FLUSH);
                const std::size_t produced = buf.size() - m_zs.avail_out;
                const std::size_t room = max_output > out.size() ? max_output - out.size() : 0;
                if (produced > room) {
                    out.append(buf.data(), room);
                    return {std::move(out), true};
                }
                out.append(buf.data(), produced);
                if (rc == Z_STREAM_END) {
                    m_stream_end = true;
                    if (m_zs.avail_in == 0) {
                        break;
                    }
                    // RFC 1952 allows a gzip file to be a series of concatenated
                    // members (`cat a.gz b.gz`). Trailing zero padding is common
                    // and is not another member; anything else starts one, so
                    // reset the inflate state (preserving the input cursor) and
                    // continue.
                    bool padding_only = true;
                    for (uInt i = 0; i < m_zs.avail_in; ++i) {
                        if (m_zs.next_in[i] != 0) {
                            padding_only = false;
                            break;
                        }
                    }
                    if (padding_only) {
                        padding_tail = true;
                        break;
                    }
                    // Skip any zero padding before a following member.
                    uInt skip = 0;
                    while (skip < m_zs.avail_in && m_zs.next_in[skip] == 0) {
                        ++skip;
                    }
                    Bytef *next_in = m_zs.next_in + skip;
                    const uInt avail_in = m_zs.avail_in - skip;
                    if (::inflateReset(&m_zs) != Z_OK) {
                        m_failed = true;
                        return {std::move(out), false};
                    }
                    m_zs.next_in = next_in;
                    m_zs.avail_in = avail_in;
                    m_stream_end = false; // more members still to decode
                    continue;
                }
                if (rc == Z_OK) {
                    if (m_zs.avail_in == 0 && m_zs.avail_out != 0) {
                        break; // consumed everything it could; more input will come
                    }
                    continue; // output buffer filled: there is more to collect
                }
                if (rc == Z_BUF_ERROR) {
                    break; // not enough input to make progress - not an error
                }
                m_failed = true;
                return {std::move(out), false};
            }
            if (padding_tail) {
                break;
            }
            const std::size_t consumed = feed - m_zs.avail_in;
            offset += consumed;
            if (consumed == 0) {
                break; // no progress on this chunk; the next write retries
            }
        }
        return {std::move(out), false};
    }

    z_stream m_zs{};
    bool m_stream_end{false};
    bool m_failed{false};
};

class BrotliDecoderImpl final : public ContentDecoder {
  public:
    BrotliDecoderImpl() {
        m_st = ::BrotliDecoderCreateInstance(nullptr, nullptr, nullptr);
        if (!m_st) {
            m_failed = true;
        }
    }
    ~BrotliDecoderImpl() override {
        if (m_st) {
            ::BrotliDecoderDestroyInstance(m_st);
        }
    }

    std::string write(std::string_view data) override {
        auto result = run(data, std::numeric_limits<std::size_t>::max());
        return std::move(result.data);
    }
    BoundedDecodeResult write_bounded(std::string_view data, std::size_t max_output) override {
        return run(data, max_output);
    }

    BoundedDecodeResult run(std::string_view data, std::size_t max_output) {
        if (!m_st || m_failed) {
            return {};
        }
        if (m_stream_end) {
            if (!data.empty()) {
                m_failed = true; // trailing bytes after a complete Brotli stream
            }
            return {};
        }
        std::size_t avail_in = data.size();
        const std::uint8_t *next_in = reinterpret_cast<const std::uint8_t *>(data.data());
        std::string out;
        bool limit_exceeded = false;
        for (;;) {
            std::array<std::uint8_t, kCodecChunkBytes> buf;
            std::size_t avail_out = buf.size();
            std::uint8_t *next_out = buf.data();
            const BrotliDecoderResult rc =
                ::BrotliDecoderDecompressStream(m_st, &avail_in, &next_in, &avail_out, &next_out, nullptr);
            const std::size_t produced = buf.size() - avail_out;
            const std::size_t room = max_output > out.size() ? max_output - out.size() : 0;
            if (produced > room) {
                out.append(reinterpret_cast<const char *>(buf.data()), room);
                limit_exceeded = true;
                break;
            }
            out.append(reinterpret_cast<const char *>(buf.data()), produced);
            if (rc == BROTLI_DECODER_RESULT_SUCCESS) {
                m_stream_end = true;
                if (avail_in != 0) {
                    m_failed = true; // trailing garbage in the same buffer
                }
                break;
            }
            if (rc == BROTLI_DECODER_RESULT_NEEDS_MORE_OUTPUT) {
                continue;
            }
            if (rc == BROTLI_DECODER_RESULT_NEEDS_MORE_INPUT) {
                break;
            }
            m_failed = true; // ERROR
            break;
        }
        return {std::move(out), limit_exceeded};
    }

    std::string finish() override {
        if (!m_stream_end) {
            m_failed = true;
        }
        return {};
    }

    bool failed() const override { return m_failed; }

  private:
    BrotliDecoderState *m_st{nullptr};
    bool m_stream_end{false};
    bool m_failed{false};
};

} // namespace detail

// Returns nullptr when `encoding` is unknown or the codec failed to start.
[[nodiscard]] inline std::unique_ptr<ContentEncoder> make_encoder(std::string_view encoding,
                                                                  const CompressionConfig &config) {
    std::unique_ptr<ContentEncoder> encoder;
    const ContentCoding coding = parse_content_coding(encoding);
    if (coding == ContentCoding::Gzip) {
        encoder = std::make_unique<detail::GzipEncoder>(config.gzip_level);
    } else if (coding == ContentCoding::Brotli) {
        encoder = std::make_unique<detail::BrotliEncoderImpl>(config.brotli_quality);
    } else {
        return nullptr;
    }
    // A non-null encoder that never produces bytes would make the streaming
    // sink advertise Content-Encoding and then send an empty body.
    if (!encoder->ok()) {
        return nullptr;
    }
    return encoder;
}

// Returns nullptr when `encoding` is unknown or is `identity` - the caller then
// leaves the body alone.
[[nodiscard]] inline std::unique_ptr<ContentDecoder> make_decoder(std::string_view encoding) {
    switch (parse_content_coding(encoding)) {
    case ContentCoding::Gzip:
        return std::make_unique<detail::GzipDecoder>();
    case ContentCoding::Brotli:
        return std::make_unique<detail::BrotliDecoderImpl>();
    default:
        return nullptr;
    }
}

// Compresses a whole buffer with one call. Falls back to a copy when the
// encoding is unavailable, so callers never have to check.
inline std::string compress_all(std::string_view encoding, std::string_view in, const CompressionConfig &config) {
    auto encoder = make_encoder(encoding, config);
    if (!encoder) {
        return std::string{in};
    }
    std::string out = encoder->write(in);
    out += encoder->finish();
    return out;
}

// Decodes a whole buffer in one call, for callers that already hold the bytes.
// Unknown encodings and malformed streams both come back unchanged: this never
// throws and never loses data. A caller that must tell those apart - the
// streaming client does - uses make_decoder directly.
inline std::string decompress_all(std::string_view encoding, std::string_view in) {
    auto decoder = make_decoder(encoding);
    if (!decoder) {
        return std::string{in};
    }
    std::string out = decoder->write(in);
    out += decoder->finish();
    if (decoder->failed()) {
        return std::string{in};
    }
    return out;
}

// --- negotiation ----------------------------------------------------------

// Picks the best encoding the client accepts and we can produce, honouring
// q-values and the `*` wildcard. Returns nullopt to send the body unchanged,
// which is also the answer whenever compression is disabled or unavailable.
//
// Ties go to brotli: at equal quality it produces a smaller body, and the extra
// CPU is the caller's choice (they enabled compression).
inline std::optional<std::string> negotiate_encoding(const AcceptEncoding &ae, const CompressionConfig &config) {
    if (!config.enabled) {
        return std::nullopt;
    }

    // coding_q resolves an explicit value or the `*` wildcard; -1 (not
    // mentioned and no wildcard) is not acceptable, exactly like q=0.
    const double q_brotli = coding_q(ae.br, ae);
    const double q_gzip = coding_q(ae.gzip, ae);

    if (q_brotli > 0 && q_brotli >= q_gzip) {
        return std::string{kEncodingBrotli};
    }
    if (q_gzip > 0) {
        return std::string{kEncodingGzip};
    }
    return std::nullopt;
}

// Header spelling. Callers that already parsed the field (the compressing sink
// does, to decide whether to wrap at all) use the AcceptEncoding overload above
// instead of parsing a second time.
inline std::optional<std::string> negotiate_encoding(std::string_view accept_encoding,
                                                     const CompressionConfig &config) {
    if (!config.enabled || accept_encoding.empty()) {
        return std::nullopt;
    }
    return negotiate_encoding(parse_accept_encoding(accept_encoding), config);
}

// --- content-type rule ----------------------------------------------------

// The built-in rule. Textual types compress well; containers that are already
// entropy-coded (images, media, fonts, archives) do not - compressing them
// costs CPU and can make the body *larger*. Unknown types are left alone: a
// wrong "no" ships a few extra bytes, a wrong "yes" burns CPU on every response
// for nothing.
inline bool default_compressible_type(std::string_view essence) {
    // Media types are case-insensitive (RFC 9110 §8.3), so every comparison here
    // is too - a client that sends "APPLICATION/JSON" means the same thing.
    //
    // Server-sent events are the exception to the text/* rule. The whole point of
    // the format is that each event reaches the client as it happens, and a
    // compressed body gives the codec nothing to emit until it has buffered
    // enough to be worth a block — so the events would sit inside zlib and an
    // EventSource would simply look stalled. The streaming path has no flush to
    // force them out (see ContentEncoder), which is why the type is excluded
    // rather than left to careful configuration.
    if (iequals_ci(essence, "text/event-stream")) {
        return false;
    }
    if (starts_with_ci(essence, "text/")) {
        return true;
    }
    if (iequals_ci(essence, "image/svg+xml")) {
        return true; // XML, despite the image/ prefix
    }
    if (starts_with_ci(essence, "image/") || starts_with_ci(essence, "video/") || starts_with_ci(essence, "audio/") ||
        starts_with_ci(essence, "font/")) {
        return false;
    }
    if (ends_with_ci(essence, "+json") || ends_with_ci(essence, "+xml")) {
        return true;
    }
    return iequals_ci(essence, "application/json") || iequals_ci(essence, "application/javascript") ||
           iequals_ci(essence, "application/x-javascript") || iequals_ci(essence, "application/xml") ||
           iequals_ci(essence, "application/xhtml+xml") || iequals_ci(essence, "application/rss+xml") ||
           iequals_ci(essence, "application/atom+xml");
}

// A non-empty config.types replaces the built-in rule entirely.
inline bool is_compressible_type(std::string_view content_type, const CompressionConfig &config) {
    const std::string_view essence = mime_essence(content_type);
    if (essence.empty()) {
        return false;
    }
    if (!config.types.empty()) {
        for (const std::string &allowed : config.types) {
            if (iequals_ci(allowed, essence)) {
                return true;
            }
        }
        return false;
    }
    return default_compressible_type(essence);
}

} // namespace simple_http

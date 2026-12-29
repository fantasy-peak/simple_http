#pragma once

// HTTP/2 frame constants and the 9-octet frame header (RFC 7540 §4.1),
// framework-free. The frame-type / flag / settings / error enumerations and the
// big-endian header layout follow RFC 7540 §6; they are expressed as plain
// constants plus a small parse/serialize pair over std::string_view, with no
// framework coupling.

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace simple_http::h2 {

// Frame types (RFC 7540 §6).
enum class H2FrameType : uint8_t {
    Data = 0x0,
    Headers = 0x1,
    Priority = 0x2,
    RstStream = 0x3,
    Settings = 0x4,
    PushPromise = 0x5,
    Ping = 0x6,
    Goaway = 0x7,
    WindowUpdate = 0x8,
    Continuation = 0x9,
};

// Frame flags (bit values are shared across several frame types).
inline constexpr uint8_t H2_FLAG_END_STREAM = 0x01;  // DATA, HEADERS
inline constexpr uint8_t H2_FLAG_ACK = 0x01;         // SETTINGS, PING
inline constexpr uint8_t H2_FLAG_END_HEADERS = 0x04; // HEADERS, CONTINUATION, PUSH_PROMISE
inline constexpr uint8_t H2_FLAG_PADDED = 0x08;      // DATA, HEADERS, PUSH_PROMISE
inline constexpr uint8_t H2_FLAG_PRIORITY = 0x20;    // HEADERS

// SETTINGS parameter identifiers (RFC 7540 §6.5.2).
inline constexpr uint16_t H2_SETTINGS_HEADER_TABLE_SIZE = 0x1;
inline constexpr uint16_t H2_SETTINGS_ENABLE_PUSH = 0x2;
inline constexpr uint16_t H2_SETTINGS_MAX_CONCURRENT_STREAMS = 0x3;
inline constexpr uint16_t H2_SETTINGS_INITIAL_WINDOW_SIZE = 0x4;
inline constexpr uint16_t H2_SETTINGS_MAX_FRAME_SIZE = 0x5;
inline constexpr uint16_t H2_SETTINGS_MAX_HEADER_LIST_SIZE = 0x6;
// RFC 8441: opt-in to extended CONNECT, which is how a WebSocket runs over
// HTTP/2. Advertised as 1 by default (see H2Limits::enable_connect_protocol).
inline constexpr uint16_t H2_SETTINGS_ENABLE_CONNECT_PROTOCOL = 0x8;

// Error codes (RFC 7540 §7).
inline constexpr uint32_t H2_NO_ERROR = 0x0;
inline constexpr uint32_t H2_PROTOCOL_ERROR = 0x1;
inline constexpr uint32_t H2_INTERNAL_ERROR = 0x2;
inline constexpr uint32_t H2_FLOW_CONTROL_ERROR = 0x3;
inline constexpr uint32_t H2_STREAM_CLOSED = 0x5;
inline constexpr uint32_t H2_FRAME_SIZE_ERROR = 0x6;
inline constexpr uint32_t H2_REFUSED_STREAM = 0x7;
inline constexpr uint32_t H2_CANCEL = 0x8;
inline constexpr uint32_t H2_COMPRESSION_ERROR = 0x9;
inline constexpr uint32_t H2_ENHANCE_YOUR_CALM = 0xb;

// The 9-octet frame header: 24-bit length, 8-bit type, 8-bit flags,
// 1-bit reserved + 31-bit stream id.
inline constexpr std::size_t kH2FrameHeaderSize = 9;

// The client connection preface (RFC 7540 §3.5).
inline constexpr std::string_view kH2ClientPreface = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";

struct H2FrameHeader {
    uint32_t length = 0; // payload length (24-bit)
    uint8_t type = 0;    // H2FrameType
    uint8_t flags = 0;
    uint32_t stream_id = 0; // 31-bit (reserved bit cleared)

    bool has_flag(uint8_t f) const { return (flags & f) != 0; }
};

// Parses a 9-octet frame header from the front of `buf`. Returns false if
// fewer than 9 bytes are available.
inline bool parse_frame_header(std::string_view buf, H2FrameHeader &out) {
    if (buf.size() < kH2FrameHeaderSize)
        return false;
    auto b = [&](std::size_t i) { return static_cast<uint32_t>(static_cast<unsigned char>(buf[i])); };
    out.length = (b(0) << 16) | (b(1) << 8) | b(2);
    out.type = static_cast<uint8_t>(b(3));
    out.flags = static_cast<uint8_t>(b(4));
    out.stream_id = ((b(5) & 0x7F) << 24) | (b(6) << 16) | (b(7) << 8) | b(8);
    return true;
}

// Appends a 9-octet frame header to `out`.
inline void serialize_frame_header(std::string &out, uint32_t length, uint8_t type, uint8_t flags, uint32_t stream_id) {
    out.push_back(static_cast<char>((length >> 16) & 0xFF));
    out.push_back(static_cast<char>((length >> 8) & 0xFF));
    out.push_back(static_cast<char>(length & 0xFF));
    out.push_back(static_cast<char>(type));
    out.push_back(static_cast<char>(flags));
    out.push_back(static_cast<char>((stream_id >> 24) & 0x7F));
    out.push_back(static_cast<char>((stream_id >> 16) & 0xFF));
    out.push_back(static_cast<char>((stream_id >> 8) & 0xFF));
    out.push_back(static_cast<char>(stream_id & 0xFF));
}

// Reads a 32-bit big-endian integer at `buf[off]` (caller ensures bounds).
inline uint32_t read_u32(std::string_view buf, std::size_t off) {
    return (static_cast<uint32_t>(static_cast<unsigned char>(buf[off])) << 24) |
           (static_cast<uint32_t>(static_cast<unsigned char>(buf[off + 1])) << 16) |
           (static_cast<uint32_t>(static_cast<unsigned char>(buf[off + 2])) << 8) |
           static_cast<uint32_t>(static_cast<unsigned char>(buf[off + 3]));
}

// Appends a 32-bit big-endian integer, the write-side counterpart of read_u32.
inline void append_u32(std::string &out, uint32_t v) {
    out.push_back(static_cast<char>((v >> 24) & 0xFF));
    out.push_back(static_cast<char>((v >> 16) & 0xFF));
    out.push_back(static_cast<char>((v >> 8) & 0xFF));
    out.push_back(static_cast<char>(v & 0xFF));
}

// Well-known SETTINGS values from one SETTINGS payload. Unknown identifiers are
// ignored (RFC 9113 §6.5.2); duplicate known identifiers and out-of-range
// values are rejected by parse_settings below.
struct H2SettingsValues {
    std::optional<uint32_t> header_table_size;
    std::optional<uint32_t> enable_push;
    std::optional<uint32_t> max_concurrent_streams;
    std::optional<uint32_t> initial_window_size;
    std::optional<uint32_t> max_frame_size;
    std::optional<uint32_t> max_header_list_size;
    std::optional<uint32_t> enable_connect_protocol;
};

// Error category for a SETTINGS payload that cannot be applied. The HTTP/2
// connection error codes differ per setting: a truncated payload is
// FRAME_SIZE_ERROR, an out-of-range non-flow setting is PROTOCOL_ERROR, and an
// oversized SETTINGS_INITIAL_WINDOW_SIZE is FLOW_CONTROL_ERROR.
enum class H2SettingsError { None, FrameSize, Protocol, FlowControl };

struct H2SettingsParseResult {
    std::optional<H2SettingsValues> values;
    H2SettingsError error{H2SettingsError::None};
};

// Parses a SETTINGS payload in wire order. Later values for a repeated
// identifier replace earlier ones (RFC 9113 §6.5.2), while an invalid value is
// rejected at the position it appears. Validation happens before assignment so
// a later legal duplicate cannot mask an earlier illegal value.
[[nodiscard]] inline H2SettingsParseResult parse_settings_result(std::string_view payload) {
    if (payload.size() % 6 != 0) {
        return {std::nullopt, H2SettingsError::FrameSize};
    }
    constexpr uint32_t kMaxWindow = 0x7FFFFFFFU;
    constexpr uint32_t kDefaultMaxFrame = 16384;
    constexpr uint32_t kMaxFrameLimit = 16777215;
    H2SettingsValues out;
    for (std::size_t pos = 0; pos < payload.size(); pos += 6) {
        const auto id = static_cast<uint16_t>((static_cast<unsigned char>(payload[pos]) << 8) |
                                              static_cast<unsigned char>(payload[pos + 1]));
        const uint32_t value = read_u32(payload, pos + 2);
        switch (id) {
        case H2_SETTINGS_HEADER_TABLE_SIZE:
            out.header_table_size = value;
            break;
        case H2_SETTINGS_ENABLE_PUSH:
            if (value > 1) {
                return {std::nullopt, H2SettingsError::Protocol};
            }
            out.enable_push = value;
            break;
        case H2_SETTINGS_MAX_CONCURRENT_STREAMS:
            out.max_concurrent_streams = value;
            break;
        case H2_SETTINGS_INITIAL_WINDOW_SIZE:
            if (value > kMaxWindow) {
                return {std::nullopt, H2SettingsError::FlowControl};
            }
            out.initial_window_size = value;
            break;
        case H2_SETTINGS_MAX_FRAME_SIZE:
            if (value < kDefaultMaxFrame || value > kMaxFrameLimit) {
                return {std::nullopt, H2SettingsError::Protocol};
            }
            out.max_frame_size = value;
            break;
        case H2_SETTINGS_MAX_HEADER_LIST_SIZE:
            out.max_header_list_size = value;
            break;
        case H2_SETTINGS_ENABLE_CONNECT_PROTOCOL:
            if (value > 1) {
                return {std::nullopt, H2SettingsError::Protocol};
            }
            out.enable_connect_protocol = value;
            break;
        default:
            break;
        }
    }
    return {out, H2SettingsError::None};
}

[[nodiscard]] inline std::optional<H2SettingsValues> parse_settings(std::string_view payload) {
    return parse_settings_result(payload).values;
}

} // namespace simple_http::h2

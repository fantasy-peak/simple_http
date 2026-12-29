#pragma once

// permessage-deflate (RFC 7692) for the coroutine tree. Needs only zlib.
//
// Negotiation parses the client's Sec-WebSocket-Extensions offer and renders
// the response value. The codec keeps one DEFLATE stream per direction with
// context takeover across messages unless a no_context_takeover parameter was
// negotiated.
//
// Wire rules (RFC 7692 §7.2): messages deflate with Z_SYNC_FLUSH and the
// trailing 00 00 ff ff marker is stripped; the receiver feeds that marker back
// when the message ends. RSV1 marks the first frame of a compressed message
// only. Empty messages are never compressed.

#include <array>
#include <cstddef>
#include <cstring>
#include <limits>
#include <optional>
#include <string>
#include <string_view>

#include <zlib.h>

#include "simple_http/core/http_field.h" // trim_ows
#include "simple_http/core/types.h"      // iequals_ci
#include "simple_http/proto/headers.h"

namespace simple_http {

// Accepted permessage-deflate parameters, named from the server's point of
// view: server_* govern our encoder, client_* the decoder of inbound messages.
struct WebSocketDeflateConfig {
    bool enabled = false;
    bool server_no_context_takeover = false;        // reset our encoder per message
    bool client_no_context_takeover = false;        // reset our decoder per message
    int server_window_bits = 15;                    // our encoder LZ77 window (8..15)
    int client_window_bits = 15;                    // our decoder window (8..15)
    bool client_offered_server_window_bits = false; // echo in response
    bool echo_client_window_bits = false;
};

namespace detail {

inline bool websocket_part_is_permessage_deflate(std::string_view part) {
    const std::size_t semi = part.find(';');
    return iequals_ci(trim_ows(part.substr(0, semi)), "permessage-deflate");
}

} // namespace detail

std::optional<WebSocketDeflateConfig> websocket_parse_one_deflate_part(std::string_view part);

// Parses a client's Sec-WebSocket-Extensions value. Returns the config to
// enable when a valid permessage-deflate offer is present. A declined offer is
// a non-negotiation, not a handshake failure (RFC 7692 §5).
inline std::optional<WebSocketDeflateConfig> websocket_parse_deflate_offer(std::string_view extensions) {
    std::size_t pos = 0;
    while (pos <= extensions.size()) {
        const std::size_t comma = extensions.find(',', pos);
        const std::string_view part =
            trim_ows(extensions.substr(pos, comma == std::string_view::npos ? std::string_view::npos : comma - pos));
        pos = comma == std::string_view::npos ? extensions.size() + 1 : comma + 1;
        if (part.empty()) {
            continue;
        }
        if (!detail::websocket_part_is_permessage_deflate(part)) {
            continue; // some other extension
        }
        if (auto cfg = websocket_parse_one_deflate_part(part)) {
            return cfg; // client preference order: first acceptable offer wins
        }
        // Malformed alternative: a later one may be valid.
    }
    return std::nullopt;
}

// Parses one permessage-deflate offer. nullopt when it cannot be honoured:
// unknown/duplicate parameter, value on a valueless parameter, bad bits.
inline std::optional<WebSocketDeflateConfig> websocket_parse_one_deflate_part(std::string_view part) {
    WebSocketDeflateConfig cfg;
    std::optional<bool> offered_snct, offered_cnct;
    std::optional<int> offered_server_bits, offered_client_bits;
    bool client_bits_bare = false;

    const std::size_t semi = part.find(';');
    std::size_t p = semi == std::string_view::npos ? part.size() : semi + 1;
    while (p <= part.size()) {
        const std::size_t next_semi = part.find(';', p);
        const std::string_view token =
            trim_ows(part.substr(p, next_semi == std::string_view::npos ? std::string_view::npos : next_semi - p));
        p = next_semi == std::string_view::npos ? part.size() + 1 : next_semi + 1;
        if (token.empty()) {
            continue;
        }
        const std::size_t eq = token.find('=');
        const std::string_view pname = trim_ows(token.substr(0, eq));
        std::string_view pvalue{};
        if (eq != std::string_view::npos) {
            pvalue = trim_ows(token.substr(eq + 1));
        }

        const auto bits8_15 = [](std::string_view v) -> std::optional<int> {
            if (v.size() == 1 && v[0] >= '8' && v[0] <= '9') {
                return v[0] - '0';
            }
            if (v.size() == 2 && v[0] == '1' && v[1] >= '0' && v[1] <= '5') {
                return 10 + (v[1] - '0');
            }
            return std::nullopt;
        };

        if (iequals_ci(pname, "server_no_context_takeover")) {
            if (offered_snct || !pvalue.empty()) {
                return std::nullopt;
            }
            offered_snct = true;
        } else if (iequals_ci(pname, "client_no_context_takeover")) {
            if (offered_cnct || !pvalue.empty()) {
                return std::nullopt;
            }
            offered_cnct = true;
        } else if (iequals_ci(pname, "server_max_window_bits")) {
            if (offered_server_bits) {
                return std::nullopt;
            }
            auto bits = bits8_15(pvalue);
            // zlib raw deflate cannot initialise with windowBits 8; decline
            // rather than advertise a window we cannot encode with.
            if (!bits || *bits == 8) {
                return std::nullopt;
            }
            offered_server_bits = bits;
        } else if (iequals_ci(pname, "client_max_window_bits")) {
            if (offered_client_bits || client_bits_bare) {
                return std::nullopt;
            }
            if (pvalue.empty()) {
                client_bits_bare = true;
            } else {
                auto bits = bits8_15(pvalue);
                if (!bits) {
                    return std::nullopt;
                }
                offered_client_bits = bits;
            }
        } else {
            return std::nullopt; // unknown parameter: cannot honour the offer
        }
    }

    cfg.enabled = true;
    cfg.server_no_context_takeover = offered_snct.value_or(false);
    cfg.client_no_context_takeover = offered_cnct.value_or(false);
    if (offered_server_bits) {
        cfg.server_window_bits = *offered_server_bits;
        cfg.client_offered_server_window_bits = true;
    }
    if (client_bits_bare) {
        cfg.client_window_bits = 15;
    } else if (offered_client_bits) {
        cfg.client_window_bits = *offered_client_bits;
        cfg.echo_client_window_bits = true;
    }
    return cfg;
}

enum class WebSocketDeflateClientNegotiation { none, accepted, invalid };

// Client side: gorilla offers both no_context_takeover parameters and requires
// both in the response (otherwise the handshake fails).
inline WebSocketDeflateClientNegotiation websocket_client_deflate_negotiation(std::string_view extensions) {
    std::size_t pos = 0;
    while (pos <= extensions.size()) {
        const std::size_t comma = extensions.find(',', pos);
        const std::string_view part =
            trim_ows(extensions.substr(pos, comma == std::string_view::npos ? std::string_view::npos : comma - pos));
        pos = comma == std::string_view::npos ? extensions.size() + 1 : comma + 1;
        if (part.empty() || !detail::websocket_part_is_permessage_deflate(part)) {
            continue;
        }
        bool server_no_takeover = false;
        bool client_no_takeover = false;
        const std::size_t semi = part.find(';');
        std::size_t p = semi == std::string_view::npos ? part.size() : semi + 1;
        while (p <= part.size()) {
            const std::size_t next_semi = part.find(';', p);
            const std::string_view token =
                trim_ows(part.substr(p, next_semi == std::string_view::npos ? std::string_view::npos : next_semi - p));
            p = next_semi == std::string_view::npos ? part.size() + 1 : next_semi + 1;
            const std::size_t eq = token.find('=');
            const std::string_view name = trim_ows(token.substr(0, eq));
            if (iequals_ci(name, "server_no_context_takeover")) {
                server_no_takeover = true;
            } else if (iequals_ci(name, "client_no_context_takeover")) {
                client_no_takeover = true;
            }
        }
        return server_no_takeover && client_no_takeover ? WebSocketDeflateClientNegotiation::accepted
                                                        : WebSocketDeflateClientNegotiation::invalid;
    }
    return WebSocketDeflateClientNegotiation::none;
}

// Sec-WebSocket-Extensions response value, empty when nothing was negotiated.
namespace detail {
inline WebSocketDeflateClientNegotiation websocket_client_deflate_negotiation_headers(const Headers &headers,
                                                                                      bool requested) {
    const auto values = headers.get_all(field::sec_websocket_extensions);
    if (values.empty()) {
        return WebSocketDeflateClientNegotiation::none;
    }
    if (!requested) {
        return WebSocketDeflateClientNegotiation::invalid;
    }
    bool accepted = false;
    for (const auto value : values) {
        std::size_t pos = 0;
        while (pos <= value.size()) {
            const std::size_t comma = value.find(',', pos);
            const std::string_view part =
                trim_ows(value.substr(pos, comma == std::string_view::npos ? std::string_view::npos : comma - pos));
            pos = comma == std::string_view::npos ? value.size() + 1 : comma + 1;
            if (part.empty()) {
                continue;
            }
            const std::size_t semi = part.find(';');
            if (!iequals_ci(trim_ows(part.substr(0, semi)), "permessage-deflate")) {
                return WebSocketDeflateClientNegotiation::invalid;
            }
            bool server_no_takeover = false;
            bool client_no_takeover = false;
            if (semi != std::string_view::npos) {
                std::size_t p = semi + 1;
                while (p <= part.size()) {
                    const std::size_t next = part.find(';', p);
                    const std::string_view token =
                        trim_ows(part.substr(p, next == std::string_view::npos ? std::string_view::npos : next - p));
                    p = next == std::string_view::npos ? part.size() + 1 : next + 1;
                    if (token.empty()) {
                        continue;
                    }
                    if (token.find('=') != std::string_view::npos) {
                        return WebSocketDeflateClientNegotiation::invalid;
                    }
                    if (iequals_ci(token, "server_no_context_takeover")) {
                        if (server_no_takeover) {
                            return WebSocketDeflateClientNegotiation::invalid;
                        }
                        server_no_takeover = true;
                    } else if (iequals_ci(token, "client_no_context_takeover")) {
                        if (client_no_takeover) {
                            return WebSocketDeflateClientNegotiation::invalid;
                        }
                        client_no_takeover = true;
                    } else {
                        return WebSocketDeflateClientNegotiation::invalid;
                    }
                }
            }
            if (!server_no_takeover || !client_no_takeover || accepted) {
                return WebSocketDeflateClientNegotiation::invalid;
            }
            accepted = true;
        }
    }
    return accepted ? WebSocketDeflateClientNegotiation::accepted : WebSocketDeflateClientNegotiation::none;
}
} // namespace detail

[[nodiscard]] inline std::string websocket_deflate_response_value(const WebSocketDeflateConfig &cfg) {
    if (!cfg.enabled) {
        return {};
    }
    std::string out{"permessage-deflate"};
    if (cfg.server_no_context_takeover) {
        out += "; server_no_context_takeover";
    }
    if (cfg.client_no_context_takeover) {
        out += "; client_no_context_takeover";
    }
    if (cfg.client_offered_server_window_bits) {
        out += "; server_max_window_bits=";
        out += std::to_string(cfg.server_window_bits);
    }
    if (cfg.echo_client_window_bits) {
        out += "; client_max_window_bits=";
        out += std::to_string(cfg.client_window_bits);
    }
    return out;
}

// Outbound encoder: one stream, LZ77 window survives across messages unless
// `reset` asks for a reset after each one.
class WebSocketDeflater {
  public:
    explicit WebSocketDeflater(int window_bits, int level = 0) {
        std::memset(&m_strm, 0, sizeof(m_strm));
        m_ok = ::deflateInit2(&m_strm, level <= 0 ? Z_DEFAULT_COMPRESSION : level, Z_DEFLATED, -window_bits, 8,
                              Z_DEFAULT_STRATEGY) == Z_OK;
        m_initialized = m_ok;
    }
    ~WebSocketDeflater() {
        if (m_initialized) {
            ::deflateEnd(&m_strm);
        }
    }
    WebSocketDeflater(const WebSocketDeflater &) = delete;
    WebSocketDeflater &operator=(const WebSocketDeflater &) = delete;

    [[nodiscard]] bool ok() const { return m_ok; }

    // Deflates `plain` into `out` (flush marker removed) and reports whether
    // RSV1 must be set. Empty input is not compressed (§7.2.3.5).
    bool compress(std::string_view plain, std::string &out, bool reset, bool &compressed) {
        out.clear();
        if (!m_ok) {
            return false;
        }
        if (plain.empty()) {
            compressed = false;
            if (reset) {
                ::deflateReset(&m_strm);
            }
            return true;
        }
        if (plain.size() > std::numeric_limits<uInt>::max()) {
            m_ok = false;
            return false;
        }
        m_strm.next_in = reinterpret_cast<Bytef *>(const_cast<char *>(plain.data()));
        m_strm.avail_in = static_cast<uInt>(plain.size());
        std::array<char, 16384> tmp;
        for (;;) {
            m_strm.next_out = reinterpret_cast<Bytef *>(tmp.data());
            m_strm.avail_out = static_cast<uInt>(tmp.size());
            const int rc = ::deflate(&m_strm, Z_SYNC_FLUSH);
            if (rc != Z_OK && rc != Z_BUF_ERROR) {
                return false;
            }
            out.append(tmp.data(), tmp.size() - m_strm.avail_out);
            if (m_strm.avail_out != 0) {
                break;
            }
        }
        if (out.size() < 4) {
            return false; // a deflated message always carries the flush marker
        }
        out.resize(out.size() - 4);
        compressed = true;
        if (reset) {
            ::deflateReset(&m_strm);
        }
        return true;
    }

    bool compress(std::string_view plain, std::string &out, bool reset) {
        bool flag = false;
        return compress(plain, out, reset, flag);
    }

  private:
    z_stream m_strm{};
    bool m_ok = false;
    bool m_initialized = false;
};

enum class WebSocketInflateStatus { Ok, Overflow, Error };

// Inbound decoder. feed() consumes fragment payloads; finish() re-feeds the
// four stripped marker octets and optionally resets the stream.
class WebSocketInflater {
  public:
    explicit WebSocketInflater(int window_bits) {
        std::memset(&m_strm, 0, sizeof(m_strm));
        m_ok = ::inflateInit2(&m_strm, -window_bits) == Z_OK;
        m_initialized = m_ok;
    }
    ~WebSocketInflater() {
        if (m_initialized) {
            ::inflateEnd(&m_strm);
        }
    }
    WebSocketInflater(const WebSocketInflater &) = delete;
    WebSocketInflater &operator=(const WebSocketInflater &) = delete;

    [[nodiscard]] bool ok() const { return m_ok; }

    WebSocketInflateStatus feed(std::string_view data, std::string &out, std::size_t budget) {
        return pump(data, Z_NO_FLUSH, out, budget, /*require_sync_end=*/false);
    }

    WebSocketInflateStatus finish(std::string &out, std::size_t budget, bool reset) {
        if (m_stream_ended) {
            // A BFINAL=1 message already terminated its DEFLATE stream; the
            // stripped sync-flush tail is not part of that stream. Start the
            // next message with a fresh context.
            m_stream_ended = false;
            ::inflateReset(&m_strm);
            return WebSocketInflateStatus::Ok;
        }
        static constexpr char kTail[4] = {0x00, 0x00, static_cast<char>(0xFF), static_cast<char>(0xFF)};
        const WebSocketInflateStatus st =
            pump(std::string_view{kTail, sizeof(kTail)}, Z_SYNC_FLUSH, out, budget, /*require_sync_end=*/true);
        if (st == WebSocketInflateStatus::Ok && reset) {
            ::inflateReset(&m_strm);
        }
        return st;
    }

  private:
    WebSocketInflateStatus pump(std::string_view in, int flush, std::string &out, std::size_t budget,
                                bool require_sync_end) {
        if (!m_ok) {
            return WebSocketInflateStatus::Error;
        }
        if (m_stream_ended) {
            return in.empty() ? WebSocketInflateStatus::Ok : WebSocketInflateStatus::Error;
        }
        if (in.size() > std::numeric_limits<uInt>::max()) {
            m_ok = false;
            return WebSocketInflateStatus::Error;
        }
        m_strm.next_in = reinterpret_cast<Bytef *>(const_cast<char *>(in.data()));
        m_strm.avail_in = static_cast<uInt>(in.size());
        std::array<char, 16384> tmp;
        for (;;) {
            m_strm.next_out = reinterpret_cast<Bytef *>(tmp.data());
            m_strm.avail_out = static_cast<uInt>(tmp.size());
            const int rc = ::inflate(&m_strm, flush);
            const std::size_t produced = tmp.size() - m_strm.avail_out;
            if (out.size() > budget || produced > budget - out.size()) {
                return WebSocketInflateStatus::Overflow; // zip bomb: bounded
            }
            out.append(tmp.data(), produced);
            if (rc == Z_STREAM_END) {
                // RFC 7692 §7.2.1/§7.2.3.4: a message may end with a BFINAL
                // block; Z_STREAM_END is a successful message end, not an error.
                // The final block ends the DEFLATE stream. Some encoders leave
                // zero padding octets after it; any non-zero octet is trailing
                // garbage and must not be silently dropped.
                const auto *rest = m_strm.next_in;
                for (uInt i = 0; i < m_strm.avail_in; ++i) {
                    if (rest[i] != 0) {
                        return WebSocketInflateStatus::Error;
                    }
                }
                m_stream_ended = true;
                return WebSocketInflateStatus::Ok;
            }
            if (rc == Z_OK) {
                if (require_sync_end) {
                    // After appending 00 00 ff ff a complete sync-flushed
                    // message reaches end-of-block (zlib data_type bit 7) with
                    // the whole tail consumed. A truncated stream stops short.
                    if (m_strm.avail_in == 0 && (m_strm.data_type & 128) != 0) {
                        return WebSocketInflateStatus::Ok;
                    }
                    if (m_strm.avail_in == 0 && m_strm.avail_out != 0) {
                        return WebSocketInflateStatus::Error;
                    }
                }
                if (m_strm.avail_in == 0 && m_strm.avail_out != 0) {
                    break;
                }
                continue;
            }
            if (rc == Z_BUF_ERROR) {
                if (require_sync_end) {
                    return WebSocketInflateStatus::Error;
                }
                break; // not enough input to make progress - not an error
            }
            return WebSocketInflateStatus::Error;
        }
        return require_sync_end ? WebSocketInflateStatus::Error : WebSocketInflateStatus::Ok;
    }

    z_stream m_strm{};
    bool m_ok = false;
    bool m_initialized = false;
    bool m_stream_ended = false;
};

} // namespace simple_http

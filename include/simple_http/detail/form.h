#pragma once

// Shared urlencoded form parsing and request-body replay helpers. Used by the
// authentication middleware lookups and CSRF token extraction; non-glaze.

#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "simple_http/core/async_types.h"
#include "simple_http/core/http_field.h"
#include "simple_http/core/types.h"
#include "simple_http/http/body.h"
#include "simple_http/http/request.h"

namespace simple_http::detail {

// A buffered body replay reader: yields the already-read bytes once, then EOF.
// Used when a credential lookup (form) had to consume the request body; the
// downstream handler still sees the complete payload.
inline Body::Reader replay_reader(std::string data) {
    struct State {
        std::string data;
        bool sent{false};
    };
    auto state = std::make_shared<State>(State{std::move(data)});
    return [state]() -> capy::task<Result<ReadResult>> {
        if (state->sent) {
            co_return Result<ReadResult>{Error{}, ReadResult::end()};
        }
        state->sent = true;
        if (state->data.empty()) {
            co_return Result<ReadResult>{Error{}, ReadResult::end()};
        }
        co_return Result<ReadResult>{Error{}, ReadResult::chunk(std::move(state->data))};
    };
}

using FormFields = std::vector<std::pair<std::string, std::string>>;

// Form-urlencoded decoding (`+` -> space, `%XX` -> byte, malformed escapes
// kept verbatim). Matches QueryParams::parse used by typed extraction.
inline std::string decode_form_component(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (std::size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        if (c == '+') {
            out.push_back(' ');
            continue;
        }
        if (c == '%' && i + 2 < s.size()) {
            const int hi = hex_digit_value(s[i + 1]);
            const int lo = hex_digit_value(s[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        out.push_back(c);
    }
    return out;
}

inline FormFields parse_urlencoded(std::string_view raw) {
    FormFields out;
    std::size_t pos = 0;
    for (;;) {
        const std::size_t amp = raw.find('&', pos);
        const std::size_t end = amp == std::string_view::npos ? raw.size() : amp;
        if (end > pos) {
            const std::string_view segment = raw.substr(pos, end - pos);
            const std::size_t eq = segment.find('=');
            if (eq == std::string_view::npos) {
                out.emplace_back(decode_form_component(segment), std::string{});
            } else {
                out.emplace_back(decode_form_component(segment.substr(0, eq)),
                                 decode_form_component(segment.substr(eq + 1)));
            }
        }
        if (amp == std::string_view::npos) {
            break;
        }
        pos = amp + 1;
    }
    return out;
}

inline std::optional<std::string> form_first(const FormFields &fields, std::string_view name) {
    for (const auto &[key, value] : fields) {
        if (key == name) {
            return value;
        }
    }
    return std::nullopt;
}

inline bool is_urlencoded_content_type(const Request &req) {
    const auto ct = req.header(field::content_type);
    if (!ct) {
        return false;
    }
    std::string_view media = *ct;
    const std::size_t semi = media.find(';');
    if (semi != std::string_view::npos) {
        media = media.substr(0, semi);
    }
    while (!media.empty() && (media.front() == ' ' || media.front() == '\t')) {
        media.remove_prefix(1);
    }
    while (!media.empty() && (media.back() == ' ' || media.back() == '\t')) {
        media.remove_suffix(1);
    }
    return iequals_ci(media, "application/x-www-form-urlencoded");
}

// Reads the request body (bounded), parses it as a urlencoded form and
// installs a replay reader so downstream handlers still observe the body.
struct FormBody {
    FormFields fields;
};

inline capy::task<Result<FormBody>> read_urlencoded_form_body(Request &req, std::size_t max_bytes) {
    auto [ec, raw] = co_await req.body().read_all(max_bytes);
    if (ec) {
        co_return Result<FormBody>{ec, FormBody{}};
    }
    FormBody out{parse_urlencoded(raw)};
    // The wire body was fully consumed and reported through the Body read
    // callback (server observers count it there). The replay reader is the
    // same payload seen by downstream handlers; do not report those bytes a
    // second time.
    req.body().set_read_callback({});
    req.body().replace_reader(replay_reader(std::move(raw)));
    co_return Result<FormBody>{Error{}, std::move(out)};
}

} // namespace simple_http::detail

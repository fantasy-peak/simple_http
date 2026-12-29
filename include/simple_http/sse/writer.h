#pragma once

// Server-side SSE response helpers. The wire format is rendered here; framing
// stays in the Response/sink (HTTP/1.1 chunked, h2 DATA). Callers use this
// instead of hand-writing chunks so event/id sanitisation lives in one place.

#include <string>
#include <string_view>

#include "simple_http/core/async_types.h"
#include "simple_http/http/response.h"

namespace simple_http {

namespace detail {

// event/id/retry are single-line fields. A CR/LF/NUL would end the line and
// let the value inject its own "event:"/"id:" fields, so replace it with a
// space instead of emitting a frame a conforming parser reads differently.
inline void append_sse_field(std::string &frame, std::string_view name, std::string_view value) {
    frame += name;
    frame += ": ";
    for (const unsigned char c : value) {
        frame += (c == '\r' || c == '\n' || c == '\0') ? ' ' : static_cast<char>(c);
    }
    frame += '\n';
}

// One event: optional event/id fields, then one "data: " line per line of
// `data`, closed by a blank line. SSE lines end at CRLF, CR or LF; splitting
// only on '\n' would leave a bare '\r' acting as a line break on the client.
inline std::string render_sse_event(std::string_view data, std::string_view event, std::string_view id) {
    std::string frame;
    if (!event.empty()) {
        append_sse_field(frame, "event", event);
    }
    if (!id.empty()) {
        append_sse_field(frame, "id", id);
    }
    if (data.empty()) {
        frame += "data: \n";
    } else {
        std::size_t pos = 0;
        do {
            std::size_t end = pos;
            while (end < data.size() && data[end] != '\n' && data[end] != '\r') {
                ++end;
            }
            frame += "data: ";
            frame.append(data.substr(pos, end - pos));
            frame += '\n';
            if (end == data.size()) {
                break;
            }
            if (data[end] == '\r' && end + 1 < data.size() && data[end + 1] == '\n') {
                ++end;
            }
            pos = end + 1;
        } while (pos < data.size() || (pos == data.size() && (data.back() == '\n' || data.back() == '\r')));
    }
    frame += '\n';
    return frame;
}

inline std::string render_sse_comment(std::string_view text) {
    std::string frame;
    std::size_t pos = 0;
    do {
        std::size_t end = pos;
        while (end < text.size() && text[end] != '\r' && text[end] != '\n') {
            ++end;
        }
        frame += ": ";
        frame.append(text.substr(pos, end - pos));
        frame += '\n';
        if (end == text.size()) {
            break;
        }
        if (text[end] == '\r' && end + 1 < text.size() && text[end + 1] == '\n') {
            ++end;
        }
        pos = end + 1;
    } while (pos < text.size());
    frame += '\n';
    return frame;
}

} // namespace detail

// Sends the response head. status defaults to 200; invalid codes, or a
// response that already started, surface as std::errc::invalid_argument.
inline capy::task<Error> async_sse_begin(Response &response, int status = 200) {
    response.status(status);
    response.content_type("text/event-stream; charset=utf-8");
    response.header(field::cache_control, "no-cache");
    co_return co_await response.begin();
}

namespace detail {
// Owns the rendered frame in the coroutine frame; the render call happens
// eagerly in the caller before the task is returned, so temporary string_views
// passed to async_sse_event/async_sse_comment cannot dangle if the task is
// stored and awaited later.
inline capy::task<Error> async_sse_write(Response &response, std::string frame) {
    co_return co_await response.write(frame);
}
} // namespace detail

inline capy::task<Error> async_sse_event(Response &response, std::string_view data, std::string_view event = {},
                                         std::string_view id = {}) {
    return detail::async_sse_write(response, detail::render_sse_event(data, event, id));
}

inline capy::task<Error> async_sse_comment(Response &response, std::string_view text) {
    return detail::async_sse_write(response, detail::render_sse_comment(text));
}

inline capy::task<Error> async_sse_finish(Response &response) { co_return co_await response.finish(); }

} // namespace simple_http

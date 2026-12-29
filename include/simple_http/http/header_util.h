#pragma once

// Small shared helpers over the header collection.

#include <optional>
#include <string>
#include <string_view>

#include "simple_http/proto/headers.h"

namespace simple_http::detail {

// RFC 9110 §5.3: repeated field lines (HTTP/2 may split a list field) combine
// in order into one comma-separated value.
inline std::optional<std::string> combined_header_value(const Headers &headers, std::string_view name) {
    bool any = false;
    std::string out;
    headers.for_each(name, [&](std::string_view part) {
        if (any) {
            out.append(", ");
        }
        out.append(part);
        any = true;
    });
    if (!any) {
        return std::nullopt;
    }
    return out;
}

} // namespace simple_http::detail

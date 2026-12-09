#pragma once

// Request-scoped identities published by request_id() and consumed by access_log().

#include <string>

namespace simple_http {

struct RequestId {
    std::string value;
};

struct ClientIp {
    std::string value;
};

} // namespace simple_http

#pragma once

// Wire structs for OIDC ID-token extras and UserInfo. Namespace scope so glaze
// reflection works on GCC 13 as well as newer compilers.

#include <optional>
#include <string>

namespace simple_http::oidc_detail {

struct IdTokenExtra {
    std::string nonce;
    std::string azp;
    std::string name;
    std::string email;
    std::string preferred_username;
    std::string picture;
    std::optional<bool> email_verified;
};

struct UserInfoWire {
    std::string sub;
    std::string name;
    std::string email;
    std::string preferred_username;
    std::string picture;
    std::optional<bool> email_verified;
};

} // namespace simple_http::oidc_detail

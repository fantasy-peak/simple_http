#pragma once

// JSON parsing options shared by the authentication protocol headers. Kept in
// one place so JWT/OIDC/OAuth2 parsers agree on trailing-data rejection and
// JSON null handling.

#include "simple_http/core/glaze_support.h"

#if SIMPLE_HTTP_HAS_GLAZE

namespace simple_http::detail {

// JWT/JWKS/OIDC allow unknown extension members, but the JSON document itself
// must end after the object; reject trailing garbage that another parser sees.
// JSON `null` for an optional field is treated as absent (Go encoding/json
// behavior); required fields are validated by the callers after parsing.
struct StrictJwtJsonOpts : glz::opts {
    bool validate_trailing_whitespace = true;
    bool skip_null_members_on_read = true;
    constexpr StrictJwtJsonOpts() : glz::opts{.null_terminated = false, .error_on_unknown_keys = false} {}
};

// OAuth2 token endpoints routinely return extension fields; unknown keys are
// ignored while the JSON text must still end cleanly. A JSON null for an
// optional field (for example refresh_token/id_token on code-less grants)
// means absent.
struct OAuth2JsonOpts : glz::opts {
    bool validate_trailing_whitespace = true;
    bool skip_null_members_on_read = true;
    constexpr OAuth2JsonOpts() : glz::opts{.null_terminated = false, .error_on_unknown_keys = false} {}
};

} // namespace simple_http::detail

#endif // SIMPLE_HTTP_HAS_GLAZE

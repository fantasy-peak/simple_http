// Compile-only regression: with glaze disabled the umbrella header and the
// glaze-gated middleware headers must still parse cleanly.

#define SIMPLE_HTTP_HAS_GLAZE 0

#include <catch2/catch_test_macros.hpp>

#include <simple_http.h>
#include <simple_http/middleware/auth/jwt.h>
#include <simple_http/no_glaze.h>

TEST_CASE("headers: glaze-disabled translation unit compiles", "[headers][no_glaze]") { CHECK(true); }

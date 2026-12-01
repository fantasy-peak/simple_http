// Keeps the full umbrella header compiled as C++23 (glaze + HTTP/3). The C++17
// smoke test is otherwise the only TU that includes it.

#include <simple_http.h>

#include <catch2/catch_test_macros.hpp>

TEST_CASE("umbrella header builds as a C++23 TU", "[umbrella]") {
    REQUIRE_FALSE(simple_http::server_product.empty());
    REQUIRE_FALSE(simple_http::client_product.empty());
}

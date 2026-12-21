// Compiles the full umbrella header as C++23 (glaze + HTTP/3).

#include <simple_http.h>

#include <catch2/catch_test_macros.hpp>

TEST_CASE("umbrella header builds as a C++23 TU", "[umbrella]") {
    REQUIRE_FALSE(simple_http::server_product.empty());
    REQUIRE_FALSE(simple_http::client_product.empty());
}

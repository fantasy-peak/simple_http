// 0-RTT method sentinels and ticket policy (assertions preserved).

#include <catch2/catch_test_macros.hpp>

#include <openssl/ssl.h>

#include <simple_http/core/http_method.h>
#include <simple_http/quic/tls.h>

using namespace simple_http;

#if defined(SIMPLE_HTTP_ENABLE_HTTP3)
TEST_CASE("0-RTT method sentinels serialize as GET/HEAD", "[h3][0rtt]") {
    CHECK(to_string(Method::Get0RTT) == "GET");
    CHECK(to_string(Method::Head0RTT) == "HEAD");
    CHECK(wire_method(Method::Get0RTT) == Method::Get);
    CHECK(wire_method(Method::Head0RTT) == Method::Head);
    CHECK(is_zero_rtt(Method::Get0RTT));
    CHECK(is_zero_rtt(Method::Head0RTT));
    CHECK_FALSE(is_zero_rtt(Method::Get));
    CHECK(is_idempotent(Method::Get0RTT));
    CHECK(is_idempotent(Method::Head0RTT));

    CHECK(method_from_string("GET_0RTT") == Method::Unknown);
    CHECK(method_from_string("GET") == Method::Get);
    CHECK(method_from_string("HEAD") == Method::Head);
}

TEST_CASE("incompatible ticket appdata still asks for a fresh ticket", "[h3][0rtt][tls]") {
    using quic::ticket_return_code;

    CHECK(ticket_return_code(SSL_TICKET_EMPTY, false) == SSL_TICKET_RETURN_IGNORE_RENEW);
    CHECK(ticket_return_code(SSL_TICKET_NO_DECRYPT, false) == SSL_TICKET_RETURN_IGNORE_RENEW);
    CHECK(ticket_return_code(SSL_TICKET_SUCCESS, false) == SSL_TICKET_RETURN_IGNORE_RENEW);
    CHECK(ticket_return_code(SSL_TICKET_SUCCESS_RENEW, false) == SSL_TICKET_RETURN_IGNORE_RENEW);
    CHECK(ticket_return_code(SSL_TICKET_SUCCESS, true) == SSL_TICKET_RETURN_USE);
    CHECK(ticket_return_code(SSL_TICKET_SUCCESS_RENEW, true) == SSL_TICKET_RETURN_USE_RENEW);
}
#endif

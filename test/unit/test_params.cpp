// proto/params.h: typed request-parameter extraction (assertions preserved).

#include <catch2/catch_test_macros.hpp>
#include <cstdint>
#include <string>

#include <simple_http/http/params.h>
#include <simple_http/http/request.h>

using namespace simple_http;

namespace params_types {

struct ItemParams {
    std::string order_id;
    std::int64_t item_id;
};

struct Page {
    std::int64_t page;
    std::string tag;
};

} // namespace params_types

namespace {

using params_types::ItemParams;
using params_types::Page;

Request make_request(std::string target) {
    return Request(Method::Get, "GET", Version::Http11, std::move(target), Headers{}, Body(Body::Reader{}), "", false);
}

} // namespace

TEST_CASE("proto/params: path_params parses template captures by type", "[params]") {
    auto req = make_request("/orders/A-42/items/7");
    req.set_path_param("order_id", "A-42");
    req.set_path_param("item_id", "7");

    const auto p = path_params<ItemParams>(req);
    REQUIRE(p.has_value());
    CHECK(p->order_id == "A-42");
    CHECK(p->item_id == 7);

    auto partial = make_request("/orders/A-42");
    partial.set_path_param("order_id", "A-42");
    CHECK_FALSE(path_params<ItemParams>(partial).has_value());

    auto bad = make_request("/orders/A-42/items/not-a-number");
    bad.set_path_param("order_id", "A-42");
    bad.set_path_param("item_id", "not-a-number");
    CHECK_FALSE(path_params<ItemParams>(bad).has_value());
}

TEST_CASE("proto/params: query_params parses the query string", "[params]") {
    auto req = make_request("/pets?page=2&tag=dog");

    const auto q = query_params<Page>(req);
    REQUIRE(q.has_value());
    CHECK(q->page == 2);
    CHECK(q->tag == "dog");

    auto missing = make_request("/pets?tag=dog");
    CHECK_FALSE(query_params<Page>(missing).has_value());
    auto bad = make_request("/pets?page=two");
    CHECK_FALSE(query_params<Page>(bad).has_value());
}

TEST_CASE("proto/params: parse_params works on any QueryParams (a form body)", "[params]") {
    const auto form = QueryParams::parse("page=9&tag=cat");
    const auto p = parse_params<Page>(form);
    REQUIRE(p.has_value());
    CHECK(p->page == 9);
    CHECK(p->tag == "cat");
    CHECK_FALSE(parse_params<Page>(QueryParams::parse("tag=cat")).has_value());
}

TEST_CASE("proto/headers: get_all returns every value of a repeated header", "[params]") {
    Headers h;
    h.add("x-forwarded-for", "203.0.113.7");
    h.add("x-forwarded-for", "10.0.0.1");
    h.add("set-cookie", "a=1");
    h.add("set-cookie", "b=2");

    const auto hops = h.get_all("x-forwarded-for");
    REQUIRE(hops.size() == 2);
    CHECK(hops[0] == "203.0.113.7");
    CHECK(hops[1] == "10.0.0.1");
    CHECK(h.get_all("set-cookie").size() == 2);
    CHECK(h.get_all("missing").empty());
}

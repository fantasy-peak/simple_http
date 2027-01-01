// proto/params.h: typed request-parameter extraction (assertions preserved).

#include <catch2/catch_test_macros.hpp>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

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

struct FilterQuery {
    std::vector<std::string> tag;
    std::vector<int> ids;
    std::optional<std::vector<std::string>> maybe_tags;
    std::optional<std::vector<int>> absent_ids;
};

struct NestedUser {
    std::string name;
    std::int64_t age{};
};

struct NestedQuery {
    NestedUser user;
    std::optional<NestedUser> admin;
    std::string q;
};

struct OptionalStructQuery {
    std::optional<NestedUser> user;
};

struct MapQuery {
    std::map<std::string, int> scores;
    std::optional<std::unordered_map<std::string, std::string>> labels;
};

struct MapStructQuery {
    std::map<std::string, NestedUser> users;
};

} // namespace params_types

namespace {

using params_types::FilterQuery;
using params_types::ItemParams;
using params_types::MapQuery;
using params_types::MapStructQuery;
using params_types::NestedQuery;
using params_types::NestedUser;
using params_types::OptionalStructQuery;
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

TEST_CASE("proto/params: repeated keys bind sequence containers", "[params]") {
    auto req = make_request("/search?tag=red&tag=blue&ids=1&ids=2");
    const auto q = query_params<FilterQuery>(req);
    REQUIRE(q.has_value());
    CHECK(q->tag == std::vector<std::string>{"red", "blue"});
    CHECK(q->ids == std::vector<int>{1, 2});
    CHECK_FALSE(q->maybe_tags.has_value());
    CHECK_FALSE(q->absent_ids.has_value());

    // Required containers are allowed to be absent (empty); optional ones stay nullopt.
    auto empty_req = make_request("/search");
    const auto empty = query_params<FilterQuery>(empty_req);
    REQUIRE(empty.has_value());
    CHECK(empty->tag.empty());
    CHECK(empty->ids.empty());
    CHECK_FALSE(empty->maybe_tags.has_value());

    auto empty_value = query_params<FilterQuery>(make_request("/search?tag="));
    REQUIRE(empty_value.has_value());
    CHECK(empty_value->tag == std::vector<std::string>{""});

    CHECK_FALSE(query_params<FilterQuery>(make_request("/search?absent_ids=bad")).has_value());

    // Indexed sequence syntax and a single JSON array value are also accepted.
    auto indexed = query_params<FilterQuery>(make_request("/search?tag[1]=b&tag[0]=a"));
    REQUIRE(indexed.has_value());
    CHECK(indexed->tag == std::vector<std::string>{"a", "b"});

    auto json_array = query_params<FilterQuery>(make_request(R"(/search?tag=["a","b"]&ids=[3,4])"));
    REQUIRE(json_array.has_value());
    CHECK(json_array->tag == std::vector<std::string>{"a", "b"});
    CHECK(json_array->ids == std::vector<int>{3, 4});
}

TEST_CASE("proto/params: bracket syntax binds nested structs", "[params]") {
    auto req = make_request("/u?user[name]=ada&user[age]=36&q=x");
    const auto q = query_params<NestedQuery>(req);
    REQUIRE(q.has_value());
    CHECK(q->user.name == "ada");
    CHECK(q->user.age == 36);
    CHECK_FALSE(q->admin.has_value());
    CHECK(q->q == "x");

    auto with_admin =
        query_params<NestedQuery>(make_request("/u?user[name]=ada&user[age]=36&admin[name]=bob&admin[age]=40&q=x"));
    REQUIRE(with_admin.has_value());
    REQUIRE(with_admin->admin.has_value());
    CHECK(with_admin->admin->name == "bob");
    CHECK(with_admin->admin->age == 40);

    // Missing required nested field fails extraction.
    CHECK_FALSE(query_params<NestedQuery>(make_request("/u?user[name]=ada&q=x")).has_value());

    // Exact JSON object value remains accepted for struct fields.
    const auto json_user =
        query_params<NestedQuery>(make_request("/u?q=x&user=%7B%22name%22%3A%22ada%22%2C%22age%22%3A36%7D"));
    REQUIRE(json_user.has_value());
    CHECK(json_user->user.name == "ada");
    CHECK(json_user->user.age == 36);

    const auto absent_optional = query_params<OptionalStructQuery>(make_request("/u"));
    REQUIRE(absent_optional.has_value());
    CHECK_FALSE(absent_optional->user.has_value());
    const auto present_optional = query_params<OptionalStructQuery>(make_request("/u?user[name]=ada&user[age]=1"));
    REQUIRE(present_optional.has_value());
    REQUIRE(present_optional->user.has_value());
    CHECK(present_optional->user->name == "ada");
}

TEST_CASE("proto/params: bracket syntax binds maps and nested map values", "[params]") {
    auto req = make_request("/m?scores[a]=1&scores[b]=2");
    const auto q = query_params<MapQuery>(req);
    REQUIRE(q.has_value());
    CHECK(q->scores == std::map<std::string, int>{{"a", 1}, {"b", 2}});
    CHECK_FALSE(q->labels.has_value());

    auto labels = query_params<MapQuery>(make_request("/m?scores=%7B%22a%22%3A3%7D&labels[k]=v&labels[x]=y"));
    REQUIRE(labels.has_value());
    CHECK(labels->scores == std::map<std::string, int>{{"a", 3}});
    REQUIRE(labels->labels.has_value());
    CHECK((*labels->labels) == std::unordered_map<std::string, std::string>{{"k", "v"}, {"x", "y"}});

    CHECK_FALSE(query_params<MapQuery>(make_request("/m?scores[a]=bad")).has_value());

    auto nested = query_params<MapStructQuery>(
        make_request("/m?users[ada][name]=Ada&users[ada][age]=30&users[bob][name]=Bob&users[bob][age]=40"));
    REQUIRE(nested.has_value());
    REQUIRE(nested->users.size() == 2);
    CHECK(nested->users.at("ada").name == "Ada");
    CHECK(nested->users.at("ada").age == 30);
    CHECK(nested->users.at("bob").name == "Bob");
    CHECK(nested->users.at("bob").age == 40);

    // Form bodies share the same binding engine.
    const auto form = parse_params<FilterQuery>(QueryParams::parse("tag=a&tag=b&ids=7"));
    REQUIRE(form.has_value());
    CHECK(form->tag == std::vector<std::string>{"a", "b"});
    CHECK(form->ids == std::vector<int>{7});
}

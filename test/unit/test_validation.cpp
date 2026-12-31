// Declarative validation: glz::schema annotations, Rules<T> sidecar rules,
// nesting/paths, formats, resource limits and the Json/Valid extractor path.

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <unordered_set>
#include <variant>
#include <vector>

#include <simple_http/http/extract.h>
#include <simple_http/http/validation.h>
#include <simple_http/http/validation_rules.h>

#include "review_test_support.h"

using namespace simple_http;

namespace validation_types {

struct Address {
    std::string city;
    std::string zip;

    struct glaze_json_schema {
        glz::schema city{.minLength = 1};
        glz::schema zip{.pattern = "^[0-9]{5}$"};
    };
};

struct Item {
    std::string sku;
    int qty{};

    struct glaze_json_schema {
        glz::schema sku{.minLength = 2};
        glz::schema qty{.minimum = 1, .maximum = 10};
    };
};

struct CreateUser {
    std::string name;
    std::optional<std::string> email;
    int age{};
    std::string password;
    std::vector<Item> items;
    std::map<std::string, int> limits;
    std::shared_ptr<Address> address;
    std::vector<std::string> tags;

    struct glaze_json_schema {
        glz::schema name{.minLength = 2, .maxLength = 64};
        glz::schema email{.format = glz::detail::defined_formats::email};
        glz::schema age{.minimum = 18, .maximum = 150};
        glz::schema password{.minLength = 8};
        glz::schema items{.minItems = 1, .maxItems = 3};
        glz::schema limits{.minProperties = 1, .maxProperties = 2};
        glz::schema tags{.uniqueItems = true};
    };
};

struct RequiredOptional {
    std::optional<std::string> note;

    struct glaze_json_schema {
        glz::schema note{.minLength = 1};
    };
};

struct NumericRules {
    int whole{};
    double ratio{};
    unsigned count{};

    struct glaze_json_schema {
        glz::schema whole{.exclusiveMinimum = 0, .exclusiveMaximum = 10};
        glz::schema ratio{.multipleOf = 0.5};
        glz::schema count{.exclusiveMinimum = 3};
    };
};

struct Constants {
    std::string kind;
    int version{};
    bool enabled{};

    struct glaze_json_schema {
        glz::schema kind{.enumeration = std::vector<std::string_view>{"a", "b"}};
        glz::schema version{.constant = std::int64_t{2}};
        glz::schema enabled{.constant = true};
    };
};

struct Formats {
    std::string email;
    std::string ipv4;
    std::string ipv6;
    std::string uuid;
    std::string date;
    std::string time;
    std::string datetime;
    std::string uri;
    std::string uri_ref;
    std::string duration;
    std::string pointer;

    struct glaze_json_schema {
        glz::schema email{.format = glz::detail::defined_formats::email};
        glz::schema ipv4{.format = glz::detail::defined_formats::ipv4};
        glz::schema ipv6{.format = glz::detail::defined_formats::ipv6};
        glz::schema uuid{.format = glz::detail::defined_formats::uuid};
        glz::schema date{.format = glz::detail::defined_formats::date};
        glz::schema time{.format = glz::detail::defined_formats::time};
        glz::schema datetime{.format = glz::detail::defined_formats::datetime};
        glz::schema uri{.format = glz::detail::defined_formats::uri};
        glz::schema uri_ref{.format = glz::detail::defined_formats::uri_reference};
        glz::schema duration{.format = glz::detail::defined_formats::duration};
        glz::schema pointer{.format = glz::detail::defined_formats::json_pointer};
    };
};

struct RuleForm {
    std::string password;
    std::string confirm;
    std::string card;
    std::string username;
    std::string note;
    std::map<std::string, int> flags;
    std::string url_value;
    std::string tagged;

    struct glaze_json_schema {
        glz::schema tagged{.minLength = 2};
    };
};

struct SchemaFlag {
    bool field_error{};
    bool schema_error{};
};

struct OuterFlag {
    SchemaFlag nested;
};

struct Strings {
    std::string text;
    std::string pat;

    struct glaze_json_schema {
        glz::schema text{.minLength = 1};
        glz::schema pat{.pattern = "[unterminated"};
    };
};

struct Lengths {
    std::string text;

    struct glaze_json_schema {
        glz::schema text{.minLength = 2, .maxLength = 2};
    };
};

struct DeepNode {
    std::optional<std::unique_ptr<DeepNode>> child;
};

struct ItemsVec {
    std::vector<int> values;
};

struct RequiredBody {
    std::string name;
    std::optional<int> age;
};

struct Payload {
    std::string name;

    struct glaze_json_schema {
        glz::schema name{.minLength = 2};
    };
};

struct OptionalRules {
    std::optional<std::string> first;
    std::optional<std::string> second;
};

struct WrappedNumber {
    int n{};
    struct glaze_json_schema {
        glz::schema n{.minimum = 1};
    };
};

struct MaybeString {
    std::variant<std::monostate, std::string> value;
};

struct FloatBounds {
    double ratio{};
    float limited{};
    struct glaze_json_schema {
        glz::schema ratio{.minimum = 0.0, .maximum = 1.0};
        glz::schema limited{.minimum = 0.0, .exclusiveMaximum = 2.0};
    };
};

struct EqOnly {
    int v{};
    bool operator==(const EqOnly &) const = default;
};

struct Bag {
    std::vector<EqOnly> items;
    struct glaze_json_schema {
        glz::schema items{.uniqueItems = true};
    };
};

struct Counted {
    int v{};
    bool operator==(const Counted &) const = default;
};

} // namespace validation_types

namespace std {
template <> struct hash<validation_types::Counted> {
    static inline int calls = 0;
    std::size_t operator()(const validation_types::Counted &value) const noexcept {
        ++calls;
        return static_cast<std::size_t>(value.v);
    }
};
} // namespace std

namespace validation_types {

struct CountedList {
    std::vector<Counted> items;
    struct glaze_json_schema {
        glz::schema items{.uniqueItems = true};
    };
};

struct MinLengthBad {
    std::string s;
    struct glaze_json_schema {
        glz::schema s{.minLength = 1};
    };
};

struct MissingInner {
    std::string city;
};

struct MissingOuter {
    MissingInner inner;
};

struct PetCat {
    std::string meow;
};

struct PetDog {
    int bark{};
};

using Pet = std::variant<PetCat, PetDog>;

struct PetHolder {
    Pet pet;
};

enum class MetaColor { red, green };

struct EnumConstraint {
    MetaColor color{};
    struct glaze_json_schema {
        glz::schema color{.enumeration = std::vector<std::string_view>{"red", "green"}};
    };
};

struct OrderedItem {
    std::string s;
    bool operator==(const OrderedItem &) const = default;
    bool operator<(const OrderedItem &other) const { return s < other.s; }
    struct glaze_json_schema {
        glz::schema s{.minLength = 10};
    };
};

struct TestHash {
    std::size_t operator()(const OrderedItem &) const noexcept { return 0; }
};

struct UnorderedSetHolder {
    std::unordered_set<OrderedItem, TestHash> items;
};

struct FormatEdges {
    std::string rptr;
    std::string uri;
    std::string mail;
    struct glaze_json_schema {
        glz::schema rptr{.format = glz::detail::defined_formats::relative_json_pointer};
        glz::schema uri{.format = glz::detail::defined_formats::uri};
        glz::schema mail{.format = glz::detail::defined_formats::idn_email};
    };
};

struct CustomWrapped {
    int stored{};
    [[nodiscard]] int get() const { return stored; }
    void set(int value) { stored = value; }
    struct glaze_json_schema {
        glz::schema stored{.minimum = 1};
    };
};

} // namespace validation_types

template <> struct glz::meta<validation_types::WrappedNumber> {
    using T = validation_types::WrappedNumber;
    static constexpr auto value = glz::object("n", glz::quoted_num<&T::n>);
};

template <> struct glz::meta<validation_types::CustomWrapped> {
    using T = validation_types::CustomWrapped;
    static constexpr auto value = glz::object("stored", glz::custom<&T::set, &T::get>);
};

template <> struct glz::meta<validation_types::Pet> {
    static constexpr std::string_view tag = "type";
    static constexpr auto ids = std::array{"cat", "dog"};
};

template <> struct glz::meta<validation_types::MetaColor> {
    using enum validation_types::MetaColor;
    static constexpr auto value = glz::enumerate("red", red, "green", green);
};

template <> struct glz::meta<validation_types::RequiredOptional> {
    static constexpr bool requires_key(std::string_view key, bool) { return key == "note"; }
};

namespace simple_http {

template <> struct Rules<validation_types::RequiredOptional> {
    static void schema(const validation_types::RequiredOptional &value, const ValidationContext &,
                       ValidationResult &out) {
        if (value.note && value.note->empty()) {
            out.add("note", "custom", "note must not be empty");
        }
    }
};

template <> struct Rules<validation_types::RuleForm> {
    static constexpr auto fields = std::tuple{
        simple_http::rule(&validation_types::RuleForm::password, "password", simple_http::contains("A"),
                          simple_http::does_not_contain(" ")),
        simple_http::rule(&validation_types::RuleForm::confirm, "confirm",
                          simple_http::must_match(&validation_types::RuleForm::password)),
        simple_http::rule(&validation_types::RuleForm::card, "card", simple_http::credit_card),
        simple_http::rule(
            &validation_types::RuleForm::username, "username",
            simple_http::custom([](const std::string &value, const ValidationContext &) -> std::optional<FieldError> {
                if (value != "admin") {
                    return FieldError{"", "custom", "username taken", {}};
                }
                return std::nullopt;
            })),
        simple_http::rule(&validation_types::RuleForm::note, "note", simple_http::non_control_character),
        simple_http::rule(&validation_types::RuleForm::flags, "flags", simple_http::contains("enabled")),
        simple_http::rule(&validation_types::RuleForm::url_value, "url_value", simple_http::url),
        simple_http::rule(&validation_types::RuleForm::tagged, "tagged", simple_http::contains("ok"))
            .code("custom_code")
            .message("custom message"),
    };

    static void schema(const validation_types::RuleForm &value, const ValidationContext &, ValidationResult &out) {
        if (value.password.size() > 20) {
            out.add("", "schema", "form has an incompatible combination");
        }
    }
};

template <> struct Rules<validation_types::OptionalRules> {
    static constexpr auto fields = std::tuple{
        simple_http::rule(&validation_types::OptionalRules::second, "second",
                          simple_http::must_match(&validation_types::OptionalRules::first), simple_http::contains("x")),
    };
};

template <> struct Rules<validation_types::SchemaFlag> {
    static void schema(const validation_types::SchemaFlag &value, const ValidationContext &, ValidationResult &out) {
        if (value.schema_error) {
            out.add("nested", "schema", "schema callback ran");
        }
    }
};

} // namespace simple_http

namespace {

using validation_types::Address;
using validation_types::Bag;
using validation_types::Constants;
using validation_types::Counted;
using validation_types::CountedList;
using validation_types::CreateUser;
using validation_types::CustomWrapped;
using validation_types::DeepNode;
using validation_types::EnumConstraint;
using validation_types::EqOnly;
using validation_types::FloatBounds;
using validation_types::FormatEdges;
using validation_types::Formats;
using validation_types::Item;
using validation_types::ItemsVec;
using validation_types::Lengths;
using validation_types::MaybeString;
using validation_types::MetaColor;
using validation_types::MinLengthBad;
using validation_types::MissingOuter;
using validation_types::NumericRules;
using validation_types::OptionalRules;
using validation_types::OrderedItem;
using validation_types::OuterFlag;
using validation_types::Payload;
using validation_types::PetHolder;
using validation_types::RequiredBody;
using validation_types::RequiredOptional;
using validation_types::RuleForm;
using validation_types::SchemaFlag;
using validation_types::Strings;
using validation_types::UnorderedSetHolder;
using validation_types::WrappedNumber;

Body body_from_string(std::string text) {
    struct State {
        std::string text;
        bool sent{false};
    };
    auto state = std::make_shared<State>(State{std::move(text), false});
    return Body(Body::Reader{[state]() -> capy::task<Result<ReadResult>> {
        if (state->sent) {
            co_return Result<ReadResult>{Error{}, ReadResult::end()};
        }
        state->sent = true;
        co_return Result<ReadResult>{Error{}, ReadResult::chunk(state->text)};
    }});
}

const FieldError *find_error(const ValidationResult &result, std::string_view path, std::string_view code) {
    for (const auto &error : result.errors) {
        if (error.path == path && error.code == code) {
            return &error;
        }
    }
    return nullptr;
}

std::string param(const FieldError &error, std::string_view key) {
    for (const auto &[name, value] : error.params) {
        if (name == key) {
            return value;
        }
    }
    return {};
}

CreateUser valid_user() {
    CreateUser user;
    user.name = "alice";
    user.email = "alice@example.com";
    user.age = 30;
    user.password = "secret12";
    user.items.push_back(Item{.sku = "ab", .qty = 2});
    user.limits["max"] = 3;
    user.tags = {"a", "b"};
    user.address = std::make_shared<Address>(Address{.city = "Paris", .zip = "75001"});
    return user;
}

} // namespace

TEST_CASE("validation: annotations walk fields, nesting and paths", "[validation]") {
    auto user = valid_user();
    CHECK(validate(user).ok());

    user.name = "a";
    user.email = "not-an-email";
    user.age = 17;
    user.items[0] = Item{.sku = "x", .qty = 20};
    user.limits["a"] = 1;
    user.limits["b"] = 1;
    user.limits["c"] = 1;
    user.tags = {"dup", "dup"};
    user.address->zip = "abc";

    const auto result = validate(user);
    REQUIRE_FALSE(result.ok());
    const auto *name_error = find_error(result, "name", "length");
    REQUIRE(name_error != nullptr);
    CHECK(param(*name_error, "min") == "2");
    CHECK(param(*name_error, "max") == "64");
    CHECK(find_error(result, "email", "email") != nullptr);
    const auto *age_error = find_error(result, "age", "range");
    REQUIRE(age_error != nullptr);
    CHECK(param(*age_error, "minimum") == "18");
    CHECK(param(*age_error, "maximum") == "150");
    CHECK(find_error(result, "items[0].sku", "length") != nullptr);
    CHECK(find_error(result, "items[0].qty", "range") != nullptr);
    CHECK(find_error(result, "limits", "max_properties") != nullptr);
    CHECK(find_error(result, "tags", "unique_items") != nullptr);
    CHECK(find_error(result, "address.zip", "pattern") != nullptr);
}

TEST_CASE("validation: optional fields are skipped when empty and checked when present", "[validation]") {
    CreateUser user = valid_user();
    user.email.reset();
    CHECK(validate(user).ok());

    user.email = std::string{"bad"};
    const auto result = validate(user);
    REQUIRE_FALSE(result.ok());
    CHECK(find_error(result, "email", "email") != nullptr);
}

TEST_CASE("validation: required nullable field via meta::requires_key", "[validation]") {
    RequiredOptional value{};
    // The standalone validator cannot see presence, but requires_key makes an
    // empty required nullable field fail with `required`.
    const auto empty = validate<RequiredOptional>(value);
    REQUIRE_FALSE(empty.ok());
    CHECK(find_error(empty, "note", "required") != nullptr);
}

TEST_CASE("validation: numeric bounds, multipleOf and constants", "[validation]") {
    NumericRules numeric{};
    numeric.whole = 5;
    numeric.ratio = 1.5;
    numeric.count = 4;
    CHECK(validate(numeric).ok());

    numeric.whole = 0;
    numeric.ratio = 0.7;
    numeric.count = 3;
    const auto result = validate(numeric);
    REQUIRE_FALSE(result.ok());
    CHECK(find_error(result, "whole", "range") != nullptr);
    CHECK(find_error(result, "ratio", "range") != nullptr);
    CHECK(find_error(result, "count", "range") != nullptr);

    Constants constants{.kind = "b", .version = 2, .enabled = true};
    CHECK(validate(constants).ok());
    constants.kind = "c";
    constants.version = 3;
    constants.enabled = false;
    const auto constant_result = validate(constants);
    REQUIRE_FALSE(constant_result.ok());
    CHECK(find_error(constant_result, "kind", "one_of") != nullptr);
    CHECK(find_error(constant_result, "version", "const") != nullptr);
    CHECK(find_error(constant_result, "enabled", "const") != nullptr);
}

TEST_CASE("validation: formats accept valid values and reject invalid ones", "[validation]") {
    Formats formats{};
    formats.email = "user@example.com";
    formats.ipv4 = "192.168.1.1";
    formats.ipv6 = "2001:db8::1";
    formats.uuid = "123e4567-e89b-12d3-a456-426614174000";
    formats.date = "2024-02-29";
    formats.time = "12:34:56Z";
    formats.datetime = "2024-02-29T12:34:56+01:00";
    formats.uri = "https://example.com/path?x=1";
    formats.uri_ref = "/relative/path";
    formats.duration = "P1Y2M3DT4H5M6S";
    formats.pointer = "/a/b~1c";
    CHECK(validate(formats).ok());

    formats.email = "missing-at";
    formats.ipv4 = "256.1.1.1";
    formats.ipv6 = "2001:db8:::1";
    formats.uuid = "123e4567-e89b-12d3-a456-42661417400z";
    formats.date = "2023-02-29";
    formats.time = "25:00:00Z";
    formats.datetime = "2024-02-29 12:34:56";
    formats.uri = "not a uri";
    formats.uri_ref = "http://exa mple.com";
    formats.duration = "P";
    formats.pointer = "/bad~2";

    const auto result = validate(formats);
    REQUIRE_FALSE(result.ok());
    CHECK(find_error(result, "email", "email") != nullptr);
    CHECK(find_error(result, "ipv4", "ip") != nullptr);
    CHECK(find_error(result, "ipv6", "ip") != nullptr);
    CHECK(find_error(result, "uuid", "uuid") != nullptr);
    CHECK(find_error(result, "date", "format") != nullptr);
    CHECK(find_error(result, "time", "format") != nullptr);
    CHECK(find_error(result, "datetime", "format") != nullptr);
    CHECK(find_error(result, "uri", "url") != nullptr);
    CHECK(find_error(result, "uri_ref", "url") != nullptr);
    CHECK(find_error(result, "duration", "format") != nullptr);
    CHECK(find_error(result, "pointer", "format") != nullptr);
}

TEST_CASE("validation: invalid UTF-8 and invalid patterns fail closed", "[validation]") {
    Strings value{};
    value.text = std::string{"\xC0\xAF", 2};
    value.pat = "anything";
    const auto result = validate(value);
    REQUIRE_FALSE(result.ok());
    CHECK(find_error(result, "text", "invalid_utf8") != nullptr);
    CHECK(find_error(result, "pat", "pattern") != nullptr);
    // Length counts Unicode code points, not bytes.
    Lengths lengths{.text = "\xC3\xA9\xC3\xA9"};
    CHECK(validate(lengths).ok());
}

TEST_CASE("validation: Rules<T> sidecar fields, schema callback and overrides", "[validation]") {
    RuleForm form{};
    form.password = "pA1";
    form.confirm = "pA1";
    form.card = "4111 1111 1111 1111";
    form.username = "admin";
    form.note = "plain";
    form.flags["enabled"] = 1;
    form.url_value = "https://example.com/a?b=1";
    form.tagged = "okay";
    CHECK(validate(form).ok());

    form.password = "no-space";
    form.confirm = "different";
    form.card = "4111 1111 1111 1112";
    form.username = "taken";
    form.note = std::string{"bad\x01note", 8};
    form.flags.clear();
    form.url_value = "/relative";
    form.tagged = "bad";
    const auto result = validate(form);
    REQUIRE_FALSE(result.ok());
    CHECK(find_error(result, "password", "contains") != nullptr);
    CHECK(find_error(result, "confirm", "must_match") != nullptr);
    CHECK(find_error(result, "card", "credit_card") != nullptr);
    CHECK(find_error(result, "username", "custom") != nullptr);
    CHECK(find_error(result, "note", "non_control_character") != nullptr);
    CHECK(find_error(result, "flags", "contains") != nullptr);
    CHECK(find_error(result, "url_value", "url") != nullptr);
    const auto *tagged = find_error(result, "tagged", "custom_code");
    REQUIRE(tagged != nullptr);
    CHECK(tagged->message == "custom message");

    form.password = "pA1";
    form.confirm = "pA1";
    form.username = "admin";
    form.tagged = "okay";
    CHECK(validate(form).errors.size() >= 4);

    RuleForm long_password{};
    long_password.password = std::string(21, 'A');
    long_password.confirm = long_password.password;
    long_password.card = "4111111111111111";
    long_password.username = "admin";
    long_password.note = "ok";
    long_password.flags["enabled"] = 1;
    long_password.url_value = "https://example.com";
    long_password.tagged = "ok";
    const auto schema_result = validate(long_password);
    REQUIRE_FALSE(schema_result.ok());
    CHECK(find_error(schema_result, "", "schema") != nullptr);
}

TEST_CASE("validation: schema callbacks are skipped when field errors exist and prefix nested paths", "[validation]") {
    // SchemaFlag has no annotated fields, so schema_error alone runs schema.
    SchemaFlag clean{.field_error = false, .schema_error = true};
    const auto ran = validate(clean);
    REQUIRE_FALSE(ran.ok());
    CHECK(find_error(ran, "nested", "schema") != nullptr);

    OuterFlag outer{};
    outer.nested = clean;
    const auto nested = validate(outer);
    REQUIRE_FALSE(nested.ok());
    CHECK(find_error(nested, "nested.nested", "schema") != nullptr);
}

TEST_CASE("validation: Rules apply to present optional fields and skip absent ones", "[validation]") {
    OptionalRules rules{};
    rules.first = "ax";
    rules.second = "ax";
    CHECK(validate(rules).ok());

    rules.first.reset();
    const auto mismatch = validate(rules);
    REQUIRE_FALSE(mismatch.ok());
    CHECK(find_error(mismatch, "second", "must_match") != nullptr);

    rules.second.reset();
    CHECK(validate(rules).ok());
}

TEST_CASE("validation: error count cap marks truncation", "[validation]") {
    CreateUser user = valid_user();
    user.name = "a";
    user.email = "bad";
    user.age = 1;
    user.password = "x";
    user.items.clear();
    user.limits.clear();
    user.tags = {"a", "a"};
    ValidationContext ctx{};
    ctx.max_errors = 2;
    const auto result = validate(user, ctx);
    CHECK(result.errors.size() == 2);
    CHECK(result.truncated);
    const std::string json = field_errors_json(result);
    CHECK(json.find("too_many_errors") != std::string::npos);
}

TEST_CASE("validation: depth and collection limits fail closed", "[validation]") {
    DeepNode root;
    DeepNode *current = &root;
    for (int i = 0; i < 6; ++i) {
        DeepNode next;
        current->child = std::make_unique<DeepNode>(std::move(next));
        current = current->child->get();
    }
    ValidationContext ctx{};
    ctx.max_depth = 3;
    const auto deep = validate(root, ctx);
    REQUIRE_FALSE(deep.ok());
    bool saw_depth = false;
    for (const auto &error : deep.errors) {
        saw_depth = saw_depth || error.code == "max_depth";
    }
    CHECK(saw_depth);

    ItemsVec many{.values = {1, 2, 3, 4, 5}};
    ValidationContext item_ctx{};
    item_ctx.max_items = 2;
    const auto capped = validate(many, item_ctx);
    REQUIRE_FALSE(capped.ok());
    CHECK(find_error(capped, "values", "too_many_items") != nullptr);
}

TEST_CASE("validation: Json<T> rejects missing required fields with 422 and malformed JSON with 400",
          "[validation][extract]") {
    using Body = RequiredBody;
    auto make_req = [](std::string body) {
        Headers headers;
        headers.add("content-type", "application/json");
        return Request(Method::Post, "POST", Version::Http11, "/", std::move(headers),
                       body_from_string(std::move(body)), "", false, false, nullptr, nullptr);
    };
    auto request = make_req(R"({"name":"ada"})");
    auto ok = review_test::run_result(Extractor<Json<Body>>::run(request));
    CHECK(ok.ok());
    CHECK(ok.value.name == "ada");

    auto missing = make_req(R"({"age":3})");
    auto missing_result = review_test::run_result(Extractor<Json<Body>>::run(missing));
    REQUIRE_FALSE(missing_result.ok());
    CHECK(missing_result.error.status == status::unprocessable_content);
    CHECK(missing_result.error.code == "validation_failed");
    CHECK(missing_result.error.details.find("\"path\":\"name\"") != std::string::npos);
    CHECK(missing_result.error.details.find("\"code\":\"required\"") != std::string::npos);

    auto malformed = make_req(R"({"name":)");
    auto malformed_result = review_test::run_result(Extractor<Json<Body>>::run(malformed));
    REQUIRE_FALSE(malformed_result.ok());
    CHECK(malformed_result.error.status == status::bad_request);
    CHECK(malformed_result.error.code == "invalid_json");
}

TEST_CASE("validation: Valid<Json<T>> reports structured field errors", "[validation][extract]") {
    Headers headers;
    headers.add("content-type", "application/json");
    Request request(Method::Post, "POST", Version::Http11, "/", std::move(headers), body_from_string(R"({"name":"x"})"),
                    "", false, false, nullptr, nullptr);
    auto result = review_test::run_result(Extractor<Valid<Json<Payload>>>::run(request));
    REQUIRE_FALSE(result.ok());
    CHECK(result.error.status == status::unprocessable_content);
    CHECK(result.error.code == "validation_failed");
    CHECK(result.error.details.find("\"path\":\"name\"") != std::string::npos);
}

TEST_CASE("validation: glaze meta wrapper fields compile and validate", "[validation]") {
    auto bad = validate(WrappedNumber{.n = 0});
    REQUIRE_FALSE(bad.ok());
    CHECK(find_error(bad, "n", "range") != nullptr);
    CHECK(validate(WrappedNumber{.n = 5}).ok());
}

TEST_CASE("validation: variant with monostate compiles and validates", "[validation]") {
    MaybeString empty{};
    CHECK(validate(empty).ok());
    MaybeString text{std::variant<std::monostate, std::string>{std::string{"ok"}}};
    CHECK(validate(text).ok());
}

TEST_CASE("validation: floating bounds compile and validate under Clang and GCC", "[validation]") {
    FloatBounds ok{.ratio = 0.5, .limited = 1.0f};
    CHECK(validate(ok).ok());
    FloatBounds bad{.ratio = 2.0, .limited = 2.0f};
    auto result = validate(bad);
    REQUIRE_FALSE(result.ok());
    CHECK(find_error(result, "ratio", "range") != nullptr);
    CHECK(find_error(result, "limited", "range") != nullptr);
}

TEST_CASE("validation: uniqueItems fails closed above equality-only threshold", "[validation]") {
    Bag bag;
    bag.items.assign(512, EqOnly{1});
    REQUIRE_FALSE(validate(bag).ok());
    bag.items.assign(513, EqOnly{1});
    auto result = validate(bag);
    REQUIRE_FALSE(result.ok());
    CHECK(field_errors_json(result).find("too_many_items") != std::string::npos);
}

TEST_CASE("validation: max_items prevents uniqueItems work on oversized collections", "[validation]") {
    CountedList list;
    list.items.resize(1000);
    std::hash<Counted>::calls = 0;
    ValidationContext ctx{};
    ctx.max_items = 2;
    auto result = validate(list, ctx);
    REQUIRE_FALSE(result.ok());
    CHECK(std::hash<Counted>::calls == 0);
    CHECK(field_errors_json(result).find("too_many_items") != std::string::npos);
}

TEST_CASE("validation: truncated result is never ok even with max_errors 0", "[validation]") {
    ValidationContext ctx{};
    ctx.max_errors = 0;
    auto result = validate(MinLengthBad{}, ctx);
    CHECK(result.truncated);
    CHECK_FALSE(result.ok());
    CHECK_FALSE(static_cast<bool>(result));
    CHECK_FALSE(result.has_value());
}

TEST_CASE("validation: Json missing key reports nested path and rejects variant object body as 400",
          "[validation][extract]") {
    auto make = [](std::string body) {
        Headers headers;
        headers.add("content-type", "application/json");
        return Request(Method::Post, "POST", Version::Http11, "/", std::move(headers),
                       body_from_string(std::move(body)), "", false, false, nullptr, nullptr);
    };
    auto nested_request = make(R"({"inner":{}})");
    auto nested = review_test::run_result(Extractor<Json<MissingOuter>>::run(nested_request));
    REQUIRE_FALSE(nested.ok());
    CHECK(nested.error.status == status::unprocessable_content);
    CHECK(nested.error.details.find("\"path\":\"inner.city\"") != std::string::npos);

    auto variant_request = make(R"({"pet":{}})");
    auto variant = review_test::run_result(Extractor<Json<PetHolder>>::run(variant_request));
    REQUIRE_FALSE(variant.ok());
    CHECK(variant.error.status == status::bad_request);
    CHECK(variant.error.code == "invalid_json");
}

TEST_CASE("validation: enum constraint fails closed when glaze cannot serialize the value", "[validation]") {
    EnumConstraint value{};
    value.color = static_cast<MetaColor>(99);
    REQUIRE_FALSE(glz::write_json(value.color));
    auto result = validate(value);
    REQUIRE_FALSE(result.ok());
    CHECK(find_error(result, "color", "one_of") != nullptr);
}

TEST_CASE("validation: unordered_set error paths are deterministic", "[validation]") {
    UnorderedSetHolder forward;
    for (auto text : {"a", "bb", "cccccccccccc"}) {
        forward.items.insert(OrderedItem{text});
    }
    UnorderedSetHolder reverse;
    for (auto text : {"cccccccccccc", "bb", "a"}) {
        reverse.items.insert(OrderedItem{text});
    }
    const auto forward_result = validate(forward);
    const auto reverse_result = validate(reverse);
    REQUIRE_FALSE(forward_result.ok());
    CHECK(field_errors_json(forward_result) == field_errors_json(reverse_result));
}

TEST_CASE("validation: custom getter wrapper fields validate through their getter", "[validation]") {
    auto bad = validate(CustomWrapped{.stored = 0});
    REQUIRE_FALSE(bad.ok());
    CHECK(find_error(bad, "stored", "range") != nullptr);
    CHECK(validate(CustomWrapped{.stored = 1}).ok());
}

TEST_CASE("validation: RFC format edge cases rejected", "[validation]") {
    FormatEdges bad{.rptr = "01", .uri = "http://a@b@c.com/", .mail = "user@[ipv6:::1"};
    auto result = validate(bad);
    REQUIRE_FALSE(result.ok());
    CHECK(find_error(result, "rptr", "format") != nullptr);
    CHECK(find_error(result, "uri", "url") != nullptr);
    CHECK(find_error(result, "mail", "email") != nullptr);
    FormatEdges ok{.rptr = "0/a", .uri = "https://example.com/path?x=1", .mail = "user@[IPv6:::1]"};
    CHECK(validate(ok).ok());
}

// core/span.h and core/format.h: std-backed paths and self-contained fallbacks.

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cstdint>
#include <numeric>
#include <ostream>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#include <simple_http/core/format.h>
#include <simple_http/core/span.h>

using namespace simple_http;

namespace {

struct Printable {
    int value;
};

std::ostream &operator<<(std::ostream &out, const Printable &value) {
    return out << "Printable(" << value.value << ")";
}

struct Opaque {};

template <typename Span> void check_span_basics(Span view) {
    CHECK(view.size() == 3);
    CHECK_FALSE(view.empty());
    CHECK(view.size_bytes() == 3 * sizeof(int));
    CHECK(view.data() != nullptr);
    CHECK(view.front() == 1);
    CHECK(view.back() == 3);
    CHECK(view[1] == 2);
    CHECK(std::accumulate(view.begin(), view.end(), 0) == 6);

    const auto tail = view.subspan(1);
    CHECK(tail.size() == 2);
    CHECK(tail[0] == 2);
    CHECK(tail[1] == 3);

    const auto middle = view.subspan(1, 1);
    CHECK(middle.size() == 1);
    CHECK(middle[0] == 2);

    const auto first_two = view.template first<2>();
    CHECK(first_two.size() == 2);
    CHECK(first_two[0] == 1);
    CHECK(first_two[1] == 2);

    const auto last_two = view.template last<2>();
    CHECK(last_two.size() == 2);
    CHECK(last_two[0] == 2);
    CHECK(last_two[1] == 3);
}

} // namespace

TEST_CASE("core/span: public alias behaves like a contiguous view", "[core][span]") {
    int values[] = {1, 2, 3};
    span<int> mutable_view{values};
    check_span_basics(mutable_view);

    span<const int> const_view = mutable_view;
    check_span_basics(const_view);

    std::array<int, 3> array{1, 2, 3};
    span<const int> from_array = array;
    check_span_basics(from_array);

    std::vector<int> vector{1, 2, 3};
    span<const int> from_vector = vector;
    check_span_basics(from_vector);

    span<const int> empty;
    CHECK(empty.empty());
    CHECK(empty.size() == 0);

    int pair[] = {1, 2};
    span<int, 2> fixed{pair};
    CHECK(fixed.size() == 2);
    CHECK(fixed.back() == 2);

    const auto first = mutable_view.first<1>();
    const auto last = mutable_view.last<1>();
    CHECK(first.data() == values);
    CHECK(last.data() == values + 2);
}

TEST_CASE("core/span: fallback implementation is usable independently of std::span", "[core][span]") {
    int values[] = {1, 2, 3};
    detail::span_impl<int> mutable_view{values};
    check_span_basics(mutable_view);

    detail::span_impl<const int> const_view = mutable_view;
    check_span_basics(const_view);

    detail::span_impl<const int> empty;
    CHECK(empty.empty());
    CHECK(empty.data() == nullptr);

    const auto slice = const_view.subspan(1, 2);
    CHECK(slice.size() == 2);
    CHECK(slice[0] == 2);

    const auto fixed_slice = mutable_view.subspan<1, 2>();
    CHECK(fixed_slice.size() == 2);
    CHECK(fixed_slice[0] == 2);
}

TEST_CASE("core/format: standard and fallback formatters support the logging subset", "[core][format]") {
    CHECK(simple_http::format("{} {} {} {}", 42, true, 'x', std::string{"hi"}) == "42 true x hi");
    CHECK(simple_http::format("{}", -7) == "-7");
    CHECK(simple_http::format("{}", std::uint64_t{18446744073709551615ULL}) == "18446744073709551615");
    CHECK(simple_http::format("{}", std::string_view{"view"}) == "view");
    CHECK(simple_http::format("{}", "literal") == "literal");
    CHECK(simple_http::format("{}", false) == "false");
    CHECK(simple_http::format("{{{}}}", 9) == "{9}");
    CHECK(simple_http::format("hello") == "hello");

    const char *null_string = nullptr;
    CHECK(simple_http::format("a{}b", null_string) == "ab");

    // Streamable user types and floats stay on the fallback path; opaque types
    // render the historical placeholder.
    CHECK(simple_http::format("{}", Printable{7}) == "Printable(7)");
    CHECK(simple_http::format("{}", 1.25) == "1.25");
    CHECK(simple_http::format("{}", Opaque{}) == "<value>");

    // Lenient placeholder handling is part of the logging facade contract.
    CHECK(simple_http::format("{} {}", 1) == "1 {}");
    CHECK(simple_http::format("{}", 1, 2) == "1");
    CHECK(simple_http::format("{}", "{}") == "{}");
}

TEST_CASE("core/format: fallback and standard backends agree on supported values", "[core][format]") {
    const auto exercise = [](auto tag) {
        constexpr bool use_std = decltype(tag)::value;
        CHECK(detail::format_impl<use_std>("{} {} {} {}", 42, true, 'x', std::string{"hi"}) == "42 true x hi");
        CHECK(detail::format_impl<use_std>("{} {}", -7, std::uint64_t{99}) == "-7 99");
        CHECK(detail::format_impl<use_std>("{{{}}}", 9) == "{9}");
        CHECK(detail::format_impl<use_std>("{}", Printable{7}) == "Printable(7)");
        CHECK(detail::format_impl<use_std>("{}", 1.25) == "1.25");
        CHECK(detail::format_impl<use_std>("{}", Opaque{}) == "<value>");
        CHECK(detail::format_impl<use_std>("{} {}", 1) == "1 {}");
    };
    exercise(std::false_type{});
#if SIMPLE_HTTP_HAS_STD_FORMAT
    exercise(std::true_type{});
#endif
}

#pragma once

// Non-owning contiguous view.
//
// Uses std::span when the standard library provides it (C++20+ with
// __cpp_lib_span). Older C++20 toolchains without <span> fall back to a small
// std::span-compatible implementation below. Override feature detection with
// -DSIMPLE_HTTP_HAS_STD_SPAN=0 (force fallback) or =1 (force std::span).

#include <array>
#include <cstddef>
#include <iterator>
#include <limits>
#include <type_traits>
#include <utility>

#if !defined(SIMPLE_HTTP_HAS_STD_SPAN)
#if defined(__has_include)
#if __has_include(<version>)
#include <version>
#endif
#if defined(__cplusplus) && __cplusplus >= 202002L && defined(__cpp_lib_span) && __cpp_lib_span >= 202002L
#define SIMPLE_HTTP_HAS_STD_SPAN 1
#else
#define SIMPLE_HTTP_HAS_STD_SPAN 0
#endif
#else
#define SIMPLE_HTTP_HAS_STD_SPAN 0
#endif
#endif

#if SIMPLE_HTTP_HAS_STD_SPAN
#if defined(__has_include)
#if __has_include(<span>)
#include <span>
#else
#undef SIMPLE_HTTP_HAS_STD_SPAN
#define SIMPLE_HTTP_HAS_STD_SPAN 0
#endif
#else
#include <span>
#endif
#endif

namespace simple_http {

inline constexpr std::size_t dynamic_extent = std::numeric_limits<std::size_t>::max();

namespace detail {

template <typename T, std::size_t Extent = dynamic_extent> class span_impl;

template <typename T> struct is_span_impl : std::false_type {};
template <typename T, std::size_t Extent> struct is_span_impl<span_impl<T, Extent>> : std::true_type {};

template <typename T> struct is_std_array : std::false_type {};
template <typename T, std::size_t N> struct is_std_array<std::array<T, N>> : std::true_type {};

// The template parameter is intentionally constrained on data()/size() rather
// than any range: a span has to be contiguous and have a cheap borrow.
template <typename C, typename = void> struct is_contiguous_container : std::false_type {};
template <typename C>
struct is_contiguous_container<C,
                               std::void_t<decltype(std::declval<C &>().data()), decltype(std::declval<C &>().size())>>
    : std::true_type {};

template <typename T, std::size_t Extent> class span_impl {
  public:
    using element_type = T;
    using value_type = std::remove_cv_t<T>;
    using size_type = std::size_t;
    using difference_type = std::ptrdiff_t;
    using pointer = T *;
    using const_pointer = const T *;
    using reference = T &;
    using const_reference = const T &;
    using iterator = T *;
    using reverse_iterator = std::reverse_iterator<iterator>;

    template <std::size_t E = Extent, std::enable_if_t<E == dynamic_extent || E == 0, int> = 0>
    constexpr span_impl() noexcept : m_data(nullptr), m_size(0) {}

    constexpr span_impl(pointer data, size_type count) noexcept
        : m_data(data), m_size(Extent == dynamic_extent ? count : Extent) {}

    template <typename U, std::size_t N, std::enable_if_t<std::is_convertible_v<U (*)[], T (*)[]>, int> = 0,
              std::enable_if_t<Extent == dynamic_extent || Extent == N, int> = 0>
    constexpr span_impl(U (&array)[N]) noexcept : m_data(array), m_size(Extent == dynamic_extent ? N : Extent) {}

    template <typename U, std::size_t N, std::enable_if_t<std::is_convertible_v<U *, T *>, int> = 0,
              std::enable_if_t<Extent == dynamic_extent || Extent == N, int> = 0>
    constexpr span_impl(std::array<U, N> &array) noexcept
        : m_data(array.data()), m_size(Extent == dynamic_extent ? N : Extent) {}

    template <typename U, std::size_t N, std::enable_if_t<std::is_convertible_v<const U *, T *>, int> = 0,
              std::enable_if_t<Extent == dynamic_extent || Extent == N, int> = 0>
    constexpr span_impl(const std::array<U, N> &array) noexcept
        : m_data(array.data()), m_size(Extent == dynamic_extent ? N : Extent) {}

    // A temporary array would leave the span dangling; reject it like a
    // borrowed_range constraint would.
    template <typename U, std::size_t N, std::enable_if_t<std::is_convertible_v<const U *, T *>, int> = 0,
              std::enable_if_t<Extent == dynamic_extent || Extent == N, int> = 0>
    constexpr span_impl(const std::array<U, N> &&) = delete;

    template <
        typename C, std::size_t E = Extent,
        std::enable_if_t<E == dynamic_extent && is_contiguous_container<C>::value &&
                             !is_std_array<std::remove_cv_t<C>>::value && !is_span_impl<std::remove_cv_t<C>>::value &&
                             std::is_convertible_v<decltype(std::declval<C &>().data()), T *>,
                         int> = 0>
    constexpr span_impl(C &container) noexcept
        : m_data(container.data()), m_size(static_cast<size_type>(container.size())) {}

    template <typename U, std::size_t N, std::enable_if_t<std::is_convertible_v<U (*)[], T (*)[]>, int> = 0,
              std::enable_if_t<Extent == dynamic_extent || Extent == N, int> = 0>
    constexpr span_impl(const span_impl<U, N> &other) noexcept : m_data(other.data()), m_size(other.size()) {}

    [[nodiscard]] constexpr iterator begin() const noexcept { return m_data; }
    [[nodiscard]] constexpr iterator end() const noexcept { return m_data != nullptr ? m_data + m_size : m_data; }
    [[nodiscard]] constexpr iterator cbegin() const noexcept { return begin(); }
    [[nodiscard]] constexpr iterator cend() const noexcept { return end(); }
    [[nodiscard]] constexpr reverse_iterator rbegin() const noexcept { return reverse_iterator(end()); }
    [[nodiscard]] constexpr reverse_iterator rend() const noexcept { return reverse_iterator(begin()); }

    [[nodiscard]] constexpr pointer data() const noexcept { return m_data; }
    [[nodiscard]] constexpr size_type size() const noexcept { return m_size; }
    [[nodiscard]] constexpr size_type size_bytes() const noexcept { return m_size * sizeof(T); }
    [[nodiscard]] constexpr bool empty() const noexcept { return m_size == 0; }

    [[nodiscard]] constexpr reference operator[](size_type index) const noexcept { return m_data[index]; }
    [[nodiscard]] constexpr reference front() const noexcept { return m_data[0]; }
    [[nodiscard]] constexpr reference back() const noexcept { return m_data[m_size - 1]; }

    template <std::size_t Count> [[nodiscard]] constexpr span_impl<T, Count> first() const noexcept {
        static_assert(Extent == dynamic_extent || Count <= Extent, "Count exceeds span extent");
        return span_impl<T, Count>(m_data, Count);
    }

    template <std::size_t Count> [[nodiscard]] constexpr span_impl<T, Count> last() const noexcept {
        static_assert(Extent == dynamic_extent || Count <= Extent, "Count exceeds span extent");
        const size_type offset = m_size - Count;
        return span_impl<T, Count>(offset == 0 ? m_data : m_data + offset, Count);
    }

    template <std::size_t Offset, std::size_t Count = dynamic_extent>
    [[nodiscard]] constexpr auto subspan() const noexcept {
        static_assert(Extent == dynamic_extent || Offset <= Extent, "Offset exceeds span extent");
        static_assert(Count == dynamic_extent || Extent == dynamic_extent || Count <= Extent - Offset,
                      "Count exceeds span extent");
        constexpr std::size_t NewExtent =
            Count != dynamic_extent ? Count : (Extent != dynamic_extent ? Extent - Offset : dynamic_extent);
        const size_type new_size = Count == dynamic_extent ? m_size - Offset : Count;
        const pointer new_data = Offset == 0 ? m_data : m_data + Offset;
        return span_impl<T, NewExtent>(new_data, new_size);
    }

    [[nodiscard]] constexpr span_impl<T, dynamic_extent> subspan(size_type offset,
                                                                 size_type count = dynamic_extent) const noexcept {
        const pointer new_data = offset == 0 ? m_data : m_data + offset;
        const size_type new_size = count == dynamic_extent ? m_size - offset : count;
        return span_impl<T, dynamic_extent>(new_data, new_size);
    }

  private:
    pointer m_data;
    size_type m_size;
};

} // namespace detail

#if SIMPLE_HTTP_HAS_STD_SPAN
template <typename T, std::size_t Extent = dynamic_extent> using span = std::span<T, Extent>;
#else
template <typename T, std::size_t Extent = dynamic_extent> using span = detail::span_impl<T, Extent>;
#endif

} // namespace simple_http

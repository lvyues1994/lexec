#pragma once

#include <lexec/detail/config.hpp>

#include <cstddef>
#include <type_traits>
#include <utility>

namespace lexec::detail {

// Use empty bases rather than [[no_unique_address]] members (Clang 18 crashes on
// nested aggregate initialization of the latter). Initializing a base from a
// prvalue may need an implicit, trivial move or, for a const prvalue, copy.
template <class T>
inline constexpr bool use_empty_base_v =
    std::conjunction_v<std::is_empty<T>, std::negation<std::is_final<T>>, std::is_trivially_move_constructible<T>,
                       std::is_trivially_copy_constructible<T>, std::is_convertible<T const &, T>>;

template <std::size_t I, class T, bool = use_empty_base_v<T>>
struct box {
    T value;
};

template <std::size_t I, class T>
struct box<I, T, true> : T {};

template <std::size_t I, class T>
constexpr T &get(box<I, T, false> &b) noexcept {
    return b.value;
}

template <std::size_t I, class T>
constexpr T const &get(box<I, T, false> const &b) noexcept {
    return b.value;
}

template <std::size_t I, class T>
constexpr T &&get(box<I, T, false> &&b) noexcept {
    return static_cast<T &&>(b.value);
}

template <std::size_t I, class T>
constexpr T &get(box<I, T, true> &b) noexcept {
    return b;
}

template <std::size_t I, class T>
constexpr T const &get(box<I, T, true> const &b) noexcept {
    return b;
}

template <std::size_t I, class T>
constexpr T &&get(box<I, T, true> &&b) noexcept {
    return static_cast<T &&>(b);
}

template <class Indices, class... Ts>
struct tuple_impl;

// An aggregate: `tuple<A, B>{{a}, {b}}` initializes each element directly from its
// initializer, so a prvalue of an immovable type is constructed in place.
template <std::size_t... Is, class... Ts>
struct tuple_impl<std::index_sequence<Is...>, Ts...> : box<Is, Ts>... {
    template <class Fn>
    constexpr decltype(auto) apply(Fn &&fn) & noexcept(noexcept(static_cast<Fn &&>(fn)(std::declval<Ts &>()...))) {
        return static_cast<Fn &&>(fn)(detail::get<Is>(*this)...);
    }

    template <class Fn>
    constexpr decltype(auto) apply(Fn &&fn) const & noexcept(
        noexcept(static_cast<Fn &&>(fn)(std::declval<Ts const &>()...))) {
        return static_cast<Fn &&>(fn)(detail::get<Is>(*this)...);
    }

    template <class Fn>
    constexpr decltype(auto) apply(Fn &&fn) && noexcept(noexcept(static_cast<Fn &&>(fn)(std::declval<Ts>()...))) {
        return static_cast<Fn &&>(fn)(detail::get<Is>(static_cast<tuple_impl &&>(*this))...);
    }
};

template <class... Ts>
struct tuple_for {
    using type = tuple_impl<std::index_sequence_for<Ts...>, Ts...>;
};

// MSVC crashes (C1001) expanding a dependent pack into an alias template that names the
// pack twice, as `tuple_impl<std::index_sequence_for<Ts...>, Ts...>` would.
template <class... Ts>
using tuple = typename tuple_for<Ts...>::type;

} // namespace lexec::detail

#pragma once

#include <lexec/detail/meta.hpp>
#include <lexec/detail/tuple.hpp>

#include <cstddef>
#include <type_traits>
#include <utility>

namespace lexec {

struct forwarding_query_t {
    template <class Query>
    constexpr bool operator()(Query const &) const noexcept;
};

inline constexpr forwarding_query_t forwarding_query{};

namespace detail {

template <class Env, class Query, class... Args>
using query_result_t = decltype(std::declval<Env>().query(std::declval<Query>(), std::declval<Args>()...));

template <class Env, class Query, class... Args>
inline constexpr bool has_query_v = is_detected_v<query_result_t, Env, Query, Args...>;

template <class Query>
using forwarding_query_member_t = std::enable_if_t<Query{}.query(forwarding_query_t{}), bool>;

template <class Query>
constexpr bool is_forwarding_query() noexcept {
    if constexpr (is_detected_v<forwarding_query_member_t, Query>) {
        return true;
    } else {
        return std::is_base_of_v<forwarding_query_t, Query>;
    }
}

} // namespace detail

template <class Query>
constexpr bool forwarding_query_t::operator()(Query const &) const noexcept {
    return detail::is_forwarding_query<Query>();
}

template <class Query>
inline constexpr bool is_forwarding_query_v = detail::is_forwarding_query<Query>();

template <class Query, class Value>
struct prop {
    constexpr prop(Query, Value value_) noexcept(std::is_nothrow_move_constructible_v<Value>)
        : value(static_cast<Value &&>(value_)) {}

    constexpr Value const &query(Query) const noexcept { return value; }

    Value value;
};

template <class Query, class Value>
prop(Query, Value) -> prop<Query, Value>;

namespace detail {

template <class Query, class ArgList, class... Envs>
struct first_env_with_query;

template <class Query, class... Args, class... Envs>
struct first_env_with_query<Query, type_list<Args...>, Envs...> {
    static constexpr std::size_t find() noexcept {
        constexpr bool found[] = {has_query_v<Envs const &, Query, Args...>..., true};
        auto index = std::size_t{0};
        while (not found[index]) {
            ++index;
        }
        return index;
    }

    static constexpr std::size_t value = find();
};

template <class Query, class ArgList, class... Envs>
inline constexpr std::size_t first_env_with_query_v = first_env_with_query<Query, ArgList, Envs...>::value;

template <class Query, class ArgList, class... Envs>
using enable_env_query_t = std::enable_if_t<(first_env_with_query_v<Query, ArgList, Envs...> < sizeof...(Envs))>;

} // namespace detail

// Joins environments; a query is answered by the first environment that supports it.
template <class... Envs>
struct env {
    constexpr explicit env(Envs... envs_) noexcept((std::is_nothrow_move_constructible_v<Envs> and ...))
        : envs{{static_cast<Envs &&>(envs_)}...} {}

    // GCC 11 tries to move immovable members in a constexpr constructor even
    // when initialized from prvalues. This path constructs them in place.
    template <class... Make, std::enable_if_t<sizeof...(Make) == sizeof...(Envs), int> = 0>
    explicit env(std::in_place_t, Make const &...make) noexcept(noexcept(detail::tuple<Envs...>{{make()}...}))
        : envs{{make()}...} {}

    template <class Query, class... Args, class = detail::enable_env_query_t<Query, detail::type_list<Args...>, Envs...>>
    constexpr decltype(auto) query(Query query_tag, Args &&...args) const noexcept {
        constexpr auto index = detail::first_env_with_query_v<Query, detail::type_list<Args...>, Envs...>;
        return detail::get<index>(envs).query(query_tag, static_cast<Args &&>(args)...);
    }

    detail::tuple<Envs...> envs;
};

template <>
struct env<> {};

template <class... Envs>
env(Envs...) -> env<Envs...>;

namespace detail {

template <class T>
using get_env_member_t = decltype(std::declval<T const &>().get_env());

} // namespace detail

struct get_env_t {
    template <class T>
    constexpr decltype(auto) operator()(T const &obj) const noexcept {
        if constexpr (detail::is_detected_v<detail::get_env_member_t, T>) {
            static_assert(noexcept(obj.get_env()), "get_env member must be noexcept");
            return obj.get_env();
        } else {
            return env<>{};
        }
    }
};

inline constexpr get_env_t get_env{};

template <class T>
using env_of_t = decltype(get_env(std::declval<T>()));

namespace detail {

// Only an lvalue returned by get_env outlives the view. Even a mutable lvalue is read-only here.
template <class Env>
using stored_env_t = std::conditional_t<std::is_lvalue_reference_v<Env>, std::remove_reference_t<Env> const &,
                                        remove_cvref_t<Env>>;

// Exposes only the forwarding queries of the wrapped environment.
template <class Env>
struct fwd_env {
    Env base;

    template <class Query, class... Args,
              class = std::enable_if_t<is_forwarding_query_v<Query> and has_query_v<Env const &, Query, Args...>>>
    constexpr decltype(auto) query(Query query_tag, Args &&...args) const noexcept {
        return base.query(query_tag, static_cast<Args &&>(args)...);
    }
};

template <class Env>
struct fwd_env_of {
    using type = fwd_env<Env>;
};

template <class Env>
struct fwd_env_of<fwd_env<Env>> {
    using type = fwd_env<Env>;
};

// Reuse a borrowed view without tying its lifetime to the intermediate wrapper.
// An owning lvalue, in contrast, must itself be borrowed.
template <class Env>
struct fwd_env_of<fwd_env<Env const &> const &> {
    using type = fwd_env<Env const &>;
};

template <class Env>
using fwd_env_t = typename fwd_env_of<stored_env_t<Env>>::type;

template <class Env>
constexpr fwd_env_t<Env> make_fwd_env(Env &&base) noexcept(noexcept(fwd_env_t<Env>{static_cast<Env &&>(base)})) {
    return fwd_env_t<Env>{static_cast<Env &&>(base)};
}

// Passing get_env's prvalue through an Env && parameter would materialize it and require a move.
template <class T>
constexpr fwd_env_t<env_of_t<T>> get_fwd_env(T const &obj) noexcept {
    return fwd_env_t<env_of_t<T>>{lexec::get_env(obj)};
}

template <class... Make>
constexpr auto join_env_with(Make const &...make) noexcept {
    using result = env<stored_env_t<decltype(make())>...>;
    if constexpr ((std::is_trivially_move_constructible_v<stored_env_t<decltype(make())>> and ...)) {
        return result{make()...};
    } else {
        return result{std::in_place, make...};
    }
}

template <class First, class T>
constexpr auto join_fwd_env(First const &first, T const &obj) noexcept {
    return join_env_with(first, [&obj] { return detail::get_fwd_env(obj); });
}

// Answers every query of an environment that outlives it, without copying it.
template <class Env>
struct env_ref {
    template <class Query, class... Args, class = std::enable_if_t<has_query_v<Env const &, Query, Args...>>>
    constexpr decltype(auto) query(Query query_tag, Args &&...args) const noexcept {
        return target->query(query_tag, static_cast<Args &&>(args)...);
    }

    Env const *target;
};

} // namespace detail

} // namespace lexec

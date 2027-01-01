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

// [exec.env] checks the constraint with Query(), but selects the first
// subobject that accepts the named (lvalue) tag.
template <class Env, class Query, class... Args>
using env_query_t = decltype(std::declval<Env const &>().query(Query(), std::declval<Args>()...));

template <std::size_t I, class Env, class Query, class... Args>
struct env_query_match : std::bool_constant<has_query_v<Env const &, Query &, Args...>> {
    static constexpr std::size_t index = I;
};

template <class Query, class... Args, class... Envs, std::size_t... Is>
constexpr std::size_t first_env_with_query(type_list<Envs...>, std::index_sequence<Is...>) noexcept {
    // Short-circuit shadowed queries without a constexpr call per environment.
    using first = std::disjunction<env_query_match<Is, Envs, Query, Args...>...>;
    if constexpr (first::value and std::disjunction_v<detector<void, env_query_t, Envs, Query, Args...>...>) {
        return first::index;
    }
    return sizeof...(Envs);
}

} // namespace detail

// Joins environments; a query is answered by the first environment that supports it.
template <class... Envs>
struct env {
    detail::tuple<Envs...> envs;

    constexpr explicit env(Envs... envs_) noexcept((std::is_nothrow_move_constructible_v<Envs> and ...))
        : envs{{static_cast<Envs &&>(envs_)}...} {}

    // GCC 11 tries to move immovable members in a constexpr constructor even
    // when initialized from prvalues. This path constructs them in place.
    template <class... Make, std::enable_if_t<sizeof...(Make) == sizeof...(Envs), int> = 0>
    explicit env(std::in_place_t, Make const &...make) noexcept(noexcept(detail::tuple<Envs...>{{make()}...}))
        : envs{{make()}...} {}

    template <class Query, class... Args,
              std::size_t I = detail::first_env_with_query<Query, Args...>(detail::type_list<Envs...>{},
                                                                          std::index_sequence_for<Envs...>{}),
              std::enable_if_t<(I < sizeof...(Envs)), int> = 0>
    constexpr decltype(auto) query(Query query_tag, Args &&...args) const
        noexcept(noexcept(detail::get<I>(envs).query(query_tag, static_cast<Args &&>(args)...))) {
        return detail::get<I>(envs).query(query_tag, static_cast<Args &&>(args)...);
    }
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

// A by-value wrapper must accept the original query and be able to pass
// its named tag on. It must not enable a query that only accepts Tag&.
template <class Env, class Query, class... Args>
inline constexpr bool can_relay_query_v =
    has_query_v<Env const &, Query, Args...> and has_query_v<Env const &, Query &, Args...>;

// Exposes only the forwarding queries of the wrapped environment.
template <class Env>
struct fwd_env {
    Env base;

    // Two parameters, so that a query that is not forwarded is not even asked of base.
    template <class Query, class... Args, class = std::enable_if_t<is_forwarding_query_v<Query>>,
              class = std::enable_if_t<can_relay_query_v<Env, Query, Args...>>>
    constexpr decltype(auto) query(Query query_tag, Args &&...args) const
        noexcept(noexcept(base.query(query_tag, static_cast<Args &&>(args)...))) {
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
    Env const *target;

    template <class Query, class... Args, class = std::enable_if_t<can_relay_query_v<Env, Query, Args...>>>
    constexpr decltype(auto) query(Query query_tag, Args &&...args) const
        noexcept(noexcept(target->query(query_tag, static_cast<Args &&>(args)...))) {
        return target->query(query_tag, static_cast<Args &&>(args)...);
    }
};

} // namespace detail

} // namespace lexec

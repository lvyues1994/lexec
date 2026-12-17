#pragma once

#include <lexec/core/completion_tags.hpp>
#include <lexec/core/domain.hpp>
#include <lexec/core/env.hpp>
#include <lexec/core/operation_state.hpp>
#include <lexec/detail/meta.hpp>

#include <type_traits>
#include <utility>

namespace lexec {

namespace detail {

template <class Sndr, class Env>
using completion_domain_query_t =
    remove_cvref_t<decltype(get_completion_domain<>(get_env(std::declval<Sndr>()), std::declval<Env const &>()))>;

// Completion steps follow the new sender's domain. Start steps need only the
// environment; do not probe the intermediate sender's completion attributes.
template <class Tag, class Sndr, class Env>
struct transform_domain {
    using type = detected_or_t<default_domain, completion_domain_query_t, Sndr, Env>;
};

template <class Sndr, class Env>
struct transform_domain<start_t, Sndr, Env> {
    using type = remove_cvref_t<decltype(get_domain(std::declval<Env const &>()))>;
};

// default_domain only delegates to the tag. Probe indeterminate_domain to check its
// components agree, but its default fallback is not a customization either.
template <class Domain, class Tag, class Sndr, class Env>
inline constexpr bool has_domain_transform_v = is_detected_v<own_transform_result_t, Domain, Tag, Sndr, Env>;

template <class Tag, class Sndr, class Env>
inline constexpr bool has_domain_transform_v<default_domain, Tag, Sndr, Env> = false;

template <class Tag, class Sndr, class Env, class... Domains>
inline constexpr bool has_domain_transform_v<indeterminate_domain<Domains...>, Tag, Sndr, Env> =
    is_detected_v<own_transform_result_t, indeterminate_domain<Domains...>, Tag, Sndr, Env> and
    is_detected_v<tag_transform_result_t, Tag, Sndr, Env>;

template <class Sndr>
struct no_transform {
    using type = Sndr;
    static constexpr bool identity = true;
    static constexpr bool nothrow = true;
    static constexpr bool borrowed = std::is_lvalue_reference_v<Sndr>;
    static constexpr bool nothrow_public = borrowed or std::is_nothrow_constructible_v<remove_cvref_t<Sndr>, Sndr>;
};

template <class Provider, class Tag, class Sndr, class Env>
struct transform_step;

// Either no customization or a same-type result ends just the current stage.
template <class Tag, class Sndr, class Env, bool Fixed = false>
constexpr auto select_transform() noexcept {
    if constexpr (not Fixed) {
        using domain = typename transform_domain<Tag, Sndr, Env>::type;
        if constexpr (has_domain_transform_v<domain, Tag, Sndr, Env>) {
            return transform_step<domain, Tag, Sndr, Env>{};
        } else if constexpr (is_detected_v<tag_transform_result_t, Tag, Sndr, Env>) {
            return transform_step<tag_of_t<Sndr>, Tag, Sndr, Env>{};
        } else {
            return select_transform<Tag, Sndr, Env, true>();
        }
    } else if constexpr (std::is_same_v<Tag, set_value_t>) {
        return select_transform<start_t, Sndr, Env>();
    } else {
        return no_transform<Sndr>{};
    }
}

template <class Provider, class Tag, class Sndr, class Env>
struct transform_step {
    using result = own_transform_result_t<Provider, Tag, Sndr, Env>;
    static constexpr bool fixed = std::is_same_v<remove_cvref_t<result>, remove_cvref_t<Sndr>>;
    using next = decltype(select_transform<Tag, result, Env, fixed>());
    using type = typename next::type;
    static constexpr bool identity = false;

    static constexpr bool nothrow =
        noexcept(detail::invoke_transform<Provider, Tag>(std::declval<Sndr>(), std::declval<Env const &>())) and next::nothrow;

    // Connect while all intermediate senders are alive, including when a later
    // customization returns a reference to an earlier step's prvalue.
    template <class Rcvr>
    static constexpr decltype(auto) connect(Sndr &&sndr, Env const &env, Rcvr &&rcvr) noexcept(
        nothrow and noexcept(std::declval<type>().connect(std::declval<Rcvr>()))) {
        if constexpr (next::identity) {
            return detail::invoke_transform<Provider, Tag>(static_cast<Sndr &&>(sndr), env)
                .connect(static_cast<Rcvr &&>(rcvr));
        } else {
            return next::connect(detail::invoke_transform<Provider, Tag>(static_cast<Sndr &&>(sndr), env), env,
                                 static_cast<Rcvr &&>(rcvr));
        }
    }

    // Only an unbroken chain of references can return a borrowed lvalue publicly.
    static constexpr bool borrowed = std::is_reference_v<Sndr> and next::borrowed;
    using public_result = std::conditional_t<borrowed, type, remove_cvref_t<type>>;

    static constexpr bool nothrow_public =
        nothrow and (not std::is_reference_v<type> or borrowed or std::is_nothrow_constructible_v<public_result, type>);

    static constexpr public_result apply(Sndr &&sndr, Env const &env) noexcept(nothrow_public) {
        if constexpr (next::identity) {
            return static_cast<public_result>(detail::invoke_transform<Provider, Tag>(static_cast<Sndr &&>(sndr), env));
        } else {
            return static_cast<public_result>(
                next::apply(detail::invoke_transform<Provider, Tag>(static_cast<Sndr &&>(sndr), env), env));
        }
    }
};

template <class Sndr, class Env>
using sender_transform = decltype(select_transform<set_value_t, Sndr, std::remove_reference_t<Env>>());

template <class Sndr, class Env>
using connected_sender_t = typename sender_transform<Sndr, Env>::type;

} // namespace detail

// With no customization, only the public API materializes an rvalue sender.
template <class Sndr, class Env>
constexpr decltype(auto) transform_sender(Sndr &&sndr, Env const &env) noexcept(
    detail::sender_transform<Sndr, Env>::nothrow_public) {
    using transform = detail::sender_transform<Sndr, Env>;
    if constexpr (transform::identity) {
        return static_cast<Sndr>(static_cast<Sndr &&>(sndr));
    } else {
        return transform::apply(static_cast<Sndr &&>(sndr), env);
    }
}

} // namespace lexec

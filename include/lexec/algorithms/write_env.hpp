#pragma once

#include <lexec/core/env.hpp>
#include <lexec/core/queries.hpp>
#include <lexec/core/sender.hpp>
#include <lexec/detail/meta.hpp>
#include <lexec/framework/basic_sender.hpp>
#include <lexec/framework/sender_adaptor_closure.hpp>
#include <lexec/stop_token.hpp>

#include <type_traits>
#include <utility>

namespace lexec {

struct write_env_t;

namespace detail {

// Only the receiver's environment is filtered. The written layer can answer
// the child even when no receiver environment was supplied for the signatures.
// A start scheduler written without a domain takes the receiver's domain's place, so that
// the domain is that scheduler's (cplusplus/sender-receiver#387), as under SCHED-ENV.
template <class Written>
inline constexpr bool writes_start_only_v =
    has_query_v<Written const &, get_start_scheduler_t> and not has_query_v<Written const &, get_domain_t>;

template <class Written, class Env>
using write_env_forwarded_t =
    std::conditional_t<writes_start_only_v<Written>, fwd_env_hiding<Env, get_domain_t>, fwd_env_t<Env>>;

template <class Written, class... Env>
using write_env_joined_t = env<env_ref<Written>, write_env_forwarded_t<Written, Env>...>;

struct write_env_impls : default_impls {
    template <class Self, class... Env>
    using completions = completion_signatures_of_t<child_of_t<Self, 0>, write_env_joined_t<data_of_t<Self>, Env...>>;

    template <class Index, class Written, class Rcvr>
    static constexpr auto get_env(Index, Written const &written, Rcvr const &rcvr) noexcept
        -> write_env_joined_t<Written, env_of_t<Rcvr>> {
        return detail::join_env_with([&written] { return env_ref<Written>{&written}; }, [&rcvr] {
            if constexpr (writes_start_only_v<Written>) {
                return detail::get_fwd_env_hiding<get_domain_t>(rcvr);
            } else {
                return detail::get_fwd_env(rcvr);
            }
        });
    }

    // Writing an environment does not move the child, so the sender completes where it is
    // started when the child does, unless a written start scheduler moves that place.
    template <class Sndr, std::enable_if_t<not has_query_v<data_of_t<Sndr> const &, get_start_scheduler_t>, int> = 0>
    static constexpr auto affine(Sndr &&sndr)
        -> decltype(data_adaptor<write_env_t>{}(detail::get<0>(std::declval<Sndr>().children).affine(),
                                                std::declval<Sndr>().data)) {
        return data_adaptor<write_env_t>{}(detail::get<0>(static_cast<Sndr &&>(sndr).children).affine(),
                                           static_cast<Sndr &&>(sndr).data);
    }
};

template <>
struct impls_for<write_env_t> : write_env_impls {};

} // namespace detail

// Connects the sender with an environment that answers queries before the receiver's.
struct write_env_t : detail::data_adaptor<write_env_t> {};

inline constexpr write_env_t write_env{};

// Hides the receiver's stop token: the sender sees a token that can never be stopped.
struct unstoppable_t : sender_adaptor_closure<unstoppable_t> {
    template <class Sndr, std::enable_if_t<is_sender_v<Sndr>, int> = 0>
    constexpr auto operator()(Sndr &&sndr) const
        noexcept(noexcept(write_env(std::declval<Sndr>(), std::declval<prop<get_stop_token_t, never_stop_token>>()))) {
        return write_env(static_cast<Sndr &&>(sndr), prop{get_stop_token, never_stop_token{}});
    }
};

inline constexpr unstoppable_t unstoppable{};

} // namespace lexec

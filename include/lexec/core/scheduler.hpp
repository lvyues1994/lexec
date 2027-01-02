#pragma once

#include <lexec/core/completion_signatures.hpp>
#include <lexec/core/completion_tags.hpp>
#include <lexec/core/env.hpp>
#include <lexec/core/queries.hpp>
#include <lexec/core/sender.hpp>
#include <lexec/detail/meta.hpp>
#include <lexec/stop_token.hpp>

#include <type_traits>

namespace lexec {

namespace detail {

template <class Sch>
using schedule_member_t = decltype(std::declval<Sch>().schedule());

} // namespace detail

struct schedule_t {
    template <class Sch, class = detail::schedule_member_t<Sch>>
    constexpr auto operator()(Sch &&sch) const noexcept(noexcept(static_cast<Sch &&>(sch).schedule()))
        -> detail::schedule_member_t<Sch> {
        return static_cast<Sch &&>(sch).schedule();
    }
};

inline constexpr schedule_t schedule{};

template <class Sch>
using schedule_result_t = decltype(schedule(std::declval<Sch>()));

namespace detail {

template <class Sch>
using equality_probe_t = std::enable_if_t<std::is_convertible_v<decltype(std::declval<Sch const &>() ==
                                                                         std::declval<Sch const &>()),
                                                                bool> and
                                          std::is_convertible_v<decltype(std::declval<Sch const &>() !=
                                                                         std::declval<Sch const &>()),
                                                                bool>>;

template <class Sch, bool = is_detected_v<scheduler_concept_of_t, Sch> and is_detected_v<schedule_member_t, Sch>>
inline constexpr bool is_scheduler_impl_v = false;

template <class Sch>
inline constexpr bool is_scheduler_impl_v<Sch, true> =
    std::is_base_of_v<scheduler_t, typename Sch::scheduler_concept> and is_sender_v<schedule_result_t<Sch>> and
    is_detected_v<equality_probe_t, Sch> and std::is_copy_constructible_v<Sch>;

} // namespace detail

// Where the sender returned by schedule() completes is a semantic requirement only: an
// inline scheduler completes wherever it is started, which only the receiver knows.
template <class Sch>
inline constexpr bool is_scheduler_v = detail::is_scheduler_impl_v<detail::remove_cvref_t<Sch>>;

namespace detail {

// What a schedule operation that cannot fail completes with: stopped only when a stop can
// be requested, as run_loop's (LWG 4476). Without an environment that is unknown, so such
// a schedule sender is dependent.
template <class EnvList>
struct infallible_schedule_completions {};

template <class Env>
struct infallible_schedule_completions<type_list<Env>> {
    using type = std::conditional_t<is_unstoppable_token_v<stop_token_of_t<Env>>, completion_signatures<set_value_t()>,
                                    completion_signatures<set_value_t(), set_stopped_t()>>;
};

template <class... Env>
using infallible_schedule_completions_t = typename infallible_schedule_completions<type_list<Env...>>::type;

// Completes such an operation once it runs on its scheduler's execution resource.
template <class Rcvr>
void complete_schedule(Rcvr &rcvr) noexcept {
    if constexpr (not is_unstoppable_token_v<stop_token_of_t<env_of_t<Rcvr>>>) {
        if (lexec::get_stop_token(lexec::get_env(rcvr)).stop_requested()) {
            lexec::set_stopped(static_cast<Rcvr &&>(rcvr));
            return;
        }
    }
    lexec::set_value(static_cast<Rcvr &&>(rcvr));
}

template <class Sch, class Env>
using schedule_completions_in_t = completion_signatures_of_t<schedule_result_t<Sch>, Env>;

// infallible-scheduler<Sch, Env>: scheduling on Sch completes with nothing but a value,
// unless a stop can be requested in Env ([exec.sched]).
template <class Sigs, class Env>
inline constexpr bool is_infallible_schedule_completions_v =
    std::is_same_v<Sigs, completion_signatures<set_value_t()>> or
    (not is_unstoppable_token_v<stop_token_of_t<Env>> and
     (std::is_same_v<Sigs, completion_signatures<set_value_t(), set_stopped_t()>> or
      std::is_same_v<Sigs, completion_signatures<set_stopped_t(), set_value_t()>>));

template <class Sch, class Env>
inline constexpr bool is_infallible_scheduler_v =
    is_scheduler_v<Sch> and
    is_infallible_schedule_completions_v<detected_or_t<void, schedule_completions_in_t, Sch, Env>, Env>;

} // namespace detail

} // namespace lexec

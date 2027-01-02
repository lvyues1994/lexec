#pragma once

#include <lexec/algorithms/continues_on.hpp>
#include <lexec/algorithms/write_env.hpp>
#include <lexec/core/completion_signatures.hpp>
#include <lexec/core/completion_tags.hpp>
#include <lexec/core/domain.hpp>
#include <lexec/core/env.hpp>
#include <lexec/core/queries.hpp>
#include <lexec/core/scheduler.hpp>
#include <lexec/core/sender.hpp>
#include <lexec/detail/config.hpp>
#include <lexec/detail/meta.hpp>
#include <lexec/framework/basic_sender.hpp>
#include <lexec/framework/sender_adaptor_closure.hpp>

#include <type_traits>
#include <utility>

namespace lexec {

struct affine_t;

namespace detail {

// UNSTOPPABLE-SCHEDULER(sch): schedules with unstoppable(schedule(sch)) and is otherwise
// sch ([exec.affine]).
template <class Sch>
struct unstoppable_scheduler {
    using scheduler_concept = scheduler_t;

    constexpr auto schedule() const noexcept(noexcept(lexec::unstoppable(lexec::schedule(std::declval<Sch const &>()))))
        -> decltype(lexec::unstoppable(lexec::schedule(std::declval<Sch const &>()))) {
        return lexec::unstoppable(lexec::schedule(sch));
    }

    template <class Query, class... Args>
    constexpr auto query(Query query_tag, Args &&...args) const
        noexcept(noexcept(std::declval<Sch const &>().query(query_tag, static_cast<Args &&>(args)...)))
            -> decltype(std::declval<Sch const &>().query(query_tag, static_cast<Args &&>(args)...)) {
        return sch.query(query_tag, static_cast<Args &&>(args)...);
    }

    friend bool operator==(unstoppable_scheduler const &lhs, unstoppable_scheduler const &rhs) noexcept {
        return lhs.sch == rhs.sch;
    }
    friend bool operator!=(unstoppable_scheduler const &lhs, unstoppable_scheduler const &rhs) noexcept {
        return not(lhs.sch == rhs.sch);
    }

    Sch sch;
};

template <class Sch, class Env>
using schedule_completions_t = completion_signatures_of_t<schedule_result_t<Sch const &>, Env>;

template <class Sch, class Env>
using unstoppable_schedule_completions_t =
    completion_signatures_of_t<decltype(lexec::unstoppable(lexec::schedule(std::declval<Sch const &>()))), Env>;

// How affine returns to the receiver's start scheduler. It can only if scheduling there,
// with stop requests hidden, completes with nothing but a value: that is the schedule
// operation it uses (cplusplus/sender-receiver#385). One that cannot complete with
// stopped anyway is used as it is.
template <class Env, class = void>
struct affine_return {
    static constexpr bool possible = false;
};

template <class Env>
struct affine_return<Env, std::void_t<env_start_scheduler_t<Env>>> {
    using scheduler = env_start_scheduler_t<Env>;

    static constexpr bool possible =
        std::is_same_v<detected_or_t<void, unstoppable_schedule_completions_t, scheduler, Env>,
                       completion_signatures<set_value_t()>>;
    static constexpr bool needs_unstoppable = not std::is_same_v<detected_or_t<void, schedule_completions_t, scheduler, Env>,
                                                                 completion_signatures<set_value_t()>>;
};

template <class Child>
using affine_member_t = decltype(std::declval<Child>().affine());

// Runs child, then returns to the start scheduler.
template <class Child, class Env, std::enable_if_t<affine_return<Env>::possible, int> = 0>
constexpr auto return_to_start(Child &&child, Env const &env) {
    if constexpr (affine_return<Env>::needs_unstoppable) {
        using scheduler = typename affine_return<Env>::scheduler;
        return continues_on(static_cast<Child &&>(child), unstoppable_scheduler<scheduler>{get_start_scheduler(env)});
    } else {
        return continues_on(static_cast<Child &&>(child), get_start_scheduler(env));
    }
}

// A child that completes where it is started says so with an affine() member, and is
// used as that returns it; any other completes, then returns to the start scheduler.
template <class Child, class Env, std::enable_if_t<affine_return<Env>::possible, int> = 0>
constexpr auto lower_affine(Child &&child, [[maybe_unused]] Env const &env) {
    if constexpr (is_detected_v<affine_member_t, Child>) {
        return static_cast<Child &&>(child).affine();
    } else {
        return return_to_start(static_cast<Child &&>(child), env);
    }
}

// Where affine completes: on the start scheduler. A same-thread one moves nothing, so
// there affine completes wherever its child does, which these attributes do not tell.
template <class Env, class = void>
inline constexpr bool returns_to_start_v = false;

template <class Env>
inline constexpr bool returns_to_start_v<Env, std::void_t<env_start_scheduler_t<Env>>> =
    affine_return<Env>::possible and not same_thread_scheduler_v<env_start_scheduler_t<Env>>;

template <class Sigs>
inline constexpr bool stores_without_throwing_v =
    gather_signatures_t<set_value_t, Sigs, is_nothrow_decay_copyable_t, all_of_t>::value and
    gather_signatures_t<set_error_t, Sigs, is_nothrow_decay_copyable_t, all_of_t>::value;

// Errors reach the receiver on the start scheduler too, unless affine returns there through
// continues_on and storing the child's results for the return can throw: continues_on
// reports that failure where the child completed. A class, so that it is instantiated only
// for errors.
template <class Child, class Env, class = void>
struct errors_return : std::false_type {};

template <class Child, class Env>
struct errors_return<Child, Env, std::void_t<completion_signatures_of_t<Child, fwd_env_t<Env>>>>
    : std::bool_constant<is_detected_v<affine_member_t, Child> or not LEXEC_HAS_EXCEPTIONS or
                         stores_without_throwing_v<completion_signatures_of_t<Child, fwd_env_t<Env>>>> {};

template <class Child>
struct affine_attrs {
    fwd_env_t<env_of_t<Child const &>> attrs;

    template <class Tag, class Env>
    using answers = std::conjunction<
        std::bool_constant<is_one_of_v<Tag, set_value_t, set_error_t, set_stopped_t> and returns_to_start_v<Env>>,
        std::disjunction<std::negation<std::is_same<Tag, set_error_t>>, errors_return<Child, Env>>>;

    template <class Tag, class Env, std::enable_if_t<answers<Tag, Env>::value, int> = 0>
    constexpr auto query(get_completion_scheduler_t<Tag>, Env const &env) const noexcept {
        return get_start_scheduler(env);
    }

    template <class Tag, class Env, std::enable_if_t<answers<Tag, Env>::value, int> = 0>
    constexpr auto query(get_completion_domain_t<Tag>, Env const &env) const noexcept {
        return get_domain(env);
    }

    template <class Query, class... Args, std::enable_if_t<not is_completion_query_v<Query>, int> = 0>
    constexpr auto query(Query query_tag, Args &&...args) const
        noexcept(noexcept(attrs.query(query_tag, static_cast<Args &&>(args)...)))
            -> decltype(attrs.query(query_tag, static_cast<Args &&>(args)...)) {
        return attrs.query(query_tag, static_cast<Args &&>(args)...);
    }
};

// affine needs the receiver's start scheduler, so it is a dependent sender
// (cplusplus/sender-receiver#398) that exists only until it is lowered.
template <>
struct impls_for<affine_t> : lowered_impls {
    template <class Data, class Child>
    static constexpr auto get_attrs(Data const &, Child const &child) noexcept -> affine_attrs<Child> {
        return {detail::get_fwd_env(child)};
    }
};

template <class Sndr, class Rcvr, class Data, class Child>
inline constexpr bool can_connect_children_v<Sndr, Rcvr, basic_sender<affine_t, Data, Child>> = false;

} // namespace detail

// affine(sndr) completes on the receiver's start scheduler: where the operation is started.
struct affine_t : sender_adaptor_closure<affine_t> {
    template <class Sndr, std::enable_if_t<is_sender_v<Sndr>, int> = 0>
    constexpr auto operator()(Sndr &&sndr) const noexcept(std::is_nothrow_constructible_v<std::decay_t<Sndr>, Sndr>)
        -> detail::basic_sender<affine_t, detail::no_data, std::decay_t<Sndr>> {
        return {{}, {{static_cast<Sndr &&>(sndr)}}};
    }

    // The lowering takes set_value's tag, as every other lowering does
    // (cplusplus/sender-receiver#369).
    template <class Sndr, class Env>
    constexpr auto transform_sender(set_value_t, Sndr &&sndr, Env const &env) const
        -> decltype(detail::lower_affine(detail::get<0>(std::declval<Sndr>().children), env)) {
        return detail::lower_affine(detail::get<0>(static_cast<Sndr &&>(sndr).children), env);
    }
};

inline constexpr affine_t affine{};

} // namespace lexec

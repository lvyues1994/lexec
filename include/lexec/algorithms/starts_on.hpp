#pragma once

#include <lexec/algorithms/continues_on.hpp>
#include <lexec/algorithms/just.hpp>
#include <lexec/algorithms/let.hpp>
#include <lexec/core/completion_tags.hpp>
#include <lexec/core/queries.hpp>
#include <lexec/core/scheduler.hpp>
#include <lexec/core/sender.hpp>
#include <lexec/detail/meta.hpp>
#include <lexec/framework/basic_sender.hpp>
#include <lexec/framework/sender_adaptor_closure.hpp>

#include <memory>
#include <type_traits>
#include <utility>

namespace lexec {

struct starts_on_t;
struct on_t;

namespace detail {

// let_value's function for starts_on: returns, once, the sender to start.
template <class Sndr>
struct return_sender_fn {
    constexpr Sndr operator()() noexcept(std::is_nothrow_move_constructible_v<Sndr>) { return static_cast<Sndr &&>(sndr); }

    Sndr sndr;
};

template <class Sndr>
constexpr auto lower_starts_on(Sndr &&sndr) {
    using child = remove_cvref_t<child_of_t<Sndr, 0>>;
    return let_value(continues_on(just(), static_cast<Sndr &&>(sndr).data),
                     return_sender_fn<child>{detail::get<0>(static_cast<Sndr &&>(sndr).children)});
}

template <class Sndr>
using lowered_starts_on_t = decltype(lower_starts_on(std::declval<Sndr>()));

// A following on queries the child before starts_on has been lowered.
// Ask in the environment that let_value supplies, not the caller's: the
// child may return to its start scheduler or continue somewhere else.
template <class Sch, class Attrs>
struct starts_on_attrs {
    using value_scheduler = get_completion_scheduler_t<set_value_t>;

    template <class Env>
    using start_env = let_env_t<set_value_t, sched_attrs<Sch>, Env const &>;

    template <class Env>
    using child_env = let_second_env_t<start_env<Env>, Env const &>;

    sched_attrs<Sch> start;
    Attrs attrs;

    template <class Query, class Env, std::enable_if_t<std::is_same_v<Query, value_scheduler>, int> = 0>
    constexpr auto query(Query q, Env const &env) const noexcept
        -> completion_scheduler_result_t<set_value_t, Attrs, child_env<Env>> {
        auto const forwarded = detail::make_fwd_env(env);
        auto const local = detail::make_let_env<set_value_t>(start, forwarded);
        return q(attrs, child_env<Env>{env_ref<start_env<Env>>{std::addressof(local)}, forwarded});
    }

    template <class Query, class... Args,
              std::enable_if_t<not std::is_same_v<Query, value_scheduler> or sizeof...(Args) == 0, int> = 0>
    constexpr auto query(Query q, Args &&...args) const noexcept(noexcept(attrs.query(q, static_cast<Args &&>(args)...)))
        -> decltype(attrs.query(q, static_cast<Args &&>(args)...)) {
        return attrs.query(q, static_cast<Args &&>(args)...);
    }
};

// Completions do not depend on the environment the lowering happens in.
struct starts_on_impls : default_impls {
    template <class Self, class... Env>
    using completions = completion_signatures_of_t<lowered_starts_on_t<Self>, Env...>;

    template <class Sch, class Child>
    static constexpr auto get_attrs(Sch const &sch, Child const &child) noexcept
        -> starts_on_attrs<Sch, fwd_env_t<env_of_t<Child const &>>> {
        return {{sch}, detail::get_fwd_env(child)};
    }
};

template <class Sch, class Closure>
struct on_data {
    Sch sch;
    Closure closure;
};

template <>
struct impls_for<starts_on_t> : starts_on_impls {};

} // namespace detail

// Starts the sender on the scheduler's execution resource; the sender sees that
// scheduler as the current one.
struct starts_on_t {
    template <class Sch, class Sndr, std::enable_if_t<is_scheduler_v<Sch> and is_sender_v<Sndr>, int> = 0>
    constexpr auto operator()(Sch &&sch, Sndr &&sndr) const
        -> detail::basic_sender<starts_on_t, std::decay_t<Sch>, std::decay_t<Sndr>> {
        return {static_cast<Sch &&>(sch), {{static_cast<Sndr &&>(sndr)}}};
    }

    template <class Sndr, class Env>
    constexpr auto transform_sender(set_value_t, Sndr &&sndr, Env const &) const -> detail::lowered_starts_on_t<Sndr> {
        return detail::lower_starts_on(static_cast<Sndr &&>(sndr));
    }
};

inline constexpr starts_on_t starts_on{};

namespace detail {

template <class Sndr, class Env>
constexpr bool can_lower_on() noexcept {
    if constexpr (is_scheduler_v<data_of_t<Sndr>>) {
        return std::is_invocable_v<get_start_scheduler_t, Env const &>;
    } else {
        return std::is_invocable_v<get_completion_scheduler_t<set_value_t>, env_of_t<child_of_t<Sndr, 0>>, Env const &>;
    }
}

template <class Sndr, class Env, std::enable_if_t<can_lower_on<Sndr, Env>(), int> = 0>
constexpr auto lower_on(Sndr &&sndr, Env const &env) {
    auto &&child = detail::get<0>(static_cast<Sndr &&>(sndr).children);
    using child_ref = decltype(child);
    if constexpr (is_scheduler_v<data_of_t<Sndr>>) {
        auto orig = get_start_scheduler(env);
        return continues_on(starts_on(static_cast<Sndr &&>(sndr).data, static_cast<child_ref>(child)), std::move(orig));
    } else {
        auto &&data = static_cast<Sndr &&>(sndr).data;
        using data_ref = decltype(data);
        auto const orig = get_completion_scheduler<set_value_t>(lexec::get_env(child), env);
        return continues_on(static_cast<data_ref>(data).closure(continues_on(static_cast<child_ref>(child), data.sch)),
                            orig);
    }
}

// Only use fixed channel information here. Computing a child's signatures
// (e.g. let_value's) can instantiate connect without the receiver's queries.
template <class Info>
inline constexpr bool on_may_send_value_v = true;

template <class... Tags>
inline constexpr bool on_may_send_value_v<inline_attrs<Tags...>> = is_one_of_v<set_value_t, Tags...>;

template <class... Sigs>
inline constexpr bool on_may_send_value_v<completion_signatures<Sigs...>> =
    count_signatures_v<set_value_t, completion_signatures<Sigs...>> != 0;

// An enclosing closure asks before lowering its child. The two-argument on
// completes back at its start, not where its own child completed.
template <class Attrs>
struct round_trip_attrs {
    using value_scheduler = get_completion_scheduler_t<set_value_t>;

    Attrs attrs;

    template <class Env>
    constexpr auto query(value_scheduler, Env const &env) const noexcept -> decltype(get_start_scheduler(env)) {
        return get_start_scheduler(env);
    }

    template <class Query, class... Args, std::enable_if_t<not std::is_same_v<Query, value_scheduler>, int> = 0>
    constexpr auto query(Query q, Args &&...args) const noexcept(noexcept(attrs.query(q, static_cast<Args &&>(args)...)))
        -> decltype(attrs.query(q, static_cast<Args &&>(args)...)) {
        return attrs.query(q, static_cast<Args &&>(args)...);
    }
};

template <>
struct impls_for<on_t> : lowered_impls {
    template <class Data, class Child>
    static constexpr auto get_attrs(Data const &, Child const &child) noexcept {
        using attrs = env_of_t<Child const &>;
        using info = detected_or_t<remove_cvref_t<attrs>, completions_typedef_t, Child>;
        if constexpr (is_scheduler_v<Data> and on_may_send_value_v<info>) {
            return round_trip_attrs<fwd_env_t<attrs>>{detail::get_fwd_env(child)};
        } else {
            return detail::get_fwd_env(child);
        }
    }
};

// Without a return scheduler the default transformation is unavailable.
// The unlowered sender has no operation of its own.
template <class Sndr, class Rcvr, class Data, class Child>
inline constexpr bool can_connect_children_v<Sndr, Rcvr, basic_sender<on_t, Data, Child>> = false;

} // namespace detail

// on(sch, sndr) runs the sender on the scheduler and completes back where it was
// started; on(sndr, sch, closure) runs the closure's work on the scheduler and
// completes back where the sender completed.
struct on_t {
    template <class Sch, class Sndr, std::enable_if_t<is_scheduler_v<Sch> and is_sender_v<Sndr>, int> = 0>
    constexpr auto operator()(Sch &&sch, Sndr &&sndr) const
        -> detail::basic_sender<on_t, std::decay_t<Sch>, std::decay_t<Sndr>> {
        return {static_cast<Sch &&>(sch), {{static_cast<Sndr &&>(sndr)}}};
    }

    template <class Sndr, class Sch, class Closure,
              std::enable_if_t<is_sender_v<Sndr> and is_scheduler_v<Sch> and detail::is_sender_adaptor_closure_v<Closure>,
                               int> = 0>
    constexpr auto operator()(Sndr &&sndr, Sch &&sch, Closure &&closure) const
        -> detail::basic_sender<on_t, detail::on_data<std::decay_t<Sch>, std::decay_t<Closure>>, std::decay_t<Sndr>> {
        return {{static_cast<Sch &&>(sch), static_cast<Closure &&>(closure)}, {{static_cast<Sndr &&>(sndr)}}};
    }

    template <class Sch, class Closure,
              std::enable_if_t<is_scheduler_v<Sch> and detail::is_sender_adaptor_closure_v<Closure>, int> = 0>
    constexpr auto operator()(Sch &&sch, Closure &&closure) const
        -> detail::partial_closure<on_t, std::decay_t<Sch>, std::decay_t<Closure>> {
        return detail::make_partial_closure<on_t>(static_cast<Sch &&>(sch), static_cast<Closure &&>(closure));
    }

    template <class Sndr, class Env>
    constexpr auto transform_sender(set_value_t, Sndr &&sndr, Env const &env) const
        -> decltype(detail::lower_on(std::declval<Sndr>(), env)) {
        return detail::lower_on(static_cast<Sndr &&>(sndr), env);
    }
};

inline constexpr on_t on{};

} // namespace lexec

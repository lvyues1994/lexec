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

// starts_on(sch, child) runs as let_value(continues_on(just(), sch), f), where f returns
// the child when the schedule completes with a value (see lower_starts_on).
template <class Sch>
using starts_on_schedule_t = decltype(continues_on(just(), std::declval<Sch>()));

// The environment let_value connects the child with, for a receiver environment Env,
// whose category it keeps.
template <class Sch, class Env>
using starts_on_child_env_t = let_second_env_t<let_env_t<set_value_t, env_of_t<starts_on_schedule_t<Sch>>, Env>, Env>;

// Where starts_on's completions with some tag come from: the child's completions, in the
// environment it is started in, and the schedule's, in the forwarded environment. Tag is
// the tag the source is asked about.
struct from_starts_on_child {};
struct from_starts_on_schedule {};

template <class From, class Tag>
struct starts_on_source {};

// let_value itself completes with an error where the schedule completed with a value
// when moving or connecting the child can throw.
template <class Tag, class Sch, class Child, class Env>
struct starts_on_bind_may_throw : std::false_type {};

template <class Sch, class Child, class Env>
struct starts_on_bind_may_throw<set_error_t, Sch, Child, Env>
    : std::bool_constant<not is_nothrow_let_bind<return_sender_fn<Child>, starts_on_child_env_t<Sch, Env>>()> {};

template <class Tag, class Sch, class Child, class Env>
using starts_on_sources_t = concat_t<
    type_list<>,
    std::conditional_t<count_signatures_v<Tag, completion_signatures_of_t<starts_on_schedule_t<Sch>, fwd_env_t<Env>>> != 0,
                       type_list<starts_on_source<from_starts_on_schedule, Tag>>, type_list<>>,
    std::conditional_t<starts_on_bind_may_throw<Tag, Sch, Child, Env>::value,
                       type_list<starts_on_source<from_starts_on_schedule, set_value_t>>, type_list<>>,
    std::conditional_t<count_signatures_v<Tag, completion_signatures_of_t<Child, starts_on_child_env_t<Sch, Env>>> != 0,
                       type_list<starts_on_source<from_starts_on_child, Tag>>, type_list<>>>;

// A following on asks before starts_on is lowered. Each completion query is answered by
// the completions' sources, asked in the environments their operations see, so that the
// completion scheduler and domain agree. Only queries about error and stopped completions
// compute completion signatures: a child may need queries of a receiver that the value
// completion scheduler is asked without.
template <class Sch, class Child>
struct starts_on_attrs {
    using child_attrs = fwd_env_t<env_of_t<Child const &>>;
    using schedule_attrs = env_of_t<starts_on_schedule_t<Sch>>;

    Sch sch;
    child_attrs attrs;

    template <class Env>
    using child_env = starts_on_child_env_t<Sch, Env>;

    template <class Source, class Env>
    struct source_of;

    template <class Tag, class Env>
    struct source_of<starts_on_source<from_starts_on_child, Tag>, Env> {
        using attrs = child_attrs;
        using env = child_env<Env>;
        using tag = Tag;
    };

    template <class Tag, class Env>
    struct source_of<starts_on_source<from_starts_on_schedule, Tag>, Env> {
        using attrs = schedule_attrs;
        using env = fwd_env_t<Env>;
        using tag = Tag;
    };

    template <class Source, class Env>
    using source_domain_t = typename completion_domain_or_unknown<typename source_of<Source, Env>::attrs,
                                                                  typename source_of<Source, Env>::tag,
                                                                  typename source_of<Source, Env>::env>::type;

    // A channel without completions has no domain.
    template <class Sources, class Env>
    struct sources_domain {};

    template <class Source, class... Sources, class Env>
    struct sources_domain<type_list<Source, Sources...>, Env> {
        using type = known_domain_t<common_domain_t<source_domain_t<Source, Env>, source_domain_t<Sources, Env>...>>;
    };

    // A channel completes where its sources do only when there is one: two can name the
    // same type of scheduler and still complete on different ones.
    template <class Sources>
    struct single_source {};

    template <class Source>
    struct single_source<type_list<Source>> {
        using type = Source;
    };

    template <class Tag, class Env>
    using single_source_t = typename single_source<starts_on_sources_t<Tag, Sch, Child, Env const &>>::type;

    template <class Tag, class Env>
    using source_scheduler_t =
        completion_scheduler_result_t<typename source_of<single_source_t<Tag, Env>, Env const &>::tag,
                                      typename source_of<single_source_t<Tag, Env>, Env const &>::attrs,
                                      typename source_of<single_source_t<Tag, Env>, Env const &>::env>;

    template <class Tag, class Env>
    using channel_domain_t = typename sources_domain<starts_on_sources_t<Tag, Sch, Child, Env>, Env>::type;

    template <class Tag>
    using is_error_or_stopped = std::bool_constant<is_one_of_v<Tag, set_error_t, set_stopped_t>>;

    // Class templates, so that std::conjunction instantiates them only when needed.
    template <class Env>
    struct child_has_value_scheduler
        : std::bool_constant<std::is_invocable_v<get_completion_scheduler_t<set_value_t>, child_attrs const &,
                                                 child_env<Env const &> const &>> {};

    template <class Env>
    struct child_has_value_domain
        : std::bool_constant<std::is_invocable_v<get_completion_domain_t<set_value_t>, child_attrs const &, child_env<Env>>> {
    };

    template <class Tag, class Env>
    struct channel_has_scheduler : std::bool_constant<is_detected_v<source_scheduler_t, Tag, Env>> {};

    template <class Tag, class Env>
    struct channel_has_domain : std::bool_constant<is_detected_v<channel_domain_t, Tag, Env>> {};

    // Calls fn with the attributes and the environment of the source.
    template <class Tag, class Env, class Fn>
    constexpr auto with_source(starts_on_source<from_starts_on_child, Tag>, Env const &env, Fn fn) const noexcept {
        auto const schedule_sndr = continues_on(just(), sch);
        auto const forwarded = detail::make_fwd_env(env);
        using let_env = let_env_t<set_value_t, schedule_attrs, Env const &>;
        let_env const local = detail::make_let_env<set_value_t>(lexec::get_env(schedule_sndr), forwarded);
        return fn(attrs, child_env<Env const &>{env_ref<let_env>{std::addressof(local)}, forwarded});
    }

    template <class Tag, class Env, class Fn>
    constexpr auto with_source(starts_on_source<from_starts_on_schedule, Tag>, Env const &env, Fn fn) const noexcept {
        auto const schedule_sndr = continues_on(just(), sch);
        return fn(lexec::get_env(schedule_sndr), detail::make_fwd_env(env));
    }

    template <class Tag, class Env,
              std::enable_if_t<std::conjunction_v<std::is_same<Tag, set_value_t>, child_has_value_scheduler<Env>>, int> = 0>
    constexpr auto query(get_completion_scheduler_t<Tag> q, Env const &env) const noexcept
        -> completion_scheduler_result_t<set_value_t, child_attrs, child_env<Env const &>> {
        return with_source(starts_on_source<from_starts_on_child, set_value_t>{}, env,
                           [q](auto const &source_attrs, auto const &source_env) noexcept {
                               return q(source_attrs, source_env);
                           });
    }

    template <class Tag, class Env,
              std::enable_if_t<std::conjunction_v<std::is_same<Tag, set_value_t>, child_has_value_domain<Env>>, int> = 0>
    constexpr auto query(get_completion_domain_t<Tag>, Env &&) const noexcept
        -> remove_cvref_t<std::invoke_result_t<get_completion_domain_t<set_value_t>, child_attrs const &, child_env<Env>>> {
        return {};
    }

    template <class Tag, class Env,
              std::enable_if_t<std::conjunction_v<is_error_or_stopped<Tag>, channel_has_scheduler<Tag, Env>>, int> = 0>
    constexpr auto query(get_completion_scheduler_t<Tag>, Env const &env) const noexcept -> source_scheduler_t<Tag, Env> {
        using source = single_source_t<Tag, Env>;
        using source_tag = typename source_of<source, Env const &>::tag;
        return with_source(source{}, env, [](auto const &source_attrs, auto const &source_env) noexcept {
            return get_completion_scheduler<source_tag>(source_attrs, source_env);
        });
    }

    template <class Tag, class Env,
              std::enable_if_t<std::conjunction_v<is_error_or_stopped<Tag>, channel_has_domain<Tag, Env>>, int> = 0>
    constexpr auto query(get_completion_domain_t<Tag>, Env &&) const noexcept -> channel_domain_t<Tag, Env> {
        return {};
    }

    // Without an environment, the child's answers about its value completions hold in any.
    template <class Query, std::enable_if_t<is_one_of_v<Query, get_completion_scheduler_t<set_value_t>,
                                                        get_completion_domain_t<set_value_t>>,
                                            int> = 0>
    constexpr auto query(Query q) const noexcept -> decltype(attrs.query(q)) {
        return attrs.query(q);
    }

    template <class Query, class... Args, std::enable_if_t<not is_completion_query_v<Query>, int> = 0>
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
    static constexpr auto get_attrs(Sch const &sch, Child const &child) noexcept -> starts_on_attrs<Sch, Child> {
        return {sch, detail::get_fwd_env(child)};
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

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

// let and write_env join an environment in front of their receiver's and return the
// result by value, so a starts_on connected with either connects its child with a copy.
template <class Env>
inline constexpr bool is_joined_by_value_v = false;

template <class Target, class... Envs>
inline constexpr bool is_joined_by_value_v<env<env_ref<Target>, Envs...>> = true;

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

    // A query's environment is borrowed, and so is the child's environment built from it,
    // while the child is connected with an owned copy when the receiver's environment is
    // returned by value. A child that says where it completes only in that one is asked in
    // a copy, when copying cannot throw. Either says where the same child completes. An
    // environment let or write_env joined is asked in a copy directly: a nested starts_on
    // is asked in one, and trying both at every level would double the work at each.
    template <class Tag, class Cat>
    struct child_answers_in : std::bool_constant<std::is_invocable_v<get_completion_scheduler_t<Tag>, child_attrs const &,
                                                                     child_env<Cat> const &>> {};

    template <class Tag, class Env>
    using child_query_env_t =
        std::conditional_t<std::conjunction_v<std::is_nothrow_copy_constructible<Env>,
                                              std::is_nothrow_move_constructible<Env>,
                                              std::disjunction<std::bool_constant<is_joined_by_value_v<Env>>,
                                                               std::negation<child_answers_in<Tag, Env const &>>>>,
                           Env, Env const &>;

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

    // The category a source is asked in: see child_query_env_t.
    template <class Source, class Env>
    struct source_category {
        using type = Env const &;
    };

    template <class Tag, class Env>
    struct source_category<starts_on_source<from_starts_on_child, Tag>, Env> {
        using type = child_query_env_t<Tag, Env>;
    };

    template <class Tag, class Env>
    using single_source_category_t = typename source_category<single_source_t<Tag, Env>, Env>::type;

    template <class Tag, class Env>
    using single_source_of = source_of<single_source_t<Tag, Env>, single_source_category_t<Tag, Env>>;

    template <class Tag, class Env>
    using source_scheduler_t =
        completion_scheduler_result_t<typename single_source_of<Tag, Env>::tag, typename single_source_of<Tag, Env>::attrs,
                                      typename single_source_of<Tag, Env>::env>;

    template <class Tag, class Env>
    using channel_domain_t = typename sources_domain<starts_on_sources_t<Tag, Sch, Child, Env>, Env>::type;

    template <class Tag>
    using is_error_or_stopped = std::bool_constant<is_one_of_v<Tag, set_error_t, set_stopped_t>>;

    // Class templates, so that std::conjunction instantiates them only when needed.
    template <class Env>
    struct child_has_value_scheduler : child_answers_in<set_value_t, child_query_env_t<set_value_t, Env>> {};

    template <class Env>
    struct child_has_value_domain
        : std::bool_constant<std::is_invocable_v<get_completion_domain_t<set_value_t>, child_attrs const &, child_env<Env>>> {
    };

    template <class Tag, class Env>
    struct channel_has_scheduler : std::bool_constant<is_detected_v<source_scheduler_t, Tag, Env>> {};

    template <class Tag, class Env>
    struct channel_has_domain : std::bool_constant<is_detected_v<channel_domain_t, Tag, Env>> {};

    // Calls fn with the attributes and the environment of the source, asked in category Cat.
    template <class Cat, class Tag, class Env, class Fn>
    constexpr auto with_source(starts_on_source<from_starts_on_child, Tag>, Env const &env, Fn fn) const noexcept {
        auto const schedule_sndr = continues_on(just(), sch);
        auto const forwarded = fwd_env_t<Cat>{env};
        using let_env = let_env_t<set_value_t, schedule_attrs, Cat>;
        let_env const local = detail::make_let_env<set_value_t>(lexec::get_env(schedule_sndr), forwarded);
        return fn(attrs, child_env<Cat>{env_ref<let_env>{std::addressof(local)},
                                        detail::make_let_forwarded_env<let_env, Env, Cat>(env)});
    }

    template <class Cat, class Tag, class Env, class Fn>
    constexpr auto with_source(starts_on_source<from_starts_on_schedule, Tag>, Env const &env, Fn fn) const noexcept {
        auto const schedule_sndr = continues_on(just(), sch);
        return fn(lexec::get_env(schedule_sndr), detail::make_fwd_env(env));
    }

    template <class Tag, class Env,
              std::enable_if_t<std::conjunction_v<std::is_same<Tag, set_value_t>, child_has_value_scheduler<Env>>, int> = 0>
    constexpr auto query(get_completion_scheduler_t<Tag> q, Env const &env) const noexcept
        -> completion_scheduler_result_t<set_value_t, child_attrs, child_env<child_query_env_t<set_value_t, Env>>> {
        return with_source<child_query_env_t<set_value_t, Env>>(
            starts_on_source<from_starts_on_child, set_value_t>{}, env,
            [q](auto const &source_attrs, auto const &source_env) noexcept { return q(source_attrs, source_env); });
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
        using source_tag = typename single_source_of<Tag, Env>::tag;
        return with_source<single_source_category_t<Tag, Env>>(
            source{}, env, [](auto const &source_attrs, auto const &source_env) noexcept {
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

    // starts_on's work is to start its child on sch, so it is customized in sch's domain
    // (cplusplus/sender-receiver#380).
    template <class Tag, class... Env, std::enable_if_t<std::is_void_v<Tag>, int> = 0>
    constexpr auto query(get_completion_domain_t<Tag>, Env &&...env) const noexcept
        -> decltype(get_completion_domain<set_value_t>(sch, static_cast<Env &&>(env)...)) {
        return {};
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
        noexcept(std::is_nothrow_constructible_v<std::decay_t<Sch>, Sch> and
                 std::is_nothrow_constructible_v<std::decay_t<Sndr>, Sndr>)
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

// The scheduler on(sndr, sch, closure) returns to: the one its child completes on.
template <class Child, class Env>
using on_return_scheduler_t = completion_scheduler_result_t<set_value_t, env_of_t<Child>, Env>;

// Lowers on from its data and child, so that it can also be lowered with a stand-in for
// the child. Where the lowering is not valid, neither overload is viable, so that asking
// whether it is does not fail.
template <class Sch, class Child, class Env, std::enable_if_t<is_scheduler_v<remove_cvref_t<Sch>>, int> = 0>
constexpr auto lower_on(Sch &&sch, Child &&child, Env const &env) noexcept(
    noexcept(continues_on(starts_on(static_cast<Sch &&>(sch), static_cast<Child &&>(child)), get_start_scheduler(env))))
    -> decltype(continues_on(starts_on(static_cast<Sch &&>(sch), static_cast<Child &&>(child)), get_start_scheduler(env))) {
    return continues_on(starts_on(static_cast<Sch &&>(sch), static_cast<Child &&>(child)), get_start_scheduler(env));
}

template <class Data, class Child, class Env, std::enable_if_t<not is_scheduler_v<remove_cvref_t<Data>>, int> = 0>
constexpr auto lower_on(Data &&data, Child &&child, Env const &env) noexcept(
    noexcept(continues_on(static_cast<Data &&>(data).closure(continues_on(static_cast<Child &&>(child), data.sch)),
                          std::declval<on_return_scheduler_t<Child, Env> const &>())))
    -> decltype(continues_on(static_cast<Data &&>(data).closure(continues_on(static_cast<Child &&>(child), data.sch)),
                             std::declval<on_return_scheduler_t<Child, Env> const &>())) {
    // Asked before the child moves.
    auto const orig = get_completion_scheduler<set_value_t>(lexec::get_env(child), env);
    return continues_on(static_cast<Data &&>(data).closure(continues_on(static_cast<Child &&>(child), data.sch)), orig);
}

// Copies and moves as Child does, as far as whether it can be copied and whether copying
// or moving can throw.
template <class Child, bool = std::is_copy_constructible_v<Child>>
struct copies_like {
    copies_like() = default;
    constexpr copies_like(copies_like const &) noexcept(std::is_nothrow_copy_constructible_v<Child>) {}
    constexpr copies_like(copies_like &&) noexcept(std::is_nothrow_move_constructible_v<Child>) {}
    copies_like &operator=(copies_like const &) = delete;
    copies_like &operator=(copies_like &&) = delete;
};

template <class Child>
struct copies_like<Child, false> {
    copies_like() = default;
    copies_like(copies_like const &) = delete;
    constexpr copies_like(copies_like &&) noexcept(std::is_nothrow_move_constructible_v<Child>) {}
    copies_like &operator=(copies_like const &) = delete;
    copies_like &operator=(copies_like &&) = delete;
};

// Stands in for on's child when on is lowered to answer a query about its completions:
// it has the child's completions, attributes and exception specifications, and copies
// as the child does, without a copy of the child. It is never connected.
template <class Child>
struct on_child_proxy : copies_like<Child> {
    using sender_concept = sender_t;

    constexpr explicit on_child_proxy(Child const &child_) noexcept : child(std::addressof(child_)) {}

    template <class Self, class... Env>
    static auto get_completion_signatures()
        -> completion_signatures_of_t<std::conditional_t<std::is_lvalue_reference_v<Self>, Child const &, Child>, Env...>;

    template <class Rcvr>
    auto connect(Rcvr rcvr) && noexcept(noexcept(lexec::connect(std::declval<Child>(), std::declval<Rcvr>())))
        -> connect_result_t<Child, Rcvr>;

    // A loop closure connects its child again as an lvalue for each iteration.
    template <class Rcvr>
    auto connect(Rcvr rcvr) const & noexcept(noexcept(lexec::connect(std::declval<Child const &>(), std::declval<Rcvr>())))
        -> connect_result_t<Child const &, Rcvr>;

    constexpr env_of_t<Child const &> get_env() const noexcept { return lexec::get_env(*child); }

    Child const *child;
};

// on is lowered before it is connected, so what it reports about its completions is what
// the sender it is lowered to would report in the same environment (as in stdexec). Its
// other queries are its child's. A return to a scheduler that is not a same-thread one
// answers for itself, as continues_on's does: the closure form then does not call its
// closure, which can be move-only or callable only as an rvalue.
template <class Data, class Child>
struct on_attrs {
    using child_attrs = fwd_env_t<env_of_t<Child const &>>;

    Data const *data;
    Child const *child;
    child_attrs attrs;

    template <class Env>
    using lowered_t = decltype(detail::lower_on(std::declval<Data const &>(), std::declval<on_child_proxy<Child>>(),
                                                std::declval<Env const &>()));

    template <class Env>
    using lowered_attrs_t = env_of_t<lowered_t<Env>>;

    // The scheduler the closure form returns to.
    template <class Env>
    using return_scheduler_t = completion_scheduler_result_t<set_value_t, child_attrs, Env const &>;

    template <class Query, class Env, class = void>
    struct return_answers : std::false_type {};

    template <class Query, class Env>
    struct return_answers<Query, Env, std::void_t<return_scheduler_t<Env>>>
        : std::bool_constant<not same_thread_scheduler_v<return_scheduler_t<Env>> and
                             has_try_query_v<sched_attrs<return_scheduler_t<Env>>, Query, Env const &>> {};

    // Only the closure form returns to where its child completed.
    template <class Query, class Env>
    struct answered_by_return : std::conditional_t<is_scheduler_v<Data>, std::false_type, return_answers<Query, Env>> {};

    template <class Query, class Env, class = void>
    struct lowering_answers : std::false_type {};

    template <class Query, class Env>
    struct lowering_answers<Query, Env, std::void_t<lowered_attrs_t<Env>>>
        : std::bool_constant<has_try_query_v<lowered_attrs_t<Env>, Query, Env const &>> {};

    // Lowering the closure form here calls the closure through a const reference, which can
    // copy what the closure holds. A completion scheduler is found that way only when it
    // cannot throw, as the query cannot; domains are only computed. The scheduler form
    // copies nothing but schedulers, which do not throw, and the stand-in's pointer.
    template <class Env>
    struct lowers_nothrow
        : std::bool_constant<noexcept(detail::lower_on(std::declval<Data const &>(), std::declval<on_child_proxy<Child>>(),
                                                       std::declval<Env const &>()))> {};

    template <class Query, class Env>
    struct answered_by_lowering
        : std::conjunction<lowering_answers<Query, Env>,
                           std::disjunction<std::bool_constant<is_scheduler_v<Data> or is_completion_domain_query_v<Query>>,
                                            lowers_nothrow<Env>>> {};

    template <class Query, class Env>
    using answers =
        std::conjunction<std::bool_constant<is_completion_query_v<Query> and
                                            not(is_scheduler_v<Data> and std::is_same_v<Query, get_completion_domain_t<void>>)>,
                         std::disjunction<answered_by_return<Query, Env>, answered_by_lowering<Query, Env>>>;

    // on(sch, sndr) is customized where its work is done, on sch (cplusplus/sender-receiver#355).
    template <class Tag, class... Env, bool Transfers = is_scheduler_v<Data>,
              std::enable_if_t<std::is_void_v<Tag> and Transfers, int> = 0>
    constexpr auto query(get_completion_domain_t<Tag>, Env &&...env) const noexcept
        -> decltype(get_completion_domain<set_value_t>(*data, static_cast<Env &&>(env)...)) {
        return {};
    }

    // Domains are only computed, so nothing is lowered to answer for them.
    template <class Query, class Env, std::enable_if_t<answers<Query, Env>::value, int> = 0>
    constexpr auto query(Query, Env const &env) const noexcept {
        if constexpr (answered_by_return<Query, Env>::value) {
            using return_attrs = sched_attrs<return_scheduler_t<Env>>;
            if constexpr (is_completion_domain_query_v<Query>) {
                return try_query_result_t<Query, return_attrs, Env const &>{};
            } else {
                return try_query<Query>(return_attrs{get_completion_scheduler<set_value_t>(attrs, env)}, env);
            }
        } else if constexpr (is_completion_domain_query_v<Query>) {
            return try_query_result_t<Query, lowered_attrs_t<Env>, Env const &>{};
        } else {
            auto const lowered = detail::lower_on(*data, on_child_proxy<Child>{*child}, env);
            return try_query<Query>(lexec::get_env(lowered), env);
        }
    }

    template <class Query, class... Args, std::enable_if_t<not is_completion_query_v<Query>, int> = 0>
    constexpr auto query(Query q, Args &&...args) const noexcept(noexcept(attrs.query(q, static_cast<Args &&>(args)...)))
        -> decltype(attrs.query(q, static_cast<Args &&>(args)...)) {
        return attrs.query(q, static_cast<Args &&>(args)...);
    }
};

template <>
struct impls_for<on_t> : lowered_impls {
    template <class Data, class Child>
    static constexpr auto get_attrs(Data const &data, Child const &child) noexcept -> on_attrs<Data, Child> {
        return {std::addressof(data), std::addressof(child), detail::get_fwd_env(child)};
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
        noexcept(std::is_nothrow_constructible_v<std::decay_t<Sch>, Sch> and
                 std::is_nothrow_constructible_v<std::decay_t<Sndr>, Sndr>)
            -> detail::basic_sender<on_t, std::decay_t<Sch>, std::decay_t<Sndr>> {
        return {static_cast<Sch &&>(sch), {{static_cast<Sndr &&>(sndr)}}};
    }

    template <class Sndr, class Sch, class Closure,
              std::enable_if_t<is_sender_v<Sndr> and is_scheduler_v<Sch> and detail::is_sender_adaptor_closure_v<Closure>,
                               int> = 0>
    constexpr auto operator()(Sndr &&sndr, Sch &&sch, Closure &&closure) const
        noexcept(std::is_nothrow_constructible_v<std::decay_t<Sch>, Sch> and
                 std::is_nothrow_constructible_v<std::decay_t<Closure>, Closure> and
                 std::is_nothrow_constructible_v<std::decay_t<Sndr>, Sndr>)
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
        -> decltype(detail::lower_on(std::declval<Sndr>().data, detail::get<0>(std::declval<Sndr>().children), env)) {
        return detail::lower_on(static_cast<Sndr &&>(sndr).data, detail::get<0>(static_cast<Sndr &&>(sndr).children),
                                env);
    }
};

inline constexpr on_t on{};

} // namespace lexec

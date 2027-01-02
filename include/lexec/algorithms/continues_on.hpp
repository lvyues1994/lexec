#pragma once

#include <lexec/core/completion_signatures.hpp>
#include <lexec/core/completion_tags.hpp>
#include <lexec/core/domain.hpp>
#include <lexec/core/env.hpp>
#include <lexec/core/operation_state.hpp>
#include <lexec/core/queries.hpp>
#include <lexec/core/receiver.hpp>
#include <lexec/core/scheduler.hpp>
#include <lexec/core/sender.hpp>
#include <lexec/detail/config.hpp>
#include <lexec/detail/manual_variant.hpp>
#include <lexec/detail/meta.hpp>
#include <lexec/detail/tuple.hpp>
#include <lexec/framework/basic_sender.hpp>
#include <lexec/framework/sender_adaptor_closure.hpp>

#include <exception>
#include <type_traits>

namespace lexec {

struct continues_on_t;
struct schedule_from_t;
struct inline_scheduler;
struct trampoline_scheduler;

namespace detail {

template <class Sch>
struct unstoppable_scheduler;

template <class Sch>
inline constexpr bool same_thread_scheduler_v = is_one_of_v<Sch, inline_scheduler, trampoline_scheduler>;

// Hiding the stop token from a schedule operation does not move it off the thread.
template <class Sch>
inline constexpr bool same_thread_scheduler_v<unstoppable_scheduler<Sch>> = same_thread_scheduler_v<Sch>;

// SCHED-ATTRS: attributes of a sender that completes on Sch. The completion scheduler
// is answered with or without the receiver's environment, so that joined behind these
// attributes, a predecessor's answer for that environment cannot take precedence.
template <class Sch>
struct sched_attrs {
    template <class Tag, class... Env, std::enable_if_t<is_one_of_v<Tag, set_value_t, set_stopped_t>, int> = 0>
    constexpr Sch query(get_completion_scheduler_t<Tag>, Env const &...) const noexcept {
        return sch;
    }

    template <class Tag, class... Env,
              std::enable_if_t<is_one_of_v<Tag, void, set_value_t, set_stopped_t> and
                                   std::is_invocable_v<get_completion_domain_t<set_value_t>, Sch const &, Env const &...>,
                               int> = 0>
    constexpr auto query(get_completion_domain_t<Tag>, Env const &...env) const noexcept {
        return get_completion_domain<set_value_t>(sch, env...);
    }

    Sch sch;
};

// After a same-thread destination, the schedule runs inline where the predecessor
// completed, so continues_on completes where its predecessor did. Its value completions
// come from the predecessor's, whose answers about them are passed on. An error or
// stopped completion comes from the predecessor completing that way, from the schedule,
// which is started after any of the predecessor's completions, completing that way, or,
// for an error, from storing the predecessor's values. As for starts_on, such a channel
// names a completion scheduler only when one of the predecessor's channels leads to it,
// and its domain is the common one of all that do. Only those queries, and the one for
// where it does its work when the predecessor names no value domain, compute completion
// signatures.
template <class Sch, class Child>
struct same_thread_attrs {
    using pred_attrs = fwd_env_t<env_of_t<Child const &>>;

    pred_attrs attrs;

    template <class Tag>
    using is_error_or_stopped = std::bool_constant<is_one_of_v<Tag, set_error_t, set_stopped_t>>;

    // The predecessor's completion tags that lead to a completion with Tag.
    template <class Tag, class Env>
    struct sources {
        using pred_completions = completion_signatures_of_t<Child, fwd_env_t<Env>>;
        static constexpr bool schedule_completes_so =
            count_signatures_v<Tag, completion_signatures_of_t<schedule_result_t<Sch &>, fwd_env_elsewhere<Env>>> != 0;
        static constexpr bool storing_values_can_throw =
            LEXEC_HAS_EXCEPTIONS and
            not gather_signatures_t<set_value_t, pred_completions, is_nothrow_decay_copyable_t, all_of_t>::value;

        template <class From>
        static constexpr bool leads_here =
            count_signatures_v<From, pred_completions> != 0 and
            (std::is_same_v<From, Tag> or schedule_completes_so or
             (std::is_same_v<From, set_value_t> and std::is_same_v<Tag, set_error_t> and storing_values_can_throw));

        using type = concat_t<type_list<>, std::conditional_t<leads_here<set_value_t>, type_list<set_value_t>, type_list<>>,
                              std::conditional_t<leads_here<set_error_t>, type_list<set_error_t>, type_list<>>,
                              std::conditional_t<leads_here<set_stopped_t>, type_list<set_stopped_t>, type_list<>>>;
    };

    template <class Sources>
    struct single_source {};

    template <class From>
    struct single_source<type_list<From>> {
        using type = From;
    };

    template <class Tag, class Env>
    using single_source_t = typename single_source<typename sources<Tag, Env const &>::type>::type;

    template <class Tag, class Env>
    using source_scheduler_t = completion_scheduler_result_t<single_source_t<Tag, Env>, pred_attrs, Env const &>;

    // A channel that never completes has no domain.
    template <class Sources, class Env>
    struct sources_domain {};

    template <class From, class... Froms, class Env>
    struct sources_domain<type_list<From, Froms...>, Env> {
        using type = known_domain_t<common_domain_t<typename completion_domain_or_unknown<pred_attrs, From, Env>::type,
                                                    typename completion_domain_or_unknown<pred_attrs, Froms, Env>::type...>>;
    };

    template <class Tag, class Env>
    using channel_domain_t = typename sources_domain<typename sources<Tag, Env>::type, Env>::type;

    // Class templates, so that std::conjunction instantiates them only when needed.
    template <class Tag, class Env>
    struct channel_has_scheduler : std::bool_constant<is_detected_v<source_scheduler_t, Tag, Env>> {};

    template <class Tag, class Env>
    struct channel_has_domain : std::bool_constant<is_detected_v<channel_domain_t, Tag, Env>> {};

    template <class Tag, class Env,
              std::enable_if_t<std::conjunction_v<is_error_or_stopped<Tag>, channel_has_scheduler<Tag, Env>>, int> = 0>
    constexpr auto query(get_completion_scheduler_t<Tag>, Env const &env) const noexcept -> source_scheduler_t<Tag, Env> {
        return get_completion_scheduler<single_source_t<Tag, Env>>(attrs, env);
    }

    template <class Tag, class Env,
              std::enable_if_t<std::conjunction_v<is_error_or_stopped<Tag>, channel_has_domain<Tag, Env>>, int> = 0>
    constexpr auto query(get_completion_domain_t<Tag>, Env &&) const noexcept -> channel_domain_t<Tag, Env> {
        return {};
    }

    // Its work, the schedule, is done where the predecessor completes: where its values
    // do, as for any adaptor, or else where its errors and stops do, so that it is still
    // customized there without values (cplusplus/sender-receiver#380).
    template <class Tag, class Env>
    using channel_domain_or_unknown_t = detected_or_t<indeterminate_domain<>, channel_domain_t, Tag, Env>;

    template <class Env>
    struct answers_work_domain
        : std::conjunction<std::negation<std::is_invocable<get_completion_domain_t<set_value_t>, pred_attrs const &, Env>>,
                           std::disjunction<channel_has_domain<set_error_t, Env>, channel_has_domain<set_stopped_t, Env>>> {};

    template <class Tag, class Env,
              std::enable_if_t<std::conjunction_v<std::is_void<Tag>, answers_work_domain<Env>>, int> = 0>
    constexpr auto query(get_completion_domain_t<Tag>, Env &&) const noexcept
        -> known_domain_t<common_domain_t<channel_domain_or_unknown_t<set_error_t, Env>,
                                          channel_domain_or_unknown_t<set_stopped_t, Env>>> {
        return {};
    }

    // The predecessor is not asked where its own errors and stops happen.
    template <class Query>
    struct passed_on : std::true_type {};

    template <class Tag>
    struct passed_on<get_completion_scheduler_t<Tag>> : std::negation<is_error_or_stopped<Tag>> {};

    template <class Tag>
    struct passed_on<get_completion_domain_t<Tag>> : std::negation<is_error_or_stopped<Tag>> {};

    template <class Query, class... Args>
    struct relayed : std::bool_constant<can_relay_query_v<pred_attrs, Query, Args...>> {};

    template <class Query, class... Args,
              std::enable_if_t<std::conjunction_v<passed_on<Query>, relayed<Query, Args...>>, int> = 0>
    constexpr decltype(auto) query(Query query_tag, Args &&...args) const
        noexcept(noexcept(attrs.query(query_tag, static_cast<Args &&>(args)...))) {
        return attrs.query(query_tag, static_cast<Args &&>(args)...);
    }
};

// continues_on delivers its predecessor's errors only after the schedule, and the schedule
// can fail on an agent nothing names, so where the predecessor raised its errors says
// nothing about where continues_on's happen. The predecessor is not even asked.
template <class Attrs>
struct without_error_location {
    Attrs attrs;

    template <class Query>
    struct kept : std::bool_constant<not is_one_of_v<Query, get_completion_scheduler_t<set_error_t>,
                                                     get_completion_domain_t<set_error_t>>> {};

    template <class Query, class... Args>
    struct relayed : std::bool_constant<can_relay_query_v<Attrs, Query, Args...>> {};

    template <class Query, class... Args,
              std::enable_if_t<std::conjunction_v<kept<Query>, relayed<Query, Args...>>, int> = 0>
    constexpr decltype(auto) query(Query query_tag, Args &&...args) const
        noexcept(noexcept(attrs.query(query_tag, static_cast<Args &&>(args)...))) {
        return attrs.query(query_tag, static_cast<Args &&>(args)...);
    }
};

template <class Sig>
struct result_tuple_of;

template <class Tag, class... Args>
struct result_tuple_of<Tag(Args...)> {
    using type = tuple<Tag, std::decay_t<Args>...>;
};

template <class Sigs>
struct result_tuples;

template <class... Sigs>
struct result_tuples<completion_signatures<Sigs...>> {
    using type = unique_t<type_list<typename result_tuple_of<Sigs>::type...>>;
};

// Without an environment, the schedule operation's completions may be unknown, which
// leaves continues_on's unknown too.
template <class Sch, class ChildSigs, class FwdEnvs, class = void>
struct continues_on_completions {};

template <class Sch, class ChildSigs, class... FwdEnv>
struct continues_on_completions<Sch, ChildSigs, type_list<FwdEnv...>,
                                std::void_t<completion_signatures_of_t<schedule_result_t<Sch &>, FwdEnv...>>> {
    using schedule_sigs = completion_signatures_of_t<schedule_result_t<Sch &>, FwdEnv...>;
    static constexpr bool nothrow =
        gather_signatures_t<set_value_t, ChildSigs, is_nothrow_decay_copyable_t, all_of_t>::value and
        gather_signatures_t<set_error_t, ChildSigs, is_nothrow_decay_copyable_t, all_of_t>::value;
    // The results move into the state before the scheduler runs, then move to the receiver.
    using type = transform_completion_signatures<
        ChildSigs,
        concat_t<transform_completion_signatures<schedule_sigs, completion_signatures<>, no_signatures>,
                 eptr_completion_if_t<not nothrow>>,
        decayed_set_value, decayed_set_error>;
};

template <class Sndr, class Rcvr>
struct continues_on_state;

// Receives the completion of schedule(sch), after which the stored results are replayed.
// Naming Sndr and Rcvr, not the state type, keeps the receiver type from repeating Rcvr.
// schedule(sch) is started where the predecessor completed, so its environment does not
// say it is started where continues_on was (cplusplus/sender-receiver#378).
template <class Sndr, class Rcvr>
struct continues_on_receiver {
    using receiver_concept = receiver_t;

    void set_value() && noexcept { state->replay(); }

    template <class E>
    void set_error(E &&e) && noexcept {
        lexec::set_error(static_cast<Rcvr &&>(*state->rcvr), static_cast<E &&>(e));
    }

    void set_stopped() && noexcept { lexec::set_stopped(static_cast<Rcvr &&>(*state->rcvr)); }

    fwd_env_elsewhere<env_of_t<Rcvr>> get_env() const noexcept { return detail::get_fwd_env_elsewhere(*state->rcvr); }

    continues_on_state<Sndr, Rcvr> *state;
};

template <class Sndr, class Rcvr>
struct continues_on_state {
    using scheduler_type = data_of_t<Sndr>;
    using results_type =
        rename_t<typename result_tuples<child_completions_t<Sndr, 0, env_of_t<Rcvr>>>::type, manual_variant>;
    using schedule_receiver = continues_on_receiver<Sndr, Rcvr>;
    using schedule_op = connect_result_t<schedule_result_t<scheduler_type const &>, schedule_receiver>;

    // The scheduler is const when the sender is connected as a const lvalue, as the loops
    // connect their child each iteration.
    continues_on_state(scheduler_type const &sch, Rcvr &rcvr_) noexcept(
        noexcept(lexec::connect(lexec::schedule(sch), std::declval<schedule_receiver>())))
        : rcvr(&rcvr_), op(lexec::connect(lexec::schedule(sch), schedule_receiver{this})) {}

    continues_on_state(continues_on_state &&) = delete;

    void replay() noexcept {
        results.visit([this](auto &result) noexcept {
            result.apply([this](auto &tag, auto &...args) noexcept {
                tag(static_cast<Rcvr &&>(*rcvr), static_cast<std::remove_reference_t<decltype(args)> &&>(args)...);
            });
        });
    }

    Rcvr *rcvr;
    results_type results;
    schedule_op op;
};

struct continues_on_impls : default_impls {
    template <class Self, class... Env>
    using completions =
        typename continues_on_completions<data_of_t<Self>, child_completions_t<Self, 0, Env...>,
                                          type_list<fwd_env_elsewhere<Env>...>>::type;

    template <class Sch, class Child>
    static constexpr auto get_attrs(Sch const &sch, Child const &child) noexcept {
        if constexpr (same_thread_scheduler_v<Sch>) {
            return same_thread_attrs<Sch, Child>{detail::get_fwd_env(child)};
        } else {
            using pred_attrs = fwd_env_t<env_of_t<Child const &>>;
            return detail::join_env_with([&sch] { return sched_attrs<Sch>{sch}; }, [&child] {
                return without_error_location<pred_attrs>{detail::get_fwd_env(child)};
            });
        }
    }

    template <class Sndr, class Rcvr>
    static auto get_state(Sndr &&sndr, Rcvr &rcvr) noexcept(
        std::is_nothrow_constructible_v<continues_on_state<Sndr, Rcvr>, data_of_t<Sndr> const &, Rcvr &>)
        -> continues_on_state<Sndr, Rcvr> {
        return continues_on_state<Sndr, Rcvr>{sndr.data, rcvr};
    }

    template <class Index, class State, class Rcvr, class Tag, class... Args>
    static void complete(Index, State &state, [[maybe_unused]] Rcvr &rcvr, Tag, Args &&...args) noexcept {
        using result = tuple<Tag, std::decay_t<Args>...>;
        auto const store = [&] {
            state.results.template emplace_with<result>([&] { return result{{Tag{}}, {static_cast<Args &&>(args)}...}; });
        };
        if constexpr (is_nothrow_decay_copyable_t<Args...>::value or not LEXEC_HAS_EXCEPTIONS) {
            store();
        } else {
#if LEXEC_HAS_EXCEPTIONS
            try {
                store();
            } catch (...) {
                lexec::set_error(static_cast<Rcvr &&>(rcvr), std::current_exception());
                return;
            }
#endif
        }
        lexec::start(state.op);
    }
};

// Passes its child through unchanged. Wrapping the predecessor of continues_on lets the
// domain the predecessor completes in customize how work leaves it.
struct schedule_from_impls : default_impls {
    template <class Self, class... Env>
    using completions = child_completions_t<Self, 0, Env...>;
};

template <>
struct impls_for<continues_on_t> : continues_on_impls {};

template <>
struct impls_for<schedule_from_t> : schedule_from_impls {};

} // namespace detail

struct schedule_from_t {
    template <class Sndr, std::enable_if_t<is_sender_v<Sndr>, int> = 0>
    constexpr auto operator()(Sndr &&sndr) const noexcept(std::is_nothrow_constructible_v<std::decay_t<Sndr>, Sndr>)
        -> detail::basic_sender<schedule_from_t, detail::no_data, std::decay_t<Sndr>> {
        return {{}, {{static_cast<Sndr &&>(sndr)}}};
    }
};

inline constexpr schedule_from_t schedule_from{};

namespace detail {

// MSVC constructs a prvalue in place even in a [[msvc::no_unique_address]] member that it lays
// out at the end of the enclosing object, as it does an empty schedule_from sender after a
// non-empty scheduler; initializing the sender's empty members then writes a byte past the
// object (C4789). There continues_on moves the schedule_from sender in, which copies nothing of
// an empty one.
#if defined(_MSC_VER) && !defined(__clang__)
inline constexpr bool moves_schedule_from_in = true;
#else
inline constexpr bool moves_schedule_from_in = false;
#endif

} // namespace detail

// Completes on the scheduler's execution resource with the results of the sender,
// which move once into the operation while the scheduler runs.
struct continues_on_t {
    template <class Sndr, class Sch, std::enable_if_t<is_sender_v<Sndr> and is_scheduler_v<Sch>, int> = 0>
    constexpr auto operator()(Sndr &&sndr, Sch &&sch) const
        noexcept(std::is_nothrow_constructible_v<std::decay_t<Sch>, Sch> and
                 std::is_nothrow_constructible_v<std::decay_t<Sndr>, Sndr> and
                 (not detail::moves_schedule_from_in or std::is_nothrow_move_constructible_v<std::decay_t<Sndr>>))
            -> detail::basic_sender<continues_on_t, std::decay_t<Sch>,
                                    detail::basic_sender<schedule_from_t, detail::no_data, std::decay_t<Sndr>>> {
        if constexpr (detail::moves_schedule_from_in) {
            auto from = schedule_from(static_cast<Sndr &&>(sndr));
            return {static_cast<Sch &&>(sch), {{static_cast<decltype(from) &&>(from)}}};
        } else {
            return {static_cast<Sch &&>(sch), {{schedule_from(static_cast<Sndr &&>(sndr))}}};
        }
    }

    template <class Sch, std::enable_if_t<is_scheduler_v<Sch>, int> = 0>
    constexpr auto operator()(Sch &&sch) const -> detail::partial_closure<continues_on_t, std::decay_t<Sch>> {
        return detail::make_partial_closure<continues_on_t>(static_cast<Sch &&>(sch));
    }
};

inline constexpr continues_on_t continues_on{};

} // namespace lexec

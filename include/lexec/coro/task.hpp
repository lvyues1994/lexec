#pragma once

// lexec::task ([exec.task]) for co2 coroutines: a lazy sender whose operation runs a co2
// coroutine. Needs co2; works with or without exceptions.
//
//   auto twice(int x) CO2_BEG(lexec::task<int>, (x), int y{};) {
//       CO2_AWAIT_SET(y, lexec::just(x));
//       CO2_RETURN(y * 2);
//   }
//   CO2_END
//
// The body starts on the task's scheduler and returns to it after each co_await, through
// affine. The scheduler is start_scheduler_type, by default a task_scheduler, made from the
// start scheduler of the environment the task is connected in. A co2 awaitable, such as a
// co2::Task, is awaited as the sender [exec.connect] makes of it (lexec::coro::as_sender, which
// needs exceptions). A task whose start_scheduler_type is inline_scheduler awaits senders and
// co2 awaitables without returning to it.
//
// co2 has no suspend point in a try block, so the body cannot catch an error of what it awaits.
// The error ends the task, which completes with it as the one type of its error_types that it
// converts to, or else as an exception_ptr, when exceptions are enabled and error_types has one.
// An error that can be neither does not compile. CO2_YIELD(lexec::with_error{e}) ends the task
// with the error e.
//
// Awaiting a task in a task starts it by symmetric transfer, and when both tasks have the same
// scheduler, resumes the awaiting body without scheduling again. A task<T&> gives its reference.

#include <lexec/algorithms/affine.hpp>
#include <lexec/core/completion_signatures.hpp>
#include <lexec/core/completion_tags.hpp>
#include <lexec/core/env.hpp>
#include <lexec/core/operation_state.hpp>
#include <lexec/core/queries.hpp>
#include <lexec/core/receiver.hpp>
#include <lexec/core/scheduler.hpp>
#include <lexec/core/sender.hpp>
#include <lexec/coro/as_awaitable.hpp>
#include <lexec/coro/stop_token.hpp>
#include <lexec/detail/config.hpp>
#include <lexec/detail/exception_ptr.hpp>
#include <lexec/detail/manual_variant.hpp>
#include <lexec/detail/meta.hpp>
#include <lexec/schedulers/inline_scheduler.hpp>
#include <lexec/schedulers/task_scheduler.hpp>
#include <lexec/stop_token.hpp>

#if LEXEC_HAS_EXCEPTIONS
#include <lexec/coro/co2.hpp>
#endif

#include <co2/completion.hpp>
#include <co2/coroutine_handle.hpp>
#include <co2/error.hpp>
#include <co2/stop_token.hpp>

#include <cstddef>
#include <exception>
#include <memory>
#include <new>
#include <system_error>
#include <type_traits>
#include <utility>

namespace lexec {

// CO2_YIELD(lexec::with_error{e}) ends a task with the error e.
template <class E>
struct with_error {
    using type = detail::remove_cvref_t<E>;
    type error;
};

template <class E>
with_error(E) -> with_error<E>;

template <class T = void, class Environment = env<>>
class task;

namespace detail {

template <class T, class Environment>
struct task_promise;

// ---- The nested types of task<T, Environment> ([task.class]) ----

template <class Environment>
using environment_allocator_type_t = typename Environment::allocator_type;

template <class Environment>
using environment_start_scheduler_type_t = typename Environment::start_scheduler_type;

template <class Environment>
using environment_stop_source_type_t = typename Environment::stop_source_type;

template <class Environment>
using environment_error_types_t = typename Environment::error_types;

template <class Environment, class ParentEnv>
using environment_env_type_t = typename Environment::template env_type<ParentEnv>;

#if LEXEC_HAS_EXCEPTIONS
using default_task_error_types = completion_signatures<set_error_t(std::exception_ptr)>;
#else
// Nothing arrives as an exception_ptr without exceptions.
using default_task_error_types = completion_signatures<>;
#endif

// The room a task's co2 frame keeps for the awaiter of a co_await, which holds the operation
// of the awaited sender, affine's return to the task's scheduler included: an awaiter that fits
// needs no allocation. An Environment may ask for another size with await_storage_size.
inline constexpr std::size_t default_task_await_storage_size = 384;

template <class Environment, class = void>
inline constexpr std::size_t task_await_storage_size_v = default_task_await_storage_size;

template <class Environment>
inline constexpr std::size_t task_await_storage_size_v<Environment, std::void_t<decltype(Environment::await_storage_size)>> =
    Environment::await_storage_size;

template <class T>
struct task_value_completion {
    using type = completion_signatures<set_value_t(T)>;
};

template <>
struct task_value_completion<void> {
    using type = completion_signatures<set_value_t()>;
};

template <class T, class Environment>
struct task_traits {
    using allocator_type = detected_or_t<std::allocator<std::byte>, environment_allocator_type_t, Environment>;
    using start_scheduler_type = detected_or_t<task_scheduler, environment_start_scheduler_type_t, Environment>;
    using stop_source_type = detected_or_t<inplace_stop_source, environment_stop_source_type_t, Environment>;
    using stop_token_type = decltype(std::declval<stop_source_type &>().get_token());
    using error_types = detected_or_t<default_task_error_types, environment_error_types_t, Environment>;

    static_assert(std::is_void_v<T> or std::is_reference_v<T> or
                      (std::is_object_v<T> and not std::is_array_v<T> and not std::is_const_v<T> and
                       not std::is_volatile_v<T>),
                  "lexec::task<T>: T is void, a reference type or a cv-unqualified non-array object type");
    static_assert(std::is_class_v<Environment>, "lexec::task<T, Environment>: Environment is a class type");
    static_assert(is_completion_signatures_v<error_types>,
                  "lexec::task: error_types is a specialization of lexec::completion_signatures");
    static_assert(count_signatures_v<set_error_t, error_types> == list_size_v<error_types>,
                  "lexec::task: error_types has set_error_t signatures only");
    static_assert(is_scheduler_v<start_scheduler_type>, "lexec::task: start_scheduler_type is a scheduler");

    // The errors as the task keeps them until it completes.
    using errors = unique_t<gather_signatures_t<set_error_t, error_types, std::decay_t, type_list>>;
    using error_storage = rename_t<errors, manual_variant>;

    using completions =
        concat_t<typename task_value_completion<T>::type, error_types, completion_signatures<set_stopped_t()>>;

    // A task that stays wherever what it awaits completes: it awaits without affine.
    static constexpr bool inline_start = std::is_same_v<start_scheduler_type, inline_scheduler>;
};

// ---- How an error ends a task ----

template <class T, class List>
inline constexpr bool list_contains_v = false;

template <class T, class... Ts>
inline constexpr bool list_contains_v<T, type_list<Ts...>> = is_one_of_v<T, Ts...>;

template <class E, class... Errors>
inline constexpr std::size_t converting_errors_v =
    (std::size_t{0} + ... + static_cast<std::size_t>(std::is_convertible_v<E, Errors>));

template <class E, class... Errors>
constexpr std::size_t first_converting_error() noexcept {
    constexpr bool converts[] = {std::is_convertible_v<E, Errors>..., true};
    auto index = std::size_t{0};
    while (not converts[index]) {
        ++index;
    }
    return index;
}

template <bool Converts, class E, class... Errors>
struct converted_error {
    using type = void;
};

template <class E, class... Errors>
struct converted_error<true, E, Errors...> {
    using type = type_at_t<first_converting_error<E, Errors...>(), Errors...>;
};

// An error E that ends a task is kept as the one of the task's errors it converts to, or else
// as an exception, as if it had escaped the body: AS-EXCEPT-PTR.
template <class E, class Errors>
struct task_error_rule;

template <class E, class... Errors>
struct task_error_rule<E, type_list<Errors...>> {
    static constexpr bool converts = converting_errors_v<E, Errors...> == 1;
    using type = typename converted_error<converts, E, Errors...>::type;
#if LEXEC_HAS_EXCEPTIONS
    static constexpr bool as_exception = not converts and is_one_of_v<std::exception_ptr, Errors...>;
#else
    static constexpr bool as_exception = false;
#endif
};

// ---- What the operation keeps ----

// The value, alive while the outcome is a value.
template <class T>
struct task_value {
    template <class V>
    void emplace(V &&v) {
        ::new (static_cast<void *>(storage)) T(static_cast<V &&>(v));
    }

    T &&take() noexcept { return static_cast<T &&>(*std::launder(reinterpret_cast<T *>(storage))); }

    void destroy() noexcept { std::launder(reinterpret_cast<T *>(storage))->~T(); }

    alignas(T) unsigned char storage[sizeof(T)];
};

template <class T>
struct task_value<T &> {
    void emplace(T &v) noexcept { target = std::addressof(v); }
    T &take() const noexcept { return *target; }
    void destroy() noexcept {}

    T *target = nullptr;
};

template <class T>
struct task_value<T &&> {
    void emplace(T &&v) noexcept { target = std::addressof(v); }
    T &&take() const noexcept { return static_cast<T &&>(*target); }
    void destroy() noexcept {}

    T *target = nullptr;
};

template <>
struct task_value<void> {
    void destroy() noexcept {}
};

// A reference result binds to what return_value is given, never to a temporary.
template <class T, class V, bool = std::is_reference_v<T>>
inline constexpr bool returns_into_v = std::is_constructible_v<T, V>;

template <class T, class V>
inline constexpr bool returns_into_v<T, V, true> =
    std::is_convertible_v<std::remove_reference_t<V> *, std::remove_reference_t<T> *> and
    (std::is_rvalue_reference_v<T> ? not std::is_lvalue_reference_v<V> : std::is_lvalue_reference_v<V>);

// The task's stop token ([task.state], LWG 4663): the parent's own when it has the task's type;
// one that cannot stop when the parent's cannot and the task's type says as much when made
// empty; otherwise the token of the task's stop source, which a callback on the parent's token
// asks to stop (cplusplus/sender-receiver#376).
template <class Token>
inline constexpr bool empty_token_cannot_stop_v = std::is_same_v<Token, inplace_stop_token>;

template <class StopSource, class ParentToken>
inline constexpr bool forwards_stop_v =
    not std::is_same_v<decltype(std::declval<StopSource &>().get_token()), ParentToken> and
    not(is_unstoppable_token_v<ParentToken> and
        empty_token_cannot_stop_v<decltype(std::declval<StopSource &>().get_token())>);

template <class StopSource, class ParentToken, bool = forwards_stop_v<StopSource, ParentToken>>
struct task_stop_link {
    using token_type = decltype(std::declval<StopSource &>().get_token());

    token_type open([[maybe_unused]] ParentToken const &parent) noexcept {
        if constexpr (std::is_same_v<token_type, ParentToken>) {
            return parent;
        } else {
            return token_type{};
        }
    }

    void close() noexcept {}
};

template <class StopSource, class ParentToken>
struct task_stop_link<StopSource, ParentToken, true> {
    using token_type = decltype(std::declval<StopSource &>().get_token());

    struct forward_stop {
        void operator()() noexcept { source->request_stop(); }

        StopSource *source;
    };

    using callback_type = stop_callback_for_t<ParentToken, forward_stop>;

    task_stop_link() noexcept {}
    task_stop_link(task_stop_link &&) = delete;

    ~task_stop_link() {
        close();
        if (source_alive) {
            source().~StopSource();
        }
    }

    token_type open(ParentToken const &parent) noexcept {
        if constexpr (empty_token_cannot_stop_v<token_type>) {
            if (not parent.stop_possible()) {
                return token_type{};
            }
        }
        ::new (static_cast<void *>(source_storage)) StopSource();
        source_alive = true;
        ::new (static_cast<void *>(callback_storage)) callback_type(parent, forward_stop{&source()});
        callback_alive = true;
        return source().get_token();
    }

    // The parent's stop requests stop reaching the task before it completes.
    void close() noexcept {
        if (callback_alive) {
            callback_alive = false;
            callback().~callback_type();
        }
    }

private:
    StopSource &source() noexcept { return *std::launder(reinterpret_cast<StopSource *>(source_storage)); }
    callback_type &callback() noexcept { return *std::launder(reinterpret_cast<callback_type *>(callback_storage)); }

    alignas(StopSource) unsigned char source_storage[sizeof(StopSource)];
    alignas(callback_type) unsigned char callback_storage[sizeof(callback_type)];
    bool source_alive = false;
    bool callback_alive = false;
};

// For a task on an inline scheduler, which awaits co2 awaitables where they are: its stop
// token as co2's. Made when a co2 awaitable first asks for it, in the body, with one allocation.
template <class Token, bool = std::is_same_v<Token, coro::stop_token>>
struct task_co2_stop {
    struct forward_stop {
        void operator()() noexcept { source->request_stop(); }

        ::co2::stop_source *source;
    };

    using callback_type = stop_callback_for_t<Token, forward_stop>;

    task_co2_stop() noexcept {}
    task_co2_stop(task_co2_stop &&) = delete;

    ~task_co2_stop() {
        close();
        if (made) {
            source().~stop_source();
        }
    }

    ::co2::stop_token get(Token const &token) noexcept {
        if (not made) {
            if (not token.stop_possible()) {
                return {};
            }
            ::new (static_cast<void *>(source_storage)) ::co2::stop_source();
            made = true;
            ::new (static_cast<void *>(callback_storage)) callback_type(token, forward_stop{&source()});
            callback_alive = true;
        }
        return source().get_token();
    }

    void close() noexcept {
        if (callback_alive) {
            callback_alive = false;
            callback().~callback_type();
        }
    }

private:
    ::co2::stop_source &source() noexcept {
        return *std::launder(reinterpret_cast<::co2::stop_source *>(source_storage));
    }
    callback_type &callback() noexcept { return *std::launder(reinterpret_cast<callback_type *>(callback_storage)); }

    alignas(::co2::stop_source) unsigned char source_storage[sizeof(::co2::stop_source)];
    alignas(callback_type) unsigned char callback_storage[sizeof(callback_type)];
    bool made = false;
    bool callback_alive = false;
};

template <class Token>
struct task_co2_stop<Token, true> {
    ::co2::stop_token get(Token const &token) noexcept { return token.token; }
    void close() noexcept {}
};

struct no_task_co2_stop {
    void close() noexcept {}
};

// ---- What the task is made with from the environment it is connected in ([task.state]) ----

template <class Sch, class Env>
using scheduler_from_start_and_allocator_t =
    decltype(Sch(get_start_scheduler(std::declval<Env const &>()), get_scheduler_allocator(std::declval<Env const &>())));

template <class Sch, class Env>
using scheduler_from_start_t = decltype(Sch(get_start_scheduler(std::declval<Env const &>())));

template <class Sch, class Env>
using scheduler_from_allocator_t = decltype(Sch(get_scheduler_allocator(std::declval<Env const &>())));

template <class Sch, class Env, class = void>
inline constexpr bool is_env_start_scheduler_v = false;

template <class Sch, class Env>
inline constexpr bool is_env_start_scheduler_v<Sch, Env, std::void_t<env_start_scheduler_t<Env>>> =
    std::is_same_v<Sch, env_start_scheduler_t<Env>>;

// SCHED is the start scheduler, or made from it.
template <class Sch, class Env>
inline constexpr bool scheduler_from_start_v = is_env_start_scheduler_v<Sch, Env> or
                                               is_detected_v<scheduler_from_start_and_allocator_t, Sch, Env> or
                                               is_detected_v<scheduler_from_start_t, Sch, Env>;

template <class Sch, class Env>
Sch make_task_scheduler(Env const &env) {
    if constexpr (is_env_start_scheduler_v<Sch, Env>) {
        return get_start_scheduler(env);
    } else if constexpr (is_detected_v<scheduler_from_start_and_allocator_t, Sch, Env>) {
        return Sch(get_start_scheduler(env), get_scheduler_allocator(env));
    } else if constexpr (is_detected_v<scheduler_from_start_t, Sch, Env>) {
        return Sch(get_start_scheduler(env));
    } else if constexpr (is_detected_v<scheduler_from_allocator_t, Sch, Env>) {
        return Sch(get_scheduler_allocator(env));
    } else {
        static_assert(std::is_default_constructible_v<Sch>,
                      "lexec::task: the task's start_scheduler_type can be made neither from the start scheduler or "
                      "the allocator of the environment it is started in, nor without them");
        return Sch();
    }
}

// Where the body runs before it awaits anything is where the task is started, unless the task
// made its scheduler without the start scheduler, or made one of another type from it, which
// may run elsewhere: such a task schedules onto its scheduler first
// (cplusplus/sender-receiver#386). A task_scheduler made from the start scheduler runs there.
template <class Sch, class Env>
inline constexpr bool runs_where_started_v =
    std::is_same_v<Sch, inline_scheduler> or is_env_start_scheduler_v<Sch, Env> or
    (std::is_same_v<Sch, task_scheduler> and scheduler_from_start_v<Sch, Env>);

// A task completes on its scheduler. That is the start scheduler of the environment only when
// it runs where it is started, on a scheduler that does not complete inline.
template <class Sch, class Env>
inline constexpr bool completes_on_start_scheduler_v =
    runs_where_started_v<Sch, Env> and not std::is_same_v<Sch, inline_scheduler>;

template <class Alloc, class Env>
using allocator_from_env_t = decltype(Alloc(get_allocator(std::declval<Env const &>())));

template <class Alloc, class Env>
Alloc make_task_allocator(Env const &env) {
    if constexpr (is_detected_v<allocator_from_env_t, Alloc, Env>) {
        return Alloc(get_allocator(env));
    } else {
        static_assert(std::is_default_constructible_v<Alloc>,
                      "lexec::task: the task's allocator_type can be made neither from the allocator of the environment "
                      "it is connected in nor without it");
        return Alloc();
    }
}

template <class Environment, class ParentEnv>
using task_own_env_t = detected_or_t<env<>, environment_env_type_t, Environment, ParentEnv>;

template <class OwnEnv, class ParentEnv>
OwnEnv make_task_own_env(ParentEnv const &env) {
    if constexpr (std::is_constructible_v<OwnEnv, ParentEnv const &>) {
        return OwnEnv(env);
    } else {
        static_assert(std::is_default_constructible_v<OwnEnv>,
                      "lexec::task: Environment::env_type can be made neither from the environment the task is "
                      "connected in nor without it");
        return OwnEnv();
    }
}

template <class Environment, class ParentEnv, class OwnEnv>
Environment make_task_environment(ParentEnv const &env, OwnEnv const &own_env) {
    if constexpr (std::is_constructible_v<Environment, OwnEnv const &>) {
        return Environment(own_env);
    } else if constexpr (std::is_constructible_v<Environment, ParentEnv const &>) {
        return Environment(env);
    } else {
        static_assert(std::is_default_constructible_v<Environment>,
                      "lexec::task: Environment can be made neither from its env_type, nor from the environment the "
                      "task is connected in, nor without them");
        return Environment();
    }
}

// ---- STATE(prom): what the promise reaches ----

enum class task_outcome : unsigned char { none, value, error, stopped };

template <class T, class Environment>
struct task_state {
    using traits = task_traits<T, Environment>;

    task_state(task_state &&) = delete;

    // Done with the coroutine: destroys it, then completes the receiver, or resumes the
    // coroutine that awaits the task. Returns the coroutine to resume.
    ::co2::coroutine_handle<> complete() noexcept { return finish(*this); }

    template <class E, class V>
    void set_error(V &&v) noexcept(std::is_nothrow_constructible_v<E, V>) {
        drop_value();
        errors.template emplace_with<E>([&]() -> E { return E(static_cast<V &&>(v)); });
        outcome = task_outcome::error;
    }

#if LEXEC_HAS_EXCEPTIONS
    // Keeps an exception that escaped the body, or ends the program when the task cannot
    // complete with one ([task.promise]).
    void set_exception(std::exception_ptr exception) noexcept {
        if constexpr (list_contains_v<std::exception_ptr, typename traits::errors>) {
            set_error<std::exception_ptr>(static_cast<std::exception_ptr &&>(exception));
        } else {
            static_cast<void>(exception);
            std::terminate();
        }
    }
#endif

    ::co2::stop_token co2_stop_token() noexcept { return co2_stop.get(token); }

    typename traits::start_scheduler_type sched;
    LEXEC_NO_UNIQUE_ADDRESS typename traits::allocator_type alloc;
    // Made in place from what make_task_environment returns, so it need not be movable:
    // [[no_unique_address]] would need a move.
    Environment environment;
    typename traits::stop_token_type token{};
    task_value<T> value;
    typename traits::error_storage errors;
    task_outcome outcome = task_outcome::none;

protected:
    using finish_fn = ::co2::coroutine_handle<> (*)(task_state &) noexcept;

    template <class ParentEnv, class OwnEnv>
    task_state(finish_fn const finish_, ParentEnv const &parent_env, OwnEnv const &own_env)
        : sched(make_task_scheduler<typename traits::start_scheduler_type>(parent_env)),
          alloc(make_task_allocator<typename traits::allocator_type>(parent_env)),
          environment(make_task_environment<Environment>(parent_env, own_env)), finish(finish_) {}

    ~task_state() { drop_value(); }

    void drop_value() noexcept {
        if (outcome == task_outcome::value) {
            outcome = task_outcome::none;
            value.destroy();
        }
    }

    LEXEC_NO_UNIQUE_ADDRESS std::conditional_t<traits::inline_start, task_co2_stop<typename traits::stop_token_type>,
                                               no_task_co2_stop>
        co2_stop;

private:
    finish_fn finish;
};

// The environment of the promise ([task.promise]): the task's scheduler, allocator and stop
// token, and the forwarding queries of its Environment.
template <class T, class Environment>
struct task_env {
    using traits = task_traits<T, Environment>;

    typename traits::start_scheduler_type query(get_start_scheduler_t) const noexcept { return state->sched; }
    typename traits::allocator_type query(get_allocator_t) const noexcept { return state->alloc; }
    typename traits::stop_token_type query(get_stop_token_t) const noexcept { return state->token; }

    template <class Query, class... Args, class Env = Environment, std::enable_if_t<is_forwarding_query_v<Query>, int> = 0,
              class Result = decltype(std::declval<Env const &>().query(std::declval<Query>(), std::declval<Args>()...))>
    constexpr Result query(Query query_tag, Args &&...args) const
        noexcept(noexcept(std::declval<Env const &>().query(query_tag, static_cast<Args &&>(args)...))) {
        return std::as_const(state->environment).query(query_tag, static_cast<Args &&>(args)...);
    }

    task_state<T, Environment> *state;
};

// final_suspend's awaiter, and CO2_YIELD(with_error{e})'s: the coroutine is done with.
struct task_completion_awaiter {
    static constexpr bool await_ready() noexcept { return false; }

    template <class Promise>
    static ::co2::coroutine_handle<> await_suspend(::co2::coroutine_handle<Promise> const coroutine) noexcept {
        return coroutine.promise().state->complete();
    }

    static constexpr void await_resume() noexcept {}
};

template <class Value, class Promise, class = void>
inline constexpr bool is_co2_awaitable_in_v = false;

template <class Value, class Promise>
inline constexpr bool is_co2_awaitable_in_v<Value, Promise, std::void_t<co2_awaiter_t<Value>>> =
    is_co2_awaiter_v<remove_cvref_t<co2_awaiter_t<Value>>, Promise>;

template <class T, class Environment, class Rcvr>
struct task_operation;

template <class T, class Environment, class ParentPromise, bool Affine>
struct task_awaiter_state;

// ---- task::promise_type ([task.promise]) ----

template <class T, class Environment>
struct task_promise {
    using traits = task_traits<T, Environment>;
    using errors = typename traits::errors;

    // co2 keeps the awaiter of each co_await in the frame.
    static constexpr std::size_t await_storage_size = task_await_storage_size_v<Environment>;

    // Made from nothing: co2 would pass the promise of an aggregate the coroutine's arguments.
    task_promise() noexcept {}
    task_promise(task_promise &&) = delete;

    task<T, Environment> get_return_object() noexcept;

    ::co2::suspend_always initial_suspend() noexcept { return {}; }
    task_completion_awaiter final_suspend() noexcept { return {}; }

#if LEXEC_HAS_EXCEPTIONS
    void unhandled_exception() noexcept { state->set_exception(std::current_exception()); }
#endif

    template <class V = T, class U = T, std::enable_if_t<not std::is_void_v<U>, int> = 0,
              std::enable_if_t<returns_into_v<U, V>, int> = 0>
    void return_value(V &&v) {
        state->value.emplace(static_cast<V &&>(v));
        state->outcome = task_outcome::value;
    }

    template <class U = T, std::enable_if_t<std::is_void_v<U>, int> = 0>
    void return_void() noexcept {
        state->outcome = task_outcome::value;
    }

    // What co2 reports when a co_await ends with a stop: the task completes with set_stopped.
    void return_stopped() noexcept { state->outcome = task_outcome::stopped; }

    // What co2 reports when a co_await ends with a co2::Error: one the task already took with
    // take_awaited_error, or one of a co2 awaitable, kept by the same rule at run time.
    void return_error(::co2::Error error) noexcept {
        if (state->outcome == task_outcome::error) {
            return;
        }
#if LEXEC_HAS_EXCEPTIONS
        if (auto exception = error.exception()) {
            state->set_exception(static_cast<std::exception_ptr &&>(exception));
            return;
        }
#endif
        keep_code(error.code());
    }

    // The draft's stop: the task completes with set_stopped without resuming the body.
    ::co2::coroutine_handle<> unhandled_stopped() noexcept {
        state->outcome = task_outcome::stopped;
        return state->complete();
    }

    // The error of an awaited sender ends the task: it keeps the error by task_error_rule and
    // answers with the co2::Error that ends the coroutine, which return_error then ignores.
    template <class E>
    ::co2::Error take_awaited_error(E &&error) noexcept {
        using rule = task_error_rule<E, errors>;
        static_assert(rule::converts or rule::as_exception,
                      "lexec::task: an awaited sender completes with an error that converts to no one error type of "
                      "the task's error_types, which has no std::exception_ptr for it either");
        if constexpr (rule::converts) {
            keep_error<typename rule::type>(static_cast<E &&>(error));
        } else {
#if LEXEC_HAS_EXCEPTIONS
            state->template set_error<std::exception_ptr>(as_exception_ptr(static_cast<E &&>(error)));
#endif
        }
        return std::make_error_code(std::errc::operation_canceled);
    }

    template <class E>
    task_completion_awaiter yield_value(with_error<E> error) noexcept(
        std::is_nothrow_constructible_v<typename task_error_rule<typename with_error<E>::type, errors>::type,
                                        typename with_error<E>::type>) {
        using rule = task_error_rule<typename with_error<E>::type, errors>;
        static_assert(rule::converts, "lexec::task: CO2_YIELD(with_error{e}) takes an error that converts to exactly "
                                      "one error type of the task's error_types");
        state->template set_error<typename rule::type>(static_cast<typename with_error<E>::type &&>(error.error));
        return {};
    }

    template <class Value>
    decltype(auto) await_transform(Value &&value) {
        if constexpr (is_sender_v<Value>) {
            if constexpr (traits::inline_start) {
                return lexec::as_awaitable(static_cast<Value &&>(value), *this);
            } else {
                return lexec::as_awaitable(lexec::affine(static_cast<Value &&>(value)), *this);
            }
        } else if constexpr (is_co2_awaitable_in_v<Value, task_promise>) {
            if constexpr (traits::inline_start) {
                return static_cast<Value &&>(value);
            } else {
#if LEXEC_HAS_EXCEPTIONS
                return lexec::as_awaitable(lexec::affine(coro::as_sender(static_cast<Value &&>(value))), *this);
#else
                static_assert(dependent_false<Value>,
                              "lexec::task: a task that returns to its scheduler awaits a co2 awaitable as a sender, "
                              "which needs exceptions; give the task an inline_scheduler, or await a sender");
#endif
            }
        } else {
            static_assert(dependent_false<Value>, "lexec::task awaits a lexec sender or a co2 awaitable");
        }
    }

    task_env<T, Environment> get_env() const noexcept { return {state}; }

    // co2 awaitables awaited where they are, in a task on an inline scheduler, take the task's
    // stop requests from here.
    template <class Traits = traits, std::enable_if_t<Traits::inline_start, int> = 0>
    ::co2::stop_token get_stop_token() const noexcept {
        return state->co2_stop_token();
    }

private:
    friend struct task_completion_awaiter;
    template <class, class, class>
    friend struct task_operation;
    template <class, class, class, bool>
    friend struct task_awaiter_state;

    template <class Kept, class E>
    void keep_error(E &&error) noexcept {
#if LEXEC_HAS_EXCEPTIONS
        if constexpr (not std::is_nothrow_constructible_v<Kept, E>) {
            try {
                state->template set_error<Kept>(static_cast<E &&>(error));
            } catch (...) {
                state->set_exception(std::current_exception());
            }
            return;
        }
#endif
        state->template set_error<Kept>(static_cast<E &&>(error));
    }

    void keep_code(std::error_code const code) noexcept {
        using rule = task_error_rule<std::error_code, errors>;
        if constexpr (rule::converts) {
            keep_error<typename rule::type>(code);
        } else if constexpr (rule::as_exception) {
#if LEXEC_HAS_EXCEPTIONS
            state->template set_error<std::exception_ptr>(as_exception_ptr(code));
#endif
        } else {
            static_cast<void>(code);
            std::terminate();
        }
    }

    task_state<T, Environment> *state = nullptr;
};

// ---- Starting ----

// The operation owns the coroutine until the task completes. Constructed first, so that the
// coroutine is destroyed if what follows throws.
template <class Promise>
struct task_handle_box {
    explicit task_handle_box(::co2::coroutine_handle<Promise> const handle_) noexcept : handle(handle_) {}
    task_handle_box(task_handle_box &&) = delete;

    ~task_handle_box() {
        if (handle) {
            handle.destroy();
        }
    }

    ::co2::coroutine_handle<Promise> handle;
};

template <class Rcvr>
struct task_receiver_box {
    Rcvr rcvr;
};

// Environment::env_type, made from the environment the task is connected in before the
// Environment is made from it.
template <class OwnEnv>
struct task_own_env_box {
    template <class ParentEnv>
    explicit task_own_env_box(ParentEnv const &parent_env) : own_env(make_task_own_env<OwnEnv>(parent_env)) {}

    OwnEnv own_env;
};

// Resumes the coroutine where its task is started, or first schedules onto the task's
// scheduler (cplusplus/sender-receiver#386).
template <class Sch, class ParentEnv, bool = runs_where_started_v<Sch, ParentEnv>>
struct task_starter {
    task_starter(Sch const &, ::co2::coroutine_handle<>) noexcept {}

    static constexpr bool schedules = false;

    void start() noexcept {}
};

template <class Sch, class ParentEnv>
struct task_starter<Sch, ParentEnv, false> {
    static_assert(is_infallible_scheduler_v<Sch, env<>>,
                  "lexec::task: a task that is not started on its scheduler schedules onto it first, which needs "
                  "a schedule operation that completes with nothing but set_value_t()");

    struct receiver {
        using receiver_concept = receiver_t;

        void set_value() && noexcept { coroutine.resume(); }

        ::co2::coroutine_handle<> coroutine;
    };

    task_starter(Sch const &sch, ::co2::coroutine_handle<> const coroutine)
        : op(lexec::connect(lexec::schedule(sch), receiver{coroutine})) {}

    static constexpr bool schedules = true;

    void start() noexcept { lexec::start(op); }

    connect_result_t<schedule_result_t<Sch const &>, receiver> op;
};

// ---- The operation of a connected task ([task.state]) ----

template <class T, class Environment, class Rcvr>
struct task_operation final : task_handle_box<task_promise<T, Environment>>,
                              task_receiver_box<Rcvr>,
                              task_own_env_box<task_own_env_t<Environment, env_of_t<Rcvr>>>,
                              task_state<T, Environment> {
    using operation_state_concept = operation_state_t;
    using traits = task_traits<T, Environment>;
    using promise_type = task_promise<T, Environment>;
    using parent_env = env_of_t<Rcvr>;

    task_operation(::co2::coroutine_handle<promise_type> const coroutine, Rcvr &&rcvr_)
        : task_handle_box<promise_type>(coroutine), task_receiver_box<Rcvr>{static_cast<Rcvr &&>(rcvr_)},
          task_own_env_box<task_own_env_t<Environment, parent_env>>(lexec::get_env(this->rcvr)),
          task_state<T, Environment>(&finish_task, lexec::get_env(this->rcvr), this->own_env),
          starter(this->sched, coroutine) {}

    void start() & noexcept {
        this->handle.promise().state = this;
        this->token = stop.open(lexec::get_stop_token(lexec::get_env(this->rcvr)));
        if constexpr (decltype(starter)::schedules) {
            starter.start();
        } else {
            this->handle.resume();
        }
    }

private:
    static ::co2::coroutine_handle<> finish_task(task_state<T, Environment> &state) noexcept {
        auto &self = static_cast<task_operation &>(state);
        self.stop.close();
        self.co2_stop.close();
        // The coroutine first, then the receiver (cplusplus/sender-receiver#375: only once).
        std::exchange(self.handle, {}).destroy();
        if (self.outcome == task_outcome::stopped) {
            lexec::set_stopped(static_cast<Rcvr &&>(self.rcvr));
        } else if (self.outcome == task_outcome::error) {
            self.errors.visit([&self](auto &error) noexcept {
                lexec::set_error(static_cast<Rcvr &&>(self.rcvr), static_cast<std::remove_reference_t<decltype(error)> &&>(error));
            });
        } else if constexpr (std::is_void_v<T>) {
            lexec::set_value(static_cast<Rcvr &&>(self.rcvr));
        } else {
            lexec::set_value(static_cast<Rcvr &&>(self.rcvr), self.value.take());
        }
        return ::co2::noop_coroutine();
    }

    task_stop_link<typename traits::stop_source_type, stop_token_of_t<parent_env>> stop;
    task_starter<typename traits::start_scheduler_type, parent_env> starter;
};

// ---- Awaiting a task in a coroutine ----

// Resumes the awaiting coroutine on its start scheduler.
template <class ParentSch, class Self>
struct task_return_hop {
    static_assert(is_infallible_scheduler_v<ParentSch, env<>>,
                  "lexec::task: a task awaited with affine schedules back onto the awaiting coroutine's start "
                  "scheduler, which needs a schedule operation that completes with nothing but set_value_t()");

    struct receiver {
        using receiver_concept = receiver_t;

        void set_value() && noexcept { self->resume_parent().resume(); }

        Self *self;
    };

    template <class ParentEnv>
    task_return_hop(ParentEnv const &parent_env, Self *const self)
        : sch(get_start_scheduler(parent_env)), op(lexec::connect(lexec::schedule(sch), receiver{self})) {}

    void start() noexcept { lexec::start(op); }

    ParentSch sch;
    connect_result_t<schedule_result_t<ParentSch const &>, receiver> op;
};

struct no_task_return_hop {
    template <class ParentEnv, class Self>
    no_task_return_hop(ParentEnv const &, Self *) noexcept {}
};

template <bool HopsBack, class ParentEnv, class Self>
struct task_return_hop_for {
    using type = no_task_return_hop;
};

template <class ParentEnv, class Self>
struct task_return_hop_for<true, ParentEnv, Self> {
    using type = task_return_hop<env_start_scheduler_t<ParentEnv>, Self>;
};

// An awaited task sees what any sender awaited there sees (as_awaitable): the forwarding
// queries of the awaiting promise's environment, and the awaiting coroutine's co2 stop token
// when that environment has none.
template <class ParentPromise>
using parent_env_t = await_env_t<ParentPromise>;

template <class ParentPromise, bool = adds_co2_token_v<ParentPromise>>
struct task_parent_env_box {
    explicit task_parent_env_box(::co2::coroutine_handle<ParentPromise>) noexcept {}

    parent_env_t<ParentPromise> parent_env_of(ParentPromise const &parent) const noexcept {
        return make_await_env(parent, nullptr);
    }
};

template <class ParentPromise>
struct task_parent_env_box<ParentPromise, true> {
    explicit task_parent_env_box(::co2::coroutine_handle<ParentPromise> const parent) noexcept
        : parent_token{::co2::detail::stopTokenOf(parent)} {}

    parent_env_t<ParentPromise> parent_env_of(ParentPromise const &parent) const noexcept {
        return make_await_env(parent, &parent_token);
    }

    coro::stop_token parent_token;
};

// With affine, the awaiting coroutine resumes on its start scheduler: at once when the task
// completes there, or else after scheduling there.
template <class T, class Environment, class ParentPromise, bool Affine>
inline constexpr bool hops_back_v =
    Affine and not completes_on_start_scheduler_v<typename task_traits<T, Environment>::start_scheduler_type,
                                                  parent_env_t<ParentPromise>>;

template <class T, class Environment, class ParentPromise, bool Affine>
struct task_awaiter_state final : task_handle_box<task_promise<T, Environment>>,
                                  task_parent_env_box<ParentPromise>,
                                  task_own_env_box<task_own_env_t<Environment, parent_env_t<ParentPromise>>>,
                                  task_state<T, Environment> {
    using traits = task_traits<T, Environment>;
    using promise_type = task_promise<T, Environment>;
    using parent_env = parent_env_t<ParentPromise>;
    static constexpr bool hops_back = hops_back_v<T, Environment, ParentPromise, Affine>;
    using return_hop = typename task_return_hop_for<hops_back, parent_env, task_awaiter_state>::type;

    task_awaiter_state(::co2::coroutine_handle<promise_type> const coroutine,
                       ::co2::coroutine_handle<ParentPromise> const parent_)
        : task_handle_box<promise_type>(coroutine), task_parent_env_box<ParentPromise>(parent_),
          task_own_env_box<task_own_env_t<Environment, parent_env>>(this->parent_env_of(parent_.promise())),
          task_state<T, Environment>(&finish_task, this->parent_env_of(parent_.promise()), this->own_env),
          parent(parent_), starter(this->sched, coroutine), hop(this->parent_env_of(parent_.promise()), this) {}

    ~task_awaiter_state() {
        if (outcome_error_kept) {
            carrier().~Error();
        }
    }

    // Returns the coroutine to transfer to.
    ::co2::coroutine_handle<> start() noexcept {
        this->handle.promise().state = this;
        this->token = stop.open(lexec::get_stop_token(this->parent_env_of(parent.promise())));
        if constexpr (decltype(starter)::schedules) {
            starter.start();
            return ::co2::noop_coroutine();
        } else {
            return this->handle;
        }
    }

    // The awaiting coroutine resumes, or, when the task stopped and that coroutine's promise
    // takes stops as the draft's does, the handle its unhandled_stopped() returns.
    ::co2::coroutine_handle<> resume_parent() noexcept {
        if (this->outcome == task_outcome::error) {
            this->errors.visit([this](auto &error) noexcept {
                ::new (static_cast<void *>(carrier_storage))
                    ::co2::Error(hand_over_error(std::addressof(parent.promise()), static_cast<std::remove_reference_t<decltype(error)> &&>(error)));
            });
            outcome_error_kept = true;
        } else if (this->outcome == task_outcome::stopped) {
            if constexpr (stops_through_unhandled_stopped_v<ParentPromise>) {
                return parent.promise().unhandled_stopped();
            }
        }
        return parent;
    }

    ::co2::Completion completion() noexcept {
        if (this->outcome == task_outcome::stopped) {
            return ::co2::Completion::stopped();
        }
        if (this->outcome == task_outcome::error) {
            return ::co2::Completion::error(static_cast<::co2::Error &&>(carrier()));
        }
        return ::co2::Completion::value();
    }

    T result() {
        if (this->outcome == task_outcome::error) {
            carrier().raise();
        }
        if (this->outcome == task_outcome::stopped) {
#if LEXEC_HAS_EXCEPTIONS
            throw coro::stopped_error{};
#else
            std::terminate();
#endif
        }
        if constexpr (not std::is_void_v<T>) {
            return this->value.take();
        }
    }

private:
    static ::co2::coroutine_handle<> finish_task(task_state<T, Environment> &state) noexcept {
        auto &self = static_cast<task_awaiter_state &>(state);
        self.stop.close();
        self.co2_stop.close();
        std::exchange(self.handle, {}).destroy();
        if constexpr (hops_back) {
            self.hop.start();
            return ::co2::noop_coroutine();
        } else {
            return self.resume_parent();
        }
    }

    ::co2::Error &carrier() noexcept { return *std::launder(reinterpret_cast<::co2::Error *>(carrier_storage)); }

    static constexpr bool may_fail = list_size_v<typename traits::errors> != 0;

    ::co2::coroutine_handle<ParentPromise> parent;
    task_stop_link<typename traits::stop_source_type, stop_token_of_t<parent_env>> stop;
    task_starter<typename traits::start_scheduler_type, parent_env> starter;
    LEXEC_NO_UNIQUE_ADDRESS return_hop hop;
    alignas(::co2::Error) unsigned char carrier_storage[may_fail ? sizeof(::co2::Error) : 1];
    bool outcome_error_kept = false;
};

struct task_access {
    template <class T, class Environment>
    static auto release(task<T, Environment> &t) noexcept {
        return std::exchange(t.handle, {});
    }
};

// What co_await of a task awaits. co2 moves it into the awaiting frame first, so it holds the
// task until await_suspend, and makes the task's operation there, at its final address.
template <class T, class Environment, class ParentPromise, bool Affine>
struct task_awaiter {
    using state_type = task_awaiter_state<T, Environment, ParentPromise, Affine>;

    task_awaiter(task<T, Environment> &&child_) noexcept : child(static_cast<task<T, Environment> &&>(child_)) {}
    task_awaiter(task_awaiter &&other) noexcept : child(static_cast<task<T, Environment> &&>(other.child)) {}
    task_awaiter &operator=(task_awaiter &&) = delete;

    ~task_awaiter() {
        if (started) {
            state().~state_type();
        }
    }

    static constexpr bool await_ready() noexcept { return false; }

    template <class P>
    ::co2::coroutine_handle<> await_suspend(::co2::coroutine_handle<P> const parent) {
        static_assert(std::is_same_v<P, ParentPromise>,
                      "lexec: task::as_awaitable(p) is awaited in the coroutine whose promise is p");
        static_assert(handles_stopped_v<ParentPromise>,
                      "lexec: a task can complete with set_stopped, but the awaiting promise has neither "
                      "return_stopped() nor unhandled_stopped()");
        static_assert(rename_t<typename task_traits<T, Environment>::errors,
                               awaited_errors<ParentPromise>::template all_reach_promise_t>::value,
                      "lexec: without exceptions, the errors of an awaited task must convert to co2::Error, as error "
                      "codes do, unless the awaiting promise takes them itself, as a task's does");
        auto *const awaited = ::new (static_cast<void *>(storage)) state_type(task_access::release(child), parent);
        started = true;
        return awaited->start();
    }

    ::co2::Completion await_completion() noexcept { return state().completion(); }

    T await_resume() { return state().result(); }

private:
    state_type &state() noexcept { return *std::launder(reinterpret_cast<state_type *>(storage)); }

    task<T, Environment> child;
    alignas(state_type) unsigned char storage[sizeof(state_type)];
    bool started = false;
};

// task.affine(): the task, then a return to the start scheduler of the environment it is
// connected in, unless it completes there anyway. Awaited, it starts the task by symmetric
// transfer.
template <class T, class Environment>
struct task_affine_sender {
    using sender_concept = sender_t;
    using traits = task_traits<T, Environment>;

    template <class Env>
    static constexpr bool stays_v = completes_on_start_scheduler_v<typename traits::start_scheduler_type, Env>;

    template <class Env, bool = stays_v<Env>>
    struct lowered {
        using type = task<T, Environment>;
    };

    template <class Env>
    struct lowered<Env, false> {
        using type = decltype(return_to_start(std::declval<task<T, Environment>>(), std::declval<Env const &>()));
    };

    template <class Self, class Env>
    static auto get_completion_signatures() -> completion_signatures_of_t<typename lowered<Env>::type, Env>;

    template <class Rcvr>
    auto connect(Rcvr rcvr) && {
        if constexpr (stays_v<env_of_t<Rcvr>>) {
            return static_cast<task<T, Environment> &&>(child).connect(static_cast<Rcvr &&>(rcvr));
        } else {
            auto lowered_sender = return_to_start(static_cast<task<T, Environment> &&>(child), lexec::get_env(rcvr));
            return lexec::connect(static_cast<decltype(lowered_sender) &&>(lowered_sender), static_cast<Rcvr &&>(rcvr));
        }
    }

    template <class Promise>
    task_awaiter<T, Environment, Promise, true> as_awaitable(Promise &) && noexcept {
        return {static_cast<task<T, Environment> &&>(child)};
    }

    task<T, Environment> child;
};

} // namespace detail

// A coroutine task as a sender ([exec.task]): see the top of this header.
template <class T, class Environment>
class task {
    using traits = detail::task_traits<T, Environment>;

public:
    using sender_concept = sender_t;
    using allocator_type = typename traits::allocator_type;
    using start_scheduler_type = typename traits::start_scheduler_type;
    using stop_source_type = typename traits::stop_source_type;
    using stop_token_type = typename traits::stop_token_type;
    using error_types = typename traits::error_types;
    using promise_type = detail::task_promise<T, Environment>;
    using completion_signatures = typename traits::completions;

    task(task &&other) noexcept : handle(std::exchange(other.handle, {})) {}
    task &operator=(task &&) = delete;

    ~task() {
        if (handle) {
            handle.destroy();
        }
    }

    template <class Rcvr>
    detail::task_operation<T, Environment, Rcvr> connect(Rcvr rcvr) && {
        return {std::exchange(handle, {}), static_cast<Rcvr &&>(rcvr)};
    }

    // co_await of a task in a coroutine whose promise is p starts it by symmetric transfer
    // (cplusplus/sender-receiver#407), in p's environment; the awaiting coroutine resumes where
    // the task completes.
    template <class Promise>
    detail::task_awaiter<T, Environment, Promise, false> as_awaitable(Promise &) && noexcept {
        return {static_cast<task &&>(*this)};
    }

    // What affine(task) becomes: the awaiting coroutine resumes on its start scheduler, at once
    // when the task completes there.
    detail::task_affine_sender<T, Environment> affine() && noexcept { return {static_cast<task &&>(*this)}; }

private:
    friend promise_type;
    friend struct detail::task_access;

    explicit task(::co2::coroutine_handle<promise_type> const handle_) noexcept : handle(handle_) {}

    ::co2::coroutine_handle<promise_type> handle;
};

namespace detail {

template <class T, class Environment>
task<T, Environment> task_promise<T, Environment>::get_return_object() noexcept {
    return task<T, Environment>(::co2::coroutine_handle<task_promise>::from_promise(*this));
}

} // namespace detail

} // namespace lexec

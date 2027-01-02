#pragma once

// lexec::as_awaitable ([exec.as.awaitable]) for co2 coroutines: co2 is the C++14 stackless
// coroutine library (https://github.com/lvyues1994/coro) that lexec uses where the C++ draft
// uses C++20 coroutines. Needs co2; works with or without exceptions.
//
// co2 follows the standard's promise and awaiter protocol, with one addition that this
// header uses: an awaiter may report how an await ended through await_completion(), and a
// promise may take an error or a stop through return_error() and return_stopped().
//
// - A sender's value is what co_await produces: its one value, void, or a tuple of its values.
// - A sender's error ends the coroutine through co2's error channel as a co2::Error, which
//   holds an error code, or, with exceptions, an exception_ptr for any other error.
// - set_stopped ends the coroutine through return_stopped() when its promise has one. A
//   promise written for the standard, with unhandled_stopped() instead, gets the draft's
//   behavior: the coroutine is not resumed, and the handle unhandled_stopped() returns is.
// - The sender's receiver has the forwarding queries of the promise's environment, and
//   co2's stop token when that environment has no stop token but the promise has one.

#include <lexec/core/completion_signatures.hpp>
#include <lexec/core/completion_tags.hpp>
#include <lexec/core/env.hpp>
#include <lexec/core/operation_state.hpp>
#include <lexec/core/queries.hpp>
#include <lexec/core/receiver.hpp>
#include <lexec/core/sender.hpp>
#include <lexec/core/sender_traits.hpp>
#include <lexec/core/transform_sender.hpp>
#include <lexec/coro/stop_token.hpp>
#include <lexec/detail/config.hpp>
#include <lexec/detail/exception_ptr.hpp>
#include <lexec/detail/meta.hpp>

#include <co2/completion.hpp>
#include <co2/coroutine_handle.hpp>
#include <co2/detail/awaitable.hpp>
#include <co2/env.hpp>
#include <co2/error.hpp>

#include <cstddef>
#include <exception>
#include <memory>
#include <new>
#include <system_error>
#include <tuple>
#include <type_traits>
#include <utility>

namespace lexec {

namespace coro {

#if LEXEC_HAS_EXCEPTIONS
// What await_resume throws for a stopped sender, for callers that do not ask
// await_completion() first.
struct stopped_error : std::exception {
    char const *what() const noexcept override { return "lexec::coro: the awaited sender completed with stopped"; }
};
#endif

} // namespace coro

namespace detail {

// single-sender-value-type: its one value, void, or a tuple of its values.
template <class ValueLists>
struct single_sender_value {};

template <>
struct single_sender_value<type_list<>> {
    using type = void;
};

template <>
struct single_sender_value<type_list<type_list<>>> {
    using type = void;
};

template <class V>
struct single_sender_value<type_list<type_list<V>>> {
    using type = std::decay_t<V>;
};

template <class V, class W, class... Vs>
struct single_sender_value<type_list<type_list<V, W, Vs...>>> {
    using type = std::tuple<std::decay_t<V>, std::decay_t<W>, std::decay_t<Vs>...>;
};

template <class Sndr, class Env>
using single_sender_value_t = typename single_sender_value<
    gather_signatures_t<set_value_t, completion_signatures_of_t<Sndr, Env>, type_list, type_list>>::type;

// The awaiting coroutine's co2 stop token: empty for a promise without one, or under
// co2::unstoppable, which hides the promise.
struct co2_token_env {
    coro::stop_token query(get_stop_token_t) const noexcept { return *token; }

    coro::stop_token const *token;
};

template <class Promise>
using co2_get_stop_token_t = decltype(static_cast<::co2::stop_token>(std::declval<Promise &>().get_stop_token()));

template <class Promise>
using return_stopped_t = decltype(std::declval<Promise &>().return_stopped());

template <class Promise>
using unhandled_stopped_t =
    decltype(static_cast<::co2::coroutine_handle<>>(std::declval<Promise &>().unhandled_stopped()));

template <class Promise>
inline constexpr bool handles_stopped_v =
    is_detected_v<return_stopped_t, Promise> or is_detected_v<unhandled_stopped_t, Promise>;

// A promise written for the standard takes a stop through unhandled_stopped().
template <class Promise, bool = std::is_void_v<Promise>>
inline constexpr bool stops_through_unhandled_stopped_v = false;

template <class Promise>
inline constexpr bool stops_through_unhandled_stopped_v<Promise, false> =
    not is_detected_v<return_stopped_t, Promise> and is_detected_v<unhandled_stopped_t, Promise>;

// Whether the awaited sender sees co2's stop token: the awaiting promise has one, and its
// environment does not give another.
template <class Promise, bool = std::is_void_v<Promise>>
inline constexpr bool adds_co2_token_v = false;

template <class Promise>
inline constexpr bool adds_co2_token_v<Promise, false> =
    not has_query_v<env_of_t<Promise const &>, get_stop_token_t> and is_detected_v<co2_get_stop_token_t, Promise>;

// The environment of the awaited sender's receiver. Promise is void for an awaiter made
// without the promise, which sees only co2's stop token.
template <class Promise, class = void>
struct await_env_of {
    using type = fwd_env_t<env_of_t<Promise const &>>;
};

template <class Promise>
struct await_env_of<Promise, std::enable_if_t<adds_co2_token_v<Promise>>> {
    using type = env<fwd_env_t<env_of_t<Promise const &>>, co2_token_env>;
};

template <>
struct await_env_of<void> {
    using type = co2_token_env;
};

template <class Promise>
using await_env_t = typename await_env_of<Promise>::type;

// The environment that what a promise's coroutine awaits sees, with the co2 stop token `token`
// points to when it adds one.
template <class Promise>
await_env_t<Promise> make_await_env(Promise const &promise, [[maybe_unused]] coro::stop_token const *token) noexcept {
    if constexpr (adds_co2_token_v<Promise>) {
        return detail::join_env_with([&promise] { return detail::get_fwd_env(promise); },
                                     [token] { return co2_token_env{token}; });
    } else {
        return detail::get_fwd_env(promise);
    }
}

// Errors travel as a co2::Error: an error code as itself, anything else, with exceptions,
// as an exception_ptr.
template <class E>
inline constexpr bool is_co2_error_v = std::is_convertible_v<E, ::co2::Error> or LEXEC_HAS_EXCEPTIONS;

// co2::Error holds no zero error code, which AS-EXCEPT-PTR still makes a system_error.
template <class E, std::enable_if_t<is_co2_error_v<E>, int> = 0>
::co2::Error to_co2_error(E &&error) noexcept {
    if constexpr (std::is_same_v<remove_cvref_t<E>, ::co2::Error>) {
        return static_cast<E &&>(error);
    } else if constexpr (std::is_convertible_v<E, std::error_code>) {
        std::error_code const code = static_cast<E &&>(error);
#if LEXEC_HAS_EXCEPTIONS
        if (not code) {
            return ::co2::Error{as_exception_ptr(code)};
        }
#endif
        return code;
    } else if constexpr (std::is_convertible_v<E, ::co2::Error>) {
        return static_cast<E &&>(error);
    } else {
#if LEXEC_HAS_EXCEPTIONS
        return ::co2::Error{as_exception_ptr(static_cast<E &&>(error))};
#endif
    }
}

template <class Promise, class E>
using take_awaited_error_t = decltype(std::declval<Promise &>().take_awaited_error(std::declval<E>()));

// A promise that takes an awaited operation's error with its type, as lexec::task's does: an
// error ends a co2 coroutine, which cannot catch it, so the promise keeps it and answers with
// the co2::Error that the coroutine then ends with.
template <class Promise, class E, bool = std::is_void_v<Promise>>
inline constexpr bool takes_awaited_error_v = false;

template <class Promise, class E>
inline constexpr bool takes_awaited_error_v<Promise, E, false> = is_detected_v<take_awaited_error_t, Promise, E>;

template <class Promise>
struct awaited_errors {
    template <class... Es>
    using all_reach_promise_t = std::bool_constant<((is_co2_error_v<Es> or takes_awaited_error_v<Promise, Es>) and ...)>;
};

// How an awaited operation's error ends the awaiting coroutine: through the promise that takes
// it, or as a co2::Error.
template <class Promise, class E>
::co2::Error hand_over_error([[maybe_unused]] Promise *const promise, E &&error) noexcept {
    if constexpr (takes_awaited_error_v<Promise, E>) {
        return promise->take_awaited_error(static_cast<E &&>(error));
    } else {
        return to_co2_error(static_cast<E &&>(error));
    }
}

enum class await_outcome : unsigned char { none, value, error, stopped };

// The awaitable whose operation this thread is starting, and where to record that the
// operation completed during start.
struct awaitable_start {
    void const *awaitable;
    bool *completed;
};

inline thread_local awaitable_start current_awaitable_start{nullptr, nullptr};

template <class Sndr, class Promise>
struct awaitable_receiver;

// co2's noexcept probe needs a complete awaiter type even for an unevaluated lookup, so a
// sender that cannot be awaited is diagnosed only when its awaitable is constructed.
template <class Sndr, class Promise, class = void>
struct sender_awaitable {
    template <class... Args>
    explicit sender_awaitable(Args &&...) {
        if constexpr (not is_sender_in_v<Sndr, await_env_t<Promise>>) {
            static_assert(dependent_false<Args...>, "lexec: the awaited sender's completion signatures cannot be "
                                                    "computed in the awaiting coroutine's environment");
        } else {
            static_assert(dependent_false<Args...>, "lexec: an awaited sender must have at most one value completion "
                                                    "signature");
        }
    }
};

// sender-awaitable: awaits a sender in a co2 coroutine. co2 moves an awaiter into the
// coroutine's frame, so until await_suspend this holds only the sender; there, at its final
// address, it connects the sender in the same storage.
//
// A sender that completes inside start, on the starting thread, does not suspend the
// coroutine, so loops over synchronous senders stay flat. Any other completion resumes the
// coroutine where it happens, even before start returns: co2 counts the coroutine as
// suspended before await_suspend, which then touches nothing but its own stack.
template <class Sndr, class Promise>
struct sender_awaitable<Sndr, Promise, std::void_t<single_sender_value_t<Sndr, await_env_t<Promise>>>> {
    using env_type = await_env_t<Promise>;
    using value_type = single_sender_value_t<Sndr, env_type>;
    using receiver = awaitable_receiver<Sndr, Promise>;
    using operation = connect_result_t<Sndr, receiver>;
    using completions = completion_signatures_of_t<Sndr, env_type>;

    // A sender may send the values of set_value_t(Vs...) as lvalues as well.
    template <class... Vs>
    using stores_nothrow = std::bool_constant<
        std::is_void_v<value_type> or (std::is_nothrow_constructible_v<value_type, Vs...> and
                                       std::is_nothrow_constructible_v<value_type, Vs &...> and
                                       std::is_nothrow_constructible_v<value_type, Vs const &...>)>;

    static constexpr bool can_stop = count_signatures_v<set_stopped_t, completions> != 0;
    static constexpr bool may_fail = count_signatures_v<set_error_t, completions> != 0 or
                                     (LEXEC_HAS_EXCEPTIONS and
                                      not gather_signatures_t<set_value_t, completions, stores_nothrow, all_of_t>::value);
    static constexpr bool needs_token = std::is_void_v<Promise> or adds_co2_token_v<Promise>;

    static constexpr bool stops_through_unhandled_stopped = stops_through_unhandled_stopped_v<Promise>;

    static_assert(gather_signatures_t<set_error_t, completions, type_identity_t,
                                      awaited_errors<Promise>::template all_reach_promise_t>::value,
                  "lexec: without exceptions, an awaited sender's errors must convert to co2::Error, as error codes do");

    template <class S, class P = Promise, std::enable_if_t<not std::is_void_v<P>, int> = 0,
              std::enable_if_t<std::is_constructible_v<Sndr, S>, int> = 0>
    sender_awaitable(S &&sndr, P &promise_) noexcept(std::is_nothrow_constructible_v<Sndr, S>)
        : promise(std::addressof(promise_)) {
        ::new (static_cast<void *>(storage)) Sndr(static_cast<S &&>(sndr));
        holds = holding::sender;
    }

    template <class S, class P = Promise, std::enable_if_t<std::is_void_v<P>, int> = 0,
              std::enable_if_t<std::is_constructible_v<Sndr, S>, int> = 0>
    explicit sender_awaitable(S &&sndr) noexcept(std::is_nothrow_constructible_v<Sndr, S>) {
        ::new (static_cast<void *>(storage)) Sndr(static_cast<S &&>(sndr));
        holds = holding::sender;
    }

    // co2 moves an awaiter only before its first await_suspend.
    sender_awaitable(sender_awaitable &&other) noexcept(std::is_nothrow_move_constructible_v<Sndr>)
        : promise(other.promise) {
        ::new (static_cast<void *>(storage)) Sndr(static_cast<Sndr &&>(other.sender()));
        holds = holding::sender;
    }

    sender_awaitable &operator=(sender_awaitable &&) = delete;

    ~sender_awaitable() {
        if (holds == holding::sender) {
            sender().~Sndr();
        } else if (holds == holding::operation) {
            op().~operation();
        }
        if (outcome == await_outcome::value) {
            if constexpr (not std::is_void_v<value_type>) {
                value().~value_type();
            }
        } else if constexpr (may_fail) {
            if (outcome == await_outcome::error) {
                error().~Error();
            }
        }
    }

    static constexpr bool await_ready() noexcept { return false; }

    // An awaitable made for a promise is awaited by that promise's coroutine, and a stop
    // reaches the promise through return_stopped() or, failing that, unhandled_stopped().
    // Made without the promise, it reports a stop through await_completion(): a wrapper such
    // as co2::asResult may take it there, and co2 otherwise requires return_stopped() of the
    // coroutine.
    template <class P>
    ::co2::coroutine_handle<> await_suspend(::co2::coroutine_handle<P> const awaiting) {
        static_assert(std::is_void_v<Promise> or std::is_same_v<P, Promise>,
                      "lexec: as_awaitable(sndr, p) is awaited in the coroutine whose promise is p");
        static_assert(std::is_void_v<Promise> or not can_stop or handles_stopped_v<Promise>,
                      "lexec: the awaited sender can complete with set_stopped, but the awaiting promise has neither "
                      "return_stopped() nor unhandled_stopped()");
        waiter = awaiting;
        if constexpr (needs_token) {
            token = coro::stop_token{::co2::detail::stopTokenOf(awaiting)};
        }
        auto sndr = static_cast<Sndr &&>(sender());
        sender().~Sndr();
        holds = holding::nothing;
        ::new (static_cast<void *>(storage)) operation(lexec::connect(static_cast<Sndr &&>(sndr), receiver{this}));
        holds = holding::operation;
        auto completed_inline = false;
        auto const outer = current_awaitable_start;
        current_awaitable_start = awaitable_start{this, &completed_inline};
        lexec::start(op());
        current_awaitable_start = outer;
        if (not completed_inline) {
            return ::co2::noop_coroutine();
        }
        if constexpr (stops_through_unhandled_stopped) {
            if (outcome == await_outcome::stopped) {
                return awaiting.promise().unhandled_stopped();
            }
        }
        return awaiting;
    }

    ::co2::Completion await_completion() noexcept {
        if (outcome == await_outcome::stopped) {
            return ::co2::Completion::stopped();
        }
        if constexpr (may_fail) {
            if (outcome == await_outcome::error) {
                return ::co2::Completion::error(static_cast<::co2::Error &&>(error()));
            }
        }
        return ::co2::Completion::value();
    }

    value_type await_resume() {
        if constexpr (may_fail) {
            if (outcome == await_outcome::error) {
                error().raise();
            }
        }
        if (outcome == await_outcome::stopped) {
#if LEXEC_HAS_EXCEPTIONS
            throw coro::stopped_error{};
#else
            std::terminate();
#endif
        }
        if constexpr (not std::is_void_v<value_type>) {
            return static_cast<value_type &&>(value());
        }
    }

    env_type receiver_env() const noexcept {
        if constexpr (std::is_void_v<Promise>) {
            return env_type{&token};
        } else if constexpr (adds_co2_token_v<Promise>) {
            return make_await_env(std::as_const(*promise), &token);
        } else {
            return make_await_env(std::as_const(*promise), nullptr);
        }
    }

    template <class... Vs>
    void complete_with_value(Vs &&...vs) noexcept {
        if constexpr (not std::is_void_v<value_type>) {
            if constexpr (std::is_nothrow_constructible_v<value_type, Vs...> or not LEXEC_HAS_EXCEPTIONS) {
                ::new (static_cast<void *>(result)) value_type(static_cast<Vs &&>(vs)...);
            } else {
                static_assert(may_fail, "lexec: the awaited sender sends values its completion signatures do not show");
#if LEXEC_HAS_EXCEPTIONS
                try {
                    ::new (static_cast<void *>(result)) value_type(static_cast<Vs &&>(vs)...);
                } catch (...) {
                    ::new (static_cast<void *>(result)) ::co2::Error(std::current_exception());
                    complete(await_outcome::error);
                    return;
                }
#endif
            }
        }
        complete(await_outcome::value);
    }

    template <class E>
    void complete_with_error(E &&e) noexcept {
        if constexpr (std::is_void_v<Promise>) {
            ::new (static_cast<void *>(result)) ::co2::Error(to_co2_error(static_cast<E &&>(e)));
        } else {
            ::new (static_cast<void *>(result)) ::co2::Error(hand_over_error(promise, static_cast<E &&>(e)));
        }
        complete(await_outcome::error);
    }

    // After resuming, nothing here is touched: the coroutine may destroy the awaitable. A
    // stop that reaches unhandled_stopped() resumes the handle it returns, never this
    // coroutine.
    void complete(await_outcome const kind) noexcept {
        outcome = kind;
        if (current_awaitable_start.awaitable == this) {
            *current_awaitable_start.completed = true;
            return;
        }
        if constexpr (stops_through_unhandled_stopped) {
            if (kind == await_outcome::stopped) {
                static_cast<::co2::coroutine_handle<>>(
                    ::co2::coroutine_handle<Promise>::from_address(waiter.address()).promise().unhandled_stopped())
                    .resume();
                return;
            }
        }
        waiter.resume();
    }

private:
    enum class holding : unsigned char { nothing, sender, operation };

    Sndr &sender() noexcept { return *std::launder(reinterpret_cast<Sndr *>(storage)); }
    operation &op() noexcept { return *std::launder(reinterpret_cast<operation *>(storage)); }
    ::co2::Error &error() noexcept { return *std::launder(reinterpret_cast<::co2::Error *>(result)); }

    template <class T = value_type>
    T &value() noexcept {
        return *std::launder(reinterpret_cast<T *>(result));
    }

    template <class T>
    static constexpr std::size_t size_of() noexcept {
        if constexpr (std::is_void_v<T>) {
            return 1;
        } else {
            return sizeof(T);
        }
    }

    template <class T>
    static constexpr std::size_t align_of() noexcept {
        if constexpr (std::is_void_v<T>) {
            return 1;
        } else {
            return alignof(T);
        }
    }

    struct no_promise {};
    struct no_token {};

    // Room for an error only when the sender can fail, or storing its value can throw, so
    // that awaiting such operations as schedule on a pool stays in co2's inline slot.
    static constexpr std::size_t error_size = may_fail ? sizeof(::co2::Error) : 1;
    static constexpr std::size_t error_align = may_fail ? alignof(::co2::Error) : 1;
    static constexpr std::size_t storage_size = sizeof(Sndr) > sizeof(operation) ? sizeof(Sndr) : sizeof(operation);
    static constexpr std::size_t storage_align = alignof(Sndr) > alignof(operation) ? alignof(Sndr) : alignof(operation);
    static constexpr std::size_t result_size = size_of<value_type>() > error_size ? size_of<value_type>() : error_size;
    static constexpr std::size_t result_align = align_of<value_type>() > error_align ? align_of<value_type>() : error_align;

    alignas(storage_align) unsigned char storage[storage_size];
    alignas(result_align) unsigned char result[result_size];
    ::co2::coroutine_handle<> waiter;
    LEXEC_NO_UNIQUE_ADDRESS std::conditional_t<std::is_void_v<Promise>, no_promise, Promise *> promise;
    LEXEC_NO_UNIQUE_ADDRESS std::conditional_t<needs_token, coro::stop_token, no_token> token;
    await_outcome outcome = await_outcome::none;
    holding holds = holding::nothing;
};

template <class Sndr, class Promise>
struct awaitable_receiver {
    using receiver_concept = receiver_t;

    template <class... Vs>
    void set_value(Vs &&...vs) && noexcept {
        awaitable->complete_with_value(static_cast<Vs &&>(vs)...);
    }

    template <class E>
    void set_error(E &&e) && noexcept {
        awaitable->complete_with_error(static_cast<E &&>(e));
    }

    void set_stopped() && noexcept { awaitable->complete(await_outcome::stopped); }

    await_env_t<Promise> get_env() const noexcept { return awaitable->receiver_env(); }

    sender_awaitable<Sndr, Promise> *awaitable;
};

template <class T>
inline constexpr bool is_sender_awaitable_v = false;

template <class Sndr, class Promise, class Enable>
inline constexpr bool is_sender_awaitable_v<sender_awaitable<Sndr, Promise, Enable>> = true;

// GET-AWAITER as co2 finds it, and whether that is an awaiter in Promise's coroutine.
template <class Expr>
using co2_awaiter_t = decltype(::co2::detail::getAwaiter(std::declval<Expr>()));

template <class Awaiter>
using await_ready_t = decltype(static_cast<bool>(std::declval<Awaiter &>().await_ready()));

template <class Awaiter, class Promise>
using await_suspend_t = decltype(std::declval<Awaiter &>().await_suspend(std::declval<::co2::coroutine_handle<Promise>>()));

template <class Awaiter>
using await_resume_t = decltype(std::declval<Awaiter &>().await_resume());

template <class Awaiter, class Promise>
inline constexpr bool is_co2_awaiter_v = is_detected_v<await_ready_t, Awaiter> and
                                         is_detected_v<await_suspend_t, Awaiter, Promise> and
                                         is_detected_v<await_resume_t, Awaiter>;

// An awaiter that is not the one the co2 bridge makes of a lexec sender: as_awaitable awaits
// those as senders, in the awaiting promise's environment.
template <class Expr, class Promise, class = void>
inline constexpr bool is_awaiter_for_v = false;

template <class Expr, class Promise>
inline constexpr bool is_awaiter_for_v<Expr, Promise, std::void_t<co2_awaiter_t<Expr>>> =
    is_co2_awaiter_v<remove_cvref_t<co2_awaiter_t<Expr>>, Promise> and
    not is_sender_awaitable_v<remove_cvref_t<co2_awaiter_t<Expr>>>;

template <class Expr, class Promise>
using as_awaitable_member_t = decltype(std::declval<Expr>().as_awaitable(std::declval<Promise &>()));

template <class Sndr>
using await_completion_adaptor_t = decltype(get_await_completion_adaptor(lexec::get_env(std::declval<Sndr const &>())));

template <class Sndr>
using adapted_for_await_t =
    decltype(std::declval<std::decay_t<await_completion_adaptor_t<Sndr>> &>()(std::declval<Sndr>()));

// adapt-for-await-completion: the sender its attributes' adaptor makes of it, if any.
template <class Sndr>
constexpr decltype(auto) adapt_for_await_completion(Sndr &&sndr) {
    if constexpr (is_detected_v<adapted_for_await_t, Sndr>) {
        auto adaptor = get_await_completion_adaptor(lexec::get_env(sndr));
        return adaptor(static_cast<Sndr &&>(sndr));
    } else {
        return static_cast<Sndr &&>(sndr);
    }
}

template <class Expr, class Promise>
inline constexpr bool is_awaitable_sender_v = is_sender_in_v<Expr, await_env_t<Promise>> and
                                              is_detected_v<single_sender_value_t, Expr, await_env_t<Promise>>;

template <class Expr, class Promise>
using prepared_for_await_t = decltype(adapt_for_await_completion(
    lexec::transform_sender(std::declval<Expr>(), lexec::get_env(std::declval<Promise const &>()))));

} // namespace detail

// as_awaitable(expr, p) makes expr awaitable in the co2 coroutine whose promise is p
// ([exec.as.awaitable]): through expr.as_awaitable(p); a sender prepared for awaiting with
// transform_sender and adapt-for-await-completion, through its as_awaitable(p); expr itself
// if it is an awaiter; an awaiter of that sender; or else expr itself.
struct as_awaitable_t {
    template <class Expr, class Promise>
    constexpr decltype(auto) operator()(Expr &&expr, Promise &promise) const {
        if constexpr (detail::is_detected_v<detail::as_awaitable_member_t, Expr, Promise>) {
            return static_cast<Expr &&>(expr).as_awaitable(promise);
        } else if constexpr (detail::is_awaitable_sender_v<Expr, Promise>) {
            using prepared = detail::prepared_for_await_t<Expr, Promise>;
            if constexpr (detail::is_detected_v<detail::as_awaitable_member_t, prepared, Promise>) {
                return prepare(static_cast<Expr &&>(expr), promise).as_awaitable(promise);
            } else if constexpr (detail::is_awaiter_for_v<Expr, Promise>) {
                return static_cast<Expr &&>(expr);
            } else {
                return detail::sender_awaitable<detail::remove_cvref_t<prepared>, Promise>{
                    prepare(static_cast<Expr &&>(expr), promise), promise};
            }
        } else {
            return static_cast<Expr &&>(expr);
        }
    }

private:
    // A value: the transformed sender may be a temporary of this function. An lvalue sender
    // is copied, as the awaitable holds its sender until it connects it.
    template <class Expr, class Promise>
    static constexpr auto prepare(Expr &&expr, Promise const &promise)
        -> detail::remove_cvref_t<detail::prepared_for_await_t<Expr, Promise>> {
        return detail::adapt_for_await_completion(lexec::transform_sender(static_cast<Expr &&>(expr), lexec::get_env(promise)));
    }
};

inline constexpr as_awaitable_t as_awaitable{};

} // namespace lexec

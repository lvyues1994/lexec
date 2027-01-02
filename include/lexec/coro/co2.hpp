#pragma once

// The bridge between lexec and co2, the C++14 stackless coroutine library
// (https://github.com/lvyues1994/coro). The bridge needs co2's completion channels
// and exceptions. In any co2 coroutine, such as a co2::Task:
//
//   CO2_AWAIT_SET(value, lexec::just(1));                 // any lexec sender
//   CO2_AWAIT(lexec::schedule(pool.get_scheduler()));     // resumes on the pool
//   CO2_AWAIT(lexec::coro::as_awaitable(other_sender));   // a sender from elsewhere
//
// Awaited this way, a sender sees only the coroutine's co2 stop token. A promise that
// derives from lexec::with_awaitable_senders (lexec/coro/with_awaitable_senders.hpp)
// awaits senders in its own environment instead. In sender code:
//
//   lexec::sync_wait(lexec::coro::as_sender(make_task()));
//   lexec::schedule(lexec::coro::scheduler{co2_pool});
//
// A stopped completion travels in either direction without throwing. co2::syncWait
// returns an empty optional for a stopped Task.

#include <lexec/core/completion_signatures.hpp>
#include <lexec/core/completion_tags.hpp>
#include <lexec/core/env.hpp>
#include <lexec/core/operation_state.hpp>
#include <lexec/core/queries.hpp>
#include <lexec/core/receiver.hpp>
#include <lexec/core/scheduler.hpp>
#include <lexec/core/sender.hpp>
#include <lexec/detail/config.hpp>
#include <lexec/detail/exception_ptr.hpp>
#include <lexec/coro/as_awaitable.hpp>
#include <lexec/coro/stop_token.hpp>
#include <lexec/detail/meta.hpp>
#include <lexec/stop_token.hpp>

#include <co2/completion.hpp>
#include <co2/coroutine_handle.hpp>
#include <co2/env.hpp>
#include <co2/error.hpp>
#include <co2/scheduler.hpp>
#include <co2/stop_token.hpp>
#include <co2/task.hpp>

#include <cstddef>
#include <exception>
#include <new>
#include <tuple>
#include <type_traits>
#include <utility>

#if not LEXEC_HAS_EXCEPTIONS
#error "lexec's co2 bridge needs exceptions"
#endif

namespace lexec::coro {

namespace detail {

using lexec::detail::type_list;

// A handwritten co2 frame: the target of a Task's final transfer, or the handle a co2
// scheduler resumes. Resuming it calls fn(owner) and hands control back.
struct resumable_frame {
    template <class Owner, void (*Fn)(Owner &) noexcept>
    static resumable_frame make(Owner &owner) noexcept {
        return resumable_frame{{&::co2::detail::noopDestroy, &step<Owner, Fn>, ::co2::detail::FrameState::suspended},
                               &owner};
    }

    ::co2::coroutine_handle<> handle() noexcept { return ::co2::coroutine_handle<>::from_address(&header); }

    template <class Owner, void (*Fn)(Owner &) noexcept>
    static ::co2::detail::FrameHeader *step(::co2::detail::FrameHeader *const header) {
        static_assert(std::is_standard_layout_v<resumable_frame>, "a co2 frame must be standard-layout");
        Fn(*static_cast<Owner *>(reinterpret_cast<resumable_frame *>(header)->owner));
        return nullptr;
    }

    ::co2::detail::FrameHeader header;
    void *owner;
};

// The receiver's stop requests as a co2 stop token: its own token when that is co2's, an
// empty one when it cannot stop, and otherwise the token of a co2 stop_source, allocated
// when the operation starts, that a callback on the receiver's token asks to stop.
template <class Rcvr>
struct stop_forwarding {
    using receiver_token = stop_token_of_t<env_of_t<Rcvr>>;
    static constexpr bool forwards =
        not std::is_same_v<receiver_token, stop_token> and not is_unstoppable_token_v<receiver_token>;

    struct forward_stop {
        void operator()() noexcept { source->request_stop(); }

        ::co2::stop_source *source;
    };

    using forward_callback = stop_callback_for_t<receiver_token, forward_stop>;

    stop_forwarding() noexcept {}
    stop_forwarding(stop_forwarding &&) = delete;
    ~stop_forwarding() { reset(); }

    // Forwarding allocates, which may throw; reset() then undoes what was made.
    ::co2::stop_token open(Rcvr const &rcvr) {
        if constexpr (std::is_same_v<receiver_token, stop_token>) {
            return lexec::get_stop_token(lexec::get_env(rcvr)).token;
        } else if constexpr (forwards) {
            auto const token = lexec::get_stop_token(lexec::get_env(rcvr));
            if (not token.stop_possible()) {
                return {};
            }
            ::new (static_cast<void *>(source_storage)) ::co2::stop_source();
            bridged = true;
            ::new (static_cast<void *>(callback_storage)) forward_callback(token, forward_stop{&source()});
            callback_alive = true;
            return source().get_token();
        } else {
            static_cast<void>(rcvr);
            return {};
        }
    }

    // The receiver's stop requests stop reaching the operation before the receiver completes.
    void close() noexcept {
        if constexpr (forwards) {
            if (callback_alive) {
                callback_alive = false;
                callback().~forward_callback();
            }
        }
    }

    void reset() noexcept {
        if constexpr (forwards) {
            close();
            if (bridged) {
                bridged = false;
                source().~stop_source();
            }
        }
    }

private:
    ::co2::stop_source &source() noexcept { return *std::launder(reinterpret_cast<::co2::stop_source *>(source_storage)); }
    forward_callback &callback() noexcept {
        return *std::launder(reinterpret_cast<forward_callback *>(callback_storage));
    }

    alignas(::co2::stop_source) unsigned char source_storage[forwards ? sizeof(::co2::stop_source) : 1];
    alignas(forward_callback) unsigned char callback_storage[forwards ? sizeof(forward_callback) : 1];
    bool bridged = false;
    bool callback_alive = false;
};

// An error a co2 operation ended with, as lexec reports it: the exception, or the error code
// as a system_error.
inline std::exception_ptr exception_of(::co2::Error const &error) noexcept {
    auto exception = error.exception();
    if (exception) {
        return exception;
    }
    return lexec::detail::as_exception_ptr(error.code());
}

// A co2 Task run as an operation. Its final transfer resumes a handwritten frame
// embedded in the operation, so the continuation needs no allocation.
template <class T, class Rcvr>
struct task_operation {
    using operation_state_concept = operation_state_t;

    task_operation(::co2::Task<T> &&task_, Rcvr &&rcvr_) noexcept(std::is_nothrow_move_constructible_v<Rcvr>)
        : task(static_cast<::co2::Task<T> &&>(task_)), rcvr(static_cast<Rcvr &&>(rcvr_)),
          frame(resumable_frame::make<task_operation, &task_operation::finish>(*this)) {}

    task_operation(task_operation &&) = delete;

    void start() & noexcept {
        auto root = ::co2::stop_token{};
        try {
            root = stop.open(rcvr);
        } catch (...) {
            stop.reset();
            lexec::set_error(static_cast<Rcvr &&>(rcvr), std::current_exception());
            return;
        }
        // Starting the Task may transfer to finish and destroy this operation inline.
        ::co2::detail::TaskAccess::start(task, frame.handle(), static_cast<::co2::stop_token &&>(root));
    }

private:
    // Runs when the Task transfers to the frame at its final suspend point.
    static void finish(task_operation &self) noexcept {
        self.stop.close();
        // completionOf consumes an error or a stop. Only a value may be taken below.
        auto const completion = ::co2::detail::TaskAccess::completionOf(self.task);
        if (completion.isStopped()) {
            lexec::set_stopped(static_cast<Rcvr &&>(self.rcvr));
            return;
        }
        if (completion.hasError()) {
            auto const &error = completion.error();
            auto exception = error.exception();
            if (not exception) {
                // A stopped_error thrown by the code's message() is not a legacy stop.
                lexec::set_error(static_cast<Rcvr &&>(self.rcvr), lexec::detail::as_exception_ptr(error.code()));
                return;
            }
            try {
                std::rethrow_exception(exception);
            } catch (stopped_error const &) {
                lexec::set_stopped(static_cast<Rcvr &&>(self.rcvr));
            } catch (...) {
                lexec::set_error(static_cast<Rcvr &&>(self.rcvr), static_cast<std::exception_ptr &&>(exception));
            }
            return;
        }
        if constexpr (std::is_void_v<T>) {
            ::co2::detail::TaskAccess::takeResult(self.task);
            lexec::set_value(static_cast<Rcvr &&>(self.rcvr));
        } else {
            // Taking the value moves it, which may throw.
            try {
                self.send_value(::co2::detail::TaskAccess::takeResult(self.task));
            } catch (...) {
                lexec::set_error(static_cast<Rcvr &&>(self.rcvr), std::current_exception());
            }
        }
    }

    template <class V>
    void send_value(V &&v) noexcept {
        lexec::set_value(static_cast<Rcvr &&>(rcvr), static_cast<V &&>(v));
    }

    ::co2::Task<T> task;
    Rcvr rcvr;
    resumable_frame frame;
    stop_forwarding<Rcvr> stop;
};

template <class Op, class Rcvr>
struct awaitable_promise;

// A co2 awaitable run as an operation. It is awaited from a handwritten frame whose promise
// plays connect-awaitable-promise ([exec.connect]): there the awaiter finds the receiver's
// environment, co2's stop token and, if written for the standard, where a stop goes.
template <class Awaitable, class Rcvr>
struct awaitable_operation {
    using operation_state_concept = operation_state_t;
    using promise_type = awaitable_promise<awaitable_operation, Rcvr>;
    using awaiter_type = ::co2::detail::AwaiterOf<Awaitable>;
    using result_type = decltype(std::declval<awaiter_type &>().await_resume());

    awaitable_operation(Awaitable &&awaitable_, Rcvr &&rcvr_) noexcept(
        std::is_nothrow_move_constructible_v<Awaitable> and std::is_nothrow_move_constructible_v<Rcvr>)
        : rcvr(static_cast<Rcvr &&>(rcvr_)), awaitable(static_cast<Awaitable &&>(awaitable_)) {
        frame.header = ::co2::detail::FrameHeader{&::co2::detail::noopDestroy, &step, ::co2::detail::FrameState::suspended};
        ::new (frame.promise.address()) promise_type{this, {}};
    }

    awaitable_operation(awaitable_operation &&) = delete;

    ~awaitable_operation() {
        if (awaiter_alive) {
            awaiter().~awaiter_type();
        }
        frame.promise.get().~promise_type();
    }

    void start() & noexcept {
        try {
            frame.promise.get().token = stop.open(rcvr);
            ::new (static_cast<void *>(awaiter_storage))
                awaiter_type(::co2::detail::getAwaiter(static_cast<Awaitable &&>(awaitable)));
        } catch (...) {
            stop.reset();
            lexec::set_error(static_cast<Rcvr &&>(rcvr), std::current_exception());
            return;
        }
        awaiter_alive = true;
        auto suspended = false;
        ::co2::detail::FrameHeader *next = nullptr;
        try {
            if (not awaiter().await_ready()) {
                auto const outcome = ::co2::detail::suspendWith(awaiter(), handle());
                suspended = outcome.suspended;
                next = outcome.next;
            }
        } catch (...) {
            // The exception from await_suspend is the await's result ([expr.await]).
            stop.close();
            lexec::set_error(static_cast<Rcvr &&>(rcvr), std::current_exception());
            return;
        }
        if (not suspended) {
            complete();
            return;
        }
        // The operation may already have completed: only the transfer target is touched.
        if (next != nullptr) {
            ::co2::coroutine_handle<>::from_address(next).resume();
        }
    }

    // After the awaiter resumes the frame, or at once when it does not suspend.
    void complete() noexcept {
        stop.close();
        if constexpr (::co2::detail::HasAwaitCompletion<awaiter_type>::type::value) {
            auto completion = awaiter().await_completion();
            if (completion.isStopped()) {
                lexec::set_stopped(static_cast<Rcvr &&>(rcvr));
                return;
            }
            if (completion.hasError()) {
                lexec::set_error(static_cast<Rcvr &&>(rcvr), exception_of(completion.error()));
                return;
            }
        }
        try {
            if constexpr (std::is_void_v<result_type>) {
                awaiter().await_resume();
                lexec::set_value(static_cast<Rcvr &&>(rcvr));
            } else {
                send_value(awaiter().await_resume());
            }
        } catch (...) {
            lexec::set_error(static_cast<Rcvr &&>(rcvr), std::current_exception());
        }
    }

    // unhandled_stopped: a stop reported by an awaiter written for the standard. The frame
    // is not resumed.
    void complete_stopped() noexcept {
        stop.close();
        lexec::set_stopped(static_cast<Rcvr &&>(rcvr));
    }

    Rcvr rcvr;

private:
    static ::co2::detail::FrameHeader *step(::co2::detail::FrameHeader *const header) {
        ::co2::detail::promiseOf<promise_type>(header).op->complete();
        return nullptr;
    }

    template <class V>
    void send_value(V &&value) noexcept {
        lexec::set_value(static_cast<Rcvr &&>(rcvr), static_cast<V &&>(value));
    }

    ::co2::coroutine_handle<promise_type> handle() noexcept {
        return ::co2::coroutine_handle<promise_type>::from_address(&frame.header);
    }

    awaiter_type &awaiter() noexcept { return *std::launder(reinterpret_cast<awaiter_type *>(awaiter_storage)); }

    ::co2::detail::FramePrefix<promise_type> frame;
    Awaitable awaitable;
    alignas(awaiter_type) unsigned char awaiter_storage[sizeof(awaiter_type)];
    bool awaiter_alive = false;
    stop_forwarding<Rcvr> stop;
};

template <class Op, class Rcvr>
struct awaitable_promise {
    lexec::detail::fwd_env_t<env_of_t<Rcvr>> get_env() const noexcept { return lexec::detail::get_fwd_env(op->rcvr); }

    ::co2::stop_token get_stop_token() const noexcept { return token; }

    ::co2::coroutine_handle<> unhandled_stopped() noexcept {
        op->complete_stopped();
        return ::co2::noop_coroutine();
    }

    Op *op;
    ::co2::stop_token token;
};

template <class Result>
struct awaited_value_completion {
    using type = completion_signatures<set_value_t(Result)>;
};

template <>
struct awaited_value_completion<void> {
    using type = completion_signatures<set_value_t()>;
};

template <class Awaitable>
using awaitable_result_t = decltype(std::declval<::co2::detail::AwaiterOf<Awaitable> &>().await_resume());

template <class Awaitable>
using awaitable_ready_t = decltype(static_cast<bool>(std::declval<::co2::detail::AwaiterOf<Awaitable> &>().await_ready()));

template <class T>
inline constexpr bool is_co2_task_v = false;

template <class T>
inline constexpr bool is_co2_task_v<::co2::Task<T>> = true;

// Any co2 awaitable but a lexec sender, which needs no adapting, or a Task, which has its own.
template <class Awaitable>
inline constexpr bool is_sender_awaitable_by_co2_v =
    not is_sender_v<Awaitable> and not is_co2_task_v<Awaitable> and
    lexec::detail::is_detected_v<awaitable_ready_t, Awaitable> and
    lexec::detail::is_detected_v<awaitable_result_t, Awaitable>;

template <class T>
struct task_value_completion {
    using type = completion_signatures<set_value_t(T)>;
};

template <>
struct task_value_completion<void> {
    using type = completion_signatures<set_value_t()>;
};

} // namespace detail

// A co2 Task as a sender: starting it starts the Task, which then runs wherever it
// schedules itself. A stopped Task or a legacy stopped_error completes with set_stopped.
// The receiver's stop requests reach the Task's token.
template <class T>
struct task_sender {
    using sender_concept = sender_t;
    using completion_signatures =
        lexec::detail::concat_t<typename detail::task_value_completion<T>::type,
                                lexec::completion_signatures<set_error_t(std::exception_ptr), set_stopped_t()>>;

    template <class Rcvr>
    detail::task_operation<T, Rcvr> connect(Rcvr rcvr) && noexcept(std::is_nothrow_move_constructible_v<Rcvr>) {
        return {static_cast<::co2::Task<T> &&>(task), static_cast<Rcvr &&>(rcvr)};
    }

    ::co2::Task<T> task;
};

template <class T>
task_sender<T> as_sender(::co2::Task<T> task) noexcept {
    return task_sender<T>{static_cast<::co2::Task<T> &&>(task)};
}

// Any other co2 awaitable as a sender, as [exec.connect] makes one of an awaitable: starting
// it awaits the awaitable, whose result, error or stop completes the receiver. The awaiter
// sees the receiver's environment and, through co2's protocol, its stop requests.
template <class Awaitable>
struct awaitable_sender {
    using sender_concept = sender_t;
    using completion_signatures = lexec::detail::concat_t<
        typename detail::awaited_value_completion<detail::awaitable_result_t<Awaitable>>::type,
        lexec::completion_signatures<set_error_t(std::exception_ptr), set_stopped_t()>>;

    template <class Rcvr>
    detail::awaitable_operation<Awaitable, Rcvr> connect(Rcvr rcvr) && noexcept(
        std::is_nothrow_move_constructible_v<Awaitable> and std::is_nothrow_move_constructible_v<Rcvr>) {
        return {static_cast<Awaitable &&>(awaitable), static_cast<Rcvr &&>(rcvr)};
    }

    Awaitable awaitable;
};

template <class Awaitable, std::enable_if_t<detail::is_sender_awaitable_by_co2_v<std::decay_t<Awaitable>>, int> = 0>
awaitable_sender<std::decay_t<Awaitable>> as_sender(Awaitable &&awaitable) noexcept(
    std::is_nothrow_constructible_v<std::decay_t<Awaitable>, Awaitable>) {
    return awaitable_sender<std::decay_t<Awaitable>>{static_cast<Awaitable &&>(awaitable)};
}

// Awaits any sender in any co2 coroutine, seeing only its co2 stop token; lexec's own
// senders are awaitable this way directly. A promise deriving from with_awaitable_senders
// awaits senders in its own environment instead, through lexec::as_awaitable.
template <class Sndr, std::enable_if_t<is_sender_v<Sndr>, int> = 0>
lexec::detail::sender_awaitable<std::decay_t<Sndr>, void> as_awaitable(Sndr &&sndr) noexcept(
    std::is_nothrow_constructible_v<std::decay_t<Sndr>, Sndr>) {
    return lexec::detail::sender_awaitable<std::decay_t<Sndr>, void>{static_cast<Sndr &&>(sndr)};
}

class scheduler;

namespace detail {

template <class Rcvr>
struct schedule_operation {
    using operation_state_concept = operation_state_t;

    schedule_operation(::co2::Scheduler *const target_, Rcvr &&rcvr_) noexcept(std::is_nothrow_move_constructible_v<Rcvr>)
        : target(target_), rcvr(static_cast<Rcvr &&>(rcvr_)),
          frame(resumable_frame::make<schedule_operation, &schedule_operation::run>(*this)) {}

    schedule_operation(schedule_operation &&) = delete;

    void start() & noexcept { target->schedule(frame.handle()); }

private:
    static void run(schedule_operation &self) noexcept { lexec::detail::complete_schedule(self.rcvr); }

    ::co2::Scheduler *target;
    Rcvr rcvr;
    resumable_frame frame;
};

struct schedule_attrs {
    template <class Tag, class... Env, std::enable_if_t<lexec::detail::is_one_of_v<Tag, set_value_t, set_stopped_t>, int> = 0>
    coro::scheduler query(get_completion_scheduler_t<Tag>, Env const &...) const noexcept;

    ::co2::Scheduler *target;
};

// Scheduling on a co2 scheduler cannot fail, as on a run_loop (LWG 4476), so a task can start
// on one.
struct schedule_sender {
    using sender_concept = sender_t;

    template <class Self, class... Env>
    static auto get_completion_signatures() -> lexec::detail::infallible_schedule_completions_t<Env...>;

    template <class Rcvr>
    schedule_operation<Rcvr> connect(Rcvr rcvr) const noexcept(std::is_nothrow_move_constructible_v<Rcvr>) {
        return {target, static_cast<Rcvr &&>(rcvr)};
    }

    schedule_attrs get_env() const noexcept { return {target}; }

    ::co2::Scheduler *target;
};

} // namespace detail

// A co2 Scheduler, such as co2::ThreadPool or co2::ManualExecutor, as a lexec scheduler.
// Scheduling queues a frame embedded in the operation, so it never allocates.
class scheduler {
public:
    using scheduler_concept = scheduler_t;

    explicit scheduler(::co2::Scheduler &target_) noexcept : target(&target_) {}

    detail::schedule_sender schedule() const noexcept { return {target}; }

    friend bool operator==(scheduler const lhs, scheduler const rhs) noexcept { return lhs.target == rhs.target; }
    friend bool operator!=(scheduler const lhs, scheduler const rhs) noexcept { return lhs.target != rhs.target; }

private:
    ::co2::Scheduler *target;
};

template <class Tag, class... Env, std::enable_if_t<lexec::detail::is_one_of_v<Tag, set_value_t, set_stopped_t>, int>>
coro::scheduler detail::schedule_attrs::query(get_completion_scheduler_t<Tag>, Env const &...) const noexcept {
    return coro::scheduler{*target};
}

} // namespace lexec::coro

namespace lexec {

// Keep the bridge independent of the algorithm, scheduler and type-erasure headers.
template <class, class> class any_sender;

namespace detail {

struct inline_sender;
struct pool_sender;
struct run_loop_sender;
struct trampoline_sender;
template <class, class, class...> struct basic_sender;
template <class, class> struct any_schedule_sender;
template <class, class> struct associate_sender;
template <class> struct backend_sender;
template <class> struct future_sender;
template <class> struct join_sender;
template <class> struct stop_when_sender;
template <class, bool, bool, class, class, class> struct backend_bulk_sender;
template <bool, class, class, class> struct pool_bulk_sender;

// Match the outer type, not just is_sender_v: ADL also finds us for a foreign
// sender<decltype(lexec::just(1))>, whose own operator_co_await must win.
template <class Sndr>
inline constexpr bool enable_co2_adl_v =
    is_one_of_v<Sndr, inline_sender, pool_sender, run_loop_sender, trampoline_sender,
                coro::detail::schedule_sender>;
template <class... Ts> inline constexpr bool enable_co2_adl_v<basic_sender<Ts...>> = true;
template <class... Ts> inline constexpr bool enable_co2_adl_v<any_sender<Ts...>> = true;
template <class... Ts> inline constexpr bool enable_co2_adl_v<any_schedule_sender<Ts...>> = true;
template <class... Ts> inline constexpr bool enable_co2_adl_v<associate_sender<Ts...>> = true;
template <class T> inline constexpr bool enable_co2_adl_v<backend_sender<T>> = true;
template <class T> inline constexpr bool enable_co2_adl_v<future_sender<T>> = true;
template <class T> inline constexpr bool enable_co2_adl_v<join_sender<T>> = true;
template <class T> inline constexpr bool enable_co2_adl_v<stop_when_sender<T>> = true;
template <class S, bool C, bool P, class... Ts> inline constexpr bool enable_co2_adl_v<backend_bulk_sender<S, C, P, Ts...>> = true;
template <bool C, class... Ts> inline constexpr bool enable_co2_adl_v<pool_bulk_sender<C, Ts...>> = true;
template <class T> inline constexpr bool enable_co2_adl_v<coro::task_sender<T>> = true;
template <class A> inline constexpr bool enable_co2_adl_v<coro::awaitable_sender<A>> = true;

template <class Sndr, std::enable_if_t<enable_co2_adl_v<remove_cvref_t<Sndr>>, int> = 0>
auto operator_co_await(Sndr &&sndr) noexcept(std::is_nothrow_constructible_v<std::decay_t<Sndr>, Sndr>)
    -> decltype(coro::as_awaitable(static_cast<Sndr &&>(sndr))) {
    return coro::as_awaitable(static_cast<Sndr &&>(sndr));
}

} // namespace detail

// A sender and its template arguments can associate several of these namespaces.
// Expose the same function in each so co2's ADL sees only one candidate.
using detail::operator_co_await;
namespace coro {
using lexec::detail::operator_co_await;
namespace detail {
using lexec::detail::operator_co_await;
} // namespace detail
} // namespace coro

} // namespace lexec

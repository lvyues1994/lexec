#include "../support/test_receivers.hpp"
#include "../support/test_senders.hpp"

#include <lexec/any_sender_of.hpp>
#include <lexec/coro/co2.hpp>
#include <lexec/execution.hpp>

#include <co2/co2.hpp>

#include <doctest/doctest.h>

#include <atomic>
#include <exception>
#include <memory>
#include <ostream>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <tuple>
#include <type_traits>
#include <utility>

namespace {

using lexec::completion_signatures;
using lexec::set_error_t;
using lexec::set_stopped_t;
using lexec::set_value_t;

struct add_one {
    int operator()(int const v) const noexcept { return v + 1; }
};

struct current_thread {
    std::thread::id operator()() const noexcept { return std::this_thread::get_id(); }
};

using awaiter_for_just = lexec::detail::sender_awaitable<decltype(lexec::just(1)), void>;
// Looking up an awaiter type must not instantiate its value storage yet.
using alternatives = decltype(lexec::when_any(lexec::just(1), lexec::just(2.0)));
static_assert(std::is_same_v<co2::detail::AwaiterOf<alternatives>, lexec::detail::sender_awaitable<alternatives, void>>);
static_assert(std::is_same_v<awaiter_for_just::value_type, int>);
static_assert(std::is_same_v<lexec::detail::sender_awaitable<decltype(lexec::just()), void>::value_type, void>);
static_assert(std::is_same_v<lexec::detail::sender_awaitable<decltype(lexec::just(1, 2.5)), void>::value_type,
                             std::tuple<int, double>>);
static_assert(lexec::is_stoppable_token_v<lexec::coro::stop_token>);

// co2 finds the bridge's awaiter for a lexec sender, but lexec::as_awaitable awaits the
// sender in the promise's environment instead.
struct env_promise {
    lexec::env<> get_env() const noexcept { return {}; }
};
static_assert(std::is_same_v<decltype(lexec::as_awaitable(lexec::just(1), std::declval<env_promise &>())),
                             lexec::detail::sender_awaitable<decltype(lexec::just(1)), env_promise>>);
static_assert(lexec::is_scheduler_v<lexec::coro::scheduler>);
static_assert(lexec::detail::is_infallible_scheduler_v<lexec::coro::scheduler, lexec::env<>>);
static_assert(lexec::is_dependent_sender_v<decltype(lexec::schedule(std::declval<lexec::coro::scheduler>()))>);
static_assert(std::is_same_v<lexec::completion_signatures_of_t<lexec::coro::task_sender<int>>,
                             completion_signatures<set_value_t(int), set_error_t(std::exception_ptr), set_stopped_t()>>);

auto await_value() CO2_BEG(co2::Task<int>, (), int value{};) {
    CO2_AWAIT_SET(value, lexec::just(41) | lexec::then(add_one{}));
    CO2_RETURN(value);
}
CO2_END

template <class Sndr>
auto await_int(Sndr sndr) CO2_BEG(co2::Task<int>, (sndr), int value{};) {
    CO2_AWAIT_SET(value, std::move(sndr));
    CO2_RETURN(value);
}
CO2_END

namespace third_party {

template <class... Tags>
struct sender : lexec_test::value_or_stopped_sender {};

// A forwarding-reference fallback would beat this overload for an rvalue.
template <class... Tags>
auto operator_co_await(sender<Tags...> const &) {
    return await_value();
}

} // namespace third_party

auto await_nothing() CO2_BEG(co2::Task<int>, ()) {
    CO2_AWAIT(lexec::just());
    CO2_RETURN(7);
}
CO2_END

auto await_values() CO2_BEG((co2::Task<std::tuple<int, double>>), (), std::tuple<int, double> values;) {
    CO2_AWAIT_SET(values, lexec::just(1, 2.5));
    CO2_RETURN(values);
}
CO2_END

auto await_exception() CO2_BEG(co2::Task<int>, ()) {
    CO2_AWAIT(lexec::just_error(std::make_exception_ptr(std::runtime_error{"sender"})));
    CO2_RETURN(0);
}
CO2_END

auto await_error_code() CO2_BEG(co2::Task<int>, ()) {
    CO2_AWAIT(lexec::just_error(std::make_error_code(std::errc::invalid_argument)));
    CO2_RETURN(0);
}
CO2_END

auto await_int_error() CO2_BEG(co2::Task<int>, ()) {
    CO2_AWAIT(lexec::just_error(5));
    CO2_RETURN(0);
}
CO2_END

struct throwing_category final : std::error_category {
    char const *name() const noexcept override { return "throwing"; }
    std::string message(int) const override { throw std::logic_error{"message"}; }
};

struct stopped_message_category final : std::error_category {
    char const *name() const noexcept override { return "stopped_message"; }
    std::string message(int) const override { throw lexec::coro::stopped_error{}; }
};

struct ref_error_sender {
    struct error {
        error() = default;
        error(error const &) { throw std::runtime_error{"copy"}; }
    };

    using sender_concept = lexec::sender_t;
    using completion_signatures = lexec::completion_signatures<set_error_t(error const &)>;

    template <class Rcvr>
    struct operation {
        using operation_state_concept = lexec::operation_state_t;

        ~operation() { ++destroyed; }
        void start() & noexcept {
            auto const e = error{};
            lexec::set_error(std::move(rcvr), e);
        }

        Rcvr rcvr;
        int &destroyed;
    };

    template <class Rcvr>
    operation<Rcvr> connect(Rcvr rcvr) const noexcept {
        return {std::move(rcvr), destroyed};
    }

    int &destroyed;
};

template <class Sndr>
auto await_error(Sndr sndr) CO2_BEG(co2::Task<>, (sndr)) {
    CO2_AWAIT(lexec::coro::as_awaitable(std::move(sndr)));
}
CO2_END

auto await_stopped() CO2_BEG(co2::Task<>, ()) {
    CO2_AWAIT(lexec::just_stopped());
}
CO2_END

auto native_hop(co2::Scheduler &sch) CO2_BEG(co2::Task<int>, (sch)) {
    CO2_AWAIT(co2::scheduleOn(sch));
    CO2_RETURN(42);
}
CO2_END

auto native_error(std::error_code code, co2::Scheduler *sch = nullptr) CO2_BEG(co2::Task<>, (code, sch)) {
    if (sch) {
        CO2_AWAIT(co2::scheduleOn(*sch));
    }
    CO2_AWAIT(co2::just_error(code));
}
CO2_END

auto await_many(int count) CO2_BEG(co2::Task<int>, (count), int i{}; int sum{}; int one{};) {
    for (i = 0; i < count; ++i) {
        CO2_AWAIT_SET(one, lexec::just(1));
        sum += one;
    }
    CO2_RETURN(sum);
}
CO2_END

template <class Sch>
auto hop_to(Sch sch) CO2_BEG(co2::Task<std::thread::id>, (sch), std::thread::id where{};) {
    CO2_AWAIT(lexec::schedule(sch));
    CO2_AWAIT_SET(where, lexec::just() | lexec::then(current_thread{}));
    CO2_RETURN(where);
}
CO2_END

auto read_stop_token() CO2_BEG(co2::Task<bool>, (), lexec::coro::stop_token token;) {
    CO2_AWAIT_SET(token, lexec::read_env(lexec::get_stop_token));
    CO2_RETURN(token.stop_requested());
}
CO2_END

struct registration_failure {};

struct throwing_token : lexec::inplace_stop_token {
    template <class Fn>
    struct callback_type {
        explicit callback_type(throwing_token const &token, Fn fn) : registration(token, fn) {
            // Keep a token, not a source, so stop_possible() observes the bridge's lifetime.
            *token.observed = fn.source->get_token();
            throw registration_failure{};
        }

        lexec::inplace_stop_callback<Fn> registration;
    };

    co2::stop_token *observed;
};

auto count_starts(std::shared_ptr<int> starts) CO2_BEG(co2::Task<>, (starts)) {
    ++*starts;
}
CO2_END

auto spin_until_stopped(co2::Scheduler &sch) CO2_BEG(co2::Task<int>, (sch), co2::stop_token token; int rounds{};) {
    CO2_AWAIT_SET(token, co2::getStopToken());
    while (not token.stop_requested()) {
        ++rounds;
        CO2_AWAIT(co2::scheduleOn(sch));
    }
    CO2_RETURN(rounds);
}
CO2_END

template <class Sch>
auto hop_repeatedly(Sch sch, int count) CO2_BEG(co2::Task<int>, (sch, count), int i{};) {
    for (i = 0; i < count; ++i) {
        CO2_AWAIT(lexec::schedule(sch));
    }
    CO2_RETURN(count);
}
CO2_END

auto void_task() CO2_BEG(co2::Task<>, ()) {
    CO2_AWAIT(co2::suspend_never{});
}
CO2_END

auto throwing_task() CO2_BEG(co2::Task<int>, ()) {
    throw std::logic_error{"task"};
    CO2_RETURN(0);
}
CO2_END

struct get_answer_t {
    template <class Env>
    auto operator()(Env const &env) const noexcept -> decltype(env.query(std::declval<get_answer_t>())) {
        return env.query(*this);
    }

    static constexpr bool query(lexec::forwarding_query_t) noexcept { return true; }
};

inline constexpr get_answer_t get_answer{};

// Produces 5 without suspending, after reading the answer from the awaiting promise's
// environment.
struct env_reading_awaiter {
    bool await_ready() const noexcept { return false; }

    template <class Promise>
    bool await_suspend(co2::coroutine_handle<Promise> const awaiting) const noexcept {
        *answer = get_answer(awaiting.promise().get_env());
        return false;
    }

    int await_resume() const noexcept { return 5; }

    int *answer;
};

// An awaiter written for the standard, which reports a stop through unhandled_stopped().
struct standard_stopping_awaiter {
    bool await_ready() const noexcept { return false; }

    template <class Promise>
    co2::coroutine_handle<> await_suspend(co2::coroutine_handle<Promise> const awaiting) const noexcept {
        return awaiting.promise().unhandled_stopped();
    }

    void await_resume() const noexcept {}
};

static_assert(std::is_same_v<lexec::completion_signatures_of_t<decltype(lexec::coro::as_sender(co2::just_stopped()))>,
                             completion_signatures<set_value_t(), set_error_t(std::exception_ptr), set_stopped_t()>>);
static_assert(std::is_same_v<lexec::completion_signatures_of_t<lexec::coro::awaitable_sender<env_reading_awaiter>>,
                             completion_signatures<set_value_t(int), set_error_t(std::exception_ptr), set_stopped_t()>>);
static_assert(not lexec::coro::detail::is_sender_awaitable_by_co2_v<decltype(lexec::just(1))>);

auto hop_through_sender(co2::Scheduler &sch) CO2_BEG(co2::Task<int>, (sch)) {
    CO2_AWAIT(lexec::coro::as_sender(co2::scheduleOn(sch)));
    CO2_RETURN(1);
}
CO2_END

} // namespace

TEST_CASE("a co2 coroutine awaits a lexec sender's value") {
    CHECK(co2::syncWait(await_value()) == 42);
    CHECK(co2::syncWait(await_nothing()) == 7);
    CHECK(co2::syncWait(await_values()) == std::tuple<int, double>{1, 2.5});
}

TEST_CASE("co2 ADL finds erased, task and schedule senders") {
    auto erased = lexec::any_sender_of<set_value_t(int)>{lexec::just(17)};
    CHECK(co2::syncWait(await_int(std::move(erased))) == 17);
    CHECK(co2::syncWait(await_int(lexec::coro::as_sender(await_value()))) == 42);

    auto pool = co2::ThreadPool{1};
    auto const sch = lexec::coro::scheduler{pool};
    auto const where = co2::syncWait(hop_to(sch));
    REQUIRE(where.has_value());
    CHECK(*where != std::this_thread::get_id());
    auto mixed = lexec::when_all(lexec::schedule(sch), lexec::coro::as_sender(await_nothing()));
    CHECK(co2::syncWait(await_int(std::move(mixed))) == 7);
}

TEST_CASE("co2 ADL preserves a third-party awaiter unless explicitly adapted") {
    // The template arguments associate all four lexec namespaces with this sender.
    using scheduler = lexec::coro::scheduler;
    using sender = third_party::sender<decltype(lexec::just(1)), scheduler, lexec::schedule_result_t<scheduler>>;
    auto const sndr = sender{{false, 23}};
    CHECK(co2::syncWait(await_int(sndr)) == 42);
    CHECK(co2::syncWait(await_int(lexec::coro::as_awaitable(sndr))) == 23);
}

TEST_CASE("co2 syncWait rethrows an awaited sender's error") {
    CHECK_THROWS_AS(co2::syncWait(await_exception()), std::runtime_error);
    CHECK_THROWS_AS(co2::syncWait(await_error_code()), std::system_error);
    CHECK_THROWS_AS(co2::syncWait(await_int_error()), int);
}

TEST_CASE("co2 delivers error conversion failures once") {
    auto const category = throwing_category{};
    auto const code = lexec::just_error(std::error_code{1, category});
    auto destroyed = 0;
    auto const ref = ref_error_sender{destroyed};
    CHECK_THROWS_WITH_AS(co2::syncWait(await_error(code)), "message", std::logic_error);
    CHECK_THROWS_WITH_AS(co2::syncWait(await_error(ref)), "copy", std::runtime_error);
    CHECK(destroyed == 1);

    // Complete after await_suspend returns and count the Task's final transfers.
    auto const check_deferred = [](auto sndr) {
        auto executor = co2::ManualExecutor{};
        auto task = await_error(lexec::starts_on(lexec::coro::scheduler{executor}, std::move(sndr)));
        using receiver = lexec_test::checked_receiver<set_value_t(), set_error_t(std::exception_ptr), set_stopped_t()>;
        auto log = lexec_test::completion_log{};
        auto op = lexec::connect(lexec::coro::as_sender(std::move(task)), receiver{&log});
        lexec::start(op);
        CHECK(log.total() == 0);
        CHECK(executor.run() == 1);
        CHECK(log.error_count == 1);
        CHECK(log.total() == 1);
    };
    check_deferred(code);
    check_deferred(ref);
    CHECK(destroyed == 2);
}

TEST_CASE("an awaited sender stops the co2 Task without throwing") {
    CHECK_FALSE(co2::syncWait(await_stopped()).has_value());
    auto const outcome = co2::syncWait(co2::asResult(await_stopped()));
    REQUIRE(outcome.has_value());
    CHECK(outcome->isStopped());
}

TEST_CASE("awaiting senders that complete synchronously does not grow the stack") {
    CHECK(co2::syncWait(await_many(200'000)) == 200'000);
}

// The pool may run the operation before await_suspend returns; the coroutine must resume
// on the pool all the same, not continue on the thread that awaited.
TEST_CASE("awaiting schedule resumes the coroutine on the scheduler") {
    auto pool = lexec::static_thread_pool{2};
    auto on_caller = 0;
    for (auto i = 0; i < 200; ++i) {
        auto const where = co2::syncWait(hop_to(pool.get_scheduler()));
        REQUIRE(where.has_value());
        if (*where == std::this_thread::get_id()) {
            ++on_caller;
        }
    }
    CHECK(on_caller == 0);
}

TEST_CASE("an awaited sender sees the coroutine's co2 stop token") {
    auto source = co2::stop_source{};
    CHECK(co2::syncWait(read_stop_token(), source.get_token()) == false);
    source.request_stop();
    CHECK(co2::syncWait(read_stop_token(), source.get_token()) == true);
    auto pool = lexec::static_thread_pool{1};
    CHECK_FALSE(co2::syncWait(hop_to(pool.get_scheduler()), source.get_token()).has_value());
}

TEST_CASE("co2::unstoppable hides the outer stop token from a sender") {
    auto source = co2::stop_source{};
    source.request_stop();
    auto const token = source.get_token();
    auto const read_token = lexec::read_env(lexec::get_stop_token);

    auto const plain = co2::syncWait(read_token, token);
    REQUIRE(plain.has_value());
    CHECK(plain->token == token);
    CHECK(plain->stop_requested());

    auto const masked = co2::syncWait(co2::unstoppable(read_token), token);
    REQUIRE(masked.has_value());
    CHECK_FALSE(masked->stop_possible());
    CHECK_FALSE(masked->stop_requested());
}

TEST_CASE("co2::unstoppable forwards a sender's own stop and error") {
    CHECK_FALSE(co2::syncWait(co2::unstoppable(lexec::just_stopped())).has_value());
    CHECK_THROWS_AS(co2::syncWait(co2::unstoppable(lexec::just_error(5))), int);
}

TEST_CASE("a co2 Task runs as a sender") {
    CHECK(std::get<0>(*lexec::sync_wait(lexec::coro::as_sender(await_value()))) == 42);
    CHECK(lexec::sync_wait(lexec::coro::as_sender(void_task())).has_value());
    CHECK_THROWS_AS(lexec::sync_wait(lexec::coro::as_sender(throwing_task())), std::logic_error);
    CHECK_FALSE(lexec::sync_wait(lexec::coro::as_sender(await_stopped())).has_value());
    auto const both = lexec::sync_wait(
        lexec::when_all(lexec::coro::as_sender(await_value()), lexec::coro::as_sender(await_nothing())));
    CHECK(std::get<0>(*both) == 42);
    CHECK(std::get<1>(*both) == 7);
}

TEST_CASE("a native co2 cancellation point stops its sender exactly once") {
    auto executor = co2::ManualExecutor{};
    auto source = lexec::inplace_stop_source{};
    auto log = lexec_test::completion_log{};
    lexec_test::start_destroyed_on_completion(
        lexec::write_env(lexec::coro::as_sender(native_hop(executor)), lexec::prop{lexec::get_stop_token, source.get_token()}),
        log);
    source.request_stop();
    CHECK(log.total() == 0);
    REQUIRE(executor.runOne());
    CHECK(log.stopped_count == 1);
    CHECK(log.total() == 1);
}

TEST_CASE("co2 error codes remain errors and legacy stopped_error still means stopped") {
    auto const code = std::make_error_code(std::errc::operation_canceled);
    CHECK_THROWS_AS(lexec::sync_wait(lexec::coro::as_sender(native_error(code))), std::system_error);
    auto legacy = await_error(lexec::just_error(lexec::coro::stopped_error{}));
    CHECK_FALSE(lexec::sync_wait(lexec::coro::as_sender(std::move(legacy))).has_value());
}

TEST_CASE("a stopped_error from a native co2 error code's message stays on the error channel") {
    auto const category = stopped_message_category{};
    auto const code = std::error_code{1, category};
    auto executor = co2::ManualExecutor{};
    auto log = lexec_test::completion_log{};
    lexec_test::start_destroyed_on_completion(lexec::coro::as_sender(native_error(code, &executor)), log);
    CHECK(log.total() == 0);
    REQUIRE(executor.runOne());
    CHECK(log.error_count == 1);
    CHECK(log.stopped_count == 0);
    CHECK(log.total() == 1);

    // Some standard libraries may defer formatting the message.
    auto const run = [code] { lexec::sync_wait(lexec::coro::as_sender(native_error(code))); };
    try {
        static_cast<void>(std::system_error{code});
    } catch (lexec::coro::stopped_error const &) {
        CHECK_THROWS_AS(run(), lexec::coro::stopped_error);
        return;
    }
    CHECK_THROWS_AS(run(), std::system_error);
}

TEST_CASE("a lexec stop request reaches a co2 Task run as a sender") {
    auto pool = co2::ThreadPool{2};
    // A Task runs once, so its sender is connected as an rvalue.
    auto failing = lexec::when_all(lexec::coro::as_sender(spin_until_stopped(pool)),
                                   lexec::just() | lexec::then([]() -> int { throw std::runtime_error{"sibling"}; }));
    CHECK_THROWS_AS(lexec::sync_wait(std::move(failing)), std::runtime_error);
}

TEST_CASE("a stop requested before a co2 Task starts as a sender reaches it at once") {
    auto pool = co2::ThreadPool{1};
    auto source = lexec::inplace_stop_source{};
    source.request_stop();
    auto const rounds = lexec::sync_wait(lexec::write_env(lexec::coro::as_sender(spin_until_stopped(pool)),
                                                          lexec::prop{lexec::get_stop_token, source.get_token()}));
    CHECK(std::get<0>(*rounds) == 0);
}

TEST_CASE("a co2 Task rolls back a failed stop callback registration before set_error") {
    auto source = lexec::inplace_stop_source{};
    auto observed = co2::stop_token{};
    auto const starts = std::make_shared<int>(0);
    auto sender = lexec::write_env(lexec::coro::as_sender(count_starts(starts)),
                                   lexec::prop{lexec::get_stop_token, throwing_token{source.get_token(), &observed}});
    CHECK(starts.use_count() == 2);

    SUBCASE("the error handler sees the original failure and no live stop source") {
        auto error = std::exception_ptr{};
        auto released = false;
        lexec::sync_wait(std::move(sender) | lexec::upon_error([&](std::exception_ptr e) noexcept {
                             released = not observed.stop_possible();
                             error = std::move(e);
                         }));
        CHECK(released);
        REQUIRE(error);
        CHECK_THROWS_AS(std::rethrow_exception(error), registration_failure);
    }
    SUBCASE("the receiver destroys the operation inside set_error") {
        auto log = lexec_test::completion_log{};
        lexec_test::start_destroyed_on_completion(std::move(sender), log);
        CHECK(log.error_count == 1);
        CHECK(log.total() == 1);
    }
    CHECK(*starts == 0);
    CHECK(starts.use_count() == 1); // The unstarted frame was reclaimed.
    CHECK(observed != co2::stop_token{});
    source.request_stop();
    CHECK_FALSE(observed.stop_requested());
}

TEST_CASE("a forwarded stop can destroy the co2 Task operation inside the callback") {
    auto source = lexec::inplace_stop_source{};
    auto log = lexec_test::completion_log{};
    auto task = await_error(lexec_test::until_stopped_sender{});
    lexec_test::start_destroyed_on_completion(
        lexec::write_env(lexec::coro::as_sender(std::move(task)), lexec::prop{lexec::get_stop_token, source.get_token()}),
        log);
    CHECK(log.total() == 0);
    source.request_stop();
    CHECK(log.stopped_count == 1);
    CHECK(log.total() == 1);
}

TEST_CASE("a native co2 stop on another thread can destroy the awaiting Task operation") {
    auto source = co2::stop_source{};
    auto const env = lexec::prop{lexec::get_stop_token, lexec::coro::stop_token{source.get_token()}};
    auto task = await_error(lexec_test::until_stopped_sender{});
    auto log = lexec_test::completion_log{};

    // Only delay the request. A release/acquire gate would hide writes after registration from TSan.
    auto ready = std::atomic<bool>{false};
    auto requester = std::thread{[&source, &ready] {
        while (not ready.load(std::memory_order_relaxed)) {
            std::this_thread::yield();
        }
        source.request_stop();
    }};
    lexec_test::start_destroyed_on_completion(lexec::write_env(lexec::coro::as_sender(std::move(task)), env), log);
    ready.store(true, std::memory_order_relaxed);
    requester.join();
    CHECK(log.stopped_count == 1);
    CHECK(log.total() == 1);
}

// Completions race with await_suspend on other threads; TSan checks the handshake.
TEST_CASE("co2 coroutines awaiting a pool concurrently all complete") {
    auto pool = lexec::static_thread_pool{4};
    auto const sch = pool.get_scheduler();
    auto const hops = lexec::sync_wait(lexec::when_all(
        lexec::coro::as_sender(hop_repeatedly(sch, 2000)), lexec::coro::as_sender(hop_repeatedly(sch, 2000)),
        lexec::coro::as_sender(hop_repeatedly(sch, 2000)), lexec::coro::as_sender(hop_repeatedly(sch, 2000))));
    CHECK(std::get<0>(*hops) + std::get<1>(*hops) + std::get<2>(*hops) + std::get<3>(*hops) == 8000);
}

TEST_CASE("a co2 scheduler is a lexec scheduler") {
    auto pool = co2::ThreadPool{2};
    auto const sch = lexec::coro::scheduler{pool};
    CHECK(sch == lexec::coro::scheduler{pool});
    auto const on_pool = lexec::sync_wait(lexec::schedule(sch) | lexec::then([&pool] { return pool.isWorkerThread(); }));
    CHECK(std::get<0>(*on_pool));
    auto const started = lexec::sync_wait(lexec::starts_on(sch, lexec::just(3) | lexec::then(add_one{})));
    CHECK(std::get<0>(*started) == 4);

    auto executor = co2::ManualExecutor{};
    auto log = lexec_test::completion_log{};
    auto op = lexec::connect(lexec::schedule(lexec::coro::scheduler{executor}),
                             lexec_test::checked_receiver<set_value_t()>{&log});
    lexec::start(op);
    CHECK(log.value_count == 0);
    CHECK(executor.runOne());
    CHECK(log.value_count == 1);
}

TEST_CASE("a task_scheduler can hold a co2 scheduler") {
    auto pool = co2::ThreadPool{2};
    auto const sch = lexec::task_scheduler{lexec::coro::scheduler{pool}};
    CHECK(sch == lexec::coro::scheduler{pool});
    auto const on_pool = lexec::sync_wait(lexec::schedule(sch) | lexec::then([&pool] { return pool.isWorkerThread(); }));
    CHECK(std::get<0>(*on_pool));
}

TEST_CASE("any co2 awaitable runs as a sender") {
    auto pool = co2::ThreadPool{2};
    auto const on_pool = lexec::sync_wait(lexec::coro::as_sender(co2::scheduleOn(pool)) |
                                          lexec::then([&pool] { return pool.isWorkerThread(); }));
    REQUIRE(on_pool.has_value());
    CHECK(std::get<0>(*on_pool));
    auto answer = 0;
    auto const five = lexec::sync_wait(lexec::coro::as_sender(env_reading_awaiter{&answer}) |
                                       lexec::write_env(lexec::prop{get_answer, 42}));
    REQUIRE(five.has_value());
    CHECK(std::get<0>(*five) == 5);
    CHECK(answer == 42);
}

TEST_CASE("a co2 awaitable's error or stop completes the receiver that way") {
    CHECK_THROWS_AS(lexec::sync_wait(lexec::coro::as_sender(co2::just_error(std::make_error_code(std::errc::timed_out)))),
                    std::system_error);
    CHECK_FALSE(lexec::sync_wait(lexec::coro::as_sender(co2::just_stopped())).has_value());
    CHECK_FALSE(lexec::sync_wait(lexec::coro::as_sender(standard_stopping_awaiter{})).has_value());
}

TEST_CASE("a co2 awaitable run as a sender sees the receiver's stop requests") {
    auto source = lexec::inplace_stop_source{};
    source.request_stop();
    auto const result = lexec::sync_wait(lexec::coro::as_sender(co2::stopIfRequested()) |
                                         lexec::write_env(lexec::prop{lexec::get_stop_token, source.get_token()}));
    CHECK_FALSE(result.has_value());
    auto const unstopped = lexec::sync_wait(lexec::coro::as_sender(co2::stopIfRequested()));
    CHECK(unstopped.has_value());
}

TEST_CASE("an awaitable run as a sender is itself awaitable in a co2 coroutine") {
    auto pool = co2::ThreadPool{2};
    CHECK(co2::syncWait(hop_through_sender(pool)) == 1);
}

TEST_CASE("a lexec awaitable run as a sender reports its stop to the receiver") {
    CHECK_FALSE(lexec::sync_wait(lexec::coro::as_sender(lexec::coro::as_awaitable(lexec::just_stopped()))).has_value());
}

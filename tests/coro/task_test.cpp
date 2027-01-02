#include "../support/loop_thread.hpp"

#include <lexec/coro/task.hpp>
#include <lexec/coro/with_awaitable_senders.hpp>
#include <lexec/execution.hpp>

#include <co2/co2.hpp>

#include <doctest/doctest.h>

#include <cstddef>
#include <exception>
#include <functional>
#include <memory>
#include <new>
#include <ostream>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <type_traits>
#include <utility>

namespace task_test {

using loop_scheduler = decltype(std::declval<lexec::run_loop &>().get_scheduler());

// How a task that sends an int, or nothing, completed.
struct record {
    int values = 0;
    int value = 0;
    int errors = 0;
    std::error_code code;
    int custom_error = 0;
#if LEXEC_HAS_EXCEPTIONS
    std::exception_ptr exception;
#endif
    bool stopped = false;
    std::thread::id completed_on;
};

// An error that is neither an error code nor an exception.
struct custom_error {
    int number;
};

// A run_loop of the test's thread as the start scheduler, and a stop token.
template <class Token = lexec::never_stop_token>
struct loop_env {
    loop_scheduler query(lexec::get_start_scheduler_t) const noexcept { return sch; }
    Token query(lexec::get_stop_token_t) const noexcept { return token; }

    loop_scheduler sch;
    Token token;
};

template <class Env>
struct recorder {
    using receiver_concept = lexec::receiver_t;

    void set_value() && noexcept {
        ++log->values;
        done();
    }

    void set_value(int v) && noexcept {
        ++log->values;
        log->value = v;
        done();
    }

    void set_error(std::error_code c) && noexcept {
        ++log->errors;
        log->code = c;
        done();
    }

    // Only an rvalue: the task moves its error into the completion.
    void set_error(custom_error &&e) && noexcept {
        ++log->errors;
        log->custom_error = e.number;
        done();
    }

#if LEXEC_HAS_EXCEPTIONS
    void set_error(std::exception_ptr e) && noexcept {
        ++log->errors;
        log->exception = std::move(e);
        done();
    }
#endif

    void set_stopped() && noexcept {
        log->stopped = true;
        done();
    }

    Env get_env() const noexcept { return env; }

    void done() noexcept {
        log->completed_on = std::this_thread::get_id();
        loop->finish();
    }

    record *log;
    lexec::run_loop *loop;
    Env env;
};

// Runs a task on a run_loop of this thread, as sync_wait does, in the environment make_env
// makes of that loop's scheduler. The operation is on the heap and gone when this returns,
// so that a stop callback left registered is a use after free for the sanitizers.
template <class Task, class MakeEnv>
record run_in(Task t, MakeEnv make_env) {
    lexec::run_loop loop;
    record log;
    auto const env = make_env(loop.get_scheduler());
    using receiver = recorder<std::remove_const_t<decltype(env)>>;
    using operation = lexec::connect_result_t<Task, receiver>;
    auto const op = std::unique_ptr<operation>(new operation(lexec::connect(std::move(t), receiver{&log, &loop, env})));
    lexec::start(*op);
    loop.run();
    return log;
}

template <class Token = lexec::never_stop_token>
struct with_token {
    loop_env<Token> operator()(loop_scheduler sch) const noexcept { return {sch, token}; }

    Token token;
};

template <class Task>
record run(Task t) {
    return run_in(std::move(t), with_token<>{});
}

// As run_in, with a task made for the loop's scheduler.
template <class MakeTask, class MakeEnv>
record run_made(MakeTask make_task, MakeEnv make_env) {
    lexec::run_loop loop;
    record log;
    auto const env = make_env(loop.get_scheduler());
    auto op = lexec::connect(make_task(loop.get_scheduler()), recorder<std::remove_const_t<decltype(env)>>{&log, &loop, env});
    lexec::start(op);
    loop.run();
    return log;
}

struct current_thread {
    std::thread::id operator()() const noexcept { return std::this_thread::get_id(); }
};

struct code_errors {
    using error_types = lexec::completion_signatures<lexec::set_error_t(std::error_code)>;
};

struct inline_environment {
    using start_scheduler_type = lexec::inline_scheduler;
};

// ---- Running ----

auto twice(int x) CO2_BEG(lexec::task<int>, (x), int y{};) {
    CO2_AWAIT_SET(y, lexec::just(x));
    CO2_RETURN(y * 2);
}
CO2_END

TEST_CASE("a task runs its body when it is started, and completes with the value it returns") {
    auto [value] = lexec::sync_wait(twice(21)).value();
    CHECK(value == 42);
}

auto count_start(int &starts) CO2_BEG(lexec::task<>, (starts)) {
    ++starts;
    CO2_RETURN();
}
CO2_END

TEST_CASE("a task does not run before it is started") {
    auto starts = 0;
    auto t = count_start(starts);
    CHECK(starts == 0);
    lexec::sync_wait(std::move(t));
    CHECK(starts == 1);
}

struct hop_result {
    std::thread::id there;
    std::thread::id back;
};

auto hop(lexec_test::loop_thread &other) CO2_BEG(lexec::task<hop_result>, (other), hop_result seen{};) {
    CO2_AWAIT_SET(seen.there, lexec::then(lexec::schedule(other.scheduler()), current_thread{}));
    seen.back = std::this_thread::get_id();
    CO2_RETURN(seen);
}
CO2_END

TEST_CASE("after a co_await, the body continues on the task's scheduler") {
    lexec_test::loop_thread other;
    auto [seen] = lexec::sync_wait(hop(other)).value();
    CHECK(seen.there == other.id());
    CHECK(seen.back == std::this_thread::get_id());
}

auto hop_and_stay(lexec_test::loop_thread &other) CO2_BEG((lexec::task<std::thread::id, inline_environment>), (other)) {
    CO2_AWAIT(lexec::schedule(other.scheduler()));
    CO2_RETURN(std::this_thread::get_id());
}
CO2_END

TEST_CASE("a task on an inline scheduler continues where what it awaits completes") {
    lexec_test::loop_thread other;
    auto [id] = lexec::sync_wait(hop_and_stay(other)).value();
    CHECK(id == other.id());
}

// Every instance schedules onto the same loop thread: a scheduler that a task makes without
// the start scheduler of where it is started.
struct elsewhere_scheduler {
    using scheduler_concept = lexec::scheduler_t;

    auto schedule() const noexcept { return lexec::schedule(target->scheduler()); }

    friend bool operator==(elsewhere_scheduler, elsewhere_scheduler) noexcept { return true; }
    friend bool operator!=(elsewhere_scheduler, elsewhere_scheduler) noexcept { return false; }

    static inline lexec_test::loop_thread *target = nullptr;
};

struct elsewhere_environment {
    using start_scheduler_type = elsewhere_scheduler;
};

auto where_the_body_starts() CO2_BEG((lexec::task<std::thread::id, elsewhere_environment>), ()) {
    CO2_RETURN(std::this_thread::get_id());
}
CO2_END

TEST_CASE("a task whose scheduler is not made from where it is started starts its body on its scheduler") {
    lexec_test::loop_thread other;
    elsewhere_scheduler::target = &other;
    auto [id] = lexec::sync_wait(where_the_body_starts()).value();
    CHECK(id == other.id());
}

// ---- The promise's environment ----

struct get_answer_t {
    template <class Env>
    auto operator()(Env const &env) const noexcept -> decltype(env.query(std::declval<get_answer_t>())) {
        return env.query(*this);
    }

    static constexpr bool query(lexec::forwarding_query_t) noexcept { return true; }
};

inline constexpr get_answer_t get_answer{};

struct answering_environment {
    int query(get_answer_t) const noexcept { return 42; }
};

struct same_scheduler {
    bool operator()(lexec::task_scheduler const &sch) const noexcept { return sch == expected; }

    loop_scheduler expected;
};

struct can_stop {
    bool operator()(lexec::inplace_stop_token const &token) const noexcept { return token.stop_possible(); }
};

// 1 for the loop's scheduler, 2 for the Environment's answer, 4 for a stop token that can stop.
auto read_environment(loop_scheduler expected)
    CO2_BEG((lexec::task<int, answering_environment>), (expected), bool same{}; int answer{}; bool stoppable{true};) {
    CO2_AWAIT_SET(same, lexec::then(lexec::read_env(lexec::get_start_scheduler), same_scheduler{expected}));
    CO2_AWAIT_SET(answer, lexec::read_env(get_answer));
    CO2_AWAIT_SET(stoppable, lexec::then(lexec::read_env(lexec::get_stop_token), can_stop{}));
    CO2_RETURN((same ? 1 : 0) + (answer == 42 ? 2 : 0) + (stoppable ? 4 : 0));
}
CO2_END

struct read_environment_on {
    auto operator()(loop_scheduler sch) const { return read_environment(sch); }
};

TEST_CASE("the body sees the task's scheduler, its stop token and the forwarding queries of its Environment") {
    auto const log = run_made(read_environment_on{}, with_token<>{});
    // A receiver that cannot be stopped leaves the task a token that cannot either (LWG 4663).
    CHECK(log.value == 3);
}

auto token_of_the_task() CO2_BEG(lexec::task<int>, (), lexec::inplace_stop_token token{};) {
    CO2_AWAIT_SET(token, lexec::read_env(lexec::get_stop_token));
    CO2_RETURN((token.stop_possible() ? 1 : 0) + (token.stop_requested() ? 2 : 0));
}
CO2_END

struct set_flag {
    void operator()() noexcept { *flag = true; }

    bool *flag;
};

// Asks the receiver's source to stop while it runs, and sends whether its own stop token saw
// that: a request forwarded all along reaches it, one copied when the task started would not.
template <class Source>
struct stop_probe {
    using sender_concept = lexec::sender_t;
    using completion_signatures = lexec::completion_signatures<lexec::set_value_t(bool)>;

    template <class Rcvr>
    struct operation {
        using operation_state_concept = lexec::operation_state_t;

        void start() & noexcept {
            auto seen = false;
            {
                auto const token = lexec::get_stop_token(lexec::get_env(rcvr));
                auto const callback =
                    lexec::stop_callback_for_t<std::remove_const_t<decltype(token)>, set_flag>(token, set_flag{&seen});
                source->request_stop();
            }
            lexec::set_value(std::move(rcvr), seen);
        }

        Rcvr rcvr;
        Source *source;
    };

    template <class Rcvr>
    operation<Rcvr> connect(Rcvr rcvr) && noexcept {
        return {std::move(rcvr), source};
    }

    Source *source;
};

template <class Source>
auto probe_stop(Source &source) CO2_BEG(lexec::task<int>, (source), bool seen{};) {
    CO2_AWAIT_SET(seen, stop_probe<Source>{&source});
    CO2_RETURN(seen ? 1 : 0);
}
CO2_END

TEST_CASE("a task shares a stop token of its own type, and forwards the stop requests of another") {
    SUBCASE("the receiver's inplace_stop_token") {
        lexec::inplace_stop_source source;
        source.request_stop();
        auto const log = run_in(token_of_the_task(), with_token<lexec::inplace_stop_token>{source.get_token()});
        CHECK(log.value == 3);
    }
    SUBCASE("a co2 stop token, whose stop requests reach the task's stop source while it runs") {
        co2::stop_source source;
        auto const log = run_in(probe_stop(source), with_token<lexec::coro::stop_token>{{source.get_token()}});
        CHECK(log.value == 1);
    }
    SUBCASE("a co2 stop token that asks to stop once the task is done") {
        co2::stop_source source;
        auto const log = run_in(token_of_the_task(), with_token<lexec::coro::stop_token>{{source.get_token()}});
        CHECK(log.value == 1);
        // The operation is gone: a forwarding callback still registered would be a use after free.
        CHECK(source.request_stop());
    }
    SUBCASE("a receiver that can stop, but does not") {
        lexec::inplace_stop_source source;
        auto const log = run_in(token_of_the_task(), with_token<lexec::inplace_stop_token>{source.get_token()});
        CHECK(log.value == 1);
    }
}

// ---- Ending with an error or a stop ----

auto fail_with_code(bool &went_on) CO2_BEG((lexec::task<int, code_errors>), (went_on)) {
    CO2_AWAIT(lexec::just_error(std::make_error_code(std::errc::invalid_argument)));
    went_on = true;
    CO2_RETURN(0);
}
CO2_END

TEST_CASE("an awaited sender's error ends the task with the error type it converts to") {
    auto went_on = false;
    auto const log = run(fail_with_code(went_on));
    CHECK(log.errors == 1);
    CHECK(log.code == std::errc::invalid_argument);
    CHECK_FALSE(went_on);
}

struct custom_errors {
    using error_types = lexec::completion_signatures<lexec::set_error_t(custom_error)>;
};

auto fail_with_custom_error() CO2_BEG((lexec::task<int, custom_errors>), ()) {
    CO2_AWAIT(lexec::just_error(custom_error{7}));
    CO2_RETURN(0);
}
CO2_END

TEST_CASE("an awaited sender's error of any type reaches the task's receiver with that type") {
    auto const log = run(fail_with_custom_error());
    CHECK(log.errors == 1);
    CHECK(log.custom_error == 7);
}

auto yield_an_error(bool &went_on) CO2_BEG((lexec::task<int, code_errors>), (went_on)) {
    CO2_YIELD(lexec::with_error{std::make_error_code(std::errc::timed_out)});
    went_on = true;
    CO2_RETURN(0);
}
CO2_END

TEST_CASE("with_error ends the task with its error") {
    auto went_on = false;
    auto const log = run(yield_an_error(went_on));
    CHECK(log.errors == 1);
    CHECK(log.code == std::errc::timed_out);
    CHECK_FALSE(went_on);
}

struct counts_destruction {
    ~counts_destruction() { ++*destroyed; }

    int *destroyed;
};

auto stop_midway(int &destroyed, bool &went_on)
    CO2_BEG(lexec::task<int>, (destroyed, went_on), counts_destruction local{&destroyed};) {
    CO2_AWAIT(lexec::just_stopped());
    went_on = true;
    CO2_RETURN(0);
}
CO2_END

TEST_CASE("an awaited sender's stop ends the task with set_stopped") {
    auto destroyed = 0;
    auto went_on = false;
    auto const log = run(stop_midway(destroyed, went_on));
    CHECK(log.stopped);
    CHECK_FALSE(went_on);
    CHECK(destroyed == 1);
}

#if LEXEC_HAS_EXCEPTIONS
auto fail_by_default() CO2_BEG(lexec::task<int>, ()) {
    CO2_AWAIT(lexec::just_error(std::make_error_code(std::errc::invalid_argument)));
    CO2_RETURN(0);
}
CO2_END

auto throw_in_the_body(bool fail) CO2_BEG(lexec::task<int>, (fail)) {
    if (fail) {
        throw std::runtime_error{"body"};
    }
    CO2_RETURN(0);
}
CO2_END

TEST_CASE("an error that converts to no error type ends the task as an exception_ptr") {
    auto const log = run(fail_by_default());
    REQUIRE(log.errors == 1);
    try {
        std::rethrow_exception(log.exception);
    } catch (std::system_error const &error) {
        CHECK(error.code() == std::errc::invalid_argument);
    }
}

TEST_CASE("an exception that escapes the body ends the task as an exception_ptr") {
    auto const log = run(throw_in_the_body(true));
    REQUIRE(log.errors == 1);
    CHECK_THROWS_AS(std::rethrow_exception(log.exception), std::runtime_error);
}
#endif

// ---- Awaiting a task in a task ----

auto pick(int &target) CO2_BEG(lexec::task<int &>, (target)) {
    CO2_RETURN(target);
}
CO2_END

auto refer(int &target) CO2_BEG(lexec::task<bool>, (target), int other{}; std::reference_wrapper<int> seen{other};) {
    CO2_AWAIT_SET(seen, pick(target));
    CO2_RETURN(&seen.get() == &target);
}
CO2_END

TEST_CASE("awaiting a task<T&> gives the reference") {
    auto target = 0;
    auto [same] = lexec::sync_wait(refer(target)).value();
    CHECK(same);
}

auto inner_fails() CO2_BEG((lexec::task<int, code_errors>), ()) {
    CO2_AWAIT(lexec::just_error(std::make_error_code(std::errc::bad_message)));
    CO2_RETURN(0);
}
CO2_END

auto outer_of_a_failing_task(bool &went_on) CO2_BEG((lexec::task<int, code_errors>), (went_on), int v{};) {
    CO2_AWAIT_SET(v, inner_fails());
    went_on = true;
    CO2_RETURN(v);
}
CO2_END

auto inner_stops() CO2_BEG(lexec::task<int>, ()) {
    CO2_AWAIT(lexec::just_stopped());
    CO2_RETURN(0);
}
CO2_END

auto outer_of_a_stopping_task(bool &went_on) CO2_BEG(lexec::task<int>, (went_on), int v{};) {
    CO2_AWAIT_SET(v, inner_stops());
    went_on = true;
    CO2_RETURN(v);
}
CO2_END

TEST_CASE("an awaited task's error or stop ends the awaiting task with it") {
    auto went_on = false;
    SUBCASE("error") {
        auto const log = run(outer_of_a_failing_task(went_on));
        CHECK(log.errors == 1);
        CHECK(log.code == std::errc::bad_message);
    }
    SUBCASE("stop") {
        auto const log = run(outer_of_a_stopping_task(went_on));
        CHECK(log.stopped);
    }
    CHECK_FALSE(went_on);
}

// Counts the operations scheduled on a run_loop through it.
struct counting_scheduler {
    using scheduler_concept = lexec::scheduler_t;

    auto schedule() const noexcept {
        ++*count;
        return lexec::schedule(sch);
    }

    friend bool operator==(counting_scheduler const &lhs, counting_scheduler const &rhs) noexcept {
        return lhs.sch == rhs.sch;
    }
    friend bool operator!=(counting_scheduler const &lhs, counting_scheduler const &rhs) noexcept {
        return not(lhs == rhs);
    }

    loop_scheduler sch;
    int *count;
};

struct counting_env {
    counting_scheduler query(lexec::get_start_scheduler_t) const noexcept { return sch; }

    counting_scheduler sch;
};

struct on_counting_scheduler {
    counting_env operator()(loop_scheduler sch) const noexcept { return {{sch, count}}; }

    int *count;
};

struct nothing {
    void operator()() const noexcept {}
};

auto await_a_task_then_a_sender(int &count, int &after_task)
    CO2_BEG(lexec::task<>, (count, after_task), int value{};) {
    CO2_AWAIT_SET(value, twice(1));
    after_task = count;
    CO2_AWAIT(lexec::then(lexec::just(), nothing{}));
    CO2_RETURN();
}
CO2_END

TEST_CASE("a task awaited on the same scheduler resumes the body without scheduling again") {
    auto count = 0;
    auto after_task = -1;
    auto const log = run_in(await_a_task_then_a_sender(count, after_task), on_counting_scheduler{&count});
    CHECK(log.values == 1);
    CHECK(after_task == 0);
    // A sender that does not say it completes where it starts is followed by a return.
    CHECK(count == 1);
}

struct where_the_child_ran {
    std::thread::id child;
    std::thread::id after;
};

auto await_elsewhere(lexec_test::loop_thread &other)
    CO2_BEG(lexec::task<where_the_child_ran>, (other), where_the_child_ran seen{};) {
    elsewhere_scheduler::target = &other;
    CO2_AWAIT_SET(seen.child, where_the_body_starts());
    seen.after = std::this_thread::get_id();
    CO2_RETURN(seen);
}
CO2_END

TEST_CASE("a task awaited on another scheduler resumes the awaiting body on its own") {
    lexec_test::loop_thread other;
    auto [seen] = lexec::sync_wait(await_elsewhere(other)).value();
    CHECK(seen.child == other.id());
    CHECK(seen.after == std::this_thread::get_id());
}

struct elsewhere_with_code_errors {
    using start_scheduler_type = elsewhere_scheduler;
    using error_types = lexec::completion_signatures<lexec::set_error_t(std::error_code)>;
};

auto fail_elsewhere() CO2_BEG((lexec::task<int, elsewhere_with_code_errors>), ()) {
    CO2_AWAIT(lexec::just_error(std::make_error_code(std::errc::broken_pipe)));
    CO2_RETURN(0);
}
CO2_END

auto stop_elsewhere() CO2_BEG((lexec::task<int, elsewhere_environment>), ()) {
    CO2_AWAIT(lexec::just_stopped());
    CO2_RETURN(0);
}
CO2_END

auto await_failing_elsewhere(std::thread::id &ended_on) CO2_BEG((lexec::task<int, code_errors>), (ended_on), int v{};) {
    CO2_AWAIT_SET(v, fail_elsewhere());
    ended_on = std::this_thread::get_id();
    CO2_RETURN(v);
}
CO2_END

auto await_stopping_elsewhere(std::thread::id &ended_on) CO2_BEG(lexec::task<int>, (ended_on), int v{};) {
    CO2_AWAIT_SET(v, stop_elsewhere());
    ended_on = std::this_thread::get_id();
    CO2_RETURN(v);
}
CO2_END

TEST_CASE("the error or stop of a task awaited on another scheduler ends the awaiting task") {
    lexec_test::loop_thread other;
    elsewhere_scheduler::target = &other;
    auto ended_on = std::thread::id{};
    SUBCASE("error") {
        auto const log = run(await_failing_elsewhere(ended_on));
        CHECK(log.errors == 1);
        CHECK(log.code == std::errc::broken_pipe);
        CHECK(log.completed_on == std::this_thread::get_id());
    }
    SUBCASE("stop") {
        auto const log = run(await_stopping_elsewhere(ended_on));
        CHECK(log.stopped);
        CHECK(log.completed_on == std::this_thread::get_id());
    }
    CHECK(ended_on == std::thread::id{});
}

auto depth(int n) CO2_BEG(lexec::task<int>, (n), int below{};) {
    if (n == 0) {
        CO2_RETURN(0);
    }
    CO2_AWAIT_SET(below, depth(n - 1));
    CO2_RETURN(below + 1);
}
CO2_END

TEST_CASE("awaiting a long chain of tasks that complete at once does not deepen the stack") {
    auto [levels] = lexec::sync_wait(depth(20000)).value();
    CHECK(levels == 20000);
}

// ---- co2 awaitables ----

// Asks the outer source to stop while it runs, and returns whether its own co2 stop token saw it.
auto co2_stop_probe(lexec::inplace_stop_source &outer)
    CO2_BEG(co2::Task<int>, (outer), co2::stop_token token; bool seen{};) {
    CO2_AWAIT_SET(token, co2::getStopToken());
    {
        auto const callback = co2::stop_callback<set_flag>(token, set_flag{&seen});
        outer.request_stop();
    }
    CO2_RETURN(seen ? 1 : 0);
}
CO2_END

auto inline_awaits_co2(lexec::inplace_stop_source &outer) CO2_BEG((lexec::task<int, inline_environment>), (outer), int seen{};) {
    CO2_AWAIT_SET(seen, co2_stop_probe(outer));
    CO2_RETURN(seen);
}
CO2_END

auto co2_can_stop() CO2_BEG(co2::Task<int>, (), co2::stop_token token;) {
    CO2_AWAIT_SET(token, co2::getStopToken());
    CO2_RETURN(token.stop_possible() ? 1 : 0);
}
CO2_END

auto inline_awaits_co2_token() CO2_BEG((lexec::task<int, inline_environment>), (), int possible{};) {
    CO2_AWAIT_SET(possible, co2_can_stop());
    CO2_RETURN(possible);
}
CO2_END

TEST_CASE("a task on an inline scheduler awaits a co2 Task where it is, with the task's stop requests") {
    lexec::inplace_stop_source source;
    SUBCASE("while it runs") {
        auto const log = run_in(inline_awaits_co2(source), with_token<lexec::inplace_stop_token>{source.get_token()});
        CHECK(log.value == 1);
    }
    SUBCASE("asked for once the task is done") {
        auto const log = run_in(inline_awaits_co2_token(), with_token<lexec::inplace_stop_token>{source.get_token()});
        CHECK(log.value == 1);
        // The operation is gone: co2's stop source, still registered, would be a use after free.
        CHECK(source.request_stop());
    }
}

// A co2 coroutine outside lexec::task, as the probes of as_awaitable's tests: its promise awaits
// through with_awaitable_senders, and gives co2 the stop token it is made with, which its
// environment does not have. It runs at once, and stays at its final suspend point.
struct co2_parent {
    struct promise_type : lexec::with_awaitable_senders<promise_type> {
        template <class... Args>
        explicit promise_type(co2::stop_token const &token_, Args &&...) noexcept : token(token_) {}

        co2_parent get_return_object() noexcept {
            return co2_parent{co2::coroutine_handle<promise_type>::from_promise(*this)};
        }
        co2::suspend_never initial_suspend() noexcept { return {}; }
        co2::suspend_always final_suspend() noexcept { return {}; }
        void return_value(int v) noexcept { result = v; }
        void return_stopped() noexcept {}
#if LEXEC_HAS_EXCEPTIONS
        void return_error(co2::Error) noexcept {}
        void unhandled_exception() noexcept {}
#endif
        co2::stop_token get_stop_token() const noexcept { return token; }

        co2::stop_token token;
        int result = -1;
    };

    explicit co2_parent(co2::coroutine_handle<promise_type> const handle_) noexcept : handle(handle_) {}
    co2_parent(co2_parent &&other) noexcept : handle(std::exchange(other.handle, {})) {}
    co2_parent &operator=(co2_parent &&) = delete;

    ~co2_parent() {
        if (handle) {
            handle.destroy();
        }
    }

    co2::coroutine_handle<promise_type> handle;
};

auto child_probe(co2::stop_source &source) CO2_BEG((lexec::task<int, inline_environment>), (source), bool seen{};) {
    CO2_AWAIT_SET(seen, stop_probe<co2::stop_source>{&source});
    CO2_RETURN(seen ? 1 : 0);
}
CO2_END

auto parent_of_a_task(co2::stop_token token, co2::stop_source &source) CO2_BEG(co2_parent, (token, source), int v{};) {
    CO2_AWAIT_SET(v, child_probe(source));
    CO2_RETURN(v);
}
CO2_END

TEST_CASE("a task awaited in a co2 coroutine whose environment has no stop token takes co2's stop requests") {
    co2::stop_source source;
    auto const parent = parent_of_a_task(source.get_token(), source);
    CHECK(parent.handle.promise().result == 1);
}

#if LEXEC_HAS_EXCEPTIONS
auto co2_value(lexec_test::loop_thread &other) CO2_BEG(co2::Task<int>, (other)) {
    CO2_AWAIT(lexec::schedule(other.scheduler()));
    CO2_RETURN(5);
}
CO2_END

auto co2_error() CO2_BEG(co2::Task<int>, ()) {
    CO2_AWAIT(co2::just_error(std::make_error_code(std::errc::io_error)));
    CO2_RETURN(0);
}
CO2_END

auto await_co2_value(lexec_test::loop_thread &other)
    CO2_BEG(lexec::task<hop_result>, (other), int v{}; hop_result seen{};) {
    CO2_AWAIT_SET(v, co2_value(other));
    seen.there = v == 5 ? other.id() : std::thread::id{};
    seen.back = std::this_thread::get_id();
    CO2_RETURN(seen);
}
CO2_END

auto await_co2_error() CO2_BEG(lexec::task<int>, (), int v{};) {
    CO2_AWAIT_SET(v, co2_error());
    CO2_RETURN(v);
}
CO2_END

TEST_CASE("a co2 Task awaited in a task gives its value, and the body continues on the task's scheduler") {
    lexec_test::loop_thread other;
    auto [seen] = lexec::sync_wait(await_co2_value(other)).value();
    CHECK(seen.there == other.id());
    CHECK(seen.back == std::this_thread::get_id());
}

TEST_CASE("a co2 Task's error ends the awaiting task as an exception_ptr") {
    auto const log = run(await_co2_error());
    REQUIRE(log.errors == 1);
    try {
        std::rethrow_exception(log.exception);
    } catch (std::system_error const &error) {
        CHECK(error.code() == std::errc::io_error);
    }
}
#endif

// ---- Allocation ----

template <class T>
struct counting_allocator {
    using value_type = T;

    counting_allocator(int &count_) noexcept : count(&count_) {}
    template <class U>
    counting_allocator(counting_allocator<U> const &other) noexcept : count(other.count) {}

    T *allocate(std::size_t n) {
        ++*count;
        return std::allocator<T>{}.allocate(n);
    }

    void deallocate(T *p, std::size_t n) noexcept { std::allocator<T>{}.deallocate(p, n); }

    friend bool operator==(counting_allocator const &lhs, counting_allocator const &rhs) noexcept {
        return lhs.count == rhs.count;
    }
    friend bool operator!=(counting_allocator const &lhs, counting_allocator const &rhs) noexcept {
        return not(lhs == rhs);
    }

    int *count;
};

auto allocated(counting_allocator<std::byte> alloc, int x) CO2_BEG_WITH_ALLOCATOR(lexec::task<int>, alloc, (x)) {
    CO2_RETURN(x);
}
CO2_END

TEST_CASE("CO2_BEG_WITH_ALLOCATOR allocates the task's frame with the allocator") {
    auto count = 0;
    auto t = allocated(counting_allocator<std::byte>{count}, 7);
    CHECK(count == 1);
    auto [value] = lexec::sync_wait(std::move(t)).value();
    CHECK(value == 7);
}

struct counting_allocator_environment {
    using allocator_type = counting_allocator<std::byte>;
};

struct allocator_env {
    loop_scheduler query(lexec::get_start_scheduler_t) const noexcept { return sch; }
    counting_allocator<int> query(lexec::get_allocator_t) const noexcept { return alloc; }

    loop_scheduler sch;
    counting_allocator<int> alloc;
};

struct with_allocator {
    allocator_env operator()(loop_scheduler sch) const noexcept { return {sch, counting_allocator<int>{*count}}; }

    int *count;
};

struct allocates_once {
    int operator()(counting_allocator<std::byte> alloc) const {
        alloc.deallocate(alloc.allocate(1), 1);
        return *alloc.count;
    }
};

auto allocate_with_the_receivers()
    CO2_BEG((lexec::task<int, counting_allocator_environment>), (), int allocations{};) {
    CO2_AWAIT_SET(allocations, lexec::then(lexec::read_env(lexec::get_allocator), allocates_once{}));
    CO2_RETURN(allocations);
}
CO2_END

TEST_CASE("the body's allocator is the receiver's, as the task's allocator_type") {
    auto count = 0;
    auto const log = run_in(allocate_with_the_receivers(), with_allocator{&count});
    CHECK(log.value == 1);
    CHECK(count == 1);
}

} // namespace task_test

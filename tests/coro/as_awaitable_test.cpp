#include "../support/loop_thread.hpp"

#include <lexec/coro/as_awaitable.hpp>
#include <lexec/coro/with_awaitable_senders.hpp>
#include <lexec/execution.hpp>

#include <co2/co2.hpp>

#include <doctest/doctest.h>

#include <atomic>
#include <exception>
#include <ostream>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <tuple>
#include <type_traits>
#include <utility>

namespace as_awaitable_test {

// A query the probes' promises answer; awaited senders see it through their environment.
struct get_answer_t {
    template <class Env>
    auto operator()(Env const &env) const noexcept -> decltype(env.query(std::declval<get_answer_t>())) {
        return env.query(*this);
    }

    static constexpr bool query(lexec::forwarding_query_t) noexcept { return true; }
};

inline constexpr get_answer_t get_answer{};

struct answer_env {
    int query(get_answer_t) const noexcept { return 42; }
};

enum class ending { running, returned, stopped, failed };

// Signals, once the coroutine is suspended at its final suspend point, that its frame may be
// destroyed: co2 touches the frame no more once await_suspend returns.
struct signal_final {
    bool await_ready() const noexcept { return false; }
    void await_suspend(co2::coroutine_handle<>) const noexcept { finished->store(true, std::memory_order_release); }
    void await_resume() const noexcept {}

    std::atomic<bool> *finished;
};

// A co2 coroutine type whose promise awaits senders through with_awaitable_senders and
// records how the coroutine ended. It runs at once, and stays at its final suspend point
// until the probe is destroyed. A co2 stop token passed as its first argument is the one its
// promise reports to co2.
struct probe {
    struct promise_type : lexec::with_awaitable_senders<promise_type> {
        promise_type() noexcept {}

        template <class... Args>
        explicit promise_type(co2::stop_token const &token_, Args &&...) noexcept : token(token_) {}

        probe get_return_object() noexcept { return probe{co2::coroutine_handle<promise_type>::from_promise(*this)}; }
        co2::suspend_never initial_suspend() noexcept { return {}; }
        signal_final final_suspend() noexcept { return {&finished}; }
        void return_void() noexcept { finish(ending::returned); }
        void return_stopped() noexcept { finish(ending::stopped); }

        void return_error(co2::Error error) noexcept {
            code = error.code();
            finish(ending::failed);
        }

#if LEXEC_HAS_EXCEPTIONS
        void unhandled_exception() noexcept { finish(ending::failed); }
#endif

        answer_env get_env() const noexcept { return {}; }
        co2::stop_token get_stop_token() const noexcept { return token; }

        void finish(ending const how) noexcept { end = how; }

        ending end = ending::running;
        std::atomic<bool> finished{false};
        std::error_code code;
        co2::stop_token token;
    };

    explicit probe(co2::coroutine_handle<promise_type> const handle_) noexcept : handle(handle_) {}
    probe(probe &&other) noexcept : handle(other.handle) { other.handle = nullptr; }
    probe(probe const &) = delete;
    probe &operator=(probe const &) = delete;
    probe &operator=(probe &&) = delete;

    ~probe() {
        if (handle) {
            handle.destroy();
        }
    }

    // Once the coroutine has finished.
    ending end() const noexcept {
        if (not handle.promise().finished.load(std::memory_order_acquire)) {
            return ending::running;
        }
        return handle.promise().end;
    }

    ending wait() const noexcept {
        while (not handle.promise().finished.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        return handle.promise().end;
    }

    co2::coroutine_handle<promise_type> handle;
};

// A promise written for the standard: a stop reaches it through unhandled_stopped(), which
// records it, and the coroutine is not resumed. It starts suspended, so that a continuation
// can be set first.
struct standard_probe {
    struct promise_type : lexec::with_awaitable_senders<promise_type> {
        promise_type() noexcept {}

        standard_probe get_return_object() noexcept {
            return standard_probe{co2::coroutine_handle<promise_type>::from_promise(*this)};
        }
        co2::suspend_always initial_suspend() noexcept { return {}; }
        co2::suspend_always final_suspend() noexcept { return {}; }
        void return_void() noexcept { returned = true; }

#if LEXEC_HAS_EXCEPTIONS
        void unhandled_exception() noexcept {}
#endif

        bool returned = false;
    };

    explicit standard_probe(co2::coroutine_handle<promise_type> const handle_) noexcept : handle(handle_) {}
    standard_probe(standard_probe &&other) noexcept : handle(other.handle) { other.handle = nullptr; }
    standard_probe(standard_probe const &) = delete;
    standard_probe &operator=(standard_probe const &) = delete;
    standard_probe &operator=(standard_probe &&) = delete;

    ~standard_probe() {
        if (handle) {
            handle.destroy();
        }
    }

    co2::coroutine_handle<promise_type> handle;
};

// The continuation a standard_probe's stop goes to.
struct stop_target {
    struct promise_type {
        promise_type() noexcept {}

        stop_target get_return_object() noexcept { return stop_target{co2::coroutine_handle<promise_type>::from_promise(*this)}; }
        co2::suspend_always initial_suspend() noexcept { return {}; }
        co2::suspend_always final_suspend() noexcept { return {}; }
        void return_void() noexcept {}

#if LEXEC_HAS_EXCEPTIONS
        void unhandled_exception() noexcept {}
#endif

        co2::coroutine_handle<> unhandled_stopped() noexcept {
            ++stops;
            return co2::noop_coroutine();
        }

        int stops = 0;
    };

    explicit stop_target(co2::coroutine_handle<promise_type> const handle_) noexcept : handle(handle_) {}
    stop_target(stop_target &&other) noexcept : handle(other.handle) { other.handle = nullptr; }
    stop_target(stop_target const &) = delete;
    stop_target &operator=(stop_target const &) = delete;
    stop_target &operator=(stop_target &&) = delete;

    ~stop_target() {
        if (handle) {
            handle.destroy();
        }
    }

    co2::coroutine_handle<promise_type> handle;
};

struct add_one {
    int operator()(int const v) const noexcept { return v + 1; }
};

// Adapts a sender by adding one to its value before it is awaited.
struct plus_one_adaptor {
    template <class Sndr>
    auto operator()(Sndr &&sndr) const {
        return lexec::then(static_cast<Sndr &&>(sndr), add_one{});
    }
};

// A sender of 1 whose attributes ask that it be adapted before it is awaited.
struct adaptable_sender {
    using sender_concept = lexec::sender_t;
    using completion_signatures = lexec::completion_signatures<lexec::set_value_t(int)>;

    struct attrs {
        plus_one_adaptor query(lexec::get_await_completion_adaptor_t) const noexcept { return {}; }
    };

    attrs get_env() const noexcept { return {}; }

    template <class Rcvr>
    auto connect(Rcvr rcvr) const noexcept {
        return lexec::connect(lexec::just(1), std::move(rcvr));
    }
};

// An awaiter that is not a sender: it produces 7 without suspending.
struct ready_seven {
    bool await_ready() const noexcept { return true; }
    void await_suspend(co2::coroutine_handle<>) const noexcept {}
    int await_resume() const noexcept { return 7; }
};

// Customizes how it is awaited in a probe.
struct customized {
    ready_seven as_awaitable(probe::promise_type &) const noexcept { return {}; }
};

using probe_promise = probe::promise_type;
using just_one = decltype(lexec::just(1));

// A sender is awaited by an awaitable made for the promise, in the promise's environment,
// which adds co2's stop token since the promise's own environment has none.
static_assert(std::is_same_v<decltype(lexec::as_awaitable(lexec::just(1), std::declval<probe_promise &>())),
                             lexec::detail::sender_awaitable<just_one, probe_promise>>);
static_assert(lexec::detail::adds_co2_token_v<probe_promise>);
static_assert(std::is_same_v<lexec::stop_token_of_t<lexec::detail::await_env_t<probe_promise>>, lexec::coro::stop_token>);
static_assert(not lexec::detail::adds_co2_token_v<standard_probe::promise_type>);
static_assert(std::is_same_v<lexec::detail::sender_awaitable<just_one, probe_promise>::value_type, int>);
static_assert(std::is_same_v<lexec::detail::sender_awaitable<decltype(lexec::just(1, 2.5)), probe_promise>::value_type,
                             std::tuple<int, double>>);
// An awaiter, or anything else, is awaited as it is; a customization is asked first.
static_assert(std::is_same_v<decltype(lexec::as_awaitable(ready_seven{}, std::declval<probe_promise &>())), ready_seven &&>);
static_assert(std::is_same_v<decltype(lexec::as_awaitable(customized{}, std::declval<probe_promise &>())), ready_seven>);
static_assert(std::is_same_v<decltype(lexec::as_awaitable(42, std::declval<probe_promise &>())), int &&>);

auto await_value(int &out) CO2_BEG(probe, (out)) {
    CO2_AWAIT_SET(out, lexec::just(41) | lexec::then(add_one{}));
    CO2_RETURN();
}
CO2_END

auto await_answer(int &out) CO2_BEG(probe, (out)) {
    CO2_AWAIT_SET(out, lexec::read_env(get_answer));
    CO2_RETURN();
}
CO2_END

template <class Awaited>
auto await_int(Awaited awaited, int &out) CO2_BEG(probe, (awaited, out)) {
    CO2_AWAIT_SET(out, std::move(awaited));
    CO2_RETURN();
}
CO2_END

template <class Sndr>
auto await_then_mark(Sndr sndr, bool &reached) CO2_BEG(probe, (sndr, reached)) {
    CO2_AWAIT(std::move(sndr));
    reached = true;
    CO2_RETURN();
}
CO2_END

struct stop_requested_of {
    bool operator()(lexec::coro::stop_token const stop) const noexcept { return stop.stop_requested(); }
};

auto await_stop_requested(co2::stop_token token, bool &requested) CO2_BEG(probe, (token, requested)) {
    CO2_AWAIT_SET(requested, lexec::read_env(lexec::get_stop_token) | lexec::then(stop_requested_of{}));
    CO2_RETURN();
}
CO2_END

auto await_many(int count, int &sum) CO2_BEG(probe, (count, sum), int i{}; int one{};) {
    for (i = 0; i < count; ++i) {
        CO2_AWAIT_SET(one, lexec::just(1));
        sum += one;
    }
    CO2_RETURN();
}
CO2_END

auto await_on(lexec::detail::run_loop_scheduler sch, std::thread::id &ran_on) CO2_BEG(probe, (sch, ran_on)) {
    CO2_AWAIT(lexec::schedule(sch));
    ran_on = std::this_thread::get_id();
    CO2_RETURN();
}
CO2_END

template <class Sndr>
auto standard_await(Sndr sndr, bool &reached) CO2_BEG(standard_probe, (sndr, reached)) {
    CO2_AWAIT(std::move(sndr));
    reached = true;
    CO2_RETURN();
}
CO2_END

auto unused_target() CO2_BEG(stop_target, ()) { CO2_RETURN(); }
CO2_END

#if LEXEC_HAS_EXCEPTIONS
// Moves without throwing, but throws when copied.
struct throwing_copy {
    throwing_copy() = default;
    throwing_copy(throwing_copy &&) noexcept = default;
    throwing_copy(throwing_copy const &) { throw std::runtime_error{"copy"}; }
    throwing_copy &operator=(throwing_copy &&) noexcept = default;
    throwing_copy &operator=(throwing_copy const &) = delete;
    ~throwing_copy() = default;
};

// Declares set_value_t(throwing_copy), and sends the value it holds as an lvalue.
struct lvalue_sender {
    using sender_concept = lexec::sender_t;
    using completion_signatures = lexec::completion_signatures<lexec::set_value_t(throwing_copy)>;

    template <class Rcvr>
    struct operation {
        using operation_state_concept = lexec::operation_state_t;

        void start() & noexcept { lexec::set_value(std::move(rcvr), value); }

        Rcvr rcvr;
        throwing_copy value;
    };

    template <class Rcvr>
    operation<Rcvr> connect(Rcvr rcvr) const noexcept {
        return {std::move(rcvr), {}};
    }
};

// Storing such a value can fail even though moving it cannot.
static_assert(lexec::detail::sender_awaitable<lvalue_sender, probe_promise>::may_fail);
#endif

TEST_CASE("a sender awaited through with_awaitable_senders produces its value") {
    auto value = 0;
    auto const coroutine = await_value(value);
    CHECK(coroutine.end() == ending::returned);
    CHECK(value == 42);
}

TEST_CASE("an awaited sender sees the forwarding queries of the promise's environment") {
    auto value = 0;
    auto const coroutine = await_answer(value);
    CHECK(coroutine.end() == ending::returned);
    CHECK(value == 42);
}

TEST_CASE("a sender's attributes can adapt it before it is awaited") {
    auto value = 0;
    auto const coroutine = await_int(adaptable_sender{}, value);
    CHECK(coroutine.end() == ending::returned);
    CHECK(value == 2);
}

TEST_CASE("an awaitable customized for the promise, or an awaiter, is awaited as it is") {
    auto customized_value = 0;
    auto const first = await_int(customized{}, customized_value);
    CHECK(customized_value == 7);
    auto awaiter_value = 0;
    auto const second = await_int(ready_seven{}, awaiter_value);
    CHECK(awaiter_value == 7);
}

TEST_CASE("a stopped sender ends the coroutine through return_stopped") {
    auto reached = false;
    auto const coroutine = await_then_mark(lexec::just_stopped(), reached);
    CHECK(coroutine.end() == ending::stopped);
    CHECK_FALSE(reached);
}

TEST_CASE("an awaited error code ends the coroutine through return_error") {
    auto reached = false;
    auto const coroutine = await_then_mark(lexec::just_error(std::make_error_code(std::errc::timed_out)), reached);
    CHECK(coroutine.end() == ending::failed);
    CHECK(coroutine.handle.promise().code == std::errc::timed_out);
    CHECK_FALSE(reached);
}

#if LEXEC_HAS_EXCEPTIONS
TEST_CASE("any other awaited error ends the coroutine as an exception") {
    auto reached = false;
    auto const coroutine = await_then_mark(lexec::just_error(42), reached);
    CHECK(coroutine.end() == ending::failed);
    CHECK(coroutine.handle.promise().code == co2::Errc::unhandled_exception);
    CHECK_FALSE(reached);
}
#endif

#if LEXEC_HAS_EXCEPTIONS
TEST_CASE("a zero error code is an error too") {
    auto reached = false;
    auto const coroutine = await_then_mark(lexec::just_error(std::error_code{}), reached);
    CHECK(coroutine.end() == ending::failed);
    CHECK_FALSE(reached);
}

TEST_CASE("a value that cannot be stored ends the coroutine with that error") {
    auto reached = false;
    auto const coroutine = await_then_mark(lvalue_sender{}, reached);
    CHECK(coroutine.end() == ending::failed);
    CHECK(coroutine.handle.promise().code == co2::Errc::unhandled_exception);
    CHECK_FALSE(reached);
}
#endif

TEST_CASE("an awaited sender sees the promise's co2 stop token") {
    auto source = co2::stop_source{};
    source.request_stop();
    auto requested = false;
    auto const coroutine = await_stop_requested(source.get_token(), requested);
    CHECK(coroutine.end() == ending::returned);
    CHECK(requested);
}

TEST_CASE("awaiting senders that complete synchronously does not grow the stack") {
    auto sum = 0;
    auto const coroutine = await_many(100'000, sum);
    CHECK(coroutine.end() == ending::returned);
    CHECK(sum == 100'000);
}

TEST_CASE("an awaited sender that completes on another thread resumes the coroutine there") {
    auto loop = lexec_test::loop_thread{};
    auto ran_on = std::thread::id{};
    auto const coroutine = await_on(loop.scheduler(), ran_on);
    CHECK(coroutine.wait() == ending::returned);
    auto const resumed_on_loop = ran_on == loop.id();
    CHECK(resumed_on_loop);
}

TEST_CASE("a stop reaches a promise written for the standard through unhandled_stopped") {
    auto target = unused_target();
    auto reached = false;
    auto const coroutine = standard_await(lexec::just_stopped(), reached);
    coroutine.handle.promise().set_continuation(target.handle);
    coroutine.handle.resume();
    CHECK(target.handle.promise().stops == 1);
    CHECK_FALSE(reached);
    CHECK_FALSE(coroutine.handle.done());
}

TEST_CASE("a value reaches a promise written for the standard as usual") {
    auto target = unused_target();
    auto reached = false;
    auto const coroutine = standard_await(lexec::just(), reached);
    coroutine.handle.promise().set_continuation(target.handle);
    coroutine.handle.resume();
    CHECK(reached);
    CHECK(coroutine.handle.promise().returned);
    CHECK(target.handle.promise().stops == 0);
}

} // namespace as_awaitable_test

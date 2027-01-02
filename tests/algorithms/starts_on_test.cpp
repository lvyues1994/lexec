#include "../support/loop_thread.hpp"
#include "../support/test_receivers.hpp"
#include "../support/test_senders.hpp"

#include <lexec/execution.hpp>

#include <doctest/doctest.h>

#include <memory>
#include <thread>
#include <tuple>
#include <type_traits>
#include <utility>

namespace starts_on_test {

using lexec::completion_signatures;
using lexec::completion_signatures_of_t;
using lexec::set_value_t;

// starts_on is lowered to let_value, whose completions need no environment.
static_assert(std::is_same_v<completion_signatures_of_t<decltype(lexec::starts_on(lexec::inline_scheduler{}, lexec::just(1)))>,
                             completion_signatures<set_value_t(int)>>);

using start_only = lexec::prop<lexec::get_start_scheduler_t, lexec::inline_scheduler>;
using current_only = lexec::prop<lexec::get_scheduler_t, lexec::inline_scheduler>;
using round_trip = decltype(lexec::on(lexec::inline_scheduler{}, lexec::just(1)));
static_assert(lexec::is_dependent_sender_v<round_trip>);
static_assert(lexec::is_sender_in_v<round_trip, start_only>);
static_assert(not lexec::is_sender_in_v<round_trip, current_only>);
static_assert(not lexec::is_sender_in_v<round_trip, lexec::env<>>);
static_assert(not std::is_invocable_v<lexec::connect_t, round_trip, lexec_test::checked_receiver<set_value_t(int)>>);

template <class Child>
using with_closure = decltype(lexec::on(std::declval<Child>(), lexec::inline_scheduler{}, lexec::unstoppable));

// just completes where it is started, so it answers the completion query with the start
// scheduler. The current scheduler alone does not tell, nor does a sender without attributes.
static_assert(lexec::is_sender_in_v<with_closure<decltype(lexec::just(1))>, start_only>);
static_assert(not lexec::is_sender_in_v<with_closure<decltype(lexec::just(1))>, current_only>);
static_assert(not lexec::is_sender_in_v<with_closure<lexec_test::value_or_stopped_sender>,
                                       lexec::env<current_only, start_only>>);
static_assert(lexec::is_sender_in_v<with_closure<round_trip>, start_only>);
using error_trip = decltype(lexec::on(lexec::inline_scheduler{}, lexec::just_error(1)));
static_assert(not lexec::is_sender_in_v<with_closure<error_trip>, start_only>);

struct allocator_sender {
    using sender_concept = lexec::sender_t;
    using completion_signatures = lexec::completion_signatures<set_value_t(int)>;

    template <class Rcvr>
    auto connect(Rcvr rcvr) const {
        static_assert(std::is_invocable_v<lexec::get_allocator_t, lexec::env_of_t<Rcvr>>);
        return lexec::connect(lexec::just(42), std::move(rcvr));
    }
};

struct make_allocator_sender {
    allocator_sender operator()() const noexcept { return {}; }
};

struct pass_on {
    auto operator()(int const v) const noexcept { return lexec::just(v); }
};

// Asking where a sender completes with a value does not connect a child that needs the
// allocator the environment lacks, even through a same-thread destination or an on, and
// neither does asking about errors where a destination hides where they happen. A
// same-thread destination says no more than its predecessor does.
using allocator_let = decltype(lexec::let_value(lexec::just(), make_allocator_sender{}));
using after_allocator_let = decltype(lexec::let_value(std::declval<allocator_let>(), pass_on{}));
using allocator_let_inline =
    decltype(std::declval<after_allocator_let>() | lexec::continues_on(lexec::inline_scheduler{}));
static_assert(not std::is_invocable_v<lexec::get_completion_scheduler_t<set_value_t>,
                                      lexec::env_of_t<allocator_let_inline>, start_only>);
static_assert(not std::is_invocable_v<
              lexec::get_completion_scheduler_t<set_value_t>,
              lexec::env_of_t<decltype(lexec::on(lexec::inline_scheduler{}, std::declval<after_allocator_let>()))>,
              start_only>);
using allocator_let_onto_pool =
    decltype(lexec::starts_on(std::declval<lexec::detail::pool_scheduler>(), std::declval<after_allocator_let>()) |
             lexec::continues_on(std::declval<lexec::detail::pool_scheduler>()));
static_assert(not std::is_invocable_v<lexec::get_completion_scheduler_t<lexec::set_error_t>,
                                      lexec::env_of_t<allocator_let_onto_pool>, start_only>);
static_assert(not std::is_invocable_v<lexec::get_completion_domain_t<lexec::set_error_t>,
                                      lexec::env_of_t<allocator_let_onto_pool>, start_only>);

struct pinned_env {
    pinned_env() = default;
    pinned_env(pinned_env &&) = delete;

    lexec::inline_scheduler query(lexec::get_start_scheduler_t) const noexcept { return {}; }
};

struct borrowed_query {
    template <class Env, std::enable_if_t<std::is_copy_constructible_v<Env>, int> = 0>
    int operator()(Env const &) const noexcept { return 42; }
};

using borrowed_trip = decltype(lexec::on(lexec::inline_scheduler{}, lexec::read_env(borrowed_query{})));
static_assert(lexec::is_sender_in_v<with_closure<borrowed_trip>, pinned_env const &>);

// starts_on's initial schedule also supplies a start scheduler without an ambient one, when
// it says where it completes: a same-thread scheduler does not.
using run_loop_launch = decltype(lexec::starts_on(std::declval<lexec::detail::run_loop_scheduler>(),
                                                  lexec::read_env(lexec::get_start_scheduler)));
static_assert(lexec::is_sender_in_v<run_loop_launch, lexec::env<>>);
using inline_launch =
    decltype(lexec::starts_on(lexec::inline_scheduler{}, lexec::read_env(lexec::get_start_scheduler)));
static_assert(not lexec::is_sender_in_v<inline_launch, lexec::env<>>);

template <class Tag, class Sndr, class Env>
using completion_scheduler_in = decltype(lexec::get_completion_scheduler<Tag>(std::declval<lexec::env_of_t<Sndr>>(),
                                                                              std::declval<Env>()));

template <class Tag, class Sndr, class Env>
using completion_domain_in = decltype(lexec::get_completion_domain<Tag>(std::declval<lexec::env_of_t<Sndr>>(),
                                                                        std::declval<Env>()));

// starts_on's child completes in the environment it is started in. A domain named further
// out does not show through next to the scheduler it starts on, so the completion domain
// is that scheduler's, as its completion scheduler is.
struct outer_domain {};
using outer_env = lexec::env<lexec::prop<lexec::get_domain_t, outer_domain>, start_only>;
using pool_scheduler = lexec::detail::pool_scheduler;
using pool_start = decltype(lexec::starts_on(std::declval<pool_scheduler>(), lexec::just()));
static_assert(std::is_same_v<completion_scheduler_in<set_value_t, pool_start, outer_env>, pool_scheduler>);
static_assert(std::is_same_v<completion_domain_in<set_value_t, pool_start, outer_env>, lexec::detail::pool_domain>);
static_assert(std::is_same_v<completion_domain_in<void, pool_start, outer_env>, lexec::detail::pool_domain>);

// Stopped and error completions come from the child, in that environment, and from the
// schedule, which stops only when a stop can be requested. Only a channel with one source
// names a completion scheduler.
using run_loop_scheduler = lexec::detail::run_loop_scheduler;
using stoppable_start_only =
    lexec::env<start_only, lexec::prop<lexec::get_stop_token_t, lexec::inplace_stop_token>>;
using value_start = decltype(lexec::starts_on(std::declval<run_loop_scheduler>(), lexec::just(1)));
static_assert(std::is_same_v<completion_scheduler_in<lexec::set_stopped_t, value_start, stoppable_start_only>,
                             run_loop_scheduler>);
static_assert(not std::is_invocable_v<lexec::get_completion_scheduler_t<lexec::set_stopped_t>,
                                      lexec::env_of_t<value_start>, start_only>);
using stopped_start = decltype(lexec::starts_on(std::declval<run_loop_scheduler>(), lexec::just_stopped()));
static_assert(not std::is_invocable_v<lexec::get_completion_scheduler_t<lexec::set_stopped_t>,
                                      lexec::env_of_t<stopped_start>, stoppable_start_only>);
static_assert(std::is_same_v<completion_domain_in<lexec::set_stopped_t, stopped_start, stoppable_start_only>,
                             lexec::default_domain>);
using error_start = decltype(lexec::starts_on(lexec::inline_scheduler{}, lexec::just_error(1)));
static_assert(std::is_same_v<completion_scheduler_in<lexec::set_error_t, error_start, start_only>, lexec::inline_scheduler>);
static_assert(not std::is_invocable_v<lexec::get_completion_domain_t<lexec::set_stopped_t>, lexec::env_of_t<error_start>,
                                      start_only>);

// starts_on connects its child in an environment that holds a copy of the receiver's when
// that is returned by value, as sync_wait's is. A child that says where it completes only
// in that environment is asked in such a copy, so that a following on finds where to return.
using sync_wait_env = lexec::detail::sync_wait_env;

template <class Connected>
struct connected_env_only_attrs {
    template <class Env, std::enable_if_t<std::is_same_v<Env, Connected>, int> = 0>
    run_loop_scheduler query(lexec::get_completion_scheduler_t<set_value_t>, Env const &env) const noexcept {
        return lexec::get_start_scheduler(env);
    }
};

template <class Connected>
struct connected_env_only_sender {
    using sender_concept = lexec::sender_t;
    using completion_signatures = lexec::completion_signatures<set_value_t(int)>;

    connected_env_only_attrs<Connected> get_env() const noexcept { return {}; }

    template <class Rcvr>
    auto connect(Rcvr rcvr) const noexcept {
        return lexec::connect(lexec::just(1), std::move(rcvr));
    }
};

template <class Env>
using child_env_of = lexec::detail::starts_on_child_env_t<run_loop_scheduler, Env>;
using child_of_sync_wait = connected_env_only_sender<child_env_of<sync_wait_env>>;
using connected_env_only_start = decltype(lexec::starts_on(std::declval<run_loop_scheduler>(), child_of_sync_wait{}));
static_assert(std::is_same_v<completion_scheduler_in<set_value_t, connected_env_only_start, sync_wait_env>,
                             run_loop_scheduler>);
static_assert(lexec::is_sender_in_v<decltype(std::declval<connected_env_only_start>() |
                                             lexec::on(std::declval<run_loop_scheduler>(), lexec::unstoppable)),
                                    sync_wait_env>);

// A starts_on inside another is connected with the outer one's let receiver, which returns
// its environment by value, so its child is asked in a copy of that one too.
using nested_child = connected_env_only_sender<child_env_of<child_env_of<sync_wait_env>>>;
using nested_start = decltype(lexec::starts_on(std::declval<run_loop_scheduler>(),
                                               lexec::starts_on(std::declval<run_loop_scheduler>(), nested_child{})));
static_assert(std::is_same_v<completion_scheduler_in<set_value_t, nested_start, sync_wait_env>, run_loop_scheduler>);

// on is lowered before it is connected, so it reports what the sender it is lowered to
// reports. A round trip completes where it started, in that scheduler's domain.
using pool_start_env = lexec::env<lexec::prop<lexec::get_start_scheduler_t, pool_scheduler>, current_only>;
using pool_trip = decltype(lexec::on(lexec::inline_scheduler{}, lexec::just()));
static_assert(std::is_same_v<completion_scheduler_in<set_value_t, pool_trip, pool_start_env>, pool_scheduler>);
static_assert(std::is_same_v<completion_domain_in<set_value_t, pool_trip, pool_start_env>, lexec::detail::pool_domain>);

// Its errors are delivered on the start scheduler only if scheduling there succeeds.
using error_trip_on_pool = decltype(lexec::on(std::declval<pool_scheduler>(), lexec::just_error(1)));
static_assert(not std::is_invocable_v<lexec::get_completion_scheduler_t<lexec::set_error_t>,
                                      lexec::env_of_t<error_trip_on_pool>, pool_start_env>);

// A return to a scheduler that is not a same-thread one answers for itself, without a
// copy of the closure, which can be move-only.
struct move_only_value {
    std::unique_ptr<int> value;
    int operator()() const noexcept { return *value; }
};
using run_loop_start = lexec::prop<lexec::get_start_scheduler_t, run_loop_scheduler>;
using move_only_closure =
    decltype(lexec::on(lexec::just(), std::declval<run_loop_scheduler>(), lexec::then(std::declval<move_only_value>())));
static_assert(std::is_same_v<completion_scheduler_in<set_value_t, move_only_closure, run_loop_start>, run_loop_scheduler>);

// A same-thread return is found by calling the closure through a const reference: only
// where that is valid and cannot throw, as the query cannot. Domains are only computed.
struct rvalue_only_closure : lexec::sender_adaptor_closure<rvalue_only_closure> {
    template <class Sndr>
    auto operator()(Sndr &&sndr) && noexcept -> decltype(lexec::unstoppable(std::declval<Sndr>())) {
        return lexec::unstoppable(static_cast<Sndr &&>(sndr));
    }
};
struct throwing_copy {
    throwing_copy() = default;
    throwing_copy(throwing_copy const &) noexcept(false) {}
    throwing_copy(throwing_copy &&) = default;
    void operator()() const noexcept {}
};
template <class Closure>
using same_thread_return = decltype(lexec::on(lexec::just(), lexec::inline_scheduler{}, std::declval<Closure>()));
using throwing_copy_return = same_thread_return<decltype(lexec::then(throwing_copy{}))>;
static_assert(std::is_same_v<completion_scheduler_in<set_value_t, same_thread_return<lexec::unstoppable_t>, start_only>,
                             lexec::inline_scheduler>);
static_assert(not std::is_invocable_v<lexec::get_completion_scheduler_t<set_value_t>,
                                      lexec::env_of_t<same_thread_return<rvalue_only_closure>>, start_only>);
static_assert(not std::is_invocable_v<lexec::get_completion_scheduler_t<set_value_t>, lexec::env_of_t<throwing_copy_return>,
                                      start_only>);
static_assert(std::is_same_v<completion_domain_in<set_value_t, throwing_copy_return, start_only>, lexec::default_domain>);

// The stand-in for the child copies as the child does, so a closure that copies its input
// is applied to it as it would be to the child.
struct copying_closure : lexec::sender_adaptor_closure<copying_closure> {
    template <class Sndr>
    auto operator()(Sndr const &sndr) const noexcept(std::is_nothrow_copy_constructible_v<Sndr>)
        -> decltype(lexec::unstoppable(Sndr(sndr))) {
        return lexec::unstoppable(Sndr(sndr));
    }
};
static_assert(std::is_same_v<completion_scheduler_in<set_value_t, same_thread_return<copying_closure>, start_only>,
                             lexec::inline_scheduler>);

// A loop closure connects its child again as an lvalue for each iteration, which the
// stand-in for the child supports as the child does.
using looped_return = same_thread_return<decltype(lexec::repeat_n(1))>;
static_assert(std::is_same_v<completion_domain_in<lexec::set_stopped_t, looped_return, stoppable_start_only>,
                             lexec::default_domain>);

TEST_CASE("starts_on starts the sender on the scheduler, which it sees as its start scheduler only") {
    auto other = lexec_test::loop_thread{};
    auto const result = lexec::sync_wait(lexec::starts_on(
        other.scheduler(),
        lexec::when_all(lexec::read_env(lexec::get_start_scheduler), lexec::read_env(lexec::get_scheduler)) |
            lexec::then([](auto start_sch, auto current_sch) noexcept {
                return std::tuple{start_sch, current_sch, std::this_thread::get_id()};
            })));
    auto const [start_sch, current_sch, ran_on] = std::get<0>(*result);
    auto const starts_on_other = start_sch == other.scheduler();
    auto const current_is_the_receivers = current_sch != other.scheduler();
    auto const runs_on_other = ran_on == other.id();
    CHECK(starts_on_other);
    CHECK(current_is_the_receivers);
    CHECK(runs_on_other);
}

TEST_CASE("on returns to the start scheduler even when the current scheduler differs") {
    auto other = lexec_test::loop_thread{};
    auto current = lexec_test::loop_thread{};
    auto const result = lexec::sync_wait(
        lexec::on(other.scheduler(), lexec::just() | lexec::then([]() noexcept { return std::this_thread::get_id(); })) |
        lexec::write_env(lexec::prop{lexec::get_scheduler, current.scheduler()}) |
        lexec::then([](std::thread::id worker) noexcept { return std::pair{worker, std::this_thread::get_id()}; }));
    auto const ran_on_other = std::get<0>(*result).first == other.id();
    auto const returned_here = std::get<0>(*result).second == std::this_thread::get_id();
    CHECK(ran_on_other);
    CHECK(returned_here);
}

TEST_CASE("on connects with only a start scheduler") {
    auto log = lexec_test::completion_log{};
    auto op = lexec::connect(lexec::on(lexec::inline_scheduler{}, lexec::just(1)) |
                                 lexec::write_env(start_only{lexec::get_start_scheduler, lexec::inline_scheduler{}}),
                             lexec_test::checked_receiver<set_value_t(int)>{&log});
    lexec::start(op);
    CHECK(log.value_count == 1);
}

TEST_CASE("a closure after on returns to the inner round trip's destination") {
    auto work = lexec_test::loop_thread{};
    auto current = lexec_test::loop_thread{};
    auto const check = [&](auto child) {
        auto const result = lexec::sync_wait(
            lexec::on(work.scheduler(), std::move(child)) |
            lexec::on(work.scheduler(), lexec::then([]() noexcept { return std::this_thread::get_id(); })) |
            lexec::then([](auto id) noexcept { return std::pair{id, std::this_thread::get_id()}; }) |
            lexec::write_env(lexec::prop{lexec::get_scheduler, current.scheduler()}));
        REQUIRE(result.has_value());
        auto const ran_on_work = std::get<0>(*result).first == work.id();
        auto const returned_here = std::get<0>(*result).second == std::this_thread::get_id();
        CHECK(ran_on_work);
        CHECK(returned_here);
    };
    check(lexec::just());
    check(lexec::when_all(lexec::just(), lexec::just()));
}

TEST_CASE("on can report its return scheduler before the child's allocator is available") {
    auto const inner = lexec::let_value(lexec::just(), []() noexcept { return allocator_sender{}; });
    auto const child = lexec::let_value(lexec::just(), [inner]() noexcept { return inner; });
    auto const trip = lexec::on(lexec::inline_scheduler{}, child);
    static_assert(std::is_invocable_v<lexec::get_completion_scheduler_t<set_value_t>, lexec::env_of_t<decltype(trip)>,
                                     run_loop_start>);
    auto const result = lexec::sync_wait(trip | lexec::on(lexec::inline_scheduler{}, lexec::unstoppable) |
                                         lexec::write_env(lexec::prop{lexec::get_allocator, std::allocator<int>{}}));
    REQUIRE(result.has_value());
    CHECK(std::get<0>(*result) == 42);
}

TEST_CASE("on after starts_on returns to the child's actual completion scheduler") {
    auto source = lexec_test::loop_thread{};
    auto work = lexec_test::loop_thread{};
    auto scope = lexec::counting_scope{};
    auto const check = [&](auto child, std::thread::id expected) {
        auto const result = lexec::sync_wait(
            lexec::starts_on(source.scheduler(), std::move(child)) |
            lexec::then([]() noexcept { return std::this_thread::get_id(); }) |
            lexec::on(work.scheduler(), lexec::then([](auto id) noexcept {
                          return std::pair{id, std::this_thread::get_id()};
                      })) |
            lexec::then([](auto ids) noexcept { return std::tuple{ids.first, ids.second, std::this_thread::get_id()}; }));
        REQUIRE(result.has_value());
        auto const [before, inside, after] = std::get<0>(*result);
        CHECK((before == expected));
        CHECK((inside == work.id()));
        CHECK((after == before));
    };
    auto trip = lexec::on(work.scheduler(), lexec::schedule(source.scheduler()));
    check(scope.get_token().wrap(std::move(trip)), source.id());
    auto destination = lexec_test::loop_thread{};
    auto const there = lexec::schedule(destination.scheduler());
    check(there, destination.id());
    check(there | lexec::continues_on(lexec::inline_scheduler{}), destination.id());
    check(there | lexec::continues_on(lexec::trampoline_scheduler{}), destination.id());
}

TEST_CASE("on after starts_on asks a child where it completes in the environment it is connected with") {
    auto source = lexec_test::loop_thread{};
    auto work = lexec_test::loop_thread{};
    auto const result = lexec::sync_wait(
        lexec::starts_on(source.scheduler(), child_of_sync_wait{}) |
        lexec::on(work.scheduler(), lexec::then([](int v) noexcept { return std::pair{v, std::this_thread::get_id()}; })));
    REQUIRE(result.has_value());
    auto const [value, inside] = std::get<0>(*result);
    CHECK(value == 1);
    CHECK((inside == work.id()));
}

TEST_CASE("starts_on and on connect as const lvalues, as a loop connects its child each iteration") {
    auto other = lexec_test::loop_thread{};
    auto const started = lexec::starts_on(other.scheduler(), lexec::just(1));
    CHECK(std::get<0>(*lexec::sync_wait(started)) == 1);
    auto const there_and_back = lexec::on(other.scheduler(), lexec::just(2));
    CHECK(std::get<0>(*lexec::sync_wait(there_and_back)) == 2);

    auto count = 0;
    lexec::sync_wait(lexec::repeat_until(lexec::on(other.scheduler(), lexec::just()) |
                                         lexec::then([&count]() noexcept { return ++count == 3; })));
    CHECK(count == 3);
}

TEST_CASE("on after a return to a same-thread scheduler returns where that return completed") {
    auto worker = lexec_test::loop_thread{};
    auto other = lexec_test::loop_thread{};
    auto const inline_start = start_only{lexec::get_start_scheduler, lexec::inline_scheduler{}};
    // The inline start scheduler makes each round trip complete where its work completed.
    auto const closure_form = lexec::sync_wait(
        lexec::on(lexec::just(), worker.scheduler(), lexec::unstoppable) |
        lexec::then([]() noexcept { return std::this_thread::get_id(); }) |
        lexec::on(other.scheduler(), lexec::then([](std::thread::id before) noexcept { return before; })) |
        lexec::then([](std::thread::id before) noexcept { return std::pair{before, std::this_thread::get_id()}; }) |
        lexec::write_env(inline_start));
    auto const trip = lexec::sync_wait(
        lexec::on(other.scheduler(), lexec::schedule(worker.scheduler())) |
        lexec::then([]() noexcept { return std::this_thread::get_id(); }) |
        lexec::on(other.scheduler(), lexec::then([](std::thread::id before) noexcept { return before; })) |
        lexec::then([](std::thread::id before) noexcept { return std::pair{before, std::this_thread::get_id()}; }) |
        lexec::write_env(inline_start));
    REQUIRE(closure_form.has_value());
    REQUIRE(trip.has_value());
    for (auto const &[before, after] : {std::get<0>(*closure_form), std::get<0>(*trip)}) {
        auto const completed_on_worker = before == worker.id();
        auto const returned_to_worker = after == worker.id();
        CHECK(completed_on_worker);
        CHECK(returned_to_worker);
    }
}

TEST_CASE("on(sch, sndr) reports its start scheduler for stopped completions too") {
    auto start = lexec::run_loop{};
    auto launch = lexec::run_loop{};
    auto elsewhere = lexec::run_loop{};
    auto const trip = lexec::on(launch.get_scheduler(), lexec::schedule(elsewhere.get_scheduler()));
    auto const reported = lexec::get_completion_scheduler<lexec::set_stopped_t>(
        lexec::get_env(trip), lexec::prop{lexec::get_start_scheduler, start.get_scheduler()});
    auto const is_start = reported == start.get_scheduler();
    CHECK(is_start);
}

TEST_CASE("on with a closure runs the closure on the scheduler and completes where the sender did") {
    auto source = lexec_test::loop_thread{};
    auto other = lexec_test::loop_thread{};
    auto const result = lexec::sync_wait(
        lexec::just(1) | lexec::continues_on(source.scheduler()) |
        lexec::on(other.scheduler(),
                  lexec::then([](int v) noexcept { return std::pair{v + 1, std::this_thread::get_id()}; })) |
        lexec::then([](std::pair<int, std::thread::id> step) noexcept {
            return std::tuple{step.first, step.second, std::this_thread::get_id()};
        }));
    auto const [value, worker, finisher] = std::get<0>(*result);
    auto const ran_on_other = worker == other.id();
    auto const returned_to_source = finisher == source.id();
    CHECK(value == 2);
    CHECK(ran_on_other);
    CHECK(returned_to_source);
}

} // namespace starts_on_test

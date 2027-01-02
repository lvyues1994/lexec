#include "../support/allocation_counter.hpp"

#include <lexec/coro/co2.hpp>
#include <lexec/coro/task.hpp>
#include <lexec/execution.hpp>

#include <co2/co2.hpp>

#include <doctest/doctest.h>

#include <cstddef>
#include <exception>
#include <new>
#include <set>
#include <thread>
#include <tuple>
#include <type_traits>
#include <utility>

namespace {

auto hop_many(lexec::detail::pool_scheduler sch, int count) CO2_BEG(co2::Task<int>, (sch, count), int i{};) {
    for (i = 0; i < count; ++i) {
        CO2_AWAIT(lexec::schedule(sch));
    }
    CO2_RETURN(count);
}
CO2_END

auto hop_many_in_a_task(lexec::detail::pool_scheduler sch, int count) CO2_BEG(lexec::task<int>, (sch, count), int i{};) {
    for (i = 0; i < count; ++i) {
        CO2_AWAIT(lexec::schedule(sch));
    }
    CO2_RETURN(count);
}
CO2_END

struct small_slot {
    static constexpr std::size_t await_storage_size = 8 * sizeof(void *);
};

auto hop_many_in_a_small_task(lexec::detail::pool_scheduler sch, int count)
    CO2_BEG((lexec::task<int, small_slot>), (sch, count), int i{};) {
    for (i = 0; i < count; ++i) {
        CO2_AWAIT(lexec::schedule(sch));
    }
    CO2_RETURN(count);
}
CO2_END

auto just_value() CO2_BEG(co2::Task<int>, ()) {
    CO2_RETURN(5);
}
CO2_END

auto task_token(int &starts) CO2_BEG(co2::Task<co2::stop_token>, (starts), co2::stop_token token;) {
    ++starts;
    CO2_AWAIT_SET(token, co2::getStopToken());
    CO2_RETURN(token);
}
CO2_END

struct allocation_receiver {
    using receiver_concept = lexec::receiver_t;

    void set_value(co2::stop_token) && noexcept { ++calls; }
    void set_stopped() && noexcept { ++calls; }
    void set_error(std::exception_ptr e) && noexcept {
        ++calls;
        error = std::move(e);
    }

    int &calls;
    std::exception_ptr &error;
};

// MSVC constructs a module's thread_local objects when a thread starts, so measuring
// begins only after every worker has run work.
void wait_until_workers_started(lexec::static_thread_pool &pool) {
    auto workers = std::set<std::thread::id>{};
    while (workers.size() < pool.available_parallelism()) {
        auto const ran_on = lexec::sync_wait(lexec::schedule(pool.get_scheduler()) |
                                             lexec::then([]() noexcept { return std::this_thread::get_id(); }));
        workers.insert(std::get<0>(*ran_on));
    }
}

using schedule_awaiter =
    lexec::detail::sender_awaitable<decltype(lexec::schedule(std::declval<lexec::detail::pool_scheduler>())), void>;

static_assert(sizeof(std::exception_ptr) != sizeof(void *) or co2::detail::AwaitSlot<>::isInline<schedule_awaiter>(),
              "awaiting schedule on a pool must fit co2's inline awaiter slot");

} // namespace

TEST_CASE("awaiting schedule on a pool allocates nothing beyond the coroutine frame") {
    auto pool = lexec::static_thread_pool{2};
    wait_until_workers_started(pool);
    // Where exception_ptr is two pointers wide, as on MSVC, the awaiter outgrows co2's
    // inline slot, and co2 allocates it.
    constexpr auto per_await = co2::detail::AwaitSlot<>::isInline<schedule_awaiter>() ? 0 : 1;
    auto const before = lexec_test::allocation_count();
    CHECK(co2::syncWait(hop_many(pool.get_scheduler(), 1000)) == 1000);
    auto const after = lexec_test::allocation_count();
    CHECK(after - before == std::size_t{1} + std::size_t{per_await} * 1000);
}

// Whether awaiting schedule on a pool in a task keeps the awaiter in the task's frame.
template <class Task>
constexpr bool keeps_schedule_in_frame() noexcept {
    using promise = typename Task::promise_type;
    using awaiter = std::remove_reference_t<decltype(std::declval<promise &>().await_transform(
        lexec::schedule(std::declval<lexec::detail::pool_scheduler>())))>;
    return co2::detail::AwaitSlot<promise::await_storage_size>::template isInline<awaiter>();
}

TEST_CASE("a task keeps the operation of an awaited sender in its frame, as its Environment sizes the room") {
    auto pool = lexec::static_thread_pool{2};
    wait_until_workers_started(pool);
    auto const count_allocations = [](auto task) {
        auto const before = lexec_test::allocation_count();
        CHECK(std::get<0>(*lexec::sync_wait(std::move(task))) == 1000);
        return lexec_test::allocation_count() - before;
    };
    constexpr auto per_await = keeps_schedule_in_frame<lexec::task<int>>() ? 0 : 1;
    static_assert(not keeps_schedule_in_frame<lexec::task<int, small_slot>>(),
                  "awaiting schedule on a pool outgrows eight pointers");
    // The frame is allocated before the count starts.
    CHECK(count_allocations(hop_many_in_a_task(pool.get_scheduler(), 1000)) == std::size_t{per_await} * 1000);
    CHECK(count_allocations(hop_many_in_a_small_task(pool.get_scheduler(), 1000)) == 1000);
}

TEST_CASE("a co2 Task run as a sender allocates nothing beyond the coroutine frame") {
    auto const before = lexec_test::allocation_count();
    CHECK(std::get<0>(*lexec::sync_wait(lexec::coro::as_sender(just_value()))) == 5);
    auto const after = lexec_test::allocation_count();
    CHECK(after - before == 1);
}

TEST_CASE("a co2 Task only allocates a stop source when forwarding is needed") {
    auto const run = [](auto const token, std::size_t const expected_allocations) {
        auto starts = 0;
        auto task = task_token(starts);
        auto const before = lexec_test::allocation_count();
        auto const result = lexec::sync_wait(lexec::write_env(lexec::coro::as_sender(std::move(task)),
                                                             lexec::prop{lexec::get_stop_token, token}));
        auto const after = lexec_test::allocation_count();
        CHECK(after - before == expected_allocations);
        CHECK(starts == 1);
        REQUIRE(result.has_value());
        return std::get<0>(*result);
    };
    auto const before = lexec_test::allocation_count();
    auto native = co2::stop_source{};
    auto const source_allocations = lexec_test::allocation_count() - before;
    auto const direct = run(lexec::coro::stop_token{native.get_token()}, 0);
    auto const empty = run(lexec::inplace_stop_token{}, 0);
    CHECK(direct == native.get_token());
    CHECK(empty == co2::stop_token{});

    auto source = lexec::inplace_stop_source{};
    source.request_stop();
    auto const forwarded = run(source.get_token(), source_allocations);
    CHECK(forwarded.stop_requested());
}

TEST_CASE("a co2 Task reports stop source allocation failure without starting") {
    auto source = lexec::inplace_stop_source{};
    auto starts = 0;
    auto calls = 0;
    auto error = std::exception_ptr{};
    auto sender = lexec::write_env(lexec::coro::as_sender(task_token(starts)),
                                   lexec::prop{lexec::get_stop_token, source.get_token()});
    auto op = lexec::connect(std::move(sender), allocation_receiver{calls, error});
    {
        // The Task frame and operation already exist. Only stop_source's new is targeted.
        auto const fail = lexec_test::fail_next_allocation{sizeof(co2::detail::StopState)};
        lexec::start(op);
    }
    CHECK(starts == 0);
    CHECK(calls == 1);
    REQUIRE(error);
    CHECK_THROWS_AS(std::rethrow_exception(error), std::bad_alloc);
}

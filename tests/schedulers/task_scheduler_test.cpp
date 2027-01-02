#include "../support/loop_thread.hpp"
#include "../support/test_receivers.hpp"

#include <lexec/execution.hpp>

#include <doctest/doctest.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <memory>
#include <stdexcept>
#include <thread>
#include <type_traits>
#include <utility>

namespace task_scheduler_test {

using lexec::completion_signatures;
using lexec::completion_signatures_of_t;
using lexec::set_stopped_t;
using lexec::set_value_t;
using lexec::task_scheduler;

using run_loop_scheduler = lexec::detail::run_loop_scheduler;
using stoppable_env = lexec::prop<lexec::get_stop_token_t, lexec::inplace_stop_token>;
using ts_sender = lexec::schedule_result_t<task_scheduler const &>;

static_assert(lexec::is_scheduler_v<task_scheduler>);
static_assert(not std::is_default_constructible_v<task_scheduler>);
static_assert(std::is_nothrow_copy_constructible_v<task_scheduler>);
static_assert(not std::is_convertible_v<run_loop_scheduler, task_scheduler>);

// Scheduling cannot fail, and completes with stopped only when a stop can be requested.
static_assert(lexec::is_dependent_sender_v<ts_sender>);
static_assert(std::is_same_v<completion_signatures_of_t<ts_sender, lexec::env<>>, completion_signatures<set_value_t()>>);
static_assert(std::is_same_v<completion_signatures_of_t<ts_sender, stoppable_env>,
                             completion_signatures<set_value_t(), set_stopped_t()>>);
static_assert(lexec::detail::is_infallible_scheduler_v<task_scheduler, lexec::env<>>);
static_assert(lexec::detail::is_infallible_scheduler_v<run_loop_scheduler, lexec::env<>>);
static_assert(not lexec::detail::is_infallible_scheduler_v<lexec::parallel_scheduler, lexec::env<>>);

// The schedule sender completes on the task_scheduler, whose domain runs bulk work on it.
static_assert(std::is_same_v<decltype(lexec::get_completion_scheduler<set_value_t>(
                                 lexec::get_env(std::declval<ts_sender>()))),
                             task_scheduler>);
using task_domain = lexec::detail::backend_scheduler_domain<task_scheduler>;
static_assert(std::is_same_v<decltype(lexec::get_completion_domain<set_value_t>(std::declval<task_scheduler>())),
                             task_domain>);

template <class T>
inline constexpr bool is_task_bulk_sender_v = false;
template <bool Chunked, bool Parallel, class Child, class Shape, class Fn>
inline constexpr bool
    is_task_bulk_sender_v<lexec::detail::backend_bulk_sender<task_scheduler, Chunked, Parallel, Child, Shape, Fn>> = true;

template <class Sndr>
using transformed_t = lexec::detail::remove_cvref_t<decltype(lexec::transform_sender(std::declval<Sndr>(), lexec::env<>{}))>;

struct ignore_index {
    void operator()(std::size_t) const noexcept {}
};

static_assert(is_task_bulk_sender_v<transformed_t<decltype(std::declval<ts_sender>() |
                                                           lexec::bulk(lexec::par, std::size_t{4}, ignore_index{}))>>);

// Comparing a scheduler that has a task_scheduler among its template arguments does not
// recurse into task_scheduler's comparisons; affine returns through such a scheduler.
struct plus_one {
    int operator()(int value) const noexcept { return value + 1; }
};

static_assert(lexec::is_scheduler_v<lexec::detail::unstoppable_scheduler<task_scheduler>>);
using affine_on_task = decltype(lexec::affine(lexec::just(1) | lexec::then(plus_one{})));
static_assert(std::is_same_v<completion_signatures_of_t<affine_on_task,
                                                        lexec::env<lexec::prop<lexec::get_start_scheduler_t, task_scheduler>,
                                                                   stoppable_env>>,
                             completion_signatures<set_value_t(int)>>);

struct allocation_log {
    int allocations = 0;
    int deallocations = 0;
};

template <class T>
struct counting_allocator {
    using value_type = T;

    explicit counting_allocator(allocation_log *const log_) noexcept : log(log_) {}

    template <class U>
    counting_allocator(counting_allocator<U> const &other) noexcept : log(other.log) {}

    T *allocate(std::size_t const n) {
        ++log->allocations;
        return std::allocator<T>{}.allocate(n);
    }

    void deallocate(T *const p, std::size_t const n) noexcept {
        ++log->deallocations;
        std::allocator<T>{}.deallocate(p, n);
    }

    friend bool operator==(counting_allocator const &lhs, counting_allocator const &rhs) noexcept {
        return lhs.log == rhs.log;
    }
    friend bool operator!=(counting_allocator const &lhs, counting_allocator const &rhs) noexcept {
        return lhs.log != rhs.log;
    }

    allocation_log *log;
};

// Too large for a task_scheduler's buffer, with an operation too large for the storage a
// backend is given. Its operation completes inside start.
struct large_scheduler {
    using scheduler_concept = lexec::scheduler_t;

    struct sender {
        using sender_concept = lexec::sender_t;
        using completion_signatures = lexec::completion_signatures<set_value_t()>;

        template <class Rcvr>
        struct operation {
            using operation_state_concept = lexec::operation_state_t;

            void start() & noexcept { lexec::set_value(std::move(rcvr)); }

            Rcvr rcvr;
            std::array<std::byte, 256> padding{};
        };

        template <class Rcvr>
        operation<Rcvr> connect(Rcvr rcvr) const noexcept {
            return {std::move(rcvr)};
        }
    };

    sender schedule() const noexcept { return {}; }

    friend bool operator==(large_scheduler const &lhs, large_scheduler const &rhs) noexcept { return lhs.id == rhs.id; }
    friend bool operator!=(large_scheduler const &lhs, large_scheduler const &rhs) noexcept { return lhs.id != rhs.id; }

    int id;
    std::array<void *, 4> payload{};
};

// Records how many allocations had been released when it completed.
struct released_before_completion {
    using receiver_concept = lexec::receiver_t;

    void set_value() && noexcept { *released = log->deallocations; }

    allocation_log const *log;
    int *released;
};

struct stop_env {
    lexec::inplace_stop_token query(lexec::get_stop_token_t) const noexcept { return token; }
    lexec::inplace_stop_token token;
};

struct stoppable_receiver {
    using receiver_concept = lexec::receiver_t;

    void set_value() && noexcept { ++log->value_count; }
    void set_stopped() && noexcept { ++log->stopped_count; }
    stop_env get_env() const noexcept { return {token}; }

    lexec_test::completion_log *log;
    lexec::inplace_stop_token token;
};

struct coverage {
    explicit coverage(std::size_t const size) : hits(std::make_unique<std::atomic<int>[]>(size)), count(size) {}

    void hit(std::size_t const i) noexcept { hits[i].fetch_add(1, std::memory_order_relaxed); }

    bool each_once() const noexcept {
        for (auto i = std::size_t{0}; i < count; ++i) {
            if (hits[i].load(std::memory_order_relaxed) != 1) {
                return false;
            }
        }
        return true;
    }

    std::unique_ptr<std::atomic<int>[]> hits;
    std::size_t count;
};

TEST_CASE("task_scheduler schedules on the scheduler it holds") {
    auto loop = lexec_test::loop_thread{};
    auto const on_loop = lexec::sync_wait(lexec::schedule(task_scheduler{loop.scheduler()}) |
                                          lexec::then([]() noexcept { return std::this_thread::get_id(); }));
    REQUIRE(on_loop.has_value());
    auto const ran_on_loop = std::get<0>(*on_loop) == loop.id();
    CHECK(ran_on_loop);

    auto pool = lexec::static_thread_pool{1};
    auto const on_pool = lexec::sync_wait(lexec::schedule(task_scheduler{pool.get_scheduler()}) |
                                          lexec::then([]() noexcept { return std::this_thread::get_id(); }));
    REQUIRE(on_pool.has_value());
    auto const ran_on_pool = std::get<0>(*on_pool) != std::this_thread::get_id();
    CHECK(ran_on_pool);
}

TEST_CASE("task_scheduler equals a task_scheduler or scheduler holding an equal scheduler of the same type") {
    auto first = lexec::run_loop{};
    auto second = lexec::run_loop{};
    auto const on_first = task_scheduler{first.get_scheduler()};
    CHECK(on_first == task_scheduler{first.get_scheduler()});
    CHECK(on_first != task_scheduler{second.get_scheduler()});
    CHECK(on_first == first.get_scheduler());
    CHECK(first.get_scheduler() == on_first);
    CHECK(on_first != second.get_scheduler());
    CHECK(second.get_scheduler() != on_first);
    CHECK(on_first != lexec::inline_scheduler{});
    CHECK(task_scheduler{lexec::inline_scheduler{}} != on_first);

    auto copy = on_first;
    CHECK(copy == on_first);
    copy = task_scheduler{second.get_scheduler()};
    CHECK(copy == second.get_scheduler());
}

TEST_CASE("task_scheduler reports the forward progress guarantee of the scheduler it holds") {
    auto loop = lexec::run_loop{};
    CHECK(lexec::get_forward_progress_guarantee(task_scheduler{loop.get_scheduler()}) ==
          lexec::forward_progress_guarantee::parallel);
    CHECK(lexec::get_forward_progress_guarantee(task_scheduler{lexec::inline_scheduler{}}) ==
          lexec::get_forward_progress_guarantee(lexec::inline_scheduler{}));
}

TEST_CASE("task_scheduler passes an inplace stop token to the scheduler it holds") {
    auto loop = lexec::run_loop{};
    auto source = lexec::inplace_stop_source{};
    auto log = lexec_test::completion_log{};
    auto op = lexec::connect(lexec::schedule(task_scheduler{loop.get_scheduler()}),
                             stoppable_receiver{&log, source.get_token()});
    lexec::start(op);
    source.request_stop();
    loop.finish();
    loop.run();
    CHECK(log.stopped_count == 1);
    CHECK(log.total() == 1);
}

TEST_CASE("a scheduler too large for the buffer is allocated once, and shared by the copies") {
    auto log = allocation_log{};
    {
        auto const held = task_scheduler{large_scheduler{7}, counting_allocator<std::byte>{&log}};
        CHECK(log.allocations == 1);
        auto const copy = held;
        CHECK(log.allocations == 1);
        CHECK(copy == held);
        CHECK(copy == large_scheduler{7});
        CHECK(copy != large_scheduler{8});
    }
    CHECK(log.deallocations == 1);
}

TEST_CASE("an operation too large for the backend's storage is allocated, and released before it completes") {
    auto log = allocation_log{};
    auto const held = task_scheduler{large_scheduler{1}, counting_allocator<std::byte>{&log}};
    auto released = -1;
    auto op = lexec::connect(lexec::schedule(held), released_before_completion{&log, &released});
    lexec::start(op);
    CHECK(log.allocations == 2);
    CHECK(released == 1);
}

TEST_CASE("bulk work on a task_scheduler runs every index once on the scheduler it holds") {
    auto pool = lexec::static_thread_pool{2};
    auto loop = lexec_test::loop_thread{};
    for (auto const &sch : {task_scheduler{pool.get_scheduler()}, task_scheduler{loop.scheduler()}}) {
        for (auto const shape : {std::size_t{1}, std::size_t{64}, std::size_t{10'007}}) {
            auto chunked = coverage{shape};
            auto unchunked = coverage{shape};
            lexec::sync_wait(lexec::schedule(sch) | lexec::bulk_chunked(lexec::par, shape, [&](std::size_t b, std::size_t e) noexcept {
                                 for (; b != e; ++b) {
                                     chunked.hit(b);
                                 }
                             }));
            lexec::sync_wait(lexec::schedule(sch) |
                             lexec::bulk_unchunked(lexec::par, shape, [&](std::size_t i) noexcept { unchunked.hit(i); }));
            CHECK_MESSAGE(chunked.each_once(), "shape ", shape);
            CHECK_MESSAGE(unchunked.each_once(), "shape ", shape);
        }
    }
    auto const on_loop = lexec::sync_wait(lexec::schedule(task_scheduler{loop.scheduler()}) |
                                          lexec::then([]() noexcept { return std::thread::id{}; }) |
                                          lexec::bulk(lexec::par, 1, [](int, std::thread::id &ran_on) noexcept {
                                              ran_on = std::this_thread::get_id();
                                          }));
    REQUIRE(on_loop.has_value());
    auto const ran_on_loop = std::get<0>(*on_loop) == loop.id();
    CHECK(ran_on_loop);
}

TEST_CASE("bulk on a task_scheduler passes the values through, and calls nothing for an empty shape") {
    auto pool = lexec::static_thread_pool{2};
    auto calls = std::atomic<int>{0};
    auto const result =
        lexec::sync_wait(lexec::schedule(task_scheduler{pool.get_scheduler()}) | lexec::then([]() noexcept { return 9; }) |
                         lexec::bulk_chunked(lexec::par, 0, [&calls](int, int, int) noexcept { ++calls; }));
    REQUIRE(result.has_value());
    CHECK(std::get<0>(*result) == 9);
    CHECK(calls == 0);
}

#if LEXEC_HAS_EXCEPTIONS
TEST_CASE("an exception from bulk work on a task_scheduler becomes the error") {
    auto pool = lexec::static_thread_pool{2};
    auto const failing = lexec::schedule(task_scheduler{pool.get_scheduler()}) | lexec::bulk(lexec::par, 1000, [](int i) {
                             if (i == 500) {
                                 throw std::runtime_error{"boom"};
                             }
                         });
    CHECK_THROWS_AS(lexec::sync_wait(failing), std::runtime_error);
}
#endif

TEST_CASE("affine returns to the task_scheduler a sender was started on") {
    auto loop = lexec_test::loop_thread{};
    auto pool = lexec::static_thread_pool{1};
    auto const result = lexec::sync_wait(lexec::starts_on(
        task_scheduler{loop.scheduler()}, lexec::affine(lexec::schedule(pool.get_scheduler())) |
                                              lexec::then([]() noexcept { return std::this_thread::get_id(); })));
    REQUIRE(result.has_value());
    auto const returned_to_loop = std::get<0>(*result) == loop.id();
    CHECK(returned_to_loop);
}

} // namespace task_scheduler_test

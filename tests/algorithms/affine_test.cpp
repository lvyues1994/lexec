#include "../support/loop_thread.hpp"
#include "../support/test_receivers.hpp"

#include <lexec/execution.hpp>

#include <doctest/doctest.h>

#include <thread>
#include <type_traits>
#include <utility>

namespace affine_test {

using lexec::completion_signatures;
using lexec::completion_signatures_of_t;
using lexec::set_error_t;
using lexec::set_stopped_t;
using lexec::set_value_t;

using run_loop_scheduler = lexec::detail::run_loop_scheduler;
using pool_scheduler = lexec::detail::pool_scheduler;
using stoppable = lexec::prop<lexec::get_stop_token_t, lexec::inplace_stop_token>;

template <class Sch>
using start_on = lexec::prop<lexec::get_start_scheduler_t, Sch>;

template <class Sch>
using stoppable_start_on = lexec::env<start_on<Sch>, stoppable>;

struct noexcept_plus_one {
    int operator()(int value) const noexcept { return value + 1; }
};

template <class Sndr>
using affine_member_t = decltype(std::declval<Sndr>().affine());

template <class Sndr, class Env>
using lowered_t = std::decay_t<decltype(lexec::transform_sender(std::declval<Sndr>(), std::declval<Env>()))>;

template <class Tag, class Sndr, class Env>
using completion_scheduler_in = decltype(lexec::get_completion_scheduler<Tag>(std::declval<lexec::env_of_t<Sndr>>(),
                                                                              std::declval<Env>()));

template <class Tag, class Sndr, class Env>
using completion_domain_in = decltype(lexec::get_completion_domain<Tag>(std::declval<lexec::env_of_t<Sndr>>(),
                                                                        std::declval<Env>()));

// affine needs the start scheduler it returns to, so it is a dependent sender
// (cplusplus/sender-receiver#398).
using affine_just = decltype(lexec::affine(lexec::just(1)));
static_assert(lexec::is_dependent_sender_v<affine_just>);
static_assert(not lexec::is_sender_in_v<affine_just, lexec::env<>>);
static_assert(std::is_same_v<completion_signatures_of_t<affine_just, start_on<lexec::inline_scheduler>>,
                             completion_signatures<set_value_t(int)>>);

// Senders that complete where they are started say so with an affine() member, which
// returns them unchanged and is what affine lowers them to.
using just_one = decltype(lexec::just(1));
static_assert(std::is_same_v<affine_member_t<just_one>, just_one>);
static_assert(std::is_same_v<affine_member_t<just_one const &>, just_one>);
static_assert(lexec::detail::is_detected_v<affine_member_t, decltype(lexec::just_error(1))>);
static_assert(lexec::detail::is_detected_v<affine_member_t, decltype(lexec::just_stopped())>);
static_assert(lexec::detail::is_detected_v<affine_member_t, decltype(lexec::read_env(lexec::get_scheduler))>);
static_assert(lexec::detail::is_detected_v<affine_member_t, lexec::schedule_result_t<lexec::inline_scheduler>>);
using plus_one = decltype(lexec::just(1) | lexec::then(noexcept_plus_one{}));
static_assert(not lexec::detail::is_detected_v<affine_member_t, plus_one>);

// Writing an environment does not move a sender, unless it writes where it starts.
using unstoppable_one = decltype(lexec::unstoppable(lexec::just(1)));
static_assert(std::is_same_v<affine_member_t<unstoppable_one>, unstoppable_one>);
static_assert(std::is_same_v<affine_member_t<unstoppable_one const &>, unstoppable_one>);
static_assert(not lexec::detail::is_detected_v<affine_member_t, decltype(lexec::unstoppable(std::declval<plus_one>()))>);
static_assert(not lexec::detail::is_detected_v<
              affine_member_t, decltype(lexec::write_env(lexec::just(1), std::declval<start_on<lexec::inline_scheduler>>()))>);
static_assert(std::is_same_v<lowered_t<affine_just, start_on<run_loop_scheduler>>, just_one>);

// Any other sender completes, then returns to the start scheduler. Stop requests are
// hidden from that return, so it adds no completions of its own.
using affine_plus_one = decltype(lexec::affine(std::declval<plus_one>()));
static_assert(std::is_same_v<completion_signatures_of_t<affine_plus_one, start_on<run_loop_scheduler>>,
                             completion_signatures<set_value_t(int)>>);
static_assert(std::is_same_v<completion_signatures_of_t<affine_plus_one, stoppable_start_on<run_loop_scheduler>>,
                             completion_signatures<set_value_t(int)>>);
static_assert(std::is_same_v<lexec::tag_of_t<lowered_t<affine_plus_one, start_on<run_loop_scheduler>>>,
                             lexec::continues_on_t>);

// Without a start scheduler, or with one that can fail to schedule, there is nowhere to
// return to. That holds even for a sender with an affine() member.
struct failing_scheduler {
    using scheduler_concept = lexec::scheduler_t;

    struct sender {
        using sender_concept = lexec::sender_t;
        using completion_signatures = lexec::completion_signatures<set_value_t(), set_error_t(int)>;

        template <class Rcvr>
        auto connect(Rcvr rcvr) const noexcept {
            return lexec::connect(lexec::just(), std::move(rcvr));
        }
    };

    sender schedule() const noexcept { return {}; }
    bool operator==(failing_scheduler const &) const noexcept { return true; }
    bool operator!=(failing_scheduler const &) const noexcept { return false; }
};

// A schedule operation that can complete with stopped even when no stop can be requested
// cannot be returned to either (cplusplus/sender-receiver#385).
struct stopping_scheduler {
    using scheduler_concept = lexec::scheduler_t;

    struct sender {
        using sender_concept = lexec::sender_t;
        using completion_signatures = lexec::completion_signatures<set_value_t(), set_stopped_t()>;

        template <class Rcvr>
        auto connect(Rcvr rcvr) const noexcept {
            return lexec::connect(lexec::just(), std::move(rcvr));
        }
    };

    sender schedule() const noexcept { return {}; }
    bool operator==(stopping_scheduler const &) const noexcept { return true; }
    bool operator!=(stopping_scheduler const &) const noexcept { return false; }
};

static_assert(not lexec::is_sender_in_v<affine_plus_one, start_on<failing_scheduler>>);
static_assert(not lexec::is_sender_in_v<affine_just, start_on<failing_scheduler>>);
static_assert(not lexec::is_sender_in_v<affine_plus_one, stoppable_start_on<stopping_scheduler>>);
static_assert(not lexec::is_sender_in_v<affine_just, start_on<stopping_scheduler>>);

// affine completes on the start scheduler, in its domain, whichever way it completes.
using pool_start = start_on<pool_scheduler>;
static_assert(std::is_same_v<completion_scheduler_in<set_value_t, affine_plus_one, pool_start>, pool_scheduler>);
static_assert(std::is_same_v<completion_scheduler_in<set_error_t, affine_plus_one, pool_start>, pool_scheduler>);
static_assert(std::is_same_v<completion_scheduler_in<set_stopped_t, affine_plus_one, pool_start>, pool_scheduler>);
static_assert(std::is_same_v<completion_domain_in<set_value_t, affine_plus_one, pool_start>, lexec::detail::pool_domain>);
static_assert(std::is_same_v<completion_domain_in<void, affine_plus_one, pool_start>, lexec::detail::pool_domain>);

// Storing a result whose copy can throw can fail where the child completed, which
// continues_on then reports as an error there: affine says nothing about where its errors
// complete. A child that completes where it is started is not stored.
struct throwing_copy {
    throwing_copy() = default;
    throwing_copy(throwing_copy const &) noexcept(false) {}
    throwing_copy(throwing_copy &&) noexcept(false) {}
};

struct make_throwing_copy {
    throwing_copy operator()() const noexcept { return {}; }
};

using affine_stored = decltype(lexec::affine(lexec::just() | lexec::then(make_throwing_copy{})));
static_assert(std::is_same_v<completion_scheduler_in<set_value_t, affine_stored, pool_start>, pool_scheduler>);
#if LEXEC_HAS_EXCEPTIONS
static_assert(not std::is_invocable_v<lexec::get_completion_scheduler_t<set_error_t>, lexec::env_of_t<affine_stored>,
                                      pool_start>);
static_assert(not std::is_invocable_v<lexec::get_completion_domain_t<set_error_t>, lexec::env_of_t<affine_stored>,
                                      pool_start>);
#else
static_assert(std::is_same_v<completion_scheduler_in<set_error_t, affine_stored, pool_start>, pool_scheduler>);
#endif
using affine_unstored = decltype(lexec::affine(lexec::just(throwing_copy{})));
static_assert(std::is_same_v<completion_scheduler_in<set_error_t, affine_unstored, pool_start>, pool_scheduler>);

// A same-thread start scheduler moves nothing: affine then completes wherever its child
// does, which affine does not tell, but the sender it lowers to does.
using on_pool = decltype(lexec::affine(lexec::schedule(std::declval<pool_scheduler>())));
using trampoline_start = stoppable_start_on<lexec::trampoline_scheduler>;
static_assert(not std::is_invocable_v<lexec::get_completion_scheduler_t<set_value_t>, lexec::env_of_t<on_pool>,
                                      trampoline_start>);
static_assert(std::is_same_v<completion_scheduler_in<set_value_t, lowered_t<on_pool, trampoline_start>, trampoline_start>,
                             pool_scheduler>);

TEST_CASE("affine returns to the start scheduler after its child completes elsewhere") {
    auto pool = lexec::static_thread_pool{1};
    auto const result =
        lexec::sync_wait(lexec::schedule(pool.get_scheduler()) |
                         lexec::then([]() noexcept { return std::this_thread::get_id(); }) | lexec::affine |
                         lexec::then([](std::thread::id worker) noexcept {
                             return std::pair{worker, std::this_thread::get_id()};
                         }));
    REQUIRE(result.has_value());
    auto const ran_on_pool = std::get<0>(*result).first != std::this_thread::get_id();
    auto const returned_here = std::get<0>(*result).second == std::this_thread::get_id();
    CHECK(ran_on_pool);
    CHECK(returned_here);
}

TEST_CASE("affine returns errors to the start scheduler too") {
    auto pool = lexec::static_thread_pool{1};
    auto const result = lexec::sync_wait(
        lexec::affine(lexec::schedule(pool.get_scheduler()) | lexec::let_value([]() noexcept { return lexec::just_error(7); })) |
        lexec::upon_error([](int error) noexcept { return std::pair{error, std::this_thread::get_id()}; }));
    REQUIRE(result.has_value());
    CHECK(std::get<0>(*result).first == 7);
    auto const returned_here = std::get<0>(*result).second == std::this_thread::get_id();
    CHECK(returned_here);
}

TEST_CASE("affine returns to a start scheduler it is given, ignoring stop requests on the way back") {
    auto loop = lexec_test::loop_thread{};
    auto source = lexec::inplace_stop_source{};
    auto const result = lexec::sync_wait(lexec::starts_on(
        loop.scheduler(), lexec::affine(lexec::just() | lexec::then([&source]() noexcept {
                                            source.request_stop();
                                            return 1;
                                        })) |
                              lexec::then([](int value) noexcept { return std::pair{value, std::this_thread::get_id()}; }) |
                              lexec::write_env(lexec::prop{lexec::get_stop_token, source.get_token()})));
    REQUIRE(result.has_value());
    CHECK(std::get<0>(*result).first == 1);
    auto const returned_to_loop = std::get<0>(*result).second == loop.id();
    CHECK(returned_to_loop);
}

TEST_CASE("affine leaves a sender that completes where it starts as it is") {
    auto log = lexec_test::completion_log{};
    auto op = lexec::connect(lexec::affine(lexec::just(1)) |
                                 lexec::write_env(start_on<lexec::inline_scheduler>{lexec::get_start_scheduler, {}}),
                             lexec_test::checked_receiver<set_value_t(int)>{&log});
    lexec::start(op);
    CHECK(log.value_count == 1);
}

} // namespace affine_test

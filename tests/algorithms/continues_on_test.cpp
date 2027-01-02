#include "../support/loop_thread.hpp"
#include "../support/test_receivers.hpp"
#include "../support/test_senders.hpp"

#include <lexec/execution.hpp>

#include <doctest/doctest.h>

#include <exception>
#include <memory>
#include <thread>
#include <type_traits>
#include <utility>

namespace continues_on_test {

struct test_domain {};

// Outside the anonymous namespace so that its unused comparisons are not diagnosed.
struct domain_scheduler {
    using scheduler_concept = lexec::scheduler_t;

    lexec::detail::inline_sender schedule() const noexcept { return {}; }
    test_domain query(lexec::get_completion_domain_t<lexec::set_value_t>) const noexcept { return {}; }

    friend bool operator==(domain_scheduler, domain_scheduler) noexcept { return true; }
    friend bool operator!=(domain_scheduler, domain_scheduler) noexcept { return false; }
};

// Its schedule sender would also fail if its environment named a start scheduler or a
// domain other than default_domain.
struct start_probe_scheduler {
    using scheduler_concept = lexec::scheduler_t;

    struct sender {
        using sender_concept = lexec::sender_t;

        template <class Self, class... Env>
        static auto get_completion_signatures() {
            if constexpr (((std::is_invocable_v<lexec::get_start_scheduler_t, Env const &> or
                            not std::is_same_v<decltype(lexec::get_domain(std::declval<Env const &>())),
                                               lexec::default_domain>) or
                           ...)) {
                return lexec::completion_signatures<lexec::set_value_t(), lexec::set_error_t(int)>{};
            } else {
                return lexec::completion_signatures<lexec::set_value_t()>{};
            }
        }

        template <class Rcvr>
        auto connect(Rcvr rcvr) const noexcept {
            return lexec::connect(lexec::just(), std::move(rcvr));
        }
    };

    sender schedule() const noexcept { return {}; }
    friend bool operator==(start_probe_scheduler, start_probe_scheduler) noexcept { return true; }
    friend bool operator!=(start_probe_scheduler, start_probe_scheduler) noexcept { return false; }
};

using run_loop_scheduler = lexec::detail::run_loop_scheduler;

// Completes with a value on one scheduler; a stopped completion of its own would come
// from another of the same type.
struct split_attrs {
    run_loop_scheduler value;
    run_loop_scheduler stopped;

    run_loop_scheduler query(lexec::get_completion_scheduler_t<lexec::set_value_t>) const noexcept { return value; }
    run_loop_scheduler query(lexec::get_completion_scheduler_t<lexec::set_stopped_t>) const noexcept { return stopped; }
};

struct split_sender {
    using sender_concept = lexec::sender_t;
    using completion_signatures = lexec::completion_signatures<lexec::set_value_t(), lexec::set_stopped_t()>;

    split_attrs get_env() const noexcept { return attrs; }

    template <class Rcvr>
    auto connect(Rcvr rcvr) const noexcept {
        return lexec::connect(lexec::just(), std::move(rcvr));
    }

    split_attrs attrs;
};

struct throwing_move {
    throwing_move() = default;
    throwing_move(throwing_move &&) noexcept(false) {}
};

struct value_attrs {
    run_loop_scheduler value;

    run_loop_scheduler query(lexec::get_completion_scheduler_t<lexec::set_value_t>) const noexcept { return value; }
};

// Its value can throw when it is moved.
struct throwing_value_sender {
    using sender_concept = lexec::sender_t;
    using completion_signatures = lexec::completion_signatures<lexec::set_value_t(throwing_move)>;

    value_attrs get_env() const noexcept { return attrs; }

    template <class Rcvr>
    auto connect(Rcvr rcvr) const noexcept {
        return lexec::connect(lexec::just(throwing_move{}), std::move(rcvr));
    }

    value_attrs attrs;
};

} // namespace continues_on_test

namespace {

using continues_on_test::domain_scheduler;
using continues_on_test::split_sender;
using continues_on_test::start_probe_scheduler;
using continues_on_test::test_domain;
using continues_on_test::throwing_value_sender;
using lexec::completion_signatures;
using lexec::completion_signatures_of_t;
using lexec::set_error_t;
using lexec::set_stopped_t;
using lexec::set_value_t;
using lexec_test::counted;

using run_loop_scheduler = lexec::detail::run_loop_scheduler;

struct shared_int {
    int const &operator()() const noexcept {
        static int const value = 1;
        return value;
    }
};

// The results are decayed into the operation; the scheduler's own stopped completion joins
// them where a stop can be requested. Until then they are unknown.
using onto_run_loop = decltype(lexec::just() | lexec::then(shared_int{}) |
                               lexec::continues_on(std::declval<run_loop_scheduler>()));
using stoppable_env = lexec::prop<lexec::get_stop_token_t, lexec::inplace_stop_token>;
static_assert(lexec::is_dependent_sender_v<onto_run_loop>);
static_assert(lexec_test::same_signature_set_v<completion_signatures<set_value_t(int), set_stopped_t()>,
                                               completion_signatures_of_t<onto_run_loop, stoppable_env>>);
static_assert(lexec_test::same_signature_set_v<completion_signatures<set_value_t(int)>,
                                               completion_signatures_of_t<onto_run_loop, lexec::env<>>>);

// continues_on dispatches algorithms to the scheduler's domain; the schedule_from it
// wraps its predecessor in dispatches to the predecessor's.
using domain_env = lexec::prop<lexec::get_domain_t, test_domain>;
static_assert(std::is_same_v<decltype(lexec::get_completion_domain<>(
                                 lexec::get_env(lexec::continues_on(lexec::just(1), domain_scheduler{})), lexec::env<>{})),
                             test_domain>);
static_assert(std::is_same_v<decltype(lexec::get_completion_domain<>(lexec::get_env(lexec::schedule_from(lexec::just(1))),
                                                                     std::declval<domain_env>())),
                             test_domain>);

// A same-thread destination completes where its predecessor does, so the domain is the
// predecessor's too, not the one the environment names.
using pool_then_inline = decltype(lexec::schedule(std::declval<lexec::detail::pool_scheduler>()) |
                                  lexec::continues_on(lexec::inline_scheduler{}));
static_assert(std::is_same_v<decltype(lexec::get_completion_domain<set_value_t>(
                                 std::declval<lexec::env_of_t<pool_then_inline>>(), std::declval<domain_env>())),
                             lexec::detail::pool_domain>);

// Errors are delivered after the schedule, which can itself fail anywhere, so where the
// predecessor raised them is not where continues_on's happen.
using errors_onto_run_loop = decltype(lexec::just_error(1) | lexec::continues_on(std::declval<run_loop_scheduler>()));
static_assert(not std::is_invocable_v<lexec::get_completion_scheduler_t<set_error_t>, lexec::env_of_t<errors_onto_run_loop>,
                                      lexec::prop<lexec::get_start_scheduler_t, run_loop_scheduler>>);
static_assert(not std::is_invocable_v<lexec::get_completion_domain_t<set_error_t>, lexec::env_of_t<errors_onto_run_loop>,
                                      lexec::prop<lexec::get_start_scheduler_t, run_loop_scheduler>>);

// Nor does a same-thread destination stand for the start scheduler: after a predecessor
// that does not say where it completes, it does not say either.
using unknown_then_inline = decltype(lexec_test::value_or_stopped_sender{} | lexec::continues_on(lexec::inline_scheduler{}));
static_assert(not std::is_invocable_v<lexec::get_completion_scheduler_t<set_value_t>, lexec::env_of_t<unknown_then_inline>,
                                      lexec::prop<lexec::get_start_scheduler_t, run_loop_scheduler>>);

// schedule(sch) is started where the predecessor completed, so its environment names
// neither the start scheduler nor the domain of the receiver (cplusplus/sender-receiver#378).
using onto_probe = decltype(lexec::just() | lexec::continues_on(start_probe_scheduler{}));
static_assert(std::is_same_v<completion_signatures_of_t<onto_probe, lexec::prop<lexec::get_start_scheduler_t, run_loop_scheduler>>,
                             completion_signatures<set_value_t()>>);
static_assert(std::is_same_v<completion_signatures_of_t<onto_probe, domain_env>, completion_signatures<set_value_t()>>);

// After a same-thread destination, continues_on completes stopped where its predecessor
// did, and, when the schedule can itself stop, wherever its predecessor completed: then,
// with value and stopped completions on different schedulers, it cannot say where.
template <class Sch>
using split_then = decltype(std::declval<split_sender>() | lexec::continues_on(std::declval<Sch>()));
template <class Tag, class Sndr, class Env>
using completion_scheduler_in =
    decltype(lexec::get_completion_scheduler<Tag>(std::declval<lexec::env_of_t<Sndr>>(), std::declval<Env>()));
using stoppable_env = lexec::prop<lexec::get_stop_token_t, lexec::inplace_stop_token>;
static_assert(std::is_same_v<completion_scheduler_in<set_stopped_t, split_then<lexec::inline_scheduler>, stoppable_env>,
                             run_loop_scheduler>);
static_assert(not std::is_invocable_v<lexec::get_completion_scheduler_t<set_stopped_t>,
                                      lexec::env_of_t<split_then<lexec::trampoline_scheduler>>, stoppable_env>);
static_assert(std::is_same_v<completion_scheduler_in<set_stopped_t, split_then<lexec::trampoline_scheduler>, lexec::env<>>,
                             run_loop_scheduler>);
static_assert(std::is_same_v<completion_scheduler_in<set_value_t, split_then<lexec::trampoline_scheduler>, stoppable_env>,
                             run_loop_scheduler>);

#if LEXEC_HAS_EXCEPTIONS
// It fails where a value arrived when storing the value throws.
using throwing_value_inline = decltype(throwing_value_sender{} | lexec::continues_on(lexec::inline_scheduler{}));
static_assert(std::is_same_v<completion_scheduler_in<set_error_t, throwing_value_inline, lexec::env<>>, run_loop_scheduler>);
#endif

} // namespace

TEST_CASE("continues_on completes on the scheduler's thread") {
    auto other = lexec_test::loop_thread{};
    auto const result = lexec::sync_wait(lexec::just(20) | lexec::continues_on(other.scheduler()) |
                                         lexec::then([](int v) noexcept { return std::pair{v + 1, std::this_thread::get_id()}; }));
    CHECK(std::get<0>(*result).first == 21);
    auto const on_other = std::get<0>(*result).second == other.id();
    CHECK(on_other);
}

TEST_CASE("continues_on replays errors and stopped on the scheduler's thread") {
    auto other = lexec_test::loop_thread{};
    auto error_thread = std::thread::id{};
    auto stopped_thread = std::thread::id{};
    lexec::sync_wait(lexec::just_error(1) | lexec::continues_on(other.scheduler()) | lexec::upon_error([&](auto) noexcept {
                         error_thread = std::this_thread::get_id();
                         return 0;
                     }));
    lexec::sync_wait(lexec::just_stopped() | lexec::continues_on(other.scheduler()) | lexec::upon_stopped([&]() noexcept {
                         stopped_thread = std::this_thread::get_id();
                         return 0;
                     }));
    auto const errors_on_other = error_thread == other.id();
    auto const stopped_on_other = stopped_thread == other.id();
    CHECK(errors_on_other);
    CHECK(stopped_on_other);
}

TEST_CASE("continues_on completes with stopped when stop is requested before the scheduler runs it") {
    auto other = lexec_test::loop_thread{};
    auto source = lexec::inplace_stop_source{};
    source.request_stop();
    auto const result = lexec::sync_wait(lexec::write_env(lexec::just(1) | lexec::continues_on(other.scheduler()),
                                                          lexec::prop{lexec::get_stop_token, source.get_token()}));
    CHECK_FALSE(result.has_value());
}

TEST_CASE("continues_on reports the scheduler as its completion scheduler") {
    auto other = lexec_test::loop_thread{};
    auto const reported =
        lexec::get_completion_scheduler<set_value_t>(lexec::get_env(lexec::just(1) | lexec::continues_on(other.scheduler())));
    auto const is_scheduler = reported == other.scheduler();
    CHECK(is_scheduler);
}

TEST_CASE("continues_on moves each value once into its operation") {
    counted::reset();
    auto log = lexec_test::completion_log{};
    auto op = lexec::connect(lexec::just() | lexec::then([]() noexcept { return counted{7}; }) |
                                 lexec::continues_on(lexec::inline_scheduler{}),
                             lexec_test::checked_receiver<set_value_t(counted)>{&log});
    lexec::start(op);
    CHECK(log.value_count == 1);
    CHECK(counted::counts.copies == 0);
    CHECK(counted::counts.moves == 1);
}

TEST_CASE("continues_on carries move-only values") {
    auto const result =
        lexec::sync_wait(lexec::just(std::make_unique<int>(3)) | lexec::continues_on(lexec::inline_scheduler{}));
    CHECK(*std::get<0>(*result) == 3);
}

TEST_CASE("continues_on connects as a const lvalue, as a loop connects its child each iteration") {
    auto other = lexec_test::loop_thread{};
    auto const sndr = lexec::just(5) | lexec::continues_on(other.scheduler());
    auto const result = lexec::sync_wait(sndr);
    CHECK(std::get<0>(*result) == 5);

    auto count = 0;
    lexec::sync_wait(lexec::repeat_until(lexec::just() | lexec::continues_on(other.scheduler()) |
                                         lexec::then([&count]() noexcept { return ++count == 3; })));
    CHECK(count == 3);
}

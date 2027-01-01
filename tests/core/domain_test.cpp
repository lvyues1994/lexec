#include "../support/test_senders.hpp"

#include <lexec/execution.hpp>

#include <doctest/doctest.h>

#include <memory>
#include <type_traits>

namespace domain_test {

// Outside the anonymous namespace: environments that name these are used by functions
// that are declared only.
struct work_domain {
    template <class Sndr, class Env, std::enable_if_t<std::is_same_v<lexec::tag_of_t<Sndr>, lexec::starts_on_t>, int> = 0>
    auto transform_sender(lexec::set_value_t, Sndr &&, Env const &) const noexcept {
        return lexec::just(42);
    }
};

// Says where it does its work only in an environment with an allocator.
struct allocator_work_attrs {
    template <class Env>
    auto query(lexec::get_completion_domain_t<void>, Env const &) const noexcept {
        static_assert(std::is_invocable_v<lexec::get_allocator_t, Env const &>);
        return work_domain{};
    }

    template <class Env>
    lexec::default_domain query(lexec::get_completion_domain_t<lexec::set_value_t>, Env const &) const noexcept {
        return {};
    }
};

struct allocator_work_sender {
    using sender_concept = lexec::sender_t;
    using completion_signatures = lexec::completion_signatures<lexec::set_value_t()>;

    allocator_work_attrs get_env() const noexcept { return {}; }

    template <class Rcvr>
    auto connect(Rcvr rcvr) const noexcept {
        return lexec::connect(lexec::just(), std::move(rcvr));
    }
};

struct away_domain {};

using work_scheduler = lexec_test::scheduler_in<work_domain>;
using away_scheduler = lexec_test::scheduler_in<away_domain>;

} // namespace domain_test

namespace {

using lexec::default_domain;
using lexec::get_completion_domain_t;
using lexec::set_error_t;
using lexec::set_value_t;

struct test_domain {};

// A scheduler that names its own domain; nothing here schedules on it.
struct domain_scheduler {
    using scheduler_concept = lexec::scheduler_t;

    test_domain query(get_completion_domain_t<set_value_t>) const noexcept { return {}; }
};

[[maybe_unused]] auto const domain_env = lexec::prop{lexec::get_domain, test_domain{}};
using domain_env_t = decltype(domain_env);

static_assert(std::is_same_v<decltype(lexec::get_domain(lexec::env<>{})), default_domain>);
static_assert(std::is_same_v<decltype(lexec::get_domain(domain_env)), test_domain>);
// Without a domain of its own, an environment's domain is its start scheduler's.
static_assert(std::is_same_v<decltype(lexec::get_domain(lexec::prop{lexec::get_start_scheduler, domain_scheduler{}})),
                             test_domain>);
static_assert(std::is_same_v<decltype(lexec::get_domain(lexec::prop{lexec::get_scheduler, domain_scheduler{}})),
                             default_domain>);

// The environment let gives the sender its function returns names the domain of the
// scheduler that sender starts on, even one that names no domain, so no domain named
// further out shows through.
using run_loop_scheduler = lexec::detail::run_loop_scheduler;
using sched_env_t = lexec::env<lexec::detail::sched_env<run_loop_scheduler>, domain_env_t>;
static_assert(std::is_same_v<decltype(lexec::get_domain(std::declval<sched_env_t>())), default_domain>);

// That is the domain the scheduler completes in, not one it answers get_domain with, as
// the draft's SCHED-ENV did before cplusplus/sender-receiver#379.
struct get_domain_scheduler {
    using scheduler_concept = lexec::scheduler_t;

    test_domain query(lexec::get_domain_t) const noexcept { return {}; }
};
static_assert(std::is_same_v<
              decltype(lexec::get_domain(std::declval<lexec::detail::sched_env<get_domain_scheduler>>())), default_domain>);

// That domain is asked with the receiver's forwarded environment, so one that depends on
// it is found (cplusplus/sender-receiver#379).
struct allocator_domain_scheduler {
    using scheduler_concept = lexec::scheduler_t;

    auto schedule() const noexcept { return lexec::schedule(lexec::inline_scheduler{}); }
    bool operator==(allocator_domain_scheduler const &) const noexcept { return true; }
    bool operator!=(allocator_domain_scheduler const &) const noexcept { return false; }

    template <class Env, std::enable_if_t<std::is_invocable_v<lexec::get_allocator_t, Env const &>, int> = 0>
    test_domain query(get_completion_domain_t<set_value_t>, Env const &) const noexcept {
        return {};
    }
};
using allocator_domain_attrs = lexec::prop<lexec::get_completion_scheduler_t<set_value_t>, allocator_domain_scheduler>;
template <class Env>
using allocator_domain_let_env =
    lexec::detail::let_second_env_t<lexec::detail::let_env_t<set_value_t, allocator_domain_attrs, Env>, Env>;
using allocator_env_t = lexec::prop<lexec::get_allocator_t, std::allocator<int>>;
static_assert(
    std::is_same_v<decltype(lexec::get_domain(std::declval<allocator_domain_let_env<allocator_env_t>>())), test_domain>);
static_assert(
    std::is_same_v<decltype(lexec::get_domain(std::declval<allocator_domain_let_env<lexec::env<>>>())), default_domain>);

// just completes wherever it is started, so its completion domain is the start's.
using just_attrs = lexec::env_of_t<decltype(lexec::just(1))>;
static_assert(std::is_same_v<decltype(lexec::get_completion_domain<set_value_t>(just_attrs{}, domain_env)), test_domain>);
static_assert(std::is_same_v<decltype(lexec::get_completion_domain<>(just_attrs{}, domain_env)), test_domain>);
static_assert(not std::is_invocable_v<get_completion_domain_t<set_value_t>, just_attrs>);
static_assert(not std::is_invocable_v<get_completion_domain_t<set_error_t>, just_attrs, domain_env_t>);

[[maybe_unused]] auto const identity = [](int v) noexcept { return v; };
[[maybe_unused]] auto const just_again = [](int &v) noexcept { return lexec::just(v); };

// then completes where its predecessor does.
using then_attrs = lexec::env_of_t<decltype(lexec::just(1) | lexec::then(identity))>;
static_assert(std::is_same_v<decltype(lexec::get_completion_domain<>(then_attrs{}, domain_env)), test_domain>);

// let completes where its second sender does, which starts in the predecessor's domain.
using let_attrs = lexec::env_of_t<decltype(lexec::just(1) | lexec::let_value(just_again))>;
static_assert(std::is_same_v<decltype(lexec::get_completion_domain<>(let_attrs{}, domain_env)), test_domain>);

// when_all completes where its children do.
using when_all_attrs = lexec::env_of_t<decltype(lexec::when_all(lexec::just(1), lexec::just(2)))>;
static_assert(std::is_same_v<decltype(lexec::get_completion_domain<>(when_all_attrs{}, domain_env)), test_domain>);

// COMMON-DOMAIN: the one domain all are, or an indeterminate domain listing each once;
// indeterminate_domain<> means no information and joins with anything.
struct other_domain {};
static_assert(std::is_same_v<lexec::common_domain_t<test_domain, test_domain>, test_domain>);
static_assert(std::is_same_v<lexec::common_domain_t<test_domain, other_domain, test_domain>,
                             lexec::indeterminate_domain<test_domain, other_domain>>);
static_assert(std::is_same_v<lexec::common_domain_t<lexec::indeterminate_domain<>, test_domain>, test_domain>);
static_assert(std::is_same_v<lexec::common_domain_t<lexec::indeterminate_domain<test_domain, other_domain>, other_domain>,
                             lexec::indeterminate_domain<test_domain, other_domain>>);

// Without the environment it will be started in, an inline sender cannot tell where it completes.
static_assert(not std::is_invocable_v<lexec::get_completion_scheduler_t<set_value_t>, just_attrs>);

// An algorithm is customized where it does its work (cplusplus/sender-receiver#355, #380):
// on(sch, sndr) and starts_on on sch, let and upon_error where their predecessor completes
// as they handle, and continues_on on its scheduler even without values. An adaptor is not
// customized where its child does its work.
using domain_test::away_domain;
using domain_test::away_scheduler;
using domain_test::work_domain;
using domain_test::work_scheduler;

using run_loop_start = lexec::prop<lexec::get_start_scheduler_t, run_loop_scheduler>;
template <class Sndr>
using dispatch_domain_t =
    decltype(lexec::get_completion_domain<>(std::declval<lexec::env_of_t<Sndr>>(), std::declval<run_loop_start>()));
template <class Sndr>
using value_domain_t =
    decltype(lexec::get_completion_domain<set_value_t>(std::declval<lexec::env_of_t<Sndr>>(), std::declval<run_loop_start>()));

using round_trip = decltype(lexec::on(work_scheduler{}, lexec::just()));
static_assert(std::is_same_v<dispatch_domain_t<round_trip>, work_domain>);
static_assert(std::is_same_v<value_domain_t<round_trip>, default_domain>);

using work_start = decltype(lexec::starts_on(work_scheduler{}, lexec::just() | lexec::continues_on(away_scheduler{})));
static_assert(std::is_same_v<dispatch_domain_t<work_start>, work_domain>);
static_assert(std::is_same_v<value_domain_t<work_start>, away_domain>);
static_assert(std::is_same_v<lexec::detail::remove_cvref_t<decltype(lexec::transform_sender(
                                 std::declval<work_start>(), std::declval<run_loop_start>()))>,
                             decltype(lexec::just(42))>);
[[maybe_unused]] auto const keep_going = []() noexcept {};
static_assert(std::is_same_v<dispatch_domain_t<decltype(std::declval<work_start>() | lexec::then(keep_going))>, away_domain>);

[[maybe_unused]] auto const go_away = []() noexcept { return lexec::just() | lexec::continues_on(away_scheduler{}); };
using work_let = decltype(lexec::just() | lexec::continues_on(work_scheduler{}) | lexec::let_value(go_away));
static_assert(std::is_same_v<dispatch_domain_t<work_let>, work_domain>);
static_assert(std::is_same_v<value_domain_t<work_let>, away_domain>);

[[maybe_unused]] auto const recover_zero = [](int) noexcept { return 0; };
using work_upon_error =
    decltype(lexec::starts_on(work_scheduler{}, lexec::just_error(1)) | lexec::upon_error(recover_zero));
static_assert(std::is_same_v<dispatch_domain_t<work_upon_error>, work_domain>);

static_assert(std::is_same_v<dispatch_domain_t<decltype(lexec::just_error(1) | lexec::continues_on(work_scheduler{}))>,
                             work_domain>);

// The query is not forwarded, so an adaptor's child is not even asked: one that could not
// answer in this environment does not keep then from being customized where its values
// complete.
using domain_test::allocator_work_sender;
using then_allocator_work = decltype(lexec::then(allocator_work_sender{}, keep_going));
static_assert(std::is_same_v<decltype(lexec::get_completion_domain<>(std::declval<lexec::env_of_t<then_allocator_work>>(),
                                                                     lexec::env<>{})),
                             default_domain>);

// A same-thread destination does its work where the predecessor completes: without values,
// where its errors happen.
using work_start_env = lexec::prop<lexec::get_start_scheduler_t, work_scheduler>;
using error_inline = decltype(lexec::just_error(1) | lexec::continues_on(lexec::inline_scheduler{}));
static_assert(std::is_same_v<decltype(lexec::get_completion_domain<>(std::declval<lexec::env_of_t<error_inline>>(),
                                                                     std::declval<work_start_env>())),
                             work_domain>);

// when_all completes where its children complete, not where they do their work, and it is
// customized where its values complete. Its errors can follow any completion of any child,
// and once a stop was requested before it starts, it completes with stopped right there.
template <class Tag, class Sndr, class Env>
using completion_domain_in =
    decltype(lexec::get_completion_domain<Tag>(std::declval<lexec::env_of_t<Sndr>>(), std::declval<Env>()));
using joined_trip = decltype(lexec::when_all(std::declval<round_trip>()));
static_assert(std::is_same_v<value_domain_t<joined_trip>, default_domain>);
static_assert(std::is_same_v<dispatch_domain_t<joined_trip>, default_domain>);
using joined_work = decltype(lexec::when_all(std::declval<work_start>(),
                                             lexec::starts_on(work_scheduler{}, lexec::just_error(1))));
static_assert(std::is_same_v<value_domain_t<joined_work>, away_domain>);
static_assert(std::is_same_v<completion_domain_in<set_error_t, joined_work, run_loop_start>,
                             lexec::indeterminate_domain<away_domain, work_domain>>);
using joined_start = decltype(lexec::when_all(lexec::starts_on(work_scheduler{}, lexec::just())));
using stoppable_start = lexec::env<run_loop_start, lexec::prop<lexec::get_stop_token_t, lexec::inplace_stop_token>>;
static_assert(std::is_same_v<completion_domain_in<lexec::set_stopped_t, joined_start, run_loop_start>, work_domain>);
static_assert(std::is_same_v<completion_domain_in<lexec::set_stopped_t, joined_start, stoppable_start>,
                             lexec::indeterminate_domain<default_domain, work_domain>>);

} // namespace

TEST_CASE("get_completion_scheduler of an inline sender is the scheduler it is started on") {
    auto loop = lexec::run_loop{};
    auto current = lexec::run_loop{};
    auto const scheduler = loop.get_scheduler();
    auto const env = lexec::env{lexec::prop{lexec::get_scheduler, current.get_scheduler()},
                                lexec::prop{lexec::get_start_scheduler, scheduler}};
    auto const reported = lexec::get_completion_scheduler<set_value_t>(lexec::get_env(lexec::just(1)), env);
    auto const is_started_scheduler = reported == scheduler;
    CHECK(is_started_scheduler);
}

TEST_CASE("a scheduler asked with an environment reports itself as its completion scheduler") {
    auto loop = lexec::run_loop{};
    auto const scheduler = loop.get_scheduler();
    auto const reports_itself = lexec::get_completion_scheduler<set_value_t>(scheduler, lexec::env<>{}) == scheduler;
    auto const schedule_reports_it =
        lexec::get_completion_scheduler<set_value_t>(lexec::get_env(lexec::schedule(scheduler))) == scheduler;
    CHECK(reports_itself);
    CHECK(schedule_reports_it);
}

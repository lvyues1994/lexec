#include <lexec/execution.hpp>

#include <doctest/doctest.h>

#include <exception>
#include <memory>
#include <type_traits>

namespace env_test {

struct custom_query_t {};                        // not a forwarding query
struct forwarded_query_t : lexec::forwarding_query_t {
    template <class Env>
    constexpr auto operator()(Env const &env) const noexcept(noexcept(env.query(*this))) -> decltype(env.query(*this)) {
        return env.query(*this);
    }
};

struct no_env {};

static_assert(std::is_same_v<lexec::env_of_t<no_env>, lexec::env<>>);
static_assert(lexec::is_forwarding_query_v<lexec::get_stop_token_t>);
static_assert(lexec::is_forwarding_query_v<lexec::get_scheduler_t>);
static_assert(lexec::is_forwarding_query_v<forwarded_query_t>);
static_assert(not lexec::is_forwarding_query_v<custom_query_t>);

static_assert(std::is_same_v<lexec::stop_token_of_t<lexec::env<>>, lexec::never_stop_token>);
static_assert(not std::is_invocable_v<lexec::get_scheduler_t, lexec::env<>>);

using forwarded_twice = lexec::detail::fwd_env_t<lexec::detail::fwd_env_t<lexec::env<>>>;
static_assert(std::is_same_v<forwarded_twice, lexec::detail::fwd_env<lexec::env<>>>);

struct counts {
    int alive = 0;
    int copies = 0;
    int moves = 0;
};

struct tracked_env {
    explicit tracked_env(counts &log_) noexcept : log(log_) { ++log.alive; }
    tracked_env(tracked_env const &other) : tracked_env(other.log) { ++log.copies; }
    tracked_env(tracked_env &&other) : tracked_env(other.log) { ++log.moves; }
    ~tracked_env() { --log.alive; }

    int query(forwarded_query_t) const noexcept { return 42; }
    int query(forwarded_query_t) noexcept { return -1; }
    counts &log;
};

struct unshadowed_query_t : lexec::forwarding_query_t {};

struct pinned_env {
    pinned_env() = default;
    pinned_env(pinned_env &&) = delete;

    int query(forwarded_query_t) const noexcept { return 42; }
    int query(custom_query_t) const noexcept { return 2; }
    int query(unshadowed_query_t) const noexcept { return 2; }
    int query(unshadowed_query_t) noexcept { return -1; }
};

template <class Source>
struct receiver {
    using receiver_concept = lexec::receiver_t;
    decltype(auto) get_env() const noexcept { return source(); }
    void set_value(int const v) && noexcept { result = v; }
    void set_error(std::exception_ptr) && noexcept {}
    void set_stopped() && noexcept {}
    Source source;
    int &result;
};

template <class Sndr, class Source>
int run(Sndr const &sndr, Source const source) {
    auto result = 0;
    auto op = lexec::connect(sndr, receiver<Source>{source, result});
    lexec::start(op);
    return result;
}

// Only the exact environment used to connect the predecessor exposes the scheduler.
template <class Env, class Scheduler = lexec::inline_scheduler>
struct scheduled_just : decltype(lexec::just()) {
    struct attrs {
        Scheduler query(lexec::get_completion_scheduler_t<lexec::set_value_t>,
                        lexec::detail::fwd_env_t<Env> const &) const noexcept {
            return {};
        }
    };
    attrs get_env() const noexcept { return {}; }
};

TEST_CASE("env answers each query from the first environment that supports it") {
    auto const e = lexec::env{lexec::prop{custom_query_t{}, 1}, lexec::prop{custom_query_t{}, 2},
                              lexec::prop{forwarded_query_t{}, 3}};
    CHECK(e.query(custom_query_t{}) == 1);
    CHECK(e.query(forwarded_query_t{}) == 3);
}

struct shadowed_env {
    template <class T>
    auto query(forwarded_query_t, T &) const {
        static_assert(not std::is_same_v<T, int>, "a shadowed query must not be instantiated");
    }
};

TEST_CASE("env takes noexcept from the first match for the named tag and forwarded arguments") {
    struct by_ref {
        int &query(forwarded_query_t &, int &v) const { return v; }
        int query(forwarded_query_t &&) const noexcept { return -1; }
    };
    struct fallback {
        int query(forwarded_query_t, int &) const noexcept { return 0; }
        int query(forwarded_query_t, int &&v) const noexcept { return v; }
    };
    auto const base = by_ref{};
    auto const first = lexec::env{base, fallback{}};
    auto const second = lexec::env{fallback{}, base, shadowed_env{}};
    auto n = 42;
    static_assert(not lexec::detail::has_query_v<lexec::env<by_ref> const &, forwarded_query_t, int &>);
    static_assert(not lexec::detail::has_query_v<lexec::detail::fwd_env<by_ref>, forwarded_query_t, int &>);
    static_assert(not noexcept(first.query(forwarded_query_t{}, n)));
    static_assert(noexcept(second.query(forwarded_query_t{}, n)));
    static_assert(noexcept(first.query(forwarded_query_t{}, 0)));
    static_assert(not lexec::detail::has_query_v<decltype(first) &, forwarded_query_t>);
    CHECK(&first.query(forwarded_query_t{}, n) == &n);
    CHECK(first.query(forwarded_query_t{}, 7) == 7);
    CHECK(second.query(forwarded_query_t{}, n) == 0);
}

TEST_CASE("read_env reports exceptions from both borrowed and written environments through then") {
    struct source {
        int query(forwarded_query_t) const {
#if LEXEC_HAS_EXCEPTIONS
            throw 42;
#else
            return 42;
#endif
        }
    };
    auto const base = source{};
    static_assert(not noexcept(lexec::detail::hide_sched_env<source>{&base}.query(forwarded_query_t{})));
    auto const read = lexec::read_env(forwarded_query_t{}) | lexec::then([](int v) noexcept { return v; });
    auto const written = read | lexec::write_env(base);
    using sigs = lexec::completion_signatures_of_t<decltype(written), lexec::env<>>;
#if LEXEC_HAS_EXCEPTIONS
    using expected = lexec::completion_signatures<lexec::set_value_t(int), lexec::set_error_t(std::exception_ptr)>;
    static_assert(std::is_same_v<sigs, expected>);
    CHECK_THROWS_AS(lexec::sync_wait(written), int);
    auto const recover = lexec::upon_error([](std::exception_ptr e) noexcept { return e ? 42 : 0; });
    CHECK(run(read | recover, [&]() noexcept -> source const & { return base; }) == 42);
#else
    static_assert(std::is_same_v<sigs, lexec::completion_signatures<lexec::set_value_t(int)>>);
    CHECK(run(written, []() noexcept { return lexec::env<>{}; }) == 42);
#endif
}

TEST_CASE("fwd_env exposes only forwarding queries") {
    auto const e = lexec::env{lexec::prop{custom_query_t{}, 1}, lexec::prop{forwarded_query_t{}, 3}};
    auto const forwarded = lexec::detail::make_fwd_env(e);
    auto const again = lexec::detail::make_fwd_env(forwarded);
    static_assert(std::is_same_v<decltype(forwarded), decltype(again)>);
    CHECK(&again.query(forwarded_query_t{}) == &e.query(forwarded_query_t{}));
    CHECK(forwarded.query(forwarded_query_t{}) == 3);
    CHECK_FALSE(lexec::detail::has_query_v<decltype(forwarded) const &, custom_query_t>);
}

TEST_CASE("then borrows its env") {
    auto log = counts{};
    auto env = tracked_env{log};
    auto const pass = lexec::then([](int const v) noexcept { return v; });
    auto const sndr = lexec::read_env(forwarded_query_t{}) | pass | pass;
    CHECK(run(sndr, [&]() noexcept -> tracked_env & { return env; }) == 42);
    CHECK(log.copies == 0);
    CHECK(log.moves == 0);
    auto const pinned = pinned_env{};
    CHECK(run(sndr, [&]() noexcept -> pinned_env const & { return pinned; }) == 42);
}

TEST_CASE("let keeps the env category") {
    auto const check = [](auto source) {
        auto const sndr = scheduled_just<decltype(source())>{} | lexec::let_value([]() noexcept {
            return lexec::when_all(lexec::read_env(lexec::get_start_scheduler), lexec::read_env(forwarded_query_t{})) |
                   lexec::then([](lexec::inline_scheduler, int const v) noexcept { return v; });
        });
        CHECK(run(sndr, source) == 42);
    };
    auto const pinned = pinned_env{};
    check([&]() noexcept -> pinned_env const & { return pinned; });
    check([]() noexcept { return pinned_env{}; });
}

struct then_domain {
    template <class Sndr, class Env, std::enable_if_t<std::is_same_v<lexec::tag_of_t<Sndr>, lexec::then_t>, int> = 0>
    auto transform_sender(lexec::set_value_t, Sndr &&, Env const &) const noexcept {
        return lexec::just(42);
    }
};

// A scheduler names its domain as the one its work completes in (cplusplus/sender-receiver#379).
struct then_scheduler : lexec::inline_scheduler {
    then_domain query(lexec::get_completion_domain_t<lexec::set_value_t>) const noexcept { return {}; }
};

TEST_CASE("let uses the connected environment category to select the completion domain") {
    auto const check = [](auto source) {
        auto const sndr = scheduled_just<decltype(source()), then_scheduler>{} |
                          lexec::let_value([]() noexcept { return lexec::just(1); }) |
                          lexec::then([](int v) noexcept { return v; });
        CHECK(run(sndr, source) == 42);
    };
    auto const pinned = pinned_env{};
    check([&]() noexcept -> pinned_env const & { return pinned; });
    check([]() noexcept { return pinned_env{}; });
}

TEST_CASE("write_env joins immovable envs") {
    auto const sndr = lexec::read_env([](auto const &env) noexcept {
        if constexpr (lexec::detail::has_query_v<decltype(env), custom_query_t>) {
            return env.query(custom_query_t{});
        }
        return env.query(forwarded_query_t{}) + env.query(unshadowed_query_t{});
    }) | lexec::write_env(lexec::prop{forwarded_query_t{}, 40});
    auto pinned = pinned_env{};
    CHECK(run(sndr, [&]() noexcept -> pinned_env & { return pinned; }) == 42);
    CHECK(run(sndr, []() noexcept { return pinned_env{}; }) == 42);
}

TEST_CASE("continues_on owns attrs") {
    struct sender : decltype(lexec::just()) {
        tracked_env get_env() const noexcept { return tracked_env{log}; }
        counts &log;
    };
    auto log = counts{};
    auto const sndr = sender{{}, log} | lexec::continues_on(lexec::inline_scheduler{}) | lexec::then([]() noexcept {});
    {
        auto const attrs = lexec::get_env(sndr);
        auto const again = lexec::detail::make_fwd_env(attrs);
        REQUIRE(log.alive == 1);
        CHECK(again.query(forwarded_query_t{}) == 42);
        CHECK(log.copies == 0);
        CHECK(log.moves == 0);
    }
    CHECK(log.alive == 0);
}

TEST_CASE("get_stop_token reads the environment's token") {
    auto source = lexec::inplace_stop_source{};
    auto const e = lexec::prop{lexec::get_stop_token, source.get_token()};
    CHECK(lexec::get_stop_token(e) == source.get_token());
    source.request_stop();
    CHECK(lexec::get_stop_token(e).stop_requested());
}

template <int Tag>
struct tagged_allocator : std::allocator<int> {
    using std::allocator<int>::allocator;
};

static_assert(lexec::is_forwarding_query_v<lexec::get_scheduler_allocator_t>);
static_assert(not std::is_invocable_v<lexec::get_scheduler_allocator_t, lexec::env<>>);

TEST_CASE("get_scheduler_allocator prefers the environment's answer to its allocator") {
    using lexec::detail::remove_cvref_t;
    auto const allocator_only = lexec::prop{lexec::get_allocator, tagged_allocator<1>{}};
    static_assert(
        std::is_same_v<remove_cvref_t<decltype(lexec::get_scheduler_allocator(allocator_only))>, tagged_allocator<1>>);

    auto const both = lexec::env{lexec::prop{lexec::get_scheduler_allocator, tagged_allocator<2>{}},
                                 lexec::prop{lexec::get_allocator, tagged_allocator<1>{}}};
    static_assert(std::is_same_v<remove_cvref_t<decltype(lexec::get_scheduler_allocator(both))>, tagged_allocator<2>>);
    static_assert(std::is_same_v<remove_cvref_t<decltype(lexec::get_allocator(both))>, tagged_allocator<1>>);
}

} // namespace env_test

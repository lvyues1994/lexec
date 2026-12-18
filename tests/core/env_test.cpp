#include <lexec/execution.hpp>

#include <doctest/doctest.h>

#include <exception>
#include <type_traits>

namespace env_test {

struct custom_query_t {};                        // not a forwarding query
struct forwarded_query_t : lexec::forwarding_query_t {
    template <class Env>
    constexpr auto operator()(Env const &env) const noexcept -> decltype(env.query(*this)) {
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

struct pinned_env {
    pinned_env() = default;
    pinned_env(pinned_env &&) = delete;

    int query(forwarded_query_t) const noexcept { return 42; }
    int query(custom_query_t) const noexcept { return 2; }
    int query(custom_query_t) noexcept { return -1; }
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
            return lexec::when_all(lexec::read_env(lexec::get_scheduler), lexec::read_env(forwarded_query_t{})) |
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

struct then_scheduler : lexec::inline_scheduler {
    then_domain query(lexec::get_domain_t) const noexcept { return {}; }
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
        return env.query(forwarded_query_t{}) + env.query(custom_query_t{});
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

} // namespace env_test

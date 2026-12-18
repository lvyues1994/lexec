#include "../support/test_receivers.hpp"
#include "../support/test_senders.hpp"

#include <lexec/execution.hpp>

#include <doctest/doctest.h>

#include <exception>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <tuple>
#include <type_traits>
#include <variant>

namespace {

// Declares a value completion but completes with set_stopped.
struct stopping_sender {
    using sender_concept = lexec::sender_t;
    using completion_signatures = lexec::completion_signatures<lexec::set_value_t(int), lexec::set_stopped_t()>;

    template <class Rcvr>
    struct operation {
        using operation_state_concept = lexec::operation_state_t;
        void start() & noexcept { lexec::set_stopped(static_cast<Rcvr &&>(rcvr)); }
        Rcvr rcvr;
    };

    template <class Rcvr>
    operation<Rcvr> connect(Rcvr rcvr) && noexcept {
        return {static_cast<Rcvr &&>(rcvr)};
    }
};

// Sends whether the receiver's environment names the same scheduler for both queries.
struct env_probe_sender {
    using sender_concept = lexec::sender_t;
    using completion_signatures = lexec::completion_signatures<lexec::set_value_t(bool)>;

    template <class Rcvr>
    struct operation {
        using operation_state_concept = lexec::operation_state_t;
        void start() & noexcept {
            auto const env = lexec::get_env(rcvr);
            lexec::set_value(static_cast<Rcvr &&>(rcvr),
                             lexec::get_scheduler(env) == lexec::get_delegation_scheduler(env));
        }
        Rcvr rcvr;
    };

    template <class Rcvr>
    operation<Rcvr> connect(Rcvr rcvr) && noexcept {
        return {static_cast<Rcvr &&>(rcvr)};
    }
};

// Declares a value completion but completes with set_error(E).
template <class E>
struct failing_sender {
    using sender_concept = lexec::sender_t;
    using completion_signatures = lexec::completion_signatures<lexec::set_value_t(int), lexec::set_error_t(E)>;

    template <class Rcvr>
    struct operation {
        using operation_state_concept = lexec::operation_state_t;
        void start() & noexcept { lexec::set_error(static_cast<Rcvr &&>(rcvr), static_cast<E &&>(error)); }
        Rcvr rcvr;
        E error;
    };

    template <class Rcvr>
    operation<Rcvr> connect(Rcvr rcvr) && noexcept {
        return {static_cast<Rcvr &&>(rcvr), static_cast<E &&>(error)};
    }

    E error;
};

template <class E>
failing_sender(E) -> failing_sender<E>;

#if LEXEC_HAS_EXCEPTIONS
struct throws_on_copy {
    throws_on_copy() = default;
    throws_on_copy(throws_on_copy const &) { throw std::runtime_error{"copy"}; }
};

struct throwing_category final : std::error_category {
    char const *name() const noexcept override { return "throwing"; }
    std::string message(int) const override { throw std::logic_error{"message"}; }
};
#endif

using int_or_string_result = std::optional<std::variant<std::tuple<int>, std::tuple<std::string>>>;
static_assert(std::is_same_v<decltype(lexec::sync_wait_with_variant(lexec_test::int_or_string_sender{false})),
                             int_or_string_result>);
static_assert(std::is_same_v<decltype(lexec::sync_wait_with_variant(lexec::just(1, 2.5))),
                             std::optional<std::variant<std::tuple<int, double>>>>);

} // namespace

TEST_CASE("sync_wait returns an empty optional when the sender stops") {
    CHECK_FALSE(lexec::sync_wait(stopping_sender{}).has_value());
}

TEST_CASE("sync_wait provides a run_loop scheduler to the sender") {
    auto const result = lexec::sync_wait(env_probe_sender{});
    REQUIRE(result.has_value());
    CHECK(std::get<0>(*result));
}

TEST_CASE("nested sync_wait and sync_wait_with_variant finish synchronous repeats on the caller") {
    auto const check = [](auto const wait) {
        auto log = lexec_test::completion_log{};
        auto probe = lexec::connect(lexec::repeat_n(lexec::just(), 64),
                                    lexec_test::checked_receiver<lexec::set_value_t()>{&log});
        auto const caller = std::this_thread::get_id();
        auto runs_on_caller = 0;
        auto completed = false;
        auto const count = [&runs_on_caller, caller]() noexcept {
            if (std::this_thread::get_id() == caller) {
                ++runs_on_caller;
            }
        };
        auto const outer = lexec::just() | lexec::then([&] {
            // Start the probe without waiting for it. If it queued on the outer
            // repeat, it will finish after this callback and a blocking repeat here would hang.
            wait(lexec::just() | lexec::then([&probe]() noexcept { lexec::start(probe); }));
            if (log.value_count == 1) {
                completed = wait(lexec::repeat_n(lexec::just() | lexec::then(count), 64)).has_value();
            }
        });
        CHECK(lexec::sync_wait(lexec::repeat_n(outer, 1)).has_value());
        CHECK(log.value_count == 1);
        CHECK(completed);
        CHECK(runs_on_caller == 64);
    };
    check(lexec::sync_wait);
    check(lexec::sync_wait_with_variant);
}

TEST_CASE("nested sync_wait restores the outer trampoline and its FIFO queue") {
    auto const scheduler = lexec::trampoline_scheduler{1};
    auto order = std::string{};
    auto log = lexec_test::completion_log{};
    auto const record = [&](char const event) {
        return lexec::connect(lexec::schedule(scheduler) | lexec::then([&order, event]() noexcept { order += event; }),
                              lexec_test::checked_receiver<lexec::set_value_t()>{&log});
    };
    auto first = record('a');
    auto inner = record('i');
    auto second = record('b');
    auto last = record('c');
    auto const outer = lexec::schedule(scheduler) | lexec::then([&] {
        lexec::start(first);
        lexec::sync_wait(lexec::read_env(lexec::get_scheduler) | lexec::let_value([&inner](auto loop) noexcept {
                             return lexec::schedule(loop) | lexec::then([&inner]() noexcept { lexec::start(inner); });
                         }));
        lexec::start(second);
#if LEXEC_HAS_EXCEPTIONS
        CHECK_THROWS_AS(lexec::sync_wait_with_variant(failing_sender{42}), int);
#endif
        lexec::start(last);
        order += '|';
    });
    CHECK(lexec::sync_wait(outer).has_value());
    CHECK(order == "i|abc");
}

#if LEXEC_HAS_EXCEPTIONS
TEST_CASE("sync_wait rethrows errors") {
    CHECK_THROWS_AS(lexec::sync_wait(failing_sender{std::make_exception_ptr(std::runtime_error{"boom"})}),
                    std::runtime_error);
    CHECK_THROWS_AS(lexec::sync_wait(failing_sender{std::make_error_code(std::errc::timed_out)}), std::system_error);
    CHECK_THROWS_AS(lexec::sync_wait(failing_sender{42}), int);
    CHECK_THROWS_AS(lexec::sync_wait(lexec::just(1) | lexec::then([](int) -> int { throw std::logic_error{"then"}; })),
                    std::logic_error);
}

TEST_CASE("sync_wait rethrows message failures") {
    auto const category = throwing_category{};
    auto const error = std::error_code{1, category};
    CHECK_THROWS_AS(lexec::sync_wait(failing_sender{error}), std::logic_error);
    CHECK_THROWS_AS(lexec::sync_wait_with_variant(failing_sender{error}), std::logic_error);
}

TEST_CASE("sync_wait rethrows error copy failures") {
    using sender = failing_sender<throws_on_copy const &>;
    auto const error = throws_on_copy{};
    CHECK_THROWS_AS(lexec::sync_wait(sender{error}), std::runtime_error);
    CHECK_THROWS_AS(lexec::sync_wait_with_variant(sender{error}), std::runtime_error);
}

// The result holds a copy of a value sent by reference; the copy's exception is rethrown.
TEST_CASE("sync_wait and sync_wait_with_variant rethrow an exception from storing the value") {
    auto source = throws_on_copy{};
    auto const send_reference = [&source] {
        return lexec::just() | lexec::then([&source]() noexcept -> throws_on_copy & { return source; });
    };
    CHECK_THROWS_AS(lexec::sync_wait(send_reference()), std::runtime_error);
    CHECK_THROWS_AS(lexec::sync_wait_with_variant(send_reference()), std::runtime_error);
}
#endif

TEST_CASE("sync_wait_with_variant returns whichever values the sender completed with") {
    auto const number = lexec::sync_wait_with_variant(lexec_test::int_or_string_sender{false});
    REQUIRE(number.has_value());
    CHECK(std::get<0>(std::get<std::tuple<int>>(*number)) == 7);
    auto const text = lexec::sync_wait_with_variant(lexec_test::int_or_string_sender{true});
    REQUIRE(text.has_value());
    CHECK(std::get<0>(std::get<std::tuple<std::string>>(*text)) == "text");
}

TEST_CASE("sync_wait_with_variant takes a sender with one value completion, or none") {
    auto const pair = lexec::sync_wait_with_variant(lexec::just(1, 2.5));
    REQUIRE(pair.has_value());
    CHECK(std::get<0>(*pair) == std::tuple<int, double>{1, 2.5});
    CHECK_FALSE(lexec::sync_wait_with_variant(lexec::just_stopped()).has_value());
}

TEST_CASE("sync_wait_with_variant returns an empty optional when the sender stops") {
    CHECK_FALSE(lexec::sync_wait_with_variant(stopping_sender{}).has_value());
}

TEST_CASE("sync_wait_with_variant provides a run_loop scheduler to the sender") {
    auto const result = lexec::sync_wait_with_variant(env_probe_sender{});
    REQUIRE(result.has_value());
    CHECK(std::get<0>(std::get<0>(*result)));
}

#if LEXEC_HAS_EXCEPTIONS
TEST_CASE("sync_wait_with_variant rethrows errors") {
    CHECK_THROWS_AS(lexec::sync_wait_with_variant(failing_sender{std::make_error_code(std::errc::timed_out)}),
                    std::system_error);
    CHECK_THROWS_AS(lexec::sync_wait_with_variant(failing_sender{42}), int);
}
#endif

#include "../support/test_receivers.hpp"
#include "../support/test_senders.hpp"

#include <lexec/execution.hpp>

#include <doctest/doctest.h>

#include <memory>
#include <type_traits>

namespace write_env_test {

struct outer_domain {};
struct written_domain {};

} // namespace write_env_test

namespace {

using lexec::completion_signatures;
using lexec::completion_signatures_of_t;
using lexec::set_error_t;
using lexec::set_stopped_t;
using lexec::set_value_t;

struct answer_t {
    template <class Env>
    constexpr auto operator()(Env const &env) const noexcept -> decltype(env.query(*this)) {
        return env.query(*this);
    }
};

inline constexpr answer_t answer{};

// The written environment answers what read_env asks, so no receiver environment is needed.
using answered = decltype(lexec::write_env(lexec::read_env(answer), lexec::prop{answer, 42}));
static_assert(lexec::is_sender_in_v<answered>);
static_assert(std::is_same_v<completion_signatures_of_t<answered>, completion_signatures<set_value_t(int const &)>>);

// A non-forwarding answer supplied only by the receiver cannot satisfy the child.
using unanswered = decltype(lexec::write_env(lexec::read_env(answer), lexec::env<>{}));
using answer_env = lexec::prop<answer_t, int>;
static_assert(not lexec::is_sender_in_v<unanswered, answer_env>);
static_assert(not lexec::is_sender_in_v<unanswered, answer_env const &>);

// The child's completions are the write_env's.
static_assert(std::is_same_v<completion_signatures_of_t<decltype(lexec::write_env(lexec_test::value_or_stopped_sender{},
                                                                                  lexec::prop{answer, 1}))>,
                             completion_signatures<set_value_t(int), set_stopped_t()>>);

// A start scheduler written without a domain takes the receiver's domain's place: the
// domain is that scheduler's, as it must be (cplusplus/sender-receiver#387).
using write_env_test::outer_domain;
using write_env_test::written_domain;
using written_start =
    decltype(lexec::write_env(lexec::read_env(lexec::get_domain),
                              lexec::prop{lexec::get_start_scheduler, lexec_test::scheduler_in<written_domain>{}}));
static_assert(std::is_same_v<completion_signatures_of_t<written_start, lexec::prop<lexec::get_domain_t, outer_domain>>,
                             completion_signatures<set_value_t(written_domain)>>);

} // namespace

TEST_CASE("write_env passes every channel of its child through") {
    auto log = lexec_test::completion_log{};
    auto error_op = lexec::connect(lexec::write_env(lexec::just_error(1), lexec::prop{answer, 1}),
                                   lexec_test::checked_receiver<set_error_t(int)>{&log});
    lexec::start(error_op);
    auto stopped_op = lexec::connect(lexec::write_env(lexec_test::value_or_stopped_sender{true, 0}, lexec::prop{answer, 1}),
                                     lexec_test::checked_receiver<set_value_t(int), set_stopped_t()>{&log});
    lexec::start(stopped_op);
    CHECK(log.error_count == 1);
    CHECK(log.stopped_count == 1);
    CHECK(log.total() == 2);
}

TEST_CASE("write_env carries move-only values") {
    auto const result =
        lexec::sync_wait(lexec::write_env(lexec::just(std::make_unique<int>(3)), lexec::prop{answer, 1}));
    CHECK(*std::get<0>(*result) == 3);
}

TEST_CASE("write_env answers the child's queries") {
    CHECK(std::get<0>(*lexec::sync_wait(lexec::write_env(lexec::read_env(answer), lexec::prop{answer, 42}))) == 42);
    CHECK(std::get<0>(*lexec::sync_wait(lexec::read_env(answer) | lexec::write_env(lexec::prop{answer, 7}))) == 7);
}

TEST_CASE("the innermost written environment shadows the outer ones") {
    auto const sender =
        lexec::write_env(lexec::write_env(lexec::read_env(answer), lexec::prop{answer, 1}), lexec::prop{answer, 2});
    CHECK(std::get<0>(*lexec::sync_wait(sender)) == 1);
}

TEST_CASE("only forwarding queries cross another write_env") {
    auto source = lexec::inplace_stop_source{};
    source.request_stop();
    auto const outer = lexec::env{lexec::prop{answer, 7}, lexec::prop{lexec::get_stop_token, source.get_token()},
                                  lexec::prop{lexec::get_allocator, std::allocator<int>{}}};
    auto const read = lexec::read_env([](auto const &env) noexcept {
        static_assert(std::is_same_v<decltype(lexec::get_allocator(env)), std::allocator<int> const &>);
        return not std::is_invocable_v<answer_t, decltype(env)> and lexec::get_stop_token(env).stop_requested();
    });
    auto const nested = read | lexec::write_env(lexec::env<>{}) | lexec::write_env(outer);
    auto const result = lexec::sync_wait(nested);
    REQUIRE(result.has_value());
    CHECK(std::get<0>(*result));
}

TEST_CASE("the receiver's scheduler stays visible behind the written environment") {
    auto const result = lexec::sync_wait(lexec::write_env(lexec::read_env(lexec::get_scheduler), lexec::prop{answer, 1}));
    static_assert(
        std::is_same_v<std::remove_const_t<decltype(result)>, std::optional<std::tuple<lexec::detail::run_loop_scheduler>>>);
    CHECK(result.has_value());
}

TEST_CASE("write_env passes a stop token to its child and unstoppable hides it") {
    auto source = lexec::inplace_stop_source{};
    source.request_stop();
    auto const with_token = lexec::prop{lexec::get_stop_token, source.get_token()};

    auto const seen = lexec::sync_wait(lexec::write_env(lexec::read_env(lexec::get_stop_token), with_token));
    CHECK(std::get<0>(*seen).stop_requested());

    auto const hidden =
        lexec::sync_wait(lexec::write_env(lexec::read_env(lexec::get_stop_token) | lexec::unstoppable, with_token));
    static_assert(std::is_same_v<std::remove_const_t<decltype(hidden)>, std::optional<std::tuple<lexec::never_stop_token>>>);
    CHECK(hidden.has_value());
}

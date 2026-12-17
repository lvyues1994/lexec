#include "../support/reference_then.hpp"
#include "../support/test_receivers.hpp"

#include <lexec/any_sender_of.hpp>
#include <lexec/execution.hpp>

#include <doctest/doctest.h>

#include <utility>

// Keep this in its own translation unit. Checking sender traits first, as sync_wait
// does, can hide recursive constructor substitution on Clang.
TEST_CASE("any_sender_of connects directly") {
    lexec::any_sender_of<lexec::set_value_t(int)> sender = lexec::just(1);
    auto value = 0;
    auto op = lexec::connect(std::move(sender), lexec_test::int_sink{&value});
    CHECK(value == 0);
    lexec::start(op);
    CHECK(value == 1);
}

TEST_CASE("an erased scheduler's sender connects before a scheduler trait check") {
    using sender = lexec::any_sender_of<lexec::set_value_t(), lexec::set_stopped_t()>;
    using receiver = lexec_test::checked_receiver<lexec::set_value_t(), lexec::set_stopped_t()>;
    lexec::any_scheduler<sender> scheduler = lexec::inline_scheduler{};
    auto log = lexec_test::completion_log{};
    auto op = lexec::connect(lexec::schedule(scheduler), receiver{&log});
    lexec::start(op);
    CHECK(log.value_count == 1);
}

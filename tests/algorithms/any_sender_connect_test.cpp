#include "../support/reference_then.hpp"
#include "../support/test_receivers.hpp"

#include <lexec/any_sender_of.hpp>
#include <lexec/execution.hpp>

#include <doctest/doctest.h>

#include <exception>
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
    lexec::any_scheduler<sender> scheduler = lexec::trampoline_scheduler{};
    auto log = lexec_test::completion_log{};
    auto op = lexec::connect(lexec::schedule(scheduler), receiver{&log});
    lexec::start(op);
    CHECK(log.value_count == 1);
}

TEST_CASE("any_scheduler keeps declared progress") {
    using error = lexec::set_error_t(std::exception_ptr);
    using sender = lexec::any_sender_of<lexec::set_value_t(), lexec::set_stopped_t(), error>;
    using receiver = lexec_test::checked_receiver<lexec::set_value_t(), lexec::set_stopped_t(), error>;
    using progress = lexec::forward_progress_guarantee;
    using queries = lexec::queries<progress(lexec::get_forward_progress_guarantee_t) noexcept>;
    using scheduler = lexec::any_scheduler<sender, queries>;

    auto loop = lexec::run_loop{};
    auto const concrete = loop.get_scheduler();
    auto const erased = scheduler{concrete};
    auto log = lexec_test::completion_log{};
    auto op = lexec::connect(lexec::schedule(erased), receiver{&log});
    lexec::start(op);
    loop.finish();
    loop.run();
    CHECK(log.value_count == 1);
    CHECK(lexec::get_forward_progress_guarantee(concrete) == progress::parallel);
    CHECK(lexec::get_forward_progress_guarantee(erased) == lexec::get_forward_progress_guarantee(concrete));
    CHECK(lexec::get_forward_progress_guarantee(lexec::any_scheduler<sender>{concrete}) == progress::weakly_parallel);
}

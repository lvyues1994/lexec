#include "../support/test_receivers.hpp"
#include "../support/test_senders.hpp"

#include <lexec/any_sender_of.hpp>
#include <lexec/execution.hpp>

#include <doctest/doctest.h>

#include <array>
#include <cstddef>
#include <exception>
#include <memory>
#include <new>
#include <ostream>
#include <stdexcept>
#include <thread>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace {

using lexec::completion_signatures;
using lexec::set_error_t;
using lexec::set_stopped_t;
using lexec::set_value_t;

using int_sender = lexec::any_sender_of<set_value_t(int), set_error_t(std::exception_ptr), set_stopped_t()>;
using void_sender = lexec::any_sender_of<set_value_t(), set_stopped_t()>;

struct answer_t {
    template <class Env>
    auto operator()(Env const &env) const noexcept -> decltype(env.query(*this)) {
        return env.query(*this);
    }
};

inline constexpr answer_t answer{};

using answering_receiver = lexec::any_receiver<completion_signatures<set_value_t(int)>, lexec::queries<int(answer_t) noexcept>>;

using reference_reader = lexec::any_sender<lexec::any_receiver<completion_signatures<set_value_t(int const &)>,
                                                              lexec::queries<int const &(answer_t) noexcept>>>;

template <class R>
using query_sender = lexec::any_sender<lexec::any_receiver<completion_signatures<set_value_t()>>,
                                       lexec::queries<R(answer_t) noexcept>>;

template <class Env>
struct observing_receiver {
    using receiver_concept = lexec::receiver_t;
    Env get_env() const noexcept { return static_cast<Env>(env); }
    void set_value(int const &value) && noexcept { observed = &value; }

    Env env;
    int const *&observed;
};

template <class Env>
struct attributed_sender : decltype(lexec::just()) {
    Env get_env() const noexcept { return static_cast<Env>(env); }
    Env env;
};

template <class Result>
struct answer_env {
    Result query(answer_t) const noexcept;
};

template <class Env>
inline constexpr bool rejects_reference_v =
    not lexec::is_sender_to_v<reference_reader, observing_receiver<Env>> and
    not std::is_constructible_v<query_sender<int const &>, attributed_sender<Env>>;

static_assert(rejects_reference_v<lexec::prop<answer_t, int>>); // temporary containing the member
static_assert(rejects_reference_v<lexec::prop<answer_t, int> &&>);
static_assert(rejects_reference_v<answer_env<int> const &>);
static_assert(rejects_reference_v<lexec::prop<answer_t, short> const &>); // converts through a temporary int
static_assert(rejects_reference_v<answer_env<int &&> const &>);
static_assert(rejects_reference_v<lexec::env<> const &>);
static_assert(not std::is_constructible_v<query_sender<int &&>, attributed_sender<answer_env<int &&> const &>>);

// The intermediate erased receiver returns a proxy by value.
using nested_reader = lexec::any_sender<lexec::any_receiver<completion_signatures<set_value_t(int const &), set_stopped_t()>,
                                                           lexec::queries<int const &(answer_t) noexcept>>>;
static_assert(not std::is_constructible_v<nested_reader, reference_reader>);

struct throwing_copy {
    throwing_copy(throwing_copy const &) noexcept(false);
};

static_assert(not std::is_constructible_v<query_sender<throwing_copy>,
                                          attributed_sender<answer_env<throwing_copy const &> const &>>);

struct throwing_conversion {
    operator int() const noexcept(false);
};

static_assert(not lexec::is_sender_to_v<lexec::any_sender<answering_receiver>,
                                         observing_receiver<answer_env<throwing_conversion>>>);

template <class R>
struct answering_scheduler : lexec::inline_scheduler {
    R query(answer_t) const noexcept { return value; }
    std::decay_t<R> value;
};

using progress_query = lexec::forward_progress_guarantee(lexec::get_forward_progress_guarantee_t) noexcept;

struct progress_proxy {
    progress_proxy(lexec::forward_progress_guarantee) noexcept;
    operator lexec::forward_progress_guarantee() const noexcept(false);
};

using proxy_queries = lexec::queries<progress_proxy(lexec::get_forward_progress_guarantee_t) noexcept>;
static_assert(not std::is_constructible_v<lexec::any_scheduler<void_sender, proxy_queries>, lexec::inline_scheduler>);

template <class R>
using query_scheduler = lexec::any_scheduler<void_sender, lexec::queries<R(answer_t) noexcept, progress_query>>;

static_assert(not std::is_constructible_v<query_scheduler<int>, lexec::inline_scheduler>);
using fallible_scheduler =
    lexec::any_scheduler<lexec::any_sender_of<set_value_t(), set_error_t(std::exception_ptr)>>;
static_assert(not std::is_constructible_v<void_sender, lexec::schedule_result_t<fallible_scheduler>>);
static_assert(not std::is_constructible_v<query_scheduler<int const &>, answering_scheduler<int>>);
static_assert(not std::is_constructible_v<query_scheduler<int const &>, answering_scheduler<short const &>>);
static_assert(not std::is_constructible_v<query_scheduler<int>, answering_scheduler<throwing_conversion>>);
static_assert(std::is_nothrow_constructible_v<query_scheduler<int>, answering_scheduler<short const &>>);

struct add_one {
    int operator()(int const v) const noexcept { return v + 1; }
};

static_assert(std::is_same_v<lexec::completion_signatures_of_t<int_sender>,
                             completion_signatures<set_value_t(int), set_error_t(std::exception_ptr), set_stopped_t()>>);
static_assert(std::is_constructible_v<int_sender, decltype(lexec::just(1))>);
// A sender whose completions the erased sender cannot deliver cannot be erased.
static_assert(not std::is_constructible_v<void_sender, decltype(lexec::just(1))>);
static_assert(not std::is_copy_constructible_v<int_sender>);
static_assert(lexec::is_scheduler_v<lexec::any_scheduler<void_sender>>);

} // namespace

namespace any_sender_test {

// A stoppable token of its own type, so that the erased operation has to forward stop
// requests to an inplace_stop_token.
struct wrapped_token;

template <class Fn>
struct wrapped_callback {
    template <class Init>
    explicit wrapped_callback(wrapped_token const &token, Init &&init) noexcept;

    lexec::inplace_stop_callback<Fn> callback;
};

struct wrapped_token {
    template <class Fn>
    using callback_type = wrapped_callback<Fn>;

    bool stop_requested() const noexcept { return inner.stop_requested(); }
    bool stop_possible() const noexcept { return inner.stop_possible(); }
    friend bool operator==(wrapped_token const &a, wrapped_token const &b) noexcept { return a.inner == b.inner; }
    friend bool operator!=(wrapped_token const &a, wrapped_token const &b) noexcept { return a.inner != b.inner; }

    lexec::inplace_stop_token inner;
};

template <class Fn>
template <class Init>
wrapped_callback<Fn>::wrapped_callback(wrapped_token const &token, Init &&init) noexcept
    : callback(token.inner, static_cast<Init &&>(init)) {}

static_assert(lexec::is_stoppable_token_v<wrapped_token>);

// Leave exactly one possible address for the aligned operation, distinct
// from the pointer that must be returned to the allocator.
struct arena {
    alignas(128) std::byte storage[256];
    std::size_t limit = sizeof(storage) - 1;
    std::size_t bytes = 0;
    bool exhausted = false;
    bool fail_connect = false;
    int allocations = 0;
    int releases = 0;
    bool matched = false;
    int environments = 0;
    int constructions = 0;
    int destructions = 0;
    bool destroyed_while_live = false;
    void *started = nullptr;
};

template <class T>
struct arena_allocator {
    using value_type = T;

    explicit arena_allocator(arena &a_) noexcept : a(a_) {}
    template <class U>
    arena_allocator(arena_allocator<U> const &other) noexcept : a(other.a) {}

    std::size_t max_size() const noexcept { return a.limit; }
    T *allocate(std::size_t const n) {
        ++a.allocations;
        if (a.exhausted or n > max_size()) {
#if LEXEC_HAS_EXCEPTIONS
            throw std::bad_alloc{};
#else
            std::terminate();
#endif
        }
        a.bytes = n;
        return a.storage + 1;
    }

    void deallocate(T *const p, std::size_t const n) noexcept {
        ++a.releases;
        a.matched = p == a.storage + 1 and n == a.bytes;
    }

    arena &a;
};

struct arena_receiver {
    using receiver_concept = lexec::receiver_t;

    struct environment {
        explicit environment(arena &a) noexcept : alloc(a) { ++a.environments; }
        environment(environment &&) = delete;
        ~environment() { --alloc.a.environments; }
        arena_allocator<int> const &query(lexec::get_allocator_t) const noexcept { return alloc; }
        arena_allocator<int> alloc;
    };

    environment get_env() const noexcept { return environment{a}; }
    void set_value(void *const address) && noexcept { a.started = address; }
    arena &a;
};

using address_sender = lexec::any_sender_of<set_value_t(void *)>;

struct aligned_sender {
    using sender_concept = lexec::sender_t;
    using completion_signatures = address_sender::completion_signatures;

    template <class Rcvr>
    struct alignas(128) operation {
        using operation_state_concept = lexec::operation_state_t;

        operation(Rcvr rcvr_, arena &a_) : rcvr(std::move(rcvr_)), a(a_) {
            ++a.constructions;
#if LEXEC_HAS_EXCEPTIONS
            if (a.fail_connect) {
                throw std::runtime_error{"connect"};
            }
#endif
        }
        operation(operation &&) = delete;
        ~operation() {
            ++a.destructions;
            a.destroyed_while_live = a.environments == 1 and a.releases == 0;
        }
        void start() & noexcept { lexec::set_value(std::move(rcvr), static_cast<void *>(this)); }
        Rcvr rcvr;
        arena &a;
    };

    template <class Rcvr>
    operation<Rcvr> connect(Rcvr rcvr) const { return {std::move(rcvr), a}; }
    arena &a;
};

TEST_CASE("any_sender aligns in place") {
    auto a = arena{};
    address_sender sender = aligned_sender{a};
    CHECK(a.allocations == 0);
    {
        auto op = lexec::connect(std::move(sender), arena_receiver{a});
        CHECK(a.allocations == 1);
        CHECK(a.bytes == a.limit);
        CHECK(a.constructions == 1);
        CHECK(a.started == nullptr);
        lexec::start(op);
        CHECK(a.started == a.storage + 128);
        CHECK(a.releases == 0);
    }
    CHECK(a.destructions == 1);
    CHECK(a.destroyed_while_live);
    CHECK(a.releases == 1);
    CHECK(a.matched);
    CHECK(a.environments == 0);
}

TEST_CASE("any_scheduler allocates before start") {
    auto a = arena{};
    auto const scheduler = lexec::any_scheduler<void_sender>{lexec::trampoline_scheduler{}};
    auto log = lexec_test::completion_log{};
    auto work = lexec::write_env(lexec::schedule(scheduler), lexec::prop{lexec::get_allocator, arena_allocator<int>{a}});
    SUBCASE("never started") {
        {
            auto op = lexec::connect(std::move(work), lexec_test::checked_receiver<set_value_t(), set_stopped_t()>{&log});
            CHECK(a.allocations == 1);
            CHECK(a.releases == 0);
        }
        CHECK(log.total() == 0);
    }
    SUBCASE("destroyed during start") {
        lexec_test::start_destroyed_on_completion(std::move(work), log);
        CHECK(log.value_count == 1);
    }
    CHECK(a.allocations == 1);
    CHECK(a.releases == 1);
    CHECK(a.matched);
}

TEST_CASE("nested erasure retains the environment supplying the forwarded allocator") {
    using allocator = std::allocator<std::byte>;
    struct environment {
        environment const *&owner;
        environment(environment &&) = delete;
        explicit environment(environment const *&owner_) noexcept : owner(owner_) {}
        ~environment() {
            if (owner == this) {
                owner = nullptr;
            }
        }
        allocator query(lexec::get_allocator_t) const noexcept {
            owner = this;
            return {};
        }
    };
    struct receiver {
        using receiver_concept = lexec::receiver_t;
        environment const *&owner;
        environment get_env() const noexcept { return environment{owner}; }
        void set_value() && noexcept {}
    };
    using queries = lexec::queries<allocator(lexec::get_allocator_t) noexcept>;
    using outer = lexec::any_sender<lexec::any_receiver<completion_signatures<set_value_t()>, queries>>;
    environment const *owner = nullptr;
    {
        outer sender = lexec::any_sender_of<set_value_t()>{lexec::just()};
        auto op = lexec::connect(std::move(sender), receiver{owner});
        CHECK(owner != nullptr);
        lexec::start(op);
        CHECK(owner != nullptr);
    }
    CHECK(owner == nullptr);
}

#if LEXEC_HAS_EXCEPTIONS
TEST_CASE("any_sender rolls back") {
    auto a = arena{};
    address_sender sender = aligned_sender{a};
    SUBCASE("construction fails") {
        a.fail_connect = true;
        CHECK_THROWS_AS(lexec::connect(std::move(sender), arena_receiver{a}), std::runtime_error);
        CHECK(a.constructions == 1);
        CHECK(a.allocations == 1);
        CHECK(a.releases == 1);
        CHECK(a.matched);
    }
    SUBCASE("allocation fails") {
        a.exhausted = true;
        CHECK_THROWS_AS(lexec::connect(std::move(sender), arena_receiver{a}), std::bad_alloc);
        CHECK(a.allocations == 1);
        CHECK(a.constructions == 0);
        CHECK(a.releases == 0);
    }
    SUBCASE("padding exceeds max_size") {
        a.limit = 128;
        CHECK_THROWS_AS(lexec::connect(std::move(sender), arena_receiver{a}), std::bad_alloc);
        CHECK(a.allocations == 0);
        CHECK(a.constructions == 0);
    }
    CHECK(a.destructions == 0);
    CHECK(a.environments == 0);
}
#endif

} // namespace any_sender_test

using any_sender_test::wrapped_token;

TEST_CASE("an any_sender holds and runs any sender with the declared completions") {
    int_sender value = lexec::just(41) | lexec::then(add_one{});
    CHECK(std::get<0>(*lexec::sync_wait(std::move(value))) == 42);
    lexec::any_sender_of<set_value_t(std::unique_ptr<int>)> owned = lexec::just(std::make_unique<int>(3));
    CHECK(*std::get<0>(*lexec::sync_wait(std::move(owned))) == 3);
}

#if LEXEC_HAS_EXCEPTIONS
TEST_CASE("an any_sender passes its sender's errors on") {
    int_sender failure = lexec::just() | lexec::then([]() -> int { throw std::runtime_error{"erased"}; });
    CHECK_THROWS_AS(lexec::sync_wait(std::move(failure)), std::runtime_error);
}
#endif

TEST_CASE("senders of different types share one any_sender type") {
    auto pool = lexec::static_thread_pool{2};
    auto senders = std::vector<int_sender>{};
    senders.emplace_back(lexec::just(1));
    senders.emplace_back(lexec::just(1) | lexec::then(add_one{}));
    senders.emplace_back(lexec::schedule(pool.get_scheduler()) | lexec::then([] { return 3; }));
    senders.emplace_back(lexec::just(std::array<int, 16>{}) | lexec::then([](std::array<int, 16> a) { return static_cast<int>(a.size()); }));
    auto total = 0;
    for (auto &sender : senders) {
        total += std::get<0>(*lexec::sync_wait(std::move(sender)));
    }
    CHECK(total == 1 + 2 + 3 + 16);
}

TEST_CASE("an erased receiver's queries reach the erased sender") {
    lexec::any_sender<answering_receiver> reader = lexec::read_env(answer);
    auto const result = lexec::sync_wait(lexec::write_env(std::move(reader), lexec::prop{answer, 42}));
    CHECK(std::get<0>(*result) == 42);
}

TEST_CASE("a scope's stop-token write filters non-forwarding queries during connection probes") {
    auto scope = lexec::counting_scope{};
    auto const token = scope.get_token();
    auto const written = lexec::prop{answer, 42};
    using reader = lexec::any_sender<answering_receiver>;
    using outside = decltype(lexec::write_env(token.wrap(std::declval<reader>()), written));
    using stoppable = lexec::prop<lexec::get_stop_token_t, lexec::inplace_stop_token>;
    static_assert(lexec::is_sender_in_v<outside, lexec::env<>>);
    static_assert(not lexec::is_sender_to_v<outside, lexec_test::checked_receiver<set_value_t(int)>>);
    static_assert(not lexec::is_sender_to_v<outside, observing_receiver<stoppable>>);
    using associated = decltype(lexec::write_env(lexec::associate(std::declval<reader>(), token), written));
    using sink = lexec_test::checked_receiver<set_value_t(int), set_stopped_t()>;
    static_assert(not lexec::is_sender_to_v<associated, sink>);

    auto inside = token.wrap(lexec::write_env(reader{lexec::read_env(answer)}, written));
    static_assert(lexec::is_sender_to_v<decltype(inside), observing_receiver<stoppable>>);
    auto const result = lexec::sync_wait(std::move(inside));
    REQUIRE(result.has_value());
    CHECK(std::get<0>(*result) == 42);
}

TEST_CASE("an unrelated erasure candidate does not prevent selecting the original sender") {
    using queries = lexec::queries<lexec::inline_scheduler(lexec::get_start_scheduler_t) noexcept>;
    using reader = lexec::any_sender<lexec::any_receiver<completion_signatures<set_value_t(int)>, queries>>;
    auto wrapped = reader{lexec::just(1)} | lexec::then(add_one{});
    using wrapped_type = decltype(wrapped);
    // Even matching completions cannot make up for a missing start scheduler.
    static_assert(not std::is_constructible_v<int_sender, wrapped_type>);
    auto selected = std::variant<void_sender, wrapped_type>{std::move(wrapped)};
    CHECK(selected.index() == 1);
}

TEST_CASE("an erased value query can return a small scheduler by value") {
    using scheduler = lexec::any_scheduler<void_sender>;
    using receiver = lexec::any_receiver<completion_signatures<set_value_t(scheduler)>,
                                         lexec::queries<scheduler(lexec::get_start_scheduler_t) noexcept>>;
    lexec::any_sender<receiver> reader = lexec::read_env(lexec::get_start_scheduler);
    auto pool = lexec::static_thread_pool{1};
    auto const result = lexec::sync_wait(lexec::starts_on(pool.get_scheduler(), std::move(reader)));
    REQUIRE(result.has_value());
    CHECK(std::get<0>(*result) == scheduler{pool.get_scheduler()});
}

TEST_CASE("read_env through an erased receiver preserves the borrowed member's identity") {
    auto const env = lexec::prop{answer, 42};
    int const *observed = nullptr;
    reference_reader reader = lexec::read_env(answer);
    auto op = lexec::connect(std::move(reader), observing_receiver<decltype(env) &>{env, observed});
    lexec::start(op);
    CHECK(observed == &env.value);
}

TEST_CASE("erased sender attributes allow a direct reference to a base subobject") {
    struct base {};
    struct derived : base {};
    auto const env = lexec::prop{answer, derived{}};
    query_sender<base const &> sender = attributed_sender<decltype(env) &>{{}, env};
    CHECK(&answer(lexec::get_env(sender)) == &env.value);
}

TEST_CASE("an erased value query converts while the temporary attributes are alive and does not cache them") {
    struct counted {
        explicit counted(int &alive_) noexcept : alive(alive_) { ++alive; }
        counted(counted const &other) noexcept : counted(other.alive) {}
        ~counted() { --alive; }
        operator int() const noexcept { return alive; }
        int &alive;
    };

    auto alive = 0;
    using property = lexec::prop<answer_t, counted>;
    query_sender<int> sender = attributed_sender<property>{{}, {answer, counted{alive}}};
    auto const attrs = lexec::get_env(sender);
    REQUIRE(alive == 1);
    CHECK(answer(attrs) == 2); // the stored property and the temporary returned by get_env
    CHECK(alive == 1);
}

TEST_CASE("the erased sender sees the receiver's stop requests") {
    auto source = lexec::inplace_stop_source{};
    source.request_stop();
    lexec::any_sender_of<set_value_t(), set_stopped_t()> direct = lexec_test::until_stopped_sender{};
    CHECK_FALSE(lexec::sync_wait(lexec::write_env(std::move(direct), lexec::prop{lexec::get_stop_token, source.get_token()}))
                    .has_value());

    auto other = lexec::inplace_stop_source{};
    auto log = lexec_test::completion_log{};
    lexec::any_sender_of<set_value_t(), set_stopped_t()> forwarded = lexec_test::until_stopped_sender{};
    auto op = lexec::connect(lexec::write_env(std::move(forwarded), lexec::prop{lexec::get_stop_token, wrapped_token{other.get_token()}}),
                             lexec_test::checked_receiver<set_value_t(), set_stopped_t()>{&log});
    lexec::start(op);
    CHECK(log.stopped_count == 0);
    other.request_stop();
    CHECK(log.stopped_count == 1);
}

// The forwarded request completes the erased sender inside the erased operation's own
// stop source, and the receiver destroys the operation at once.
TEST_CASE("an erased operation may go as soon as a forwarded stop request completes it") {
    auto source = lexec::inplace_stop_source{};
    auto log = lexec_test::completion_log{};
    auto a = any_sender_test::arena{};
    lexec::any_sender_of<set_value_t(), set_stopped_t()> erased = lexec_test::until_stopped_sender{};
    auto env = lexec::env{lexec::prop{lexec::get_stop_token, wrapped_token{source.get_token()}},
                          lexec::prop{lexec::get_allocator, any_sender_test::arena_allocator<int>{a}}};
    lexec_test::start_destroyed_on_completion(lexec::write_env(std::move(erased), env), log);
    CHECK(a.allocations == 1);
    CHECK(a.releases == 0);
    auto notifier = std::thread{[&source] { source.request_stop(); }};
    notifier.join();
    CHECK(log.stopped_count == 1);
    CHECK(a.releases == 1);
    CHECK(a.matched);
}

TEST_CASE("an any_sender can be moved before it is connected") {
    int_sender first = lexec::just(5);
    int_sender second = std::move(first);
    int_sender third = lexec::just(0);
    third = std::move(second);
    CHECK(std::get<0>(*lexec::sync_wait(std::move(third))) == 5);
}

TEST_CASE("an any_scheduler schedules on the scheduler it holds") {
    using scheduler = lexec::any_scheduler<void_sender>;
    auto pool = lexec::static_thread_pool{2};
    auto const on_pool = scheduler{pool.get_scheduler()};
    auto const inline_one = scheduler{lexec::inline_scheduler{}};
    auto const where = lexec::sync_wait(lexec::schedule(on_pool) | lexec::then([] { return std::this_thread::get_id(); }));
    CHECK(std::get<0>(*where) != std::this_thread::get_id());
    CHECK(lexec::sync_wait(lexec::schedule(inline_one)).has_value());
    auto const copy = on_pool;
    CHECK(copy == on_pool);
    CHECK(on_pool != inline_one);
    auto other_pool = lexec::static_thread_pool{1};
    CHECK(on_pool != scheduler{other_pool.get_scheduler()});
    auto const completes_on = lexec::get_completion_scheduler<set_value_t>(lexec::get_env(lexec::schedule(on_pool)));
    CHECK(completes_on == on_pool);
}

TEST_CASE("any_scheduler queries its own copy") {
    auto const first = query_scheduler<int const &>{answering_scheduler<int const &>{{}, 42}};
    auto copy = first;
    auto const moved = std::move(copy);
    CHECK(moved == first);
    static_assert(std::is_same_v<decltype(answer(moved)), int const &>);
    CHECK(answer(moved) == 42);
    CHECK(&answer(moved) != &answer(first));
    CHECK(moved.query(lexec::get_forward_progress_guarantee) == lexec::forward_progress_guarantee::weakly_parallel);

    auto const sndr = lexec::schedule(moved);
    auto const attrs = lexec::get_env(sndr);
    static_assert(not std::is_invocable_v<answer_t, decltype(attrs)>);
    auto const completes_on = lexec::get_completion_scheduler<set_value_t>(attrs);
    CHECK(answer(completes_on) == 42);
}

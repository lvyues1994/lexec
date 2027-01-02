#pragma once

// co2's stop_token as a lexec stoppable token, so that lexec senders awaited in a co2
// coroutine, or run for one, see its stop requests. Needs co2, not exceptions.

#include <co2/stop_token.hpp>

#include <type_traits>

namespace lexec::coro {

template <class Fn>
struct stop_callback;

// co2's stop_token as a lexec stoppable token.
struct stop_token {
    template <class Fn>
    using callback_type = coro::stop_callback<Fn>;

    bool stop_requested() const noexcept { return token.stop_requested(); }
    bool stop_possible() const noexcept { return token.stop_possible(); }

    friend bool operator==(stop_token const &lhs, stop_token const &rhs) noexcept { return lhs.token == rhs.token; }
    friend bool operator!=(stop_token const &lhs, stop_token const &rhs) noexcept { return lhs.token != rhs.token; }

    ::co2::stop_token token;
};

template <class Fn>
struct stop_callback : private ::co2::stop_callback<Fn> {
    using callback_type = Fn;

    template <class Init, std::enable_if_t<std::is_constructible_v<Fn, Init>, int> = 0>
    explicit stop_callback(stop_token const &token_, Init &&init) noexcept(
        std::is_nothrow_constructible_v<::co2::stop_callback<Fn>, ::co2::stop_token const &, Init>)
        : ::co2::stop_callback<Fn>(token_.token, static_cast<Init &&>(init)) {}
};

} // namespace lexec::coro

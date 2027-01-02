#pragma once

// lexec::with_awaitable_senders ([exec.with.awaitable.senders]) for co2 promises: as the base
// of a coroutine promise type it makes senders awaitable in that coroutine, through
// lexec::as_awaitable. Needs co2; works with or without exceptions.
//
// A promise that also has co2's return_stopped() takes an awaited sender's stop there. One
// without it gets the draft's unhandled_stopped(): the stop goes to the continuation's
// promise, through its unhandled_stopped(), or terminates the program when that has none.

#include <lexec/coro/as_awaitable.hpp>
#include <lexec/detail/meta.hpp>

#include <co2/coroutine_handle.hpp>

#include <exception>
#include <type_traits>

namespace lexec {

template <class Promise>
struct with_awaitable_senders {
    static_assert(std::is_class_v<Promise>, "with_awaitable_senders requires a class type");

    template <class OtherPromise, std::enable_if_t<not std::is_void_v<OtherPromise>, int> = 0>
    void set_continuation(::co2::coroutine_handle<OtherPromise> const handle) noexcept {
        caller = handle;
        if constexpr (detail::is_detected_v<detail::unhandled_stopped_t, OtherPromise>) {
            stopped_handler = [](void *const address) noexcept -> ::co2::coroutine_handle<> {
                return ::co2::coroutine_handle<OtherPromise>::from_address(address).promise().unhandled_stopped();
            };
        } else {
            stopped_handler = &default_unhandled_stopped;
        }
    }

    ::co2::coroutine_handle<> continuation() const noexcept { return caller; }

    ::co2::coroutine_handle<> unhandled_stopped() noexcept { return stopped_handler(caller.address()); }

    template <class Value>
    auto await_transform(Value &&value) -> decltype(as_awaitable(static_cast<Value &&>(value), std::declval<Promise &>())) {
        return as_awaitable(static_cast<Value &&>(value), static_cast<Promise &>(*this));
    }

private:
    [[noreturn]] static ::co2::coroutine_handle<> default_unhandled_stopped(void *) noexcept { std::terminate(); }

    ::co2::coroutine_handle<> caller{};
    ::co2::coroutine_handle<> (*stopped_handler)(void *) noexcept = &default_unhandled_stopped;
};

} // namespace lexec

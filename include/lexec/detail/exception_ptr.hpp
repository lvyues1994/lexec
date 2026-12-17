#pragma once

#include <lexec/detail/config.hpp>

#if LEXEC_HAS_EXCEPTIONS
#include <exception>
#include <system_error>
#include <type_traits>

namespace lexec::detail {

// make_exception_ptr is noexcept, but constructing its by-value argument can throw.
template <class E>
std::exception_ptr as_exception_ptr(E &&error) noexcept {
    try {
        if constexpr (std::is_same_v<std::decay_t<E>, std::exception_ptr>) {
            return static_cast<E &&>(error);
        } else if constexpr (std::is_same_v<std::decay_t<E>, std::error_code>) {
            return std::make_exception_ptr(std::system_error{error});
        } else {
            return std::make_exception_ptr(static_cast<E &&>(error));
        }
    } catch (...) {
        return std::current_exception();
    }
}

} // namespace lexec::detail
#endif

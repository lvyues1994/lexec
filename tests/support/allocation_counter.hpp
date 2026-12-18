#pragma once

#include <cstddef>

namespace lexec_test {

// Number of global operator new calls so far in this process.
std::size_t allocation_count() noexcept;

// Fail only the next matching allocation on this thread, and only within this scope.
struct fail_next_allocation {
    explicit fail_next_allocation(std::size_t bytes) noexcept;
    fail_next_allocation(fail_next_allocation const &) = delete;
    fail_next_allocation &operator=(fail_next_allocation const &) = delete;
    ~fail_next_allocation();

private:
    std::size_t previous;
};

} // namespace lexec_test

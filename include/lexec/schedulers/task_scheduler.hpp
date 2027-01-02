#pragma once

#include <lexec/algorithms/bulk.hpp>
#include <lexec/algorithms/just.hpp>
#include <lexec/core/completion_signatures.hpp>
#include <lexec/core/completion_tags.hpp>
#include <lexec/core/env.hpp>
#include <lexec/core/queries.hpp>
#include <lexec/core/receiver.hpp>
#include <lexec/core/scheduler.hpp>
#include <lexec/core/sender.hpp>
#include <lexec/detail/config.hpp>
#include <lexec/detail/exception_ptr.hpp>
#include <lexec/detail/meta.hpp>
#include <lexec/execution_policy.hpp>
#include <lexec/schedulers/parallel_scheduler.hpp>
#include <lexec/stop_token.hpp>

#include <atomic>
#include <cstddef>
#include <exception>
#include <memory>
#include <new>
#include <optional>
#include <type_traits>
#include <utility>

namespace lexec {

class task_scheduler;

namespace detail {

// A type's identity without RTTI: the address of its tag. Writable, so that a linker
// folding identical constants (MSVC's /OPT:ICF) cannot give two types one tag.
template <class T>
inline char type_tag = 0;

// What a task_scheduler holds: a backend that runs work on the scheduler it erases, and
// through which the task_scheduler copies, compares and releases that scheduler.
struct task_backend : parallel_scheduler_replacement::parallel_scheduler_backend {
    // The backend of a copy: one built in the copy's buffer, or this one, shared.
    virtual task_backend *copy_into(void *buffer) const noexcept = 0;
    // Ends one task_scheduler's hold on this backend.
    virtual void release() noexcept = 0;
    virtual void const *scheduler_type() const noexcept = 0;
    virtual void const *scheduler() const noexcept = 0;
    // Whether the scheduler equals *other, a scheduler of the same type.
    virtual bool equals(void const *other) const noexcept = 0;
    virtual forward_progress_guarantee forward_progress() const noexcept = 0;
};

// The environment of the operations a backend starts: the stop token of the operation it
// starts them for, when that is an inplace_stop_token (cplusplus/sender-receiver#403).
struct task_backend_env {
    inplace_stop_token query(get_stop_token_t) const noexcept {
        return proxy->template try_query<inplace_stop_token>(get_stop_token).value_or(inplace_stop_token{});
    }

    parallel_scheduler_replacement::receiver_proxy const *proxy;
};

// WRAP-RCVR: destroys the operation it is connected into and releases its storage, then
// completes the backend's proxy (cplusplus/sender-receiver#392).
template <class Proxy>
struct task_backend_receiver {
    using receiver_concept = receiver_t;

    void set_value() && noexcept {
        auto *const target = proxy;
        destroy(op);
        target->set_value();
    }

    template <class E>
    void set_error([[maybe_unused]] E &&error) && noexcept {
#if LEXEC_HAS_EXCEPTIONS
        auto *const target = proxy;
        // The error may live in the operation.
        auto eptr = as_exception_ptr(static_cast<E &&>(error));
        destroy(op);
        target->set_error(static_cast<std::exception_ptr &&>(eptr));
#else
        std::terminate();
#endif
    }

    void set_stopped() && noexcept {
        auto *const target = proxy;
        destroy(op);
        target->set_stopped();
    }

    task_backend_env get_env() const noexcept { return {proxy}; }

    Proxy *proxy;
    void *op;
    void (*destroy)(void *) noexcept;
};

// An operation that does not fit in the storage a backend is given, allocated with the
// allocator it needs to be released.
template <class Op, class Alloc>
struct task_op_block {
    template <class Connect>
    task_op_block(Alloc const &alloc_, Connect &&connect) : alloc(alloc_), op(static_cast<Connect &&>(connect)()) {}

    LEXEC_NO_UNIQUE_ADDRESS Alloc alloc;
    Op op;
};

// just-sndr-like: completes at once with no values, reporting the completion scheduler
// Sch reports, so that bulk work after it is customized in Sch's domain.
template <class Sch>
struct completes_on_sender {
    using sender_concept = sender_t;
    using completion_signatures = lexec::completion_signatures<set_value_t()>;

    struct attrs {
        template <class... Env>
        auto query(get_completion_scheduler_t<set_value_t> query_tag, Env const &...env) const noexcept
            -> decltype(query_tag(std::declval<Sch const &>(), env...)) {
            return query_tag(*sch, env...);
        }

        Sch const *sch;
    };

    template <class Rcvr>
    auto connect(Rcvr rcvr) const noexcept(noexcept(lexec::connect(lexec::just(), std::declval<Rcvr>()))) {
        return lexec::connect(lexec::just(), static_cast<Rcvr &&>(rcvr));
    }

    attrs get_env() const noexcept { return {&sch}; }

    Sch sch;
};

struct execute_chunks {
    void operator()(std::size_t const begin, std::size_t const end) const noexcept { proxy->execute(begin, end); }

    parallel_scheduler_replacement::bulk_item_receiver_proxy *proxy;
};

struct execute_indices {
    void operator()(std::size_t const i) const noexcept { proxy->execute(i, i + 1); }

    parallel_scheduler_replacement::bulk_item_receiver_proxy *proxy;
};

// backend-for: runs work on Sch, which schedules infallibly. Bulk work runs through Sch's
// own bulk_chunked and bulk_unchunked, which choose the chunks.
template <class Sch, class Alloc>
struct task_backend_for : task_backend {
    task_backend_for(Sch sch_, Alloc const &alloc_) noexcept(std::is_nothrow_move_constructible_v<Sch>)
        : sched(static_cast<Sch &&>(sch_)), alloc(alloc_) {}

    void schedule(parallel_scheduler_replacement::receiver_proxy &r, span<std::byte> const s) noexcept override {
        start_in(s, r, [this] { return lexec::schedule(std::as_const(sched)); });
    }

    void schedule_bulk_chunked(std::size_t const shape, parallel_scheduler_replacement::bulk_item_receiver_proxy &r,
                               span<std::byte> const s) noexcept override {
        start_in(s, r, [this, shape, &r] {
            return lexec::bulk_chunked(completes_on_sender<Sch>{sched}, lexec::par, shape, execute_chunks{&r});
        });
    }

    void schedule_bulk_unchunked(std::size_t const shape, parallel_scheduler_replacement::bulk_item_receiver_proxy &r,
                                 span<std::byte> const s) noexcept override {
        start_in(s, r, [this, shape, &r] {
            return lexec::bulk_unchunked(completes_on_sender<Sch>{sched}, lexec::par, shape, execute_indices{&r});
        });
    }

    void const *scheduler_type() const noexcept override { return &type_tag<Sch>; }
    void const *scheduler() const noexcept override { return std::addressof(sched); }
    bool equals(void const *const other) const noexcept override { return sched == *static_cast<Sch const *>(other); }

    forward_progress_guarantee forward_progress() const noexcept override {
        return get_forward_progress_guarantee(sched);
    }

protected:
    Sch sched;
    // Allocates what does not fit in place; this member does not come first, for MSVC.
    LEXEC_NO_UNIQUE_ADDRESS Alloc alloc;

private:
    template <class Op>
    static void destroy_in_place(void *const op) noexcept {
        static_cast<Op *>(op)->~Op();
    }

    template <class Op>
    static void destroy_allocated(void *const op) noexcept {
        using block = task_op_block<Op, Alloc>;
        using block_allocator = typename std::allocator_traits<Alloc>::template rebind_alloc<block>;
        auto *const held = static_cast<block *>(op);
        auto owner = block_allocator{held->alloc};
        held->~block();
        std::allocator_traits<block_allocator>::deallocate(owner, held, 1);
    }

    // Connects the sender make_sender returns in s when it fits, or else in storage from the
    // allocator, and starts it. A failure to do so is the operation's error.
    template <class Proxy, class MakeSender>
    void start_in(span<std::byte> const s, Proxy &r, MakeSender const make_sender) const noexcept {
        using receiver = task_backend_receiver<Proxy>;
        using op_type = connect_result_t<decltype(make_sender()), receiver>;
        void *place = s.data();
        auto space = s.size();
        if (std::align(alignof(op_type), sizeof(op_type), place, space) != nullptr) {
            guarded(r, [&] {
                auto *const op = ::new (place) op_type(
                    lexec::connect(make_sender(), receiver{&r, place, &destroy_in_place<op_type>}));
                lexec::start(*op);
            });
        } else {
            guarded(r, [&] { start_allocated<op_type>(r, make_sender); });
        }
    }

    template <class Op, class Proxy, class MakeSender>
    void start_allocated(Proxy &r, MakeSender const &make_sender) const {
        using block = task_op_block<Op, Alloc>;
        using block_allocator = typename std::allocator_traits<Alloc>::template rebind_alloc<block>;
        using receiver = task_backend_receiver<Proxy>;
        auto owner = block_allocator{alloc};
        auto *const held = std::allocator_traits<block_allocator>::allocate(owner, 1);
        auto const connect_in_block = [&] {
            return lexec::connect(make_sender(), receiver{&r, held, &destroy_allocated<Op>});
        };
#if LEXEC_HAS_EXCEPTIONS
        try {
            ::new (static_cast<void *>(held)) block(alloc, connect_in_block);
        } catch (...) {
            std::allocator_traits<block_allocator>::deallocate(owner, held, 1);
            throw;
        }
#else
        ::new (static_cast<void *>(held)) block(alloc, connect_in_block);
#endif
        lexec::start(held->op);
    }

    template <class Proxy, class Fn>
    static void guarded(Proxy &r, Fn const &fn) noexcept {
#if LEXEC_HAS_EXCEPTIONS
        try {
            fn();
        } catch (...) {
            r.set_error(std::current_exception());
        }
#else
        static_cast<void>(r);
        fn();
#endif
    }
};

// Held in the task_scheduler's own buffer, and copied with it.
template <class Sch, class Alloc>
struct inline_task_backend final : task_backend_for<Sch, Alloc> {
    using task_backend_for<Sch, Alloc>::task_backend_for;

    task_backend *copy_into(void *const buffer) const noexcept override { return ::new (buffer) inline_task_backend(*this); }
    void release() noexcept override { this->~inline_task_backend(); }
};

// Allocated once, when the scheduler does not fit in the buffer or may throw when copied,
// and shared by the copies of the task_scheduler.
template <class Sch, class Alloc>
struct shared_task_backend final : task_backend_for<Sch, Alloc> {
    using self_allocator = typename std::allocator_traits<Alloc>::template rebind_alloc<shared_task_backend>;

    using task_backend_for<Sch, Alloc>::task_backend_for;

    task_backend *copy_into(void *) const noexcept override {
        owners.fetch_add(1, std::memory_order_relaxed);
        return const_cast<shared_task_backend *>(this);
    }

    void release() noexcept override {
        if (owners.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            auto owner = self_allocator{this->alloc};
            this->~shared_task_backend();
            std::allocator_traits<self_allocator>::deallocate(owner, this, 1);
        }
    }

    mutable std::atomic<std::size_t> owners{1};
};

// Enough for a backend holding a scheduler of up to two pointers, as lexec's are.
inline constexpr std::size_t task_scheduler_buffer_size = 3 * sizeof(void *);

// Enough for the schedule operation of lexec's schedulers, which therefore never allocate.
inline constexpr std::size_t task_operation_storage_size = 64;

template <class Backend>
inline constexpr bool fits_task_scheduler_buffer_v =
    sizeof(Backend) <= task_scheduler_buffer_size and alignof(Backend) <= alignof(void *) and
    std::is_nothrow_copy_constructible_v<Backend>;

struct task_scheduler_access {
    static task_backend &backend(task_scheduler const &sch) noexcept;
};

template <>
struct backend_scheduler_traits<task_scheduler> {
    static parallel_scheduler_replacement::parallel_scheduler_backend &backend(task_scheduler const &sch) noexcept {
        return task_scheduler_access::backend(sch);
    }

    template <class... Env>
    using schedule_completions = infallible_schedule_completions_t<Env...>;

    using storage = backend_storage<task_operation_storage_size>;
};

} // namespace detail

// Erases the type of a scheduler that schedules infallibly ([exec.task.scheduler]); a task
// starts on one by default. A scheduler held in a backend of up to three pointers is held
// in place; a larger one is allocated once with the allocator, and shared by the copies.
class task_scheduler {
public:
    using scheduler_concept = scheduler_t;

    template <class Sch, class Alloc = std::allocator<void>,
              std::enable_if_t<not std::is_same_v<detail::remove_cvref_t<Sch>, task_scheduler>, int> = 0,
              std::enable_if_t<is_scheduler_v<Sch>, int> = 0>
    explicit task_scheduler(Sch &&sch, Alloc alloc = {}) : backend(make_backend(buffer, static_cast<Sch &&>(sch), alloc)) {}

    task_scheduler(task_scheduler const &other) noexcept : backend(other.backend->copy_into(buffer)) {}

    task_scheduler &operator=(task_scheduler const &other) noexcept {
        if (this != &other) {
            backend->release();
            backend = other.backend->copy_into(buffer);
        }
        return *this;
    }

    ~task_scheduler() { backend->release(); }

    detail::backend_sender<task_scheduler> schedule() const noexcept { return {*this}; }

    forward_progress_guarantee query(get_forward_progress_guarantee_t) const noexcept {
        return backend->forward_progress();
    }

    template <class... Env>
    constexpr detail::backend_scheduler_domain<task_scheduler> query(get_completion_domain_t<set_value_t>,
                                                                      Env const &...) const noexcept {
        return {};
    }

    friend bool operator==(task_scheduler const &lhs, task_scheduler const &rhs) noexcept {
        return lhs.backend->scheduler_type() == rhs.backend->scheduler_type() and
               lhs.backend->equals(rhs.backend->scheduler());
    }
    friend bool operator!=(task_scheduler const &lhs, task_scheduler const &rhs) noexcept { return not(lhs == rhs); }

    // Equal to the scheduler it holds, when that has the same type. ADL also finds these for
    // schedulers that merely have a task_scheduler among their template arguments, whose
    // own comparison is_scheduler_v asks about: the first condition keeps that from
    // recursing.
    template <class Self, class Sch, std::enable_if_t<std::is_same_v<Self, task_scheduler>, int> = 0,
              std::enable_if_t<not std::is_same_v<Sch, task_scheduler>, int> = 0,
              std::enable_if_t<is_scheduler_v<Sch>, int> = 0>
    friend bool operator==(Self const &lhs, Sch const &rhs) noexcept {
        return lhs.backend->scheduler_type() == &detail::type_tag<Sch> and lhs.backend->equals(std::addressof(rhs));
    }
    template <class Sch, class Self, std::enable_if_t<std::is_same_v<Self, task_scheduler>, int> = 0,
              std::enable_if_t<not std::is_same_v<Sch, task_scheduler>, int> = 0,
              std::enable_if_t<is_scheduler_v<Sch>, int> = 0>
    friend bool operator==(Sch const &lhs, Self const &rhs) noexcept {
        return rhs == lhs;
    }
    template <class Self, class Sch, std::enable_if_t<std::is_same_v<Self, task_scheduler>, int> = 0,
              std::enable_if_t<not std::is_same_v<Sch, task_scheduler>, int> = 0,
              std::enable_if_t<is_scheduler_v<Sch>, int> = 0>
    friend bool operator!=(Self const &lhs, Sch const &rhs) noexcept {
        return not(lhs == rhs);
    }
    template <class Sch, class Self, std::enable_if_t<std::is_same_v<Self, task_scheduler>, int> = 0,
              std::enable_if_t<not std::is_same_v<Sch, task_scheduler>, int> = 0,
              std::enable_if_t<is_scheduler_v<Sch>, int> = 0>
    friend bool operator!=(Sch const &lhs, Self const &rhs) noexcept {
        return not(rhs == lhs);
    }

private:
    friend struct detail::task_scheduler_access;

    template <class Sch, class Alloc>
    static detail::task_backend *make_backend(void *const place, Sch &&sch, Alloc const &alloc) {
        using scheduler = detail::remove_cvref_t<Sch>;
        static_assert(detail::is_infallible_scheduler_v<scheduler, env<>>,
                      "task_scheduler requires a scheduler whose schedule operation completes with nothing but "
                      "set_value_t() when no stop can be requested (infallible-scheduler<env<>>)");
        using byte_allocator = typename std::allocator_traits<Alloc>::template rebind_alloc<std::byte>;
        using held_inline = detail::inline_task_backend<scheduler, byte_allocator>;
        if constexpr (detail::fits_task_scheduler_buffer_v<held_inline>) {
            return ::new (place) held_inline(static_cast<Sch &&>(sch), byte_allocator{alloc});
        } else {
            using shared = detail::shared_task_backend<scheduler, byte_allocator>;
            using shared_allocator = typename shared::self_allocator;
            auto owner = shared_allocator{alloc};
            auto *const held = std::allocator_traits<shared_allocator>::allocate(owner, 1);
#if LEXEC_HAS_EXCEPTIONS
            try {
                return ::new (static_cast<void *>(held)) shared(static_cast<Sch &&>(sch), byte_allocator{alloc});
            } catch (...) {
                std::allocator_traits<shared_allocator>::deallocate(owner, held, 1);
                throw;
            }
#else
            return ::new (static_cast<void *>(held)) shared(static_cast<Sch &&>(sch), byte_allocator{alloc});
#endif
        }
    }

    // Declared first: the backend may be built in it.
    alignas(void *) std::byte buffer[detail::task_scheduler_buffer_size];
    detail::task_backend *backend;
};

namespace detail {

inline task_backend &task_scheduler_access::backend(task_scheduler const &sch) noexcept { return *sch.backend; }

} // namespace detail

} // namespace lexec

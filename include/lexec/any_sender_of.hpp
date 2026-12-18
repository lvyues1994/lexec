#pragma once

#include <lexec/core/completion_signatures.hpp>
#include <lexec/core/completion_tags.hpp>
#include <lexec/core/env.hpp>
#include <lexec/core/operation_state.hpp>
#include <lexec/core/queries.hpp>
#include <lexec/core/receiver.hpp>
#include <lexec/core/scheduler.hpp>
#include <lexec/core/sender.hpp>
#include <lexec/detail/config.hpp>
#include <lexec/detail/meta.hpp>
#include <lexec/stop_token.hpp>

#include <cstddef>
#include <exception>
#include <limits>
#include <memory>
#include <new>
#include <type_traits>
#include <utility>

// Type-erased senders, receivers, and schedulers, after stdexec's exec::any_sender:
//
//   using int_sender = lexec::any_sender_of<lexec::set_value_t(int), lexec::set_stopped_t()>;
//   int_sender s = lexec::just(1);                        // any sender with those completions
//
//   using env_receiver = lexec::any_receiver<lexec::completion_signatures<lexec::set_value_t(int)>,
//                                            lexec::queries<int(answer_t) noexcept>>;
//   lexec::any_sender<env_receiver> t = lexec::read_env(answer);
//
//   lexec::any_scheduler<lexec::any_sender_of<lexec::set_value_t(), lexec::set_stopped_t()>> sch
//       = pool.get_scheduler();
//
// The erased sender sees an environment with the listed queries and get_stop_token, which
// is an inplace_stop_token. A small sender is stored inline. Connecting allocates the erased
// operation with the receiver's allocator, if present, even when it isn't a listed query.

namespace lexec {

// The queries a type-erased environment or scheduler answers, as signatures R(Query) noexcept.
template <class... Sigs>
struct queries {};

namespace detail {

template <class Sig>
struct query_signature {
    static_assert(dependent_false<Sig>, "lexec: a type-erased query must be spelled R(Query) noexcept");
};

template <class Query, class Arg>
using nothrow_query_call_t = std::enable_if_t<noexcept(Query{}(std::declval<Arg>()))>;

template <class R, class Query>
struct query_signature<R(Query) noexcept> {
    using result = R;
    using query = Query;

    // Env is the original expression type, before the vtable binds its const view.
    template <class Env>
    static constexpr bool accepts() noexcept {
        using arg = std::add_lvalue_reference_t<std::remove_reference_t<Env> const>;
        if constexpr (std::is_rvalue_reference_v<R> or
                      (std::is_lvalue_reference_v<R> and not std::is_lvalue_reference_v<Env>)) {
            return false;
        } else if constexpr (not is_detected_v<nothrow_query_call_t, Query, arg>) {
            return false;
        } else if constexpr (std::is_same_v<Query, get_forward_progress_guarantee_t>) {
            // The public CPO returns this enum from a noexcept function. Do not
            // allow a proxy that needs a second, potentially throwing conversion.
            return std::is_same_v<std::remove_cv_t<R>, forward_progress_guarantee>;
        } else if constexpr (std::is_lvalue_reference_v<R>) {
            // Converting pointers admits qualification and base adjustments, but
            // not conversions that would bind a reference to a temporary.
            using actual = call_result_t<Query, arg>;
            return std::is_lvalue_reference_v<actual> and
                   std::is_convertible_v<std::remove_reference_t<actual> *, std::remove_reference_t<R> *>;
        } else if constexpr (std::is_void_v<R>) {
            // Unlike INVOKE<void>, a void return statement cannot discard a value.
            return std::is_void_v<call_result_t<Query, arg>>;
        } else {
            // Include the implicit conversion performed by the return statement.
            return std::is_nothrow_invocable_r_v<R, Query, arg>;
        }
    }
};

// Let conjunction stop before instantiating a later query on an unsuitable source.
template <class Target, class Sig>
struct safe_erased_query : std::bool_constant<query_signature<Sig>::template accepts<Target>()> {};

template <class Source, class Queries>
inline constexpr bool has_nothrow_queries_with_stable_refs_v = false;

template <class Source, class... Sigs>
inline constexpr bool has_nothrow_queries_with_stable_refs_v<Source, queries<Sigs...>> =
    std::conjunction_v<safe_erased_query<env_of_t<Source const &>, Sigs>...>;

template <class Query, class... Sigs>
struct find_query_signature {};

template <class Query, class Sig, class... Sigs>
struct find_query_signature<Query, Sig, Sigs...>
    : std::conditional_t<std::is_same_v<typename query_signature<Sig>::query, Query>, type_identity<Sig>,
                         find_query_signature<Query, Sigs...>> {};

// ---- the erased receiver ----

template <class Sig>
struct completion_entry;

template <class Tag, class... Args>
struct completion_entry<Tag(Args...)> {
    void (*fn)(void *, Args &&...) noexcept;

    template <class Target>
    static void call(void *const target, Args &&...args) noexcept {
        static_cast<Target *>(target)->template complete<Tag>(static_cast<Args &&>(args)...);
    }
};

template <class Sig>
struct query_entry {
    typename query_signature<Sig>::result (*fn)(void const *) noexcept;

    template <class Target>
    static typename query_signature<Sig>::result call(void const *const target) noexcept {
        using query = typename query_signature<Sig>::query;
        auto const &source = *static_cast<Target const *>(target);
        static_assert(query_signature<Sig>::template accepts<decltype(source.template environment<query>())>(),
                      "lexec: an erased query and its result conversion must be noexcept; references must "
                      "bind directly to an lvalue from an lvalue environment");
        auto const &env = source.template environment<query>();
        return query{}(env);
    }
};

template <class Sigs, class Queries>
struct receiver_vtable;

template <class... Sigs, class... Qs>
struct receiver_vtable<completion_signatures<Sigs...>, queries<Qs...>> : completion_entry<Sigs>..., query_entry<Qs>... {
    inplace_stop_token (*stop_token)(void const *) noexcept;

    template <class Target>
    static inplace_stop_token stop_token_of(void const *const target) noexcept {
        return static_cast<Target const *>(target)->stop_token();
    }
};

template <class Sigs, class Queries, class Target>
inline constexpr receiver_vtable<Sigs, Queries> receiver_vtable_for{};

template <class... Sigs, class... Qs, class Target>
inline constexpr receiver_vtable<completion_signatures<Sigs...>, queries<Qs...>>
    receiver_vtable_for<completion_signatures<Sigs...>, queries<Qs...>, Target>{
        {&completion_entry<Sigs>::template call<Target>}..., {&query_entry<Qs>::template call<Target>}...,
        &receiver_vtable<completion_signatures<Sigs...>, queries<Qs...>>::template stop_token_of<Target>};

template <class Sigs, class Queries>
struct erased_env;

template <class Sigs, class... Qs>
struct erased_env<Sigs, queries<Qs...>> {
    template <class Query, class Sig = typename find_query_signature<Query, Qs...>::type>
    typename query_signature<Sig>::result query(Query) const noexcept {
        return static_cast<query_entry<Sig> const &>(*vtable).fn(target);
    }

    inplace_stop_token query(get_stop_token_t) const noexcept { return vtable->stop_token(target); }

    receiver_vtable<Sigs, queries<Qs...>> const *vtable;
    void const *target;
};

// A non-owning receiver for the erased operation: a vtable and the operation it completes.
template <class Sigs, class Queries>
struct receiver_ref;

template <class... Sigs, class Queries>
struct receiver_ref<completion_signatures<Sigs...>, Queries> {
    using receiver_concept = receiver_t;
    using vtable_type = receiver_vtable<completion_signatures<Sigs...>, Queries>;

    template <class... Vs, std::enable_if_t<is_one_of_v<set_value_t(Vs...), Sigs...>, int> = 0>
    void set_value(Vs &&...vs) && noexcept {
        static_cast<completion_entry<set_value_t(Vs...)> const &>(*vtable).fn(target, static_cast<Vs &&>(vs)...);
    }

    template <class E, std::enable_if_t<is_one_of_v<set_error_t(E), Sigs...>, int> = 0>
    void set_error(E &&e) && noexcept {
        static_cast<completion_entry<set_error_t(E)> const &>(*vtable).fn(target, static_cast<E &&>(e));
    }

    template <class Sig = set_stopped_t(), std::enable_if_t<is_one_of_v<Sig, Sigs...>, int> = 0>
    void set_stopped() && noexcept {
        static_cast<completion_entry<set_stopped_t()> const &>(*vtable).fn(target);
    }

    erased_env<completion_signatures<Sigs...>, Queries> get_env() const noexcept { return {vtable, target}; }

    vtable_type const *vtable;
    void *target;
};

// A nested erased sender can accept the signatures but reject this receiver's
// by-value environment. Check the actual connection too.
template <class Sndr, class Sigs, class Queries>
inline constexpr bool erasable_sender_v = is_sender_to_v<Sndr, receiver_ref<Sigs, Queries>>;

// ---- the erased operation ----

struct operation_vtable {
    std::size_t size;
    std::size_t alignment;
    void (*start)(void *) noexcept;
    void (*destroy)(void *) noexcept;

    std::size_t padded_size(std::size_t const limit) const {
        if (size > limit or alignment - 1 > limit - size) {
#if LEXEC_HAS_EXCEPTIONS
            throw std::bad_array_new_length{};
#else
            std::terminate();
#endif
        }
        return size + (alignment - 1);
    }

    void *aligned_address(void *ptr, std::size_t space) const noexcept {
        return std::align(alignment, size, ptr, space);
    }
};

// Own only the allocation. If connect throws, this member releases the block
// without trying to destroy an operation that was never constructed.
template <class Rcvr, bool = is_callable_v<get_allocator_t, env_of_t<Rcvr>>>
struct operation_storage {
    using allocator = remove_cvref_t<call_result_t<get_allocator_t, env_of_t<Rcvr>>>;
    using traits = typename std::allocator_traits<allocator>::template rebind_traits<std::byte>;
    using size_type = typename traits::size_type;

    operation_storage(operation_vtable const &table_, Rcvr const &rcvr)
        : table(table_), env(lexec::get_env(rcvr)), alloc(lexec::get_allocator(env)),
          count(static_cast<size_type>(table.padded_size(traits::max_size(alloc)))),
          block(traits::allocate(alloc, count)), data(table.aligned_address(address(block), count)) {}

    operation_storage(operation_storage &&) = delete;
    ~operation_storage() { traits::deallocate(alloc, block, count); }

    operation_vtable const &table;
    // An allocator can refer to a resource owned by the environment itself.
    stored_env_t<env_of_t<Rcvr>> env;
    typename traits::allocator_type alloc;
    size_type const count;
    typename traits::pointer const block;
    void *const data;

private:
    // C++17 has no std::to_address. Do not dereference uninitialized storage.
    template <class Ptr>
    static std::byte *address(Ptr const &p) noexcept {
        if constexpr (std::is_pointer_v<Ptr>) {
            return p;
        } else {
            return address(p.operator->());
        }
    }

};

// With aligned new, the default path only needs the table and object address.
template <class Rcvr>
struct operation_storage<Rcvr, false> {
    operation_storage(operation_storage &&) = delete;
    operation_vtable const &table;

#if defined(__cpp_aligned_new)
    operation_storage(operation_vtable const &table_, Rcvr const &)
        : table(table_), data(over_aligned() ? ::operator new(table.size, std::align_val_t{table.alignment})
                                            : ::operator new(table.size)) {}

    ~operation_storage() {
        if (over_aligned()) {
            ::operator delete(data, std::align_val_t{table.alignment});
        } else {
            ::operator delete(data);
        }
    }

    void *const data;

private:
    bool over_aligned() const noexcept { return table.alignment > __STDCPP_DEFAULT_NEW_ALIGNMENT__; }
#else
    operation_storage(operation_vtable const &table_, Rcvr const &)
        : table(table_), bytes(table.padded_size((std::numeric_limits<std::size_t>::max)())),
          block(::operator new(bytes)), data(table.aligned_address(block, bytes)) {}

    ~operation_storage() { ::operator delete(block); }

    std::size_t const bytes;
    void *const block;
    void *const data;
#endif
};

// The receiver's stop token as an inplace_stop_token: itself, none, or one of a source
// that the receiver's token requests stop on.
template <class Token, bool = std::is_same_v<Token, inplace_stop_token> or is_unstoppable_token_v<Token>>
struct stop_adapter {
    template <class Env>
    static inplace_stop_token token(Env const &env) noexcept {
        if constexpr (std::is_same_v<Token, inplace_stop_token>) {
            return lexec::get_stop_token(env);
        } else {
            static_cast<void>(env);
            return {};
        }
    }

    void attach(Token const &) noexcept {}
    void detach() noexcept {}
    inplace_stop_token token() const noexcept { return {}; }
    static constexpr bool passes_through = true;
};

template <class Token>
struct stop_adapter<Token, false> {
    struct forward {
        void operator()() noexcept { source->request_stop(); }
        inplace_stop_source *source;
    };

    using callback = stop_callback_for_t<Token, forward>;

    stop_adapter() noexcept {}
    stop_adapter(stop_adapter &&) = delete;
    ~stop_adapter() { detach(); }

    void attach(Token const &token_) noexcept {
        ::new (static_cast<void *>(storage)) callback(token_, forward{&source});
        attached = true;
    }

    void detach() noexcept {
        if (attached) {
            attached = false;
            std::launder(reinterpret_cast<callback *>(storage))->~callback();
        }
    }

    inplace_stop_token token() const noexcept { return source.get_token(); }

    static constexpr bool passes_through = false;

    inplace_stop_source source;
    alignas(callback) unsigned char storage[sizeof(callback)];
    bool attached = false;
};

// ---- the erased sender ----

inline constexpr std::size_t inline_sender_size = 4 * sizeof(void *);

template <class T>
inline constexpr bool stored_inline_v = sizeof(T) <= inline_sender_size and alignof(T) <= alignof(std::max_align_t) and
                                        std::is_nothrow_move_constructible_v<T>;

// Holds one object of an erased type, inline when small and cheaply movable, else on the
// heap.
struct erased_storage {
    template <class T>
    static T *get(erased_storage &storage) noexcept {
        if constexpr (stored_inline_v<T>) {
            return std::launder(reinterpret_cast<T *>(storage.buffer));
        } else {
            return *std::launder(reinterpret_cast<T **>(storage.buffer));
        }
    }

    template <class T>
    static T const *get(erased_storage const &storage) noexcept {
        if constexpr (stored_inline_v<T>) {
            return std::launder(reinterpret_cast<T const *>(storage.buffer));
        } else {
            return *std::launder(reinterpret_cast<T *const *>(storage.buffer));
        }
    }

    template <class T, class... Args>
    static void construct(erased_storage &storage, Args &&...args) noexcept(
        stored_inline_v<T> and std::is_nothrow_constructible_v<T, Args...>) {
        if constexpr (stored_inline_v<T>) {
            ::new (static_cast<void *>(storage.buffer)) T(static_cast<Args &&>(args)...);
        } else {
            ::new (static_cast<void *>(storage.buffer)) T *(new T(static_cast<Args &&>(args)...));
        }
    }

    template <class T>
    static void move(erased_storage &to, erased_storage &from) noexcept {
        if constexpr (stored_inline_v<T>) {
            ::new (static_cast<void *>(to.buffer)) T(static_cast<T &&>(*get<T>(from)));
            get<T>(from)->~T();
        } else {
            ::new (static_cast<void *>(to.buffer)) T *(get<T>(from));
        }
    }

    template <class T>
    static void destroy(erased_storage &storage) noexcept {
        if constexpr (stored_inline_v<T>) {
            get<T>(storage)->~T();
        } else {
            delete get<T>(storage);
        }
    }

    alignas(std::max_align_t) unsigned char buffer[inline_sender_size];
};

template <class Sigs, class Queries, class SenderQueries>
struct sender_vtable;

template <class Sigs, class Queries, class... SQs>
struct sender_vtable<Sigs, Queries, queries<SQs...>> : query_entry<SQs>... {
    void (*move)(erased_storage &, erased_storage &) noexcept;
    void (*destroy)(erased_storage &) noexcept;
    void (*connect)(erased_storage &, receiver_ref<Sigs, Queries>, void *);
    operation_vtable operation;
};

// Answers the sender's own queries through the erased sender's vtable.
template <class Sndr>
struct sender_attrs_target {
    template <class>
    decltype(auto) environment() const noexcept { return lexec::get_env(*sndr); }

    Sndr const *sndr;
};

template <class Sigs, class Queries, class SenderQueries, class Sndr>
struct sender_vtable_for;

template <class Sigs, class Queries, class... SQs, class Sndr>
struct sender_vtable_for<Sigs, Queries, queries<SQs...>, Sndr> {
    using ref = receiver_ref<Sigs, Queries>;
    using operation = connect_result_t<Sndr, ref>;

    template <class Sig>
    static typename query_signature<Sig>::result query(void const *const storage) noexcept {
        auto const target = sender_attrs_target<Sndr>{erased_storage::get<Sndr>(*static_cast<erased_storage const *>(storage))};
        return query_entry<Sig>::template call<sender_attrs_target<Sndr>>(&target);
    }

    static void connect(erased_storage &storage, ref rcvr, void *const data) {
        ::new (data) operation(lexec::connect(static_cast<Sndr &&>(*erased_storage::get<Sndr>(storage)),
                                             static_cast<ref &&>(rcvr)));
    }

    static operation *get(void *const data) noexcept { return std::launder(static_cast<operation *>(data)); }
    static void start(void *const data) noexcept { lexec::start(*get(data)); }
    static void destroy(void *const data) noexcept { std::destroy_at(get(data)); }

    static constexpr sender_vtable<Sigs, Queries, queries<SQs...>> value{
        {&query<SQs>}..., &erased_storage::move<Sndr>, &erased_storage::destroy<Sndr>, &connect,
        {sizeof(operation), alignof(operation), &start, &destroy}};
};

template <class Sigs, class Queries, class Rcvr>
struct any_operation {
    using operation_state_concept = operation_state_t;
    using token_type = stop_token_of_t<env_of_t<Rcvr>>;
    using ref = receiver_ref<Sigs, Queries>;

    template <class Vtable>
    any_operation(Vtable const *const sender, erased_storage &storage, Rcvr &&rcvr_)
        : rcvr(static_cast<Rcvr &&>(rcvr_)), inner(sender->operation, rcvr) {
        sender->connect(storage, ref{&receiver_vtable_for<Sigs, Queries, any_operation>, this}, inner.data);
    }

    any_operation(any_operation &&) = delete;
    ~any_operation() { inner.table.destroy(inner.data); }

    void start() & noexcept {
        if constexpr (not stop_adapter<token_type>::passes_through) {
            stop.attach(lexec::get_stop_token(lexec::get_env(rcvr)));
        }
        inner.table.start(inner.data);
    }

    template <class Tag, class... Args>
    void complete(Args &&...args) noexcept {
        stop.detach();
        Tag{}(static_cast<Rcvr &&>(rcvr), static_cast<Args &&>(args)...);
    }

    template <class Query>
    decltype(auto) environment() const noexcept {
        if constexpr (std::is_same_v<Query, get_allocator_t>) {
            // Nested erasure must allocate from a resource that outlives its operation.
            return (inner.env);
        } else {
            return lexec::get_env(rcvr);
        }
    }

    inplace_stop_token stop_token() const noexcept {
        if constexpr (stop_adapter<token_type>::passes_through) {
            return stop_adapter<token_type>::token(lexec::get_env(rcvr));
        } else {
            return stop.token();
        }
    }

    LEXEC_NO_UNIQUE_ADDRESS Rcvr rcvr;
    LEXEC_NO_UNIQUE_ADDRESS stop_adapter<token_type> stop;
    operation_storage<Rcvr> inner;
};

template <class Sigs, class Queries, class SenderQueries>
struct erased_attrs;

template <class Sigs, class Queries, class... SQs>
struct erased_attrs<Sigs, Queries, queries<SQs...>> {
    template <class Query, class Sig = typename find_query_signature<Query, SQs...>::type>
    typename query_signature<Sig>::result query(Query) const noexcept {
        return static_cast<query_entry<Sig> const &>(*vtable).fn(storage);
    }

    sender_vtable<Sigs, Queries, queries<SQs...>> const *vtable;
    erased_storage const *storage;
};

} // namespace detail

template <class Sigs, class Queries = queries<>>
struct any_receiver {
    using completion_signatures = Sigs;
    using queries_type = Queries;
};

template <class AnyReceiver, class SenderQueries = queries<>>
class any_sender {
    using sigs = typename AnyReceiver::completion_signatures;
    using receiver_queries = typename AnyReceiver::queries_type;
    using vtable = detail::sender_vtable<sigs, receiver_queries, SenderQueries>;

public:
    using sender_concept = sender_t;
    using completion_signatures = sigs;

    // Exclude self before instantiating any traits: computing erased completions
    // can ask the domain whether this same move construction is noexcept.
    template <class Sndr, class S = detail::remove_cvref_t<Sndr>,
              std::enable_if_t<not std::is_same_v<S, any_sender>, int> = 0,
              std::enable_if_t<is_sender_v<S>, int> = 0,
              std::enable_if_t<detail::erasable_sender_v<S, sigs, receiver_queries>, int> = 0,
              std::enable_if_t<detail::has_nothrow_queries_with_stable_refs_v<S, SenderQueries>, int> = 0>
    any_sender(Sndr &&sndr) : table(&detail::sender_vtable_for<sigs, receiver_queries, SenderQueries, S>::value) {
        detail::erased_storage::construct<S>(storage, static_cast<Sndr &&>(sndr));
    }

    any_sender(any_sender &&other) noexcept : table(std::exchange(other.table, nullptr)) {
        if (table != nullptr) {
            table->move(storage, other.storage);
        }
    }

    any_sender &operator=(any_sender &&other) noexcept {
        if (this != &other) {
            reset();
            table = std::exchange(other.table, nullptr);
            if (table != nullptr) {
                table->move(storage, other.storage);
            }
        }
        return *this;
    }

    ~any_sender() { reset(); }

    // Connecting consumes the sender. Match completions before probing receiver queries.
    template <class Rcvr, std::enable_if_t<is_receiver_of_v<Rcvr, sigs>, int> = 0,
              std::enable_if_t<detail::has_nothrow_queries_with_stable_refs_v<Rcvr, receiver_queries>, int> = 0>
    detail::any_operation<sigs, receiver_queries, Rcvr> connect(Rcvr rcvr) && {
        return {table, storage, static_cast<Rcvr &&>(rcvr)};
    }

    detail::erased_attrs<sigs, receiver_queries, SenderQueries> get_env() const noexcept { return {table, &storage}; }

private:
    void reset() noexcept {
        if (table != nullptr) {
            std::exchange(table, nullptr)->destroy(storage);
        }
    }

    vtable const *table;
    detail::erased_storage storage;
};

template <class... Sigs>
using any_sender_of = any_sender<any_receiver<completion_signatures<Sigs...>>>;

template <class AnySender, class SchedulerQueries = queries<>>
class any_scheduler;

namespace detail {

template <class AnySender, class... Qs>
struct scheduler_vtable : query_entry<Qs>... {
    void (*copy)(erased_storage &, erased_storage const &);
    void (*move)(erased_storage &, erased_storage &) noexcept;
    void (*destroy)(erased_storage &) noexcept;
    AnySender (*schedule)(erased_storage const &);
    bool (*equal)(erased_storage const &, erased_storage const &) noexcept;
};

template <class AnySender, class Sch, class... Qs>
struct scheduler_vtable_for {
    // Let the CPO handle fallback and recursion on the scheduler itself.
    template <class Sig>
    static typename query_signature<Sig>::result query(void const *const storage) noexcept {
        using tag = typename query_signature<Sig>::query;
        auto const &sch = *erased_storage::get<Sch>(*static_cast<erased_storage const *>(storage));
        return tag{}(sch);
    }

    static void copy(erased_storage &to, erased_storage const &from) {
        erased_storage::construct<Sch>(to, *erased_storage::get<Sch>(from));
    }

    static AnySender schedule(erased_storage const &storage) {
        return AnySender(lexec::schedule(*erased_storage::get<Sch>(storage)));
    }

    static bool equal(erased_storage const &lhs, erased_storage const &rhs) noexcept {
        return *erased_storage::get<Sch>(lhs) == *erased_storage::get<Sch>(rhs);
    }

    static constexpr scheduler_vtable<AnySender, Qs...> value{
        {&query<Qs>}..., &copy, &erased_storage::move<Sch>, &erased_storage::destroy<Sch>, &schedule, &equal};
};

template <class Scheduler>
struct schedule_attrs_of {
    Scheduler query(get_completion_scheduler_t<set_value_t>) const noexcept { return sch; }

    Scheduler sch;
};

// schedule() on an any_scheduler: the erased schedule sender, reporting the any_scheduler
// as where it completes.
template <class Scheduler, class AnySender>
struct any_schedule_sender {
    using sender_concept = sender_t;
    using completion_signatures = typename AnySender::completion_signatures;

    template <class Rcvr>
    auto connect(Rcvr rcvr) && -> decltype(std::declval<AnySender>().connect(std::declval<Rcvr>())) {
        return static_cast<AnySender &&>(sndr).connect(static_cast<Rcvr &&>(rcvr));
    }

    auto get_env() const noexcept { return env<schedule_attrs_of<Scheduler>, env_of_t<AnySender const &>>{{sch}, sndr.get_env()}; }

    Scheduler sch;
    AnySender sndr;
};

} // namespace detail

// A scheduler of any type whose schedule sender AnySender can hold. Two of them are
// equal if they hold schedulers of the same type that compare equal.
template <class AnySender, class... Qs>
class any_scheduler<AnySender, queries<Qs...>> {
    using vtable = detail::scheduler_vtable<AnySender, Qs...>;

public:
    using scheduler_concept = scheduler_t;

    template <class Sch, class S = detail::remove_cvref_t<Sch>,
              std::enable_if_t<not std::is_same_v<S, any_scheduler>, int> = 0,
              std::enable_if_t<is_scheduler_v<S>, int> = 0,
              std::enable_if_t<std::conjunction_v<detail::safe_erased_query<S const &, Qs>...>, int> = 0>
    any_scheduler(Sch &&sch) noexcept(
        noexcept(detail::erased_storage::construct<S>(std::declval<detail::erased_storage &>(), static_cast<Sch &&>(sch))))
        : table(&detail::scheduler_vtable_for<AnySender, S, Qs...>::value) {
        // The schedule sender may itself mention this scheduler. Only check it
        // once construction is selected, not when probing a conversion.
        static_assert(std::is_constructible_v<AnySender, schedule_result_t<S const &>>,
                      "lexec::any_scheduler: the schedule sender cannot be erased as AnySender");
        detail::erased_storage::construct<S>(storage, static_cast<Sch &&>(sch));
    }

    any_scheduler(any_scheduler const &other) : table(other.table) { table->copy(storage, other.storage); }

    any_scheduler(any_scheduler &&other) noexcept : table(std::exchange(other.table, nullptr)) {
        if (table != nullptr) {
            table->move(storage, other.storage);
        }
    }

    any_scheduler &operator=(any_scheduler other) noexcept {
        reset();
        table = std::exchange(other.table, nullptr);
        if (table != nullptr) {
            table->move(storage, other.storage);
        }
        return *this;
    }

    ~any_scheduler() { reset(); }

    template <class Query, class Sig = typename detail::find_query_signature<Query, Qs...>::type>
    typename detail::query_signature<Sig>::result query(Query) const noexcept {
        return static_cast<detail::query_entry<Sig> const &>(*table).fn(&storage);
    }

    detail::any_schedule_sender<any_scheduler, AnySender> schedule() const {
        return {*this, table->schedule(storage)};
    }

    friend bool operator==(any_scheduler const &lhs, any_scheduler const &rhs) noexcept {
        return lhs.table == rhs.table and lhs.table->equal(lhs.storage, rhs.storage);
    }
    friend bool operator!=(any_scheduler const &lhs, any_scheduler const &rhs) noexcept { return not(lhs == rhs); }

private:
    void reset() noexcept {
        if (table != nullptr) {
            std::exchange(table, nullptr)->destroy(storage);
        }
    }

    vtable const *table;
    detail::erased_storage storage;
};

} // namespace lexec

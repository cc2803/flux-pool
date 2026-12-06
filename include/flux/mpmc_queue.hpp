// flux-pool: header-only lock-free MPMC ring buffer and work-stealing thread pool.
//
// mpmc_queue.hpp - bounded multi-producer multi-consumer FIFO ring buffer.
//
// Algorithm
// ---------
// This is the bounded MPMC queue described by Dmitry Vyukov ("Bounded MPMC
// queue", 1024cores.net), hardened for C++20:
//
//   * A power-of-two array of slots. Each slot carries an atomic `sequence`
//     number in addition to its storage.
//   * Two monotonically increasing 64-bit (size_t) positions: `enqueue_pos_`
//     shared by producers and `dequeue_pos_` shared by consumers. A position
//     maps to slot `pos & mask_`; `pos / capacity` is the "lap".
//   * For position `pos` the slot's sequence encodes its state:
//         sequence == pos            -> empty, ready for the producer of `pos`
//         sequence == pos + 1        -> full, ready for the consumer of `pos`
//         sequence == pos + capacity -> emptied, ready for the next lap
//   * A producer claims `pos` with a CAS on `enqueue_pos_`, constructs the
//     element, then publishes it by storing `pos + 1` into the slot sequence
//     (release). A consumer claims with a CAS on `dequeue_pos_`, moves the
//     element out, then recycles the slot by storing `pos + capacity`
//     (release).
//
// Producers and consumers therefore only contend with their own kind on a
// single cache line each, and a producer/consumer pair only meets on the slot
// they hand over.
//
// ABA
// ---
// The classic ABA hazard - a CAS succeeding because a value changed A->B->A
// between the load and the CAS - cannot occur:
//
//   * The CAS targets are position *counters*, not pointers or slot indices.
//     They only ever increase, so for the CAS to succeed spuriously the
//     counter would have to wrap all the way around 2^64. At one operation
//     per nanosecond that takes ~584 years.
//   * A slot being reused on a later lap does not confuse a stalled thread:
//     the stalled thread compares the slot's sequence against *its* position,
//     and each lap yields a different sequence value. A stale producer sees
//     `sequence - pos != 0` and reloads instead of overwriting.
//   * Sequence comparisons use wrap-around signed differences, so the scheme
//     stays correct even across the (theoretical) 2^64 wrap; the test suite
//     verifies this by seeding positions just below SIZE_MAX.
//
// Progress guarantee
// ------------------
// No locks and no system calls are used, and a stalled thread never prevents
// operations on *other* slots. Strictly speaking the algorithm is not
// lock-free in the formal sense: a thread pre-empted between claiming a slot
// and publishing it delays the consumer of that single slot (try_pop() reports
// empty / try_push() reports full until it resumes). In exchange every
// operation is a single CAS plus two plain atomic accesses, which is why this
// design is the industry standard for bounded MPMC queues.
//
// Element requirements
// --------------------
// The commit step (constructing into a claimed slot, moving out of a claimed
// slot) must not throw, because a claimed slot cannot be un-claimed. Hence T
// must be nothrow move-constructible and nothrow destructible. Types with a
// throwing copy or converting constructor are still supported: the element is
// first built as a temporary *before* a slot is claimed (where an exception is
// harmless) and then moved in.
#pragma once

#include <atomic>
#include <bit>
#include <cstddef>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <type_traits>
#include <utility>

#include <flux/backoff.hpp>
#include <flux/config.hpp>

#if defined(_MSC_VER)
#pragma warning(push)
// C4324: structure was padded due to alignment specifier. Padding is the point.
#pragma warning(disable : 4324)
#endif

namespace flux {

namespace detail {
/// Test-only seam granting white-box access to queue internals (for example to
/// seed the position counters near SIZE_MAX). Declared here, defined only by
/// the test suite; production code never defines it.
struct mpmc_queue_access;
} // namespace detail

/// Requirements on elements stored in an `mpmc_queue`.
template <typename T>
concept mpmc_element = std::is_object_v<T> && !std::is_const_v<T> &&
                       std::is_nothrow_move_constructible_v<T> && std::is_nothrow_destructible_v<T>;

/// Bounded lock-free multi-producer multi-consumer FIFO queue.
///
/// * `try_*` operations never block; they return false/nullopt when the queue
///   is full/empty. They may fail spuriously while a concurrent operation on
///   the very slot they need is between its claim and its commit.
/// * `push`/`emplace`/`pop` busy-wait (spin, then yield) until they succeed.
///
/// The capacity is rounded up to a power of two (minimum 2).
template <mpmc_element T>
class mpmc_queue {
public:
    using value_type = T;
    using size_type = std::size_t;

    /// Largest capacity accepted. Keeping it well below 2^(N-1) guarantees the
    /// signed wrap-around difference between a sequence and a position can
    /// never overflow.
    static constexpr size_type max_capacity = size_type{1}
                                              << (std::numeric_limits<size_type>::digits - 2);

    /// Creates a queue able to hold at least `requested_capacity` elements.
    /// \throws std::invalid_argument if `requested_capacity` is zero.
    /// \throws std::length_error     if it exceeds `max_capacity`.
    /// \throws std::bad_alloc        if the slot array cannot be allocated.
    explicit mpmc_queue(size_type requested_capacity)
        : mask_(validated_capacity(requested_capacity) - 1)
        , slots_(std::make_unique<slot[]>(mask_ + 1)) {
        for (size_type i = 0; i <= mask_; ++i) {
            // relaxed: the constructor runs before the queue is shared; whatever
            // mechanism later shares the queue with other threads (thread
            // creation, a mutex, a release store) provides the happens-before.
            slots_[i].sequence.store(i, std::memory_order_relaxed);
        }
    }

    /// Destroys any elements still in the queue.
    /// Precondition: no other thread is accessing the queue.
    ~mpmc_queue() {
        if constexpr (!std::is_trivially_destructible_v<T>) {
            // relaxed: the caller guarantees exclusive access, so whatever
            // ended the other threads' use (join, mutex, ...) already ordered
            // all of their writes before this point.
            const size_type end = enqueue_pos_.load(std::memory_order_relaxed);
            for (size_type pos = dequeue_pos_.load(std::memory_order_relaxed); pos != end; ++pos) {
                slot& s = slots_[pos & mask_];
                if (s.sequence.load(std::memory_order_relaxed) == pos + 1) {
                    std::destroy_at(std::addressof(s.storage.value));
                }
            }
        }
    }

    mpmc_queue(const mpmc_queue&) = delete;
    mpmc_queue& operator=(const mpmc_queue&) = delete;
    mpmc_queue(mpmc_queue&&) = delete;
    mpmc_queue& operator=(mpmc_queue&&) = delete;

    // ---------------------------------------------------------------------
    // Producers
    // ---------------------------------------------------------------------

    /// Constructs an element in place if a slot is free.
    /// \returns false if the queue was full; `args` are then left untouched
    ///          when T is nothrow-constructible from them.
    /// \throws whatever T's constructor throws (only possible when that
    ///         constructor is not noexcept; the queue is unchanged then).
    template <typename... Args>
        requires std::is_constructible_v<T, Args&&...>
    [[nodiscard]] bool
    try_emplace(Args&&... args) noexcept(std::is_nothrow_constructible_v<T, Args&&...>) {
        if constexpr (std::is_nothrow_constructible_v<T, Args&&...>) {
            return enqueue(std::forward<Args>(args)...);
        } else {
            // Build the element before claiming a slot so an exception cannot
            // leave a claimed-but-never-published slot behind.
            T value(std::forward<Args>(args)...);
            return enqueue(std::move(value));
        }
    }

    /// Copies `value` into the queue if a slot is free.
    [[nodiscard]] bool try_push(const T& value) noexcept(std::is_nothrow_copy_constructible_v<T>)
        requires std::is_copy_constructible_v<T>
    {
        return try_emplace(value);
    }

    /// Moves `value` into the queue if a slot is free. On failure `value` is
    /// left untouched, so the caller can retry with the same object.
    [[nodiscard]] bool try_push(T&& value) noexcept { return enqueue(std::move(value)); }

    /// Constructs an element in place, waiting until a slot is free.
    template <typename... Args>
        requires std::is_constructible_v<T, Args&&...>
    void emplace(Args&&... args) noexcept(std::is_nothrow_constructible_v<T, Args&&...>) {
        if constexpr (std::is_nothrow_constructible_v<T, Args&&...>) {
            backoff bo;
            // enqueue() only consumes `args` when it succeeds, so forwarding
            // them again after a failed attempt is safe.
            while (!enqueue(std::forward<Args>(args)...)) {
                bo.snooze();
            }
        } else {
            push(T(std::forward<Args>(args)...));
        }
    }

    /// Copies `value` into the queue, waiting until a slot is free.
    void push(const T& value) noexcept(std::is_nothrow_copy_constructible_v<T>)
        requires std::is_copy_constructible_v<T>
    {
        emplace(value);
    }

    /// Moves `value` into the queue, waiting until a slot is free.
    void push(T&& value) noexcept {
        backoff bo;
        while (!enqueue(std::move(value))) {
            bo.snooze();
        }
    }

    // ---------------------------------------------------------------------
    // Consumers
    // ---------------------------------------------------------------------

    /// Removes the oldest element if there is one.
    [[nodiscard]] std::optional<T> try_pop() noexcept {
        std::optional<T> result;
        dequeue([&result](T&& value) noexcept { result.emplace(std::move(value)); });
        return result;
    }

    /// Moves the oldest element into `out` if there is one.
    /// \returns false (leaving `out` untouched) if the queue was empty.
    [[nodiscard]] bool try_pop(T& out) noexcept(std::is_nothrow_move_assignable_v<T>)
        requires std::is_move_assignable_v<T>
    {
        std::optional<T> value = try_pop();
        if (!value) {
            return false;
        }
        out = std::move(*value);
        return true;
    }

    /// Removes the oldest element, waiting until one is available.
    [[nodiscard]] T pop() noexcept {
        backoff bo;
        for (;;) {
            if (std::optional<T> value = try_pop()) {
                return std::move(*value);
            }
            bo.snooze();
        }
    }

    // ---------------------------------------------------------------------
    // Observers
    // ---------------------------------------------------------------------

    /// Number of slots (a power of two, at least the requested capacity).
    [[nodiscard]] size_type capacity() const noexcept { return mask_ + 1; }

    /// Snapshot of the number of elements. Exact when the queue is quiescent;
    /// under concurrent use it is a best-effort estimate in [0, capacity()].
    [[nodiscard]] size_type size_approx() const noexcept {
        // acquire on the first load keeps the second load from being hoisted
        // above it, so the two reads are taken in a well-defined order. The
        // values are still read at different instants, hence the clamping.
        const size_type head = dequeue_pos_.load(std::memory_order_acquire);
        const size_type tail = enqueue_pos_.load(std::memory_order_acquire);
        const auto diff = static_cast<difference_type>(tail - head);
        if (diff <= 0) {
            return 0;
        }
        const auto size = static_cast<size_type>(diff);
        return size > capacity() ? capacity() : size;
    }

    /// Best-effort emptiness check; see size_approx().
    [[nodiscard]] bool empty_approx() const noexcept { return size_approx() == 0; }

private:
    friend struct detail::mpmc_queue_access;

    using difference_type = std::make_signed_t<size_type>;

    static_assert(std::atomic<size_type>::is_always_lock_free,
                  "mpmc_queue requires lock-free size_t atomics");

    /// A cache line, or T's own alignment if T is over-aligned beyond that
    /// (an alignas weaker than the natural alignment would be ill-formed).
    static constexpr std::size_t slot_alignment =
        alignof(T) > cache_line_size ? alignof(T) : cache_line_size;

    /// One ring entry. Each slot is aligned to (and therefore padded to a
    /// multiple of) a cache line: neighbouring slots are written by different
    /// threads at the same time (producer N and producer N+1), and sharing a
    /// line would make them invalidate each other's caches (false sharing).
    struct alignas(slot_alignment) slot {
        std::atomic<size_type> sequence{0};

        /// Uninitialised storage for one T. A union member is neither
        /// constructed nor destroyed implicitly; lifetime is managed explicitly
        /// with std::construct_at / std::destroy_at, and no casts are needed.
        union storage_type {
            storage_type() noexcept {}
            ~storage_type() {}
            storage_type(const storage_type&) = delete;
            storage_type& operator=(const storage_type&) = delete;
            T value;
        } storage;
    };

    static size_type validated_capacity(size_type requested) {
        if (requested == 0) {
            throw std::invalid_argument("flux::mpmc_queue: capacity must be greater than zero");
        }
        if (requested > max_capacity) {
            throw std::length_error("flux::mpmc_queue: capacity exceeds max_capacity");
        }
        // Two is the minimum: with one slot, "full for lap n" (sequence n + 1)
        // and "emptied, ready for lap n + 1" (sequence n + capacity) would be
        // the same value and the states could not be told apart.
        return std::bit_ceil(requested < 2 ? size_type{2} : requested);
    }

    /// Claims the next producer position and constructs an element there.
    /// Consumes `args` only on success.
    template <typename... Args>
    bool enqueue(Args&&... args) noexcept {
        static_assert(std::is_nothrow_constructible_v<T, Args&&...>);

        // relaxed: the position is only a starting guess. Ownership of a slot
        // is decided by the CAS below and data visibility by the acquire load
        // of the slot's sequence, so no ordering is needed here.
        size_type pos = enqueue_pos_.load(std::memory_order_relaxed);
        backoff bo;
        for (;;) {
            slot& s = slots_[pos & mask_];

            // acquire: pairs with the release store a consumer performs when it
            // recycles this slot (sequence = pos). It guarantees the previous
            // occupant was fully moved out and destroyed before we construct a
            // new element in the same storage.
            const size_type seq = s.sequence.load(std::memory_order_acquire);
            const auto diff = static_cast<difference_type>(seq - pos);

            if (diff == 0) {
                // The slot is free for this lap; try to claim position `pos`.
                // relaxed (success and failure): the CAS only arbitrates which
                // producer owns the slot. It publishes nothing - the element is
                // published by the release store to `sequence` below - and the
                // slot's prior state was already acquired above. On failure
                // `pos` is refreshed with the current value.
                if (enqueue_pos_.compare_exchange_weak(pos, pos + 1, std::memory_order_relaxed,
                                                       std::memory_order_relaxed)) {
                    std::construct_at(std::addressof(s.storage.value), std::forward<Args>(args)...);

                    // release: publishes the fully constructed element. Pairs
                    // with the acquire load in dequeue(): a consumer that reads
                    // `pos + 1` is guaranteed to see the constructed value.
                    s.sequence.store(pos + 1, std::memory_order_release);
                    return true;
                }
                bo.spin();
            } else if (diff < 0) {
                // The slot still holds the element from the previous lap
                // (sequence == pos - capacity + 1): the queue is full.
                return false;
            } else {
                // Another producer already claimed `pos`; catch up.
                // relaxed: same reasoning as the initial load.
                pos = enqueue_pos_.load(std::memory_order_relaxed);
            }
        }
    }

    /// Claims the next consumer position and hands the element (as an rvalue)
    /// to `sink`, then destroys it and recycles the slot.
    template <typename Sink>
    bool dequeue(Sink&& sink) noexcept {
        static_assert(std::is_nothrow_invocable_v<Sink&, T&&>);

        // relaxed: starting guess only; see enqueue().
        size_type pos = dequeue_pos_.load(std::memory_order_relaxed);
        backoff bo;
        for (;;) {
            slot& s = slots_[pos & mask_];

            // acquire: pairs with the producer's release store of `pos + 1`,
            // making the element's construction visible before we read it.
            const size_type seq = s.sequence.load(std::memory_order_acquire);
            const auto diff = static_cast<difference_type>(seq - (pos + 1));

            if (diff == 0) {
                // relaxed (success and failure): arbitrates which consumer owns
                // the element; visibility was established by the acquire above
                // and recycling is published by the release store below.
                if (dequeue_pos_.compare_exchange_weak(pos, pos + 1, std::memory_order_relaxed,
                                                       std::memory_order_relaxed)) {
                    T& value = s.storage.value;
                    sink(std::move(value));
                    std::destroy_at(std::addressof(value));

                    // release: orders our move-out and destruction before the
                    // slot is handed to the producer of the next lap. Pairs with
                    // the acquire load in enqueue().
                    s.sequence.store(pos + mask_ + 1, std::memory_order_release);
                    return true;
                }
                bo.spin();
            } else if (diff < 0) {
                // The producer for `pos` has not published yet: empty.
                return false;
            } else {
                // Another consumer already took `pos`; catch up.
                pos = dequeue_pos_.load(std::memory_order_relaxed);
            }
        }
    }

    // Layout: read-only configuration, then each contended index on its own
    // cache line. Producers only write `enqueue_pos_` and consumers only write
    // `dequeue_pos_`, so the two sides never invalidate each other's index line,
    // and neither index shares a line with the read-mostly fields that every
    // operation reads. Because the class contains over-aligned members its size
    // is rounded up to a multiple of the cache line, which also pads
    // `dequeue_pos_` away from whatever object follows the queue in memory.

    /// capacity - 1; capacity is a power of two so `pos & mask_` == `pos % capacity`.
    alignas(cache_line_size) const size_type mask_;
    const std::unique_ptr<slot[]> slots_;

    alignas(cache_line_size) std::atomic<size_type> enqueue_pos_{0};
    alignas(cache_line_size) std::atomic<size_type> dequeue_pos_{0};
};

} // namespace flux

#if defined(_MSC_VER)
#pragma warning(pop)
#endif

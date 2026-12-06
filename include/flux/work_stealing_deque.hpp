// flux-pool: header-only lock-free MPMC ring buffer and work-stealing thread pool.
//
// work_stealing_deque.hpp - unbounded single-owner, multi-thief deque.
//
// Algorithm
// ---------
// The dynamic circular work-stealing deque of Chase & Lev (SPAA 2005) with the
// memory orderings proven correct for C11/C++11 by Lê, Pop, Cohen and Zappa
// Nardelli, "Correct and Efficient Work-Stealing for Weak Memory Models"
// (PPoPP 2013).
//
//   * The owning thread pushes and pops at the *bottom* (LIFO). This keeps
//     recently spawned - cache-hot - work on the core that created it.
//   * Any other thread steals from the *top* (FIFO), taking the oldest and
//     usually largest piece of work.
//   * Owner operations are wait-free except when the last element is
//     contended; steals are lock-free (a failed CAS means another thread made
//     progress).
//
// Deviations from the paper (all strengthenings)
// ----------------------------------------------
// The paper uses stand-alone fences. ThreadSanitizer does not model
// std::atomic_thread_fence and would report false races, so each fence is
// folded into the adjacent operation instead:
//
//   * push:  `fence(release); bottom.store(relaxed)` -> `bottom.store(release)`.
//   * pop:   `bottom.store(relaxed); fence(seq_cst); top.load(relaxed)`
//            -> `bottom.store(seq_cst); top.load(seq_cst)`.
//   * steal: `top.load(acquire); fence(seq_cst); bottom.load(acquire)`
//            -> `top.load(seq_cst); bottom.load(seq_cst)`.
//
// The seq_cst fences in the paper exist to forbid store->load reordering of
// the owner's `bottom` store against its `top` load (and symmetrically for the
// thief), a Dekker-style handshake. Making those four accesses (plus the CAS
// on `top`) seq_cst places them in the single total order S, which gives
// exactly that guarantee. On x86-64 this costs the same as the paper's
// version: one locked/xchg instruction in pop, plain loads in steal.
//
// Elements
// --------
// A thief may read a slot that the owner is concurrently overwriting (the
// thief's subsequent CAS then fails and the value is discarded). To keep that
// race well-defined the slots are std::atomic<T> accessed with relaxed
// ordering, which requires T to be trivially copyable and lock-free. The
// thread pool stores task pointers.
//
// Memory reclamation
// ------------------
// When the ring grows, thieves may still be reading the old ring. Retired
// rings are therefore kept alive until the deque is destroyed; because the
// capacity doubles each time, retired rings never use more memory than the
// live one.
#pragma once

#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <stdexcept>
#include <type_traits>
#include <vector>

#include <flux/config.hpp>

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324) // structure was padded due to alignment specifier
#endif

namespace flux {

/// Requirements on elements stored in a `work_stealing_deque`.
template <typename T>
concept deque_element = std::is_trivially_copyable_v<T> && std::is_copy_constructible_v<T> &&
                        std::is_move_constructible_v<T> && std::is_copy_assignable_v<T> &&
                        std::is_move_assignable_v<T> && std::atomic<T>::is_always_lock_free;

/// Unbounded lock-free work-stealing deque (Chase-Lev).
///
/// `push` and `pop` may only be called by the single owning thread; `steal`,
/// `size_approx` and `empty_approx` may be called by any thread.
template <deque_element T>
class work_stealing_deque {
public:
    using value_type = T;
    using size_type = std::size_t;

    /// \param initial_capacity rounded up to a power of two (minimum 1).
    /// \throws std::length_error if `initial_capacity` is absurdly large.
    explicit work_stealing_deque(size_type initial_capacity = 64) {
        if (initial_capacity > max_capacity) {
            throw std::length_error("flux::work_stealing_deque: capacity too large");
        }
        const auto capacity =
            static_cast<std::int64_t>(std::bit_ceil(initial_capacity == 0 ? 1 : initial_capacity));
        rings_.push_back(std::make_unique<ring>(capacity));
        // relaxed: the deque is not yet shared; the act of sharing it (thread
        // creation etc.) provides the happens-before edge.
        ring_.store(rings_.back().get(), std::memory_order_relaxed);
    }

    /// Precondition: no thread is using the deque.
    ~work_stealing_deque() = default;

    work_stealing_deque(const work_stealing_deque&) = delete;
    work_stealing_deque& operator=(const work_stealing_deque&) = delete;
    work_stealing_deque(work_stealing_deque&&) = delete;
    work_stealing_deque& operator=(work_stealing_deque&&) = delete;

    /// Owner only. Pushes onto the bottom, growing the ring if it is full.
    /// \throws std::bad_alloc if growing fails (the deque is then unchanged).
    void push(T value) {
        // relaxed: `bottom_` is written only by the owner, i.e. this thread.
        const std::int64_t b = bottom_.load(std::memory_order_relaxed);

        // acquire: pairs with the release half of a thief's successful CAS on
        // `top_`. Once we see top advanced past slot t, the thief's read of
        // slot t happens-before our write below, so wrapping around and
        // overwriting that slot cannot change the value the thief returns.
        const std::int64_t t = top_.load(std::memory_order_acquire);

        // relaxed: only the owner ever stores `ring_`.
        ring* r = ring_.load(std::memory_order_relaxed);
        if (b - t > r->capacity - 1) {
            r = grow(r, t, b);
        }

        r->store(b, value);

        // release: publishes the element (and, after a grow, the new ring's
        // contents) to any thief that reads the new bottom with acquire (or
        // stronger) semantics.
        bottom_.store(b + 1, std::memory_order_release);
    }

    /// Owner only. Pops from the bottom (most recently pushed element).
    [[nodiscard]] std::optional<T> pop() noexcept {
        // relaxed: owner-private reads (see push()).
        const std::int64_t b = bottom_.load(std::memory_order_relaxed) - 1;
        ring* r = ring_.load(std::memory_order_relaxed);

        // seq_cst store followed by seq_cst load: announce the reservation of
        // slot b *before* reading top. Both operations sit in the single total
        // order S together with the thieves' seq_cst loads of `top_`/`bottom_`,
        // so either we observe a thief's claim of slot b or that thief observes
        // our reduced bottom and backs off. (Replaces the paper's seq_cst fence.)
        bottom_.store(b, std::memory_order_seq_cst);
        std::int64_t t = top_.load(std::memory_order_seq_cst);

        if (t > b) {
            // Deque was empty. relaxed: restoring an owner-private value; no
            // thief can succeed while top > bottom - 1.
            bottom_.store(b + 1, std::memory_order_relaxed);
            return std::nullopt;
        }

        T value = r->load(b);
        if (t == b) {
            // Exactly one element left: thieves may race for it, so the CAS on
            // top decides the winner.
            // seq_cst on success: same total order as the thieves' CAS.
            // relaxed on failure: we lost, nothing was published or consumed.
            const bool won = top_.compare_exchange_strong(t, t + 1, std::memory_order_seq_cst,
                                                          std::memory_order_relaxed);
            // relaxed: owner-private; the deque is now empty (top == bottom).
            bottom_.store(b + 1, std::memory_order_relaxed);
            if (!won) {
                return std::nullopt;
            }
        }
        return value;
    }

    /// Any thread. Steals from the top (least recently pushed element).
    /// \returns nullopt if the deque was empty *or* the steal lost a race with
    ///          the owner or another thief; callers simply try elsewhere.
    [[nodiscard]] std::optional<T> steal() noexcept {
        // seq_cst loads, top before bottom: the thief half of the Dekker
        // handshake described in pop(). seq_cst also implies acquire, so the
        // load of bottom synchronizes with the owner's release store in push()
        // and makes the element at index t visible.
        std::int64_t t = top_.load(std::memory_order_seq_cst);
        const std::int64_t b = bottom_.load(std::memory_order_seq_cst);
        if (t >= b) {
            return std::nullopt;
        }

        // acquire: pairs with the release store in grow(), so if we pick up a
        // freshly grown ring we also see the elements copied into it.
        ring* r = ring_.load(std::memory_order_acquire);
        T value = r->load(t);

        // seq_cst on success: claims slot t in the total order shared with the
        // owner's pop() CAS. Its release half orders our read of the slot
        // before any later overwrite by the owner (see the acquire in push()).
        // relaxed on failure: another thread took the element; discard `value`.
        if (!top_.compare_exchange_strong(t, t + 1, std::memory_order_seq_cst,
                                          std::memory_order_relaxed)) {
            return std::nullopt;
        }
        return value;
    }

    /// Any thread. Best-effort element count.
    [[nodiscard]] size_type size_approx() const noexcept {
        // relaxed: a statistical snapshot; callers must not derive ordering
        // from it. Load bottom first so a concurrent steal cannot make the
        // difference appear larger than any real size.
        const std::int64_t b = bottom_.load(std::memory_order_relaxed);
        const std::int64_t t = top_.load(std::memory_order_relaxed);
        return b > t ? static_cast<size_type>(b - t) : 0U;
    }

    /// Any thread. Best-effort emptiness check.
    [[nodiscard]] bool empty_approx() const noexcept { return size_approx() == 0; }

    /// Owner only. Current ring capacity.
    [[nodiscard]] size_type capacity() const noexcept {
        return static_cast<size_type>(ring_.load(std::memory_order_relaxed)->capacity);
    }

private:
    static constexpr size_type max_capacity = size_type{1} << 40;

    /// Power-of-two circular array of atomic slots indexed by the logical
    /// (ever increasing) top/bottom positions.
    struct ring {
        explicit ring(std::int64_t cap)
            : capacity(cap)
            , mask(cap - 1)
            , slots(std::make_unique<std::atomic<T>[]>(static_cast<size_type>(cap))) {}

        // relaxed: slot accesses are ordered by the top/bottom protocol, never
        // by the slot itself; atomicity only makes the benign steal/overwrite
        // race well-defined.
        T load(std::int64_t index) const noexcept {
            return slots[static_cast<size_type>(index & mask)].load(std::memory_order_relaxed);
        }
        void store(std::int64_t index, T value) noexcept {
            slots[static_cast<size_type>(index & mask)].store(value, std::memory_order_relaxed);
        }

        const std::int64_t capacity;
        const std::int64_t mask;
        const std::unique_ptr<std::atomic<T>[]> slots;
    };

    /// Owner only. Doubles the ring, copying the live range [t, b).
    ring* grow(const ring* old, std::int64_t t, std::int64_t b) {
        auto bigger = std::make_unique<ring>(old->capacity * 2);
        for (std::int64_t i = t; i < b; ++i) {
            bigger->store(i, old->load(i));
        }
        ring* raw = bigger.get();
        rings_.push_back(std::move(bigger)); // the old ring stays alive for thieves

        // release: thieves that acquire-load `ring_` see the copied elements.
        ring_.store(raw, std::memory_order_release);
        return raw;
    }

    // Layout: `top_` is written by thieves, `bottom_` by the owner; keeping them
    // on separate cache lines stops every owner push/pop from invalidating the
    // line thieves spin on (and vice versa). `ring_` is read-mostly.
    alignas(cache_line_size) std::atomic<std::int64_t> top_{0};
    alignas(cache_line_size) std::atomic<std::int64_t> bottom_{0};
    alignas(cache_line_size) std::atomic<ring*> ring_{nullptr};
    /// Owner-only list of every ring ever allocated (current one last).
    std::vector<std::unique_ptr<ring>> rings_;
};

} // namespace flux

#if defined(_MSC_VER)
#pragma warning(pop)
#endif

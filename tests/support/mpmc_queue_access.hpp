// White-box access to flux::mpmc_queue internals for tests only.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

#include <flux/mpmc_queue.hpp>

namespace flux::detail {

struct mpmc_queue_access {
    /// Re-bases an *empty, quiescent* queue so that its next position is
    /// `start`. Used to drive the position counters across the 2^64 wrap.
    template <typename T>
    static void seed_positions(mpmc_queue<T>& q, std::size_t start) {
        q.enqueue_pos_.store(start, std::memory_order_relaxed);
        q.dequeue_pos_.store(start, std::memory_order_relaxed);
        for (std::size_t k = 0; k <= q.mask_; ++k) {
            q.slots_[(start + k) & q.mask_].sequence.store(start + k, std::memory_order_relaxed);
        }
    }

    template <typename T>
    static std::size_t enqueue_position(const mpmc_queue<T>& q) {
        return q.enqueue_pos_.load(std::memory_order_relaxed);
    }

    template <typename T>
    static std::size_t dequeue_position(const mpmc_queue<T>& q) {
        return q.dequeue_pos_.load(std::memory_order_relaxed);
    }

    template <typename T>
    static std::uintptr_t enqueue_pos_address(const mpmc_queue<T>& q) {
        return reinterpret_cast<std::uintptr_t>(&q.enqueue_pos_);
    }

    template <typename T>
    static std::uintptr_t dequeue_pos_address(const mpmc_queue<T>& q) {
        return reinterpret_cast<std::uintptr_t>(&q.dequeue_pos_);
    }

    template <typename T>
    static std::uintptr_t mask_address(const mpmc_queue<T>& q) {
        return reinterpret_cast<std::uintptr_t>(&q.mask_);
    }

    template <typename T>
    static std::uintptr_t slot_address(const mpmc_queue<T>& q, std::size_t index) {
        return reinterpret_cast<std::uintptr_t>(&q.slots_[index]);
    }
};

} // namespace flux::detail

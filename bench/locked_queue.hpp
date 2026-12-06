// Baseline for the benchmarks: a bounded FIFO built from std::mutex and
// std::queue, exposing the same interface as flux::mpmc_queue so the harness
// can drive both through identical code.
#pragma once

#include <cstddef>
#include <mutex>
#include <optional>
#include <queue>
#include <utility>

#include <flux/backoff.hpp>

namespace flux::bench {

template <typename T>
class locked_queue {
public:
    explicit locked_queue(std::size_t capacity)
        : capacity_(capacity) {}

    [[nodiscard]] bool try_push(const T& value) {
        const std::scoped_lock lock(mutex_);
        if (queue_.size() >= capacity_) {
            return false;
        }
        queue_.push(value);
        return true;
    }

    [[nodiscard]] std::optional<T> try_pop() {
        const std::scoped_lock lock(mutex_);
        if (queue_.empty()) {
            return std::nullopt;
        }
        std::optional<T> value(std::move(queue_.front()));
        queue_.pop();
        return value;
    }

    /// Same retry policy as flux::mpmc_queue::push so only the queue
    /// implementation differs between the two measurements.
    void push(const T& value) {
        flux::backoff bo;
        while (!try_push(value)) {
            bo.snooze();
        }
    }

    [[nodiscard]] T pop() {
        flux::backoff bo;
        for (;;) {
            if (std::optional<T> value = try_pop()) {
                return std::move(*value);
            }
            bo.snooze();
        }
    }

    [[nodiscard]] std::size_t capacity() const noexcept { return capacity_; }

private:
    std::mutex mutex_;
    std::queue<T> queue_;
    const std::size_t capacity_;
};

} // namespace flux::bench

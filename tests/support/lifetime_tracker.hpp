// Instrumented value type that counts constructions and destructions so tests
// can prove every element is destroyed exactly once (no leaks, no double free).
#pragma once

#include <atomic>
#include <cstdint>

namespace flux::test {

struct lifetime_counters {
    std::atomic<std::int64_t> constructed{0};
    std::atomic<std::int64_t> destroyed{0};

    [[nodiscard]] std::int64_t alive() const noexcept {
        return constructed.load(std::memory_order_acquire) -
               destroyed.load(std::memory_order_acquire);
    }
};

class tracked {
public:
    tracked(lifetime_counters& counters, std::uint64_t value) noexcept
        : counters_(&counters)
        , value_(value) {
        counters_->constructed.fetch_add(1, std::memory_order_relaxed);
    }

    tracked(const tracked& other) noexcept
        : counters_(other.counters_)
        , value_(other.value_) {
        counters_->constructed.fetch_add(1, std::memory_order_relaxed);
    }

    tracked(tracked&& other) noexcept
        : counters_(other.counters_)
        , value_(other.value_) {
        counters_->constructed.fetch_add(1, std::memory_order_relaxed);
    }

    tracked& operator=(const tracked&) noexcept = default;
    tracked& operator=(tracked&&) noexcept = default;

    ~tracked() { counters_->destroyed.fetch_add(1, std::memory_order_relaxed); }

    [[nodiscard]] std::uint64_t value() const noexcept { return value_; }

private:
    lifetime_counters* counters_;
    std::uint64_t value_;
};

} // namespace flux::test

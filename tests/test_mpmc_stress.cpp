// Concurrency stress tests for flux::mpmc_queue.
//
// These tests are designed to *provoke* the failure modes of lock-free queues:
//
//   * ABA / slot reuse  - tiny rings force every slot through hundreds of
//                         thousands of laps while stalled threads hold stale
//                         positions; recycled pointers detect double handout.
//   * Lost / duplicated - every item carries a unique (producer, sequence)
//     items                tag and is checked off exactly once.
//   * Reordering        - items from one producer must reach any single
//                         consumer in the order they were produced.
//   * Data races /      - payloads are written non-atomically by producers and
//     torn publication     read by consumers; any missing release/acquire edge
//                         shows up as a torn payload and as a ThreadSanitizer
//                         report in the CI `tsan` jobs.
//   * Lifetime bugs     - instrumented elements prove each object is destroyed
//                         exactly once (AddressSanitizer catches the rest).
//
// Iteration counts scale with FLUX_STRESS_SCALE (see support/stress_config.hpp).

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <latch>
#include <limits>
#include <memory>
#include <optional>
#include <ostream>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include <flux/backoff.hpp>
#include <flux/mpmc_queue.hpp>

#include "support/lifetime_tracker.hpp"
#include "support/mpmc_queue_access.hpp"
#include "support/stress_config.hpp"

namespace {

using flux::mpmc_queue;
using flux::test::scaled;

// Items are tagged (producer << 40) | sequence.
constexpr unsigned tag_shift = 40;
constexpr std::uint64_t sequence_mask = (std::uint64_t{1} << tag_shift) - 1;

constexpr std::uint64_t make_tag(std::size_t producer, std::size_t sequence) {
    return (static_cast<std::uint64_t>(producer) << tag_shift) |
           static_cast<std::uint64_t>(sequence);
}

/// Joins every thread in the vector.
void join_all(std::vector<std::thread>& threads) {
    for (std::thread& t : threads) {
        t.join();
    }
}

// ---------------------------------------------------------------------------
// Conservation + per-producer FIFO order
// ---------------------------------------------------------------------------

struct conservation_result {
    std::size_t total_items = 0;
    std::size_t consumed = 0;
    std::size_t invalid_tags = 0;
    std::size_t order_violations = 0;
    std::size_t missing = 0;
    std::size_t duplicated = 0;
};

/// Runs `producers` x `consumers` threads through a queue of `capacity` slots.
/// Every producer pushes `per_producer` uniquely tagged items. Each consumer
/// checks that items from any given producer arrive in increasing order (FIFO
/// per producer as observed by one consumer) and checks each item off in a
/// global table so loss and duplication are detected.
conservation_result run_conservation(std::size_t producers, std::size_t consumers,
                                     std::size_t capacity, std::size_t per_producer,
                                     std::optional<std::size_t> seed_position = std::nullopt) {
    mpmc_queue<std::uint64_t> q(capacity);
    if (seed_position) {
        flux::detail::mpmc_queue_access::seed_positions(q, *seed_position);
    }

    conservation_result result;
    result.total_items = producers * per_producer;

    std::vector<std::atomic<std::uint8_t>> seen(result.total_items);
    std::atomic<std::size_t> producers_done{0};
    std::atomic<std::size_t> consumed{0};
    std::atomic<std::size_t> invalid_tags{0};
    std::atomic<std::size_t> order_violations{0};
    std::latch start(static_cast<std::ptrdiff_t>(producers + consumers));

    std::vector<std::thread> threads;
    threads.reserve(producers + consumers);

    for (std::size_t p = 0; p < producers; ++p) {
        threads.emplace_back([&, p] {
            start.arrive_and_wait();
            for (std::size_t i = 0; i < per_producer; ++i) {
                q.push(make_tag(p, i));
            }
            // release: orders all of this producer's pushes before a consumer
            // that observes the incremented count with acquire.
            producers_done.fetch_add(1, std::memory_order_release);
        });
    }

    for (std::size_t c = 0; c < consumers; ++c) {
        threads.emplace_back([&] {
            std::vector<std::int64_t> last_seen(producers, -1);
            std::size_t local_consumed = 0;
            std::size_t local_invalid = 0;
            std::size_t local_order = 0;

            const auto process = [&](std::uint64_t tag) {
                const std::size_t p = static_cast<std::size_t>(tag >> tag_shift);
                const std::size_t i = static_cast<std::size_t>(tag & sequence_mask);
                ++local_consumed;
                if (p >= producers || i >= per_producer) {
                    ++local_invalid;
                    return;
                }
                if (static_cast<std::int64_t>(i) <= last_seen[p]) {
                    ++local_order;
                }
                last_seen[p] = static_cast<std::int64_t>(i);
                seen[p * per_producer + i].fetch_add(1, std::memory_order_relaxed);
            };

            start.arrive_and_wait();
            flux::backoff bo;
            for (;;) {
                if (const std::optional<std::uint64_t> v = q.try_pop()) {
                    process(*v);
                    bo.reset();
                    continue;
                }
                if (producers_done.load(std::memory_order_acquire) == producers) {
                    // Every push has been published, so an empty result is now
                    // definitive (no producer can be between claim and commit).
                    while (const std::optional<std::uint64_t> v = q.try_pop()) {
                        process(*v);
                    }
                    break;
                }
                bo.snooze();
            }

            consumed.fetch_add(local_consumed, std::memory_order_relaxed);
            invalid_tags.fetch_add(local_invalid, std::memory_order_relaxed);
            order_violations.fetch_add(local_order, std::memory_order_relaxed);
        });
    }

    join_all(threads);

    result.consumed = consumed.load();
    result.invalid_tags = invalid_tags.load();
    result.order_violations = order_violations.load();
    for (const std::atomic<std::uint8_t>& count : seen) {
        const std::uint8_t n = count.load();
        if (n == 0) {
            ++result.missing;
        } else if (n > 1) {
            ++result.duplicated;
        }
    }
    EXPECT_TRUE(q.empty_approx());
    return result;
}

void expect_conserved(const conservation_result& r) {
    EXPECT_EQ(r.consumed, r.total_items);
    EXPECT_EQ(r.invalid_tags, 0U);
    EXPECT_EQ(r.missing, 0U) << "items lost";
    EXPECT_EQ(r.duplicated, 0U) << "items delivered more than once (ABA?)";
    EXPECT_EQ(r.order_violations, 0U) << "per-producer FIFO order violated";
}

struct topology {
    std::size_t producers;
    std::size_t consumers;
    std::size_t capacity;
};

std::ostream& operator<<(std::ostream& os, const topology& t) {
    return os << t.producers << "P" << t.consumers << "C_cap" << t.capacity;
}

class MpmcConservation : public ::testing::TestWithParam<topology> {};

TEST_P(MpmcConservation, EveryItemDeliveredExactlyOnceInProducerOrder) {
    const topology t = GetParam();
    const std::size_t per_producer = scaled(400'000, 1'000) / t.producers;
    expect_conserved(run_conservation(t.producers, t.consumers, t.capacity, per_producer));
}

INSTANTIATE_TEST_SUITE_P(Topologies, MpmcConservation,
                         ::testing::Values(topology{1, 1, 2}, topology{1, 1, 1024},
                                           topology{1, 4, 8}, topology{4, 1, 8}, topology{2, 2, 2},
                                           topology{4, 4, 2}, topology{4, 4, 64},
                                           topology{8, 8, 16}, topology{8, 8, 4096}),
                         [](const ::testing::TestParamInfo<topology>& param_info) {
                             return std::to_string(param_info.param.producers) + "P" +
                                    std::to_string(param_info.param.consumers) + "C_cap" +
                                    std::to_string(param_info.param.capacity);
                         });

TEST(MpmcStress, PositionWrapAroundUnderContention) {
    // Start 1000 positions below SIZE_MAX so the counters wrap mid-run while
    // eight threads contend on an eight-slot ring.
    const std::size_t per_producer = scaled(50'000, 2'000);
    expect_conserved(
        run_conservation(4, 4, 8, per_producer, std::numeric_limits<std::size_t>::max() - 1'000));
}

// ---------------------------------------------------------------------------
// ABA: maximal slot reuse
// ---------------------------------------------------------------------------

TEST(MpmcStress, AbaHammerOnTwoSlotRing) {
    // Eight threads push-then-pop through a two-slot ring. Every slot goes
    // through hundreds of thousands of laps while other threads hold stale
    // positions and sequence snapshots - the textbook ABA setup. A queue that
    // confused laps would deliver an item twice or drop one.
    constexpr std::size_t threads_count = 8;
    const std::size_t iterations = scaled(200'000, 2'000);

    mpmc_queue<std::uint64_t> q(2);
    std::vector<std::atomic<std::uint8_t>> seen(threads_count * iterations);
    std::atomic<std::size_t> invalid{0};
    std::latch start(threads_count);

    std::vector<std::thread> threads;
    for (std::size_t t = 0; t < threads_count; ++t) {
        threads.emplace_back([&, t] {
            start.arrive_and_wait();
            for (std::size_t i = 0; i < iterations; ++i) {
                q.push(make_tag(t, i));
                const std::uint64_t got = q.pop();
                const std::size_t owner = static_cast<std::size_t>(got >> tag_shift);
                const std::size_t seq = static_cast<std::size_t>(got & sequence_mask);
                if (owner >= threads_count || seq >= iterations) {
                    invalid.fetch_add(1, std::memory_order_relaxed);
                    continue;
                }
                seen[owner * iterations + seq].fetch_add(1, std::memory_order_relaxed);
            }
        });
    }
    join_all(threads);

    EXPECT_EQ(invalid.load(), 0U);
    std::size_t wrong = 0;
    for (const std::atomic<std::uint8_t>& s : seen) {
        wrong += s.load() == 1 ? 0U : 1U;
    }
    EXPECT_EQ(wrong, 0U);
    EXPECT_TRUE(q.empty_approx());
}

TEST(MpmcStress, RecycledPointersAreNeverHandedOutTwice) {
    // The classic ABA scenario for pointer queues: a small set of nodes is
    // recycled through the queue over and over. If the queue ever delivered
    // the same pointer to two threads at once, the `owned` flag would catch it.
    // `uses` is deliberately non-atomic: it is only safe because the queue's
    // release/acquire hand-off orders successive owners (TSan verifies this).
    struct node {
        std::atomic<bool> owned{false};
        std::uint64_t uses = 0;
    };

    constexpr std::size_t node_count = 4;
    constexpr std::size_t threads_count = 8;
    const std::size_t iterations = scaled(100'000, 2'000);

    std::array<node, node_count> nodes{};
    mpmc_queue<node*> q(node_count);
    for (node& n : nodes) {
        ASSERT_TRUE(q.try_push(&n));
    }

    std::atomic<std::size_t> double_ownership{0};
    std::latch start(threads_count);
    std::vector<std::thread> threads;
    for (std::size_t t = 0; t < threads_count; ++t) {
        threads.emplace_back([&] {
            start.arrive_and_wait();
            for (std::size_t i = 0; i < iterations; ++i) {
                node* n = q.pop();
                if (n->owned.exchange(true, std::memory_order_acq_rel)) {
                    double_ownership.fetch_add(1, std::memory_order_relaxed);
                }
                ++n->uses;
                n->owned.store(false, std::memory_order_release);
                q.push(n);
            }
        });
    }
    join_all(threads);

    EXPECT_EQ(double_ownership.load(), 0U);
    std::uint64_t total_uses = 0;
    for (const node& n : nodes) {
        total_uses += n.uses;
    }
    EXPECT_EQ(total_uses, threads_count * iterations);

    // All nodes are back in the queue, each exactly once.
    std::array<bool, node_count> returned{};
    for (std::size_t i = 0; i < node_count; ++i) {
        const std::optional<node*> n = q.try_pop();
        ASSERT_TRUE(n.has_value());
        const auto index = static_cast<std::size_t>(*n - nodes.data());
        ASSERT_LT(index, node_count);
        EXPECT_FALSE(returned[index]);
        returned[index] = true;
    }
    EXPECT_FALSE(q.try_pop().has_value());
}

// ---------------------------------------------------------------------------
// Full/empty boundary with non-blocking operations only
// ---------------------------------------------------------------------------

TEST(MpmcStress, NonBlockingOperationsAtFullEmptyBoundary) {
    // A two-slot ring flips between full and empty constantly. try_push and
    // try_pop must never invent or lose items while reporting failure.
    constexpr std::size_t producers = 4;
    constexpr std::size_t consumers = 4;
    const std::size_t per_producer = scaled(100'000, 1'000);
    const std::size_t total = producers * per_producer;

    mpmc_queue<std::uint64_t> q(2);
    std::atomic<std::uint64_t> pushed_sum{0};
    std::atomic<std::uint64_t> popped_sum{0};
    std::atomic<std::size_t> popped_count{0};
    std::atomic<std::size_t> full_events{0};
    std::atomic<std::size_t> empty_events{0};
    std::latch start(producers + consumers);

    std::vector<std::thread> threads;
    for (std::size_t p = 0; p < producers; ++p) {
        threads.emplace_back([&, p] {
            std::uint64_t local_sum = 0;
            std::size_t local_full = 0;
            start.arrive_and_wait();
            for (std::size_t i = 0; i < per_producer; ++i) {
                const std::uint64_t value = make_tag(p, i) + 1;
                flux::backoff bo;
                while (!q.try_push(value)) {
                    ++local_full;
                    bo.snooze();
                }
                local_sum += value;
            }
            pushed_sum.fetch_add(local_sum, std::memory_order_relaxed);
            full_events.fetch_add(local_full, std::memory_order_relaxed);
        });
    }
    for (std::size_t c = 0; c < consumers; ++c) {
        threads.emplace_back([&] {
            std::uint64_t local_sum = 0;
            std::size_t local_empty = 0;
            start.arrive_and_wait();
            flux::backoff bo;
            while (popped_count.load(std::memory_order_relaxed) < total) {
                if (const std::optional<std::uint64_t> v = q.try_pop()) {
                    local_sum += *v;
                    popped_count.fetch_add(1, std::memory_order_relaxed);
                    bo.reset();
                } else {
                    ++local_empty;
                    bo.snooze();
                }
            }
            popped_sum.fetch_add(local_sum, std::memory_order_relaxed);
            empty_events.fetch_add(local_empty, std::memory_order_relaxed);
        });
    }
    join_all(threads);

    EXPECT_EQ(popped_count.load(), total);
    EXPECT_EQ(popped_sum.load(), pushed_sum.load());
    EXPECT_FALSE(q.try_pop().has_value());
    RecordProperty("full_events", std::to_string(full_events.load()));
    RecordProperty("empty_events", std::to_string(empty_events.load()));
}

TEST(MpmcStress, MixedBlockingAndNonBlockingOperations) {
    // Blocking calls take tickets (fetch_add) while try_* calls claim with a
    // CAS. Interleaving both on the same indices must still deliver every item
    // exactly once.
    constexpr std::size_t producers = 4;
    constexpr std::size_t consumers = 4;
    const std::size_t per_producer = scaled(100'000, 1'000);
    const std::size_t total = producers * per_producer;

    mpmc_queue<std::uint64_t> q(8);
    std::vector<std::atomic<std::uint8_t>> seen(total);
    std::atomic<std::size_t> claimed{0};
    std::latch start(producers + consumers);

    std::vector<std::thread> threads;
    for (std::size_t p = 0; p < producers; ++p) {
        threads.emplace_back([&, p] {
            start.arrive_and_wait();
            for (std::size_t i = 0; i < per_producer; ++i) {
                const std::uint64_t tag = make_tag(p, i);
                if (i % 2 == 0) {
                    q.push(tag);
                } else {
                    flux::backoff bo;
                    while (!q.try_push(tag)) {
                        bo.snooze();
                    }
                }
            }
        });
    }
    for (std::size_t c = 0; c < consumers; ++c) {
        threads.emplace_back([&, c] {
            start.arrive_and_wait();
            std::size_t n = 0;
            // Reserve each item first so blocking pops never outnumber the
            // items that will ever be pushed (a ticket is a commitment).
            while (claimed.fetch_add(1, std::memory_order_relaxed) < total) {
                std::uint64_t tag = 0;
                if ((n++ + c) % 2 == 0) {
                    tag = q.pop();
                } else {
                    flux::backoff bo;
                    std::optional<std::uint64_t> v;
                    while (!(v = q.try_pop())) {
                        bo.snooze();
                    }
                    tag = *v;
                }
                const std::size_t p = static_cast<std::size_t>(tag >> tag_shift);
                const std::size_t i = static_cast<std::size_t>(tag & sequence_mask);
                seen[p * per_producer + i].fetch_add(1, std::memory_order_relaxed);
            }
        });
    }
    join_all(threads);

    std::size_t wrong = 0;
    for (const std::atomic<std::uint8_t>& s : seen) {
        wrong += s.load() == 1 ? 0U : 1U;
    }
    EXPECT_EQ(wrong, 0U);
    EXPECT_TRUE(q.empty_approx());
}

// ---------------------------------------------------------------------------
// Data races: publication of non-atomic payloads
// ---------------------------------------------------------------------------

TEST(MpmcStress, PayloadsAreNeverTorn) {
    // A 64-byte payload is written with plain stores by the producer. If the
    // release (publish) / acquire (consume) pairing on the slot sequence were
    // wrong, a consumer could observe a partially constructed payload.
    struct payload {
        std::array<std::uint64_t, 8> words;
    };
    constexpr std::size_t producers = 4;
    constexpr std::size_t consumers = 4;
    const std::size_t per_producer = scaled(100'000, 1'000);
    const std::size_t total = producers * per_producer;

    mpmc_queue<payload> q(16);
    std::atomic<std::size_t> consumed{0};
    std::atomic<std::size_t> torn{0};
    std::latch start(producers + consumers);

    std::vector<std::thread> threads;
    for (std::size_t p = 0; p < producers; ++p) {
        threads.emplace_back([&, p] {
            start.arrive_and_wait();
            for (std::size_t i = 0; i < per_producer; ++i) {
                payload item{};
                item.words.fill(make_tag(p, i));
                q.push(item);
            }
        });
    }
    for (std::size_t c = 0; c < consumers; ++c) {
        threads.emplace_back([&] {
            start.arrive_and_wait();
            flux::backoff bo;
            while (consumed.load(std::memory_order_relaxed) < total) {
                if (const std::optional<payload> item = q.try_pop()) {
                    for (const std::uint64_t w : item->words) {
                        if (w != item->words[0]) {
                            torn.fetch_add(1, std::memory_order_relaxed);
                            break;
                        }
                    }
                    consumed.fetch_add(1, std::memory_order_relaxed);
                    bo.reset();
                } else {
                    bo.snooze();
                }
            }
        });
    }
    join_all(threads);

    EXPECT_EQ(consumed.load(), total);
    EXPECT_EQ(torn.load(), 0U);
}

// ---------------------------------------------------------------------------
// Object lifetime under contention
// ---------------------------------------------------------------------------

TEST(MpmcStress, ElementLifetimesBalanceUnderContention) {
    // Producers emplace instrumented objects while consumers pop only half of
    // them; the queue is then destroyed with the remainder inside. Every
    // object must be destroyed exactly once.
    constexpr std::size_t producers = 4;
    constexpr std::size_t consumers = 2;
    const std::size_t per_producer = scaled(4'096, 256);
    const std::size_t total = producers * per_producer;
    const std::size_t per_consumer = total / 2 / consumers;

    flux::test::lifetime_counters counters;
    {
        mpmc_queue<flux::test::tracked> q(total);
        std::latch start(producers + consumers);
        std::vector<std::thread> threads;
        for (std::size_t p = 0; p < producers; ++p) {
            threads.emplace_back([&, p] {
                start.arrive_and_wait();
                for (std::size_t i = 0; i < per_producer; ++i) {
                    q.emplace(counters, make_tag(p, i));
                }
            });
        }
        for (std::size_t c = 0; c < consumers; ++c) {
            threads.emplace_back([&] {
                start.arrive_and_wait();
                for (std::size_t i = 0; i < per_consumer; ++i) {
                    const flux::test::tracked item = q.pop();
                    EXPECT_LT(item.value() & sequence_mask, per_producer);
                }
            });
        }
        join_all(threads);

        EXPECT_EQ(counters.alive(), static_cast<std::int64_t>(total - per_consumer * consumers));
        EXPECT_EQ(q.size_approx(), total - per_consumer * consumers);
    }
    EXPECT_EQ(counters.alive(), 0);
}

TEST(MpmcStress, MoveOnlyOwnershipTransfersCleanly) {
    // unique_ptr payloads: a lost item leaks and a duplicated one double-frees,
    // both of which AddressSanitizer reports in the CI `asan` jobs.
    constexpr std::size_t producers = 4;
    constexpr std::size_t consumers = 4;
    const std::size_t per_producer = scaled(50'000, 1'000);
    const std::size_t total = producers * per_producer;

    mpmc_queue<std::unique_ptr<std::uint64_t>> q(32);
    std::atomic<std::size_t> consumed{0};
    std::atomic<std::uint64_t> sum{0};
    std::latch start(producers + consumers);

    std::vector<std::thread> threads;
    for (std::size_t p = 0; p < producers; ++p) {
        threads.emplace_back([&] {
            start.arrive_and_wait();
            for (std::size_t i = 0; i < per_producer; ++i) {
                q.push(std::make_unique<std::uint64_t>(1));
            }
        });
    }
    for (std::size_t c = 0; c < consumers; ++c) {
        threads.emplace_back([&] {
            start.arrive_and_wait();
            flux::backoff bo;
            while (consumed.load(std::memory_order_relaxed) < total) {
                if (std::optional<std::unique_ptr<std::uint64_t>> item = q.try_pop()) {
                    sum.fetch_add(**item, std::memory_order_relaxed);
                    consumed.fetch_add(1, std::memory_order_relaxed);
                    bo.reset();
                } else {
                    bo.snooze();
                }
            }
        });
    }
    join_all(threads);

    EXPECT_EQ(consumed.load(), total);
    EXPECT_EQ(sum.load(), total);
}

// ---------------------------------------------------------------------------
// Observers under contention
// ---------------------------------------------------------------------------

TEST(MpmcStress, SizeApproxStaysWithinBoundsUnderContention) {
    constexpr std::size_t workers = 4;
    const std::size_t iterations = scaled(100'000, 1'000);
    mpmc_queue<std::uint64_t> q(8);
    std::atomic<bool> stop{false};
    std::atomic<std::size_t> out_of_bounds{0};

    std::thread observer([&] {
        while (!stop.load(std::memory_order_acquire)) {
            if (q.size_approx() > q.capacity()) {
                out_of_bounds.fetch_add(1, std::memory_order_relaxed);
            }
        }
    });

    std::vector<std::thread> threads;
    for (std::size_t t = 0; t < workers; ++t) {
        threads.emplace_back([&, t] {
            for (std::size_t i = 0; i < iterations; ++i) {
                q.push(make_tag(t, i));
                (void)q.pop();
            }
        });
    }
    join_all(threads);
    stop.store(true, std::memory_order_release);
    observer.join();

    EXPECT_EQ(out_of_bounds.load(), 0U);
    EXPECT_EQ(q.size_approx(), 0U);
}

} // namespace

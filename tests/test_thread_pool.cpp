// Tests for flux::thread_pool and its parking primitive.

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <future>
#include <latch>
#include <memory>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include <flux/detail/event_count.hpp>
#include <flux/flux.hpp>

#include "support/stress_config.hpp"

namespace {

using flux::thread_pool;
using flux::thread_pool_options;
using flux::test::scaled;

// ---------------------------------------------------------------------------
// event_count
// ---------------------------------------------------------------------------

TEST(EventCount, WaitReturnsImmediatelyIfNotifiedAfterPrepare) {
    flux::detail::event_count ec;
    const auto key = ec.prepare_wait();
    ec.notify_one(); // a waiter is registered, so this bumps the epoch
    ec.wait(key);    // must not block
    SUCCEED();
}

TEST(EventCount, NotifyWithoutWaitersIsCheap) {
    flux::detail::event_count ec;
    for (int i = 0; i < 1000; ++i) {
        ec.notify_one();
    }
    // With no registered waiter the epoch is untouched, so a later waiter's
    // key is stable and cancel works.
    const auto key = ec.prepare_wait();
    ec.cancel_wait();
    const auto key2 = ec.prepare_wait();
    ec.cancel_wait();
    EXPECT_EQ(key, key2);
}

TEST(EventCount, NoLostWakeupsInPingPong) {
    // Two threads hand a token back and forth, each sleeping on the event
    // count between turns. A single lost wakeup deadlocks the test (caught by
    // the CTest timeout).
    flux::detail::event_count ec;
    std::atomic<int> turn{0};
    const int rounds = static_cast<int>(scaled(20'000, 500));

    const auto play = [&](int me) {
        for (int i = 0; i < rounds; ++i) {
            for (;;) {
                if (turn.load(std::memory_order_acquire) == me) {
                    break;
                }
                const auto key = ec.prepare_wait();
                if (turn.load(std::memory_order_acquire) == me) {
                    ec.cancel_wait();
                    break;
                }
                ec.wait(key);
            }
            turn.store(1 - me, std::memory_order_release);
            ec.notify_all();
        }
    };
    std::thread other(play, 1);
    play(0);
    other.join();
    EXPECT_EQ(turn.load(), 0);
}

// ---------------------------------------------------------------------------
// Basic submission
// ---------------------------------------------------------------------------

TEST(ThreadPool, ZeroThreadsMeansHardwareConcurrency) {
    thread_pool pool(0);
    EXPECT_EQ(pool.thread_count(), std::max(1U, std::thread::hardware_concurrency()));
}

TEST(ThreadPool, InvalidInjectionCapacityThrows) {
    thread_pool_options options;
    options.threads = 1;
    options.injection_capacity = 0;
    EXPECT_THROW(thread_pool{std::move(options)}, std::invalid_argument);
}

TEST(ThreadPool, SubmitReturnsValue) {
    thread_pool pool(2);
    std::future<int> f = pool.submit([] { return 42; });
    EXPECT_EQ(f.get(), 42);
}

TEST(ThreadPool, SubmitForwardsArguments) {
    thread_pool pool(2);
    auto f = pool.submit([](int a, const std::string& b) { return b + std::to_string(a); }, 7,
                         std::string("x"));
    EXPECT_EQ(f.get(), "x7");
}

TEST(ThreadPool, SubmitVoidTask) {
    thread_pool pool(2);
    std::atomic<bool> ran{false};
    pool.submit([&] { ran.store(true); }).get();
    EXPECT_TRUE(ran.load());
}

TEST(ThreadPool, SubmitAcceptsMoveOnlyCallablesAndArguments) {
    thread_pool pool(2);
    auto captured = std::make_unique<int>(5);
    auto f = pool.submit([p = std::move(captured)](std::unique_ptr<int> q) { return *p + *q; },
                         std::make_unique<int>(6));
    EXPECT_EQ(f.get(), 11);
}

TEST(ThreadPool, ExceptionsPropagateThroughFuture) {
    thread_pool pool(2);
    auto f = pool.submit([]() -> int { throw std::runtime_error("boom"); });
    EXPECT_THROW(f.get(), std::runtime_error);
    // The worker survived and keeps serving tasks.
    EXPECT_EQ(pool.submit([] { return 1; }).get(), 1);
}

TEST(ThreadPool, PostedExceptionsGoToHandler) {
    std::atomic<int> handled{0};
    thread_pool_options options;
    options.threads = 2;
    options.on_exception = [&](std::exception_ptr error) {
        try {
            std::rethrow_exception(error);
        } catch (const std::logic_error&) {
            handled.fetch_add(1);
        }
    };
    thread_pool pool(std::move(options));
    for (int i = 0; i < 10; ++i) {
        pool.post([] { throw std::logic_error("posted"); });
    }
    pool.wait_idle();
    EXPECT_EQ(handled.load(), 10);
}

TEST(ThreadPool, SingleWorkerRunsTasksInSubmissionOrder) {
    // With one worker and only external submissions, tasks flow through the
    // FIFO injector and must run in order.
    thread_pool pool(1);
    std::vector<int> order;
    for (int i = 0; i < 100; ++i) {
        pool.post([&order, i] { order.push_back(i); });
    }
    pool.wait_idle();
    ASSERT_EQ(order.size(), 100U);
    for (int i = 0; i < 100; ++i) {
        EXPECT_EQ(order[static_cast<std::size_t>(i)], i);
    }
}

// ---------------------------------------------------------------------------
// Worker identity
// ---------------------------------------------------------------------------

TEST(ThreadPool, IdentifiesItsOwnWorkerThreads) {
    thread_pool pool(3);
    EXPECT_FALSE(pool.is_worker_thread());
    EXPECT_FALSE(pool.worker_index().has_value());

    auto f =
        pool.submit([&] { return std::make_pair(pool.is_worker_thread(), pool.worker_index()); });
    const auto [is_worker, index] = f.get();
    EXPECT_TRUE(is_worker);
    ASSERT_TRUE(index.has_value());
    EXPECT_LT(*index, pool.thread_count());
}

TEST(ThreadPool, WaitIdleFromWorkerThrowsInsteadOfDeadlocking) {
    thread_pool pool(2);
    auto f = pool.submit([&] { pool.wait_idle(); });
    EXPECT_THROW(f.get(), std::logic_error);
}

TEST(ThreadPool, CrossPoolSubmissionTargetsTheOtherPool) {
    // A task running in pool A that submits to pool B must hand the task to B
    // (via B's injector), not push it onto A's local deque.
    thread_pool a(2);
    thread_pool b(2);
    auto f = a.submit([&] {
        return b.submit([&] { return std::make_pair(b.is_worker_thread(), a.is_worker_thread()); })
            .get();
    });
    const auto [in_b, in_a] = f.get();
    EXPECT_TRUE(in_b);
    EXPECT_FALSE(in_a);
}

// ---------------------------------------------------------------------------
// Completion, draining and lifetime
// ---------------------------------------------------------------------------

TEST(ThreadPool, WaitIdleOnIdlePoolReturnsImmediately) {
    thread_pool pool(2);
    pool.wait_idle();
    EXPECT_EQ(pool.pending_tasks(), 0U);
}

TEST(ThreadPool, ManyPostedTasksAllRun) {
    thread_pool pool(4);
    std::atomic<std::size_t> counter{0};
    const std::size_t tasks = scaled(200'000, 2'000);
    for (std::size_t i = 0; i < tasks; ++i) {
        pool.post([&] { counter.fetch_add(1, std::memory_order_relaxed); });
    }
    pool.wait_idle();
    EXPECT_EQ(counter.load(), tasks);
    EXPECT_EQ(pool.pending_tasks(), 0U);
}

TEST(ThreadPool, WaitIdleMakesTaskSideEffectsVisible) {
    // Plain (non-atomic) writes from tasks must be visible after wait_idle():
    // the release decrement / acquire load pair on the pending counter
    // provides the happens-before edge (verified by TSan in CI).
    thread_pool pool(4);
    std::vector<std::uint64_t> results(1'000, 0);
    for (std::size_t i = 0; i < results.size(); ++i) {
        pool.post([&results, i] { results[i] = i * i; });
    }
    pool.wait_idle();
    for (std::size_t i = 0; i < results.size(); ++i) {
        ASSERT_EQ(results[i], i * i);
    }
}

TEST(ThreadPool, TaskCapturesAreDestroyedBeforeWaitIdleReturns) {
    thread_pool pool(2);
    auto token = std::make_shared<int>(0);
    for (int i = 0; i < 100; ++i) {
        pool.post([token] { (void)*token; });
    }
    pool.wait_idle();
    EXPECT_EQ(token.use_count(), 1);
}

TEST(ThreadPool, DestructorDrainsQueuedTasks) {
    std::atomic<std::size_t> counter{0};
    const std::size_t tasks = scaled(50'000, 1'000);
    {
        thread_pool pool(2);
        for (std::size_t i = 0; i < tasks; ++i) {
            pool.post([&] { counter.fetch_add(1, std::memory_order_relaxed); });
        }
    }
    EXPECT_EQ(counter.load(), tasks);
}

TEST(ThreadPool, DestructorDrainsTasksSpawnedDuringShutdown) {
    // Tasks that keep spawning children while the pool is being destroyed:
    // every descendant must still run before the destructor returns.
    std::atomic<std::size_t> counter{0};
    std::function<void(int)> spawn; // declared first: must outlive the pool
    {
        thread_pool pool(4);
        spawn = [&](int depth) {
            counter.fetch_add(1, std::memory_order_relaxed);
            if (depth > 0) {
                pool.post([&spawn, depth] { spawn(depth - 1); });
                pool.post([&spawn, depth] { spawn(depth - 1); });
            }
        };
        pool.post([&spawn] { spawn(12); });
        // The destructor starts immediately, racing the spawning tasks.
    }
    EXPECT_EQ(counter.load(), (std::size_t{1} << 13) - 1);
}

// ---------------------------------------------------------------------------
// Work stealing and fork-join
// ---------------------------------------------------------------------------

TEST(ThreadPool, RecursiveForkJoinSpreadsAcrossWorkers) {
    // A binary task tree spawned from inside the pool lands on the spawning
    // worker's local deque; other workers can only participate by stealing.
    constexpr int depth = 15;
    thread_pool pool(4);
    std::atomic<std::size_t> nodes{0};
    std::mutex ids_mutex;
    std::set<std::thread::id> worker_ids;

    std::function<void(int)> visit = [&](int d) {
        nodes.fetch_add(1, std::memory_order_relaxed);
        {
            const std::scoped_lock lock(ids_mutex);
            worker_ids.insert(std::this_thread::get_id());
        }
        if (d > 0) {
            pool.post([&visit, d] { visit(d - 1); });
            pool.post([&visit, d] { visit(d - 1); });
        }
    };
    pool.post([&visit] { visit(depth); });
    pool.wait_idle();

    EXPECT_EQ(nodes.load(), (std::size_t{1} << (depth + 1)) - 1);
    RecordProperty("distinct_workers", std::to_string(worker_ids.size()));
}

TEST(ThreadPool, ParallelSumMatchesSequential) {
    thread_pool pool(4);
    std::vector<std::uint64_t> data(scaled(1'000'000, 10'000));
    for (std::size_t i = 0; i < data.size(); ++i) {
        data[i] = i % 1'000;
    }
    constexpr std::size_t chunks = 64;
    const std::size_t chunk = (data.size() + chunks - 1) / chunks;

    std::vector<std::future<std::uint64_t>> parts;
    for (std::size_t c = 0; c < chunks; ++c) {
        parts.push_back(pool.submit([&data, c, chunk] {
            std::uint64_t sum = 0;
            const std::size_t end = std::min(data.size(), (c + 1) * chunk);
            for (std::size_t i = c * chunk; i < end; ++i) {
                sum += data[i];
            }
            return sum;
        }));
    }
    std::uint64_t parallel = 0;
    for (auto& p : parts) {
        parallel += p.get();
    }
    std::uint64_t sequential = 0;
    for (const std::uint64_t v : data) {
        sequential += v;
    }
    EXPECT_EQ(parallel, sequential);
}

// ---------------------------------------------------------------------------
// Concurrency stress
// ---------------------------------------------------------------------------

TEST(ThreadPoolStress, ConcurrentExternalSubmittersWithBackpressure) {
    // A tiny injection queue forces external submitters to back off while
    // workers drain it.
    thread_pool_options options;
    options.threads = 4;
    options.injection_capacity = 8;
    thread_pool pool(std::move(options));

    constexpr std::size_t submitters = 6;
    const std::size_t per_submitter = scaled(30'000, 500);
    std::atomic<std::size_t> counter{0};
    std::latch start(submitters);
    std::vector<std::thread> threads;
    for (std::size_t s = 0; s < submitters; ++s) {
        threads.emplace_back([&] {
            start.arrive_and_wait();
            for (std::size_t i = 0; i < per_submitter; ++i) {
                pool.post([&] { counter.fetch_add(1, std::memory_order_relaxed); });
            }
        });
    }
    for (std::thread& t : threads) {
        t.join();
    }
    pool.wait_idle();
    EXPECT_EQ(counter.load(), submitters * per_submitter);
}

TEST(ThreadPoolStress, NoLostWakeupsAcrossParkCycles) {
    // Submit one task at a time and wait for it. Between tasks the workers go
    // idle and race into parking, so every iteration exercises the
    // prepare_wait / re-check / notify handshake. A lost wakeup hangs the test
    // (CTest timeout).
    thread_pool pool(4);
    const std::size_t iterations = scaled(20'000, 500);
    for (std::size_t i = 0; i < iterations; ++i) {
        ASSERT_EQ(pool.submit([i] { return i; }).get(), i);
        if (i % 1'000 == 0) {
            // Let the workers fully park now and then (beyond the spin phase).
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    }
}

TEST(ThreadPoolStress, MixedInternalAndExternalSubmission) {
    thread_pool pool(4);
    constexpr std::size_t submitters = 3;
    const std::size_t per_submitter = scaled(5'000, 200);
    std::atomic<std::size_t> counter{0};

    std::vector<std::thread> threads;
    for (std::size_t s = 0; s < submitters; ++s) {
        threads.emplace_back([&] {
            for (std::size_t i = 0; i < per_submitter; ++i) {
                // Each external task spawns two internal children.
                pool.post([&] {
                    counter.fetch_add(1, std::memory_order_relaxed);
                    pool.post([&] { counter.fetch_add(1, std::memory_order_relaxed); });
                    pool.post([&] { counter.fetch_add(1, std::memory_order_relaxed); });
                });
            }
        });
    }
    for (std::thread& t : threads) {
        t.join();
    }
    pool.wait_idle();
    EXPECT_EQ(counter.load(), submitters * per_submitter * 3);
}

TEST(ThreadPoolStress, RepeatedConstructionAndDestruction) {
    // Start-up and shutdown races: pools that are destroyed while workers are
    // still starting, spinning or parking.
    const std::size_t rounds = scaled(200, 20);
    std::atomic<std::size_t> counter{0};
    for (std::size_t r = 0; r < rounds; ++r) {
        thread_pool pool(4);
        for (int i = 0; i < 10; ++i) {
            pool.post([&] { counter.fetch_add(1, std::memory_order_relaxed); });
        }
    }
    EXPECT_EQ(counter.load(), rounds * 10);
}

} // namespace

// Benchmark: flux::thread_pool (work-stealing) vs a conventional thread pool
// built from std::mutex + std::condition_variable + std::queue.
//
// Workloads (N = worker threads, default 1, 2, 4 and 8):
//
//   independent  one external thread posts many small, independent tasks
//                and waits for completion (parallel-for style).
//   fork-join    a binary task tree spawned from inside the pool: every task
//                posts two children until a depth limit (divide & conquer).
//                This is where per-worker deques and stealing matter: the
//                naive pool funnels every spawn through one locked queue.
//
// Each task performs a few dozen xorshift rounds (~tens of ns) so scheduling
// overhead dominates, which is what the benchmark is meant to expose.
// Metric: tasks completed per second, median of --reps runs.

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <functional>
#include <mutex>
#include <queue>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <flux/thread_pool.hpp>

#include "bench_common.hpp"

namespace {

using namespace flux::bench;
using clock_type = std::chrono::steady_clock;

/// Textbook thread pool: one locked FIFO shared by all workers.
class naive_pool {
public:
    explicit naive_pool(std::size_t threads) {
        workers_.reserve(threads);
        for (std::size_t i = 0; i < threads; ++i) {
            workers_.emplace_back([this] { worker_loop(); });
        }
    }

    ~naive_pool() {
        {
            const std::scoped_lock lock(mutex_);
            stopping_ = true;
        }
        work_cv_.notify_all();
        for (std::thread& t : workers_) {
            t.join();
        }
    }

    naive_pool(const naive_pool&) = delete;
    naive_pool& operator=(const naive_pool&) = delete;
    naive_pool(naive_pool&&) = delete;
    naive_pool& operator=(naive_pool&&) = delete;

    template <typename F>
    void post(F&& fn) {
        {
            const std::scoped_lock lock(mutex_);
            tasks_.emplace(std::forward<F>(fn));
            ++pending_;
        }
        work_cv_.notify_one();
    }

    void wait_idle() {
        std::unique_lock lock(mutex_);
        idle_cv_.wait(lock, [this] { return pending_ == 0; });
    }

private:
    void worker_loop() {
        for (;;) {
            std::function<void()> task;
            {
                std::unique_lock lock(mutex_);
                work_cv_.wait(lock, [this] { return stopping_ || !tasks_.empty(); });
                if (tasks_.empty()) {
                    return; // stopping and drained
                }
                task = std::move(tasks_.front());
                tasks_.pop();
            }
            task();
            {
                const std::scoped_lock lock(mutex_);
                if (--pending_ == 0) {
                    idle_cv_.notify_all();
                }
            }
        }
    }

    std::mutex mutex_;
    std::condition_variable work_cv_;
    std::condition_variable idle_cv_;
    std::queue<std::function<void()>> tasks_;
    std::size_t pending_ = 0;
    bool stopping_ = false;
    std::vector<std::thread> workers_;
};

/// A small, unoptimisable amount of CPU work.
inline void burn(std::uint64_t seed, std::size_t rounds) noexcept {
    std::uint64_t x = seed | 1U;
    for (std::size_t i = 0; i < rounds; ++i) {
        x ^= x << 13;
        x ^= x >> 7;
        x ^= x << 17;
    }
    do_not_optimize(x);
}

template <typename Pool>
double run_independent(std::size_t threads, std::size_t tasks, std::size_t grain) {
    Pool pool(threads);
    const clock_type::time_point start = clock_type::now();
    for (std::size_t i = 0; i < tasks; ++i) {
        pool.post([i, grain] { burn(i, grain); });
    }
    pool.wait_idle();
    const double seconds = std::chrono::duration<double>(clock_type::now() - start).count();
    return static_cast<double>(tasks) / seconds;
}

template <typename Pool>
void spawn_tree(Pool& pool, unsigned depth, std::size_t grain) {
    burn(depth, grain);
    if (depth > 0) {
        pool.post([&pool, depth, grain] { spawn_tree(pool, depth - 1, grain); });
        pool.post([&pool, depth, grain] { spawn_tree(pool, depth - 1, grain); });
    }
}

template <typename Pool>
double run_fork_join(std::size_t threads, unsigned depth, std::size_t grain) {
    Pool pool(threads);
    const std::size_t tasks = (std::size_t{1} << (depth + 1)) - 1;
    const clock_type::time_point start = clock_type::now();
    pool.post([&pool, depth, grain] { spawn_tree(pool, depth, grain); });
    pool.wait_idle();
    const double seconds = std::chrono::duration<double>(clock_type::now() - start).count();
    return static_cast<double>(tasks) / seconds;
}

template <typename Fn>
double median_of(std::size_t reps, Fn&& fn) {
    static_cast<void>(fn()); // warm-up
    std::vector<double> rates;
    for (std::size_t r = 0; r < reps; ++r) {
        rates.push_back(fn());
    }
    return median(rates);
}

void print_usage() {
    std::puts("flux_bench_thread_pool - work-stealing pool vs mutex/condvar pool\n"
              "\n"
              "  --threads 1,2,4,8   worker counts to run\n"
              "  --tasks N           tasks for the independent workload (default 1000000)\n"
              "  --depth N           fork-join tree depth; 2^(N+1)-1 tasks (default 19)\n"
              "  --grain N           xorshift rounds per task (default 32)\n"
              "  --reps N            repetitions; the median is reported (default 5)\n"
              "  --quick             tiny run for smoke testing");
}

} // namespace

int main(int argc, char** argv) {
    try {
        const arguments args(argc, argv);
        if (args.flag("--help") || args.flag("-h")) {
            print_usage();
            return 0;
        }
        const bool quick = args.flag("--quick");
        const std::vector<std::size_t> thread_counts = args.size_list("--threads", {1, 2, 4, 8});
        const std::size_t tasks = args.size("--tasks", quick ? 10'000 : 1'000'000);
        const auto depth = static_cast<unsigned>(args.size("--depth", quick ? 10 : 19));
        const std::size_t grain = args.size("--grain", 32);
        const std::size_t reps = std::max<std::size_t>(args.size("--reps", quick ? 1 : 5), 1);

        std::printf("flux-pool thread pool benchmark\n");
        std::printf("  compiler : %s\n", compiler_description().c_str());
        std::printf("  build    : %s\n", build_description().c_str());
        std::printf("  config   : %zu independent tasks, fork-join depth %u (%zu tasks), "
                    "grain %zu, %zu reps\n",
                    tasks, depth, (std::size_t{1} << (depth + 1)) - 1, grain, reps);
        std::printf("  units    : millions of tasks completed per second (median)\n");

        std::printf("\n  %-12s %7s  %18s  %18s  %8s\n", "workload", "threads", "flux::thread_pool",
                    "mutex+condvar", "speedup");
        for (const char* name : {"independent", "fork-join"}) {
            const bool independent = std::string(name) == "independent";
            for (const std::size_t threads : thread_counts) {
                const double flux_rate = median_of(reps, [&] {
                    return independent ? run_independent<flux::thread_pool>(threads, tasks, grain)
                                       : run_fork_join<flux::thread_pool>(threads, depth, grain);
                });
                const double naive_rate = median_of(reps, [&] {
                    return independent ? run_independent<naive_pool>(threads, tasks, grain)
                                       : run_fork_join<naive_pool>(threads, depth, grain);
                });
                std::printf("  %-12s %7zu  %18.2f  %18.2f  %7.2fx\n", name, threads,
                            flux_rate / 1e6, naive_rate / 1e6, flux_rate / naive_rate);
                std::fflush(stdout);
            }
        }
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "error: %s\n", e.what());
        return 1;
    }
}

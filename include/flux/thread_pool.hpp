// flux-pool: header-only lock-free MPMC ring buffer and work-stealing thread pool.
//
// thread_pool.hpp - work-stealing thread pool built on flux::mpmc_queue and
// flux::work_stealing_deque.
//
// Architecture
// ------------
//
//            external threads                        worker threads
//     submit()/post() ─────────┐            ┌──────────────────────────────┐
//                              ▼            │  worker 0 ... worker N-1     │
//               ┌───────────────────────┐   │  ┌────────────────────────┐  │
//               │ injector: mpmc_queue  │──►│  │ local Chase-Lev deque  │  │
//               │ (bounded, lock-free)  │   │  │  push/pop bottom: LIFO │  │
//               └───────────────────────┘   │  │  steal top:       FIFO │  │
//                                           │  └────────────────────────┘  │
//                                           └──────────────────────────────┘
//
//   * Tasks submitted from *outside* the pool go to the shared, bounded MPMC
//     injection queue. When it is full, submitters back off (backpressure).
//   * Tasks submitted from *inside* a worker (fork-join style) go to that
//     worker's own deque. LIFO execution keeps hot data in that core's cache.
//   * A worker looks for work in this order: its own deque, the injector,
//     then steals from a random victim's deque (oldest task first, which in
//     divide-and-conquer workloads is the largest chunk). Every
//     `injector_check_interval` tasks it checks the injector first so external
//     submissions cannot be starved by a worker that keeps refilling its deque.
//   * A worker that finds nothing spins briefly (exponential backoff), then
//     parks on an event_count (futex-backed std::atomic::wait). Submitters wake
//     one sleeper per task; when nobody sleeps that costs a fence and a load.
//
// Shutdown: the destructor lets the workers drain every queued task (including
// tasks spawned while draining), then joins them.
#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <future>
#include <memory>
#include <optional>
#include <stdexcept>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include <flux/backoff.hpp>
#include <flux/config.hpp>
#include <flux/detail/event_count.hpp>
#include <flux/mpmc_queue.hpp>
#include <flux/work_stealing_deque.hpp>

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324) // structure was padded due to alignment specifier
#endif

namespace flux {

namespace detail {

/// Type-erased, heap-allocated unit of work. Queues store raw `task*`
/// (trivially copyable, lock-free atomics); ownership is re-established with
/// std::unique_ptr as soon as a worker dequeues one.
class task {
public:
    task() = default;
    task(const task&) = delete;
    task& operator=(const task&) = delete;
    task(task&&) = delete;
    task& operator=(task&&) = delete;
    virtual ~task() = default;

    virtual void run() = 0;
};

template <typename F>
class task_impl final : public task {
public:
    template <typename G>
    explicit task_impl(G&& fn)
        : fn_(std::forward<G>(fn)) {}

    void run() override { std::invoke(fn_); }

private:
    F fn_;
};

template <typename F>
std::unique_ptr<task> make_task(F&& fn) {
    return std::make_unique<task_impl<std::decay_t<F>>>(std::forward<F>(fn));
}

} // namespace detail

/// Construction parameters for `thread_pool`.
struct thread_pool_options {
    /// Number of worker threads; 0 selects std::thread::hardware_concurrency().
    std::size_t threads = 0;
    /// Slots in the shared injection queue used by external submitters.
    std::size_t injection_capacity = 4096;
    /// Initial capacity of each worker's (growable) local deque.
    std::size_t local_capacity = 256;
    /// Invoked on the worker thread with the exception thrown by a post()ed
    /// task. submit()ted tasks never reach it: their exceptions are delivered
    /// through the returned future. If empty, an escaping exception calls
    /// std::terminate(), mirroring std::thread.
    std::function<void(std::exception_ptr)> on_exception;
};

/// Work-stealing thread pool.
///
/// Thread-safety: submit(), post(), wait_idle() and the observers may be
/// called concurrently from any thread. The destructor must not run
/// concurrently with external submissions (tasks already running in the pool
/// may keep submitting; that work is drained before the destructor returns).
///
/// Blocking on a future *inside* a pool task can deadlock if every worker
/// ends up waiting; structure fork-join work with post() + counters, or wait
/// from outside the pool.
class thread_pool {
public:
    /// Creates a pool with `threads` workers (0 = hardware concurrency).
    explicit thread_pool(std::size_t threads = 0)
        : thread_pool(thread_pool_options{threads, 4096, 256, {}}) {}

    /// \throws std::invalid_argument if `options.injection_capacity` is zero.
    /// \throws std::system_error if a worker thread cannot be started.
    explicit thread_pool(thread_pool_options options)
        : injector_(options.injection_capacity)
        , on_exception_(std::move(options.on_exception)) {
        const std::size_t count = options.threads != 0
                                      ? options.threads
                                      : std::max(1U, std::thread::hardware_concurrency());

        // Build every worker before starting any thread, so the vector is never
        // mutated while workers iterate over it to pick steal victims.
        workers_.reserve(count);
        for (std::size_t i = 0; i < count; ++i) {
            workers_.push_back(std::make_unique<worker>(i, options.local_capacity));
        }

        try {
            for (std::size_t i = 0; i < count; ++i) {
                workers_[i]->thread = std::thread([this, i] { worker_main(i); });
            }
        } catch (...) {
            shutdown();
            throw;
        }
    }

    /// Runs every queued task to completion, then joins the workers.
    ~thread_pool() { shutdown(); }

    thread_pool(const thread_pool&) = delete;
    thread_pool& operator=(const thread_pool&) = delete;
    thread_pool(thread_pool&&) = delete;
    thread_pool& operator=(thread_pool&&) = delete;

    /// Schedules `fn(args...)` and returns a future for its result. Arguments
    /// are decay-copied (or moved) into the task, as with std::thread.
    /// Exceptions thrown by `fn` are stored in the future.
    template <typename F, typename... Args>
        requires std::invocable<std::decay_t<F>, std::decay_t<Args>...>
    [[nodiscard]] auto submit(F&& fn, Args&&... args)
        -> std::future<std::invoke_result_t<std::decay_t<F>, std::decay_t<Args>...>> {
        using result_type = std::invoke_result_t<std::decay_t<F>, std::decay_t<Args>...>;

        std::packaged_task<result_type()> job(
            [f = std::forward<F>(fn), ... a = std::forward<Args>(args)]() mutable -> result_type {
                return std::invoke(std::move(f), std::move(a)...);
            });
        std::future<result_type> result = job.get_future();
        schedule(detail::make_task(std::move(job)));
        return result;
    }

    /// Schedules `fn()` without a future (fire-and-forget; cheaper than
    /// submit()). An exception escaping `fn` goes to
    /// thread_pool_options::on_exception, or std::terminate() if unset.
    template <typename F>
        requires std::invocable<std::decay_t<F>&>
    void post(F&& fn) {
        schedule(detail::make_task(std::forward<F>(fn)));
    }

    /// Blocks until no scheduled task is pending or running. Tasks submitted
    /// concurrently with the call may or may not be waited for.
    /// \throws std::logic_error if called from one of this pool's workers
    ///         (which would wait for itself forever).
    void wait_idle() const {
        if (is_worker_thread()) {
            throw std::logic_error("flux::thread_pool::wait_idle called from a worker thread");
        }
        // acquire: pairs with the release decrement in run(), so once we see
        // zero, every completed task's side effects are visible to the caller.
        std::size_t pending = pending_.load(std::memory_order_acquire);
        while (pending != 0) {
            pending_.wait(pending, std::memory_order_acquire);
            pending = pending_.load(std::memory_order_acquire);
        }
    }

    /// Number of worker threads.
    [[nodiscard]] std::size_t thread_count() const noexcept { return workers_.size(); }

    /// Scheduled tasks not yet finished (snapshot).
    [[nodiscard]] std::size_t pending_tasks() const noexcept {
        // relaxed: informational snapshot only.
        return pending_.load(std::memory_order_relaxed);
    }

    /// True if the calling thread is one of this pool's workers.
    [[nodiscard]] bool is_worker_thread() const noexcept { return current().pool == this; }

    /// Index in [0, thread_count()) of the calling worker thread, or nullopt
    /// if the caller is not a worker of this pool.
    [[nodiscard]] std::optional<std::size_t> worker_index() const noexcept {
        const context& ctx = current();
        if (ctx.pool != this) {
            return std::nullopt;
        }
        return ctx.index;
    }

private:
    /// Every this many tasks a worker polls the injector before its own deque.
    static constexpr std::uint32_t injector_check_interval = 61;

    /// Per-worker state. Aligned to a cache line so one worker's bookkeeping
    /// (tick counter, RNG state) never shares a line with its neighbour's.
    struct alignas(cache_line_size) worker {
        worker(std::size_t idx, std::size_t local_capacity)
            : deque(local_capacity)
            , index(idx)
            , rng_state(0x9E3779B97F4A7C15ULL * (idx + 1)) {}

        work_stealing_deque<detail::task*> deque;
        std::thread thread;
        const std::size_t index;
        std::uint64_t rng_state; // xorshift64 state for victim selection
        std::uint32_t tick = 0;
    };

    /// Identifies the pool (if any) that owns the current thread.
    struct context {
        const thread_pool* pool = nullptr;
        std::size_t index = 0;
    };

    static context& current() noexcept {
        static thread_local context ctx;
        return ctx;
    }

    /// Publishes a task: local deque if called from one of our workers,
    /// otherwise the shared injector. Wakes a sleeping worker.
    void schedule(std::unique_ptr<detail::task> job) {
        // relaxed: the increment is sequenced before the push below, and the
        // push (release) happens-before the pop (acquire) that eventually
        // leads to the matching decrement - so the counter can never be
        // observed lower than the number of unfinished scheduled tasks.
        pending_.fetch_add(1, std::memory_order_relaxed);

        detail::task* raw = job.get();
        const context& ctx = current();
        try {
            if (ctx.pool == this) {
                workers_[ctx.index]->deque.push(raw); // may grow -> std::bad_alloc
            } else {
                injector_.push(raw); // spins (backpressure) while the queue is full
            }
        } catch (...) {
            // relaxed: the task was never published, so nobody else saw it.
            pending_.fetch_sub(1, std::memory_order_relaxed);
            throw;
        }
        static_cast<void>(job.release()); // ownership now lives in the queue

        sleepers_.notify_one();
    }

    void worker_main(std::size_t index) {
        current() = context{this, index};
        worker& self = *workers_[index];

        for (;;) {
            if (detail::task* job = find_task(self)) {
                run(job);
                continue;
            }

            // Nothing found: spin with growing pauses, re-scanning each round.
            // Most gaps between tasks are short, so this avoids the latency
            // and system-call cost of parking.
            backoff bo;
            detail::task* job = nullptr;
            while (job == nullptr && !bo.is_completed()) {
                bo.snooze();
                job = find_task(self);
            }
            if (job != nullptr) {
                run(job);
                continue;
            }

            // Park. Register as a sleeper *before* the final re-scan; see
            // event_count for why this cannot lose a wakeup.
            const detail::event_count::key_type key = sleepers_.prepare_wait();
            if ((job = find_task(self)) != nullptr) {
                sleepers_.cancel_wait();
                run(job);
                continue;
            }
            // acquire: pairs with the store in shutdown(); also covered by the
            // event_count fences, which order it against the notify_all().
            if (stopping_.load(std::memory_order_acquire)) {
                // Every queue looked empty after shutdown began. External
                // submissions have ended (destructor precondition) and any task
                // still running elsewhere only pushes to its own worker's deque,
                // which that worker drains before it exits. Safe to leave.
                sleepers_.cancel_wait();
                return;
            }
            sleepers_.wait(key);
        }
    }

    detail::task* find_task(worker& self) noexcept {
        if (++self.tick % injector_check_interval == 0) {
            if (const std::optional<detail::task*> job = injector_.try_pop()) {
                return *job;
            }
        }
        if (const std::optional<detail::task*> job = self.deque.pop()) {
            return *job;
        }
        if (const std::optional<detail::task*> job = injector_.try_pop()) {
            return *job;
        }
        return steal(self);
    }

    detail::task* steal(worker& self) noexcept {
        const std::size_t count = workers_.size();
        if (count < 2) {
            return nullptr;
        }
        // xorshift64: cheap per-worker randomness spreads thieves across
        // victims instead of having all of them hammer worker 0 first.
        std::uint64_t x = self.rng_state;
        x ^= x << 13;
        x ^= x >> 7;
        x ^= x << 17;
        self.rng_state = x;

        const std::size_t start = static_cast<std::size_t>(x % count);
        for (std::size_t i = 0; i < count; ++i) {
            const std::size_t victim = (start + i) % count;
            if (victim == self.index) {
                continue;
            }
            if (const std::optional<detail::task*> job = workers_[victim]->deque.steal()) {
                return *job;
            }
        }
        return nullptr;
    }

    void run(detail::task* raw) noexcept {
        {
            std::unique_ptr<detail::task> job(raw);
            try {
                job->run();
            } catch (...) {
                report_exception(std::current_exception());
            }
            // The task (and everything it captured) is destroyed here, before
            // the decrement, so wait_idle() returning implies captures are gone.
        }
        // release: publishes this task's side effects to a wait_idle() caller
        // that acquires the counter. RMWs extend the release sequence, so the
        // final decrement to zero carries every earlier task's effects too.
        if (pending_.fetch_sub(1, std::memory_order_release) == 1) {
            pending_.notify_all();
        }
    }

    void report_exception(std::exception_ptr error) const noexcept {
        if (on_exception_) {
            try {
                on_exception_(std::move(error));
                return;
            } catch (...) {
                // A throwing handler leaves nowhere to report to.
            }
        }
        std::terminate();
    }

    void shutdown() noexcept {
        // release: pairs with the acquire load in worker_main(). The
        // notify_all() fence orders this store before the sleeper check.
        stopping_.store(true, std::memory_order_release);
        sleepers_.notify_all();
        for (const std::unique_ptr<worker>& w : workers_) {
            if (w->thread.joinable()) {
                w->thread.join();
            }
        }
        // Only reachable with leftovers if a constructor failed part-way.
        while (const std::optional<detail::task*> job = injector_.try_pop()) {
            std::unique_ptr<detail::task> discard(*job);
        }
    }

    // Shared, contended state each on its own cache line.
    mpmc_queue<detail::task*> injector_;
    std::vector<std::unique_ptr<worker>> workers_;
    detail::event_count sleepers_;
    alignas(cache_line_size) std::atomic<std::size_t> pending_{0};
    alignas(cache_line_size) std::atomic<bool> stopping_{false};
    std::function<void(std::exception_ptr)> on_exception_;
};

} // namespace flux

#if defined(_MSC_VER)
#pragma warning(pop)
#endif

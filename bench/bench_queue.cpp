// Benchmark: flux::mpmc_queue (lock-free) vs std::mutex + std::queue.
//
// Workloads (N = thread count, default 1, 2, 4 and 8):
//
//   balanced  N threads, each repeatedly does push() then pop(). Every thread
//             contends on both ends of the queue: the worst case for a
//             mutex and the most CAS-heavy case for the lock-free queue.
//   split     N/2 dedicated producers and N/2 dedicated consumers (N >= 2),
//             the classic pipeline hand-off.
//
// Metrics:
//
//   throughput  total queue operations (every push and every pop counts as
//               one) divided by wall-clock time from the moment all threads
//               are released to the moment the last one finishes. Median of
//               --reps runs, after one warm-up run.
//   latency     a separate run in which every individual push()/pop() call
//               is timed with the CPU time-stamp counter; p50/p99/p99.9 over
//               all operations of all threads. Blocking calls include the
//               time spent waiting for space/data, which is exactly what a
//               caller experiences.
//
// Both queues are driven by the same code and the same retry/backoff policy;
// only the queue implementation differs.

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#include <flux/mpmc_queue.hpp>

#include "bench_common.hpp"
#include "locked_queue.hpp"

namespace {

using namespace flux::bench;
using clock_type = std::chrono::steady_clock;

enum class workload { balanced, split };

const char* workload_name(workload w) {
    return w == workload::balanced ? "balanced" : "split";
}

struct run_config {
    workload kind = workload::balanced;
    std::size_t threads = 1;
    std::size_t ops_per_thread = 0;
    std::size_t capacity = 1024;
    bool pin = false;
    bool record_latency = false;
};

struct run_output {
    double seconds = 0.0;
    std::size_t total_ops = 0;
    std::vector<std::uint64_t> latency_ticks;
};

template <typename Queue>
run_output run_once(const run_config& cfg) {
    Queue queue(cfg.capacity);
    start_gate gate(cfg.threads);
    std::vector<std::vector<std::uint64_t>> samples(cfg.threads);
    std::vector<clock_type::time_point> finished(cfg.threads);
    const std::size_t producers = cfg.threads / 2;

    const auto body = [&](std::size_t index) {
        if (cfg.pin) {
            static_cast<void>(pin_current_thread(index));
        }
        std::vector<std::uint64_t>& local = samples[index];
        if (cfg.record_latency) {
            local.reserve(cfg.kind == workload::balanced ? cfg.ops_per_thread * 2
                                                         : cfg.ops_per_thread);
        }
        std::uint64_t checksum = 0;
        gate.arrive_and_wait();

        if (cfg.kind == workload::balanced) {
            for (std::uint64_t i = 0; i < cfg.ops_per_thread; ++i) {
                if (cfg.record_latency) {
                    std::uint64_t t0 = ticks_begin();
                    queue.push(i);
                    std::uint64_t t1 = ticks_end();
                    local.push_back(t1 - t0);
                    t0 = ticks_begin();
                    checksum += queue.pop();
                    t1 = ticks_end();
                    local.push_back(t1 - t0);
                } else {
                    queue.push(i);
                    checksum += queue.pop();
                }
            }
        } else if (index < producers) {
            for (std::uint64_t i = 0; i < cfg.ops_per_thread; ++i) {
                if (cfg.record_latency) {
                    const std::uint64_t t0 = ticks_begin();
                    queue.push(i);
                    const std::uint64_t t1 = ticks_end();
                    local.push_back(t1 - t0);
                } else {
                    queue.push(i);
                }
            }
        } else {
            for (std::uint64_t i = 0; i < cfg.ops_per_thread; ++i) {
                if (cfg.record_latency) {
                    const std::uint64_t t0 = ticks_begin();
                    checksum += queue.pop();
                    const std::uint64_t t1 = ticks_end();
                    local.push_back(t1 - t0);
                } else {
                    checksum += queue.pop();
                }
            }
        }
        finished[index] = clock_type::now();
        do_not_optimize(checksum);
    };

    std::vector<std::thread> threads;
    threads.reserve(cfg.threads);
    for (std::size_t t = 0; t < cfg.threads; ++t) {
        threads.emplace_back(body, t);
    }
    gate.open_when_ready();
    const clock_type::time_point start = clock_type::now();
    for (std::thread& t : threads) {
        t.join();
    }
    const clock_type::time_point end = *std::max_element(finished.begin(), finished.end());

    run_output out;
    out.seconds = std::chrono::duration<double>(end - start).count();
    out.total_ops = cfg.kind == workload::balanced ? cfg.threads * cfg.ops_per_thread * 2
                                                   : cfg.threads * cfg.ops_per_thread;
    if (cfg.record_latency) {
        for (std::vector<std::uint64_t>& s : samples) {
            out.latency_ticks.insert(out.latency_ticks.end(), s.begin(), s.end());
        }
    }
    return out;
}

struct measurement {
    double ops_per_sec_median = 0.0;
    double ops_per_sec_min = 0.0;
    double ops_per_sec_max = 0.0;
    latency_summary latency;
};

struct bench_settings {
    std::size_t ops = 0;
    std::size_t latency_ops = 0;
    std::size_t reps = 0;
    std::size_t capacity = 0;
    bool pin = false;
    double ns_per_tick = 1.0;
};

template <typename Queue>
measurement measure(workload kind, std::size_t threads, const bench_settings& s) {
    run_config cfg{kind, threads, std::max<std::size_t>(s.ops / 10, 1), s.capacity, s.pin, false};
    static_cast<void>(run_once<Queue>(cfg)); // warm-up: page in memory, spin up cores

    cfg.ops_per_thread = s.ops;
    std::vector<double> rates;
    for (std::size_t r = 0; r < s.reps; ++r) {
        const run_output out = run_once<Queue>(cfg);
        rates.push_back(static_cast<double>(out.total_ops) / out.seconds);
    }

    cfg.ops_per_thread = s.latency_ops;
    cfg.record_latency = true;
    run_output lat = run_once<Queue>(cfg);

    measurement m;
    m.ops_per_sec_median = median(rates);
    m.ops_per_sec_min = *std::min_element(rates.begin(), rates.end());
    m.ops_per_sec_max = *std::max_element(rates.begin(), rates.end());
    m.latency = summarize_latency(lat.latency_ticks, s.ns_per_tick);
    return m;
}

void print_row(std::size_t threads, const char* name, const measurement& m) {
    std::printf("  %7zu  %-22s %10.2f  [%7.2f - %7.2f]  %9.0f  %9.0f  %10.0f\n", threads, name,
                m.ops_per_sec_median / 1e6, m.ops_per_sec_min / 1e6, m.ops_per_sec_max / 1e6,
                m.latency.p50_ns, m.latency.p99_ns, m.latency.p999_ns);
}

void write_csv_row(std::ofstream& csv, workload kind, std::size_t threads, const char* name,
                   const measurement& m) {
    if (!csv.is_open()) {
        return;
    }
    csv << workload_name(kind) << ',' << threads << ',' << name << ',' << m.ops_per_sec_median
        << ',' << m.ops_per_sec_min << ',' << m.ops_per_sec_max << ',' << m.latency.p50_ns << ','
        << m.latency.p99_ns << ',' << m.latency.p999_ns << ',' << m.latency.max_ns << '\n';
}

void print_usage() {
    std::puts(
        "flux_bench_queue - lock-free MPMC queue vs std::mutex + std::queue\n"
        "\n"
        "  --threads 1,2,4,8      thread counts to run\n"
        "  --workloads balanced,split\n"
        "  --ops N                operations per thread for throughput runs (default 500000)\n"
        "  --latency-ops N        operations per thread for the latency run (default 200000)\n"
        "  --reps N               throughput repetitions; the median is reported (default 5)\n"
        "  --capacity N           queue capacity (default 1024)\n"
        "  --pin                  pin thread i to logical CPU i\n"
        "  --csv FILE             also write results as CSV\n"
        "  --quick                tiny run for smoke testing");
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

        bench_settings s;
        s.ops = args.size("--ops", quick ? 20'000 : 500'000);
        s.latency_ops = args.size("--latency-ops", quick ? 5'000 : 200'000);
        s.reps = std::max<std::size_t>(args.size("--reps", quick ? 1 : 5), 1);
        s.capacity = args.size("--capacity", 1024);
        s.pin = args.flag("--pin");
        const std::vector<std::size_t> thread_counts = args.size_list("--threads", {1, 2, 4, 8});
        const std::string workloads = args.text("--workloads", "balanced,split");
        const std::string csv_path = args.text("--csv", "");

        // Report the capacity both queues actually use (flux rounds up to a
        // power of two; the baseline is given the same bound).
        s.capacity = flux::mpmc_queue<std::uint64_t>(s.capacity).capacity();

        s.ns_per_tick = calibrate_ns_per_tick();
        const std::uint64_t overhead = timer_overhead_ticks();

        std::printf("flux-pool queue benchmark\n");
        std::printf("  compiler : %s\n", compiler_description().c_str());
        std::printf("  build    : %s\n", build_description().c_str());
        std::printf("  timer    : %s, %.3f ns/tick, overhead %.1f ns per sample\n",
                    FLUX_BENCH_HAS_TSC ? "rdtsc" : "steady_clock", s.ns_per_tick,
                    static_cast<double>(overhead) * s.ns_per_tick);
        std::printf("  config   : capacity %zu, %zu ops/thread x %zu reps (throughput), "
                    "%zu ops/thread (latency)%s\n",
                    s.capacity, s.ops, s.reps, s.latency_ops, s.pin ? ", pinned" : "");
        std::printf("  units    : throughput in millions of queue operations per second "
                    "(push and pop each count once)\n");

        std::ofstream csv;
        if (!csv_path.empty()) {
            csv.open(csv_path);
            csv << "workload,threads,queue,ops_per_sec_median,ops_per_sec_min,ops_per_sec_max,"
                   "p50_ns,p99_ns,p999_ns,max_ns\n";
        }

        for (const workload kind : {workload::balanced, workload::split}) {
            if (workloads.find(workload_name(kind)) == std::string::npos) {
                continue;
            }
            std::printf("\n== %s: %s\n", workload_name(kind),
                        kind == workload::balanced ? "every thread pushes then pops"
                                                   : "N/2 producers -> N/2 consumers");
            std::printf("  %7s  %-22s %10s  %19s  %9s  %9s  %10s\n", "threads", "queue", "Mops/s",
                        "[min - max]", "p50 ns", "p99 ns", "p99.9 ns");

            for (const std::size_t threads : thread_counts) {
                if (kind == workload::split && (threads < 2 || threads % 2 != 0)) {
                    continue;
                }
                const measurement lock_free =
                    measure<flux::mpmc_queue<std::uint64_t>>(kind, threads, s);
                const measurement locked = measure<locked_queue<std::uint64_t>>(kind, threads, s);

                print_row(threads, "flux::mpmc_queue", lock_free);
                print_row(threads, "std::mutex+std::queue", locked);
                std::printf("  %7s  %-22s %9.2fx  %19s  %8.2fx\n", "", "  -> lock-free speedup",
                            lock_free.ops_per_sec_median / locked.ops_per_sec_median, "",
                            locked.latency.p99_ns / std::max(lock_free.latency.p99_ns, 1.0));
                std::fflush(stdout);

                write_csv_row(csv, kind, threads, "flux::mpmc_queue", lock_free);
                write_csv_row(csv, kind, threads, "std::mutex+std::queue", locked);
            }
        }
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "error: %s\n", e.what());
        return 1;
    }
}

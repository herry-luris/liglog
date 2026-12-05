// Lightweight benchmark helpers, no external framework.
//
// Provides:
//   - Timer:            steady_clock wrapper
//   - do_not_optimize:  prevents the compiler from eliding a value
//   - run_bench:        single-threaded, `reps` samples, median ns/op
//   - run_bench_mt:     multi-threaded throughput, threads started before the
//                       timed region and released together by a spin barrier
//   - report_raw:       report a timing you measured yourself
//   - BENCH_CHECK:      a correctness check; failures are printed and make the
//                       process exit non-zero
//   - print_header / print_result: aligned console output (one row per
//                       scenario, same columns as the historical format so
//                       compare.sh keeps working)
//
// Command line (parsed by parse_args):
//   --reps N        measured repetitions per scenario (default 7)
//   --filter SUBSTR only run scenarios whose name contains SUBSTR
//   --json PATH     also write every result as JSON to PATH
//   --verbose       print min/percentile/stddev detail lines
//   -h, --help      usage
//
// A benchmark row is a *throughput* number: elapsed wall time divided by the
// number of operations. For the multi-threaded rows that is an amortised
// per-operation cost across all producer threads, not a per-call latency.
// Single-threaded rows are equivalent to latency.
//
// Every scenario that claims to exercise a transport must also verify that
// bytes actually reached the sink (BENCH_CHECK). Without such a check a
// mis-wired backend silently benchmarks an empty transport list -- which is
// exactly what happened in the original suite.

#pragma once
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace bench {

class Timer {
  public:
    void start() noexcept { now_ = std::chrono::steady_clock::now(); }
    std::uint64_t stop_ns() const noexcept {
        return static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - now_)
                .count());
    }

  private:
    std::chrono::steady_clock::time_point now_{std::chrono::steady_clock::now()};
};

/// Opaque sink for the compiler, so the benchmarked expression is not
/// optimized away.
template <typename T> inline void do_not_optimize(T const &value) {
#if defined(__GNUC__) || defined(__clang__)
    asm volatile("" : : "r,m"(value) : "memory");
#elif defined(_MSC_VER)
    volatile const void *p = &value;
    (void)p;
#else
    (void)value;
#endif
}

// ---------------------------------------------------------------------------
// Options
// ---------------------------------------------------------------------------

struct Options {
    int reps{7};
    std::string filter{};
    std::string json_path{};
    bool verbose{false};
};

inline auto options() -> Options & {
    static Options opts{};
    return opts;
}

/// True when `name` should run under the current --filter.
inline auto enabled(std::string_view name) -> bool {
    const auto &filter = options().filter;
    return filter.empty() || name.find(filter) != std::string_view::npos;
}

inline void print_usage(const char *argv0) {
    std::printf("usage: %s [--reps N] [--filter SUBSTR] [--json PATH] [--verbose]\n",
                argv0 ? argv0 : "bench");
}

inline void parse_args(int argc, char **argv) {
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg{argv[i]};
        auto next = [&](const char *what) -> std::string {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "%s requires a value\n", what);
                std::exit(2);
            }
            return std::string{argv[++i]};
        };
        if (arg == "--reps") {
            const auto value = std::atoi(next("--reps").c_str());
            if (value <= 0) {
                std::fprintf(stderr, "--reps must be positive\n");
                std::exit(2);
            }
            options().reps = value;
        } else if (arg == "--filter") {
            options().filter = next("--filter");
        } else if (arg == "--json") {
            options().json_path = next("--json");
        } else if (arg == "--verbose" || arg == "-v") {
            options().verbose = true;
        } else if (arg == "--help" || arg == "-h") {
            print_usage(argv[0]);
            std::exit(0);
        } else {
            std::fprintf(stderr, "unknown argument: %s\n", argv[i]);
            print_usage(argv[0]);
            std::exit(2);
        }
    }
}

// ---------------------------------------------------------------------------
// Results
// ---------------------------------------------------------------------------

struct Stats {
    double min{};
    double p05{};
    double median{};
    double mean{};
    double p95{};
    double max{};
    double stddev{};
};

struct Result {
    std::string name{};
    double ns_per_op{};
    std::size_t iterations{};
    Stats stats{};
};

inline auto results() -> std::vector<Result> & {
    static std::vector<Result> all{};
    return all;
}

inline auto compute_stats(std::vector<double> samples) -> Stats {
    Stats s{};
    if (samples.empty()) {
        return s;
    }
    std::sort(samples.begin(), samples.end());
    const auto n = samples.size();
    auto at = [&](double q) {
        const auto idx = static_cast<std::size_t>(q * static_cast<double>(n - 1) + 0.5);
        return samples[std::min(idx, n - 1)];
    };
    s.min = samples.front();
    s.p05 = at(0.05);
    s.median = at(0.50);
    s.p95 = at(0.95);
    s.max = samples.back();
    double sum = 0;
    for (double v : samples) {
        sum += v;
    }
    s.mean = sum / static_cast<double>(n);
    double acc = 0;
    for (double v : samples) {
        const double d = v - s.mean;
        acc += d * d;
    }
    s.stddev = n > 1 ? std::sqrt(acc / static_cast<double>(n - 1)) : 0.0;
    return s;
}

inline void print_header() {
    std::printf("%-42s %12s %12s %14s\n", "Benchmark", "Time(ns)", "Ops", "Items/s");
    std::printf("%s\n", std::string(84, '-').c_str());
}

inline void print_result(const Result &r) {
    results().push_back(r);
    if (r.iterations == 0 || r.ns_per_op <= 0) {
        return;
    }
    const double ips = 1e9 / r.ns_per_op;
    std::printf("%-42s %12.2f %12zu %13.2fM\n", r.name.c_str(), r.ns_per_op, r.iterations,
                ips / 1e6);
    if (options().verbose) {
        std::printf("    min %8.2f  p05 %8.2f  med %8.2f  mean %8.2f  p95 %8.2f  max %8.2f"
                    "  sd %7.2f  (ns/op)\n",
                    r.stats.min, r.stats.p05, r.stats.median, r.stats.mean, r.stats.p95,
                    r.stats.max, r.stats.stddev);
    }
    std::fflush(stdout);
}

/// Report a timing that the caller measured itself (e.g. a hand-rolled
/// multi-producer/multi-consumer harness).
inline void report_raw(const std::string &name, double ns_per_op, std::size_t operations) {
    Result r{};
    r.name = name;
    r.ns_per_op = ns_per_op;
    r.iterations = operations;
    print_result(r);
}

// ---------------------------------------------------------------------------
// Single-threaded runner
// ---------------------------------------------------------------------------

/// Run `op` `iterations` times, `reps` rounds, report the median ns/op.
/// Warm-up runs min(iterations, 10000) times first.
template <typename Op>
auto run_bench(const std::string &name, std::size_t iterations, Op &&op, int reps = 0) -> Result {
    Result r{};
    r.name = name;
    r.iterations = iterations;
    if (!enabled(name) || iterations == 0) {
        return r;
    }
    const int rounds = reps > 0 ? reps : options().reps;
    const auto warm = std::min<std::size_t>(iterations, 10000);
    for (std::size_t i = 0; i < warm; ++i) {
        op();
    }
    std::vector<double> samples;
    samples.reserve(static_cast<std::size_t>(rounds));
    for (int round = 0; round < rounds; ++round) {
        Timer t;
        t.start();
        for (std::size_t i = 0; i < iterations; ++i) {
            op();
        }
        const auto ns = t.stop_ns();
        samples.push_back(static_cast<double>(ns) / static_cast<double>(iterations));
    }
    r.stats = compute_stats(std::move(samples));
    r.ns_per_op = r.stats.median;
    print_result(r);
    return r;
}

// ---------------------------------------------------------------------------
// Multi-threaded runner
// ---------------------------------------------------------------------------

namespace detail {

/// Shared state for one persistent worker pool.
///
/// Workers are created once per `run_bench_mt` call, park on `generation`
/// between runs, and are *never* joined or signalled to quit: they are
/// terminated by process exit. That is deliberate. On MinGW/GCC 15 a thread
/// that exits with a non-trivial `thread_local` object corrupts the heap
/// (lglog's deferred-formatting path creates a `thread_local LogEntry` on the
/// thread that formats), so producer threads must outlive the measurements.
/// Keeping workers alive also matches production usage, where logging threads
/// are long-lived and their per-thread caches persist across calls.
struct MtState {
    std::atomic<std::uint64_t> generation{0};
    std::atomic<std::size_t> remaining{0};
    std::atomic<std::size_t> iterations{0};
    std::size_t threads{0};
    std::vector<std::chrono::steady_clock::time_point> starts{};
    std::vector<std::chrono::steady_clock::time_point> ends{};
};

} // namespace detail

/// Multi-threaded variant: `num_threads` persistent producer threads each call
/// `op` `iterations` times per round.
///
/// The timed window for each worker starts when it leaves the barriers and ends
/// when it finishes its loop; the reported value is
/// `max(end) - min(start)` divided by `iterations * num_threads`. That is an
/// amortised per-operation cost, i.e. throughput, not per-call latency.
///
/// Requires: `op` outlives the call. After the call returns the workers stay
/// parked and never invoke `op` again, so a reference captured from this stack
/// frame remains valid from the workers' point of view.
template <typename Op>
auto run_bench_mt(const std::string &name, std::size_t iterations, std::size_t num_threads,
                  Op &&op, int reps = 0) -> Result {
    Result r{};
    r.name = name;
    r.iterations = iterations * num_threads;
    if (!enabled(name) || iterations == 0 || num_threads == 0) {
        return r;
    }
    const int rounds = reps > 0 ? reps : options().reps;
    using Clock = std::chrono::steady_clock;

    // Leaked on purpose: parked workers keep reading it after this call.
    auto *state = new detail::MtState();
    state->threads = num_threads;
    state->starts.resize(num_threads);
    state->ends.resize(num_threads);

    Op *op_ptr = &op;
    for (std::size_t i = 0; i < num_threads; ++i) {
        std::thread([state, i, op_ptr] {
            std::uint64_t seen = 0;
            for (;;) {
                state->generation.wait(seen, std::memory_order_acquire);
                seen = state->generation.load(std::memory_order_acquire);
                const std::size_t count =
                    state->iterations.load(std::memory_order_relaxed);
                const auto start = Clock::now();
                for (std::size_t j = 0; j < count; ++j) {
                    (*op_ptr)();
                }
                state->ends[i] = Clock::now();
                state->starts[i] = start;
                state->remaining.fetch_sub(1, std::memory_order_acq_rel);
            }
        }).detach();
    }

    auto run_once = [&](std::size_t count) {
        state->iterations.store(count, std::memory_order_relaxed);
        state->remaining.store(num_threads, std::memory_order_relaxed);
        state->generation.fetch_add(1, std::memory_order_release);
        state->generation.notify_all();
        while (state->remaining.load(std::memory_order_acquire) != 0) {
            std::this_thread::yield();
        }
    };

    // Warm-up: lets each worker build its thread-local cache once.
    run_once(std::min<std::size_t>(iterations, 1000));

    std::vector<double> samples;
    samples.reserve(static_cast<std::size_t>(rounds));
    const double total_ops = static_cast<double>(iterations) * static_cast<double>(num_threads);
    for (int round = 0; round < rounds; ++round) {
        run_once(iterations);
        auto first = state->starts.front();
        auto last = state->ends.front();
        for (std::size_t i = 1; i < num_threads; ++i) {
            first = std::min(first, state->starts[i]);
            last = std::max(last, state->ends[i]);
        }
        const auto ns =
            std::chrono::duration_cast<std::chrono::nanoseconds>(last - first).count();
        samples.push_back(static_cast<double>(ns) / total_ops);
    }
    r.stats = compute_stats(std::move(samples));
    r.ns_per_op = r.stats.median;
    print_result(r);
    return r;
}

// ---------------------------------------------------------------------------
// Correctness checks
// ---------------------------------------------------------------------------

namespace detail {
inline std::atomic<std::size_t> &check_total() {
    static std::atomic<std::size_t> v{0};
    return v;
}
inline std::atomic<std::size_t> &check_failed() {
    static std::atomic<std::size_t> v{0};
    return v;
}
} // namespace detail

inline void check(bool ok, const char *expr, const char *file, int line) {
    detail::check_total().fetch_add(1, std::memory_order_relaxed);
    if (!ok) {
        detail::check_failed().fetch_add(1, std::memory_order_relaxed);
        std::fprintf(stderr, "BENCH CHECK FAILED: %s  (%s:%d)\n", expr, file, line);
    }
}

#define BENCH_CHECK(cond) ::bench::check((cond), #cond, __FILE__, __LINE__)

/// Print the check tally and return a process exit code (non-zero on failure).
inline auto check_report() -> int {
    const auto total = detail::check_total().load();
    const auto failed = detail::check_failed().load();
    std::fprintf(stderr, "correctness checks: %zu run, %zu failed\n", total, failed);
    return failed == 0 ? 0 : 1;
}

// ---------------------------------------------------------------------------
// JSON output
// ---------------------------------------------------------------------------

inline void write_json(const std::string &path) {
    if (path.empty()) {
        return;
    }
    std::FILE *f = std::fopen(path.c_str(), "w");
    if (!f) {
        std::fprintf(stderr, "cannot write %s\n", path.c_str());
        return;
    }
    std::fprintf(f, "{\n  \"results\": [\n");
    const auto &all = results();
    for (std::size_t i = 0; i < all.size(); ++i) {
        const auto &r = all[i];
        std::fprintf(f,
                     "    {\"name\": \"%s\", \"ns_per_op\": %.4f, \"iterations\": %zu, "
                     "\"min_ns\": %.4f, \"p05_ns\": %.4f, \"median_ns\": %.4f, "
                     "\"mean_ns\": %.4f, \"p95_ns\": %.4f, \"max_ns\": %.4f, "
                     "\"stddev_ns\": %.4f}%s\n",
                     r.name.c_str(), r.ns_per_op, r.iterations, r.stats.min, r.stats.p05,
                     r.stats.median, r.stats.mean, r.stats.p95, r.stats.max, r.stats.stddev,
                     (i + 1 == all.size() ? "" : ","));
    }
    std::fprintf(f, "  ]\n}\n");
    std::fclose(f);
    std::fprintf(stderr, "wrote %s\n", path.c_str());
}

} // namespace bench

// Benchmark suite for spdlog, mirrored scenario-by-scenario against
// benchmarks/bench_liglog.cpp so the two tables can be joined by name.
//
// Fairness notes (read these before comparing numbers):
//
// * Both suites use the same harness (bench_help.hpp): same warm-up, same
//   measured rounds, same median, same persistent producer threads for the
//   multi-threaded rows.
// * Both use a *counting sink* for the null-sink rows: a sink that runs the
//   real formatter and only counts bytes, with no syscalls. spdlog's sinks own
//   the formatter, so CountingSink::sink_it_ formats the pattern and counts;
//   liglog's transport formats and hands bytes to the sink. Same work, same
//   absence of I/O.
// * The format fields match: timestamp, level, thread id, file:line, function,
//   body. spdlog's pattern is
//       "%Y-%m-%d %H:%M:%S - [%l] %t (%s:%#) %! %v"
//   which is the closest equivalent of liglog's TextFormatter.
// * `ProducerCall_*` measures what the *producer thread* pays per call.
//   spdlog must format the user arguments on the caller (it has no deferred
//   formatting); liglog only captures them. That difference is the point of
//   the row, not a harness bug.
// * spdlog's `_mt` sinks take a mutex per message, and the pattern formatting
//   happens under that mutex. liglog formats into a per-thread buffer and
//   takes the sink lock once per flush. That difference is the point of the
//   multi-threaded rows.
// * spdlog async formats the user arguments on the caller and the pattern on
//   the worker; liglog defers both. The 1-worker async rows match liglog's
//   single worker; the *_4W rows show what spdlog can do with a larger pool.
//
// Build configuration is described in benchmarks/CMakeLists.txt
// (header-only spdlog via LIGLOG_SPDLOG_INCLUDE_DIR, or an installed package).

#include "bench_help.hpp"

#include <spdlog/async.h>
#include <spdlog/async_logger.h>
#include <spdlog/details/log_msg.h>
#include <spdlog/details/thread_pool.h>
#include <spdlog/pattern_formatter.h>
#include <spdlog/sinks/base_sink.h>
#include <spdlog/sinks/basic_file_sink.h>
#include <spdlog/spdlog.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

constexpr const char *kPattern = "%Y-%m-%d %H:%M:%S - [%l] %t (%s:%#) %! %v";

/// Fixed call site so every scenario formats the same header.
const spdlog::source_loc kLoc{"bench_spdlog.cpp", 42, "bench"};

/// Runs the real formatter, counts the bytes, writes nowhere. The mutex is the
/// one spdlog's `_mt` sinks use, so the measurement includes it.
class CountingSink final : public spdlog::sinks::base_sink<std::mutex> {
  public:
    std::atomic<std::size_t> bytes{0};
    std::atomic<std::size_t> writes{0};
    std::atomic<std::size_t> flushes{0};

  protected:
    void sink_it_(const spdlog::details::log_msg &msg) override {
        spdlog::memory_buf_t formatted;
        formatter_->format(msg, formatted);
        bytes.fetch_add(formatted.size(), std::memory_order_relaxed);
        writes.fetch_add(1, std::memory_order_relaxed);
    }
    void flush_() override { flushes.fetch_add(1, std::memory_order_relaxed); }
};

/// Counts records without formatting them. Used for the producer-call rows so
/// that spdlog's pattern cost (which liglog defers) is excluded.
class NullCountingSink final : public spdlog::sinks::base_sink<std::mutex> {
  public:
    std::atomic<std::size_t> writes{0};

  protected:
    void sink_it_(const spdlog::details::log_msg &) override {
        writes.fetch_add(1, std::memory_order_relaxed);
    }
    void flush_() override {}
};

auto make_sync_logger(std::shared_ptr<CountingSink> sink)
    -> std::shared_ptr<spdlog::logger> {
    auto logger = std::make_shared<spdlog::logger>("ligbench", std::move(sink));
    logger->set_level(spdlog::level::trace);
    logger->set_pattern(kPattern);
    logger->set_error_handler([](const std::string &) {});
    return logger;
}

auto make_async_logger(std::shared_ptr<CountingSink> sink,
                       std::shared_ptr<spdlog::details::thread_pool> pool)
    -> std::shared_ptr<spdlog::logger> {
    auto logger = std::make_shared<spdlog::async_logger>(
        "ligbench_async", std::move(sink), std::move(pool),
        spdlog::async_overflow_policy::block);
    logger->set_level(spdlog::level::trace);
    logger->set_pattern(kPattern);
    logger->set_error_handler([](const std::string &) {});
    return logger;
}

struct SyncEnv {
    std::shared_ptr<CountingSink> sink;
    std::shared_ptr<spdlog::logger> logger;
};

struct AsyncEnv {
    std::shared_ptr<CountingSink> sink;
    std::shared_ptr<spdlog::details::thread_pool> pool;
    std::shared_ptr<spdlog::logger> logger;
};

auto sync_env() -> SyncEnv & {
    static SyncEnv *env = [] {
        auto *created = new SyncEnv{};
        created->sink = std::make_shared<CountingSink>();
        created->logger = make_sync_logger(created->sink);
        return created;
    }();
    return *env;
}

auto async_env() -> AsyncEnv & {
    static AsyncEnv *env = [] {
        auto *created = new AsyncEnv{};
        created->sink = std::make_shared<CountingSink>();
        created->pool = spdlog::thread_pool();
        created->logger = make_async_logger(created->sink, created->pool);
        return created;
    }();
    return *env;
}

auto async_env_4w() -> AsyncEnv & {
    static AsyncEnv *env = [] {
        auto *created = new AsyncEnv{};
        created->sink = std::make_shared<CountingSink>();
        created->pool = std::make_shared<spdlog::details::thread_pool>(8192, 4);
        created->logger = make_async_logger(created->sink, created->pool);
        return created;
    }();
    return *env;
}

constexpr std::size_t kFlushTimeoutMs = 5000;

/// Ask for a flush and wait until the worker actually performed it, so the
/// byte counter can be checked without racing the worker. Only valid for the
/// single-worker queue (FIFO): the flush is enqueued after all log messages.
void wait_for_flush(const std::shared_ptr<spdlog::logger> &logger,
                    const std::shared_ptr<CountingSink> &sink) {
    const auto before = sink->flushes.load(std::memory_order_relaxed);
    logger->flush();
    for (std::size_t i = 0; i < kFlushTimeoutMs; ++i) {
        if (sink->flushes.load(std::memory_order_relaxed) != before) {
            return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
}

auto make_temp_dir(const std::string &name) -> std::filesystem::path {
    std::error_code ec;
    auto path = std::filesystem::temp_directory_path(ec);
    if (!ec) {
        path /= "liglog_bench";
        path /= name;
        std::filesystem::remove_all(path, ec);
        std::filesystem::create_directories(path, ec);
        if (!ec && std::filesystem::is_directory(path)) {
            return path;
        }
    }
    path = std::filesystem::current_path() / "liglog_bench_tmp" / name;
    ec.clear();
    std::filesystem::remove_all(path, ec);
    std::filesystem::create_directories(path, ec);
    return path;
}

} // namespace

// ---------------------------------------------------------------------------
// Producer-side call cost. spdlog has no deferred formatting: the call formats
// the user arguments and dispatches. A null sink keeps the pattern formatting
// out of this row (spdlog's null_sink does not format), so the row is
// "vformat + dispatch" for spdlog versus "capture + dispatch" for liglog.
// ---------------------------------------------------------------------------

void bench_producer_calls() {
    auto sink = std::make_shared<NullCountingSink>();
    auto logger = std::make_shared<spdlog::logger>("producer", sink);
    logger->set_level(spdlog::level::trace);

    bench::run_bench("ProducerCall_NoArgs", 500'000, [&] {
        logger->log(kLoc, spdlog::level::info, "hello, world");
    });
    bench::run_bench("ProducerCall_IntArg", 200'000, [&] {
        logger->log(kLoc, spdlog::level::info, "value = {}", 42);
    });
    bench::run_bench("ProducerCall_MixedArgs", 200'000, [&] {
        logger->log(kLoc, spdlog::level::info, "v={} f={} s={}", 42, 3.14, "abc");
    });
}

// ---------------------------------------------------------------------------
// End to end.
// ---------------------------------------------------------------------------

void bench_end_to_end_sync_null() {
    if (!bench::enabled("EndToEnd_Sync_NullSink")) {
        return;
    }
    auto sink = std::make_shared<CountingSink>();
    auto logger = make_sync_logger(sink);
    const auto before = sink->bytes.load(std::memory_order_relaxed);
    bench::run_bench("EndToEnd_Sync_NullSink", 200'000, [&] {
        logger->log(kLoc, spdlog::level::info, "hello, world");
    });
    BENCH_CHECK(sink->bytes.load(std::memory_order_relaxed) > before);
}

void bench_end_to_end_async_null() {
    if (!bench::enabled("EndToEnd_Async_NullSink")) {
        return;
    }
    auto sink = std::make_shared<CountingSink>();
    auto logger = make_async_logger(sink, spdlog::thread_pool());
    const auto before = sink->bytes.load(std::memory_order_relaxed);
    // Submission cost only; the worker formats and writes concurrently.
    bench::run_bench("EndToEnd_Async_NullSink", 100'000, [&] {
        logger->log(kLoc, spdlog::level::info, "hello, world");
    });
    wait_for_flush(logger, sink);
    BENCH_CHECK(sink->bytes.load(std::memory_order_relaxed) > before);
}

void bench_end_to_end_async_null_4w() {
    if (!bench::enabled("EndToEnd_Async_NullSink_4W")) {
        return;
    }
    auto sink = std::make_shared<CountingSink>();
    auto pool = std::make_shared<spdlog::details::thread_pool>(8192, 4);
    auto logger = make_async_logger(sink, pool);
    const auto before = sink->bytes.load(std::memory_order_relaxed);
    bench::run_bench("EndToEnd_Async_NullSink_4W", 100'000, [&] {
        logger->log(kLoc, spdlog::level::info, "hello, world");
    });
    // A flush is handled by one worker; the others may still be finishing.
    logger->flush();
    std::this_thread::sleep_for(std::chrono::milliseconds{100});
    BENCH_CHECK(sink->bytes.load(std::memory_order_relaxed) > before);
}

void bench_end_to_end_sync_file() {
    if (!bench::enabled("EndToEnd_Sync_File")) {
        return;
    }
    auto dir = make_temp_dir("spdlog_file");
    const auto path = (dir / "e2e.log").string();
    auto sink = std::make_shared<spdlog::sinks::basic_file_sink_mt>(path, true);
    auto logger = std::make_shared<spdlog::logger>("file", sink);
    logger->set_level(spdlog::level::trace);
    logger->set_pattern(kPattern);

    bench::run_bench("EndToEnd_Sync_File", 50'000, [&] {
        logger->log(kLoc, spdlog::level::info, "hello, world");
    });
    logger->flush();

    std::size_t written = 0;
    for (const auto &entry : std::filesystem::directory_iterator(dir)) {
        if (entry.is_regular_file()) {
            written += static_cast<std::size_t>(entry.file_size());
        }
    }
    BENCH_CHECK(written > 0);
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

// ---------------------------------------------------------------------------
// Multi-threaded producers. Same persistent-worker harness as liglog.
// ---------------------------------------------------------------------------

void bench_multi_thread_sync(std::size_t threads) {
    const std::string name = "MultiThread_Sync/threads:" + std::to_string(threads);
    if (!bench::enabled(name)) {
        return;
    }
    auto &env = sync_env();
    const auto before = env.sink->bytes.load(std::memory_order_relaxed);
    bench::run_bench_mt(name, 50'000, threads, [&] {
        env.logger->log(kLoc, spdlog::level::info, "hello, world");
    });
    BENCH_CHECK(env.sink->bytes.load(std::memory_order_relaxed) > before);
}

void bench_multi_thread_async(std::size_t threads) {
    const std::string name = "MultiThread_Async/threads:" + std::to_string(threads);
    if (!bench::enabled(name)) {
        return;
    }
    auto &env = async_env();
    const auto before = env.sink->bytes.load(std::memory_order_relaxed);
    bench::run_bench_mt(name, 50'000, threads, [&] {
        env.logger->log(kLoc, spdlog::level::info, "hello, world");
    });
    wait_for_flush(env.logger, env.sink);
    BENCH_CHECK(env.sink->bytes.load(std::memory_order_relaxed) > before);
}

void bench_multi_thread_async_4w(std::size_t threads) {
    const std::string name = "MultiThread_Async_4W/threads:" + std::to_string(threads);
    if (!bench::enabled(name)) {
        return;
    }
    auto &env = async_env_4w();
    const auto before = env.sink->bytes.load(std::memory_order_relaxed);
    bench::run_bench_mt(name, 50'000, threads, [&] {
        env.logger->log(kLoc, spdlog::level::info, "hello, world");
    });
    env.logger->flush();
    std::this_thread::sleep_for(std::chrono::milliseconds{100});
    BENCH_CHECK(env.sink->bytes.load(std::memory_order_relaxed) > before);
}

// ---------------------------------------------------------------------------
// Formatter micro-benchmarks (same fields as liglog's TextFormatter_*).
// ---------------------------------------------------------------------------

void bench_formatters() {
    spdlog::pattern_formatter full{kPattern};
    spdlog::details::log_msg full_msg(kLoc, "ligbench", spdlog::level::info, "hello, world");
    spdlog::memory_buf_t buffer;
    buffer.reserve(256);
    bench::run_bench("TextFormatter_Full", 200'000, [&] {
        buffer.clear();
        full.format(full_msg, buffer);
        bench::do_not_optimize(buffer.size());
    });

    spdlog::pattern_formatter minimal{"%l %v"};
    spdlog::details::log_msg minimal_msg("ligbench", spdlog::level::info, "hello, world");
    buffer.reserve(64);
    bench::run_bench("TextFormatter_Minimal", 500'000, [&] {
        buffer.clear();
        minimal.format(minimal_msg, buffer);
        bench::do_not_optimize(buffer.size());
    });
}

// ---------------------------------------------------------------------------

void bench_mixed_workload() {
    if (!bench::enabled("MixedWorkload")) {
        return;
    }
    auto &env = sync_env();
    const auto before = env.sink->bytes.load(std::memory_order_relaxed);
    // Three records per iteration; the reported time is per iteration.
    bench::run_bench("MixedWorkload", 100'000, [&] {
        env.logger->log(kLoc, spdlog::level::info, "info {}", 1);
        env.logger->log(kLoc, spdlog::level::warn, "warn {}", 2.0);
        env.logger->log(kLoc, spdlog::level::err, "error");
    });
    BENCH_CHECK(env.sink->bytes.load(std::memory_order_relaxed) > before);
}

int main(int argc, char **argv) {
    bench::parse_args(argc, argv);

    // One worker, 8192-entry queue: spdlog's documented default shape and the
    // closest match to liglog's single transport worker.
    spdlog::init_thread_pool(8192, 1);

    bench::print_header();

    bench_producer_calls();

    bench_end_to_end_sync_null();
    bench_end_to_end_async_null();
    bench_end_to_end_async_null_4w();
    bench_end_to_end_sync_file();

    // Micro-benchmarks before the multi-threaded sections, matching
    // bench_liglog's ordering (heavy MT rows distort later measurements).
    bench_formatters();
    bench_mixed_workload();

    for (std::size_t threads : {1u, 2u, 4u, 8u, 16u}) {
        bench_multi_thread_sync(threads);
    }
    for (std::size_t threads : {1u, 2u, 4u, 8u, 16u}) {
        bench_multi_thread_async(threads);
    }
    bench_multi_thread_async_4w(16);

    bench::write_json(bench::options().json_path);
    const int result = bench::check_report();
    spdlog::shutdown();
    return result;
}

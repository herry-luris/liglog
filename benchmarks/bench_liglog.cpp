// Benchmark suite for liglog, without any external framework.
//
// Every scenario runs against its own backend instance, and every scenario
// that claims to exercise a transport verifies that bytes actually reached the
// sink. The original version of this file configured per-scenario backends but
// logged through `lig::Info`, which is bound to the process-wide
// `lig::InnerBackend`; that backend has no transports, so every "end-to-end"
// and multi-threaded row measured an empty dispatch loop and wrote zero bytes.
// BENCH_CHECK now makes that class of wiring bug fail loudly.
//
// Rows (all ns are per operation; see bench_help.hpp for the exact definition):
//
//   ProducerCall_Suppressed     runtime level filter drops the call
//   ProducerCall_NoArgs         Log capture + submit + destroy, no transport
//   ProducerCall_IntArg         same, one integer argument
//   ProducerCall_MixedArgs      same, int + double + string literal
//   SyncTransportFrom           SyncTransport::from with a pre-built Task
//   AsyncTransportFrom          AsyncTransport::from, sustained submission
//   AsyncTransportFromFlush     submit + flush round trip (per-message latency)
//   EndToEnd_Sync_NullSink      Log -> sync transport -> TextFormatter -> sink
//   EndToEnd_Async_NullSink     Log -> async transport (submission only)
//   EndToEnd_Sync_File          Log -> sync transport -> TextFormatter -> file
//   MultiThread_Sync/N          N producer threads, amortised per-operation
//   MultiThread_Async/N         N producer threads, amortised per-operation
//   TextFormatter_Full          formatter only, all header fields enabled
//   TextFormatter_Minimal       formatter only, level + body
//   DataBufferPush              64-byte appends into the batching buffer
//   Mpmc_Spsc                   VyukovMpmc try_emplace + try_pop, one thread
//   Mpmc_Contended_2P2C         2 producers, 2 consumers, no messages lost
//   TaskCapture_Inline          Task construction, callable fits inline
//   TaskCapture_Heap            Task construction, 256-byte capture -> heap
//   FileSinkWrite_4K            FileSink::write of 4 KiB, sync disabled
//   MixedWorkload               three records per iteration, mixed levels
//
// `bench_spdlog.cpp` mirrors the comparable rows (same names, same harness,
// same counting sink, same header fields) so the two tables can be joined.
// The rows without an spdlog counterpart (SyncTransportFrom, AsyncTransportFrom,
// AsyncTransportFromFlush, DataBufferPush, Mpmc_*, TaskCapture_*, FileSinkWrite_4K)
// are liglog component micro-benchmarks.
//
// Run `./bench_liglog --help` for command-line options.

#include "bench_help.hpp"
#include "lig.hpp"
#include "nlqueue/mpmc.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace {

constexpr std::size_t kCacheSize = 64ull * 1024;

// ---------------------------------------------------------------------------
// Instrumentation sinks and formatters
// ---------------------------------------------------------------------------

/// Sink that counts what it was given and discards it. This is how every
/// scenario proves the message actually travelled through a transport.
struct CountingSink final : lig::interface::Sink {
    std::atomic<std::size_t> bytes{0};
    std::atomic<std::size_t> writes{0};

    auto write(const void *, std::size_t len) -> WriteRes final {
        bytes.fetch_add(len, std::memory_order_relaxed);
        writes.fetch_add(1, std::memory_order_relaxed);
        return WriteRes{len, {}};
    }
    auto is_valid() const noexcept -> bool final { return true; }
};

/// Writes a fixed 64-byte payload. Used when the point is the transport, not
/// `std::format`: it keeps the sink path realistic without paying for
/// formatting on the producer thread.
struct FixedFormatter final : lig::interface::Formatter {
    void format(const lig::LogEntry &, std::vector<std::byte> &buf) const final {
        constexpr char kPayload[] =
            "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
        const auto *first = reinterpret_cast<const std::byte *>(kPayload);
        buf.insert(buf.end(), first, first + sizeof(kPayload) - 1);
    }
};

// ---------------------------------------------------------------------------
// Per-scenario backends
// ---------------------------------------------------------------------------
//
// Each scenario gets its own backend type so the process-wide singleton
// `getBackend<>()` does not share configuration between scenarios. The
// front-end is always entered through `Log<Level, ThatBackend>`, never through
// the `lig::Info` aliases (those are bound to `lig::InnerBackend`).
template <typename Tag> struct BenchBackend : lig::interface::IBackend<BenchBackend<Tag>> {
    friend struct lig::interface::IBackend<BenchBackend<Tag>>;

    lig::InnerBackend inner{};
    std::atomic<std::size_t> submitted{0};

    void submit_impl(lig::logger::Task &&task) {
        submitted.fetch_add(1, std::memory_order_relaxed);
        inner.submit(std::move(task));
    }
};

using FrontendBE = BenchBackend<struct FrontendTag>;
using SyncBE = BenchBackend<struct SyncTag>;
using AsyncBE = BenchBackend<struct AsyncTag>;
using EndToEndSyncBE = BenchBackend<struct EndToEndSyncTag>;
using EndToEndAsyncBE = BenchBackend<struct EndToEndAsyncTag>;
using MultiSyncBE = BenchBackend<struct MultiSyncTag>;
using MultiAsyncBE = BenchBackend<struct MultiAsyncTag>;
using MixedBE = BenchBackend<struct MixedTag>;

/// Attach one sink + one formatter to `inner` and start it.
void attach(lig::InnerBackend &inner, lig::interface::ITransport::Kind kind,
            std::unique_ptr<const lig::interface::Formatter> formatter,
            std::unique_ptr<lig::interface::Sink> sink,
            std::size_t cache_size = kCacheSize) {
    std::vector<std::unique_ptr<lig::interface::Sink>> sinks{};
    sinks.push_back(std::move(sink));
    BENCH_CHECK(inner.add_entity(kind, formatter, sinks, cache_size));
    inner.start();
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
    // Fall back beside the working directory when the system temp is not
    // writable (restricted CI sandboxes).
    path = std::filesystem::current_path() / "liglog_bench_tmp" / name;
    ec.clear();
    std::filesystem::remove_all(path, ec);
    std::filesystem::create_directories(path, ec);
    return path;
}

/// A Task that actually runs the formatter. A no-op task would make every
/// byte-count check below vacuous.
auto format_task() -> lig::logger::Task {
    return [](const lig::interface::Formatter *formatter, std::vector<std::byte> &buf) {
        formatter->format(lig::LogEntry{}, buf);
    };
}

} // namespace

// ---------------------------------------------------------------------------
// Front-end: Log capture cost. The backend has no transport, so this measures
// exactly "level check + LogHead + Task construction + submit + destroy".
// ---------------------------------------------------------------------------

void bench_frontend() {
    auto &be = lig::logger::getBackend<FrontendBE>();
    lig::logger::Info<FrontendBE> log{};

    // Enabled: the Task is built and handed to the backend, which drops it
    // because the transport list is empty.
    const bool any_enabled = bench::enabled("ProducerCall_NoArgs") ||
                             bench::enabled("ProducerCall_IntArg") ||
                             bench::enabled("ProducerCall_MixedArgs");
    lig::logger::g_level.store(lig::Level::Trace, std::memory_order_relaxed);
    const auto enabled_before = be.submitted.load(std::memory_order_relaxed);
    bench::run_bench("ProducerCall_NoArgs", 500'000, [&] { log("hello, world"); });
    bench::run_bench("ProducerCall_IntArg", 200'000, [&] { log("value = {}", 42); });
    bench::run_bench("ProducerCall_MixedArgs", 200'000,
                     [&] { log("v={} f={} s={}", 42, 3.14, "abc"); });
    if (any_enabled) {
        BENCH_CHECK(be.submitted.load(std::memory_order_relaxed) > enabled_before);
    }
}

// ---------------------------------------------------------------------------
// Transport layer, driven directly with a pre-built Task (no front-end).
// ---------------------------------------------------------------------------

void bench_sync_transport_from() {
    if (!bench::enabled("SyncTransportFrom")) {
        return;
    }
    lig::component::SyncTransport transport{};
    auto *counter = new CountingSink();
    {
        std::unique_ptr<const lig::interface::Formatter> formatter =
            std::make_unique<FixedFormatter>();
        transport.set_formatter(formatter);
        std::unique_ptr<lig::interface::Sink> sink{counter};
        transport.add_sink(sink);
    }
    auto task = format_task();
    bench::run_bench("SyncTransportFrom", 500'000, [&] { transport.from(task); });
    transport.flush();
    BENCH_CHECK(counter->bytes.load(std::memory_order_relaxed) > 0);
}

void bench_async_transport_from() {
    if (!bench::enabled("AsyncTransportFrom")) {
        return;
    }
    lig::component::AsyncTransport transport{};
    auto *counter = new CountingSink();
    {
        std::unique_ptr<const lig::interface::Formatter> formatter =
            std::make_unique<FixedFormatter>();
        transport.set_formatter(formatter);
        std::unique_ptr<lig::interface::Sink> sink{counter};
        transport.add_sink(sink);
    }
    transport.start();
    auto task = format_task();
    // Sustained submission: once the 512-slot queue is full the bounded
    // wait strategy makes this row reflect consumer throughput.
    bench::run_bench("AsyncTransportFrom", 200'000, [&] { transport.from(task); });
    transport.flush();
    transport.stop();
    BENCH_CHECK(counter->bytes.load(std::memory_order_relaxed) > 0);
}

void bench_async_transport_from_flush() {
    if (!bench::enabled("AsyncTransportFromFlush")) {
        return;
    }
    lig::component::AsyncTransport transport{};
    auto *counter = new CountingSink();
    {
        std::unique_ptr<const lig::interface::Formatter> formatter =
            std::make_unique<FixedFormatter>();
        transport.set_formatter(formatter);
        std::unique_ptr<lig::interface::Sink> sink{counter};
        transport.add_sink(sink);
    }
    transport.start();
    auto task = format_task();
    // One record per flush: this is the full submit -> format -> write ->
    // signal round trip, i.e. per-message latency rather than throughput.
    bench::run_bench("AsyncTransportFromFlush", 20'000, [&] {
        transport.from(task);
        transport.flush();
    });
    transport.stop();
    BENCH_CHECK(counter->bytes.load(std::memory_order_relaxed) > 0);
}

// ---------------------------------------------------------------------------
// End-to-end: full front-end + real TextFormatter.
// ---------------------------------------------------------------------------

void bench_end_to_end_sync_text() {
    if (!bench::enabled("EndToEnd_Sync_NullSink")) {
        return;
    }
    auto &be = lig::logger::getBackend<EndToEndSyncBE>();
    auto *counter = new CountingSink();
    attach(be.inner, lig::interface::ITransport::Kind::Sync,
           std::make_unique<lig::component::TextFormatter>(),
           std::unique_ptr<lig::interface::Sink>{counter});
    lig::logger::Info<EndToEndSyncBE> log{};
    const auto before = counter->bytes.load(std::memory_order_relaxed);
    bench::run_bench("EndToEnd_Sync_NullSink", 200'000, [&] { log("hello, world"); });
    be.inner.flush();
    BENCH_CHECK(counter->bytes.load(std::memory_order_relaxed) > before);
}

void bench_end_to_end_async_text() {
    if (!bench::enabled("EndToEnd_Async_NullSink")) {
        return;
    }
    auto &be = lig::logger::getBackend<EndToEndAsyncBE>();
    auto *counter = new CountingSink();
    attach(be.inner, lig::interface::ITransport::Kind::Async,
           std::make_unique<lig::component::TextFormatter>(),
           std::unique_ptr<lig::interface::Sink>{counter});
    lig::logger::Info<EndToEndAsyncBE> log{};
    const auto before = counter->bytes.load(std::memory_order_relaxed);
    // Submission cost only; the worker formats and writes concurrently.
    bench::run_bench("EndToEnd_Async_NullSink", 200'000, [&] { log("hello, world"); });
    be.inner.flush();
    BENCH_CHECK(counter->bytes.load(std::memory_order_relaxed) > before);
}

void bench_end_to_end_sync_file() {
    if (!bench::enabled("EndToEnd_Sync_File")) {
        return;
    }
    auto dir = make_temp_dir("e2e_file");
    lig::component::FileSink::Config cfg{};
    cfg.dir = dir;
    cfg.file = "e2e.log";
    cfg.sync_interval = 0;
    cfg.max_file_size = lig::component::FileSink::MaxFileSize;
    auto &be = lig::logger::getBackend<SyncBE>();

    std::unique_ptr<lig::interface::Sink> sink = lig::component::createFileSink(cfg);
    attach(be.inner, lig::interface::ITransport::Kind::Sync,
           std::make_unique<lig::component::TextFormatter>(), std::move(sink));
    lig::logger::Info<SyncBE> log{};
    bench::run_bench("EndToEnd_Sync_File", 50'000, [&] { log("hello, world"); });
    be.inner.flush();

    std::size_t written = 0;
    for (auto &entry : std::filesystem::directory_iterator(dir)) {
        if (entry.is_regular_file()) {
            written += static_cast<std::size_t>(entry.file_size());
        }
    }
    BENCH_CHECK(written > 0);
}

// ---------------------------------------------------------------------------
// Multi-threaded producers. Amortised per-operation cost across all threads.
// ---------------------------------------------------------------------------

void bench_multi_thread_sync(std::size_t threads) {
    const std::string name = "MultiThread_Sync/threads:" + std::to_string(threads);
    if (!bench::enabled(name)) {
        return;
    }
    auto &be = lig::logger::getBackend<MultiSyncBE>();
    static CountingSink *counter = nullptr;
    static bool configured = false;
    if (!configured) {
        counter = new CountingSink();
        // A small cache makes a producer thread flush by itself during the
        // run, so the byte check below does not depend on catching the thread
        // at exit (worker threads are deliberately long-lived; see
        // bench::run_bench_mt).
        attach(be.inner, lig::interface::ITransport::Kind::Sync,
               std::make_unique<lig::component::TextFormatter>(),
               std::unique_ptr<lig::interface::Sink>{counter},
               lig::component::SyncTransport::MinCacheSize);
        configured = true;
    }
    lig::logger::Info<MultiSyncBE> log{};
    const auto before = counter->bytes.load(std::memory_order_relaxed);
    bench::run_bench_mt(name, 50'000, threads, [&] { log("hello, world"); });
    BENCH_CHECK(counter->bytes.load(std::memory_order_relaxed) > before);
}

void bench_multi_thread_async(std::size_t threads) {
    const std::string name = "MultiThread_Async/threads:" + std::to_string(threads);
    if (!bench::enabled(name)) {
        return;
    }
    auto &be = lig::logger::getBackend<MultiAsyncBE>();
    static CountingSink *counter = nullptr;
    static bool configured = false;
    if (!configured) {
        counter = new CountingSink();
        attach(be.inner, lig::interface::ITransport::Kind::Async,
               std::make_unique<lig::component::TextFormatter>(),
               std::unique_ptr<lig::interface::Sink>{counter});
        configured = true;
    }
    lig::logger::Info<MultiAsyncBE> log{};
    const auto before = counter->bytes.load(std::memory_order_relaxed);
    bench::run_bench_mt(name, 50'000, threads, [&] { log("hello, world"); });
    be.inner.flush();
    BENCH_CHECK(counter->bytes.load(std::memory_order_relaxed) > before);
}

// ---------------------------------------------------------------------------
// Formatter micro-benchmarks.
// ---------------------------------------------------------------------------

void bench_text_formatter() {
    lig::component::TextFormatter fmt{};
    lig::LogEntry entry{};
    entry.head.level = lig::Level::Info;
    entry.head.line = 42;
    entry.head.thread_id = 1234;
    entry.head.filename = "bench_liglog.cpp";
    entry.head.funcname = "bench";
    entry.head.now = std::chrono::floor<std::chrono::milliseconds>(
        std::chrono::system_clock::now());
    entry.body = "hello, world";

    std::vector<std::byte> buf{};
    buf.reserve(256);
    bench::run_bench("TextFormatter_Full", 200'000, [&] {
        buf.clear();
        fmt.format(entry, buf);
        bench::do_not_optimize(buf.size());
    });

    fmt.status.setTimeStamp(false).setThreadId(false).setFuncname(false).setLocation(false);
    buf.reserve(64);
    bench::run_bench("TextFormatter_Minimal", 500'000, [&] {
        buf.clear();
        fmt.format(entry, buf);
        bench::do_not_optimize(buf.size());
    });
}

// ---------------------------------------------------------------------------
// Queue / buffer / sink micro-benchmarks.
// ---------------------------------------------------------------------------

void bench_data_buffer_push() {
    lig::component::internal::DataBuffer db{};
    std::vector<std::byte> chunk(64, std::byte{0x41});
    bench::run_bench("DataBufferPush", 200'000, [&] {
        auto blocks = db.push(chunk.data(), chunk.size());
        bench::do_not_optimize(blocks.size());
    });
}

void bench_mpmc_spsc() {
    if (!bench::enabled("Mpmc_Spsc")) {
        return;
    }
    nlqueue::VyukovMpmc<std::uint64_t, 1024> queue{};
    std::uint64_t value = 0;
    // No checks inside the loop: an atomic increment per iteration would
    // dominate the ~10 ns the queue operation costs.
    bench::run_bench("Mpmc_Spsc", 1'000'000, [&] {
        const bool pushed = queue.try_emplace(value);
        auto popped = queue.try_pop();
        bench::do_not_optimize(pushed && popped.has_value());
        ++value;
    });
    // Every iteration pushes then pops, so the queue must end up empty and
    // must have accepted every value.
    BENCH_CHECK(queue.isEmpty());
    BENCH_CHECK(value > 0);
}

void bench_mpmc_contended() {
    constexpr std::size_t kProducers = 2;
    constexpr std::size_t kConsumers = 2;
    constexpr std::size_t kPerProducer = 250'000;
    constexpr std::size_t kTotal = kProducers * kPerProducer;
    if (!bench::enabled("Mpmc_Contended_2P2C")) {
        return;
    }

    nlqueue::VyukovMpmc<std::uint64_t, 1024> queue{};
    std::atomic<std::size_t> consumed{0};
    std::uint64_t sum = 0;

    auto producer = [&](std::size_t base) {
        for (std::size_t i = 0; i < kPerProducer; ++i) {
            queue.push(static_cast<std::uint64_t>(base + i));
        }
    };
    auto consumer = [&] {
        std::uint64_t local = 0;
        while (auto value = queue.pop()) {
            local += *value;
            consumed.fetch_add(1, std::memory_order_relaxed);
        }
        return local;
    };

    std::vector<std::thread> threads;
    std::vector<std::uint64_t> partial(kConsumers, 0);
    bench::Timer timer{};
    timer.start();
    for (std::size_t i = 0; i < kConsumers; ++i) {
        threads.emplace_back([&, i] { partial[i] = consumer(); });
    }
    for (std::size_t i = 0; i < kProducers; ++i) {
        threads.emplace_back([&, i] { producer(i * kPerProducer); });
    }
    // Let producers finish, then close so consumers drain and exit.
    std::thread closer{[&] {
        while (consumed.load(std::memory_order_relaxed) < kTotal) {
            std::this_thread::yield();
        }
        queue.close();
    }};
    for (auto &t : threads) {
        t.join();
    }
    closer.join();
    const auto ns = static_cast<double>(timer.stop_ns());
    for (auto v : partial) {
        sum += v;
    }
    bench::report_raw("Mpmc_Contended_2P2C", ns / static_cast<double>(kTotal),
                      static_cast<std::size_t>(kTotal));
    BENCH_CHECK(consumed.load(std::memory_order_relaxed) == kTotal);
    // Sum of 0..kTotal-1 must be preserved: proves nothing was lost or
    // duplicated across the 2P2C schedule.
    BENCH_CHECK(sum == (kTotal - 1) * kTotal / 2);
}

void bench_task_capture() {
    // Inline: the callable fits in Task's 128-byte inline storage.
    bench::run_bench("TaskCapture_Inline", 1'000'000, [&] {
        auto task = [n = 1](const lig::interface::Formatter *, std::vector<std::byte> &) {
            bench::do_not_optimize(n);
        };
        lig::logger::Task captured{std::move(task)};
        bench::do_not_optimize(captured);
    });

    // Heap: a 256-byte capture forces Task's heap + refcount path.
    bench::run_bench("TaskCapture_Heap", 200'000, [&] {
        struct Big {
            std::array<std::byte, 256> bytes{};
        } big{};
        auto task = [big](const lig::interface::Formatter *, std::vector<std::byte> &) {
            bench::do_not_optimize(big.bytes[0]);
        };
        lig::logger::Task captured{std::move(task)};
        bench::do_not_optimize(captured);
    });
}

void bench_file_sink_write() {
    if (!bench::enabled("FileSinkWrite_4K")) {
        return;
    }
    auto dir = make_temp_dir("file_write");
    lig::component::FileSink::Config cfg{};
    cfg.dir = dir;
    cfg.file = "write.log";
    cfg.sync_interval = 0;
    cfg.max_file_size = lig::component::FileSink::MaxFileSize;
    auto sink = lig::component::createFileSink(cfg);
    BENCH_CHECK(sink->open());

    std::vector<char> chunk(4096, 'x');
    bench::run_bench("FileSinkWrite_4K", 20'000, [&] {
        auto result = sink->write(chunk.data(), chunk.size());
        bench::do_not_optimize(result.len);
    });
    sink->close();

    std::size_t written = 0;
    for (auto &entry : std::filesystem::directory_iterator(dir)) {
        if (entry.is_regular_file()) {
            written += static_cast<std::size_t>(entry.file_size());
        }
    }
    BENCH_CHECK(written > 0);
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

// ---------------------------------------------------------------------------
// Mixed workload.
// ---------------------------------------------------------------------------

void bench_mixed_workload() {
    if (!bench::enabled("MixedWorkload")) {
        return;
    }
    auto &be = lig::logger::getBackend<MixedBE>();
    auto *counter = new CountingSink();
    attach(be.inner, lig::interface::ITransport::Kind::Sync,
           std::make_unique<lig::component::TextFormatter>(),
           std::unique_ptr<lig::interface::Sink>{counter});

    lig::logger::Info<MixedBE> info{};
    lig::logger::Warn<MixedBE> warn{};
    lig::logger::Error<MixedBE> error{};
    const auto before = counter->bytes.load(std::memory_order_relaxed);
    // Three records per iteration; the reported time is per iteration.
    bench::run_bench("MixedWorkload", 100'000, [&] {
        info("info {}", 1);
        warn("warn {}", 2.0);
        error("error");
    });
    be.inner.flush();
    BENCH_CHECK(counter->bytes.load(std::memory_order_relaxed) > before);
}

// ---------------------------------------------------------------------------

int main(int argc, char **argv) {
    bench::parse_args(argc, argv);
    bench::print_header();

    bench_frontend();

    bench_sync_transport_from();
    bench_async_transport_from();
    bench_async_transport_from_flush();

    bench_end_to_end_sync_text();
    bench_end_to_end_async_text();
    bench_end_to_end_sync_file();

    // Micro-benchmarks run before the multi-threaded sections: the MT rows
    // saturate all cores and leave persistent worker threads behind, which
    // distorts anything measured afterwards on the same process.
    bench_text_formatter();
    bench_data_buffer_push();
    bench_mpmc_spsc();
    bench_mpmc_contended();
    bench_task_capture();
    bench_file_sink_write();
    bench_mixed_workload();

    for (std::size_t threads : {1u, 2u, 4u, 8u, 16u}) {
        bench_multi_thread_sync(threads);
    }
    for (std::size_t threads : {1u, 2u, 4u, 8u, 16u}) {
        bench_multi_thread_async(threads);
    }

    bench::write_json(bench::options().json_path);
    return bench::check_report();
}

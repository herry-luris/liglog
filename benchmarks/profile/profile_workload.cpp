// Profiling workload for liglog.
//
// Runs one hot path at a time on the main thread for a fixed number of seconds
// while prof::Sampler records stack samples, then writes the raw samples to
// CSV. `symbolize.ps1` turns the CSV into a flat profile.
//
// Usage:
//   bench_profile [--seconds N] [--interval-us N] [--out PATH]
//
// Build with -g (the CMake target does) so llvm-symbolizer can resolve
// inlined frames back to source lines.

#include "profiler.hpp"

#include "lig.hpp"
#include "nlqueue/mpmc.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

template <typename T> inline void prof_do_not_optimize(T const &value) {
#if defined(__GNUC__) || defined(__clang__)
    asm volatile("" : : "r,m"(value) : "memory");
#else
    volatile const void *pointer = &value;
    (void)pointer;
#endif
}

using Clock = std::chrono::steady_clock;

struct NullSink final : lig::interface::Sink {
    std::atomic<std::size_t> bytes{0};
    auto write(const void *, std::size_t len) -> WriteRes final {
        bytes.fetch_add(len, std::memory_order_relaxed);
        return WriteRes{len, {}};
    }
    auto is_valid() const noexcept -> bool final { return true; }
};

// Front-end only: the backend has no transport, so the Task is built and
// destroyed without formatting.
template <typename Tag> struct FrontendBackend : lig::interface::IBackend<FrontendBackend<Tag>> {
    friend struct lig::interface::IBackend<FrontendBackend<Tag>>;
    lig::InnerBackend inner{};
    std::atomic<std::size_t> submitted{0};

    void submit_impl(lig::logger::Task &&task) {
        submitted.fetch_add(1, std::memory_order_relaxed);
        inner.submit(std::move(task));
    }
};

// Sync transport + real TextFormatter + null sink: the whole end-to-end path.
template <typename Tag> struct SyncBackend : lig::interface::IBackend<SyncBackend<Tag>> {
    friend struct lig::interface::IBackend<SyncBackend<Tag>>;
    lig::InnerBackend inner{};
    NullSink *sink{};

    void submit_impl(lig::logger::Task &&task) { inner.submit(std::move(task)); }
};

using FrontendBE = FrontendBackend<struct ProfFrontendTag>;
using SyncBE = SyncBackend<struct ProfSyncTag>;

struct Options {
    double seconds{2.0};
    std::uint32_t interval_us{200};
    std::string out{"profile_raw.csv"};
};

auto parse(int argc, char **argv) -> Options {
    Options options{};
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg{argv[i]};
        auto next = [&]() -> std::string {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "%s needs a value\n", argv[i]);
                std::exit(2);
            }
            return std::string{argv[++i]};
        };
        if (arg == "--seconds") {
            options.seconds = std::atof(next().c_str());
        } else if (arg == "--interval-us") {
            options.interval_us = static_cast<std::uint32_t>(std::atoi(next().c_str()));
        } else if (arg == "--out") {
            options.out = next();
        } else if (arg == "--help" || arg == "-h") {
            std::printf("usage: bench_profile [--seconds N] [--interval-us N] [--out PATH]\n");
            std::exit(0);
        } else {
            std::fprintf(stderr, "unknown argument: %s\n", argv[i]);
            std::exit(2);
        }
    }
    return options;
}

/// Run `body` in blocks of 1024 until the deadline; returns the iteration count.
template <typename Body> auto run_for(double seconds, Body &&body) -> std::uint64_t {
    const auto deadline = Clock::now() + std::chrono::duration_cast<Clock::duration>(
                                            std::chrono::duration<double>{seconds});
    std::uint64_t iterations = 0;
    do {
        for (int i = 0; i < 1024; ++i) {
            body();
        }
        iterations += 1024;
    } while (Clock::now() < deadline);
    return iterations;
}

/// One scenario: name plus a body that performs exactly one operation.
struct Scenario {
    std::uint32_t id;
    const char *name;
    void (*body)(void *);
};

struct FrontendState {
    lig::logger::Info<FrontendBE> log{};
    int value{42};
    double ratio{3.14};
    const char *text{"abc"};
};

} // namespace

int main(int argc, char **argv) {
    const Options options = parse(argc, argv);

    // ---- backends -------------------------------------------------------
    auto &frontend = lig::logger::getBackend<FrontendBE>();
    auto &sync = lig::logger::getBackend<SyncBE>();

    auto *sink = new NullSink();
    {
        std::unique_ptr<const lig::interface::Formatter> formatter =
            std::make_unique<lig::component::TextFormatter>();
        std::unique_ptr<lig::interface::Sink> owned_sink{sink};
        std::vector<std::unique_ptr<lig::interface::Sink>> sinks{};
        sinks.push_back(std::move(owned_sink));
        sync.inner.add_entity(lig::interface::ITransport::Kind::Sync, formatter, sinks, 64 * 1024);
        sync.inner.start();
    }

    lig::logger::g_level.store(lig::Level::Trace, std::memory_order_relaxed);

    // ---- shared state for the bodies -----------------------------------
    static FrontendState frontend_state{};
    static lig::logger::Info<SyncBE> sync_log{};
    static lig::component::TextFormatter text_formatter{};
    static lig::component::TextFormatter minimal_formatter{};
    static lig::LogEntry entry{};
    static std::vector<std::byte> format_buffer{};
    static nlqueue::VyukovMpmc<std::uint64_t, 1024> queue{};
    static lig::component::internal::DataBuffer data_buffer{};
    static std::vector<std::byte> chunk(64, std::byte{0x41});
    static std::uint64_t queue_value{0};

    minimal_formatter.status.setTimeStamp(false).setThreadId(false).setFuncname(false);
    minimal_formatter.status.setLocation(false);

    entry.head.level = lig::Level::Info;
    entry.head.line = 42;
    entry.head.thread_id = 1234;
    entry.head.filename = "profile_workload.cpp";
    entry.head.funcname = "scenario";
    entry.head.now = std::chrono::floor<std::chrono::milliseconds>(
        std::chrono::system_clock::now());
    entry.body = "hello, world";
    format_buffer.reserve(256);

    struct BigCapture {
        std::array<std::byte, 256> bytes{};
    };

    const Scenario scenarios[] = {
        {1, "frontend_noargs",
         [](void *) {
             frontend_state.log("hello, world");
         }},
        {2, "frontend_mixed",
         [](void *) {
             frontend_state.log("v={} f={} s={}", frontend_state.value, frontend_state.ratio,
                                frontend_state.text);
         }},
        {3, "sync_text_end_to_end",
         [](void *) {
             sync_log("hello, world");
         }},
        {4, "text_formatter_full",
         [](void *) {
             format_buffer.clear();
             text_formatter.format(entry, format_buffer);
             prof_do_not_optimize(format_buffer.size());
         }},
        {5, "text_formatter_minimal",
         [](void *) {
             format_buffer.clear();
             minimal_formatter.format(entry, format_buffer);
             prof_do_not_optimize(format_buffer.size());
         }},
        {6, "mpmc_spsc",
         [](void *) {
             queue.try_emplace(queue_value);
             auto popped = queue.try_pop();
             prof_do_not_optimize(popped.has_value());
             ++queue_value;
         }},
        {7, "data_buffer_push",
         [](void *) {
             auto blocks = data_buffer.push(chunk.data(), chunk.size());
             prof_do_not_optimize(blocks.size());
         }},
        {8, "task_heap_capture",
         [](void *) {
             // 256-byte capture: exceeds Task::InlineSize (128) and takes the
             // heap + refcount path.
             auto task = [copy = BigCapture{}](const lig::interface::Formatter *,
                                               std::vector<std::byte> &) {
                 prof_do_not_optimize(copy.bytes[0]);
             };
             lig::logger::Task captured{std::move(task)};
             prof_do_not_optimize(captured);
         }},
        {9, "task_inline_capture",
         [](void *) {
             auto task = [n = 1](const lig::interface::Formatter *, std::vector<std::byte> &) {
                 prof_do_not_optimize(n);
             };
             lig::logger::Task captured{std::move(task)};
             prof_do_not_optimize(captured);
         }},
    };

    prof::Sampler sampler{};
    std::printf("%-26s %10s %14s %10s\n", "scenario", "samples", "iterations", "ns/op");
    std::printf("%s\n", std::string(64, '-').c_str());
    sampler.start(options.interval_us);

    for (const auto &scenario : scenarios) {
        // Warm up outside the sampling window: allocates TLS, grows buffers.
        for (int i = 0; i < 2000; ++i) {
            scenario.body(nullptr);
        }
        sampler.set_scenario(scenario.id);
        const auto sample_begin = sampler.count();
        const auto begin = Clock::now();
        const auto iterations = run_for(options.seconds, [&] { scenario.body(nullptr); });
        const auto elapsed = std::chrono::duration<double>(Clock::now() - begin).count();
        sampler.set_scenario(0);
        const auto samples = sampler.count() - sample_begin;

        const double ns_per_op = elapsed * 1e9 / static_cast<double>(iterations);
        std::printf("%-26s %10zu %14llu %10.2f\n", scenario.name, samples,
                    static_cast<unsigned long long>(iterations), ns_per_op);
        std::fflush(stdout);
    }

    sampler.stop();

    if (!sampler.write_csv(options.out)) {
        std::fprintf(stderr, "cannot write %s\n", options.out.c_str());
        return 1;
    }

    // Metadata for the symbolizer: the PE preferred base lets it turn
    // module-relative offsets into file addresses despite ASLR.
    const std::string meta_path = options.out + ".meta";
    if (std::FILE *meta = std::fopen(meta_path.c_str(), "w")) {
        std::fprintf(meta, "preferred_base=0x%llx\n",
                     static_cast<unsigned long long>(sampler.preferred_base()));
        std::fprintf(meta, "samples=%zu\n", sampler.count());
        std::fprintf(meta, "dropped=%zu\n", sampler.dropped());
        std::fprintf(meta, "external_leaf=%zu\n", sampler.external_leaf_samples());
        for (const auto &scenario : scenarios) {
            std::fprintf(meta, "scenario=%u,%s\n", scenario.id, scenario.name);
        }
        std::fclose(meta);
    }

    std::fprintf(stderr, "wrote %s (%zu samples, %zu dropped, %zu external leaf)\n",
                 options.out.c_str(), sampler.count(), sampler.dropped(),
                 sampler.external_leaf_samples());
    return 0;
}

// In-process statistical sampling profiler for liglog (Windows).
//
// Why this exists: the usual Windows sampling tools are unavailable here.
// Windows Performance Recorder / ETW kernel logging requires administrator
// rights, and LLDB's attach path is refused by the environment. This sampler
// therefore lives inside the benchmark process: it suspends the thread under
// test at a fixed interval, captures its instruction pointer and unwinds the
// stack with `RtlVirtualUnwind`, and records module-relative addresses. A
// separate step (symbolize.ps1) resolves those addresses to functions with
// llvm-symbolizer.
//
// Design constraints that matter for correctness:
//   - The sampler thread must not allocate while the target is suspended (the
//     target may hold the heap lock). Samples go into a fixed-size buffer
//     allocated up front.
//   - Samples are only recorded for addresses inside the main executable.
//     Frames in system DLLs (ntdll, ucrtbase) are counted separately so the
//     output can state how much time was spent outside the library.
//   - Addresses are stored relative to the module's load base, and the
//     PE header's preferred base is recorded so the symbolizer can map them
//     back to file addresses despite ASLR.
//
// Usage:
//     prof::Sampler sampler{};
//     sampler.start(200);            // sample every 200 us
//     sampler.set_scenario(1);
//     ... run workload on the calling thread ...
//     sampler.set_scenario(0);
//     sampler.stop();
//     sampler.write_csv("profile_raw.csv");
//
// Output CSV: scenario,depth,rva0,...,rva7

#pragma once

#if !defined(_WIN32)
#error "prof::Sampler is Windows-only; use perf/gprof on this platform"
#endif

#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#include <Windows.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace prof {

struct Sample {
    std::uint32_t scenario{0};
    std::uint32_t depth{0};
    std::uint32_t rva[8]{};
};

class Sampler {
  public:
    static constexpr std::uint32_t kMaxDepth = 8;

    explicit Sampler(std::size_t capacity = 1'000'000) : capacity_{capacity} {
        samples_.resize(capacity_);
        auto *module = reinterpret_cast<std::uint8_t *>(GetModuleHandleW(nullptr));
        base_ = reinterpret_cast<std::uintptr_t>(module);
        preferred_base_ = read_preferred_base(module);
        image_size_ = read_image_size(module);
        target_thread_ = GetCurrentThreadId();
    }

    ~Sampler() { stop(); }

    Sampler(const Sampler &) = delete;
    auto operator=(const Sampler &) -> Sampler & = delete;

    /// Start sampling `target_thread_` every `interval_us` microseconds.
    auto start(std::uint32_t interval_us = 200) -> bool {
        if (running_.exchange(true)) {
            return false;
        }
        interval_ = interval_us;
        target_handle_ = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT |
                                        THREAD_QUERY_INFORMATION,
                                    FALSE, target_thread_);
        if (!target_handle_) {
            running_.store(false);
            return false;
        }
        worker_ = std::thread{[this] { loop(); }};
        return true;
    }

    void stop() {
        if (!running_.exchange(false)) {
            return;
        }
        if (worker_.joinable()) {
            worker_.join();
        }
        if (target_handle_) {
            CloseHandle(target_handle_);
            target_handle_ = nullptr;
        }
    }

    void set_scenario(std::uint32_t scenario) {
        scenario_.store(scenario, std::memory_order_relaxed);
    }

    [[nodiscard]] auto count() const -> std::size_t { return count_.load(); }
    [[nodiscard]] auto dropped() const -> std::size_t { return dropped_.load(); }
    [[nodiscard]] auto samples() const -> const std::vector<Sample> & { return samples_; }
    [[nodiscard]] auto preferred_base() const -> std::uintptr_t { return preferred_base_; }
    [[nodiscard]] auto external_leaf_samples() const -> std::size_t {
        return external_leaf_.load();
    }

    /// Write the raw samples as CSV. Addresses are module-relative offsets.
    auto write_csv(const std::string &path) const -> bool {
        std::FILE *file = std::fopen(path.c_str(), "w");
        if (!file) {
            return false;
        }
        std::fprintf(file, "scenario,depth");
        for (std::uint32_t i = 0; i < kMaxDepth; ++i) {
            std::fprintf(file, ",rva%u", i);
        }
        std::fprintf(file, "\n");
        const std::size_t n = count_.load();
        for (std::size_t i = 0; i < n; ++i) {
            const auto &sample = samples_[i];
            std::fprintf(file, "%u,%u", sample.scenario, sample.depth);
            for (std::uint32_t frame = 0; frame < kMaxDepth; ++frame) {
                std::fprintf(file, ",%u", frame < sample.depth ? sample.rva[frame] : 0u);
            }
            std::fprintf(file, "\n");
        }
        std::fclose(file);
        return true;
    }

  private:
    static auto read_preferred_base(const std::uint8_t *module) -> std::uintptr_t {
        if (!module) {
            return 0;
        }
        const auto *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(module);
        if (dos->e_magic != IMAGE_DOS_SIGNATURE) {
            return 0;
        }
        const auto *nt = reinterpret_cast<const IMAGE_NT_HEADERS *>(module + dos->e_lfanew);
        if (nt->Signature != IMAGE_NT_SIGNATURE) {
            return 0;
        }
        return static_cast<std::uintptr_t>(nt->OptionalHeader.ImageBase);
    }

    static auto read_image_size(const std::uint8_t *module) -> std::size_t {
        if (!module) {
            return 0;
        }
        const auto *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(module);
        if (dos->e_magic != IMAGE_DOS_SIGNATURE) {
            return 0;
        }
        const auto *nt = reinterpret_cast<const IMAGE_NT_HEADERS *>(module + dos->e_lfanew);
        return nt->OptionalHeader.SizeOfImage;
    }

    void loop() {
        // Windows' default timer granularity would turn a 200 us sleep into
        // ~15 ms, which starves the sampler. Wake with a short sleep and then
        // spin the last millisecond: the sampler thread burns one core while
        // profiling, which is an accepted cost of a sampling profiler.
        const auto period = std::chrono::microseconds{interval_};
        auto next = std::chrono::steady_clock::now();
        while (running_.load(std::memory_order_relaxed)) {
            next += period;
            for (;;) {
                const auto now = std::chrono::steady_clock::now();
                if (now >= next) {
                    break;
                }
                const auto left = next - now;
                if (left > std::chrono::milliseconds{2}) {
                    std::this_thread::sleep_for(left - std::chrono::milliseconds{1});
                } else {
                    std::this_thread::yield();
                }
            }
            if (!running_.load(std::memory_order_relaxed)) {
                break;
            }
            sample_once();
        }
    }

    void sample_once() {
        const auto scenario = scenario_.load(std::memory_order_relaxed);
        if (scenario == 0 || !target_handle_) {
            return;
        }
        if (SuspendThread(target_handle_) == static_cast<DWORD>(-1)) {
            dropped_.fetch_add(1);
            return;
        }
        CONTEXT context{};
        context.ContextFlags = CONTEXT_FULL;
        if (GetThreadContext(target_handle_, &context) != 0) {
            capture(context, scenario);
        } else {
            dropped_.fetch_add(1);
        }
        ResumeThread(target_handle_);
    }

    void capture(CONTEXT context, std::uint32_t scenario) {
        const std::size_t index = count_.load(std::memory_order_relaxed);
        if (index >= capacity_) {
            dropped_.fetch_add(1);
            return;
        }

        Sample sample{};
        sample.scenario = scenario;

        std::uint64_t pc = context.Rip;
        CONTEXT walk = context;
        for (std::uint32_t depth = 0; depth < kMaxDepth; ++depth) {
            if (pc < base_ || pc >= base_ + image_size_) {
                if (depth == 0) {
                    // Leaf is in a DLL (allocator, ntdll, iostream): count it,
                    // but there is nothing to symbolize.
                    external_leaf_.fetch_add(1);
                }
                break;
            }
            sample.rva[depth] = static_cast<std::uint32_t>(pc - base_);
            sample.depth = depth + 1;

            DWORD64 image_base = 0;
            PRUNTIME_FUNCTION function = RtlLookupFunctionEntry(pc, &image_base, nullptr);
            if (!function) {
                break;
            }
            PVOID handler_data = nullptr;
            DWORD64 frame = 0;
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, image_base, pc, function, &walk, &handler_data,
                             &frame, nullptr);
            if (walk.Rip == 0 || walk.Rip == pc) {
                break;
            }
            pc = walk.Rip;
        }

        if (sample.depth == 0) {
            // Leaf is in a DLL (allocator, ntdll, CRT): there is nothing to
            // symbolize, but the sample still counts towards "outside the
            // executable" for this scenario.
            external_leaf_.fetch_add(1);
        }
        samples_[index] = sample;
        count_.store(index + 1, std::memory_order_release);
    }

    std::size_t capacity_{};
    std::vector<Sample> samples_{};
    std::uintptr_t base_{};
    std::uintptr_t preferred_base_{};
    std::size_t image_size_{};
    DWORD target_thread_{};
    HANDLE target_handle_{nullptr};
    std::uint32_t interval_{200};

    std::atomic<bool> running_{false};
    std::atomic<std::uint32_t> scenario_{0};
    std::atomic<std::size_t> count_{0};
    std::atomic<std::size_t> dropped_{0};
    std::atomic<std::size_t> external_leaf_{0};
    std::thread worker_{};
};

} // namespace prof

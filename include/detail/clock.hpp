#pragma once
#include <chrono>
#include <cstdint>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#else
#include <time.h>
#endif

namespace lig::detail {

/// Wall-clock sources used by the front-end to stamp `LogHead::now`.
///
/// This header is the only place in the library that reads the system clock. A
/// different source (a test clock, a hardware counter, a fake clock in tests)
/// can be substituted by providing a type with the same contract and changing
/// the `Clock` alias below; nothing else in the front-end has to change.
///
/// Contract:
///   - `time_point` is `system_clock` with millisecond duration, so timestamps
///     compare and format exactly like `std::chrono::floor<milliseconds>` of
///     `system_clock::now()`.
///   - `now()` is `noexcept`, callable from any thread, and cheap: it is on the
///     hot path of every log call.

using ClockTimePoint =
    std::chrono::time_point<std::chrono::system_clock, std::chrono::milliseconds>;

/// Default source: accurate to well under a millisecond on every platform.
///
///   - Windows: `GetSystemTimePreciseAsFileTime` combines the system time with
///     the performance counter. It costs ~21 ns including conversion, versus
///     ~28 ns for `system_clock::now()` on MinGW (which adds wrappers on top of
///     the same API).
///   - Linux: `CLOCK_REALTIME_COARSE` from the vDSO, ~5 ns. Its resolution is
///     one tick (1 ms by default), which is exactly the resolution of
///     `LogHead::now`.
///   - Other platforms: `system_clock::now()`.
struct SystemClockSource {
    using time_point = ClockTimePoint;
    static auto now() noexcept -> time_point;
};

#if defined(_WIN32)
inline auto SystemClockSource::now() noexcept -> time_point {
    FILETIME file_time{};
    ::GetSystemTimePreciseAsFileTime(&file_time);
    const std::uint64_t ticks = (static_cast<std::uint64_t>(file_time.dwHighDateTime) << 32) |
                                static_cast<std::uint64_t>(file_time.dwLowDateTime);
    // 100 ns intervals since 1601-01-01 -> milliseconds since 1970-01-01.
    constexpr std::uint64_t kUnixEpochInFileTime = 116444736000000000ull;
    const auto millis = static_cast<std::int64_t>((ticks - kUnixEpochInFileTime) / 10000ull);
    return time_point{std::chrono::milliseconds{millis}};
}
#elif defined(CLOCK_REALTIME_COARSE)
inline auto SystemClockSource::now() noexcept -> time_point {
    timespec ts{};
    ::clock_gettime(CLOCK_REALTIME_COARSE, &ts);
    const auto millis = static_cast<std::int64_t>(ts.tv_sec) * 1000 +
                        static_cast<std::int64_t>(ts.tv_nsec / 1000000);
    return time_point{std::chrono::milliseconds{millis}};
}
#else
inline auto SystemClockSource::now() noexcept -> time_point {
    return std::chrono::floor<std::chrono::milliseconds>(std::chrono::system_clock::now());
}
#endif

/// Opt-in source for callers that prefer the cheapest possible timestamp over
/// accuracy: on Windows `GetSystemTimeAsFileTime` costs ~5 ns but is only
/// refreshed once per system clock tick (~15.6 ms by default). That is coarse
/// enough to make log timestamps noticeably lag wall time, so it is not the
/// default. On other platforms it is identical to `SystemClockSource`.
struct CoarseClockSource {
    using time_point = ClockTimePoint;
    static auto now() noexcept -> time_point;
};

#if defined(_WIN32)
inline auto CoarseClockSource::now() noexcept -> time_point {
    FILETIME file_time{};
    ::GetSystemTimeAsFileTime(&file_time);
    const std::uint64_t ticks = (static_cast<std::uint64_t>(file_time.dwHighDateTime) << 32) |
                                static_cast<std::uint64_t>(file_time.dwLowDateTime);
    constexpr std::uint64_t kUnixEpochInFileTime = 116444736000000000ull;
    const auto millis = static_cast<std::int64_t>((ticks - kUnixEpochInFileTime) / 10000ull);
    return time_point{std::chrono::milliseconds{millis}};
}
#else
inline auto CoarseClockSource::now() noexcept -> time_point {
    return SystemClockSource::now();
}
#endif

/// Extension point: substitute another clock source here (a test clock, a
/// monotonic counter with a wall-clock offset, ...).
using Clock = SystemClockSource;

} // namespace lig::detail

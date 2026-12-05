// Minimal test harness for liglog. No external framework.
//
// Usage:
//   TEST(name);                          // call a `void name()` function
//   ASSERT(condition);                   // record one assertion
//   ASSERT_EQUAL(actual, expected);      // record one assertion, print both
//                                              values on mismatch
//   return report();                     // 0 if everything passed, 1 otherwise
//
// Assertions are recorded, not fatal: a test keeps running after a failure so
// one run reports every broken expectation. An exception thrown by a test is
// caught, recorded as a failure, and the remaining tests still run.
//
// Output goes to stdout (stderr for failures). NOTE: on Windows
// `lig::component::ConsoleSink`'s destructor closes the process's std handle
// (src/sink.cpp), which silences whatever the owning process writes
// afterwards. Test binaries therefore never construct a ConsoleSink outside
// the dedicated child process in tests/sink.cpp.

#pragma once
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <exception>
#include <ostream>
#include <sstream>
#include <string>
#include <string_view>
#include <type_traits>

namespace test {

inline std::atomic<std::size_t> passed{0};
inline std::atomic<std::size_t> failed{0};

/// Render a value for a failure message. Enums print numerically (their
/// underlying value), string-like types print verbatim, anything streamable
/// uses `operator<<`.
template <typename T> auto show(const T &value) -> std::string {
    using U = std::remove_cvref_t<T>;
    if constexpr (std::is_enum_v<U>) {
        return std::to_string(static_cast<long long>(value));
    } else if constexpr (std::is_same_v<U, std::string> || std::is_same_v<U, std::string_view>) {
        return std::string{value};
    } else if constexpr (requires(const U &v, std::ostream &os) { os << v; }) {
        std::ostringstream stream;
        stream << value;
        return stream.str();
    } else {
        return "<unprintable>";
    }
}

inline void record(bool ok, const char *expression, const char *file, int line) {
    if (ok) {
        passed.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    failed.fetch_add(1, std::memory_order_relaxed);
    std::fprintf(stderr, "%s:%d: assertion failed: %s\n", file, line, expression);
    std::fflush(stderr);
}

inline void record_mismatch(const char *lhs_expr, const std::string &lhs, const char *rhs_expr,
                            const std::string &rhs, const char *file, int line) {
    std::fprintf(stderr, "%s:%d: values differ\n    lhs %s = %s\n    rhs %s = %s\n", file, line,
                 lhs_expr, lhs.c_str(), rhs_expr, rhs.c_str());
    std::fflush(stderr);
}

template <typename Fn> void run_test(const char *name, Fn &&body) {
    std::printf("[ RUN      ] %s\n", name);
    std::fflush(stdout);
    const auto start = std::chrono::steady_clock::now();
    try {
        body();
    } catch (const std::exception &e) {
        failed.fetch_add(1, std::memory_order_relaxed);
        std::fprintf(stderr, "%s: unexpected exception: %s\n", name, e.what());
    } catch (...) {
        failed.fetch_add(1, std::memory_order_relaxed);
        std::fprintf(stderr, "%s: unexpected unknown exception\n", name);
    }
    const auto elapsed = std::chrono::duration<double, std::milli>(
                             std::chrono::steady_clock::now() - start)
                             .count();
    std::printf("[   DONE   ] %-42s %8.3f ms\n", name, elapsed);
    std::fflush(stdout);
}

inline auto report() -> int {
    const auto ok = passed.load(std::memory_order_relaxed);
    const auto bad = failed.load(std::memory_order_relaxed);
    std::printf("\n%zu assertions passed, %zu failed\n", ok, bad);
    if (bad == 0) {
        std::printf("ALL TESTS PASSED\n");
        return 0;
    }
    std::printf("TESTS FAILED\n");
    return 1;
}

} // namespace test

#define ASSERT(condition)                                                                          \
    do {                                                                                           \
        ::test::record(static_cast<bool>(condition), #condition, __FILE__, __LINE__);              \
    } while (false)

#define ASSERT_EQUAL(actual, expected)                                                             \
    do {                                                                                           \
        const auto &liglog_test_actual = (actual);                                                 \
        const auto &liglog_test_expected = (expected);                                             \
        const bool liglog_test_ok = (liglog_test_actual == liglog_test_expected);                  \
        if (!liglog_test_ok) {                                                                     \
            ::test::record_mismatch(#actual, ::test::show(liglog_test_actual), #expected,          \
                                    ::test::show(liglog_test_expected), __FILE__, __LINE__);       \
        }                                                                                          \
        ::test::record(liglog_test_ok, #actual " == " #expected, __FILE__, __LINE__);              \
    } while (false)

#define TEST(function) ::test::run_test(#function, [&] { function(); })

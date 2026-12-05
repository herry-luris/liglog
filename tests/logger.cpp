// Tests for logger.hpp.
//
// Coverage:
//   - getThreadId:        non-zero and stable on one thread
//   - Task:               empty state; inline callable; move ctor/assign;
//                         copy ctor/assign (inline and heap/refcount path);
//                         self copy/move assignment; destroying one copy of a
//                         heap task leaves the other usable
//   - getBackend:         returns the same singleton on repeated calls
//   - Log:                submits exactly one task; captures LogHead (level,
//                         line, file, function, thread id, timestamp);
//                         formats via vformat; captures arguments by value;
//                         zero-argument path copies the format string;
//                         runtime level filter boundary is `level >= g_level`

#include "logger.hpp"
#include "test_help.hpp"

#include <array>
#include <chrono>
#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

// Backend that captures the last submitted Task for inspection.
struct DummyBE : lig::interface::IBackend<DummyBE> {
    friend struct lig::interface::IBackend<DummyBE>;

    lig::logger::Task received{};
    int count = 0;

  private:
    void submit_impl(lig::logger::Task &&task) {
        received = std::move(task);
        ++count;
    }
};

// Formatter that copies entry.body into buf, so a test can assert on the
// formatted body without depending on any real formatter.
struct BodyFormatter final : lig::interface::Formatter {
    void format(const lig::LogEntry &entry, std::vector<std::byte> &buf) const final {
        const auto *first = reinterpret_cast<const std::byte *>(entry.body.data());
        buf.insert(buf.end(), first, first + entry.body.size());
    }
};

// Formatter that remembers the last LogHead it was handed.
struct HeadFormatter final : lig::interface::Formatter {
    mutable lig::LogHead head{};
    mutable bool called{false};

    void format(const lig::LogEntry &entry, std::vector<std::byte> &buf) const final {
        head = entry.head;
        called = true;
        const auto *first = reinterpret_cast<const std::byte *>(entry.body.data());
        buf.insert(buf.end(), first, first + entry.body.size());
    }
};

auto bytes_to_string(const std::vector<std::byte> &buf) -> std::string {
    return std::string{reinterpret_cast<const char *>(buf.data()), buf.size()};
}

/// Invoke `task` with `BodyFormatter` and return the body it produced.
auto run_task(const lig::logger::Task &task) -> std::string {
    BodyFormatter formatter{};
    std::vector<std::byte> out{};
    task(&formatter, out);
    return bytes_to_string(out);
}

struct BigCapture {
    std::array<std::byte, 256> data{};
};

} // namespace

void test_get_thread_id_non_zero_and_stable() {
    const auto first = lig::logger::getThreadId();
    ASSERT(first != 0);
    ASSERT_EQUAL(lig::logger::getThreadId(), first);
}

void test_task_empty_is_false() {
    lig::logger::Task task{};
    ASSERT(!static_cast<bool>(task));
}

void test_task_move_from_empty_stays_empty() {
    lig::logger::Task empty{};
    lig::logger::Task moved{std::move(empty)};
    ASSERT(!static_cast<bool>(moved));
    ASSERT(!static_cast<bool>(empty));
}

void test_task_copy_from_empty_stays_empty() {
    lig::logger::Task empty{};
    lig::logger::Task copied{empty};
    ASSERT(!static_cast<bool>(copied));
}

void test_task_inline_lambda_invoked() {
    bool called = false;
    lig::logger::Task task = [&called](const lig::interface::Formatter *,
                                       std::vector<std::byte> &) { called = true; };
    ASSERT(static_cast<bool>(task));
    BodyFormatter formatter{};
    std::vector<std::byte> out{};
    task(&formatter, out);
    ASSERT(called);
}

void test_task_move_ctor_transfers() {
    bool called = false;
    lig::logger::Task first = [&called](const lig::interface::Formatter *,
                                        std::vector<std::byte> &) { called = true; };
    lig::logger::Task second{std::move(first)};
    ASSERT(static_cast<bool>(second));
    ASSERT(!static_cast<bool>(first));

    BodyFormatter formatter{};
    std::vector<std::byte> out{};
    second(&formatter, out);
    ASSERT(called);
}

void test_task_move_assign_replaces() {
    bool first_called = false;
    bool second_called = false;
    lig::logger::Task first = [&first_called](const lig::interface::Formatter *,
                                              std::vector<std::byte> &) { first_called = true; };
    lig::logger::Task second = [&second_called](const lig::interface::Formatter *,
                                                std::vector<std::byte> &) {
        second_called = true;
    };
    second = std::move(first);
    ASSERT(static_cast<bool>(second));
    ASSERT(!static_cast<bool>(first));

    BodyFormatter formatter{};
    std::vector<std::byte> out{};
    second(&formatter, out);
    ASSERT(first_called);
    ASSERT(!second_called);
}

void test_task_copy_ctor_inline_is_independent() {
    int calls = 0;
    lig::logger::Task first = [&calls](const lig::interface::Formatter *,
                                       std::vector<std::byte> &) { ++calls; };
    lig::logger::Task second{first};
    ASSERT(static_cast<bool>(first));
    ASSERT(static_cast<bool>(second));

    BodyFormatter formatter{};
    std::vector<std::byte> out{};
    first(&formatter, out);
    second(&formatter, out);
    ASSERT_EQUAL(calls, 2);
}

void test_task_copy_assign_inline() {
    bool first_called = false;
    bool second_called = false;
    lig::logger::Task first = [&first_called](const lig::interface::Formatter *,
                                              std::vector<std::byte> &) { first_called = true; };
    lig::logger::Task second = [&second_called](const lig::interface::Formatter *,
                                                std::vector<std::byte> &) {
        second_called = true;
    };
    second = first;

    BodyFormatter formatter{};
    std::vector<std::byte> out{};
    second(&formatter, out);
    ASSERT(first_called);
    ASSERT(!second_called);
}

void test_task_self_assignment_is_safe() {
    int calls = 0;
    lig::logger::Task task = [&calls](const lig::interface::Formatter *,
                                      std::vector<std::byte> &) { ++calls; };
    lig::logger::Task &alias = task;
    task = alias; // copy self-assignment
    ASSERT(static_cast<bool>(task));
    task = std::move(alias); // move self-assignment
    ASSERT(static_cast<bool>(task));

    BodyFormatter formatter{};
    std::vector<std::byte> out{};
    task(&formatter, out);
    ASSERT_EQUAL(calls, 1);
}

void test_task_heap_move_and_copy() {
    BigCapture big{};
    big.data[0] = std::byte{0xAB};
    std::string expected{"payload"};
    lig::logger::Task first = [big, expected](const lig::interface::Formatter *,
                                              std::vector<std::byte> &buf) {
        ASSERT_EQUAL(big.data[0], std::byte{0xAB});
        const auto *p = reinterpret_cast<const std::byte *>(expected.data());
        buf.insert(buf.end(), p, p + expected.size());
    };
    ASSERT(static_cast<bool>(first));

    // Copy while `first` is alive: both must be invocable.
    lig::logger::Task second{first};
    ASSERT_EQUAL(run_task(first), std::string{"payload"});
    ASSERT_EQUAL(run_task(second), std::string{"payload"});

    // Move, then drop the source; the destination owns the payload.
    lig::logger::Task third{std::move(second)};
    ASSERT(!static_cast<bool>(second));
    ASSERT_EQUAL(run_task(third), std::string{"payload"});
}

void test_task_heap_copy_outlives_source() {
    BigCapture big{};
    std::string expected{"still-here"};
    lig::logger::Task copy{};
    {
        lig::logger::Task source = [big, expected](const lig::interface::Formatter *,
                                                   std::vector<std::byte> &buf) {
            const auto *p = reinterpret_cast<const std::byte *>(expected.data());
            buf.insert(buf.end(), p, p + expected.size());
        };
        copy = source;
        ASSERT(static_cast<bool>(copy));
    }
    // `source` destroyed; the shared control block must keep the payload alive.
    ASSERT_EQUAL(run_task(copy), std::string{"still-here"});
}

void test_get_backend_returns_singleton() {
    auto &first = lig::logger::getBackend<DummyBE>();
    auto &second = lig::logger::getBackend<DummyBE>();
    ASSERT(&first == &second);
}

void test_log_submits_one_task_and_formats_body() {
    auto &backend = lig::logger::getBackend<DummyBE>();
    lig::logger::g_level.store(lig::Level::Trace, std::memory_order_relaxed);
    backend.count = 0;

    lig::logger::Log<lig::Level::Info, DummyBE> log{};
    log("hello {}", 42);
    ASSERT_EQUAL(backend.count, 1);
    ASSERT(static_cast<bool>(backend.received));

    BodyFormatter formatter{};
    std::vector<std::byte> out{};
    backend.received(&formatter, out);
    ASSERT_EQUAL(bytes_to_string(out), std::string{"hello 42"});
}

void test_log_zero_args_copies_format_string() {
    auto &backend = lig::logger::getBackend<DummyBE>();
    lig::logger::g_level.store(lig::Level::Trace, std::memory_order_relaxed);

    lig::logger::Log<lig::Level::Info, DummyBE> log{};
    log("plain message");
    ASSERT_EQUAL(run_task(backend.received), std::string{"plain message"});
}

void test_log_mixed_argument_types() {
    auto &backend = lig::logger::getBackend<DummyBE>();
    lig::logger::g_level.store(lig::Level::Trace, std::memory_order_relaxed);

    lig::logger::Log<lig::Level::Warn, DummyBE> log{};
    log("{} {} {}", 1, 2.5, "x");
    ASSERT_EQUAL(run_task(backend.received), std::string{"1 2.5 x"});
}

void test_log_captures_arguments_by_value() {
    auto &backend = lig::logger::getBackend<DummyBE>();
    lig::logger::g_level.store(lig::Level::Trace, std::memory_order_relaxed);

    std::string payload = "captured";
    lig::logger::Log<lig::Level::Info, DummyBE> log{};
    log("value={}", payload);
    // Mutating the original must not change the deferred message.
    payload = "mutated";
    ASSERT_EQUAL(run_task(backend.received), std::string{"value=captured"});
}

void test_log_head_fields() {
    auto &backend = lig::logger::getBackend<DummyBE>();
    lig::logger::g_level.store(lig::Level::Trace, std::memory_order_relaxed);

    const auto before = std::chrono::floor<std::chrono::milliseconds>(
        std::chrono::system_clock::now());
    lig::logger::Log<lig::Level::Error, DummyBE> log{};
    log("with head");
    const auto after = std::chrono::floor<std::chrono::milliseconds>(
        std::chrono::system_clock::now());

    HeadFormatter formatter{};
    std::vector<std::byte> out{};
    backend.received(&formatter, out);
    ASSERT(formatter.called);
    ASSERT_EQUAL(formatter.head.level, lig::Level::Error);
    ASSERT(formatter.head.line > 0);
    ASSERT(formatter.head.thread_id == lig::logger::getThreadId());
    ASSERT(formatter.head.thread_id != 0);
    ASSERT(formatter.head.filename != nullptr);
    ASSERT(std::string_view{formatter.head.filename}.find("logger.cpp") != std::string_view::npos);
    ASSERT(formatter.head.funcname != nullptr);
    ASSERT(formatter.head.now >= before);
    ASSERT(formatter.head.now <= after);
}

void test_log_level_filter_boundary() {
    auto &backend = lig::logger::getBackend<DummyBE>();
    backend.count = 0;
    lig::logger::g_level.store(lig::Level::Warn, std::memory_order_relaxed);

    // Below the threshold: dropped before a Task is built.
    lig::logger::Log<lig::Level::Info, DummyBE> info{};
    info("dropped");
    ASSERT_EQUAL(backend.count, 0);

    // Exactly at the threshold and above: kept.
    lig::logger::Log<lig::Level::Warn, DummyBE> warn{};
    warn("kept at boundary");
    ASSERT_EQUAL(backend.count, 1);

    lig::logger::Log<lig::Level::Fatal, DummyBE> fatal{};
    fatal("kept above boundary");
    ASSERT_EQUAL(backend.count, 2);

    lig::logger::g_level.store(lig::Level::Trace, std::memory_order_relaxed);
}

int main() {
    TEST(test_get_thread_id_non_zero_and_stable);
    TEST(test_task_empty_is_false);
    TEST(test_task_move_from_empty_stays_empty);
    TEST(test_task_copy_from_empty_stays_empty);
    TEST(test_task_inline_lambda_invoked);
    TEST(test_task_move_ctor_transfers);
    TEST(test_task_move_assign_replaces);
    TEST(test_task_copy_ctor_inline_is_independent);
    TEST(test_task_copy_assign_inline);
    TEST(test_task_self_assignment_is_safe);
    TEST(test_task_heap_move_and_copy);
    TEST(test_task_heap_copy_outlives_source);
    TEST(test_get_backend_returns_singleton);
    TEST(test_log_submits_one_task_and_formats_body);
    TEST(test_log_zero_args_copies_format_string);
    TEST(test_log_mixed_argument_types);
    TEST(test_log_captures_arguments_by_value);
    TEST(test_log_head_fields);
    TEST(test_log_level_filter_boundary);
    return test::report();
}

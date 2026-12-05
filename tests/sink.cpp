// Tests for component/sink.hpp.
//
// Coverage:
//   - FileSink: open/close/is_valid/size, write and read back, append across
//               reopen, rotation at max_file_size, write after close fails,
//               set_directory rejection on a regular file, set_max_file_size
//               range, set_sync_interval, set_file, config(), createFileSink
//   - ConsoleSink: validity, write, close -> invalid. These run in a *child
//               process* because on Windows `ConsoleSink::close()` closes the
//               process's std handle (src/sink.cpp), which would silence the
//               rest of this test binary's output.
//
// Rotation is the only slow test here: it must cross the 8 MiB minimum file
// size, so it writes 8 MiB + 1 and checks that the sink rolled over.

#include "component/sink.hpp"
#include "test_help.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#else
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace {

std::filesystem::path g_self{};

auto temp_dir(const std::string &name) -> std::filesystem::path {
#if defined(_WIN32)
    const auto process_id = static_cast<unsigned long>(GetCurrentProcessId());
#else
    const auto process_id = static_cast<unsigned long>(::getpid());
#endif
    // Unique per process: two build trees running ctest at the same time must
    // not share directories, and a stale directory from an earlier run (with
    // inherited permissions) must not affect this one.
    const std::string leaf = name + "_" + std::to_string(process_id);

    std::error_code ec;
    auto candidate = std::filesystem::temp_directory_path(ec);
    if (!ec) {
        candidate /= "liglog_tests";
        candidate /= leaf;
        std::filesystem::remove_all(candidate, ec);
        std::filesystem::create_directories(candidate, ec);
        if (!ec && std::filesystem::is_directory(candidate)) {
            return candidate;
        }
    }

    // Some restricted environments make the system temp directory
    // unwritable; fall back to a directory beside the test binary.
    candidate = std::filesystem::current_path() / "liglog_test_tmp" / leaf;
    ec.clear();
    std::filesystem::remove_all(candidate, ec);
    std::filesystem::create_directories(candidate, ec);
    return candidate;
}

auto read_file(const std::filesystem::path &path) -> std::string {
    std::ifstream in{path, std::ios::binary};
    return std::string{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
}

/// Run this executable again with `argument`; returns its exit code, or -1.
auto run_self(const std::string &argument) -> int {
#if defined(_WIN32)
    // No shell and no pipes: spawn the child directly, inherit our std
    // handles so its output reaches the same place ours does.
    std::string command_line = "\"" + g_self.string() + "\" " + argument;
    std::vector<char> mutable_command_line(command_line.begin(), command_line.end());
    mutable_command_line.push_back('\0');

    STARTUPINFOA startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    if (CreateProcessA(nullptr, mutable_command_line.data(), nullptr, nullptr, TRUE, 0, nullptr,
                       nullptr, &startup, &process) == 0) {
        return -1;
    }
    WaitForSingleObject(process.hProcess, INFINITE);
    DWORD code = 0;
    GetExitCodeProcess(process.hProcess, &code);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return static_cast<int>(code);
#else
    std::string command = "\"" + g_self.string() + "\" " + argument;
    const int status = std::system(command.c_str());
    if (status == -1) {
        return -1;
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
#endif
}

/// Child-process body for the ConsoleSink checks.
auto console_child() -> int {
    lig::component::ConsoleSink::Config config{};
    config.to_err = false;
    lig::component::ConsoleSink sink{config};
    if (!sink.is_valid()) {
        return 10;
    }
    const auto result = sink.write("x", 1);
    if (!result) {
        return 11;
    }
    if (result.len != 1) {
        return 12;
    }
    sink.close();
    if (sink.is_valid()) {
        return 13;
    }
    // A second close must be harmless.
    sink.close();
    if (sink.is_valid()) {
        return 14;
    }
#if defined(_WIN32)
    // close() must not close the process's std handle: writing to stdout has
    // to keep working after the sink is gone.
    DWORD written = 0;
    const char marker[] = "\n";
    if (::WriteFile(::GetStdHandle(STD_OUTPUT_HANDLE), marker, 1, &written, nullptr) == 0 ||
        written != 1) {
        return 15;
    }
#else
    if (std::fwrite("\n", 1, 1, stdout) != 1) {
        return 15;
    }
#endif
    return 0;
}

} // namespace

void test_file_sink_open_close() {
    auto dir = temp_dir("open_close");

    lig::component::FileSink::Config config{};
    config.dir = dir;
    config.file = "test.log";
    lig::component::FileSink sink{config};

    ASSERT(!sink.is_valid());
    ASSERT(sink.open());
    ASSERT(sink.is_valid());
    ASSERT_EQUAL(sink.size(), std::size_t{0});
    sink.close();
    ASSERT(!sink.is_valid());
    // Closing twice is safe.
    sink.close();
    ASSERT(!sink.is_valid());

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

void test_file_sink_write_and_read_back() {
    auto dir = temp_dir("write_read");

    lig::component::FileSink::Config config{};
    config.dir = dir;
    config.file = "test.log";
    config.sync_interval = 0;
    lig::component::FileSink sink{config};
    ASSERT(sink.open());

    const std::string message = "hello, liglog";
    const auto result = sink.write(message.data(), message.size());
    ASSERT(result);
    ASSERT_EQUAL(result.len, message.size());
    ASSERT_EQUAL(sink.size(), message.size());

    // Zero-length write succeeds and changes nothing.
    const auto empty = sink.write(message.data(), 0);
    ASSERT(empty);
    ASSERT_EQUAL(empty.len, std::size_t{0});
    ASSERT_EQUAL(sink.size(), message.size());

    sink.close();
    ASSERT_EQUAL(read_file(dir / "test.log"), message);

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

void test_file_sink_append_across_reopen() {
    auto dir = temp_dir("append_reopen");
    lig::component::FileSink::Config config{};
    config.dir = dir;
    config.file = "append.log";
    config.sync_interval = 0;

    {
        lig::component::FileSink sink{config};
        ASSERT(sink.open());
        ASSERT(sink.write("abc", 3));
        sink.close();
    }
    {
        lig::component::FileSink sink{config};
        ASSERT(sink.open());
        // Reopening must keep appending to the existing file and must recover
        // its current size (the Windows size query used to short-circuit).
        ASSERT_EQUAL(sink.size(), std::size_t{3});
        ASSERT(sink.write("def", 3));
        ASSERT_EQUAL(sink.size(), std::size_t{6});
        sink.close();
    }
    ASSERT_EQUAL(read_file(dir / "append.log"), std::string{"abcdef"});

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

void test_file_sink_rotates_at_max_size() {
    auto dir = temp_dir("rotation");
    constexpr std::size_t kMax = lig::component::FileSink::MinFileSize; // 8 MiB

    lig::component::FileSink::Config config{};
    config.dir = dir;
    config.file = "rotate.log";
    config.sync_interval = 0;
    config.max_file_size = kMax;
    lig::component::FileSink sink{config};
    ASSERT(sink.open());

    // Fill the first file exactly, then add one byte: the overflow triggers a
    // rotation to "<n>_rotate.log".
    std::vector<char> payload(kMax + 1, 'x');
    const auto result = sink.write(payload.data(), payload.size());
    ASSERT(result);
    ASSERT_EQUAL(result.len, payload.size());
    sink.close();

    ASSERT(std::filesystem::exists(dir / "rotate.log"));
    ASSERT_EQUAL(std::filesystem::file_size(dir / "rotate.log"), kMax);

    // The rotated name is "<n>_<original filename>": app.log rotates to
    // 1_app.log, and there is no duplicated ".log.log" suffix.
    ASSERT(std::filesystem::exists(dir / "1_rotate.log"));
    ASSERT_EQUAL(std::filesystem::file_size(dir / "1_rotate.log"), std::size_t{1});
    ASSERT(!std::filesystem::exists(dir / "1_rotate.log.log"));
    ASSERT_EQUAL(std::filesystem::file_size(dir / "rotate.log") +
                     std::filesystem::file_size(dir / "1_rotate.log"),
                 payload.size());

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

void test_file_sink_write_after_close_fails() {
    auto dir = temp_dir("write_after_close");
    lig::component::FileSink::Config config{};
    config.dir = dir;
    config.file = "closed.log";
    config.sync_interval = 0;
    lig::component::FileSink sink{config};
    ASSERT(sink.open());
    sink.close();

    const auto result = sink.write("data", 4);
    ASSERT(!result);

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

void test_file_sink_set_directory_rejects_regular_file() {
    auto dir = temp_dir("set_directory");
    const auto file = dir / "not_a_dir.txt";
    { std::ofstream out{file}; out << "x"; }

    lig::component::FileSink::Config config{};
    config.dir = dir;
    lig::component::FileSink sink{config};
    ASSERT(!sink.set_directory(file));

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

void test_file_sink_set_max_file_size_range() {
    lig::component::FileSink::Config config{};
    lig::component::FileSink sink{config};

    ASSERT(!sink.set_max_file_size(1));
    ASSERT(!sink.set_max_file_size(lig::component::FileSink::MinFileSize - 1));
    ASSERT(!sink.set_max_file_size(lig::component::FileSink::MaxFileSize + 1));
    ASSERT(sink.set_max_file_size(16ull * 1024 * 1024));
    ASSERT_EQUAL(sink.config().max_file_size, std::size_t{16ull * 1024 * 1024});
}

void test_file_sink_set_sync_interval() {
    lig::component::FileSink::Config config{};
    lig::component::FileSink sink{config};
    sink.set_sync_interval(5);
    ASSERT_EQUAL(sink.config().sync_interval, std::size_t{5});
    sink.set_sync_interval(0);
    ASSERT_EQUAL(sink.config().sync_interval, std::size_t{0});
}

void test_file_sink_set_file() {
    auto dir = temp_dir("set_file");
    lig::component::FileSink::Config config{};
    config.dir = dir;
    lig::component::FileSink sink{config};
    ASSERT(sink.set_file("foo.log"));
    ASSERT_EQUAL(sink.config().file.filename().string(), std::string{"foo.log"});
    ASSERT(sink.set_file(dir / "bar.log", /*change_dir=*/true));
    ASSERT_EQUAL(sink.config().dir, dir);

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

void test_create_file_sink() {
    auto dir = temp_dir("create_file_sink");
    lig::component::FileSink::Config config{};
    config.dir = dir;

    auto sink = lig::component::createFileSink(config);
    ASSERT(sink != nullptr);
    ASSERT(!sink->is_valid());

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

void test_console_sink_validity_and_close_in_child_process() {
    const int code = run_self("--console-child");
    ASSERT_EQUAL(code, 0);
}

int main(int argc, char **argv) {
    g_self = std::filesystem::absolute(argv[0] ? argv[0] : "test_sink.exe");
    if (argc > 1 && std::string{argv[1]} == "--console-child") {
        return console_child();
    }

    TEST(test_file_sink_open_close);
    TEST(test_file_sink_write_and_read_back);
    TEST(test_file_sink_append_across_reopen);
    TEST(test_file_sink_rotates_at_max_size);
    TEST(test_file_sink_write_after_close_fails);
    TEST(test_file_sink_set_directory_rejects_regular_file);
    TEST(test_file_sink_set_max_file_size_range);
    TEST(test_file_sink_set_sync_interval);
    TEST(test_file_sink_set_file);
    TEST(test_create_file_sink);
    TEST(test_console_sink_validity_and_close_in_child_process);
    return test::report();
}

// Tests for component/formatter.hpp.
//
// Coverage:
//   - TextFormatter: exact layout (timestamp shape + everything after it),
//                    timestamp on/off, each Status bit disabled individually,
//                    all bits disabled, Config constructor, append (not
//                    replace) semantics, null filename/funcname fallback
//                    ("<unknown>"), empty body, no ANSI escapes,
//                    createTextFormatter
//   - TermFormatter: default style, per-level style selection, reset after the
//                    level tag, body/position preserved, createTermFormatter
//
// The timestamp value itself is not asserted: `std::format` renders a
// `sys_time` in UTC, but pinning the wall clock string would make the test
// depend on the standard library's timezone handling. Instead the shape is
// checked and everything after it is compared exactly.

#include "component/formatter.hpp"
#include "test_help.hpp"

#include <cctype>
#include <chrono>
#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace {

auto bytes_to_string(const std::vector<std::byte> &buf) -> std::string {
    return std::string{reinterpret_cast<const char *>(buf.data()), buf.size()};
}

/// "YYYY-MM-DD HH:MM:SS.mmm" (23 characters).
///
/// `LogHead::now` has millisecond resolution and is formatted as such, so `%S`
/// emits exactly three fractional digits.
auto looks_like_timestamp(std::string_view text) -> bool {
    if (text.size() != 23 || text[19] != '.') {
        return false;
    }
    for (std::size_t i = 0; i < 19; ++i) {
        const char c = text[i];
        if (i == 4 || i == 7) {
            if (c != '-') {
                return false;
            }
        } else if (i == 10) {
            if (c != ' ') {
                return false;
            }
        } else if (i == 13 || i == 16) {
            if (c != ':') {
                return false;
            }
        } else if (std::isdigit(static_cast<unsigned char>(c)) == 0) {
            return false;
        }
    }
    for (std::size_t i = 20; i < text.size(); ++i) {
        if (std::isdigit(static_cast<unsigned char>(text[i])) == 0) {
            return false;
        }
    }
    return true;
}

/// Split a formatted record into "<timestamp>" and the rest, which begins at
/// " - ". TextFormatter puts the level tag right after that separator;
/// TermFormatter inserts an SGR sequence first, so splitting on " - [" would
/// not work for it.
auto split_timestamp(std::string_view text, std::string_view &timestamp, std::string_view &rest)
    -> bool {
    const auto position = text.find(" - ");
    if (position == std::string_view::npos) {
        return false;
    }
    timestamp = text.substr(0, position);
    rest = text.substr(position);
    return true;
}

auto make_entry(lig::Level level = lig::Level::Info) -> lig::LogEntry {
    lig::LogEntry entry{};
    entry.head.level = level;
    entry.head.line = 42;
    entry.head.thread_id = 1234;
    entry.head.filename = "test.cpp";
    entry.head.funcname = "test_fn";
    entry.head.now = std::chrono::time_point_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::time_point{});
    entry.body = "hello world";
    return entry;
}

/// Everything a TextFormatter emits after the 19-character timestamp.
constexpr std::string_view kTextSuffix{" - [Info] 1234 (test.cpp:42) test_fnhello world"};

} // namespace

void test_text_formatter_timestamp_is_millisecond_precise() {
    lig::component::TextFormatter formatter{};
    formatter.status.setTimeStamp(true).setThreadId(false).setFuncname(false).setLocation(false);

    using TimePoint =
        std::chrono::time_point<std::chrono::system_clock, std::chrono::milliseconds>;

    auto first = make_entry();
    first.head.now = TimePoint{std::chrono::milliseconds{946782245123}}; // .123
    auto second = first;
    second.head.now = TimePoint{std::chrono::milliseconds{946782245124}}; // .124

    std::vector<std::byte> a{};
    std::vector<std::byte> b{};
    formatter.format(first, a);
    formatter.format(second, b);
    const auto text_a = bytes_to_string(a);
    const auto text_b = bytes_to_string(b);

    ASSERT(looks_like_timestamp(std::string_view{text_a}.substr(0, 23)));
    ASSERT_EQUAL(text_a.substr(23), std::string{" - [Info]hello world"});
    ASSERT(text_a.find(".123") != std::string::npos);
    ASSERT(text_b.find(".124") != std::string::npos);
    ASSERT(text_a != text_b);

    // Re-formatting the same timestamp must reuse the cached text and produce
    // exactly the same bytes.
    std::vector<std::byte> c{};
    formatter.format(first, c);
    ASSERT_EQUAL(bytes_to_string(c), text_a);
}

void test_text_formatter_default_layout() {
    lig::component::TextFormatter formatter{};
    auto entry = make_entry();
    std::vector<std::byte> buf{};
    formatter.format(entry, buf);
    const auto text = bytes_to_string(buf);

    std::string_view timestamp{};
    std::string_view rest{};
    ASSERT(split_timestamp(text, timestamp, rest));
    ASSERT(looks_like_timestamp(timestamp));
    ASSERT_EQUAL(std::string{rest}, std::string{kTextSuffix});
}

void test_text_formatter_timestamp_disabled() {
    lig::component::TextFormatter formatter{};
    formatter.status.setTimeStamp(false);
    auto entry = make_entry();
    std::vector<std::byte> buf{};
    formatter.format(entry, buf);
    const auto text = bytes_to_string(buf);

    ASSERT_EQUAL(text, std::string{" - [Info] 1234 (test.cpp:42) test_fnhello world"});
    ASSERT(text.rfind(" - [Info]", 0) == 0);
}

void test_text_formatter_no_thread_id() {
    lig::component::TextFormatter formatter{};
    formatter.status.setThreadId(false);
    auto entry = make_entry();
    std::vector<std::byte> buf{};
    formatter.format(entry, buf);
    ASSERT(bytes_to_string(buf).find("1234") == std::string::npos);
}

void test_text_formatter_no_location() {
    lig::component::TextFormatter formatter{};
    formatter.status.setLocation(false);
    auto entry = make_entry();
    std::vector<std::byte> buf{};
    formatter.format(entry, buf);
    const auto text = bytes_to_string(buf);
    ASSERT(text.find("test.cpp") == std::string::npos);
    ASSERT(text.find(":42") == std::string::npos);
}

void test_text_formatter_no_funcname() {
    lig::component::TextFormatter formatter{};
    formatter.status.setFuncname(false);
    auto entry = make_entry();
    std::vector<std::byte> buf{};
    formatter.format(entry, buf);
    ASSERT(bytes_to_string(buf).find("test_fn") == std::string::npos);
}

void test_text_formatter_all_fields_disabled() {
    lig::component::TextFormatter formatter{};
    formatter.status.setTimeStamp(false).setThreadId(false).setFuncname(false).setLocation(false);
    auto entry = make_entry();
    std::vector<std::byte> buf{};
    formatter.format(entry, buf);
    ASSERT_EQUAL(bytes_to_string(buf), std::string{" - [Info]hello world"});
}

void test_text_formatter_from_config() {
    lig::component::TextFormatter::Config config{};
    config.status.setThreadId(false);
    lig::component::TextFormatter formatter{config};
    auto entry = make_entry();
    std::vector<std::byte> buf{};
    formatter.format(entry, buf);
    ASSERT(bytes_to_string(buf).find("1234") == std::string::npos);
}

void test_text_formatter_appends_to_existing_buffer() {
    lig::component::TextFormatter formatter{};
    formatter.status.setTimeStamp(false);
    auto entry = make_entry();
    std::vector<std::byte> buf{};
    const std::string prefix = "PREFIX:";
    const auto *first = reinterpret_cast<const std::byte *>(prefix.data());
    buf.insert(buf.end(), first, first + prefix.size());

    formatter.format(entry, buf);
    ASSERT_EQUAL(bytes_to_string(buf), prefix + std::string{" - [Info] 1234 (test.cpp:42) "
                                                           "test_fnhello world"});
}

void test_text_formatter_two_entries_concatenate() {
    lig::component::TextFormatter formatter{};
    formatter.status.setTimeStamp(false);
    auto first = make_entry();
    auto second = make_entry();
    second.body = "second";

    std::vector<std::byte> buf{};
    formatter.format(first, buf);
    formatter.format(second, buf);
    ASSERT_EQUAL(bytes_to_string(buf),
                 std::string{" - [Info] 1234 (test.cpp:42) test_fnhello world"
                             " - [Info] 1234 (test.cpp:42) test_fnsecond"});
}

void test_text_formatter_null_location_falls_back() {
    lig::component::TextFormatter formatter{};
    formatter.status.setTimeStamp(false);
    auto entry = make_entry();
    entry.head.filename = nullptr;
    entry.head.funcname = nullptr;
    std::vector<std::byte> buf{};
    formatter.format(entry, buf);
    const auto text = bytes_to_string(buf);
    ASSERT(text.find("(<unknown>:42)") != std::string::npos);
    ASSERT(text.find(" <unknown>") != std::string::npos);
}

void test_text_formatter_empty_body() {
    lig::component::TextFormatter formatter{};
    formatter.status.setTimeStamp(false);
    auto entry = make_entry();
    entry.body.clear();
    std::vector<std::byte> buf{};
    formatter.format(entry, buf);
    ASSERT_EQUAL(bytes_to_string(buf), std::string{" - [Info] 1234 (test.cpp:42) test_fn"});
}

void test_text_formatter_has_no_ansi_escapes() {
    lig::component::TextFormatter formatter{};
    auto entry = make_entry();
    std::vector<std::byte> buf{};
    formatter.format(entry, buf);
    ASSERT(bytes_to_string(buf).find('\033') == std::string::npos);
}

void test_create_text_formatter() {
    auto formatter = lig::component::createTextFormatter({});
    ASSERT(formatter != nullptr);
    auto entry = make_entry();
    std::vector<std::byte> buf{};
    formatter->format(entry, buf);
    ASSERT(!buf.empty());
}

void test_term_formatter_default_style() {
    lig::component::TermFormatter formatter{lig::component::TermFormatter::Config{}};
    auto entry = make_entry();
    std::vector<std::byte> buf{};
    formatter.format(entry, buf);
    const auto text = bytes_to_string(buf);
    // Default state snapshot is "\033[0m", then the tag, then the clear
    // sequence from TermStr::clear().
    ASSERT(text.find("\033[0m[Info]\033[0m") != std::string::npos);
    ASSERT(text.find("hello world") != std::string::npos);
    ASSERT(text.find("(test.cpp:42)") != std::string::npos);
}

void test_term_formatter_per_level_state() {
    lig::component::TermFormatter::Config config{};

    term_ctl::TermStr::State red{};
    red.fg_color.set_value(term_ctl::Color16::Red);
    config.states[static_cast<std::size_t>(lig::Level::Info)] = red;

    term_ctl::TermStr::State green{};
    green.fg_color.set_value(term_ctl::Color16::Green);
    config.states[static_cast<std::size_t>(lig::Level::Error)] = green;

    lig::component::TermFormatter formatter{config};

    {
        auto entry = make_entry(lig::Level::Info);
        std::vector<std::byte> buf{};
        formatter.format(entry, buf);
        const auto text = bytes_to_string(buf);
        ASSERT(text.find("\033[0;31m[Info]\033[0m") != std::string::npos);
        ASSERT(text.find("\033[0;32m") == std::string::npos);
    }
    {
        auto entry = make_entry(lig::Level::Error);
        std::vector<std::byte> buf{};
        formatter.format(entry, buf);
        const auto text = bytes_to_string(buf);
        ASSERT(text.find("\033[0;32m[Error]\033[0m") != std::string::npos);
        ASSERT(text.find("\033[0;31m") == std::string::npos);
    }
}

void test_term_formatter_timestamp_shape() {
    lig::component::TermFormatter formatter{lig::component::TermFormatter::Config{}};
    auto entry = make_entry();
    entry.head.now = std::chrono::time_point_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now());
    std::vector<std::byte> buf{};
    formatter.format(entry, buf);
    const auto text = bytes_to_string(buf);
    std::string_view timestamp{};
    std::string_view rest{};
    ASSERT(split_timestamp(text, timestamp, rest));
    ASSERT(looks_like_timestamp(timestamp));
    ASSERT(rest.find("[Info]") != std::string_view::npos);
}

void test_create_term_formatter() {
    auto formatter = lig::component::createTermFormatter({});
    ASSERT(formatter != nullptr);
    auto entry = make_entry();
    std::vector<std::byte> buf{};
    formatter->format(entry, buf);
    ASSERT(!buf.empty());
}

int main() {
    TEST(test_text_formatter_default_layout);
    TEST(test_text_formatter_timestamp_is_millisecond_precise);
    TEST(test_text_formatter_timestamp_disabled);
    TEST(test_text_formatter_no_thread_id);
    TEST(test_text_formatter_no_location);
    TEST(test_text_formatter_no_funcname);
    TEST(test_text_formatter_all_fields_disabled);
    TEST(test_text_formatter_from_config);
    TEST(test_text_formatter_appends_to_existing_buffer);
    TEST(test_text_formatter_two_entries_concatenate);
    TEST(test_text_formatter_null_location_falls_back);
    TEST(test_text_formatter_empty_body);
    TEST(test_text_formatter_has_no_ansi_escapes);
    TEST(test_create_text_formatter);
    TEST(test_term_formatter_default_style);
    TEST(test_term_formatter_per_level_state);
    TEST(test_term_formatter_timestamp_shape);
    TEST(test_create_term_formatter);
    return test::report();
}

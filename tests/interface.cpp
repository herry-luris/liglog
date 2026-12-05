// Tests for interface.hpp.
//
// Coverage:
//   - get_level_string: every Level value
//   - Status:          default mask, mask constructor, every setter,
//                      chained setters, unknown high bits are ignored
//   - Sink::WriteRes:  success and error conversion to bool

#include "interface.hpp"
#include "test_help.hpp"

#include <cstdint>

void test_get_level_string() {
    ASSERT_EQUAL(lig::get_level_string(lig::Level::Trace), std::string_view{"Trace"});
    ASSERT_EQUAL(lig::get_level_string(lig::Level::Debug), std::string_view{"Debug"});
    ASSERT_EQUAL(lig::get_level_string(lig::Level::Info), std::string_view{"Info"});
    ASSERT_EQUAL(lig::get_level_string(lig::Level::Warn), std::string_view{"Warn"});
    ASSERT_EQUAL(lig::get_level_string(lig::Level::Error), std::string_view{"Error"});
    ASSERT_EQUAL(lig::get_level_string(lig::Level::Fatal), std::string_view{"Fatal"});
}

void test_status_default_all_enabled() {
    lig::Status status{};
    ASSERT(status.hasTimeStamp());
    ASSERT(status.hasThreadId());
    ASSERT(status.hasFuncname());
    ASSERT(status.hasLocation());
}

void test_status_setters_toggle() {
    lig::Status status{};
    status.setTimeStamp(false);
    ASSERT(!status.hasTimeStamp());
    // Clearing one bit must not disturb the others.
    ASSERT(status.hasThreadId());
    ASSERT(status.hasFuncname());
    ASSERT(status.hasLocation());

    status.setTimeStamp(true);
    ASSERT(status.hasTimeStamp());

    status.setThreadId(false);
    ASSERT(!status.hasThreadId());
    status.setFuncname(false);
    ASSERT(!status.hasFuncname());
    status.setLocation(false);
    ASSERT(!status.hasLocation());

    // Setters are idempotent and chainable.
    status.setThreadId(true).setThreadId(true).setFuncname(true).setLocation(true);
    ASSERT(status.hasThreadId());
    ASSERT(status.hasFuncname());
    ASSERT(status.hasLocation());
}

void test_status_setters_return_same_object() {
    lig::Status status{};
    lig::Status *address = &status;
    ASSERT(&status.setTimeStamp(false) == address);
    ASSERT(&status.setThreadId(false) == address);
    ASSERT(&status.setFuncname(false) == address);
    ASSERT(&status.setLocation(false) == address);
}

void test_status_mask_ctor() {
    lig::Status zero{static_cast<std::uint8_t>(0)};
    ASSERT(!zero.hasTimeStamp());
    ASSERT(!zero.hasThreadId());
    ASSERT(!zero.hasFuncname());
    ASSERT(!zero.hasLocation());

    lig::Status only_timestamp{lig::Status::TimeStamp};
    ASSERT(only_timestamp.hasTimeStamp());
    ASSERT(!only_timestamp.hasThreadId());
    ASSERT(!only_timestamp.hasFuncname());
    ASSERT(!only_timestamp.hasLocation());

    lig::Status thread_and_location{
        static_cast<std::uint8_t>(lig::Status::ThreadId | lig::Status::Location)};
    ASSERT(!thread_and_location.hasTimeStamp());
    ASSERT(thread_and_location.hasThreadId());
    ASSERT(!thread_and_location.hasFuncname());
    ASSERT(thread_and_location.hasLocation());
}

void test_status_mask_ctor_ignores_high_bits() {
    // Only bits 0..3 are meaningful; 0xF0 must not enable anything, and bit 0
    // must still work.
    lig::Status status{static_cast<std::uint8_t>(0xF1)};
    ASSERT(status.hasTimeStamp());
    ASSERT(!status.hasThreadId());
    ASSERT(!status.hasFuncname());
    ASSERT(!status.hasLocation());
}

void test_sink_write_res_ok() {
    lig::interface::Sink::WriteRes result{};
    result.len = 42;
    ASSERT(result);
    ASSERT_EQUAL(result.len, std::size_t{42});
    ASSERT_EQUAL(result.err.value(), 0);
}

void test_sink_write_res_error() {
    lig::interface::Sink::WriteRes result{};
    result.err = std::make_error_code(std::errc::io_error);
    ASSERT(!result);
    ASSERT(result.err.value() != 0);

    // A partially written result is an error even though len > 0.
    lig::interface::Sink::WriteRes partial{};
    partial.len = 7;
    partial.err = std::make_error_code(std::errc::io_error);
    ASSERT(!partial);
}

int main() {
    TEST(test_get_level_string);
    TEST(test_status_default_all_enabled);
    TEST(test_status_setters_toggle);
    TEST(test_status_setters_return_same_object);
    TEST(test_status_mask_ctor);
    TEST(test_status_mask_ctor_ignores_high_bits);
    TEST(test_sink_write_res_ok);
    TEST(test_sink_write_res_error);
    return test::report();
}

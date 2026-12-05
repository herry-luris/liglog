#include "component/formatter.hpp"
#include "interface.hpp"

#include <array>
#include <cassert>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <string_view>
#include <type_traits>
#include <vector>

namespace lig::component {

namespace {

/// Format a millisecond timestamp at most once per distinct value per thread.
///
/// Log records arrive in bursts, so many consecutive records share the same
/// millisecond. Formatting `"%Y-%m-%d %H:%M:%S"` costs tens of nanoseconds on
/// libstdc++ (chrono parsing + calendar conversion); the compare-and-reuse
/// below costs a couple of nanoseconds and produces byte-identical output.
///
/// The cache is per thread because formatters are shared between threads.
/// `LogHead::now` already has millisecond resolution, so keying on
/// `time_since_epoch()` cannot merge two different timestamps.
auto timestamp_text(decltype(::lig::LogHead::now) now) -> std::string_view {
    struct Cache {
        std::int64_t millis{-1};
        std::array<char, 32> text{};
        std::size_t size{0};
    };
    thread_local Cache cache{};

    const auto millis = now.time_since_epoch().count();
    if (millis != cache.millis) {
        // Formatting a milliseconds-based time_point makes `%S` emit exactly
        // the millisecond digits ("...:04.123"), not nine nanosecond digits.
        const auto end = std::format_to(cache.text.data(), "{:%Y-%m-%d %H:%M:%S}", now);
        cache.size = static_cast<std::size_t>(end - cache.text.data());
        cache.millis = millis;
    }
    return {cache.text.data(), cache.size};
}

/// Small line builder used by the built-in formatters.
///
/// The header of a record is short, so it is assembled in an inline stack
/// buffer and copied into the destination buffer once. A record whose header
/// plus body does not fit falls back to appending pieces directly to the
/// destination, so arbitrarily long bodies are still handled without a
/// dynamically allocated scratch buffer.
///
/// This replaces the previous field-by-field `std::vector::insert` calls
/// (each one bounds-check + memcpy + growth check) with one insert for the
/// common case. It also avoids using a `thread_local std::string` scratch,
/// which measured slower than direct appends on this toolchain.
template <std::size_t Capacity> class InlineLine {
  public:
    explicit InlineLine(std::vector<std::byte> &sink) : sink_{sink} {}

    void append(std::string_view value) {
        if (direct_) {
            append_direct(value);
            return;
        }
        if (size_ + value.size() <= buffer_.size()) {
            std::memcpy(buffer_.data() + size_, value.data(), value.size());
            size_ += value.size();
            return;
        }
        // Header outgrew the inline buffer: flush it and stream the rest.
        flush_inline();
        direct_ = true;
        append_direct(value);
    }

    template <typename T> void append_unsigned(T value) {
        static_assert(std::is_integral_v<T> && std::is_unsigned_v<T>, "T must be unsigned");
        char digits[24]{};
        const auto result = std::to_chars(digits, digits + sizeof(digits), value);
        assert(result.ec == std::errc{});
        append(std::string_view{digits, static_cast<std::size_t>(result.ptr - digits)});
    }

    void finish() {
        flush_inline();
        direct_ = true;
    }

  private:
    void flush_inline() {
        if (size_ == 0) {
            return;
        }
        const auto *first = reinterpret_cast<const std::byte *>(buffer_.data());
        sink_.insert(sink_.end(), first, first + size_);
        size_ = 0;
    }

    void append_direct(std::string_view value) {
        if (value.empty()) {
            return;
        }
        const auto *first = reinterpret_cast<const std::byte *>(value.data());
        sink_.insert(sink_.end(), first, first + value.size());
    }

    std::vector<std::byte> &sink_;
    // Deliberately not value-initialized: zeroing 256 bytes per record cost
    // more than the append it was meant to accelerate.
    std::array<char, Capacity> buffer_;
    std::size_t size_{0};
    bool direct_{false};
};

/// Header fields shared by both formatters: thread id, file:line, function.
void append_position(InlineLine<256> &line, const ::lig::Status &status,
                     const ::lig::LogEntry &entry) {
    if (status.hasThreadId()) {
        line.append(" ");
        line.append_unsigned(entry.head.thread_id);
    }
    if (status.hasLocation()) {
        line.append(" (");
        line.append(entry.head.filename ? entry.head.filename : "<unknown>");
        line.append(":");
        line.append_unsigned(entry.head.line);
        line.append(")");
    }
    if (status.hasFuncname()) {
        line.append(" ");
        line.append(entry.head.funcname ? entry.head.funcname : "<unknown>");
    }
}

} // namespace

// TextFormatter
void TextFormatter::format(const ::lig::LogEntry &entry, std::vector<std::byte> &buf) const {
    InlineLine<256> line{buf};
    if (status.hasTimeStamp()) {
        line.append(timestamp_text(entry.head.now));
    }
    line.append(" - [");
    line.append(get_level_string(entry.head.level));
    line.append("]");
    append_position(line, status, entry);
    line.append(entry.body);
    line.finish();
}

auto createTextFormatter(const component::TextFormatter::Config config)
    -> std::unique_ptr<const ::lig::interface::Formatter> {
    auto formatter = std::make_unique<component::TextFormatter>(config);
    return std::unique_ptr<const ::lig::interface::Formatter>(formatter.release());
}

// TermFormatter
TermFormatter::TermFormatter(const Config &config) {
    thread_local ::term_ctl::TermStr term{};
    status = config.status;
    for (size_t i = 0; i < LevelCategory; ++i) {
        styleStrs_[i] = term.state(config.states[i]).snapshot();
    }
    clearStr_ = term.clear().drains();
}
void TermFormatter::format(const ::lig::LogEntry &entry, std::vector<std::byte> &buf) const {
    InlineLine<256> line{buf};
    if (status.hasTimeStamp()) {
        line.append(timestamp_text(entry.head.now));
    }
    line.append(" - ");
    line.append(styleStrs_[static_cast<uint8_t>(entry.head.level)]);
    line.append("[");
    line.append(get_level_string(entry.head.level));
    line.append("]");
    line.append(clearStr_);
    append_position(line, status, entry);
    line.append(entry.body);
    line.finish();
}

auto createTermFormatter(const component::TermFormatter::Config config)
    -> std::unique_ptr<const ::lig::interface::Formatter> {
    auto formatter = std::make_unique<component::TermFormatter>(config);
    return std::unique_ptr<const ::lig::interface::Formatter>(formatter.release());
}
} // namespace lig::component

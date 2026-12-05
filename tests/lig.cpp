// Tests for lig.hpp (the public configuration surface).
//
// Coverage:
//   - Config:        fluent chain returns the same Config reference; level()
//                    writes the global g_level
//   - InnerBackend:  add_entity before start, reject add_entity after start,
//                    start/flush/stop for Sync and Async transports
//   - End to end:    Config::start() really wires a transport into the
//                    process-wide backend, so `lig::Info{}(...)` reaches the
//                    configured sink. This is the public entry point, and the
//                    original benchmark suite silently bypassed it; a test for
//                    it would have caught that bug.
//
// ConsoleSink is deliberately not used here: on Windows its destructor closes
// the process's std handle (src/sink.cpp), which would truncate this test's
// output. A local NullSink is used instead.

#include "lig.hpp"
#include "test_help.hpp"

#include <cstddef>
#include <memory>
#include <string>
#include <vector>

namespace {

struct NullSink final : lig::interface::Sink {
    std::size_t bytes{0};

    auto write(const void *, std::size_t len) -> WriteRes final {
        bytes += len;
        return WriteRes{len, {}};
    }
    auto is_valid() const noexcept -> bool final { return true; }
};

/// Formatter that emits a fixed 32-byte record; makes byte accounting exact.
struct FixedFormatter final : lig::interface::Formatter {
    void format(const lig::LogEntry &, std::vector<std::byte> &buf) const final {
        buf.insert(buf.end(), 32, std::byte{0x33});
    }
};

struct FixedFormatterConfig final : lig::interface::IFormatterConfig {
    auto start() -> std::unique_ptr<const lig::interface::Formatter> final {
        return std::make_unique<FixedFormatter>();
    }
};

struct NullSinkConfig final : lig::interface::ISinkConfig {
    explicit NullSinkConfig(NullSink **out) : out_{out} {}
    auto start() -> std::unique_ptr<lig::interface::Sink> final {
        auto sink = std::make_unique<NullSink>();
        *out_ = sink.get();
        return sink;
    }

  private:
    NullSink **out_;
};

} // namespace

void test_config_fluent_chain_returns_config() {
    lig::Config config = lig::config();
    auto &result = config.level(lig::Level::Info)
                       .transport()
                       .text_formatter()
                       .timestamp(false)
                       .submit()
                       .file_sink()
                       .filename("unused.log")
                       .submit()
                       .kind(lig::interface::ITransport::Kind::Sync)
                       .max_cache_size(16ul * 1024)
                       .submit();
    ASSERT(&result == &config);
    // Never started: no transport is materialised, so no file is created.
}

void test_config_level_sets_g_level() {
    lig::Config config = lig::config();
    config.level(lig::Level::Error);
    ASSERT(lig::logger::g_level.load(std::memory_order_relaxed) == lig::Level::Error);
    config.level(lig::Level::Trace);
    ASSERT(lig::logger::g_level.load(std::memory_order_relaxed) == lig::Level::Trace);
}

void test_inner_backend_add_entity_before_start() {
    lig::InnerBackend backend{};
    std::unique_ptr<const lig::interface::Formatter> formatter =
        std::make_unique<FixedFormatter>();
    std::vector<std::unique_ptr<lig::interface::Sink>> sinks{};
    sinks.push_back(std::make_unique<NullSink>());

    ASSERT(backend.add_entity(lig::interface::ITransport::Kind::Sync, formatter, sinks,
                              16ul * 1024));
    ASSERT(formatter == nullptr);
    backend.stop();
}

void test_inner_backend_add_entity_after_start_rejected() {
    lig::InnerBackend backend{};
    std::unique_ptr<const lig::interface::Formatter> formatter =
        std::make_unique<FixedFormatter>();
    std::vector<std::unique_ptr<lig::interface::Sink>> sinks{};
    sinks.push_back(std::make_unique<NullSink>());
    ASSERT(backend.add_entity(lig::interface::ITransport::Kind::Sync, formatter, sinks,
                              16ul * 1024));

    backend.start();
    // start() is idempotent on the backend.
    backend.start();

    std::unique_ptr<const lig::interface::Formatter> late_formatter =
        std::make_unique<FixedFormatter>();
    std::vector<std::unique_ptr<lig::interface::Sink>> late_sinks{};
    ASSERT(!backend.add_entity(lig::interface::ITransport::Kind::Sync, late_formatter, late_sinks,
                               16ul * 1024));

    backend.stop();
}

void test_inner_backend_sync_start_flush_stop() {
    lig::InnerBackend backend{};
    auto *sink = new NullSink();
    std::unique_ptr<const lig::interface::Formatter> formatter =
        std::make_unique<FixedFormatter>();
    std::vector<std::unique_ptr<lig::interface::Sink>> sinks{};
    sinks.emplace_back(sink);
    backend.add_entity(lig::interface::ITransport::Kind::Sync, formatter, sinks, 16ul * 1024);
    backend.start();

    auto task = [](const lig::interface::Formatter *f, std::vector<std::byte> &buf) {
        f->format(lig::LogEntry{}, buf);
    };
    backend.submit(lig::logger::Task{task});
    backend.flush();
    ASSERT(sink->bytes > 0);

    backend.stop();
}

void test_inner_backend_async_start_flush_stop() {
    lig::InnerBackend backend{};
    auto *sink = new NullSink();
    std::unique_ptr<const lig::interface::Formatter> formatter =
        std::make_unique<FixedFormatter>();
    std::vector<std::unique_ptr<lig::interface::Sink>> sinks{};
    sinks.emplace_back(sink);
    backend.add_entity(lig::interface::ITransport::Kind::Async, formatter, sinks, 16ul * 1024);
    backend.start();

    auto task = [](const lig::interface::Formatter *f, std::vector<std::byte> &buf) {
        f->format(lig::LogEntry{}, buf);
    };
    backend.submit(lig::logger::Task{task});
    backend.flush();
    ASSERT(sink->bytes > 0);

    backend.stop();
}

void test_config_start_wires_global_backend() {
    static NullSink *sink = nullptr;
    lig::logger::g_level.store(lig::Level::Trace, std::memory_order_relaxed);

    lig::Config config = lig::config();
    std::unique_ptr<lig::interface::IFormatterConfig> formatter =
        std::make_unique<FixedFormatterConfig>();
    auto sink_config = std::make_unique<NullSinkConfig>(&sink);

    config.transport()
        .formatter(formatter)
        .sink(std::move(sink_config))
        .kind(lig::interface::ITransport::Kind::Sync)
        .max_cache_size(64ul * 1024)
        .submit();
    config.start();

    ASSERT(sink != nullptr);
    const std::size_t before = sink->bytes;
    // Public alias: bound to the process-wide lig::InnerBackend.
    lig::Info{}("hello {}", 42);
    lig::logger::getBackend<lig::InnerBackend>().flush();
    ASSERT(sink->bytes > before);
    ASSERT_EQUAL(sink->bytes - before, std::size_t{32});
}

int main() {
    TEST(test_config_fluent_chain_returns_config);
    TEST(test_config_level_sets_g_level);
    TEST(test_inner_backend_add_entity_before_start);
    TEST(test_inner_backend_add_entity_after_start_rejected);
    TEST(test_inner_backend_sync_start_flush_stop);
    TEST(test_inner_backend_async_start_flush_stop);
    TEST(test_config_start_wires_global_backend);
    return test::report();
}

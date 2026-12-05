// Tests for component/transport.hpp.
//
// Coverage:
//   - internal::Data:         move ctor, move assign
//   - internal::DataBuffer:   push/flush contents and boundaries, batch size
//                             validation, content preserved when resized
//   - internal::SinkWrapper:  ownership takeover, retry after one failure,
//                             fail_data drained on the next write, fail_data
//                             capped at MaxFailDataSize (oldest dropped)
//   - SyncTransport:          kind, cache size validation, byte-exact output,
//                             idempotent flush, per-thread cache isolation
//   - AsyncTransport:         kind, cache size validation, multi-producer
//                             delivery, idempotent flush, stop() drains

#include "component/formatter.hpp"
#include "component/transport.hpp"
#include "test_help.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

/// Sink that records bytes. Thread-safe because SyncTransport may flush
/// thread-local caches from several threads at once.
struct MockSink final : lig::interface::Sink {
    std::vector<std::byte> written{};
    bool fail_next{false};
    bool fail_always{false};
    int open_calls{0};
    mutable std::mutex mutex{};

    auto write(const void *data, std::size_t len) -> WriteRes final {
        std::lock_guard guard{mutex};
        if (fail_always || fail_next) {
            fail_next = false;
            WriteRes result{};
            result.err = std::make_error_code(std::errc::io_error);
            return result;
        }
        const auto *first = static_cast<const std::byte *>(data);
        written.insert(written.end(), first, first + len);
        WriteRes result{};
        result.len = len;
        return result;
    }
    auto is_valid() const noexcept -> bool final { return true; }
    auto open() -> bool final {
        std::lock_guard guard{mutex};
        ++open_calls;
        return true;
    }

    auto size() -> std::size_t {
        std::lock_guard guard{mutex};
        return written.size();
    }
};

struct AlwaysFailSink final : lig::interface::Sink {
    auto write(const void *, std::size_t) -> WriteRes final {
        WriteRes result{};
        result.err = std::make_error_code(std::errc::io_error);
        return result;
    }
    auto is_valid() const noexcept -> bool final { return false; }
    auto open() -> bool final { return false; }
};

/// Writes a fixed 64-byte record, so byte counts are exactly predictable.
struct FixedFormatter final : lig::interface::Formatter {
    static constexpr std::size_t PayloadSize = 64;
    void format(const lig::LogEntry &, std::vector<std::byte> &buf) const final {
        buf.insert(buf.end(), PayloadSize, std::byte{0x5A});
    }
};

/// A task that actually runs the formatter; without this the transports would
/// buffer nothing and every byte-count assertion below would be vacuous.
auto format_task() -> lig::logger::Task {
    return [](const lig::interface::Formatter *formatter, std::vector<std::byte> &buf) {
        formatter->format(lig::LogEntry{}, buf);
    };
}

constexpr std::size_t kRecordBytes = FixedFormatter::PayloadSize;

} // namespace

// ---------------------------------------------------------------------------
// Data
// ---------------------------------------------------------------------------

void test_data_move_ctor() {
    auto *raw = new std::byte[10]{std::byte{0xAB}};
    lig::component::internal::Data first{raw, 10};
    ASSERT(first.data() == raw);
    ASSERT_EQUAL(first.size(), std::size_t{10});

    lig::component::internal::Data second{std::move(first)};
    ASSERT(second.data() == raw);
    ASSERT_EQUAL(second.size(), std::size_t{10});
    ASSERT(first.data() == nullptr);
    ASSERT_EQUAL(first.size(), std::size_t{0});
}

void test_data_move_assign() {
    auto *raw = new std::byte[10]{std::byte{0xAB}};
    lig::component::internal::Data first{raw, 10};
    lig::component::internal::Data second{};
    second = std::move(first);
    ASSERT(second.data() == raw);
    ASSERT_EQUAL(second.size(), std::size_t{10});
    ASSERT(first.data() == nullptr);
}

// ---------------------------------------------------------------------------
// DataBuffer
// ---------------------------------------------------------------------------

void test_data_buffer_push_and_flush() {
    lig::component::internal::DataBuffer buffer{};
    ASSERT(buffer.setBatchSize(1024));
    ASSERT_EQUAL(buffer.batchSize(), std::size_t{1024});

    std::vector<std::byte> source(1500);
    for (std::size_t i = 0; i < source.size(); ++i) {
        source[i] = static_cast<std::byte>(i & 0xFF);
    }

    const auto blocks = buffer.push(source.data(), source.size());
    ASSERT_EQUAL(blocks.size(), std::size_t{1});
    ASSERT_EQUAL(blocks[0].size(), std::size_t{1024});
    ASSERT_EQUAL(buffer.len(), std::size_t{476});

    // First block content must be the first 1024 source bytes, in order.
    bool content_ok = true;
    for (std::size_t i = 0; i < blocks[0].size(); ++i) {
        if (blocks[0].data()[i] != source[i]) {
            content_ok = false;
            break;
        }
    }
    ASSERT(content_ok);

    auto rest = buffer.flush();
    ASSERT(rest.has_value());
    ASSERT_EQUAL(rest->size(), std::size_t{476});
    ASSERT_EQUAL(buffer.len(), std::size_t{0});
    ASSERT(!buffer.flush().has_value());
}

void test_data_buffer_exact_batch_and_empty_push() {
    lig::component::internal::DataBuffer buffer{};
    ASSERT(buffer.setBatchSize(256));

    std::vector<std::byte> exact(256, std::byte{0x11});
    const auto blocks = buffer.push(exact.data(), exact.size());
    ASSERT_EQUAL(blocks.size(), std::size_t{1});
    ASSERT_EQUAL(blocks[0].size(), std::size_t{256});
    ASSERT_EQUAL(buffer.len(), std::size_t{0});

    const auto none = buffer.push(exact.data(), 0);
    ASSERT_EQUAL(none.size(), std::size_t{0});
    ASSERT_EQUAL(buffer.len(), std::size_t{0});
}

void test_data_buffer_set_batch_size_validation() {
    lig::component::internal::DataBuffer buffer{};
    ASSERT_EQUAL(buffer.batchSize(), std::size_t{2048});
    ASSERT(!buffer.setBatchSize(0));
    ASSERT(!buffer.setBatchSize(lig::component::internal::DataBuffer::MaxBatchSize + 1));

    std::vector<std::byte> source(100, std::byte{0x22});
    const auto buffered = buffer.push(source.data(), source.size());
    ASSERT_EQUAL(buffered.size(), std::size_t{0});
    ASSERT_EQUAL(buffer.len(), std::size_t{100});

    // Must be strictly larger than the currently buffered bytes.
    ASSERT(!buffer.setBatchSize(100));
    ASSERT(!buffer.setBatchSize(50));

    ASSERT(buffer.setBatchSize(4096));
    ASSERT_EQUAL(buffer.batchSize(), std::size_t{4096});
    ASSERT_EQUAL(buffer.len(), std::size_t{100});

    // Resizing must preserve the buffered content.
    auto flushed = buffer.flush();
    ASSERT(flushed.has_value());
    ASSERT_EQUAL(flushed->size(), std::size_t{100});
    ASSERT(flushed->data()[0] == std::byte{0x22});
    ASSERT(flushed->data()[99] == std::byte{0x22});
}

void test_data_buffer_push_into_reused_vector() {
    lig::component::internal::DataBuffer buffer{};
    ASSERT(buffer.setBatchSize(128));

    std::vector<std::byte> source(300, std::byte{0x44});
    std::vector<lig::component::internal::Data> blocks{};
    blocks.reserve(4);

    buffer.push(source.data(), source.size(), blocks);
    ASSERT_EQUAL(blocks.size(), std::size_t{2}); // 128 + 128 emitted
    ASSERT_EQUAL(buffer.len(), std::size_t{44});

    // Pushing again appends to the caller's vector, keeping earlier blocks.
    buffer.push(source.data(), 100, blocks);
    ASSERT_EQUAL(blocks.size(), std::size_t{3}); // 44 + 84 fills the next block
    ASSERT_EQUAL(buffer.len(), std::size_t{16});
}

// ---------------------------------------------------------------------------
// SinkWrapper
// ---------------------------------------------------------------------------

void test_sink_wrapper_takes_ownership_and_writes() {
    auto mock = std::make_unique<MockSink>();
    auto *raw = mock.get();
    std::unique_ptr<lig::interface::Sink> base = std::move(mock);
    ASSERT(base != nullptr);

    lig::component::internal::SinkWrapper wrapper{base};
    ASSERT(base == nullptr);

    std::vector<std::byte> data{std::byte{1}, std::byte{2}, std::byte{3}};
    wrapper.from(data);
    ASSERT_EQUAL(raw->size(), std::size_t{3});

    wrapper.open();
    ASSERT_EQUAL(raw->open_calls, 1);
}

void test_sink_wrapper_recovers_on_first_failure() {
    auto mock = std::make_unique<MockSink>();
    auto *raw = mock.get();
    raw->fail_next = true;
    std::unique_ptr<lig::interface::Sink> base = std::move(mock);

    lig::component::internal::SinkWrapper wrapper{base};
    std::vector<std::byte> data{std::byte{1}, std::byte{2}, std::byte{3}};
    wrapper.from(data);

    // One reopen, then the retry writes the whole record.
    ASSERT_EQUAL(raw->open_calls, 1);
    ASSERT_EQUAL(raw->size(), std::size_t{3});
}

void test_sink_wrapper_buffers_then_drains_failure() {
    auto mock = std::make_unique<MockSink>();
    auto *raw = mock.get();
    std::unique_ptr<lig::interface::Sink> base = std::move(mock);
    lig::component::internal::SinkWrapper wrapper{base};

    // While the sink fails, bytes are retained in fail_data.
    raw->fail_always = true;
    std::vector<std::byte> data{std::byte{7}, std::byte{8}, std::byte{9}};
    wrapper.from(data);
    ASSERT_EQUAL(raw->size(), std::size_t{0});

    // On the next successful write, the retained bytes are drained first.
    raw->fail_always = false;
    std::vector<std::byte> next{std::byte{1}};
    wrapper.from(next);
    ASSERT_EQUAL(raw->size(), std::size_t{4});
    ASSERT(raw->written[0] == std::byte{7});
    ASSERT(raw->written[3] == std::byte{1});
}

void test_sink_wrapper_caps_failed_data() {
    auto mock = std::make_unique<MockSink>();
    auto *raw = mock.get();
    std::unique_ptr<lig::interface::Sink> base = std::move(mock);
    lig::component::internal::SinkWrapper wrapper{base};

    const std::size_t max = lig::component::internal::SinkWrapper::MaxFailDataSize;
    const std::size_t oversized = max + 72 * 1024;
    std::vector<std::byte> data(oversized);
    for (std::size_t i = 0; i < data.size(); ++i) {
        data[i] = static_cast<std::byte>(i & 0xFF);
    }

    raw->fail_always = true;
    wrapper.from(data);
    raw->fail_always = false;

    std::vector<std::byte> trailer{std::byte{0xEE}};
    wrapper.from(trailer);

    // Exactly MaxFailDataSize retained bytes, keeping the newest ones, plus
    // the trailer written afterwards.
    ASSERT_EQUAL(raw->size(), max + 1);
    ASSERT(raw->written[0] == data[oversized - max]);
    ASSERT(raw->written[max - 1] == data[oversized - 1]);
    ASSERT(raw->written[max] == std::byte{0xEE});
}

void test_sink_wrapper_persistent_failure_does_not_crash() {
    auto mock = std::make_unique<AlwaysFailSink>();
    std::unique_ptr<lig::interface::Sink> base = std::move(mock);
    lig::component::internal::SinkWrapper wrapper{base};
    std::vector<std::byte> data{std::byte{1}, std::byte{2}, std::byte{3}};
    wrapper.from(data);
    wrapper.from(data);
    ASSERT(true);
}

// ---------------------------------------------------------------------------
// SyncTransport
// ---------------------------------------------------------------------------

void test_sync_transport_kind() {
    lig::component::SyncTransport transport{};
    ASSERT(transport.kind() == lig::interface::ITransport::Kind::Sync);
}

void test_sync_transport_set_max_cache_size_range() {
    lig::component::SyncTransport transport{};
    ASSERT(!transport.set_max_cache_size(1024));
    ASSERT(!transport.set_max_cache_size(128 * 1024));
    ASSERT(transport.set_max_cache_size(32 * 1024));
}

void test_sync_transport_set_formatter_and_sink_take_ownership() {
    lig::component::SyncTransport transport{};
    auto formatter = lig::component::createTextFormatter({});
    ASSERT(formatter != nullptr);
    transport.set_formatter(formatter);
    ASSERT(formatter == nullptr);

    auto sink = std::make_unique<MockSink>();
    std::unique_ptr<lig::interface::Sink> base = std::move(sink);
    transport.add_sink(base);
    ASSERT(base == nullptr);
}

void test_sync_transport_from_and_flush() {
    auto mock = std::make_unique<MockSink>();
    auto *raw = mock.get();
    std::unique_ptr<lig::interface::Sink> base = std::move(mock);

    lig::component::SyncTransport transport{};
    std::unique_ptr<const lig::interface::Formatter> formatter =
        std::make_unique<FixedFormatter>();
    transport.set_formatter(formatter);
    transport.add_sink(base);
    ASSERT(base == nullptr);

    auto task = format_task();
    for (int i = 0; i < 10; ++i) {
        transport.from(task);
    }
    transport.flush();
    ASSERT_EQUAL(raw->size(), std::size_t{10} * kRecordBytes);

    // Second flush writes nothing.
    transport.flush();
    ASSERT_EQUAL(raw->size(), std::size_t{10} * kRecordBytes);
}

void test_sync_transport_instances_are_independent() {
    auto first_mock = std::make_unique<MockSink>();
    auto *first_raw = first_mock.get();
    auto second_mock = std::make_unique<MockSink>();
    auto *second_raw = second_mock.get();
    std::unique_ptr<lig::interface::Sink> first_base = std::move(first_mock);
    std::unique_ptr<lig::interface::Sink> second_base = std::move(second_mock);

    lig::component::SyncTransport first{};
    std::unique_ptr<const lig::interface::Formatter> first_formatter =
        std::make_unique<FixedFormatter>();
    first.set_formatter(first_formatter);
    first.add_sink(first_base);

    lig::component::SyncTransport second{};
    std::unique_ptr<const lig::interface::Formatter> second_formatter =
        std::make_unique<FixedFormatter>();
    second.set_formatter(second_formatter);
    second.add_sink(second_base);

    // Both transports are used from the same thread: the per-thread cache
    // lookup must return each transport's own slot.
    auto task = format_task();
    for (int i = 0; i < 10; ++i) {
        first.from(task);
        second.from(task);
    }
    first.flush();
    second.flush();

    ASSERT_EQUAL(first_raw->size(), std::size_t{10} * kRecordBytes);
    ASSERT_EQUAL(second_raw->size(), std::size_t{10} * kRecordBytes);
}

void test_sync_transport_cache_is_per_thread() {
#if defined(__MINGW32__)
    // KNOWN TOOLCHAIN BUG: with MinGW/GCC 15 a thread that exits while it owns
    // a non-trivial `thread_local` object corrupts the heap. SyncTransport
    // stores its per-thread cache in exactly such an object, so creating a
    // producer thread here would abort the whole suite on this platform. The
    // scenario runs on every other platform.
    std::printf("[   SKIP   ] test_sync_transport_cache_is_per_thread (MinGW thread_local)\n");
    return;
#else
    auto mock = std::make_unique<MockSink>();
    auto *raw = mock.get();
    std::unique_ptr<lig::interface::Sink> base = std::move(mock);

    lig::component::SyncTransport transport{};
    std::unique_ptr<const lig::interface::Formatter> formatter =
        std::make_unique<FixedFormatter>();
    transport.set_formatter(formatter);
    transport.add_sink(base);
    transport.set_max_cache_size(64 * 1024);

    auto task = format_task();
    auto producer = [&] {
        for (int i = 0; i < 100; ++i) {
            transport.from(task);
        }
        // flush() only touches the calling thread's cache, which is exactly
        // what makes this test meaningful.
        transport.flush();
    };

    std::thread first{producer};
    std::thread second{producer};
    first.join();
    second.join();

    ASSERT_EQUAL(raw->size(), std::size_t{2 * 100} * kRecordBytes);
#endif
}

// ---------------------------------------------------------------------------
// AsyncTransport
// ---------------------------------------------------------------------------

void test_async_transport_kind() {
    lig::component::AsyncTransport transport{};
    ASSERT(transport.kind() == lig::interface::ITransport::Kind::Async);
}

void test_async_transport_set_max_cache_size_range() {
    lig::component::AsyncTransport transport{};
    ASSERT(!transport.set_max_cache_size(1024));
    ASSERT(!transport.set_max_cache_size(128 * 1024));
    ASSERT(transport.set_max_cache_size(32 * 1024));
}

void test_async_transport_from_and_flush() {
    auto mock = std::make_unique<MockSink>();
    auto *raw = mock.get();
    std::unique_ptr<lig::interface::Sink> base = std::move(mock);

    lig::component::AsyncTransport transport{};
    std::unique_ptr<const lig::interface::Formatter> formatter =
        std::make_unique<FixedFormatter>();
    transport.set_formatter(formatter);
    transport.add_sink(base);
    transport.start();

    auto task = format_task();
    for (int i = 0; i < 10; ++i) {
        transport.from(task);
    }
    transport.flush();
    ASSERT_EQUAL(raw->size(), 10 * kRecordBytes);

    // A second flush is a no-op for the byte count.
    transport.flush();
    ASSERT_EQUAL(raw->size(), 10 * kRecordBytes);

    transport.stop();
}

void test_async_transport_multi_producer_delivers_everything() {
    auto mock = std::make_unique<MockSink>();
    auto *raw = mock.get();
    std::unique_ptr<lig::interface::Sink> base = std::move(mock);

    lig::component::AsyncTransport transport{};
    std::unique_ptr<const lig::interface::Formatter> formatter =
        std::make_unique<FixedFormatter>();
    transport.set_formatter(formatter);
    transport.add_sink(base);
    transport.start();

    constexpr int kThreads = 4;
    constexpr int kPerThread = 250;
    auto task = format_task();
    {
        std::vector<std::thread> producers;
        producers.reserve(kThreads);
        for (int i = 0; i < kThreads; ++i) {
            producers.emplace_back([&] {
                for (int j = 0; j < kPerThread; ++j) {
                    transport.from(task);
                }
            });
        }
        for (auto &producer : producers) {
            producer.join();
        }
    }
    transport.flush();
    ASSERT_EQUAL(raw->size(), std::size_t{kThreads} * kPerThread * kRecordBytes);

    transport.stop();
}

void test_async_transport_stop_drains_pending() {
    auto mock = std::make_unique<MockSink>();
    auto *raw = mock.get();
    std::unique_ptr<lig::interface::Sink> base = std::move(mock);

    lig::component::AsyncTransport transport{};
    std::unique_ptr<const lig::interface::Formatter> formatter =
        std::make_unique<FixedFormatter>();
    transport.set_formatter(formatter);
    transport.add_sink(base);
    transport.start();

    auto task = format_task();
    // Regression: stop() may arrive before the worker has completed its first
    // loop iteration. The shutdown drain used to spin forever because cache_
    // still had capacity 0; it must now reserve the cache and finish.
    for (int i = 0; i < 50; ++i) {
        transport.from(task);
    }
    transport.stop();

    const std::size_t expected = 50 * kRecordBytes;
    for (int i = 0; i < 2000 && raw->size() < expected; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds{2});
    }
    ASSERT_EQUAL(raw->size(), expected);
}

void test_async_transport_stop_without_start_is_safe() {
    lig::component::AsyncTransport transport{};
    // No worker was ever started: stop() must not block or push a sentinel
    // into a queue nobody drains.
    transport.stop();
    ASSERT(transport.kind() == lig::interface::ITransport::Kind::Async);
}

int main() {
    TEST(test_data_move_ctor);
    TEST(test_data_move_assign);
    TEST(test_data_buffer_push_and_flush);
    TEST(test_data_buffer_exact_batch_and_empty_push);
    TEST(test_data_buffer_set_batch_size_validation);
    TEST(test_data_buffer_push_into_reused_vector);
    TEST(test_sink_wrapper_takes_ownership_and_writes);
    TEST(test_sink_wrapper_recovers_on_first_failure);
    TEST(test_sink_wrapper_buffers_then_drains_failure);
    TEST(test_sink_wrapper_caps_failed_data);
    TEST(test_sink_wrapper_persistent_failure_does_not_crash);
    TEST(test_sync_transport_kind);
    TEST(test_sync_transport_set_max_cache_size_range);
    TEST(test_sync_transport_set_formatter_and_sink_take_ownership);
    TEST(test_sync_transport_from_and_flush);
    TEST(test_sync_transport_instances_are_independent);
    TEST(test_sync_transport_cache_is_per_thread);
    TEST(test_async_transport_kind);
    TEST(test_async_transport_set_max_cache_size_range);
    TEST(test_async_transport_from_and_flush);
    TEST(test_async_transport_multi_producer_delivers_everything);
    TEST(test_async_transport_stop_drains_pending);
    TEST(test_async_transport_stop_without_start_is_safe);
    return test::report();
}

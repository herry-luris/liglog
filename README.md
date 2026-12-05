# liglog

A C++20 logging library with constant front-end latency and no per-write mutex contention across producer threads.

`LIGLOG` focuses on one thing: **keep the cost of a front-end log call flat regardless of argument count, and avoid per-write mutex contention across producer threads.** Formatting, file I/O, and rotation all happen on transport threads.

---

## Why liglog

- **Constant producer-side cost.** ~31 ns per call on the reference build, whether the call has zero or three arguments, because the front-end only captures arguments and formatting runs on the transport thread.
- **No per-write mutex contention.** Per-thread buffers scale to 16 producer threads (~32 ns/op amortised); spdlog's `_mt` sinks flatten out around ~558 ns/op because they serialise formatting and writing on one mutex. See [Performance](#performance).
- **One formatter per transport, many sinks per transport.** Write to a colored terminal and a rotating file simultaneously without duplicating work at the call site.
- **Runtime configuration.** Formatter, sink, and transport kind are chosen at runtime. The call site needs no template instantiation.
- **Custom components.** `Sink`, `Formatter`, and `ITransport` are abstract interfaces. Derive and plug in.

## When not to use liglog

- You need a pattern formatter (`"%Y-%m-%d %H:%M:%S %l %v"`).
- You need daily rotation, compression, or retention policies.
- You need industrial-grade cross-platform maturity (liglog is a personal project; the Windows build compiles and is exercised by the benchmarks, but has known sink issues — see [Known limitations](#known-limitations)).
- You care more about `fmt`'s formatting throughput for very simple formats, or you need `fmt`'s compile-time format checking.

---

## 30-second start

```cpp
#include "lig.hpp"

int main() {
    lig::config()
        .transport()
            .text_formatter().submit()
            .console_sink().submit()
            .submit()
        .start();

    lig::Info{}("hello {}", 42);
}
```

Output:

```
2026-10-28 23:20:04.123 - [Info] 1234567890 (main.cpp:6) mainhello 42
```

> `LogHead::now` has millisecond resolution, so the timestamp renders exactly three fractional digits.
>
> `TextFormatter` currently inserts no separator between `funcname` and `body`, so `main` and `hello 42` run together. To separate them, use a custom formatter or prepend a space to the body.

---

## Install / Build

```bash
git clone https://github.com/herry-luris/liglog
cd liglog

cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

```cmake
add_subdirectory(liglog)          # or add_subdirectory(third_party/liglog)
target_link_libraries(my_app PRIVATE liglog)
```

Compile-time level filter: `-DLIG_LOGGER_LEVEL=0/1/2` (0 keeps everything, 1 drops below Info, 2 drops below Warn; the low-level calls are completely eliminated by `if constexpr`). Runtime filtering: `lig::config().level(...)` adjusts `g_level`.

---

## Common scenarios

### Write to the console

```cpp
lig::config()
    .level(lig::Level::Info)
    .transport()
        .text_formatter().timestamp(true).submit()
        .console_sink().to_err(true).submit()
        .submit()
    .start();
```

### Write to a rotating file

```cpp
lig::config()
    .transport()
        .text_formatter().submit()
        .file_sink()
            .dir("/var/log/myapp")
            .filename("app.log")
            .max_file_size(64 * 1024 * 1024)
            .sync_interval(100)            // fsync every 100 writes
            .submit()
        .kind(lig::interface::ITransport::Kind::Async)
        .submit()
    .start();
```

> When `dir` and `filename` are set separately, `file` has no parent path, so `rotate_file_ = dir / "app.log"` and rotated files are `dir / "1_app.log"`, etc. If you instead use `filename("/var/log/myapp/app.log")` with a parent path, pass `change_dir = true` or set `dir` explicitly in `FileSinkConfig`.

### Write to both console and file

One formatter per transport, many sinks per transport:

```cpp
lig::config()
    .transport()
        .text_formatter().timestamp(true).submit()
        .console_sink().to_err(true).submit()
        .file_sink().dir("/var/log/myapp").filename("app.log").submit()
        .kind(lig::interface::ITransport::Kind::Async)
        .submit()
    .start();
```

If the console should be colored and the file should be plain text, use two transports, each with its own formatter:

```cpp
using Kind = lig::interface::ITransport::Kind;

lig::config()
    .transport()                                    // terminal, colored, sync
        .term_formatter()
            .state<lig::Level::Error>(red_bold)
            .submit()
        .console_sink().to_err(true).submit()
        .kind(Kind::Sync)
        .submit()
    .transport()                                    // file, plain text, async
        .text_formatter().submit()
        .file_sink().dir("/var/log/myapp").filename("app.log").submit()
        .kind(Kind::Async)
        .submit()
    .start();
```

### Custom Sink (advanced)

```cpp
class SharedMemorySink : public lig::interface::Sink {
  public:
    auto write(const void *data, size_t len) -> WriteRes override {
        // copy into a shared-memory ring buffer
        WriteRes r{};
        r.len = len;
        return r;
    }
    auto is_valid() const noexcept -> bool override { return true; }
};

class SharedMemorySinkConfig : public lig::interface::ISinkConfig {
  public:
    auto start() -> std::unique_ptr<lig::interface::Sink> override {
        return std::make_unique<SharedMemorySink>();
    }
};

auto cfg = std::make_unique<SharedMemorySinkConfig>();
lig::config()
    .transport()
        .text_formatter().submit()
        .sink(std::move(cfg))
        .submit()
    .start();
```

### Custom Formatter (advanced)

```cpp
class JsonFormatter : public lig::interface::Formatter {
  public:
    void format(const lig::LogEntry &entry, std::vector<std::byte> &buf) const override {
        auto s = std::format(R"({{"level":"{}","msg":"{}"}})",
                             lig::get_level_string(entry.head.level), entry.body);
        const auto *p = reinterpret_cast<const std::byte *>(s.data());
        buf.insert(buf.end(), p, p + s.size());
    }
};

class JsonFormatterConfig : public lig::interface::IFormatterConfig {
  public:
    auto start() -> std::unique_ptr<const lig::interface::Formatter> override {
        return std::make_unique<JsonFormatter>();
    }
};

auto fmt = std::unique_ptr<lig::interface::IFormatterConfig>(
    std::make_unique<JsonFormatterConfig>());
lig::config()
    .transport()
        .formatter(fmt)
        .console_sink().submit()
        .submit()
    .start();
```

### Flush and shutdown

```cpp
// Flush all transports. For Async this blocks until the worker has drained the queue
// and written to the sinks; it does not fsync.
lig::logger::getBackend<lig::InnerBackend>().flush();

// Stop. Async workers drain remaining tasks and exit.
lig::logger::getBackend<lig::InnerBackend>().stop();
```

---

## Architecture

Four layers: **front-end → backend → transport → formatter + sink**.

```
┌──────────────────────────────────────────────────────────────┐
│  Front-end (any thread)                                      │
│    lig::Info{}("...") → Log<L, BE>::operator()               │
│      ├─ compile-time filter (LIG_LOGGER_LEVEL)               │
│      ├─ runtime filter (g_level)                             │
│      ├─ capture LogHead + arguments → Task                   │
│      └─ getBackend<BE>().submit(Task)                        │
└────────────────────────────┬─────────────────────────────────┘
                             ▼
┌──────────────────────────────────────────────────────────────┐
│  InnerBackend (process singleton) → dispatch to each Transport │
└────────────────────────────┬─────────────────────────────────┘
              ┌──────────────┴──────────────┐
              ▼                             ▼
┌──────────────────────────┐  ┌──────────────────────────┐
│  SyncTransport           │  │  AsyncTransport          │
│  thread_local cache      │  │  VyukovMpmc<Task, 512>   │
│  from() → format + cache │  │  from() → try_push       │
│  flush() → write sinks   │  │  worker → format + batch │
└──────────┬───────────────┘  └──────────┬───────────────┘
           ▼                             ▼
┌──────────────────────────────────────────────────────────────┐
│  Formatter + Sink[] (per transport)                          │
│    TextFormatter / TermFormatter / custom                    │
│    ConsoleSink / FileSink / custom                           │
└──────────────────────────────────────────────────────────────┘
```

### Key design points

**1. Deferred formatting.** The front-end does not call `std::vformat`. It captures the format-string pointer, the arguments (by value), and a `LogHead` (level, line, filename, funcname, thread_id, now) into a type-erased `Task` (128-byte inline buffer; heap fallback for larger captures). `vformat` runs on the transport thread.

**2. One formatter per transport, many sinks per transport.** `TransportConfig` holds exactly one `Formatter` and any number of `Sink`s. Each transport formats independently. Custom formatters and sinks plug in through the same interfaces.

**3. Transport kind is a runtime choice.** `SyncTransport` formats on the calling thread with a `thread_local` cache; `AsyncTransport` pushes into a bounded MPMC queue (`VyukovMpmc<Task, 512, Strategy::Wait>`). The front-end dispatches through `ITransport` and does not know which kind it is talking to.

**4. Explicit backpressure.** `AsyncTransport::from` waits up to 3 ms for a queue slot. If the queue stays full, it falls back to formatting inline and appending to a mutex-protected overflow buffer, which the worker drains on its next iteration. Under sustained overload, latency degrades from ns to µs, but no message is dropped.

---

## Performance

Measured with `benchmarks/bench_liglog` and `benchmarks/bench_spdlog`, both
driven by the same harness: real formatter, counting sink (no syscalls),
warm-up, median of 7 rounds, no CPU pinning.

- CPU: AMD Ryzen 9 7940H (Zen 4, 8C/16T)
- OS / toolchain: Windows 11, MinGW-w64 GCC 15.2, CMake 4.5.1
- Build: `Release` (`-O3` library, `-O2` benchmarks)
- spdlog: 1.17.0 + fmt 12.2.1 (vcpkg), compiled header-only, same header fields

| Scenario | liglog | spdlog | Faster |
|---|---:|---:|---|
| Producer call, no args | 30.8 ns | 45.9 ns | liglog 1.5× |
| Producer call, mixed args | 31.5 ns | 98.9 ns | liglog 3.1× |
| Sync end-to-end (null sink) | 144 ns | 129 ns | spdlog 1.1× |
| Async end-to-end (null sink, 1 worker) | 160 ns | 528 ns | liglog 3.3× |
| Sync end-to-end (file sink) | 194 ns | 280 ns | liglog 1.4× |
| Formatter, all fields | 69.7 ns | 80.0 ns | liglog 1.2× |
| Multi-thread sync, 16 threads | 31.6 ns/op | 558 ns/op | liglog 17.7× |
| Multi-thread async, 16 threads | 349 ns/op | 9,971 ns/op | liglog 28.6× |
| Mixed workload (3 records) | 535 ns | 446 ns | spdlog 1.2× |

`Producer call` is what the *producer thread* pays: liglog captures and defers
formatting, while spdlog formats the user arguments on the caller (it has no
deferred formatting). Multi-threaded rows are amortised throughput
(`wall time / total operations`), not per-call latency.

**Summary**: liglog is ahead on the producer-side call, on async submission,
on the file path, on full-header formatting (the timestamp is formatted once
per millisecond and the header is built with a single append), and on every
multi-threaded row. spdlog is still ahead on the plain single-threaded sync
path by ~11% and on minimal formatting by ~18%; its pattern formatter is very
good when there is little to format. The multi-threaded gap comes from the
design: liglog formats into per-thread buffers and takes no lock per record,
whereas spdlog's `_mt` sinks serialise formatting and writing on one mutex.
The async gap additionally reflects spdlog's default async queue (mutex +
condition variable, 8192 entries), which degrades badly with many producers;
with a slow sink (file, network) the picture would change, because spdlog's
worker only performs I/O while liglog's worker also formats.

Full data: `res.log` and `benchmarks/results/spdlog_vs_liglog.md`. Reproduce
with `pwsh -File benchmarks/compare.ps1` (Windows) or
`./benchmarks/compare.sh build` (bash), after configuring
`-DLIGLOG_SPDLOG_INCLUDE_DIR=<spdlog include dir>`.

> These numbers replace the previous table. That table came from a benchmark
> that configured per-scenario backends but submitted through `lig::Info`,
> i.e. the process-wide `InnerBackend` with no transports: it measured an
> empty dispatch loop and wrote zero bytes to its sink. See
> `benchmarks/results/README.md` for the details.

---

## Known limitations

1. **`FileSink` absolute-path + `change_dir = false` rotation trap.** If `file` has a parent path (e.g. `"/var/log/app.log"`) and `change_dir = false`, `set_file` sets `rotate_file_` to the absolute path, but `get_next_file()` uses `config_.dir`. The first rotation goes to `config_.dir` instead of `/var/log`. Pass `change_dir = true` or explicitly `set_directory("/var/log")`.
2. **`Config::start()` is not idempotent.** Calling it twice creates duplicate formatters/sinks, then discards them (no leak, wasted work).
3. **`TransportConfig` must have a formatter before `start()`.** Otherwise the null pointer is dereferenced.
4. **Empty `Task` must not be invoked.** `Task::operator()` asserts in debug builds; release builds are undefined behaviour. Only `AsyncTransport` uses empty tasks as flush sentinels.
5. **`AsyncTransport`'s overflow buffer is unbounded.** Under sustained overload it grows without limit.
6. **`Log`'s constructor captures `source_location`.** A `static thread_local Info logger{}` reports the declaration site, not the call site.
7. **Arguments are captured by value.** Large `std::string` arguments cost one heap allocation per call. Pass `std::string_view` or `const char*` to avoid the copy.
8. **No pattern formatter, daily rotation, compression, or retention policies.** Use spdlog if you need these.

---

## Build and test

### CMake options

```bash
cmake -B build -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DLIGLOG_BUILD_TEST=ON \
    -DLIGLOG_BUILD_BENCHMARKS=ON \
    -DLIG_LOGGER_LEVEL=0
```

| Option | Default | Description |
|---|---|---|
| `LIGLOG_BUILD_TEST` | `ON` | Build unit tests |
| `LIGLOG_BUILD_BENCHMARKS` | `ON` | Build benchmarks |
| `LIGLOG_SPDLOG_INCLUDE_DIR` | empty | Include directory of a spdlog tree; enables the header-only `bench_spdlog` comparison |
| `LIGLOG_BUILD_PROFILE` | `OFF` | Build the CPU sampling profiler harness (`benchmarks/profile`) |
| `LIG_LOGGER_LEVEL` | `0` | Compile-time level filter: 0 = dynamic, 1 = drop below Info, 2 = drop below Warn |

### Tests and benchmarks

```bash
ctest --test-dir build --output-on-failure

# Single suites; --filter, --reps and --json are supported.
./build/benchmarks/bench_liglog --json benchmarks/results/bench_liglog.json
./build/benchmarks/bench_spdlog --json benchmarks/results/bench_spdlog.json

# Both suites plus the comparison report (writes res.log and
# benchmarks/results/spdlog_vs_liglog.md).
pwsh -File benchmarks/compare.ps1        # Windows
./benchmarks/compare.sh build            # bash
```

Tests cover `Level` / `Status` / `Task` (inline/heap, move/copy) / `Log`
submission and level filtering / both formatters / both sinks / `DataBuffer` /
`SinkWrapper` / both transports / `VyukovMpmc` / fluent config and
`InnerBackend` lifecycle / `TermStr`.

Benchmarks print one row per scenario on stdout and report failed correctness
checks on stderr; `--filter SUBSTR` selects scenarios and `--json PATH` writes
machine-readable results.

---

## Project status

**Experimental library.** The API may change; there is no ABI/API stability promise. The Windows build is exercised by the benchmark suite above, and the Windows-specific sink issues found during that work are fixed.

Suitable for: multiple producer threads, constant front-end latency, a simpler formatter set. Not suitable for: pattern formatter, rotation policies, or a battle-tested industrial implementation.

---

## Project layout

```
liglog/
├── CMakeLists.txt
├── include/
│   ├── lig.hpp               # Entry point, InnerBackend, Config, TransportConfig
│   ├── interface.hpp         # Level, Status, LogHead, LogEntry, Sink, Formatter, ITransport
│   ├── logger.hpp            # Task, Log<L, BE>, g_level
│   ├── component/
│   │   ├── formatter.hpp     # TextFormatter, TermFormatter
│   │   ├── sink.hpp          # FileSink, ConsoleSink
│   │   └── transport.hpp     # SyncTransport, AsyncTransport, DataBuffer, SinkWrapper
│   ├── nlqueue/mpmc.hpp      # VyukovMpmc (used by AsyncTransport)
│   └── term_ctl/term_ctl.hpp # ANSI terminal color
├── src/                      # formatter.cpp, sink.cpp, transport.cpp
├── tests/                    # unit tests (test_help.hpp, no framework)
├── benchmarks/               # benchmarks (bench_help.hpp, no framework)
└── docs/api.md               # full API reference
```

---

## Migrating from spdlog

```cpp
// spdlog
spdlog::info("hello {}", 42);
spdlog::error("failed: {}", err);

// liglog
lig::Info{}("hello {}", 42);
lig::Error{}("failed: {}", err);
```

Configuration moves from `spdlog::set_pattern` / `spdlog::sinks::...` to `lig::config().transport().text_formatter()...`. See [Common scenarios](#common-scenarios). Note that liglog has no `pattern_formatter`; a custom formatter is required for custom output formats.

---

## API reference

See [`docs/api.md`](docs/api.md) for the complete API reference, including parameter meanings, preconditions and postconditions, thread-safety guarantees, and edge-case tables.

---

## License

MIT. See `LICENSE` for details.

---

## Acknowledgements

- **Vyukov MPMC**: Dmitry Vyukov's slot-generation design. `nlqueue::VyukovMpmc` is a direct implementation.
- **spdlog**: Gabi Melman's C++ logging library. `benchmarks/bench_spdlog.cpp` compares against it.
- **fmt**: Victor Zverovich's formatting library. spdlog uses it; liglog uses `std::format`.

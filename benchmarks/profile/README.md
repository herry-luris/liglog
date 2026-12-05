# Sampling profiler

`bench_profile` records where liglog actually spends CPU time. It exists
because none of the usual Windows sampling front ends are usable in this
environment:

| Tool | Status here |
|---|---|
| Windows Performance Recorder / WPA (ETW kernel sampling) | requires administrator rights (`0xC5585011`) |
| LLDB (`process attach` + `bt all`) | attach denied by the environment |
| `gprof` (`-pg` on MinGW) | produces `gmon.out`, but the flat profile is empty — no PC sampling |
| VSDiagnostics (VS standard collector) | COM activation denied |

So the sampler lives in the benchmark process itself. It is a small, honest
statistical profiler:

1. A sampler thread suspends the thread under test every 200 µs.
2. It reads the instruction pointer with `GetThreadContext` and walks the stack
   with `RtlVirtualUnwind` (x64 unwind data), recording up to 8 frames.
3. Addresses are stored relative to the executable's load base.
4. `symbolize.ps1` reads the PE image base from the file (the in-memory header
   is relocated by ASLR), turns offsets into file addresses, and resolves them
   with `llvm-symbolizer` using DWARF and inline chains.

Self time is attributed to the innermost frame, so a sample inside an inlined
`put_str` shows up as `std::vector::_M_range_insert`, and a sample inside
`std::vformat` shows up as the corresponding `std::__format` routine.

## Usage

```powershell
# 1. Configure and build (debug info is added automatically).
cmake -B build -DLIGLOG_BUILD_PROFILE=ON
cmake --build build --target bench_profile

# 2. Collect samples (about 5,000 samples/second/scenario).
./build/benchmarks/profile/bench_profile --seconds 2 --out profile_raw.csv

# 3. Turn samples into a flat profile.
pwsh -File benchmarks/profile/symbolize.ps1 `
     -Csv profile_raw.csv `
     -Exe build/benchmarks/profile/bench_profile.exe `
     -Out profile_report.md
```

`run_profile.ps1` does steps 2 and 3 in one command:

```powershell
pwsh -File benchmarks/profile/run_profile.ps1 -BuildDir build -OutDir benchmarks/results
```

## Reading the output

Each scenario gets a table of self-time percentages plus the fraction of
samples whose leaf frame was outside the executable (allocator, ntdll, CRT).
Those frames cannot be symbolized here, so treat "outside executable" as one
opaque bucket.

Sampling is statistical: percentages are ±1–2 points at ~10,000 samples per
scenario. Compare scenarios, not individual rows.

## Limitations

- **Windows only.** On Linux `perf record -g` is strictly better; the
  `#error` in `profiler.hpp` makes that explicit.
- **Main thread only.** The sampler follows one thread. Async-transport
  workers are not sampled; their formatting cost is covered by the
  `sync_text_end_to_end` and `text_formatter_*` scenarios, which execute the
  same formatter code on the main thread.
- **Suspension is not free.** `SuspendThread`/`GetThreadContext` cost ~50 µs,
  so the effective rate is a few thousand samples per second, and the workload
  is briefly paused on every sample. This biases *timing* slightly; the ratios
  between functions stay meaningful.
- **No call graph.** Only self time is aggregated. The raw CSV keeps 8 frames
  per sample if a call tree is wanted later.
- The Windows-only `prof::Sampler` needs no administrator rights, which is the
  whole point.

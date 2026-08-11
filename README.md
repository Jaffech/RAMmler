# RAMmler

RAM bandwidth and latency benchmark for Linux and Windows, in the style of
AIDA64: sequential and random bandwidth (read/write/copy) across a size
range from 16 KiB to 4 GiB, a latency curve via pointer chasing, and a
summary broken down by cache level (L1/L2/L3/DRAM). All bandwidth tests
run multi-threaded across all logical cores by default.

Cache sizes are auto-detected at runtime (not hardcoded) - so the tool
delivers meaningful measurement points on different hardware, whether
that's e.g. 32 KiB or 48 KiB L1 cache, 8 or 24 cores.

## Build

### Linux
```bash
make                  # equivalent to: gcc -O3 -march=native -Wall -Wextra -o RAMmler RAMmler.c -lm -lpthread
```

### Windows (cross-compiled via MinGW)
```bash
make windows          # equivalent to: x86_64-w64-mingw32-gcc -O3 -Wall -Wextra -static \
                       #                  -o RAMmler.exe RAMmler.c -lm -lpthread -ladvapi32
```
`-march=native` is deliberately **not** set for the Windows build: since
this cross-compiles for a different machine, `-march=native` would bake
in the capabilities of the build machine instead of the target machine -
on a different CPU (e.g. a tester with a different processor) this
risks an illegal-instruction crash. Anyone compiling natively on Windows
themselves (e.g. via MSYS2/MinGW-w64 directly on the target machine) can
safely add `-march=native`.

Further targets:
```bash
make debug            # -O0 -g debug build
make clean             # cleanup (RAMmler, RAMmler.exe)
```

## Usage

```bash
./RAMmler                  # default run, max. 4096 MiB buffer, all cores
./RAMmler 2048              # max. 2 GiB buffer (e.g. when free RAM is limited)
./RAMmler -fast             # faster run, 0.5s instead of 1.5s per test
./RAMmler -fast 1024        # both combined
./RAMmler -y                # skip start prompt (for scripts)
./RAMmler -t 1              # single-threaded (comparison/reference)
./RAMmler -t 8              # fixed thread count instead of auto-detection
```

On Windows, use `RAMmler.exe` instead of `./RAMmler` accordingly - can
also be started via double-click.

After printing the system info, the program asks **"Start test? [y/N]"**
before allocating the buffer and starting the actual measurement -
anything other than `y` (including a plain Enter) aborts cleanly. This
prevents anything from starting accidentally, e.g. on a curious
double-click. For automated/scripted runs, `-y`/`--yes` skips this
prompt. On Windows, the console window additionally stays open after the
program ends ("Press any key to exit...") - otherwise it would close
immediately again on a double-click start, before the result could be
read.

For more meaningful values (less jitter from scheduler/turbo boost):
```bash
sudo taskset -c 0 ./RAMmler -t 1  # pin to a fixed core (Linux, root)
```

## Multi-Threading

Bandwidth tests (sequential + random) run multi-threaded across all
auto-detected logical cores by default - the buffer is split into N
disjoint chunks per test, each thread measures its own piece, and the
results are summed (same method as Intel MLC/AIDA64 for multi-thread
bandwidth). This applies to all cache levels including L1/L2 - even
though L1/L2 are per-core-private resources, "N cores simultaneously
deliver L1/L2-resident throughput" is a distinct, valid measure (just a
different one than "throughput of a single core").

`-t 1` forces the old single-core behavior, e.g. for comparison. The
latency curve always stays single-threaded, since it deliberately
measures unloaded access latency ("loaded latency" would be a different
metric, not covered here).

## What Is Measured

- **Sequential bandwidth** (`memcpy`/`memset`-style access patterns):
  read, write, copy across 21 test sizes from 16 KiB to 4 GiB (including
  48 KiB as a common L1 upper bound and 96 MiB as a typical large-L3
  size). The result is the median of several individual runs (9 for
  ≤4 MiB, 5 for ≤256 MiB, 3 above that), to filter out cache warm-up
  effects and turbo-boost-ramp outliers.
- **Random bandwidth** (64-byte-granular accesses, cache-line size):
  32 independent xorshift64 streams with separate accumulators run in
  parallel, to measure genuine memory bandwidth rather than pure access
  latency (a single serial access chain would only show latency).
- **Latency curve** (pointer chasing): a randomly linked list is walked
  step by step, across 28 sizes from 16 KiB to 4 GiB - reveals where L1
  ends, where L2/L3 begin, and where the jump into the DRAM range
  happens. Always single-threaded.
- **Summary**: per cache level (L1/L2/L3/DRAM), the *largest* measured
  test size of that level is shown, not the peak value - the smallest
  size of a level is most heavily distorted by cache spillover from the
  level below. The DRAM value is a dedicated measurement point at 8x the
  L3 size, so CPUs with different L3 sizes (e.g. 96 MiB vs. 16 MiB) get
  a fairly comparable DRAM measurement point instead of simply the
  largest available test size. Coloring everywhere (bandwidth tables,
  latency curve, summary) consistently follows the actual cache level of
  the test size (L1 green, L2 cyan, L3 yellow, DRAM orange). The system
  info block is additionally repeated directly before the summary, so a
  screenshot of just the lower part still shows the full hardware
  context.

## System Requirements

- Linux: glibc with `sysconf(_SC_LEVELx_CACHE_SIZE)` support (standard on
  all common distributions), `/proc/cpuinfo` readable, pthread
  (`-lpthread`, present on any common distribution).
- Windows: Windows 10 or newer recommended (for ANSI color output in the
  console via `ENABLE_VIRTUAL_TERMINAL_PROCESSING`) - also runs on older
  versions, then possibly without colors/with raw escape codes.
- Enough free RAM for the desired buffer (default 4096 MiB, reducible via
  the size argument).

## Sample Output (Short Form)

```
RAMmler v4.7  -  RAM Bandwidth & Latency Benchmark

  System
  +- CPU         AMD Ryzen 9 9800X3D
  +- RAM         96 GiB
  +- Kernel      Linux 6.9.1-arch1-1
  +- Cache       L1  48 KiB  |  L2   1 MiB  |  L3  96 MiB
  +- Threads     16 (auto-detected)
  `- Max Alloc   4096 MiB

  Sequential Bandwidth  (full-stream)
  ...

  System
  ... (identical to the block above, directly before the summary)

  Summary  (L1-L3: largest tested size per level, DRAM: 8x L3 size)
  L1    48 KiB    ...
  L2     1 MiB    ...
  L3    96 MiB    ...
  DRAM  768 MiB   ...
```

## Known Limitations

- Random bandwidth values in virtualized environments (VMs without real
  DRAM controller pass-through) are not representative of real hardware.
- The Windows build was verified via cross-compile + Wine spot-check;
  it has not yet been cross-checked on real Windows hardware.

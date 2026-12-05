<p align="center">
  <img src="assets/RAMmler_logo.png" alt="RAMmler Logo" width="500">
</p>


# RAMmler

RAM bandwidth and latency benchmark for Linux and Windows, in the style of
AIDA64: sequential and random bandwidth (read/write/copy) across a size
range from 16 KiB to 2 GiB, a latency curve via pointer chasing, and a
summary broken down by cache level (L1/L2/L3/DRAM). All bandwidth tests
run multi-threaded by default, pinned to physical cores.

Cache sizes and CPU topology are auto-detected at runtime (not
hardcoded), so the tool delivers meaningful measurement points on
different hardware - 32 or 48 KiB L1, 8 or 24 cores, or a heterogeneous
multi-CCD design.

**Download:** ready-made binaries are attached to every
[release](https://github.com/Jaffech/RAMmler/releases) - `RAMmler_v<version>.exe`
for Windows and `RAMmler_v<version>_linux` (fully static, no dependencies;
`chmod +x`, then run it from a terminal). Building from source is only
needed if you want to modify the code (see Build at the end).

> **Status: pre-1.0.** The project follows semantic versioning with a
> leading zero - it is not yet functionally complete, and a minor version
> bump can still change measurement semantics (see the changelog for what
> changed and why). Figures are **not** comparable across a minor version
> boundary unless the changelog entry says otherwise.

## Usage

Double-click `RAMmler_v<version>.exe` on Windows. After a run the result stays on
screen until you press Enter, then the menu returns for the next run -
test set and thread count stay as last chosen. On Linux,
make `RAMmler_v<version>_linux` executable and open it via right-click
-> "Open in Console" (wording depends on the file manager). Everything is
set in the program's menu; the command-line options for scripted runs are
listed at the end.

After the system info, a number-driven menu lets you pick the test scope:

```
  Actual Testsettings
  ├─ Test Set    Benchmark
  └─ Sections    Summary x3 + R/W Mix + Loaded Latency + Score

  Test Sets
  --------------------------------------------------------------------------
  [1] Benchmark         Score: summary x3 (median) + R/W mix + loaded latency
  [2] Sequential Test   Sequential read/write/copy bandwidth
  [3] Random Test       Random read/write/copy bandwidth
  [4] Latency Test      Pointer-chasing latency curve
  [5] DRAM Test         Sequential + Random + latency, DRAM range only
  [6] Summary Test      Summary block only (no sweep table, no latency curve)
  [7] Summary x5        Summary block, repeated 5x back-to-back
  [8] Loaded Latency    Latency under background memory load (DRAM + L3)
  [9] R/W Ratio Sweep   Sequential bandwidth at fixed read/write ratios (DRAM)
  [10] Chain Sweep      Random read over the chain count (L2, L3, DRAM)

  Tools
  --------------------------------------------------------------------------
  [11] Thread Count         Change worker thread count for this run
  [12] Score List           Known systems and your last Benchmarks
  [13] Kernel Width         AVX-512 (switch to AVX2)

  Control
  --------------------------------------------------------------------------
  [0] Start Test

  Selection:
```

`[1]`-`[10]` switch the test set (the current selection is highlighted in
green and mirrored in the `Actual Testsettings` block), `[11]` changes the
thread count, `[12]` shows the score list (see Benchmark), `[13]`
switches the sequential kernels between AVX-512 and AVX2 (only shown on
CPUs with AVX-512), `[0]` starts the run. After the run, Enter brings the menu
back (screen and scrollback are cleared then - the CSV logs keep the
result). There is no exit option - closing the window or Ctrl+C does the
same.

- **Benchmark** gives one figure for comparing systems, the **RAMmler
  Score**, in about two minutes. It measures the summary three times and
  takes the median of every figure, then the DRAM bandwidth with reads and
  writes mixed per cacheline (R/W mix 75/25, 50/50 and 25/75; 100/0 and
  0/100 are the summary's sequential read and write) and the DRAM latency
  while the other cores run a sequential write load, then a read load
  (unthrottled, and paced to 25/50/75 % of that bandwidth; every level the
  median of three starts). The score is a weighted geometric mean against
  a reference system (10000 points): 75 % DRAM (sequential and random
  bandwidth, R/W mix, latency, loaded latency), 25 % caches (L1/L2/L3,
  bandwidth and latency half each); shown as total, DRAM and cache score,
  with the range of the single runs. The latency at 100 % load is shown
  but not scored: unthrottled, the queue in front of the memory fills up
  with however many background cores there are, so it follows the core
  count rather than the memory. Sequential read and write weigh less
  than copy: on a single-CCD Ryzen they stop at the Infinity Fabric link
  rather than at the memory, so they follow FCLK more than the DRAM
  timings. It counts as
  official only with the default settings - a manual thread count,
  `--nopin`, `--avx2`/Kernel Width, `-fast`, a smaller size limit or a
  run without large pages (4 KiB pages, see the `Pages` line) mark it
  `unofficial`. Scores are only comparable within the same score
  version (named in the note below the score). Below the score the own
  system stands in a block of its own, together with the last three
  Benchmarks of the same CPU (newest `_bench.csv` files of the current
  score version in `summary_logs/` of the working directory) and the
  change to the newest of them. The list of known systems with score,
  DRAM and cache score (default setup with the RAM profile, unless
  marked `hard tuned` or `slightly tuned`) is not part of the result, so
  a screenshot stays compact: `S` + Enter at the prompt after the run
  appends it below, menu entry `[12] Score List` shows it any time,
  together with the last Benchmarks of this CPU. The console shows
  only the median summary; one CSV file
  (`summary_logs/RAMmler_DDMMYY_HHMM_bench.csv`) holds all runs, the
  median, the R/W mix, the loaded latency and every score component with
  its weight and reference value.
- **Summary x5** repeats the summary measurement 5 times in the same
  process and shows the five summaries one below the other at the end,
  logged together in one CSV file (`summary_logs/RAMmler_DDMMYY_HHMM_x5.csv`,
  run number in the rightmost column). The mean over all five runs
  follows as a sixth block (in the CSV as rows with `Mean` in the `Run`
  column) - useful for seeing how much a
  single run still varies on a machine that looks idle.
- **DRAM Test** restricts the sweep table and the latency curve to the
  last L1/L2/L3 size (as a reference point) plus all larger sizes; the
  summary shows only DRAM and DRAM NT. **Summary Test** skips the sweep
  table and latency curve altogether.
- **Latency Test** allocates no bandwidth buffer, so it also works on
  systems with little free RAM, where the regular double buffer (default
  2x 2 GiB) would fail.

## CSV Logging

After every completed run, results are written as CSV: the summary to
`summary_logs/`, the full measurement series (sweep table, latency curve,
summary) to `complete_logs/`. File name `RAMmler_DDMMYY_HHMM.csv`; two
runs within the same minute get `_2`, `_3`, ... appended instead of
overwriting the earlier file.

Separator `;` with a decimal comma - the combination Excel and LibreOffice
read as numbers without an import dialog under a German locale. Both files
carry the same header block (CPU, cache sizes, physical core count, page
mode, latency CPU and the page mode of the latency buffer, pinning status,
ISA level, test set, time per test), so the summary alone stays
interpretable. Values that were not measured appear as an empty cell
rather than `n/a` or `0`, keeping the column structure identical across
all test sets. The random columns are listed twice: in GB/s as on screen,
and as million accesses per second (`Macc/s`). `--nolog` disables writing
entirely.

Loaded Latency, R/W Ratio Sweep and Chain Sweep (`[8]`-`[10]`) don't write
CSV - standalone modes, console output only.

## Multi-Threading and Core Pinning

Bandwidth tests (sequential + random) run multi-threaded by default - the
buffer is split into disjoint chunks, each thread measures its own piece,
and the results are summed. **Every worker thread is pinned to a specific
logical core** for the duration of its measurement. Two reasons:

- The private L1/L2 measurements in the summary require one thread per
  *physical* core - without pinning, the scheduler could place two threads
  on SMT siblings of the same core and leave other cores idle, silently
  overbooking the cache those threads are supposed to measure.
- Fixed placement removes scheduler-dependent jitter between runs and
  makes Linux and Windows results directly comparable.

`-t 1` forces single-core behavior for comparison. `--nopin` disables
pinning, for environments where setting thread affinity isn't permitted
(e.g. certain containers). The latency curve always stays single-threaded,
since it deliberately measures unloaded access latency - Loaded Latency
measures it under concurrent background traffic instead.

## What Is Measured

- **Sequential bandwidth** (own read/write/copy kernels, not
  `memset`/`memcpy`): read, write, copy across 20 test sizes from 16 KiB
  to 2 GiB (including 48 KiB as a common L1 upper bound and 96 MiB as a
  typical large-L3 size). Copy is counted as `2 x size` (bytes read plus
  bytes written), matching STREAM and AIDA64. Each point is the median of
  several windows, which filters out cache warm-up and turbo-ramp outliers.
  On CPUs with AVX-512 the kernels run with 512-bit vectors, otherwise
  with AVX2 (chosen at startup, shown in the `Build` line) - with 256-bit
  loads a Zen 5 L1 delivers no more than its L2, so the L1 row would show
  the instruction width instead of the cache. `--avx2` starts with the AVX2
  kernels, menu entry `[13]` switches between both - e.g. for a comparison
  with CPUs without AVX-512.
- **Random bandwidth** (pointer chase, several independent chains per
  thread): each chain's next address *is* the value just loaded, so there
  is no address computation and no PRNG in the measured loop - the
  throughput is limited by the memory system itself. Chains are built with
  Sattolo's algorithm (a single cycle over all touched 64-byte blocks) and
  stored inline in the first 8 bytes of each block, so no extra memory is
  needed. Prefetching is impossible by construction, which is the point:
  it measures genuine memory-level parallelism instead of
  address-generation throughput.
  - **One kernel per level**: enough chains have to be in flight to
    saturate a level, and the kernel itself must not become the limit. L2
    runs with every chain cursor in a register (14 chains for read, 13 for
    write, 12 for copy), L3 and DRAM with 32 chains for read and write and
    12 chains in registers for copy. `make verify` checks on the generated
    code that the register kernels touch no stack memory in their hot
    loop.
  - **Counting**: 64 bytes per access - the cache line that actually
    moves - and 128 for copy (one line read, one written). Random figures
    are thereby directly comparable to the sequential columns.
  - **No L1 figures**: with addresses known in advance, L1 delivers random
    and consecutive accesses at the same rate, so it has no random
    bandwidth of its own. The L1 row and the sweep sizes at which a
    core's share still fits into its L1 show `-` in the random columns.
- **Latency curve** (pointer chasing): a randomly linked list is walked
  step by step across 27 sizes from 16 KiB to 2 GiB - reveals where L1
  ends, where L2/L3 begin, and where the jump into DRAM happens. Always
  single-threaded, pinned to the best-equipped core of the largest L3
  domain (largest L2, then L1, then lowest CPU number) - a P-core on
  hybrid CPUs, and the same core on Linux and Windows. The CPU number is
  shown in the title of the curve and in the CSV header.
- **Summary**: measured independently per cache level rather than taken
  from the sweep table, because the table's partitioning (total size split
  across all threads) cannot hold for the private L1 and L2. Each level
  uses the strategy that matches its sharing behaviour:
  - **L1, L2**: a private buffer per *physical* core (two SMT siblings
    sharing one L1/L2 would overbook it), aggregate is the sum - the model
    used by AIDA64 and Intel MLC.
  - **L3**: split proportionally across L3 domains on multi-CCD CPUs, each
    domain's share sized to its own cache, then across that domain's cores.
  - **DRAM**: a shared buffer at 16x the aggregate L3 size, so CPUs with
    different L3 sizes get a comparable measurement point. A smaller
    multiple is not enough for sequential bandwidth: the buffer is walked
    cyclically, and part of every lap would still be served from L3.
  - **DRAM NT**: the same DRAM point with non-temporal stores
    (`vmovntdq`), write and copy only. The rest of the table deliberately
    uses temporal stores - non-temporal stores bypass the cache, so an
    "L1" row measured with them would actually measure DRAM. But temporal
    stores cost roughly twice the DRAM bus traffic per byte
    (read-for-ownership plus write-back), so DRAM write structurally sits
    at about half of what a tool using non-temporal stores (like AIDA64)
    reports - this row gives that number too, for direct comparison.
  - **Latency column**: independent of the bandwidth buffers, measured by
    one thread on the latency core - L1 and L2 at 75 % of *that core's*
    caches, L3 at the fill of the largest L3, DRAM at 8x the aggregate L3
    (latency keeps rising with the buffer size, so this point stays where
    other tools measure). The latency buffer is allocated once at startup,
    before the bandwidth buffers, and its share of large pages is
    determined separately; the line below the table names the CPU, the
    four sizes and that page mode.

  Each level is measured at 75 % of its size rather than exactly at the
  boundary, where a substantial share of accesses would already miss into
  the level below. L3 drops to 50 % where one of its ways is larger than a
  2 MiB page (X3D: 6 MiB per way): the physical placement of the pages
  then decides how evenly the sets fill, and at 75 % single sets overflow
  differently with every start. L3 bandwidth is the mean over eight buffer
  placements held at the same time, since a single one still varies
  between starts. Colors follow the cache level of the test size
  everywhere (L1 green, L2 cyan, L3 yellow, DRAM orange). The system info
  block is repeated directly before the summary, so a screenshot of just
  the lower part still shows the full hardware context.
- **Loaded Latency** (menu `[8]`, `-s loadlat`): the pointer-chasing
  latency kernel from above, measured while background threads (all
  physical cores except the latency core) run sequential writes, then
  sequential reads - idle, unthrottled (100 %), and paced to 25/50/75 % of
  the unthrottled bandwidth, once for DRAM, once for the latency core's
  own L3 domain. Every level is the median of three starts of the load.
  On L3, chain and background buffer share the L3 budget half and half,
  so the load does not evict the chain. Each level shows its target and
  the bandwidth the background threads actually reach during the timed
  window. Steps by bandwidth, not by core count, because a few cores
  already saturate the path to memory. Methodology modeled on Intel MLC.
  Standalone mode, console output only.
- **R/W Ratio Sweep** (menu `[9]`, `-s rwmix`): sequential DRAM bandwidth
  at five fixed read/write ratios (100/0, 75/25, 50/50, 25/75, 0/100),
  interleaved per 64-byte cacheline so the measurement actually changes
  bus direction - surfaces read/write turnaround overhead that isolated
  Read or Write never shows. Bytes are counted once per touched byte (not
  `2 x size` like Copy). Standalone mode, console output only.
- **Chain Sweep** (menu `[10]`, `-s chains`): random read over the number
  of chains per thread (1, 2, 4, 8, 12, 16, 24, 32, 48, 64) at the
  summary's L2, L3 and DRAM points. One chain is the latency-bound case -
  each access waits for the previous one; a level is saturated where its
  column stops rising. This is the series the fixed chain counts of the
  random kernels were taken from, and it lets any machine show where its
  own plateau lies. Standalone mode, console output only.

## Measurement Stability

Bandwidth figures are only comparable between runs made under comparable
conditions, so the tool measures and reports the conditions themselves:

- Every measurement point is preceded by an untimed warm-up that runs
  until throughput stops improving (5-100 ms), bringing the cores to a
  steady clock, followed by a synchronisation of all worker threads. Each
  of the following windows runs for a fixed 10 ms of wall-clock time, and
  the median across 7-11 windows is reported. Short windows used to be the
  largest source of variance - a measurement lasting a few hundred
  microseconds sits entirely inside the cores' boost ramp.
- A thread that has finished its windows keeps running unmeasured until
  every thread of the same measurement point is done. Otherwise the last
  thread would measure under decaying rather than constant contention - in
  the extreme case alone, which on private levels could even shift which
  cache level was being measured.
- The **Governor** line (Linux) reports the frequency governor. Under
  `powersave`/`schedutil` the clock ramp-up latency co-determines the
  result; `performance` removes that variable. With power-profiles-daemon
  (e.g. KDE, GNOME) set the power profile to performance (tray or
  `powerprofilesctl set performance`) - it overrides a governor set by
  hand. Without it: `sudo cpupower frequency-set -g performance`
- On Windows, the process raises its own priority to `ABOVE_NORMAL` at
  startup to lower the chance of the scheduler preempting a measurement
  window - no admin rights needed, reverts automatically on exit.
- The **window spread** is the interquartile range (IQR) of the aggregate
  over all threads. The reported figure is a median over windows and a sum
  over threads, so the measure that grades it has to be robust against
  single windows and has to look at the sum. An individual thread swings
  by a factor of 5 near cache capacity, where threads keep trading cache
  residency, while the aggregate stays flat.
- The CSV header carries two rows: **Typical spread** (median over all
  measurement points) decides whether the run is trustworthy, **Worst
  spread** names the single most restless point (test type, operation,
  size). From 5 % typical spread upwards a warning is printed: something
  varied over time during that run - background load coming and going, a
  clock change, thermal throttling. No spread measure can see *steady*
  background load, though: it lowers the level without making the windows
  any less equal. The Governor line and the figures themselves are the
  check for that.

## System Requirements

- Linux: sysfs readable (`/sys/devices/system/cpu/...`, used for cache and
  topology detection, with a `sysconf()` fallback). Large pages need no
  special setup - `madvise(MADV_HUGEPAGE)` is requested automatically;
  whether the kernel grants it depends on the distribution's
  transparent-hugepage policy (see Known Limitations).
- Windows: Windows 10 or newer recommended (ANSI colors in the console) -
  older versions also work, possibly with raw escape codes instead of
  colors. Large pages require administrator rights plus the "Lock pages in
  memory" user right. The executable carries a manifest that requests
  elevation automatically (UAC prompt at every start). If the account
  lacks the right, RAMmler offers at startup to assign it - no local
  security policy needed, so this works on Windows Home too. The right
  takes effect after signing out and back in once; runs with `-y` never
  ask and change nothing. Without it, the tool falls back to ordinary
  4 KiB pages automatically (see Known Limitations).
- Enough free RAM for the desired buffer (default 2048 MiB, reducible via
  the size argument).

## Sample Output (Short Form)

```
RAMmler <version>  -  RAM Bandwidth & Latency Benchmark

  System
  ├─ CPU         AMD Ryzen 7 9800X3D
  ├─ RAM         96 GiB
  ├─ Kernel      Linux 6.9.1-arch1-1
  ├─ Cache       L1  48 KiB  |  L2   1 MiB  |  L3  96 MiB
  ├─ Threads     16 (auto-detected)
  ├─ Build       x86-64-v3 (AVX2), sequential kernels AVX-512
  ├─ Governor    performance
  ├─ Pages       2 MiB large pages (100% THP)
  └─ Max Alloc   2048 MiB

  ... (Actual Testsettings and menu as shown under Usage)

  Selection: 0

  Sequential Bandwidth  (full-stream, copy = read+write)
  ...

  System
  ... (identical to the block above, directly before the summary)

  Summary                                      bandwidth in GB/s, latency in ns
────────────────────────────────────────────────────────────────────────────────
                    ───── Sequential ─────    ─────── Random ───────
  Level       Size    Read   Write    Copy      Read   Write    Copy    Latency
────────────────────────────────────────────────────────────────────────────────
  L1        36 KiB  ...
  L2       768 KiB  ...
  L3        48 MiB  ...
  DRAM     1.5 GiB  ...
  DRAM NT  1.5 GiB  ...
────────────────────────────────────────────────────────────────────────────────
  · Bandwidth: copy = read+write; L1/L2 summed over 8 cores; caches filled
    to 75%, L3 to 50% (mean of 8 placements); DRAM = 16x total L3
  · Random: pointer chase, 64 B per access; DRAM NT: non-temporal stores
  · Latency on CPU 0, DRAM at 768 MiB, 2 MiB large pages (100% THP)

  Summary log   summary_logs/RAMmler_120826_1552.csv
  Complete log  complete_logs/RAMmler_120826_1552.csv
```

## Known Limitations

- Random bandwidth values in virtualized environments (VMs without real
  DRAM controller pass-through) are not representative of real hardware.
- The Windows build is produced via cross-compile; verification on real
  Windows hardware is done through test runs by users on that hardware.
- **The `Pages` line reports the share of large pages actually granted**
  (e.g. `2 MiB large pages (98% THP)`). THP is a ratio rather than a
  switch: where it covers only part of the buffer, the hardware prefetcher
  breaks at every remaining 4 KiB boundary, which noticeably depresses
  sequential figures at L2/L3 sizes. Anything below 90 % is classified as
  `4 KiB pages` with a mixed-mode note; compare runs only against runs
  with a comparable percentage.
- **Latency depends on the page mode of its own buffer**, which is
  reported separately from the `Pages` line (in the latency line below the
  summary and as `Latency buffer pages` in the CSV header). Without large
  pages, the figures above TLB reach include page walks; a warning is
  printed in that case, and such a run is only comparable to runs with
  the same page mode.
- **Windows latency figures depend on whether large pages were granted**
  (see the `Pages` line). Without the `SeLockMemoryPrivilege`, the tool
  falls back to 4 KiB pages, and the L2 TLB of current CPUs - typically
  4096 entries - then covers only about 16 MiB; every access beyond that
  additionally costs a page walk. With large pages, Windows and Linux
  latency curves should track closely; without them, only compare curves
  recorded under the same page mode (visible in the CSV header).
- `MEM_LARGE_PAGES` can fail even with the privilege granted if physical
  memory is too fragmented - more likely the longer the system has been
  running; only a restart helps then. The `Pages` line and the CSV
  `Pages` field always report the mode actually achieved, not the one
  requested, and name the reason for a fallback.
- CPU topology detection (physical cores, SMT siblings, L3 domains) can be
  incomplete on unusual configurations (e.g. more than 64 logical CPUs on
  Windows, where `GetLogicalProcessorInformation()` only sees the first
  processor group). The tool then treats every logical CPU as its own
  physical core with a single L3 domain; the `Topology` line in the system
  block reports this so it isn't mistaken for a measurement result.
- The chain counts of the random kernels are fixed values, chosen from
  chain-count series on three core types (Zen 5, Raptor Cove, Gracemont).
  Too few chains measure latency rather than bandwidth. On a different
  microarchitecture the plateau can lie elsewhere - Chain Sweep (`[10]`)
  shows where a given machine saturates, and is the first thing to run if
  random figures look lower than expected.

## Build

Only needed when building from source - for normal use, take the binaries
from the [releases](https://github.com/Jaffech/RAMmler/releases).

```bash
make                  # Linux release build "RAMmler" (dynamic)
make static           # fully static RAMmler_v<version>_linux - the file shipped with releases
                       #   (see below for systems with AVX-512 system libraries)
make windows          # cross-compile via MinGW -> RAMmler_v<version>.exe
make install          # user-local (no sudo): static binary -> ~/.local/bin/RAMmler,
                       #   .desktop launcher + icon -> ~/.local/share (application menu)
make uninstall        # remove those three files again
make native           # -march=native, maximum on your own machine only (see below)
make verify           # objdump check: no memset/memcpy fold-back, NT stores present,
                       #   random register kernels without stack access
make debug            # -O0 -g
```

`PREFIX` overrides the install location (`make install PREFIX=/usr/local`
with `sudo` for a system-wide install). For a manual install, copy the
binary to `~/.local/bin/RAMmler` and `assets/RAMmler.desktop` to
`~/.local/share/applications/` - file managers don't attach a terminal to
a double-clicked binary, which is why the `.desktop` file has
`Terminal=true`.

Two flags are behaviour-relevant and must be present in **every** build
target, or that target measures something different without it showing in
the output:

- **`-march=x86-64-v3`** - the base level of the whole binary; the
  sequential kernels are vectorised by the compiler, so it determines
  their access width (AVX2: 256 bit). Deliberately **not** `v4`/AVX-512:
  Intel's 12th to 14th generation has it disabled, and a v4 binary would
  not start there. The 512-bit variants of the sequential kernels are
  compiled per function and only chosen at runtime on CPUs with AVX-512.
- **`-fno-tree-loop-distribute-patterns`** - without it, `-O3` may fold
  the write/copy kernels back into `memset()`/`memcpy()` calls, so the
  libc would be measured instead of memory. `make verify` checks this.

`make native` figures are only comparable with identically built binaries;
the level actually used is shown in the system block (`Build x86-64-v3
(AVX2)`). Don't use `-march=native` for the cross-compile - it would bake
in the build machine's capabilities and risk an illegal-instruction crash
on a different CPU.

A static binary contains the build machine's C library. Where that library
is itself built for a higher ISA level than RAMmler - CachyOS with the
`v4`/`znver4` repositories ships it with AVX-512 - the result would not
start on a CPU without AVX-512, whatever flags RAMmler is compiled with.
On such a system, run `bash misc/static_libs.sh` once (and again after a
glibc or gcc update): it fetches the x86-64-v3 builds of the installed
glibc and gcc versions, verifies checksum and signature, and unpacks the
static libraries into `toolchain/x86-64-v3/`. Nothing is installed on the
system. `make static` links against that folder when it exists, and in
every case aborts if the finished binary contains AVX-512 outside of
variants that are selected at runtime. On distributions with generic
packages the script is not needed.

## Command-Line Options

Optional - everything below can also be set in the menu. The options are
mainly useful for scripted runs (use `RAMmler_v<version>.exe` instead of `./RAMmler`
on Windows); they combine freely, e.g. `-fast 1024`.

```bash
./RAMmler                   # interactive menu
./RAMmler 1024              # max. 1 GiB buffer (e.g. when free RAM is limited)
./RAMmler -fast             # faster run, 0.5s instead of 1.5s per test
./RAMmler -y                # skip the menu, start immediately (for scripts)
./RAMmler -s rnd            # pre-select a test set (bench/seq/rnd/lat/dram/sum/sum5/loadlat/rwmix/chains), menu still shows
./RAMmler -y -s rnd         # fully automated Random Test run, no interaction
./RAMmler -s dram           # DRAM range only: last L3 point + all DRAM sizes
./RAMmler -s bench          # Benchmark: RAMmler Score from summary x3 + loaded latency
./RAMmler -s sum            # summary block only, no sweep table or latency curve
./RAMmler -s sum5           # summary block, repeated 5x back-to-back
./RAMmler -s loadlat        # pointer-chasing latency under background memory load (DRAM + L3)
./RAMmler -s rwmix          # sequential DRAM bandwidth at fixed read/write ratios
./RAMmler -s chains         # random read over the chain count (L2, L3, DRAM)
./RAMmler -t 1              # single-threaded (comparison/reference)
./RAMmler -t 8              # fixed thread count instead of auto-detection
./RAMmler --nolog           # do not write CSV log files
./RAMmler --nopin           # do not pin worker threads to cores
./RAMmler --avx2            # start with AVX2 sequential kernels even on CPUs with AVX-512
```

`-y`/`--yes` skips the menu entirely and starts with the test set given
via `-s`/`--set` (default `bench`); the program exits after that single run
instead of returning to the menu. For less jitter on a single-threaded run
you can additionally fix the core (normally unnecessary, since every
worker is pinned by default):
```bash
sudo taskset -c 0 ./RAMmler -t 1
```

## Support

RAMmler is free and open source. If you find it useful, you can support
its development on [Ko-fi](https://ko-fi.com/jaffech). This is entirely
voluntary; all features are available either way.

## License

RAMmler is released under the Apache License 2.0. The full text is in
[`LICENSE`](LICENSE); the copyright and attribution notice is in
[`NOTICE`](NOTICE). The source tree bundles no third-party code.

---

*Developed with the support of Claude (Anthropic).*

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
hardcoded) - so the tool delivers meaningful measurement points on
different hardware, whether that's e.g. 32 KiB or 48 KiB L1 cache, 8 or
24 cores, or a heterogeneous multi-CCD design.

> **Status: 0.8.1, pre-1.0.** The project follows semantic versioning
> with a leading zero - it is not yet functionally complete, and a minor
> version bump can still change measurement semantics (see `CHANGELOG`
> for what changed and why). Figures are **not** comparable across a
> minor version boundary unless the changelog entry says otherwise.

## Build

### Linux
```bash
make                  # gcc -O3 -march=x86-64-v3 -fno-tree-loop-distribute-patterns \
                       #     -Wall -Wextra -o RAMmler RAMmler.c -lm -lpthread
make static           # single fully static binary RAMmler_<version>_linux-x86_64,
                       #   no runtime dependency - the counterpart to the shipped .exe
make install          # user-local (no sudo): static binary -> ~/.local/bin/RAMmler,
                       #   .desktop launcher + icon -> ~/.local/share; adds RAMmler to
                       #   the application menu, double-click opens it in a terminal
make uninstall        # remove those three files again
make native           # optional: -march=native, see note below
make verify            # objdump check: no memset/memcpy fold-back, NT stores present
```

`PREFIX` overrides the install location (`make install PREFIX=/usr/local`
with `sudo` for a system-wide install).

### Windows (cross-compiled via MinGW)
```bash
make windows          # windres assets/RAMmler.rc -O coff -o RAMmler_res.o
                       # x86_64-w64-mingw32-gcc -O3 -march=x86-64-v3 \
                       #     -fno-tree-loop-distribute-patterns -Wall -Wextra -static \
                       #     -o RAMmler.exe RAMmler.c RAMmler_res.o -lm -lpthread -ladvapi32
```

Two flags are behaviour-relevant and must be present in **every** build
target, or that target measures something different without it showing
in the output:

- **`-march=x86-64-v3`** - fixed since v6.0 for both platforms. The
  sequential kernels are vectorised by the compiler, so the level
  directly determines the access width (SSE2 128 bit, AVX2 256 bit,
  AVX-512 512 bit) and therefore the measured cache bandwidths. Up to
  v5.3 Linux built with `-march=native` while Windows, lacking `-march`,
  used the x86-64 baseline - a factor of 4 from compiler flags alone.
  `x86-64-v3` (AVX2/FMA/BMI) runs from Haswell and Excavator onwards.
  Deliberately **not** `v4`/AVX-512: Intel's 12th to 14th generation has
  it disabled, so a Zen 5 against Raptor Lake comparison would measure
  instruction width rather than memory.
- **`-fno-tree-loop-distribute-patterns`** - since 0.7.0. Without it,
  `-O3` may fold the write/copy kernels back into `memset()`/`memcpy()`
  calls, silently reintroducing the exact problem v6.0 fixed (measuring
  the libc instead of memory). `make verify` checks via `objdump` that
  no such call remains in the kernel functions and that the DRAM-NT row
  actually emits `vmovntdq`.

`make native` builds with `-march=native` for anyone who wants to see
the maximum on their own machine - those figures are then only
comparable with identically built binaries. The level actually used is
shown in the system block of the output (`Build x86-64-v3 (AVX2)`). For
the cross-compile the usual caveat applies: `-march=native` would bake
in the build machine's capabilities rather than the target's and risk
an illegal-instruction crash on a different CPU.

The `.exe` automatically gets the RAMmler logo as its program icon
(taskbar, Explorer, Alt-Tab) - two extra files in the `assets` subfolder
take care of that: `RAMmler.ico` (multi-resolution icon, 16/32/48/256 px)
and `RAMmler.rc` (Windows resource file, just points to the `.ico`;
`windres` resolves that reference relative to the `.rc` file itself, so
the subfolder name is freely choosable). Building the `.exe` by hand
without the Makefile automation:
```bash
x86_64-w64-mingw32-windres assets/RAMmler.rc -O coff -o RAMmler_res.o
x86_64-w64-mingw32-gcc -O3 -march=x86-64-v3 -fno-tree-loop-distribute-patterns \
    -Wall -Wextra -static -o RAMmler.exe RAMmler.c RAMmler_res.o -lm -lpthread -ladvapi32
```

On Linux there is no single-file console launcher the way Explorer opens
a window for a `.exe`: file managers run an executable without attaching
a terminal, so a bare binary (or an AppImage) double-clicked just shows
nothing. The two pieces that come closest:

- **`make static`** produces `RAMmler_<version>_linux-x86_64`, a fully
  static single file with no library dependency - download, `chmod +x`,
  run it from a terminal. This is the direct counterpart to the shipped
  `.exe` and the file attached to each release. `assets/RAMmler_logo.png`
  (512 px) doubles as the Linux icon.
- **`make install`** fills in `assets/RAMmler.desktop` (`Terminal=true`)
  with an absolute path and drops it, the binary and the icon under
  `~/.local` - after that RAMmler is in the application menu and a
  double-click / menu launch opens it in a terminal. `make uninstall`
  reverts it. The `.desktop` file expects the binary as `RAMmler` in
  `PATH`; hand-installing is a matter of copying it to `~/.local/bin`
  and the `.desktop` to `~/.local/share/applications/`.

Further targets:
```bash
make debug            # -O0 -g debug build
make clean            # cleanup (RAMmler, RAMmler_<version>_linux-x86_64,
                       #          RAMmler_<version>.exe, RAMmler_res.o)
```

## Usage

```bash
./RAMmler                   # interactive menu
./RAMmler 1024              # max. 1 GiB buffer (e.g. when free RAM is limited)
./RAMmler -fast             # faster run, 0.5s instead of 1.5s per test
./RAMmler -fast 1024        # both combined
./RAMmler -y                # skip the menu, start immediately (for scripts)
./RAMmler -s rnd            # pre-select a test set (all/seq/rnd/lat/dram/sum/sum5/loadlat/rwmix), menu still shows
./RAMmler -y -s rnd         # fully automated random-only run, no interaction
./RAMmler -s dram           # DRAM range only: last L3 point + all DRAM sizes
./RAMmler -s sum            # summary block only, no sweep table or latency curve
./RAMmler -s sum5           # summary block, repeated 5x back-to-back
./RAMmler -s loadlat        # pointer-chasing latency under background memory load (DRAM + L3)
./RAMmler -s rwmix          # sequential DRAM bandwidth at fixed read/write ratios
./RAMmler -t 1              # single-threaded (comparison/reference)
./RAMmler -t 8              # fixed thread count instead of auto-detection
./RAMmler --nolog           # do not write CSV log files
./RAMmler --nopin           # do not pin worker threads to cores
```

On Windows, use `RAMmler.exe` instead of `./RAMmler` accordingly - can
also be started via double-click. On Linux, `make install` puts RAMmler
in the application menu; launching it there opens it in a terminal (see
Build).

After printing the system info, a number-driven menu appears (modeled on
the sibling project RAMpage's own menu in the same style), letting you
pick the test scope:

```
  Actual Testsettings
  +- Test Set    All Tests
  +- Time/Test   1.5s
  `- Sections    Sequential + Random + Latency

  Test Sets
  --------------------------------------------------------------------------
  [1] All Tests         Sequential + Random bandwidth + latency curve
  [2] Sequential Only   Sequential read/write/copy bandwidth
  [3] Random Only       Random read/write/copy bandwidth
  [4] Latency Only      Pointer-chasing latency curve
  [5] DRAM Only         Sequential + Random + latency, DRAM range only
  [6] Summary Only      Summary block only (no sweep table, no latency curve)
  [7] Summary x5        Summary block, repeated 5x back-to-back
  [8] Loaded Latency    Latency under background memory load (DRAM + L3)
  [9] R/W Ratio Sweep   Sequential bandwidth at fixed read/write ratios (DRAM)

  Tools
  --------------------------------------------------------------------------
  [10] Thread Count        Change worker thread count for this run

  Control
  --------------------------------------------------------------------------
  [0] Start Test

  Selection:
```

`[1]`-`[9]` switch the test set (the current selection is highlighted in
green and mirrored in the `Actual Testsettings` block above), `[10]` lets
you change the thread count interactively, `[0]` starts the selected
run. There is no dedicated exit option - closing the window or terminal
does the same job. All command-line flags are documented above under
Usage - the program itself no longer has a dedicated flags screen; that
saved a second, code-side copy of the same text. For automated/scripted
runs, `-y`/`--yes` skips the menu entirely and starts directly with the
test set pre-selected via `-s`/`--set` (or `all` by default). On
Windows, the console window additionally stays open after the program
ends ("Press any key to exit...") - otherwise it would close immediately
again on a double-click start, before the result could be read.

**Summary x5** repeats the summary measurement 5 times back-to-back in
the same process, each with its own progress counter, summary block and
CSV file (same-minute collisions get a `_2`, `_3`, ... suffix
automatically) - useful for seeing at a glance how much a single run
still varies on a machine that looks idle.

**DRAM Only** restricts both the sweep table and the latency curve to
the last size still classified as L1/L2/L3 (as a reference point) plus
every size above it, and the summary shows only the DRAM and DRAM NT
rows - L1/L2/L3 are skipped there entirely. **Summary Only** skips the
sweep table and latency curve altogether; only the summary block is
measured, covering all levels the buffer and test set allow.

In **Latency Only** mode, no bandwidth buffer is allocated (the mode
doesn't need one) - this makes it usable even on systems with limited
free RAM, where the regular double buffer (default: 2x 2 GiB) would
otherwise fail.

For more meaningful values (less jitter from scheduler/turbo boost):
```bash
sudo taskset -c 0 ./RAMmler -t 1  # pin to a fixed core (Linux, root)
```
This is normally unnecessary - every worker is pinned to a specific core
by default since 0.7.0 (see below); the flag above is only relevant for
`-t 1` on a system where you additionally want to fix *which* core is
used, or with `--nopin`.

## CSV Logging

After every completed run, results are written as CSV: the summary to
`summary_logs/`, the full measurement series (sweep table, latency
curve, summary) to `complete_logs/`. File name
`RAMmler_DDMMYY_HHMM.csv`; two runs within the same minute get `_2`,
`_3`, ... appended instead of overwriting the earlier file.

Separator `;` with a decimal comma - the combination Excel and
LibreOffice read as numbers without an import dialog under a German
locale. Both files carry the same header block (CPU, cache sizes,
physical core count, page mode, pinning status, ISA level, test set,
time per test) so the summary alone stays interpretable without the
full file. Values that were not measured appear as an empty cell rather
than `n/a` or `0`, keeping the column structure identical across all
test sets. `--nolog` disables writing the files entirely.

Loaded Latency and R/W Ratio Sweep (`[8]`/`[9]`) don't write CSV yet -
both are new, still-uncalibrated modes, console output only for now.

## Multi-Threading and Core Pinning

Bandwidth tests (sequential + random) run multi-threaded by default -
the buffer is split into disjoint chunks, each thread measures its own
piece, and the results are summed. Since 0.7.0, **every worker thread is
pinned to a specific logical core** for the duration of its measurement
(previously only the latency thread was pinned). Two reasons:

- The private L1/L2 measurements in the summary (see below) require one
  thread per *physical* core - without pinning, the scheduler could
  place two threads on the same core pair's SMT siblings and leave other
  cores idle, silently overbooking the cache those threads are supposed
  to measure.
- Fixed placement removes scheduler-dependent jitter from run to run and
  makes Linux and Windows results directly comparable, since both now
  place threads the same way instead of leaving it to their respective
  schedulers.

`-t 1` forces single-core behavior for comparison. `--nopin` disables
core pinning entirely, for environments where setting thread affinity
isn't permitted (e.g. certain containerized setups) or isn't desired.
The latency curve always stays single-threaded, since it deliberately
measures unloaded access latency - see the Loaded Latency mode above for
latency measured under concurrent background traffic instead.

## What Is Measured

- **Sequential bandwidth** (own read/write/copy kernels, not
  `memset`/`memcpy` - see the build section above): read, write, copy
  across 20 test sizes from 16 KiB to 2 GiB (including 48 KiB as a
  common L1 upper bound and 96 MiB as a typical large-L3 size). Copy is
  counted as `2 x size` (bytes read plus bytes written), matching STREAM
  and AIDA64 - not the raw transferred size. The result is the median of
  several individual runs (9 for ≤4 MiB, 5 for ≤256 MiB, 3 above that),
  to filter out cache warm-up effects and turbo-boost-ramp outliers.
- **Random bandwidth** (pointer chase, 16 independent chains per
  thread): each chain's next address *is* the value just loaded, so
  there is no address computation and no PRNG in the measured loop -
  what limits the throughput is the memory system itself, not the
  arithmetic building the addresses. Chains are constructed with
  Sattolo's algorithm (guaranteeing a single cycle over all touched
  64-byte blocks, so every block is visited exactly once per lap) and
  stored inline in the first 8 bytes of each block - no extra memory is
  needed. Prefetching the next address is impossible by construction,
  which is the point: it measures genuine, unhidden memory-level
  parallelism instead of address-generation throughput.
- **Latency curve** (pointer chasing): a randomly linked list is walked
  step by step, across 27 sizes from 16 KiB to 2 GiB - reveals where L1
  ends, where L2/L3 begin, and where the jump into the DRAM range
  happens. Always single-threaded, pinned to a core of the largest L3
  domain.
- **Summary**: measured independently per cache level rather than taken
  from the sweep table, because the sweep table's partitioning model
  (total size split across all threads) cannot hold for L1 and L2 -
  both caches are private per core, so what gets measured there is
  size/threads, not size. Each level uses the strategy that matches its
  actual sharing behaviour:
  - **L1, L2**: a private buffer per *physical core* (not per logical
    thread - two SMT siblings sharing one L1/L2 would silently overbook
    it), aggregate is the sum. This is the model used by AIDA64 and
    Intel MLC.
  - **L3**: split proportionally across L3 domains on multi-CCD CPUs,
    each domain's share sized to its own cache, then split across that
    domain's cores.
  - **DRAM**: a shared buffer at 8x the aggregate L3 size (the sum
    across all domains), so CPUs with different L3 sizes get a fairly
    comparable measurement point.
  - **DRAM NT**: the same DRAM point measured with non-temporal stores
    (`vmovntdq`), write and copy only. The rest of the table
    deliberately uses temporal stores throughout - non-temporal stores
    bypass the cache, so an "L1"-labelled row measured with them would
    actually be measuring DRAM. But temporal stores cost roughly twice
    the DRAM bus traffic per byte (read-for-ownership plus write-back),
    so DRAM write structurally sits at about half of what a tool using
    non-temporal stores (like AIDA64) reports - this row gives that
    number too, for direct comparison.

  All measurement points below the 100 %-capacity limit: each level is
  measured at 75 % of its size rather than exactly at the boundary,
  where a substantial share of accesses would already miss into the
  level below and skew both bandwidth and latency.

  Coloring everywhere (bandwidth tables, latency curve, summary)
  consistently follows the actual cache level of the test size (L1 green,
  L2 cyan, L3 yellow, DRAM orange). The system info block is additionally
  repeated directly before the summary, so a screenshot of just the lower
  part still shows the full hardware context.
- **Loaded Latency** (menu `[8]`, `-s loadlat`): the same pointer-chasing
  latency kernel as the curve above, but measured while background
  threads (all physical cores except the one the latency measurement is
  pinned to) run sequential writes, swept across 0/25/50/75/100% of the
  available cores - once for DRAM, once for the latency core's own L3
  domain. Methodology modeled on Intel MLC's loaded latency. Standalone
  mode, no sweep table/summary, console output only (no CSV yet).
- **R/W Ratio Sweep** (menu `[9]`, `-s rwmix`): sequential DRAM
  bandwidth at five fixed read/write ratios (100/0, 75/25, 50/50, 25/75,
  0/100), interleaved per 64-byte cacheline so the measurement actually
  changes bus direction instead of being served by store-to-load
  forwarding - surfaces read/write turnaround overhead that isolated
  Read or Write never shows. Bytes are counted once per touched byte
  (not `2 x size` like Copy, since each byte is either read or written,
  never both). Standalone mode, console output only (no CSV yet).

## Measurement Stability

Bandwidth figures are only comparable between runs made under comparable
conditions, so the tool measures and reports the conditions themselves:

- Every measurement point is preceded by an untimed warm-up that runs
  until throughput stops improving (5-100 ms), bringing the cores to a
  steady clock, followed by a synchronisation of all worker threads. Each of the following windows then runs for a
  fixed 10 ms of wall-clock time, and the median across 7-11 windows is
  reported. Short windows were the single largest source of variance up
  to 0.7.1 - a measurement lasting a few hundred microseconds sits
  entirely inside the cores' boost ramp after any idle period.
- Since 0.7.3, a thread that has finished its windows keeps running
  unmeasured until every thread of that same measurement point is done.
  Without this, threads used to finish individually up to 0.7.2, and
  whoever finished last measured its final windows under decaying rather
  than constant contention - in the extreme case alone, which on private
  levels could even shift which cache level was being measured.
- The **Governor** line (Linux) reports the frequency governor. Under
  `powersave`/`schedutil` the clock ramp-up latency co-determines the
  result; `performance` removes that variable:
  `sudo cpupower frequency-set -g performance`
- On Windows (since 0.7.6), the process raises its own priority to
  `ABOVE_NORMAL` at startup to lower the chance of the scheduler
  preempting a measurement window - no admin rights needed, no
  persistent system change, reverts automatically on exit.
- The **window spread** is tracked as the interquartile range (IQR) of
  the aggregate over all threads (since 0.7.5; since 0.7.3 as IQR rather
  than the full range). Both are deliberate: the reported figure is a
  median over windows and a sum over threads, so the measure that grades
  it has to be robust against single windows and has to look at the sum.
  An individual thread swings by a factor of 5 at points near cache
  capacity, where threads keep trading cache residency, while the
  aggregate stays flat - rating single threads therefore reported
  several hundred percent on a perfectly idle machine.
- The CSV header carries two rows: **Typical spread** (median over all
  measurement points) decides whether the run is trustworthy, **Worst
  spread** names the single most restless point (test type, operation,
  size). From 5 % typical spread upwards a warning is printed: something
  varied over time during that run - background load coming and going, a
  clock change, thermal throttling. Note what no spread measure can see:
  *steady* background load lowers the level without making the windows
  any less equal. The Governor line and the figures themselves are the
  check for that.

## System Requirements

- Linux: sysfs readable (`/sys/devices/system/cpu/...`, used for cache
  and topology detection, with a `sysconf()` fallback), pthread
  (`-lpthread`, present on any common distribution). Large pages need no
  special setup - `madvise(MADV_HUGEPAGE)` is requested automatically;
  whether the kernel grants it depends on the distribution's
  transparent-hugepage policy (see Known Limitations).
- Windows: Windows 10 or newer recommended (for ANSI color output in the
  console via `ENABLE_VIRTUAL_TERMINAL_PROCESSING`) - also runs on older
  versions, then possibly without colors/with raw escape codes. Large
  pages require administrator rights plus the "Lock pages in memory"
  policy granted to the user; since 0.8.1 the executable carries a
  manifest that requests elevation automatically (Windows shows the UAC
  prompt at every start, no more manual "Run as administrator"), but the
  "Lock pages in memory" policy still has to be granted once via local
  security policy. Without it, the tool falls back to ordinary 4 KiB
  pages automatically (see Known Limitations).
- Enough free RAM for the desired buffer (default 2048 MiB, reducible
  via the size argument).

## Sample Output (Short Form)

```
RAMmler 0.7.4  -  RAM Bandwidth & Latency Benchmark

  System
  +- CPU         AMD Ryzen 9 9800X3D
  +- RAM         96 GiB
  +- Kernel      Linux 6.9.1-arch1-1
  +- Cache       L1  48 KiB  |  L2   1 MiB  |  L3  96 MiB
  +- Threads     16 (auto-detected)
  +- Build       x86-64-v3 (AVX2)
  +- Governor    performance
  +- Pages       2 MiB large pages (100% THP)
  `- Max Alloc   2048 MiB

  Actual Testsettings
  +- Test Set    All Tests
  +- Time/Test   1.5s
  `- Sections    Sequential + Random + Latency

  Test Sets
  --------------------------------------------------------------------------
  [1] All Tests         Sequential + Random bandwidth + latency curve
  [2] Sequential Only   Sequential read/write/copy bandwidth
  [3] Random Only       Random read/write/copy bandwidth
  [4] Latency Only      Pointer-chasing latency curve
  [5] DRAM Only         Sequential + Random + latency, DRAM range only
  [6] Summary Only      Summary block only (no sweep table, no latency curve)
  [7] Summary x5        Summary block, repeated 5x back-to-back

  Tools
  --------------------------------------------------------------------------
  [9] Thread Count         Change worker thread count for this run

  Control
  --------------------------------------------------------------------------
  [0] Start Test

  Selection: 0

  Sequential Bandwidth  (full-stream, copy = read+write)
  ...

  System
  ... (identical to the block above, directly before the summary)

  Summary  (L1/L2: private buffer per core, L3/DRAM: shared, 75% of cache size)
  L1        48 KiB   ...
  L2         1 MiB   ...
  L3        96 MiB   ...
  DRAM     768 MiB   ...
  DRAM NT  768 MiB   ...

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
  switch: where it covers only part of the buffer, the hardware
  prefetcher breaks at every remaining 4 KiB boundary, which noticeably
  depresses sequential figures at L2/L3 sizes while leaving random and
  latency untouched. Anything below 90 % is classified as `4 KiB pages`
  with a mixed-mode note; compare runs only against runs with a
  comparable percentage.
- **Windows latency figures depend on whether large pages were granted**
  (see the `Pages` line in the system block). Without the
  `SeLockMemoryPrivilege` (administrator rights - requested automatically
  via UAC since 0.8.1 - plus the "Lock pages in memory" local policy),
  the tool falls back to ordinary 4 KiB pages,
  and the L2 TLB of current CPUs - typically 4096 entries - then covers
  only about 16 MiB; every access beyond that additionally costs a page
  walk. With large pages granted, Windows and Linux latency curves
  should track closely; without them, only compare curves recorded under
  the same page mode (visible in the CSV header of both runs).
- `MEM_LARGE_PAGES` can fail even with the privilege granted if physical
  memory is too fragmented - this becomes more likely the longer the
  system has been running. The `Pages` line and the CSV `Pages` field
  always report the mode actually achieved, not the mode requested.
- CPU topology detection (physical cores, SMT siblings, L3 domains) can
  be incomplete on unusual configurations (e.g. more than 64 logical
  CPUs on Windows, where `GetLogicalProcessorInformation()` only sees
  the first processor group). When detection is incomplete, the tool
  falls back to treating every logical CPU as its own physical core with
  a single L3 domain - the `Topology` line in the system block reports
  this so it isn't mistaken for a measurement result.
- 16 chains per thread for the random pointer chase is a fixed starting
  value, not calibrated per platform. Too few chains would measure
  latency rather than bandwidth; too many would exceed the per-core
  miss-buffer count and stop improving throughput. If DRAM random
  figures look lower than expected on a given CPU, this is the first
  parameter to revisit.

## License

RAMmler is released under the Apache License 2.0. The full text is in
[`LICENSE`](LICENSE); the copyright and attribution notice is in
[`NOTICE`](NOTICE). The source tree bundles no third-party code.

---

*Developed with the support of Claude (Anthropic).*

<p align="center">
  <img src="assets/RAMmler_logo.png" alt="RAMmler Logo" width="500">
</p>


# RAMmler

RAM bandwidth and latency benchmark for Linux and Windows, in the style of
AIDA64: sequential and random bandwidth (read/write/copy) from 16 KiB to
2 GiB, a latency curve via pointer chasing, and a summary per cache level
(L1/L2/L3/DRAM). Bandwidth tests run multi-threaded, pinned to physical
cores. Cache sizes and CPU topology are detected at runtime, so the
measurement points fit any CPU - 32 or 48 KiB L1, 8 or 24 cores, one or
several CCDs. The **Benchmark** condenses everything into one figure, the
**RAMmler Score**.

This README covers what a run needs. Everything else (score in detail,
CSV format, measurement method, known limitations, build) is in
**[misc/Details.md](misc/Details.md)**.

> **Status: pre-1.0.** A minor version bump can still change measurement
> semantics (the changelog says what changed and why). Figures are
> **not** comparable across a minor version boundary unless the changelog
> entry says otherwise.

## Usage

Download the binary for your platform from the
[releases](https://github.com/Jaffech/RAMmler/releases) - one file each,
nothing to install:

```
RAMmler_v<version>.exe      (Windows: double-click)
RAMmler_v<version>_linux    (Linux: chmod +x, then run it in a terminal,
                             e.g. right-click -> "Open in Console")
```

The Linux binary is fully static and has no dependencies. Everything is
set in the program's menu:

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

`[1]`-`[10]` pick the test set, `[11]` changes the thread count, `[12]`
shows the score list, `[13]` switches the sequential kernels between
AVX-512 and AVX2 (only shown on CPUs with AVX-512), `[0]` starts the run.
The result stays on screen until you press Enter, then the menu returns
with the same settings (screen and scrollback are cleared - the CSV logs
keep the result). To quit, close the window or press Ctrl+C.

## Test Sets

- **Benchmark** `[1]`: the RAMmler Score in about two minutes (see below).
- **Sequential, Random, Latency Test** `[2]`-`[4]`: one kind of
  measurement over the whole size range, plus the summary per cache
  level. Latency Test allocates no bandwidth buffer, so it also runs with
  little free RAM.
- **DRAM Test** `[5]`: sweep table and latency curve from the last cache
  size upwards; the summary shows only DRAM and DRAM NT.
- **Summary Test** `[6]`: the summary alone, without sweep table and
  latency curve. **Summary x5** `[7]` repeats it five times and adds the
  mean - shows how much a single run still varies.
- **Loaded Latency** `[8]`: DRAM and L3 latency while the other cores
  write, then read, at 25/50/75/100 % of their bandwidth.
- **R/W Ratio Sweep** `[9]`: DRAM bandwidth with reads and writes mixed
  per cacheline.
- **Chain Sweep** `[10]`: random read over the number of chains - shows
  where a level saturates; the first thing to run if random figures look
  low.

`[8]`-`[10]` are console-only and write no CSV. What every figure means
and how it is measured:
[What is measured](misc/Details.md#what-is-measured).

## Benchmark and RAMmler Score

The Benchmark measures the summary three times and takes the median of
every figure, then the DRAM bandwidth at mixed read/write ratios and the
DRAM latency under write and read load. The score is a weighted
geometric mean against a reference system (10000 points): 75 % DRAM,
25 % caches, shown as total, DRAM and cache score.

Below the score your own system stands in a block of its own, together
with your last three Benchmarks on the same CPU and the change to the
newest of them. `S` + Enter after the run, or `[12] Score List` at any
time, shows the list of known systems. One CSV file
(`summary_logs/RAMmler_DDMMYY_HHMM_bench.csv`) holds all runs and every
score component.

A score is **official** only with the default settings - a manual thread
count, `--nopin`, `--avx2`/Kernel Width, `-fast`, a smaller size limit or
a run without large pages mark it `unofficial`. Scores are only
comparable within the same score version (named below the score).
Weights and their reasons:
[Benchmark and RAMmler Score](misc/Details.md#benchmark-and-rammler-score).

## Comparable Results

- **Idle system**: steady background load lowers the figures without
  triggering the spread warning.
- **Performance power profile** (Linux): the `Governor` line should read
  `performance`. With power-profiles-daemon (e.g. KDE, GNOME) set the
  power profile to performance (tray or
  `powerprofilesctl set performance`) - it overrides a governor set by
  hand. Without it: `sudo cpupower frequency-set -g performance`
- **Large pages**: the `Pages` line shows the share actually granted.
  Linux requests them automatically. On Windows the `.exe` asks for
  administrator rights at every start; if the account lacks the "Lock
  pages in memory" right, RAMmler offers to assign it (also on Windows
  Home), effective after signing out and back in once. Without large
  pages only compare runs with the same page mode.
- **Spread warning** (from 5 % typical spread): something changed during
  the run - background load, a clock change, throttling. Repeat it.

## Results and Logs

After every run the summary is written as CSV to `summary_logs/`, the
full series (sweep table, latency curve, summary) to `complete_logs/` -
`;` with a decimal comma, which Excel and LibreOffice read as numbers
under a German locale. Both carry a header with CPU, caches, page mode
and test settings. `--nolog` disables them. Format:
[CSV logging](misc/Details.md#csv-logging).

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
instead of returning to the menu.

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

/*
 * RAMmler 0.10.9 - RAM Bandwidth & Latency Benchmark
 * Sequential + Random x Read / Write / Copy across all test sizes
 *
 * Copyright 2026 Jaffech
 * SPDX-License-Identifier: Apache-2.0
 * Full license text: LICENSE. Copyright/attribution notice: NOTICE.
 *
 * Both build flags affect measured behavior and must be set,
 * otherwise the binary measures something else entirely (see Makefile):
 *   -march=x86-64-v3                    access width of the kernels
 *   -fno-tree-loop-distribute-patterns  prevents the store/copy loops
 *                                       from being folded back into
 *                                       memset()/memcpy()
 *
 * Linux:   gcc -O3 -march=x86-64-v3 -fno-tree-loop-distribute-patterns \
 *              -o RAMmler RAMmler.c -lm -lpthread
 * Windows: x86_64-w64-mingw32-gcc -O3 -march=x86-64-v3 \
 *              -fno-tree-loop-distribute-patterns -static \
 *              -o RAMmler.exe RAMmler.c -lm -lpthread -ladvapi32
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stddef.h>
#include <time.h>
#include <math.h>
#include <errno.h>
#include <sys/stat.h>   /* mkdir()/_mkdir() for the CSV log directories */
#include <immintrin.h>
#include <pthread.h>

#ifdef _WIN32
  #define WIN32_LEAN_AND_MEAN
  #include <windows.h>
  #include <malloc.h>   /* alloca() lives here under MinGW instead of in alloca.h */
  #include <direct.h>   /* _mkdir() - MinGW has no mkdir(path, mode) */
  #include <ntsecapi.h> /* LSA: assign "Lock pages in memory" (win_lock_pages_setup()) */
#else
  #include <unistd.h>
  #include <sys/utsname.h>
  #include <dirent.h>
  #include <sched.h>    /* cpu_set_t / sched_setaffinity for pinning */
  #include <sys/mman.h> /* madvise(MADV_HUGEPAGE) */
#endif

/* ─── Configuration ──────────────────────────────────────────────── */
/* Single source of the version number - the header, CSV header, and
 * the summary's system line all pull from here. Previously duplicated
 * as a literal in three places (header, CSV); a version bump that
 * misses one spot would otherwise only surface later, when comparing
 * two runs, not at build time. */
#define RAMMLER_VERSION "0.10.9"
#define BENCH_SEC_DEFAULT  1.5
static double BENCH_SEC = 1.5;
#define KB              (1024ULL)
#define MB              (1024ULL * 1024ULL)
#define GB              (1024ULL * 1024ULL * 1024ULL)

/* ─── CSV logging (since v6.1) ───────────────────────────────────────
 * Two directories relative to the working directory: the summary kept
 * separate from the full measurement series, so a quick comparison of
 * several runs/machines doesn't have to be picked out of a 50-line
 * file every time.
 * Separator ';' with a decimal COMMA - that's the combination
 * Excel/LibreOffice under a German locale reads directly as numbers
 * without an import dialog. With a decimal point, the same columns
 * would arrive there as text and could neither be sorted nor charted. */
#define LOG_DIR_SUMMARY   "summary_logs"
#define LOG_DIR_COMPLETE  "complete_logs"

/* ─── Fill level of the per-level measurement points (since 0.7.0) ────
 *
 * Up to v6.1, the summary measured at EXACTLY the cache size - i.e. at
 * the capacity limit, where a significant share of accesses already
 * miss the level. On the 9950X3D that produced an L2 latency of
 * 4.2 ns instead of the real ~14 cycles (2.6 ns), and an L3 latency of
 * 17.4 instead of 9.7 ns; bandwidth suffers just as much.
 *
 * The opposite direction - measuring well below capacity - instead
 * pulls hits from the level BELOW into the result, at roughly a share
 * of C_below/S. But overflow costs an order of magnitude more than
 * this contamination (L2 at 100%: +60% latency, at 75%: -4%), so the
 * measurement is taken as large as possible without touching the
 * ceiling.
 *
 * 75% instead of 80%: with n-way associativity, lines don't distribute
 * evenly across the sets. At 80% fill, noticeably more sets run out of
 * ways and produce conflict misses than at 75%. A multiple of the
 * level BELOW (analogous to the DRAM points, multiples of L3) would not
 * be a viable substitute: on Skylake, 32 KiB L1 sits against 256 KiB
 * L2, so 8x L1 there would be exactly the full L2 size - precisely the
 * overflow this is meant to avoid. A fraction of ITS OWN size can
 * never do that, by construction. */
#define LEVEL_FILL_NUM  3
#define LEVEL_FILL_DEN  4

/* Lower bound for the L3 measurement point: each thread must process at
 * least double its private L2, otherwise the L3 row is actually
 * measuring L2. Critical on CPUs with a tight L3/L2 ratio - the
 * i9-14900K has 32 MiB aggregate L2 against 36 MiB L3, so the L3
 * measurement there necessarily has to run with fewer threads. */
#define L3_MIN_CHUNK_X_L2  2

/* ─── DRAM measurement points (split since 0.9.0) ─────────────────────
 *
 * Up to 0.8.6 one size served bandwidth AND latency: 8x the aggregate
 * L3. For sequential bandwidth that is too small. A buffer of 8x L3 is
 * walked cyclically, and part of every lap is still served from the
 * cache: measured with the memory controller's own counters, the DRAM
 * delivered the same line rate at every buffer size, and everything
 * above it came out of L3 - 8% of Sequential Read and Write on a
 * 9800X3D, 11% on the P-cores of a 14900KF. At 16x the surplus is down
 * to 1.3-1.5% on the 9800X3D, and the buffer still fits the default
 * allocation limit on a 96-MiB L3.
 *
 * Latency deliberately stays at 8x: a pointer chase over a larger
 * buffer keeps climbing (page-table and TLB reach), and the figure is
 * meant to stay comparable to what other tools report for the same
 * memory. The two points are independent of each other since 0.9.0. */
#define DRAM_BW_X_L3    16
#define DRAM_LAT_X_L3    8

/* Upper bound for the topology tables. 256 covers every desktop and
 * workstation CPU and matches MAX_THREADS. */
#define MAX_TOPO_CPUS  256
#define MAX_DOMAINS     16

/* 4/8 KiB deliberately removed - no current (>2019) desktop/mobile/
 * server CPU has an L1 cache of that size anymore; typical today is
 * >= 16 KiB (e.g. 32-48 KiB on Zen4/5, 48 KiB on current Intel
 * P-cores). Added 48 KiB (common L1 upper bound, e.g. on the 9800X3D)
 * and 96 MiB (9800X3D V-Cache size) as additional measurement points.
 *
 * 4 GiB removed since v6.1: on every known target hardware this point
 * lies far beyond the largest L3 (currently max. 128 MiB aggregated)
 * and thus sits on the same DRAM plateau as 1 and 2 GiB - it provides
 * no additional insight but costs disproportionate time (Fisher-Yates
 * setup of the latency chain, buffer initialization) and an 8 GiB
 * allocation for buf_a+buf_b. The summary's DRAM point is pinned to a
 * multiple of l3_total anyway (DRAM_BW_X_L3), not to the largest test
 * size. */
static const size_t TEST_SIZES[] = {
    16*KB, 32*KB, 48*KB, 64*KB, 128*KB, 256*KB, 512*KB,
    1*MB, 2*MB, 4*MB, 8*MB, 16*MB, 32*MB, 64*MB, 96*MB,
    128*MB, 256*MB, 512*MB,
    1*GB, 2*GB
};
#define N_SIZES  (int)(sizeof(TEST_SIZES)/sizeof(TEST_SIZES[0]))

static const size_t LAT_SIZES[] = {
    16*KB, 32*KB, 48*KB, 64*KB, 128*KB, 256*KB, 512*KB,
    1*MB, 2*MB, 4*MB, 6*MB, 8*MB, 12*MB, 16*MB,
    24*MB, 32*MB, 48*MB, 64*MB, 96*MB, 128*MB,
    192*MB, 256*MB, 384*MB, 512*MB,
    768*MB, 1*GB, 2*GB
};
#define N_LAT  (int)(sizeof(LAT_SIZES)/sizeof(LAT_SIZES[0]))

/* ─── ANSI ───────────────────────────────────────────────────────── */
#define RESET    "\033[0m"
#define BOLD     "\033[1m"
#define DIM      "\033[2m"
#define CYAN     "\033[96m"
#define GREEN    "\033[92m"
#define YELLOW   "\033[93m"
#define MAGENTA  "\033[95m"
#define BLUE     "\033[94m"
#define RED      "\033[91m"
#define WHITE    "\033[97m"
#define GRAY     "\033[90m"
#define TEAL     "\033[36m"
#define ORANGE   "\033[38;5;208m"

/* ─── Result struct ──────────────────────────────────────────────── */
/* valid explicitly indicates whether this test size was measured at
 * all - previously seq_read < 0 was abused as an implicit marker for
 * that instead. Since selectable test sets exist (Sequential Test,
 * Random Test, Latency Test), that no longer works: in Random Test
 * mode, for instance, seq_read is never written, so seq_read<0 would
 * be true for EVERY row even though the random values are present and
 * correct - the entire random table and summary would falsely show as
 * empty. */
typedef struct {
    int    valid;
    double seq_read;
    double seq_write;
    double seq_copy;
    double rnd_read;
    double rnd_write;
    double rnd_copy;
} BWRow;

/* One row of the summary. Five instead of four since 0.7.0: L1, L2,
 * L3, DRAM, and DRAM NT (non-temporal stores, write/copy only).
 * size is the size PER THREAD (private buffer) when priv=1, and the
 * total size across all threads when priv=0. lat_size is separate
 * since 0.9.0: latency runs on ONE core and is sized against that
 * core's caches, which on a hybrid CPU are not the ones the bandwidth
 * rows are sized against (see topo_pick_latency_core()). */
#define SUM_ROWS 5
typedef struct {
    BWRow  bw;
    double lat;
    size_t size;
    size_t lat_size;  /* size the latency of this row was measured at */
    int    threads;   /* threads actually used */
    int    priv;      /* 1 = private buffer per thread */
    int    valid;
} SumRow;

/* Summary row labels. Deliberately separate from lvl_name[], which
 * names the four cache levels of the sweep table - the NT row is not a
 * separate memory level, but the same DRAM point with different store
 * semantics. */
static const char *sum_name[SUM_ROWS] = { "L1", "L2", "L3", "DRAM", "DRAM NT" };

/* ─── Cache size detection ───────────────────────────────────────────
 * Uses sysconf() (glibc/Linux extension) to determine L1/L2/L3 sizes
 * at runtime. Falls back to typical desktop values if the system
 * reports nothing (e.g. in some containers). */
/* l3_min additionally holds the SMALLEST L3 value found - identical to
 * l3 on homogeneous CPUs, different on heterogeneous 3D-V-Cache designs
 * (9950X3D: CCD0 96 MiB, CCD1 32 MiB). Only when the two values diverge
 * is the CPU heterogeneous, and the display/pinning need to account for
 * that.
 * l3_cpu names a CPU that belongs to the LARGEST L3. Since 0.9.0 the
 * latency core is chosen from the full topology instead
 * (topo_pick_latency_core()); l3_cpu remains the fallback for systems
 * where the topology can't be detected. */
/* Since 0.7.0, l3_cpu is a logical CPU number on BOTH platforms. Up to
 * v6.1 Windows instead held a ProcessorMask, from which
 * lat_pin_begin() extracted the lowest bit each time - with the
 * unified number, the shared pin_to_cpu() path works with the same
 * value on both platforms. */
/* l1/l2 hold the SMALLEST effective private size, l1_max/l2_max the
 * largest one (identical on homogeneous CPUs). The distinction matters
 * on hybrid CPUs: a Raptor Lake i9 reports 48 KiB L1 for its P-cores
 * but 32 KiB for its E-cores, and its 4 MiB "L2" is a cluster cache
 * SHARED by four E-cores - 1 MiB each - next to the P-core's private
 * 2 MiB. Measuring at the largest value overbooks every smaller core,
 * so the private rows are sized from the smallest value. l2_max in
 * turn is what plan_l3() needs: its chunks must exceed the L2 of the
 * BEST-equipped core, otherwise the L3 row measures L2 on those. */
typedef struct {
    size_t l1, l2, l3;
    size_t l1_max, l2_max;
    size_t l3_min;
    size_t l3_total;   /* sum of ALL L3 domains (multi-CCD CPUs) */
    int    l3_cpu;     /* CPU number from the largest L3 domain, -1 = unknown */
} CacheInfo;

/* Keeps the private pair consistent. Without a successful enumeration
 * the max values stay 0, and every consumer would have to guard
 * against that; one place instead. Afterwards l1_max >= l1 always
 * holds, and where nothing could be detected both simply match - the
 * behaviour of every version up to 0.8.4. Called at the end of both
 * detect_cache_sizes() variants, after their plausibility fallbacks. */
static void cache_fix_private(CacheInfo *c) {
    if (c->l1_max < c->l1) c->l1_max = c->l1;
    if (c->l2_max < c->l2) c->l2_max = c->l2;
}

#ifdef _WIN32
/* Windows has no sysconf(_SC_LEVELx_CACHE_SIZE) - GetLogicalProcessorInformation()
 * (available since XP SP3/Vista, no extra link needed) instead returns an array
 * of SYSTEM_LOGICAL_PROCESSOR_INFORMATION entries, each carrying a CACHE_DESCRIPTOR
 * per cache level/core. Two-step pattern: the first call with a NULL buffer returns
 * the required size, since the entry count depends on CPU topology. For L1,
 * CacheData (not CacheInstruction) is filtered specifically, so the data cache and
 * not the separate instruction cache is measured - Linux's _SC_LEVEL1_DCACHE_SIZE
 * makes exactly the same distinction.
 * For each level, the LARGEST value found is taken, not simply the first hit -
 * on heterogeneous cache designs (3D-V-Cache CPUs with multiple CCDs, of which only
 * one carries the enlarged L3, e.g. 9950X3D: CCD0 96 MiB, CCD1 32 MiB), the first
 * hit would otherwise depend on the order of the list Windows returns - which is
 * not under our control - and could falsely return the smaller CCD value. */
/* Private cache size actually available to ONE physical core. The
 * cache entry's ProcessorMask lists logical CPUs, so the divisor is
 * the number of physical cores whose mask intersects it - SMT siblings
 * share their core's private caches by design, which plan_private()
 * already accounts for by running one thread per physical core. Only
 * a cache shared by several CORES (E-core cluster L2) must be split. */
static size_t eff_private_size(size_t size, ULONG_PTR cmask,
                               const ULONG_PTR *coremask, int n_cores) {
    int sharers = 0;
    for (int i = 0; i < n_cores; i++)
        if (coremask[i] & cmask) sharers++;
    if (sharers < 1) sharers = 1;
    return size / (size_t)sharers;
}

static CacheInfo detect_cache_sizes(void) {
    CacheInfo c;
    ULONG_PTR l3_mask = 0;
    c.l1 = 48*KB; c.l2 = 1*MB; c.l3 = 32*MB; /* fallback if the API returns nothing */
    c.l1_max = 0; c.l2_max = 0;
    c.l3_min = 0; c.l3_cpu = -1; c.l3_total = 0;

    DWORD len = 0;
    GetLogicalProcessorInformation(NULL, &len);
    if (len > 0) {
        SYSTEM_LOGICAL_PROCESSOR_INFORMATION *buf =
            (SYSTEM_LOGICAL_PROCESSOR_INFORMATION *)malloc(len);
        if (buf) {
            if (GetLogicalProcessorInformation(buf, &len)) {
                DWORD count = len / sizeof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION);
                int have_l1 = 0, have_l2 = 0, have_l3 = 0;
                /* First pass collects the physical cores, because the
                 * private levels below need them as the divisor - the
                 * list order isn't under our control, so cache entries
                 * may well come before the core entries. */
                ULONG_PTR coremask[MAX_TOPO_CPUS];
                int n_cores = 0;
                for (DWORD i = 0; i < count; i++)
                    if (buf[i].Relationship == RelationProcessorCore
                        && n_cores < MAX_TOPO_CPUS)
                        coremask[n_cores++] = buf[i].ProcessorMask;
                for (DWORD i = 0; i < count; i++) {
                    if (buf[i].Relationship != RelationCache) continue;
                    CACHE_DESCRIPTOR *cache = &buf[i].Cache;
                    if (cache->Level == 1 && cache->Type == CacheData) {
                        size_t e = eff_private_size(cache->Size, buf[i].ProcessorMask,
                                                    coremask, n_cores);
                        if (!have_l1 || e < c.l1)     c.l1     = e;
                        if (!have_l1 || e > c.l1_max) c.l1_max = e;
                        have_l1 = 1;
                    } else if (cache->Level == 2) {
                        size_t e = eff_private_size(cache->Size, buf[i].ProcessorMask,
                                                    coremask, n_cores);
                        if (!have_l2 || e < c.l2)     c.l2     = e;
                        if (!have_l2 || e > c.l2_max) c.l2_max = e;
                        have_l2 = 1;
                    } else if (cache->Level == 3) {
                        /* Take the entry's ProcessorMask along whenever a
                         * new largest value is found - exactly these
                         * cores see the large L3. */
                        if (!have_l3 || cache->Size > c.l3) {
                            c.l3    = cache->Size;
                            l3_mask = buf[i].ProcessorMask;
                        }
                        if (!have_l3 || cache->Size < c.l3_min) c.l3_min = cache->Size;
                        /* GetLogicalProcessorInformation returns exactly
                         * one entry per cache instance, so the sum over
                         * all L3 hits is directly the aggregate L3
                         * amount. */
                        c.l3_total += cache->Size;
                        have_l3 = 1;
                    }
                }
            }
            free(buf);
        }
    }
    if (c.l2 <= c.l1) c.l2 = c.l1 * 8;
    if (c.l3 <= c.l2) c.l3 = c.l2 * 16;
    cache_fix_private(&c);
    if (c.l3_min == 0 || c.l3_min > c.l3) c.l3_min = c.l3;
    if (c.l3_total < c.l3) c.l3_total = c.l3;
    /* Lowest set bit of the domain mask = first logical CPU of the
     * largest L3 domain. Deliberately a single core, not the whole mask:
     * with the full mask the scheduler would be free to keep moving the
     * thread within the domain, whereas Linux pins to exactly one core -
     * both platforms must do the same thing. */
    if (l3_mask) {
        for (int b = 0; b < (int)(8*sizeof(ULONG_PTR)); b++)
            if (l3_mask & ((ULONG_PTR)1 << b)) { c.l3_cpu = b; break; }
    }
    return c;
}
#else
/* sysconf(_SC_LEVELx_CACHE_SIZE) only returns the cache value of ONE core
 * (in practice the one glibc finds first, usually CPU 0) - on
 * heterogeneous cache designs (3D-V-Cache CPUs with multiple CCDs, of
 * which only one carries the enlarged L3, e.g. 9950X3D: CCD0 96 MiB, CCD1
 * 32 MiB), the result depends on which physical core CPU 0 happens to
 * sit on - in the unlucky case the smaller CCD value is reported even
 * though the larger one is actually available (this then shows up, among
 * other places, at the summary's DRAM fairness point: 8x an L3 that's too
 * small is itself still largely cache-resident, producing unrealistically
 * high "DRAM" values).
 * Fix: primarily scan all CPUs via sysfs (/sys/devices/system/cpu/cpuN/cache/)
 * and take the LARGEST value found per level - sysconf() remains as a
 * fallback for systems without sysfs access (e.g. some containers). */

/* Reads a sysfs cache size string ("32K", "1M", ...) and returns
 * bytes, or -1 on error/unknown format. */
static long read_sysfs_cache_bytes(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    char buf[32] = {0};
    char *r = fgets(buf, sizeof(buf), f);
    fclose(f);
    if (!r) return -1;
    char *end;
    long val = strtol(buf, &end, 10);
    if (val <= 0) return -1;
    if (*end == 'K')      val *= 1024;
    else if (*end == 'M') val *= 1024*1024;
    else if (*end == 'G') val *= 1024*1024*1024;
    return val;
}

/* Largest cache found for a level across ALL CPUs (not just the first
 * one). want_data_only filters L1 down to the data cache (not the
 * separate instruction cache) - irrelevant for L2/L3 (always "Unified"). */
/* out_min / out_best_cpu may be NULL. out_best_cpu returns the CPU
 * number at which the largest value was found - for L3 that's a core
 * of the large cache domain (V-Cache CCD), the one the latency
 * measurement can be pinned to. */
/* out_total sums the sizes of ALL distinct cache domains of this
 * level. sysfs reports the same domain again under every CPU that
 * shares it, so it's deduplicated via shared_cpu_list - without that
 * the sum would be too large by a factor of "CPUs per domain". This
 * value is needed for the DRAM point: on multi-CCD CPUs the buffer
 * must clearly exceed the AGGREGATE L3 amount, not just the largest
 * single domain. */
#define MAX_CACHE_DOMAINS 64

/* Counts the CPUs in a sysfs CPU list ("0-3,8,10-11"). Used for both
 * shared_cpu_list (who sees this cache) and thread_siblings_list (how
 * wide SMT is on this core) - the ratio of the two is the number of
 * physical cores sharing the cache. */
static int sysfs_cpulist_count(const char *s) {
    int n = 0;
    while (*s >= '0' && *s <= '9') {
        char *end;
        long a = strtol(s, &end, 10), b = a;
        if (end == s) break;
        if (*end == '-') {
            s = end + 1;
            b = strtol(s, &end, 10);
        }
        if (b >= a) n += (int)(b - a + 1);
        s = end;
        while (*s == ',') s++;
    }
    return n;
}

/* Smallest and largest private cache size per PHYSICAL core for one
 * level - the sysfs counterpart to eff_private_size() on Windows (see
 * the CacheInfo comment for why the two differ on hybrid CPUs).
 * shared_cpu_list names logical CPUs, so it is divided by the SMT
 * width taken from thread_siblings_list: siblings share their core's
 * private caches by design and must not count as separate sharers. */
static void private_cache_extremes(int level, int want_data_only,
                                   long *out_min, long *out_max) {
    long lo = -1, hi = -1;
    *out_min = -1; *out_max = -1;
    DIR *cpudir = opendir("/sys/devices/system/cpu");
    if (!cpudir) return;

    struct dirent *cpuent;
    while ((cpuent = readdir(cpudir)) != NULL) {
        if (strncmp(cpuent->d_name, "cpu", 3) != 0) continue;
        char *numend;
        (void)strtol(cpuent->d_name + 3, &numend, 10);
        if (*numend != '\0') continue;  /* filter out "cpufreq"/"cpuidle" etc. */

        char path[600], list[256];
        int smt = 1;
        snprintf(path, sizeof(path),
                 "/sys/devices/system/cpu/%s/topology/thread_siblings_list",
                 cpuent->d_name);
        FILE *tf = fopen(path, "r");
        if (tf) {
            list[0] = '\0';
            if (fgets(list, sizeof(list), tf)) {
                int k = sysfs_cpulist_count(list);
                if (k > 0) smt = k;
            }
            fclose(tf);
        }

        char cachedir_path[320];
        snprintf(cachedir_path, sizeof(cachedir_path),
                 "/sys/devices/system/cpu/%s/cache", cpuent->d_name);
        DIR *cachedir = opendir(cachedir_path);
        if (!cachedir) continue;

        struct dirent *idxent;
        while ((idxent = readdir(cachedir)) != NULL) {
            if (strncmp(idxent->d_name, "index", 5) != 0) continue;

            snprintf(path, sizeof(path), "%s/%s/level", cachedir_path, idxent->d_name);
            FILE *lf = fopen(path, "r");
            if (!lf) continue;
            int lvl = 0;
            int ok = (fscanf(lf, "%d", &lvl) == 1);
            fclose(lf);
            if (!ok || lvl != level) continue;

            if (want_data_only) {
                snprintf(path, sizeof(path), "%s/%s/type", cachedir_path, idxent->d_name);
                FILE *tyf = fopen(path, "r");
                if (!tyf) continue;
                char type[32] = {0};
                char *r = fgets(type, sizeof(type), tyf);
                fclose(tyf);
                if (!r || (strncmp(type, "Data", 4) != 0 && strncmp(type, "Unified", 7) != 0))
                    continue;
            }

            snprintf(path, sizeof(path), "%s/%s/size", cachedir_path, idxent->d_name);
            long sz = read_sysfs_cache_bytes(path);
            if (sz <= 0) continue;

            int sharers = 1;
            snprintf(path, sizeof(path), "%s/%s/shared_cpu_list",
                     cachedir_path, idxent->d_name);
            FILE *sf = fopen(path, "r");
            if (sf) {
                list[0] = '\0';
                if (fgets(list, sizeof(list), sf)) {
                    int k = sysfs_cpulist_count(list) / smt;
                    if (k > 0) sharers = k;
                }
                fclose(sf);
            }

            long eff = sz / sharers;
            if (lo < 0 || eff < lo) lo = eff;
            if (hi < 0 || eff > hi) hi = eff;
        }
        closedir(cachedir);
    }
    closedir(cpudir);
    *out_min = lo;
    *out_max = hi;
}

static long max_cache_bytes_for_level(int level, int want_data_only,
                                      long *out_min, int *out_best_cpu,
                                      long *out_total) {
    long best = -1, worst = -1, total = 0;
    int  best_cpu = -1;
    char seen[MAX_CACHE_DOMAINS][256];
    int  n_seen = 0;
    DIR *cpudir = opendir("/sys/devices/system/cpu");
    if (out_min)      *out_min = -1;
    if (out_best_cpu) *out_best_cpu = -1;
    if (out_total)    *out_total = -1;
    if (!cpudir) return -1;

    struct dirent *cpuent;
    while ((cpuent = readdir(cpudir)) != NULL) {
        if (strncmp(cpuent->d_name, "cpu", 3) != 0) continue;
        char *numend;
        long cpunum = strtol(cpuent->d_name + 3, &numend, 10);
        if (*numend != '\0') continue;  /* filter out "cpufreq"/"cpuidle" etc. */

        char cachedir_path[320];
        snprintf(cachedir_path, sizeof(cachedir_path),
                 "/sys/devices/system/cpu/%s/cache", cpuent->d_name);
        DIR *cachedir = opendir(cachedir_path);
        if (!cachedir) continue;

        struct dirent *idxent;
        while ((idxent = readdir(cachedir)) != NULL) {
            if (strncmp(idxent->d_name, "index", 5) != 0) continue;

            char lvl_path[600];
            snprintf(lvl_path, sizeof(lvl_path), "%s/%s/level", cachedir_path, idxent->d_name);
            FILE *lf = fopen(lvl_path, "r");
            if (!lf) continue;
            int lvl = 0;
            int ok = (fscanf(lf, "%d", &lvl) == 1);
            fclose(lf);
            if (!ok || lvl != level) continue;

            if (want_data_only) {
                char type_path[600];
                snprintf(type_path, sizeof(type_path), "%s/%s/type", cachedir_path, idxent->d_name);
                FILE *tf = fopen(type_path, "r");
                if (!tf) continue;
                char type[32] = {0};
                char *r = fgets(type, sizeof(type), tf);
                fclose(tf);
                if (!r || (strncmp(type, "Data", 4) != 0 && strncmp(type, "Unified", 7) != 0))
                    continue;
            }

            char size_path[600];
            snprintf(size_path, sizeof(size_path), "%s/%s/size", cachedir_path, idxent->d_name);
            long sz = read_sysfs_cache_bytes(size_path);
            if (sz <= 0) continue;
            if (sz > best)  { best = sz; best_cpu = (int)cpunum; }
            if (worst < 0 || sz < worst) worst = sz;

            /* Deduplication via shared_cpu_list: all CPUs of a domain
             * report the same string, so each domain counts exactly
             * once toward the sum. */
            char shared_path[600];
            snprintf(shared_path, sizeof(shared_path), "%s/%s/shared_cpu_list",
                     cachedir_path, idxent->d_name);
            FILE *sf = fopen(shared_path, "r");
            if (!sf) { total += sz; continue; }   /* no list: can't dedup */
            char list[256] = {0};
            char *lr = fgets(list, sizeof(list), sf);
            fclose(sf);
            if (!lr) { total += sz; continue; }
            int dup = 0;
            for (int k = 0; k < n_seen; k++)
                if (strcmp(seen[k], list) == 0) { dup = 1; break; }
            if (!dup) {
                if (n_seen < MAX_CACHE_DOMAINS) {
                    snprintf(seen[n_seen], sizeof(seen[0]), "%s", list);
                    n_seen++;
                }
                total += sz;
            }
        }
        closedir(cachedir);
    }
    closedir(cpudir);
    if (out_min)      *out_min      = worst;
    if (out_best_cpu) *out_best_cpu = best_cpu;
    if (out_total)    *out_total     = (total > 0) ? total : -1;
    return best;
}

static CacheInfo detect_cache_sizes(void) {
    CacheInfo c;
    long v3_min = -1, v3_total = -1;
    int  l3_cpu = -1;
    long v1 = max_cache_bytes_for_level(1, 1, NULL, NULL, NULL);
    long v2 = max_cache_bytes_for_level(2, 0, NULL, NULL, NULL);
    long v3 = max_cache_bytes_for_level(3, 0, &v3_min, &l3_cpu, &v3_total);
    if (v1 <= 0) v1 = sysconf(_SC_LEVEL1_DCACHE_SIZE);
    if (v2 <= 0) v2 = sysconf(_SC_LEVEL2_CACHE_SIZE);
    if (v3 <= 0) v3 = sysconf(_SC_LEVEL3_CACHE_SIZE);
    /* The private levels take the SMALLEST effective size per physical
     * core, not the largest one max_cache_bytes_for_level() returns -
     * see the CacheInfo comment. sysconf() and the hard-coded fallback
     * know nothing about hybrid topologies, so where sysfs yields
     * nothing, min and max coincide and the behaviour is the old one. */
    long p1_min = -1, p1_max = -1, p2_min = -1, p2_max = -1;
    private_cache_extremes(1, 1, &p1_min, &p1_max);
    private_cache_extremes(2, 0, &p2_min, &p2_max);
    c.l1 = (p1_min > 0) ? (size_t)p1_min : ((v1 > 0) ? (size_t)v1 : 48*KB);
    c.l2 = (p2_min > 0) ? (size_t)p2_min : ((v2 > 0) ? (size_t)v2 : 1*MB);
    c.l1_max = (p1_max > 0) ? (size_t)p1_max : 0;
    c.l2_max = (p2_max > 0) ? (size_t)p2_max : 0;
    c.l3 = (v3 > 0) ? (size_t)v3 : 32*MB;
    c.l3_cpu = l3_cpu;
    /* Plausibility fallback in case values are nonsensical/0/descending */
    if (c.l2 <= c.l1) c.l2 = c.l1 * 8;
    if (c.l3 <= c.l2) c.l3 = c.l2 * 16;
    cache_fix_private(&c);
    c.l3_min = (v3_min > 0 && (size_t)v3_min <= c.l3) ? (size_t)v3_min : c.l3;
    c.l3_total = (v3_total > 0 && (size_t)v3_total >= c.l3) ? (size_t)v3_total : c.l3;
    return c;
}
#endif

/* ─── CPU topology (since 0.7.0) ─────────────────────────────────────
 *
 * Up to v6.1 the program only knew the number of LOGICAL CPUs. For the
 * summary's private levels that's the wrong value: L1 and L2 belong to
 * the physical core, not the SMT thread. With 32 threads on 16 cores,
 * two siblings each got their own 1-MiB buffer on a shared 1-MiB L2 -
 * working set 2 MiB against 1 MiB capacity, so the "L2" row was
 * actually measuring L3, and the "L1" row L2. Visible from the fact
 * that on the 9950X3D the L2 row came in BELOW the L3 row
 * (1321 vs. 1431 GB/s) - both were measuring the same thing.
 *
 * Detection alone isn't enough, though: with 16 threads on 32 logical
 * CPUs the scheduler is free to place two of them on the same core
 * pair and leave other cores idle. The threads must therefore be
 * pinned.
 *
 * pin_order[] solves both at once: first all physical cores (one
 * representative each), then their SMT siblings. Worker i pins to
 * pin_order[i] - with threads == phys_cores that automatically lands
 * exactly one thread per physical core, with threads == logical_cpus
 * all of them are occupied, and in between it always spreads broadly
 * across cores first before SMT comes into play.
 *
 * core_domain[] maps each physical core to its L3 domain - on
 * multi-CCD CPUs the basis for the proportional L3 split.
 *
 * valid = 0 means detection was incomplete; everything then falls back
 * to "phys_cores == logical_cpus, one domain" and the system block
 * reports that, instead of silently making wrong assumptions. */
typedef struct {
    int    logical_cpus;
    int    phys_cores;
    int    core_cpu[MAX_TOPO_CPUS];    /* phys. core i -> logical CPU number */
    int    core_domain[MAX_TOPO_CPUS]; /* phys. core i -> L3 domain index */
    int    pin_order[MAX_TOPO_CPUS];   /* order for worker pinning */
    int    n_pin;
    int    cpu_core[MAX_TOPO_CPUS];    /* logical CPU -> phys. core index, -1 = unknown */
    int    n_domains;
    size_t domain_l3[MAX_DOMAINS];
    int    domain_l3_ways[MAX_DOMAINS]; /* L3 associativity, 0 = unknown */
    int    domain_cores[MAX_DOMAINS];  /* number of phys. cores per domain */
    /* Effective private cache per physical core (0 = not detected) and
     * the core the latency measurement runs on - see
     * topo_pick_latency_core(). */
    size_t core_l1[MAX_TOPO_CPUS];
    size_t core_l2[MAX_TOPO_CPUS];
    int    lat_core;                   /* index into core_cpu[], -1 = unknown */
    int    lat_cpu;                    /* logical CPU, -1 = don't pin */
    int    valid;
} Topology;

/* Fallback: everything one-core-per-thread, one domain. Also used as
 * the initial state before detection. */
static void topo_fallback(Topology *t, int logical, const CacheInfo *c) {
    if (logical < 1) logical = 1;
    if (logical > MAX_TOPO_CPUS) logical = MAX_TOPO_CPUS;
    t->logical_cpus = logical;
    t->phys_cores   = logical;
    t->n_domains    = 1;
    t->domain_l3[0] = c ? c->l3 : 0;
    for (int d = 0; d < MAX_DOMAINS; d++) t->domain_l3_ways[d] = 0;
    t->domain_cores[0] = logical;
    for (int i = 0; i < MAX_TOPO_CPUS; i++) t->cpu_core[i] = -1;
    for (int i = 0; i < logical; i++) {
        t->core_cpu[i]    = i;
        t->core_domain[i] = 0;
        t->pin_order[i]   = i;
        t->cpu_core[i]    = i;
        t->core_l1[i]     = 0;
        t->core_l2[i]     = 0;
    }
    t->n_pin = logical;
    /* Without a topology the latency thread keeps the pre-0.9.0 choice:
     * the CPU detect_cache_sizes() found the largest L3 on. */
    t->lat_core = -1;
    t->lat_cpu  = c ? c->l3_cpu : -1;
    t->valid = 0;
}

/* ─── Core of the latency measurement (since 0.9.0) ───────────────────
 *
 * Up to 0.8.6 the latency thread ran on cache.l3_cpu: under Linux the
 * first CPU readdir() returns for the largest L3, under Windows the
 * lowest bit of that L3's mask. On a CPU with ONE L3 for all cores
 * that says nothing about the core type - readdir() follows the kernfs
 * name hash, and on a 14900KF it yields cpu21, an E-core, while
 * Windows took CPU 0, a P-core. The same machine thus reported 4.7 ns
 * of L2 latency under Linux and 2.7 ns under Windows.
 *
 * Rule, identical on both platforms: within the largest L3 domain the
 * core with the largest private L2 (then L1), and of those the lowest
 * CPU number. On hybrid Intel that is a P-core, on asymmetric V-Cache
 * CPUs still a core of the large domain, and on homogeneous CPUs the
 * first core. The choice is reported (summary footer, CSV header). */
static void topo_pick_latency_core(Topology *t, const CacheInfo *c) {
    t->lat_core = -1;
    t->lat_cpu  = c ? c->l3_cpu : -1;
    if (t->phys_cores < 1 || t->n_domains < 1) return;
    int dom = 0;
    for (int d = 1; d < t->n_domains; d++)
        if (t->domain_l3[d] > t->domain_l3[dom]) dom = d;
    int best = -1;
    for (int i = 0; i < t->phys_cores; i++) {
        if (t->core_domain[i] != dom) continue;
        if (best < 0) { best = i; continue; }
        if (t->core_l2[i] != t->core_l2[best]) {
            if (t->core_l2[i] > t->core_l2[best]) best = i;
        } else if (t->core_l1[i] != t->core_l1[best]) {
            if (t->core_l1[i] > t->core_l1[best]) best = i;
        } else if (t->core_cpu[i] < t->core_cpu[best]) {
            best = i;
        }
    }
    if (best < 0) return;
    t->lat_core = best;
    t->lat_cpu  = t->core_cpu[best];
}

/* Builds pin_order: first one representative of each physical core,
 * then all remaining logical CPUs. is_rep[] marks the representatives. */
static void topo_build_pin_order(Topology *t, const unsigned char *is_rep) {
    int n = 0;
    for (int i = 0; i < t->phys_cores && n < MAX_TOPO_CPUS; i++)
        t->pin_order[n++] = t->core_cpu[i];
    for (int cpu = 0; cpu < t->logical_cpus && n < MAX_TOPO_CPUS; cpu++)
        if (!is_rep[cpu]) t->pin_order[n++] = cpu;
    t->n_pin = n;
}

#ifdef _WIN32
/* GetLogicalProcessorInformation() returns everything in one go:
 * RelationProcessorCore per physical core (ProcessorMask contains its
 * SMT siblings) and RelationCache level 3 per L3 domain.
 * Limitation: the non-Ex variant only sees the first processor group,
 * i.e. at most 64 logical CPUs. Sufficient for desktop and workstation
 * hardware; beyond that the fallback kicks in, because phys_cores then
 * no longer matches the reported thread count. */
static Topology detect_topology(const CacheInfo *c, int logical) {
    Topology t;
    topo_fallback(&t, logical, c);

    DWORD len = 0;
    GetLogicalProcessorInformation(NULL, &len);
    if (len == 0) return t;
    SYSTEM_LOGICAL_PROCESSOR_INFORMATION *buf =
        (SYSTEM_LOGICAL_PROCESSOR_INFORMATION *)malloc(len);
    if (!buf) return t;
    if (!GetLogicalProcessorInformation(buf, &len)) { free(buf); return t; }

    DWORD count = len / sizeof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION);
    ULONG_PTR dom_mask[MAX_DOMAINS];
    ULONG_PTR core_mask[MAX_TOPO_CPUS];
    int  ncores = 0, ndom = 0;
    unsigned char is_rep[MAX_TOPO_CPUS];
    memset(is_rep, 0, sizeof(is_rep));

    /* L3 domains first, so the cores can be assigned directly
     * afterward. */
    for (DWORD i = 0; i < count && ndom < MAX_DOMAINS; i++) {
        if (buf[i].Relationship != RelationCache) continue;
        if (buf[i].Cache.Level != 3) continue;
        dom_mask[ndom]         = buf[i].ProcessorMask;
        t.domain_l3[ndom]      = buf[i].Cache.Size;
        /* 0xFF = CACHE_FULLY_ASSOCIATIVE: no ways to derive a page
         * colour from, treated as unknown. */
        t.domain_l3_ways[ndom] = (buf[i].Cache.Associativity == 0xFF)
                                 ? 0 : buf[i].Cache.Associativity;
        t.domain_cores[ndom]   = 0;
        ndom++;
    }
    for (DWORD i = 0; i < count && ncores < MAX_TOPO_CPUS; i++) {
        if (buf[i].Relationship != RelationProcessorCore) continue;
        ULONG_PTR m = buf[i].ProcessorMask;
        if (!m) continue;
        int first = -1;
        for (int b = 0; b < (int)(8*sizeof(ULONG_PTR)); b++)
            if (m & ((ULONG_PTR)1 << b)) { first = b; break; }
        if (first < 0 || first >= MAX_TOPO_CPUS) continue;
        t.core_cpu[ncores]    = first;
        t.core_domain[ncores] = 0;
        t.core_l1[ncores]     = 0;
        t.core_l2[ncores]     = 0;
        core_mask[ncores]     = m;
        for (int d = 0; d < ndom; d++)
            if (dom_mask[d] & m) { t.core_domain[ncores] = d; break; }
        is_rep[first] = 1;
        ncores++;
    }
    /* Private caches per core, for the latency core choice: every core
     * a cache entry's mask covers gets that entry's effective size (the
     * same division detect_cache_sizes() applies). */
    for (DWORD i = 0; i < count; i++) {
        if (buf[i].Relationship != RelationCache) continue;
        CACHE_DESCRIPTOR *cd = &buf[i].Cache;
        int is_l1 = (cd->Level == 1 && cd->Type == CacheData);
        if (!is_l1 && cd->Level != 2) continue;
        size_t e = eff_private_size(cd->Size, buf[i].ProcessorMask,
                                    core_mask, ncores);
        for (int k = 0; k < ncores; k++) {
            if (!(core_mask[k] & buf[i].ProcessorMask)) continue;
            if (is_l1) t.core_l1[k] = e;
            else       t.core_l2[k] = e;
        }
    }
    free(buf);

    if (ncores <= 0) return t;
    t.phys_cores = ncores;
    /* Every logical CPU a core's mask names belongs to that core. */
    for (int i = 0; i < MAX_TOPO_CPUS; i++) t.cpu_core[i] = -1;
    for (int k = 0; k < ncores; k++)
        for (int b = 0; b < (int)(8*sizeof(ULONG_PTR)) && b < MAX_TOPO_CPUS; b++)
            if (core_mask[k] & ((ULONG_PTR)1 << b)) t.cpu_core[b] = k;
    if (ndom > 0) {
        t.n_domains = ndom;
        for (int i = 0; i < ncores; i++) t.domain_cores[t.core_domain[i]]++;
    }
    topo_build_pin_order(&t, is_rep);
    /* Plausibility: more physical cores than logical CPUs, or a domain
     * with no cores, means detection was incomplete (e.g. multiple
     * processor groups). */
    t.valid = (t.phys_cores > 0 && t.phys_cores <= t.logical_cpus);
    for (int d = 0; d < t.n_domains; d++)
        if (t.domain_cores[d] <= 0) t.valid = 0;
    if (!t.valid) topo_fallback(&t, logical, c);
    else          topo_pick_latency_core(&t, c);
    return t;
}
#else
/* Reads the first number of a sysfs CPU list ("0,16" or "0-7,16-23").
 * sysfs emits these lists in ascending order, so the first number is
 * the minimum - and thus the representative of the SMT group. */
static int sysfs_first_cpu(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    char line[512] = {0};
    char *r = fgets(line, sizeof(line), f);
    fclose(f);
    if (!r) return -1;
    char *end;
    long v = strtol(line, &end, 10);
    if (end == line || v < 0) return -1;
    return (int)v;
}

static int sysfs_read_line(const char *path, char *out, size_t outsz) {
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    char *r = fgets(out, (int)outsz, f);
    fclose(f);
    if (!r) return 0;
    size_t l = strlen(out);
    while (l > 0 && (out[l-1] == '\n' || out[l-1] == ' ')) out[--l] = '\0';
    return 1;
}

/* Effective private cache size of ONE physical core for a level - the
 * per-core counterpart to private_cache_extremes(), same division by
 * the number of physical cores sharing the cache. 0 = not readable. */
static size_t sysfs_core_private(int cpu, int level, int want_data_only) {
    char path[400], line[256];
    int smt = 1;
    snprintf(path, sizeof(path),
             "/sys/devices/system/cpu/cpu%d/topology/thread_siblings_list", cpu);
    if (sysfs_read_line(path, line, sizeof(line))) {
        int k = sysfs_cpulist_count(line);
        if (k > 0) smt = k;
    }
    for (int idx = 0; idx < 8; idx++) {
        snprintf(path, sizeof(path),
                 "/sys/devices/system/cpu/cpu%d/cache/index%d/level", cpu, idx);
        if (!sysfs_read_line(path, line, sizeof(line))) continue;
        if (atoi(line) != level) continue;
        if (want_data_only) {
            snprintf(path, sizeof(path),
                     "/sys/devices/system/cpu/cpu%d/cache/index%d/type", cpu, idx);
            if (!sysfs_read_line(path, line, sizeof(line))) continue;
            if (strncmp(line, "Data", 4) != 0 && strncmp(line, "Unified", 7) != 0)
                continue;
        }
        snprintf(path, sizeof(path),
                 "/sys/devices/system/cpu/cpu%d/cache/index%d/size", cpu, idx);
        long sz = read_sysfs_cache_bytes(path);
        if (sz <= 0) continue;
        int sharers = 1;
        snprintf(path, sizeof(path),
                 "/sys/devices/system/cpu/cpu%d/cache/index%d/shared_cpu_list", cpu, idx);
        if (sysfs_read_line(path, line, sizeof(line))) {
            int k = sysfs_cpulist_count(line) / smt;
            if (k > 0) sharers = k;
        }
        return (size_t)sz / (size_t)sharers;
    }
    return 0;
}

static Topology detect_topology(const CacheInfo *c, int logical) {
    Topology t;
    topo_fallback(&t, logical, c);

    int ncores = 0, ndom = 0;
    char dom_key[MAX_DOMAINS][256];
    unsigned char is_rep[MAX_TOPO_CPUS];
    memset(is_rep, 0, sizeof(is_rep));
    /* Core index per logical CPU, collected here and only taken over
     * once detection has succeeded. */
    int core_of[MAX_TOPO_CPUS];
    for (int i = 0; i < MAX_TOPO_CPUS; i++) core_of[i] = -1;

    for (int cpu = 0; cpu < t.logical_cpus && ncores < MAX_TOPO_CPUS; cpu++) {
        char p[320];
        /* thread_siblings_list names all logical CPUs of the same
         * physical core. Only if cpu itself is the first entry is it
         * the representative - this way each core is counted exactly
         * once, regardless of numbering order (AMD numbers siblings as
         * 0/16, Intel as 0/1). */
        snprintf(p, sizeof(p),
                 "/sys/devices/system/cpu/cpu%d/topology/thread_siblings_list", cpu);
        int first = sysfs_first_cpu(p);
        if (first < 0) { ncores = 0; break; }   /* sysfs incomplete */
        /* A sibling joins the core of its representative, which has the
         * lower number and has therefore been seen already. */
        if (first != cpu) {
            if (first < cpu) core_of[cpu] = core_of[first];
            continue;
        }

        core_of[cpu]          = ncores;
        t.core_cpu[ncores]    = cpu;
        t.core_domain[ncores] = 0;
        t.core_l1[ncores]     = sysfs_core_private(cpu, 1, 1);
        t.core_l2[ncores]     = sysfs_core_private(cpu, 2, 0);
        is_rep[cpu] = 1;

        /* Identify this core's L3 domain via shared_cpu_list - all
         * CPUs of the same domain report the same string, which
         * therefore works directly as the domain key. */
        for (int idx = 0; idx < 8; idx++) {
            char lp[400], sp[400], zp[400];
            snprintf(lp, sizeof(lp),
                     "/sys/devices/system/cpu/cpu%d/cache/index%d/level", cpu, idx);
            FILE *lf = fopen(lp, "r");
            if (!lf) continue;
            int lvl = 0;
            int ok = (fscanf(lf, "%d", &lvl) == 1);
            fclose(lf);
            if (!ok || lvl != 3) continue;

            snprintf(sp, sizeof(sp),
                     "/sys/devices/system/cpu/cpu%d/cache/index%d/shared_cpu_list", cpu, idx);
            char key[256] = {0};
            if (!sysfs_read_line(sp, key, sizeof(key))) continue;

            int found = -1;
            for (int d = 0; d < ndom; d++)
                if (strcmp(dom_key[d], key) == 0) { found = d; break; }
            if (found < 0 && ndom < MAX_DOMAINS) {
                snprintf(dom_key[ndom], sizeof(dom_key[0]), "%s", key);
                snprintf(zp, sizeof(zp),
                         "/sys/devices/system/cpu/cpu%d/cache/index%d/size", cpu, idx);
                long sz = read_sysfs_cache_bytes(zp);
                t.domain_l3[ndom]    = (sz > 0) ? (size_t)sz : c->l3;
                t.domain_cores[ndom] = 0;
                snprintf(zp, sizeof(zp),
                         "/sys/devices/system/cpu/cpu%d/cache/index%d/ways_of_associativity",
                         cpu, idx);
                FILE *wf = fopen(zp, "r");
                int ways = 0;
                if (wf) {
                    if (fscanf(wf, "%d", &ways) != 1 || ways < 0) ways = 0;
                    fclose(wf);
                }
                t.domain_l3_ways[ndom] = ways;
                found = ndom++;
            }
            if (found >= 0) t.core_domain[ncores] = found;
            break;
        }
        ncores++;
    }

    if (ncores <= 0) return t;
    t.phys_cores = ncores;
    memcpy(t.cpu_core, core_of, sizeof(t.cpu_core));
    if (ndom > 0) {
        t.n_domains = ndom;
        for (int d = 0; d < ndom; d++) t.domain_cores[d] = 0;
        for (int i = 0; i < ncores; i++) t.domain_cores[t.core_domain[i]]++;
    }
    topo_build_pin_order(&t, is_rep);
    t.valid = (t.phys_cores > 0 && t.phys_cores <= t.logical_cpus);
    for (int d = 0; d < t.n_domains; d++)
        if (t.domain_cores[d] <= 0) t.valid = 0;
    if (!t.valid) topo_fallback(&t, logical, c);
    else          topo_pick_latency_core(&t, c);
    return t;
}
#endif

/* 75% of the level size, rounded down to 64 bytes (see LEVEL_FILL_*). */
static size_t level_target(size_t cache_bytes) {
    size_t t = cache_bytes / LEVEL_FILL_DEN * LEVEL_FILL_NUM;
    t &= ~(size_t)63;
    return t;
}

/* L3 fill: 75% like every level, unless one way of the cache is larger
 * than a large page. Then the physical placement of the 2-MiB pages
 * decides how evenly the sets fill up (page colours: way size / page
 * size), and at 75% single colours overflow - conflict misses that
 * change with every allocation. Measured on the 9800X3D (6 MiB per way,
 * 3 colours): L3 latency 10.4-14.5 ns between process starts at 75%,
 * 10.34-10.35 ns at 50%, L3 miss rate flat only at 50%. Where one way
 * fits into a large page (9700X: 2 MiB per way), every page covers all
 * sets evenly and 75% stays - lowering it there would only move the
 * chunk per thread towards L2. Unknown associativity keeps 75%. */
#define L3_COLOR_FILL_NUM   1
#define L3_COLOR_FILL_DEN   2
#define L3_COLOR_PAGE_BYTES (2u * 1024u * 1024u)
static int l3_colored(size_t l3_bytes, int ways) {
    return ways > 0 && l3_bytes / (size_t)ways > L3_COLOR_PAGE_BYTES;
}

static size_t l3_target(size_t l3_bytes, int ways) {
    if (l3_colored(l3_bytes, ways))
        return (l3_bytes / L3_COLOR_FILL_DEN * L3_COLOR_FILL_NUM) & ~(size_t)63;
    return level_target(l3_bytes);
}

/* Fill of the L3 row in percent for the notes (console and CSV): the
 * same for every domain, or 0 if it differs between them (9950X3D:
 * 50% on the V-cache CCD, 75% on the other). */
static int l3_fill_pct(const Topology *topo) {
    int pct = -1;
    for (int d = 0; topo && d < topo->n_domains; d++) {
        int p = l3_colored(topo->domain_l3[d], topo->domain_l3_ways[d])
                ? 100 * L3_COLOR_FILL_NUM / L3_COLOR_FILL_DEN
                : 100 * LEVEL_FILL_NUM / LEVEL_FILL_DEN;
        if (pct < 0) pct = p;
        else if (p != pct) return 0;
    }
    return (pct < 0) ? 100 * LEVEL_FILL_NUM / LEVEL_FILL_DEN : pct;
}

/* Target for single-threaded L3 points (latency, loaded latency scope):
 * the largest L3 with the associativity of the domain that holds it. */
static size_t l3_target_max(const CacheInfo *c, const Topology *topo) {
    int ways = 0;
    if (topo) {
        size_t best = 0;
        for (int d = 0; d < topo->n_domains; d++)
            if (topo->domain_l3[d] > best) {
                best = topo->domain_l3[d];
                ways = topo->domain_l3_ways[d];
            }
    }
    return l3_target(c->l3, ways);
}

static int cache_level_of(size_t sz, const CacheInfo *c) {
    if (sz <= c->l1) return 0;   /* L1   */
    if (sz <= c->l2) return 1;   /* L2   */
    if (sz <= c->l3) return 2;   /* L3   */
    return 3;                    /* DRAM */
}

/* First index in an ascending size array (TEST_SIZES or LAT_SIZES) from
 * which DRAM Test measures - the last point still classified as
 * L1/L2/L3 serves as a reference, followed by all DRAM points. Without
 * this one cache reference point the curve couldn't be read as a
 * transition, only as a DRAM plateau. If there's no DRAM point in the
 * array at all (tiny test size or huge cache): return the last index,
 * so DRAM Test just measures that one point. */
static int dram_range_start(const size_t *sizes, int n, const CacheInfo *c) {
    int first_dram = -1;
    for (int i = 0; i < n; i++)
        if (cache_level_of(sizes[i], c) == 3) { first_dram = i; break; }
    if (first_dram < 0) return n - 1;
    return (first_dram > 0) ? first_dram - 1 : 0;
}

/* Unified cache-level color scheme - shared by the bandwidth AND
 * latency tables as well as the summary, so L1/L2/L3/DRAM have the
 * same color everywhere instead of each table using its own
 * independent scheme (e.g. percent-of-max or fixed ns thresholds). */
static const char *lvl_name[4]  = { "L1", "L2", "L3", "DRAM" };
static const char *lvl_color[4] = { GREEN, CYAN, YELLOW, ORANGE };
/* The NT row shares the DRAM color - it describes the same memory,
 * just with different store semantics. */
static const char *sum_color[SUM_ROWS] = { GREEN, CYAN, YELLOW, ORANGE, ORANGE };

/* ─── Selectable test scope (menu) ───────────────────────────────────
 * Set in the interactive menu, then controls both the measurement
 * loops and which output sections appear. */
typedef enum {
    SET_BENCH = 0, /* [1] Benchmark - summary x3 + R/W mix + loaded latency, one score */
    SET_SEQ,
    SET_RND,
    SET_LAT,
    SET_DRAM,
    SET_SUM,
    SET_SUM5,
    SET_LOADLAT,   /* [8] Loaded Latency - pointer chasing under background load */
    SET_RWMIX,     /* [9] R/W Ratio Sweep - mixed read/write DRAM bandwidth */
    SET_CHAINS     /* [10] Chain Sweep - random read over the chain count */
} TestSet;
#define N_SETS 10
/* How many times [7] Summary x5 measures the summary block back to
 * back - a dedicated constant instead of a literal, because main()
 * needs it in two places (the repeat loop; the progress display would
 * otherwise be unexplainable as to why "x5"). */
#define SUM_REPEAT_COUNT 5
/* How many times [1] Benchmark measures the summary block. Three runs
 * give a median that one disturbed run cannot move, inside a runtime
 * budget of about two minutes. The run arrays are sized for
 * SUM_REPEAT_COUNT, so this must not exceed it. */
#define BENCH_REPEAT_COUNT 3
#if BENCH_REPEAT_COUNT > SUM_REPEAT_COUNT
#error "BENCH_REPEAT_COUNT must not exceed SUM_REPEAT_COUNT"
#endif

static const char *set_name[N_SETS] = {
    "Benchmark", "Sequential Test", "Random Test", "Latency Test",
    "DRAM Test", "Summary Test", "Summary x5",
    "Loaded Latency", "R/W Ratio Sweep", "Chain Sweep"
};
static const char *set_desc[N_SETS] = {
    "Score: summary x3 (median) + R/W mix + loaded latency",
    "Sequential read/write/copy bandwidth",
    "Random read/write/copy bandwidth",
    "Pointer-chasing latency curve",
    "Sequential + Random + latency, DRAM range only",
    "Summary block only (no sweep table, no latency curve)",
    "Summary block, repeated 5x back-to-back",
    "Latency under background memory load (DRAM + L3)",
    "Sequential bandwidth at fixed read/write ratios (DRAM)",
    "Random read over the chain count (L2, L3, DRAM)"
};
static const char *set_sections[N_SETS] = {
    "Summary x3 + R/W Mix + Loaded Latency + Score",
    "Sequential", "Random", "Latency",
    "Sequential + Random + Latency (DRAM range)", "Summary", "Summary",
    "Loaded Latency", "R/W Ratio Sweep", "Chain Sweep"
};

/* ─── Core count detection ───────────────────────────────────────────
 * Returns LOGICAL processors (including SMT/hyperthreading siblings) -
 * common and sufficient for memory bandwidth (no need to detect
 * physical cores separately); default for multi-threading, overridable
 * via -t/--threads. */
#ifdef _WIN32
static int detect_core_count(void) {
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    int n = (int)si.dwNumberOfProcessors;
    return (n > 0) ? n : 1;
}
#else
static int detect_core_count(void) {
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    return (n > 0) ? (int)n : 1;
}
#endif

/* ─── CPU model & RAM size ───────────────────────────────────────────
 * Linux: CPU model from /proc/cpuinfo (the "model name" line), total
 * RAM via sysconf(_SC_PHYS_PAGES * _SC_PAGE_SIZE).
 * Windows: the CPU model isn't directly available via an API -> a
 * registry value that Windows itself fills in from CPUID at boot
 * (identical string to Task Manager, no need for our own CPUID
 * parsing). RAM size via GlobalMemoryStatusEx(). Both sources may pad
 * the name with blanks (Windows fills the CPUID brand string to its
 * fixed 48 characters), so it's trimmed on both ends. */
static void cpu_model_trim(char *s) {
    char *p = s;
    while (*p == ' ' || *p == '\t') p++;
    size_t len = strlen(p);
    while (len > 0 && (p[len-1] == ' ' || p[len-1] == '\t' ||
                       p[len-1] == '\n' || p[len-1] == '\r'))
        len--;
    memmove(s, p, len);
    s[len] = '\0';
    if (!*s) strcpy(s, "unknown");
}

#ifdef _WIN32
static void detect_cpu_model(char *out, size_t outsz) {
    HKEY hkey;
    const char *path = "HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0";
    strncpy(out, "unknown", outsz - 1);
    out[outsz - 1] = '\0';
    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, path, 0, KEY_READ, &hkey) != ERROR_SUCCESS)
        return;
    DWORD len = (DWORD)(outsz - 1);
    if (RegQueryValueExA(hkey, "ProcessorNameString", NULL, NULL,
                          (LPBYTE)out, &len) != ERROR_SUCCESS)
        strncpy(out, "unknown", outsz - 1);
    out[outsz - 1] = '\0';
    RegCloseKey(hkey);
    cpu_model_trim(out);
}

static double detect_ram_gib(void) {
    MEMORYSTATUSEX ms;
    ms.dwLength = sizeof(ms);
    if (!GlobalMemoryStatusEx(&ms)) return -1.0;
    return (double)ms.ullTotalPhys / (double)GB;
}
#else
static void detect_cpu_model(char *out, size_t outsz) {
    FILE *f = fopen("/proc/cpuinfo", "r");
    strncpy(out, "unknown", outsz - 1);
    out[outsz - 1] = '\0';
    if (!f) return;
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, "model name", 10) == 0) {
            char *colon = strchr(line, ':');
            if (colon) {
                strncpy(out, colon + 1, outsz - 1);
                out[outsz - 1] = '\0';
                cpu_model_trim(out);
            }
            break;
        }
    }
    fclose(f);
}

static double detect_ram_gib(void) {
    long pages = sysconf(_SC_PHYS_PAGES);
    long page_size = sysconf(_SC_PAGE_SIZE);
    if (pages <= 0 || page_size <= 0) return -1.0;
    return (double)pages * (double)page_size / (double)GB;
}
#endif

/* ─── Timer ──────────────────────────────────────────────────────── */
#ifdef _WIN32
/* QueryPerformanceCounter() is Windows' equivalent of CLOCK_MONOTONIC -
 * monotonic, unaffected by system time changes. The frequency is
 * queried once (doesn't change at runtime) and cached. */
static inline uint64_t ns_now(void) {
    static LARGE_INTEGER freq = {0};
    static int have_freq = 0;
    if (!have_freq) { QueryPerformanceFrequency(&freq); have_freq = 1; }
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return (uint64_t)((double)now.QuadPart / (double)freq.QuadPart * 1e9);
}
#else
static inline uint64_t ns_now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + ts.tv_nsec;
}
#endif

/* ─── Large-page memory allocation (since 0.7.0) ──────────────────────
 *
 * The Windows latency curve of the 9950X3D already bent upward at
 * 16 MiB, even though the L3 is 96 MiB - Zen5 has 4096 L2 TLB entries,
 * times a 4 KiB page size gives exactly 16 MiB of coverage. Beyond
 * that, every access additionally incurs a page walk, which gets more
 * expensive the further the page tables themselves fall out of cache.
 * What was actually being measured was thus not the L3 but the TLB:
 * 26.7 ns L3 latency versus 11.1 ns under Linux, 79.4 versus 64.0 ns
 * for DRAM - on the same hardware.
 *
 * Linux works around this automatically with Transparent Huge Pages (2 MiB);
 * 4096 entries thus cover 8 GiB, and the curve stays flat up to the
 * real L3 boundary. Windows needs MEM_LARGE_PAGES for this, which
 * requires the SeLockMemoryPrivilege privilege ("Lock pages in
 * memory" user right plus admin rights; RAMmler offers to assign the
 * right itself, see win_lock_pages_setup()).
 *
 * The fallback is not an edge case: MEM_LARGE_PAGES fails even with
 * the privilege granted once physical memory is too fragmented, which
 * happens regularly after longer uptime. That's why the mode actually
 * achieved is reported instead of assumed - without this line, a
 * screenshot showing 26.7 ns L3 latency can't be told apart from a
 * real hardware problem. */
typedef enum { PAGE_UNKNOWN = 0, PAGE_SMALL, PAGE_LARGE } PageMode;
static PageMode g_page_mode = PAGE_UNKNOWN;
static char     g_page_note[128] = "";
/* Measured share of large pages in percent, -1 = not determined.
 * Only filled in under Linux: Windows gets either a region made
 * entirely of large pages or none at all, an in-between value doesn't
 * exist there. */
static int      g_page_thp_pct = -1;
/* Result of the most recent mem_alloc(): 1 = large pages, 0 = fallback
 * to 4-KiB pages, -1 = not known at allocation time (Linux, where the
 * kernel only decides when the pages are faulted in). Read right after
 * the call by whoever needs the mode of ONE buffer rather than the
 * process-wide g_page_mode - the latency block, see lat_block_init(). */
static int      g_alloc_large = -1;
#ifndef _WIN32
/* Bytes of the latency block that sit on large pages (Linux). The
 * block is faulted in before any other buffer exists, so at that
 * moment smaps_rollup describes it alone; page_mode_verify() subtracts
 * this share again when it later rates the bandwidth buffers. */
static unsigned long long g_lat_thp_bytes = 0;
/* Large-page bytes the process already held when the run started
 * (page_state_reset()). smaps_rollup counts the whole process, and
 * after an earlier run in the same process that includes leftovers
 * such as cached thread stacks - both ratings below count only what
 * this run added on top. */
static unsigned long long g_thp_base = 0;
#endif

#ifdef _WIN32
static int g_large_ready = -1;   /* -1 = not attempted yet */

/* Request SeLockMemoryPrivilege. Success only means the privilege was
 * enabled in the token - whether MEM_LARGE_PAGES is then actually
 * honored is decided only by VirtualAlloc(). */
static int win_enable_lock_pages(void) {
    HANDLE tok = NULL;
    TOKEN_PRIVILEGES tp;
    if (!OpenProcessToken(GetCurrentProcess(),
                          TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &tok))
        return 0;
    if (!LookupPrivilegeValue(NULL, SE_LOCK_MEMORY_NAME, &tp.Privileges[0].Luid)) {
        CloseHandle(tok);
        return 0;
    }
    tp.PrivilegeCount = 1;
    tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
    BOOL ok = AdjustTokenPrivileges(tok, FALSE, &tp, sizeof(tp), NULL, NULL);
    /* AdjustTokenPrivileges reports success even when the privilege
     * wasn't assigned at all - the real status is in GetLastError. */
    DWORD err = GetLastError();
    CloseHandle(tok);
    return (ok && err == ERROR_SUCCESS);
}

/* The privilege only exists in the token if the account holds the user
 * right "Lock pages in memory" - admin rights alone don't include it,
 * and nobody sets a policy in secpol.msc before running a benchmark
 * (Windows Home has no secpol.msc at all). Running elevated anyway (the
 * manifest), RAMmler can assign the right to its own account through
 * the LSA, after asking. Windows builds a token's privileges at logon,
 * so the right takes effect only after signing out and back in once;
 * until then the account holds it but the token doesn't (PENDING).
 * Borrowing a SYSTEM token instead would skip the sign-out, but that is
 * exactly what malware does and what virus scanners look for.
 * Only the account's own entry is checked: a right held through a
 * group (e.g. Administrators) and not yet active reads as MISSING, and
 * assigning it to the account once more does no harm. */
typedef enum {
    LOCKP_UNKNOWN = 0,  /* LSA not reachable (not elevated) */
    LOCKP_ACTIVE,       /* privilege enabled in the token */
    LOCKP_PENDING,      /* assigned to the account, active after sign-in */
    LOCKP_MISSING       /* not assigned */
} LockPagesState;
static LockPagesState g_lockp = LOCKP_UNKNOWN;

static WCHAR g_lockp_name[] = L"SeLockMemoryPrivilege";

/* SID of the account the process runs as, copied into buf. With UAC
 * over-the-shoulder elevation that is the admin account that confirmed
 * the prompt - the one whose token the elevated RAMmler gets. */
static PSID win_process_user_sid(BYTE *buf, DWORD bufsz) {
    HANDLE tok = NULL;
    union { TOKEN_USER tu; BYTE raw[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE]; } u;
    DWORD len = 0;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok))
        return NULL;
    BOOL ok = GetTokenInformation(tok, TokenUser, &u, sizeof(u), &len);
    CloseHandle(tok);
    if (!ok || !CopySid(bufsz, (PSID)buf, u.tu.User.Sid))
        return NULL;
    return (PSID)buf;
}

/* grant = 0 only looks: PENDING if the account holds the right,
 * MISSING if not. grant = 1 assigns it: PENDING on success. UNKNOWN
 * (with the Windows error in *err) if the LSA can't be reached. */
static LockPagesState win_lock_pages_account(int grant, DWORD *err) {
    BYTE sidbuf[SECURITY_MAX_SID_SIZE];
    PSID sid = win_process_user_sid(sidbuf, sizeof(sidbuf));
    *err = 0;
    if (!sid) { *err = GetLastError(); return LOCKP_UNKNOWN; }

    LSA_OBJECT_ATTRIBUTES oa;
    LSA_HANDLE pol = NULL;
    memset(&oa, 0, sizeof(oa));
    NTSTATUS st = LsaOpenPolicy(NULL, &oa,
                                POLICY_LOOKUP_NAMES | POLICY_CREATE_ACCOUNT, &pol);
    if (st != 0) { *err = LsaNtStatusToWinError(st); return LOCKP_UNKNOWN; }

    LSA_UNICODE_STRING right;
    right.Buffer        = g_lockp_name;
    right.Length        = (USHORT)(sizeof(g_lockp_name) - sizeof(WCHAR));
    right.MaximumLength = (USHORT)sizeof(g_lockp_name);

    LockPagesState res = LOCKP_MISSING;
    if (grant) {
        st = LsaAddAccountRights(pol, sid, &right, 1);
        if (st == 0) res = LOCKP_PENDING;
        else { *err = LsaNtStatusToWinError(st); res = LOCKP_UNKNOWN; }
    } else {
        PLSA_UNICODE_STRING rights = NULL;
        ULONG n = 0;
        /* An account without any rights has no LSA entry at all and
         * reports STATUS_OBJECT_NAME_NOT_FOUND - that is MISSING too. */
        if (LsaEnumerateAccountRights(pol, sid, &rights, &n) == 0) {
            for (ULONG i = 0; i < n; i++)
                if (rights[i].Length == right.Length &&
                    memcmp(rights[i].Buffer, right.Buffer, right.Length) == 0)
                    res = LOCKP_PENDING;
            LsaFreeMemory(rights);
        }
    }
    LsaClose(pol);
    return res;
}

/* Called once at startup, before any buffer exists. Interactive starts
 * (no -y) offer to assign the right; -y runs never change the system
 * and only report the state in the Pages line. The confirmation waits
 * for Enter, because the menu clears the screen right afterwards. */
static void win_lock_pages_setup(int interactive) {
    g_large_ready = win_enable_lock_pages();
    if (g_large_ready) { g_lockp = LOCKP_ACTIVE; return; }

    DWORD err;
    g_lockp = win_lock_pages_account(0, &err);
    if (g_lockp != LOCKP_MISSING || !interactive) return;

    char line[64];
    printf("\n" YELLOW "  Large pages are off." RESET
           " This account lacks the Windows user right\n"
           "  \"Lock pages in memory\". Without large pages, latencies above about\n"
           "  16 MiB also measure TLB misses, and the score comes out too low.\n\n"
           "  RAMmler can assign the right to this account now. It takes effect\n"
           "  after signing out and back in once (or a restart).\n\n"
           "  Assign \"Lock pages in memory\" now? [Y/n] ");
    fflush(stdout);
    if (!fgets(line, sizeof(line), stdin)) { printf("\n"); return; }   /* EOF */
    const char *p = line;
    while (*p == ' ' || *p == '\t') p++;
    if (!(*p == '\n' || *p == '\r' || *p == '\0' || *p == 'y' || *p == 'Y'))
        return;

    g_lockp = win_lock_pages_account(1, &err);
    if (g_lockp == LOCKP_PENDING)
        printf("\n" GREEN "  Assigned." RESET " Sign out and back in once (or restart), then large\n"
               "  pages are available. Until then RAMmler runs on 4 KiB pages.\n");
    else
        printf("\n" RED "  Could not assign the right (error %lu)." RESET " Assign it manually:\n"
               "  secpol.msc > Local Policies > User Rights Assignment >\n"
               "  Lock pages in memory.\n", (unsigned long)err);
    printf(GRAY "\n  Press Enter to continue..." RESET);
    fflush(stdout);
    if (!fgets(line, sizeof(line), stdin)) printf("\n");
}

static void *mem_alloc(size_t bytes) {
    if (g_large_ready < 0)
        g_large_ready = win_enable_lock_pages();
    /* Checked on every call, not just the first: page_state_reset()
     * clears the note before each run, the missing privilege stays. */
    if (!g_large_ready && g_page_note[0] == '\0')
        snprintf(g_page_note, sizeof(g_page_note), "%s",
                 g_lockp == LOCKP_PENDING
                 ? "right assigned - sign out and in once"
                 : g_lockp == LOCKP_MISSING
                 ? "\"Lock pages in memory\" missing, start without -y"
                 : "large pages need admin + \"Lock pages in memory\"");
    if (g_large_ready) {
        SIZE_T lp = GetLargePageMinimum();
        if (lp > 0) {
            size_t rounded = ((bytes + lp - 1) / lp) * lp;
            void *p = VirtualAlloc(NULL, rounded,
                                   MEM_COMMIT | MEM_RESERVE | MEM_LARGE_PAGES,
                                   PAGE_READWRITE);
            if (p) {
                if (g_page_mode != PAGE_SMALL) g_page_mode = PAGE_LARGE;
                g_alloc_large = 1;
                return p;
            }
            snprintf(g_page_note, sizeof(g_page_note),
                     "alloc failed (fragmented?) - restart helps");
        }
    }
    /* A single fallback is enough to set the mode to "small": the
     * latency curve then runs over 4-KiB pages, regardless of how the
     * other buffers were allocated. */
    g_page_mode = PAGE_SMALL;
    g_alloc_large = 0;
    return VirtualAlloc(NULL, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
}

static void mem_free(void *p, size_t bytes) {
    (void)bytes;
    if (p) VirtualFree(p, 0, MEM_RELEASE);
}
#else
/* Linux: 2-MiB alignment plus an explicit madvise(MADV_HUGEPAGE)
 * instead of relying on the distro's THP defaults - with
 * /sys/kernel/mm/transparent_hugepage/enabled = "madvise" (Debian and
 * Ubuntu default), you get no large pages at all without the call.
 * Whether the kernel actually grants them is checked by
 * page_mode_verify() after the buffers are filled. */
static void *mem_alloc(size_t bytes) {
    void *p = NULL;
    size_t align = 2*MB;
    size_t rounded = ((bytes + align - 1) / align) * align;
    if (posix_memalign(&p, align, rounded) != 0) {
        p = malloc(bytes);          /* e.g. when 2-MiB alignment fails */
        if (p) g_page_mode = PAGE_SMALL;
        return p;
    }
#ifdef MADV_HUGEPAGE
    if (madvise(p, rounded, MADV_HUGEPAGE) != 0 && g_page_note[0] == '\0')
        snprintf(g_page_note, sizeof(g_page_note), "madvise(MADV_HUGEPAGE) rejected");
#endif
    return p;
}

static void mem_free(void *p, size_t bytes) {
    (void)bytes;
    free(p);
}
#endif

/* Determines the page mode actually achieved. Under Windows it's
 * already known after mem_alloc(); under Linux the kernel only decides
 * whether a region gets large pages when the pages are faulted in -
 * so this checks against smaps_rollup after the buffers are filled.
 *
 * Since 0.7.1 the SHARE of large pages is measured and reported, not
 * just a yes/no. Reason: THP isn't a switch but a quota. If it only
 * covers part of the buffer, the hardware prefetcher breaks off at
 * every remaining 4-KiB boundary - this noticeably hits sequential
 * measurements at L2/L3 sizes. A line that reports "large pages" at
 * 60% coverage would thus hide exactly the cause of a sequential dip.
 *
 * Latency depends on the page mode just as much, through the TLB
 * instead of the prefetcher: measured with a latency buffer forced
 * onto 4-KiB pages, L2 latency rose by 23-34%, L3 latency by 41-85%
 * and DRAM latency by 12-21% (9800X3D and 14900KF). Up to 0.8.6 the
 * latency buffer was a separate allocation whose page mode this
 * function never saw - the header could read "100% THP" while the
 * latency ran on small pages. Since 0.9.0 the latency block is rated
 * on its own, see lat_block_init().
 *
 * Threshold of 90% instead of the 50% used up to 0.7.0: the intent is
 * "practically complete". Anything below that is a mixed state whose
 * measurements aren't comparable to a cleanly backed run - the
 * percentage is printed alongside either way. */
#ifndef _WIN32
/* Bytes of the whole process currently backed by transparent huge
 * pages, or -1 if smaps_rollup can't be read. */
static long long thp_bytes_now(void) {
    FILE *f = fopen("/proc/self/smaps_rollup", "r");
    if (!f) return -1;
    char line[256];
    unsigned long long huge_kb = 0;
    int found = 0;
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, "AnonHugePages:", 14) == 0) {
            if (sscanf(line + 14, "%llu", &huge_kb) == 1) found = 1;
            break;
        }
    }
    fclose(f);
    return found ? (long long)(huge_kb * 1024ULL) : -1;
}
#endif

static void page_mode_verify(size_t expect_bytes) {
#ifdef _WIN32
    (void)expect_bytes;
    if (g_page_mode == PAGE_UNKNOWN) g_page_mode = PAGE_SMALL;
#else
    if (g_page_mode == PAGE_SMALL) return;
    if (expect_bytes == 0) return;   /* no reference size, no verdict */
    long long now = thp_bytes_now();
    if (now < 0) { g_page_mode = PAGE_UNKNOWN; return; }

    /* The latency block was rated separately and must not count toward
     * the buffers rated here. Capped at 100%: smaps_rollup counts the
     * ENTIRE process, including THP-backed thread stacks - the ratio
     * can therefore run slightly past the buffer size. */
    unsigned long long huge_b = (unsigned long long)now;
    unsigned long long other  = g_thp_base + g_lat_thp_bytes;
    huge_b = (huge_b > other) ? huge_b - other : 0;
    unsigned long long pct = huge_b * 100ULL / (unsigned long long)expect_bytes;
    if (pct > 100) pct = 100;
    g_page_thp_pct = (int)pct;

    if (pct >= 90) {
        g_page_mode = PAGE_LARGE;
    } else {
        g_page_mode = PAGE_SMALL;
        if (g_page_note[0] == '\0') {
            if (pct == 0)
                snprintf(g_page_note, sizeof(g_page_note),
                         "THP not granted - check "
                         "/sys/kernel/mm/transparent_hugepage/enabled");
            else
                snprintf(g_page_note, sizeof(g_page_note),
                         "partial THP - reduced TLB coverage");
        }
    }
#endif
}

/* Forgets the page mode of the previous run before the next one -
 * the program returns to the menu after a run instead of exiting.
 * Without it a single 4-KiB fallback would stick for the
 * rest of the process (g_page_mode = PAGE_SMALL is never overwritten,
 * the note is only ever set while empty), and the menu would show the
 * old run's pages instead of "pending". All buffers of the previous
 * run are freed at this point. */
static void page_state_reset(void) {
    g_page_mode    = PAGE_UNKNOWN;
    g_page_thp_pct = -1;
    g_page_note[0] = '\0';
#ifndef _WIN32
    g_lat_thp_bytes = 0;
    long long now = thp_bytes_now();
    g_thp_base = (now > 0) ? (unsigned long long)now : 0;
#endif
}

/* The percentage is printed as soon as it's available - even in the
 * PAGE_LARGE case, so "98%" stays distinguishable from "100%". */
/* Frequency governor (Linux). Lives in the system block because it
 * directly determines the spread of the short bandwidth measurements:
 * under "powersave"/"schedutil" the result depends on how fast the
 * cores ramp up after an idle phase, under "performance" it doesn't.
 * Two runs with different governors aren't comparable - without this
 * line that isn't visible from the result. Windows has no direct
 * equivalent, so the line stays empty there. */
static void detect_governor(char *out, size_t n) {
    out[0] = '\0';
#ifndef _WIN32
    FILE *f = fopen("/sys/devices/system/cpu/cpu0/cpufreq/scaling_governor", "r");
    if (!f) return;
    if (fgets(out, (int)n, f)) {
        size_t l = strlen(out);
        while (l > 0 && (out[l-1] == '\n' || out[l-1] == ' ')) out[--l] = '\0';
    }
    fclose(f);
#else
    (void)n;
#endif
}

static const char *page_mode_str(void) {
    static char buf[64];
    const char *base;
    switch (g_page_mode) {
        case PAGE_LARGE: base = "2 MiB large pages"; break;
        case PAGE_SMALL: base = "4 KiB pages";       break;
        default:         return "unknown";
    }
    if (g_page_thp_pct >= 0) {
        snprintf(buf, sizeof(buf), "%s (%d%% THP)", base, g_page_thp_pct);
        return buf;
    }
    return base;
}

/* ─── PRNG for permutations ──────────────────────────────────────────
 * splitmix64: fast, well distributed, no global state - so multiple
 * threads can build their own chains at the same time. Replaces
 * rand(), whose RAND_MAX is platform-dependent (glibc 2^31-1, MinGW
 * 32767) and whose state is global. */
static inline uint64_t sm64(uint64_t *s) {
    uint64_t z = (*s += 0x9E3779B97F4A7C15ULL);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
}
/* Uniformly distributed over [0, n) without division (Lemire fastrange). */
static inline uint64_t sm64_below(uint64_t *s, uint64_t n) {
    return (uint64_t)(((__uint128_t)sm64(s) * (__uint128_t)n) >> 64);
}

/* ─── Separator ──────────────────────────────────────────────────── */
static void sep(int style, int w) {
    const char *seg = (style == 1) ? "\xe2\x95\x90" : "\xe2\x94\x80";
    printf(GRAY);
    for (int i = 0; i < w; i++) fputs(seg, stdout);
    printf(RESET "\n");
}

/* ─── Sequential Benchmarks ──────────────────────────────────────── */

/*
 * Median over N_RUNS individual runs. The first run serves as a warmup
 * (faulting in pages, filling the TLB) and isn't counted. For small
 * buffers (< 4 MiB) more repetitions are done to keep the measurement
 * stable.
 */
/* Number of measurement runs depending on buffer size:
 * Small → many runs (cache noise is high, a single run is < 1 ms)
 * Large → few runs (stable by nature, a single run takes a long time) */
/* Number of measurement windows per point. Significantly higher since
 * 0.7.2 (11/9/7 instead of 9/5/3): with 10-ms windows, an extra window
 * costs little, and the median gets more robust against outliers with
 * every additional sample. Fewer windows at the largest sizes, because
 * there a single pass already takes double-digit milliseconds and the
 * window length is determined by the pass duration anyway. */
/* Since 0.7.5, run_plan() determines the window count ONCE for the
 * whole measurement point (from the largest sub-task) and passes it to
 * all threads via g_bench_runs, instead of letting each thread derive
 * it from its own sub-size. Reason: the quality metric has since been
 * computed over the THREAD AGGREGATE per window, and that requires all
 * threads to have the same number of windows. SEQ_MAX_RUNS is the
 * upper bound and limits the row length of g_bench_win. */
#define SEQ_MAX_RUNS 11
static int seq_runs_for(size_t size) {
    if (size <=   4*MB) return SEQ_MAX_RUNS;
    if (size <= 256*MB) return 9;
    return 7;
}

static int cmp_double(const void *a, const void *b) {
    double da = *(const double *)a, db = *(const double *)b;
    return (da > db) - (da < db);
}

/* Target window per measured run: at least 20 microseconds. For very
 * small buffers (e.g. 8 KiB) a single pass takes only a few tens of
 * nanoseconds - the same order of magnitude as the overhead of ns_now()
 * itself (two clock_gettime() calls plus loop setup). The measurement
 * would then be measuring timer overhead instead of actual bandwidth -
 * symptom: Read/Write/Copy return exactly the same value despite
 * completely different code paths (at 8 KiB all three come out to
 * exactly 163,840 GB/s = exactly 50ns rounded). Fix: batch multiple
 * passes per time window until the window is well above the overhead -
 * the same underlying principle as the deadline-based measurement in
 * the random benchmarks, just pass-batched instead of time-driven. */
/*
 * ─── Measurement windows of the sequential kernels (overhauled since 0.7.2) ──
 *
 * Up to 0.7.1, a repeat factor was calibrated until ONE window reached
 * 20 us, and the median of several such windows was formed from that.
 * The complete measurement of a point thus took around 220 us - and
 * was therefore dependent on two effects that have nothing to do with
 * memory:
 *
 * 1. CLOCK RAMP. On the 9950X3D, the same L2 row delivered 2817 GB/s in
 *    the Sequential-Only run and 1729 GB/s in the All-Tests run -
 *    reproduced across two runs each, at 100% THP and identical
 *    hardware. A Sequential-Only run started immediately after a
 *    3.5-minute full-load run again delivered 2770 GB/s, ruling out
 *    thermal throttling. The cause was the order in the summary block
 *    (seq -> rnd -> lat per level): before the sequential measurement
 *    of a level,
 *    the 1.5 s long, SINGLE-THREADED latency measurement of the level
 *    below ran, during which 15 of 16 cores clocked down. The
 *    subsequent 220-us measurement thus fell entirely within the boost
 *    ramp. Consistent with that, L1 was unaffected (the all-core sweep
 *    had just run before it), so was DRAM (bandwidth- rather than
 *    clock-limited), and within a level Read was hit hardest because
 *    it's measured first.
 *
 * 2. THREAD DRIFT. The start barrier aligned the beginning, but the
 *    subsequent calibration took a different amount of time per
 *    thread. With 20-us windows, a small amount of drift was enough
 *    for threads to measure their windows at different times - the sum
 *    was then not an aggregate bandwidth achieved simultaneously.
 *
 * Since 0.7.2, therefore:
 *   - An unmeasured, adaptive warmup per measurement point that brings
 *     the cores to stable clock speed AND warms the cache. It ends as
 *     soon as throughput stops improving over several blocks.
 *   - Then ONE synchronization of all threads (bench_sync); only then
 *     do the measurement windows begin. Deliberately exactly one call
 *     per thread and measurement point: the number of barrier passes
 *     must be identical for all threads, otherwise the run hangs.
 *   - Measurement windows over a fixed wall-clock duration
 *     (SEQ_WINDOW_NS) instead of a repeat factor. The passes actually
 *     completed are counted.
 *
 *     10 ms is deliberately chosen and not more. Timer interrupts occur
 *     at a fixed RATE, so their cost share is independent of window
 *     length - what changes is the variance: at 20 us a window either
 *     catches a tick or doesn't, which swings binarily between 0 and
 *     roughly 15%. At 10 ms every window contains ~10 ticks (HZ=1000),
 *     ~530 DRAM refresh intervals (tREFI 18.75 us), and ~10 periods of
 *     the power control loop - all three are thereby averaged out, and
 *     tick-related spread comes down to about +-0.1%. Longer windows
 *     no longer improve this meaningfully but cost runtime, which - on
 *     a fixed budget - is better spent on MORE windows: the median
 *     filters outliers better the more samples it sees.
 *   - The batch size between two clock reads is determined during the
 *     warmup (SEQ_BATCH_NS), so that clock_gettime() doesn't itself
 *     become the measured object for tiny buffers: an L1 pass takes
 *     under a microsecond, a timer call about 25 ns.
 */
#define MAX_THREADS     256      /* upper bound for -t and menu item [11] */
/* The warmup runs adaptively: it ends as soon as throughput stops
 * improving over several blocks - i.e. once the cores have reached
 * their target clock and the cache is warm. A FIXED value would either
 * be too short or wasteful, because the ramp duration depends on who
 * is controlling the frequency: under amd-pstate in active mode the
 * hardware regulates autonomously and is up within a few milliseconds;
 * under schedutil in passive mode the frequency follows the
 * scheduler's PELT load signal - which has a half-life of 32 ms, so
 * starting from idle it only reaches about 75% after ~64 ms. MIN
 * covers the fast case, MAX bounds the slow one. */
#define SEQ_WARMUP_MIN_NS   5000000ULL   /* lower bound, always waited out */
#define SEQ_WARMUP_MAX_NS 100000000ULL   /* upper bound, in case it never stabilizes */
#define SEQ_WARMUP_STABLE          3     /* blocks without improvement */
/* Tolerance 1/20 = 5%. Deliberately not tighter: the effect to be
 * detected - the boost ramp - is a factor of 1.5 to 2, not 2%. A
 * tighter bound, on the other hand, is never met by normal measurement
 * jitter, and the warmup then hits the upper bound at EVERY
 * measurement point (measured in a noisy VM: 37 of 56 warmups at 2%
 * tolerance). */
#define SEQ_WARMUP_TOL_DIV        20
#define SEQ_WINDOW_NS   10000000ULL  /* 10 ms per measurement window */
#define SEQ_BATCH_NS      200000ULL   /* amortize clock reads */
#define SEQ_MAX_BATCH     (1U << 22)  /* safety net against overflow */

/* ─── Start barrier ──────────────────────────────────────────────────
 *
 * Up to v5.2, each thread started measuring as soon as it was created.
 * But pthread_create() costs around 30 us per thread; with 32 threads,
 * almost 1 ms passes before the last one is running - while a thread
 * at small test sizes measures for only ~220 us (calibration plus nine
 * measurement windows). So the early-created threads were done before
 * the late ones even started: each one effectively measured without
 * contention, and the sum of the individual values was not an
 * aggregate bandwidth but a sum of single-core peak values. The
 * methodology comment above ("each thread already measures under full
 * load from the others") simply didn't hold for the small sizes.
 *
 * This only became visible through the reps fix in v5.2: since threads
 * have run longer since then, they overlap more, and the values at
 * small sizes dropped noticeably under Linux (SeqWrite at 1 MiB from
 * 8397 to 3434 GB/s). Under Windows, where thread creation is more
 * expensive, the old behavior largely persisted - which drove the
 * platforms further apart instead of aligning them.
 *
 * A custom spin barrier instead of pthread_barrier_t: the latter is
 * optional in the POSIX standard (_POSIX_BARRIERS) and can't readily
 * be assumed under MinGW. A spin also has less wake-up jitter at the
 * start point than a futex-based variant - exactly where simultaneous
 * start matters. The waiting threads keep their cores active while
 * doing so, which also takes care of ramping up clocks before the
 * measurement. */
/* Reusable since 0.7.2 (a generation counter instead of a plain
 * counter): TWO passes per measurement point are needed - one at
 * thread start, one after the clock warmup, before the measurement
 * windows begin. The last thread to arrive resets the counter and
 * increments the generation; waiting threads only leave the barrier
 * once they see the generation change. A thread can't "lap" the
 * barrier this way, because it can't get out at all without a
 * generation change. */
typedef struct { volatile int arrived; volatile int gen; int target; } StartBarrier;

static void barrier_wait(StartBarrier *b) {
    if (!b || b->target <= 1) return;
    int g = __atomic_load_n(&b->gen, __ATOMIC_ACQUIRE);
    if (__atomic_add_fetch(&b->arrived, 1, __ATOMIC_SEQ_CST) == b->target) {
        __atomic_store_n(&b->arrived, 0, __ATOMIC_RELAXED);
        __atomic_add_fetch(&b->gen, 1, __ATOMIC_SEQ_CST);
        return;
    }
    /* A pure spin, with -t far above the core count, would depend on
     * the scheduler preemptively giving every thread a turn. It does
     * do that (tested: 32 threads on one core run through cleanly),
     * but after a generous spin budget, yielding costs nothing extra
     * and makes the case independent of scheduler behavior. In the
     * normal case - thread count equal to core count - all threads
     * have long since arrived before the budget is used up, so the
     * start alignment stays jitter-free. */
    unsigned long spins = 0;
    while (__atomic_load_n(&b->gen, __ATOMIC_ACQUIRE) == g) {
        __builtin_ia32_pause();
        if (++spins >= 200000UL) {
            spins = 0;
#ifdef _WIN32
            SwitchToThread();
#else
            sched_yield();
#endif
        }
    }
}

/* Barrier of the currently running work plan. A file-scope variable
 * instead of a parameter threaded through every kernel signature: the
 * measurements run strictly sequentially, so at most one plan is ever
 * active. run_plan() sets the pointer before creating the threads and
 * clears it after the join; in the single-threaded special case it
 * stays NULL and bench_sync() is a no-op. */
static StartBarrier *g_bench_bar = NULL;
static void bench_sync(void) { barrier_wait(g_bench_bar); }

/* ─── Trailing load (since 0.7.3) ────────────────────────────────────
 *
 * Since 0.7.2 the threads started synchronously (bench_sync), but
 * stopped individually: whoever finished last measured its final
 * windows under diminishing contention - in the extreme case alone.
 * The offset arises on its own, because a window only ends after the
 * next COMPLETE batch, and the batch is calibrated separately per
 * thread: if a pass falls just under the window length, the pass count
 * per window flips between 1 and 2, and the offset amounts to a whole
 * window. Summed over nine windows that adds up to almost 100 ms.
 *
 * It was measurable from the fact that the outliers landed almost
 * exclusively in the LAST window (351 of 369 cases at 16 threads) and
 * their factor scaled with thread count (max. 3.8x at 4, max. 12.1x at
 * 16 threads). On real hardware there's the added effect that a thread
 * running alone doesn't just get more bandwidth but changes level:
 * what overflows L3 with sixteen threads fits in L2 alone - hence
 * factors beyond the thread count.
 *
 * The median filtered this out, the quality metric didn't; as a
 * result it reported four-digit values on every machine.
 *
 * Solution: a thread that has finished its windows reports done and
 * keeps running UNMEASURED until all are done - this keeps the load
 * constant over the entire measurement. Deliberately NO barrier per
 * window: the number of barrier passes would then have to be identical
 * across all threads, which isn't guaranteed with window counts
 * derived from the per-thread size (seq_runs_for(), the remainder task
 * in plan_split()) - and a waiting thread generates no memory load,
 * which would just shift the contention problem again. */
typedef struct { volatile int arrived; volatile int target; } DoneCount;
static DoneCount *g_bench_done = NULL;

static void bench_done_mark(void) {
    if (g_bench_done)
        __atomic_add_fetch(&g_bench_done->arrived, 1, __ATOMIC_SEQ_CST);
}
static int bench_done_all(void) {
    return !g_bench_done ||
           __atomic_load_n(&g_bench_done->arrived, __ATOMIC_ACQUIRE) >=
           __atomic_load_n(&g_bench_done->target,  __ATOMIC_RELAXED);
}

/* ─── Per-window log per measurement point (since 0.7.5) ──────────────
 *
 * Each thread stores its window values in its own row; after the join,
 * run_plan() forms the per-window aggregate from that (sum across
 * threads) and only then evaluates it. The reason is explained at
 * bench_note_spread().
 *
 * g_bench_slot is thread-local because the kernel signatures (buf,
 * size) have no room for a thread number and are only reached via
 * run_plan(); g_bench_win_n counts how many threads have actually
 * stored data - the random kernels measure without windows and
 * contribute nothing, so their point is automatically skipped. */
#define SEQ_MAX_THREAD_ROWS  MAX_THREADS
static double g_bench_win[SEQ_MAX_THREAD_ROWS][SEQ_MAX_RUNS];
static volatile int g_bench_win_n = 0;
static int g_bench_runs = 0;
static __thread int g_bench_slot = 0;

static void bench_win_publish(const double *vals, int n) {
    int slot = g_bench_slot;
    if (slot < 0 || slot >= SEQ_MAX_THREAD_ROWS) return;
    if (n > SEQ_MAX_RUNS) n = SEQ_MAX_RUNS;
    for (int i = 0; i < n; i++) g_bench_win[slot][i] = vals[i];
    __atomic_add_fetch(&g_bench_win_n, 1, __ATOMIC_RELEASE);
}

/* Relative spread of the measurement windows of a point. A high value
 * means throughput wasn't constant during the measurement - i.e.
 * external load, clock changes, or thermal effects were in play.
 * Reported at the end so a noisy run isn't mistaken for a trustworthy
 * result.
 *
 * Since 0.7.3 this is the INTERQUARTILE RANGE (q3-q1) instead of the
 * spread (max-min). The full range is determined by a single window,
 * while the reported value is the median and is meant to be robust
 * against exactly that - the quality metric thus contradicted the very
 * number it was evaluating, and was unbounded above (measured: 6563%
 * on a freshly started, idle 9800X3D, 24% in the same run with -t 1).
 * The interquartile range describes the middle half of the windows and
 * stays unaffected by individual outliers.
 *
 * Since 0.7.5 it evaluates the THREAD AGGREGATE per window instead of
 * the windows of a single thread - the same mistake as in 0.7.3, one
 * level up: the SUM across all threads is what's reported, but a
 * single summand is what was being evaluated. At measurement points
 * near cache capacity, threads compete for cache space and swap roles
 * repeatedly during the measurement: one thread runs cache-resident
 * for one window, out of DRAM the next. The sum stays constant because
 * the bottleneck is shared - the individual thread varies by a factor
 * of 5 (measured for Sequential Copy @ 64 MiB, 9800X3D: individual
 * threads 9 to 53 GB/s, aggregate over the whole measurement 480 to
 * 550 GB/s). The old metric reported 382% for that, the new one 7%;
 * across all 74 measurement points of a run, the maximum dropped from
 * 382 to 31%, the median from 18 to 1%.
 *
 * Since 0.7.5 the TYPICAL point (median over all measurement points of
 * the run) is reported, no longer the worst. The maximum is an extreme
 * value statistic over roughly 75 measurement points and is dominated
 * by the one or two points just above L3 capacity, which are
 * physically bistable - on an idle machine it varied between 16 and
 * 60% over ten runs, no different from runs UNDER external load
 * (23 to 29%). The median separates the two cleanly: 1% idle versus
 * 3% (stress-ng, 4 CPU + 4 VM workers) and 4% (16 CPU + 8 VM). The
 * maximum is still kept, along with its location, but as a pointer to
 * the affected point, not as the run's quality metric.
 *
 * What this metric does NOT see: uniform external load. It lowers the
 * level without making the windows more unequal among themselves - no
 * spread metric can detect that. The governor note and comparing the
 * values themselves are responsible for that instead.
 *
 * The location comes from g_cur_label, which progress() fills before
 * every measurement point. Since 0.7.5 all bookkeeping runs in the
 * main thread after the join (bench_rate_spread() is only called from
 * run_plan()), so it's done without atomics and without the earlier
 * detour through spread_snapshot()/spread_label_if_new(). */
#define SPREAD_MAX_POINTS 512
/* Threshold for the stability warning. Measured on an idle 9800X3D:
 * median 1% across four runs, 3% under stress-ng with 4 CPU and 4 VM
 * workers, 4% with 16+8. 5% deliberately leaves the idle case plenty
 * of margin - a warning that shows up regularly on quiet machines gets
 * ignored and is therefore worthless. */
#define SPREAD_WARN_PCT 5
static int  g_spread_pct[SPREAD_MAX_POINTS];
static int  g_spread_n       = 0;
static int  g_spread_max_pct = 0;
static char g_spread_where[64] = "";
static char g_cur_label[64]    = "";

static void bench_note_spread(const double *sorted, int n) {
    if (n < 5) return;
    double med = sorted[n/2];
    if (med <= 0) return;
    /* k = n/4 hits the quartiles for every window count that occurs:
     * n=11 -> [2],[8]   n=9 -> [2],[6]   n=7 -> [1],[5]. */
    int k = n / 4;
    int pct = (int)((sorted[n-1-k] - sorted[k]) / med * 100.0 + 0.5);
    if (g_spread_n < SPREAD_MAX_POINTS) g_spread_pct[g_spread_n++] = pct;
    if (pct > g_spread_max_pct) {
        g_spread_max_pct = pct;
        snprintf(g_spread_where, sizeof(g_spread_where), "%s", g_cur_label);
    }
}

/* Resets the spread bookkeeping for a new run - needed for multiple
 * runs in the same process ([7] Summary x5, [1] Benchmark), otherwise
 * "typical"/"worst spread" would, from the second run on, accumulate
 * over ALL runs so far instead of just the current one. */
static void spread_reset(void) {
    g_spread_n = 0;
    g_spread_max_pct = 0;
    g_spread_where[0] = '\0';
}

/* Median over all evaluated measurement points - the run's headline
 * figure. -1 as long as no point has been evaluated (Latency Test,
 * Random Test). */
static int spread_typical(void) {
    if (g_spread_n <= 0) return -1;
    int tmp[SPREAD_MAX_POINTS];
    memcpy(tmp, g_spread_pct, (size_t)g_spread_n * sizeof(int));
    for (int i = 1; i < g_spread_n; i++) {      /* insertion sort: n <= 512 */
        int v = tmp[i], j = i - 1;
        while (j >= 0 && tmp[j] > v) { tmp[j+1] = tmp[j]; j--; }
        tmp[j+1] = v;
    }
    return tmp[g_spread_n / 2];
}

/* The spread bookkeeping of one finished run. Summary x5 shows and logs
 * all runs together at the end, by which time the globals above only
 * hold the last one. */
typedef struct {
    int  typ;        /* spread_typical(), -1 = nothing evaluated */
    int  n;          /* evaluated points */
    int  max_pct;
    char where[64];
} RunSpread;

static void spread_capture(RunSpread *s) {
    s->typ     = spread_typical();
    s->n       = g_spread_n;
    s->max_pct = g_spread_max_pct;
    snprintf(s->where, sizeof(s->where), "%s", g_spread_where);
}

/* Evaluates a completed measurement point: sum of the thread values
 * per window index, then the interquartile range of that. Only called
 * by the main thread after the join.
 *
 * If not all threads have stored windows, the point didn't belong to a
 * sequential kernel (the random kernels measure in ONE long window
 * with no intermediate values) - then there's nothing to evaluate. */
static void bench_rate_spread(int nthreads) {
    int runs = g_bench_runs;
    if (nthreads <= 0 || runs < 5 || runs > SEQ_MAX_RUNS) return;
    if (nthreads > SEQ_MAX_THREAD_ROWS) return;
    if (__atomic_load_n(&g_bench_win_n, __ATOMIC_ACQUIRE) != nthreads) return;
    double agg[SEQ_MAX_RUNS];
    for (int r = 0; r < runs; r++) {
        double s = 0;
        for (int i = 0; i < nthreads; i++) s += g_bench_win[i][r];
        agg[r] = s;
    }
    qsort(agg, (size_t)runs, sizeof(double), cmp_double);
    bench_note_spread(agg, runs);
}

/* ─── Custom kernels instead of memset()/memcpy() ────────────────────
 *
 * Up to v5.3, seq_write_bench() was a memset() and seq_copy_bench() a
 * memcpy(); only Read had its own loop. That meant the libc
 * implementation was being measured, not memory - with three
 * consequences:
 *
 * 1. Platform comparison impossible. On identical hardware (9950X3D),
 *    the 48-KiB row delivered 458 GB/s Write under Linux, 3956 under
 *    Windows - a factor of 8.6, purely from glibc versus mingw. At
 *    32-KiB chunks, on the other hand, they were on par. The cause is
 *    the dispatch and ERMS start-up cost of glibc's memset, which
 *    dominates at small buffers (measured at 512 B: memset 35 GB/s, a
 *    plain store loop 167 GB/s).
 * 2. Write consistently came in above Read, which is physically
 *    impossible - memset writes a constant using fast-string stores
 *    without read-for-ownership, while the read loop stayed scalar.
 * 3. memset/memcpy switch to non-temporal stores above a size
 *    threshold. The curve thus changed semantics mid-table: below the
 *    threshold it went through the cache, above it bypassed it.
 *
 * All three kernels now work uniformly with temporal stores on 64-bit
 * elements and get vectorized to 256-bit ymm accesses under
 * -march=x86-64-v3 (verified against the generated code). Temporal
 * instead of non-temporal is a deliberate choice: NT stores bypass the
 * cache, which for cache-resident sizes measures exactly the opposite
 * of what the row claims. The price is that DRAM Write now comes in
 * below DRAM Read because of read-for-ownership - that's the correct
 * physics and fixes point 2. */

/* -ftree-loop-distribute-patterns (active from -O3 on) is allowed to
 * turn store and copy loops back into memset()/memcpy() - exactly what
 * this is meant to avoid. The attribute used to disable the
 * transformation specifically for these functions, so the kernel stays
 * intact regardless of the invocation flags. */
/* Up to v6.1 there was a __attribute__((optimize(...))) on
 * seq_write_pass() and seq_copy_pass() here. That did prevent the
 * fold-back, but brought a side effect: GCC fundamentally does NOT
 * inline functions with differing optimization options. Both kernels
 * therefore cost a real call per pass, while seq_read_pass() (without
 * the attribute) got inlined - a factor of 2 at small chunks (measured
 * at 512 B: 83 vs. 167 GB/s), and to a degree that varied by GCC
 * version. Exactly the pattern that was dragging down the Linux Write
 * values at the smallest test sizes.
 *
 * Since 0.7.0, -fno-tree-loop-distribute-patterns is set in the
 * Makefile instead. It then applies uniformly across the whole
 * translation unit, both kernels remain inlinable, and the behavior no
 * longer depends on compiler version or attribute quirks. "make
 * verify" checks via objdump that no fold-back to memset/memcpy has
 * happened. */

#define SEQ_PATTERN 0xA5A5A5A5A5A5A5A5ULL

/* Four accumulators, each over one quarter of the buffer, instead of
 * eight interleaved over the same range: the interleaved variant
 * forced the vectorizer into vpunpck shuffles and fell back to 128
 * bits, while the quarter variant produces four independent 256-bit
 * reductions with no shuffle. Measured in L1: 218 vs. 130 GB/s. The
 * four accumulators still keep several loads in flight at once, so the
 * loop doesn't end up ILP-limited. The body is shared with the AVX-512
 * variant: the pass is called three times per bench function and is not
 * inlined there, so each width needs its own out-of-line copy (see
 * seq_read_pass_avx512()). */
static inline __attribute__((always_inline))
uint64_t seq_read_pass_body(const uint64_t *p, size_t n) {
    size_t q = n / 4;
    uint64_t a0 = 0, a1 = 0, a2 = 0, a3 = 0;
    for (size_t i = 0; i < q; i++) {
        a0 ^= p[i];
        a1 ^= p[q + i];
        a2 ^= p[2*q + i];
        a3 ^= p[3*q + i];
    }
    uint64_t a = a0 ^ a1 ^ a2 ^ a3;
    for (size_t i = 4*q; i < n; i++) a ^= p[i];
    return a;
}

static uint64_t seq_read_pass(const uint64_t *p, size_t n) {
    return seq_read_pass_body(p, n);
}

static inline void seq_write_pass(uint64_t *p, size_t n) {
    for (size_t i = 0; i < n; i++) p[i] = SEQ_PATTERN;
}

/* Copy moves 128 B per loop iteration (four 256-bit loads, then four
 * stores), not one element at a time: the plain loop was vectorized to
 * a single 32-byte load/store pair per iteration, so one iteration per
 * clock capped a core at 64 B counted per clock - below what L1 and L2
 * deliver. Copy then measured the loop instead of the cache: L1 Copy
 * came in below L2 Copy, while two SMT threads per core on the same
 * L1 reached twice the single-thread figure. The inner loop has a
 * constant trip count and is unrolled completely before vectorization,
 * so the width still follows -march (two 512-bit pairs under native).
 * Read (four accumulators, 128 B) and Write (64 B, unrolled by the
 * compiler) already carried enough work per iteration. */
#define SEQ_COPY_UNROLL 16      /* elements per iteration = 128 B */

static inline void seq_copy_pass(uint64_t *__restrict d,
                                 const uint64_t *__restrict s, size_t n) {
    size_t i = 0;
    for (; i + SEQ_COPY_UNROLL <= n; i += SEQ_COPY_UNROLL)
        for (size_t k = 0; k < SEQ_COPY_UNROLL; k++) d[i + k] = s[i + k];
    for (; i < n; i++) d[i] = s[i];
}

/* ─── Non-temporal variants (summary's DRAM row only) ─────────────────
 *
 * The whole table deliberately measures with TEMPORAL stores: NT
 * stores bypass the cache, so a row labeled "L1" or "L2" would end up
 * measuring DRAM. The price is that a temporal store in DRAM generates
 * two bytes of bus traffic per byte written (read-for-ownership plus
 * the later writeback) - DRAM Write therefore correctly comes in at
 * roughly half of DRAM Read, and Copy at roughly two-thirds (three
 * bytes of traffic per byte copied).
 *
 * AIDA64, by contrast, measures the DRAM point with NT stores and thus
 * answers a different question: what write throughput memory can
 * deliver at most when using the best possible instruction set. There,
 * Write ~ Read and Copy ~ Read. Both numbers are correct, they just
 * measure different things - hence a dedicated DRAM-NT row since 0.7.0
 * instead of switching the whole table over. Without it, RAMmler would
 * structurally sit at half of AIDA64's DRAM Write, which would
 * regularly be mistaken for a bug.
 *
 * The sfence at the end is mandatory: NT stores are weakly ordered and
 * could otherwise still be sitting in the write-combining buffers once
 * the timer has already stopped. */
static inline void seq_write_nt_pass(uint64_t *p, size_t n) {
    const __m256i v = _mm256_set1_epi64x((long long)SEQ_PATTERN);
    size_t i = 0;
    /* _mm256_stream_si256 requires 32-byte alignment; the lead-in
     * brings the pointer there. Chunk offsets are 64-byte aligned, so
     * the lead-in only ever kicks in at the start of the buffer. */
    while (i < n && (((uintptr_t)(p + i)) & 31u)) { p[i] = SEQ_PATTERN; i++; }
    for (; i + 4 <= n; i += 4)
        _mm256_stream_si256((__m256i *)(p + i), v);
    for (; i < n; i++) p[i] = SEQ_PATTERN;
    _mm_sfence();
}

static inline void seq_copy_nt_pass(uint64_t *__restrict d,
                                    const uint64_t *__restrict s, size_t n) {
    size_t i = 0;
    while (i < n && (((uintptr_t)(d + i)) & 31u)) { d[i] = s[i]; i++; }
    for (; i + 4 <= n; i += 4) {
        __m256i v = _mm256_loadu_si256((const __m256i *)(s + i));
        _mm256_stream_si256((__m256i *)(d + i), v);
    }
    for (; i < n; i++) d[i] = s[i];
    _mm_sfence();
}

/* Calibration and median measurement are identical for all sequential
 * kernels, only the pass itself and the bytes counted per pass differ.
 * Deliberately a macro and not a callback: a function pointer in the
 * measurement path would reintroduce exactly the inlining barrier that
 * was removed along with NO_LOOP_PATTERNS.
 *
 * The compiler barrier after each pass prevents the optimizer from
 * merging the repetitions (via redundant-load elimination for Read,
 * dead-store elimination for Write); vectorization WITHIN a single
 * pass is unaffected by this. */
#define SEQ_BENCH_CORE(PASS, BYTES_PER_PASS)                                \
    int runs = (g_bench_runs > 0) ? g_bench_runs : seq_runs_for(size);      \
    double *samples = (double *)alloca(runs * sizeof(double));              \
    uint64_t batch = 1;                                                     \
    /* Warmup: brings the cores to stable clock speed, warms the cache,    \
     * and along the way determines the batch size beyond which the       \
     * clock read no longer weighs against the actual work. Deliberately  \
     * unmeasured - its sole purpose is reaching the steady state.        \
     * Stops once SEQ_WARMUP_STABLE blocks in a row are no longer faster  \
     * than the best so far; the best time is the criterion, not the      \
     * mean, because a single disturbed block would otherwise needlessly  \
     * prolong the warmup. */                                              \
    {                                                                       \
        uint64_t w0 = ns_now(), best = ~0ULL;                               \
        int stable = 0;                                                     \
        for (;;) {                                                          \
            uint64_t b0 = ns_now();                                         \
            for (uint64_t k = 0; k < batch; k++) {                          \
                PASS; __asm__ __volatile__("" ::: "memory");                \
            }                                                               \
            uint64_t b1 = ns_now(), dur = b1 - b0;                          \
            if (b1 - w0 >= SEQ_WARMUP_MAX_NS) break;                        \
            /* As long as the batch size is still growing, the times are   \
             * not comparable to each other - discard the best value. */   \
            if (dur < SEQ_BATCH_NS && batch < SEQ_MAX_BATCH) {              \
                batch *= 2; best = ~0ULL; stable = 0; continue;             \
            }                                                               \
            if (dur < best) { best = dur; stable = 0; }                     \
            else if (dur <= best + best / SEQ_WARMUP_TOL_DIV) stable++;     \
            else stable = 0;                                                \
            if (b1 - w0 >= SEQ_WARMUP_MIN_NS && stable >= SEQ_WARMUP_STABLE)\
                break;                                                      \
        }                                                                   \
    }                                                                       \
    /* Exactly ONE barrier pass per thread and measurement point - the    \
     * number of passes must be identical across all threads, otherwise   \
     * the run hangs. Hence no barrier between windows. */                 \
    bench_sync();                                                           \
    /* Window boundaries as an ABSOLUTE schedule from the barrier on,      \
     * not as "10 ms from now" per window (since 0.7.5). A window only    \
     * ends after the next COMPLETE batch, so it regularly runs past its  \
     * target time; with relative timing this overrun accumulated across  \
     * windows, and since batch is calibrated separately per thread, the  \
     * threads drifted apart (up to 60 ms measured over nine windows).    \
     * The per-window-index aggregate then compared time spans that       \
     * barely overlapped anymore. The schedule catches the overrun back   \
     * up in the next window; if a single batch is longer than the window \
     * length (largest test sizes), it stays at one batch per window as   \
     * before. */                                                          \
    uint64_t win_base = ns_now(), t0 = win_base;                            \
    for (int r = 0; r < runs; r++) {                                        \
        uint64_t passes = 0, t1;                                            \
        uint64_t deadline = win_base + (uint64_t)(r + 1) * SEQ_WINDOW_NS;   \
        do {                                                                \
            for (uint64_t k = 0; k < batch; k++) {                          \
                PASS; __asm__ __volatile__("" ::: "memory");                \
            }                                                               \
            passes += batch;                                                \
            t1 = ns_now();                                                  \
        } while (t1 < deadline);                                            \
        samples[r] = (double)(BYTES_PER_PASS) * (double)passes              \
                     / ((double)(t1 - t0) / 1e9) / 1e9;                     \
        t0 = t1;                                                            \
    }                                                                       \
    /* Store the raw values in window order before sorting - run_plan()   \
     * builds the per-window aggregate from this after the join. */        \
    bench_win_publish(samples, runs);                                       \
    /* Trailing run: keep working until the last thread is done -         \
     * otherwise that very thread measures its final windows under       \
     * diminishing contention. Unmeasured, just for load (see            \
     * bench_done_mark). */                                                \
    bench_done_mark();                                                      \
    while (!bench_done_all()) {                                             \
        PASS; __asm__ __volatile__("" ::: "memory");                        \
    }                                                                       \
    qsort(samples, runs, sizeof(double), cmp_double)

/* SEQ_BENCH_CORE without the trailing return: seq_read_bench() inserts
 * a (void)sink; in between to mark the volatile accumulator as "read" -
 * otherwise a newer GCC warns with -Wunused-but-set-variable, even
 * though the volatile store itself already can't be optimized away
 * (that's the actual purpose of sink: seq_read_pass() would otherwise
 * have no observable effect and could be eliminated entirely). All
 * other kernels write directly into the buffer and don't need this
 * detour. */
#define SEQ_BENCH(PASS, BYTES_PER_PASS)                                     \
    SEQ_BENCH_CORE(PASS, BYTES_PER_PASS);                                   \
    return samples[runs/2];

/* buf is deliberately not const: all buffers are writable, and the
 * random kernels need write access for chain construction. A shared
 * function-pointer type for both avoids const casts in the measurement
 * path. */
static double seq_read_bench(char *buf, size_t size) {
    volatile uint64_t sink = 0;
    const uint64_t *p = (const uint64_t *)buf;
    size_t n = size / 8;
    SEQ_BENCH_CORE(sink ^= seq_read_pass(p, n), size);
    (void)sink;
    return samples[runs/2];
}

static double seq_write_bench(char *buf, size_t size) {
    uint64_t *p = (uint64_t *)buf;
    size_t n = size / 8;
    SEQ_BENCH(seq_write_pass(p, n), size)
}

/* Since 0.7.0, 2 x size is counted - once read, once written, as with
 * STREAM and AIDA64. Up to v6.1 only size was counted, which meant
 * Copy didn't land at (Read+Write)/2 but at the harmonic mean
 * R*W/(R+W) - arithmetically correct, but too low by a factor of 2
 * compared to every comparison tool. */
static double seq_copy_bench(char *dst, char *src, size_t size) {
    uint64_t *d = (uint64_t *)dst;
    const uint64_t *s = (const uint64_t *)src;
    size_t n = size / 8;
    SEQ_BENCH(seq_copy_pass(d, s, n), 2 * size)
}

static double seq_write_nt_bench(char *buf, size_t size) {
    uint64_t *p = (uint64_t *)buf;
    size_t n = size / 8;
    SEQ_BENCH(seq_write_nt_pass(p, n), size)
}

static double seq_copy_nt_bench(char *dst, char *src, size_t size) {
    uint64_t *d = (uint64_t *)dst;
    const uint64_t *s = (const uint64_t *)src;
    size_t n = size / 8;
    SEQ_BENCH(seq_copy_nt_pass(d, s, n), 2 * size)
}

/* ─── AVX-512 variants of the sequential kernels (runtime-selected) ────
 *
 * The binary stays x86-64-v3; only Sequential Read/Write/Copy get a
 * second translation with 512-bit vectors, chosen once at startup when
 * CPU and OS support AVX-512 (seq_kernels_use()). The width decides
 * the L1 figure: Zen 5 issues two vector loads per clock, so 256-bit
 * loads cap L1 Read at 64 B per clock - exactly what L2 delivers to L1,
 * and the two rows came out alike. With 512-bit loads L1 Read doubles,
 * while L2, L3 and DRAM stay where they are (the cache is the limit
 * there, not the instruction). Random kernels chase pointers with
 * scalar loads, the NT, R/W-mix and background-load kernels sit behind
 * DRAM - none of them depends on the width, so they keep one version.
 *
 * Same source as the AVX2 path: the pass functions are inlined into the
 * target-attributed wrappers and vectorized there with the wrapper's
 * ISA. prefer-vector-width=512 is required - the generic tuning of
 * x86-64-v3 would otherwise keep 256-bit vectors even with AVX-512
 * enabled. The "avx512" in the names is what lets the AVX-512 check of
 * "make static" tell these runtime variants apart from a mistakenly
 * baked-in AVX-512 code path. --avx2 starts with the AVX2 kernels, and
 * the menu entry Kernel Width switches between both between runs, e.g.
 * to compare against CPUs without AVX-512 at the same width. */
#if defined(__GNUC__) && !defined(__clang__) && !defined(__AVX512F__)
#define SEQ_HAVE_AVX512_VARIANT 1
#define SEQ_AVX512_TARGET \
    __attribute__((target("avx512f,avx512bw,avx512cd,avx512dq,avx512vl," \
                          "prefer-vector-width=512")))

SEQ_AVX512_TARGET
static uint64_t seq_read_pass_avx512(const uint64_t *p, size_t n) {
    return seq_read_pass_body(p, n);
}

SEQ_AVX512_TARGET
static double seq_read_bench_avx512(char *buf, size_t size) {
    volatile uint64_t sink = 0;
    const uint64_t *p = (const uint64_t *)buf;
    size_t n = size / 8;
    SEQ_BENCH_CORE(sink ^= seq_read_pass_avx512(p, n), size);
    (void)sink;
    return samples[runs/2];
}

SEQ_AVX512_TARGET
static double seq_write_bench_avx512(char *buf, size_t size) {
    uint64_t *p = (uint64_t *)buf;
    size_t n = size / 8;
    SEQ_BENCH(seq_write_pass(p, n), size)
}

SEQ_AVX512_TARGET
static double seq_copy_bench_avx512(char *dst, char *src, size_t size) {
    uint64_t *d = (uint64_t *)dst;
    const uint64_t *s = (const uint64_t *)src;
    size_t n = size / 8;
    SEQ_BENCH(seq_copy_pass(d, s, n), 2 * size)
}
#endif

/* ─── R/W ratio mix (since 0.7.8, menu [9]) ─────────────────────────────
 *
 * A pure Read or Write kernel never has to change bus direction; real
 * traffic mostly does. Interleaving is done per 64-byte CACHELINE, not
 * per 8-byte element: a finer interleave would put a store and the next
 * load on the SAME line within one pass, which the core can satisfy via
 * store-to-load forwarding out of the store buffer instead of a real
 * round trip - that would hide exactly the read/write turnaround effect
 * this kernel exists to expose (same category of pitfall as the
 * quarter-buffer split in seq_read_pass() above). A line is either
 * wholly written or wholly read-and-folded into sink, decided by
 * line_index % write_den < write_num - deterministic and reproducible,
 * not randomized.
 *
 * Bytes counted per pass: size, NOT 2*size like Copy. Every byte is
 * touched exactly once, either read or written - this partitions the
 * buffer, it doesn't read AND write the same data the way Copy does. */
static inline uint64_t rwmix_pass(uint64_t *p, size_t n, uint64_t sink,
                                  unsigned write_num, unsigned write_den) {
    size_t lines = n / 8;   /* 8 x uint64 = 64 B cacheline */
    for (size_t L = 0; L < lines; L++) {
        uint64_t *cl = p + L * 8;
        if (L % write_den < write_num) {
            for (int k = 0; k < 8; k++) cl[k] = SEQ_PATTERN;
        } else {
            uint64_t a = 0;
            for (int k = 0; k < 8; k++) a ^= cl[k];
            sink ^= a;
        }
    }
    for (size_t i = lines * 8; i < n; i++) sink ^= p[i];  /* tail below one line */
    return sink;
}

/* Five fixed ratio points instead of a runtime parameter: WriteFn is
 * double(*)(char*,size_t) with no room for a ratio argument, and a
 * function pointer in the measurement path would reintroduce the
 * inlining barrier NO_LOOP_PATTERNS was meant to remove (see the
 * SEQ_BENCH_CORE comment). Each wrapper matches WriteFn exactly and
 * plugs into run_write_plan()/WorkPlan/job_thread() unmodified. */
#define RWMIX_BENCH_FN(NAME, WNUM, WDEN)                                   \
static double NAME(char *buf, size_t size) {                               \
    volatile uint64_t sink = 0;                                            \
    uint64_t *p = (uint64_t *)buf;                                         \
    size_t n = size / 8;                                                   \
    SEQ_BENCH_CORE(sink = rwmix_pass(p, n, sink, WNUM, WDEN), size);        \
    (void)sink;                                                            \
    return samples[runs/2];                                                \
}
RWMIX_BENCH_FN(rwmix_bench_100r,   0, 4)
RWMIX_BENCH_FN(rwmix_bench_75r25w, 1, 4)
RWMIX_BENCH_FN(rwmix_bench_50r50w, 2, 4)
RWMIX_BENCH_FN(rwmix_bench_25r75w, 3, 4)
RWMIX_BENCH_FN(rwmix_bench_0r100w, 4, 4)

/* ─── Random benchmarks: multi-chain pointer chasing (since 0.7.0) ────
 *
 * Up to v6.1 the random kernels generated their addresses via
 * xorshift64 plus fastrange. For cache-resident sizes that measures
 * the address generator, not the cache: 143 GB/s at 8 counted bytes
 * per access is 18 billion accesses/s, which on 16 cores at ~5.2 GHz
 * is 4.6 cycles per access - while the kernel needs about 11-12 uops
 * (6 for xorshift, plus multiplication, shift, address calculation,
 * prefetch, load). Visible consequence: L1, L2, and L3 delivered
 * practically the same value, the levels weren't distinguishable.
 *
 * Replaced by Intel MLC's method: several independent pointer chains
 * per thread. Exactly one load remains per access - the address for
 * the next round IS the loaded value. No PRNG, no multiplication, no
 * address arithmetic. Prefetching is impossible by construction (the
 * address is only known after the load); that is the point.
 *
 * ─── Kernels per level (since 0.9.0) ─────────────────────────────────
 *
 * Up to 0.8.6 ONE kernel served every level: 16 chains, the chain
 * count a runtime value, the cursors in an array, the clock read every
 * 32 rounds. Measured on Zen 5, Raptor Cove and Gracemont, that kernel
 * was the limit on every cache level instead of the cache:
 *
 *   - The runtime chain count cost a compare and a branch per step and
 *     kept the cursors on the stack (one store plus one store-forward
 *     per access).
 *   - clock_gettime() every 512 accesses was part of the result: 12%
 *     of the L2 read figure, 5% in L3.
 *   - 16 chains saturate DRAM, but not L3 (plateau from 32 chains on).
 *   - Copy with the cursors in memory needs two stores per access; on
 *     Raptor Cove the store buffer is the limit there, and the kernel
 *     reached a third of what the cache delivers.
 *
 * The chain count is therefore a compile-time constant now, and two
 * kernel shapes exist:
 *
 *   register   every cursor is its own scalar whose address is never
 *              taken, so the compiler keeps all of them in registers
 *              and the hot loop has no stack traffic at all ("make
 *              verify" checks that). Bounded by the register file: 14
 *              chains for read, 13 for write, 12 for copy.
 *   array      the cursors form an array, the compiler spills what
 *              doesn't fit. Costs a store per spilled cursor, but
 *              allows the 32 chains a shared level needs.
 *
 * Which one a level gets was decided by measurement: a kernel counts
 * as suitable where it sits on the plateau of the chain-count series
 * on all three core types and no other kernel delivers more.
 *
 *              L2            L3            DRAM
 *   Read       register 14   array 32      array 32
 *   Write      register 13   array 32      array 32
 *   Copy       register 12   register 12   register 12
 *
 * The clock is read every 8192 rounds in L2 (1024 rounds still left
 * 0.4-0.5% there) and every 1024 rounds in L3 and DRAM, where a block
 * of 8192 rounds would last several milliseconds.
 *
 * L1 has no row of its own in the random columns: with addresses known
 * in advance, random and consecutive 32-byte loads within L1 deliver
 * the same throughput (209.1 against 208.6 GB/s on a 9800X3D, 170.4
 * against 170.8 on a 14900KF) - there is no random bandwidth to
 * measure there, only the pointer chase's own latency bound.
 *
 * Counting: 64 bytes per access, the line that actually moves, instead
 * of the 8 payload bytes counted up to 0.8.6. Copy counts 128 (one
 * line read, one written), analogous to the doubled counting of
 * Sequential Copy. The figures are thereby directly comparable to the
 * sequential columns: a random value near the sequential one means the
 * level delivers its lines at the same rate in any order. */

#define RND_MAX_CHAINS   64
#define RND_CLOCK_PRIV   8192   /* rounds between two clock reads, L2 */
#define RND_CLOCK_SHARED 1024   /* same, L3 and DRAM */
/* Accesses between two clock reads in the chain sweep: the round count
 * is derived from it per chain count, so the clock's share stays the
 * same along the whole series (32 chains x 1024 rounds). */
#define RND_SWEEP_BLOCK  32768

/* Splitting the segment into chains - pure computation, no memory
 * access. The build and the measurement path must use exactly the
 * same split, so it lives in exactly one place. Returns the chain
 * count, or 0 if the segment has fewer blocks than chains: the kernels
 * are compiled for a fixed count and can't run with fewer. */
static int rnd_chain_starts(size_t len, int chains, size_t *starts) {
    size_t nb_total = len / 64;
    if (chains < 1 || chains > RND_MAX_CHAINS) return 0;
    if (nb_total < (size_t)chains) return 0;
    size_t per = nb_total / (size_t)chains;
    for (int c = 0; c < chains; c++) starts[c] = (size_t)c * per * 64;
    return chains;
}

/* Builds `chains` disjoint pointer chains in [base, base+len).
 *
 * The successor lives in the first 8 bytes of each 64-B block, so the
 * chain needs NO extra memory - unlike a separate index array, which
 * would occupy part of the cache being measured. Since 0.9.0 it is the
 * successor's absolute ADDRESS rather than an offset: the measurement
 * path then needs no add per step, just the load.
 *
 * Constructed via Sattolo (j strictly less than i): the result is
 * guaranteed to be ONE cycle over all blocks of the segment, so the
 * chase visits every block exactly once per lap - a block is only
 * visited again after all others of its segment, and has by then
 * certainly left every smaller cache level. Fisher-Yates, by contrast,
 * would decompose into several short cycles and never touch part of
 * the working set.
 *
 * The build runs per thread on its own segment and thus in parallel.
 * It belongs BEFORE the start barrier, not in the measurement path. */
static void rnd_chains_build(char *base, size_t len, int chains, uint64_t seed) {
    size_t starts[RND_MAX_CHAINS];
    size_t nb_total = len / 64;
    if (rnd_chain_starts(len, chains, starts) != chains) return;
    size_t per = nb_total / (size_t)chains;

    uint64_t st = seed ? seed : 0x243F6A8885A308D3ULL;
    for (int c = 0; c < chains; c++) {
        size_t first = (size_t)c * per;
        /* The last chain gets the remainder, so no block of the
         * segment is left untouched. */
        size_t cnt = (c == chains - 1) ? (nb_total - first) : per;
        char *seg = base + first * 64;

        for (size_t i = 0; i < cnt; i++)
            *(uint64_t *)(seg + i * 64) = (uint64_t)i;
        for (size_t i = cnt - 1; i > 0; i--) {
            size_t j = (size_t)sm64_below(&st, (uint64_t)i);   /* j < i */
            uint64_t *a = (uint64_t *)(seg + i * 64);
            uint64_t *b = (uint64_t *)(seg + j * 64);
            uint64_t tmp = *a; *a = *b; *b = tmp;
        }
        /* Block index -> absolute address of the successor. */
        for (size_t i = 0; i < cnt; i++) {
            uint64_t *h = (uint64_t *)(seg + i * 64);
            *h = (uint64_t)(uintptr_t)(seg + (size_t)*h * 64);
        }
    }
}

/* Preparation functions the worker calls BEFORE the start barrier -
 * this way all threads begin the actual measurement at the same time,
 * instead of early-finishing threads already measuring while others
 * are still building chains. One per chain count, because PrepFn has
 * no room for a parameter and a kernel must only ever be paired with
 * the build of ITS count (see RndSet). The seed is derived from the
 * buffer address: different per thread, reproducible across runs. */
#define RND_PREP_FN(N)                                                      \
static void rnd_prep_##N(char *buf, size_t size) {                          \
    rnd_chains_build(buf, size, N,                                          \
                     (uint64_t)(uintptr_t)buf * 0x9E3779B97F4A7C15ULL);     \
}
RND_PREP_FN(1)  RND_PREP_FN(2)  RND_PREP_FN(4)  RND_PREP_FN(8)
RND_PREP_FN(12) RND_PREP_FN(13) RND_PREP_FN(14) RND_PREP_FN(16)
RND_PREP_FN(24) RND_PREP_FN(32) RND_PREP_FN(48) RND_PREP_FN(64)

/* Keeps the final cursors alive, otherwise the whole chase is dead
 * code to the optimizer. */
#define RND_SINK(v) __asm__ __volatile__("" :: "r"(v))

/* ── Register kernels ───────────────────────────────────────────────
 * One scalar per chain. Write stores to bytes 8-16 of the block it
 * just read the successor from - the pointer in bytes 0-8 stays intact
 * and the load hits the same line as the store, so it costs no extra
 * line transfer. Copy follows the chain in src and writes to the same
 * offset in dst; dst needs no chain of its own. */
#define RK12(X) X(0) X(1) X(2) X(3) X(4) X(5) X(6) X(7) X(8) X(9) X(10) X(11)
#define RK13(X) RK12(X) X(12)
#define RK14(X) RK13(X) X(13)

#define RK_DECL(i) char *p##i = src + st[i];
#define RK_ACC(i)  acc ^= (uintptr_t)p##i;
#define RK_RD(i)   p##i = *(char *const *)p##i;
#define RK_WR(i)   { char *n = *(char *const *)p##i;                        \
                     *(uint64_t *)(p##i + 8) = (uint64_t)(uintptr_t)n;      \
                     p##i = n; }
#define RK_CP(i)   { char *n = *(char *const *)p##i;                        \
                     *(uint64_t *)(p##i + delta) = (uint64_t)(uintptr_t)n;  \
                     p##i = n; }

/* noinline: each kernel must exist under its own name, "make verify"
 * inspects exactly these functions. */
#define RND_REG_BODY(FORCH, N, INNER, STEP, BYTES)                          \
    size_t st[N];                                                           \
    if (rnd_chain_starts(size, N, st) != N) return -1.0;                    \
    FORCH(RK_DECL)                                                          \
    uint64_t iters = 0;                                                     \
    uint64_t t0 = ns_now(), deadline = t0 + (uint64_t)(BENCH_SEC * 1e9);    \
    while (ns_now() < deadline) {                                           \
        for (int k = 0; k < INNER; k++) { FORCH(STEP) }                     \
        iters += (uint64_t)INNER * N;                                       \
    }                                                                       \
    uint64_t t1 = ns_now();                                                 \
    uintptr_t acc = 0;                                                      \
    FORCH(RK_ACC)                                                           \
    RND_SINK(acc);                                                          \
    return (double)iters * BYTES / ((t1 - t0) / 1e9) / 1e9;

static __attribute__((noinline)) double rnd_read_reg14(char *src, size_t size) {
    RND_REG_BODY(RK14, 14, RND_CLOCK_PRIV, RK_RD, 64)
}
static __attribute__((noinline)) double rnd_write_reg13(char *src, size_t size) {
    RND_REG_BODY(RK13, 13, RND_CLOCK_PRIV, RK_WR, 64)
}
static __attribute__((noinline)) double rnd_copy_reg12_priv(char *dst, char *src,
                                                            size_t size) {
    ptrdiff_t delta = dst - src;
    RND_REG_BODY(RK12, 12, RND_CLOCK_PRIV, RK_CP, 128)
}
static __attribute__((noinline)) double rnd_copy_reg12_shared(char *dst, char *src,
                                                              size_t size) {
    ptrdiff_t delta = dst - src;
    RND_REG_BODY(RK12, 12, RND_CLOCK_SHARED, RK_CP, 128)
}

/* ── Array kernels ──────────────────────────────────────────────────
 * Same chains, cursors in an array. The inner loop over the chains has
 * a constant trip count and is fully unrolled; what the register file
 * can't hold lives on the stack. */
#define RND_ARR_READ_FN(N)                                                  \
static __attribute__((noinline)) double rnd_read_arr##N(char *buf, size_t size) { \
    size_t st[N];                                                           \
    if (rnd_chain_starts(size, N, st) != N) return -1.0;                    \
    const char *p[N];                                                       \
    for (int c = 0; c < N; c++) p[c] = buf + st[c];                         \
    uint64_t iters = 0;                                                     \
    uint64_t t0 = ns_now(), deadline = t0 + (uint64_t)(BENCH_SEC * 1e9);    \
    while (ns_now() < deadline) {                                           \
        for (int k = 0; k < RND_SWEEP_BLOCK / N; k++)                       \
            for (int c = 0; c < N; c++)                                     \
                p[c] = *(const char *const *)p[c];                          \
        iters += (uint64_t)(RND_SWEEP_BLOCK / N) * N;                       \
    }                                                                       \
    uint64_t t1 = ns_now();                                                 \
    uintptr_t acc = 0;                                                      \
    for (int c = 0; c < N; c++) acc ^= (uintptr_t)p[c];                     \
    RND_SINK(acc);                                                          \
    return (double)iters * 64 / ((t1 - t0) / 1e9) / 1e9;                    \
}
/* 32 is the summary's kernel for L3 and DRAM (RND_SWEEP_BLOCK / 32 is
 * exactly RND_CLOCK_SHARED); the other counts exist for the chain
 * sweep only. */
RND_ARR_READ_FN(1)  RND_ARR_READ_FN(2)  RND_ARR_READ_FN(4)  RND_ARR_READ_FN(8)
RND_ARR_READ_FN(12) RND_ARR_READ_FN(16) RND_ARR_READ_FN(24) RND_ARR_READ_FN(32)
RND_ARR_READ_FN(48) RND_ARR_READ_FN(64)

static __attribute__((noinline)) double rnd_write_arr32(char *buf, size_t size) {
    size_t st[32];
    if (rnd_chain_starts(size, 32, st) != 32) return -1.0;
    char *p[32];
    for (int c = 0; c < 32; c++) p[c] = buf + st[c];
    uint64_t iters = 0;
    uint64_t t0 = ns_now(), deadline = t0 + (uint64_t)(BENCH_SEC * 1e9);
    while (ns_now() < deadline) {
        for (int k = 0; k < RND_CLOCK_SHARED; k++)
            for (int c = 0; c < 32; c++) {
                char *next = *(char *const *)p[c];
                *(uint64_t *)(p[c] + 8) = (uint64_t)(uintptr_t)next;
                p[c] = next;
            }
        iters += (uint64_t)RND_CLOCK_SHARED * 32;
    }
    uint64_t t1 = ns_now();
    uintptr_t acc = 0;
    for (int c = 0; c < 32; c++) acc ^= (uintptr_t)p[c];
    RND_SINK(acc);
    return (double)iters * 64 / ((t1 - t0) / 1e9) / 1e9;
}

/* ─── Multi-threading dispatch ───────────────────────────────────────
 *
 * Applies to all cache levels including L1/L2 since v4.6 (previously
 * only above L2). L1/L2 are per-core private resources, but "N cores
 * simultaneously deliver L1/L2-resident throughput" is its own valid
 * aggregate metric - just a different one from "throughput of a single
 * core". From L3 on (shared, especially with V-Cache) and DRAM
 * (physically shared), multi-threading is the right lever anyway: a
 * single core only has a limited number of requests in flight at once
 * (load-queue depth), no matter how cleverly the software organizes
 * it - but the memory controller can service far more concurrent
 * requests than a single core can issue.
 *
 * Method (like Intel MLC/AIDA64 for multi-thread bandwidth): the
 * buffer is split into N disjoint, 64-byte-aligned chunks - one thread
 * per chunk, each thread calling the UNMODIFIED single-core kernel
 * function (seq_read_bench() etc.) on its own piece. Each thread
 * thereby already measures continuously under full load from the
 * other threads (no synchronized "joint pass" needed) - aggregate
 * bandwidth = sum of the individual, already contention-honest thread
 * results. Disjoint chunks instead of a shared full buffer avoid
 * cache-coherence noise (MESI ping-pong) between the threads, which
 * would otherwise skew the measurement. */

/* Since 0.7.0, ALL workers are pinned, not just the latency thread
 * anymore. Two reasons:
 *
 * 1. Without pinning, the scheduler decides core occupancy. With 16
 *    threads on 32 logical CPUs it's free to place two of them on the
 *    same core pair and leave other cores idle - but the summary's
 *    private L1/L2 measurements specifically assume that each thread
 *    has its own physical core and thus its own L1/L2.
 * 2. The Linux/Windows difference in the L1 row (2759 vs. 4077 GB/s on
 *    identical hardware) can't be explained without fixed assignment,
 *    because the two schedulers place threads differently.
 *
 * g_nopin disables it for environments where affinity can't be set
 * (containers with cgroup restrictions, exotic schedulers). A failed
 * pin is not an error - it then behaves as it did up to v6.1. */
static int g_nopin = 0;

#ifdef _WIN32
typedef struct { DWORD_PTR prev; int active; } PinState;
static PinState pin_to_cpu(int cpu) {
    PinState p = { 0, 0 };
    if (g_nopin || cpu < 0 || cpu >= (int)(8*sizeof(DWORD_PTR))) return p;
    DWORD_PTR one = ((DWORD_PTR)1) << cpu;
    DWORD_PTR prev = SetThreadAffinityMask(GetCurrentThread(), one);
    if (prev != 0) { p.prev = prev; p.active = 1; }
    return p;
}
static void pin_restore(PinState *p) {
    if (p && p->active) SetThreadAffinityMask(GetCurrentThread(), p->prev);
}
#else
typedef struct { cpu_set_t prev; int active; } PinState;
static PinState pin_to_cpu(int cpu) {
    PinState p; p.active = 0; CPU_ZERO(&p.prev);
    if (g_nopin || cpu < 0 || cpu >= CPU_SETSIZE) return p;
    if (sched_getaffinity(0, sizeof(cpu_set_t), &p.prev) != 0) return p;
    cpu_set_t want; CPU_ZERO(&want); CPU_SET(cpu, &want);
    if (sched_setaffinity(0, sizeof(cpu_set_t), &want) == 0) p.active = 1;
    return p;
}
static void pin_restore(PinState *p) {
    if (p && p->active) sched_setaffinity(0, sizeof(cpu_set_t), &p->prev);
}
#endif

typedef double (*ReadFn)(char *, size_t);
typedef double (*WriteFn)(char *, size_t);
typedef double (*CopyFn)(char *, char *, size_t);
/* Optional preparation step that runs BEFORE the start barrier -
 * needed for building the random pointer chains. NULL for all
 * sequential kernels. */
typedef void   (*PrepFn)(char *, size_t);

/* Sequential kernels of the sweep table and the summary. The pointer
 * only picks the bench function handed to run_*_plan(), which is a
 * pointer call there anyway - the pass stays inlined inside the bench
 * loop. Set by seq_kernels_use() before the first measurement and,
 * from the menu ([N_SETS+3] Kernel Width), only between runs - never
 * while workers are running. */
static ReadFn  g_seq_read  = seq_read_bench;
static WriteFn g_seq_write = seq_write_bench;
static CopyFn  g_seq_copy  = seq_copy_bench;
/* 1 = AVX-512 variants active, 0 = AVX2, -1 = AVX-512 available but
 * turned off (--avx2 or menu). */
static int     g_seq_avx512 = 0;
/* CPU and OS support the AVX-512 variants (seq_kernels_detect()). */
static int     g_seq_avx512_avail = 0;

static void seq_kernels_detect(void) {
#ifdef SEQ_HAVE_AVX512_VARIANT
    /* __builtin_cpu_supports() also checks via XGETBV that the OS saves
     * the AVX-512 state - a CPU flag alone would not be enough. */
    __builtin_cpu_init();
    g_seq_avx512_avail = __builtin_cpu_supports("avx512f")
                      && __builtin_cpu_supports("avx512bw")
                      && __builtin_cpu_supports("avx512cd")
                      && __builtin_cpu_supports("avx512dq")
                      && __builtin_cpu_supports("avx512vl");
#endif
}

/* use_avx512 = 1 selects the AVX-512 variants where available; on a CPU
 * without them the AVX2 kernels stay and the state stays 0. */
static void seq_kernels_use(int use_avx512) {
    g_seq_read  = seq_read_bench;
    g_seq_write = seq_write_bench;
    g_seq_copy  = seq_copy_bench;
    if (!g_seq_avx512_avail) { g_seq_avx512 = 0; return; }
    g_seq_avx512 = -1;
#ifdef SEQ_HAVE_AVX512_VARIANT
    if (use_avx512) {
        g_seq_read  = seq_read_bench_avx512;
        g_seq_write = seq_write_bench_avx512;
        g_seq_copy  = seq_copy_bench_avx512;
        g_seq_avx512 = 1;
    }
#else
    (void)use_avx512;
#endif
}

/* The random kernels of one regime, each paired with the chain build
 * of its own chain count. Kernel and build are only ever used through
 * such a pair - a kernel compiled for 14 chains on a buffer built for
 * 32 would follow valid pointers, but over the wrong segments. */
typedef struct {
    ReadFn  rd;  PrepFn rd_prep;
    WriteFn wr;  PrepFn wr_prep;
    CopyFn  cp;  PrepFn cp_prep;
} RndSet;
/* Private level (L2): everything in registers, clock every 8192 rounds. */
static const RndSet RND_SET_PRIV = {
    rnd_read_reg14,       rnd_prep_14,
    rnd_write_reg13,      rnd_prep_13,
    rnd_copy_reg12_priv,  rnd_prep_12
};
/* Shared levels (L3, DRAM): 32 chains for read and write, copy stays
 * on the register kernel; clock every 1024 rounds. */
static const RndSet RND_SET_SHARED = {
    rnd_read_arr32,        rnd_prep_32,
    rnd_write_arr32,       rnd_prep_32,
    rnd_copy_reg12_shared, rnd_prep_12
};

/* Kernel set for a sweep-table row, by the working set each physical
 * core ends up with (share[], its threads' chunks together) against
 * that core's OWN caches (l1[], l2[]). NULL means a core stays within
 * its L1, where there is no random bandwidth to measure (see above) -
 * the cell stays empty. One such core is enough: on a hybrid CPU the
 * E-cores carry a single chunk on a smaller L1 while the P-cores carry
 * two, and an aggregate in which only the E-cores are still in L1
 * shows several times the L2 figure. The register kernels likewise
 * apply for as long as any core holds its share in its L2. mult is 2
 * for copy (the chunk in src and in dst). */
static const RndSet *rnd_set_for(const size_t *share, const size_t *l1,
                                 const size_t *l2, int n, size_t mult) {
    int in_l2 = 0;
    for (int i = 0; i < n; i++) {
        size_t w = share[i] * mult;
        if (w == 0) continue;
        if (w <= l1[i]) return NULL;
        if (w <= l2[i]) in_l2 = 1;
    }
    return in_l2 ? &RND_SET_PRIV : &RND_SET_SHARED;
}

/* ─── Work plan (since 0.7.0) ────────────────────────────────────────
 *
 * Up to v6.1 there were two separate distribution models - run_*_mt()
 * split a total size evenly, run_*_private() gave each thread its own
 * fixed-size buffer - and neither knew about core assignment or L3
 * domains. Proportional L3 splitting across heterogeneous CCDs can't
 * be expressed in either of them.
 *
 * The work plan unifies this: a list of (offset, length, CPU) per
 * worker, built by one of the plan_* functions and executed by the
 * three run_*_plan functions. This gives exactly one place where
 * threads are created, pinned, and synchronized, and the distribution
 * strategy lives entirely in the plan. */
typedef struct {
    int    n;
    size_t off[MAX_THREADS];
    size_t len[MAX_THREADS];
    int    cpu[MAX_THREADS];   /* -1 = don't pin */
    size_t total;              /* sum of the lengths - for display/label */
} WorkPlan;

/* Even split of a total size (sweep table, DRAM). The last task gets
 * the remainder, so the sum exactly matches the test size. */
static void plan_split(WorkPlan *p, size_t size, int threads,
                       const Topology *topo) {
    p->n = 0; p->total = 0;
    if (threads < 1) threads = 1;
    if (threads > MAX_THREADS) threads = MAX_THREADS;
    size_t chunk = (size / (size_t)threads) & ~(size_t)63;
    if (chunk == 0) { threads = 1; chunk = size; }
    for (int i = 0; i < threads; i++) {
        size_t off = (size_t)i * chunk;
        p->off[i] = off;
        p->len[i] = (i == threads - 1) ? (size - off) : chunk;
        p->cpu[i] = (topo && topo->n_pin > 0)
                    ? topo->pin_order[i % topo->n_pin] : -1;
        p->total += p->len[i];
    }
    p->n = threads;
}

/* Private buffers of equal size (L1/L2). Since 0.7.0, one thread per
 * PHYSICAL core: L1 and L2 belong to the core, not the SMT thread -
 * two siblings each with a cache-sized buffer overbook the level by a
 * factor of two and thereby end up measuring the next one up. */
static void plan_private(WorkPlan *p, size_t size, int threads,
                         const Topology *topo, size_t bufbytes) {
    p->n = 0; p->total = 0;
    if (size == 0) return;
    int t = threads;
    if (topo && topo->phys_cores > 0 && t > topo->phys_cores)
        t = topo->phys_cores;
    if (t < 1) t = 1;
    if (t > MAX_THREADS) t = MAX_THREADS;
    /* threads * size must fit in the main buffer - the private buffers
     * are slices of it, nothing extra is allocated. */
    size_t fits = bufbytes / size;
    if (fits == 0) return;
    if (fits < (size_t)t) t = (int)fits;
    for (int i = 0; i < t; i++) {
        p->off[i] = (size_t)i * size;
        p->len[i] = size;
        p->cpu[i] = (topo && i < topo->phys_cores) ? topo->core_cpu[i] : -1;
        p->total += size;
    }
    p->n = t;
}

/* L3: each domain gets 75% of ITS OWN size (50% where one way exceeds
 * a large page, see l3_target()), distributed evenly across that
 * domain's physical cores.
 *
 * A common denominator across all domains (n_domains x 0.75 x smallest
 * L3) would be simpler, but on heterogeneous CCDs it would waste the
 * larger cache: on the 9950X3D, 96 and 32 MiB sit side by side;
 * proportional splitting gives 72 MiB on CCD0 and 24 MiB on CCD1
 * instead of 2 x 24 MiB. Both domains thus stay at their own fill -
 * exactly the condition the measurement point needs.
 *
 * Lower bound: each thread must process at least L3_MIN_CHUNK_X_L2
 * times its private L2, otherwise the L3 row ends up measuring L2. If
 * necessary, fewer threads run per domain; if even one isn't enough,
 * the function reports 0 and the level is skipped, rather than
 * reporting a wrong number. The reference is l2_max, the L2 of the
 * best-equipped core: on a hybrid CPU a chunk sized against the
 * smallest L2 still fits comfortably into a P-core's, and the row
 * would measure L2 on exactly those cores.
 *
 * for_copy halves budget AND min_chunk: Copy reads from src and writes
 * to dst at the same offset, so half the length per buffer keeps the
 * working set at the level fill instead of twice that (see the copy plans
 * in main()). Halving the lower bound alongside is not a softened
 * rule - the thread touches chunk/2 of src plus chunk/2 of dst, so the
 * full chunk still stands against its own L2. Both halvings together
 * keep the thread count identical to the read/write plan, which
 * sum_progress_steps() relies on. */
static int plan_l3(WorkPlan *p, const CacheInfo *c, const Topology *topo,
                   int threads, size_t bufbytes, int for_copy) {
    p->n = 0; p->total = 0;
    if (!topo || topo->n_domains < 1) return 0;
    size_t min_chunk = c->l2_max * L3_MIN_CHUNK_X_L2;
    if (for_copy) min_chunk /= 2;
    size_t off = 0;
    int n = 0;

    for (int d = 0; d < topo->n_domains; d++) {
        size_t budget = l3_target(topo->domain_l3[d], topo->domain_l3_ways[d]);
        if (for_copy) budget = (budget / 2) & ~(size_t)63;
        if (budget == 0) continue;
        int cores = topo->domain_cores[d];
        if (cores < 1) continue;
        /* Distribute the user's -t setting proportionally across domains. */
        if (threads < topo->phys_cores) {
            int share = threads * cores / (topo->phys_cores > 0 ? topo->phys_cores : 1);
            if (share < 1) share = 1;
            if (share < cores) cores = share;
        }
        while (cores > 1 && budget / (size_t)cores < min_chunk) cores--;
        size_t chunk = (budget / (size_t)cores) & ~(size_t)63;
        if (chunk < min_chunk) return 0;    /* level not measurable */

        for (int k = 0; k < cores && n < MAX_THREADS; k++) {
            if (off + chunk > bufbytes) return 0;
            /* the k-th physical core of THIS domain */
            int cpu = -1, seen = 0;
            for (int i = 0; i < topo->phys_cores; i++) {
                if (topo->core_domain[i] != d) continue;
                if (seen++ == k) { cpu = topo->core_cpu[i]; break; }
            }
            p->off[n] = off;
            p->len[n] = chunk;
            p->cpu[n] = cpu;
            p->total += chunk;
            off += chunk;
            n++;
        }
    }
    p->n = n;
    return n > 0;
}

/* ─── Summary progress counter (since 0.7.4) ─────────────────────────
 *
 * g_total must be known BEFORE the measurement, but whether a level is
 * measured at all (bw_ok, l3_ok, dram_valid) only results from the
 * same plan_* calls that later also drive the measurement itself. Up
 * to 0.7.3, the budget calculation flatly assumed four levels of
 * sum_steps steps each - but the DRAM-NT row ran along as a fifth
 * level as soon as run_seq was set (2 extra steps for Write and Copy),
 * without being budgeted for. As a result, the counter showed
 * [N+2/N] instead of [N/N] in every run with a sequential component.
 *
 * This function mirrors the skip and bw_ok logic of the measurement
 * loop in main() one to one, but measures nothing itself - only the
 * (cheap, pure) plan_* calls run along. It and the measurement loop
 * must be updated together whenever the level logic changes, similar
 * to how rnd_chain_starts()/rnd_chains_build() must produce the same
 * split (see there). */
static int sum_progress_steps(const CacheInfo *cache, const Topology *topo,
                              int threads, size_t max_size,
                              size_t dram_target, int dram_valid,
                              int run_seq, int run_rnd, int run_lat,
                              int dram_only) {
    int base_t = (threads > 1) ? threads : 1;
    WorkPlan l3plan;
    int l3_ok = plan_l3(&l3plan, cache, topo, base_t, max_size, 0);
    size_t sizes[SUM_ROWS] = {
        level_target(cache->l1), level_target(cache->l2),
        l3_ok ? l3plan.total : l3_target_max(cache, topo),
        dram_target, dram_target
    };
    int steps = 0;
    for (int l = 0; l < SUM_ROWS; l++) {
        /* DRAM Test only shows the DRAM/DRAM-NT row - L1/L2/L3 aren't
         * even visited. */
        if (dram_only && l < 3) continue;
        if (l >= 3 && !dram_valid) continue;
        if (l == 2 && !l3_ok && !run_lat) continue;
        /* L1 has no random columns - with random alone the row has
         * nothing to show. */
        if (l == 0 && !run_seq && !run_lat) continue;
        size_t sz = sizes[l];
        if (sz == 0) continue;

        int bw_ok = 1;
        if (run_seq || run_rnd) {
            if (l < 2) {
                WorkPlan p;
                plan_private(&p, sz, base_t, topo, max_size);
                if (p.n <= 0) bw_ok = 0;
            } else if (l == 2) {
                bw_ok = l3_ok;
            } else {
                if (sz > max_size) bw_ok = 0;
            }
        } else {
            bw_ok = 0;
        }
        if (!bw_ok && !run_lat) continue;

        /* Must exactly match the progress() calls in the measurement
         * block: DRAM NT (l==4) measures only Write+Copy, all other
         * levels Read+Write+Copy; random skips l==4 and L1 (l==0),
         * latency skips l==4. */
        if (run_seq && bw_ok && l == 4) steps += 2;
        else if (run_seq && bw_ok)      steps += 3;
        if (run_rnd && bw_ok && l != 4 && l != 0) steps += 3;
        if (run_lat && l != 4)          steps += 1;
    }
    return steps;
}

/* Random kernel sets for one sweep-table row: *rw for Read and Write,
 * *cp for Copy (which touches the chunk in src AND in dst, so its
 * working set is twice as large). Either may come back NULL - the cell
 * is then not measured and gets no progress() call. Used by both the
 * step count and the measurement loop in main(), so the two can't
 * drift apart.
 *
 * What counts is the working set of each physical CORE, summed from
 * the plan itself: plan_split() fills the cores first and then their
 * SMT siblings, so the cores carry different numbers of chunks
 * whenever the thread count isn't a multiple of the core count (hybrid
 * CPUs, a reduced -t). A worker without a known core (--nopin) counts
 * as a core of its own; it and every core whose caches weren't
 * detected are judged against the largest L1/L2 in the system. */
static void sweep_rnd_sets(const WorkPlan *plan, const Topology *topo,
                           const CacheInfo *cache,
                           const RndSet **rw, const RndSet **cp) {
    /* One slot per physical core, plus one for the smallest chunk of
     * the workers without a core. */
    size_t share[MAX_TOPO_CPUS + 1], l1[MAX_TOPO_CPUS + 1], l2[MAX_TOPO_CPUS + 1];
    int n = (topo && topo->phys_cores > 0) ? topo->phys_cores : 0;
    if (n > MAX_TOPO_CPUS) n = MAX_TOPO_CPUS;
    for (int k = 0; k < n; k++) {
        share[k] = 0;
        l1[k] = topo->core_l1[k] ? topo->core_l1[k] : cache->l1_max;
        l2[k] = topo->core_l2[k] ? topo->core_l2[k] : cache->l2_max;
    }
    share[n] = 0; l1[n] = cache->l1_max; l2[n] = cache->l2_max;
    for (int i = 0; i < plan->n; i++) {
        int cpu  = g_nopin ? -1 : plan->cpu[i];
        int core = (n > 0 && cpu >= 0 && cpu < MAX_TOPO_CPUS)
                   ? topo->cpu_core[cpu] : -1;
        if (core >= 0 && core < n)
            share[core] += plan->len[i];
        else if (share[n] == 0 || plan->len[i] < share[n])
            share[n] = plan->len[i];
    }
    *rw = rnd_set_for(share, l1, l2, n + 1, 1);
    *cp = rnd_set_for(share, l1, l2, n + 1, 2);
}

typedef struct {
    ReadFn  rfn; WriteFn wfn; CopyFn cfn; PrepFn prep;
    char   *buf; char *src;
    size_t  size; double result;
    int     cpu;
    int     slot;              /* row in g_bench_win (per-window log) */
    StartBarrier *bar;
} Job;

/* The order in the worker is deliberate: pin, then prepare, then
 * barrier, then measure.
 *  - Pin BEFORE everything else, so the chain build also runs on the
 *    core the measurement will later happen on (otherwise it pulls the
 *    buffer into a foreign core's cache hierarchy).
 *  - Barrier AFTER preparation, otherwise early-finishing threads
 *    would already be measuring while others are still building
 *    chains. */
static void *job_thread(void *arg) {
    Job *j = (Job *)arg;
    g_bench_slot = j->slot;
    PinState pin = pin_to_cpu(j->cpu);
    /* The chain lives in whichever buffer the address sequence comes
     * from - for Copy that's src, otherwise buf. */
    if (j->prep) j->prep(j->cfn ? j->src : j->buf, j->size);
    barrier_wait(j->bar);
    if (j->rfn)      j->result = j->rfn(j->buf, j->size);
    else if (j->wfn) j->result = j->wfn(j->buf, j->size);
    else if (j->cfn) j->result = j->cfn(j->buf, j->src, j->size);
    pin_restore(&pin);
    return NULL;
}

/* Shared execution path. The aggregate is the sum of the individual
 * results; a kernel that reports -1 (region too small) counts as 0
 * instead of skewing the aggregate. If NO thread delivers a value, the
 * point itself counts as not measured (-1, shown as an empty cell) -
 * a random kernel whose fixed chain count doesn't fit the chunk. */
static double run_plan(const WorkPlan *p, ReadFn rfn, WriteFn wfn, CopyFn cfn,
                       PrepFn prep, char *buf, char *src) {
    if (p->n <= 0) return -1.0;
    /* Fix the window count ONCE for the whole point, from the largest
     * sub-task: the per-window aggregate (below) requires that all
     * threads fill the same number of windows. The largest sub-task
     * dictates the smallest window count - seq_runs_for() decreases
     * with size - so no thread measures more windows than its own
     * size justifies. */
    size_t maxlen = 0;
    for (int i = 0; i < p->n; i++) if (p->len[i] > maxlen) maxlen = p->len[i];
    g_bench_runs = seq_runs_for(maxlen);
    __atomic_store_n(&g_bench_win_n, 0, __ATOMIC_RELAXED);
    if (p->n == 1 && p->cpu[0] < 0) {
        double r;
        g_bench_slot = 0;
        if (prep) prep((cfn ? src : buf) + p->off[0], p->len[0]);
        if      (rfn) r = rfn(buf + p->off[0], p->len[0]);
        else if (wfn) r = wfn(buf + p->off[0], p->len[0]);
        else          r = cfn(buf + p->off[0], src + p->off[0], p->len[0]);
        bench_rate_spread(1);
        return (r > 0) ? r : -1.0;
    }
    pthread_t tid[MAX_THREADS];
    Job jobs[MAX_THREADS];
    StartBarrier bar = { 0, 0, p->n };
    DoneCount    done = { 0, p->n };
    /* From here on the kernels can synchronize via bench_sync() and
     * report done via bench_done_mark() - only ever one plan runs at a
     * time. Both pointers are set BEFORE pthread_create(), otherwise a
     * fast thread could still see them as NULL. */
    g_bench_bar  = &bar;
    g_bench_done = &done;
    int started = 0;
    for (int i = 0; i < p->n; i++) {
        jobs[i].rfn = rfn; jobs[i].wfn = wfn; jobs[i].cfn = cfn;
        jobs[i].prep = prep;
        jobs[i].buf  = buf + p->off[i];
        jobs[i].src  = src ? src + p->off[i] : NULL;
        jobs[i].size = p->len[i];
        jobs[i].cpu  = p->cpu[i];
        jobs[i].bar  = &bar;
        jobs[i].slot = i;
        jobs[i].result = 0;
        if (pthread_create(&tid[i], NULL, job_thread, &jobs[i]) != 0) break;
        started++;
    }
    /* If pthread_create fails partway through, the barrier would wait
     * on threads that were never created - lower the target
     * accordingly, otherwise the run hangs. */
    if (started < p->n) {
        __atomic_store_n(&bar.target,  started, __ATOMIC_SEQ_CST);
        __atomic_store_n(&done.target, started, __ATOMIC_SEQ_CST);
    }
    double total = 0;
    int measured = 0;
    for (int i = 0; i < started; i++) {
        pthread_join(tid[i], NULL);
        if (jobs[i].result > 0) { total += jobs[i].result; measured++; }
    }
    g_bench_bar = NULL; g_bench_done = NULL;
    bench_rate_spread(started);
    return (measured > 0) ? total : -1.0;
}

static double run_read_plan(const WorkPlan *p, ReadFn fn, PrepFn prep, char *buf) {
    return run_plan(p, fn, NULL, NULL, prep, buf, NULL);
}
static double run_write_plan(const WorkPlan *p, WriteFn fn, PrepFn prep, char *buf) {
    return run_plan(p, NULL, fn, NULL, prep, buf, NULL);
}
static double run_copy_plan(const WorkPlan *p, CopyFn fn, PrepFn prep,
                            char *dst, char *src) {
    return run_plan(p, NULL, NULL, fn, prep, dst, src);
}

/* L3 bandwidth over several physical placements. Even without conflict
 * misses the L3 bandwidth depends on which physical pages a buffer got:
 * on the 9800X3D it varied by 2-3.6% (CV) between process starts, flat
 * within one process, and the columns grouped by buffer (buf_a vs. the
 * copy pair). One placement per process makes that a lottery; the mean
 * over L3_PLACEMENTS buffer sets averages it out. Each set is a plan of
 * its own over buf_a (read/write, copy source) and buf_b (copy
 * destination, same offsets): set 0 at the start of the buffers, the
 * others on pages of their own further up - next to each other, or,
 * where the L3 has page colours, on pages chosen per colour
 * (col_l3_places()). Random kernels run for BENCH_SEC / n per set so
 * the row keeps its runtime; sequential points are window-based and run
 * in full per set. Mean, not median: the placements are samples of one
 * distribution, not outliers to be filtered. */
#define L3_PLACEMENTS 8
typedef struct {
    int      n;                     /* sets in use, 0 = no L3 bandwidth row */
    WorkPlan rw[L3_PLACEMENTS];     /* read/write plan of set k (buf_a) */
    WorkPlan cp[L3_PLACEMENTS];     /* copy plan of set k (buf_b <- buf_a) */
} L3Places;

/* Where a copy destination sits relative to its source. AMD's L1D way
 * predictor tags each line with a hash of the virtual address bits
 * 12-27 (uTag). When dst - src leaves those bits clear, every source
 * line and its destination line share a set AND a uTag and keep
 * evicting each other. Windows places two equal large-page allocations
 * back to back - buf_b = buf_a + 2 GiB - and hit exactly that: on Zen
 * 4, L1 Copy fell to a third, L2 Copy by 11%, L2 Random Copy by 29%,
 * with Read and Write unaffected. glibc pads each allocation by 2 MiB
 * (-2050 MiB), which is why Linux never showed it. Measured on a 7950X
 * with source and destination in one allocation: every distance with
 * bit 21 set ran at full speed (2, 14, 258, 2050 MiB), 128 MiB lost
 * 40%, 256 MiB to 2 GiB two thirds. Each copy destination is therefore
 * allocated COPY_DST_SHIFT larger and moved up by it when bit 21 of the
 * distance is clear - adding exactly 2^21 then sets that bit without a
 * carry, whatever the alignment. Distances that already have it stay
 * as they are, so Linux keeps its placement. */
#define COPY_DST_SHIFT (2*MB)
static char *copy_dst_place(const char *src, char *dst_base) {
    uintptr_t d = (uintptr_t)dst_base - (uintptr_t)src;
    return (d & COPY_DST_SHIFT) ? dst_base : dst_base + COPY_DST_SHIFT;
}

static double run_l3_places(const L3Places *pl, char *buf_a, char *buf_b,
                            ReadFn rfn, WriteFn wfn, CopyFn cfn, PrepFn prep) {
    double saved = BENCH_SEC, sum = 0.0;
    int m = 0;
    if (pl->n < 1) return -1.0;
    BENCH_SEC = saved / pl->n;
    for (int k = 0; k < pl->n; k++) {
        double r = cfn ? run_plan(&pl->cp[k], NULL, NULL, cfn, prep, buf_b, buf_a)
                       : run_plan(&pl->rw[k], rfn, wfn, NULL, prep, buf_a, NULL);
        if (r > 0) { sum += r; m++; }
    }
    BENCH_SEC = saved;
    return (m > 0) ? sum / m : -1.0;
}


/* ─── Latency (pointer chasing) ──────────────────────────────────────
 *
 * Single-threaded by definition, pinned to ONE core for the whole run.
 * Which core is decided by topo_pick_latency_core(): a core of the
 * largest L3 domain (on heterogeneous 3D-V-Cache CPUs the scheduler
 * would otherwise move the thread onto the frequency CCD, and the
 * curve would bend at the SMALL L3 boundary while the header reports
 * the large one), and within that domain the best-equipped core (on a
 * P+E hybrid a P-core on both operating systems).
 *
 * ─── The latency block (since 0.9.0) ─────────────────────────────────
 *
 * Up to 0.8.6 every latency measurement allocated a buffer of its own
 * and freed it again. Whether that buffer ended up on large pages was
 * decided anew each time, depended on what the bandwidth buffers had
 * left of the address space and of physical memory, and was never
 * reported in the summary. The latency figure followed: the same
 * machine delivered 10.7 or 19.5 ns of L3 latency depending on the
 * page mode of a buffer nobody looked at.
 *
 * Now ONE block is allocated at program start, before buf_a/buf_b,
 * faulted in on the latency core, and used for every latency
 * measurement of the run - a chain of the required size is built in
 * its first bytes each time. Its share of large pages is determined
 * once and reported (summary footer, CSV header). The peak memory
 * demand is unchanged; the block is merely held for the whole run
 * instead of being requested again for every point. */
typedef struct {
    size_t  *buf;
    size_t   bytes;
    int      cpu;       /* logical CPU the measurements are pinned to */
    int      thp_pct;   /* share on large pages in percent, -1 = unknown */
    PageMode mode;
    /* Order of the block's 2-MiB pages for the chains, NULL = address
     * order. Set by col_lat_order() where the L3 has page colours: the
     * pages alternate between the colours, so every chain - built over
     * the first pages of this order - fills them evenly. */
    int     *pg;
    int      npg;       /* entries in pg[] = whole pages of the block */
} LatBlock;
static LatBlock g_lat = { NULL, 0, -1, -1, PAGE_UNKNOWN, NULL, 0 };
/* Size of the chain the latency block currently holds (bench_latency()
 * leaves it intact after measuring), 0 = none. The Benchmark walks the
 * DRAM chain of the last summary run again under load instead of
 * building a second one - see bench_latency_reuse(). */
static size_t g_lat_chain = 0;
/* Element the chain starts at: 0 in address order, otherwise the first
 * element of the first page in g_lat.pg[]. */
static size_t g_lat_start = 0;

/* Allocates and faults in the latency block. Must run BEFORE any other
 * large allocation: under Linux the share of large pages is read from
 * the process-wide smaps_rollup, which describes this block alone only
 * as long as nothing else has been faulted in. Returns 0 on failure. */
static int lat_block_init(size_t bytes, int cpu) {
    /* With --nopin there is no fixed core; the footer and the CSV then
     * say so instead of naming one. */
    if (g_nopin) cpu = -1;
    g_lat.buf = NULL; g_lat.bytes = 0; g_lat.cpu = cpu;
    g_lat.thp_pct = -1; g_lat.mode = PAGE_UNKNOWN;
    g_lat.pg = NULL; g_lat.npg = 0;
    g_lat_chain = 0; g_lat_start = 0;
    if (bytes < 2 * sizeof(size_t)) return 0;

    /* The block's allocation must not decide the page mode reported for
     * the bandwidth buffers - under Windows mem_alloc() updates the
     * process-wide mode on every call. */
    PageMode saved_mode = g_page_mode;
    PinState pin = pin_to_cpu(cpu);
    size_t *p = (size_t *)mem_alloc(bytes);
    if (p) {
        size_t n = bytes / sizeof(size_t);
        for (size_t i = 0; i < n; i++) p[i] = i;
    }
    pin_restore(&pin);
    int alloc_large = g_alloc_large;
    PageMode alloc_mode = g_page_mode;
    g_page_mode = saved_mode;
    if (!p) return 0;
    g_lat.buf = p; g_lat.bytes = bytes;

#ifdef _WIN32
    /* A region is either made of large pages entirely or not at all. */
    (void)alloc_mode;
    g_lat.mode = (alloc_large == 1) ? PAGE_LARGE : PAGE_SMALL;
#else
    (void)alloc_large;
    if (alloc_mode == PAGE_SMALL) {      /* posix_memalign fell back */
        g_lat.mode = PAGE_SMALL;
        return 1;
    }
    long long now = thp_bytes_now();
    if (now >= 0) {
        unsigned long long huge = (unsigned long long)now;
        huge = (huge > g_thp_base) ? huge - g_thp_base : 0;
        if (huge > (unsigned long long)bytes) huge = (unsigned long long)bytes;
        g_lat_thp_bytes = huge;
        g_lat.thp_pct = (int)(huge * 100ULL / (unsigned long long)bytes);
        g_lat.mode = (g_lat.thp_pct >= 90) ? PAGE_LARGE : PAGE_SMALL;
    }
#endif
    return 1;
}

static void lat_block_free(void) {
    mem_free(g_lat.buf, g_lat.bytes);
    free(g_lat.pg);
    g_lat.buf = NULL; g_lat.bytes = 0;
    g_lat.pg = NULL; g_lat.npg = 0;
    g_lat_chain = 0; g_lat_start = 0;
}

/* Page mode of the latency block as text, same wording as the Pages
 * line of the system block. */
static const char *lat_pages_str(void) {
    static char buf[64];
    const char *base;
    switch (g_lat.mode) {
        case PAGE_LARGE: base = "2 MiB large pages"; break;
        case PAGE_SMALL: base = "4 KiB pages";       break;
        default:         return "unknown";
    }
    if (g_lat.thp_pct >= 0) {
        snprintf(buf, sizeof(buf), "%s (%d%% THP)", base, g_lat.thp_pct);
        return buf;
    }
    return base;
}

/* Sattolo instead of Fisher-Yates plus a rebuild pass: Sattolo's
 * algorithm (j from [0, i-1], i.e. STRICTLY less than i) produces a
 * random permutation that, as the mapping i -> chain[i], is guaranteed
 * to be ONE single cycle over all elements. The pointer chain is thus
 * immediately ready.
 *
 * splitmix64 instead of rand(): the old combination of two rand()
 * values with modulo was both biased and dependent on the RAND_MAX of
 * the respective libc - i.e. platform-dependent. The seed stays fixed,
 * so runs remain reproducible.
 *
 * The chain is built in the first size_bytes of the latency block and
 * walked once completely before the timed loop, so every measurement
 * starts from the same state regardless of what the block held
 * before. */
/* Background load the latency walk runs under, if any (Loaded Latency,
 * Benchmark). lat_chain_time() reads how much the background threads
 * have written right before and right after its timed window, so the
 * reported background bandwidth covers exactly the time the latency
 * was measured in - not the chain build, not the warm-up walk. */
struct LoadJob;
typedef struct {
    const struct LoadJob *jobs;   /* NULL = no background load */
    int      n;
    uint64_t bytes;               /* written during the last timed window */
    uint64_t ns;                  /* length of that window */
} LoadWatch;
static LoadWatch g_load_watch = { NULL, 0, 0, 0 };
static uint64_t loadgen_bytes(const struct LoadJob *jobs, int n);

/* The timed walk over a finished chain, starting at g_lat_start, for
 * `sec` seconds. */
static double lat_chain_time(const size_t *chain, double sec) {
    volatile size_t pos = g_lat_start;
    uint64_t iters = 0;
    uint64_t b0 = g_load_watch.jobs ? loadgen_bytes(g_load_watch.jobs, g_load_watch.n) : 0;
    uint64_t t0 = ns_now(), deadline = t0 + (uint64_t)(sec*1e9);
    while (ns_now() < deadline) {
        for (size_t i = 0; i < 512; i++) pos = chain[pos];
        iters += 512;
    }
    uint64_t t1 = ns_now(); (void)pos;
    if (g_load_watch.jobs) {
        g_load_watch.bytes = loadgen_bytes(g_load_watch.jobs, g_load_watch.n) - b0;
        g_load_watch.ns    = t1 - t0;
    }
    return (double)(t1-t0) / (double)iters;
}

/* Element e of the chain in page order (g_lat.pg[]) -> its index in the
 * block. Without an order, and for the partial last page, e itself. */
#define LAT_PG_SHIFT 18   /* elements per 2-MiB page: 2^21 / sizeof(size_t) */
static inline size_t lat_idx(size_t e) {
    size_t p = e >> LAT_PG_SHIFT;
    if (!g_lat.pg || p >= (size_t)g_lat.npg) return e;
    return ((size_t)g_lat.pg[p] << LAT_PG_SHIFT) | (e & (((size_t)1 << LAT_PG_SHIFT) - 1));
}

/* The chain is a Sattolo cycle over the first n elements in page order:
 * built over element numbers, then turned into block indices. In
 * address order (no g_lat.pg) that is the same chain as before the page
 * order existed. */
static double bench_latency(size_t size_bytes) {
    size_t n = size_bytes / sizeof(size_t);
    if (n < 2 || !g_lat.buf || size_bytes > g_lat.bytes) return -1.0;
    size_t *chain = g_lat.buf;
    g_lat_chain = 0;
    for (size_t i = 0; i < n; i++) chain[lat_idx(i)] = i;
    uint64_t st = 0x5A5A5A5A5A5A5A5AULL;
    for (size_t i = n - 1; i > 0; i--) {
        size_t j = (size_t)sm64_below(&st, (uint64_t)i);   /* j < i */
        size_t *ci = &chain[lat_idx(i)], *cj = &chain[lat_idx(j)];
        size_t tmp = *ci; *ci = *cj; *cj = tmp;
    }
    if (g_lat.pg)
        for (size_t i = 0; i < n; i++) {
            size_t *c = &chain[lat_idx(i)];
            *c = lat_idx(*c);
        }
    g_lat_start = lat_idx(0);
    g_lat_chain = size_bytes;
    volatile size_t pos = g_lat_start;
    for (size_t i = 0; i < n; i++) pos = chain[pos];
    (void)pos;
    return lat_chain_time(chain, BENCH_SEC);
}

/* Loaded latency: walks the chain the latency block still holds (the
 * DRAM point of the last summary run in the Benchmark, the idle point
 * of the same scope in [8]) instead of building a new one - at 8x L3
 * the build and the warm pass take far longer than the measurement
 * itself, and the chain is the same Sattolo cycle either way (fixed
 * seed). A fixed warm-up walk lets the background load reach its
 * steady state before the clock starts. Each load level is measured
 * LOADLAT_REPS times with a fresh background load (loadlat_measure()),
 * so one window here is that share of BENCH_SEC - the timed total per
 * level stays the same. Pinned to the latency core like
 * bench_latency_pinned(). -1.0 if the block does not hold a chain of
 * exactly this size. */
#define LOADLAT_WARM_NS 300000000ULL   /* 300 ms untimed walk under load */
#define LOADLAT_REPS    3
static double bench_latency_reuse(size_t size_bytes) {
    if (!g_lat.buf || g_lat_chain != size_bytes) return -1.0;
    PinState p = pin_to_cpu(g_lat.cpu);
    const size_t *chain = g_lat.buf;
    volatile size_t pos = g_lat_start;
    uint64_t deadline = ns_now() + LOADLAT_WARM_NS;
    while (ns_now() < deadline)
        for (size_t i = 0; i < 512; i++) pos = chain[pos];
    (void)pos;
    double r = lat_chain_time(chain, BENCH_SEC / LOADLAT_REPS);
    pin_restore(&p);
    return r;
}

/* Pinning deliberately also covers building the pointer chain, not
 * just the actual measurement loop: otherwise the shuffle and filling
 * chain[] run on a different core and pull the buffer into that core's
 * cache hierarchy - the subsequent measurement would then start on the
 * target core with a cold cache and would deliver inflated values for
 * cache-resident sizes. */
static double bench_latency_pinned(size_t size_bytes) {
    PinState p = pin_to_cpu(g_lat.cpu);
    double r = bench_latency(size_bytes);
    pin_restore(&p);
    return r;
}

/* ─── L3 page colours (since 0.10.4) ──────────────────────────────────
 *
 * Where one way of the L3 spans several large pages (9800X3D, 9950X3D:
 * 96 MiB, 16 ways, 6 MiB per way), a 2-MiB page does not reach every
 * set: it covers one of way/page = 3 groups of sets, its "colour", which
 * follows from its physical address. A working set fills the L3 only as
 * far as its pages spread over the colours. Pages of ONE colour hold at
 * most a third of the cache - 48 MiB of them measured 30-32 ns of L3
 * latency instead of 10-11 (9800X3D under Linux, 9950X3D under Windows),
 * the same 48 MiB spread evenly 10-11 ns, and even 72 and 90 MiB stayed
 * there.
 *
 * Which colours a buffer gets is up to the operating system. After
 * memory has been churned through (a stress test committing nearly all
 * RAM), Windows hands out large pages in long runs of the same colour,
 * 80-120 MiB at a stretch; the first 48 MiB of the latency block were
 * then all one colour, L3 latency read 30 ns and the cache score lost
 * a fifth until the next reboot. Linux mixes them, but by chance.
 *
 * So RAMmler sorts its pages itself, by timing alone (physical
 * addresses are not available to a program under Windows): a page
 * belongs to colour c if walking a reference set of colour c - more
 * pages of that colour than the L3 has ways - evicts it. The latency
 * chains then run over pages that alternate between the colours
 * (col_lat_order()), and the L3 bandwidth chunks are placed on pages
 * chosen so each colour gets the same share (col_place_sets()). Sorting
 * runs once per run on the latency core, well under a second, and only where
 * way/page is a whole number of at least two and the pages are large;
 * everywhere else nothing changes. Being timing alone, it can be thrown
 * off by other load on the machine, so a failed search is repeated once
 * from scratch after a pause (COL_ATTEMPTS, COL_RETRY_MS). */
#define COL_PAGE     ((size_t)2 * 1024 * 1024)
#define COL_LINES    ((int)(COL_PAGE / 64))
#define COL_PROBE    256     /* lines per page timed to see if it was evicted */
#define COL_MAX_K    8
#define COL_MAX_MAPS 4
#define COL_SAMPLE   144     /* pages the reference sets are searched in */
#define COL_REF_MAX  64
#define COL_BATCH    8       /* pages tested against a reference at once */
#define COL_TRIES    6
#define COL_ATTEMPTS 2       /* searches for the reference sets before giving up */
#define COL_RETRY_MS 2000    /* pause before the next one: lets a disturbance pass */
#define COL_WARM_MS  50      /* load after the pause, the core clocked down in it */

typedef struct {
    int      k;                       /* colours, 0 = off */
    int      ways;
    int      cpu;                     /* sorting runs pinned here */
    unsigned char dom_on[MAX_DOMAINS];/* domains whose L3 has these colours */
    double   thr_ns;                  /* timed probe above this = evicted */
    int      n_maps;
    char    *base[COL_MAX_MAPS];
    int      npg[COL_MAX_MAPS];
    int      first[COL_MAX_MAPS];     /* global index of the map's page 0 */
    int      total;
    signed char   *col;               /* per page, -1 = not sorted yet */
    unsigned char *ring;              /* per page: probe ring written */
    int      ref[COL_MAX_K][COL_REF_MAX];
    int      nref[COL_MAX_K];
    int      sorted;                  /* pages sorted (report) */
    uint64_t ns;                      /* time spent sorting (report) */
} ColState;
static ColState g_col;

/* What the last run did, for the summary note and the CSV header:
 * state 0 = L3 without page colours (nothing to do), 1 = sorted and
 * balanced, -1 = colours expected but not determined (address order). */
typedef struct { int state, k, pages; double sec; } ColReport;
static ColReport g_col_rep = { 0, 0, 0, 0.0 };

static unsigned short g_col_perm[COL_LINES]; /* all lines of a page, random order */
static int g_col_line[COL_PROBE];    /* line numbers of the probe ring */

static int topo_phys_of_cpu(const Topology *topo, int cpu);

static int col_dom_of_cpu(const Topology *topo, int cpu) {
    if (!topo || cpu < 0 || cpu >= MAX_TOPO_CPUS) return -1;
    int c = topo->cpu_core[cpu];
    if (c < 0) c = topo_phys_of_cpu(topo, cpu);
    return (c >= 0 && c < topo->phys_cores) ? topo->core_domain[c] : -1;
}

/* Colours of one domain's L3: way size / page size when that is a whole
 * number of at least two, else 0. */
static int col_k_of(const Topology *topo, int d) {
    int w = topo->domain_l3_ways[d];
    if (w <= 0) return 0;
    size_t way = topo->domain_l3[d] / (size_t)w;
    if (way % COL_PAGE != 0) return 0;
    size_t k = way / COL_PAGE;
    return (k >= 2 && k <= COL_MAX_K) ? (int)k : 0;
}

/* Largest L3 of one domain - the latency pages are spread over the
 * colours up to twice that, past the end of the cache. */
static size_t l3_largest(const Topology *topo) {
    size_t m = 0;
    for (int d = 0; topo && d < topo->n_domains; d++)
        if (topo->domain_l3[d] > m) m = topo->domain_l3[d];
    return m;
}

/* Starts a sort for this run: decides the colours from the domain of the
 * latency core. Returns them, 0 = nothing to sort. */
static int col_begin(const Topology *topo) {
    memset(&g_col, 0, sizeof(g_col));
    g_col_rep.state = 0; g_col_rep.k = 0; g_col_rep.pages = 0; g_col_rep.sec = 0.0;
    if (!topo || g_nopin || topo->lat_cpu < 0) return 0;
    int d = col_dom_of_cpu(topo, topo->lat_cpu);
    if (d < 0) return 0;
    int k = col_k_of(topo, d);
    if (k == 0) return 0;
    g_col.k    = k;
    g_col.ways = topo->domain_l3_ways[d];
    g_col.cpu  = topo->lat_cpu;
    for (int i = 0; i < topo->n_domains && i < MAX_DOMAINS; i++)
        g_col.dom_on[i] = (col_k_of(topo, i) == k);
    g_col_rep.state = -1;
    g_col_rep.k     = k;
    static int lines_ready = 0;
    if (!lines_ready) {
        /* All lines of a page in random order, the same for every page;
         * the first COL_PROBE of them form the probe ring */
        for (int i = 0; i < COL_LINES; i++) g_col_perm[i] = (unsigned short)i;
        uint64_t st = 0xC0105EEDULL;
        for (int i = 0; i < COL_LINES - 1; i++) {
            int j = i + (int)sm64_below(&st, (uint64_t)(COL_LINES - i));
            unsigned short t = g_col_perm[i]; g_col_perm[i] = g_col_perm[j]; g_col_perm[j] = t;
        }
        for (int i = 0; i < COL_PROBE; i++) g_col_line[i] = g_col_perm[i];
        lines_ready = 1;
    }
    return k;
}

/* Adds a buffer whose pages may be sorted (2-MiB aligned, on large
 * pages; only whole pages count). Returns its map number, -1 if not. */
static int col_map_add(void *base, size_t bytes) {
    if (!g_col.k || g_col.col || !base || g_col.n_maps >= COL_MAX_MAPS) return -1;
    if (((uintptr_t)base & (COL_PAGE - 1)) != 0 || bytes < COL_PAGE) return -1;
    int m = g_col.n_maps++;
    g_col.base[m]  = (char *)base;
    g_col.npg[m]   = (int)(bytes / COL_PAGE);
    g_col.first[m] = g_col.total;
    g_col.total   += g_col.npg[m];
    return m;
}

static char *col_addr(int g) {
    for (int m = 0; m < g_col.n_maps; m++)
        if (g >= g_col.first[m] && g < g_col.first[m] + g_col.npg[m])
            return g_col.base[m] + (size_t)(g - g_col.first[m]) * COL_PAGE;
    return NULL;
}

/* Writes the probe ring (a pointer cycle over the probe lines) into a
 * page. Overwrites buffer contents, which nothing reads before the
 * kernels or chain builders write them anew. */
static void col_ring(int g) {
    if (g_col.ring[g]) return;
    char *p = col_addr(g);
    for (int i = 0; i < COL_PROBE; i++)
        *(char **)(p + (size_t)g_col_line[i] * 64) =
            p + (size_t)g_col_line[(i + 1) % COL_PROBE] * 64;
    g_col.ring[g] = 1;
}

/* Walks the probe ring once; ns per line. */
static double col_probe(int g) {
    char *p = col_addr(g) + (size_t)g_col_line[0] * 64;
    uint64_t t0 = ns_now();
    for (int i = 0; i < COL_PROBE; i++) p = *(char **)p;
    uint64_t t1 = ns_now();
    __asm__ __volatile__("" :: "r"(p));
    return (double)(t1 - t0) / COL_PROBE;
}

/* Reads every line of a page in random order, independent loads. The
 * caches spread the lines of one offset over slices and sets by a hash,
 * so a reference must cover whole pages; in address order the prefetcher
 * fetches them as a stream and the caches keep such lines at low
 * priority - they then hardly evict anything. */
static void col_touch(int g) {
    const char *p = col_addr(g);
    uint64_t a0 = 0, a1 = 0, a2 = 0, a3 = 0;
    for (int i = 0; i < COL_LINES; i += 4) {
        a0 ^= *(const uint64_t *)(p + (size_t)g_col_perm[i + 0] * 64);
        a1 ^= *(const uint64_t *)(p + (size_t)g_col_perm[i + 1] * 64);
        a2 ^= *(const uint64_t *)(p + (size_t)g_col_perm[i + 2] * 64);
        a3 ^= *(const uint64_t *)(p + (size_t)g_col_perm[i + 3] * 64);
    }
    __asm__ __volatile__("" :: "r"(a0 ^ a1 ^ a2 ^ a3));
}

/* gone[i] = 1 if q[i] was evicted by `rounds` passes over ref. */
static void col_evict(const int *q, int n, const int *ref, int nr, int rounds,
                      unsigned char *gone) {
    for (int r = 0; r < 2; r++)
        for (int i = 0; i < n; i++) col_probe(q[i]);
    for (int r = 0; r < rounds; r++)
        for (int j = 0; j < nr; j++) col_touch(ref[j]);
    for (int i = 0; i < n; i++) gone[i] = col_probe(q[i]) > g_col.thr_ns;
}

/* Grows a cyclic set from cand[] until it starts to evict itself - one
 * colour then holds more pages than the L3 has ways - and returns the
 * pages that missed (that colour), 0 if none. */
static int col_grow(const int *cand, int nc, int *out) {
    static unsigned char ev[COL_SAMPLE];
    if (nc > COL_SAMPLE) nc = COL_SAMPLE;
    for (int m = g_col.ways + 1; m <= nc; m += 2) {
        memset(ev, 0, (size_t)m);
        for (int r = 0; r < 3; r++)
            for (int i = 0; i < m; i++) {
                if (r > 0 && col_probe(cand[i]) > g_col.thr_ns) ev[i]++;
                col_touch(cand[i]);
            }
        int k = 0;
        for (int i = 0; i < m; i++)
            if (ev[i] == 2 && k < COL_REF_MAX) out[k++] = cand[i];
        if (k >= g_col.ways - 4) return k;
    }
    return 0;
}

static void col_shuffle(int *v, int n, uint64_t *st) {
    for (int i = n - 1; i > 0; i--) {
        int j = (int)sm64_below(st, (uint64_t)i + 1), t = v[i];
        v[i] = v[j]; v[j] = t;
    }
}

/* Sorts n pages (q[] is reordered): against each reference in turn, the
 * pages no reference evicts are the last colour. */
static void col_sort_batch(int *q, int n) {
    unsigned char gone[COL_BATCH];
    for (int i = 0; i < n; i++) col_ring(q[i]);
    for (int c = 0; c < g_col.k - 1 && n > 0; c++) {
        col_evict(q, n, g_col.ref[c], g_col.nref[c], 2, gone);
        int m = 0;
        for (int i = 0; i < n; i++) {
            if (gone[i]) { g_col.col[q[i]] = (signed char)c; g_col.sorted++; }
            else q[m++] = q[i];
        }
        n = m;
    }
    for (int i = 0; i < n; i++) { g_col.col[q[i]] = (signed char)(g_col.k - 1); g_col.sorted++; }
}

/* Sorts pages [from, to) of map m that aren't sorted yet. */
static void col_sort_range(int m, int from, int to) {
    if (m < 0 || !g_col.col) return;
    if (to > g_col.npg[m]) to = g_col.npg[m];
    int q[COL_BATCH], n = 0;
    uint64_t t0 = ns_now();
    for (int p = from; p < to; p++) {
        int g = g_col.first[m] + p;
        if (g_col.col[g] >= 0) continue;
        q[n++] = g;
        if (n == COL_BATCH) { col_sort_batch(q, n); n = 0; }
    }
    if (n > 0) col_sort_batch(q, n);
    g_col.ns += ns_now() - t0;
    g_col_rep.pages = g_col.sorted;
    g_col_rep.sec   = (double)g_col.ns / 1e9;
}

static int col_of(int m, int p) { return g_col.col[g_col.first[m] + p]; }

/* One search for the reference sets in a random sample of all pages
 * (all[], reshuffled). Starts from scratch, including the threshold.
 * Returns 1 if every colour was found, 0 if they could not be told
 * apart. */
static int col_find_refs(int *all, int want, uint64_t *st) {
    memset(g_col.col, -1, (size_t)g_col.total);
    memset(g_col.nref, 0, sizeof(g_col.nref));
    g_col.sorted = 0;
    col_shuffle(all, g_col.total, st);
    int smp[COL_SAMPLE], ns = g_col.total < COL_SAMPLE ? g_col.total : COL_SAMPLE;
    memcpy(smp, all, sizeof(int) * (size_t)ns);
    for (int i = 0; i < ns; i++) col_ring(smp[i]);

    /* L3 hit time of a probe: ring loaded, L2 flushed by four other pages
     * (too few of one colour to evict it from the L3) */
    double hit[8];
    for (int r = 0; r < 8; r++) {
        col_probe(smp[r]); col_probe(smp[r]);
        for (int j = 1; j <= 4; j++) col_touch(smp[r + 8 * j]);
        hit[r] = col_probe(smp[r]);
    }
    qsort(hit, 8, sizeof(double), cmp_double);
    g_col.thr_ns = 2.0 * (hit[3] + hit[4]) / 2.0;

    int rest[COL_SAMPLE], nrest = ns, cnt[COL_MAX_K] = { 0 };
    memcpy(rest, smp, sizeof(int) * (size_t)ns);
    for (int c = 0; c < g_col.k - 1; c++) {
        int *ref = g_col.ref[c], nr = 0, found = 0;
        for (int t = 0; t < COL_TRIES && !found; t++) {
            col_shuffle(rest, nrest, st);
            nr = col_grow(rest, nrest, ref);
            if (nr == 0) break;
            if (nr > want) continue;          /* two colours at once */
            /* extend to 1.5x the ways: pages the set evicts */
            int q[COL_BATCH], nq = 0;
            unsigned char gone[COL_BATCH];
            for (int i = 0; i < nrest && nr < want; i++) {
                int in = 0;
                for (int j = 0; j < nr; j++) if (ref[j] == rest[i]) { in = 1; break; }
                if (!in) q[nq++] = rest[i];
                if (nq == COL_BATCH || (i == nrest - 1 && nq > 0)) {
                    col_evict(q, nq, ref, nr, 4, gone);
                    for (int j = 0; j < nq && nr < want; j++) if (gone[j]) ref[nr++] = q[j];
                    nq = 0;
                }
            }
            found = (nr >= want);
        }
        if (!found) return 0;
        g_col.nref[c] = nr;
        for (int j = 0; j < nr; j++) g_col.col[ref[j]] = (signed char)c;
        /* the rest of the sample against this reference */
        int keep = 0;
        for (int i = 0; i < nrest; i += COL_BATCH) {
            int q[COL_BATCH], nq = 0;
            unsigned char gone[COL_BATCH];
            for (int j = i; j < i + COL_BATCH && j < nrest; j++)
                if (g_col.col[rest[j]] < 0) q[nq++] = rest[j];
            if (nq == 0) continue;
            col_evict(q, nq, ref, nr, 2, gone);
            for (int j = 0; j < nq; j++) {
                if (gone[j]) g_col.col[q[j]] = (signed char)c;
                else rest[keep++] = q[j];
            }
        }
        nrest = keep;
        for (int i = 0; i < ns; i++) if (g_col.col[smp[i]] == c) cnt[c]++;
    }
    cnt[g_col.k - 1] = nrest;
    for (int i = 0; i < nrest; i++) g_col.col[rest[i]] = (signed char)(g_col.k - 1);
    /* Every colour must show up in the sample about as often as it
     * exists - a third each; far less means the groups are not colours. */
    for (int c = 0; c < g_col.k; c++)
        if (cnt[c] < ns / (3 * g_col.k)) return 0;
    g_col.sorted = ns;
    return 1;
}

/* Pause before another search, then load until the core is back at its
 * clock: the threshold is timed right after, and a slow core would set
 * it too high. */
static void col_retry_wait(int g) {
#ifdef _WIN32
    Sleep(COL_RETRY_MS);
#else
    struct timespec ts = { COL_RETRY_MS / 1000, (COL_RETRY_MS % 1000) * 1000000L };
    nanosleep(&ts, NULL);
#endif
    uint64_t t0 = ns_now();
    while (ns_now() - t0 < COL_WARM_MS * 1000000ULL) col_touch(g);
}

/* Finds the reference sets, after a pause in a second attempt with
 * another sample if the first one fails. Returns 0 if the colours could
 * not be told apart - the run then keeps address order. Pinned to the
 * latency core. The time reported leaves out the pause. */
static int col_prepare(void) {
    int want = g_col.ways + g_col.ways / 2;
    if (want > COL_REF_MAX) want = COL_REF_MAX;
    if (g_col.k && g_col.total == 0) g_col_rep.state = 0;   /* no large pages: nothing to sort */
    if (!g_col.k || g_col.total < g_col.k * want) { g_col.k = 0; return 0; }
    g_col.col  = (signed char *)malloc((size_t)g_col.total);
    g_col.ring = (unsigned char *)calloc((size_t)g_col.total, 1);
    int *all   = (int *)malloc(sizeof(int) * (size_t)g_col.total);
    if (!g_col.col || !g_col.ring || !all) { free(all); g_col.k = 0; return 0; }
    for (int i = 0; i < g_col.total; i++) all[i] = i;

    PinState pin = pin_to_cpu(g_col.cpu);
    uint64_t st = 0x5EEDC0105ULL;
    int ok = 0;
    for (int a = 0; a < COL_ATTEMPTS && !ok; a++) {
        if (a > 0) col_retry_wait(all[0]);
        uint64_t t0 = ns_now();
        ok = col_find_refs(all, want, &st);
        g_col.ns += ns_now() - t0;
    }
    free(all);
    pin_restore(&pin);
    g_col_rep.sec = (double)g_col.ns / 1e9;
    if (!ok) {
        free(g_col.col); free(g_col.ring);
        g_col.col = NULL; g_col.ring = NULL;
        g_col.k = 0;
        return 0;
    }
    g_col_rep.state = 1;
    g_col_rep.pages = g_col.sorted;
    return g_col.k;
}

/* Page order of the latency block (g_lat.pg[]): the first `bal_bytes`
 * alternate between the colours, page by page, so every chain the
 * curve builds over them fills the L3 evenly; then all other pages in
 * address order. Sorts block pages from the front until each colour
 * has its share. */
static void col_lat_order(int m, size_t bal_bytes) {
    if (m < 0 || !g_col.col) return;
    int npg = g_col.npg[m], k = g_col.k;
    int want = (int)((bal_bytes + COL_PAGE - 1) / COL_PAGE);
    if (want > npg) want = npg;
    int quota = (want + k - 1) / k, done = 0, cnt[COL_MAX_K] = { 0 };
    int *pg = (int *)malloc(sizeof(int) * (size_t)npg);
    unsigned char *used = (unsigned char *)calloc((size_t)npg, 1);
    if (!pg || !used) { free(pg); free(used); return; }
    PinState pin = pin_to_cpu(g_col.cpu);
    while (done < npg) {
        int to = done + 32 < npg ? done + 32 : npg;
        col_sort_range(m, done, to);
        for (int p = done; p < to; p++) cnt[col_of(m, p)]++;
        done = to;
        int all = 1;
        for (int c = 0; c < k; c++) if (cnt[c] < quota) all = 0;
        if (all) break;
    }
    pin_restore(&pin);
    int n = 0, pos[COL_MAX_K] = { 0 };
    while (n < want) {
        int moved = 0;
        for (int c = 0; c < k && n < want; c++) {
            while (pos[c] < done && (col_of(m, pos[c]) != c || used[pos[c]])) pos[c]++;
            if (pos[c] < done) { pg[n++] = pos[c]; used[pos[c]] = 1; moved = 1; }
        }
        if (!moved) break;
    }
    for (int p = 0; p < npg; p++) if (!used[p]) pg[n++] = p;
    free(used);
    free(g_lat.pg);
    g_lat.pg = pg; g_lat.npg = npg;
}

/* One set: the chunks of `in` on page-aligned windows of map ma (and
 * the same offsets in map mb, page bsh on, for copy). Chunks of threads
 * in a coloured domain take the free window that keeps that domain's
 * pages most even over the colours (sum of squares, partial last pages
 * by their share), the others the first free window. Only windows below
 * page lim are considered; *spread receives the largest gap between
 * two colours of a domain, in pages. 0 if a chunk found no window. */
static int col_place(WorkPlan *out, const WorkPlan *in, const Topology *topo,
                     int ma, int mb, int bsh, unsigned char *ua, unsigned char *ub,
                     int lim, double *spread) {
    static double cnt[MAX_DOMAINS][COL_MAX_K];
    int k = g_col.k;
    memset(cnt, 0, sizeof(cnt));
    *out = *in;
    if (mb >= 0 && lim > g_col.npg[mb] - bsh) lim = g_col.npg[mb] - bsh;
    if (lim > g_col.npg[ma]) lim = g_col.npg[ma];
    for (int i = 0; i < in->n; i++) {
        size_t len = in->len[i];
        int w = (int)((len + COL_PAGE - 1) / COL_PAGE);
        if (w < 1) w = 1;
        double last = (double)(len - (size_t)(w - 1) * COL_PAGE) / (double)COL_PAGE;
        int d = col_dom_of_cpu(topo, in->cpu[i]);
        int on = (d >= 0 && d < MAX_DOMAINS && g_col.dom_on[d]);
        int best = -1;
        double best_cost = 0.0, best_add[COL_MAX_K] = { 0 };
        for (int j = 0; j + w <= lim; j++) {
            int free_w = 1;
            for (int t = 0; t < w && free_w; t++)
                if (ua[j + t] || (mb >= 0 && ub[bsh + j + t])) free_w = 0;
            if (!free_w) continue;
            if (!on) { best = j; break; }
            double add[COL_MAX_K] = { 0 };
            for (int t = 0; t < w; t++) {
                double f = (t == w - 1) ? last : 1.0;
                add[col_of(ma, j + t)] += f;
                if (mb >= 0) add[col_of(mb, bsh + j + t)] += f;
            }
            double cost = 0.0;
            for (int c = 0; c < k; c++) cost += (cnt[d][c] + add[c]) * (cnt[d][c] + add[c]);
            if (best < 0 || cost < best_cost - 1e-9) {
                best = j; best_cost = cost;
                memcpy(best_add, add, sizeof(add));
            }
        }
        if (best < 0) return 0;
        out->off[i] = (size_t)best * COL_PAGE;
        for (int t = 0; t < w; t++) {
            ua[best + t] = 1;
            if (mb >= 0) ub[bsh + best + t] = 1;
        }
        if (on) for (int c = 0; c < k; c++) cnt[d][c] += best_add[c];
    }
    double gap = 0.0;
    for (int d = 0; d < MAX_DOMAINS; d++) {
        if (!g_col.dom_on[d]) continue;
        double lo = cnt[d][0], hi = cnt[d][0];
        for (int c = 1; c < k; c++) {
            if (cnt[d][c] < lo) lo = cnt[d][c];
            if (cnt[d][c] > hi) hi = cnt[d][c];
        }
        if (hi - lo > gap) gap = hi - lo;
    }
    *spread = gap;
    return 1;
}

/* Up to `sets` disjoint sets of the plan rw on map ma and, if cp is
 * given, of the copy plan cp on ma (source) and mb (destination, its
 * page bsh lining up with page 0 of ma). Sorts pages from the front of
 * the maps and widens the range until every set is even to within one
 * page, or the maps end. Returns the number of sets placed, 0 without
 * colours (callers keep their plans). */
static int col_place_sets(int sets, const WorkPlan *rw, const WorkPlan *cp,
                          WorkPlan *rw_out, WorkPlan *cp_out, const Topology *topo,
                          int ma, int mb, int bsh) {
    if (!g_col.col || ma < 0 || rw->n < 1 || (cp && (mb < 0 || cp->n < 1))) return 0;
    int need = 0;
    for (int i = 0; i < rw->n; i++) need += (int)((rw->len[i] + COL_PAGE - 1) / COL_PAGE);
    int max_lim = g_col.npg[ma];
    if (cp && g_col.npg[mb] - bsh < max_lim) max_lim = g_col.npg[mb] - bsh;
    int lim = need * sets * 3 / 2 + 16;
    if (lim > max_lim) lim = max_lim;
    unsigned char *ua = (unsigned char *)malloc((size_t)g_col.npg[ma]);
    unsigned char *uc = (unsigned char *)malloc((size_t)g_col.npg[ma]);
    unsigned char *ub = cp ? (unsigned char *)malloc((size_t)g_col.npg[mb]) : NULL;
    if (!ua || !uc || (cp && !ub)) { free(ua); free(uc); free(ub); return 0; }
    PinState pin = pin_to_cpu(g_col.cpu);
    int n = 0;
    for (;;) {
        col_sort_range(ma, 0, lim);
        if (cp) col_sort_range(mb, bsh, bsh + lim);
        memset(ua, 0, (size_t)g_col.npg[ma]);
        memset(uc, 0, (size_t)g_col.npg[ma]);
        if (ub) memset(ub, 0, (size_t)g_col.npg[mb]);
        double worst = 0.0, s;
        n = 0;
        while (n < sets) {
            if (!col_place(&rw_out[n], rw, topo, ma, -1, 0, ua, NULL, lim, &s)) break;
            if (s > worst) worst = s;
            if (cp) {
                if (!col_place(&cp_out[n], cp, topo, ma, mb, bsh, uc, ub, lim, &s)) break;
                if (s > worst) worst = s;
            }
            n++;
        }
        if ((n == sets && worst <= 1.0 + 1e-9) || lim >= max_lim) break;
        lim = lim * 3 / 2 > max_lim ? max_lim : lim * 3 / 2;
    }
    pin_restore(&pin);
    free(ua); free(uc); free(ub);
    return n;
}

/* Whether a working set of this size can overfill a colour at all:
 * larger than one colour's share of the largest L3. Smaller ones keep
 * their plans. */
static int col_matters(const Topology *topo, size_t size) {
    return g_col.col && size * (size_t)g_col.k > l3_largest(topo);
}

/* The L3 bandwidth sets of a run (run_l3_places()): with page colours
 * on pages chosen per colour, otherwise next to each other from the
 * start of the buffers - set 0 exactly where the plans put it. Every
 * set has pages of its own; fewer sets where the buffers end. */
static void l3_places_build(L3Places *pl, const WorkPlan *rw, const WorkPlan *cp,
                            const Topology *topo, size_t room, int ma, int mb, int bsh) {
    pl->n = 0;
    if (ma >= 0) {
        int n = col_place_sets(L3_PLACEMENTS, rw, cp->n > 0 ? cp : NULL,
                               pl->rw, pl->cp, topo, ma, mb, bsh);
        if (n > 0) {
            if (cp->n == 0) for (int k = 0; k < n; k++) pl->cp[k].n = 0;
            pl->n = n;
            return;
        }
    }
    size_t ra = (rw->total + COL_PAGE - 1) / COL_PAGE * COL_PAGE;
    size_t rc = (cp->n > 0) ? (cp->total + COL_PAGE - 1) / COL_PAGE * COL_PAGE : 0;
    for (int k = 0; k < L3_PLACEMENTS; k++) {
        if (k > 0 && ((size_t)(k + 1) * ra > room || (size_t)(k + 1) * rc > room)) break;
        pl->rw[k] = *rw;
        pl->cp[k] = *cp;
        for (int i = 0; i < rw->n; i++) pl->rw[k].off[i] += (size_t)k * ra;
        for (int i = 0; i < cp->n; i++) pl->cp[k].off[i] += (size_t)k * rc;
        pl->n = k + 1;
    }
}

/* Size of buf_a (and of buf_b before its COPY_DST_SHIFT) for the test
 * sets that measure nothing but the summary: Benchmark, Summary Test
 * and Summary x5. They need what the summary's plans cover, not the
 * whole size limit - 288 MiB instead of 2 GiB with 18 MiB of L3.
 * Windows only grants large pages from contiguous free memory: two
 * buffers of 2 GiB can fail where two small ones still fit, and a
 * Benchmark on 4 KiB pages has no official score.
 *
 * The plans are the ones of the measurement loop in run_test(), taken
 * at the same limit, and the L3 sets get the room l3_places_build()
 * asks for: every point keeps its size, its offsets and its number of
 * placements. Where an L3 has page colours the limit stays - the sets
 * are picked from the pages of the whole buffer there, and a smaller
 * one would narrow that choice. */
static size_t sum_buf_bytes(const CacheInfo *cache, const Topology *topo,
                            int threads, size_t max_size,
                            size_t dram_target, int dram_valid) {
    for (int d = 0; d < topo->n_domains; d++)
        if (col_k_of(topo, d) > 0) return max_size;

    int base_t = (threads > 1) ? threads : 1;
    size_t need = dram_valid ? dram_target : 0;
    WorkPlan p;
    plan_private(&p, level_target(cache->l1), base_t, topo, max_size);
    if (p.total > need) need = p.total;
    plan_private(&p, level_target(cache->l2), base_t, topo, max_size);
    if (p.total > need) need = p.total;
    for (int copy = 0; copy < 2; copy++) {
        if (!plan_l3(&p, cache, topo, base_t, max_size, copy)) continue;
        size_t sets = (p.total + COL_PAGE - 1) / COL_PAGE * COL_PAGE * L3_PLACEMENTS;
        if (sets > need) need = sets;
    }
    need = (need + COL_PAGE - 1) / COL_PAGE * COL_PAGE;
    return (need > 0 && need < max_size) ? need : max_size;
}

/* Ends the run's sort; g_col_rep keeps what it did. */
static void col_end(void) {
    free(g_col.col); free(g_col.ring);
    g_col.col = NULL; g_col.ring = NULL;
    g_col.k = 0;
}

/* ─── Loaded latency support (since 0.7.8, menu [8]) ───────────────────
 *
 * Intel MLC's established methodology: measure the same pointer-chasing
 * latency, but with background threads generating concurrent traffic on
 * the same shared resource, swept from idle to full injection. RAMmler
 * previously only ever measured latency idle.
 *
 * This is a DIFFERENT concurrency shape from the rest of the file: the
 * background threads must run for an UNKNOWN duration (however long the
 * latency measurement takes), not a fixed number of passes - so it
 * deliberately does NOT use job_thread()/run_plan() (windowed, bound to
 * g_bench_bar/g_bench_done, and that machinery assumes only one plan is
 * ever active - a concurrent, differently-shaped run here would violate
 * that). Its own private stop flag and thread bookkeeping instead. */

/* Load levels as a share of the background BANDWIDTH, not of the core
 * count: 100% runs every background core unthrottled, 25/50/75% pace
 * the same cores to that share of the bandwidth the 100% point
 * reached (Intel MLC's injection-delay sweep, in bytes per second
 * instead of delay cycles). Counting cores instead stopped working as
 * soon as a few cores saturate the path to memory: on a single-CCD
 * Zen 5 two of seven cores already write as much as all seven, so
 * every level from 25% up measured the same saturated queue. The 100%
 * point is measured first, the others are derived from it. */
#define LOAD_FRAC_N 4
static const int load_pct[LOAD_FRAC_N] = { 25, 50, 75, 100 };

/* Two kinds of background load, each over the same four levels: write
 * (every store also reads its line first, both bus directions) and
 * read (one direction). On a single-CCD Ryzen the write load stops at
 * the fabric's write link long before the memory itself is busy; the
 * read load reaches the read side of the memory, where the controller
 * queue and the DRAM timings decide how the latency grows. */
typedef enum { LOAD_WRITE, LOAD_READ, LOAD_KINDS } LoadKind;
static const char *load_kind_name[LOAD_KINDS] = { "write", "read" };
#define LOAD_POINTS    (LOAD_KINDS * LOAD_FRAC_N)
#define LOADLAT_LEVELS (LOAD_POINTS + 1)   /* plus the idle point in [8] */

/* Physical-core index for a logical CPU id (the inverse of
 * topo->core_cpu[]) - needed to exclude the latency thread's own core
 * from the background load's candidate list. Linear scan, same style
 * as the inline lookup in plan_l3().
 *
 * topo->core_cpu[] always holds the SMT REPRESENTATIVE (lowest sibling
 * id, see detect_topology()) of each physical core, and since 0.9.0
 * the latency CPU is such a representative too (topo->lat_cpu), so the
 * exact match below succeeds directly. The fallback covers the case
 * without a detected topology, where the latency CPU still comes from
 * detect_cache_sizes(): under Linux that is whichever CPU readdir()
 * over /sys/devices/system/cpu visits first for the largest cache,
 * which can be a NON-representative sibling. It is resolved to its
 * representative via the same thread_siblings_list sysfs_first_cpu()
 * already uses in detect_topology(), before giving up. */
static int topo_phys_of_cpu(const Topology *topo, int cpu) {
    if (!topo || cpu < 0) return -1;
    for (int i = 0; i < topo->phys_cores; i++)
        if (topo->core_cpu[i] == cpu) return i;
#ifndef _WIN32
    char p[320];
    snprintf(p, sizeof(p),
             "/sys/devices/system/cpu/cpu%d/topology/thread_siblings_list", cpu);
    int rep = sysfs_first_cpu(p);
    if (rep >= 0 && rep != cpu)
        for (int i = 0; i < topo->phys_cores; i++)
            if (topo->core_cpu[i] == rep) return i;
#endif
    return -1;
}

/* Even split of `size` bytes across the first `n` entries of
 * `cpu_list` (logical CPU ids). Deliberately NOT plan_split(): that
 * function pins via topo->pin_order[i % topo->n_pin], which has no way
 * to exclude one specific core (the one the latency thread is pinned
 * to). WorkPlan is reused purely as an (offset,len,cpu) container, no
 * WorkPlan-operating function is called on the result. */
static void loadlat_plan_build(WorkPlan *p, size_t size, int n,
                               const int *cpu_list, int cpu_list_n) {
    p->n = 0; p->total = 0;
    if (n > cpu_list_n) n = cpu_list_n;
    if (n > MAX_THREADS) n = MAX_THREADS;
    if (n < 1 || size == 0) return;
    size_t chunk = (size / (size_t)n) & ~(size_t)63;
    if (chunk == 0) { n = 1; chunk = size; }
    for (int i = 0; i < n; i++) {
        size_t off = (size_t)i * chunk;
        p->off[i] = off;
        p->len[i] = (i == n - 1) ? (size - off) : chunk;
        p->cpu[i] = cpu_list[i];
        p->total += p->len[i];
    }
    p->n = n;
}

/* One background thread. `bytes` is written by that thread alone and
 * read by the latency thread twice per point (g_load_watch); every job
 * fills 128 B, so the counters of neighbouring jobs in the array never
 * share a cache line, without an alignment attribute on a stack array.
 * The thread writes its share in blocks and counts after each - fine
 * enough that a 1.5 s window is off by a few microseconds of traffic
 * at most.
 *
 * Paced threads (ns_per_byte > 0) wait after every block until the
 * schedule lets them write the next one, spinning with pause (a
 * spinning core sends nothing to memory). The block is sized to about
 * LOADGEN_PERIOD_NS of the thread's rate, within 4 to 64 KiB: small
 * enough that the controller sees a steady stream rather than long
 * bursts, large enough that reading the clock once per block does not
 * cap a thread below its share on fast levels (L3). A thread that
 * falls behind by more than LOADGEN_SLACK_NS - preempted, or the path
 * simply cannot carry its share - drops the backlog instead of
 * catching up in one unthrottled burst. */
#define LOADGEN_BLOCK     ((size_t)64 * 1024)
#define LOADGEN_BLOCK_MIN ((size_t)4 * 1024)
#define LOADGEN_PERIOD_NS 2000.0
#define LOADGEN_SLACK_NS  50000.0
typedef struct LoadJob {
    union {
        struct {
            char         *buf;
            size_t        len;
            int           cpu;
            volatile int *stop;
            uint64_t      bytes;         /* written so far */
            double        ns_per_byte;   /* pacing, 0 = unthrottled */
            size_t        block;         /* bytes between two clock checks */
            int           kind;          /* LoadKind */
        };
        char line[128];
    };
} LoadJob;
_Static_assert(sizeof(LoadJob) == 128, "LoadJob must fill exactly 128 B");

/* Sum of what all background threads have written so far. */
static uint64_t loadgen_bytes(const LoadJob *jobs, int n) {
    uint64_t s = 0;
    for (int i = 0; i < n; i++) s += __atomic_load_n(&jobs[i].bytes, __ATOMIC_RELAXED);
    return s;
}

/* Arms g_load_watch for the next lat_chain_time() and reads it back:
 * the background write bandwidth in GB/s over the timed window, -1.0
 * without background load. */
static void load_watch_begin(const LoadJob *jobs, int n) {
    g_load_watch.jobs  = (n > 0) ? jobs : NULL;
    g_load_watch.n     = n;
    g_load_watch.bytes = 0;
    g_load_watch.ns    = 0;
}
static double load_watch_end(void) {
    double gbps = (g_load_watch.jobs && g_load_watch.ns > 0)
                ? (double)g_load_watch.bytes / (double)g_load_watch.ns : -1.0;
    g_load_watch.jobs = NULL;
    g_load_watch.n    = 0;
    return gbps;
}

/* Background load worker: loops seq_write_pass() or seq_read_pass()
 * until told to stop. Write, not Copy: a temporal store triggers a
 * read-for-ownership fetch before it retires (see the DRAM-NT comment
 * above), so a pure write kernel already occupies BOTH directions of
 * the memory bus from a single shared buffer - Copy would need a
 * second, equally large buffer purely for background noise. Read
 * loads the read direction alone. */
static void *loadgen_thread(void *arg) {
    LoadJob *j = (LoadJob *)arg;
    PinState pin = pin_to_cpu(j->cpu);
    char *base = j->buf;
    size_t len = j->len & ~(size_t)7, off = 0, block = j->block;
    const double nspb = j->ns_per_byte;
    const int rd = (j->kind == LOAD_READ);
    uint64_t done = 0, sink = 0;
    const uint64_t t0 = ns_now();
    double due = 0.0;   /* schedule, ns after t0 */
    while (len > 0 && !__atomic_load_n(j->stop, __ATOMIC_RELAXED)) {
        size_t blk = (len - off < block) ? len - off : block;
        if (rd) sink ^= seq_read_pass((const uint64_t *)(base + off), blk / 8);
        else    seq_write_pass((uint64_t *)(base + off), blk / 8);
        __asm__ __volatile__("" ::: "memory");
        done += blk;
        __atomic_store_n(&j->bytes, done, __ATOMIC_RELAXED);
        off += blk;
        if (off >= len) off = 0;
        if (nspb > 0) {
            due += (double)blk * nspb;
            double now = (double)(ns_now() - t0);
            if (now > due + LOADGEN_SLACK_NS) due = now;
            else while ((double)(ns_now() - t0) < due) __builtin_ia32_pause();
        }
    }
    __asm__ __volatile__("" :: "r"(sink));
    pin_restore(&pin);
    return NULL;
}

/* Starts one background thread per plan entry. target_gbps > 0 paces
 * them to that total bandwidth, split evenly; <= 0 lets them run
 * unthrottled. */
static int loadgen_start(const WorkPlan *lp, char *base, volatile int *stop,
                         LoadJob *jobs, pthread_t *tid, LoadKind kind,
                         double target_gbps) {
    __atomic_store_n(stop, 0, __ATOMIC_RELAXED);
    double per = (target_gbps > 0 && lp->n > 0) ? target_gbps / lp->n : 0.0;   /* B/ns */
    size_t block = LOADGEN_BLOCK;
    if (per > 0) {
        block = ((size_t)(per * LOADGEN_PERIOD_NS) + LOADGEN_BLOCK_MIN / 2)
              & ~(LOADGEN_BLOCK_MIN - 1);
        if (block < LOADGEN_BLOCK_MIN) block = LOADGEN_BLOCK_MIN;
        if (block > LOADGEN_BLOCK)     block = LOADGEN_BLOCK;
    }
    int started = 0;
    for (int i = 0; i < lp->n; i++) {
        jobs[i].buf   = base + lp->off[i];
        jobs[i].len   = lp->len[i];
        jobs[i].cpu   = lp->cpu[i];
        jobs[i].stop  = stop;
        jobs[i].bytes = 0;
        jobs[i].ns_per_byte = (per > 0) ? 1.0 / per : 0.0;
        jobs[i].block = block;
        jobs[i].kind  = (int)kind;
        if (pthread_create(&tid[i], NULL, loadgen_thread, &jobs[i]) != 0) break;
        started++;
    }
    return started;
}

static void loadgen_stop(volatile int *stop, pthread_t *tid, int n) {
    __atomic_store_n(stop, 1, __ATOMIC_RELAXED);
    for (int i = 0; i < n; i++) pthread_join(tid[i], NULL);
}

/* Candidate cores of the DRAM background load: one logical CPU per
 * physical core, every core except the one the latency thread runs on.
 * Shared by the Loaded Latency test set and the Benchmark, so both
 * load the memory the same way. Returns the count. */
static int loadlat_dram_cpus(const Topology *topo, int *out) {
    int lat_phys = topo_phys_of_cpu(topo, topo->lat_cpu);
    int n = 0;
    for (int i = 0; i < topo->phys_cores && n < MAX_THREADS; i++) {
        if (i == lat_phys) continue;
        out[n++] = topo->core_cpu[i];
    }
    return n;
}

/* One loaded latency point, shared by [8] and the Benchmark. */
typedef struct {
    int    pct;           /* load level, 0 = idle (see load_pct[]) */
    int    kind;          /* LoadKind of the background load */
    int    bg_threads;
    int    bg_avail;
    double target_gbps;   /* paced total bandwidth, -1 = unthrottled or idle */
    double bg_gbps;       /* background bandwidth in the timed window, -1 = none */
    double lat_ns;        /* -1 = not measured */
} LoadLatPoint;

static double median_small(double *v, int n) {
    for (int i = 1; i < n; i++)
        for (int k = i; k > 0 && v[k] < v[k - 1]; k--) {
            double t = v[k]; v[k] = v[k - 1]; v[k - 1] = t;
        }
    return (n % 2) ? v[n / 2] : 0.5 * (v[n / 2 - 1] + v[n / 2]);
}

/* One measurement point: starts the background load on all n_cpus
 * cores (none for n_cpus == 0), paced to target_gbps if > 0, runs the
 * latency function while it is running, stops the load - `reps` times,
 * each with a freshly started load, and keeps the median of latency
 * and bandwidth. A single point varied by more than 10% between runs
 * at 50/75% load. The presumed cause is a state that persists for as
 * long as one load runs (how the paced blocks line up with the walk,
 * when the write queue drains), which more windows within the same load
 * would not draw again - hence a new start each time. The threads start BEFORE the latency call,
 * so whatever that function does before its timed loop (the warm-up
 * walk) already runs under sustained load. A thread that failed to
 * start would measure a lighter load than the level says - the point
 * is then not used. */
static void loadlat_measure(const int *cpus, int n_cpus, size_t buf_bytes, char *buf,
                            const WorkPlan *bg_plan,
                            LoadKind kind, double target_gbps, int reps,
                            double (*lat_fn)(size_t), size_t lat_size,
                            LoadLatPoint *pt) {
    LoadJob jobs[MAX_THREADS];
    pthread_t tid[MAX_THREADS];
    volatile int stop = 0;
    double lat[LOADLAT_REPS], bw[LOADLAT_REPS];
    int ok = 1, started = 0;
    if (reps < 1) reps = 1;
    if (reps > LOADLAT_REPS) reps = LOADLAT_REPS;
    for (int r = 0; r < reps; r++) {
        int planned = 0;
        started = 0;
        if (n_cpus > 0 && buf && buf_bytes > 0) {
            WorkPlan lp;
            if (bg_plan) lp = *bg_plan;
            else loadlat_plan_build(&lp, buf_bytes, n_cpus, cpus, n_cpus);
            planned = lp.n;
            started = loadgen_start(&lp, buf, &stop, jobs, tid, kind, target_gbps);
        }
        load_watch_begin(jobs, started);
        lat[r] = lat_fn(lat_size);
        bw[r]  = load_watch_end();
        if (started > 0) loadgen_stop(&stop, tid, started);
        if (started != planned || !(lat[r] > 0)) ok = 0;
    }
    pt->kind        = (int)kind;
    pt->bg_threads  = started;
    pt->bg_avail    = n_cpus;
    pt->target_gbps = (started > 0 && target_gbps > 0) ? target_gbps : -1.0;
    pt->bg_gbps     = (started > 0) ? median_small(bw, reps) : -1.0;
    pt->lat_ns      = ok ? median_small(lat, reps) : -1.0;
}

/* The four load levels of one load kind on one scope, into
 * out[0..LOAD_FRAC_N-1] in load_pct[] order: 100% first and
 * unthrottled, then 25/50/75% paced to that share of the bandwidth it
 * reached. Without a usable 100% figure the paced levels stay
 * unmeasured (-1) instead of guessing a target. lat_fn walks an
 * existing chain (bench_latency_reuse()). One progress() step per
 * level, `scope` names it. */
static void fmt_size_precise(char *out, size_t sz);
static void progress(const char *mode, const char *op, const char *szlbl);
static void loadlat_levels(const int *cpus, int n_cpus, size_t buf_bytes, char *buf,
                           const WorkPlan *bg_plan, LoadKind kind, double (*lat_fn)(size_t), size_t lat_size,
                           const char *scope, LoadLatPoint *out) {
    char szlbl[16], op[32];
    fmt_size_precise(szlbl, lat_size);
    const int full = LOAD_FRAC_N - 1;   /* load_pct[] ends with 100 */
    for (int k = 0; k < LOAD_FRAC_N; k++) {
        int i = (k == 0) ? full : k - 1;
        LoadLatPoint *pt = &out[i];
        snprintf(op, sizeof(op), "%s %s %d%%", scope, load_kind_name[kind], load_pct[i]);
        progress("Loaded Lat", op, szlbl);
        pt->pct = load_pct[i];
        if (i == full) {
            loadlat_measure(cpus, n_cpus, buf_bytes, buf, bg_plan, kind, 0.0, LOADLAT_REPS,
                            lat_fn, lat_size, pt);
            continue;
        }
        double bmax = out[full].bg_gbps;
        if (!(bmax > 0) || !(out[full].lat_ns > 0)) {
            pt->kind = (int)kind;
            pt->bg_threads = 0; pt->bg_avail = n_cpus;
            pt->target_gbps = pt->bg_gbps = pt->lat_ns = -1.0;
            continue;
        }
        loadlat_measure(cpus, n_cpus, buf_bytes, buf, bg_plan, kind, bmax * load_pct[i] / 100.0,
                        LOADLAT_REPS, lat_fn, lat_size, pt);
    }
}

/* ─── Output helpers ─────────────────────────────────────────────── */

static void bar(double val, double max, int width, const char *color) {
    int filled = (max > 0) ? (int)((val/max)*width) : 0;
    if (filled < 0) filled = 0;
    if (filled > width) filled = width;
    printf("%s", color);
    for (int i = 0; i < filled; i++) putchar('\xe2'),putchar('\x96'),putchar('\x88');
    printf(GRAY);
    for (int i = filled; i < width; i++) putchar('\xe2'),putchar('\x96'),putchar('\x91');
    printf(RESET);
}

static void fmt_size(char *out, size_t sz) {
    if      (sz < MB) sprintf(out, "%3llu KiB", (unsigned long long)(sz/KB));
    else if (sz < GB) sprintf(out, "%3llu MiB", (unsigned long long)(sz/MB));
    else              sprintf(out, "%3llu GiB", (unsigned long long)(sz/GB));
}

/* Like fmt_size(), but shows odd sizes (e.g. 1536 MiB, or the 1.5 MiB
 * that 75% of a 2-MiB L2 come to) as a decimal number instead of
 * truncating them to an integer. */
static void fmt_size_precise(char *out, size_t sz) {
    if (sz < MB)            { sprintf(out, "%3llu KiB", (unsigned long long)(sz/KB)); return; }
    if (sz < GB && sz % MB == 0) { sprintf(out, "%3llu MiB", (unsigned long long)(sz/MB)); return; }
    if (sz < GB)             { sprintf(out, "%.1f MiB", (double)sz / (double)MB); return; }
    if (sz % GB == 0)        { sprintf(out, "%3llu GiB", (unsigned long long)(sz/GB)); return; }
    sprintf(out, "%.1f GiB", (double)sz / (double)GB);
}

/* The Linux binary contains glibc. LGPL 2.1, section 6: a program that
 * displays copyright notices has to show the library's among them, with
 * a reference to the copy of the licence. */
static void print_header(void) {
    sep(1, 80);
    printf(BOLD CYAN
        "  RAMmler " RAMMLER_VERSION RESET "  -  RAM Bandwidth & Latency Benchmark\n"
        GRAY "  Copyright © 2026 Jaffech\n" RESET
#ifdef __GLIBC__
        GRAY "  Uses the GNU C Library, Copyright © 2026 Free Software Foundation, Inc.\n"
             "  (LGPL 2.1 or later, see COPYING.glibc-LGPL-2.1.txt)\n" RESET
#endif
        GRAY "  Sequential & Random  |  Read / Write / Copy  |  16 KiB --> 2 GiB\n" RESET);
    sep(1, 80);
}

/* ─── Operating system info (kernel/version) ─────────────────────────
 * Windows has no uname() - the "Kernel" line is instead built via
 * RtlGetVersion() (see below). */
typedef struct { char sysname[64]; char release[128]; } OSInfo;

#ifdef _WIN32
/* RtlGetVersion() instead of GetVersionEx()/registry ProductName:
 * GetVersionEx() is subject to manifest-based "version lie" behavior
 * (falsely reports Windows 8 without a matching app manifest);
 * RtlGetVersion() (ntdll, stable for decades even though officially
 * undocumented) returns the actual version regardless. Loaded
 * dynamically via GetProcAddress (ntdll.dll is already loaded in every
 * Windows process, no header/linker dependency needed) - the struct is
 * defined locally instead of including <winternl.h>, to stay
 * independent of header differences between toolchains. */
typedef struct {
    DWORD dwOSVersionInfoSize;
    DWORD dwMajorVersion;
    DWORD dwMinorVersion;
    DWORD dwBuildNumber;
    DWORD dwPlatformId;
    WCHAR szCSDVersion[128];
} RTL_OSVERSIONINFOW_LOCAL;
typedef LONG (WINAPI *RtlGetVersionFn)(RTL_OSVERSIONINFOW_LOCAL *);

static DWORD win_get_build_number(void) {
    HMODULE h = GetModuleHandleW(L"ntdll.dll");
    if (!h) return 0;
    RtlGetVersionFn fn = (RtlGetVersionFn)(void *)GetProcAddress(h, "RtlGetVersion");
    if (!fn) return 0;
    RTL_OSVERSIONINFOW_LOCAL info;
    ZeroMemory(&info, sizeof(info));
    info.dwOSVersionInfoSize = sizeof(info);
    if (fn(&info) != 0) return 0;
    return info.dwBuildNumber;
}

/* Windows 11 still reports Major=10 via RtlGetVersion() - only the
 * build number jump to 22000 marks the change. Release codenames
 * (22H2 etc.) are likewise only determinable via build ranges; Windows
 * offers no direct API for that. */
static const char *win_release_codename(DWORD build) {
    if (build >= 26300) return "26H2";  /* Windows 11 */
    if (build >= 26200) return "25H2";
    if (build >= 26100) return "24H2";
    if (build >= 22631) return "23H2";
    if (build >= 22621) return "22H2";
    if (build >= 22000) return "21H2";
    if (build >= 19045) return "22H2";  /* Windows 10 */
    if (build >= 19044) return "21H2";
    if (build >= 19043) return "21H1";
    if (build >= 19042) return "20H2";
    if (build >= 19041) return "2004";
    return NULL;
}

static void get_os_info(OSInfo *o) {
    strncpy(o->sysname, "Windows", sizeof(o->sysname) - 1);
    o->sysname[sizeof(o->sysname) - 1] = '\0';

    DWORD build = win_get_build_number();
    const char *edition = (build >= 22000) ? "11" : "10";
    const char *rel = win_release_codename(build);
    if (build > 0) {
        if (rel)
            snprintf(o->release, sizeof(o->release), "%s %s (Build %lu)",
                      edition, rel, (unsigned long)build);
        else
            snprintf(o->release, sizeof(o->release), "%s (Build %lu)",
                      edition, (unsigned long)build);
    } else {
        strncpy(o->release, "unknown", sizeof(o->release) - 1);
        o->release[sizeof(o->release) - 1] = '\0';
    }
}
#else
static void get_os_info(OSInfo *o) {
    struct utsname u; uname(&u);
    strncpy(o->sysname, u.sysname, sizeof(o->sysname) - 1);
    o->sysname[sizeof(o->sysname) - 1] = '\0';
    strncpy(o->release, u.release, sizeof(o->release) - 1);
    o->release[sizeof(o->release) - 1] = '\0';
}
#endif

/* The ISA level determines the store/load width of the sequential
 * kernels and thus directly the cache bandwidths: SSE2 128 bit, AVX2
 * 256 bit, AVX-512 512 bit. Up to v5.3, Linux built with -march=native
 * (AVX-512 on Zen5), Windows built with the x86-64 baseline (SSE2) for
 * lack of -march - a factor of 4 purely from compiler flags, which
 * made any platform comparison worthless. Since v6.0 the Makefile sets
 * -march=x86-64-v3 (AVX2, available from Haswell and Excavator on,
 * i.e. on practically every desktop CPU in circulation) for both
 * targets. The build itself stays below v4/AVX-512 - Intel's 12th
 * through 14th generation has it disabled, a v4 binary would not start
 * there. Where AVX-512 exists, only the sequential kernels switch to
 * their 512-bit variants at runtime (seq_kernels_use()).
 *
 * The level is still displayed because a self-built binary (e.g.
 * "make native") can deviate from it, and together with it the width
 * the sequential kernels actually ran with - without this, screenshots
 * from other people's machines wouldn't be interpretable. */
static const char *build_isa_level(void) {
#if defined(__AVX512F__)
    return "x86-64-v4 (AVX-512)";
#elif defined(__AVX2__)
    if (g_seq_avx512 > 0)  return "x86-64-v3 (AVX2), sequential kernels AVX-512";
    if (g_seq_avx512 < 0)  return "x86-64-v3 (AVX2), AVX-512 off";
    return "x86-64-v3 (AVX2)";
#elif defined(__SSE4_2__)
    return "x86-64-v2 (SSE4.2)";
#else
    return "x86-64 baseline (SSE2)";
#endif
}

static void print_sysinfo(size_t max_mb, const CacheInfo *c, int threads,
                           int threads_manual, const Topology *topo,
                           int pages_pending) {
    OSInfo u; get_os_info(&u);
    /* Roomy enough for the two-value hybrid form ("32 KiB + 48 KiB"). */
    char l1s[40], l2s[40], l3s[40];
    fmt_size(l1s, c->l1); fmt_size(l2s, c->l2); fmt_size(l3s, c->l3);
    char cpu_model[128];
    detect_cpu_model(cpu_model, sizeof(cpu_model));
    double ram_gib = detect_ram_gib();
    printf(BOLD WHITE "  System\n" RESET);
    /* First line, not just in the header: this block is deliberately
     * printed again in the summary, so a screenshot of just its lower
     * part still shows which version the measurement was taken with -
     * RAMmler versions aren't comparable against each other. */
    printf(GRAY "  ├─ " RESET "Version     " CYAN RAMMLER_VERSION "\n" RESET);
    printf(GRAY "  ├─ " RESET "CPU         " CYAN "%s\n"    RESET, cpu_model);
    if (ram_gib > 0)
        printf(GRAY "  ├─ " RESET "RAM         " CYAN "%.0f GiB\n" RESET, ram_gib);
    else
        printf(GRAY "  ├─ " RESET "RAM         " CYAN "unknown\n" RESET);
    printf(GRAY "  ├─ " RESET "Kernel      " CYAN "%s %s\n" RESET, u.sysname, u.release);
    /* Heterogeneous CPUs get both values per level, measured size
     * first. For L3 that's the 3D-V-Cache case (9950X3D: CCD0 96 MiB,
     * CCD1 32 MiB) - showing only the largest value would give the
     * impression that ALL cores see 96 MiB and makes it unclear why the
     * latency curve has to be pinned. For L1/L2 it's the P/E hybrid
     * case (14900K: 32 and 48 KiB of L1, 1 and 2 MiB of L2 per core) -
     * there the smaller value governs, and without the second one a
     * user would take the reported 32 KiB for a detection error. */
    if (c->l1_max > c->l1) { char x[16]; fmt_size(x, c->l1_max);
        snprintf(l1s + strlen(l1s), sizeof(l1s) - strlen(l1s), " + %s", x); }
    if (c->l2_max > c->l2) { char x[16]; fmt_size(x, c->l2_max);
        snprintf(l2s + strlen(l2s), sizeof(l2s) - strlen(l2s), " + %s", x); }
    if (c->l3_min < c->l3) {
        char l3mins[16]; fmt_size(l3mins, c->l3_min);
        printf(GRAY "  ├─ " RESET "Cache       " CYAN
               "L1 %s  |  L2 %s  |  L3 %s + %s\n" RESET,
               l1s, l2s, l3s, l3mins);
    } else {
        printf(GRAY "  ├─ " RESET "Cache       " CYAN "L1 %s  |  L2 %s  |  L3 %s\n" RESET,
               l1s, l2s, l3s);
    }
    /* Physical cores are shown alongside the thread count because the
     * summary's private levels have run with ONE thread per core since
     * 0.7.0 - without this number, the summary's footer line
     * ("aggregated over N cores") wouldn't make sense. */
    if (topo && topo->valid && topo->phys_cores != threads)
        printf(GRAY "  ├─ " RESET "Threads     " CYAN "%d%s" RESET
               GRAY "  (%d physical core%s)\n" RESET,
               threads, threads_manual ? " (manual)" : " (auto-detected)",
               topo->phys_cores, topo->phys_cores == 1 ? "" : "s");
    else
        printf(GRAY "  ├─ " RESET "Threads     " CYAN "%d%s\n" RESET,
               threads, threads_manual ? " (manual)" : " (auto-detected)");
    if (topo && !topo->valid)
        printf(GRAY "  ├─ " RESET "Topology    " YELLOW
               "not detected" RESET GRAY
               "  (no core pinning, L1/L2 may overlap)\n" RESET);
    printf(GRAY "  ├─ " RESET "Build       " CYAN "%s\n" RESET, build_isa_level());
    {
        char gov[64];
        detect_governor(gov, sizeof(gov));
        /* "performance" is the precondition for reproducible bandwidth
         * values - with anything else, ramp-up latency also plays a
         * role in the result. */
        if (gov[0]) {
            if (strcmp(gov, "performance") == 0)
                printf(GRAY "  ├─ " RESET "Governor    " CYAN "%s\n" RESET, gov);
            else
                printf(GRAY "  ├─ " RESET "Governor    " CYAN "%s" RESET
                       GRAY "  (use 'performance' for reproducible figures)\n" RESET,
                       gov);
        }
    }
    /* Page size determines TLB coverage and thus the latency values
     * above a few MiB: at 4 KiB, a 4096-entry TLB covers only 16 MiB,
     * beyond that the curve measures page walks instead of cache.
     * Without this line, a screenshot showing 26.7 ns L3 latency can't
     * be told apart from a hardware problem.
     * Before allocation (pages_pending=1, menu/-y display), the mode is
     * fundamentally not yet known - under Linux the kernel only
     * decides once the buffers are actually faulted in. "pending"
     * instead of "unknown" makes the difference from a genuine
     * detection failure clear: nothing has been checked here yet, the
     * result follows in the summary. A probe allocation just for this
     * line would not be a reliable preview - a small probe says
     * nothing about the fate of the actual, much larger buffers, and a
     * same-sized probe would incur exactly the memory overhead that
     * Latency-Only mode is meant to avoid in the first place. */
    if (pages_pending && g_page_mode == PAGE_UNKNOWN)
        printf(GRAY "  ├─ " RESET "Pages       " CYAN "pending" RESET
               GRAY "  (determined after allocation)\n" RESET);
    else if (g_page_note[0])
        printf(GRAY "  ├─ " RESET "Pages       " CYAN "%s" RESET
               GRAY "  (%s)\n" RESET, page_mode_str(), g_page_note);
    else
        printf(GRAY "  ├─ " RESET "Pages       " CYAN "%s\n" RESET, page_mode_str());
    printf(GRAY "  └─ " RESET "Max Alloc   " CYAN "%zu MiB\n\n" RESET, max_mb);
}

/* Shows the currently selected test scope - same tree style as
 * print_sysinfo(), so both blocks are perceived as visually related.
 * BENCH_SEC is read directly as a global variable (already handled
 * this way in several places in the file, e.g. g_total/g_done), no
 * parameter needed. It only governs the Random and Latency measurements
 * (Sequential runs on fixed 10 ms windows) and differs from the default
 * only with -fast, so the line appears only then. */
static void print_testsettings(TestSet set) {
    printf(BOLD WHITE "  Actual Testsettings\n" RESET);
    printf(GRAY "  ├─ " RESET "Test Set    " CYAN "%s\n" RESET, set_name[set]);
    if (BENCH_SEC != BENCH_SEC_DEFAULT)
        printf(GRAY "  ├─ " RESET "Time/Test   " CYAN "%.1fs" RESET
               GRAY "  (-fast)\n" RESET, BENCH_SEC);
    printf(GRAY "  └─ " RESET "Sections    " CYAN "%s\n\n" RESET, set_sections[set]);
}

/* Draws the test set selection (current entry highlighted in BOLD
 * GREEN, analogous to the RAMpage template) as well as the Tools and
 * Control blocks. No Exit entry (since 0.7.6): simply closing the
 * window/terminal does the same thing, a dedicated menu option for
 * that was superfluous. Since 0.7.8, [8]/[9] hold two new test sets
 * (Loaded Latency, R/W Ratio Sweep - [8] used to be reserved/unused),
 * so Thread Count moved from [9] to [10]; since 0.9.0, [10] is the
 * Chain Sweep and Thread Count sits at [11]; since 0.9.2, [12] Kernel
 * Width switches the sequential kernels between AVX-512 and AVX2 (only
 * shown with AVX-512). Since 0.10.0, [1] is the Benchmark and All
 * Tests is gone (Thread Count [11], Kernel Width [12]). Since 0.10.1,
 * [12] is the Score List (always there) and Kernel Width sits at [13],
 * so CPUs without AVX-512 have no gap in the numbering - the tools
 * follow N_SETS, nothing else is numbered by hand. */
static void print_menu(TestSet set) {
    sep(0, 80);
    printf(BOLD WHITE "  Test Sets\n" RESET);
    sep(0, 80);
    for (int i = 0; i < N_SETS; i++) {
        /* A two-digit number takes one column from the name, so the
         * descriptions stay aligned. */
        int w = (i + 1 >= 10) ? 16 : 17;
        if (i == (int)set)
            printf(BOLD GREEN "  [%d] %-*s" RESET BOLD GREEN " %s\n" RESET,
                   i + 1, w, set_name[i], set_desc[i]);
        else
            printf(GRAY "  [%d] " RESET "%-*s" GRAY " %s\n" RESET,
                   i + 1, w, set_name[i], set_desc[i]);
    }
    printf("\n");
    printf(BOLD WHITE "  Tools\n" RESET);
    sep(0, 80);
    printf(GRAY "  [%d] " RESET "%-20s" GRAY " %s\n" RESET,
           N_SETS + 1, "Thread Count", "Change worker thread count for this run");
    printf(GRAY "  [%d] " RESET "%-20s" GRAY " %s\n" RESET,
           N_SETS + 2, "Score List", "Known systems and your last Benchmarks");
    /* Only where there is something to switch: without AVX-512 the
     * sequential kernels are AVX2 anyway. */
    if (g_seq_avx512_avail)
        printf(GRAY "  [%d] " RESET "%-20s " CYAN "%-8s" RESET GRAY "(switch to %s)\n" RESET,
               N_SETS + 3, "Kernel Width",
               g_seq_avx512 > 0 ? "AVX-512" : "AVX2",
               g_seq_avx512 > 0 ? "AVX2" : "AVX-512");
    printf("\n");
    printf(BOLD WHITE "  Control\n" RESET);
    sep(0, 80);
    printf(GRAY "  [0] " RESET "Start Test\n\n");
    printf(BOLD YELLOW "  Selection: " RESET);
    fflush(stdout);
}

/* Clears the screen + scrollback and moves the cursor to the top left -
 * the menu is completely redrawn on every input instead of being
 * appended, otherwise the selection scrolls off screen after switching
 * back and forth several times. IMPORTANT: must only ever be called
 * inside the menu loop. Not a single time between [0] Start Test and
 * the end of the run does it get called - and back in the menu only
 * after the user confirmed at wait_return_to_menu(), otherwise the
 * results would be wiped before anyone could read them. */
static void clear_screen(void) { printf("\033[2J\033[3J\033[H"); }

/* ─── Progress ────────────────────────────────────────────────────── */
static int g_total, g_done;
/* "Test 2/5  " in front of the counter while a test runs in several parts
 * (Summary x5: five summaries; Benchmark: three summaries, the R/W mix
 * and the loaded latency), empty otherwise. Each part keeps its own
 * line: run_test() closes it with progress_run_done() and starts the
 * next one below, so the finished parts stay visible above the running
 * one. */
static char g_run_tag[24];

/* L3 row of the current run, for the notes in console and CSV: fill in
 * percent (l3_fill_pct(), 0 = differs per domain) and the number of
 * buffer placements the bandwidth was averaged over (run_l3_places(),
 * 0 = row not measured). Set in run_test(). */
static int g_l3_fill   = 100 * LEVEL_FILL_NUM / LEVEL_FILL_DEN;
static int g_l3_places = 0;
static void progress(const char *mode, const char *op, const char *szlbl) {
    g_done++;
    /* Record the label of the currently running measurement point -
     * bench_note_spread() attaches it to the spread record, so the
     * warning at the end says WHERE it came from instead of just THAT
     * something had spread. */
    /* fmt_size() right-aligns (" 16 KiB") - in running text that would
     * be a double gap. */
    const char *sz = szlbl;
    while (*sz == ' ') sz++;
    snprintf(g_cur_label, sizeof(g_cur_label), "%s %s @ %s", mode, op, sz);
    printf(GRAY "  %s[%2d/%2d]  %-12s  %-8s  %-9s...    " RESET "\r",
           g_run_tag, g_done, g_total, mode, op, szlbl);
    fflush(stdout);
}

/* Replaces the progress line of a finished run by its final state and
 * moves on to the next line. */
static void progress_run_done(void) {
    printf("\033[2K\r" GRAY "  %s[%2d/%2d]  finished\n" RESET,
           g_run_tag, g_done, g_total);
    fflush(stdout);
}

/* One cell of a bandwidth table; a negative value means "not measured"
 * and is shown as a dash (random rows within L1, see rnd_set_for()). */
static void print_bw_cell(const char *col, double v) {
    if (v >= 0) printf("%s%8.3f     " RESET, col, v);
    else        printf(GRAY "%8s     " RESET, "-");
}

static void print_bw_section(const char *title, BWRow *rows,
                              int show_seq, const CacheInfo *cache) {
    sep(0, 80);
    printf(BOLD WHITE "  %s\n" RESET, title);
    sep(0, 80);
    printf(GRAY "  %-9s  " RESET
           BOLD GREEN  "%-13s" RESET
           BOLD BLUE   "%-13s" RESET
           BOLD MAGENTA"%-13s" RESET "\n",
           "Size", "Read  GB/s", "Write GB/s", "Copy  GB/s");
    sep(0, 80);

    int skipped = 0;
    for (int i = 0; i < N_SIZES; i++) {
        if (!rows[i].valid) continue;
        char szlbl[16]; fmt_size(szlbl, TEST_SIZES[i]);
        double r = show_seq ? rows[i].seq_read  : rows[i].rnd_read;
        double w = show_seq ? rows[i].seq_write : rows[i].rnd_write;
        double c = show_seq ? rows[i].seq_copy  : rows[i].rnd_copy;
        /* Color per row follows the test size's actual cache level -
         * consistent with the summary and latency curve, instead of an
         * independent percent-of-max scheme per table. */
        const char *col = lvl_color[cache_level_of(TEST_SIZES[i], cache)];
        printf("  " GRAY "%-9s" RESET "  ", szlbl);
        print_bw_cell(col, r);
        print_bw_cell(col, w);
        print_bw_cell(col, c);
        printf("\n");
        if (r < 0 || w < 0 || c < 0) skipped = 1;
    }
    if (!show_seq && skipped)
        printf(GRAY "  (-: a core's share of this size still fits into its L1,"
               " which has no random\n   bandwidth of its own)\n" RESET);
}

/* cache is the latency core's view of the levels (lat_cache in main()):
 * on a hybrid CPU the curve runs on a P-core, and its bends sit at
 * that core's L1/L2, not at the smallest ones in the system. */
static void print_latency(size_t max_alloc_bytes, double out_lats[N_LAT],
                           const CacheInfo *cache, int min_idx) {
    /* Labels matching LAT_SIZES[] */
    const char *lat_labels[] = {
        " 16 KiB"," 32 KiB"," 48 KiB"," 64 KiB","128 KiB","256 KiB","512 KiB",
        "  1 MiB","  2 MiB","  4 MiB","  6 MiB","  8 MiB"," 12 MiB"," 16 MiB",
        " 24 MiB"," 32 MiB"," 48 MiB"," 64 MiB"," 96 MiB","128 MiB",
        "192 MiB","256 MiB","384 MiB","512 MiB",
        "768 MiB","  1 GiB","  2 GiB"
    };
    double max_lat = 0;
    for (int i = 0; i < N_LAT; i++) {
        out_lats[i] = -1.0;
        if (LAT_SIZES[i] > max_alloc_bytes) continue;
        if (i < min_idx) continue;
        progress("Latency", "Curve", lat_labels[i]);
        out_lats[i] = bench_latency_pinned(LAT_SIZES[i]);
        if (out_lats[i] > max_lat) max_lat = out_lats[i];
    }
    sep(0, 80);
    /* The CPU belongs in the title: which core the curve came from
     * decides where it bends - with heterogeneous L3 (which cache
     * domain) just as with P- and E-cores (which L1/L2). */
    {
        char where[48];
        if (g_lat.cpu >= 0) snprintf(where, sizeof(where), "CPU %d", g_lat.cpu);
        else                snprintf(where, sizeof(where), "not pinned");
        if (cache->l3_min < cache->l3) {
            /* fmt_size() pads to a fixed column width - in running text
             * that would give double spaces, so it's trimmed here. */
            char big[16]; fmt_size(big, cache->l3);
            const char *bigp = big; while (*bigp == ' ') bigp++;
            printf(BOLD WHITE "  Latency Curve  " GRAY
                   "(Pointer Chasing, %s, %s L3 domain)\n" RESET, where, bigp);
        } else {
            printf(BOLD WHITE "  Latency Curve  " GRAY
                   "(Pointer Chasing, %s)\n" RESET, where);
        }
    }
    sep(0, 80);
    for (int i = 0; i < N_LAT; i++) {
        if (out_lats[i] < 0) continue;
        double lat = out_lats[i];
        /* Color follows the test size's actual cache level instead of
         * fixed ns thresholds - consistent with the bandwidth tables
         * and the summary. */
        const char *color = lvl_color[cache_level_of(LAT_SIZES[i], cache)];
        printf("  " GRAY "%s" RESET "  %s%7.1f ns" RESET "  ", lat_labels[i], color, lat);
        bar(lat, max_lat, 32, color);
        printf("\n");
    }
    printf("\n  " GRAY
           GREEN  " # " RESET "L1   "
           CYAN   " # " RESET "L2   "
           YELLOW " # " RESET "L3   "
           ORANGE " # " RESET "DRAM\n");
}

/* ─── Loaded Latency mode (since 0.7.8, menu [8]) ──────────────────────
 *
 * Standalone mode: skips the classic sweep table / 5-row summary /
 * sum_progress_steps() entirely - that machinery is shaped for the
 * run_seq/run_rnd/run_lat + SUM_ROWS model and doesn't fit an
 * injection-level sweep. Own progress accounting, no spread/IQR
 * tracking (consistent with the existing idle Latency curve above,
 * which also doesn't feed bench_note_spread() - that's specific to the
 * windowed SEQ_BENCH_CORE path this mode never uses). No CSV output. */
/* One row of the Loaded Latency table: scope, chain size, load level
 * and kind, background cores, the paced target, the bandwidth they
 * actually moved during the timed window, latency. */
static void print_loadlat_row(const char *scope, const char *szlbl, const char *col,
                              const LoadLatPoint *pt) {
    char lvl[16], cores[24];
    if (pt->pct > 0) snprintf(lvl, sizeof(lvl), "%d%%", pt->pct);
    else             snprintf(lvl, sizeof(lvl), "idle");
    snprintf(cores, sizeof(cores), "%d/%d", pt->bg_threads, pt->bg_avail);
    printf("  " GRAY "%-6s  %-9s  " RESET "%s%4s" RESET "  %-5s  %5s", scope, szlbl, col, lvl,
           pt->pct > 0 ? load_kind_name[pt->kind] : "-", cores);
    if (pt->target_gbps > 0)  printf("  %7.1f GB/s", pt->target_gbps);
    else if (pt->pct == 100)  printf(GRAY "  %12s" RESET, "unthrottled");
    else                      printf(GRAY "  %12s" RESET, "-");
    if (pt->bg_gbps >= 0) printf("  %7.1f GB/s", pt->bg_gbps);
    else                  printf(GRAY "  %12s" RESET, "-");
    if (pt->lat_ns > 0) printf("  %7.1f ns\n", pt->lat_ns);
    else                printf(GRAY "  %10s\n" RESET, "-");
}

static void print_loaded_latency(const LoadLatPoint *dram_pts, int n_dram,
                                 size_t dram_bytes, int dram_valid,
                                 size_t dram_bg_bytes,
                                 const LoadLatPoint *l3_pts, int n_l3,
                                 size_t l3_bytes, int l3_available,
                                 size_t l3_bg_bytes) {
    sep(0, 80);
    printf(BOLD WHITE "  Loaded Latency  " GRAY
           "(pointer chasing under background sequential load)\n" RESET);
    sep(0, 80);
    printf(GRAY "  %-6s  %-9s  %4s  %-5s  %5s  %12s  %12s  " RESET BOLD WHITE "%10s\n" RESET,
           "Scope", "Size", "Load", "Type", "Cores", "Target", "Load BW", "Latency");
    sep(0, 80);

    char szlbl[16];
    if (!dram_valid || n_dram == 0) {
        printf(GRAY "  DRAM    (skipped - configured size limit too close to L3)\n" RESET);
    } else {
        fmt_size_precise(szlbl, dram_bytes);
        for (int i = 0; i < n_dram; i++)
            print_loadlat_row("DRAM", szlbl, lvl_color[3], &dram_pts[i]);
    }
    if (!l3_available || n_l3 == 0) {
        printf(GRAY "  L3      (skipped - no sibling cores found in the latency core's L3 domain)\n" RESET);
    } else {
        fmt_size_precise(szlbl, l3_bytes);
        for (int i = 0; i < n_l3; i++)
            print_loadlat_row("L3", szlbl, lvl_color[2], &l3_pts[i]);
    }
    printf(GRAY "\n  (Background load: sequential write or read, one thread on every\n"
           "   physical core except the one the latency measurement is pinned\n"
           "   to. 100%% runs them unthrottled and is measured first;\n"
           "   25/50/75%% pace the same threads to that share of the 100%%\n"
           "   bandwidth. Every level is measured %d times with a fresh load,\n"
           "   the median is shown. Load BW: bytes the background threads\n"
           "   wrote or read during the timed latency window; each store also\n"
           "   reads its line first, so a write load carries about that much\n"
           "   in both bus directions.)\n" RESET, LOADLAT_REPS);
    /* Size names the latency chain. The DRAM background load works on
     * the bandwidth point, which is larger since 0.9.0; the L3 load on
     * the other half of the L3 budget. */
    {
        char bg[16], bg3[16]; fmt_size_precise(bg, dram_bg_bytes);
        fmt_size_precise(bg3, l3_bg_bytes);
        const char *bgp = bg; while (*bgp == ' ') bgp++;
        const char *bg3p = bg3; while (*bg3p == ' ') bg3p++;
        printf(GRAY "  (Latency on CPU %d, latency buffer %s)\n", g_lat.cpu, lat_pages_str());
        if (dram_valid && n_dram > 0)  printf("  (DRAM background buffer %s", bgp);
        if (l3_available && n_l3 > 1)  printf("%sL3 background buffer %s",
                                              (dram_valid && n_dram > 0) ? "  |  " : "  (", bg3p);
        if ((dram_valid && n_dram > 0) || (l3_available && n_l3 > 1)) printf(")\n");
        printf(RESET);
    }
}

/* Idle point plus the four load levels of each load kind on one scope;
 * without a single background core only the idle point. The idle point
 * builds the chain, the loaded points walk it again (the same way as
 * the Benchmark). Returns the number of points. */
static int loadlat_scope(const int *cpus, int n_cpus, size_t buf_bytes, char *buf,
                         const WorkPlan *bg_plan,
                         size_t lat_size, const char *scope, LoadLatPoint *out) {
    char szlbl[16];
    fmt_size_precise(szlbl, lat_size);
    progress("Loaded Lat", scope, szlbl);
    out[0].pct = 0;
    loadlat_measure(cpus, 0, 0, NULL, NULL, LOAD_WRITE, 0.0, 1, bench_latency_pinned,
                    lat_size, &out[0]);
    out[0].bg_avail = n_cpus;
    if (n_cpus < 1 || !buf || !(out[0].lat_ns > 0)) return 1;
    for (int k = 0; k < LOAD_KINDS; k++)
        loadlat_levels(cpus, n_cpus, buf_bytes, buf, bg_plan, (LoadKind)k,
                       bench_latency_reuse, lat_size, scope, out + 1 + k * LOAD_FRAC_N);
    return LOADLAT_LEVELS;
}

static void run_loaded_latency_mode(const CacheInfo *cache, const Topology *topo,
                                    size_t dram_target, int dram_valid,
                                    size_t lat_dram) {
    int l3_phys = topo_phys_of_cpu(topo, topo->lat_cpu);

    int dram_cpus[MAX_THREADS];
    int n_dram_cpus = loadlat_dram_cpus(topo, dram_cpus);

    int l3_cpus[MAX_THREADS], n_l3_cpus = 0;
    if (l3_phys >= 0) {
        int dom = topo->core_domain[l3_phys];
        for (int i = 0; i < topo->phys_cores && n_l3_cpus < MAX_THREADS; i++) {
            if (i == l3_phys || topo->core_domain[i] != dom) continue;
            l3_cpus[n_l3_cpus++] = topo->core_cpu[i];
        }
    }
    /* Chain and background buffer share the L3 budget (l3_target_max())
     * half and half: each at the full budget would add up to 150% of the L3, the
     * load would evict the chain and the L3 rows would measure DRAM.
     * The idle point uses the same chain, so all L3 rows compare. */
    size_t l3_budget   = l3_target_max(cache, topo);
    size_t l3_bytes    = (l3_budget / 2) & ~(size_t)4095;
    size_t l3_bg_bytes = l3_budget - l3_bytes;
    int l3_available = (l3_phys >= 0 && l3_bytes > 0);

    int do_dram = dram_valid, do_l3 = l3_available;

    /* Latency block first, before the background buffers - see
     * lat_block_init(). Large enough for both scopes. */
    {
        size_t need = do_dram ? lat_dram : 0;
        if (do_l3 && l3_bytes > need) need = l3_bytes;
        if (need > 0 && !lat_block_init(need, topo->lat_cpu)) {
            fprintf(stderr, "Allocation failed for Loaded Latency.\n");
            return;
        }
    }

    /* A failed background buffer leaves the scope with its idle point
     * only - skip the load, don't crash. */
    char *dram_buf = NULL, *l3_buf = NULL;
    if (do_dram && n_dram_cpus > 0) {
        dram_buf = (char *)mem_alloc(dram_target);
        if (dram_buf) memset(dram_buf, 0xAA, dram_target);
    }
    if (dram_buf) page_mode_verify(dram_target);

    /* Page colours (col_begin()): the chains run over pages spread over
     * the colours, and the L3 background load gets pages chosen the
     * same way from the DRAM buffer - the two halves of the L3 budget
     * then fill every colour to the same degree. Without colours, or if
     * that fails, the load runs on a buffer of its own as before. */
    WorkPlan l3_bg_placed, *l3_bg_plan = NULL;
    if (col_begin(topo)) {
        int ml = (g_lat.buf && g_lat.mode == PAGE_LARGE)
               ? col_map_add(g_lat.buf, g_lat.bytes) : -1;
        int md = (dram_buf && g_page_mode == PAGE_LARGE)
               ? col_map_add(dram_buf, dram_target) : -1;
        if (col_prepare()) {
            col_lat_order(ml, 2 * l3_largest(topo));
            if (do_l3 && n_l3_cpus > 0 && md >= 0) {
                WorkPlan lp;
                loadlat_plan_build(&lp, l3_bg_bytes, n_l3_cpus, l3_cpus, n_l3_cpus);
                if (col_place_sets(1, &lp, NULL, &l3_bg_placed, NULL, topo, md, -1, 0) == 1)
                    l3_bg_plan = &l3_bg_placed;
            }
        }
        col_end();
    }
    if (do_l3 && n_l3_cpus > 0 && !l3_bg_plan) {
        l3_buf = (char *)mem_alloc(l3_bg_bytes);
        if (l3_buf) memset(l3_buf, 0xAA, l3_bg_bytes);
    }
    char *l3_bg_buf = l3_bg_plan ? dram_buf : l3_buf;

    g_total = (do_dram ? (dram_buf  ? LOADLAT_LEVELS : 1) : 0)
            + (do_l3   ? (l3_bg_buf ? LOADLAT_LEVELS : 1) : 0);
    g_done  = 0;

    LoadLatPoint dram_pts[LOADLAT_LEVELS], l3_pts[LOADLAT_LEVELS];
    int n_dram_pts = do_dram ? loadlat_scope(dram_cpus, dram_buf ? n_dram_cpus : 0,
                                             dram_target, dram_buf, NULL, lat_dram,
                                             "DRAM", dram_pts) : 0;
    int n_l3_pts   = do_l3   ? loadlat_scope(l3_cpus, l3_bg_buf ? n_l3_cpus : 0,
                                             l3_bg_bytes, l3_bg_buf, l3_bg_plan, l3_bytes,
                                             "L3", l3_pts) : 0;

    printf("\033[2K\r");
    print_loaded_latency(dram_pts, n_dram_pts, lat_dram, dram_valid, dram_target,
                         l3_pts, n_l3_pts, l3_bytes, l3_available, l3_bg_bytes);

    mem_free(dram_buf, dram_target);
    mem_free(l3_buf, l3_bg_bytes);
    lat_block_free();
}

/* ─── Benchmark: loaded latency ───────────────────────────────────────
 *
 * The score's loaded-latency part: the DRAM latency point under the
 * same background write and read load as the Loaded Latency test set,
 * at the same four levels each (25/50/75% of the unthrottled bandwidth
 * and 100%), on the chain the last summary run left in the latency
 * block (bench_latency_reuse()). The paced levels show how fast the
 * queue grows on the way to saturation - where memory tuning shows -
 * the 100% level the saturated path itself; all eight enter the score
 * with equal weight. The background threads work on the DRAM bandwidth
 * buffer of the summary, which the run holds anyway. out[] holds the
 * write levels first, then the read levels, each in load_pct[] order.
 * Returns the number of points filled (BENCH_LOAD_N), 0 without a
 * single background core. */
#define BENCH_LOAD_N LOAD_POINTS

static int bench_loaded_latency(const Topology *topo, char *bg_buf, size_t bg_bytes,
                                size_t lat_size, LoadLatPoint *out) {
    int cpus[MAX_THREADS];
    int avail = loadlat_dram_cpus(topo, cpus);
    if (avail < 1 || !bg_buf || bg_bytes == 0) return 0;
    for (int k = 0; k < LOAD_KINDS; k++)
        loadlat_levels(cpus, avail, bg_bytes, bg_buf, NULL, (LoadKind)k,
                       bench_latency_reuse, lat_size, "DRAM", out + k * LOAD_FRAC_N);
    return BENCH_LOAD_N;
}

/* ─── R/W Ratio Sweep mode (since 0.7.8, menu [9]) ───────────────────────
 *
 * Standalone mode, same reasoning as Loaded Latency above: doesn't fit
 * the classic SUM_ROWS shape, gets its own progress accounting and its
 * own output. UNLIKE Loaded Latency, this DOES run through the existing
 * windowed SEQ_BENCH_CORE path (via run_write_plan()), so it genuinely
 * feeds bench_note_spread()/g_spread_* - spread_reset() is called first
 * so this run's IQR figures start clean; no classic mode ever runs
 * concurrently in the same process, so reading those globals afterward
 * is safe. No CSV output. */
#define RWMIX_LEVELS 5
static const char *rwmix_label[RWMIX_LEVELS] = {
    "100R/0W", "75R/25W", "50R/50W", "25R/75W", "0R/100W"
};
static WriteFn rwmix_fn[RWMIX_LEVELS] = {
    rwmix_bench_100r, rwmix_bench_75r25w, rwmix_bench_50r50w,
    rwmix_bench_25r75w, rwmix_bench_0r100w
};

static void print_rw_ratio_sweep(const double *gbps, size_t dram_bytes) {
    char szlbl[16]; fmt_size_precise(szlbl, dram_bytes);
    sep(0, 80);
    printf(BOLD WHITE "  R/W Ratio Sweep  " GRAY
           "(DRAM, %s, per-cacheline interleave)\n" RESET, szlbl);
    sep(0, 80);
    printf(GRAY "  %-10s  " RESET BOLD ORANGE "%s\n" RESET, "Ratio", "GB/s");
    sep(0, 80);
    for (int i = 0; i < RWMIX_LEVELS; i++)
        printf("  " GRAY "%-10s" RESET "  " ORANGE "%8.3f\n" RESET,
               rwmix_label[i], gbps[i]);
    printf(GRAY "\n  (Bytes counted once per touched byte, not 2x like Copy -\n"
           "   this partitions the buffer into a read portion and a write\n"
           "   portion, the same bytes are never touched twice.)\n" RESET);
    int typ = spread_typical();
    if (typ >= SPREAD_WARN_PCT)
        printf(GRAY "  Run stability: typical window spread %d%% (IQR, aggregate)"
               " - worst %d%% at %s\n" RESET, typ, g_spread_max_pct, g_spread_where);
}

static void run_rw_ratio_mode(const Topology *topo, int threads,
                              size_t dram_target, int dram_valid) {
    if (!dram_valid) {
        sep(0, 80);
        printf(GRAY "  R/W Ratio Sweep: skipped - configured size limit too\n"
               "  close to L3, no reliable DRAM point available.\n" RESET);
        return;
    }
    g_total = RWMIX_LEVELS;
    g_done  = 0;
    spread_reset();

    char *buf = (char *)mem_alloc(dram_target);
    if (!buf) {
        fprintf(stderr, "Allocation failed for R/W Ratio Sweep.\n");
        return;
    }
    memset(buf, 0xAA, dram_target);
    page_mode_verify(dram_target);

    int t = (threads > 1) ? threads : 1;
    WorkPlan plan;
    plan_split(&plan, dram_target, t, topo);

    char szlbl[16]; fmt_size_precise(szlbl, dram_target);
    double gbps[RWMIX_LEVELS];
    for (int i = 0; i < RWMIX_LEVELS; i++) {
        progress("RW Ratio", rwmix_label[i], szlbl);
        gbps[i] = run_write_plan(&plan, rwmix_fn[i], NULL, buf);
    }

    printf("\033[2K\r");
    print_rw_ratio_sweep(gbps, dram_target);

    mem_free(buf, dram_target);
}

/* ─── Chain Sweep mode (since 0.9.0, menu [10]) ────────────────────────
 *
 * Random read over the number of chains per thread, at the summary's
 * L2, L3 and DRAM points. This is the series the fixed chain counts of
 * the summary kernels were chosen from: a level counts as saturated
 * where the figure stops rising with more chains. One chain is the
 * latency-bound case (each access waits for the previous one), the
 * plateau is what the level delivers once enough requests are in
 * flight. Having the series as a test set lets any machine show where
 * its own plateau lies, instead of taking the constants on trust.
 *
 * All rows use the same kernel shape (cursor array, constant chain
 * count), so the chain count is the only thing that changes along a
 * column, and the clock is read after the same number of accesses in
 * every row. Read only: the copy kernel with its cursors in memory is
 * store-buffer-bound on some cores, a chain series of it would show
 * that bound instead of the cache.
 *
 * Standalone mode like the R/W Ratio Sweep: own progress accounting,
 * own output, no CSV. */
#define CHSWEEP_N 10
static const int    chsweep_chains[CHSWEEP_N] = { 1, 2, 4, 8, 12, 16, 24, 32, 48, 64 };
static const ReadFn chsweep_fn[CHSWEEP_N] = {
    rnd_read_arr1,  rnd_read_arr2,  rnd_read_arr4,  rnd_read_arr8,  rnd_read_arr12,
    rnd_read_arr16, rnd_read_arr24, rnd_read_arr32, rnd_read_arr48, rnd_read_arr64
};
static const PrepFn chsweep_prep[CHSWEEP_N] = {
    rnd_prep_1,  rnd_prep_2,  rnd_prep_4,  rnd_prep_8,  rnd_prep_12,
    rnd_prep_16, rnd_prep_24, rnd_prep_32, rnd_prep_48, rnd_prep_64
};
#define CHSWEEP_LEVELS 3

static void run_chain_sweep_mode(const CacheInfo *cache, const Topology *topo,
                                 int threads, size_t dram_target, int dram_valid,
                                 size_t max_size) {
    static const char *lname[CHSWEEP_LEVELS] = { "L2", "L3", "DRAM" };
    static const char *lmode[CHSWEEP_LEVELS] = { "Chains L2", "Chains L3", "Chains DRAM" };
    const char *lcol[CHSWEEP_LEVELS] = { lvl_color[1], lvl_color[2], lvl_color[3] };
    int base_t = (threads > 1) ? threads : 1;

    /* The same plans the summary uses for these three rows. */
    WorkPlan plan[CHSWEEP_LEVELS];
    int ok[CHSWEEP_LEVELS];
    size_t l2sz = level_target(cache->l2);
    plan_private(&plan[0], l2sz, base_t, topo, max_size);
    ok[0] = (plan[0].n > 0);
    ok[1] = plan_l3(&plan[1], cache, topo, base_t, max_size, 0);
    ok[2] = (dram_valid && dram_target <= max_size);
    if (ok[2]) plan_split(&plan[2], dram_target, base_t, topo);
    else       plan[2].n = 0;

    size_t need = 0;
    int n_ok = 0;
    for (int l = 0; l < CHSWEEP_LEVELS; l++) {
        if (!ok[l]) continue;
        n_ok++;
        for (int i = 0; i < plan[l].n; i++)
            if (plan[l].off[i] + plan[l].len[i] > need)
                need = plan[l].off[i] + plan[l].len[i];
    }
    if (n_ok == 0 || need == 0) {
        sep(0, 80);
        printf(GRAY "  Chain Sweep: skipped - no level measurable within the\n"
               "  configured size limit.\n" RESET);
        return;
    }
    /* Room to pick the L3 chunks' pages by colour (col_place_sets()),
     * where the DRAM plan doesn't already provide it. */
    if (ok[1] && need < 8 * plan[1].total && 8 * plan[1].total <= max_size)
        need = 8 * plan[1].total;
    g_total = n_ok * CHSWEEP_N;
    g_done  = 0;

    char *buf = (char *)mem_alloc(need);
    if (!buf) {
        fprintf(stderr, "Allocation failed for Chain Sweep.\n");
        return;
    }
    memset(buf, 0xAA, need);
    page_mode_verify(need);
    if (ok[1] && col_begin(topo)) {
        int m = (g_page_mode == PAGE_LARGE) ? col_map_add(buf, need) : -1;
        static WorkPlan placed;
        if (col_prepare()
            && col_place_sets(1, &plan[1], NULL, &placed, NULL, topo, m, -1, 0) == 1)
            plan[1] = placed;
        col_end();
    }

    double gbps[CHSWEEP_LEVELS][CHSWEEP_N];
    for (int l = 0; l < CHSWEEP_LEVELS; l++) {
        for (int i = 0; i < CHSWEEP_N; i++) {
            gbps[l][i] = -1.0;
            if (!ok[l]) continue;
            char op[16]; snprintf(op, sizeof(op), "%d ch", chsweep_chains[i]);
            char szlbl[16];
            fmt_size_precise(szlbl, (l == 0) ? l2sz : plan[l].total);
            progress(lmode[l], op, szlbl);
            gbps[l][i] = run_read_plan(&plan[l], chsweep_fn[i], chsweep_prep[i], buf);
        }
    }

    printf("\033[2K\r");
    sep(0, 80);
    printf(BOLD WHITE "  Chain Sweep  " GRAY
           "(random read, 64 B counted per access)\n" RESET);
    sep(0, 80);
    printf(GRAY "  %-8s" RESET, "Chains");
    for (int l = 0; l < CHSWEEP_LEVELS; l++) {
        char h[24]; snprintf(h, sizeof(h), "%s GB/s", lname[l]);
        printf(BOLD "%s%-14s" RESET, lcol[l], h);
    }
    printf("\n");
    sep(0, 80);
    for (int i = 0; i < CHSWEEP_N; i++) {
        printf("  " GRAY "%-8d" RESET, chsweep_chains[i]);
        for (int l = 0; l < CHSWEEP_LEVELS; l++) {
            if (gbps[l][i] >= 0) printf("%s%9.1f     " RESET, lcol[l], gbps[l][i]);
            else                 printf(GRAY "%9s     " RESET, "-");
        }
        printf("\n");
    }
    printf(GRAY "\n  (Sizes:");
    for (int l = 0; l < CHSWEEP_LEVELS; l++) {
        if (!ok[l]) continue;
        char sz[16]; fmt_size_precise(sz, (l == 0) ? l2sz : plan[l].total);
        const char *szp = sz; while (*szp == ' ') szp++;
        if (l == 0) printf(" L2 %d x %s", plan[l].n, szp);
        else        printf("%s %s %s", (l > 0 && (ok[0] || (l == 2 && ok[1]))) ? "," : "",
                           lname[l], szp);
    }
    printf("  |  Pages: %s)\n", page_mode_str());
    printf("  (One chain is the latency-bound case; a level is saturated where\n"
           "   its column stops rising. The summary measures L2 with 14 chains\n"
           "   in registers, L3 and DRAM with 32.)\n" RESET);

    mem_free(buf, need);
}

/* ─── CSV export ──────────────────────────────────────────────────────
 *
 * Written ONLY after the test run is fully complete, right before
 * freeing the buffers - all values already sit in rows[], lats[], and
 * sum[] at that point, nothing gets measured again. A write failure
 * (no write permission in the working directory, disk full) doesn't
 * abort the run: the results are already fully displayed in the
 * terminal at that point, aborting would only devalue the on-screen
 * output. A notice line is printed instead.
 *
 * Values that weren't measured are written as an EMPTY cell, not as
 * "n/a" or 0: this keeps the column structure identical across all
 * test sets (a Latency-Only run has the same columns as an All-Tests
 * run), and spreadsheets ignore empty cells in charts and averages,
 * while 0 would distort the scales. */

/* ';' in free text (CPU model, kernel string) would shift the
 * columns - replaced with ',' for that reason. */
static const char *csv_text(char *buf, size_t n, const char *s) {
    size_t i = 0;
    if (n == 0) return buf;
    for (; s[i] && i + 1 < n; i++) buf[i] = (s[i] == ';') ? ',' : s[i];
    buf[i] = '\0';
    return buf;
}

/* Number with a decimal comma; negative values count as "not measured"
 * and produce an empty cell. The substitution is safe because the
 * program never changes the locale, so printf always returns '.'. */
static const char *csv_num(char *buf, size_t n, double v, int prec) {
    if (n == 0) return buf;
    if (v < 0) { buf[0] = '\0'; return buf; }
    snprintf(buf, n, "%.*f", prec, v);
    for (char *p = buf; *p; p++) if (*p == '.') *p = ',';
    return buf;
}

/* Size label without the column padding of fmt_size_precise(), also
 * with a decimal comma (e.g. "1,5 GiB"). The machine-readable size is
 * already available as a byte count in the adjacent column anyway. */
static const char *csv_size(char *buf, size_t n, size_t sz) {
    char tmp[16];
    fmt_size_precise(tmp, sz);
    const char *p = tmp;
    while (*p == ' ') p++;
    snprintf(buf, n, "%s", p);
    for (char *q = buf; *q; q++) if (*q == '.') *q = ',';
    return buf;
}

/* Return value: 1 = directory exists afterward. EEXIST is the normal
 * case from the second run on and not an error. */
static int ensure_dir(const char *path) {
#ifdef _WIN32
    if (_mkdir(path) == 0) return 1;
#else
    if (mkdir(path, 0755) == 0) return 1;
#endif
    return (errno == EEXIST);
}

/* Filename: RAMmler_DDMMYY_HHMM.csv (12.08.26 15:52 -> 120826_1552).
 * Both timestamps come from a SINGLE time() call, otherwise the
 * filename and header line could drift apart across a minute
 * boundary. */
static void log_stamps(char *fname, size_t nf, char *human, size_t nh) {
    time_t t = time(NULL);
    struct tm *tmv = localtime(&t);
    if (!tmv) {
        snprintf(fname, nf, "unknown");
        snprintf(human, nh, "unknown");
        return;
    }
    strftime(fname, nf, "%d%m%y_%H%M", tmv);
    strftime(human, nh, "%d.%m.%Y %H:%M:%S", tmv);
}

/* Two runs within the same minute would otherwise land on the same
 * filename and the second would overwrite the first - exactly the
 * case with short -fast comparison runs. On collision, "_2", "_3", ...
 * is appended; the base scheme stays unchanged. */
static void log_path(char *out, size_t n, const char *dir, const char *stamp) {
    snprintf(out, n, "%s/RAMmler_%s.csv", dir, stamp);
    for (int i = 2; i < 100; i++) {
        FILE *probe = fopen(out, "r");
        if (!probe) return;
        fclose(probe);
        snprintf(out, n, "%s/RAMmler_%s_%d.csv", dir, stamp, i);
    }
}

/* Header block - identical in BOTH files, so the summary-only file
 * stays interpretable without the full version too (screenshot
 * substitute: CPU, cache sizes, thread count, and ISA level shape the
 * numbers at least as much as the RAM itself). */
static void csv_write_meta(FILE *f, const CacheInfo *c, const Topology *topo,
                            int threads, int threads_manual, TestSet set,
                            size_t max_mb, const char *stamp_human,
                            int with_spread) {
    OSInfo u; get_os_info(&u);
    char cpu_model[128];
    detect_cpu_model(cpu_model, sizeof(cpu_model));
    double ram_gib = detect_ram_gib();
    char t1[192], t2[192], s1[32], s2[32], s3[32], num[32];

    fprintf(f, "RAMmler;" RAMMLER_VERSION "\n");
    fprintf(f, "Timestamp;%s\n", stamp_human);
    fprintf(f, "CPU;%s\n", csv_text(t1, sizeof(t1), cpu_model));
    if (ram_gib > 0) fprintf(f, "RAM;%s GiB\n", csv_num(num, sizeof(num), ram_gib, 0));
    else             fprintf(f, "RAM;unknown\n");
    snprintf(t2, sizeof(t2), "%s %s", u.sysname, u.release);
    fprintf(f, "Kernel;%s\n", csv_text(t1, sizeof(t1), t2));
    /* Same two-value form as the system block on screen, for the same
     * reason: without it the file wouldn't show that the cores differ. */
    {
        char sx[32];
        if (c->l1_max > c->l1)
            fprintf(f, "Cache L1;%s + %s\n", csv_size(s1, sizeof(s1), c->l1),
                    csv_size(sx, sizeof(sx), c->l1_max));
        else
            fprintf(f, "Cache L1;%s\n", csv_size(s1, sizeof(s1), c->l1));
        if (c->l2_max > c->l2)
            fprintf(f, "Cache L2;%s + %s\n", csv_size(s2, sizeof(s2), c->l2),
                    csv_size(sx, sizeof(sx), c->l2_max));
        else
            fprintf(f, "Cache L2;%s\n", csv_size(s2, sizeof(s2), c->l2));
    }
    /* Both values for heterogeneous CCDs, analogous to the system
     * block on screen - without this addition, the file wouldn't show
     * that only part of the cores see the large L3. */
    if (c->l3_min < c->l3) {
        char s4[32];
        fprintf(f, "Cache L3;%s + %s\n",
                csv_size(s3, sizeof(s3), c->l3), csv_size(s4, sizeof(s4), c->l3_min));
    } else {
        fprintf(f, "Cache L3;%s\n", csv_size(s3, sizeof(s3), c->l3));
    }
    fprintf(f, "Cache L3 total;%s\n", csv_size(s1, sizeof(s1), c->l3_total));
    fprintf(f, "Threads;%d (%s)\n", threads,
            threads_manual ? "manual" : "auto-detected");
    /* Physical cores and page mode belong in the header because both
     * directly determine the numbers below: core count the aggregation
     * of the private levels, page mode the latency above TLB
     * coverage. */
    if (topo)
        fprintf(f, "Physical cores;%d%s\n", topo->phys_cores,
                topo->valid ? "" : " (topology not detected)");
    fprintf(f, "Pages;%s%s%s\n", page_mode_str(),
            g_page_note[0] ? " - " : "", g_page_note);
    /* The latency block has a page mode of its own, and the core it
     * ran on decides which L1/L2 the latency rows describe - both are
     * needed to compare two files' latency columns at all. */
    if (g_lat.buf) {
        if (g_lat.cpu >= 0) fprintf(f, "Latency CPU;%d\n", g_lat.cpu);
        else                fprintf(f, "Latency CPU;not pinned\n");
        fprintf(f, "Latency buffer pages;%s\n", lat_pages_str());
    }
    /* Whether the L3 points ran on pages spread over the L3's page
     * colours (col_begin()) - only where the L3 has them. */
    if (g_col_rep.state > 0)
        fprintf(f, "L3 page colours;%d, spread evenly (%d pages sorted)\n",
                g_col_rep.k, g_col_rep.pages);
    else if (g_col_rep.state < 0)
        fprintf(f, "L3 page colours;%d, not sorted (address order)\n", g_col_rep.k);
    fprintf(f, "Core pinning;%s\n", g_nopin ? "off (--nopin)" : "on");
    {
        char gov[64];
        detect_governor(gov, sizeof(gov));
        if (gov[0]) fprintf(f, "Governor;%s\n", gov);
    }
    fprintf(f, "Build;%s\n", build_isa_level());
    fprintf(f, "Test Set;%s\n", set_name[set]);
    fprintf(f, "Time/Test;%s s\n", csv_num(num, sizeof(num), BENCH_SEC, 1));
    fprintf(f, "Max Alloc;%llu MiB\n", (unsigned long long)max_mb);
    /* Quality metric of the run. Belongs in the header so that when
     * two files are compared later, it's immediately clear whether
     * both are equally trustworthy. Two lines: the typical point
     * decides trustworthiness, the worst one says where things got
     * noisy.
     *
     * The keys name the method and change along with it - 0.7.3 from
     * spread to IQR, 0.7.5 from single thread to thread aggregate.
     * Older files thus have different keys and don't accidentally get
     * compared against the new values. The Summary x5 file has one
     * spread per run and writes them in a block of its own instead
     * (with_spread = 0). */
    if (with_spread) {
        char where[80];
        int typ = spread_typical();
        fprintf(f, "Typical spread (IQR, aggregate);%d %%\n", typ < 0 ? 0 : typ);
        fprintf(f, "Worst spread (IQR, aggregate);%d %%;%s\n",
                g_spread_max_pct,
                csv_text(where, sizeof(where), g_spread_where));
    }
    fprintf(f, "\n");
}

/* Summary - present in both files, the only data block in
 * summary_logs. */
/* Million accesses per second behind a random figure: the table counts
 * 64 B per access (128 for copy), this column gives the access rate
 * itself. Negative stays negative (= empty cell). */
static double rnd_macc(double gbps, int bytes_per_access) {
    return (gbps < 0) ? -1.0 : gbps * 1000.0 / (double)bytes_per_access;
}

/* with_run adds the run number as the rightmost column (Summary x5). */
static void csv_write_summary_head(FILE *f, int with_run) {
    fprintf(f, "Summary (bandwidth in GB/s, latency in ns)\n");
    /* New columns are appended on the right, so the positions of the
     * existing ones stay what older files have. */
    fprintf(f, "Level;Size;Bytes;Threads;Buffer;"
               "SeqRead;SeqWrite;SeqCopy;RndRead;RndWrite;RndCopy;Latency;"
               "RndRead Macc/s;RndWrite Macc/s;RndCopy Macc/s;"
               "Latency size;Latency bytes%s\n", with_run ? ";Run" : "");
}

/* Mean (median = 0) or median (median = 1) of one cell over the runs
 * that measured it (negative = not measured, skipped). -1.0 when no
 * run did. An even count takes the mean of the two middle values. */
static double agg_cell(const SumRow (*sums)[SUM_ROWS], int n_runs, int l,
                       size_t off, int median) {
    double v[SUM_REPEAT_COUNT];
    int n = 0;
    for (int r = 0; r < n_runs && n < SUM_REPEAT_COUNT; r++) {
        if (!sums[r][l].valid) continue;
        double x = *(const double *)((const char *)&sums[r][l] + off);
        if (x < 0) continue;
        v[n++] = x;
    }
    if (n == 0) return -1.0;
    if (!median) {
        double acc = 0.0;
        for (int i = 0; i < n; i++) acc += v[i];
        return acc / n;
    }
    for (int i = 1; i < n; i++) {
        double x = v[i];
        int j = i - 1;
        while (j >= 0 && v[j] > x) { v[j + 1] = v[j]; j--; }
        v[j + 1] = x;
    }
    return (n & 1) ? v[n / 2] : 0.5 * (v[n / 2 - 1] + v[n / 2]);
}

/* Summary x5 (mean) and Benchmark (median): one aggregate of every
 * figure over all runs, per cell. Size, thread count and buffer kind
 * are the same in every run and are taken from the first run that
 * measured the row. The aggregate row is a SumRow like any other, so
 * the console table and the CSV print it with the code they use for a
 * single run. The Benchmark takes the median: with three runs, one
 * disturbed run cannot move it, where it would shift a mean by a third
 * of its deviation. */
static void sum_aggregate(const SumRow (*sums)[SUM_ROWS], int n_runs, SumRow *out,
                          int median) {
    for (int l = 0; l < SUM_ROWS; l++) {
        const SumRow *first = NULL;
        for (int r = 0; r < n_runs && !first; r++)
            if (sums[r][l].valid) first = &sums[r][l];
        out[l] = sums[0][l];
        if (!first) continue;
        out[l] = *first;
        out[l].bw.valid = 0;
        for (int r = 0; r < n_runs; r++)
            if (sums[r][l].valid && sums[r][l].bw.valid) out[l].bw.valid = 1;
#define AGG_OF(field) agg_cell(sums, n_runs, l, \
            offsetof(SumRow, field), median)
        out[l].bw.seq_read  = AGG_OF(bw.seq_read);
        out[l].bw.seq_write = AGG_OF(bw.seq_write);
        out[l].bw.seq_copy  = AGG_OF(bw.seq_copy);
        out[l].bw.rnd_read  = AGG_OF(bw.rnd_read);
        out[l].bw.rnd_write = AGG_OF(bw.rnd_write);
        out[l].bw.rnd_copy  = AGG_OF(bw.rnd_copy);
        out[l].lat          = AGG_OF(lat);
#undef AGG_OF
    }
}

/* run > 0 fills the Run column of csv_write_summary_head(f, 1) with the
 * run number, RUN_MEAN with "Mean" (Summary x5 average), RUN_MEDIAN
 * with "Median" (Benchmark). */
#define RUN_MEAN   (-1)
#define RUN_MEDIAN (-2)
static void csv_write_summary_rows(FILE *f, const SumRow *sum, int run) {
    char sz[32], lsz[32], n1[32], n2[32], n3[32], n4[32], n5[32], n6[32], n7[32];
    char a1[32], a2[32], a3[32];
    for (int l = 0; l < SUM_ROWS; l++) {
        if (!sum[l].valid) continue;
        const BWRow *b = &sum[l].bw;
        int bw = sum[l].bw.valid;
        /* Size describes the bandwidth buffer; a row that only carries
         * a latency value leaves it empty and names its own size in the
         * latency columns. */
        if (bw) fprintf(f, "%s;%s;%llu;%d;", sum_name[l],
                        csv_size(sz, sizeof(sz), sum[l].size),
                        (unsigned long long)sum[l].size, sum[l].threads);
        else    fprintf(f, "%s;;;;", sum_name[l]);
        fprintf(f, "%s;", sum[l].priv ? "private" : "shared");
        /* Check individual fields instead of the whole group: the
         * NT row only has Write and Copy, everything else stays
         * empty. */
        fprintf(f, "%s;%s;%s;%s;%s;%s;%s;",
                csv_num(n1, sizeof(n1), bw ? b->seq_read  : -1.0, 3),
                csv_num(n2, sizeof(n2), bw ? b->seq_write : -1.0, 3),
                csv_num(n3, sizeof(n3), bw ? b->seq_copy  : -1.0, 3),
                csv_num(n4, sizeof(n4), bw ? b->rnd_read  : -1.0, 3),
                csv_num(n5, sizeof(n5), bw ? b->rnd_write : -1.0, 3),
                csv_num(n6, sizeof(n6), bw ? b->rnd_copy  : -1.0, 3),
                csv_num(n7, sizeof(n7), sum[l].lat, 2));
        fprintf(f, "%s;%s;%s;",
                csv_num(a1, sizeof(a1), rnd_macc(bw ? b->rnd_read  : -1.0,  64), 1),
                csv_num(a2, sizeof(a2), rnd_macc(bw ? b->rnd_write : -1.0,  64), 1),
                csv_num(a3, sizeof(a3), rnd_macc(bw ? b->rnd_copy  : -1.0, 128), 1));
        if (sum[l].lat >= 0)
            fprintf(f, "%s;%llu", csv_size(lsz, sizeof(lsz), sum[l].lat_size),
                    (unsigned long long)sum[l].lat_size);
        else
            fprintf(f, ";");
        if (run > 0)                fprintf(f, ";%d", run);
        else if (run == RUN_MEAN)   fprintf(f, ";Mean");
        else if (run == RUN_MEDIAN) fprintf(f, ";Median");
        fprintf(f, "\n");
    }
}

static void csv_write_summary_notes(FILE *f) {
    /* Without these notes, several columns would be misleading: for
     * L1/L2, Size holds the size PER CORE, the Copy values count both
     * directions, and the random columns count whole lines. */
    fprintf(f, "Note;L1/L2 size is per core (private buffer), "
               "aggregate = sum over cores\n");
    fprintf(f, "Note;levels measured at %d%% of cache size", 100 * LEVEL_FILL_NUM / LEVEL_FILL_DEN);
    if (g_l3_fill == 0)
        fprintf(f, ", L3 at %d%% on domains whose way exceeds a 2 MiB page",
                100 * L3_COLOR_FILL_NUM / L3_COLOR_FILL_DEN);
    else if (g_l3_fill != 100 * LEVEL_FILL_NUM / LEVEL_FILL_DEN)
        fprintf(f, ", L3 at %d%% (one way exceeds a 2 MiB page)", g_l3_fill);
    fprintf(f, "; copy counted as read+write\n");
    if (g_l3_places > 1)
        fprintf(f, "Note;L3 bandwidth = mean over %d buffer placements\n", g_l3_places);
    fprintf(f, "Note;random counts 64 B per access (copy 128 B); "
               "Macc/s = million accesses per second; "
               "L1 has no random bandwidth of its own and is not measured\n");
    fprintf(f, "Note;DRAM = %dx total L3 for bandwidth, %dx total L3 for latency\n",
            DRAM_BW_X_L3, DRAM_LAT_X_L3);
    fprintf(f, "Note;latency is single-threaded on the latency CPU, "
               "L1/L2 sized at %d%% of that core's caches\n",
            100 * LEVEL_FILL_NUM / LEVEL_FILL_DEN);
    fprintf(f, "Note;DRAM NT = non-temporal stores (no read-for-ownership), "
               "write/copy only\n");
}

static void csv_write_summary(FILE *f, const SumRow *sum) {
    csv_write_summary_head(f, 0);
    csv_write_summary_rows(f, sum, 0);
    csv_write_summary_notes(f);
}

/* Complete sweep table. Sequential and random sit side by side in ONE
 * table instead of two blocks - both share the size axis, so each row
 * can be compared directly. */
static void csv_write_bandwidth(FILE *f, const BWRow *rows, const CacheInfo *c) {
    char sz[32], n1[32], n2[32], n3[32], n4[32], n5[32], n6[32];
    char a1[32], a2[32], a3[32];
    fprintf(f, "Bandwidth sweep (GB/s)\n");
    fprintf(f, "Size;Bytes;Level;"
               "SeqRead;SeqWrite;SeqCopy;RndRead;RndWrite;RndCopy;"
               "RndRead Macc/s;RndWrite Macc/s;RndCopy Macc/s\n");
    for (int i = 0; i < N_SIZES; i++) {
        if (!rows[i].valid) continue;
        fprintf(f, "%s;%llu;%s;%s;%s;%s;%s;%s;%s;%s;%s;%s\n",
                csv_size(sz, sizeof(sz), TEST_SIZES[i]),
                (unsigned long long)TEST_SIZES[i],
                lvl_name[cache_level_of(TEST_SIZES[i], c)],
                csv_num(n1, sizeof(n1), rows[i].seq_read,  3),
                csv_num(n2, sizeof(n2), rows[i].seq_write, 3),
                csv_num(n3, sizeof(n3), rows[i].seq_copy,  3),
                csv_num(n4, sizeof(n4), rows[i].rnd_read,  3),
                csv_num(n5, sizeof(n5), rows[i].rnd_write, 3),
                csv_num(n6, sizeof(n6), rows[i].rnd_copy,  3),
                csv_num(a1, sizeof(a1), rnd_macc(rows[i].rnd_read,   64), 1),
                csv_num(a2, sizeof(a2), rnd_macc(rows[i].rnd_write,  64), 1),
                csv_num(a3, sizeof(a3), rnd_macc(rows[i].rnd_copy,  128), 1));
    }
    /* The row label states the TOTAL size; which cache level a thread
     * actually hits is determined by size/threads. Without this note,
     * the Level column in the file would be over-interpreted - exactly
     * the reason the summary has measured independently since v6.0. */
    fprintf(f, "Note;Level refers to total size; each thread works on "
               "size/threads (see summary for per-level measurements)\n");
    fprintf(f, "Note;random counts 64 B per access (copy 128 B); empty random "
               "cells: a core's share still fits into its L1\n");
}

/* c is the latency core's view of the levels, see print_latency(). */
static void csv_write_latency(FILE *f, const double *lats, const CacheInfo *c) {
    char sz[32], n1[32];
    fprintf(f, "Latency curve (ns, pointer chasing, single-threaded)\n");
    fprintf(f, "Size;Bytes;Level;Latency\n");
    for (int i = 0; i < N_LAT; i++) {
        if (lats[i] < 0) continue;
        fprintf(f, "%s;%llu;%s;%s\n",
                csv_size(sz, sizeof(sz), LAT_SIZES[i]),
                (unsigned long long)LAT_SIZES[i],
                lvl_name[cache_level_of(LAT_SIZES[i], c)],
                csv_num(n1, sizeof(n1), lats[i], 2));
    }
}

/* Writes both files. Return value: 1 = both written, 0 = at least one
 * wasn't (the paths in out_* are then only partially filled in). */
static int csv_write_logs(const BWRow *rows, const double *lats,
                           const SumRow *sum, const CacheInfo *cache,
                           const CacheInfo *lat_cache,
                           const Topology *topo,
                           int threads, int threads_manual, TestSet set,
                           size_t max_mb, int run_seq, int run_rnd, int run_lat,
                           int run_sweep,
                           char *out_sum, size_t out_sum_n,
                           char *out_full, size_t out_full_n) {
    char stamp[32], human[64];
    log_stamps(stamp, sizeof(stamp), human, sizeof(human));
    out_sum[0] = out_full[0] = '\0';
    int ok = 1;

    if (ensure_dir(LOG_DIR_SUMMARY)) {
        log_path(out_sum, out_sum_n, LOG_DIR_SUMMARY, stamp);
        FILE *f = fopen(out_sum, "w");
        if (f) {
            csv_write_meta(f, cache, topo, threads, threads_manual, set, max_mb, human, 1);
            csv_write_summary(f, sum);
            fclose(f);
        } else { out_sum[0] = '\0'; ok = 0; }
    } else ok = 0;

    if (ensure_dir(LOG_DIR_COMPLETE)) {
        log_path(out_full, out_full_n, LOG_DIR_COMPLETE, stamp);
        FILE *f = fopen(out_full, "w");
        if (f) {
            csv_write_meta(f, cache, topo, threads, threads_manual, set, max_mb, human, 1);
            /* Blocks with no corresponding measurement are omitted
             * entirely - a header line with no data rows beneath it
             * would only be misleading in a spreadsheet. Summary Test
             * deliberately leaves run_seq/run_rnd/run_lat set (the
             * summary needs all three), but skips the sweep table and
             * latency curve themselves - run_sweep additionally
             * catches exactly this case. */
            if ((run_seq || run_rnd) && run_sweep) {
                csv_write_bandwidth(f, rows, cache);
                fprintf(f, "\n");
            }
            if (run_lat && run_sweep) {
                csv_write_latency(f, lats, lat_cache);
                fprintf(f, "\n");
            }
            csv_write_summary(f, sum);
            fclose(f);
        } else { out_full[0] = '\0'; ok = 0; }
    } else ok = 0;

    return ok;
}

/* Summary x5: ONE file for all runs instead of five. The summaries form
 * a single table with the run number as the rightmost column, so it can
 * be filtered and pivoted in a spreadsheet as is, closed by the mean
 * over all runs (Run = "Mean"); the spread of each
 * run gets a block of its own above it. Only summary_logs - without
 * sweep table and latency curve a complete log would hold the same.
 * Return value: 1 = written. */
static int csv_write_sum5_log(const SumRow (*sums)[SUM_ROWS], int n_runs,
                              const RunSpread *sp, const CacheInfo *cache,
                              const Topology *topo, int threads, int threads_manual,
                              TestSet set, size_t max_mb, char *out, size_t out_n) {
    char stamp[32], human[64], stamp_x5[40], where[80];
    log_stamps(stamp, sizeof(stamp), human, sizeof(human));
    snprintf(stamp_x5, sizeof(stamp_x5), "%s_x5", stamp);
    out[0] = '\0';
    if (!ensure_dir(LOG_DIR_SUMMARY)) return 0;
    log_path(out, out_n, LOG_DIR_SUMMARY, stamp_x5);
    FILE *f = fopen(out, "w");
    if (!f) { out[0] = '\0'; return 0; }
    csv_write_meta(f, cache, topo, threads, threads_manual, set, max_mb, human, 0);
    fprintf(f, "Spread per run (IQR, aggregate)\n");
    fprintf(f, "Run;Typical spread;Worst spread;Worst at\n");
    for (int r = 0; r < n_runs; r++)
        fprintf(f, "%d;%d %%;%d %%;%s\n", r + 1, sp[r].typ < 0 ? 0 : sp[r].typ,
                sp[r].max_pct, csv_text(where, sizeof(where), sp[r].where));
    fprintf(f, "\n");
    csv_write_summary_head(f, 1);
    for (int r = 0; r < n_runs; r++)
        csv_write_summary_rows(f, sums[r], r + 1);
    SumRow mean[SUM_ROWS];
    sum_aggregate(sums, n_runs, mean, 0);
    csv_write_summary_rows(f, mean, RUN_MEAN);
    csv_write_summary_notes(f);
    fclose(f);
    return 1;
}

#ifdef _WIN32
/* Windows consoles only support ANSI escape codes after an explicit
 * opt-in (Windows 10+) - without it, the color codes show up as raw
 * text. Additionally, the output codepage does NOT default to UTF-8
 * (usually 850/1252) -> the program's UTF-8-encoded box/bar characters
 * (─═█░ etc.) would otherwise be misrendered as mojibake. CP_UTF8 fixes
 * that. Same pattern already used in RAMpage
 * (ram_enable_ansi_console). */
static void enable_ansi_console(void) {
    SetConsoleOutputCP(CP_UTF8);
    HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    if (h == INVALID_HANDLE_VALUE) return;
    DWORD mode = 0;
    if (!GetConsoleMode(h, &mode)) return;
    SetConsoleMode(h, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
}

/* Lowers the risk of the Windows scheduler preferring a background
 * process during a measurement window. ABOVE_NORMAL instead of
 * HIGH/REALTIME: runs without admin rights and without a UAC prompt,
 * only affects our own process, and ends automatically with it - no
 * registry entry, no manual reset needed.
 *
 * Deliberately NOT an Image File Execution Options entry (an earlier idea,
 * rejected): IFEO keys are tied to the program name, not the path -
 * with a versioned file (RAMmler_<version>.exe), every version bump
 * would orphan the entry.
 * The in-process call doesn't have this problem.
 *
 * A failure is ignored: normal priority is a perfectly usable
 * fallback, no error message needed. */
static void raise_process_priority(void) {
    SetPriorityClass(GetCurrentProcess(), ABOVE_NORMAL_PRIORITY_CLASS);
}
#endif

#ifdef _WIN32
/* Without this, the console window closes immediately after the
 * program ends when started by double-click - the user never sees the
 * result. Called at every exit path in main() (early abort, EOF in the
 * menu, end of a -y run); an interactive run returns to the menu
 * instead (wait_return_to_menu()). Not needed under Linux, since it's
 * usually started from an already-open terminal there. */
static void win_pause_exit(void) {
    printf(GRAY "\n  Press Enter to exit..." RESET);
    fflush(stdout);
    getchar();
}
#endif

/* Interactive menu (replaces the old "Start test? [y/N]" prompt) -
 * fully redraws on every input, allows switching the test set via
 * [1]-[N_SETS], Thread Count via [N_SETS+1], Score List via
 * [N_SETS+2], Kernel Width via [N_SETS+3], starts via [0]. Entered
 * again after every run, with the last set and thread count kept.
 * Return value: 1 = start test, 0 = EOF.
 * EOF handling isn't a nice-to-have: without it, fgets() would return
 * 0 bytes indefinitely with closed/redirected stdin (e.g.
 * `./RAMmler < /dev/null`, pipes, CI runs without a TTY) - the loop
 * would spin forever and max out a CPU instead of exiting cleanly. */
/* Thread count - used to only be reachable via -t.
 * Since v6.0 it also determines which cache level each row of the
 * sweep table hits (chunk = size/threads) and how broadly the L1/L2
 * summary aggregates - making it a central knob that should be
 * reachable without knowing the command line. Return value: the new
 * thread count, or the old one on invalid or empty input. */
static int prompt_thread_count(int current, int hw_threads) {
    char line[64];
    printf("\n");
    sep(0, 80);
    printf(BOLD WHITE "  Thread Count\n" RESET);
    sep(0, 80);
    printf(GRAY "  Detected: " RESET CYAN "%d" RESET GRAY
           "   Current: " RESET CYAN "%d\n" RESET, hw_threads, current);
    printf(GRAY "  Enter 1..%d, or leave empty to keep %d.\n" RESET,
           MAX_THREADS, current);
    printf(GRAY "  A value of 1 disables multi-threading (single-core"
           " comparison).\n\n" RESET);
    printf(BOLD YELLOW "  Threads: " RESET);
    fflush(stdout);
    if (!fgets(line, sizeof(line), stdin)) return current;
    char *end;
    long v = strtol(line, &end, 10);
    if (end == line || v < 1 || v > MAX_THREADS) return current;
    return (int)v;
}

static int show_score_list(void);     /* with the score code below */
static void print_score_list(void);

static int menu_loop(size_t max_mb, const CacheInfo *cache, const Topology *topo,
                     int *threads,
                      int *threads_manual, int hw_threads, TestSet *set) {
    char line[64];
    for (;;) {
        clear_screen();
        print_header();
        print_sysinfo(max_mb, cache, *threads, *threads_manual, topo, 1);
        print_testsettings(*set);
        print_menu(*set);

        if (!fgets(line, sizeof(line), stdin)) return 0;  /* EOF */

        /* A plain switch(line[0]) only covers single-digit selection -
         * N_SETS grew to 9 in 0.7.8, pushing Thread Count to [10], which
         * a single character can no longer represent. strtol() over the
         * whole line handles both single- and multi-digit input alike;
         * blank/non-numeric input (end == line) falls through to the
         * same "redraw, ignore" behavior the old default case had. */
        char *end;
        long sel = strtol(line, &end, 10);
        if (end == line) {
            /* blank or non-numeric - ignored, menu redraws */
        } else if (sel >= 1 && sel <= N_SETS) {
            *set = (TestSet)(sel - 1);
        } else if (sel == N_SETS + 1) {
            int nt = prompt_thread_count(*threads, hw_threads);
            /* Only mark as "manual" if the value actually differs
             * from detection - otherwise the system block would
             * claim a manual choice where the user just
             * confirmed. */
            *threads = nt;
            *threads_manual = (nt != hw_threads);
        } else if (sel == N_SETS + 2) {
            clear_screen();
            print_header();
            if (!show_score_list()) return 0;       /* EOF */
        } else if (sel == N_SETS + 3 && g_seq_avx512_avail) {
            /* Toggles directly, the redraw shows the new width in the
             * menu entry and in the Build line of the system block. */
            seq_kernels_use(g_seq_avx512 <= 0);
        } else if (sel == 0) {
            return 1;
        }
        /* else: out-of-range digit - ignored, menu redraws */
    }
}

/* After a run the results stay on screen until the user confirms -
 * the menu redraw that follows clears screen AND scrollback
 * (clear_screen()), so this prompt is the last moment to read or
 * screenshot them; the CSV files keep them either way. Reads up to the
 * end of the line, so overlong input doesn't spill into the menu as a
 * selection. offer_list (after a Benchmark): S + Enter appends the
 * list of known systems below the result and asks again - the result
 * itself stays free of it for a screenshot. Return value: 1 = back to
 * the menu, 0 = EOF. */
static int wait_return_to_menu(int offer_list) {
    char line[64];
    for (;;) {
        printf(BOLD YELLOW "\n  Press Enter to return to the menu" RESET GRAY "%s" RESET,
               offer_list ? "  (S + Enter: score list, Ctrl+C exits)" : "  (Ctrl+C exits)");
        fflush(stdout);
        if (!fgets(line, sizeof(line), stdin)) return 0;
        const char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        int show = offer_list && (*p == 's' || *p == 'S');
        while (!strchr(line, '\n'))
            if (!fgets(line, sizeof(line), stdin)) return 0;
        if (!show) return 1;
        offer_list = 0;                         /* shown once is enough */
        printf("\n");
        sep(0, 80);
        print_score_list();
    }
}

/* ─── Summary block ───────────────────────────────────────────────────
 *
 * Laid out for 80 columns: the units sit in the title, the per-row
 * figures carry none, and everything that used to follow as long
 * parenthesized lines (which the console broke mid-word) is a list of
 * word-wrapped notes below the table. */

/* Column widths of the summary table. 2 + 8 + 8 + 3x8 + 2 + 3x8 + 2 + 9
 * = 79 columns with every group present. */
#define SUM_W_NAME 8
#define SUM_W_SIZE 8
#define SUM_W_VAL  8
#define SUM_W_GAP  2
#define SUM_W_LAT  9
#define NOTE_WIDTH 78

static void hrule(int w) {
    printf(GRAY);
    for (int i = 0; i < w; i++) fputs("\xe2\x94\x80", stdout);
    printf(RESET);
}

/* "──── Sequential ────" over the w columns of one column group. */
static void print_group_rule(const char *label, int w) {
    int n = (int)strlen(label) + 2;
    int left = (w - n) / 2;
    hrule(left);
    printf(WHITE " %s " RESET, label);
    hrule(w - n - left);
}

/* One note below the summary: mark in front, word-wrapped at NOTE_WIDTH
 * with a hanging indent. text must be plain ASCII (bytes = columns);
 * '~' is a space the line must not break at ("L1~36~KiB"). */
static void print_note(const char *color, const char *mark, const char *text) {
    const int indent = 4;
    int col = indent;
    printf("%s  %s ", color, mark);
    for (const char *p = text; *p; ) {
        while (*p == ' ') p++;
        if (!*p) break;
        const char *e = p;
        while (*e && *e != ' ') e++;
        int n = (int)(e - p);
        if (col > indent && col + 1 + n > NOTE_WIDTH) {
            printf("\n%*s", indent, "");
            col = indent;
        }
        if (col > indent) { putchar(' '); col++; }
        for (const char *q = p; q < e; q++) putchar(*q == '~' ? ' ' : *q);
        col += n;
        p = e;
    }
    printf(RESET "\n");
}

/* The figures take the level color of their row, as in the sweep tables. */
static void print_sum_cell(const char *color, double v, int w) {
    if (v >= 0) printf("%s%*.1f" RESET, color, w, v);
    else        printf(GRAY "%*s" RESET, w, "-");
}

/* Appends to a note under construction; n tracks the length. */
static void note_add(char *buf, size_t size, size_t *n, const char *fmt, ...) {
    if (*n >= size) return;
    va_list ap;
    va_start(ap, fmt);
    int k = vsnprintf(buf + *n, size - *n, fmt, ap);
    va_end(ap);
    if (k > 0) *n += (size_t)k;
}

/* Prints the summary of n_runs runs (1, SUM_REPEAT_COUNT for Summary
 * x5, BENCH_REPEAT_COUNT for the Benchmark) one below the other under
 * a single header, followed by the notes. The system block comes again
 * first, so a screenshot of just this lower part (without having to
 * scroll back up to the program start) still shows full hardware
 * context. */
static void print_summary(const SumRow (*sums)[SUM_ROWS], int n_runs,
                          const RunSpread *spreads, const CacheInfo *cache,
                          const Topology *topo, int threads, int threads_manual,
                          size_t max_mb, int run_seq, int run_rnd, int run_lat,
                          size_t dram_target, int median) {
    sep(1, 80);
    print_sysinfo(max_mb, cache, threads, threads_manual, topo, 0);

    /* have_bw/have_lat stay separate because in Latency-Only mode
     * there are no bandwidth values, but the level should still
     * appear - and vice versa. All runs measure the same levels, so
     * the notes go by the first one. */
    /* With several runs the mean (Summary x5) or median (Benchmark)
     * over all of them follows as one more block, printed and flagged
     * like a run. Summary x5 shows its runs above it (seeing how much a
     * single run varies is its purpose), the Benchmark only the median
     * its score is computed from - its single runs are in the CSV. */
    SumRow all[SUM_REPEAT_COUNT + 1][SUM_ROWS];
    for (int r = 0; r < n_runs; r++)
        for (int l = 0; l < SUM_ROWS; l++) all[r][l] = sums[r][l];
    int n_show = n_runs;
    if (n_runs > 1) sum_aggregate(sums, n_runs, all[n_show++], median);
    sums = (const SumRow (*)[SUM_ROWS])all;

    int have_bw[SUM_REPEAT_COUNT + 1][SUM_ROWS], have_lat[SUM_REPEAT_COUNT + 1][SUM_ROWS];
    int have[SUM_REPEAT_COUNT + 1][SUM_ROWS];
    for (int r = 0; r < n_show; r++)
        for (int l = 0; l < SUM_ROWS; l++) {
            const SumRow *s = &sums[r][l];
            have_bw[r][l]  = s->valid && s->bw.valid && (run_seq || run_rnd);
            have_lat[r][l] = s->valid && (s->lat >= 0);
            /* The NT row measures only Sequential Write and Copy -
             * without sequential tests it has no content. */
            if (l == 4 && !run_seq) have_bw[r][l] = have_lat[r][l] = 0;
            have[r][l] = have_bw[r][l] || have_lat[r][l];
        }
    const SumRow *sum = sums[0];

    /* Size names the bandwidth buffer; a row that only carries a
     * latency value (Latency Test, or L3 without a valid plan) shows
     * the size its latency was measured at instead. */
    char used[SUM_ROWS][16];
    for (int l = 0; l < SUM_ROWS; l++) {
        char tmp[16] = "-";
        if (have_bw[0][l])       fmt_size_precise(tmp, sum[l].size);
        else if (have_lat[0][l]) fmt_size_precise(tmp, sum[l].lat_size);
        const char *p = tmp;
        while (*p == ' ') p++;
        snprintf(used[l], sizeof(used[l]), "%s", p);
    }

    /* Header AND data rows use the same run_seq/run_rnd/run_lat
     * condition for column selection, otherwise the columns would
     * shift against each other. Unmeasured column groups are omitted
     * entirely instead of being padded with "n/a". */
    int tw = 2 + SUM_W_NAME + SUM_W_SIZE;
    if (run_seq) tw += 3 * SUM_W_VAL;
    if (run_rnd) tw += (run_seq ? SUM_W_GAP : 0) + 3 * SUM_W_VAL;
    if (run_lat) tw += SUM_W_GAP + SUM_W_LAT;

    const char *units = !(run_seq || run_rnd) ? "latency in ns"
                      : run_lat ? "bandwidth in GB/s, latency in ns"
                      : "bandwidth in GB/s";
    int pad = tw - 9 - (int)strlen(units);
    if (pad < 2) pad = 2;
    printf(BOLD WHITE "  Summary" RESET "%*s" GRAY "%s\n" RESET, pad, "", units);
    sep(0, 80);
    if (run_seq || run_rnd) {
        printf("%*s", 2 + SUM_W_NAME + SUM_W_SIZE, "");
        if (run_seq) {
            printf("  ");
            print_group_rule("Sequential", 3 * SUM_W_VAL - 2);
        }
        if (run_rnd) {
            printf("%*s", (run_seq ? SUM_W_GAP : 0) + 2, "");
            print_group_rule("Random", 3 * SUM_W_VAL - 2);
        }
        printf("\n");
    }
    printf(BOLD WHITE "  %-*s%*s", SUM_W_NAME, "Level", SUM_W_SIZE, "Size");
    if (run_seq)
        printf("%*s%*s%*s", SUM_W_VAL, "Read", SUM_W_VAL, "Write", SUM_W_VAL, "Copy");
    if (run_rnd)
        printf("%*s%*s%*s%*s", run_seq ? SUM_W_GAP : 0, "",
               SUM_W_VAL, "Read", SUM_W_VAL, "Write", SUM_W_VAL, "Copy");
    if (run_lat)
        printf("%*s%*s", SUM_W_GAP, "", SUM_W_LAT, "Latency");
    printf(RESET "\n");
    sep(0, 80);

    int first_show = (median && n_runs > 1) ? n_runs : 0;
    for (int r = first_show; r < n_show; r++) {
        if (n_runs > 1) {
            char head[32];
            if (r < n_runs) snprintf(head, sizeof(head), "Run %d", r + 1);
            else            snprintf(head, sizeof(head), "%s of %d runs",
                                     median ? "Median" : "Mean", n_runs);
            if (r > first_show) printf("\n");
            printf(r < n_runs ? GRAY : BOLD WHITE);
            printf("  %s " RESET, head);
            hrule(tw - 3 - (int)strlen(head));
            printf("\n");
        }
        for (int l = 0; l < SUM_ROWS; l++) {
            if (!have[r][l]) continue;
            const SumRow *s = &sums[r][l];
            const BWRow *b = have_bw[r][l] ? &s->bw : NULL;
            printf("  %s%-*s" RESET GRAY "%*s" RESET,
                   sum_color[l], SUM_W_NAME, sum_name[l], SUM_W_SIZE, used[l]);
            /* Individual fields instead of the whole group: the NT row
             * has Write and Copy, but no Read. */
            if (run_seq) {
                print_sum_cell(sum_color[l], b ? b->seq_read  : -1.0, SUM_W_VAL);
                print_sum_cell(sum_color[l], b ? b->seq_write : -1.0, SUM_W_VAL);
                print_sum_cell(sum_color[l], b ? b->seq_copy  : -1.0, SUM_W_VAL);
            }
            if (run_rnd) {
                if (run_seq) printf("%*s", SUM_W_GAP, "");
                print_sum_cell(sum_color[l], b ? b->rnd_read  : -1.0, SUM_W_VAL);
                print_sum_cell(sum_color[l], b ? b->rnd_write : -1.0, SUM_W_VAL);
                print_sum_cell(sum_color[l], b ? b->rnd_copy  : -1.0, SUM_W_VAL);
            }
            if (run_lat) {
                printf("%*s", SUM_W_GAP, "");
                print_sum_cell(sum_color[l], s->lat, SUM_W_LAT);
            }
            printf("\n");
        }
    }
    sep(0, 80);

    char note[400];
    size_t n;
    if (run_seq || run_rnd) {
        n = 0;
        note_add(note, sizeof(note), &n, "Bandwidth: copy = read+write;");
        /* DRAM Test doesn't measure L1/L2 at all - "summed over 0
         * cores" would be misleading, so that part is omitted. */
        if (have_bw[0][0] || have_bw[0][1]) {
            int priv_t = sum[0].threads > 0 ? sum[0].threads : sum[1].threads;
            note_add(note, sizeof(note), &n, " L1/L2 summed over %d~core%s;",
                     priv_t, priv_t == 1 ? "" : "s");
        }
        if (have_bw[0][0] || have_bw[0][1] || have_bw[0][2]) {
            note_add(note, sizeof(note), &n, " caches filled to~%d%%",
                     100 * LEVEL_FILL_NUM / LEVEL_FILL_DEN);
            /* The L3 rule only where the L3 row was measured; the
             * README explains both. */
            int l3_clause = 0;
            if (have_bw[0][2] && g_l3_fill == 0) {
                note_add(note, sizeof(note), &n,
                         ", L3 to~%d%% where a way exceeds 2~MiB",
                         100 * L3_COLOR_FILL_NUM / L3_COLOR_FILL_DEN);
                l3_clause = 1;
            } else if (have_bw[0][2] && g_l3_fill != 100 * LEVEL_FILL_NUM / LEVEL_FILL_DEN) {
                note_add(note, sizeof(note), &n, ", L3 to~%d%%", g_l3_fill);
                l3_clause = 1;
            }
            if (have_bw[0][2] && g_l3_places > 1)
                note_add(note, sizeof(note), &n,
                         l3_clause ? " (mean of~%d~placements)"
                                   : ", L3 mean of~%d~placements", g_l3_places);
            note_add(note, sizeof(note), &n, ";");
        }
        /* The multiple is only named where it was actually reached - a
         * small size limit caps the point below it. */
        if (have_bw[0][3]) {
            if (dram_target == cache->l3_total * DRAM_BW_X_L3)
                note_add(note, sizeof(note), &n, " DRAM~=~%dx~total~L3", DRAM_BW_X_L3);
            else
                note_add(note, sizeof(note), &n,
                         " DRAM below %dx~total~L3 (size limit)", DRAM_BW_X_L3);
        }
        if (n > 0 && note[n - 1] == ';') note[--n] = '\0';
        print_note(GRAY, "\xc2\xb7", note);
        n = 0;
        if (run_rnd)
            note_add(note, sizeof(note), &n, "Random: pointer chase, 64~B per access");
        if (have[0][4])
            note_add(note, sizeof(note), &n, "%sDRAM NT: non-temporal stores",
                     n > 0 ? "; " : "");
        if (n > 0) print_note(GRAY, "\xc2\xb7", note);
    }
    /* Latency has sizes, a core and a page mode of its own; without
     * this note none of the three would be visible, and all three move
     * the figures (see lat_block_init()). */
    {
        int any_lat = 0;
        for (int l = 0; l < SUM_ROWS; l++) if (have_lat[0][l]) any_lat = 1;
        if (run_lat && any_lat) {
            n = 0;
            if (g_lat.cpu >= 0)
                note_add(note, sizeof(note), &n, "Latency on CPU~%d", g_lat.cpu);
            else
                note_add(note, sizeof(note), &n, "Latency not pinned");
            /* Only sizes the Size column doesn't already show: a row
             * without bandwidth shows its latency size there, and L1/
             * L2/L3 usually share the bandwidth size. */
            for (int l = 0; l < 4; l++) {
                if (!have_lat[0][l] || !have_bw[0][l] || sum[l].lat_size == sum[l].size)
                    continue;
                char lz[16]; fmt_size_precise(lz, sum[l].lat_size);
                const char *lzp = lz; while (*lzp == ' ') lzp++;
                note_add(note, sizeof(note), &n, ", %s at~", sum_name[l]);
                for (; *lzp; lzp++)
                    note_add(note, sizeof(note), &n, "%c", *lzp == ' ' ? '~' : *lzp);
            }
            note_add(note, sizeof(note), &n, ", %s",
                     g_lat.mode == PAGE_LARGE || g_lat.mode == PAGE_SMALL
                         ? lat_pages_str() : "page mode unknown");
            print_note(GRAY, "\xc2\xb7", note);
            if (g_lat.mode != PAGE_LARGE)
                print_note(YELLOW, "!", "Latency buffer is not on large pages - "
                           "the latency figures include TLB misses and are only "
                           "comparable to runs with the same page mode");
        }
    }
    /* Page colours of the L3 (col_begin()), where the L3 row ran: that
     * they were evened out, or the warning that the L3 figures depend
     * on where the pages happened to lie. */
    {
        int any_l3 = 0;
        for (int r = 0; r < n_runs; r++) if (have_bw[r][2] || have_lat[r][2]) any_l3 = 1;
        if (any_l3 && g_col_rep.state > 0) {
            n = 0;
            note_add(note, sizeof(note), &n,
                     "L3 has %d~page~colours: L3 points use pages spread evenly over "
                     "them (%d~pages sorted in %.1f~s)",
                     g_col_rep.k, g_col_rep.pages, g_col_rep.sec);
            print_note(GRAY, "\xc2\xb7", note);
        } else if (any_l3 && g_col_rep.state < 0) {
            n = 0;
            note_add(note, sizeof(note), &n,
                     "L3 has %d~page~colours, but the pages could not be sorted by "
                     "them - the L3 figures depend on where the pages lie and can "
                     "come out too low", g_col_rep.k);
            print_note(YELLOW, "!", note);
        }
    }
    /* Spread of the measurement windows, summarized across all points
     * (interquartile range of the thread aggregate, see
     * bench_note_spread). The median sits at 1 to 2% on a quiet
     * machine; from SPREAD_WARN_PCT on, something changed over time
     * during the measurement - varying external load, clock changes,
     * thermal throttling. The worst point is included as its location,
     * since the warning isn't traceable without it. */
    if (run_seq || run_rnd)
        for (int r = 0; r < n_runs; r++) {
            const RunSpread *sp = &spreads[r];
            if (sp->typ < SPREAD_WARN_PCT) continue;
            n = 0;
            if (n_runs > 1) note_add(note, sizeof(note), &n, "Run %d: ", r + 1);
            note_add(note, sizeof(note), &n,
                     "typical window spread %d%% (IQR over %d points), worst "
                     "%d%% at %s - something varied during the run, re-run "
                     "before using these figures", sp->typ, sp->n, sp->max_pct,
                     sp->where[0] ? sp->where : "an unnamed point");
            print_note(YELLOW, "!", note);
        }
}

/* ─── Benchmark score ─────────────────────────────────────────────────
 *
 * One number for comparing systems, from the median summary of the
 * Benchmark runs plus its loaded latency points. Weighted geometric
 * mean of every component against a reference value, the way SPEC and
 * Geekbench combine their sub-tests:
 *
 *   score = SCORE_REF_POINTS * prod (value_i / ref_i) ^ (w_i / sum w)
 *
 * with ref_i / value_i for latencies (lower is better). Units never
 * mix, a 1000 GB/s L1 figure does not drown a 70 ns DRAM latency, and
 * +10% in one component moves the score by the same factor on every
 * machine. The reference values only set the absolute level: the
 * ratio of two scores depends on the measured values and the weights
 * alone, so the references never have to change.
 *
 * Weights in percent of the total: 75 DRAM, 25 caches - the score is
 * meant to move with memory tuning, the caches keep the CPU in it.
 *   DRAM   sequential read 7.5, write 5, copy 7.5, R/W mix 5 (75/25,
 *          50/50 and 25/75 one third each);
 *          random read, write, copy 5 each; latency 20; loaded latency
 *          2.5 per level and load kind (write and read load, each at
 *          25/50/75% of its unthrottled bandwidth)
 *   caches L1, L2, L3 one third each, half bandwidth (all sequential
 *          and random columns of the row, equal shares), half latency
 * Sequential read and write carry less than copy: on a single-CCD Ryzen
 * both stop at the fabric link (read 32 B, write 16 B per FCLK cycle)
 * and move with FCLK rather than with the memory; the R/W mix makes the
 * bus switch between reads and writes, where the turnaround timings
 * show. Three ratios instead of one, since how often the bus turns
 * around follows the write share: the controller collects writes and
 * drains them in bursts, so the per-line pattern alone does not set
 * it. The ratios name the program's accesses; with the read-for-
 * ownership of every written line the bus carries about 80/20, 67/33
 * and 57/43 (read/write).
 * DRAM NT stays out (it would count the write path twice). So does the
 * latency at 100% load: it is still measured and shown (the paced
 * levels need its bandwidth), but unthrottled the queue in front of
 * the memory fills up to however many background cores there are, and
 * the latency follows the core count rather than the memory - from
 * about 1.5x the reference on a 16-core Zen 5 to 8x on a 16-core Zen 4
 * with the same RAM speed, while 25/50/75% stay close on both.
 *
 * SCORE_VERSION goes up with every change to components, weights,
 * references or the kernels behind them: scores are only comparable
 * within one score version. SCORE_REF_POINTS is a plain scale factor
 * and not part of that: every log names its own, last_run_read()
 * converts. 1000 points make one point 0.1%, about the smallest spread
 * between runs - more digits would only show noise. */
#define SCORE_VERSION    1
#define SCORE_REF_POINTS 1000.0

typedef enum {
    SC_SEQ_R, SC_SEQ_W, SC_SEQ_C, SC_RND_R, SC_RND_W, SC_RND_C,
    SC_LAT,     /* idle latency of the row, lower is better */
    SC_LOAD,    /* loaded latency point (level = point index), lower is better */
    SC_RWMIX    /* DRAM R/W mix bandwidth (level = bench_rwmix index) */
} ScoreKind;

typedef struct {
    const char *name;
    int         group;   /* 0 = DRAM, 1 = caches */
    int         level;   /* summary row, or loaded latency point for SC_LOAD */
    ScoreKind   kind;
    double      weight;  /* percent of the total score */
    double      ref;     /* reference value, GB/s or ns */
} ScoreComp;

/* Reference values: medians of three Benchmark runs on the reference
 * system (9800X3D, 2x16 GiB DDR5-6000 30-38-38, FCLK 2000, Gear Down Mode
 * on, Curve Optimizer off, no tuning, CachyOS), so a default system
 * lands near 1000 points. The L3 rows are derived instead of measured:
 * medians of ten process starts with the L3 rule of l3_target() and
 * run_l3_places() on the same machine with PBO +200 MHz, divided by
 * 1.0357, the core clock ratio its L1/L2 latency showed against the
 * reference (L3 hits run at core clock; at the 50% fill RAM and FCLK
 * barely enter). Expected error about two points of score, within the
 * spread between boots. */
static const ScoreComp score_comp[] = {
    { "DRAM Seq Read",        0, 3, SC_SEQ_R,  7.5,   59.050 },
    { "DRAM Seq Write",       0, 3, SC_SEQ_W,  5.0,   26.980 },
    { "DRAM Seq Copy",        0, 3, SC_SEQ_C,  7.5,   41.986 },
    { "DRAM R/W Mix 75/25",   0, 0, SC_RWMIX,  5.0 / 3, 50.926 },
    { "DRAM R/W Mix 50/50",   0, 1, SC_RWMIX,  5.0 / 3, 42.608 },
    { "DRAM R/W Mix 25/75",   0, 2, SC_RWMIX,  5.0 / 3, 34.798 },
    { "DRAM Rnd Read",        0, 3, SC_RND_R,  5.0,   56.997 },
    { "DRAM Rnd Write",       0, 3, SC_RND_W,  5.0,   26.751 },
    { "DRAM Rnd Copy",        0, 3, SC_RND_C,  5.0,   39.022 },
    { "DRAM Latency",         0, 3, SC_LAT,   20.0,   70.358 },
    { "DRAM Latency 25% write load",  0, 0, SC_LOAD, 2.5,  89.417 },
    { "DRAM Latency 50% write load",  0, 1, SC_LOAD, 2.5, 112.039 },
    { "DRAM Latency 75% write load",  0, 2, SC_LOAD, 2.5, 122.894 },
    { "DRAM Latency 25% read load",   0, 4, SC_LOAD, 2.5,  88.385 },
    { "DRAM Latency 50% read load",   0, 5, SC_LOAD, 2.5,  96.988 },
    { "DRAM Latency 75% read load",   0, 6, SC_LOAD, 2.5, 115.596 },
    { "L1 Seq Read",          1, 0, SC_SEQ_R, 25.0 / 18, 4888.290 },
    { "L1 Seq Write",         1, 0, SC_SEQ_W, 25.0 / 18, 2297.600 },
    { "L1 Seq Copy",          1, 0, SC_SEQ_C, 25.0 / 18, 3497.658 },
    { "L1 Latency",           1, 0, SC_LAT,   25.0 / 6,    0.980 },
    { "L2 Seq Read",          1, 1, SC_SEQ_R, 25.0 / 36, 2451.228 },
    { "L2 Seq Write",         1, 1, SC_SEQ_W, 25.0 / 36, 2337.485 },
    { "L2 Seq Copy",          1, 1, SC_SEQ_C, 25.0 / 36, 2581.022 },
    { "L2 Rnd Read",          1, 1, SC_RND_R, 25.0 / 36, 2466.893 },
    { "L2 Rnd Write",         1, 1, SC_RND_W, 25.0 / 36, 2288.619 },
    { "L2 Rnd Copy",          1, 1, SC_RND_C, 25.0 / 36, 2411.965 },
    { "L2 Latency",           1, 1, SC_LAT,   25.0 / 6,    2.784 },
    { "L3 Seq Read",          1, 2, SC_SEQ_R, 25.0 / 36,  752.129 },
    { "L3 Seq Write",         1, 2, SC_SEQ_W, 25.0 / 36,  879.058 },
    { "L3 Seq Copy",          1, 2, SC_SEQ_C, 25.0 / 36,  761.427 },
    { "L3 Rnd Read",          1, 2, SC_RND_R, 25.0 / 36,  711.335 },
    { "L3 Rnd Write",         1, 2, SC_RND_W, 25.0 / 36,  689.611 },
    { "L3 Rnd Copy",          1, 2, SC_RND_C, 25.0 / 36,  669.364 },
    { "L3 Latency",           1, 2, SC_LAT,   25.0 / 6,   10.709 },
};
#define N_SCORE_COMP ((int)(sizeof(score_comp) / sizeof(score_comp[0])))
static const char *score_group_name[2] = { "DRAM", "Cache" };

/* Known systems for the comparison list below the score, so a user sees
 * at once where the own system stands. Only official Benchmark runs:
 * default setup (RAM profile on, everything else at factory settings)
 * unless the note says "hard tuned" or "slightly tuned". The score is the median of three
 * Benchmark starts, recomputed from the components of their logs; the
 * DRAM and cache score come from the same start, so the three stay
 * consistent (total = DRAM^0.75 x cache^0.25). CPU as model number
 * only, the row has to fit 80 columns next to the three scores.
 * The points are on the SCORE_REF_POINTS scale.
 * An entry counts only for the score version it was measured with:
 * after raising SCORE_VERSION the old entries drop out of the list
 * until they are recomputed or measured again. */
typedef struct {
    int         version;   /* SCORE_VERSION the score belongs to */
    double      score;
    double      dram;      /* DRAM score */
    double      cache;     /* cache score */
    const char *cpu;
    const char *memory;
    const char *os;
    const char *note;      /* "EXPO, reference", "EXPO", "hard tuned",
                              "slightly tuned" */
} ScoreSystem;

static const ScoreSystem score_systems[] = {
    { 1, 1390.0, 1366.0, 1463.0, "9950X3D", "2x24 GiB DDR5-6600 CL30", "Windows", "hard tuned" },
    { 1, 1380.0, 1349.0, 1476.0, "9950X3D", "2x24 GiB DDR5-6600 CL30", "Linux", "hard tuned" },
    { 1, 1232.0, 1233.0, 1230.0, "7950X",   "4x16 GiB DDR5-6000 CL34", "Linux", "slightly tuned" },
    { 1, 1221.0, 1216.0, 1237.0, "7950X",   "4x16 GiB DDR5-6000 CL34", "Windows", "slightly tuned" },
    { 1, 1177.0, 1380.0,  729.0, "8700F",   "2x16 GiB DDR5-9000 CL40", "Windows", "hard tuned" },
    { 1, 1151.0, 1193.0, 1032.0, "9800X3D", "2x16 GiB DDR5-6000 CL28", "Linux", "hard tuned" },
    { 1, 1105.0, 1067.0, 1226.0, "7950X",   "4x16 GiB DDR5-6000 CL34", "Linux", "EXPO" },
    { 1, 1088.0, 1043.0, 1235.0, "7950X",   "4x16 GiB DDR5-6000 CL34", "Windows", "EXPO" },
    { 1, 1000.0, 1000.0, 1000.0, "9800X3D", "2x16 GiB DDR5-6000 CL30", "Linux", "EXPO, reference" },
    { 1,  998.0,  883.0, 1438.0, "9950X3D", "2x24 GiB DDR5-6000 CL30", "Windows", "EXPO" },
    { 1,  989.0,  870.0, 1454.0, "9950X3D", "2x24 GiB DDR5-6000 CL30", "Linux", "EXPO" },
    { 1,  978.0, 1059.0,  771.0, "8700F",   "2x16 GiB DDR5-6000 CL30", "Windows", "EXPO" },
};
#define N_SCORE_SYSTEMS ((int)(sizeof(score_systems) / sizeof(score_systems[0])))

typedef struct {
    double total;                        /* -1 = not computable */
    double group[2];                     /* DRAM, caches */
    double run_total[SUM_REPEAT_COUNT];  /* the same score per single run */
    int    n_runs;
    double value[N_SCORE_COMP];          /* median values used, -1 = missing */
    int    complete;                     /* every component measured */
    char   unofficial[256];              /* reasons, empty = official */
} BenchScore;

static int score_lower_better(ScoreKind k) { return k == SC_LAT || k == SC_LOAD; }

static const char *score_unit(ScoreKind k) { return score_lower_better(k) ? "ns" : "GB/s"; }

/* The R/W mix ratios of the Benchmark, in score_comp[] order (level). */
#define BENCH_RWMIX_N 3
static const char *bench_rwmix_label[BENCH_RWMIX_N] = { "75R/25W", "50R/50W", "25R/75W" };
static WriteFn bench_rwmix_fn[BENCH_RWMIX_N] = {
    rwmix_bench_75r25w, rwmix_bench_50r50w, rwmix_bench_25r75w
};

/* What the Benchmark measures besides the summary: the loaded latency
 * points (write load, then read load) and the DRAM R/W mix ratios. */
typedef struct {
    const LoadLatPoint *load;
    int                 n_load;
    double              rwmix_gbps[BENCH_RWMIX_N];   /* -1 = not measured */
} BenchExtra;

/* The measured value behind one component, -1.0 if it is missing. */
static double score_value(const ScoreComp *c, const SumRow *sum, const BenchExtra *ex) {
    if (c->kind == SC_LOAD)
        return (c->level < ex->n_load) ? ex->load[c->level].lat_ns : -1.0;
    if (c->kind == SC_RWMIX)
        return (c->level < BENCH_RWMIX_N) ? ex->rwmix_gbps[c->level] : -1.0;
    const SumRow *s = &sum[c->level];
    if (!s->valid) return -1.0;
    if (c->kind == SC_LAT) return s->lat;
    if (!s->bw.valid) return -1.0;
    switch (c->kind) {
    case SC_SEQ_R: return s->bw.seq_read;
    case SC_SEQ_W: return s->bw.seq_write;
    case SC_SEQ_C: return s->bw.seq_copy;
    case SC_RND_R: return s->bw.rnd_read;
    case SC_RND_W: return s->bw.rnd_write;
    case SC_RND_C: return s->bw.rnd_copy;
    default:       return -1.0;
    }
}

/* Weighted geometric mean over the components of one group (or all,
 * group < 0). A missing component is left out and the remaining
 * weights renormalized - the result is then flagged incomplete via
 * *complete, since it is no longer the same mix as on other machines. */
static double score_of(const SumRow *sum, const BenchExtra *ex,
                       int group, int *complete, double *values) {
    double acc = 0.0, wsum = 0.0;
    for (int i = 0; i < N_SCORE_COMP; i++) {
        const ScoreComp *c = &score_comp[i];
        if (group >= 0 && c->group != group) continue;
        double v = score_value(c, sum, ex);
        if (values) values[i] = v;
        if (!(v > 0)) { if (complete) *complete = 0; continue; }
        double ratio = score_lower_better(c->kind) ? c->ref / v : v / c->ref;
        acc  += c->weight * log(ratio);
        wsum += c->weight;
    }
    return (wsum > 0) ? SCORE_REF_POINTS * exp(acc / wsum) : -1.0;
}

/* The score of the median summary, its two groups, the same score per
 * single run (for the run-to-run spread), and whether it was measured
 * under the default conditions every published score shares: thread
 * count, pinning, kernel width, measurement time and size limit all
 * change the figures, so a run that changed one of them is shown as
 * unofficial instead of hiding the score. */
static void bench_score_compute(const SumRow (*sums)[SUM_ROWS], int n_runs,
                                const SumRow *med, const BenchExtra *ex,
                                int threads_manual, size_t max_size, BenchScore *bs) {
    memset(bs, 0, sizeof(*bs));
    bs->complete = 1;
    bs->total    = score_of(med, ex, -1, &bs->complete, bs->value);
    bs->group[0] = score_of(med, ex, 0, NULL, NULL);
    bs->group[1] = score_of(med, ex, 1, NULL, NULL);
    bs->n_runs   = n_runs;
    for (int r = 0; r < n_runs; r++)
        bs->run_total[r] = score_of(sums[r], ex, -1, NULL, NULL);

    size_t full = 0;
    for (int i = 0; i < N_SIZES; i++) if (TEST_SIZES[i] > full) full = TEST_SIZES[i];
    size_t n = 0;
    char *u = bs->unofficial;
    size_t un = sizeof(bs->unofficial);
    if (threads_manual)         note_add(u, un, &n, "%sthread count set by hand", n ? ", " : "");
    if (g_nopin)                note_add(u, un, &n, "%spinning off (--nopin)", n ? ", " : "");
    if (g_seq_avx512 < 0)       note_add(u, un, &n, "%sAVX-512 kernels off", n ? ", " : "");
    if (BENCH_SEC != BENCH_SEC_DEFAULT)
                                note_add(u, un, &n, "%sshortened time (-fast)", n ? ", " : "");
    if (max_size < full)        note_add(u, un, &n, "%ssize limit below the default", n ? ", " : "");
    /* 4 KiB pages under the latency chain or the bandwidth buffers add
     * page walks above TLB reach: latencies come out too high, the
     * score too low - not a property of the memory. Only a confirmed
     * fallback counts; PAGE_UNKNOWN (smaps_rollup unreadable) proves
     * nothing either way. */
    if (g_lat.mode == PAGE_SMALL || g_page_mode == PAGE_SMALL)
                                note_add(u, un, &n, "%sno large pages", n ? ", " : "");
    if (!bs->complete)          note_add(u, un, &n, "%snot every component measured", n ? ", " : "");
}

/* The previous Benchmarks of this machine, for the "Last runs" rows of
 * the comparison: the LAST_RUNS newest summary_logs/RAMmler_*_bench*.csv
 * with the same CPU and the current score version, newest first. Newest
 * by the Timestamp line, not by file time (copying a log changes that).
 * Looked up before the own log is written, so it never finds the current
 * run. Logs from another working directory are not seen - the logs live
 * relative to it. A log written with another number of reference points
 * is converted to SCORE_REF_POINTS, the scale changes no ratio. */
#define LAST_RUNS 3
typedef struct {
    double    total, group[2];   /* -1 = cell empty */
    int       official;
    char      when[20];          /* "DD.MM.YYYY HH:MM" */
    long long key;               /* timestamp as YYYYMMDDhhmmss */
} LastRun;
typedef struct {
    int     n;
    LastRun r[LAST_RUNS];        /* r[0] = newest */
} LastRuns;

static int bench_log_name(const char *n) {
    size_t l = strlen(n);
    return strncmp(n, "RAMmler_", 8) == 0 && l > 4 && strcmp(n + l - 4, ".csv") == 0 &&
           strstr(n, "_bench") != NULL;
}

/* Number cell with a decimal comma (csv_num()), -1 if empty. */
static double csv_cell_num(const char *s) {
    char buf[64];
    size_t i = 0;
    for (; s[i] && i + 1 < sizeof(buf); i++) buf[i] = (s[i] == ',') ? '.' : s[i];
    buf[i] = '\0';
    char *end;
    double v = strtod(buf, &end);
    return (end == buf) ? -1.0 : v;
}

static void last_run_read(const char *path, const char *cpu, LastRuns *lr) {
    FILE *f = fopen(path, "r");
    if (!f) return;
    char line[512];
    int ver = -1, ts = 0, cpu_ok = 0, official = 0;
    int d = 0, mo = 0, y = 0, h = 0, mi = 0, s = 0;
    double tot = -1.0, grp[2] = { -1.0, -1.0 }, ref_pts = -1.0;
    while (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = '\0';
        if (strncmp(line, "Timestamp;", 10) == 0)
            ts = sscanf(line + 10, "%d.%d.%d %d:%d:%d", &d, &mo, &y, &h, &mi, &s) == 6;
        else if (strncmp(line, "CPU;", 4) == 0)
            cpu_ok = strcmp(line + 4, cpu) == 0;
        else if (strncmp(line, "Score (version ", 15) == 0) {
            const char *rp = strstr(line, "reference system = ");
            ver = atoi(line + 15);
            if (rp) ref_pts = csv_cell_num(rp + 19);
        }
        else if (strncmp(line, "Score;Total;", 12) == 0) tot    = csv_cell_num(line + 12);
        else if (strncmp(line, "Score;DRAM;", 11) == 0)  grp[0] = csv_cell_num(line + 11);
        else if (strncmp(line, "Score;Cache;", 12) == 0) grp[1] = csv_cell_num(line + 12);
        else if (strcmp(line, "Official;yes") == 0)       official = 1;
    }
    fclose(f);
    if (!ts || !cpu_ok || ver != SCORE_VERSION || !(tot > 0) || !(ref_pts > 0)) return;
    long long key = (((((long long)y * 100 + mo) * 100 + d) * 100 + h) * 100 + mi) * 100 + s;
    int pos = lr->n;                         /* insert sorted, newest first */
    while (pos > 0 && key > lr->r[pos - 1].key) pos--;
    if (pos >= LAST_RUNS) return;
    int last = (lr->n < LAST_RUNS) ? lr->n : LAST_RUNS - 1;
    for (int i = last; i > pos; i--) lr->r[i] = lr->r[i - 1];
    if (lr->n < LAST_RUNS) lr->n++;
    LastRun *e = &lr->r[pos];
    e->key      = key;
    double scale = SCORE_REF_POINTS / ref_pts;
    e->total    = tot * scale;
    e->group[0] = grp[0] * scale;            /* -1 (empty) stays below 0 */
    e->group[1] = grp[1] * scale;
    e->official = official;
    snprintf(e->when, sizeof(e->when), "%02d.%02d.%04d %02d:%02d", d, mo, y, h, mi);
}

static void last_run_find(LastRuns *lr) {
    memset(lr, 0, sizeof(*lr));
    char model[128], cpu[192], path[512];
    detect_cpu_model(model, sizeof(model));
    csv_text(cpu, sizeof(cpu), model);       /* as csv_write_meta() writes it */
#ifdef _WIN32
    WIN32_FIND_DATAA fd;
    HANDLE hf = FindFirstFileA(LOG_DIR_SUMMARY "\\RAMmler_*.csv", &fd);
    if (hf == INVALID_HANDLE_VALUE) return;
    do {
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || !bench_log_name(fd.cFileName))
            continue;
        snprintf(path, sizeof(path), "%s/%s", LOG_DIR_SUMMARY, fd.cFileName);
        last_run_read(path, cpu, lr);
    } while (FindNextFileA(hf, &fd));
    FindClose(hf);
#else
    DIR *dir = opendir(LOG_DIR_SUMMARY);
    if (!dir) return;
    struct dirent *e;
    while ((e = readdir(dir)) != NULL) {
        if (!bench_log_name(e->d_name)) continue;
        snprintf(path, sizeof(path), "%s/%s", LOG_DIR_SUMMARY, e->d_name);
        last_run_read(path, cpu, lr);
    }
    closedir(dir);
#endif
}

/* Comparison below the score: the own system in a block of its own -
 * sorted into a list it had to be searched for - with the last
 * Benchmarks of this machine (last_run_find()) and the change to the
 * newest of them, so a tuning step shows as a number. The list of known
 * systems is not part of it: it took half a screen and pushed the result
 * out of a screenshot. It is shown on demand instead (print_score_list():
 * S at the return prompt after a Benchmark, menu entry Score List).
 * Fits 80 columns. */
enum { CMP_W_LABEL = 14, CMP_W_DELTA = 8 };

static void print_score_own_head(void) {
    printf(BOLD WHITE "  Comparison" RESET GRAY
           "   score version %d, earlier Benchmarks of this CPU\n" RESET,
           SCORE_VERSION);
}

/* The own rows: bs == NULL (menu entry, no run) shows only the last
 * runs, without the "This system" row and the change column. */
static void print_score_own(const BenchScore *bs, const LastRuns *lr) {
    const char *gcol[2] = { ORANGE, CYAN };
    int delta = bs && lr->n;

    printf(BOLD WHITE "  %-*s%5s  " RESET ORANGE "%5s  " RESET CYAN "%5s" RESET,
           CMP_W_LABEL, "", "Score", "DRAM", "Cache");
    if (delta) {
        printf("%*s", 5, "");
        print_group_rule("Change to last run", 3 * CMP_W_DELTA - 2);
    }
    printf("\n");

    if (bs) {
        const char *own_col = bs->unofficial[0] ? YELLOW : GREEN;
        printf(BOLD "  %s%-*s%5.0f  " RESET, own_col, CMP_W_LABEL, "This system", bs->total);
        for (int g = 0; g < 2; g++) {
            if (bs->group[g] > 0) printf(BOLD "%s%5.0f  " RESET, gcol[g], bs->group[g]);
            else                  printf(GRAY "%5s  " RESET, "-");
        }
        if (delta) {
            printf("%*s", 1, "");
            double now[3]  = { bs->total, bs->group[0], bs->group[1] };
            double last[3] = { lr->r[0].total, lr->r[0].group[0], lr->r[0].group[1] };
            const char *dcol[3] = { own_col, ORANGE, CYAN };
            for (int i = 0; i < 3; i++) {
                if (now[i] > 0 && last[i] > 0)
                    printf("%s%+*.0f" RESET, dcol[i], CMP_W_DELTA, floor(now[i] + 0.5) - floor(last[i] + 0.5));
                else
                    printf(GRAY "%*s" RESET, CMP_W_DELTA, "-");
            }
        }
        printf("%s\n", bs->unofficial[0] ? YELLOW "   unofficial" RESET : "");
    }

    for (int k = 0; k < lr->n; k++) {
        const LastRun *e = &lr->r[k];
        /* All gray: the own run above stays the only colored row. */
        printf(GRAY "  %-*s%5.0f  ", CMP_W_LABEL, k ? "" : "Last runs", e->total);
        for (int g = 0; g < 2; g++) {
            if (e->group[g] > 0) printf("%5.0f  ", e->group[g]);
            else                 printf("%5s  ", "-");
        }
        printf("   %s" RESET "%s\n", e->when,
               e->official ? "" : YELLOW "   unofficial" RESET);
    }
    if (lr->n == 0) {
        printf(GRAY "  %-*s" "no earlier Benchmark of this CPU in " LOG_DIR_SUMMARY "\n" RESET,
               CMP_W_LABEL, "Last runs");
    }
}

/* Comparison block below the score of a run. Left out without a score. */
static void print_score_compare(const BenchScore *bs) {
    if (!(bs->total > 0)) return;
    LastRuns lr;
    last_run_find(&lr);
    print_score_own_head();
    print_score_own(bs, &lr);
    sep(0, 80);
}

/* The known systems of this score version, highest first, ends with a
 * separator. */
static void print_score_list(void) {
    printf(BOLD WHITE "  Score List" RESET GRAY
           "   score version %d, default setup (RAM profile) unless noted\n" RESET,
           SCORE_VERSION);
    int idx[N_SCORE_SYSTEMS], n = 0;
    for (int i = 0; i < N_SCORE_SYSTEMS; i++)
        if (score_systems[i].version == SCORE_VERSION) idx[n++] = i;
    if (n == 0) {
        printf(GRAY "  no known systems for this score version\n" RESET);
    } else {
        for (int i = 1; i < n; i++)        /* insertion sort, descending */
            for (int j = i; j > 0 && score_systems[idx[j]].score > score_systems[idx[j - 1]].score; j--) {
                int t = idx[j]; idx[j] = idx[j - 1]; idx[j - 1] = t;
            }
        printf(BOLD WHITE "  %5s  " RESET ORANGE "%5s  " RESET CYAN "%5s  " RESET
               BOLD WHITE "%-9s%-25s%-8s%s\n" RESET,
               "Score", "DRAM", "Cache", "CPU", "Memory", "OS", "Note");
        for (int k = 0; k < n; k++) {
            const ScoreSystem *s = &score_systems[idx[k]];
            printf("  %5.0f  " ORANGE "%5.0f  " RESET CYAN "%5.0f  " RESET
                   "%-9s%-25s%-8s" GRAY "%s" RESET "\n",
                   s->score, s->dram, s->cache, s->cpu, s->memory, s->os, s->note);
        }
    }
    sep(0, 80);
}

/* Menu entry Score List: the comparison without a run - the last
 * Benchmarks of this CPU from summary_logs/, then the known systems.
 * Return value: 1 = back to the menu, 0 = EOF. */
static int show_score_list(void) {
    LastRuns lr;
    last_run_find(&lr);
    printf("\n");
    sep(0, 80);
    print_score_own_head();
    print_score_own(NULL, &lr);
    sep(0, 80);
    print_score_list();
    return wait_return_to_menu(0);
}

/* Score block below the summary: the loaded latency points and the R/W
 * mix (they have no column in the summary table), the score with its
 * two groups, and the notes that make it checkable - how it is formed,
 * how far the single runs lie apart, and why it is unofficial if it
 * is. */
static void print_bench_score(const BenchScore *bs, const BenchExtra *ex,
                              size_t lat_dram) {
    const LoadLatPoint *load = ex->load;
    int n_load = ex->n_load;
    printf("\n");
    sep(0, 80);

    char lz[16];
    fmt_size_precise(lz, lat_dram);
    const char *lzp = lz;
    while (*lzp == ' ') lzp++;
    /* Loaded latency as a table: one row per load level, the write and
     * the read load as two column groups (load bandwidth, latency), the
     * core count once in the title - it is the same for every point.
     * load[] holds the write levels first, then the read levels, each
     * in load_pct[] order (bench_loaded_latency()). */
    enum { LL_W_NAME = 10, LL_W_VAL = 12, LL_W_GAP = 2 };   /* 10 = "Load level" */
    if (n_load < LOAD_POINTS) {
        printf(GRAY "  Loaded latency    not measured (no second core for the background load)\n" RESET);
    } else {
        printf(BOLD WHITE "  Loaded Latency" RESET GRAY
               "   DRAM %s, background load on %d/%d cores\n" RESET,
               lzp, load[0].bg_threads, load[0].bg_avail);
        printf("%*s", 2 + LL_W_NAME, "");
        for (int k = 0; k < LOAD_KINDS; k++) {
            printf("%*s", k ? LL_W_GAP + 2 : 2, "");
            print_group_rule(k == LOAD_WRITE ? "Write load" : "Read load", 2 * LL_W_VAL - 2);
        }
        printf("\n" BOLD WHITE "  %-*s", LL_W_NAME, "Load level");
        for (int k = 0; k < LOAD_KINDS; k++)
            printf("%*s%*s%*s", k ? LL_W_GAP : 0, "",
                   LL_W_VAL, "Load GB/s", LL_W_VAL, "Latency ns");
        printf(RESET "\n");
        for (int j = 0; j < LOAD_FRAC_N; j++) {
            char pl[16];
            snprintf(pl, sizeof(pl), "%d%%", load_pct[j]);
            printf(GRAY "  %-*s" RESET, LL_W_NAME, pl);
            for (int k = 0; k < LOAD_KINDS; k++) {
                const LoadLatPoint *pt = &load[k * LOAD_FRAC_N + j];
                printf("%*s", k ? LL_W_GAP : 0, "");
                if (pt->bg_gbps >= 0) printf(GRAY "%*.1f" RESET, LL_W_VAL, pt->bg_gbps);
                else                  printf(GRAY "%*s" RESET, LL_W_VAL, "-");
                /* 100% is shown but not scored (see score_comp[]): gray. */
                if (pt->lat_ns > 0)   printf("%s%*.1f" RESET,
                                             load_pct[j] == 100 ? GRAY : ORANGE,
                                             LL_W_VAL, pt->lat_ns);
                else                  printf(GRAY "%*s" RESET, LL_W_VAL, "-");
            }
            printf("\n");
        }
    }
    sep(0, 80);
    /* R/W mix: the ratios side by side, on the columns of the table above. */
    printf(BOLD WHITE "  R/W Mix" RESET GRAY
           "   DRAM, read or write per cacheline, all threads\n" RESET);
    printf(BOLD WHITE "  %-*s", LL_W_NAME, "Ratio");
    for (int i = 0; i < BENCH_RWMIX_N; i++) printf("%*s", LL_W_VAL, bench_rwmix_label[i]);
    printf(RESET "\n" GRAY "  %-*s" RESET, LL_W_NAME, "GB/s");
    for (int i = 0; i < BENCH_RWMIX_N; i++) {
        if (ex->rwmix_gbps[i] > 0) printf(ORANGE "%*.1f" RESET, LL_W_VAL, ex->rwmix_gbps[i]);
        else                       printf(GRAY "%*s" RESET, LL_W_VAL, "-");
    }
    printf("\n");
    sep(0, 80);

    const char *tot_col = bs->unofficial[0] ? YELLOW : GREEN;
    if (bs->total > 0)
        printf(BOLD WHITE "  RAMmler Score   " RESET BOLD "%s%8.0f" RESET "%s\n",
               tot_col, bs->total, bs->unofficial[0] ? YELLOW "   unofficial" RESET : "");
    else
        printf(BOLD WHITE "  RAMmler Score   " RESET GRAY "%8s\n" RESET, "-");
    const char *gdesc[2] = { "bandwidth, random, latency, loaded latency",
                             "L1, L2, L3 bandwidth and latency" };
    const char *gcol[2]  = { ORANGE, CYAN };
    const int   gw[2]    = { 75, 25 };
    for (int g = 0; g < 2; g++) {
        printf("  %s%-6s Score" RESET "    ", gcol[g], score_group_name[g]);
        if (bs->group[g] > 0) printf("%s%8.0f" RESET, gcol[g], bs->group[g]);
        else                  printf(GRAY "%8s" RESET, "-");
        printf(GRAY "   %2d%%  %s\n" RESET, gw[g], gdesc[g]);
    }
    sep(0, 80);
    print_score_compare(bs);

    char note[400];
    size_t n = 0;
    /* Method and loaded latency pacing are in the README; here only
     * what a comparison needs: the version and the single runs. */
    note_add(note, sizeof(note), &n, "Score version~%d (reference~%.0f, 100%%~load "
             "not scored)", SCORE_VERSION, SCORE_REF_POINTS);
    if (bs->n_runs > 1 && bs->total > 0) {
        double lo = bs->run_total[0], hi = bs->run_total[0];
        note_add(note, sizeof(note), &n, "; runs");
        for (int r = 0; r < bs->n_runs; r++) {
            double v = bs->run_total[r];
            if (v < lo) lo = v;
            if (v > hi) hi = v;
            note_add(note, sizeof(note), &n, "%s %.0f", r ? "," : "", v);
        }
        note_add(note, sizeof(note), &n, " (range~%.1f%%)",
                 (hi - lo) / bs->total * 100.0);
    }
    print_note(GRAY, "\xc2\xb7", note);
    if (bs->unofficial[0]) {
        n = 0;
        note_add(note, sizeof(note), &n,
                 "Unofficial score: %s - not comparable with scores from the "
                 "default settings", bs->unofficial);
        print_note(YELLOW, "!", note);
    }
}

/* Benchmark log: ONE file in summary_logs, like Summary x5 - the meta
 * block, the spread per run, all runs plus the median as one summary
 * table, the loaded latency points, and the score with every component,
 * its weight, value and reference, so a score can be recomputed from
 * the file alone. Return value: 1 = written. */
static int csv_write_bench_log(const SumRow (*sums)[SUM_ROWS], int n_runs,
                               const RunSpread *sp, const SumRow *med,
                               const BenchExtra *ex, size_t rwmix_bytes,
                               const BenchScore *bs, size_t lat_dram,
                               const CacheInfo *cache, const Topology *topo,
                               int threads, int threads_manual, TestSet set,
                               size_t max_mb, char *out, size_t out_n) {
    char stamp[32], human[64], stamp_b[40], where[80], n1[32], n2[32], n3[32], t[256];
    log_stamps(stamp, sizeof(stamp), human, sizeof(human));
    snprintf(stamp_b, sizeof(stamp_b), "%s_bench", stamp);
    out[0] = '\0';
    if (!ensure_dir(LOG_DIR_SUMMARY)) return 0;
    log_path(out, out_n, LOG_DIR_SUMMARY, stamp_b);
    FILE *f = fopen(out, "w");
    if (!f) { out[0] = '\0'; return 0; }
    csv_write_meta(f, cache, topo, threads, threads_manual, set, max_mb, human, 0);
    fprintf(f, "Spread per run (IQR, aggregate)\n");
    fprintf(f, "Run;Typical spread;Worst spread;Worst at\n");
    for (int r = 0; r < n_runs; r++)
        fprintf(f, "%d;%d %%;%d %%;%s\n", r + 1, sp[r].typ < 0 ? 0 : sp[r].typ,
                sp[r].max_pct, csv_text(where, sizeof(where), sp[r].where));
    fprintf(f, "\n");
    csv_write_summary_head(f, 1);
    for (int r = 0; r < n_runs; r++)
        csv_write_summary_rows(f, sums[r], r + 1);
    csv_write_summary_rows(f, med, RUN_MEDIAN);
    csv_write_summary_notes(f);
    fprintf(f, "\n");

    const LoadLatPoint *load = ex->load;
    fprintf(f, "Loaded latency (DRAM, sequential write or read load on the other cores, "
               "median of %d starts)\n", LOADLAT_REPS);
    fprintf(f, "Load;Background cores;Available cores;Latency;Latency size;Latency bytes;"
               "Background GB/s;Target GB/s;Load type\n");
    for (int i = 0; i < ex->n_load; i++) {
        fprintf(f, "%d %%;%d;%d;%s;%s;%llu;%s;", load[i].pct, load[i].bg_threads,
                load[i].bg_avail, csv_num(n1, sizeof(n1), load[i].lat_ns, 2),
                csv_size(n2, sizeof(n2), lat_dram), (unsigned long long)lat_dram,
                csv_num(n3, sizeof(n3), load[i].bg_gbps, 2));
        fprintf(f, "%s;%s\n", csv_num(n3, sizeof(n3), load[i].target_gbps, 2),
                load_kind_name[load[i].kind]);
    }
    fprintf(f, "\n");

    fprintf(f, "R/W mix (DRAM, read or write per cacheline, all threads)\n");
    fprintf(f, "Ratio;GB/s;Size;Bytes\n");
    for (int i = 0; i < BENCH_RWMIX_N; i++)
        fprintf(f, "%s;%s;%s;%llu\n", bench_rwmix_label[i],
                csv_num(n1, sizeof(n1), ex->rwmix_gbps[i], 3),
                csv_size(n2, sizeof(n2), rwmix_bytes), (unsigned long long)rwmix_bytes);
    fprintf(f, "\n");

    fprintf(f, "Score (version %d, reference system = %s points)\n", SCORE_VERSION,
            csv_num(n1, sizeof(n1), SCORE_REF_POINTS, 0));
    fprintf(f, "Component;Group;Weight %%;Value;Unit;Reference;Ratio\n");
    for (int i = 0; i < N_SCORE_COMP; i++) {
        const ScoreComp *c = &score_comp[i];
        double v = bs->value[i];
        double ratio = (v > 0) ? (score_lower_better(c->kind) ? c->ref / v : v / c->ref) : -1.0;
        char w[32];
        fprintf(f, "%s;%s;%s;%s;%s;%s;", c->name, score_group_name[c->group],
                csv_num(w, sizeof(w), c->weight, 3),
                csv_num(n1, sizeof(n1), v, 3), score_unit(c->kind),
                csv_num(n2, sizeof(n2), c->ref, 3));
        fprintf(f, "%s\n", csv_num(n3, sizeof(n3), ratio, 4));
    }
    fprintf(f, "Score;Total;%s\n", csv_num(n1, sizeof(n1), bs->total, 0));
    fprintf(f, "Score;DRAM;%s\n",  csv_num(n1, sizeof(n1), bs->group[0], 0));
    fprintf(f, "Score;Cache;%s\n", csv_num(n1, sizeof(n1), bs->group[1], 0));
    for (int r = 0; r < bs->n_runs; r++)
        fprintf(f, "Score run;%d;%s\n", r + 1, csv_num(n1, sizeof(n1), bs->run_total[r], 0));
    if (bs->unofficial[0])
        fprintf(f, "Official;no;%s\n", csv_text(t, sizeof(t), bs->unofficial));
    else
        fprintf(f, "Official;yes\n");
    fprintf(f, "Note;score = %s x weighted geometric mean of value/reference "
               "(reference/value for latencies), weights in percent\n",
            csv_num(n1, sizeof(n1), SCORE_REF_POINTS, 0));
    fclose(f);
    return 1;
}

/* One complete run of the selected test set: allocation, measurement,
 * output and CSV logging, all buffers freed again at the end. Moved
 * out of main() so the program can return to the menu after a run
 * instead of exiting - everything detected once at startup (caches,
 * topology, the DRAM points) comes in as parameters, everything the
 * run itself sets up lives and dies in here. Return value: 0 = run
 * finished, 1 = allocation failed (message already printed). */
static int run_test(TestSet set, const CacheInfo *cache, const CacheInfo *lat_cache,
                    const Topology *topo, int threads, int threads_manual,
                    size_t max_mb, size_t max_size, int write_logs,
                    size_t dram_target, int dram_valid, size_t lat_dram,
                    const size_t lat_sz[SUM_ROWS]) {
    /* Loaded Latency, R/W Ratio Sweep and Chain Sweep are standalone
     * modes: they
     * skip the classic sweep table / 5-row summary / sum_progress_steps()
     * entirely (that machinery is shaped for run_seq/run_rnd/run_lat +
     * SUM_ROWS and doesn't fit an injection-level or ratio sweep), and
     * allocate/free their own buffers instead of the buf_a/buf_b pair
     * below. Dispatched here, before any of that classic-mode state is
     * built. */
    g_col_rep.state = 0;   /* set again by col_begin() where it runs */
    if (set == SET_LOADLAT) {
        run_loaded_latency_mode(cache, topo, dram_target, dram_valid, lat_dram);
        return 0;
    }
    if (set == SET_CHAINS) {
        run_chain_sweep_mode(cache, topo, threads, dram_target, dram_valid, max_size);
        return 0;
    }
    if (set == SET_RWMIX) {
        run_rw_ratio_mode(topo, threads, dram_target, dram_valid);
        return 0;
    }

    /* The Benchmark measures the summary several times like Summary x5
     * and then the loaded latency points; see the score section. */
    int bench   = (set == SET_BENCH);
    int run_seq = (set == SET_SEQ || set == SET_DRAM
                   || set == SET_SUM || set == SET_SUM5 || bench);
    int run_rnd = (set == SET_RND || set == SET_DRAM
                   || set == SET_SUM || set == SET_SUM5 || bench);
    int run_lat = (set == SET_LAT || set == SET_DRAM
                   || set == SET_SUM || set == SET_SUM5 || bench);
    /* DRAM Test restricts both the sweep table AND the latency curve
     * to the last point still classified as L1/L2/L3 plus all
     * following DRAM points (dram_range_start()), and the summary to
     * the DRAM/DRAM-NT row - L1/L2/L3 are skipped there.
     * run_seq/run_rnd/run_lat all stay set, since every metric should
     * still run in the DRAM range, sequential, random and latency
     * alike, just not over the full size range. */
    int dram_only = (set == SET_DRAM);
    /* Summary Test and Summary x5 skip the sweep table and latency
     * curve entirely - only the summary is measured (five times back
     * to back for x5, see repeat_count below). run_seq/run_rnd/run_lat
     * stay set because the summary needs all three metric types;
     * run_sweep separately controls whether the TEST_SIZES/LAT_SIZES
     * loops run at all. */
    int run_sweep = (set != SET_SUM && set != SET_SUM5 && !bench);
    /* [7] Summary x5: measures the same summary block multiple times
     * back to back in the same process instead of making the user
     * manually restart the program five times - e.g. to see how much
     * individual runs still vary on a supposedly quiet machine. [1]
     * Benchmark does the same BENCH_REPEAT_COUNT times. All other test
     * sets measure exactly once. */
    int repeat_count = (set == SET_SUM5) ? SUM_REPEAT_COUNT
                     : bench ? BENCH_REPEAT_COUNT : 1;

    /* The latency block comes first, before buf_a/buf_b (see
     * lat_block_init()). It is sized for the largest latency point this
     * run will measure: the summary rows and, if the curve runs, its
     * largest size within the limit. */
    if (run_lat) {
        size_t need = 0;
        if (!dram_only)
            for (int l = 0; l < 3; l++) if (lat_sz[l] > need) need = lat_sz[l];
        if (dram_valid && lat_sz[3] > need) need = lat_sz[3];
        if (run_sweep)
            for (int i = 0; i < N_LAT; i++)
                if (LAT_SIZES[i] <= max_size && LAT_SIZES[i] > need) need = LAT_SIZES[i];
        if (need > 0 && !lat_block_init(need, topo->lat_cpu)) {
            fprintf(stderr,"Allocation failed (latency buffer, %zu MiB).\n"
                    "Use a smaller limit: ./RAMmler <MiB>\n", (size_t)(need / MB));
            return 1;
        }
    }

    /* Buffers are only allocated if Sequential or Random tests run at
     * all - in Latency-Only mode the latency block above is all that's
     * needed; the 2x buffer size otherwise reserved here (default: 2x
     * 2 GiB) would go completely unused and would needlessly restrict
     * that mode on RAM-constrained systems. free(NULL) is harmless, so
     * no special case is needed at the end. The sweep table needs the
     * whole size limit, the summary alone mostly far less
     * (sum_buf_bytes()). */
    size_t buf_size = run_sweep ? max_size
                    : sum_buf_bytes(cache, topo, threads, max_size,
                                    dram_target, dram_valid);
    /* buf_b is the copy destination: allocated COPY_DST_SHIFT larger
     * and placed by copy_dst_place(), buf_b_base is what gets freed. */
    char *buf_a = NULL, *buf_b = NULL, *buf_b_base = NULL;
    /* static: sixteen plans are too large for the stack, and run_test()
     * never runs twice at once */
    static L3Places l3pl;
    l3pl.n = 0;
    g_l3_fill   = l3_fill_pct(topo);
    g_l3_places = 0;
    if (run_seq || run_rnd) {
        buf_a      = (char *)mem_alloc(buf_size);
        buf_b_base = (char *)mem_alloc(buf_size + COPY_DST_SHIFT);
        if (!buf_a || !buf_b_base) {
            fprintf(stderr,"Allocation failed (%zu MiB).\n"
                    "Use a smaller limit: ./RAMmler <MiB>\n", (size_t)(buf_size / MB));
            mem_free(buf_a, buf_size);
            mem_free(buf_b_base, buf_size + COPY_DST_SHIFT);
            lat_block_free();
            return 1;
        }
        buf_b = copy_dst_place(buf_a, buf_b_base);
        memset(buf_a, 0xAA, buf_size);
        memset(buf_b, 0x55, buf_size);
        /* Only after filling: under Linux the kernel decides whether a
         * region gets large pages when it's actually faulted in. */
        page_mode_verify(2 * buf_size);
    } else {
        /* Latency-Only mode: the latency block is the only buffer, so
         * the Pages line of the system block describes it. Never call
         * page_mode_verify() with expect_bytes=0 instead - that would
         * trivially satisfy its comparison and ALWAYS report "large
         * pages" (0 >= 0 always holds). */
        g_page_mode    = g_lat.mode;
        g_page_thp_pct = g_lat.thp_pct;
#ifndef _WIN32
        if (g_lat.mode == PAGE_SMALL && g_page_note[0] == '\0')
            snprintf(g_page_note, sizeof(g_page_note), "%s",
                     g_lat.thp_pct == 0
                     ? "THP not granted - check "
                       "/sys/kernel/mm/transparent_hugepage/enabled"
                     : "partial THP - reduced TLB coverage");
#endif
    }

    /* Page colours of the L3 (col_begin()): sort the pages of the
     * latency block and both buffers, order the latency pages, place
     * the L3 bandwidth sets. ma/mb stay -1 without colours. */
    int col_ma = -1, col_mb = -1, col_bsh = 0;
    if (col_begin(topo)) {
        int ml = (g_lat.buf && g_lat.mode == PAGE_LARGE)
               ? col_map_add(g_lat.buf, g_lat.bytes) : -1;
        if (buf_a && g_page_mode == PAGE_LARGE) {
            col_ma  = col_map_add(buf_a, buf_size);
            col_mb  = col_map_add(buf_b_base, buf_size + COPY_DST_SHIFT);
            col_bsh = (int)((size_t)(buf_b - buf_b_base) / COL_PAGE);
        }
        printf(GRAY "  Sorting large pages by L3 colour...    " RESET "\r");
        fflush(stdout);
        if (col_prepare()) {
            col_lat_order(ml, 2 * l3_largest(topo));
        } else {
            col_ma = col_mb = -1;
        }
        printf("\033[2K\r");
    }
    /* L3 bandwidth sets (run_l3_places()). DRAM Test has no L3 row. */
    if (buf_a && !dram_only) {
        int base_t = (threads > 1) ? threads : 1;
        WorkPlan pa, pc;
        if (plan_l3(&pa, cache, topo, base_t, max_size, 0)) {
            if (!plan_l3(&pc, cache, topo, base_t, max_size, 1)) pc.n = 0;
            l3_places_build(&l3pl, &pa, &pc, topo, buf_size, col_ma, col_mb, col_bsh);
            g_l3_places = l3pl.n;
        }
    }

    /* DRAM Test: the sweep table and latency curve only start at the
     * last point still classified as L1/L2/L3 (reference for the
     * transition), followed by all DRAM points. In every other mode
     * the start index is 0 - no restriction. */
    int dram_start     = dram_only ? dram_range_start(TEST_SIZES, N_SIZES, cache) : 0;
    int lat_dram_start = dram_only ? dram_range_start(LAT_SIZES,  N_LAT,   cache) : 0;

    /* Number of latency sizes actually measured - print_latency()
     * silently skips LAT_SIZES entries above max_size (and, since
     * 0.7.4, below lat_dram_start) with no progress() call, so a flat
     * N_LAT would keep the counter from ever fully reaching [N/N]. */
    int n_lat_valid = 0;
    if (run_sweep)
        for (int i = 0; i < N_LAT; i++)
            if (LAT_SIZES[i] <= max_size && i >= lat_dram_start) n_lat_valid++;

    /* Steps of the sweep table. Sequential is three per size; random
     * depends on the row, because rows within L1 aren't measured - the
     * same sweep_rnd_sets() call decides that here and in the loop. */
    int sweep_steps = 0;
    if (run_sweep)
        for (int i = 0; i < N_SIZES; i++) {
            if (TEST_SIZES[i] > max_mb*MB || i < dram_start) continue;
            if (run_seq) sweep_steps += 3;
            if (run_rnd) {
                WorkPlan plan;
                const RndSet *ks, *ksc;
                plan_split(&plan, TEST_SIZES[i], (threads > 1) ? threads : 1, topo);
                sweep_rnd_sets(&plan, topo, cache, &ks, &ksc);
                sweep_steps += (ks ? 2 : 0) + (ksc ? 1 : 0);
            }
        }
    /* sum_progress_steps() exactly mirrors the level logic of the
     * measurement loop (see there) - up to 0.7.3 a flat formula
     * assumed four equally costly levels and thereby overlooked the
     * DRAM-NT row as a fifth, partially measured level. */
    int sum_steps = sum_progress_steps(cache, topo, threads, max_size,
                                       dram_target, dram_valid,
                                       run_seq, run_rnd, run_lat, dram_only);
    g_total = sweep_steps + (run_lat ? n_lat_valid : 0) + sum_steps;

    /* Encloses the measurement of one complete run - exactly one pass
     * for every test set except Summary x5. g_done and the spread
     * bookkeeping (spread_reset()) must restart PER PASS, otherwise the
     * progress counter and stability message would be skewed from the
     * second run on - the former would run past g_total, the latter
     * would show cumulative instead of per-run values. buf_a/buf_b,
     * cache/topology detection, and the dram_target/g_total computed
     * above stay unchanged across all passes - only values that
     * genuinely need to be remeasured get reset. Summary and logging
     * follow after the loop, so Summary x5 shows its runs one below
     * the other and writes them into one file. */
    BWRow rows[N_SIZES];
    double lats[N_LAT];
    SumRow sums[SUM_REPEAT_COUNT][SUM_ROWS];
    RunSpread spreads[SUM_REPEAT_COUNT];
    /* Parts for the "Test x/n" progress lines: the Benchmark counts its
     * R/W mix and its loaded latency as one part each after the
     * summary runs - when they run at all (the loaded latency needs a
     * background core, see bench_loaded_latency()). */
    int bench_extra = bench && dram_valid && buf_a;
    int bench_load  = 0;
    if (bench_extra) {
        int lcpus[MAX_THREADS];
        bench_load = loadlat_dram_cpus(topo, lcpus) >= 1;
    }
    int n_parts = repeat_count + (bench_extra ? 1 + bench_load : 0);
    for (int rep = 0; rep < repeat_count; rep++) {
        g_done = 0;
        spread_reset();
        if (n_parts > 1)
            snprintf(g_run_tag, sizeof(g_run_tag), "Test %d/%d  ", rep + 1, n_parts);

        for (int i = 0; i < N_SIZES; i++) {
            size_t sz = TEST_SIZES[i];
            rows[i].valid = 0;
            /* All metric fields explicitly set to -1.0, not left
             * uninitialized - the summary reads these fields
             * regardless of the test set and must be able to cleanly
             * recognize "not measured" (see the BWRow definition
             * above). */
            rows[i].seq_read = rows[i].seq_write = rows[i].seq_copy = -1.0;
            rows[i].rnd_read = rows[i].rnd_write = rows[i].rnd_copy = -1.0;
            if (!run_sweep) continue;
            if (sz > max_mb*MB) continue;
            if (i < dram_start) continue;
            rows[i].valid = 1;
            char szlbl[16]; fmt_size(szlbl, sz);

            /* Multi-threading applies to all cache levels including L1/L2
             * (default behavior since v4.6, previously only above L2 with
             * an optional -a flag). L1/L2 are per-core private resources,
             * but an aggregate multi-core value ("N cores simultaneously
             * deliver L1-resident throughput") is its own valid metric -
             * just a different one from "throughput of a single core". */
            int t = (threads > 1) ? threads : 1;
            /* Static: each plan is several KiB, and the sizes run one
             * after the other. */
            static WorkPlan plan, cplan, placed[2];
            plan_split(&plan, sz, t, topo);
            cplan = plan;
            /* Sizes within the L3 on pages spread over its colours,
             * like the summary - the curve otherwise shows whatever the
             * page placement gives (col_place_sets()). */
            if (col_ma >= 0 && col_matters(topo, sz) && sz <= cache->l3_total
                && col_place_sets(1, &plan, &plan, &placed[0], &placed[1],
                                  topo, col_ma, col_mb, col_bsh) == 1) {
                plan  = placed[0];
                cplan = placed[1];
            }

            if (run_seq) {
                progress("Sequential","Read",  szlbl); rows[i].seq_read  = run_read_plan (&plan, g_seq_read,  NULL, buf_a);
                progress("Sequential","Write", szlbl); rows[i].seq_write = run_write_plan(&plan, g_seq_write, NULL, buf_a);
                progress("Sequential","Copy",  szlbl); rows[i].seq_copy  = run_copy_plan (&cplan, g_seq_copy, NULL, buf_b, buf_a);
            }
            if (run_rnd) {
                /* The prep function builds the pointer chains before the
                 * start barrier - the build is preparation, not
                 * measurement. Which kernels a row gets, and whether it
                 * is measured at all, follows from the working set per
                 * core (sweep_rnd_sets()). */
                const RndSet *ks, *ksc;
                sweep_rnd_sets(&plan, topo, cache, &ks, &ksc);
                if (ks) {
                    progress("Random",    "Read",  szlbl); rows[i].rnd_read  = run_read_plan (&plan, ks->rd, ks->rd_prep, buf_a);
                    progress("Random",    "Write", szlbl); rows[i].rnd_write = run_write_plan(&plan, ks->wr, ks->wr_prep, buf_a);
                }
                if (ksc) {
                    progress("Random",    "Copy",  szlbl); rows[i].rnd_copy  = run_copy_plan (&cplan, ksc->cp, ksc->cp_prep, buf_b, buf_a);
                }
            }
        }

        /* ─── Summary: level-specific measurement ─────────────────────────
         *
         * The sweep table above splits a total size S across T threads,
         * each getting S/T. That's correct for DRAM, but fundamentally
         * wrong for L1 and L2: both caches are private per core, so S/T
         * and not S determines which level gets measured. That's why the
         * summary has measured independently since v6.0.
         *
         * 0.7.0 fixes three things about this:
         *   1. The private levels run with one thread per PHYSICAL core
         *      instead of per logical one. Two SMT siblings each with a
         *      cache-sized buffer overbook L1/L2 by a factor of two and
         *      thereby measure the next level up - on the 9950X3D this is
         *      why the L2 row came in BELOW the L3 row.
         *   2. The measurement is taken at 75% of the level size instead of
         *      100%, i.e. below the capacity limit (see LEVEL_FILL_*).
         *   3. L3 is distributed proportionally across the domains, each
         *      at 75% of its own size (see plan_l3; 50% where one way
         *      exceeds a large page, see l3_target()).
         *
         * Strategy per level:
         *   L1, L2   private buffer per physical core, aggregate = sum
         *            (the model used by AIDA64 and Intel MLC)
         *   L3       75% (50%, see l3_target()) of each domain's own L3,
         *            distributed across that domain's cores - L3 is
         *            genuinely split per CCD; bandwidth = mean over
         *            L3_PLACEMENTS buffer sets (run_l3_places())
         *   DRAM     shared buffer at 16x aggregate L3 size (latency: 8x)
         *   DRAM NT  the same point with non-temporal stores, write and
         *            copy only */
        /* Five rows instead of four since 0.7.0: DRAM-NT is added as its
         * own measurement point (explained at seq_write_nt_pass). */
        SumRow *sum = sums[rep];
        for (int l = 0; l < SUM_ROWS; l++) {
            sum[l].bw.valid = 0;
            sum[l].bw.seq_read = sum[l].bw.seq_write = sum[l].bw.seq_copy = -1.0;
            sum[l].bw.rnd_read = sum[l].bw.rnd_write = sum[l].bw.rnd_copy = -1.0;
            sum[l].lat = -1.0; sum[l].size = 0; sum[l].threads = 0;
            sum[l].lat_size = lat_sz[l];
            sum[l].priv = (l < 2); sum[l].valid = 0;
        }
        /* 75% of the level size instead of exactly 100% (see
         * LEVEL_FILL_*). L1/L2 are sizes PER THREAD, L3/DRAM total sizes. */
        sum[0].size = level_target(cache->l1);
        sum[1].size = level_target(cache->l2);
        sum[2].size = 0;              /* determined by plan_l3() */
        sum[3].size = dram_target;
        sum[4].size = dram_target;

        {
            int base_t = (threads > 1) ? threads : 1;
            const char *lvlname[SUM_ROWS] = { "Summary L1", "Summary L2",
                                              "Summary L3", "Summary DRAM",
                                              "Summary DRAM NT" };
            WorkPlan l3plan, l3cplan;
            int l3_ok = plan_l3(&l3plan, cache, topo, base_t, max_size, 0);
            if (l3_ok) sum[2].size = l3plan.total;
            /* Copy needs src and dst at once, so each buffer only gets
             * half the level budget - see plan_l3(). sum[2].size stays
             * the read/write total: it names the working set of the
             * row, and that is unchanged at the L3 fill. */
            int l3c_ok = plan_l3(&l3cplan, cache, topo, base_t, max_size, 1);

            for (int l = 0; l < SUM_ROWS; l++) {
                /* DRAM Test shows only the DRAM/DRAM-NT row in the
                 * summary - must be exactly the same condition as in
                 * sum_progress_steps(), otherwise the progress counter
                 * drifts apart again. */
                if (dram_only && l < 3) continue;
                if (l >= 3 && !dram_valid) continue;
                if (l == 2 && !l3_ok && !run_lat) continue;
                /* Same condition as in sum_progress_steps(): L1 has no
                 * random columns, so with random alone there is nothing
                 * to measure in this row. */
                if (l == 0 && !run_seq && !run_lat) continue;
                /* Without a valid L3 plan the row only carries latency;
                 * the size stays set so the loop doesn't skip it. */
                if (l == 2 && !l3_ok) sum[2].size = l3_target_max(cache, topo);
                size_t sz = sum[l].size;
                if (sz == 0) continue;

                WorkPlan plan, cplan;
                plan.n = 0; cplan.n = 0;
                int bw_ok = 1;
                /* Separate plan for Copy on the cache levels: buf_a and
                 * buf_b each hold half the level size, so src plus dst
                 * together stay at the 75% fill the row is named after.
                 * Up to 0.8.4 both buffers held the full size, which
                 * put Copy at 150% of the level - every Copy column of
                 * the summary was therefore measuring one level down
                 * (visible on hybrid Intel: L1 Copy came in BELOW L1
                 * Write, which no cache can do). DRAM and DRAM NT keep
                 * the full plan: the 75% rule binds where there is a
                 * capacity, and DRAM has none. */
                int cplan_ok = 0;
                if (run_seq || run_rnd) {
                    if (l < 2) {
                        plan_private(&plan, sz, base_t, topo, max_size);
                        if (plan.n <= 0) bw_ok = 0;
                        /* Rounded down to 64 bytes like level_target()
                         * itself - halving an aligned size can land on
                         * a half cache line otherwise. */
                        plan_private(&cplan, (sz / 2) & ~(size_t)63,
                                     base_t, topo, max_size);
                    } else if (l == 2) {
                        if (!l3_ok) bw_ok = 0;
                        else plan = l3plan;
                        if (l3_ok && l3c_ok) cplan = l3cplan;
                    } else {
                        if (sz > max_size) bw_ok = 0;
                        else plan_split(&plan, sz, base_t, topo);
                        cplan = plan;
                    }
                    /* A diverging thread count would make the Copy
                     * value incomparable to Read/Write in the same row;
                     * the cell then stays empty. Deliberately without
                     * touching bw_ok - the progress() call happens
                     * either way, otherwise the counter would drift
                     * apart from sum_progress_steps(). */
                    cplan_ok = (bw_ok && cplan.n > 0 && cplan.n == plan.n);
                } else {
                    bw_ok = 0;
                }
                if (!bw_ok && !run_lat) continue;
                sum[l].threads  = bw_ok ? plan.n : 0;
                sum[l].valid    = 1;
                sum[l].bw.valid = bw_ok;

                char szlbl[16]; fmt_size_precise(szlbl, sz);
                /* The NT row measures only Write and Copy: there's no
                 * meaningful non-temporal load on normally cached memory
                 * (movntdqa only affects write-combining pages), and
                 * random/latency are unaffected by store semantics. */
                if (run_seq && bw_ok && l == 4) {
                    progress(lvlname[l], "Write", szlbl);
                    sum[l].bw.seq_write = run_write_plan(&plan, seq_write_nt_bench, NULL, buf_a);
                    progress(lvlname[l], "Copy",  szlbl);
                    sum[l].bw.seq_copy  = run_copy_plan (&plan, seq_copy_nt_bench,  NULL, buf_b, buf_a);
                } else if (run_seq && bw_ok && l == 2) {
                    progress(lvlname[l], "Read",  szlbl);
                    sum[l].bw.seq_read  = run_l3_places(&l3pl, buf_a, buf_b, g_seq_read, NULL, NULL, NULL);
                    progress(lvlname[l], "Write", szlbl);
                    sum[l].bw.seq_write = run_l3_places(&l3pl, buf_a, buf_b, NULL, g_seq_write, NULL, NULL);
                    progress(lvlname[l], "Copy",  szlbl);
                    sum[l].bw.seq_copy  = cplan_ok
                        ? run_l3_places(&l3pl, buf_a, buf_b, NULL, NULL, g_seq_copy, NULL)
                        : -1.0;
                } else if (run_seq && bw_ok) {
                    progress(lvlname[l], "Read",  szlbl);
                    sum[l].bw.seq_read  = run_read_plan (&plan, g_seq_read,  NULL, buf_a);
                    progress(lvlname[l], "Write", szlbl);
                    sum[l].bw.seq_write = run_write_plan(&plan, g_seq_write, NULL, buf_a);
                    progress(lvlname[l], "Copy",  szlbl);
                    sum[l].bw.seq_copy  = cplan_ok
                        ? run_copy_plan (&cplan, g_seq_copy, NULL, buf_b, buf_a)
                        : -1.0;
                }
                /* Random: no L1 (it has no random bandwidth of its own,
                 * see the kernel section), register kernels on the
                 * private L2, the 32-chain set on the shared levels. */
                if (run_rnd && bw_ok && l == 2) {
                    const RndSet *ks = &RND_SET_SHARED;
                    progress(lvlname[l], "RRead",  szlbl);
                    sum[l].bw.rnd_read  = run_l3_places(&l3pl, buf_a, buf_b, ks->rd, NULL, NULL, ks->rd_prep);
                    progress(lvlname[l], "RWrite", szlbl);
                    sum[l].bw.rnd_write = run_l3_places(&l3pl, buf_a, buf_b, NULL, ks->wr, NULL, ks->wr_prep);
                    progress(lvlname[l], "RCopy",  szlbl);
                    sum[l].bw.rnd_copy  = cplan_ok
                        ? run_l3_places(&l3pl, buf_a, buf_b, NULL, NULL, ks->cp, ks->cp_prep)
                        : -1.0;
                } else if (run_rnd && bw_ok && l != 4 && l != 0) {
                    const RndSet *ks = (l == 1) ? &RND_SET_PRIV : &RND_SET_SHARED;
                    progress(lvlname[l], "RRead",  szlbl);
                    sum[l].bw.rnd_read  = run_read_plan (&plan, ks->rd, ks->rd_prep, buf_a);
                    progress(lvlname[l], "RWrite", szlbl);
                    sum[l].bw.rnd_write = run_write_plan(&plan, ks->wr, ks->wr_prep, buf_a);
                    progress(lvlname[l], "RCopy",  szlbl);
                    sum[l].bw.rnd_copy  = cplan_ok
                        ? run_copy_plan (&cplan, ks->cp, ks->cp_prep, buf_b, buf_a)
                        : -1.0;
                }
                if (run_lat && l != 4) {
                    /* Latency is single-threaded by definition and runs
                     * on the latency core, at sizes of its own (lat_sz):
                     * 75% of that core's L1 and L2, the L3 fill of ONE domain
                     * (a single thread only sees its own, not the sum
                     * over all of them), and a DRAM point that doesn't
                     * grow with the bandwidth one. */
                    char latlbl[16]; fmt_size_precise(latlbl, lat_sz[l]);
                    progress(lvlname[l], "Latency", latlbl);
                    sum[l].lat = bench_latency_pinned(lat_sz[l]);
                }
            }
        }

        if (n_parts > 1) progress_run_done();
        else             printf("\033[2K\r");

        if (run_seq && run_sweep) print_bw_section("Sequential Bandwidth  (full-stream, copy = read+write)", rows, 1, cache);
        if (run_rnd && run_sweep) print_bw_section("Random Bandwidth  (pointer chase, 64 B per access, copy = read+write)", rows, 0, cache);
        if (run_lat && run_sweep) {
            print_latency(max_size, lats, lat_cache, lat_dram_start);
        } else {
            /* Read by the summary regardless of the test set -
             * explicitly set to -1.0 instead of left uninitialized,
             * otherwise random stack contents would get interpreted as
             * a latency value. */
            for (int i = 0; i < N_LAT; i++) lats[i] = -1.0;
        }

        spread_capture(&spreads[rep]);
    }

    /* Benchmark: the R/W mix and the loaded latency points right after
     * the last run, while buf_a still holds the faulted-in DRAM buffer
     * and the latency block its DRAM chain - then the score from the
     * median of all runs. Each is a part of its own in the "Test x/n"
     * progress lines, with its own count. Each R/W mix ratio runs once:
     * like every sequential point it is already the median of its
     * windows, and it does not touch the latency block. */
    LoadLatPoint load[BENCH_LOAD_N];
    BenchExtra extra = { load, 0, { -1.0, -1.0, -1.0 } };
    SumRow med[SUM_ROWS];
    BenchScore score;
    if (bench) {
        if (bench_extra) {
            g_total = BENCH_RWMIX_N;
            g_done  = 0;
            snprintf(g_run_tag, sizeof(g_run_tag), "Test %d/%d  ", repeat_count + 1, n_parts);
            WorkPlan mp;
            plan_split(&mp, dram_target, threads > 1 ? threads : 1, topo);
            char szlbl[16]; fmt_size_precise(szlbl, dram_target);
            for (int i = 0; i < BENCH_RWMIX_N; i++) {
                progress("RW Ratio", bench_rwmix_label[i], szlbl);
                extra.rwmix_gbps[i] = run_write_plan(&mp, bench_rwmix_fn[i], NULL, buf_a);
            }
            progress_run_done();
            g_total = BENCH_LOAD_N;
            g_done  = 0;
            snprintf(g_run_tag, sizeof(g_run_tag), "Test %d/%d  ", repeat_count + 2, n_parts);
            extra.n_load = bench_loaded_latency(topo, buf_a, dram_target, lat_dram, load);
            if (bench_load) progress_run_done();
        }
        sum_aggregate((const SumRow (*)[SUM_ROWS])sums, repeat_count, med, 1);
        bench_score_compute((const SumRow (*)[SUM_ROWS])sums, repeat_count, med,
                            &extra, threads_manual, max_size, &score);
    }

    g_run_tag[0] = '\0';

    print_summary((const SumRow (*)[SUM_ROWS])sums, repeat_count, spreads,
                  cache, topo, threads, threads_manual, max_mb,
                  run_seq, run_rnd, run_lat, dram_target, bench);
    if (bench) print_bench_score(&score, &extra, lat_dram);

    /* Logging happens only here: all values are available, the
     * on-screen output is complete. A failure is reported but doesn't
     * end the run with an error code - the measurement itself
     * succeeded and is shown in the terminal. */
    if (write_logs && bench) {
        char p_b[512];
        int ok = csv_write_bench_log((const SumRow (*)[SUM_ROWS])sums, repeat_count,
                                     spreads, med, &extra, dram_target, &score, lat_dram,
                                     cache, topo, threads, threads_manual,
                                     set, max_mb, p_b, sizeof(p_b));
        printf("\n");
        if (ok) printf(GRAY "  Benchmark log  " RESET CYAN "%s\n" RESET, p_b);
        else    printf(RED "  Could not write the log file" RESET GRAY
                       " (check write permissions in the current directory)\n" RESET);
    } else if (write_logs && repeat_count > 1) {
        char p_x5[512];
        int ok = csv_write_sum5_log((const SumRow (*)[SUM_ROWS])sums, repeat_count,
                                    spreads, cache, topo, threads, threads_manual,
                                    set, max_mb, p_x5, sizeof(p_x5));
        printf("\n");
        if (ok) printf(GRAY "  Summary x5 log  " RESET CYAN "%s\n" RESET, p_x5);
        else    printf(RED "  Could not write the log file" RESET GRAY
                       " (check write permissions in the current directory)\n" RESET);
    } else if (write_logs) {
        char p_sum[512], p_full[512];
        int ok = csv_write_logs(rows, lats, sums[0], cache, lat_cache, topo, threads,
                                threads_manual, set, max_mb,
                                run_seq, run_rnd, run_lat, run_sweep,
                                p_sum, sizeof(p_sum), p_full, sizeof(p_full));
        printf("\n");
        if (p_sum[0])  printf(GRAY "  Summary log   " RESET CYAN "%s\n" RESET, p_sum);
        if (p_full[0]) printf(GRAY "  Complete log  " RESET CYAN "%s\n" RESET, p_full);
        if (!ok)
            printf(RED "  Could not write all log files" RESET GRAY
                   " (check write permissions in the current directory)\n" RESET);
    }

    printf(GRAY DIM
           "\n  Tip: for command-line flags & performance tips, see the README\n" RESET);
    sep(1, 80);

    col_end();
    mem_free(buf_a, buf_size); mem_free(buf_b_base, buf_size + COPY_DST_SHIFT);
    lat_block_free();
    return 0;
}

/* ─── main ───────────────────────────────────────────────────────── */

/* -h/--help: the options in brief; misc/Details.md has them with examples
 * and must be changed together with this list. */
static void print_usage(void) {
    printf("RAMmler " RAMMLER_VERSION " - RAM Bandwidth & Latency Benchmark\n"
           "\n"
           "Usage: RAMmler [options] [MiB]\n"
           "\n"
           "  MiB                 largest buffer size in MiB, e.g. 1024 (default 2048)\n"
           "  -s, --set <set>     pre-select a test set, the menu still shows:\n"
           "                      bench seq rnd lat dram sum sum5 loadlat rwmix chains\n"
           "  -y, --yes           skip the menu, run the set once and exit\n"
           "  -t, --threads <n>   fixed thread count instead of auto-detection\n"
           "  -fast, --fast       0.5 s instead of 1.5 s per test (unofficial score)\n"
           "  --avx2              AVX2 sequential kernels even on CPUs with AVX-512\n"
           "  --nolog             do not write CSV log files\n"
           "  --nopin             do not pin worker threads to cores\n"
           "  -h, --help          show this list and exit\n"
           "\n"
           "Details and examples: misc/Details.md, section Command-Line Options\n"
           "(https://github.com/Jaffech/RAMmler).\n");
}

/* A command-line number: the WHOLE argument a decimal integer in
 * [1, max], else 0 - atoi() took "512abc" as 512 and "--help" as 0. */
static long arg_count(const char *s, long max) {
    char *end;
    errno = 0;
    long v = strtol(s, &end, 10);
    if (end == s || *end != '\0' || errno != 0 || v < 1 || v > max) return 0;
    return v;
}

/* Bad command line: message on stderr, hint to --help. The caller
 * returns 1. */
static void arg_error(const char *what, const char *arg) {
    fprintf(stderr, "%s '%s'. Run with --help for the options.\n", what, arg);
#ifdef _WIN32
    win_pause_exit();
#endif
}

int main(int argc, char *argv[]) {
#ifdef _WIN32
    enable_ansi_console();
    raise_process_priority();
#endif
    /* Default follows the largest test size (2 GiB instead of 4 GiB
     * since v6.1) - a higher limit would only show a bigger number in
     * the system block without any test size making use of it. */
    size_t  max_mb          = 2048;
    int     fast            = 0;
    int     skip_menu       = 0;
    int     threads_override = 0;
    /* CSV logging is the default behavior - --nolog for runs that
     * shouldn't leave anything on the filesystem (read-only directory,
     * repeated script runs, someone else's machine). */
    int     write_logs      = 1;
    /* --avx2: keep the AVX2 sequential kernels on a CPU with AVX-512,
     * for comparisons at the same width (see seq_kernels_use()). */
    int     force_avx2      = 0;
    TestSet set             = SET_BENCH;
    for (int i = 1; i < argc; i++) {
        int needs_value = strcmp(argv[i], "-t") == 0 || strcmp(argv[i], "--threads") == 0
                       || strcmp(argv[i], "-s") == 0 || strcmp(argv[i], "--set") == 0;
        if (needs_value && i + 1 >= argc) {
            arg_error("Missing value after", argv[i]);
            return 1;
        }
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            print_usage();
            return 0;
        }
        else if (strcmp(argv[i], "-fast") == 0 || strcmp(argv[i], "--fast") == 0)
            fast = 1;
        else if (strcmp(argv[i], "--nolog") == 0)
            write_logs = 0;
        else if (strcmp(argv[i], "--nopin") == 0)
            g_nopin = 1;
        else if (strcmp(argv[i], "--avx2") == 0)
            force_avx2 = 1;
        else if (strcmp(argv[i], "-y") == 0 || strcmp(argv[i], "--yes") == 0)
            skip_menu = 1;
        else if (strcmp(argv[i], "-t") == 0 || strcmp(argv[i], "--threads") == 0) {
            /* Above MAX_THREADS is clamped below, as for auto-detection. */
            threads_override = (int)arg_count(argv[++i], 1L << 20);
            if (threads_override == 0) {
                arg_error("Invalid thread count", argv[i]);
                return 1;
            }
        }
        else if (strcmp(argv[i], "-s") == 0 || strcmp(argv[i], "--set") == 0) {
            const char *s = argv[++i];
            if      (strcmp(s, "bench") == 0) set = SET_BENCH;
            else if (strcmp(s, "seq")  == 0) set = SET_SEQ;
            else if (strcmp(s, "rnd")  == 0) set = SET_RND;
            else if (strcmp(s, "lat")  == 0) set = SET_LAT;
            else if (strcmp(s, "dram") == 0) set = SET_DRAM;
            else if (strcmp(s, "sum")  == 0) set = SET_SUM;
            else if (strcmp(s, "sum5") == 0) set = SET_SUM5;
            else if (strcmp(s, "loadlat") == 0) set = SET_LOADLAT;
            else if (strcmp(s, "rwmix")   == 0) set = SET_RWMIX;
            else if (strcmp(s, "chains")  == 0) set = SET_CHAINS;
            else {
                arg_error("Unknown test set", s);
                return 1;
            }
        }
        else if (argv[i][0] == '-') {
            arg_error("Unknown option", argv[i]);
            return 1;
        }
        else {
            /* Up to 1 TiB; the sizes stop at 2 GiB anyway. */
            max_mb = (size_t)arg_count(argv[i], 1L << 20);
            if (max_mb == 0) {
                arg_error("Not a buffer size in MiB:", argv[i]);
                return 1;
            }
        }
    }
    if (fast) BENCH_SEC = 0.5;
#ifdef _WIN32
    /* Before any buffer and before the menu, whose redraw would clear
     * the prompt. */
    win_lock_pages_setup(!skip_menu);
#endif
    /* Before the system block, which shows the selected width. */
    seq_kernels_detect();
    seq_kernels_use(!force_avx2);
    /* No more srand(): since 0.7.0 both the latency chain and the
     * random pointer chains use splitmix64 with a fixed, local seed.
     * This keeps the permutations reproducible across runs (regression
     * comparisons remain possible), but independent of global libc
     * state and thread-safe - several workers build their chains at
     * the same time. */

    /* Core count: -t/--threads override, otherwise automatic
     * detection. Upper bound of 256 as a safety net against the
     * VLA-based thread arrays in run_*_mt() in case of accidental
     * bad input. */
    int threads = (threads_override > 0) ? threads_override : detect_core_count();
    if (threads < 1)   threads = 1;
    if (threads > MAX_THREADS) threads = MAX_THREADS;
    int threads_manual = (threads_override > 0);

    size_t max_size = 0;
    for (int i = 0; i < N_SIZES; i++)
        if (TEST_SIZES[i] <= max_mb*MB && TEST_SIZES[i] > max_size)
            max_size = TEST_SIZES[i];

    if (max_size == 0) {
        fprintf(stderr,"No valid test range.\n");
#ifdef _WIN32
        win_pause_exit();
#endif
        return 1;
    }

    CacheInfo cache = detect_cache_sizes();
    /* Topology is determined BEFORE any measurement: it dictates the
     * thread count of the private levels, the core assignment of all
     * workers, and the L3 domain split. With incomplete detection
     * (topo.valid == 0), everything falls back to "one core per
     * thread, one domain", matching behavior up to v6.1 - the system
     * block reports that. */
    Topology  topo  = detect_topology(&cache, detect_core_count());

    /* DRAM points of the summary: a multiple of the L3 size instead of
     * simply "the largest available test size". This gives different
     * L3 sizes (e.g. 96 MiB on the 9800X3D vs. 16 MiB on the 8700F) a
     * proportionally comparable measurement point. Bandwidth and
     * latency use different multiples since 0.9.0 - see DRAM_BW_X_L3. */
    /* The reference size is the AGGREGATE L3 amount, not the largest
     * single domain: on multi-CCD CPUs, a shared buffer spreads across
     * all CCDs, so the sum of all L3 caches is available as a safety
     * net. On the 9950X3D (96 + 32 MiB), a reference to 96 MiB alone
     * gave each CCD too little overshoot - DRAM SeqRead came in above
     * the theoretical maximum of the memory, so it was demonstrably
     * still partly cache-resident. */
    size_t dram_target = cache.l3_total * DRAM_BW_X_L3;
    if (dram_target > max_size) dram_target = max_size;
    int dram_valid = (dram_target > cache.l3_total);
    /* Both points are capped by the same limit and compared against the
     * same L3 total, so they are valid or invalid together. */
    size_t lat_dram = cache.l3_total * DRAM_LAT_X_L3;
    if (lat_dram > max_size) lat_dram = max_size;

    /* The latency core's own view of the cache levels. Latency runs on
     * ONE core, so its L1 and L2 points are sized at 75% of THAT core's
     * caches - on a hybrid CPU the bandwidth rows are sized against the
     * smallest ones in the system (all cores work at once there), which
     * would fill a P-core's L2 to barely 38%. On homogeneous CPUs the
     * two views are identical. */
    CacheInfo lat_cache = cache;
    if (topo.lat_core >= 0) {
        size_t c1 = topo.core_l1[topo.lat_core], c2 = topo.core_l2[topo.lat_core];
        if (c1 > 0 && c2 > c1 && cache.l3 > c2) {
            lat_cache.l1 = c1;
            lat_cache.l2 = c2;
        }
    }
    size_t lat_sz[SUM_ROWS] = {
        level_target(lat_cache.l1), level_target(lat_cache.l2),
        l3_target_max(&cache, &topo), lat_dram, 0
    };

    /* Menu vs. scripted operation: -y skips the interactive menu and
     * starts directly with the test set chosen via -s (or SET_BENCH by
     * default, entry [1] like in the menu) - e.g. "-y -s rnd" for a fully automated Random Test run
     * with no interaction - and exits after that single run. Without
     * -y, the program returns to the menu after every run, once the
     * user has confirmed with Enter (wait_return_to_menu()), so test
     * set and thread count can be changed for the next run without a
     * restart. menu_loop() decides both the set and whether to start at
     * all; EOF (e.g. Ctrl+D) in the menu or at the return prompt exits
     * cleanly with no buffer held - besides closing the window the only
     * way out, since a dedicated Exit menu item was removed in 0.7.6.
     * Since menu_loop() draws the header+sysinfo itself, they're
     * printed manually here in scripted mode (-y) - otherwise automated
     * runs would have no hardware context in the output at all. */
    int hw_threads = detect_core_count();
    if (hw_threads < 1) hw_threads = 1;
    for (;;) {
        /* Every pass starts from a clean page-mode state, so the menu
         * shows "pending" again and the next run is rated on its own
         * buffers alone. */
        page_state_reset();
        if (skip_menu) {
            print_header();
            print_sysinfo(max_mb, &cache, threads, threads_manual, &topo, 1);
            print_testsettings(set);
            printf("\n");
        } else {
            if (!menu_loop(max_mb, &cache, &topo, &threads, &threads_manual, hw_threads, &set))
                break;                              /* EOF */
            printf("\n");
        }

        int rc = run_test(set, &cache, &lat_cache, &topo, threads, threads_manual,
                          max_mb, max_size, write_logs,
                          dram_target, dram_valid, lat_dram, lat_sz);
        /* -y stays a single run with the exit code of that run -
         * scripts must not end up waiting in a menu. */
        if (skip_menu) {
#ifdef _WIN32
            win_pause_exit();
#endif
            return rc;
        }
        if (!wait_return_to_menu(set == SET_BENCH)) break;   /* EOF */
    }
#ifdef _WIN32
    win_pause_exit();
#endif
    return 0;
}

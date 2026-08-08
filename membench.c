/*
 * membench v2.0 - RAM Bandwidth & Latency Benchmark
 * Sequential + Random x Read / Write / Copy ueber alle Testgroessen
 * Kompilierung: gcc -O3 -march=native -o membench membench.c -lm
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <time.h>
#include <math.h>
#include <unistd.h>
#include <sys/utsname.h>

/* ─── Konfiguration ──────────────────────────────────────────────── */
#define BENCH_SEC_DEFAULT  1.5
static double BENCH_SEC = 1.5;
#define KB              (1024ULL)
#define MB              (1024ULL * 1024ULL)
#define GB              (1024ULL * 1024ULL * 1024ULL)

static const size_t TEST_SIZES[] = {
    256*KB, 512*KB,
    1*MB, 2*MB, 4*MB, 8*MB, 16*MB, 32*MB, 64*MB,
    128*MB, 256*MB, 512*MB,
    1*GB, 2*GB, 4*GB
};
#define N_SIZES  (int)(sizeof(TEST_SIZES)/sizeof(TEST_SIZES[0]))

static const size_t LAT_SIZES[] = {
    256*KB, 512*KB,
    1*MB, 2*MB, 4*MB, 6*MB, 8*MB, 12*MB, 16*MB,
    24*MB, 32*MB, 48*MB, 64*MB
};
#define N_LAT  (int)(sizeof(LAT_SIZES)/sizeof(LAT_SIZES[0]))

#define RAND_BLOCK      64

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

/* ─── Ergebnisstruktur ───────────────────────────────────────────── */
typedef struct {
    double seq_read;
    double seq_write;
    double seq_copy;
    double rnd_read;
    double rnd_write;
    double rnd_copy;
} BWRow;

/* ─── Timer ──────────────────────────────────────────────────────── */
static inline uint64_t ns_now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + ts.tv_nsec;
}

/* ─── Separator ──────────────────────────────────────────────────── */
static void sep(int style, int w) {
    const char *seg = (style == 1) ? "\xe2\x95\x90" : "\xe2\x94\x80";
    printf(GRAY);
    for (int i = 0; i < w; i++) fputs(seg, stdout);
    printf(RESET "\n");
}

/* ─── Zufalls-Index-Tabelle ──────────────────────────────────────── */
#define RAND_TABLE_MAX  (64*MB)
static size_t  *g_rand_table   = NULL;
static size_t   g_rand_table_n = 0;

static void build_rand_table(size_t size) {
    size_t tsize = size < RAND_TABLE_MAX ? size : RAND_TABLE_MAX;
    size_t n = tsize / RAND_BLOCK;
    if (n == g_rand_table_n) return;
    free(g_rand_table);
    g_rand_table = (size_t *)malloc(n * sizeof(size_t));
    if (!g_rand_table) { g_rand_table_n = 0; return; }
    for (size_t i = 0; i < n; i++) g_rand_table[i] = i * RAND_BLOCK;
    for (size_t i = n - 1; i > 0; i--) {
        size_t j = ((size_t)rand() << 15 ^ (size_t)rand()) % (i + 1);
        size_t tmp = g_rand_table[i]; g_rand_table[i] = g_rand_table[j]; g_rand_table[j] = tmp;
    }
    g_rand_table_n = n;
}

/* ─── Sequential Benchmarks ──────────────────────────────────────── */

static double seq_read_bench(const char *buf, size_t size) {
    uint64_t total = 0; double elapsed = 0.0; volatile uint64_t sink = 0;
    while (elapsed < BENCH_SEC) {
        uint64_t t0 = ns_now();
        const uint64_t *p = (const uint64_t *)buf; uint64_t acc = 0;
        size_t n = size / sizeof(uint64_t);
        for (size_t i = 0; i < n; i += 8)
            acc ^= p[i]^p[i+1]^p[i+2]^p[i+3]^p[i+4]^p[i+5]^p[i+6]^p[i+7];
        sink ^= acc; elapsed += (ns_now()-t0)/1e9; total += size;
    }
    (void)sink; return (double)total / elapsed / 1e9;
}

static double seq_write_bench(char *buf, size_t size) {
    uint64_t total = 0; double elapsed = 0.0;
    while (elapsed < BENCH_SEC) {
        uint64_t t0 = ns_now(); memset(buf, 0xAB, size);
        elapsed += (ns_now()-t0)/1e9; total += size;
    }
    return (double)total / elapsed / 1e9;
}

static double seq_copy_bench(char *dst, const char *src, size_t size) {
    uint64_t total = 0; double elapsed = 0.0;
    while (elapsed < BENCH_SEC) {
        uint64_t t0 = ns_now(); memcpy(dst, src, size);
        elapsed += (ns_now()-t0)/1e9; total += size;
    }
    return (double)total / elapsed / 1e9;
}

/* ─── Random Benchmarks ──────────────────────────────────────────── */

static double rnd_read_bench(const char *buf, size_t size) {
    build_rand_table(size);
    size_t n = g_rand_table_n; if (!n) return 0.0;
    volatile uint64_t sink = 0; uint64_t iters = 0;
    uint64_t t0 = ns_now(), deadline = t0 + (uint64_t)(BENCH_SEC*1e9);
    while (ns_now() < deadline) {
        for (size_t i = 0; i < n; i++) {
            size_t off = g_rand_table[i] % size;
            sink ^= *(const volatile uint64_t *)(buf + off);
        }
        iters += n;
    }
    uint64_t t1 = ns_now(); (void)sink;
    return (double)iters * RAND_BLOCK / ((t1-t0)/1e9) / 1e9;
}

static double rnd_write_bench(char *buf, size_t size) {
    build_rand_table(size);
    size_t n = g_rand_table_n; if (!n) return 0.0;
    uint64_t iters = 0;
    uint64_t t0 = ns_now(), deadline = t0 + (uint64_t)(BENCH_SEC*1e9);
    while (ns_now() < deadline) {
        for (size_t i = 0; i < n; i++) {
            size_t off = g_rand_table[i] % size;
            *(volatile uint64_t *)(buf + off) = (uint64_t)i;
        }
        iters += n;
    }
    uint64_t t1 = ns_now();
    return (double)iters * RAND_BLOCK / ((t1-t0)/1e9) / 1e9;
}

static double rnd_copy_bench(char *dst, const char *src, size_t size) {
    build_rand_table(size);
    size_t n = g_rand_table_n; if (!n) return 0.0;
    volatile uint64_t sink = 0; uint64_t iters = 0;
    uint64_t t0 = ns_now(), deadline = t0 + (uint64_t)(BENCH_SEC*1e9);
    while (ns_now() < deadline) {
        for (size_t i = 0; i < n; i++) {
            size_t off = g_rand_table[i] % size;
            *(volatile uint64_t *)(dst+off) = *(const volatile uint64_t *)(src+off);
        }
        iters += n;
    }
    uint64_t t1 = ns_now(); (void)sink;
    return (double)iters * RAND_BLOCK / ((t1-t0)/1e9) / 1e9;
}

/* ─── Latenz (Pointer Chasing) ───────────────────────────────────── */

static double bench_latency(size_t size_bytes) {
    size_t n = size_bytes / sizeof(size_t);
    size_t *buf = (size_t *)malloc(size_bytes);
    if (!buf) return -1.0;
    for (size_t i = 0; i < n; i++) buf[i] = i;
    for (size_t i = n-1; i > 0; i--) {
        size_t j = ((size_t)rand()<<15^(size_t)rand()) % (i+1);
        size_t tmp = buf[i]; buf[i] = buf[j]; buf[j] = tmp;
    }
    size_t *chain = (size_t *)malloc(size_bytes);
    if (!chain) { free(buf); return -1.0; }
    for (size_t i = 0; i < n-1; i++) chain[buf[i]] = buf[i+1];
    chain[buf[n-1]] = buf[0]; free(buf);
    volatile size_t pos = 0;
    for (size_t i = 0; i < n; i++) pos = chain[pos];
    uint64_t iters = 0;
    uint64_t t0 = ns_now(), deadline = t0 + (uint64_t)(BENCH_SEC*1e9);
    pos = 0;
    while (ns_now() < deadline) {
        for (size_t i = 0; i < 512; i++) pos = chain[pos];
        iters += 512;
    }
    uint64_t t1 = ns_now(); (void)pos; free(chain);
    return (double)(t1-t0) / (double)iters;
}

/* ─── Ausgabe-Helfer ─────────────────────────────────────────────── */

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

static const char *bw_color(double bw, double max, int ch) {
    double pct = (max > 0) ? bw/max : 0;
    if (pct > 0.65) { if (ch==0) return GREEN; if (ch==1) return BLUE; return MAGENTA; }
    if (pct > 0.25) { if (ch==0) return CYAN;  if (ch==1) return TEAL; return ORANGE;  }
    if (pct > 0.05) return YELLOW;
    return GRAY;
}

static void print_header(void) {
    sep(1, 80);
    printf(BOLD CYAN
        "  membench v2.0" RESET "  -  RAM Bandwidth & Latency Benchmark\n"
        GRAY "  Sequential & Random  |  Read / Write / Copy  |  256 KiB --> 4 GiB\n" RESET);
    sep(1, 80);
}

static void print_sysinfo(size_t max_mb) {
    struct utsname u; uname(&u);
    printf(BOLD WHITE "  System\n" RESET);
    printf(GRAY "  +- " RESET "Kernel      " CYAN "%s %s\n" RESET, u.sysname, u.release);
    printf(GRAY "  +- " RESET "Hostname    " CYAN "%s\n"    RESET, u.nodename);
    printf(GRAY "  `- " RESET "Max. Alloc  " CYAN "%zu MiB\n\n" RESET, max_mb);
}

static void print_bw_section(const char *title, BWRow *rows,
                              double max_bw, int show_seq) {
    sep(0, 80);
    printf(BOLD WHITE "  %s\n" RESET, title);
    sep(0, 80);
    printf(GRAY "  %-9s  " RESET
           BOLD GREEN  "%-13s" RESET
           BOLD BLUE   "%-13s" RESET
           BOLD MAGENTA"%-13s" RESET
           GRAY "Read-Bar\n" RESET,
           "Size", "Read  GB/s", "Write GB/s", "Copy  GB/s");
    sep(0, 80);

    for (int i = 0; i < N_SIZES; i++) {
        if (rows[i].seq_read < 0) continue;
        char szlbl[16]; fmt_size(szlbl, TEST_SIZES[i]);
        double r = show_seq ? rows[i].seq_read  : rows[i].rnd_read;
        double w = show_seq ? rows[i].seq_write : rows[i].rnd_write;
        double c = show_seq ? rows[i].seq_copy  : rows[i].rnd_copy;
        const char *cr = bw_color(r,max_bw,0);
        const char *cw = bw_color(w,max_bw,1);
        const char *cc = bw_color(c,max_bw,2);
        printf("  " GRAY "%-9s" RESET "  ", szlbl);
        printf("%s%8.3f     " RESET, cr, r);
        printf("%s%8.3f     " RESET, cw, w);
        printf("%s%8.3f     " RESET, cc, c);
        bar(r, max_bw, 11, cr);
        printf("\n");
    }
}

static void print_latency(void) {
    const char *lat_labels[] = {
        "256 KiB","512 KiB",
        "  1 MiB","  2 MiB","  4 MiB","  6 MiB","  8 MiB"," 12 MiB"," 16 MiB",
        " 24 MiB"," 32 MiB"," 48 MiB"," 64 MiB"
    };
    double lats[N_LAT]; double max_lat = 0;
    for (int i = 0; i < N_LAT; i++) {
        printf(GRAY "  Latenz %-8s...    " RESET "\r", lat_labels[i]);
        fflush(stdout);
        lats[i] = bench_latency(LAT_SIZES[i]);
        if (lats[i] > max_lat) max_lat = lats[i];
    }
    sep(0, 80);
    printf(BOLD WHITE "  Latenz-Kurve  " GRAY "(Pointer Chasing)\n" RESET);
    sep(0, 80);
    for (int i = 0; i < N_LAT; i++) {
        double lat = lats[i];
        const char *color =
            lat <  5  ? GREEN  :
            lat < 12  ? CYAN   :
            lat < 40  ? YELLOW :
            lat < 100 ? ORANGE : RED;
        printf("  " GRAY "%s" RESET "  %s%7.1f ns" RESET "  ", lat_labels[i], color, lat);
        bar(lat, max_lat, 32, color);
        printf("\n");
    }
    printf("\n  " GRAY
           GREEN  " # " RESET "L1/L2  "
           CYAN   " # " RESET "L3     "
           YELLOW " # " RESET "LLC    "
           ORANGE " # " RESET "DRAM   "
           RED    " # " RESET "DRAM far\n");
}

/* ─── Fortschritt ────────────────────────────────────────────────── */
static int g_total, g_done;
static void progress(const char *mode, const char *op, const char *szlbl) {
    g_done++;
    printf(GRAY "  [%2d/%2d]  %-12s  %-8s  %-9s...    " RESET "\r",
           g_done, g_total, mode, op, szlbl);
    fflush(stdout);
}

/* ─── main ───────────────────────────────────────────────────────── */

int main(int argc, char *argv[]) {
    size_t max_mb = 4096;
    int    fast   = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-fast") == 0 || strcmp(argv[i], "--fast") == 0)
            fast = 1;
        else
            max_mb = (size_t)atoi(argv[i]);
    }
    if (fast) BENCH_SEC = 0.5;
    srand((unsigned)time(NULL));

    size_t max_size = 0;
    for (int i = 0; i < N_SIZES; i++)
        if (TEST_SIZES[i] <= max_mb*MB && TEST_SIZES[i] > max_size)
            max_size = TEST_SIZES[i];

    if (max_size == 0) { fprintf(stderr,"Kein gueltiger Testbereich.\n"); return 1; }

    char *buf_a = (char *)malloc(max_size);
    char *buf_b = (char *)malloc(max_size);
    if (!buf_a || !buf_b) {
        fprintf(stderr,"Allokation fehlgeschlagen (%zu MiB).\n"
                "Kleinere Grenze: ./membench <MiB>\n", max_mb);
        free(buf_a); free(buf_b); return 1;
    }
    memset(buf_a, 0xAA, max_size);
    memset(buf_b, 0x55, max_size);

    print_header();
    print_sysinfo(max_mb);

    int n_valid = 0;
    for (int i = 0; i < N_SIZES; i++)
        if (TEST_SIZES[i] <= max_mb*MB) n_valid++;

    g_total = n_valid * 6 + N_LAT;
    g_done  = 0;

    BWRow rows[N_SIZES];
    double gmax_seq = 0, gmax_rnd = 0;

    for (int i = 0; i < N_SIZES; i++) {
        size_t sz = TEST_SIZES[i];
        rows[i].seq_read = -1;
        if (sz > max_mb*MB) continue;
        char szlbl[16]; fmt_size(szlbl, sz);

        progress("Sequential","Read",  szlbl); rows[i].seq_read  = seq_read_bench (buf_a, sz);
        progress("Sequential","Write", szlbl); rows[i].seq_write = seq_write_bench(buf_a, sz);
        progress("Sequential","Copy",  szlbl); rows[i].seq_copy  = seq_copy_bench (buf_b, buf_a, sz);
        progress("Random",    "Read",  szlbl); rows[i].rnd_read  = rnd_read_bench (buf_a, sz);
        progress("Random",    "Write", szlbl); rows[i].rnd_write = rnd_write_bench(buf_a, sz);
        progress("Random",    "Copy",  szlbl); rows[i].rnd_copy  = rnd_copy_bench (buf_b, buf_a, sz);

        double sv[] = {rows[i].seq_read, rows[i].seq_write, rows[i].seq_copy};
        double rv[] = {rows[i].rnd_read, rows[i].rnd_write, rows[i].rnd_copy};
        for (int j=0;j<3;j++) {
            if (sv[j] > gmax_seq) gmax_seq = sv[j];
            if (rv[j] > gmax_rnd) gmax_rnd = rv[j];
        }
    }

    printf("\033[2K\r");

    print_bw_section("Sequentielle Bandbreite  (full-stream)", rows, gmax_seq, 1);
    print_bw_section("Random-Bandbreite  (64-Byte Cache-Line Zugriffe)", rows, gmax_rnd, 0);
    print_latency();

    /* Zusammenfassung */
    sep(1, 80);
    printf(BOLD WHITE "  Zusammenfassung\n" RESET);
    sep(0, 80);

    double pk_sr=0,pk_sw=0,pk_sc=0,pk_rr=0,pk_rw=0,pk_rc=0;
    for (int i=0;i<N_SIZES;i++) {
        if (rows[i].seq_read < 0) continue;
        if (rows[i].seq_read  > pk_sr) pk_sr = rows[i].seq_read;
        if (rows[i].seq_write > pk_sw) pk_sw = rows[i].seq_write;
        if (rows[i].seq_copy  > pk_sc) pk_sc = rows[i].seq_copy;
        if (rows[i].rnd_read  > pk_rr) pk_rr = rows[i].rnd_read;
        if (rows[i].rnd_write > pk_rw) pk_rw = rows[i].rnd_write;
        if (rows[i].rnd_copy  > pk_rc) pk_rc = rows[i].rnd_copy;
    }

    printf("  " GRAY "%-24s" RESET
           "  " GREEN  "%9.3f GB/s" RESET
           "  " BLUE   "%9.3f GB/s" RESET
           "  " MAGENTA"%9.3f GB/s\n" RESET,
           "Peak Sequential:", pk_sr, pk_sw, pk_sc);
    printf("  " GRAY "%-24s" RESET
           "  " CYAN   "%9.3f GB/s" RESET
           "  " TEAL   "%9.3f GB/s" RESET
           "  " ORANGE "%9.3f GB/s\n" RESET,
           "Peak Random:", pk_rr, pk_rw, pk_rc);

    printf("\n" GRAY DIM
           "  Tipp: root + Performance-Governor fuer praezisere Werte\n"
           "        sudo taskset -c 0 ./membench\n"
           "        ./membench -fast         -- schneller Durchlauf (0.5s/Test)\n"
           "        ./membench 2048          -- max 2 GiB Buffer\n" RESET);
    sep(1, 80);

    free(g_rand_table); free(buf_a); free(buf_b);
    return 0;
}

/*
 * RAMmler v6.1 - RAM Bandwidth & Latency Benchmark
 * Sequential + Random x Read / Write / Copy ueber alle Testgroessen
 * Kompilierung Linux:   gcc -O3 -march=x86-64-v3 -o RAMmler RAMmler.c -lm -lpthread
 * Kompilierung Windows: x86_64-w64-mingw32-gcc -O3 -march=x86-64-v3 -static \
 *                         -o RAMmler.exe RAMmler.c -lm -ladvapi32
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <time.h>
#include <math.h>
#include <errno.h>
#include <sys/stat.h>   /* mkdir()/_mkdir() fuer die CSV-Log-Verzeichnisse */
#include <immintrin.h>
#include <pthread.h>

#ifdef _WIN32
  #define WIN32_LEAN_AND_MEAN
  #include <windows.h>
  #include <malloc.h>   /* alloca() liegt unter MinGW hier statt in alloca.h */
  #include <direct.h>   /* _mkdir() - MinGW kennt kein mkdir(path, mode) */
#else
  #include <unistd.h>
  #include <sys/utsname.h>
  #include <dirent.h>
  #include <sched.h>   /* cpu_set_t / sched_setaffinity fuer das Latenz-Pinning */
#endif

/* ─── Konfiguration ──────────────────────────────────────────────── */
#define BENCH_SEC_DEFAULT  1.5
static double BENCH_SEC = 1.5;
#define KB              (1024ULL)
#define MB              (1024ULL * 1024ULL)
#define GB              (1024ULL * 1024ULL * 1024ULL)

/* ─── CSV-Protokollierung (seit v6.1) ────────────────────────────────
 * Zwei Verzeichnisse relativ zum Arbeitsverzeichnis: die Zusammenfassung
 * getrennt von der vollstaendigen Messreihe, damit der Kurzvergleich
 * mehrerer Laeufe/Rechner nicht jedes Mal aus einer 50-zeiligen Datei
 * herausgesucht werden muss.
 * Trennzeichen ';' mit Dezimal-KOMMA - das ist die Kombination, die
 * Excel/LibreOffice bei deutscher Gebietsschema-Einstellung ohne
 * Import-Dialog direkt als Zahlen einliest. Bei Punkt-Dezimaltrennung
 * kaemen dieselben Spalten dort als Text an und liessen sich weder
 * sortieren noch diagrammieren. */
#define LOG_DIR_SUMMARY   "summary_logs"
#define LOG_DIR_COMPLETE  "complete_logs"

/* 4/8 KiB bewusst entfernt - keine aktuelle (>2019) Desktop-/Mobile-/
 * Server-CPU hat mehr einen L1-Cache dieser Groesse, typisch sind heute
 * >= 16 KiB (z.B. 32-48 KiB bei Zen4/5, 48 KiB bei aktuellen Intel
 * P-Cores). 48 KiB (haeufige L1-Obergrenze, u.a. 9800X3D) und 96 MiB
 * (9800X3D V-Cache-Groesse) zusaetzlich als eigene Messpunkte ergaenzt.
 *
 * 4 GiB seit v6.1 entfernt: der Punkt liegt bei jeder bekannten
 * Zielhardware weit jenseits des groessten L3 (aktuell max. 128 MiB
 * aggregiert) und damit im selben DRAM-Plateau wie 1 und 2 GiB - er
 * liefert also keinen zusaetzlichen Erkenntniswert, kostet aber
 * ueberproportional Zeit (Fisher-Yates-Setup der Latenzkette,
 * Puffer-Initialisierung) und 8 GiB Allokation fuer buf_a+buf_b. Der
 * DRAM-Punkt der Zusammenfassung haengt ohnehin an 8x l3_total, nicht
 * an der groessten Testgroesse. */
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

/* (Random-Zugriffe nutzen xorshift64-PRNG direkt, keine Tabelle) */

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
/* valid zeigt explizit an, ob diese Testgroesse ueberhaupt gemessen
 * wurde - bisher wurde stattdessen seq_read < 0 als impliziter Marker
 * missbraucht. Seit es auswaehlbare Test-Sets gibt (Sequential Only,
 * Random Only, Latency Only) reicht das nicht mehr: im Random-Only-Modus
 * z.B. wird seq_read nie geschrieben, seq_read<0 waere dann fuer JEDE
 * Zeile wahr, obwohl die Random-Werte korrekt vorliegen - die komplette
 * Random-Tabelle und Zusammenfassung waeren faelschlich leer. */
typedef struct {
    int    valid;
    double seq_read;
    double seq_write;
    double seq_copy;
    double rnd_read;
    double rnd_write;
    double rnd_copy;
} BWRow;

/* Eine Zeile der Zusammenfassung (L1/L2/L3/DRAM). Seit v6.1 auf
 * Dateiebene statt lokal in main(), weil der CSV-Export sie als
 * Parametertyp braucht - inhaltlich unveraendert.
 * size ist bei priv=1 die Groesse JE THREAD (privater Puffer), bei
 * priv=0 die Gesamtgroesse des geteilten Puffers. */
typedef struct {
    BWRow  bw;
    double lat;
    size_t size;
    int    threads;   /* tatsaechlich verwendete Threads */
    int    priv;      /* 1 = privater Puffer je Thread */
    int    valid;
} SumRow;

/* ─── Cache-Groessen-Erkennung ──────────────────────────────────────
 * Nutzt sysconf() (glibc/Linux-Erweiterung), um L1/L2/L3-Groessen
 * zur Laufzeit zu ermitteln. Fallback auf typische Desktop-Werte,
 * falls das System nichts liefert (z.B. in manchen Containern). */
/* l3_min haelt zusaetzlich den KLEINSTEN gefundenen L3-Wert - bei
 * homogenen CPUs identisch zu l3, bei heterogenen 3D-V-Cache-Designs
 * (9950X3D: CCD0 96 MiB, CCD1 32 MiB) verschieden. Nur wenn beide
 * Werte auseinanderlaufen, ist die CPU heterogen und die Anzeige/das
 * Pinning muessen das beruecksichtigen.
 * l3_cpu / l3_mask zeigen auf die Kerne, die zum GROESSTEN L3 gehoeren -
 * ohne diese Information kann zwar die richtige Groesse gemeldet, aber
 * nicht auf dem passenden Kern gemessen werden (siehe lat_pin_begin()). */
typedef struct {
    size_t l1, l2, l3;
    size_t l3_min;
    size_t l3_total;   /* Summe ALLER L3-Domains (Mehr-CCD-CPUs) */
#ifdef _WIN32
    ULONG_PTR l3_mask;   /* ProcessorMask der groessten L3-Domain, 0 = unbekannt */
#else
    int       l3_cpu;    /* eine CPU-Nummer aus der groessten L3-Domain, -1 = unbekannt */
#endif
} CacheInfo;

#ifdef _WIN32
/* Windows kennt kein sysconf(_SC_LEVELx_CACHE_SIZE) - GetLogicalProcessorInformation()
 * (seit XP SP3/Vista verfuegbar, kein Extra-Link noetig) liefert stattdessen ein Array
 * von SYSTEM_LOGICAL_PROCESSOR_INFORMATION-Eintraegen, darunter je ein CACHE_DESCRIPTOR
 * pro Cache-Level/Core. Zwei-Schritt-Muster: erster Aufruf mit NULL-Buffer liefert die
 * benoetigte Groesse, da die Eintragsanzahl von der CPU-Topologie abhaengt. Fuer L1 wird
 * gezielt CacheData (nicht CacheInstruction) gefiltert, damit der Daten-Cache und nicht
 * der separate Instruktions-Cache gemessen wird - Linux' _SC_LEVEL1_DCACHE_SIZE macht
 * exakt dieselbe Unterscheidung.
 * Je Level wird der GROESSTE gefundene Wert genommen, nicht einfach der erste Treffer -
 * bei heterogenen Cache-Designs (3D-V-Cache-CPUs mit mehreren CCDs, von denen nur eines
 * den vergroesserten L3 traegt, z.B. 9950X3D: CCD0 96 MiB, CCD1 32 MiB) haengt der erste
 * Treffer sonst von der - fuer uns nicht kontrollierbaren - Reihenfolge der von Windows
 * gelieferten Liste ab und koennte faelschlich den kleineren CCD-Wert liefern. */
static CacheInfo detect_cache_sizes(void) {
    CacheInfo c;
    c.l1 = 48*KB; c.l2 = 1*MB; c.l3 = 32*MB; /* Fallback, falls API nichts liefert */
    c.l3_min = 0; c.l3_mask = 0; c.l3_total = 0;

    DWORD len = 0;
    GetLogicalProcessorInformation(NULL, &len);
    if (len > 0) {
        SYSTEM_LOGICAL_PROCESSOR_INFORMATION *buf =
            (SYSTEM_LOGICAL_PROCESSOR_INFORMATION *)malloc(len);
        if (buf) {
            if (GetLogicalProcessorInformation(buf, &len)) {
                DWORD count = len / sizeof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION);
                int have_l1 = 0, have_l2 = 0, have_l3 = 0;
                for (DWORD i = 0; i < count; i++) {
                    if (buf[i].Relationship != RelationCache) continue;
                    CACHE_DESCRIPTOR *cache = &buf[i].Cache;
                    if (cache->Level == 1 && cache->Type == CacheData) {
                        if (!have_l1 || cache->Size > c.l1) c.l1 = cache->Size;
                        have_l1 = 1;
                    } else if (cache->Level == 2) {
                        if (!have_l2 || cache->Size > c.l2) c.l2 = cache->Size;
                        have_l2 = 1;
                    } else if (cache->Level == 3) {
                        /* ProcessorMask des Eintrags mitnehmen, sobald ein
                         * neuer Groesstwert gefunden wird - genau diese
                         * Kerne sehen den grossen L3. */
                        if (!have_l3 || cache->Size > c.l3) {
                            c.l3      = cache->Size;
                            c.l3_mask = buf[i].ProcessorMask;
                        }
                        if (!have_l3 || cache->Size < c.l3_min) c.l3_min = cache->Size;
                        /* GetLogicalProcessorInformation liefert je
                         * Cache-Instanz genau einen Eintrag, die Summe
                         * ueber alle L3-Treffer ist also direkt die
                         * aggregierte L3-Menge. */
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
    if (c.l3_min == 0 || c.l3_min > c.l3) c.l3_min = c.l3;
    if (c.l3_total < c.l3) c.l3_total = c.l3;
    return c;
}
#else
/* sysconf(_SC_LEVELx_CACHE_SIZE) liefert nur den Cache-Wert EINES Kerns
 * (in der Praxis der von glibc zuerst gefundene, i.d.R. CPU 0) - bei
 * heterogenen Cache-Designs (3D-V-Cache-CPUs mit mehreren CCDs, von denen
 * nur eines den vergroesserten L3 traegt, z.B. 9950X3D: CCD0 96 MiB, CCD1
 * 32 MiB) haengt das Ergebnis davon ab, auf welchem physischen Kern CPU 0
 * zufaellig liegt - im ungluecklichen Fall wird der kleinere CCD-Wert
 * gemeldet, obwohl der groessere tatsaechlich verfuegbar ist (das faellt
 * dann u.a. beim DRAM-Fairness-Punkt der Zusammenfassung auf: 8x eines zu
 * kleinen L3 ist selbst noch grossteils cache-resident, das ergibt
 * unrealistisch hohe "DRAM"-Werte).
 * Fix: primaer alle CPUs per sysfs (/sys/devices/system/cpu/cpuN/cache/)
 * durchsuchen und je Level den GROESSTEN gefundenen Wert nehmen -
 * sysconf() bleibt als Fallback fuer Systeme ohne sysfs-Zugriff (z.B.
 * manche Container). */

/* Liest eine sysfs-Cache-Groessenangabe ("32K", "1M", ...) und liefert
 * Bytes, oder -1 bei Fehler/unbekanntem Format. */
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

/* Groesster gefundener Cache eines Levels ueber ALLE CPUs (nicht nur die
 * erste). want_data_only filtert bei L1 auf den Daten-Cache (nicht den
 * separaten Instruktions-Cache) - fuer L2/L3 (immer "Unified") irrelevant. */
/* out_min / out_best_cpu duerfen NULL sein. out_best_cpu liefert die
 * CPU-Nummer, bei der der groesste Wert gefunden wurde - fuer L3 ist das
 * ein Kern der grossen Cache-Domain (V-Cache-CCD), auf den die
 * Latenzmessung gepinnt werden kann. */
/* out_total summiert die Groessen ALLER unterschiedlichen Cache-Domains
 * dieser Ebene. sysfs zeigt dieselbe Domain unter jeder beteiligten CPU
 * erneut, deshalb wird ueber shared_cpu_list dedupliziert - ohne das
 * waere die Summe um den Faktor "CPUs je Domain" zu gross. Gebraucht
 * wird der Wert fuer den DRAM-Punkt: auf Mehr-CCD-CPUs muss der Puffer
 * die AGGREGIERTE L3-Menge deutlich uebersteigen, nicht nur die groesste
 * einzelne Domain. */
#define MAX_CACHE_DOMAINS 64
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
        if (*numend != '\0') continue;  /* "cpufreq"/"cpuidle" etc. ausfiltern */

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

            /* Deduplizierung ueber shared_cpu_list: alle CPUs einer
             * Domain liefern denselben String, jede Domain zaehlt damit
             * genau einmal in die Summe. */
            char shared_path[600];
            snprintf(shared_path, sizeof(shared_path), "%s/%s/shared_cpu_list",
                     cachedir_path, idxent->d_name);
            FILE *sf = fopen(shared_path, "r");
            if (!sf) { total += sz; continue; }   /* ohne Liste: nicht dedupbar */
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
    c.l1 = (v1 > 0) ? (size_t)v1 : 48*KB;
    c.l2 = (v2 > 0) ? (size_t)v2 : 1*MB;
    c.l3 = (v3 > 0) ? (size_t)v3 : 32*MB;
    c.l3_cpu = l3_cpu;
    /* Plausibilitaets-Fallback falls Werte unsinnig/0/absteigend sind */
    if (c.l2 <= c.l1) c.l2 = c.l1 * 8;
    if (c.l3 <= c.l2) c.l3 = c.l2 * 16;
    c.l3_min = (v3_min > 0 && (size_t)v3_min <= c.l3) ? (size_t)v3_min : c.l3;
    c.l3_total = (v3_total > 0 && (size_t)v3_total >= c.l3) ? (size_t)v3_total : c.l3;
    return c;
}
#endif

static int cache_level_of(size_t sz, const CacheInfo *c) {
    if (sz <= c->l1) return 0;   /* L1   */
    if (sz <= c->l2) return 1;   /* L2   */
    if (sz <= c->l3) return 2;   /* L3   */
    return 3;                    /* DRAM */
}

/* Einheitliche Cache-Ebenen-Farbgebung - von Bandbreiten- UND
 * Latenztabelle sowie der Zusammenfassung gemeinsam genutzt, damit L1/L2/
 * L3/DRAM ueberall dieselbe Farbe haben statt pro Tabelle ein eigenes,
 * unabhaengiges Farbschema (z.B. Prozent-vom-Max oder feste ns-Schwellen)
 * zu verwenden. */
static const char *lvl_name[4]  = { "L1", "L2", "L3", "DRAM" };
static const char *lvl_color[4] = { GREEN, CYAN, YELLOW, ORANGE };

/* ─── Auswaehlbarer Testumfang (Menue) ───────────────────────────────
 * Wird im interaktiven Menue gesetzt und steuert danach sowohl die
 * Messschleifen als auch welche Ausgabesektionen erscheinen. */
typedef enum {
    SET_ALL = 0,
    SET_SEQ,
    SET_RND,
    SET_LAT
} TestSet;
#define N_SETS 4

static const char *set_name[N_SETS] = {
    "All Tests", "Sequential Only", "Random Only", "Latency Only"
};
static const char *set_desc[N_SETS] = {
    "Sequential + Random bandwidth + latency curve",
    "Sequential read/write/copy bandwidth",
    "Random read/write/copy bandwidth",
    "Pointer-chasing latency curve"
};
static const char *set_sections[N_SETS] = {
    "Sequential + Random + Latency", "Sequential", "Random", "Latency"
};

/* ─── Kernanzahl-Erkennung ────────────────────────────────────────────
 * Liefert LOGISCHE Prozessoren (inkl. SMT/Hyperthreading-Geschwister) -
 * fuer Speicherbandbreite ueblich und ausreichend (kein Bedarf, physische
 * Kerne separat zu erkennen); Default fuer Multi-Threading, per -t/--threads
 * ueberschreibbar. */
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

/* ─── CPU-Modell & RAM-Groesse ───────────────────────────────────────
 * Linux: CPU-Modell aus /proc/cpuinfo ("model name"-Zeile), RAM-Gesamtgroesse
 * per sysconf(_SC_PHYS_PAGES * _SC_PAGE_SIZE).
 * Windows: CPU-Modell steht nicht direkt per API bereit -> Registry-Wert,
 * den Windows selbst beim Boot aus CPUID befuellt (identischer String wie
 * im Task-Manager, kein eigenes CPUID-Parsing noetig). RAM-Groesse per
 * GlobalMemoryStatusEx(). */
#ifdef _WIN32
static void detect_cpu_model(char *out, size_t outsz) {
    HKEY hkey;
    const char *path = "HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0";
    strncpy(out, "unknown", outsz - 1);
    out[outsz - 1] = '\0';
    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, path, 0, KEY_READ, &hkey) != ERROR_SUCCESS)
        return;
    DWORD len = (DWORD)outsz;
    if (RegQueryValueExA(hkey, "ProcessorNameString", NULL, NULL,
                          (LPBYTE)out, &len) != ERROR_SUCCESS) {
        strncpy(out, "unknown", outsz - 1);
        out[outsz - 1] = '\0';
    }
    RegCloseKey(hkey);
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
                colon++;
                while (*colon == ' ' || *colon == '\t') colon++;
                size_t len = strlen(colon);
                while (len > 0 && (colon[len-1] == '\n' || colon[len-1] == '\r'))
                    colon[--len] = '\0';
                strncpy(out, colon, outsz - 1);
                out[outsz - 1] = '\0';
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
/* QueryPerformanceCounter() ist Windows' Aequivalent zu CLOCK_MONOTONIC -
 * monoton, unbeeinflusst von Systemzeit-Aenderungen. Frequenz wird einmalig
 * abgefragt (aendert sich nicht zur Laufzeit) und gecacht. */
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

/* ─── Separator ──────────────────────────────────────────────────── */
static void sep(int style, int w) {
    const char *seg = (style == 1) ? "\xe2\x95\x90" : "\xe2\x94\x80";
    printf(GRAY);
    for (int i = 0; i < w; i++) fputs(seg, stdout);
    printf(RESET "\n");
}

/* ─── Sequential Benchmarks ──────────────────────────────────────── */

/*
 * Median über N_RUNS Einzelläufe.  Der erste Lauf dient als Warmup
 * (Seiten einpagen, TLB füllen) und geht nicht in die Wertung ein.
 * Bei kleinen Buffern (< 4 MiB) machen wir mehr Wiederholungen damit
 * die Messung stabil bleibt.
 */
/* Anzahl Messläufe abhängig von der Puffergröße:
 * Klein  → viele Läufe (Cache-Rauschen hoch, einzelner Lauf < 1 ms)
 * Groß   → wenige Läufe (stabil von Natur aus, ein Lauf dauert lange) */
static int seq_runs_for(size_t size) {
    if (size <=   4*MB) return 9;
    if (size <= 256*MB) return 5;
    return 3;
}

static int cmp_double(const void *a, const void *b) {
    double da = *(const double *)a, db = *(const double *)b;
    return (da > db) - (da < db);
}

/* Zielfenster pro gemessenem Run: mindestens 20 Mikrosekunden. Bei sehr
 * kleinen Puffern (z.B. 8 KiB) dauert ein einzelner Pass nur wenige zehn
 * Nanosekunden - in der gleichen Groessenordnung wie der Overhead von
 * ns_now() selbst (zwei clock_gettime()-Aufrufe + Schleifen-Setup). Die
 * Messung wuerde dann den Timer-Overhead messen statt die tatsaechliche
 * Bandbreite - Symptom: Read/Write/Copy liefern trotz komplett
 * unterschiedlicher Codepfade exakt denselben Wert (bei 8 KiB alle drei
 * exakt 163.840 GB/s = exakt 50ns gerundet). Fix: mehrere Passes pro
 * Zeitfenster buendeln, bis das Fenster weit ueber dem Overhead liegt -
 * gleiches Grundprinzip wie das deadline-basierte Messen bei den
 * Random-Benchmarks, nur pass-batched statt zeitgesteuert. */
/*
 * Bis v5.1 wurde reps aus EINEM Warmup-Pass geschaetzt. Dieser Pass lief
 * aber per Definition auf kaltem Cache und war dadurch um Faktor 5-20
 * langsamer als der eingeschwungene Zustand - reps fiel entsprechend zu
 * klein aus und das reale Messfenster lag bei 1-5 us statt der
 * angepeilten 20 us. Der Schutz griff also genau dort nicht, wofuer er
 * gebaut wurde, und der Fehler war bei den KLEINSTEN Groessen am
 * groessten (gemessen: 1536 B -> Warmup 922 ns vs. eingeschwungen
 * 44,8 ns, reps 22 statt 447). Sichtbare Folge: die kleinsten
 * Testgroessen - also ausgerechnet die L1-Zeile - lieferten zu niedrige
 * Werte, teils unter denen groesserer Puffer.
 *
 * Seit v5.2 wird stattdessen adaptiv kalibriert: reps beginnt bei 1 und
 * verdoppelt sich, bis das tatsaechlich gemessene Fenster
 * MIN_MEASURE_NS erreicht. Damit ist keine Schaetzung mehr noetig, das
 * Verfahren ist unabhaengig von der Timer-Aufloesung der Plattform
 * (Linux clock_gettime ~1 ns vs. Windows QPC ~100 ns) und die
 * Kalibrierung waermt den Cache gleich mit auf. Kosten: rund die
 * doppelte Dauer eines Messfensters pro Aufruf, also ~40 us.
 */
#define MAX_THREADS     256      /* Obergrenze fuer -t und Menuepunkt [7] */
#define MIN_MEASURE_NS  20000.0
#define MAX_REPS        100000   /* Sicherheitsnetz gegen Endlosschleifen */

/* ─── Eigene Kernel statt memset()/memcpy() ──────────────────────────
 *
 * Bis v5.3 war seq_write_bench() ein memset() und seq_copy_bench() ein
 * memcpy(); nur Read hatte eine eigene Schleife. Gemessen wurde damit
 * die libc-Implementierung, nicht der Speicher - mit drei Folgen:
 *
 * 1. Plattform-Vergleich unmoeglich. Auf identischer Hardware (9950X3D)
 *    lieferte die 48-KiB-Zeile unter Linux 458 GB/s Write, unter Windows
 *    3956 - Faktor 8,6, allein durch glibc gegen mingw. Bei 32-KiB-Chunks
 *    herrschte dagegen Parität. Ursache sind die Dispatch- und
 *    ERMS-Startkosten von glibc-memset, die bei kleinen Puffern
 *    dominieren (gemessen bei 512 B: memset 35 GB/s, einfache
 *    Store-Schleife 167 GB/s).
 * 2. Write lag durchgaengig ueber Read, was physikalisch unmoeglich ist -
 *    memset schreibt eine Konstante mit Fast-String-Stores ohne
 *    Read-for-Ownership, waehrend die Read-Schleife skalar blieb.
 * 3. memset/memcpy schalten oberhalb einer Groessenschwelle auf
 *    Non-Temporal Stores um. Die Kurve wechselte damit mitten in der
 *    Tabelle die Semantik: unterhalb durch den Cache, oberhalb daran
 *    vorbei.
 *
 * Alle drei Kernel arbeiten jetzt einheitlich mit temporalen Stores auf
 * 64-Bit-Elementen und werden unter -march=x86-64-v3 zu 256-Bit-
 * ymm-Zugriffen vektorisiert (verifiziert am erzeugten Code). Temporal
 * statt non-temporal ist bewusst gewaehlt: NT-Stores umgehen den Cache,
 * was bei cache-residenten Groessen genau das Gegenteil dessen misst,
 * was die Zeile behauptet. Der Preis ist, dass DRAM-Write wegen
 * Read-for-Ownership nun unter DRAM-Read liegt - das ist die korrekte
 * Physik und behebt Punkt 2. */

/* -ftree-loop-distribute-patterns (aktiv ab -O3) darf Store- und
 * Kopierschleifen in memset()/memcpy() zurueckverwandeln - genau das,
 * was hier vermieden werden soll. Das Attribut schaltet die
 * Transformation gezielt fuer diese Funktionen ab, damit der Kernel
 * unabhaengig von den Aufrufflags erhalten bleibt. */
#define NO_LOOP_PATTERNS \
    __attribute__((optimize("no-tree-loop-distribute-patterns")))

#define SEQ_PATTERN 0xA5A5A5A5A5A5A5A5ULL

/* Vier Akkumulatoren ueber je ein Viertel des Puffers statt acht
 * interleaved ueber denselben Bereich: die interleavte Variante zwang
 * den Vektorisierer zu vpunpck-Shuffles und fiel auf 128 Bit zurueck,
 * die Viertel-Variante erzeugt vier unabhaengige 256-Bit-Reduktionen
 * ohne Shuffle. Gemessen im L1: 218 gegen 130 GB/s. Die vier
 * Akkumulatoren halten weiterhin mehrere Loads gleichzeitig in Flight,
 * sodass die Schleife nicht ILP-limitiert misst. */
static uint64_t seq_read_pass(const uint64_t *p, size_t n) {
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

NO_LOOP_PATTERNS
static void seq_write_pass(uint64_t *p, size_t n) {
    for (size_t i = 0; i < n; i++) p[i] = SEQ_PATTERN;
}

NO_LOOP_PATTERNS
static void seq_copy_pass(uint64_t *__restrict d,
                          const uint64_t *__restrict s, size_t n) {
    for (size_t i = 0; i < n; i++) d[i] = s[i];
}

static double seq_read_bench(const char *buf, size_t size) {
    int runs = seq_runs_for(size);
    double *samples = (double *)alloca(runs * sizeof(double));
    volatile uint64_t sink = 0;
    const uint64_t *p = (const uint64_t *)buf;
    size_t n = size / 8;

    /* Kalibrierungsschleife: verdoppelt reps solange, bis das gemessene
     * Fenster MIN_MEASURE_NS erreicht - sie dient GLEICHZEITIG als
     * Warmup. Die Compiler-Barriere nach jedem Pass verhindert, dass der
     * Optimierer die Wiederholungen per Redundant-Load-Elimination
     * zusammenlegt (buf wird im Sichtbereich der Funktion nicht
     * beschrieben); Vektorisierung INNERHALB eines Passes bleibt davon
     * unberuehrt. */
    int reps = 1;
    for (;;) {
        uint64_t c0 = ns_now();
        for (int k = 0; k < reps; k++) {
            sink ^= seq_read_pass(p, n);
            __asm__ __volatile__("" ::: "memory");
        }
        uint64_t c1 = ns_now();
        if ((double)(c1 - c0) >= MIN_MEASURE_NS) break;
        if (reps >= MAX_REPS) break;
        reps *= 2;
    }

    for (int r = 0; r < runs; r++) {
        uint64_t t0 = ns_now();
        for (int k = 0; k < reps; k++) {
            sink ^= seq_read_pass(p, n);
            __asm__ __volatile__("" ::: "memory");
        }
        uint64_t t1 = ns_now();
        samples[r] = (double)size * reps / ((t1-t0)/1e9) / 1e9;
    }
    (void)sink;
    qsort(samples, runs, sizeof(double), cmp_double);
    return samples[runs/2];
}

static double seq_write_bench(char *buf, size_t size) {
    int runs = seq_runs_for(size);
    double *samples = (double *)alloca(runs * sizeof(double));
    uint64_t *p = (uint64_t *)buf;
    size_t n = size / 8;

    int reps = 1;
    for (;;) {
        uint64_t c0 = ns_now();
        for (int k = 0; k < reps; k++) {
            seq_write_pass(p, n);
            __asm__ __volatile__("" ::: "memory");
        }
        uint64_t c1 = ns_now();
        if ((double)(c1 - c0) >= MIN_MEASURE_NS) break;
        if (reps >= MAX_REPS) break;
        reps *= 2;
    }

    for (int r = 0; r < runs; r++) {
        uint64_t t0 = ns_now();
        for (int k = 0; k < reps; k++) {
            seq_write_pass(p, n);
            __asm__ __volatile__("" ::: "memory");
        }
        uint64_t t1 = ns_now();
        samples[r] = (double)size * reps / ((t1-t0)/1e9) / 1e9;
    }
    qsort(samples, runs, sizeof(double), cmp_double);
    return samples[runs/2];
}

static double seq_copy_bench(char *dst, const char *src, size_t size) {
    int runs = seq_runs_for(size);
    double *samples = (double *)alloca(runs * sizeof(double));
    uint64_t *d = (uint64_t *)dst;
    const uint64_t *s = (const uint64_t *)src;
    size_t n = size / 8;

    int reps = 1;
    for (;;) {
        uint64_t c0 = ns_now();
        for (int k = 0; k < reps; k++) {
            seq_copy_pass(d, s, n);
            __asm__ __volatile__("" ::: "memory");
        }
        uint64_t c1 = ns_now();
        if ((double)(c1 - c0) >= MIN_MEASURE_NS) break;
        if (reps >= MAX_REPS) break;
        reps *= 2;
    }

    for (int r = 0; r < runs; r++) {
        uint64_t t0 = ns_now();
        for (int k = 0; k < reps; k++) {
            seq_copy_pass(d, s, n);
            __asm__ __volatile__("" ::: "memory");
        }
        uint64_t t1 = ns_now();
        samples[r] = (double)size * reps / ((t1-t0)/1e9) / 1e9;
    }
    qsort(samples, runs, sizeof(double), cmp_double);
    return samples[runs/2];
}

/* ─── Random Benchmarks ──────────────────────────────────────────────
 *
 * Das Ziel ist "Random-Bandbreite" — also wie viel GB/s das
 * Speichersystem liefert wenn Zugriffe verteilt aber PARALLEL sind.
 *
 * Methode: N_STREAMS unabhängige PRNG-Zustände, deren Loads/Stores
 * keine Abhängigkeitskette bilden.  Der CPU kann so viele Requests
 * gleichzeitig in-flight haben wie seine Load-Queue erlaubt
 * (Zen5: ~192 Einträge).  Das füllt die Memory-Level-Parallelism
 * aus und gibt realistische Bandbreitenzahlen.
 *
 * Jeder Stream hat seinen eigenen RNG-Zustand → keine Dependency
 * zwischen den Streams.  Innerhalb eines Streams nutzen wir
 * __builtin_prefetch mit Lookahead um die Latenz weiter zu verstecken.
 * ────────────────────────────────────────────────────────────────── */


/* ─── Random Benchmarks ──────────────────────────────────────────────
 *
 * Für echte Random-Bandbreite brauchen wir Memory-Level-Parallelism:
 * viele Loads gleichzeitig in-flight.  Methode:
 *
 *  1. N_STREAMS unabhängige xorshift-RNGs → unabhängige Adressen
 *  2. Alle Adressen einer Runde VOR den Loads berechnen (off[]-Array)
 *  3. Separate Akkumulatoren pro Stream → keine Inter-Stream-Dep
 *  4. __builtin_prefetch mit Lookahead → Latenz-Hiding
 *  5. volatile loads → Compiler darf nicht umordnen/eliminieren
 *
 * Auf Zen5 (9800X3D): 192-Entry Load Queue + Out-of-Order-Engine
 * sollte so ~30–50 GB/s im Cache und ~20–30 GB/s im DRAM ergeben.
 * ────────────────────────────────────────────────────────────────── */

#define N_STREAMS   32      /* parallele unabhängige Streams      */
#define INNER       32      /* Iterationen pro Zeitmessung-Check  */

static inline uint64_t xs64(uint64_t s) {
    s ^= s << 13; s ^= s >> 7; s ^= s << 17; return s;
}

/* ─── Adressbildung: Fastrange statt Bitmaske ────────────────────────
 *
 * Bis v5.1 wurde die Zieladresse per Bitmaske gebildet:
 *     off = rnd & ((size - 1) & ~63)
 * Das ist NUR bei Zweierpotenz-Groessen korrekt. Seit dem
 * Multi-Threading-Umbau (v4.6) bekommen die Kernel aber nicht mehr die
 * Testgroesse, sondern den Chunk `size / threads` - und der ist bei fast
 * jeder Kombination aus Testgroesse und Kernzahl KEINE Zweierpotenz.
 *
 * Bei einer Nicht-Zweierpotenz ist (chunk-1) kein zusammenhaengender
 * Maskenbereich mehr: erreichbar sind nur noch die 2^popcount(maske)
 * Offsets, die sich aus den gesetzten Bits kombinieren lassen. Beispiele:
 *   9950X3D, 32 Threads, 96 MiB  -> Chunk 3 MiB, 32768 von 49152 Lines (67 %)
 *   8700F,   12 Threads,  1 MiB  -> Chunk 87 KiB,   32 von  1365 Lines (2,3 %)
 *   8700F,   12 Threads,  2 GiB  -> Chunk 178 MiB, 2048 von 2,8 Mio. (0,07 %)
 * Auf CPUs mit Nicht-Zweierpotenz-Threadzahl (6C/12T, 24C/32T mit -t 24,
 * ...) schrumpft das tatsaechlich beruehrte Arbeitsset dadurch auf wenige
 * hundert KiB - die "DRAM"-Random-Werte solcher Systeme waren in
 * Wahrheit L2-Messungen.
 *
 * Die vorhandene Modulo-Variante (rnd_*_bench_mod(), fuer den
 * DRAM-Fairness-Punkt eingefuehrt) ist zwar korrekt, taugt aber nicht als
 * genereller Ersatz: eine 64-Bit-Division in der Adressphase kostet ein
 * Vielfaches eines L1-Zugriffs und wuerde bei kleinen Groessen den
 * Divider messen statt den Cache.
 *
 * Fastrange (Lemire) loest beides: die 64x64->128-Bit-Multiplikation
 * bildet einen gleichverteilten 64-Bit-Wert in einem Schritt auf
 * [0, nblocks) ab - korrekt fuer JEDE Groesse, ohne Division, wenige
 * Zyklen Latenz und voll pipelined. Damit entfaellt die Unterscheidung
 * zwischen Masken- und Modulo-Variante komplett; alle sechs
 * Random-Kernel nutzen denselben Pfad, auch der DRAM-Punkt. */
static inline size_t rnd_off(uint64_t r, size_t nblocks) {
    return (size_t)(((__uint128_t)r * (__uint128_t)nblocks) >> 64) * 64;
}

/* Anzahl adressierbarer 64-Byte-Bloecke; mindestens einer, damit auch
 * entartet kleine Chunks (< 64 Byte, moeglich bei sehr vielen Threads auf
 * der kleinsten Testgroesse) keine Division durch 0 ausloesen. */
static inline size_t rnd_nblocks(size_t size) {
    size_t nb = size / 64;
    return nb ? nb : 1;
}

/* ─── Eine Multiplikation pro Zugriff ────────────────────────────────
 *
 * v5.2 berechnete zwei Fastrange-Adressen pro Zugriff: eine fuer den
 * Load, eine fuer den Prefetch PREFETCH_D Runden voraus. Bei
 * cache-residenten Groessen sind diese Kernel ALU- und nicht
 * cache-limitiert, und beide mulq laufen auf demselben
 * Multiplikator-Port - die Random-Bandbreite brach dadurch auf realer
 * Hardware um Faktor 5-6 ein (9950X3D bei 16 KiB: 541 -> 88 GB/s),
 * waehrend die DRAM-Werte unveraendert blieben. Belegt durch den
 * Vergleich 12 gegen 16 Threads auf acht Kernen: identische
 * Aggregatwerte, die Messung ist also kern- und nicht cache-limitiert.
 *
 * Loesung: die Adresse der naechsten Runde wird einmal berechnet, sofort
 * geprefetcht und in der Folgerunde als Load-Adresse wiederverwendet.
 * Eine Multiplikation pro Zugriff statt zwei, bei unveraendertem
 * Prefetch-Abstand von einer Runde - also N_STREAMS Zugriffe voraus, was
 * reichlich Distanz ist. Nebeneffekt: der Lookahead ist jetzt fuer
 * Read, Write und Copy zwangslaeufig identisch (bis v5.1 war er
 * hartkodiert verschieden), PREFETCH_D wird nicht mehr gebraucht.
 *
 * Verworfene Alternative: Zweierpotenz-Fenster je Thread, um zur billigen
 * Bitmaske zurueckzukehren. Damit die Fenster den Puffer luckenlos
 * abdecken, muessten sie ceil_pow2(chunk) gross sein und sich
 * ueberlappen - bei 32 Threads und 96 MiB zu 25 %, bei krummen
 * Threadzahlen zu 33 %. Fuer rnd_write/rnd_copy hiesse das, dass ein
 * Viertel bis ein Drittel aller Schreibzugriffe auf Cache-Lines gehen,
 * die sich zwei Threads teilen: permanentes MESI-Ping-Pong, also genau
 * das Coherence-Rauschen, wegen dem die Chunks ueberhaupt disjunkt sind.
 * ThreadSanitizer meldet das prompt als Data Race. Die disjunkte
 * Aufteilung bleibt deshalb unangetastet. */

static double rnd_read_bench(const char *buf, size_t size) {
    size_t nblocks = rnd_nblocks(size);
    uint64_t st[N_STREAMS];
    uint64_t acc[N_STREAMS];
    size_t   nxt[N_STREAMS];
    for (int i = 0; i < N_STREAMS; i++) {
        st[i]  = 0x123456789abcdef0ULL ^ ((uint64_t)i * 0x9e3779b97f4a7c15ULL);
        acc[i] = 0;
        nxt[i] = rnd_off(st[i], nblocks);
    }

    uint64_t iters = 0;
    uint64_t t0 = ns_now(), deadline = t0 + (uint64_t)(BENCH_SEC * 1e9);

    while (ns_now() < deadline) {
        for (int k = 0; k < INNER; k++) {
            /* Phase 1: Adresse der Vorrunde uebernehmen, naechste
             * berechnen und prefetchen -> eine Multiplikation */
            size_t off[N_STREAMS];
            for (int s = 0; s < N_STREAMS; s++) {
                off[s] = nxt[s];
                st[s]  = xs64(st[s]);
                nxt[s] = rnd_off(st[s], nblocks);
                __builtin_prefetch(buf + nxt[s], 0, 0);
            }
            /* Phase 2: Loads — jeder Stream hat eigenen acc → keine Dep */
            for (int s = 0; s < N_STREAMS; s++)
                acc[s] ^= *(const volatile uint64_t *)(buf + off[s]);
        }
        iters += (uint64_t)INNER * N_STREAMS;
    }
    uint64_t t1 = ns_now();
    uint64_t sink = 0;
    for (int s = 0; s < N_STREAMS; s++) sink ^= acc[s];
    (void)sink;
    return (double)iters * 8 / ((t1 - t0) / 1e9) / 1e9;
}

static double rnd_write_bench(char *buf, size_t size) {
    size_t nblocks = rnd_nblocks(size);
    uint64_t st[N_STREAMS];
    size_t   nxt[N_STREAMS];
    for (int i = 0; i < N_STREAMS; i++) {
        st[i]  = 0xfedcba9876543210ULL ^ ((uint64_t)i * 0x9e3779b97f4a7c15ULL);
        nxt[i] = rnd_off(st[i], nblocks);
    }

    uint64_t iters = 0;
    uint64_t t0 = ns_now(), deadline = t0 + (uint64_t)(BENCH_SEC * 1e9);

    while (ns_now() < deadline) {
        for (int k = 0; k < INNER; k++) {
            size_t off[N_STREAMS];
            for (int s = 0; s < N_STREAMS; s++) {
                off[s] = nxt[s];
                st[s]  = xs64(st[s]);
                nxt[s] = rnd_off(st[s], nblocks);
                __builtin_prefetch(buf + nxt[s], 1, 0);
            }
            for (int s = 0; s < N_STREAMS; s++)
                *(volatile uint64_t *)(buf + off[s]) = st[s];
        }
        iters += (uint64_t)INNER * N_STREAMS;
    }
    uint64_t t1 = ns_now();
    return (double)iters * 8 / ((t1 - t0) / 1e9) / 1e9;
}

static double rnd_copy_bench(char *dst, const char *src, size_t size) {
    size_t nblocks = rnd_nblocks(size);
    uint64_t st[N_STREAMS];
    uint64_t acc[N_STREAMS];
    size_t   nxt[N_STREAMS];
    for (int i = 0; i < N_STREAMS; i++) {
        st[i]  = 0x0f1e2d3c4b5a6978ULL ^ ((uint64_t)i * 0x9e3779b97f4a7c15ULL);
        acc[i] = 0;
        nxt[i] = rnd_off(st[i], nblocks);
    }

    uint64_t iters = 0;
    uint64_t t0 = ns_now(), deadline = t0 + (uint64_t)(BENCH_SEC * 1e9);

    while (ns_now() < deadline) {
        for (int k = 0; k < INNER; k++) {
            size_t off[N_STREAMS];
            for (int s = 0; s < N_STREAMS; s++) {
                off[s] = nxt[s];
                st[s]  = xs64(st[s]);
                nxt[s] = rnd_off(st[s], nblocks);
                __builtin_prefetch(src + nxt[s], 0, 0);
            }
            for (int s = 0; s < N_STREAMS; s++) {
                uint64_t v = *(const volatile uint64_t *)(src + off[s]);
                *(volatile uint64_t *)(dst + off[s]) = v;
                acc[s] ^= v;
            }
        }
        iters += (uint64_t)INNER * N_STREAMS;
    }
    uint64_t sink = 0;
    for (int s = 0; s < N_STREAMS; s++) sink ^= acc[s];
    (void)sink;
    uint64_t t1 = ns_now();
    return (double)iters * 8 / ((t1 - t0) / 1e9) / 1e9;
}

/* ─── Multi-Threading-Dispatch ───────────────────────────────────────
 *
 * Gilt seit v4.6 fuer alle Cache-Ebenen inkl. L1/L2 (zuvor nur oberhalb
 * L2). L1/L2 sind zwar pro-Kern-private Ressourcen, aber "N Kerne liefern
 * gleichzeitig L1/L2-residenten Durchsatz" ist ein eigenstaendiges,
 * valides Aggregatmass - nur eben ein anderes als "Durchsatz eines
 * einzelnen Kerns". Ab L3 (shared, insbesondere bei V-Cache) und DRAM
 * (physisch shared) ist Multi-Threading ohnehin der richtige Hebel: ein
 * einzelner Kern hat nur begrenzt viele Requests gleichzeitig in-flight
 * (Load-Queue-Tiefe), unabhaengig davon wie clever die Software das
 * organisiert - der Speichercontroller kann aber deutlich mehr parallele
 * Requests bedienen, als ein einzelner Kern anfordern kann.
 *
 * Methode (wie Intel MLC/AIDA64 fuer Multi-Thread-Bandbreite): der
 * Puffer wird in N disjunkte, 64-Byte-ausgerichtete Chunks aufgeteilt -
 * je ein Thread pro Chunk, jeder Thread ruft die UNVERAENDERTE
 * Single-Core-Kernel-Funktion (seq_read_bench() etc.) auf sein eigenes
 * Stueck auf. Jeder Thread misst dabei bereits kontinuierlich unter
 * Volllast der anderen Threads (kein synchronisierter "gemeinsamer
 * Pass" noetig) - aggregierte Bandbreite = Summe der einzelnen,
 * bereits kontentions-ehrlichen Thread-Ergebnisse. Disjunkte Chunks
 * statt geteiltem Vollpuffer vermeiden Cache-Coherence-Rauschen
 * (MESI-Ping-Pong) zwischen den Threads, das die Messung sonst
 * verfaelschen wuerde. */

/* ─── Start-Barrier ──────────────────────────────────────────────────
 *
 * Bis v5.2 begann jeder Thread zu messen, sobald er erzeugt war.
 * pthread_create() kostet aber rund 30 us pro Thread; bei 32 Threads
 * vergeht knapp 1 ms, bis der letzte laeuft - waehrend ein Thread bei
 * kleinen Testgroessen nur ~220 us misst (Kalibrierung plus neun
 * Messfenster). Die frueh erzeugten Threads waren also fertig, bevor die
 * spaeten ueberhaupt starteten: jeder mass praktisch ohne Konkurrenz,
 * und die Summe der Einzelwerte war keine Aggregat-Bandbreite, sondern
 * eine Summe von Einzelkern-Spitzenwerten. Die Aussage des
 * Methoden-Kommentars oben ("jeder Thread misst bereits unter Volllast
 * der anderen") galt damit fuer die kleinen Groessen schlicht nicht.
 *
 * Sichtbar wurde das erst durch den reps-Fix aus v5.2: weil die Threads
 * seitdem laenger laufen, ueberlappen sie mehr, und die Werte bei
 * kleinen Groessen fielen unter Linux deutlich (SeqWrite bei 1 MiB von
 * 8397 auf 3434 GB/s). Unter Windows, wo Thread-Erzeugung teurer ist,
 * blieb der alte Zustand weitgehend bestehen - was die Plattformen
 * weiter auseinandertrieb statt sie anzunaehern.
 *
 * Eigener Spin-Barrier statt pthread_barrier_t: letzteres ist im
 * POSIX-Standard optional (_POSIX_BARRIERS) und laesst sich unter
 * MinGW nicht ohne Weiteres voraussetzen. Ein Spin hat ausserdem am
 * Startpunkt weniger Aufweck-Jitter als eine Futex-basierte Variante -
 * genau dort, wo es auf gleichzeitigen Beginn ankommt. Die wartenden
 * Threads halten ihre Kerne dabei aktiv, was das Hochtakten vor der
 * Messung mit erledigt. */
typedef struct { volatile int arrived; int target; } StartBarrier;

static void barrier_wait(StartBarrier *b) {
    if (!b || b->target <= 1) return;
    __atomic_add_fetch(&b->arrived, 1, __ATOMIC_SEQ_CST);
    /* Reiner Spin waere bei -t weit oberhalb der Kernzahl darauf
     * angewiesen, dass der Scheduler jeden Thread praeemptiv drankommen
     * laesst. Das tut er zwar (getestet: 32 Threads auf einem Kern
     * laufen sauber durch), aber nach einem grosszuegigen Spin-Budget
     * kostet Yield nichts mehr und macht den Fall unabhaengig vom
     * Scheduler-Verhalten. Im Normalfall - Threadzahl gleich Kernzahl -
     * sind alle Threads laengst da, bevor das Budget aufgebraucht ist,
     * die Startausrichtung bleibt also jitterfrei. */
    unsigned long spins = 0;
    while (__atomic_load_n(&b->arrived, __ATOMIC_SEQ_CST) < b->target) {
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

typedef double (*ReadFn)(const char *, size_t);
typedef double (*WriteFn)(char *, size_t);
typedef double (*CopyFn)(char *, const char *, size_t);

typedef struct { ReadFn fn; const char *buf; size_t size; double result;
                 StartBarrier *bar; } ReadJob;
static void *read_job_thread(void *arg) {
    ReadJob *j = (ReadJob *)arg;
    barrier_wait(j->bar);
    j->result = j->fn(j->buf, j->size);
    return NULL;
}
static double run_read_mt(ReadFn fn, const char *buf, size_t size, int threads) {
    if (threads <= 1) return fn(buf, size);
    size_t chunk = (size / (size_t)threads) & ~(size_t)63;
    if (chunk == 0) return fn(buf, size);  /* zu klein zum Aufteilen */
    pthread_t tid[threads];
    ReadJob jobs[threads];
    StartBarrier bar = { 0, threads };
    for (int i = 0; i < threads; i++) {
        size_t off = (size_t)i * chunk;
        jobs[i].fn = fn; jobs[i].buf = buf + off; jobs[i].result = 0;
        jobs[i].bar = &bar;
        jobs[i].size = (i == threads - 1) ? (size - off) : chunk;
        pthread_create(&tid[i], NULL, read_job_thread, &jobs[i]);
    }
    double total = 0;
    for (int i = 0; i < threads; i++) { pthread_join(tid[i], NULL); total += jobs[i].result; }
    return total;
}

typedef struct { WriteFn fn; char *buf; size_t size; double result;
                 StartBarrier *bar; } WriteJob;
static void *write_job_thread(void *arg) {
    WriteJob *j = (WriteJob *)arg;
    barrier_wait(j->bar);
    j->result = j->fn(j->buf, j->size);
    return NULL;
}
static double run_write_mt(WriteFn fn, char *buf, size_t size, int threads) {
    if (threads <= 1) return fn(buf, size);
    size_t chunk = (size / (size_t)threads) & ~(size_t)63;
    if (chunk == 0) return fn(buf, size);
    pthread_t tid[threads];
    WriteJob jobs[threads];
    StartBarrier bar = { 0, threads };
    for (int i = 0; i < threads; i++) {
        size_t off = (size_t)i * chunk;
        jobs[i].fn = fn; jobs[i].buf = buf + off; jobs[i].result = 0;
        jobs[i].bar = &bar;
        jobs[i].size = (i == threads - 1) ? (size - off) : chunk;
        pthread_create(&tid[i], NULL, write_job_thread, &jobs[i]);
    }
    double total = 0;
    for (int i = 0; i < threads; i++) { pthread_join(tid[i], NULL); total += jobs[i].result; }
    return total;
}

typedef struct { CopyFn fn; char *dst; const char *src; size_t size;
                 double result; StartBarrier *bar; } CopyJob;
static void *copy_job_thread(void *arg) {
    CopyJob *j = (CopyJob *)arg;
    barrier_wait(j->bar);
    j->result = j->fn(j->dst, j->src, j->size);
    return NULL;
}
static double run_copy_mt(CopyFn fn, char *dst, const char *src, size_t size, int threads) {
    if (threads <= 1) return fn(dst, src, size);
    size_t chunk = (size / (size_t)threads) & ~(size_t)63;
    if (chunk == 0) return fn(dst, src, size);
    pthread_t tid[threads];
    CopyJob jobs[threads];
    StartBarrier bar = { 0, threads };
    for (int i = 0; i < threads; i++) {
        size_t off = (size_t)i * chunk;
        jobs[i].fn = fn; jobs[i].dst = dst + off; jobs[i].src = src + off; jobs[i].result = 0;
        jobs[i].bar = &bar;
        jobs[i].size = (i == threads - 1) ? (size - off) : chunk;
        pthread_create(&tid[i], NULL, copy_job_thread, &jobs[i]);
    }
    double total = 0;
    for (int i = 0; i < threads; i++) { pthread_join(tid[i], NULL); total += jobs[i].result; }
    return total;
}


/* ─── Private Puffer je Thread (Zusammenfassung L1/L2) ───────────────
 *
 * Das Split-Modell der Sweep-Tabelle (Gesamtgroesse S auf T Threads,
 * jeder S/T) kann fuer L1 und L2 grundsaetzlich nicht funktionieren:
 * beide Caches sind PRIVAT pro Kern. Welche Ebene tatsaechlich gemessen
 * wird, bestimmt dort S/T und nicht S - auf einem 9950X3D mit 32 Threads
 * liefert die 48-KiB-Zeile 1,5 KiB je Kern (misst Schleifen-Overhead)
 * und die 1-MiB-Zeile 32 KiB je Kern (misst L1, heisst aber L2).
 *
 * Fuer die Zusammenfassung bekommt deshalb jeder Thread einen EIGENEN
 * Puffer in Groesse der jeweiligen Cache-Ebene, das Aggregat ist die
 * Summe - dasselbe Modell, das AIDA64 und Intel MLC fuer ihre
 * L1/L2-Werte verwenden, und damit erstmals mit deren Zahlen
 * vergleichbar. L3 und DRAM bleiben beim geteilten Split-Modell, weil
 * L3 tatsaechlich pro CCD geteilt ist und DRAM ohnehin.
 *
 * Die Puffer sind Ausschnitte der ohnehin vorhandenen Hauptpuffer
 * (Thread i erhaelt buf + i*size), es wird nichts zusaetzlich
 * alloziert. Der Aufrufer muss sicherstellen, dass threads*size in den
 * Puffer passt - dafuer gibt es private_threads_for(). */
static int private_threads_for(size_t size, size_t bufbytes, int threads) {
    if (size == 0) return 0;
    size_t fits = bufbytes / size;
    if (fits == 0) return 0;
    return (fits < (size_t)threads) ? (int)fits : threads;
}

static double run_read_private(ReadFn fn, const char *buf, size_t size,
                               int threads) {
    if (threads <= 1) return fn(buf, size);
    pthread_t tid[threads];
    ReadJob jobs[threads];
    StartBarrier bar = { 0, threads };
    for (int i = 0; i < threads; i++) {
        jobs[i].fn = fn; jobs[i].buf = buf + (size_t)i * size;
        jobs[i].size = size; jobs[i].result = 0; jobs[i].bar = &bar;
        pthread_create(&tid[i], NULL, read_job_thread, &jobs[i]);
    }
    double total = 0;
    for (int i = 0; i < threads; i++) { pthread_join(tid[i], NULL); total += jobs[i].result; }
    return total;
}

static double run_write_private(WriteFn fn, char *buf, size_t size,
                                int threads) {
    if (threads <= 1) return fn(buf, size);
    pthread_t tid[threads];
    WriteJob jobs[threads];
    StartBarrier bar = { 0, threads };
    for (int i = 0; i < threads; i++) {
        jobs[i].fn = fn; jobs[i].buf = buf + (size_t)i * size;
        jobs[i].size = size; jobs[i].result = 0; jobs[i].bar = &bar;
        pthread_create(&tid[i], NULL, write_job_thread, &jobs[i]);
    }
    double total = 0;
    for (int i = 0; i < threads; i++) { pthread_join(tid[i], NULL); total += jobs[i].result; }
    return total;
}

static double run_copy_private(CopyFn fn, char *dst, const char *src,
                               size_t size, int threads) {
    if (threads <= 1) return fn(dst, src, size);
    pthread_t tid[threads];
    CopyJob jobs[threads];
    StartBarrier bar = { 0, threads };
    for (int i = 0; i < threads; i++) {
        jobs[i].fn = fn; jobs[i].dst = dst + (size_t)i * size;
        jobs[i].src = src + (size_t)i * size;
        jobs[i].size = size; jobs[i].result = 0; jobs[i].bar = &bar;
        pthread_create(&tid[i], NULL, copy_job_thread, &jobs[i]);
    }
    double total = 0;
    for (int i = 0; i < threads; i++) { pthread_join(tid[i], NULL); total += jobs[i].result; }
    return total;
}

/* ─── Latenz (Pointer Chasing) ─────────────────────────────────────
 *
 * Pinning auf die groesste L3-Domain: bei heterogenen 3D-V-Cache-CPUs
 * (9950X3D: CCD0 96 MiB, CCD1 32 MiB) darf der Scheduler den
 * single-threaded Latenz-Thread frei zwischen den CCDs verschieben - und
 * schiebt ihn bei nicht-spielaehnlichen Lasten typischerweise auf das
 * Frequenz-CCD ohne V-Cache. Die Latenzkurve knickt dann bereits an der
 * KLEINEN L3-Grenze ein (Messung auf 32 MiB), waehrend der Header und die
 * Zusammenfassung die GROSSE Groesse (96 MiB) melden - Erkennung und
 * Messung widersprechen sich also. Zusaetzlich kann der Thread MITTEN in
 * der Kurve wechseln, was zu nicht-monotonen Verlaeufen fuehrt (48 MiB
 * langsamer als 64 MiB).
 *
 * Der v4.7-Fix ("groesster Wert je Level") war deshalb nur die halbe
 * Loesung: er meldet die richtige Groesse, sorgt aber nicht dafuer, dass
 * auch auf dem passenden Kern gemessen wird. detect_cache_sizes() haelt
 * dafuer seit v5.2 zusaetzlich die Kern-Zuordnung der groessten L3-Domain
 * fest, auf die hier gepinnt wird.
 *
 * Nur die Latenzkurve wird gepinnt - sie ist per Definition
 * single-threaded. Die Bandbreitenmessung soll bewusst weiterhin ueber
 * alle Kerne laufen. Die alte Affinitaet wird nach der Messung
 * wiederhergestellt, damit das Pinning nicht in andere Programmteile
 * durchschlaegt. */
#ifdef _WIN32
typedef struct { DWORD_PTR prev; int active; } LatPin;
static LatPin lat_pin_begin(const CacheInfo *c) {
    LatPin p = { 0, 0 };
    if (!c || c->l3_mask == 0) return p;
    /* Nur EIN Kern, nicht die ganze Domain-Maske: mit der vollen Maske
     * (16 logische CPUs eines CCD) darf der Scheduler den Thread weiter
     * innerhalb der Domain verschieben, waehrend Linux ueber
     * CPU_SET(l3_cpu) auf genau einen Kern pinnt. Beide Plattformen
     * muessen dasselbe tun, sonst sind die Latenzkurven nicht
     * vergleichbar. Niedrigstes gesetztes Bit = erster Kern der
     * groessten L3-Domain. */
    DWORD_PTR one = (DWORD_PTR)c->l3_mask & (~(DWORD_PTR)c->l3_mask + 1);
    DWORD_PTR prev = SetThreadAffinityMask(GetCurrentThread(), one);
    if (prev != 0) { p.prev = prev; p.active = 1; }
    return p;
}
static void lat_pin_end(LatPin *p) {
    if (p && p->active) SetThreadAffinityMask(GetCurrentThread(), p->prev);
}
#else
typedef struct { cpu_set_t prev; int active; } LatPin;
static LatPin lat_pin_begin(const CacheInfo *c) {
    LatPin p; p.active = 0; CPU_ZERO(&p.prev);
    if (!c || c->l3_cpu < 0 || c->l3_cpu >= CPU_SETSIZE) return p;
    if (sched_getaffinity(0, sizeof(cpu_set_t), &p.prev) != 0) return p;
    cpu_set_t want; CPU_ZERO(&want); CPU_SET(c->l3_cpu, &want);
    if (sched_setaffinity(0, sizeof(cpu_set_t), &want) == 0) p.active = 1;
    return p;
}
static void lat_pin_end(LatPin *p) {
    if (p && p->active) sched_setaffinity(0, sizeof(cpu_set_t), &p->prev);
}
#endif

/* Nur ueber lat_pin_begin()/lat_pin_end() gesetzt - die Zeigerjagd selbst
 * bleibt unveraendert. cache darf NULL sein (dann kein Pinning). */
static double bench_latency_pinned(size_t size_bytes, const CacheInfo *cache);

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

/* Pinning umschliesst bewusst AUCH den Aufbau der Zeigerkette, nicht nur
 * die eigentliche Messschleife: der Fisher-Yates-Shuffle und das
 * Befuellen von chain[] laufen sonst auf einem anderen Kern und ziehen
 * den Puffer in dessen Cache-Hierarchie - die anschliessende Messung
 * begaenne dann auf dem Ziel-CCD mit kaltem L3 und wuerde bei
 * cache-residenten Groessen zu hohe Werte liefern. */
static double bench_latency_pinned(size_t size_bytes, const CacheInfo *cache) {
    LatPin p = lat_pin_begin(cache);
    double r = bench_latency(size_bytes);
    lat_pin_end(&p);
    return r;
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

/* Wie fmt_size(), zeigt aber krumme Groessen (keine Zweierpotenz, z.B.
 * 1536 MiB) als Kommazahl in GiB an statt sie ganzzahlig abzuschneiden. */
static void fmt_size_precise(char *out, size_t sz) {
    if (sz < MB)            { sprintf(out, "%3llu KiB", (unsigned long long)(sz/KB)); return; }
    if (sz < GB)             { sprintf(out, "%3llu MiB", (unsigned long long)(sz/MB)); return; }
    if (sz % GB == 0)        { sprintf(out, "%3llu GiB", (unsigned long long)(sz/GB)); return; }
    sprintf(out, "%.1f GiB", (double)sz / (double)GB);
}

static void print_header(void) {
    sep(1, 80);
    printf(BOLD CYAN
        "  RAMmler v6.1" RESET "  -  RAM Bandwidth & Latency Benchmark\n"
        GRAY "  Sequential & Random  |  Read / Write / Copy  |  16 KiB --> 2 GiB\n" RESET);
    sep(1, 80);
}

/* ─── Betriebssystem-Info (Kernel/Version) ───────────────────────────
 * Windows kennt kein uname() - "Kernel"-Zeile wird stattdessen ueber
 * RtlGetVersion() gebildet (siehe unten). */
typedef struct { char sysname[64]; char release[128]; } OSInfo;

#ifdef _WIN32
/* RtlGetVersion() statt GetVersionEx()/Registry-ProductName: GetVersionEx()
 * unterliegt dem manifestbasierten "Version Lie"-Verhalten (meldet ohne
 * passendes App-Manifest faelschlich Windows 8), RtlGetVersion() (ntdll,
 * seit Jahrzehnten stabil, wenn auch offiziell undokumentiert) liefert die
 * tatsaechliche Version unabhaengig davon. Dynamisch per GetProcAddress
 * geladen (ntdll.dll ist in jedem Windows-Prozess bereits geladen, kein
 * Header/Linker-Abhaengigkeit noetig) - Struct lokal definiert statt
 * <winternl.h> zu inkludieren, um von Header-Unterschieden zwischen
 * Toolchains unabhaengig zu sein. */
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

/* Windows 11 meldet ueber RtlGetVersion() weiterhin Major=10 - erst der
 * Build-Nummer-Sprung auf 22000 markiert den Wechsel. Release-Codenamen
 * (22H2 etc.) sind ebenfalls nur ueber Build-Ranges bestimmbar, dafuer
 * bietet Windows keine direkte API. */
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

/* Der ISA-Level bestimmt die Store-/Load-Breite der Sequential-Kernel
 * und damit die Cache-Bandbreiten direkt: SSE2 128 Bit, AVX2 256 Bit,
 * AVX-512 512 Bit. Bis v5.3 baute Linux mit -march=native (auf Zen5 also
 * AVX-512), Windows mangels -march mit der x86-64-Baseline (SSE2) - ein
 * Faktor 4 allein durch Compilerflags, der jeden Plattformvergleich
 * wertlos machte. Seit v6.0 setzt das Makefile fuer beide Ziele
 * -march=x86-64-v3 (AVX2, verfuegbar ab Haswell und Excavator, also auf
 * praktisch jeder Desktop-CPU im Umlauf). Bewusst nicht v4/AVX-512:
 * Intels 12. bis 14. Generation hat es deaktiviert, ein Vergleich
 * zwischen Zen5 und Raptor Lake wuerde damit Befehlsbreite statt
 * Speicher messen.
 *
 * Der Level wird trotzdem angezeigt, weil ein selbst gebautes Binary
 * (z.B. "make native") davon abweichen kann - ohne die Angabe waeren
 * fremde Screenshots nicht interpretierbar. */
static const char *build_isa_level(void) {
#if defined(__AVX512F__)
    return "x86-64-v4 (AVX-512)";
#elif defined(__AVX2__)
    return "x86-64-v3 (AVX2)";
#elif defined(__SSE4_2__)
    return "x86-64-v2 (SSE4.2)";
#else
    return "x86-64 baseline (SSE2)";
#endif
}

static void print_sysinfo(size_t max_mb, const CacheInfo *c, int threads,
                           int threads_manual) {
    OSInfo u; get_os_info(&u);
    char l1s[16], l2s[16], l3s[16];
    fmt_size(l1s, c->l1); fmt_size(l2s, c->l2); fmt_size(l3s, c->l3);
    char cpu_model[128];
    detect_cpu_model(cpu_model, sizeof(cpu_model));
    double ram_gib = detect_ram_gib();
    printf(BOLD WHITE "  System\n" RESET);
    printf(GRAY "  +- " RESET "CPU         " CYAN "%s\n"    RESET, cpu_model);
    if (ram_gib > 0)
        printf(GRAY "  +- " RESET "RAM         " CYAN "%.0f GiB\n" RESET, ram_gib);
    else
        printf(GRAY "  +- " RESET "RAM         " CYAN "unknown\n" RESET);
    printf(GRAY "  +- " RESET "Kernel      " CYAN "%s %s\n" RESET, u.sysname, u.release);
    /* Heterogene 3D-V-Cache-CPUs haben je CCD unterschiedlich grosse L3 -
     * nur den Groesstwert zu zeigen erweckt den Eindruck, ALLE Kerne
     * saehen 96 MiB. Beide Werte auszuweisen macht sofort klar, warum die
     * Latenzkurve gepinnt werden muss. */
    if (c->l3_min < c->l3) {
        char l3mins[16]; fmt_size(l3mins, c->l3_min);
        printf(GRAY "  +- " RESET "Cache       " CYAN
               "L1 %s  |  L2 %s  |  L3 %s + %s\n" RESET,
               l1s, l2s, l3s, l3mins);
    } else {
        printf(GRAY "  +- " RESET "Cache       " CYAN "L1 %s  |  L2 %s  |  L3 %s\n" RESET,
               l1s, l2s, l3s);
    }
    printf(GRAY "  +- " RESET "Threads     " CYAN "%d%s\n" RESET,
           threads, threads_manual ? " (manual)" : " (auto-detected)");
    printf(GRAY "  +- " RESET "Build       " CYAN "%s\n" RESET, build_isa_level());
    printf(GRAY "  `- " RESET "Max Alloc   " CYAN "%zu MiB\n\n" RESET, max_mb);
}

/* Zeigt den aktuell gewaehlten Testumfang - gleicher Baum-Stil wie
 * print_sysinfo(), damit beide Bloecke optisch als zusammengehoerig
 * wahrgenommen werden. BENCH_SEC wird direkt als globale Variable
 * gelesen (bereits an mehreren Stellen im File so gehandhabt, z.B.
 * g_total/g_done), kein Parameter noetig. */
static void print_testsettings(TestSet set) {
    printf(BOLD WHITE "  Actual Testsettings\n" RESET);
    printf(GRAY "  +- " RESET "Test Set    " CYAN "%s\n" RESET, set_name[set]);
    printf(GRAY "  +- " RESET "Time/Test   " CYAN "%.1fs\n" RESET, BENCH_SEC);
    printf(GRAY "  `- " RESET "Sections    " CYAN "%s\n\n" RESET, set_sections[set]);
}

/* Zeichnet die Test-Set-Auswahl (aktueller Eintrag in BOLD GREEN
 * hervorgehoben, analog zum RAMpage-Vorbild) sowie Tools- und
 * Control-Block. [6]/[7] bleiben bewusst unbelegt/unsichtbar - fuer
 * kuenftige Erweiterungen (Listing verfuegbarer Tests, Einstellungen
 * editieren) reserviert, aber noch nicht implementiert. [8] Advanced
 * Settings ist seit v5.1 belegt (siehe print_advanced_settings()). */
static void print_menu(TestSet set) {
    sep(0, 80);
    printf(BOLD WHITE "  Test Sets\n" RESET);
    sep(0, 80);
    for (int i = 0; i < N_SETS; i++) {
        if (i == (int)set)
            printf(BOLD GREEN "  [%d] %-17s" RESET BOLD GREEN " %s\n" RESET,
                   i + 1, set_name[i], set_desc[i]);
        else
            printf(GRAY "  [%d] " RESET "%-17s" GRAY " %s\n" RESET,
                   i + 1, set_name[i], set_desc[i]);
    }
    printf("\n");
    printf(BOLD WHITE "  Tools\n" RESET);
    sep(0, 80);
    printf(GRAY "  [7] " RESET "%-20s" GRAY " %s\n" RESET,
           "Thread Count", "Change worker thread count for this run");
    printf(GRAY "  [8] " RESET "%-20s" GRAY " %s\n\n" RESET,
           "Advanced Settings", "Command-line flags & performance tips");
    printf(BOLD WHITE "  Control\n" RESET);
    sep(0, 80);
    printf(GRAY "  [0] " RESET "Start Test\n");
    printf(GRAY "  [9] " RESET "Exit\n\n");
    printf(BOLD YELLOW "  Selection: " RESET);
    fflush(stdout);
}

/* Loescht Bildschirm + Scrollback und setzt den Cursor nach oben links -
 * das Menue wird bei jeder Eingabe komplett neu gezeichnet statt
 * angehaengt, sonst scrollt die Auswahl bei mehrfachem Umschalten aus
 * dem Bild. WICHTIG: darf ausschliesslich innerhalb der Menueschleife
 * aufgerufen werden. Nach [0] Start Test wird kein einziges Mal mehr
 * geloescht - sonst wuerden Testergebnisse nach Laufende weggewischt,
 * sobald man (was main() bewusst nicht tut) zurueck ins Menue ginge. */
static void clear_screen(void) { printf("\033[2J\033[3J\033[H"); }

/* Menuepunkt [8] Advanced Settings - zeigt Kommandozeilen-Flags und den
 * Performance-Tipp, die bis v5.0 statisch am Ende JEDES Testlaufs
 * abgedruckt wurden (siehe Changelog v5.1). Da sich dieser Text zwischen
 * Laeufen nie aendert, steht er jetzt nur noch auf Anfrage im Menue -
 * die eigentliche Testausgabe endet direkt mit der Zusammenfassung.
 * Wartet auf Enter und kehrt dann zurueck; fgets()-Rueckgabe wird
 * bewusst ignoriert - bei EOF faengt der naechste fgets()-Aufruf in
 * menu_loop() das ohnehin sauber ab (kein Sonderfall noetig). */
static void print_advanced_settings(void) {
    clear_screen();
    print_header();
    sep(0, 80);
    printf(BOLD WHITE "  Advanced Settings & Tips\n" RESET);
    sep(0, 80);
    printf(GRAY
           "  ./RAMmler -fast         -- faster run (0.5s/test)\n"
           "  ./RAMmler 1024          -- max 1 GiB buffer\n"
           "  ./RAMmler -y            -- skip menu (for scripts)\n"
           "  ./RAMmler -t 1          -- force single-threaded (compare)\n"
           "  ./RAMmler -s seq        -- run only sequential tests\n"
           "  ./RAMmler -y -s rnd     -- scripted random-only run\n"
           "  ./RAMmler --nolog       -- do not write CSV log files\n"
           "\n"
           "  Results are written to " LOG_DIR_SUMMARY "/ and "
           LOG_DIR_COMPLETE "/\n"
           "  as CSV (';' separated, decimal comma).\n"
           "\n"
           "  Tip: root + performance governor for more precise values\n"
           "        sudo taskset -c 0 ./RAMmler\n" RESET);
    printf("\n" GRAY "  Press Enter to return to the menu..." RESET);
    fflush(stdout);
    char line[64];
    if (fgets(line, sizeof(line), stdin)) { /* Inhalt irrelevant, nur auf Enter warten */ }
}

/* ─── Fortschritt ────────────────────────────────────────────────── */
static int g_total, g_done;
static void progress(const char *mode, const char *op, const char *szlbl) {
    g_done++;
    printf(GRAY "  [%2d/%2d]  %-12s  %-8s  %-9s...    " RESET "\r",
           g_done, g_total, mode, op, szlbl);
    fflush(stdout);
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

    for (int i = 0; i < N_SIZES; i++) {
        if (!rows[i].valid) continue;
        char szlbl[16]; fmt_size(szlbl, TEST_SIZES[i]);
        double r = show_seq ? rows[i].seq_read  : rows[i].rnd_read;
        double w = show_seq ? rows[i].seq_write : rows[i].rnd_write;
        double c = show_seq ? rows[i].seq_copy  : rows[i].rnd_copy;
        /* Farbe pro Zeile nach tatsaechlicher Cache-Ebene der Testgroesse -
         * konsistent mit Zusammenfassung und Latenz-Kurve, statt eines
         * pro Tabelle unabhaengigen Prozent-vom-Max-Schemas. */
        const char *col = lvl_color[cache_level_of(TEST_SIZES[i], cache)];
        printf("  " GRAY "%-9s" RESET "  ", szlbl);
        printf("%s%8.3f     " RESET, col, r);
        printf("%s%8.3f     " RESET, col, w);
        printf("%s%8.3f     " RESET, col, c);
        printf("\n");
    }
}

static void print_latency(size_t max_alloc_bytes, double out_lats[N_LAT],
                           const CacheInfo *cache) {
    /* Labels passend zu LAT_SIZES[] */
    const char *lat_labels[] = {
        " 16 KiB"," 32 KiB"," 48 KiB"," 64 KiB","128 KiB","256 KiB","512 KiB",
        "  1 MiB","  2 MiB","  4 MiB","  6 MiB","  8 MiB"," 12 MiB"," 16 MiB",
        " 24 MiB"," 32 MiB"," 48 MiB"," 64 MiB"," 96 MiB","128 MiB",
        "192 MiB","256 MiB","384 MiB","512 MiB",
        "768 MiB","  1 GiB","  2 GiB"
    };
    double max_lat = 0;
    int measured = 0;
    for (int i = 0; i < N_LAT; i++) {
        out_lats[i] = -1.0;
        if (LAT_SIZES[i] > max_alloc_bytes) continue;
        progress("Latency", "Curve", lat_labels[i]);
        out_lats[i] = bench_latency_pinned(LAT_SIZES[i], cache);
        measured++;
        if (out_lats[i] > max_lat) max_lat = out_lats[i];
    }
    sep(0, 80);
    /* Bei heterogenem L3 ist der Zusatz keine Kosmetik: ohne ihn waere aus
     * dem Screenshot nicht ersichtlich, auf welcher der beiden
     * Cache-Domains die Kurve entstanden ist - und genau das war die
     * Fehlerquelle, die das Pinning behebt. */
    if (cache->l3_min < cache->l3) {
        /* fmt_size() padded auf feste Spaltenbreite - im Fliesstext
         * ergaebe das doppelte Leerzeichen, daher hier abschneiden. */
        char big[16]; fmt_size(big, cache->l3);
        const char *bigp = big; while (*bigp == ' ') bigp++;
        printf(BOLD WHITE "  Latency Curve  " GRAY
               "(Pointer Chasing, pinned to %s L3 domain)\n" RESET, bigp);
    } else {
        printf(BOLD WHITE "  Latency Curve  " GRAY "(Pointer Chasing)\n" RESET);
    }
    sep(0, 80);
    for (int i = 0; i < N_LAT; i++) {
        if (out_lats[i] < 0) continue;
        double lat = out_lats[i];
        /* Farbe nach tatsaechlicher Cache-Ebene der Testgroesse statt
         * fixer ns-Schwellen - konsistent mit Bandbreitentabellen und
         * Zusammenfassung. */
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
    (void)measured;
}

/* ─── CSV-Export ─────────────────────────────────────────────────────
 *
 * Geschrieben wird ERST nach vollstaendigem Testlauf, direkt vor dem
 * Freigeben der Puffer - alle Werte liegen dann bereits in rows[],
 * lats[] und sum[] vor, es wird nichts nachgemessen. Ein
 * Schreibfehler (kein Schreibrecht im Arbeitsverzeichnis, volle Platte)
 * bricht den Lauf nicht ab: die Ergebnisse stehen zu diesem Zeitpunkt
 * schon vollstaendig im Terminal, ein Abbruch wuerde nur die
 * Bildschirmausgabe entwerten. Stattdessen Hinweiszeile.
 *
 * Nicht gemessene Werte werden als LEERE Zelle geschrieben, nicht als
 * "n/a" oder 0: die Spaltenstruktur bleibt damit ueber alle Test-Sets
 * hinweg identisch (ein Latency-Only-Lauf hat dieselben Spalten wie ein
 * All-Tests-Lauf), und Tabellenkalkulationen ignorieren leere Zellen in
 * Diagrammen und Mittelwerten, waehrend 0 die Skalen verzerren wuerde. */

/* ';' im Freitext (CPU-Modell, Kernel-String) wuerde die Spalten
 * verschieben - daher durch ',' ersetzt. */
static const char *csv_text(char *buf, size_t n, const char *s) {
    size_t i = 0;
    if (n == 0) return buf;
    for (; s[i] && i + 1 < n; i++) buf[i] = (s[i] == ';') ? ',' : s[i];
    buf[i] = '\0';
    return buf;
}

/* Zahl mit Dezimalkomma; negative Werte gelten als "nicht gemessen" und
 * ergeben eine leere Zelle. Die Ersetzung ist zulaessig, weil das
 * Programm die Locale nie umstellt und printf daher immer '.' liefert. */
static const char *csv_num(char *buf, size_t n, double v, int prec) {
    if (n == 0) return buf;
    if (v < 0) { buf[0] = '\0'; return buf; }
    snprintf(buf, n, "%.*f", prec, v);
    for (char *p = buf; *p; p++) if (*p == '.') *p = ',';
    return buf;
}

/* Groessenlabel ohne die Spaltenpolsterung von fmt_size_precise() und
 * ebenfalls mit Dezimalkomma (z.B. "1,5 GiB"). Die maschinenlesbare
 * Groesse steht ohnehin als Byte-Zahl in der Nachbarspalte. */
static const char *csv_size(char *buf, size_t n, size_t sz) {
    char tmp[16];
    fmt_size_precise(tmp, sz);
    const char *p = tmp;
    while (*p == ' ') p++;
    snprintf(buf, n, "%s", p);
    for (char *q = buf; *q; q++) if (*q == '.') *q = ',';
    return buf;
}

/* Rueckgabe: 1 = Verzeichnis existiert danach. EEXIST ist der Normalfall
 * ab dem zweiten Lauf und kein Fehler. */
static int ensure_dir(const char *path) {
#ifdef _WIN32
    if (_mkdir(path) == 0) return 1;
#else
    if (mkdir(path, 0755) == 0) return 1;
#endif
    return (errno == EEXIST);
}

/* Dateiname: RAMmler_TTMMJJ_HHMM.csv (12.08.26 15:52 -> 120826_1552).
 * Beide Zeitstempel entstehen aus EINEM time()-Aufruf, sonst koennten
 * Dateiname und Kopfzeile bei einem Minutenwechsel auseinanderlaufen. */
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

/* Zwei Laeufe innerhalb derselben Minute wuerden sonst auf denselben
 * Dateinamen fallen und der zweite den ersten ueberschreiben - genau der
 * Fall bei kurzen -fast-Vergleichslaeufen. Bei Kollision wird "_2",
 * "_3", ... angehaengt; das Grundschema bleibt unveraendert. */
static void log_path(char *out, size_t n, const char *dir, const char *stamp) {
    snprintf(out, n, "%s/RAMmler_%s.csv", dir, stamp);
    for (int i = 2; i < 100; i++) {
        FILE *probe = fopen(out, "r");
        if (!probe) return;
        fclose(probe);
        snprintf(out, n, "%s/RAMmler_%s_%d.csv", dir, stamp, i);
    }
}

/* Kopfblock - in BEIDEN Dateien identisch, damit auch die reine
 * Zusammenfassung ohne die Vollversion interpretierbar bleibt (Screenshot-
 * Ersatz: CPU, Cache-Groessen, Threadzahl und ISA-Level bestimmen die
 * Zahlen mindestens so stark wie der RAM selbst). */
static void csv_write_meta(FILE *f, const CacheInfo *c, int threads,
                            int threads_manual, TestSet set, size_t max_mb,
                            const char *stamp_human) {
    OSInfo u; get_os_info(&u);
    char cpu_model[128];
    detect_cpu_model(cpu_model, sizeof(cpu_model));
    double ram_gib = detect_ram_gib();
    char t1[192], t2[192], s1[32], s2[32], s3[32], num[32];

    fprintf(f, "RAMmler;v6.1\n");
    fprintf(f, "Timestamp;%s\n", stamp_human);
    fprintf(f, "CPU;%s\n", csv_text(t1, sizeof(t1), cpu_model));
    if (ram_gib > 0) fprintf(f, "RAM;%s GiB\n", csv_num(num, sizeof(num), ram_gib, 0));
    else             fprintf(f, "RAM;unknown\n");
    snprintf(t2, sizeof(t2), "%s %s", u.sysname, u.release);
    fprintf(f, "Kernel;%s\n", csv_text(t1, sizeof(t1), t2));
    fprintf(f, "Cache L1;%s\n", csv_size(s1, sizeof(s1), c->l1));
    fprintf(f, "Cache L2;%s\n", csv_size(s2, sizeof(s2), c->l2));
    /* Bei heterogenen CCDs beide Werte, analog zum System-Block auf dem
     * Bildschirm - ohne den Zusatz waere aus der Datei nicht ersichtlich,
     * dass nur ein Teil der Kerne den grossen L3 sieht. */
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
    fprintf(f, "Build;%s\n", build_isa_level());
    fprintf(f, "Test Set;%s\n", set_name[set]);
    fprintf(f, "Time/Test;%s s\n", csv_num(num, sizeof(num), BENCH_SEC, 1));
    fprintf(f, "Max Alloc;%llu MiB\n", (unsigned long long)max_mb);
    fprintf(f, "\n");
}

/* Zusammenfassung - steht in beiden Dateien, in summary_logs als
 * einziger Datenblock. */
static void csv_write_summary(FILE *f, const SumRow *sum) {
    char sz[32], n1[32], n2[32], n3[32], n4[32], n5[32], n6[32], n7[32];
    fprintf(f, "Summary (bandwidth in GB/s, latency in ns)\n");
    fprintf(f, "Level;Size;Bytes;Threads;Buffer;"
               "SeqRead;SeqWrite;SeqCopy;RndRead;RndWrite;RndCopy;Latency\n");
    for (int l = 0; l < 4; l++) {
        if (!sum[l].valid) continue;
        const BWRow *b = &sum[l].bw;
        int bw = sum[l].bw.valid;
        fprintf(f, "%s;%s;%llu;", lvl_name[l],
                csv_size(sz, sizeof(sz), sum[l].size),
                (unsigned long long)sum[l].size);
        if (bw) fprintf(f, "%d;", sum[l].threads);
        else    fprintf(f, ";");
        fprintf(f, "%s;", sum[l].priv ? "private" : "shared");
        fprintf(f, "%s;%s;%s;%s;%s;%s;%s\n",
                csv_num(n1, sizeof(n1), bw ? b->seq_read  : -1.0, 3),
                csv_num(n2, sizeof(n2), bw ? b->seq_write : -1.0, 3),
                csv_num(n3, sizeof(n3), bw ? b->seq_copy  : -1.0, 3),
                csv_num(n4, sizeof(n4), bw ? b->rnd_read  : -1.0, 3),
                csv_num(n5, sizeof(n5), bw ? b->rnd_write : -1.0, 3),
                csv_num(n6, sizeof(n6), bw ? b->rnd_copy  : -1.0, 3),
                csv_num(n7, sizeof(n7), sum[l].lat, 2));
    }
    /* Ohne diesen Hinweis waere die Size-Spalte fuer L1/L2
     * missverstaendlich: dort steht die Groesse JE THREAD, das Aggregat
     * ist die Summe ueber alle Threads. */
    fprintf(f, "Note;L1/L2 size is per thread (private buffer), "
               "aggregate = sum over threads\n");
}

/* Vollstaendige Sweep-Tabelle. Sequential und Random stehen in EINER
 * Tabelle nebeneinander statt in zwei Bloecken - beide teilen sich die
 * Groessenachse, so laesst sich je Zeile direkt vergleichen. */
static void csv_write_bandwidth(FILE *f, const BWRow *rows, const CacheInfo *c) {
    char sz[32], n1[32], n2[32], n3[32], n4[32], n5[32], n6[32];
    fprintf(f, "Bandwidth sweep (GB/s)\n");
    fprintf(f, "Size;Bytes;Level;"
               "SeqRead;SeqWrite;SeqCopy;RndRead;RndWrite;RndCopy\n");
    for (int i = 0; i < N_SIZES; i++) {
        if (!rows[i].valid) continue;
        fprintf(f, "%s;%llu;%s;%s;%s;%s;%s;%s;%s\n",
                csv_size(sz, sizeof(sz), TEST_SIZES[i]),
                (unsigned long long)TEST_SIZES[i],
                lvl_name[cache_level_of(TEST_SIZES[i], c)],
                csv_num(n1, sizeof(n1), rows[i].seq_read,  3),
                csv_num(n2, sizeof(n2), rows[i].seq_write, 3),
                csv_num(n3, sizeof(n3), rows[i].seq_copy,  3),
                csv_num(n4, sizeof(n4), rows[i].rnd_read,  3),
                csv_num(n5, sizeof(n5), rows[i].rnd_write, 3),
                csv_num(n6, sizeof(n6), rows[i].rnd_copy,  3));
    }
    /* Die Zeilenbeschriftung nennt die GESAMTgroesse; welche Cache-Ebene
     * ein Thread tatsaechlich trifft, bestimmt Groesse/Threads. Ohne den
     * Hinweis wuerde die Level-Spalte in der Datei ueberinterpretiert -
     * genau der Punkt, weswegen die Zusammenfassung seit v6.0
     * eigenstaendig misst. */
    fprintf(f, "Note;Level refers to total size; each thread works on "
               "size/threads (see summary for per-level measurements)\n");
}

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

/* Schreibt beide Dateien. Rueckgabe: 1 = beide geschrieben, 0 = mindestens
 * eine nicht (Pfade in out_* sind dann nur teilweise gefuellt). */
static int csv_write_logs(const BWRow *rows, const double *lats,
                           const SumRow *sum, const CacheInfo *cache,
                           int threads, int threads_manual, TestSet set,
                           size_t max_mb, int run_seq, int run_rnd, int run_lat,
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
            csv_write_meta(f, cache, threads, threads_manual, set, max_mb, human);
            csv_write_summary(f, sum);
            fclose(f);
        } else { out_sum[0] = '\0'; ok = 0; }
    } else ok = 0;

    if (ensure_dir(LOG_DIR_COMPLETE)) {
        log_path(out_full, out_full_n, LOG_DIR_COMPLETE, stamp);
        FILE *f = fopen(out_full, "w");
        if (f) {
            csv_write_meta(f, cache, threads, threads_manual, set, max_mb, human);
            /* Bloecke, zu denen es keine Messung gab, entfallen ganz -
             * eine Kopfzeile ohne Datenzeilen darunter waere in einer
             * Tabellenkalkulation nur irrefuehrend. */
            if (run_seq || run_rnd) {
                csv_write_bandwidth(f, rows, cache);
                fprintf(f, "\n");
            }
            if (run_lat) {
                csv_write_latency(f, lats, cache);
                fprintf(f, "\n");
            }
            csv_write_summary(f, sum);
            fclose(f);
        } else { out_full[0] = '\0'; ok = 0; }
    } else ok = 0;

    return ok;
}

#ifdef _WIN32
/* Windows-Konsolen unterstuetzen ANSI-Escape-Codes erst nach explizitem
 * Opt-in (Windows 10+) - ohne das erscheinen die Farbcodes als Rohtext.
 * Zusaetzlich steht die Ausgabe-Codepage standardmaessig NICHT auf UTF-8
 * (meist 850/1252) -> die UTF-8-kodierten Box-/Balkenzeichen (─═█░ etc.)
 * im Programm wuerden sonst als Mojibake fehlinterpretiert. CP_UTF8 behebt
 * das. Gleiches Muster wie schon in RAMpage (ram_enable_ansi_console). */
static void enable_ansi_console(void) {
    SetConsoleOutputCP(CP_UTF8);
    HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    if (h == INVALID_HANDLE_VALUE) return;
    DWORD mode = 0;
    if (!GetConsoleMode(h, &mode)) return;
    SetConsoleMode(h, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
}
#endif

#ifdef _WIN32
/* Ohne das schliesst sich das Konsolenfenster bei Doppelklick-Start sofort
 * nach Programmende - der Nutzer sieht das Ergebnis nie. Wird an jedem
 * Exit-Pfad in main() aufgerufen (frueher Abbruch, Allokationsfehler,
 * regulaeres Ende). Unter Linux nicht noetig, da dort ueblicherweise aus
 * einem bereits offenen Terminal heraus gestartet wird. */
static void win_pause_exit(void) {
    printf(GRAY "\n  Press any key to exit..." RESET);
    fflush(stdout);
    getchar();
}
#endif

/* Interaktives Menue (loest die alte "Start test? [y/N]"-Abfrage ab) -
 * zeichnet bei jeder Eingabe komplett neu, erlaubt Umschalten des
 * Test-Sets per [1]-[4], startet per [0], beendet per [9]. Rueckgabe:
 * 1 = Start Test, 0 = Exit oder EOF.
 * EOF-Behandlung ist kein Nice-to-have: ohne sie wuerde fgets() bei
 * geschlossenem/umgeleitetem stdin (z.B. `./RAMmler < /dev/null`, Pipes,
 * CI-Laeufe ohne TTY) dauerhaft 0 Bytes liefern - die Schleife wuerde
 * endlos drehen und eine CPU voll auslasten, statt sauber zu beenden. */
/* Menuepunkt [7] - die Threadzahl war bisher nur ueber -t erreichbar.
 * Seit v6.0 bestimmt sie mit, welche Cache-Ebene die Sweep-Tabelle je
 * Zeile trifft (Chunk = Groesse/Threads) und wie breit die
 * L1/L2-Zusammenfassung aggregiert - damit wird sie zur zentralen
 * Stellschraube und gehoert erreichbar, ohne die Kommandozeile zu
 * kennen. Rueckgabe: neue Threadzahl, oder die alte bei ungueltiger
 * bzw. leerer Eingabe. */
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

static int menu_loop(size_t max_mb, const CacheInfo *cache, int *threads,
                      int *threads_manual, int hw_threads, TestSet *set) {
    char line[64];
    for (;;) {
        clear_screen();
        print_header();
        print_sysinfo(max_mb, cache, *threads, *threads_manual);
        print_testsettings(*set);
        print_menu(*set);

        if (!fgets(line, sizeof(line), stdin)) return 0;  /* EOF */

        switch (line[0]) {
            case '1': *set = SET_ALL; break;
            case '2': *set = SET_SEQ; break;
            case '3': *set = SET_RND; break;
            case '4': *set = SET_LAT; break;
            case '7': {
                int nt = prompt_thread_count(*threads, hw_threads);
                /* Nur als "manual" markieren, wenn sich der Wert
                 * tatsaechlich von der Erkennung unterscheidet - sonst
                 * behauptet der System-Block eine manuelle Wahl, wo der
                 * Nutzer nur bestaetigt hat. */
                *threads = nt;
                *threads_manual = (nt != hw_threads);
                break;
            }
            case '8': print_advanced_settings(); break;
            case '0': return 1;
            case '9': return 0;
            default:  break;  /* ungueltige Eingabe - Menue wird neu gezeichnet */
        }
    }
}

/* ─── main ───────────────────────────────────────────────────────── */

int main(int argc, char *argv[]) {
#ifdef _WIN32
    enable_ansi_console();
#endif
    /* Default folgt der groessten Testgroesse (seit v6.1 2 GiB statt
     * 4 GiB) - ein hoeheres Limit wuerde nur eine groessere Zahl im
     * System-Block anzeigen, ohne dass eine Testgroesse davon Gebrauch
     * macht. */
    size_t  max_mb          = 2048;
    int     fast            = 0;
    int     skip_menu       = 0;
    int     threads_override = 0;
    /* CSV-Protokoll ist Standardverhalten - --nolog fuer Laeufe, die
     * nichts im Dateisystem hinterlassen sollen (schreibgeschuetztes
     * Verzeichnis, wiederholte Skript-Laeufe, Fremdrechner). */
    int     write_logs      = 1;
    TestSet set             = SET_ALL;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-fast") == 0 || strcmp(argv[i], "--fast") == 0)
            fast = 1;
        else if (strcmp(argv[i], "--nolog") == 0)
            write_logs = 0;
        else if (strcmp(argv[i], "-y") == 0 || strcmp(argv[i], "--yes") == 0)
            skip_menu = 1;
        else if ((strcmp(argv[i], "-t") == 0 || strcmp(argv[i], "--threads") == 0)
                 && i + 1 < argc)
            threads_override = atoi(argv[++i]);
        else if ((strcmp(argv[i], "-s") == 0 || strcmp(argv[i], "--set") == 0)
                 && i + 1 < argc) {
            const char *s = argv[++i];
            if      (strcmp(s, "all") == 0) set = SET_ALL;
            else if (strcmp(s, "seq") == 0) set = SET_SEQ;
            else if (strcmp(s, "rnd") == 0) set = SET_RND;
            else if (strcmp(s, "lat") == 0) set = SET_LAT;
            else {
                fprintf(stderr, "Unknown test set '%s' (use all/seq/rnd/lat).\n", s);
#ifdef _WIN32
                win_pause_exit();
#endif
                return 1;
            }
        }
        else
            max_mb = (size_t)atoi(argv[i]);
    }
    if (fast) BENCH_SEC = 0.5;
    /* Fester Seed statt time(NULL): die Zeigerkette der Latenzmessung
     * wird damit bei jedem Lauf identisch permutiert, zwei Laeufe auf
     * derselben Maschine sind also direkt vergleichbar. Mit Uhrzeit-Seed
     * unterschieden sich Laeufe um das Rauschen unterschiedlicher
     * Permutationen, was Regressionsvergleiche unnoetig erschwerte. Fuer
     * eine Zufallspermutation ist die Reproduzierbarkeit ein Vorteil,
     * kein Verlust - gebraucht wird nur, DASS die Kette unvorhersehbar
     * fuer den Prefetcher ist, nicht dass sie jedesmal anders ist. */
    srand(0x5A5A5A5Au);

    /* Kernanzahl: -t/--threads override, sonst automatische Erkennung.
     * Obergrenze 256 als Sicherheitsnetz gegen die VLA-basierten Thread-
     * Arrays in run_*_mt() bei versehentlicher Fehleingabe. */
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

    /* Fairness-Punkt fuer den DRAM-Vergleich: 8x L3-Groesse. Damit
     * bekommen unterschiedliche L3-Groessen (z.B. 96 MiB beim 9800X3D
     * vs. 16 MiB beim 8700F) einen proportional vergleichbaren
     * Messpunkt in der Zusammenfassung, statt einfach "die groesste
     * verfuegbare Test-Size" zu nehmen. Bewusst 8x statt 16x: bei 16x
     * liegen die resultierenden Latenzwerte spuerbar hoeher als das, was
     * Tools wie AIDA64 fuer denselben RAM anzeigen (dort meist naeher an
     * echten JEDEC-Timings statt sehr tief im DRAM-Bereich gemessen) -
     * ein weniger informierter Nutzer koennte faelschlich denken, die
     * eigene Konfiguration sei schlechter als sie ist. 8x liegt immer
     * noch sicher jenseits der L3-Grenze (also echt im DRAM-Bereich),
     * aber naeher an vergleichbaren Referenzwerten. */
    /* Bezugsgroesse ist die AGGREGIERTE L3-Menge, nicht die groesste
     * einzelne Domain: auf Mehr-CCD-CPUs verteilt sich ein geteilter
     * Puffer ueber alle CCDs, es steht also die Summe aller L3-Caches
     * als Fangnetz zur Verfuegung. Beim 9950X3D (96 + 32 MiB) ergab der
     * alte Bezug auf 96 MiB einen Puffer von 768 MiB, von dem je CCD nur
     * 384 MiB gegen 96 bzw. 32 MiB L3 standen - zu wenig Ueberzeichnung.
     * Sichtbare Folge: der DRAM-SeqRead lag mit 105,3 GB/s ueber dem
     * theoretischen Maximum von 102,4 GB/s fuer DDR5-6400 Dual-Channel,
     * war also nachweislich noch teilweise cache-resident. Mit 8 x
     * 128 MiB = 1 GiB stimmt das Verhaeltnis. */
    size_t dram_target = cache.l3_total * 8;
    if (dram_target > max_size) dram_target = max_size;
    int dram_valid = (dram_target > cache.l3_total);

    /* Menue vs. Skriptbetrieb: -y ueberspringt das interaktive Menue und
     * startet direkt mit dem per -s gewaehlten (oder per Default:
     * SET_ALL) Test-Set - z.B. "-y -s rnd" fuer einen vollautomatischen
     * Random-Only-Lauf ohne Interaktion. Ohne -y entscheidet menu_loop()
     * sowohl ueber das Set als auch darueber, ob ueberhaupt gestartet
     * wird ([9] Exit beendet hier sauber, ohne dass ueberhaupt ein
     * Puffer alloziert wurde). Da menu_loop() Header+Sysinfo selbst
     * zeichnet, werden sie im Skriptbetrieb (-y) hier manuell einmal
     * ausgegeben - sonst fehlt bei automatisierten Laeufen jeglicher
     * Hardware-Kontext im Output. */
    if (skip_menu) {
        print_header();
        print_sysinfo(max_mb, &cache, threads, threads_manual);
        print_testsettings(set);
        printf("\n");
    } else {
        int hw_threads = detect_core_count();
        if (hw_threads < 1) hw_threads = 1;
        if (!menu_loop(max_mb, &cache, &threads, &threads_manual, hw_threads, &set)) {
#ifdef _WIN32
            win_pause_exit();
#endif
            return 0;
        }
        printf("\n");
    }

    int run_seq = (set == SET_ALL || set == SET_SEQ);
    int run_rnd = (set == SET_ALL || set == SET_RND);
    int run_lat = (set == SET_ALL || set == SET_LAT);

    /* Puffer werden nur alloziert, wenn Sequential- oder Random-Tests
     * ueberhaupt laufen - im Latency-Only-Modus alloziert
     * bench_latency() ihren Speicher selbst, die hier sonst reservierten
     * 2x Puffergroesse (Default: 2x 2 GiB) waeren komplett ungenutzt und
     * wuerden den Modus auf RAM-knappen Systemen unnoetig einschraenken.
     * free(NULL) ist unproblematisch, daher kein Sonderfall am Ende
     * noetig. */
    char *buf_a = NULL, *buf_b = NULL;
    if (run_seq || run_rnd) {
        buf_a = (char *)malloc(max_size);
        buf_b = (char *)malloc(max_size);
        if (!buf_a || !buf_b) {
            fprintf(stderr,"Allocation failed (%zu MiB).\n"
                    "Use a smaller limit: ./RAMmler <MiB>\n", max_mb);
            free(buf_a); free(buf_b);
#ifdef _WIN32
            win_pause_exit();
#endif
            return 1;
        }
        memset(buf_a, 0xAA, max_size);
        memset(buf_b, 0x55, max_size);
    }

    int n_valid = 0;
    for (int i = 0; i < N_SIZES; i++)
        if (TEST_SIZES[i] <= max_mb*MB) n_valid++;

    /* Anzahl der tatsaechlich gemessenen Latenz-Groessen - print_latency()
     * ueberspringt LAT_SIZES-Eintraege oberhalb max_size stillschweigend
     * (kein progress()-Aufruf), ein pauschales N_LAT wuerde den Zaehler
     * daher nie ganz auf [N/N] auflaufen lassen. */
    int n_lat_valid = 0;
    for (int i = 0; i < N_LAT; i++)
        if (LAT_SIZES[i] <= max_size) n_lat_valid++;

    int per_size   = (run_seq ? 3 : 0) + (run_rnd ? 3 : 0);
    /* Die Zusammenfassung wird seit v6.0 eigenstaendig gemessen (vier
     * Ebenen statt nur des DRAM-Punkts), entsprechend zaehlt der
     * Fortschritt vier Bloecke. */
    int sum_steps  = (run_seq ? 3 : 0) + (run_rnd ? 3 : 0) + (run_lat ? 1 : 0);
    g_total = n_valid * per_size + (run_lat ? n_lat_valid : 0) + sum_steps * 4;
    g_done  = 0;

    BWRow rows[N_SIZES];

    for (int i = 0; i < N_SIZES; i++) {
        size_t sz = TEST_SIZES[i];
        rows[i].valid = 0;
        /* Alle Metrikfelder explizit auf -1.0, nicht uninitialisiert
         * lassen - die Zusammenfassung liest diese Felder unabhaengig
         * vom Test-Set und muss "nicht gemessen" sauber erkennen
         * koennen (siehe BWRow-Definition weiter oben). */
        rows[i].seq_read = rows[i].seq_write = rows[i].seq_copy = -1.0;
        rows[i].rnd_read = rows[i].rnd_write = rows[i].rnd_copy = -1.0;
        if (sz > max_mb*MB) continue;
        rows[i].valid = 1;
        char szlbl[16]; fmt_size(szlbl, sz);

        /* Multi-Threading gilt fuer alle Cache-Ebenen inkl. L1/L2 (seit
         * v4.6 Standardverhalten, zuvor nur oberhalb L2 mit optionalem
         * -a-Flag). L1/L2 sind zwar pro-Kern-private Ressourcen, aber ein
         * aggregierter Multi-Core-Wert ("N Kerne liefern gleichzeitig
         * L1-resident Durchsatz") ist ein eigenstaendiges, valides Mass -
         * nur eben ein anderes als "Durchsatz eines einzelnen Kerns". */
        int t = (threads > 1) ? threads : 1;

        if (run_seq) {
            progress("Sequential","Read",  szlbl); rows[i].seq_read  = run_read_mt (seq_read_bench,  buf_a, sz, t);
            progress("Sequential","Write", szlbl); rows[i].seq_write = run_write_mt(seq_write_bench, buf_a, sz, t);
            progress("Sequential","Copy",  szlbl); rows[i].seq_copy  = run_copy_mt (seq_copy_bench,  buf_b, buf_a, sz, t);
        }
        if (run_rnd) {
            progress("Random",    "Read",  szlbl); rows[i].rnd_read  = run_read_mt (rnd_read_bench,  buf_a, sz, t);
            progress("Random",    "Write", szlbl); rows[i].rnd_write = run_write_mt(rnd_write_bench, buf_a, sz, t);
            progress("Random",    "Copy",  szlbl); rows[i].rnd_copy  = run_copy_mt (rnd_copy_bench,  buf_b, buf_a, sz, t);
        }
    }

    /* ─── Zusammenfassung: ebenen-spezifische Messung ────────────────
     *
     * Die Sweep-Tabelle oben teilt eine Gesamtgroesse S auf T Threads
     * auf, jeder bekommt S/T. Fuer DRAM ist das richtig, fuer L1 und L2
     * grundsaetzlich nicht: beide Caches sind privat pro Kern, also
     * bestimmt S/T und nicht S, welche Ebene gemessen wird. Auf einem
     * 9950X3D mit 32 Threads misst die 48-KiB-Zeile 1,5 KiB je Kern
     * (Schleifen-Overhead) und die 1-MiB-Zeile 32 KiB je Kern (L1,
     * beschriftet als L2). Bis v5.3 uebernahm die Zusammenfassung genau
     * diese Zeilen und erbte damit den Fehler - sichtbar daran, dass die
     * L1-Zeile unter der L2-Zeile lag.
     *
     * Deshalb misst die Zusammenfassung seit v6.0 eigenstaendig, je
     * Ebene mit der passenden Strategie:
     *   L1, L2  privater Puffer je Thread in Cache-Groesse, Aggregat =
     *           Summe (Modell von AIDA64 und Intel MLC, dadurch erstmals
     *           mit deren Werten vergleichbar)
     *   L3      geteilter Puffer in L3-Groesse, auf Threads aufgeteilt -
     *           L3 ist real pro CCD geteilt
     *   DRAM    geteilter Puffer bei 8x aggregierter L3-Groesse
     *
     * Kosten sind vier Messbloecke statt einem; dafuer stehen in der
     * Zusammenfassung erstmals Werte, deren Zeilenbeschriftung mit der
     * tatsaechlich gemessenen Ebene uebereinstimmt. */
    SumRow sum[4];
    for (int l = 0; l < 4; l++) {
        sum[l].bw.valid = 0;
        sum[l].bw.seq_read = sum[l].bw.seq_write = sum[l].bw.seq_copy = -1.0;
        sum[l].bw.rnd_read = sum[l].bw.rnd_write = sum[l].bw.rnd_copy = -1.0;
        sum[l].lat = -1.0; sum[l].size = 0; sum[l].threads = 0;
        sum[l].priv = (l < 2); sum[l].valid = 0;
    }
    sum[0].size = cache.l1;
    sum[1].size = cache.l2;
    sum[2].size = cache.l3;
    sum[3].size = dram_target;

    {
        int base_t = (threads > 1) ? threads : 1;
        const char *lvlname[4] = { "Summary L1", "Summary L2",
                                   "Summary L3", "Summary DRAM" };
        for (int l = 0; l < 4; l++) {
            size_t sz = sum[l].size;
            if (sz == 0) continue;
            if (l == 3 && !dram_valid) continue;

            /* Privat: threads*size muss in den Puffer passen, sonst wird
             * die Threadzahl reduziert. Geteilt: die Groesse selbst muss
             * hineinpassen. Bei sehr kleinem -m kann eine Ebene damit
             * ganz entfallen, statt ueber den Puffer hinauszuschreiben. */
            int t = base_t;
            int bw_ok = 1;
            if (run_seq || run_rnd) {
                if (sum[l].priv) {
                    t = private_threads_for(sz, max_size, base_t);
                    if (t <= 0) bw_ok = 0;
                } else if (sz > max_size) {
                    bw_ok = 0;
                }
            }
            /* Passt die Ebene nicht in den Puffer, entfaellt nur die
             * Bandbreite - die Latenz alloziert ihren Speicher selbst
             * und bleibt messbar. Im Latency-Only-Modus sind die
             * Hauptpuffer ohnehin NULL, dort greifen die Grenzen gar
             * nicht erst. */
            if (!bw_ok && !run_lat) continue;
            sum[l].threads  = bw_ok ? t : 0;
            sum[l].valid    = 1;
            sum[l].bw.valid = bw_ok;

            char szlbl[16]; fmt_size_precise(szlbl, sz);
            if (run_seq && bw_ok) {
                progress(lvlname[l], "Read",  szlbl);
                sum[l].bw.seq_read  = sum[l].priv
                    ? run_read_private (seq_read_bench,  buf_a, sz, t)
                    : run_read_mt      (seq_read_bench,  buf_a, sz, t);
                progress(lvlname[l], "Write", szlbl);
                sum[l].bw.seq_write = sum[l].priv
                    ? run_write_private(seq_write_bench, buf_a, sz, t)
                    : run_write_mt     (seq_write_bench, buf_a, sz, t);
                progress(lvlname[l], "Copy",  szlbl);
                sum[l].bw.seq_copy  = sum[l].priv
                    ? run_copy_private (seq_copy_bench,  buf_b, buf_a, sz, t)
                    : run_copy_mt      (seq_copy_bench,  buf_b, buf_a, sz, t);
            }
            if (run_rnd && bw_ok) {
                progress(lvlname[l], "RRead",  szlbl);
                sum[l].bw.rnd_read  = sum[l].priv
                    ? run_read_private (rnd_read_bench,  buf_a, sz, t)
                    : run_read_mt      (rnd_read_bench,  buf_a, sz, t);
                progress(lvlname[l], "RWrite", szlbl);
                sum[l].bw.rnd_write = sum[l].priv
                    ? run_write_private(rnd_write_bench, buf_a, sz, t)
                    : run_write_mt     (rnd_write_bench, buf_a, sz, t);
                progress(lvlname[l], "RCopy",  szlbl);
                sum[l].bw.rnd_copy  = sum[l].priv
                    ? run_copy_private (rnd_copy_bench,  buf_b, buf_a, sz, t)
                    : run_copy_mt      (rnd_copy_bench,  buf_b, buf_a, sz, t);
            }
            if (run_lat) {
                /* Latenz ist per Definition single-threaded und wird auf
                 * die groesste L3-Domain gepinnt - fuer L1/L2 ist die
                 * Groesse identisch zum privaten Puffer eines Threads,
                 * die Zeile bleibt also in sich konsistent. */
                progress(lvlname[l], "Latency", szlbl);
                sum[l].lat = bench_latency_pinned(sz, &cache);
            }
        }
    }

    printf("\033[2K\r");

    if (run_seq) print_bw_section("Sequential Bandwidth  (full-stream)", rows, 1, &cache);
    if (run_rnd) print_bw_section("Random Bandwidth  (8 B counted per touched 64 B line)", rows, 0, &cache);
    double lats[N_LAT];
    if (run_lat) {
        print_latency(max_size, lats, &cache);
    } else {
        /* Von der Zusammenfassung unabhaengig vom Test-Set gelesen -
         * explizit auf -1.0 setzen statt uninitialisiert zu lassen,
         * sonst wuerde zufaelliger Stack-Inhalt als Latenzwert
         * interpretiert. */
        for (int i = 0; i < N_LAT; i++) lats[i] = -1.0;
    }

    /* Zusammenfassung - Systeminfo hier nochmal ausgegeben, damit ein
     * Screenshot von nur diesem unteren Teil (ohne zum Programmanfang
     * hochscrollen zu muessen) trotzdem vollstaendigen Hardware-Kontext
     * zeigt. */
    sep(1, 80);
    print_sysinfo(max_mb, &cache, threads, threads_manual);
    printf(BOLD WHITE "  Summary  " GRAY
           "(L1/L2: per-thread private buffer, L3/DRAM: shared)\n" RESET);
    sep(0, 80);

    /* Die Ebenen werden seit v6.0 eigenstaendig gemessen (siehe
     * SumRow-Block oben), nicht mehr aus der Sweep-Tabelle
     * uebernommen. have_bw/have_lat bleiben getrennt, weil im
     * Latency-Only-Modus keine Bandbreitenwerte vorliegen, die Ebene
     * aber trotzdem erscheinen soll - und umgekehrt. */
    int have_bw[4], have_lat[4], have[4];
    for (int l = 0; l < 4; l++) {
        have_bw[l]  = sum[l].valid && sum[l].bw.valid && (run_seq || run_rnd);
        have_lat[l] = sum[l].valid && (sum[l].lat >= 0);
        have[l]     = have_bw[l] || have_lat[l];
    }

    char used[4][16];
    for (int l = 0; l < 4; l++) {
        used[l][0] = 'n'; used[l][1] = '/'; used[l][2] = 'a'; used[l][3] = '\0';
        if (have[l]) fmt_size_precise(used[l], sum[l].size);
    }

    /* Kopf- UND Datenzeilen nutzen dieselbe run_seq/run_rnd/run_lat-
     * Bedingung fuer die Spaltenauswahl, sonst verrutschen die Spalten
     * gegeneinander. Nicht gemessene Spaltengruppen werden komplett
     * weggelassen statt mit "n/a" aufgefuellt. */
    printf(GRAY "  %-6s%-9s" RESET BOLD, "", "@Size");
    if (run_seq) printf("%-10s%-10s%-10s", "SeqRead", "SeqWrite", "SeqCopy");
    if (run_rnd) printf("%-10s%-10s%-10s", "RndRead", "RndWrite", "RndCopy");
    if (run_lat) printf("%-9s", "Latency");
    printf(RESET "\n");
    sep(0, 80);
    for (int l = 0; l < 4; l++) {
        if (!have[l]) continue;
        /* Im Latency-Only-Modus existiert fuer diese Ebene kein BWRow -
         * dann NULL, die r->-Zugriffe unten haengen an
         * run_seq/run_rnd und laufen in genau diesem Fall nicht. */
        const BWRow *r = have_bw[l] ? &sum[l].bw : NULL;
        const char *col = lvl_color[l];
        double lat = sum[l].lat;
        printf("  %s%-6s" RESET GRAY "%-9s" RESET, col, lvl_name[l], used[l]);
        if (run_seq) {
            if (r) {
                printf("%s%7.1f   " RESET, col, r->seq_read);
                printf("%s%7.1f   " RESET, col, r->seq_write);
                printf("%s%7.1f   " RESET, col, r->seq_copy);
            } else {
                printf(GRAY "%7s   %7s   %7s   " RESET, "n/a", "n/a", "n/a");
            }
        }
        if (run_rnd) {
            if (r) {
                printf("%s%7.1f   " RESET, col, r->rnd_read);
                printf("%s%7.1f   " RESET, col, r->rnd_write);
                printf("%s%7.1f   " RESET, col, r->rnd_copy);
            } else {
                printf(GRAY "%7s   %7s   %7s   " RESET, "n/a", "n/a", "n/a");
            }
        }
        if (run_lat) {
            if (lat >= 0) printf("%s%6.1f ns\n" RESET, col, lat);
            else          printf(GRAY "     n/a\n" RESET);
        } else {
            printf("\n");
        }
    }
    if (run_seq || run_rnd)
        printf(GRAY "  (Bandwidth in GB/s  |  L1/L2 aggregated over %d thread%s"
               "  |  DRAM point = 8x total L3 = %s)\n" RESET,
               sum[0].threads > 0 ? sum[0].threads : sum[1].threads,
               (sum[0].threads > 0 ? sum[0].threads : sum[1].threads) == 1 ? "" : "s",
               have[3] ? used[3] : "n/a");
    else
        printf(GRAY "  (Latency in ns  |  DRAM point = 8x total L3 = %s)\n" RESET,
               have[3] ? used[3] : "n/a");

    /* Protokollierung erst hier: alle Werte liegen vor, die
     * Bildschirmausgabe ist vollstaendig. Ein Fehlschlag wird gemeldet,
     * beendet den Lauf aber nicht mit Fehlercode - die Messung selbst war
     * erfolgreich und steht im Terminal. */
    if (write_logs) {
        char p_sum[512], p_full[512];
        int ok = csv_write_logs(rows, lats, sum, &cache, threads,
                                threads_manual, set, max_mb,
                                run_seq, run_rnd, run_lat,
                                p_sum, sizeof(p_sum), p_full, sizeof(p_full));
        printf("\n");
        if (p_sum[0])  printf(GRAY "  Summary log   " RESET CYAN "%s\n" RESET, p_sum);
        if (p_full[0]) printf(GRAY "  Complete log  " RESET CYAN "%s\n" RESET, p_full);
        if (!ok)
            printf(RED "  Could not write all log files" RESET GRAY
                   " (check write permissions in the current directory)\n" RESET);
    }

    printf(GRAY DIM
           "\n  Tip: for flags & performance tips, see [8] Advanced Settings"
           " in the menu\n" RESET);
    sep(1, 80);

    free(buf_a); free(buf_b);
#ifdef _WIN32
    win_pause_exit();
#endif
    return 0;
}

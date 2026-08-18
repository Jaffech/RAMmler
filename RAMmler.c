/*
 * RAMmler 0.7.6 - RAM Bandwidth & Latency Benchmark
 * Sequential + Random x Read / Write / Copy ueber alle Testgroessen
 *
 * Beide Buildflags sind verhaltensrelevant und muessen gesetzt sein,
 * sonst misst die Binary etwas anderes (siehe Makefile):
 *   -march=x86-64-v3                    Zugriffsbreite der Kernel
 *   -fno-tree-loop-distribute-patterns  verhindert Rueckfaltung der
 *                                       Store-/Kopierschleifen zu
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
  #include <sched.h>    /* cpu_set_t / sched_setaffinity fuer das Pinning */
  #include <sys/mman.h> /* madvise(MADV_HUGEPAGE) */
#endif

/* ─── Konfiguration ──────────────────────────────────────────────── */
/* Einzige Quelle der Versionsnummer - Header, CSV-Kopf und die
 * Systemzeile der Zusammenfassung ziehen alle von hier. Frueher an drei
 * Stellen als Literal dupliziert (Header, CSV); ein Versionssprung, der
 * eine Stelle vergisst, faellt sonst erst beim naechsten Vergleich zweier
 * Laeufe auf, nicht beim Bauen. */
#define RAMMLER_VERSION "0.7.6"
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

/* ─── Fuellgrad der Ebenen-Messpunkte (seit 0.7.0) ───────────────────
 *
 * Bis v6.1 mass die Zusammenfassung bei EXAKT der Cache-Groesse - also
 * am Kapazitaetslimit, wo ein erheblicher Teil der Zugriffe die Ebene
 * bereits verfehlt. Auf dem 9950X3D lieferte das eine L2-Latenz von
 * 4,2 ns statt der realen ~14 Zyklen (2,6 ns) und eine L3-Latenz von
 * 17,4 statt 9,7 ns; die Bandbreite leidet gleichermassen.
 *
 * Die Gegenrichtung - deutlich unterhalb messen - holt sich dafuer
 * Treffer der DARUNTERLIEGENDEN Ebene ins Ergebnis, deren Anteil grob
 * C_unten/S betraegt. Der Ueberlauf kostet aber eine Groessenordnung
 * mehr als diese Kontamination (L2 bei 100 %: +60 % Latenz, bei 75 %:
 * -4 %), es wird also so gross wie moeglich gemessen, ohne die Decke zu
 * beruehren.
 *
 * 75 % statt 80 %: bei n-facher Assoziativitaet verteilen sich die Lines
 * nicht gleichmaessig ueber die Sets. Bei 80 % Fuellgrad laufen spuerbar
 * mehr Sets ueber ihre Wege hinaus und erzeugen Konfliktmisses als bei
 * 75 %. Ein Vielfaches der UNTEREN Ebene (analog zum DRAM-Punkt mit
 * 8x L3) waere kein gangbarer Ersatz: bei Skylake stehen 32 KiB L1 gegen
 * 256 KiB L2, 8x L1 waere dort exakt die volle L2-Groesse - also genau
 * der Ueberlauf, der behoben werden soll. Ein Bruchteil der EIGENEN
 * Groesse kann das konstruktionsbedingt nie. */
#define LEVEL_FILL_NUM  3
#define LEVEL_FILL_DEN  4

/* Untergrenze fuer den L3-Messpunkt: jeder Thread muss mindestens das
 * Doppelte seines privaten L2 bearbeiten, sonst misst die L3-Zeile in
 * Wahrheit L2. Kritisch bei CPUs mit knappem L3/L2-Verhaeltnis - beim
 * i9-14900K stehen 32 MiB aggregierter L2 gegen 36 MiB L3, dort muss die
 * L3-Messung zwangslaeufig mit weniger Threads laufen. */
#define L3_MIN_CHUNK_X_L2  2

/* Obergrenze fuer die Topologie-Tabellen. 256 deckt jede Desktop- und
 * Workstation-CPU ab und deckt sich mit MAX_THREADS. */
#define MAX_TOPO_CPUS  256
#define MAX_DOMAINS     16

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

/* Eine Zeile der Zusammenfassung. Seit 0.7.0 fuenf statt vier: L1, L2,
 * L3, DRAM und DRAM NT (non-temporale Stores, nur Write/Copy).
 * size ist bei priv=1 die Groesse JE THREAD (privater Puffer), bei
 * priv=0 die Gesamtgroesse ueber alle Threads. */
#define SUM_ROWS 5
typedef struct {
    BWRow  bw;
    double lat;
    size_t size;
    int    threads;   /* tatsaechlich verwendete Threads */
    int    priv;      /* 1 = privater Puffer je Thread */
    int    valid;
} SumRow;

/* Beschriftung der Zusammenfassung. Bewusst getrennt von lvl_name[],
 * das die vier Cache-Ebenen der Sweep-Tabelle benennt - die NT-Zeile ist
 * keine eigene Speicherebene, sondern derselbe DRAM-Punkt mit anderer
 * Store-Semantik. */
static const char *sum_name[SUM_ROWS] = { "L1", "L2", "L3", "DRAM", "DRAM NT" };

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
/* l3_cpu ist seit 0.7.0 auf BEIDEN Plattformen eine logische CPU-Nummer.
 * Bis v6.1 hielt Windows stattdessen eine ProcessorMask, aus der
 * lat_pin_begin() jedes Mal das niedrigste Bit zog - mit der
 * einheitlichen Nummer arbeitet der gemeinsame pin_to_cpu()-Pfad auf
 * beiden Plattformen mit demselben Wert. */
typedef struct {
    size_t l1, l2, l3;
    size_t l3_min;
    size_t l3_total;   /* Summe ALLER L3-Domains (Mehr-CCD-CPUs) */
    int    l3_cpu;     /* CPU-Nummer aus der groessten L3-Domain, -1 = unbekannt */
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
    ULONG_PTR l3_mask = 0;
    c.l1 = 48*KB; c.l2 = 1*MB; c.l3 = 32*MB; /* Fallback, falls API nichts liefert */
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
                            c.l3    = cache->Size;
                            l3_mask = buf[i].ProcessorMask;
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
    /* Niedrigstes gesetztes Bit der Domain-Maske = erste logische CPU
     * der groessten L3-Domain. Bewusst ein einzelner Kern und nicht die
     * ganze Maske: mit der vollen Maske duerfte der Scheduler den Thread
     * innerhalb der Domain weiter verschieben, waehrend Linux auf genau
     * einen Kern pinnt - beide Plattformen muessen dasselbe tun. */
    if (l3_mask) {
        for (int b = 0; b < (int)(8*sizeof(ULONG_PTR)); b++)
            if (l3_mask & ((ULONG_PTR)1 << b)) { c.l3_cpu = b; break; }
    }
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

/* ─── CPU-Topologie (seit 0.7.0) ─────────────────────────────────────
 *
 * Bis v6.1 kannte das Programm nur die Zahl der LOGISCHEN CPUs. Fuer die
 * privaten Ebenen der Zusammenfassung ist das der falsche Wert: L1 und
 * L2 gehoeren dem physischen Kern, nicht dem SMT-Thread. Mit 32 Threads
 * auf 16 Kernen bekamen zwei Geschwister je einen eigenen 1-MiB-Puffer
 * auf einem gemeinsamen 1-MiB-L2 - Working Set 2 MiB gegen 1 MiB
 * Kapazitaet, die "L2"-Zeile mass also L3, die "L1"-Zeile entsprechend
 * L2. Sichtbar daran, dass die L2-Zeile auf dem 9950X3D UNTER der
 * L3-Zeile lag (1321 gegen 1431 GB/s) - beide massen dasselbe.
 *
 * Erkennung reicht dafuer aber nicht aus: mit 16 Threads auf 32 logischen
 * CPUs darf der Scheduler zwei davon auf dasselbe Kernpaar legen und
 * andere Kerne leer lassen. Die Threads muessen deshalb gepinnt werden.
 *
 * pin_order[] loest beides in einem: erst alle physischen Kerne (je ein
 * Vertreter), danach deren SMT-Geschwister. Worker i pinnt auf
 * pin_order[i] - bei threads == phys_cores landet damit automatisch
 * genau ein Thread pro physischem Kern, bei threads == logical_cpus sind
 * alle belegt, und dazwischen wird immer erst breit ueber die Kerne
 * verteilt, bevor SMT ins Spiel kommt.
 *
 * core_domain[] ordnet jeden physischen Kern seiner L3-Domain zu - auf
 * Mehr-CCD-CPUs die Grundlage fuer die proportionale L3-Aufteilung.
 *
 * valid = 0 bedeutet unvollstaendige Erkennung; dann faellt alles auf
 * "phys_cores == logical_cpus, eine Domain" zurueck und der System-Block
 * weist es aus, statt still falsche Annahmen zu treffen. */
typedef struct {
    int    logical_cpus;
    int    phys_cores;
    int    core_cpu[MAX_TOPO_CPUS];    /* phys. Kern i -> logische CPU-Nr */
    int    core_domain[MAX_TOPO_CPUS]; /* phys. Kern i -> L3-Domain-Index */
    int    pin_order[MAX_TOPO_CPUS];   /* Reihenfolge fuer Worker-Pinning */
    int    n_pin;
    int    n_domains;
    size_t domain_l3[MAX_DOMAINS];
    int    domain_cores[MAX_DOMAINS];  /* Anzahl phys. Kerne je Domain */
    int    valid;
} Topology;

/* Fallback: alles ein Kern-pro-Thread, eine Domain. Wird auch als
 * Ausgangszustand vor der Erkennung genutzt. */
static void topo_fallback(Topology *t, int logical, const CacheInfo *c) {
    if (logical < 1) logical = 1;
    if (logical > MAX_TOPO_CPUS) logical = MAX_TOPO_CPUS;
    t->logical_cpus = logical;
    t->phys_cores   = logical;
    t->n_domains    = 1;
    t->domain_l3[0] = c ? c->l3 : 0;
    t->domain_cores[0] = logical;
    for (int i = 0; i < logical; i++) {
        t->core_cpu[i]    = i;
        t->core_domain[i] = 0;
        t->pin_order[i]   = i;
    }
    t->n_pin = logical;
    t->valid = 0;
}

/* Baut pin_order: erst je ein Vertreter jedes physischen Kerns, dann
 * alle uebrigen logischen CPUs. is_rep[] markiert die Vertreter. */
static void topo_build_pin_order(Topology *t, const unsigned char *is_rep) {
    int n = 0;
    for (int i = 0; i < t->phys_cores && n < MAX_TOPO_CPUS; i++)
        t->pin_order[n++] = t->core_cpu[i];
    for (int cpu = 0; cpu < t->logical_cpus && n < MAX_TOPO_CPUS; cpu++)
        if (!is_rep[cpu]) t->pin_order[n++] = cpu;
    t->n_pin = n;
}

#ifdef _WIN32
/* GetLogicalProcessorInformation() liefert alles in einem Rutsch:
 * RelationProcessorCore je physischem Kern (ProcessorMask enthaelt
 * dessen SMT-Geschwister) und RelationCache Level 3 je L3-Domain.
 * Beschraenkung: die nicht-Ex-Variante sieht nur die erste
 * Prozessorgruppe, also maximal 64 logische CPUs. Fuer Desktop- und
 * Workstation-Hardware ausreichend; darueber greift der Fallback, weil
 * phys_cores dann nicht zur gemeldeten Threadzahl passt. */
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
    int  ncores = 0, ndom = 0;
    unsigned char is_rep[MAX_TOPO_CPUS];
    memset(is_rep, 0, sizeof(is_rep));

    /* Erst die L3-Domains, damit die Kerne anschliessend direkt
     * zugeordnet werden koennen. */
    for (DWORD i = 0; i < count && ndom < MAX_DOMAINS; i++) {
        if (buf[i].Relationship != RelationCache) continue;
        if (buf[i].Cache.Level != 3) continue;
        dom_mask[ndom]         = buf[i].ProcessorMask;
        t.domain_l3[ndom]      = buf[i].Cache.Size;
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
        for (int d = 0; d < ndom; d++)
            if (dom_mask[d] & m) { t.core_domain[ncores] = d; break; }
        is_rep[first] = 1;
        ncores++;
    }
    free(buf);

    if (ncores <= 0) return t;
    t.phys_cores = ncores;
    if (ndom > 0) {
        t.n_domains = ndom;
        for (int i = 0; i < ncores; i++) t.domain_cores[t.core_domain[i]]++;
    }
    topo_build_pin_order(&t, is_rep);
    /* Plausibilitaet: mehr physische Kerne als logische CPUs oder eine
     * Domain ohne Kerne heisst, dass die Erkennung unvollstaendig war
     * (z.B. mehrere Prozessorgruppen). */
    t.valid = (t.phys_cores > 0 && t.phys_cores <= t.logical_cpus);
    for (int d = 0; d < t.n_domains; d++)
        if (t.domain_cores[d] <= 0) t.valid = 0;
    if (!t.valid) topo_fallback(&t, logical, c);
    return t;
}
#else
/* Liest die erste Zahl einer sysfs-CPU-Liste ("0,16" oder "0-7,16-23").
 * sysfs gibt diese Listen aufsteigend aus, die erste Zahl ist also das
 * Minimum - und damit der Vertreter der SMT-Gruppe. */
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

static Topology detect_topology(const CacheInfo *c, int logical) {
    Topology t;
    topo_fallback(&t, logical, c);

    int ncores = 0, ndom = 0;
    char dom_key[MAX_DOMAINS][256];
    unsigned char is_rep[MAX_TOPO_CPUS];
    memset(is_rep, 0, sizeof(is_rep));

    for (int cpu = 0; cpu < t.logical_cpus && ncores < MAX_TOPO_CPUS; cpu++) {
        char p[320];
        /* thread_siblings_list nennt alle logischen CPUs desselben
         * physischen Kerns. Nur wenn cpu selbst der erste Eintrag ist,
         * ist er der Vertreter - so wird jeder Kern genau einmal
         * gezaehlt, unabhaengig von der Nummerierungsreihenfolge (AMD
         * nummeriert Geschwister als 0/16, Intel als 0/1). */
        snprintf(p, sizeof(p),
                 "/sys/devices/system/cpu/cpu%d/topology/thread_siblings_list", cpu);
        int first = sysfs_first_cpu(p);
        if (first < 0) { ncores = 0; break; }   /* sysfs unvollstaendig */
        if (first != cpu) continue;

        t.core_cpu[ncores]    = cpu;
        t.core_domain[ncores] = 0;
        is_rep[cpu] = 1;

        /* L3-Domain dieses Kerns ueber shared_cpu_list identifizieren -
         * alle CPUs derselben Domain liefern denselben String, der
         * taugt damit direkt als Domain-Schluessel. */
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
                found = ndom++;
            }
            if (found >= 0) t.core_domain[ncores] = found;
            break;
        }
        ncores++;
    }

    if (ncores <= 0) return t;
    t.phys_cores = ncores;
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
    return t;
}
#endif

/* 75 % der Ebenengroesse, auf 64 Byte abgerundet (siehe LEVEL_FILL_*). */
static size_t level_target(size_t cache_bytes) {
    size_t t = cache_bytes / LEVEL_FILL_DEN * LEVEL_FILL_NUM;
    t &= ~(size_t)63;
    return t;
}

static int cache_level_of(size_t sz, const CacheInfo *c) {
    if (sz <= c->l1) return 0;   /* L1   */
    if (sz <= c->l2) return 1;   /* L2   */
    if (sz <= c->l3) return 2;   /* L3   */
    return 3;                    /* DRAM */
}

/* Erster Index in einem aufsteigend sortierten Groessen-Array (TEST_SIZES
 * oder LAT_SIZES), ab dem DRAM Only misst - der letzte noch als L1/L2/L3
 * klassifizierte Punkt als Referenz, danach alle DRAM-Punkte. Ohne diesen
 * einen Cache-Referenzpunkt liesse sich die Kurve nicht als Uebergang
 * lesen, sondern nur als DRAM-Plateau. Kein DRAM-Punkt im Array (winzige
 * Testgroesse oder riesiger Cache): Rueckgabe des letzten Index, dann
 * misst DRAM Only nur diesen einen Punkt. */
static int dram_range_start(const size_t *sizes, int n, const CacheInfo *c) {
    int first_dram = -1;
    for (int i = 0; i < n; i++)
        if (cache_level_of(sizes[i], c) == 3) { first_dram = i; break; }
    if (first_dram < 0) return n - 1;
    return (first_dram > 0) ? first_dram - 1 : 0;
}

/* Einheitliche Cache-Ebenen-Farbgebung - von Bandbreiten- UND
 * Latenztabelle sowie der Zusammenfassung gemeinsam genutzt, damit L1/L2/
 * L3/DRAM ueberall dieselbe Farbe haben statt pro Tabelle ein eigenes,
 * unabhaengiges Farbschema (z.B. Prozent-vom-Max oder feste ns-Schwellen)
 * zu verwenden. */
static const char *lvl_name[4]  = { "L1", "L2", "L3", "DRAM" };
static const char *lvl_color[4] = { GREEN, CYAN, YELLOW, ORANGE };
/* Die NT-Zeile teilt sich die DRAM-Farbe - sie beschreibt denselben
 * Speicher, nur mit anderer Store-Semantik. */
static const char *sum_color[SUM_ROWS] = { GREEN, CYAN, YELLOW, ORANGE, ORANGE };

/* ─── Auswaehlbarer Testumfang (Menue) ───────────────────────────────
 * Wird im interaktiven Menue gesetzt und steuert danach sowohl die
 * Messschleifen als auch welche Ausgabesektionen erscheinen. */
typedef enum {
    SET_ALL = 0,
    SET_SEQ,
    SET_RND,
    SET_LAT,
    SET_DRAM,
    SET_SUM,
    SET_SUM5
} TestSet;
#define N_SETS 7
/* Wie oft [7] Summary x5 den Summary-Block hintereinander misst - eigene
 * Konstante statt Literal, weil main() sie an zwei Stellen braucht
 * (Wiederholungsschleife, Fortschrittsanzeige waere sonst nicht
 * nachvollziehbar warum "x5"). */
#define SUM_REPEAT_COUNT 5

static const char *set_name[N_SETS] = {
    "All Tests", "Sequential Only", "Random Only", "Latency Only",
    "DRAM Only", "Summary Only", "Summary x5"
};
static const char *set_desc[N_SETS] = {
    "Sequential + Random bandwidth + latency curve",
    "Sequential read/write/copy bandwidth",
    "Random read/write/copy bandwidth",
    "Pointer-chasing latency curve",
    "Sequential + Random + latency, DRAM range only",
    "Summary block only (no sweep table, no latency curve)",
    "Summary block, repeated 5x back-to-back"
};
static const char *set_sections[N_SETS] = {
    "Sequential + Random + Latency", "Sequential", "Random", "Latency",
    "Sequential + Random + Latency (DRAM range)", "Summary", "Summary"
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

/* ─── Speicherbelegung mit grossen Seiten (seit 0.7.0) ───────────────
 *
 * Der Windows-Latenzverlauf des 9950X3D knickte bereits bei 16 MiB ab,
 * obwohl der L3 96 MiB gross ist - Zen5 hat 4096 L2-TLB-Eintraege, mal
 * 4 KiB Seitengroesse ergibt exakt 16 MiB Abdeckung. Jenseits davon ist
 * jeder Zugriff zusaetzlich ein Page-Walk, und der wird teurer, je
 * weiter die Seitentabellen selbst aus dem Cache fallen. Gemessen wurde
 * damit nicht der L3, sondern der TLB: 26,7 ns L3-Latenz gegen 11,1 ns
 * unter Linux, 79,4 gegen 64,0 ns beim DRAM - auf derselben Hardware.
 *
 * Linux umgeht das mit Transparent Huge Pages (2 MiB) automatisch;
 * 4096 Eintraege decken damit 8 GiB ab, die Kurve bleibt bis zur echten
 * L3-Grenze flach. Windows braucht dafuer MEM_LARGE_PAGES, und das
 * setzt das Privileg SeLockMemoryPrivilege voraus (Richtlinie "Sperren
 * von Seiten im Speicher" plus Adminrechte).
 *
 * Der Fallback ist kein Randfall: MEM_LARGE_PAGES scheitert auch bei
 * gesetztem Privileg, sobald der physische Speicher zu fragmentiert ist,
 * was nach laengerer Uptime regelmaessig vorkommt. Deshalb wird der
 * tatsaechlich erreichte Modus gemeldet, statt ihn anzunehmen - ohne
 * diese Zeile ist ein Screenshot mit 26,7 ns L3-Latenz nicht von einem
 * echten Hardwareproblem zu unterscheiden. */
typedef enum { PAGE_UNKNOWN = 0, PAGE_SMALL, PAGE_LARGE } PageMode;
static PageMode g_page_mode = PAGE_UNKNOWN;
static char     g_page_note[128] = "";
/* Gemessener Anteil grosser Seiten in Prozent, -1 = nicht ermittelt.
 * Nur unter Linux gefuellt: Windows bekommt entweder eine komplett aus
 * grossen Seiten bestehende Region oder gar keine, ein Zwischenwert
 * existiert dort nicht. */
static int      g_page_thp_pct = -1;

#ifdef _WIN32
static int g_large_ready = -1;   /* -1 = noch nicht versucht */

/* SeLockMemoryPrivilege anfordern. Erfolg heisst nur, dass das Privileg
 * im Token aktiviert wurde - ob MEM_LARGE_PAGES dann tatsaechlich
 * bedient wird, entscheidet erst VirtualAlloc(). */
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
    /* AdjustTokenPrivileges meldet auch dann Erfolg, wenn das Privileg
     * gar nicht zugewiesen ist - der echte Status steht in GetLastError. */
    DWORD err = GetLastError();
    CloseHandle(tok);
    return (ok && err == ERROR_SUCCESS);
}

static void *mem_alloc(size_t bytes) {
    if (g_large_ready < 0) {
        g_large_ready = win_enable_lock_pages();
        if (!g_large_ready)
            snprintf(g_page_note, sizeof(g_page_note),
                     "large pages need admin + \"Lock pages in memory\"");
    }
    if (g_large_ready) {
        SIZE_T lp = GetLargePageMinimum();
        if (lp > 0) {
            size_t rounded = ((bytes + lp - 1) / lp) * lp;
            void *p = VirtualAlloc(NULL, rounded,
                                   MEM_COMMIT | MEM_RESERVE | MEM_LARGE_PAGES,
                                   PAGE_READWRITE);
            if (p) {
                if (g_page_mode != PAGE_SMALL) g_page_mode = PAGE_LARGE;
                return p;
            }
            snprintf(g_page_note, sizeof(g_page_note),
                     "large page allocation failed (memory too fragmented?)");
        }
    }
    /* Ein einziger Fallback genuegt, damit der Modus \"klein\" ist: die
     * Latenzkurve laeuft dann ueber 4-KiB-Seiten, egal wie die anderen
     * Puffer belegt wurden. */
    g_page_mode = PAGE_SMALL;
    return VirtualAlloc(NULL, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
}

static void mem_free(void *p, size_t bytes) {
    (void)bytes;
    if (p) VirtualFree(p, 0, MEM_RELEASE);
}
#else
/* Linux: 2-MiB-Ausrichtung plus explizites madvise(MADV_HUGEPAGE) statt
 * auf die THP-Defaults der Distribution zu vertrauen - bei
 * /sys/kernel/mm/transparent_hugepage/enabled = "madvise" (Debian- und
 * Ubuntu-Standard) bekommt man ohne den Aufruf gar keine grossen Seiten.
 * Ob der Kernel sie tatsaechlich gewaehrt, prueft page_mode_verify()
 * nach dem Befuellen der Puffer. */
static void *mem_alloc(size_t bytes) {
    void *p = NULL;
    size_t align = 2*MB;
    size_t rounded = ((bytes + align - 1) / align) * align;
    if (posix_memalign(&p, align, rounded) != 0) {
        p = malloc(bytes);          /* z.B. wenn 2-MiB-Ausrichtung scheitert */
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

/* Ermittelt den tatsaechlich erreichten Seitenmodus. Unter Windows steht
 * er nach mem_alloc() bereits fest; unter Linux entscheidet der Kernel
 * erst beim Einpagen, ob eine Region grosse Seiten bekommt - deshalb
 * wird hier nach dem Befuellen gegen smaps_rollup geprueft.
 *
 * Seit 0.7.1 wird der ANTEIL grosser Seiten gemessen und ausgewiesen,
 * nicht nur ein Ja/Nein. Grund: THP ist kein Schalter, sondern eine
 * Quote. Deckt es nur einen Teil des Puffers ab, bricht der
 * Hardware-Prefetcher an jeder verbliebenen 4-KiB-Grenze ab - das
 * trifft die sequenziellen Messungen bei L2/L3-Groessen deutlich,
 * waehrend Random und Latenz unberuehrt bleiben (die prefetchen
 * ohnehin nicht). Eine Zeile, die bei 60 % Abdeckung "large pages"
 * meldet, verdeckt damit genau die Ursache eines
 * Sequential-Einbruchs.
 *
 * Schwelle 90 % statt der bis 0.7.0 verwendeten 50 %: gemeint ist
 * "praktisch vollstaendig". Alles darunter ist ein Mischbetrieb, dessen
 * Messwerte nicht mit einem sauber versorgten Lauf vergleichbar sind -
 * der Prozentwert steht in beiden Faellen daneben. */
static void page_mode_verify(size_t expect_bytes) {
#ifdef _WIN32
    (void)expect_bytes;
    if (g_page_mode == PAGE_UNKNOWN) g_page_mode = PAGE_SMALL;
#else
    if (g_page_mode == PAGE_SMALL) return;
    if (expect_bytes == 0) return;   /* ohne Bezugsgroesse keine Aussage */
    FILE *f = fopen("/proc/self/smaps_rollup", "r");
    if (!f) { g_page_mode = PAGE_UNKNOWN; return; }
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
    if (!found) { g_page_mode = PAGE_UNKNOWN; return; }

    /* Deckelung auf 100 %: smaps_rollup zaehlt den GESAMTEN Prozess,
     * also auch THP-belegte Thread-Stacks - der Quotient kann dadurch
     * knapp ueber die Puffergroesse hinauslaufen. */
    unsigned long long huge_b = huge_kb * 1024ULL;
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

/* Der Prozentwert wird mit ausgegeben, sobald er vorliegt - auch im
 * PAGE_LARGE-Fall, damit "98 %" von "100 %" unterscheidbar bleibt. */
/* Frequenzgouverneur (Linux). Steht im System-Block, weil er die
 * Streuung der kurzen Bandbreitenmessungen unmittelbar bestimmt: unter
 * "powersave"/"schedutil" haengt das Ergebnis davon ab, wie schnell die
 * Kerne nach einer Leerlaufphase hochtakten, unter "performance" nicht.
 * Zwei Laeufe mit verschiedenem Gouverneur sind nicht vergleichbar -
 * ohne diese Zeile sieht man das dem Ergebnis nicht an. Unter Windows
 * gibt es kein direktes Gegenstueck, dort bleibt die Zeile leer. */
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

/* ─── PRNG fuer Permutationen ────────────────────────────────────────
 * splitmix64: schnell, gut verteilt, ohne globalen Zustand - damit
 * mehrere Threads gleichzeitig eigene Ketten aufbauen koennen. Loest
 * rand() ab, dessen RAND_MAX plattformabhaengig ist (glibc 2^31-1,
 * MinGW 32767) und dessen Zustand global ist. */
static inline uint64_t sm64(uint64_t *s) {
    uint64_t z = (*s += 0x9E3779B97F4A7C15ULL);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
}
/* Gleichverteilt auf [0, n) ohne Division (Lemire-Fastrange). */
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
 * Median über N_RUNS Einzelläufe.  Der erste Lauf dient als Warmup
 * (Seiten einpagen, TLB füllen) und geht nicht in die Wertung ein.
 * Bei kleinen Buffern (< 4 MiB) machen wir mehr Wiederholungen damit
 * die Messung stabil bleibt.
 */
/* Anzahl Messläufe abhängig von der Puffergröße:
 * Klein  → viele Läufe (Cache-Rauschen hoch, einzelner Lauf < 1 ms)
 * Groß   → wenige Läufe (stabil von Natur aus, ein Lauf dauert lange) */
/* Zahl der Messfenster je Punkt. Seit 0.7.2 deutlich hoeher (11/9/7
 * statt 9/5/3): mit 10-ms-Fenstern kostet ein zusaetzliches Fenster
 * wenig, und der Median wird mit jeder Stichprobe robuster gegen
 * Ausreisser. Bei den groessten Groessen weniger Fenster, weil dort
 * schon ein einzelner Durchlauf zweistellige Millisekunden dauert und
 * die Fensterlaenge ohnehin von der Durchlaufdauer bestimmt wird. */
/* Seit 0.7.5 bestimmt run_plan() die Fensterzahl EINMAL fuer den ganzen
 * Messpunkt (aus der groessten Teilaufgabe) und gibt sie ueber
 * g_bench_runs an alle Threads weiter, statt sie jeder Thread aus seiner
 * eigenen Teilgroesse ableiten zu lassen. Grund: das Guetemass wird
 * seither ueber das THREAD-AGGREGAT je Fenster gebildet, und dafuer
 * muessen alle Threads gleich viele Fenster haben. SEQ_MAX_RUNS ist die
 * Obergrenze und begrenzt die Zeilenlaenge von g_bench_win. */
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
 * ─── Messfenster der Sequential-Kernel (seit 0.7.2 grundlegend neu) ──
 *
 * Bis 0.7.1 wurde ein Wiederholungsfaktor kalibriert, bis EIN Fenster
 * 20 us erreichte, und daraus der Median mehrerer solcher Fenster
 * gebildet. Die komplette Messung eines Punktes dauerte damit rund
 * 220 us - und war dadurch von zwei Effekten abhaengig, die mit dem
 * Speicher nichts zu tun haben:
 *
 * 1. TAKT-RAMP. Auf dem 9950X3D lieferte dieselbe L2-Zeile 2817 GB/s im
 *    Sequential-Only-Lauf und 1729 GB/s im All-Tests-Lauf - reproduziert
 *    ueber je zwei Laeufe, bei 100 % THP und identischer Hardware. Ein
 *    unmittelbar nach einem 3,5-minuetigen Volllastlauf gestarteter
 *    Sequential-Only-Lauf lieferte wieder 2770 GB/s, thermische Drosselung
 *    schied damit aus. Ursache war die Reihenfolge im Summary-Block
 *    (seq -> rnd -> lat je Ebene): vor der Sequential-Messung einer Ebene
 *    lief die 1,5 s lange, SINGLE-THREADED Latenzmessung der
 *    darunterliegenden, waehrend der 15 von 16 Kernen heruntertakteten.
 *    Die anschliessende 220-us-Messung lag damit vollstaendig im
 *    Boost-Ramp. Passend dazu war L1 unbetroffen (davor lief der
 *    All-Core-Sweep), DRAM ebenfalls (speicher- statt taktlimitiert), und
 *    innerhalb einer Ebene traf es Read am haertesten, weil es als erstes
 *    gemessen wird.
 *
 * 2. THREAD-DRIFT. Die Start-Barriere richtete zwar den Beginn aus, die
 *    anschliessende Kalibrierung dauerte aber je Thread unterschiedlich
 *    lang. Bei 20-us-Fenstern genuegte geringe Drift, damit Threads ihre
 *    Fenster zu verschiedenen Zeiten massen - die Summe war dann keine
 *    gleichzeitig erreichte Aggregatbandbreite.
 *
 * Seit 0.7.2 daher:
 *   - Ungemessener, adaptiver Vorlauf je Messpunkt, der die Kerne auf
 *     stabilen Takt bringt UND den Cache aufwaermt. Er endet, sobald
 *     sich der Durchsatz ueber mehrere Bloecke nicht mehr verbessert.
 *   - Danach EINE Synchronisation aller Threads (bench_sync), erst dann
 *     beginnen die Messfenster. Bewusst genau ein Aufruf je Thread und
 *     Messpunkt: die Zahl der Barrieredurchlaeufe muss fuer alle Threads
 *     identisch sein, sonst haengt der Lauf.
 *   - Messfenster ueber feste Wanduhrzeit (SEQ_WINDOW_NS) statt ueber
 *     einen Wiederholungsfaktor. Gezaehlt werden die tatsaechlich
 *     absolvierten Durchlaeufe.
 *
 *     10 ms sind dabei bewusst gewaehlt und nicht mehr. Timer-Interrupts
 *     treten mit fester RATE auf, ihr Kostenanteil ist also von der
 *     Fensterlaenge unabhaengig - was sich aendert, ist die Varianz: bei
 *     20 us erwischt ein Fenster einen Tick oder nicht, das schwankt
 *     binaer zwischen 0 und rund 15 %. Bei 10 ms enthaelt jedes Fenster
 *     ~10 Ticks (HZ=1000), ~530 DRAM-Refresh-Intervalle (tREFI 18,75 us)
 *     und ~10 Perioden der Power-Regelschleife - alle drei sind damit
 *     ausgemittelt, die Tick-Streuung liegt bei etwa +-0,1 %. Laengere
 *     Fenster verbessern das nicht mehr nennenswert, kosten aber
 *     Laufzeit, die bei festem Budget besser in MEHR Fenster fliesst:
 *     der Median filtert Ausreisser umso besser, je mehr Stichproben er
 *     sieht.
 *   - Die Batchgroesse zwischen zwei Uhrzeitabfragen wird im Vorlauf
 *     bestimmt (SEQ_BATCH_NS), damit clock_gettime() bei winzigen Puffern
 *     nicht selbst zum Messobjekt wird: ein L1-Durchlauf dauert unter
 *     einer Mikrosekunde, ein Timer-Aufruf rund 25 ns.
 */
#define MAX_THREADS     256      /* Obergrenze fuer -t und Menuepunkt [8] */
/* Vorlauf laeuft adaptiv: er endet, sobald sich der Durchsatz ueber
 * mehrere Bloecke hinweg nicht mehr verbessert - also wenn die Kerne
 * ihren Zieltakt erreicht haben und der Cache warm ist. Ein FESTER Wert
 * waere entweder zu kurz oder verschwenderisch, weil die Rampendauer
 * davon abhaengt, wer die Frequenz steuert: unter amd-pstate im
 * active-Modus regelt die Hardware autonom und ist nach wenigen
 * Millisekunden oben, unter schedutil im passive-Modus folgt die
 * Frequenz dem PELT-Auslastungssignal des Schedulers - und das hat eine
 * Halbwertszeit von 32 ms, erreicht aus dem Leerlauf also erst nach
 * ~64 ms rund 75 %. MIN deckt den schnellen Fall ab, MAX begrenzt den
 * langsamen. */
#define SEQ_WARMUP_MIN_NS   5000000ULL   /* Untergrenze, immer abgewartet */
#define SEQ_WARMUP_MAX_NS 100000000ULL   /* Obergrenze, falls nie stabil */
#define SEQ_WARMUP_STABLE          3     /* Bloecke ohne Verbesserung */
/* Toleranz 1/20 = 5 %. Bewusst nicht enger: der zu erkennende Effekt -
 * der Boost-Ramp - ist ein Faktor 1,5 bis 2, keine 2 %. Eine zu enge
 * Schranke wird dagegen von normalem Messjitter nie erfuellt, und der
 * Vorlauf laeuft dann bei JEDEM Messpunkt in die Obergrenze (in einer
 * verrauschten VM gemessen: 37 von 56 Vorlaeufen bei 2 % Toleranz). */
#define SEQ_WARMUP_TOL_DIV        20
#define SEQ_WINDOW_NS   10000000ULL  /* 10 ms je Messfenster */
#define SEQ_BATCH_NS      200000ULL   /* Uhrzeitabfrage amortisieren */
#define SEQ_MAX_BATCH     (1U << 22)  /* Sicherheitsnetz gegen Ueberlauf */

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
/* Seit 0.7.2 wiederverwendbar (Generationszaehler statt einfachem
 * Zaehler): gebraucht werden ZWEI Durchlaeufe je Messpunkt - einer beim
 * Threadstart, einer nach dem Taktvorlauf, bevor die Messfenster
 * beginnen. Der letzte eintreffende Thread setzt den Zaehler zurueck und
 * erhoeht die Generation; die wartenden verlassen die Barriere erst,
 * wenn sie den Generationswechsel sehen. Ein Thread kann die Barriere
 * damit nicht "ueberrunden", weil er ohne Generationswechsel gar nicht
 * herauskommt. */
typedef struct { volatile int arrived; volatile int gen; int target; } StartBarrier;

static void barrier_wait(StartBarrier *b) {
    if (!b || b->target <= 1) return;
    int g = __atomic_load_n(&b->gen, __ATOMIC_ACQUIRE);
    if (__atomic_add_fetch(&b->arrived, 1, __ATOMIC_SEQ_CST) == b->target) {
        __atomic_store_n(&b->arrived, 0, __ATOMIC_RELAXED);
        __atomic_add_fetch(&b->gen, 1, __ATOMIC_SEQ_CST);
        return;
    }
    /* Reiner Spin waere bei -t weit oberhalb der Kernzahl darauf
     * angewiesen, dass der Scheduler jeden Thread praeemptiv drankommen
     * laesst. Das tut er zwar (getestet: 32 Threads auf einem Kern
     * laufen sauber durch), aber nach einem grosszuegigen Spin-Budget
     * kostet Yield nichts mehr und macht den Fall unabhaengig vom
     * Scheduler-Verhalten. Im Normalfall - Threadzahl gleich Kernzahl -
     * sind alle Threads laengst da, bevor das Budget aufgebraucht ist,
     * die Startausrichtung bleibt also jitterfrei. */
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

/* Barriere des gerade laufenden Arbeitsplans. Als Dateivariable statt
 * als Parameter durch saemtliche Kernel-Signaturen: die Messungen laufen
 * strikt nacheinander, es ist also immer hoechstens ein Plan aktiv.
 * run_plan() setzt den Zeiger vor dem Erzeugen der Threads und loescht
 * ihn nach dem Join; im einthreadigen Sonderfall bleibt er NULL und
 * bench_sync() ist wirkungslos. */
static StartBarrier *g_bench_bar = NULL;
static void bench_sync(void) { barrier_wait(g_bench_bar); }

/* ─── Nachlauflast (seit 0.7.3) ──────────────────────────────────────
 *
 * Die Threads begannen seit 0.7.2 synchron (bench_sync), hoerten aber
 * einzeln auf: wer zuletzt fertig wurde, mass seine letzten Fenster bei
 * fallender Konkurrenz - im Extremfall allein. Der noetige Versatz
 * entsteht von selbst, denn ein Fenster endet erst nach dem naechsten
 * VOLLSTAENDIGEN Batch, und batch wird je Thread getrennt kalibriert:
 * liegt ein Pass knapp unter der Fensterlaenge, kippt die Passzahl je
 * Fenster zwischen 1 und 2, und der Versatz betraegt ein ganzes Fenster.
 * Ueber neun Fenster summiert sich das auf fast 100 ms.
 *
 * Messbar war es daran, dass die Ausreisser fast ausschliesslich im
 * LETZTEN Fenster lagen (351 von 369 Faellen bei 16 Threads) und ihr
 * Faktor mit der Threadzahl skalierte (max. 3,8x bei 4, max. 12,1x bei
 * 16 Threads). Auf echter Hardware kommt hinzu, dass ein allein
 * laufender Thread nicht nur mehr Bandbreite bekommt, sondern die Ebene
 * wechselt: was zu sechzehnt den L3 ueberlaeuft, liegt allein im L2 -
 * daher Faktoren jenseits der Threadzahl.
 *
 * Der Median hat das weggefiltert, das Guetemass nicht; es meldete
 * dadurch auf jeder Maschine vierstellige Werte.
 *
 * Loesung: ein Thread, der seine Fenster durch hat, meldet sich fertig
 * und laeuft UNGEMESSEN weiter, bis alle fertig sind - die Last bleibt
 * damit ueber die gesamte Messung konstant. Bewusst KEINE Barriere je
 * Fenster: die Zahl der Barrieredurchlaeufe muesste dann ueber alle
 * Threads identisch sein, was bei aus der Per-Thread-Groesse
 * abgeleiteten Fensterzahlen (seq_runs_for(), Restaufgabe in
 * plan_split()) nicht garantiert ist - und ein wartender Thread erzeugt
 * keine Speicherlast, verschoebe die Konkurrenz also erneut. */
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

/* ─── Fensterprotokoll je Messpunkt (seit 0.7.5) ─────────────────────
 *
 * Jeder Thread legt seine Fensterwerte in seiner eigenen Zeile ab; nach
 * dem Join bildet run_plan() daraus das Aggregat je Fenster (Summe ueber
 * die Threads) und bewertet erst dieses. Der Grund steht bei
 * bench_note_spread().
 *
 * g_bench_slot ist thread-lokal, weil die Kernel-Signaturen (buf, size)
 * keinen Platz fuer eine Thread-Nummer haben und nur ueber run_plan()
 * erreicht werden; g_bench_win_n zaehlt, wie viele Threads tatsaechlich
 * abgelegt haben - die Random-Kernel messen ohne Fenster und liefern
 * nichts, ihr Punkt wird dadurch automatisch uebersprungen. */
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

/* Relative Streuung der Messfenster eines Punktes. Ein hoher Wert
 * heisst, dass der Durchsatz waehrend der Messung nicht konstant war -
 * also Fremdlast, Taktwechsel oder thermische Effekte im Spiel waren.
 * Wird am Ende ausgewiesen, damit ein verrauschter Lauf nicht als
 * belastbares Ergebnis missverstanden wird.
 *
 * Seit 0.7.3 der QUARTILSABSTAND (q3-q1) statt der Spannweite
 * (max-min). Die Spannweite wird von einem einzigen Fenster bestimmt,
 * waehrend der ausgegebene Wert der Median ist und gegen genau das
 * robust sein soll - das Guetemass widersprach damit der Zahl, die es
 * bewertet, und war nach oben unbegrenzt (gemessen: 6563 % auf einem
 * frisch gestarteten, leerlaufenden 9800X3D, 24 % im selben Lauf mit
 * -t 1). Der Quartilsabstand beschreibt die mittlere Haelfte der
 * Fenster und bleibt von einzelnen Ausreissern unberuehrt.
 *
 * Seit 0.7.5 bewertet es das THREAD-AGGREGAT je Fenster statt der
 * Fenster eines einzelnen Threads - derselbe Denkfehler wie 0.7.3, eine
 * Ebene hoeher: ausgegeben wird die SUMME ueber alle Threads, bewertet
 * wurde ein einzelner Summand. An Messpunkten nahe der Cache-Kapazitaet
 * konkurrieren die Threads um Cache-Plaetze und tauschen die Rollen
 * mehrfach waehrend der Messung: ein Thread laeuft ein Fenster lang
 * cache-resident, das naechste aus dem DRAM. Die Summe bleibt dabei
 * konstant, weil der Engpass geteilt ist - der einzelne Thread schwankt
 * um Faktor 5 (gemessen bei Sequential Copy @ 64 MiB, 9800X3D: einzelne
 * Threads 9 bis 53 GB/s, Aggregat ueber die gesamte Messung 480 bis
 * 550 GB/s). Das alte Mass meldete dafuer 382 %, das neue 7 %; ueber
 * alle 74 Messpunkte eines Laufs sank der Hoechstwert von 382 auf 31 %,
 * der Median von 18 auf 1 %.
 *
 * Ausgewiesen wird seit 0.7.5 der TYPISCHE Punkt (Median ueber alle
 * Messpunkte des Laufs), nicht mehr der schlechteste. Der Hoechstwert
 * ist eine Extremwertstatistik ueber rund 75 Messpunkte und wird von den
 * ein bis zwei Punkten knapp oberhalb der L3-Kapazitaet bestimmt, die
 * physikalisch bistabil sind - er schwankte auf einer leerlaufenden
 * Maschine ueber zehn Laeufe zwischen 16 und 60 % und unterschied sich
 * damit nicht von Laeufen UNTER Fremdlast (23 bis 29 %). Der Median
 * trennt beides sauber: 1 % im Leerlauf gegen 3 % (stress-ng, 4 CPU +
 * 4 VM) und 4 % (16 CPU + 8 VM). Der Hoechstwert bleibt samt Fundstelle
 * erhalten, aber als Hinweis auf den betroffenen Punkt, nicht als
 * Guetemass des Laufs.
 *
 * Was dieses Mass NICHT sieht: gleichmaessige Fremdlast. Sie senkt das
 * Niveau, ohne die Fenster untereinander ungleicher zu machen - kein
 * Streuungsmass kann sie erkennen. Dafuer sind der Governor-Hinweis und
 * der Vergleich der Werte selbst zustaendig.
 *
 * Die Fundstelle stammt aus g_cur_label, das progress() vor jedem
 * Messpunkt fuellt. Seit 0.7.5 laeuft die gesamte Buchfuehrung im
 * Hauptthread nach dem Join (bench_rate_spread() wird nur aus
 * run_plan() gerufen), deshalb ohne Atomics und ohne den frueheren
 * Umweg ueber spread_snapshot()/spread_label_if_new(). */
#define SPREAD_MAX_POINTS 512
/* Schwelle der Stabilitaetsmeldung. Gemessen auf einem leerlaufenden
 * 9800X3D: Median 1 % ueber vier Laeufe, 3 % unter stress-ng mit 4 CPU-
 * und 4 VM-Workern, 4 % mit 16+8. 5 % laesst dem Leerlauf bewusst reichlich
 * Abstand - eine Warnung, die auf ruhigen Maschinen regelmaessig
 * erscheint, wird ignoriert und ist damit wertlos. */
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
    /* k = n/4 trifft bei allen vorkommenden Fensterzahlen die Quartile:
     * n=11 -> [2],[8]   n=9 -> [2],[6]   n=7 -> [1],[5]. */
    int k = n / 4;
    int pct = (int)((sorted[n-1-k] - sorted[k]) / med * 100.0 + 0.5);
    if (g_spread_n < SPREAD_MAX_POINTS) g_spread_pct[g_spread_n++] = pct;
    if (pct > g_spread_max_pct) {
        g_spread_max_pct = pct;
        snprintf(g_spread_where, sizeof(g_spread_where), "%s", g_cur_label);
    }
}

/* Setzt die Streuungsbuchfuehrung fuer einen neuen Lauf zurueck - noetig
 * bei mehreren Laeufen im selben Prozess (Option [7] Summary x5), sonst
 * waeren "typical"/"worst spread" ab dem zweiten Lauf kumulativ ueber
 * ALLE bisherigen Laeufe statt nur ueber den aktuellen. */
static void spread_reset(void) {
    g_spread_n = 0;
    g_spread_max_pct = 0;
    g_spread_where[0] = '\0';
}

/* Median ueber alle bewerteten Messpunkte - die Kennzahl des Laufs.
 * -1, solange kein Punkt bewertet wurde (Latency Only, Random Only). */
static int spread_typical(void) {
    if (g_spread_n <= 0) return -1;
    int tmp[SPREAD_MAX_POINTS];
    memcpy(tmp, g_spread_pct, (size_t)g_spread_n * sizeof(int));
    for (int i = 1; i < g_spread_n; i++) {      /* Insertion Sort: n <= 512 */
        int v = tmp[i], j = i - 1;
        while (j >= 0 && tmp[j] > v) { tmp[j+1] = tmp[j]; j--; }
        tmp[j+1] = v;
    }
    return tmp[g_spread_n / 2];
}

/* Bewertet einen abgeschlossenen Messpunkt: Summe der Threadwerte je
 * Fensterindex, davon der Quartilsabstand. Wird nur vom Hauptthread nach
 * dem Join aufgerufen.
 *
 * Haben nicht alle Threads Fenster abgelegt, gehoerte der Punkt keinem
 * Sequential-Kernel (die Random-Kernel messen in EINEM langen Fenster
 * ohne Zwischenwerte) - dann gibt es nichts zu bewerten. */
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
/* Bis v6.1 stand hier ein __attribute__((optimize(...))) an
 * seq_write_pass() und seq_copy_pass(). Das hat zwar die Rueckfaltung
 * verhindert, aber einen Nebeneffekt mitgebracht: GCC inlinet Funktionen
 * mit abweichenden Optimierungsoptionen grundsaetzlich NICHT. Beide
 * Kernel kosteten dadurch einen echten Call pro Pass, waehrend
 * seq_read_pass() (ohne Attribut) inline gezogen wurde - bei kleinen
 * Chunks ein Faktor 2 (gemessen bei 512 B: 83 gegen 167 GB/s), und das
 * je nach GCC-Version unterschiedlich stark. Genau das Muster, das die
 * Linux-Write-Werte der kleinsten Testgroessen nach unten zog.
 *
 * Seit 0.7.0 steht -fno-tree-loop-distribute-patterns stattdessen im
 * Makefile. Es gilt damit einheitlich fuer die gesamte
 * Uebersetzungseinheit, beide Kernel bleiben inline-faehig, und das
 * Verhalten haengt nicht mehr von Compilerversion oder Attribut-Marotten
 * ab. "make verify" prueft per objdump, dass keine Rueckfaltung zu
 * memset/memcpy stattgefunden hat. */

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

static inline void seq_write_pass(uint64_t *p, size_t n) {
    for (size_t i = 0; i < n; i++) p[i] = SEQ_PATTERN;
}

static inline void seq_copy_pass(uint64_t *__restrict d,
                                 const uint64_t *__restrict s, size_t n) {
    for (size_t i = 0; i < n; i++) d[i] = s[i];
}

/* ─── Non-Temporal-Varianten (nur DRAM-Zeile der Zusammenfassung) ─────
 *
 * Die gesamte Tabelle misst bewusst mit TEMPORALEN Stores: NT-Stores
 * umgehen den Cache, eine mit "L1" oder "L2" beschriftete Zeile wuerde
 * damit DRAM messen. Der Preis ist, dass ein temporaler Store im DRAM
 * pro geschriebenem Byte zwei Byte Bustraffic erzeugt (Read-for-
 * Ownership plus spaeteres Zurueckschreiben) - DRAM-Write liegt deshalb
 * korrekterweise bei etwa der Haelfte von DRAM-Read, und Copy bei etwa
 * zwei Dritteln (drei Byte Traffic je kopiertem Byte).
 *
 * AIDA64 misst den DRAM-Punkt dagegen mit NT-Stores und beantwortet
 * damit eine andere Frage: welchen Schreibdurchsatz der Speicher
 * maximal liefert, wenn man den bestmoeglichen Befehlssatz einsetzt.
 * Dort steht Write ~ Read und Copy ~ Read. Beide Zahlen sind richtig,
 * sie messen nur Verschiedenes - deshalb seit 0.7.0 eine eigene
 * DRAM-NT-Zeile statt einer Umstellung der ganzen Tabelle. Ohne sie
 * stuende RAMmler bei DRAM-Write strukturell halb so hoch wie AIDA64,
 * was regelmaessig fuer einen Fehler gehalten wuerde.
 *
 * sfence am Ende ist Pflicht: NT-Stores sind schwach geordnet und
 * koennten sonst noch in den Write-Combining-Buffern haengen, wenn der
 * Timer bereits gestoppt hat. */
static inline void seq_write_nt_pass(uint64_t *p, size_t n) {
    const __m256i v = _mm256_set1_epi64x((long long)SEQ_PATTERN);
    size_t i = 0;
    /* _mm256_stream_si256 verlangt 32-Byte-Ausrichtung; der Vorlauf
     * bringt den Zeiger dorthin. Chunk-Offsets sind 64-Byte-ausgerichtet,
     * der Vorlauf greift also hoechstens am Pufferanfang. */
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

/* Kalibrierung und Median-Messung sind fuer alle Sequential-Kernel
 * identisch, nur der Pass selbst und die je Pass gezaehlten Bytes
 * unterscheiden sich. Bewusst als Makro und nicht per Callback: ein
 * Funktionszeiger im Messpfad wuerde genau die Inlining-Barriere wieder
 * einfuehren, die mit dem Wegfall von NO_LOOP_PATTERNS beseitigt wurde.
 *
 * Die Compiler-Barriere nach jedem Pass verhindert, dass der Optimierer
 * die Wiederholungen zusammenlegt (bei Read per Redundant-Load-
 * Elimination, bei Write per Dead-Store-Elimination); die
 * Vektorisierung INNERHALB eines Passes bleibt davon unberuehrt. */
#define SEQ_BENCH_CORE(PASS, BYTES_PER_PASS)                                \
    int runs = (g_bench_runs > 0) ? g_bench_runs : seq_runs_for(size);      \
    double *samples = (double *)alloca(runs * sizeof(double));              \
    uint64_t batch = 1;                                                     \
    /* Vorlauf: bringt die Kerne auf stabilen Takt, waermt den Cache und    \
     * bestimmt nebenbei die Batchgroesse, ab der die Uhrzeitabfrage        \
     * gegenueber der Nutzarbeit nicht mehr ins Gewicht faellt. Bewusst     \
     * ungemessen - sein einziger Zweck ist der eingeschwungene Zustand.    \
     * Abbruch, sobald SEQ_WARMUP_STABLE Bloecke in Folge nicht mehr        \
     * schneller wurden als der bisher beste; die Bestzeit ist das          \
     * Kriterium und nicht der Mittelwert, weil ein einzelner gestoerter    \
     * Block den Vorlauf sonst unnoetig verlaengern wuerde. */              \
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
            /* Solange die Batchgroesse noch waechst, sind die Zeiten       \
             * untereinander nicht vergleichbar - Bestwert verwerfen. */    \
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
    /* Genau EIN Barrieredurchlauf je Thread und Messpunkt - die Zahl der   \
     * Durchlaeufe muss ueber alle Threads identisch sein, sonst haengt der \
     * Lauf. Deshalb keine Barriere zwischen den Fenstern. */               \
    bench_sync();                                                           \
    /* Fenstergrenzen als ABSOLUTER Fahrplan ab der Barriere, nicht als    \
     * "10 ms ab jetzt" je Fenster (seit 0.7.5). Ein Fenster endet erst    \
     * nach dem naechsten VOLLSTAENDIGEN Batch, laeuft also regelmaessig   \
     * ueber die Sollzeit hinaus; mit relativer Rechnung addierte sich     \
     * dieser Ueberhang ueber die Fenster auf, und da batch je Thread      \
     * getrennt kalibriert wird, drifteten die Threads gegeneinander (bis  \
     * zu 60 ms ueber neun Fenster gemessen). Das Aggregat je Fensterindex \
     * verglich dann Zeitraeume, die sich kaum noch ueberlappen. Der       \
     * Fahrplan holt den Ueberhang im naechsten Fenster wieder ein; ist    \
     * ein einzelner Batch laenger als die Fensterlaenge (groesste         \
     * Testgroessen), bleibt es wie bisher bei einem Batch je Fenster. */  \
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
    /* Rohwerte in Fensterreihenfolge ablegen, bevor sortiert wird -        \
     * run_plan() bildet daraus nach dem Join das Aggregat je Fenster. */   \
    bench_win_publish(samples, runs);                                       \
    /* Nachlauf: weiterarbeiten, bis der letzte Thread durch ist - sonst  \
     * misst genau dieser seine letzten Fenster bei fallender Konkurrenz. \
     * Ungemessen, nur als Last (siehe bench_done_mark). */               \
    bench_done_mark();                                                      \
    while (!bench_done_all()) {                                             \
        PASS; __asm__ __volatile__("" ::: "memory");                        \
    }                                                                       \
    qsort(samples, runs, sizeof(double), cmp_double)

/* SEQ_BENCH_CORE ohne das abschliessende return: seq_read_bench() haengt
 * dazwischen (void)sink; ein, um den volatile-Akkumulator als "gelesen"
 * auszuweisen - sonst warnt ein neuerer GCC mit
 * -Wunused-but-set-variable, obwohl der volatile-Store an sich schon
 * nicht wegoptimiert werden darf (das ist der eigentliche Zweck von
 * sink: seq_read_pass() hat sonst keinen beobachtbaren Effekt und
 * koennte sonst insgesamt entfallen). Alle anderen Kernel schreiben
 * direkt in den Puffer und brauchen diesen Umweg nicht. */
#define SEQ_BENCH(PASS, BYTES_PER_PASS)                                     \
    SEQ_BENCH_CORE(PASS, BYTES_PER_PASS);                                   \
    return samples[runs/2];

/* buf ist bewusst nicht const: alle Puffer sind schreibbar, und die
 * Random-Kernel brauchen Schreibzugriff fuer den Kettenaufbau. Ein
 * gemeinsamer Funktionszeigertyp fuer beide erspart const-Casts im
 * Messpfad. */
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

/* Gezaehlt werden seit 0.7.0 2 x size - einmal gelesen, einmal
 * geschrieben, wie bei STREAM und AIDA64. Bis v6.1 zaehlte nur size,
 * womit Copy nicht bei (Read+Write)/2 landete, sondern beim harmonischen
 * Mittel R*W/(R+W) - rechnerisch korrekt, aber gegenueber jedem
 * Vergleichswerkzeug um Faktor 2 zu niedrig. */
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

/* ─── Random Benchmarks: mehrkettige Zeigerjagd (seit 0.7.0) ─────────
 *
 * Bis v6.1 erzeugten die Random-Kernel ihre Adressen per xorshift64 plus
 * Fastrange. Das misst bei cache-residenten Groessen den Adressgenerator
 * und nicht den Cache: 143 GB/s bei 8 gezaehlten Byte je Zugriff sind
 * 18 Mrd. Zugriffe/s, auf 16 Kernen bei ~5,2 GHz also 4,6 Zyklen pro
 * Zugriff - waehrend der Kernel rund 11-12 uops braucht (6 fuer
 * xorshift, dazu Multiplikation, Shift, Adressrechnung, Prefetch, Load).
 * Der tatsaechliche Line-Traffic laege bei 1149 GB/s, der L1 schafft
 * sequenziell 4077. Sichtbare Folge: L1, L2 und L3 lieferten praktisch
 * denselben Wert, die Ebenen waren nicht unterscheidbar.
 *
 * Ersetzt durch das Verfahren von Intel MLC: RND_CHAINS unabhaengige
 * Zeigerketten je Thread. Pro Zugriff bleibt genau ein Load uebrig - die
 * Adresse der naechsten Runde IST der geladene Wert. Kein PRNG, keine
 * Multiplikation, keine Adressarithmetik. Damit ist der Kernel im L1
 * load-port-limitiert, in L2/L3 fill-limitiert und im DRAM durch die
 * Memory-Level-Parallelitaet begrenzt - die Ebenen trennen sich.
 *
 * Preis: Prefetching ist per Konstruktion unmoeglich (die Adresse ist
 * erst nach dem Load bekannt), und die Werte sind mit denen bis v6.1
 * nicht vergleichbar.
 *
 * RND_CHAINS = 16 unabhaengige Ketten je Thread. Der Wert bestimmt die
 * erreichbare Parallelitaet: zu wenige Ketten messen Latenz statt
 * Bandbreite, zu viele sprengen die Zahl der Miss-Buffer je Kern (auf
 * aktuellen Zen- und Core-Designs rund 24). 16 haelt Abstand nach oben
 * und deckt sich mit der Groessenordnung, die MLC verwendet. Dass die
 * 16 Offsets nicht komplett in Register passen und teilweise auf den
 * Stack spillen, ist hingenommen: die Spill-Slots liegen dauerhaft im
 * L1, kosten also Store-to-Load-Forwarding statt eines Cache-Zugriffs,
 * und ab L2 spielt es ohnehin keine Rolle mehr. */

#define RND_CHAINS  16
#define RND_INNER   32      /* Runden zwischen zwei Deadline-Pruefungen */

/* Baut in [base, base+len) bis zu RND_CHAINS disjunkte Zeigerketten und
 * legt deren Startoffsets in starts[] ab. Rueckgabe: Anzahl tatsaechlich
 * gebauter Ketten (0 = Bereich zu klein).
 *
 * Der Nachfolger-Offset steht in den ersten 8 Byte jedes 64-B-Blocks,
 * die Kette braucht also KEINEN zusaetzlichen Speicher - anders als ein
 * separates Indexarray, das bei L1-Messungen einen erheblichen Teil des
 * Caches belegen und das Ergebnis verfaelschen wuerde.
 *
 * Konstruktion per Sattolo (j strikt kleiner i): das Ergebnis ist
 * garantiert EIN Zyklus ueber alle Bloecke des Abschnitts, die Jagd
 * besucht also jeden Block genau einmal pro Umlauf. Fisher-Yates wuerde
 * dagegen in mehrere kurze Zyklen zerfallen und einen Teil des
 * Arbeitssets nie beruehren.
 *
 * Der Aufbau laeuft je Thread auf dessen eigenem Abschnitt und damit
 * parallel; bei 2 GiB auf 32 Threads sind das rund 1 Mio. Bloecke je
 * Thread. Er gehoert VOR die Start-Barriere, nicht in den Messpfad. */
/* Aufteilung des Abschnitts in Ketten - reine Rechnung, ohne
 * Speicherzugriff. Aufbau und Messpfad muessen exakt dieselbe Aufteilung
 * verwenden, deshalb steht sie an genau einer Stelle. */
static int rnd_chain_starts(size_t len, size_t *starts) {
    size_t nb_total = len / 64;
    if (nb_total == 0) return 0;
    int chains = RND_CHAINS;
    if ((size_t)chains > nb_total) chains = (int)nb_total;
    size_t per = nb_total / (size_t)chains;
    if (per == 0) return 0;
    for (int c = 0; c < chains; c++) starts[c] = (size_t)c * per * 64;
    return chains;
}

static int rnd_chains_build(char *base, size_t len, uint64_t seed,
                            size_t *starts) {
    size_t nb_total = len / 64;
    int chains = rnd_chain_starts(len, starts);
    if (chains <= 0) return 0;
    size_t per = nb_total / (size_t)chains;

    uint64_t st = seed ? seed : 0x243F6A8885A308D3ULL;
    for (int c = 0; c < chains; c++) {
        size_t first = (size_t)c * per;
        /* Der letzten Kette faellt der Rest zu, damit kein Block des
         * Abschnitts unberuehrt bleibt. */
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
        /* Blockindex -> absoluter Byte-Offset relativ zu base, damit der
         * Messpfad ohne jede Rechnung auskommt. */
        for (size_t i = 0; i < cnt; i++) {
            uint64_t *h = (uint64_t *)(seg + i * 64);
            *h = (uint64_t)((first + (size_t)*h) * 64);
        }
    }
    return chains;
}

/* Vorbereitungsfunktion, die der Worker VOR der Start-Barriere aufruft -
 * so beginnen alle Threads die eigentliche Messung gleichzeitig, statt
 * dass frueh fertige Threads bereits messen, waehrend andere noch Ketten
 * bauen. Der Seed leitet sich aus der Pufferadresse ab: je Thread
 * verschieden, aber ueber Laeufe hinweg reproduzierbar. */
static void rnd_prepare(char *buf, size_t size) {
    size_t starts[RND_CHAINS];
    rnd_chains_build(buf, size,
                     (uint64_t)(uintptr_t)buf * 0x9E3779B97F4A7C15ULL, starts);
}

/* Gezaehlt werden 8 Byte je Zugriff - die tatsaechlich gelesenen bzw.
 * geschriebenen Nutzbytes, nicht die 64 Byte der angefassten Line. Diese
 * Zaehlweise bleibt gegenueber v6.1 unveraendert, damit klar bleibt, was
 * die Zahl bedeutet; die Sektionsueberschrift weist sie aus. */
static double rnd_read_bench(char *buf, size_t size) {
    size_t starts[RND_CHAINS];
    int nc = rnd_chain_starts(size, starts);
    if (nc <= 0) return -1.0;

    size_t off[RND_CHAINS];
    for (int c = 0; c < nc; c++) off[c] = starts[c];

    uint64_t iters = 0;
    uint64_t t0 = ns_now(), deadline = t0 + (uint64_t)(BENCH_SEC * 1e9);
    while (ns_now() < deadline) {
        for (int k = 0; k < RND_INNER; k++)
            for (int c = 0; c < nc; c++)
                off[c] = (size_t)*(const uint64_t *)(buf + off[c]);
        iters += (uint64_t)RND_INNER * (uint64_t)nc;
    }
    uint64_t t1 = ns_now();
    /* Verhindert, dass der Optimierer die Jagd als tot erkennt. */
    __asm__ __volatile__("" :: "r"(off) : "memory");
    return (double)iters * 8 / ((t1 - t0) / 1e9) / 1e9;
}

/* Write laedt den Kettenzeiger und schreibt in Byte 8-16 DESSELBEN
 * Blocks - der Zeiger in Byte 0-8 bleibt damit intakt und die Kette
 * ueber alle Wiederholungen gueltig. Der Ladezugriff trifft dieselbe
 * Cache-Line wie der Store, kostet also keinen zusaetzlichen
 * Line-Transfer. Gezaehlt werden die 8 geschriebenen Byte. */
static double rnd_write_bench(char *buf, size_t size) {
    size_t starts[RND_CHAINS];
    int nc = rnd_chain_starts(size, starts);
    if (nc <= 0) return -1.0;

    size_t off[RND_CHAINS];
    for (int c = 0; c < nc; c++) off[c] = starts[c];

    uint64_t iters = 0;
    uint64_t t0 = ns_now(), deadline = t0 + (uint64_t)(BENCH_SEC * 1e9);
    while (ns_now() < deadline) {
        for (int k = 0; k < RND_INNER; k++)
            for (int c = 0; c < nc; c++) {
                uint64_t next = *(const uint64_t *)(buf + off[c]);
                *(uint64_t *)(buf + off[c] + 8) = next;
                off[c] = (size_t)next;
            }
        iters += (uint64_t)RND_INNER * (uint64_t)nc;
    }
    uint64_t t1 = ns_now();
    __asm__ __volatile__("" :: "r"(off) : "memory");
    return (double)iters * 8 / ((t1 - t0) / 1e9) / 1e9;
}

/* Copy folgt der Kette in src und schreibt an denselben Offset in dst.
 * dst braucht dafuer keine eigene Kette - die Adressfolge kommt
 * vollstaendig aus src, dst wird nur beschrieben. Gezaehlt werden seit
 * 0.7.0 16 Byte je Zugriff (8 gelesen + 8 geschrieben), analog zur
 * verdoppelten Zaehlung bei Sequential Copy. */
static double rnd_copy_bench(char *dst, char *src, size_t size) {
    size_t starts[RND_CHAINS];
    int nc = rnd_chain_starts(size, starts);
    if (nc <= 0) return -1.0;

    size_t off[RND_CHAINS];
    for (int c = 0; c < nc; c++) off[c] = starts[c];

    uint64_t iters = 0;
    uint64_t t0 = ns_now(), deadline = t0 + (uint64_t)(BENCH_SEC * 1e9);
    while (ns_now() < deadline) {
        for (int k = 0; k < RND_INNER; k++)
            for (int c = 0; c < nc; c++) {
                uint64_t next = *(const uint64_t *)(src + off[c]);
                *(uint64_t *)(dst + off[c]) = next;
                off[c] = (size_t)next;
            }
        iters += (uint64_t)RND_INNER * (uint64_t)nc;
    }
    uint64_t t1 = ns_now();
    __asm__ __volatile__("" :: "r"(off) : "memory");
    return (double)iters * 16 / ((t1 - t0) / 1e9) / 1e9;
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

/* Seit 0.7.0 werden ALLE Worker gepinnt, nicht mehr nur der
 * Latenz-Thread. Zwei Gruende:
 *
 * 1. Ohne Pinning entscheidet der Scheduler ueber die Kernbelegung. Bei
 *    16 Threads auf 32 logischen CPUs darf er zwei davon auf dasselbe
 *    Kernpaar legen und andere Kerne leer lassen - die privaten
 *    L1/L2-Messungen der Zusammenfassung setzen aber genau voraus, dass
 *    jeder Thread einen eigenen physischen Kern und damit einen eigenen
 *    L1/L2 hat.
 * 2. Die Linux/Windows-Differenz der L1-Zeile (2759 gegen 4077 GB/s auf
 *    identischer Hardware) ist ohne feste Zuordnung nicht erklaerbar,
 *    weil beide Scheduler unterschiedlich platzieren.
 *
 * g_nopin schaltet es fuer Umgebungen ab, in denen Affinitaet nicht
 * gesetzt werden darf (Container mit cgroup-Beschraenkung, exotische
 * Scheduler). Ein fehlgeschlagener Pin ist kein Fehler - dann laeuft es
 * wie bis v6.1. */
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
/* Optionaler Vorbereitungsschritt, der VOR der Start-Barriere laeuft -
 * gebraucht fuer den Aufbau der Random-Zeigerketten. NULL fuer alle
 * Sequential-Kernel. */
typedef void   (*PrepFn)(char *, size_t);

/* ─── Arbeitsplan (seit 0.7.0) ───────────────────────────────────────
 *
 * Bis v6.1 gab es zwei getrennte Verteilmodelle - run_*_mt() teilte eine
 * Gesamtgroesse gleichmaessig auf, run_*_private() gab jedem Thread
 * einen eigenen Puffer fester Groesse - und keines von beiden kannte
 * Kernzuordnung oder L3-Domains. Die proportionale L3-Aufteilung auf
 * heterogene CCDs laesst sich in keinem der beiden ausdruecken.
 *
 * Der Arbeitsplan vereinheitlicht das: eine Liste aus (Offset, Laenge,
 * CPU) je Worker, aufgebaut von einer der plan_*-Funktionen und
 * ausgefuehrt von den drei run_*_plan-Funktionen. Damit gibt es genau
 * eine Stelle, an der Threads erzeugt, gepinnt und synchronisiert
 * werden, und die Verteilstrategie steckt vollstaendig im Plan. */
typedef struct {
    int    n;
    size_t off[MAX_THREADS];
    size_t len[MAX_THREADS];
    int    cpu[MAX_THREADS];   /* -1 = nicht pinnen */
    size_t total;              /* Summe der Laengen - fuer Anzeige/Label */
} WorkPlan;

/* Gleichmaessige Aufteilung einer Gesamtgroesse (Sweep-Tabelle, DRAM).
 * Der letzten Aufgabe faellt der Rest zu, damit die Summe exakt der
 * Testgroesse entspricht. */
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

/* Private Puffer gleicher Groesse (L1/L2). Seit 0.7.0 ein Thread je
 * PHYSISCHEM Kern: L1 und L2 gehoeren dem Kern, nicht dem SMT-Thread -
 * zwei Geschwister mit je einem cache-grossen Puffer ueberbuchen die
 * Ebene um Faktor zwei und messen dadurch die naechsthoehere. */
static void plan_private(WorkPlan *p, size_t size, int threads,
                         const Topology *topo, size_t bufbytes) {
    p->n = 0; p->total = 0;
    if (size == 0) return;
    int t = threads;
    if (topo && topo->phys_cores > 0 && t > topo->phys_cores)
        t = topo->phys_cores;
    if (t < 1) t = 1;
    if (t > MAX_THREADS) t = MAX_THREADS;
    /* threads * size muss in den Hauptpuffer passen - die privaten
     * Puffer sind Ausschnitte daraus, es wird nichts zusaetzlich
     * alloziert. */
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

/* L3: je Domain 75 % ihrer EIGENEN Groesse, innerhalb der Domain
 * gleichmaessig auf deren physische Kerne verteilt.
 *
 * Ein gemeinsamer Nenner ueber alle Domains (n_domains x 0,75 x
 * kleinster L3) waere einfacher, wuerde auf heterogenen CCDs aber den
 * groesseren Cache verschenken: beim 9950X3D stehen 96 und 32 MiB
 * nebeneinander, proportional ergibt das 72 MiB auf CCD0 und 24 MiB auf
 * CCD1 statt 2 x 24 MiB. Beide Domains bleiben so bei 75 % Fuellgrad -
 * genau die Bedingung, die der Messpunkt braucht.
 *
 * Untergrenze: jeder Thread muss mindestens L3_MIN_CHUNK_X_L2 mal
 * seinen privaten L2 bearbeiten, sonst misst die L3-Zeile L2. Notfalls
 * laufen weniger Threads je Domain; reicht selbst einer nicht, meldet
 * die Funktion 0 und die Ebene entfaellt, statt eine falsche Zahl
 * auszuweisen. */
static int plan_l3(WorkPlan *p, const CacheInfo *c, const Topology *topo,
                   int threads, size_t bufbytes) {
    p->n = 0; p->total = 0;
    if (!topo || topo->n_domains < 1) return 0;
    size_t min_chunk = c->l2 * L3_MIN_CHUNK_X_L2;
    size_t off = 0;
    int n = 0;

    for (int d = 0; d < topo->n_domains; d++) {
        size_t budget = level_target(topo->domain_l3[d]);
        if (budget == 0) continue;
        int cores = topo->domain_cores[d];
        if (cores < 1) continue;
        /* Nutzervorgabe -t proportional auf die Domains verteilen. */
        if (threads < topo->phys_cores) {
            int share = threads * cores / (topo->phys_cores > 0 ? topo->phys_cores : 1);
            if (share < 1) share = 1;
            if (share < cores) cores = share;
        }
        while (cores > 1 && budget / (size_t)cores < min_chunk) cores--;
        size_t chunk = (budget / (size_t)cores) & ~(size_t)63;
        if (chunk < min_chunk) return 0;    /* Ebene nicht messbar */

        for (int k = 0; k < cores && n < MAX_THREADS; k++) {
            if (off + chunk > bufbytes) return 0;
            /* k-ter physischer Kern DIESER Domain */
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

/* ─── Fortschrittszaehler der Zusammenfassung (seit 0.7.4) ───────────
 *
 * g_total muss VOR der Messung feststehen, aber ob eine Ebene ueberhaupt
 * gemessen wird (bw_ok, l3_ok, dram_valid) ergibt sich erst aus denselben
 * plan_*-Aufrufen, die spaeter auch die Messung selbst antreiben. Bis
 * 0.7.3 nahm die Budgetrechnung pauschal vier Ebenen zu je
 * sum_steps-Schritten an - die DRAM-NT-Zeile lief als fuenfte Ebene aber
 * mit, sobald run_seq gesetzt war (2 zusaetzliche Schritte fuer Write
 * und Copy), ohne dafuer budgetiert zu sein. Der Zaehler lief dadurch in
 * jedem Lauf mit Sequential-Anteil auf [N+2/N] statt [N/N].
 *
 * Diese Funktion spiegelt die Ueberspring- und bw_ok-Logik der
 * Messschleife in main() eins zu eins, misst dabei aber nichts - nur die
 * (billigen, reinen) plan_*-Aufrufe laufen mit. Sie und die Messschleife
 * muessen bei jeder Aenderung an der Ebenen-Logik gemeinsam angepasst
 * werden, aehnlich wie rnd_chain_starts()/rnd_chains_build() dieselbe
 * Aufteilung liefern muessen (siehe dort). */
static int sum_progress_steps(const CacheInfo *cache, const Topology *topo,
                              int threads, size_t max_size,
                              size_t dram_target, int dram_valid,
                              int run_seq, int run_rnd, int run_lat,
                              int dram_only) {
    int base_t = (threads > 1) ? threads : 1;
    WorkPlan l3plan;
    int l3_ok = plan_l3(&l3plan, cache, topo, base_t, max_size);
    size_t sizes[SUM_ROWS] = {
        level_target(cache->l1), level_target(cache->l2),
        l3_ok ? l3plan.total : level_target(cache->l3),
        dram_target, dram_target
    };
    int steps = 0;
    for (int l = 0; l < SUM_ROWS; l++) {
        /* DRAM Only zeigt nur die DRAM-/DRAM-NT-Zeile - L1/L2/L3
         * werden gar nicht erst betreten. */
        if (dram_only && l < 3) continue;
        if (l >= 3 && !dram_valid) continue;
        if (l == 2 && !l3_ok && !run_lat) continue;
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

        /* Muss exakt den progress()-Aufrufen im Messblock entsprechen:
         * DRAM NT (l==4) misst nur Write+Copy, alle anderen Ebenen
         * Read+Write+Copy; Random und Latenz lassen l==4 aus. */
        if (run_seq && bw_ok && l == 4) steps += 2;
        else if (run_seq && bw_ok)      steps += 3;
        if (run_rnd && bw_ok && l != 4) steps += 3;
        if (run_lat && l != 4)          steps += 1;
    }
    return steps;
}

typedef struct {
    ReadFn  rfn; WriteFn wfn; CopyFn cfn; PrepFn prep;
    char   *buf; char *src;
    size_t  size; double result;
    int     cpu;
    int     slot;              /* Zeile in g_bench_win (Fensterprotokoll) */
    StartBarrier *bar;
} Job;

/* Reihenfolge im Worker ist bewusst: pinnen, dann vorbereiten, dann
 * Barriere, dann messen.
 *  - Pinnen VOR allem anderen, damit auch der Kettenaufbau auf dem Kern
 *    laeuft, auf dem spaeter gemessen wird (sonst zieht er den Puffer in
 *    die Cache-Hierarchie eines fremden Kerns).
 *  - Barriere NACH der Vorbereitung, sonst wuerden frueh fertige Threads
 *    bereits messen, waehrend andere noch Ketten bauen. */
static void *job_thread(void *arg) {
    Job *j = (Job *)arg;
    g_bench_slot = j->slot;
    PinState pin = pin_to_cpu(j->cpu);
    /* Die Kette liegt in dem Puffer, aus dem die Adressfolge stammt -
     * bei Copy ist das src, sonst buf. */
    if (j->prep) j->prep(j->cfn ? j->src : j->buf, j->size);
    barrier_wait(j->bar);
    if (j->rfn)      j->result = j->rfn(j->buf, j->size);
    else if (j->wfn) j->result = j->wfn(j->buf, j->size);
    else if (j->cfn) j->result = j->cfn(j->buf, j->src, j->size);
    pin_restore(&pin);
    return NULL;
}

/* Gemeinsamer Ausfuehrungspfad. Aggregat ist die Summe der
 * Einzelergebnisse; ein Kernel, der -1 meldet (Bereich zu klein),
 * zaehlt als 0 statt das Aggregat zu verfaelschen. */
static double run_plan(const WorkPlan *p, ReadFn rfn, WriteFn wfn, CopyFn cfn,
                       PrepFn prep, char *buf, char *src) {
    if (p->n <= 0) return -1.0;
    /* Fensterzahl EINMAL fuer den ganzen Punkt festlegen, aus der
     * groessten Teilaufgabe: das Aggregat je Fenster (unten) setzt
     * voraus, dass alle Threads gleich viele Fenster fuellen. Die
     * groesste Teilaufgabe gibt dabei die kleinste Fensterzahl vor -
     * seq_runs_for() faellt mit der Groesse -, sodass kein Thread mehr
     * Fenster misst, als seine eigene Groesse rechtfertigt. */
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
        return r;
    }
    pthread_t tid[MAX_THREADS];
    Job jobs[MAX_THREADS];
    StartBarrier bar = { 0, 0, p->n };
    DoneCount    done = { 0, p->n };
    /* Ab hier koennen die Kernel ueber bench_sync() synchronisieren und
     * sich ueber bench_done_mark() abmelden - es laeuft immer nur ein
     * Plan gleichzeitig. Beide Zeiger stehen VOR pthread_create(), sonst
     * kann ein schneller Thread sie noch als NULL sehen. */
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
    /* Schlaegt pthread_create mitten in der Reihe fehl, wuerde die
     * Barriere auf nie erzeugte Threads warten - Ziel entsprechend
     * herabsetzen, sonst haengt der Lauf. */
    if (started < p->n) {
        __atomic_store_n(&bar.target,  started, __ATOMIC_SEQ_CST);
        __atomic_store_n(&done.target, started, __ATOMIC_SEQ_CST);
    }
    double total = 0;
    for (int i = 0; i < started; i++) {
        pthread_join(tid[i], NULL);
        if (jobs[i].result > 0) total += jobs[i].result;
    }
    g_bench_bar = NULL; g_bench_done = NULL;
    bench_rate_spread(started);
    return (started > 0) ? total : -1.0;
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

/* Nur ueber lat_pin_begin()/lat_pin_end() gesetzt - die Zeigerjagd selbst
 * bleibt unveraendert. cache darf NULL sein (dann kein Pinning). */
static double bench_latency_pinned(size_t size_bytes, const CacheInfo *cache,
                                   int verify_pages);

/* Sattolo statt Fisher-Yates plus Umbau-Pass: Sattolos Algorithmus
 * (j aus [0, i-1], also STRIKT kleiner i) erzeugt eine zufaellige
 * Permutation, die als Abbildung i -> chain[i] garantiert EIN einzelner
 * Zyklus ueber alle Elemente ist. Damit ist die Zeigerkette direkt
 * fertig - die bis v6.1 noetige zweite Allokation gleicher Groesse samt
 * Umbau-Pass entfaellt. Bei 2 GiB halbiert das den Speicherbedarf der
 * Latenzmessung von 4 auf 2 GiB.
 *
 * splitmix64 statt rand(): die alte Kombination aus zwei rand()-Werten
 * mit Modulo war sowohl verzerrt als auch von RAND_MAX der jeweiligen
 * libc abhaengig - also plattformverschieden. Der Seed bleibt fest,
 * Laeufe sind damit weiter reproduzierbar. */
/* verify_pages: nur bei genau EINEM Aufruf pro Programmlauf gesetzt (dem
 * mit der groessten tatsaechlich gemessenen Latenz-Groesse, siehe
 * print_latency()) - jede Latenz-Groesse alloziert und gibt ihren
 * Puffer sofort wieder frei, eine Verifikation gegen kleine Puffer
 * (z.B. 36 KiB) waere unterhalb der 2-MiB-Granularitaet ohnehin
 * bedeutungslos. Der g_page_mode==PAGE_UNKNOWN-Check innerhalb
 * verhindert, dass ein bereits durch buf_a/buf_b ermitteltes Ergebnis
 * (Sequential/Random liefen mit) ueberschrieben wird. */
static double bench_latency(size_t size_bytes, int verify_pages) {
    size_t n = size_bytes / sizeof(size_t);
    if (n < 2) return -1.0;
    size_t *chain = (size_t *)mem_alloc(size_bytes);
    if (!chain) return -1.0;
    for (size_t i = 0; i < n; i++) chain[i] = i;
    /* Das Befuellen oben faultet die Region vollstaendig ein - erst
     * danach steht fest, ob der Kernel grosse Seiten gewaehrt hat.
     * Muss VOR dem Freigeben passieren: nach mem_free() ist die Region
     * aus /proc/self/smaps_rollup wieder verschwunden. */
    if (verify_pages && g_page_mode == PAGE_UNKNOWN)
        page_mode_verify(size_bytes);
    uint64_t st = 0x5A5A5A5A5A5A5A5AULL;
    for (size_t i = n - 1; i > 0; i--) {
        size_t j = (size_t)sm64_below(&st, (uint64_t)i);   /* j < i */
        size_t tmp = chain[i]; chain[i] = chain[j]; chain[j] = tmp;
    }
    volatile size_t pos = 0;
    for (size_t i = 0; i < n; i++) pos = chain[pos];
    uint64_t iters = 0;
    uint64_t t0 = ns_now(), deadline = t0 + (uint64_t)(BENCH_SEC*1e9);
    pos = 0;
    while (ns_now() < deadline) {
        for (size_t i = 0; i < 512; i++) pos = chain[pos];
        iters += 512;
    }
    uint64_t t1 = ns_now(); (void)pos;
    mem_free(chain, size_bytes);
    return (double)(t1-t0) / (double)iters;
}

/* Pinning umschliesst bewusst AUCH den Aufbau der Zeigerkette, nicht nur
 * die eigentliche Messschleife: der Fisher-Yates-Shuffle und das
 * Befuellen von chain[] laufen sonst auf einem anderen Kern und ziehen
 * den Puffer in dessen Cache-Hierarchie - die anschliessende Messung
 * begaenne dann auf dem Ziel-CCD mit kaltem L3 und wuerde bei
 * cache-residenten Groessen zu hohe Werte liefern. */
static double bench_latency_pinned(size_t size_bytes, const CacheInfo *cache,
                                   int verify_pages) {
    PinState p = pin_to_cpu(cache ? cache->l3_cpu : -1);
    double r = bench_latency(size_bytes, verify_pages);
    pin_restore(&p);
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
        "  RAMmler " RAMMLER_VERSION RESET "  -  RAM Bandwidth & Latency Benchmark\n"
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
                           int threads_manual, const Topology *topo,
                           int pages_pending) {
    OSInfo u; get_os_info(&u);
    char l1s[16], l2s[16], l3s[16];
    fmt_size(l1s, c->l1); fmt_size(l2s, c->l2); fmt_size(l3s, c->l3);
    char cpu_model[128];
    detect_cpu_model(cpu_model, sizeof(cpu_model));
    double ram_gib = detect_ram_gib();
    printf(BOLD WHITE "  System\n" RESET);
    /* Erste Zeile, nicht nur im Header: dieser Block wird in der
     * Zusammenfassung absichtlich nochmal ausgegeben, damit ein
     * Screenshot von nur ihrem unteren Teil trotzdem zeigt, mit welcher
     * Version gemessen wurde - RAMmler-Versionen sind nicht gegeneinander
     * vergleichbar (siehe RAMmler_status.md). */
    printf(GRAY "  +- " RESET "Version     " CYAN RAMMLER_VERSION "\n" RESET);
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
    /* Physische Kerne stehen neben der Threadzahl, weil die privaten
     * Ebenen der Zusammenfassung seit 0.7.0 mit EINEM Thread je Kern
     * laufen - ohne diese Zahl waere die Fusszeile der Zusammenfassung
     * ("aggregated over N cores") nicht nachvollziehbar. */
    if (topo && topo->valid && topo->phys_cores != threads)
        printf(GRAY "  +- " RESET "Threads     " CYAN "%d%s" RESET
               GRAY "  (%d physical core%s)\n" RESET,
               threads, threads_manual ? " (manual)" : " (auto-detected)",
               topo->phys_cores, topo->phys_cores == 1 ? "" : "s");
    else
        printf(GRAY "  +- " RESET "Threads     " CYAN "%d%s\n" RESET,
               threads, threads_manual ? " (manual)" : " (auto-detected)");
    if (topo && !topo->valid)
        printf(GRAY "  +- " RESET "Topology    " YELLOW
               "not detected" RESET GRAY
               "  (no core pinning, L1/L2 may overlap)\n" RESET);
    printf(GRAY "  +- " RESET "Build       " CYAN "%s\n" RESET, build_isa_level());
    {
        char gov[64];
        detect_governor(gov, sizeof(gov));
        /* "performance" ist die Voraussetzung fuer reproduzierbare
         * Bandbreitenwerte - bei allem anderen entscheidet die
         * Hochtaktlatenz mit. */
        if (gov[0]) {
            if (strcmp(gov, "performance") == 0)
                printf(GRAY "  +- " RESET "Governor    " CYAN "%s\n" RESET, gov);
            else
                printf(GRAY "  +- " RESET "Governor    " CYAN "%s" RESET
                       GRAY "  (use 'performance' for reproducible figures)\n" RESET,
                       gov);
        }
    }
    /* Die Seitengroesse bestimmt die TLB-Abdeckung und damit die
     * Latenzwerte oberhalb weniger MiB: mit 4 KiB deckt ein
     * 4096-Eintrag-TLB nur 16 MiB ab, jenseits davon misst die Kurve
     * Page-Walks statt Cache. Ohne diese Zeile ist ein Screenshot mit
     * 26,7 ns L3-Latenz nicht von einem Hardwareproblem zu
     * unterscheiden.
     * Vor der Allokation (pages_pending=1, Menue-/-y-Anzeige) ist der
     * Modus grundsaetzlich noch nicht bekannt - unter Linux entscheidet
     * der Kernel erst beim tatsaechlichen Einpagen der Puffer. "pending"
     * statt "unknown" macht den Unterschied zu einem echten
     * Erkennungsfehlschlag klar: hier wurde noch gar nichts geprueft,
     * das Ergebnis folgt in der Zusammenfassung. Eine Sonden-Allokation
     * nur fuer diese Zeile waere keine verlaessliche Vorschau - eine
     * kleine Sonde sagt nichts ueber das Schicksal der eigentlichen,
     * viel groesseren Puffer, und eine gleich grosse Sonde wuerde genau
     * den Speicheraufwand verursachen, den der Latency-Only-Modus
     * eigentlich vermeiden soll. */
    if (pages_pending && g_page_mode == PAGE_UNKNOWN)
        printf(GRAY "  +- " RESET "Pages       " CYAN "pending" RESET
               GRAY "  (determined after allocation)\n" RESET);
    else if (g_page_note[0])
        printf(GRAY "  +- " RESET "Pages       " CYAN "%s" RESET
               GRAY "  (%s)\n" RESET, page_mode_str(), g_page_note);
    else
        printf(GRAY "  +- " RESET "Pages       " CYAN "%s\n" RESET, page_mode_str());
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
 * Control-Block. [8] bleibt bewusst unbelegt/unsichtbar - fuer
 * kuenftige Erweiterungen reserviert, aber noch nicht implementiert.
 * Kein Exit-Eintrag mehr (seit 0.7.6): das Fenster/Terminal einfach zu
 * schliessen erledigt dasselbe, eine eigene Menueoption dafuer war
 * ueberfluessig - Thread Count ruckt dadurch von [8] auf [9]. */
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
    printf(GRAY "  [9] " RESET "%-20s" GRAY " %s\n\n" RESET,
           "Thread Count", "Change worker thread count for this run");
    printf(BOLD WHITE "  Control\n" RESET);
    sep(0, 80);
    printf(GRAY "  [0] " RESET "Start Test\n\n");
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

/* ─── Fortschritt ────────────────────────────────────────────────── */
static int g_total, g_done;
static void progress(const char *mode, const char *op, const char *szlbl) {
    g_done++;
    /* Label des laufenden Messpunktes festhalten - bench_note_spread()
     * haengt es an den Streuungsrekord, damit die Warnung am Ende sagt,
     * WO sie herkommt statt nur DASS etwas gestreut hat. */
    /* fmt_size() richtet rechtsbuendig aus (" 16 KiB") - im Fliesstext
     * waere das eine doppelte Luecke. */
    const char *sz = szlbl;
    while (*sz == ' ') sz++;
    snprintf(g_cur_label, sizeof(g_cur_label), "%s %s @ %s", mode, op, sz);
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
                           const CacheInfo *cache, int min_idx) {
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
    /* Groesster tatsaechlich gemessener Punkt der Kurve - LAT_SIZES ist
     * aufsteigend sortiert, also der letzte Index, der nicht ueber
     * max_alloc_bytes liegt. Nur an DIESEM Punkt wird der Seitenmodus
     * verifiziert (siehe bench_latency()): im Latency-Only-Modus ist das
     * die einzige Stelle im Programm, an der ein hinreichend grosser
     * Puffer ueberhaupt existiert, um "grosse Seiten gewaehrt" von
     * "nicht gewaehrt" zu unterscheiden. min_idx (DRAM Only) schneidet
     * nur das UNTERE Ende ab, der groesste Punkt bleibt also unabhaengig
     * davon derselbe. */
    int last_idx = -1;
    for (int i = 0; i < N_LAT; i++)
        if (LAT_SIZES[i] <= max_alloc_bytes) last_idx = i;
    for (int i = 0; i < N_LAT; i++) {
        out_lats[i] = -1.0;
        if (LAT_SIZES[i] > max_alloc_bytes) continue;
        if (i < min_idx) continue;
        progress("Latency", "Curve", lat_labels[i]);
        out_lats[i] = bench_latency_pinned(LAT_SIZES[i], cache, i == last_idx);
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
static void csv_write_meta(FILE *f, const CacheInfo *c, const Topology *topo,
                            int threads, int threads_manual, TestSet set,
                            size_t max_mb, const char *stamp_human) {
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
    /* Physische Kerne und Seitenmodus gehoeren in den Kopf, weil beide
     * die Zahlen darunter direkt bestimmen: die Kernzahl die Aggregation
     * der privaten Ebenen, der Seitenmodus die Latenz oberhalb der
     * TLB-Abdeckung. */
    if (topo)
        fprintf(f, "Physical cores;%d%s\n", topo->phys_cores,
                topo->valid ? "" : " (topology not detected)");
    fprintf(f, "Pages;%s%s%s\n", page_mode_str(),
            g_page_note[0] ? " - " : "", g_page_note);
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
    /* Guetemass des Laufs. Gehoert in den Kopf, damit beim spaeteren
     * Vergleich zweier Dateien sofort ersichtlich ist, ob beide gleich
     * belastbar sind. Zwei Zeilen: der typische Punkt entscheidet ueber
     * die Belastbarkeit, der schlechteste sagt, wo es unruhig war.
     *
     * Die Schluessel nennen das Verfahren und wechseln mit ihm - 0.7.3
     * von Spannweite auf IQR, 0.7.5 vom Einzelthread auf das
     * Thread-Aggregat. Aeltere Dateien haben dadurch andere Schluessel
     * und werden nicht versehentlich gegen die neuen Werte gestellt. */
    {
        char where[80];
        int typ = spread_typical();
        fprintf(f, "Typical spread (IQR, aggregate);%d %%\n", typ < 0 ? 0 : typ);
        fprintf(f, "Worst spread (IQR, aggregate);%d %%;%s\n",
                g_spread_max_pct,
                csv_text(where, sizeof(where), g_spread_where));
    }
    fprintf(f, "\n");
}

/* Zusammenfassung - steht in beiden Dateien, in summary_logs als
 * einziger Datenblock. */
static void csv_write_summary(FILE *f, const SumRow *sum) {
    char sz[32], n1[32], n2[32], n3[32], n4[32], n5[32], n6[32], n7[32];
    fprintf(f, "Summary (bandwidth in GB/s, latency in ns)\n");
    fprintf(f, "Level;Size;Bytes;Threads;Buffer;"
               "SeqRead;SeqWrite;SeqCopy;RndRead;RndWrite;RndCopy;Latency\n");
    for (int l = 0; l < SUM_ROWS; l++) {
        if (!sum[l].valid) continue;
        const BWRow *b = &sum[l].bw;
        int bw = sum[l].bw.valid;
        fprintf(f, "%s;%s;%llu;", sum_name[l],
                csv_size(sz, sizeof(sz), sum[l].size),
                (unsigned long long)sum[l].size);
        if (bw) fprintf(f, "%d;", sum[l].threads);
        else    fprintf(f, ";");
        fprintf(f, "%s;", sum[l].priv ? "private" : "shared");
        /* Einzelne Felder statt der ganzen Gruppe pruefen: die NT-Zeile
         * hat nur Write und Copy, alles andere bleibt leer. */
        fprintf(f, "%s;%s;%s;%s;%s;%s;%s\n",
                csv_num(n1, sizeof(n1), bw ? b->seq_read  : -1.0, 3),
                csv_num(n2, sizeof(n2), bw ? b->seq_write : -1.0, 3),
                csv_num(n3, sizeof(n3), bw ? b->seq_copy  : -1.0, 3),
                csv_num(n4, sizeof(n4), bw ? b->rnd_read  : -1.0, 3),
                csv_num(n5, sizeof(n5), bw ? b->rnd_write : -1.0, 3),
                csv_num(n6, sizeof(n6), bw ? b->rnd_copy  : -1.0, 3),
                csv_num(n7, sizeof(n7), sum[l].lat, 2));
    }
    /* Ohne diese Hinweise waeren zwei Spalten missverstaendlich: bei
     * L1/L2 steht in Size die Groesse JE KERN, und die Copy-Werte zaehlen
     * beide Richtungen. */
    fprintf(f, "Note;L1/L2 size is per core (private buffer), "
               "aggregate = sum over cores\n");
    fprintf(f, "Note;levels measured at %d%% of cache size; "
               "copy counted as read+write\n",
            100 * LEVEL_FILL_NUM / LEVEL_FILL_DEN);
    fprintf(f, "Note;DRAM NT = non-temporal stores (no read-for-ownership), "
               "write/copy only\n");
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
            csv_write_meta(f, cache, topo, threads, threads_manual, set, max_mb, human);
            csv_write_summary(f, sum);
            fclose(f);
        } else { out_sum[0] = '\0'; ok = 0; }
    } else ok = 0;

    if (ensure_dir(LOG_DIR_COMPLETE)) {
        log_path(out_full, out_full_n, LOG_DIR_COMPLETE, stamp);
        FILE *f = fopen(out_full, "w");
        if (f) {
            csv_write_meta(f, cache, topo, threads, threads_manual, set, max_mb, human);
            /* Bloecke, zu denen es keine Messung gab, entfallen ganz -
             * eine Kopfzeile ohne Datenzeilen darunter waere in einer
             * Tabellenkalkulation nur irrefuehrend. Summary Only laesst
             * run_seq/run_rnd/run_lat absichtlich gesetzt (die
             * Zusammenfassung braucht alle drei), overspringt aber die
             * Sweep-Tabelle und Latenzkurve selbst - run_sweep faengt
             * genau diesen Fall zusaetzlich ab. */
            if ((run_seq || run_rnd) && run_sweep) {
                csv_write_bandwidth(f, rows, cache);
                fprintf(f, "\n");
            }
            if (run_lat && run_sweep) {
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

/* Senkt das Risiko, dass der Windows-Scheduler waehrend eines
 * Messfensters einen Hintergrundprozess vorzieht. ABOVE_NORMAL statt
 * HIGH/REALTIME: laeuft ohne Admin-Rechte und ohne UAC-Prompt, betrifft
 * nur den eigenen Prozess und endet automatisch mit ihm - kein
 * Registry-Eintrag, kein manuelles Zuruecksetzen noetig.
 *
 * Bewusst NICHT als Image-File-Execution-Options-Eintrag (Idee aus
 * debug/IFEO Test.bat, verworfen): IFEO-Schluessel haengen am
 * Programmnamen, nicht am Pfad - bei einer versionierten Datei
 * (RAMmler_<version>.exe) wuerde jeder Versionssprung den Eintrag
 * verwaisen lassen. Der In-Prozess-Aufruf hat dieses Problem nicht.
 *
 * Fehlschlag wird ignoriert: Normalprioritaet ist ein voellig
 * brauchbarer Fallback, keine Fehlermeldung noetig. */
static void raise_process_priority(void) {
    SetPriorityClass(GetCurrentProcess(), ABOVE_NORMAL_PRIORITY_CLASS);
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
/* Menuepunkt [8] - die Threadzahl war bisher nur ueber -t erreichbar.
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

        switch (line[0]) {
            case '1': *set = SET_ALL;  break;
            case '2': *set = SET_SEQ;  break;
            case '3': *set = SET_RND;  break;
            case '4': *set = SET_LAT;  break;
            case '5': *set = SET_DRAM; break;
            case '6': *set = SET_SUM;  break;
            case '7': *set = SET_SUM5; break;
            case '9': {
                int nt = prompt_thread_count(*threads, hw_threads);
                /* Nur als "manual" markieren, wenn sich der Wert
                 * tatsaechlich von der Erkennung unterscheidet - sonst
                 * behauptet der System-Block eine manuelle Wahl, wo der
                 * Nutzer nur bestaetigt hat. */
                *threads = nt;
                *threads_manual = (nt != hw_threads);
                break;
            }
            case '0': return 1;
            default:  break;  /* ungueltige Eingabe - Menue wird neu gezeichnet */
        }
    }
}

/* ─── main ───────────────────────────────────────────────────────── */

int main(int argc, char *argv[]) {
#ifdef _WIN32
    enable_ansi_console();
    raise_process_priority();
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
        else if (strcmp(argv[i], "--nopin") == 0)
            g_nopin = 1;
        else if (strcmp(argv[i], "-y") == 0 || strcmp(argv[i], "--yes") == 0)
            skip_menu = 1;
        else if ((strcmp(argv[i], "-t") == 0 || strcmp(argv[i], "--threads") == 0)
                 && i + 1 < argc)
            threads_override = atoi(argv[++i]);
        else if ((strcmp(argv[i], "-s") == 0 || strcmp(argv[i], "--set") == 0)
                 && i + 1 < argc) {
            const char *s = argv[++i];
            if      (strcmp(s, "all")  == 0) set = SET_ALL;
            else if (strcmp(s, "seq")  == 0) set = SET_SEQ;
            else if (strcmp(s, "rnd")  == 0) set = SET_RND;
            else if (strcmp(s, "lat")  == 0) set = SET_LAT;
            else if (strcmp(s, "dram") == 0) set = SET_DRAM;
            else if (strcmp(s, "sum")  == 0) set = SET_SUM;
            else if (strcmp(s, "sum5") == 0) set = SET_SUM5;
            else {
                fprintf(stderr, "Unknown test set '%s' (use all/seq/rnd/lat/dram/sum/sum5).\n", s);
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
    /* Kein srand() mehr: seit 0.7.0 nutzen sowohl die Latenzkette als
     * auch die Random-Zeigerketten splitmix64 mit festem, lokalem Seed.
     * Damit sind die Permutationen weiterhin ueber Laeufe hinweg
     * reproduzierbar (Regressionsvergleiche bleiben moeglich), aber
     * unabhaengig vom globalen libc-Zustand und threadsicher - mehrere
     * Worker bauen ihre Ketten gleichzeitig auf. */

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
    /* Die Topologie wird VOR jeder Messung ermittelt: sie bestimmt die
     * Threadzahl der privaten Ebenen, die Kernzuordnung aller Worker und
     * die L3-Domain-Aufteilung. Bei unvollstaendiger Erkennung
     * (topo.valid == 0) faellt alles auf "ein Kern je Thread, eine
     * Domain" zurueck, was dem Verhalten bis v6.1 entspricht - der
     * System-Block weist das aus. */
    Topology  topo  = detect_topology(&cache, detect_core_count());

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
     * wird (EOF, z.B. Strg+D, beendet hier sauber, ohne dass ueberhaupt
     * ein Puffer alloziert wurde - seit 0.7.6 der einzige Weg aus dem
     * Menue ohne [0] Start Test, ein eigener Exit-Menuepunkt entfiel).
     * Da menu_loop() Header+Sysinfo selbst zeichnet, werden sie im
     * Skriptbetrieb (-y) hier manuell einmal ausgegeben - sonst fehlt
     * bei automatisierten Laeufen jeglicher Hardware-Kontext im
     * Output. */
    if (skip_menu) {
        print_header();
        print_sysinfo(max_mb, &cache, threads, threads_manual, &topo, 1);
        print_testsettings(set);
        printf("\n");
    } else {
        int hw_threads = detect_core_count();
        if (hw_threads < 1) hw_threads = 1;
        if (!menu_loop(max_mb, &cache, &topo, &threads, &threads_manual, hw_threads, &set)) {
#ifdef _WIN32
            win_pause_exit();
#endif
            return 0;
        }
        printf("\n");
    }

    int run_seq = (set == SET_ALL || set == SET_SEQ || set == SET_DRAM
                   || set == SET_SUM || set == SET_SUM5);
    int run_rnd = (set == SET_ALL || set == SET_RND || set == SET_DRAM
                   || set == SET_SUM || set == SET_SUM5);
    int run_lat = (set == SET_ALL || set == SET_LAT || set == SET_DRAM
                   || set == SET_SUM || set == SET_SUM5);
    /* DRAM Only beschraenkt Sweep-Tabelle UND Latenzkurve auf den
     * letzten noch als L1/L2/L3 klassifizierten Punkt plus alle
     * folgenden DRAM-Punkte (dram_range_start()), und die
     * Zusammenfassung auf die DRAM-/DRAM-NT-Zeile - L1/L2/L3 werden dort
     * uebersprungen. run_seq/run_rnd/run_lat bleiben alle drei gesetzt,
     * denn im DRAM-Bereich soll wie bei All Tests jede Metrik laufen,
     * nur eben nicht ueber den vollen Groessenbereich. */
    int dram_only = (set == SET_DRAM);
    /* Summary Only und Summary x5 ueberspringen Sweep-Tabelle und
     * Latenzkurve komplett - gemessen wird ausschliesslich die
     * Zusammenfassung (bei x5 fuenfmal hintereinander, siehe
     * repeat_count weiter unten). run_seq/run_rnd/run_lat bleiben
     * gesetzt, weil die Zusammenfassung alle drei Metriktypen braucht;
     * run_sweep steuert separat, ob die TEST_SIZES/LAT_SIZES-Schleifen
     * ueberhaupt laufen. */
    int run_sweep = (set != SET_SUM && set != SET_SUM5);
    /* [7] Summary x5: misst denselben Summary-Block mehrfach
     * hintereinander im selben Prozess statt den Nutzer das Programm
     * fuenfmal manuell neu starten zu lassen - z.B. um zu sehen, wie
     * stark einzelne Laeufe auf einer vermeintlich ruhigen Maschine
     * noch schwanken. Alle anderen Testsets messen genau einmal. */
    int repeat_count = (set == SET_SUM5) ? SUM_REPEAT_COUNT : 1;

    /* Puffer werden nur alloziert, wenn Sequential- oder Random-Tests
     * ueberhaupt laufen - im Latency-Only-Modus alloziert
     * bench_latency() ihren Speicher selbst, die hier sonst reservierten
     * 2x Puffergroesse (Default: 2x 2 GiB) waeren komplett ungenutzt und
     * wuerden den Modus auf RAM-knappen Systemen unnoetig einschraenken.
     * free(NULL) ist unproblematisch, daher kein Sonderfall am Ende
     * noetig. */
    char *buf_a = NULL, *buf_b = NULL;
    if (run_seq || run_rnd) {
        buf_a = (char *)mem_alloc(max_size);
        buf_b = (char *)mem_alloc(max_size);
        if (!buf_a || !buf_b) {
            fprintf(stderr,"Allocation failed (%zu MiB).\n"
                    "Use a smaller limit: ./RAMmler <MiB>\n", max_mb);
            mem_free(buf_a, max_size); mem_free(buf_b, max_size);
#ifdef _WIN32
            win_pause_exit();
#endif
            return 1;
        }
        memset(buf_a, 0xAA, max_size);
        memset(buf_b, 0x55, max_size);
        /* Erst nach dem Befuellen: unter Linux entscheidet der Kernel
         * beim Einpagen, ob eine Region grosse Seiten bekommt. */
        page_mode_verify(2 * max_size);
    } else {
        /* Im Latency-Only-Modus alloziert bench_latency() selbst - hier
         * gibt es also gar keinen Puffer, den page_mode_verify() pruefen
         * koennte. Ein fruehe Aufruf mit expect_bytes=0 wuerde die
         * Vergleichsformel in page_mode_verify() trivial erfuellen und
         * IMMER "large pages" melden, unabhaengig davon, ob der Kernel
         * tatsaechlich welche gewaehrt hat (0 >= 0 gilt immer). Die
         * Verifikation passiert deshalb seit 0.7.0 stattdessen innerhalb
         * von print_latency(), am groessten tatsaechlich gemessenen
         * Punkt der Kurve - das ist der einzige Moment im
         * Latency-Only-Modus, an dem ein hinreichend grosser Puffer
         * ueberhaupt existiert. */
    }

    /* DRAM Only: Sweep-Tabelle und Latenzkurve beginnen erst am letzten
     * noch als L1/L2/L3 klassifizierten Punkt (Referenz fuer den
     * Uebergang), danach folgen alle DRAM-Punkte. In jedem anderen
     * Modus ist der Startindex 0 - keine Einschraenkung. */
    int dram_start     = dram_only ? dram_range_start(TEST_SIZES, N_SIZES, &cache) : 0;
    int lat_dram_start = dram_only ? dram_range_start(LAT_SIZES,  N_LAT,   &cache) : 0;

    int n_valid = 0;
    if (run_sweep)
        for (int i = 0; i < N_SIZES; i++)
            if (TEST_SIZES[i] <= max_mb*MB && i >= dram_start) n_valid++;

    /* Anzahl der tatsaechlich gemessenen Latenz-Groessen - print_latency()
     * ueberspringt LAT_SIZES-Eintraege oberhalb max_size (und, seit
     * 0.7.4, unterhalb lat_dram_start) stillschweigend (kein
     * progress()-Aufruf), ein pauschales N_LAT wuerde den Zaehler daher
     * nie ganz auf [N/N] auflaufen lassen. */
    int n_lat_valid = 0;
    if (run_sweep)
        for (int i = 0; i < N_LAT; i++)
            if (LAT_SIZES[i] <= max_size && i >= lat_dram_start) n_lat_valid++;

    int per_size = (run_seq ? 3 : 0) + (run_rnd ? 3 : 0);
    /* sum_progress_steps() spiegelt die Ebenen-Logik der Messschleife
     * exakt wider (siehe dort) - bis 0.7.3 nahm eine pauschale Formel
     * vier gleich teure Ebenen an und uebersah dabei die DRAM-NT-Zeile
     * als fuenfte, teilweise gemessene Ebene. */
    int sum_steps = sum_progress_steps(&cache, &topo, threads, max_size,
                                       dram_target, dram_valid,
                                       run_seq, run_rnd, run_lat, dram_only);
    g_total = n_valid * per_size + (run_lat ? n_lat_valid : 0) + sum_steps;

    /* Umschliesst Messung, Ausgabe und CSV-Protokollierung eines
     * kompletten Laufs - fuer alle Testsets ausser Summary x5 genau ein
     * Durchlauf. g_done und die Streuungsbuchfuehrung (spread_reset())
     * muessen JE DURCHLAUF neu beginnen, sonst waeren Fortschrittszaehler
     * und Stabilitaetsmeldung ab dem zweiten Lauf verfaelscht - Ersterer
     * liefe ueber g_total hinaus, Letztere zeigte kumulierte statt
     * lauf-eigene Werte. buf_a/buf_b, Cache-/Topologie-Erkennung und
     * die oben berechneten dram_target/n_valid/g_total bleiben ueber
     * alle Durchlaeufe hinweg unveraendert - nur echt neu zu messende
     * Werte muessen zurueckgesetzt werden. */
    for (int rep = 0; rep < repeat_count; rep++) {
        g_done = 0;
        spread_reset();
        if (repeat_count > 1)
            printf(BOLD WHITE "  Run %d/%d\n" RESET, rep + 1, repeat_count);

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
            if (!run_sweep) continue;
            if (sz > max_mb*MB) continue;
            if (i < dram_start) continue;
            rows[i].valid = 1;
            char szlbl[16]; fmt_size(szlbl, sz);

            /* Multi-Threading gilt fuer alle Cache-Ebenen inkl. L1/L2 (seit
             * v4.6 Standardverhalten, zuvor nur oberhalb L2 mit optionalem
             * -a-Flag). L1/L2 sind zwar pro-Kern-private Ressourcen, aber ein
             * aggregierter Multi-Core-Wert ("N Kerne liefern gleichzeitig
             * L1-resident Durchsatz") ist ein eigenstaendiges, valides Mass -
             * nur eben ein anderes als "Durchsatz eines einzelnen Kerns". */
            int t = (threads > 1) ? threads : 1;
            WorkPlan plan;
            plan_split(&plan, sz, t, &topo);

            if (run_seq) {
                progress("Sequential","Read",  szlbl); rows[i].seq_read  = run_read_plan (&plan, seq_read_bench,  NULL, buf_a);
                progress("Sequential","Write", szlbl); rows[i].seq_write = run_write_plan(&plan, seq_write_bench, NULL, buf_a);
                progress("Sequential","Copy",  szlbl); rows[i].seq_copy  = run_copy_plan (&plan, seq_copy_bench,  NULL, buf_b, buf_a);
            }
            if (run_rnd) {
                /* rnd_prepare baut die Zeigerketten vor der Start-Barriere -
                 * der Aufbau ist Vorbereitung, nicht Messung. */
                progress("Random",    "Read",  szlbl); rows[i].rnd_read  = run_read_plan (&plan, rnd_read_bench,  rnd_prepare, buf_a);
                progress("Random",    "Write", szlbl); rows[i].rnd_write = run_write_plan(&plan, rnd_write_bench, rnd_prepare, buf_a);
                progress("Random",    "Copy",  szlbl); rows[i].rnd_copy  = run_copy_plan (&plan, rnd_copy_bench,  rnd_prepare, buf_b, buf_a);
            }
        }

        /* ─── Zusammenfassung: ebenen-spezifische Messung ────────────────
         *
         * Die Sweep-Tabelle oben teilt eine Gesamtgroesse S auf T Threads
         * auf, jeder bekommt S/T. Fuer DRAM ist das richtig, fuer L1 und L2
         * grundsaetzlich nicht: beide Caches sind privat pro Kern, also
         * bestimmt S/T und nicht S, welche Ebene gemessen wird. Deshalb
         * misst die Zusammenfassung seit v6.0 eigenstaendig.
         *
         * 0.7.0 korrigiert daran drei Punkte:
         *   1. Die privaten Ebenen laufen mit einem Thread je PHYSISCHEM
         *      Kern statt je logischem. Zwei SMT-Geschwister mit je einem
         *      cache-grossen Puffer ueberbuchen L1/L2 um Faktor zwei und
         *      messen dadurch die naechsthoehere Ebene - auf dem 9950X3D lag
         *      die L2-Zeile deshalb UNTER der L3-Zeile.
         *   2. Gemessen wird bei 75 % der Ebenengroesse statt bei 100 %,
         *      also unterhalb des Kapazitaetslimits (siehe LEVEL_FILL_*).
         *   3. L3 wird proportional auf die Domains verteilt, jede bei 75 %
         *      ihrer eigenen Groesse (siehe plan_l3).
         *
         * Strategie je Ebene:
         *   L1, L2   privater Puffer je physischem Kern, Aggregat = Summe
         *            (Modell von AIDA64 und Intel MLC)
         *   L3       je Domain 75 % ihres eigenen L3, auf deren Kerne
         *            verteilt - L3 ist real pro CCD geteilt
         *   DRAM     geteilter Puffer bei 8x aggregierter L3-Groesse
         *   DRAM NT  derselbe Punkt mit non-temporalen Stores, nur Write
         *            und Copy */
        /* Seit 0.7.0 fuenf statt vier Zeilen: DRAM-NT kommt als eigener
         * Messpunkt hinzu (Erlaeuterung bei seq_write_nt_pass). */
        SumRow sum[SUM_ROWS];
        for (int l = 0; l < SUM_ROWS; l++) {
            sum[l].bw.valid = 0;
            sum[l].bw.seq_read = sum[l].bw.seq_write = sum[l].bw.seq_copy = -1.0;
            sum[l].bw.rnd_read = sum[l].bw.rnd_write = sum[l].bw.rnd_copy = -1.0;
            sum[l].lat = -1.0; sum[l].size = 0; sum[l].threads = 0;
            sum[l].priv = (l < 2); sum[l].valid = 0;
        }
        /* 75 % der Ebenengroesse statt exakt 100 % (siehe LEVEL_FILL_*).
         * L1/L2 sind Groessen JE THREAD, L3/DRAM Gesamtgroessen. */
        sum[0].size = level_target(cache.l1);
        sum[1].size = level_target(cache.l2);
        sum[2].size = 0;              /* von plan_l3() bestimmt */
        sum[3].size = dram_target;
        sum[4].size = dram_target;

        {
            int base_t = (threads > 1) ? threads : 1;
            const char *lvlname[SUM_ROWS] = { "Summary L1", "Summary L2",
                                              "Summary L3", "Summary DRAM",
                                              "Summary DRAM NT" };
            WorkPlan l3plan;
            int l3_ok = plan_l3(&l3plan, &cache, &topo, base_t, max_size);
            if (l3_ok) sum[2].size = l3plan.total;

            for (int l = 0; l < SUM_ROWS; l++) {
                /* DRAM Only zeigt in der Zusammenfassung ausschliesslich die
                 * DRAM-/DRAM-NT-Zeile - muss exakt dieselbe Bedingung sein
                 * wie in sum_progress_steps(), sonst laeuft der
                 * Fortschrittszaehler wieder auseinander. */
                if (dram_only && l < 3) continue;
                if (l >= 3 && !dram_valid) continue;
                if (l == 2 && !l3_ok && !run_lat) continue;
                /* Ohne gueltigen L3-Plan bleibt fuer die Latenz die
                 * 75-%-Groesse der groessten Domain - die Latenzmessung ist
                 * single-threaded und braucht keine Aufteilung. */
                if (l == 2 && !l3_ok) sum[2].size = level_target(cache.l3);
                size_t sz = sum[l].size;
                if (sz == 0) continue;

                WorkPlan plan;
                int bw_ok = 1;
                if (run_seq || run_rnd) {
                    if (l < 2) {
                        plan_private(&plan, sz, base_t, &topo, max_size);
                        if (plan.n <= 0) bw_ok = 0;
                    } else if (l == 2) {
                        if (!l3_ok) bw_ok = 0;
                        else plan = l3plan;
                    } else {
                        if (sz > max_size) bw_ok = 0;
                        else plan_split(&plan, sz, base_t, &topo);
                    }
                } else {
                    bw_ok = 0;
                }
                if (!bw_ok && !run_lat) continue;
                sum[l].threads  = bw_ok ? plan.n : 0;
                sum[l].valid    = 1;
                sum[l].bw.valid = bw_ok;

                char szlbl[16]; fmt_size_precise(szlbl, sz);
                /* Die NT-Zeile misst ausschliesslich Write und Copy: es gibt
                 * keinen sinnvollen non-temporalen Load auf normal
                 * gecachtem Speicher (movntdqa wirkt nur auf
                 * Write-Combining-Seiten), und Random/Latenz sind von der
                 * Store-Semantik unberuehrt. */
                if (run_seq && bw_ok && l == 4) {
                    progress(lvlname[l], "Write", szlbl);
                    sum[l].bw.seq_write = run_write_plan(&plan, seq_write_nt_bench, NULL, buf_a);
                    progress(lvlname[l], "Copy",  szlbl);
                    sum[l].bw.seq_copy  = run_copy_plan (&plan, seq_copy_nt_bench,  NULL, buf_b, buf_a);
                } else if (run_seq && bw_ok) {
                    progress(lvlname[l], "Read",  szlbl);
                    sum[l].bw.seq_read  = run_read_plan (&plan, seq_read_bench,  NULL, buf_a);
                    progress(lvlname[l], "Write", szlbl);
                    sum[l].bw.seq_write = run_write_plan(&plan, seq_write_bench, NULL, buf_a);
                    progress(lvlname[l], "Copy",  szlbl);
                    sum[l].bw.seq_copy  = run_copy_plan (&plan, seq_copy_bench,  NULL, buf_b, buf_a);
                }
                if (run_rnd && bw_ok && l != 4) {
                    progress(lvlname[l], "RRead",  szlbl);
                    sum[l].bw.rnd_read  = run_read_plan (&plan, rnd_read_bench,  rnd_prepare, buf_a);
                    progress(lvlname[l], "RWrite", szlbl);
                    sum[l].bw.rnd_write = run_write_plan(&plan, rnd_write_bench, rnd_prepare, buf_a);
                    progress(lvlname[l], "RCopy",  szlbl);
                    sum[l].bw.rnd_copy  = run_copy_plan (&plan, rnd_copy_bench,  rnd_prepare, buf_b, buf_a);
                }
                if (run_lat && l != 4) {
                    /* Latenz ist per Definition single-threaded und wird auf
                     * die groesste L3-Domain gepinnt. Bei L1/L2 entspricht
                     * die Groesse dem privaten Puffer EINES Threads, die
                     * Zeile bleibt also in sich konsistent; bei L3 wird die
                     * Groesse einer Domain verwendet, nicht die Summe ueber
                     * alle - ein einzelner Thread sieht nur seine eigene. */
                    size_t latsz = sz;
                    if (l == 2) latsz = level_target(cache.l3);
                    progress(lvlname[l], "Latency", szlbl);
                    sum[l].lat = bench_latency_pinned(latsz, &cache, 0);
                }
            }
        }

        printf("\033[2K\r");

        if (run_seq && run_sweep) print_bw_section("Sequential Bandwidth  (full-stream, copy = read+write)", rows, 1, &cache);
        if (run_rnd && run_sweep) print_bw_section("Random Bandwidth  (pointer chase, 16 chains/thread)", rows, 0, &cache);
        double lats[N_LAT];
        if (run_lat && run_sweep) {
            print_latency(max_size, lats, &cache, lat_dram_start);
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
        print_sysinfo(max_mb, &cache, threads, threads_manual, &topo, 0);
        printf(BOLD WHITE "  Summary  " GRAY
               "(L1/L2: private buffer per core, L3/DRAM: shared, "
               "%d%% of cache size)\n" RESET,
               100 * LEVEL_FILL_NUM / LEVEL_FILL_DEN);
        sep(0, 80);

        /* have_bw/have_lat bleiben getrennt, weil im Latency-Only-Modus
         * keine Bandbreitenwerte vorliegen, die Ebene aber trotzdem
         * erscheinen soll - und umgekehrt. */
        int have_bw[SUM_ROWS], have_lat[SUM_ROWS], have[SUM_ROWS];
        for (int l = 0; l < SUM_ROWS; l++) {
            have_bw[l]  = sum[l].valid && sum[l].bw.valid && (run_seq || run_rnd);
            have_lat[l] = sum[l].valid && (sum[l].lat >= 0);
            have[l]     = have_bw[l] || have_lat[l];
        }
        /* Die NT-Zeile misst ausschliesslich Sequential Write und Copy -
         * ohne Sequential-Tests hat sie keinen Inhalt. */
        if (!run_seq) have[4] = have_bw[4] = have_lat[4] = 0;

        char used[SUM_ROWS][16];
        for (int l = 0; l < SUM_ROWS; l++) {
            used[l][0] = 'n'; used[l][1] = '/'; used[l][2] = 'a'; used[l][3] = '\0';
            if (have[l]) fmt_size_precise(used[l], sum[l].size);
        }

        /* Kopf- UND Datenzeilen nutzen dieselbe run_seq/run_rnd/run_lat-
         * Bedingung fuer die Spaltenauswahl, sonst verrutschen die Spalten
         * gegeneinander. Nicht gemessene Spaltengruppen werden komplett
         * weggelassen statt mit "n/a" aufgefuellt. */
        printf(GRAY "  %-9s%-9s" RESET BOLD, "", "@Size");
        if (run_seq) printf("%-10s%-10s%-10s", "SeqRead", "SeqWrite", "SeqCopy");
        if (run_rnd) printf("%-10s%-10s%-10s", "RndRead", "RndWrite", "RndCopy");
        if (run_lat) printf("%-9s", "Latency");
        printf(RESET "\n");
        sep(0, 80);
        for (int l = 0; l < SUM_ROWS; l++) {
            if (!have[l]) continue;
            const BWRow *r = have_bw[l] ? &sum[l].bw : NULL;
            const char *col = sum_color[l];
            double lat = sum[l].lat;
            printf("  %s%-9s" RESET GRAY "%-9s" RESET, col, sum_name[l], used[l]);
            if (run_seq) {
                /* Einzelne Felder statt der ganzen Gruppe pruefen: die
                 * NT-Zeile hat Write und Copy, aber kein Read. */
                if (r && r->seq_read  >= 0) printf("%s%7.1f   " RESET, col, r->seq_read);
                else                        printf(GRAY "%7s   " RESET, "-");
                if (r && r->seq_write >= 0) printf("%s%7.1f   " RESET, col, r->seq_write);
                else                        printf(GRAY "%7s   " RESET, "-");
                if (r && r->seq_copy  >= 0) printf("%s%7.1f   " RESET, col, r->seq_copy);
                else                        printf(GRAY "%7s   " RESET, "-");
            }
            if (run_rnd) {
                if (r && r->rnd_read  >= 0) printf("%s%7.1f   " RESET, col, r->rnd_read);
                else                        printf(GRAY "%7s   " RESET, "-");
                if (r && r->rnd_write >= 0) printf("%s%7.1f   " RESET, col, r->rnd_write);
                else                        printf(GRAY "%7s   " RESET, "-");
                if (r && r->rnd_copy  >= 0) printf("%s%7.1f   " RESET, col, r->rnd_copy);
                else                        printf(GRAY "%7s   " RESET, "-");
            }
            if (run_lat) {
                if (lat >= 0) printf("%s%6.1f ns\n" RESET, col, lat);
                else          printf(GRAY "       -\n" RESET);
            } else {
                printf("\n");
            }
        }
        if (run_seq || run_rnd) {
            /* DRAM Only misst L1/L2 gar nicht - "aggregated over 0 cores"
             * waere irrefuehrend, der Zusatz entfaellt dann komplett. */
            if (have[0] || have[1]) {
                int priv_t = sum[0].threads > 0 ? sum[0].threads : sum[1].threads;
                printf(GRAY "  (Bandwidth in GB/s, copy counted as read+write  |  "
                       "L1/L2 aggregated over %d core%s  |  DRAM = 8x total L3 = %s)\n" RESET,
                       priv_t, priv_t == 1 ? "" : "s",
                       have[3] ? used[3] : "n/a");
            } else {
                printf(GRAY "  (Bandwidth in GB/s, copy counted as read+write  |  "
                       "DRAM = 8x total L3 = %s)\n" RESET,
                       have[3] ? used[3] : "n/a");
            }
            if (have[4])
                printf(GRAY "  (DRAM NT: non-temporal stores, no "
                       "read-for-ownership - the figure AIDA64 reports)\n" RESET);
            /* Streuung der Messfenster, ueber alle Punkte zusammengefasst
             * (Quartilsabstand des Thread-Aggregats, siehe
             * bench_note_spread). Der Median liegt auf einer ruhigen
             * Maschine bei 1 bis 2 %; ab SPREAD_WARN_PCT lief waehrend der
             * Messung etwas, das sich zeitlich veraendert hat - wechselnde
             * Fremdlast, Taktwechsel, thermische Drosselung. Der
             * schlechteste Punkt steht als Fundstelle dabei, denn die
             * Warnung ist ohne ihn nicht nachverfolgbar. */
            {
                int sp = spread_typical();
                if (sp >= SPREAD_WARN_PCT)
                    printf(YELLOW "  (Run stability: typical window spread %d%% (IQR "
                           "over %d points), worst %d%% at %s - something varied "
                           "during the run, re-run before using these figures)\n" RESET,
                           sp, g_spread_n, g_spread_max_pct,
                           g_spread_where[0] ? g_spread_where : "an unnamed point");
            }
        } else {
            printf(GRAY "  (Latency in ns  |  DRAM point = 8x total L3 = %s)\n" RESET,
                   have[3] ? used[3] : "n/a");
        }


        /* Protokollierung erst hier: alle Werte liegen vor, die
         * Bildschirmausgabe ist vollstaendig. Ein Fehlschlag wird gemeldet,
         * beendet den Lauf aber nicht mit Fehlercode - die Messung selbst war
         * erfolgreich und steht im Terminal. */
        if (write_logs) {
            char p_sum[512], p_full[512];
            int ok = csv_write_logs(rows, lats, sum, &cache, &topo, threads,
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
    }

    mem_free(buf_a, max_size); mem_free(buf_b, max_size);
#ifdef _WIN32
    win_pause_exit();
#endif
    return 0;
}

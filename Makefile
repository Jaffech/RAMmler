# ─── Verhaltensrelevante Compilerflags ────────────────────────────────
#
# ISA-Level bewusst fest und fuer BEIDE Ziele identisch: die
# Sequential-Kernel werden vom Compiler vektorisiert, der Level
# bestimmt damit direkt die Zugriffsbreite (SSE2 128 Bit, AVX2 256 Bit,
# AVX-512 512 Bit) und die gemessenen Cache-Bandbreiten. Bis v5.3 baute
# Linux mit -march=native und Windows mangels -march mit der Baseline -
# ein Faktor 4 allein durch Flags, der jeden Plattformvergleich wertlos
# machte.
#
# x86-64-v3 (AVX2/FMA/BMI) laeuft ab Haswell und Excavator, also auf
# praktisch jeder Desktop-CPU im Umlauf. Bewusst nicht v4/AVX-512:
# Intels 12. bis 14. Generation hat es deaktiviert, ein Vergleich
# zwischen Zen5 und Raptor Lake wuerde damit Befehlsbreite statt
# Speicher messen.
#
# -fno-tree-loop-distribute-patterns hat seit 0.7.0 denselben Rang wie
# der ISA-Level: -O3 darf Store- und Kopierschleifen zu memset()/memcpy()
# zurueckfalten, womit wieder die libc statt des Speichers gemessen wuerde
# (der Fehler, den v6.0 behoben hat). Bis v6.1 stand der Schutz als
# __attribute__((optimize(...))) an den beiden Kernelfunktionen - GCC
# inlinet Funktionen mit abweichenden Optimierungsoptionen aber
# grundsaetzlich nicht, was bei kleinen Chunks einen echten Call pro Pass
# kostete (gemessen bei 512 B: 83 gegen 167 GB/s) und sich zwischen
# GCC-Versionen unterschiedlich verhielt. Als Kommandozeilenflag gilt der
# Schutz einheitlich fuer die gesamte Uebersetzungseinheit, und beide
# Kernel bleiben inline-faehig.
#
# WICHTIG: beide Flags gehoeren in JEDES Build-Ziel. Fehlt eines in
# "native" oder "windows", misst dieses Ziel etwas anderes als die
# anderen, ohne dass man es der Ausgabe ansieht.
#
# "make native" baut mit -march=native fuer alle, die auf der eigenen
# Maschine das Maximum sehen wollen - die Werte sind dann aber nur mit
# ebenso gebauten Binaries vergleichbar. Der ISA-Level steht deshalb im
# System-Block der Ausgabe.
ISA     := -march=x86-64-v3
KERNEL  := -fno-tree-loop-distribute-patterns

CC      := gcc
TARGET  := RAMmler
SRC     := RAMmler.c
CFLAGS  := -O3 $(ISA) $(KERNEL) -Wall -Wextra
LDLIBS  := -lm -lpthread

# Version aus der Kopfzeile von RAMmler.c gelesen ("RAMmler 0.7.5 - ...",
# mit Suffix fuer Vorab-Builds wie "0.10.0-pre") -
# das Windows-Ziel erzeugt direkt RAMmler_v<version>.exe statt einer
# generischen RAMmler.exe, die anschliessend manuell umbenannt werden
# muesste. Verhindert, dass ein alter, unversionierter Build versehentlich
# im Repo landet oder verwechselt wird.
VERSION     := $(shell grep -m1 -oE '[0-9]+\.[0-9]+\.[0-9]+(-[a-z0-9]+)?' RAMmler.c)
WIN_CC      := x86_64-w64-mingw32-gcc
WIN_WINDRES := x86_64-w64-mingw32-windres
WIN_STRIP   := x86_64-w64-mingw32-strip
WIN_TARGET  := RAMmler_v$(VERSION).exe
# Ungestrippte Zwischenstufe: "make verify" sucht die Kernel per
# Funktionsname im Disassembly, die ausgelieferte .exe hat keine Symbole
# mehr (wie das statische Linux-Binary). Nicht ins Repo.
WIN_FULL    := RAMmler_v$(VERSION)_unstripped.exe
WIN_CFLAGS  := -O3 $(ISA) $(KERNEL) -Wall -Wextra -static
# advapi32 fuer OpenProcessToken/AdjustTokenPrivileges (Large Pages)
WIN_LDLIBS  := -lm -lpthread -ladvapi32
ASSETS_DIR   := assets
WIN_RC       := $(ASSETS_DIR)/RAMmler.rc
WIN_ICO      := $(ASSETS_DIR)/RAMmler.ico
WIN_MANIFEST := $(ASSETS_DIR)/RAMmler.manifest
WIN_LICENSE  := misc/COPYING.MinGW-w64-runtime.txt misc/COPYING.winpthreads.txt
WIN_RES      := RAMmler_res.o
# Fuer die Versionsangaben in den Dateieigenschaften (VERSIONINFO in
# RAMmler.rc). Windows verlangt dort zusaetzlich vier Zahlen: aus
# "0.10.7" wird 0,10,7,0, ein Suffix wie "-pre" faellt dabei weg.
comma        := ,
WIN_VER_NUM  := $(subst .,$(comma),$(firstword $(subst -, ,$(VERSION)))),0
WIN_RCDEFS   := -DRAMMLER_VER=$(VERSION) -DRAMMLER_VER_NUM=$(WIN_VER_NUM) \
                -DRAMMLER_EXE=$(WIN_TARGET)

# Linux-Verteilbinary: voll statisch, keine Laufzeitabhaengigkeit, ein
# einziges File - das Gegenstueck zur im Repo liegenden .exe. Name traegt
# die Version (RAMmler_v<version>_linux), damit ein heruntergeladenes
# Release eindeutig bleibt und nicht mit dem unversionierten
# Entwicklungsbuild "RAMmler" ($(TARGET)) kollidiert. "_linux" am Ende,
# weil ein Name auf ".1" bis ".9" (z. B. 0.10.1) per shared-mime-info
# als Handbuchseite gilt - Dolphin & Co. oeffneten das Binary sonst im
# Manpage-Betrachter. Beide verhaltensrelevanten Flags (ISA + KERNEL)
# gelten auch hier.
LINUX_TARGET := RAMmler_v$(VERSION)_linux

# Statische Bibliotheken fuer "make static". Liegt der Ordner vor, wird
# ausschliesslich gegen ihn gelinkt (libc, libm, libgcc, Startobjekte),
# sonst gegen die des Systems.
#
# Hintergrund: ein statisches Binary enthaelt die libc des Baurechners.
# Ist die fuer einen hoeheren ISA-Level uebersetzt als RAMmler selbst -
# CachyOS mit den v4/znver4-Repos: AVX-512 -, steht dieser Code auch im
# Startpfad (dl-Initialisierung, malloc), der nicht per IFUNC nach der
# CPU ausgewaehlt wird. Das Binary stirbt dann auf jeder CPU ohne
# AVX-512 mit "illegal instruction", bevor es eine Zeile ausgibt
# (betraf alle hier gebauten Binaries bis einschliesslich 0.8.6).
# "bash misc/static_libs.sh" holt die x86-64-v3-Fassung derselben
# glibc/gcc-Version in diesen Ordner; auf Distributionen mit generischen
# Paketen ist er nicht noetig.
#
# Unabhaengig davon prueft "make static" das fertige Binary: AVX-512
# darf nur in Funktionen vorkommen, die ihrem Namen nach eine zur
# Laufzeit gewaehlte Variante sind (__memcpy_evex..., ..._avx512...).
STATIC_LIBDIR ?= toolchain/x86-64-v3
STATIC_LIBS   := $(if $(wildcard $(STATIC_LIBDIR)/libc.a),-B$(STATIC_LIBDIR)/ -L$(STATIC_LIBDIR))

# User-lokale Desktop-Integration (kein sudo). PREFIX ueberschreibbar.
PREFIX  ?= $(HOME)/.local
BINDIR  := $(PREFIX)/bin
APPDIR  := $(PREFIX)/share/applications
ICONDIR := $(PREFIX)/share/icons/hicolor/512x512/apps
DESKTOP := $(ASSETS_DIR)/RAMmler.desktop
LOGO    := $(ASSETS_DIR)/RAMmler_logo.png

# Prueft die vier Registerkernel der Random-Messung (seit 0.9.0): ihre
# Cursor muessen in Registern liegen. Faellt einer auf den Stack, kostet
# jeder Zugriff einen Store plus Store-Forward, und gemessen wird der
# Kernel statt des Caches - der Zustand bis 0.8.6. Ob das gelingt,
# entscheidet der Compiler (Registerzuteilung), deshalb wird es am
# erzeugten Code geprueft und nicht am Quelltext.
#
# Heisse Schleife = der groesste Rueckwaertssprung, dessen Rumpf weder
# einen Aufruf noch einen weiteren Sprung enthaelt (die innerste
# Schleife; die aeussere liest die Uhr und darf sichern). Darin darf
# kein Zugriff ueber %rsp stehen.
define RND_STACK_AWK
function check(   i, j, k, m, ok, best, bs, be, cnt) {
  if (fn == "") return
  best = 0
  for (i = 1; i <= n; i++) {
    if (txt[i] !~ /^j[a-z]+ +[0-9a-f]+/) continue
    split(txt[i], m, / +/)
    if (!(m[2] in idx)) continue
    j = idx[m[2]]
    if (j >= i) continue
    ok = 1
    for (k = j; k <= i; k++) {
      if (txt[k] ~ /^(call|ret)/) { ok = 0; break }
      if (k < i && txt[k] ~ /^j[a-z]+ /) { ok = 0; break }
    }
    if (ok && i - j + 1 > best) { best = i - j + 1; bs = j; be = i }
  }
  found++
  if (!best) { print "  FEHLT - keine Schleife in " fn; bad = 1; return }
  cnt = 0
  for (k = bs; k <= be; k++) if (txt[k] ~ /\(%rsp/) cnt++
  if (cnt) { print "  TREFFER in " fn " - " cnt " Stack-Zugriffe"; bad = 1 }
  else print "  OK - " fn " (" best " Befehle)"
}
/^[0-9a-f]+ <.*>:$$/ {
  check(); fn = ""
  if ($$2 ~ /^<rnd_(read_reg14|write_reg13|copy_reg12_priv|copy_reg12_shared)>:$$/) {
    fn = $$2; sub(/^</, "", fn); sub(/>:$$/, "", fn); n = 0; delete idx
  }
  next
}
fn != "" && /^ +[0-9a-f]+:\t/ {
  a = $$1; sub(/:$$/, "", a)
  t = $$0; sub(/^ +[0-9a-f]+:\t/, "", t)
  n++; txt[n] = t; idx[a] = n
}
END {
  check()
  if (found != 4) { print "  FEHLT - " found " von 4 Kerneln gefunden"; bad = 1 }
  exit bad
}
endef
export RND_STACK_AWK

# Prueft die AVX-512-Varianten der Sequential-Kernel (seit 0.9.2, zur
# Laufzeit gewaehlt): die drei Funktionen mit der heissen Schleife
# muessen 512-Bit-Register benutzen - ohne prefer-vector-width=512 im
# target-Attribut bliebe der Compiler bei 256 Bit, und die Variante
# maesse dasselbe wie AVX2. Ausserdem kein AUSGERICHTETER zmm-Zugriff
# auf den Stack, solange die Funktion %rsp nicht selbst auf 64 Byte
# ausrichtet: ein solcher Spill stuerzt ab, sobald der Stack nur auf
# 16 Byte steht. Unter Linux richtet GCC den Stack aus, MinGW weicht auf
# vmovdqu aus - beides ist in Ordnung.
define SEQ512_AWK
/^[0-9a-f]+ <.*>:$$/ {
  fn = ""; realigned = 0
  if ($$2 ~ /^<seq_(read_pass|write_bench|copy_bench)_avx512>:$$/) {
    fn = $$2; sub(/^</, "", fn); sub(/>:$$/, "", fn); seen[fn] = 0
  }
  next
}
fn != "" && /and +\$$0xf+c0,%rsp/ { realigned = 1 }
fn != "" && /zmm/ {
  seen[fn]++
  if (/(vmovdqa|vmovap)[^ ]* .*\(%r[sb]p/ && !realigned) {
    print "  TREFFER in " fn " - ausgerichteter zmm-Zugriff, Stack nicht ausgerichtet"; bad = 1
  }
}
END {
  for (f in seen) {
    found++
    if (seen[f]) print "  OK - " f " (" seen[f] " zmm-Befehle)"
    else { print "  FEHLT - " f " ohne zmm"; bad = 1 }
  }
  if (found != 3) { print "  FEHLT - " found " von 3 Varianten gefunden"; bad = 1 }
  exit bad
}
endef
export SEQ512_AWK

.PHONY: all clean debug native static windows verify install uninstall

all: $(TARGET)

$(TARGET): $(SRC)
	$(CC) $(CFLAGS) -o $(TARGET) $(SRC) $(LDLIBS)

debug: CFLAGS := -O0 -g $(KERNEL) -Wall -Wextra
debug: $(TARGET)

native: CFLAGS := -O3 -march=native $(KERNEL) -Wall -Wextra
native: $(TARGET)

static: $(SRC)
	@if [ -n "$(STATIC_LIBS)" ] && [ -f $(STATIC_LIBDIR)/VERSIONS ]; then \
	  { getconf GNU_LIBC_VERSION; echo "gcc $$($(CC) -dumpfullversion)"; } \
	    | cmp -s - $(STATIC_LIBDIR)/VERSIONS \
	  || { echo "FEHLER: $(STATIC_LIBDIR) passt nicht mehr zur installierten glibc/gcc"; \
	       echo "        (dort: $$(tr '\n' ' ' < $(STATIC_LIBDIR)/VERSIONS))"; \
	       echo "        neu holen mit: bash misc/static_libs.sh"; exit 1; }; \
	fi
	$(CC) -O3 $(ISA) $(KERNEL) -Wall -Wextra -static $(STATIC_LIBS) -Wl,--trace \
	  -o $(LINUX_TARGET) $(SRC) $(LDLIBS) > $(LINUX_TARGET).trace
	@echo "--- Herkunft der gelinkten Bibliotheken ---"
	@if [ -n "$(STATIC_LIBS)" ]; then \
	  if grep -q '^/usr/' $(LINUX_TARGET).trace; then \
	    echo "  FEHLER - aus dem System gelinkt:"; \
	    grep '^/usr/' $(LINUX_TARGET).trace | sort -u | sed 's/^/    /'; \
	    rm -f $(LINUX_TARGET) $(LINUX_TARGET).trace; exit 1; \
	  else echo "  OK - alles aus $(STATIC_LIBDIR)"; fi; \
	else echo "  System ($(STATIC_LIBDIR) nicht vorhanden)"; fi
	@rm -f $(LINUX_TARGET).trace
	@echo "--- AVX-512 ausserhalb zur Laufzeit gewaehlter Varianten ---"
	@objdump -d $(LINUX_TARGET) | awk '/^[0-9a-f]+ <.*>:$$/{fn=$$2} \
	  /%zmm|%k[0-7]|%[xy]mm(1[6-9]|2[0-9]|3[01])/ && fn !~ /evex|avx512/ && !(fn in seen) \
	    {seen[fn]=1; if (n++ < 10) print "  TREFFER in "fn} \
	  END{ if (!n) print "  OK - keine"; else { print "  "n" Funktionen betroffen - Binary laeuft nur auf CPUs mit AVX-512"; exit 1 } }' \
	  || { rm -f $(LINUX_TARGET); exit 1; }
	strip $(LINUX_TARGET)

# Prueft, ob der Schutz gegen die memset/memcpy-Rueckfaltung tatsaechlich
# greift. Gesucht wird gezielt in den Kernel-Aufrufern - die beiden
# memset() in main() sind die Puffer-Initialisierung und voellig in
# Ordnung, ein pauschales grep wuerde sie faelschlich melden.
verify: $(TARGET)
	@echo "--- Rueckfaltung zu memset/memcpy in den Kerneln ---"
	@objdump -d $(TARGET) | awk '/^0{8}.*<.*>:$$/{fn=$$2} \
	  /call.*<mem(set|cpy)(@plt)?>/ && fn ~ /bench|pass|rnd_/ && fn !~ /bench_score/ \
	    {print "  TREFFER in "fn; found=1} \
	  END{ if (!found) print "  OK - keine Rueckfaltung"; else exit 1 }'
	@echo "--- Non-Temporal-Stores der DRAM-NT-Zeile ---"
	@objdump -d $(TARGET) | grep -q vmovntdq \
	  && echo "  OK - vmovntdq vorhanden" \
	  || { echo "  FEHLT - NT-Kernel nicht vektorisiert"; exit 1; }
	@echo "--- Random-Registerkernel: heisse Schleife ohne Stack-Verkehr ---"
	@objdump -d --no-show-raw-insn $(TARGET) | awk "$$RND_STACK_AWK"
	@echo "--- AVX-512-Varianten der Sequential-Kernel ---"
	@objdump -d --no-show-raw-insn $(TARGET) | awk "$$SEQ512_AWK"
	@if [ -f $(WIN_FULL) ] && command -v x86_64-w64-mingw32-objdump >/dev/null; then \
	  echo "--- dasselbe in $(WIN_FULL) (vor dem Strip) ---"; \
	  x86_64-w64-mingw32-objdump -d --no-show-raw-insn $(WIN_FULL) | awk "$$RND_STACK_AWK" \
	  && x86_64-w64-mingw32-objdump -d --no-show-raw-insn $(WIN_FULL) | awk "$$SEQ512_AWK"; \
	fi

$(WIN_RES): $(WIN_RC) $(WIN_ICO) $(WIN_MANIFEST) $(WIN_LICENSE) $(SRC)
	$(WIN_WINDRES) $(WIN_RCDEFS) $(WIN_RC) -O coff -o $(WIN_RES)

windows: $(SRC) $(WIN_RES)
	$(WIN_CC) $(WIN_CFLAGS) -o $(WIN_FULL) $(SRC) $(WIN_RES) $(WIN_LDLIBS)
	$(WIN_STRIP) --strip-all -o $(WIN_TARGET) $(WIN_FULL)
	rm -f $(WIN_RES)

# Installiert das statische Binary nach $(BINDIR)/RAMmler, das Logo als
# Themen-Icon und einen .desktop-Starter mit absolutem Exec-Pfad und
# Terminal=true - danach ist RAMmler im Anwendungsmenue und per
# Doppelklick startbar und oeffnet dabei ein Terminal. Rein user-lokal,
# kein root. "make uninstall" entfernt exakt diese drei Dateien wieder.
install: static
	install -Dm755 $(LINUX_TARGET) $(BINDIR)/RAMmler
	install -Dm644 $(LOGO) $(ICONDIR)/RAMmler.png
	install -dm755 $(APPDIR)
	sed -e 's|^Exec=.*|Exec=$(BINDIR)/RAMmler|' -e 's|^Icon=.*|Icon=RAMmler|' \
	    $(DESKTOP) > $(APPDIR)/RAMmler.desktop
	chmod 644 $(APPDIR)/RAMmler.desktop
	-update-desktop-database $(APPDIR) 2>/dev/null || true
	@echo "Installed to $(PREFIX). RAMmler is now in the application menu."

uninstall:
	rm -f $(BINDIR)/RAMmler $(APPDIR)/RAMmler.desktop $(ICONDIR)/RAMmler.png
	-update-desktop-database $(APPDIR) 2>/dev/null || true

clean:
	rm -f $(TARGET) $(LINUX_TARGET) $(LINUX_TARGET).trace $(WIN_TARGET) $(WIN_FULL) $(WIN_RES)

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

# Version aus der Kopfzeile von RAMmler.c gelesen ("RAMmler 0.7.5 - ...") -
# das Windows-Ziel erzeugt direkt RAMmler_<version>.exe statt einer
# generischen RAMmler.exe, die anschliessend manuell umbenannt werden
# muesste. Verhindert, dass ein alter, unversionierter Build versehentlich
# im Repo landet oder verwechselt wird.
VERSION     := $(shell grep -m1 -oE '[0-9]+\.[0-9]+\.[0-9]+' RAMmler.c)
WIN_CC      := x86_64-w64-mingw32-gcc
WIN_WINDRES := x86_64-w64-mingw32-windres
WIN_TARGET  := RAMmler_$(VERSION).exe
WIN_CFLAGS  := -O3 $(ISA) $(KERNEL) -Wall -Wextra -static
# advapi32 fuer OpenProcessToken/AdjustTokenPrivileges (Large Pages)
WIN_LDLIBS  := -lm -lpthread -ladvapi32
ASSETS_DIR   := assets
WIN_RC       := $(ASSETS_DIR)/RAMmler.rc
WIN_ICO      := $(ASSETS_DIR)/RAMmler.ico
WIN_MANIFEST := $(ASSETS_DIR)/RAMmler.manifest
WIN_RES      := RAMmler_res.o

# Linux-Verteilbinary: voll statisch, keine Laufzeitabhaengigkeit, ein
# einziges File - das Gegenstueck zur im Repo liegenden .exe. Name traegt
# Version + Architektur (RAMmler_<version>_linux-x86_64), damit ein
# heruntergeladenes Release eindeutig bleibt und nicht mit dem
# unversionierten Entwicklungsbuild "RAMmler" ($(TARGET)) kollidiert.
# Beide verhaltensrelevanten Flags (ISA + KERNEL) gelten auch hier.
LINUX_TARGET := RAMmler_$(VERSION)_linux-x86_64

# User-lokale Desktop-Integration (kein sudo). PREFIX ueberschreibbar.
PREFIX  ?= $(HOME)/.local
BINDIR  := $(PREFIX)/bin
APPDIR  := $(PREFIX)/share/applications
ICONDIR := $(PREFIX)/share/icons/hicolor/512x512/apps
DESKTOP := $(ASSETS_DIR)/RAMmler.desktop
LOGO    := $(ASSETS_DIR)/RAMmler_logo.png

.PHONY: all clean debug native static windows verify install uninstall

all: $(TARGET)

$(TARGET): $(SRC)
	$(CC) $(CFLAGS) -o $(TARGET) $(SRC) $(LDLIBS)

debug: CFLAGS := -O0 -g $(KERNEL) -Wall -Wextra
debug: $(TARGET)

native: CFLAGS := -O3 -march=native $(KERNEL) -Wall -Wextra
native: $(TARGET)

static: $(SRC)
	$(CC) -O3 $(ISA) $(KERNEL) -Wall -Wextra -static -s -o $(LINUX_TARGET) $(SRC) $(LDLIBS)

# Prueft, ob der Schutz gegen die memset/memcpy-Rueckfaltung tatsaechlich
# greift. Gesucht wird gezielt in den Kernel-Aufrufern - die beiden
# memset() in main() sind die Puffer-Initialisierung und voellig in
# Ordnung, ein pauschales grep wuerde sie faelschlich melden.
verify: $(TARGET)
	@echo "--- Rueckfaltung zu memset/memcpy in den Kerneln ---"
	@objdump -d $(TARGET) | awk '/^0{8}.*<.*>:$$/{fn=$$2} \
	  /call.*<mem(set|cpy)(@plt)?>/ && fn ~ /bench|pass/ {print "  TREFFER in "fn; found=1} \
	  END{ if (!found) print "  OK - keine Rueckfaltung"; else exit 1 }'
	@echo "--- Non-Temporal-Stores der DRAM-NT-Zeile ---"
	@objdump -d $(TARGET) | grep -q vmovntdq \
	  && echo "  OK - vmovntdq vorhanden" \
	  || { echo "  FEHLT - NT-Kernel nicht vektorisiert"; exit 1; }

$(WIN_RES): $(WIN_RC) $(WIN_ICO) $(WIN_MANIFEST)
	$(WIN_WINDRES) $(WIN_RC) -O coff -o $(WIN_RES)

windows: $(SRC) $(WIN_RES)
	$(WIN_CC) $(WIN_CFLAGS) -o $(WIN_TARGET) $(SRC) $(WIN_RES) $(WIN_LDLIBS)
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
	rm -f $(TARGET) $(LINUX_TARGET) $(WIN_TARGET) $(WIN_RES)

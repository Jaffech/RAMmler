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
# "make native" baut mit -march=native fuer alle, die auf der eigenen
# Maschine das Maximum sehen wollen - die Werte sind dann aber nur mit
# ebenso gebauten Binaries vergleichbar. Der ISA-Level steht deshalb im
# System-Block der Ausgabe.
ISA     := -march=x86-64-v3

CC      := gcc
TARGET  := RAMmler
SRC     := RAMmler.c
CFLAGS  := -O3 $(ISA) -Wall -Wextra
LDLIBS  := -lm -lpthread

WIN_CC      := x86_64-w64-mingw32-gcc
WIN_WINDRES := x86_64-w64-mingw32-windres
WIN_TARGET  := RAMmler.exe
WIN_CFLAGS  := -O3 $(ISA) -Wall -Wextra -static
WIN_LDLIBS  := -lm -lpthread -ladvapi32
ASSETS_DIR  := assets
WIN_RC      := $(ASSETS_DIR)/RAMmler.rc
WIN_ICO     := $(ASSETS_DIR)/RAMmler.ico
WIN_RES     := RAMmler_res.o

.PHONY: all clean debug native windows

all: $(TARGET)

$(TARGET): $(SRC)
	$(CC) $(CFLAGS) -o $(TARGET) $(SRC) $(LDLIBS)

debug: CFLAGS := -O0 -g -Wall -Wextra
debug: $(TARGET)

native: CFLAGS := -O3 -march=native -Wall -Wextra
native: $(TARGET)

$(WIN_RES): $(WIN_RC) $(WIN_ICO)
	$(WIN_WINDRES) $(WIN_RC) -O coff -o $(WIN_RES)

windows: $(SRC) $(WIN_RES)
	$(WIN_CC) $(WIN_CFLAGS) -o $(WIN_TARGET) $(SRC) $(WIN_RES) $(WIN_LDLIBS)
	rm -f $(WIN_RES)

clean:
	rm -f $(TARGET) $(WIN_TARGET) $(WIN_RES)

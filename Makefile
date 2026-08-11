CC      := gcc
TARGET  := RAMmler
SRC     := RAMmler.c
CFLAGS  := -O3 -march=native -Wall -Wextra
LDLIBS  := -lm -lpthread

WIN_CC      := x86_64-w64-mingw32-gcc
WIN_WINDRES := x86_64-w64-mingw32-windres
WIN_TARGET  := RAMmler.exe
WIN_CFLAGS  := -O3 -Wall -Wextra -static
WIN_LDLIBS  := -lm -lpthread -ladvapi32
ASSETS_DIR  := assets
WIN_RC      := $(ASSETS_DIR)/RAMmler.rc
WIN_ICO     := $(ASSETS_DIR)/RAMmler.ico
WIN_RES     := RAMmler_res.o

.PHONY: all clean debug windows

all: $(TARGET)

$(TARGET): $(SRC)
	$(CC) $(CFLAGS) -o $(TARGET) $(SRC) $(LDLIBS)

debug: CFLAGS := -O0 -g -Wall -Wextra
debug: $(TARGET)

$(WIN_RES): $(WIN_RC) $(WIN_ICO)
	$(WIN_WINDRES) $(WIN_RC) -O coff -o $(WIN_RES)

windows: $(SRC) $(WIN_RES)
	$(WIN_CC) $(WIN_CFLAGS) -o $(WIN_TARGET) $(SRC) $(WIN_RES) $(WIN_LDLIBS)
	rm -f $(WIN_RES)

clean:
	rm -f $(TARGET) $(WIN_TARGET) $(WIN_RES)

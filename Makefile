CC      := gcc
TARGET  := membench
SRC     := membench.c
CFLAGS  := -O3 -march=native -Wall -Wextra
LDLIBS  := -lm -lpthread

WIN_CC      := x86_64-w64-mingw32-gcc
WIN_TARGET  := membench.exe
WIN_CFLAGS  := -O3 -Wall -Wextra -static
WIN_LDLIBS  := -lm -lpthread -ladvapi32

.PHONY: all clean debug windows

all: $(TARGET)

$(TARGET): $(SRC)
	$(CC) $(CFLAGS) -o $(TARGET) $(SRC) $(LDLIBS)

debug: CFLAGS := -O0 -g -Wall -Wextra
debug: $(TARGET)

windows: $(SRC)
	$(WIN_CC) $(WIN_CFLAGS) -o $(WIN_TARGET) $(SRC) $(WIN_LDLIBS)

clean:
	rm -f $(TARGET) $(WIN_TARGET)


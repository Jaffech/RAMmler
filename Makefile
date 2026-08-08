CC      := gcc
TARGET  := membench
SRC     := membench.c
CFLAGS  := -O3 -march=native -Wall -Wextra
LDLIBS  := -lm

.PHONY: all clean debug

all: $(TARGET)

$(TARGET): $(SRC)
	$(CC) $(CFLAGS) -o $(TARGET) $(SRC) $(LDLIBS)

debug: CFLAGS := -O0 -g -Wall -Wextra
debug: $(TARGET)

clean:
	rm -f $(TARGET)

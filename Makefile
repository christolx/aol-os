CC      := gcc
CFLAGS  := -Wall -Wextra -Werror -std=c11 -D_POSIX_C_SOURCE=200809L -O2
LDFLAGS :=

TARGET  := timeshare
SRCS    := src/main.c src/scheduler.c src/worker.c
OBJS    := $(SRCS:src/%.c=build/%.o)

.PHONY: all debug run demo test clean

all: $(TARGET)

debug: CFLAGS := -Wall -Wextra -Werror -std=c11 -D_POSIX_C_SOURCE=200809L -g -O0 -fsanitize=address,undefined
debug: LDFLAGS := -fsanitize=address,undefined
debug: clean $(TARGET)

$(TARGET): $(OBJS)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

build/%.o: src/%.c src/timeshare.h | build
	$(CC) $(CFLAGS) -c -o $@ $<

build:
	mkdir -p build

run: $(TARGET)
	./$(TARGET) -q 250 -w default -v

demo: $(TARGET)
	./$(TARGET) -q 200 -w short -v

test: $(TARGET)
	@echo "=== Test 1: Short workload (q=150ms) ==="
	./$(TARGET) -q 150 -w short
	@echo ""
	@echo "=== Test 2: Equal bursts (q=200ms) ==="
	./$(TARGET) -q 200 -w equal
	@echo ""
	@echo "=== Test 3: Default mixed bursts (q=250ms, verbose) ==="
	./$(TARGET) -q 250 -w default -v

clean:
	rm -rf build $(TARGET)

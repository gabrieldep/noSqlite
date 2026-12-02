CC       ?= gcc
CFLAGS   ?= -std=c11 -Wall -Wextra -Wpedantic
CPPFLAGS += -I src -I apps/cli -MMD -MP
LDFLAGS  ?=

BIN   := nosqlite
BUILD := build

# Engine sources (everything under src/) are built into a static library.
CORE_SRCS := $(shell find src -name '*.c')
CORE_OBJS := $(CORE_SRCS:%.c=$(BUILD)/%.o)
LIB       := $(BUILD)/libnosqlite.a

# The CLI is split so its command logic can be tested without main().
CLI_OBJ  := $(BUILD)/apps/cli/cli.o
MAIN_OBJ := $(BUILD)/apps/cli/main.o

# Every tests/**/*_test.c becomes build/tests/**/<name>_test (Criterion).
TEST_SRCS := $(shell find tests -name '*_test.c')
TEST_BINS := $(TEST_SRCS:%.c=$(BUILD)/%)

PKG_CONFIG_PATH ?= /usr/local/lib/pkgconfig
export PKG_CONFIG_PATH
CRITERION_CFLAGS := $(shell pkg-config --cflags criterion 2>/dev/null)
CRITERION_LIBS   := $(shell pkg-config --libs criterion 2>/dev/null)

.PHONY: all clean run test test-debug help

all: $(BUILD)/$(BIN)

help:
	@echo "make            build ./build/$(BIN)"
	@echo "make run        build and start the shell"
	@echo "make test       build and run all Criterion tests (needs libcriterion)"
	@echo "make test-debug same as test, with -g -O0"
	@echo "make clean      remove ./build"

run: all
	./$(BUILD)/$(BIN)

# Tests share scratch files in the working directory, so run them serially.
test: $(TEST_BINS)
	@set -e; for t in $(TEST_BINS); do echo "== $$t"; ./$$t --jobs 1 --verbose; done

test-debug: CFLAGS += -g -O0
test-debug: test

$(BUILD)/$(BIN): $(MAIN_OBJ) $(CLI_OBJ) $(LIB)
	$(CC) $(LDFLAGS) -o $@ $^

$(LIB): $(CORE_OBJS)
	@mkdir -p $(dir $@)
	ar rcs $@ $^

$(BUILD)/tests/%: tests/%.c $(CLI_OBJ) $(LIB)
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(CRITERION_CFLAGS) -o $@ $< $(CLI_OBJ) $(LIB) $(CRITERION_LIBS) $(LDFLAGS)

$(BUILD)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) -c -o $@ $<

clean:
	rm -rf $(BUILD)

-include $(CORE_OBJS:.o=.d) $(CLI_OBJ:.o=.d) $(MAIN_OBJ:.o=.d)

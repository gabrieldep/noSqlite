CC       ?= gcc
CFLAGS   ?= -std=c11 -Wall -Wextra -Wpedantic -O2
CPPFLAGS += -I src -I apps/cli -MMD -MP
LDFLAGS  ?=
LDLIBS   ?=

BUILD ?= build

# Windows builds are cross-compiled with mingw-w64 (see `make windows`).
ifneq (,$(findstring mingw,$(CC)))
  EXE      := .exe
  LDLIBS   += -lws2_32
  # C99 printf (%zu, %lld) instead of the old msvcrt one.
  CPPFLAGS += -D__USE_MINGW_ANSI_STDIO=1
else
  EXE    :=
  LDLIBS += -pthread
endif
LDLIBS += -lm

BIN        := $(BUILD)/nosqlite$(EXE)
SERVER_BIN := $(BUILD)/nosqlited$(EXE)

# Engine sources (everything under src/) are built into a static library.
CORE_SRCS := $(shell find src -name '*.c')
CORE_OBJS := $(CORE_SRCS:%.c=$(BUILD)/%.o)
LIB       := $(BUILD)/libnosqlite.a

# The CLI is split so its command logic can be tested without main().
CLI_OBJ  := $(BUILD)/apps/cli/cli.o
MAIN_OBJ := $(BUILD)/apps/cli/main.o

SERVER_SRCS := $(wildcard apps/server/*.c)
SERVER_OBJS := $(SERVER_SRCS:%.c=$(BUILD)/%.o)

# Every tests/**/*_test.c becomes build/tests/**/<name>_test (Criterion).
TEST_SRCS := $(shell find tests -name '*_test.c')
TEST_BINS := $(TEST_SRCS:%.c=$(BUILD)/%)

PKG_CONFIG_PATH ?= /usr/local/lib/pkgconfig
export PKG_CONFIG_PATH
CRITERION_CFLAGS := $(shell pkg-config --cflags criterion 2>/dev/null)
CRITERION_LIBS   := $(shell pkg-config --libs criterion 2>/dev/null)

MINGW_CC ?= x86_64-w64-mingw32-gcc
MINGW_AR ?= $(patsubst %gcc,%ar,$(MINGW_CC))

.PHONY: all clean run test test-debug help windows

all: $(BIN) $(if $(SERVER_SRCS),$(SERVER_BIN))

help:
	@echo "make            build ./build/nosqlite (CLI) and ./build/nosqlited (server)"
	@echo "make run        build and start the shell"
	@echo "make test       build and run all Criterion tests (needs libcriterion)"
	@echo "make test-debug same as test, with -g -O0"
	@echo "make windows    cross-compile build/windows/*.exe with mingw-w64 (MINGW_CC=...)"
	@echo "make clean      remove ./build"

run: $(BIN)
	./$(BIN)

# Tests share scratch files in the working directory, so run them serially.
test: $(TEST_BINS)
	@set -e; for t in $(TEST_BINS); do echo "== $$t"; ./$$t --jobs 1; done

test-debug: CFLAGS += -g -O0
test-debug: test

windows:
	@command -v $(MINGW_CC) >/dev/null 2>&1 || { \
	  echo "error: $(MINGW_CC) not found. Install it with: sudo apt install mingw-w64"; exit 1; }
	$(MAKE) CC=$(MINGW_CC) AR=$(MINGW_AR) BUILD=$(BUILD)/windows all

$(BIN): $(MAIN_OBJ) $(CLI_OBJ) $(LIB)
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

$(SERVER_BIN): $(SERVER_OBJS) $(LIB)
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

$(LIB): $(CORE_OBJS)
	@mkdir -p $(dir $@)
	rm -f $@
	$(AR) rcs $@ $^

$(BUILD)/tests/%: tests/%.c $(CLI_OBJ) $(LIB)
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(CRITERION_CFLAGS) -o $@ $< $(CLI_OBJ) $(LIB) $(CRITERION_LIBS) $(LDFLAGS) $(LDLIBS)

$(BUILD)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) -c -o $@ $<

clean:
	rm -rf $(BUILD)

-include $(CORE_OBJS:.o=.d) $(CLI_OBJ:.o=.d) $(MAIN_OBJ:.o=.d) $(SERVER_OBJS:.o=.d)

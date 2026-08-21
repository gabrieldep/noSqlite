CC      ?= gcc
CFLAGS  ?= -std=c11 -Wall -Wextra -Wpedantic -I src
LDFLAGS ?=

BIN     := nosqlite
BUILD   := build

SRCS := \
	apps/cli/main.c \
	src/core/storage/page_manager.c \
	src/core/memory/page_table/page_table.c \
	src/core/memory/lru_node/lru_node.c \
	src/core/memory/buffer_pool/buffer_pool.c

OBJS := $(SRCS:%.c=$(BUILD)/%.o)

# Page Table Test Sources
PAGE_TABLE_TEST_SRCS := \
	tests/memory/page_table/page_table_test.c \
	src/core/memory/page_table/page_table.c

# LRU Node Test Sources
LRU_NODE_TEST_SRCS := \
	tests/memory/lru_node/lru_node_test.c \
	src/core/memory/lru_node/lru_node.c

# Page Manager Test Sources
PAGE_MANAGER_TEST_SRCS := \
	tests/core/storage/page_manager_test.c \
	src/core/storage/page_manager.c

# Buffer Pool Test Sources
BUFFER_POOL_TEST_SRCS := \
	tests/memory/buffer_pool/buffer_pool_test.c \
	src/core/memory/buffer_pool/buffer_pool.c \
	src/core/memory/lru_node/lru_node.c \
	src/core/memory/page_table/page_table.c \
	src/core/storage/page_manager.c

TEST_BINS := \
	$(BUILD)/page_table_test \
	$(BUILD)/lru_node_test \
	$(BUILD)/page_manager_test \
	$(BUILD)/buffer_pool_test

PKG_CONFIG_PATH ?= /usr/local/lib/pkgconfig
export PKG_CONFIG_PATH

CRITERION_CFLAGS := $(shell pkg-config --cflags criterion 2>/dev/null)
CRITERION_LIBS   := $(shell pkg-config --libs criterion 2>/dev/null)

.PHONY: all clean run test test-debug test-buffer-pool

all: $(BUILD)/$(BIN)

run: all
	./$(BUILD)/$(BIN)

test: $(TEST_BINS)
	./$(BUILD)/page_table_test --verbose
	./$(BUILD)/lru_node_test --verbose
	./$(BUILD)/page_manager_test --verbose
	./$(BUILD)/buffer_pool_test --verbose

test-debug: CFLAGS += -g -O0
test-debug: test

$(BUILD)/$(BIN): $(OBJS) | $(BUILD)
	$(CC) $(LDFLAGS) -o $@ $^

$(BUILD)/page_table_test: $(PAGE_TABLE_TEST_SRCS) | $(BUILD)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(CRITERION_CFLAGS) -o $@ $^ $(CRITERION_LIBS)

$(BUILD)/lru_node_test: $(LRU_NODE_TEST_SRCS) | $(BUILD)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(CRITERION_CFLAGS) -o $@ $^ $(CRITERION_LIBS)

$(BUILD)/page_manager_test: $(PAGE_MANAGER_TEST_SRCS) | $(BUILD)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(CRITERION_CFLAGS) -o $@ $^ $(CRITERION_LIBS)

$(BUILD)/buffer_pool_test: $(BUFFER_POOL_TEST_SRCS) | $(BUILD)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(CRITERION_CFLAGS) -o $@ $^ $(CRITERION_LIBS)

$(BUILD)/%.o: %.c | $(BUILD)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c -o $@ $<

$(BUILD):
	mkdir -p $(BUILD)

clean:
	rm -rf $(BUILD)
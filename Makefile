# LAUNCHER build system (LAUNCHER_PLAN.md §4.2)
#
# Targets: make, make debug, make release, make test, make bench, make clean
# Compiler: override with e.g. `make CC=clang` (GCC and Clang both work).
# Modes build into separate directories so switching never needs a clean:
#   release (default) -> build/release/, debug -> build/debug/

CC ?= cc
MODE ?= release

ifeq ($(MODE),debug)
OPTFLAGS := -O0 -g
else ifeq ($(MODE),release)
OPTFLAGS := -O2 -DNDEBUG
else
$(error MODE must be debug or release, got '$(MODE)')
endif

BUILD_DIR := build/$(MODE)

CPPDIR := include
CPPFLAGS += -I$(CPPDIR) -Ivendor -D_POSIX_C_SOURCE=200809L

# Strict warnings, treated as errors (plan §4.1). Keep this list to flags
# understood by both GCC and Clang.
WARNFLAGS := -Wall -Wextra -Wpedantic -Werror -Wshadow -Wconversion
CFLAGS := -std=c17 $(WARNFLAGS) -pthread $(OPTFLAGS)
LDLIBS := -lm -lsqlite3

SOURCES := $(shell find src -name '*.c' | sort)
OBJECTS := $(patsubst src/%.c,$(BUILD_DIR)/%.o,$(SOURCES))
DEPS := $(OBJECTS:.o=.d)

# Foundational utilities in src/common/ are linked into every test binary
# (each test's own main() is the entry point; src/daemon/main.c is not).
COMMON_SOURCES := $(shell find src/common -name '*.c' | sort)
COMMON_OBJECTS := $(patsubst src/%.c,$(BUILD_DIR)/%.o,$(COMMON_SOURCES))

# fzy matcher: our src/search/matcher_fzy.c wrapper plus the vendored
# upstream scoring code. Vendor objects use isolated flags (upstream
# code is not -Wconversion clean); see THIRD_PARTY_NOTICES.md.
VENDOR_SOURCES := vendor/fzy/src/match.c
VENDOR_OBJECTS := $(patsubst vendor/%.c,$(BUILD_DIR)/vendor/%.o,$(VENDOR_SOURCES))
VENDOR_DEPS := $(VENDOR_OBJECTS:.o=.d)
VENDOR_CFLAGS := -std=c17 -Wall -Wextra -Werror $(OPTFLAGS)
MATCHER_OBJECTS := $(BUILD_DIR)/search/matcher_fzy.o $(VENDOR_OBJECTS)
ENGINE_OBJECTS := $(BUILD_DIR)/search/engine.o $(BUILD_DIR)/search/ranking.o
INDEXER_OBJECTS := $(BUILD_DIR)/indexer/scanner.o $(BUILD_DIR)/indexer/ignore.o \
	$(BUILD_DIR)/indexer/database.o $(BUILD_DIR)/indexer/watcher.o \
	$(BUILD_DIR)/indexer/index_system.o
APPLICATIONS_OBJECTS := $(BUILD_DIR)/applications/desktop_entry.o \
	$(BUILD_DIR)/applications/discovery.o \
	$(BUILD_DIR)/applications/application_index.o \
	$(BUILD_DIR)/applications/launch.o
CALCULATOR_OBJECTS := $(BUILD_DIR)/calculator/lexer.o \
	$(BUILD_DIR)/calculator/parser.o $(BUILD_DIR)/calculator/format.o
WEB_OBJECTS := $(BUILD_DIR)/web/google_url.o

BIN := $(BUILD_DIR)/launcherd

TEST_PROGRAMS := test_config test_memory test_array test_strbuf \
	test_string_util test_logging test_time test_matcher test_search \
	test_ranking test_indexer test_database test_watcher test_index_system \
	test_applications test_calculator test_web
TEST_BINS := $(addprefix $(BUILD_DIR)/,$(TEST_PROGRAMS))
TEST_DEPS := $(addprefix $(BUILD_DIR)/,$(addsuffix .d,$(TEST_PROGRAMS)))

.PHONY: all debug release test bench clean
.DELETE_ON_ERROR:

all: $(BIN)

$(BIN): $(OBJECTS) $(VENDOR_OBJECTS) | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(OBJECTS) $(VENDOR_OBJECTS) -o $@ $(LDLIBS)

$(BUILD_DIR)/%.o: src/%.c | $(BUILD_DIR)
	mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) -MMD -MP -MF $(@:%.o=%.d) -c $< -o $@

$(BUILD_DIR)/vendor/%.o: vendor/%.c | $(BUILD_DIR)
	mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(VENDOR_CFLAGS) -MMD -MP -MF $(@:%.o=%.d) -c $< -o $@

$(TEST_BINS): $(BUILD_DIR)/%: tests/%.c $(COMMON_OBJECTS) $(MATCHER_OBJECTS) $(ENGINE_OBJECTS) $(INDEXER_OBJECTS) $(APPLICATIONS_OBJECTS) $(CALCULATOR_OBJECTS) $(WEB_OBJECTS) | $(BUILD_DIR)
	mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) tests/$*.c $(COMMON_OBJECTS) $(MATCHER_OBJECTS) $(ENGINE_OBJECTS) $(INDEXER_OBJECTS) $(APPLICATIONS_OBJECTS) $(CALCULATOR_OBJECTS) $(WEB_OBJECTS) -MMD -MP -MF $(BUILD_DIR)/$*.d -o $@ $(LDLIBS)

BENCH_BIN := $(BUILD_DIR)/bench_search
BENCH_INDEX_BIN := $(BUILD_DIR)/bench_index

$(BENCH_BIN): bench/bench_search.c $(COMMON_OBJECTS) $(MATCHER_OBJECTS) $(ENGINE_OBJECTS) $(INDEXER_OBJECTS) | $(BUILD_DIR)
	mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) bench/bench_search.c $(COMMON_OBJECTS) $(MATCHER_OBJECTS) $(ENGINE_OBJECTS) $(INDEXER_OBJECTS) -MMD -MP -MF $(BUILD_DIR)/bench_search.d -o $@ $(LDLIBS)

$(BENCH_INDEX_BIN): bench/bench_index.c $(COMMON_OBJECTS) $(INDEXER_OBJECTS) | $(BUILD_DIR)
	mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) bench/bench_index.c $(COMMON_OBJECTS) $(INDEXER_OBJECTS) -MMD -MP -MF $(BUILD_DIR)/bench_index.d -o $@ $(LDLIBS)

$(BUILD_DIR):
	mkdir -p $@

test: $(TEST_BINS)
	@for t in $(TEST_BINS); do ./$$t || exit 1; done

debug:
	$(MAKE) MODE=debug all

release:
	$(MAKE) MODE=release all

bench: $(BENCH_BIN) $(BENCH_INDEX_BIN)
	./$(BENCH_BIN)
	./$(BENCH_INDEX_BIN)

clean:
	rm -rf build

-include $(DEPS) $(TEST_DEPS) $(VENDOR_DEPS) $(BUILD_DIR)/bench_search.d $(BUILD_DIR)/bench_index.d

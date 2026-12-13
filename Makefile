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

# Object groups per binary (Milestone 6/7): the daemon links the
# core plus src/daemon/, the Wayland client (`launcher`) links
# only common utilities + IPC client + src/ui/ + src/client/main.c.
# Foundational utilities in src/common/ are linked into every test
# binary (each test's own main() is the entry point).
COMMON_SOURCES := $(shell find src/common -name '*.c' | sort)
COMMON_OBJECTS := $(patsubst src/%.c,$(BUILD_DIR)/%.o,$(COMMON_SOURCES))

DAEMON_OBJECTS := $(BUILD_DIR)/daemon/main.o \
	$(BUILD_DIR)/daemon/service.o $(BUILD_DIR)/daemon/ipc_server.o
IPC_CLIENT_OBJECT := $(BUILD_DIR)/client/ipc_client.o
UI_SOURCES := src/ui/wayland.c src/ui/layer_shell.c src/ui/keyboard.c \
	src/ui/input.c src/ui/render.c
UI_OBJECTS := $(patsubst src/%.c,$(BUILD_DIR)/%.o,$(UI_SOURCES)) \
	$(BUILD_DIR)/client/main.o
UI_BIN := $(BUILD_DIR)/launcher

# Wayland UI dependencies are probed with pkg-config: when they are
# missing `make` still builds the daemon/CLI/tests and prints a
# skip notice. UI_CFLAGS/UI_LIBS are appended after $(CFLAGS) in
# the UI rules below, so they survive command-line CFLAGS overrides
# (e.g. sanitizer builds). FreeType+fontconfig (via cairo-ft) is
# used for fonts; fcft's pkg-config file needs tllist.pc, which is
# not assumed present.
WAYLAND_PKGS := wayland-client cairo xkbcommon freetype2 fontconfig pixman-1 wayland-protocols
HAVE_WAYLAND := $(shell pkg-config --exists $(WAYLAND_PKGS) 2>/dev/null && command -v wayland-scanner >/dev/null 2>&1 && echo yes)
PROTO_DIR := $(BUILD_DIR)/proto
PROTO_HDR := $(PROTO_DIR)/wlr-layer-shell-unstable-v1-client-protocol.h
PROTO_SRC := $(PROTO_DIR)/wlr-layer-shell-unstable-v1-protocol.c
ifeq ($(HAVE_WAYLAND),yes)
UI_CFLAGS := $(shell pkg-config --cflags $(WAYLAND_PKGS)) -I$(PROTO_DIR)
UI_LIBS := $(shell pkg-config --libs $(WAYLAND_PKGS))
endif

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
CORE_OBJECTS := $(COMMON_OBJECTS) $(MATCHER_OBJECTS) $(ENGINE_OBJECTS) \
	$(INDEXER_OBJECTS) $(APPLICATIONS_OBJECTS) $(CALCULATOR_OBJECTS) \
	$(WEB_OBJECTS)
# Test binaries also link the daemon service + IPC endpoints so
# tests/test_ipc.c can exercise the real client/server pair.
IPC_LINK_OBJECTS := $(BUILD_DIR)/daemon/service.o \
	$(BUILD_DIR)/daemon/ipc_server.o $(IPC_CLIENT_OBJECT)

TEST_PROGRAMS := test_config test_memory test_array test_strbuf \
	test_string_util test_logging test_time test_matcher test_search \
	test_ranking test_indexer test_database test_watcher test_index_system \
	test_applications test_calculator test_web test_ipc
TEST_BINS := $(addprefix $(BUILD_DIR)/,$(TEST_PROGRAMS))
TEST_DEPS := $(addprefix $(BUILD_DIR)/,$(addsuffix .d,$(TEST_PROGRAMS)))

.PHONY: all debug release test bench clean cli cli-test ui
.DELETE_ON_ERROR:

CLI_BIN := $(BUILD_DIR)/launcher-cli
CLI_OBJECTS := $(COMMON_OBJECTS) $(MATCHER_OBJECTS) $(ENGINE_OBJECTS) \
	$(INDEXER_OBJECTS) $(APPLICATIONS_OBJECTS) $(CALCULATOR_OBJECTS) \
	$(WEB_OBJECTS)

ifeq ($(HAVE_WAYLAND),yes)
all: $(BIN) $(CLI_BIN) $(UI_BIN)
else
all: $(BIN) $(CLI_BIN) ui-skip-notice
ui-skip-notice:
	@echo "note: Wayland UI dependencies not found (wayland-client cairo xkbcommon freetype2 fontconfig pixman-1 wayland-protocols + wayland-scanner); skipping 'launcher' GUI binary, core targets still built"
endif

ui: $(UI_BIN)

$(CLI_BIN): tools/launcher_cli.c $(CLI_OBJECTS) | $(BUILD_DIR)
	mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) tools/launcher_cli.c $(CLI_OBJECTS) -MMD -MP -MF $(BUILD_DIR)/launcher-cli.d -o $@ $(LDLIBS)

cli: $(CLI_BIN)

cli-test: $(CLI_BIN)
	sh tests/cli_smoke.sh $(CLI_BIN)

$(BIN): $(CORE_OBJECTS) $(DAEMON_OBJECTS) | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(CORE_OBJECTS) $(DAEMON_OBJECTS) -o $@ $(LDLIBS)

# --- Wayland UI (`launcher`) ---

$(PROTO_DIR):
	mkdir -p $@

$(PROTO_HDR): protocols/wlr-layer-shell-unstable-v1.xml | $(PROTO_DIR)
	wayland-scanner client-header $< $@

$(PROTO_SRC): protocols/wlr-layer-shell-unstable-v1.xml | $(PROTO_DIR)
	wayland-scanner private-code $< $@

# The layer-shell protocol references xdg_popup (get_popup), whose
# interface descriptor comes from the xdg-shell protocol shipped
# with wayland-protocols; generate and link that too.
XDG_SHELL_XML := $(shell pkg-config --variable=pkgdatadir wayland-protocols 2>/dev/null)/stable/xdg-shell/xdg-shell.xml
$(PROTO_DIR)/xdg-shell-protocol.c: $(XDG_SHELL_XML) | $(PROTO_DIR)
	wayland-scanner private-code $< $@

$(PROTO_DIR)/wlr-layer-shell-unstable-v1-protocol.o: $(PROTO_SRC) $(PROTO_HDR) | $(PROTO_DIR)
	mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(UI_CFLAGS) -MMD -MP -MF $(@:%.o=%.d) -c $< -o $@

$(PROTO_DIR)/xdg-shell-protocol.o: $(PROTO_DIR)/xdg-shell-protocol.c $(PROTO_HDR) | $(PROTO_DIR)
	mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(UI_CFLAGS) -MMD -MP -MF $(@:%.o=%.d) -c $< -o $@

$(UI_BIN): $(UI_OBJECTS) $(PROTO_DIR)/wlr-layer-shell-unstable-v1-protocol.o $(PROTO_DIR)/xdg-shell-protocol.o $(IPC_CLIENT_OBJECT) $(COMMON_OBJECTS) $(MATCHER_OBJECTS) | $(BUILD_DIR)
	mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(UI_OBJECTS) $(PROTO_DIR)/wlr-layer-shell-unstable-v1-protocol.o $(PROTO_DIR)/xdg-shell-protocol.o $(IPC_CLIENT_OBJECT) $(COMMON_OBJECTS) $(MATCHER_OBJECTS) -o $@ $(UI_LIBS) $(LDLIBS)

# UI sources need the generated layer-shell header; $< stays the .c file.
$(BUILD_DIR)/ui/%.o: src/ui/%.c $(PROTO_HDR) | $(BUILD_DIR) $(PROTO_DIR)
	mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(UI_CFLAGS) -MMD -MP -MF $(@:%.o=%.d) -c $< -o $@

$(BUILD_DIR)/client/main.o: src/client/main.c $(PROTO_HDR) | $(BUILD_DIR) $(PROTO_DIR)
	mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(UI_CFLAGS) -MMD -MP -MF $(@:%.o=%.d) -c $< -o $@

$(BUILD_DIR)/%.o: src/%.c | $(BUILD_DIR)
	mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) -MMD -MP -MF $(@:%.o=%.d) -c $< -o $@

$(BUILD_DIR)/vendor/%.o: vendor/%.c | $(BUILD_DIR)
	mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(VENDOR_CFLAGS) -MMD -MP -MF $(@:%.o=%.d) -c $< -o $@

$(TEST_BINS): $(BUILD_DIR)/%: tests/%.c $(COMMON_OBJECTS) $(MATCHER_OBJECTS) $(ENGINE_OBJECTS) $(INDEXER_OBJECTS) $(APPLICATIONS_OBJECTS) $(CALCULATOR_OBJECTS) $(WEB_OBJECTS) $(IPC_LINK_OBJECTS) | $(BUILD_DIR)
	mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) tests/$*.c $(COMMON_OBJECTS) $(MATCHER_OBJECTS) $(ENGINE_OBJECTS) $(INDEXER_OBJECTS) $(APPLICATIONS_OBJECTS) $(CALCULATOR_OBJECTS) $(WEB_OBJECTS) $(IPC_LINK_OBJECTS) -MMD -MP -MF $(BUILD_DIR)/$*.d -o $@ $(LDLIBS)

BENCH_BIN := $(BUILD_DIR)/bench_search
BENCH_INDEX_BIN := $(BUILD_DIR)/bench_index

$(BENCH_BIN): bench/bench_search.c $(COMMON_OBJECTS) $(MATCHER_OBJECTS) $(ENGINE_OBJECTS) $(INDEXER_OBJECTS) $(APPLICATIONS_OBJECTS) $(CALCULATOR_OBJECTS) $(WEB_OBJECTS) | $(BUILD_DIR)
	mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) bench/bench_search.c $(COMMON_OBJECTS) $(MATCHER_OBJECTS) $(ENGINE_OBJECTS) $(INDEXER_OBJECTS) $(APPLICATIONS_OBJECTS) $(CALCULATOR_OBJECTS) $(WEB_OBJECTS) -MMD -MP -MF $(BUILD_DIR)/bench_search.d -o $@ $(LDLIBS)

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

-include $(TEST_DEPS) $(VENDOR_DEPS) $(BUILD_DIR)/bench_search.d $(BUILD_DIR)/bench_index.d $(BUILD_DIR)/launcher-cli.d \
	$(CORE_OBJECTS:.o=.d) $(DAEMON_OBJECTS:.o=.d) $(IPC_CLIENT_OBJECT:.o=.d) \
	$(UI_OBJECTS:.o=.d) $(PROTO_DIR)/wlr-layer-shell-unstable-v1-protocol.d \
	$(PROTO_DIR)/xdg-shell-protocol.d

# ─────────────────────────────────────────────────────────────────
#  opalterm Makefile — Modular C11 Build
# ─────────────────────────────────────────────────────────────────

CC       ?= gcc
PREFIX   ?= /usr/local
BINDIR   ?= $(PREFIX)/bin

PKG_DEPS := freetype2 libdrm vterm libseat libudev xkbcommon
PKG_CFLAGS := $(patsubst -I%,-isystem %,$(shell pkg-config --cflags $(PKG_DEPS)))
PKG_LIBS   := $(shell pkg-config --libs $(PKG_DEPS))

WARN_FLAGS := -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wformat=2 \
              -Werror=implicit-function-declaration -Werror=format-security
HARDEN_FLAGS := -O2 -D_FORTIFY_SOURCE=2 -fstack-protector-strong -fno-common
CPPFLAGS := -D_GNU_SOURCE -Isrc $(PKG_CFLAGS)
CFLAGS   := -std=c11 $(WARN_FLAGS) $(HARDEN_FLAGS) -MMD -MP
LDFLAGS  ?=

ASAN_CFLAGS := -std=c11 $(WARN_FLAGS) -g -O1 -fsanitize=address,undefined \
               -fno-omit-frame-pointer -MMD -MP
ASAN_LDFLAGS := -fsanitize=address,undefined

CORE_SRCS := \
	src/core/log.c \
	src/core/ring.c \
	src/core/eloop.c \
	src/sys/pty.c \
	src/sys/seat.c \
	src/sys/udev_mon.c \
	src/input/input.c \
	src/input/keymap.c \
	src/video/drm.c \
	src/video/font.c \
	src/video/render.c \
	src/mux/mux.c \
	src/ipc/ipc.c

ALL_SRCS := src/main.c $(CORE_SRCS)

REL_OBJS  := $(patsubst src/%.c,build/obj/%.o,$(ALL_SRCS))
ASAN_OBJS := $(patsubst src/%.c,build/asan/%.o,$(ALL_SRCS))
DEPS      := $(REL_OBJS:.o=.d) $(ASAN_OBJS:.o=.d)

# Unit/integration tests (headless — no DRM/FreeType/seatd daemon required)
TEST_LIB_SRCS := \
	src/core/log.c \
	src/core/ring.c \
	src/core/eloop.c \
	src/sys/pty.c \
	src/input/input.c \
	src/input/keymap.c \
	src/mux/mux.c \
	src/ipc/ipc.c
TEST_LIB_OBJS := $(patsubst src/%.c,build/test/%.o,$(TEST_LIB_SRCS))

TEST_BINS := \
	build/tests/test_ring \
	build/tests/test_eloop \
	build/tests/test_pty \
	build/tests/test_ipc \
	build/tests/test_mux \
	build/tests/test_keymap \
	build/tests/test_input

TEST_DEPS   := vterm xkbcommon
TEST_CFLAGS := $(patsubst -I%,-isystem %,$(shell pkg-config --cflags $(TEST_DEPS)))
TEST_LIBS   := $(shell pkg-config --libs $(TEST_DEPS))

# ── Targets ──────────────────────────────────────────────────────

.PHONY: all asan test clean install uninstall

all: opalterm

opalterm: $(REL_OBJS)
	$(CC) $(LDFLAGS) -o $@ $^ $(PKG_LIBS)

asan: build/opalterm-asan

build/opalterm-asan: $(ASAN_OBJS)
	$(CC) $(ASAN_LDFLAGS) $(LDFLAGS) -o $@ $^ $(PKG_LIBS)

build/obj/%.o: src/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) -c -o $@ $<

build/asan/%.o: src/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(ASAN_CFLAGS) -c -o $@ $<

build/test/%.o: src/%.c
	@mkdir -p $(dir $@)
	$(CC) -D_GNU_SOURCE -Isrc $(TEST_CFLAGS) $(ASAN_CFLAGS) -c -o $@ $<

build/tests/test_%: tests/test_%.c $(TEST_LIB_OBJS)
	@mkdir -p $(dir $@)
	$(CC) -D_GNU_SOURCE -Isrc $(TEST_CFLAGS) $(ASAN_CFLAGS) $(ASAN_LDFLAGS) \
		-o $@ $< $(TEST_LIB_OBJS) $(TEST_LIBS)

test: $(TEST_BINS)
	@set -e; \
	for t in $(TEST_BINS); do \
		echo "=== Running $$t ==="; \
		ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 \
		UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 \
		./$$t; \
	done

install: opalterm
	install -d $(DESTDIR)$(BINDIR)
	install -m 755 opalterm $(DESTDIR)$(BINDIR)/opalterm

uninstall:
	rm -f $(DESTDIR)$(BINDIR)/opalterm

clean:
	rm -rf opalterm build

-include $(DEPS)

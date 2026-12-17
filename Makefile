# ─────────────────────────────────────────────────────────────────
#  opalterm Makefile — Hardened C11 Build & Tooling
# ─────────────────────────────────────────────────────────────────

CC         ?= gcc
PKG_CONFIG ?= pkg-config
PREFIX     ?= /usr/local
BINDIR     ?= $(PREFIX)/bin
SYSCONFDIR ?= /etc/opalterm
DATADIR    ?= $(PREFIX)/share/opalterm
DOCDIR     ?= $(PREFIX)/share/doc/opalterm
DESTDIR    ?=
DEBUG      ?= 0
LTO        ?= 0
PURGE      ?= 0

PKG_DEPS   := freetype2 fontconfig libdrm vterm libseat libudev xkbcommon
PKG_CFLAGS := $(patsubst -I%,-isystem %,$(shell $(PKG_CONFIG) --cflags $(PKG_DEPS) 2>/dev/null))
PKG_LIBS   := $(shell $(PKG_CONFIG) --libs $(PKG_DEPS) 2>/dev/null)

WARN_FLAGS := -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wformat=2 \
              -Werror=implicit-function-declaration -Werror=format-security

ifeq ($(DEBUG),1)
OPT_FLAGS    := -O0 -g
HARDEN_FLAGS := -fno-common -fPIE
HARDEN_LD    := -pie
else
OPT_FLAGS    := -O2 -D_FORTIFY_SOURCE=2
HARDEN_FLAGS := -fstack-protector-strong -fno-common -fPIE
HARDEN_LD    := -pie -Wl,-z,relro,-z,now
endif

ifeq ($(LTO),1)
OPT_FLAGS += -flto
HARDEN_LD += -flto
endif

CPPFLAGS     := -D_GNU_SOURCE -Isrc -DOPALTERM_DATADIR=\"$(DATADIR)\" $(PKG_CFLAGS)
CFLAGS       := -std=c11 $(WARN_FLAGS) $(OPT_FLAGS) $(HARDEN_FLAGS) -MMD -MP
LDFLAGS      ?=
REL_LDFLAGS  := $(HARDEN_LD) $(LDFLAGS)

ASAN_CFLAGS  := -std=c11 $(WARN_FLAGS) -g -O1 -fsanitize=address,undefined \
                -fno-omit-frame-pointer -MMD -MP
ASAN_LDFLAGS := -fsanitize=address,undefined

VG_CFLAGS    := -std=c11 $(WARN_FLAGS) -g -O1 -MMD -MP

CORE_SRCS := \
	src/core/log.c \
	src/core/config.c \
	src/core/lru.c \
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
	src/video/sixel.c \
	src/mux/layout.c \
	src/mux/scrollback.c \
	src/mux/mux.c \
	src/ipc/ipc.c

ALL_SRCS  := src/main.c $(CORE_SRCS)
REL_OBJS  := $(patsubst src/%.c,build/obj/%.o,$(ALL_SRCS))
ASAN_OBJS := $(patsubst src/%.c,build/asan/%.o,$(ALL_SRCS))
DEPS      := $(REL_OBJS:.o=.d) $(ASAN_OBJS:.o=.d)

TEST_LIB_SRCS := \
	src/core/log.c \
	src/core/config.c \
	src/core/lru.c \
	src/core/ring.c \
	src/core/eloop.c \
	src/sys/pty.c \
	src/input/input.c \
	src/input/keymap.c \
	src/video/font.c \
	src/video/render.c \
	src/video/sixel.c \
	src/mux/layout.c \
	src/mux/scrollback.c \
	src/mux/mux.c \
	src/ipc/ipc.c
TEST_LIB_OBJS := $(patsubst src/%.c,build/test/%.o,$(TEST_LIB_SRCS))
VG_LIB_OBJS   := $(patsubst src/%.c,build/vg/%.o,$(TEST_LIB_SRCS))

TEST_BINS := \
	build/tests/test_ring \
	build/tests/test_lru \
	build/tests/test_config \
	build/tests/test_eloop \
	build/tests/test_pty \
	build/tests/test_ipc \
	build/tests/test_scrollback \
	build/tests/test_layout \
	build/tests/test_mux \
	build/tests/test_keymap \
	build/tests/test_input \
	build/tests/test_font \
	build/tests/test_render \
	build/tests/test_sixel \
	build/tests/test_stress

VG_BINS := $(patsubst build/tests/%,build/vg/tests/%,$(TEST_BINS))

TEST_DEPS   := freetype2 fontconfig libdrm vterm xkbcommon
TEST_CFLAGS := $(patsubst -I%,-isystem %,$(shell $(PKG_CONFIG) --cflags $(TEST_DEPS) 2>/dev/null))
TEST_LIBS   := $(shell $(PKG_CONFIG) --libs $(TEST_DEPS) 2>/dev/null)

# ── Targets ──────────────────────────────────────────────────────

.PHONY: all asan check test stress valgrind install uninstall clean help

all: opalterm

help:
	@printf "opalterm build targets:\n"
	@printf "  make check                    Run dependency check (no sudo required)\n"
	@printf "  make [DEBUG=1] [LTO=1]        Build hardened opalterm binary\n"
	@printf "  make asan                     Build ASan/UBSan instrumented binary\n"
	@printf "  make test                     Run all 15 ASan+UBSan+LSan tests\n"
	@printf "  make stress                   Run stress suite under ASan+UBSan+LSan\n"
	@printf "  make valgrind                 Run unit tests under Valgrind (if installed)\n"
	@printf "  sudo make install [FLAGS]     Run check, then install binary, config example & docs\n"
	@printf "  sudo make uninstall [PURGE=1] Remove installed files (PURGE=1 removes SYSCONFDIR & build/)\n"
	@printf "  make clean                    Remove local opalterm binary and build/\n"
	@printf "\nFlags: PREFIX=$(PREFIX) DESTDIR=<dir> DEBUG=0|1 LTO=0|1 PURGE=0|1 CC=$(CC)\n"

check:
	@command -v $(CC) >/dev/null 2>&1 || { echo "ERR: C compiler '$(CC)' not found"; exit 1; }
	@command -v $(PKG_CONFIG) >/dev/null 2>&1 || { echo "ERR: pkg-config not found"; exit 1; }
	@missing=""; \
	for dep in $(PKG_DEPS); do \
		if $(PKG_CONFIG) --exists $$dep 2>/dev/null; then \
			printf "  [ok] %-12s %s\n" "$$dep" "$$($(PKG_CONFIG) --modversion $$dep)"; \
		else \
			printf "  [MISSING] %s\n" "$$dep"; \
			missing="$$missing $$dep"; \
		fi; \
	done; \
	if [ -n "$$missing" ]; then \
		echo "Missing dependencies:$$missing"; \
		echo "  Arch:   sudo pacman -S libdrm freetype2 fontconfig libvterm seatd systemd-libs libxkbcommon ttf-firacode-nerd"; \
		echo "  Debian: sudo apt install libdrm-dev libfreetype-dev libfontconfig-dev libvterm-dev libseat-dev libudev-dev libxkbcommon-dev"; \
		echo "  Fedora: sudo dnf install libdrm-devel freetype-devel fontconfig-devel libvterm-devel libseat-devel systemd-devel libxkbcommon-devel"; \
		exit 1; \
	fi
	@printf '#include <linux/kd.h>\n#include <linux/vt.h>\n' | $(CC) -E - >/dev/null 2>&1 || { \
		echo "ERR: kernel VT/KD headers (<linux/kd.h>, <linux/vt.h>) missing"; exit 1; }
	@echo "  [ok] linux/kd.h + linux/vt.h"
	@if command -v valgrind >/dev/null 2>&1; then \
		echo "  [ok] valgrind    $$(valgrind --version)"; \
	else \
		echo "  [opt] valgrind   not installed (ASan/LSan active for make test)"; \
	fi
	@if command -v seatd >/dev/null 2>&1; then \
		echo "  [ok] seatd       available"; \
	else \
		echo "  [opt] seatd      not in PATH (logind/seatd required at runtime)"; \
	fi
	@if command -v fc-list >/dev/null 2>&1 && fc-list : family | grep -qiE "FiraCode Nerd Font Mono|Nerd Font"; then \
		echo "  [ok] nerd-font   installed"; \
	else \
		echo "  [opt] nerd-font  not detected (install ttf-firacode-nerd for icons)"; \
	fi

opalterm: $(REL_OBJS)
	$(CC) $(REL_LDFLAGS) -o $@ $^ $(PKG_LIBS)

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

build/vg/%.o: src/%.c
	@mkdir -p $(dir $@)
	$(CC) -D_GNU_SOURCE -Isrc $(TEST_CFLAGS) $(VG_CFLAGS) -c -o $@ $<

build/tests/test_%: tests/test_%.c $(TEST_LIB_OBJS)
	@mkdir -p $(dir $@)
	$(CC) -D_GNU_SOURCE -Isrc $(TEST_CFLAGS) $(ASAN_CFLAGS) $(ASAN_LDFLAGS) \
		-o $@ $< $(TEST_LIB_OBJS) $(TEST_LIBS)

build/vg/tests/test_%: tests/test_%.c $(VG_LIB_OBJS)
	@mkdir -p $(dir $@)
	$(CC) -D_GNU_SOURCE -Isrc $(TEST_CFLAGS) $(VG_CFLAGS) \
		-o $@ $< $(VG_LIB_OBJS) $(TEST_LIBS)

test: $(TEST_BINS)
	@set -e; \
	for t in $(TEST_BINS); do \
		echo "=== Running $$t ==="; \
		ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 \
		UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 \
		./$$t; \
	done

stress: build/tests/test_stress
	ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 \
	UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 \
	./build/tests/test_stress

valgrind: $(VG_BINS)
	@command -v valgrind >/dev/null 2>&1 || { echo "valgrind not installed; skipping"; exit 0; }
	@set -e; \
	for t in $(VG_BINS); do \
		echo "=== Valgrind $$t ==="; \
		valgrind --leak-check=full --show-leak-kinds=all --track-origins=yes \
			--error-exitcode=1 ./$$t; \
	done

install: check opalterm
	install -d $(DESTDIR)$(BINDIR)
	install -m 755 opalterm $(DESTDIR)$(BINDIR)/opalterm
	install -d $(DESTDIR)$(SYSCONFDIR)
	install -m 644 docs/config.example $(DESTDIR)$(SYSCONFDIR)/config.example
	install -d $(DESTDIR)$(DATADIR)/shell-integration/fish/vendor_conf.d
	install -m 644 shell-integration/fish/vendor_conf.d/opalterm-shell-integration.fish $(DESTDIR)$(DATADIR)/shell-integration/fish/vendor_conf.d/opalterm-shell-integration.fish
	install -d $(DESTDIR)$(DATADIR)/shell-integration/zsh
	install -m 644 shell-integration/zsh/opalterm-integration.zsh $(DESTDIR)$(DATADIR)/shell-integration/zsh/opalterm-integration.zsh
	install -d $(DESTDIR)$(DATADIR)/shell-integration/bash
	install -m 644 shell-integration/bash/opalterm-integration.bash $(DESTDIR)$(DATADIR)/shell-integration/bash/opalterm-integration.bash
	install -d $(DESTDIR)$(DOCDIR)
	install -m 644 README.md $(DESTDIR)$(DOCDIR)/README.md
	install -m 644 docs/*.md $(DESTDIR)$(DOCDIR)/

uninstall:
	rm -f $(DESTDIR)$(BINDIR)/opalterm
	rm -rf $(DESTDIR)$(DATADIR)
	rm -rf $(DESTDIR)$(DOCDIR)
	rm -f $(DESTDIR)$(SYSCONFDIR)/config.example
ifeq ($(PURGE),1)
	rm -rf $(DESTDIR)$(SYSCONFDIR)
	rm -rf opalterm build
endif

clean:
	rm -rf opalterm build

-include $(DEPS)

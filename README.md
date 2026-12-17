# opalterm

Minimal, rootless KMS/DRM terminal multiplexer written in modular C11. Renders directly to Linux KMS planes via double-buffered dumb buffers and Atomic/PageFlip commits, with Fontconfig/FreeType rasterization, full `libvterm` emulation, binary split layouts, scrollback/copy mode, `libseat` rootless seat management, and authenticated GUI compositor handoff (`--run-gui`). No X11 or Wayland display server required.

## Highlights

- **Rootless Seat & Input Isolation**: `libseat` (`logind`/`seatd`) opens `/dev/dri/card*` and `/dev/input/event*` unprivileged (no SUID, no `EVIOCGRAB`), handles `KD_GRAPHICS` / `K_OFF` cleanly on VT switches, and supports `libudev` keyboard/pointer hotplug, `timerfd` key repeat, configurable `[keybindings]`, and `libxkbcommon`.
- **Double-Buffered Atomic DRM & HW Cursor**: `drmModeAddFB2(DRM_FORMAT_XRGB8888)`, Atomic KMS commits with `FB_DAMAGE_CLIPS` (falling back to legacy `drmModePageFlip` / `drmModeSetCrtc`), zero-redraw DRM hardware cursor plane (`drmModeSetCursor2` + software fallback), monitor hotplug reprobing (`udev` DRM change -> reflow split tree -> `TIOCSWINSZ`), and idle DPMS blanking.
- **Fast Cached Renderer & Inline Sixels**: O(1) 4096-entry LRU glyph cache, Fontconfig regular/bold/italic/bold-italic + Nerd Font fallback loading, 2-frame dirty-cell diffing, divisionless SWAR alpha blending, native streaming Sixel inline images (`DA1 ;4`, `XTSMGRAPHICS`, `XTWINOPS`), scrollback scrollbar thumb, and configurable cursor shapes (`block`, `underline`, `beam`, `hollow`) + blink + optional Kitty-style cursor trail.
- **Full `libvterm` Multiplexer**: Wired `vterm_output_set_callback`, scrollback ring (`10000` lines default), altscreen + reflow, dynamic tabs (`Alt+1..9` & clickable UTF-8 tab bar), recursive V/H binary split trees (`LayoutNode`), configurable `shell`/`working_dir` + native `OPALTERM_SHELL_INTEGRATION` (`fish` auto-loaded, plus `zsh`/`bash` with `OSC 7` CWD, `Alt+Up`/`Down` `OSC 133` prompt jumping & cursor restore), native mouse/wheel scrollback + drag-copy + middle-click paste + TUI mouse forwarding (`Shift` bypass), keyboard copy mode with `/` / `n` / `N` search + UTF-8 clipboard, and `--run-gui` handoff.
- **Hardened & Leak-Checked**: Peer-credential (`SO_PEERCRED`) Unix IPC under `0700` `$XDG_RUNTIME_DIR`, sanitized PTY environment, C11 strict warnings (`-Wall -Wextra -Wpedantic -Wshadow -Wconversion`), PIE/RELRO/NOW hardening, and ASan+UBSan+LSan test coverage.

## Dependencies

- `freetype2`
- `fontconfig`
- `libdrm`
- `libvterm` (`vterm`)
- `libseat` (`seatd` or `systemd-logind` at runtime)
- `libudev`
- `libxkbcommon`

### Arch Linux

```sh
sudo pacman -S libdrm freetype2 fontconfig libvterm seatd systemd-libs libxkbcommon ttf-firacode-nerd
```

### Debian / Ubuntu

```sh
sudo apt install libdrm-dev libfreetype-dev libfontconfig-dev libvterm-dev libseat-dev libudev-dev libxkbcommon-dev
```

### Fedora

```sh
sudo dnf install libdrm-devel freetype-devel fontconfig-devel libvterm-devel libseat-devel systemd-devel libxkbcommon-devel
```

## Build & Install

```sh
make check                      # Run dependency check (no sudo required)
make [DEBUG=1] [LTO=1]          # Build hardened opalterm binary
sudo make install [FLAGS]       # Run check, then clean install binary, config example & docs
sudo make uninstall [PURGE=1]   # Remove installed binary & docs (PURGE=1 removes SYSCONFDIR & build/)
make clean                      # Remove local opalterm binary and build artifacts (no sudo required)
```

Additional development targets:

```sh
make asan                       # Build ASan/UBSan instrumented binary (build/opalterm-asan)
make test                       # Run all 15 ASan+UBSan+LSan unit & stress tests
make stress                     # Run stress suite under ASan+UBSan+LSan
make valgrind                   # Run debug tests under Valgrind (when installed)
make help                       # Show all targets and flag defaults
```

## Quick Usage

Run directly from a Linux TTY (with `seatd` running or active `systemd-logind` session):

```sh
opalterm
```

Control a running session from inside an `opalterm` pane via authenticated IPC:

```sh
opalterm --new-tab              # Open a new tab (-nt)
opalterm --next                 # Next tab (-n)
opalterm --prev                 # Previous tab (-p)
opalterm --split-v              # Split active pane vertically (-s)
opalterm --split-h              # Split active pane horizontally (-sh)
opalterm --left / --right / --up / --down
opalterm --resize-left / --resize-right / --resize-up / --resize-down
opalterm --scroll-up / --scroll-down
opalterm --copy-mode / --paste
opalterm --zoom-in / --zoom-out / --zoom-reset
opalterm --close                # Close active pane/tab (-c)
opalterm --run-gui <cmd...>     # Suspend DRM/input, launch Wayland/X compositor, resume on exit (-g)
```

## Configuration

Copy [docs/config.example](docs/config.example) to `~/.config/opalterm/config` (or `~/.config/opalterm/config.ini` or `/etc/opalterm/config`) to customize font family (`FiraCode Nerd Font Mono` by default), size, padding, line spacing, scrollback depth, idle DPMS timeout, colors, `[cursor]` (`shape`, `blink`, `trail`), `[mouse]` settings, and `[keybindings]`.

## Documentation

- [docs/config.example](docs/config.example) — Annotated INI configuration template
- [docs/configuration.md](docs/configuration.md) — INI schema, color formats, and bounds
- [docs/keybindings.md](docs/keybindings.md) — Keyboard shortcuts, copy mode, and IPC reference
- [docs/architecture.md](docs/architecture.md) — Codebase layout and rendering/security design
- [docs/vm-testing.md](docs/vm-testing.md) — Live VM & TTY verification guide

## Logs & Runtime Files

- IPC socket: `$XDG_RUNTIME_DIR/opalterm/ipc.sock` (mode `0700` dir, `0600` socket)
- Runtime log: `$XDG_RUNTIME_DIR/opalterm/opalterm.log`

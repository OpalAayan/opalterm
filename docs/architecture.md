# Architecture Overview

`opalterm` is structured into small, single-responsibility C11 modules wired by a non-blocking `epoll` event loop (`Eloop`).

## Module Layout

| Module | Files | Responsibility |
|--------|-------|----------------|
| Entry / Server | `src/main.c`, `src/app.h` | Startup, privilege/runtime dir resolution, wiring, DPMS idle timer |
| Event Loop | `src/core/eloop.{h,c}` | `epoll`, `timerfd`, `signalfd`, `SIGCHLD` waitpid, post-dispatch hook |
| Config & Logging | `src/core/config.{h,c}`, `src/core/log.{h,c}` | Hardened INI loader (`O_NOFOLLOW`), dirfd-scoped logger |
| Containers | `src/core/ring.{h,c}`, `src/core/lru.{h,c}` | Bounded PTY write ring, O(1) SplitMix64 + doubly-linked LRU glyph cache |
| System / Seat | `src/sys/seat.{h,c}`, `src/sys/pty.{h,c}`, `src/sys/udev_mon.{h,c}` | `libseat` FD broker + VT `KD_GRAPHICS`/`K_OFF`, `openpty` child spawn, udev input+DRM monitor |
| Input | `src/input/input.{h,c}`, `src/input/keymap.{h,c}` | Evdev keyboards & pointers/tablets (`REL_WHEEL_HI_RES`, `ABS_X/Y`, double-click, 15s hide), `timerfd` key repeat, `xkbcommon`, configurable `[keybindings]` table + VTerm translation |
| Video / DRM | `src/video/drm.{h,c}` | Double-buffered `XRGB8888` dumb buffers, Atomic KMS (`FB_DAMAGE_CLIPS`) / legacy fallback, `DRM_CAP_CURSOR_*` HW cursor plane, hotplug `drm_reprobe`, DPMS |
| Font, Sixel & Render | `src/video/font.{h,c}`, `src/video/sixel.{h,c}`, `src/video/render.{h,c}` | Fontconfig styles + fallbacks, FreeType rasterizer, streaming VT340/DEC Sixel decoder, 2-frame dirty-cell diffing + SWAR alpha blend, scrollbar thumb, 4 cursor shapes + blink + trail, SW cursor fallback |
| Multiplexer | `src/mux/mux.{h,c}`, `src/mux/layout.{h,c}`, `src/mux/scrollback.{h,c}` | Dynamic tabs, binary split trees, full `libvterm` callbacks + DA1/XTSMGRAPHICS/XTWINOPS/OSC 7/OSC 133, circular scrollback, copy mode + `/` search, pointer hit-testing & selection/mouse routing |
| IPC | `src/ipc/ipc.{h,c}` | Per-user Unix socket server/client (`SO_PEERCRED`) + `--run-gui` lease lifecycle |

## Rendering & Vsync Pipeline

1. Terminal PTY reads feed `vterm_input_write()` -> `vterm_screen_flush_damage()` -> sets `mux->need_render`.
2. In `on_post_dispatch`, `app_try_render()` checks `!drm_is_flipping()` and `!drm_is_dpms_off()`.
3. `render_frame()` diffs all visible pane leaves (`CachedCell` + 2-frame `dirty` counter), rasterizes missing glyphs into the 4096-entry LRU cache, blends directly into the active DRM back buffer, and emits coalesced horizontal `RenderRect` spans.
4. `drm_swap()` submits a non-blocking Atomic commit with `FB_DAMAGE_CLIPS` (or `drmModePageFlip`), pacing the second double-buffer pass (`dirty: 2 -> 1 -> 0`) on VBlank completion (`on_drm_pflip`).

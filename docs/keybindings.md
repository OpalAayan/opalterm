# Keybindings & IPC Reference

## Normal Mode Shortcuts

| Keybind | Action |
|---------|--------|
| `Ctrl+Alt+F1` .. `F12` (or `XF86Switch_VT_1..12`) | Cooperative VT switch via `libseat_switch_session()` |
| `Ctrl+Shift+T` | Open a new tab |
| `Ctrl+Shift+W` | Close active pane (closes active tab when last pane in it closes; exits on last tab) |
| (config `close_tab`, unbound by default) | Close all splits in the active tab immediately |
| `Ctrl+Tab` / `Ctrl+PgDn` / `Ctrl+Shift+PgDn` | Next tab |
| `Ctrl+Shift+Tab` / `Ctrl+PgUp` / `Ctrl+Shift+PgUp` | Previous tab |
| `Alt+1` .. `Alt+9` | Jump directly to tab `1` .. `9` |
| `Ctrl+Shift+\|` (or `Ctrl+Shift+\`) | Split active pane vertically (left / right) |
| `Ctrl+Shift+S` (or `Ctrl+Shift+"`) | Split active pane horizontally (top / bottom) |
| `Ctrl+Shift+Left/Right/Up/Down` | Move focus to spatial neighbor pane |
| `Alt+Shift+Left/Right/Up/Down` | Resize nearest matching split divider |
| `Ctrl+=` / `Ctrl++` / `Ctrl+Shift++` | Increase font size |
| `Ctrl+-` | Decrease font size |
| `Ctrl+0` | Reset font size to config default |
| `Shift+PgUp` / `Shift+PgDn` | Scroll half-page up / down in pane scrollback |
| `Shift+Up` / `Shift+Down` | Scroll 1 line up / down in pane scrollback |
| `Shift+Home` / `Shift+End` | Jump to top / live bottom of scrollback |
| `Alt+Up` / `Alt+Down` | Jump to previous / next shell prompt (`OSC 133`) |
| `Ctrl+Shift+Space` / `Ctrl+Shift+X` | Toggle keyboard copy mode |
| `Ctrl+Shift+C` | Copy active mouse/copy selection, or enter copy mode |
| `Ctrl+Shift+V` | Paste clipboard register into active pane (bracketed paste) |

All actions except `Ctrl+Alt+F1..F12` VT switching can be rebound in `[keybindings]` (see [docs/configuration.md](configuration.md)).
Any keypress or pointer activity while DPMS-blanked wakes the display without leaking the wake event.

## Mouse & Pointer Controls

| Input | Action |
|-------|--------|
| Move mouse / touchpad / VM tablet | Move DRM hardware I-beam cursor (falls back to software I-beam when absent); auto-hides while typing or after 15s idle |
| Wheel up / down | Scroll hovered pane (supports `REL_WHEEL_HI_RES` without double-stepping; doesn't steal focus on unfocused splits) |
| Left-click tab bar | Switch directly to clicked tab |
| Left-click pane | Focus clicked split pane |
| Left-drag / Double-click | Select stream / word and auto-copy UTF-8 text to clipboard (`Ctrl+Shift+C` also yanks active drag) |
| Middle-click | Focus pane and paste clipboard register (bracketed paste) |
| TUI apps (`nvim`, `htop`, etc.) | Mouse events forward to `vterm_mouse_*` when requested; hold `Shift` + click/drag/wheel to force local scrollback/selection |

## Keyboard Copy Mode

When copy mode is active (indicated by `[COPY]`, `[COPY SEL]`, or `/query` in the top-right tab bar badge):

| Key | Action |
|-----|--------|
| `h`/`j`/`k`/`l` or Arrow keys | Move cursor cell-by-cell (auto-scrolls scrollback) |
| `0` / `Home` | Jump to start of line |
| `$` / `End` | Jump to end of line |
| `g` / `Shift+G` | Jump to oldest scrollback line / bottom screen row |
| `PgUp` / `PgDn` / `Ctrl+U` / `Ctrl+D` | Half-page up / down |
| `/` | Enter case-insensitive scrollback search prompt (`Enter` jumps, `Esc` cancels) |
| `n` / `Shift+N` | Jump to next / previous search match across scrollback + live screen |
| `v` / `Space` | Start or toggle stream selection from anchor |
| `y` / `Enter` | Copy selected UTF-8 text (trimmed trailing spaces) and exit |
| `q` / `Esc` | Exit copy mode without overwriting clipboard |

## IPC CLI Commands

All flags except `--run-gui` send a single line over `$XDG_RUNTIME_DIR/opalterm/ipc.sock` verified via `SO_PEERCRED`:

- Tabs: `--new-tab` (`-nt`), `--next` (`-n`), `--prev` (`-p`), `--close` (`-c`)
- Splits & Focus: `--split-v` (`-s`), `--split-h` (`-sh`), `--left` (`-l`), `--right` (`-r`), `--up` (`-u`), `--down` (`-d`)
- Split Resize: `--resize-left`, `--resize-right`, `--resize-up`, `--resize-down`
- Viewport & Clipboard: `--scroll-up`, `--scroll-down`, `--copy-mode`, `--paste`
- Font Zoom: `--zoom-in`, `--zoom-out`, `--zoom-reset`
- Compositor Handoff: `opalterm --run-gui <cmd...>` (`-g`): acquires GUI lease, drops DRM master + closes evdev FDs, executes `<cmd...>`, and automatically resumes DRM/input upon child exit (with 50ms DRM-master retry timer).

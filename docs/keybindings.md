# Keybindings & IPC Reference

## Normal Mode Shortcuts

| Keybind | Action |
|---------|--------|
| `Ctrl+Alt+F1` .. `F12` (or `XF86Switch_VT_1..12`) | Cooperative VT switch via `libseat_switch_session()` |
| `Ctrl+Shift+T` | Open a new tab |
| `Ctrl+Shift+W` | Close active pane (or tab/server when last closes) |
| `Ctrl+Tab` / `Ctrl+PgDn` / `Ctrl+Shift+PgDn` | Next tab |
| `Ctrl+Shift+Tab` / `Ctrl+PgUp` / `Ctrl+Shift+PgUp` | Previous tab |
| `Ctrl+Shift+\|` (or `Ctrl+Shift+\`) | Split active pane vertically (left / right) |
| `Ctrl+Shift+S` (or `Ctrl+Shift+"`) | Split active pane horizontally (top / bottom) |
| `Ctrl+Shift+Left/Right/Up/Down` | Move focus to spatial neighbor pane |
| `Alt+Shift+Left/Right/Up/Down` | Resize nearest matching split divider |
| `Ctrl+=` / `Ctrl++` / `Ctrl+Shift++` | Increase font size |
| `Ctrl+-` | Decrease font size |
| `Ctrl+0` | Reset font size to config default |
| `Shift+PgUp` / `Shift+PgDn` | Scroll up / down in pane scrollback |
| `Ctrl+Shift+Space` / `Ctrl+Shift+X` | Toggle keyboard copy mode |
| `Ctrl+Shift+C` | Enter copy mode (or yank selection if already in copy mode) |
| `Ctrl+Shift+V` | Paste clipboard register into active pane (bracketed paste) |

Any keypress while DPMS-blanked wakes the display without leaking the wake key to the shell.

## Keyboard Copy Mode

When copy mode is active (indicated by `[COPY]` / `[COPY SEL]` in the top-right tab bar badge):

| Key | Action |
|-----|--------|
| `h`/`j`/`k`/`l` or Arrow keys | Move cursor cell-by-cell (auto-scrolls scrollback) |
| `0` / `Home` | Jump to start of line |
| `$` / `End` | Jump to end of line |
| `g` / `Shift+G` | Jump to oldest scrollback line / bottom screen row |
| `PgUp` / `PgDn` / `Ctrl+U` / `Ctrl+D` | Half-page up / down |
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

# Configuration Guide

`opalterm` loads an optional INI file on startup and falls back cleanly to compiled Nord defaults for any omitted keys.

## Lookup Precedence

First existing, readable regular file wins (`config` is checked before `config.ini` in each location):

1. `$XDG_CONFIG_HOME/opalterm/{config,config.ini}` (only used when running as the owning UID and `$XDG_CONFIG_HOME` is an absolute path)
2. `$HOME/.config/opalterm/{config,config.ini}`
3. `/etc/opalterm/{config,config.ini}`

For safety, configuration files are opened with `O_NOFOLLOW` (symlinks rejected), verified with `fstat` (`S_ISREG`), and bounded to `65536` bytes.

## Sections & Keys

### `[font]`

| Key | Type | Range / Default | Notes |
|-----|------|-----------------|-------|
| `family` (alias `font_family`) | String | `"FiraCode Nerd Font Mono"` | Passed to Fontconfig (`FcNameParse`), auto-cascades Nerd Fonts -> `monospace` |
| `size` (alias `font_size`) | Integer | `[8, 72]`, default `20` | Pixel size (`Ctrl++` / `Ctrl+-` adjusts at runtime) |

### `[terminal]`

| Key | Type | Range / Default | Notes |
|-----|------|-----------------|-------|
| `padding_x` | Integer | `[0, 64]`, default `12` | Left/right pixel padding around the grid |
| `padding_y` | Integer | `[0, 64]`, default `10` | Top/bottom pixel padding below the tab bar |
| `line_spacing` | Integer | `[0, 16]`, default `2` | Extra vertical line spacing in pixels |
| `scrollback_lines` (alias `scrollback`) | Unsigned | `[100, 100000]`, default `10000` | Circular scrollback lines per pane |
| `dpms_timeout` (alias `dpms_timeout_sec`) | Unsigned | `[0, 86400]`, default `300` | Idle seconds before monitor power-off (`0` disables) |
| `shell` | String | `""` (`auto`) | Path to shell binary (e.g. `/usr/bin/fish`); defaults to `$SHELL` or `/etc/passwd` login shell |
| `working_dir` (alias `cwd`) | String | `home` | Start dir for new tabs/splits: `home` (`$HOME`), `active` (`OSC 7` / `/proc/<pid>/cwd`), or `/abs/path` |
| `shell_integration` | String | `enabled` | `enabled`, `disabled`, or flags `no-cursor`, `no-title` (`OPALTERM_SHELL_INTEGRATION`) |

### `[colors]`

All color keys accept `#RRGGBB`, `0xRRGGBB`, or `0x00RRGGBB`:

| Key | Default | Role |
|-----|---------|------|
| `background` (alias `default_bg`) | `#2E3440` | Terminal & screen margin background |
| `foreground` (alias `default_fg`) | `#D8DEE9` | Default terminal foreground |
| `cursor_bg` | `#D8DEE9` | Cursor block / bar / underline color |
| `cursor_fg` | `#2E3440` | Text color inside block cursor |
| `selection_bg` | `#4C566A` | Copy-mode selection background |
| `selection_fg` | `#ECEFF4` | Copy-mode selection foreground |
| `tabbar_bg` | `#242933` | Top header & inactive tab background |
| `tabbar_fg` | `#D8DEE9` | Inactive tab bar text |
| `tabbar_active` | `#88C0D0` | Active tab underline, bell accent & status badge |
| `tabbar_active_bg` | `#3B4252` | Active tab pill fill |
| `border_color` | `#434C5E` | Tab bar bottom hairline & split pane dividers |

### `[mouse]`

| Key | Type | Range / Default | Notes |
|-----|------|-----------------|-------|
| `enabled` (alias `mouse_enabled`) | Boolean | `true` | Enable evdev mouse, touchpad & VM-tablet pointer support |
| `natural_scrolling` (alias `natural_scroll`) | Boolean | `false` | Reverse wheel scroll direction (`true`/`false`/`yes`/`no`/`1`/`0`) |
| `scroll_lines` (alias `mouse_scroll_lines`) | Integer | `[1, 20]`, default `3` | Lines scrolled per wheel detent when not captured by TUI app |

### `[cursor]`

All keys under `[cursor]` are also accepted in `[terminal]` prefixed with `cursor_`:

| Key | Type | Range / Default | Notes |
|-----|------|-----------------|-------|
| `shape` (alias `cursor_shape`) | String | `block` | `block`, `underline` (`under`), `beam` (`bar`/`ibeam`/`line`), or `hollow` (`outline`/`box`) |
| `blink` (alias `cursor_blink`) | Boolean | `true` | Blink live cursor at `blink_interval`; resets solid while typing |
| `blink_interval` (alias `cursor_blink_interval`) | Unsigned | `0` or `[100, 2000]`, default `530` | Blink half-period in ms (`0` disables blinking) |
| `thickness` (alias `cursor_thickness`) | Integer | `[1, 4]`, default `2` | Stroke thickness in px for `underline`, `beam`, and `hollow` cursors |
| `trail` (alias `cursor_trail`) | Unsigned | `[0, 1000]`, default `0` | Kitty-style animated cursor trail decay in ms (`0` disables) |
| `trail_threshold` (alias `cursor_trail_threshold`) | Integer | `[1, 20]`, default `2` | Minimum Manhattan cell jump distance before starting a cursor trail |

### `[keybindings]`

Override any multiplexer shortcut cleanly under `[keybindings]` (alias `[keys]`):

- Format: `action = combo[, combo2, ...]`, e.g. `new_tab = ctrl+t`, `split_v = ctrl+l`, `next_tab = ctrl+tab, alt+right`.
- Unbinding: set an action to `none`, `disabled`, or `unbind` (e.g. `paste = none`).
- Modifiers: `ctrl` (`control`), `shift`, `alt` (`mod1`/`meta`), `super` (`logo`/`mod4`/`win`).
- Key names: any XKB keysym name (case-insensitive) plus aliases `pgup`/`pgdn`, `up`/`down`/`left`/`right`, `esc`, `enter`, `bs`, `del`, `ins`, `space`, `plus` (`+`), `minus` (`-`), `equal` (`=`), `backslash` (`\`), `bar` (`|`), `slash` (`/`).
- Shifted punctuation equivalence: combinations with `shift` match both shifted and unshifted symbol pairs (for example `ctrl+shift+\` also matches XKB `ctrl+shift+|`).
- Note: Setting an action in `[keybindings]` replaces all compiled default bindings for that action; `Ctrl+Alt+F1..F12` VT switching is always kept active.
- Actions: `new_tab`, `close_pane`, `close_tab`, `next_tab`, `prev_tab`, `tab_1`..`tab_9`, `split_v`, `split_h`, `focus_left`, `focus_right`, `focus_up`, `focus_down`, `resize_left`, `resize_right`, `resize_up`, `resize_down`, `zoom_in`, `zoom_out`, `zoom_reset`, `scroll_up` (`scroll_page_up`), `scroll_down` (`scroll_page_down`), `scroll_line_up`, `scroll_line_down`, `scroll_top`, `scroll_bottom`, `prompt_prev`, `prompt_next`, `copy_mode`, `copy_yank` (`copy`), `paste`.

## Shell Integration (`fish`, `zsh`, `bash`)

`opalterm` injects `OPALTERM_SHELL_INTEGRATION`, `OPALTERM_INSTALLATION_DIR`, and `XDG_DATA_DIRS` (which auto-loads `fish/vendor_conf.d/opalterm-shell-integration.fish` with zero manual edits) providing:
- `OSC 7` working directory reporting for `working_dir = active`
- `OSC 133` prompt markers (`Alt+Up`/`Alt+Down` prompt jumping) and automatic `[cursor] shape` restoration after TUI programs exit
- Dynamic terminal titles (`OSC 2`), unless `no-title` or `disabled` is configured

For `zsh` or `bash`, optionally source the shipped integration helper:
```sh
[ -n "$OPALTERM_INSTALLATION_DIR" ] && source "$OPALTERM_INSTALLATION_DIR/shell-integration/zsh/opalterm-integration.zsh"
# or for bash:
[ -n "$OPALTERM_INSTALLATION_DIR" ] && source "$OPALTERM_INSTALLATION_DIR/shell-integration/bash/opalterm-integration.bash"
```

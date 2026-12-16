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

# Live VM & Hardware Verification Guide

This playbook verifies `opalterm` end-to-end inside a Linux VM (QEMU/KVM with `virtio-gpu` or `bochs-drm`) or on bare-metal TTYs after passing headless `make test`.

## 1. VM & Dependency Prerequisites

Boot a Linux VM with a KMS DRM device (`/dev/dri/card0`) and either `systemd-logind` or `seatd`:

```sh
# Inside the VM:
make check
sudo make install
```

Ensure the VM user has a seat session (e.g. log in directly on TTY1/TTY2 rather than SSH, or start `seatd` and join the `seat` / `video` / `input` groups as required by your distro).

Create an optional test config at `~/.config/opalterm/config` from `/etc/opalterm/config.example` (set e.g. `dpms_timeout = 15` when testing idle blanking).

## 2. Launch on TTY & Basic Sanity

Switch to a spare TTY (`Ctrl+Alt+F2`), log in as your normal user, and launch rootless:

```sh
opalterm
```

Verify:
- Nord tab bar (`[1]`), clean prompt, crisp Fontconfig font, no kernel/BIOS cursor artifacts overlapping the framebuffer.
- Colors, bold, italic, underline (`single`/`double`/`curly` in `nvim` or `printf '\e[1;3;4:3mStyled\e[0m\n'`), wide CJK/Nerd Font glyphs, and interactive TUI apps (`nvim`, `htop`, `zsh`/`fish`) have zero input/DSR stalls.

## 3. Stress & Fault-Injection Checklist

Run each scenario inside the live `opalterm` session:

1. **Flood & Binary Fuzz (`yes` + `/dev/urandom`)**:
   ```sh
   timeout 3 yes "opalterm scrollback stress test line"
   head -c 65536 /dev/urandom
   printf '\033c'
   ```
   Confirm sustained throughput without dropped keybinds, VTerm crashes, or display corruption; then press `Shift+PgUp` / `Shift+PgDn` and `Ctrl+Shift+Space` (`v`, arrows, `y`, `Ctrl+Shift+V`) to verify scrollback and copy/paste.

2. **100 Tab / Nested Split Cycle (IPC Stress)**:
   ```sh
   for i in $(seq 1 100); do opalterm --new-tab && opalterm --close; done
   opalterm --split-v && opalterm --split-h
   opalterm --resize-left && opalterm --resize-right
   ```
   Confirm tab count returns cleanly to 1 and multi-pane split dividers + inactive dimming behave properly.

3. **Rapid VT Switching**:
   Press `Ctrl+Alt+F1` -> `Ctrl+Alt+F2` rapidly 10+ times. Confirm `opalterm` cleanly releases master/evdev on switch-away and restores modeset + full redraw on switch-back without stuck modifiers.

4. **`--run-gui` Compositor Handoff**:
   ```sh
   opalterm --run-gui weston    # or foot / sway / cage
   ```
   Confirm the Wayland/X session takes the display cleanly and exiting it automatically returns to the preserved `opalterm` panes within ~50-150ms.

5. **Monitor Hotplug Reflow (QEMU `virtio-gpu` / `virsh`)**:
   Resize the QEMU display window or attach/change output mode via DRM. Confirm udev triggers `drm_reprobe()`, `Renderer` resizes framebuffers, and all panes receive `TIOCSWINSZ`.

6. **USB Keyboard Unplug / Replug**:
   In QEMU monitor (`device_del` / `device_add usb-kbd`) or on bare metal, unplug and replug the keyboard. Confirm typing immediately resumes without restarting `opalterm`.

7. **Idle DPMS Blanking**:
   Set `dpms_timeout = 10` in `~/.config/opalterm/config`, leave idle for 10 seconds to observe DPMS power-off, then press any key (e.g. `Shift` or `Enter`) to confirm the display wakes cleanly and the wake keypress is swallowed safely.

8. **Mouse / Pointer, Wheel Scrollback, Search & Custom `[keybindings]`**:
   - Move mouse / VM tablet and confirm smooth I-beam cursor (plus auto-hide on keypress or after 15s idle).
   - Run `seq 1 200`, scroll up/down with the mouse wheel, `Shift+Up`/`Shift+Down`, and `Shift+Home`/`Shift+End`, confirming the 3px Nord Frost scrollbar thumb moves accurately without tearing.
   - Drag-select or double-click a word, then middle-click or `Ctrl+Shift+V` to paste; click tabs in the header bar or use `Alt+1..9` to switch tabs, and click split panes to focus or hover-scroll an unfocused split.
   - Open `nvim` with `:set mouse=a` and confirm clicks/scroll reach Neovim while `Shift+wheel` forces local scrollback.
   - Enter copy mode (`Ctrl+Shift+Space`), press `/`, type a search string, press `Enter`, and cycle matches with `n` / `Shift+N`.
   - Test `[keybindings]` overrides (e.g. `new_tab = ctrl+t`, `split_v = ctrl+l`) in `~/.config/opalterm/config`.

9. **Inline Sixel Graphics, Cursor Shapes, Blink & Trail**:
   - Render Sixel images directly in `opalterm` (`fastfetch --logo-type sixel`, `chafa -f sixel <img.png>`, `img2sixel`, `lsix`, or `yazi`), verify clipping inside split panes, scrollback upward shift (`Shift+PgUp` / wheel), and clearing on `clear`.
   - Test `[cursor]` options (`shape = beam` / `hollow` / `underline` / `block`, `blink = true`, `blink_interval = 530`, `thickness = 2`, `trail = 180`), and confirm middle-tab close (`4` out of `6`) closes the focused tab rather than the last tab.

10. **Default `$HOME` CWD, Configured Shell & Shell Integration**:
    - Launch `opalterm` from any subdirectory (e.g. `~/GitTest/opalterm`) and open new tabs/splits: confirm each new shell starts in `$HOME` (or `working_dir = active` follows `OSC 7` directory changes across commands).
    - With `shell = /usr/bin/fish` and `shell_integration = enabled`, confirm `env | grep OPALTERM` shows `OPALTERM_SHELL_INTEGRATION`, `Alt+Up`/`Alt+Down` jumps between command prompts, and exiting `nvim` restores your configured cursor shape (`block`/`hollow`/`beam`/`underline`).

## 4. Inspect Runtime Logs

```sh
cat "$XDG_RUNTIME_DIR/opalterm/opalterm.log"
```

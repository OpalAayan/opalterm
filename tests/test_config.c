#include "core/config.h"

#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

int main(void) {
  char dir[] = "/tmp/opalterm_cfg_XXXXXX";
  assert(mkdtemp(dir) != NULL);

  char cfg_path[256];
  snprintf(cfg_path, sizeof(cfg_path), "%s/config", dir);

  /* Missing file keeps defaults and returns 0 in config_load_default */
  AppConfig cfg = app_config_defaults();
  assert(config_load_file(&cfg, cfg_path) == -ENOENT);
  assert(config_load_default(&cfg, dir, getuid()) == 0);
  assert(cfg.font_size == 20);
  assert(cfg.scrollback_lines == 10000);
  assert(cfg.dpms_timeout_sec == 300);

  /* Valid INI file with sections, comments, quotes, #RRGGBB and 0xRRGGBB */
  FILE *f = fopen(cfg_path, "w");
  assert(f != NULL);
  fprintf(f,
          "# Test config\n"
          "[font]\n"
          "family = \"DejaVu Sans Mono\" ; inline comment\n"
          "size = 16\n"
          "\n"
          "[terminal]\n"
          "padding_x = 16\n"
          "padding_y = 14\n"
          "line_spacing = 4\n"
          "scrollback_lines = 25000\n"
          "dpms_timeout = 120\n"
          "\n"
          "[colors]\n"
          "background = #1a1b26\n"
          "foreground = 0xc0caf5\n"
          "cursor_bg = 0x00ff9e64\n"
          "selection_bg = #33467c\n"
          "tabbar_active = #7aa2f7\n"
          "border_color = #565f89\n");
  fclose(f);

  cfg = app_config_defaults();
  assert(config_load_file(&cfg, cfg_path) == 0);
  assert(strcmp(cfg.font_family, "DejaVu Sans Mono") == 0);
  assert(cfg.font_size == 16);
  assert(cfg.padding_x == 16 && cfg.padding_y == 14 && cfg.line_spacing == 4);
  assert(cfg.scrollback_lines == 25000);
  assert(cfg.dpms_timeout_sec == 120);
  assert(cfg.default_bg == 0x001a1b26U);
  assert(cfg.default_fg == 0x00c0caf5U);
  assert(cfg.cursor_bg == 0x00ff9e64U);
  assert(cfg.selection_bg == 0x0033467cU);
  assert(cfg.tabbar_active == 0x007aa2f7U);
  assert(cfg.border_color == 0x00565f89U);

  /* [mouse], [cursor], and [keybindings] parsing + clamping */
  f = fopen(cfg_path, "w");
  assert(f != NULL);
  fprintf(f,
          "[mouse]\n"
          "enabled = false\n"
          "natural_scrolling = yes\n"
          "scroll_lines = 99\n"
          "[terminal]\n"
          "shell = /usr/bin/fish\n"
          "working_dir = active\n"
          "shell_integration = no-cursor\n"
          "[cursor]\n"
          "shape = hollow\n"
          "blink = true\n"
          "blink_interval = 450\n"
          "thickness = 3\n"
          "trail = 180\n"
          "trail_threshold = 4\n"
          "[keybindings]\n"
          "new_tab = ctrl+t\n"
          "split_v = ctrl+l\n"
          "paste = none\n");
  fclose(f);
  cfg = app_config_defaults();
  assert(config_load_file(&cfg, cfg_path) == 0);
  assert(!cfg.mouse_enabled);
  assert(cfg.natural_scrolling);
  assert(cfg.mouse_scroll_lines == 20);
  assert(strcmp(cfg.shell, "/usr/bin/fish") == 0);
  assert(strcmp(cfg.working_dir, "active") == 0);
  assert(strcmp(cfg.shell_integration, "no-cursor") == 0);
  assert(cfg.cursor_shape == CURSOR_SHAPE_HOLLOW);
  assert(cfg.cursor_blink);
  assert(cfg.cursor_blink_ms == 450U);
  assert(cfg.cursor_thickness == 3);
  assert(cfg.cursor_trail_ms == 180U);
  assert(cfg.cursor_trail_threshold == 4);
  int param = 0;
  InputKeyEvent kev = {.keysym = XKB_KEY_t, .mods = INPUT_MOD_CTRL};
  assert(keymap_match_table(&cfg.keybinds, &kev, &param) == KEY_ACTION_NEW_TAB);
  kev = (InputKeyEvent){.keysym = XKB_KEY_l, .mods = INPUT_MOD_CTRL};
  assert(keymap_match_table(&cfg.keybinds, &kev, &param) == KEY_ACTION_SPLIT_V);
  kev = (InputKeyEvent){.keysym = XKB_KEY_V,
                        .mods = INPUT_MOD_CTRL | INPUT_MOD_SHIFT};
  assert(keymap_match_table(&cfg.keybinds, &kev, &param) == KEY_ACTION_NONE);

  /* Clamping check */
  f = fopen(cfg_path, "w");
  assert(f != NULL);
  fprintf(f,
          "[font]\nsize = 999\n"
          "[terminal]\nscrollback = 5\ndpms_timeout = 999999\n");
  fclose(f);
  cfg = app_config_defaults();
  assert(config_load_file(&cfg, cfg_path) == 0);
  assert(cfg.font_size == 72);
  assert(cfg.scrollback_lines == 100);
  assert(cfg.dpms_timeout_sec == 86400);

  /* Symlink rejection (O_NOFOLLOW -> ELOOP) */
  char sym_path[256];
  snprintf(sym_path, sizeof(sym_path), "%s/sym_config", dir);
  assert(symlink(cfg_path, sym_path) == 0);
  assert(config_load_file(&cfg, sym_path) == -ELOOP);

  /* Oversized file rejection (> 64 KiB -> EFBIG) */
  char big_path[256];
  snprintf(big_path, sizeof(big_path), "%s/big_config", dir);
  f = fopen(big_path, "w");
  assert(f != NULL);
  for (int i = 0; i < 7000; i++)
    fprintf(f, "# padding comment 1234567890\n");
  fclose(f);
  assert(config_load_file(&cfg, big_path) == -EFBIG);

  unlink(big_path);
  unlink(sym_path);
  unlink(cfg_path);

  /* config.ini discovery via config_load_default (~/.config/opalterm/config.ini) */
  char home_cfg_dir[320];
  char home_dotcfg[280];
  snprintf(home_dotcfg, sizeof(home_dotcfg), "%s/.config", dir);
  snprintf(home_cfg_dir, sizeof(home_cfg_dir), "%s/.config/opalterm", dir);
  assert(mkdir(home_dotcfg, 0700) == 0);
  assert(mkdir(home_cfg_dir, 0700) == 0);
  char ini_path[360];
  snprintf(ini_path, sizeof(ini_path), "%s/config.ini", home_cfg_dir);
  f = fopen(ini_path, "w");
  assert(f != NULL);
  fprintf(f, "[font]\nsize = 24\n");
  fclose(f);
  unsetenv("XDG_CONFIG_HOME");
  cfg = app_config_defaults();
  assert(config_load_default(&cfg, dir, getuid()) == 0);
  assert(cfg.font_size == 24);
  unlink(ini_path);
  rmdir(home_cfg_dir);
  rmdir(home_dotcfg);
  rmdir(dir);

  printf("test_config: PASS\n");
  return 0;
}

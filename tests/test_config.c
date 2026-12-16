#include "core/config.h"

#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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
          "scrollback_lines = 25000\n"
          "dpms_timeout = 120\n"
          "\n"
          "[colors]\n"
          "background = #1a1b26\n"
          "foreground = 0xc0caf5\n"
          "cursor_bg = 0x00ff9e64\n"
          "selection_bg = #33467c\n"
          "tabbar_active = #7aa2f7\n");
  fclose(f);

  cfg = app_config_defaults();
  assert(config_load_file(&cfg, cfg_path) == 0);
  assert(strcmp(cfg.font_family, "DejaVu Sans Mono") == 0);
  assert(cfg.font_size == 16);
  assert(cfg.scrollback_lines == 25000);
  assert(cfg.dpms_timeout_sec == 120);
  assert(cfg.default_bg == 0x001a1b26U);
  assert(cfg.default_fg == 0x00c0caf5U);
  assert(cfg.cursor_bg == 0x00ff9e64U);
  assert(cfg.selection_bg == 0x0033467cU);
  assert(cfg.tabbar_active == 0x007aa2f7U);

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
  rmdir(dir);

  printf("test_config: PASS\n");
  return 0;
}

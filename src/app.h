#ifndef OPALTERM_APP_H
#define OPALTERM_APP_H

#include "input/keymap.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum {
  CURSOR_SHAPE_BLOCK = 1,
  CURSOR_SHAPE_UNDERLINE = 2,
  CURSOR_SHAPE_BEAM = 3,
  CURSOR_SHAPE_HOLLOW = 4,
} CursorShape;

typedef struct {
  int font_size;
  const char *font_family;
  char font_family_buf[128];
  int padding_x;
  int padding_y;
  int line_spacing;
  size_t scrollback_lines;
  unsigned int dpms_timeout_sec;
  bool mouse_enabled;
  bool natural_scrolling;
  int mouse_scroll_lines;
  int cursor_shape;
  bool cursor_blink;
  unsigned int cursor_blink_ms;
  int cursor_thickness;
  unsigned int cursor_trail_ms;
  int cursor_trail_threshold;
  char shell[256];
  char working_dir[256];
  char shell_integration[64];
  uint32_t default_bg;
  uint32_t default_fg;
  uint32_t cursor_bg;
  uint32_t cursor_fg;
  uint32_t selection_bg;
  uint32_t selection_fg;
  uint32_t tabbar_bg;
  uint32_t tabbar_fg;
  uint32_t tabbar_active;
  uint32_t tabbar_active_bg;
  uint32_t border_color;
  KeyBindTable keybinds;
} AppConfig;

typedef struct {
  int tabbar_h;
  int tab_text_y;
  int work_x;
  int work_y;
  int grid_cols;
  int grid_rows;
} TermMetrics;

static inline AppConfig app_config_defaults(void) {
  AppConfig cfg = {
      .font_size = 20,
      .font_family = "FiraCode Nerd Font Mono",
      .font_family_buf = "FiraCode Nerd Font Mono",
      .padding_x = 12,
      .padding_y = 10,
      .line_spacing = 2,
      .scrollback_lines = 10000,
      .dpms_timeout_sec = 300,
      .mouse_enabled = true,
      .natural_scrolling = false,
      .mouse_scroll_lines = 3,
      .cursor_shape = CURSOR_SHAPE_BLOCK,
      .cursor_blink = true,
      .cursor_blink_ms = 530,
      .cursor_thickness = 2,
      .cursor_trail_ms = 0,
      .cursor_trail_threshold = 2,
      .shell = "",
      .working_dir = "home",
      .shell_integration = "enabled",
      .default_bg = 0x002E3440,
      .default_fg = 0x00D8DEE9,
      .cursor_bg = 0x00D8DEE9,
      .cursor_fg = 0x002E3440,
      .selection_bg = 0x004C566A,
      .selection_fg = 0x00ECEFF4,
      .tabbar_bg = 0x00242933,
      .tabbar_fg = 0x00D8DEE9,
      .tabbar_active = 0x0088C0D0,
      .tabbar_active_bg = 0x003B4252,
      .border_color = 0x00434C5E,
  };
  keymap_table_defaults(&cfg.keybinds);
  return cfg;
}

static inline TermMetrics app_compute_metrics(uint32_t screen_w,
                                                uint32_t screen_h,
                                                int cell_w, int cell_h,
                                                const AppConfig *cfg) {
  TermMetrics m = {0};
  if (cell_w <= 0)
    cell_w = 8;
  if (cell_h <= 0)
    cell_h = 16;

  int pad_x = cfg ? cfg->padding_x : 12;
  int pad_y = cfg ? cfg->padding_y : 10;
  if (pad_x < 0)
    pad_x = 0;
  if (pad_y < 0)
    pad_y = 0;

  int tab_pad_y = 6;
  int tabbar_h = cell_h + tab_pad_y * 2 + 1;
  if (tabbar_h > (int)screen_h / 3) {
    tab_pad_y = 0;
    tabbar_h = cell_h;
  }

  int min_w = cell_w * 4;
  if ((int)screen_w - pad_x * 2 < min_w) {
    pad_x = ((int)screen_w - min_w) / 2;
    if (pad_x < 0)
      pad_x = 0;
  }

  int rem_h = (int)screen_h - tabbar_h;
  int min_h = cell_h * 4;
  if (rem_h - pad_y * 2 < min_h) {
    pad_y = (rem_h - min_h) / 2;
    if (pad_y < 0)
      pad_y = 0;
  }

  int avail_w = (int)screen_w - pad_x * 2;
  int avail_h = rem_h - pad_y * 2;
  int cols = avail_w / cell_w;
  int rows = avail_h / cell_h;
  if (cols < 1)
    cols = 1;
  if (rows < 1)
    rows = 1;

  m.tabbar_h = tabbar_h;
  m.tab_text_y = tab_pad_y;
  m.work_x = pad_x + (avail_w - cols * cell_w) / 2;
  m.work_y = tabbar_h + pad_y + (avail_h - rows * cell_h) / 2;
  m.grid_cols = cols;
  m.grid_rows = rows;
  return m;
}

#endif /* OPALTERM_APP_H */

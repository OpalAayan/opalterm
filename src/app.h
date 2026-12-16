#ifndef OPALTERM_APP_H
#define OPALTERM_APP_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
  int font_size;
  const char *font_family;
  char font_family_buf[128];
  size_t scrollback_lines;
  unsigned int dpms_timeout_sec;
  uint32_t default_bg;
  uint32_t default_fg;
  uint32_t cursor_bg;
  uint32_t cursor_fg;
  uint32_t selection_bg;
  uint32_t selection_fg;
  uint32_t tabbar_bg;
  uint32_t tabbar_fg;
  uint32_t tabbar_active;
} AppConfig;

static inline AppConfig app_config_defaults(void) {
  AppConfig cfg = {
      .font_size = 20,
      .font_family = "monospace",
      .font_family_buf = "monospace",
      .scrollback_lines = 10000,
      .dpms_timeout_sec = 300,
      .default_bg = 0x002E3440,
      .default_fg = 0x00D8DEE9,
      .cursor_bg = 0x00D8DEE9,
      .cursor_fg = 0x002E3440,
      .selection_bg = 0x004C566A,
      .selection_fg = 0x00ECEFF4,
      .tabbar_bg = 0x003B4252,
      .tabbar_fg = 0x00D8DEE9,
      .tabbar_active = 0x0088C0D0,
  };
  return cfg;
}

#endif /* OPALTERM_APP_H */

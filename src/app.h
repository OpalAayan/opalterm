#ifndef OPALTERM_APP_H
#define OPALTERM_APP_H

#include <stdint.h>

typedef struct {
  int font_size;
  uint32_t default_bg;
  uint32_t default_fg;
  uint32_t cursor_bg;
  uint32_t cursor_fg;
  uint32_t tabbar_bg;
  uint32_t tabbar_fg;
  uint32_t tabbar_active;
} AppConfig;

static inline AppConfig app_config_defaults(void) {
  AppConfig cfg = {
      .font_size = 20,
      .default_bg = 0x002E3440,
      .default_fg = 0x00D8DEE9,
      .cursor_bg = 0x00D8DEE9,
      .cursor_fg = 0x002E3440,
      .tabbar_bg = 0x003B4252,
      .tabbar_fg = 0x00D8DEE9,
      .tabbar_active = 0x0088C0D0,
  };
  return cfg;
}

#endif /* OPALTERM_APP_H */

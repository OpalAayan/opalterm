#define _POSIX_C_SOURCE 200809L
#include "core/config.h"

#include "core/log.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#define CONFIG_MAX_BYTES 65536U

static char *trim_ws(char *s) {
  while (*s && isspace((unsigned char)*s))
    s++;
  size_t n = strlen(s);
  while (n > 0 && isspace((unsigned char)s[n - 1U]))
    s[--n] = '\0';
  return s;
}

static void strip_quotes(char *s) {
  size_t n = strlen(s);
  if (n >= 2U && ((s[0] == '"' && s[n - 1U] == '"') ||
                   (s[0] == '\'' && s[n - 1U] == '\''))) {
    memmove(s, s + 1, n - 2U);
    s[n - 2U] = '\0';
  }
}

static void strip_inline_comment(char *s) {
  bool in_dq = false;
  bool in_sq = false;
  for (size_t i = 0; s[i] != '\0'; i++) {
    if (s[i] == '"' && !in_sq) {
      in_dq = !in_dq;
    } else if (s[i] == '\'' && !in_dq) {
      in_sq = !in_sq;
    } else if (!in_dq && !in_sq) {
      if (s[i] == ';') {
        s[i] = '\0';
        break;
      }
      if (s[i] == '#' && (i == 0 || isspace((unsigned char)s[i - 1U]))) {
        s[i] = '\0';
        break;
      }
    }
  }
}

static void strip_val_comment(char *val) {
  bool in_dq = false;
  bool in_sq = false;
  for (size_t i = 0; val[i] != '\0'; i++) {
    if (val[i] == '"' && !in_sq) {
      in_dq = !in_dq;
    } else if (val[i] == '\'' && !in_dq) {
      in_sq = !in_sq;
    } else if (!in_dq && !in_sq) {
      if (val[i] == ';' ||
          (val[i] == '#' && i > 0 && isspace((unsigned char)val[i - 1U]))) {
        val[i] = '\0';
        break;
      }
    }
  }
}

static bool parse_hex_color(const char *val, uint32_t *out) {
  const char *p = val;
  if (p[0] == '#') {
    p++;
    if (strlen(p) != 6U)
      return false;
  } else if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
    p += 2;
    size_t len = strlen(p);
    if (len != 6U && len != 8U)
      return false;
  } else {
    return false;
  }

  for (size_t i = 0; p[i] != '\0'; i++) {
    if (!isxdigit((unsigned char)p[i]))
      return false;
  }

  errno = 0;
  char *end = NULL;
  unsigned long parsed = strtoul(p, &end, 16);
  if (errno != 0 || !end || *end != '\0')
    return false;
  *out = (uint32_t)(parsed & 0x00FFFFFFUL);
  return true;
}

static bool parse_uint_range(const char *val, unsigned long min_v,
                             unsigned long max_v, unsigned long *out) {
  if (!val || !isdigit((unsigned char)val[0]))
    return false;
  errno = 0;
  char *end = NULL;
  unsigned long v = strtoul(val, &end, 10);
  if (errno != 0 || !end || *end != '\0')
    return false;
  if (v < min_v)
    v = min_v;
  if (v > max_v)
    v = max_v;
  *out = v;
  return true;
}

static bool parse_bool_val(const char *val, bool *out) {
  if (!val || !out)
    return false;
  if (strcasecmp(val, "true") == 0 || strcasecmp(val, "yes") == 0 ||
      strcasecmp(val, "on") == 0 || strcmp(val, "1") == 0) {
    *out = true;
    return true;
  }
  if (strcasecmp(val, "false") == 0 || strcasecmp(val, "no") == 0 ||
      strcasecmp(val, "off") == 0 || strcmp(val, "0") == 0) {
    *out = false;
    return true;
  }
  return false;
}

static void apply_kv(AppConfig *cfg, const char *section, const char *key,
                     char *val, int line_no) {
  bool sec_empty = (section[0] == '\0');
  bool sec_font = (strcmp(section, "font") == 0);
  bool sec_term = (strcmp(section, "terminal") == 0);
  bool sec_colors = (strcmp(section, "colors") == 0);
  bool sec_mouse = (strcmp(section, "mouse") == 0);
  bool sec_cursor = (strcmp(section, "cursor") == 0);
  bool sec_keys =
      (strcmp(section, "keybindings") == 0 || strcmp(section, "keys") == 0);

  if ((sec_font && strcmp(key, "family") == 0) ||
      ((sec_font || sec_empty) && strcmp(key, "font_family") == 0)) {
    strip_quotes(val);
    if (val[0]) {
      snprintf(cfg->font_family_buf, sizeof(cfg->font_family_buf), "%s", val);
      cfg->font_family = cfg->font_family_buf;
    }
    return;
  }

  if ((sec_font && strcmp(key, "size") == 0) ||
      ((sec_font || sec_empty) && strcmp(key, "font_size") == 0)) {
    unsigned long v = 0;
    if (parse_uint_range(val, 8UL, 72UL, &v))
      cfg->font_size = (int)v;
    else
      LOG_WARN("config line %d: invalid font size '%s'\n", line_no, val);
    return;
  }

  if ((sec_term || sec_empty) &&
      (strcmp(key, "scrollback_lines") == 0 || strcmp(key, "scrollback") == 0)) {
    unsigned long v = 0;
    if (parse_uint_range(val, 100UL, 100000UL, &v))
      cfg->scrollback_lines = (size_t)v;
    else
      LOG_WARN("config line %d: invalid scrollback '%s'\n", line_no, val);
    return;
  }

  if ((sec_term || sec_empty) &&
      (strcmp(key, "dpms_timeout") == 0 ||
       strcmp(key, "dpms_timeout_sec") == 0)) {
    unsigned long v = 0;
    if (parse_uint_range(val, 0UL, 86400UL, &v))
      cfg->dpms_timeout_sec = (unsigned int)v;
    else
      LOG_WARN("config line %d: invalid dpms_timeout '%s'\n", line_no, val);
    return;
  }

  if ((sec_term || sec_empty) && strcmp(key, "padding_x") == 0) {
    unsigned long v = 0;
    if (parse_uint_range(val, 0UL, 64UL, &v))
      cfg->padding_x = (int)v;
    else
      LOG_WARN("config line %d: invalid padding_x '%s'\n", line_no, val);
    return;
  }

  if ((sec_term || sec_empty) && strcmp(key, "padding_y") == 0) {
    unsigned long v = 0;
    if (parse_uint_range(val, 0UL, 64UL, &v))
      cfg->padding_y = (int)v;
    else
      LOG_WARN("config line %d: invalid padding_y '%s'\n", line_no, val);
    return;
  }

  if ((sec_term || sec_empty || sec_font) &&
      strcmp(key, "line_spacing") == 0) {
    unsigned long v = 0;
    if (parse_uint_range(val, 0UL, 16UL, &v))
      cfg->line_spacing = (int)v;
    else
      LOG_WARN("config line %d: invalid line_spacing '%s'\n", line_no, val);
    return;
  }

  if ((sec_term || sec_empty) && strcmp(key, "shell") == 0) {
    strip_quotes(val);
    if (val[0] == '\0' || strcasecmp(val, "auto") == 0)
      cfg->shell[0] = '\0';
    else
      snprintf(cfg->shell, sizeof(cfg->shell), "%s", val);
    return;
  }

  if ((sec_term || sec_empty) &&
      (strcmp(key, "working_dir") == 0 || strcmp(key, "cwd") == 0)) {
    strip_quotes(val);
    if (strcasecmp(val, "home") == 0 || strcmp(val, "~") == 0) {
      snprintf(cfg->working_dir, sizeof(cfg->working_dir), "home");
    } else if (strcasecmp(val, "active") == 0 ||
               strcasecmp(val, "inherit") == 0) {
      snprintf(cfg->working_dir, sizeof(cfg->working_dir), "active");
    } else if (val[0] == '/') {
      snprintf(cfg->working_dir, sizeof(cfg->working_dir), "%s", val);
    } else {
      LOG_WARN("config line %d: invalid working_dir '%s'\n", line_no, val);
    }
    return;
  }

  if ((sec_term || sec_empty) && strcmp(key, "shell_integration") == 0) {
    strip_quotes(val);
    for (size_t i = 0; val[i]; i++)
      val[i] = (char)tolower((unsigned char)val[i]);
    if (val[0] == '\0')
      snprintf(cfg->shell_integration, sizeof(cfg->shell_integration),
               "enabled");
    else
      snprintf(cfg->shell_integration, sizeof(cfg->shell_integration), "%s",
               val);
    return;
  }

  if (sec_colors || sec_empty) {
    uint32_t *target = NULL;
    if (strcmp(key, "background") == 0 || strcmp(key, "default_bg") == 0)
      target = &cfg->default_bg;
    else if (strcmp(key, "foreground") == 0 || strcmp(key, "default_fg") == 0)
      target = &cfg->default_fg;
    else if (strcmp(key, "cursor_bg") == 0)
      target = &cfg->cursor_bg;
    else if (strcmp(key, "cursor_fg") == 0)
      target = &cfg->cursor_fg;
    else if (strcmp(key, "selection_bg") == 0)
      target = &cfg->selection_bg;
    else if (strcmp(key, "selection_fg") == 0)
      target = &cfg->selection_fg;
    else if (strcmp(key, "tabbar_bg") == 0)
      target = &cfg->tabbar_bg;
    else if (strcmp(key, "tabbar_fg") == 0)
      target = &cfg->tabbar_fg;
    else if (strcmp(key, "tabbar_active") == 0)
      target = &cfg->tabbar_active;
    else if (strcmp(key, "tabbar_active_bg") == 0)
      target = &cfg->tabbar_active_bg;
    else if (strcmp(key, "border_color") == 0)
      target = &cfg->border_color;

    if (target) {
      strip_quotes(val);
      uint32_t col = 0;
      if (parse_hex_color(val, &col))
        *target = col;
      else
        LOG_WARN("config line %d: invalid color '%s' for %s\n", line_no, val,
                 key);
      return;
    }
  }

  if (sec_mouse) {
    if (strcmp(key, "enabled") == 0 || strcmp(key, "mouse_enabled") == 0) {
      strip_quotes(val);
      bool b = false;
      if (parse_bool_val(val, &b))
        cfg->mouse_enabled = b;
      else
        LOG_WARN("config line %d: invalid boolean '%s' for %s\n", line_no, val,
                 key);
      return;
    }
    if (strcmp(key, "natural_scrolling") == 0 ||
        strcmp(key, "natural_scroll") == 0) {
      strip_quotes(val);
      bool b = false;
      if (parse_bool_val(val, &b))
        cfg->natural_scrolling = b;
      else
        LOG_WARN("config line %d: invalid boolean '%s' for %s\n", line_no, val,
                 key);
      return;
    }
    if (strcmp(key, "scroll_lines") == 0 ||
        strcmp(key, "mouse_scroll_lines") == 0) {
      unsigned long v = 0;
      if (parse_uint_range(val, 1UL, 20UL, &v))
        cfg->mouse_scroll_lines = (int)v;
      else
        LOG_WARN("config line %d: invalid scroll_lines '%s'\n", line_no, val);
      return;
    }
  }

  if (sec_cursor || sec_term || sec_empty) {
    if ((sec_cursor && strcmp(key, "shape") == 0) ||
        strcmp(key, "cursor_shape") == 0) {
      strip_quotes(val);
      if (strcasecmp(val, "block") == 0)
        cfg->cursor_shape = CURSOR_SHAPE_BLOCK;
      else if (strcasecmp(val, "underline") == 0 || strcasecmp(val, "under") == 0)
        cfg->cursor_shape = CURSOR_SHAPE_UNDERLINE;
      else if (strcasecmp(val, "beam") == 0 || strcasecmp(val, "bar") == 0 ||
               strcasecmp(val, "ibeam") == 0 || strcasecmp(val, "line") == 0)
        cfg->cursor_shape = CURSOR_SHAPE_BEAM;
      else if (strcasecmp(val, "hollow") == 0 ||
               strcasecmp(val, "outline") == 0 || strcasecmp(val, "box") == 0)
        cfg->cursor_shape = CURSOR_SHAPE_HOLLOW;
      else
        LOG_WARN("config line %d: invalid cursor shape '%s'\n", line_no, val);
      return;
    }
    if ((sec_cursor && strcmp(key, "blink") == 0) ||
        strcmp(key, "cursor_blink") == 0) {
      strip_quotes(val);
      bool b = false;
      if (parse_bool_val(val, &b))
        cfg->cursor_blink = b;
      else
        LOG_WARN("config line %d: invalid boolean '%s' for %s\n", line_no, val,
                 key);
      return;
    }
    if ((sec_cursor && strcmp(key, "blink_interval") == 0) ||
        strcmp(key, "cursor_blink_interval") == 0) {
      unsigned long v = 0;
      if (parse_uint_range(val, 0UL, 2000UL, &v)) {
        if (v == 0UL) {
          cfg->cursor_blink = false;
        } else {
          if (v < 100UL)
            v = 100UL;
          cfg->cursor_blink_ms = (unsigned int)v;
        }
      } else {
        LOG_WARN("config line %d: invalid blink_interval '%s'\n", line_no, val);
      }
      return;
    }
    if ((sec_cursor && strcmp(key, "thickness") == 0) ||
        strcmp(key, "cursor_thickness") == 0) {
      unsigned long v = 0;
      if (parse_uint_range(val, 1UL, 4UL, &v))
        cfg->cursor_thickness = (int)v;
      else
        LOG_WARN("config line %d: invalid thickness '%s'\n", line_no, val);
      return;
    }
    if ((sec_cursor && strcmp(key, "trail") == 0) ||
        strcmp(key, "cursor_trail") == 0) {
      unsigned long v = 0;
      if (parse_uint_range(val, 0UL, 1000UL, &v))
        cfg->cursor_trail_ms = (unsigned int)v;
      else
        LOG_WARN("config line %d: invalid cursor trail '%s'\n", line_no, val);
      return;
    }
    if ((sec_cursor && strcmp(key, "trail_threshold") == 0) ||
        strcmp(key, "cursor_trail_threshold") == 0) {
      unsigned long v = 0;
      if (parse_uint_range(val, 1UL, 20UL, &v))
        cfg->cursor_trail_threshold = (int)v;
      else
        LOG_WARN("config line %d: invalid trail_threshold '%s'\n", line_no,
                 val);
      return;
    }
  }

  if (sec_keys) {
    KeyAction action = KEY_ACTION_NONE;
    int param = 0;
    if (!keymap_action_from_name(key, &action, &param)) {
      LOG_WARN("config line %d: unknown keybinding action '%s'\n", line_no,
               key);
      return;
    }
    strip_quotes(val);
    if (keymap_table_override(&cfg->keybinds, action, param, val) < 0) {
      LOG_WARN("config line %d: invalid keybinding '%s' for %s\n", line_no, val,
               key);
    }
    return;
  }

  LOG_WARN("config line %d: unknown setting [%s] %s\n", line_no, section, key);
}

int config_load_file(AppConfig *cfg, const char *path) {
  if (!cfg || !path || !path[0])
    return -EINVAL;

  int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0)
    return -errno;

  struct stat st;
  if (fstat(fd, &st) < 0) {
    int err = -errno;
    close(fd);
    return err;
  }
  if (!S_ISREG(st.st_mode)) {
    close(fd);
    return -EINVAL;
  }
  if (st.st_size < 0 || (uint64_t)st.st_size > CONFIG_MAX_BYTES) {
    close(fd);
    return -EFBIG;
  }

  FILE *fp = fdopen(fd, "r");
  if (!fp) {
    int err = -errno;
    close(fd);
    return err;
  }

  char section[64] = "";
  char line[512];
  int line_no = 0;

  while (fgets(line, sizeof(line), fp) != NULL) {
    line_no++;
    char *p = trim_ws(line);
    if (*p == '\0' || *p == '#' || *p == ';')
      continue;

    if (p[0] == '[') {
      strip_inline_comment(p);
      p = trim_ws(p);
      char *end = strchr(p + 1, ']');
      if (!end || trim_ws(end + 1)[0] != '\0') {
        LOG_WARN("config line %d: malformed section header\n", line_no);
        continue;
      }
      *end = '\0';
      char *sec = trim_ws(p + 1);
      for (size_t i = 0; sec[i]; i++)
        sec[i] = (char)tolower((unsigned char)sec[i]);
      snprintf(section, sizeof(section), "%s", sec);
      continue;
    }

    char *eq = strchr(p, '=');
    if (!eq) {
      LOG_WARN("config line %d: expected key = value\n", line_no);
      continue;
    }

    *eq = '\0';
    char *key = trim_ws(p);
    char *val = trim_ws(eq + 1);
    strip_val_comment(val);
    val = trim_ws(val);
    for (size_t i = 0; key[i]; i++)
      key[i] = (char)tolower((unsigned char)key[i]);

    apply_kv(cfg, section, key, val, line_no);
  }

  fclose(fp);
  LOG_INFO("Loaded config: %s\n", path);
  return 0;
}

static bool try_load_pair(AppConfig *cfg, const char *dir, const char *sub) {
  static const char *names[] = {"config", "config.ini"};
  char path[512];
  for (size_t i = 0; i < 2U; i++) {
    int n = snprintf(path, sizeof(path), "%s%s/%s", dir, sub, names[i]);
    if (n > 0 && (size_t)n < sizeof(path) &&
        config_load_file(cfg, path) == 0) {
      return true;
    }
  }
  return false;
}

int config_load_default(AppConfig *cfg, const char *home_dir, uid_t target_uid) {
  if (!cfg)
    return -EINVAL;

  if (getuid() == target_uid) {
    const char *xdg = getenv("XDG_CONFIG_HOME");
    if (xdg && xdg[0] == '/' && try_load_pair(cfg, xdg, "/opalterm"))
      return 0;
  }

  if (home_dir && home_dir[0] == '/' &&
      try_load_pair(cfg, home_dir, "/.config/opalterm")) {
    return 0;
  }

  if (try_load_pair(cfg, "/etc/opalterm", ""))
    return 0;

  return 0;
}

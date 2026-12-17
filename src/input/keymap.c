#include "input/keymap.h"

#include <ctype.h>
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <xkbcommon/xkbcommon-keysyms.h>

bool keymap_is_modifier(xkb_keysym_t sym) {
  switch (sym) {
  case XKB_KEY_Shift_L:
  case XKB_KEY_Shift_R:
  case XKB_KEY_Control_L:
  case XKB_KEY_Control_R:
  case XKB_KEY_Alt_L:
  case XKB_KEY_Alt_R:
  case XKB_KEY_Meta_L:
  case XKB_KEY_Meta_R:
  case XKB_KEY_Super_L:
  case XKB_KEY_Super_R:
  case XKB_KEY_Hyper_L:
  case XKB_KEY_Hyper_R:
  case XKB_KEY_Caps_Lock:
  case XKB_KEY_Shift_Lock:
  case XKB_KEY_Num_Lock:
  case XKB_KEY_Scroll_Lock:
  case XKB_KEY_ISO_Level3_Shift:
  case XKB_KEY_ISO_Level5_Shift:
  case XKB_KEY_Mode_switch:
    return true;
  default:
    return false;
  }
}

static VTermKey map_special_key(xkb_keysym_t sym, VTermModifier *io_mod) {
  if (sym >= XKB_KEY_F1 && sym <= XKB_KEY_F24)
    return (VTermKey)VTERM_KEY_FUNCTION((int)(sym - XKB_KEY_F1 + 1));

  switch (sym) {
  case XKB_KEY_Return:
    return VTERM_KEY_ENTER;
  case XKB_KEY_Tab:
    return VTERM_KEY_TAB;
  case XKB_KEY_ISO_Left_Tab:
    *io_mod = (VTermModifier)(*io_mod | VTERM_MOD_SHIFT);
    return VTERM_KEY_TAB;
  case XKB_KEY_BackSpace:
    return VTERM_KEY_BACKSPACE;
  case XKB_KEY_Escape:
    return VTERM_KEY_ESCAPE;

  case XKB_KEY_Up:
    return VTERM_KEY_UP;
  case XKB_KEY_Down:
    return VTERM_KEY_DOWN;
  case XKB_KEY_Left:
    return VTERM_KEY_LEFT;
  case XKB_KEY_Right:
    return VTERM_KEY_RIGHT;

  case XKB_KEY_Insert:
    return VTERM_KEY_INS;
  case XKB_KEY_Delete:
    return VTERM_KEY_DEL;
  case XKB_KEY_Home:
    return VTERM_KEY_HOME;
  case XKB_KEY_End:
    return VTERM_KEY_END;
  case XKB_KEY_Page_Up:
    return VTERM_KEY_PAGEUP;
  case XKB_KEY_Page_Down:
    return VTERM_KEY_PAGEDOWN;

  case XKB_KEY_KP_0:
    return VTERM_KEY_KP_0;
  case XKB_KEY_KP_1:
    return VTERM_KEY_KP_1;
  case XKB_KEY_KP_2:
    return VTERM_KEY_KP_2;
  case XKB_KEY_KP_3:
    return VTERM_KEY_KP_3;
  case XKB_KEY_KP_4:
    return VTERM_KEY_KP_4;
  case XKB_KEY_KP_5:
    return VTERM_KEY_KP_5;
  case XKB_KEY_KP_6:
    return VTERM_KEY_KP_6;
  case XKB_KEY_KP_7:
    return VTERM_KEY_KP_7;
  case XKB_KEY_KP_8:
    return VTERM_KEY_KP_8;
  case XKB_KEY_KP_9:
    return VTERM_KEY_KP_9;
  case XKB_KEY_KP_Multiply:
    return VTERM_KEY_KP_MULT;
  case XKB_KEY_KP_Add:
    return VTERM_KEY_KP_PLUS;
  case XKB_KEY_KP_Separator:
    return VTERM_KEY_KP_COMMA;
  case XKB_KEY_KP_Subtract:
    return VTERM_KEY_KP_MINUS;
  case XKB_KEY_KP_Decimal:
    return VTERM_KEY_KP_PERIOD;
  case XKB_KEY_KP_Divide:
    return VTERM_KEY_KP_DIVIDE;
  case XKB_KEY_KP_Enter:
    return VTERM_KEY_KP_ENTER;
  case XKB_KEY_KP_Equal:
    return VTERM_KEY_KP_EQUAL;
  default:
    return VTERM_KEY_NONE;
  }
}

static bool ctrl_c0_byte(uint32_t cp, uint8_t *out) {
  if (cp >= 'a' && cp <= 'z') {
    *out = (uint8_t)(cp - 'a' + 1);
    return true;
  }
  if (cp >= 'A' && cp <= 'Z') {
    *out = (uint8_t)(cp - 'A' + 1);
    return true;
  }
  switch (cp) {
  case ' ':
  case '@':
  case '2':
    *out = 0x00;
    return true;
  case '[':
  case '3':
    *out = 0x1b;
    return true;
  case '\\':
  case '4':
    *out = 0x1c;
    return true;
  case ']':
  case '5':
    *out = 0x1d;
    return true;
  case '^':
  case '6':
    *out = 0x1e;
    return true;
  case '_':
  case '/':
  case '7':
    *out = 0x1f;
    return true;
  case '?':
  case '8':
    *out = 0x7f;
    return true;
  default:
    return false;
  }
}

static xkb_keysym_t normalize_sym(xkb_keysym_t sym) {
  if (sym == XKB_KEY_ISO_Left_Tab)
    return XKB_KEY_Tab;
  return xkb_keysym_to_lower(sym);
}

static void add_bind(KeyBindTable *tbl, uint32_t mods, xkb_keysym_t sym,
                     KeyAction action, int param) {
  if (!tbl || tbl->count >= KEYMAP_MAX_BINDS)
    return;
  sym = normalize_sym(sym);
  tbl->binds[tbl->count++] = (KeyBind){
      .mods = mods,
      .keysym = sym,
      .action = action,
      .param = param,
  };
}

void keymap_table_defaults(KeyBindTable *tbl) {
  if (!tbl)
    return;
  memset(tbl, 0, sizeof(*tbl));

  uint32_t cs = INPUT_MOD_CTRL | INPUT_MOD_SHIFT;
  uint32_t as = INPUT_MOD_ALT | INPUT_MOD_SHIFT;

  add_bind(tbl, cs, XKB_KEY_t, KEY_ACTION_NEW_TAB, 0);
  add_bind(tbl, cs, XKB_KEY_w, KEY_ACTION_CLOSE_PANE, 0);
  add_bind(tbl, cs, XKB_KEY_bar, KEY_ACTION_SPLIT_V, 0);
  add_bind(tbl, cs, XKB_KEY_backslash, KEY_ACTION_SPLIT_V, 0);
  add_bind(tbl, cs, XKB_KEY_s, KEY_ACTION_SPLIT_H, 0);
  add_bind(tbl, cs, XKB_KEY_quotedbl, KEY_ACTION_SPLIT_H, 0);

  add_bind(tbl, cs, XKB_KEY_Left, KEY_ACTION_FOCUS_LEFT, 0);
  add_bind(tbl, cs, XKB_KEY_Right, KEY_ACTION_FOCUS_RIGHT, 0);
  add_bind(tbl, cs, XKB_KEY_Up, KEY_ACTION_FOCUS_UP, 0);
  add_bind(tbl, cs, XKB_KEY_Down, KEY_ACTION_FOCUS_DOWN, 0);

  add_bind(tbl, cs, XKB_KEY_Page_Down, KEY_ACTION_NEXT_TAB, 0);
  add_bind(tbl, INPUT_MOD_CTRL, XKB_KEY_Tab, KEY_ACTION_NEXT_TAB, 0);
  add_bind(tbl, INPUT_MOD_CTRL, XKB_KEY_Page_Down, KEY_ACTION_NEXT_TAB, 0);

  add_bind(tbl, cs, XKB_KEY_Page_Up, KEY_ACTION_PREV_TAB, 0);
  add_bind(tbl, cs, XKB_KEY_Tab, KEY_ACTION_PREV_TAB, 0);
  add_bind(tbl, INPUT_MOD_CTRL, XKB_KEY_Page_Up, KEY_ACTION_PREV_TAB, 0);

  add_bind(tbl, cs, XKB_KEY_plus, KEY_ACTION_ZOOM_IN, 0);
  add_bind(tbl, INPUT_MOD_CTRL, XKB_KEY_equal, KEY_ACTION_ZOOM_IN, 0);
  add_bind(tbl, INPUT_MOD_CTRL, XKB_KEY_plus, KEY_ACTION_ZOOM_IN, 0);
  add_bind(tbl, INPUT_MOD_CTRL, XKB_KEY_KP_Add, KEY_ACTION_ZOOM_IN, 0);
  add_bind(tbl, INPUT_MOD_CTRL, XKB_KEY_minus, KEY_ACTION_ZOOM_OUT, 0);
  add_bind(tbl, INPUT_MOD_CTRL, XKB_KEY_KP_Subtract, KEY_ACTION_ZOOM_OUT, 0);
  add_bind(tbl, INPUT_MOD_CTRL, XKB_KEY_0, KEY_ACTION_ZOOM_RESET, 0);
  add_bind(tbl, INPUT_MOD_CTRL, XKB_KEY_KP_0, KEY_ACTION_ZOOM_RESET, 0);

  add_bind(tbl, cs, XKB_KEY_space, KEY_ACTION_COPY_MODE, 0);
  add_bind(tbl, cs, XKB_KEY_x, KEY_ACTION_COPY_MODE, 0);
  add_bind(tbl, cs, XKB_KEY_c, KEY_ACTION_COPY_YANK, 0);
  add_bind(tbl, cs, XKB_KEY_v, KEY_ACTION_PASTE, 0);

  add_bind(tbl, as, XKB_KEY_Left, KEY_ACTION_RESIZE_LEFT, 0);
  add_bind(tbl, as, XKB_KEY_Right, KEY_ACTION_RESIZE_RIGHT, 0);
  add_bind(tbl, as, XKB_KEY_Up, KEY_ACTION_RESIZE_UP, 0);
  add_bind(tbl, as, XKB_KEY_Down, KEY_ACTION_RESIZE_DOWN, 0);

  add_bind(tbl, INPUT_MOD_SHIFT, XKB_KEY_Page_Up, KEY_ACTION_SCROLL_UP, 0);
  add_bind(tbl, INPUT_MOD_SHIFT, XKB_KEY_Page_Down, KEY_ACTION_SCROLL_DOWN, 0);
  add_bind(tbl, INPUT_MOD_SHIFT, XKB_KEY_Up, KEY_ACTION_SCROLL_LINE_UP, 0);
  add_bind(tbl, INPUT_MOD_SHIFT, XKB_KEY_Down, KEY_ACTION_SCROLL_LINE_DOWN, 0);
  add_bind(tbl, INPUT_MOD_SHIFT, XKB_KEY_Home, KEY_ACTION_SCROLL_TOP, 0);
  add_bind(tbl, INPUT_MOD_SHIFT, XKB_KEY_End, KEY_ACTION_SCROLL_BOTTOM, 0);

  for (int i = 0; i < 9; i++) {
    add_bind(tbl, INPUT_MOD_ALT, (xkb_keysym_t)(XKB_KEY_1 + i),
             KEY_ACTION_TAB_SELECT, i + 1);
  }
  add_bind(tbl, INPUT_MOD_ALT, XKB_KEY_Up, KEY_ACTION_PROMPT_PREV, 0);
  add_bind(tbl, INPUT_MOD_ALT, XKB_KEY_Down, KEY_ACTION_PROMPT_NEXT, 0);
}

bool keymap_action_from_name(const char *name, KeyAction *out_action,
                             int *out_param) {
  if (!name || !name[0])
    return false;

  static const struct {
    const char *name;
    KeyAction action;
  } map[] = {
      {"new_tab", KEY_ACTION_NEW_TAB},
      {"close_pane", KEY_ACTION_CLOSE_PANE},
      {"close_tab", KEY_ACTION_CLOSE_TAB},
      {"next_tab", KEY_ACTION_NEXT_TAB},
      {"prev_tab", KEY_ACTION_PREV_TAB},
      {"split_v", KEY_ACTION_SPLIT_V},
      {"split_h", KEY_ACTION_SPLIT_H},
      {"focus_left", KEY_ACTION_FOCUS_LEFT},
      {"focus_right", KEY_ACTION_FOCUS_RIGHT},
      {"focus_up", KEY_ACTION_FOCUS_UP},
      {"focus_down", KEY_ACTION_FOCUS_DOWN},
      {"zoom_in", KEY_ACTION_ZOOM_IN},
      {"zoom_out", KEY_ACTION_ZOOM_OUT},
      {"zoom_reset", KEY_ACTION_ZOOM_RESET},
      {"scroll_up", KEY_ACTION_SCROLL_UP},
      {"scroll_page_up", KEY_ACTION_SCROLL_UP},
      {"scroll_down", KEY_ACTION_SCROLL_DOWN},
      {"scroll_page_down", KEY_ACTION_SCROLL_DOWN},
      {"scroll_line_up", KEY_ACTION_SCROLL_LINE_UP},
      {"scroll_line_down", KEY_ACTION_SCROLL_LINE_DOWN},
      {"scroll_top", KEY_ACTION_SCROLL_TOP},
      {"scroll_bottom", KEY_ACTION_SCROLL_BOTTOM},
      {"copy_mode", KEY_ACTION_COPY_MODE},
      {"copy_yank", KEY_ACTION_COPY_YANK},
      {"copy", KEY_ACTION_COPY_YANK},
      {"paste", KEY_ACTION_PASTE},
      {"resize_left", KEY_ACTION_RESIZE_LEFT},
      {"resize_right", KEY_ACTION_RESIZE_RIGHT},
      {"resize_up", KEY_ACTION_RESIZE_UP},
      {"resize_down", KEY_ACTION_RESIZE_DOWN},
      {"prompt_prev", KEY_ACTION_PROMPT_PREV},
      {"prompt_next", KEY_ACTION_PROMPT_NEXT},
  };

  for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++) {
    if (strcasecmp(name, map[i].name) == 0) {
      if (out_action)
        *out_action = map[i].action;
      if (out_param)
        *out_param = 0;
      return true;
    }
  }

  if (strncasecmp(name, "tab_", 4) == 0 && name[4] >= '1' && name[4] <= '9' &&
      name[5] == '\0') {
    if (out_action)
      *out_action = KEY_ACTION_TAB_SELECT;
    if (out_param)
      *out_param = name[4] - '0';
    return true;
  }

  return false;
}

static xkb_keysym_t parse_key_token(const char *tok) {
  if (!tok || !tok[0])
    return XKB_KEY_NoSymbol;

  if (strcmp(tok, "+") == 0 || strcasecmp(tok, "plus") == 0)
    return XKB_KEY_plus;
  if (strcmp(tok, "-") == 0 || strcasecmp(tok, "minus") == 0)
    return XKB_KEY_minus;
  if (strcmp(tok, "=") == 0 || strcasecmp(tok, "equal") == 0)
    return XKB_KEY_equal;
  if (strcmp(tok, "|") == 0 || strcasecmp(tok, "bar") == 0)
    return XKB_KEY_bar;
  if (strcmp(tok, "\\") == 0 || strcasecmp(tok, "backslash") == 0)
    return XKB_KEY_backslash;
  if (strcmp(tok, "/") == 0 || strcasecmp(tok, "slash") == 0)
    return XKB_KEY_slash;
  if (strcmp(tok, "\"") == 0 || strcasecmp(tok, "quotedbl") == 0)
    return XKB_KEY_quotedbl;
  if (strcasecmp(tok, "pgup") == 0 || strcasecmp(tok, "pageup") == 0 ||
      strcasecmp(tok, "page_up") == 0)
    return XKB_KEY_Page_Up;
  if (strcasecmp(tok, "pgdn") == 0 || strcasecmp(tok, "pagedown") == 0 ||
      strcasecmp(tok, "page_down") == 0)
    return XKB_KEY_Page_Down;
  if (strcasecmp(tok, "esc") == 0)
    return XKB_KEY_Escape;
  if (strcasecmp(tok, "enter") == 0 || strcasecmp(tok, "ret") == 0)
    return XKB_KEY_Return;
  if (strcasecmp(tok, "bs") == 0)
    return XKB_KEY_BackSpace;
  if (strcasecmp(tok, "del") == 0)
    return XKB_KEY_Delete;
  if (strcasecmp(tok, "ins") == 0)
    return XKB_KEY_Insert;

  return xkb_keysym_from_name(tok, XKB_KEYSYM_CASE_INSENSITIVE);
}

static char *trim_local(char *s) {
  while (*s && isspace((unsigned char)*s))
    s++;
  size_t len = strlen(s);
  while (len > 0 && isspace((unsigned char)s[len - 1]))
    s[--len] = '\0';
  return s;
}

bool keymap_parse_combo(const char *combo, uint32_t *out_mods,
                        xkb_keysym_t *out_sym) {
  if (!combo || !combo[0])
    return false;

  char buf[128];
  size_t clen = strlen(combo);
  if (clen >= sizeof(buf))
    return false;
  memcpy(buf, combo, clen + 1U);

  char *s = trim_local(buf);
  if (!s[0])
    return false;

  uint32_t mods = 0;
  xkb_keysym_t sym = XKB_KEY_NoSymbol;

  char *p = s;
  while (*p) {
    char *plus = strchr(p, '+');
    if (plus && plus == p && p[1] == '\0') {
      /* Trailing '+' literal key */
      sym = XKB_KEY_plus;
      break;
    }

    char *tok_end = NULL;
    char saved = '\0';
    if (plus) {
      tok_end = plus;
      saved = *tok_end;
      *tok_end = '\0';
    }

    char *tok = trim_local(p);
    if (!plus) {
      if (!tok[0] || sym != XKB_KEY_NoSymbol)
        return false;
      sym = parse_key_token(tok);
      break;
    }

    if (tok[0] == '\0') {
      *tok_end = saved;
      return false;
    }

    if (strcasecmp(tok, "ctrl") == 0 || strcasecmp(tok, "control") == 0)
      mods |= INPUT_MOD_CTRL;
    else if (strcasecmp(tok, "shift") == 0)
      mods |= INPUT_MOD_SHIFT;
    else if (strcasecmp(tok, "alt") == 0 || strcasecmp(tok, "mod1") == 0 ||
             strcasecmp(tok, "meta") == 0)
      mods |= INPUT_MOD_ALT;
    else if (strcasecmp(tok, "super") == 0 || strcasecmp(tok, "logo") == 0 ||
             strcasecmp(tok, "mod4") == 0 || strcasecmp(tok, "win") == 0)
      mods |= INPUT_MOD_LOGO;
    else {
      *tok_end = saved;
      return false;
    }

    *tok_end = saved;
    p = plus + 1;
  }

  if (sym == XKB_KEY_NoSymbol)
    return false;

  if (out_mods)
    *out_mods = mods;
  if (out_sym)
    *out_sym = normalize_sym(sym);
  return true;
}

int keymap_table_override(KeyBindTable *tbl, KeyAction action, int param,
                          const char *spec) {
  if (!tbl || action == KEY_ACTION_NONE || !spec)
    return -EINVAL;

  char buf[256];
  size_t slen = strlen(spec);
  if (slen >= sizeof(buf))
    return -E2BIG;
  memcpy(buf, spec, slen + 1U);

  char *trimmed = trim_local(buf);
  bool disable = (trimmed[0] == '\0' || strcasecmp(trimmed, "none") == 0 ||
                  strcasecmp(trimmed, "disabled") == 0 ||
                  strcasecmp(trimmed, "unbind") == 0);

  if (!disable) {
    /* Validate every comma-separated combo before modifying the table. */
    char check_buf[256];
    memcpy(check_buf, trimmed, strlen(trimmed) + 1U);
    char *save = NULL;
    char *part = strtok_r(check_buf, ",", &save);
    bool any = false;
    while (part) {
      char *c = trim_local(part);
      if (c[0]) {
        uint32_t m = 0;
        xkb_keysym_t s = XKB_KEY_NoSymbol;
        if (!keymap_parse_combo(c, &m, &s))
          return -EINVAL;
        any = true;
      }
      part = strtok_r(NULL, ",", &save);
    }
    if (!any)
      return -EINVAL;
  }

  /* Remove previous bindings for (action, param). */
  size_t dst = 0;
  for (size_t i = 0; i < tbl->count; i++) {
    if (tbl->binds[i].action == action && tbl->binds[i].param == param)
      continue;
    tbl->binds[dst++] = tbl->binds[i];
  }
  tbl->count = dst;

  if (disable)
    return 0;

  char *save = NULL;
  char *part = strtok_r(trimmed, ",", &save);
  while (part) {
    char *c = trim_local(part);
    if (c[0]) {
      uint32_t m = 0;
      xkb_keysym_t s = XKB_KEY_NoSymbol;
      if (keymap_parse_combo(c, &m, &s))
        add_bind(tbl, m, s, action, param);
    }
    part = strtok_r(NULL, ",", &save);
  }
  return 0;
}

static bool shifted_sym_equiv(xkb_keysym_t a, xkb_keysym_t b) {
  if (a == b)
    return true;
  static const struct {
    xkb_keysym_t unshifted;
    xkb_keysym_t shifted;
  } pairs[] = {
      {XKB_KEY_backslash, XKB_KEY_bar},
      {XKB_KEY_equal, XKB_KEY_plus},
      {XKB_KEY_minus, XKB_KEY_underscore},
      {XKB_KEY_apostrophe, XKB_KEY_quotedbl},
      {XKB_KEY_bracketleft, XKB_KEY_braceleft},
      {XKB_KEY_bracketright, XKB_KEY_braceright},
      {XKB_KEY_semicolon, XKB_KEY_colon},
      {XKB_KEY_comma, XKB_KEY_less},
      {XKB_KEY_period, XKB_KEY_greater},
      {XKB_KEY_slash, XKB_KEY_question},
  };
  for (size_t i = 0; i < sizeof(pairs) / sizeof(pairs[0]); i++) {
    if ((a == pairs[i].unshifted && b == pairs[i].shifted) ||
        (a == pairs[i].shifted && b == pairs[i].unshifted))
      return true;
  }
  return false;
}

KeyAction keymap_match_table(const KeyBindTable *tbl, const InputKeyEvent *ev,
                             int *out_param) {
  if (!ev)
    return KEY_ACTION_NONE;

  uint32_t mods = ev->mods & ~(uint32_t)INPUT_MOD_LOCK;
  xkb_keysym_t sym = ev->keysym;

  if (sym >= XKB_KEY_XF86Switch_VT_1 && sym <= XKB_KEY_XF86Switch_VT_12) {
    if (out_param)
      *out_param = (int)(sym - XKB_KEY_XF86Switch_VT_1 + 1);
    return KEY_ACTION_VT_SWITCH;
  }
  if (mods == (INPUT_MOD_CTRL | INPUT_MOD_ALT) && sym >= XKB_KEY_F1 &&
      sym <= XKB_KEY_F12) {
    if (out_param)
      *out_param = (int)(sym - XKB_KEY_F1 + 1);
    return KEY_ACTION_VT_SWITCH;
  }

  KeyBindTable defaults;
  if (!tbl) {
    keymap_table_defaults(&defaults);
    tbl = &defaults;
  }

  xkb_keysym_t nsym = normalize_sym(sym);
  bool has_shift = (mods & INPUT_MOD_SHIFT) != 0;
  for (size_t i = 0; i < tbl->count; i++) {
    const KeyBind *b = &tbl->binds[i];
    if (b->mods == mods &&
        (b->keysym == nsym ||
         (has_shift && shifted_sym_equiv(b->keysym, nsym)))) {
      if (out_param)
        *out_param = b->param;
      return b->action;
    }
  }

  return KEY_ACTION_NONE;
}

KeyAction keymap_match_action(const InputKeyEvent *ev, int *out_vt) {
  return keymap_match_table(NULL, ev, out_vt);
}

void keymap_feed_vterm(VTerm *vt, Pty *pty, const InputKeyEvent *ev) {
  if (!vt || !ev || keymap_is_modifier(ev->keysym))
    return;

  (void)vterm_obtain_state(vt);

  VTermModifier vmod = VTERM_MOD_NONE;
  if (ev->mods & INPUT_MOD_SHIFT)
    vmod = (VTermModifier)(vmod | VTERM_MOD_SHIFT);
  if (ev->mods & INPUT_MOD_ALT)
    vmod = (VTermModifier)(vmod | VTERM_MOD_ALT);
  if (ev->mods & INPUT_MOD_CTRL)
    vmod = (VTermModifier)(vmod | VTERM_MOD_CTRL);

  VTermKey vkey = map_special_key(ev->keysym, &vmod);
  if (vkey != VTERM_KEY_NONE) {
    vterm_keyboard_key(vt, vkey, vmod);
    return;
  }

  if (ev->mods & INPUT_MOD_CTRL) {
    uint8_t c0 = 0;
    if (pty && ctrl_c0_byte(ev->codepoint, &c0)) {
      if (ev->mods & INPUT_MOD_ALT) {
        uint8_t seq[2] = {0x1b, c0};
        pty_write(pty, seq, sizeof(seq));
      } else {
        pty_write(pty, &c0, 1);
      }
    }
    return;
  }

  if (ev->codepoint > 0) {
    VTermModifier umod =
        (ev->mods & INPUT_MOD_ALT) ? VTERM_MOD_ALT : VTERM_MOD_NONE;
    vterm_keyboard_unichar(vt, ev->codepoint, umod);
  }
}

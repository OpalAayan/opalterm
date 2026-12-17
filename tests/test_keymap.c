#include "input/keymap.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <xkbcommon/xkbcommon-keysyms.h>

static char g_vterm_out[256];
static size_t g_vterm_out_len = 0;

static void on_vterm_out(const char *s, size_t len, void *user) {
  (void)user;
  if (g_vterm_out_len + len < sizeof(g_vterm_out)) {
    memcpy(g_vterm_out + g_vterm_out_len, s, len);
    g_vterm_out_len += len;
    g_vterm_out[g_vterm_out_len] = '\0';
  }
}

static void test_action_matching(void) {
  int vt = 0;
  InputKeyEvent ev = {0};

  /* Ctrl+Alt+F3 (with CapsLock also active -> stripped cleanly) */
  ev = (InputKeyEvent){
      .keysym = XKB_KEY_F3,
      .mods = INPUT_MOD_CTRL | INPUT_MOD_ALT | INPUT_MOD_LOCK,
  };
  assert(keymap_match_action(&ev, &vt) == KEY_ACTION_VT_SWITCH);
  assert(vt == 3);

  ev = (InputKeyEvent){.keysym = XKB_KEY_XF86Switch_VT_7, .mods = 0};
  assert(keymap_match_action(&ev, &vt) == KEY_ACTION_VT_SWITCH);
  assert(vt == 7);

  /* Mux shortcuts */
  uint32_t cs = INPUT_MOD_CTRL | INPUT_MOD_SHIFT;
  ev = (InputKeyEvent){.keysym = XKB_KEY_T, .mods = cs};
  assert(keymap_match_action(&ev, &vt) == KEY_ACTION_NEW_TAB);

  ev = (InputKeyEvent){.keysym = XKB_KEY_W, .mods = cs};
  assert(keymap_match_action(&ev, &vt) == KEY_ACTION_CLOSE_PANE);

  ev = (InputKeyEvent){.keysym = XKB_KEY_bar, .mods = cs};
  assert(keymap_match_action(&ev, &vt) == KEY_ACTION_SPLIT_V);

  ev = (InputKeyEvent){.keysym = XKB_KEY_S, .mods = cs};
  assert(keymap_match_action(&ev, &vt) == KEY_ACTION_SPLIT_H);

  ev = (InputKeyEvent){.keysym = XKB_KEY_Left, .mods = cs};
  assert(keymap_match_action(&ev, &vt) == KEY_ACTION_FOCUS_LEFT);

  ev = (InputKeyEvent){.keysym = XKB_KEY_Down, .mods = cs};
  assert(keymap_match_action(&ev, &vt) == KEY_ACTION_FOCUS_DOWN);

  ev = (InputKeyEvent){.keysym = XKB_KEY_Tab, .mods = INPUT_MOD_CTRL};
  assert(keymap_match_action(&ev, &vt) == KEY_ACTION_NEXT_TAB);

  ev = (InputKeyEvent){.keysym = XKB_KEY_ISO_Left_Tab, .mods = cs};
  assert(keymap_match_action(&ev, &vt) == KEY_ACTION_PREV_TAB);

  ev = (InputKeyEvent){.keysym = XKB_KEY_plus, .mods = cs};
  assert(keymap_match_action(&ev, &vt) == KEY_ACTION_ZOOM_IN);

  ev = (InputKeyEvent){.keysym = XKB_KEY_minus, .mods = INPUT_MOD_CTRL};
  assert(keymap_match_action(&ev, &vt) == KEY_ACTION_ZOOM_OUT);

  ev = (InputKeyEvent){.keysym = XKB_KEY_0, .mods = INPUT_MOD_CTRL};
  assert(keymap_match_action(&ev, &vt) == KEY_ACTION_ZOOM_RESET);

  /* Scroll, Copy, Paste, Resize */
  ev = (InputKeyEvent){.keysym = XKB_KEY_Page_Up, .mods = INPUT_MOD_SHIFT};
  assert(keymap_match_action(&ev, &vt) == KEY_ACTION_SCROLL_UP);

  ev = (InputKeyEvent){.keysym = XKB_KEY_Page_Down, .mods = INPUT_MOD_SHIFT};
  assert(keymap_match_action(&ev, &vt) == KEY_ACTION_SCROLL_DOWN);

  ev = (InputKeyEvent){.keysym = XKB_KEY_Up, .mods = INPUT_MOD_SHIFT};
  assert(keymap_match_action(&ev, &vt) == KEY_ACTION_SCROLL_LINE_UP);

  ev = (InputKeyEvent){.keysym = XKB_KEY_Down, .mods = INPUT_MOD_SHIFT};
  assert(keymap_match_action(&ev, &vt) == KEY_ACTION_SCROLL_LINE_DOWN);

  ev = (InputKeyEvent){.keysym = XKB_KEY_Home, .mods = INPUT_MOD_SHIFT};
  assert(keymap_match_action(&ev, &vt) == KEY_ACTION_SCROLL_TOP);

  ev = (InputKeyEvent){.keysym = XKB_KEY_End, .mods = INPUT_MOD_SHIFT};
  assert(keymap_match_action(&ev, &vt) == KEY_ACTION_SCROLL_BOTTOM);

  ev = (InputKeyEvent){.keysym = XKB_KEY_3, .mods = INPUT_MOD_ALT};
  assert(keymap_match_action(&ev, &vt) == KEY_ACTION_TAB_SELECT);
  assert(vt == 3);

  ev = (InputKeyEvent){.keysym = XKB_KEY_9, .mods = INPUT_MOD_ALT};
  assert(keymap_match_action(&ev, &vt) == KEY_ACTION_TAB_SELECT);
  assert(vt == 9);

  ev = (InputKeyEvent){.keysym = XKB_KEY_space, .mods = cs};
  assert(keymap_match_action(&ev, &vt) == KEY_ACTION_COPY_MODE);

  ev = (InputKeyEvent){.keysym = XKB_KEY_C, .mods = cs};
  assert(keymap_match_action(&ev, &vt) == KEY_ACTION_COPY_YANK);

  ev = (InputKeyEvent){.keysym = XKB_KEY_V, .mods = cs};
  assert(keymap_match_action(&ev, &vt) == KEY_ACTION_PASTE);

  ev = (InputKeyEvent){.keysym = XKB_KEY_Right,
                       .mods = INPUT_MOD_ALT | INPUT_MOD_SHIFT};
  assert(keymap_match_action(&ev, &vt) == KEY_ACTION_RESIZE_RIGHT);

  /* Regular typing must not trigger actions */
  ev = (InputKeyEvent){.keysym = XKB_KEY_c, .mods = INPUT_MOD_CTRL};
  assert(keymap_match_action(&ev, &vt) == KEY_ACTION_NONE);
}

static void test_vterm_encoding(void) {
  Eloop *el = eloop_create();
  assert(el != NULL);

  const char *const argv[] = {"/bin/sh", "-c", "stty raw -echo; sleep 1", NULL};
  PtySpawnOpts opts = {
      .uid = 0,
      .gid = 0,
      .user = NULL,
      .home = NULL,
      .shell = "/bin/sh",
      .argv = argv,
  };
  /* Actually use current uid so no chown is attempted */
  (void)opts;
  VTerm *vt = vterm_new(24, 80);
  assert(vt != NULL);
  vterm_set_utf8(vt, 1);
  vterm_screen_reset(vterm_obtain_screen(vt), 1);
  vterm_output_set_callback(vt, on_vterm_out, NULL);

  /* Shift+A -> 'A' */
  g_vterm_out_len = 0;
  InputKeyEvent ev = {.keysym = XKB_KEY_A, .codepoint = 'A', .mods = INPUT_MOD_SHIFT};
  keymap_feed_vterm(vt, NULL, &ev);
  assert(g_vterm_out_len == 1 && g_vterm_out[0] == 'A');

  /* Alt+a -> ESC a */
  g_vterm_out_len = 0;
  ev = (InputKeyEvent){.keysym = XKB_KEY_a, .codepoint = 'a', .mods = INPUT_MOD_ALT};
  keymap_feed_vterm(vt, NULL, &ev);
  assert(g_vterm_out_len == 2 && memcmp(g_vterm_out, "\x1b" "a", 2) == 0);

  /* UTF-8 e-acute */
  g_vterm_out_len = 0;
  ev = (InputKeyEvent){.keysym = XKB_KEY_eacute, .codepoint = 0x00e9, .mods = 0};
  keymap_feed_vterm(vt, NULL, &ev);
  assert(g_vterm_out_len == 2 && memcmp(g_vterm_out, "\xc3\xa9", 2) == 0);

  /* Arrow Up & Ctrl+Up & Shift+Tab */
  g_vterm_out_len = 0;
  ev = (InputKeyEvent){.keysym = XKB_KEY_Up, .mods = 0};
  keymap_feed_vterm(vt, NULL, &ev);
  assert(g_vterm_out_len == 3 && memcmp(g_vterm_out, "\x1b[A", 3) == 0);

  g_vterm_out_len = 0;
  ev = (InputKeyEvent){.keysym = XKB_KEY_Up, .mods = INPUT_MOD_CTRL};
  keymap_feed_vterm(vt, NULL, &ev);
  assert(g_vterm_out_len == 6 && memcmp(g_vterm_out, "\x1b[1;5A", 6) == 0);

  g_vterm_out_len = 0;
  ev = (InputKeyEvent){.keysym = XKB_KEY_ISO_Left_Tab, .mods = INPUT_MOD_SHIFT};
  keymap_feed_vterm(vt, NULL, &ev);
  assert(g_vterm_out_len == 3 && memcmp(g_vterm_out, "\x1b[Z", 3) == 0);

  /* Modifier-only keysym ignored */
  g_vterm_out_len = 0;
  ev = (InputKeyEvent){.keysym = XKB_KEY_Shift_L, .mods = INPUT_MOD_SHIFT};
  keymap_feed_vterm(vt, NULL, &ev);
  assert(g_vterm_out_len == 0);

  vterm_free(vt);
  eloop_destroy(el);
}

static void test_custom_keybind_table(void) {
  uint32_t mods = 0;
  xkb_keysym_t sym = XKB_KEY_NoSymbol;

  assert(keymap_parse_combo("ctrl+t", &mods, &sym));
  assert(mods == INPUT_MOD_CTRL && sym == XKB_KEY_t);

  assert(keymap_parse_combo("ctrl++", &mods, &sym));
  assert(mods == INPUT_MOD_CTRL && sym == XKB_KEY_plus);

  assert(keymap_parse_combo("ctrl+shift+\\", &mods, &sym));
  assert(mods == (INPUT_MOD_CTRL | INPUT_MOD_SHIFT) && sym == XKB_KEY_backslash);

  assert(keymap_parse_combo("alt+1", &mods, &sym));
  assert(mods == INPUT_MOD_ALT && sym == XKB_KEY_1);

  assert(!keymap_parse_combo("", &mods, &sym));
  assert(!keymap_parse_combo("bogusmod+a", &mods, &sym));
  assert(!keymap_parse_combo("ctrl+not_a_real_keysym_xyz", &mods, &sym));

  KeyBindTable tbl;
  keymap_table_defaults(&tbl);
  int param = 0;

  assert(keymap_table_override(&tbl, KEY_ACTION_NEW_TAB, 0, "ctrl+t") == 0);
  InputKeyEvent ev = {.keysym = XKB_KEY_t, .mods = INPUT_MOD_CTRL};
  assert(keymap_match_table(&tbl, &ev, &param) == KEY_ACTION_NEW_TAB);
  /* Replaced default Ctrl+Shift+T should no longer match new_tab */
  ev = (InputKeyEvent){.keysym = XKB_KEY_T,
                       .mods = INPUT_MOD_CTRL | INPUT_MOD_SHIFT};
  assert(keymap_match_table(&tbl, &ev, &param) == KEY_ACTION_NONE);

  /* Unbind paste cleanly */
  assert(keymap_table_override(&tbl, KEY_ACTION_PASTE, 0, "none") == 0);
  ev = (InputKeyEvent){.keysym = XKB_KEY_V,
                       .mods = INPUT_MOD_CTRL | INPUT_MOD_SHIFT};
  assert(keymap_match_table(&tbl, &ev, &param) == KEY_ACTION_NONE);

  /* Multi-combo + shifted punctuation equivalence */
  assert(keymap_table_override(&tbl, KEY_ACTION_SPLIT_V, 0,
                               "ctrl+l, ctrl+shift+\\") == 0);
  ev = (InputKeyEvent){.keysym = XKB_KEY_l, .mods = INPUT_MOD_CTRL};
  assert(keymap_match_table(&tbl, &ev, &param) == KEY_ACTION_SPLIT_V);
  ev = (InputKeyEvent){.keysym = XKB_KEY_bar,
                       .mods = INPUT_MOD_CTRL | INPUT_MOD_SHIFT};
  assert(keymap_match_table(&tbl, &ev, &param) == KEY_ACTION_SPLIT_V);

  /* VT switching always works even in custom tables */
  ev = (InputKeyEvent){.keysym = XKB_KEY_F2,
                       .mods = INPUT_MOD_CTRL | INPUT_MOD_ALT};
  assert(keymap_match_table(&tbl, &ev, &param) == KEY_ACTION_VT_SWITCH &&
         param == 2);

  /* close_tab action mapping & custom override */
  KeyAction parsed_act = KEY_ACTION_NONE;
  assert(keymap_action_from_name("close_tab", &parsed_act, &param) &&
         parsed_act == KEY_ACTION_CLOSE_TAB);
  assert(keymap_table_override(&tbl, KEY_ACTION_CLOSE_TAB, 0, "ctrl+shift+q") ==
         0);
  ev = (InputKeyEvent){.keysym = XKB_KEY_Q,
                       .mods = INPUT_MOD_CTRL | INPUT_MOD_SHIFT};
  assert(keymap_match_table(&tbl, &ev, &param) == KEY_ACTION_CLOSE_TAB);

  /* prompt_prev / prompt_next defaults (Alt+Up / Alt+Down) and names */
  ev = (InputKeyEvent){.keysym = XKB_KEY_Up, .mods = INPUT_MOD_ALT};
  assert(keymap_match_table(&tbl, &ev, &param) == KEY_ACTION_PROMPT_PREV);
  ev = (InputKeyEvent){.keysym = XKB_KEY_Down, .mods = INPUT_MOD_ALT};
  assert(keymap_match_table(&tbl, &ev, &param) == KEY_ACTION_PROMPT_NEXT);
  assert(keymap_action_from_name("prompt_prev", &parsed_act, &param) &&
         parsed_act == KEY_ACTION_PROMPT_PREV);
  assert(keymap_action_from_name("prompt_next", &parsed_act, &param) &&
         parsed_act == KEY_ACTION_PROMPT_NEXT);
}

int main(void) {
  test_action_matching();
  test_vterm_encoding();
  test_custom_keybind_table();
  printf("test_keymap: PASS\n");
  return 0;
}

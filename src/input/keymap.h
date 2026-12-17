#ifndef OPALTERM_INPUT_KEYMAP_H
#define OPALTERM_INPUT_KEYMAP_H

#include "input/input.h"
#include "sys/pty.h"

#include <vterm.h>

typedef enum {
  KEY_ACTION_NONE = 0,
  KEY_ACTION_VT_SWITCH,
  KEY_ACTION_NEW_TAB,
  KEY_ACTION_CLOSE_PANE,
  KEY_ACTION_CLOSE_TAB,
  KEY_ACTION_NEXT_TAB,
  KEY_ACTION_PREV_TAB,
  KEY_ACTION_SPLIT_V,
  KEY_ACTION_SPLIT_H,
  KEY_ACTION_FOCUS_LEFT,
  KEY_ACTION_FOCUS_RIGHT,
  KEY_ACTION_FOCUS_UP,
  KEY_ACTION_FOCUS_DOWN,
  KEY_ACTION_ZOOM_IN,
  KEY_ACTION_ZOOM_OUT,
  KEY_ACTION_ZOOM_RESET,
  KEY_ACTION_SCROLL_UP,
  KEY_ACTION_SCROLL_DOWN,
  KEY_ACTION_SCROLL_LINE_UP,
  KEY_ACTION_SCROLL_LINE_DOWN,
  KEY_ACTION_SCROLL_TOP,
  KEY_ACTION_SCROLL_BOTTOM,
  KEY_ACTION_COPY_MODE,
  KEY_ACTION_COPY_YANK,
  KEY_ACTION_PASTE,
  KEY_ACTION_RESIZE_LEFT,
  KEY_ACTION_RESIZE_RIGHT,
  KEY_ACTION_RESIZE_UP,
  KEY_ACTION_RESIZE_DOWN,
  KEY_ACTION_TAB_SELECT,
  KEY_ACTION_PROMPT_PREV,
  KEY_ACTION_PROMPT_NEXT,
} KeyAction;

#define KEYMAP_MAX_BINDS 96

typedef struct {
  uint32_t mods;
  xkb_keysym_t keysym;
  KeyAction action;
  int param;
} KeyBind;

typedef struct {
  KeyBind binds[KEYMAP_MAX_BINDS];
  size_t count;
} KeyBindTable;

void keymap_table_defaults(KeyBindTable *tbl);
bool keymap_action_from_name(const char *name, KeyAction *out_action,
                             int *out_param);
bool keymap_parse_combo(const char *combo, uint32_t *out_mods,
                        xkb_keysym_t *out_sym);
int keymap_table_override(KeyBindTable *tbl, KeyAction action, int param,
                          const char *spec);

bool keymap_is_modifier(xkb_keysym_t sym);
KeyAction keymap_match_table(const KeyBindTable *tbl, const InputKeyEvent *ev,
                             int *out_param);
KeyAction keymap_match_action(const InputKeyEvent *ev, int *out_vt);
void keymap_feed_vterm(VTerm *vt, Pty *pty, const InputKeyEvent *ev);

#endif /* OPALTERM_INPUT_KEYMAP_H */

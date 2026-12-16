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
} KeyAction;

KeyAction keymap_match_action(const InputKeyEvent *ev, int *out_vt);
void keymap_feed_vterm(VTerm *vt, Pty *pty, const InputKeyEvent *ev);

#endif /* OPALTERM_INPUT_KEYMAP_H */

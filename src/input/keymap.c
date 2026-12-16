#include "input/keymap.h"

#include <ctype.h>
#include <stdbool.h>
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

KeyAction keymap_match_action(const InputKeyEvent *ev, int *out_vt) {
  if (!ev)
    return KEY_ACTION_NONE;

  uint32_t mods = ev->mods & ~(uint32_t)INPUT_MOD_LOCK;
  xkb_keysym_t sym = ev->keysym;

  if (sym >= XKB_KEY_XF86Switch_VT_1 && sym <= XKB_KEY_XF86Switch_VT_12) {
    if (out_vt)
      *out_vt = (int)(sym - XKB_KEY_XF86Switch_VT_1 + 1);
    return KEY_ACTION_VT_SWITCH;
  }
  if (mods == (INPUT_MOD_CTRL | INPUT_MOD_ALT) && sym >= XKB_KEY_F1 &&
      sym <= XKB_KEY_F12) {
    if (out_vt)
      *out_vt = (int)(sym - XKB_KEY_F1 + 1);
    return KEY_ACTION_VT_SWITCH;
  }

  uint32_t cs = INPUT_MOD_CTRL | INPUT_MOD_SHIFT;
  if (mods == cs) {
    switch (sym) {
    case XKB_KEY_T:
    case XKB_KEY_t:
      return KEY_ACTION_NEW_TAB;
    case XKB_KEY_W:
    case XKB_KEY_w:
      return KEY_ACTION_CLOSE_PANE;
    case XKB_KEY_bar:
    case XKB_KEY_backslash:
      return KEY_ACTION_SPLIT_V;
    case XKB_KEY_S:
    case XKB_KEY_s:
    case XKB_KEY_quotedbl:
      return KEY_ACTION_SPLIT_H;
    case XKB_KEY_Left:
      return KEY_ACTION_FOCUS_LEFT;
    case XKB_KEY_Right:
      return KEY_ACTION_FOCUS_RIGHT;
    case XKB_KEY_Up:
      return KEY_ACTION_FOCUS_UP;
    case XKB_KEY_Down:
      return KEY_ACTION_FOCUS_DOWN;
    case XKB_KEY_Page_Down:
      return KEY_ACTION_NEXT_TAB;
    case XKB_KEY_Page_Up:
    case XKB_KEY_ISO_Left_Tab:
    case XKB_KEY_Tab:
      return KEY_ACTION_PREV_TAB;
    case XKB_KEY_plus:
      return KEY_ACTION_ZOOM_IN;
    case XKB_KEY_space:
    case XKB_KEY_X:
    case XKB_KEY_x:
      return KEY_ACTION_COPY_MODE;
    case XKB_KEY_C:
    case XKB_KEY_c:
      return KEY_ACTION_COPY_YANK;
    case XKB_KEY_V:
    case XKB_KEY_v:
      return KEY_ACTION_PASTE;
    default:
      break;
    }
  }

  if (mods == (INPUT_MOD_ALT | INPUT_MOD_SHIFT)) {
    switch (sym) {
    case XKB_KEY_Left:
      return KEY_ACTION_RESIZE_LEFT;
    case XKB_KEY_Right:
      return KEY_ACTION_RESIZE_RIGHT;
    case XKB_KEY_Up:
      return KEY_ACTION_RESIZE_UP;
    case XKB_KEY_Down:
      return KEY_ACTION_RESIZE_DOWN;
    default:
      break;
    }
  }

  if (mods == INPUT_MOD_SHIFT) {
    switch (sym) {
    case XKB_KEY_Page_Up:
      return KEY_ACTION_SCROLL_UP;
    case XKB_KEY_Page_Down:
      return KEY_ACTION_SCROLL_DOWN;
    default:
      break;
    }
  }

  if (mods == INPUT_MOD_CTRL) {
    switch (sym) {
    case XKB_KEY_Tab:
    case XKB_KEY_Page_Down:
      return KEY_ACTION_NEXT_TAB;
    case XKB_KEY_Page_Up:
      return KEY_ACTION_PREV_TAB;
    case XKB_KEY_equal:
    case XKB_KEY_plus:
    case XKB_KEY_KP_Add:
      return KEY_ACTION_ZOOM_IN;
    case XKB_KEY_minus:
    case XKB_KEY_KP_Subtract:
      return KEY_ACTION_ZOOM_OUT;
    case XKB_KEY_0:
    case XKB_KEY_KP_0:
      return KEY_ACTION_ZOOM_RESET;
    default:
      break;
    }
  }

  return KEY_ACTION_NONE;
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

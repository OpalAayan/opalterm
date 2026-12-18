#define _POSIX_C_SOURCE 200809L
#include "mux/mux.h"

#include "core/log.h"
#include "input/keymap.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon-keysyms.h>

#define MUX_DEFAULT_SCROLLBACK 10000U
#define MUX_SPLIT_RESIZE_STEP 0.05f

struct Mux {
  Eloop *el;
  const AppConfig *cfg;
  uint32_t screen_w;
  uint32_t screen_h;
  int cell_w;
  int cell_h;

  PtySpawnOpts spawn_opts;
  char *opt_user;
  char *opt_home;
  char *opt_shell;
  char *opt_cwd;
  char *opt_si;
  char *opt_datadir;
  char *opt_sock;

  Tab **tabs;
  size_t num_tabs;
  size_t cap_tabs;
  size_t active_tab;
  uint64_t layout_gen;
  uint64_t next_pane_id;
  uint64_t next_tab_id;
  uint64_t next_sixel_id;

  char *clipboard;
  size_t clipboard_len;

  Pane *mouse_drag_pane;
  Pane *vterm_grab_pane;
  int vterm_grab_btn;

  bool need_render;
  bool destroying;
  mux_empty_cb on_empty;
  void *userdata;
};

static void mark_pane_render(Pane *pane) {
  if (!pane || !pane->tab || !pane->tab->mux)
    return;
  Mux *mux = pane->tab->mux;
  if (mux->num_tabs > 0 && mux->tabs[mux->active_tab] == pane->tab)
    mux->need_render = true;
}

static void on_vterm_output(const char *s, size_t len, void *user) {
  Pane *pane = user;
  if (!pane || !pane->pty || len == 0)
    return;
  if (len == 7 && memcmp(s, "\x1b[?1;2c", 7) == 0) {
    /* Advertise VT220+ (62) with Sixel (;4) support in DA1 reply. */
    static const char da1_sixel[] = "\x1b[?62;1;2;4c";
    pty_write(pane->pty, da1_sixel, sizeof(da1_sixel) - 1U);
    return;
  }
  pty_write(pane->pty, s, len);
}

static void pane_clear_live_sixels(Pane *pane) {
  size_t dst = 0;
  for (size_t i = 0; i < pane->num_sixels; i++) {
    PaneSixel *ps = &pane->sixels[i];
    if (!ps->just_added && ps->anchor_line >= 0 &&
        ps->altscreen == pane->altscreen) {
      sixel_image_destroy(ps->img);
      continue;
    }
    pane->sixels[dst++] = *ps;
  }
  pane->num_sixels = dst;
}

static void pane_clear_alt_sixels(Pane *pane) {
  size_t dst = 0;
  for (size_t i = 0; i < pane->num_sixels; i++) {
    PaneSixel *ps = &pane->sixels[i];
    if (ps->altscreen) {
      sixel_image_destroy(ps->img);
      continue;
    }
    pane->sixels[dst++] = *ps;
  }
  pane->num_sixels = dst;
}

static int on_vt_damage(VTermRect rect, void *user) {
  Pane *pane = user;
  if (pane) {
    if (pane->num_sixels > 0 && pane->pending_sixel_newlines == 0 &&
        pane->vtscreen && rect.start_row <= 0 &&
        rect.end_row >= pane->term_rows && rect.start_col <= 0 &&
        rect.end_col >= pane->term_cols) {
      bool screen_blank = true;
      for (int r = 0; r < pane->term_rows && screen_blank; r++) {
        for (int c = 0; c < pane->term_cols; c++) {
          VTermScreenCell cell;
          vterm_screen_get_cell(pane->vtscreen, (VTermPos){.row = r, .col = c},
                                &cell);
          if (cell.chars[0] != 0 && cell.chars[0] != ' ') {
            screen_blank = false;
            break;
          }
        }
      }
      if (screen_blank) {
        size_t before = pane->num_sixels;
        pane_clear_live_sixels(pane);
        if (pane->num_sixels != before && pane->tab && pane->tab->mux)
          pane->tab->mux->layout_gen++;
      }
    }
    pane->vt_dirty = true;
    mark_pane_render(pane);
  }
  return 0;
}

static int on_vt_moverect(VTermRect dest, VTermRect src, void *user) {
  (void)dest;
  (void)src;
  Pane *pane = user;
  if (pane) {
    pane->vt_dirty = true;
    mark_pane_render(pane);
  }
  return 0;
}

static int on_vt_movecursor(VTermPos pos, VTermPos oldpos, int visible,
                            void *user) {
  (void)pos;
  (void)oldpos;
  Pane *pane = user;
  if (pane) {
    pane->cursor_visible = (visible != 0);
    mark_pane_render(pane);
  }
  return 0;
}

static void append_sanitized_frag(Pane *pane, VTermStringFragment frag) {
  if (frag.initial) {
    pane->title_accum_len = 0;
    pane->title_accum[0] = '\0';
  }
  size_t max_len = sizeof(pane->title_accum) - 1U;
  for (size_t i = 0; i < frag.len && pane->title_accum_len < max_len; i++) {
    unsigned char ch = (unsigned char)frag.str[i];
    if (ch < 0x20U || ch == 0x7fU)
      continue;
    pane->title_accum[pane->title_accum_len++] = (char)ch;
  }
  pane->title_accum[pane->title_accum_len] = '\0';

  if (frag.final) {
    memcpy(pane->title, pane->title_accum, pane->title_accum_len + 1U);
    if (pane->tab && pane->tab->mux) {
      pane->tab->mux->layout_gen++;
      pane->tab->mux->need_render = true;
    }
  }
}

static int on_vt_settermprop(VTermProp prop, VTermValue *val, void *user) {
  Pane *pane = user;
  if (!pane || !val)
    return 0;

  switch (prop) {
  case VTERM_PROP_CURSORVISIBLE:
    pane->cursor_visible = (val->boolean != 0);
    break;
  case VTERM_PROP_CURSORBLINK:
    pane->cursor_blink = (val->boolean != 0);
    break;
  case VTERM_PROP_CURSORSHAPE:
    pane->cursor_shape = val->number;
    break;
  case VTERM_PROP_ALTSCREEN:
    pane->altscreen = (val->boolean != 0);
    if (pane->altscreen) {
      pane->scroll_offset = 0;
      pane->copy.active = false;
      pane->copy.selecting = false;
    } else {
      pane_clear_alt_sixels(pane);
    }
    if (pane->tab && pane->tab->mux)
      pane->tab->mux->layout_gen++;
    break;
  case VTERM_PROP_REVERSE:
    pane->reverse_screen = (val->boolean != 0);
    break;
  case VTERM_PROP_FOCUSREPORT:
    pane->focus_report = (val->boolean != 0);
    break;
  case VTERM_PROP_MOUSE:
    pane->mouse_mode = val->number;
    break;
  case VTERM_PROP_TITLE:
    append_sanitized_frag(pane, val->string);
    return 1;
  default:
    return 0;
  }

  mark_pane_render(pane);
  return 1;
}

static int on_vt_bell(void *user) {
  Pane *pane = user;
  if (!pane)
    return 0;
  pane->bell_flash = true;
  pane->bell_count++;
  if (pane->tab && pane->tab->mux) {
    pane->tab->mux->layout_gen++;
    pane->tab->mux->need_render = true;
  }
  return 1;
}

static int on_vt_resize(int rows, int cols, void *user) {
  Pane *pane = user;
  if (!pane)
    return 0;
  pane->term_rows = rows;
  pane->term_cols = cols;
  mark_pane_render(pane);
  return 1;
}

static int on_vt_sb_pushline(int cols, const VTermScreenCell *cells,
                             void *user) {
  Pane *pane = user;
  if (!pane || !pane->scrollback)
    return 0;
  if (scrollback_push(pane->scrollback, cols, cells) < 0)
    return 0;

  size_t sb_n = scrollback_count(pane->scrollback);
  if (pane->scroll_offset > 0) {
    if (pane->scroll_offset < sb_n)
      pane->scroll_offset++;
    else
      pane->scroll_offset = sb_n;
  }
  if (pane->copy.active) {
    pane->copy.cursor_line--;
    if (pane->copy.cursor_line < -(int)sb_n)
      pane->copy.cursor_line = -(int)sb_n;
    pane->copy.anchor_line--;
    if (pane->copy.anchor_line < -(int)sb_n)
      pane->copy.anchor_line = -(int)sb_n;
  }
  if (pane->num_sixels > 0 && pane->tab && pane->tab->mux) {
    int ch = (pane->tab->mux->cell_h > 0) ? pane->tab->mux->cell_h : 16;
    int sb_limit = -(int)((pane->tab->mux->cfg &&
                           pane->tab->mux->cfg->scrollback_lines > 0)
                              ? pane->tab->mux->cfg->scrollback_lines
                              : MUX_DEFAULT_SCROLLBACK);
    size_t dst = 0;
    for (size_t i = 0; i < pane->num_sixels; i++) {
      PaneSixel *ps = &pane->sixels[i];
      if (!ps->altscreen) {
        ps->anchor_line--;
        int img_rows = (int)((ps->img->height + (uint32_t)ch - 1U) / (uint32_t)ch);
        if (ps->anchor_line + img_rows < sb_limit) {
          sixel_image_destroy(ps->img);
          continue;
        }
      }
    pane->sixels[dst++] = *ps;
    }
    pane->num_sixels = dst;
  }
  if (pane->num_prompts > 0 && pane->tab && pane->tab->mux) {
    int sb_limit = -(int)((pane->tab->mux->cfg &&
                           pane->tab->mux->cfg->scrollback_lines > 0)
                              ? pane->tab->mux->cfg->scrollback_lines
                              : MUX_DEFAULT_SCROLLBACK);
    size_t pdst = 0;
    for (size_t i = 0; i < pane->num_prompts; i++) {
      int ln = pane->prompt_lines[i] - 1;
      if (ln >= sb_limit)
        pane->prompt_lines[pdst++] = ln;
    }
    pane->num_prompts = pdst;
  }
  return 1;
}

static int on_vt_sb_popline(int cols, VTermScreenCell *cells, void *user) {
  Pane *pane = user;
  if (!pane || !pane->scrollback || !pane->vt)
    return 0;

  VTermColor def_fg, def_bg;
  vterm_state_get_default_colors(vterm_obtain_state(pane->vt), &def_fg,
                                 &def_bg);
  return scrollback_pop(pane->scrollback, cols, cells, def_fg, def_bg) == 1 ? 1
                                                                            : 0;
}

static int on_vt_sb_clear(void *user) {
  Pane *pane = user;
  if (!pane || !pane->scrollback)
    return 0;
  scrollback_clear(pane->scrollback);
  pane->scroll_offset = 0;
  if (pane->copy.active) {
    pane->copy.selecting = false;
    if (pane->copy.cursor_line < 0)
      pane->copy.cursor_line = 0;
    if (pane->copy.anchor_line < 0)
      pane->copy.anchor_line = 0;
  }
  {
    size_t dst = 0;
    for (size_t i = 0; i < pane->num_sixels; i++) {
      PaneSixel *ps = &pane->sixels[i];
      if (ps->anchor_line < 0) {
        sixel_image_destroy(ps->img);
        continue;
      }
      pane->sixels[dst++] = *ps;
    }
    pane->num_sixels = dst;
  }
  {
    size_t pdst = 0;
    for (size_t i = 0; i < pane->num_prompts; i++) {
      if (pane->prompt_lines[i] >= 0)
        pane->prompt_lines[pdst++] = pane->prompt_lines[i];
    }
    pane->num_prompts = pdst;
  }
  mark_pane_render(pane);
  return 1;
}

static int on_vt_dcs(const char *command, size_t commandlen,
                     VTermStringFragment frag, void *user) {
  Pane *pane = user;
  if (!pane || !pane->tab || !pane->tab->mux)
    return 0;
  Mux *mux = pane->tab->mux;

  if (frag.initial) {
    if (sixel_is_dcs_command(command, commandlen)) {
      uint32_t def_bg = mux->cfg ? mux->cfg->default_bg : 0x002E3440U;
      sixel_decoder_begin(&pane->sixel_dec, command, commandlen, def_bg);
      pane->sixel_active = true;
    } else {
      pane->sixel_active = false;
      return 0;
    }
  }

  if (!pane->sixel_active)
    return 0;

  if (frag.len > 0U && frag.str)
    sixel_decoder_feed(&pane->sixel_dec, frag.str, frag.len);

  if (frag.final) {
    pane->sixel_active = false;
    SixelImage *img = sixel_decoder_finish(&pane->sixel_dec);
    if (!img)
      return 1;

    VTermPos cpos = {0, 0};
    vterm_state_get_cursorpos(vterm_obtain_state(pane->vt), &cpos);

    if (pane->num_sixels >= SIXEL_MAX_IMAGES_PER_PANE) {
      sixel_image_destroy(pane->sixels[0].img);
      memmove(&pane->sixels[0], &pane->sixels[1],
              (SIXEL_MAX_IMAGES_PER_PANE - 1U) * sizeof(PaneSixel));
      pane->num_sixels = SIXEL_MAX_IMAGES_PER_PANE - 1U;
    }

    pane->sixels[pane->num_sixels++] = (PaneSixel){
        .id = (pane->tab && pane->tab->mux) ? ++pane->tab->mux->next_sixel_id
                                            : 0U,
        .img = img,
        .anchor_line = cpos.row,
        .anchor_col = cpos.col,
        .altscreen = pane->altscreen,
        .just_added = true,
    };

    int ch = (mux->cell_h > 0) ? mux->cell_h : 16;
    int img_rows = (int)((img->height + (uint32_t)ch - 1U) / (uint32_t)ch);
    if (img_rows < 1)
      img_rows = 1;
    pane->pending_sixel_newlines += img_rows;

    mux->layout_gen++;
    mux->need_render = true;
  }
  return 1;
}

static int on_vt_csi(const char *leader, const long args[], int argcount,
                     const char *intermed, char command, void *user) {
  Pane *pane = user;
  if (!pane || !pane->pty || !pane->tab || !pane->tab->mux)
    return 0;
  Mux *mux = pane->tab->mux;
  int cw = (mux->cell_w > 0) ? mux->cell_w : 8;
  int ch = (mux->cell_h > 0) ? mux->cell_h : 16;
  int pw = pane->term_cols * cw;
  int ph = pane->term_rows * ch;

  if (leader && strcmp(leader, "?") == 0 && (!intermed || !intermed[0]) &&
      command == 'S' && argcount >= 2) {
    long pi = CSI_ARG_IS_MISSING(args[0]) ? 0L : (long)CSI_ARG(args[0]);
    long pa = CSI_ARG_IS_MISSING(args[1]) ? 0L : (long)CSI_ARG(args[1]);
    char reply[64];
    if (pi == 1 && pa >= 1 && pa <= 3) {
      int n = snprintf(reply, sizeof(reply), "\x1b[?1;0;%uS", SIXEL_MAX_COLORS);
      if (n > 0)
        pty_write(pane->pty, reply, (size_t)n);
      return 1;
    }
    if (pi == 2 && pa >= 1 && pa <= 2) {
      int max_w = (pw > (int)SIXEL_MAX_WIDTH) ? (int)SIXEL_MAX_WIDTH : pw;
      int max_h = (ph > (int)SIXEL_MAX_HEIGHT) ? (int)SIXEL_MAX_HEIGHT : ph;
      int n = snprintf(reply, sizeof(reply), "\x1b[?2;0;%d;%dS", max_w, max_h);
      if (n > 0)
        pty_write(pane->pty, reply, (size_t)n);
      return 1;
    }
    return 0;
  }

  if ((!leader || !leader[0]) && (!intermed || !intermed[0]) &&
      command == 't' && argcount >= 1) {
    long op = CSI_ARG_IS_MISSING(args[0]) ? 0L : (long)CSI_ARG(args[0]);
    char reply[64];
    if (op == 14) {
      int n = snprintf(reply, sizeof(reply), "\x1b[4;%d;%dt", ph, pw);
      if (n > 0)
        pty_write(pane->pty, reply, (size_t)n);
      return 1;
    }
    if (op == 16) {
      int n = snprintf(reply, sizeof(reply), "\x1b[6;%d;%dt", ch, cw);
      if (n > 0)
        pty_write(pane->pty, reply, (size_t)n);
      return 1;
    }
    if (op == 18) {
      int n = snprintf(reply, sizeof(reply), "\x1b[8;%d;%dt", pane->term_rows,
                       pane->term_cols);
      if (n > 0)
        pty_write(pane->pty, reply, (size_t)n);
      return 1;
    }
  }
  return 0;
}

static int hex_val(char c) {
  if (c >= '0' && c <= '9')
    return c - '0';
  if (c >= 'a' && c <= 'f')
    return c - 'a' + 10;
  if (c >= 'A' && c <= 'F')
    return c - 'A' + 10;
  return -1;
}

static void handle_osc7_cwd(Pane *pane, const char *uri) {
  if (!uri || strncmp(uri, "file://", 7) != 0)
    return;
  const char *p = uri + 7;
  const char *slash = strchr(p, '/');
  if (!slash)
    return;

  char decoded[512];
  size_t di = 0;
  for (size_t i = 0; slash[i] != '\0' && di + 1U < sizeof(decoded); i++) {
    if (slash[i] == '%' && slash[i + 1] != '\0' && slash[i + 2] != '\0') {
      int hi = hex_val(slash[i + 1]);
      int lo = hex_val(slash[i + 2]);
      if (hi >= 0 && lo >= 0) {
        char b = (char)((hi << 4) | lo);
        if (b == '\0')
          return;
        decoded[di++] = b;
        i += 2U;
        continue;
      }
    }
    decoded[di++] = slash[i];
  }
  decoded[di] = '\0';
  if (decoded[0] == '/')
    snprintf(pane->cwd, sizeof(pane->cwd), "%s", decoded);
}

static void pane_record_prompt(Pane *pane, int line) {
  if (pane->num_prompts > 0 &&
      pane->prompt_lines[pane->num_prompts - 1U] == line)
    return;
  if (pane->num_prompts >= MUX_MAX_PROMPTS) {
    memmove(&pane->prompt_lines[0], &pane->prompt_lines[1],
            (MUX_MAX_PROMPTS - 1U) * sizeof(int));
    pane->num_prompts = MUX_MAX_PROMPTS - 1U;
  }
  pane->prompt_lines[pane->num_prompts++] = line;
}

static int on_vt_osc(int command, VTermStringFragment frag, void *user) {
  Pane *pane = user;
  if (!pane || !pane->tab || !pane->tab->mux)
    return 0;
  if (command != 7 && command != 133)
    return 0;

  if (frag.initial) {
    pane->osc_accum_len = 0;
    pane->osc_accum[0] = '\0';
  }
  size_t room = sizeof(pane->osc_accum) - 1U - pane->osc_accum_len;
  size_t copy_n = frag.len < room ? frag.len : room;
  if (copy_n > 0 && frag.str) {
    memcpy(pane->osc_accum + pane->osc_accum_len, frag.str, copy_n);
    pane->osc_accum_len += copy_n;
    pane->osc_accum[pane->osc_accum_len] = '\0';
  }
  if (!frag.final)
    return 1;

  if (command == 7) {
    handle_osc7_cwd(pane, pane->osc_accum);
    return 1;
  }

  /* command == 133: semantic prompt markers (A/B/C/D) */
  if (pane->osc_accum[0] == 'A' &&
      (pane->osc_accum[1] == '\0' || pane->osc_accum[1] == ';')) {
    VTermPos cpos = {0, 0};
    if (pane->vt)
      vterm_state_get_cursorpos(vterm_obtain_state(pane->vt), &cpos);
    pane_record_prompt(pane, cpos.row);

    Mux *mux = pane->tab->mux;
    if (mux->cfg && strcmp(mux->cfg->shell_integration, "disabled") != 0 &&
        strstr(mux->cfg->shell_integration, "no-cursor") == NULL) {
      if (pane->cursor_shape != mux->cfg->cursor_shape ||
          pane->cursor_blink != mux->cfg->cursor_blink) {
        pane->cursor_shape = mux->cfg->cursor_shape;
        pane->cursor_blink = mux->cfg->cursor_blink;
        mark_pane_render(pane);
      }
    }
  }
  return 1;
}

static const VTermStateFallbacks k_vt_fallbacks = {
    .osc = on_vt_osc,
    .csi = on_vt_csi,
    .dcs = on_vt_dcs,
};

static const VTermScreenCallbacks k_vtscreen_cbs = {
    .damage = on_vt_damage,
    .moverect = on_vt_moverect,
    .movecursor = on_vt_movecursor,
    .settermprop = on_vt_settermprop,
    .bell = on_vt_bell,
    .resize = on_vt_resize,
    .sb_pushline = on_vt_sb_pushline,
    .sb_popline = on_vt_sb_popline,
    .sb_clear = on_vt_sb_clear,
};

void mux_flush_sixel_newlines(Pane *pane) {
  if (!pane || !pane->vt)
    return;
  if (pane->pending_sixel_newlines > 0) {
    int count = pane->pending_sixel_newlines;
    pane->pending_sixel_newlines = 0;
    for (int i = 0; i < count; i++)
      vterm_input_write(pane->vt, "\r\n", 2U);
    if (pane->vtscreen)
      vterm_screen_flush_damage(pane->vtscreen);
  }
  for (size_t i = 0; i < pane->num_sixels; i++)
    pane->sixels[i].just_added = false;
}

static void on_pty_read(Pty *pty, const char *data, size_t len, void *userdata) {
  (void)pty;
  Pane *pane = userdata;
  if (!pane || !pane->vt || !pane->tab || !pane->tab->mux)
    return;

  vterm_input_write(pane->vt, data, len);
  mux_flush_sixel_newlines(pane);
  if (pane->vtscreen)
    vterm_screen_flush_damage(pane->vtscreen);

  mark_pane_render(pane);
}

static void mux_remove_pane(Mux *mux, Tab *tab, Pane *target);

static void on_pty_eof(Pty *pty, void *userdata) {
  Pane *pane = userdata;
  if (!pane || !pane->tab || !pane->tab->mux)
    return;
  if (pty_is_exited(pty))
    mux_remove_pane(pane->tab->mux, pane->tab, pane);
}

static void pane_destroy(Pane *pane) {
  if (!pane)
    return;
  if (pane->tab && pane->tab->mux) {
    Mux *mux = pane->tab->mux;
    if (mux->mouse_drag_pane == pane)
      mux->mouse_drag_pane = NULL;
    if (mux->vterm_grab_pane == pane) {
      mux->vterm_grab_pane = NULL;
      mux->vterm_grab_btn = 0;
    }
  }
  if (pane->pty) {
    pty_destroy(pane->pty);
    pane->pty = NULL;
  }
  if (pane->vt) {
    vterm_free(pane->vt);
    pane->vt = NULL;
    pane->vtscreen = NULL;
  }
  if (pane->scrollback) {
    scrollback_destroy(pane->scrollback);
    pane->scrollback = NULL;
  }
  for (size_t i = 0; i < pane->num_sixels; i++)
    sixel_image_destroy(pane->sixels[i].img);
  pane->num_sixels = 0;
  sixel_decoder_reset(&pane->sixel_dec);
  free(pane);
}

static void layout_free_pane_cb(void *pane, void *ud) {
  (void)ud;
  pane_destroy((Pane *)pane);
}

static void pane_apply_geometry(Pane *pane, int rows, int cols,
                                int start_col_px, int start_row_px, int cell_w,
                                int cell_h) {
  if (!pane)
    return;
  bool size_changed = (pane->term_rows != rows || pane->term_cols != cols);
  pane->term_rows = rows;
  pane->term_cols = cols;
  pane->start_col_px = start_col_px;
  pane->start_row_px = start_row_px;
  if (size_changed && pane->vt) {
    vterm_set_size(pane->vt, rows, cols);
    if (pane->vtscreen)
      vterm_screen_flush_damage(pane->vtscreen);
  }
  if (pane->pty) {
    pty_resize(pane->pty, (unsigned short)rows, (unsigned short)cols,
               (unsigned short)(cols * cell_w),
               (unsigned short)(rows * cell_h));
  }
}

static void apply_leaf_geometry_cb(LayoutNode *leaf, void *ud) {
  Tab *tab = ud;
  Pane *pane = leaf ? leaf->pane : NULL;
  if (!tab || !tab->mux || !pane)
    return;
  pane_apply_geometry(pane, leaf->rect.rows, leaf->rect.cols,
                      leaf->rect.col * tab->mux->cell_w,
                      leaf->rect.row * tab->mux->cell_h, tab->mux->cell_w,
                      tab->mux->cell_h);
}

static void tab_apply_layout(Tab *tab) {
  if (!tab || !tab->root || !tab->mux)
    return;
  LayoutRect area = {0, 0, tab->term_cols, tab->term_rows};
  layout_compute(tab->root, area);
  layout_foreach_leaf(tab->root, apply_leaf_geometry_cb, tab);
}

static void tab_set_active_pane(Tab *tab, Pane *next) {
  if (!tab || !next || tab->active_pane == next)
    return;

  Pane *prev = tab->active_pane;
  if (prev && prev->vt && prev->focus_report)
    vterm_state_focus_out(vterm_obtain_state(prev->vt));

  tab->active_pane = next;
  if (next->vt && next->focus_report)
    vterm_state_focus_in(vterm_obtain_state(next->vt));

  if (tab->mux) {
    tab->mux->layout_gen++;
    tab->mux->need_render = true;
  }
}

static void remove_empty_tab_locked(Mux *mux, size_t tab_idx) {
  if (tab_idx < mux->num_tabs) {
    if (tab_idx + 1U < mux->num_tabs) {
      memmove(&mux->tabs[tab_idx], &mux->tabs[tab_idx + 1U],
              (mux->num_tabs - tab_idx - 1U) * sizeof(Tab *));
    }
    mux->num_tabs--;
    if (mux->num_tabs == 0) {
      mux->active_tab = 0;
    } else if (tab_idx < mux->active_tab) {
      mux->active_tab--;
    } else if (tab_idx == mux->active_tab) {
      mux->active_tab = (tab_idx > 0) ? (tab_idx - 1U) : 0U;
      if (mux->active_tab >= mux->num_tabs)
        mux->active_tab = mux->num_tabs - 1U;
      Pane *np = mux_active_pane(mux);
      if (np && np->vt && np->focus_report)
        vterm_state_focus_in(vterm_obtain_state(np->vt));
    }
  }
  mux->mouse_drag_pane = NULL;
  mux->vterm_grab_pane = NULL;
  mux->vterm_grab_btn = 0;
  mux->layout_gen++;
  mux->need_render = true;
  if (mux->num_tabs == 0 && !mux->destroying && mux->on_empty)
    mux->on_empty(mux->userdata);
}

static void mux_remove_pane(Mux *mux, Tab *tab, Pane *target) {
  if (!mux || !tab || !target || !target->node)
    return;

  bool was_active_pane = (tab->active_pane == target);
  LayoutNode *surv_leaf = layout_remove(&tab->root, target->node);
  pane_destroy(target);

  if (tab->root && surv_leaf) {
    if (was_active_pane) {
      tab->active_pane = NULL;
      tab_set_active_pane(tab, (Pane *)surv_leaf->pane);
    }
    tab_apply_layout(tab);
    mux->layout_gen++;
    mux->need_render = true;
    return;
  }

  size_t tab_idx = mux->num_tabs;
  for (size_t i = 0; i < mux->num_tabs; i++) {
    if (mux->tabs[i] == tab) {
      tab_idx = i;
      break;
    }
  }
  free(tab);
  remove_empty_tab_locked(mux, tab_idx);
}

static void resolve_spawn_cwd(const Mux *mux, char *out, size_t cap) {
  if (!out || cap == 0)
    return;
  out[0] = '\0';
  if (!mux)
    return;

  const char *wd = (mux->cfg && mux->cfg->working_dir[0])
                       ? mux->cfg->working_dir
                       : "home";
  if (strcmp(wd, "active") == 0) {
    const Pane *ap = mux_active_pane(mux);
    if (ap) {
      if (ap->cwd[0] == '/') {
        snprintf(out, cap, "%s", ap->cwd);
        return;
      }
      if (ap->pty) {
        pid_t pid = pty_child_pid(ap->pty);
        if (pid > 0) {
          char proc_path[64];
          snprintf(proc_path, sizeof(proc_path), "/proc/%d/cwd", (int)pid);
          ssize_t n = readlink(proc_path, out, cap - 1U);
          if (n > 0) {
            out[(size_t)n] = '\0';
            if (out[0] == '/')
              return;
          }
          out[0] = '\0';
        }
      }
    }
  } else if (wd[0] == '/') {
    snprintf(out, cap, "%s", wd);
    return;
  }

  if (mux->opt_home && mux->opt_home[0] == '/')
    snprintf(out, cap, "%s", mux->opt_home);
}

static Pane *pane_create(Tab *tab, int rows, int cols, int start_col_px,
                         int start_row_px) {
  Mux *mux = tab->mux;
  if (rows < 1 || cols < 1)
    return NULL;

  Pane *pane = calloc(1, sizeof(*pane));
  if (!pane)
    return NULL;

  pane->tab = tab;
  pane->id = ++mux->next_pane_id;
  pane->term_rows = rows;
  pane->term_cols = cols;
  pane->start_col_px = start_col_px;
  pane->start_row_px = start_row_px;
  pane->cursor_visible = true;
  pane->cursor_shape = VTERM_PROP_CURSORSHAPE_BLOCK;

  size_t sb_cap =
      (mux->cfg && mux->cfg->scrollback_lines > 0) ? mux->cfg->scrollback_lines
                                                   : MUX_DEFAULT_SCROLLBACK;
  pane->scrollback = scrollback_create(sb_cap);
  if (!pane->scrollback) {
    free(pane);
    return NULL;
  }

  pane->vt = vterm_new(rows, cols);
  if (!pane->vt) {
    scrollback_destroy(pane->scrollback);
    free(pane);
    return NULL;
  }

  vterm_set_utf8(pane->vt, 1);
  vterm_output_set_callback(pane->vt, on_vterm_output, pane);

  VTermState *vtstate = vterm_obtain_state(pane->vt);
  VTermColor def_fg, def_bg;
  vterm_color_rgb(&def_fg, (uint8_t)((mux->cfg->default_fg >> 16) & 0xFFU),
                  (uint8_t)((mux->cfg->default_fg >> 8) & 0xFFU),
                  (uint8_t)(mux->cfg->default_fg & 0xFFU));
  vterm_color_rgb(&def_bg, (uint8_t)((mux->cfg->default_bg >> 16) & 0xFFU),
                  (uint8_t)((mux->cfg->default_bg >> 8) & 0xFFU),
                  (uint8_t)(mux->cfg->default_bg & 0xFFU));
  vterm_state_set_default_colors(vtstate, &def_fg, &def_bg);
  vterm_state_set_bold_highbright(vtstate, 1);

  static const uint32_t nord_ansi[16] = {
      0x3B4252U, 0xBF616AU, 0xA3BE8CU, 0xEBCB8BU,
      0x81A1C1U, 0xB48EADU, 0x88C0D0U, 0xE5E9F0U,
      0x4C566AU, 0xBF616AU, 0xA3BE8CU, 0xEBCB8BU,
      0x81A1C1U, 0xB48EADU, 0x8FBCBBU, 0xECEFF4U,
  };
  for (int i = 0; i < 16; i++) {
    VTermColor pcol;
    uint32_t c = nord_ansi[i];
    vterm_color_rgb(&pcol, (uint8_t)((c >> 16) & 0xFFU),
                    (uint8_t)((c >> 8) & 0xFFU), (uint8_t)(c & 0xFFU));
    vterm_state_set_palette_color(vtstate, i, &pcol);
  }

  pane->vtscreen = vterm_obtain_screen(pane->vt);
  vterm_screen_enable_altscreen(pane->vtscreen, 1);
  vterm_screen_enable_reflow(pane->vtscreen, true);
  vterm_screen_set_callbacks(pane->vtscreen, &k_vtscreen_cbs, pane);
  vterm_screen_set_unrecognised_fallbacks(pane->vtscreen, &k_vt_fallbacks, pane);
  vterm_screen_set_damage_merge(pane->vtscreen, VTERM_DAMAGE_ROW);
  vterm_screen_reset(pane->vtscreen, 1);
  if (mux->cfg) {
    pane->cursor_shape = mux->cfg->cursor_shape;
    pane->cursor_blink = mux->cfg->cursor_blink;
  }

  char spawn_cwd[512];
  resolve_spawn_cwd(mux, spawn_cwd, sizeof(spawn_cwd));
  PtySpawnOpts opts = mux->spawn_opts;
  if (spawn_cwd[0] == '/') {
    opts.cwd = spawn_cwd;
    snprintf(pane->cwd, sizeof(pane->cwd), "%s", spawn_cwd);
  }

  pane->pty = pty_spawn(mux->el, (unsigned short)rows, (unsigned short)cols,
                        (unsigned short)(cols * mux->cell_w),
                        (unsigned short)(rows * mux->cell_h), &opts,
                        on_pty_read, on_pty_eof, pane);
  if (!pane->pty) {
    vterm_free(pane->vt);
    scrollback_destroy(pane->scrollback);
    free(pane);
    return NULL;
  }

  LOG_INFO("Pane spawned (PID %d), %dx%d at (%dpx,%dpx).\n",
           (int)pty_child_pid(pane->pty), cols, rows, start_col_px,
           start_row_px);
  return pane;
}

static char *xstrdup(const char *s) { return s ? strdup(s) : NULL; }

Mux *mux_create(Eloop *el, const AppConfig *cfg, uint32_t screen_w,
                uint32_t screen_h, int cell_w, int cell_h,
                const PtySpawnOpts *spawn_opts, mux_empty_cb on_empty,
                void *userdata) {
  if (!el || !cfg || !spawn_opts || cell_w <= 0 || cell_h <= 0)
    return NULL;

  TermMetrics tm =
      app_compute_metrics(screen_w, screen_h, cell_w, cell_h, cfg);
  int cols = tm.grid_cols;
  int rows = tm.grid_rows;
  if (cols < 2 || rows < 1) {
    LOG_FATAL("Grid too small: %dx%d\n", cols, rows);
    return NULL;
  }

  Mux *mux = calloc(1, sizeof(*mux));
  if (!mux)
    return NULL;

  mux->el = el;
  mux->cfg = cfg;
  mux->screen_w = screen_w;
  mux->screen_h = screen_h;
  mux->cell_w = cell_w;
  mux->cell_h = cell_h;
  mux->on_empty = on_empty;
  mux->userdata = userdata;
  mux->layout_gen = 1;

  mux->opt_user = xstrdup(spawn_opts->user);
  mux->opt_home = xstrdup(spawn_opts->home);
  mux->opt_shell = xstrdup(spawn_opts->shell);
  mux->opt_cwd = xstrdup(spawn_opts->cwd);
  mux->opt_si = xstrdup(spawn_opts->shell_integration);
  mux->opt_datadir = xstrdup(spawn_opts->datadir);
  mux->opt_sock = xstrdup(spawn_opts->ipc_sock_path);

  mux->spawn_opts = *spawn_opts;
  mux->spawn_opts.user = mux->opt_user;
  mux->spawn_opts.home = mux->opt_home;
  mux->spawn_opts.shell = mux->opt_shell;
  mux->spawn_opts.cwd = mux->opt_cwd;
  mux->spawn_opts.shell_integration = mux->opt_si;
  mux->spawn_opts.datadir = mux->opt_datadir;
  mux->spawn_opts.ipc_sock_path = mux->opt_sock;

  mux->cap_tabs = 8;
  mux->tabs = calloc(mux->cap_tabs, sizeof(Tab *));
  if (!mux->tabs) {
    mux_destroy(mux);
    return NULL;
  }

  if (mux_new_tab(mux) < 0) {
    mux_destroy(mux);
    return NULL;
  }

  return mux;
}

void mux_destroy(Mux *mux) {
  if (!mux)
    return;

  mux->destroying = true;
  for (size_t i = 0; i < mux->num_tabs; i++) {
    Tab *tab = mux->tabs[i];
    if (!tab)
      continue;
    layout_destroy(tab->root, layout_free_pane_cb, NULL);
    free(tab);
  }
  free(mux->tabs);
  free(mux->clipboard);
  free(mux->opt_user);
  free(mux->opt_home);
  free(mux->opt_shell);
  free(mux->opt_cwd);
  free(mux->opt_si);
  free(mux->opt_datadir);
  free(mux->opt_sock);
  free(mux);
}

static void mux_switch_to_tab(Mux *mux, size_t next_idx) {
  if (!mux || next_idx >= mux->num_tabs)
    return;
  if (mux->active_tab < mux->num_tabs && mux->tabs[mux->active_tab]) {
    Pane *oldp = mux->tabs[mux->active_tab]->active_pane;
    if (oldp && oldp->vt && oldp->focus_report)
      vterm_state_focus_out(vterm_obtain_state(oldp->vt));
  }
  mux->active_tab = next_idx;
  mux->mouse_drag_pane = NULL;
  mux->vterm_grab_pane = NULL;
  mux->vterm_grab_btn = 0;
  Pane *newp = mux->tabs[next_idx] ? mux->tabs[next_idx]->active_pane : NULL;
  if (newp && newp->vt && newp->focus_report)
    vterm_state_focus_in(vterm_obtain_state(newp->vt));
  mux->layout_gen++;
  mux->need_render = true;
}

int mux_new_tab(Mux *mux) {
  if (!mux)
    return -EINVAL;

  if (mux->num_tabs == mux->cap_tabs) {
    size_t new_cap = mux->cap_tabs ? (mux->cap_tabs * 2U) : 8U;
    Tab **nt = realloc(mux->tabs, new_cap * sizeof(Tab *));
    if (!nt)
      return -ENOMEM;
    mux->tabs = nt;
    mux->cap_tabs = new_cap;
  }

  TermMetrics tm = app_compute_metrics(mux->screen_w, mux->screen_h,
                                       mux->cell_w, mux->cell_h, mux->cfg);
  int total_cols = tm.grid_cols;
  int rows = tm.grid_rows;

  Tab *tab = calloc(1, sizeof(*tab));
  if (!tab)
    return -ENOMEM;

  tab->mux = mux;
  tab->id = ++mux->next_tab_id;
  tab->term_cols = total_cols;
  tab->term_rows = rows;

  Pane *pane = pane_create(tab, rows, total_cols, 0, 0);
  if (!pane) {
    free(tab);
    return -1;
  }

  tab->root = layout_create_leaf(pane);
  if (!tab->root) {
    pane_destroy(pane);
    free(tab);
    return -ENOMEM;
  }
  pane->node = tab->root;
  tab->active_pane = pane;
  tab_apply_layout(tab);

  size_t next_idx = mux->num_tabs;
  mux->tabs[next_idx] = tab;
  mux->num_tabs++;
  mux_switch_to_tab(mux, next_idx);
  return 0;
}

int mux_next_tab(Mux *mux) {
  if (!mux || mux->num_tabs == 0)
    return -EINVAL;
  mux_switch_to_tab(mux, (mux->active_tab + 1U) % mux->num_tabs);
  return 0;
}

int mux_prev_tab(Mux *mux) {
  if (!mux || mux->num_tabs == 0)
    return -EINVAL;
  mux_switch_to_tab(mux, (mux->active_tab + mux->num_tabs - 1U) % mux->num_tabs);
  return 0;
}

int mux_select_tab(Mux *mux, size_t index) {
  if (!mux || mux->num_tabs == 0 || index >= mux->num_tabs)
    return -EINVAL;
  if (mux->active_tab == index)
    return 0;
  mux_switch_to_tab(mux, index);
  return 0;
}

static int mux_split_active(Mux *mux, LayoutKind kind) {
  if (!mux || mux->num_tabs == 0)
    return -EINVAL;

  Tab *tab = mux->tabs[mux->active_tab];
  Pane *cur = tab ? tab->active_pane : NULL;
  if (!tab || !cur || !cur->node)
    return -EINVAL;

  if (kind == LAYOUT_SPLIT_V && cur->term_cols < 8)
    return -EINVAL;
  if (kind == LAYOUT_SPLIT_H && cur->term_rows < 4)
    return -EINVAL;

  int child_cols =
      (kind == LAYOUT_SPLIT_V) ? (cur->term_cols - cur->term_cols / 2)
                               : cur->term_cols;
  int child_rows =
      (kind == LAYOUT_SPLIT_H) ? (cur->term_rows - cur->term_rows / 2)
                               : cur->term_rows;

  Pane *np = pane_create(tab, child_rows, child_cols, 0, 0);
  if (!np)
    return -1;

  LayoutNode *new_leaf = layout_split(&tab->root, cur->node, kind, np);
  if (!new_leaf) {
    pane_destroy(np);
    return -ENOMEM;
  }
  np->node = new_leaf;

  tab_set_active_pane(tab, np);
  tab_apply_layout(tab);
  mux->layout_gen++;
  mux->need_render = true;
  return 0;
}

int mux_split_v(Mux *mux) { return mux_split_active(mux, LAYOUT_SPLIT_V); }

int mux_split_h(Mux *mux) { return mux_split_active(mux, LAYOUT_SPLIT_H); }

int mux_focus_dir(Mux *mux, MuxDir dir) {
  if (!mux || mux->num_tabs == 0)
    return -EINVAL;
  Tab *tab = mux->tabs[mux->active_tab];
  if (!tab || !tab->root || !tab->active_pane || !tab->active_pane->node)
    return -EINVAL;

  LayoutNode *nbr = layout_find_neighbor(tab->root, tab->active_pane->node, dir);
  if (!nbr || !nbr->pane)
    return -ENOENT;

  tab_set_active_pane(tab, (Pane *)nbr->pane);
  return 0;
}

int mux_resize_pane(Mux *mux, MuxDir dir) {
  if (!mux || mux->num_tabs == 0)
    return -EINVAL;
  Tab *tab = mux->tabs[mux->active_tab];
  if (!tab || !tab->active_pane || !tab->active_pane->node)
    return -EINVAL;

  int rc = layout_resize_pane(tab->active_pane->node, dir,
                              MUX_SPLIT_RESIZE_STEP);
  if (rc < 0)
    return rc;

  tab_apply_layout(tab);
  mux->layout_gen++;
  mux->need_render = true;
  return 0;
}

int mux_close_active_pane(Mux *mux) {
  if (!mux || mux->num_tabs == 0)
    return -EINVAL;
  Tab *tab = mux->tabs[mux->active_tab];
  if (!tab || !tab->active_pane)
    return -EINVAL;
  mux_remove_pane(mux, tab, tab->active_pane);
  return 0;
}

int mux_close_active_tab(Mux *mux) {
  if (!mux || mux->num_tabs == 0 || mux->active_tab >= mux->num_tabs)
    return -EINVAL;
  size_t tab_idx = mux->active_tab;
  Tab *tab = mux->tabs[tab_idx];
  if (tab) {
    layout_destroy(tab->root, layout_free_pane_cb, NULL);
    free(tab);
  }
  remove_empty_tab_locked(mux, tab_idx);
  return 0;
}

int mux_resize(Mux *mux, uint32_t screen_w, uint32_t screen_h, int cell_w,
               int cell_h) {
  if (!mux || cell_w <= 0 || cell_h <= 0)
    return -EINVAL;

  TermMetrics tm =
      app_compute_metrics(screen_w, screen_h, cell_w, cell_h, mux->cfg);
  int total_cols = tm.grid_cols;
  int total_rows = tm.grid_rows;
  if (total_cols < 4 || total_rows < 4)
    return -EINVAL;

  mux->screen_w = screen_w;
  mux->screen_h = screen_h;
  mux->cell_w = cell_w;
  mux->cell_h = cell_h;

  for (size_t i = 0; i < mux->num_tabs; i++) {
    Tab *tab = mux->tabs[i];
    if (!tab)
      continue;
    tab->term_cols = total_cols;
    tab->term_rows = total_rows;
    tab_apply_layout(tab);
  }

  mux->layout_gen++;
  mux->need_render = true;
  return 0;
}

static void clamp_copy_viewport(Pane *pane) {
  size_t old_off = pane->scroll_offset;
  size_t sb_n = scrollback_count(pane->scrollback);
  int min_line = -(int)sb_n;
  int max_line = pane->term_rows - 1;

  if (pane->copy.cursor_line < min_line)
    pane->copy.cursor_line = min_line;
  if (pane->copy.cursor_line > max_line)
    pane->copy.cursor_line = max_line;

  if (pane->copy.cursor_col < 0)
    pane->copy.cursor_col = 0;
  if (pane->copy.cursor_col >= pane->term_cols)
    pane->copy.cursor_col = pane->term_cols - 1;

  int screen_r = pane->copy.cursor_line + (int)pane->scroll_offset;
  if (screen_r < 0) {
    pane->scroll_offset = (size_t)(-pane->copy.cursor_line);
  } else if (screen_r >= pane->term_rows) {
    int needed = (pane->term_rows - 1) - pane->copy.cursor_line;
    pane->scroll_offset = needed > 0 ? (size_t)needed : 0;
  }
  if (pane->scroll_offset > sb_n)
    pane->scroll_offset = sb_n;
  if (pane->scroll_offset != old_off && pane->tab && pane->tab->mux)
    pane->tab->mux->layout_gen++;
}

static int scroll_pane_up(Mux *mux, Pane *pane, int lines) {
  if (!mux || !pane || lines <= 0)
    return -EINVAL;
  size_t sb_n = scrollback_count(pane->scrollback);
  size_t next = pane->scroll_offset + (size_t)lines;
  if (next > sb_n)
    next = sb_n;
  if (next != pane->scroll_offset) {
    pane->scroll_offset = next;
    mux->layout_gen++;
    mux->need_render = true;
  }
  return 0;
}

static int scroll_pane_down(Mux *mux, Pane *pane, int lines) {
  if (!mux || !pane || lines <= 0)
    return -EINVAL;
  size_t next =
      (pane->scroll_offset > (size_t)lines) ? (pane->scroll_offset - (size_t)lines)
                                            : 0;
  if (next != pane->scroll_offset) {
    pane->scroll_offset = next;
    mux->layout_gen++;
    mux->need_render = true;
  }
  return 0;
}

int mux_scroll_up(Mux *mux, int lines) {
  return scroll_pane_up(mux, mux_active_pane(mux), lines);
}

int mux_scroll_down(Mux *mux, int lines) {
  return scroll_pane_down(mux, mux_active_pane(mux), lines);
}

int mux_scroll_top(Mux *mux) {
  Pane *pane = mux_active_pane(mux);
  if (!pane)
    return -EINVAL;
  size_t sb_n = scrollback_count(pane->scrollback);
  if (pane->scroll_offset != sb_n) {
    pane->scroll_offset = sb_n;
    mux->layout_gen++;
    mux->need_render = true;
  }
  return 0;
}

int mux_scroll_bottom(Mux *mux) {
  Pane *pane = mux_active_pane(mux);
  if (!pane)
    return -EINVAL;
  if (pane->scroll_offset != 0) {
    pane->scroll_offset = 0;
    mux->layout_gen++;
    mux->need_render = true;
  }
  return 0;
}

int mux_jump_prompt(Mux *mux, int dir) {
  Pane *pane = mux_active_pane(mux);
  if (!pane || dir == 0)
    return -EINVAL;

  size_t sb_n = scrollback_count(pane->scrollback);
  int cur_top = -(int)pane->scroll_offset;
  bool found = false;
  int target = cur_top;

  if (dir < 0) {
    for (size_t i = 0; i < pane->num_prompts; i++) {
      int ln = pane->prompt_lines[i];
      if (ln < cur_top && (!found || ln > target)) {
        target = ln;
        found = true;
      }
    }
    if (!found)
      return -ENOENT;
  } else {
    for (size_t i = 0; i < pane->num_prompts; i++) {
      int ln = pane->prompt_lines[i];
      if (ln > cur_top && (!found || ln < target)) {
        target = ln;
        found = true;
      }
    }
    if (!found || target >= 0)
      target = 0;
  }

  size_t next_off = (target < 0) ? (size_t)(-target) : 0U;
  if (next_off > sb_n)
    next_off = sb_n;
  if (next_off != pane->scroll_offset) {
    pane->scroll_offset = next_off;
    mux->layout_gen++;
    mux->need_render = true;
  }
  return 0;
}

int mux_enter_copy_mode(Mux *mux) {
  Pane *pane = mux_active_pane(mux);
  if (!pane)
    return -EINVAL;

  VTermPos cpos = {0, 0};
  if (pane->vt)
    vterm_state_get_cursorpos(vterm_obtain_state(pane->vt), &cpos);

  int start_line = cpos.row - (int)pane->scroll_offset;
  if (pane->scroll_offset > 0) {
    start_line = (pane->term_rows / 2) - (int)pane->scroll_offset;
  }

  pane->copy.active = true;
  pane->copy.selecting = false;
  pane->copy.search_input = false;
  pane->copy.search_no_match = false;
  pane->copy.cursor_line = start_line;
  pane->copy.cursor_col = cpos.col;
  pane->copy.anchor_line = start_line;
  pane->copy.anchor_col = cpos.col;
  pane->mouse_sel.active = false;
  clamp_copy_viewport(pane);
  mux->layout_gen++;
  mux->need_render = true;
  return 0;
}

void mux_exit_copy_mode(Mux *mux) {
  Pane *pane = mux_active_pane(mux);
  if (!pane || !pane->copy.active)
    return;
  pane->copy.active = false;
  pane->copy.selecting = false;
  pane->copy.search_input = false;
  pane->copy.search_no_match = false;
  pane->scroll_offset = 0;
  mux->layout_gen++;
  mux->need_render = true;
}

bool mux_in_copy_mode(const Mux *mux) {
  Pane *pane = mux_active_pane(mux);
  return pane && pane->copy.active;
}

static size_t encode_utf8(uint32_t cp, char out[4]) {
  if (cp <= 0x7FU) {
    out[0] = (char)cp;
    return 1;
  } else if (cp <= 0x7FFU) {
    out[0] = (char)(0xC0U | (cp >> 6));
    out[1] = (char)(0x80U | (cp & 0x3FU));
    return 2;
  } else if (cp <= 0xFFFFU) {
    out[0] = (char)(0xE0U | (cp >> 12));
    out[1] = (char)(0x80U | ((cp >> 6) & 0x3FU));
    out[2] = (char)(0x80U | (cp & 0x3FU));
    return 3;
  } else if (cp <= 0x10FFFFU) {
    out[0] = (char)(0xF0U | (cp >> 18));
    out[1] = (char)(0x80U | ((cp >> 12) & 0x3FU));
    out[2] = (char)(0x80U | ((cp >> 6) & 0x3FU));
    out[3] = (char)(0x80U | (cp & 0x3FU));
    return 4;
  }
  return 0;
}

static bool buf_append(char **buf, size_t *len, size_t *cap, const char *s,
                       size_t n) {
  if (*len + n + 1U > *cap) {
    size_t ncap = (*cap == 0) ? 256U : (*cap * 2U);
    while (ncap < *len + n + 1U)
      ncap *= 2U;
    char *nb = realloc(*buf, ncap);
    if (!nb)
      return false;
    *buf = nb;
    *cap = ncap;
  }
  if (n > 0)
    memcpy(*buf + *len, s, n);
  *len += n;
  (*buf)[*len] = '\0';
  return true;
}

static void ordered_rect_bounds(int l1, int c1, int l2, int c2, int *s_line,
                                int *s_col, int *e_line, int *e_col) {
  if (l1 > l2 || (l1 == l2 && c1 > c2)) {
    *s_line = l2;
    *s_col = c2;
    *e_line = l1;
    *e_col = c1;
  } else {
    *s_line = l1;
    *s_col = c1;
    *e_line = l2;
    *e_col = c2;
  }
}

static bool cell_in_rect(int line, int col, int l1, int c1, int l2, int c2) {
  int sl = 0, sc = 0, el = 0, ec = 0;
  ordered_rect_bounds(l1, c1, l2, c2, &sl, &sc, &el, &ec);
  if (line < sl || line > el)
    return false;
  if (line == sl && col < sc)
    return false;
  if (line == el && col > ec)
    return false;
  return true;
}

bool pane_cell_selected(const Pane *pane, int logical_line, int col) {
  if (!pane)
    return false;
  if (pane->copy.active && pane->copy.selecting &&
      cell_in_rect(logical_line, col, pane->copy.anchor_line,
                   pane->copy.anchor_col, pane->copy.cursor_line,
                   pane->copy.cursor_col)) {
    return true;
  }
  if (pane->mouse_sel.active &&
      cell_in_rect(logical_line, col, pane->mouse_sel.anchor_line,
                   pane->mouse_sel.anchor_col, pane->mouse_sel.end_line,
                   pane->mouse_sel.end_col)) {
    return true;
  }
  return false;
}

bool pane_copy_cell_selected(const Pane *pane, int logical_line, int col) {
  return pane_cell_selected(pane, logical_line, col);
}

int pane_get_logical_cell(const Pane *pane, int logical_line, int col,
                          VTermScreenCell *out_cell) {
  if (!pane || !out_cell || !pane->vt || !pane->vtscreen)
    return -EINVAL;

  if (logical_line >= 0 && logical_line < pane->term_rows) {
    if (col < 0 || col >= pane->term_cols) {
      memset(out_cell, 0, sizeof(*out_cell));
      out_cell->width = 1;
      vterm_state_get_default_colors(vterm_obtain_state(pane->vt),
                                     &out_cell->fg, &out_cell->bg);
      return 0;
    }
    vterm_screen_get_cell(pane->vtscreen,
                          (VTermPos){.row = logical_line, .col = col},
                          out_cell);
    return 0;
  }

  if (logical_line < 0) {
    size_t age = (size_t)(-1 - logical_line);
    const ScrollbackLine *sb = scrollback_get_line(pane->scrollback, age);
    if (sb && col >= 0 && col < sb->cols && sb->cells) {
      *out_cell = sb->cells[col];
      return 0;
    }
  }

  memset(out_cell, 0, sizeof(*out_cell));
  out_cell->width = 1;
  vterm_state_get_default_colors(vterm_obtain_state(pane->vt), &out_cell->fg,
                                 &out_cell->bg);
  return 0;
}

static int yank_range_to_clipboard(Mux *mux, const Pane *pane, int sl, int sc,
                                   int el, int ec) {
  if (!mux || !pane)
    return -EINVAL;

  char *out = NULL;
  size_t out_len = 0;
  size_t out_cap = 0;

  for (int line = sl; line <= el; line++) {
    int c_start = (line == sl) ? sc : 0;
    int c_end = (line == el) ? ec : (pane->term_cols - 1);
    if (c_start < 0)
      c_start = 0;
    if (c_end >= pane->term_cols)
      c_end = pane->term_cols - 1;

    size_t line_start_len = out_len;
    size_t last_nonspace_len = out_len;

    for (int col = c_start; col <= c_end; col++) {
      VTermScreenCell cell;
      if (pane_get_logical_cell(pane, line, col, &cell) < 0)
        continue;
      if (cell.width == 0)
        continue;

      uint32_t cp = cell.chars[0];
      if (cp == 0)
        cp = ' ';

      char utf8[4];
      size_t n = encode_utf8(cp, utf8);
      if (!buf_append(&out, &out_len, &out_cap, utf8, n)) {
        free(out);
        return -ENOMEM;
      }

      if (cp != ' ') {
        for (size_t k = 1; k < VTERM_MAX_CHARS_PER_CELL && cell.chars[k] != 0;
             k++) {
          char cbuf[4];
          size_t cn = encode_utf8(cell.chars[k], cbuf);
          if (!buf_append(&out, &out_len, &out_cap, cbuf, cn)) {
            free(out);
            return -ENOMEM;
          }
        }
        last_nonspace_len = out_len;
      }
    }

    if (out_len > last_nonspace_len && line_start_len <= last_nonspace_len) {
      out_len = last_nonspace_len;
      if (out)
        out[out_len] = '\0';
    }

    if (line < el) {
      if (!buf_append(&out, &out_len, &out_cap, "\n", 1)) {
        free(out);
        return -ENOMEM;
      }
    }
  }

  free(mux->clipboard);
  mux->clipboard = out;
  mux->clipboard_len = out_len;
  return 0;
}

int mux_copy_yank(Mux *mux) {
  Pane *pane = mux_active_pane(mux);
  if (!mux || !pane)
    return -EINVAL;

  if (!pane->copy.active) {
    if (!pane->mouse_sel.active)
      return -EINVAL;
    int sl = 0, sc = 0, el = 0, ec = 0;
    ordered_rect_bounds(pane->mouse_sel.anchor_line,
                        pane->mouse_sel.anchor_col, pane->mouse_sel.end_line,
                        pane->mouse_sel.end_col, &sl, &sc, &el, &ec);
    int rc = yank_range_to_clipboard(mux, pane, sl, sc, el, ec);
    if (rc < 0)
      return rc;
    pane->mouse_sel.active = false;
    mux->need_render = true;
    return 0;
  }

  int sl = 0, sc = 0, el = 0, ec = 0;
  if (pane->copy.selecting) {
    ordered_rect_bounds(pane->copy.anchor_line, pane->copy.anchor_col,
                        pane->copy.cursor_line, pane->copy.cursor_col, &sl, &sc,
                        &el, &ec);
  } else {
    sl = el = pane->copy.cursor_line;
    sc = ec = pane->copy.cursor_col;
  }

  int rc = yank_range_to_clipboard(mux, pane, sl, sc, el, ec);
  if (rc < 0)
    return rc;

  mux_exit_copy_mode(mux);
  return 0;
}

int mux_set_clipboard(Mux *mux, const char *utf8, size_t len) {
  if (!mux || (!utf8 && len > 0))
    return -EINVAL;
  char *copy = calloc(len + 1U, 1);
  if (!copy)
    return -ENOMEM;
  if (len > 0)
    memcpy(copy, utf8, len);
  free(mux->clipboard);
  mux->clipboard = copy;
  mux->clipboard_len = len;
  return 0;
}

const char *mux_clipboard(const Mux *mux, size_t *out_len) {
  if (!mux) {
    if (out_len)
      *out_len = 0;
    return "";
  }
  if (out_len)
    *out_len = mux->clipboard_len;
  return mux->clipboard ? mux->clipboard : "";
}

int mux_paste(Mux *mux) {
  Pane *pane = mux_active_pane(mux);
  if (!mux || !pane || !pane->vt || !pane->pty)
    return -EINVAL;
  if (!mux->clipboard || mux->clipboard_len == 0)
    return 0;

  if (pane->copy.active)
    mux_exit_copy_mode(mux);
  pane->scroll_offset = 0;
  pane->bell_flash = false;

  vterm_keyboard_start_paste(pane->vt);
  int rc = pty_write(pane->pty, mux->clipboard, mux->clipboard_len);
  vterm_keyboard_end_paste(pane->vt);

  mux->need_render = true;
  return rc;
}

int mux_feed_input(Mux *mux, const char *data, size_t len) {
  Pane *pane = mux_active_pane(mux);
  if (!pane || !pane->pty)
    return -EPIPE;
  return pty_write(pane->pty, data, len);
}

static bool ci_utf8_prefix(const char *hay, size_t hay_rem,
                           const char *needle, size_t needle_len) {
  if (hay_rem < needle_len)
    return false;
  for (size_t i = 0; i < needle_len; i++) {
    unsigned char a = (unsigned char)hay[i];
    unsigned char b = (unsigned char)needle[i];
    if (a < 0x80U && b < 0x80U) {
      if (tolower(a) != tolower(b))
        return false;
    } else if (a != b) {
      return false;
    }
  }
  return true;
}

static bool search_line_col(const Pane *pane, int line, const char *query,
                            size_t qlen, int min_col, int max_col,
                            bool forward, int *out_col) {
  if (!pane || !query || qlen == 0 || pane->term_cols <= 0)
    return false;

  int ncols = pane->term_cols;
  char *text = malloc((size_t)ncols * 4U + 1U);
  int *byte_col = malloc(((size_t)ncols * 4U + 1U) * sizeof(int));
  if (!text || !byte_col) {
    free(text);
    free(byte_col);
    return false;
  }

  size_t len = 0;
  for (int col = 0; col < ncols; col++) {
    VTermScreenCell cell;
    if (pane_get_logical_cell(pane, line, col, &cell) < 0)
      continue;
    if (cell.width == 0)
      continue;
    uint32_t cp = cell.chars[0];
    if (cp == 0)
      cp = ' ';
    char utf8[4];
    size_t n = encode_utf8(cp, utf8);
    for (size_t k = 0; k < n; k++) {
      byte_col[len] = col;
      text[len++] = utf8[k];
    }
  }
  text[len] = '\0';

  bool found = false;
  if (len >= qlen) {
    if (forward) {
      for (size_t pos = 0; pos <= len - qlen; pos++) {
        int col = byte_col[pos];
        if (col < min_col || col > max_col)
          continue;
        if (ci_utf8_prefix(text + pos, len - pos, query, qlen)) {
          *out_col = col;
          found = true;
          break;
        }
      }
    } else {
      for (size_t pos = len - qlen + 1U; pos > 0; pos--) {
        size_t idx = pos - 1U;
        int col = byte_col[idx];
        if (col < min_col || col > max_col)
          continue;
        if (ci_utf8_prefix(text + idx, len - idx, query, qlen)) {
          *out_col = col;
          found = true;
          break;
        }
      }
    }
  }

  free(text);
  free(byte_col);
  return found;
}

static void pane_run_search(Pane *pane, bool forward, bool skip_current) {
  if (!pane || pane->copy.search_len == 0)
    return;

  int min_line = -(int)scrollback_count(pane->scrollback);
  int max_line = pane->term_rows - 1;
  int total = max_line - min_line + 1;
  if (total <= 0)
    return;

  int start_line = pane->copy.cursor_line;
  int start_col = pane->copy.cursor_col;
  int found_line = start_line;
  int found_col = start_col;
  bool found = false;

  for (int step = 0; step <= total; step++) {
    int offset = forward ? step : -step;
    int idx = (start_line - min_line + offset) % total;
    if (idx < 0)
      idx += total;
    int line = min_line + idx;

    int cmin = 0;
    int cmax = pane->term_cols - 1;
    if (step == 0 && skip_current) {
      if (forward)
        cmin = start_col + 1;
      else
        cmax = start_col - 1;
    } else if (step == total && skip_current) {
      if (forward)
        cmax = start_col;
      else
        cmin = start_col;
    }

    if (cmin <= cmax &&
        search_line_col(pane, line, pane->copy.search_query,
                        pane->copy.search_len, cmin, cmax, forward,
                        &found_col)) {
      found_line = line;
      found = true;
      break;
    }
  }

  pane->copy.search_no_match = !found;
  if (found) {
    pane->copy.cursor_line = found_line;
    pane->copy.cursor_col = found_col;
    clamp_copy_viewport(pane);
  }
}

static void handle_copy_mode_key(Mux *mux, Pane *pane,
                                 const InputKeyEvent *ev) {
  uint32_t mods = ev->mods & ~(uint32_t)INPUT_MOD_LOCK;
  xkb_keysym_t sym = ev->keysym;

  if (pane->copy.search_input) {
    if (sym == XKB_KEY_Escape) {
      pane->copy.search_input = false;
      mux->need_render = true;
      return;
    }
    if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) {
      pane->copy.search_input = false;
      pane_run_search(pane, pane->copy.search_forward, false);
      mux->need_render = true;
      return;
    }
    if (sym == XKB_KEY_BackSpace) {
      while (pane->copy.search_len > 0 &&
             ((unsigned char)pane->copy.search_query[pane->copy.search_len - 1U] &
              0xC0U) == 0x80U) {
        pane->copy.search_len--;
      }
      if (pane->copy.search_len > 0)
        pane->copy.search_len--;
      pane->copy.search_query[pane->copy.search_len] = '\0';
      pane->copy.search_no_match = false;
      mux->need_render = true;
      return;
    }
    if (ev->codepoint >= 0x20U && (mods & ~(uint32_t)INPUT_MOD_SHIFT) == 0) {
      char utf8[4];
      size_t n = encode_utf8(ev->codepoint, utf8);
      if (n > 0 &&
          pane->copy.search_len + n < sizeof(pane->copy.search_query)) {
        memcpy(pane->copy.search_query + pane->copy.search_len, utf8, n);
        pane->copy.search_len += n;
        pane->copy.search_query[pane->copy.search_len] = '\0';
        pane->copy.search_no_match = false;
        mux->need_render = true;
      }
    }
    return;
  }

  if (sym == XKB_KEY_slash && (mods & ~(uint32_t)INPUT_MOD_SHIFT) == 0) {
    pane->copy.search_input = true;
    pane->copy.search_forward = true;
    pane->copy.search_len = 0;
    pane->copy.search_query[0] = '\0';
    pane->copy.search_no_match = false;
    mux->need_render = true;
    return;
  }

  if (mods == 0) {
    switch (sym) {
    case XKB_KEY_Escape:
    case XKB_KEY_q:
      mux_exit_copy_mode(mux);
      return;
    case XKB_KEY_v:
    case XKB_KEY_space:
      pane->copy.selecting = !pane->copy.selecting;
      if (pane->copy.selecting) {
        pane->copy.anchor_line = pane->copy.cursor_line;
        pane->copy.anchor_col = pane->copy.cursor_col;
      }
      mux->need_render = true;
      return;
    case XKB_KEY_y:
    case XKB_KEY_Return:
      mux_copy_yank(mux);
      return;
    case XKB_KEY_n:
      pane->copy.search_forward = true;
      pane_run_search(pane, true, true);
      mux->need_render = true;
      return;
    case XKB_KEY_h:
    case XKB_KEY_Left:
      pane->copy.cursor_col--;
      break;
    case XKB_KEY_l:
    case XKB_KEY_Right:
      pane->copy.cursor_col++;
      break;
    case XKB_KEY_k:
    case XKB_KEY_Up:
      pane->copy.cursor_line--;
      break;
    case XKB_KEY_j:
    case XKB_KEY_Down:
      pane->copy.cursor_line++;
      break;
    case XKB_KEY_0:
    case XKB_KEY_Home:
      pane->copy.cursor_col = 0;
      break;
    case XKB_KEY_End:
      pane->copy.cursor_col = pane->term_cols - 1;
      break;
    case XKB_KEY_g:
      pane->copy.cursor_line = -(int)scrollback_count(pane->scrollback);
      break;
    case XKB_KEY_Page_Up:
      pane->copy.cursor_line -= (pane->term_rows > 2 ? pane->term_rows / 2 : 1);
      break;
    case XKB_KEY_Page_Down:
      pane->copy.cursor_line += (pane->term_rows > 2 ? pane->term_rows / 2 : 1);
      break;
    default:
      return;
    }
  } else if (mods == INPUT_MOD_SHIFT && (sym == XKB_KEY_N || sym == XKB_KEY_n)) {
    pane->copy.search_forward = false;
    pane_run_search(pane, false, true);
    mux->need_render = true;
    return;
  } else if (mods == INPUT_MOD_SHIFT && (sym == XKB_KEY_dollar || sym == XKB_KEY_4)) {
    pane->copy.cursor_col = pane->term_cols - 1;
  } else if (mods == INPUT_MOD_SHIFT && sym == XKB_KEY_G) {
    pane->copy.cursor_line = pane->term_rows - 1;
  } else if (mods == INPUT_MOD_CTRL && (sym == XKB_KEY_u || sym == XKB_KEY_U)) {
    pane->copy.cursor_line -= (pane->term_rows > 2 ? pane->term_rows / 2 : 1);
  } else if (mods == INPUT_MOD_CTRL && (sym == XKB_KEY_d || sym == XKB_KEY_D)) {
    pane->copy.cursor_line += (pane->term_rows > 2 ? pane->term_rows / 2 : 1);
  } else {
    return;
  }

  clamp_copy_viewport(pane);
  mux->need_render = true;
}

void mux_handle_key(Mux *mux, const InputKeyEvent *ev) {
  Pane *pane = mux_active_pane(mux);
  if (!pane || !ev || !pane->vt || !pane->pty)
    return;

  if (keymap_is_modifier(ev->keysym))
    return;

  if (pane->copy.active) {
    handle_copy_mode_key(mux, pane, ev);
    return;
  }

  if (pane->mouse_sel.active) {
    pane->mouse_sel.active = false;
    mux->need_render = true;
  }
  if (pane->scroll_offset > 0) {
    pane->scroll_offset = 0;
    mux->layout_gen++;
    mux->need_render = true;
  }
  if (pane->bell_flash) {
    pane->bell_flash = false;
    mux->layout_gen++;
    mux->need_render = true;
  }

  keymap_feed_vterm(pane->vt, pane->pty, ev);
}

typedef struct {
  int work_x;
  int work_y;
  int cell_w;
  int cell_h;
  int px_x;
  int px_y;
  Pane *found;
  int row;
  int col;
} PaneHitCtx;

static void check_bell_cb_mux(LayoutNode *leaf, void *ud) {
  bool *flag = ud;
  Pane *p = leaf ? (Pane *)leaf->pane : NULL;
  if (p && p->bell_flash)
    *flag = true;
}

static size_t utf8_prefix_bytes(const char *s, size_t max_cols) {
  size_t i = 0;
  size_t cols = 0;
  size_t n = s ? strlen(s) : 0U;
  while (i < n && cols < max_cols) {
    size_t prev = i;
    uint32_t cp = 0;
    mux_utf8_next(s, n, &i, &cp);
    (void)cp;
    cols++;
    (void)prev;
  }
  return i;
}

int mux_format_tab_label(const Tab *tab, size_t index, char *buf, size_t cap) {
  if (!buf || cap == 0)
    return 0;
  bool has_bell = false;
  if (tab && tab->root)
    layout_foreach_leaf(tab->root, check_bell_cb_mux, &has_bell);
  const Pane *tp = tab ? tab->active_pane : NULL;
  int len = 0;
  if (tp && tp->title[0] != '\0') {
    int title_bytes = (int)utf8_prefix_bytes(tp->title, 18U);
    len = snprintf(buf, cap, " %s%zu: %.*s ", has_bell ? "*" : "", index + 1,
                   title_bytes, tp->title);
  } else {
    len = snprintf(buf, cap, " %s%zu ", has_bell ? "*" : "", index + 1);
  }
  return (len > 0) ? len : 0;
}

static int utf8_col_count(const char *s, size_t byte_len) {
  size_t pos = 0;
  int cols = 0;
  uint32_t cp = 0;
  while (mux_utf8_next(s, byte_len, &pos, &cp))
    cols++;
  return cols;
}

int mux_tab_at_pixel(const Mux *mux, int px_x, int px_y) {
  if (!mux || mux->cell_w <= 0 || mux->cell_h <= 0 || mux->num_tabs == 0)
    return -1;
  TermMetrics tm = app_compute_metrics(mux->screen_w, mux->screen_h,
                                       mux->cell_w, mux->cell_h, mux->cfg);
  if (px_y < 0 || px_y >= tm.tabbar_h || px_x < 0)
    return -1;

  int click_col = px_x / mux->cell_w;
  int tabbar_cols = (int)(mux->screen_w / (uint32_t)mux->cell_w);
  int col = 0;
  for (size_t t = 0; t < mux->num_tabs && col < tabbar_cols; t++) {
    char label[96];
    int blen = mux_format_tab_label(mux->tabs[t], t, label, sizeof(label));
    if (blen <= 0)
      continue;
    int len = utf8_col_count(label, (size_t)blen);
    int end_col = col + len;
    if (end_col > tabbar_cols)
      end_col = tabbar_cols;
    if (click_col >= col && click_col < end_col)
      return (int)t;
    col = end_col + 1;
  }
  return -1;
}

static void pane_hit_cb(LayoutNode *leaf, void *ud) {
  PaneHitCtx *ctx = ud;
  if (ctx->found || !leaf || !leaf->pane)
    return;
  Pane *p = leaf->pane;
  int x0 = ctx->work_x + p->start_col_px;
  int y0 = ctx->work_y + p->start_row_px;
  int x1 = x0 + p->term_cols * ctx->cell_w;
  int y1 = y0 + p->term_rows * ctx->cell_h;
  if (ctx->px_x >= x0 && ctx->px_x < x1 && ctx->px_y >= y0 && ctx->px_y < y1) {
    ctx->found = p;
    ctx->row = (ctx->px_y - y0) / ctx->cell_h;
    ctx->col = (ctx->px_x - x0) / ctx->cell_w;
  }
}

Pane *mux_pane_at_pixel(const Mux *mux, int px_x, int px_y, int *out_row,
                        int *out_col) {
  if (!mux || mux->cell_w <= 0 || mux->cell_h <= 0)
    return NULL;
  const Tab *tab = mux_active_tab(mux);
  if (!tab || !tab->root)
    return NULL;
  TermMetrics tm = app_compute_metrics(mux->screen_w, mux->screen_h,
                                       mux->cell_w, mux->cell_h, mux->cfg);
  PaneHitCtx ctx = {
      .work_x = tm.work_x,
      .work_y = tm.work_y,
      .cell_w = mux->cell_w,
      .cell_h = mux->cell_h,
      .px_x = px_x,
      .px_y = px_y,
      .found = NULL,
      .row = 0,
      .col = 0,
  };
  layout_foreach_leaf(tab->root, pane_hit_cb, &ctx);
  if (ctx.found) {
    if (out_row)
      *out_row = ctx.row;
    if (out_col)
      *out_col = ctx.col;
  }
  return ctx.found;
}

static void pane_clamp_pixel_cell(const Mux *mux, const Pane *pane, int px_x,
                                  int px_y, int *out_row, int *out_col) {
  TermMetrics tm = app_compute_metrics(mux->screen_w, mux->screen_h,
                                       mux->cell_w, mux->cell_h, mux->cfg);
  int x0 = tm.work_x + pane->start_col_px;
  int y0 = tm.work_y + pane->start_row_px;
  int row = (px_y - y0) / mux->cell_h;
  int col = (px_x - x0) / mux->cell_w;
  if (px_y < y0)
    row = 0;
  else if (row >= pane->term_rows)
    row = pane->term_rows - 1;
  if (px_x < x0)
    col = 0;
  else if (col >= pane->term_cols)
    col = pane->term_cols - 1;
  if (row < 0)
    row = 0;
  if (col < 0)
    col = 0;
  *out_row = row;
  *out_col = col;
}

static void clear_mouse_sel_cb(LayoutNode *leaf, void *ud) {
  bool *changed = ud;
  Pane *p = leaf ? (Pane *)leaf->pane : NULL;
  if (p && p->mouse_sel.active) {
    p->mouse_sel.active = false;
    *changed = true;
  }
}

static bool is_word_cp(uint32_t cp) {
  if (cp <= 0x20U || cp == 0x7FU)
    return false;
  if (cp < 0x80U && strchr("()[]{}<>,;'\"`", (int)cp) != NULL)
    return false;
  return true;
}

static VTermModifier ptr_vterm_mods(uint32_t mods) {
  VTermModifier vm = VTERM_MOD_NONE;
  if (mods & INPUT_MOD_SHIFT)
    vm = (VTermModifier)(vm | VTERM_MOD_SHIFT);
  if (mods & INPUT_MOD_ALT)
    vm = (VTermModifier)(vm | VTERM_MOD_ALT);
  if (mods & INPUT_MOD_CTRL)
    vm = (VTermModifier)(vm | VTERM_MOD_CTRL);
  return vm;
}

static bool pane_captures_mouse(const Pane *pane, uint32_t mods) {
  if (!pane || !pane->vt)
    return false;
  if (pane->copy.active || pane->scroll_offset > 0)
    return false;
  if (mods & INPUT_MOD_SHIFT)
    return false;
  return pane->mouse_mode > VTERM_PROP_MOUSE_NONE;
}

void mux_handle_pointer(Mux *mux, const InputPointerEvent *ev) {
  if (!mux || !ev || (mux->cfg && !mux->cfg->mouse_enabled))
    return;

  Tab *tab = (mux->num_tabs > 0 && mux->active_tab < mux->num_tabs)
                 ? mux->tabs[mux->active_tab]
                 : NULL;
  if (!tab)
    return;

  if (ev->kind == INPUT_PTR_HIDE)
    return;

  if (ev->kind == INPUT_PTR_BUTTON) {
    if (!ev->pressed) {
      if (mux->vterm_grab_pane && ev->button == mux->vterm_grab_btn) {
        Pane *gp = mux->vterm_grab_pane;
        mux->vterm_grab_pane = NULL;
        mux->vterm_grab_btn = 0;
        int r = 0, c = 0;
        pane_clamp_pixel_cell(mux, gp, ev->x, ev->y, &r, &c);
        if (gp->vt && gp->mouse_mode > VTERM_PROP_MOUSE_NONE) {
          VTermModifier vm = ptr_vterm_mods(ev->mods);
          vterm_mouse_move(gp->vt, r, c, vm);
          vterm_mouse_button(gp->vt, ev->button, 0, vm);
        }
        return;
      }

      if (ev->button == INPUT_PTR_BTN_LEFT && mux->mouse_drag_pane) {
        Pane *dp = mux->mouse_drag_pane;
        mux->mouse_drag_pane = NULL;
        if (dp->mouse_sel.active) {
          int sl = 0, sc = 0, el = 0, ec = 0;
          ordered_rect_bounds(dp->mouse_sel.anchor_line, dp->mouse_sel.anchor_col,
                              dp->mouse_sel.end_line, dp->mouse_sel.end_col,
                              &sl, &sc, &el, &ec);
          yank_range_to_clipboard(mux, dp, sl, sc, el, ec);
          mux->need_render = true;
        }
      }
      return;
    }

    /* Button press */
    if (ev->button == INPUT_PTR_BTN_LEFT) {
      int hit_tab = mux_tab_at_pixel(mux, ev->x, ev->y);
      if (hit_tab >= 0) {
        mux_select_tab(mux, (size_t)hit_tab);
        return;
      }
    }

    int row = 0, col = 0;
    Pane *hit = mux_pane_at_pixel(mux, ev->x, ev->y, &row, &col);
    if (!hit)
      return;

    if (hit != tab->active_pane) {
      tab->active_pane = hit;
      mux->layout_gen++;
      mux->need_render = true;
    }

    if (pane_captures_mouse(hit, ev->mods)) {
      bool sel_changed = false;
      layout_foreach_leaf(tab->root, clear_mouse_sel_cb, &sel_changed);
      if (sel_changed)
        mux->need_render = true;
      mux->vterm_grab_pane = hit;
      mux->vterm_grab_btn = ev->button;
      VTermModifier vm = ptr_vterm_mods(ev->mods);
      vterm_mouse_move(hit->vt, row, col, vm);
      vterm_mouse_button(hit->vt, ev->button, 1, vm);
      return;
    }

    if (ev->button == INPUT_PTR_BTN_LEFT) {
      bool sel_changed = false;
      layout_foreach_leaf(tab->root, clear_mouse_sel_cb, &sel_changed);
      int logical_line = row - (int)hit->scroll_offset;
      if (ev->click_count >= 2) {
        int ws = col, we = col;
        VTermScreenCell ccell;
        if (pane_get_logical_cell(hit, logical_line, col, &ccell) == 0 &&
            is_word_cp(ccell.chars[0])) {
          while (ws > 0) {
            VTermScreenCell lc;
            if (pane_get_logical_cell(hit, logical_line, ws - 1, &lc) < 0 ||
                (lc.width > 0 && !is_word_cp(lc.chars[0])))
              break;
            ws--;
          }
          while (we + 1 < hit->term_cols) {
            VTermScreenCell rc;
            if (pane_get_logical_cell(hit, logical_line, we + 1, &rc) < 0 ||
                (rc.width > 0 && !is_word_cp(rc.chars[0])))
              break;
            we++;
          }
        }
        hit->mouse_sel.active = true;
        hit->mouse_sel.anchor_line = logical_line;
        hit->mouse_sel.anchor_col = ws;
        hit->mouse_sel.end_line = logical_line;
        hit->mouse_sel.end_col = we;
        yank_range_to_clipboard(mux, hit, logical_line, ws, logical_line, we);
      } else {
        hit->mouse_sel.active = false;
        hit->mouse_sel.anchor_line = logical_line;
        hit->mouse_sel.anchor_col = col;
        hit->mouse_sel.end_line = logical_line;
        hit->mouse_sel.end_col = col;
      }
      mux->mouse_drag_pane = hit;
      mux->need_render = true;
      return;
    }

    if (ev->button == INPUT_PTR_BTN_MIDDLE) {
      mux_paste(mux);
      return;
    }
    return;
  }

  if (ev->kind == INPUT_PTR_MOVE) {
    if (mux->vterm_grab_pane) {
      Pane *gp = mux->vterm_grab_pane;
      int r = 0, c = 0;
      pane_clamp_pixel_cell(mux, gp, ev->x, ev->y, &r, &c);
      if (gp->vt && gp->mouse_mode >= VTERM_PROP_MOUSE_DRAG)
        vterm_mouse_move(gp->vt, r, c, ptr_vterm_mods(ev->mods));
      return;
    }

    if (mux->mouse_drag_pane &&
        (ev->buttons_mask & (1U << INPUT_PTR_BTN_LEFT))) {
      Pane *dp = mux->mouse_drag_pane;
      int r = 0, c = 0;
      pane_clamp_pixel_cell(mux, dp, ev->x, ev->y, &r, &c);
      int logical_line = r - (int)dp->scroll_offset;
      if (logical_line != dp->mouse_sel.anchor_line ||
          c != dp->mouse_sel.anchor_col) {
        dp->mouse_sel.active = true;
      }
      if (dp->mouse_sel.end_line != logical_line ||
          dp->mouse_sel.end_col != c) {
        dp->mouse_sel.end_line = logical_line;
        dp->mouse_sel.end_col = c;
        mux->need_render = true;
      }
      return;
    }

    int row = 0, col = 0;
    Pane *hit = mux_pane_at_pixel(mux, ev->x, ev->y, &row, &col);
    if (hit && pane_captures_mouse(hit, ev->mods) &&
        (hit->mouse_mode >= VTERM_PROP_MOUSE_MOVE ||
         (hit->mouse_mode >= VTERM_PROP_MOUSE_DRAG && ev->buttons_mask != 0))) {
      vterm_mouse_move(hit->vt, row, col, ptr_vterm_mods(ev->mods));
    }
    return;
  }

  if (ev->kind == INPUT_PTR_WHEEL && ev->wheel_steps != 0) {
    int row = 0, col = 0;
    Pane *target = mux_pane_at_pixel(mux, ev->x, ev->y, &row, &col);
    if (!target)
      target = mux_active_pane(mux);
    if (!target)
      return;

    if (pane_captures_mouse(target, ev->mods)) {
      int btn = (ev->wheel_steps > 0) ? 4 : 5;
      int count = (ev->wheel_steps > 0) ? ev->wheel_steps : -ev->wheel_steps;
      VTermModifier vm = ptr_vterm_mods(ev->mods);
      vterm_mouse_move(target->vt, row, col, vm);
      for (int i = 0; i < count; i++)
        vterm_mouse_button(target->vt, btn, 1, vm);
      return;
    }

    int mult = (mux->cfg && mux->cfg->mouse_scroll_lines > 0)
                   ? mux->cfg->mouse_scroll_lines
                   : 3;
    int delta =
        ((ev->wheel_steps > 0) ? ev->wheel_steps : -ev->wheel_steps) * mult;
    if (ev->wheel_steps > 0)
      scroll_pane_up(mux, target, delta);
    else
      scroll_pane_down(mux, target, delta);
  }
}

typedef struct {
  pid_t pid;
  Pane *found;
} ChildFindCtx;

static void find_pane_by_pid_cb(LayoutNode *leaf, void *ud) {
  ChildFindCtx *ctx = ud;
  if (ctx->found || !leaf || !leaf->pane)
    return;
  Pane *p = leaf->pane;
  if (p->pty && pty_child_pid(p->pty) == ctx->pid)
    ctx->found = p;
}

void mux_handle_child_exit(Mux *mux, pid_t pid, int wait_status) {
  if (!mux || pid <= 0)
    return;

  for (size_t i = 0; i < mux->num_tabs; i++) {
    Tab *tab = mux->tabs[i];
    if (!tab || !tab->root)
      continue;
    ChildFindCtx ctx = {.pid = pid, .found = NULL};
    layout_foreach_leaf(tab->root, find_pane_by_pid_cb, &ctx);
    if (ctx.found) {
      pty_mark_exited(ctx.found->pty, wait_status);
      if (pty_is_eof(ctx.found->pty))
        mux_remove_pane(mux, tab, ctx.found);
      return;
    }
  }
}

size_t mux_tab_count(const Mux *mux) { return mux ? mux->num_tabs : 0; }
size_t mux_active_tab_index(const Mux *mux) {
  return mux ? mux->active_tab : 0;
}

const Tab *mux_active_tab(const Mux *mux) {
  if (!mux || mux->num_tabs == 0 || mux->active_tab >= mux->num_tabs)
    return NULL;
  return mux->tabs[mux->active_tab];
}

const Tab *mux_get_tab(const Mux *mux, size_t index) {
  if (!mux || index >= mux->num_tabs)
    return NULL;
  return mux->tabs[index];
}

Pane *mux_active_pane(const Mux *mux) {
  const Tab *tab = mux_active_tab(mux);
  return tab ? tab->active_pane : NULL;
}

size_t tab_pane_count(const Tab *tab) {
  return tab ? layout_leaf_count(tab->root) : 0;
}

uint64_t mux_layout_generation(const Mux *mux) {
  return mux ? mux->layout_gen : 0;
}

bool mux_needs_render(const Mux *mux) { return mux ? mux->need_render : false; }
void mux_clear_render_flag(Mux *mux) {
  if (mux)
    mux->need_render = false;
}
void mux_request_render(Mux *mux) {
  if (mux)
    mux->need_render = true;
}

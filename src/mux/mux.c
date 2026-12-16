#define _POSIX_C_SOURCE 200809L
#include "mux/mux.h"

#include "core/log.h"
#include "input/keymap.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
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
  char *opt_sock;

  Tab **tabs;
  size_t num_tabs;
  size_t cap_tabs;
  size_t active_tab;
  uint64_t layout_gen;

  char *clipboard;
  size_t clipboard_len;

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
  pty_write(pane->pty, s, len);
}

static int on_vt_damage(VTermRect rect, void *user) {
  (void)rect;
  Pane *pane = user;
  if (pane) {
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
    }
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
  mark_pane_render(pane);
  return 1;
}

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

static void on_pty_read(Pty *pty, const char *data, size_t len, void *userdata) {
  (void)pty;
  Pane *pane = userdata;
  if (!pane || !pane->vt || !pane->tab || !pane->tab->mux)
    return;

  vterm_input_write(pane->vt, data, len);
  if (pane->vtscreen)
    vterm_screen_flush_damage(pane->vtscreen);

  mark_pane_render(pane);
}

static void on_pty_eof(Pty *pty, void *userdata) {
  (void)pty;
  (void)userdata;
}

static void pane_destroy(Pane *pane) {
  if (!pane)
    return;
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

static void mux_remove_pane(Mux *mux, Tab *tab, Pane *target) {
  if (!mux || !tab || !target || !target->node)
    return;

  LayoutNode *surv_leaf = layout_remove(&tab->root, target->node);
  pane_destroy(target);

  if (tab->root && surv_leaf) {
    tab->active_pane = NULL;
    tab_set_active_pane(tab, (Pane *)surv_leaf->pane);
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

  if (tab_idx < mux->num_tabs) {
    if (tab_idx + 1 < mux->num_tabs) {
      memmove(&mux->tabs[tab_idx], &mux->tabs[tab_idx + 1],
              (mux->num_tabs - tab_idx - 1) * sizeof(Tab *));
    }
    mux->num_tabs--;
    if (mux->num_tabs == 0) {
      mux->active_tab = 0;
    } else if (mux->active_tab >= mux->num_tabs) {
      mux->active_tab = mux->num_tabs - 1;
    }
  }

  mux->layout_gen++;
  mux->need_render = true;
  if (mux->num_tabs == 0 && !mux->destroying && mux->on_empty)
    mux->on_empty(mux->userdata);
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
  vterm_screen_set_damage_merge(pane->vtscreen, VTERM_DAMAGE_ROW);
  vterm_screen_reset(pane->vtscreen, 1);

  pane->pty = pty_spawn(mux->el, (unsigned short)rows, (unsigned short)cols,
                        (unsigned short)(cols * mux->cell_w),
                        (unsigned short)(rows * mux->cell_h), &mux->spawn_opts,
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
  mux->opt_sock = xstrdup(spawn_opts->ipc_sock_path);

  mux->spawn_opts = *spawn_opts;
  mux->spawn_opts.user = mux->opt_user;
  mux->spawn_opts.home = mux->opt_home;
  mux->spawn_opts.shell = mux->opt_shell;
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
  free(mux->opt_sock);
  free(mux);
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

  mux->tabs[mux->num_tabs] = tab;
  mux->active_tab = mux->num_tabs;
  mux->num_tabs++;
  mux->layout_gen++;
  mux->need_render = true;
  return 0;
}

int mux_next_tab(Mux *mux) {
  if (!mux || mux->num_tabs == 0)
    return -EINVAL;
  mux->active_tab = (mux->active_tab + 1U) % mux->num_tabs;
  mux->layout_gen++;
  mux->need_render = true;
  return 0;
}

int mux_prev_tab(Mux *mux) {
  if (!mux || mux->num_tabs == 0)
    return -EINVAL;
  mux->active_tab = (mux->active_tab + mux->num_tabs - 1U) % mux->num_tabs;
  mux->layout_gen++;
  mux->need_render = true;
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
}

int mux_scroll_up(Mux *mux, int lines) {
  Pane *pane = mux_active_pane(mux);
  if (!pane || lines <= 0)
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

int mux_scroll_down(Mux *mux, int lines) {
  Pane *pane = mux_active_pane(mux);
  if (!pane || lines <= 0)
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
  pane->copy.cursor_line = start_line;
  pane->copy.cursor_col = cpos.col;
  pane->copy.anchor_line = start_line;
  pane->copy.anchor_col = cpos.col;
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

static void ordered_copy_bounds(const Pane *pane, int *s_line, int *s_col,
                                int *e_line, int *e_col) {
  int l1 = pane->copy.anchor_line;
  int c1 = pane->copy.anchor_col;
  int l2 = pane->copy.cursor_line;
  int c2 = pane->copy.cursor_col;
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

bool pane_copy_cell_selected(const Pane *pane, int logical_line, int col) {
  if (!pane || !pane->copy.active || !pane->copy.selecting)
    return false;

  int sl = 0, sc = 0, el = 0, ec = 0;
  ordered_copy_bounds(pane, &sl, &sc, &el, &ec);

  if (logical_line < sl || logical_line > el)
    return false;
  if (logical_line == sl && col < sc)
    return false;
  if (logical_line == el && col > ec)
    return false;
  return true;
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

int mux_copy_yank(Mux *mux) {
  Pane *pane = mux_active_pane(mux);
  if (!mux || !pane || !pane->copy.active)
    return -EINVAL;

  int sl = 0, sc = 0, el = 0, ec = 0;
  if (pane->copy.selecting) {
    ordered_copy_bounds(pane, &sl, &sc, &el, &ec);
  } else {
    sl = el = pane->copy.cursor_line;
    sc = ec = pane->copy.cursor_col;
  }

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

static void handle_copy_mode_key(Mux *mux, Pane *pane,
                                 const InputKeyEvent *ev) {
  uint32_t mods = ev->mods & ~(uint32_t)INPUT_MOD_LOCK;
  xkb_keysym_t sym = ev->keysym;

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

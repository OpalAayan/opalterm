#include "mux/mux.h"

#include "core/log.h"
#include "input/keymap.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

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

  bool need_render;
  bool destroying;
  mux_empty_cb on_empty;
  void *userdata;
};

static void on_vterm_output(const char *s, size_t len, void *user) {
  Pane *pane = user;
  if (!pane || !pane->pty || len == 0)
    return;
  pty_write(pane->pty, s, len);
}

static void on_pty_read(Pty *pty, const char *data, size_t len, void *userdata) {
  (void)pty;
  Pane *pane = userdata;
  if (!pane || !pane->vt || !pane->tab || !pane->tab->mux)
    return;

  vterm_input_write(pane->vt, data, len);
  if (pane->vtscreen)
    vterm_screen_flush_damage(pane->vtscreen);

  Mux *mux = pane->tab->mux;
  if (mux->num_tabs > 0 && mux->tabs[mux->active_tab] == pane->tab)
    mux->need_render = true;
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
  free(pane);
}

static void pane_apply_geometry(Pane *pane, int rows, int cols,
                                int start_col_px, int start_row_px, int cell_w,
                                int cell_h) {
  pane->term_rows = rows;
  pane->term_cols = cols;
  pane->start_col_px = start_col_px;
  pane->start_row_px = start_row_px;
  if (pane->vt)
    vterm_set_size(pane->vt, rows, cols);
  if (pane->pty) {
    pty_resize(pane->pty, (unsigned short)rows, (unsigned short)cols,
               (unsigned short)(cols * cell_w),
               (unsigned short)(rows * cell_h));
  }
}

static void mux_remove_pane(Mux *mux, Tab *tab, int pane_idx) {
  if (!mux || !tab || pane_idx < 0 || pane_idx >= tab->num_panes)
    return;

  Pane *dead = tab->panes[pane_idx];
  tab->panes[pane_idx] = NULL;
  pane_destroy(dead);

  if (tab->num_panes == 2) {
    if (pane_idx == 0)
      tab->panes[0] = tab->panes[1];
    tab->panes[1] = NULL;
    tab->num_panes = 1;
    tab->active_pane = 0;
    tab->split_dir = SPLIT_NONE;

    Pane *surv = tab->panes[0];
    if (surv) {
      int total_cols = (int)mux->screen_w / mux->cell_w;
      int total_rows = ((int)mux->screen_h / mux->cell_h) - 1;
      tab->term_rows = total_rows;
      pane_apply_geometry(surv, total_rows, total_cols, 0, 0, mux->cell_w,
                          mux->cell_h);
    }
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
    mux->tabs[mux->num_tabs] = NULL;
  }

  if (mux->num_tabs == 0) {
    mux->active_tab = 0;
    if (!mux->destroying && mux->on_empty)
      mux->on_empty(mux->userdata);
    return;
  }

  if (tab_idx < mux->active_tab)
    mux->active_tab--;
  else if (mux->active_tab >= mux->num_tabs)
    mux->active_tab = mux->num_tabs - 1;

  mux->need_render = true;
}

static void on_pty_eof(Pty *pty, void *userdata) {
  (void)pty;
  Pane *pane = userdata;
  if (!pane || !pane->tab || !pane->tab->mux)
    return;

  Tab *tab = pane->tab;
  Mux *mux = tab->mux;
  if (mux->destroying)
    return;

  for (int p = 0; p < tab->num_panes; p++) {
    if (tab->panes[p] == pane) {
      LOG_INFO("Pane %d exited cleanly.\n", p);
      mux_remove_pane(mux, tab, p);
      return;
    }
  }
}

static Pane *pane_create(Tab *tab, int rows, int cols, int start_col_px,
                         int start_row_px) {
  Mux *mux = tab->mux;
  Pane *pane = calloc(1, sizeof(*pane));
  if (!pane)
    return NULL;

  pane->tab = tab;
  pane->term_cols = cols;
  pane->term_rows = rows;
  pane->start_col_px = start_col_px;
  pane->start_row_px = start_row_px;

  pane->vt = vterm_new(rows, cols);
  if (!pane->vt) {
    LOG_FATAL("vterm_new failed.\n");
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

  pane->vtscreen = vterm_obtain_screen(pane->vt);
  vterm_screen_reset(pane->vtscreen, 1);

  pane->pty = pty_spawn(mux->el, (unsigned short)rows, (unsigned short)cols,
                        (unsigned short)(cols * mux->cell_w),
                        (unsigned short)(rows * mux->cell_h), &mux->spawn_opts,
                        on_pty_read, on_pty_eof, pane);
  if (!pane->pty) {
    vterm_free(pane->vt);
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

  int cols = (int)screen_w / cell_w;
  int rows = ((int)screen_h / cell_h) - 1;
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
    for (int p = 0; p < tab->num_panes; p++) {
      pane_destroy(tab->panes[p]);
      tab->panes[p] = NULL;
    }
    free(tab);
  }
  free(mux->tabs);
  free(mux->opt_user);
  free(mux->opt_home);
  free(mux->opt_shell);
  free(mux->opt_sock);
  free(mux);
}

int mux_new_tab(Mux *mux) {
  if (!mux)
    return -EINVAL;
  if (mux->num_tabs >= MUX_MAX_TABS)
    return -ENOSPC;

  if (mux->num_tabs == mux->cap_tabs) {
    size_t new_cap = mux->cap_tabs * 2;
    if (new_cap > MUX_MAX_TABS)
      new_cap = MUX_MAX_TABS;
    Tab **nt = realloc(mux->tabs, new_cap * sizeof(Tab *));
    if (!nt)
      return -ENOMEM;
    mux->tabs = nt;
    mux->cap_tabs = new_cap;
  }

  int total_cols = (int)mux->screen_w / mux->cell_w;
  int rows = ((int)mux->screen_h / mux->cell_h) - 1;

  Tab *tab = calloc(1, sizeof(*tab));
  if (!tab)
    return -ENOMEM;

  tab->mux = mux;
  tab->term_rows = rows;
  tab->num_panes = 1;
  tab->active_pane = 0;
  tab->split_dir = SPLIT_NONE;

  tab->panes[0] = pane_create(tab, rows, total_cols, 0, 0);
  if (!tab->panes[0]) {
    free(tab);
    return -1;
  }

  mux->tabs[mux->num_tabs] = tab;
  mux->active_tab = mux->num_tabs;
  mux->num_tabs++;
  mux->need_render = true;
  return 0;
}

int mux_next_tab(Mux *mux) {
  if (!mux || mux->num_tabs == 0)
    return -EINVAL;
  mux->active_tab = (mux->active_tab + 1) % mux->num_tabs;
  mux->need_render = true;
  return 0;
}

int mux_prev_tab(Mux *mux) {
  if (!mux || mux->num_tabs == 0)
    return -EINVAL;
  mux->active_tab = (mux->active_tab + mux->num_tabs - 1) % mux->num_tabs;
  mux->need_render = true;
  return 0;
}

int mux_split_v(Mux *mux) {
  if (!mux || mux->num_tabs == 0)
    return -EINVAL;

  Tab *tab = mux->tabs[mux->active_tab];
  if (tab->num_panes >= MUX_MAX_PANES)
    return -ENOSPC;

  Pane *left = tab->panes[0];
  int old_cols = left->term_cols;
  int left_cols = old_cols / 2;
  int right_cols = old_cols - left_cols;

  if (left_cols < 2 || right_cols < 2)
    return -EINVAL;

  pane_apply_geometry(left, tab->term_rows, left_cols, 0, 0, mux->cell_w,
                      mux->cell_h);

  int right_px = left_cols * mux->cell_w;
  Pane *right = pane_create(tab, tab->term_rows, right_cols, right_px, 0);
  if (!right) {
    pane_apply_geometry(left, tab->term_rows, old_cols, 0, 0, mux->cell_w,
                        mux->cell_h);
    return -1;
  }

  tab->panes[1] = right;
  tab->num_panes = 2;
  tab->active_pane = 1;
  tab->split_dir = SPLIT_VERTICAL;
  mux->need_render = true;
  return 0;
}

int mux_split_h(Mux *mux) {
  if (!mux || mux->num_tabs == 0)
    return -EINVAL;

  Tab *tab = mux->tabs[mux->active_tab];
  if (tab->num_panes >= MUX_MAX_PANES)
    return -ENOSPC;

  Pane *top = tab->panes[0];
  int old_rows = top->term_rows;
  int top_rows = old_rows / 2;
  int bot_rows = old_rows - top_rows;

  if (top_rows < 2 || bot_rows < 2)
    return -EINVAL;

  pane_apply_geometry(top, top_rows, top->term_cols, 0, 0, mux->cell_w,
                      mux->cell_h);

  int bot_px = top_rows * mux->cell_h;
  Pane *bot = pane_create(tab, bot_rows, top->term_cols, 0, bot_px);
  if (!bot) {
    pane_apply_geometry(top, old_rows, top->term_cols, 0, 0, mux->cell_w,
                        mux->cell_h);
    return -1;
  }

  tab->panes[1] = bot;
  tab->num_panes = 2;
  tab->active_pane = 1;
  tab->split_dir = SPLIT_HORIZONTAL;
  mux->need_render = true;
  return 0;
}

int mux_focus_pane(Mux *mux, int pane_idx) {
  if (!mux || mux->num_tabs == 0)
    return -EINVAL;
  Tab *tab = mux->tabs[mux->active_tab];
  if (pane_idx < 0 || pane_idx >= tab->num_panes)
    return -EINVAL;
  tab->active_pane = pane_idx;
  mux->need_render = true;
  return 0;
}

int mux_focus_dir(Mux *mux, MuxDir dir) {
  if (!mux || mux->num_tabs == 0)
    return -EINVAL;
  Tab *tab = mux->tabs[mux->active_tab];
  if (tab->num_panes != 2)
    return -EINVAL;

  if (tab->split_dir == SPLIT_VERTICAL) {
    if (dir == MUX_DIR_LEFT)
      return mux_focus_pane(mux, 0);
    if (dir == MUX_DIR_RIGHT)
      return mux_focus_pane(mux, 1);
  } else if (tab->split_dir == SPLIT_HORIZONTAL) {
    if (dir == MUX_DIR_UP)
      return mux_focus_pane(mux, 0);
    if (dir == MUX_DIR_DOWN)
      return mux_focus_pane(mux, 1);
  }
  return -EINVAL;
}

int mux_close_active_pane(Mux *mux) {
  if (!mux || mux->num_tabs == 0)
    return -EINVAL;
  Tab *tab = mux->tabs[mux->active_tab];
  mux_remove_pane(mux, tab, tab->active_pane);
  return 0;
}

int mux_resize(Mux *mux, uint32_t screen_w, uint32_t screen_h, int cell_w,
               int cell_h) {
  if (!mux || cell_w <= 0 || cell_h <= 0)
    return -EINVAL;

  int total_cols = (int)screen_w / cell_w;
  int total_rows = ((int)screen_h / cell_h) - 1;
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
    tab->term_rows = total_rows;

    if (tab->num_panes == 1 && tab->panes[0]) {
      pane_apply_geometry(tab->panes[0], total_rows, total_cols, 0, 0, cell_w,
                          cell_h);
    } else if (tab->num_panes == 2 && tab->panes[0] && tab->panes[1]) {
      if (tab->split_dir == SPLIT_VERTICAL) {
        int left_cols = total_cols / 2;
        int right_cols = total_cols - left_cols;
        pane_apply_geometry(tab->panes[0], total_rows, left_cols, 0, 0, cell_w,
                            cell_h);
        pane_apply_geometry(tab->panes[1], total_rows, right_cols,
                            left_cols * cell_w, 0, cell_w, cell_h);
      } else if (tab->split_dir == SPLIT_HORIZONTAL) {
        int top_rows = total_rows / 2;
        int bot_rows = total_rows - top_rows;
        pane_apply_geometry(tab->panes[0], top_rows, total_cols, 0, 0, cell_w,
                            cell_h);
        pane_apply_geometry(tab->panes[1], bot_rows, total_cols, 0,
                            top_rows * cell_h, cell_w, cell_h);
      }
    }
  }

  mux->need_render = true;
  return 0;
}

int mux_feed_input(Mux *mux, const char *data, size_t len) {
  if (!mux || mux->num_tabs == 0)
    return -EINVAL;
  Tab *tab = mux->tabs[mux->active_tab];
  if (!tab || tab->active_pane < 0 || tab->active_pane >= tab->num_panes)
    return -EINVAL;
  Pane *pane = tab->panes[tab->active_pane];
  if (!pane || !pane->pty)
    return -EPIPE;
  return pty_write(pane->pty, data, len);
}

void mux_handle_key(Mux *mux, const InputKeyEvent *ev) {
  if (!mux || !ev || mux->num_tabs == 0)
    return;
  Tab *tab = mux->tabs[mux->active_tab];
  if (!tab || tab->active_pane < 0 || tab->active_pane >= tab->num_panes)
    return;
  Pane *pane = tab->panes[tab->active_pane];
  if (!pane || !pane->vt || !pane->pty)
    return;
  keymap_feed_vterm(pane->vt, pane->pty, ev);
}

void mux_handle_child_exit(Mux *mux, pid_t pid, int wait_status) {
  if (!mux || pid <= 0)
    return;

  for (size_t i = 0; i < mux->num_tabs; i++) {
    Tab *tab = mux->tabs[i];
    if (!tab)
      continue;
    for (int p = 0; p < tab->num_panes; p++) {
      Pane *pane = tab->panes[p];
      if (pane && pane->pty && pty_child_pid(pane->pty) == pid) {
        pty_mark_exited(pane->pty, wait_status);
        if (pty_is_eof(pane->pty))
          mux_remove_pane(mux, tab, p);
        return;
      }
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

bool mux_needs_render(const Mux *mux) { return mux ? mux->need_render : false; }
void mux_clear_render_flag(Mux *mux) {
  if (mux)
    mux->need_render = false;
}
void mux_request_render(Mux *mux) {
  if (mux)
    mux->need_render = true;
}

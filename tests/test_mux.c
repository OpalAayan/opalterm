#include "app.h"
#include "core/eloop.h"
#include "mux/mux.h"

#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct {
  Eloop *el;
  Mux *mux;
  bool empty_called;
} MuxTestCtx;

static void on_child_exit(pid_t pid, int status, void *ud) {
  MuxTestCtx *ctx = ud;
  if (ctx->mux)
    mux_handle_child_exit(ctx->mux, pid, status);
}

static void on_mux_empty(void *ud) {
  MuxTestCtx *ctx = ud;
  ctx->empty_called = true;
  eloop_stop(ctx->el);
}

static void pump_until(Eloop *el, bool (*pred)(void *), void *ud, int max_ms) {
  int elapsed = 0;
  while (!pred(ud) && elapsed < max_ms) {
    eloop_dispatch_once(el, 20);
    elapsed += 20;
  }
}

typedef struct {
  Mux *mux;
  size_t expected_tabs;
} TabPredCtx;

static bool tab_count_is(void *ud) {
  TabPredCtx *p = ud;
  return mux_tab_count(p->mux) == p->expected_tabs;
}

typedef struct {
  Mux *mux;
  int expected_panes;
} PanePredCtx;

static bool active_pane_count_is(void *ud) {
  PanePredCtx *p = ud;
  const Tab *t = mux_active_tab(p->mux);
  return t && t->num_panes == p->expected_panes;
}

static bool screen_contains(VTermScreen *vts, int rows, int cols,
                            const char *needle) {
  size_t nlen = strlen(needle);
  char line[256];
  for (int r = 0; r < rows; r++) {
    int len = 0;
    for (int c = 0; c < cols && len < (int)sizeof(line) - 1; c++) {
      VTermScreenCell cell;
      VTermPos pos = {.row = r, .col = c};
      vterm_screen_get_cell(vts, pos, &cell);
      line[len++] = (cell.chars[0] >= 32 && cell.chars[0] < 127)
                        ? (char)cell.chars[0]
                        : ' ';
    }
    line[len] = '\0';
    if (len >= (int)nlen && strstr(line, needle) != NULL)
      return true;
  }
  return false;
}

typedef struct {
  VTermScreen *vts;
  int rows;
  int cols;
  const char *needle;
} ScreenPredCtx;

static bool screen_has_needle(void *ud) {
  ScreenPredCtx *p = ud;
  return screen_contains(p->vts, p->rows, p->cols, p->needle);
}

int main(void) {
  Eloop *el = eloop_create();
  assert(el != NULL);

  AppConfig cfg = app_config_defaults();
  MuxTestCtx ctx = {.el = el};
  eloop_set_child_cb(el, on_child_exit, &ctx);

  const char *const sh_argv[] = {"/bin/sh", NULL};
  PtySpawnOpts opts = {
      .uid = getuid(),
      .gid = getgid(),
      .user = "test",
      .home = "/tmp",
      .shell = "/bin/sh",
      .ipc_sock_path = NULL,
      .argv = sh_argv,
  };

  /* 80x25 terminal area (24 rows + 1 tabbar) at 10x20 cells -> 800x500 */
  ctx.mux = mux_create(el, &cfg, 800, 500, 10, 20, &opts, on_mux_empty, &ctx);
  assert(ctx.mux != NULL);
  assert(mux_tab_count(ctx.mux) == 1);

  /* Regression 1: Exit Tab 2 while Tab 1 stays alive (old SIGCHLD killed all!) */
  assert(mux_new_tab(ctx.mux) == 0);
  assert(mux_tab_count(ctx.mux) == 2);
  assert(mux_active_tab_index(ctx.mux) == 1);
  assert(mux_feed_input(ctx.mux, "exit\n", 5) == 0);

  TabPredCtx tpred = {.mux = ctx.mux, .expected_tabs = 1};
  pump_until(el, tab_count_is, &tpred, 2000);
  assert(mux_tab_count(ctx.mux) == 1);
  assert(!ctx.empty_called);

  /* Regression 2: Create & close 12 tabs sequentially (old MAX_TABS=8 stuck forever) */
  for (int i = 0; i < 12; i++) {
    assert(mux_new_tab(ctx.mux) == 0);
    assert(mux_tab_count(ctx.mux) == 2);
    assert(mux_close_active_pane(ctx.mux) == 0);
    assert(mux_tab_count(ctx.mux) == 1);
  }

  /* Regression 3: Split vertically, exit right pane -> left pane re-expands to 80 cols */
  assert(mux_split_v(ctx.mux) == 0);
  const Tab *tab = mux_active_tab(ctx.mux);
  assert(tab && tab->num_panes == 2 && tab->active_pane == 1);
  assert(tab->panes[0]->term_cols == 40);
  assert(tab->panes[1]->term_cols == 40);

  assert(mux_feed_input(ctx.mux, "exit\n", 5) == 0);
  PanePredCtx ppred = {.mux = ctx.mux, .expected_panes = 1};
  pump_until(el, active_pane_count_is, &ppred, 2000);
  tab = mux_active_tab(ctx.mux);
  assert(tab && tab->num_panes == 1 && tab->active_pane == 0);
  assert(tab->panes[0]->term_cols == 80);
  assert(tab->panes[0]->start_col_px == 0);

  /* Regression 4: vterm_output_set_callback replies to DSR \e[6n via PTY */
  const char *cmd =
      "stty raw -echo; printf 'READY\\n'; "
      "dd bs=1 count=6 2>/dev/null | tr '\\033' 'E'\n";
  assert(mux_feed_input(ctx.mux, cmd, strlen(cmd)) == 0);
  ScreenPredCtx ready_pred = {
      .vts = tab->panes[0]->vtscreen,
      .rows = tab->term_rows,
      .cols = tab->panes[0]->term_cols,
      .needle = "READY",
  };
  pump_until(el, screen_has_needle, &ready_pred, 2000);
  assert(screen_has_needle(&ready_pred));

  VTermPos cpos = {0, 0};
  vterm_state_get_cursorpos(vterm_obtain_state(tab->panes[0]->vt), &cpos);
  char expected_dsr[32];
  snprintf(expected_dsr, sizeof(expected_dsr), "E[%d;%dR", cpos.row + 1,
           cpos.col + 1);

  vterm_input_write(tab->panes[0]->vt, "\x1b[6n", 4);
  ScreenPredCtx spred = {
      .vts = tab->panes[0]->vtscreen,
      .rows = tab->term_rows,
      .cols = tab->panes[0]->term_cols,
      .needle = expected_dsr,
  };
  pump_until(el, screen_has_needle, &spred, 2000);
  assert(screen_has_needle(&spred));

  /* Regression 5: Horizontal split, Up/Down focus, mux_resize, close pane re-expands */
  assert(mux_split_h(ctx.mux) == 0);
  tab = mux_active_tab(ctx.mux);
  assert(tab && tab->num_panes == 2 && tab->split_dir == SPLIT_HORIZONTAL);
  assert(tab->active_pane == 1);
  assert(tab->panes[0]->term_rows == 12);
  assert(tab->panes[1]->term_rows == 12);
  assert(tab->panes[1]->start_row_px == 12 * 20);

  assert(mux_focus_dir(ctx.mux, MUX_DIR_UP) == 0);
  assert(tab->active_pane == 0);
  assert(mux_focus_dir(ctx.mux, MUX_DIR_DOWN) == 0);
  assert(tab->active_pane == 1);
  assert(mux_focus_dir(ctx.mux, MUX_DIR_LEFT) < 0);

  /* Resize (simulating font zoom from 10x20 to 8x16 on 800x500 -> 100x30) */
  assert(mux_resize(ctx.mux, 800, 500, 8, 16) == 0);
  assert(tab->term_rows == 30);
  assert(tab->panes[0]->term_rows == 15);
  assert(tab->panes[1]->term_rows == 15);
  assert(tab->panes[0]->term_cols == 100);
  assert(tab->panes[1]->start_row_px == 15 * 16);

  /* Close bottom pane -> top pane expands back to full 30 rows */
  assert(mux_close_active_pane(ctx.mux) == 0);
  assert(tab->num_panes == 1 && tab->split_dir == SPLIT_NONE);
  assert(tab->panes[0]->term_rows == 30);
  assert(tab->panes[0]->start_row_px == 0);

  /* Close final tab */
  assert(mux_close_active_pane(ctx.mux) == 0);
  assert(ctx.empty_called);

  mux_destroy(ctx.mux);
  eloop_destroy(el);
  printf("test_mux: PASS\n");
  return 0;
}

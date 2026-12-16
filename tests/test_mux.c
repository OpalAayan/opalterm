#include "app.h"
#include "core/eloop.h"
#include "mux/mux.h"

#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon-keysyms.h>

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
  size_t expected_panes;
} PanePredCtx;

static bool active_pane_count_is(void *ud) {
  PanePredCtx *p = ud;
  const Tab *t = mux_active_tab(p->mux);
  return t && tab_pane_count(t) == p->expected_panes;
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

static void send_copy_key(Mux *mux, xkb_keysym_t sym, uint32_t mods) {
  InputKeyEvent ev = {.keysym = sym, .mods = mods};
  mux_handle_key(mux, &ev);
}

int main(void) {
  Eloop *el = eloop_create();
  assert(el != NULL);

  AppConfig cfg = app_config_defaults();
  cfg.scrollback_lines = 64;
  cfg.padding_x = 0;
  cfg.padding_y = 0;
  TermMetrics tm = app_compute_metrics(800, 500, 10, 20, &cfg);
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

  /* Regression 1: Exit Tab 2 while Tab 1 stays alive */
  assert(mux_new_tab(ctx.mux) == 0);
  assert(mux_tab_count(ctx.mux) == 2);
  assert(mux_active_tab_index(ctx.mux) == 1);
  assert(mux_feed_input(ctx.mux, "exit\n", 5) == 0);

  TabPredCtx tpred = {.mux = ctx.mux, .expected_tabs = 1};
  pump_until(el, tab_count_is, &tpred, 2000);
  assert(mux_tab_count(ctx.mux) == 1);
  assert(!ctx.empty_called);

  /* Dynamic tabs beyond old limit of 8 */
  for (int i = 0; i < 12; i++)
    assert(mux_new_tab(ctx.mux) == 0);
  assert(mux_tab_count(ctx.mux) == 13);
  for (int i = 0; i < 12; i++)
    assert(mux_close_active_pane(ctx.mux) == 0);
  assert(mux_tab_count(ctx.mux) == 1);

  /* Arbitrary 3-pane binary split tree + resize + spatial focus */
  assert(mux_split_v(ctx.mux) == 0);
  assert(mux_split_h(ctx.mux) == 0);
  const Tab *tab = mux_active_tab(ctx.mux);
  assert(tab && tab_pane_count(tab) == 3);
  Pane *bot_right = mux_active_pane(ctx.mux);
  int half_cols = tm.grid_cols / 2;
  int right_cols = tm.grid_cols - half_cols;
  int top_rows = tm.grid_rows / 2;
  int bot_rows = tm.grid_rows - top_rows;
  assert(bot_right->term_cols == right_cols &&
         bot_right->term_rows == bot_rows);

  assert(mux_focus_dir(ctx.mux, MUX_DIR_UP) == 0);
  Pane *top_right = mux_active_pane(ctx.mux);
  assert(top_right != bot_right && top_right->term_rows == top_rows);

  assert(mux_focus_dir(ctx.mux, MUX_DIR_LEFT) == 0);
  Pane *left_pane = mux_active_pane(ctx.mux);
  assert(left_pane->term_cols == half_cols &&
         left_pane->term_rows == tm.grid_rows);

  /* Resize vertical divider right */
  assert(mux_resize_pane(ctx.mux, MUX_DIR_RIGHT) == 0);
  assert(left_pane->term_cols > half_cols &&
         top_right->term_cols < right_cols);

  /* Exit two split panes -> back to 1 full pane */
  assert(mux_focus_dir(ctx.mux, MUX_DIR_RIGHT) == 0);
  assert(mux_feed_input(ctx.mux, "exit\n", 5) == 0);
  PanePredCtx ppred2 = {.mux = ctx.mux, .expected_panes = 2};
  pump_until(el, active_pane_count_is, &ppred2, 2000);
  assert(tab_pane_count(mux_active_tab(ctx.mux)) == 2);

  assert(mux_close_active_pane(ctx.mux) == 0);
  assert(tab_pane_count(mux_active_tab(ctx.mux)) == 1);
  Pane *p0 = mux_active_pane(ctx.mux);
  assert(p0->term_cols == tm.grid_cols && p0->term_rows == tm.grid_rows);

  /* Verify Nord 16-color ANSI palette (color 4 = #81A1C1, not VGA #0000AA) */
  VTermColor c4;
  vterm_state_get_palette_color(vterm_obtain_state(p0->vt), 4, &c4);
  assert(c4.rgb.red == 0x81 && c4.rgb.green == 0xA1 && c4.rgb.blue == 0xC1);

  /* Full libvterm callbacks: title, cursor shape/visibility, bell, altscreen, scrollback */
  const char *meta = "\x1b]2;MyShell\x07\x1b[5 q\x1b[?25l\x07";
  vterm_input_write(p0->vt, meta, strlen(meta));
  vterm_screen_flush_damage(p0->vtscreen);
  assert(strcmp(p0->title, "MyShell") == 0);
  assert(p0->cursor_shape == VTERM_PROP_CURSORSHAPE_BAR_LEFT);
  assert(!p0->cursor_visible);
  assert(p0->bell_flash && p0->bell_count >= 1);

  vterm_input_write(p0->vt, "\x1b[?25h", 6);
  vterm_screen_flush_damage(p0->vtscreen);
  assert(p0->cursor_visible);

  /* Scrollback push + scroll_up/down + copy mode yank + paste */
  vterm_input_write(p0->vt, "\x1b[2J\x1b[H", 7);
  for (int i = 1; i <= 35; i++) {
    char line[32];
    int n = snprintf(line, sizeof(line), "LINE_%02d\r\n", i);
    vterm_input_write(p0->vt, line, (size_t)n);
  }
  vterm_screen_flush_damage(p0->vtscreen);
  assert(scrollback_count(p0->scrollback) >= 10);

  assert(mux_scroll_up(ctx.mux, 5) == 0);
  assert(p0->scroll_offset == 5);
  assert(mux_scroll_down(ctx.mux, 2) == 0);
  assert(p0->scroll_offset == 3);

  /* Altscreen clears scroll_offset automatically */
  vterm_input_write(p0->vt, "\x1b[?1049h", 8);
  vterm_screen_flush_damage(p0->vtscreen);
  assert(p0->altscreen && p0->scroll_offset == 0);
  vterm_input_write(p0->vt, "\x1b[?1049l", 8);
  vterm_screen_flush_damage(p0->vtscreen);
  assert(!p0->altscreen);

  /* Write a known line at scrollback top/screen and yank via keyboard copy mode */
  vterm_input_write(p0->vt, "\x1b[2J\x1b[HALPHA_BETA\r\nGAMMA_DELTA", 28);
  vterm_screen_flush_damage(p0->vtscreen);

  assert(mux_enter_copy_mode(ctx.mux) == 0);
  assert(mux_in_copy_mode(ctx.mux));
  send_copy_key(ctx.mux, XKB_KEY_k, 0); /* move to line 0 (from row 1 or 0) */
  /* Put cursor explicitly at (0, 0) using Home + g if empty sb, wait: let's move cleanly */
  mux_exit_copy_mode(ctx.mux);

  p0->scroll_offset = 0;
  vterm_input_write(p0->vt, "\x1b[2J\x1b[HCOPY_HELLO_WORLD\x1b[2;1H", 29);
  vterm_screen_flush_damage(p0->vtscreen);
  assert(mux_enter_copy_mode(ctx.mux) == 0);
  send_copy_key(ctx.mux, XKB_KEY_k, 0);      /* row 0 */
  send_copy_key(ctx.mux, XKB_KEY_0, 0);      /* col 0 */
  send_copy_key(ctx.mux, XKB_KEY_v, 0);      /* start selection */
  for (int i = 0; i < 9; i++)                /* col 9 -> "COPY_HELLO" */
    send_copy_key(ctx.mux, XKB_KEY_l, 0);
  send_copy_key(ctx.mux, XKB_KEY_y, 0);      /* yank & exit copy mode */
  assert(!mux_in_copy_mode(ctx.mux));

  size_t clip_len = 0;
  const char *clip = mux_clipboard(ctx.mux, &clip_len);
  assert(clip_len == 10 && strcmp(clip, "COPY_HELLO") == 0);

  /* Paste + DSR vterm_output_set_callback roundtrip */
  const char *cmd =
      "stty raw -echo; printf 'READY\\n'; "
      "dd bs=1 count=6 2>/dev/null | tr '\\033' 'E'\n";
  assert(mux_feed_input(ctx.mux, cmd, strlen(cmd)) == 0);
  ScreenPredCtx ready_pred = {
      .vts = p0->vtscreen,
      .rows = p0->term_rows,
      .cols = p0->term_cols,
      .needle = "READY",
  };
  pump_until(el, screen_has_needle, &ready_pred, 2000);
  assert(screen_has_needle(&ready_pred));

  VTermPos cpos = {0, 0};
  vterm_state_get_cursorpos(vterm_obtain_state(p0->vt), &cpos);
  char expected_dsr[32];
  snprintf(expected_dsr, sizeof(expected_dsr), "E[%d;%dR", cpos.row + 1,
           cpos.col + 1);
  vterm_input_write(p0->vt, "\x1b[6n", 4);
  ScreenPredCtx spred = {
      .vts = p0->vtscreen,
      .rows = p0->term_rows,
      .cols = p0->term_cols,
      .needle = expected_dsr,
  };
  pump_until(el, screen_has_needle, &spred, 2000);
  assert(screen_has_needle(&spred));

  /* Close final tab */
  assert(mux_close_active_pane(ctx.mux) == 0);
  assert(ctx.empty_called);

  mux_destroy(ctx.mux);
  eloop_destroy(el);
  printf("test_mux: PASS\n");
  return 0;
}

#include "app.h"
#include "core/eloop.h"
#include "mux/mux.h"

#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon.h>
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
  InputKeyEvent ev = {
      .keysym = sym,
      .codepoint = xkb_keysym_to_utf32(sym),
      .mods = mods,
  };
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

  /* Phase 6: tab select, top/bottom scroll, pointer focus/wheel/drag/middle, search */
  assert(mux_new_tab(ctx.mux) == 0);
  assert(mux_tab_count(ctx.mux) == 2 && mux_active_tab_index(ctx.mux) == 1);
  assert(mux_select_tab(ctx.mux, 0) == 0 && mux_active_tab_index(ctx.mux) == 0);
  assert(mux_select_tab(ctx.mux, 99) == -EINVAL);

  /* Click tab #2 in tab bar */
  char lbl0[48];
  int lbl0_len = mux_format_tab_label(mux_get_tab(ctx.mux, 0), 0, lbl0,
                                      sizeof(lbl0));
  InputPointerEvent pev = {
      .kind = INPUT_PTR_BUTTON,
      .x = (lbl0_len + 1) * 10 + 5,
      .y = 4,
      .button = INPUT_PTR_BTN_LEFT,
      .pressed = true,
      .click_count = 1,
  };
  int hit_t = mux_tab_at_pixel(ctx.mux, pev.x, pev.y);
  assert(hit_t == 1);
  mux_handle_pointer(ctx.mux, &pev);
  assert(mux_active_tab_index(ctx.mux) == 1);

  /* Close second tab, return to tab 0 */
  assert(mux_close_active_pane(ctx.mux) == 0);
  assert(mux_tab_count(ctx.mux) == 1);
  p0 = mux_active_pane(ctx.mux);

  /* Generate numbered scrollback lines for search and wheel/top/bottom */
  vterm_input_write(p0->vt, "\x1b[2J\x1b[H", 7);
  for (int i = 1; i <= 40; i++) {
    char sbuf[40];
    int n = snprintf(sbuf, sizeof(sbuf), "FINDME_%02d ALPHA_WORD\r\n", i);
    vterm_input_write(p0->vt, sbuf, (size_t)n);
  }
  vterm_screen_flush_damage(p0->vtscreen);

  /* Scroll top/bottom helpers */
  assert(mux_scroll_top(ctx.mux) == 0 &&
         p0->scroll_offset == scrollback_count(p0->scrollback));
  assert(mux_scroll_bottom(ctx.mux) == 0 && p0->scroll_offset == 0);

  /* Copy-mode scrollback search ('/', 'n', 'N', plus missing query) */
  assert(mux_enter_copy_mode(ctx.mux) == 0);
  send_copy_key(ctx.mux, XKB_KEY_slash, 0);
  const char *q = "findme_03";
  for (size_t k = 0; q[k]; k++)
    send_copy_key(ctx.mux, (xkb_keysym_t)q[k], 0);
  send_copy_key(ctx.mux, XKB_KEY_Return, 0);
  assert(p0->copy.active && !p0->copy.search_no_match);
  assert(p0->copy.search_len == strlen(q));
  assert(p0->copy.cursor_col == 0);
  VTermScreenCell match_cell;
  assert(pane_get_logical_cell(p0, p0->copy.cursor_line, 8, &match_cell) == 0);
  assert(match_cell.chars[0] == '3');

  /* Also search generic prefix + n/N */
  send_copy_key(ctx.mux, XKB_KEY_slash, 0);
  const char *q2 = "FINDME_";
  for (size_t k = 0; q2[k]; k++)
    send_copy_key(ctx.mux, (xkb_keysym_t)q2[k], 0);
  send_copy_key(ctx.mux, XKB_KEY_Return, 0);
  int line1 = p0->copy.cursor_line;
  send_copy_key(ctx.mux, XKB_KEY_n, 0);
  int line2 = p0->copy.cursor_line;
  assert(line2 != line1);
  send_copy_key(ctx.mux, XKB_KEY_N, INPUT_MOD_SHIFT);
  assert(p0->copy.cursor_line == line1);

  /* Unmatched search sets search_no_match */
  send_copy_key(ctx.mux, XKB_KEY_slash, 0);
  send_copy_key(ctx.mux, XKB_KEY_z, 0);
  send_copy_key(ctx.mux, XKB_KEY_z, 0);
  send_copy_key(ctx.mux, XKB_KEY_Return, 0);
  assert(p0->copy.search_no_match);
  mux_exit_copy_mode(ctx.mux);

  /* Split vertically, hover-scroll right pane without stealing focus, then click to focus */
  assert(mux_split_v(ctx.mux) == 0);
  const Tab *split_tab = mux_active_tab(ctx.mux);
  assert(tab_pane_count(split_tab) == 2);
  Pane *right_p = mux_active_pane(ctx.mux);
  assert(mux_focus_dir(ctx.mux, MUX_DIR_LEFT) == 0);
  Pane *left_p = mux_active_pane(ctx.mux);
  assert(left_p != right_p);

  for (int i = 1; i <= 35; i++) {
    char sbuf[32];
    int n = snprintf(sbuf, sizeof(sbuf), "RPANE_%02d\r\n", i);
    vterm_input_write(right_p->vt, sbuf, (size_t)n);
  }
  vterm_screen_flush_damage(right_p->vtscreen);

  int rpx = tm.work_x + right_p->start_col_px + 20;
  int rpy = tm.work_y + right_p->start_row_px + 20;
  InputPointerEvent wev = {
      .kind = INPUT_PTR_WHEEL,
      .x = rpx,
      .y = rpy,
      .wheel_steps = 2,
  };
  mux_handle_pointer(ctx.mux, &wev);
  assert(right_p->scroll_offset > 0);
  assert(mux_active_pane(ctx.mux) == left_p); /* focus stays on left pane */

  /* Click right pane to focus + double-click word yank */
  vterm_input_write(left_p->vt, "\x1b[2J\x1b[HDRAG_TEST WORD_TWO", 25);
  vterm_screen_flush_damage(left_p->vtscreen);
  int lpx = tm.work_x + left_p->start_col_px + 2;
  int lpy = tm.work_y + left_p->start_row_px + 2;
  InputPointerEvent dbl = {
      .kind = INPUT_PTR_BUTTON,
      .x = lpx,
      .y = lpy,
      .button = INPUT_PTR_BTN_LEFT,
      .pressed = true,
      .click_count = 2,
  };
  mux_handle_pointer(ctx.mux, &dbl);
  dbl.pressed = false;
  mux_handle_pointer(ctx.mux, &dbl);
  clip = mux_clipboard(ctx.mux, &clip_len);
  assert(clip_len == 9 && strcmp(clip, "DRAG_TEST") == 0);

  /* Click right pane to focus, drag-select 4 chars ("WORD"), release yanks */
  InputPointerEvent click_r = {
      .kind = INPUT_PTR_BUTTON,
      .x = rpx,
      .y = rpy,
      .button = INPUT_PTR_BTN_LEFT,
      .pressed = true,
      .click_count = 1,
  };
  mux_handle_pointer(ctx.mux, &click_r);
  assert(mux_active_pane(ctx.mux) == right_p);
  click_r.pressed = false;
  mux_handle_pointer(ctx.mux, &click_r);

  int drag_x0 = tm.work_x + left_p->start_col_px + 10 * 10 + 1; /* col 10 ('W') */
  int drag_x1 = tm.work_x + left_p->start_col_px + 13 * 10 + 1; /* col 13 ('D') */
  InputPointerEvent drag = {
      .kind = INPUT_PTR_BUTTON,
      .x = drag_x0,
      .y = lpy,
      .button = INPUT_PTR_BTN_LEFT,
      .pressed = true,
      .click_count = 1,
  };
  mux_handle_pointer(ctx.mux, &drag);
  InputPointerEvent mov = {
      .kind = INPUT_PTR_MOVE,
      .x = drag_x1,
      .y = lpy,
      .buttons_mask = 1U << INPUT_PTR_BTN_LEFT,
  };
  mux_handle_pointer(ctx.mux, &mov);
  drag.x = drag_x1;
  drag.pressed = false;
  mux_handle_pointer(ctx.mux, &drag);
  clip = mux_clipboard(ctx.mux, &clip_len);
  assert(clip_len == 4 && strcmp(clip, "WORD") == 0);

  /* Middle-click calls mux_paste cleanly; captured mouse forwards unless Shift */
  InputPointerEvent mid = {
      .kind = INPUT_PTR_BUTTON,
      .x = lpx,
      .y = lpy,
      .button = INPUT_PTR_BTN_MIDDLE,
      .pressed = true,
  };
  mux_handle_pointer(ctx.mux, &mid);
  mid.pressed = false;
  mux_handle_pointer(ctx.mux, &mid);

  left_p->scroll_offset = 0;
  vterm_input_write(left_p->vt, "\x1b[?1000h", 8);
  vterm_screen_flush_damage(left_p->vtscreen);
  assert(left_p->mouse_mode == VTERM_PROP_MOUSE_CLICK);

  /* Without Shift: wheel does NOT change local scroll_offset (forwards to vterm) */
  wev.x = lpx;
  wev.y = lpy;
  wev.wheel_steps = 2;
  wev.mods = 0;
  mux_handle_pointer(ctx.mux, &wev);
  assert(left_p->scroll_offset == 0);

  /* With Shift held: wheel bypasses app mouse capture and scrolls locally */
  for (int i = 1; i <= 35; i++) {
    char sbuf[32];
    int n = snprintf(sbuf, sizeof(sbuf), "CAPTURE_%02d\r\n", i);
    vterm_input_write(left_p->vt, sbuf, (size_t)n);
  }
  vterm_screen_flush_damage(left_p->vtscreen);
  wev.mods = INPUT_MOD_SHIFT;
  mux_handle_pointer(ctx.mux, &wev);
  assert(left_p->scroll_offset > 0);
  vterm_input_write(left_p->vt, "\x1b[?1000l", 8);
  vterm_screen_flush_damage(left_p->vtscreen);

  /* Close split pane back to 1 */
  assert(mux_close_active_pane(ctx.mux) == 0);

  /* Regression: closing middle tab (4 of 6) closes active tab 4, keeps tab 6,
   * focuses tab 3, and adjusts active_tab cleanly when a left tab exits. */
  vterm_input_write(mux_active_pane(ctx.mux)->vt, "\x1b]2;TAB_1\x07", 10);
  for (int i = 2; i <= 6; i++) {
    assert(mux_new_tab(ctx.mux) == 0);
    char tseq[32];
    int n = snprintf(tseq, sizeof(tseq), "\x1b]2;TAB_%d\x07", i);
    vterm_input_write(mux_active_pane(ctx.mux)->vt, tseq, (size_t)n);
  }
  assert(mux_tab_count(ctx.mux) == 6);
  assert(mux_select_tab(ctx.mux, 3) == 0); /* TAB_4 */
  assert(strcmp(mux_active_pane(ctx.mux)->title, "TAB_4") == 0);
  assert(mux_close_active_pane(ctx.mux) == 0);
  assert(mux_tab_count(ctx.mux) == 5);
  assert(mux_active_tab_index(ctx.mux) == 2);
  assert(strcmp(mux_active_pane(ctx.mux)->title, "TAB_3") == 0);
  const char *expected_titles[5] = {"TAB_1", "TAB_2", "TAB_3", "TAB_5", "TAB_6"};
  for (size_t i = 0; i < 5; i++) {
    const Tab *ti = mux_get_tab(ctx.mux, i);
    assert(ti && ti->active_pane &&
           strcmp(ti->active_pane->title, expected_titles[i]) == 0);
  }

  /* Select TAB_5 (idx 3), exit TAB_1's child in background -> focus stays TAB_5 */
  assert(mux_select_tab(ctx.mux, 3) == 0);
  assert(strcmp(mux_active_pane(ctx.mux)->title, "TAB_5") == 0);
  const Tab *t0 = mux_get_tab(ctx.mux, 0);
  assert(t0 && t0->active_pane && t0->active_pane->pty);
  assert(pty_write(t0->active_pane->pty, "exit\n", 5) == 0);
  tpred.expected_tabs = 4;
  pump_until(el, tab_count_is, &tpred, 2000);
  assert(mux_tab_count(ctx.mux) == 4);
  assert(strcmp(mux_active_pane(ctx.mux)->title, "TAB_5") == 0);

  /* Close active multi-pane tab in one call with mux_close_active_tab */
  assert(mux_split_v(ctx.mux) == 0);
  assert(tab_pane_count(mux_active_tab(ctx.mux)) == 2);
  assert(mux_close_active_tab(ctx.mux) == 0);
  assert(mux_tab_count(ctx.mux) == 3);
  while (mux_tab_count(ctx.mux) > 1)
    assert(mux_close_active_tab(ctx.mux) == 0);
  assert(mux_tab_count(ctx.mux) == 1);

  /* Sixel DCS storage, scrollback shift, clear removal, DA1/XTSMGRAPHICS/XTWINOPS */
  p0 = mux_active_pane(ctx.mux);
  vterm_input_write(p0->vt, "\x1b[2J\x1b[H", 7);
  const char *sx = "\x1bP0;1;0q\"1;1;8;12#1;2;100;0;0!8~-!8~\x1b\\";
  vterm_input_write(p0->vt, sx, strlen(sx));
  mux_flush_sixel_newlines(p0);
  assert(p0->num_sixels == 1 && p0->sixels[0].img->width == 8U &&
         p0->sixels[0].img->height == 12U);
  int orig_line = p0->sixels[0].anchor_line;
  for (int i = 0; i < 30; i++)
    vterm_input_write(p0->vt, "scroll_push\r\n", 13);
  vterm_screen_flush_damage(p0->vtscreen);
  assert(p0->sixels[0].anchor_line < orig_line);

  /* Place fresh live sixel and verify clear (\x1b[2J) removes only live ones */
  vterm_input_write(p0->vt, "\x1b[2J\x1b[H", 7);
  vterm_input_write(p0->vt, sx, strlen(sx));
  mux_flush_sixel_newlines(p0);
  assert(p0->num_sixels == 2 && p0->sixels[1].anchor_line >= 0);
  vterm_input_write(p0->vt, "\x1b[2J\x1b[H", 7);
  vterm_screen_flush_damage(p0->vtscreen);
  assert(p0->num_sixels == 1 && p0->sixels[0].anchor_line < 0);

  /* DA1, XTSMGRAPHICS, XTWINOPS replies echoed via sh cat-like loop */
  const char *qloop =
      "stty raw -echo; printf 'QREADY\\n'; "
      "dd bs=1 count=33 2>/dev/null | tr '\\033' 'E'\n";
  assert(mux_feed_input(ctx.mux, qloop, strlen(qloop)) == 0);
  ScreenPredCtx qpred = {
      .vts = p0->vtscreen,
      .rows = p0->term_rows,
      .cols = p0->term_cols,
      .needle = "QREADY",
  };
  pump_until(el, screen_has_needle, &qpred, 2000);
  assert(screen_has_needle(&qpred));
  const char *queries = "\x1b[c\x1b[?1;1;0S\x1b[16t";
  vterm_input_write(p0->vt, queries, strlen(queries));
  ScreenPredCtx da1_pred = {
      .vts = p0->vtscreen,
      .rows = p0->term_rows,
      .cols = p0->term_cols,
      .needle = "E[?62;1;2;4cE[?1;0;256SE[6;20;10t",
  };
  pump_until(el, screen_has_needle, &da1_pred, 2000);
  assert(screen_has_needle(&da1_pred));

  /* OSC 7 CWD tracking + OSC 133 prompt recording/jump + cursor restore */
  vterm_input_write(p0->vt, "\x1b[2J\x1b[H", 7);
  vterm_input_write(p0->vt, "\x1b]7;file://vm/tmp/my%20dir\x07", 28);
  assert(strcmp(p0->cwd, "/tmp/my dir") == 0);

  p0->cursor_shape = CURSOR_SHAPE_BEAM;
  cfg.cursor_shape = CURSOR_SHAPE_HOLLOW;
  vterm_input_write(p0->vt, "\x1b]133;A\x07", 8);
  assert(p0->cursor_shape == CURSOR_SHAPE_HOLLOW);
  assert(p0->num_prompts >= 1);

  for (int i = 0; i < 30; i++)
    vterm_input_write(p0->vt, "cmd_out\r\n", 9);
  vterm_input_write(p0->vt, "\x1b]133;A\x07", 8);
  for (int i = 0; i < 30; i++)
    vterm_input_write(p0->vt, "later_out\r\n", 11);
  vterm_screen_flush_damage(p0->vtscreen);

  assert(p0->scroll_offset == 0);
  assert(mux_jump_prompt(ctx.mux, -1) == 0);
  assert(p0->scroll_offset > 0);
  size_t off1 = p0->scroll_offset;
  assert(mux_jump_prompt(ctx.mux, -1) == 0);
  assert(p0->scroll_offset > off1);
  assert(mux_jump_prompt(ctx.mux, 1) == 0);
  assert(p0->scroll_offset == off1);
  assert(mux_jump_prompt(ctx.mux, 1) == 0);
  assert(p0->scroll_offset == 0);

  /* Close final tab */
  assert(mux_close_active_pane(ctx.mux) == 0);
  assert(ctx.empty_called);

  mux_destroy(ctx.mux);
  eloop_destroy(el);
  printf("test_mux: PASS\n");
  return 0;
}

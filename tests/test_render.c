#include "app.h"
#include "core/eloop.h"
#include "mux/mux.h"
#include "video/font.h"
#include "video/render.h"

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <vterm.h>

static void sleep_16ms(void) {
  struct timespec ts = {0, 16000000L};
  nanosleep(&ts, NULL);
}

static void on_mux_empty(void *ud) { (void)ud; }

int main(void) {
  /* Verify divisionless SWAR blend + dim helper accuracy. */
  assert(render_blend_xrgb(0x00ABCDEFU, 0x00123456U, 0) == 0x00123456U);
  assert(render_blend_xrgb(0x00ABCDEFU, 0x00123456U, 255) == 0x00ABCDEFU);
  uint32_t mid = render_blend_xrgb(0x00FFFFFFU, 0x00000000U, 128);
  assert((mid & 0xFFU) >= 127U && (mid & 0xFFU) <= 129U);
  uint32_t dimmed = render_dim_xrgb(0x00FFFFFFU, 0x00000000U);
  assert((dimmed & 0xFFU) == 155U);

  FontState fs;
  assert(font_init(&fs, "FiraCode Nerd Font Mono", 16, 2) == 0);

  uint32_t fb_w = 640;
  uint32_t fb_h = 360;
  uint32_t stride_px = fb_w + 16;
  size_t buf_pixels = (size_t)stride_px * (size_t)fb_h;
  uint32_t *buf[2];
  buf[0] = calloc(buf_pixels, sizeof(uint32_t));
  buf[1] = calloc(buf_pixels, sizeof(uint32_t));
  assert(buf[0] && buf[1]);

  Eloop *el = eloop_create();
  assert(el != NULL);

  AppConfig cfg = app_config_defaults();
  cfg.font_size = 16;
  const char *argv[] = {"/bin/sh", "-c", "sleep 2", NULL};
  PtySpawnOpts opts = {
      .uid = getuid(),
      .gid = getgid(),
      .user = "test",
      .home = "/tmp",
      .shell = "/bin/sh",
      .argv = argv,
  };

  Mux *mux = mux_create(el, &cfg, fb_w, fb_h, fs.cell_w, fs.cell_h, &opts,
                        on_mux_empty, NULL);
  assert(mux != NULL);

  Renderer *r = render_create(fb_w, fb_h, &fs, &cfg);
  assert(r != NULL);

  Pane *pane = mux_active_pane(mux);
  assert(pane != NULL);

  /* Render styled text (bold, italic, curly underline, strike, bar cursor). */
  const char *styled = "\x1b[2J\x1b[H\x1b[1;3;4:3;9mHello\x1b[0m\x1b[5 q";
  vterm_input_write(pane->vt, styled, strlen(styled));
  vterm_screen_flush_damage(pane->vtscreen);

  RenderRect dmg[64];
  size_t n_dmg = 0;

  /* Pass 1 into buf[0]: full redraw + dirty drops from 2 -> 1. */
  assert(render_frame(r, buf[0], stride_px, &fs, mux, &cfg, dmg, 64, &n_dmg) ==
         0);
  assert(n_dmg > 0);
  assert(render_has_dirty(r));

  /* Pass 2 into buf[1]: syncs second double buffer -> buf[0] == buf[1]. */
  assert(render_frame(r, buf[1], stride_px, &fs, mux, &cfg, dmg, 64, &n_dmg) ==
         0);
  assert(n_dmg > 0);
  assert(!render_has_dirty(r));
  assert(memcmp(buf[0], buf[1], buf_pixels * sizeof(uint32_t)) == 0);

  /* Pass 3 with no changes: 0 damage. */
  assert(render_frame(r, buf[0], stride_px, &fs, mux, &cfg, dmg, 64, &n_dmg) ==
         0);
  assert(n_dmg == 0);

  /* Multi-pane binary split + copy selection + tabbar badge. */
  assert(mux_split_v(mux) == 0);
  assert(mux_split_h(mux) == 0);
  assert(mux_enter_copy_mode(mux) == 0);
  assert(render_frame(r, buf[0], stride_px, &fs, mux, &cfg, dmg, 64, &n_dmg) ==
         0);
  assert(n_dmg > 0);
  assert(render_frame(r, buf[1], stride_px, &fs, mux, &cfg, dmg, 64, &n_dmg) ==
         0);
  assert(!render_has_dirty(r));
  assert(memcmp(buf[0], buf[1], buf_pixels * sizeof(uint32_t)) == 0);
  mux_exit_copy_mode(mux);

  /* Close split back down, write wide glyph then overwrite with narrow 'X'. */
  assert(mux_close_active_pane(mux) == 0);
  assert(mux_close_active_pane(mux) == 0);
  pane = mux_active_pane(mux);

  const char *wide_msg = "\x1b[2;1H\xE4\xB8\xAD";
  vterm_input_write(pane->vt, wide_msg, strlen(wide_msg));
  vterm_screen_flush_damage(pane->vtscreen);
  assert(render_frame(r, buf[0], stride_px, &fs, mux, &cfg, dmg, 64, &n_dmg) ==
         0);
  assert(render_frame(r, buf[1], stride_px, &fs, mux, &cfg, dmg, 64, &n_dmg) ==
         0);

  const char *narrow_msg = "\x1b[2;1HX ";
  vterm_input_write(pane->vt, narrow_msg, strlen(narrow_msg));
  vterm_screen_flush_damage(pane->vtscreen);
  assert(render_frame(r, buf[0], stride_px, &fs, mux, &cfg, dmg, 64, &n_dmg) ==
         0);
  assert(n_dmg > 0 && n_dmg < 10);
  assert(render_frame(r, buf[1], stride_px, &fs, mux, &cfg, dmg, 64, &n_dmg) ==
         0);
  assert(!render_has_dirty(r));
  assert(memcmp(buf[0], buf[1], buf_pixels * sizeof(uint32_t)) == 0);

  /* Resize / font zoom path. */
  assert(font_resize(&fs, 22) == 0);
  assert(render_resize(r, fb_w, fb_h, &fs, &cfg) == 0);
  assert(mux_resize(mux, fb_w, fb_h, fs.cell_w, fs.cell_h) == 0);
  assert(render_frame(r, buf[0], stride_px, &fs, mux, &cfg, dmg, 64, &n_dmg) ==
         0);
  assert(n_dmg == 1 && dmg[0].x2 == (int32_t)fb_w &&
         dmg[0].y2 == (int32_t)fb_h);
  assert(render_frame(r, buf[1], stride_px, &fs, mux, &cfg, dmg, 64, &n_dmg) ==
         0);
  assert(memcmp(buf[0], buf[1], buf_pixels * sizeof(uint32_t)) == 0);

  /* Scrollbar thumb rendering when scroll_offset > 0 and cleanup on return. */
  pane = mux_active_pane(mux);
  vterm_input_write(pane->vt, "\x1b[2J\x1b[H", 7);
  for (int i = 0; i < 40; i++)
    vterm_input_write(pane->vt, "scrollback test line\r\n", 22);
  vterm_screen_flush_damage(pane->vtscreen);
  assert(mux_scroll_up(mux, 5) == 0);
  assert(render_frame(r, buf[0], stride_px, &fs, mux, &cfg, dmg, 64, &n_dmg) ==
         0);
  assert(n_dmg > 0);
  assert(render_frame(r, buf[1], stride_px, &fs, mux, &cfg, dmg, 64, &n_dmg) ==
         0);
  assert(memcmp(buf[0], buf[1], buf_pixels * sizeof(uint32_t)) == 0);

  TermMetrics tm_sb =
      app_compute_metrics(fb_w, fb_h, fs.cell_w, fs.cell_h, &cfg);
  int sb_px = tm_sb.work_x + pane->start_col_px + pane->term_cols * fs.cell_w - 2;
  int sb_py_start = tm_sb.work_y + pane->start_row_px;
  int sb_py_end = sb_py_start + pane->term_rows * fs.cell_h;
  bool found_thumb = false;
  for (int y = sb_py_start; y < sb_py_end; y++) {
    if (buf[0][(size_t)y * stride_px + (size_t)sb_px] == cfg.tabbar_active) {
      found_thumb = true;
      break;
    }
  }
  assert(found_thumb);

  assert(mux_scroll_bottom(mux) == 0);
  assert(render_frame(r, buf[0], stride_px, &fs, mux, &cfg, dmg, 64, &n_dmg) ==
         0);
  assert(render_frame(r, buf[1], stride_px, &fs, mux, &cfg, dmg, 64, &n_dmg) ==
         0);
  assert(memcmp(buf[0], buf[1], buf_pixels * sizeof(uint32_t)) == 0);

  /* Software I-beam pointer draw -> move -> hide leaves zero ghost pixels. */
  uint32_t saved_at_120 = buf[0][(size_t)120 * stride_px + 120U];
  render_set_sw_pointer(r, true, 120, 120);
  assert(render_has_dirty(r));
  assert(render_frame(r, buf[0], stride_px, &fs, mux, &cfg, dmg, 64, &n_dmg) ==
         0);
  assert(n_dmg > 0);
  assert(render_frame(r, buf[1], stride_px, &fs, mux, &cfg, dmg, 64, &n_dmg) ==
         0);
  assert(memcmp(buf[0], buf[1], buf_pixels * sizeof(uint32_t)) == 0);
  assert(buf[0][(size_t)120 * stride_px + 120U] == 0x00ECEFF4U);

  render_set_sw_pointer(r, true, 300, 200);
  assert(render_frame(r, buf[0], stride_px, &fs, mux, &cfg, dmg, 64, &n_dmg) ==
         0);
  assert(render_frame(r, buf[1], stride_px, &fs, mux, &cfg, dmg, 64, &n_dmg) ==
         0);
  assert(memcmp(buf[0], buf[1], buf_pixels * sizeof(uint32_t)) == 0);
  assert(buf[0][(size_t)120 * stride_px + 120U] == saved_at_120);
  assert(buf[0][(size_t)200 * stride_px + 300U] == 0x00ECEFF4U);

  render_set_sw_pointer(r, false, 0, 0);
  assert(render_frame(r, buf[0], stride_px, &fs, mux, &cfg, dmg, 64, &n_dmg) ==
         0);
  assert(render_frame(r, buf[1], stride_px, &fs, mux, &cfg, dmg, 64, &n_dmg) ==
         0);
  assert(memcmp(buf[0], buf[1], buf_pixels * sizeof(uint32_t)) == 0);

  /* Phase 6C: 4 cursor shapes (beam, hollow, underline), blink, Sixel blit, trail */
  pane = mux_active_pane(mux);
  vterm_input_write(pane->vt, "\x1b[2J\x1b[H", 7);
  vterm_screen_flush_damage(pane->vtscreen);

  pane->cursor_shape = CURSOR_SHAPE_HOLLOW;
  pane->cursor_blink = true;
  render_set_cursor_blink_phase(r, true);
  assert(render_frame(r, buf[0], stride_px, &fs, mux, &cfg, dmg, 64, &n_dmg) ==
         0);
  assert(render_frame(r, buf[1], stride_px, &fs, mux, &cfg, dmg, 64, &n_dmg) ==
         0);
  assert(memcmp(buf[0], buf[1], buf_pixels * sizeof(uint32_t)) == 0);
  int cx0 = tm_sb.work_x + pane->start_col_px;
  int cy0 = tm_sb.work_y + pane->start_row_px;
  assert(buf[0][(size_t)cy0 * stride_px + (size_t)cx0] == cfg.cursor_bg);
  assert(buf[0][(size_t)(cy0 + fs.cell_h / 2) * stride_px +
                (size_t)(cx0 + fs.cell_w / 2)] == cfg.default_bg);

  /* Blink phase off hides live cursor cleanly */
  render_set_cursor_blink_phase(r, false);
  assert(render_frame(r, buf[0], stride_px, &fs, mux, &cfg, dmg, 64, &n_dmg) ==
         0);
  assert(render_frame(r, buf[1], stride_px, &fs, mux, &cfg, dmg, 64, &n_dmg) ==
         0);
  assert(memcmp(buf[0], buf[1], buf_pixels * sizeof(uint32_t)) == 0);
  assert(buf[0][(size_t)cy0 * stride_px + (size_t)cx0] == cfg.default_bg);
  render_set_cursor_blink_phase(r, true);

  /* Beam & underline cursor shapes */
  pane->cursor_shape = CURSOR_SHAPE_BEAM;
  assert(render_frame(r, buf[0], stride_px, &fs, mux, &cfg, dmg, 64, &n_dmg) ==
         0);
  assert(render_frame(r, buf[1], stride_px, &fs, mux, &cfg, dmg, 64, &n_dmg) ==
         0);
  assert(buf[0][(size_t)(cy0 + fs.cell_h / 2) * stride_px + (size_t)cx0] ==
         cfg.cursor_bg);

  pane->cursor_shape = CURSOR_SHAPE_UNDERLINE;
  assert(render_frame(r, buf[0], stride_px, &fs, mux, &cfg, dmg, 64, &n_dmg) ==
         0);
  assert(render_frame(r, buf[1], stride_px, &fs, mux, &cfg, dmg, 64, &n_dmg) ==
         0);
  assert(buf[0][(size_t)(cy0 + fs.cell_h - 1) * stride_px + (size_t)cx0] ==
         cfg.cursor_bg);

  /* Inline Sixel blitting + scrollback shift */
  vterm_input_write(pane->vt, "\x1b[2J\x1b[H", 7);
  const char *sx_red = "\x1bP0;1;0q\"1;1;12;12#1;2;100;0;0!12~-!12~\x1b\\";
  vterm_input_write(pane->vt, sx_red, strlen(sx_red));
  mux_flush_sixel_newlines(pane);
  assert(render_frame(r, buf[0], stride_px, &fs, mux, &cfg, dmg, 64, &n_dmg) ==
         0);
  assert(render_frame(r, buf[1], stride_px, &fs, mux, &cfg, dmg, 64, &n_dmg) ==
         0);
  assert(memcmp(buf[0], buf[1], buf_pixels * sizeof(uint32_t)) == 0);
  assert(buf[0][(size_t)(cy0 + 2) * stride_px + (size_t)(cx0 + 2)] ==
         0x00FF0000U);

  /* Kitty-style cursor trail activation and clean convergence */
  cfg.cursor_trail_ms = 120;
  cfg.cursor_trail_threshold = 2;
  vterm_input_write(pane->vt, "\x1b[2J\x1b[1;1H", 10);
  vterm_screen_flush_damage(pane->vtscreen);
  assert(render_frame(r, buf[0], stride_px, &fs, mux, &cfg, dmg, 64, &n_dmg) ==
         0);
  assert(render_frame(r, buf[1], stride_px, &fs, mux, &cfg, dmg, 64, &n_dmg) ==
         0);

  vterm_input_write(pane->vt, "\x1b[1;20H", 7);
  vterm_screen_flush_damage(pane->vtscreen);
  assert(render_frame(r, buf[0], stride_px, &fs, mux, &cfg, dmg, 64, &n_dmg) ==
         0);
  assert(render_needs_anim_tick(r));
  int parity = 1;
  for (int iter = 0; iter < 64 && (render_needs_anim_tick(r) ||
                                   render_has_dirty(r));
       iter++) {
    sleep_16ms();
    assert(render_frame(r, buf[parity], stride_px, &fs, mux, &cfg, dmg, 64,
                        &n_dmg) == 0);
    parity ^= 1;
  }
  assert(!render_needs_anim_tick(r));
  assert(!render_has_dirty(r));
  assert(memcmp(buf[0], buf[1], buf_pixels * sizeof(uint32_t)) == 0);

  /* Regression R-01a: Line-overflow / bottom-row trail must not wipe screen. */
  cfg.cursor_bg = 0x00F7AFFFU;
  cfg.default_bg = 0x001E1B26U;
  cfg.cursor_shape = CURSOR_SHAPE_UNDERLINE;
  cfg.cursor_trail_ms = 150;
  cfg.cursor_trail_threshold = 2;
  cfg.padding_x = 8;
  cfg.padding_y = 8;
  assert(render_resize(r, fb_w, fb_h, &fs, &cfg) == 0);
  assert(mux_resize(mux, fb_w, fb_h, fs.cell_w, fs.cell_h) == 0);
  pane = mux_active_pane(mux);
  TermMetrics tm_r1 =
      app_compute_metrics(fb_w, fb_h, fs.cell_w, fs.cell_h, &cfg);

  vterm_input_write(pane->vt, "\x1b[2J\x1b[1;1HHEADER_KEEP_ALIVE_12345", 33);
  char seq[64];
  int slen = snprintf(seq, sizeof(seq), "\x1b[%d;%dH", pane->term_rows,
                      pane->term_cols);
  vterm_input_write(pane->vt, seq, (size_t)slen);
  vterm_screen_flush_damage(pane->vtscreen);
  assert(render_frame_for_buf(r, 0, buf[0], stride_px, &fs, mux, &cfg, dmg, 64,
                              &n_dmg) == 0);
  assert(render_frame_for_buf(r, 1, buf[1], stride_px, &fs, mux, &cfg, dmg, 64,
                              &n_dmg) == 0);

  /* Jump across bottom row & trigger line wrap */
  slen = snprintf(seq, sizeof(seq), "AB\x1b[%d;1H", pane->term_rows);
  vterm_input_write(pane->vt, seq, (size_t)slen);
  vterm_screen_flush_damage(pane->vtscreen);
  for (int iter = 0; iter < 64 && (render_needs_anim_tick(r) ||
                                   render_has_dirty(r));
       iter++) {
    sleep_16ms();
    assert(render_frame_for_buf(r, iter & 1, buf[iter & 1], stride_px, &fs, mux,
                                &cfg, dmg, 64, &n_dmg) == 0);
  }
  assert(!render_needs_anim_tick(r));
  assert(!render_has_dirty(r));
  assert(memcmp(buf[0], buf[1], buf_pixels * sizeof(uint32_t)) == 0);

  bool header_intact = false;
  for (int y = tm_r1.work_y; y < tm_r1.work_y + fs.cell_h; y++) {
    for (int x = tm_r1.work_x; x < tm_r1.work_x + fs.cell_w * 10; x++) {
      if (buf[0][(size_t)y * stride_px + (size_t)x] != cfg.default_bg) {
        header_intact = true;
        break;
      }
    }
    if (header_intact)
      break;
  }
  assert(header_intact);

  /* Regression R-02: Hidden cursor mid-trail (btop scenario) clears cleanly. */
  vterm_input_write(pane->vt, "\x1b[2J\x1b[1;1H", 10);
  vterm_screen_flush_damage(pane->vtscreen);
  assert(render_frame_for_buf(r, 0, buf[0], stride_px, &fs, mux, &cfg, dmg, 64,
                              &n_dmg) == 0);
  assert(render_frame_for_buf(r, 1, buf[1], stride_px, &fs, mux, &cfg, dmg, 64,
                              &n_dmg) == 0);

  vterm_input_write(pane->vt, "\x1b[1;20H", 7);
  vterm_screen_flush_damage(pane->vtscreen);
  assert(render_frame_for_buf(r, 0, buf[0], stride_px, &fs, mux, &cfg, dmg, 64,
                              &n_dmg) == 0);
  assert(render_needs_anim_tick(r));

  vterm_input_write(pane->vt, "\x1b[?25l", 6);
  vterm_screen_flush_damage(pane->vtscreen);
  assert(render_frame_for_buf(r, 1, buf[1], stride_px, &fs, mux, &cfg, dmg, 64,
                              &n_dmg) == 0);
  assert(render_frame_for_buf(r, 0, buf[0], stride_px, &fs, mux, &cfg, dmg, 64,
                              &n_dmg) == 0);
  assert(!render_needs_anim_tick(r));
  assert(!render_has_dirty(r));
  assert(memcmp(buf[0], buf[1], buf_pixels * sizeof(uint32_t)) == 0);
  for (int y = tm_r1.work_y; y < (int)fb_h; y++) {
    for (int x = 0; x < (int)fb_w; x++) {
      assert(buf[0][(size_t)y * stride_px + (size_t)x] != cfg.cursor_bg);
    }
  }
  vterm_input_write(pane->vt, "\x1b[?25h", 6);

  /* Regression R-01b: SW pointer in all 4 padding margins + tabbar keeps text/tabs. */
  vterm_input_write(pane->vt, "\x1b[1;1HHEADER_KEEP_ALIVE_12345", 29);
  vterm_screen_flush_damage(pane->vtscreen);
  assert(render_frame_for_buf(r, 0, buf[0], stride_px, &fs, mux, &cfg, dmg, 64,
                              &n_dmg) == 0);
  assert(render_frame_for_buf(r, 1, buf[1], stride_px, &fs, mux, &cfg, dmg, 64,
                              &n_dmg) == 0);
  const int ptr_pts[5][2] = {
      {(int)fb_w / 2, tm_r1.tabbar_h + 2},
      {(int)fb_w / 2, (int)fb_h - 2},
      {2, (int)fb_h / 2},
      {(int)fb_w - 2, (int)fb_h / 2},
      {(int)fb_w - 20, 2},
  };
  for (size_t p = 0; p < 5U; p++) {
    render_set_sw_pointer(r, true, ptr_pts[p][0], ptr_pts[p][1]);
    assert(render_frame_for_buf(r, 0, buf[0], stride_px, &fs, mux, &cfg, dmg,
                                64, &n_dmg) == 0);
    assert(render_frame_for_buf(r, 1, buf[1], stride_px, &fs, mux, &cfg, dmg,
                                64, &n_dmg) == 0);
  }
  render_set_sw_pointer(r, false, 0, 0);
  assert(render_frame_for_buf(r, 0, buf[0], stride_px, &fs, mux, &cfg, dmg, 64,
                              &n_dmg) == 0);
  assert(render_frame_for_buf(r, 1, buf[1], stride_px, &fs, mux, &cfg, dmg, 64,
                              &n_dmg) == 0);
  assert(!render_has_dirty(r));
  assert(memcmp(buf[0], buf[1], buf_pixels * sizeof(uint32_t)) == 0);

  bool text_kept = false;
  for (int y = tm_r1.work_y; y < tm_r1.work_y + fs.cell_h; y++) {
    for (int x = tm_r1.work_x; x < tm_r1.work_x + fs.cell_w * 10; x++) {
      if (buf[0][(size_t)y * stride_px + (size_t)x] != cfg.default_bg) {
        text_kept = true;
        break;
      }
    }
    if (text_kept)
      break;
  }
  assert(text_kept);

  bool tab_kept = false;
  for (int y = 0; y < tm_r1.tabbar_h - 3; y++) {
    for (int x = 0; x < fs.cell_w * 5; x++) {
      uint32_t px = buf[0][(size_t)y * stride_px + (size_t)x];
      if (px != cfg.tabbar_bg && px != cfg.tabbar_active_bg) {
        tab_kept = true;
        break;
      }
    }
    if (tab_kept)
      break;
  }
  assert(tab_kept);

  /* Regression R-03: Interleaved n_damage == 0 and repeated same-buf draws. */
  assert(render_frame_for_buf(r, 0, buf[0], stride_px, &fs, mux, &cfg, dmg, 64,
                              &n_dmg) == 0);
  assert(n_dmg == 0);
  render_set_sw_pointer(r, true, 200, 150);
  assert(render_frame_for_buf(r, 0, buf[0], stride_px, &fs, mux, &cfg, dmg, 64,
                              &n_dmg) == 0);
  render_set_sw_pointer(r, true, 220, 150);
  assert(render_frame_for_buf(r, 0, buf[0], stride_px, &fs, mux, &cfg, dmg, 64,
                              &n_dmg) == 0);
  assert(render_frame_for_buf(r, 1, buf[1], stride_px, &fs, mux, &cfg, dmg, 64,
                              &n_dmg) == 0);
  assert(!render_has_dirty(r));
  assert(memcmp(buf[0], buf[1], buf_pixels * sizeof(uint32_t)) == 0);
  render_set_sw_pointer(r, false, 0, 0);
  assert(render_frame_for_buf(r, 0, buf[0], stride_px, &fs, mux, &cfg, dmg, 64,
                              &n_dmg) == 0);
  assert(render_frame_for_buf(r, 1, buf[1], stride_px, &fs, mux, &cfg, dmg, 64,
                              &n_dmg) == 0);
  assert(memcmp(buf[0], buf[1], buf_pixels * sizeof(uint32_t)) == 0);

  /* Regression R-04 / R-05: Wide glyph at right edge of left split + scrollbar erase. */
  assert(mux_split_v(mux) == 0);
  assert(mux_focus_dir(mux, MUX_DIR_LEFT) == 0);
  Pane *lp = mux_active_pane(mux);
  assert(lp != NULL);
  slen = snprintf(seq, sizeof(seq), "\x1b[2J\x1b[1;%dH\xE4\xB8\xAD",
                  lp->term_cols);
  vterm_input_write(lp->vt, seq, (size_t)slen);
  vterm_screen_flush_damage(lp->vtscreen);
  for (int iter = 0; iter < 64 && (render_needs_anim_tick(r) ||
                                   render_has_dirty(r) || iter < 2);
       iter++) {
    if (iter > 0)
      sleep_16ms();
    assert(render_frame_for_buf(r, iter & 1, buf[iter & 1], stride_px, &fs, mux,
                                &cfg, dmg, 64, &n_dmg) == 0);
  }
  assert(!render_needs_anim_tick(r));
  assert(!render_has_dirty(r));
  assert(memcmp(buf[0], buf[1], buf_pixels * sizeof(uint32_t)) == 0);

  int right_start_x = tm_r1.work_x + lp->term_cols * fs.cell_w + 2;
  for (int y = tm_r1.work_y; y < tm_r1.work_y + fs.cell_h; y++) {
    for (int x = right_start_x; x < right_start_x + fs.cell_w; x++) {
      assert(buf[0][(size_t)y * stride_px + (size_t)x] == cfg.default_bg);
    }
  }

  assert(mux_close_active_pane(mux) == 0);
  pane = mux_active_pane(mux);
  vterm_input_write(pane->vt, "\x1b[2J\x1b[H", 7);
  for (int i = 0; i < 40; i++)
    vterm_input_write(pane->vt, "same line content\r\n", 19);
  vterm_screen_flush_damage(pane->vtscreen);
  assert(mux_scroll_up(mux, 5) == 0);
  assert(render_frame_for_buf(r, 0, buf[0], stride_px, &fs, mux, &cfg, dmg, 64,
                              &n_dmg) == 0);
  assert(render_frame_for_buf(r, 1, buf[1], stride_px, &fs, mux, &cfg, dmg, 64,
                              &n_dmg) == 0);
  assert(memcmp(buf[0], buf[1], buf_pixels * sizeof(uint32_t)) == 0);

  assert(mux_scroll_bottom(mux) == 0);
  assert(render_frame_for_buf(r, 0, buf[0], stride_px, &fs, mux, &cfg, dmg, 64,
                              &n_dmg) == 0);
  assert(render_frame_for_buf(r, 1, buf[1], stride_px, &fs, mux, &cfg, dmg, 64,
                              &n_dmg) == 0);
  assert(!render_has_dirty(r));
  assert(memcmp(buf[0], buf[1], buf_pixels * sizeof(uint32_t)) == 0);

  int sb_x_chk = tm_r1.work_x + pane->start_col_px + pane->term_cols * fs.cell_w - 2;
  for (int y = tm_r1.work_y; y < tm_r1.work_y + pane->term_rows * fs.cell_h;
       y++) {
    uint32_t px = buf[0][(size_t)y * stride_px + (size_t)sb_x_chk];
    assert(px != cfg.tabbar_active && px != cfg.border_color);
  }

  render_destroy(r);
  mux_destroy(mux);
  eloop_destroy(el);
  free(buf[0]);
  free(buf[1]);
  font_destroy(&fs);
  font_shutdown_global();

  printf("test_render: PASS\n");
  return 0;
}

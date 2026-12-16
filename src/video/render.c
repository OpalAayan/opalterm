#include "video/render.h"

#include <stdio.h>
#include <string.h>

static inline uint32_t rgb_pack(uint8_t r, uint8_t g, uint8_t b) {
  return ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
}

static inline uint32_t blend_channel(uint32_t fg, uint32_t bg, uint32_t a) {
  uint32_t t = fg * a + bg * (255U - a) + 0x80U;
  return (t + (t >> 8)) >> 8;
}

static void fill_rect(uint8_t *fb, uint32_t stride, uint32_t sw, uint32_t sh,
                      int x, int y, int w, int h, uint32_t color) {
  if (w <= 0 || h <= 0)
    return;

  for (int r = 0; r < h; r++) {
    int sy = y + r;
    if (sy < 0 || (uint32_t)sy >= sh)
      continue;
    uint32_t *row = (uint32_t *)(void *)(fb + (size_t)sy * stride);
    for (int c = 0; c < w; c++) {
      int sx = x + c;
      if (sx >= 0 && (uint32_t)sx < sw)
        row[sx] = color;
    }
  }
}

static void draw_glyph(const FT_Bitmap *bmp, uint8_t *fb, uint32_t stride,
                       uint32_t scr_w, uint32_t scr_h, int pen_x, int pen_y,
                       uint32_t fg_color, uint32_t bg_color) {
  if (!bmp || !bmp->buffer || bmp->width == 0 || bmp->rows == 0)
    return;

  if (bmp->pixel_mode != FT_PIXEL_MODE_GRAY &&
      bmp->pixel_mode != FT_PIXEL_MODE_MONO)
    return;

  uint32_t fg_r = (fg_color >> 16) & 0xFFU;
  uint32_t fg_g = (fg_color >> 8) & 0xFFU;
  uint32_t fg_b = fg_color & 0xFFU;
  uint32_t bg_r = (bg_color >> 16) & 0xFFU;
  uint32_t bg_g = (bg_color >> 8) & 0xFFU;
  uint32_t bg_b = bg_color & 0xFFU;

  int pitch = bmp->pitch;
  for (unsigned int row = 0; row < bmp->rows; row++) {
    int sy = pen_y + (int)row;
    if (sy < 0 || (uint32_t)sy >= scr_h)
      continue;

    const uint8_t *src_row =
        (pitch >= 0) ? bmp->buffer + (size_t)row * (size_t)pitch
                     : bmp->buffer +
                           (size_t)(bmp->rows - 1U - row) * (size_t)(-pitch);

    uint32_t *fb_row = (uint32_t *)(void *)(fb + (size_t)sy * stride);

    for (unsigned int col = 0; col < bmp->width; col++) {
      int sx = pen_x + (int)col;
      if (sx < 0 || (uint32_t)sx >= scr_w)
        continue;

      uint8_t a = 0;
      if (bmp->pixel_mode == FT_PIXEL_MODE_GRAY) {
        a = src_row[col];
      } else {
        uint8_t byte = src_row[col / 8U];
        a = (byte & (1U << (7U - (col % 8U)))) ? 255U : 0U;
      }

      if (a == 0)
        continue;
      if (a == 255) {
        fb_row[sx] = fg_color;
      } else {
        fb_row[sx] = rgb_pack((uint8_t)blend_channel(fg_r, bg_r, a),
                              (uint8_t)blend_channel(fg_g, bg_g, a),
                              (uint8_t)blend_channel(fg_b, bg_b, a));
      }
    }
  }
}

static uint32_t vterm_color_to_rgb(VTermScreen *vts, VTermColor *c,
                                   uint32_t fallback) {
  vterm_screen_convert_color_to_rgb(vts, c);
  if (VTERM_COLOR_IS_RGB(c))
    return rgb_pack(c->rgb.red, c->rgb.green, c->rgb.blue);
  return fallback;
}

static void render_cell_bg(const DrmState *drm, const FontState *font,
                           const AppConfig *cfg, VTermScreen *vts, int row,
                           int col, int is_cursor, int px_x, int px_y) {
  int cw = font->cell_w;
  int ch = font->cell_h;
  VTermScreenCell cell;
  VTermPos pos = {.row = row, .col = col};
  vterm_screen_get_cell(vts, pos, &cell);

  if (cell.width == 0)
    return;

  int px = px_x + col * cw;
  int py = px_y + row * ch;
  uint32_t bg = vterm_color_to_rgb(vts, &cell.bg, cfg->default_bg);
  uint32_t fg = vterm_color_to_rgb(vts, &cell.fg, cfg->default_fg);
  if (cell.attrs.reverse) {
    uint32_t tmp = bg;
    bg = fg;
    fg = tmp;
  }
  if (is_cursor)
    bg = cfg->cursor_bg;

  fill_rect(drm->back_buffer, drm->stride, drm->width, drm->height, px, py,
            cell.width * cw, ch, bg);
}

static void render_cell_fg(const DrmState *drm, FontState *font,
                           const AppConfig *cfg, VTermScreen *vts, int row,
                           int col, int is_cursor, int px_x, int px_y) {
  int cw = font->cell_w;
  int ch = font->cell_h;
  int asc = font->ascender;
  VTermScreenCell cell;
  VTermPos pos = {.row = row, .col = col};
  vterm_screen_get_cell(vts, pos, &cell);

  if (cell.width == 0 || cell.chars[0] == 0 || cell.chars[0] == ' ')
    return;

  int px = px_x + col * cw;
  int py = px_y + row * ch;
  uint32_t bg = vterm_color_to_rgb(vts, &cell.bg, cfg->default_bg);
  uint32_t fg = vterm_color_to_rgb(vts, &cell.fg, cfg->default_fg);
  if (cell.attrs.reverse) {
    uint32_t tmp = bg;
    bg = fg;
    fg = tmp;
  }
  if (is_cursor) {
    bg = cfg->cursor_bg;
    fg = cfg->cursor_fg;
  }

  if (FT_Load_Char(font->face, (FT_ULong)cell.chars[0], FT_LOAD_RENDER))
    return;
  FT_GlyphSlot g = font->face->glyph;

  int full_px_w = cell.width * cw;
  int advance_px = (int)(g->advance.x >> 6);
  int x_offset = (full_px_w - advance_px) / 2;
  if (x_offset < 0)
    x_offset = 0;

  draw_glyph(&g->bitmap, drm->back_buffer, drm->stride, drm->width, drm->height,
             px + x_offset + g->bitmap_left, py + asc - g->bitmap_top, fg, bg);
}

static void draw_ui_string(const DrmState *drm, FontState *font, int px, int py,
                           const char *str, uint32_t fg, uint32_t bg) {
  int pen_x = px;
  for (size_t i = 0; str[i] != '\0'; i++) {
    if (FT_Load_Char(font->face, (FT_ULong)(unsigned char)str[i],
                     FT_LOAD_RENDER))
      continue;
    FT_GlyphSlot g = font->face->glyph;
    draw_glyph(&g->bitmap, drm->back_buffer, drm->stride, drm->width,
               drm->height, pen_x + g->bitmap_left,
               py + font->ascender - g->bitmap_top, fg, bg);
    pen_x += (int)(g->advance.x >> 6);
  }
}

static void render_tab_bar(const DrmState *drm, FontState *font, const Mux *mux,
                           const AppConfig *cfg) {
  int cw = font->cell_w;
  int ch = font->cell_h;
  int bar_y = (int)drm->height - ch;

  fill_rect(drm->back_buffer, drm->stride, drm->width, drm->height, 0, bar_y,
            (int)drm->width, ch, cfg->tabbar_bg);

  size_t count = mux_tab_count(mux);
  size_t active = mux_active_tab_index(mux);
  int pen_x = cw / 2;

  for (size_t i = 0; i < count; i++) {
    char label[32];
    snprintf(label, sizeof(label), " %zu ", i + 1);

    uint32_t fg = (i == active) ? cfg->cursor_fg : cfg->tabbar_fg;
    uint32_t bg = (i == active) ? cfg->tabbar_active : cfg->tabbar_bg;

    int label_px_w = (int)strlen(label) * cw;
    fill_rect(drm->back_buffer, drm->stride, drm->width, drm->height, pen_x,
              bar_y, label_px_w, ch, bg);
    draw_ui_string(drm, font, pen_x, bar_y, label, fg, bg);
    pen_x += label_px_w + cw / 2;
  }
}

void render_screen(DrmState *drm, FontState *font, const Mux *mux,
                   const AppConfig *cfg) {
  if (!drm || !font || !mux || !cfg || !drm->back_buffer)
    return;

  const Tab *tab = mux_active_tab(mux);
  if (!tab)
    return;

  int ch = font->cell_h;
  int bar_y = (int)drm->height - ch;
  if (bar_y > 0) {
    fill_rect(drm->back_buffer, drm->stride, drm->width, drm->height, 0, 0,
              (int)drm->width, bar_y, cfg->default_bg);
  }

  for (int p = 0; p < tab->num_panes; p++) {
    const Pane *pane = tab->panes[p];
    if (!pane || !pane->vt)
      continue;

    int rows = pane->term_rows;
    int cols = pane->term_cols;
    int px_x = pane->start_col_px;
    int px_y = pane->start_row_px;
    VTermPos cursor_pos = {0, 0};
    VTermState *vtstate = vterm_obtain_state(pane->vt);
    vterm_state_get_cursorpos(vtstate, &cursor_pos);

    bool is_active_pane = (p == tab->active_pane);

    for (int r = 0; r < rows; r++) {
      for (int c = 0; c < cols; c++) {
        int is_cur =
            (is_active_pane && r == cursor_pos.row && c == cursor_pos.col);
        render_cell_bg(drm, font, cfg, pane->vtscreen, r, c, is_cur, px_x,
                       px_y);
      }
    }

    for (int r = 0; r < rows; r++) {
      for (int c = 0; c < cols; c++) {
        int is_cur =
            (is_active_pane && r == cursor_pos.row && c == cursor_pos.col);
        render_cell_fg(drm, font, cfg, pane->vtscreen, r, c, is_cur, px_x,
                       px_y);
      }
    }
  }

  if (tab->num_panes == 2 && tab->panes[1]) {
    if (tab->split_dir == SPLIT_VERTICAL) {
      int border_x = tab->panes[1]->start_col_px;
      if (border_x > 0)
        border_x -= 1;
      int border_h = tab->term_rows * ch;
      fill_rect(drm->back_buffer, drm->stride, drm->width, drm->height,
                border_x, 0, 1, border_h, cfg->tabbar_fg);
    } else if (tab->split_dir == SPLIT_HORIZONTAL) {
      int border_y = tab->panes[1]->start_row_px;
      if (border_y > 0)
        border_y -= 1;
      int border_w = tab->panes[0]->term_cols * font->cell_w;
      fill_rect(drm->back_buffer, drm->stride, drm->width, drm->height, 0,
                border_y, border_w, 1, cfg->tabbar_fg);
    }
  }

  render_tab_bar(drm, font, mux, cfg);
}

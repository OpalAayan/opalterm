#include "render.h"

#include "../core/lru.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <vterm.h>

#define RENDER_GLYPH_CACHE_CAP 4096U
#define RENDER_MAX_OVERLAYS 64U

#define DIRTY_BUF0 0x1U
#define DIRTY_BUF1 0x2U
#define DIRTY_BOTH 0x3U

static inline uint8_t buf_bit(int buf_idx) {
  return (buf_idx & 1) ? DIRTY_BUF1 : DIRTY_BUF0;
}

typedef struct {
  uint32_t cp;
  uint32_t fg;
  uint32_t bg;
  uint32_t cursor_color;
  uint8_t width_cells;
  uint8_t bold;
  uint8_t italic;
  uint8_t underline;
  uint8_t strike;
  uint8_t cursor_style; /* 0=none, 1=block, 2=underline, 3=beam, 4=hollow */
  uint8_t tab_active;
  uint8_t dirty_mask; /* bit 0 = buf 0, bit 1 = buf 1 */
} CachedCell;

typedef struct {
  RenderRect rc;
  int thumb_y1;
  int thumb_y2;
} ScrollbarOverlay;

typedef struct {
  RenderRect rc;
  uint64_t id;
  int img_x0;
  int img_y0;
  const SixelImage *img; /* scratch current-frame pointer only; NULL in prev */
} SixelOverlay;

struct Renderer {
  uint32_t fb_w;
  uint32_t fb_h;
  int cell_w;
  int cell_h;
  int tabbar_cols;
  TermMetrics metrics;

  LruCache *glyph_cache;
  CachedCell *tabbar;
  CachedCell *cells;
  uint8_t margins_dirty;
  uint8_t tabbar_chrome_dirty;
  uint8_t full_damage_mask;
  uint64_t last_layout_gen;
  int legacy_buf_idx;

  bool sw_ptr_visible;
  int sw_ptr_x;
  int sw_ptr_y;
  bool sw_ptr_drawn_valid[2];
  RenderRect sw_ptr_drawn_rect[2];
  uint8_t sw_ptr_dirty_mask;

  bool cursor_blink_on;
  bool cursor_pos_valid;
  uint64_t last_cursor_pane_id;
  uint64_t last_cursor_tab_id;
  bool last_cursor_altscreen;
  int last_cur_row;
  int last_cur_col;
  float cur_x1;
  float cur_y1;
  float cur_x2;
  float cur_y2;
  float trail_x1;
  float trail_y1;
  float trail_x2;
  float trail_y2;
  bool trail_active;
  uint64_t trail_last_us;
  bool trail_drawn_valid[2];
  RenderRect trail_drawn_rect[2];

  ScrollbarOverlay prev_sb[2][RENDER_MAX_OVERLAYS];
  size_t prev_sb_count[2];
  uint8_t sb_redraw_mask;

  SixelOverlay prev_sixels[2][RENDER_MAX_OVERLAYS];
  size_t prev_sixel_count[2];
  uint8_t sixel_redraw_mask;
};

static inline int floor_div(int a, int b) {
  int q = a / b;
  int rem = a % b;
  if (rem != 0 && ((rem < 0) != (b < 0)))
    q--;
  return q;
}

static inline bool rects_overlap(RenderRect a, RenderRect b) {
  return a.x1 < b.x2 && a.x2 > b.x1 && a.y1 < b.y2 && a.y2 > b.y1;
}

static bool any_damage_overlaps(const RenderRect *dmg, size_t start, size_t end,
                                RenderRect rc) {
  for (size_t i = start; i < end; i++) {
    if (rects_overlap(dmg[i], rc))
      return true;
  }
  return false;
}

static inline bool cell_equal(const CachedCell *a, const CachedCell *b) {
  return a->cp == b->cp && a->fg == b->fg && a->bg == b->bg &&
         a->cursor_color == b->cursor_color &&
         a->width_cells == b->width_cells && a->bold == b->bold &&
         a->italic == b->italic && a->underline == b->underline &&
         a->strike == b->strike && a->cursor_style == b->cursor_style &&
         a->tab_active == b->tab_active;
}

static uint64_t make_glyph_key(uint32_t cp, bool bold, bool italic,
                               uint8_t underline, bool strike,
                               uint8_t width_cells) {
  uint64_t k = (uint64_t)(cp & 0x1FFFFFU);
  if (bold)
    k |= (UINT64_C(1) << 21);
  if (italic)
    k |= (UINT64_C(1) << 22);
  k |= ((uint64_t)(underline & 0x3U) << 23);
  if (strike)
    k |= (UINT64_C(1) << 25);
  k |= ((uint64_t)(width_cells & 0x3U) << 26);
  return k;
}

static uint32_t resolve_vterm_color(VTermScreen *vts, VTermColor c,
                                    const AppConfig *cfg) {
  if (VTERM_COLOR_IS_DEFAULT_FG(&c))
    return cfg ? cfg->default_fg : 0x00D8DEE9U;
  if (VTERM_COLOR_IS_DEFAULT_BG(&c))
    return cfg ? cfg->default_bg : 0x002E3440U;
  if (!VTERM_COLOR_IS_RGB(&c) || VTERM_COLOR_IS_INDEXED(&c))
    vterm_screen_convert_color_to_rgb(vts, &c);
  return ((uint32_t)c.rgb.red << 16) | ((uint32_t)c.rgb.green << 8) |
         (uint32_t)c.rgb.blue;
}

static int alloc_grids(Renderer *r, uint32_t fb_w, uint32_t fb_h,
                       const FontState *fs, const AppConfig *cfg) {
  if (!fs || fs->cell_w <= 0 || fs->cell_h <= 0)
    return -EINVAL;

  TermMetrics tm =
      app_compute_metrics(fb_w, fb_h, fs->cell_w, fs->cell_h, cfg);
  int tcols = (int)fb_w / fs->cell_w;
  if (tcols < 1)
    tcols = 1;

  CachedCell *tab = calloc((size_t)tcols, sizeof(*tab));
  CachedCell *grid =
      calloc((size_t)tm.grid_cols * (size_t)tm.grid_rows, sizeof(*grid));
  if (!tab || !grid) {
    free(tab);
    free(grid);
    return -ENOMEM;
  }

  free(r->tabbar);
  free(r->cells);
  r->tabbar = tab;
  r->cells = grid;
  r->fb_w = fb_w;
  r->fb_h = fb_h;
  r->cell_w = fs->cell_w;
  r->cell_h = fs->cell_h;
  r->tabbar_cols = tcols;
  r->metrics = tm;
  r->legacy_buf_idx = 0;
  render_invalidate(r);
  return 0;
}

Renderer *render_create(uint32_t fb_w, uint32_t fb_h, const FontState *fs,
                        const AppConfig *cfg) {
  if (!fs || fs->cell_w <= 0 || fs->cell_h <= 0 || fb_w == 0 || fb_h == 0)
    return NULL;

  Renderer *r = calloc(1, sizeof(*r));
  if (!r)
    return NULL;

  r->cursor_blink_on = true;

  r->glyph_cache = lru_create(RENDER_GLYPH_CACHE_CAP, font_glyph_free);
  if (!r->glyph_cache) {
    free(r);
    return NULL;
  }

  if (alloc_grids(r, fb_w, fb_h, fs, cfg) < 0) {
    lru_destroy(r->glyph_cache);
    free(r);
    return NULL;
  }

  return r;
}

void render_destroy(Renderer *r) {
  if (!r)
    return;
  lru_destroy(r->glyph_cache);
  free(r->tabbar);
  free(r->cells);
  free(r);
}

void render_invalidate(Renderer *r) {
  if (!r)
    return;
  r->margins_dirty = DIRTY_BOTH;
  r->tabbar_chrome_dirty = DIRTY_BOTH;
  r->full_damage_mask = DIRTY_BOTH;
  r->last_layout_gen = 0;

  r->sw_ptr_drawn_valid[0] = false;
  r->sw_ptr_drawn_valid[1] = false;
  r->sw_ptr_dirty_mask = r->sw_ptr_visible ? DIRTY_BOTH : 0U;

  r->trail_active = false;
  r->cursor_pos_valid = false;
  r->last_cursor_pane_id = 0;
  r->last_cursor_tab_id = 0;
  r->last_cursor_altscreen = false;
  r->trail_drawn_valid[0] = false;
  r->trail_drawn_valid[1] = false;

  r->prev_sb_count[0] = 0;
  r->prev_sb_count[1] = 0;
  r->sb_redraw_mask = 0;
  r->prev_sixel_count[0] = 0;
  r->prev_sixel_count[1] = 0;
  r->sixel_redraw_mask = 0;

  if (r->tabbar) {
    for (int c = 0; c < r->tabbar_cols; c++)
      r->tabbar[c].dirty_mask = DIRTY_BOTH;
  }
  if (r->cells) {
    size_t total =
        (size_t)r->metrics.grid_cols * (size_t)r->metrics.grid_rows;
    for (size_t i = 0; i < total; i++)
      r->cells[i].dirty_mask = DIRTY_BOTH;
  }
}

void render_clear_cache(Renderer *r) {
  if (r && r->glyph_cache)
    lru_clear(r->glyph_cache);
}

bool render_has_dirty(const Renderer *r) {
  if (!r)
    return false;
  if (r->margins_dirty != 0 || r->tabbar_chrome_dirty != 0 ||
      r->full_damage_mask != 0 || r->sw_ptr_dirty_mask != 0 ||
      r->sixel_redraw_mask != 0 || r->sb_redraw_mask != 0 || r->trail_active)
    return true;
  if (!r->trail_active &&
      (r->trail_drawn_valid[0] || r->trail_drawn_valid[1]))
    return true;
  if (r->tabbar) {
    for (int c = 0; c < r->tabbar_cols; c++) {
      if (r->tabbar[c].dirty_mask != 0)
        return true;
    }
  }
  if (r->cells) {
    size_t total =
        (size_t)r->metrics.grid_cols * (size_t)r->metrics.grid_rows;
    for (size_t i = 0; i < total; i++) {
      if (r->cells[i].dirty_mask != 0)
        return true;
    }
  }
  return false;
}

int render_resize(Renderer *r, uint32_t fb_w, uint32_t fb_h,
                  const FontState *fs, const AppConfig *cfg) {
  if (!r || !fs || fb_w == 0 || fb_h == 0)
    return -EINVAL;
  lru_clear(r->glyph_cache);
  return alloc_grids(r, fb_w, fb_h, fs, cfg);
}

static void fill_solid_rect(uint32_t *fb, uint32_t stride_px, int fb_w,
                            int fb_h, int x1, int y1, int x2, int y2,
                            uint32_t color) {
  if (x1 < 0)
    x1 = 0;
  if (y1 < 0)
    y1 = 0;
  if (x2 > fb_w)
    x2 = fb_w;
  if (y2 > fb_h)
    y2 = fb_h;
  if (x1 >= x2 || y1 >= y2)
    return;

  for (int y = y1; y < y2; y++) {
    uint32_t *row = fb + (size_t)y * (size_t)stride_px;
    for (int x = x1; x < x2; x++)
      row[x] = color;
  }
}

static void draw_cursor_overlay(uint32_t *fb, uint32_t stride_px, int fb_w,
                                int fb_h, const AppConfig *cfg, int px_x,
                                int px_y, int draw_w, int draw_h,
                                const CachedCell *c) {
  if (draw_w <= 0 || draw_h <= 0)
    return;
  int thick = (cfg && cfg->cursor_thickness > 0) ? cfg->cursor_thickness : 2;
  if (thick > draw_w)
    thick = draw_w;
  if (thick > draw_h)
    thick = draw_h;

  if (c->cursor_style == CURSOR_SHAPE_UNDERLINE) {
    fill_solid_rect(fb, stride_px, fb_w, fb_h, px_x, px_y + draw_h - thick,
                    px_x + draw_w, px_y + draw_h, c->cursor_color);
  } else if (c->cursor_style == CURSOR_SHAPE_BEAM) {
    fill_solid_rect(fb, stride_px, fb_w, fb_h, px_x, px_y, px_x + thick,
                    px_y + draw_h, c->cursor_color);
  } else if (c->cursor_style == CURSOR_SHAPE_HOLLOW) {
    fill_solid_rect(fb, stride_px, fb_w, fb_h, px_x, px_y, px_x + draw_w,
                    px_y + thick, c->cursor_color);
    fill_solid_rect(fb, stride_px, fb_w, fb_h, px_x, px_y + draw_h - thick,
                    px_x + draw_w, px_y + draw_h, c->cursor_color);
    fill_solid_rect(fb, stride_px, fb_w, fb_h, px_x, px_y, px_x + thick,
                    px_y + draw_h, c->cursor_color);
    fill_solid_rect(fb, stride_px, fb_w, fb_h, px_x + draw_w - thick, px_y,
                    px_x + draw_w, px_y + draw_h, c->cursor_color);
  }
}

static void draw_cached_cell(Renderer *r, uint32_t *fb, uint32_t stride_px,
                             const FontState *fs, const AppConfig *cfg,
                             int px_x, int px_y, const CachedCell *c) {
  int max_w = (int)r->fb_w - px_x;
  int max_h = (int)r->fb_h - px_y;
  if (max_w <= 0 || max_h <= 0)
    return;

  if (c->width_cells == 0) {
    if (c->cursor_style != 0) {
      int dw = fs->cell_w < max_w ? fs->cell_w : max_w;
      int dh = fs->cell_h < max_h ? fs->cell_h : max_h;
      draw_cursor_overlay(fb, stride_px, (int)r->fb_w, (int)r->fb_h, cfg, px_x,
                          px_y, dw, dh, c);
    }
    return;
  }

  int width_mult = (c->width_cells > 1) ? 2 : 1;
  int cell_px_w = fs->cell_w * width_mult;
  int cell_px_h = fs->cell_h;
  int cell_draw_w = cell_px_w < max_w ? cell_px_w : max_w;
  int cell_draw_h = cell_px_h < max_h ? cell_px_h : max_h;

  bool is_blank =
      (c->cp == 0 || c->cp == ' ') && c->underline == 0 && !c->strike;
  if (is_blank) {
    fill_solid_rect(fb, stride_px, (int)r->fb_w, (int)r->fb_h, px_x, px_y,
                    px_x + cell_draw_w, px_y + cell_draw_h, c->bg);
    draw_cursor_overlay(fb, stride_px, (int)r->fb_w, (int)r->fb_h, cfg, px_x,
                        px_y, cell_draw_w, cell_draw_h, c);
    return;
  }

  uint64_t key = make_glyph_key(c->cp, c->bold != 0, c->italic != 0,
                                c->underline, c->strike != 0,
                                (uint8_t)width_mult);
  FontGlyph *g = lru_get(r->glyph_cache, key);
  bool cached = (g != NULL);
  if (!g) {
    g = font_render_glyph(fs, c->cp, c->bold != 0, c->italic != 0,
                          c->underline, c->strike != 0, width_mult);
    if (g) {
      if (lru_put(r->glyph_cache, key, g) == 0)
        cached = true;
    }
  }

  if (!g || !g->alpha) {
    fill_solid_rect(fb, stride_px, (int)r->fb_w, (int)r->fb_h, px_x, px_y,
                    px_x + cell_draw_w, px_y + cell_draw_h, c->bg);
    draw_cursor_overlay(fb, stride_px, (int)r->fb_w, (int)r->fb_h, cfg, px_x,
                        px_y, cell_draw_w, cell_draw_h, c);
    if (!cached)
      font_glyph_free(g);
    return;
  }

  int gw = g->width;
  int blit_w = (cell_draw_w > gw) ? gw : cell_draw_w;
  int blit_h = (cell_draw_h > g->height) ? g->height : cell_draw_h;

  for (int y = 0; y < blit_h; y++) {
    uint32_t *dst = fb + (size_t)(px_y + y) * (size_t)stride_px + (size_t)px_x;
    const uint8_t *src = g->alpha + (size_t)y * (size_t)gw;
    for (int x = 0; x < blit_w; x++)
      dst[x] = render_blend_xrgb(c->fg, c->bg, src[x]);
    for (int x = blit_w; x < cell_draw_w; x++)
      dst[x] = c->bg;
  }
  if (blit_h < cell_draw_h) {
    fill_solid_rect(fb, stride_px, (int)r->fb_w, (int)r->fb_h, px_x,
                    px_y + blit_h, px_x + cell_draw_w, px_y + cell_draw_h,
                    c->bg);
  }

  draw_cursor_overlay(fb, stride_px, (int)r->fb_w, (int)r->fb_h, cfg, px_x,
                      px_y, cell_draw_w, cell_draw_h, c);

  if (!cached)
    font_glyph_free(g);
}

static void emit_damage(const Renderer *r, RenderRect *out_damage,
                        size_t max_damage, size_t *n_damage, RenderRect rect) {
  if (!r || !out_damage || max_damage == 0 || !n_damage)
    return;
  if (rect.x1 < 0)
    rect.x1 = 0;
  if (rect.y1 < 0)
    rect.y1 = 0;
  if (rect.x2 > (int32_t)r->fb_w)
    rect.x2 = (int32_t)r->fb_w;
  if (rect.y2 > (int32_t)r->fb_h)
    rect.y2 = (int32_t)r->fb_h;
  if (rect.x1 >= rect.x2 || rect.y1 >= rect.y2)
    return;

  if (*n_damage < max_damage) {
    out_damage[(*n_damage)++] = rect;
    return;
  }

  RenderRect merged = out_damage[0];
  for (size_t i = 1; i < *n_damage; i++) {
    if (out_damage[i].x1 < merged.x1)
      merged.x1 = out_damage[i].x1;
    if (out_damage[i].y1 < merged.y1)
      merged.y1 = out_damage[i].y1;
    if (out_damage[i].x2 > merged.x2)
      merged.x2 = out_damage[i].x2;
    if (out_damage[i].y2 > merged.y2)
      merged.y2 = out_damage[i].y2;
  }
  if (rect.x1 < merged.x1)
    merged.x1 = rect.x1;
  if (rect.y1 < merged.y1)
    merged.y1 = rect.y1;
  if (rect.x2 > merged.x2)
    merged.x2 = rect.x2;
  if (rect.y2 > merged.y2)
    merged.y2 = rect.y2;

  out_damage[0] = merged;
  *n_damage = 1;
}

static void check_bell_cb(LayoutNode *leaf, void *ud) {
  bool *has_bell = ud;
  const Pane *p = leaf ? leaf->pane : NULL;
  if (p && p->bell_flash)
    *has_bell = true;
}

static void render_tabbar(Renderer *r, int buf_idx, uint32_t *fb,
                          uint32_t stride_px, const FontState *fs, Mux *mux,
                          const AppConfig *cfg, RenderRect *out_damage,
                          size_t max_damage, size_t *n_damage) {
  uint8_t bbit = buf_bit(buf_idx);
  int tbh = r->metrics.tabbar_h;
  bool has_border = (tbh > fs->cell_h + 1);
  int bar_bottom = has_border ? (tbh - 1) : tbh;

  if (r->tabbar_chrome_dirty & bbit) {
    int rem_x = r->tabbar_cols * fs->cell_w;
    if (rem_x < (int)r->fb_w) {
      fill_solid_rect(fb, stride_px, (int)r->fb_w, (int)r->fb_h, rem_x, 0,
                      (int)r->fb_w, bar_bottom, cfg->tabbar_bg);
      emit_damage(r, out_damage, max_damage, n_damage,
                  (RenderRect){(int32_t)rem_x, 0, (int32_t)r->fb_w,
                               (int32_t)bar_bottom});
    }
    if (has_border) {
      fill_solid_rect(fb, stride_px, (int)r->fb_w, (int)r->fb_h, 0,
                      bar_bottom, (int)r->fb_w, tbh, cfg->border_color);
      emit_damage(r, out_damage, max_damage, n_damage,
                  (RenderRect){0, (int32_t)bar_bottom, (int32_t)r->fb_w,
                               (int32_t)tbh});
    }
    r->tabbar_chrome_dirty &= (uint8_t)~bbit;
  }

  size_t n_tabs = mux_tab_count(mux);
  size_t active_idx = mux_active_tab_index(mux);
  const Pane *apane = mux_active_pane(mux);

  char badge[96];
  badge[0] = '\0';
  int badge_len = 0;
  if (apane && apane->copy.active) {
    if (apane->copy.search_input) {
      badge_len = snprintf(badge, sizeof(badge), " /%s_ ",
                           apane->copy.search_query);
    } else if (apane->copy.search_no_match) {
      badge_len = snprintf(badge, sizeof(badge), " [no match: %.20s] ",
                           apane->copy.search_query);
    } else if (apane->copy.search_len > 0) {
      badge_len = snprintf(badge, sizeof(badge), " /%.24s (%s) ",
                           apane->copy.search_query,
                           apane->copy.selecting ? "SEL" : "COPY");
    } else {
      badge_len = snprintf(badge, sizeof(badge),
                           apane->copy.selecting ? " COPY SEL " : " COPY ");
    }
  } else if (apane && apane->scroll_offset > 0) {
    badge_len = snprintf(badge, sizeof(badge), " SCROLL +%zu ",
                         apane->scroll_offset);
  }
  if (badge_len < 0)
    badge_len = 0;
  else if ((size_t)badge_len >= sizeof(badge))
    badge_len = (int)(sizeof(badge) - 1U);

  int badge_cols = 0;
  size_t bpos = 0;
  uint32_t bcp = 0;
  while (mux_utf8_next(badge, (size_t)badge_len, &bpos, &bcp))
    badge_cols++;
  if (badge_cols > r->tabbar_cols)
    badge_cols = 0;

  int tab_cols_limit = r->tabbar_cols - badge_cols;
  int col = 0;

  for (size_t t = 0; t < n_tabs && col < tab_cols_limit; t++) {
    bool is_act = (t == active_idx);
    const Tab *tab = mux_get_tab(mux, t);
    bool has_bell = false;
    if (tab && tab->root)
      layout_foreach_leaf(tab->root, check_bell_cb, &has_bell);

    char label[96];
    int len = mux_format_tab_label(tab, t, label, sizeof(label));
    if (len <= 0)
      continue;

    uint32_t fg = is_act ? 0x00ECEFF4U : cfg->tabbar_fg;
    uint32_t bg = is_act ? cfg->tabbar_active_bg : cfg->tabbar_bg;
    if (has_bell && !is_act)
      fg = cfg->tabbar_active;

    size_t lpos = 0;
    uint32_t cp = 0;
    while (col < tab_cols_limit &&
           mux_utf8_next(label, (size_t)len, &lpos, &cp)) {
      CachedCell next = {
          .cp = cp,
          .fg = fg,
          .bg = bg,
          .width_cells = 1,
          .bold = is_act ? 1U : 0U,
          .tab_active = is_act ? 1U : 0U,
          .dirty_mask = r->tabbar[col].dirty_mask,
      };
      if (!cell_equal(&r->tabbar[col], &next)) {
        next.dirty_mask = DIRTY_BOTH;
        r->tabbar[col] = next;
      }
      col++;
    }

    if (col < tab_cols_limit) {
      CachedCell sep = {
          .cp = ' ',
          .fg = cfg->tabbar_fg,
          .bg = cfg->tabbar_bg,
          .width_cells = 1,
          .dirty_mask = r->tabbar[col].dirty_mask,
      };
      if (!cell_equal(&r->tabbar[col], &sep)) {
        sep.dirty_mask = DIRTY_BOTH;
        r->tabbar[col] = sep;
      }
      col++;
    }
  }

  for (; col < tab_cols_limit; col++) {
    CachedCell next = {
        .cp = ' ',
        .fg = cfg->tabbar_fg,
        .bg = cfg->tabbar_bg,
        .width_cells = 1,
        .dirty_mask = r->tabbar[col].dirty_mask,
    };
    if (!cell_equal(&r->tabbar[col], &next)) {
      next.dirty_mask = DIRTY_BOTH;
      r->tabbar[col] = next;
    }
  }

  if (badge_cols > 0) {
    bpos = 0;
    while (col < r->tabbar_cols &&
           mux_utf8_next(badge, (size_t)badge_len, &bpos, &bcp)) {
      CachedCell next = {
          .cp = bcp,
          .fg = cfg->default_bg,
          .bg = cfg->tabbar_active,
          .width_cells = 1,
          .bold = 1U,
          .dirty_mask = r->tabbar[col].dirty_mask,
      };
      if (!cell_equal(&r->tabbar[col], &next)) {
        next.dirty_mask = DIRTY_BOTH;
        r->tabbar[col] = next;
      }
      col++;
    }
  }

  bool in_span = false;
  int32_t span_x1 = 0;
  int32_t span_x2 = 0;

  for (int c = 0; c < r->tabbar_cols; c++) {
    if (r->tabbar[c].dirty_mask & bbit) {
      int px_x = c * fs->cell_w;
      int cell_end = px_x + fs->cell_w;
      if (cell_end > (int)r->fb_w)
        cell_end = (int)r->fb_w;

      fill_solid_rect(fb, stride_px, (int)r->fb_w, (int)r->fb_h, px_x, 0,
                      cell_end, bar_bottom, r->tabbar[c].bg);
      draw_cached_cell(r, fb, stride_px, fs, cfg, px_x,
                       r->metrics.tab_text_y, &r->tabbar[c]);
      if (r->tabbar[c].tab_active && bar_bottom >= fs->cell_h + 2) {
        fill_solid_rect(fb, stride_px, (int)r->fb_w, (int)r->fb_h, px_x,
                        bar_bottom - 2, cell_end, bar_bottom,
                        cfg->tabbar_active);
      }
      r->tabbar[c].dirty_mask &= (uint8_t)~bbit;

      int32_t x1 = (int32_t)px_x;
      int32_t x2 = (int32_t)cell_end;
      if (!in_span) {
        in_span = true;
        span_x1 = x1;
        span_x2 = x2;
      } else {
        span_x2 = x2;
      }
    } else if (in_span) {
      emit_damage(r, out_damage, max_damage, n_damage,
                  (RenderRect){span_x1, 0, span_x2, (int32_t)bar_bottom});
      in_span = false;
    }
  }
  if (in_span) {
    emit_damage(r, out_damage, max_damage, n_damage,
                (RenderRect){span_x1, 0, span_x2, (int32_t)bar_bottom});
  }
}

typedef struct {
  Renderer *r;
  uint32_t *fb;
  uint32_t stride_px;
  const FontState *fs;
  const AppConfig *cfg;
  RenderRect *out_damage;
  size_t max_damage;
  size_t *n_damage;
} SplitDrawCtx;

static void draw_split_divider_cb(const LayoutNode *split, void *ud) {
  const SplitDrawCtx *ctx = ud;
  const Renderer *r = ctx->r;
  const FontState *fs = ctx->fs;
  const AppConfig *cfg = ctx->cfg;

  if (!split || !split->first || !split->second)
    return;

  if (split->kind == LAYOUT_SPLIT_V) {
    int div_x = r->metrics.work_x + split->second->rect.col * fs->cell_w;
    int y1 = r->metrics.work_y + split->rect.row * fs->cell_h;
    int y2 =
        r->metrics.work_y + (split->rect.row + split->rect.rows) * fs->cell_h;
    fill_solid_rect(ctx->fb, ctx->stride_px, (int)r->fb_w, (int)r->fb_h,
                    div_x - 1, y1, div_x + 1, y2, cfg->border_color);
    emit_damage(r, ctx->out_damage, ctx->max_damage, ctx->n_damage,
                (RenderRect){div_x - 1, y1, div_x + 1, y2});
  } else if (split->kind == LAYOUT_SPLIT_H) {
    int div_y = r->metrics.work_y + split->second->rect.row * fs->cell_h;
    int x1 = r->metrics.work_x + split->rect.col * fs->cell_w;
    int x2 =
        r->metrics.work_x + (split->rect.col + split->rect.cols) * fs->cell_w;
    fill_solid_rect(ctx->fb, ctx->stride_px, (int)r->fb_w, (int)r->fb_h, x1,
                    div_y - 1, x2, div_y + 1, cfg->border_color);
    emit_damage(r, ctx->out_damage, ctx->max_damage, ctx->n_damage,
                (RenderRect){x1, div_y - 1, x2, div_y + 1});
  }
}

typedef struct {
  const Renderer *r;
  const FontState *fs;
  ScrollbarOverlay *sbs;
  size_t *n_sbs;
  SixelOverlay *sixels;
  size_t *n_sixels;
} OverlayCollectCtx;

static void collect_pane_overlays_cb(LayoutNode *leaf, void *ud) {
  OverlayCollectCtx *ctx = ud;
  const Renderer *r = ctx->r;
  const FontState *fs = ctx->fs;
  const Pane *pane = leaf ? (const Pane *)leaf->pane : NULL;
  if (!pane)
    return;

  if (pane->scroll_offset > 0 && *ctx->n_sbs < RENDER_MAX_OVERLAYS) {
    size_t sb = scrollback_count(pane->scrollback);
    if (sb > 0) {
      int x2 =
          r->metrics.work_x + pane->start_col_px + pane->term_cols * fs->cell_w;
      int x1 = x2 - 4;
      int y1 = r->metrics.work_y + pane->start_row_px;
      int y2 = y1 + pane->term_rows * fs->cell_h;
      int track_h = y2 - y1;
      if (track_h > 0 && x1 >= 0 && x1 < x2 - 1) {
        size_t total = sb + (size_t)pane->term_rows;
        int thumb_h =
            (int)(((size_t)pane->term_rows * (size_t)track_h) / total);
        if (thumb_h < 12)
          thumb_h = 12;
        if (thumb_h > track_h)
          thumb_h = track_h;
        int avail = track_h - thumb_h;
        size_t off = pane->scroll_offset <= sb ? pane->scroll_offset : sb;
        int thumb_y1 = y1 + (int)(((size_t)avail * (sb - off)) / sb);
        int thumb_y2 = thumb_y1 + thumb_h;
        ctx->sbs[(*ctx->n_sbs)++] = (ScrollbarOverlay){
            .rc = {x1, y1, x2 - 1, y2},
            .thumb_y1 = thumb_y1,
            .thumb_y2 = thumb_y2,
        };
      }
    }
  }

  if (pane->num_sixels > 0U && *ctx->n_sixels < RENDER_MAX_OVERLAYS) {
    int pane_x1 = r->metrics.work_x + pane->start_col_px;
    int pane_y1 = r->metrics.work_y + pane->start_row_px;
    int pane_x2 = pane_x1 + pane->term_cols * fs->cell_w;
    int pane_y2 = pane_y1 + pane->term_rows * fs->cell_h;
    int clip_x1 = pane_x1 < 0 ? 0 : pane_x1;
    int clip_y1 = pane_y1 < 0 ? 0 : pane_y1;
    int clip_x2 = (pane_x2 > (int)r->fb_w) ? (int)r->fb_w : pane_x2;
    int clip_y2 = (pane_y2 > (int)r->fb_h) ? (int)r->fb_h : pane_y2;
    if (clip_x1 < clip_x2 && clip_y1 < clip_y2) {
      for (size_t i = 0;
           i < pane->num_sixels && *ctx->n_sixels < RENDER_MAX_OVERLAYS; i++) {
        const PaneSixel *ps = &pane->sixels[i];
        if (!ps->img || !ps->img->pixels || ps->altscreen != pane->altscreen)
          continue;

        int img_x0 = pane_x1 + ps->anchor_col * fs->cell_w;
        int logical_y = ps->anchor_line + (int)pane->scroll_offset;
        int img_y0 = pane_y1 + logical_y * fs->cell_h;
        int img_x1 = img_x0 + (int)ps->img->width;
        int img_y1 = img_y0 + (int)ps->img->height;

        int vx1 = img_x0 > clip_x1 ? img_x0 : clip_x1;
        int vy1 = img_y0 > clip_y1 ? img_y0 : clip_y1;
        int vx2 = img_x1 < clip_x2 ? img_x1 : clip_x2;
        int vy2 = img_y1 < clip_y2 ? img_y1 : clip_y2;
        if (vx1 >= vx2 || vy1 >= vy2)
          continue;

        ctx->sixels[(*ctx->n_sixels)++] = (SixelOverlay){
            .rc = {vx1, vy1, vx2, vy2},
            .id = ps->id,
            .img_x0 = img_x0,
            .img_y0 = img_y0,
            .img = ps->img,
        };
      }
    }
  }
}

static bool sb_overlays_equal(const ScrollbarOverlay *a, size_t na,
                              const ScrollbarOverlay *b, size_t nb) {
  if (na != nb)
    return false;
  for (size_t i = 0; i < na; i++) {
    if (a[i].rc.x1 != b[i].rc.x1 || a[i].rc.y1 != b[i].rc.y1 ||
        a[i].rc.x2 != b[i].rc.x2 || a[i].rc.y2 != b[i].rc.y2 ||
        a[i].thumb_y1 != b[i].thumb_y1 || a[i].thumb_y2 != b[i].thumb_y2)
      return false;
  }
  return true;
}

static bool sixel_overlays_equal(const SixelOverlay *a, size_t na,
                                 const SixelOverlay *b, size_t nb) {
  if (na != nb)
    return false;
  for (size_t i = 0; i < na; i++) {
    if (a[i].id != b[i].id || a[i].img_x0 != b[i].img_x0 ||
        a[i].img_y0 != b[i].img_y0 || a[i].rc.x1 != b[i].rc.x1 ||
        a[i].rc.y1 != b[i].rc.y1 || a[i].rc.x2 != b[i].rc.x2 ||
        a[i].rc.y2 != b[i].rc.y2)
      return false;
  }
  return true;
}

static void draw_single_scrollbar(const Renderer *r, uint32_t *fb,
                                  uint32_t stride_px, const AppConfig *cfg,
                                  const ScrollbarOverlay *sb,
                                  RenderRect *out_damage, size_t max_damage,
                                  size_t *n_damage) {
  fill_solid_rect(fb, stride_px, (int)r->fb_w, (int)r->fb_h, sb->rc.x1,
                  sb->rc.y1, sb->rc.x2, sb->rc.y2, cfg->border_color);
  fill_solid_rect(fb, stride_px, (int)r->fb_w, (int)r->fb_h, sb->rc.x1,
                  sb->thumb_y1, sb->rc.x2, sb->thumb_y2, cfg->tabbar_active);
  emit_damage(r, out_damage, max_damage, n_damage, sb->rc);
}

static void draw_single_sixel(const Renderer *r, uint32_t *fb,
                              uint32_t stride_px, const SixelOverlay *sx_ov,
                              RenderRect *out_damage, size_t max_damage,
                              size_t *n_damage) {
  const SixelImage *img = sx_ov->img;
  if (!img || !img->pixels)
    return;
  for (int py = sx_ov->rc.y1; py < sx_ov->rc.y2; py++) {
    uint32_t sy = (uint32_t)(py - sx_ov->img_y0);
    const uint32_t *src = img->pixels + (size_t)sy * (size_t)img->width;
    uint32_t *dst = fb + (size_t)py * (size_t)stride_px;
    for (int px = sx_ov->rc.x1; px < sx_ov->rc.x2; px++) {
      uint32_t sx = (uint32_t)(px - sx_ov->img_x0);
      uint32_t pixel = src[sx];
      if (pixel & 0xFF000000U)
        dst[px] = pixel & 0x00FFFFFFU;
    }
  }
  emit_damage(r, out_damage, max_damage, n_damage, sx_ov->rc);
}

static uint64_t monotonic_us_render(void) {
  struct timespec ts;
  if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
    return 0;
  return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)(ts.tv_nsec / 1000L);
}

static void blend_solid_rect(uint32_t *fb, uint32_t stride_px, int fb_w,
                             int fb_h, int x1, int y1, int x2, int y2,
                             uint32_t fg, uint8_t alpha) {
  if (x1 < 0)
    x1 = 0;
  if (y1 < 0)
    y1 = 0;
  if (x2 > fb_w)
    x2 = fb_w;
  if (y2 > fb_h)
    y2 = fb_h;
  if (x1 >= x2 || y1 >= y2)
    return;

  for (int y = y1; y < y2; y++) {
    uint32_t *row = fb + (size_t)y * (size_t)stride_px;
    for (int x = x1; x < x2; x++)
      row[x] = render_blend_xrgb(fg, row[x], alpha);
  }
}

static float fabs_f(float v) { return (v < 0.0f) ? -v : v; }

static void mark_rect_cells_dirty_mask(Renderer *r, const FontState *fs,
                                       RenderRect rc, uint8_t mask) {
  if (!r || !fs || mask == 0U)
    return;
  if (rc.x1 < 0)
    rc.x1 = 0;
  if (rc.y1 < 0)
    rc.y1 = 0;
  if (rc.x2 > (int32_t)r->fb_w)
    rc.x2 = (int32_t)r->fb_w;
  if (rc.y2 > (int32_t)r->fb_h)
    rc.y2 = (int32_t)r->fb_h;
  if (rc.x2 <= rc.x1 || rc.y2 <= rc.y1)
    return;

  if (rc.y1 < r->metrics.tabbar_h) {
    int c1 = floor_div(rc.x1, fs->cell_w);
    int c2 = floor_div(rc.x2 - 1, fs->cell_w);
    if (c1 < 0)
      c1 = 0;
    if (c2 >= r->tabbar_cols)
      c2 = r->tabbar_cols - 1;
    if (c1 <= c2) {
      for (int c = c1; c <= c2; c++)
        r->tabbar[c].dirty_mask |= mask;
    }
    if (rc.x2 > r->tabbar_cols * fs->cell_w || rc.y2 >= r->metrics.tabbar_h)
      r->tabbar_chrome_dirty |= mask;
  }

  int gcols = r->metrics.grid_cols;
  int grows = r->metrics.grid_rows;
  int wx1 = r->metrics.work_x;
  int wy1 = r->metrics.work_y;
  int wx2 = wx1 + gcols * fs->cell_w;
  int wy2 = wy1 + grows * fs->cell_h;

  int gx1 = floor_div(rc.x1 - wx1, fs->cell_w);
  int gx2 = floor_div(rc.x2 - 1 - wx1, fs->cell_w);
  int gy1 = floor_div(rc.y1 - wy1, fs->cell_h);
  int gy2 = floor_div(rc.y2 - 1 - wy1, fs->cell_h);
  if (gx1 < 0)
    gx1 = 0;
  if (gy1 < 0)
    gy1 = 0;
  if (gx2 >= gcols)
    gx2 = gcols - 1;
  if (gy2 >= grows)
    gy2 = grows - 1;

  if (gx1 <= gx2 && gy1 <= gy2) {
    for (int gy = gy1; gy <= gy2; gy++) {
      size_t row_base = (size_t)gy * (size_t)gcols;
      for (int gx = gx1; gx <= gx2; gx++)
        r->cells[row_base + (size_t)gx].dirty_mask |= mask;
      if (gx1 > 0 && r->cells[row_base + (size_t)gx1].width_cells == 0 &&
          r->cells[row_base + (size_t)(gx1 - 1)].width_cells == 2) {
        r->cells[row_base + (size_t)(gx1 - 1)].dirty_mask |= mask;
      }
    }
  }

  if (rc.y2 > r->metrics.tabbar_h &&
      (rc.x1 < wx1 || rc.x2 > wx2 || rc.y1 < wy1 || rc.y2 > wy2)) {
    r->margins_dirty |= mask;
  }
}

static void stop_cursor_trail(Renderer *r, const FontState *fs) {
  r->trail_active = false;
  for (int b = 0; b < 2; b++) {
    if (r->trail_drawn_valid[b]) {
      mark_rect_cells_dirty_mask(r, fs, r->trail_drawn_rect[b], buf_bit(b));
      r->trail_drawn_valid[b] = false;
    }
  }
}

static void draw_sw_ibeam(uint32_t *fb, uint32_t stride_px, int fb_w, int fb_h,
                          int cx, int cy, RenderRect *out_rect) {
  static const char *glyph[19] = {
      "ooooooooo",
      "oWWWWWWWo",
      "oooWWoooo",
      "  oWWo   ",
      "  oWWo   ",
      "  oWWo   ",
      "  oWWo   ",
      "  oWWo   ",
      "  oWWo   ",
      "  oWWo   ",
      "  oWWo   ",
      "  oWWo   ",
      "  oWWo   ",
      "  oWWo   ",
      "  oWWo   ",
      "  oWWo   ",
      "oooWWoooo",
      "oWWWWWWWo",
      "ooooooooo",
  };
  int x0 = cx - 4;
  int y0 = cy - 9;
  for (int ry = 0; ry < 19; ry++) {
    int py = y0 + ry;
    if (py < 0 || py >= fb_h)
      continue;
    uint32_t *row = fb + (size_t)py * stride_px;
    for (int rx = 0; rx < 9; rx++) {
      int px = x0 + rx;
      if (px < 0 || px >= fb_w)
        continue;
      char c = glyph[ry][rx];
      if (c == 'o')
        row[px] = 0x001E222AU;
      else if (c == 'W')
        row[px] = 0x00ECEFF4U;
    }
  }
  if (out_rect) {
    out_rect->x1 = x0 < 0 ? 0 : x0;
    out_rect->y1 = y0 < 0 ? 0 : y0;
    out_rect->x2 = (x0 + 9 > fb_w) ? fb_w : (x0 + 9);
    out_rect->y2 = (y0 + 19 > fb_h) ? fb_h : (y0 + 19);
  }
}

void render_set_sw_pointer(Renderer *r, bool visible, int x, int y) {
  if (!r)
    return;
  if (r->sw_ptr_visible == visible &&
      (!visible || (r->sw_ptr_x == x && r->sw_ptr_y == y))) {
    return;
  }
  r->sw_ptr_visible = visible;
  r->sw_ptr_x = x;
  r->sw_ptr_y = y;
  r->sw_ptr_dirty_mask = DIRTY_BOTH;
}

void render_set_cursor_blink_phase(Renderer *r, bool on) {
  if (r)
    r->cursor_blink_on = on;
}

bool render_needs_anim_tick(const Renderer *r) {
  return r && r->trail_active;
}

typedef struct {
  Renderer *r;
  const FontState *fs;
  const AppConfig *cfg;
  const Tab *tab;
  bool multi_pane;
} LeafUpdateCtx;

static void update_leaf_cells_cb(LayoutNode *leaf, void *ud) {
  LeafUpdateCtx *ctx = ud;
  Renderer *r = ctx->r;
  const FontState *fs = ctx->fs;
  const AppConfig *cfg = ctx->cfg;
  const Tab *tab = ctx->tab;

  Pane *pane = leaf ? leaf->pane : NULL;
  if (!pane || !pane->vt || !pane->vtscreen)
    return;

  VTermScreen *vts = pane->vtscreen;
  VTermState *vts_state = vterm_obtain_state(pane->vt);
  VTermPos cursor_pos = {.row = -1, .col = -1};
  if (vts_state)
    vterm_state_get_cursorpos(vts_state, &cursor_pos);

  bool is_active_pane = (pane == tab->active_pane);
  int base_gx = pane->start_col_px / fs->cell_w;
  int base_gy = pane->start_row_px / fs->cell_h;
  int gcols = r->metrics.grid_cols;
  int grows = r->metrics.grid_rows;

  for (int row = 0; row < pane->term_rows; row++) {
    int gy = base_gy + row;
    if (gy < 0 || gy >= grows)
      continue;

    int logical_line = row - (int)pane->scroll_offset;

    for (int col = 0; col < pane->term_cols; col++) {
      int gx = base_gx + col;
      if (gx < 0 || gx >= gcols)
        continue;

      size_t idx = (size_t)gy * (size_t)gcols + (size_t)gx;

      VTermScreenCell vcell;
      memset(&vcell, 0, sizeof(vcell));
      pane_get_logical_cell(pane, logical_line, col, &vcell);

      uint32_t fg = resolve_vterm_color(vts, vcell.fg, cfg);
      uint32_t bg = resolve_vterm_color(vts, vcell.bg, cfg);

      bool rev = (vcell.attrs.reverse != 0);
      if (pane->reverse_screen)
        rev = !rev;
      if (rev) {
        uint32_t tmp = fg;
        fg = bg;
        bg = tmp;
      }

      if (vcell.attrs.conceal)
        fg = bg;

      bool selected = pane_cell_selected(pane, logical_line, col);
      if (selected) {
        fg = cfg->selection_fg;
        bg = cfg->selection_bg;
      } else if (ctx->multi_pane && !is_active_pane) {
        fg = render_dim_xrgb(fg, bg);
      }

      uint8_t cstyle = 0;
      uint32_t ccolor = 0;
      if (is_active_pane && pane->copy.active) {
        if (logical_line == pane->copy.cursor_line &&
            col == pane->copy.cursor_col) {
          fg = cfg->cursor_fg;
          bg = cfg->cursor_bg;
          cstyle = CURSOR_SHAPE_BLOCK;
          ccolor = cfg->cursor_bg;
        }
      } else if (is_active_pane && pane->cursor_visible &&
                 pane->scroll_offset == 0 && row == cursor_pos.row &&
                 col == cursor_pos.col) {
        bool blink_active = cfg->cursor_blink && pane->cursor_blink;
        if (!blink_active || r->cursor_blink_on) {
          if (pane->cursor_shape == CURSOR_SHAPE_UNDERLINE ||
              pane->cursor_shape == CURSOR_SHAPE_BEAM ||
              pane->cursor_shape == CURSOR_SHAPE_HOLLOW) {
            cstyle = (uint8_t)pane->cursor_shape;
            ccolor = cfg->cursor_bg;
          } else {
            fg = cfg->cursor_fg;
            bg = cfg->cursor_bg;
            cstyle = CURSOR_SHAPE_BLOCK;
            ccolor = cfg->cursor_bg;
          }
        }
      }

      uint8_t w = (uint8_t)vcell.width;
      if (w > 2)
        w = 2;
      uint32_t cp = vcell.chars[0];
      if (w == 2 && (col + 1 >= pane->term_cols || gx + 1 >= gcols)) {
        w = 1;
        cp = ' ';
      }

      CachedCell next = {
          .cp = cp,
          .fg = fg,
          .bg = bg,
          .cursor_color = ccolor,
          .width_cells = w,
          .bold = vcell.attrs.bold ? 1U : 0U,
          .italic = vcell.attrs.italic ? 1U : 0U,
          .underline = (uint8_t)vcell.attrs.underline,
          .strike = vcell.attrs.strike ? 1U : 0U,
          .cursor_style = cstyle,
          .dirty_mask = r->cells[idx].dirty_mask,
      };

      if (!cell_equal(&r->cells[idx], &next)) {
        uint8_t old_w = r->cells[idx].width_cells;
        next.dirty_mask = DIRTY_BOTH;
        r->cells[idx] = next;

        if (old_w == 2 && col + 1 < pane->term_cols && gx + 1 < gcols)
          r->cells[idx + 1].dirty_mask |= DIRTY_BOTH;
      }

      if (next.width_cells == 0 && r->cells[idx].dirty_mask != 0 && col > 0 &&
          gx > 0 && r->cells[idx - 1].width_cells == 2) {
        r->cells[idx - 1].dirty_mask |= r->cells[idx].dirty_mask;
      }
    }
  }
}

int render_frame_for_buf(Renderer *r, int buf_idx, uint32_t *fb,
                         uint32_t stride_px, const FontState *fs, Mux *mux,
                         const AppConfig *cfg, RenderRect *out_damage,
                         size_t max_damage, size_t *out_n_damage) {
  if (!r || !fb || !fs || !mux || !cfg || stride_px == 0)
    return -EINVAL;

  buf_idx &= 1;
  uint8_t bbit = buf_bit(buf_idx);
  size_t n_damage = 0;
  if (out_n_damage)
    *out_n_damage = 0;

  if (fs->cell_w != r->cell_w || fs->cell_h != r->cell_h) {
    int rc = render_resize(r, r->fb_w, r->fb_h, fs, cfg);
    if (rc < 0)
      return rc;
  }

  uint64_t layout_gen = mux_layout_generation(mux);
  bool layout_changed = (layout_gen != r->last_layout_gen);
  const Tab *tab = mux_active_tab(mux);

  /* Erase previous frame's dynamic overlays on this buffer before diffing. */
  if (r->sw_ptr_dirty_mask & bbit) {
    if (r->sw_ptr_drawn_valid[buf_idx]) {
      mark_rect_cells_dirty_mask(r, fs, r->sw_ptr_drawn_rect[buf_idx], bbit);
      r->sw_ptr_drawn_valid[buf_idx] = false;
    }
    r->sw_ptr_dirty_mask &= (uint8_t)~bbit;
  }

  if (r->trail_drawn_valid[buf_idx]) {
    mark_rect_cells_dirty_mask(r, fs, r->trail_drawn_rect[buf_idx], bbit);
    r->trail_drawn_valid[buf_idx] = false;
  }

  /* Track active cursor box and advance Kitty-style cursor trail if enabled. */
  const Pane *ap = tab ? tab->active_pane : NULL;
  bool cbox_ok = false;
  int cbox_row = 0;
  int cbox_col = 0;
  int cbox_cells = 1;
  int cbox_x1 = 0, cbox_y1 = 0, cbox_x2 = 0, cbox_y2 = 0;
  if (ap && ap->vt && ap->term_rows > 0 && ap->term_cols > 0) {
    int logical_line = 0;
    if (ap->copy.active) {
      cbox_row = ap->copy.cursor_line + (int)ap->scroll_offset;
      cbox_col = ap->copy.cursor_col;
      logical_line = ap->copy.cursor_line;
      cbox_ok = (cbox_row >= 0 && cbox_row < ap->term_rows);
    } else if (ap->cursor_visible && ap->scroll_offset == 0) {
      VTermPos cp = {0, 0};
      vterm_state_get_cursorpos(vterm_obtain_state(ap->vt), &cp);
      cbox_row = cp.row;
      cbox_col = cp.col;
      logical_line = cp.row;
      cbox_ok = true;
    }
    if (cbox_ok) {
      if (cbox_row < 0)
        cbox_row = 0;
      else if (cbox_row >= ap->term_rows)
        cbox_row = ap->term_rows - 1;
      if (cbox_col < 0)
        cbox_col = 0;
      else if (cbox_col >= ap->term_cols)
        cbox_col = ap->term_cols - 1;

      VTermScreenCell cv;
      memset(&cv, 0, sizeof(cv));
      if (pane_get_logical_cell(ap, logical_line, cbox_col, &cv) == 0 &&
          cv.width == 2 && cbox_col + 1 < ap->term_cols) {
        cbox_cells = 2;
      }

      int cell_x1 = r->metrics.work_x + ap->start_col_px + cbox_col * fs->cell_w;
      int cell_y1 = r->metrics.work_y + ap->start_row_px + cbox_row * fs->cell_h;
      int cell_x2 = cell_x1 + cbox_cells * fs->cell_w;
      int cell_y2 = cell_y1 + fs->cell_h;

      int shape = ap->copy.active ? CURSOR_SHAPE_BLOCK : ap->cursor_shape;
      int thick = (cfg->cursor_thickness > 2) ? cfg->cursor_thickness : 2;
      if (shape == CURSOR_SHAPE_UNDERLINE) {
        if (thick > fs->cell_h)
          thick = fs->cell_h;
        cbox_x1 = cell_x1;
        cbox_y1 = cell_y2 - thick;
        cbox_x2 = cell_x2;
        cbox_y2 = cell_y2;
      } else if (shape == CURSOR_SHAPE_BEAM) {
        if (thick > fs->cell_w)
          thick = fs->cell_w;
        cbox_x1 = cell_x1;
        cbox_y1 = cell_y1;
        cbox_x2 = cell_x1 + thick;
        cbox_y2 = cell_y2;
      } else {
        cbox_x1 = cell_x1;
        cbox_y1 = cell_y1;
        cbox_x2 = cell_x2;
        cbox_y2 = cell_y2;
      }
    }
  }

  uint64_t cur_tab_id = tab ? tab->id : 0U;
  uint64_t cur_pane_id = ap ? ap->id : 0U;
  bool cur_alt = ap ? ap->altscreen : false;

  if (!cbox_ok || cfg->cursor_trail_ms == 0U) {
    stop_cursor_trail(r, fs);
    r->cursor_pos_valid = false;
    r->last_cursor_pane_id = 0;
    r->last_cursor_tab_id = 0;
    r->last_cursor_altscreen = false;
  } else if (!r->cursor_pos_valid || r->last_cursor_tab_id != cur_tab_id ||
             r->last_cursor_pane_id != cur_pane_id ||
             r->last_cursor_altscreen != cur_alt) {
    stop_cursor_trail(r, fs);
    r->cursor_pos_valid = true;
    r->last_cursor_tab_id = cur_tab_id;
    r->last_cursor_pane_id = cur_pane_id;
    r->last_cursor_altscreen = cur_alt;
    r->last_cur_row = cbox_row;
    r->last_cur_col = cbox_col;
    r->cur_x1 = (float)cbox_x1;
    r->cur_y1 = (float)cbox_y1;
    r->cur_x2 = (float)cbox_x2;
    r->cur_y2 = (float)cbox_y2;
  } else {
    uint64_t now_us = monotonic_us_render();
    int dr = cbox_row - r->last_cur_row;
    int dc = cbox_col - r->last_cur_col;
    int dist = (dr < 0 ? -dr : dr) + (dc < 0 ? -dc : dc);
    if (dist >= cfg->cursor_trail_threshold && !r->trail_active) {
      r->trail_x1 = r->cur_x1;
      r->trail_y1 = r->cur_y1;
      r->trail_x2 = r->cur_x2;
      r->trail_y2 = r->cur_y2;
      r->trail_active = true;
      r->trail_last_us = now_us;
    }

    r->last_cur_row = cbox_row;
    r->last_cur_col = cbox_col;
    r->cur_x1 = (float)cbox_x1;
    r->cur_y1 = (float)cbox_y1;
    r->cur_x2 = (float)cbox_x2;
    r->cur_y2 = (float)cbox_y2;

    if (r->trail_active) {
      float dt = (now_us > r->trail_last_us)
                     ? (float)(now_us - r->trail_last_us) / 1000.0f
                     : 0.0f;
      if (dt > 50.0f)
        dt = 50.0f;
      r->trail_last_us = now_us;

      if (dt > 0.0f) {
        float tms = (float)cfg->cursor_trail_ms;
        float k_fast = dt / (dt + 0.22f * tms);
        float k_slow = dt / (dt + 0.65f * tms);
        float kx1 = (r->cur_x1 < r->trail_x1) ? k_fast : k_slow;
        float kx2 = (r->cur_x2 > r->trail_x2) ? k_fast : k_slow;
        float ky1 = (r->cur_y1 < r->trail_y1) ? k_fast : k_slow;
        float ky2 = (r->cur_y2 > r->trail_y2) ? k_fast : k_slow;

        r->trail_x1 += (r->cur_x1 - r->trail_x1) * kx1;
        r->trail_x2 += (r->cur_x2 - r->trail_x2) * kx2;
        r->trail_y1 += (r->cur_y1 - r->trail_y1) * ky1;
        r->trail_y2 += (r->cur_y2 - r->trail_y2) * ky2;
      }

      if (fabs_f(r->cur_x1 - r->trail_x1) < 1.0f &&
          fabs_f(r->cur_x2 - r->trail_x2) < 1.0f &&
          fabs_f(r->cur_y1 - r->trail_y1) < 1.0f &&
          fabs_f(r->cur_y2 - r->trail_y2) < 1.0f) {
        r->trail_x1 = r->cur_x1;
        r->trail_y1 = r->cur_y1;
        r->trail_x2 = r->cur_x2;
        r->trail_y2 = r->cur_y2;
        stop_cursor_trail(r, fs);
      }
    }
  }

  /* Collect current-frame overlays and invalidate changed regions per buffer. */
  ScrollbarOverlay cur_sb[RENDER_MAX_OVERLAYS];
  size_t cur_sb_count = 0;
  SixelOverlay cur_sixels[RENDER_MAX_OVERLAYS];
  size_t cur_sixel_count = 0;
  if (tab && tab->root) {
    OverlayCollectCtx octx = {
        .r = r,
        .fs = fs,
        .sbs = cur_sb,
        .n_sbs = &cur_sb_count,
        .sixels = cur_sixels,
        .n_sixels = &cur_sixel_count,
    };
    layout_foreach_leaf(tab->root, collect_pane_overlays_cb, &octx);
  }

  for (int b = 0; b < 2; b++) {
    uint8_t bm = buf_bit(b);
    if (!sb_overlays_equal(cur_sb, cur_sb_count, r->prev_sb[b],
                           r->prev_sb_count[b])) {
      for (size_t i = 0; i < r->prev_sb_count[b]; i++)
        mark_rect_cells_dirty_mask(r, fs, r->prev_sb[b][i].rc, bm);
      r->prev_sb_count[b] = 0;
      if (cur_sb_count > 0U)
        r->sb_redraw_mask |= bm;
      else
        r->sb_redraw_mask &= (uint8_t)~bm;
    }
    if (!sixel_overlays_equal(cur_sixels, cur_sixel_count, r->prev_sixels[b],
                              r->prev_sixel_count[b])) {
      for (size_t i = 0; i < r->prev_sixel_count[b]; i++)
        mark_rect_cells_dirty_mask(r, fs, r->prev_sixels[b][i].rc, bm);
      r->prev_sixel_count[b] = 0;
      if (cur_sixel_count > 0U)
        r->sixel_redraw_mask |= bm;
      else
        r->sixel_redraw_mask &= (uint8_t)~bm;
    }
  }

  bool full_damage = ((r->full_damage_mask & bbit) != 0U);
  r->full_damage_mask &= (uint8_t)~bbit;

  int gcols = r->metrics.grid_cols;
  int grows = r->metrics.grid_rows;
  int wx1 = r->metrics.work_x;
  int wy1 = r->metrics.work_y;
  int wx2 = wx1 + gcols * fs->cell_w;
  int wy2 = wy1 + grows * fs->cell_h;
  if (wx2 > (int)r->fb_w)
    wx2 = (int)r->fb_w;
  if (wy2 > (int)r->fb_h)
    wy2 = (int)r->fb_h;

  if (layout_changed) {
    r->last_layout_gen = layout_gen;
    r->margins_dirty = DIRTY_BOTH;
    r->tabbar_chrome_dirty = DIRTY_BOTH;
    r->prev_sb_count[0] = 0;
    r->prev_sb_count[1] = 0;
    r->prev_sixel_count[0] = 0;
    r->prev_sixel_count[1] = 0;
    r->sb_redraw_mask = (cur_sb_count > 0U) ? DIRTY_BOTH : 0U;
    r->sixel_redraw_mask = (cur_sixel_count > 0U) ? DIRTY_BOTH : 0U;

    size_t total = (size_t)gcols * (size_t)grows;
    for (size_t i = 0; i < total; i++) {
      r->cells[i] = (CachedCell){
          .cp = ' ',
          .fg = cfg->default_fg,
          .bg = cfg->default_bg,
          .width_cells = 1,
          .dirty_mask = DIRTY_BOTH,
      };
    }
    for (int c = 0; c < r->tabbar_cols; c++)
      r->tabbar[c].dirty_mask = DIRTY_BOTH;
  }

  if (r->margins_dirty & bbit) {
    int tbh = r->metrics.tabbar_h;
    RenderRect strips[4] = {
        {0, tbh, (int32_t)r->fb_w, wy1},
        {0, wy2, (int32_t)r->fb_w, (int32_t)r->fb_h},
        {0, wy1, wx1, wy2},
        {wx2, wy1, (int32_t)r->fb_w, wy2},
    };
    for (size_t s = 0; s < 4U; s++) {
      if (strips[s].x1 < strips[s].x2 && strips[s].y1 < strips[s].y2) {
        fill_solid_rect(fb, stride_px, (int)r->fb_w, (int)r->fb_h,
                        strips[s].x1, strips[s].y1, strips[s].x2, strips[s].y2,
                        cfg->default_bg);
        emit_damage(r, out_damage, max_damage, &n_damage, strips[s]);
      }
    }
    r->margins_dirty &= (uint8_t)~bbit;
  }

  render_tabbar(r, buf_idx, fb, stride_px, fs, mux, cfg, out_damage, max_damage,
                &n_damage);

  if (tab && tab->root) {
    LeafUpdateCtx lctx = {
        .r = r,
        .fs = fs,
        .cfg = cfg,
        .tab = tab,
        .multi_pane = (tab_pane_count(tab) > 1),
    };
    layout_foreach_leaf(tab->root, update_leaf_cells_cb, &lctx);
  }

  size_t cell_dmg_start = n_damage;
  bool any_cell_drawn = false;

  for (int gy = 0; gy < grows; gy++) {
    int px_y = wy1 + gy * fs->cell_h;
    int32_t y1 = (int32_t)px_y;
    int32_t y2 = (int32_t)(px_y + fs->cell_h);
    if (y2 > (int32_t)r->fb_h)
      y2 = (int32_t)r->fb_h;

    bool in_span = false;
    int32_t span_x1 = 0;
    int32_t span_x2 = 0;

    for (int gx = 0; gx < gcols; gx++) {
      size_t idx = (size_t)gy * (size_t)gcols + (size_t)gx;
      CachedCell *c = &r->cells[idx];
      if ((c->dirty_mask & bbit) == 0U) {
        if (in_span) {
          emit_damage(r, out_damage, max_damage, &n_damage,
                      (RenderRect){span_x1, y1, span_x2, y2});
          in_span = false;
        }
        continue;
      }

      if (c->width_cells > 0 || c->cursor_style != 0) {
        int px_x = wx1 + gx * fs->cell_w;
        draw_cached_cell(r, fb, stride_px, fs, cfg, px_x, px_y, c);
        any_cell_drawn = true;

        int span_cells = (c->width_cells > 1) ? 2 : 1;
        int32_t x1 = (int32_t)px_x;
        int32_t x2 = (int32_t)(px_x + span_cells * fs->cell_w);
        if (x2 > (int32_t)r->fb_w)
          x2 = (int32_t)r->fb_w;

        if (!in_span) {
          in_span = true;
          span_x1 = x1;
          span_x2 = x2;
        } else if (x1 <= span_x2) {
          if (x2 > span_x2)
            span_x2 = x2;
        } else {
          emit_damage(r, out_damage, max_damage, &n_damage,
                      (RenderRect){span_x1, y1, span_x2, y2});
          span_x1 = x1;
          span_x2 = x2;
        }
      }
      c->dirty_mask &= (uint8_t)~bbit;
    }

    if (in_span) {
      emit_damage(r, out_damage, max_damage, &n_damage,
                  (RenderRect){span_x1, y1, span_x2, y2});
    }
  }
  size_t cell_dmg_end = n_damage;

  /* Draw Sixels, split dividers, and scrollbars only when needed. */
  for (size_t i = 0; i < cur_sixel_count; i++) {
    bool need_sx = ((r->sixel_redraw_mask & bbit) != 0U) || full_damage ||
                   layout_changed ||
                   any_damage_overlaps(out_damage, cell_dmg_start, cell_dmg_end,
                                       cur_sixels[i].rc);
    if (need_sx) {
      draw_single_sixel(r, fb, stride_px, &cur_sixels[i], out_damage,
                        max_damage, &n_damage);
    }
    r->prev_sixels[buf_idx][i] = cur_sixels[i];
    r->prev_sixels[buf_idx][i].img = NULL;
  }
  r->prev_sixel_count[buf_idx] = cur_sixel_count;
  r->sixel_redraw_mask &= (uint8_t)~bbit;

  if (tab && tab->root && (any_cell_drawn || layout_changed || full_damage)) {
    SplitDrawCtx dctx = {
        .r = r,
        .fb = fb,
        .stride_px = stride_px,
        .fs = fs,
        .cfg = cfg,
        .out_damage = out_damage,
        .max_damage = max_damage,
        .n_damage = &n_damage,
    };
    layout_foreach_split(tab->root, draw_split_divider_cb, &dctx);
  }

  for (size_t i = 0; i < cur_sb_count; i++) {
    bool need_sb = ((r->sb_redraw_mask & bbit) != 0U) || full_damage ||
                   layout_changed ||
                   any_damage_overlaps(out_damage, cell_dmg_start, cell_dmg_end,
                                       cur_sb[i].rc);
    if (need_sb) {
      draw_single_scrollbar(r, fb, stride_px, cfg, &cur_sb[i], out_damage,
                            max_damage, &n_damage);
    }
    r->prev_sb[buf_idx][i] = cur_sb[i];
  }
  r->prev_sb_count[buf_idx] = cur_sb_count;
  r->sb_redraw_mask &= (uint8_t)~bbit;

  /* Draw cursor trail strictly inside [wx1, wy1, wx2, wy2]. */
  if (r->trail_active) {
    int rx1 = (int)r->trail_x1;
    int ry1 = (int)r->trail_y1;
    int rx2 = (int)(r->trail_x2 + 0.5f);
    int ry2 = (int)(r->trail_y2 + 0.5f);
    if (rx1 < wx1)
      rx1 = wx1;
    if (ry1 < wy1)
      ry1 = wy1;
    if (rx2 > wx2)
      rx2 = wx2;
    if (ry2 > wy2)
      ry2 = wy2;
    if (rx1 < rx2 && ry1 < ry2) {
      blend_solid_rect(fb, stride_px, (int)r->fb_w, (int)r->fb_h, rx1, ry1, rx2,
                       ry2, cfg->cursor_bg, 110U);
      RenderRect trc = {rx1, ry1, rx2, ry2};
      r->trail_drawn_rect[buf_idx] = trc;
      r->trail_drawn_valid[buf_idx] = true;
      emit_damage(r, out_damage, max_damage, &n_damage, trc);
    }
  }

  /* Draw software pointer if newly revealed or overlapped by damage. */
  if (r->sw_ptr_visible) {
    RenderRect want_rc = {
        .x1 = r->sw_ptr_x - 4,
        .y1 = r->sw_ptr_y - 9,
        .x2 = r->sw_ptr_x + 5,
        .y2 = r->sw_ptr_y + 10,
    };
    if (!r->sw_ptr_drawn_valid[buf_idx] || full_damage ||
        any_damage_overlaps(out_damage, 0, n_damage, want_rc)) {
      RenderRect cur_rc = {0};
      draw_sw_ibeam(fb, stride_px, (int)r->fb_w, (int)r->fb_h, r->sw_ptr_x,
                    r->sw_ptr_y, &cur_rc);
      r->sw_ptr_drawn_rect[buf_idx] = cur_rc;
      r->sw_ptr_drawn_valid[buf_idx] = true;
      emit_damage(r, out_damage, max_damage, &n_damage, cur_rc);
    }
  }

  if (full_damage && out_damage && max_damage > 0) {
    out_damage[0] = (RenderRect){0, 0, (int32_t)r->fb_w, (int32_t)r->fb_h};
    n_damage = 1;
  }

  if (out_n_damage)
    *out_n_damage = n_damage;
  return 0;
}

int render_frame(Renderer *r, uint32_t *fb, uint32_t stride_px,
                 const FontState *fs, Mux *mux, const AppConfig *cfg,
                 RenderRect *out_damage, size_t max_damage,
                 size_t *out_n_damage) {
  if (!r)
    return -EINVAL;
  size_t n_dmg = 0;
  int rc = render_frame_for_buf(r, r->legacy_buf_idx, fb, stride_px, fs, mux,
                                cfg, out_damage, max_damage, &n_dmg);
  if (rc == 0 && n_dmg > 0U)
    r->legacy_buf_idx ^= 1;
  if (out_n_damage)
    *out_n_damage = n_dmg;
  return rc;
}

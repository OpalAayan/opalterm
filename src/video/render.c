#include "render.h"

#include "../core/lru.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <vterm.h>

#define RENDER_GLYPH_CACHE_CAP 4096U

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
  uint8_t cursor_style; /* 0=none, 1=block, 2=underline, 3=bar_left */
  uint8_t tab_active;
  uint8_t dirty; /* 2 = dirty on both double bufs; decremented on draw */
} CachedCell;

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
  uint8_t needs_full_bg; /* 2 = clear full FB & margins on both double bufs */
  uint8_t tabbar_bg_dirty;
  uint64_t last_layout_gen;

  bool sw_ptr_visible;
  int sw_ptr_x;
  int sw_ptr_y;
  bool sw_ptr_drawn_valid[2];
  RenderRect sw_ptr_drawn_rect[2];
  uint8_t sw_ptr_parity;
  uint8_t sw_ptr_dirty;

  bool cursor_blink_on;
  bool cursor_pos_valid;
  const Pane *last_cursor_pane;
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
  uint64_t trail_last_ms;
  uint8_t trail_dirty;
  bool trail_drawn_valid[2];
  RenderRect trail_drawn_rect[2];
};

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

static uint32_t resolve_vterm_color(VTermScreen *vts, VTermColor c) {
  if (!VTERM_COLOR_IS_RGB(&c))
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
  r->sw_ptr_drawn_valid[0] = false;
  r->sw_ptr_drawn_valid[1] = false;
  r->trail_drawn_valid[0] = false;
  r->trail_drawn_valid[1] = false;
  r->trail_active = false;
  r->trail_dirty = 0;
  r->cursor_pos_valid = false;
  r->last_cursor_pane = NULL;
  r->sw_ptr_parity = 0;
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
  r->needs_full_bg = 2;
  r->tabbar_bg_dirty = 2;
  r->last_layout_gen = 0;
  if (r->sw_ptr_visible)
    r->sw_ptr_dirty = 2;
  if (r->tabbar) {
    for (int c = 0; c < r->tabbar_cols; c++)
      r->tabbar[c].dirty = 2;
  }
  if (r->cells) {
    size_t total =
        (size_t)r->metrics.grid_cols * (size_t)r->metrics.grid_rows;
    for (size_t i = 0; i < total; i++)
      r->cells[i].dirty = 2;
  }
}

void render_clear_cache(Renderer *r) {
  if (r && r->glyph_cache)
    lru_clear(r->glyph_cache);
}

bool render_has_dirty(const Renderer *r) {
  if (!r)
    return false;
  if (r->needs_full_bg > 0 || r->tabbar_bg_dirty > 0 || r->sw_ptr_dirty > 0 ||
      r->trail_dirty > 0 || r->trail_active)
    return true;
  if (r->tabbar) {
    for (int c = 0; c < r->tabbar_cols; c++) {
      if (r->tabbar[c].dirty > 0)
        return true;
    }
  }
  if (r->cells) {
    size_t total =
        (size_t)r->metrics.grid_cols * (size_t)r->metrics.grid_rows;
    for (size_t i = 0; i < total; i++) {
      if (r->cells[i].dirty > 0)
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
  if (c->width_cells == 0)
    return;

  int width_mult = (c->width_cells > 1) ? 2 : 1;
  int cell_px_w = fs->cell_w * width_mult;
  int cell_px_h = fs->cell_h;

  int max_w = (int)r->fb_w - px_x;
  int max_h = (int)r->fb_h - px_y;
  if (max_w <= 0 || max_h <= 0)
    return;
  int draw_w = cell_px_w < max_w ? cell_px_w : max_w;
  int draw_h = cell_px_h < max_h ? cell_px_h : max_h;

  bool is_blank =
      (c->cp == 0 || c->cp == ' ') && c->underline == 0 && !c->strike;
  if (is_blank) {
    fill_solid_rect(fb, stride_px, (int)r->fb_w, (int)r->fb_h, px_x, px_y,
                    px_x + draw_w, px_y + draw_h, c->bg);
    draw_cursor_overlay(fb, stride_px, (int)r->fb_w, (int)r->fb_h, cfg, px_x,
                        px_y, draw_w, draw_h, c);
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
                    px_x + draw_w, px_y + draw_h, c->bg);
    draw_cursor_overlay(fb, stride_px, (int)r->fb_w, (int)r->fb_h, cfg, px_x,
                        px_y, draw_w, draw_h, c);
    if (!cached)
      font_glyph_free(g);
    return;
  }

  int gw = g->width;
  if (draw_w > gw)
    draw_w = gw;
  if (draw_h > g->height)
    draw_h = g->height;

  for (int y = 0; y < draw_h; y++) {
    uint32_t *dst = fb + (size_t)(px_y + y) * (size_t)stride_px + (size_t)px_x;
    const uint8_t *src = g->alpha + (size_t)y * (size_t)gw;
    for (int x = 0; x < draw_w; x++)
      dst[x] = render_blend_xrgb(c->fg, c->bg, src[x]);
  }

  draw_cursor_overlay(fb, stride_px, (int)r->fb_w, (int)r->fb_h, cfg, px_x,
                      px_y, draw_w, draw_h, c);

  if (!cached)
    font_glyph_free(g);
}

static void emit_damage(RenderRect *out_damage, size_t max_damage,
                        size_t *n_damage, RenderRect rect) {
  if (!out_damage || max_damage == 0 || !n_damage)
    return;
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

static void render_tabbar(Renderer *r, uint32_t *fb, uint32_t stride_px,
                          const FontState *fs, Mux *mux, const AppConfig *cfg,
                          RenderRect *out_damage, size_t max_damage,
                          size_t *n_damage) {
  int tbh = r->metrics.tabbar_h;
  bool has_border = (tbh > fs->cell_h + 1);
  int bar_bottom = has_border ? (tbh - 1) : tbh;

  if (r->tabbar_bg_dirty > 0) {
    fill_solid_rect(fb, stride_px, (int)r->fb_w, (int)r->fb_h, 0, 0,
                    (int)r->fb_w, bar_bottom, cfg->tabbar_bg);
    if (has_border) {
      fill_solid_rect(fb, stride_px, (int)r->fb_w, (int)r->fb_h, 0,
                      bar_bottom, (int)r->fb_w, tbh, cfg->border_color);
    }
    r->tabbar_bg_dirty--;
    emit_damage(out_damage, max_damage, n_damage,
                (RenderRect){0, 0, (int32_t)r->fb_w, (int32_t)tbh});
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
  if (badge_len < 0 || badge_len > r->tabbar_cols)
    badge_len = 0;

  int tab_cols_limit = r->tabbar_cols - badge_len;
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
      };
      if (!cell_equal(&r->tabbar[col], &next)) {
        next.dirty = 2;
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
      };
      if (!cell_equal(&r->tabbar[col], &sep)) {
        sep.dirty = 2;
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
    };
    if (!cell_equal(&r->tabbar[col], &next)) {
      next.dirty = 2;
      r->tabbar[col] = next;
    }
  }

  for (int k = 0; k < badge_len && col < r->tabbar_cols; k++, col++) {
    CachedCell next = {
        .cp = (uint32_t)(unsigned char)badge[k],
        .fg = cfg->default_bg,
        .bg = cfg->tabbar_active,
        .width_cells = 1,
        .bold = 1U,
    };
    if (!cell_equal(&r->tabbar[col], &next)) {
      next.dirty = 2;
      r->tabbar[col] = next;
    }
  }

  bool in_span = false;
  int32_t span_x1 = 0;
  int32_t span_x2 = 0;

  for (int c = 0; c < r->tabbar_cols; c++) {
    if (r->tabbar[c].dirty > 0) {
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
      r->tabbar[c].dirty--;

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
      emit_damage(out_damage, max_damage, n_damage,
                  (RenderRect){span_x1, 0, span_x2, (int32_t)tbh});
      in_span = false;
    }
  }
  if (in_span) {
    emit_damage(out_damage, max_damage, n_damage,
                (RenderRect){span_x1, 0, span_x2, (int32_t)tbh});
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
  } else if (split->kind == LAYOUT_SPLIT_H) {
    int div_y = r->metrics.work_y + split->second->rect.row * fs->cell_h;
    int x1 = r->metrics.work_x + split->rect.col * fs->cell_w;
    int x2 =
        r->metrics.work_x + (split->rect.col + split->rect.cols) * fs->cell_w;
    fill_solid_rect(ctx->fb, ctx->stride_px, (int)r->fb_w, (int)r->fb_h, x1,
                    div_y - 1, x2, div_y + 1, cfg->border_color);
  }
}

static void draw_pane_scrollbar_cb(LayoutNode *leaf, void *ud) {
  const SplitDrawCtx *ctx = ud;
  const Renderer *r = ctx->r;
  const FontState *fs = ctx->fs;
  const AppConfig *cfg = ctx->cfg;
  const Pane *pane = leaf ? leaf->pane : NULL;
  if (!pane || pane->scroll_offset == 0)
    return;

  size_t sb = scrollback_count(pane->scrollback);
  if (sb == 0)
    return;

  int x2 = r->metrics.work_x + pane->start_col_px + pane->term_cols * fs->cell_w;
  int x1 = x2 - 4;
  int y1 = r->metrics.work_y + pane->start_row_px;
  int y2 = y1 + pane->term_rows * fs->cell_h;
  int track_h = y2 - y1;
  if (track_h <= 0 || x1 < 0)
    return;

  fill_solid_rect(ctx->fb, ctx->stride_px, (int)r->fb_w, (int)r->fb_h, x1, y1,
                  x2 - 1, y2, cfg->border_color);

  size_t total = sb + (size_t)pane->term_rows;
  int thumb_h = (int)(((size_t)pane->term_rows * (size_t)track_h) / total);
  if (thumb_h < 12)
    thumb_h = 12;
  if (thumb_h > track_h)
    thumb_h = track_h;

  int avail = track_h - thumb_h;
  size_t off = pane->scroll_offset <= sb ? pane->scroll_offset : sb;
  int thumb_y1 = y1 + (int)(((size_t)avail * (sb - off)) / sb);
  int thumb_y2 = thumb_y1 + thumb_h;

  fill_solid_rect(ctx->fb, ctx->stride_px, (int)r->fb_w, (int)r->fb_h, x1,
                  thumb_y1, x2 - 1, thumb_y2, cfg->tabbar_active);
  emit_damage(ctx->out_damage, ctx->max_damage, ctx->n_damage,
              (RenderRect){x1, y1, x2 - 1, y2});
}

static void check_pane_sixels_cb(LayoutNode *leaf, void *ud) {
  bool *has = ud;
  const Pane *p = leaf ? (const Pane *)leaf->pane : NULL;
  if (p && p->num_sixels > 0U)
    *has = true;
}

static void draw_pane_sixels_cb(LayoutNode *leaf, void *ud) {
  const SplitDrawCtx *ctx = ud;
  const Renderer *r = ctx->r;
  const FontState *fs = ctx->fs;
  const Pane *pane = leaf ? (const Pane *)leaf->pane : NULL;
  if (!pane || pane->num_sixels == 0U)
    return;

  int pane_x1 = r->metrics.work_x + pane->start_col_px;
  int pane_y1 = r->metrics.work_y + pane->start_row_px;
  int pane_x2 = pane_x1 + pane->term_cols * fs->cell_w;
  int pane_y2 = pane_y1 + pane->term_rows * fs->cell_h;
  int clip_x1 = pane_x1 < 0 ? 0 : pane_x1;
  int clip_y1 = pane_y1 < 0 ? 0 : pane_y1;
  int clip_x2 = (pane_x2 > (int)r->fb_w) ? (int)r->fb_w : pane_x2;
  int clip_y2 = (pane_y2 > (int)r->fb_h) ? (int)r->fb_h : pane_y2;
  if (clip_x1 >= clip_x2 || clip_y1 >= clip_y2)
    return;

  for (size_t i = 0; i < pane->num_sixels; i++) {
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

    for (int py = vy1; py < vy2; py++) {
      uint32_t sy = (uint32_t)(py - img_y0);
      const uint32_t *src =
          ps->img->pixels + (size_t)sy * (size_t)ps->img->width;
      uint32_t *dst = ctx->fb + (size_t)py * (size_t)ctx->stride_px;
      for (int px = vx1; px < vx2; px++) {
        uint32_t sx = (uint32_t)(px - img_x0);
        uint32_t pixel = src[sx];
        if (pixel & 0xFF000000U)
          dst[px] = pixel & 0x00FFFFFFU;
      }
    }

    emit_damage(ctx->out_damage, ctx->max_damage, ctx->n_damage,
                (RenderRect){vx1, vy1, vx2, vy2});
  }
}

static uint64_t monotonic_ms_render(void) {
  struct timespec ts;
  if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
    return 0;
  return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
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

static void mark_rect_cells_dirty(Renderer *r, const FontState *fs,
                                  RenderRect rc) {
  if (rc.x2 <= rc.x1 || rc.y2 <= rc.y1)
    return;
  if (rc.y1 < r->metrics.tabbar_h) {
    r->tabbar_bg_dirty = 2;
    int c1 = rc.x1 / fs->cell_w;
    int c2 = (rc.x2 - 1) / fs->cell_w;
    if (c1 < 0)
      c1 = 0;
    if (c2 >= r->tabbar_cols)
      c2 = r->tabbar_cols - 1;
    for (int c = c1; c <= c2; c++)
      r->tabbar[c].dirty = 2;
  }
  int gcols = r->metrics.grid_cols;
  int grows = r->metrics.grid_rows;
  int gx1 = (rc.x1 - r->metrics.work_x) / fs->cell_w;
  int gx2 = (rc.x2 - 1 - r->metrics.work_x) / fs->cell_w;
  int gy1 = (rc.y1 - r->metrics.work_y) / fs->cell_h;
  int gy2 = (rc.y2 - 1 - r->metrics.work_y) / fs->cell_h;
  if (gx1 < 0)
    gx1 = 0;
  if (gy1 < 0)
    gy1 = 0;
  if (gx2 >= gcols)
    gx2 = gcols - 1;
  if (gy2 >= grows)
    gy2 = grows - 1;
  for (int gy = gy1; gy <= gy2; gy++) {
    for (int gx = gx1; gx <= gx2; gx++)
      r->cells[(size_t)gy * (size_t)gcols + (size_t)gx].dirty = 2;
  }
  if (rc.x1 < r->metrics.work_x ||
      rc.x2 > r->metrics.work_x + gcols * fs->cell_w ||
      (rc.y1 < r->metrics.work_y && rc.y2 > r->metrics.tabbar_h) ||
      rc.y2 > r->metrics.work_y + grows * fs->cell_h) {
    if (r->needs_full_bg < 2)
      r->needs_full_bg = 2;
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
  r->sw_ptr_dirty = 2;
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

      uint32_t fg = resolve_vterm_color(vts, vcell.fg);
      uint32_t bg = resolve_vterm_color(vts, vcell.bg);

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

      CachedCell next = {
          .cp = vcell.chars[0],
          .fg = fg,
          .bg = bg,
          .cursor_color = ccolor,
          .width_cells = w,
          .bold = vcell.attrs.bold ? 1U : 0U,
          .italic = vcell.attrs.italic ? 1U : 0U,
          .underline = (uint8_t)vcell.attrs.underline,
          .strike = vcell.attrs.strike ? 1U : 0U,
          .cursor_style = cstyle,
          .dirty = r->cells[idx].dirty,
      };

      if (!cell_equal(&r->cells[idx], &next)) {
        uint8_t old_w = r->cells[idx].width_cells;
        next.dirty = 2;
        r->cells[idx] = next;

        if (old_w == 2 && gx + 1 < gcols)
          r->cells[idx + 1].dirty = 2;
      }

      if (next.width_cells == 0 && r->cells[idx].dirty > 0 && gx > 0 &&
          r->cells[idx - 1].width_cells == 2 &&
          r->cells[idx - 1].dirty < r->cells[idx].dirty) {
        r->cells[idx - 1].dirty = r->cells[idx].dirty;
      }
    }
  }
}

int render_frame(Renderer *r, uint32_t *fb, uint32_t stride_px,
                 const FontState *fs, Mux *mux, const AppConfig *cfg,
                 RenderRect *out_damage, size_t max_damage,
                 size_t *out_n_damage) {
  if (!r || !fb || !fs || !mux || !cfg || stride_px == 0)
    return -EINVAL;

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
  bool overlay_cleared = (r->sw_ptr_dirty > 0 || r->trail_dirty > 0);
  if (r->sw_ptr_dirty > 0) {
    for (int i = 0; i < 2; i++) {
      if (r->sw_ptr_drawn_valid[i])
        mark_rect_cells_dirty(r, fs, r->sw_ptr_drawn_rect[i]);
    }
    if (r->sw_ptr_visible) {
      RenderRect cur_rc = {
          .x1 = r->sw_ptr_x - 4,
          .y1 = r->sw_ptr_y - 9,
          .x2 = r->sw_ptr_x + 5,
          .y2 = r->sw_ptr_y + 10,
      };
      mark_rect_cells_dirty(r, fs, cur_rc);
    }
    r->sw_ptr_dirty--;
  }

  if (r->trail_dirty > 0) {
    for (int i = 0; i < 2; i++) {
      if (r->trail_drawn_valid[i])
        mark_rect_cells_dirty(r, fs, r->trail_drawn_rect[i]);
    }
    r->trail_dirty--;
  }

  /* Track active cursor box and advance Kitty-style cursor trail if enabled. */
  const Pane *ap = tab ? tab->active_pane : NULL;
  bool cbox_ok = false;
  int cbox_row = 0;
  int cbox_col = 0;
  int cbox_x1 = 0, cbox_y1 = 0, cbox_x2 = 0, cbox_y2 = 0;
  if (ap && ap->vt && ap->term_rows > 0 && ap->term_cols > 0) {
    if (ap->copy.active) {
      cbox_row = ap->copy.cursor_line + (int)ap->scroll_offset;
      cbox_col = ap->copy.cursor_col;
      cbox_ok = true;
    } else if (ap->cursor_visible && ap->scroll_offset == 0) {
      VTermPos cp = {0, 0};
      vterm_state_get_cursorpos(vterm_obtain_state(ap->vt), &cp);
      cbox_row = cp.row;
      cbox_col = cp.col;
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
      cbox_x1 = r->metrics.work_x + ap->start_col_px + cbox_col * fs->cell_w;
      cbox_y1 = r->metrics.work_y + ap->start_row_px + cbox_row * fs->cell_h;
      cbox_x2 = cbox_x1 + fs->cell_w;
      cbox_y2 = cbox_y1 + fs->cell_h;
    }
  }

  if (cfg->cursor_trail_ms > 0U && cbox_ok) {
    uint64_t now_ms = monotonic_ms_render();
    if (r->cursor_pos_valid) {
      int dr = cbox_row - r->last_cur_row;
      int dc = cbox_col - r->last_cur_col;
      int dist = (dr < 0 ? -dr : dr) + (dc < 0 ? -dc : dc);
      if (r->last_cursor_pane != ap || dist >= cfg->cursor_trail_threshold) {
        if (!r->trail_active) {
          r->trail_x1 = r->cur_x1;
          r->trail_y1 = r->cur_y1;
          r->trail_x2 = r->cur_x2;
          r->trail_y2 = r->cur_y2;
        }
        r->trail_active = true;
        r->trail_last_ms = now_ms;
        r->trail_dirty = 2;
      }
    }
    r->cursor_pos_valid = true;
    r->last_cursor_pane = ap;
    r->last_cur_row = cbox_row;
    r->last_cur_col = cbox_col;
    r->cur_x1 = (float)cbox_x1;
    r->cur_y1 = (float)cbox_y1;
    r->cur_x2 = (float)cbox_x2;
    r->cur_y2 = (float)cbox_y2;

    if (r->trail_active) {
      float dt = (now_ms > r->trail_last_ms) ? (float)(now_ms - r->trail_last_ms)
                                             : 16.0f;
      if (dt > 64.0f)
        dt = 64.0f;
      r->trail_last_ms = now_ms;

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

      if (fabs_f(r->cur_x1 - r->trail_x1) < 1.0f &&
          fabs_f(r->cur_x2 - r->trail_x2) < 1.0f &&
          fabs_f(r->cur_y1 - r->trail_y1) < 1.0f &&
          fabs_f(r->cur_y2 - r->trail_y2) < 1.0f) {
        r->trail_x1 = r->cur_x1;
        r->trail_y1 = r->cur_y1;
        r->trail_x2 = r->cur_x2;
        r->trail_y2 = r->cur_y2;
        r->trail_active = false;
        r->trail_dirty = 2;
      } else {
        r->trail_dirty = 2;
      }
      RenderRect new_trc = {
          .x1 = (int32_t)r->trail_x1,
          .y1 = (int32_t)r->trail_y1,
          .x2 = (int32_t)(r->trail_x2 + 1.0f),
          .y2 = (int32_t)(r->trail_y2 + 1.0f),
      };
      mark_rect_cells_dirty(r, fs, new_trc);
    }
  } else if (cfg->cursor_trail_ms == 0U && r->trail_active) {
    r->trail_active = false;
    r->trail_dirty = 2;
  }

  bool full_bg_this_frame = false;
  if (r->needs_full_bg > 0) {
    fill_solid_rect(fb, stride_px, (int)r->fb_w, (int)r->fb_h, 0,
                    r->metrics.tabbar_h, (int)r->fb_w, (int)r->fb_h,
                    cfg->default_bg);
    r->needs_full_bg--;
    full_bg_this_frame = true;
  }

  if (layout_changed) {
    r->last_layout_gen = layout_gen;
    r->tabbar_bg_dirty = 2;
    size_t total =
        (size_t)r->metrics.grid_cols * (size_t)r->metrics.grid_rows;
    for (size_t i = 0; i < total; i++)
      r->cells[i].dirty = 2;
    for (int c = 0; c < r->tabbar_cols; c++)
      r->tabbar[c].dirty = 2;
  }

  render_tabbar(r, fb, stride_px, fs, mux, cfg, out_damage, max_damage,
                &n_damage);

  bool has_sixels = false;
  if (tab && tab->root) {
    LeafUpdateCtx lctx = {
        .r = r,
        .fs = fs,
        .cfg = cfg,
        .tab = tab,
        .multi_pane = (tab_pane_count(tab) > 1),
    };
    layout_foreach_leaf(tab->root, update_leaf_cells_cb, &lctx);
    layout_foreach_leaf(tab->root, check_pane_sixels_cb, &has_sixels);
  }

  int gcols = r->metrics.grid_cols;
  int grows = r->metrics.grid_rows;
  bool any_cell_drawn = false;

  for (int gy = 0; gy < grows; gy++) {
    int px_y = r->metrics.work_y + gy * fs->cell_h;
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
      if (c->dirty == 0) {
        if (in_span) {
          emit_damage(out_damage, max_damage, &n_damage,
                      (RenderRect){span_x1, y1, span_x2, y2});
          in_span = false;
        }
        continue;
      }

      if (c->width_cells > 0) {
        int px_x = r->metrics.work_x + gx * fs->cell_w;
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
          emit_damage(out_damage, max_damage, &n_damage,
                      (RenderRect){span_x1, y1, span_x2, y2});
          span_x1 = x1;
          span_x2 = x2;
        }
      }
      c->dirty--;
    }

    if (in_span) {
      emit_damage(out_damage, max_damage, &n_damage,
                  (RenderRect){span_x1, y1, span_x2, y2});
    }
  }

  if (tab && tab->root &&
      (any_cell_drawn || full_bg_this_frame || layout_changed ||
       (has_sixels && overlay_cleared))) {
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
    if (has_sixels)
      layout_foreach_leaf(tab->root, draw_pane_sixels_cb, &dctx);
    layout_foreach_split(tab->root, draw_split_divider_cb, &dctx);
    layout_foreach_leaf(tab->root, draw_pane_scrollbar_cb, &dctx);
  }

  if (r->trail_active) {
    int wx1 = r->metrics.work_x;
    int wy1 = r->metrics.work_y;
    int wx2 = wx1 + r->metrics.grid_cols * fs->cell_w;
    int wy2 = wy1 + r->metrics.grid_rows * fs->cell_h;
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
      r->trail_drawn_rect[r->sw_ptr_parity] = trc;
      r->trail_drawn_valid[r->sw_ptr_parity] = true;
      emit_damage(out_damage, max_damage, &n_damage, trc);
    } else {
      r->trail_drawn_valid[r->sw_ptr_parity] = false;
    }
  } else {
    r->trail_drawn_valid[r->sw_ptr_parity] = false;
  }

  if (r->sw_ptr_visible) {
    RenderRect cur_rc = {0};
    draw_sw_ibeam(fb, stride_px, (int)r->fb_w, (int)r->fb_h, r->sw_ptr_x,
                  r->sw_ptr_y, &cur_rc);
    r->sw_ptr_drawn_rect[r->sw_ptr_parity] = cur_rc;
    r->sw_ptr_drawn_valid[r->sw_ptr_parity] = true;
    emit_damage(out_damage, max_damage, &n_damage, cur_rc);
  } else {
    r->sw_ptr_drawn_valid[r->sw_ptr_parity] = false;
  }
  r->sw_ptr_parity ^= 1U;

  if (full_bg_this_frame && out_damage && max_damage > 0) {
    out_damage[0] = (RenderRect){0, 0, (int32_t)r->fb_w, (int32_t)r->fb_h};
    n_damage = 1;
  }

  if (out_n_damage)
    *out_n_damage = n_damage;
  return 0;
}

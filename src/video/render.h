#ifndef OPALTERM_VIDEO_RENDER_H
#define OPALTERM_VIDEO_RENDER_H

#include "../app.h"
#include "../mux/mux.h"
#include "drm.h"
#include "font.h"

#include <stddef.h>
#include <stdint.h>

typedef struct Renderer Renderer;

/* Allocate stateful renderer with bounded O(1) glyph cache and 2-frame
 * dirty-cell diff tracking for framebuffer dimensions (fb_w x fb_h).
 */
Renderer *render_create(uint32_t fb_w, uint32_t fb_h, const FontState *fs,
                        const AppConfig *cfg);

/* Destroy renderer, LRU glyph cache, and dirty grid buffers. */
void render_destroy(Renderer *r);

/* Clear glyph cache and reallocate grid buffers after font zoom or modeset. */
int render_resize(Renderer *r, uint32_t fb_w, uint32_t fb_h,
                  const FontState *fs, const AppConfig *cfg);

/* Force full redraw across both double buffers on subsequent frames. */
void render_invalidate(Renderer *r);

/* Return true if a second double-buffer pass still has dirty cells. */
bool render_has_dirty(const Renderer *r);

/* Clear only the cached glyph bitmaps. */
void render_clear_cache(Renderer *r);

/* Configure software fallback pointer overlay (used when DRM HW cursor is absent). */
void render_set_sw_pointer(Renderer *r, bool visible, int x, int y);

/* Set cursor blink visibility phase (true = visible, false = hidden). */
void render_set_cursor_blink_phase(Renderer *r, bool on);

/* Return true while an active animation (e.g. cursor trail) needs 60fps ticks. */
bool render_needs_anim_tick(const Renderer *r);

/* Diff terminal state + tab bar, draw changed cells into back buffer `fb`
 * (`stride_px` uint32_ts per row), and append coalesced horizontal damage
 * rectangles to `out_damage`. Sets *out_n_damage = 0 when nothing changed.
 */
int render_frame(Renderer *r, uint32_t *fb, uint32_t stride_px,
                 const FontState *fs, Mux *mux, const AppConfig *cfg,
                 RenderRect *out_damage, size_t max_damage,
                 size_t *out_n_damage);

/* Explicit double-buffer index (0 or 1) variant of render_frame(). */
int render_frame_for_buf(Renderer *r, int buf_idx, uint32_t *fb,
                         uint32_t stride_px, const FontState *fs, Mux *mux,
                         const AppConfig *cfg, RenderRect *out_damage,
                         size_t max_damage, size_t *out_n_damage);

/* Exact divisionless SWAR XRGB8888 alpha blend: fg * alpha + bg * (255-alpha). */
static inline uint32_t render_blend_xrgb(uint32_t fg, uint32_t bg,
                                         uint8_t alpha) {
  if (alpha == 0)
    return bg;
  if (alpha == 255)
    return fg;

  uint32_t a = alpha;
  uint32_t inv = 255U - a;
  uint32_t fg_rb = fg & 0x00FF00FFU;
  uint32_t bg_rb = bg & 0x00FF00FFU;
  uint32_t fg_g = (fg >> 8) & 0x000000FFU;
  uint32_t bg_g = (bg >> 8) & 0x000000FFU;

  uint32_t rb = (fg_rb * a + bg_rb * inv + 0x00800080U);
  rb = ((rb + ((rb >> 8) & 0x00FF00FFU)) >> 8) & 0x00FF00FFU;

  uint32_t g = (fg_g * a + bg_g * inv + 0x80U);
  g = ((g + (g >> 8)) >> 8) & 0x000000FFU;

  return rb | (g << 8);
}

/* Dim fg toward bg (~60% alpha) for inactive split panes. */
static inline uint32_t render_dim_xrgb(uint32_t fg, uint32_t bg) {
  return render_blend_xrgb(fg, bg, 155U);
}

#endif /* OPALTERM_VIDEO_RENDER_H */

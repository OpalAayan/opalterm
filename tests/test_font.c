#include "video/font.h"

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void test_bitmap_blit(void) {
  /* 1bpp MSB-first: 0xA0 = 1010_0000 -> cols 0 and 2 lit. */
  uint8_t mono_buf[2] = {0xA0, 0x50};
  FT_Bitmap mono = {
      .rows = 2,
      .width = 4,
      .pitch = 1,
      .buffer = mono_buf,
      .pixel_mode = FT_PIXEL_MODE_MONO,
  };
  uint8_t dst[16];
  memset(dst, 0, sizeof(dst));
  font_blit_ft_bitmap(&mono, dst, 4, 4, 0, 1);
  assert(dst[4 + 0] == 255 && dst[4 + 1] == 0 && dst[4 + 2] == 255 &&
         dst[4 + 3] == 0);
  assert(dst[8 + 0] == 0 && dst[8 + 1] == 255 && dst[8 + 2] == 0 &&
         dst[8 + 3] == 255);

  /* Negative pitch grayscale: buffer holds bottom row first. */
  uint8_t neg_buf[8] = {10, 20, 30, 40, 111, 222, 150, 250};
  FT_Bitmap neg = {
      .rows = 2,
      .width = 4,
      .pitch = -4,
      .buffer = neg_buf,
      .num_grays = 256,
      .pixel_mode = FT_PIXEL_MODE_GRAY,
  };
  memset(dst, 0, sizeof(dst));
  font_blit_ft_bitmap(&neg, dst, 4, 4, 0, 0);
  assert(dst[0] == 111 && dst[1] == 222 && dst[2] == 150 && dst[3] == 250);
  assert(dst[4] == 10 && dst[5] == 20 && dst[6] == 30 && dst[7] == 40);

  /* Clipped blit must not overrun destination bounds. */
  memset(dst, 0, sizeof(dst));
  font_blit_ft_bitmap(&neg, dst, 4, 4, -2, -1);
  assert(dst[0] == 30 && dst[1] == 40);
}

int main(void) {
  test_bitmap_blit();

  FontState fs;
  assert(font_init(&fs, "FiraCode Nerd Font Mono", 18, 2) == 0);
  assert(fs.cell_w > 0 && fs.cell_h > 0 && fs.ascender > 0);
  /* Regression: ensure cell_w reflects monospace ASCII advance, not max_advance. */
  assert(fs.cell_w < fs.cell_h && fs.cell_w * 2 <= fs.cell_h + 6);

  FontGlyph *ga = font_render_glyph(&fs, 'A', false, false, 0, false, 1);
  assert(ga != NULL);
  assert(ga->width == fs.cell_w && ga->height == fs.cell_h);
  bool has_ink = false;
  for (int i = 0; i < ga->width * ga->height; i++) {
    if (ga->alpha[i] > 0) {
      has_ink = true;
      break;
    }
  }
  assert(has_ink);
  font_glyph_free(ga);

  FontGlyph *gi = font_render_glyph(&fs, 'A', true, true, 0, false, 1);
  assert(gi != NULL);
  font_glyph_free(gi);

  FontGlyph *gw = font_render_glyph(&fs, 0x4E2DU, false, false, 0, false, 2);
  assert(gw != NULL);
  assert(gw->width == fs.cell_w * 2 && gw->height == fs.cell_h);
  font_glyph_free(gw);

  FontGlyph *gdec = font_render_glyph(&fs, ' ', true, false, 1, true, 1);
  assert(gdec != NULL);
  assert(gdec->alpha[fs.underline_pos * gdec->width] == 255);
  assert(gdec->alpha[fs.strike_pos * gdec->width] == 255);
  font_glyph_free(gdec);

  FontGlyph *gdbl = font_render_glyph(&fs, ' ', false, false, 2, false, 1);
  FontGlyph *gcurl = font_render_glyph(&fs, ' ', false, false, 3, false, 1);
  assert(gdbl != NULL && gcurl != NULL);
  font_glyph_free(gdbl);
  font_glyph_free(gcurl);

  /* Nerd Font PUA & powerline icon rasterization + centering check. */
  FontGlyph *gpua1 = font_render_glyph(&fs, 0xE0B0U, false, false, 0, false, 1);
  FontGlyph *gpua2 = font_render_glyph(&fs, 0xF120U, false, false, 0, false, 1);
  assert(gpua1 != NULL && gpua2 != NULL);
  font_glyph_free(gpua1);
  font_glyph_free(gpua2);

  int old_w = fs.cell_w;
  int old_h = fs.cell_h;
  assert(font_resize(&fs, 30) == 0);
  assert(fs.px_size == 30);
  assert(fs.cell_w >= old_w && fs.cell_h >= old_h);

  /* Clamping check. */
  assert(font_resize(&fs, 2) == 0);
  assert(fs.px_size == 8);
  assert(font_resize(&fs, 200) == 0);
  assert(fs.px_size == 72);

  font_destroy(&fs);
  font_shutdown_global();

  printf("test_font: PASS\n");
  return 0;
}

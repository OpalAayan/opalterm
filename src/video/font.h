#ifndef OPALTERM_VIDEO_FONT_H
#define OPALTERM_VIDEO_FONT_H

#include <ft2build.h>
#include FT_FREETYPE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define FONT_MAX_FALLBACKS 32

typedef struct {
  FT_Library lib;
  FT_Face face_reg;
  FT_Face face_bold;
  FT_Face face_italic;
  FT_Face face_bold_italic;
  FT_Face fallbacks[FONT_MAX_FALLBACKS];
  size_t num_fallbacks;

  char *family;
  int px_size;
  int line_spacing;
  int cell_w;
  int cell_h;
  int ascender;
  int underline_pos;
  int underline_thickness;
  int strike_pos;
} FontState;

typedef struct {
  int width;
  int height;
  uint8_t *alpha; /* Grayscale coverage [0..255], width * height bytes */
} FontGlyph;

/* Initialize Fontconfig + FreeType faces for family (NULL -> "monospace"). */
int font_init(FontState *fs, const char *family, int px_size,
              int line_spacing);

/* Resize all loaded faces and recompute terminal cell metrics. */
int font_resize(FontState *fs, int px_size);

/* Free all faces, family string, and FT_Library for this FontState. */
void font_destroy(FontState *fs);

/* Tear down process-wide Fontconfig allocations (call once at exit). */
void font_shutdown_global(void);

/* Rasterize a cell-aligned glyph (with bold/italic/underline/strike styles). */
FontGlyph *font_render_glyph(const FontState *fs, uint32_t codepoint,
                             bool bold, bool italic, uint8_t underline,
                             bool strike, int width_cells);

/* Free callback compatible with LruFreeFn. */
void font_glyph_free(void *glyph);

/* Blit an FT_Bitmap (GRAY, MONO, or BGRA; positive or negative pitch) into dst. */
void font_blit_ft_bitmap(const FT_Bitmap *bm, uint8_t *dst, int dst_w,
                         int dst_h, int dst_x, int dst_y);

#endif /* OPALTERM_VIDEO_FONT_H */

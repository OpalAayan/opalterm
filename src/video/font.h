#ifndef OPALTERM_VIDEO_FONT_H
#define OPALTERM_VIDEO_FONT_H

#include "app.h"

#include <ft2build.h>
#include FT_FREETYPE_H

typedef struct {
  FT_Library lib;
  FT_Face face;
  int px_size;
  int cell_w;
  int cell_h;
  int ascender;
} FontState;

int font_init(FontState *font, const AppConfig *cfg);
int font_resize(FontState *font, int new_px_size);
void font_destroy(FontState *font);

#endif /* OPALTERM_VIDEO_FONT_H */

#include "video/font.h"

#include "core/log.h"

#include <errno.h>
#include <string.h>
#include <unistd.h>

static const char *const g_font_fallbacks[] = {
    "/usr/share/fonts/TTF/JetBrainsMonoNerdFont-Regular.ttf",
    "/usr/share/fonts/truetype/jetbrains-mono/JetBrainsMono-Regular.ttf",
    "/usr/share/fonts/TTF/FiraCodeNerdFont-Regular.ttf",
    "/usr/share/fonts/truetype/firacode/FiraCode-Regular.ttf",
    "/usr/share/fonts/TTF/DejaVuSansMono.ttf",
    "/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf",
    "/usr/share/fonts/TTF/LiberationMono-Regular.ttf",
    "/usr/share/fonts/truetype/liberation/LiberationMono-Regular.ttf",
    NULL};

static int font_apply_size(FontState *font, int px_size) {
  if (FT_Set_Pixel_Sizes(font->face, 0, (FT_UInt)px_size))
    return -1;
  if (FT_Load_Char(font->face, 'M', FT_LOAD_DEFAULT))
    return -1;

  int cw = (int)(font->face->glyph->advance.x >> 6);
  int ch = (int)(font->face->size->metrics.height >> 6);
  int asc = (int)(font->face->size->metrics.ascender >> 6);
  if (cw <= 0 || ch <= 0)
    return -1;

  font->px_size = px_size;
  font->cell_w = cw;
  font->cell_h = ch;
  font->ascender = asc;
  return 0;
}

int font_init(FontState *font, const AppConfig *cfg) {
  if (!font || !cfg || cfg->font_size <= 0)
    return -EINVAL;

  memset(font, 0, sizeof(*font));

  if (FT_Init_FreeType(&font->lib)) {
    LOG_FATAL("FT_Init_FreeType failed.\n");
    return -1;
  }

  const char *found = NULL;
  for (size_t i = 0; g_font_fallbacks[i]; i++) {
    if (access(g_font_fallbacks[i], F_OK) == 0) {
      found = g_font_fallbacks[i];
      break;
    }
  }

  if (!found) {
    LOG_FATAL("No monospace font found. Install one of:\n"
              "  ttf-jetbrains-mono-nerd  (Arch)\n"
              "  fonts-jetbrains-mono     (Debian/Ubuntu)\n"
              "  ttf-fira-code            (Arch)\n"
              "  ttf-dejavu               / fonts-dejavu-core\n"
              "  ttf-liberation           / fonts-liberation\n");
    font_destroy(font);
    return -ENOENT;
  }

  if (FT_New_Face(font->lib, found, 0, &font->face)) {
    LOG_FATAL("FT_New_Face failed: %s\n", found);
    font_destroy(font);
    return -1;
  }

  if (font_apply_size(font, cfg->font_size) < 0) {
    LOG_FATAL("Invalid font metrics for size %dpx\n", cfg->font_size);
    font_destroy(font);
    return -1;
  }

  LOG_INFO("Font: %s @ %dpx cell %dx%d (asc=%d)\n", found, font->px_size,
           font->cell_w, font->cell_h, font->ascender);
  return 0;
}

int font_resize(FontState *font, int new_px_size) {
  if (!font || !font->face)
    return -EINVAL;

  if (new_px_size < 10)
    new_px_size = 10;
  if (new_px_size > 72)
    new_px_size = 72;
  if (new_px_size == font->px_size)
    return 0;

  int old_size = font->px_size;
  int old_w = font->cell_w;
  int old_h = font->cell_h;
  int old_asc = font->ascender;

  if (font_apply_size(font, new_px_size) < 0) {
    font_apply_size(font, old_size);
    font->px_size = old_size;
    font->cell_w = old_w;
    font->cell_h = old_h;
    font->ascender = old_asc;
    return -1;
  }

  LOG_INFO("Font resized to %dpx cell %dx%d\n", font->px_size, font->cell_w,
           font->cell_h);
  return 0;
}

void font_destroy(FontState *font) {
  if (!font)
    return;
  if (font->face) {
    FT_Done_Face(font->face);
    font->face = NULL;
  }
  if (font->lib) {
    FT_Done_FreeType(font->lib);
    font->lib = NULL;
  }
}

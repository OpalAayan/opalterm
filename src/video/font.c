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

  FT_Set_Pixel_Sizes(font->face, 0, (FT_UInt)cfg->font_size);
  if (FT_Load_Char(font->face, 'M', FT_LOAD_DEFAULT)) {
    LOG_FATAL("FT_Load_Char('M') failed.\n");
    font_destroy(font);
    return -1;
  }

  font->cell_w = (int)(font->face->glyph->advance.x >> 6);
  font->cell_h = (int)(font->face->size->metrics.height >> 6);
  font->ascender = (int)(font->face->size->metrics.ascender >> 6);

  if (font->cell_w <= 0 || font->cell_h <= 0) {
    LOG_FATAL("Invalid font metrics: %dx%d\n", font->cell_w, font->cell_h);
    font_destroy(font);
    return -1;
  }

  LOG_INFO("Font: %s @ %dpx cell %dx%d (asc=%d)\n", found, cfg->font_size,
           font->cell_w, font->cell_h, font->ascender);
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

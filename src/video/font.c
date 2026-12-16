#define _POSIX_C_SOURCE 200809L
#include "font.h"

#include "../core/log.h"

#include <fontconfig/fontconfig.h>
#include FT_OUTLINE_H
#include FT_SYNTHESIS_H

#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define FONT_MIN_PX 8
#define FONT_MAX_PX 72

static int clamp_px(int px_size) {
  if (px_size < FONT_MIN_PX)
    return FONT_MIN_PX;
  if (px_size > FONT_MAX_PX)
    return FONT_MAX_PX;
  return px_size;
}

static int set_face_pixel_size(FT_Face face, int px_size) {
  if (!face)
    return -EINVAL;

  if (FT_IS_SCALABLE(face)) {
    return FT_Set_Pixel_Sizes(face, 0, (FT_UInt)px_size) == 0 ? 0 : -EINVAL;
  }

  if (face->num_fixed_sizes > 0 && face->available_sizes) {
    int best_idx = 0;
    int best_diff = abs((int)face->available_sizes[0].height - px_size);
    for (int i = 1; i < face->num_fixed_sizes; i++) {
      int diff = abs((int)face->available_sizes[i].height - px_size);
      if (diff < best_diff) {
        best_diff = diff;
        best_idx = i;
      }
    }
    return FT_Select_Size(face, best_idx) == 0 ? 0 : -EINVAL;
  }

  return FT_Set_Pixel_Sizes(face, 0, (FT_UInt)px_size) == 0 ? 0 : -EINVAL;
}

static void compute_metrics(FontState *fs) {
  FT_Face face = fs->face_reg;
  if (!face || !face->size)
    return;

  const FT_Size_Metrics *m = &face->size->metrics;

  /* Measure true ASCII advance rather than m->max_advance (Nerd Fonts have
   * 2x-3x wider max_advance for icons/ligatures).
   */
  int cw = 0;
  static const uint32_t sample_chars[] = {'0', 'M', 'x', 'a'};
  for (size_t i = 0; i < 4U && cw <= 0; i++) {
    FT_UInt idx = FT_Get_Char_Index(face, sample_chars[i]);
    if (idx != 0 &&
        FT_Load_Glyph(face, idx, FT_LOAD_DEFAULT | FT_LOAD_TARGET_LIGHT) == 0) {
      cw = (int)((face->glyph->advance.x + 32) >> 6);
    }
  }
  if (cw <= 0)
    cw = (int)(m->max_advance >> 6);
  if (cw <= 0)
    cw = fs->px_size / 2;
  if (cw <= 0)
    cw = 8;

  int raw_asc = (int)((m->ascender + 32) >> 6);
  int raw_desc = (int)((-m->descender + 32) >> 6);
  int raw_h = (int)((m->height + 32) >> 6);
  if (raw_h < raw_asc + raw_desc)
    raw_h = raw_asc + raw_desc;
  if (raw_h <= 0)
    raw_h = fs->px_size + 4;
  if (raw_asc <= 0)
    raw_asc = (raw_h * 4) / 5;

  int ls = fs->line_spacing > 0 ? fs->line_spacing : 0;
  int ch = raw_h + ls;
  int leading = ch - (raw_asc + raw_desc);
  int asc = raw_asc + (leading > 0 ? leading / 2 : 0);
  if (asc > ch)
    asc = ch;

  int thick = fs->px_size / 14;
  if (thick < 1)
    thick = 1;

  int ul_pos = asc + thick;
  if (ul_pos + thick > ch)
    ul_pos = ch - thick;
  if (ul_pos < 0)
    ul_pos = 0;

  int st_pos = asc - (asc / 3);
  if (st_pos < 0)
    st_pos = 0;
  if (st_pos + thick > ch)
    st_pos = ch - thick;

  fs->cell_w = cw;
  fs->cell_h = ch;
  fs->ascender = asc;
  fs->underline_pos = ul_pos;
  fs->underline_thickness = thick;
  fs->strike_pos = st_pos;
}

typedef struct {
  char *path;
  int index;
} FontSpec;

static bool spec_seen(const FontSpec *seen, size_t n, const char *path,
                      int index) {
  for (size_t i = 0; i < n; i++) {
    if (seen[i].path && seen[i].index == index &&
        strcmp(seen[i].path, path) == 0)
      return true;
  }
  return false;
}

static FT_Face match_fc_variant(FT_Library lib, const char *fam, int px_size,
                                int weight, int slant, const char *reg_path,
                                int reg_index) {
  FcPattern *pat = FcNameParse((const FcChar8 *)fam);
  if (!pat)
    return NULL;

  FcPatternAddInteger(pat, FC_WEIGHT, weight);
  FcPatternAddInteger(pat, FC_SLANT, slant);
  FcPatternAddDouble(pat, FC_PIXEL_SIZE, (double)px_size);
  FcConfigSubstitute(NULL, pat, FcMatchPattern);
  FcDefaultSubstitute(pat);

  FT_Face out_face = NULL;
  FcResult res = FcResultMatch;
  FcPattern *match = FcFontMatch(NULL, pat, &res);
  if (match) {
    FcChar8 *file = NULL;
    int index = 0;
    if (FcPatternGetString(match, FC_FILE, 0, &file) == FcResultMatch && file) {
      FcPatternGetInteger(match, FC_INDEX, 0, &index);
      if (!(reg_path && reg_index == index &&
            strcmp(reg_path, (const char *)file) == 0)) {
        FT_Face face = NULL;
        if (FT_New_Face(lib, (const char *)file, (FT_Long)index, &face) == 0) {
          if (set_face_pixel_size(face, px_size) == 0)
            out_face = face;
          else
            FT_Done_Face(face);
        }
      }
    }
    FcPatternDestroy(match);
  }
  FcPatternDestroy(pat);
  return out_face;
}

static bool fc_family_installed(const char *candidate, int px_size,
                                char *out_file, size_t out_sz,
                                int *out_index) {
  FcPattern *pat = FcPatternBuild(NULL, FC_FAMILY, FcTypeString, candidate,
                                  FC_WEIGHT, FcTypeInteger, FC_WEIGHT_REGULAR,
                                  FC_SLANT, FcTypeInteger, FC_SLANT_ROMAN,
                                  FC_PIXEL_SIZE, FcTypeDouble, (double)px_size,
                                  NULL);
  if (!pat)
    return false;

  FcConfigSubstitute(NULL, pat, FcMatchPattern);
  FcDefaultSubstitute(pat);

  bool matched = false;
  FcResult res = FcResultMatch;
  FcPattern *m = FcFontMatch(NULL, pat, &res);
  if (m) {
    FcChar8 *mfam = NULL;
    FcChar8 *mfile = NULL;
    int midx = 0;
    if (FcPatternGetString(m, FC_FAMILY, 0, &mfam) == FcResultMatch && mfam &&
        FcPatternGetString(m, FC_FILE, 0, &mfile) == FcResultMatch && mfile) {
      if (strcasecmp((const char *)mfam, candidate) == 0 ||
          strncasecmp((const char *)mfam, candidate, strlen(candidate)) == 0) {
        FcPatternGetInteger(m, FC_INDEX, 0, &midx);
        if (out_file && out_sz > 0)
          snprintf(out_file, out_sz, "%s", (const char *)mfile);
        if (out_index)
          *out_index = midx;
        matched = true;
      }
    }
    FcPatternDestroy(m);
  }
  FcPatternDestroy(pat);
  return matched;
}

static void try_append_fallback_family(FontState *fs, const char *cand,
                                       FontSpec *seen, size_t *num_seen,
                                       size_t seen_cap) {
  if (fs->num_fallbacks >= FONT_MAX_FALLBACKS || *num_seen >= seen_cap)
    return;

  char file[512];
  int index = 0;
  if (!fc_family_installed(cand, fs->px_size, file, sizeof(file), &index))
    return;
  if (spec_seen(seen, *num_seen, file, index))
    return;

  FT_Face face = NULL;
  if (FT_New_Face(fs->lib, file, (FT_Long)index, &face) != 0)
    return;
  if (set_face_pixel_size(face, fs->px_size) != 0) {
    FT_Done_Face(face);
    return;
  }
  fs->fallbacks[fs->num_fallbacks++] = face;
  seen[*num_seen].path = strdup(file);
  seen[*num_seen].index = index;
  (*num_seen)++;
}

static int load_faces_fontconfig(FontState *fs) {
  if (!FcInit()) {
    LOG_WARN("FcInit() failed.\n");
    return -1;
  }

  const char *req_fam =
      (fs->family && fs->family[0]) ? fs->family : "FiraCode Nerd Font Mono";
  const char *eff_fam = req_fam;

  if (strcmp(req_fam, "monospace") == 0 ||
      strcasecmp(req_fam, "FiraCode Nerd Font Mono") == 0) {
    static const char *nerd_candidates[] = {
        "FiraCode Nerd Font Mono",
        "JetBrainsMono Nerd Font Mono",
        "JetBrainsMono Nerd Font",
        "FiraCode Nerd Font",
        NULL,
    };
    const char *picked = NULL;
    for (size_t i = 0; nerd_candidates[i]; i++) {
      if (fc_family_installed(nerd_candidates[i], fs->px_size, NULL, 0, NULL)) {
        picked = nerd_candidates[i];
        break;
      }
    }
    eff_fam = picked ? picked : "monospace";
  }

  FcPattern *pat = FcNameParse((const FcChar8 *)eff_fam);
  if (!pat)
    return -ENOMEM;

  FcPatternAddInteger(pat, FC_WEIGHT, FC_WEIGHT_REGULAR);
  FcPatternAddInteger(pat, FC_SLANT, FC_SLANT_ROMAN);
  FcPatternAddDouble(pat, FC_PIXEL_SIZE, (double)fs->px_size);
  FcConfigSubstitute(NULL, pat, FcMatchPattern);
  FcDefaultSubstitute(pat);

  FcResult fc_res = FcResultMatch;
  FcFontSet *set = FcFontSort(NULL, pat, FcTrue, NULL, &fc_res);

  FontSpec seen[FONT_MAX_FALLBACKS + 8];
  size_t num_seen = 0;
  memset(seen, 0, sizeof(seen));

  if (set) {
    for (int i = 0; i < set->nfont && num_seen < FONT_MAX_FALLBACKS + 4; i++) {
      FcPattern *prep = FcFontRenderPrepare(NULL, pat, set->fonts[i]);
      if (!prep)
        continue;

      FcChar8 *file = NULL;
      int index = 0;
      if (FcPatternGetString(prep, FC_FILE, 0, &file) == FcResultMatch &&
          file) {
        FcPatternGetInteger(prep, FC_INDEX, 0, &index);
        const char *cfile = (const char *)file;

        if (!spec_seen(seen, num_seen, cfile, index)) {
          FT_Face face = NULL;
          if (FT_New_Face(fs->lib, cfile, (FT_Long)index, &face) == 0) {
            if (set_face_pixel_size(face, fs->px_size) == 0) {
              if (!fs->face_reg) {
                fs->face_reg = face;
                seen[num_seen].path = strdup(cfile);
                seen[num_seen].index = index;
                num_seen++;

                /* Guarantee Nerd Font symbol fallbacks are searched early. */
                static const char *nerd_fb[] = {
                    "Symbols Nerd Font Mono",
                    "FiraCode Nerd Font Mono",
                    "JetBrainsMono Nerd Font",
                    NULL,
                };
                for (size_t nf = 0; nerd_fb[nf]; nf++) {
                  try_append_fallback_family(fs, nerd_fb[nf], seen, &num_seen,
                                             FONT_MAX_FALLBACKS + 4);
                }
              } else if (fs->num_fallbacks < FONT_MAX_FALLBACKS) {
                fs->fallbacks[fs->num_fallbacks++] = face;
                seen[num_seen].path = strdup(cfile);
                seen[num_seen].index = index;
                num_seen++;
              } else {
                FT_Done_Face(face);
              }
            } else {
              FT_Done_Face(face);
            }
          }
        }
      }
      FcPatternDestroy(prep);
      if (fs->face_reg && fs->num_fallbacks >= FONT_MAX_FALLBACKS)
        break;
    }
    FcFontSetDestroy(set);
  }
  FcPatternDestroy(pat);

  /* Resolve matching bold, italic, and bold-italic variants via Fontconfig. */
  if (fs->face_reg) {
    const char *reg_path = num_seen > 0 ? seen[0].path : NULL;
    int reg_idx = num_seen > 0 ? seen[0].index : 0;
    fs->face_bold =
        match_fc_variant(fs->lib, eff_fam, fs->px_size, FC_WEIGHT_BOLD,
                         FC_SLANT_ROMAN, reg_path, reg_idx);
    fs->face_italic =
        match_fc_variant(fs->lib, eff_fam, fs->px_size, FC_WEIGHT_REGULAR,
                         FC_SLANT_ITALIC, reg_path, reg_idx);
    fs->face_bold_italic =
        match_fc_variant(fs->lib, eff_fam, fs->px_size, FC_WEIGHT_BOLD,
                         FC_SLANT_ITALIC, reg_path, reg_idx);
  }

  for (size_t i = 0; i < num_seen; i++)
    free(seen[i].path);

  return fs->face_reg ? 0 : -ENOENT;
}

int font_init(FontState *fs, const char *family, int px_size,
              int line_spacing) {
  if (!fs)
    return -EINVAL;
  memset(fs, 0, sizeof(*fs));

  const char *fam = (family && family[0]) ? family : "FiraCode Nerd Font Mono";
  fs->family = strdup(fam);
  if (!fs->family)
    return -ENOMEM;

  fs->px_size = clamp_px(px_size);
  fs->line_spacing = line_spacing;

  if (FT_Init_FreeType(&fs->lib) != 0) {
    LOG_ERR("FT_Init_FreeType failed\n");
    free(fs->family);
    fs->family = NULL;
    return -1;
  }

  if (load_faces_fontconfig(fs) < 0) {
    static const char *hardcoded_fallbacks[] = {
        "/usr/share/fonts/TTF/JetBrainsMono-Regular.ttf",
        "/usr/share/fonts/TTF/DejaVuSansMono.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf",
        "/usr/share/fonts/liberation/LiberationMono-Regular.ttf",
        "/usr/share/fonts/noto/NotoSansMono-Regular.ttf",
        NULL,
    };
    for (int i = 0; hardcoded_fallbacks[i]; i++) {
      if (FT_New_Face(fs->lib, hardcoded_fallbacks[i], 0, &fs->face_reg) == 0) {
        if (set_face_pixel_size(fs->face_reg, fs->px_size) == 0)
          break;
        FT_Done_Face(fs->face_reg);
        fs->face_reg = NULL;
      }
    }
  }

  if (!fs->face_reg) {
    LOG_ERR("No usable font found for family '%s'\n", fs->family);
    font_destroy(fs);
    return -ENOENT;
  }

  compute_metrics(fs);
  LOG_INFO("Font '%s' @ %dpx -> cell=%dx%d ascender=%d fallbacks=%zu%s\n",
           fs->family, fs->px_size, fs->cell_w, fs->cell_h, fs->ascender,
           fs->num_fallbacks, fs->face_bold ? " (+bold)" : "");
  return 0;
}

int font_resize(FontState *fs, int px_size) {
  if (!fs || !fs->face_reg)
    return -EINVAL;

  int clamped = clamp_px(px_size);
  if (clamped == fs->px_size)
    return 0;

  if (set_face_pixel_size(fs->face_reg, clamped) < 0)
    return -EINVAL;

  if (fs->face_bold)
    set_face_pixel_size(fs->face_bold, clamped);
  if (fs->face_italic)
    set_face_pixel_size(fs->face_italic, clamped);
  if (fs->face_bold_italic)
    set_face_pixel_size(fs->face_bold_italic, clamped);
  for (size_t i = 0; i < fs->num_fallbacks; i++)
    set_face_pixel_size(fs->fallbacks[i], clamped);

  fs->px_size = clamped;
  compute_metrics(fs);
  LOG_INFO("Font resized to %dpx -> cell=%dx%d\n", fs->px_size, fs->cell_w,
           fs->cell_h);
  return 0;
}

void font_destroy(FontState *fs) {
  if (!fs)
    return;
  if (fs->face_reg) {
    FT_Done_Face(fs->face_reg);
    fs->face_reg = NULL;
  }
  if (fs->face_bold) {
    FT_Done_Face(fs->face_bold);
    fs->face_bold = NULL;
  }
  if (fs->face_italic) {
    FT_Done_Face(fs->face_italic);
    fs->face_italic = NULL;
  }
  if (fs->face_bold_italic) {
    FT_Done_Face(fs->face_bold_italic);
    fs->face_bold_italic = NULL;
  }
  for (size_t i = 0; i < fs->num_fallbacks; i++) {
    if (fs->fallbacks[i]) {
      FT_Done_Face(fs->fallbacks[i]);
      fs->fallbacks[i] = NULL;
    }
  }
  fs->num_fallbacks = 0;
  if (fs->lib) {
    FT_Done_FreeType(fs->lib);
    fs->lib = NULL;
  }
  free(fs->family);
  fs->family = NULL;
}

void font_shutdown_global(void) { FcFini(); }

void font_glyph_free(void *ptr) {
  FontGlyph *g = ptr;
  if (!g)
    return;
  free(g->alpha);
  free(g);
}

void font_blit_ft_bitmap(const FT_Bitmap *bm, uint8_t *dst, int dst_w,
                         int dst_h, int dst_x, int dst_y) {
  if (!bm || !bm->buffer || !dst || dst_w <= 0 || dst_h <= 0)
    return;
  if (bm->width == 0 || bm->rows == 0)
    return;

  int64_t abs_pitch64 =
      bm->pitch >= 0 ? (int64_t)bm->pitch : -(int64_t)bm->pitch;
  size_t abs_pitch = (size_t)abs_pitch64;
  unsigned int rows = bm->rows;
  unsigned int width = bm->width;

  for (unsigned int r = 0; r < rows; r++) {
    int dy = dst_y + (int)r;
    if (dy < 0 || dy >= dst_h)
      continue;

    const uint8_t *src_row =
        (bm->pitch >= 0) ? (bm->buffer + (size_t)r * abs_pitch)
                         : (bm->buffer + (size_t)(rows - 1U - r) * abs_pitch);
    uint8_t *dst_row = dst + (size_t)dy * (size_t)dst_w;

    for (unsigned int c = 0; c < width; c++) {
      int dx = dst_x + (int)c;
      if (dx < 0 || dx >= dst_w)
        continue;

      uint8_t cov = 0;
      if (bm->pixel_mode == FT_PIXEL_MODE_GRAY) {
        cov = src_row[c];
      } else if (bm->pixel_mode == FT_PIXEL_MODE_MONO) {
        uint8_t byte = src_row[c >> 3];
        cov = (byte & (0x80U >> (c & 7U))) ? 255U : 0U;
      } else if (bm->pixel_mode == FT_PIXEL_MODE_BGRA) {
        cov = src_row[(size_t)c * 4U + 3U];
      }

      if (cov > dst_row[dx])
        dst_row[dx] = cov;
    }
  }
}

static FT_Face select_face_for_codepoint(const FontState *fs, uint32_t cp,
                                         bool bold, bool italic,
                                         bool *synthetic_bold,
                                         bool *synthetic_italic) {
  *synthetic_bold = false;
  *synthetic_italic = false;

  if (bold && italic && fs->face_bold_italic &&
      FT_Get_Char_Index(fs->face_bold_italic, cp) != 0)
    return fs->face_bold_italic;

  if (italic && !bold && fs->face_italic &&
      FT_Get_Char_Index(fs->face_italic, cp) != 0)
    return fs->face_italic;

  if (bold && fs->face_bold && FT_Get_Char_Index(fs->face_bold, cp) != 0) {
    *synthetic_italic = italic;
    return fs->face_bold;
  }

  if (italic && fs->face_italic &&
      FT_Get_Char_Index(fs->face_italic, cp) != 0) {
    *synthetic_bold = bold;
    return fs->face_italic;
  }

  if (FT_Get_Char_Index(fs->face_reg, cp) != 0) {
    *synthetic_bold = bold;
    *synthetic_italic = italic;
    return fs->face_reg;
  }

  for (size_t i = 0; i < fs->num_fallbacks; i++) {
    if (FT_Get_Char_Index(fs->fallbacks[i], cp) != 0) {
      *synthetic_bold = bold;
      *synthetic_italic = italic;
      return fs->fallbacks[i];
    }
  }

  return NULL;
}

static void fill_hline(uint8_t *alpha, int w, int h, int y, int thickness) {
  for (int row = y; row < y + thickness; row++) {
    if (row < 0 || row >= h)
      continue;
    memset(alpha + (size_t)row * (size_t)w, 255, (size_t)w);
  }
}

static void draw_curly_underline(uint8_t *alpha, int w, int h, int base_y,
                                 int thickness) {
  for (int x = 0; x < w; x++) {
    int phase = x % 4;
    int offset = (phase == 1) ? -1 : (phase == 3 ? 1 : 0);
    for (int t = 0; t < thickness; t++) {
      int py = base_y + offset + t;
      if (py >= 0 && py < h)
        alpha[(size_t)py * (size_t)w + (size_t)x] = 255;
    }
  }
}

FontGlyph *font_render_glyph(const FontState *fs, uint32_t codepoint,
                             bool bold, bool italic, uint8_t underline,
                             bool strike, int width_cells) {
  if (!fs || !fs->face_reg || fs->cell_w <= 0 || fs->cell_h <= 0)
    return NULL;

  int cw_mult = (width_cells > 1) ? 2 : 1;
  int gw = fs->cell_w * cw_mult;
  int gh = fs->cell_h;
  size_t npix = (size_t)gw * (size_t)gh;

  FontGlyph *g = malloc(sizeof(*g));
  if (!g)
    return NULL;

  g->width = gw;
  g->height = gh;
  g->alpha = calloc(npix, 1);
  if (!g->alpha) {
    free(g);
    return NULL;
  }

  if (codepoint != 0 && codepoint != ' ') {
    bool synth_bold = false;
    bool synth_italic = false;
    FT_Face face = select_face_for_codepoint(fs, codepoint, bold, italic,
                                             &synth_bold, &synth_italic);
    if (face) {
      FT_UInt gidx = FT_Get_Char_Index(face, codepoint);
      if (gidx != 0 &&
          FT_Load_Glyph(face, gidx, FT_LOAD_DEFAULT | FT_LOAD_TARGET_LIGHT) ==
              0) {
        if (synth_italic && face->glyph->format == FT_GLYPH_FORMAT_OUTLINE) {
          FT_Matrix shear = {.xx = 0x10000L, .xy = 0x0366AL, .yx = 0, .yy = 0x10000L};
          FT_Outline_Transform(&face->glyph->outline, &shear);
        }
        if (synth_bold && face->glyph->format == FT_GLYPH_FORMAT_OUTLINE)
          FT_GlyphSlot_Embolden(face->glyph);
        if (FT_Render_Glyph(face->glyph, FT_RENDER_MODE_LIGHT) == 0) {
          FT_GlyphSlot slot = face->glyph;
          int dst_x = slot->bitmap_left;
          int dst_y = fs->ascender - slot->bitmap_top;

          bool is_icon =
              (codepoint >= 0xE000U && codepoint <= 0xF8FFU) ||
              (codepoint >= 0xF0000U && codepoint <= 0xFFFFDU) ||
              (codepoint >= 0x23FBU && codepoint <= 0x23FEU) ||
              codepoint == 0x2B58U;
          if (is_icon) {
            if (dst_x < 0 || dst_x + (int)slot->bitmap.width > gw)
              dst_x = (gw - (int)slot->bitmap.width) / 2;
            if (dst_y < 0 || dst_y + (int)slot->bitmap.rows > gh)
              dst_y = (gh - (int)slot->bitmap.rows) / 2;
          }

          font_blit_ft_bitmap(&slot->bitmap, g->alpha, gw, gh, dst_x, dst_y);
        }
      }
    }
  }

  if (underline == 1) {
    fill_hline(g->alpha, gw, gh, fs->underline_pos, fs->underline_thickness);
  } else if (underline == 2) {
    int y1 = fs->underline_pos - fs->underline_thickness;
    int y2 = fs->underline_pos + fs->underline_thickness;
    if (y1 < 0)
      y1 = 0;
    if (y2 + fs->underline_thickness > gh)
      y2 = gh - fs->underline_thickness;
    fill_hline(g->alpha, gw, gh, y1, fs->underline_thickness);
    fill_hline(g->alpha, gw, gh, y2, fs->underline_thickness);
  } else if (underline >= 3) {
    draw_curly_underline(g->alpha, gw, gh, fs->underline_pos,
                         fs->underline_thickness);
  }

  if (strike)
    fill_hline(g->alpha, gw, gh, fs->strike_pos, fs->underline_thickness);

  return g;
}

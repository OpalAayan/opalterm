#include "video/sixel.h"

#include <stdlib.h>
#include <string.h>

static uint32_t clamp_u32(uint32_t v, uint32_t max_v) {
  return (v > max_v) ? max_v : v;
}

static void init_default_palette(uint32_t pal[SIXEL_MAX_COLORS],
                                 uint32_t default_bg) {
  static const uint32_t vt340_16[16] = {
      0xFF000000U, 0xFF3333CCU, 0xFFCC2121U, 0xFF33CC33U,
      0xFFCC33CCU, 0xFF33CCCCU, 0xFFCCCC33U, 0xFFCCCCCCU,
      0xFF424242U, 0xFF545499U, 0xFF994242U, 0xFF549954U,
      0xFF995499U, 0xFF549999U, 0xFF999954U, 0xFFFFFFFFU,
  };
  for (uint32_t i = 0; i < 16U; i++)
    pal[i] = vt340_16[i];
  pal[0] = 0xFF000000U | (default_bg & 0x00FFFFFFU);

  for (uint32_t i = 16U; i < 232U; i++) {
    uint32_t idx = i - 16U;
    uint32_t r = idx / 36U;
    uint32_t g = (idx / 6U) % 6U;
    uint32_t b = idx % 6U;
    uint32_t rr = (r > 0) ? (55U + r * 40U) : 0U;
    uint32_t gg = (g > 0) ? (55U + g * 40U) : 0U;
    uint32_t bb = (b > 0) ? (55U + b * 40U) : 0U;
    pal[i] = 0xFF000000U | (rr << 16) | (gg << 8) | bb;
  }
  for (uint32_t i = 232U; i < SIXEL_MAX_COLORS; i++) {
    uint32_t v = 8U + (i - 232U) * 10U;
    pal[i] = 0xFF000000U | (v << 16) | (v << 8) | v;
  }
}

static float hls_channel(float m1, float m2, float hue) {
  while (hue < 0.0f)
    hue += 360.0f;
  while (hue >= 360.0f)
    hue -= 360.0f;
  if (hue < 60.0f)
    return m1 + (m2 - m1) * hue / 60.0f;
  if (hue < 180.0f)
    return m2;
  if (hue < 240.0f)
    return m1 + (m2 - m1) * (240.0f - hue) / 60.0f;
  return m1;
}

static uint32_t dec_hls_to_argb(uint32_t h_deg, uint32_t l_pct,
                                uint32_t s_pct) {
  h_deg %= 360U;
  if (l_pct > 100U)
    l_pct = 100U;
  if (s_pct > 100U)
    s_pct = 100U;

  float l = (float)l_pct / 100.0f;
  float s = (float)s_pct / 100.0f;
  float r = l;
  float g = l;
  float b = l;

  if (s_pct > 0U) {
    float m2 = (l <= 0.5f) ? (l * (1.0f + s)) : (l + s - l * s);
    float m1 = 2.0f * l - m2;
    /* DEC VT340 HLS: 0=Blue, 120=Red, 240=Green (shifted +240 vs CSS HSL) */
    float hsl_h = (float)((h_deg + 240U) % 360U);
    r = hls_channel(m1, m2, hsl_h + 120.0f);
    g = hls_channel(m1, m2, hsl_h);
    b = hls_channel(m1, m2, hsl_h - 120.0f);
  }

  uint32_t rr = clamp_u32((uint32_t)(r * 255.0f + 0.5f), 255U);
  uint32_t gg = clamp_u32((uint32_t)(g * 255.0f + 0.5f), 255U);
  uint32_t bb = clamp_u32((uint32_t)(b * 255.0f + 0.5f), 255U);
  return 0xFF000000U | (rr << 16) | (gg << 8) | bb;
}

static bool ensure_canvas(SixelDecoder *dec, uint32_t req_w, uint32_t req_h) {
  if (req_w == 0U || req_h == 0U)
    return true;
  if (req_w > SIXEL_MAX_WIDTH)
    req_w = SIXEL_MAX_WIDTH;
  if (req_h > SIXEL_MAX_HEIGHT)
    req_h = SIXEL_MAX_HEIGHT;
  if (req_w <= dec->buf_w && req_h <= dec->buf_h)
    return true;

  uint32_t nw = dec->buf_w > 0U ? dec->buf_w : 64U;
  uint32_t nh = dec->buf_h > 0U ? dec->buf_h : 64U;
  while (nw < req_w && nw < SIXEL_MAX_WIDTH) {
    nw = (nw <= SIXEL_MAX_WIDTH / 2U) ? (nw * 2U) : SIXEL_MAX_WIDTH;
  }
  while (nh < req_h && nh < SIXEL_MAX_HEIGHT) {
    nh = (nh <= SIXEL_MAX_HEIGHT / 2U) ? (nh * 2U) : SIXEL_MAX_HEIGHT;
  }
  if (nw < req_w)
    nw = req_w;
  if (nh < req_h)
    nh = req_h;

  uint32_t *nb = calloc((size_t)nw * (size_t)nh, sizeof(uint32_t));
  if (!nb)
    return false;

  if (dec->buf && dec->buf_w > 0U && dec->buf_h > 0U) {
    for (uint32_t y = 0; y < dec->buf_h; y++) {
      memcpy(nb + (size_t)y * (size_t)nw,
             dec->buf + (size_t)y * (size_t)dec->buf_w,
             (size_t)dec->buf_w * sizeof(uint32_t));
    }
  }
  free(dec->buf);
  dec->buf = nb;
  dec->buf_w = nw;
  dec->buf_h = nh;
  return true;
}

static void emit_sixel_cols(SixelDecoder *dec, uint8_t bits, uint32_t rep) {
  if (rep == 0U)
    return;
  if (rep > SIXEL_MAX_REPEAT)
    rep = SIXEL_MAX_REPEAT;
  if (dec->cur_x >= SIXEL_MAX_WIDTH || dec->cur_y >= SIXEL_MAX_HEIGHT) {
    uint64_t nx = (uint64_t)dec->cur_x + rep;
    dec->cur_x = (nx > SIXEL_MAX_WIDTH) ? SIXEL_MAX_WIDTH : (uint32_t)nx;
    return;
  }

  uint32_t draw_rep = rep;
  if (dec->cur_x + draw_rep > SIXEL_MAX_WIDTH)
    draw_rep = SIXEL_MAX_WIDTH - dec->cur_x;

  if (bits == 0U) {
    uint32_t end_x = dec->cur_x + draw_rep;
    if (end_x > dec->max_x)
      dec->max_x = end_x;
    dec->cur_x = end_x;
    return;
  }

  uint32_t highest_bit = 0U;
  for (uint32_t b = 0U; b < 6U; b++) {
    if (bits & (1U << b))
      highest_bit = b + 1U;
  }
  uint32_t req_x = dec->cur_x + draw_rep;
  uint32_t req_y = dec->cur_y + highest_bit;
  if (req_y > SIXEL_MAX_HEIGHT)
    req_y = SIXEL_MAX_HEIGHT;

  if (!ensure_canvas(dec, req_x, req_y)) {
    dec->cur_x += draw_rep;
    return;
  }

  uint32_t color = 0xFF000000U | (dec->active_color & 0x00FFFFFFU);
  for (uint32_t b = 0U; b < 6U; b++) {
    if (!(bits & (1U << b)))
      continue;
    uint32_t py = dec->cur_y + b;
    if (py >= dec->buf_h || py >= SIXEL_MAX_HEIGHT)
      break;
    uint32_t *row = dec->buf + (size_t)py * (size_t)dec->buf_w;
    for (uint32_t dx = 0U; dx < draw_rep; dx++)
      row[dec->cur_x + dx] = color;
    if (py + 1U > dec->max_y)
      dec->max_y = py + 1U;
  }

  dec->cur_x += draw_rep;
  if (dec->cur_x > dec->max_x)
    dec->max_x = dec->cur_x;
}

static void apply_raster(SixelDecoder *dec) {
  if (dec->nparams < 4U)
    return;
  uint32_t ph = clamp_u32(dec->params[2], SIXEL_MAX_WIDTH);
  uint32_t pv = clamp_u32(dec->params[3], SIXEL_MAX_HEIGHT);
  if (ph == 0U || pv == 0U)
    return;

  dec->raster_w = ph;
  dec->raster_h = pv;
  if (!ensure_canvas(dec, ph, pv))
    return;

  if (!dec->transparent_bg) {
    uint32_t bg = 0xFF000000U | (dec->palette[0] & 0x00FFFFFFU);
    for (uint32_t y = 0U; y < pv; y++) {
      uint32_t *row = dec->buf + (size_t)y * (size_t)dec->buf_w;
      for (uint32_t x = 0U; x < ph; x++) {
        if (row[x] == 0U)
          row[x] = bg;
      }
    }
  }
}

static void apply_color(SixelDecoder *dec) {
  if (dec->nparams == 0U)
    return;
  uint32_t pc = dec->params[0] % SIXEL_MAX_COLORS;
  if (dec->nparams >= 5U) {
    uint32_t pu = dec->params[1];
    uint32_t px = dec->params[2];
    uint32_t py = dec->params[3];
    uint32_t pz = dec->params[4];
    if (pu == 2U) {
      uint32_t r = clamp_u32((px * 255U + 50U) / 100U, 255U);
      uint32_t g = clamp_u32((py * 255U + 50U) / 100U, 255U);
      uint32_t b = clamp_u32((pz * 255U + 50U) / 100U, 255U);
      dec->palette[pc] = 0xFF000000U | (r << 16) | (g << 8) | b;
    } else if (pu == 1U) {
      dec->palette[pc] = dec_hls_to_argb(px, py, pz);
    }
  }
  dec->active_color = dec->palette[pc];
}

static void commit_param(SixelDecoder *dec) {
  if (dec->nparams < 5U) {
    dec->params[dec->nparams++] = dec->has_digits ? dec->cur_param : 0U;
  }
  dec->cur_param = 0U;
  dec->has_digits = false;
}

bool sixel_is_dcs_command(const char *cmd, size_t cmd_len) {
  if (!cmd || cmd_len == 0U || cmd[cmd_len - 1U] != 'q')
    return false;
  for (size_t i = 0U; i + 1U < cmd_len; i++) {
    char c = cmd[i];
    if ((c < '0' || c > '9') && c != ';')
      return false;
  }
  return true;
}

void sixel_decoder_begin(SixelDecoder *dec, const char *dcs_cmd,
                         size_t cmd_len, uint32_t default_bg) {
  if (!dec)
    return;
  sixel_decoder_reset(dec);
  memset(dec, 0, sizeof(*dec));

  init_default_palette(dec->palette, default_bg);
  dec->active_color = dec->palette[7];

  /* Parse P1;P2;P3q from DCS command prefix (P2 == 1 -> transparent bg). */
  uint32_t p[3] = {0U, 0U, 0U};
  size_t pi = 0U;
  if (dcs_cmd && cmd_len > 1U) {
    for (size_t i = 0U; i + 1U < cmd_len; i++) {
      char c = dcs_cmd[i];
      if (c == ';') {
        if (pi < 2U)
          pi++;
      } else if (c >= '0' && c <= '9') {
        if (pi < 3U && p[pi] < 10000U)
          p[pi] = p[pi] * 10U + (uint32_t)(c - '0');
      }
    }
  }
  dec->transparent_bg = (p[1] == 1U);
  dec->state = SIXEL_ST_DATA;
}

static void dispatch_data_byte(SixelDecoder *dec, unsigned char uc) {
  if (uc == '"') {
    dec->state = SIXEL_ST_RASTER;
    dec->nparams = 0U;
    dec->cur_param = 0U;
    dec->has_digits = false;
  } else if (uc == '#') {
    dec->state = SIXEL_ST_COLOR;
    dec->nparams = 0U;
    dec->cur_param = 0U;
    dec->has_digits = false;
  } else if (uc == '!') {
    dec->state = SIXEL_ST_REPEAT;
    dec->nparams = 0U;
    dec->cur_param = 0U;
    dec->has_digits = false;
  } else if (uc == '$') {
    dec->cur_x = 0U;
  } else if (uc == '-') {
    dec->cur_x = 0U;
    if (dec->cur_y <= SIXEL_MAX_HEIGHT)
      dec->cur_y += 6U;
  } else if (uc >= 0x3FU && uc <= 0x7EU) {
    emit_sixel_cols(dec, (uint8_t)(uc - 0x3FU), 1U);
  }
}

void sixel_decoder_feed(SixelDecoder *dec, const char *data, size_t len) {
  if (!dec || !data)
    return;

  for (size_t i = 0U; i < len; i++) {
    unsigned char uc = (unsigned char)data[i];

    if (dec->state == SIXEL_ST_RASTER || dec->state == SIXEL_ST_COLOR) {
      if (uc >= '0' && uc <= '9') {
        dec->has_digits = true;
        if (dec->cur_param < 100000U)
          dec->cur_param = dec->cur_param * 10U + (uint32_t)(uc - '0');
        continue;
      }
      if (uc == ';') {
        commit_param(dec);
        continue;
      }
      if (dec->has_digits || dec->nparams > 0U)
        commit_param(dec);
      if (dec->state == SIXEL_ST_RASTER)
        apply_raster(dec);
      else
        apply_color(dec);
      dec->state = SIXEL_ST_DATA;
      dispatch_data_byte(dec, uc);
      continue;
    }

    if (dec->state == SIXEL_ST_REPEAT) {
      if (uc >= '0' && uc <= '9') {
        dec->has_digits = true;
        if (dec->cur_param < 100000U)
          dec->cur_param = dec->cur_param * 10U + (uint32_t)(uc - '0');
        continue;
      }
      uint32_t rep =
          (dec->has_digits && dec->cur_param > 0U) ? dec->cur_param : 1U;
      if (rep > SIXEL_MAX_REPEAT)
        rep = SIXEL_MAX_REPEAT;
      dec->state = SIXEL_ST_DATA;
      if (uc >= 0x3FU && uc <= 0x7EU)
        emit_sixel_cols(dec, (uint8_t)(uc - 0x3FU), rep);
      else
        dispatch_data_byte(dec, uc);
      continue;
    }

    dispatch_data_byte(dec, uc);
  }
}

SixelImage *sixel_decoder_finish(SixelDecoder *dec) {
  if (!dec)
    return NULL;

  uint32_t fw = (dec->max_x > dec->raster_w) ? dec->max_x : dec->raster_w;
  uint32_t fh = (dec->max_y > dec->raster_h) ? dec->max_y : dec->raster_h;
  fw = clamp_u32(fw, SIXEL_MAX_WIDTH);
  fh = clamp_u32(fh, SIXEL_MAX_HEIGHT);
  if (fw > dec->buf_w)
    fw = dec->buf_w;
  if (fh > dec->buf_h)
    fh = dec->buf_h;

  if (fw == 0U || fh == 0U || !dec->buf) {
    sixel_decoder_reset(dec);
    return NULL;
  }

  SixelImage *img = calloc(1, sizeof(*img));
  if (!img) {
    sixel_decoder_reset(dec);
    return NULL;
  }

  img->pixels = calloc((size_t)fw * (size_t)fh, sizeof(uint32_t));
  if (!img->pixels) {
    free(img);
    sixel_decoder_reset(dec);
    return NULL;
  }

  img->width = fw;
  img->height = fh;
  for (uint32_t y = 0U; y < fh; y++) {
    memcpy(img->pixels + (size_t)y * (size_t)fw,
           dec->buf + (size_t)y * (size_t)dec->buf_w,
           (size_t)fw * sizeof(uint32_t));
  }

  sixel_decoder_reset(dec);
  return img;
}

void sixel_decoder_reset(SixelDecoder *dec) {
  if (!dec)
    return;
  free(dec->buf);
  dec->buf = NULL;
  dec->buf_w = 0U;
  dec->buf_h = 0U;
  dec->state = SIXEL_ST_DATA;
}

void sixel_image_destroy(SixelImage *img) {
  if (!img)
    return;
  free(img->pixels);
  free(img);
}

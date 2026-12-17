#ifndef OPALTERM_VIDEO_SIXEL_H
#define OPALTERM_VIDEO_SIXEL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define SIXEL_MAX_WIDTH 2048U
#define SIXEL_MAX_HEIGHT 2048U
#define SIXEL_MAX_COLORS 256U
#define SIXEL_MAX_REPEAT 4096U
#define SIXEL_MAX_IMAGES_PER_PANE 16U

typedef struct {
  uint32_t width;
  uint32_t height;
  uint32_t *pixels; /* 0xFFRRGGBB opaque, 0x00000000 transparent */
} SixelImage;

typedef enum {
  SIXEL_ST_DATA = 0,
  SIXEL_ST_RASTER,
  SIXEL_ST_COLOR,
  SIXEL_ST_REPEAT,
} SixelParserState;

typedef struct {
  uint32_t palette[SIXEL_MAX_COLORS];
  uint32_t active_color;
  bool transparent_bg;

  uint32_t cur_x;
  uint32_t cur_y;
  uint32_t max_x;
  uint32_t max_y;
  uint32_t raster_w;
  uint32_t raster_h;

  uint32_t *buf;
  uint32_t buf_w;
  uint32_t buf_h;

  SixelParserState state;
  uint32_t params[5];
  size_t nparams;
  uint32_t cur_param;
  bool has_digits;
} SixelDecoder;

bool sixel_is_dcs_command(const char *cmd, size_t cmd_len);

void sixel_decoder_begin(SixelDecoder *dec, const char *dcs_cmd,
                         size_t cmd_len, uint32_t default_bg);
void sixel_decoder_feed(SixelDecoder *dec, const char *data, size_t len);
SixelImage *sixel_decoder_finish(SixelDecoder *dec);
void sixel_decoder_reset(SixelDecoder *dec);

void sixel_image_destroy(SixelImage *img);

#endif /* OPALTERM_VIDEO_SIXEL_H */

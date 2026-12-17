#include "video/sixel.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

int main(void) {
  assert(sixel_is_dcs_command("q", 1));
  assert(sixel_is_dcs_command("0;1;0q", 6));
  assert(!sixel_is_dcs_command("", 0));
  assert(!sixel_is_dcs_command("p", 1));
  assert(!sixel_is_dcs_command("0;a;0q", 6));

  /* 1. Transparent P2=1 + RGB #Pc;2;r;g;b + !repeat + multi-chunk feed */
  SixelDecoder dec;
  memset(&dec, 0, sizeof(dec));
  sixel_decoder_begin(&dec, "0;1;0q", 6, 0x001E1B26U);
  const char *seq = "\"1;1;10;12#1;2;100;0;0!5~#2;2;0;100;0!5~-!10~";
  /* Feed 3 bytes at a time across every parser state boundary */
  size_t slen = strlen(seq);
  for (size_t off = 0; off < slen; off += 3U) {
    size_t n = (off + 3U <= slen) ? 3U : (slen - off);
    sixel_decoder_feed(&dec, seq + off, n);
  }
  SixelImage *img = sixel_decoder_finish(&dec);
  assert(img != NULL);
  assert(img->width == 10U && img->height == 12U);
  assert(img->pixels[0] == 0xFFFF0000U);                   /* red left band */
  assert(img->pixels[5] == 0xFF00FF00U);                   /* green right band */
  assert(img->pixels[6U * img->width + 0U] == 0xFF00FF00U); /* row 6 green */
  sixel_image_destroy(img);

  /* 2. Opaque P2=0 raster fill + DEC HLS color (Pu=1: H=120 Red, L=50, S=100) */
  sixel_decoder_begin(&dec, "0;0;0q", 6, 0x001E1B26U);
  const char *hls_seq = "\"1;1;4;6#3;1;120;50;100?";
  sixel_decoder_feed(&dec, hls_seq, strlen(hls_seq));
  img = sixel_decoder_finish(&dec);
  assert(img != NULL);
  assert(img->width == 4U && img->height == 6U);
  /* '?' == 0 (no pixels plotted) -> all background #1E1B26 opaque */
  for (size_t i = 0; i < (size_t)img->width * (size_t)img->height; i++)
    assert(img->pixels[i] == 0xFF1E1B26U);
  /* Verify register 3 converted DEC HLS H=120 (Red) accurately */
  assert((dec.palette[3] & 0x00FFFFFFU) == 0x00FF0000U);
  sixel_image_destroy(img);

  /* 3. Bomb / oversized clamping (repeat > SIXEL_MAX_REPEAT, coords > MAX) */
  sixel_decoder_begin(&dec, "q", 1, 0x00000000U);
  const char *bomb = "\"1;1;9999;9999!999999~";
  sixel_decoder_feed(&dec, bomb, strlen(bomb));
  img = sixel_decoder_finish(&dec);
  assert(img != NULL);
  assert(img->width == SIXEL_MAX_WIDTH && img->height == SIXEL_MAX_HEIGHT);
  sixel_image_destroy(img);

  /* Empty finish cleans cleanly */
  sixel_decoder_begin(&dec, "q", 1, 0x00000000U);
  assert(sixel_decoder_finish(&dec) == NULL);
  sixel_decoder_reset(&dec);

  printf("test_sixel: PASS\n");
  return 0;
}

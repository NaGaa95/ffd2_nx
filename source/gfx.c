/* gfx.c -- texture decode (libpng) for the MainActivity.loadTexture hook
 *
 * This software may be modified and distributed under the terms
 * of the MIT license. See the LICENSE file for details.
 */

#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <png.h>

#include "gfx.h"
#include "util.h"

// ---------------------------------------------------------------------------
// loadTexture: PNG -> { w, h, ARGB pixels }
// ---------------------------------------------------------------------------

typedef struct {
  const uint8_t *p;
  size_t len, off;
} MemSrc;

static void png_read_mem(png_structp png, png_bytep out, png_size_t n) {
  MemSrc *s = png_get_io_ptr(png);
  if (s->off + n > s->len)
    n = s->len - s->off;
  memcpy(out, s->p + s->off, n);
  s->off += n;
}

int *gfx_load_texture(const void *data, int len, int *out_count) {
  if (!data || len < 8)
    return NULL;

  png_structp png = png_create_read_struct(PNG_LIBPNG_VER_STRING, NULL, NULL, NULL);
  if (!png)
    return NULL;
  png_infop info = png_create_info_struct(png);
  if (!info) {
    png_destroy_read_struct(&png, NULL, NULL);
    return NULL;
  }

  int *out = NULL;
  png_bytep row = NULL;
  if (setjmp(png_jmpbuf(png))) {
    free(out);
    free(row);
    png_destroy_read_struct(&png, &info, NULL);
    return NULL;
  }

  MemSrc src = { data, (size_t)len, 0 };
  png_set_read_fn(png, &src, png_read_mem);
  png_read_info(png, info);

  const int w = png_get_image_width(png, info);
  const int h = png_get_image_height(png, info);
  const int color = png_get_color_type(png, info);
  const int depth = png_get_bit_depth(png, info);

  // normalise everything to 8-bit RGBA
  if (depth == 16) png_set_strip_16(png);
  if (color == PNG_COLOR_TYPE_PALETTE) png_set_palette_to_rgb(png);
  if (color == PNG_COLOR_TYPE_GRAY && depth < 8) png_set_expand_gray_1_2_4_to_8(png);
  if (png_get_valid(png, info, PNG_INFO_tRNS)) png_set_tRNS_to_alpha(png);
  if (color == PNG_COLOR_TYPE_GRAY || color == PNG_COLOR_TYPE_GRAY_ALPHA) png_set_gray_to_rgb(png);
  if (color == PNG_COLOR_TYPE_RGB || color == PNG_COLOR_TYPE_GRAY || color == PNG_COLOR_TYPE_PALETTE)
    png_set_add_alpha(png, 0xFF, PNG_FILLER_AFTER);
  png_read_update_info(png, info);

  out = malloc(((size_t)w * h + 2) * sizeof(int));
  row = malloc((size_t)w * 4);
  if (!out || !row)
    png_longjmp(png, 1);

  out[0] = w;
  out[1] = h;
  int *dst = out + 2;
  for (int y = 0; y < h; y++) {
    png_read_row(png, row, NULL);
    for (int x = 0; x < w; x++) {
      const uint8_t *px = row + x * 4;
      // RGBA bytes -> (A<<24)|(R<<16)|(G<<8)|B (Android getPixels layout)
      dst[(size_t)y * w + x] =
          ((int)px[3] << 24) | ((int)px[0] << 16) | ((int)px[1] << 8) | (int)px[2];
    }
  }

  free(row);
  png_destroy_read_struct(&png, &info, NULL);
  if (out_count)
    *out_count = w * h + 2;
  return out;
}

/*
 * Copyright © 2026 Yuichiro Nakada / Project Lunaria
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

/* Forward traversal also permits compacting a disposable RGBA row in place. */
static inline void luna_rgb_row(uint8_t *dst, const uint8_t *src, size_t width)
{
  for (size_t x = 0; x < width; ++x, src += 4, dst += 3) {
    dst[0] = src[0];
    dst[1] = src[1];
    dst[2] = src[2];
  }
}

/* The caller has finished presenting and sampling this readback buffer. */
static inline bool luna_ppm_save_in_place(const char *path, int w, int h, uint8_t *rgba, bool bottom_up)
{
  if (!path || !rgba || w <= 0 || h <= 0 || (size_t)w > SIZE_MAX / 4 / (size_t)h)
    return false;
  FILE *f = fopen(path, "wb");
  if (!f) return false;
  bool ok = fprintf(f, "P6\n%d %d\n255\n", w, h) > 0;
  for (int y = 0; ok && y < h; ++y) {
    uint8_t *row = rgba + (size_t)(bottom_up ? h - 1 - y : y) * (size_t)w * 4;
    luna_rgb_row(row, row, (size_t)w);
    ok = fwrite(row, 3, (size_t)w, f) == (size_t)w;
  }
  return fclose(f) == 0 && ok;
}

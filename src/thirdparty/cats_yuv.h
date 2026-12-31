/*
 * Copyright © 2026 Yuichiro Nakada / Project cats-codec
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 *
 * SPDX-License-Identifier: MPL-2.0
 *
 * cats_yuv.h - planar YUV to RGBA, shared by the video headers (keep it and cats_simd128.h next to them).
 */
#ifndef CATS_YUV_H
#define CATS_YUV_H

#include <stddef.h>
#include <stdint.h>
#include "cats_simd128.h"

#ifdef CATS_SIMD128
#define CATS__PAIR(lo, hi) _mm_set1_epi32((int)((uint32_t)(uint16_t)(lo) | (uint32_t)(uint16_t)(hi) << 16))
/* 8 values (a * ka + b * kb + c * kc + 128) >> 8 as int16 */
static inline __m128i cats__rgba_term(__m128i a, __m128i b, __m128i kab, __m128i c, __m128i kc)
{
  const __m128i one = _mm_set1_epi16(1);
  __m128i lo = _mm_add_epi32(_mm_madd_epi16(_mm_unpacklo_epi16(a, b), kab), _mm_madd_epi16(_mm_unpacklo_epi16(c, one), kc));
  __m128i hi = _mm_add_epi32(_mm_madd_epi16(_mm_unpackhi_epi16(a, b), kab), _mm_madd_epi16(_mm_unpackhi_epi16(c, one), kc));
  return _mm_packs_epi32(_mm_srai_epi32(lo, 8), _mm_srai_epi32(hi, 8));
}
/* Leading multiple of 16 pixels of a row with halved chroma; same result as the scalar code. Returns the pixels done. */
static inline uint32_t cats__rgba_row2(const uint8_t *l, const uint8_t *u, const uint8_t *v, uint32_t w, uint8_t *o)
{
  const __m128i z = _mm_setzero_si128(), c16 = _mm_set1_epi8(16), c128 = _mm_set1_epi16(128), a = _mm_set1_epi8(-1);
  const __m128i kr = CATS__PAIR(298, 409), kg = CATS__PAIR(298, -100), kb = CATS__PAIR(298, 516), kv = CATS__PAIR(-208, 128), k0 = CATS__PAIR(0, 128);
  uint32_t x = 0;
  for (; w - x >= 16; x += 16) {
    __m128i Y = _mm_subs_epu8(_mm_loadu_si128((const __m128i *)(const void *)(l + x)), c16);
    __m128i U = _mm_loadl_epi64((const __m128i *)(const void *)(u + x / 2)), V = _mm_loadl_epi64((const __m128i *)(const void *)(v + x / 2));
    __m128i c[3][2], r, g, b, rg, ba;
    U = _mm_unpacklo_epi8(U, U); V = _mm_unpacklo_epi8(V, V);
    for (int i = 0; i < 2; i++) {
      __m128i y1 = i ? _mm_unpackhi_epi8(Y, z) : _mm_unpacklo_epi8(Y, z);
      __m128i u1 = _mm_sub_epi16(i ? _mm_unpackhi_epi8(U, z) : _mm_unpacklo_epi8(U, z), c128);
      __m128i v1 = _mm_sub_epi16(i ? _mm_unpackhi_epi8(V, z) : _mm_unpacklo_epi8(V, z), c128);
      c[0][i] = cats__rgba_term(y1, v1, kr, z, k0);
      c[1][i] = cats__rgba_term(y1, u1, kg, v1, kv);
      c[2][i] = cats__rgba_term(y1, u1, kb, z, k0);
    }
    r = _mm_packus_epi16(c[0][0], c[0][1]); g = _mm_packus_epi16(c[1][0], c[1][1]); b = _mm_packus_epi16(c[2][0], c[2][1]);
    rg = _mm_unpacklo_epi8(r, g); ba = _mm_unpacklo_epi8(b, a);
    _mm_storeu_si128((__m128i *)(void *)(o + x * 4), _mm_unpacklo_epi16(rg, ba));
    _mm_storeu_si128((__m128i *)(void *)(o + x * 4 + 16), _mm_unpackhi_epi16(rg, ba));
    rg = _mm_unpackhi_epi8(r, g); ba = _mm_unpackhi_epi8(b, a);
    _mm_storeu_si128((__m128i *)(void *)(o + x * 4 + 32), _mm_unpacklo_epi16(rg, ba));
    _mm_storeu_si128((__m128i *)(void *)(o + x * 4 + 48), _mm_unpackhi_epi16(rg, ba));
  }
  return x;
}
#undef CATS__PAIR
#endif
static inline uint8_t cats__rgba_clip(int v) { v >>= 8; return (uint8_t)((unsigned)v <= 255u ? v : v < 0 ? 0 : 255); }
/* planar Y,U,V (8-bit, chroma subsampled by hs x vs) -> RGBA8, BT.601 limited range */
static inline void cats__planar_to_rgba(const uint8_t *yuv, uint32_t w, uint32_t h, unsigned hs, unsigned vs, uint8_t *rgba)
{
  uint32_t x, y, cw = (w + hs - 1) / hs, ch = (h + vs - 1) / vs;
  const uint8_t *py = yuv, *pu = yuv + (size_t)w * h, *pv = pu + (size_t)cw * ch;
  for (y = 0; y < h; y++) {
    const uint8_t *l = py + (size_t)y * w, *u = pu + (size_t)(y / vs) * cw, *v = pv + (size_t)(y / vs) * cw;
    uint8_t *o = rgba + (size_t)y * w * 4;
    x = 0;
#ifdef CATS_SIMD128
    if (hs == 2) { x = cats__rgba_row2(l, u, v, w, o); u += x / 2; v += x / 2; o += (size_t)x * 4; }
#endif
    while (x < w) {                              /* the hs pixels of a chroma sample share its terms */
      int U = *u++ - 128, V = *v++ - 128, r = 409 * V + 128, g = 128 - 100 * U - 208 * V, b = 516 * U + 128;
      uint32_t end = w - x > hs ? x + hs : w;
      for (; x < end; x++, o += 4) {
        int Y = l[x] > 16 ? 298 * (l[x] - 16) : 0;
        o[0] = cats__rgba_clip(Y + r);
        o[1] = cats__rgba_clip(Y + g);
        o[2] = cats__rgba_clip(Y + b);
        o[3] = 255;
      }
    }
  }
}

#endif /* CATS_YUV_H */

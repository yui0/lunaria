/* ETC1 / ETC2 / EAC texture decoding (OpenGL ES 3.0 spec, appendix C.1).
 *
 * Desktop GPUs do not sample ETC2: Mesa decodes it on the CPU inside the
 * upload, one texel at a time, and a 2048x2048 SRGB8_ALPHA8_ETC2_EAC image
 * took 1.2 s there on the thread that renders.  The emulator decodes it
 * itself (row bands in parallel) and uploads plain texels; see
 * gl_soft_upload() in arm_exec.cpp.
 *
 * Output per format (etc_format):
 *   ETC1, RGB8/SRGB8, RGB8A1/SRGB8A1, RGBA8/SRGB8_ALPHA8 -> RGBA8, 4 bytes
 *   R11 -> 16-bit unsigned, RG11 -> 2 x 16-bit unsigned
 *   SIGNED_R11 / SIGNED_RG11 -> 16-bit signed (snorm)
 * 11-bit values widen to 16 bits by bit replication, as Mesa does. */
#ifndef LUNARIA_ETC_DECODE_H
#define LUNARIA_ETC_DECODE_H

#include <stdint.h>
#include <string.h>

enum etc_kind {
  ETC_RGB,        /* ETC1 or ETC2 RGB */
  ETC_RGB_A1,     /* punch-through alpha */
  ETC_RGBA,       /* EAC alpha + ETC2 RGB */
  ETC_R11,
  ETC_RG11,
};

struct etc_fmt {
  int kind;
  int etc1;        /* ETC1: no T/H/planar modes */
  int is_signed;   /* EAC R11/RG11 signed */
  int srgb;
  int block_bytes; /* 8 or 16 */
  int out_bpp;     /* bytes per decoded texel */
};

/* Fills *f for a GL ETC format; 0 when the format is not one. */
static int etc_format(unsigned fmt, struct etc_fmt *f)
{
  memset(f, 0, sizeof *f);
  f->block_bytes = 8;
  f->out_bpp = 4;
  switch (fmt) {
  case 0x8D64: f->kind = ETC_RGB; f->etc1 = 1; return 1;          /* ETC1_RGB8_OES */
  case 0x9274: f->kind = ETC_RGB; return 1;                       /* RGB8_ETC2 */
  case 0x9275: f->kind = ETC_RGB; f->srgb = 1; return 1;          /* SRGB8_ETC2 */
  case 0x9276: f->kind = ETC_RGB_A1; return 1;
  case 0x9277: f->kind = ETC_RGB_A1; f->srgb = 1; return 1;
  case 0x9278: f->kind = ETC_RGBA; f->block_bytes = 16; return 1;
  case 0x9279: f->kind = ETC_RGBA; f->block_bytes = 16; f->srgb = 1; return 1;
  case 0x9270: f->kind = ETC_R11; f->out_bpp = 2; return 1;
  case 0x9271: f->kind = ETC_R11; f->out_bpp = 2; f->is_signed = 1; return 1;
  case 0x9272: f->kind = ETC_RG11; f->block_bytes = 16; return 1;
  case 0x9273: f->kind = ETC_RG11; f->block_bytes = 16; f->is_signed = 1; return 1;
  default: return 0;
  }
}

static const int etc_modifier[8][4] = {
  { 2, 8, -2, -8 }, { 5, 17, -5, -17 }, { 9, 29, -9, -29 }, { 13, 42, -13, -42 },
  { 18, 60, -18, -60 }, { 24, 80, -24, -80 }, { 33, 106, -33, -106 }, { 47, 183, -47, -183 },
};
static const int etc_distance[8] = { 3, 6, 11, 16, 23, 32, 41, 64 };
static const int eac_modifier[16][8] = {
  { -3, -6, -9, -15, 2, 5, 8, 14 }, { -3, -7, -10, -13, 2, 6, 9, 12 },
  { -2, -5, -8, -13, 1, 4, 7, 12 }, { -2, -4, -6, -13, 1, 3, 5, 12 },
  { -3, -6, -8, -12, 2, 5, 7, 11 }, { -3, -7, -9, -11, 2, 6, 8, 10 },
  { -4, -7, -8, -11, 3, 6, 7, 10 }, { -3, -5, -8, -11, 2, 4, 7, 10 },
  { -2, -6, -8, -10, 1, 5, 7, 9 }, { -2, -5, -8, -10, 1, 4, 7, 9 },
  { -2, -4, -8, -10, 1, 3, 7, 9 }, { -2, -5, -7, -10, 1, 4, 6, 9 },
  { -3, -4, -7, -10, 2, 3, 6, 9 }, { -1, -2, -3, -10, 0, 1, 2, 9 },
  { -4, -6, -8, -9, 3, 5, 7, 8 }, { -3, -5, -7, -9, 2, 4, 6, 8 },
};

static inline int etc_clamp255(int v) { return v < 0 ? 0 : v > 255 ? 255 : v; }
static inline int etc_ext4(int v) { return v << 4 | v; }
static inline int etc_ext5(int v) { return v << 3 | v >> 2; }
static inline int etc_ext6(int v) { return v << 2 | v >> 4; }
static inline int etc_ext7(int v) { return v << 1 | v >> 6; }

/* One 8-byte ETC1/ETC2 colour block into out[16][4] (pixel order y*4+x).
 * punch: the punch-through-alpha variant, where bit 33 is "opaque". */
static void etc_color_block(const uint8_t *b, int etc1, int punch, uint8_t out[16][4])
{
  const uint32_t idx = (uint32_t)b[4] << 24 | (uint32_t)b[5] << 16 | (uint32_t)b[6] << 8 | b[7];
  const int flag = b[3] >> 1 & 1;           /* diff, or opaque when punch */
  const int diff = punch ? 1 : flag;
  const int opaque = punch ? flag : 1;
  const int flip = b[3] & 1;
  int c[2][3];

  if (diff) {
    const int r = b[0] >> 3, g = b[1] >> 3, bl = b[2] >> 3;
    const int dr = ((b[0] & 7) ^ 4) - 4, dg = ((b[1] & 7) ^ 4) - 4, db = ((b[2] & 7) ^ 4) - 4;
    const int r2 = r + dr, g2 = g + dg, b2 = bl + db;
    if (!etc1 && (r2 < 0 || r2 > 31)) {
      /* T mode */
      int c1[3], c2[3], paint[4][3];
      c1[0] = etc_ext4((b[0] >> 3 & 3) << 2 | (b[0] & 3));
      c1[1] = etc_ext4(b[1] >> 4);
      c1[2] = etc_ext4(b[1] & 15);
      c2[0] = etc_ext4(b[2] >> 4);
      c2[1] = etc_ext4(b[2] & 15);
      c2[2] = etc_ext4(b[3] >> 4);
      const int d = etc_distance[(b[3] >> 2 & 3) << 1 | (b[3] & 1)];
      for (int k = 0; k < 3; ++k) {
        paint[0][k] = c1[k];
        paint[1][k] = etc_clamp255(c2[k] + d);
        paint[2][k] = c2[k];
        paint[3][k] = etc_clamp255(c2[k] - d);
      }
      for (int x = 0; x < 4; ++x)
        for (int y = 0; y < 4; ++y) {
          const int i = x * 4 + y;
          const int p = (int)(idx >> (i + 16) & 1) << 1 | (int)(idx >> i & 1);
          uint8_t *o = out[y * 4 + x];
          if (!opaque && p == 2) { o[0] = o[1] = o[2] = o[3] = 0; continue; }
          o[0] = (uint8_t)paint[p][0]; o[1] = (uint8_t)paint[p][1]; o[2] = (uint8_t)paint[p][2]; o[3] = 255;
        }
      return;
    }
    if (!etc1 && (g2 < 0 || g2 > 31)) {
      /* H mode */
      int c1[3], c2[3], paint[4][3];
      const int r1 = b[0] >> 3 & 15;
      const int g1 = (b[0] & 7) << 1 | (b[1] >> 4 & 1);
      const int b1 = (b[1] & 8) | (b[1] & 3) << 1 | b[2] >> 7;
      const int r2h = b[2] >> 3 & 15;
      const int g2h = (b[2] & 7) << 1 | b[3] >> 7;
      const int b2h = b[3] >> 3 & 15;
      const int v1 = r1 << 8 | g1 << 4 | b1, v2 = r2h << 8 | g2h << 4 | b2h;
      const int d = etc_distance[(b[3] & 4) | (b[3] & 1) << 1 | (v1 >= v2)];
      c1[0] = etc_ext4(r1); c1[1] = etc_ext4(g1); c1[2] = etc_ext4(b1);
      c2[0] = etc_ext4(r2h); c2[1] = etc_ext4(g2h); c2[2] = etc_ext4(b2h);
      for (int k = 0; k < 3; ++k) {
        paint[0][k] = etc_clamp255(c1[k] + d);
        paint[1][k] = etc_clamp255(c1[k] - d);
        paint[2][k] = etc_clamp255(c2[k] + d);
        paint[3][k] = etc_clamp255(c2[k] - d);
      }
      for (int x = 0; x < 4; ++x)
        for (int y = 0; y < 4; ++y) {
          const int i = x * 4 + y;
          const int p = (int)(idx >> (i + 16) & 1) << 1 | (int)(idx >> i & 1);
          uint8_t *o = out[y * 4 + x];
          if (!opaque && p == 2) { o[0] = o[1] = o[2] = o[3] = 0; continue; }
          o[0] = (uint8_t)paint[p][0]; o[1] = (uint8_t)paint[p][1]; o[2] = (uint8_t)paint[p][2]; o[3] = 255;
        }
      return;
    }
    if (!etc1 && (b2 < 0 || b2 > 31)) {
      /* planar mode: always opaque */
      const int ro = etc_ext6(b[0] >> 1 & 63);
      const int go = etc_ext7((b[0] & 1) << 6 | (b[1] >> 1 & 63));
      const int bo = etc_ext6((b[1] & 1) << 5 | (b[2] & 0x18) | (b[2] & 3) << 1 | b[3] >> 7);
      const int rh = etc_ext6((b[3] >> 2 & 31) << 1 | (b[3] & 1));
      const int gh = etc_ext7(b[4] >> 1);
      const int bh = etc_ext6((b[4] & 1) << 5 | b[5] >> 3);
      const int rv = etc_ext6((b[5] & 7) << 3 | b[6] >> 5);
      const int gv = etc_ext7((b[6] & 31) << 2 | b[7] >> 6);
      const int bv = etc_ext6(b[7] & 63);
      for (int y = 0; y < 4; ++y)
        for (int x = 0; x < 4; ++x) {
          uint8_t *o = out[y * 4 + x];
          o[0] = (uint8_t)etc_clamp255((x * (rh - ro) + y * (rv - ro) + 4 * ro + 2) >> 2);
          o[1] = (uint8_t)etc_clamp255((x * (gh - go) + y * (gv - go) + 4 * go + 2) >> 2);
          o[2] = (uint8_t)etc_clamp255((x * (bh - bo) + y * (bv - bo) + 4 * bo + 2) >> 2);
          o[3] = 255;
        }
      return;
    }
    c[0][0] = etc_ext5(r); c[0][1] = etc_ext5(g); c[0][2] = etc_ext5(bl);
    c[1][0] = etc_ext5(r2 & 31); c[1][1] = etc_ext5(g2 & 31); c[1][2] = etc_ext5(b2 & 31);
  } else {
    c[0][0] = etc_ext4(b[0] >> 4); c[1][0] = etc_ext4(b[0] & 15);
    c[0][1] = etc_ext4(b[1] >> 4); c[1][1] = etc_ext4(b[1] & 15);
    c[0][2] = etc_ext4(b[2] >> 4); c[1][2] = etc_ext4(b[2] & 15);
  }
  const int table[2] = { b[3] >> 5, b[3] >> 2 & 7 };
  for (int x = 0; x < 4; ++x)
    for (int y = 0; y < 4; ++y) {
      const int i = x * 4 + y;
      const int sub = flip ? y >= 2 : x >= 2;
      const int p = (int)(idx >> (i + 16) & 1) << 1 | (int)(idx >> i & 1);
      uint8_t *o = out[y * 4 + x];
      if (!opaque && p == 2) { o[0] = o[1] = o[2] = o[3] = 0; continue; }
      /* Without the opaque bit the "a" modifiers (codes 00 and 10) are zero. */
      const int m = (!opaque && (p & 1) == 0) ? 0 : etc_modifier[table[sub]][p];
      o[0] = (uint8_t)etc_clamp255(c[sub][0] + m);
      o[1] = (uint8_t)etc_clamp255(c[sub][1] + m);
      o[2] = (uint8_t)etc_clamp255(c[sub][2] + m);
      o[3] = 255;
    }
}

/* The 48 index bits of an EAC block, most significant first. */
static inline uint64_t eac_bits(const uint8_t *b)
{
  return (uint64_t)b[2] << 40 | (uint64_t)b[3] << 32 | (uint64_t)b[4] << 24 |
         (uint64_t)b[5] << 16 | (uint64_t)b[6] << 8 | b[7];
}

/* EAC 8-bit alpha into out[16] (pixel order y*4+x). */
static void eac_alpha_block(const uint8_t *b, uint8_t out[16])
{
  const int base = b[0], mult = b[1] >> 4;
  const int *mod = eac_modifier[b[1] & 15];
  const uint64_t bits = eac_bits(b);
  for (int x = 0; x < 4; ++x)
    for (int y = 0; y < 4; ++y) {
      const int i = x * 4 + y;
      const int p = (int)(bits >> (45 - 3 * i) & 7);
      out[y * 4 + x] = (uint8_t)etc_clamp255(base + mod[p] * mult);
    }
}

/* EAC R11 into out[16] as 16-bit values (pixel order y*4+x). */
static void eac_r11_block(const uint8_t *b, int is_signed, uint16_t out[16])
{
  const int mult = b[1] >> 4;
  const int *mod = eac_modifier[b[1] & 15];
  const uint64_t bits = eac_bits(b);
  int base;
  if (is_signed) {
    base = (int8_t)b[0];
    if (base == -128) base = -127;
  } else {
    base = b[0];
  }
  for (int x = 0; x < 4; ++x)
    for (int y = 0; y < 4; ++y) {
      const int i = x * 4 + y;
      const int p = (int)(bits >> (45 - 3 * i) & 7);
      const int m = mult ? mod[p] * mult * 8 : mod[p];
      int v;
      if (is_signed) {
        v = base * 8 + m;
        if (v < -1023) v = -1023;
        if (v > 1023) v = 1023;
        const int a = v < 0 ? -v : v;
        const int w = a << 5 | a >> 5;
        out[y * 4 + x] = (uint16_t)(int16_t)(v < 0 ? -w : w);
      } else {
        v = base * 8 + 4 + m;
        if (v < 0) v = 0;
        if (v > 2047) v = 2047;
        out[y * 4 + x] = (uint16_t)(v << 5 | v >> 6);
      }
    }
}

/* Block rows [by0, by1) of a w x h image into tightly packed rows of
 * w * f->out_bpp bytes.  Blocks past the right or bottom edge are clipped. */
static void etc_decode_rows(const uint8_t *src, const struct etc_fmt *f, int w, int h,
                            uint8_t *dst, int by0, int by1)
{
  const int nbx = (w + 3) / 4;
  const size_t stride = (size_t)w * (size_t)f->out_bpp;
  for (int by = by0; by < by1; ++by)
    for (int bx = 0; bx < nbx; ++bx) {
      const uint8_t *b = src + ((size_t)by * nbx + bx) * (size_t)f->block_bytes;
      const int cw = w - bx * 4 < 4 ? w - bx * 4 : 4;
      const int ch = h - by * 4 < 4 ? h - by * 4 : 4;
      if (f->kind == ETC_R11 || f->kind == ETC_RG11) {
        uint16_t r[16], g[16];
        eac_r11_block(b, f->is_signed, r);
        if (f->kind == ETC_RG11) eac_r11_block(b + 8, f->is_signed, g);
        for (int y = 0; y < ch; ++y) {
          uint8_t *row = dst + (size_t)(by * 4 + y) * stride + (size_t)bx * 4 * (size_t)f->out_bpp;
          for (int x = 0; x < cw; ++x) {
            if (f->kind == ETC_R11) {
              memcpy(row + x * 2, &r[y * 4 + x], 2);
            } else {
              memcpy(row + x * 4, &r[y * 4 + x], 2);
              memcpy(row + x * 4 + 2, &g[y * 4 + x], 2);
            }
          }
        }
        continue;
      }
      uint8_t px[16][4];
      if (f->kind == ETC_RGBA) {
        uint8_t a[16];
        eac_alpha_block(b, a);
        etc_color_block(b + 8, 0, 0, px);
        for (int i = 0; i < 16; ++i) px[i][3] = a[i];
      } else {
        etc_color_block(b, f->etc1, f->kind == ETC_RGB_A1, px);
      }
      for (int y = 0; y < ch; ++y)
        memcpy(dst + (size_t)(by * 4 + y) * stride + (size_t)bx * 16, px[y * 4], (size_t)cw * 4);
    }
}

#endif

/* ASTC LDR decoder (2D blocks) for GPUs that cannot sample ASTC.
 *
 * Android drivers sample ASTC directly; a desktop GPU without it leaves the
 * work to the GL implementation, and Mesa does it on the CPU inside the
 * upload call, one texel at a time: a battle's texture streaming held the
 * thread that owns the GL context for seconds. Decoding here, into the
 * RGBA8 / SRGB8_ALPHA8 storage Mesa would have used itself, gives the GPU the
 * same texels and lets the work be split across host threads.
 *
 * Follows the Khronos Data Format Specification, ASTC chapter: block modes,
 * integer sequence encoding, partition hash, LDR endpoint modes, weight
 * infill, void-extent blocks. HDR endpoint modes and HDR void extents are
 * errors under the LDR profile and decode to the error colour, magenta.
 *
 * Plain C (also compiles as C++); no allocation, no global state written
 * after astc_init(). */
#ifndef LUNARIA_ASTC_DECODE_H
#define LUNARIA_ASTC_DECODE_H

#include <stdint.h>
#include <stddef.h>
#include <string.h>

/* Integer sequence encoding, by quantisation level 0..20 (ranges 2, 3, 4, 5,
 * 6, 8, 10, 12, 16, 20, 24, 32, 40, 48, 64, 80, 96, 128, 160, 192, 256). */
static const uint8_t astc_ise_bits[21] = {1, 0, 2, 0, 1, 3, 1, 2, 4, 2, 3,
                                          5, 3, 4, 6, 4, 5, 7, 5, 6, 8};
static const uint8_t astc_ise_trit[21] = {0, 1, 0, 0, 1, 0, 0, 1, 0, 0, 1,
                                          0, 0, 1, 0, 0, 1, 0, 0, 1, 0};
static const uint8_t astc_ise_quint[21] = {0, 0, 0, 1, 0, 0, 1, 0, 0, 1, 0,
                                           0, 1, 0, 0, 1, 0, 0, 1, 0, 0};

/* Unquantised values indexed by the encoded value (trit/quint << bits | m). */
static uint8_t astc_colour_unq[21][256];
static uint8_t astc_weight_unq[12][32];

static int astc_ise_size(int n, int q) {
  int b = astc_ise_bits[q];
  if (astc_ise_trit[q]) return n * b + (8 * n + 4) / 5;
  if (astc_ise_quint[q]) return n * b + (7 * n + 2) / 3;
  return n * b;
}

static unsigned astc_replicate(unsigned m, int bits, int to) {
  unsigned r = 0;
  int sh = to;
  while (sh > 0) {
    sh -= bits;
    r |= sh >= 0 ? m << sh : m >> -sh;
  }
  return r & ((1u << to) - 1u);
}

static unsigned astc_unq_colour(int q, unsigned v) {
  int b = astc_ise_bits[q];
  unsigned m = v & ((1u << b) - 1u), d = v >> b, A, B = 0, C = 0, T;
  unsigned mb = (m >> 1) & 1u, mc = (m >> 2) & 1u, md = (m >> 3) & 1u;
  unsigned me = (m >> 4) & 1u, mf = (m >> 5) & 1u;
  if (!astc_ise_trit[q] && !astc_ise_quint[q]) return astc_replicate(m, b, 8);
  A = (m & 1u) ? 0x1FFu : 0u;
  if (astc_ise_trit[q]) {
    switch (b) {
    case 1: C = 204; break;
    case 2: C = 93; B = (mb << 8) | (mb << 4) | (mb << 2) | (mb << 1); break;
    case 3: C = 44; B = (mc << 8) | (mb << 7) | (mc << 3) | (mb << 2) | (mc << 1) | mb; break;
    case 4: C = 22; B = (md << 8) | (mc << 7) | (mb << 6) | (md << 2) | (mc << 1) | mb; break;
    case 5: C = 11; B = (me << 8) | (md << 7) | (mc << 6) | (mb << 5) | (me << 1) | md; break;
    default: C = 5; B = (mf << 8) | (me << 7) | (md << 6) | (mc << 5) | (mb << 4) | mf; break;
    }
  } else {
    switch (b) {
    case 1: C = 113; break;
    case 2: C = 54; B = (mb << 8) | (mb << 3) | (mb << 2); break;
    case 3: C = 26; B = (mc << 8) | (mb << 7) | (mc << 2) | (mb << 1) | mc; break;
    case 4: C = 13; B = (md << 8) | (mc << 7) | (mb << 6) | (md << 1) | mc; break;
    default: C = 6; B = (me << 8) | (md << 7) | (mc << 6) | (mb << 5) | me; break;
    }
  }
  T = d * C + B;
  T ^= A;
  return ((A & 0x80u) | (T >> 2)) & 0xFFu;
}

static unsigned astc_unq_weight(int q, unsigned v) {
  int b = astc_ise_bits[q];
  unsigned m = v & ((1u << b) - 1u), d = v >> b, A, B = 0, C = 0, T;
  unsigned mb = (m >> 1) & 1u, mc = (m >> 2) & 1u;
  if (!astc_ise_trit[q] && !astc_ise_quint[q]) {
    T = astc_replicate(m, b, 6);
  } else if (b == 0) {
    /* Ranges 3 and 5: 0,32,63 and 0,16,32,47,63 before the step below. */
    return astc_ise_trit[q] ? d * 32u : d * 16u;
  } else {
    A = (m & 1u) ? 0x7Fu : 0u;
    if (astc_ise_trit[q]) {
      switch (b) {
      case 1: C = 50; break;
      case 2: C = 23; B = (mb << 6) | (mb << 2) | mb; break;
      default: C = 11; B = (mc << 6) | (mb << 5) | (mc << 1) | mb; break;
      }
    } else {
      switch (b) {
      case 1: C = 28; break;
      default: C = 13; B = (mb << 6) | (mb << 1); break;
      }
    }
    T = d * C + B;
    T ^= A;
    T = (A & 0x20u) | (T >> 2);
  }
  if (T > 32u) T += 1u;
  return T;
}

static void astc_init(void) {
  int q;
  unsigned v;
  for (q = 0; q < 21; ++q) {
    unsigned range = (astc_ise_trit[q] ? 3u : astc_ise_quint[q] ? 5u : 1u)
                     << astc_ise_bits[q];
    for (v = 0; v < 256; ++v)
      astc_colour_unq[q][v] = (uint8_t)(v < range ? astc_unq_colour(q, v) : 0);
  }
  for (q = 0; q < 12; ++q) {
    unsigned range = (astc_ise_trit[q] ? 3u : astc_ise_quint[q] ? 5u : 1u)
                     << astc_ise_bits[q];
    for (v = 0; v < 32; ++v)
      astc_weight_unq[q][v] = (uint8_t)(v < range ? astc_unq_weight(q, v) : 0);
  }
}

/* Bits [pos, pos+n) of a 128-bit little-endian value, n <= 32. */
static uint32_t astc_bits(const uint64_t v[2], int pos, int n) {
  uint64_t r;
  if (n == 0 || pos >= 128) return 0;
  if (pos < 64) {
    r = v[0] >> pos;
    if (pos > 0 && pos + n > 64) r |= v[1] << (64 - pos);
  } else {
    r = v[1] >> (pos - 64);
  }
  return (uint32_t)(r & ((1ull << n) - 1ull));
}

/* Zero every bit from end up: a sequence that stops in the middle of a
 * trit/quint group reads the bits it does not have as zero. */
static void astc_mask(uint64_t v[2], int end) {
  if (end <= 0) {
    v[0] = v[1] = 0;
  } else if (end < 64) {
    v[0] &= (1ull << end) - 1ull;
    v[1] = 0;
  } else if (end < 128) {
    v[1] &= (1ull << (end - 64)) - 1ull;
  }
}

static uint64_t astc_rev64(uint64_t x) {
  x = ((x >> 1) & 0x5555555555555555ull) | ((x & 0x5555555555555555ull) << 1);
  x = ((x >> 2) & 0x3333333333333333ull) | ((x & 0x3333333333333333ull) << 2);
  x = ((x >> 4) & 0x0F0F0F0F0F0F0F0Full) | ((x & 0x0F0F0F0F0F0F0F0Full) << 4);
  x = ((x >> 8) & 0x00FF00FF00FF00FFull) | ((x & 0x00FF00FF00FF00FFull) << 8);
  x = ((x >> 16) & 0x0000FFFF0000FFFFull) | ((x & 0x0000FFFF0000FFFFull) << 16);
  return (x >> 32) | (x << 32);
}

static void astc_trits(uint32_t T, unsigned t[5]) {
  uint32_t C;
  if (((T >> 2) & 7u) == 7u) {
    C = (((T >> 5) & 7u) << 2) | (T & 3u);
    t[4] = 2;
    t[3] = 2;
  } else {
    C = T & 0x1Fu;
    if (((T >> 5) & 3u) == 3u) {
      t[4] = 2;
      t[3] = (T >> 7) & 1u;
    } else {
      t[4] = (T >> 7) & 1u;
      t[3] = (T >> 5) & 3u;
    }
  }
  if ((C & 3u) == 3u) {
    t[2] = 2;
    t[1] = (C >> 4) & 1u;
    t[0] = (((C >> 3) & 1u) << 1) | ((C >> 2) & 1u & ~(C >> 3));
  } else if (((C >> 2) & 3u) == 3u) {
    t[2] = 2;
    t[1] = 2;
    t[0] = C & 3u;
  } else {
    t[2] = (C >> 4) & 1u;
    t[1] = (C >> 2) & 3u;
    t[0] = (((C >> 1) & 1u) << 1) | (C & 1u & ~(C >> 1));
  }
}

static void astc_quints(uint32_t Q, unsigned q[3]) {
  uint32_t C;
  if (((Q >> 1) & 3u) == 3u && ((Q >> 5) & 3u) == 0u) {
    uint32_t q0 = Q & 1u;
    q[2] = (q0 << 2) | ((((Q >> 4) & 1u) & ~q0 & 1u) << 1) | (((Q >> 3) & 1u) & ~q0 & 1u);
    q[1] = 4;
    q[0] = 4;
    return;
  }
  if (((Q >> 1) & 3u) == 3u) {
    q[2] = 4;
    C = (((Q >> 3) & 3u) << 3) | ((~(Q >> 5) & 3u) << 1) | (Q & 1u);
  } else {
    q[2] = (Q >> 5) & 3u;
    C = Q & 0x1Fu;
  }
  if ((C & 7u) == 5u) {
    q[1] = 4;
    q[0] = (C >> 3) & 3u;
  } else {
    q[1] = (C >> 3) & 3u;
    q[0] = C & 7u;
  }
}

/* The next n bits of a group already loaded into *g. */
static inline uint32_t astc_take(uint64_t *g, int n) {
  uint32_t r = (uint32_t)*g & ((1u << n) - 1u);
  *g >>= n;
  return r;
}

/* n encoded values of level q from bit pos; out[i] = trit/quint << bits | m.
 * A group is at most 5*6+8 bits, so one 64-bit load covers it. */
static void astc_ise_read(const uint64_t v[2], int pos, int n, int q, uint8_t *out) {
  static const uint8_t trit_bits[5] = {2, 2, 1, 2, 1}, quint_bits[3] = {3, 2, 2};
  const int b = astc_ise_bits[q], trit = astc_ise_trit[q];
  const int per = trit ? 5 : astc_ise_quint[q] ? 3 : 0;
  const uint8_t *extra = trit ? trit_bits : quint_bits;
  int i, k;
  if (!per) {
    for (i = 0; i < n; ++i, pos += b) out[i] = (uint8_t)astc_bits(v, pos, b);
    return;
  }
  for (i = 0; i < n; i += per, pos += per * b + (trit ? 8 : 7)) {
    uint64_t g = pos >= 128 ? 0 : pos >= 64 ? v[1] >> (pos - 64)
                 : pos ? v[0] >> pos | v[1] << (64 - pos) : v[0];
    unsigned m[5], d[5];
    uint32_t packed = 0;
    int at = 0;
    for (k = 0; k < per; ++k) {
      m[k] = astc_take(&g, b);
      packed |= astc_take(&g, extra[k]) << at;
      at += extra[k];
    }
    if (trit) astc_trits(packed, d);
    else astc_quints(packed, d);
    for (k = 0; k < per && i + k < n; ++k) out[i + k] = (uint8_t)((d[k] << b) | m[k]);
  }
}

static uint32_t astc_hash52(uint32_t p) {
  p ^= p >> 15; p -= p << 17; p += p << 7; p += p << 4;
  p ^= p >> 5;  p += p << 16; p ^= p >> 7; p ^= p >> 3;
  p ^= p << 6;  p ^= p >> 17;
  return p;
}

/* The partition hash of one block, reduced to what varies per texel:
 * partition k scores (mx[k]*x + my[k]*y + add[k]) & 63 and the highest
 * score wins (ties to the lower index). */
typedef struct {
  int count, small;
  unsigned mx[4], my[4], add[4];
} astc_part;

static void astc_partition_setup(astc_part *pt, int seed, int count, int small) {
  uint32_t r;
  unsigned s[8];
  int sh1, sh2, i;
  seed += (count - 1) * 1024;
  r = astc_hash52((uint32_t)seed);
  for (i = 0; i < 8; ++i) {
    s[i] = (r >> (4 * i)) & 0xF;
    s[i] *= s[i];
  }
  if (seed & 1) {
    sh1 = (seed & 2) ? 4 : 5;
    sh2 = (count == 3) ? 6 : 5;
  } else {
    sh1 = (count == 3) ? 6 : 5;
    sh2 = (seed & 2) ? 4 : 5;
  }
  /* seeds 9..12 and the shift sh3 weight z, which is 0 in a 2D block */
  for (i = 0; i < 4; ++i) {
    pt->mx[i] = s[2 * i] >> sh1;
    pt->my[i] = s[2 * i + 1] >> sh2;
  }
  pt->add[0] = r >> 14;
  pt->add[1] = r >> 10;
  pt->add[2] = r >> 6;
  pt->add[3] = r >> 2;
  pt->count = count;
  pt->small = small;
}

static int astc_partition(const astc_part *pt, int x, int y) {
  unsigned a, b, c, d;
  if (pt->small) {
    x <<= 1;
    y <<= 1;
  }
  a = (pt->mx[0] * x + pt->my[0] * y + pt->add[0]) & 0x3F;
  b = (pt->mx[1] * x + pt->my[1] * y + pt->add[1]) & 0x3F;
  c = pt->count < 3 ? 0 : (pt->mx[2] * x + pt->my[2] * y + pt->add[2]) & 0x3F;
  d = pt->count < 4 ? 0 : (pt->mx[3] * x + pt->my[3] * y + pt->add[3]) & 0x3F;
  if (a >= b && a >= c && a >= d) return 0;
  if (b >= c && b >= d) return 1;
  if (c >= d) return 2;
  return 3;
}

static int astc_clamp8(int v) { return v < 0 ? 0 : v > 255 ? 255 : v; }

/* (base, offset) pair of a base+offset endpoint mode, in place. */
static void astc_bit_transfer(int *a, int *b) {
  *b >>= 1;
  *b |= *a & 0x80;
  *a >>= 1;
  *a &= 0x3F;
  if (*a & 0x20) *a -= 0x40;
}

static void astc_blue_contract(int e[4]) {
  e[0] = (e[0] + e[2]) >> 1;
  e[1] = (e[1] + e[2]) >> 1;
}

/* LDR endpoints of one partition; 0 for an HDR mode (an error under LDR). */
static int astc_endpoints(int cem, const uint8_t *in, int e0[4], int e1[4]) {
  int v[8], i;
  for (i = 0; i < 8; ++i) v[i] = i < 2 * ((cem >> 2) + 1) ? in[i] : 0;
  switch (cem) {
  case 0:
    e0[0] = e0[1] = e0[2] = v[0]; e0[3] = 255;
    e1[0] = e1[1] = e1[2] = v[1]; e1[3] = 255;
    return 1;
  case 1: {
    int l0 = (v[0] >> 2) | (v[1] & 0xC0), l1 = l0 + (v[1] & 0x3F);
    if (l1 > 255) l1 = 255;
    e0[0] = e0[1] = e0[2] = l0; e0[3] = 255;
    e1[0] = e1[1] = e1[2] = l1; e1[3] = 255;
    return 1;
  }
  case 4:
    e0[0] = e0[1] = e0[2] = v[0]; e0[3] = v[2];
    e1[0] = e1[1] = e1[2] = v[1]; e1[3] = v[3];
    return 1;
  case 5:
    astc_bit_transfer(&v[1], &v[0]);
    astc_bit_transfer(&v[3], &v[2]);
    e0[0] = e0[1] = e0[2] = v[0]; e0[3] = v[2];
    e1[0] = e1[1] = e1[2] = astc_clamp8(v[0] + v[1]); e1[3] = astc_clamp8(v[2] + v[3]);
    return 1;
  case 6:
    e0[0] = (v[0] * v[3]) >> 8; e0[1] = (v[1] * v[3]) >> 8;
    e0[2] = (v[2] * v[3]) >> 8; e0[3] = 255;
    e1[0] = v[0]; e1[1] = v[1]; e1[2] = v[2]; e1[3] = 255;
    return 1;
  case 8:
  case 12: {
    int a0 = cem == 12 ? v[6] : 255, a1 = cem == 12 ? v[7] : 255;
    if (v[1] + v[3] + v[5] >= v[0] + v[2] + v[4]) {
      e0[0] = v[0]; e0[1] = v[2]; e0[2] = v[4]; e0[3] = a0;
      e1[0] = v[1]; e1[1] = v[3]; e1[2] = v[5]; e1[3] = a1;
    } else {
      e0[0] = v[1]; e0[1] = v[3]; e0[2] = v[5]; e0[3] = a1;
      e1[0] = v[0]; e1[1] = v[2]; e1[2] = v[4]; e1[3] = a0;
      astc_blue_contract(e0);
      astc_blue_contract(e1);
    }
    return 1;
  }
  case 9:
  case 13: {
    int a0, a1;
    astc_bit_transfer(&v[1], &v[0]);
    astc_bit_transfer(&v[3], &v[2]);
    astc_bit_transfer(&v[5], &v[4]);
    if (cem == 13) astc_bit_transfer(&v[7], &v[6]);
    a0 = cem == 13 ? v[6] : 255;
    a1 = cem == 13 ? v[6] + v[7] : 255;
    if (v[1] + v[3] + v[5] >= 0) {
      e0[0] = v[0]; e0[1] = v[2]; e0[2] = v[4]; e0[3] = a0;
      e1[0] = v[0] + v[1]; e1[1] = v[2] + v[3]; e1[2] = v[4] + v[5]; e1[3] = a1;
    } else {
      e0[0] = v[0] + v[1]; e0[1] = v[2] + v[3]; e0[2] = v[4] + v[5]; e0[3] = a1;
      e1[0] = v[0]; e1[1] = v[2]; e1[2] = v[4]; e1[3] = a0;
      astc_blue_contract(e0);
      astc_blue_contract(e1);
    }
    for (i = 0; i < 4; ++i) {
      e0[i] = astc_clamp8(e0[i]);
      e1[i] = astc_clamp8(e1[i]);
    }
    return 1;
  }
  case 10:
    e0[0] = (v[0] * v[3]) >> 8; e0[1] = (v[1] * v[3]) >> 8;
    e0[2] = (v[2] * v[3]) >> 8; e0[3] = v[4];
    e1[0] = v[0]; e1[1] = v[1]; e1[2] = v[2]; e1[3] = v[5];
    return 1;
  default:
    return 0;
  }
}

/* A block of one colour; the error colour is magenta. */
static void astc_fill_block(int bw, int bh, const uint8_t rgba[4], uint8_t *out, size_t stride) {
  int x, y;
  for (y = 0; y < bh; ++y, out += stride)
    for (x = 0; x < bw; ++x) memcpy(out + 4 * x, rgba, 4);
}
static void astc_error_block(int bw, int bh, uint8_t *out, size_t stride) {
  static const uint8_t magenta[4] = {255, 0, 255, 255};
  astc_fill_block(bw, bh, magenta, out, stride);
}

/* The four channels of a texel. */
typedef int16_t astc_v4 __attribute__((vector_size(8)));
typedef uint8_t astc_b4 __attribute__((vector_size(4)));

/* One 16-byte block into bw*bh RGBA8 texels, rows `stride` bytes apart. */
static void astc_decode_block(const uint8_t *blk, int bw, int bh, int srgb, uint8_t *out,
                              size_t stride) {
  uint64_t v[2], w[2], c[2];
  unsigned mode, gw, gh, dual, prec, R, A, B;
  int q, nw, wbits, parts, below, cfg_end, cem[4], nints = 0, cq, i, p, x, y;
  int ccs = -1, seed = 0, ds, dt;
  int jx[12], fx[12];
  uint8_t raw[64], wt[2][13 * 13], ints[18], unq[18];
  int ep[4][2][4];
  astc_v4 base[4], step[4], second = {0, 0, 0, 0};
  const int16_t linear = srgb ? 0 : -1, round = srgb ? 32 : 0;
  astc_part pt = {0, 0, {0}, {0}, {0}};

  memcpy(v, blk, 16);
  mode = astc_bits(v, 0, 11);
  if ((mode & 0x1FFu) == 0x1FCu) {
    unsigned mins = astc_bits(v, 12, 13), maxs = astc_bits(v, 25, 13);
    unsigned mint = astc_bits(v, 38, 13), maxt = astc_bits(v, 51, 13);
    uint8_t ch[4];
    if ((mode & 0x200u) || astc_bits(v, 10, 2) != 3u ||
        (!(mins == 0x1FFFu && maxs == 0x1FFFu && mint == 0x1FFFu && maxt == 0x1FFFu) &&
         (mins >= maxs || mint >= maxt))) {
      astc_error_block(bw, bh, out, stride);
      return;
    }
    for (i = 0; i < 4; ++i) ch[i] = blk[9 + 2 * i];
    astc_fill_block(bw, bh, ch, out, stride);
    return;
  }

  dual = (mode >> 10) & 1u;
  prec = (mode >> 9) & 1u;
  if (mode & 3u) {
    R = ((mode & 3u) << 1) | ((mode >> 4) & 1u);
    A = (mode >> 5) & 3u;
    B = (mode >> 7) & 3u;
    switch ((mode >> 2) & 3u) {
    case 0: gw = B + 4; gh = A + 2; break;
    case 1: gw = B + 8; gh = A + 2; break;
    case 2: gw = A + 2; gh = B + 8; break;
    default:
      B &= 1u;
      if (mode & 0x100u) { gw = B + 2; gh = A + 2; }
      else { gw = A + 2; gh = B + 6; }
      break;
    }
  } else {
    R = (((mode >> 2) & 3u) << 1) | ((mode >> 4) & 1u);
    if (((mode >> 2) & 3u) == 0u) {
      astc_error_block(bw, bh, out, stride);
      return;
    }
    A = (mode >> 5) & 3u;
    B = (mode >> 9) & 3u;
    switch ((mode >> 7) & 3u) {
    case 0: gw = 12; gh = A + 2; break;
    case 1: gw = A + 2; gh = 12; break;
    case 2: gw = A + 6; gh = B + 6; dual = 0; prec = 0; break;
    default:
      if (((mode >> 5) & 3u) == 0u) { gw = 6; gh = 10; }
      else if (((mode >> 5) & 3u) == 1u) { gw = 10; gh = 6; }
      else { astc_error_block(bw, bh, out, stride); return; }
      break;
    }
  }
  q = (int)(R - 2 + 6 * prec);
  parts = (int)astc_bits(v, 11, 2) + 1;
  nw = (int)(gw * gh * (dual + 1));
  wbits = nw <= 64 ? astc_ise_size(nw, q) : 0;
  if ((int)gw > bw || (int)gh > bh || nw > 64 || wbits < 24 || wbits > 96 ||
      (dual && parts == 4)) {
    astc_error_block(bw, bh, out, stride);
    return;
  }

  below = 128 - wbits;
  if (parts == 1) {
    cem[0] = (int)astc_bits(v, 13, 4);
    cfg_end = 17;
  } else {
    unsigned field = astc_bits(v, 23, 6);
    seed = (int)astc_bits(v, 13, 10);
    cfg_end = 29;
    if ((field & 3u) == 0u) {
      for (p = 0; p < parts; ++p) cem[p] = (int)(field >> 2);
    } else {
      int extra = 3 * parts - 4, base = (int)(field & 3u) - 1;
      unsigned enc;
      below -= extra;
      enc = field | (astc_bits(v, below, extra) << 6);
      for (p = 0; p < parts; ++p) cem[p] = ((int)((enc >> (2 + p)) & 1u) + base) << 2;
      for (p = 0; p < parts; ++p) cem[p] |= (int)((enc >> (2 + parts + 2 * p)) & 3u);
    }
  }
  if (dual) {
    below -= 2;
    ccs = (int)astc_bits(v, below, 2);
  }
  for (p = 0; p < parts; ++p) nints += 2 * ((cem[p] >> 2) + 1);
  if (nints > 18 || below < cfg_end) {
    astc_error_block(bw, bh, out, stride);
    return;
  }
  for (cq = 20; cq >= 0; --cq)
    if (astc_ise_size(nints, cq) <= below - cfg_end) break;
  if (cq < 4) {
    astc_error_block(bw, bh, out, stride);
    return;
  }

  c[0] = v[0];
  c[1] = v[1];
  astc_mask(c, cfg_end + astc_ise_size(nints, cq));
  astc_ise_read(c, cfg_end, nints, cq, ints);
  for (i = 0; i < nints; ++i) unq[i] = astc_colour_unq[cq][ints[i]];
  for (p = 0, i = 0; p < parts; ++p) {
    if (!astc_endpoints(cem[p], unq + i, ep[p][0], ep[p][1])) {
      astc_error_block(bw, bh, out, stride);
      return;
    }
    i += 2 * ((cem[p] >> 2) + 1);
  }

  w[0] = astc_rev64(v[1]);
  w[1] = astc_rev64(v[0]);
  astc_mask(w, wbits);
  astc_ise_read(w, 0, nw, q, raw);
  /* Rows of 13: one zero past each row and a zero row below the grid, as
   * the infill reads a texel's right and lower neighbours (with a zero
   * factor) at the far edges. */
  memset(wt, 0, dual ? sizeof wt : sizeof wt[0]);
  for (y = 0, i = 0; y < (int)gh; ++y)
    for (x = 0; x < (int)gw; ++x) {
      wt[0][y * 13 + x] = astc_weight_unq[q][raw[i++]];
      if (dual) wt[1][y * 13 + x] = astc_weight_unq[q][raw[i++]];
    }

  /* Everything below is per texel; what does not depend on the texel is
   * done once: the endpoints, the partition hash, the infill positions along
   * each axis.  A channel is e = e0*64 + (e1-e0)*w, at most 255*64, and its
   * 8-bit value is ((e0' * (64-w) + e1' * w + 32) >> 6) >> 8 for the 16-bit
   * endpoints e' = e*257 (linear) or e*256+128 (sRGB); both reduce to shifts
   * of e that fit 16 bits. */
  for (p = 0; p < parts; ++p)
    for (i = 0; i < 4; ++i) {
      base[p][i] = (int16_t)(ep[p][0][i] * 64);
      step[p][i] = (int16_t)(ep[p][1][i] - ep[p][0][i]);
    }
  if (dual) second[ccs] = -1;
  if (parts > 1) astc_partition_setup(&pt, seed, parts, bw * bh < 31);
  ds = (1024 + bw / 2) / (bw - 1);
  dt = (1024 + bh / 2) / (bh - 1);
  for (x = 0; x < bw; ++x) {
    int gs = (ds * x * (int)(gw - 1) + 32) >> 6;
    jx[x] = gs >> 4;
    fx[x] = gs & 15;
  }
  for (y = 0; y < bh; ++y, out += stride) {
    const int gt = (dt * y * (int)(gh - 1) + 32) >> 6, ft = gt & 15;
    const uint8_t *row = wt[0] + (gt >> 4) * 13;
    for (x = 0; x < bw; ++x) {
      const int fs = fx[x], w11 = (fs * ft + 8) >> 4, w10 = ft - w11, w01 = fs - w11;
      const int w00 = 16 - fs - ft + w11;
      const uint8_t *g = row + jx[x];
      const int16_t w0 = (int16_t)((g[0] * w00 + g[1] * w01 + g[13] * w10 + g[14] * w11 + 8) >> 4);
      astc_v4 weight = {w0, w0, w0, w0}, e;
      astc_b4 texel;
      if (dual) {
        g += sizeof wt[0];
        const int16_t w1 = (int16_t)((g[0] * w00 + g[1] * w01 + g[13] * w10 + g[14] * w11 + 8) >> 4);
        const astc_v4 other = {w1, w1, w1, w1};
        weight = (weight & ~second) | (other & second);
      }
      p = parts > 1 ? astc_partition(&pt, x, y) : 0;
      e = base[p] + step[p] * weight;
      texel = __builtin_convertvector((e + (((e + 32) >> 8) & linear) + round) >> 6, astc_b4);
      memcpy(out + 4 * x, &texel, 4);
    }
  }
}

/* Block rows [by0, by1) of a w x h image of bw x bh blocks into dst, RGBA8
 * rows of w*4 bytes. */
static void astc_decode_rows(const uint8_t *src, int bw, int bh, int w, int h,
                             int srgb, uint8_t *dst, int by0, int by1) {
  const int nbx = (w + bw - 1) / bw;
  const size_t stride = (size_t)w * 4;
  int bx, by, y;
  src += (size_t)by0 * nbx * 16;
  for (by = by0; by < by1; ++by)
    for (bx = 0; bx < nbx; ++bx, src += 16) {
      const int cw = w - bx * bw, ch = h - by * bh;
      uint8_t *to = dst + (size_t)by * bh * stride + (size_t)bx * bw * 4;
      uint8_t edge[12 * 12 * 4];
      if (cw >= bw && ch >= bh) {
        astc_decode_block(src, bw, bh, srgb, to, stride);
        continue;
      }
      /* The image ends inside this block. */
      astc_decode_block(src, bw, bh, srgb, edge, (size_t)bw * 4);
      for (y = 0; y < (ch < bh ? ch : bh); ++y)
        memcpy(to + y * stride, edge + y * bw * 4, (size_t)(cw < bw ? cw : bw) * 4);
    }
}

/* Block footprint and colour space of an ASTC 2D internal format, or 0. */
static int astc_format(uint32_t fmt, int *bw, int *bh, int *srgb) {
  static const uint8_t dims[14][2] = {{4, 4},  {5, 4},  {5, 5},   {6, 5},   {6, 6},
                                      {8, 5},  {8, 6},  {8, 8},   {10, 5},  {10, 6},
                                      {10, 8}, {10, 10}, {12, 10}, {12, 12}};
  uint32_t i;
  if (fmt >= 0x93B0u && fmt <= 0x93BDu) {
    i = fmt - 0x93B0u;
    *srgb = 0;
  } else if (fmt >= 0x93D0u && fmt <= 0x93DDu) {
    i = fmt - 0x93D0u;
    *srgb = 1;
  } else {
    return 0;
  }
  *bw = dims[i][0];
  *bh = dims[i][1];
  return 1;
}

#endif

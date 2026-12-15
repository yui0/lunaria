#ifndef LUNA_UTF16_H
#define LUNA_UTF16_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

static inline uint16_t luna_utf16_load(const uint8_t *p)
{
  uint16_t value;
  memcpy(&value, p, sizeof value);
  return value;
}

/* UxKorean::IsHangeul tests these three ranges, which are narrower
 * than the Unicode Script property. Only fuse the UTF-8 round trip for
 * ordinary BMP text. Return -1 for input requiring the original codec. */
static inline int luna_utf16_contains_hangeul(const uint8_t *text, size_t units)
{
  int found = 0;
  for (size_t i = 0; i < units; ++i) {
    const uint32_t c = luna_utf16_load(text + 2*i);
    if (!c) return found;
    if (c - 0xd800u < 0x800u || c >= 0xfffeu) return -1;
    found |= c - 0x1100u < 0xfau || c - 0x3131u < 0x5eu ||
             c - 0xac00u < 0x2ba4u;
  }
  return -1;
}

static inline uint64_t luna_utf16_zero_mask(uint64_t x)
{
  return (x - UINT64_C(0x0001000100010001)) & ~x & UINT64_C(0x8000800080008000);
}

/* A view may contain NUL. For a terminated string also stop at the first
 * zero unit. Never load a partial word beyond the supplied extent. */
static inline size_t luna_utf16_find(const uint8_t *p, size_t n, uint16_t key, int stop_at_nul)
{
  const uint64_t pattern = UINT64_C(0x0001000100010001) * key;
  size_t i = 0;
  while (n - i >= 4) {
    uint64_t word;
    memcpy(&word, p + 2*i, sizeof word);
    if (luna_utf16_zero_mask(word ^ pattern) ||
        (stop_at_nul && luna_utf16_zero_mask(word))) break;
    i += 4;
  }
  for (; i < n; ++i) {
    const uint16_t c = luna_utf16_load(p + 2*i);
    if (c == key) return i;
    if (stop_at_nul && !c) break;
  }
  return n;
}

static inline int32_t luna_view_find(const uint8_t *p, int32_t size,
                                     uint32_t width, uint32_t key)
{
  if (!p || size <= 0) return -1;
  if (width == 1) {
    const uint8_t *hit = (const uint8_t *)memchr(p, (int)(uint8_t)key, (size_t)size);
    return hit ? (int32_t)(hit - p) : -1;
  }
  const size_t i = luna_utf16_find(p, (size_t)size, (uint16_t)key, 0);
  return i == (size_t)size ? -1 : (int32_t)i;
}

/* Both patterns have the same nonzero length and contain no NUL units. */
static inline size_t luna_utf16_replace_equal(uint8_t *p, size_t n, const uint8_t *from,
                                               const uint8_t *to, size_t length)
{
  const uint16_t first = luna_utf16_load(from);
  size_t count = 0;
  while (n >= length) {
    const size_t i = luna_utf16_find(p, n - length + 1, first, 1);
    if (i > n - length) break;
    size_t step = i + 1;
    if (length == 1 || !memcmp(p + 2*(i + 1), from + 2, 2*(length - 1))) {
      memmove(p + 2*i, to, 2*length);
      step = i + length;
      ++count;
    }
    p += 2*step;
    n -= step;
  }
  return count;
}

/* Both buffers include the terminator. INT32_MIN means neither a difference
 * nor a terminator was found within the validated range. */
static inline int32_t luna_utf16_compare_folded(const uint8_t *fold, const uint8_t *a,
                                const uint8_t *b, size_t units)
{
  const uint16_t one = 1;
  const int little_endian = *(const unsigned char *)&one;
  size_t i = 0;
  while (i < units) {
    if (little_endian && units - i >= 4) {
      uint64_t x, y;
      memcpy(&x, a + 2 * i, sizeof x);
      memcpy(&y, b + 2 * i, sizeof y);
      /* Find the first differing or zero unit. A borrow in the zero test
       * can also mark a higher unit, which cannot affect the first one. */
      uint64_t events = (x ^ y) |
        luna_utf16_zero_mask(x);
      if (!events) {
        i += 4;
        continue;
      }
      if (!(uint32_t)events) {
        i += 2;
        events >>= 32;
      }
      i += !(uint16_t)events;
    }
    uint16_t x, y;
    memcpy(&x, a + 2 * i, sizeof x);
    memcpy(&y, b + 2 * i, sizeof y);
    ++i;
    if (x == y) {
      if (!x) return 0;
    } else {
      if ((x | y) > 0x7fu) return (int32_t)x - (int32_t)y;
      const int32_t d = (int32_t)fold[x] - (int32_t)fold[y];
      if (d) return d;
    }
  }
  return INT32_MIN;
}

/* Direct-mapped hints for repeated membership tests. Store only a candidate
 * index, never a guest address or an answer. The caller must check the
 * current bounds, type and string and scan normally on any mismatch. */
enum { LUNA_UTF16_HINTS = 8192 };
struct luna_utf16_hints {
  uint32_t index[LUNA_UTF16_HINTS];
};

static inline uint32_t *luna_utf16_hint(struct luna_utf16_hints *hints, const uint8_t *fold,
                                        uint8_t type, const uint8_t *key, size_t units,
                                        size_t *probe)
{
  uint32_t hash = UINT32_C(2166136261) ^ type;
  size_t i = 0;
  for (; i < units; ++i) {
    uint16_t c = luna_utf16_load(key + 2*i);
    if (!c) break;
    hash = (hash ^ (c < 128 ? fold[c] : c)) * UINT32_C(16777619);
  }
  /* Reuse the hash scan to locate the last unit before the first NUL. */
  *probe = i ? i - 1 : 0;
  return &hints->index[(hash ^ (hash >> 16)) & (LUNA_UTF16_HINTS - 1)];
}

/* Equality searches often compare a key against many names with a common
 * prefix. Probe its final character first, stopping at the first NUL even
 * for a string containing embedded NULs. A shorter candidate can only be
 * checked through its last available unit. Never infer equality from a
 * matching suffix, or reject an unterminated but otherwise equal prefix. */
static inline int luna_utf16_key_mismatch(const uint8_t *fold, const uint8_t *key,
                                          size_t probe, const uint8_t *candidate,
                                          size_t units)
{
  if (!units) return 0;
  const size_t i = probe < units ? probe : units - 1;
  const uint16_t x = luna_utf16_load(key + 2*i);
  const uint16_t y = luna_utf16_load(candidate + 2*i);
  return x != y && ((x | y) > 0x7fu || fold[x] != fold[y]);
}

/* The first code unit is already in a register. Consume at most 'units'
 * more loads, including the terminating NUL. The next character, both
 * intermediate registers and the final comparison are live at loop exit. */
struct luna_utf16_hash_state {
  uint32_t hash, ch, low, high, nzcv;
};

static inline uint32_t luna_hash_word(const uint8_t *table, uint32_t index)
{
  uint32_t word;
  memcpy(&word, table + 4 * index, sizeof word);
  return word;
}

static inline size_t luna_utf16_hash_run(struct luna_utf16_hash_state *s,
                                         const uint8_t *table, const uint8_t *tail,
                                         size_t units)
{
  uint32_t hash = s->hash, c = s->ch;
  uint32_t last = 0, low = 0, high = 0;
  size_t i = 0;
  if (!units) return 0;
  do {
    last = c;
    if (c - 'a' < 26u) c -= 'a' - 'A';
    low = (hash >> 8) ^ luna_hash_word(table, (hash ^ c) & 255u);
    high = luna_hash_word(table, (low ^ (c >> 8)) & 255u);
    hash = (low >> 8) ^ high;
    uint16_t next;
    memcpy(&next, tail + 2*i, sizeof next);
    ++i;
    c = next;
  } while (c && i < units);
  s->hash = hash;
  s->ch = c;
  s->low = low;
  s->high = high;
  /* CMP (uint32_t)(last - 'a'), 26. Neither operand can cause signed overflow. */
  s->nzcv = (last < 'a' + 26u ? 0x80000000u : 0u) |
            (last == 'a' + 26u ? 0x40000000u : 0u) |
            (last - 'a' >= 26u ? 0x20000000u : 0u);
  return i;
}

/* Return -1 to let the guest handle malformed input or allocate a larger buffer. */
static inline int ue_utf8_inline_units(const uint8_t *src, size_t len,
                                       uint16_t *dst, size_t cap)
{
  /* ASCII consumes one byte and one unit. Use fixed-size copies for
   * unaligned inputs and leave the first mixed block to the decoder. */
  size_t o = 0;
  const size_t limit = len < cap ? len : cap;
  while (limit - o >= 8) {
    uint64_t word;
    memcpy(&word, src + o, sizeof word);
    if (word & UINT64_C(0x8080808080808080)) break;
    uint8_t bytes[8];
    memcpy(bytes, &word, sizeof bytes);
    for (size_t j = 0; j < 8; ++j) dst[o + j] = bytes[j];
    o += 8;
  }
  for (size_t i = o; i < len; ) {
    if (o == cap) return -1;
    const uint8_t lead = src[i++];
    if (lead < 0x80u) {
      dst[o++] = lead;
      continue;
    }

    uint32_t cp;
    size_t need;
    if (lead >= 0xc2u && lead <= 0xdfu) {
      cp = lead & 0x1fu;
      need = 1;
    } else if (lead >= 0xe0u && lead <= 0xefu) {
      cp = lead & 0x0fu;
      need = 2;
    } else if (lead >= 0xf0u && lead <= 0xf4u) {
      cp = lead & 0x07u;
      need = 3;
    } else {
      return -1;
    }
    if (need > len - i) return -1;
    for (size_t j = 0; j < need; ++j) {
      const uint8_t c = src[i++];
      if ((c & 0xc0u) != 0x80u) return -1;
      cp = (cp << 6) | (c & 0x3fu);
    }
    if ((need == 2 && cp < 0x800u) || (need == 3 && cp < 0x10000u) ||
        (cp >= 0xd800u && cp <= 0xdfffu) ||
        cp == 0xfffeu || cp == 0xffffu || cp > 0x10ffffu)
      return -1;

    if (cp <= 0xffffu) {
      dst[o++] = (uint16_t)cp;
    } else {
      if (cap - o < 2u) return -1;
      cp -= 0x10000u;
      dst[o++] = (uint16_t)(0xd800u | (cp >> 10));
      dst[o++] = (uint16_t)(0xdc00u | (cp & 0x3ffu));
    }
  }
  return (int)o;
}

static inline int ue_utf16_inline_bytes(const uint8_t *src, size_t len,
                                        uint8_t *dst, size_t cap)
{
  size_t out = 0;
  if (len > cap) return -1;
  while (len - out >= 8) {
    uint16_t units[8];
    uint64_t a, b;
    memcpy(units, src + 2 * out, sizeof units);
    memcpy(&a, units, sizeof a);
    memcpy(&b, units + 4, sizeof b);
    if ((a | b) & UINT64_C(0xff80ff80ff80ff80)) break;
    for (size_t j = 0; j < 8; ++j) dst[out + j] = (uint8_t)units[j];
    out += 8;
  }
  for (size_t i = out; i < len; ++i) {
    uint16_t unit;
    memcpy(&unit, src + i * sizeof unit, sizeof unit);
    if (unit < 0x80u) {
      if (out == cap) return -1;
      dst[out++] = (uint8_t)unit;
      continue;
    }
    uint32_t cp = unit;
    if (cp >= 0xd800u && cp <= 0xdbffu) {
      if (++i == len) return -1;
      memcpy(&unit, src + i * sizeof unit, sizeof unit);
      if (unit < 0xdc00u || unit > 0xdfffu) return -1;
      cp = 0x10000u + ((cp - 0xd800u) << 10) + (unit - 0xdc00u);
    } else if ((cp >= 0xdc00u && cp <= 0xdfffu) || cp >= 0xfffeu) {
      return -1;
    }

    const size_t bytes = cp < 0x800u ? 2u :
                         cp < 0x10000u ? 3u : 4u;
    if (bytes > cap - out) return -1;
    static const uint8_t lead[] = {0, 0, 0xc0u, 0xe0u, 0xf0u};
    for (size_t j = bytes - 1u; j > 0; --j) {
      dst[out + j] = (uint8_t)(0x80u | (cp & 0x3fu));
      cp >>= 6;
    }
    dst[out] = (uint8_t)(lead[bytes] | cp);
    out += bytes;
  }
  return (int)out;
}

#endif

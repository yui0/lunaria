/* SPDX-License-Identifier: MPL-2.0 */
/* Small header-only helpers shared by arm_exec.cpp and the host tests:
 * GL texture bindings, DES-CBC parts, code-hook tables, scanf-style text scanning, UTF-16. */
#ifndef LUNA_UTIL_H
#define LUNA_UTIL_H

#include <ctype.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#ifndef OPENSSL_SUPPRESS_DEPRECATED
#define OPENSSL_SUPPRESS_DEPRECATED
#endif
#include <openssl/des.h>

/* One entry per touched (unit, target), including explicit unbinds. Sorted
 * order keeps texture replay deterministic when external and 2D alias. */
struct luna_gl_binding {
  uint32_t unit, target, texture;
};

struct luna_gl_textures {
  struct luna_gl_binding *items;
  uint32_t count, last;
};

static inline size_t luna_gl_slot(const struct luna_gl_textures *t, uint32_t unit, uint32_t target)
{
  /* Storage, parameter calls and repeated binds reuse the last slot. */
  if (t->count && t->items[t->last].unit == unit && t->items[t->last].target == target)
    return t->last;
  /* The common layout is one 2D texture per consecutive unit. */
  size_t i = unit - 0x84c0u; /* GL_TEXTURE0 */
  if (i < t->count && t->items[i].unit == unit && t->items[i].target == target) return i;
  size_t lo = 0, hi = t->count;
  while (lo < hi) {
    i = lo + (hi - lo) / 2;
    const struct luna_gl_binding *b = &t->items[i];
    if (b->unit == unit && b->target == target) return i;
    if (b->unit < unit || (b->unit == unit && b->target < target)) lo = i + 1;
    else hi = i;
  }
  return lo;
}

static inline uint32_t luna_gl_texture(const struct luna_gl_textures *t, uint32_t unit, uint32_t target)
{
  size_t i = luna_gl_slot(t, unit, target);
  if (i == t->count) return 0;
  const struct luna_gl_binding *b = &t->items[i];
  return b->unit == unit && b->target == target ? b->texture : 0;
}

static inline void luna_gl_bind(struct luna_gl_textures *t, uint32_t unit, uint32_t target, uint32_t texture)
{
  size_t i = luna_gl_slot(t, unit, target);
  if (i == t->count || t->items[i].unit != unit || t->items[i].target != target) {
    /* Entries are never removed. Grow at powers of two, starting at one. */
    if (!(t->count & (t->count - 1u))) {
      if (t->count >= UINT32_MAX / 2) return;
      size_t n = t->count ? 2u * t->count : 1;
      if (n > SIZE_MAX / sizeof *t->items) return;
      void *p = realloc(t->items, n * sizeof *t->items);
      if (!p) return;
      t->items = (struct luna_gl_binding *)p;
    }
    memmove(t->items + i + 1, t->items + i, (t->count - i) * sizeof *t->items);
    t->items[i].unit = unit;
    t->items[i].target = target;
    ++t->count;
  }
  t->last = i;
  t->items[i].texture = texture;
}

/* ---- DES-CBC parallel decryption ---- */
enum { LUNA_DES_MIN_PART = 65536 };

struct luna_des_part {
  const unsigned char *in;
  unsigned char *out;
  DES_key_schedule *key;
  long len;
  DES_cblock iv;
};

static inline void *luna_des_decrypt_part(void *arg)
{
  struct luna_des_part *part = (struct luna_des_part *)arg;
  DES_ncbc_encrypt(part->in, part->out, part->len, part->key, &part->iv, DES_DECRYPT);
  return NULL;
}

/* CBC decryption needs only the preceding ciphertext block at each split.
 * Snapshot all IVs before starting any in-place writes. Only the last part
 * may end on a partial block and its final IV belongs to the caller. */
static inline void luna_des_cbc(const unsigned char *in, unsigned char *out,
                                long len, DES_key_schedule *key, DES_cblock *iv,
                                int enc, int cpus)
{
  enum { MAX_PARTS = 4 };
  const uintptr_t a = (uintptr_t)in, b = (uintptr_t)out;
  if (enc || len < 2 * LUNA_DES_MIN_PART || cpus < 2 ||
      (a != b && (a > b ? a - b : b - a) < (((size_t)len + 7u) & ~(size_t)7u))) {
    DES_ncbc_encrypt(in, out, len, key, iv, enc);
    return;
  }
  int count = cpus < MAX_PARTS ? cpus : MAX_PARTS;
  if (len / LUNA_DES_MIN_PART < count) count = (int)(len / LUNA_DES_MIN_PART);
  const long stride = (len / count) & ~63L;
  struct luna_des_part parts[MAX_PARTS];
  pthread_t threads[MAX_PARTS - 1];
  int started = 0;
  for (int i = 0; i < count; ++i) {
    const long offset = i * stride;
    parts[i].in = in + offset;
    parts[i].out = out + offset;
    parts[i].key = key;
    parts[i].len = i + 1 == count ? len - offset : stride;
    memcpy(parts[i].iv, i ? in + offset - 8 : *iv, 8);
  }
  while (started < count - 1 &&
         !pthread_create(&threads[started], NULL, luna_des_decrypt_part, &parts[started]))
    ++started;
  for (int i = started; i < count; ++i) luna_des_decrypt_part(&parts[i]);
  for (int i = 0; i < started; ++i) pthread_join(threads[i], NULL);
  memcpy(*iv, parts[count - 1].iv, 8);
}

/* ---- Code-hook index and multimap tables ---- */
/* A64 instruction addresses are four-byte aligned. Mix the instruction
 * number so functions with the same page offset use different slots. */
enum { LUNA_HOOK_BITS = 10, LUNA_HOOK_SLOTS = 1u << LUNA_HOOK_BITS };

struct luna_hook_index {
  uint64_t entries[LUNA_HOOK_SLOTS];
};

static inline unsigned luna_hook_bucket(uint32_t pc)
{
  return ((pc >> 2) * UINT32_C(0x9e3779b1)) >> (32 - LUNA_HOOK_BITS);
}

/* Entries are never removed. The first empty slot ends a lookup, even
 * when another thread is registering a newly loaded library. */
static inline uint32_t luna_hook_lookup(const struct luna_hook_index *index, uint32_t pc)
{
  unsigned slot = luna_hook_bucket(pc);
  for (unsigned n = 0; n < LUNA_HOOK_SLOTS; ++n) {
    uint64_t entry = __atomic_load_n(&index->entries[slot], __ATOMIC_ACQUIRE);
    if (!entry) return 0;
    if ((uint32_t)entry == pc) return (uint32_t)(entry >> 32);
    slot = (slot + 1) & (LUNA_HOOK_SLOTS - 1);
  }
  return 0;
}

/* Publish the address and handler together, after the site's metadata.
 * Aliases keep the handler installed by the first definition. */
static inline int luna_hook_insert(struct luna_hook_index *index, uint32_t pc, uint32_t handler)
{
  if (!pc || !handler) return 0;
  const uint64_t entry = ((uint64_t)handler << 32) | pc;
  unsigned slot = luna_hook_bucket(pc);
  for (unsigned n = 0; n < LUNA_HOOK_SLOTS; ++n) {
    uint64_t prev = 0;
    if (__atomic_compare_exchange_n(&index->entries[slot], &prev, entry, 0,
                                    __ATOMIC_RELEASE, __ATOMIC_RELAXED)) return 1;
    if ((uint32_t)prev == pc) return 0;
    slot = (slot + 1) & (LUNA_HOOK_SLOTS - 1);
  }
  return 0;
}

/* Each sparse map entry has a four-byte key, value, next index and bucket.
 * Stage one batch before writing guest memory. A full batch leaves the
 * first unvisited node for the next iteration or guest array growth. */
static inline int luna_chain_collect(const uint8_t *nodes, uint32_t count,
                                     uint32_t *cursor, uint32_t key,
                                     uint32_t *values, int room)
{
  uint32_t node = *cursor;
  int used = 0;
  for (uint32_t visited = 0; node != UINT32_MAX && used < room; ++visited) {
    if (node >= count || visited >= count) return -1;
    const uint8_t *entry = nodes + (size_t)node * 16;
    uint32_t k;
    memcpy(&k, entry, 4);
    if (k == key) memcpy(values + used++, entry + 4, 4);
    memcpy(&node, entry + 8, 4);
  }
  *cursor = node;
  return used;
}

/* ---- Narrow scanf conversions ---- */
/* Narrow scanf conversions. Return the matched input span, excluding any
 * skipped whitespace. Leave the format cursor on the final conversion byte. */
static inline size_t luna_scan_bytes(const char **input, const char **format, size_t width)
{
  const char *s = *input, *p = *format;
  size_t n = 0;
  if (*p == 'c') {
    if (!width) width = 1;
    while (n < width && s[n]) ++n;
    return n;
  }
  if (!width) width = SIZE_MAX;
  if (*p == 's') {
    while (isspace((unsigned char)*s)) ++s;
    *input = s;
    while (n < width && s[n] && !isspace((unsigned char)s[n])) ++n;
    return n;
  }
  if (*p != '[') return 0;
  ++p;
  const int invert = *p == '^';
  if (invert) ++p;
  unsigned char set[256] = {0};
  /* A closing bracket at the start of the set denotes itself. */
  if (!*p) return 0;
  unsigned prev = (unsigned char)*p++;
  set[prev] = 1;
  while (*p && *p != ']') {
    unsigned c = (unsigned char)*p++;
    if (c == '-' && *p && *p != ']' && (unsigned char)*p > prev) {
      c = (unsigned char)*p++;
      memset(set + prev, 1, c - prev + 1);
    } else {
      set[c] = 1;
    }
    prev = c;
  }
  if (!*p) return 0;
  *format = p;
  while (n < width && s[n] && set[(unsigned char)s[n]] != invert) ++n;
  return n;
}

struct CsvField {
  uint8_t *p;
  const uint8_t *span;
  uint8_t *long_data;
  size_t n, cap;
};

/* Borrow the first run. Only decoded fields with gaps need scratch space.
 * Runs are disjoint parts of one input buffer, so their sum fits size_t. */
static inline int luna_csv_run(struct CsvField *f, const uint8_t *src, size_t n)
{
  if (!n) return 1;
  if (!f->n) {
    f->span = src;
    f->n = n;
    return 1;
  }
  size_t need = f->n + n;
  if (need > f->cap) {
    size_t cap = need < 32 ? 32 : need;
    if (f->cap <= SIZE_MAX / 2 && cap < f->cap * 2) cap = f->cap * 2;
    uint8_t *p = (uint8_t *)realloc(f->p, cap);
    if (!p) return 0;
    f->p = p;
    f->cap = cap;
  }
  if (f->span) {
    memcpy(f->p, f->span, f->n);
    f->span = NULL;
  }
  memcpy(f->p + f->n, src, n);
  f->n = need;
  return 1;
}

/* UxCsv drops CR even in quoted fields. A doubled quote contributes its
 * second byte to the next run. Leave the guest cursor untouched on error. */
static inline int luna_csv_field(struct CsvField *f, const uint8_t *src,
                                 size_t size, size_t *pos)
{
  size_t i = *pos;
  if (i >= size) return 0;
  const int quoted = src[i] == '"';
  if (!quoted) {
    const size_t first = i;
    uint8_t ch;
    do {
      ch = src[i++];
    } while (ch != ',' && ch != '\n' && ch != '\r' && i < size);
    f->span = src + first;
    f->n = i - first - (ch == ',' || ch == '\n' || ch == '\r');
    if (ch != '\r' || i == size || src[i] == '\n') {
      *pos = i + (ch == '\r' && i < size);
      return 1;
    }
  } else {
    ++i;
    f->n = 0;
    f->span = NULL;
  }
  size_t start = i;
  for (;;) {
    if (quoted) {
      while (i < size && src[i] != '"' && src[i] != '\r') ++i;
    } else {
      while (i < size && src[i] != ',' && src[i] != '\n' && src[i] != '\r') ++i;
    }
    if (!luna_csv_run(f, src + start, i - start)) return 0;
    if (i == size) {
      if (quoted) return 0;
      break;
    }
    if (src[i++] == '\r') {
      start = i;
      continue;
    }
    if (!quoted || i == size) break;
    if (src[i] == '"') {
      start = i++;
      continue;
    }
    if (src[i] == '\r') ++i;
    if (i == size || (src[i] != ',' && src[i] != '\n')) return 0;
    ++i;
    break;
  }
  *pos = i;
  return 1;
}

/* ---- UTF-16 comparison and hashing ---- */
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

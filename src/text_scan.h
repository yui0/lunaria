#ifndef LUNA_TEXT_SCAN_H
#define LUNA_TEXT_SCAN_H

#include <ctype.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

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

#endif

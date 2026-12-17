/*
 * Copyright © 2026 Yuichiro Nakada / Project Lunaria
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

/*
 * Unicode normalization (UAX #15) and IDNA2003 (RFC 3490-3492).
 * * Unicode tables are compiled into this file; no external Unicode library.
 */
#include "luna_unicode.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <limits.h>
#include "unicode/character_data.h"
#include "unicode/numeric_data.h"
#include "unicode/bidi_data.h"
#define COUNT(a) (sizeof(a)/sizeof((a)[0]))
int luna_uc_directionality(int32_t cp)
{
  if (cp < 0 || cp > 0x10ffff) return -1;
  size_t lo=0,hi=COUNT(uc_bidi_ranges);
  while(lo<hi) {
    size_t m=lo+(hi-lo)/2;
    if(uc_bidi_ranges[m].last<(uint32_t)cp) lo=m+1;
    else hi=m;
  }
  return lo<COUNT(uc_bidi_ranges) && uc_bidi_ranges[lo].first<=(uint32_t)cp
         ? uc_bidi_ranges[lo].direction : -1;
}

static const struct uc_range *property(int32_t cp)
{
  size_t lo = 0, hi = COUNT(uc_ranges);
  if (cp < 0 || cp > 0x10ffff)
    return NULL;
  if (cp < 128) return uc_ascii + cp;
  while (lo < hi) {
    size_t m = lo + (hi - lo) / 2;
    if (uc_ranges[m].last < (uint32_t)cp)
      lo = m + 1;
    else
      hi = m;
  }
  return lo < COUNT(uc_ranges) && uc_ranges[lo].first <= (uint32_t)cp ? uc_ranges + lo : NULL;
}
int32_t luna_uc_numeric_value(int32_t cp)
{
  if (cp >= '0' && cp <= '9') return cp - '0';
  if (cp >= 'A' && cp <= 'Z') return cp - 'A' + 10;
  if (cp >= 'a' && cp <= 'z') return cp - 'a' + 10;
  if (cp >= 0xff21 && cp <= 0xff3a) return cp - 0xff21 + 10;
  if (cp >= 0xff41 && cp <= 0xff5a) return cp - 0xff41 + 10;
  if (cp < 0 || cp > 0x10ffff) return -1;
  size_t lo = 0, hi = COUNT(uc_numeric_values);
  while (lo < hi) {
    size_t mid = lo + (hi - lo) / 2;
    if (uc_numeric_values[mid].cp < (uint32_t)cp) lo = mid + 1;
    else hi = mid;
  }
  return lo < COUNT(uc_numeric_values) && uc_numeric_values[lo].cp == (uint32_t)cp
         ? uc_numeric_values[lo].value : -1;
}

int luna_uc_type(int32_t cp)
{
  const struct uc_range *r = property(cp);
  return r ? r->category : 0;
}
static int combining(uint32_t cp)
{
  if (cp < 0x300) return 0;  /* First combining mark is U+0300. */
  const struct uc_range *r = property((int32_t)cp);
  return r ? r->ccc : 0;
}
static int32_t change_case(int32_t cp, bool upper)
{
  if (cp >= 0 && cp < 128)
    return upper ? (cp >= 'a' && cp <= 'z' ? cp - 32 : cp) : (cp >= 'A' && cp <= 'Z' ? cp + 32 : cp);
  size_t lo = 0, hi = COUNT(uc_cases);
  while (lo < hi) {
    size_t m = lo + (hi - lo) / 2;
    if (uc_cases[m].cp < (uint32_t)cp)
      lo = m + 1;
    else
      hi = m;
  }
  return lo < COUNT(uc_cases) && uc_cases[lo].cp == (uint32_t)cp ? (int32_t)(upper ? uc_cases[lo].upper : uc_cases[lo].lower) : cp;
}
int32_t luna_uc_upper(int32_t cp)
{
  return change_case(cp, true);
}
int32_t luna_uc_lower(int32_t cp)
{
  return change_case(cp, false);
}
int32_t luna_uc_title(int32_t cp)
{
  if ((uint32_t)cp >= uc_title_cases[0].cp &&
      (uint32_t)cp <= uc_title_cases[COUNT(uc_title_cases) - 1].cp) {
    size_t lo = 0, hi = COUNT(uc_title_cases);
    while (lo < hi) {
      size_t mid = lo + (hi - lo) / 2;
      if (uc_title_cases[mid].cp < (uint32_t)cp)
        lo = mid + 1;
      else
        hi = mid;
    }
    if (lo < COUNT(uc_title_cases) && uc_title_cases[lo].cp == (uint32_t)cp)
      return (int32_t)uc_title_cases[lo].title;
  }
  return luna_uc_upper(cp);
}

static uint32_t case_next(const uint16_t *text, size_t length, size_t *at)
{
  uint32_t cp = text[(*at)++];
  if (cp >= 0xd800 && cp <= 0xdbff && *at < length &&
      text[*at] >= 0xdc00 && text[*at] <= 0xdfff)
    cp = 0x10000 + ((cp - 0xd800) << 10) + (text[(*at)++] - 0xdc00);
  return cp;
}

enum {
  UC_CASED = (1u << LUNA_UC_LOWERCASE) | (1u << LUNA_UC_UPPERCASE),
  UC_CASE_IGNORABLE = 1u << 4,
  UC_TITLECASE_LETTER = 3,
};

static bool case_is_cased(const struct uc_range *r)
{
  return r && ((r->flags & UC_CASED) || r->category == UC_TITLECASE_LETTER);
}

static bool case_followed_by_cased(const uint16_t *text, size_t length, size_t at)
{
  while (at < length) {
    const struct uc_range *r = property((int32_t)case_next(text, length, &at));
    if (!r || !(r->flags & UC_CASE_IGNORABLE)) return case_is_cased(r);
  }
  return false;
}

/* The next class-230 mark before a starter, for More_Above and Before_Dot. */
static uint32_t case_above_mark(const uint16_t *text, size_t length, size_t at)
{
  while (at < length) {
    uint32_t cp = case_next(text, length, &at);
    int ccc = combining(cp);
    if (!ccc) break;
    if (ccc == 230) return cp;
  }
  return 0;
}

uint16_t *luna_uc_lower_utf16(const uint16_t *text, size_t length, const char *locale, size_t *size)
{
  if (length > SIZE_MAX / sizeof(uint16_t) / 3u) return NULL;
  size_t lang = locale ? strcspn(locale, "-_") : 0;
  bool turkic = lang == 2 && (!strncmp(locale, "tr", 2) || !strncmp(locale, "az", 2));
  bool lithuanian = lang == 2 && !strncmp(locale, "lt", 2);
  /* Only final sigma needs preceding case context. Dotted I expands
   * outside Turkic locales, and Lithuanian accents can add two units. */
  bool sigma = false, ascii = true;
  size_t capacity = length;
  for (size_t i = 0; i < length; ++i) {
    ascii &= text[i] < 128;
    sigma |= text[i] == 0x03a3;
    if (!turkic && text[i] == 0x0130) ++capacity;
    if (lithuanian) {
      switch (text[i]) {
      case 'I': case 'J': case 0x012e: ++capacity; break;
      case 0x00cc: case 0x00cd: case 0x0128: capacity += 2; break;
      }
    }
  }
  uint16_t *result = malloc((capacity ? capacity : 1) * sizeof *result);
  if (!result) return NULL;
  if (ascii && !turkic) {
    for (size_t i = 0; i < length; ++i) {
      uint16_t c = text[i];
      result[i] = c >= 'A' && c <= 'Z' ? c + 32 : c;
    }
    *size = length;
    return result;
  }
  bool after_cased = false, after_i = false;
  size_t out = 0;
  for (size_t at = 0; at < length;) {
    uint32_t cp = case_next(text, length, &at);
    uint32_t lower = (uint32_t)luna_uc_lower((int32_t)cp);
    /* Unicode SpecialCasing supplies the expansion of dotted I and the
       context-sensitive mappings for Greek, Turkic and Lithuanian. */
    if (cp == 0x03a3 && after_cased && !case_followed_by_cased(text, length, at)) {
      lower = 0x03c2;
    } else if (cp == 0x0130 && !turkic) {
      result[out++] = 'i';
      lower = 0x0307;
    } else if (turkic && cp == 'I' && case_above_mark(text, length, at) != 0x0307) {
      lower = 0x0131;
    } else if (lithuanian) {
      if ((cp == 'I' || cp == 'J' || cp == 0x012e) && case_above_mark(text, length, at)) {
        result[out++] = (uint16_t)lower;
        lower = 0x0307;
      } else if (cp == 0x00cc || cp == 0x00cd || cp == 0x0128) {
        result[out++] = 'i';
        result[out++] = 0x0307;
        lower = cp == 0x00cc ? 0x0300 : cp == 0x00cd ? 0x0301 : 0x0303;
      }
    }
    if (!(turkic && cp == 0x0307 && after_i)) {
      if (lower > 0xffff) {
        result[out++] = (uint16_t)(0xd800 + ((lower - 0x10000) >> 10));
        lower = 0xdc00 + ((lower - 0x10000) & 0x3ff);
      }
      result[out++] = (uint16_t)lower;
    }
    if (!sigma && !turkic) continue;
    const struct uc_range *r = property((int32_t)cp);
    if (!r || !(r->flags & UC_CASE_IGNORABLE)) after_cased = case_is_cased(r);
    if (turkic) {
      int ccc = r ? r->ccc : 0;
      if (!ccc || ccc == 230) after_i = cp == 'I';
    }
  }
  *size = out;
  return result;
}

struct uc_subtag {
  const char *text;
  size_t size;
  bool alpha, numeric, alnum;
};

static unsigned char tag_lower(unsigned char c)
{
  return c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c;
}

static struct uc_subtag tag_scan(const char *text)
{
  struct uc_subtag sub = { .text = text, .alpha = true, .numeric = true, .alnum = true };
  for (const char *p = text; *p && *p != '-'; ++p) {
    unsigned char c = tag_lower((unsigned char)*p);
    const bool alpha = c >= 'a' && c <= 'z';
    const bool numeric = c >= '0' && c <= '9';
    sub.alpha &= alpha;
    sub.numeric &= numeric;
    sub.alnum &= alpha || numeric;
    ++sub.size;
  }
  return sub;
}

static struct uc_subtag tag_next(struct uc_subtag sub)
{
  const char *end = sub.text + sub.size;
  return tag_scan(*end == '-' ? end + 1 : end);
}

static size_t tag_write(char *dest, size_t pos, struct uc_subtag sub, bool upper,
                        bool title)
{
  if (pos) dest[pos++] = '-';
  for (size_t i = 0; i < sub.size; ++i) {
    const unsigned char c = tag_lower((unsigned char)sub.text[i]);
    dest[pos++] = (upper || (title && i == 0)) && c >= 'a' && c <= 'z'
                  ? (char)(c - ('a' - 'A')) : (char)c;
  }
  return pos;
}

/* Extension keys sort as digits then letters. Private use always comes last.
 * Keep only the first span for each key, and only allocate this stack frame
 * for tags with extensions. */
static const char *tag_extensions(char *dest, size_t *pos, struct uc_subtag sub)
{
  enum { PRIVATE_INDEX = 36 };
  struct { const char *text; size_t size; } spans[PRIVATE_INDEX + 1] = {0};
  while (sub.size == 1 && sub.alnum) {
    const char *start = sub.text;
    unsigned key = tag_lower((unsigned char)*start);
    bool private_use = key == 'x';
    if (!private_use && !*pos) return start;
    unsigned index = private_use ? PRIVATE_INDEX : key <= '9' ? key - '0' : key - 'a' + 10;
    const char *finish = start;
    sub = tag_next(sub);
    while (sub.size >= (private_use ? 1u : 2u) && sub.size <= 8 && sub.alnum) {
      finish = sub.text + sub.size;
      sub = tag_next(sub);
    }
    if (finish == start) return start;
    if (!spans[index].text) {
      spans[index].text = start;
      spans[index].size = (size_t)(finish - start);
    }
  }
  for (unsigned i = 0; i <= PRIVATE_INDEX; ++i) {
    if (!spans[i].text) continue;
    if (i == PRIVATE_INDEX && *pos == 3 && !memcmp(dest, "und", 3)) *pos = 0;
    struct uc_subtag part = { .text = spans[i].text, .size = spans[i].size };
    *pos = tag_write(dest, *pos, part, false, false);
  }
  return sub.text;
}

char *luna_uc_language_tag(const char *tag, size_t *error)
{
  /* Legacy BCP 47 tags and the fallbacks Android ICU uses for the ones
   * without a replacement. Try the longest legacy tag first. */
  static const struct { const char *tag, *preferred; } legacy[] = {
    {"zh-min-nan", "nan"}, {"art-lojban", "jbo"}, {"cel-gaulish", "xtg"},
    {"en-gb-oed", "en-GB-x-oed"}, {"i-ami", "ami"}, {"i-bnn", "bnn"},
    {"i-default", "en-x-i-default"}, {"i-enochian", "und-x-i-enochian"},
    {"i-hak", "hak"}, {"i-klingon", "tlh"}, {"i-lux", "lb"},
    {"i-mingo", "see-x-i-mingo"}, {"i-navajo", "nv"}, {"i-pwn", "pwn"},
    {"i-tao", "tao"}, {"i-tay", "tay"}, {"i-tsu", "tsu"}, {"no-bok", "nb"},
    {"no-nyn", "nn"}, {"sgn-be-fr", "sfb"}, {"sgn-be-nl", "vgt"},
    {"sgn-ch-de", "sgg"}, {"zh-guoyu", "cmn"}, {"zh-hakka", "hak"},
    {"zh-min", "nan-x-zh-min"}, {"zh-xiang", "hsn"},
  };
  *error = SIZE_MAX;
  if (!*tag) return strdup("und");
  size_t len = strlen(tag);
  const char *input = tag;
  char *expanded = NULL;
  unsigned char initial = tag_lower((unsigned char)*tag);
  for (size_t i = 0; len >= 5 && i < COUNT(legacy); ++i) {
    if (legacy[i].tag[0] != initial) continue;
    size_t n = strlen(legacy[i].tag);
    if (len < n || (tag[n] && tag[n] != '-') ||
        strncasecmp(tag, legacy[i].tag, n)) continue;
    size_t prefix = strlen(legacy[i].preferred);
    if (len - n >= SIZE_MAX - prefix) return NULL;
    expanded = malloc((len - n) + prefix + 1);
    if (!expanded) return NULL;
    memcpy(expanded, legacy[i].preferred, prefix);
    memcpy(expanded + prefix, tag + n, len - n + 1);
    len = len - n + prefix;
    input = expanded;
    break;
  }
  char *canonical = malloc(len + 1);
  if (!canonical) {
    free(expanded);
    return NULL;
  }
  struct uc_subtag sub = tag_scan(input);
  size_t pos = 0;
  if (sub.alpha && sub.size >= 2 && sub.size <= 8) {
    struct uc_subtag language = sub;
    sub = tag_next(sub);
    if (language.size <= 3) {
      for (unsigned i = 0; i < 3 && sub.alpha && sub.size == 3; ++i) {
        if (!i) language = sub;
        sub = tag_next(sub);
      }
    }
    if (language.size == 2) {
      if (!strncasecmp(language.text, "iw", 2)) language.text = "he";
      else if (!strncasecmp(language.text, "in", 2)) language.text = "id";
      else if (!strncasecmp(language.text, "ji", 2)) language.text = "yi";
    }
    pos = tag_write(canonical, pos, language, false, false);
    if (sub.alpha && sub.size == 4) {
      pos = tag_write(canonical, pos, sub, false, true);
      sub = tag_next(sub);
    }
    if ((sub.alpha && sub.size == 2) || (sub.numeric && sub.size == 3)) {
      pos = tag_write(canonical, pos, sub, true, false);
      sub = tag_next(sub);
    }
    const size_t variants = pos;
    while (sub.alnum && sub.size <= 8 &&
           (sub.size >= 5 || (sub.size == 4 && sub.text[0] >= '0' && sub.text[0] <= '9'))) {
      bool duplicate = false;
      for (size_t at = variants; at < pos;) {
        size_t next = at + 1;
        while (next < pos && canonical[next] != '-') ++next;
        if (next - at - 1 == sub.size &&
            !strncasecmp(canonical + at + 1, sub.text, sub.size)) {
          duplicate = true;
          break;
        }
        at = next;
      }
      if (!duplicate) pos = tag_write(canonical, pos, sub, false, false);
      sub = tag_next(sub);
    }
  }
  const char *rest = sub.text;
  if (sub.size == 1 && sub.alnum)
    rest = tag_extensions(canonical, &pos, sub);
  if (*rest || input[len - 1] == '-') {
    *error = expanded ? 0 : (size_t)(rest - input);
    free(canonical);
    canonical = NULL;
  } else {
    canonical[pos] = 0;
  }
  free(expanded);
  return canonical;
}

bool luna_uc_property(int32_t cp, int p)
{
  const struct uc_range *r = property(cp);
  return p == LUNA_UC_ALNUM ? (luna_uc_property(cp, LUNA_UC_ALPHABETIC) || luna_uc_digit(cp)) : r && p >= 0 && p < 4 && (r->flags & (1u << p));
}
bool luna_uc_uppercase(int32_t cp)
{
  return luna_uc_type(cp) == 1;
}
bool luna_uc_lowercase(int32_t cp)
{
  return luna_uc_type(cp) == 2;
}
bool luna_uc_digit(int32_t cp)
{
  return luna_uc_type(cp) == 9;
}
bool luna_uc_alpha(int32_t cp)
{
  int t = luna_uc_type(cp);
  return t >= 1 && t <= 5;
}
bool luna_uc_alnum(int32_t cp)
{
  return luna_uc_alpha(cp) || luna_uc_digit(cp);
}
bool luna_uc_defined(int32_t cp)
{
  return luna_uc_type(cp) != 0;
}
bool luna_uc_spacechar(int32_t cp)
{
  int t = luna_uc_type(cp);
  return t >= 12 && t <= 14;
}
bool luna_uc_space(int32_t cp)
{
  return luna_uc_spacechar(cp) || (cp >= 9 && cp <= 13) || cp == 0x85;
}
bool luna_uc_whitespace(int32_t cp)
{
  return (luna_uc_spacechar(cp) && cp != 0xa0 && cp != 0x2007 && cp != 0x202f) || (cp >= 9 && cp <= 13) || (cp >= 0x1c && cp <= 0x1f);
}
bool luna_uc_blank(int32_t cp)
{
  return cp == 9 || luna_uc_type(cp) == 12;
}
bool luna_uc_control(int32_t cp)
{
  int t = luna_uc_type(cp);
  return t == 15 || t == 16 || t == 13 || t == 14;
}
bool luna_uc_graph(int32_t cp)
{
  int t = luna_uc_type(cp);
  return t && !(t >= 12 && t <= 16) && t != 18;
}
bool luna_uc_print(int32_t cp)
{
  int t = luna_uc_type(cp);
  return t && t != 15 && t != 16 && t != 18;
}
bool luna_uc_punct(int32_t cp)
{
  int t = luna_uc_type(cp);
  return (t >= 19 && t <= 23) || t == 28 || t == 29;
}
bool luna_uc_xdigit(int32_t cp)
{
  return luna_uc_digit(cp) || (cp >= 'a' && cp <= 'f') || (cp >= 'A' && cp <= 'F')||(cp>=0xff21 && cp <= 0xff26) || (cp >= 0xff41 && cp <= 0xff46);
}
struct points {
  uint32_t *p;
  size_t n, cap;
};
static bool push(struct points *v, uint32_t cp)
{
  if (v->n == v->cap) {
    size_t cap = v->cap ? v->cap * 2 : 32;
    if (cap < v->cap || cap > SIZE_MAX / sizeof(*v->p))
      return false;
    void *p = realloc(v->p, cap * sizeof(*v->p));
    if (!p)
      return false;
    v->p = p;
    v->cap = cap;
  }
  v->p[v->n++] = cp;
  return true;
}
/* Each scalar occupies four bytes and emits at most four UTF-8 bytes.
 * Consume the array in place without overwriting the next scalar. */
static char *take_utf8(struct points *v)
{
  char *s = (char *)v->p;
  size_t w = 0;
  for (size_t i = 0; i < v->n; i++) {
    uint32_t cp = v->p[i];
    if (cp < 0x80)
      s[w++] = (char)cp;
    else if (cp < 0x800) {
      s[w++] = (char)(0xc0 | (cp >> 6));
      s[w++] = (char)(0x80 | (cp & 63));
    } else if (cp < 0x10000) {
      s[w++] = (char)(0xe0 | (cp >> 12));
      s[w++] = (char)(0x80 | ((cp >> 6) & 63));
      s[w++] = (char)(0x80 | (cp & 63));
    } else {
      s[w++] = (char)(0xf0 | (cp >> 18));
      s[w++] = (char)(0x80 | ((cp >> 12) & 63));
      s[w++] = (char)(0x80 | ((cp >> 6) & 63));
      s[w++] = (char)(0x80 | (cp & 63));
    }
  }
  *v = (struct points){0};
  char *result = realloc(s, w + 1);
  if (result) result[w] = 0;
  else free(s);
  return result;
}
static unsigned prep_flags(uint32_t cp)
{
  size_t lo = 0, hi = COUNT(prep_ranges);
  while (lo < hi) {
    size_t m = lo + (hi - lo) / 2;
    if (prep_ranges[m].last < cp)
      lo = m + 1;
    else
      hi = m;
  }
  return lo < COUNT(prep_ranges) && prep_ranges[lo].first <= cp ? prep_ranges[lo].flags : 0;
}
static bool decompose(struct points *v, uint32_t cp, bool compat, bool legacy)
{
  if (cp < 128) return push(v, cp);
  if (legacy) {
    if (prep_flags(cp) & 1)
      return push(v, cp);
    static const struct {
      uint32_t cp, old;
    } corrections[] = {
      {0x2f868, 0x2136a}, {0x2f874, 0x5f33}, {0x2f91f, 0x43ab},
      {0x2f95f, 0x7aae}, {0x2f9bf, 0x4d57},
    };
    for (size_t i = 0; i < COUNT(corrections); i++)
      if (cp == corrections[i].cp)
        return push(v, corrections[i].old);
  }
  if (cp >= 0xac00 && cp < 0xd7a4) {
    uint32_t s = cp - 0xac00;
    return push(v, 0x1100+s / 588) && push(v, 0x1161+(s % 588) / 28) && (!(s % 28) || push(v, 0x11a7+s % 28));
  }
  size_t lo = 0, hi = COUNT(uc_decomps);
  while (lo < hi) {
    size_t m = lo + (hi - lo) / 2;
    if (uc_decomps[m].cp < cp)
      lo = m + 1;
    else
      hi = m;
  }
  if (lo < COUNT(uc_decomps) && uc_decomps[lo].cp == cp && (compat || !uc_decomps[lo].compat)) {
    const struct uc_decomp *d = uc_decomps + lo;
    for (unsigned i = 0; i < d->length; i++)
      if (!decompose(v, uc_decomp_data[d->offset + i], compat, legacy))
        return false;
    return true;
  }
  return push(v, cp);
}
static int32_t next_utf8(const char **cursor)
{
  const unsigned char *p = (const unsigned char *)*cursor;
  uint32_t cp = *p++;
  unsigned n = 0;
  uint32_t min = 0;
  if (cp >= 0xc2 && cp <= 0xdf) {
    cp &= 31;
    n = 1;
    min = 0x80;
  } else if (cp >= 0xe0 && cp <= 0xef) {
    cp &= 15;
    n = 2;
    min = 0x800;
  } else if (cp >= 0xf0 && cp <= 0xf4) {
    cp &= 7;
    n = 3;
    min = 0x10000;
  } else if (cp >= 0x80)
    return -1;
  for (unsigned k = 0; k < n; k++) {
    if ((*p & 0xc0) != 0x80)
      return -1;
    cp = (cp << 6) | (*p++ & 63);
  }
  /* WTF-8 lone surrogates are preserved for Java strings. */
  if (cp < min || cp > 0x10ffff) return -1;
  *cursor = (const char *)p;
  return (int32_t)cp;
}

int32_t luna_uc_compose(int32_t a, int32_t b)
{
  if (a >= 0x1100 && a < 0x1113 && b >= 0x1161 && b < 0x1176)
    return 0xac00+(a - 0x1100) * 588 + (b - 0x1161) * 28;
  if (a >= 0xac00 && a < 0xd7a4 && (a - 0xac00) % 28 == 0 && b > 0x11a7 && b < 0x11c3)
    return a + b - 0x11a7;
  size_t lo = 0, hi = COUNT(uc_pairs);
  while (lo < hi) {
    size_t m = lo + (hi - lo) / 2;
    const struct uc_pair *p = uc_pairs + m;
    if (p->first < (uint32_t)a || (p->first == (uint32_t)a && p->second < (uint32_t)b))
      lo = m + 1;
    else
      hi = m;
  }
  return lo < COUNT(uc_pairs) && uc_pairs[lo].first == (uint32_t)a && uc_pairs[lo].second == (uint32_t)b ? (int32_t)uc_pairs[lo].composed : -1;
}
static void order_and_compose(struct points *v, bool compose)
{
  for (size_t i = 1; i < v->n; i++) {
    int c = combining(v->p[i]);
    if (!c)
      continue;
    uint32_t cp = v->p[i];
    size_t j = i;
    while (j && combining(v->p[j - 1]) > c) {
      v->p[j] = v->p[j - 1];
      j--;
    }
    v->p[j] = cp;
  }
  if (compose) {
    size_t w = 0, start = 0;
    int last = 0;
    for (size_t i = 0; i < v->n; i++) {
      uint32_t cp = v->p[i];
      int c = combining(cp);
      /* No composition pair has a second scalar below U+0300. */
      int32_t composed = w && cp >= 0x300 && (!last || last < c)
                         ? luna_uc_compose((int32_t)v->p[start], (int32_t)cp) : -1;
      if (composed >= 0)
        v->p[start] = (uint32_t)composed;
      else {
        if (!c)
          start = w;
        v->p[w++] = cp;
        last = c;
      }
    }
    v->n = w;
  }
}

char *luna_unicode_normalize(const char *s, int form)
{
  if (!s || form < 0 || form > 3) return NULL;
  const unsigned char *p = (const unsigned char *)s;
  while (*p && *p < 128) ++p;
  if (!*p) return strdup(s);
  struct points v = {0};
  while (*s) {
    int32_t cp = next_utf8(&s);
    if (cp < 0 || !decompose(&v, cp, form >= 2, false)) {
      free(v.p);
      return NULL;
    }
  }
  order_and_compose(&v, form == 1 || form == 3);
  return take_utf8(&v);
}
static bool nameprep(struct points *v, unsigned flags)
{
  struct points d = {0};
  for (size_t i = 0; i < v->n; i++) {
    uint32_t cp = v->p[i];
    size_t lo = 0, hi = COUNT(prep_maps);
    while (lo < hi) {
      size_t m = lo + (hi - lo) / 2;
      if (prep_maps[m].cp < cp)
        lo = m + 1;
      else
        hi = m;
    }
    if (lo < COUNT(prep_maps) && prep_maps[lo].cp == cp) {
      const struct prep_map *m = prep_maps + lo;
      for (unsigned k = 0; k < m->length; k++)
        if (!decompose(&d, prep_data[m->offset + k], true, true))
          goto fail;
    } else if (!decompose(&d, cp, true, true))
      goto fail;
  }
  if (!d.n) goto fail;
  order_and_compose(&d, true);
  bool randal = false, left = false;
  for (size_t i = 0; i < d.n; i++) {
    unsigned f = prep_flags(d.p[i]);
    if ((f & 2) || ((f & 1) && !(flags & 1)))
      goto fail;
    randal |= !!(f & 4);
    left |= !!(f & 8);
  }
  if (randal && (left || !(prep_flags(d.p[0]) & 4) || !(prep_flags(d.p[d.n - 1]) & 4)))
    goto fail;
  free(v->p);
  *v = d;
  return true;
fail:
  free(d.p);
  return false;
}
static unsigned adapt(uint64_t delta, unsigned count, bool first)
{
  delta = first ? delta / 700 : delta / 2;
  delta += delta / count;
  unsigned k = 0;
  while (delta > 455) {
    delta /= 35;
    k += 36;
  }
  return k + (unsigned)(36 * delta / (delta + 38));
}
static char digit(unsigned d)
{
  return (char)(d < 26 ? 'a' + d : '0' + d - 26);
}
static int undigit(unsigned c)
{
  return c >= 'a' && c <= 'z' ? (int)(c - 'a') : c >= 'A' && c <= 'Z' ? (int)(c - 'A') : c >= '0' && c <= '9' ? (int)(c - '0' + 26) : -1;
}
static char *puny_encode(const struct points *v)
{
  char out[64];
  size_t w = 4;
  memcpy(out, "xn--", 4);
  unsigned basic = 0;
  for (size_t i = 0; i < v->n; i++)
    if (v->p[i] < 128) {
      if (w == 63)
        return NULL;
      out[w++] = (char)v->p[i];
      basic++;
    }
  unsigned h = basic, bias = 72;
  uint64_t n = 128, delta = 0;
  if (basic) {
    if (w == 63)
      return NULL;
    out[w++] = '-';
  }
  while (h < v->n) {
    uint64_t m = UINT32_MAX;
    for (size_t i = 0; i < v->n; i++)
      if (v->p[i] >= n && v->p[i] < m)
        m = v->p[i];
    delta += (m - n) * (h + 1);
    if (delta > UINT32_MAX)
      return NULL;
    n = m;
    for (size_t i = 0; i < v->n; i++) {
      if (v->p[i] < n && ++delta > UINT32_MAX)
        return NULL;
      if (v->p[i] == n) {
        uint64_t q = delta;
        for (unsigned k = 36;; k += 36) {
          unsigned t = k <= bias ? 1 : k >= bias + 26 ? 26 : k - bias;
          if (q < t)
            break;
          if (w == 63)
            return NULL;
          out[w++] = digit(t + (unsigned)((q - t) % (36 - t)));
          q = (q - t) / (36 - t);
        }
        if (w == 63)
          return NULL;
        out[w++] = digit((unsigned)q);
        bias = adapt(delta, h + 1, h == basic);
        delta = 0;
        h++;
      }
    }
    delta++;
    n++;
  }
  out[w] = 0;
  return strdup(out);
}
static bool puny_decode(const char *s, size_t len, struct points *v)
{
  size_t start = len;
  while (start && s[start - 1] != '-') --start;
  if (start) {
    for (size_t k = 0; k < start - 1; k++)
      if ((unsigned char)s[k] >= 128 || !push(v, (unsigned char)s[k]))
        return false;
  }
  uint64_t n = 128, i = 0;
  unsigned bias = 72;
  while (start < len) {
    uint64_t old = i, weight = 1;
    for (unsigned k = 36;; k += 36) {
      if (start == len)
        return false;
      int d = undigit((unsigned char)s[start++]);
      if (d < 0 || weight > (UINT32_MAX - i) / (unsigned)(d ? d : 1))
        return false;
      i += (unsigned)d * weight;
      unsigned t = k <= bias ? 1 : k >= bias + 26 ? 26 : k - bias;
      if ((unsigned)d < t)
        break;
      if (weight > UINT32_MAX / (36 - t))
        return false;
      weight *= 36 - t;
    }
    bias = adapt(i - old, (unsigned)v->n + 1, old == 0);
    n += i / (v->n + 1);
    i %= v->n + 1;
    if (n > 0x10ffff || (n >= 0xd800 && n <= 0xdfff) || !push(v, 0))
      return false;
    memmove(v->p + i + 1, v->p + i, (v->n - (size_t)i - 1)*sizeof(*v->p));
    v->p[i] = (uint32_t)n;
    i++;
  }
  return true;
}
static bool label_char(unsigned c)
{
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
         (c >= '0' && c <= '9') || c == '-';
}

static char *label_ascii(const char *label, const char *end, unsigned flags)
{
  struct points v = {0};
  char *r = NULL;
  bool nonascii = false;
  while (label < end) {
    int32_t cp = next_utf8(&label);
    if (cp < 0 || !push(&v, cp)) goto done;
    nonascii |= cp >= 128;
  }
  if (!v.n) goto done;
  if (nonascii && !nameprep(&v, flags))
    goto done;
  nonascii = false;
  for (size_t i = 0; i < v.n; i++) {
    uint32_t c = v.p[i];
    nonascii |= c >= 128;
    if ((flags & 2) && c < 128 && !label_char(c))
      goto done;
  }
  if ((flags & 2) && (v.p[0] == '-' || v.p[v.n - 1] == '-'))
    goto done;
  if (nonascii) {
    if (v.n >= 4 && v.p[0] == 'x' && v.p[1] == 'n' && v.p[2] == '-' && v.p[3] == '-')
      goto done;
    r = puny_encode(&v);
  } else
    r = take_utf8(&v);
  if (r && (strlen(r) < 1 || strlen(r) > 63)) {
    free(r);
    r = NULL;
  }
done:
  free(v.p);
  return r;
}
/* Only accept an ACE label if encoding it again gives the same name. */
static char *decode_label(const char *label, size_t len, unsigned flags)
{
  struct points v = {0};
  if (!puny_decode(label + 4, len - 4, &v)) {
    free(v.p);
    return NULL;
  }
  char *decoded = take_utf8(&v);
  char *check = decoded ? label_ascii(decoded, decoded + strlen(decoded), flags) : NULL;
  if (!check || strlen(check) != len || strncasecmp(check, label, len)) {
    free(decoded);
    decoded = NULL;
  }
  free(check);
  return decoded;
}

char *luna_idn_convert(const char *input, unsigned flags, bool ascii)
{
  if (!input || flags & ~3u) return NULL;
  size_t cap = strlen(input) + 1, used = 0;
  char *out = malloc(cap);
  if (!out) return NULL;

  for (const char *p = input; *p;) {
    const char *start = p, *end = p;
    bool plain = true, valid = true;
    while (*p) {
      unsigned char ch = (unsigned char)*p;
      if (ch < 128) {
        ++p;
        if (ch == '.') break;
        if ((flags & 2) && !label_char(ch)) valid = false;
      } else {
        int32_t cp = next_utf8(&p);
        if (cp < 0) goto fail;
        if (cp == 0x3002 || cp == 0xff0e || cp == 0xff61) break;
        plain = false;
      }
      end = p;
    }
    size_t n = (size_t)(end - start);
    bool dot = end != p;
    if (ascii && plain) {
      if (!n && (start != input || *p)) goto fail;
      if (n > 63 || !valid || (n && (flags & 2) && (*start == '-' || end[-1] == '-')))
        goto fail;
    }
    char *converted = NULL;
    if (ascii && !plain) {
      converted = label_ascii(start, end, flags);
      if (!converted) goto fail;
    } else if (!ascii && n > 4 && !strncasecmp(start, "xn--", 4)) {
      converted = decode_label(start, n, flags);
    }
    if (converted) n = strlen(converted);
    if (n >= cap - used - dot) {
      if (n > SIZE_MAX - used - 1 - dot) {
        free(converted);
        goto fail;
      }
      size_t need = used + n + dot + 1;
      if (cap <= SIZE_MAX / 2 && need < cap * 2) need = cap * 2;
      char *grown = realloc(out, need);
      if (!grown) {
        free(converted);
        goto fail;
      }
      out = grown;
      cap = need;
    }
    memcpy(out + used, converted ? converted : start, n);
    free(converted);
    used += n;
    if (dot) out[used++] = '.';
  }
  out[used] = 0;
  return out;
fail:
  free(out);
  return NULL;
}

#include "unicode/breaks.h"

const char *luna_uc_grapheme_break(int32_t cp)
{
  static const char *const names[] = {
    "Other", "CR", "LF", "Control", "Extend", "ZWJ", "Regional_Indicator", "Prepend",
    "SpacingMark", "L", "V", "T", "LV", "LVT",
  };
  if (cp < 0 || cp > 0x10ffff) return "Other";
  return names[uc_break_property((uint32_t)cp)->gb];
}

#include "unicode/block_data.h"
static void uc_loose_name(const char *in, char *out, size_t cap)
{
  size_t n = 0;
  for (; *in && n + 1 < cap; ++in)
    if (*in != ' ' && *in != '_' && *in != '-') out[n++] = (char)tolower((unsigned char)*in);
  out[n] = 0;
}

bool luna_uc_block(const char *name, int32_t *first, int32_t *last)
{
  char want[96], have[96];
  uc_loose_name(name, want, sizeof want);
  for (size_t i = 0; i < sizeof uc_blocks / sizeof uc_blocks[0]; ++i) {
    uc_loose_name(uc_blocks[i].name, have, sizeof have);
    if (strcmp(want, have)) continue;
    *first = (int32_t)uc_blocks[i].first;
    *last = (int32_t)uc_blocks[i].last;
    return true;
  }
  return false;
}

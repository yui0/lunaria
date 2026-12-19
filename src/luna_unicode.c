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
#include "lunaria_os.h"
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
/* CJK punctuation, kana, ideographs and Hangul syllables have no case
 * mappings. Keep fullwidth Latin and surrogate pairs on the general path. */
static bool uncased_east_asian(uint32_t cp)
{
  return (cp >= 0x3000 && cp <= 0x9fff) || (cp >= 0xac00 && cp <= 0xd7a3);
}

static int32_t change_case(int32_t cp, bool upper)
{
  if (cp >= 0 && cp < 128)
    return upper ? (cp >= 'a' && cp <= 'z' ? cp - 32 : cp) : (cp >= 'A' && cp <= 'Z' ? cp + 32 : cp);
  if (uncased_east_asian(cp)) return cp;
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

static uint32_t utf16_next(const uint16_t *text, size_t length, size_t *at)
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
    const struct uc_range *r = property((int32_t)utf16_next(text, length, &at));
    if (!r || !(r->flags & UC_CASE_IGNORABLE)) return case_is_cased(r);
  }
  return false;
}

/* The next class-230 mark before a starter, for More_Above and Before_Dot. */
static uint32_t case_above_mark(const uint16_t *text, size_t length, size_t at)
{
  while (at < length) {
    uint32_t cp = utf16_next(text, length, &at);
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
  size_t prefix = 0;
  while (prefix < length && (text[prefix] < 128 || uncased_east_asian(text[prefix]))) ++prefix;
  /* A later Lithuanian accent can modify an I or J in the simple prefix. */
  size_t first = lithuanian && prefix < length ? 0 : prefix;
  bool sigma = false;
  size_t capacity = length;
  for (size_t i = first; i < length; ++i) {
    uint16_t c = text[i];
    sigma |= c == 0x03a3;
    if (!turkic && c == 0x0130) ++capacity;
    if (lithuanian) {
      switch (c) {
      case 'I': case 'J': case 0x012e:
        if (case_above_mark(text, length, i + 1)) ++capacity;
        break;
      case 0x00cc: case 0x00cd: case 0x0128: capacity += 2; break;
      }
    }
  }
  uint16_t *result = malloc((capacity ? capacity : 1) * sizeof *result);
  if (!result) return NULL;
  if (prefix == length) {
    for (size_t i = 0; i < length; ++i) {
      uint16_t c = text[i];
      if (turkic && c == 'I') c = 0x0131;
      else if (c >= 'A' && c <= 'Z') c += 32;
      result[i] = c;
    }
    *size = length;
    return result;
  }
  bool after_cased = false, after_i = false;
  size_t out = 0;
  for (size_t at = 0; at < length;) {
    uint32_t cp = utf16_next(text, length, &at);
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
    {"i-default", "en-x-i-default"}, {"i-enochian", "x-i-enochian"},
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
  /* Only i-... legacy tags are as short as a language-region pair. */
  size_t min_legacy = initial == 'i' ? 5 : 6;
  for (size_t i = 0; len >= min_legacy && i < COUNT(legacy); ++i) {
    if (legacy[i].tag[0] != initial) continue;
    size_t n = strlen(legacy[i].tag);
    if (len < n || (tag[n] && tag[n] != '-') ||
        strncasecmp(tag, legacy[i].tag, n)) continue;
    /* Preferred spellings are already canonical. Only a suffix needs parsing. */
    if (len == n) return strdup(legacy[i].preferred);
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
  if (!r) return false;
  if (p == LUNA_UC_ALNUM)
    return (r->flags & (1u << LUNA_UC_ALPHABETIC)) || r->category == 9;
  return p >= 0 && p < 4 && (r->flags & (1u << p));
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
  int t = luna_uc_type(cp);
  return (t >= 1 && t <= 5) || t == 9;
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
  return t >= 13 && t <= 16;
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
static size_t encode_utf8(struct points *v)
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
  v->n = 0;
  return w;
}

static char *take_utf8(struct points *v)
{
  size_t n = encode_utf8(v);
  char *result = realloc(v->p, n + 1);
  if (result) result[n] = 0;
  else free(v->p);
  *v = (struct points){0};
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

/* These starters are unchanged in all four forms, or (for precomposed
 * kana and Hangul) in NFC and NFKC. None is the second half of a pair.
 * Combining marks, Jamo and compatibility characters use the tables. */
static bool normalized_starter(uint32_t cp, bool compose)
{
  if ((cp >= 0x3400 && cp <= 0x9fff) || (cp >= 0x3001 && cp <= 0x3029))
    return true;
  return compose && ((cp >= 0x3041 && cp <= 0x3096) ||
                     (cp >= 0x30a1 && cp <= 0x30fe) ||
                     (cp >= 0xac00 && cp <= 0xd7a3));
}

char *luna_unicode_normalize(const char *s, int form)
{
  if (!s || form < 0 || form > 3) return NULL;
  bool compose = form == 1 || form == 3;
  const char *end = s + strlen(s), *p = s, *plain = s, *last = s;
  size_t capacity = 0, used = 0;
  uint32_t starter = 0;
  struct points v = {0};
  char *out = NULL;
  while (p < end) {
    const char *start = p;
    int32_t cp = next_utf8(&p);
    if (cp < 0) goto fail;
    if (cp < 128 || normalized_starter(cp, compose)) {
      /* Save the last starter: the following mark may combine with it. */
      if (cp < 128) {
        p += luna_ascii_prefix((const uint8_t *)p, (size_t)(end - p));
        last = p - 1;
        starter = (unsigned char)*last;
      } else {
        last = start;
        starter = (uint32_t)cp;
      }
      continue;
    }
    /* Split only before an unchanged starter, never inside a combining sequence. */
    if (start != plain && !decompose(&v, starter, form >= 2, false)) goto fail;
    if (!decompose(&v, cp, form >= 2, false)) goto fail;
    while (p < end && (unsigned char)*p >= 128) {
      const char *next = p;
      cp = next_utf8(&next);
      if (cp < 0) goto fail;
      if (normalized_starter(cp, compose)) break;
      if (!decompose(&v, cp, form >= 2, false)) goto fail;
      p = next;
    }
    order_and_compose(&v, compose);
    size_t before = (size_t)(last - plain);
    if (!out && !before && p == end) return take_utf8(&v);
    size_t n = encode_utf8(&v);
    /* Reserve room for the untouched tail, including the terminator. */
    size_t need = used + before + (size_t)(end - p) + 1;
    if (n > SIZE_MAX - need) goto fail;
    need += n;
    if (need > capacity) {
      if (capacity <= SIZE_MAX / 2 && need < capacity * 2) need = capacity * 2;
      capacity = need;
      char *grown = realloc(out, capacity);
      if (!grown) goto fail;
      out = grown;
    }
    memcpy(out + used, plain, before);
    memcpy(out + used + before, v.p, n);
    used += before + n;
    plain = last = p;
  }
  if (!out) return strdup(s);
  size_t tail = (size_t)(end - plain) + 1;
  memcpy(out + used, plain, tail);
  free(v.p);
  if (capacity > used + tail) {
    char *trimmed = realloc(out, used + tail);
    if (trimmed) return trimmed;
  }
  return out;
fail:
  free(out);
  free(v.p);
  return NULL;
}
static bool nameprep(struct points *v, const char *label, const char *end, unsigned flags)
{
  while (label < end) {
    int32_t decoded = next_utf8(&label);
    if (decoded < 0) return false;
    uint32_t cp = (uint32_t)decoded;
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
        if (!decompose(v, prep_data[m->offset + k], true, true))
          return false;
    } else if (!decompose(v, cp, true, true))
      return false;
  }
  if (!v->n) return false;
  order_and_compose(v, true);
  bool randal = false, left = false;
  for (size_t i = 0; i < v->n; i++) {
    unsigned f = prep_flags(v->p[i]);
    if ((f & 2) || ((f & 1) && !(flags & 1)))
      return false;
    randal |= !!(f & 4);
    left |= !!(f & 8);
  }
  if (randal && (left || !(prep_flags(v->p[0]) & 4) || !(prep_flags(v->p[v->n - 1]) & 4)))
    return false;
  return true;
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
  if (!nameprep(&v, label, end, flags)) goto done;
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

/* Unicode 15.0 UAX #14 (numeric-expression tailoring) and UAX #29. */
#include "unicode/break_data.h"
/* Keep the LB9 base and its left context across combining marks. */
struct uc_boundary {
   uint32_t base_cp;
   uint8_t lb, raw, gb, flags, base_flags, before_base, nonspace;
   bool attached, numeric, before_numeric, odd_ri;
};
static const struct uc_break_range *uc_break_property(uint32_t cp)
{
   if(cp<128) return uc_break_ascii+cp;
   size_t lo=0, hi=COUNT(uc_break_ranges);
   while(lo<hi) {size_t mid=lo+(hi-lo)/2;if(uc_break_ranges[mid].last<cp) lo=mid+1;else hi=mid;}
   return &uc_break_ranges[lo];
}
static bool uc_hard(unsigned lb)
{ return lb==LB_BK || lb==LB_CR || lb==LB_LF || lb==LB_NL; }
static bool uc_alpha(unsigned lb) {return lb==LB_AL || lb==LB_HL;}
static bool uc_hangul(unsigned lb)
{return lb==LB_JL || lb==LB_JV || lb==LB_JT || lb==LB_H2 || lb==LB_H3;}
static bool uc_control(unsigned gb)
{return gb==GB_CR || gb==GB_LF || gb==GB_Control;}
static bool uc_grapheme(const struct uc_boundary *a,const struct uc_boundary *b,unsigned ep_state,unsigned ri)
{
   unsigned l=a->gb,r=b->gb;
   if(l==GB_CR && r==GB_LF) return false; /* GB3 */
   if(uc_control(l) || uc_control(r)) return true; /* GB4/5 */
   if(l==GB_L && (r==GB_L || r==GB_V || r==GB_LV || r==GB_LVT)) return false;
   if((l==GB_LV || l==GB_V) && (r==GB_V || r==GB_T)) return false;
   if((l==GB_LVT || l==GB_T) && r==GB_T) return false;
   if(r==GB_Extend || r==GB_ZWJ || r==GB_SpacingMark || l==GB_Prepend) return false;
   if(ep_state==2 && (b->flags&1)) return false; /* GB11 */
   if(l==GB_Regional_Indicator && r==GB_Regional_Indicator && (ri&1)) return false;
   return true;
}
static unsigned uc_resolve_lb(uint32_t cp, unsigned lb)
{
   if(lb==LB_AI || lb==LB_SG || lb==LB_XX) return LB_AL;
   if(lb==LB_CJ) return LB_NS;
   if(lb==LB_SA) {
      int type=luna_uc_type((int32_t)cp);
      return type==6 || type==8 ? LB_CM : LB_AL;
   }
   return lb;
}

/* Only a numeric prefix followed by OP/HY needs lookahead. */
static bool uc_number_follows(const uint16_t *text,size_t length,size_t pos)
{
   while(pos<length) {
      uint32_t cp=utf16_next(text,length,&pos);
      unsigned lb=uc_resolve_lb(cp,uc_break_property(cp)->lb);
      if(lb!=LB_CM && lb!=LB_ZWJ) return lb==LB_NU;
   }
   return false;
}

static unsigned uc_line(const struct uc_boundary *a,const struct uc_boundary *b,
                        const uint16_t *text,size_t length,size_t pos)
{
   unsigned l=a->lb,r=b->lb;
   if(uc_alpha(l) && uc_alpha(r)) return 0; /* LB28 */
   if(a->raw==LB_CR && b->raw==LB_LF) return 0;
   if(uc_hard(a->raw)) return 5; /* LB4/5 */
   if(uc_hard(b->raw) || r==LB_SP || r==LB_ZW) return 0; /* LB6/7 */
   unsigned ns=a->nonspace;
   if(ns==LB_ZW) return 1; /* LB8 */
   if(a->raw==LB_ZWJ) return 0;
   if(b->attached) return 0; /* LB9 */
   if(l==LB_WJ || r==LB_WJ || l==LB_GL) return 0;
   if(r==LB_GL && l!=LB_SP && l!=LB_BA && l!=LB_HY) return 0;
   /* LB13, tailored for numeric expressions. */
   if(r==LB_EX || (l!=LB_NU && (r==LB_CL || r==LB_CP || r==LB_IS || r==LB_SY))) return 0;
   if(ns==LB_OP || (ns==LB_QU && r==LB_OP) || ((ns==LB_CL || ns==LB_CP) && r==LB_NS) ||
      (ns==LB_B2 && r==LB_B2)) return 0;
   if(l==LB_SP) return 1;
   if(l==LB_QU || r==LB_QU) return 0;
   if(l==LB_CB || r==LB_CB) return 1;
   if(r==LB_BA || r==LB_HY || r==LB_NS || l==LB_BB) return 0;
   if((l==LB_HY || l==LB_BA) && a->before_base==LB_HL) return 0;
   if(l==LB_SY && r==LB_HL) return 0;
   if(r==LB_IN) return 0;
   if((uc_alpha(l) && r==LB_NU) || (l==LB_NU && uc_alpha(r))) return 0;
   if((l==LB_PR && (r==LB_ID || r==LB_EB || r==LB_EM)) ||
      ((l==LB_ID || l==LB_EB || l==LB_EM) && r==LB_PO)) return 0;
   if(((l==LB_PR || l==LB_PO) && uc_alpha(r)) || (uc_alpha(l) && (r==LB_PR || r==LB_PO))) return 0;
   /* UAX #14 §8.2 example 7: contextual numbers, not all punctuation pairs. */
   if(l==LB_PR || l==LB_PO) {
      if(r==LB_NU) return 0;
      if((r==LB_OP || r==LB_HY) && uc_number_follows(text,length,pos)) return 0;
   }
   if((l==LB_OP || l==LB_HY) && r==LB_NU) return 0;
   if(a->numeric && (r==LB_NU || r==LB_SY || r==LB_IS || r==LB_CL || r==LB_CP || r==LB_PO || r==LB_PR)) return 0;
   if((l==LB_CL || l==LB_CP) && a->before_numeric && (r==LB_PO || r==LB_PR)) return 0;
   if(l==LB_JL && (r==LB_JL || r==LB_JV || r==LB_H2 || r==LB_H3)) return 0;
   if((l==LB_JV || l==LB_H2) && (r==LB_JV || r==LB_JT)) return 0;
   if((l==LB_JT || l==LB_H3) && r==LB_JT) return 0;
   if((uc_hangul(l) && r==LB_PO) || (l==LB_PR && uc_hangul(r))) return 0;
   if(l==LB_IS && uc_alpha(r)) return 0;
   if((uc_alpha(l) || l==LB_NU) && r==LB_OP && !(b->flags&2)) return 0;
   if(l==LB_CP && !(a->base_flags&2) && (uc_alpha(r) || r==LB_NU)) return 0;
   if(l==LB_RI && r==LB_RI && a->odd_ri) return 0;
   if(r==LB_EM && (l==LB_EB || ((a->base_flags&1) && luna_uc_type((int32_t)a->base_cp)==0))) return 0;
   return 1;
}
bool luna_uc_breaks_utf16(const uint16_t *text,size_t length,unsigned char *breaks)
{
   if(!breaks || (!text && length) || length>INT32_MAX) return false;
   struct uc_boundary prev={.lb=LB_XX};
   const struct uc_break_range *range=uc_break_ranges;
   unsigned ep_state=0,ri=0;
   for(size_t pos=0;pos<length;) {
      size_t start=pos;
      uint32_t cp=utf16_next(text,length,&pos);
      if(cp>=128 && (cp<range->first || cp>range->last)) range=uc_break_property(cp);
      const struct uc_break_range *p=cp<128 ? uc_break_ascii+cp : range;
      struct uc_boundary cur={
         .raw=p->lb, .lb=uc_resolve_lb(cp,p->lb), .gb=p->gb, .flags=p->flags,
         .base_cp=cp, .base_flags=p->flags, .before_base=prev.lb, .before_numeric=prev.numeric
      };
      if(cur.lb==LB_CM || cur.lb==LB_ZWJ) {
         if(start && !uc_hard(prev.lb) && prev.lb!=LB_SP && prev.lb!=LB_ZW) {
            cur.attached=true;
            cur.lb=prev.lb;
            cur.base_cp=prev.base_cp;
            cur.base_flags=prev.base_flags;
            cur.before_base=prev.before_base;
            cur.before_numeric=prev.before_numeric;
         } else cur.lb=LB_AL;
      }
      cur.nonspace=cur.lb==LB_SP && start ? prev.nonspace : cur.lb;
      cur.odd_ri=cur.lb==LB_RI && (cur.attached ? prev.odd_ri : !prev.odd_ri);
      cur.numeric=cur.lb==LB_NU || ((cur.lb==LB_SY || cur.lb==LB_IS) && prev.numeric);

      breaks[start]=start ? uc_line(&prev,&cur,text,length,pos) |
                            (uc_grapheme(&prev,&cur,ep_state,ri) ? 2 : 0) : 2;
      if(pos-start==2) breaks[start+1]=0;
      if(cur.flags&1) ep_state=1;
      else if(cur.gb==GB_ZWJ && ep_state==1) ep_state=2;
      else if(cur.gb!=GB_Extend || ep_state!=1) ep_state=0;
      ri=cur.gb==GB_Regional_Indicator ? ri+1 : 0;
      prev=cur;
   }
   breaks[length]=7;
   return true;
}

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

/* Android filename patterns */
/* Read one scalar from a NUL-terminated guest string, independent of locale. */
static int scalar(const char **cursor)
{
  const unsigned char *p = (const unsigned char *)*cursor;
  unsigned lead = *p++;
  if (!lead) return 0;
  if (lead < 128) {
    ++*cursor;
    return (int)lead;
  }
  if (lead < 0xc2 || lead > 0xf4) return -1;
  unsigned extra = lead < 0xe0 ? 1 : lead < 0xf0 ? 2 : 3;
  unsigned cp = lead & (0x3f >> extra);
  for (unsigned i = 0; i < extra; ++i) {
    if ((*p & 0xc0) != 0x80) return -1;
    cp = cp * 64 + (*p++ & 63);
  }
  if ((extra == 2 && cp < 0x800) || (extra == 3 && cp < 0x10000) ||
      (cp >= 0xd800 && cp <= 0xdfff) || cp > 0x10ffff) return -1;
  *cursor = (const char *)p;
  return (int)cp;
}

static bool in_class(const char *name, size_t len, int c)
{
  if (len != 5 && len != 6) return false;
  if (len == 6) return !memcmp(name, "xdigit", 6) && luna_uc_xdigit(c);
  if (!memcmp(name, "alnum", 5)) return luna_uc_property(c, LUNA_UC_ALNUM);
  if (!memcmp(name, "alpha", 5)) return luna_uc_property(c, LUNA_UC_ALPHABETIC);
  if (!memcmp(name, "lower", 5)) return luna_uc_property(c, LUNA_UC_LOWERCASE);
  if (!memcmp(name, "upper", 5)) return luna_uc_property(c, LUNA_UC_UPPERCASE);
  if (!memcmp(name, "blank", 5)) return luna_uc_blank(c);
  if (!memcmp(name, "cntrl", 5)) return luna_uc_control(c);
  if (!memcmp(name, "digit", 5)) return luna_uc_digit(c);
  if (!memcmp(name, "graph", 5)) return luna_uc_graph(c);
  if (!memcmp(name, "print", 5)) return luna_uc_print(c);
  if (!memcmp(name, "space", 5)) return luna_uc_space(c);
  if (!memcmp(name, "punct", 5))
    return c < 128 ? luna_uc_graph(c) && !luna_uc_alnum(c) : luna_uc_punct(c);
  return false;
}

/* Leave the cursor at '[' if there is no closing bracket. */
static bool bracket(const char **cursor, int c, int alt)
{
  const char *p = *cursor + 1;
  bool negate = *p == '!' || *p == '^';
  if (negate) ++p;
  bool hit = false;
  do {
    if (*p == '[' && (p[1] == ':' || p[1] == '=' || p[1] == '.')) {
      char close[] = {p[1], ']', 0};
      const char *name = p + 2, *end = strstr(name, close);
      if (!end) return false;
      if (p[1] == ':')
        hit |= in_class(name, end - name, c) || (alt != c && in_class(name, end - name, alt));
      p = end + 2;
      continue;
    }
    int lo = scalar(&p);
    if (lo <= 0) return false;
    hit |= lo == c || lo == alt;
    if (*p == '-' && p[1] && p[1] != ']') {
      ++p;
      int hi = scalar(&p);
      if (hi < 0) return false;
      hit |= (lo <= c && c <= hi) || (lo <= alt && alt <= hi);
    }
  } while (*p != ']');
  *cursor = p + 1;
  return hit != negate;
}

static bool match_one(const char **pattern, int c, int flags)
{
  const char *p = *pattern;
  bool separator = c == '/' && (flags & LUNA_FNM_PATHNAME);
  if (*p == '?') {
    ++*pattern;
    return !separator;
  }
  if (!*p) return false;
  if (c < 128 && *p != '[' && *p != '\\') {
    ++*pattern;
    if (*p == c) return true;
    return (flags & LUNA_FNM_CASEFOLD) && (c | 32) >= 'a' && (c | 32) <= 'z' &&
           (*p ^ c) == 32;
  }
  int alt = c;
  if (flags & LUNA_FNM_CASEFOLD) {
    alt = luna_uc_upper(c);
    if (alt == c) alt = luna_uc_lower(c);
  }
  if (*p == '[') {
    bool hit = bracket(pattern, c, alt);
    if (*pattern != p) return hit && !separator;
  }
  if (*p == '\\' && p[1] && !(flags & LUNA_FNM_NOESCAPE)) ++p;
  int literal = scalar(&p);
  *pattern = p;
  return literal == c || literal == alt;
}

int luna_fnmatch(const char *pattern, const char *text, int flags)
{
  /* Only the most recent star needs a retry position. It can absorb any
   * additional characters an earlier star could have consumed on this path. */
  const char *resume = NULL, *retry = NULL;
  bool start = true;
  while (*text) {
    if (!*pattern && *text == '/' && (flags & LUNA_FNM_LEADING_DIR)) return 0;
    if (start && (flags & LUNA_FNM_PERIOD) && *text == '.' && *pattern != '.')
      return LUNA_FNM_NOMATCH;
    if (*pattern == '*') {
      do ++pattern; while (*pattern == '*');
      resume = pattern;
      retry = text;
      continue;
    }
    const char *next = text;
    int c = scalar(&next);
    if (c < 0) return LUNA_FNM_NOMATCH;
    if (match_one(&pattern, c, flags)) {
      text = next;
      start = c == '/' && (flags & LUNA_FNM_PATHNAME);
      if (start) resume = NULL;
    } else {
      if (!resume || ((flags & LUNA_FNM_PATHNAME) && *retry == '/'))
        return LUNA_FNM_NOMATCH;
      /* The first failed candidate after '*' was just decoded. */
      if (retry == text) retry = next;
      else if (scalar(&retry) <= 0) return LUNA_FNM_NOMATCH;
      text = retry;
      pattern = resume;
      start = false;
    }
  }
  while (*pattern == '*') ++pattern;
  return *pattern ? LUNA_FNM_NOMATCH : 0;
}

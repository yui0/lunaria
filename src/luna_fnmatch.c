/*
 * Copyright © 2026 Yuichiro Nakada / Project Lunaria
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "lunaria_os.h"
#include "luna_unicode.h"
#include <string.h>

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

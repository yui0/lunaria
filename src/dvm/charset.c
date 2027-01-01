/*
 * Copyright © 2026 Yuichiro Nakada / Project Lunaria
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "dvm_lib.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include <errno.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <iconv.h>
#endif

#define JCS_FFFD 0xfffdu

/* --- names --------------------------------------------------------------- */

bool jcs_name_legal(const char *name)
{
  if (!name || !name[0]) return false;
  for (const char *p = name; *p; ++p) {
    const char c = *p;
    const bool alnum = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                       (c >= '0' && c <= '9');
    if (p == name ? !alnum : !(alnum || strchr("-+:_.", c))) return false;
  }
  return true;
}

/* The charsets done here, with the aliases java.nio knows them by. */
static const struct {
  enum jcs_kind kind;
  const char *name;
  const char *aliases[14];
} g_builtin[] = {
  { JCS_UTF8, "UTF-8", { "utf8", "utf_8", "unicode-1-1-utf-8", NULL } },
  { JCS_LATIN1, "ISO-8859-1",
    { "iso8859_1", "iso_8859_1", "iso8859-1", "iso-8859-1:1987",
      "iso_8859-1:1987", "iso_8859-1", "iso-ir-100", "latin1", "l1",
      "ibm819", "cp819", "csisolatin1", "819", NULL
    }
  },
  { JCS_ASCII, "US-ASCII",
    { "ascii", "iso646-us", "us", "cp367", "ibm367", "csascii", "646",
      "iso_646.irv:1983", "ansi_x3.4-1968", "ansi_x3.4-1986",
      "iso-ir-6", "default", NULL
    }
  },
  { JCS_UTF16, "UTF-16", { "utf16", "utf_16", "unicode", "unicodebig", NULL } },
  { JCS_UTF16BE, "UTF-16BE",
    { "utf_16be", "iso-10646-ucs-2", "x-utf-16be", "unicodebigunmarked",
      NULL
    }
  },
  { JCS_UTF16LE, "UTF-16LE",
    { "utf_16le", "x-utf-16le", "unicodelittleunmarked", NULL }
  },
  { JCS_UTF32, "UTF-32", { "utf32", "utf_32", "unicode-1-1-utf-32", NULL } },
  { JCS_UTF32BE, "UTF-32BE",
    { "utf_32be", "x-utf-32be", "utf32be", NULL }
  },
  { JCS_UTF32LE, "UTF-32LE",
    { "utf_32le", "x-utf-32le", "utf32le", NULL }
  },
};

void jcs_default(struct jcs *out)
{
  out->kind = JCS_UTF8;
  strcpy(out->name, "UTF-8");
}

struct native_converter;
static struct native_converter *native_open(const char *, bool);
static void native_close(struct native_converter *);
#ifdef _WIN32
static unsigned native_page(const char *, const char **);
#endif

bool jcs_lookup(const char *name, struct jcs *out)
{
  if (!jcs_name_legal(name)) return false;
  for (size_t i = 0; i < sizeof g_builtin / sizeof g_builtin[0]; ++i) {
    bool hit = !strcasecmp(name, g_builtin[i].name);
    for (size_t a = 0; !hit && g_builtin[i].aliases[a]; ++a)
      hit = !strcasecmp(name, g_builtin[i].aliases[a]);
    if (hit) {
      out->kind = g_builtin[i].kind;
      snprintf(out->name, sizeof out->name, "%s", g_builtin[i].name);
      return true;
    }
  }
  struct native_converter *c = native_open(name, true);
  if (!c) return false;
  out->kind = JCS_NATIVE;
#ifdef _WIN32
  const char *canonical = name;
  (void)native_page(name, &canonical);
  snprintf(out->name, sizeof out->name, "%s", canonical);
#else
  static const char *const names[] = {"Shift_JIS", "GBK", "GB18030", "Big5", "EUC-JP", "EUC-KR", "KOI8-R", "KOI8-U"};
  const char *canonical = name;
  if (!strcasecmp(name,"sjis") || !strcasecmp(name,"shift-jis")) canonical="Shift_JIS";
  for (size_t i=0; i<sizeof names/sizeof names[0]; i++)
    if (!strcasecmp(name,names[i])) canonical=names[i];
  snprintf(out->name, sizeof out->name, "%s", canonical);
#endif
  native_close(c);
  return true;
}

/* --- WTF-8 <-> UTF-16 ---------------------------------------------------- */

static inline size_t put_cp(char *o, uint32_t cp)
{
  if (cp < 0x80) {
    o[0] = (char)cp;
    return 1;
  }
  if (cp < 0x800) {
    o[0] = (char)(0xc0 | (cp >> 6));
    o[1] = (char)(0x80 | (cp & 0x3f));
    return 2;
  }
  if (cp < 0x10000) {
    o[0] = (char)(0xe0 | (cp >> 12));
    o[1] = (char)(0x80 | ((cp >> 6) & 0x3f));
    o[2] = (char)(0x80 | (cp & 0x3f));
    return 3;
  }
  o[0] = (char)(0xf0 | (cp >> 18));
  o[1] = (char)(0x80 | ((cp >> 12) & 0x3f));
  o[2] = (char)(0x80 | ((cp >> 6) & 0x3f));
  o[3] = (char)(0x80 | (cp & 0x3f));
  return 4;
}

static uint16_t read_unit(const uint8_t *p, bool little)
{
  return little ? (uint16_t)(p[0] | p[1] << 8) : (uint16_t)(p[0] << 8 | p[1]);
}

/* Read unaligned AXML directly, and native strings in host byte order. */
static inline size_t utf16_to_wtf8(const uint8_t *p, size_t n, char *out, bool little, bool replace)
{
  size_t w = 0;
  for (size_t i = 0; i < n; ++i) {
    uint32_t c = read_unit(p + 2 * i, little);
    if (c < 0x80) {
      out[w++] = (char)c;
      continue;
    }
    if (c >= 0xd800 && c <= 0xdfff) {
      uint16_t next = i + 1 < n ? read_unit(p + 2 * (i + 1), little) : 0;
      if (c <= 0xdbff && next >= 0xdc00 && next <= 0xdfff) {
        c = 0x10000u + ((c - 0xd800u) << 10) + (next - 0xdc00u);
        ++i;
      } else if (replace) c = JCS_FFFD;
    }
    w += put_cp(out + w, c);
  }
  return w;
}

size_t jcs_utf16_to_wtf8(const uint16_t *u, size_t n, char *out)
{
  const uint16_t one = 1;
  return utf16_to_wtf8((const uint8_t *)u, n, out, *(const uint8_t *)&one != 0, false);
}

/* The ASCII prefix needs one byte per unit, even for unaligned AXML.
 * Inspect four units at once without assuming host byte order or alignment. */
static char *utf16_string(const uint8_t *in, size_t bytes, bool little,
                          bool replace, size_t *out_len)
{
  const size_t units = bytes / 2;
  const size_t tail = (bytes & 1) ? 3 : 0;
  if (units > (SIZE_MAX - tail - 1) / 3) return NULL;
  const uint16_t one = 1;
  const bool native = read_unit((const uint8_t *)&one, little) == 1;
  const uint64_t mask = native ? UINT64_C(0xff80ff80ff80ff80) : UINT64_C(0x80ff80ff80ff80ff);
  size_t prefix = 0;
  while (units - prefix >= 4) {
    uint64_t word;
    memcpy(&word, in + 2 * prefix, sizeof word);
    if (word & mask) break;
    prefix += 4;
  }
  while (prefix < units && read_unit(in + 2 * prefix, little) < 128) ++prefix;
  char *out = malloc(prefix + (units - prefix) * 3 + tail + 1);
  if (!out) return NULL;
  for (size_t i = 0; i < prefix; ++i) out[i] = (char)in[2 * i + !little];
  size_t w = prefix;
  if (prefix < units)
    w += utf16_to_wtf8(in + 2 * prefix, units - prefix, out + prefix, little, replace);
  if (tail) w += put_cp(out + w, JCS_FFFD);
  out[w] = 0;
  if (out_len) *out_len = w;
  return out;
}

char *jcs_utf16le_string(const uint8_t *in, size_t n)
{
  return n % 2 ? NULL : utf16_string(in, n, true, false, NULL);
}

/* One code point of WTF-8 at s (at most n bytes): the code point, and the
 * bytes it took in *w.  A byte that starts nothing valid is U+FFFD. */
static uint32_t wtf8_cp(const unsigned char *s, size_t n, size_t *w)
{
  unsigned char b = s[0];
  size_t need;
  uint32_t cp;
  if (b < 0x80) {
    *w = 1;
    return b;
  }
  if ((b & 0xe0) == 0xc0) {
    need = 1;
    cp = b & 0x1f;
  }
  else if ((b & 0xf0) == 0xe0) {
    need = 2;
    cp = b & 0x0f;
  }
  else if ((b & 0xf8) == 0xf0) {
    need = 3;
    cp = b & 0x07;
  }
  else {
    *w = 1;
    return JCS_FFFD;
  }
  if (need >= n) {
    *w = 1;
    return JCS_FFFD;
  }
  for (size_t k = 1; k <= need; ++k) {
    if ((s[k] & 0xc0) != 0x80) {
      *w = 1;
      return JCS_FFFD;
    }
    cp = (cp << 6) | (s[k] & 0x3f);
  }
  *w = need + 1;
  return cp;
}

size_t jcs_wtf8_to_utf16(const char *s, size_t n, uint16_t *out)
{
  const unsigned char *p = (const unsigned char *)s;
  size_t i = 0, k = 0;
  while (i < n) {
    size_t w;
    uint32_t cp = wtf8_cp(p + i, n - i, &w);
    i += w;
    if (cp >= 0x10000) {
      if (out) {
        out[k] = (uint16_t)(0xd800u + ((cp - 0x10000u) >> 10));
        out[k + 1] = (uint16_t)(0xdc00u + ((cp - 0x10000u) & 0x3ffu));
      }
      k += 2;
    } else {
      if (out) out[k] = (uint16_t)cp;
      ++k;
    }
  }
  return k;
}

int32_t jcs_wtf8_hash(const char *s, size_t n)
{
  const unsigned char *p = (const unsigned char *)s;
  uint32_t hash = 0;
  for (size_t i = 0; i < n;) {
    uint32_t cp = p[i];
    if (cp < 0x80) {
      ++i;
    } else {
      size_t width;
      cp = wtf8_cp(p + i, n - i, &width);
      i += width;
      if (cp >= 0x10000) {
        cp -= 0x10000;
        hash = hash * 31u + (0xd800u + (cp >> 10));
        cp = 0xdc00u + (cp & 0x3ffu);
      }
    }
    hash = hash * 31u + cp;
  }
  return (int32_t)hash;
}

/* --- UTF-8, the maximal-subpart way -------------------------------------- */

/* For a lead byte: how many continuation bytes follow, and the range the
 * first of them must be in (Unicode Table 3-7).  0 continuation bytes and a
 * zero range means the byte cannot start a sequence. */
static int utf8_lead(unsigned b, unsigned *lo, unsigned *hi)
{
  *lo = 0x80;
  *hi = 0xbf;
  if (b >= 0xc2 && b <= 0xdf) return 1;
  if (b == 0xe0) {
    *lo = 0xa0;
    return 2;
  }
  if ((b >= 0xe1 && b <= 0xec) || b == 0xee || b == 0xef) return 2;
  if (b == 0xed) {
    *hi = 0x9f;
    return 2;
  }
  if (b == 0xf0) {
    *lo = 0x90;
    return 3;
  }
  if (b >= 0xf1 && b <= 0xf3) return 3;
  if (b == 0xf4) {
    *hi = 0x8f;
    return 3;
  }
  *lo = *hi = 0;
  return 0;
}

static char *utf8_decode(const uint8_t *in, size_t n, size_t *out_len)
{
  /* Valid UTF-8 is already the target representation. Copy whole runs,
   * reserving expansion space only after the first malformed sequence. */
  char *out = NULL;
  size_t i = 0, start = 0, w = 0;
  if (n == SIZE_MAX) return NULL;
  while (i < n) {
    unsigned b = in[i];
    if (b < 0x80) {
      ++i;
      continue;
    }
    unsigned lo, hi;
    int need = utf8_lead(b, &lo, &hi);
    size_t j = i + 1;
    int got = 0;
    while (got < need && j < n && in[j] >= lo && in[j] <= hi) {
      ++got;
      ++j;
      lo = 0x80;
      hi = 0xbf;
    }
    if (!need || got != need) {
      if (!out) {
        if (n - i > (SIZE_MAX - i - 1) / 3) return NULL;
        out = malloc(i + (n - i) * 3 + 1);
        if (!out) return NULL;
      }
      memcpy(out + w, in + start, i - start);
      w += i - start;
      w += put_cp(out + w, JCS_FFFD);
      start = j;
    }
    i = j;
  }
  if (!out) {
    out = malloc(n + 1);
    if (!out) return NULL;
  }
  if (n > start) memcpy(out + w, in + start, n - start);
  w += n - start;
  out[w] = '\0';
  *out_len = w;
  return out;
}

/* --- UTF-16 --------------------------------------------------------------- */

static char *utf16_decode(const struct jcs *cs, const uint8_t *in, size_t n,
                          size_t *out_len)
{
  bool little = cs->kind == JCS_UTF16LE;
  if (cs->kind == JCS_UTF16 && n >= 2) {
    uint16_t bom = read_unit(in, false);
    if (bom == 0xfeff || bom == 0xfffe) {
      little = bom == 0xfffe;
      in += 2;
      n -= 2;
    }
  }
  return utf16_string(in, n, little, true, out_len);
}

/* --- UTF-32 --------------------------------------------------------------- */

static uint32_t read_unit32(const uint8_t *p, bool little)
{
  return little
         ? (uint32_t)p[0] | (uint32_t)p[1] << 8 |
           (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24
         : (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 |
           (uint32_t)p[2] << 8 | (uint32_t)p[3];
}

static char *utf32_string(const uint8_t *in, size_t bytes, bool little,
                          bool replace, size_t *out_len)
{
  const size_t units = bytes / 4;
  const size_t tail = (bytes & 3) ? 3 : 0;
  if (units > (SIZE_MAX - tail - 1) / 4) return NULL;
  char *out = malloc(units * 4 + tail + 1);
  if (!out) return NULL;
  size_t w = 0;
  for (size_t i = 0; i < units; ++i) {
    uint32_t cp = read_unit32(in + 4 * i, little);
    if (cp > 0x10ffffu || (cp >= 0xd800u && cp <= 0xdfffu)) {
      if (replace) cp = JCS_FFFD;
      else if (cp > 0x10ffffu) cp = JCS_FFFD;
    }
    w += put_cp(out + w, cp);
  }
  if (tail) w += put_cp(out + w, JCS_FFFD);
  out[w] = 0;
  if (out_len) *out_len = w;
  return out;
}

static char *utf32_decode(const struct jcs *cs, const uint8_t *in, size_t n,
                          size_t *out_len)
{
  bool little = cs->kind == JCS_UTF32LE;
  if (n >= 4) {
    uint32_t bom = read_unit32(in, false);
    bool be_bom = bom == 0x0000feffu;
    bool le_bom = bom == 0xfffe0000u;
    if (cs->kind == JCS_UTF32) {
      /* The auto charset accepts either BOM and defaults to big-endian. */
      if (be_bom || le_bom) {
        little = le_bom;
        in += 4;
        n -= 4;
      }
    } else if ((cs->kind == JCS_UTF32BE && be_bom) ||
               (cs->kind == JCS_UTF32LE && le_bom)) {
      /* Explicit byte order consumes only its matching BOM, as the JDK
       * UTF-32BE/LE decoders do.  An opposite-order BOM remains an invalid
       * code unit and is replaced below. */
      in += 4;
      n -= 4;
    }
  }
  return utf32_string(in, n, little, true, out_len);
}

/* Platform converters only handle charsets outside the built-in UTF family. */
struct native_converter {
#ifdef _WIN32
  unsigned cp;
#else
  iconv_t handle;
#endif
  unsigned char pending[32];
  size_t count;
};
#ifdef _WIN32
static const struct {
  const char *name;
  unsigned cp;
  const char *aliases;
} native_pages[] = {
  {"Shift_JIS",932,"sjis|shift-jis|ms932|windows-31j|cp932"},
  {"GBK",936,"cp936|ms936|windows-936"},
  {"GB18030",54936,"gb18030"}, {"GB2312",936,"euc-cn|gb2312"},
  {"Big5",950,"big-5|cp950"}, {"EUC-KR",51949,"euckr|euc_kr|ks_c_5601-1987"},
  {"EUC-JP",51932,"eucjp|euc_jp"},
  {"KOI8-R",20866,"koi8r"}, {"KOI8-U",21866,"koi8u"},
  {"ISO-8859-2",28592,"iso8859-2|latin2"}, {"ISO-8859-5",28595,"iso8859-5"},
  {"ISO-8859-7",28597,"iso8859-7"}, {"ISO-8859-9",28599,"iso8859-9|latin5"},
  {"ISO-8859-15",28605,"iso8859-15|latin9"},
  {"windows-1250",1250,"cp1250"}, {"windows-1251",1251,"cp1251"},
  {"windows-1252",1252,"cp1252"}, {"windows-1253",1253,"cp1253"},
  {"windows-1254",1254,"cp1254"}, {"windows-1255",1255,"cp1255"},
  {"windows-1256",1256,"cp1256"}, {"windows-1257",1257,"cp1257"},
  {"windows-1258",1258,"cp1258"},
};
static unsigned native_page(const char *name,const char **canonical)
{
  for(size_t i=0; i<sizeof native_pages/sizeof native_pages[0]; i++) {
    bool match=!strcasecmp(name,native_pages[i].name);
    const char *p=native_pages[i].aliases;
    while(!match&&*p) {
      const char *e=strchr(p,'|');
      size_t n=e?(size_t)(e-p):strlen(p);
      match=strlen(name)==n&&!strncasecmp(p,name,n);
      p=e?e+1:p+n;
    }
    if(match&&IsValidCodePage(native_pages[i].cp)) {
      *canonical=native_pages[i].name;
      return native_pages[i].cp;
    }
  }
  return 0;
}
#endif
static struct native_converter *native_open(const char *name,bool decoding)
{
  struct native_converter *c=calloc(1,sizeof *c);
  if(!c)return NULL;
#ifdef _WIN32
  (void)decoding;
  const char *canon=NULL;
  c->cp=native_page(name,&canon);
  if(!c->cp) {
    free(c);
    return NULL;
  }
#else
  c->handle=iconv_open(decoding?"UTF-16LE":name,decoding?name:"UTF-16LE");
  if(c->handle==(iconv_t)-1) {
    free(c);
    return NULL;
  }
#endif
  return c;
}
static void native_close(struct native_converter *c)
{
  if(!c)return;
#ifndef _WIN32
  iconv_close(c->handle);
#endif
  free(c);
}
/* The pending bytes belong to the decoder, including across short reads. */
static size_t native_byte(struct native_converter *c,int byte,uint16_t out[16])
{
  if(byte>=0&&c->count<sizeof c->pending)c->pending[c->count++]=(unsigned char)byte;
  if(!c->count)return 0;
#ifdef _WIN32
  size_t need=1;
  if(c->cp==51932) {
    if(c->pending[0]==0x8f)need=3;
    else if(c->pending[0]>=0x80)need=2;
  }
  else if(c->cp==51949&&c->pending[0]>=0x80)need=2;
  else if(c->cp==54936&&c->pending[0]>=0x81&&c->pending[0]<=0xfe) {
    need=2;
    if(c->count>=2&&c->pending[1]>='0'&&c->pending[1]<='9')need=4;
  } else if(IsDBCSLeadByteEx(c->cp,c->pending[0]))need=2;
  if(c->count<need&&byte>=0)return 0;
  int n=c->count>=need?MultiByteToWideChar(c->cp,MB_ERR_INVALID_CHARS,(const char *)c->pending,(int)need,(wchar_t *)out,16):0;
  if(!n) {
    out[0]=JCS_FFFD;
    n=1;
    need=1;
  }
  memmove(c->pending,c->pending+need,c->count-need);
  c->count-=need;
  return (size_t)n;
#else
  char *src=(char *)c->pending,*dst=(char *)out;
  size_t left=c->count,space=32;
  errno=0;
  size_t result=iconv(c->handle,&src,&left,&dst,&space);
  size_t w=(32-space)/2;
  memmove(c->pending,src,left);
  c->count=left;
  if(result==(size_t)-1&&errno!=E2BIG&&!(errno==EINVAL&&byte>=0)) {
    if(c->count) {
      memmove(c->pending,c->pending+1,--c->count);
      out[w++]=JCS_FFFD;
    }
  }
  return w;
#endif
}
#ifndef _WIN32
/* Valid, representable UTF-8 can go straight to the destination charset.
 * Leave malformed input, replacements and expanding encodings to the
 * UTF-16 path, which also understands adjacent WTF-8 surrogate halves. */
static uint8_t *encode_direct(const char *name, const char *text, size_t n, size_t *len)
{
  iconv_t cd = iconv_open(name, "UTF-8");
  if (cd == (iconv_t)-1) return NULL;
  size_t cap = n + 32, left = n, room = cap;
  uint8_t *out = malloc(cap);
  char *src = (char *)text, *dst = (char *)out;
  if (out && (!n || iconv(cd, &src, &left, &dst, &room) != (size_t)-1) &&
      !left && iconv(cd, NULL, NULL, &dst, &room) != (size_t)-1) {
    *len = cap - room;
  } else {
    free(out);
    out = NULL;
  }
  iconv_close(cd);
  return out;
}
#endif

static uint8_t *native_encode(const char *name,const uint16_t *u,size_t n,size_t *len)
{
  if(n>(SIZE_MAX-32)/8)return NULL;
  struct native_converter *c=native_open(name,false);
  if(!c)return NULL;
  size_t cap=n*8+32;
  uint8_t *out=malloc(cap);
  if(!out) {
    native_close(c);
    return NULL;
  }
#ifdef _WIN32
  int k=WideCharToMultiByte(c->cp,c->cp==54936?0:WC_NO_BEST_FIT_CHARS,(const wchar_t *)u,(int)n,(char *)out,(int)cap,c->cp==54936?NULL:"?",NULL);
  if(n&&!k) {
    free(out);
    out=NULL;
  }
  else *len=(size_t)k;
#else
  char *src=(char *)u,*dst=(char *)out;
  size_t left=n*2,space=cap;
  while(left) {
    /* Bound retries when a long run of characters cannot be represented. */
    size_t chunk = left > 512 ? 512 : left;
    if (chunk < left) {
      uint16_t last = read_unit((const uint8_t *)src + chunk - 2, true);
      if (last >= 0xd800 && last <= 0xdbff) chunk -= 2;
    }
    size_t pending = chunk;
    size_t r = iconv(c->handle, &src, &pending, &dst, &space);
    left -= chunk - pending;
    if (r != (size_t)-1) continue;
    if(errno!=EILSEQ&&errno!=EINVAL) {
      free(out);
      out=NULL;
      break;
    }
    /* Input has already been sanitized, so a high surrogate starts a pair. */
    uint16_t unit = read_unit((const uint8_t *)src, true);
    size_t skip = left >= 4 && unit >= 0xd800 && unit <= 0xdbff ? 4 : 2;
    src+=skip;
    left-=skip;
    char repl[2]= {'?',0},*rptr=repl;
    size_t rleft=2;
    if(iconv(c->handle,&rptr,&rleft,&dst,&space)==(size_t)-1) {
      free(out);
      out=NULL;
      break;
    }
  }
  if(out) {
    (void)iconv(c->handle,NULL,NULL,&dst,&space);
    *len=cap-space;
  }
#endif
  native_close(c);
  return out;
}
static char *native_decode(const struct jcs *cs,const uint8_t *in,size_t n,size_t *len)
{
#ifdef _WIN32
  struct native_converter *c=native_open(cs->name,true);
  if(!c)return NULL;
  if(n>(SIZE_MAX-4)/6) {
    native_close(c);
    return NULL;
  }
  char *s=malloc(n*6+4);
  size_t w=0;
  if(s) {
    size_t i = 0;
    while (i < n || c->count) {
      uint16_t u[16];
      size_t k = native_byte(c, i < n ? in[i++] : -1, u);
      w += jcs_utf16_to_wtf8(u, k, s + w);
    }
    s[w]=0;
    *len=w;
  }
  native_close(c);
  return s;
#else
  /* Bulk input needs no UTF-16 staging or per-byte decoder state. */
  if (n > (SIZE_MAX - 1) / 2) return NULL;
  iconv_t cd = iconv_open("UTF-8", cs->name);
  if (cd == (iconv_t)-1) return NULL;
  size_t cap = n + n / 2, used = 0, left = n;
  char *out = malloc(cap + 1), *src = (char *)in;
  while (out && left) {
    char *dst = out + used;
    size_t space = cap - used;
    size_t rc = iconv(cd, &src, &left, &dst, &space);
    used = cap - space;
    if (rc != (size_t)-1) break;
    if (errno == EILSEQ || errno == EINVAL) {
      /* Match native_byte: replace one bad byte and retry the remainder. */
      if (space >= 3) {
        used += put_cp(out + used, JCS_FFFD);
        ++src;
        --left;
        continue;
      }
    } else if (errno != E2BIG) break;
    if (cap > (SIZE_MAX - 17) / 2) break;
    cap = cap * 2 + 16;
    char *grown = realloc(out, cap + 1);
    if (!grown) break;
    out = grown;
  }
  iconv_close(cd);
  if (!out || left) {
    free(out);
    return NULL;
  }
  out[used] = 0;
  *len = used;
  return out;
#endif
}

char *jcs_decode(const struct jcs *cs, const uint8_t *in, size_t n,
                 size_t *out_len)
{
  switch (cs->kind) {
  case JCS_UTF8:
    return utf8_decode(in, n, out_len);
  case JCS_LATIN1:
  case JCS_ASCII: {
    if (n == SIZE_MAX) return NULL;
    size_t prefix = 0;
    while (prefix < n && in[prefix] < 0x80) ++prefix;
    size_t scale = cs->kind == JCS_ASCII ? 3 : 2;
    if (n - prefix > (SIZE_MAX - prefix - 1) / scale) return NULL;
    char *out = malloc(prefix + (n - prefix) * scale + 1);
    if (!out) return NULL;
    if (prefix) memcpy(out, in, prefix);
    size_t w = prefix;
    for (size_t i = prefix; i < n; ++i) {
      uint32_t c = in[i];
      if (cs->kind == JCS_ASCII && c >= 0x80) c = JCS_FFFD;
      w += put_cp(out + w, c);
    }
    out[w] = '\0';
    *out_len = w;
    return out;
  }
  case JCS_UTF16:
  case JCS_UTF16BE:
  case JCS_UTF16LE:
    return utf16_decode(cs, in, n, out_len);
  case JCS_UTF32:
  case JCS_UTF32BE:
  case JCS_UTF32LE:
    return utf32_decode(cs, in, n, out_len);
  case JCS_NATIVE: {
    char *r = native_decode(cs, in, n, out_len);
    /* A converter that cannot be opened now could when looked up; the
     * bytes still become text rather than nothing. */
    return r ? r : utf8_decode(in, n, out_len);
  }
  }
  return NULL;
}

uint8_t *jcs_encode(const struct jcs *cs, const char *wtf8, size_t n,
                    size_t *out_len)
{
  const unsigned char *p = (const unsigned char *)wtf8;
  if (n == SIZE_MAX) return NULL;
  if (cs->kind == JCS_UTF8) {
    /* Our storage is UTF-8 already, except that a lone surrogate is not
     * encodable: it becomes '?'. */
    uint8_t *out = malloc(n + 1);
    if (!out) return NULL;
    size_t start = 0, w = 0;
    for (size_t i = 0; i < n;) {
      /* Only ED can introduce a surrogate in WTF-8. Keep the original
       * handling of noncanonical four-byte input beginning with F0 too. */
      if (p[i] != 0xed && p[i] != 0xf0) {
        ++i;
        continue;
      }
      size_t len;
      uint32_t cp = wtf8_cp(p + i, n - i, &len);
      if (cp >= 0xd800 && cp <= 0xdfff) {
        memcpy(out + w, p + start, i - start);
        w += i - start;
        out[w++] = '?';
        start = i + len;
      }
      i += len;
    }
    if (n > start) memcpy(out + w, p + start, n - start);
    w += n - start;
    *out_len = w;
    return out;
  }
  if (cs->kind == JCS_LATIN1 || cs->kind == JCS_ASCII) {
    const uint32_t max = cs->kind == JCS_ASCII ? 0x7f : 0xff;
    uint8_t *out = malloc(n + 1);
    if (!out) return NULL;
    size_t i = 0;
    while (i < n && p[i] < 0x80) ++i;
    if (i) memcpy(out, p, i);
    size_t w = i;
    while (i < n) {
      size_t len;
      uint32_t cp = wtf8_cp(p + i, n - i, &len);
      out[w++] = cp <= max ? (uint8_t)cp : '?';
      i += len;
    }
    *out_len = w;
    return out;
  }
  if (cs->kind == JCS_UTF32 || cs->kind == JCS_UTF32BE || cs->kind == JCS_UTF32LE) {
    const bool bom = cs->kind == JCS_UTF32;
    const bool little = cs->kind == JCS_UTF32LE;
    if (n > (SIZE_MAX - 4) / 4) return NULL;
    uint8_t *out = malloc(n * 4 + (bom ? 4 : 0) + 1);
    if (!out) return NULL;
    size_t w = 0;
    if (bom) {
      out[w++] = 0x00; out[w++] = 0x00; out[w++] = 0xfe; out[w++] = 0xff;
    }
    for (size_t i = 0; i < n;) {
      size_t len;
      uint32_t cp = wtf8_cp(p + i, n - i, &len);
      i += len;
      /* The bulk String.getBytes/Charset.encode helper keeps the historical
       * '?' replacement for malformed surrogates, matching the UTF-16 bulk
       * path.  The stateful CharsetEncoder path uses U+FFFD instead; see
       * ce_stream() in dvm_runtime.c. */
      if (cp >= 0xd800u && cp <= 0xdfffu) cp = '?';
      else if (cp > 0x10ffffu) cp = JCS_FFFD;
      if (little) {
        out[w++] = (uint8_t)cp;
        out[w++] = (uint8_t)(cp >> 8);
        out[w++] = (uint8_t)(cp >> 16);
        out[w++] = (uint8_t)(cp >> 24);
      } else {
        out[w++] = (uint8_t)(cp >> 24);
        out[w++] = (uint8_t)(cp >> 16);
        out[w++] = (uint8_t)(cp >> 8);
        out[w++] = (uint8_t)cp;
      }
    }
    *out_len = w;
    return out;
  }
  if (n >= SIZE_MAX / sizeof(uint16_t)) return NULL;
#ifndef _WIN32
  if (cs->kind == JCS_NATIVE && n >= 64) {
    uint8_t *direct = encode_direct(cs->name, wtf8, n, out_len);
    if (direct) return direct;
  }
#endif
  uint16_t *u = malloc((n + 1) * sizeof *u);
  if (!u) return NULL;
  size_t bom = cs->kind == JCS_UTF16;
  if (bom) u[0] = 0xfeff;
  size_t k = bom + jcs_wtf8_to_utf16(wtf8, n, u + bom);
  /* Keep the bulk helper's historical '?' replacement for lone surrogates;
   * jcs_encoder_encode() uses U+FFFD when driven by CharsetEncoder. */
  for (size_t i = 0; i < k; i++) {
    if (u[i] >= 0xd800 && u[i] <= 0xdbff) {
      if (i + 1 < k && u[i + 1] >= 0xdc00 && u[i + 1] <= 0xdfff) i++;
      else u[i] = '?';
    } else if (u[i] >= 0xdc00 && u[i] <= 0xdfff) u[i] = '?';
  }
  if (cs->kind == JCS_NATIVE) {
    uint8_t *out = native_encode(cs->name, u, k, out_len);
    free(u);
    return out;
  }
  const uint16_t one = 1;
  const bool little = *(const uint8_t *)&one != 0;
  if (little != (cs->kind == JCS_UTF16LE)) {
    for (size_t i = 0; i < k; ++i)
      u[i] = (uint16_t)((u[i] >> 8) | (u[i] << 8));
  }
  *out_len = k * sizeof *u;
  return (uint8_t *)u;
}

/* --- streaming decoder ---------------------------------------------------- */

struct jcs_decoder {
  struct jcs cs;
  struct native_converter *conv; /* JCS_NATIVE */
  uint16_t q[16];            /* decoded units not yet handed out */
  int qh, qn;
  int held;                  /* a byte read ahead and not consumed, or -3 */
  int held_unit;             /* UTF-16: a unit read ahead, or -1 */
  bool bom_done;             /* JCS_UTF16/UTF32: the BOM was looked for */
  bool little;
  bool done;
};

struct jcs_decoder *jcs_decoder_new(const struct jcs *cs)
{
  struct jcs_decoder *d = calloc(1, sizeof *d);
  if (!d) return NULL;
  d->cs = *cs;
  d->held = -3;
  d->held_unit = -1;
  d->little = cs->kind == JCS_UTF16LE || cs->kind == JCS_UTF32LE;
  if (cs->kind == JCS_NATIVE) {
    d->conv = native_open(cs->name, true);
    if (!d->conv) jcs_default(&d->cs);
  }
  return d;
}

void jcs_decoder_free(struct jcs_decoder *d)
{
  if (!d) return;
  if (d->conv) native_close(d->conv);
  free(d);
}

static void dq_push(struct jcs_decoder *d, uint16_t u)
{
  if (d->qn < (int)(sizeof d->q / sizeof d->q[0]))
    d->q[(d->qh + d->qn++) % (int)(sizeof d->q / sizeof d->q[0])] = u;
}

static int dq_pop(struct jcs_decoder *d)
{
  int u = d->q[d->qh];
  d->qh = (d->qh + 1) % (int)(sizeof d->q / sizeof d->q[0]);
  --d->qn;
  return u;
}

static int dec_byte(struct jcs_decoder *d, int (*next_byte)(void *), void *ctx)
{
  if (d->held != -3) {
    int b = d->held;
    d->held = -3;
    return b;
  }
  return next_byte(ctx);
}

static void push_cp(struct jcs_decoder *d, uint32_t cp)
{
  if (cp >= 0x10000) {
    dq_push(d, (uint16_t)(0xd800u + ((cp - 0x10000u) >> 10)));
    dq_push(d, (uint16_t)(0xdc00u + ((cp - 0x10000u) & 0x3ffu)));
  } else {
    dq_push(d, (uint16_t)cp);
  }
}

/* The next UTF-16 unit of a UTF-16 byte stream: -1 at the end, -2 when
 * reading failed.  An odd trailing byte is one malformed unit, U+FFFD. */
static int dec_unit16(struct jcs_decoder *d, int (*next_byte)(void *), void *ctx)
{
  if (d->held_unit >= 0) {
    int u = d->held_unit;
    d->held_unit = -1;
    return u;
  }
  for (;;) {
    int b0 = dec_byte(d, next_byte, ctx);
    if (b0 < 0) return b0;
    int b1 = dec_byte(d, next_byte, ctx);
    if (b1 == -2) return -2;
    if (b1 < 0) return JCS_FFFD;
    if (d->cs.kind == JCS_UTF16 && !d->bom_done) {
      d->bom_done = true;
      if (b0 == 0xfe && b1 == 0xff) continue;
      if (b0 == 0xff && b1 == 0xfe) {
        d->little = true;
        continue;
      }
    }
    return d->little ? (b0 | b1 << 8) : (b0 << 8 | b1);
  }
}

/* Decodes at least one more unit into the queue.  Returns 0, -1 at the end
 * of the input, -2 when reading failed. */
static int dec_fill(struct jcs_decoder *d, int (*next_byte)(void *), void *ctx)
{
  if (d->done) return -1;
  switch (d->cs.kind) {
  case JCS_UTF8: {
    int b = dec_byte(d, next_byte, ctx);
    if (b < 0) {
      if (b == -1) d->done = true;
      return b;
    }
    if (b < 0x80) {
      dq_push(d, (uint16_t)b);
      return 0;
    }
    unsigned lo, hi;
    int need = utf8_lead((unsigned)b, &lo, &hi);
    uint32_t cp = need == 1 ? (b & 0x1fu) : need == 2 ? (b & 0x0fu) : (b & 0x07u);
    for (int k = 0; k < need; ++k) {
      int c = dec_byte(d, next_byte, ctx);
      if (c == -2) return -2;
      if (c < 0 || (unsigned)c < lo || (unsigned)c > hi) {
        d->held = c;   /* not part of this sequence: it starts the next */
        need = -1;
        break;
      }
      cp = (cp << 6) | ((unsigned)c & 0x3fu);
      lo = 0x80;
      hi = 0xbf;
    }
    push_cp(d, need > 0 ? cp : JCS_FFFD);
    return 0;
  }
  case JCS_LATIN1:
  case JCS_ASCII: {
    int b = dec_byte(d, next_byte, ctx);
    if (b < 0) {
      if (b == -1) d->done = true;
      return b;
    }
    dq_push(d, d->cs.kind == JCS_ASCII && b >= 0x80 ? JCS_FFFD : (uint16_t)b);
    return 0;
  }
  case JCS_UTF16:
  case JCS_UTF16BE:
  case JCS_UTF16LE: {
    int u = dec_unit16(d, next_byte, ctx);
    if (u < 0) return u;
    if (u >= 0xd800 && u <= 0xdbff) {
      int l = dec_unit16(d, next_byte, ctx);
      if (l == -2) return -2;
      if (l >= 0xdc00 && l <= 0xdfff) {
        dq_push(d, (uint16_t)u);
        dq_push(d, (uint16_t)l);
      } else {
        /* A lone high surrogate is malformed; the unit after it is
         * decoded on its own next time. */
        dq_push(d, JCS_FFFD);
        if (l >= 0) d->held_unit = l;
      }
      return 0;
    }
    dq_push(d, u >= 0xdc00 && u <= 0xdfff ? JCS_FFFD : (uint16_t)u);
    return 0;
  }
  case JCS_NATIVE: {
    /* One byte at a time: the converter keeps a partial multi-byte
     * sequence in its own state until the byte that completes it. */
    for (;;) {
      int b = dec_byte(d, next_byte, ctx);
      if (b == -2) return -2;
      uint16_t units[16];
      size_t count = native_byte(d->conv, b, units);
      for (size_t i=0; i<count; i++) dq_push(d, units[i]);
      if (b < 0 && d->conv->count) continue;
      if (b < 0) {
        d->done = true;
        return d->qn ? 0 : -1;
      }
      if (d->qn) return 0;
    }
  }
  case JCS_UTF32:
  case JCS_UTF32BE:
  case JCS_UTF32LE: {
    for (;;) {
      int b[4];
      int got = 0;
      for (; got < 4; ++got) {
        int c = dec_byte(d, next_byte, ctx);
        if (c == -2) return -2;
        if (c < 0) break;
        b[got] = c;
      }
      if (got == 0) {
        d->done = true;
        return d->qn ? 0 : -1;
      }
      if (got < 4) {
        dq_push(d, JCS_FFFD);
        d->done = true;
        return 0;
      }
      uint32_t cp = d->little
        ? (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 |
          (uint32_t)b[3] << 24
        : (uint32_t)b[0] << 24 | (uint32_t)b[1] << 16 |
          (uint32_t)b[2] << 8 | (uint32_t)b[3];
      if (!d->bom_done) {
        d->bom_done = true;
        if (d->cs.kind == JCS_UTF32) {
          /* Auto mode starts big-endian, so a little-endian BOM is still
           * decoded as 0xFFFE0000 before the byte order is switched. */
          if (cp == 0x0000feffu) continue;
          if (cp == 0xfffe0000u) { d->little = true; continue; }
        } else if (cp == 0x0000feffu) {
          /* Explicit UTF-32BE/LE consumes a BOM in its fixed byte order. */
          continue;
        }
      }
      if (cp > 0x10ffffu || (cp >= 0xd800u && cp <= 0xdfffu)) cp = JCS_FFFD;
      push_cp(d, cp);
      return 0;
    }
  }
  }
  return -1;
}

int jcs_decoder_next(struct jcs_decoder *d, int (*next_byte)(void *ctx),
                     void *ctx)
{
  if (!d->qn) {
    int r = dec_fill(d, next_byte, ctx);
    if (r < 0 && !d->qn) return r;
  }
  return dq_pop(d);
}

struct jcs_encoder {
  struct jcs cs;
  struct native_converter *native;
  bool bom_written;
};
struct jcs_encoder *jcs_encoder_new(const struct jcs *cs)
{
  struct jcs_encoder *e=calloc(1,sizeof *e);
  if(!e)return NULL;
  e->cs=*cs;
  if(cs->kind==JCS_NATIVE) {
    e->native=native_open(cs->name,false);
    if(!e->native) { free(e); return NULL; }
  }
  return e;
}
void jcs_encoder_free(struct jcs_encoder *e)
{
  if(!e)return;
  native_close(e->native);
  free(e);
}
void jcs_encoder_reset(struct jcs_encoder *e)
{
  e->bom_written=false;
#ifndef _WIN32
  if(e->native) (void)iconv(e->native->handle,NULL,NULL,NULL,NULL);
#endif
}
struct jcs_coder_progress jcs_encoder_encode(struct jcs_encoder *e,
    const uint16_t *input,size_t count,uint8_t *output,size_t capacity,bool end)
{
  struct jcs_coder_progress r={0};
  if(e->cs.kind==JCS_UTF16 && count && !e->bom_written) {
    if(capacity<2) { r.result=JCS_OVERFLOW; return r; }
    output[r.produced++]=0xfe; output[r.produced++]=0xff;
    e->bom_written=true;
  }
  if(e->cs.kind==JCS_UTF32 && count && !e->bom_written) {
    if(capacity<4) { r.result=JCS_OVERFLOW; return r; }
    output[r.produced++]=0x00; output[r.produced++]=0x00;
    output[r.produced++]=0xfe; output[r.produced++]=0xff;
    e->bom_written=true;
  }
  while(r.consumed<count) {
    uint32_t cp=input[r.consumed];
    size_t width=1;
    if(cp>=0xd800 && cp<=0xdbff) {
      if(r.consumed+1==count && !end) return r;
      if(r.consumed+1==count || input[r.consumed+1]<0xdc00 || input[r.consumed+1]>0xdfff) {
        r.result=JCS_MALFORMED; r.error_length=1; return r;
      }
      cp=0x10000+((cp-0xd800)<<10)+(input[r.consumed+1]-0xdc00);
      width=2;
    } else if(cp>=0xdc00 && cp<=0xdfff) {
      r.result=JCS_MALFORMED; r.error_length=1; return r;
    }
    uint8_t bytes[8]; size_t n=0;
    switch(e->cs.kind) {
    case JCS_ASCII: case JCS_LATIN1:
      if(cp>(e->cs.kind==JCS_ASCII ? 0x7fU : 0xffU)) {
        r.result=JCS_UNMAPPABLE; r.error_length=width; return r;
      }
      bytes[n++]=(uint8_t)cp;
      break;
    case JCS_UTF8:
      n=put_cp((char *)bytes,cp);
      break;
    case JCS_UTF16: case JCS_UTF16BE: case JCS_UTF16LE:
      for(size_t j=0; j<width; ++j) {
        uint16_t unit=input[r.consumed+j];
        bool le=e->cs.kind==JCS_UTF16LE;
        bytes[n++]=(uint8_t)(unit>>(le ? 0 : 8));
        bytes[n++]=(uint8_t)(unit>>(le ? 8 : 0));
      }
      break;
    case JCS_UTF32: case JCS_UTF32BE: case JCS_UTF32LE: {
      bool le=e->cs.kind==JCS_UTF32LE;
      uint32_t v=cp>0x10ffffu ? 0xfffdu : cp;
      if(le) {
        bytes[n++]=(uint8_t)v; bytes[n++]=(uint8_t)(v>>8);
        bytes[n++]=(uint8_t)(v>>16); bytes[n++]=(uint8_t)(v>>24);
      } else {
        bytes[n++]=(uint8_t)(v>>24); bytes[n++]=(uint8_t)(v>>16);
        bytes[n++]=(uint8_t)(v>>8); bytes[n++]=(uint8_t)v;
      }
      break;
    }
    case JCS_NATIVE: {
#ifdef _WIN32
      WCHAR units[2];
      for(size_t j=0; j<width; ++j) units[j]=(WCHAR)input[r.consumed+j];
      BOOL substituted=FALSE;
      DWORD flags=e->native->cp==54936 ? 0 : WC_NO_BEST_FIT_CHARS;
      BOOL *used_default=e->native->cp==54936 ? NULL : &substituted;
      int size=WideCharToMultiByte(e->native->cp,flags,units,(int)width,NULL,0,NULL,used_default);
      if(!size || substituted) { r.result=JCS_UNMAPPABLE; r.error_length=width; return r; }
      if((size_t)size>capacity-r.produced) { r.result=JCS_OVERFLOW; return r; }
      if(!WideCharToMultiByte(e->native->cp,flags,units,(int)width,(char *)output+r.produced,size,NULL,used_default)) {
        r.result=JCS_CODER_FAILURE; return r;
      }
      r.produced+=(size_t)size;
#else
      /* iconv sees explicit little-endian units, independent of host endian.
       * It may emit a shift prefix before E2BIG without consuming the scalar;
       * retain both its state and those produced bytes on OVERFLOW. */
      char units[4],dummy;
      for(size_t j=0; j<width; ++j) {
        units[j*2]=(char)input[r.consumed+j];
        units[j*2+1]=(char)(input[r.consumed+j]>>8);
      }
      char *src=units,*dest=capacity ? (char *)output+r.produced : &dummy;
      size_t left=width*2,room=capacity-r.produced,initial=room;
      size_t rc=iconv(e->native->handle,&src,&left,&dest,&room);
      r.produced+=initial-room;
      if(rc==(size_t)-1) {
        r.result=errno==E2BIG ? JCS_OVERFLOW : errno==EILSEQ ? JCS_UNMAPPABLE : JCS_CODER_FAILURE;
        if(r.result==JCS_UNMAPPABLE) r.error_length=width;
        return r;
      }
      if(left) { r.result=JCS_CODER_FAILURE; return r; }
#endif
      r.consumed+=width;
      continue;
    }
    }
    if(n>capacity-r.produced) { r.result=JCS_OVERFLOW; return r; }
    if(n)memcpy(output+r.produced,bytes,n);
    r.produced+=n; r.consumed+=width;
  }
  return r;
}
struct jcs_coder_progress jcs_encoder_flush(struct jcs_encoder *e,uint8_t *output,size_t capacity)
{
  struct jcs_coder_progress r={0};
#ifndef _WIN32
  if(e->native) {
    char dummy,*dest=capacity ? (char *)output : &dummy;
    size_t left=capacity;
    size_t rc=iconv(e->native->handle,NULL,NULL,&dest,&left);
    r.produced=capacity-left;
    if(rc==(size_t)-1) r.result=errno==E2BIG ? JCS_OVERFLOW : JCS_CODER_FAILURE;
  }
#else
  (void)e; (void)output; (void)capacity;
#endif
  return r;
}

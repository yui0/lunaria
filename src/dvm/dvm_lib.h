/*
 * Copyright © 2026 Yuichiro Nakada / Project Lunaria
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#ifndef LUNARIA_DVM_LIB_H
#define LUNARIA_DVM_LIB_H

#include <string.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <math.h>
#include "../luna-ui/nanosvg.h"

/* ---- What the APK installer borrows (apk_signers.c, dvm_graphics.h) ---- */
/* False when an update is not signed by the installed APK's signer, rotated
 * keys included. Two APKs without readable certificates count as the same. */
bool dvm_apk_same_signer(const char *installed, const char *update, unsigned sdk);
/* RGBA of a WebP image (caller frees), or false when it is none. */
bool dvm_image_webp_decode(const unsigned char *data, size_t size, int *w, int *h, unsigned char **rgba);

/* ---- java.nio.charset ---- */

/*
 * java.nio.charset for the VM: turning bytes in a named charset into the
 * VM's string storage and back.
 *
 * Strings here are stored as UTF-8, except that a lone surrogate — which a
 * Java String can hold and UTF-8 cannot — is kept as its three-byte form
 * (WTF-8).  Everything below converts between that and the charset's bytes
 * with the rules a device applies:
 *
 *  - decoding never fails: malformed input becomes U+FFFD, one per maximal
 *    ill-formed subsequence (Unicode 3.9, the ICU/Android behaviour);
 *  - bulk encoding never fails: unrepresentable characters and lone
 *    surrogates use '?' in the historical String.getBytes() path, while
 *    malformed input sequences normalized by wtf8_cp() become U+FFFD.
 *    The stateful jcs_encoder_encode() path follows CodingErrorAction and
 *    uses U+FFFD as the UTF-16/UTF-32 replacement;
 *  - "UTF-16" and "UTF-32" read a byte-order mark (big-endian without one)
 *    and write a big-endian one.  Explicit UTF-16BE/LE and UTF-32BE/LE use
 *    their fixed byte order; UTF-32BE/LE also consume a matching BOM.
 *
 * UTF-8, ISO-8859-1, US-ASCII and the UTF-16/UTF-32 families are done here;
 * every other charset (GBK, Shift_JIS, EUC-KR, Big5, windows-125x …) goes
 * through the platform code-page API on Windows and iconv on Linux/macOS.
 */


enum jcs_kind {
  JCS_UTF8,
  JCS_LATIN1,
  JCS_ASCII,
  JCS_UTF16,      /* BOM-detecting on decode, BOM + big-endian on encode */
  JCS_UTF16BE,
  JCS_UTF16LE,
  JCS_UTF32,      /* BOM-detecting on decode, BOM + big-endian on encode */
  JCS_UTF32BE,
  JCS_UTF32LE,
  JCS_NATIVE,
};

struct jcs {
  enum jcs_kind kind;
  char name[64];   /* Java's canonical name, what Charset.name() returns */
};

/* Charset.isSupported's name syntax: letters, digits and "-+:_.", starting
 * with a letter or digit.  A name that fails this is an
 * IllegalCharsetNameException rather than an unsupported charset. */
bool jcs_name_legal(const char *name);

/* Resolves a charset name or alias (case-insensitive).  False when no
 * charset of that name exists. */
bool jcs_lookup(const char *name, struct jcs *out);

/* The platform default charset, UTF-8 on Android. */
void jcs_default(struct jcs *out);

/* Bytes in `cs` to WTF-8.  The result is NUL-terminated; *out_len excludes
 * the terminator.  NULL only when memory runs out. */
char *jcs_decode(const struct jcs *cs, const uint8_t *in, size_t n,
                 size_t *out_len);

/* WTF-8 to bytes in `cs`.  NULL only when memory runs out. */
uint8_t *jcs_encode(const struct jcs *cs, const char *wtf8, size_t n,
                    size_t *out_len);

/* UTF-16 code units to WTF-8: surrogate pairs become one four-byte sequence,
 * a lone surrogate its three-byte form.  `out` needs 3 * n bytes; returns the
 * bytes written (no terminator). */
size_t jcs_utf16_to_wtf8(const uint16_t *u, size_t n, char *out);

/* Decode n little-endian bytes to owned, terminated WTF-8, preserving lone surrogates. */
char *jcs_utf16le_string(const uint8_t *in, size_t n);

/* WTF-8 to UTF-16 code units. `out` needs n units, or may be NULL to count. */
size_t jcs_wtf8_to_utf16(const char *s, size_t n, uint16_t *out);

/* Java String.hashCode over the UTF-16 units represented by WTF-8. */
int32_t jcs_wtf8_hash(const char *s, size_t n);

/* A decoder for a byte stream (InputStreamReader): bytes are pulled from
 * the caller one at a time and UTF-16 units come out in order. */
struct jcs_decoder;

struct jcs_decoder *jcs_decoder_new(const struct jcs *cs);
void jcs_decoder_free(struct jcs_decoder *d);

/* The next UTF-16 unit.  `next_byte` returns the next byte (0..255), -1 at
 * the end of the input, or -2 when reading failed; a -2 is passed straight
 * back.  Returns -1 once the input is exhausted and every unit delivered. */
int jcs_decoder_next(struct jcs_decoder *d, int (*next_byte)(void *ctx),
                     void *ctx);

/* Incremental UTF-16 encoding. Errors leave the offending units unconsumed;
 * an unfinished high surrogate is underflow until end_of_input. Native
 * converters retain shift state across calls and flush it explicitly. */
enum jcs_coder_result { JCS_UNDERFLOW, JCS_OVERFLOW, JCS_MALFORMED, JCS_UNMAPPABLE, JCS_CODER_FAILURE };
struct jcs_encoder;
struct jcs_coder_progress {
  size_t consumed, produced, error_length;
  enum jcs_coder_result result;
};
struct jcs_encoder *jcs_encoder_new(const struct jcs *cs);
void jcs_encoder_free(struct jcs_encoder *encoder);
void jcs_encoder_reset(struct jcs_encoder *encoder);
struct jcs_coder_progress jcs_encoder_encode(struct jcs_encoder *encoder,
    const uint16_t *input,size_t count,uint8_t *output,size_t capacity,bool end_of_input);
struct jcs_coder_progress jcs_encoder_flush(struct jcs_encoder *encoder,uint8_t *output,size_t capacity);

/* ---- java.util.regex engine ---- */

/* A java.util.regex engine.
 *
 * The VM used to translate Java patterns into POSIX ERE and hand them to the
 * host's regcomp()/regexec().  That is not the same language: POSIX ERE has no
 * reluctant quantifier, no lookaround, no backreference, no \b, no \A/\z, and
 * leftmost-longest instead of Java's leftmost-first semantics.  Every one of
 * those differences is silent — the translation either drops the construct or
 * refuses the pattern, and app code sees a PatternSyntaxException or, worse, a
 * match of the wrong extent.  `(.*?)` — the single most common idiom in
 * hand-written parsers — came out as a greedy `(.*)`.
 *
 * So this is a backtracking matcher written against Java's grammar directly.
 * It works over UTF-8 and reports byte offsets, which is what the VM's string
 * objects are; the callers convert when they have to.
 *
 * The engine is self-contained: it depends on nothing from the VM, so it can
 * be tested on its own (test/regex_test.c). */


/* Pattern flag bits, spelled exactly as java.util.regex.Pattern does, so a
 * guest's Pattern.compile(s, flags) passes its int through untouched. */
enum {
  RX_UNIX_LINES               = 0x01,
  RX_CASE_INSENSITIVE         = 0x02,
  RX_COMMENTS                 = 0x04,
  RX_MULTILINE                = 0x08,
  RX_LITERAL                  = 0x10,
  RX_DOTALL                   = 0x20,
  RX_UNICODE_CASE             = 0x40,
  RX_CANON_EQ                 = 0x80,
  RX_UNICODE_CHARACTER_CLASS  = 0x100,
};

struct rx;

/* Compile `pattern`.  On failure returns NULL and, when `err` is non-NULL,
 * points it at a static-lifetime-free heap string describing the problem in
 * the shape java.util.regex.PatternSyntaxException wants; the caller frees. */
struct rx *rx_compile(const char *pattern, int flags, char **err);
void rx_free(struct rx *re);

/* The pattern text as it was handed to rx_compile(). */
const char *rx_source(const struct rx *re);
int rx_flags(const struct rx *re);
/* Number of capturing groups, not counting group 0. */
int rx_group_count(const struct rx *re);
/* Index of a named group, or -1. */
int rx_group_index(const struct rx *re, const char *name);

/* Search `text[0..len)` for a match starting at or after `from`.
 *
 * `caps` receives 2*(rx_group_count()+1) byte offsets — start/end per group,
 * -1/-1 for a group that did not participate.  `ncaps` is the number of ints
 * `caps` can hold; groups beyond it are simply not reported.
 *
 * `anchor_start` requires the match to begin exactly at `from` (lookingAt);
 * `anchor_end` requires it to end at `len` (matches()).  `from` also fixes
 * where \G matches. */
bool rx_search(const struct rx *re, const char *text, size_t len, size_t from,
               int *caps, int ncaps, bool anchor_start, bool anchor_end);

/* A bounded compiled-pattern cache, so String.matches()/replaceAll() in a loop
 * do not recompile (and, since builtin objects have no finalizer, leak) once
 * per call.  rx_cached() hands out a reference; give it back with
 * rx_cached_release(), which frees the pattern if the table had no room for
 * it.  Never call rx_free() on a pattern from rx_cached(). */
const struct rx *rx_cached(const char *pattern, int flags, char **err);
void rx_cached_release(const struct rx *re);

/* ---- calendar arithmetic ---- */
/* MPL-2.0. Calendar state and arithmetic, shared by Android class adapters.
 * No VM objects, locale library, or host-specific date representation. */
enum {
  LC_ERA,LC_YEAR,LC_MONTH,LC_WEEK_OF_YEAR,LC_WEEK_OF_MONTH,LC_DATE,
  LC_DAY_OF_YEAR,LC_DAY_OF_WEEK,LC_DAY_OF_WEEK_IN_MONTH,LC_AM_PM,LC_HOUR,
  LC_HOUR_OF_DAY,LC_MINUTE,LC_SECOND,LC_MILLISECOND,LC_ZONE_OFFSET,
  LC_DST_OFFSET,LC_YEAR_WOY,LC_DOW_LOCAL,LC_EXTENDED_YEAR,LC_JULIAN_DAY,
  LC_MILLISECONDS_IN_DAY,LC_IS_LEAP_MONTH,LC_COUNT
};
enum {LC_OK, LC_FIELD_ERROR, LC_RANGE_ERROR, LC_ZONE_ERROR, LC_UNSUPPORTED};
#define LC_DAY INT64_C(86400000)
#define LC_EPOCH_JD INT64_C(2440588)
#define LC_MIN_MS INT64_C(-184303902528000000)
#define LC_MAX_MS ((INT64_C(0x7f000000)-LC_EPOCH_JD)*LC_DAY)
struct lc_zone {
  void *context;
  bool (*offset)(void *,int64_t,int32_t *,int32_t *);
  bool (*resolve)(void *,int64_t,int,int,bool,int64_t *);
};
struct lc_calendar {
  int32_t fields[LC_COUNT];
  uint32_t stamps[LC_COUNT],next_stamp;
  int64_t millis,cutover;
  unsigned first_day,min_days;
  int repeated,skipped;
  bool icu,buddhist,lenient,time_valid,fields_valid,virtual_fields;
};
void lc_init(struct lc_calendar *,bool icu,bool buddhist,unsigned first,unsigned minimal);
int lc_set_millis(struct lc_calendar *,int64_t);
int lc_get_millis(struct lc_calendar *,const struct lc_zone *,int64_t *);
int lc_get(struct lc_calendar *,const struct lc_zone *,int,int32_t *);
int lc_set(struct lc_calendar *,const struct lc_zone *,int,int32_t);
int lc_clear(struct lc_calendar *,const struct lc_zone *,int); /* -1 = all */
bool lc_is_set(const struct lc_calendar *,int);
int lc_add(struct lc_calendar *,const struct lc_zone *,int,int32_t);
int lc_roll(struct lc_calendar *,const struct lc_zone *,int,int32_t);
int lc_limit(struct lc_calendar *,const struct lc_zone *,int,int,int32_t *);
int64_t lc_floor(int64_t,int64_t);
int64_t lc_civil_day(int64_t,unsigned,unsigned,bool gregorian);
void lc_day_civil(int64_t,bool gregorian,int64_t *,unsigned *,unsigned *);

/* ---- Porter-Duff / separable blend modes ---- */
/* MPL-2.0. Android/Skia blend modes on straight ARGB pixels. */
static inline float luna_blend_lum(const float c[3])
{
  return .3f*c[0]+.59f*c[1]+.11f*c[2];
}
static inline float luna_blend_sat(const float c[3])
{
  return fmaxf(c[0],fmaxf(c[1],c[2]))-fminf(c[0],fminf(c[1],c[2]));
}
static inline void luna_blend_set_lum(float c[3],float lum)
{
  float delta=lum-luna_blend_lum(c);
  for(int i=0; i<3; ++i)c[i]+=delta;
  float n=fminf(c[0],fminf(c[1],c[2])),x=fmaxf(c[0],fmaxf(c[1],c[2]));
  if(n<0)for(int i=0; i<3; ++i)c[i]=lum+(c[i]-lum)*lum/(lum-n);
  if(x>1)for(int i=0; i<3; ++i)c[i]=lum+(c[i]-lum)*(1-lum)/(x-lum);
}
static inline void luna_blend_set_sat(float c[3],float sat)
{
  int order[3]= {0,1,2};
  for(int i=0; i<2; ++i)for(int j=i+1; j<3; ++j)if(c[order[i]]>c[order[j]]) {
        int v=order[i];
        order[i]=order[j];
        order[j]=v;
      }
  int lo=order[0],mid=order[1],hi=order[2];
  if(c[hi]>c[lo]) {
    c[mid]=(c[mid]-c[lo])*sat/(c[hi]-c[lo]);
    c[hi]=sat;
  }
  else {
    c[mid]=c[hi]=0;
  }
  c[lo]=0;
}
static inline uint32_t luna_blend_argb(uint32_t source,uint32_t destination,int mode)
{
  if(mode==5) {
    unsigned alpha=((source>>24)*(destination>>24)+127)/255;
    return alpha ? (source&0xffffffu)|(alpha<<24) : 0;
  }
  float sa=(source>>24)/255.f,da=(destination>>24)/255.f,s[3],d[3],p[3]= {0},a=0,fs=0,fd=0;
  for(int i=0; i<3; ++i) {
    s[i]=((source>>(16-8*i))&255)/255.f;
    d[i]=((destination>>(16-8*i))&255)/255.f;
  }
  switch(mode) {
  case 0:
    break;
  case 1:
    fs=1;
    break;
  case 2:
    fd=1;
    break;
  case 3:
    fs=1;
    fd=1-sa;
    break;
  case 4:
    fs=1-da;
    fd=1;
    break;
  case 5:
    fs=da;
    break;
  case 6:
    fd=sa;
    break;
  case 7:
    fs=1-da;
    break;
  case 8:
    fd=1-sa;
    break;
  case 9:
    fs=da;
    fd=1-sa;
    break;
  case 10:
    fs=1-da;
    fd=sa;
    break;
  case 11:
    fs=1-da;
    fd=1-sa;
    break;
  }
  if(mode<=11) {
    a=sa*fs+da*fd;
    for(int i=0; i<3; ++i)p[i]=s[i]*sa*fs+d[i]*da*fd;
  }
  else if(mode==12) {
    a=fminf(1,sa+da);
    for(int i=0; i<3; ++i)p[i]=fminf(1,s[i]*sa+d[i]*da);
  }
  else if(mode==13) {
    a=sa*da;
    for(int i=0; i<3; ++i)p[i]=s[i]*d[i]*a;
  }
  else {
    float b[3];
    a=sa+da-sa*da;
    if(mode>=25) {
      for(int i=0; i<3; ++i)b[i]=(mode==25 || mode==27) ? s[i] : d[i];
      if(mode==25)luna_blend_set_sat(b,luna_blend_sat(d));
      if(mode==26)luna_blend_set_sat(b,luna_blend_sat(s));
      luna_blend_set_lum(b,mode==28 ? luna_blend_lum(s) : luna_blend_lum(d));
    } else for(int i=0; i<3; ++i) {
        float x=s[i],y=d[i];
        switch(mode) {
        case 14:
          b[i]=x+y-x*y;
          break;
        case 15:
          b[i]=y<=.5f ? 2*x*y : 1-2*(1-x)*(1-y);
          break;
        case 16:
          b[i]=fminf(x,y);
          break;
        case 17:
          b[i]=fmaxf(x,y);
          break;
        case 18:
          b[i]=y<=0.0f ? 0.0f : x>=1.0f ? 1.0f : fminf(1.0f,y/(1.0f-x));
          break;
        case 19:
          b[i]=y>=1.0f ? 1.0f : x<=0.0f ? 0.0f : 1.0f-fminf(1.0f,(1.0f-y)/x);
          break;
        case 20:
          b[i]=x<=.5f ? 2*x*y : 1-2*(1-x)*(1-y);
          break;
        case 21: {
          float z=y<=.25f ? ((16*y-12)*y+4)*y : sqrtf(y);
          b[i]=x<=.5f ? y-(1-2*x)*y*(1-y) : y+(2*x-1)*(z-y);
          break;
        }
        case 22:
          b[i]=fabsf(y-x);
          break;
        case 23:
          b[i]=x+y-2*x*y;
          break;
        default:
          b[i]=x*y;
          break;
        }
      }
    for(int i=0; i<3; ++i)p[i]=s[i]*sa*(1-da)+d[i]*da*(1-sa)+b[i]*sa*da;
  }
  if(!(a>0))return 0;
  uint32_t result=(uint32_t)lroundf(fminf(1,a)*255)<<24;
  if(!(result>>24))return 0;
  for(int i=0; i<3; ++i)result|=(uint32_t)lroundf(fmaxf(0,fminf(1,p[i]/a))*255)<<(16-8*i);
  return result;
}
static inline uint32_t canvas_src_over(uint32_t src,uint32_t dst,bool opaque)
{
  unsigned sa=src>>24,da=opaque ? 255 : dst>>24;
  if (sa==255) return src;
  if (!sa) return opaque ? dst|0xff000000u : dst;
  /* Over a fully transparent pixel the divisor is sa*255 and each channel
   * divides out to itself: the result is the source, exactly. */
  if (!da) return src;
  if (da==255) {
    /* With an opaque destination the alpha denominator is 255 squared.
     * Cancel one factor before rounding. Each packed 16-bit lane holds
     * a channel's weighted sum (at most 65025), so red/blue cannot carry
     * into one another. (n+128+((n+128)>>8))>>8 rounds n/255 exactly. */
    const unsigned inv=255-sa;
    uint32_t rb=(src&0x00ff00ffu)*sa+(dst&0x00ff00ffu)*inv+0x00800080u;
    rb=((rb+((rb>>8)&0x00ff00ffu))>>8)&0x00ff00ffu;
    unsigned green=((src>>8)&255)*sa+((dst>>8)&255)*inv+128;
    green=(green+(green>>8))>>8;
    return 0xff000000u|rb|(green<<8);
  }
  unsigned alpha=sa*255+da*(255-sa);
  uint32_t result=((alpha+127)/255)<<24;
  for(int shift=0; shift<=16; shift+=8) {
    unsigned value=((src>>shift)&255)*sa*255+((dst>>shift)&255)*da*(255-sa);
    result|=((value+alpha/2)/alpha)<<shift;
  }
  return result;
}

/* Coverage interpolates the composited premultiplied result with the
 * destination. Scaling source alpha alone is incorrect for CLEAR/SRC/IN. */
static inline uint32_t canvas_blend(uint32_t src,uint32_t dst,int mode,unsigned coverage,bool opaque)
{
  if(!coverage) return opaque ? dst|0xff000000u : dst;
  if(mode==3) {
    src=(src&0xffffffu)|((((src>>24)*coverage+127)/255)<<24);
    return canvas_src_over(src,dst,opaque);
  }
  if(!opaque && (mode==6 || mode==8)) {
    /* DST_IN / DST_OUT scale the destination's alpha and leave its colour:
     * rounded-corner masks over every thumbnail, integers rather than the
     * general float blend. */
    unsigned sa=src>>24,da=dst>>24;
    unsigned ra=mode==6 ? (da*sa+127)/255 : (da*(255-sa)+127)/255;
    unsigned alpha=ra*coverage+da*(255-coverage);
    if(!alpha) return 0;
    return (dst&0xffffffu)|(((alpha+127)/255)<<24);
  }
  if(opaque) dst|=0xff000000u;
  uint32_t result=luna_blend_argb(src,dst,mode);
  unsigned ra=result>>24,da=dst>>24;
  unsigned alpha=ra*coverage+da*(255-coverage);
  if(!alpha) return opaque ? 0xff000000u : 0;
  uint32_t output=opaque ? 0xff000000u : ((alpha+127)/255)<<24;
  for(int shift=0; shift<=16; shift+=8) {
    unsigned value=((result>>shift)&255)*ra*coverage+((dst>>shift)&255)*da*(255-coverage);
    unsigned divisor=opaque ? 255*255 : alpha;
    output|=((value+divisor/2)/divisor)<<shift;
  }
  return output;
}

/* The row forms below give exactly what canvas_src_over gives pixel by pixel.
 * They look at a few pixels at a time: most of a layer or a view's picture is
 * transparent, most of the rest is opaque, and over an opaque destination the
 * blend has no branches, so the compiler can vectorise it. */
enum { CANVAS_ROW_STEP=16 };
static inline uint32_t canvas_over_opaque(uint32_t src,uint32_t dst)
{
  const uint32_t sa=src>>24,inv=255-sa;
  uint32_t rb=(src&0x00ff00ffu)*sa+(dst&0x00ff00ffu)*inv+0x00800080u;
  uint32_t g=((src>>8)&255)*sa+((dst>>8)&255)*inv+128;
  rb=((rb+((rb>>8)&0x00ff00ffu))>>8)&0x00ff00ffu;
  g=(g+(g>>8))>>8;
  return 0xff000000u|rb|(g<<8);
}
static inline void canvas_over_row(uint32_t *restrict dst,const uint32_t *restrict src,size_t n,bool opaque)
{
  size_t i=0;
  for(; i+CANVAS_ROW_STEP<=n; i+=CANVAS_ROW_STEP) {
    uint32_t any=0,all=0xffffffffu,under=opaque ? 0xffffffffu : 0xff000000u;
    for(int k=0; k<CANVAS_ROW_STEP; ++k) {
      any|=src[i+k];
      all&=src[i+k];
      if(!opaque) under&=dst[i+k];
    }
    if(!(any>>24) && !opaque) continue;
    if(all>>24==255) memcpy(dst+i,src+i,CANVAS_ROW_STEP*sizeof *dst);
    else if(under>>24==255) for(int k=0; k<CANVAS_ROW_STEP; ++k) dst[i+k]=canvas_over_opaque(src[i+k],dst[i+k]);
    else for(int k=0; k<CANVAS_ROW_STEP; ++k) dst[i+k]=canvas_src_over(src[i+k],dst[i+k],opaque);
  }
  for(; i<n; ++i) dst[i]=canvas_src_over(src[i],dst[i],opaque);
}
/* canvas_blend of one colour and coverage over a run of pixels. */
static inline void canvas_blend_run(uint32_t *dst,size_t n,uint32_t src,int mode,unsigned coverage,bool opaque)
{
  size_t i=0;
  if(mode==3) {
    const uint32_t sa=((src>>24)*coverage+127)/255;
    src=(src&0xffffffu)|(sa<<24);
    if(sa==255) {
      for(; i<n; ++i) dst[i]=src;
      return;
    }
    if(!sa && !opaque) return;
    for(; i+CANVAS_ROW_STEP<=n; i+=CANVAS_ROW_STEP) {
      uint32_t under=opaque ? 0xffffffffu : 0xff000000u;
      if(!opaque) for(int k=0; k<CANVAS_ROW_STEP; ++k) under&=dst[i+k];
      if(under>>24==255) for(int k=0; k<CANVAS_ROW_STEP; ++k) dst[i+k]=canvas_over_opaque(src,dst[i+k]);
      else for(int k=0; k<CANVAS_ROW_STEP; ++k) dst[i+k]=canvas_src_over(src,dst[i+k],opaque);
    }
    for(; i<n; ++i) dst[i]=canvas_src_over(src,dst[i],opaque);
    return;
  }
  if(mode==6 && coverage==255 && !opaque) {
    /* DST_IN: a fade or a rounded corner over a whole layer. */
    const uint32_t sa=src>>24;
    if(sa!=255) for(; i<n; ++i) {
      const uint32_t alpha=((dst[i]>>24)*sa+127)/255;
      dst[i]=alpha ? (dst[i]&0xffffffu)|(alpha<<24) : 0;
    }
    return;
  }
  for(; i<n; ++i) dst[i]=canvas_blend(src,dst[i],mode,coverage,opaque);
}

/* ---- Path geometry ---- */
/* Shared C geometry for Android Path and VectorDrawable. */
typedef struct luna_path {
  NSVGpath *first, *last, *spare;
  size_t capacity;
  int fill;
  bool after_close;
} luna_path;
void luna_path_free(void *path);
void luna_path_clear(luna_path *path,bool reset_fill);
void luna_path_rewind(luna_path *path);
bool luna_path_move(luna_path *path,float x,float y);
bool luna_path_line(luna_path *path,float x,float y);
bool luna_path_cubic(luna_path *path,const float points[6]);
bool luna_path_quad(luna_path *path,float x1,float y1,float x2,float y2);
bool luna_path_close(luna_path *path);
/* True (and the rectangle) for a path that is exactly one axis-aligned rectangle. */
bool luna_path_as_rect(const luna_path *path,float rect[4]);
bool luna_path_append(luna_path *path,const luna_path *other,const float *matrix);
bool luna_path_transform(luna_path *path,const float matrix[9]);
bool luna_path_arc(luna_path *path,const float rect[4],float start,float sweep,bool move);
bool luna_path_round_rect(luna_path *path,const float rect[4],const float radii[8],bool counterclockwise);
/* The path as Skia stores it: verbs in drawing order (0 move, 4 cubic, 5 close) and the
 * x,y points they consume.  A luna_path keeps cubics only, so a line comes back as the
 * cubic that draws the same stroke.  The caller frees both arrays. */
bool luna_path_skia_export(const luna_path *path,float **points,size_t *npoints,
                           unsigned char **verbs,size_t *nverbs);
bool luna_path_parse(luna_path *path,const char *data);
bool luna_path_trim(luna_path *out,const luna_path *path,float start,float end,float offset);
void luna_path_bounds(const luna_path *path,float bounds[4]);
/* Android Path.Op order: difference, intersection, union, XOR, reverse
 * difference. Failure leaves out unchanged; either input may alias out. */
bool luna_path_boolean(luna_path *out,const luna_path *a,const luna_path *b,int operation);
typedef struct luna_path_measure luna_path_measure;
luna_path_measure *luna_path_measure_new(void);
void luna_path_measure_free(void *measure);
bool luna_path_measure_set(luna_path_measure *measure,const luna_path *path,bool force_closed);
float luna_path_measure_length(const luna_path_measure *measure);
bool luna_path_measure_closed(const luna_path_measure *measure);
/* next/segment return -1 for allocation failure, 0 for no result, 1 for success. */
int luna_path_measure_next(luna_path_measure *measure);
bool luna_path_measure_sample(const luna_path_measure *measure,float distance,float pos[2],float tangent[2]);
int luna_path_measure_segment(const luna_path_measure *measure,float start,float stop,luna_path *dst,bool move);
/* Fraction/x/y triples, owned by caller. Moves retain the same fraction. */
float *luna_path_approximate(const luna_path *path,float error,size_t *count);
/* RGBA mask, with top-left origin; free() by caller. Matrix is row-major. */
unsigned char *luna_path_mask(const luna_path *path,int w,int h,const float matrix[9],
                              int style,float stroke,int cap,int join,float miter,bool aa);

/* ---- Raster worker pool ---- */

#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>

/* Native pixel rows only: callbacks must not enter Java, allocate VM objects,
 * or change shared Canvas state. The owner waits before exposing the bitmap.
 * Each VM owns and joins its workers, including on repeated create/destroy. */
typedef void (*luna_raster_rows_fn)(void *, int, int);
struct luna_raster_jobs {
  pthread_mutex_t dispatch, mutex;
  pthread_cond_t ready, done;
  pthread_t threads[3];
  unsigned count, remaining, generation;
  bool stopping;
  atomic_int next;
  int end, grain;
  luna_raster_rows_fn rows;
  void *context;
};
static inline void luna_raster_work(struct luna_raster_jobs *jobs)
{
  for (;;) {
    int begin = atomic_fetch_add_explicit(&jobs->next, jobs->grain, memory_order_relaxed);
    if (begin >= jobs->end) break;
    int end = jobs->end - begin < jobs->grain ? jobs->end : begin + jobs->grain;
    jobs->rows(jobs->context, begin, end);
  }
}
static inline void *luna_raster_worker(void *arg)
{
  struct luna_raster_jobs *jobs = arg;
  unsigned generation = 0;
  pthread_mutex_lock(&jobs->mutex);
  for (;;) {
    while (!jobs->stopping && generation == jobs->generation)
      pthread_cond_wait(&jobs->ready, &jobs->mutex);
    if (jobs->stopping) break;
    generation = jobs->generation;
    pthread_mutex_unlock(&jobs->mutex);
    luna_raster_work(jobs);
    pthread_mutex_lock(&jobs->mutex);
    if (!--jobs->remaining) pthread_cond_signal(&jobs->done);
  }
  pthread_mutex_unlock(&jobs->mutex);
  return NULL;
}
static inline struct luna_raster_jobs *luna_raster_jobs_create(unsigned workers)
{
  if (!workers) return NULL;
  struct luna_raster_jobs *jobs = calloc(1, sizeof *jobs);
  if (!jobs) return NULL;
  if (pthread_mutex_init(&jobs->dispatch, NULL)) goto fail;
  if (pthread_mutex_init(&jobs->mutex, NULL)) goto dispatch;
  if (pthread_cond_init(&jobs->ready, NULL)) goto mutex;
  if (pthread_cond_init(&jobs->done, NULL)) goto ready;
  atomic_init(&jobs->next, 0);
  if (workers > 3) workers = 3;
  while (jobs->count < workers) {
    if (pthread_create(&jobs->threads[jobs->count], NULL, luna_raster_worker, jobs)) break;
    ++jobs->count;
  }
  return jobs;
ready:
  pthread_cond_destroy(&jobs->ready);
mutex:
  pthread_mutex_destroy(&jobs->mutex);
dispatch:
  pthread_mutex_destroy(&jobs->dispatch);
fail:
  free(jobs);
  return NULL;
}
static inline void luna_raster_jobs_run(struct luna_raster_jobs *jobs,
                                  luna_raster_rows_fn rows, void *context,
                                  int begin, int end)
{
  if (begin >= end) return;
  if (!jobs || !jobs->count || end - begin < 16) {
    rows(context, begin, end);
    return;
  }
  pthread_mutex_lock(&jobs->dispatch);
  pthread_mutex_lock(&jobs->mutex);
  jobs->rows = rows;
  jobs->context = context;
  jobs->end = end;
  int chunks = (int)(jobs->count + 1) * 2;
  jobs->grain = ((end - begin + chunks - 1) / chunks + 7) & ~7;
  atomic_store_explicit(&jobs->next, begin, memory_order_relaxed);
  jobs->remaining = jobs->count;
  ++jobs->generation;
  pthread_cond_broadcast(&jobs->ready);
  pthread_mutex_unlock(&jobs->mutex);
  luna_raster_work(jobs);
  pthread_mutex_lock(&jobs->mutex);
  while (jobs->remaining) pthread_cond_wait(&jobs->done, &jobs->mutex);
  pthread_mutex_unlock(&jobs->mutex);
  pthread_mutex_unlock(&jobs->dispatch);
}
static inline void luna_raster_jobs_destroy(struct luna_raster_jobs *jobs)
{
  if (!jobs) return;
  pthread_mutex_lock(&jobs->dispatch);
  pthread_mutex_lock(&jobs->mutex);
  jobs->stopping = true;
  pthread_cond_broadcast(&jobs->ready);
  pthread_mutex_unlock(&jobs->mutex);
  for (unsigned i = 0; i < jobs->count; ++i) pthread_join(jobs->threads[i], NULL);
  pthread_mutex_unlock(&jobs->dispatch);
  pthread_cond_destroy(&jobs->done);
  pthread_cond_destroy(&jobs->ready);
  pthread_mutex_destroy(&jobs->mutex);
  pthread_mutex_destroy(&jobs->dispatch);
  free(jobs);
}

#endif /* LUNARIA_DVM_LIB_H */

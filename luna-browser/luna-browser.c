/*
 * Copyright © 2026 Yuichiro Nakada / Project Lunaria
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

/*
 * luna-browser — a small web engine: luna-ui lays out and paints the
 * document, QuickJS runs its scripts.  C11.
 *
 * One process is one page.  It is driven three ways, plus the window:
 *
 *   luna-browser --remote-debugging-pipe [--user-data-dir=DIR] [URL]
 *       Headless, speaking the Chrome DevTools Protocol subset an embedder
 *       needs (targets, navigation, screenshots, input, Runtime.evaluate,
 *       bindings) as NUL-terminated JSON on file descriptors 3 (in) and
 *       4 (out) — the same pipe Chromium's --remote-debugging-pipe uses, so
 *       an embedder that drives Chrome drives this unchanged.
 *   luna-browser --screenshot[=FILE] [--window-size=W,H] URL
 *       Headless: load, let timers settle, write a PNG, exit.
 *   luna-browser [--window-size=W,H] [URL]        (built with GLFW)
 *       A browser window: address bar, back/forward/reload.  The page runs
 *       in a child in the first mode; this process draws the toolbar and
 *       the frames the child streams (Page.startScreencast).
 *       Keys: Ctrl+L / F6 address bar, Ctrl+R / F5 reload, Alt+Left/Right.
 *
 * The document *is* luna-ui's element tree: scripts mutate it through the
 * luna_dom_* API, so there is no second DOM to keep in sync and no reparse.
 * The DOM/event/timer/network surface scripts see is luna-browser.js, run by
 * QuickJS on top of the small native API installed below as `__lb`.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#ifndef LB_WINDOW
#define LUNA_UI_NO_PLATFORM
#endif
#define LUNA_UI_NANOSVG
#define LUNA_UI_IMPLEMENTATION
#include "luna-ui.h"

#include "quickjs.h"
#ifdef LB_ICU
#include <unicode/ubrk.h>
#include <unicode/udat.h>
#include <unicode/udatpg.h>
#include <unicode/ufieldpositer.h>
#include <unicode/uloc.h>
#include <unicode/ustring.h>
#endif
#include <dlfcn.h>
#include <iconv.h>
#ifdef __APPLE__
#include <CoreText/CoreText.h>
#include <mach-o/dyld.h>
#endif
#include <pthread.h>

/* WebP, which stb_image does not read (Bing's picture of the day, among others). */
#include "thirdparty/cats_webp.h"
#include "lb_media.h"

static int is_webp(const unsigned char *b, size_t n)
{
  return n > 12 && !memcmp(b, "RIFF", 4) && !memcmp(b + 8, "WEBP", 4);
}

/* Bundled WebP decoder: VP8 (lossy, with ALPH) first, then VP8L (lossless).
 * Returns malloc'd RGBA, or NULL when the image is unsupported or too large. */
static unsigned char *lb_webp_rgba(const unsigned char *bytes, size_t len, unsigned *w, unsigned *h)
{
  uint8_t *rgba = NULL;
  int alpha = 0;
  *w = *h = 0;
  if (cats_webp_lossy_decode(bytes, len, &rgba, w, h, &alpha) != 0 || !rgba) {
    free(rgba);
    rgba = NULL;
    size_t rgba_bytes = 0;
    cats_webp_info info;
    if (cats_webp_decode(bytes, len, &rgba, &rgba_bytes, &info) != 0 || !rgba) {
      free(rgba);
      return NULL;
    }
    *w = info.width;
    *h = info.height;
  }
  if (!*w || !*h || *w > 16384 || *h > 16384 || (size_t)*w * *h > ((size_t)1 << 27)) {
    free(rgba);
    *w = *h = 0;
    return NULL;
  }
  return rgba;
}

static pthread_once_t g_webp_once = PTHREAD_ONCE_INIT;
static int (*g_webp_info)(const unsigned char *, size_t, int *, int *);
static unsigned char *(*g_webp_decode)(const unsigned char *, size_t, unsigned char *, size_t, int);

static void webp_decoder_init(void)
{
  if (getenv("LUNA_BROWSER_SOFTWARE_WEBP")) return;
  static const char *names[] = { "libwebp.so.7", "libwebp.so", NULL };
  for (int i = 0; names[i]; ++i) {
    void *lib = dlopen(names[i], RTLD_LAZY | RTLD_LOCAL);
    if (!lib) continue;
    g_webp_info = dlsym(lib, "WebPGetInfo");
    g_webp_decode = dlsym(lib, "WebPDecodeRGBAInto");
    if (g_webp_info && g_webp_decode) return; /* keep the library loaded */
    g_webp_info = NULL;
    g_webp_decode = NULL;
    dlclose(lib);
  }
}

static unsigned char *lb_decode_webp(const unsigned char *bytes, size_t len, int *w, int *h)
{
  if (!is_webp(bytes, len)) return NULL;
  /* Use the system's SIMD decoder when installed, retaining the bundled
   * decoder for systems without libwebp. Decode into malloc-owned memory so
   * the renderer keeps its existing free() ownership contract. */
  pthread_once(&g_webp_once, webp_decoder_init);
  int nw = 0, nh = 0;
  if (g_webp_info && g_webp_info(bytes, len, &nw, &nh) && nw > 0 && nh > 0 &&
      nw <= 16384 && nh <= 16384 && (size_t)nw * nh <= ((size_t)1 << 27)) {
    size_t size = (size_t)nw * nh * 4;
    unsigned char *pixels = malloc(size);
    if (pixels && g_webp_decode(bytes, len, pixels, size, nw * 4)) {
      *w = nw;
      *h = nh;
      return pixels;
    }
    free(pixels);
  }
  unsigned pw = 0, ph = 0;
  unsigned char *rgba = lb_webp_rgba(bytes, len, &pw, &ph);
  if (rgba) {
    *w = (int)pw;
    *h = (int)ph;
  }
  return rgba;
}

#include <EGL/egl.h>
#include <EGL/eglext.h>

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <netdb.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#ifndef LB_NO_ZLIB
#include <zlib.h>
#endif

/* Incremental HTTP/1.1 response framing.  A return value of 1 means that the
 * response is complete, 0 requests more bytes, and -1 rejects invalid framing.
 * No socket close is needed for length-delimited or chunked responses. */
struct http_frame {
  size_t start, body, cursor, length;
  int headers, chunked, trailers, close_delimited, no_body, complete;
};

static int http_decimal(const char *p, const char *end, size_t *out)
{
  int found = 0;
  size_t first = 0;
  for (;;) {
    while (p < end && (*p == ' ' || *p == '\t')) p++;
    if (p == end || !isdigit((unsigned char)*p)) return -1;
    size_t n = 0;
    while (p < end && isdigit((unsigned char)*p)) {
      unsigned d = (unsigned)(*p++ - '0');
      if (n > (SIZE_MAX - d) / 10) return -1;
      n = n * 10 + d;
    }
    if (found && n != first) return -1;
    first = n;
    found = 1;
    while (p < end && (*p == ' ' || *p == '\t')) p++;
    if (p == end) {
      *out = first;
      return 0;
    }
    if (*p++ != ',') return -1;
  }
}

static int http_frame_feed(struct http_frame *f, const char *data, size_t n,
                           const char *method)
{
  if (f->complete) return 1;
  while (!f->headers) {
    const char *begin = data + f->start;
    const char *end = memmem(begin, n - f->start, "\r\n\r\n", 4);
    if (!end) return 0;
    const char *line = memmem(begin, (size_t)(end - begin), "\r\n", 2);
    if (!line) line = end;
    const char *space = memchr(begin, ' ', (size_t)(line - begin));
    if (!space || line - space < 4 || !isdigit((unsigned char)space[1]) ||
        !isdigit((unsigned char)space[2]) || !isdigit((unsigned char)space[3])) return -1;
    int status = (space[1] - '0') * 100 + (space[2] - '0') * 10 + space[3] - '0';
    size_t body = (size_t)(end - data) + 4;
    if (status >= 100 && status < 200 && status != 101) {
      f->start = body;
      if (body == n) return 0;
      continue;
    }
    int have_length = 0, have_transfer = 0;
    for (const char *p = line + 2; p < end; ) {
      const char *next = memmem(p, (size_t)(end + 2 - p), "\r\n", 2);
      if (!next) return -1;
      const char *colon = memchr(p, ':', (size_t)(next - p));
      if (!colon) return -1;
      const char *value = colon + 1;
      while (value < next && (*value == ' ' || *value == '\t')) value++;
      const char *tail = next;
      while (tail > value && (tail[-1] == ' ' || tail[-1] == '\t')) tail--;
      if (colon - p == 14 && !strncasecmp(p, "content-length", 14)) {
        size_t length;
        if (http_decimal(value, tail, &length) < 0 ||
            (have_length && f->length != length)) return -1;
        f->length = length;
        have_length = 1;
      } else if (colon - p == 17 && !strncasecmp(p, "transfer-encoding", 17)) {
        if (have_transfer || tail - value != 7 || strncasecmp(value, "chunked", 7)) return -1;
        f->chunked = 1;
        have_transfer = 1;
      }
      p = next + 2;
    }
    f->body = f->cursor = body;
    f->headers = 1;
    f->no_body = !strcasecmp(method, "HEAD") || status == 101 || status == 204 || status == 304;
    if (f->no_body) {
      f->complete = 1;
      return 1;
    }
    if (have_transfer && have_length) return -1;
    f->close_delimited = !have_transfer && !have_length;
  }
  if (f->close_delimited) return 0;
  if (!f->chunked) {
    if (n - f->body >= f->length) {
      f->complete = 1;
      return 1;
    }
    return 0;
  }
  for (;;) {
    if (f->length) {
      if (n - f->cursor < f->length || n - f->cursor - f->length < 2) return 0;
      f->cursor += f->length;
      if (data[f->cursor] != '\r' || data[f->cursor + 1] != '\n') return -1;
      f->cursor += 2;
      f->length = 0;
    }
    const char *line = data + f->cursor;
    const char *end = memmem(line, n - f->cursor, "\r\n", 2);
    if (!end) return 0;
    if (f->trailers) {
      f->cursor = (size_t)(end - data) + 2;
      if (end == line) {
        f->complete = 1;
        return 1;
      }
      if (!memchr(line, ':', (size_t)(end - line))) return -1;
      continue;
    }
    size_t length = 0;
    const char *p = line;
    if (p == end || !isxdigit((unsigned char)*p)) return -1;
    while (p < end && isxdigit((unsigned char)*p)) {
      unsigned c = (unsigned char)*p++;
      unsigned digit = c <= '9' ? c - '0' : (c | 32u) - 'a' + 10u;
      if (length > (SIZE_MAX - digit) / 16) return -1;
      length = length * 16 + digit;
    }
    while (p < end && (*p == ' ' || *p == '\t')) p++;
    if (p < end && *p != ';') return -1;
    f->cursor = (size_t)(end - data) + 2;
    f->length = length;
    if (!length) f->trailers = 1;
  }
}

#ifndef LB_NO_TLS
#include <openssl/err.h>
#include <openssl/ssl.h>
#endif

#define LB_VERSION "0.1"
#define LB_PRODUCT "LunaBrowser/" LB_VERSION
#define TARGET_ID "5A1E9A2F0D7B4C3E9F1A2B3C4D5E6F70"
#define FRAME_ID TARGET_ID

static const char lb_prelude[] =
#include "luna-browser.js.h"
  ;

/* ======================================================================== *
 * Small utilities
 * ======================================================================== */

static int g_verbose;
static double g_t0;
static double lb_now_ms(void);
#define LB_LOG(...) do { if (g_verbose) { fprintf(stderr, "[luna-browser %.0f] ", lb_now_ms() - g_t0); fprintf(stderr, __VA_ARGS__); } } while (0)

static void page_gc(int force);
static int g_in_tick;               /* inside __lb_tick, called from page_pump */

static double lb_now_ms(void)
{
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

static char *lb_strndup(const char *s, size_t n)
{
  char *p = malloc(n + 1);
  if (!p) return NULL;
  memcpy(p, s, n);
  p[n] = '\0';
  return p;
}

static char *lb_strdup(const char *s) {
  return s ? lb_strndup(s, strlen(s)) : NULL;
}

struct buf {
  char *p;
  size_t len, cap;
};

static void buf_put(struct buf *b, const void *s, size_t n)
{
  if (b->len + n + 1 > b->cap) {
    size_t cap = b->cap ? b->cap : 256;
    while (cap < b->len + n + 1) cap *= 2;
    char *g = realloc(b->p, cap);
    if (!g) return;
    b->p = g;
    b->cap = cap;
  }
  memcpy(b->p + b->len, s, n);
  b->len += n;
  b->p[b->len] = '\0';
}

static void buf_puts(struct buf *b, const char *s) {
  buf_put(b, s, strlen(s));
}

static void buf_printf(struct buf *b, const char *fmt, ...)
{
  char tmp[512];
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(tmp, sizeof tmp, fmt, ap);
  va_end(ap);
  if (n < 0) return;
  if ((size_t)n < sizeof tmp) {
    buf_put(b, tmp, (size_t)n);
    return;
  }
  char *big = malloc((size_t)n + 1);
  if (!big) return;
  va_start(ap, fmt);
  vsnprintf(big, (size_t)n + 1, fmt, ap);
  va_end(ap);
  buf_put(b, big, (size_t)n);
  free(big);
}

static char *buf_take(struct buf *b)
{
  char *p = b->p ? b->p : lb_strdup("");
  b->p = NULL;
  b->len = b->cap = 0;
  return p;
}

/* JSON string literal of UTF-8 text. */
static void buf_json_str(struct buf *b, const char *s)
{
  buf_put(b, "\"", 1);
  for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p; ++p) {
    switch (*p) {
    case '"':
      buf_puts(b, "\\\"");
      break;
    case '\\':
      buf_puts(b, "\\\\");
      break;
    case '\n':
      buf_puts(b, "\\n");
      break;
    case '\r':
      buf_puts(b, "\\r");
      break;
    case '\t':
      buf_puts(b, "\\t");
      break;
    default:
      if (*p < 0x20) buf_printf(b, "\\u%04x", *p);
      else buf_put(b, p, 1);
    }
  }
  buf_put(b, "\"", 1);
}

static const char b64_table[] =
  "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static void buf_base64(struct buf *b, const unsigned char *d, size_t n)
{
  for (size_t i = 0; i < n; i += 3) {
    unsigned v = (unsigned)d[i] << 16;
    if (i + 1 < n) v |= (unsigned)d[i + 1] << 8;
    if (i + 2 < n) v |= d[i + 2];
    char q[4] = { b64_table[(v >> 18) & 63], b64_table[(v >> 12) & 63],
                  i + 1 < n ? b64_table[(v >> 6) & 63] : '=',
                  i + 2 < n ? b64_table[v & 63] : '='
                };
    buf_put(b, q, 4);
  }
}

static unsigned char *base64_decode(const char *s, size_t n, size_t *out_len)
{
  unsigned char *out = malloc(n / 4 * 3 + 4);
  if (!out) return NULL;
  size_t o = 0;
  unsigned v = 0;
  int bits = 0;
  for (size_t i = 0; i < n; ++i) {
    const char *q = strchr(b64_table, s[i]);
    int c = s[i] == '-' ? 62 : s[i] == '_' ? 63 : (q && s[i]) ? (int)(q - b64_table) : -1;
    if (c < 0) continue;
    v = (v << 6) | (unsigned)c;
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      out[o++] = (unsigned char)(v >> bits);
    }
  }
  *out_len = o;
  return out;
}

/* ======================================================================== *
 * JSON (CDP messages)
 * ======================================================================== */

enum { J_NULL, J_FALSE, J_TRUE, J_NUM, J_STR, J_ARR, J_OBJ };

struct jv {
  int type;
  double num;
  char *str;              /* J_STR value */
  char *key;              /* member name inside an object */
  struct jv *kid, *next;  /* children (J_ARR/J_OBJ), sibling */
};

static void jv_free(struct jv *v)
{
  while (v) {
    struct jv *next = v->next;
    jv_free(v->kid);
    free(v->str);
    free(v->key);
    free(v);
    v = next;
  }
}

static const char *json_ws(const char *p)
{
  while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
  return p;
}

static void utf8_put(struct buf *b, unsigned cp)
{
  char u[4];
  int n = 0;
  if (cp < 0x80) u[n++] = (char)cp;
  else if (cp < 0x800) {
    u[n++] = (char)(0xc0 | cp >> 6);
    u[n++] = (char)(0x80 | (cp & 63));
  }
  else if (cp < 0x10000) {
    u[n++] = (char)(0xe0 | cp >> 12);
    u[n++] = (char)(0x80 | ((cp >> 6) & 63));
    u[n++] = (char)(0x80 | (cp & 63));
  } else {
    u[n++] = (char)(0xf0 | cp >> 18);
    u[n++] = (char)(0x80 | ((cp >> 12) & 63));
    u[n++] = (char)(0x80 | ((cp >> 6) & 63));
    u[n++] = (char)(0x80 | (cp & 63));
  }
  buf_put(b, u, (size_t)n);
}

static const char *json_string(const char *p, char **out)
{
  struct buf b = { 0 };
  if (*p != '"') return NULL;
  for (++p; *p && *p != '"'; ++p) {
    if (*p != '\\') {
      buf_put(&b, p, 1);
      continue;
    }
    ++p;
    switch (*p) {
    case 'n':
      buf_puts(&b, "\n");
      break;
    case 'r':
      buf_puts(&b, "\r");
      break;
    case 't':
      buf_puts(&b, "\t");
      break;
    case 'b':
      buf_puts(&b, "\b");
      break;
    case 'f':
      buf_puts(&b, "\f");
      break;
    case 'u': {
      unsigned cp = 0;
      for (int i = 1; i <= 4; ++i) {
        if (!isxdigit((unsigned char)p[i])) {
          free(b.p);
          return NULL;
        }
        cp = cp * 16 + (unsigned)(isdigit((unsigned char)p[i]) ? p[i] - '0'
                                  : (tolower((unsigned char)p[i]) - 'a' + 10));
      }
      p += 4;
      if (cp >= 0xd800 && cp < 0xdc00 && p[1] == '\\' && p[2] == 'u') {
        unsigned lo = (unsigned)strtoul((char[5]) {
          p[3], p[4], p[5], p[6], 0
        }, NULL, 16);
        if (lo >= 0xdc00 && lo < 0xe000) {
          cp = 0x10000 + ((cp - 0xd800) << 10) + (lo - 0xdc00);
          p += 6;
        }
      }
      utf8_put(&b, cp);
      break;
    }
    case '\0':
      free(b.p);
      return NULL;
    default:
      buf_put(&b, p, 1);
    }
  }
  if (*p != '"') {
    free(b.p);
    return NULL;
  }
  *out = buf_take(&b);
  return p + 1;
}

static const char *json_value(const char *p, struct jv **out, int depth)
{
  p = json_ws(p);
  if (depth > 64) return NULL;
  struct jv *v = calloc(1, sizeof *v);
  if (!v) return NULL;
  *out = v;
  if (*p == '{' || *p == '[') {
    const char close = *p == '{' ? '}' : ']';
    v->type = *p == '{' ? J_OBJ : J_ARR;
    struct jv **tail = &v->kid;
    p = json_ws(p + 1);
    if (*p == close) return p + 1;
    for (;;) {
      char *key = NULL;
      if (v->type == J_OBJ) {
        p = json_string(json_ws(p), &key);
        if (!p) return NULL;
        p = json_ws(p);
        if (*p != ':') {
          free(key);
          return NULL;
        }
        ++p;
      }
      struct jv *kid = NULL;
      p = json_value(p, &kid, depth + 1);
      if (!p) {
        free(key);
        jv_free(kid);
        return NULL;
      }
      kid->key = key;
      *tail = kid;
      tail = &kid->next;
      p = json_ws(p);
      if (*p == ',') {
        ++p;
        continue;
      }
      if (*p == close) return p + 1;
      return NULL;
    }
  }
  if (*p == '"') {
    v->type = J_STR;
    return json_string(p, &v->str);
  }
  if (!strncmp(p, "true", 4)) {
    v->type = J_TRUE;
    return p + 4;
  }
  if (!strncmp(p, "false", 5)) {
    v->type = J_FALSE;
    return p + 5;
  }
  if (!strncmp(p, "null", 4)) {
    v->type = J_NULL;
    return p + 4;
  }
  char *end;
  v->num = strtod(p, &end);
  if (end == p) return NULL;
  v->type = J_NUM;
  return end;
}

static struct jv *json_parse(const char *text)
{
  struct jv *v = NULL;
  const char *end = json_value(text, &v, 0);
  if (!end) {
    jv_free(v);
    return NULL;
  }
  return v;
}

static const struct jv *jget(const struct jv *o, const char *key)
{
  if (!o || o->type != J_OBJ) return NULL;
  for (const struct jv *k = o->kid; k; k = k->next)
    if (k->key && !strcmp(k->key, key)) return k;
  return NULL;
}

static const char *jstr(const struct jv *o, const char *key)
{
  const struct jv *v = jget(o, key);
  return v && v->type == J_STR ? v->str : NULL;
}

static double jnum(const struct jv *o, const char *key, double fallback)
{
  const struct jv *v = jget(o, key);
  return v && v->type == J_NUM ? v->num : fallback;
}

static int jbool(const struct jv *o, const char *key)
{
  const struct jv *v = jget(o, key);
  return v && v->type == J_TRUE;
}

/* ======================================================================== *
 * URLs (RFC 3986 reference resolution)
 * ======================================================================== */

struct url {
  char scheme[16];
  char *host;          /* NULL for no authority */
  int port;            /* -1: default */
  char *path, *query, *fragment;   /* query/fragment without ?/# or NULL */
};

static void url_free(struct url *u)
{
  free(u->host);
  free(u->path);
  free(u->query);
  free(u->fragment);
  memset(u, 0, sizeof *u);
}

/* RFC 3492: a host with letters beyond ASCII as DNS has it (xn--...). */
static char *host_to_ascii(char *host)
{
  const char *p = host;
  while (*p && (unsigned char)*p < 0x80) p++;
  if (!*p) return host;
  struct buf out = { 0 };
  for (char *label = host; label; ) {
    char *dot = strchr(label, '.');
    if (dot) *dot = 0;
    unsigned cp[64];
    int n = 0, basic = 0;
    for (const unsigned char *c = (const unsigned char *)label; *c && n < 64; n++) {
      int more = *c >= 0xf0 ? 3 : *c >= 0xe0 ? 2 : *c >= 0xc0 ? 1 : 0;
      cp[n] = more ? *c & (0x3fu >> more) : *c;
      for (c++; more-- && (*c & 0xc0) == 0x80; c++) cp[n] = cp[n] << 6 | (*c & 0x3fu);
      if (cp[n] < 0x80) basic++;
    }
    if (basic == n) buf_puts(&out, label);
    else {
      buf_puts(&out, "xn--");
      for (int i = 0; i < n; i++) if (cp[i] < 0x80) buf_put(&out, &(char){ (char)cp[i] }, 1);
      if (basic) buf_puts(&out, "-");
      unsigned at = 128, delta = 0, bias = 72;
      for (int done = basic; done < n; at++, delta++) {
        unsigned next = ~0u;
        for (int i = 0; i < n; i++) if (cp[i] >= at && cp[i] < next) next = cp[i];
        delta += (next - at) * (unsigned)(done + 1);
        at = next;
        for (int i = 0; i < n; i++) {
          if (cp[i] < at) delta++;
          if (cp[i] != at) continue;
          unsigned q = delta;
          for (unsigned k = 36; ; k += 36) {
            const unsigned t = k <= bias ? 1 : k >= bias + 26 ? 26 : k - bias;
            const unsigned d = q < t ? q : t + (q - t) % (36 - t);
            buf_put(&out, &(char){ (char)(d < 26 ? 'a' + d : '0' + d - 26) }, 1);
            if (q < t) break;
            q = (q - t) / (36 - t);
          }
          delta = done == basic ? delta / 700 : delta / 2;
          delta += delta / (unsigned)(done + 1);
          for (bias = 0; delta > 455; bias += 36) delta /= 35;
          bias += 36 * delta / (delta + 38);
          delta = 0;
          done++;
        }
      }
    }
    if (dot) buf_puts(&out, ".");
    label = dot ? dot + 1 : NULL;
  }
  free(host);
  return buf_take(&out);
}

static int url_parse(const char *s, struct url *u)
{
  memset(u, 0, sizeof *u);
  u->port = -1;
  const char *p = s;
  while (isalnum((unsigned char)*p) || *p == '+' || *p == '-' || *p == '.') p++;
  if (*p != ':' || p == s || (size_t)(p - s) >= sizeof u->scheme) return -1;
  for (size_t i = 0; i < (size_t)(p - s); ++i) u->scheme[i] = (char)tolower((unsigned char)s[i]);
  p++;
  if (p[0] == '/' && p[1] == '/') {
    p += 2;
    const char *end = p + strcspn(p, "/?#");
    const char *at = memchr(p, '@', (size_t)(end - p));
    if (at) p = at + 1;                       /* userinfo is dropped */
    const char *colon = NULL;
    if (*p == '[') {
      const char *rb = memchr(p, ']', (size_t)(end - p));
      if (rb && rb + 1 < end && rb[1] == ':') colon = rb + 1;
    } else colon = memchr(p, ':', (size_t)(end - p));
    const char *hend = colon ? colon : end;
    u->host = lb_strndup(p, (size_t)(hend - p));
    for (char *h = u->host; h && *h; ++h) *h = (char)tolower((unsigned char)*h);
    if (u->host) u->host = host_to_ascii(u->host);
    if (colon && colon + 1 < end) u->port = atoi(colon + 1);
    p = end;
  }
  size_t plen = strcspn(p, "?#");
  u->path = lb_strndup(p, plen);
  p += plen;
  if (*p == '?') {
    size_t q = strcspn(p + 1, "#");
    u->query = lb_strndup(p + 1, q);
    p += 1 + q;
  }
  if (*p == '#') u->fragment = lb_strdup(p + 1);
  return 0;
}

/* Serialize UTF-8 path/query/fragment bytes for special URLs. Raw spaces
 * would split an HTTP request line; non-ASCII bytes also need percent encoding.
 * Keep existing percent escapes and structural delimiters intact. Opaque
 * data:/javascript: payloads must remain byte-for-byte unchanged. */
static void url_component(struct buf *out, const char *text, int part, int special)
{
  if (!text) return;
  if (!special) {
    buf_puts(out, text);
    return;
  }
  for (const unsigned char *p = (const unsigned char *)text; *p; ++p) {
    int encode = *p <= 0x20 || *p >= 0x7f || *p == '"' || *p == '<' || *p == '>';
    if (part == 0) encode |= *p == '#' || *p == '?' || *p == '`' || *p == '{' || *p == '}';
    else if (part == 1) encode |= *p == '#' || *p == '\'';
    else encode |= *p == '`';
    if (encode) buf_printf(out, "%%%02X", (unsigned)*p);
    else buf_put(out, p, 1);
  }
}

static char *url_format(const struct url *u)
{
  struct buf b = { 0 };
  buf_puts(&b, u->scheme);
  buf_puts(&b, ":");
  if (u->host) {
    buf_puts(&b, "//");
    buf_puts(&b, u->host);
    if (u->port >= 0) buf_printf(&b, ":%d", u->port);
  }
  int special = !strcmp(u->scheme, "http") || !strcmp(u->scheme, "https") || !strcmp(u->scheme, "file");
  url_component(&b, u->path, 0, special);
  if (u->query) {
    buf_puts(&b, "?");
    url_component(&b, u->query, 1, special);
  }
  if (u->fragment) {
    buf_puts(&b, "#");
    url_component(&b, u->fragment, 2, special);
  }
  return buf_take(&b);
}

/* RFC 3986 5.2.4 */
static char *remove_dot_segments(const char *path)
{
  size_t n = strlen(path);
  char *out = malloc(n + 2);
  if (!out) return NULL;
  size_t o = 0;
  const char *in = path;
  while (*in) {
    if (!strncmp(in, "../", 3)) in += 3;
    else if (!strncmp(in, "./", 2)) in += 2;
    else if (!strncmp(in, "/./", 3)) in += 2;
    else if (!strcmp(in, "/.")) {
      in += 1;
      out[o++] = '/';
      break;
    }
    else if (!strncmp(in, "/../", 4) || !strcmp(in, "/..")) {
      in += 3;
      while (o > 0 && out[o - 1] != '/') o--;
      if (o > 0) o--;
      if (!*in) {
        out[o++] = '/';
        break;
      }
    } else if (!strcmp(in, ".") || !strcmp(in, "..")) break;
    else {
      const char *seg = in;
      if (*seg == '/') seg++;
      const char *e = strchr(seg, '/');
      size_t len = e ? (size_t)(e - in) : strlen(in);
      memcpy(out + o, in, len);
      o += len;
      in += len;
    }
  }
  out[o] = '\0';
  return out;
}

static char *url_resolve(const char *base, const char *ref)
{
  if (!ref) return NULL;
  while (*ref == ' ' || *ref == '\t' || *ref == '\n') ref++;
  struct url r;
  if (url_parse(ref, &r) == 0) {
    char *dots = remove_dot_segments(r.path);
    free(r.path);
    r.path = dots;
    char *s = url_format(&r);
    url_free(&r);
    return s;
  }
  struct url b;
  if (!base || url_parse(base, &b) != 0) return lb_strdup(ref);
  struct url t = { 0 };
  t.port = -1;
  memcpy(t.scheme, b.scheme, sizeof t.scheme);
  const char *q = strpbrk(ref, "?#");
  size_t plen = q ? (size_t)(q - ref) : strlen(ref);
  char *rpath = lb_strndup(ref, plen);
  char *rquery = NULL, *rfrag = NULL;
  if (q && *q == '?') {
    size_t ql = strcspn(q + 1, "#");
    rquery = lb_strndup(q + 1, ql);
    q += 1 + ql;
  }
  if (q && *q == '#') rfrag = lb_strdup(q + 1);
  if (ref[0] == '/' && ref[1] == '/') {
    char *tmp = malloc(strlen(b.scheme) + strlen(ref) + 2);
    sprintf(tmp, "%s:%s", b.scheme, ref);
    char *s = url_resolve(NULL, tmp);
    free(tmp);
    free(rpath);
    free(rquery);
    free(rfrag);
    url_free(&b);
    return s;
  }
  t.host = lb_strdup(b.host);
  t.port = b.port;
  if (!rpath[0]) {
    t.path = lb_strdup(b.path);
    t.query = rquery ? rquery : lb_strdup(b.query);
    if (!rquery) rquery = NULL;
  } else {
    if (rpath[0] == '/') t.path = remove_dot_segments(rpath);
    else {
      const char *bp = b.path ? b.path : "";
      const char *slash = strrchr(bp, '/');
      struct buf m = { 0 };
      if (b.host && !bp[0]) buf_puts(&m, "/");
      else if (slash) buf_put(&m, bp, (size_t)(slash - bp + 1));
      buf_puts(&m, rpath);
      char *merged = buf_take(&m);
      t.path = remove_dot_segments(merged);
      free(merged);
    }
    t.query = rquery;
  }
  t.fragment = rfrag;
  free(rpath);
  char *s = url_format(&t);
  url_free(&t);
  url_free(&b);
  return s;
}

static char *percent_decode(const char *s, size_t n)
{
  char *out = malloc(n + 1);
  if (!out) return NULL;
  size_t o = 0;
  for (size_t i = 0; i < n; ++i) {
    if (s[i] == '%' && i + 2 < n && isxdigit((unsigned char)s[i + 1]) &&
        isxdigit((unsigned char)s[i + 2])) {
      char hx[3] = { s[i + 1], s[i + 2], 0 };
      out[o++] = (char)strtol(hx, NULL, 16);
      i += 2;
    } else out[o++] = s[i];
  }
  out[o] = '\0';
  return out;
}

static char *url_origin(const char *s)
{
  struct url u;
  if (url_parse(s, &u) != 0 || !u.host) {
    url_free(&u);
    return lb_strdup("null");
  }
  struct buf b = { 0 };
  buf_printf(&b, "%s://%s", u.scheme, u.host);
  if (u.port >= 0) buf_printf(&b, ":%d", u.port);
  url_free(&u);
  return buf_take(&b);
}

/* ======================================================================== *
 * Network: file:, data:, about:, http:, https:
 * ======================================================================== */

struct response {
  int status;
  char *url;              /* final URL after redirects */
  char *headers;          /* "Name: value\n" lines, lower-case names */
  unsigned char *body;
  size_t length;
  char *error;            /* set when no response was obtained */
};

static void response_free(struct response *r)
{
  free(r->url);
  free(r->headers);
  free(r->body);
  free(r->error);
  memset(r, 0, sizeof *r);
}

static void body_decode(struct response *r);
static char *header_get(const char *headers, const char *name)
{
  size_t n = strlen(name);
  for (const char *p = headers; p && *p; ) {
    const char *eol = strchr(p, '\n');
    if (!eol) eol = p + strlen(p);
    if ((size_t)(eol - p) > n && !strncasecmp(p, name, n) && p[n] == ':') {
      const char *v = p + n + 1;
      while (*v == ' ') v++;
      return lb_strndup(v, (size_t)(eol - v));
    }
    p = *eol ? eol + 1 : eol;
  }
  return NULL;
}

static char g_user_agent[512] =
  "Mozilla/5.0 (Linux; Android 13; Lunaria) AppleWebKit/537.36 "
  "(KHTML, like Gecko) " LB_PRODUCT " Mobile Safari/537.36";
static pthread_mutex_t g_user_agent_lock = PTHREAD_MUTEX_INITIALIZER;

/* Cookies: one jar per process, keyed by host (domain cookies match
 * subdomains).  Enough for session cookies a login page sets. */
struct cookie {
  char *domain, *path, *name, *value;
  int host_only, secure;
};
static struct cookie *g_cookies;
static int g_ncookies;
/* Requests run on worker threads; the jar is shared with them. */
static pthread_mutex_t g_cookie_lock = PTHREAD_MUTEX_INITIALIZER;

static int domain_match(const char *host, const struct cookie *c)
{
  if (!strcasecmp(host, c->domain)) return 1;
  if (c->host_only) return 0;
  size_t h = strlen(host), d = strlen(c->domain);
  return h > d && !strcasecmp(host + h - d, c->domain) && host[h - d - 1] == '.';
}

static void cookie_set_locked(const char *url, const char *line, int from_script);
static void cookie_set(const char *url, const char *line, int from_script)
{
  pthread_mutex_lock(&g_cookie_lock);
  cookie_set_locked(url, line, from_script);
  pthread_mutex_unlock(&g_cookie_lock);
}

static void cookie_set_locked(const char *url, const char *line, int from_script)
{
  struct url u;
  if (url_parse(url, &u) != 0 || !u.host) {
    url_free(&u);
    return;
  }
  const char *semi = strchr(line, ';');
  size_t pair = semi ? (size_t)(semi - line) : strlen(line);
  const char *eq = memchr(line, '=', pair);
  if (!eq) {
    url_free(&u);
    return;
  }
  char *name = lb_strndup(line, (size_t)(eq - line));
  char *value = lb_strndup(eq + 1, pair - (size_t)(eq - line) - 1);
  char *domain = lb_strdup(u.host), *path = lb_strdup("/");
  int host_only = 1, secure = 0, expired = 0;
  for (const char *a = semi; a && *a; ) {
    a++;
    while (*a == ' ') a++;
    const char *e = strchr(a, ';');
    size_t len = e ? (size_t)(e - a) : strlen(a);
    if (!strncasecmp(a, "domain=", 7)) {
      const char *d = a + 7;
      if (*d == '.') d++;
      free(domain);
      domain = lb_strndup(d, len - (size_t)(d - a));
      host_only = 0;
    } else if (!strncasecmp(a, "path=", 5)) {
      free(path);
      path = lb_strndup(a + 5, len - 5);
    } else if (!strncasecmp(a, "secure", 6)) secure = 1;
    else if (!strncasecmp(a, "max-age=", 8)) expired = atol(a + 8) <= 0;
    else if (!strncasecmp(a, "httponly", 8) && from_script) {
      expired = 1;
    }
    a = e;
  }
  for (char *s = name; *s == ' '; ) memmove(s, s + 1, strlen(s));
  for (int i = 0; i < g_ncookies; ++i) {
    struct cookie *c = &g_cookies[i];
    if (!strcmp(c->name, name) && !strcasecmp(c->domain, domain) && !strcmp(c->path, path)) {
      free(c->name);
      free(c->value);
      free(c->domain);
      free(c->path);
      g_cookies[i] = g_cookies[--g_ncookies];
      break;
    }
  }
  if (!expired) {
    struct cookie *g = realloc(g_cookies, sizeof *g * (size_t)(g_ncookies + 1));
    if (g) {
      g_cookies = g;
      g_cookies[g_ncookies++] = (struct cookie) {
        domain, path, name, value, host_only, secure
      };
      url_free(&u);
      return;
    }
  }
  free(name);
  free(value);
  free(domain);
  free(path);
  url_free(&u);
}

static char *cookie_header(const char *url)
{
  pthread_mutex_lock(&g_cookie_lock);
  struct url u;
  if (url_parse(url, &u) != 0 || !u.host) {
    url_free(&u);
    pthread_mutex_unlock(&g_cookie_lock);
    return lb_strdup("");
  }
  struct buf b = { 0 };
  const char *path = u.path && u.path[0] ? u.path : "/";
  for (int i = 0; i < g_ncookies; ++i) {
    const struct cookie *c = &g_cookies[i];
    if (!domain_match(u.host, c) || strncmp(path, c->path, strlen(c->path))) continue;
    if (c->secure && strcmp(u.scheme, "https")) continue;
    if (b.len) buf_puts(&b, "; ");
    buf_printf(&b, "%s=%s", c->name, c->value);
  }
  url_free(&u);
  pthread_mutex_unlock(&g_cookie_lock);
  return buf_take(&b);
}

struct conn {
  int fd;
  struct conn *network_next;
  struct conn *idle_next;           /* the keep-alive pool */
  char key[300];                    /* scheme://host:port the connection is to */
  double idle_since;
#ifndef LB_NO_TLS
  SSL *ssl;
#endif
};

static _Atomic int g_network_online = 1;
static pthread_mutex_t g_network_lock = PTHREAD_MUTEX_INITIALIZER;
static struct conn *g_network_connections;

static void network_set_online(int online)
{
  pthread_mutex_lock(&g_network_lock);
  atomic_store(&g_network_online, online);
  if (!online)
    for (struct conn *c = g_network_connections; c; c = c->network_next)
      shutdown(c->fd, SHUT_RDWR);
  pthread_mutex_unlock(&g_network_lock);
}

static void conn_close_fd(struct conn *c)
{
  pthread_mutex_lock(&g_network_lock);
  struct conn **at = &g_network_connections;
  while (*at && *at != c) at = &(*at)->network_next;
  if (*at) *at = c->network_next;
  if (c->fd >= 0) close(c->fd);
  c->fd = -1;
  pthread_mutex_unlock(&g_network_lock);
}

#ifndef LB_NO_TLS
static SSL_CTX *g_ssl_ctx;

/* The last session per host: a new connection to a host seen before resumes
 * it and skips the full handshake. */
static struct {
  char host[256];
  SSL_SESSION *sess;
} g_tls_sessions[32];
static pthread_mutex_t g_tls_lock = PTHREAD_MUTEX_INITIALIZER;

static int tls_new_session(SSL *ssl, SSL_SESSION *sess)
{
  const char *host = SSL_get_servername(ssl, TLSEXT_NAMETYPE_host_name);
  if (!host || !*host) return 0;
  pthread_mutex_lock(&g_tls_lock);
  int slot = -1;
  static int next;
  for (int i = 0; i < 32; ++i) if (g_tls_sessions[i].sess && !strcmp(g_tls_sessions[i].host, host)) slot = i;
  if (slot < 0) slot = next++ & 31;
  if (g_tls_sessions[slot].sess) SSL_SESSION_free(g_tls_sessions[slot].sess);
  snprintf(g_tls_sessions[slot].host, sizeof g_tls_sessions[slot].host, "%s", host);
  g_tls_sessions[slot].sess = sess;
  pthread_mutex_unlock(&g_tls_lock);
  return 1;                                 /* the cache owns the session now */
}

static void tls_resume(SSL *ssl, const char *host)
{
  pthread_mutex_lock(&g_tls_lock);
  for (int i = 0; i < 32; ++i)
    if (g_tls_sessions[i].sess && !strcmp(g_tls_sessions[i].host, host)) {
      SSL_set_session(ssl, g_tls_sessions[i].sess);
      break;
    }
  pthread_mutex_unlock(&g_tls_lock);
}

static pthread_once_t g_tls_once = PTHREAD_ONCE_INIT;

static void tls_context_init(void)
{
  g_ssl_ctx = SSL_CTX_new(TLS_client_method());
  if (!g_ssl_ctx) return;
  SSL_CTX_set_session_cache_mode(g_ssl_ctx, SSL_SESS_CACHE_CLIENT | SSL_SESS_CACHE_NO_INTERNAL_STORE);
  SSL_CTX_sess_set_new_cb(g_ssl_ctx, tls_new_session);
  SSL_CTX_set_min_proto_version(g_ssl_ctx, TLS1_2_VERSION);
  SSL_CTX_set_default_verify_paths(g_ssl_ctx);
  SSL_CTX_set_verify(g_ssl_ctx, getenv("LUNA_BROWSER_INSECURE") ? SSL_VERIFY_NONE
                     : SSL_VERIFY_PEER, NULL);
}

static SSL_CTX *tls_context(void)
{
  pthread_once(&g_tls_once, tls_context_init);
  return g_ssl_ctx;
}
#endif

static ptrdiff_t conn_write(struct conn *c, const void *p, size_t n)
{
  if (!atomic_load(&g_network_online)) {
    errno = ENETUNREACH;
    return -1;
  }
#ifndef LB_NO_TLS
  if (c->ssl) return SSL_write(c->ssl, p, (int)n);
#endif
  return send(c->fd, p, n, MSG_NOSIGNAL);
}

static ptrdiff_t conn_read(struct conn *c, void *p, size_t n)
{
  if (!atomic_load(&g_network_online)) {
    errno = ENETUNREACH;
    return -1;
  }
#ifndef LB_NO_TLS
  if (c->ssl) {
    int r = SSL_read(c->ssl, p, (int)n);
    return r > 0 ? r : 0;
  }
#endif
  ptrdiff_t r;
  do {
    r = recv(c->fd, p, n, 0);
  }
  while (r < 0 && errno == EINTR);
  return r;
}

static void conn_close(struct conn *c)
{
#ifndef LB_NO_TLS
  if (c->ssl) {
    SSL_shutdown(c->ssl);
    SSL_free(c->ssl);
    c->ssl = NULL;
  }
#endif
  conn_close_fd(c);
}

/* Resolved addresses are kept for a minute: a page's dozens of requests to the
 * same few hosts must not each wait for the resolver. */
struct dns_addr {
  int family, proto;
  socklen_t len;
  struct sockaddr_storage addr;
};
struct dns_entry {
  char host[256];
  char port[16];
  double when;
  int n;
  struct dns_addr a[8];
};
static struct dns_entry g_dns[32];
static pthread_mutex_t g_dns_lock = PTHREAD_MUTEX_INITIALIZER;

static int dns_resolve(const char *host, const char *port, struct dns_entry *out)
{
  double now = lb_now_ms();
  pthread_mutex_lock(&g_dns_lock);
  for (int i = 0; i < 32; ++i)
    if (g_dns[i].n && now - g_dns[i].when < 60000 && !strcmp(g_dns[i].host, host) && !strcmp(g_dns[i].port, port)) {
      *out = g_dns[i];
      pthread_mutex_unlock(&g_dns_lock);
      return 0;
    }
  pthread_mutex_unlock(&g_dns_lock);
  struct addrinfo hints = { 0 }, *res = NULL;
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  int rc = getaddrinfo(host, port, &hints, &res);
  if (rc != 0) return rc;
  memset(out, 0, sizeof *out);
  snprintf(out->host, sizeof out->host, "%s", host);
  snprintf(out->port, sizeof out->port, "%s", port);
  out->when = now;
  /* Interleave before imposing the cache limit. A resolver can return more
   * than eight IPv6 addresses ahead of its first IPv4 address (or vice versa). */
  struct addrinfo *v4 = res, *v6 = res;
  int family = res && res->ai_family == AF_INET6 ? AF_INET6 : AF_INET;
  while (out->n < 8) {
    while (v4 && (v4->ai_family != AF_INET || v4->ai_addrlen > sizeof out->a[0].addr)) v4 = v4->ai_next;
    while (v6 && (v6->ai_family != AF_INET6 || v6->ai_addrlen > sizeof out->a[0].addr)) v6 = v6->ai_next;
    struct addrinfo *a = family == AF_INET6 ? (v6 ? v6 : v4) : (v4 ? v4 : v6);
    if (!a) break;
    if (a == v4) v4 = v4->ai_next;
    else v6 = v6->ai_next;
    struct dns_addr *d = &out->a[out->n++];
    d->family = a->ai_family;
    d->proto = a->ai_protocol;
    d->len = a->ai_addrlen;
    memcpy(&d->addr, a->ai_addr, a->ai_addrlen);
    family = a->ai_family == AF_INET6 ? AF_INET : AF_INET6;
  }
  freeaddrinfo(res);
  if (!out->n) return EAI_NONAME;
  pthread_mutex_lock(&g_dns_lock);
  static int next;
  g_dns[next++ & 31] = *out;
  pthread_mutex_unlock(&g_dns_lock);
  return 0;
}

static void dns_forget(const char *host, const char *port)
{
  pthread_mutex_lock(&g_dns_lock);
  for (int i = 0; i < 32; ++i)
    if (g_dns[i].n && !strcmp(g_dns[i].host, host) && !strcmp(g_dns[i].port, port)) g_dns[i].n = 0;
  pthread_mutex_unlock(&g_dns_lock);
}

/* hurry: give up (returning 1) when the server is silent for that many ms in
 * the TLS handshake.  0: wait for it. */
static int conn_try(struct conn *c, const struct url *u, char **error, int hurry)
{
  c->fd = -1;
  c->network_next = NULL;
#ifndef LB_NO_TLS
  c->ssl = NULL;
#endif
  if (!atomic_load(&g_network_online)) {
    *error = lb_strdup("Network is offline");
    errno = ENETUNREACH;
    return -1;
  }
  int tls = !strcmp(u->scheme, "https");
  char port[16];
  snprintf(port, sizeof port, "%d", u->port >= 0 ? u->port : tls ? 443 : 80);
  char host[256];
  snprintf(host, sizeof host, "%s", u->host);
  if (host[0] == '[') {
    memmove(host, host + 1, strlen(host));
    host[strcspn(host, "]")] = 0;
  }
  struct dns_entry addrs;
  const double asked = lb_now_ms();
  int rc = dns_resolve(host, port, &addrs);
  const double resolved = lb_now_ms();
  if (rc != 0) {
    *error = lb_strdup(gai_strerror(rc));
    return -1;
  }
  /* Stagger nonblocking attempts, alternating families. A blackholed IPv6
   * route must not hold IPv4 (or another address) behind a connect timeout. */
  struct conn attempts[8] = { 0 };
  struct pollfd pf[8];
  int order[8], used[8] = { 0 }, count = 0;
  int family = addrs.a[0].family;
  for (int n = 0; n < addrs.n; ++n) {
    int pick = -1;
    for (int i = 0; i < addrs.n; ++i)
      if (!used[i] && addrs.a[i].family == family) {
        pick = i;
        break;
      }
    if (pick < 0) for (int i = 0; i < addrs.n; ++i)
        if (!used[i]) {
          pick = i;
          break;
        }
    order[n] = pick;
    used[pick] = 1;
    family = addrs.a[pick].family == AF_INET6 ? AF_INET : AF_INET6;
    attempts[n].fd = pf[n].fd = -1;
    pf[n].events = POLLOUT;
  }
  /* A lost SYN is only sent again after a second or more: another attempt at
   * the same address, from another port, gets through sooner. */
  for (int real = addrs.n; addrs.n < 8; ++addrs.n) {
    attempts[addrs.n].fd = pf[addrs.n].fd = -1;
    pf[addrs.n].events = POLLOUT;
    order[addrs.n] = order[addrs.n - real];
  }
  double deadline = lb_now_ms() + 4000, launch = 0;
  int winner = -1;
  while (lb_now_ms() < deadline && atomic_load(&g_network_online)) {
    double now = lb_now_ms();
    int active = 0;
    for (int i = 0; i < count; ++i) active += pf[i].fd >= 0;
    if (count < addrs.n && (!active || now >= launch)) {
      int i = count++;
      const struct dns_addr *a = &addrs.a[order[i]];
      struct conn *candidate = &attempts[i];
      candidate->fd = socket(a->family, SOCK_STREAM, a->proto);
      if (candidate->fd < 0) continue;
      fcntl(candidate->fd, F_SETFD, FD_CLOEXEC);
      fcntl(candidate->fd, F_SETFL, O_NONBLOCK);
      pthread_mutex_lock(&g_network_lock);
      candidate->network_next = g_network_connections;
      g_network_connections = candidate;
      if (!atomic_load(&g_network_online)) shutdown(candidate->fd, SHUT_RDWR);
      pthread_mutex_unlock(&g_network_lock);
      int result = connect(candidate->fd, (const struct sockaddr *)&a->addr, a->len);
      if (result == 0) {
        winner = i;
        break;
      }
      if (errno != EINPROGRESS) {
        conn_close_fd(candidate);
        continue;
      }
      pf[i].fd = candidate->fd;
      launch = now + 250;
    }
    active = 0;
    for (int i = 0; i < count; ++i) active += pf[i].fd >= 0;
    if (!active && count == addrs.n) break;
    now = lb_now_ms();
    double until = count < addrs.n && launch < deadline ? launch : deadline;
    int wait = until > now ? (int)ceil(until - now) : 0;
    int result = poll(pf, (nfds_t)count, wait);
    if (result < 0 && errno != EINTR) break;
    for (int i = 0; result > 0 && i < count; ++i) {
      if (pf[i].fd < 0 || !pf[i].revents) continue;
      int err = 0;
      socklen_t len = sizeof err;
      if (getsockopt(pf[i].fd, SOL_SOCKET, SO_ERROR, &err, &len) == 0 && !err) {
        winner = i;
        break;
      }
      conn_close_fd(&attempts[i]);
      pf[i].fd = -1;
    }
    if (winner >= 0) break;
  }
  if (winner >= 0) {
    pthread_mutex_lock(&g_network_lock);
    struct conn **at = &g_network_connections;
    while (*at && *at != &attempts[winner]) at = &(*at)->network_next;
    c->fd = attempts[winner].fd;
    c->network_next = attempts[winner].network_next;
    if (*at) *at = c;
    attempts[winner].fd = -1;
    pthread_mutex_unlock(&g_network_lock);
    fcntl(c->fd, F_SETFL, 0);
    struct timeval tv = { 30, 0 };
    setsockopt(c->fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(c->fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    int one = 1;
    setsockopt(c->fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
  }
  for (int i = 0; i < count; ++i)
    if (attempts[i].fd >= 0) conn_close_fd(&attempts[i]);
  if (winner < 0) dns_forget(host, port);
  if (g_verbose && lb_now_ms() - asked > 700)
    LB_LOG("slow connection to %s: names %.0fms, connect %.0fms, attempt %d of %d\n", host, resolved - asked,
           lb_now_ms() - resolved, winner + 1, count);
  if (c->fd < 0) {
    *error = lb_strdup("connection failed");
    return -1;
  }
  if (!tls) return 0;
#ifdef LB_NO_TLS
  *error = lb_strdup("https is not built in (LB_NO_TLS)");
  conn_close(c);
  return -1;
#else
  SSL_CTX *ctx = tls_context();
  c->ssl = ctx ? SSL_new(ctx) : NULL;
  if (!c->ssl) {
    *error = lb_strdup("TLS unavailable");
    conn_close(c);
    return -1;
  }
  SSL_set_fd(c->ssl, c->fd);
  unsigned char ip[16];
  int numeric = inet_pton(AF_INET, host, ip) == 1 || inet_pton(AF_INET6, host, ip) == 1;
  if (!numeric) SSL_set_tlsext_host_name(c->ssl, host);
  tls_resume(c->ssl, host);
  if (!getenv("LUNA_BROWSER_INSECURE")) {
    if (numeric) X509_VERIFY_PARAM_set1_ip_asc(SSL_get0_param(c->ssl), host);
    else SSL_set1_host(c->ssl, host);
  }
  const double hello = lb_now_ms();
  struct timeval quick = { hurry / 1000, hurry % 1000 * 1000 }, normal = { 30, 0 };
  if (hurry) setsockopt(c->fd, SOL_SOCKET, SO_RCVTIMEO, &quick, sizeof quick);
  const int shaken = SSL_connect(c->ssl);
  if (hurry && shaken != 1 && SSL_get_error(c->ssl, shaken) == SSL_ERROR_WANT_READ) {
    conn_close(c);
    return 1;
  }
  if (hurry) setsockopt(c->fd, SOL_SOCKET, SO_RCVTIMEO, &normal, sizeof normal);
  if (g_verbose && lb_now_ms() - hello > 700)
    LB_LOG("slow TLS handshake with %s: %.0fms\n", host, lb_now_ms() - hello);
  if (shaken != 1) {
    char msg[256];
    ERR_error_string_n(ERR_get_error(), msg, sizeof msg);
    *error = lb_strdup(msg);
    conn_close(c);
    return -1;
  }
  return 0;
#endif
}

/* A packet lost in the handshake costs the server's own, long, wait before it
 * repeats itself; a second connection is through long before. */
static int conn_open(struct conn *c, const struct url *u, char **error)
{
  const int rc = conn_try(c, u, error, 1500);
  return rc == 1 ? conn_try(c, u, error, 0) : rc;
}

/* Set while the page's own document is being fetched: a navigation carries the
 * headers a browser sends for one (some sites tell scripted clients apart by them). */
static __thread int t_fetch_navigation;

/* Idle keep-alive connections, per scheme://host:port.  A connection is taken
 * out of the pool while a request uses it and put back if the response left it
 * clean; one the server closed meanwhile is noticed on use and retried. */
#define POOL_MAX 24
#define POOL_IDLE_MS 20000
static struct conn *g_idle;
static int g_idle_n;
static pthread_mutex_t g_pool_lock = PTHREAD_MUTEX_INITIALIZER;

static void conn_destroy(struct conn *c)
{
  conn_close(c);
  free(c);
}

static struct conn *pool_take(const char *key)
{
  double now = lb_now_ms();
  struct conn *got = NULL, *stale = NULL;
  pthread_mutex_lock(&g_pool_lock);
  for (struct conn **at = &g_idle; *at; ) {
    struct conn *c = *at;
    if (now - c->idle_since > POOL_IDLE_MS) {
      *at = c->idle_next;
      g_idle_n--;
      c->idle_next = stale;
      stale = c;
      continue;
    }
    if (!got && !strcmp(c->key, key)) {
      *at = c->idle_next;
      g_idle_n--;
      got = c;
      continue;
    }
    at = &c->idle_next;
  }
  pthread_mutex_unlock(&g_pool_lock);
  while (stale) {
    struct conn *n = stale->idle_next;
    conn_destroy(stale);
    stale = n;
  }
  if (got) got->idle_next = NULL;
  return got;
}

static void pool_put(struct conn *c)
{
  struct conn *drop = NULL;
  c->idle_since = lb_now_ms();
  pthread_mutex_lock(&g_pool_lock);
  c->idle_next = g_idle;
  g_idle = c;
  g_idle_n++;
  if (g_idle_n > POOL_MAX) {                       /* the oldest goes */
    struct conn **at = &g_idle;
    while ((*at)->idle_next) at = &(*at)->idle_next;
    drop = *at;
    *at = NULL;
    g_idle_n--;
  }
  pthread_mutex_unlock(&g_pool_lock);
  if (drop) conn_destroy(drop);
}

/* As in browsers, at most six exchanges with a host at a time: the next one
 * finds a connection already open, and a page's burst of requests does not
 * lose its connection attempts to a server or router that sees a flood. */
#define HOST_PARALLEL 6
static struct { char key[300]; int active; } g_hosts[64];
static pthread_cond_t g_host_free = PTHREAD_COND_INITIALIZER;
static int host_enter(const char *key)
{
  struct timespec until;
  clock_gettime(CLOCK_REALTIME, &until);
  until.tv_sec += 10;                  /* requests a server holds open do not block the host for good */
  pthread_mutex_lock(&g_pool_lock);
  int at = -1;
  for (;;) {
    int spare = -1;
    at = -1;
    for (int i = 0; i < 64 && at < 0; ++i) {
      if (g_hosts[i].active && !strcmp(g_hosts[i].key, key)) at = i;
      else if (!g_hosts[i].active) spare = i;
    }
    if (at < 0) {
      at = spare;
      if (at >= 0) snprintf(g_hosts[at].key, sizeof g_hosts[at].key, "%s", key);
      break;
    }
    if (g_hosts[at].active < HOST_PARALLEL || !atomic_load(&g_network_online)) break;
    if (pthread_cond_timedwait(&g_host_free, &g_pool_lock, &until) == ETIMEDOUT) break;
  }
  if (at >= 0) g_hosts[at].active++;
  pthread_mutex_unlock(&g_pool_lock);
  return at;
}
static void host_leave(int at)
{
  if (at < 0) return;
  pthread_mutex_lock(&g_pool_lock);
  g_hosts[at].active--;
  pthread_cond_broadcast(&g_host_free);
  pthread_mutex_unlock(&g_pool_lock);
}

/* One request/response exchange, no redirects. */
static __thread int t_fetch_raw;            /* the caller wants the bytes */
static __thread size_t t_fetch_limit;       /* give up on a longer answer; 0: any */

static int http_exchange_on(const char *key, struct url u, const char *url, const char *method, const char *extra_headers,
                            const unsigned char *body, size_t body_len, struct response *r, const char *ua);
static int http_exchange(const char *url, const char *method, const char *extra_headers,
                         const unsigned char *body, size_t body_len, struct response *r, const char *ua)
{
  struct url u;
  if (url_parse(url, &u) != 0 || !u.host) {
    url_free(&u);
    r->error = lb_strdup("bad URL");
    return -1;
  }
  char key[300];
  snprintf(key, sizeof key, "%s://%s:%d", u.scheme, u.host, u.port >= 0 ? u.port : !strcmp(u.scheme, "https") ? 443 : 80);
  const int slot = host_enter(key);
  const int rc = http_exchange_on(key, u, url, method, extra_headers, body, body_len, r, ua);
  host_leave(slot);
  return rc;
}
static int http_exchange_on(const char *key, struct url u, const char *url, const char *method, const char *extra_headers,
                            const unsigned char *body, size_t body_len, struct response *r, const char *ua)
{
  int reused = 0;
  const double began = lb_now_ms();
  double opened = began, answered = 0;
  struct conn *c = pool_take(key);
  if (c) reused = 1;
retry:
  if (!c) {
    c = calloc(1, sizeof *c);
    if (!c || conn_open(c, &u, &r->error) != 0) {
      free(c);
      url_free(&u);
      return -1;
    }
    snprintf(c->key, sizeof c->key, "%s", key);
  }
  opened = lb_now_ms();
  char *cookies = cookie_header(url);
  struct buf req = { 0 };
  buf_printf(&req, "%s %s%s%s HTTP/1.1\r\nHost: %s", method, u.path && u.path[0] ? u.path : "/",
             u.query ? "?" : "", u.query ? u.query : "", u.host);
  if (u.port >= 0) buf_printf(&req, ":%d", u.port);
  buf_printf(&req, "\r\nUser-Agent: %s\r\nAccept-Encoding: %s\r\n"
                   "Connection: keep-alive\r\n", ua,
#ifndef LB_NO_ZLIB
                   "gzip, deflate"
#else
                   "identity"
#endif
            );
  if (!extra_headers || !strcasestr(extra_headers, "accept:"))
    buf_puts(&req, t_fetch_navigation
             ? "Accept: text/html,application/xhtml+xml,application/xml;q=0.9,image/avif,image/webp,image/apng,*/*;q=0.8\r\n"
             "Upgrade-Insecure-Requests: 1\r\nSec-Fetch-Dest: document\r\nSec-Fetch-Mode: navigate\r\n"
             "Sec-Fetch-Site: none\r\nSec-Fetch-User: ?1\r\n"
             : "Accept: */*\r\n");
  if (!extra_headers || !strcasestr(extra_headers, "accept-language:"))
    buf_puts(&req, "Accept-Language: ja-JP,ja;q=0.9,en-US;q=0.8,en;q=0.7\r\n");
  if (cookies[0]) buf_printf(&req, "Cookie: %s\r\n", cookies);
  free(cookies);
  if (extra_headers) buf_puts(&req, extra_headers);
  if (body || strcmp(method, "GET")) buf_printf(&req, "Content-Length: %zu\r\n", body_len);
  buf_puts(&req, "\r\n");
  if (body && body_len) buf_put(&req, body, body_len);
  ptrdiff_t sent = 0;
  while ((size_t)sent < req.len) {
    ptrdiff_t n = conn_write(c, req.p + sent, req.len - (size_t)sent);
    if (n <= 0) break;
    sent += n;
  }
  free(req.p);
  if ((size_t)sent < req.len) {
    conn_destroy(c);
    c = NULL;
    if (reused) {
      reused = 0;  /* the server had closed it */
      goto retry;
    }
    url_free(&u);
    r->error = lb_strdup("HTTP request send failed");
    return -1;
  }
  struct buf in = { 0 };
  struct http_frame frame = { 0 };
  int framing = 0, received_eof = 0;
  char chunk[16384];
  for (;;) {
    ptrdiff_t n = conn_read(c, chunk, sizeof chunk);
    if (n <= 0) {
      received_eof = n == 0;
      break;
    }
    if (!in.len) answered = lb_now_ms();
    buf_put(&in, chunk, (size_t)n);
    framing = http_frame_feed(&frame, in.p, in.len, method);
    if (!framing && t_fetch_limit && in.len > t_fetch_limit) framing = -1;
    if (framing) break;
  }
  if (!in.len && reused && g_verbose)
    LB_LOG("kept connection gone after %.0fms (idle %.0fms): %.100s\n", lb_now_ms() - opened, opened - c->idle_since, url);
  if (!in.len && reused) {                         /* closed before it answered: try a fresh one */
    conn_destroy(c);
    c = NULL;
    reused = 0;
    free(in.p);
    goto retry;
  }
  if (g_verbose && lb_now_ms() - began > 700)
    LB_LOG("slow fetch %.0fms (%s %.0f, answer %.0f, body %.0f; %zu bytes): %.120s\n", lb_now_ms() - began,
           reused ? "reused" : "connect", opened - began, answered - opened, lb_now_ms() - answered, in.len, url);
  /* Kept for the next request when the response ended by its own framing
   * and neither side asked to close. */
  int keep = framing > 0 && frame.complete && !frame.close_delimited && in.len >= 12 &&
             !strncmp(in.p, "HTTP/1.1", 8);
  if (keep) {
    const char *he = memmem(in.p, in.len, "\r\n\r\n", 4);
    for (const char *l = in.p; he && l < he && keep; l = strstr(l, "\r\n") + 2) {
      if (!strncasecmp(l, "connection:", 11)) {
        const char *eol = strstr(l, "\r\n");
        for (const char *q = l + 11; q + 5 <= eol; ++q) if (!strncasecmp(q, "close", 5)) {
            keep = 0;
            break;
          }
      }
      if (!strstr(l, "\r\n")) break;
    }
  }
  if (keep && atomic_load(&g_network_online)) pool_put(c);
  else conn_destroy(c);
  c = NULL;
  url_free(&u);
  if (framing < 0 || (!frame.complete &&
                      !(received_eof && frame.headers && frame.close_delimited))) {
    free(in.p);
    r->error = lb_strdup(framing < 0 ? "invalid HTTP response framing" : "incomplete HTTP response");
    return -1;
  }
  /* Informational responses precede the final response, without a body. */
  if (frame.start) {
    in.len -= frame.start;
    memmove(in.p, in.p + frame.start, in.len);
    in.p[in.len] = 0;
  }
  char *head_end = in.p ? strstr(in.p, "\r\n\r\n") : NULL;
  if (!head_end) {
    free(in.p);
    r->error = lb_strdup("no HTTP response");
    return -1;
  }
  r->status = atoi(in.p + strcspn(in.p, " "));
  struct buf h = { 0 };
  for (char *line = strstr(in.p, "\r\n") + 2; line < head_end; ) {
    char *eol = strstr(line, "\r\n");
    char *colon = memchr(line, ':', (size_t)(eol - line));
    if (colon) {
      for (char *k = line; k < colon; ++k) *k = (char)tolower((unsigned char)*k);
      buf_put(&h, line, (size_t)(eol - line));
      buf_puts(&h, "\n");
      if (!strncmp(line, "set-cookie:", 11)) {
        char *v = lb_strndup(colon + 1, (size_t)(eol - colon - 1));
        char *vv = v;
        while (*vv == ' ') vv++;
        cookie_set(url, vv, 0);
        free(v);
      }
    }
    line = eol + 2;
  }
  r->headers = buf_take(&h);
  const unsigned char *b = (unsigned char *)head_end + 4;
  size_t blen = in.len - (size_t)((char *)b - in.p);
  if (frame.no_body) blen = 0;
  char *te = header_get(r->headers, "transfer-encoding");
  if (te && strcasestr(te, "chunked")) {
    struct buf out = { 0 };
    size_t i = 0;
    while (i < blen) {
      size_t size = strtoul((const char *)b + i, NULL, 16);
      const unsigned char *crlf = memmem(b + i, blen - i, "\r\n", 2);
      if (!crlf || size == 0) break;
      i = (size_t)(crlf - b) + 2;
      if (i + size > blen) size = blen - i;
      buf_put(&out, b + i, size);
      i += size + 2;
    }
    r->length = out.len;
    r->body = (unsigned char *)buf_take(&out);
  } else {
    char *cl = header_get(r->headers, "content-length");
    if (cl && (size_t)atol(cl) < blen) blen = (size_t)atol(cl);
    free(cl);
    r->body = malloc(blen + 1);
    if (r->body) {
      memcpy(r->body, b, blen);
      r->body[blen] = 0;
      r->length = blen;
    }
  }
  free(te);
  free(in.p);
  body_decode(r);
  return 0;
}

#ifndef LB_NO_ZLIB
/* Servers may gzip/deflate a body even when asked for identity. */
static void body_decode(struct response *r)
{
  char *ce = header_get(r->headers, "content-encoding");
  int enc = ce && (strcasestr(ce, "gzip") || strcasestr(ce, "deflate"));
  free(ce);
  if (!enc || !r->body || !r->length) return;
  z_stream z;
  memset(&z, 0, sizeof z);
  if (inflateInit2(&z, 15 + 32) != Z_OK) return;
  size_t cap = r->length * 4 + 1024, len = 0;
  unsigned char *out = malloc(cap + 1);
  int rc = Z_OK;
  z.next_in = r->body;
  z.avail_in = (uInt)r->length;
  while (out && rc == Z_OK) {
    if (len == cap) {
      if (cap > ((size_t)1 << 30)) {
        rc = Z_MEM_ERROR;
        break;
      }
      cap *= 2;
      unsigned char *n = realloc(out, cap + 1);
      if (!n) {
        rc = Z_MEM_ERROR;
        break;
      }
      out = n;
    }
    z.next_out = out + len;
    z.avail_out = (uInt)(cap - len);
    rc = inflate(&z, Z_NO_FLUSH);
    len = cap - z.avail_out;
  }
  inflateEnd(&z);
  if (!out || (rc != Z_STREAM_END && !len)) {
    free(out);
    return;
  }
  out[len] = 0;
  free(r->body);
  r->body = out;
  r->length = len;
}
#else
static void body_decode(struct response *r) {
  (void)r;
}
#endif

static int is_font_path(const char *p)
{
  static const char *dirs[] = { "/usr/share/fonts", "/usr/local/share/fonts",
                                "/System/Library/Fonts", "/Library/Fonts", NULL
                              };
  for (int i = 0; dirs[i]; ++i) if (!strncmp(p, dirs[i], strlen(dirs[i]))) return 1;
  return strstr(p, "/.fonts/") || strstr(p, "/.local/share/fonts/") || strstr(p, "/fonts/");
}

static const char *mime_of_path(const char *path)
{
  const char *dot = strrchr(path, '.');
  if (!dot) return "application/octet-stream";
  static const char *map[][2] = {
    { ".html", "text/html" }, { ".htm", "text/html" }, { ".css", "text/css" },
    { ".js", "text/javascript" }, { ".mjs", "text/javascript" },
    { ".json", "application/json" }, { ".png", "image/png" }, { ".jpg", "image/jpeg" },
    { ".jpeg", "image/jpeg" }, { ".gif", "image/gif" }, { ".svg", "image/svg+xml" },
    { ".webp", "image/webp" }, { ".txt", "text/plain" }, { NULL, NULL }
  };
  for (int i = 0; map[i][0]; ++i) if (!strcasecmp(dot, map[i][0])) return map[i][1];
  return "application/octet-stream";
}

/* Reuse explicitly fresh public subresources across document lifetimes.
 * Documents and requests with custom headers bypass this cache. Cookie and UA
 * are part of the key; redirects, Set-Cookie and arbitrary Vary are excluded. */
#define HTTP_CACHE_SLOTS 128
#define HTTP_CACHE_BYTES (32u * 1024u * 1024u)
struct http_cached {
  char *key;
  double expires, used;
  struct response r;
};
static struct http_cached g_http_cache[HTTP_CACHE_SLOTS];
static size_t g_http_cache_bytes;
static pthread_mutex_t g_http_cache_lock = PTHREAD_MUTEX_INITIALIZER;

static int response_copy(struct response *to, const struct response *from)
{
  memset(to, 0, sizeof *to);
  to->status = from->status;
  to->url = lb_strdup(from->url);
  to->headers = lb_strdup(from->headers);
  to->body = (unsigned char *)lb_strndup((const char *)from->body, from->length);
  to->length = from->length;
  if (to->url && to->headers && to->body) return 1;
  response_free(to);
  return 0;
}

static char *http_cache_key(const char *url, const char *ua)
{
  char *cookies = cookie_header(url);
  struct buf key = { 0 };
  buf_printf(&key, "%s\n%s\n%s", url, ua, cookies ? cookies : "");
  free(cookies);
  return buf_take(&key);
}

static void http_cache_drop(int i)
{
  g_http_cache_bytes -= g_http_cache[i].r.length;
  free(g_http_cache[i].key);
  response_free(&g_http_cache[i].r);
  memset(&g_http_cache[i], 0, sizeof g_http_cache[i]);
}

static int http_cache_get(const char *key, struct response *r)
{
  int found = 0;
  double now = lb_now_ms();
  pthread_mutex_lock(&g_http_cache_lock);
  for (int i = 0; i < HTTP_CACHE_SLOTS; ++i) {
    if (!g_http_cache[i].key) continue;
    if (g_http_cache[i].expires <= now) {
      http_cache_drop(i);
      continue;
    }
    if (!strcmp(g_http_cache[i].key, key)) {
      found = response_copy(r, &g_http_cache[i].r);
      g_http_cache[i].used = now;
      break;
    }
  }
  pthread_mutex_unlock(&g_http_cache_lock);
  return found;
}

static void http_cache_put(const char *key, const char *url, const struct response *r)
{
  if (r->status != 200 || !r->body || r->length > HTTP_CACHE_BYTES / 4 ||
      !r->url || strcmp(url, r->url)) return;
  char *cc = header_get(r->headers, "cache-control");
  char *vary = header_get(r->headers, "vary");
  char *cookie = header_get(r->headers, "set-cookie");
  char *age = header_get(r->headers, "age");
  const char *ma = cc ? strcasestr(cc, "max-age=") : NULL;
  double ttl = ma ? strtod(ma + 8, NULL) : 0;
  if (age) ttl -= strtod(age, NULL);
  int usable = cc && strcasestr(cc, "public") && !strcasestr(cc, "no-store") &&
               !strcasestr(cc, "no-cache") && !strcasestr(cc, "private") && !cookie &&
               (!vary || !strcasecmp(vary, "accept-encoding")) && ttl > 0;
  free(cc);
  free(vary);
  free(cookie);
  free(age);
  if (!usable) return;
  struct response copy;
  if (!response_copy(&copy, r)) return;
  char *saved_key = lb_strdup(key);
  if (!saved_key) {
    response_free(&copy);
    return;
  }
  pthread_mutex_lock(&g_http_cache_lock);
  for (int i = 0; i < HTTP_CACHE_SLOTS; ++i)
    if (g_http_cache[i].key && !strcmp(g_http_cache[i].key, key)) http_cache_drop(i);
  int slot;
  for (;;) {
    slot = -1;
    int oldest = -1;
    for (int i = 0; i < HTTP_CACHE_SLOTS; ++i) {
      if (!g_http_cache[i].key) {
        slot = i;
        continue;
      }
      if (oldest < 0 || g_http_cache[i].used < g_http_cache[oldest].used) oldest = i;
    }
    if (slot >= 0 && g_http_cache_bytes + r->length <= HTTP_CACHE_BYTES) break;
    if (oldest < 0) break;
    http_cache_drop(oldest);
  }
  g_http_cache[slot] = (struct http_cached) {
    saved_key, lb_now_ms() + fmin(ttl, 86400) * 1000, lb_now_ms(), copy
  };
  g_http_cache_bytes += copy.length;
  pthread_mutex_unlock(&g_http_cache_lock);
}

static int lb_fetch_hops(const char *url, const char *method, const char *headers,
                         const unsigned char *body, size_t body_len, struct response *r,
                         char **frag, const char *ua);

/* GET or any method; follows redirects.  Always fills r (r->error on
 * failure).  r->url keeps the fragment: the request's, or the one a
 * redirect's Location gave (fragments never go on the wire). */
/* ---------------------------------------------------------- encodings --- */

/* The page's own encoding ("" = UTF-8): what scripts and style sheets that
 * name none are in, and what its forms are sent in. */
static char g_doc_charset[32];
static pthread_mutex_t g_doc_charset_lock = PTHREAD_MUTEX_INITIALIZER;

/* The iconv name of an HTML encoding label; "" for UTF-8, NULL unknown. */
static const char *charset_name(const char *label)
{
  static const struct {
    const char *label, *name;
  } map[] = {
    { "utf-8", "" }, { "utf8", "" }, { "unicode-1-1-utf-8", "" },
    { "shift_jis", "CP932" }, { "shift-jis", "CP932" }, { "sjis", "CP932" }, { "x-sjis", "CP932" },
    { "windows-31j", "CP932" }, { "ms_kanji", "CP932" }, { "ms932", "CP932" },
    { "euc-jp", "EUC-JP" }, { "x-euc-jp", "EUC-JP" }, { "iso-2022-jp", "ISO-2022-JP" },
    { "gb2312", "GB18030" }, { "gbk", "GB18030" }, { "gb18030", "GB18030" }, { "x-gbk", "GB18030" },
    { "big5", "BIG5" }, { "big5-hkscs", "BIG5-HKSCS" },
    { "euc-kr", "CP949" }, { "ks_c_5601-1987", "CP949" }, { "windows-949", "CP949" },
    { "iso-8859-1", "CP1252" }, { "latin1", "CP1252" }, { "us-ascii", "CP1252" }, { "ascii", "CP1252" },
    { "iso-8859-2", "ISO-8859-2" }, { "iso-8859-5", "ISO-8859-5" }, { "iso-8859-7", "ISO-8859-7" },
    { "iso-8859-9", "CP1254" }, { "iso-8859-15", "ISO-8859-15" },
    { "windows-1250", "CP1250" }, { "windows-1251", "CP1251" }, { "windows-1252", "CP1252" },
    { "windows-1253", "CP1253" }, { "windows-1254", "CP1254" }, { "windows-1255", "CP1255" },
    { "windows-1256", "CP1256" }, { "windows-1257", "CP1257" }, { "windows-1258", "CP1258" },
    { "koi8-r", "KOI8-R" }, { "koi8-u", "KOI8-U" }, { "windows-874", "CP874" }, { "tis-620", "CP874" },
    { "utf-16", "UTF-16LE" }, { "utf-16le", "UTF-16LE" }, { "utf-16be", "UTF-16BE" },
  };
  for (size_t i = 0; i < sizeof map / sizeof *map; ++i) if (!strcasecmp(label, map[i].label)) return map[i].name;
  return NULL;
}

/* The label after "charset" [=] at p, which may be quoted. */
static int charset_label(const char *p, const char *end, char *out, size_t cap)
{
  size_t n = 0;
  while (p < end && isspace((unsigned char)*p)) p++;
  if (p >= end || *p++ != '=') return 0;
  while (p < end && (isspace((unsigned char)*p) || *p == '"' || *p == '\'')) p++;
  while (p < end && n + 1 < cap && (isalnum((unsigned char)*p) || strchr("-_:.", *p)) && *p) out[n++] = *p++;
  out[n] = 0;
  return n > 0;
}

/* The length of the valid UTF-8 character at s (n > 0 bytes left), else 0. */
static size_t utf8_char_len(const unsigned char *s, size_t n)
{
  if (s[0] < 0x80) return 1;
  size_t len = s[0] >= 0xc2 && s[0] <= 0xdf ? 2 : (s[0] & 0xf0) == 0xe0 ? 3 : s[0] >= 0xf0 && s[0] <= 0xf4 ? 4 : 0;
  if (!len || len > n) return 0;
  for (size_t i = 1; i < len; ++i) if ((s[i] & 0xc0) != 0x80) return 0;
  if ((s[0] == 0xe0 && s[1] < 0xa0) || (s[0] == 0xf0 && s[1] < 0x90) || (s[0] == 0xf4 && s[1] > 0x8f)) return 0;
  return len;
}

/* in as `to`, read as `from`; what cannot be converted becomes bad. */
static char *charset_convert(const char *to, const char *from, const char *in, size_t n, const char *bad, size_t *outlen)
{
  iconv_t cd = iconv_open(to, from);
  if (cd == (iconv_t)-1) return NULL;
  struct buf b = { 0 };
  char chunk[4096];
  char *src = (char *)in;
  size_t left = n;
  while (left) {
    char *dst = chunk;
    size_t room = sizeof chunk;
    size_t rc = iconv(cd, &src, &left, &dst, &room);
    int err = errno;
    if (dst > chunk) buf_put(&b, chunk, (size_t)(dst - chunk));
    if (rc != (size_t)-1 || (err == E2BIG && dst > chunk)) continue;
    buf_puts(&b, bad);
    const size_t skip = strcmp(from, "UTF-8") ? 1 : utf8_char_len((const unsigned char *)src, left);
    src += skip ? skip : 1;
    left -= skip ? skip : 1;
  }
  iconv_close(cd);
  buf_put(&b, "", 1);
  if (!b.p) return NULL;
  *outlen = b.len - 1;
  return buf_take(&b);
}

/* Turn a text response into the UTF-8 everything here works in: from the
 * encoding the server, a byte order mark or the document names. */
static void response_to_utf8(struct response *r, int document)
{
  if (!r->body || !r->length) return;
  char *type = header_get(r->headers, "content-type"), label[32] = "";
  const int html = type && strcasestr(type, "html");
  const int text = type ? html || strcasestr(type, "text/") || strcasestr(type, "script") ||
                   strcasestr(type, "json") || strcasestr(type, "xml") : 1;
  const char *cs = type ? strcasestr(type, "charset") : NULL;
  if (cs) charset_label(cs + 7, type + strlen(type), label, sizeof label);
  free(type);
  if (!text) return;
  const unsigned char *b = r->body;
  size_t n = r->length;
  if (n >= 3 && !memcmp(b, "\xef\xbb\xbf", 3)) {
    memmove(r->body, b + 3, n - 3);
    r->length = n -= 3;
    r->body[n] = 0;
    strcpy(label, "utf-8");
  } else if (n >= 2 && ((b[0] == 0xff && b[1] == 0xfe) || (b[0] == 0xfe && b[1] == 0xff)))
    strcpy(label, b[0] == 0xff ? "utf-16le" : "utf-16be");
  if (!label[0] && (html || document)) {
    const char *p = (const char *)b, *end = p + (n < 4096 ? n : 4096);
    while (!label[0] && p < end && (p = memchr(p, '<', (size_t)(end - p))) != NULL) {
      if (end - p > 6 && !strncasecmp(p, "<meta", 5)) {
        const char *gt = memchr(p, '>', (size_t)(end - p));
        for (const char *c = p; gt && c + 7 < gt; ++c)
          if (!strncasecmp(c, "charset", 7) && charset_label(c + 7, gt, label, sizeof label)) break;
      }
      p++;
    }
    if (!strncasecmp(label, "utf-16", 6)) strcpy(label, "utf-8");     /* it was read as ASCII */
  }
  const char *from = label[0] ? charset_name(label) : NULL;
  size_t ok = 0;
  for (size_t k; (!from || !*from) && ok < n; ok += k) if (!(k = utf8_char_len(b + ok, n - ok))) break;
  if (ok == n) {
    from = "";
  } else if (!from) {
    pthread_mutex_lock(&g_doc_charset_lock);
    snprintf(label, sizeof label, "%s", document ? "" : g_doc_charset);
    pthread_mutex_unlock(&g_doc_charset_lock);
    from = label[0] ? charset_name(label) : document ? "CP1252" : "";
    if (!from) from = "";
  }
  /* Scripts often come unlabelled in the other Japanese encoding. */
  if (!document && *from && !cs && (!strcmp(from, "EUC-JP") || !strcmp(from, "CP932"))) {
    int bad[2] = { 0, 0 };
    for (int k = 0; k < 2; ++k) {
      size_t len = 0;
      char *t = charset_convert("UTF-8", k ? "CP932" : "EUC-JP", (const char *)b, n, "\xef\xbf\xbd", &len);
      for (const char *q = t; q && (q = strstr(q, "\xef\xbf\xbd")) != NULL; q += 3) bad[k]++;
      free(t);
    }
    if (bad[0] != bad[1]) from = bad[0] < bad[1] ? "EUC-JP" : "CP932";
  }
  if (document) {
    pthread_mutex_lock(&g_doc_charset_lock);
    snprintf(g_doc_charset, sizeof g_doc_charset, "%s", from[0] ? label[0] ? label : "windows-1252" : "");
    pthread_mutex_unlock(&g_doc_charset_lock);
  }
  char *out = NULL;
  size_t len = 0;
  if (*from) out = charset_convert("UTF-8", from, (const char *)r->body, n, "\xef\xbf\xbd", &len);
  else if (ok < n) {
    struct buf o = { 0 };
    for (size_t i = 0, k; i < n; i += k ? k : 1) {
      k = utf8_char_len(b + i, n - i);
      if (k) buf_put(&o, (const char *)b + i, k);
      else buf_puts(&o, "\xef\xbf\xbd");
    }
    len = o.len;
    buf_put(&o, "", 1);
    out = buf_take(&o);
  }
  if (!out) return;
  free(r->body);
  r->body = (unsigned char *)out;
  r->length = len;
}

static int lb_fetch_bytes(const char *url, const char *method, const char *headers,
                          const unsigned char *body, size_t body_len, struct response *r);
static int lb_fetch(const char *url, const char *method, const char *headers,
                    const unsigned char *body, size_t body_len, struct response *r)
{
  int rc = lb_fetch_bytes(url, method, headers, body, body_len, r);
  if (rc == 0 && !t_fetch_raw) response_to_utf8(r, t_fetch_navigation);
  return rc;
}

static int lb_fetch_bytes(const char *url, const char *method, const char *headers,
                          const unsigned char *body, size_t body_len, struct response *r)
{
  if (!url) {
    memset(r, 0, sizeof *r);
    r->error = lb_strdup("could not resolve URL");
    return -1;
  }
  char ua[sizeof g_user_agent];
  pthread_mutex_lock(&g_user_agent_lock);
  memcpy(ua, g_user_agent, sizeof ua);
  pthread_mutex_unlock(&g_user_agent_lock);
  int cacheable = !t_fetch_navigation && (!method || !strcmp(method, "GET")) &&
                  (!headers || !*headers || (!strncmp(headers, "origin: ", 8) && strstr(headers, "\r\n") == headers + strlen(headers) - 2)) &&
                  !body_len && !strchr(url, '#') &&
                  (!strncmp(url, "https://", 8) || !strncmp(url, "http://", 7));
  char *key = cacheable ? http_cache_key(url, ua) : NULL;
  if (key && atomic_load(&g_network_online) && http_cache_get(key, r)) {
    LB_LOG("HTTP cache %s\n", url);
    free(key);
    return 0;
  }
  const char *hash = strchr(url, '#');
  char *frag = hash ? lb_strdup(hash) : NULL;
  int rc = lb_fetch_hops(url, method, headers, body, body_len, r, &frag, ua);
  if (frag && r->url) {
    struct buf b = { 0 };
    buf_puts(&b, r->url);
    buf_puts(&b, frag);
    free(r->url);
    r->url = buf_take(&b);
  }
  free(frag);
  if (rc == 0 && key) http_cache_put(key, url, r);
  free(key);
  return rc;
}

static int lb_fetch_hops(const char *url, const char *method, const char *headers,
                         const unsigned char *body, size_t body_len, struct response *r,
                         char **frag, const char *ua)
{
  memset(r, 0, sizeof *r);
  char *cur = lb_strdup(url);
  char *hash = strchr(cur, '#');
  if (hash) *hash = '\0';
  if (!method) method = "GET";
  for (int hop = 0; hop < 10; ++hop) {
    struct url u;
    if (url_parse(cur, &u) != 0) {
      r->error = lb_strdup("unsupported URL");
      r->url = cur;
      return -1;
    }
    if (!strcmp(u.scheme, "about")) {
      r->status = 200;
      r->headers = lb_strdup("content-type: text/html\n");
      r->body = (unsigned char *)lb_strdup("");
      url_free(&u);
      r->url = cur;
      return 0;
    }
    if (!strcmp(u.scheme, "data")) {
      const char *comma = strchr(cur + 5, ',');
      if (!comma) {
        url_free(&u);
        r->error = lb_strdup("bad data URL");
        r->url = cur;
        return -1;
      }
      char *meta = lb_strndup(cur + 5, (size_t)(comma - cur - 5));
      int b64 = strstr(meta, ";base64") != NULL;
      char *semi = strchr(meta, ';');
      if (semi) *semi = '\0';
      struct buf h = { 0 };
      buf_printf(&h, "content-type: %s\n", meta[0] ? meta : "text/plain");
      r->headers = buf_take(&h);
      char *dec = percent_decode(comma + 1, strlen(comma + 1));
      if (b64) r->body = base64_decode(dec, strlen(dec), &r->length), free(dec);
      else {
        r->body = (unsigned char *)dec;
        r->length = strlen(dec);
      }
      free(meta);
      r->status = 200;
      url_free(&u);
      r->url = cur;
      return 0;
    }
    if (!strcmp(u.scheme, "file")) {
      char *path = percent_decode(u.path, strlen(u.path));
      FILE *f = fopen(path, "rb");
      if (f) {
        struct buf b = { 0 };
        char tmp[65536];
        size_t n;
        while ((n = fread(tmp, 1, sizeof tmp, f)) > 0) buf_put(&b, tmp, n);
        fclose(f);
        r->status = 200;
        r->length = b.len;
        r->body = (unsigned char *)buf_take(&b);
        struct buf h = { 0 };
        buf_printf(&h, "content-type: %s\n", mime_of_path(path));
        r->headers = buf_take(&h);
      } else {
        r->status = 404;
        r->error = lb_strdup(strerror(errno));
      }
      free(path);
      url_free(&u);
      r->url = cur;
      return r->error ? -1 : 0;
    }
    if (strcmp(u.scheme, "http") && strcmp(u.scheme, "https")) {
      url_free(&u);
      r->error = lb_strdup("unsupported scheme");
      r->url = cur;
      return -1;
    }
    url_free(&u);
    if (http_exchange(cur, method, headers, body, body_len, r, ua) != 0) {
      r->url = cur;
      return -1;
    }
    if (r->status >= 300 && r->status < 400 && r->status != 304) {
      char *loc = header_get(r->headers, "location");
      if (loc) {
        char *next = url_resolve(cur, loc);
        free(loc);
        free(cur);
        cur = next;
        char *h = strchr(cur, '#');
        if (h) {
          free(*frag);
          *frag = lb_strdup(h);
          *h = '\0';
        }
        if (r->status != 307 && r->status != 308) {
          method = "GET";
          body = NULL;
          body_len = 0;
        }
        free(r->headers);
        free(r->body);
        r->headers = NULL;
        r->body = NULL;
        r->length = 0;
        continue;
      }
    }
    r->url = cur;
    return 0;
  }
  r->error = lb_strdup("too many redirects");
  r->url = cur;
  return -1;
}

/* ======================================================================== *
 * Headless OpenGL: an EGL pbuffer is the page's framebuffer 0
 * ======================================================================== */

typedef void (*gl_viewport_fn)(GLint, GLint, GLsizei, GLsizei);
typedef void (*gl_clear_color_fn)(GLfloat, GLfloat, GLfloat, GLfloat);
typedef void (*gl_clear_fn)(GLbitfield);
typedef void (*gl_read_pixels_fn)(GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *);
typedef void (*gl_finish_fn)(void);
typedef const GLubyte *(*gl_get_string_fn)(GLenum);
typedef void (*gl_pixel_storei_fn)(GLenum, GLint);

static struct {
  EGLDisplay dpy;
  EGLConfig cfg;
  EGLContext ctx;
  EGLSurface surf;
  int w, h, es;
  gl_viewport_fn viewport;
  gl_clear_color_fn clear_color;
  gl_clear_fn clear;
  gl_read_pixels_fn read_pixels;
  gl_finish_fn finish;
  gl_pixel_storei_fn pixel_storei;
} g_gl;

/* eglGetProcAddress may legally return NULL for core entry points; the GL
 * library the context came from has them. */
static void *gl_proc(const char *name)
{
  void *p = (void *)eglGetProcAddress(name);
  if (p) return p;
  static void *libs[3];
  static int opened;
  if (!opened) {
    opened = 1;
    libs[0] = dlopen("libGL.so.1", RTLD_LAZY | RTLD_GLOBAL);
    libs[1] = dlopen("libOpenGL.so.0", RTLD_LAZY | RTLD_GLOBAL);
    libs[2] = dlopen("libGLESv2.so.2", RTLD_LAZY | RTLD_GLOBAL);
  }
  for (int i = 0; i < 3; ++i) if (libs[i] && (p = dlsym(libs[i], name))) return p;
  return dlsym(RTLD_DEFAULT, name);
}

static int gl_surface(int w, int h)
{
  if (g_gl.surf != EGL_NO_SURFACE && g_gl.w == w && g_gl.h == h) return 0;
  const EGLint attrs[] = { EGL_WIDTH, w, EGL_HEIGHT, h, EGL_NONE };
  EGLSurface s = eglCreatePbufferSurface(g_gl.dpy, g_gl.cfg, attrs);
  if (s == EGL_NO_SURFACE) return -1;
  if (!eglMakeCurrent(g_gl.dpy, s, s, g_gl.ctx)) {
    eglDestroySurface(g_gl.dpy, s);
    return -1;
  }
  if (g_gl.surf != EGL_NO_SURFACE) eglDestroySurface(g_gl.dpy, g_gl.surf);
  g_gl.surf = s;
  g_gl.w = w;
  g_gl.h = h;
  return 0;
}

static int gl_open(int w, int h)
{
  PFNEGLGETPLATFORMDISPLAYEXTPROC get_platform_display =
    (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
  const char *client = eglQueryString(EGL_NO_DISPLAY, EGL_EXTENSIONS);
  g_gl.dpy = EGL_NO_DISPLAY;
  g_gl.surf = EGL_NO_SURFACE;
  /* Surfaceless first: it needs no display server, which is what a
   * pipe-driven browser under an emulator or CI has. */
  if (get_platform_display && client && strstr(client, "EGL_MESA_platform_surfaceless"))
    g_gl.dpy = get_platform_display(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL);
  EGLint major, minor;
  if (g_gl.dpy == EGL_NO_DISPLAY || !eglInitialize(g_gl.dpy, &major, &minor)) {
    g_gl.dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (g_gl.dpy == EGL_NO_DISPLAY || !eglInitialize(g_gl.dpy, &major, &minor)) {
      fprintf(stderr, "luna-browser: no EGL display\n");
      return -1;
    }
  }
  for (int es = 0; es < 2 && !g_gl.ctx; ++es) {
    if (!eglBindAPI(es ? EGL_OPENGL_ES_API : EGL_OPENGL_API)) continue;
    const EGLint cattrs[] = {
      EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
      EGL_RENDERABLE_TYPE, es ? EGL_OPENGL_ES3_BIT : EGL_OPENGL_BIT,
      EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
      EGL_NONE
    };
    EGLint n = 0;
    if (!eglChooseConfig(g_gl.dpy, cattrs, &g_gl.cfg, 1, &n) || n < 1) continue;
    const EGLint gl_attrs[] = {
      EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 3,
      EGL_CONTEXT_OPENGL_PROFILE_MASK, EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT, EGL_NONE
    };
    const EGLint es_attrs[] = { EGL_CONTEXT_MAJOR_VERSION, 3, EGL_NONE };
    g_gl.ctx = eglCreateContext(g_gl.dpy, g_gl.cfg, EGL_NO_CONTEXT, es ? es_attrs : gl_attrs);
    if (g_gl.ctx == EGL_NO_CONTEXT) g_gl.ctx = NULL;
    else g_gl.es = es;
  }
  if (!g_gl.ctx) {
    fprintf(stderr, "luna-browser: no GL 3.3 / GLES 3 context\n");
    return -1;
  }
  if (gl_surface(w, h) != 0) {
    fprintf(stderr, "luna-browser: pbuffer failed\n");
    return -1;
  }
  g_gl.viewport = (gl_viewport_fn)gl_proc("glViewport");
  g_gl.clear_color = (gl_clear_color_fn)gl_proc("glClearColor");
  g_gl.clear = (gl_clear_fn)gl_proc("glClear");
  g_gl.read_pixels = (gl_read_pixels_fn)gl_proc("glReadPixels");
  g_gl.finish = (gl_finish_fn)gl_proc("glFinish");
  g_gl.pixel_storei = (gl_pixel_storei_fn)gl_proc("glPixelStorei");
  gl_get_string_fn get_string = (gl_get_string_fn)gl_proc("glGetString");
  LB_LOG("GL %s (%s)\n", get_string ? (const char *)get_string(0x1F02 /* GL_VERSION */) : "?",
         g_gl.es ? "ES" : "desktop");
  return g_gl.viewport && g_gl.read_pixels && g_gl.clear ? 0 : -1;
}

/* ======================================================================== *
 * Page state
 * ======================================================================== */

struct lb_event {        /* pointer events recorded inside luna's input path */
  int kind;             /* 1 press, 2 release */
  int hit, button, drag_moved;
};

static struct {
  JSRuntime *rt;
  JSContext *ctx;
  char *url;
  char *base_url;              /* document base, independent of location */
  int w, h;                    /* viewport, CSS pixels */
  float scale;                 /* device pixels per CSS pixel */
  int ready;                   /* 0 loading, 1 interactive, 2 complete */
  double last_frame;
  char *nav_url;               /* a navigation requested by the page */
  char *nav_body;              /* non-NULL for a queued URL-encoded POST */
  int nav_kind;                /* NAV_*, of nav_url */
  int nav_to;                  /* NAV_GO: the history entry */
  char *profile;               /* --user-data-dir */
  char **boot_scripts;         /* Page.addScriptToEvaluateOnNewDocument */
  int nboot;
  char **bindings;             /* Runtime.addBinding */
  int nbindings;
  struct lb_event ev[16];
  int nev;
  unsigned press_uid;
  double press_x, press_y;
  int pressed;
  int dirty;
  /* Resources fetched for the renderer, by absolute URL. */
  struct {
    char *url;
    unsigned char *data;
    size_t len;
  } *cache;
  int ncache;
  /* Events for the embedder (CDP), JSON objects without the envelope. */
  void (*emit)(const char *method, const char *params_json);
} g_page;

/* The session history: entries with the same doc belong to one document. */
enum { NAV_PUSH, NAV_REPLACE, NAV_GO };
static struct {
  struct hist_entry { char *url, *state; unsigned doc; float x, y; int manual; } *e;
  int n, i;
  unsigned doc;
  int kind, to;                /* of the navigation under way */
  int pushed;                  /* the last change made an entry */
  int restore;                 /* the entry's scroll position is still to be set */
  double restore_until;
} g_hist;

static void hist_leave(void)
{
  if (g_hist.i < g_hist.n)
    luna_document_scroll_state(&g_hist.e[g_hist.i].x, &g_hist.e[g_hist.i].y, NULL, NULL);
}

static void hist_drop(int from)
{
  for (int k = from; k < g_hist.n; ++k) { free(g_hist.e[k].url); free(g_hist.e[k].state); }
  if (from < g_hist.n) g_hist.n = from;
}

/* The entry after the current one; what came after that is gone. */
static struct hist_entry *hist_push(unsigned doc)
{
  hist_drop(g_hist.n ? g_hist.i + 1 : 0);
  if (g_hist.n >= 100) {                      /* a page may push without end */
    free(g_hist.e[0].url);
    free(g_hist.e[0].state);
    memmove(g_hist.e, g_hist.e + 1, sizeof *g_hist.e * (size_t)--g_hist.n);
  }
  struct hist_entry *grown = realloc(g_hist.e, sizeof *grown * (size_t)(g_hist.n + 1));
  if (!grown) return NULL;
  g_hist.e = grown;
  g_hist.i = g_hist.n++;
  memset(&grown[g_hist.i], 0, sizeof *grown);
  grown[g_hist.i].doc = doc;
  g_hist.pushed = 1;
  return &grown[g_hist.i];
}

static void hist_set(char **slot, const char *text)
{
  char *copy = text ? strdup(text) : NULL;
  free(*slot);
  *slot = copy;
}

/* A new document is there, at url. */
static void hist_commit(const char *url)
{
  const int kind = g_hist.kind;
  const unsigned doc = ++g_hist.doc;
  struct hist_entry *e = g_hist.i < g_hist.n ? &g_hist.e[g_hist.i] : NULL;
  g_hist.kind = NAV_PUSH;
  g_hist.pushed = g_hist.restore = 0;
  if (kind == NAV_GO && g_hist.to >= 0 && g_hist.to < g_hist.n) {
    g_hist.i = g_hist.to;
    e = &g_hist.e[g_hist.i];
    const unsigned was = e->doc;
    for (int k = 0; k < g_hist.n; ++k) if (g_hist.e[k].doc == was) g_hist.e[k].doc = doc;
    g_hist.restore = !e->manual && (e->x > 0 || e->y > 0);
    g_hist.restore_until = 0;
  } else if (e && (kind == NAV_REPLACE || (e->url && !strcmp(e->url, url)) ||
                   (g_hist.n == 1 && e->url && !strcmp(e->url, "about:blank")))) {
    hist_set(&e->state, NULL);
    e->doc = doc;
    e->x = e->y = 0;
    e->manual = 0;
  } else e = hist_push(doc);
  if (e) hist_set(&e->url, url);
}

/* Where the change left the history, for the browser window's own list. */
static void hist_json(struct buf *b)
{
  buf_printf(b, ",\"historyIndex\":%d,\"historyCount\":%d,\"historyPushed\":%s", g_hist.i, g_hist.n,
             g_hist.pushed ? "true" : "false");
}

static const char *page_base(void)
{
  return g_page.base_url ? g_page.base_url : g_page.url;
}

static void page_emit(const char *method, const char *params)
{
  if (g_page.emit) g_page.emit(method, params ? params : "{}");
}

static int cache_find(const char *abs)
{
  for (int i = 0; i < g_page.ncache; ++i)
    if (!strcmp(g_page.cache[i].url, abs)) return i;
  return -1;
}

/* Takes ownership of url and body. */
static void cache_add(char *url, unsigned char *body, size_t len)
{
  void *grown = realloc(g_page.cache, sizeof *g_page.cache * (size_t)(g_page.ncache + 1));
  if (!grown) {
    free(url);
    free(body);
    return;
  }
  g_page.cache = grown;
  g_page.cache[g_page.ncache].url = url;
  g_page.cache[g_page.ncache].data = body;
  g_page.cache[g_page.ncache].len = len;
  g_page.ncache++;
}

/* Fetch styles before parsing, and scripts after publishing the first frame.
 * Requests within each group run in parallel and populate the page cache. */
#define LB_PF_MAX  1024
#define PF_THREADS 12
struct pf_job {
  char *url;
  struct response r;
  int stylesheet;
};
struct pf_pool {
  struct pf_job *jobs;
  int n, next;
};

static void *pf_worker(void *arg)
{
  struct pf_pool *pool = arg;
  for (;;) {
    int i = __atomic_fetch_add(&pool->next, 1, __ATOMIC_RELAXED);
    if (i >= pool->n) return NULL;
    lb_fetch(pool->jobs[i].url, "GET", NULL, NULL, 0, &pool->jobs[i].r);
  }
}

/* Tokenize attributes rather than searching their text: quoted values can
 * contain spaces, '>' and even markup which must never become requests. */
static const char *tag_end(const char *p)
{
  char q = 0;
  for (; *p; ++p) {
    if (q) {
      if (*p == q) q = 0;
    }
    else if (*p == '"' || *p == '\'') q = *p;
    else if (*p == '>') break;
  }
  return p;
}

static int tag_attr(const char *tag, const char *end, const char *name, char *out, size_t outsz)
{
  const char *p = tag;
  while (p < end && !isspace((unsigned char)*p)) p++; /* tag name */
  while (p < end) {
    while (p < end && (isspace((unsigned char)*p) || *p == '/')) p++;
    const char *key = p;
    while (p < end && !isspace((unsigned char)*p) && *p != '=' && *p != '/') p++;
    size_t len = (size_t)(p - key);
    while (p < end && isspace((unsigned char)*p)) p++;
    const char *value = p;
    size_t n = 0;
    if (p < end && *p == '=') {
      p++;
      while (p < end && isspace((unsigned char)*p)) p++;
      char q = p < end && (*p == '"' || *p == '\'') ? *p++ : 0;
      value = p;
      while (p < end && (q ? *p != q : !isspace((unsigned char)*p))) p++;
      n = (size_t)(p - value);
      if (q && p < end) p++;
    }
    if (len == strlen(name) && !strncasecmp(key, name, len)) {
      if (out && outsz) {
        if (n >= outsz) n = outsz - 1;
        memcpy(out, value, n);
        out[n] = 0;
      }
      return 1;
    }
    if (p == key) p++;
  }
  return 0;
}

static const char *raw_tag_end(const char *p, const char *name)
{
  char closing[32];
  snprintf(closing, sizeof closing, "</%s", name);
  size_t n = strlen(closing);
  const char *e = strcasestr(p, closing);
  while (e && e[n] != '>' && !isspace((unsigned char)e[n])) e = strcasestr(e + 2, closing);
  return e ? e : p + strlen(p);
}

/* URL tokens in external CSS are relative to that stylesheet (including its
 * final redirect URL), not to the HTML document. Keep strings and comments
 * intact, and leave data URLs and local SVG fragment references alone. */
static unsigned char *css_rebase(const unsigned char *css, size_t len, const char *base, size_t *outlen)
{
  struct buf out = { 0 };
  const char *p = (const char *)css, *end = p + len;
  while (p < end) {
    if (end - p >= 2 && p[0] == '/' && p[1] == '*') {
      const char *close = memmem(p + 2, (size_t)(end - p - 2), "*/", 2);
      const char *next = close ? close + 2 : end;
      buf_put(&out, p, (size_t)(next - p));
      p = next;
      continue;
    }
    if (*p == '\"' || *p == '\'') {
      char q = *p;
      const char *next = p + 1;
      while (next < end) {
        if (*next == '\\' && next + 1 < end) next += 2;
        else if (*next++ == q) break;
      }
      buf_put(&out, p, (size_t)(next - p));
      p = next;
      continue;
    }
    if (end - p >= 4 && !strncasecmp(p, "url(", 4) &&
        (p == (const char *)css || (!isalnum((unsigned char)p[-1]) && p[-1] != '_' && p[-1] != '-'))) {
      const char *v = p + 4;
      while (v < end && isspace((unsigned char)*v)) v++;
      char q = v < end && (*v == '\"' || *v == '\'') ? *v++ : 0;
      const char *ve = v;
      int escaped = 0;
      while (ve < end && (q ? *ve != q : *ve != ')')) {
        if (*ve == '\\' && ve + 1 < end) {
          escaped = 1;
          ve += 2;
        }
        else ve++;
      }
      const char *close = ve;
      if (q && close < end) close++;
      while (close < end && isspace((unsigned char)*close)) close++;
      const char *value_end = ve;
      if (!q) while (value_end > v && isspace((unsigned char)value_end[-1])) value_end--;
      if (close < end && *close == ')' && value_end > v && *v != '#' &&
          !escaped && strncasecmp(v, "data:", 5)) {
        char *rel = lb_strndup(v, (size_t)(value_end - v));
        char *abs = rel ? url_resolve(base, rel) : NULL;
        free(rel);
        if (abs) {
          buf_puts(&out, "url(\"");
          for (const char *c = abs; *c; ++c) {
            if (*c == '\\' || *c == '\"') buf_puts(&out, "\\");
            buf_put(&out, c, 1);
          }
          buf_puts(&out, "\")");
          free(abs);
          p = close + 1;
          continue;
        }
      }
    }
    buf_put(&out, p++, 1);
  }
  *outlen = out.len;
  return (unsigned char *)buf_take(&out);
}

static char *document_base_url(const char *html, const char *url)
{
  for (const char *p = html; (p = strchr(p, '<')) != NULL; ) {
    if (!strncmp(p, "<!--", 4)) {
      const char *e = strstr(p, "-->");
      if (!e) break;
      p = e + 3;
      continue;
    }
    const char *end = tag_end(p + 1);
    if (!*end) break;
    char href[2048];
    if (!strncasecmp(p, "<base", 5) && (p[5] == '>' || isspace((unsigned char)p[5])) &&
        tag_attr(p + 1, end, "href", href, sizeof href)) {
      decode_html_entities(href);
      char *base = url_resolve(url, href);
      if (base && strncasecmp(base, "data:", 5) && strncasecmp(base, "javascript:", 11)) return base;
      free(base);
      break; /* only the first href counts */
    }
    const char *raw[] = { "script", "style", "textarea", "title", "iframe", "noscript", NULL };
    const char *next = end + 1;
    for (int i = 0; raw[i]; ++i) {
      size_t n = strlen(raw[i]);
      if (!strncasecmp(p + 1, raw[i], n) && (p[n + 1] == '>' || isspace((unsigned char)p[n + 1]))) {
        const char *close = raw_tag_end(next, raw[i]);
        next = *close ? tag_end(close) : close;
        if (*next) next++;
        break;
      }
    }
    p = next;
  }
  return NULL; /* without a base element, history URL changes remain effective */
}

/* A specifier that needs no import map; NULL for the others. */
static char *module_relative(const char *base, const char *name)
{
  if (strstr(name, "://") || name[0] == '/' || !strncmp(name, "./", 2) || !strncmp(name, "../", 3))
    return url_resolve(base, name);
  return NULL;
}

/* The literal specifiers of `from "x"` and `import "x"` in source; resolve(base, name) gives a malloc'd URL. */
static void module_specs(const char *src, size_t n, const char *base, char *(*resolve)(const char *, const char *), char ***out, int *count)
{
  for (size_t i = 0; i + 6 < n; ++i) {
    /* Import-like text inside comments or strings is not a dependency. */
    if (src[i] == '/' && src[i + 1] == '/') {
      while (i < n && src[i] != '\n') i++;
      continue;
    }
    if (src[i] == '/' && src[i + 1] == '*') {
      i += 2;
      while (i + 1 < n && !(src[i] == '*' && src[i + 1] == '/')) i++;
      i++;
      continue;
    }
    if (src[i] == '\'' || src[i] == '"' || src[i] == '`') {
      char quote = src[i++];
      while (i < n && src[i] != quote) {
        if (src[i] == '\\' && i + 1 < n) i++;
        i++;
      }
      continue;
    }
    size_t k;
    if (!strncmp(src + i, "from", 4) && (i == 0 || !isalnum((unsigned char)src[i - 1]))) k = i + 4;
    else if (!strncmp(src + i, "import", 6) && (i == 0 || !isalnum((unsigned char)src[i - 1]))) k = i + 6;
    else continue;
    while (k < n && isspace((unsigned char)src[k])) k++;
    if (k >= n || (src[k] != '"' && src[k] != '\'')) continue;
    char q = src[k++];
    size_t e = k;
    while (e < n && src[e] != q && src[e] != '\n' && e - k < 1000) e++;
    if (e >= n || src[e] != q || e == k) continue;
    char *spec = lb_strndup(src + k, e - k);
    char *abs = spec ? resolve(base, spec) : NULL;
    free(spec);
    if (!abs) continue;
    if (strstr(abs, "://")) {
      char **g = realloc(*out, sizeof **out * (size_t)(*count + 1));
      if (g) {
        *out = g;
        (*out)[(*count)++] = abs;
        abs = NULL;
      }
    }
    free(abs);
    i = e;
  }
}

enum { PF_STYLES, PF_SCRIPTS, PF_MODULES };

static void prefetch_add(struct pf_pool *pool, char *abs, int stylesheet)
{
  char *hash = abs ? strchr(abs, '#') : NULL;
  if (hash) *hash = 0;
  int dup = !abs || pool->n >= LB_PF_MAX;
  for (int i = 0; !dup && i < pool->n; ++i) dup = !strcmp(pool->jobs[i].url, abs);
  if (dup) free(abs);
  else {
    pool->jobs[pool->n].stylesheet = stylesheet;
    pool->jobs[pool->n++].url = abs;
  }
}

/* What a document needs of one kind.  Runs on network threads: no page state here. */
static struct pf_pool prefetch_collect(const char *html, const char *base, int what)
{
  const int local = !strncmp(base, "file:", 5) || !strncmp(base, "about:", 6);    /* its own files are read as they are met */
  struct pf_pool pool = { calloc(LB_PF_MAX, sizeof(struct pf_job)), 0, 0 };
  if (!pool.jobs) return pool;
  for (const char *p = html; (p = strchr(p, '<')) != NULL && pool.n < LB_PF_MAX; ) {
    if (!strncmp(p, "<!--", 4)) {
      const char *e = strstr(p, "-->");
      if (!e) break;
      p = e + 3;
      continue;
    }
    int kind = !strncasecmp(p, "<link", 5) && (p[5] == '>' || isspace((unsigned char)p[5])) ? 1 :
               !strncasecmp(p, "<script", 7) && (p[7] == '>' || isspace((unsigned char)p[7])) ? 2 : 0;
    const char *end = tag_end(p + 1);
    if (!*end) break;
    const char *next = end + 1;
    const char *raw[] = { "script", "style", "textarea", "title", "iframe", "noscript", NULL };
    for (int i = 0; raw[i]; ++i) {
      size_t n = strlen(raw[i]);
      if (!strncasecmp(p + 1, raw[i], n) && (p[n + 1] == '>' || isspace((unsigned char)p[n + 1]))) {
        const char *close = raw_tag_end(next, raw[i]);
        next = *close ? tag_end(close) : close;
        if (*next) next++;
        break;
      }
    }
    if (!kind || (kind == 2 && what == PF_STYLES)) {
      p = next;
      continue;
    }
    char rel[128];
    const size_t val_cap = (size_t)(end - p) + 1;       /* shops ask for sheets by kilobytes of names */
    char *val = calloc(val_cap, 1);
    if (!val) break;
    const char *attr = kind == 1 ? "href" : "src";
    int ok = tag_attr(p + 1, end, attr, val, val_cap) && val[0];
    int stylesheet = 0;
    if (ok && kind == 1) {
      ok = tag_attr(p + 1, end, "rel", rel, sizeof rel);
      if (ok) {
        stylesheet = strcasestr(rel, "stylesheet") != NULL;
        ok = what == PF_STYLES ? stylesheet : what == PF_MODULES && !stylesheet && strcasestr(rel, "modulepreload") != NULL;
      }
    }
    if (kind == 2) {
      const int module = tag_attr(p + 1, end, "type", rel, sizeof rel) && !strcasecmp(rel, "module");
      if (module && what == PF_MODULES && !tag_attr(p + 1, end, "src", NULL, 0)) {
        char **urls = NULL;
        int n = 0;
        module_specs(end + 1, (size_t)(raw_tag_end(end + 1, "script") - end - 1), base, module_relative, &urls, &n);
        for (int i = 0; i < n; ++i) prefetch_add(&pool, urls[i], 0);
        free(urls);
      }
      if (module != (what == PF_MODULES)) ok = 0;
    }
    /* async scripts must not hold the first frame behind a slow server. */
    if (ok && kind == 2 && tag_attr(p + 1, end, "async", NULL, 0)) ok = 0;
    if (ok && !strncasecmp(val, "data:", 5)) ok = 0;
    if (ok) {
      decode_html_entities(val);
      char *abs = url_resolve(base, val);
      if (local && abs && strncasecmp(abs, "http", 4)) free(abs);
      else prefetch_add(&pool, abs, stylesheet);
    }
    free(val);
    if (!*end) break;
    p = next;
  }
  return pool;
}

static void prefetch_run(struct pf_pool *pool)
{
  if (pool->n > 1) {
    pthread_t th[PF_THREADS];
    int nt = pool->n < PF_THREADS ? pool->n : PF_THREADS, started = 0;
    for (int i = 0; i < nt; ++i)
      if (pthread_create(&th[started], NULL, pf_worker, pool) == 0) started++;
    if (!started) pf_worker(pool);
    for (int i = 0; i < started; ++i) pthread_join(th[i], NULL);
  } else pf_worker(pool);
}

static void prefetch_apply(struct pf_pool *pool)
{
  for (int i = 0; i < pool->n; ++i) {
    struct pf_job *j = &pool->jobs[i];
    LB_LOG("prefetch %s -> %d %s\n", j->url, j->r.status, j->r.error ? j->r.error : "");
    if (j->r.body && j->r.status >= 200 && j->r.status < 300) {
      if (j->stylesheet) {
        size_t n = 0;
        unsigned char *css = css_rebase(j->r.body, j->r.length, j->r.url ? j->r.url : j->url, &n);
        if (css) {
          free(j->r.body);
          j->r.body = css;
          j->r.length = n;
        }
      }
      cache_add(j->url, j->r.body, j->r.length);
      j->r.body = NULL;
      j->url = NULL;
    } else {
      /* Parsing must not retry every failed preload synchronously. */
      cache_add(j->url, NULL, 0);
      j->url = NULL;
    }
  }
}

static void prefetch_free(struct pf_pool *pool)
{
  for (int i = 0; i < pool->n; ++i) {
    free(pool->jobs[i].url);
    response_free(&pool->jobs[i].r);
  }
  free(pool->jobs);
}

/* luna-ui's resource reader: every relative reference in the document is a
 * URL relative to the page.  Local font files are the engine's own and are
 * left to its plain file loader. */
static int resource_fetch_async(const char *abs, const char *path);

/* A picture reached the cache: <img> elements that wait for its size are
 * styled again, which sizes them and flows the page around them. */
static void images_arrived(const char *abs)
{
  for (int i = 0; i < elem_count; ++i) {
    if (!elements[i].has_bg_image || strcmp(elements[i].type, "img")) continue;
    char *u = url_resolve(page_base(), luna_expand_path(elements[i].bg_image_path));
    int same = u && !strcmp(u, abs);
    free(u);
    if (same) {
      LB_LOG("image arrived for element %d (%s)\n", i, elements[i].type);
      luna_image_arrived(i);
      LB_LOG("  css_w=%g css_h=%g has_w=%d has_h=%d pct_w=%d ar=%g tex=%u hasbg=%d\n", elements[i].css_width, elements[i].css_height, elements[i].has_css_width, elements[i].has_css_height, elements[i].pct_w, elements[i].aspect_ratio, (unsigned)elements[i].bg_image_tex, elements[i].has_bg_image);
    }
  }
}

static unsigned char *lb_read_resource(const char *path, size_t *out_size)
{
  *out_size = 0;
  if (!path || !path[0] || !g_page.url) return NULL;
  if (path[0] == '/' && path[1] != '/' && (is_font_path(path) ||
      !strncmp(g_page.url, "file:", 5) || !strncmp(g_page.url, "about:", 6)))
    return NULL;
  char *abs = url_resolve(page_base(), path);
  if (!abs) return NULL;
  int hit = cache_find(abs);
  if (hit >= 0) {
    free(abs);
    if (!g_page.cache[hit].len) return NULL;           /* fetched and failed */
    unsigned char *copy = malloc(g_page.cache[hit].len + 1);
    if (!copy) return NULL;
    memcpy(copy, g_page.cache[hit].data, g_page.cache[hit].len);
    copy[g_page.cache[hit].len] = 0;
    *out_size = g_page.cache[hit].len;
    return copy;
  }
  /* A picture is read in the background and painted when it arrives; style,
   * script and font text are needed at once. */
  if (resource_fetch_async(abs, path)) {
    free(abs);
    return NULL;
  }
  struct response r;
  int ok = lb_fetch(abs, "GET", NULL, NULL, 0, &r) == 0 && r.status >= 200 && r.status < 300;
  LB_LOG("resource %s -> %d %s\n", abs, r.status, r.error ? r.error : "");
  unsigned char *data = NULL;
  if (ok && r.body) {
    char *mime = header_get(r.headers, "content-type");
    const char *suffix = strpbrk(abs, "?#");
    size_t pathlen = suffix ? (size_t)(suffix - abs) : strlen(abs);
    if ((mime && !strncasecmp(mime, "text/css", 8)) ||
        (pathlen >= 4 && !strncasecmp(abs + pathlen - 4, ".css", 4))) {
      size_t n = 0;
      unsigned char *css = css_rebase(r.body, r.length, r.url ? r.url : abs, &n);
      if (css) {
        free(r.body);
        r.body = css;
        r.length = n;
      }
    }
    free(mime);
    data = malloc(r.length + 1);
    if (data) {
      memcpy(data, r.body, r.length);
      data[r.length] = 0;
      *out_size = r.length;
    }
    cache_add(abs, r.body, r.length);
    abs = NULL;
    r.body = NULL;
  } else {
    cache_add(abs, NULL, 0);
    abs = NULL;
  }
  free(abs);
  response_free(&r);
  return data;
}

static double lb_platform_time(void) {
  return lb_now_ms() / 1000.0;
}

#ifndef LB_WINDOW
void luna_app_request_redraw(void) {
  g_page.dirty = 1;
}
#endif

/* ======================================================================== *
 * Selectors over the luna-ui document
 * ======================================================================== */

/* Parsed selectors by text: a page asks for the same few hundred over and
 * over.  An entry is in use while a query runs (matching :defined calls into
 * the page, which may query again), and is then left alone. */
struct sel_entry {
  char *text;
  LunaSel *sel;
  int busy;
};
static struct sel_entry g_sel_cache[512];

/* NULL: not a valid selector.  Hand the entry back with sel_release(). */
static struct sel_entry *sel_acquire(const char *text)
{
  uint32_t h = 2166136261u;
  for (const char *p = text; *p; ++p) h = (h ^ (unsigned char)*p) * 16777619u;
  struct sel_entry *e = &g_sel_cache[(h ^ h >> 15) % (sizeof g_sel_cache / sizeof *g_sel_cache)];
  if (e->text && !strcmp(e->text, text)) {
    e->busy++;
    return e;
  }
  LunaSel *sel = luna_sel_parse(text);
  if (!sel) return NULL;
  if (e->busy) {                       /* the slot is taken: a one-off */
    e = calloc(1, sizeof *e);
    if (!e) {
      luna_sel_free(sel);
      return NULL;
    }
  } else {
    free(e->text);
    luna_sel_free(e->sel);
    e->text = lb_strdup(text);
  }
  e->sel = sel;
  e->busy = 1;
  return e;
}

static void sel_release(struct sel_entry *e)
{
  e->busy--;
  if (e >= g_sel_cache && e < g_sel_cache + sizeof g_sel_cache / sizeof *g_sel_cache) return;
  luna_sel_free(e->sel);
  free(e);
}

static int el_node(int i)
{
  return i >= 0 && i < elem_count && !elements[i].luna_internal &&
         !elements[i].generated_pseudo && elements[i].dom_uid && !elements[i].text_cont;
}
/* The children scripts see: a shadow host's are its light tree. */
#define FOR_LIGHT_KIDS(c, parent) \
  for (int c = luna_light_first(parent); c != -1; c = luna_light_next(parent, c))
static int is_comment(int i)
{
  return elements[i].anon_text && elements[i].type[1] == 'c';
}

static int el_parent(int i)
{
  if (i < 0 || i >= elem_count || elements[i].dom_detached) return -1;
  return luna_light_parent(i);
}

static int selector_defined(const char *tag)
{
  if (!strchr(tag, '-')) return 1;
  JSContext *ctx = g_page.ctx;
  if (!ctx) return 0;
  JSValue global = JS_GetGlobalObject(ctx);
  JSValue check = JS_GetPropertyStr(ctx, global, "__lb_is_defined");
  JSValue arg = JS_NewString(ctx, tag);
  JSValue result = JS_Call(ctx, check, JS_UNDEFINED, 1, &arg);
  int defined = JS_IsBool(result) && JS_ToBool(ctx, result);
  if (JS_IsException(result)) JS_FreeValue(ctx, JS_GetException(ctx));
  JS_FreeValue(ctx, result);
  JS_FreeValue(ctx, arg);
  JS_FreeValue(ctx, check);
  JS_FreeValue(ctx, global);
  return defined;
}

/* The pseudo-classes luna-ui cannot answer by itself. */
static int selector_host_pseudo(int i, const char *name)
{
  const int html = i == LUNA_HTML_IDX;                   /* it has no place in elements[] */
  if (!strcmp(name, "defined")) return html || selector_defined(elements[i].type);
  const char *hash = g_page.url ? strchr(g_page.url, '#') : NULL;      /* :target */
  if (!hash || !hash[1] || (!html && !luna_dom_is_connected(i))) return 0;
  char *target = percent_decode(hash + 1, strlen(hash + 1));
  int matches = target && !strcmp(html ? g_html_el.id : elements[i].id, target);
  free(target);
  return matches;
}

/* Is i inside root (root -1: connected to the document)? */
static int el_within(int i, int root)
{
  if (root < 0) return luna_dom_is_connected(i) && luna_shadow_scope_root(i) < 0;
  for (int p = el_parent(i); p >= 0; p = el_parent(p)) if (p == root) return 1;
  return 0;
}

/* ======================================================================== *
 * Script engine: the native half of the DOM (`__lb`)
 * ======================================================================== */

static int layout_now(void)
{
  luna_dom_flush_restyle();          /* a restyle decides whether boxes moved */
  if (!g_layout_dirty) return 0;
  double t0 = g_verbose ? lb_now_ms() : 0;
  int before = elem_count;
  luna_update(lb_now_ms() / 1000.0, 0.0);
  if (g_verbose && lb_now_ms() - t0 > 30 && g_page.ctx) {
    /* LUNA_BROWSER_VERBOSE: who forced a slow layout */
    static int shown;
    if (shown++ < 40) {
      JSValue st = JS_Eval(g_page.ctx, "new Error().stack", 17, "<layout>", JS_EVAL_TYPE_GLOBAL);
      const char *s = JS_ToCString(g_page.ctx, st);
      LB_LOG("forced layout %.0fms (%d elements): %.400s\n", lb_now_ms() - t0, before, s ? s : "");
      if (s) JS_FreeCString(g_page.ctx, s);
      JS_FreeValue(g_page.ctx, st);
    }
  }
  return 0;
}

static int uid_idx(JSContext *ctx, JSValueConst v)
{
  uint32_t uid = 0;
  if (JS_ToUint32(ctx, &uid, v) != 0 || !uid) return -1;
  return luna_dom_find(uid);
}

/* uid -1 names the <html> element, which luna-ui keeps outside the tree. */
static int is_html_uid(JSContext *ctx, JSValueConst v)
{
  int32_t uid = 0;
  return JS_ToInt32(ctx, &uid, v) == 0 && uid == -1;
}

static JSValue js_uid(JSContext *ctx, int idx)
{
  return JS_NewUint32(ctx, idx >= 0 ? luna_dom_uid(idx) : 0);
}

static JSValue lb_body(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  (void)argc;
  (void)argv;
  for (int i = 0; i < elem_count; ++i)
    if (elements[i].parent_idx == -1 && !elements[i].dom_detached &&
        !strcmp(elements[i].type, "body") && elements[i].dom_uid)
      return js_uid(ctx, i);
  return JS_NewUint32(ctx, 0);
}

static JSValue lb_by_id(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  (void)argc;
  const char *id = JS_ToCString(ctx, argv[0]);
  if (!id) return JS_EXCEPTION;
  int i = luna_get_element_by_id(id);
  if (i < 0 || !el_node(i) || !el_within(i, -1) || strcmp(elements[i].id, id)) {
    /* The id map keeps the first element per id; a detached or replaced
     * first one hides a connected duplicate. */
    i = -1;
    for (int j = 0; j < elem_count; ++j)
      if (el_node(j) && !strcmp(elements[j].id, id) && el_within(j, -1)) {
        i = j;
        break;
      }
  }
  JS_FreeCString(ctx, id);
  return js_uid(ctx, i);
}

static JSValue lb_query(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  (void)argc;
  uint32_t root_uid = 0;
  JS_ToUint32(ctx, &root_uid, argv[0]);
  int root = root_uid ? luna_dom_find(root_uid) : -1;
  if (root_uid && root < 0) return JS_NULL;
  const char *text = JS_ToCString(ctx, argv[1]);
  if (!text) return JS_EXCEPTION;
  struct sel_entry *sel = sel_acquire(text);
  if (!sel) {
    JSValue err = JS_ThrowSyntaxError(ctx, "'%s' is not a valid selector", text);
    JS_FreeCString(ctx, text);
    return err;
  }
  JS_FreeCString(ctx, text);
  int all = JS_ToBool(ctx, argv[2]);
  JSValue out = all ? JS_NewArray(ctx) : JS_NewUint32(ctx, 0);
  uint32_t n = 0;
  /* Which elements are inside root (or connected), in one forward pass:
   * parents come before their children, so each answer is its parent's. */
  static unsigned char *in;
  static int *up;                      /* the parent as scripts see it, -2 for what is out of the document */
  static int in_cap;
  static unsigned up_ver, up_n;        /* up holds until the tree changes, in for one root of it */
  static int in_root = -2;
  if (elem_count > in_cap) {
    int *g = realloc(up, (size_t)elem_count * 2 * (sizeof(int) + 1));
    if (g) {
      up = g;
      in_cap = elem_count * 2;
      in = (unsigned char *)(up + in_cap);
      up_n = 0;
    }
  }
  int fast = in && in_cap >= elem_count;
  int from = root >= 0 ? root + 1 : 0;
  par_sync();
  int plain = root >= 0 && !elements[root].shadow_host && !elements[root].shadow_of;
  if (plain && luna_shadow_live())
    for (int i = par_next(root, root); i < g_par_n && plain; i = par_next(root, i))
      plain = !elements[i].shadow_host && !elements[i].shadow_in && !elements[i].shadow_of;
  if (plain) {                         /* one run of the array */
    for (int i = par_next(root, root); i < g_par_n; i = par_next(root, i)) {
      if (!luna_sel_match(sel->sel, i, root)) continue;
      if (!all) {
        out = js_uid(ctx, i);
        break;
      }
      JS_SetPropertyUint32(ctx, out, n++, js_uid(ctx, i));
    }
    sel_release(sel);
    return out;
  }
  if (fast && (up_ver != g_dom_struct_ver || up_n != (unsigned)elem_count)) {
    for (int i = 0; i < elem_count; ++i)
      up[i] = elements[i].dom_detached || elements[i].shadow_of ? -2 : luna_light_parent(i);
    up_ver = g_dom_struct_ver;
    up_n = (unsigned)elem_count;
    in_root = -2;
  }
  if (fast && in_root != (root < 0 ? -1 : root)) {
    in_root = root < 0 ? -1 : root;
    if (root >= 0) in[root] = 0;
    for (int i = from; i < elem_count; ++i) {
      const int p = up[i];
      if (p == -2) in[i] = 0;
      else if (p == -1) in[i] = root < 0;
      else if (p == root) in[i] = 1;
      else if (p >= from && p < i) in[i] = in[p];
      else in[i] = (unsigned char)el_within(i, root);
    }
  }
  for (int i = fast ? from : 0; i < elem_count; ++i) {
    if (!(fast ? in[i] : el_within(i, root)) || !luna_sel_match(sel->sel, i, root)) continue;
    if (!all) {
      out = js_uid(ctx, i);
      break;
    }
    JS_SetPropertyUint32(ctx, out, n++, js_uid(ctx, i));
  }
  sel_release(sel);
  return out;
}

static JSValue lb_matches(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  (void)argc;
  int i = uid_idx(ctx, argv[0]);
  const char *text = JS_ToCString(ctx, argv[1]);
  if (!text) return JS_EXCEPTION;
  struct sel_entry *sel = sel_acquire(text);
  if (!sel) {
    JSValue err = JS_ThrowSyntaxError(ctx, "'%s' is not a valid selector", text);
    JS_FreeCString(ctx, text);
    return err;
  }
  JS_FreeCString(ctx, text);
  if (is_html_uid(ctx, argv[0])) i = LUNA_HTML_IDX;
  int m = i != -1 && luna_sel_match(sel->sel, i, i);
  sel_release(sel);
  return JS_NewBool(ctx, m);
}

static JSValue lb_create_comment(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  (void)argc;
  const char *t = JS_ToCString(ctx, argv[0]);
  if (!t) return JS_EXCEPTION;
  int i = luna_dom_create_comment(t);
  JS_FreeCString(ctx, t);
  return js_uid(ctx, i);
}
/* The element at a point of the viewport. */
/* charset(): the page's encoding label; charset(text): its bytes in it. */
static JSValue lb_quirks(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val, (void)argc, (void)argv;
  return JS_NewBool(ctx, luna_document_quirks());
}

static JSValue lb_charset(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  char label[32];
  pthread_mutex_lock(&g_doc_charset_lock);
  memcpy(label, g_doc_charset, sizeof label);
  pthread_mutex_unlock(&g_doc_charset_lock);
  if (argc < 1 || !JS_IsString(argv[0])) return JS_NewString(ctx, label[0] ? label : "UTF-8");
  size_t n = 0, len = 0;
  const char *s = JS_ToCStringLen(ctx, &n, argv[0]), *to = charset_name(label);
  if (!s) return JS_EXCEPTION;
  char *out = to && *to ? charset_convert(to, "UTF-8", s, n, "?", &len) : NULL;
  JSValue v = JS_NewArrayBufferCopy(ctx, (const uint8_t *)(out ? out : s), out ? len : n);
  free(out);
  JS_FreeCString(ctx, s);
  return v;
}
/* decodeText(buffer, offset, length, label): undefined for unknown labels. */
/* The length of the UTF-8 character at s[0..n): 0 when it is not one (*bad: the
 * bytes one U+FFFD stands for), -1 when it goes on past the end. */
static int utf8_char(const uint8_t *s, size_t n, size_t *bad)
{
  const uint8_t c = s[0];
  *bad = 1;
  if (c < 0x80) return 1;
  const int len = c >= 0xC2 && c <= 0xDF ? 2 : (c & 0xF0) == 0xE0 ? 3 : c >= 0xF0 && c <= 0xF4 ? 4 : 0;
  if (!len) return 0;
  uint8_t lo = c == 0xE0 ? 0xA0 : c == 0xF0 ? 0x90 : 0x80, hi = c == 0xED ? 0x9F : c == 0xF4 ? 0x8F : 0xBF;
  for (int k = 1; k < len; ++k, lo = 0x80, hi = 0xBF) {
    if ((size_t)k >= n) return -1;
    if (s[k] < lo || s[k] > hi) return 0;
    *bad = (size_t)k + 1;
  }
  return len;
}

/* __lb.utf8(buffer, offset, length, more, fatal): [text, bytes left for later].
 * null when fatal and the bytes are not UTF-8. */
static JSValue lb_utf8(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  (void)argc;
  size_t size = 0;
  uint32_t off = 0, len = 0;
  const uint8_t *p = JS_GetArrayBuffer(ctx, &size, argv[0]);
  if (!p) return JS_EXCEPTION;
  if (JS_ToUint32(ctx, &off, argv[1]) || JS_ToUint32(ctx, &len, argv[2]) || (size_t)off + len > size) return JS_ThrowRangeError(ctx, "bytes outside the buffer");
  const int more = JS_ToBool(ctx, argv[3]), fatal = JS_ToBool(ctx, argv[4]);
  struct buf out = { 0 };
  size_t left = 0, from = off, i = off;
  const size_t end = (size_t)off + len;
  while (i < end) {
    size_t bad = 1;
    const int n = utf8_char(p + i, end - i, &bad);
    if (n > 0) { i += (size_t)n; continue; }
    if (n < 0 && more) { left = end - i; break; }
    if (fatal) { free(out.p); return JS_NULL; }
    buf_put(&out, p + from, i - from);
    buf_put(&out, "\xEF\xBF\xBD", 3);
    i += bad;
    from = i;
  }
  JSValue v = JS_NewArray(ctx);
  if (out.p) buf_put(&out, p + from, end - left - from);
  JS_SetPropertyUint32(ctx, v, 0, out.p ? JS_NewStringLen(ctx, out.p, out.len) : JS_NewStringLen(ctx, (const char *)p + off, len - left));
  JS_SetPropertyUint32(ctx, v, 1, JS_NewUint32(ctx, (uint32_t)left));
  free(out.p);
  return v;
}

static JSValue lb_decode_text(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  (void)argc;
  size_t size = 0, len = 0;
  uint32_t off = 0, n = 0;
  uint8_t *b = JS_GetArrayBuffer(ctx, &size, argv[0]);
  JS_ToUint32(ctx, &off, argv[1]);
  JS_ToUint32(ctx, &n, argv[2]);
  const char *label = JS_ToCString(ctx, argv[3]);
  const char *from = label ? charset_name(label) : NULL;
  if (label) JS_FreeCString(ctx, label);
  if (!b || off > size || n > size - off || !from || !*from) return JS_UNDEFINED;
  char *out = charset_convert("UTF-8", from, (const char *)b + off, n, "\xef\xbf\xbd", &len);
  JSValue v = out ? JS_NewStringLen(ctx, out, len) : JS_UNDEFINED;
  free(out);
  return v;
}
static JSValue lb_hit(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  (void)argc;
  double x = 0, y = 0;
  JS_ToFloat64(ctx, &x, argv[0]);
  JS_ToFloat64(ctx, &y, argv[1]);
  layout_now();
  int i = luna_element_at_point(x, y);
  while (i >= 0 && (!el_node(i) || elements[i].anon_text)) i = elements[i].parent_idx;
  return js_uid(ctx, i);
}
static JSValue lb_create(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;

  const char *tag = JS_ToCString(ctx, argv[0]);
  if (!tag) return JS_EXCEPTION;
  const char *attrs = argc > 1 && JS_IsString(argv[1]) ? JS_ToCString(ctx, argv[1]) : NULL;
  char lower[64];
  snprintf(lower, sizeof lower, "%s", tag);
  for (char *t = lower; *t; ++t) *t = (char)tolower((unsigned char)*t);
  int i = luna_dom_create(lower, attrs);
  JS_FreeCString(ctx, tag);
  if (attrs) JS_FreeCString(ctx, attrs);
  g_page.dirty = 1;
  return js_uid(ctx, i);
}

static JSValue lb_create_text(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  (void)argc;
  const char *t = JS_ToCString(ctx, argv[0]);
  if (!t) return JS_EXCEPTION;
  int i = luna_dom_create_text(t);
  JS_FreeCString(ctx, t);
  return js_uid(ctx, i);
}

static JSValue lb_insert(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  (void)argc;
  uint32_t pu = 0, bu = 0;
  JS_ToUint32(ctx, &pu, argv[0]);
  JS_ToUint32(ctx, &bu, argv[2]);
  int parent = pu ? luna_dom_find(pu) : -1;
  int child = uid_idx(ctx, argv[1]);
  int before = bu ? luna_dom_find(bu) : -1;
  if ((pu && parent < 0) || child < 0 || (bu && before < 0)) return JS_FALSE;
  g_page.dirty = 1;
  return JS_NewBool(ctx, luna_dom_insert(parent, child, before) >= 0);
}

static JSValue lb_remove(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  (void)argc;
  int i = uid_idx(ctx, argv[0]);
  g_page.dirty = 1;
  return JS_NewBool(ctx, i >= 0 && luna_dom_remove(i) == 0);
}

static JSValue lb_set_checked(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  (void)argc;
  int i = uid_idx(ctx, argv[0]);
  if (i >= 0) luna_dom_set_checked(i, JS_ToBool(ctx, argv[1]) > 0);
  g_page.dirty = 1;
  return JS_UNDEFINED;
}

/* __lb.setState(uid, bit, on): :popover-open 1, :modal 2, :indeterminate 4 */
static JSValue lb_set_state(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  (void)argc;
  int i = uid_idx(ctx, argv[0]);
  uint32_t bit = 0;
  JS_ToUint32(ctx, &bit, argv[1]);
  if (i >= 0) luna_dom_set_state(i, bit, JS_ToBool(ctx, argv[2]) > 0);
  g_page.dirty = 1;
  return JS_UNDEFINED;
}

static JSValue lb_selection(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  (void)argc;
  (void)argv;
  char *t = luna_selection_text();
  JSValue v = JS_NewString(ctx, t ? t : "");
  free(t);
  return v;
}

/* __lb.imageSize(url) -> [width, height], or null when it cannot be read as a picture. */
static JSValue lb_image_size(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  (void)argc;
  const char *u = JS_ToCString(ctx, argv[0]);
  if (!u) return JS_NULL;
  size_t n = 0;
  if (argc > 1 && JS_ToBool(ctx, argv[1])) {         /* only what is already cached */
    char *abs = url_resolve(page_base(), u);
    int hit = abs && strncmp(abs, "data:", 5) ? cache_find(abs) : 0;
    free(abs);
    if (hit < 0) {
      JS_FreeCString(ctx, u);
      return JS_UNDEFINED;
    }
  }
  unsigned char *data = lb_read_resource(u, &n);
  JS_FreeCString(ctx, u);
  if (!data) return JS_NULL;
  int w = 0, h = 0, comp = 0;
  int ok = stbi_info_from_memory(data, (int)n, &w, &h, &comp);
  if (!ok && is_webp(data, n)) {
    unsigned pw = 0, ph = 0;
    unsigned char *rgba = lb_webp_rgba(data, n, &pw, &ph);
    if (rgba) {
      free(rgba);
      w = (int)pw;
      h = (int)ph;
      ok = 1;
    }
  }
  if (!ok && n > 4 && (memmem(data, n < 512 ? n : 512, "<svg", 4) != NULL)) {
    w = 300;
    h = 150;
    ok = 1;
  }
  free(data);
  if (!ok) return JS_NULL;
  JSValue a = JS_NewArray(ctx);
  JS_SetPropertyUint32(ctx, a, 0, JS_NewInt32(ctx, w));
  JS_SetPropertyUint32(ctx, a, 1, JS_NewInt32(ctx, h));
  return a;
}

/* __lb.cachePut(url, bytes): a picture fetched asynchronously, for the renderer. */
static JSValue lb_cache_put(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  (void)argc;
  const char *u = JS_ToCString(ctx, argv[0]);
  if (!u) return JS_EXCEPTION;
  size_t n = 0;
  uint8_t *src = JS_GetArrayBuffer(ctx, &n, argv[1]);
  char *abs = src ? url_resolve(page_base(), u) : NULL;
  JS_FreeCString(ctx, u);
  if (abs && cache_find(abs) < 0) {
    unsigned char *copy = malloc(n + 1);
    if (copy) {
      memcpy(copy, src, n);
      copy[n] = 0;
      char *key = lb_strdup(abs);
      cache_add(abs, copy, n);
      abs = NULL;
      if (key) images_arrived(key);
      free(key);
    }
  }
  free(abs);
  return JS_UNDEFINED;
}

static JSValue lb_parent(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  (void)argc;
  int i = uid_idx(ctx, argv[0]);
  return js_uid(ctx, i >= 0 ? el_parent(i) : -1);
}

static JSValue lb_children(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  (void)argc;
  int i = uid_idx(ctx, argv[0]);
  JSValue out = JS_NewArray(ctx);
  if (i < 0) return out;
  uint32_t n = 0;
  FOR_LIGHT_KIDS(j, i) if (el_node(j)) JS_SetPropertyUint32(ctx, out, n++, js_uid(ctx, j));
  return out;
}

static JSValue lb_tag(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  (void)argc;
  int i = uid_idx(ctx, argv[0]);
  return i >= 0 ? JS_NewString(ctx, elements[i].type) : JS_NULL;
}

/* The name of an element inside <svg> with its capitals, null for others. */
static JSValue lb_svg_tag(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  (void)argc;
  const int i = uid_idx(ctx, argv[0]);
  for (int p = i; p >= 0; p = elements[p].parent_idx) {
    if (!strcmp(elements[p].type, "svg")) return JS_NewString(ctx, luna_svg_name(elements[i].type));
    if (p != i && !strcmp(elements[p].type, "foreignobject")) break;
  }
  return JS_NULL;
}

static JSValue lb_connected(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  (void)argc;
  int i = uid_idx(ctx, argv[0]);
  return JS_NewBool(ctx, i >= 0 && luna_dom_is_connected(i));
}

/* Between two timer callbacks, straight from __lb_tick (no native frame
 * holding an element index is below): a chance to free dead nodes. */
static JSValue lb_gc_point(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  (void)argc;
  (void)argv;
  if (g_in_tick == 1) page_gc(0);
  return JS_UNDEFINED;
}

/* The root of the detached tree uid is in (0: in the document, -1: gone). */
static JSValue lb_gc_root(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  (void)argc;
  int i = uid_idx(ctx, argv[0]);
  if (i < 0) return JS_NewInt32(ctx, -1);
  for (int depth = 0; depth < 100000; ++depth) {
    if (elements[i].dom_detached) return js_uid(ctx, i);
    int p = elements[i].parent_idx;
    if (p < 0 || p >= elem_count) return JS_NewInt32(ctx, 0);
    i = p;
  }
  return JS_NewInt32(ctx, 0);
}

static JSValue lb_get_attr(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  (void)argc;
  int i = uid_idx(ctx, argv[0]);
  const char *name = JS_ToCString(ctx, argv[1]);
  if (!name) return JS_EXCEPTION;
  JSValue r = JS_NULL;
  int root = is_html_uid(ctx, argv[0]);
  if (i >= 0 || root) {
    const char *attrs = root ? luna_dom_root_attrs() : luna_dom_attrs(i);
    size_t cap = strlen(attrs) + 1;
    char *v = malloc(cap);
    if (v && (root ? html_attr_get(attrs, name, v, (int)cap) >= 0 : luna_dom_get_attr(i, name, v, (int)cap))) r = JS_NewString(ctx, v);
    free(v);
  }
  JS_FreeCString(ctx, name);
  return r;
}

static JSValue lb_set_attr(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  (void)argc;
  int i = uid_idx(ctx, argv[0]);
  const char *name = JS_ToCString(ctx, argv[1]);
  const char *value = JS_ToCString(ctx, argv[2]);
  int root = is_html_uid(ctx, argv[0]);
  if ((i >= 0 || root) && name && value) {
    char lower[64];
    snprintf(lower, sizeof lower, "%s", name);
    for (char *t = lower; *t; ++t) *t = (char)tolower((unsigned char)*t);
    if (root) luna_dom_set_root_attr(lower, value);
    else luna_dom_set_attr(i, lower, value);
    g_page.dirty = 1;
  }
  if (name) JS_FreeCString(ctx, name);
  if (value) JS_FreeCString(ctx, value);
  return JS_UNDEFINED;
}

static JSValue lb_remove_attr(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  (void)argc;
  int i = uid_idx(ctx, argv[0]);
  const char *name = JS_ToCString(ctx, argv[1]);
  int root = is_html_uid(ctx, argv[0]);
  if ((i >= 0 || root) && name) {
    if (root) luna_dom_set_root_attr(name, NULL);
    else luna_dom_remove_attr(i, name);
    g_page.dirty = 1;
  }
  if (name) JS_FreeCString(ctx, name);
  return JS_UNDEFINED;
}

static JSValue lb_attr_names(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  (void)argc;
  int i = uid_idx(ctx, argv[0]);
  JSValue out = JS_NewArray(ctx);
  int root = is_html_uid(ctx, argv[0]);
  if (i < 0 && !root) return out;
  const char *s = root ? luna_dom_root_attrs() : luna_dom_attrs(i);
  uint32_t n = 0;
  char name[64];
  const char *vb, *ve;
  while ((s = dom_attr_next(s, name, sizeof name, &vb, &ve)) != NULL) {
    if (!name[0]) {
      if (*s) s++;
      continue;
    }
    JS_SetPropertyUint32(ctx, out, n++, JS_NewString(ctx, luna_svg_name(name)));
  }
  return out;
}

static int el_first_kid(int i)
{
  FOR_LIGHT_KIDS(j, i) if (el_node(j)) return j;
  return -1;
}
/* An element's or text node's own text as the page wrote it, its first and
 * last space included. */
static void own_text(int i, struct buf *b)
{
  const LunaElement *e = &elements[i];
  if (e->dom_raw_text) {
    buf_puts(b, e->dom_raw_text);
    return;
  }
  if (!e->text[0] || !strcmp(e->type, "img")) return;     /* alt text is no content */
  if (e->text_ws & 1) buf_puts(b, " ");
  buf_puts(b, e->text);
  int last = i;
  if (e->anon_text) while (last + 1 < elem_count && elements[last + 1].text_cont) {
      last++;
      if (elements[last].text_ws & 1) buf_puts(b, " ");
      buf_puts(b, elements[last].text);
    }
  if (elements[last].text_ws & 2) buf_puts(b, " ");
}
/* Whitespace between nodes that no node holds. */
static int gap_before(int i)
{
  return elements[i].ws_before == 1 && !(elements[i].anon_text && elements[i].text_ws & 1);
}
static void text_of(int i, struct buf *b)
{
  const int kids = el_first_kid(i) >= 0, own = !elements[i].is_input;
  if (own && (!kids || elements[i].direct_text_before_children)) own_text(i, b);
  if (!kids) return;
  FOR_LIGHT_KIDS(j, i) if (el_node(j)) {
    if (gap_before(j)) buf_puts(b, " ");
    if (!is_comment(j)) text_of(j, b);
  }
  if (own && !elements[i].direct_text_before_children) own_text(i, b);
}

static JSValue lb_text(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  (void)argc;
  int i = uid_idx(ctx, argv[0]);
  if (i < 0) return JS_NewString(ctx, "");
  struct buf b = { 0 };
  text_of(i, &b);
  JSValue r = JS_NewString(ctx, b.p ? b.p : "");
  free(b.p);
  return r;
}

/* textContent = s: the element's children go and its own text becomes s. */
static JSValue lb_set_text(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  (void)argc;
  int i = uid_idx(ctx, argv[0]);
  const char *s = JS_ToCString(ctx, argv[1]);
  if (!s) return JS_EXCEPTION;
  if (i >= 0) {
    if (elements[i].anon_text) {
      luna_dom_set_text(i, s);
      g_page.dirty = 1;
      JS_FreeCString(ctx, s);
      return JS_UNDEFINED;
    }
    const int kids = el_first_kid(i) >= 0;
    if (kids) {
      luna_dom_set_inner_html(i, "");
      i = uid_idx(ctx, argv[0]);
    }
    if (i >= 0) {
      if (elements[i].dom_raw_text) {
        char *raw = lb_strdup(s);
        if (!raw) {
          JS_FreeCString(ctx, s);
          return JS_ThrowOutOfMemory(ctx);
        }
        free(elements[i].dom_raw_text);
        elements[i].dom_raw_text = raw;
      }
      const int own = strlen(s) < LUNA_UI_TEXT_CAP || elements[i].is_input || elements[i].dom_raw_text;
      luna_set_text(i, own ? s : "");
      elements[i].direct_text_before_children = own && s[0] != '\0';
      if (!own) {                     /* longer than an element holds: a node of its own */
        int t = luna_dom_create_text(s);
        i = uid_idx(ctx, argv[0]);
        if (t >= 0 && i >= 0) luna_dom_insert(i, t, -1);
      }
    }
    g_page.dirty = 1;
  }
  JS_FreeCString(ctx, s);
  return JS_UNDEFINED;
}

static void html_escape(struct buf *b, const char *s, int attr)
{
  for (; *s; ++s) {
    if (*s == '&') buf_puts(b, "&amp;");
    else if (*s == '<' && !attr) buf_puts(b, "&lt;");
    else if (*s == '>' && !attr) buf_puts(b, "&gt;");
    else if (*s == '"' && attr) buf_puts(b, "&quot;");
    else buf_put(b, s, 1);
  }
}

static int is_void_tag(const char *t)
{
  static const char *v[] = { "area", "base", "br", "col", "embed", "hr", "img", "input",
                             "link", "meta", "param", "source", "track", "wbr", NULL
                           };
  for (int i = 0; v[i]; ++i) if (!strcasecmp(t, v[i])) return 1;
  return 0;
}

/* The attributes as a browser writes them: name="value", however the page did. */
static void html_attrs(const char *s, struct buf *b)
{
  while (*s) {
    while (isspace((unsigned char)*s) || *s == '/') ++s;
    size_t n = strcspn(s, " \t\r\n\f=/>");
    if (!n) {
      if (!*s) break;
      ++s;
      continue;
    }
    buf_puts(b, " ");
    const size_t at = b->len;
    for (size_t k = 0; k < n; ++k) { char c = (char)tolower((unsigned char)s[k]); buf_put(b, &c, 1); }
    if (b->p && b->len == at + n) memcpy(b->p + at, luna_svg_name(b->p + at), n);
    buf_puts(b, "=\"");
    s += n;
    const char *eq = s + strspn(s, " \t\r\n\f");
    if (*eq == '=') {
      s = eq + 1 + strspn(eq + 1, " \t\r\n\f");
      const char quote = *s == '"' || *s == '\'' ? *s : 0;
      if (quote) ++s;
      n = quote ? strcspn(s, quote == '"' ? "\"" : "'") : strcspn(s, " \t\r\n\f>");
      for (size_t k = 0; k < n; ++k) {
        if (s[k] == '"') buf_puts(b, "&quot;");
        else buf_put(b, s + k, 1);
      }
      s += n;
      if (quote && *s) ++s;
    }
    buf_puts(b, "\"");
  }
}

static void html_of(int i, struct buf *b, int outer)
{
  const LunaElement *e = &elements[i];
  if (outer && gap_before(i)) buf_puts(b, " ");
  if (is_comment(i)) {
    buf_printf(b, "<!--%s-->", e->dom_raw_text ? e->dom_raw_text : "");
    return;
  }
  struct buf own = { 0 };
  if (!e->is_input || !strcasecmp(e->type, "textarea")) own_text(i, &own);
  if (e->anon_text) {
    html_escape(b, own.p ? own.p : "", 0);
    free(own.p);
    return;
  }
  if (outer) {
    buf_printf(b, "<%s", luna_svg_name(e->type));
    html_attrs(luna_dom_attrs(i), b);
    buf_puts(b, ">");
    if (is_void_tag(e->type)) {
      free(own.p);
      return;
    }
  }
  const int first = !elements[i].text[0] || e->direct_text_before_children || el_first_kid(i) < 0;
  const int raw = !strcasecmp(e->type, "script") || !strcasecmp(e->type, "style");
  if (first && own.p) {
    if (raw) buf_puts(b, own.p);
    else html_escape(b, own.p, 0);
  }
  FOR_LIGHT_KIDS(j, i) if (el_node(j)) html_of(j, b, 1);
  if (!first && own.p) html_escape(b, own.p, 0);
  if (outer) buf_printf(b, "</%s>", luna_svg_name(e->type));
  free(own.p);
}

static JSValue lb_html(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  (void)argc;
  int i = uid_idx(ctx, argv[0]);
  if (i < 0) return JS_NewString(ctx, "");
  struct buf b = { 0 };
  html_of(i, &b, JS_ToBool(ctx, argv[1]));
  JSValue r = JS_NewString(ctx, b.p ? b.p : "");
  free(b.p);
  return r;
}

static JSValue lb_set_html(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  (void)argc;
  int i = uid_idx(ctx, argv[0]);
  const char *s = JS_ToCString(ctx, argv[1]);
  if (!s) return JS_EXCEPTION;
  if (i >= 0 && elements[i].dom_raw_text) {
    JS_FreeCString(ctx, s);
    return lb_set_text(ctx, this_val, argc, argv);
  }
  if (i >= 0) {
    luna_dom_set_inner_html(i, s);
    g_page.dirty = 1;
  }
  JS_FreeCString(ctx, s);
  return JS_UNDEFINED;
}

/* __lb.textRects(uid, from, to) -> [x, y, w, h, ...] of those bytes of the
 * node's text, line by line */
static JSValue lb_text_rects(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  (void)argc;
  int from = 0, to = 0;
  if (JS_ToInt32(ctx, &from, argv[1]) || JS_ToInt32(ctx, &to, argv[2])) return JS_EXCEPTION;
  layout_now();
  JSValue out = JS_NewArray(ctx);
  uint32_t k = 0;
  int i = uid_idx(ctx, argv[0]);
  for (int first = 1; i >= 0 && i < elem_count && (first || elements[i].text_cont); ++i, first = 0) {
    static float r[2048][4];
    const int len = (int)strlen(elements[i].text), a = from > 0 ? from : 0, b = to < len ? to : len;
    const int n = a <= b ? luna_text_rects(i, a, b, r, 2048) : 0;
    for (int l = 0; l < n; ++l) for (int c = 0; c < 4; ++c) JS_SetPropertyUint32(ctx, out, k++, JS_NewFloat64(ctx, r[l][c]));
    from -= len;
    to -= len;
    if (to < 0 || (to == 0 && k)) break;
  }
  return out;
}

/* __lb.digest("SHA-256", bytes) -> its hash, undefined for an unknown name */
static JSValue lb_digest(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  (void)argc;
  const char *name = JS_ToCString(ctx, argv[0]);
  if (!name) return JS_EXCEPTION;
  const EVP_MD *md = !strcmp(name, "SHA-1") ? EVP_sha1() : !strcmp(name, "SHA-256") ? EVP_sha256() :
                     !strcmp(name, "SHA-384") ? EVP_sha384() : !strcmp(name, "SHA-512") ? EVP_sha512() : NULL;
  JS_FreeCString(ctx, name);
  size_t n = 0;
  const uint8_t *p = JS_GetArrayBuffer(ctx, &n, argv[1]);
  if (!p && n) return JS_EXCEPTION;
  unsigned char out[64];
  unsigned int len = 0;
  if (!md || !EVP_Digest(p ? (const void *)p : "", n, out, &len, md, NULL)) return JS_UNDEFINED;
  return JS_NewArrayBufferCopy(ctx, out, len);
}

static JSValue lb_rect(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  (void)argc;
  int i = uid_idx(ctx, argv[0]);
  JSValue out = JS_NewArray(ctx);
  layout_now();
  i = uid_idx(ctx, argv[0]);
  float v[4] = { 0, 0, 0, 0 };
  if (i >= 0 && is_visible(i)) {
    /* A transform without a transition holds now, painted or not. */
    for (int a = i; a >= 0; a = elements[a].parent_idx) {
      LunaElement *e = &elements[a];
      if (e->visual_ready && e->anim_speed > 0.0f && (!e->anim_mask || e->anim_mask & LUNA_TRV_TRANSFORM)) continue;
      e->cur_tx = e->transform_tx;
      e->cur_ty = e->transform_ty;
      e->cur_scale = e->transform_scale;
    }
    get_element_draw_bounds(&elements[i], &v[0], &v[1], &v[2], &v[3]);
  }
  for (int k = 0; k < 4; ++k) JS_SetPropertyUint32(ctx, out, (uint32_t)k, JS_NewFloat64(ctx, v[k]));
  return out;
}

static JSValue lb_value(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  int i = uid_idx(ctx, argv[0]);
  if (i < 0) return JS_NewString(ctx, "");
  if (argc > 1 && !JS_IsUndefined(argv[1])) {
    const char *s = JS_ToCString(ctx, argv[1]);
    if (!s) return JS_EXCEPTION;
    luna_set_value(i, s);
    JS_FreeCString(ctx, s);
    g_page.dirty = 1;
  }
  const char *v = luna_get_value(i);
  return JS_NewString(ctx, v ? v : "");
}

static JSValue lb_focus(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  if (argc > 0 && !JS_IsUndefined(argv[0])) {
    int i = uid_idx(ctx, argv[0]);
    luna_focus_element(i >= 0 && luna_dom_is_connected(i) ? i : -1);
    g_page.dirty = 1;
  }
  return js_uid(ctx, luna_focused_element());
}

/* __lb.cssSupports("(property: value)") */
static JSValue lb_css_supports(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  (void)argc;
  size_t n = 0;
  const char *s = JS_ToCStringLen(ctx, &n, argv[0]);
  if (!s) return JS_EXCEPTION;
  const int yes = css_supports(s, n);
  JS_FreeCString(ctx, s);
  return JS_NewBool(ctx, yes);
}

static void border_sides(const LunaElement *e, float out[4])
{
  const int has[4] = { e->has_border_top, e->has_border_right, e->has_border_bottom, e->has_border_left };
  const float w[4] = { e->border_top_w, e->border_right_w, e->border_bottom_w, e->border_left_w };
  for (int k = 0; k < 4; ++k) out[k] = has[k] ? w[k] : e->border_width;
}

/* How far right and down the contents of i reach, on the page; what an
 * element clips stays inside it. */
static void content_reach(int i, int root, float *right, float *bottom, int depth)
{
  const LunaElement *e = &elements[i];
  if (e->text[0] && !e->is_input) {
    float r[256][4];
    const float half = (css_used_line_height(e) - e->font_size * 1.17f) * 0.5f;
    const int n = luna_text_rects(i, 0, (int)strlen(e->text), r, 256);
    for (int k = 0; k < n; ++k) {
      *right = fmaxf(*right, r[k][0] + r[k][2]);
      *bottom = fmaxf(*bottom, r[k][1] + r[k][3] + (i == root || !e->inline_level ? fmaxf(half, 0.0f) : 0.0f));
    }
  }
  if (depth > 60) return;
  LUNA_FOR_KIDS(c, i) {
    const LunaElement *k = &elements[c];
    if (k->display_none || k->dom_detached || k->position_fixed) continue;
    if (k->position_mode == POS_ABSOLUTE && i == root && !(k->static_pos & 3) && find_containing_block(c) != root) continue;
    if (!k->display_contents && (k->w > 0.0f || k->h > 0.0f)) {
      const int flow = i == root && overflow_clips(e->overflow_y) && k->position_mode != POS_ABSOLUTE && !k->inline_level;
      *right = fmaxf(*right, k->x + k->w + (flow ? fmaxf(k->margin_right, 0.0f) : 0.0f));
      *bottom = fmaxf(*bottom, k->y + k->h + (flow ? fmaxf(k->margin_bottom, 0.0f) : 0.0f));
    }
    if (k->overflow_x == OVERFLOW_VISIBLE && k->overflow_y == OVERFLOW_VISIBLE) content_reach(c, root, right, bottom, depth + 1);
  }
}

/* Client width and height, scroll width and height, client left and top, all
 * as laid out now. */
static void extent_of(int i, double v[6])
{
  memset(v, 0, 6 * sizeof *v);
  if (i >= 0 && is_visible(i) && (elements[i].inline_level != 1 || elements[i].flex_child)) {
    LunaElement *e = &elements[i];
    float b[4];
    border_sides(e, b);
    const float w = fmaxf(0.0f, e->w - b[1] - b[3]), h = fmaxf(0.0f, e->h - b[0] - b[2]);
    v[0] = w; v[1] = h; v[2] = w; v[3] = h; v[4] = b[3]; v[5] = b[0];
    if (!wl_replaced(e) && !(e->is_input && !e->input_multiline)) {
      const float x = e->x + b[3], y = e->y + b[0], none = -1e9f;
      float right = none, bottom = none;
      content_reach(i, i, &right, &bottom, 0);
      const float sx = overflow_shifts(e->overflow_x) ? e->scroll_left : 0.0f, sy = overflow_shifts(e->overflow_y) ? e->scroll_top : 0.0f;
      int flow = e->text[0] != 0;
      LUNA_FOR_KIDS(c, i) if (elements[c].position_mode != POS_ABSOLUTE && !elements[c].position_fixed && !elements[c].display_none) flow = 1;
      if (right > none) v[2] = fmaxf(w, right - x + sx + (flow && overflow_clips(e->overflow_x) ? e->pad_r : 0.0f));
      if (bottom > none) v[3] = fmaxf(h, bottom - y + sy + (flow && overflow_clips(e->overflow_y) ? e->pad_b : 0.0f));
    }
  }
}

/* __lb.extent(uid) -> extent_of() in whole pixels */
static JSValue lb_extent(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  (void)argc;
  double v[6] = { 0 };
  layout_now();
  const int i = uid_idx(ctx, argv[0]);
  if (i >= 0) extent_of(i, v);
  JSValue out = JS_NewArray(ctx);
  for (int k = 0; k < 6; ++k) JS_SetPropertyUint32(ctx, out, (uint32_t)k, JS_NewInt32(ctx, (int)lround(v[k])));
  return out;
}

static JSValue lb_scroll(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  int i = uid_idx(ctx, argv[0]);
  JSValue out = JS_NewArray(ctx);
  if (i < 0) return out;
  double to[2] = { NAN, NAN };                 /* top, left */
  for (int k = 0; k < 2; ++k) if (argc > k + 1 && !JS_IsUndefined(argv[k + 1])) JS_ToFloat64(ctx, &to[k], argv[k + 1]);
  if (!isnan(to[0]) || !isnan(to[1])) {
    layout_now();
    i = uid_idx(ctx, argv[0]);
    if (i < 0) return out;
    LunaElement *e = &elements[i];
    double v[6];
    extent_of(i, v);
    const float top = overflow_shifts(e->overflow_y) ? (float)fmax(0, fmin(to[0], v[3] - v[1])) : 0, left = overflow_shifts(e->overflow_x) ? (float)fmax(0, fmin(to[1], v[2] - v[0])) : 0;
    if ((!isnan(to[0]) && top != e->scroll_top) || (!isnan(to[1]) && left != e->scroll_left)) {
      if (!isnan(to[0])) e->scroll_top = e->scroll_dest_top = top;
      if (!isnan(to[1])) e->scroll_left = e->scroll_dest_left = left;
      if (!g_layout_dirty) g_layout_scroll_only = 1;
      g_layout_dirty = 1;
      g_page.dirty = 1;
    }
  }
  layout_now();
  LunaElement *e = &elements[i];
  JS_SetPropertyUint32(ctx, out, 0, JS_NewFloat64(ctx, e->scroll_top));
  JS_SetPropertyUint32(ctx, out, 1, JS_NewFloat64(ctx, e->scroll_left));
  JS_SetPropertyUint32(ctx, out, 2, JS_NewFloat64(ctx, e->scroll_content_h));
  JS_SetPropertyUint32(ctx, out, 3, JS_NewFloat64(ctx, e->scroll_content_w));
  return out;
}

/* [how often boxes were placed or scrolled, whether they are to be again] */
static JSValue lb_passes(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  (void)argc;
  (void)argv;
  JSValue out = JS_NewArray(ctx);
  JS_SetPropertyUint32(ctx, out, 0, JS_NewUint32(ctx, g_layout_passes));
  JS_SetPropertyUint32(ctx, out, 1, JS_NewBool(ctx, g_layout_dirty || g_restyle_pending || g_restyle_marks || g_pseudo_pending));
  return out;
}

/* The boxes scrolled since the last call. */
static JSValue lb_scrolled(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  (void)argc;
  (void)argv;
  JSValue out = JS_NewArray(ctx);
  uint32_t n = 0;
  for (int i = 0; i < elem_count; ++i) {
    LunaElement *e = &elements[i];
    if (e->scroll_top == e->told_scroll_top && e->scroll_left == e->told_scroll_left) continue;
    e->told_scroll_top = e->scroll_top;
    e->told_scroll_left = e->scroll_left;
    if (n < 64 && !e->luna_internal) JS_SetPropertyUint32(ctx, out, n++, js_uid(ctx, i));
  }
  return out;
}

/* [content width, height, padding left, top, border box width, height] */
static JSValue lb_box_size(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  (void)argc;
  layout_now();
  const int i = uid_idx(ctx, argv[0]);
  float v[6] = { 0 };
  if (i >= 0 && is_visible(i)) {
    const LunaElement *e = &elements[i];
    if (e->inline_level != 1 || wl_replaced(e)) {
      v[0] = fmaxf(0.0f, e->w - e->pad_l - e->pad_r - 2.0f * e->border_width);
      v[1] = fmaxf(0.0f, e->h - e->pad_t - e->pad_b - 2.0f * e->border_width);
      v[2] = e->pad_l;
      v[3] = e->pad_t;
      v[4] = e->w;
      v[5] = e->h;
    }
  }
  JSValue out = JS_NewArray(ctx);
  for (int k = 0; k < 6; ++k) JS_SetPropertyUint32(ctx, out, (uint32_t)k, JS_NewFloat64(ctx, v[k]));
  return out;
}

/* __lb.sight(uid, root, margins px, margins as parts of the root): the box, what of
 * it shows in the root (0: the window), whether they touch at all, the root's box. */
static JSValue lb_sight(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  (void)argc;
  layout_now();
  const int i = uid_idx(ctx, argv[0]), root = uid_idx(ctx, argv[1]);
  float t[4] = { 0 }, seen[4] = { 0 }, r[4] = { 0, 0, (float)window_width, (float)window_height };
  double px[4], part[4];
  int hit = i >= 0 && is_visible(i);
  for (int k = 0; k < 4; ++k) {
    JSValue a = JS_GetPropertyUint32(ctx, argv[2], (uint32_t)k), b = JS_GetPropertyUint32(ctx, argv[3], (uint32_t)k);
    if (JS_ToFloat64(ctx, &px[k], a) != 0) px[k] = 0;
    if (JS_ToFloat64(ctx, &part[k], b) != 0) part[k] = 0;
  }
  if (root >= 0) get_element_draw_bounds(&elements[root], &r[0], &r[1], &r[2], &r[3]);
  if (hit) {
    get_element_draw_bounds(&elements[i], &t[0], &t[1], &t[2], &t[3]);
    float x1 = t[0], y1 = t[1], x2 = t[0] + t[2], y2 = t[1] + t[3];
    int a = i, inside = root < 0;
    while (a >= 0 && !elements[a].position_fixed) {
      a = elements[a].position_mode == POS_ABSOLUTE ? find_containing_block(a) : wl_parent(a);
      if (a < 0) break;
      const LunaElement *e = &elements[a];
      if (a == root) { inside = 1; break; }
      if (is_document_root(e)) continue;
      const int cx = overflow_clips(e->overflow_x), cy = overflow_clips(e->overflow_y);
      if (!cx && !cy) continue;
      float b[4];
      get_element_draw_bounds((LunaElement *)e, &b[0], &b[1], &b[2], &b[3]);
      if (cx) { x1 = fmaxf(x1, b[0]); x2 = fminf(x2, b[0] + b[2]); }
      if (cy) { y1 = fmaxf(y1, b[1]); y2 = fminf(y2, b[1] + b[3]); }
    }
    const float w = r[2], h = r[3];
    const float mt = (float)(px[0] + part[0] * h), mr = (float)(px[1] + part[1] * w), mb = (float)(px[2] + part[2] * h), ml = (float)(px[3] + part[3] * w);
    r[0] -= ml; r[1] -= mt; r[2] += ml + mr; r[3] += mt + mb;
    x1 = fmaxf(x1, r[0]); y1 = fmaxf(y1, r[1]);
    x2 = fminf(x2, r[0] + r[2]); y2 = fminf(y2, r[1] + r[3]);
    hit = inside && x2 >= x1 && y2 >= y1;
    if (hit) { seen[0] = x1; seen[1] = y1; seen[2] = x2 - x1; seen[3] = y2 - y1; }
  }
  JSValue out = JS_NewArray(ctx);
  for (uint32_t k = 0; k < 4; ++k) {
    JS_SetPropertyUint32(ctx, out, k, JS_NewFloat64(ctx, t[k]));
    JS_SetPropertyUint32(ctx, out, k + 4, JS_NewFloat64(ctx, seen[k]));
    JS_SetPropertyUint32(ctx, out, k + 9, JS_NewFloat64(ctx, r[k]));
  }
  JS_SetPropertyUint32(ctx, out, 8, JS_NewInt32(ctx, hit));
  return out;
}

static const char *css_px(char *out, size_t cap, float v)
{
  snprintf(out, cap, "%.6g%s", v, "px");
  return out;
}

static const char *css_rgba(char *out, size_t cap, float r, float g, float b, float a)
{
  int c[3] = { (int)(r * 255.0f + 0.5f), (int)(g * 255.0f + 0.5f), (int)(b * 255.0f + 0.5f) };
  if (a >= 1.0f) snprintf(out, cap, "rgb(%d, %d, %d)", c[0], c[1], c[2]);
  else snprintf(out, cap, "rgba(%d, %d, %d, %.3g)", c[0], c[1], c[2], a);
  return out;
}

/* __lb.computed(uid, property): what getComputedStyle() reports, or null for a
 * property that is not tracked. */
/* A font-family list as getComputedStyle() writes it: names that are no
 * identifier in quotes. */
static const char *font_list_text(int list)
{
  static char out[1024];
  size_t n = 0;
  for (const char *p = g_font_lists[list - 1]; *p && n + 8 < sizeof out;) {
    size_t len = strcspn(p, ","), k = 0, w;
    const char *next = p[len] ? p + len + 1 : p + len;
    while (len && (isspace((unsigned char)*p) || *p == '"' || *p == '\'')) p++, len--;
    while (len && (isspace((unsigned char)p[len - 1]) || p[len - 1] == '"' || p[len - 1] == '\'')) len--;
    while (k < len && (isalnum((unsigned char)p[k]) || p[k] == '-' || p[k] == '_' || (p[k] & 0x80))) k++;
    const char *q = k < len || isdigit((unsigned char)*p) ? "\"" : "";
    w = (size_t)snprintf(out + n, sizeof out - n, "%s%s%.*s%s", n ? ", " : "", q, (int)len, p, q);
    n = n + w < sizeof out ? n + w : sizeof out - 1;
    p = next;
  }
  out[n] = '\0';
  return out;
}

static JSValue lb_computed(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  (void)argc;
  luna_dom_flush_restyle();
  int i = uid_idx(ctx, argv[0]), part = 0;
  const char *p = JS_ToCString(ctx, argv[1]);
  if (!p) return JS_EXCEPTION;
  JSValue out = JS_NULL;
  if (argc > 2) JS_ToInt32(ctx, &part, argv[2]);
  if (i >= 0 && part) {                 /* the ::before (1) or ::after (2) box */
    int host = i, k = host + 1;
    layout_now();
    host = uid_idx(ctx, argv[0]);
    for (k = 0; k < elem_count && (elements[k].parent_idx != host || elements[k].generated_pseudo != part); ++k) {}
    i = k < elem_count ? k : -1;
    if (i < 0 && !strcmp(p, "content")) out = JS_NewString(ctx, "none");
  }
  if (i < 0) goto done;
  static const char *const overflow[] = { "visible", "hidden", "auto", "scroll", "clip" };
  static const char *const sides[] = { "top", "right", "bottom", "left" };
  if (!strncmp(p, "--", 2)) {
    size_t n = 0;
    const char *v = css_var_lookup(&elements[i], p, strlen(p), &n);
    while (v && n && isspace((unsigned char)*v)) v++, n--;
    out = JS_NewStringLen(ctx, v ? v : "", v ? n : 0);
    goto done;
  }
  /* boxes need a layout; everything else must not pay for one */
  if (!part && (!strcmp(p, "width") || !strcmp(p, "height") || !strcmp(p, "inline-size") || !strcmp(p, "block-size") ||
      !strcmp(p, "top") || !strcmp(p, "left") || !strcmp(p, "right") || !strcmp(p, "bottom"))) {
    layout_now();
    i = uid_idx(ctx, argv[0]);
    if (i < 0) goto done;
  }
  const LunaElement *e = &elements[i];
  char b[96];
  const char *v = NULL;
  const int box = wl_parent(i);
  const int item = box >= 0 && !e->shadow_of && (elements[box].display_mode == DISPLAY_FLEX || elements[box].display_mode == DISPLAY_GRID);
  int flat = e->inline_level == 1 || (e->split_inline && !item);
  if (!strcmp(p, "display")) {
    /* items of a flex or grid container, floats and positioned boxes are blocks */
    int blockified = item || e->flex_child || e->grid_child || e->css_float || e->position_fixed || e->position_mode == POS_ABSOLUTE;
    static const char *const modes[] = { "block", "none", "flex", "grid", "table", "table-row-group", "table-row", "table-cell", "table-caption" };
    if (e->display_none) v = "none";
    else if (e->display_contents) v = "contents";
    else if (e->list_item) v = "list-item";
    else if (e->flow_root) v = "flow-root";
    else if (e->tbl_block) v = "block";
    else if (e->display_mode == DISPLAY_TABLE_GROUP && (!strcmp(e->type, "thead") || !strcmp(e->type, "tfoot")))
      v = e->type[1] == 'h' ? "table-header-group" : "table-footer-group";
    else if (e->display_mode == DISPLAY_BLOCK) v = blockified ? "block" : flat ? "inline" : e->inline_level == 2 ? "inline-block" : "block";
    else if (blockified) v = modes[e->display_mode];
    else if (e->inline_level && e->display_mode == DISPLAY_FLEX) v = "inline-flex";
    else if (e->inline_level && e->display_mode == DISPLAY_GRID) v = "inline-grid";
    else v = e->display_mode >= 0 && e->display_mode < 9 ? modes[e->display_mode] : "block";
  } else if (!strcmp(p, "position"))
    v = e->position_fixed ? "fixed" : e->position_sticky ? "sticky" : e->position_mode == POS_RELATIVE ? "relative" :
        e->position_mode == POS_ABSOLUTE ? "absolute" : "static";
  else if (!strcmp(p, "visibility")) {
    v = "visible";
    for (int a = i; a >= 0 && !elements[a].visibility_shown; a = elements[a].parent_idx)
      if (elements[a].visibility_hidden) { v = "hidden"; break; }
  } else if (!strcmp(p, "opacity")) { snprintf(b, sizeof b, "%.3g", e->opacity); v = b; }
  else if (!strcmp(p, "box-shadow")) {
    struct buf s = { 0 };
    for (int k = 0; e->has_shadow && k < e->shadow_count; ++k) {
      const LunaShadow *h = &e->shadows[k];
      char color[64];
      css_rgba(color, sizeof color, h->r, h->g, h->b, h->a);
      buf_printf(&s, "%s%s %gpx %gpx %gpx %gpx%s", k ? ", " : "", color, h->dx, h->dy, h->blur, h->spread, h->inset ? " inset" : "");
    }
    out = JS_NewString(ctx, s.p ? s.p : "none");
    free(s.p);
  }
  else if (!strcmp(p, "overflow-x") || !strcmp(p, "overflow-y") || !strcmp(p, "overflow")) {
    int ox = e->overflow_x, oy = e->overflow_y;
    if (p[8] == '-') v = overflow[p[9] == 'x' ? ox : oy];
    else if (ox == oy) v = overflow[ox];
    else { snprintf(b, sizeof b, "%s %s", overflow[ox], overflow[oy]); v = b; }
  } else if (!strcmp(p, "color")) v = css_rgba(b, sizeof b, e->t_r, e->t_g, e->t_b, e->t_a);
  else if (!strcmp(p, "background-color")) v = css_rgba(b, sizeof b, e->r, e->g, e->b, e->a);
  else if (!strcmp(p, "font-size")) v = css_px(b, sizeof b, e->font_size);
  else if (!strcmp(p, "font-weight")) v = e->font_bold ? "700" : e->font_medium ? "500" : "400";
  else if (!strcmp(p, "font-style")) v = e->font_italic ? "italic" : "normal";
  else if (!strcmp(p, "font-family")) v = e->font_list ? font_list_text(e->font_list) : e->font_face == 3 ? "monospace" : "sans-serif";
  else if (!strcmp(p, "font-variation-settings") && e->font_wdth > 0.0f) {
    snprintf(b, sizeof b, "\"wdth\" %g", (double)e->font_wdth);
    v = b;
  }
  else if (!strcmp(p, "line-height")) v = css_px(b, sizeof b, css_used_line_height(e));
  else if (!strcmp(p, "text-align")) v = e->text_align == 1 ? "center" : e->text_align == 2 ? "right" : "start";
  else if (!strcmp(p, "white-space")) {
    static const char *const names[] = { "normal", "nowrap", "pre", "pre-wrap", "pre-line" };
    v = names[e->white_space >= 0 && e->white_space < 5 ? e->white_space : 0];
  }
  else if (!strcmp(p, "direction")) v = "ltr";
  else if (!strcmp(p, "writing-mode")) v = "horizontal-tb";
  else if (!strcmp(p, "box-sizing")) v = e->box_sizing == BOX_BORDER ? "border-box" : "content-box";
  else if (!strcmp(p, "pointer-events")) v = e->pointer_events_none ? "none" : "auto";
  else if (!strcmp(p, "cursor")) v = e->cursor_pointer ? "pointer" : "auto";
  else if (!strcmp(p, "float")) v = e->css_float == 1 ? "left" : e->css_float == 2 ? "right" : "none";
  else if (!strcmp(p, "flex-direction")) v = e->flex_direction == FLEX_DIR_COLUMN ? (e->flex_reverse ? "column-reverse" : "column") : e->flex_reverse ? "row-reverse" : "row";
  else if (!strcmp(p, "z-index")) { snprintf(b, sizeof b, "%d", e->z_index); v = e->z_index ? b : "auto"; }
  else if (!strcmp(p, "column-gap") || !strcmp(p, "row-gap") || !strcmp(p, "gap")) v = css_px(b, sizeof b, p[0] == 'r' ? e->grid_row_gap : e->grid_col_gap);
  else if (!strcmp(p, "transform")) {
    if (e->transform_scale == 1.0f && !e->transform_rotate && !e->transform_tx && !e->transform_ty) v = "none";
    else {
      float c = cosf(e->transform_rotate) * e->transform_scale, s = sinf(e->transform_rotate) * e->transform_scale;
      snprintf(b, sizeof b, "matrix(%.6g, %.6g, %.6g, %.6g, %.6g, %.6g)", c, s, s ? -s : s, c, e->transform_tx, e->transform_ty);
      v = b;
    }
  } else if (!strcmp(p, "filter")) v = e->has_filter ? NULL : "none";
  else if (!strcmp(p, "backdrop-filter")) v = e->has_backdrop_blur ? NULL : "none";
  else if (!strcmp(p, "perspective") || !strcmp(p, "contain") || !strcmp(p, "will-change") || !strcmp(p, "container-type") ||
           !strcmp(p, "translate") || !strcmp(p, "scale") || !strcmp(p, "rotate"))
    v = p[0] == 'w' ? "auto" : p[0] == 'c' && p[4] == 'a' && p[7] == 'n' ? "none" : p[0] == 'c' ? "normal" : "none";
  else if (!strcmp(p, "animation-name")) v = e->has_css_animation && e->anim_name[0] ? e->anim_name : "none";
  else if (!strcmp(p, "animation-duration") || !strcmp(p, "transition-duration") || !strcmp(p, "animation-delay") || !strcmp(p, "transition-delay")) v = "0s";
  else if (!strcmp(p, "width") || !strcmp(p, "inline-size") || !strcmp(p, "height") || !strcmp(p, "block-size")) {
    int wide = p[0] == 'w' || p[0] == 'i';
    if (!is_visible(i) || flat) v = "auto";
    else {
      float n = wide ? e->w : e->h;
      if (e->box_sizing != BOX_BORDER)
        n -= wide ? e->pad_l + e->pad_r + (e->has_border_left ? e->border_left_w : e->border_width) + (e->has_border_right ? e->border_right_w : e->border_width)
                  : e->pad_t + e->pad_b + (e->has_border_top ? e->border_top_w : e->border_width) + (e->has_border_bottom ? e->border_bottom_w : e->border_width);
      v = css_px(b, sizeof b, n > 0 ? n : 0);
    }
  } else if (!strcmp(p, "min-width")) v = e->has_min_width ? css_px(b, sizeof b, e->css_min_width) : e->flex_child || e->grid_child ? "auto" : "0px";
  else if (!strcmp(p, "min-height")) v = e->has_min_height ? css_px(b, sizeof b, e->css_min_height) : e->flex_child || e->grid_child ? "auto" : "0px";
  else if (!strcmp(p, "max-width")) v = e->has_max_width && !e->max_width_pct ? css_px(b, sizeof b, e->css_max_width) : "none";
  else if (!strcmp(p, "max-height")) v = e->has_max_height && !e->max_height_pct ? css_px(b, sizeof b, e->css_max_height) : "none";
  else if (!strcmp(p, "content")) {
    if (!part) v = "normal";
    else if (!e->gen_content) v = "none";
    else {
      struct buf q = { 0 };
      buf_puts(&q, "\"");
      for (const char *c = e->text; *c; ++c) {
        if (*c == '"' || *c == '\\') buf_puts(&q, "\\");
        buf_put(&q, c, 1);
      }
      buf_puts(&q, "\"");
      if (q.p) out = JS_NewStringLen(ctx, q.p, q.len);
      free(q.p);
    }
  } else if (!strcmp(p, "flex-wrap")) v = e->flex_wrap ? "wrap" : "nowrap";
  else if (!strcmp(p, "justify-content")) {
    static const char *const names[] = { "normal", "center", "flex-end", "space-between", "space-around", "space-evenly" };
    v = names[e->justify_content >= 0 && e->justify_content < 6 ? e->justify_content : 0];
  } else if (!strcmp(p, "align-items") || !strcmp(p, "align-self") || !strcmp(p, "align-content")) {
    static const char *const names[] = { "flex-start", "center", "flex-end", "stretch", "space-between", "space-around", "baseline" };
    int k = p[6] == 'i' ? e->align_items : p[6] == 's' ? e->align_self : e->align_content;
    v = p[6] == 's' && k == ALIGN_SELF_AUTO ? "auto" : k == FLEX_ALIGN_STRETCH && p[6] != 's' ? "normal" : k >= 0 && k < 7 ? names[k] : "normal";
  } else if (!strcmp(p, "flex-grow") || !strcmp(p, "flex-shrink")) {
    snprintf(b, sizeof b, "%g", p[5] == 'g' ? e->flex_grow : e->flex_shrink);
    v = b;
  } else if (!strcmp(p, "flex-basis")) {
    if (!e->has_flex_basis || e->flex_basis_auto) v = "auto";
    else if (e->flex_basis_pct) { snprintf(b, sizeof b, "%g%%", e->flex_basis_pct * 100.0f); v = b; }
    else v = css_px(b, sizeof b, e->flex_basis);
  } else if (!strcmp(p, "order")) { snprintf(b, sizeof b, "%d", e->css_order); v = b; }
  else if (!strcmp(p, "background-image") || !strcmp(p, "mask-image")) {
    if (!e->has_bg_image && !(e->has_gradient && p[0] == 'b')) v = "none";
    else if (!strcmp(e->type, "img") || !e->has_bg_image || e->mask_tint != (p[0] == 'm')) v = e->has_gradient && p[0] == 'b' ? "linear-gradient(rgba(0, 0, 0, 0), rgba(0, 0, 0, 0))" : "none";
    else {
      char *abs = url_resolve(page_base(), e->bg_image_path);
      struct buf q = { 0 };
      buf_puts(&q, "url(\"");
      buf_puts(&q, abs ? abs : e->bg_image_path);
      buf_puts(&q, "\")");
      if (q.p) out = JS_NewStringLen(ctx, q.p, q.len);
      free(q.p);
      free(abs);
    }
  } else if (!strcmp(p, "text-overflow")) v = e->text_overflow ? "ellipsis" : "clip";
  else if (!strcmp(p, "text-transform")) {
    static const char *const names[] = { "none", "uppercase", "lowercase", "capitalize" };
    v = names[e->text_transform & 3];
  } else if (!strcmp(p, "text-decoration-line"))
    v = !e->text_decoration ? "none" : e->text_decoration == 1 ? "underline" : e->text_decoration == 2 ? "line-through" : "underline line-through";
  else if (!strcmp(p, "letter-spacing")) v = e->letter_spacing ? css_px(b, sizeof b, e->letter_spacing) : "normal";
  else if (!strcmp(p, "overflow-wrap")) v = e->overflow_wrap ? "break-word" : "normal";
  else if (!strcmp(p, "text-indent") && !e->text_indent_unit) v = css_px(b, sizeof b, e->text_indent);
  else if (!strcmp(p, "-webkit-line-clamp") && e->line_clamp > 0) { snprintf(b, sizeof b, "%d", e->line_clamp); v = b; }
  else if (!strncmp(p, "border-", 7) && strstr(p, "-radius") && strlen(p) > 15) {
    int k = p[7] == 't' ? p[11] == 'r' : p[14] == 'r' ? 2 : 3;
    if (e->rad_pct[k]) { snprintf(b, sizeof b, "%g%%", e->rad_c[k] * (e->rad_c[k] <= 1.0f ? 100.0f : 1.0f)); v = b; }
    else v = css_px(b, sizeof b, e->rad_c[k]);
  } else if (!strcmp(p, "clear")) v = e->css_clear == 1 ? "left" : e->css_clear == 2 ? "right" : e->css_clear ? "both" : "none";
  else if (!strcmp(p, "list-style-type") && !e->list_style) v = "none";
  else if (!strcmp(p, "aspect-ratio") && e->has_aspect_ratio && strcmp(e->type, "img")) { snprintf(b, sizeof b, "%g / 1", e->aspect_ratio); v = b; }
  else for (int k = 0; k < 4 && !v; ++k) {
    const float pad[] = { e->pad_t - e->tbl_pad_t0, e->pad_r, e->pad_b - e->tbl_pad_b0, e->pad_l };
    const float margin[] = { e->margin_top, e->margin_right, e->margin_bottom, e->margin_left };
    const int has[] = { e->has_border_top, e->has_border_right, e->has_border_bottom, e->has_border_left };
    const float bw[] = { e->border_top_w, e->border_right_w, e->border_bottom_w, e->border_left_w };
    const int set[] = { e->has_top, e->has_right, e->has_bottom, e->has_left };
    char name[32];
    snprintf(name, sizeof name, "padding-%s", sides[k]);
    if (!strcmp(p, name)) v = css_px(b, sizeof b, pad[k] - e->side_pad[k]);
    snprintf(name, sizeof name, "margin-%s", sides[k]);
    if (!strcmp(p, name)) v = css_px(b, sizeof b, margin[k]);
    snprintf(name, sizeof name, "border-%s-width", sides[k]);
    if (!strcmp(p, name)) v = css_px(b, sizeof b, has[k] ? bw[k] : e->border_width);
    snprintf(name, sizeof name, "border-%s-color", sides[k]);
    if (!strcmp(p, name)) {
      const float c[4][4] = {
        { e->border_top_r, e->border_top_g, e->border_top_b, e->border_top_a }, { e->border_right_r, e->border_right_g, e->border_right_b, e->border_right_a },
        { e->border_bottom_r, e->border_bottom_g, e->border_bottom_b, e->border_bottom_a }, { e->border_left_r, e->border_left_g, e->border_left_b, e->border_left_a }
      };
      if (has[k]) v = css_rgba(b, sizeof b, c[k][0], c[k][1], c[k][2], c[k][3]);
      else if (e->border_width > 0) v = css_rgba(b, sizeof b, e->bd_r, e->bd_g, e->bd_b, e->bd_a);
    }
    snprintf(name, sizeof name, "border-%s-style", sides[k]);
    if (!strcmp(p, name)) v = (has[k] ? bw[k] : e->border_width) > 0 ? "solid" : "none";
    if (!strcmp(p, sides[k])) {
      if (!set[k]) v = "auto";
      else if (e->parent_idx >= 0 && (e->position_mode == POS_ABSOLUTE || e->position_fixed)) {
        const LunaElement *a = &elements[e->parent_idx];
        float ox = e->position_fixed ? 0 : a->x, oy = e->position_fixed ? 0 : a->y;
        float ow = e->position_fixed ? window_width : a->w, oh = e->position_fixed ? window_height : a->h;
        const float inset[] = { e->y - oy, ox + ow - e->x - e->w, oy + oh - e->y - e->h, e->x - ox };
        v = css_px(b, sizeof b, inset[k]);
      } else v = NULL;
      if (!v) break;
    }
  }
  if (v) out = JS_NewString(ctx, v);
done:
  JS_FreeCString(ctx, p);
  return out;
}

static JSValue lb_media_matches(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  (void)argc;
  const char *q = JS_ToCString(ctx, argv[0]);
  if (!q) return JS_EXCEPTION;
  int m = css_media_matches(q);
  JS_FreeCString(ctx, q);
  return JS_NewBool(ctx, m);
}

/* The system's IANA time zone name. */
static JSValue lb_time_zone(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  (void)argc;
  (void)argv;
  const char *tz = getenv("TZ");
  char path[512];
  if (tz && strchr(tz, '/') && tz[0] != ':' && tz[0] != '/') return JS_NewString(ctx, tz);
  ssize_t n = readlink("/etc/localtime", path, sizeof path - 1);
  if (n > 0) {
    path[n] = '\0';
    const char *name = strstr(path, "zoneinfo/");
    if (name) return JS_NewString(ctx, name + 9);
  }
  return JS_NewString(ctx, "UTC");
}

static JSValue lb_offset(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  (void)argc;
  layout_now();
  int i = uid_idx(ctx, argv[0]), parent = -1;
  JSValue out = JS_NewArray(ctx);
  float x = 0, y = 0;
  if (i >= 0) {
    LunaElement *e = &elements[i];
    x = e->x;
    y = e->y;
    if (is_visible(i) && !e->position_fixed && strcmp(e->type, "body") && strcmp(e->type, "html")) {
      for (int p = e->parent_idx; p >= 0; p = elements[p].parent_idx) {
        LunaElement *a = &elements[p];
        if (is_positioned_element(a) || !strcmp(a->type, "body") ||
            !strcmp(a->type, "table") || !strcmp(a->type, "td") || !strcmp(a->type, "th")) {
          parent = p;
          break;
        }
      }
    }
    if (parent >= 0) {
      LunaElement *a = &elements[parent];
      x -= a->x + a->border_width;
      y -= a->y + a->border_width;
    }
  }
  JS_SetPropertyUint32(ctx, out, 0, JS_NewFloat64(ctx, x));
  JS_SetPropertyUint32(ctx, out, 1, JS_NewFloat64(ctx, y));
  JS_SetPropertyUint32(ctx, out, 2, js_uid(ctx, parent));
  return out;
}

static JSValue lb_document_scroll(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  layout_now();
  float x, y, w, h;
  luna_document_scroll_state(&x, &y, &w, &h);
  double v;
  if (argc > 0 && !JS_IsUndefined(argv[0]) && JS_ToFloat64(ctx, &v, argv[0]) == 0) x = v;
  if (argc > 1 && !JS_IsUndefined(argv[1]) && JS_ToFloat64(ctx, &v, argv[1]) == 0) y = v;
  if (argc) {
    luna_document_scroll(x, y);
    g_page.dirty = 1;
    layout_now();
  }
  luna_document_scroll_state(&x, &y, &w, &h);
  JSValue out = JS_NewArray(ctx);
  float values[] = {x, y, w, h};
  for (int i = 0; i < 4; ++i) JS_SetPropertyUint32(ctx, out, i, JS_NewFloat64(ctx, values[i]));
  return out;
}

static JSValue lb_title(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  if (argc > 0 && JS_IsString(argv[0])) {
    const char *s = JS_ToCString(ctx, argv[0]);
    if (s) {
      snprintf(luna_doc_title, sizeof luna_doc_title, "%s", s);
      JS_FreeCString(ctx, s);
    }
  }
  return JS_NewString(ctx, luna_doc_title);
}

static JSValue lb_css(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  (void)argc;
  const char *s = JS_ToCString(ctx, argv[0]);
  if (!s) return JS_EXCEPTION;
  LB_LOG("css (%zu bytes): %.160s\n", strlen(s), s);
  const char *base = argc > 1 && JS_IsString(argv[1]) ? JS_ToCString(ctx, argv[1]) : NULL;
  size_t len = 0;
  unsigned char *css = base ? css_rebase((const unsigned char *)s, strlen(s), base, &len) : NULL;
  const int first = luna_css_rule_count();
  luna_parse_css(css ? (const char *)css : s);
  free(css);
  if (base) JS_FreeCString(ctx, base);
  JS_FreeCString(ctx, s);
  g_page.dirty = 1;
  JSValue at = JS_NewArray(ctx);              /* [first rule, how many] */
  JS_SetPropertyUint32(ctx, at, 0, JS_NewInt32(ctx, first));
  JS_SetPropertyUint32(ctx, at, 1, JS_NewInt32(ctx, luna_css_rule_count() - first));
  return at;
}
/* cssOf(uid): the rules a parsed <style> brought, as css() returns them. */
/* attachShadow(host): the root's uid. */
static JSValue lb_attach_shadow(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  (void)argc;
  const int i = uid_idx(ctx, argv[0]);
  g_page.dirty = 1;
  return js_uid(ctx, i >= 0 ? luna_shadow_attach(i) : -1);
}
/* scopeRoot(uid): the shadow root it is in, or 0. */
static JSValue lb_scope_root(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  (void)argc;
  const int i = uid_idx(ctx, argv[0]);
  return js_uid(ctx, i >= 0 ? luna_shadow_scope_root(i) : -1);
}
/* slotOf(uid): the slot a light node is shown in, or 0. */
static JSValue lb_slot_of(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  (void)argc;
  const int i = uid_idx(ctx, argv[0]);
  return js_uid(ctx, i >= 0 ? luna_shadow_slot_of(i) : -1);
}
/* slotted(uid): the light nodes a slot shows. */
static JSValue lb_slotted(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  (void)argc;
  JSValue out = JS_NewArray(ctx);
  uint32_t n = 0;
  luna_shadow_sync();
  const int i = uid_idx(ctx, argv[0]);
  if (i >= 0) LUNA_FOR_KIDS(j, i)
    if (el_node(j) && elements[j].shadow_in) JS_SetPropertyUint32(ctx, out, n++, js_uid(ctx, j));
  return out;
}
/* slotChanges(): the slots whose nodes are others than when last asked. */
static JSValue lb_slot_changes(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  (void)argc;
  (void)argv;
  JSValue out = JS_NewArray(ctx);
  uint32_t n = 0;
  luna_shadow_sync();
  for (unsigned uid; (uid = luna_shadow_slot_changed()) != 0;)
    if (luna_dom_find(uid) >= 0) JS_SetPropertyUint32(ctx, out, n++, JS_NewUint32(ctx, uid));
  return out;
}
/* special(uid): what a subtree new to the document wants done, in order: its
 * custom elements and the <style>s not applied yet, shadow trees included.
 * uid 0: the custom elements of the whole document. */
static JSValue lb_special(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  (void)argc;
  JSValue out = JS_NewArray(ctx);
  uint32_t n = 0;
  const int root = uid_idx(ctx, argv[0]);
  unsigned char *in = calloc((size_t)elem_count + 1, 1);
  if (!in) return out;
  for (int i = root < 0 ? 0 : root; i < elem_count; ++i) {
    const int p = elements[i].parent_idx;
    in[i] = i == root || (p < 0 ? root < 0 && !elements[i].dom_detached : p < i && in[p]);
    if (!in[i] || i == root || !el_node(i) || elements[i].shadow_of) continue;
    const int loose = elements[i].css_rules == -1 && root >= 0;
    if (!loose && !strchr(elements[i].type, '-') && strcmp(elements[i].type, "video") && strcmp(elements[i].type, "audio")) continue;
    JS_SetPropertyUint32(ctx, out, n++, js_uid(ctx, i));
  }
  free(in);
  return out;
}
static JSValue lb_shadow_css(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  const int i = uid_idx(ctx, argv[0]);
  const char *s = JS_ToCString(ctx, argv[1]);
  if (!s) return JS_EXCEPTION;
  const char *base = argc > 2 && JS_IsString(argv[2]) ? JS_ToCString(ctx, argv[2]) : NULL;
  size_t len = 0;
  unsigned char *css = base ? css_rebase((const unsigned char *)s, strlen(s), base, &len) : NULL;
  const int id = i >= 0 ? luna_shadow_add_css(i, css ? (const char *)css : s) : 0;
  free(css);
  if (base) JS_FreeCString(ctx, base);
  JS_FreeCString(ctx, s);
  g_page.dirty = 1;
  return JS_NewInt32(ctx, id);
}
static JSValue lb_shadow_css_drop(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  (void)argc;
  const int i = uid_idx(ctx, argv[0]);
  int id = 0;
  JS_ToInt32(ctx, &id, argv[1]);
  if (i >= 0) luna_shadow_drop_css(i, id);
  g_page.dirty = 1;
  return JS_UNDEFINED;
}
static JSValue lb_css_of(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  (void)argc;
  int i = uid_idx(ctx, argv[0]);
  if (i < 0 || elements[i].css_rules < 0 || (!elements[i].css_rules && strcmp(elements[i].type, "link"))) return JS_NULL;
  JSValue at = JS_NewArray(ctx);
  JS_SetPropertyUint32(ctx, at, 0, JS_NewInt32(ctx, elements[i].css_first));
  JS_SetPropertyUint32(ctx, at, 1, JS_NewInt32(ctx, elements[i].css_rules));
  elements[i].css_rules = 0;                  /* the script's to manage now */
  return at;
}
static JSValue lb_css_drop(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  (void)argc;
  int first = 0, n = 0;
  JS_ToInt32(ctx, &first, argv[0]);
  JS_ToInt32(ctx, &n, argv[1]);
  luna_css_drop_rules(first, n);
  g_page.dirty = 1;
  return JS_UNDEFINED;
}
static JSValue lb_css_order(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  (void)argc;
  uint32_t n = 0;
  JSValue len = JS_GetPropertyStr(ctx, argv[0], "length");
  JS_ToUint32(ctx, &n, len);
  JS_FreeValue(ctx, len);
  int *rules = n && n < 1u << 24 ? malloc(n * sizeof *rules) : NULL;
  if (!rules) return JS_UNDEFINED;
  for (uint32_t i = 0; i < n; ++i) {
    JSValue v = JS_GetPropertyUint32(ctx, argv[0], i);
    rules[i] = -1;
    JS_ToInt32(ctx, &rules[i], v);
    JS_FreeValue(ctx, v);
  }
  luna_css_order_rules(rules, (int)n);
  free(rules);
  g_page.dirty = 1;
  return JS_UNDEFINED;
}

/* __lb.http(method, url, headers "Name: v\r\n"..., body, binary) ->
 * { status, url, headers, body, error } */
static JSValue lb_http(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  const char *method = JS_ToCString(ctx, argv[0]);
  const char *rel = JS_ToCString(ctx, argv[1]);
  const char *headers = argc > 2 && JS_IsString(argv[2]) ? JS_ToCString(ctx, argv[2]) : NULL;
  size_t body_len = 0;
  const char *body = argc > 3 && JS_IsString(argv[3]) ? JS_ToCStringLen(ctx, &body_len, argv[3]) : NULL;
  const uint8_t *bytes = argc > 3 && JS_IsObject(argv[3]) ? JS_GetArrayBuffer(ctx, &body_len, argv[3]) : NULL;
  int binary = argc > 4 && JS_ToBool(ctx, argv[4]);
  JSValue out = JS_NewObject(ctx);
  if (method && rel) {
    char *url = url_resolve(page_base(), rel);
    struct response r;
    t_fetch_raw = binary;
    lb_fetch(url, method, headers, bytes ? bytes : (const unsigned char *)body, body_len, &r);
    t_fetch_raw = 0;
    LB_LOG("%s %s -> %d %s\n", method, url, r.status, r.error ? r.error : "");
    JS_SetPropertyStr(ctx, out, "status", JS_NewInt32(ctx, r.status));
    JS_SetPropertyStr(ctx, out, "url", JS_NewString(ctx, r.url ? r.url : url));
    JS_SetPropertyStr(ctx, out, "headers", JS_NewString(ctx, r.headers ? r.headers : ""));
    if (binary) JS_SetPropertyStr(ctx, out, "body", JS_NewArrayBufferCopy(ctx, r.body ? r.body : (const uint8_t *)"", r.length));
    else JS_SetPropertyStr(ctx, out, "body", JS_NewStringLen(ctx, r.body ? (const char *)r.body : "", r.length));
    if (r.error) JS_SetPropertyStr(ctx, out, "error", JS_NewString(ctx, r.error));
    response_free(&r);
    free(url);
  }
  if (method) JS_FreeCString(ctx, method);
  if (rel) JS_FreeCString(ctx, rel);
  if (headers) JS_FreeCString(ctx, headers);
  if (body) JS_FreeCString(ctx, body);
  return out;
}

static void js_report(JSContext *ctx, const char *where)
{
  JSValue ex = JS_GetException(ctx);
  const char *msg = JS_ToCString(ctx, ex);
  JSValue stack = JS_GetPropertyStr(ctx, ex, "stack");
  const char *st = JS_IsUndefined(stack) ? NULL : JS_ToCString(ctx, stack);
  fprintf(stderr, "[luna-browser] uncaught (%s): %s\n%s", where, msg ? msg : "?", st ? st : "");
  struct buf p = { 0 };
  buf_puts(&p, "{\"exceptionDetails\":{\"text\":");
  buf_json_str(&p, msg ? msg : "error");
  buf_puts(&p, ",\"url\":");
  buf_json_str(&p, where);
  buf_puts(&p, "}}");
  page_emit("Runtime.exceptionThrown", p.p);
  free(p.p);
  if (msg) JS_FreeCString(ctx, msg);
  if (st) JS_FreeCString(ctx, st);
  JS_FreeValue(ctx, stack);
  JS_FreeValue(ctx, ex);
}

/* A script that runs too long is stopped, as a browser stops an unresponsive
 * page: the event loop, input and the embedder must keep going. */
static double g_js_deadline;

static int js_interrupt(JSRuntime *rt, void *opaque)
{
  (void)rt;
  (void)opaque;
  return g_js_deadline > 0 && lb_now_ms() > g_js_deadline;
}

static void js_arm(void)
{
  const char *e = getenv("LUNA_BROWSER_SCRIPT_MS");
  const double ms = e && *e ? atof(e) : 10000.0;
  g_js_deadline = ms > 0 ? lb_now_ms() + ms : 0;
}

static void js_run_jobs(void)
{
  JSContext *jc;
  double end = lb_now_ms() + 8.0;
  for (int i = 0; i < 10000 && lb_now_ms() < end; ++i) {
    int r = JS_ExecutePendingJob(g_page.rt, &jc);
    if (r <= 0) {
      if (r < 0) js_report(jc, "promise job");
      break;
    }
    /* straight under __lb_tick no native frame holds an element index */
    if (g_in_tick == 1 && (i & 15) == 15) page_gc(0);
  }
}

static void module_prefetch(const char *root_url, const unsigned char *root_src, size_t root_len);

/* import.meta.resolve(specifier) */
static JSValue js_meta_resolve(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv, int magic, JSValue *data)
{
  (void)this_val;
  (void)magic;
  const char *base = JS_ToCString(ctx, data[0]), *ref = argc ? JS_ToCString(ctx, argv[0]) : NULL;
  char *abs = base && ref ? url_resolve(base, ref) : NULL;
  JSValue v = abs ? JS_NewString(ctx, abs) : JS_ThrowTypeError(ctx, "import.meta.resolve needs a module specifier");
  free(abs);
  if (base) JS_FreeCString(ctx, base);
  if (ref) JS_FreeCString(ctx, ref);
  return v;
}

/* Whether a '/' after code[0..i) begins a regular expression. */
static int js_regex_place(const char *code, size_t i)
{
  while (i && isspace((unsigned char)code[i - 1])) i--;
  if (!i) return 1;
  const char c = code[i - 1];
  if (c == ')' || c == ']' || c == '}' || c == '"' || c == '\'' || c == '`') return 0;
  if ((c == '+' || c == '-') && i > 1 && code[i - 2] == c) return 0;
  if (!isalnum((unsigned char)c) && c != '_' && c != '$' && !(c & 0x80)) return 1;
  size_t b = i;
  while (b && (isalnum((unsigned char)code[b - 1]) || code[b - 1] == '_' || code[b - 1] == '$' || (code[b - 1] & 0x80))) b--;
  static const char *words[] = { "return", "typeof", "case", "in", "of", "do", "else", "void", "delete", "throw", "new", "instanceof",
                                 "await", "yield", NULL };
  for (int k = 0; words[k]; ++k)
    if (strlen(words[k]) == i - b && !strncmp(code + b, words[k], i - b)) return !(b && code[b - 1] == '.');
  return 0;
}

/* The end of the string, template text, comment or regular expression that
 * begins at i; i when nothing does, SIZE_MAX when it never ends.  A template stops
 * behind its "${" as well. */
static size_t js_skip_text(const char *code, size_t i, size_t len)
{
  const char c = code[i];
  size_t k = i + 1;
  if (c == '"' || c == '\'') {
    for (; k < len && code[k] != '\n'; ++k) {
      if (code[k] == '\\') k++;
      else if (code[k] == c) return k + 1;
    }
    return SIZE_MAX;
  }
  if (c == '`') {
    for (; k < len; ++k) {
      if (code[k] == '\\') k++;
      else if (code[k] == '`' || (code[k] == '$' && k + 1 < len && code[k + 1] == '{')) return k + 1 + (code[k] == '$');
    }
    return SIZE_MAX;
  }
  if (c != '/' || k >= len) return i;
  if (code[k] == '/') {
    const char *nl = memchr(code + k, '\n', len - k);
    return nl ? (size_t)(nl - code) : len;
  }
  if (code[k] == '*') {
    for (++k; k + 1 < len; ++k) if (code[k] == '*' && code[k + 1] == '/') return k + 2;
    return SIZE_MAX;
  }
  if (!js_regex_place(code, i)) return i;
  for (int set = 0; k < len && code[k] != '\n'; ++k) {
    if (code[k] == '\\') k++;
    else if (code[k] == '[') set = 1;
    else if (code[k] == ']') set = 0;
    else if (code[k] == '/' && !set) return k + 1;
  }
  return SIZE_MAX;
}

/* A copy of the source in which import(name) reads __lbim(name), the same
 * length, for lb_import() to answer; NULL when there is nothing to change, or
 * the source is not understood.  The engine's own import() works as well, but
 * the page stands still meanwhile. */
static char *js_async_imports(const char *code, size_t len)
{
  int any = 0;
  for (const char *p = code; !any && (p = memchr(p, '(', len - (size_t)(p - code))); ++p)
    any = p - code >= 6 && !memcmp(p - 6, "import", 6);
  if (!any) return NULL;
  char *own = lb_strndup(code, len), *open = NULL;    /* open brackets; '`': the "${" of a template */
  size_t cap = 0, calls[64];                          /* where import( was, by bracket */
  int depth = 0, changed = 0, ncalls = 0, at[64];
  for (size_t i = 0; own && i < len; ) {
    size_t next = js_skip_text(code, i, len);
    if (next == SIZE_MAX) goto lost;
    char c = code[i];
    if (next > i && !(c == '`' && code[next - 1] == '{')) { i = next; continue; }
    if (next > i) { i = next; c = '`'; }              /* `...${ */
    else i++;
    if (c == '(' || c == '[' || c == '{' || c == '`') {
      if ((size_t)depth >= cap) {
        char *g = realloc(open, cap = cap ? cap * 2 : 256);
        if (!g) goto lost;
        open = g;
      }
      if (c == '(' && i >= 7 && ncalls < 64 && !memcmp(code + i - 7, "import", 6) &&
          (i == 7 || !(isalnum((unsigned char)code[i - 8]) || strchr("_$.#\\", code[i - 8])))) {
        at[ncalls] = depth;
        calls[ncalls++] = i - 7;
      }
      open[depth++] = c;
    } else if (c == ',' && ncalls && at[ncalls - 1] == depth - 1) {
      ncalls--;                                       /* import(name, options) */
    } else if (c == ')' || c == ']' || c == '}') {
      if (!depth--) goto lost;
      if (c == '}' && open[depth] == '`') {           /* back in the template */
        size_t k = i;
        for (; k < len; ++k) {
          if (code[k] == '\\') k++;
          else if (code[k] == '`') break;
          else if (code[k] == '$' && k + 1 < len && code[k + 1] == '{') { open[depth++] = '`'; k++; break; }
        }
        if (k >= len) goto lost;
        i = k + 1;
      } else if (ncalls && at[ncalls - 1] == depth) {
        size_t k = i;
        while (k < len && isspace((unsigned char)code[k])) k++;
        ncalls--;
        if (k >= len || code[k] != '{') {             /* { a method of that name */
          memcpy(own + calls[ncalls], "__lbim", 6);
          changed = 1;
        }
      }
    }
  }
  if (depth) goto lost;
  free(open);
  if (changed) return own;
  free(own);
  return NULL;
lost:
  free(open);
  free(own);
  return NULL;
}

/* A module compiled, not run: import.meta knows where it came from. */
static JSValue module_compile(JSContext *ctx, const char *code, size_t len, const char *url)
{
  char *own = js_async_imports(code, len);
  JSValue f = JS_Eval(ctx, own ? own : code, len, url, JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY);
  free(own);
  if (JS_IsException(f)) return f;
  JSValue meta = JS_GetImportMeta(ctx, JS_VALUE_GET_PTR(f)), at = JS_NewString(ctx, url);
  JS_DefinePropertyValueStr(ctx, meta, "resolve", JS_NewCFunctionData(ctx, js_meta_resolve, 1, 0, 1, &at), JS_PROP_C_W_E);
  JS_DefinePropertyValueStr(ctx, meta, "url", at, JS_PROP_C_W_E);
  JS_FreeValue(ctx, meta);
  return f;
}

static int js_eval(const char *code, size_t len, const char *filename, int module)
{
  if (!g_page.ctx) return -1;
  if (module) module_prefetch(filename, (const unsigned char *)code, len);
  js_arm();
  double t0 = lb_now_ms();
  char *own = module ? NULL : js_async_imports(code, len);
  JSValue v = module ? module_compile(g_page.ctx, code, len, filename)
                     : JS_Eval(g_page.ctx, own ? own : code, len, filename, JS_EVAL_TYPE_GLOBAL);
  free(own);
  if (module && !JS_IsException(v)) v = JS_EvalFunction(g_page.ctx, v);
  int ok = !JS_IsException(v);
  if (!ok) js_report(g_page.ctx, filename);
  JS_FreeValue(g_page.ctx, v);
  js_run_jobs();
  if (g_verbose) LB_LOG("js %.0fms %zuB %.80s\n", lb_now_ms() - t0, len, filename);
  return ok ? 0 : -1;
}

/* Fetch and run a classic script (or module) by URL. */
static int js_eval_url(const char *rel, int module)
{
  char *url = url_resolve(page_base(), rel);
  struct response r;
  int hit = cache_find(url), ok;
  if (module && g_page.ctx && hit >= 0 && g_page.cache[hit].data) {      /* the same instance an import of it gets */
    module_prefetch(url, g_page.cache[hit].data, g_page.cache[hit].len);
    js_arm();
    JSValue v = JS_LoadModule(g_page.ctx, url, url);
    js_run_jobs();
    ok = !JS_IsException(v) && JS_PromiseState(g_page.ctx, v) != JS_PROMISE_REJECTED;
    if (JS_IsException(v)) js_report(g_page.ctx, url);
    JS_FreeValue(g_page.ctx, v);
    LB_LOG("module script %s -> %d\n", url, ok);
    free(url);
    return ok ? 0 : -1;
  }
  if (hit >= 0) {
    memset(&r, 0, sizeof r);
    r.body = g_page.cache[hit].data ? (unsigned char *)lb_strndup((const char *)g_page.cache[hit].data, g_page.cache[hit].len) : NULL;
    r.length = g_page.cache[hit].len;
    ok = r.body != NULL;
  } else ok = lb_fetch(url, "GET", NULL, NULL, 0, &r) == 0 && r.status >= 200 && r.status < 300;
  LB_LOG("script %s -> %d\n", url, r.status);
  if (ok) ok = js_eval((const char *)r.body, r.length, r.url ? r.url : url, module) == 0;
  else fprintf(stderr, "[luna-browser] script %s failed: %d %s\n", url, r.status,
                 r.error ? r.error : "");
  response_free(&r);
  free(url);
  return ok ? 0 : -1;
}

static JSValue lb_eval_url(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  const char *u = JS_ToCString(ctx, argv[0]);
  if (!u) return JS_EXCEPTION;
  char *copy = lb_strdup(u);
  JS_FreeCString(ctx, u);
  int ok = js_eval_url(copy, argc > 1 && JS_ToBool(ctx, argv[1])) == 0;
  free(copy);
  return JS_NewBool(ctx, ok);
}

/* __lb.isCached(url[, good]): is the script/stylesheet already in the page cache (and was it there)? */
static JSValue lb_is_cached(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  (void)argc;
  const char *u = JS_ToCString(ctx, argv[0]);
  if (!u) return JS_EXCEPTION;
  char *abs = url_resolve(page_base(), u);
  JS_FreeCString(ctx, u);
  const int at = abs ? cache_find(abs) : -1;
  const int hit = at >= 0 && (argc < 2 || g_page.cache[at].data);
  free(abs);
  return JS_NewBool(ctx, hit);
}

/* __lb.cachedText(url): what the page cache holds of it, or null. */
static JSValue lb_cached_text(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  (void)argc;
  const char *u = JS_ToCString(ctx, argv[0]);
  if (!u) return JS_EXCEPTION;
  char *abs = url_resolve(page_base(), u);
  JS_FreeCString(ctx, u);
  const int hit = abs ? cache_find(abs) : -1;
  free(abs);
  return hit < 0 || !g_page.cache[hit].data ? JS_NULL : JS_NewStringLen(ctx, (const char *)g_page.cache[hit].data, g_page.cache[hit].len);
}

/* __lb.evalCode(source, url, module): run source fetched elsewhere, as script `url`. */
static JSValue lb_eval_code(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  size_t n = 0;
  const char *code = JS_ToCStringLen(ctx, &n, argv[0]);
  const char *u = JS_ToCString(ctx, argv[1]);
  if (!code || !u) {
    if (code) JS_FreeCString(ctx, code);
    if (u) JS_FreeCString(ctx, u);
    return JS_EXCEPTION;
  }
  char *src = lb_strndup(code, n);
  char *name = url_resolve(page_base(), u);
  JS_FreeCString(ctx, code);
  JS_FreeCString(ctx, u);
  const int module = argc > 2 && JS_ToBool(ctx, argv[2]), inlined = argc > 3 && JS_ToBool(ctx, argv[3]);
  int ok;
  if (src && name && module && !inlined) {
    if (cache_find(name) < 0) { cache_add(lb_strdup(name), (unsigned char *)src, n); src = NULL; }
    ok = js_eval_url(name, 1) == 0;
  } else ok = src && js_eval(src, n, name ? name : "script", module) == 0;
  free(src);
  free(name);
  return JS_NewBool(ctx, ok);
}

static JSValue lb_now(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  (void)argc;
  (void)argv;
  return JS_NewFloat64(ctx, lb_now_ms());
}

static JSValue lb_log(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  (void)argc;
  const char *level = JS_ToCString(ctx, argv[0]);
  const char *text = JS_ToCString(ctx, argv[1]);
  if (level && text) {
    fprintf(stderr, "[console.%s] %s\n", level, text);
    struct buf p = { 0 };
    buf_puts(&p, "{\"type\":");
    buf_json_str(&p, !strcmp(level, "warn") ? "warning" : level);
    buf_puts(&p, ",\"args\":[{\"type\":\"string\",\"value\":");
    buf_json_str(&p, text);
    buf_printf(&p, "}],\"executionContextId\":1,\"timestamp\":%.3f}", lb_now_ms());
    page_emit("Runtime.consoleAPICalled", p.p);
    free(p.p);
  }
  if (level) JS_FreeCString(ctx, level);
  if (text) JS_FreeCString(ctx, text);
  return JS_UNDEFINED;
}

static JSValue lb_base_url(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  return JS_NewString(ctx, page_base() ? page_base() : "about:blank");
}

static JSValue lb_url(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  (void)argc;
  (void)argv;
  return JS_NewString(ctx, g_page.url ? g_page.url : "about:blank");
}

static JSValue lb_navigate(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  (void)argc;
  const char *u = JS_ToCString(ctx, argv[0]);
  if (!u) return JS_EXCEPTION;
  const char *body = argc > 1 && JS_IsString(argv[1]) ? JS_ToCString(ctx, argv[1]) : NULL;
  if (argc > 1 && JS_IsString(argv[1]) && !body) {
    JS_FreeCString(ctx, u);
    return JS_EXCEPTION;
  }
  free(g_page.nav_body);
  g_page.nav_body = NULL;
  free(g_page.nav_url);
  g_page.nav_url = url_resolve(page_base(), u);
  g_page.nav_body = body ? lb_strdup(body) : NULL;
  g_page.nav_kind = argc > 2 && JS_ToBool(ctx, argv[2]) ? NAV_REPLACE : NAV_PUSH;
  if (body) JS_FreeCString(ctx, body);
  JS_FreeCString(ctx, u);
  return JS_UNDEFINED;
}

static JSValue lb_viewport(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  (void)argc;
  (void)argv;
  JSValue out = JS_NewArray(ctx);
  JS_SetPropertyUint32(ctx, out, 0, JS_NewInt32(ctx, g_page.w));
  JS_SetPropertyUint32(ctx, out, 1, JS_NewInt32(ctx, g_page.h));
  JS_SetPropertyUint32(ctx, out, 2, JS_NewFloat64(ctx, g_page.scale));
  return out;
}

/* localStorage persistence: one JSON file per origin in the profile. */
static char *storage_path(void)
{
  if (!g_page.profile || !g_page.url) return NULL;
  char *origin = url_origin(g_page.url);
  struct buf b = { 0 };
  buf_printf(&b, "%s/storage-", g_page.profile);
  for (const char *s = origin; *s; ++s)
    buf_printf(&b, isalnum((unsigned char)*s) || *s == '.' ? "%c" : "_", *s);
  buf_puts(&b, ".json");
  free(origin);
  return buf_take(&b);
}

static JSValue lb_storage(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  char *path = storage_path();
  JSValue r = JS_NULL;
  if (argc > 0 && JS_IsString(argv[0]) && path) {
    size_t n;
    const char *s = JS_ToCStringLen(ctx, &n, argv[0]);
    FILE *f = s ? fopen(path, "wb") : NULL;
    if (f) {
      fwrite(s, 1, n, f);
      fclose(f);
    }
    if (s) JS_FreeCString(ctx, s);
  } else if (path) {
    struct response resp;
    char *url = malloc(strlen(path) + 8);
    sprintf(url, "file://%s", path);
    if (lb_fetch(url, "GET", NULL, NULL, 0, &resp) == 0)
      r = JS_NewStringLen(ctx, (const char *)resp.body, resp.length);
    response_free(&resp);
    free(url);
  }
  free(path);
  return r;
}

static JSValue lb_cookie(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  if (!g_page.url) return JS_NewString(ctx, "");
  if (argc > 0 && JS_IsString(argv[0])) {
    const char *s = JS_ToCString(ctx, argv[0]);
    if (s) {
      cookie_set(g_page.url, s, 1);
      JS_FreeCString(ctx, s);
    }
  }
  char *c = cookie_header(g_page.url);
  JSValue r = JS_NewString(ctx, c);
  free(c);
  return r;
}

static JSValue lb_binding(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  (void)argc;
  const char *name = JS_ToCString(ctx, argv[0]);
  const char *payload = JS_ToCString(ctx, argv[1]);
  if (name && payload) {
    struct buf p = { 0 };
    buf_puts(&p, "{\"name\":");
    buf_json_str(&p, name);
    buf_puts(&p, ",\"payload\":");
    buf_json_str(&p, payload);
    buf_puts(&p, ",\"executionContextId\":1}");
    page_emit("Runtime.bindingCalled", p.p);
    free(p.p);
  }
  if (name) JS_FreeCString(ctx, name);
  if (payload) JS_FreeCString(ctx, payload);
  return JS_UNDEFINED;
}

static JSValue lb_redraw(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)ctx;
  (void)this_val;
  (void)argc;
  (void)argv;
  g_page.dirty = 1;
  return JS_UNDEFINED;
}

static JSValue lb_resolve(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  const char *base = argc > 1 && JS_IsString(argv[1]) ? JS_ToCString(ctx, argv[1]) : NULL;
  const char *rel = JS_ToCString(ctx, argv[0]);
  JSValue r = JS_NULL;
  if (rel) {
    struct url probe;
    const char *b = base ? base : page_base();
    /* An absolute reference, or a relative one against a valid base. */
    if (url_parse(rel, &probe) == 0 || (b && url_parse(b, &probe) == 0)) {
      char *s = url_resolve(url_parse(rel, &probe) == 0 ? NULL : b, rel);
      r = JS_NewString(ctx, s ? s : "");
      free(s);
    }
    url_free(&probe);
    JS_FreeCString(ctx, rel);
  }
  if (base) JS_FreeCString(ctx, base);
  return r;
}

static JSValue lb_random(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  (void)argc;
  uint32_t n = 0;
  JS_ToUint32(ctx, &n, argv[0]);
  if (n > 65536) n = 65536;
  unsigned char *b = malloc(n ? n : 1);
  if (!b) return JS_EXCEPTION;
  int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
  ssize_t got = fd >= 0 ? read(fd, b, n) : -1;
  if (fd >= 0) close(fd);
  if (got != (ssize_t)n) for (uint32_t i = 0; i < n; ++i) b[i] = (unsigned char)rand();
  JSValue r = JS_NewArrayBufferCopy(ctx, b, n);
  free(b);
  return r;
}

/* ---- asynchronous requests ---------------------------------------------
 * fetch() and XMLHttpRequest run on worker threads, as a browser's network
 * stack does, so a slow server never stalls timers, input or the embedder.
 * A finished request waits in g_done until the page's event loop takes it. */
struct pending_scripts;
struct modules_ahead;
struct http_job {
  int id;
  unsigned gen;                 /* the page it belongs to */
  char *method, *url, *headers, *body;
  size_t body_len;
  int binary;
  enum { HTTP_SCRIPT, HTTP_IMAGE, HTTP_NAVIGATION, HTTP_MODULE } kind;
  char *path;                   /* ... as the renderer named it */
  struct response r;
  struct pf_pool styles;
  struct pending_scripts *scripts;  /* fetched next to the styles */
  struct modules_ahead *modules;
  struct http_job *next;
};
static pthread_mutex_t g_done_lock = PTHREAD_MUTEX_INITIALIZER;
static struct http_job *g_done, *g_done_tail;
static int g_wake[2] = { -1, -1 };
static unsigned g_page_gen = 1;
static int g_jobs_out;
static unsigned g_navigation_id;
static int g_navigation_pending;
static struct http_job *g_navigation_ready;

struct script_tag {
  char *src, *code;
  int module, ordinal, async, defer;
};

/* Keep the parsed page interactive while external scripts download. The
 * page and worker hold independent references so navigation never joins an
 * obsolete fetch or applies its results to the next document. */
struct pending_scripts {
  struct pf_pool pool;
  struct script_tag *scripts;
  int count;
  double started, stage;
  atomic_int refs, done;
};
static void pending_scripts_release(struct pending_scripts *pending)
{
  if (atomic_fetch_sub(&pending->refs, 1) != 1) return;
  for (int i = 0; i < pending->count; ++i) {
    free(pending->scripts[i].src);
    free(pending->scripts[i].code);
  }
  free(pending->scripts);
  prefetch_free(&pending->pool);
  free(pending);
}

static void *pending_scripts_worker(void *arg)
{
  struct pending_scripts *pending = arg;
  prefetch_run(&pending->pool);
  atomic_store(&pending->done, 1);
  if (g_wake[1] >= 0) {
    ssize_t written = write(g_wake[1], "x", 1);
    (void)written;
  }
  pending_scripts_release(pending);
  return NULL;
}

/* The module scripts of a document and all they import, fetched while its styles
 * and classic scripts are: a graph costs its depth in round trips, and nothing
 * waits for it before the first module runs.  Names of an import map are left
 * to module_prefetch_all(). */
struct modules_ahead {
  struct pf_pool pool;
  pthread_mutex_t lock;
  pthread_cond_t more;
  int active;
  atomic_int refs, done;
};

static void modules_ahead_release(struct modules_ahead *m)
{
  if (!m || atomic_fetch_sub(&m->refs, 1) != 1) return;
  prefetch_free(&m->pool);
  pthread_cond_destroy(&m->more);
  pthread_mutex_destroy(&m->lock);
  free(m);
}

static void *modules_ahead_worker(void *arg)
{
  struct modules_ahead *m = arg;
  pthread_mutex_lock(&m->lock);
  for (;;) {
    if (m->pool.next >= m->pool.n) {
      if (!m->active) break;
      pthread_cond_wait(&m->more, &m->lock);
      continue;
    }
    struct pf_job *j = &m->pool.jobs[m->pool.next++];     /* the array never moves */
    m->active++;
    pthread_mutex_unlock(&m->lock);
    char **urls = NULL;
    int n = 0;
    lb_fetch(j->url, "GET", NULL, NULL, 0, &j->r);
    if (j->r.body && j->r.status >= 200 && j->r.status < 300)
      module_specs((const char *)j->r.body, j->r.length, j->url, module_relative, &urls, &n);
    pthread_mutex_lock(&m->lock);
    for (int i = 0; i < n; ++i) prefetch_add(&m->pool, urls[i], 0);
    free(urls);
    m->active--;
    pthread_cond_broadcast(&m->more);
  }
  if (!atomic_exchange(&m->done, 1) && g_wake[1] >= 0) {      /* an import() may wait for them */
    ssize_t written = write(g_wake[1], "x", 1);
    (void)written;
  }
  pthread_mutex_unlock(&m->lock);
  modules_ahead_release(m);
  return NULL;
}

static struct modules_ahead *modules_ahead_begin(const char *html, const char *base)
{
  struct pf_pool pool = prefetch_collect(html, base, PF_MODULES);
  struct modules_ahead *m = pool.n ? calloc(1, sizeof *m) : NULL;
  if (!m) {
    prefetch_free(&pool);
    return NULL;
  }
  m->pool = pool;
  pthread_mutex_init(&m->lock, NULL);
  pthread_cond_init(&m->more, NULL);
  atomic_init(&m->refs, 1);
  atomic_init(&m->done, 0);
  int started = 0;
  for (int i = 0; i < PF_THREADS; ++i) {
    pthread_t thread;
    atomic_fetch_add(&m->refs, 1);
    if (pthread_create(&thread, NULL, modules_ahead_worker, m) == 0) {
      pthread_detach(thread);
      started++;
    } else atomic_fetch_sub(&m->refs, 1);
  }
  if (started) return m;
  modules_ahead_release(m);
  return NULL;
}

static struct modules_ahead *g_modules_ahead;       /* of the page */

/* The modules are needed now. */
static void modules_ahead_join(void)
{
  struct modules_ahead *m = g_modules_ahead;
  if (!m) return;
  g_modules_ahead = NULL;
  double began = lb_now_ms();
  struct timespec ts = { 0, 1000000L };
  while (!atomic_load(&m->done)) nanosleep(&ts, NULL);
  pthread_mutex_lock(&m->lock);
  LB_LOG("modules ahead: %d, waited %.0fms\n", m->pool.n, lb_now_ms() - began);
  prefetch_apply(&m->pool);
  pthread_mutex_unlock(&m->lock);
  modules_ahead_release(m);
}

/* Starts fetching what the scripts of a document need; NULL when nothing does. */
static struct pending_scripts *pending_scripts_begin(const char *html, const char *base)
{
  struct pf_pool pool = prefetch_collect(html, base, PF_SCRIPTS);
  struct pending_scripts *pending = pool.n ? calloc(1, sizeof *pending) : NULL;
  pthread_t thread;
  if (pending) {
    pending->pool = pool;
    atomic_init(&pending->refs, 2);
    atomic_init(&pending->done, 0);
    if (pthread_create(&thread, NULL, pending_scripts_worker, pending) == 0) {
      pthread_detach(thread);
      return pending;
    }
    free(pending);
  }
  prefetch_free(&pool);
  return NULL;
}

static JSValue js_hook(const char *name, int argc, JSValueConst *argv);

static void http_complete(struct http_job *j)
{
  pthread_mutex_lock(&g_done_lock);
  if (g_done_tail) g_done_tail->next = j;
  else g_done = j;
  g_done_tail = j;
  pthread_mutex_unlock(&g_done_lock);
  if (g_wake[1] >= 0) {
    ssize_t w = write(g_wake[1], "x", 1);
    (void)w;
  }
}

static void *http_worker(void *arg)
{
  struct http_job *j = arg;
  t_fetch_navigation = j->kind == HTTP_NAVIGATION;
  t_fetch_raw = j->binary;
  lb_fetch(j->url, j->method, j->headers, (const unsigned char *)j->body, j->body_len, &j->r);
  t_fetch_navigation = 0;
  if (j->kind == HTTP_NAVIGATION && j->r.body && !j->r.error) {
    char *mime = header_get(j->r.headers, "content-type");
    if (!mime || strcasestr(mime, "html") ||
        (strncasecmp(mime, "text/", 5) && strncasecmp(mime, "image/", 6))) {
      const char *url = j->r.url ? j->r.url : j->url;
      char *base = document_base_url((const char *)j->r.body, url);
      j->styles = prefetch_collect((const char *)j->r.body, base ? base : url, PF_STYLES);
      j->scripts = pending_scripts_begin((const char *)j->r.body, base ? base : url);
      j->modules = modules_ahead_begin((const char *)j->r.body, base ? base : url);
      free(base);
      prefetch_run(&j->styles);
    }
    free(mime);
  }
  http_complete(j);
  return NULL;
}

static void http_job_free(struct http_job *j)
{
  free(j->method);
  free(j->url);
  free(j->headers);
  free(j->body);
  free(j->path);
  prefetch_free(&j->styles);
  if (j->scripts) pending_scripts_release(j->scripts);
  modules_ahead_release(j->modules);
  response_free(&j->r);
  free(j);
}

static int http_job_start(struct http_job *j)
{
  pthread_attr_t attr;
  if (pthread_attr_init(&attr) != 0) return 0;
  pthread_t thread;
  int started = pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED) == 0 &&
                pthread_create(&thread, &attr, http_worker, j) == 0;
  pthread_attr_destroy(&attr);
  if (started) g_jobs_out++;
  return started;
}

/* Pictures and fonts on their way.  One request serves everyone who asked:
 * the names the renderer knows the resource by, and the <img> elements. */
struct inflight {
  char *url;
  char **paths;
  int npaths, wanted;            /* wanted: tell the page when it is here */
};
static struct inflight *g_inflight;
static int g_ninflight;

static struct inflight *inflight_find(const char *url)
{
  for (int i = 0; i < g_ninflight; ++i) if (!strcmp(g_inflight[i].url, url)) return &g_inflight[i];
  return NULL;
}

static void inflight_path(struct inflight *f, const char *path)
{
  for (int i = 0; i < f->npaths; ++i) if (!strcmp(f->paths[i], path)) return;
  char **grown = realloc(f->paths, sizeof *grown * (size_t)(f->npaths + 1));
  if (!grown) return;
  f->paths = grown;
  if ((f->paths[f->npaths] = lb_strdup(path))) f->npaths++;
}

static void inflight_free(struct inflight *f)
{
  for (int i = 0; i < f->npaths; ++i) free(f->paths[i]);
  free(f->paths);
  free(f->url);
}

/* Takes the entry out; the caller frees it. */
static struct inflight inflight_take(const char *url)
{
  struct inflight none = { 0 }, *f = inflight_find(url);
  if (!f) return none;
  struct inflight out = *f;
  *f = g_inflight[--g_ninflight];
  return out;
}

/* Start fetching `abs` for the renderer.  Returns 0 when the resource is one
 * to read at once (not http, or style/script/font), else 1. */
static int resource_fetch_async(const char *abs, const char *path)
{
  if (strncmp(abs, "http://", 7) && strncmp(abs, "https://", 8)) return 0;
  if (!g_page.ctx || g_wake[1] < 0) return 0;
  const char *q = strpbrk(abs, "?#");
  size_t n = q ? (size_t)(q - abs) : strlen(abs);
  static const char *sync_ext[] = { ".css", ".js", ".mjs", ".json", ".html", NULL };
  for (int i = 0; sync_ext[i]; ++i) {
    size_t l = strlen(sync_ext[i]);
    if (n >= l && !strncasecmp(abs + n - l, sync_ext[i], l)) return 0;
  }
  struct inflight *f = inflight_find(abs);
  if (f) {
    inflight_path(f, path);
    return 1;
  }
  struct http_job *j = calloc(1, sizeof *j);
  if (!j) return 0;
  j->id = 0;
  j->kind = HTTP_IMAGE;
  j->gen = g_page_gen;
  j->method = lb_strdup("GET");
  j->url = lb_strdup(abs);
  j->path = lb_strdup(path);
  struct inflight *grown = realloc(g_inflight, sizeof *g_inflight * (size_t)(g_ninflight + 1));
  if (!grown) {
    http_job_free(j);
    return 0;
  }
  g_inflight = grown;
  f = &g_inflight[g_ninflight++];
  *f = (struct inflight) { .url = lb_strdup(abs) };
  inflight_path(f, path);
  if (!http_job_start(j)) {
    struct inflight gone = inflight_take(abs);
    inflight_free(&gone);
    http_job_free(j);
    return 0;
  }
  return 1;
}

/* __lb.imageFetch(url) -> the absolute URL __lb_image_done() will name, or
 * undefined when the page has to read this one itself. */
static JSValue lb_image_fetch(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  (void)argc;
  const char *u = JS_ToCString(ctx, argv[0]);
  if (!u) return JS_EXCEPTION;
  char *abs = url_resolve(page_base(), u);
  JSValue out = JS_UNDEFINED;
  if (abs && cache_find(abs) < 0 && resource_fetch_async(abs, u)) {
    struct inflight *f = inflight_find(abs);
    if (f) {
      f->wanted = 1;
      out = JS_NewString(ctx, abs);
    }
  }
  free(abs);
  JS_FreeCString(ctx, u);
  return out;
}

#ifndef LB_NO_ZLIB
struct zip {
  z_stream z;
  int pack, done;
};
static void zip_free(JSRuntime *rt, void *opaque, void *ptr)
{
  (void)rt;
  (void)opaque;
  struct zip *z = ptr;
  if (z->pack) deflateEnd(&z->z); else inflateEnd(&z->z);
  free(z);
}
#endif

/* __lb.zipOpen("gzip" | "deflate" | "deflate-raw", compress?) -> a stream's
 * state, in an ArrayBuffer so that it goes with its last reference */
static JSValue lb_zip_open(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  (void)argc;
#ifndef LB_NO_ZLIB
  const char *format = JS_ToCString(ctx, argv[0]);
  if (!format) return JS_EXCEPTION;
  const int bits = !strcmp(format, "gzip") ? 31 : !strcmp(format, "deflate") ? 15 : -15;
  JS_FreeCString(ctx, format);
  struct zip *z = calloc(1, sizeof *z);
  if (!z) return JS_ThrowOutOfMemory(ctx);
  z->pack = JS_ToBool(ctx, argv[1]);
  if ((z->pack ? deflateInit2(&z->z, Z_DEFAULT_COMPRESSION, Z_DEFLATED, bits, 8, Z_DEFAULT_STRATEGY) : inflateInit2(&z->z, bits)) != Z_OK) {
    free(z);
    return JS_ThrowOutOfMemory(ctx);
  }
  return JS_NewArrayBuffer(ctx, (uint8_t *)z, sizeof *z, zip_free, NULL, 0);
#else
  (void)argv;
  return JS_ThrowTypeError(ctx, "built without zlib");
#endif
}

/* __lb.zip(state, bytes, end?) -> what came out, null if the data is broken */
static JSValue lb_zip(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  (void)argc;
#ifndef LB_NO_ZLIB
  size_t size = 0, len = 0;
  struct zip *z = (struct zip *)JS_GetArrayBuffer(ctx, &size, argv[0]);
  if (!z) return JS_EXCEPTION;
  if (size != sizeof *z) return JS_ThrowTypeError(ctx, "not a stream");
  const char *text = JS_IsString(argv[1]) ? JS_ToCStringLen(ctx, &len, argv[1]) : NULL;
  const uint8_t *in = text ? (const uint8_t *)text : JS_GetArrayBuffer(ctx, &len, argv[1]);
  const int end = JS_ToBool(ctx, argv[2]);
  if (!in && len) return JS_EXCEPTION;
  struct buf out = { 0 };
  uint8_t part[16384];
  int ok = !(z->done && len);                    /* bytes after the end */
  z->z.next_in = (Bytef *)in;
  z->z.avail_in = (uInt)len;
  while (ok && !z->done) {
    z->z.next_out = part;
    z->z.avail_out = sizeof part;
    const int rc = z->pack ? deflate(&z->z, end ? Z_FINISH : Z_NO_FLUSH) : inflate(&z->z, Z_NO_FLUSH);
    buf_put(&out, part, sizeof part - z->z.avail_out);
    if (rc == Z_STREAM_END) z->done = 1, ok = !z->z.avail_in;
    else if (rc != Z_OK && rc != Z_BUF_ERROR) ok = 0;
    else if (z->z.avail_out) break;              /* wants more input */
  }
  if (end && !z->done) ok = 0;
  if (text) JS_FreeCString(ctx, text);
  JSValue v = ok ? JS_NewArrayBufferCopy(ctx, (const uint8_t *)(out.p ? out.p : ""), out.len) : JS_NULL;
  free(out.p);
  return v;
#else
  (void)argv;
  return JS_ThrowTypeError(ctx, "built without zlib");
#endif
}

/* __lb.httpAsync(method, url, headers, body, binary) -> request id */
static JSValue lb_http_async(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  static int seq;
  struct http_job *j = calloc(1, sizeof *j);
  if (!j) return JS_EXCEPTION;
  const char *method = JS_ToCString(ctx, argv[0]);
  const char *rel = JS_ToCString(ctx, argv[1]);
  const char *headers = argc > 2 && JS_IsString(argv[2]) ? JS_ToCString(ctx, argv[2]) : NULL;
  size_t body_len = 0;
  const char *body = argc > 3 && JS_IsString(argv[3]) ? JS_ToCStringLen(ctx, &body_len, argv[3]) : NULL;
  const uint8_t *bytes = argc > 3 && JS_IsObject(argv[3]) ? JS_GetArrayBuffer(ctx, &body_len, argv[3]) : NULL;
  j->id = ++seq;
  j->gen = g_page_gen;
  j->method = lb_strdup(method ? method : "GET");
  j->url = url_resolve(page_base(), rel ? rel : "");
  j->headers = headers ? lb_strdup(headers) : NULL;
  j->body = body ? lb_strndup(body, body_len) : bytes ? lb_strndup((const char *)bytes, body_len) : NULL;
  j->body_len = j->body ? body_len : 0;
  j->binary = argc > 4 && JS_ToBool(ctx, argv[4]);
  if (method) JS_FreeCString(ctx, method);
  if (rel) JS_FreeCString(ctx, rel);
  if (headers) JS_FreeCString(ctx, headers);
  if (body) JS_FreeCString(ctx, body);
  if (!http_job_start(j)) {
    j->r.error = lb_strdup("no thread");
    g_jobs_out++;
    http_complete(j);
  }
  return JS_NewInt32(ctx, j->id);
}

/* ES modules: specifiers resolve against the importing module's URL or the page's
 * import map; the source is fetched when first imported. */
struct imap_entry {
  char *spec, *url;
};
static struct imap_entry *g_imap;
static int g_nimap;

static void importmap_clear(void)
{
  for (int i = 0; i < g_nimap; ++i) {
    free(g_imap[i].spec);
    free(g_imap[i].url);
  }
  free(g_imap);
  g_imap = NULL;
  g_nimap = 0;
}

/* <script type="importmap">{"imports":{"name":"url", "prefix/":"url/"}}</script> */
static void importmap_add(const char *json)
{
  struct jv *root = json_parse(json);
  const struct jv *imports = jget(root, "imports");
  if (imports && imports->type == J_OBJ)
    for (const struct jv *k = imports->kid; k; k = k->next) {
      if (!k->key || k->type != J_STR) continue;
      struct imap_entry *g = realloc(g_imap, sizeof *g * (size_t)(g_nimap + 1));
      if (!g) break;
      g_imap = g;
      g_imap[g_nimap].spec = lb_strdup(k->key);
      g_imap[g_nimap].url = url_resolve(page_base(), k->str);
      g_nimap++;
    }
  jv_free(root);
}

static char *module_resolve(const char *base, const char *name)
{
  char *out = module_relative(base && strstr(base, "://") ? base : page_base(), name);
  for (int i = 0; i < g_nimap && !out; ++i)
    if (!strcmp(g_imap[i].spec, name)) out = lb_strdup(g_imap[i].url);
  for (int i = 0; i < g_nimap && !out; ++i) {
    size_t l = strlen(g_imap[i].spec);
    if (l && g_imap[i].spec[l - 1] == '/' && !strncmp(name, g_imap[i].spec, l)) {
      struct buf b = { 0 };
      buf_puts(&b, g_imap[i].url);
      buf_puts(&b, name + l);
      out = buf_take(&b);
    }
  }
  return out ? out : lb_strdup(name);
}

/* The modules whose imports have been looked for. */
static char **g_modscan;
static int g_nmodscan;

static int modscan_has(const char *url)
{
  for (int i = 0; i < g_nmodscan; ++i) if (!strcmp(g_modscan[i], url)) return 1;
  return 0;
}

static int modscan_seen(const char *url)
{
  if (modscan_has(url)) return 1;
  char **g = realloc(g_modscan, sizeof *g * (size_t)(g_nmodscan + 1));
  if (!g) return 1;
  g_modscan = g;
  g_modscan[g_nmodscan++] = lb_strdup(url);
  return 0;
}

static void modscan_clear(void)
{
  for (int i = 0; i < g_nmodscan; ++i) free(g_modscan[i]);
  free(g_modscan);
  g_modscan = NULL;
  g_nmodscan = 0;
}

/* import() of modules that are not here yet.  They and all they import are
 * fetched while the page goes on; the engine, whose loader has to answer at
 * once, is asked when they are in the cache. */
struct import_wait {
  int id, n, failed;
  char **urls;                   /* the graph as far as it is known */
  char *here;                    /* per URL: arrived, and its imports are in the list */
};
static struct import_wait *g_imports;
static int g_nimports;

static void import_free(struct import_wait *w)
{
  for (int i = 0; i < w->n; ++i) free(w->urls[i]);
  free(w->urls);
  free(w->here);
}

static void imports_clear(void)
{
  for (int i = 0; i < g_nimports; ++i) import_free(&g_imports[i]);
  free(g_imports);
  g_imports = NULL;
  g_nimports = 0;
}

static void imports_failed(const char *url)
{
  for (int i = 0; i < g_nimports; ++i)
    for (int k = 0; k < g_imports[i].n; ++k) if (!strcmp(g_imports[i].urls[k], url)) g_imports[i].failed = 1;
}

/* Takes url. */
static void import_add(struct import_wait *w, char *url)
{
  int known = !url;
  for (int i = 0; i < w->n && !known; ++i) known = !strcmp(w->urls[i], url);
  char **urls = known ? NULL : realloc(w->urls, sizeof *urls * (size_t)(w->n + 1));
  if (urls) w->urls = urls;
  char *here = urls ? realloc(w->here, (size_t)(w->n + 1)) : NULL;
  if (here) {
    w->here = here;
    here[w->n] = 0;
    urls[w->n++] = url;
  } else free(url);
}

static int import_request(const char *url)
{
  if (inflight_find(url)) return 1;
  struct http_job *j = calloc(1, sizeof *j);
  struct inflight *grown = j ? realloc(g_inflight, sizeof *g_inflight * (size_t)(g_ninflight + 1)) : NULL;
  if (grown) g_inflight = grown;
  if (!grown) {
    free(j);
    return 0;
  }
  j->kind = HTTP_MODULE;
  j->gen = g_page_gen;
  j->method = lb_strdup("GET");
  j->url = lb_strdup(url);
  g_inflight[g_ninflight++] = (struct inflight) { .url = lb_strdup(url) };
  if (http_job_start(j)) return 1;
  struct inflight gone = inflight_take(url);
  inflight_free(&gone);
  http_job_free(j);
  return 0;
}

/* Asks for what is missing; whether anything still is. */
static int import_waits(struct import_wait *w)
{
  if (w->failed) return 0;
  if (g_modules_ahead) {
    if (!atomic_load(&g_modules_ahead->done)) return 1;
    modules_ahead_join();
  }
  int waits = 0;
  for (int i = 0; i < w->n; ++i) {
    if (w->here[i]) continue;
    int hit = modscan_has(w->urls[i]) ? -1 : cache_find(w->urls[i]);
    if (hit < 0 && !modscan_has(w->urls[i])) {
      waits |= import_request(w->urls[i]);
      continue;
    }
    w->here[i] = 1;
    if (hit < 0 || !g_page.cache[hit].data) continue;
    char **next = NULL;
    int n = 0;
    module_specs((const char *)g_page.cache[hit].data, g_page.cache[hit].len, w->urls[i], module_resolve, &next, &n);
    for (int k = 0; k < n; ++k) import_add(w, next[k]);
    free(next);
  }
  return waits;
}

/* The imports whose modules have all come (or cannot) go on. */
static void imports_pump(void)
{
  for (int i = 0; i < g_nimports; ) {
    if (import_waits(&g_imports[i])) {
      i++;
      continue;
    }
    struct import_wait w = g_imports[i];
    memmove(&g_imports[i], &g_imports[i + 1], sizeof w * (size_t)(--g_nimports - i));
    JSValue args[2] = { JS_NewInt32(g_page.ctx, w.id), JS_NewBool(g_page.ctx, w.failed) };
    import_free(&w);
    JS_FreeValue(g_page.ctx, js_hook("__lb_import_ready", 2, args));
  }
}

/* Hands finished requests to the page (main thread). */
static int http_drain(void)
{
  if (g_wake[0] >= 0) {
    char tmp[64];
    while (read(g_wake[0], tmp, sizeof tmp) > 0) { }
  }
  pthread_mutex_lock(&g_done_lock);
  struct http_job *j = g_done;
  struct http_job *tail = g_done_tail;
  g_done = g_done_tail = NULL;
  pthread_mutex_unlock(&g_done_lock);
  double deadline = lb_now_ms() + 8.0;
  for (; j && lb_now_ms() < deadline; ) {
    struct http_job *next = j->next;
    if (g_jobs_out > 0) g_jobs_out--;
    LB_LOG("%s %s -> %d %s\n", j->method, j->url, j->r.status, j->r.error ? j->r.error : "");
    if (j->kind == HTTP_NAVIGATION) {
      if (j->gen == g_navigation_id) {
        g_navigation_ready = j;
        j->next = NULL;
        j = next;
        continue;
      }
    } else if (j->kind == HTTP_IMAGE) {
      if (j->gen == g_page_gen) {
        struct inflight f = inflight_take(j->url);
        int ok = j->r.body && j->r.length && j->r.status >= 200 && j->r.status < 300;
        char *abs = lb_strdup(j->url);
        if (ok) {
          cache_add(j->url, j->r.body, j->r.length);
          j->url = NULL;
          j->r.body = NULL;
        }
        else cache_add(lb_strdup(j->url), NULL, 0);          /* do not ask again */
        for (int i = 0; i < f.npaths; ++i) {
          luna_invalidate_texture(f.paths[i]);
          luna_web_font_arrived(f.paths[i]);
        }
        if (ok && abs) images_arrived(abs);
        g_page.dirty = 1;
        if (f.wanted && abs && g_page.ctx) {
          JSValue a = JS_NewString(g_page.ctx, abs);
          JS_FreeValue(g_page.ctx, js_hook("__lb_image_done", 1, &a));
        }
        inflight_free(&f);
        free(abs);
      }
    } else if (j->kind == HTTP_MODULE) {
      if (j->gen == g_page_gen) {
        struct inflight f = inflight_take(j->url);
        inflight_free(&f);
        if (j->r.body && j->r.status >= 200 && j->r.status < 300) {
          cache_add(j->url, j->r.body, j->r.length);
          j->url = NULL;
          j->r.body = NULL;
        } else imports_failed(j->url);
      }
    } else if (j->gen == g_page_gen && g_page.ctx) {
      JSContext *ctx = g_page.ctx;
      JSValue o = JS_NewObject(ctx);
      JS_SetPropertyStr(ctx, o, "status", JS_NewInt32(ctx, j->r.status));
      JS_SetPropertyStr(ctx, o, "url", JS_NewString(ctx, j->r.url ? j->r.url : j->url));
      JS_SetPropertyStr(ctx, o, "headers", JS_NewString(ctx, j->r.headers ? j->r.headers : ""));
      if (j->binary)
        JS_SetPropertyStr(ctx, o, "body", JS_NewArrayBufferCopy(ctx, j->r.body ? j->r.body : (const uint8_t *)"", j->r.length));
      else
        JS_SetPropertyStr(ctx, o, "body", JS_NewStringLen(ctx, j->r.body ? (const char *)j->r.body : "", j->r.length));
      if (j->r.error) JS_SetPropertyStr(ctx, o, "error", JS_NewString(ctx, j->r.error));
      JSValue a[2] = { JS_NewInt32(ctx, j->id), o };
      JS_FreeValue(ctx, js_hook("__lb_http_done", 2, a));
      JS_FreeValue(ctx, o);
    }
    http_job_free(j);
    j = next;
  }
  if (!j) return 0;
  /* Completions can trigger script and layout. Yield between them, keeping
   * their arrival order relative to work posted by the network threads. */
  pthread_mutex_lock(&g_done_lock);
  tail->next = g_done;
  g_done = j;
  if (!g_done_tail) g_done_tail = tail;
  pthread_mutex_unlock(&g_done_lock);
  return 1;
}

static int g_page_loading;
static int g_evaluate_depth;

static void emit_same_document(int replace)
{
  if (g_page_loading || g_navigation_pending) return;
  struct buf event = { 0 };
  buf_puts(&event, "{\"frameId\":\"" FRAME_ID "\",\"url\":");
  buf_json_str(&event, g_page.url);
  buf_puts(&event, replace ? ",\"navigationType\":\"historyApi\",\"replace\":true" :
           ",\"navigationType\":\"historyApi\"");
  hist_json(&event);
  buf_puts(&event, "}");
  page_emit("Page.navigatedWithinDocument", event.p);
  free(event.p);
}

/* setURL(url, replace, state): pushState and replaceState. */
static JSValue lb_set_url(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  const char *u = JS_ToCString(ctx, argv[0]);
  if (!u) return JS_EXCEPTION;
  const char *state = argc > 2 && JS_IsString(argv[2]) ? JS_ToCString(ctx, argv[2]) : NULL;
  const int replace = argc > 1 && JS_ToBool(ctx, argv[1]);
  const int moved = !g_page.url || strcmp(g_page.url, u) != 0;
  if (moved) hist_set(&g_page.url, u);
  struct hist_entry *e = g_hist.i < g_hist.n ? &g_hist.e[g_hist.i] : NULL;
  g_hist.pushed = 0;
  if (!replace || !e) {
    const unsigned doc = e ? e->doc : g_hist.doc;
    const int manual = e && e->manual;
    hist_leave();
    if ((e = hist_push(doc))) e->manual = manual;
  }
  if (e) {
    hist_set(&e->url, u);
    hist_set(&e->state, state);
  }
  if (moved || !replace) emit_same_document(replace);
  if (state) JS_FreeCString(ctx, state);
  JS_FreeCString(ctx, u);
  return JS_UNDEFINED;
}

/* history([manual]) -> [length, state as JSON or null, manual scroll restoration] */
static JSValue lb_history(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  struct hist_entry *e = g_hist.i < g_hist.n ? &g_hist.e[g_hist.i] : NULL;
  if (e && argc > 0 && !JS_IsUndefined(argv[0])) e->manual = JS_ToBool(ctx, argv[0]);
  JSValue out = JS_NewArray(ctx);
  JS_SetPropertyUint32(ctx, out, 0, JS_NewInt32(ctx, g_hist.n));
  JS_SetPropertyUint32(ctx, out, 1, e && e->state ? JS_NewString(ctx, e->state) : JS_NULL);
  JS_SetPropertyUint32(ctx, out, 2, JS_NewBool(ctx, e && e->manual));
  return out;
}

/* historyGo(delta) -> [the URL left, x, y] when the entry is of this document;
 * another document is loaded, and nothing returned. */
static JSValue lb_history_go(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  int32_t delta = 0;
  if (argc > 0) JS_ToInt32(ctx, &delta, argv[0]);
  const int64_t to = (int64_t)g_hist.i + delta;
  if (to < 0 || to >= g_hist.n || !g_hist.e[to].url) return JS_NULL;
  if (!delta || g_hist.e[to].doc != g_hist.e[g_hist.i].doc) {
    hist_set(&g_page.nav_url, g_hist.e[to].url);
    hist_set(&g_page.nav_body, NULL);
    g_page.nav_kind = NAV_GO;
    g_page.nav_to = (int)to;
    return JS_NULL;
  }
  hist_leave();
  JSValue out = JS_NewArray(ctx);
  JS_SetPropertyUint32(ctx, out, 0, JS_NewString(ctx, g_page.url ? g_page.url : ""));
  JS_SetPropertyUint32(ctx, out, 1, JS_NewFloat64(ctx, g_hist.e[to].x));
  JS_SetPropertyUint32(ctx, out, 2, JS_NewFloat64(ctx, g_hist.e[to].y));
  g_hist.i = (int)to;
  g_hist.pushed = 0;
  hist_set(&g_page.url, g_hist.e[to].url);
  emit_same_document(0);
  return out;
}

static JSValue lb_load_complete(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  g_page.ready = 2;
  if (!g_page_loading && !g_navigation_pending) {
    page_emit("Page.loadEventFired", "{}");
    page_emit("Page.frameStoppedLoading", "{}");
  }
  return JS_UNDEFINED;
}

#ifdef LB_ICU
static JSValue lb_segment_boundaries(JSContext *ctx, JSValueConst this_val,
                                     int argc, JSValueConst *argv)
{
  const char *locale = JS_ToCString(ctx, argv[0]);
  size_t len;
  const char *text = JS_ToCStringLen(ctx, &len, argv[1]);
  int32_t granularity;
  JSValue result = JS_EXCEPTION;
  UChar *utf16 = NULL;
  UBreakIterator *iter = NULL;
  if (!locale || !text || JS_ToInt32(ctx, &granularity, argv[2]) < 0) goto done;

  static const UBreakIteratorType types[] = { UBRK_CHARACTER, UBRK_WORD, UBRK_SENTENCE };
  if (granularity < 0 || granularity >= (int)(sizeof types / sizeof types[0])) {
    result = JS_ThrowRangeError(ctx, "Invalid segment granularity");
    goto done;
  }
  UErrorCode status = U_ZERO_ERROR;
  int32_t length = 0;
  if (len >= INT32_MAX) {
    result = JS_ThrowRangeError(ctx, "String is too long to segment");
    goto done;
  }
  utf16 = malloc((len + 1) * sizeof *utf16);
  if (!utf16) {
    result = JS_ThrowOutOfMemory(ctx);
    goto done;
  }
  u_strFromUTF8WithSub(utf16, (int32_t)len + 1, &length, text, (int32_t)len, 0xfffd, NULL, &status);
  iter = ubrk_open(types[granularity], *locale ? locale : NULL, utf16, length, &status);
  if (U_FAILURE(status)) {
    result = JS_ThrowRangeError(ctx, "Could not segment the string");
    goto done;
  }
  result = JS_NewArray(ctx);
  unsigned index = 0;
  for (int32_t end = ubrk_next(iter); end != UBRK_DONE; end = ubrk_next(iter)) {
    int word = granularity == 1 && ubrk_getRuleStatus(iter) >= UBRK_WORD_NONE_LIMIT;
    JS_SetPropertyUint32(ctx, result, index++, JS_NewInt32(ctx, end));
    JS_SetPropertyUint32(ctx, result, index++, JS_NewBool(ctx, word));
  }
done:
  if (iter) ubrk_close(iter);
  free(utf16);
  JS_FreeCString(ctx, text);
  JS_FreeCString(ctx, locale);
  return result;
}

static const char *date_part_name(int field)
{
  switch (field) {
  case UDAT_YEAR_FIELD: return "year";
  case UDAT_MONTH_FIELD:
  case UDAT_STANDALONE_MONTH_FIELD: return "month";
  case UDAT_DATE_FIELD: return "day";
  case UDAT_HOUR_OF_DAY0_FIELD:
  case UDAT_HOUR_OF_DAY1_FIELD:
  case UDAT_HOUR0_FIELD:
  case UDAT_HOUR1_FIELD: return "hour";
  case UDAT_MINUTE_FIELD: return "minute";
  case UDAT_SECOND_FIELD: return "second";
  case UDAT_AM_PM_FIELD: return "dayPeriod";
  case UDAT_DAY_OF_WEEK_FIELD:
  case UDAT_STANDALONE_DAY_FIELD:
  case UDAT_DOW_LOCAL_FIELD: return "weekday";
  case UDAT_ERA_FIELD: return "era";
  case UDAT_TIMEZONE_FIELD:
  case UDAT_TIMEZONE_GENERIC_FIELD:
  case UDAT_TIMEZONE_LOCALIZED_GMT_OFFSET_FIELD: return "timeZoneName";
  default: return "unknown";
  }
}

static void date_part_append(JSContext *ctx, JSValue parts, unsigned index,
                             const char *type, const UChar *text, int32_t length)
{
  char utf8[768];
  int32_t n = 0;
  UErrorCode status = U_ZERO_ERROR;
  u_strToUTF8(utf8, sizeof utf8, &n, text, length, &status);
  if (U_FAILURE(status)) return;
  JSValue part = JS_NewObject(ctx);
  JS_SetPropertyStr(ctx, part, "type", JS_NewString(ctx, type));
  JS_SetPropertyStr(ctx, part, "value", JS_NewStringLen(ctx, utf8, (size_t)n));
  JS_SetPropertyUint32(ctx, parts, index, part);
}

static JSValue lb_date_parts(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  double ms;
  if (JS_ToFloat64(ctx, &ms, argv[0]) < 0) return JS_EXCEPTION;
  if (!isfinite(ms) || fabs(ms) > 8640000000000000.0)
    return JS_ThrowRangeError(ctx, "Invalid time value");

  const char *tag = JS_ToCString(ctx, argv[1]);
  const char *zone = JS_ToCString(ctx, argv[2]);
  const char *spec = JS_ToCString(ctx, argv[3]);
  const char *hours = JS_ToCString(ctx, argv[4]);
  UErrorCode status = U_ZERO_ERROR;
  char locale[ULOC_FULLNAME_CAPACITY] = "";
  UChar timezone[128], skeleton[64], pattern[256], result[256];
  UDateTimePatternGenerator *generator = NULL;
  UDateFormat *formatter = NULL;
  UFieldPositionIterator *positions = NULL;
  int32_t zone_len = 0, spec_len = 0, parsed = 0, length = 0;
  JSValue parts = JS_UNDEFINED;
  if (!tag || !zone || !spec || !hours) {
    parts = JS_EXCEPTION;
    goto done;
  }
  if (*tag) {
    uloc_forLanguageTag(tag, locale, sizeof locale, &parsed, &status);
    if ((size_t)parsed != strlen(tag)) status = U_ILLEGAL_ARGUMENT_ERROR;
  } else {
    snprintf(locale, sizeof locale, "%s", uloc_getDefault());
  }
  if (*hours) uloc_setKeywordValue("hours", hours, locale, sizeof locale, &status);
  u_strFromUTF8(timezone, 128, &zone_len, zone, -1, &status);
  if (zone_len && U_SUCCESS(status)) {
    UChar canonical[128];
    UBool system_zone;
    ucal_getCanonicalTimeZoneID(timezone, zone_len, canonical, 128, &system_zone, &status);
    if (!system_zone && U_SUCCESS(status)) status = U_ILLEGAL_ARGUMENT_ERROR;
  }
  u_strFromUTF8(skeleton, 64, &spec_len, spec, -1, &status);
  if (U_FAILURE(status)) goto done;
  generator = udatpg_open(locale, &status);
  if (U_FAILURE(status)) goto done;
  int32_t pattern_len = udatpg_getBestPatternWithOptions(generator, skeleton, spec_len,
      UDATPG_MATCH_ALL_FIELDS_LENGTH, pattern, 256, &status);
  if (U_FAILURE(status) || pattern_len >= 256) goto done;
  formatter = udat_open(UDAT_PATTERN, UDAT_PATTERN, locale,
                        zone_len ? timezone : NULL, zone_len, pattern, pattern_len, &status);
  positions = ufieldpositer_open(&status);
  if (U_FAILURE(status)) goto done;
  length = udat_formatForFields(formatter, ms, result, 256, positions, &status);
  if (U_FAILURE(status) || length >= 256) goto done;
  parts = JS_NewArray(ctx);
  int32_t start, end, cursor = 0, field;
  unsigned index = 0;
  while ((field = ufieldpositer_next(positions, &start, &end)) >= 0) {
    if (start < cursor || end > length) continue;
    if (start > cursor) date_part_append(ctx, parts, index++, "literal", result + cursor, start - cursor);
    date_part_append(ctx, parts, index++, date_part_name(field), result + start, end - start);
    cursor = end;
  }
  if (cursor < length) date_part_append(ctx, parts, index, "literal", result + cursor, length - cursor);
done:
  if (positions) ufieldpositer_close(positions);
  if (formatter) udat_close(formatter);
  if (generator) udatpg_close(generator);
  JS_FreeCString(ctx, hours);
  JS_FreeCString(ctx, spec);
  JS_FreeCString(ctx, zone);
  JS_FreeCString(ctx, tag);
  return JS_IsUndefined(parts) ? JS_ThrowRangeError(ctx, "Invalid date format locale or time zone") : parts;
}
#endif

static JSValue lb_valid_css_rule(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  const char *text = JS_ToCString(ctx, argv[0]);
  if (!text) return JS_EXCEPTION;
  CSSStyleSheet *sheet = css_parse(text, 0);
  int valid = sheet && sheet->rule_count + sheet->at_rule_count == 1;
  if (sheet) css_free(sheet);
  JS_FreeCString(ctx, text);
  return JS_NewBool(ctx, valid);
}

/* ---- <video>, <audio> and MediaSource: lb_media.h plays, this passes on ---- */
struct media {
  int id;
  struct lbm *p;
  char key[24];                  /* the texture of its pictures */
  uint32_t uid;                  /* the <video> that shows it */
  int w, h;
  int controls;                  /* 1: its controls are drawn over the picture */
  double told, moved;            /* when the page last heard of it; when the pointer moved over it */
  struct lbm_state st;
};
static struct media *g_media;
static int g_nmedia, g_media_seq, g_mute;

static int media_fetch(const char *url, int64_t from, int64_t count, unsigned char **data, size_t *len, int64_t *at, int64_t *total)
{
  *at = 0;
  *total = -1;
  if (!strncasecmp(url, "data:", 5)) {
    const char *body = strchr(url, ',');
    if (!body) return 404;
    const char *b64 = strcasestr(url, ";base64");
    if (b64 && b64 < body) *data = base64_decode(body + 1, strlen(body + 1), len);
    else {
      *data = (unsigned char *)percent_decode(body + 1, strlen(body + 1));
      *len = *data ? strlen((char *)*data) : 0;
    }
    return *data ? 200 : 404;
  }
  char range[96];
  snprintf(range, sizeof range, "Range: bytes=%lld-%lld\r\n", (long long)from, (long long)(from + count - 1));
  struct response r;
  t_fetch_raw = 1;
  t_fetch_limit = (size_t)256 << 20;
  const int rc = lb_fetch(url, "GET", range, NULL, 0, &r);
  t_fetch_raw = 0;
  t_fetch_limit = 0;
  int status = rc == 0 && !r.error ? r.status ? r.status : 200 : 0;
  *len = 0;
  *data = NULL;
  if (status == 206) {
    char *cr = header_get(r.headers, "content-range");
    long long a = 0, b = 0, t = -1;
    if (!cr || sscanf(cr, "bytes %lld-%lld/%lld", &a, &b, &t) < 2 || a < 0) status = 502;
    *at = a;
    *total = t;
    free(cr);
  }
  if (status == 200 || status == 206) {
    *data = r.body;
    *len = r.length;
    r.body = NULL;
  }
  LB_LOG("media %d %.80s from %lld: %zu bytes of %lld\n", status, url, (long long)from, *len, (long long)*total);
  response_free(&r);
  return status;
}

static void media_wake(void)
{
  if (g_wake[1] >= 0) {
    ssize_t w = write(g_wake[1], "m", 1);
    (void)w;
  }
}

static struct media *media_find(JSContext *ctx, JSValueConst v)
{
  int32_t id = 0;
  JS_ToInt32(ctx, &id, v);
  for (int i = 0; i < g_nmedia; ++i) if (g_media[i].id == id) return &g_media[i];
  return NULL;
}

static void media_drop(struct media *m)
{
  lbm_close(m->p);
  const int i = m->uid ? luna_dom_find(m->uid) : -1;
  if (i >= 0) luna_set_picture(i, NULL);
  luna_invalidate_texture(m->key);
  *m = g_media[--g_nmedia];
}

/* __lb.mediaOpen(url | null) -> the player's number, 0 when there is none. */
static JSValue lb_media_open(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  (void)argc;
  static int ready;
  if (!ready) {
    static const struct lbm_host host = { media_fetch, media_wake };
    lbm_init(&host);
    ready = 1;
  }
  char *abs = NULL;
  if (JS_IsString(argv[0])) {
    const char *u = JS_ToCString(ctx, argv[0]);
    abs = u ? url_resolve(page_base(), u) : NULL;
    if (u) JS_FreeCString(ctx, u);
    if (!abs) return JS_NewInt32(ctx, 0);
  }
  struct media *grown = realloc(g_media, sizeof *grown * (size_t)(g_nmedia + 1));
  if (grown) g_media = grown;
  struct lbm *p = grown ? lbm_open(abs) : NULL;
  free(abs);
  if (!p) return JS_NewInt32(ctx, 0);
  struct media *m = &g_media[g_nmedia++];
  *m = (struct media) { .id = ++g_media_seq, .p = p };
  snprintf(m->key, sizeof m->key, "lb-media:%d", m->id);
  return JS_NewInt32(ctx, m->id);
}

static JSValue lb_media_close(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  (void)argc;
  struct media *m = media_find(ctx, argv[0]);
  if (m) media_drop(m);
  return JS_UNDEFINED;
}

/* __lb.mediaShow(id, uid, controls): the element that shows the pictures. */
static JSValue lb_media_show(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  (void)argc;
  struct media *m = media_find(ctx, argv[0]);
  uint32_t uid = 0;
  JS_ToUint32(ctx, &uid, argv[1]);
  if (!m) return JS_UNDEFINED;
  m->controls = JS_ToBool(ctx, argv[2]);
  if (m->uid == uid) return JS_UNDEFINED;
  int i = m->uid ? luna_dom_find(m->uid) : -1;
  if (i >= 0) luna_set_picture(i, NULL);
  m->uid = uid;
  i = uid && m->w ? luna_dom_find(uid) : -1;
  if (i >= 0) luna_set_picture(i, m->key);
  g_page.dirty = 1;
  return JS_UNDEFINED;
}

/* __lb.mediaDo(id, what, value, value2) */
static JSValue lb_media_do(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  struct media *m = media_find(ctx, argv[0]);
  int32_t what = 0;
  double a = 0, b = 0;
  JS_ToInt32(ctx, &what, argv[1]);
  if (argc > 2) JS_ToFloat64(ctx, &a, argv[2]);
  if (argc > 3) JS_ToFloat64(ctx, &b, argv[3]);
  if (!m) return JS_UNDEFINED;
  switch (what) {
  case 0: lbm_play(m->p, a != 0); break;
  case 1: lbm_seek(m->p, a); break;
  case 2: lbm_set(m->p, a, b); break;
  case 3: return JS_NewFloat64(ctx, lbm_time(m->p));
  case 4: lbm_set_duration(m->p, a); break;
  case 5: lbm_end_of_stream(m->p, a != 0); break;
  case 6: lbm_sb_reset(m->p, (int)a); break;
  case 7: lbm_sb_drop(m->p, (int)a); break;
  case 8: return JS_NewFloat64(ctx, (double)lbm_sb_bytes(m->p, (int)a));
  }
  m->told = 0;
  media_wake();
  return JS_UNDEFINED;
}

/* __lb.mediaRanges(id, source buffer or -1) -> [start, end, ...] */
static JSValue lb_media_ranges(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  (void)argc;
  JSValue out = JS_NewArray(ctx);
  struct media *m = media_find(ctx, argv[0]);
  int32_t sb = -1;
  JS_ToInt32(ctx, &sb, argv[1]);
  double r[64];
  const int n = m ? lbm_buffered(m->p, sb, r, 32) : 0;
  for (int i = 0; i < n * 2; ++i) JS_SetPropertyUint32(ctx, out, (uint32_t)i, JS_NewFloat64(ctx, r[i]));
  return out;
}

/* __lb.mediaSupports(type, for MediaSource) -> 0 no, 1 maybe, 2 probably */
static JSValue lb_media_supports(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  (void)argc;
  const char *s = JS_ToCString(ctx, argv[0]);
  if (!s) return JS_EXCEPTION;
  const int k = lbm_supports(s, JS_ToBool(ctx, argv[1]));
  JS_FreeCString(ctx, s);
  return JS_NewInt32(ctx, k);
}

static JSValue lb_media_sb(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  (void)argc;
  struct media *m = media_find(ctx, argv[0]);
  const char *s = JS_ToCString(ctx, argv[1]);
  if (!s) return JS_EXCEPTION;
  const int k = m ? lbm_sb_add(m->p, s) : -1;
  JS_FreeCString(ctx, s);
  return JS_NewInt32(ctx, k);
}

/* __lb.mediaAppend(id, sb, buffer, offset, length, timestampOffset, windowStart, windowEnd, sequence) -> understood */
static JSValue lb_media_append(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  if (argc < 9) return JS_UNDEFINED;
  struct media *m = media_find(ctx, argv[0]);
  int32_t sb = -1;
  uint32_t off = 0, len = 0;
  size_t size = 0;
  struct lbm_append o = { 0 };
  const uint8_t *b = JS_GetArrayBuffer(ctx, &size, argv[2]);
  if (!b && size) return JS_EXCEPTION;
  JS_ToInt32(ctx, &sb, argv[1]);
  JS_ToUint32(ctx, &off, argv[3]);
  JS_ToUint32(ctx, &len, argv[4]);
  JS_ToFloat64(ctx, &o.offset, argv[5]);
  JS_ToFloat64(ctx, &o.from, argv[6]);
  JS_ToFloat64(ctx, &o.to, argv[7]);
  o.sequence = JS_ToBool(ctx, argv[8]);
  if (!m || (size_t)off + len > size) return JS_NewBool(ctx, 0);
  m->told = 0;
  const int ok = !len || lbm_append(m->p, sb, b + off, len, &o);
  media_wake();
  return JS_NewBool(ctx, ok);
}

static JSValue lb_media_remove(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  (void)argc;
  struct media *m = media_find(ctx, argv[0]);
  int32_t sb = -1;
  double a = 0, b = 0;
  JS_ToInt32(ctx, &sb, argv[1]);
  JS_ToFloat64(ctx, &a, argv[2]);
  JS_ToFloat64(ctx, &b, argv[3]);
  if (m) lbm_sb_remove(m->p, sb, a, b);
  return JS_UNDEFINED;
}

/* A filled rectangle, y from the top, blended over rows that go bottom-up. */
static void media_box(unsigned char *px, int w, int h, int x0, int y0, int x1, int y1, unsigned rgb, int alpha)
{
  if (x0 < 0) x0 = 0;
  if (y0 < 0) y0 = 0;
  if (x1 > w) x1 = w;
  if (y1 > h) y1 = h;
  for (int y = y0; y < y1; ++y)
    for (int x = x0; x < x1; ++x) {
      unsigned char *p = px + ((size_t)(h - 1 - y) * (size_t)w + (size_t)x) * 4;
      for (int c = 0; c < 3; ++c) p[c] = (unsigned char)((p[c] * (255 - alpha) + (int)(rgb >> (16 - 8 * c) & 255) * alpha) / 255);
      p[3] = (unsigned char)(p[3] + (255 - p[3]) * alpha / 255);
    }
}

/* Play or pause, and how far it is: the controls of <video controls>. */
static void media_controls(unsigned char *px, int w, int h, const struct lbm_state *st)
{
  const int u = (h < w ? h : w) / 24 > 2 ? (h < w ? h : w) / 24 : 2, y = h - 2 * u;
  media_box(px, w, h, 0, h - 5 * u, w, h, 0, 110);
  const double part = st->duration > 0 ? st->time / st->duration : 0;
  const int from = 5 * u, to = w - 2 * u, at = from + (int)((to - from) * (part < 1 ? part : 1));
  media_box(px, w, h, from, y - u / 2, to, y, 0xffffff, 90);
  media_box(px, w, h, from, y - u / 2, at, y, 0xffffff, 240);
  if (st->playing && !st->ended) {
    media_box(px, w, h, 3 * u / 2, h - 7 * u / 2, 9 * u / 4, h - u, 0xffffff, 240);
    media_box(px, w, h, 3 * u, h - 7 * u / 2, 15 * u / 4, h - u, 0xffffff, 240);
  } else {
    for (int i = 0; i < 5 * u / 2; ++i) {
      const int half = i < 5 * u / 4 ? i : 5 * u / 2 - i;
      media_box(px, w, h, 3 * u / 2, h - 7 * u / 2 + i, 3 * u / 2 + half * 2, h - 7 * u / 2 + i + 1, 0xffffff, 240);
    }
    const int r = 2 * u;
    media_box(px, w, h, w / 2 - 2 * r, h / 2 - r, w / 2 + 2 * r, h / 2 + r, 0, 130);
    for (int i = 0; i < 5 * r / 4; ++i) {
      const int half = i < 5 * r / 8 ? i : 5 * r / 4 - i;
      media_box(px, w, h, w / 2 - r / 2, h / 2 - 5 * r / 8 + i, w / 2 - r / 2 + half * 2, h / 2 - 5 * r / 8 + i + 1, 0xffffff, 240);
    }
  }
}

/* The picture as it is shown.  Returns whether there is one. */
static void media_picture(struct media *m, const unsigned char *px, int w, int h)
{
  const int bar = m->controls && (!m->st.playing || m->st.ended || lb_now_ms() - m->moved < 2500);
  unsigned char *copy = NULL;
  if (bar && (copy = malloc((size_t)w * (size_t)h * 4))) {
    memcpy(copy, px, (size_t)w * (size_t)h * 4);
    media_controls(copy, w, h, &m->st);
    px = copy;
  }
  const int i = m->uid ? luna_dom_find(m->uid) : -1;
  luna_update_texture_rgba(m->key, w, h, px);
  if (i >= 0 && (w != m->w || h != m->h)) {
    luna_set_picture(i, m->key);
    luna_update_element_style(i);                   /* sizes the box after the picture */
  }
  m->w = w;
  m->h = h;
  free(copy);
  g_page.dirty = 1;
}

/* Shows the pictures that are due and tells the page what changed.  Returns
 * the milliseconds until the next picture, -1: none. */
static double media_pump(void)
{
  double next = -1;
  for (int k = 0; k < g_nmedia; ++k) {
    struct media *m = &g_media[k];
    const struct lbm_state was = m->st;
    const double wait = lbm_tick(m->p, &m->st), now = lb_now_ms();
    const struct lbm_state *st = &m->st;
    if (wait >= 0 && (next < 0 || wait < next)) next = wait;
    int w = 0, h = 0;
    const unsigned char *px = lbm_frame(m->p, &w, &h);
    if (!px && m->controls && (st->playing != was.playing || st->ended != was.ended)) px = lbm_shown(m->p, &w, &h);
    if (px) media_picture(m, px, w, h);
    const int changed = st->ready != was.ready || st->error != was.error || st->ended != was.ended || st->seeking != was.seeking ||
                        st->stalled != was.stalled || st->duration != was.duration || st->width != was.width || st->height != was.height;
    if (!changed && m->told && now - m->told < (st->playing ? 250 : 1000)) continue;
    m->told = now;
    JSContext *ctx = g_page.ctx;
    const double v[] = { m->id, st->ready, st->error, st->ended, st->seeking, st->stalled, st->time, st->duration, st->width,
                         st->height, st->has_video, st->has_audio, st->frames, st->dropped, st->idle };
    JSValue args[sizeof v / sizeof v[0]];
    for (size_t i = 0; i < sizeof v / sizeof v[0]; ++i) args[i] = JS_NewFloat64(ctx, v[i]);
    const int id = m->id;
    JS_FreeValue(ctx, js_hook("__lb_media", (int)(sizeof v / sizeof v[0]), args));
    if (k >= g_nmedia || g_media[k].id != id) --k;  /* a handler closed it: another took its place */
  }
  return next;
}

static void media_clear(void)
{
  while (g_nmedia) media_drop(&g_media[0]);
}

static const JSCFunctionListEntry lb_funcs[] = {
  JS_CFUNC_DEF("mediaOpen", 1, lb_media_open),
  JS_CFUNC_DEF("mediaClose", 1, lb_media_close),
  JS_CFUNC_DEF("mediaShow", 3, lb_media_show),
  JS_CFUNC_DEF("mediaDo", 4, lb_media_do),
  JS_CFUNC_DEF("mediaRanges", 2, lb_media_ranges),
  JS_CFUNC_DEF("mediaSupports", 2, lb_media_supports),
  JS_CFUNC_DEF("mediaSourceBuffer", 2, lb_media_sb),
  JS_CFUNC_DEF("mediaAppend", 9, lb_media_append),
  JS_CFUNC_DEF("mediaRemove", 4, lb_media_remove),
#ifdef LB_ICU
  JS_CFUNC_DEF("dateParts", 5, lb_date_parts),
  JS_CFUNC_DEF("segmentBoundaries", 3, lb_segment_boundaries),
#endif
  JS_CFUNC_DEF("body", 0, lb_body),
  JS_CFUNC_DEF("attachShadow", 1, lb_attach_shadow),
  JS_CFUNC_DEF("scopeRoot", 1, lb_scope_root),
  JS_CFUNC_DEF("slotOf", 1, lb_slot_of),
  JS_CFUNC_DEF("slotted", 1, lb_slotted),
  JS_CFUNC_DEF("slotChanges", 0, lb_slot_changes),
  JS_CFUNC_DEF("special", 1, lb_special),
  JS_CFUNC_DEF("shadowCSS", 3, lb_shadow_css),
  JS_CFUNC_DEF("shadowCSSDrop", 2, lb_shadow_css_drop),
  JS_CFUNC_DEF("validCSSRule", 1, lb_valid_css_rule),
  JS_CFUNC_DEF("byId", 1, lb_by_id),
  JS_CFUNC_DEF("query", 3, lb_query),
  JS_CFUNC_DEF("matches", 2, lb_matches),
  JS_CFUNC_DEF("create", 2, lb_create),
  JS_CFUNC_DEF("createText", 1, lb_create_text),
  JS_CFUNC_DEF("createComment", 1, lb_create_comment),
  JS_CFUNC_DEF("hit", 2, lb_hit),
  JS_CFUNC_DEF("charset", 1, lb_charset),
  JS_CFUNC_DEF("quirks", 0, lb_quirks),
  JS_CFUNC_DEF("decodeText", 4, lb_decode_text),
  JS_CFUNC_DEF("utf8", 5, lb_utf8),
  JS_CFUNC_DEF("insert", 3, lb_insert),
  JS_CFUNC_DEF("remove", 1, lb_remove),
  JS_CFUNC_DEF("setChecked", 2, lb_set_checked),
  JS_CFUNC_DEF("setState", 3, lb_set_state),
  JS_CFUNC_DEF("computed", 2, lb_computed),
  JS_CFUNC_DEF("mediaMatches", 1, lb_media_matches),
  JS_CFUNC_DEF("timeZone", 0, lb_time_zone),
  JS_CFUNC_DEF("imageSize", 2, lb_image_size),
  JS_CFUNC_DEF("cachePut", 2, lb_cache_put),
  JS_CFUNC_DEF("imageFetch", 1, lb_image_fetch),
  JS_CFUNC_DEF("selection", 0, lb_selection),
  JS_CFUNC_DEF("parent", 1, lb_parent),
  JS_CFUNC_DEF("children", 1, lb_children),
  JS_CFUNC_DEF("tag", 1, lb_tag),
  JS_CFUNC_DEF("connected", 1, lb_connected),
  JS_CFUNC_DEF("gcRoot", 1, lb_gc_root),
  JS_CFUNC_DEF("gcPoint", 0, lb_gc_point),
  JS_CFUNC_DEF("getAttr", 2, lb_get_attr),
  JS_CFUNC_DEF("setAttr", 3, lb_set_attr),
  JS_CFUNC_DEF("removeAttr", 2, lb_remove_attr),
  JS_CFUNC_DEF("attrNames", 1, lb_attr_names),
  JS_CFUNC_DEF("svgTag", 1, lb_svg_tag),
  JS_CFUNC_DEF("text", 1, lb_text),
  JS_CFUNC_DEF("setText", 2, lb_set_text),
  JS_CFUNC_DEF("html", 2, lb_html),
  JS_CFUNC_DEF("setHTML", 2, lb_set_html),
  JS_CFUNC_DEF("rect", 1, lb_rect),
  JS_CFUNC_DEF("textRects", 3, lb_text_rects),
  JS_CFUNC_DEF("digest", 2, lb_digest),
  JS_CFUNC_DEF("value", 2, lb_value),
  JS_CFUNC_DEF("focus", 1, lb_focus),
  JS_CFUNC_DEF("scroll", 3, lb_scroll),
  JS_CFUNC_DEF("extent", 1, lb_extent),
  JS_CFUNC_DEF("cssSupports", 1, lb_css_supports),
  JS_CFUNC_DEF("passes", 0, lb_passes),
  JS_CFUNC_DEF("scrolled", 0, lb_scrolled),
  JS_CFUNC_DEF("boxSize", 1, lb_box_size),
  JS_CFUNC_DEF("sight", 4, lb_sight),
  JS_CFUNC_DEF("documentScroll", 2, lb_document_scroll),
  JS_CFUNC_DEF("offset", 1, lb_offset),
  JS_CFUNC_DEF("title", 1, lb_title),
  JS_CFUNC_DEF("css", 1, lb_css),
  JS_CFUNC_DEF("cssDrop", 2, lb_css_drop),
  JS_CFUNC_DEF("cssOf", 1, lb_css_of),
  JS_CFUNC_DEF("cssOrder", 1, lb_css_order),
  JS_CFUNC_DEF("http", 5, lb_http),
  JS_CFUNC_DEF("httpAsync", 5, lb_http_async),
  JS_CFUNC_DEF("zipOpen", 2, lb_zip_open),
  JS_CFUNC_DEF("zip", 3, lb_zip),
  JS_CFUNC_DEF("evalURL", 2, lb_eval_url),
  JS_CFUNC_DEF("evalCode", 3, lb_eval_code),
  JS_CFUNC_DEF("isCached", 1, lb_is_cached),
  JS_CFUNC_DEF("cachedText", 1, lb_cached_text),
  JS_CFUNC_DEF("now", 0, lb_now),
  JS_CFUNC_DEF("log", 2, lb_log),
  JS_CFUNC_DEF("url", 0, lb_url),
  JS_CFUNC_DEF("baseURL", 0, lb_base_url),
  JS_CFUNC_DEF("navigate", 1, lb_navigate),
  JS_CFUNC_DEF("history", 1, lb_history),
  JS_CFUNC_DEF("historyGo", 1, lb_history_go),
  JS_CFUNC_DEF("viewport", 0, lb_viewport),
  JS_CFUNC_DEF("storage", 1, lb_storage),
  JS_CFUNC_DEF("cookie", 1, lb_cookie),
  JS_CFUNC_DEF("binding", 2, lb_binding),
  JS_CFUNC_DEF("redraw", 0, lb_redraw),
  JS_CFUNC_DEF("resolve", 2, lb_resolve),
  JS_CFUNC_DEF("random", 1, lb_random),
  JS_CFUNC_DEF("setURL", 2, lb_set_url),
  JS_CFUNC_DEF("loadComplete", 0, lb_load_complete),
};

/* Calls a prelude hook: globalThis[name](args...).  Returns the result
 * (caller frees) or JS_UNDEFINED.  Jobs that are due stay queued. */
static JSValue js_hook_alone(const char *name, int argc, JSValueConst *argv)
{
  if (!g_page.ctx) return JS_UNDEFINED;
  JSValue global = JS_GetGlobalObject(g_page.ctx);
  JSValue fn = JS_GetPropertyStr(g_page.ctx, global, name);
  JSValue r = JS_UNDEFINED;
  if (JS_IsFunction(g_page.ctx, fn)) {
    js_arm();
    r = JS_Call(g_page.ctx, fn, global, argc, argv);
    if (JS_IsException(r)) {
      js_report(g_page.ctx, name);
      r = JS_UNDEFINED;
    }
  }
  JS_FreeValue(g_page.ctx, fn);
  JS_FreeValue(g_page.ctx, global);
  return r;
}

static JSValue js_hook(const char *name, int argc, JSValueConst *argv)
{
  JSValue r = js_hook_alone(name, argc, argv);
  if (g_page.ctx) js_run_jobs();
  return r;
}

/* ── The scripts' heap ──
 * QuickJS keeps small values in arenas of 4 KB and asks for larger ones one by
 * one, both by the ten thousand while a page loads.  Blocks up to 4 KB are cut
 * from slabs and used again; the system's malloc() is slow at that, and so is
 * asking it for a block's size. */
typedef union JshHead { size_t size; union JshHead *next; char align[16]; } JshHead;
enum { JSH_STEP = 256, JSH_BINS = 16, JSH_SLAB = 128 << 10 };
static JshHead *g_jsh_free[JSH_BINS + 1], *g_jsh_slabs;

/* 1..JSH_BINS for blocks of that many steps, 0 for the system's. */
static size_t jsh_bin(size_t size)
{
#if defined(__SANITIZE_ADDRESS__)
  return 0;
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
  return 0;
#endif
#endif
  return size && size <= JSH_STEP * JSH_BINS ? (size + JSH_STEP - 1) / JSH_STEP : 0;
}

static JshHead *jsh_take(size_t size)
{
  const size_t bin = jsh_bin(size);
  if (!bin) return size > SIZE_MAX - sizeof(JshHead) ? NULL : malloc(sizeof(JshHead) + size);
  if (!g_jsh_free[bin]) {
    const size_t step = 1 + bin * JSH_STEP / sizeof(JshHead), n = JSH_SLAB / sizeof(JshHead) / step;
    JshHead *slab = malloc((1 + step * n) * sizeof *slab);
    if (!slab) return NULL;
    slab->next = g_jsh_slabs;
    g_jsh_slabs = slab;
    for (size_t k = n; k-- > 0; ) {
      JshHead *b = slab + 1 + k * step;
      b->next = g_jsh_free[bin];
      g_jsh_free[bin] = b;
    }
  }
  JshHead *b = g_jsh_free[bin];
  g_jsh_free[bin] = b->next;
  return b;
}

static void jsh_give(JshHead *b)
{
  const size_t bin = jsh_bin(b->size);
  if (!bin) { free(b); return; }
  b->next = g_jsh_free[bin];
  g_jsh_free[bin] = b;
}

static void *jsh_malloc(JSMallocState *s, size_t size)
{
  if (size > s->malloc_limit || s->malloc_size > s->malloc_limit - size) return NULL;
  JshHead *b = jsh_take(size);
  if (!b) return NULL;
  b->size = size;
  s->malloc_count++;
  s->malloc_size += size;
  return b + 1;
}

static void jsh_free(JSMallocState *s, void *ptr)
{
  if (!ptr) return;
  JshHead *b = (JshHead *)ptr - 1;
  s->malloc_count--;
  s->malloc_size -= b->size;
  jsh_give(b);
}

static void *jsh_realloc(JSMallocState *s, void *ptr, size_t size)
{
  if (!ptr) return size ? jsh_malloc(s, size) : NULL;
  if (!size) { jsh_free(s, ptr); return NULL; }
  JshHead *b = (JshHead *)ptr - 1;
  const size_t old = b->size;
  if (size > old && (size - old > s->malloc_limit || s->malloc_size > s->malloc_limit - (size - old))) return NULL;
  JshHead *to;
  if (jsh_bin(old) || jsh_bin(size)) {
    if (jsh_bin(old) == jsh_bin(size)) to = b;
    else if (!(to = jsh_take(size))) return NULL;
    if (to != b) { memcpy(to + 1, b + 1, old < size ? old : size); jsh_give(b); }
  } else if (size > SIZE_MAX - sizeof *b || !(to = realloc(b, sizeof *b + size))) return NULL;
  to->size = size;
  s->malloc_size += size - old;
  return to + 1;
}

static size_t jsh_size(const void *ptr) { return ((const JshHead *)ptr - 1)->size; }

/* Only once the runtime is gone. */
static void jsh_release(void)
{
  while (g_jsh_slabs) { JshHead *next = g_jsh_slabs->next; free(g_jsh_slabs); g_jsh_slabs = next; }
  memset(g_jsh_free, 0, sizeof g_jsh_free);
}

static const JSMallocFunctions g_js_heap = { jsh_malloc, jsh_free, jsh_realloc, jsh_size };

static void js_close(void)
{
  if (g_page.ctx) JS_FreeContext(g_page.ctx);
  if (g_page.rt) { JS_FreeRuntime(g_page.rt); jsh_release(); }
  g_page.ctx = NULL;
  g_page.rt = NULL;
}

/* "Uncaught (in promise)", as a browser console reports it. */
static void js_rejection(JSContext *ctx, JSValueConst promise, JSValueConst reason,
                         JS_BOOL is_handled, void *opaque)
{
  (void)opaque;
  JSValue global = JS_GetGlobalObject(ctx), hook = JS_GetPropertyStr(ctx, global, "__lb_rejected");
  if (JS_IsFunction(ctx, hook)) {
    JSValueConst args[] = { promise, reason, is_handled ? JS_TRUE : JS_FALSE };
    JSValue r = JS_Call(ctx, hook, JS_UNDEFINED, 3, args);
    if (JS_IsException(r)) JS_FreeValue(ctx, JS_GetException(ctx));
    JS_FreeValue(ctx, r);
  }
  JS_FreeValue(ctx, hook);
  JS_FreeValue(ctx, global);
  if (is_handled) return;
  const char *msg = JS_ToCString(ctx, reason);
  JSValue stack = JS_IsObject(reason) ? JS_GetPropertyStr(ctx, reason, "stack") : JS_UNDEFINED;
  const char *st = JS_IsString(stack) ? JS_ToCString(ctx, stack) : NULL;
  fprintf(stderr, "[luna-browser] uncaught (in promise): %s\n%s", msg ? msg : "?", st ? st : "");
  if (msg) JS_FreeCString(ctx, msg);
  if (st) JS_FreeCString(ctx, st);
  JS_FreeValue(ctx, stack);
}

static char *lb_mod_normalize(JSContext *ctx, const char *base, const char *name, void *opaque)
{
  (void)opaque;
  char *out = module_resolve(base, name);
  char *r = js_strdup(ctx, out ? out : name);
  free(out);
  return r;
}

/* A module's static imports are found in its source and fetched together, level
 * by level, into the page cache: a graph of dozens of modules costs its depth in
 * round trips, not its size.
 * This fetches the modules in queue (taken over) and all they import. */
static void module_fetch_graph(char **queue, int nq)
{
  while (nq > 0) {
    struct pf_job *jobs = calloc((size_t)nq, sizeof *jobs);
    if (!jobs) {
      for (int i = 0; i < nq; ++i) free(queue[i]);
      free(queue);
      return;  /* the module loader can still fetch imports on demand */
    }
    int nj = 0;
    for (int i = 0; i < nq; ++i) {
      if (cache_find(queue[i]) >= 0) { /* known: still walk its imports below */ }
      else {
        int duplicate = 0;
        for (int j = 0; j < nj; ++j) if (!strcmp(jobs[j].url, queue[i])) {
            duplicate = 1;
            break;
          }
        if (!duplicate) {
          jobs[nj].url = lb_strdup(queue[i]);
          if (jobs[nj].url) nj++;
        }
      }
    }
    /* A slow import must not stop the next batch of otherwise ready work.
     * Refill each worker from the queue as soon as its request finishes. */
    struct pf_pool pool = { jobs, nj, 0 };
    pthread_t th[PF_THREADS];
    int started = 0;
    for (int i = 1; i < nj && i < PF_THREADS; ++i)
      if (pthread_create(&th[started], NULL, pf_worker, &pool) == 0) started++;
    pf_worker(&pool);
    for (int i = 0; i < started; ++i) pthread_join(th[i], NULL);
    for (int i = 0; i < nj; ++i) {
      if (jobs[i].r.body && jobs[i].r.status >= 200 && jobs[i].r.status < 300) {
        cache_add(jobs[i].url, jobs[i].r.body, jobs[i].r.length);
        jobs[i].url = NULL;
        jobs[i].r.body = NULL;
      } else {
        cache_add(jobs[i].url, NULL, 0);
        jobs[i].url = NULL;
      }
      free(jobs[i].url);
      response_free(&jobs[i].r);
    }
    free(jobs);
    char **next = NULL;
    int nn = 0;
    for (int i = 0; i < nq; ++i) {
      int hit = modscan_seen(queue[i]) ? -1 : cache_find(queue[i]);
      if (hit >= 0 && g_page.cache[hit].data)
        module_specs((const char *)g_page.cache[hit].data, g_page.cache[hit].len, queue[i], module_resolve, &next, &nn);
      free(queue[i]);
    }
    free(queue);
    queue = next;
    nq = nn;
  }
  free(queue);
}

static void module_prefetch(const char *root_url, const unsigned char *root_src, size_t root_len)
{
  char **queue = NULL;
  int nq = 0;
  if (modscan_seen(root_url)) return;
  module_specs((const char *)root_src, root_len, root_url, module_resolve, &queue, &nq);
  LB_LOG("module imports of %s: %d\n", root_url, nq);
  module_fetch_graph(queue, nq);
}

/* The imports of all module scripts of a document at once: one after another,
 * dozens of small modules would each wait for the network. */
static void module_prefetch_all(const struct script_tag *scripts, int n)
{
  modules_ahead_join();
  char **queue = NULL;
  int nq = 0;
  for (int i = 0; i < n; ++i) {
    if (!scripts[i].module || scripts[i].async) continue;
    if (!scripts[i].src) {
      if (scripts[i].code) module_specs(scripts[i].code, strlen(scripts[i].code), page_base(), module_resolve, &queue, &nq);
      continue;
    }
    char *abs = url_resolve(page_base(), scripts[i].src);
    int hit = abs ? cache_find(abs) : -1;
    if (hit >= 0 && g_page.cache[hit].data && !modscan_seen(abs))
      module_specs((const char *)g_page.cache[hit].data, g_page.cache[hit].len, abs, module_resolve, &queue, &nq);
    free(abs);
  }
  module_fetch_graph(queue, nq);
}

static JSModuleDef *lb_mod_load(JSContext *ctx, const char *name, void *opaque)
{
  (void)opaque;
  if (!strstr(name, "://") && strncmp(name, "data:", 5)) {
    JS_ThrowTypeError(ctx, "Failed to resolve module specifier '%s'", name);
    return NULL;
  }
  struct response r;
  int hit = cache_find(name), ok;
  if (hit < 0 && g_modules_ahead) {
    modules_ahead_join();
    hit = cache_find(name);
  }
  if (hit >= 0) {
    memset(&r, 0, sizeof r);
    r.body = g_page.cache[hit].data ? (unsigned char *)lb_strndup((const char *)g_page.cache[hit].data, g_page.cache[hit].len) : NULL;
    r.length = g_page.cache[hit].len;
    ok = r.body != NULL;
  } else ok = lb_fetch(name, "GET", NULL, NULL, 0, &r) == 0 && r.status >= 200 && r.status < 300;
  LB_LOG("module %s -> %d\n", name, r.status);
  JSModuleDef *m = NULL;
  if (ok) module_prefetch(name, r.body, r.length);
  if (!ok) JS_ThrowTypeError(ctx, "Failed to fetch dynamically imported module: %s (%d %s)", name, r.status, r.error ? r.error : "");
  else {
    JSValue f = module_compile(ctx, (const char *)r.body, r.length, name);
    if (!JS_IsException(f)) m = JS_VALUE_GET_PTR(f);
    JS_FreeValue(ctx, f);
  }
  response_free(&r);
  return m;
}

/* What import(name) is compiled to: see js_async_imports(). */
static JSValue lb_import(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  (void)this_val;
  static int seq;
  JSAtom from = JS_GetScriptOrModuleName(ctx, 1);
  const char *base = from == JS_ATOM_NULL ? NULL : JS_AtomToCString(ctx, from);
  JS_FreeAtom(ctx, from);
  const char *name = JS_ToCString(ctx, argc ? argv[0] : JS_UNDEFINED);
  char *url = name ? module_resolve(base, name) : NULL;
  if (base) JS_FreeCString(ctx, base);
  if (name) JS_FreeCString(ctx, name);
  if (!url) return JS_EXCEPTION;
  JSValue args[2] = { JS_NewString(ctx, url), JS_NewInt32(ctx, 0) };
  struct import_wait w = { 0 };
  if (!strncmp(url, "http", 4) && g_wake[1] >= 0) import_add(&w, url);
  else free(url);
  if (w.n && import_waits(&w)) {
    struct import_wait *grown = realloc(g_imports, sizeof w * (size_t)(g_nimports + 1));
    if (grown) {
      g_imports = grown;
      w.id = ++seq;
      args[1] = JS_NewInt32(ctx, w.id);
      g_imports[g_nimports++] = w;
      memset(&w, 0, sizeof w);
    }
  }
  import_free(&w);
  JSValue promise = js_hook_alone("__lb_import", 2, args);
  JS_FreeValue(ctx, args[0]);
  return promise;
}

static JSValue js_window_get(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
  return JS_GetGlobalObject(ctx);
}

static int js_open(void)
{
  js_close();
  g_page.rt = JS_NewRuntime2(&g_js_heap, NULL);
  if (!g_page.rt) return -1;
  JS_SetMaxStackSize(g_page.rt, 4u << 20);
  JS_SetInterruptHandler(g_page.rt, js_interrupt, NULL);
  JS_SetModuleLoaderFunc(g_page.rt, lb_mod_normalize, lb_mod_load, NULL);
  importmap_clear();
  modscan_clear();
  JS_SetHostPromiseRejectionTracker(g_page.rt, js_rejection, NULL);
  g_page.ctx = JS_NewContext(g_page.rt);
  if (!g_page.ctx) return -1;
  JSValue global = JS_GetGlobalObject(g_page.ctx);
  JSAtom window = JS_NewAtom(g_page.ctx, "window");
  JS_DefinePropertyGetSet(g_page.ctx, global, window,
                          JS_NewCFunction(g_page.ctx, js_window_get, "get window", 0),
                          JS_UNDEFINED, JS_PROP_ENUMERABLE);
  JS_FreeAtom(g_page.ctx, window);
  JSValue lb = JS_NewObject(g_page.ctx);
  JS_SetPropertyFunctionList(g_page.ctx, lb, lb_funcs, (int)(sizeof lb_funcs / sizeof lb_funcs[0]));
  JS_SetPropertyStr(g_page.ctx, lb, "userAgent", JS_NewString(g_page.ctx, g_user_agent));
  JS_SetPropertyStr(g_page.ctx, lb, "verbose", JS_NewBool(g_page.ctx, g_verbose));
  JS_SetPropertyStr(g_page.ctx, global, "__lb", lb);
  JS_DefinePropertyValueStr(g_page.ctx, global, "__lbim", JS_NewCFunction(g_page.ctx, lb_import, "import", 1), 0);
  JS_FreeValue(g_page.ctx, global);
  if (js_eval(lb_prelude, sizeof lb_prelude - 1, "luna-browser.js", 0) != 0) return -1;
  if (!atomic_load(&g_network_online)) {
    const char *code = "Object.defineProperty(navigator,'onLine',{value:false,configurable:true});";
    if (js_eval(code, strlen(code), "network", 0) != 0) return -1;
  }
  for (int i = 0; i < g_page.nbindings; ++i) {
    JSValue a = JS_NewString(g_page.ctx, g_page.bindings[i]);
    JS_FreeValue(g_page.ctx, js_hook("__lb_add_binding", 1, &a));
    JS_FreeValue(g_page.ctx, a);
  }
  return 0;
}

/* ======================================================================== *
 * Loading a document
 * ======================================================================== */


/* Collect executable scripts; classic, deferred and async execution differ. */
static int scan_scripts(const char *html, struct script_tag **out)
{
  int n = 0, ordinal = 0;
  *out = NULL;
  for (const char *p = html; (p = strchr(p, '<')) != NULL; ) {
    if (!strncmp(p, "<!--", 4)) {
      const char *e = strstr(p, "-->");
      p = e ? e + 3 : p + strlen(p);
      continue;
    }
    const char *raw_tags[] = {"style", "title", "textarea", "iframe", "noscript"};
    int skipped = 0;
    for (size_t k = 0; k < sizeof(raw_tags) / sizeof(raw_tags[0]); ++k) {
      size_t len = strlen(raw_tags[k]);
      if (strncasecmp(p + 1, raw_tags[k], len) ||
          (p[len + 1] != '>' && !isspace((unsigned char)p[len + 1]))) continue;
      char closing[32];
      snprintf(closing, sizeof closing, "</%s", raw_tags[k]);
      const char *e = strcasestr(p + len + 1, closing);
      while (e && e[len + 2] != '>' && !isspace((unsigned char)e[len + 2])) e = strcasestr(e + 2, closing);
      p = e ? e + len + 2 : p + strlen(p);
      skipped = 1;
      break;
    }
    if (skipped) continue;
    if (strncasecmp(p, "<script", 7) || (p[7] != '>' && !isspace((unsigned char)p[7]))) {
      p++;
      continue;
    }
    const char *gt = tag_end(p + 1);
    if (!*gt) break;
    const char *close = strcasestr(gt + 1, "</script");
    while (close && close[8] != '>' && !isspace((unsigned char)close[8]))
      close = strcasestr(close + 2, "</script");
    const char *end = close ? close : gt + 1 + strlen(gt + 1);
    struct script_tag t = { 0 };
    t.ordinal = ordinal++;
    char type[64] = "";
    const size_t src_cap = (size_t)(gt - p) + 1;          /* a data: URL has any length */
    char *src = calloc(src_cap, 1);
    if (!src) break;
    tag_attr(p + 1, gt, "type", type, sizeof type);
    tag_attr(p + 1, gt, "src", src, src_cap);
    t.async = src[0] && tag_attr(p + 1, gt, "async", NULL, 0);
    t.defer = src[0] && tag_attr(p + 1, gt, "defer", NULL, 0);
    if (!strcasecmp(type, "importmap")) {            /* before any module runs */
      free(src);
      char *map = lb_strndup(gt + 1, (size_t)(end - gt - 1));
      if (map) {
        importmap_add(map);
        free(map);
      }
      p = close ? close + 8 : end;
      continue;
    }
    int js = !type[0] || !strcasecmp(type, "text/javascript") ||
             !strcasecmp(type, "application/javascript") || !strcasecmp(type, "module") ||
             !strcasecmp(type, "text/ecmascript") || !strcasecmp(type, "application/x-javascript");
    if (js) {
      t.module = !strcasecmp(type, "module");
      if (src[0]) {
        decode_html_entities(src);
        t.src = lb_strdup(src);
      } else t.code = lb_strndup(gt + 1, (size_t)(end - gt - 1));
      struct script_tag *g = realloc(*out, sizeof *g * (size_t)(n + 1));
      if (g) {
        *out = g;
        (*out)[n++] = t;
      }
      else {
        free(t.src);
        free(t.code);
      }
    }
    free(src);
    p = close ? close + 8 : end;
  }
  return n;
}

/* The part of the HTML UA stylesheet luna-ui does not build in. */
static const char lb_ua_css[] =
  "head,link,meta,script,style,template,noscript,input[type=hidden],[hidden]{display:none}shadow-root,slot{display:contents}"
  "input,textarea,select{border:1px solid #767676;border-radius:2px;padding:1px 2px;"
  "background:#ffffff;color:#000000;font-size:13.33px;text-align:start}"
  "button{border:1px solid #767676;border-radius:3px;padding:1px 6px;background:#efefef;"
  "color:#000000;font-size:13.33px}"
  "input[type=submit],input[type=button],input[type=reset]{text-align:center}"
  "select{cursor:pointer}optgroup{font-weight:bold}optgroup:before{content:attr(label)}option{padding:0 2px;font-weight:normal;white-space:nowrap}"
  "a[href]{color:#0000ee;text-decoration:underline;cursor:pointer}"
  "b,strong,th,h4,h5,h6{font-weight:bold}"
  "i,em,cite,var,dfn{font-style:italic}"
  "u,ins{text-decoration:underline}s,strike,del{text-decoration:line-through}"
  "h1{font-size:2em}h2{font-size:1.5em}h3{font-size:1.17em}"      /* their margins: luna-ui */
  "h4{margin:1.33em 0}h5{font-size:.83em;margin:1.67em 0}h6{font-size:.67em;margin:2.33em 0}"
  "ul,ol{margin:16px 0;padding-left:40px}"
  "dl{margin:16px 0}dd{margin-left:40px}figure,blockquote{margin:16px 40px}pre{white-space:pre;margin:1em 0}"
  "address{font-style:italic}mark{background:#ffff00;color:#000000}"
  "fieldset{border:2px groove #c0c0c0;margin:0 2px;padding:.35em .75em .625em}"
  "code,kbd,samp,pre,tt{font-family:monospace}"
  "small,sub,sup{font-size:smaller}"
  "hr{border-top:1px solid #9a9a9a;margin:8px 0}"
  "table{border-spacing:2px}"
  "ul ul,ul ol,ol ul,ol ol,dl ul,dl ol{margin-top:0;margin-bottom:0}details:not([open])>:not(summary){display:none!important}summary{cursor:pointer}"
  "dialog:not([open]),[popover]:not(:popover-open){display:none}"
  "dialog{position:absolute;left:0;right:0;width:fit-content;height:fit-content;margin:auto;"
  "border:2px solid #000000;padding:16px;background:#ffffff;color:#000000}"
  "[popover]{position:fixed;top:0;right:0;bottom:0;left:0;width:fit-content;height:fit-content;margin:auto;"
  "border:2px solid #000000;padding:4px;overflow:auto;background:#ffffff;color:#000000}"
  "dialog:modal{position:fixed;top:0;bottom:0;overflow:auto;max-width:calc(100% - 38px);max-height:calc(100% - 38px)}"
  "dialog:modal,:popover-open{z-index:2147483000}";

/* Where the body of a document without a <body> tag starts: after what can
 * only be in the head. */
static const char *html_head_end(const char *p)
{
  static const char *const head[] = { "html", "head", "/head", "meta", "link", "base", "title", "style", "script", "noscript", "template", NULL };
  for (;;) {
    const char *q = p + strspn(p, " \t\r\n\f");
    if (*q != '<') return p;
    if (!strncmp(q, "<!--", 4)) {
      const char *e = strstr(q, "-->");
      if (!e) return p;
      p = e + 3;
      continue;
    }
    size_t n = 1;
    if (q[1] == '/') n++;
    while (isalnum((unsigned char)q[n])) n++;
    int k = 0;
    while (head[k] && (strlen(head[k]) != n - 1 || strncasecmp(q + 1, head[k], n - 1))) k++;
    if (!head[k] && q[1] != '!') return p;
    const char *e = strchr(q, '>');
    if (!e) return p;
    if (k >= 6 && head[k]) {
      char close[16];
      snprintf(close, sizeof close, "</%s", head[k]);
      const char *c = strcasestr(e, close);
      e = c ? strchr(c, '>') : NULL;
      if (!e) return p;
    }
    p = e + 1;
  }
}

/* The first <name ...> tag from p on, skipping comments, or NULL. */
static const char *html_tag_at(const char *p, const char *name)
{
  const size_t n = strlen(name);
  while ((p = strchr(p, '<'))) {
    if (!strncmp(p, "<!--", 4)) {
      const char *e = strstr(p, "-->");
      if (!e) return NULL;
      p = e + 3;
    } else if (!strncasecmp(p + 1, name, n) && strchr(" \t\r\n\f/>", p[n + 1])) return p;
    else ++p;
  }
  return NULL;
}

/* A document always has a head and a body, whether or not it names them:
 * the text with their tags put in, or NULL when they are there. */
static char *html_with_parts(const char *html)
{
  const int body = html_tag_at(html, "body") != NULL || html_tag_at(html, "frameset") != NULL;
  const char *rest = html_head_end(html), *at = html;
  int head = 0;
  for (const char *p = html; p < rest && (p = strchr(p, '<')) && p < rest && !head; ++p)
    head = !strncasecmp(p, "<head", 5) && strchr(" \t\r\n\f/>", p[5]);
  if (body && head) return NULL;
  struct buf b = { 0 };
  if (!head) {
    for (;;) {                                /* after the doctype, comments and <html> */
      const char *q = at + strspn(at, " \t\r\n\f"), *e = NULL;
      if (!strncmp(q, "<!--", 4)) e = (e = strstr(q, "-->")) ? e + 2 : NULL;
      else if (!strncmp(q, "<!", 2) || (!strncasecmp(q, "<html", 5) && strchr(" \t\r\n\f>", q[5]))) e = strchr(q, '>');
      if (!e || e >= rest) break;
      at = e + 1;
    }
    buf_put(&b, html, (size_t)(at - html));
    buf_puts(&b, "<head>");
  }
  buf_put(&b, at, (size_t)(rest - at));
  if (!head) buf_puts(&b, "</head>");
  if (!body) buf_puts(&b, "<body>");
  buf_puts(&b, rest);
  if (!body) buf_puts(&b, "</body>");
  return b.p;
}

static struct pending_scripts *g_pending_scripts;
static int cast_active(void);

/* The parser's scripts, in turn: the immediate ones, then the deferred. */
static struct parser_run {
  struct script_tag *scripts;
  int n, pass, i;
  double total, stage;
} g_parser_run;

static void parser_run_drop(void)
{
  struct parser_run *run = &g_parser_run;
  for (int i = 0; i < run->n; ++i) {
    free(run->scripts[i].src);
    free(run->scripts[i].code);
  }
  free(run->scripts);
  memset(run, 0, sizeof *run);
}

static void page_teardown(void)
{
  if (g_pending_scripts) {
    pending_scripts_release(g_pending_scripts);
    g_pending_scripts = NULL;
  }
  parser_run_drop();
  imports_clear();
  modules_ahead_release(g_modules_ahead);
  g_modules_ahead = NULL;
  media_clear();
  free(g_page.base_url);
  g_page.base_url = NULL;
  g_page_gen++;              /* requests still in flight belong to the old page */
  for (int i = 0; i < g_ninflight; ++i) inflight_free(&g_inflight[i]);
  g_ninflight = 0;
  js_close();
  luna_reset_document();
  luna_reset_css();
  for (int i = 0; i < g_page.ncache; ++i) {
    free(g_page.cache[i].url);
    free(g_page.cache[i].data);
  }
  free(g_page.cache);
  g_page.cache = NULL;
  g_page.ncache = 0;
  g_page.nev = 0;
  g_page.pressed = 0;
  g_page.ready = 0;
}

static double page_pump(void);
static int cast_pump(void);

static void ready_state(int stage)
{
  if (stage < 2) g_page.ready = stage;
  JSValue a = JS_NewInt32(g_page.ctx, stage);
  JS_FreeValue(g_page.ctx, js_hook("__lb_ready", 1, &a));
}

static void run_parser_scripts(struct script_tag *scripts, int n, double total, double stage)
{
  parser_run_drop();
  g_parser_run = (struct parser_run) { scripts, n, 0, 0, total, stage };
  JS_FreeValue(g_page.ctx, js_hook("__lb_parser_scripts", 0, NULL));
}

/* Runs them for about `slice` ms (0: to the end).  Returns whether some are
 * left: a page with a window is drawn and can be scrolled in between. */
static int parser_run_step(double slice)
{
  struct parser_run *run = &g_parser_run;
  const double began = lb_now_ms(), total = run->total;
  double stage = run->stage;
  struct script_tag *scripts = run->scripts;
  for (; run->pass < 2; run->pass++, run->i = 0) while (run->i < run->n) {
      if (slice > 0 && lb_now_ms() - began >= slice) {
        JSValue none = JS_NewInt32(g_page.ctx, -1);
        JS_FreeValue(g_page.ctx, js_hook("__lb_current_script", 1, &none));
        return 1;
      }
      const int i = run->i++;
      if (run->pass == 1 && i == 0) module_prefetch_all(scripts, run->n);
      int deferred = !scripts[i].async && (scripts[i].defer || scripts[i].module);
      if (deferred != run->pass) continue;
      JSValue index = JS_NewInt32(g_page.ctx, scripts[i].module ? -1 : scripts[i].ordinal);
      if (scripts[i].async) {
        JSValue args[3] = { JS_NewInt32(g_page.ctx, scripts[i].ordinal),
                            JS_NewString(g_page.ctx, scripts[i].src), JS_NewBool(g_page.ctx, scripts[i].module)
                          };
        JS_FreeValue(g_page.ctx, js_hook("__lb_async_script", 3, args));
        for (int k = 0; k < 3; ++k) JS_FreeValue(g_page.ctx, args[k]);
      } else {
        JS_FreeValue(g_page.ctx, js_hook("__lb_current_script", 1, &index));
        if (scripts[i].src) js_eval_url(scripts[i].src, scripts[i].module);
        else if (scripts[i].code) js_eval(scripts[i].code, strlen(scripts[i].code), g_page.url, scripts[i].module);
      }
      JS_FreeValue(g_page.ctx, index);
      free(scripts[i].src);
      free(scripts[i].code);
      scripts[i].src = scripts[i].code = NULL;
    }
  JSValue no_script = JS_NewInt32(g_page.ctx, -1);
  JS_FreeValue(g_page.ctx, js_hook("__lb_current_script", 1, &no_script));
  JS_FreeValue(g_page.ctx, no_script);
  parser_run_drop();
  ready_state(1);
  LB_LOG("load scripts %.0fms\n", lb_now_ms() - stage);
  stage = lb_now_ms();
  page_emit("Page.domContentEventFired", NULL);
  /* A browser paints a frame (animation callbacks, zero-delay timers) before the
   * load event, which waits for subresources.  Scripts such as Bing's bot check
   * schedule work for that frame and expect `load` to come after it. */
  for (int frame = 0; frame < 2; ++frame) {
    page_pump();
    struct timespec ts = { 0, 20 * 1000000L };
    nanosleep(&ts, NULL);
  }
  ready_state(2);
  g_page.dirty = 1;
  g_page_loading--;
  LB_LOG("load events %.0fms, total %.0fms\n", lb_now_ms() - stage, lb_now_ms() - total);
  return 0;
}

/* The fetches are done: their results go to the cache, the scripts to the caller. */
static struct script_tag *pending_scripts_take(int *count)
{
  struct pending_scripts *pending = g_pending_scripts;
  struct script_tag *scripts = pending->scripts;
  g_pending_scripts = NULL;
  prefetch_apply(&pending->pool);
  *count = pending->count;
  pending->scripts = NULL;
  pending->count = 0;
  pending_scripts_release(pending);
  return scripts;
}

/* styles, pending: already under way for a navigation; pending is taken over. */
static void page_load_document(const char *html, const char *url, struct pf_pool *styles, struct pending_scripts *pending,
                               struct modules_ahead *modules)
{
  double stage = lb_now_ms(), total = stage;
  g_page_loading++;
  hist_leave();
  page_teardown();
  free(g_page.nav_body);
  g_page.nav_body = NULL;
  free(g_page.nav_url);
  g_page.nav_url = NULL;
  free(g_page.url);
  g_page.url = lb_strdup(url && url[0] ? url : "about:blank");
  hist_commit(g_page.url);
  g_page.base_url = document_base_url(html, g_page.url);
  /* luna-ui joins relative references onto this base; lb_read_resource then
   * resolves the result against the page URL. */
  if (!strncmp(page_base(), "file://", 7)) {
    struct url u;
    if (url_parse(page_base(), &u) == 0) {
      char *path = percent_decode(u.path, strlen(u.path));
      luna_set_html_base_dir(path);
      free(path);
    }
    url_free(&u);
  } else luna_set_html_base_dir(page_base());
  snprintf(luna_doc_title, sizeof luna_doc_title, "%s", "");
  if (!pending) pending = pending_scripts_begin(html, page_base());
  modules_ahead_release(g_modules_ahead);
  g_modules_ahead = modules ? modules : modules_ahead_begin(html, page_base());
  if (styles) prefetch_apply(styles);
  else {
    struct pf_pool pool = prefetch_collect(html, page_base(), PF_STYLES);
    prefetch_run(&pool);
    prefetch_apply(&pool);
    prefetch_free(&pool);
  }
  LB_LOG("load prefetch %.0fms\n", lb_now_ms() - stage);
  stage = lb_now_ms();
  js_open();
  luna_css_set_ua_origin(1);
  luna_parse_css(lb_ua_css);
  luna_css_set_ua_origin(0);
  for (int i = 0; i < g_page.nboot; ++i) js_eval(g_page.boot_scripts[i], strlen(g_page.boot_scripts[i]), "boot", 0);
  char *whole = html_with_parts(html);
  luna_parse_html(whole ? whole : html);
  free(whole);
  LB_LOG("load parse %.0fms (%d elements, %d rules)\n", lb_now_ms() - stage, elem_count, rule_count);
  stage = lb_now_ms();
  luna_inject_body_background();
  luna_resize((float)g_page.w, (float)g_page.h);
  /* Publish the parsed document before page scripts can occupy the thread. */
  g_page.dirty = 1;
  cast_pump();
  struct script_tag *scripts = NULL;
  int n = scan_scripts(html, &scripts);
  if (pending) {
    pending->scripts = scripts;
    pending->count = n;
    pending->started = total;
    pending->stage = stage;
    g_pending_scripts = pending;
    if (cast_active()) {
      g_page_loading--;
      if (g_wake[1] >= 0) {                 /* the fetches may have ended long ago */
        ssize_t written = write(g_wake[1], "x", 1);
        (void)written;
      }
      return;
    }
    struct timespec ts = { 0, 1000000L };
    while (!atomic_load(&pending->done)) nanosleep(&ts, NULL);
    scripts = pending_scripts_take(&n);
  }
  run_parser_scripts(scripts, n, total, stage);
  if (n && cast_active()) g_page_loading--;       /* finish_pending_scripts() runs them */
  else (void)parser_run_step(0);
}

static void page_load_html(const char *html, const char *url)
{
  page_load_document(html, url, NULL, NULL, NULL);
}

enum { PARSER_SLICE_MS = 100 };

static void finish_pending_scripts(void)
{
  struct pending_scripts *pending = g_pending_scripts;
  if (g_page_loading || (!g_parser_run.scripts && (!pending || !atomic_load(&pending->done)))) return;
  g_page_loading++;
  if (!g_parser_run.scripts) {
    double started = pending->started, stage = pending->stage;
    int count;
    struct script_tag *scripts = pending_scripts_take(&count);
    run_parser_scripts(scripts, count, started, stage);
  }
  if (parser_run_step(PARSER_SLICE_MS)) {
    g_page_loading--;
    return;
  }
  if (g_page.ready == 2) {
    page_emit("Page.loadEventFired", "{}");
    page_emit("Page.frameStoppedLoading", "{}");
  }
}

static void page_commit_response(const char *abs, const struct response *response, struct pf_pool *styles, struct pending_scripts **scripts,
                                 struct modules_ahead **modules)
{
  struct response r = *response;
  LB_LOG("navigate %s -> %d %s\n", abs, r.status, r.error ? r.error : "");
  if (r.error || !r.body) {
    struct buf b = { 0 };
    buf_puts(&b, "<body style=\"font-family:sans-serif;padding:24px\"><h2>This page could not be loaded</h2><p>");
    html_escape(&b, abs, 0);
    buf_puts(&b, "</p><p>");
    html_escape(&b, r.error ? r.error : "error", 0);
    buf_puts(&b, "</p></body>");
    page_load_html(b.p, abs);
    free(b.p);
  } else {
    char *ctype = header_get(r.headers, "content-type");
    if (ctype && !strcasestr(ctype, "html") && !strncasecmp(ctype, "text/", 5)) {
      struct buf b = { 0 };
      buf_puts(&b, "<body><pre>");
      html_escape(&b, (const char *)r.body, 0);
      buf_puts(&b, "</pre></body>");
      page_load_html(b.p, r.url ? r.url : abs);
      free(b.p);
    } else if (ctype && !strncasecmp(ctype, "image/", 6)) {
      struct buf b = { 0 };
      buf_puts(&b, "<body style=\"margin:0;background:#0e0e0e\"><img src=\"");
      html_escape(&b, r.url ? r.url : abs, 1);
      buf_puts(&b, "\"></body>");
      page_load_html(b.p, r.url ? r.url : abs);
      free(b.p);
    } else {
      struct pending_scripts *pending = scripts ? *scripts : NULL;
      struct modules_ahead *ahead = modules ? *modules : NULL;
      if (scripts) *scripts = NULL;
      if (modules) *modules = NULL;
      page_load_document((const char *)r.body, r.url ? r.url : abs, styles, pending, ahead);
    }
    free(ctype);
  }
}

static int page_navigate_request(const char *url, const char *post_body)
{
  struct response r;
  char *abs = url_resolve(page_base(), url);
  t_fetch_navigation = 1;
  int rc = lb_fetch(abs, post_body ? "POST" : "GET",
                    post_body ? "Content-Type: application/x-www-form-urlencoded\r\n" : NULL,
                    (const unsigned char *)post_body, post_body ? strlen(post_body) : 0, &r);
  t_fetch_navigation = 0;
  page_commit_response(abs ? abs : url, &r, NULL, NULL, NULL);
  response_free(&r);
  free(abs);
  return rc;
}

static int page_navigate(const char *url)
{
  return page_navigate_request(url, NULL);
}

/* ======================================================================== *
 * Input: luna-ui handles the widget behaviour (focus, carets, scrolling),
 * the page's scripts see DOM events for the same input
 * ======================================================================== */

static void hook_press(int hit, int button, int mods)
{
  (void)mods;
  if (g_page.nev < 16) g_page.ev[g_page.nev++] = (struct lb_event) {
    1, hit, button, 0
  };
}

static void hook_release(int hit, int drag_moved)
{
  if (g_page.nev < 16) g_page.ev[g_page.nev++] = (struct lb_event) {
    2, hit, 0, drag_moved
  };
}

static unsigned node_uid_at(int idx)
{
  while (idx >= 0 && (!el_node(idx) || elements[idx].anon_text)) idx = elements[idx].parent_idx;
  return idx >= 0 ? elements[idx].dom_uid : 0u;
}

static unsigned g_focus_uid;
static char g_focus_value[LUNA_UI_TEXT_CAP];

/* Focus and value changes luna-ui made while handling input become
 * focus/blur and input events. */
static void sync_focus_and_value(void)
{
  if (!g_page.ctx) return;
  unsigned now = node_uid_at(luna_focused_element());
  if (now != g_focus_uid) {
    JSValue a[2] = { JS_NewUint32(g_page.ctx, g_focus_uid), JS_NewUint32(g_page.ctx, now) };
    g_focus_uid = now;
    const char *v = luna_get_value(luna_focused_element());
    snprintf(g_focus_value, sizeof g_focus_value, "%s", v ? v : "");
    JS_FreeValue(g_page.ctx, js_hook("__lb_focus", 2, a));
    return;
  }
  if (!now) return;
  const char *v = luna_get_value(luna_dom_find(now));
  if (v && strcmp(v, g_focus_value)) {
    snprintf(g_focus_value, sizeof g_focus_value, "%s", v);
    JSValue a = JS_NewUint32(g_page.ctx, now);
    JS_FreeValue(g_page.ctx, js_hook("__lb_input", 1, &a));
    g_page.dirty = 1;
  }
}

static void flush_pointer_events(double x, double y, int touch)
{
  int n = g_page.nev;
  struct lb_event ev[16];
  memcpy(ev, g_page.ev, sizeof ev[0] * (size_t)n);
  g_page.nev = 0;
  for (int i = 0; i < n && g_page.ctx; ++i) {
    JSValue a[7] = {
      JS_NewInt32(g_page.ctx, ev[i].kind), JS_NewUint32(g_page.ctx, node_uid_at(ev[i].hit)),
      JS_NewFloat64(g_page.ctx, x), JS_NewFloat64(g_page.ctx, y),
      JS_NewInt32(g_page.ctx, ev[i].button), JS_NewBool(g_page.ctx, ev[i].drag_moved),
      JS_NewBool(g_page.ctx, touch)
    };
    JS_FreeValue(g_page.ctx, js_hook("__lb_pointer", 7, a));
  }
  sync_focus_and_value();
}

static void cdp_emit(const char *method, const char *params);
static char *g_page_clip;            /* the clipboard as the page process knows it */

/* CDP modifiers (alt 1, ctrl 2, meta 4, shift 8) as luna-ui's. */
static int cdp_mods(int m)
{
  return ((m & 1) ? LUNA_MOD_ALT : 0) | ((m & 2) ? LUNA_MOD_CONTROL : 0) |
         ((m & 4) ? LUNA_MOD_SUPER : 0) | ((m & 8) ? LUNA_MOD_SHIFT : 0);
}

/* action: 1 down, 0 up, -1 move. */
static int g_page_cursor;
static void page_set_cursor(int type) {
  g_page_cursor = type;
}

static void page_pointer(double x, double y, int action, int touch, int button, int mods)
{
  layout_now();                     /* a script's last change may not have boxes yet */
  int visual_change = luna_mouse_move_changed(x, y);
  if (action < 0) {
    if (g_page.pressed && g_page.ctx) {
      JSValue a[7] = { JS_NewInt32(g_page.ctx, 3), JS_NewUint32(g_page.ctx, node_uid_at((luna_dom_flush_restyle(), luna_element_at_point(x, y)))),
                       JS_NewFloat64(g_page.ctx, x), JS_NewFloat64(g_page.ctx, y),
                       JS_NewInt32(g_page.ctx, 0), JS_FALSE, JS_NewBool(g_page.ctx, touch)
                     };
      JS_FreeValue(g_page.ctx, js_hook("__lb_pointer", 7, a));
    }
    /* The link under the pointer, for the window's status line. */
    {
      static char *last;
      char *href = (luna_dom_flush_restyle(), luna_link_at_point(x, y));
      if ((href ? 1 : 0) != (last ? 1 : 0) || (href && strcmp(href, last))) {
        struct buf b = { 0 };
        buf_puts(&b, "{\"url\":");
        buf_json_str(&b, href ? href : "");
        buf_puts(&b, "}");
        cdp_emit("Lunaria.hover", b.p);
        free(b.p);
        free(last);
        last = href;
      } else free(href);
    }
    /* The cursor the page under the pointer asks for.  Sent while it is not the
     * arrow too: the window's own hover handling resets it on re-entry. */
    {
      static int sent;
      if (g_page_cursor != sent || g_page_cursor) {
        char c[40];
        snprintf(c, sizeof c, "{\"type\":%d}", g_page_cursor);
        cdp_emit("Lunaria.cursor", c);
        sent = g_page_cursor;
      }
    }
    if (visual_change || g_page.pressed) g_page.dirty = 1;
    return;
  }
  if (button == LUNA_MOUSE_BUTTON_LEFT) g_page.pressed = action == 1;
  luna_mouse_button(button, action ? LUNA_PRESS : LUNA_RELEASE, mods, x, y);
  flush_pointer_events(x, y, touch);
  g_page.dirty = 1;
}

static void page_wheel(double x, double y, double dx, double dy)
{
  layout_now();
  luna_mouse_move(x, y);
  layout_now();                     /* :hover may have moved something */
  /* CDP deltas are pixels; luna-ui's wheel unit is a notch. */
  luna_scroll(-dx / 18.0, -dy / 18.0);
  if (g_page.ctx) {
    JSValue a[5] = { JS_NewUint32(g_page.ctx, node_uid_at((luna_dom_flush_restyle(), luna_element_at_point(x, y)))),
                     JS_NewFloat64(g_page.ctx, x), JS_NewFloat64(g_page.ctx, y),
                     JS_NewFloat64(g_page.ctx, dx), JS_NewFloat64(g_page.ctx, dy)
                   };
    JS_FreeValue(g_page.ctx, js_hook("__lb_wheel", 5, a));
  }
  g_page.dirty = 1;
}

static void page_text(const char *utf8)
{
  const unsigned char *p = (const unsigned char *)utf8;
  while (*p) {
    unsigned cp = *p, n = 0;
    if (cp >= 0xf0) {
      cp &= 7;
      n = 3;
    }
    else if (cp >= 0xe0) {
      cp &= 15;
      n = 2;
    }
    else if (cp >= 0xc0) {
      cp &= 31;
      n = 1;
    }
    p++;
    while (n-- && (*p & 0xc0) == 0x80) cp = (cp << 6) | (*p++ & 63u);
    char one[5] = { 0 };
    int ol = 0;
    if (cp < 0x80) one[ol++] = (char)cp;
    else if (cp < 0x800) {
      one[ol++] = (char)(0xc0 | cp >> 6);
      one[ol++] = (char)(0x80 | (cp & 63));
    }
    else if (cp < 0x10000) {
      one[ol++] = (char)(0xe0 | cp >> 12);
      one[ol++] = (char)(0x80 | ((cp >> 6) & 63));
      one[ol++] = (char)(0x80 | (cp & 63));
    }
    else {
      one[ol++] = (char)(0xf0 | cp >> 18);
      one[ol++] = (char)(0x80 | ((cp >> 12) & 63));
      one[ol++] = (char)(0x80 | ((cp >> 6) & 63));
      one[ol++] = (char)(0x80 | (cp & 63));
    }
    int cancelled = 0;
    if (g_page.ctx && cp > 0x20) {         /* the key events around a typed character */
      JSValue a[2] = { JS_NewString(g_page.ctx, one), JS_NewInt32(g_page.ctx, 0) };
      JSValue r = js_hook("__lb_typed", 2, a);
      cancelled = JS_ToBool(g_page.ctx, r);
      JS_FreeValue(g_page.ctx, r);
      JS_FreeValue(g_page.ctx, a[0]);
    }
    if (!cancelled) luna_char(cp);
    sync_focus_and_value();
    if (g_page.ctx && cp > 0x20) {
      JSValue a[2] = { JS_NewString(g_page.ctx, one), JS_NewInt32(g_page.ctx, 1) };
      JS_FreeValue(g_page.ctx, js_hook("__lb_typed", 2, a));
      JS_FreeValue(g_page.ctx, a[0]);
    }
  }
  sync_focus_and_value();
  g_page.dirty = 1;
}

static const struct {
  const char *name;
  int key;
  int vk;
} g_keys[] = {
  { "Backspace", LUNA_KEY_BACKSPACE, 8 }, { "Tab", LUNA_KEY_TAB, 9 },
  { "Enter", LUNA_KEY_ENTER, 13 }, { "Escape", LUNA_KEY_ESCAPE, 27 },
  { "PageUp", LUNA_KEY_PAGE_UP, 33 }, { "PageDown", LUNA_KEY_PAGE_DOWN, 34 },
  { "End", LUNA_KEY_END, 35 }, { "Home", LUNA_KEY_HOME, 36 },
  { "ArrowLeft", LUNA_KEY_LEFT, 37 }, { "ArrowUp", LUNA_KEY_UP, 38 },
  { "ArrowRight", LUNA_KEY_RIGHT, 39 }, { "ArrowDown", LUNA_KEY_DOWN, 40 },
  { "Delete", LUNA_KEY_DELETE, 46 }, { "Insert", LUNA_KEY_INSERT, 45 }, { " ", LUNA_KEY_SPACE, 32 }, { NULL, 0, 0 },
};

/* One key transition.  The page's keydown can cancel the default action,
 * which is luna-ui's editing of the focused field. */
static void page_key(const char *key, int vk, int down, const char *text, int mods)
{
  int lkey = LUNA_KEY_UNKNOWN;
  /* Shortcuts (Ctrl+A, Ctrl+C ...): the letter itself is the key. */
  if ((mods & (LUNA_MOD_CONTROL | LUNA_MOD_SUPER)) && key && key[0] && !key[1] && isalpha((unsigned char)key[0]))
    lkey = toupper((unsigned char)key[0]);
  for (int i = 0; g_keys[i].name; ++i)
    if ((key && !strcmp(key, g_keys[i].name)) || (vk && vk == g_keys[i].vk)) {
      lkey = g_keys[i].key;
      if (!key || !key[0]) key = g_keys[i].name;
      if (!vk) vk = g_keys[i].vk;
      break;
    }
  int prevented = 0;
  if (g_page.ctx) {
    JSValue a[3] = { JS_NewString(g_page.ctx, down ? "keydown" : "keyup"),
                     JS_NewString(g_page.ctx, key ? key : ""), JS_NewInt32(g_page.ctx, vk)
                   };
    JSValue r = js_hook("__lb_key", 3, a);
    prevented = JS_ToBool(g_page.ctx, r) > 0;
    JS_FreeValue(g_page.ctx, r);
    for (int i = 0; i < 3; ++i) JS_FreeValue(g_page.ctx, a[i]);
  }
  if (!prevented) {
    if (lkey != LUNA_KEY_UNKNOWN) luna_key(lkey, 0, down ? LUNA_PRESS : LUNA_RELEASE, mods);
    else if (down && text && text[0]) page_text(text);
  }
  sync_focus_and_value();
  g_page.dirty = 1;
}

/* ======================================================================== *
 * Frames
 * ======================================================================== */

/* Runs due timers and animation callbacks and any navigation the page asked
 * for.  Returns milliseconds until the next timer (-1: none). */
static void cdp_navigate_now(const char *url);
static void cdp_navigate_request(const char *url, const char *post_body, int kind, int to);

/* Detached nodes no script can reach any more are freed: luna-ui keeps every
 * element in one array, and a page that rebuilds its lists with innerHTML
 * left tens of thousands of dead nodes there for every walk, restyle and
 * insertion to step over.  The script side holds the wrappers of detached
 * nodes weakly (luna-browser.js, __lb_gc); after a collection the trees with
 * no live wrapper go. */
static int g_gc_busy;               /* collecting */
static void page_gc(int force)
{
  static int last_count;
  static double last_ms;
  if (!g_page.ctx || g_gc_busy) return;
  double now = lb_now_ms();
  if (!force && (elem_count < last_count + 3000 || now - last_ms < 500)) return;
  last_ms = now;
  int n = elem_count;
  unsigned char *conn = malloc((size_t)n + 1);
  if (!conn) return;
  int live = 0;
  for (int i = 0; i < n; ++i) {
    int p = elements[i].parent_idx;
    if (elements[i].dom_detached) conn[i] = 0;
    else if (p < 0 || p >= n) conn[i] = 1;
    else if (p < i) conn[i] = conn[p];
    else conn[i] = (unsigned char)luna_dom_is_connected(i);
    live += conn[i];
  }
  if (!force && n - live < 3000 + live / 2) {
    free(conn);
    last_count = n - 1500;
    return;
  }
  double t0 = lb_now_ms();
  g_gc_busy = 1;
  /* No script of the page may run from here on: it could move elements, or
   * take hold of one that was counted as free. */
  JSValue phase = JS_NewInt32(g_page.ctx, 0);
  JS_FreeValue(g_page.ctx, js_hook_alone("__lb_gc", 1, &phase));
  JS_RunGC(JS_GetRuntime(g_page.ctx));
  phase = JS_NewInt32(g_page.ctx, 1);
  JSValue held = js_hook_alone("__lb_gc", 1, &phase);
  unsigned char *keep = calloc((size_t)n + 1, 1);
  int ok = keep && elem_count == n && JS_IsArray(g_page.ctx, held);
  if (ok) {
    uint32_t len = 0;
    JSValue lv = JS_GetPropertyStr(g_page.ctx, held, "length");
    JS_ToUint32(g_page.ctx, &len, lv);
    JS_FreeValue(g_page.ctx, lv);
    for (uint32_t k = 0; k < len; ++k) {
      JSValue v = JS_GetPropertyUint32(g_page.ctx, held, k);
      uint32_t uid = 0;
      JS_ToUint32(g_page.ctx, &uid, v);
      JS_FreeValue(g_page.ctx, v);
      int i = uid ? luna_dom_find(uid) : -1;
      for (int d = 0; i >= 0 && i < n && d < 100000; ++d) {   /* its tree's root */
        if (elements[i].dom_detached || elements[i].parent_idx < 0) {
          keep[i] = 1;
          break;
        }
        i = elements[i].parent_idx;
      }
    }
  }
  JS_FreeValue(g_page.ctx, held);
  int freed = 0;
  if (ok) {
    /* the roots of detached trees nothing holds; luna_dom_compact takes
     * their subtrees along */
    for (int i = 0; i < n; ++i)
      conn[i] = !conn[i] && elements[i].dom_detached && !keep[i] && !elements[i].luna_internal;
    for (int i = 1; i < n; ++i) if (elements[i].text_cont) conn[i] = conn[i - 1];   /* one text */
    freed = luna_dom_compact(conn);
  }
  free(keep);
  free(conn);
  g_gc_busy = 0;
  last_count = elem_count;
  LB_LOG("gc: %d elements freed, %d left (%d in the document), %.0fms\n", freed, elem_count, live,
         lb_now_ms() - t0);
}

static int fb_w(void) {
  return (int)((float)g_page.w * g_page.scale + 0.5f);
}
static int fb_h(void) {
  return (int)((float)g_page.h * g_page.scale + 0.5f);
}

static void page_render(void)
{
  if (gl_surface(fb_w(), fb_h()) != 0) return;
  luna_resize((float)g_page.w, (float)g_page.h);
  double now = lb_now_ms() / 1000.0;
  /* The first frame shows the page as styled, not on its way there. */
  double dt = g_page.last_frame > 0 ? now - g_page.last_frame : 1.0;
  g_page.last_frame = now;
  luna_update(now, dt);
  g_gl.viewport(0, 0, fb_w(), fb_h());
  g_gl.clear_color(1.0f, 1.0f, 1.0f, 1.0f);
  g_gl.clear(GL_COLOR_BUFFER_BIT);
  luna_set_preserve_backdrop(1);
  luna_render(fb_w(), fb_h());
  /* LUNA_BROWSER_DUMP_BOXES=1: every painted box, for layout debugging. */
  if (getenv("LUNA_BROWSER_DUMP_BOXES")) {
    for (int i = 0; i < elem_count; ++i) {
      const LunaElement *e = &elements[i];
      if (!is_visible(i)) continue;
      fprintf(stderr, "[box] %d %s#%s.%s @%.0f,%.0f %.0fx%.0f bg=%.2f,%.2f,%.2f,%.2f z=%d vis=%d opacity=%.3f text='%.30s'\n",
              i, e->type, e->id, e->class_name, e->x, e->y, e->w, e->h,
              e->cur_r, e->cur_g, e->cur_b, e->cur_a, e->z_index, g_rc[i].vis, g_rc[i].eff_op, e->text);
    }
  }
  /* read_pixels in page_capture waits for rendering; an extra glFinish
   * here serialized the GPU twice for every streamed frame. */
  g_page.dirty = 0;
}

static void png_sink(void *ctx, void *data, int size) {
  buf_put(ctx, data, (size_t)size);
}

#define CAST_LOADING_MS 250  /* and four while its scripts are run */
#define CAST_MS 16          /* ~60 frames a second while things move */
#define CAST_CARET_MS 500   /* a focused field's caret alone */
static struct {
  int on, acked, quality, seq, pending_gap;
  double last_ms;
} g_cast;

static int cast_active(void)
{
  return g_cast.on;
}

/* A screenshot/screencast "quality" (JPEG), 80 when not given. */
static int cast_quality(const struct jv *params)
{
  double q = params ? jnum(params, "quality", 80) : 80;
  return q < 1 ? 1 : q > 100 ? 100 : (int)q;
}

/* The current frame as PNG, or JPEG when quality > 0 (owned bytes). */
static unsigned char *page_capture(size_t *len, int jpeg_quality)
{
  *len = 0;
  page_render();
  int w = fb_w(), h = fb_h();
  /* The tab captures on its main thread. Reuse readback storage instead of
   * allocating several megabytes at every animation/scroll frame. */
  static unsigned char *rgba;
  static size_t capacity;
  size_t needed = (size_t)w * (size_t)h * 4;
  if (needed > capacity) {
    unsigned char *grown = realloc(rgba, needed);
    if (!grown) return NULL;
    rgba = grown;
    capacity = needed;
  }
  if (g_gl.pixel_storei) g_gl.pixel_storei(0x0D05 /* GL_PACK_ALIGNMENT */, 1);
  g_gl.read_pixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
  struct buf b = { 0 };
  if (jpeg_quality > 0) {
    /* stb can read RGBA and reverse the rows itself. The old path copied
     * and converted the entire frame to RGB before encoding it again. */
    stbi_flip_vertically_on_write(1);
    stbi_write_jpg_to_func(png_sink, &b, w, h, 4, rgba, jpeg_quality);
    stbi_flip_vertically_on_write(0);
  } else {
    unsigned char *rgb = malloc((size_t)w * (size_t)h * 3);
    if (!rgb) return NULL;
    for (int y = 0; y < h; ++y) {
      const unsigned char *src = rgba + (size_t)(h - 1 - y) * (size_t)w * 4;
      unsigned char *dst = rgb + (size_t)y * (size_t)w * 3;
      for (int x = 0; x < w; ++x) {
        dst[0] = src[0];
        dst[1] = src[1];
        dst[2] = src[2];
        src += 4;
        dst += 3;
      }
    }
    stbi_write_png_to_func(png_sink, &b, w, h, 3, rgb, w * 3);
    free(rgb);
  }
  *len = b.len;
  return (unsigned char *)b.p;
}

/* ======================================================================== *
 * Chrome DevTools Protocol over the pipe
 * ======================================================================== */

#define SESSION_ID "L1B2S3E4S5S6I7O8N9A0B1C2D3E4F5A6"

static int g_cdp_in = 3, g_cdp_out = 4;
static int g_attached;
static unsigned g_loader_seq;

static void cdp_write(const char *json)
{
  size_t n = strlen(json) + 1, off = 0;   /* the NUL is the frame delimiter */
  while (off < n) {
    ssize_t w = write(g_cdp_out, json + off, n - off);
    if (w < 0 && errno == EINTR) continue;
    if (w <= 0) {
      fprintf(stderr, "luna-browser: pipe closed\n");
      exit(0);
    }
    off += (size_t)w;
  }
}

static void cdp_event_session(const char *method, const char *params, int session)
{
  struct buf b = { 0 };
  buf_printf(&b, "{\"method\":\"%s\",\"params\":%s", method, params);
  if (session) buf_puts(&b, ",\"sessionId\":\"" SESSION_ID "\"");
  buf_puts(&b, "}");
  cdp_write(b.p);
  free(b.p);
}

static void cdp_emit(const char *method, const char *params)
{
  if (!g_attached) return;
  char tmp[128];
  if (!strcmp(params, "{}") && !strncmp(method, "Page.", 5)) {
    snprintf(tmp, sizeof tmp, "{\"timestamp\":%.6f,\"frameId\":\"" FRAME_ID "\"}", lb_now_ms() / 1000.0);
    params = tmp;
  }
  cdp_event_session(method, params, 1);
}

static void cdp_reply(double id, int session, const char *result)
{
  struct buf b = { 0 };
  buf_printf(&b, "{\"id\":%.0f,\"result\":%s", id, result ? result : "{}");
  if (session) buf_puts(&b, ",\"sessionId\":\"" SESSION_ID "\"");
  buf_puts(&b, "}");
  cdp_write(b.p);
  free(b.p);
}

static void cdp_error(double id, int session, int code, const char *message)
{
  struct buf b = { 0 };
  buf_printf(&b, "{\"id\":%.0f,\"error\":{\"code\":%d,\"message\":", id, code);
  buf_json_str(&b, message);
  buf_puts(&b, "}");
  if (session) buf_puts(&b, ",\"sessionId\":\"" SESSION_ID "\"");
  buf_puts(&b, "}");
  cdp_write(b.p);
  free(b.p);
}

static void target_info(struct buf *b)
{
  buf_puts(b, "{\"targetId\":\"" TARGET_ID "\",\"type\":\"page\",\"title\":");
  buf_json_str(b, luna_doc_title);
  buf_puts(b, ",\"url\":");
  buf_json_str(b, g_page.url ? g_page.url : "about:blank");
  buf_printf(b, ",\"attached\":%s,\"canAccessOpener\":false,\"browserContextId\":\"LB-CONTEXT\"}",
             g_attached ? "true" : "false");
}

static void frame_info(struct buf *b)
{
  char *origin = url_origin(g_page.url ? g_page.url : "about:blank");
  buf_printf(b, "{\"id\":\"" FRAME_ID "\",\"loaderId\":\"LB-LOADER-%u\",\"url\":", g_loader_seq);
  buf_json_str(b, g_page.url ? g_page.url : "about:blank");
  buf_puts(b, ",\"securityOrigin\":");
  buf_json_str(b, origin);
  buf_puts(b, ",\"mimeType\":\"text/html\",\"domainAndRegistry\":\"\",\"secureContextType\":\"Secure\","
              "\"crossOriginIsolatedContextType\":\"NotIsolated\",\"gatedAPIFeatures\":[]}");
  free(origin);
}

static void cdp_navigated(void)
{
  struct buf b = { 0 };
  buf_puts(&b, "{\"frame\":");
  frame_info(&b);
  buf_puts(&b, ",\"type\":\"Navigation\"");
  hist_json(&b);
  buf_puts(&b, "}");
  cdp_emit("Page.frameNavigated", b.p);
  free(b.p);
}

/* Runtime.evaluate: the prelude turns the completion value into a
 * RemoteObject. */
static char *cdp_evaluate(const char *expr, int by_value, int await_promise)
{
  JSContext *ctx = g_page.ctx;
  if (!ctx) return lb_strdup("{\"result\":{\"type\":\"undefined\"}}");
  g_evaluate_depth++;  /* keep this context alive while evaluation waits */
  js_arm();
  char *own = js_async_imports(expr, strlen(expr));
  JSValue v = JS_Eval(ctx, own ? own : expr, strlen(expr), "<evaluate>", JS_EVAL_TYPE_GLOBAL);
  free(own);
  int threw = JS_IsException(v);
  if (threw) v = JS_GetException(ctx);
  if (!threw && await_promise && JS_IsObject(v) && (int)JS_PromiseState(ctx, v) >= 0) {
    double deadline = lb_now_ms() + 10000;
    while (JS_PromiseState(ctx, v) == JS_PROMISE_PENDING && lb_now_ms() < deadline) {
      js_run_jobs();
      double next = page_pump();
      if (JS_PromiseState(ctx, v) != JS_PROMISE_PENDING) break;
      struct timespec ts = { 0, (long)((next >= 0 && next < 5 ? next : 5) * 1e6) };
      nanosleep(&ts, NULL);
    }
    JSPromiseStateEnum st = JS_PromiseState(ctx, v);
    JSValue res = JS_PromiseResult(ctx, v);
    JS_FreeValue(ctx, v);
    v = res;
    threw = st == JS_PROMISE_REJECTED;
  }
  js_run_jobs();
  JSValue a[3] = { v, JS_NewBool(ctx, by_value), JS_NewBool(ctx, threw) };
  JSValue r = js_hook("__lb_remote", 3, a);
  JS_FreeValue(ctx, v);
  const char *s = JS_ToCString(ctx, r);
  char *out = lb_strdup(s ? s : "{\"result\":{\"type\":\"undefined\"}}");
  if (s) JS_FreeCString(ctx, s);
  JS_FreeValue(ctx, r);
  g_evaluate_depth--;
  return out;
}

static void set_viewport(int w, int h, float scale)
{
  if (w <= 0 || h <= 0 || w > 8192 || h > 8192) return;
  if (!(scale > 0.0f) || scale > 8.0f) scale = 1.0f;
  if (w == g_page.w && h == g_page.h && scale == g_page.scale) return;
  g_page.w = w;
  g_page.h = h;
  g_page.scale = scale;
  luna_resize((float)w, (float)h);
  if (g_page.ctx) JS_FreeValue(g_page.ctx, js_hook("__lb_resize", 0, NULL));
  g_page.dirty = 1;
}

static void cdp_navigation_committed(void)
{
  cdp_navigated();
  if (g_page.ready == 2) {
    cdp_emit("Page.loadEventFired", "{}");
    cdp_emit("Page.frameStoppedLoading", "{}");
  }
}

static void cancel_pending_navigation(void)
{
  g_navigation_id++;
  g_navigation_pending = 0;
  if (g_navigation_ready) {
    http_job_free(g_navigation_ready);
    g_navigation_ready = NULL;
  }
}

static void cdp_navigate_request(const char *url, const char *post_body, int kind, int to)
{
  g_loader_seq++;
  cancel_pending_navigation();
  g_hist.kind = kind;
  g_hist.to = to;
  cdp_emit("Page.frameStartedLoading", "{}");
  char *abs = url_resolve(page_base(), url);
  if (abs && cast_active() && g_wake[1] >= 0 &&
      (!strncmp(abs, "http://", 7) || !strncmp(abs, "https://", 8))) {
    struct http_job *j = calloc(1, sizeof *j);
    if (j) {
      j->kind = HTTP_NAVIGATION;
      j->gen = g_navigation_id;
      j->url = abs;
      abs = NULL;
      j->method = lb_strdup(post_body ? "POST" : "GET");
      if (post_body) {
        j->headers = lb_strdup("Content-Type: application/x-www-form-urlencoded\r\n");
        j->body = lb_strdup(post_body);
        j->body_len = strlen(post_body);
      }
      if (j->method && (!post_body || (j->headers && j->body)) && http_job_start(j)) {
        g_navigation_pending = 1;
        if (g_pending_scripts) {
          pending_scripts_release(g_pending_scripts);
          g_pending_scripts = NULL;
        }
        return;
      }
      http_job_free(j);
    }
  }
  free(abs);
  page_navigate_request(url, post_body);
  cdp_navigation_committed();
}

static void cdp_navigate_now(const char *url)
{
  cdp_navigate_request(url, NULL, NAV_PUSH, 0);
}

/* Back at an entry, the page is scrolled to where it was left, as soon as it is
 * long enough; not if it has been scrolled meanwhile. */
static int hist_restore_scroll(void)
{
  if (!g_hist.restore || g_navigation_pending) return 0;
  const struct hist_entry *e = &g_hist.e[g_hist.i];
  float x, y, w, h;
  luna_document_scroll_state(&x, &y, &w, &h);
  if (g_page.ready == 2 && !g_hist.restore_until) g_hist.restore_until = lb_now_ms() + 2000;
  const int late = g_hist.restore_until && lb_now_ms() > g_hist.restore_until;
  if (e->manual || x > 0 || y > 0) g_hist.restore = 0;
  else if (h - (float)g_page.h >= e->y || late) {
    luna_document_scroll(e->x, e->y);
    g_page.dirty = 1;
    g_hist.restore = 0;
  } else layout_now();
  return g_hist.restore;
}

static double page_pump(void)
{
  if (!g_page_loading && !g_evaluate_depth && g_page.nav_url) {
    char *u = g_page.nav_url;
    char *body = g_page.nav_body;
    g_page.nav_url = NULL;
    g_page.nav_body = NULL;
    const int kind = g_page.nav_kind;
    g_page.nav_kind = NAV_PUSH;
    cdp_navigate_request(u, body, kind, g_page.nav_to);
    free(body);
    free(u);
  }
  int more_http = http_drain();
  if (g_navigation_ready && !g_page_loading && !g_evaluate_depth) {
    struct http_job *j = g_navigation_ready;
    g_navigation_ready = NULL;
    g_navigation_pending = 0;
    page_commit_response(j->url, &j->r, &j->styles, &j->scripts, &j->modules);
    http_job_free(j);
    cdp_navigation_committed();
  }
  finish_pending_scripts();
  if (g_page.ctx) imports_pump();
  if (!g_page.ctx) return more_http ? 0 : -1;
  JSValue a = JS_NewFloat64(g_page.ctx, lb_now_ms());
  g_in_tick++;
  JS_FreeValue(g_page.ctx, js_hook("__lb_tick", 1, &a));
  g_in_tick--;
  sync_focus_and_value();
  if (!g_in_tick) page_gc(0);
  double next = -1;
  JSValue r = js_hook("__lb_next", 0, NULL);
  JS_ToFloat64(g_page.ctx, &next, r);
  JS_FreeValue(g_page.ctx, r);
  if (g_nmedia) {
    const double due = media_pump();
    if (due >= 0 && (next < 0 || due < next)) next = due;
  }
  if (hist_restore_scroll() && (next < 0 || next > 100)) next = 100;
  /* a script that just asked for another page is not to wait for the next event */
  if (g_page.nav_url && !g_page_loading && !g_evaluate_depth) return 0;
  return more_http || g_parser_run.scripts || JS_IsJobPending(g_page.rt) ? 0 : next;
}

/* One CDP Network.CookieParam into the jar. */
static void cdp_set_cookie(const struct jv *c)
{
  const char *name = jstr(c, "name"), *value = jstr(c, "value");
  if (!name || !value) return;
  const char *url = jstr(c, "url"), *domain = jstr(c, "domain"), *path = jstr(c, "path");
  struct buf line = { 0 }, where = { 0 };
  buf_printf(&line, "%s=%s", name, value);
  if (domain && domain[0]) buf_printf(&line, "; Domain=%s", domain);
  buf_printf(&line, "; Path=%s", path && path[0] ? path : "/");
  if (jbool(c, "secure")) buf_puts(&line, "; Secure");
  if (url) buf_puts(&where, url);
  else buf_printf(&where, "https://%s/", domain ? (domain[0] == '.' ? domain + 1 : domain) : "localhost");
  cookie_set(where.p, line.p, 0);
  free(line.p);
  free(where.p);
}

static void cdp_cookie_list(struct buf *b, const struct jv *urls)
{
  pthread_mutex_lock(&g_cookie_lock);
  buf_puts(b, "{\"cookies\":[");
  int first = 1;
  for (int i = 0; i < g_ncookies; ++i) {
    const struct cookie *c = &g_cookies[i];
    int want = !urls || urls->type != J_ARR;
    for (const struct jv *u = urls && urls->type == J_ARR ? urls->kid : NULL; u && !want; u = u->next) {
      struct url pu;
      if (u->type == J_STR && url_parse(u->str, &pu) == 0 && pu.host && domain_match(pu.host, c)) want = 1;
      url_free(&pu);
    }
    if (!want) continue;
    if (!first) buf_puts(b, ",");
    first = 0;
    buf_puts(b, "{\"name\":");
    buf_json_str(b, c->name);
    buf_puts(b, ",\"value\":");
    buf_json_str(b, c->value);
    buf_puts(b, ",\"domain\":");
    if (c->host_only) buf_json_str(b, c->domain);
    else {
      struct buf d = { 0 };
      buf_printf(&d, ".%s", c->domain);
      buf_json_str(b, d.p);
      free(d.p);
    }
    buf_puts(b, ",\"path\":");
    buf_json_str(b, c->path);
    buf_printf(b, ",\"expires\":-1,\"size\":%zu,\"httpOnly\":false,\"secure\":%s,"
                  "\"session\":true,\"priority\":\"Medium\",\"sameParty\":false,"
                  "\"sourceScheme\":\"Secure\",\"sourcePort\":443}",
               strlen(c->name) + strlen(c->value), c->secure ? "true" : "false");
  }
  buf_puts(b, "]}");
  pthread_mutex_unlock(&g_cookie_lock);
}

static void cdp_delete_cookies(const char *name, const char *domain)
{
  pthread_mutex_lock(&g_cookie_lock);
  for (int i = 0; i < g_ncookies; ) {
    struct cookie *c = &g_cookies[i];
    const char *d = domain && domain[0] == '.' ? domain + 1 : domain;
    if ((!name || !strcmp(c->name, name)) && (!d || !strcasecmp(c->domain, d))) {
      free(c->name);
      free(c->value);
      free(c->domain);
      free(c->path);
      g_cookies[i] = g_cookies[--g_ncookies];
    } else ++i;
  }
  pthread_mutex_unlock(&g_cookie_lock);
}

static void cdp_handle(const char *text)
{
  struct jv *msg = json_parse(text);
  if (!msg) return;
  double id = jnum(msg, "id", -1);
  const char *method = jstr(msg, "method");
  const char *session = jstr(msg, "sessionId");
  const struct jv *params = jget(msg, "params");
  int in_session = session != NULL;
  if (!method) {
    jv_free(msg);
    return;
  }
  if (session && strcmp(session, SESSION_ID)) {
    cdp_error(id, 0, -32001, "Session with given id not found.");
    jv_free(msg);
    return;
  }
  LB_LOG("cdp %s\n", method);
  struct buf r = { 0 };
  if (!strcmp(method, "Browser.getVersion")) {
    buf_puts(&r, "{\"protocolVersion\":\"1.3\",\"product\":\"" LB_PRODUCT "\",\"revision\":\"\",\"userAgent\":");
    buf_json_str(&r, g_user_agent);
    buf_puts(&r, ",\"jsVersion\":\"QuickJS\"}");
    cdp_reply(id, in_session, r.p);
  } else if (!strcmp(method, "Browser.close")) {
    cdp_reply(id, in_session, "{}");
    exit(0);
  } else if (!strcmp(method, "Target.createTarget")) {
    cdp_reply(id, in_session, "{\"targetId\":\"" TARGET_ID "\"}");
    buf_puts(&r, "{\"targetInfo\":");
    target_info(&r);
    buf_puts(&r, "}");
    cdp_event_session("Target.targetCreated", r.p, 0);
    const char *url = jstr(params, "url");
    if (url && strcmp(url, "about:blank")) {
      free(g_page.nav_body);
      g_page.nav_body = NULL;
      free(g_page.nav_url);
      g_page.nav_url = lb_strdup(url);
      g_page.nav_kind = NAV_PUSH;
    }
  } else if (!strcmp(method, "Target.attachToTarget")) {
    const char *tid = jstr(params, "targetId");
    if (tid && strcmp(tid, TARGET_ID)) cdp_error(id, in_session, -32602, "No target with given id found");
    else {
      g_attached = 1;
      cdp_reply(id, in_session, "{\"sessionId\":\"" SESSION_ID "\"}");
      buf_puts(&r, "{\"sessionId\":\"" SESSION_ID "\",\"targetInfo\":");
      target_info(&r);
      buf_puts(&r, ",\"waitingForDebugger\":false}");
      cdp_event_session("Target.attachedToTarget", r.p, 0);
    }
  } else if (!strcmp(method, "Target.getTargets")) {
    buf_puts(&r, "{\"targetInfos\":[");
    target_info(&r);
    buf_puts(&r, "]}");
    cdp_reply(id, in_session, r.p);
  } else if (!strcmp(method, "Target.closeTarget")) {
    cdp_reply(id, in_session, "{\"success\":true}");
    exit(0);
  } else if (!strcmp(method, "Page.navigate")) {
    const char *url = jstr(params, "url");
    if (!url) cdp_error(id, in_session, -32602, "Invalid parameters");
    else {
      buf_printf(&r, "{\"frameId\":\"" FRAME_ID "\",\"loaderId\":\"LB-LOADER-%u\"}", g_loader_seq + 1);
      cdp_reply(id, in_session, r.p);
      cdp_navigate_now(url);
    }
  } else if (!strcmp(method, "Page.reload")) {
    cdp_reply(id, in_session, "{}");
    char *u = lb_strdup(g_page.url ? g_page.url : "about:blank");
    cdp_navigate_request(u, NULL, NAV_GO, g_hist.i);
    free(u);
  } else if (!strcmp(method, "Page.setDocumentContent")) {
    const char *html = jstr(params, "html");
    cdp_reply(id, in_session, "{}");
    cancel_pending_navigation();
    g_hist.kind = NAV_REPLACE;
    char *u = lb_strdup(g_page.url ? g_page.url : "about:blank");
    page_load_html(html ? html : "", u);
    free(u);
    if (g_page.ready == 2) cdp_emit("Page.loadEventFired", "{}");
  } else if (!strcmp(method, "Page.getFrameTree")) {
    buf_puts(&r, "{\"frameTree\":{\"frame\":");
    frame_info(&r);
    buf_puts(&r, "}}");
    cdp_reply(id, in_session, r.p);
  } else if (!strcmp(method, "Page.captureScreenshot")) {
    const char *fmt = jstr(params, "format");
    size_t len = 0;
    unsigned char *img = page_capture(&len, fmt && !strcmp(fmt, "jpeg") ? cast_quality(params) : 0);
    if (!img) cdp_error(id, in_session, -32000, "Unable to capture screenshot");
    else {
      buf_puts(&r, "{\"data\":\"");
      buf_base64(&r, img, len);
      buf_puts(&r, "\"}");
      cdp_reply(id, in_session, r.p);
      free(img);
    }
  } else if (!strcmp(method, "Page.startScreencast")) {
    const char *fmt = jstr(params, "format");
    g_cast.quality = fmt && !strcmp(fmt, "png") ? 0 : cast_quality(params);
    g_cast.on = 1;
    g_cast.acked = 1;
    lbm_allow_sound(!g_mute);       /* somebody is watching */
    g_cast.pending_gap = 0;
    g_page.dirty = 1;               /* the first frame right away */
    cdp_reply(id, in_session, "{}");
  } else if (!strcmp(method, "Page.stopScreencast")) {
    g_cast.on = 0;
    lbm_allow_sound(0);
    cdp_reply(id, in_session, "{}");
  } else if (!strcmp(method, "Page.screencastFrameAck")) {
    g_cast.acked = 1;
    cdp_reply(id, in_session, "{}");
  } else if (!strcmp(method, "Page.addScriptToEvaluateOnNewDocument")) {
    const char *src = jstr(params, "source");
    char **g = realloc(g_page.boot_scripts, sizeof *g * (size_t)(g_page.nboot + 1));
    if (g && src) {
      g_page.boot_scripts = g;
      g[g_page.nboot++] = lb_strdup(src);
    }
    buf_printf(&r, "{\"identifier\":\"%d\"}", g_page.nboot);
    cdp_reply(id, in_session, r.p);
  } else if (!strcmp(method, "Page.getNavigationHistory")) {
    buf_printf(&r, "{\"currentIndex\":%d,\"entries\":[", g_hist.i);
    for (int k = 0; k < g_hist.n; ++k) {
      buf_printf(&r, "%s{\"id\":%d,\"url\":", k ? "," : "", k);
      buf_json_str(&r, g_hist.e[k].url ? g_hist.e[k].url : "about:blank");
      buf_puts(&r, ",\"userTypedURL\":\"\",\"title\":");
      buf_json_str(&r, k == g_hist.i ? luna_doc_title : "");
      buf_puts(&r, ",\"transitionType\":\"typed\"}");
    }
    buf_puts(&r, "]}");
    cdp_reply(id, in_session, r.p);
  } else if (!strcmp(method, "Page.navigateToHistoryEntry")) {
    const int to = (int)jnum(params, "entryId", -1);
    if (to < 0 || to >= g_hist.n) cdp_error(id, in_session, -32602, "No entry with passed id");
    else {
      cdp_reply(id, in_session, "{}");
      if (g_page.ctx && to != g_hist.i && g_hist.e[to].doc == g_hist.e[g_hist.i].doc) {
        char code[48];
        int len = snprintf(code, sizeof code, "history.go(%d)", to - g_hist.i);
        js_eval(code, (size_t)len, "history", 0);
      } else {
        char *u = lb_strdup(g_hist.e[to].url ? g_hist.e[to].url : "about:blank");
        cdp_navigate_request(u, NULL, NAV_GO, to);
        free(u);
      }
    }
  } else if (!strcmp(method, "Runtime.evaluate") || !strcmp(method, "Runtime.callFunctionOn")) {
    const char *expr = jstr(params, "expression");
    const char *decl = jstr(params, "functionDeclaration");
    char *code = NULL;
    if (!expr && decl) {
      code = malloc(strlen(decl) + 8);
      sprintf(code, "(%s)()", decl);
      expr = code;
    }
    char *res = cdp_evaluate(expr ? expr : "undefined", jbool(params, "returnByValue"),
                             jbool(params, "awaitPromise"));
    cdp_reply(id, in_session, res);
    free(res);
    free(code);
  } else if (!strcmp(method, "Network.emulateNetworkConditions")) {
    const int online = !jbool(params, "offline");
    network_set_online(online);
    if (g_page.ctx) {
      const char *code = online
                         ? "Object.defineProperty(navigator,'onLine',{value:true,configurable:true});window.dispatchEvent(new Event('online'));"
                         : "Object.defineProperty(navigator,'onLine',{value:false,configurable:true});window.dispatchEvent(new Event('offline'));";
      (void)js_eval(code, strlen(code), "network", 0);
    }
    cdp_reply(id, in_session, "{}");
  } else if (!strcmp(method, "Network.setCookie")) {
    cdp_set_cookie(params);
    cdp_reply(id, in_session, "{\"success\":true}");
  } else if (!strcmp(method, "Network.setCookies") || !strcmp(method, "Storage.setCookies")) {
    const struct jv *list = jget(params, "cookies");
    for (const struct jv *c = list && list->type == J_ARR ? list->kid : NULL; c; c = c->next)
      cdp_set_cookie(c);
    cdp_reply(id, in_session, "{}");
  } else if (!strcmp(method, "Network.getAllCookies") || !strcmp(method, "Storage.getCookies") ||
             !strcmp(method, "Network.getCookies")) {
    const struct jv *urls = jget(params, "urls");
    if (!urls && !strcmp(method, "Network.getCookies") && g_page.url) {
      /* no urls: the current page's */
      struct jv fake = { 0 }, one = { 0 };
      fake.type = J_ARR;
      fake.kid = &one;
      one.type = J_STR;
      one.str = g_page.url;
      cdp_cookie_list(&r, &fake);
    } else cdp_cookie_list(&r, urls);
    cdp_reply(id, in_session, r.p);
  } else if (!strcmp(method, "Network.deleteCookies")) {
    const char *dom = jstr(params, "domain");
    struct url pu = { 0 };
    const char *u = jstr(params, "url");
    if (!dom && u && url_parse(u, &pu) == 0) dom = pu.host;
    cdp_delete_cookies(jstr(params, "name"), dom);
    url_free(&pu);
    cdp_reply(id, in_session, "{}");
  } else if (!strcmp(method, "Network.clearBrowserCookies") || !strcmp(method, "Storage.clearCookies")) {
    cdp_delete_cookies(NULL, NULL);
    cdp_reply(id, in_session, "{}");
  } else if (!strcmp(method, "Runtime.addBinding")) {
    const char *name = jstr(params, "name");
    if (name) {
      char **g = realloc(g_page.bindings, sizeof *g * (size_t)(g_page.nbindings + 1));
      if (g) {
        g_page.bindings = g;
        g[g_page.nbindings++] = lb_strdup(name);
      }
      if (g_page.ctx) {
        JSValue a = JS_NewString(g_page.ctx, name);
        JS_FreeValue(g_page.ctx, js_hook("__lb_add_binding", 1, &a));
        JS_FreeValue(g_page.ctx, a);
      }
    }
    cdp_reply(id, in_session, "{}");
  } else if (!strcmp(method, "Runtime.enable")) {
    cdp_reply(id, in_session, "{}");
    cdp_emit("Runtime.executionContextCreated",
             "{\"context\":{\"id\":1,\"origin\":\"\",\"name\":\"\",\"uniqueId\":\"LB-CTX-1\","
             "\"auxData\":{\"isDefault\":true,\"type\":\"default\",\"frameId\":\"" FRAME_ID "\"}}}");
  } else if (!strcmp(method, "Emulation.setDeviceMetricsOverride")) {
    set_viewport((int)jnum(params, "width", g_page.w), (int)jnum(params, "height", g_page.h),
                 (float)jnum(params, "deviceScaleFactor", 1.0));
    cdp_reply(id, in_session, "{}");
  } else if (!strcmp(method, "Emulation.setUserAgentOverride") ||
             !strcmp(method, "Network.setUserAgentOverride")) {
    const char *ua = jstr(params, "userAgent");
    if (ua) {
      pthread_mutex_lock(&g_user_agent_lock);
      snprintf(g_user_agent, sizeof g_user_agent, "%s", ua);
      pthread_mutex_unlock(&g_user_agent_lock);
    }
    cdp_reply(id, in_session, "{}");
  } else if (!strcmp(method, "Input.dispatchMouseEvent")) {
    const char *type = jstr(params, "type");
    double x = jnum(params, "x", 0), y = jnum(params, "y", 0);
    if (type && !strcmp(type, "mouseWheel")) {
      page_wheel(x, y, jnum(params, "deltaX", 0), jnum(params, "deltaY", 0));
      cdp_reply(id, in_session, "{}");
    } else {
      cdp_reply(id, in_session, "{}");
      const char *bname = jstr(params, "button");
      int button = bname && !strcmp(bname, "right") ? LUNA_MOUSE_BUTTON_RIGHT :
                   bname && !strcmp(bname, "middle") ? 2 : LUNA_MOUSE_BUTTON_LEFT;
      int mods = cdp_mods((int)jnum(params, "modifiers", 0));
      if (type && !strcmp(type, "mousePressed")) page_pointer(x, y, 1, 0, button, mods);
      else if (type && !strcmp(type, "mouseReleased")) page_pointer(x, y, 0, 0, button, mods);
      else if (type && !strcmp(type, "mouseMoved")) page_pointer(x, y, -1, 0, 0, mods);
    }
  } else if (!strcmp(method, "Lunaria.contextInfo")) {
    /* What is under the pointer, for the window's right-click menu. */
    double x = jnum(params, "x", 0), y = jnum(params, "y", 0);
    luna_dom_flush_restyle();
    luna_update(lb_now_ms() / 1000.0, 0.0);
    char *link = luna_link_at_point(x, y);
    char *sel = luna_selection_text();
    char *image = NULL;
    for (int i = luna_element_at_point(x, y), g = 0; i >= 0 && i < elem_count && g < 64; i = elements[i].parent_idx, ++g) {
      if (strcmp(elements[i].type, "img") || !elements[i].has_bg_image) continue;
      const char *p = luna_expand_path(elements[i].bg_image_path);
      if (p && strncmp(p, "data:", 5)) image = url_resolve(page_base(), p);
      break;
    }
    int f = luna_focused_element();
    int editable = f >= 0 && f < elem_count && elements[f].is_input;
    struct buf b = { 0 };
    buf_puts(&b, "{\"link\":");
    buf_json_str(&b, link ? link : "");
    buf_puts(&b, ",\"image\":");
    buf_json_str(&b, image ? image : "");
    buf_puts(&b, ",\"selection\":");
    buf_json_str(&b, sel ? sel : "");
    buf_printf(&b, ",\"editable\":%d}", editable);
    cdp_reply(id, in_session, b.p);
    free(b.p);
    free(link);
    free(sel);
    free(image);
  } else if (!strcmp(method, "Lunaria.find")) {
    const char *text = jstr(params, "text");
    int forward = jnum(params, "forward", 1) != 0;
    if (jnum(params, "restart", 0) != 0) luna_selection_clear();
    int found = text && text[0] ? luna_find_text(text, forward) : (luna_selection_clear(), 0);
    g_page.dirty = 1;
    cdp_reply(id, in_session, "{}");
    char r[40];
    snprintf(r, sizeof r, "{\"found\":%d}", found);
    cdp_emit("Lunaria.findResult", r);
  } else if (!strcmp(method, "Lunaria.setClipboard")) {
    const char *text = jstr(params, "text");
    free(g_page_clip);
    g_page_clip = lb_strdup(text ? text : "");
    cdp_reply(id, in_session, "{}");
  } else if (!strcmp(method, "Input.dispatchTouchEvent")) {
    const char *type = jstr(params, "type");
    const struct jv *pts = jget(params, "touchPoints");
    const struct jv *p0 = pts && pts->type == J_ARR ? pts->kid : NULL;
    static double tx, ty;
    if (p0) {
      tx = jnum(p0, "x", tx);
      ty = jnum(p0, "y", ty);
    }
    cdp_reply(id, in_session, "{}");
    if (type && !strcmp(type, "touchStart")) page_pointer(tx, ty, 1, 1, LUNA_MOUSE_BUTTON_LEFT, 0);
    else if (type && !strcmp(type, "touchMove")) page_pointer(tx, ty, -1, 1, 0, 0);
    else if (type && (!strcmp(type, "touchEnd") || !strcmp(type, "touchCancel")))
      page_pointer(tx, ty, 0, 1, LUNA_MOUSE_BUTTON_LEFT, 0);
  } else if (!strcmp(method, "Input.insertText") || !strcmp(method, "Input.imeSetComposition")) {
    const char *text = jstr(params, "text");
    cdp_reply(id, in_session, "{}");
    if (text && method[6] == 'i') page_text(text);
  } else if (!strcmp(method, "Input.dispatchKeyEvent")) {
    const char *type = jstr(params, "type");
    const char *key = jstr(params, "key");
    const char *text = jstr(params, "text");
    int vk = (int)jnum(params, "windowsVirtualKeyCode", 0);
    cdp_reply(id, in_session, "{}");
    if (type && (!strcmp(type, "keyDown") || !strcmp(type, "rawKeyDown")))
      page_key(key, vk, 1, !strcmp(type, "keyDown") ? text : NULL, cdp_mods((int)jnum(params, "modifiers", 0)));
    else if (type && !strcmp(type, "keyUp")) page_key(key, vk, 0, NULL, cdp_mods((int)jnum(params, "modifiers", 0)));
    else if (type && !strcmp(type, "char") && text) page_text(text);
  } else if (strstr(method, ".enable") || strstr(method, ".disable") ||
             !strcmp(method, "Target.setDiscoverTargets") || !strcmp(method, "Target.setAutoAttach") ||
             !strcmp(method, "Page.setLifecycleEventsEnabled") || !strcmp(method, "Page.bringToFront") ||
             !strcmp(method, "Page.stopLoading") || !strcmp(method, "Network.setCacheDisabled") ||
             !strcmp(method, "Network.setExtraHTTPHeaders") || !strcmp(method, "Emulation.setTouchEmulationEnabled") ||
             !strcmp(method, "Emulation.setEmitTouchEventsForMouse") ||
             !strcmp(method, "Emulation.clearDeviceMetricsOverride") ||
             !strcmp(method, "Runtime.runIfWaitingForDebugger") ||
             !strcmp(method, "Page.setBypassCSP") || !strcmp(method, "Emulation.setFocusEmulationEnabled")) {
    cdp_reply(id, in_session, "{}");
  } else {
    char m[256];
    snprintf(m, sizeof m, "'%s' wasn't found", method);
    cdp_error(id, in_session, -32601, m);
  }
  free(r.p);
  jv_free(msg);
}

/* Reads what has arrived on the pipe and handles every complete message.
 * Returns -1 when the embedder closed it. */
static int cdp_read(struct buf *rx)
{
  for (;;) {
    char chunk[65536];
    ssize_t n = read(g_cdp_in, chunk, sizeof chunk);
    if (n == 0) return -1;
    if (n < 0) {
      if (errno == EINTR) continue;
      if (errno == EAGAIN || errno == EWOULDBLOCK) break;
      return -1;
    }
    buf_put(rx, chunk, (size_t)n);
    if ((size_t)n < sizeof chunk) break;
  }
  size_t start = 0;
  for (size_t i = 0; i < rx->len; ++i) {
    if (rx->p[i]) continue;
    cdp_handle(rx->p + start);
    start = i + 1;
  }
  if (start) {
    memmove(rx->p, rx->p + start, rx->len - start);
    rx->len -= start;
    rx->p[rx->len] = '\0';
  }
  return 0;
}

/* Page.startScreencast: a frame goes out when the page has repainted and the
 * previous one was acknowledged, at most every CAST_MS -- no polling, and
 * nothing sent while the page is still. */

/* Milliseconds until the next frame is due (-1: none pending). */
static int cast_pump(void)
{
  if (!g_cast.on || !g_cast.acked) return -1;
  double now = lb_now_ms();
  if (g_page.dirty) {
    g_cast.pending_gap = CAST_MS;
  } else if (g_cast.pending_gap != CAST_MS) {
    /* The probe consumes layout and caret changes. Keep them pending until
     * a frame can be sent, and let a new layout override a pending caret. */
    int m = luna_needs_redraw(now / 1000.0, 0.0);
    if (m & (LUNA_REDRAW_LAYOUT | LUNA_REDRAW_ANIM)) g_cast.pending_gap = CAST_MS;
    else if (m) g_cast.pending_gap = CAST_CARET_MS;
  }
  if (!g_cast.pending_gap) return -1;
  double wait = g_cast.pending_gap - (now - g_cast.last_ms);
  if (g_parser_run.scripts && g_cast.last_ms > g_parser_run.stage) wait = CAST_LOADING_MS - (now - g_cast.last_ms);
  if ((g_page.ready || g_parser_run.scripts) && wait > 0) return (int)ceil(wait);
  size_t len = 0;
  unsigned char *img = page_capture(&len, g_cast.quality);
  if (!img) return -1;
  struct buf b = { 0 };
  buf_puts(&b, "{\"data\":\"");
  buf_base64(&b, img, len);
  buf_printf(&b, "\",\"metadata\":{\"offsetTop\":0,\"pageScaleFactor\":1,"
                 "\"deviceWidth\":%d,\"deviceHeight\":%d,\"scrollOffsetX\":0,"
                 "\"scrollOffsetY\":0,\"timestamp\":%.6f},\"sessionId\":%d}",
             g_page.w, g_page.h, now / 1000.0, ++g_cast.seq);
  cdp_emit("Page.screencastFrame", b.p);
  free(b.p);
  free(img);
  g_cast.acked = 0;
  g_cast.pending_gap = 0;
  g_cast.last_ms = now;
  return -1;
}

static int cdp_loop(void)
{
  g_page.emit = cdp_emit;
  struct buf rx = { 0 };
  fcntl(g_cdp_in, F_SETFD, FD_CLOEXEC);
  fcntl(g_cdp_out, F_SETFD, FD_CLOEXEC);
  fcntl(g_cdp_in, F_SETFL, fcntl(g_cdp_in, F_GETFL) | O_NONBLOCK);
  for (;;) {
    /* Tasks run in arrival order: messages that came in while a script or
     * a load was running go before the timers that fell due meanwhile. */
    if (cdp_read(&rx) < 0) return 0;
    double next = page_pump();
    int timeout = next < 0 ? 1000 : next > 1000 ? 1000 : (int)ceil(next);
    int cast = cast_pump();
    if (cast >= 0 && cast < timeout) timeout = cast;
    struct pollfd pfd[2] = { { g_cdp_in, POLLIN, 0 }, { g_wake[0], POLLIN, 0 } };
    int pr = poll(pfd, g_wake[0] >= 0 ? 2 : 1, timeout);
    if (pr < 0 && errno != EINTR) return 1;
  }
}

/* ======================================================================== *
 * Command line
 * ======================================================================== */

static void usage(void)
{
  fputs("usage: luna-browser [options] [URL]\n"
        "  (no mode)                 open a browser window (GLFW builds)\n"
        "  --remote-debugging-pipe   serve CDP on fds 3/4 (headless)\n"
        "  --screenshot[=FILE]       load URL, save a PNG (default screenshot.png), exit\n"
        "  --dump-dom                load URL, print the document, exit\n"
        "  --window-size=W,H         viewport (default 1024,576)\n"
        "  --virtual-time-budget=MS  time timers get before --screenshot/--dump-dom\n"
        "  --user-data-dir=DIR       profile (localStorage)\n"
        "  --user-agent=UA\n"
        "  --mute-audio              play no sound\n"
        "  -v                        log\n", stderr);
}

/* The page process has no system clipboard: a copy is reported to the window
 * (Lunaria.clipboard), which owns the real one, and the window pushes its
 * contents back (Lunaria.setClipboard) before a paste can need them. */
static void lb_set_clipboard(const char *utf8)
{
  free(g_page_clip);
  g_page_clip = lb_strdup(utf8 ? utf8 : "");
  struct buf b = { 0 };
  buf_puts(&b, "{\"text\":");
  buf_json_str(&b, g_page_clip);
  buf_puts(&b, "}");
  cdp_emit("Lunaria.clipboard", b.p);
  free(b.p);
}

static char *lb_get_clipboard(void) {
  return g_page_clip ? lb_strdup(g_page_clip) : NULL;
}

static char *lb_resolve_href(const char *href) {
  return url_resolve(page_base(), href);
}

#ifdef __APPLE__
/* WOFF 2 through CoreText: the system decodes and checks the file, the tables
 * are put together again as a plain font. */
static unsigned char *lb_decode_font(const unsigned char *data, size_t size, size_t *out_size)
{
  unsigned char *out = NULL;
  CFDataRef src = CFDataCreate(NULL, data, (CFIndex)size);
  CTFontDescriptorRef desc = src ? CTFontManagerCreateFontDescriptorFromData(src) : NULL;
  CTFontRef font = desc ? CTFontCreateWithFontDescriptor(desc, 16.0, NULL) : NULL;
  CFArrayRef tags = font ? CTFontCopyAvailableTables(font, kCTFontTableOptionNoOptions) : NULL;
  CFIndex n = tags ? CFArrayGetCount(tags) : 0;
  if (n > 0 && n <= 64) {
    CFDataRef table[64];
    size_t total = 12 + 16 * (size_t)n;
    int cff = 0;
    for (CFIndex i = 0; i < n; ++i) {
      CTFontTableTag tag = (CTFontTableTag)(uintptr_t)CFArrayGetValueAtIndex(tags, i);
      table[i] = CTFontCopyTable(font, tag, kCTFontTableOptionNoOptions);
      if (tag == kCTFontTableCFF) cff = 1;
      if (table[i]) total += ((size_t)CFDataGetLength(table[i]) + 3) & ~(size_t)3;
    }
    out = calloc(1, total + 64);
    size_t at = 12 + 16 * (size_t)n;
    int k = 0;
    for (CFIndex i = 0; i < n; ++i) {
      if (!table[i]) continue;
      if (out) {
        uint32_t tag = (uint32_t)(uintptr_t)CFArrayGetValueAtIndex(tags, i);
        size_t len = (size_t)CFDataGetLength(table[i]);
        uint32_t f[4] = { htonl(tag), 0, htonl((uint32_t)at), htonl((uint32_t)len) };
        memcpy(out + 12 + 16 * k++, f, sizeof f);
        memcpy(out + at, CFDataGetBytePtr(table[i]), len);
        at += (len + 3) & ~(size_t)3;
      }
      CFRelease(table[i]);
    }
    if (out) {
      memcpy(out, cff ? "OTTO" : "\0\1\0\0", 4);
      out[5] = (unsigned char)k;
      *out_size = total;
    }
  }
  if (tags) CFRelease(tags);
  if (font) CFRelease(font);
  if (desc) CFRelease(desc);
  if (src) CFRelease(src);
  return out;
}
#endif

static void setup_luna_platform(void)
{
  static LunaPlatform platform;
  memset(&platform, 0, sizeof platform);
  platform.get_time = lb_platform_time;
  platform.get_proc = gl_proc;
  platform.read_resource = lb_read_resource;
  platform.set_clipboard = lb_set_clipboard;
  platform.get_clipboard = lb_get_clipboard;
  platform.struct_size = (uint32_t)sizeof platform;
  luna_set_platform(&platform);
}

static int headless_init(void)
{
  if (gl_open(g_page.w, g_page.h) != 0) return -1;
  setup_luna_platform();
  luna_set_gles3(g_gl.es);
  LunaInitConfig cfg = { (float)g_page.w, (float)g_page.h, gl_proc, 1 };
  if (!luna_init(&cfg)) {
    fprintf(stderr, "luna-browser: luna_init failed\n");
    return -1;
  }
  luna_set_url_resolver(lb_resolve_href);
  g_luna_platform.set_cursor = page_set_cursor;
  luna_set_mouse_press_hook(hook_press);
  luna_set_mouse_release_hook(hook_release);
  luna_set_web_compat(1);
  luna_sel_host_pseudo = selector_host_pseudo;
  luna_dom_defer_restyle(1);
  luna_set_image_decoder(lb_decode_webp);
#ifdef __APPLE__
  luna_set_font_decoder(lb_decode_font);
#endif
  return 0;
}

static void settle(double budget_ms)
{
  /* Pictures and data still arriving are waited for, up to a limit. */
  const double hard_end = lb_now_ms() + budget_ms + 4000;
  double end = lb_now_ms() + budget_ms;
  while (lb_now_ms() < end || (g_jobs_out > 0 && lb_now_ms() < hard_end)) {
    double next = page_pump();
    double left = end - lb_now_ms();
    if (g_jobs_out > 0 && left < 20) left = 20;
    if (left <= 0) break;
    if (next < 0 || next > left) next = left;
    if (next == 0) continue;
    if (next > 50) next = 50;
    struct timespec ts = { 0, (long)(next * 1e6) };
    nanosleep(&ts, NULL);
  }
  page_pump();
}

static char *arg_url(const char *a)
{
  if (strstr(a, "://") || !strncmp(a, "about:", 6) || !strncmp(a, "data:", 5)) return lb_strdup(a);
  char *real = realpath(a, NULL);
  struct buf b = { 0 };
  buf_puts(&b, "file://");
  const unsigned char *path = (const unsigned char *)(real ? real : a);
  for (; *path; ++path) {
    if (*path <= 0x20 || *path >= 0x7f || strchr("%?#", *path))
      buf_printf(&b, "%%%02X", (unsigned)*path);
    else
      buf_put(&b, path, 1);
  }
  free(real);
  return buf_take(&b);
}

#ifdef LB_WINDOW
/* ======================================================================== *
 * The browser window
 *
 * luna-ui keeps one document per process, so, as in Chrome, the window and
 * the page are two processes: this one draws the toolbar with luna-ui and
 * shows the frames a child `luna-browser --remote-debugging-pipe` pushes
 * (Page.startScreencast), and hands it input over the same protocol.
 * ======================================================================== */

#define UI_BAR (UI_TAB_H + UI_BAR_H)
#define UI_FRAME "lb-frame"          /* the page picture, served from memory */
#define UI_CAT "lb-cat"              /* the running cat shown while a page loads */

static const unsigned char ui_cat_png[] = {
#include "run_cat.png.h"
};

static const char ui_html[] =
  "<body><div id=\"tabs\"></div><div id=\"bar\">"
  "<button id=\"back\" title=\"Back\">\xe2\x80\xb9</button>"
  "<button id=\"fwd\" title=\"Forward\">\xe2\x80\xba</button>"
  "<button id=\"reload\" title=\"Reload\">\xe2\x86\xbb</button>"
  "<input id=\"url\" type=\"text\" spellcheck=\"false\">"
  "<div id=\"spin\"></div>"
  "<button id=\"pc\" title=\"PC\xe7\x89\x88 / \xe3\x83\xa2\xe3\x83\x90\xe3\x82\xa4\xe3\x83\xab\xe7\x89\x88 (Ctrl+Shift+M)\">PC</button>"
  "</div><div id=\"view\"></div>"
  "<div id=\"cat\"><div class=\"cf\" id=\"cf\"></div>"
  "<div id=\"cattext\">Loading as hard as I can...</div></div>"
  "<div id=\"findbox\"><input id=\"find\" type=\"text\" placeholder=\"Find in page\"><span id=\"fcnt\"></span></div>"
  "<div id=\"ctx\"></div><div id=\"status\"></div></body>";
static const char ui_css[] =
  "body{margin:0;background:#ffffff;font-family:sans-serif;}"
  "#tabs{position:fixed;left:0;top:0;right:0;height:34px;box-sizing:border-box;display:flex;"
  "align-items:flex-end;gap:2px;padding:4px 8px 0 8px;background:#dee1e6;}"
  ".tab{display:flex;align-items:center;flex:0 1 200px;min-width:60px;height:30px;box-sizing:border-box;"
  "padding:0 6px 0 12px;border-radius:8px 8px 0 0;background:#cfd3d9;color:#3c4043;font-size:12px;}"
  ".tab:hover{background:#e8eaed;}"
  ".tab.on{background:#f1f3f4;color:#202124;}"
  ".tt{flex:1 1 auto;overflow:hidden;white-space:nowrap;text-overflow:ellipsis;}"
  ".tx{flex:0 0 auto;width:20px;height:20px;line-height:20px;text-align:center;border-radius:10px;font-size:14px;}"
  ".tx:hover{background:#c4c7cc;}"
  "#newtab{flex:0 0 auto;width:28px;height:28px;line-height:28px;text-align:center;border-radius:14px;"
  "font-size:18px;color:#3c4043;margin-left:4px;margin-bottom:1px;}"
  "#newtab:hover{background:#c4c7cc;}"
  "#bar{position:fixed;left:0;top:34px;right:0;height:44px;box-sizing:border-box;display:flex;"
  "align-items:center;gap:4px;padding:0 8px;background:#f1f3f4;border-bottom:1px solid #dadce0;}"
  "#bar button{width:32px;height:32px;border:0;border-radius:16px;background:transparent;"
  "color:#3c4043;font-size:20px;padding:0;flex:0 0 auto;}"
  "#bar button:hover{background:#e3e5e8;}"
  "#bar button.off{color:#b8bbbf;}"
  "#url{flex:1 1 auto;height:30px;box-sizing:border-box;border:1px solid #dadce0;border-radius:15px;"
  "padding:0 14px;margin-left:4px;font-size:14px;background:#ffffff;color:#202124;}"
  "@keyframes lbspin{from{transform:rotate(0deg);}to{transform:rotate(360deg);}}"
  "#spin,.sp{box-sizing:border-box;border:2px solid #c6dafc;border-top-color:#1a73e8;border-radius:50%;"
  "animation:lbspin 0.8s linear infinite;}"
  "#spin{display:none;flex:0 0 auto;width:20px;height:20px;margin-left:8px;}"
  "#spin.on{display:block;}"
  ".sp{flex:0 0 auto;width:12px;height:12px;margin-right:6px;}"
  "#bar #pc{width:34px;font-size:12px;font-weight:bold;margin-left:4px;}"
  "#bar #pc.on{background:#d2e3fc;color:#174ea6;}"
  "#view{position:fixed;left:0;top:78px;right:0;bottom:0;background-size:100% 100%;"
  "background-repeat:no-repeat;}"
  "#cat{position:fixed;left:50%;top:50%;width:128px;height:128px;margin:-25px 0 0 -64px;display:none;}"
  "#cat.on{display:block;}"
  "#cattext{position:absolute;left:-86px;top:134px;width:300px;text-align:center;font-size:15px;color:#5f6368;}"
  ".cf{position:absolute;left:0;top:0;width:128px;height:128px;background-image:url(lb-cat);"
  "background-repeat:no-repeat;background-size:512px 128px;background-position:0px 0px;}"
  "#ctx{position:fixed;left:0;top:0;display:none;min-width:210px;padding:4px 0;background:#ffffff;"
  "border:1px solid #dadce0;border-radius:6px;}"
  "#ctx.on{display:block;}"
  ".mi{padding:6px 16px;font-size:13px;color:#202124;}"
  ".mi:hover{background:#e8f0fe;}"
  ".mi.off{color:#9aa0a6;}"
  ".msep{height:1px;margin:4px 0;background:#e0e3e7;}"
  "#status{position:fixed;left:0;bottom:0;padding:2px 8px;font-size:12px;color:#5f6368;"
  "background:#f1f3f4;border-top-right-radius:4px;display:none;}"
  "#status.on{display:block;}"
  "#findbox{position:fixed;right:16px;top:86px;display:none;align-items:center;gap:8px;padding:6px 10px;"
  "background:#ffffff;border:1px solid #dadce0;border-radius:8px;}"
  "#findbox.on{display:flex;}"
  "#find{width:200px;height:26px;box-sizing:border-box;border:1px solid #dadce0;border-radius:4px;padding:0 8px;"
  "font-size:14px;background:#ffffff;color:#202124;}"
  "#fcnt{font-size:12px;color:#5f6368;}";

#define UI_BAR_H 44                  /* the toolbar */
#define UI_TAB_H 34                  /* the tab strip above it */
#define UI_MAX_TABS 16

/* One tab is one page process, as in Chrome. */
struct ui_tab {
  pid_t pid;
  int to, from;                     /* the child's fds 3 and 4, from here */
  struct buf rx, tx;
  size_t tx_offset;
  double wheel_x, wheel_y;           /* wheel distance still to send, in pixels */
  double wheel_at_x, wheel_at_y;
  unsigned next_id, title_id, wheel_id, hover_id;
  unsigned char *frame;             /* the newest picture (JPEG) */
  size_t frame_len;
  char **hist;                      /* back/forward list and where we are */
  int nhist, cur, going;            /* going: index a back/forward is loading */
  int base, low, count;             /* the page process's entry 0 is hist[base]; it has count, from hist[low] on */
  unsigned history_id;
  char history_loader[32];
  int sent_w, sent_h;
  int loading, committed, desktop;             /* desktop: asked for the PC version of sites */
  char hover[1024];
  char title[256];
  char *start;                      /* loaded when the page process attaches */
};

static struct ui_tab *g_tabs[UI_MAX_TABS];
static int g_ntabs, g_active;

static struct {
  struct ui_tab *t;                 /* the tab being acted on (the active one) */
  int shown;
  float scale;
  int pressed;                      /* a button went down over the page */
  int hover_pending;
  float zoom;                       /* page zoom (Ctrl +/-) */
  int find_on, url_click;
  char find_last[256];
  double mx, my;
  char *start;                      /* the first tab's address */
  int action, action_arg;           /* a click, run from the frame loop */
  int tabs_dirty;                   /* the tab strip needs redrawing */
  unsigned load_mask;               /* which tabs showed a spinner last */
  int cat_on, cat_frame;
  unsigned ctx_id;                  /* the contextInfo request being waited for */
  double ctx_x, ctx_y;              /* where the menu opens (window px) */
  int ctx_open, ctx_n;
  int ctx_cmd[16];
  char *ctx_arg[16];
  unsigned shot_id;                 /* the captureScreenshot being waited for */
  char shot_path[1024];
  unsigned frames;                  /* ui_frame calls, for LUNA_BROWSER_SCREENSHOT_EVERY */
  int shot_seq;
} g_ui = { .scale = 1.0f, .zoom = 1.0f };

enum { UA_NONE, UA_SWITCH, UA_CLOSE, UA_NEW, UA_DESKTOP, UA_MENU };

static int ui_is_active(void) {
  return g_ui.t == g_tabs[g_active];
}

static int ui_el(const char *id) {
  return luna_get_element_by_id(id);
}
static void ui_ctx_show(const char *link, const char *image, const char *sel, int editable);
static void ui_menu_do(int i);
static void ui_ctx_close(void);

/* Keep partially written commands intact while the page is busy. */
static void ui_flush_commands(struct ui_tab *t)
{
  while (t->tx_offset < t->tx.len) {
    ssize_t w = write(t->to, t->tx.p + t->tx_offset, t->tx.len - t->tx_offset);
    if (w < 0 && errno == EINTR) continue;
    if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
    if (w <= 0) {
      close(t->to);
      t->to = -1;
      break;
    }
    t->tx_offset += (size_t)w;
  }
  t->tx_offset = t->tx.len = 0;
}

/* A protocol command to the page's session (or the browser, session 0). */
static unsigned ui_send(const char *method, const char *params, int session)
{
  struct ui_tab *t = g_ui.t;
  if (t->to < 0) return 0;
  unsigned id = ++t->next_id;
  if (t->tx_offset) {
    t->tx.len -= t->tx_offset;
    memmove(t->tx.p, t->tx.p + t->tx_offset, t->tx.len);
    t->tx_offset = 0;
  }
  buf_printf(&t->tx, "{\"id\":%u,\"method\":\"%s\",\"params\":%s%s}", id, method,
             params ? params : "{}", session ? ",\"sessionId\":\"" SESSION_ID "\"" : "");
  buf_put(&t->tx, "", 1);           /* the NUL that ends a message */
  ui_flush_commands(t);
  return t->to >= 0 ? id : 0;
}

static unsigned char *ui_read_resource(const char *path, size_t *out_size)
{
  *out_size = 0;
  if (path && !strcmp(path, UI_CAT)) {
    unsigned char *cat = malloc(sizeof ui_cat_png);
    if (!cat) return NULL;
    memcpy(cat, ui_cat_png, sizeof ui_cat_png);
    *out_size = sizeof ui_cat_png;
    return cat;
  }
  struct ui_tab *t = g_ntabs ? g_tabs[g_active] : NULL;
  if (!path || strcmp(path, UI_FRAME) || !t || !t->frame) return NULL;
  unsigned char *copy = malloc(t->frame_len);
  if (!copy) return NULL;
  memcpy(copy, t->frame, t->frame_len);
  *out_size = t->frame_len;
  return copy;
}

static void ui_status(const char *text)
{
  if (!ui_is_active()) return;
  int i = ui_el("status");
  if (i < 0) return;
  luna_set_text(i, text ? text : "");
  if (text && *text) luna_add_class(i, "on");
  else luna_remove_class(i, "on");
}

static void ui_loading_icon(void)
{
  int spin = ui_el("spin");
  if (spin < 0) return;
  if (g_ui.t->loading) luna_add_class(spin, "on");
  else luna_remove_class(spin, "on");
}

/* The status line: the link under the pointer, else the loading note. */
static void ui_show_hover(const char *url)
{
  if (url != g_ui.t->hover)
    snprintf(g_ui.t->hover, sizeof g_ui.t->hover, "%s", url ? url : "");
  if (!ui_is_active()) return;
  if (g_ui.t->from < 0) ui_status("The page process is unavailable.");
  else ui_status(g_ui.t->hover[0] ? g_ui.t->hover : g_ui.t->loading ? "Loading\xe2\x80\xa6" : NULL);
}

static void ui_buttons(void)
{
  if (!ui_is_active()) return;
  int b = ui_el("back"), f = ui_el("fwd");
  int pc = ui_el("pc");
  if (pc >= 0) {
    if (g_ui.t->desktop) luna_add_class(pc, "on");
    else luna_remove_class(pc, "on");
  }
  if (b >= 0) {
    if (g_ui.t->cur > 0) luna_remove_class(b, "off");
    else luna_add_class(b, "off");
  }
  if (f >= 0) {
    if (g_ui.t->cur + 1 < g_ui.t->nhist) luna_remove_class(f, "off");
    else luna_add_class(f, "off");
  }
}

/* The page a new tab shows: a search box and the sites people go to most. */
#define UI_HOME_PREFIX "data:text/html;charset=utf-8;luna-home=1,"
static const char ui_home_html[] =
  "<!doctype html><html><head><meta charset=\"utf-8\"><title>New tab</title><style>\n"
  "html,body{margin:0;height:100%;overflow:hidden;}\n"
  "body{font-family:sans-serif;color:#eef3ff;text-align:center;background:linear-gradient(180deg,#070b1f 0%,#14224a 55%,#2b3f72 100%);}\n"
  "#snow{position:absolute;left:0;top:0;right:0;bottom:0;overflow:hidden;}\n"
  ".f{position:absolute;left:0;top:0;background:#fff;border-radius:50%;}\n"
  "#hill{position:absolute;left:0;right:0;bottom:0;height:56px;background:linear-gradient(180deg,#2b3f72,#aebfe8 60%,#f2f6ff);}\n"
  "#main{position:relative;z-index:2;width:100%;}\n"
  "#time{margin:64px 0 0;font-size:84px;font-weight:200;letter-spacing:4px;}\n"
  "#date{margin:2px 0 26px;font-size:17px;color:#aab8e0;}\n"
  "form{margin:0 auto 30px;width:560px;max-width:90%;}\n"
  "input{box-sizing:border-box;width:100%;height:48px;padding:0 22px;font-size:17px;color:#fff;\n"
  "border:1px solid #5a6fa8;border-radius:24px;background:#1c2a55;text-align:center;}\n"
  ".g{margin:0 auto;width:640px;max-width:94%;}\n"
  ".g a{display:inline-block;box-sizing:border-box;width:140px;margin:7px;padding:16px 6px 12px;\n"
  "background:#1c2a55;border:1px solid #34478a;border-radius:12px;text-decoration:none;color:#e6ecff;font-size:14px;}\n"
  ".g b{display:block;margin:0 auto 8px;width:40px;height:40px;line-height:40px;border-radius:20px;color:#fff;font-size:20px;}\n"
  "</style></head><body><div id=\"snow\"></div><div id=\"hill\"></div>\n"
  "<div id=\"main\"><div id=\"time\"></div><div id=\"date\"></div>\n"
  "<form action=\"https://www.bing.com/search\" method=\"get\"><input name=\"q\" type=\"text\" placeholder=\"Search or type a URL\"></form>\n"
  "<div class=\"g\">\n"
  "<a href=\"https://www.bing.com/\"><b style=\"background:#0078d4\">B</b>Bing</a>\n"
  "<a href=\"https://www.yahoo.co.jp/\"><b style=\"background:#ff0033\">Y</b>Yahoo! JAPAN</a>\n"
  "<a href=\"https://www.google.com/\"><b style=\"background:#4285f4\">G</b>Google</a>\n"
  "<a href=\"https://en.wikipedia.org/\"><b style=\"background:#636466\">W</b>Wikipedia</a>\n"
  "<a href=\"https://news.ycombinator.com/\"><b style=\"background:#ff6600\">H</b>Hacker News</a>\n"
  "<a href=\"https://github.com/\"><b style=\"background:#24292f\">G</b>GitHub</a>\n"
  "</div></div>\n"
  "<script>\n"
  "(function(){\n"
  "var s=document.getElementById('snow'),r=7,F=[],W=window.innerWidth||1000,H=window.innerHeight||640;\n"
  "function rnd(){r=(r*1103515245+12345)&0x7fffffff;return r/0x7fffffff;}\n"
  "for(var i=0;i<50;i++){\n"
  " var d=document.createElement('div'),z=2+Math.floor(rnd()*5);\n"
  " d.className='f';\n"
  " d.style.cssText='width:'+z+'px;height:'+z+'px;opacity:'+(0.45+rnd()*0.5).toFixed(2);\n"
  " s.appendChild(d);\n"
  " F.push({e:d,x:rnd()*W,y:rnd()*H,v:20+z*9+rnd()*20,a:6+rnd()*14,p:rnd()*6.28,w:0.5+rnd()});\n"
  "}\n"
  "var last=0;\n"
  "function frame(t){\n"
  " var dt=last?Math.min((t-last)/1000,0.1):0;last=t;\n"
  " W=window.innerWidth||W;H=window.innerHeight||H;\n"
  " for(var i=0;i<F.length;i++){var f=F[i];\n"
  "  f.y+=f.v*dt;f.p+=f.w*dt;\n"
  "  if(f.y>H+10){f.y=-10;f.x=rnd()*W;}\n"
  "  f.e.style.transform='translate('+(f.x+Math.sin(f.p)*f.a).toFixed(1)+'px,'+f.y.toFixed(1)+'px)';\n"
  " }\n"
  " requestAnimationFrame(frame);\n"
  "}\n"
  "requestAnimationFrame(frame);\n"
  "var D=['Sun','Mon','Tue','Wed','Thu','Fri','Sat'],M=['Jan','Feb','Mar','Apr','May','Jun','Jul','Aug','Sep','Oct','Nov','Dec'];\n"
  "function tick(){var n=new Date(),p=function(v){return(v<10?'0':'')+v;};\n"
  " document.getElementById('time').textContent=p(n.getHours())+':'+p(n.getMinutes());\n"
  " document.getElementById('date').textContent=D[n.getDay()]+', '+M[n.getMonth()]+' '+n.getDate();}\n"
  "tick();setInterval(tick,10000);\n"
  "})();\n"
  "</script></body></html>\n";

static char *ui_home_url(void)
{
  struct buf b = { 0 };
  buf_puts(&b, UI_HOME_PREFIX);
  for (const unsigned char *p = (const unsigned char *)ui_home_html; *p; ++p) {
    if (isalnum(*p) || strchr("-_.~", *p)) buf_put(&b, (const char *)p, 1);
    else buf_printf(&b, "%%%02X", *p);
  }
  return buf_take(&b);
}

/* A search for text, on the engine in LUNA_BROWSER_SEARCH (a URL ending in the
 * query parameter) or Bing. */
static char *ui_search_url(const char *t)
{
  const char *engine = getenv("LUNA_BROWSER_SEARCH");
  struct buf b = { 0 };
  buf_puts(&b, engine && strstr(engine, "://") ? engine : "https://www.bing.com/search?q=");
  for (const unsigned char *p = (const unsigned char *)t; *p; ++p) {
    if (isalnum(*p) || strchr("-_.~", *p)) buf_put(&b, (const char *)p, 1);
    else buf_printf(&b, *p == ' ' ? "+" : "%%%02X", *p);
  }
  return buf_take(&b);
}

/* A host that is this machine or a bare address: plain HTTP. */
static int ui_is_local_host(const char *host, size_t len)
{
  if (len == 9 && !strncasecmp(host, "localhost", len)) return 1;
  if (len >= INET6_ADDRSTRLEN) return 0;
  char address[INET6_ADDRSTRLEN];
  memcpy(address, host, len);
  address[len] = '\0';
  struct in_addr ipv4;
  struct in6_addr ipv6;
  if (len >= 2 && address[0] == '[' && address[len - 1] == ']') {
    address[len - 1] = '\0';
    return inet_pton(AF_INET6, address + 1, &ipv6) == 1;
  }
  return inet_pton(AF_INET, address, &ipv4) == 1;
}

/* What was typed: a URL, a file, or else a search. */
static char *ui_typed_url(const char *text)
{
  if (!text) return NULL;
  while (isspace((unsigned char)*text)) text++;
  size_t len = strlen(text);
  while (len && isspace((unsigned char)text[len - 1])) len--;
  if (!len) return NULL;
  char *t = lb_strndup(text, len);
  if (!t) return NULL;
  if (!strncasecmp(t, "http://", 7) || !strncasecmp(t, "https://", 8) ||
      !strncasecmp(t, "file://", 7) || !strncasecmp(t, "about:", 6) ||
      !strncasecmp(t, "data:", 5)) return t;
  char *url;
  if (t[0] == '/' || !strncmp(t, "./", 2) || !strncmp(t, "../", 3)) {
    url = arg_url(t);
  } else if (!strncmp(t, "~/", 2) && getenv("HOME")) {
    struct buf path = { 0 };
    buf_puts(&path, getenv("HOME"));
    buf_puts(&path, t + 1);
    url = arg_url(path.p);
    free(path.p);
  } else {
    size_t authority = strcspn(t, "/?#");
    size_t host = strcspn(t, ":/?#");
    const char *bracket = t[0] == '[' ? memchr(t, ']', authority) : NULL;
    if (bracket) host = (size_t)(bracket - t) + 1;
    int local = ui_is_local_host(t, host);
    if (!strpbrk(t, " \t\r\n") && (local || memchr(t, '.', host))) {
      struct buf b = { 0 };
      buf_puts(&b, local ? "http://" : "https://");
      buf_puts(&b, t);
      url = buf_take(&b);
    } else {
      url = ui_search_url(t);
    }
  }
  free(t);
  return url;
}

static const char *ui_display_url(const char *url)
{
  if (!url || !strcmp(url, "about:blank") ||
      !strncmp(url, UI_HOME_PREFIX, sizeof UI_HOME_PREFIX - 1)) return "";
  return url;
}

static unsigned ui_navigate(const char *url)
{
  if (!url) return 0;
  struct buf b = { 0 };
  buf_puts(&b, "{\"url\":");
  buf_json_str(&b, url);
  buf_puts(&b, "}");
  unsigned id = ui_send("Page.navigate", b.p, 1);
  free(b.p);
  if (!id) return 0;
  g_ui.t->loading = 1;
  g_ui.t->committed = 0;
  ui_status("Loading\xe2\x80\xa6");
  return id;
}

static void ui_go(int delta)
{
  int to = g_ui.t->cur + delta;
  if (g_ui.t->going >= 0 || (g_ui.t->loading && !g_ui.t->committed) ||
      to < 0 || to >= g_ui.t->nhist) return;
  if (to >= g_ui.t->low && to - g_ui.t->base >= 0 && to - g_ui.t->base < g_ui.t->count) {
    char entry[48];
    snprintf(entry, sizeof entry, "{\"entryId\":%d}", to - g_ui.t->base);
    ui_send("Page.navigateToHistoryEntry", entry, 1);
    return;
  }
  g_ui.t->history_id = ui_navigate(g_ui.t->hist[to]);       /* left by an earlier process of the tab */
  if (g_ui.t->history_id) g_ui.t->going = to;
}

static void ui_on_back(LunaElement *e) {
  (void)e;
  ui_go(-1);
}
static void ui_on_fwd(LunaElement *e) {
  (void)e;
  ui_go(1);
}
static int ui_spawn(void);

static void ui_on_reload(LunaElement *e) {
  (void)e;
  struct ui_tab *t = g_ui.t;
  if (t->from < 0) {
    if (!t->start) t->start = lb_strdup(t->cur < t->nhist ? t->hist[t->cur] : "about:blank");
    if (ui_spawn() == 0) {
      t->sent_w = 0;
      t->loading = 1;
      t->committed = 0;
      ui_show_hover(NULL);
    } else {
      ui_status("Could not start the page process.");
    }
    return;
  }
  if (!ui_send("Page.reload", NULL, 1)) return;
  g_ui.t->loading = 1;
  g_ui.t->committed = 0;
  ui_status("Loading\xe2\x80\xa6");
}

/* A page committed: the address bar, the history, then its title. */
static void ui_committed(const char *url, const char *loader, const struct jv *params)
{
  struct ui_tab *t = g_ui.t;
  const int index = (int)jnum(params, "historyIndex", 0);
  int u = ui_el("url"), pos;
  t->committed = 1;
  if (ui_is_active() && u >= 0 && luna_focused_element() != u)
    luna_set_value(u, ui_display_url(url));
  t->count = (int)jnum(params, "historyCount", 1);
  if (t->going >= 0 && loader && t->history_loader[0] && !strcmp(loader, t->history_loader)) {
    t->history_loader[0] = '\0';
    pos = t->low = t->going;
    t->base = pos - index;
    t->going = -1;
  } else {
    pos = t->base + index;
    if (pos < 0) pos = 0;
    if (jbool(params, "historyPushed")) while (t->nhist > pos) free(t->hist[--t->nhist]);
  }
  while (t->nhist <= pos) {
    char **h = realloc(t->hist, sizeof *h * (size_t)(t->nhist + 1));
    if (!h) return;
    t->hist = h;
    h[t->nhist++] = lb_strdup(url);
  }
  char *entry = lb_strdup(url);
  if (entry) {
    free(t->hist[pos]);
    t->hist[pos] = entry;
  }
  t->cur = pos;
  ui_buttons();
}

static void ui_message(const char *text)
{
  struct jv *m = json_parse(text);
  if (!m) return;
  const char *method = jstr(m, "method");
  const struct jv *params = jget(m, "params");
  if (!method && g_ui.t->history_id && (unsigned)jnum(m, "id", 0) == g_ui.t->history_id) {
    const char *loader = jstr(jget(m, "result"), "loaderId");
    g_ui.t->history_id = 0;
    if (loader) snprintf(g_ui.t->history_loader, sizeof g_ui.t->history_loader, "%s", loader);
    else g_ui.t->going = -1;
  } else if (!method && g_ui.t->wheel_id && (unsigned)jnum(m, "id", 0) == g_ui.t->wheel_id) {
    g_ui.t->wheel_id = 0;
  } else if (!method && g_ui.t->hover_id && (unsigned)jnum(m, "id", 0) == g_ui.t->hover_id) {
    g_ui.t->hover_id = 0;
  } else if (method && !strcmp(method, "Page.screencastFrame")) {
    const char *data = jstr(params, "data");
    size_t n = 0;
    unsigned char *img = data ? base64_decode(data, strlen(data), &n) : NULL;
    if (img) {
      free(g_ui.t->frame);
      g_ui.t->frame = img;
      g_ui.t->frame_len = n;
      if (ui_is_active()) {
        luna_invalidate_texture(UI_FRAME);
        if (!g_ui.shown && ui_el("view") >= 0) {
          luna_set_background_image(ui_el("view"), UI_FRAME);
          g_ui.shown = 1;
        }
        luna_app_request_redraw();
      }
    }
    char ack[48];
    snprintf(ack, sizeof ack, "{\"sessionId\":%d}", (int)jnum(params, "sessionId", 0));
    ui_send("Page.screencastFrameAck", ack, 1);
  } else if (method && !strcmp(method, "Lunaria.clipboard")) {
    const char *text = jstr(params, "text");
    if (text) luna_clipboard_set(text);
  } else if (method && !strcmp(method, "Page.frameStartedLoading")) {
    g_ui.t->loading = 1;
    g_ui.t->committed = 0;
    if (ui_is_active()) ui_status("Loading\xe2\x80\xa6");
  } else if (method && !strcmp(method, "Lunaria.cursor")) {
    if (ui_is_active() && g_luna_platform.set_cursor) g_luna_platform.set_cursor((int)jnum(params, "type", 0));
  } else if (method && !strcmp(method, "Page.frameNavigated")) {
    const struct jv *frame = jget(params, "frame");
    const char *url = jstr(frame, "url");
    if (url) ui_committed(url, jstr(frame, "loaderId"), params);
  } else if (method && !strcmp(method, "Page.navigatedWithinDocument")) {
    const char *url = jstr(params, "url");
    if (url) ui_committed(url, NULL, params);
  } else if (method && !strcmp(method, "Lunaria.hover")) {
    ui_show_hover(jstr(params, "url"));
  } else if (method && !strcmp(method, "Lunaria.findResult")) {
    int c = ui_is_active() ? ui_el("fcnt") : -1;
    if (c >= 0) luna_set_text(c, jnum(params, "found", 0) ? "" : (g_ui.find_last[0] ? "No matches" : ""));
  } else if (method && !strcmp(method, "Page.loadEventFired")) {
    g_ui.t->loading = 0;
    ui_show_hover(g_ui.t->hover);
    g_ui.t->title_id = ui_send("Runtime.evaluate",
                               "{\"expression\":\"document.title\",\"returnByValue\":true}", 1);
  } else if (!method && g_ui.t->title_id && (unsigned)jnum(m, "id", 0) == g_ui.t->title_id) {
    const char *t = jstr(jget(jget(m, "result"), "result"), "value");
    const char *url = g_ui.t->cur < g_ui.t->nhist ? ui_display_url(g_ui.t->hist[g_ui.t->cur]) : "";
    snprintf(g_ui.t->title, sizeof g_ui.t->title, "%s", t && *t ? t : *url ? url : "New Tab");
    if (ui_is_active()) luna_platform_set_title(g_ui.t->title);
    g_ui.t->title_id = 0;
    g_ui.tabs_dirty = 1;
  } else if (!method && g_ui.ctx_id && (unsigned)jnum(m, "id", 0) == g_ui.ctx_id) {
    const struct jv *r = jget(m, "result");
    g_ui.ctx_id = 0;
    if (ui_is_active() && r)
      ui_ctx_show(jstr(r, "link"), jstr(r, "image"), jstr(r, "selection"), (int)jnum(r, "editable", 0));
  } else if (!method && g_ui.shot_id && (unsigned)jnum(m, "id", 0) == g_ui.shot_id) {
    const char *data = jstr(jget(m, "result"), "data");
    size_t n = 0;
    unsigned char *png = data ? base64_decode(data, strlen(data), &n) : NULL;
    FILE *f = png ? fopen(g_ui.shot_path, "wb") : NULL;
    if (f && fwrite(png, 1, n, f) == n) fprintf(stderr, "luna-browser: wrote %s\n", g_ui.shot_path);
    else fprintf(stderr, "luna-browser: screenshot failed (%s)\n", g_ui.shot_path);
    if (f) fclose(f);
    free(png);
    g_ui.shot_id = 0;
  } else if (method && !strcmp(method, "Target.attachedToTarget")) {
    ui_send("Page.enable", NULL, 1);
    ui_send("Runtime.enable", NULL, 1);
    if (ui_is_active()) ui_send("Page.startScreencast", "{\"format\":\"jpeg\",\"quality\":80}", 1);
    if (g_ui.t->start) {
      char *home = strcmp(g_ui.t->start, "about:blank") ? NULL : ui_home_url();
      ui_navigate(home ? home : g_ui.t->start);
      free(home);
      free(g_ui.t->start);
      g_ui.t->start = NULL;
    }
  }
  jv_free(m);
}

static void ui_pump_one(void)
{
  if (g_ui.t->from < 0) return;
  for (;;) {
    char chunk[65536];
    ssize_t n = read(g_ui.t->from, chunk, sizeof chunk);
    if (n > 0) {
      buf_put(&g_ui.t->rx, chunk, (size_t)n);
      continue;
    }
    if (n == 0) {
      close(g_ui.t->from);
      g_ui.t->from = -1;
      if (g_ui.t->to >= 0) close(g_ui.t->to);
      g_ui.t->to = -1;
      g_ui.t->tx_offset = g_ui.t->tx.len = 0;
    }
    break;
  }
  size_t start = 0;
  for (size_t i = 0; i < g_ui.t->rx.len; ++i) {
    if (g_ui.t->rx.p[i]) continue;
    ui_message(g_ui.t->rx.p + start);
    start = i + 1;
  }
  if (start) {
    memmove(g_ui.t->rx.p, g_ui.t->rx.p + start, g_ui.t->rx.len - start);
    g_ui.t->rx.len -= start;
  }
  if (g_ui.t->from < 0) {
    struct ui_tab *t = g_ui.t;
    if (t->pid > 0) {
      while (waitpid(t->pid, NULL, 0) < 0 && errno == EINTR) {}
      t->pid = -1;
    }
    t->rx.len = 0;
    t->loading = 0;
    t->going = -1;
    t->history_loader[0] = '\0';
    t->history_id = t->title_id = t->wheel_id = t->hover_id = 0;
    t->wheel_x = t->wheel_y = 0;
    ui_show_hover(NULL);
  }
}

/* Every tab's process is read, so a background page keeps loading and its
 * frames are acknowledged; only the active tab draws. */
static void ui_pump(void)
{
  struct ui_tab *active = g_ui.t;
  for (int i = 0; i < g_ntabs; ++i) {
    g_ui.t = g_tabs[i];
    ui_pump_one();
    ui_flush_commands(g_ui.t);
  }
  g_ui.t = active;
}

/* The page area's size in CSS pixels, and the device pixels behind them. */
static void ui_viewport(void)
{
  int x, y, w, h;
  luna_platform_get_window_rect(&x, &y, &w, &h);
  h -= UI_BAR;
  static float sent_zoom;
  if (w <= 0 || h <= 0 || (w == g_ui.t->sent_w && h == g_ui.t->sent_h && sent_zoom == g_ui.zoom)) return;
  char p[160];
  /* Zoom shrinks the page's CSS viewport and magnifies it by the same factor. */
  snprintf(p, sizeof p, "{\"width\":%d,\"height\":%d,\"deviceScaleFactor\":%g,\"mobile\":false}",
           (int)((float)w / g_ui.zoom + 0.5f), (int)((float)h / g_ui.zoom + 0.5f), (double)(g_ui.scale * g_ui.zoom));
  ui_send("Emulation.setDeviceMetricsOverride", p, 1);
  g_ui.t->sent_w = w;
  g_ui.t->sent_h = h;
  sent_zoom = g_ui.zoom;
}

static const char ui_desktop_ua[] =
  "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) "
  "Chrome/124.0.0.0 Safari/537.36 " LB_PRODUCT;

/* Whether new tabs ask for the desktop (PC) version of sites.  Mobile first;
 * the PC button, Ctrl+Shift+M or the context menu switch, and the choice
 * carries over to tabs opened afterwards.  LUNA_BROWSER_DESKTOP=1 starts on PC. */
static int g_ui_desktop = 0;

/* This program's own file, for the page processes. */
static const char *self_exe(void)
{
  static char path[4096];
  if (path[0]) return path;
#ifdef __APPLE__
  uint32_t n = sizeof path;
  char raw[4096];
  if (_NSGetExecutablePath(raw, &n) == 0 && realpath(raw, path)) return path;
  if (_NSGetExecutablePath(path, &n) == 0) return path;
#endif
  snprintf(path, sizeof path, "%s", "/proc/self/exe");
  return path;
}

static int ui_spawn(void)
{
  int in[2], out[2];
  const char *exe = self_exe();
  g_ui.t->base = g_ui.t->low = g_ui.t->cur;       /* it starts at this entry */
  g_ui.t->count = 0;
  if (pipe(in) != 0) return -1;
  if (pipe(out) != 0) {
    close(in[0]);
    close(in[1]);
    return -1;
  }
  char size[64];
  snprintf(size, sizeof size, "--window-size=%d,%d", g_page.w, g_page.h - UI_BAR);
  char profile[1024] = "";
  if (g_page.profile) snprintf(profile, sizeof profile, "--user-data-dir=%s", g_page.profile);
  else if (getenv("HOME")) {
    snprintf(profile, sizeof profile, "%s/.config", getenv("HOME"));
    mkdir(profile, 0700);
    snprintf(profile, sizeof profile, "--user-data-dir=%s/.config/luna-browser", getenv("HOME"));
  }
  char ua[600] = "";
  if (g_ui.t->desktop) snprintf(ua, sizeof ua, "--user-agent=%s", ui_desktop_ua);
  else if (g_user_agent[0]) snprintf(ua, sizeof ua, "--user-agent=%s", g_user_agent);
  pid_t pid = fork();
  if (pid < 0) {
    close(in[0]);
    close(in[1]);
    close(out[0]);
    close(out[1]);
    return -1;
  }
  if (pid == 0) {
    dup2(in[0], 3);
    dup2(out[1], 4);
    for (int fd = 5; fd < 256; ++fd) close(fd);
    const char *argv[8] = { "luna-browser", "--remote-debugging-pipe", size };
    int n = 3;
    if (profile[0]) argv[n++] = profile;
    if (ua[0]) argv[n++] = ua;
    if (g_verbose) argv[n++] = "-v";
    argv[n] = NULL;
    execv(exe, (char *const *)argv);
    _exit(127);
  }
  close(in[0]);
  close(out[1]);
  g_ui.t->pid = pid;
  g_ui.t->to = in[1];
  g_ui.t->from = out[0];
  fcntl(g_ui.t->to, F_SETFD, FD_CLOEXEC);
  fcntl(g_ui.t->to, F_SETFL, O_NONBLOCK);
  fcntl(g_ui.t->from, F_SETFD, FD_CLOEXEC);
  fcntl(g_ui.t->from, F_SETFL, O_NONBLOCK);
  ui_send("Target.attachToTarget", "{\"targetId\":\"" TARGET_ID "\",\"flatten\":true}", 0);
  return 0;
}

static char *ui_html_escape(const char *s)
{
  struct buf b = { 0 };
  for (; *s; ++s) {
    if (*s == '<') buf_puts(&b, "&lt;");
    else if (*s == '>') buf_puts(&b, "&gt;");
    else if (*s == '&') buf_puts(&b, "&amp;");
    else if (*s == '"') buf_puts(&b, "&quot;");
    else buf_put(&b, s, 1);
  }
  return buf_take(&b);
}

static void ui_tab_click(LunaElement *e);
static void ui_tab_x_click(LunaElement *e);
static void ui_newtab_click(LunaElement *e);

/* Redraw the tab strip from g_tabs. */
static void ui_tabs_refresh(void)
{
  int host = ui_el("tabs");
  if (host < 0) return;
  struct buf b = { 0 };
  for (int i = 0; i < g_ntabs; ++i) {
    const struct ui_tab *t = g_tabs[i];
    const char *label = t->title[0] ? t->title : (t->hist && t->cur < t->nhist ? t->hist[t->cur] : "New Tab");
    char *esc = ui_html_escape(label);
    buf_printf(&b, "<div class=\"tab%s\" id=\"tab%d\">%s<span class=\"tt\">%s</span>"
                   "<span class=\"tx\" id=\"tx%d\">\xc3\x97</span></div>",
               i == g_active ? " on" : "", i, t->loading ? "<span class=\"sp\"></span>" : "", esc, i);
    free(esc);
  }
  buf_puts(&b, "<div id=\"newtab\">+</div>");
  luna_dom_set_inner_html(host, b.p ? b.p : "");
  free(b.p);
  for (int i = 0; i < g_ntabs; ++i) {
    char id[16];
    snprintf(id, sizeof id, "tab%d", i);
    luna_set_on_click(ui_el(id), ui_tab_click);
    snprintf(id, sizeof id, "tx%d", i);
    luna_set_on_click(ui_el(id), ui_tab_x_click);
  }
  luna_set_on_click(ui_el("newtab"), ui_newtab_click);
  g_ui.tabs_dirty = 0;
  /* the restyle that follows set_inner_html drops the picture set by hand */
  if (g_ui.shown && ui_el("view") >= 0) luna_set_background_image(ui_el("view"), UI_FRAME);
  luna_invalidate_texture(UI_FRAME);
}

/* The tab whose element `e` is (or contains), by the ids ui_tabs_refresh gave. */
static int ui_tab_of(const LunaElement *e, const char *prefix)
{
  int idx = (int)(e - elements);
  for (int i = 0; i < g_ntabs; ++i) {
    char id[16];
    snprintf(id, sizeof id, "%s%d", prefix, i);
    if (ui_el(id) == idx) return i;
  }
  return -1;
}

static void ui_tab_click(LunaElement *e)
{
  int i = ui_tab_of(e, "tab");
  if (i >= 0 && g_ui.action == UA_NONE) {
    g_ui.action = UA_SWITCH;
    g_ui.action_arg = i;
  }
}
static void ui_tab_x_click(LunaElement *e)
{
  int i = ui_tab_of(e, "tx");
  if (i >= 0) {
    g_ui.action = UA_CLOSE;
    g_ui.action_arg = i;
  }
}
static void ui_newtab_click(LunaElement *e) {
  (void)e;
  g_ui.action = UA_NEW;
}

/* Show tab i: the address bar, title, buttons and the page picture. */
static void ui_tab_switch(int i)
{
  if (i < 0 || i >= g_ntabs) return;
  struct ui_tab *old = g_ui.t, *t = g_tabs[i];
  if (old && old != t) {
    g_ui.hover_pending = 0;
    ui_send("Page.stopScreencast", NULL, 1);       /* a hidden page need not stream */
    g_ui.t = t;
    ui_send("Page.startScreencast", "{\"format\":\"jpeg\",\"quality\":80}", 1);
  }
  g_active = i;
  g_ui.t = t;
  t->sent_w = 0;                                    /* the viewport is sent again */
  int u = ui_el("url");
  if (u >= 0) luna_set_value(u, ui_display_url(t->cur < t->nhist ? t->hist[t->cur] : t->start));
  luna_platform_set_title(t->title[0] ? t->title : "Luna Browser");
  ui_buttons();
  ui_show_hover(t->hover);
  ui_loading_icon();
  luna_invalidate_texture(UI_FRAME);
  if (!g_ui.shown && t->frame && ui_el("view") >= 0) {
    luna_set_background_image(ui_el("view"), UI_FRAME);
    g_ui.shown = 1;
  }
  luna_app_request_redraw();
  ui_tabs_refresh();
}

static void ui_tab_open(const char *url)
{
  if (g_ntabs >= UI_MAX_TABS) return;
  struct ui_tab *t = calloc(1, sizeof *t);
  if (!t) return;
  t->pid = -1;
  t->to = -1;
  t->from = -1;
  t->going = -1;
  t->desktop = g_ui_desktop;
  t->start = lb_strdup(url ? url : "about:blank");
  struct ui_tab *old = g_ui.t;
  g_tabs[g_ntabs++] = t;
  g_ui.hover_pending = 0;
  g_ui.t = t;
  int started = ui_spawn() == 0;
  if (old && old != t) {                            /* hide the tab we came from */
    g_ui.t = old;
    ui_send("Page.stopScreencast", NULL, 1);
    g_ui.t = t;
  }
  g_active = g_ntabs - 1;
  t->sent_w = 0;
  int u = ui_el("url");
  if (u >= 0) luna_set_value(u, ui_display_url(t->start));
  luna_platform_set_title("Luna Browser");
  ui_buttons();
  ui_status(started ? NULL : "Could not start the page process.");
  ui_loading_icon();
  luna_invalidate_texture(UI_FRAME);
  luna_app_request_redraw();
  ui_tabs_refresh();
}

static void ui_tab_free(struct ui_tab *t)
{
  if (t->to >= 0) close(t->to);
  if (t->from >= 0) close(t->from);
  if (t->pid > 0) {
    kill(t->pid, SIGTERM);
    waitpid(t->pid, NULL, 0);
  }
  for (int i = 0; i < t->nhist; ++i) free(t->hist[i]);
  free(t->hist);
  free(t->frame);
  free(t->rx.p);
  free(t->tx.p);
  free(t->start);
  free(t);
}

static void ui_tab_close(int i)
{
  if (i < 0 || i >= g_ntabs) return;
  int was_active = i == g_active;
  struct ui_tab *t = g_tabs[i];
  if (was_active) {
    g_ui.t = NULL;
    g_ui.hover_pending = 0;
  }
  ui_tab_free(t);
  for (int k = i; k + 1 < g_ntabs; ++k) g_tabs[k] = g_tabs[k + 1];
  g_tabs[--g_ntabs] = NULL;
  if (g_ntabs == 0) {
    g_active = 0;
    ui_tab_open("about:blank");
    luna_focus_element(ui_el("url"));
    return;
  }
  if (!was_active) {
    if (i < g_active) g_active--;
    ui_tabs_refresh();
    return;
  }
  int next = i < g_ntabs ? i : g_ntabs - 1;
  g_active = next;
  struct ui_tab *n = g_tabs[next];
  g_ui.t = n;
  ui_send("Page.startScreencast", "{\"format\":\"jpeg\",\"quality\":80}", 1);
  ui_tab_switch(next);
}

/* The PC / mobile toggle: change the user agent, then load the page again. */
static void ui_toggle_desktop(void)
{
  struct ui_tab *t = g_ui.t;
  t->desktop = !t->desktop;
  g_ui_desktop = t->desktop;                 /* new tabs follow the last choice */
  struct buf b = { 0 };
  buf_puts(&b, "{\"userAgent\":");
  buf_json_str(&b, t->desktop ? ui_desktop_ua : g_user_agent);
  buf_puts(&b, "}");
  ui_send("Emulation.setUserAgentOverride", b.p, 1);
  free(b.p);
  ui_on_reload(NULL);
  ui_buttons();
}

static void ui_on_pc(LunaElement *e) {
  (void)e;
  g_ui.action = UA_DESKTOP;
}

static void ui_run_action(void)
{
  int a = g_ui.action, arg = g_ui.action_arg;
  g_ui.action = UA_NONE;
  if (a == UA_SWITCH) ui_tab_switch(arg);
  else if (a == UA_CLOSE) ui_tab_close(arg);
  else if (a == UA_NEW) {
    ui_tab_open("about:blank");
    luna_focus_element(ui_el("url"));
  }
  else if (a == UA_DESKTOP) ui_toggle_desktop();
  else if (a == UA_MENU) ui_menu_do(arg);
}

/* Screenshots, as lunaria takes them: LUNA_BROWSER_DUMP_DIR with
 * LUNA_BROWSER_SCREENSHOT_EVERY=N (every N frames), a trigger file
 * (LUNA_BROWSER_SHOT_TRIGGER, default /tmp/luna-browser-shot) that dumps one
 * more and is removed, and F12 (~/Pictures).  The page is captured at its
 * own size, as PNG. */
static void ui_shot(const char *path)
{
  if (g_ui.shot_id || !g_ntabs) return;
  snprintf(g_ui.shot_path, sizeof g_ui.shot_path, "%s", path);
  g_ui.shot_id = ui_send("Page.captureScreenshot", "{\"format\":\"png\"}", 1);
}

static void ui_shot_dump(void)
{
  const char *dir = getenv("LUNA_BROWSER_DUMP_DIR");
  if (!dir || !*dir) dir = "/tmp";
  mkdir(dir, 0755);
  char path[1024];
  snprintf(path, sizeof path, "%s/luna-browser_%04d.png", dir, g_ui.shot_seq);
  if (g_ui.shot_id) return;
  g_ui.shot_seq++;
  ui_shot(path);
}

static void ui_shot_poll(void)
{
  g_ui.frames++;
  const char *every = getenv("LUNA_BROWSER_SCREENSHOT_EVERY");
  if (every && atoi(every) > 0 && g_ui.frames % (unsigned)atoi(every) == 0) ui_shot_dump();
  if (g_ui.frames % 10) return;
  const char *trig = getenv("LUNA_BROWSER_SHOT_TRIGGER");
  if (!trig || !*trig) trig = "/tmp/luna-browser-shot";
  if (access(trig, F_OK) == 0) {
    unlink(trig);
    ui_shot_dump();
  }
}

static void ui_shot_pictures(void)
{
  const char *home = getenv("HOME");
  if (!home) return;
  char dir[512], path[1100];
  snprintf(dir, sizeof dir, "%s/Pictures", home);
  mkdir(dir, 0755);
  time_t t = time(NULL);
  struct tm tm;
  localtime_r(&t, &tm);
  char stamp[64];
  strftime(stamp, sizeof stamp, "%Y-%m-%d %H.%M.%S", &tm);
  snprintf(path, sizeof path, "%s/Luna Browser %s.png", dir, stamp);
  ui_shot(path);
}

static void ui_wheel_pump(void);
static void ui_hover_pump(void);

/* The cat runs on the white page while the active tab loads. */
static void ui_cat(void)
{
  int busy = g_ntabs && g_tabs[g_active]->loading;
  int want = busy && !g_tabs[g_active]->committed;
  int cat = ui_el("cat");
  if (cat < 0) return;
  if (want != g_ui.cat_on) {
    g_ui.cat_on = want;
    if (want) luna_add_class(cat, "on");
    else luna_remove_class(cat, "on");
  }
  if (want) {                                      /* the next picture of the cat, one change of one box */
    int frame = (int)(lb_now_ms() / 110.0) & 3;
    if (frame != g_ui.cat_frame) {
      char st[48];
      snprintf(st, sizeof st, "background-position:-%dpx 0px", frame * 128);
      luna_dom_set_attr(ui_el("cf"), "style", st);
      g_ui.cat_frame = frame;
    }
  } else g_ui.cat_frame = -1;
  if (busy) luna_app_request_redraw();            /* the spinners turn smoothly */
}

static void ui_init(void *user)
{
  (void)user;
  g_luna_platform.read_resource = ui_read_resource;
  luna_set_on_click(ui_el("back"), ui_on_back);
  luna_set_on_click(ui_el("fwd"), ui_on_fwd);
  luna_set_on_click(ui_el("reload"), ui_on_reload);
  luna_set_on_click(ui_el("pc"), ui_on_pc);
  const int blank = g_ui.start && !strcmp(g_ui.start, "about:blank");
  ui_tab_open(g_ui.start);
  free(g_ui.start);
  g_ui.start = NULL;
  if (blank) luna_focus_element(ui_el("url"));
}

static void ui_frame(double dt, void *user)
{
  (void)dt;
  (void)user;
  ui_pump();
  if (g_ui.action) ui_run_action();
  unsigned mask = 0;
  for (int i = 0; i < g_ntabs; ++i) if (g_tabs[i]->loading) mask |= 1u << i;
  if (mask != g_ui.load_mask) {
    g_ui.load_mask = mask;
    ui_loading_icon();
    g_ui.tabs_dirty = 1;
  }
  if (g_ui.tabs_dirty) ui_tabs_refresh();
  ui_cat();
  ui_wheel_pump();
  ui_hover_pump();
  ui_shot_poll();
  ui_viewport();
  if (g_ui.find_on) {                                   /* find as you type */
    const char *t = luna_get_value(ui_el("find"));
    if (t && strcmp(t, g_ui.find_last)) {
      snprintf(g_ui.find_last, sizeof g_ui.find_last, "%s", t);
      struct buf b = { 0 };
      buf_puts(&b, "{\"text\":");
      buf_json_str(&b, t);
      buf_puts(&b, ",\"forward\":1,\"restart\":1}");
      ui_send("Lunaria.find", b.p, 1);
      free(b.p);
    }
  }
}

static void ui_render(int fbw, int fbh, void *user)
{
  (void)user;
  int x, y, w, h;
  luna_platform_get_window_rect(&x, &y, &w, &h);
  float s = w > 0 ? (float)fbw / (float)w : 1.0f;
  (void)fbh;
  if (s > 0.5f && fabsf(s - g_ui.scale) > 0.01f) {
    g_ui.scale = s;
    g_ui.t->sent_w = 0;
  }
}

static int ui_in_view(double y) {
  return y >= UI_BAR;
}

/* luna-ui's modifier mask as CDP's (alt 1, ctrl 2, meta 4, shift 8). */
static int ui_cdp_mods(int mods)
{
  return ((mods & LUNA_MOD_ALT) ? 1 : 0) | ((mods & LUNA_MOD_CONTROL) ? 2 : 0) |
         ((mods & LUNA_MOD_SUPER) ? 4 : 0) | ((mods & LUNA_MOD_SHIFT) ? 8 : 0);
}

/* Hands the system clipboard to the page, for a paste it may be asked for. */
static void ui_push_clipboard(void)
{
  char *c = luna_clipboard_get();
  struct buf b = { 0 };
  buf_puts(&b, "{\"text\":");
  buf_json_str(&b, c ? c : "");
  buf_puts(&b, "}");
  ui_send("Lunaria.setClipboard", b.p, 1);
  free(b.p);
  if (c) luna_clipboard_free(c);
}

/* ---------------------------------------------------------------- the page's right-click menu
 * The page process says what is under the pointer (link, picture, selection,
 * an editable field); the window draws the menu and carries out the choice. */
enum { MC_NONE, MC_BACK, MC_FWD, MC_RELOAD, MC_LINK_TAB, MC_LINK_COPY, MC_IMG_TAB, MC_IMG_COPY,
       MC_SEL_COPY, MC_SEL_SEARCH, MC_CUT, MC_COPY, MC_PASTE, MC_SELALL, MC_DESKTOP
     };

static void ui_menu_click(LunaElement *e);

static void ui_ctx_close(void)
{
  int host = ui_el("ctx");
  if (host >= 0) luna_remove_class(host, "on");
  for (int i = 0; i < 16; ++i) {
    free(g_ui.ctx_arg[i]);
    g_ui.ctx_arg[i] = NULL;
  }
  g_ui.ctx_open = 0;
  g_ui.ctx_n = 0;
  g_ui.ctx_id = 0;
}

static void ui_ctx_add(struct buf *html, int cmd, const char *label, const char *arg, int on)
{
  if (g_ui.ctx_n >= 16) return;
  int i = g_ui.ctx_n++;
  g_ui.ctx_cmd[i] = on ? cmd : MC_NONE;
  g_ui.ctx_arg[i] = arg ? lb_strdup(arg) : NULL;
  char *esc = ui_html_escape(label);
  buf_printf(html, "<div class=\"mi%s\" id=\"mi%d\">%s</div>", on ? "" : " off", i, esc);
  free(esc);
}

static void ui_ctx_sep(struct buf *html) {
  buf_puts(html, "<div class=\"msep\"></div>");
}

/* Open the menu for what the page reported. */
static void ui_ctx_show(const char *link, const char *image, const char *sel, int editable)
{
  int host = ui_el("ctx");
  if (host < 0) return;
  for (int i = 0; i < 16; ++i) {
    free(g_ui.ctx_arg[i]);
    g_ui.ctx_arg[i] = NULL;
  }
  g_ui.ctx_n = 0;
  struct buf h = { 0 };
  if (link && *link) {
    ui_ctx_add(&h, MC_LINK_TAB, "リンクを新しいタブで開く", link, 1);
    ui_ctx_add(&h, MC_LINK_COPY, "リンクのアドレスをコピー", link, 1);
    ui_ctx_sep(&h);
  }
  if (image && *image) {
    ui_ctx_add(&h, MC_IMG_TAB, "画像を新しいタブで開く", image, 1);
    ui_ctx_add(&h, MC_IMG_COPY, "画像のアドレスをコピー", image, 1);
    ui_ctx_sep(&h);
  }
  if (editable) {
    ui_ctx_add(&h, MC_CUT, "切り取り", NULL, 1);
    ui_ctx_add(&h, MC_COPY, "コピー", NULL, 1);
    ui_ctx_add(&h, MC_PASTE, "貼り付け", NULL, 1);
    ui_ctx_add(&h, MC_SELALL, "すべて選択", NULL, 1);
    ui_ctx_sep(&h);
  } else if (sel && *sel) {
    ui_ctx_add(&h, MC_SEL_COPY, "コピー", sel, 1);
    ui_ctx_add(&h, MC_SEL_SEARCH, "選択範囲を検索", sel, 1);
    ui_ctx_sep(&h);
  }
  struct ui_tab *t = g_ui.t;
  ui_ctx_add(&h, MC_BACK, "戻る", NULL, t->cur > 0);
  ui_ctx_add(&h, MC_FWD, "進む", NULL, t->cur + 1 < t->nhist);
  ui_ctx_add(&h, MC_RELOAD, "再読み込み", NULL, 1);
  ui_ctx_add(&h, MC_DESKTOP, t->desktop ? "モバイル版サイトに切り替え" : "PC版サイトに切り替え", NULL, 1);
  luna_dom_set_inner_html(host, h.p ? h.p : "");
  free(h.p);
  int x, y, w, ht;
  luna_platform_get_window_rect(&x, &y, &w, &ht);
  int mw = 240, mh = g_ui.ctx_n * 30 + 20;
  int px = (int)g_ui.ctx_x, py = (int)g_ui.ctx_y;
  if (px + mw > w) px = w - mw;
  if (py + mh > ht) py = ht - mh;
  if (px < 0) px = 0;
  if (py < 0) py = 0;
  char st[64];
  snprintf(st, sizeof st, "left:%dpx;top:%dpx;", px, py);
  luna_dom_set_attr(host, "style", st);
  for (int i = 0; i < g_ui.ctx_n; ++i) {
    char id[16];
    snprintf(id, sizeof id, "mi%d", i);
    luna_set_on_click(ui_el(id), ui_menu_click);
  }
  luna_add_class(host, "on");
  g_ui.ctx_open = 1;
  luna_app_request_redraw();
}

static void ui_menu_click(LunaElement *e)
{
  int idx = (int)(e - elements);
  for (int i = 0; i < g_ui.ctx_n; ++i) {
    char id[16];
    snprintf(id, sizeof id, "mi%d", i);
    if (ui_el(id) == idx) {
      g_ui.action = UA_MENU;
      g_ui.action_arg = i;
      return;
    }
  }
}

static void ui_key_chord(const char *key, int vk)
{
  char p[200];
  snprintf(p, sizeof p, "{\"type\":\"rawKeyDown\",\"key\":\"%s\",\"windowsVirtualKeyCode\":%d,\"modifiers\":2}", key, vk);
  ui_send("Input.dispatchKeyEvent", p, 1);
  snprintf(p, sizeof p, "{\"type\":\"keyUp\",\"key\":\"%s\",\"windowsVirtualKeyCode\":%d,\"modifiers\":2}", key, vk);
  ui_send("Input.dispatchKeyEvent", p, 1);
}

static void ui_menu_do(int i)
{
  if (i < 0 || i >= g_ui.ctx_n) return;
  int cmd = g_ui.ctx_cmd[i];
  char *arg = g_ui.ctx_arg[i] ? lb_strdup(g_ui.ctx_arg[i]) : NULL;
  ui_ctx_close();
  switch (cmd) {
  case MC_BACK:
    ui_go(-1);
    break;
  case MC_FWD:
    ui_go(1);
    break;
  case MC_RELOAD:
    ui_on_reload(NULL);
    break;
  case MC_DESKTOP:
    ui_toggle_desktop();
    break;
  case MC_LINK_TAB:
  case MC_IMG_TAB:
    if (arg) ui_tab_open(arg);
    break;
  case MC_LINK_COPY:
  case MC_IMG_COPY:
  case MC_SEL_COPY:
    if (arg) luna_clipboard_set(arg);
    break;
  case MC_SEL_SEARCH:
    if (arg) {
      char *u = ui_search_url(arg);
      ui_tab_open(u);
      free(u);
    }
    break;
  case MC_CUT:
    ui_key_chord("x", 88);
    break;
  case MC_COPY:
    ui_key_chord("c", 67);
    break;
  case MC_SELALL:
    ui_key_chord("a", 65);
    break;
  case MC_PASTE: {
    char *clip = luna_clipboard_get();
    if (clip && *clip) {
      struct buf b = { 0 };
      buf_puts(&b, "{\"text\":");
      buf_json_str(&b, clip);
      buf_puts(&b, "}");
      ui_send("Input.insertText", b.p, 1);
      free(b.p);
    }
    if (clip) luna_clipboard_free(clip);
    break;
  }
  default:
    break;
  }
  free(arg);
}

/* Ask the page what is under the pointer; the menu opens when it answers. */
static void ui_ctx_request(double wx, double wy)
{
  ui_ctx_close();
  char p[120];
  snprintf(p, sizeof p, "{\"x\":%.1f,\"y\":%.1f}", wx / g_ui.zoom, (wy - UI_BAR) / g_ui.zoom);
  g_ui.ctx_x = wx;
  g_ui.ctx_y = wy;
  g_ui.ctx_id = ui_send("Lunaria.contextInfo", p, 1);
}

static int ui_in_ctx_menu(double x, double y)
{
  int host = ui_el("ctx");
  if (host < 0) return 0;
  luna_dom_flush_restyle();
  for (int i = luna_element_at_point(x, y), g = 0; i >= 0 && g < 16; i = elements[i].parent_idx, ++g)
    if (i == host) return 1;
  return 0;
}

static unsigned ui_mouse(const char *type, double x, double y, int button, int clicks, int mods)
{
  char p[240];
  static const char *names[] = { "left", "right", "middle" };
  snprintf(p, sizeof p, "{\"type\":\"%s\",\"x\":%.1f,\"y\":%.1f,\"button\":\"%s\",\"clickCount\":%d,\"modifiers\":%d}",
           type, x / g_ui.zoom, (y - UI_BAR) / g_ui.zoom, button >= 0 && button < 3 ? names[button] : "none", clicks, ui_cdp_mods(mods));
  return ui_send("Input.dispatchMouseEvent", p, 1);
}

static int ui_mouse_button(int button, int action, int mods, double x, double y, void *user)
{
  (void)user;
  g_ui.hover_pending = 0;
  if (button == LUNA_MOUSE_BUTTON_LEFT && !ui_in_view(y)) {
    int u = ui_el("url");
    if (action == LUNA_PRESS) g_ui.url_click = u >= 0 && luna_focused_element() != u && (luna_dom_flush_restyle(), luna_element_at_point(x, y)) == u;
    else if (action == LUNA_RELEASE && g_ui.url_click) {
      g_ui.url_click = 0;
      luna_input_select_all(u);
    }
  }
  if (g_ui.ctx_open && action == LUNA_PRESS) {
    if (ui_in_ctx_menu(x, y)) return 0;                  /* a menu item takes the click */
    ui_ctx_close();
    return 1;
  }
  if (g_ui.ctx_open && ui_in_ctx_menu(x, y)) return 0;
  if (button == LUNA_MOUSE_BUTTON_RIGHT && ui_in_view(y)) {
    if (action == LUNA_PRESS) {
      ui_push_clipboard();
      ui_ctx_request(x, y);
    }
    return 1;                                           /* the menu is ours, not the page's */
  }
  if (action == LUNA_PRESS && ui_in_view(y)) {
    luna_focus_element(-1);          /* the page has the keyboard now */
    g_ui.pressed = 1;
    if (button == LUNA_MOUSE_BUTTON_RIGHT) ui_push_clipboard();
    ui_mouse("mousePressed", x, y, button, 1, mods);
    return 1;
  }
  if (action == LUNA_RELEASE && g_ui.pressed) {
    g_ui.pressed = 0;
    ui_mouse("mouseReleased", x, y, button, 1, mods);
    return 1;
  }
  return 0;
}

static int ui_mouse_move(double x, double y, void *user)
{
  (void)user;
  g_ui.mx = x;
  g_ui.my = y;
  g_ui.hover_pending = !g_ui.pressed && ui_in_view(y);
  if (g_ui.pressed && !g_ui.t->tx.len)
    ui_mouse("mouseMoved", x, y, 0, 0, 0);
  return 0;
}

/* Keep only the latest hover while a slow page handles the previous one. */
static void ui_hover_pump(void)
{
  struct ui_tab *t = g_ui.t;
  if (!g_ui.hover_pending || t->hover_id || t->tx.len || t->to < 0) return;
  g_ui.hover_pending = 0;
  t->hover_id = ui_mouse("mouseMoved", g_ui.mx, g_ui.my, -1, 0, 0);
}

static int ui_scroll(double dx, double dy, void *user)
{
  (void)user;
  if (!ui_in_view(g_ui.my)) return 0;
  struct ui_tab *t = g_ui.t;
  /* A notch is about 90 px; it is eased out over the next frames rather than
   * jumped, so scrolling looks continuous. */
  t->wheel_x += -dx * 90.0;
  t->wheel_y += -dy * 90.0;
  t->wheel_at_x = g_ui.mx;
  t->wheel_at_y = g_ui.my;
  return 1;
}

/* Keep one wheel command in flight so slow page handlers cannot queue a
 * batch that the renderer has to finish before publishing another frame. */
static void ui_wheel_pump(void)
{
  struct ui_tab *t = g_ui.t;
  if (t->wheel_id || t->tx.len || t->to < 0) return;
  if (fabs(t->wheel_x) < 0.5 && fabs(t->wheel_y) < 0.5) {
    t->wheel_x = t->wheel_y = 0.0;
    return;
  }
  double fx = t->wheel_x * 0.35, fy = t->wheel_y * 0.35;
  if (fabs(t->wheel_x) < 6.0) fx = t->wheel_x;           /* finish small remainders */
  if (fabs(t->wheel_y) < 6.0) fy = t->wheel_y;
  t->wheel_x -= fx;
  t->wheel_y -= fy;
  char p[200];
  snprintf(p, sizeof p, "{\"type\":\"mouseWheel\",\"x\":%.1f,\"y\":%.1f,\"deltaX\":%.2f,\"deltaY\":%.2f}",
           t->wheel_at_x / g_ui.zoom, (t->wheel_at_y - UI_BAR) / g_ui.zoom, fx / g_ui.zoom, fy / g_ui.zoom);
  t->wheel_id = ui_send("Input.dispatchMouseEvent", p, 1);
}

static int ui_page_has_keys(void)
{
  int f = luna_focused_element();
  return f != ui_el("url") && f != ui_el("find");
}

static int ui_key(int key, int scancode, int action, int mods, void *user)
{
  (void)scancode;
  (void)user;
  const int down = action != LUNA_RELEASE;
  const int ctrl = mods & (LUNA_MOD_CONTROL | LUNA_MOD_SUPER);
  if (down && key == LUNA_KEY_F12) {
    ui_shot_pictures();
    return 1;
  }
  if (down && g_ui.ctx_open && key == LUNA_KEY_ESCAPE) {
    ui_ctx_close();
    return 1;
  }
  /* tabs */
  if (down && ctrl && key == LUNA_KEY_T) {
    ui_tab_open("about:blank");
    luna_focus_element(ui_el("url"));
    return 1;
  }
  if (down && ctrl && key == LUNA_KEY_W) {
    ui_tab_close(g_active);
    return 1;
  }
  if (down && ctrl && g_ntabs > 1 &&
      (key == LUNA_KEY_TAB || key == LUNA_KEY_PAGE_DOWN || key == LUNA_KEY_PAGE_UP)) {
    int back = key == LUNA_KEY_PAGE_UP || (key == LUNA_KEY_TAB && (mods & LUNA_MOD_SHIFT));
    ui_tab_switch((g_active + (back ? g_ntabs - 1 : 1)) % g_ntabs);
    return 1;
  }
  if (down && ctrl && key >= LUNA_KEY_1 && key <= LUNA_KEY_9) {
    int n = key - LUNA_KEY_1;
    ui_tab_switch(key == LUNA_KEY_9 || n >= g_ntabs ? g_ntabs - 1 : n);
    return 1;
  }
  /* the browser's own keys first */
  if (down && ((ctrl && key == LUNA_KEY_L) || key == LUNA_KEY_F6)) {
    int u = ui_el("url");
    luna_focus_element(u);
    luna_input_select_all(u);
    return 1;
  }
  if (down && ctrl && key == LUNA_KEY_F) {                       /* find in page */
    int f = ui_el("find"), box = ui_el("findbox");
    if (box >= 0) luna_add_class(box, "on");
    g_ui.find_on = 1;
    if (f >= 0) {
      luna_focus_element(f);
      luna_input_select_all(f);
    }
    return 1;
  }
  if (down && ctrl && (key == LUNA_KEY_EQUAL || key == LUNA_KEY_KP_ADD || key == LUNA_KEY_MINUS ||
                       key == LUNA_KEY_KP_SUBTRACT || key == LUNA_KEY_0 || key == LUNA_KEY_KP_0)) {   /* zoom */
    static const float steps[] = { 0.25f, 0.33f, 0.5f, 0.67f, 0.75f, 0.8f, 0.9f, 1.0f, 1.1f, 1.25f, 1.5f, 1.75f, 2.0f, 2.5f, 3.0f, 4.0f, 5.0f };
    int n = (int)(sizeof steps / sizeof steps[0]), cur = 0;
    for (int i = 0; i < n; ++i) if (steps[i] <= g_ui.zoom + 0.001f) cur = i;
    if (key == LUNA_KEY_0 || key == LUNA_KEY_KP_0) g_ui.zoom = 1.0f;
    else if (key == LUNA_KEY_EQUAL || key == LUNA_KEY_KP_ADD) g_ui.zoom = steps[cur + 1 < n ? cur + 1 : cur];
    else g_ui.zoom = steps[cur > 0 ? cur - 1 : 0];
    char z[48];
    snprintf(z, sizeof z, "%d%%", (int)(g_ui.zoom * 100.0f + 0.5f));
    ui_status(g_ui.zoom == 1.0f ? NULL : z);
    return 1;
  }
  if (down && ctrl && (mods & LUNA_MOD_SHIFT) && key == LUNA_KEY_M) {   /* PC / mobile version */
    ui_toggle_desktop();
    ui_status(g_ui.t->desktop ? "PC\xe7\x89\x88\xe3\x82\xb5\xe3\x82\xa4\xe3\x83\x88" : "\xe3\x83\xa2\xe3\x83\x90\xe3\x82\xa4\xe3\x83\xab\xe7\x89\x88\xe3\x82\xb5\xe3\x82\xa4\xe3\x83\x88");
    return 1;
  }
  if (down && ((ctrl && key == LUNA_KEY_R) || key == LUNA_KEY_F5)) {
    ui_on_reload(NULL);
    return 1;
  }
  if (down && (mods & LUNA_MOD_ALT) && key == LUNA_KEY_LEFT) {
    ui_go(-1);
    return 1;
  }
  if (down && (mods & LUNA_MOD_ALT) && key == LUNA_KEY_RIGHT) {
    ui_go(1);
    return 1;
  }
  if (!ui_page_has_keys()) {
    if (luna_focused_element() == ui_el("find")) {
      if (down && key == LUNA_KEY_ENTER) {
        const char *t = luna_get_value(ui_el("find"));
        if (t && *t) {
          struct buf b = { 0 };
          buf_puts(&b, "{\"text\":");
          buf_json_str(&b, t);
          buf_printf(&b, ",\"forward\":%d}", (mods & LUNA_MOD_SHIFT) ? 0 : 1);
          ui_send("Lunaria.find", b.p, 1);
          free(b.p);
        }
        return 1;
      }
      if (down && key == LUNA_KEY_ESCAPE) {
        g_ui.find_on = 0;
        luna_remove_class(ui_el("findbox"), "on");
        ui_send("Lunaria.find", "{\"text\":\"\"}", 1);
        luna_focus_element(-1);
        return 1;
      }
      return 0;
    }
    if (down && key == LUNA_KEY_ENTER) {
      char *url = ui_typed_url(luna_get_value(ui_el("url")));
      if (url) {
        ui_navigate(url);
        free(url);
      }
      luna_focus_element(-1);
      return 1;
    }
    if (down && key == LUNA_KEY_ESCAPE) {
      if (g_ui.t->cur < g_ui.t->nhist) luna_set_value(ui_el("url"), ui_display_url(g_ui.t->hist[g_ui.t->cur]));
      luna_focus_element(-1);
      return 1;
    }
    return 0;                        /* typing in the address bar */
  }
  if (ctrl && key == LUNA_KEY_V) {      /* paste: the system clipboard, as typed text */
    if (down) {
      char *c = luna_clipboard_get();
      if (c && *c) {
        struct buf b = { 0 };
        buf_puts(&b, "{\"text\":");
        buf_json_str(&b, c);
        buf_puts(&b, "}");
        ui_send("Input.insertText", b.p, 1);
        free(b.p);
      }
      if (c) luna_clipboard_free(c);
    }
    return 1;
  }
  if (ctrl && key >= LUNA_KEY_A && key <= LUNA_KEY_Z) {      /* Ctrl+A, Ctrl+C, Ctrl+X ... */
    char p[200];
    snprintf(p, sizeof p, "{\"type\":\"%s\",\"key\":\"%c\",\"windowsVirtualKeyCode\":%d,\"modifiers\":%d}",
             down ? "rawKeyDown" : "keyUp", tolower(key), key, ui_cdp_mods(mods));
    ui_send("Input.dispatchKeyEvent", p, 1);
    return 1;
  }
  for (int i = 0; g_keys[i].name; ++i) {
    if (g_keys[i].key != key) continue;
    char p[200];
    snprintf(p, sizeof p, "{\"type\":\"%s\",\"key\":\"%s\",\"windowsVirtualKeyCode\":%d,\"modifiers\":%d}",
             down ? "rawKeyDown" : "keyUp", g_keys[i].name, g_keys[i].vk, ui_cdp_mods(mods));
    ui_send("Input.dispatchKeyEvent", p, 1);
    return 1;
  }
  return 0;
}

static int ui_char(unsigned int cp, void *user)
{
  (void)user;
  if (!ui_page_has_keys() || cp < 0x20) return 0;
  char utf8[5] = { 0 };
  if (cp < 0x80) utf8[0] = (char)cp;
  else if (cp < 0x800) {
    utf8[0] = (char)(0xc0 | cp >> 6);
    utf8[1] = (char)(0x80 | (cp & 63));
  }
  else if (cp < 0x10000) {
    utf8[0] = (char)(0xe0 | cp >> 12);
    utf8[1] = (char)(0x80 | ((cp >> 6) & 63));
    utf8[2] = (char)(0x80 | (cp & 63));
  }
  else {
    utf8[0] = (char)(0xf0 | cp >> 18);
    utf8[1] = (char)(0x80 | ((cp >> 12) & 63));
    utf8[2] = (char)(0x80 | ((cp >> 6) & 63));
    utf8[3] = (char)(0x80 | (cp & 63));
  }
  struct buf b = { 0 };
  buf_puts(&b, "{\"text\":");
  buf_json_str(&b, utf8);
  buf_puts(&b, "}");
  ui_send("Input.insertText", b.p, 1);
  free(b.p);
  return 1;
}

static void ui_shutdown(void *user)
{
  (void)user;
  for (int i = 0; i < g_ntabs; ++i) {
    ui_tab_free(g_tabs[i]);
    g_tabs[i] = NULL;
  }
  g_ntabs = 0;
  g_ui.t = NULL;
}

static int window_main(const char *url)
{
#ifdef __APPLE__
  /* ANGLE through EGL, like the page process: Cocoa's desktop GL and ANGLE's
   * GLES symbols cannot share one process */
  setenv("LUNA_GL", "es", 0);
#endif
  g_ui.start = lb_strdup(url);
  if (getenv("LUNA_BROWSER_DESKTOP") && atoi(getenv("LUNA_BROWSER_DESKTOP"))) g_ui_desktop = 1;
  LunaAppConfig cfg;
  memset(&cfg, 0, sizeof cfg);
  cfg.title = "Luna Browser";
  cfg.width = g_page.w;
  cfg.height = g_page.h;
  cfg.resizable = 1;
  cfg.vsync = 1;
  cfg.html = ui_html;
  cfg.css = ui_css;
  cfg.on_init = ui_init;
  cfg.on_frame = ui_frame;
  cfg.on_render = ui_render;
  cfg.on_shutdown = ui_shutdown;
  cfg.on_mouse_button = ui_mouse_button;
  cfg.on_mouse_move = ui_mouse_move;
  cfg.on_scroll = ui_scroll;
  cfg.on_key = ui_key;
  cfg.on_char = ui_char;
  cfg.frame_interval = 1.0 / 60.0;
  return luna_app_run(&cfg);
}
#endif

int main(int argc, char **argv)
{
  signal(SIGPIPE, SIG_IGN);
  g_page.w = 1024;
  g_page.h = 576;
  g_page.scale = 1.0f;
  int pipe_mode = 0, dump = 0;
  const char *shot = NULL, *url = NULL;
  double budget = 500;
  for (int i = 1; i < argc; ++i) {
    const char *a = argv[i];
    if (!strcmp(a, "--remote-debugging-pipe")) pipe_mode = 1;
    else if (!strcmp(a, "--mute-audio")) g_mute = 1;
    else if (!strcmp(a, "--screenshot")) shot = "screenshot.png";
    else if (!strncmp(a, "--screenshot=", 13)) shot = a + 13;
    else if (!strcmp(a, "--dump-dom")) dump = 1;
    else if (!strncmp(a, "--window-size=", 14)) sscanf(a + 14, "%d,%d", &g_page.w, &g_page.h);
    else if (!strncmp(a, "--force-device-scale-factor=", 28)) g_page.scale = (float)atof(a + 28);
    else if (!strncmp(a, "--virtual-time-budget=", 22)) budget = atof(a + 22);
    else if (!strncmp(a, "--user-data-dir=", 16)) {
      g_page.profile = lb_strdup(a + 16);
      mkdir(g_page.profile, 0700);
    } else if (!strncmp(a, "--user-agent=", 13)) snprintf(g_user_agent, sizeof g_user_agent, "%s", a + 13);
    else if (!strcmp(a, "-v") || !strcmp(a, "--verbose")) g_verbose = 1;
    else if (!strcmp(a, "-h") || !strcmp(a, "--help")) {
      usage();
      return 0;
    }
    else if (!strncmp(a, "--", 2)) LB_LOG("ignoring %s\n", a);   /* Chrome switches */
    else url = a;
  }
  if (getenv("LUNA_BROWSER_VERBOSE")) g_verbose = 1;
  g_t0 = lb_now_ms();
  if (pipe(g_wake) == 0) {
    fcntl(g_wake[0], F_SETFL, O_NONBLOCK);
    fcntl(g_wake[1], F_SETFL, O_NONBLOCK);
    fcntl(g_wake[0], F_SETFD, FD_CLOEXEC);
    fcntl(g_wake[1], F_SETFD, FD_CLOEXEC);
  }
#ifndef LB_NO_TLS
  (void)tls_context();       /* before any worker thread can race to it */
#endif
  char *start = arg_url(url ? url : "about:blank");
#ifdef LB_WINDOW
  if (!pipe_mode && !shot && !dump) return window_main(start);
#endif
  if (!pipe_mode && !shot && !dump) {
#ifndef LB_WINDOW
    fputs("luna-browser: built without a window (LB_WINDOW=1); use --screenshot, "
          "--dump-dom or --remote-debugging-pipe\n", stderr);
#endif
    usage();
    return 2;
  }
  if (headless_init() != 0) return 1;
  if (pipe_mode) {
    struct stat st;
    if (fstat(g_cdp_in, &st) != 0 || fstat(g_cdp_out, &st) != 0) {
      fputs("luna-browser: --remote-debugging-pipe needs fds 3 and 4\n", stderr);
      return 2;
    }
    page_load_html("", "about:blank");
    if (strcmp(start, "about:blank")) {
      g_page.nav_url = start;
      start = NULL;
    }
    free(start);
    return cdp_loop();
  }
  page_navigate(start);
  free(start);
  settle(budget);
  int rc = 0;
  if (dump) {
    struct buf b = { 0 };
    for (int i = 0; i < elem_count; ++i)
      if (el_node(i) && elements[i].parent_idx == -1 && !elements[i].dom_detached) html_of(i, &b, 1);
    printf("%s\n", b.p ? b.p : "");
    free(b.p);
  }
  if (shot) {
    size_t len = 0;
    /* Background pictures are only asked for when first painted: paint once,
     * wait for them, then take the picture. */
    for (int pass = 0; pass < 5; ++pass) {      /* a paint can start more pictures: until none are left */
      page_render();
      if (g_jobs_out == 0) break;
      settle(1500);
    }
    unsigned char *png = page_capture(&len, 0);
    FILE *f = png ? fopen(shot, "wb") : NULL;
    int written = f && len && fwrite(png, 1, len, f) == len;
    if (f && fclose(f) != 0) written = 0;
    if (written) fprintf(stderr, "luna-browser: wrote %s (%dx%d)\n", shot, g_page.w, g_page.h);
    else {
      fprintf(stderr, "luna-browser: screenshot failed (%s)\n", shot);
      rc = 1;
    }
    if (g_verbose) {
      int live = 0;
      for (int i = 0; i < elem_count; ++i) live += luna_dom_is_connected(i);
      fprintf(stderr, "luna-browser: %d elements, %d connected\n", elem_count, live);
    }
    free(png);
  }
  page_teardown();
  return rc;
}

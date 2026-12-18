/*
 * Copyright © 2026 Yuichiro Nakada / Project Lunaria
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#ifdef _WIN32
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#ifndef WINVER
#define WINVER _WIN32_WINNT
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#define _POSIX_C_SOURCE 200809L
#endif

#include "webview_cdp.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* Chromium's --remote-debugging-pipe uses NUL-terminated JSON messages.
 * Screenshot frames can be large; cap one message so a broken peer cannot
 * grow this buffer without bound. */
#define CDP_MAX_MESSAGE (32u * 1024u * 1024u)

static int cdp_write_all(struct lunaria_cdp *cdp, const char *data, size_t size)
{
  while (size) {
    ptrdiff_t n = cdp->write(cdp->context, data, size);
    if (n <= 0 || (size_t)n > size) return -1;
    data += n;
    size -= (size_t)n;
  }
  return 0;
}

int lunaria_cdp_send(struct lunaria_cdp *cdp, const char *json)
{
  if (!cdp || !cdp->write || !json) return -1;
  size_t length = strlen(json);
  return length < CDP_MAX_MESSAGE ? cdp_write_all(cdp, json, length + 1) : -1;
}

char *lunaria_cdp_receive(struct lunaria_cdp *cdp)
{
  int status;
  return lunaria_cdp_try_receive(cdp, &status);
}

char *lunaria_cdp_try_receive(struct lunaria_cdp *cdp, int *status)
{
  if (status) *status = -1;
  if (!cdp || !cdp->read || !status) return NULL;
  for (;;) {
    const unsigned char *end = cdp->used > cdp->scanned
        ? memchr(cdp->buffer + cdp->head + cdp->scanned, 0, cdp->used - cdp->scanned) : NULL;
    if (end) {
      const size_t consumed = (size_t)(end - cdp->buffer) - cdp->head + 1;
      char *message;
      /* Hand off large frames and keep only the smaller unread suffix. */
      size_t left = cdp->used - consumed;
      if (!cdp->head && consumed > 4096 && left < consumed) {
        size_t capacity = left && left < 4096 ? 4096 : left;
        unsigned char *rest = capacity ? malloc(capacity) : NULL;
        if (capacity && !rest) return NULL;
        if (left) memcpy(rest, cdp->buffer + consumed, left);
        message = (char *)cdp->buffer;
        cdp->buffer = rest;
        cdp->capacity = capacity;
      } else {
        message = malloc(consumed);
        if (!message) return NULL;
        memcpy(message, cdp->buffer + cdp->head, consumed);
        cdp->head = left ? cdp->head + consumed : 0;
      }
      cdp->used = left;
      cdp->scanned = 0;
      *status = 1;
      return message;
    }
    /* Compact a partial message only when another read is necessary. */
    if (cdp->head) {
      memmove(cdp->buffer, cdp->buffer + cdp->head, cdp->used);
      cdp->head = 0;
    }
    cdp->scanned = cdp->used;
    if (cdp->used >= CDP_MAX_MESSAGE) return NULL;
    if (cdp->used == cdp->capacity) {
      size_t next = cdp->capacity ? cdp->capacity * 2 : 4096;
      if (next > CDP_MAX_MESSAGE) next = CDP_MAX_MESSAGE;
      unsigned char *grown = realloc(cdp->buffer, next);
      if (!grown) return NULL;
      cdp->buffer = grown;
      cdp->capacity = next;
    }
    const ptrdiff_t n = cdp->read(cdp->context,
                                  cdp->buffer + cdp->used,
                                  cdp->capacity - cdp->used);
    if (n == -2) {
      *status = 0;
      return NULL;
    }
    if (n <= 0 || (size_t)n > cdp->capacity - cdp->used) return NULL;
    cdp->used += (size_t)n;
  }
}

void lunaria_cdp_close(struct lunaria_cdp *cdp)
{
  if (!cdp) return;
  free(cdp->buffer);
  cdp->buffer = NULL;
  cdp->head = cdp->scanned = cdp->used = cdp->capacity = 0;
}

/* ---- one page over the pipe ------------------------------------------ */

/* CDP envelopes are JSON. Walk strings structurally so an escaped quote or a
 * key in a string value cannot be mistaken for an envelope field. */
static const char *json_string_end(const char *p)
{
  if (*p++ != '"') return NULL;
  while (*p) {
    if (*p == '\\') {
      if (!p[1]) return NULL;
      p += 2;
    } else if (*p++ == '"') {
      return p;
    }
  }
  return NULL;
}

static const char *json_field(const char *json, const char *key)
{
  if (!json || !key) return NULL;
  const size_t key_len = strlen(key);
  for (const char *p = json; *p;) {
    if (*p != '"') {
      ++p;
      continue;
    }
    const char *end = json_string_end(p);
    if (!end) return NULL;
    const char *after = end;
    while (isspace((unsigned char)*after)) ++after;
    if ((size_t)(end - p - 2) == key_len &&
        memcmp(p + 1, key, key_len) == 0 && *after == ':') {
      ++after;
      while (isspace((unsigned char)*after)) ++after;
      return after;
    }
    p = end;
  }
  return NULL;
}

int lunaria_cdp_json_string(const char *json, const char *key,
                            char *out, size_t capacity)
{
  const char *p = json_field(json, key);
  if (!p || !out || !capacity || *p != '"') return -1;
  const char *end = json_string_end(p);
  if (!end) return -1;
  size_t n = 0;
  for (++p; p < end - 1; ++p) {
    unsigned char c = (unsigned char)*p;
    if (c == '\\') {
      c = (unsigned char)*++p;
      switch (c) {
      case 'n':
        c = '\n';
        break;
      case 'r':
        c = '\r';
        break;
      case 't':
        c = '\t';
        break;
      case 'b':
        c = '\b';
        break;
      case 'f':
        c = '\f';
        break;
      case '"':
      case '\\':
      case '/':
        break;
      default:
        return -1; /* CDP IDs are ASCII; no \u escaping needed. */
      }
    }
    if (n + 1 >= capacity) return -1;
    out[n++] = (char)c;
  }
  out[n] = 0;
  return 0;
}

/* End of one JSON value (any type) starting at p. */
static const char *json_value_end(const char *p)
{
  if (*p == '"') return json_string_end(p);
  if (*p == '{' || *p == '[') {
    int depth = 0;
    while (*p) {
      if (*p == '"') {
        p = json_string_end(p);
        if (!p) return NULL;
        continue;
      }
      if (*p == '{' || *p == '[') ++depth;
      else if (*p == '}' || *p == ']') {
        if (--depth == 0) return p + 1;
      }
      ++p;
    }
    return NULL;
  }
  while (*p && *p != ',' && *p != '}' && *p != ']' && !isspace((unsigned char)*p)) ++p;
  return p;
}

char *lunaria_cdp_json_raw(const char *json, const char *key)
{
  const char *p = json_field(json, key);
  const char *end = p ? json_value_end(p) : NULL;
  if (!end || end == p) return NULL;
  char *out = malloc((size_t)(end - p) + 1);
  if (!out) return NULL;
  memcpy(out, p, (size_t)(end - p));
  out[end - p] = 0;
  return out;
}

static void utf8_append(char **w, unsigned cp)
{
  char *p = *w;
  if (cp < 0x80) *p++ = (char)cp;
  else if (cp < 0x800) {
    *p++ = (char)(0xc0 | cp >> 6);
    *p++ = (char)(0x80 | (cp & 63));
  }
  else if (cp < 0x10000) {
    *p++ = (char)(0xe0 | cp >> 12);
    *p++ = (char)(0x80 | ((cp >> 6) & 63));
    *p++ = (char)(0x80 | (cp & 63));
  }
  else {
    *p++ = (char)(0xf0 | cp >> 18);
    *p++ = (char)(0x80 | ((cp >> 12) & 63));
    *p++ = (char)(0x80 | ((cp >> 6) & 63));
    *p++ = (char)(0x80 | (cp & 63));
  }
  *w = p;
}

char *lunaria_cdp_json_string_at(const char *p)
{
  const char *end = p && *p == '"' ? json_string_end(p) : NULL;
  if (!end) return NULL;
  char *out = malloc((size_t)(end - p) + 1), *w = out;
  if (!out) return NULL;
  for (++p; p < end - 1; ++p) {
    if (*p != '\\') {
      *w++ = *p;
      continue;
    }
    switch (*++p) {
    case 'n':
      *w++ = '\n';
      break;
    case 'r':
      *w++ = '\r';
      break;
    case 't':
      *w++ = '\t';
      break;
    case 'b':
      *w++ = '\b';
      break;
    case 'f':
      *w++ = '\f';
      break;
    case 'u': {
      unsigned cp = (unsigned)strtoul((char[5]) {
        p[1], p[2], p[3], p[4], 0
      }, NULL, 16);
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
      utf8_append(&w, cp);
      break;
    }
    default:
      *w++ = *p;
    }
  }
  *w = 0;
  return out;
}

char *lunaria_cdp_json_string_dup(const char *json, const char *key)
{
  return lunaria_cdp_json_string_at(json_field(json, key));
}

int lunaria_cdp_json_integer(const char *json, const char *key, long *out)
{
  const char *p = json_field(json, key);
  if (!p || !out) return -1;
  char *end;
  long value = strtol(p, &end, 10);
  if (end == p || (*end && *end != ',' && *end != '}' &&
                   !isspace((unsigned char)*end))) return -1;
  *out = value;
  return 0;
}

double lunaria_cdp_screencast_page_scale(const char *json)
{
  const char *p = json_field(json, "pageScaleFactor");
  if (!p) return 1.0;
  char *end;
  const double scale = strtod(p, &end);
  if (end == p || (*end && *end != ',' && *end != '}' &&
                   !isspace((unsigned char)*end)) || !isfinite(scale) || scale <= 0.0)
    return 1.0;
  return scale;
}

char *lunaria_cdp_json_quote(const char *value)
{
  if (!value) return NULL;
  size_t len = strlen(value);
  if (len > (SIZE_MAX - 3) / 6) return NULL;
  char *out = malloc(len * 6 + 3);
  if (!out) return NULL;
  char *p = out;
  *p++ = '"';
  static const char hex[] = "0123456789abcdef";
  for (const unsigned char *s = (const unsigned char *)value; *s; ++s) {
    unsigned char c = *s;
    if (c == '"' || c == '\\') {
      *p++ = '\\';
      *p++ = (char)c;
    }
    else if (c < 0x20) {
      *p++ = '\\';
      *p++ = 'u';
      *p++ = '0';
      *p++ = '0';
      *p++ = hex[c >> 4];
      *p++ = hex[c & 15];
    } else *p++ = (char)c;
  }
  *p++ = '"';
  *p = 0;
  return out;
}

static int base64_digit(unsigned char c)
{
  if (c >= 'A' && c <= 'Z') return c - 'A';
  if (c >= 'a' && c <= 'z') return c - 'a' + 26;
  if (c >= '0' && c <= '9') return c - '0' + 52;
  if (c == '+') return 62;
  if (c == '/') return 63;
  return -1;
}

unsigned char *lunaria_cdp_json_image(const char *json, size_t *length)
{
  if (length) *length = 0;
  const char *p = json_field(json, "data");
  if (!p || !length || *p++ != '"') return NULL;
  const char *end = strchr(p, '"');
  if (!end) return NULL;
  const size_t encoded = (size_t)(end - p);
  if (encoded < 4 || encoded % 4 || encoded / 4 > SIZE_MAX / 3)
    return NULL;
  const size_t capacity = encoded / 4 * 3;
  unsigned char *out = malloc(capacity);
  if (!out) return NULL;
  size_t used = 0;
  for (const char *s = p; s < end; s += 4) {
    int a = base64_digit((unsigned char)s[0]);
    int b = base64_digit((unsigned char)s[1]);
    int c = s[2] == '=' ? 0 : base64_digit((unsigned char)s[2]);
    int d = s[3] == '=' ? 0 : base64_digit((unsigned char)s[3]);
    if (a < 0 || b < 0 || c < 0 || d < 0 ||
        (s[2] == '=' && s[3] != '=') ||
        ((s[2] == '=' || s[3] == '=') && s + 4 != end)) {
      free(out);
      return NULL;
    }
    out[used++] = (unsigned char)((a << 2) | (b >> 4));
    if (s[2] != '=') out[used++] = (unsigned char)((b << 4) | (c >> 2));
    if (s[3] != '=') out[used++] = (unsigned char)((c << 6) | d);
  }
  *length = used;
  return out;
}

static char *wait_reply(struct lunaria_cdp_page *page, unsigned id)
{
  for (;;) {
    char *message = lunaria_cdp_receive(page->transport);
    if (!message) return NULL;
    long found;
    if (lunaria_cdp_json_integer(message, "id", &found) == 0 &&
        found == (long)id) return message;
    free(message); /* Initial about:blank events are superseded by navigate. */
  }
}

int lunaria_cdp_page_begin(struct lunaria_cdp_page *page,
                           struct lunaria_cdp *transport)
{
  if (!page || !transport) return -1;
  memset(page, 0, sizeof *page);
  page->transport = transport;
  page->next_id = 1;
  page->setup_id = page->next_id++;
  page->stage = 1;
  return lunaria_cdp_send(transport,
                          "{\"id\":1,\"method\":\"Target.createTarget\","
                          "\"params\":{\"url\":\"about:blank\"}}") == 0 ? 0 : -1;
}

int lunaria_cdp_page_poll(struct lunaria_cdp_page *page, char **message)
{
  if (message) *message = NULL;
  if (!page || !message || !page->transport || page->stage < 1) return -1;
  for (int i = 0; i < 32; ++i) {
    int read_status = -1;
    char *incoming = lunaria_cdp_try_receive(page->transport, &read_status);
    if (!incoming) return read_status < 0 ? -1 : 0;
    if (page->stage == 4) {
      *message = incoming;
      return 1;
    }
    long id = -1;
    int matching = lunaria_cdp_json_integer(incoming, "id", &id) == 0 &&
                   id == (long)page->setup_id;
    int failed = matching && json_field(incoming, "error");
    if (matching && !failed && page->stage == 1) {
      if (lunaria_cdp_json_string(incoming, "targetId", page->target_id,
                                  sizeof page->target_id) != 0) failed = 1;
      else {
        char command[512];
        page->setup_id = page->next_id++;
        snprintf(command, sizeof command,
                 "{\"id\":%u,\"method\":\"Target.attachToTarget\","
                 "\"params\":{\"targetId\":\"%s\",\"flatten\":true}}",
                 page->setup_id, page->target_id);
        failed = lunaria_cdp_send(page->transport, command) != 0;
        page->stage = 2;
      }
    } else if (matching && !failed && page->stage == 2) {
      if (lunaria_cdp_json_string(incoming, "sessionId", page->session_id,
                                  sizeof page->session_id) != 0) failed = 1;
      else {
        char command[320];
        page->setup_id = page->next_id++;
        snprintf(command, sizeof command,
                 "{\"id\":%u,\"sessionId\":\"%s\","
                 "\"method\":\"Page.enable\"}",
                 page->setup_id, page->session_id);
        failed = lunaria_cdp_send(page->transport, command) != 0;
        page->stage = 3;
      }
    } else if (matching && !failed && page->stage == 3) {
      page->stage = 4;
      free(incoming);
      return 2;
    }
    free(incoming);
    if (failed) return -1;
  }
  return 0;
}

int lunaria_cdp_page_open(struct lunaria_cdp_page *page,
                          struct lunaria_cdp *transport)
{
  if (!page || !transport) return -1;
  memset(page, 0, sizeof *page);
  page->transport = transport;
  page->next_id = 1;
  const unsigned create_id = page->next_id++;
  if (lunaria_cdp_send(transport,
                       "{\"id\":1,\"method\":\"Target.createTarget\","
                       "\"params\":{\"url\":\"about:blank\"}}") != 0) return -1;
  char *reply = wait_reply(page, create_id);
  char target[128];
  int ok = reply && lunaria_cdp_json_string(reply, "targetId", target,
           sizeof target) == 0;
  free(reply);
  if (!ok) return -1;

  char command[512];
  const unsigned attach_id = page->next_id++;
  snprintf(command, sizeof command,
           "{\"id\":%u,\"method\":\"Target.attachToTarget\","
           "\"params\":{\"targetId\":\"%s\",\"flatten\":true}}",
           attach_id, target);
  if (lunaria_cdp_send(transport, command) != 0) return -1;
  reply = wait_reply(page, attach_id);
  ok = reply && lunaria_cdp_json_string(reply, "sessionId",
                                        page->session_id,
                                        sizeof page->session_id) == 0;
  free(reply);
  if (!ok) return -1;

  const unsigned enable_id = page->next_id++;
  snprintf(command, sizeof command,
           "{\"id\":%u,\"sessionId\":\"%s\",\"method\":\"Page.enable\"}",
           enable_id, page->session_id);
  if (lunaria_cdp_send(transport, command) != 0) return -1;
  reply = wait_reply(page, enable_id);
  ok = reply && !json_field(reply, "error");
  free(reply);
  return ok ? 0 : -1;
}

int lunaria_cdp_page_navigate(struct lunaria_cdp_page *page, const char *url)
{
  if (!page || !page->transport || !page->session_id[0]) return -1;
  char *quoted = lunaria_cdp_json_quote(url);
  if (!quoted) return -1;
  size_t length = strlen(quoted) + strlen(page->session_id) + 128;
  char *command = malloc(length);
  if (!command) {
    free(quoted);
    return -1;
  }
  unsigned id = page->next_id++;
  snprintf(command, length,
           "{\"id\":%u,\"sessionId\":\"%s\",\"method\":\"Page.navigate\","
           "\"params\":{\"url\":%s}}",
           id, page->session_id, quoted);
  int status = lunaria_cdp_send(page->transport, command);
  if (!status) page->navigation_id = id;
  free(command);
  free(quoted);
  return status;
}

int lunaria_cdp_page_enable_fetch(struct lunaria_cdp_page *page)
{
  if (!page || !page->transport || !page->session_id[0]) return -1;
  char command[480];
  /* Documents (navigation offered to the WebViewClient) and the JavaScript
   * bridge's synchronous calls, which are answered here, never the network. */
  snprintf(command, sizeof command,
           "{\"id\":%u,\"sessionId\":\"%s\","
           "\"method\":\"Fetch.enable\","
           "\"params\":{\"patterns\":[{\"resourceType\":\"Document\"},"
           "{\"urlPattern\":\"https://" LUNARIA_CDP_BRIDGE_HOST "/*\"},"
           "{\"urlPattern\":\"file:///android_asset/*\"}]}}",
           page->next_id++, page->session_id);
  return lunaria_cdp_send(page->transport, command);
}

#define CDP_COMMAND_PREFIX "{\"id\":%u,\"sessionId\":\"%s\",\"method\":\"%s\",\"params\":"

/* All non-final blocks contain complete triples, so only the last can pad. */
static char *cdp_base64(char *out, const unsigned char *in, size_t n)
{
  static const char t[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  while (n >= 3) {
    unsigned v = (unsigned)in[0] << 16 | (unsigned)in[1] << 8 | in[2];
    *out++ = t[v >> 18];
    *out++ = t[v >> 12 & 63];
    *out++ = t[v >> 6 & 63];
    *out++ = t[v & 63];
    in += 3;
    n -= 3;
  }
  if (n) {
    unsigned v = (unsigned)in[0] << 16 | (n == 2 ? (unsigned)in[1] << 8 : 0);
    *out++ = t[v >> 18];
    *out++ = t[v >> 12 & 63];
    *out++ = n == 2 ? t[v >> 6 & 63] : '=';
    *out++ = '=';
  }
  return out;
}

static int cdp_fetch_response(struct lunaria_cdp_page *page,const char *request_id,
                               const char *mime,const void *body,size_t length,int cors)
{
  if (!page || !page->transport || !page->transport->write || !page->session_id[0] ||
      !request_id || !mime || (!body && length) || length > CDP_MAX_MESSAGE / 4 * 3) return -1;
  enum { BLOCK = 3 * 4096 };
  static const char suffix[] = "\"}}";
  const size_t encoded = (length + 2) / 3 * 4;
  char *quoted = lunaria_cdp_json_quote(request_id);
  char *type = lunaria_cdp_json_quote(mime);
  char *buf = NULL;
  int status = -1;
  if (!quoted || !type) goto done;
  size_t qlen = strlen(quoted), tlen = strlen(type);
  if (qlen > CDP_MAX_MESSAGE || tlen > CDP_MAX_MESSAGE - qlen) goto done;
  size_t header = qlen + tlen + sizeof page->session_id + 320;
  buf = malloc(header + (length > BLOCK ? BLOCK / 3 * 4 : encoded) + sizeof suffix);
  if (!buf) goto done;
  int n = snprintf(buf, header, CDP_COMMAND_PREFIX
           "{\"requestId\":%s,\"responseCode\":200,\"responseHeaders\":["
           "{\"name\":\"Content-Type\",\"value\":%s},"
           "{\"name\":\"Cache-Control\",\"value\":\"no-store\"}%s],\"body\":\"",
           page->next_id, page->session_id, "Fetch.fulfillRequest", quoted, type,
           cors ? ",{\"name\":\"Access-Control-Allow-Origin\",\"value\":\"*\"}" : "");
  if (n < 0 || (size_t)n >= header || (size_t)n + encoded + sizeof suffix > CDP_MAX_MESSAGE) goto done;
  ++page->next_id;
  const unsigned char *src = body;
  char *out = buf + n;
  while (length > BLOCK) {
    out = cdp_base64(out, src, BLOCK);
    if (cdp_write_all(page->transport, buf, (size_t)(out - buf))) goto done;
    out = buf;
    src += BLOCK;
    length -= BLOCK;
  }
  out = cdp_base64(out, src, length);
  memcpy(out, suffix, sizeof suffix);
  status = cdp_write_all(page->transport, buf, (size_t)(out - buf) + sizeof suffix);
done:
  free(buf);
  free(quoted);
  free(type);
  return status;
}

int lunaria_cdp_page_fetch_response(struct lunaria_cdp_page *page,const char *request_id,
                                     const char *mime,const void *body,size_t length)
{
  return cdp_fetch_response(page,request_id,mime,body,length,0);
}

int lunaria_cdp_page_fetch_fulfill(struct lunaria_cdp_page *page,const char *request_id,
                                   const char *body)
{
  if (!body) return -1;
  return cdp_fetch_response(page,request_id,"application/json",body,strlen(body),1);
}

int lunaria_cdp_page_fetch_continue(struct lunaria_cdp_page *page,
                                    const char *request_id)
{
  if (!page || !page->transport || !page->session_id[0] || !request_id) return -1;
  char *quoted = lunaria_cdp_json_quote(request_id);
  if (!quoted) return -1;
  size_t n = strlen(quoted) + strlen(page->session_id) + 128;
  char *command = malloc(n);
  if (!command) {
    free(quoted);
    return -1;
  }
  snprintf(command, n,
           "{\"id\":%u,\"sessionId\":\"%s\","
           "\"method\":\"Fetch.continueRequest\","
           "\"params\":{\"requestId\":%s}}",
           page->next_id++, page->session_id, quoted);
  int status = lunaria_cdp_send(page->transport, command);
  free(command);
  free(quoted);
  return status;
}

int lunaria_cdp_page_fetch_fail(struct lunaria_cdp_page *page,
                                const char *request_id)
{
  if (!page || !page->transport || !page->session_id[0] || !request_id) return -1;
  char *quoted = lunaria_cdp_json_quote(request_id);
  if (!quoted) return -1;
  size_t n = strlen(quoted) + strlen(page->session_id) + 128;
  char *command = malloc(n);
  if (!command) {
    free(quoted);
    return -1;
  }
  snprintf(command, n,
           "{\"id\":%u,\"sessionId\":\"%s\","
           "\"method\":\"Fetch.failRequest\","
           "\"params\":{\"requestId\":%s,\"errorReason\":\"Aborted\"}}",
           page->next_id++, page->session_id, quoted);
  int status = lunaria_cdp_send(page->transport, command);
  free(command);
  free(quoted);
  return status;
}

int lunaria_cdp_page_capture(struct lunaria_cdp_page *page,
                             unsigned *request_id)
{
  if (!page || !page->transport || !page->session_id[0]) return -1;
  char command[320];
  const unsigned id = page->next_id++;
  snprintf(command, sizeof command,
           "{\"id\":%u,\"sessionId\":\"%s\","
           "\"method\":\"Page.captureScreenshot\","
           "\"params\":{\"format\":\"png\"}}",
           id, page->session_id);
  if (lunaria_cdp_send(page->transport, command) != 0) return -1;
  if (request_id) *request_id = id;
  return 0;
}

int lunaria_cdp_page_mouse(struct lunaria_cdp_page *page,
                           int x, int y, int pressed,
                           unsigned *request_id)
{
  if (!page || !page->transport || !page->session_id[0]) return -1;
  char command[512];
  const unsigned id = page->next_id++;
  snprintf(command, sizeof command,
           "{\"id\":%u,\"sessionId\":\"%s\","
           "\"method\":\"Input.dispatchMouseEvent\","
           "\"params\":{\"type\":\"mouse%s\",\"x\":%d,\"y\":%d,"
           "\"button\":\"left\",\"clickCount\":1}}",
           id, page->session_id, pressed ? "Pressed" : "Released", x, y);
  if (lunaria_cdp_send(page->transport, command) != 0) return -1;
  if (request_id) *request_id = id;
  return 0;
}

int lunaria_cdp_page_touch(struct lunaria_cdp_page *page,
                           double x, double y, int action)
{
  if (!page || !page->transport || !page->session_id[0] ||
      (action != 1 && action != -1 && action != 0 && action != 2) ||
      !isfinite(x) || !isfinite(y)) return -1;
  char command[448];
  const unsigned id = page->next_id++;
  const char *type = action == 1 ? "touchStart" :
                     action == -1 ? "touchMove" : action==2 ? "touchCancel" : "touchEnd";
  if (action == 0 || action==2)
    snprintf(command, sizeof command,
             "{\"id\":%u,\"sessionId\":\"%s\","
             "\"method\":\"Input.dispatchTouchEvent\","
             "\"params\":{\"type\":\"%s\",\"touchPoints\":[]}}",
             id, page->session_id, type);
  else
    snprintf(command, sizeof command,
             "{\"id\":%u,\"sessionId\":\"%s\","
             "\"method\":\"Input.dispatchTouchEvent\","
             "\"params\":{\"type\":\"%s\","
             "\"touchPoints\":[{\"x\":%.9g,\"y\":%.9g}]}}",
             id, page->session_id, type, x, y);
  return lunaria_cdp_send(page->transport, command);
}

int lunaria_cdp_page_viewport(struct lunaria_cdp_page *page,
                              int width, int height)
{
  return lunaria_cdp_page_viewport_scaled(page, width, height, 1.0);
}

int lunaria_cdp_page_viewport_scaled(struct lunaria_cdp_page *page,
                                     int width, int height, double scale)
{
  if (!page || !page->transport || !page->session_id[0] ||
      width <= 0 || height <= 0 || width > 8192 || height > 8192) return -1;
  char command[384];
  const unsigned id = page->next_id++;
  snprintf(command, sizeof command,
           "{\"id\":%u,\"sessionId\":\"%s\","
           "\"method\":\"Emulation.setDeviceMetricsOverride\","
           "\"params\":{\"width\":%d,\"height\":%d,"
           "\"deviceScaleFactor\":%.4g,\"mobile\":true}}",
           id, page->session_id, width, height, scale > 0.0 ? scale : 1.0);
  if (lunaria_cdp_send(page->transport, command) != 0) return -1;
  snprintf(command, sizeof command,
           "{\"id\":%u,\"sessionId\":\"%s\","
           "\"method\":\"Emulation.setTouchEmulationEnabled\","
           "\"params\":{\"enabled\":true,\"maxTouchPoints\":1}}",
           page->next_id++, page->session_id);
  return lunaria_cdp_send(page->transport, command);
}

static int send_quoted(struct lunaria_cdp_page *page, const char *method,
                       const char *key, const char *value,
                       unsigned *request_id)
{
  if (!page || !page->transport || !page->session_id[0]) return -1;
  char *quoted = lunaria_cdp_json_quote(value);
  if (!quoted) return -1;
  size_t length = strlen(quoted) + strlen(page->session_id) + 160;
  char *command = malloc(length);
  if (!command) {
    free(quoted);
    return -1;
  }
  const unsigned id = page->next_id++;
  snprintf(command, length,
           "{\"id\":%u,\"sessionId\":\"%s\",\"method\":\"%s\","
           "\"params\":{\"%s\":%s}}",
           id, page->session_id, method, key, quoted);
  int status = lunaria_cdp_send(page->transport, command);
  free(command);
  free(quoted);
  if (status == 0 && request_id) *request_id = id;
  return status;
}

int lunaria_cdp_page_insert_text(struct lunaria_cdp_page *page,
                                 const char *value, unsigned *request_id)
{
  return send_quoted(page, "Input.insertText", "text", value, request_id);
}

int lunaria_cdp_page_key(struct lunaria_cdp_page *page,
                         const char *key, int virtual_code, int pressed, unsigned modifiers)
{
  if (!page || !page->transport || !page->session_id[0] ||
      !key || strlen(key) > 32 || virtual_code < 0) return -1;
  char command[384];
  snprintf(command, sizeof command,
           "{\"id\":%u,\"sessionId\":\"%s\","
           "\"method\":\"Input.dispatchKeyEvent\","
           "\"params\":{\"type\":\"key%s\",\"key\":\"%s\","
           "\"windowsVirtualKeyCode\":%d,\"modifiers\":%u}}",
           page->next_id++, page->session_id,
           pressed ? "Down" : "Up", key, virtual_code, modifiers & 15u);
  return lunaria_cdp_send(page->transport, command);
}

int lunaria_cdp_page_command(struct lunaria_cdp_page *page, const char *method,
                             const char *params_json, unsigned *request_id)
{
  if (!page || !page->transport || !page->session_id[0] || !method) return -1;
  if (!params_json) params_json = "{}";
  size_t length = strlen(params_json) + strlen(method) + strlen(page->session_id) + 96;
  char *command = malloc(length);
  if (!command) return -1;
  const unsigned id = page->next_id++;
  snprintf(command, length,
           CDP_COMMAND_PREFIX "%s}",
           id, page->session_id, method, params_json);
  int status = lunaria_cdp_send(page->transport, command);
  free(command);
  if (status == 0 && request_id) *request_id = id;
  return status;
}

int lunaria_cdp_page_eval(struct lunaria_cdp_page *page,
                          const char *expression, unsigned *request_id)
{
  char *quoted = lunaria_cdp_json_quote(expression);
  if (!quoted) return -1;
  size_t length = strlen(quoted) + 64;
  char *params = malloc(length);
  if (!params) {
    free(quoted);
    return -1;
  }
  /* By value: WebView.evaluateJavascript answers with the value's JSON. */
  snprintf(params, length, "{\"expression\":%s,\"returnByValue\":true}", quoted);
  int status = lunaria_cdp_page_command(page, "Runtime.evaluate", params, request_id);
  free(params);
  free(quoted);
  return status;
}

char *lunaria_cdp_page_receive(struct lunaria_cdp_page *page)
{
  return page && page->transport ? lunaria_cdp_receive(page->transport) : NULL;
}

/* Browser process and pipe transport */
#ifdef _WIN32
#include <wchar.h>

static wchar_t *utf8_to_wide(const char *s)
{
  int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, NULL, 0);
  if (!n) return NULL;
  wchar_t *wide = malloc((size_t)n * sizeof *wide);
  if (!wide || !MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                                    s, -1, wide, n)) {
    free(wide);
    return NULL;
  }
  return wide;
}

static ptrdiff_t host_read(void *context, void *dst, size_t size)
{
  struct lunaria_cdp_host *host = context;
  DWORD got = 0;
  if (host->nonblocking) {
    DWORD available = 0;
    if (!PeekNamedPipe((HANDLE)host->input_handle, NULL, 0, NULL,
                       &available, NULL)) return -1;
    if (!available) return -2;
    if (size > available) size = available;
  }
  if (size > 0x7fffffffU) size = 0x7fffffffU;
  return ReadFile((HANDLE)host->input_handle, dst, (DWORD)size, &got, NULL)
         ? (ptrdiff_t)got : -1;
}

int lunaria_cdp_host_set_nonblocking(struct lunaria_cdp_host *host)
{
  if (!host || !host->input_handle) return -1;
  host->nonblocking = 1;
  return 0;
}

static ptrdiff_t host_write(void *context, const void *src, size_t size)
{
  struct lunaria_cdp_host *host = context;
  DWORD sent = 0;
  if (size > 0x7fffffffU) size = 0x7fffffffU;
  return WriteFile((HANDLE)host->output_handle, src, (DWORD)size,
                   &sent, NULL) ? (ptrdiff_t)sent : -1;
}

int lunaria_cdp_host_open(struct lunaria_cdp_host *host,
                          const char *browser_binary,
                          const char *profile_dir)
{
  if (!host || !browser_binary || !*browser_binary ||
      !profile_dir || !*profile_dir) return -1;
  memset(host, 0, sizeof *host);
  wchar_t *browser = utf8_to_wide(browser_binary);
  wchar_t *profile = utf8_to_wide(profile_dir);
  if (!browser || !profile) goto fail;
  if (!CreateDirectoryW(profile, NULL) &&
      GetLastError() != ERROR_ALREADY_EXISTS) goto fail;

  SECURITY_ATTRIBUTES sa = { sizeof sa, NULL, TRUE };
  HANDLE child_read = NULL, parent_write = NULL;
  HANDLE parent_read = NULL, child_write = NULL;
  if (!CreatePipe(&child_read, &parent_write, &sa, 0)) goto fail;
  if (!CreatePipe(&parent_read, &child_write, &sa, 0)) goto pipe_fail;
  if (!SetHandleInformation(parent_read, HANDLE_FLAG_INHERIT, 0) ||
      !SetHandleInformation(parent_write, HANDLE_FLAG_INHERIT, 0))
    goto pipe_fail;

  /* Chromium adopts these two inherited handles as its CDP input/output. */
  const size_t command_chars = wcslen(browser) + wcslen(profile) + 256;
  wchar_t *command = malloc(command_chars * sizeof *command);
  if (!command) goto pipe_fail;
  int written = swprintf(command, command_chars,
                         L"\"%ls\" --headless --no-first-run --no-default-browser-check "
                         L"--remote-debugging-pipe "
                         L"--disable-blink-features=AutomationControlled "
                         L"--remote-debugging-io-pipes=%lu,%lu "
                         L"--user-data-dir=\"%ls\" about:blank",
                         browser, (unsigned long)(uintptr_t)child_read,
                         (unsigned long)(uintptr_t)child_write, profile);
  if (written < 0 || (size_t)written >= command_chars) {
    free(command);
    goto pipe_fail;
  }

  SIZE_T attribute_bytes = 0;
  (void)InitializeProcThreadAttributeList(NULL, 1, 0, &attribute_bytes);
  LPPROC_THREAD_ATTRIBUTE_LIST attributes = malloc(attribute_bytes);
  if (!attributes) {
    free(command);
    goto pipe_fail;
  }
  if (!InitializeProcThreadAttributeList(attributes, 1, 0,
                                         &attribute_bytes)) {
    free(attributes);
    free(command);
    goto pipe_fail;
  }
  HANDLE inherited[2] = { child_read, child_write };
  BOOL ready = UpdateProcThreadAttribute(attributes, 0,
                                         PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherited, sizeof inherited,
                                         NULL, NULL);
  STARTUPINFOEXW startup = { 0 };
  startup.StartupInfo.cb = sizeof startup;
  startup.lpAttributeList = attributes;
  PROCESS_INFORMATION process = { 0 };
  BOOL launched = ready && CreateProcessW(browser, command, NULL, NULL,
                                          TRUE, EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW, NULL, NULL,
                                          &startup.StartupInfo, &process);
  DeleteProcThreadAttributeList(attributes);
  free(attributes);
  free(command);
  if (!launched) goto pipe_fail;
  CloseHandle(process.hThread);
  CloseHandle(child_read);
  CloseHandle(child_write);
  free(browser);
  free(profile);
  host->input_handle = parent_read;
  host->output_handle = parent_write;
  host->process_handle = process.hProcess;
  host->cdp.context = host;
  host->cdp.read = host_read;
  host->cdp.write = host_write;
  return 0;

pipe_fail:
  if (child_read) CloseHandle(child_read);
  if (child_write) CloseHandle(child_write);
  if (parent_read) CloseHandle(parent_read);
  if (parent_write) CloseHandle(parent_write);
fail:
  free(browser);
  free(profile);
  return -1;
}

void lunaria_cdp_host_close(struct lunaria_cdp_host *host)
{
  if (!host) return;
  lunaria_cdp_close(&host->cdp);
  if (host->output_handle) CloseHandle((HANDLE)host->output_handle);
  if (host->input_handle) CloseHandle((HANDLE)host->input_handle);
  if (host->process_handle) {
    HANDLE process = (HANDLE)host->process_handle;
    if (WaitForSingleObject(process, 1000) == WAIT_TIMEOUT) {
      TerminateProcess(process, 1);
      WaitForSingleObject(process, INFINITE);
    }
    CloseHandle(process);
  }
  host->input_handle = host->output_handle = host->process_handle = NULL;
}

#else

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

static ptrdiff_t host_read(void *context, void *dst, size_t size)
{
  struct lunaria_cdp_host *host = context;
  ssize_t n;
  do {
    n = read(host->input_fd, dst, size);
  }
  while (n < 0 && errno == EINTR);
  if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) &&
      host->nonblocking) return -2;
  return (ptrdiff_t)n;
}

int lunaria_cdp_host_set_nonblocking(struct lunaria_cdp_host *host)
{
  if (!host || host->input_fd < 0) return -1;
  int flags = fcntl(host->input_fd, F_GETFL);
  if (flags < 0 || fcntl(host->input_fd, F_SETFL, flags | O_NONBLOCK) < 0)
    return -1;
  host->nonblocking = 1;
  return 0;
}

static ptrdiff_t host_write(void *context, const void *src, size_t size)
{
  struct lunaria_cdp_host *host = context;
  ssize_t n;
  do {
    n = write(host->output_fd, src, size);
  }
  while (n < 0 && errno == EINTR);
  return (ptrdiff_t)n;
}

int lunaria_cdp_host_open(struct lunaria_cdp_host *host,
                          const char *browser_binary,
                          const char *profile_dir)
{
  if (!host || !browser_binary || !*browser_binary ||
      !profile_dir || !*profile_dir) return -1;
  memset(host, 0, sizeof *host);
  host->input_fd = host->output_fd = -1;
  if (mkdir(profile_dir, 0700) != 0 && errno != EEXIST) return -1;

  int to_browser[2] = { -1, -1 }, from_browser[2] = { -1, -1 };
  if (pipe(to_browser) != 0) return -1;
  if (pipe(from_browser) != 0) goto fail;
  /* posix_spawn file actions are ordered.  Move the source descriptors above
   * the protocol's fixed 3/4 first, so an adddup2 cannot overwrite another
   * pipe end when pipe() happened to allocate 3, 4, 5 and 6. */
  const int child_input = fcntl(to_browser[0], F_DUPFD, 5);
  const int child_output = fcntl(from_browser[1], F_DUPFD, 5);
  if (child_input < 0 || child_output < 0) {
    if (child_input >= 0) close(child_input);
    if (child_output >= 0) close(child_output);
    goto fail;
  }
  posix_spawn_file_actions_t actions;
  if (posix_spawn_file_actions_init(&actions) != 0) {
    close(child_input);
    close(child_output);
    goto fail;
  }
  int ok = posix_spawn_file_actions_addclose(&actions, to_browser[0]);
  if (!ok) ok = posix_spawn_file_actions_addclose(&actions, to_browser[1]);
  if (!ok) ok = posix_spawn_file_actions_addclose(&actions, from_browser[0]);
  if (!ok) ok = posix_spawn_file_actions_addclose(&actions, from_browser[1]);
  if (!ok) ok = posix_spawn_file_actions_adddup2(&actions, child_input, 3);
  if (!ok) ok = posix_spawn_file_actions_adddup2(&actions, child_output, 4);
  if (!ok) ok = posix_spawn_file_actions_addclose(&actions, child_input);
  if (!ok) ok = posix_spawn_file_actions_addclose(&actions, child_output);

  const size_t profile_len = strlen(profile_dir);
  char *profile_arg = malloc(profile_len + sizeof "--user-data-dir=");
  if (!profile_arg) ok = ENOMEM;
  if (!ok) sprintf(profile_arg, "--user-data-dir=%s", profile_dir);
  char *argv[] = {
    (char *)browser_binary, "--headless", "--no-first-run",
    "--no-default-browser-check", "--remote-debugging-pipe",
    /* The pipe is how the emulator draws and feeds the page, not a script
     * driving it: like an app's WebView, the page is not "automation controlled". */
    "--disable-blink-features=AutomationControlled",
    profile_arg, "about:blank", NULL, NULL,
  };
  /* Chrome itself requires this when the emulator is run as root. */
  if (geteuid() == 0) argv[8] = "--no-sandbox";
  pid_t pid = -1;
  if (!ok) ok = posix_spawn(&pid, browser_binary, &actions, NULL,
                              argv, environ);
  free(profile_arg);
  posix_spawn_file_actions_destroy(&actions);
  close(child_input);
  close(child_output);
  if (ok) goto fail;

  close(to_browser[0]);
  close(from_browser[1]);
  host->input_fd = from_browser[0];
  host->output_fd = to_browser[1];
  host->process_id = (long)pid;
  host->cdp.context = host;
  host->cdp.read = host_read;
  host->cdp.write = host_write;
  return 0;
fail:
  if (to_browser[0] >= 0) close(to_browser[0]);
  if (to_browser[1] >= 0) close(to_browser[1]);
  if (from_browser[0] >= 0) close(from_browser[0]);
  if (from_browser[1] >= 0) close(from_browser[1]);
  return -1;
}

void lunaria_cdp_host_close(struct lunaria_cdp_host *host)
{
  if (!host) return;
  lunaria_cdp_close(&host->cdp);
  if (host->output_fd >= 0) close(host->output_fd);
  if (host->input_fd >= 0) close(host->input_fd);
  if (host->process_id > 0) {
    const pid_t pid = (pid_t)host->process_id;
    struct timespec delay = { .tv_sec = 0, .tv_nsec = 10000000 };
    for (int i = 0; i < 100; ++i) {
      if (waitpid(pid, NULL, WNOHANG) == pid) break;
      if (i == 99) {
        kill(pid, SIGTERM);
        (void)waitpid(pid, NULL, 0);
      } else {
        nanosleep(&delay, NULL);
      }
    }
  }
  host->input_fd = host->output_fd = -1;
  host->process_id = 0;
}

#endif

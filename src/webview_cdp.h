/*
 * Copyright © 2026 Yuichiro Nakada / Project Lunaria
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

/* Chrome DevTools Protocol pipe framing.  C11, with no browser or OS headers.
 * The platform launcher supplies byte-stream read/write callbacks. */
#ifndef LUNARIA_WEBVIEW_CDP_H
#define LUNARIA_WEBVIEW_CDP_H

#include <stddef.h>

typedef ptrdiff_t (*lunaria_cdp_read_fn)(void *context, void *dst, size_t size);
typedef ptrdiff_t (*lunaria_cdp_write_fn)(void *context, const void *src, size_t size);

struct lunaria_cdp {
  void *context;
  lunaria_cdp_read_fn read;
  lunaria_cdp_write_fn write;
  unsigned char *buffer;
  size_t used, capacity, scanned; /* unread bytes, allocation, checked prefix */
  size_t head; /* offset of the first unread byte */
};

/* The caller owns the returned NUL-terminated JSON message and frees it. */
char *lunaria_cdp_receive(struct lunaria_cdp *cdp);
/* Nonblocking read: returns one owned message, or NULL. *status is 1 for a
 * complete message, 0 when more bytes are needed, and -1 on EOF/error. The
 * read callback must return -2 for would-block. */
char *lunaria_cdp_try_receive(struct lunaria_cdp *cdp, int *status);
int lunaria_cdp_send(struct lunaria_cdp *cdp, const char *json);
void lunaria_cdp_close(struct lunaria_cdp *cdp);

/* ---- one page over the pipe ------------------------------------------ */

struct lunaria_cdp_page {
  struct lunaria_cdp *transport;
  char session_id[128];
  unsigned next_id;
  char target_id[128];
  unsigned setup_id;
  unsigned navigation_id; /* latest Page.navigate reply; older loads may be cancelled */
  int stage;
};

/* Creates and attaches to one browser page. These calls perform pipe I/O and
 * belong on a browser worker, never on the Android main looper. */
int lunaria_cdp_page_open(struct lunaria_cdp_page *page,
                          struct lunaria_cdp *transport);
/* Main-looper variant. The host must first enter nonblocking mode. poll()
 * returns 2 when setup finishes, 1 with an owned CDP message after setup,
 * 0 when no complete message is available, and -1 on transport/protocol error. */
int lunaria_cdp_page_begin(struct lunaria_cdp_page *page,
                           struct lunaria_cdp *transport);
int lunaria_cdp_page_poll(struct lunaria_cdp_page *page, char **message);
int lunaria_cdp_page_navigate(struct lunaria_cdp_page *page, const char *url);
int lunaria_cdp_page_capture(struct lunaria_cdp_page *page,
                             unsigned *request_id);
int lunaria_cdp_page_mouse(struct lunaria_cdp_page *page,
                           int x, int y, int pressed,
                           unsigned *request_id);
/* action: 1 down, -1 move, 0 up, 2 cancel. */
int lunaria_cdp_page_touch(struct lunaria_cdp_page *page,
                           double x, double y, int action);
int lunaria_cdp_page_insert_text(struct lunaria_cdp_page *page,
                                 const char *text, unsigned *request_id);
int lunaria_cdp_page_key(struct lunaria_cdp_page *page,
                         const char *key, int virtual_code, int pressed, unsigned modifiers);
int lunaria_cdp_page_eval(struct lunaria_cdp_page *page,
                          const char *expression, unsigned *request_id);
int lunaria_cdp_page_viewport(struct lunaria_cdp_page *page,
                              int width, int height);
/* width/height in CSS pixels; the page is rendered and captured at scale
 * device pixels per CSS pixel (Android: DisplayMetrics.density). */
int lunaria_cdp_page_viewport_scaled(struct lunaria_cdp_page *page,
                                     int width, int height, double scale);

/* Returns an owned CDP message. The worker must dispatch Page.loadEventFired,
 * frame events and other messages on the Android main looper as appropriate. */
char *lunaria_cdp_page_receive(struct lunaria_cdp_page *page);

/* Small JSON field helpers for CDP envelopes. A missing/malformed field fails.
 * String results are unescaped UTF-8. Duplicate keys return the first match. */
int lunaria_cdp_json_string(const char *json, const char *key,
                            char *out, size_t capacity);
int lunaria_cdp_json_integer(const char *json, const char *key, long *out);
double lunaria_cdp_screencast_page_scale(const char *json);
/* The raw JSON text of a field's value (owned), e.g. for a RemoteObject's
 * "value" handed on as JSON. */
char *lunaria_cdp_json_raw(const char *json, const char *key);
/* A string field, fully unescaped (\uXXXX included); owned. */
char *lunaria_cdp_json_string_dup(const char *json, const char *key);
/* The same for a JSON string literal starting at p. */
char *lunaria_cdp_json_string_at(const char *p);
/* Enables Fetch domain with Document-type navigation interception. */
/* Requests to this host are the page's synchronous JavaScript-interface calls. */
#define LUNARIA_CDP_BRIDGE_HOST "lunaria-bridge.invalid"
int lunaria_cdp_page_enable_fetch(struct lunaria_cdp_page *page);
/* Supplies inline document bytes at their original URL and origin. No CORS
 * permissions are added; MIME and byte length are explicit. */
int lunaria_cdp_page_fetch_response(struct lunaria_cdp_page *page,const char *request_id,
                                     const char *mime,const void *body,size_t length);
/* Answers a paused request with a 200 JSON body (CORS-open: the page is cross-origin). */
int lunaria_cdp_page_fetch_fulfill(struct lunaria_cdp_page *page, const char *request_id,
                                   const char *body);
/* Respond to a paused Fetch.requestPaused: let it proceed or abort it. */
int lunaria_cdp_page_fetch_continue(struct lunaria_cdp_page *page,
                                    const char *request_id);
int lunaria_cdp_page_fetch_fail(struct lunaria_cdp_page *page,
                                const char *request_id);
/* Any method on the page's session; params_json is an object (or NULL). */
int lunaria_cdp_page_command(struct lunaria_cdp_page *page, const char *method,
                             const char *params_json, unsigned *request_id);
char *lunaria_cdp_json_quote(const char *value);
/* Decode the base64 "data" field into the start of the message. Read any
 * metadata first. Returns the byte count or zero, consuming JSON either way. */
size_t lunaria_cdp_decode_image(char *json);

/* ---- the browser process (webview_cdp_host.c) --------------------- */
/* An installed Chromium-family browser, connected over its private CDP pipe.
 * Browser discovery belongs to the caller; the host never uses a personal
 * browser profile.  webview_cdp.h contains the platform-independent protocol.
 */


struct lunaria_cdp_host {
  struct lunaria_cdp cdp;
#ifdef _WIN32
  void *input_handle, *output_handle, *process_handle;
#else
  int input_fd, output_fd;
  long process_id;
#endif
  int nonblocking;
};

/* browser_binary must name the browser executable, not a shell wrapper which
 * may replace file descriptors 3 and 4.  profile_dir is a dedicated directory
 * for this emulated Android app.  Returns 0 on success. */
int lunaria_cdp_host_open(struct lunaria_cdp_host *host,
                          const char *browser_binary,
                          const char *profile_dir);
int lunaria_cdp_host_set_nonblocking(struct lunaria_cdp_host *host);
void lunaria_cdp_host_close(struct lunaria_cdp_host *host);

#endif

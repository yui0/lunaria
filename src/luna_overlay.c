/*
 * Copyright © 2026 Yuichiro Nakada / Project Lunaria
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

/*
 * See luna_boot.h for what this layer is and why it exists.
 *
 * luna-ui owns the window in every other program in this tree; here it must
 * not, because the window, the GL context and the input queue all belong to
 * the emulator.  LUNA_UI_NO_PLATFORM builds the engine without any host, which
 * is the configuration meant for exactly this: the caller keeps the context
 * current and calls luna_init/luna_update/luna_render itself.
 */

#define LUNA_UI_NO_PLATFORM
#include <limits.h>
#include <errno.h>
/* The file dialog the launcher's "Browse" opens is luna-ui's own
 * (luna-window.h): one implementation for every host OS instead of a native
 * chooser per platform.  Its code has to sit in the translation unit that
 * defines the engine. */
#define LUNA_UI_NANOSVG   /* vector drawables are handed over as SVG; nanosvg lives beside luna-ui */
#define LUNA_UI_IMPLEMENTATION
#include "luna-ui.h"
#define LUNA_WINDOW_IMPLEMENTATION
#if !defined(_WIN32)   /* its directory/volume code is POSIX; Windows falls back */
#define LUNA_WINDOW_FILE_DIALOG_IMPLEMENTATION
#endif
#include "luna-window.h"

#include <GLES2/gl2.h>
#define LUNA_GL_SNAPSHOT
#include "luna_boot.h"
#include <sys/stat.h>
#include <dirent.h>
#include "lunaria_os.h"
#include "dvm/dvm.h"
#include "arm_exec.h"
#include "jvm/jvm.h"

#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <EGL/egl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static bool  g_ready;          /* luna_init() has run against a live context */
static atomic_bool g_failed;         /* …and failed; do not retry every frame */
/* Published text is immutable. g_doc_lock protects the references held
 * by the publisher and the compositor, including during replacement. */
struct overlay_text {
  unsigned refs;
  char data[];
};
struct overlay_layer {
  struct overlay_text *html, *css;
};
static struct overlay_layer g_guest_layer, g_status_layer, g_ime_layer, g_toast_layer;
static struct overlay_layer g_service_layer, g_menu_layer, g_hud_layer;
static unsigned g_service_failures;
static struct { float x, y, w, h; bool valid; } g_service_close;   /* g_ptr_lock; set where the layout is known */
static atomic_uint_fast64_t g_service_until_ns;   /* the panel is guidance: it goes away on its own */
#define SERVICE_PANEL_NS 12000000000ull
static luna_overlay_menu_fn g_menu_fn;
static bool g_menu_modal;
static bool g_doc_dirty;
/* Producers and the presenter change this flag under g_doc_lock. Only the
 * idle check runs unlocked, before taking the next batch. */
static atomic_bool g_updates_pending;

static void overlay_mark_document_dirty(void)
{
  g_doc_dirty = true;
  atomic_store_explicit(&g_updates_pending, true, memory_order_release);
}

static char *g_changed_image_path;
enum { OVERLAY_IMAGE_KEY_SIZE = 64, OVERLAY_DIRTY_MAX = 4 };
struct overlay_rect { int x0, y0, x1, y1; };
struct overlay_image_update {
  struct overlay_image_update *next, *bucket_next;
  int width,height;
  unsigned char *rgba;
  struct overlay_image_store *store; /* Borrowed while queued, pinned during upload. */
  unsigned dirty_count; /* Zero means a full replacement or deletion. */
  unsigned bucket;
  char *key;
  struct overlay_rect dirty[]; /* Only partial updates need rectangle storage. */
};
static struct overlay_image_update *g_image_updates;
static bool  g_from_files;   /* LUNARIA_UI_TEST names an HTML file */
static int   g_w, g_h;
static double g_last_time;

/* SurfaceView CLEAR belongs to its window's buffer, never to the guest's
 * surface or to another Android window. Reuse one transparent GPU layer for
 * windows that need it; ordinary View windows keep the direct paint path. */
static bool g_surface_holes;
static GLuint g_window_fbo, g_window_tex, g_window_program;
static int g_window_w, g_window_h;

static void overlay_window_objects_forget(void)
{
  g_window_fbo = g_window_tex = g_window_program = 0;
  g_window_w = g_window_h = 0;
}

static void overlay_release_window_buffer(void)
{
  if (g_window_fbo) glDeleteFramebuffers(1, &g_window_fbo);
  if (g_window_tex) glDeleteTextures(1, &g_window_tex);
  g_window_tex = g_window_fbo = 0;
  g_window_w = g_window_h = 0;
}

static bool overlay_window_buffer(int w, int h)
{
  if (!g_window_program) {
    g_window_program = create_shader_program(
                         "layout(location=0) in vec2 pos; out vec2 uv;"
                         "void main(){uv=pos;gl_Position=vec4(pos*2.0-1.0,0.0,1.0);}",
                         "in vec2 uv; uniform sampler2D image; out vec4 color;"
                         "void main(){color=texture(image,uv);}", "Android window composite");
    if (!g_window_program) return false;
  }
  if (!g_window_fbo) glGenFramebuffers(1, &g_window_fbo);
  glBindFramebuffer(GL_FRAMEBUFFER, g_window_fbo);
  /* The attachment is private and stays complete until its storage changes. */
  if (g_window_w == w && g_window_h == h) return true;

  glActiveTexture(GL_TEXTURE0);
  if (!g_window_tex) {
    glGenTextures(1, &g_window_tex);
    glBindTexture(GL_TEXTURE_2D, g_window_tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                           GL_TEXTURE_2D, g_window_tex, 0);
  } else {
    glBindTexture(GL_TEXTURE_2D, g_window_tex);
  }
  glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
  if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
    overlay_release_window_buffer();
    return false;
  }
  g_window_w = w;
  g_window_h = h;
  return true;
}

static bool overlay_document_wrapper(const LunaElement *e)
{
  return luna_streq(e->type, "body") || luna_streq(e->type, "html") ||
         luna_streq(e->type, "head");
}

/* Only a background-filled rectangle followed by a coincident CLEAR and no
 * later paint can be discarded. This is the common SurfaceView-only Activity;
 * input/lifecycle still use its View tree and its parsed overlay document. */
static bool overlay_plain_box(const LunaElement *e)
{
  return !e->text[0] && !e->is_input && !e->has_shadow && !e->has_outline &&
         !e->has_gradient && !e->has_bg_image && !e->has_border_image &&
         !e->bg_layer_count && !e->has_backdrop_blur && !e->has_filter &&
         !e->border_width && !e->has_border_top && !e->has_border_right &&
         !e->has_border_bottom && !e->has_border_left && !e->mix_blend_mode &&
         !e->border_radius && !e->transform_rotate && e->cur_scale == 1 &&
         !e->overflow_x && !e->overflow_y && !e->anim_name[0];
}

static bool overlay_window_erased(int root)
{
  LunaElement *window = luna_element_at(root), *hole = NULL;
  if (!element_has_class(window, "root") || !overlay_plain_box(window)) return false;
  for (int i = root + 1; i < luna_element_count(); ++i) {
    if (!elem_is_self_or_descendant(i, root)) continue;
    if (hole) return false;
    hole = luna_element_at(i);
  }
  if (!hole || !hole->clear_before_paint || !luna_element_visible(hole->id_idx) ||
      hole->visibility_hidden || !overlay_plain_box(hole) || hole->cur_a != 0 ||
      hole->opacity != 1) return false;
  float wx, wy, ww, wh, hx, hy, hw, hh;
  if (!luna_element_bounds(root, &wx, &wy, &ww, &wh) ||
      !luna_element_bounds(hole->id_idx, &hx, &hy, &hw, &hh)) return false;
  return ww > 0 && wh > 0 && wx == hx && wy == hy && ww == hw && wh == hh;
}

static void overlay_render_windows(int w, int h)
{
  if (!g_surface_holes) {
    luna_render(w, h);
    return;
  }
  build_render_order();
  for (int ri = 0; ri < luna_element_count(); ++ri) {
    int root = render_order[ri];
    LunaElement *e = luna_element_at(root);
    if (overlay_document_wrapper(e)) continue;
    int parent = e->parent_idx;
    if (parent >= 0 && !overlay_document_wrapper(luna_element_at(parent))) continue;
    if (!luna_element_visible(root) || overlay_window_erased(root)) continue;
    bool hole = false;
    for (int i = 0; i < luna_element_count() && !hole; ++i)
      hole = luna_element_at(i)->clear_before_paint && elem_is_self_or_descendant(i, root);
    if (!hole) {
      luna_render_region(root, w, h, 0, 0, w, h);
      continue;
    }
    if (!overlay_window_buffer(w, h)) {
      fprintf(stderr, "[overlay] cannot allocate Android window buffer %dx%d\n", w, h);
      glBindFramebuffer(GL_FRAMEBUFFER, 0);
      continue;
    }
    glDisable(GL_SCISSOR_TEST);
    glClearColor(0, 0, 0, 0);
    glClear(GL_COLOR_BUFFER_BIT);
    luna_render_region(root, w, h, 0, 0, w, h);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, w, h);
    glDisable(GL_SCISSOR_TEST);
    glEnable(GL_BLEND);
    /* The window texture contains premultiplied RGB, including the alpha
     * accumulated by multiple translucent Views. Composite it exactly once. */
    glBlendFuncSeparate(GL_ONE, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    luna_use_program(g_window_program);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, g_window_tex);
    luna_bind_vao(g_rect_vao);
    glDrawArrays(GL_TRIANGLES, 0, 6);
    luna_bind_vao(0);
    glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
  }
}

/* The document is published by whichever guest thread runs the widget layer,
 * and consumed by the guest thread that swaps.  Those are different threads —
 * luna-ui has no locking of its own, so the handoff is a copied string under a
 * mutex and every luna_* call stays on the presenting thread. */
static pthread_mutex_t g_doc_lock = PTHREAD_MUTEX_INITIALIZER;
static bool g_native_input_focus;

/* Publish a single snapshot under g_doc_lock. Readers that only need
 * visibility or input routing never borrow pointers into a document. */
enum {
  VIEW_GUEST = 1, VIEW_BOOT = 2, VIEW_KEYS = 4, VIEW_IME = 8,
  VIEW_MODAL = 16, VIEW_OTHER = 32
};
static atomic_uint g_visible;

static void publish_layers_and_unlock(void)
{
  unsigned flags = 0;
  if (g_guest_layer.html) {
    flags |= VIEW_GUEST;
    if (!g_native_input_focus) flags |= VIEW_KEYS;
  } else if (g_status_layer.html) flags |= VIEW_BOOT;
  if (g_ime_layer.html) flags |= VIEW_IME;
  if (g_menu_layer.html && g_menu_modal) flags |= VIEW_MODAL;
  if (g_toast_layer.html || g_service_layer.html || g_menu_layer.html || g_hud_layer.html)
    flags |= VIEW_OTHER;
  atomic_store_explicit(&g_visible, flags, memory_order_release);
  pthread_mutex_unlock(&g_doc_lock);
}

static unsigned visible_layers(void)
{
  return g_failed ? 0 : atomic_load_explicit(&g_visible, memory_order_acquire);
}

/* luna_reset_document() frees every texture, host-uploaded ones included, and
 * a guest bitmap is only queued again when its pixels change.  Without a copy
 * here, the first republish after the upload (a dialog's second pass, the
 * input method, a toast) left a RecyclerView raster with no picture. */
/* While GL reads a frame, keep small edits in arrival order. The last
 * patch links to the first and records the total buffered byte count. */
struct overlay_patch {
  struct overlay_patch *next;
  size_t total;
  int x0, y0, x1, y1;
  unsigned char rgba[];
};

enum { IMAGE_IDLE, IMAGE_READING, IMAGE_PATCHED };
struct overlay_image_store {
  int width,height;
  atomic_uchar uploading;
  struct overlay_patch *last_patch;
  unsigned char *rgba;
  struct overlay_image_store *next;
  char key[];
};
enum { OVERLAY_IMAGE_BUCKETS = 64 };
static struct overlay_image_store *g_image_store[OVERLAY_IMAGE_BUCKETS];
static struct overlay_image_update *g_pending_images[OVERLAY_IMAGE_BUCKETS];
/* Writers hold g_doc_lock. A clear bit excludes both stored and queued
 * images. A set bit still requires a key lookup under the lock. */
static _Atomic uint64_t g_image_buckets;
_Static_assert(OVERLAY_IMAGE_BUCKETS <= 64, "image bucket mask");

static bool overlay_bucket_empty(unsigned bucket)
{
  return !(atomic_load_explicit(&g_image_buckets, memory_order_acquire) & (UINT64_C(1) << bucket));
}

static void overlay_set_bucket(unsigned bucket, bool occupied)
{
  uint64_t bit = UINT64_C(1) << bucket;
  uint64_t mask = atomic_load_explicit(&g_image_buckets, memory_order_relaxed);
  atomic_store_explicit(&g_image_buckets, occupied ? mask | bit : mask & ~bit, memory_order_release);
}

static unsigned overlay_image_bucket(const char *key)
{
  return dvm_str_hash(key) % OVERLAY_IMAGE_BUCKETS;
}


/* Caller holds g_doc_lock. The presenter alone removes stored images. */
static struct overlay_image_store **overlay_store_link(const char *key, unsigned bucket)
{
  struct overlay_image_store **link=&g_image_store[bucket];
  while(*link && strcmp((*link)->key,key)) link=&(*link)->next;
  return link;
}

static inline void overlay_argb_row(unsigned char *restrict dst, const uint32_t *src, size_t count)
{
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
  luna_swap_rb(dst, (const uint8_t *)src, count);
#else
  for (size_t x = 0; x < count; ++x) {
    uint32_t p = src[x];
    *dst++ = (unsigned char)(p >> 16);
    *dst++ = (unsigned char)(p >> 8);
    *dst++ = (unsigned char)p;
    *dst++ = (unsigned char)(p >> 24);
  }
#endif
}

static void overlay_convert_argb(unsigned char *restrict rgba,const uint32_t *pixels,int width,int height,
                                 int x0,int y0,int x1,int y1)
{
  for (int y = y0; y < y1; ++y)
    overlay_argb_row(rgba + 4*((size_t)(height-1-y)*width+x0),
                     pixels + (size_t)y*width+x0, (size_t)(x1-x0));
}

/* Caller holds g_doc_lock. Only queued images can still be overwritten. */
static struct overlay_image_update *overlay_pending_image(const char *key, unsigned bucket)
{
  struct overlay_image_update *u=g_pending_images[bucket];
  while(u && strcmp(u->key,key)) u=u->bucket_next;
  return u;
}

/* Layout must see queued resizes and deletions before the next presentation. */
bool luna_overlay_image_size(const char *key,int *width,int *height)
{
  unsigned bucket = overlay_image_bucket(key);
  if (overlay_bucket_empty(bucket)) return false;
  pthread_mutex_lock(&g_doc_lock);
  struct overlay_image_update *u=overlay_pending_image(key, bucket);
  struct overlay_image_store *st=u ? NULL : *overlay_store_link(key, bucket);
  bool found=u ? u->width>0 : st!=NULL;
  if(found) {
    *width=u ? u->width : st->width;
    *height=u ? u->height : st->height;
  }
  pthread_mutex_unlock(&g_doc_lock);
  return found;
}

static struct overlay_image_update *overlay_new_update(const char *key, unsigned bucket, int width, int height,
                                                       const struct overlay_rect *rect)
{
  size_t count = rect ? OVERLAY_DIRTY_MAX : 0;
  size_t length = strlen(key) + 1;
  struct overlay_image_update *u = calloc(1, sizeof *u + count * sizeof *u->dirty + length);
  if (!u) return NULL;
  u->key = (char *)(u->dirty + count);
  memcpy(u->key, key, length);
  if (rect) {
    u->dirty[0] = *rect;
    u->dirty_count = 1;
  }
  u->width=width;
  u->height=height;
  u->bucket=bucket;
  u->bucket_next=g_pending_images[bucket];
  g_pending_images[bucket]=u;
  if (!u->bucket_next && !g_image_store[bucket]) overlay_set_bucket(bucket, true);
  u->next=g_image_updates;
  g_image_updates=u;
  atomic_store_explicit(&g_updates_pending, true, memory_order_release);
  return u;
}

/* Preserve upload order and detach the lookup index with its queue. */
static struct overlay_image_update *overlay_take_images(void)
{
  struct overlay_image_update *images = g_image_updates;
  if (images) {
    g_image_updates = NULL;
    if (!images->next) g_pending_images[images->bucket] = NULL;
    else memset(g_pending_images, 0, sizeof g_pending_images);
  }
  return images;
}

static void overlay_fill_image(unsigned char *dst,int width,int height,const void *src,bool argb)
{
  if(argb) {
    overlay_convert_argb(dst,src,width,height,0,0,width,height);
    return;
  }
  const size_t row=(size_t)width*4;
  for(int y=0; y<height; ++y)
    memcpy(dst+row*(size_t)(height-1-y),(const uint8_t *)src+row*(size_t)y,row);
}

/* Build replacements outside the document lock. Recheck the queue after
 * conversion because the presenter may have taken the previous update. */
static bool overlay_replace_image(const char *key, unsigned bucket, int width, int height,
                                  const void *src, bool argb)
{
  unsigned char *rgba = NULL;
  if (src) {
    rgba = malloc((size_t)width * height * 4);
    if (!rgba) return false;
    overlay_fill_image(rgba, width, height, src, argb);
  }
  pthread_mutex_lock(&g_doc_lock);
  struct overlay_image_update *entry = overlay_pending_image(key, bucket);
  if (!entry) entry = overlay_new_update(key, bucket, width, height, NULL);
  if (!entry) {
    pthread_mutex_unlock(&g_doc_lock);
    free(rgba);
    return false;
  }
  unsigned char *old = entry->rgba;
  entry->rgba = rgba;
  entry->store = NULL;
  entry->width = width;
  entry->height = height;
  entry->dirty_count = 0;
  pthread_mutex_unlock(&g_doc_lock);
  free(old);
  luna_overlay_wake();
  return true;
}

static bool overlay_queue_image(const char *key, int width, int height, const void *src, bool argb)
{
  if (!key || !*key || strlen(key) >= OVERLAY_IMAGE_KEY_SIZE) return false;
  unsigned bucket = overlay_image_bucket(key);
  if (!src) return overlay_replace_image(key, bucket, width, height, NULL, argb);
  if (width <= 0 || height <= 0 || (size_t)width > SIZE_MAX / 4 / (size_t)height) return false;
  if (overlay_bucket_empty(bucket))
    return overlay_replace_image(key, bucket, width, height, src, argb);
  pthread_mutex_lock(&g_doc_lock);
  struct overlay_image_update *entry = overlay_pending_image(key, bucket);
  struct overlay_image_store *st = entry ? entry->store : *overlay_store_link(key, bucket);
  if (!entry && st && !st->uploading && st->width == width && st->height == height) {
    entry = overlay_new_update(key, bucket, width, height, NULL);
    if (entry) entry->store = st;
  }
  if (!entry || entry->width != width || entry->height != height || (st && st->uploading)) {
    pthread_mutex_unlock(&g_doc_lock);
    return overlay_replace_image(key, bucket, width, height, src, argb);
  }
  overlay_fill_image(st ? st->rgba : entry->rgba, width, height, src, argb);
  entry->dirty_count = 0;
  pthread_mutex_unlock(&g_doc_lock);
  luna_overlay_wake();
  return true;
}

bool luna_overlay_image_rgba(const char *key,int width,int height,const uint8_t *pixels)
{
  return pixels && overlay_queue_image(key,width,height,pixels,false);
}

bool luna_overlay_image_argb(const char *key,int width,int height,const uint32_t *pixels)
{
  return pixels && overlay_queue_image(key,width,height,pixels,true);
}
/* Source lifetime is serialized with acquisition, separately from the document
 * handoff. A pull may publish an image, so never hold g_doc_lock here. */
struct overlay_image_source {
  void *user;
  luna_overlay_image_pull_fn pull;
  void (*release)(void *);
  struct overlay_image_source *next;
  char key[];
};
static pthread_mutex_t g_source_lock=PTHREAD_MUTEX_INITIALIZER;
static struct overlay_image_source *g_image_sources;
static atomic_bool g_has_sources;

static void publish_sources_and_unlock(void)
{
  atomic_store_explicit(&g_has_sources, g_image_sources != NULL, memory_order_release);
  pthread_mutex_unlock(&g_source_lock);
}
/* Caller holds g_source_lock. */
static void overlay_source_unlink(struct overlay_image_source **link)
{
  struct overlay_image_source *e=*link;
  *link=e->next;
  if(e->release) e->release(e->user);
  free(e);
}
/* A NULL key clears all sources at shutdown. */
static void overlay_source_replace(const char *key,struct overlay_image_source *replacement)
{
  pthread_mutex_lock(&g_source_lock);
  struct overlay_image_source **link=&g_image_sources;
  while(*link) {
    if(!key || !strcmp((*link)->key,key)) {
      overlay_source_unlink(link);
      if(key) break;
    } else link=&(*link)->next;
  }
  if(replacement) {
    replacement->next=g_image_sources;
    g_image_sources=replacement;
  }
  publish_sources_and_unlock();
}
bool luna_overlay_image_source(const char *key,void *user,luna_overlay_image_pull_fn pull,
                               void (*release)(void *))
{
  if(!key || !*key || !pull) return false;
  size_t len=strnlen(key,96);
  if(len==96) return false;
  struct overlay_image_source *e=malloc(sizeof *e+len+1);
  if(!e) return false;
  memcpy(e->key,key,len+1);
  e->user=user;
  e->pull=pull;
  e->release=release;
  overlay_source_replace(key,e);
  luna_overlay_wake();
  return true;
}
void luna_overlay_image_sources_remove(void *user)
{
  if (!luna_overlay_has_image_sources()) return;
  pthread_mutex_lock(&g_source_lock);
  struct overlay_image_source **link=&g_image_sources;
  while(*link) {
    if((*link)->user==user) overlay_source_unlink(link);
    else link=&(*link)->next;
  }
  publish_sources_and_unlock();
}
bool luna_overlay_has_image_sources(void)
{
  return atomic_load_explicit(&g_has_sources, memory_order_acquire);
}
void luna_overlay_poll_image_sources(int64_t present_ns)
{
  if (!luna_overlay_has_image_sources()) return;
  pthread_mutex_lock(&g_source_lock);
  for(struct overlay_image_source *e=g_image_sources; e; e=e->next) e->pull(e->user,e->key,present_ns);
  pthread_mutex_unlock(&g_source_lock);
}
void luna_overlay_image_forget(const char *key)
{
  if(key && *key) {
    if (luna_overlay_has_image_sources()) overlay_source_replace(key,NULL);
    (void)overlay_queue_image(key,0,0,NULL,false);
  }
}

/* The presenter serializes store replacement. Producers may patch the
 * stored pixels under g_doc_lock while GL reads the original unlocked. */
static void overlay_store_image(struct overlay_image_update *u)
{
  if(u->store) {
    u->rgba=u->store->rgba;
    atomic_store_explicit(&u->store->uploading, IMAGE_READING, memory_order_relaxed);
    return;
  }
  unsigned bucket = u->bucket;
  struct overlay_image_store **link=overlay_store_link(u->key, bucket);
  struct overlay_image_store *entry=*link;
  if(!u->rgba) {
    if(entry) {
      *link=entry->next;
      free(entry->rgba);
      free(entry);
    }
    /* The detached batch is applied in bucket order. A later update
     * may still install a different image in this same bucket. */
    if (!u->bucket_next && !g_image_store[bucket]) overlay_set_bucket(bucket, false);
    return;
  }
  if(!entry) {
    entry=calloc(1,sizeof *entry+strlen(u->key)+1);
    if(!entry) return;
    strcpy(entry->key,u->key);
    *link=entry;
  }
  free(entry->rgba);
  entry->rgba=u->rgba;
  entry->width=u->width;
  entry->height=u->height;
  atomic_store_explicit(&entry->uploading, IMAGE_READING, memory_order_relaxed);
  u->store=entry;
}

static void overlay_drain_patches(struct overlay_image_store *st, unsigned char *dst)
{
  struct overlay_patch *last = st->last_patch;
  if (!last) return;
  struct overlay_patch *p = last->next;
  last->next = NULL;
  st->last_patch = NULL;
  while (p) {
    if (dst) {
      size_t row = (size_t)(p->x1 - p->x0) * 4;
      unsigned char *start = dst + ((size_t)p->y0 * st->width + p->x0) * 4;
      if (p->x1 - p->x0 == st->width)
        memcpy(start, p->rgba, row * (p->y1 - p->y0));
      else
        for (int y = 0; y < p->y1 - p->y0; ++y)
          memcpy(start + (size_t)y * st->width * 4, p->rgba + (size_t)y * row, row);
    }
    struct overlay_patch *next = p->next;
    free(p);
    p = next;
  }
}

/* The presenter owns the store list. Only a producer that staged a
 * concurrent edit can change the pinned pixels or leave patches to apply. */
static void overlay_end_upload(struct overlay_image_store *st, unsigned char *rgba)
{
  unsigned char expected = IMAGE_READING;
  if (atomic_compare_exchange_strong(&st->uploading, &expected, IMAGE_IDLE)) return;

  /* A full repaint already detached these pixels. Only pending patches
   * need the lock, and a repaint can still win while we wait for it. */
  if (expected == IMAGE_IDLE) {
    free(rgba);
    return;
  }
  pthread_mutex_lock(&g_doc_lock);
  overlay_drain_patches(st, st->rgba);
  bool replaced = st->rgba != rgba;
  atomic_store_explicit(&st->uploading, IMAGE_IDLE, memory_order_relaxed);
  pthread_mutex_unlock(&g_doc_lock);
  if (replaced) free(rgba);
}

static void overlay_finish_image(struct overlay_image_update *u)
{
  if (u->store) overlay_end_upload(u->store, u->rgba);
  else free(u->rgba);
  free(u);
}

static void overlay_upload_image_list(struct overlay_image_update *list, bool reparsed)
{
  /* Called with the GL context current and the document lock NOT held: the
   * queue was taken (and the store updated) under the lock; the uploads, the
   * long part, run unlocked. */
  while(list) {
    struct overlay_image_update *entry=list;
    list=entry->next;
    if (entry->dirty_count && (!reparsed || luna_has_texture(entry->key))) {
      for (unsigned i = 0; i < entry->dirty_count; ++i) {
        const struct overlay_rect *r = &entry->dirty[i];
        (void)luna_update_texture_rgba_rect(entry->key, entry->width, entry->height,
                                           entry->rgba, r->x0, r->y0, r->x1-r->x0, r->y1-r->y0);
      }
    } else if(entry->rgba) (void)luna_update_texture_rgba(entry->key,entry->width,entry->height,entry->rgba);
    else luna_invalidate_texture(entry->key);
    overlay_finish_image(entry);
  }
}

/* After a document reset: put every stored picture back. */
static void overlay_restore_images(void)
{
  /* Only the presenter adds or removes stores. Pin missing pictures
   * just for the transfer, leaving producers free to queue the next frame. */
  for (unsigned i = 0; i < OVERLAY_IMAGE_BUCKETS; ++i) {
    for (struct overlay_image_store *e = g_image_store[i]; e; e = e->next) {
      if (e->uploading || luna_has_texture(e->key)) continue;
      pthread_mutex_lock(&g_doc_lock);
      unsigned char *rgba = e->rgba;
      atomic_store_explicit(&e->uploading, IMAGE_READING, memory_order_relaxed);
      pthread_mutex_unlock(&g_doc_lock);
      (void)luna_update_texture_rgba(e->key, e->width, e->height, rgba);
      overlay_end_upload(e, rgba);
    }
  }
}

static bool overlay_contains(struct overlay_rect outer, struct overlay_rect inner)
{
  return outer.x0 <= inner.x0 && outer.y0 <= inner.y0 &&
         outer.x1 >= inner.x1 && outer.y1 >= inner.y1;
}

/* Only a full overwrite can move an older patch past overlapping edits.
 * Bound the search so a long stream of distinct tiles stays linear. */
static bool overlay_stage_patch(struct overlay_image_update *u, const uint32_t *pixels,
                                struct overlay_rect rect)
{
  struct overlay_image_store *st = u->store;
  int x0 = rect.x0, y0 = rect.y0, x1 = rect.x1, y1 = rect.y1;
  struct overlay_patch *p = st->last_patch;
  /* A merged dirty rectangle bounds every staged edit. A repaint covering
   * it can replace the whole ring, even if it only covers part of the frame. */
  bool replace = p && u->dirty_count == 1 && overlay_contains(rect, u->dirty[0]);
  struct overlay_patch *prev = replace ? NULL : p;
  for (int i = 0; i < 8 && prev && prev->next != p; ++i) {
    struct overlay_patch *tile = prev->next;
    if (tile->x0 == x0 && tile->y0 == y0 && tile->x1 == x1 && tile->y1 == y1) {
      prev->next = tile->next;
      tile->next = p->next;
      p->next = tile;
      tile->total = p->total;
      st->last_patch = p = tile;
      break;
    }
    prev = tile;
  }
  if (!p || x0 < p->x0 || y0 < p->y0 || x1 > p->x1 || y1 > p->y1) {
    size_t frame = (size_t)st->width * st->height * 4;
    size_t used = p && !replace ? p->total : 0;
    size_t bytes = (size_t)(x1 - x0) * (y1 - y0) * 4;
    /* Bound fragmented updates. Allow a small minimum for tiny textures. */
    size_t limit = frame < 4096 ? 4096 : frame;
    if (bytes == frame || limit - used < sizeof *p || bytes > limit - used - sizeof *p) {
      unsigned char *copy = malloc(frame);
      if (!copy) return false;
      if (bytes != frame) memcpy(copy, st->rgba, frame);
      /* A full repaint supersedes every queued patch. */
      overlay_drain_patches(st, bytes == frame ? NULL : copy);
      st->rgba = copy;
      atomic_store_explicit(&st->uploading, IMAGE_IDLE, memory_order_relaxed);
      overlay_convert_argb(copy, pixels, st->width, st->height,
                           x0, st->height - y1, x1, st->height - y0);
      return true;
    }
    bool reuse = replace && p->next == p;
    struct overlay_patch *next = realloc(reuse ? p : NULL, sizeof *next + bytes);
    if (!next) return false;
    if (replace) {
      if (!reuse) overlay_drain_patches(st, NULL);
      p = NULL;
    }
    *next = (struct overlay_patch){p ? p->next : next, used + sizeof *next + bytes,
                                   x0, y0, x1, y1};
    if (p) p->next = next;
    st->last_patch = p = next;
  }
  size_t stride = (size_t)(p->x1 - p->x0);
  for (int y = y0; y < y1; ++y) {
    size_t offset = (y - p->y0) * stride + (x0 - p->x0);
    const uint32_t *src = pixels + (size_t)(st->height - 1 - y) * st->width + x0;
    overlay_argb_row(p->rgba + 4 * offset, src, (size_t)(x1 - x0));
  }
  return true;
}

static struct overlay_rect overlay_bounds(struct overlay_rect a, struct overlay_rect b)
{
  if (b.x0 < a.x0) a.x0 = b.x0;
  if (b.y0 < a.y0) a.y0 = b.y0;
  if (b.x1 > a.x1) a.x1 = b.x1;
  if (b.y1 > a.y1) a.y1 = b.y1;
  return a;
}

static size_t overlay_area(struct overlay_rect r)
{
  return (size_t)(r.x1 - r.x0) * (r.y1 - r.y0);
}

/* Merge the cheapest pair until another GL call saves enough pixels.
 * Prefer one extra call over 4 KiB, and further calls over 16 KiB. */
static void overlay_mark_dirty(struct overlay_image_update *u, struct overlay_rect r)
{
  unsigned n = u->dirty_count;
  struct overlay_rect *d = u->dirty;
  for (unsigned i = 0; i < n; ++i)
    if (overlay_contains(d[i], r)) return;

  /* The extra rectangle lives on the stack only while choosing a pair. */
  struct overlay_rect pending[OVERLAY_DIRTY_MAX + 1];
  memcpy(pending, d, n * sizeof *d);
  pending[n++] = r;
  while (n > 1) {
    int64_t best = INT64_MAX;
    unsigned a = 0, b = 1;
    for (unsigned i = 0; i < n; ++i) {
      for (unsigned j = i + 1; j < n; ++j) {
        struct overlay_rect bounds = overlay_bounds(pending[i], pending[j]);
        int64_t cost = (int64_t)overlay_area(bounds) - (int64_t)overlay_area(pending[i])
                       - (int64_t)overlay_area(pending[j]);
        if (cost < best) { best = cost; a = i; b = j; }
      }
    }
    if (n <= OVERLAY_DIRTY_MAX && best > (n == 2 ? 1024 : 4096)) break;
    pending[a] = overlay_bounds(pending[a], pending[b]);
    pending[b] = pending[--n];
  }
  memcpy(d, pending, n * sizeof *d);
  u->dirty_count = n;
}

/* The picture under `key` changed only inside x0..x1, y0..y1 (rows from the top,
 * as `pixels` has them).  Only that part is converted and uploaded -- a
 * screen-sized raster repainted in a corner used to be converted and sent whole
 * every frame.  Falls back to the whole picture when neither the queue nor the store
 * has a matching picture to patch. */
bool luna_overlay_image_argb_rect(const char *key,int width,int height,const uint32_t *pixels,
                                  int x0,int y0,int x1,int y1)
{
  if(width<=0 || height<=0 || !pixels || !key || !*key) return false;
  if(x0<0) x0=0;
  if(y0<0) y0=0;
  if(x1>width) x1=width;
  if(y1>height) y1=height;
  if(x1<=x0 || y1<=y0) return true;
  if (strlen(key) >= OVERLAY_IMAGE_KEY_SIZE || (size_t)width > SIZE_MAX / 4 / (size_t)height)
    return false;
  unsigned bucket = overlay_image_bucket(key);
  if (overlay_bucket_empty(bucket))
    return overlay_replace_image(key, bucket, width, height, pixels, true);
  pthread_mutex_lock(&g_doc_lock);
  struct overlay_image_update *pending=overlay_pending_image(key, bucket);
  /* A queued replacement supersedes the store, even when it is a deletion. */
  if(pending && !pending->store) {
    bool patch=pending->rgba && pending->width==width && pending->height==height;
    if(patch) overlay_convert_argb(pending->rgba,pixels,width,height,x0,y0,x1,y1);
    pthread_mutex_unlock(&g_doc_lock);
    if(!patch) return overlay_replace_image(key, bucket, width, height, pixels, true);
    luna_overlay_wake();
    return true;
  }
  struct overlay_image_store *st=pending ? pending->store : *overlay_store_link(key, bucket);
  if(!st || !st->rgba || st->width!=width || st->height!=height) {
    pthread_mutex_unlock(&g_doc_lock);
    return overlay_replace_image(key, bucket, width, height, pixels, true);
  }
  struct overlay_rect rect = {x0, height-y1, x1, height-y0};
  bool full = !x0 && !y0 && x1 == width && y1 == height;
  bool first = !pending;
  if (first) {
    pending=overlay_new_update(key,bucket,width,height,full ? NULL : &rect);
    if(!pending) {
      pthread_mutex_unlock(&g_doc_lock);
      return overlay_replace_image(key, bucket, width, height, pixels, true);
    }
    pending->store=st;
  }
  /* If GL finished first, patch the stored pixels directly. */
  unsigned char state = atomic_load_explicit(&st->uploading, memory_order_acquire);
  if (state == IMAGE_READING)
    atomic_compare_exchange_strong(&st->uploading, &state, IMAGE_PATCHED);
  if (state != IMAGE_IDLE) {
    if (!overlay_stage_patch(pending, pixels, rect)) {
      pthread_mutex_unlock(&g_doc_lock);
      return false;
    }
  } else {
    overlay_convert_argb(st->rgba,pixels,width,height,x0,y0,x1,y1);
  }
  if (full) pending->dirty_count = 0;
  else if (!first && pending->dirty_count) overlay_mark_dirty(pending, rect);
  pthread_mutex_unlock(&g_doc_lock);
  luna_overlay_wake();
  return true;
}
void luna_overlay_image_changed(const char *path)
{
  if (!path || !*path) return;
  const size_t length = strlen(path) + 1;
  char *copy = malloc(length);
  if (!copy) return;
  memcpy(copy, path, length);
  pthread_mutex_lock(&g_doc_lock);
  free(g_changed_image_path);
  g_changed_image_path = copy;
  atomic_store_explicit(&g_updates_pending, true, memory_order_release);
  pthread_mutex_unlock(&g_doc_lock);
  luna_overlay_wake();
}

/* Pointer events arrive on the host's event thread (GLFW polls there) and
 * cannot touch luna-ui's hit-testing state from outside the presenting
 * thread, so they queue here and are replayed at the top of present(). */
struct overlay_pointer_event {
  double x, y;
  int action;
  long long event_ms;
};
static struct overlay_pointer_event g_ptr_queue[64];
static atomic_int g_ptr_count;
static pthread_mutex_t g_ptr_lock = PTHREAD_MUTEX_INITIALIZER;

static luna_overlay_click_fn g_click_fn;
static luna_overlay_scroll_fn g_scroll_fn;
static luna_overlay_web_pointer_fn g_web_pointer_fn;
static luna_overlay_web_char_fn g_web_char_fn;
static luna_overlay_web_key_fn g_web_key_fn;
static luna_overlay_web_text_fn g_web_text_fn;
static char g_web_pointer_capture[32];
static bool g_web_pointer_framework;
static char g_web_focus[32];
static luna_overlay_frame_fn g_frame_fn;

/* Hosted: the overlay is drawn by the window's compositor (luna_compositor.c)
 * into the context current on its own thread.  Nothing is borrowed, so there
 * is no context to switch to and no guest binding to hand back.  wake() tells
 * the compositor that something it draws changed. */
static atomic_bool g_hosted;
static pthread_t   g_host_thread;
static atomic_bool g_host_thread_set;
static void (*g_wake_fn)(void);

/* Hosted mode is declared before the compositor's thread exists, so that no
 * other thread can meanwhile bring luna-ui up in a context of its own: the
 * GL objects it would create there are not names in the compositor's
 * context, and drawing with them there drew one texture in place of another
 * over half the screen (Cross Worlds' notice dialog). */
void luna_overlay_set_hosted(bool hosted) {
  atomic_store(&g_hosted, hosted);
}

/* The compositor's thread, from its first frame on: the only thread that may
 * run the overlay once it is hosted. */
void luna_overlay_bind_host_thread(void)
{
  g_host_thread = pthread_self();
  atomic_store(&g_host_thread_set, true);
}
void luna_overlay_set_wake(void (*fn)(void)) {
  g_wake_fn = fn;
}
void luna_overlay_wake(void) {
  if (g_wake_fn) g_wake_fn();
}

/* luna-ui's input path asks the app runner to schedule a repaint.  With
 * LUNA_UI_NO_PLATFORM there is no runner, and the symbol is the embedder's to
 * supply: here the overlay is redrawn on the guest's own frame cadence, so
 * there is nothing to schedule. */
void luna_app_request_redraw(void) { }

/* eglGetProcAddress is only required to resolve *extension* entry points; for
 * core GL/GLES functions it may legally return NULL, and on some drivers it
 * does.  luna-ui keeps every entry point it loads in a pointer it null-checks
 * before calling, so a NULL there is silent: glActiveTexture_ was never
 * called, the glyph atlas was bound to whatever texture unit the guest had
 * left active, and the text shader — sampling unit 0 — drew nothing.  Every
 * untextured box still painted, which is why the UI looked complete apart from
 * having no text at all.  The emulator links libGLESv2, so the core names are
 * in the process and dlsym finds them. */
static void *overlay_get_proc(const char *name)
{
  void *p = (void *)eglGetProcAddress(name);
  if (!p) p = luna_os_library_symbol(NULL, name);
  if (getenv("LUNARIA_UI_TRACE_GLPROC")) {
#ifdef _WIN32
    const char *gles_module = "libGLESv2.dll", *gl_module = "opengl32.dll";
#else
    const char *gles_module = "libGLESv2.so.2", *gl_module = "libGL.so.1";
#endif
    void *es = luna_os_library_loaded_symbol(gles_module, name);
    void *gl = luna_os_library_loaded_symbol(gl_module, name);
    static int n;
    if (n++ < 24)
      fprintf(stderr, "[overlay] proc %-28s egl=%p default=%p "
                      "gles=%p gl=%p%s\n", name, (void *)eglGetProcAddress(name),
              luna_os_library_symbol(NULL, name), es, gl,
              (es && p != es) ? "  <== NOT the GLES symbol" : "");
  }
  return p;
}

/* Seconds since the overlay came up.  Zero-based rather than raw monotonic: a
 * CSS animation's timeline starts when the document appears, and a float
 * carrying the host's uptime has no precision left to resolve a frame. */
/* Where a present frame's wall clock goes.
 *
 * The emulator UI is composited inside the guest's own swap, on the host
 * thread that also runs the guest's GL work, so every microsecond spent here
 * is a microsecond the guest does not run.  "The overlay is expensive" is not
 * a statement anything can be done with; which of the four stages it is, is.
 * LUNARIA_OVERLAY_PROF=1 reports them. */
static uint64_t overlay_ns(void)
{
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static bool overlay_prof_on(void)
{
  static int on = -1;
  if (on < 0) on = getenv("LUNARIA_OVERLAY_PROF") != NULL;
  return on != 0;
}

static struct {
  uint64_t frames, bind_ns, parse_ns, render_ns, ime_ns, restore_ns, total_ns;
} g_prof;

static void overlay_prof_report(void)
{
  if (!g_prof.frames || (g_prof.frames % 300) != 0) return;
  const double f = (double)g_prof.frames;
  fprintf(stderr, "[overlay-prof] %llu presents, %.0f us each: "
                  "bind=%.0f parse=%.0f render=%.0f ime=%.0f restore=%.0f\n",
          (unsigned long long)g_prof.frames, (double)g_prof.total_ns / f / 1e3,
          (double)g_prof.bind_ns / f / 1e3, (double)g_prof.parse_ns / f / 1e3,
          (double)g_prof.render_ns / f / 1e3, (double)g_prof.ime_ns / f / 1e3,
          (double)g_prof.restore_ns / f / 1e3);
}

static double overlay_now(void)
{
  static double epoch;
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  double t = (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
  if (epoch == 0.0) epoch = t;
  return t - epoch;
}

/* LUNARIA_BOOT_DUMP=/path — write a PPM after each boot-card frame (QA only). */
static void overlay_maybe_dump_boot(int w, int h, bool status_only)
{
  static int frame_no;
  const char *dir = getenv("LUNARIA_BOOT_DUMP");
  if (!dir || !*dir || !status_only || w <= 0 || h <= 0) return;
  char path[512];
  snprintf(path, sizeof path, "%s/boot_%04d.ppm", dir, frame_no++);
  GLint alignment;
  glGetIntegerv(GL_PACK_ALIGNMENT, &alignment);
  glPixelStorei(GL_PACK_ALIGNMENT, 4);
  luna_snapshot_write(w, h, NULL, true, NULL, path);
  glPixelStorei(GL_PACK_ALIGNMENT, alignment);
}

/* The overlay used to share the guest's context and put its state back
 * afterwards, one binding at a time.  That approach cannot be finished: a
 * modern engine leaves far more set than is practical to enumerate, and the
 * failure it produced was silent and selective — every untextured box painted
 * correctly while the text pass drew nothing, with viewport, program, uniforms,
 * vertex buffer contents and attribute bindings all querying as correct.  The
 * overlay now runs in its own context (see overlay_context_create), so there is
 * no shared state to restore.
 */

/* Errors raised by the overlay's own draws.  They are drained either way, so
 * a mistake here can never surface later as a failure inside the guest. */
static void overlay_report_gl_errors(const char *where)
{
  static int reported;
  GLenum e;
  while ((e = glGetError()) != GL_NO_ERROR) {
    if (reported < 16) {
      fprintf(stderr, "[overlay] GL error 0x%04x at %s\n", (unsigned)e, where);
      ++reported;
    }
  }
}

/* The overlay's own context — not shared with the guest.
 *
 * Sharing put luna-ui's textures and programs into the guest's share group and
 * corrupted guest state in ways that only showed up as missing text.  A second
 * unshared ES2 context keeps the emulator UI completely separate; the same
 * window surface is bound briefly to draw, then handed back. */
static EGLDisplay g_ov_dpy = EGL_NO_DISPLAY;
static EGLContext g_ov_ctx = EGL_NO_CONTEXT;

/* Finds the EGLConfig a context was created with.  eglCreateContext needs one,
 * and the only handle onto it is the config id the context remembers. */
static bool overlay_config_by_id(EGLDisplay dpy, EGLint id, EGLConfig *out)
{
  const EGLint attrs[] = { EGL_CONFIG_ID, id, EGL_NONE };
  EGLint n = 0;
  return eglChooseConfig(dpy, attrs, out, 1, &n) && n == 1;
}

static bool overlay_config_of(EGLDisplay dpy, EGLContext ctx, EGLConfig *out)
{
  EGLint id = 0;
  if (!eglQueryContext(dpy, ctx, EGL_CONFIG_ID, &id)) return false;
  return overlay_config_by_id(dpy, id, out);
}

/* The config of the surface this overlay will actually be made current on.
 *
 * It used to take the config of whatever context happened to be current when
 * the overlay context was first created, which is not the same question: the
 * emulator has several contexts (the guest's, the bootstrap host one, the
 * per-engine ones) and they are not all built for the config the window
 * surface was created with.  When they differ, eglMakeCurrent answers
 * EGL_BAD_MATCH, and the recovery path destroys the context, recreates it and
 * marks the document dirty — a full reparse, and with it the 0x0502 that
 * follows a luna-ui render against names the destroyed context owned.
 *
 * Ask the surface. */
static bool overlay_config_of_surface(EGLDisplay dpy, EGLSurface surf,
                                      EGLConfig *out)
{
  EGLint id = 0;
  if (surf == EGL_NO_SURFACE) return false;
  if (!eglQuerySurface(dpy, surf, EGL_CONFIG_ID, &id)) return false;
  return overlay_config_by_id(dpy, id, out);
}

static bool overlay_context_create(void)
{
  EGLDisplay dpy = eglGetCurrentDisplay();
  EGLContext current = eglGetCurrentContext();
  EGLSurface draw = eglGetCurrentSurface(EGL_DRAW);
  if (dpy == EGL_NO_DISPLAY) return false;
  EGLConfig cfg;
  /* The surface first: that is what this context gets made current on, and
   * a context built for a different config cannot be. */
  if (overlay_config_of_surface(dpy, draw, &cfg)) {
    /* got it */
  } else if (current != EGL_NO_CONTEXT) {
    if (!overlay_config_of(dpy, current, &cfg)) return false;
  } else {
    const EGLint cfg_attrs[] = {
      EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
      EGL_SURFACE_TYPE, EGL_WINDOW_BIT | EGL_PBUFFER_BIT,
      EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8,
      EGL_NONE
    };
    EGLint n = 0;
    if (!eglChooseConfig(dpy, cfg_attrs, &cfg, 1, &n) || n < 1)
      return false;
  }
  /* Match the guest's GLES version when we can.  Preferring ES2 left the
   * overlay on a context that cannot run the ES3 entry points luna-ui and
   * the present path use (separate draw/read framebuffer binds, etc.), and
   * every rebind then logged GL_INVALID_OPERATION (0x0502) on render. */
  EGLint version = 3;
  if (current != EGL_NO_CONTEXT)
    (void)eglQueryContext(dpy, current, EGL_CONTEXT_CLIENT_VERSION, &version);
  if (version < 2) version = 2;
  const EGLint attrs[] = { EGL_CONTEXT_CLIENT_VERSION, version, EGL_NONE };
  EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, attrs);
  if (ctx == EGL_NO_CONTEXT && version != 2) {
    const EGLint es2[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
    ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, es2);
  }
  if (ctx == EGL_NO_CONTEXT) return false;
  g_ov_dpy = dpy;
  g_ov_ctx = ctx;
  return true;
}

/* The window surface's EGLConfig can change when the guest recreates its
 * context (boot card → UE GL).  An overlay context built against the old
 * config then fails eglMakeCurrent with EGL_BAD_MATCH (0x3009), so the dialog
 * never paints and queued clicks never drain — an invisible modal.  Rebuild
 * against the context that currently owns the surface. */
static bool overlay_context_rebind(void)
{
  EGLDisplay dpy = eglGetCurrentDisplay();
  if (dpy == EGL_NO_DISPLAY) return false;
  /* Do not luna_shutdown() here: the overlay context is not current (that is
   * why we are rebinding), and deleting its names against the guest's
   * context would free the wrong objects.  Destroying the context drops its
   * share-group resources with it. */
  if (g_ov_ctx != EGL_NO_CONTEXT) {
    eglDestroyContext(dpy, g_ov_ctx);
    g_ov_ctx = EGL_NO_CONTEXT;
  }
  g_ready = false;
  overlay_window_objects_forget();
  g_w = g_h = 0;
  if (!overlay_context_create()) return false;
  pthread_mutex_lock(&g_doc_lock);
  overlay_mark_document_dirty();
  pthread_mutex_unlock(&g_doc_lock);
  fprintf(stderr, "[overlay] rebuilt context for current surface config\n");
  return true;
}

/* The faces the overlay draws with.
 *
 * Left to itself luna-ui scans /usr/share/fonts and scores what it finds; on a
 * host whose only sans family is Liberation that scan comes back with
 * LiberationSans-Italic, and the whole emulator UI — dialogs and boot card
 * alike — renders in italic.  An oblique face is never the right answer for a
 * UI that did not ask for one, so name the faces we want and let the scan
 * answer only when none of them is installed. */
static unsigned char *overlay_read_file(const char *path, size_t *out_size)
{
  FILE *f = fopen(path, "rb");
  if (!f) return NULL;
  if (fseek(f, 0, SEEK_END) != 0) {
    fclose(f);
    return NULL;
  }
  long n = ftell(f);
  if (n <= 0) {
    fclose(f);
    return NULL;
  }
  rewind(f);
  unsigned char *buf = malloc((size_t)n);
  if (!buf) {
    fclose(f);
    return NULL;
  }
  size_t got = fread(buf, 1, (size_t)n, f);
  fclose(f);
  if (got != (size_t)n) {
    free(buf);
    return NULL;
  }
  if (out_size) *out_size = got;
  return buf;
}

static unsigned char *overlay_load_font(int role, size_t *out_size)
{
  static const char *const regular[] = {
    "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
    "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf",
    "/usr/share/fonts/truetype/noto/NotoSans-Regular.ttf",
    "/usr/share/fonts/TTF/DejaVuSans.ttf",
    NULL
  };
  static const char *const bold[] = {
    "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf",
    "/usr/share/fonts/truetype/liberation/LiberationSans-Bold.ttf",
    "/usr/share/fonts/truetype/noto/NotoSans-Bold.ttf",
    "/usr/share/fonts/TTF/DejaVuSans-Bold.ttf",
    NULL
  };
  static const char *const mono[] = {
    "/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf",
    "/usr/share/fonts/truetype/liberation/LiberationMono-Regular.ttf",
    "/usr/share/fonts/TTF/DejaVuSansMono.ttf",
    NULL
  };
  const char *const *list = NULL;
  switch (role) {
  case LUNA_FONT_REGULAR:
    list = regular;
    break;
  case LUNA_FONT_BOLD:
    list = bold;
    break;
  case LUNA_FONT_MONO:
    list = mono;
    break;
  /* CJK, symbols and brands have no sensible fixed path: let the scan answer
   * those, and the engine falls back cleanly when it finds none. */
  default:
    return NULL;
  }
  for (int i = 0; list[i]; ++i) {
    unsigned char *buf = overlay_read_file(list[i], out_size);
    if (buf) return buf;
  }
  return NULL;
}

/* luna-ui's own clock.
 *
 * With no platform the engine falls back to clock() — process CPU time — and
 * stamps every animation's start with it, while luna_update() is handed the
 * clock the embedder uses.  Those two disagreeing by the host's uptime made
 * every finite @keyframes animation read as already finished on its first
 * frame, and left the infinite ones at an arbitrary phase.  Supplying get_time
 * is what makes both ends of the comparison the same clock. */
static double overlay_platform_time(void) {
  return overlay_now();
}

/* The clipboard luna-ui edits against.
 *
 * luna-ui already implements Ctrl+C / Ctrl+X / Ctrl+V on a focused <input>;
 * what it needs is somewhere to put the text.  With no platform installed
 * those two hooks were NULL, so the shortcuts ran and did nothing — the
 * emulator's input method could be typed into but never pasted into, which is
 * exactly the case a coupon code or an account name is copied for.  Both ends
 * are the host's own clipboard, the same one the guest's ClipboardManager
 * uses, because a device has one clipboard. */
static void overlay_clipboard_set(const char *utf8)
{
  arm_exec_clipboard_set(utf8 ? utf8 : "");
}

/* luna-ui frees the result with free(), which is what arm_exec_clipboard_get
 * allocates with. */
static char *overlay_clipboard_get(void) {
  return arm_exec_clipboard_get();
}

void luna_overlay_prepare_platform(void)
{
  LunaPlatform platform;
  memset(&platform, 0, sizeof platform);
  platform.get_time = overlay_platform_time;
  platform.get_proc = overlay_get_proc;
  platform.load_font = overlay_load_font;
  platform.set_clipboard = overlay_clipboard_set;
  platform.get_clipboard = overlay_clipboard_get;
  platform.struct_size = (uint32_t)sizeof platform;
  luna_set_platform(&platform);
}

static bool overlay_start(int w, int h)
{
  if (g_ready) return true;
  if (g_failed) return false;

  luna_overlay_prepare_platform();

  /* The engine's shader set differs between desktop GL and GLES; ask the
   * context which one this is rather than assuming.  Lunaria runs on both:
   * a desktop driver through GLFW, and GLES on the console session. */
  const char *ver = (const char *)glGetString(GL_VERSION);
  bool es = ver && strstr(ver, "OpenGL ES") != NULL;
  luna_set_gles3(es ? 1 : 0);

  LunaInitConfig cfg = {
    .width = (float)w,
    .height = (float)h,
    .get_proc = overlay_get_proc,
    .frameless = 1,
  };
  if (!luna_init(&cfg)) {
    fprintf(stderr, "[overlay] luna_init failed — no emulator UI this run\n");
    g_failed = true;
    return false;
  }
  g_ready = true;
  g_w = w;
  g_h = h;
  g_last_time = overlay_now();
  fprintf(stderr, "[overlay] luna-ui up at %dx%d (%s, gles3=%d)\n", w, h,
          ver ? ver : "?", es ? 1 : 0);
  overlay_report_gl_errors("init");
  return true;
}

/* Which screen this present is drawing.
 *
 * The emulator's boot card and the application's frame are not two layers of
 * one picture: the card is what is on the display *instead of* the game,
 * while the game has nothing to show.  Compositing them together is what made
 * the card flicker against the first frames of the title — each of the two
 * producers swapped its own idea of the buffer, and the guest's document and
 * the card's animation were also being parsed into one luna-ui tree, so a
 * change to either restarted the other.
 *
 * So: one screen at a time, chosen here, and each present says which one it
 * is.  The card's own presenter asks for OV_BOOT; everything that composites
 * over a guest frame asks for OV_APP and is skipped while the card is up. */
enum { OV_BOOT, OV_APP };
static int g_screen = OV_APP;
static bool g_status_only;  /* Mode of the parsed document, under g_present_lock. */

static void overlay_text_release(struct overlay_text *text)
{
  if (text && !--text->refs) free(text);
}

/* Only unpublished buffers may grow. Published layers are immutable. */
static struct overlay_text *overlay_text_resize(struct overlay_text *text, size_t size)
{
  if (size > SIZE_MAX - sizeof *text) return NULL;
  text = realloc(text, sizeof *text + size);
  if (text) text->refs = 1;
  return text;
}

static struct overlay_text *overlay_text_copy(const char *value)
{
  if (!value) return NULL;
  size_t size = strlen(value) + 1;
  struct overlay_text *text = overlay_text_resize(NULL, size);
  if (text) memcpy(text->data, value, size);
  return text;
}

static bool overlay_text_set(struct overlay_text **slot, const char *value)
{
  struct overlay_text *old = *slot, *next = NULL;
  if (!value && !old) return false;
  if (value) {
    if (old && !strcmp(old->data, value)) return false;
    next = overlay_text_copy(value);
    if (!next) return false;
  }
  *slot = next;
  overlay_text_release(old);
  return true;
}

static struct overlay_layer overlay_layer_hold(struct overlay_layer layer)
{
  if (layer.html) ++layer.html->refs;
  if (layer.css) ++layer.css->refs;
  return layer;
}

static void overlay_layer_release(struct overlay_layer layer)
{
  overlay_text_release(layer.html);
  overlay_text_release(layer.css);
}

static void overlay_layer_parse(struct overlay_layer layer)
{
  if (!layer.html) return;
  if (layer.css) luna_parse_css(layer.css->data);
  luna_parse_html(layer.html->data);
}

/* Positions the guest changed without republishing the document (a scroll, an
 * offsetTopAndBottom): absolute left/top per element id, applied to the live
 * tree by the presenting thread. A republish supersedes them. */
struct overlay_move {
  uint32_t next, bucket_next;
  float left, top;
  char id[];
};
/* One allocation per batch. Byte offsets survive realloc and zero ends
 * both lists. The presenter owns the detached buffer until it is drawn. */
struct overlay_moves {
  unsigned char *data;
  uint32_t head, used, capacity;
};
enum { OVERLAY_MOVE_BUCKETS = 64 };
static struct overlay_moves g_moves;
static uint32_t g_move_buckets[OVERLAY_MOVE_BUCKETS];
/* Scroll frames generally update the same views. Keep just a size hint. */
static uint32_t g_move_hint;

static struct overlay_move *move_at(struct overlay_moves moves, uint32_t offset)
{
  return offset ? (struct overlay_move *)(moves.data + offset) : NULL;
}

static struct overlay_moves overlay_take_moves(void)
{
  struct overlay_moves moves = g_moves;
  if (moves.head) {
    g_move_hint = moves.used < 65536 ? moves.used : 65536;
    g_moves = (struct overlay_moves){0};
    memset(g_move_buckets, 0, sizeof g_move_buckets);
  }
  return moves;
}

static struct overlay_move *overlay_add_move(const char *id, size_t len, unsigned bucket)
{
  const uint32_t align = _Alignof(struct overlay_move);
  uint32_t offset = g_moves.used ? g_moves.used : align;
  uint32_t size = (sizeof(struct overlay_move) + len + 1 + align - 1) / align * align;
  if (offset > UINT32_MAX - size) return NULL;
  uint32_t need = offset + size;
  if (need > g_moves.capacity) {
    uint64_t grown = (uint64_t)g_moves.capacity * 3 / 2;
    uint32_t cap = !g_moves.capacity ? g_move_hint :
                   grown > UINT32_MAX ? UINT32_MAX : (uint32_t)grown;
    if (cap < need) cap = need;
    unsigned char *data = realloc(g_moves.data, cap);
    if (!data && cap > need) {
      cap = need;
      data = realloc(g_moves.data, cap);
    }
    if (!data) return NULL;
    g_moves.data = data;
    g_moves.capacity = cap;
  }
  struct overlay_move *m = move_at(g_moves, offset);
  m->next = g_moves.head;
  m->bucket_next = g_move_buckets[bucket];
  memcpy(m->id, id, len + 1);
  g_moves.used = need;
  g_moves.head = g_move_buckets[bucket] = offset;
  atomic_store_explicit(&g_updates_pending, true, memory_order_release);
  return m;
}

bool luna_overlay_move(const char *id, float left, float top)
{
  if (!id || !*id) return false;
  size_t len = strnlen(id, 32);
  if (len == 32 || !(atomic_load_explicit(&g_visible, memory_order_acquire) & VIEW_GUEST)) return false;
  pthread_mutex_lock(&g_doc_lock);
  if (!g_guest_layer.html || g_doc_dirty) {
    pthread_mutex_unlock(&g_doc_lock);
    return false;
  }
  struct overlay_move *m = move_at(g_moves, g_moves.head);
  if (!m || strcmp(m->id, id)) {
    unsigned bucket = dvm_str_hash(id) % OVERLAY_MOVE_BUCKETS;
    m = move_at(g_moves, g_move_buckets[bucket]);
    while (m && strcmp(m->id, id)) m = move_at(g_moves, m->bucket_next);
    if (!m) m = overlay_add_move(id, len, bucket);
    if (!m) {
      pthread_mutex_unlock(&g_doc_lock);
      return false;
    }
  }
  m->left = left;
  m->top = top;
  pthread_mutex_unlock(&g_doc_lock);
  luna_overlay_wake();
  return true;
}

void luna_overlay_set_document(const char *html, const char *css)
{
  pthread_mutex_lock(&g_doc_lock);
  /* Keep focus, the caret and animations across unchanged invalidations. */
  bool changed = overlay_text_set(&g_guest_layer.html, html);
  if (css) changed |= overlay_text_set(&g_guest_layer.css, css);
  if (!changed) {
    pthread_mutex_unlock(&g_doc_lock);
    return;
  }
  overlay_mark_document_dirty();
  free(overlay_take_moves().data);
  publish_layers_and_unlock();
  luna_overlay_wake();
}

/* Status and IME updates may reuse their stylesheet. A toast supplies
 * its own style each time. Only reparse the screen containing the layer. */
static void overlay_set_layer(struct overlay_layer *layer, const char *html, const char *css)
{
  pthread_mutex_lock(&g_doc_lock);
  bool changed = overlay_text_set(&layer->html, html);
  if (css || !html || layer == &g_toast_layer)
    changed |= overlay_text_set(&layer->css, css);
  if (!changed) {
    pthread_mutex_unlock(&g_doc_lock);
    return;
  }
  if (g_screen == (layer == &g_status_layer ? OV_BOOT : OV_APP)) overlay_mark_document_dirty();
  publish_layers_and_unlock();
  luna_overlay_wake();
}

void luna_overlay_set_status(const char *html, const char *css)
{
  overlay_set_layer(&g_status_layer, html, css);
}

void luna_overlay_set_ime(const char *html, const char *css)
{
  overlay_set_layer(&g_ime_layer, html, css);
}

void luna_overlay_set_toast(const char *html, const char *css)
{
  overlay_set_layer(&g_toast_layer, html, html ? css : NULL);
}

/* ---- The performance HUD ----
 *
 * A diagnostic, off by default (LUNARIA_HUD=1, or Display > Performance HUD).
 * Its layer is parsed once, when it is turned on; after that the presenter
 * only swaps the painted text of four fixed-size labels, so showing it never
 * reparses the guest's document or relayouts it.  The figures are gathered on
 * a thread of their own twice a second: reading /proc is not something the
 * guest's swap thread should wait for.
 *
 *   frames   guest presents (luna_hud_frame), their mean and worst gap
 *   CPU      this process's CPU time per wall second (100% = one core), and
 *            the busiest thread with its name (guest threads carry theirs)
 *   GPU      DRM fdinfo of this process's render nodes: the busiest engine's
 *            drm-engine-<name> time per wall second, and drm-memory-vram
 *            (one count per drm-client-id; several fds share a client)
 *   RSS      resident memory
 *
 * Off, the only cost left is luna_hud_frame's relaxed load per present. */
enum { HUD_LINES = 4 };
static atomic_bool g_hud_on, g_hud_thread_up;
static atomic_uint_fast64_t g_hud_frames, g_hud_last_ns, g_hud_max_gap_ns;
static pthread_mutex_t g_hud_lock = PTHREAD_MUTEX_INITIALIZER;
static char g_hud_text[HUD_LINES][96];
static unsigned g_hud_gen;          /* g_hud_lock */
static unsigned g_hud_shown_gen;    /* presenter only; 0 after a reparse */
static const char g_hud_html[] =
  "<div id='lunaria-hud' style='position:fixed;left:6px;top:6px;width:300px;height:84px;"
  "box-sizing:border-box;padding:3px 7px;background:rgba(0,0,0,0.6);border-radius:6px;"
  "pointer-events:none;color:#e8f0e8;font-size:13px;line-height:19px;'>"
  "<div id='lunaria-hud-0' style='width:286px;height:19px;white-space:pre;'> </div>"
  "<div id='lunaria-hud-1' style='width:286px;height:19px;white-space:pre;'> </div>"
  "<div id='lunaria-hud-2' style='width:286px;height:19px;white-space:pre;'> </div>"
  "<div id='lunaria-hud-3' style='width:286px;height:19px;white-space:pre;'> </div></div>";

static void hud_env(void)
{
  const char *e = getenv("LUNARIA_HUD");
  if (e && *e && *e != '0') luna_hud_set(true);
}

void luna_hud_frame(void)
{
  static pthread_once_t once = PTHREAD_ONCE_INIT;
  pthread_once(&once, hud_env);
  if (!atomic_load_explicit(&g_hud_on, memory_order_relaxed)) return;
  const uint64_t now = overlay_ns();
  const uint64_t last = atomic_exchange_explicit(&g_hud_last_ns, now, memory_order_relaxed);
  atomic_fetch_add_explicit(&g_hud_frames, 1, memory_order_relaxed);
  if (!last) return;
  const uint64_t gap = now - last;
  uint64_t mx = atomic_load_explicit(&g_hud_max_gap_ns, memory_order_relaxed);
  while (gap > mx && !atomic_compare_exchange_weak_explicit(&g_hud_max_gap_ns, &mx, gap,
                                                             memory_order_relaxed,
                                                             memory_order_relaxed)) {}
}

static uint64_t hud_cpu_ns(void)
{
  struct timespec ts;
  if (clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts)) return 0;
  return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

#if defined(__linux__)
/* Threads by their cumulative CPU ticks; the busiest since the last sample wins. */
enum { HUD_THREADS = 512 };
struct hud_threads { int n; int tid[HUD_THREADS]; uint64_t ticks[HUD_THREADS]; };

static double hud_busiest_thread(struct hud_threads *prev, double dt, char *name, size_t cap)
{
  struct hud_threads now = {0};
  double best = 0.0;
  name[0] = '\0';
  DIR *d = opendir("/proc/self/task");
  if (!d) return 0.0;
  static long hz;
  if (!hz) hz = sysconf(_SC_CLK_TCK);
  struct dirent *e;
  while ((e = readdir(d)) && now.n < HUD_THREADS) {
    if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;
    char path[64], buf[512];
    snprintf(path, sizeof path, "/proc/self/task/%s/stat", e->d_name);
    FILE *f = fopen(path, "r");
    if (!f) continue;
    size_t len = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[len] = '\0';
    char *open = strchr(buf, '('), *close = strrchr(buf, ')');
    if (!open || !close) continue;
    /* After the name: state, then 10 fields before utime and stime. */
    unsigned long long ut = 0, st = 0;
    if (sscanf(close + 2, "%*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %llu %llu", &ut, &st) != 2)
      continue;
    const int tid = atoi(e->d_name);
    const uint64_t ticks = ut + st;
    now.tid[now.n] = tid;
    now.ticks[now.n++] = ticks;
    for (int i = 0; i < prev->n; ++i) {
      if (prev->tid[i] != tid) continue;
      const double share = (double)(ticks - prev->ticks[i]) / (double)hz / dt * 100.0;
      if (share > best) {
        best = share;
        *close = '\0';
        snprintf(name, cap, "%s", open + 1);
      }
      break;
    }
  }
  closedir(d);
  *prev = now;
  return best;
}

/* drm-engine-<name> totals of this process's DRM clients, and their VRAM. */
enum { HUD_ENGINES = 8, HUD_CLIENTS = 16 };
struct hud_gpu { int n; char engine[HUD_ENGINES][24]; uint64_t ns[HUD_ENGINES]; uint64_t vram_kib; bool any; };

static void hud_gpu_read(struct hud_gpu *g)
{
  memset(g, 0, sizeof *g);
  unsigned long long clients[HUD_CLIENTS];
  int nclients = 0;
  DIR *d = opendir("/proc/self/fd");
  if (!d) return;
  struct dirent *e;
  while ((e = readdir(d))) {
    if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;
    char path[64], target[64];
    snprintf(path, sizeof path, "/proc/self/fd/%s", e->d_name);
    ssize_t n = readlink(path, target, sizeof target - 1);
    if (n <= 0) continue;
    target[n] = '\0';
    if (strncmp(target, "/dev/dri/", 9)) continue;
    snprintf(path, sizeof path, "/proc/self/fdinfo/%s", e->d_name);
    FILE *f = fopen(path, "r");
    if (!f) continue;
    char line[160];
    bool counted = false, skip = false;
    while (fgets(line, sizeof line, f) && !skip) {
      unsigned long long v;
      char key[48];
      if (sscanf(line, "drm-client-id: %llu", &v) == 1) {
        for (int i = 0; i < nclients; ++i) if (clients[i] == v) skip = true;
        if (!skip && nclients < HUD_CLIENTS) clients[nclients++] = v;
        counted = !skip;
      } else if (counted && sscanf(line, "drm-memory-vram: %llu", &v) == 1) {
        g->vram_kib += v;
      } else if (counted && sscanf(line, "drm-engine-%47[^:]: %llu ns", key, &v) == 2 &&
                 strncmp(key, "capacity-", 9)) {
        int i = 0;
        while (i < g->n && strcmp(g->engine[i], key)) ++i;
        if (i == g->n && g->n < HUD_ENGINES) snprintf(g->engine[g->n++], sizeof g->engine[0], "%s", key);
        if (i < g->n) g->ns[i] += v;
        g->any = true;
      }
    }
    fclose(f);
  }
  closedir(d);
}

static uint64_t hud_rss_bytes(void)
{
  FILE *f = fopen("/proc/self/statm", "r");
  unsigned long long size = 0, rss = 0;
  if (!f) return 0;
  if (fscanf(f, "%llu %llu", &size, &rss) != 2) rss = 0;
  fclose(f);
  return (uint64_t)rss * (uint64_t)sysconf(_SC_PAGESIZE);
}
#endif

static void hud_publish(char lines[HUD_LINES][96])
{
  pthread_mutex_lock(&g_hud_lock);
  memcpy(g_hud_text, lines, sizeof g_hud_text);
  if (++g_hud_gen == 0) g_hud_gen = 1;
  pthread_mutex_unlock(&g_hud_lock);
  luna_overlay_wake();
}

static void *hud_main(void *arg)
{
  (void)arg;
  uint64_t t0 = overlay_ns(), cpu0 = hud_cpu_ns();
  uint64_t f0 = atomic_load_explicit(&g_hud_frames, memory_order_relaxed);
#if defined(__linux__)
  static struct hud_threads threads;   /* this thread only: one sampler at a time */
  struct hud_gpu gpu0, gpu1;
  char top[32];
  threads.n = 0;
  hud_busiest_thread(&threads, 1.0, top, sizeof top);
  hud_gpu_read(&gpu0);
#endif
  for (;;) {
    if (!atomic_load(&g_hud_on)) {
      /* Hand the sampler back; reclaim it if the HUD came back meanwhile. */
      atomic_store(&g_hud_thread_up, false);
      if (!atomic_load(&g_hud_on) || atomic_exchange(&g_hud_thread_up, true)) return NULL;
    }
    struct timespec nap = {0, 500000000};
    nanosleep(&nap, NULL);
    const uint64_t t1 = overlay_ns(), cpu1 = hud_cpu_ns();
    const uint64_t f1 = atomic_load_explicit(&g_hud_frames, memory_order_relaxed);
    const uint64_t worst = atomic_exchange_explicit(&g_hud_max_gap_ns, 0, memory_order_relaxed);
    const double dt = (double)(t1 - t0) / 1e9;
    const uint64_t frames = f1 - f0;
    char lines[HUD_LINES][96];
    if (frames)
      snprintf(lines[0], sizeof lines[0], "FPS %5.1f  avg %5.1f ms  max %5.1f ms",
               (double)frames / dt, dt * 1e3 / (double)frames, (double)worst / 1e6);
    else
      snprintf(lines[0], sizeof lines[0], "FPS   0.0  (no guest frames)");
    const double cpu = (double)(cpu1 - cpu0) / 1e9 / dt * 100.0;
#if defined(__linux__)
    const double busiest = hud_busiest_thread(&threads, dt, top, sizeof top);
    snprintf(lines[1], sizeof lines[1], "CPU %4.0f%%  top %3.0f%% %.15s", cpu, busiest, top);
    hud_gpu_read(&gpu1);
    if (gpu1.any) {
      double busy = 0.0;
      const char *engine = "";
      for (int i = 0; i < gpu1.n; ++i)
        for (int j = 0; j < gpu0.n; ++j) {
          if (strcmp(gpu1.engine[i], gpu0.engine[j]) || gpu1.ns[i] < gpu0.ns[j]) continue;
          const double share = (double)(gpu1.ns[i] - gpu0.ns[j]) / 1e9 / dt * 100.0;
          if (share > busy) { busy = share; engine = gpu1.engine[i]; }
        }
      if (busy > 100.0) busy = 100.0;   /* the fd set changed between two samples */
      snprintf(lines[2], sizeof lines[2], "GPU %4.0f%% %-7.7s VRAM %5.0f MB", busy, engine,
               (double)gpu1.vram_kib / 1024.0);
    } else {
      snprintf(lines[2], sizeof lines[2], "GPU  n/a (no DRM fdinfo)");
    }
    gpu0 = gpu1;
    snprintf(lines[3], sizeof lines[3], "RSS %5.2f GB  cores %ld", (double)hud_rss_bytes() / 1073741824.0,
             sysconf(_SC_NPROCESSORS_ONLN));
#else
    snprintf(lines[1], sizeof lines[1], "CPU %4.0f%%", cpu);
    snprintf(lines[2], sizeof lines[2], "GPU  n/a");
    lines[3][0] = '\0';
#endif
    t0 = t1;
    cpu0 = cpu1;
    f0 = f1;
    hud_publish(lines);
  }
}

void luna_hud_set(bool on)
{
  if (atomic_exchange(&g_hud_on, on) == on) return;
  if (on) {
    atomic_store_explicit(&g_hud_last_ns, 0, memory_order_relaxed);
    atomic_store_explicit(&g_hud_max_gap_ns, 0, memory_order_relaxed);
    if (!atomic_exchange(&g_hud_thread_up, true)) {
      pthread_t th;
      pthread_attr_t attr;
      pthread_attr_init(&attr);
      pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
      if (pthread_create(&th, &attr, hud_main, NULL)) atomic_store(&g_hud_thread_up, false);
      pthread_attr_destroy(&attr);
    }
  }
  pthread_mutex_lock(&g_doc_lock);
  overlay_text_set(&g_hud_layer.html, on ? g_hud_html : NULL);
  if (g_screen == OV_APP) overlay_mark_document_dirty();
  publish_layers_and_unlock();
  luna_overlay_wake();
  fprintf(stderr, "[hud] performance HUD %s\n", on ? "on" : "off");
}

bool luna_hud_shown(void)
{
  return atomic_load(&g_hud_on);
}

/* Presenter only, with luna-ui live: paint the newest figures. */
static void hud_apply(void)
{
  char lines[HUD_LINES][96];
  pthread_mutex_lock(&g_hud_lock);
  const unsigned gen = g_hud_gen;
  if (gen == g_hud_shown_gen) {
    pthread_mutex_unlock(&g_hud_lock);
    return;
  }
  memcpy(lines, g_hud_text, sizeof lines);
  pthread_mutex_unlock(&g_hud_lock);
  g_hud_shown_gen = gen;
  for (int i = 0; i < HUD_LINES; ++i) {
    char id[24];
    snprintf(id, sizeof id, "lunaria-hud-%d", i);
    const int idx = luna_get_element_by_id(id);
    if (idx < 0) continue;
    luna_set_text_paint_only(idx, lines[i][0] ? lines[i] : " ");
    luna_mark_visual_dirty(idx);
  }
}

/* The guidance panel is dismissed by its close button or when its time is up.  The failure
 * state is kept, so only a new failure raises it again. */
static void overlay_service_dismiss(bool only_if_expired)
{
  pthread_mutex_lock(&g_doc_lock);
  if (g_service_layer.html && (!only_if_expired || overlay_ns() >= g_service_until_ns)) {
    overlay_text_release(g_service_layer.html);
    g_service_layer.html = NULL;
    g_service_until_ns = 0;
    overlay_mark_document_dirty();
    publish_layers_and_unlock();
    fprintf(stderr, "[overlay] Google guidance panel dismissed (%s)\n", only_if_expired ? "time is up" : "close button");
    luna_overlay_wake();
    return;
  }
  pthread_mutex_unlock(&g_doc_lock);
}

static void overlay_google_dependency(const char *package, bool activity, bool connected)
{
  if (!package) return;
  unsigned bit = luna_streq(package, "com.android.vending") ? 1u :
                 luna_streq(package, "com.google.android.gms") ? 2u :
                 luna_streq(package, "com.google.android.gsf") ? 4u : 0u;
  if (!bit) return;
  if (activity) bit <<= 3;
  pthread_mutex_lock(&g_doc_lock);
  unsigned previous = g_service_failures;
  if (connected) g_service_failures &= ~bit;
  else g_service_failures |= bit;
  if (previous != g_service_failures) {
    overlay_text_release(g_service_layer.html);
    const char *panel = "<div id='lunaria-google-help' style='position:fixed;left:16px;right:16px;bottom:24px;"
                        "display:block;box-sizing:border-box;background:#18202c;color:#ffffff;padding:18px;border-radius:12px;font-size:16px;'>";
    /* Last child, so it is painted -- and hit -- above the full-width title. */
    const char *close_button = "<div id='lunaria-google-close' style='position:absolute;right:6px;top:4px;width:36px;height:36px;"
                               "text-align:center;line-height:36px;font-size:24px;color:#c8d0dc;'>&#xd7;</div></div>";
    const char *message = (g_service_failures & 7u) ?
      "<div id='lunaria-google-service-title' style='font-size:19px;margin-bottom:8px;min-width:0;max-width:100%;white-space:normal;overflow-wrap:anywhere;'>Googleサービスに接続できません</div>"
      "<div id='lunaria-google-message' style='min-width:0;max-width:100%;white-space:normal;overflow-wrap:anywhere;'>このアプリが要求したGoogleサービスを利用できません。"
      "右クリックの「Google services」から導入状況を確認してください。"
      "必要なAPKを導入、またはGMS環境を選択した後、アプリを再起動してください。"
      "導入済みの場合は、ログに記録された接続エラーを確認してください。</div>" :
      "<div id='lunaria-google-activity-title' style='font-size:19px;margin-bottom:8px;min-width:0;max-width:100%;white-space:normal;overflow-wrap:anywhere;'>Googleの確認画面を開けません</div>"
      "<div id='lunaria-google-message' style='min-width:0;max-width:100%;white-space:normal;overflow-wrap:anywhere;'>アプリが要求したGoogleの画面は見つかりましたが、Lunariaで起動できませんでした。"
      "別アプリの画面へ移動する処理に、Lunaria側での対応が必要です。"
      "Googleサービスの再インストールは不要です。</div>";
    g_service_layer.html = NULL;
    if (g_service_failures) {
      size_t length = strlen(panel) + strlen(message) + strlen(close_button) + 1;
      g_service_layer.html = overlay_text_resize(NULL, length);
      if (g_service_layer.html)
        snprintf(g_service_layer.html->data,length,"%s%s%s",panel,message,close_button);
    }
    g_service_until_ns = g_service_layer.html ? overlay_ns() + SERVICE_PANEL_NS : 0;
    overlay_mark_document_dirty();
  }
  publish_layers_and_unlock();
  luna_overlay_wake();
}

void luna_overlay_google_service(const char *package, bool connected)
{
  overlay_google_dependency(package, false, connected);
}
void luna_overlay_google_activity(const char *package, bool started)
{
  overlay_google_dependency(package, true, started);
}

static void overlay_take_menu(struct overlay_text *html, const char *css, bool modal)
{
  pthread_mutex_lock(&g_doc_lock);
  g_menu_modal = html && modal;
  overlay_text_release(g_menu_layer.html);
  g_menu_layer.html = html;
  overlay_text_set(&g_menu_layer.css, html ? css : NULL);
  overlay_mark_document_dirty();             /* on both screens: the menu is over each */
  publish_layers_and_unlock();
  luna_overlay_wake();
}

void luna_overlay_set_menu(const char *html, const char *css, bool modal)
{
  overlay_take_menu(overlay_text_copy(html), css, modal);
}

bool luna_overlay_menu_showing(void)
{
  return (visible_layers() & VIEW_MODAL) != 0;
}

void luna_overlay_set_menu_handler(luna_overlay_menu_fn fn) {
  g_menu_fn = fn;
}

/* The frame luna-ui last drew, as a PNG: what the launcher screen looks like,
 * for people who cannot see it (and for checking it without a screenshot
 * permission). */
int luna_overlay_screenshot(const char *path) {
  return take_screenshot(path);
}

bool luna_overlay_status_showing(void)
{
  return (visible_layers() & VIEW_BOOT) != 0;
}

void luna_overlay_set_click_handler(luna_overlay_click_fn fn)
{
  g_click_fn = fn;
}

void luna_overlay_set_scroll_handler(luna_overlay_scroll_fn fn)
{
  g_scroll_fn = fn;
}

void luna_overlay_set_web_pointer_handler(luna_overlay_web_pointer_fn fn)
{
  g_web_pointer_fn = fn;
}

void luna_overlay_set_web_text_handlers(luna_overlay_web_char_fn char_fn,
                                        luna_overlay_web_key_fn key_fn,
                                        luna_overlay_web_text_fn text_fn)
{
  g_web_char_fn = char_fn;
  g_web_key_fn = key_fn;
  g_web_text_fn = text_fn;
}

bool luna_overlay_web_char(uint32_t codepoint)
{
  if (luna_guest_paused()) return true;
  char id[sizeof g_web_focus];
  pthread_mutex_lock(&g_ptr_lock);
  memcpy(id, g_web_focus, sizeof id);
  pthread_mutex_unlock(&g_ptr_lock);
  if (!id[0] || !g_web_char_fn) return false;
  g_web_char_fn(id, codepoint);
  return true;
}

bool luna_overlay_web_text(const char *utf8)
{
  if (luna_guest_paused()) return true;
  char id[sizeof g_web_focus];
  pthread_mutex_lock(&g_ptr_lock);
  memcpy(id, g_web_focus, sizeof id);
  pthread_mutex_unlock(&g_ptr_lock);
  if (!id[0] || !g_web_text_fn || !utf8) return false;
  g_web_text_fn(id, utf8);
  return true;
}

/* Shared by set/clear: focus ids are the overlay element's "v<ref>" form. */
static void overlay_web_focus_update(unsigned view, bool clear)
{
  char id[32];
  snprintf(id, sizeof id, "v%u", view);
  pthread_mutex_lock(&g_ptr_lock);
  if (clear) {
    if (!strcmp(g_web_focus, id)) g_web_focus[0] = 0;
  } else {
    snprintf(g_web_focus, sizeof g_web_focus, "%s", id);
  }
  pthread_mutex_unlock(&g_ptr_lock);
}

/* Touches a NativeActivity game receives never reach the overlay's pointer
 * path (native input focus is up, so the overlay declines them), which is
 * where the browser keyboard focus is otherwise set. When the guest's touch
 * dispatch lands on a WebView anyway, it says so here. */
void luna_overlay_web_focus_set(unsigned view)
{
  overlay_web_focus_update(view, false);
}

/* The touched WebView went away (destroyed, engine restart, browser pipe
 * closed): drop the focus only if it still points at this view. */
void luna_overlay_web_focus_clear(unsigned view)
{
  overlay_web_focus_update(view, true);
}

bool luna_overlay_web_key(int key, int action, int mods)
{
  if (luna_guest_paused()) return true;
  /* The host maps Escape to Android Back, which belongs to the window. */
  if (key == LUNA_KEY_ESCAPE) return false;
  char id[sizeof g_web_focus];
  pthread_mutex_lock(&g_ptr_lock);
  memcpy(id, g_web_focus, sizeof id);
  pthread_mutex_unlock(&g_ptr_lock);
  if (!id[0] || !g_web_key_fn) return false;
  /* GLFW modifiers: control on Linux/Windows, command on macOS. Read the
   * host clipboard on its window thread and commit it in one text event. */
#ifdef __APPLE__
  const int shortcut = mods & 8;
#else
  const int shortcut = mods & 2;
#endif
  if (shortcut && key == 86 && g_web_text_fn) {
    if (action) {
      char *text = arm_exec_clipboard_get();
      if (text) {
        g_web_text_fn(id, text);
        free(text);
      }
    }
  } else g_web_key_fn(id, key, action, mods);
  return true;
}

void luna_overlay_set_frame_handler(luna_overlay_frame_fn fn)
{
  g_frame_fn = fn;
}

/* luna-ui hands the clicked element back; its DOM id is the only thing the
 * widget layer needs to identify the guest View it stands for. */
static void overlay_element_clicked(LunaElement *e)
{
  if (!e || !e->id[0]) return;
  if (getenv("LUNARIA_TRACE_TOUCH")) fprintf(stderr, "[ovl-click] %s\n", e->id);
  if (luna_streq(e->id, "lunaria-google-close")) {
    overlay_service_dismiss(false);
    return;
  }
  if (!strncmp(e->id, "luna-menu", 9)) {
    if (g_menu_fn) g_menu_fn(e->id);
    return;
  }
  if (luna_guest_paused()) return;
  if (luna_ime_click(e->id)) return;
  if (g_click_fn) g_click_fn(e->id);
}

/* Every element the widget layer named is clickable from luna-ui's side; the
 * widget layer decides whether the View it stands for has a listener. */
static void overlay_wire_clicks(void)
{
  /* Rebuilding the View document detaches old focused elements. */
  pthread_mutex_lock(&g_ptr_lock);
  if (g_web_focus[0]) {
    LunaElement *focused = luna_element_at(luna_get_element_by_id(g_web_focus));
    if (!focused || !strstr(focused->class_name, "lunaria-webview"))
      g_web_focus[0] = 0;
  }
  pthread_mutex_unlock(&g_ptr_lock);
  int n = luna_element_count();
  for (int i = 0; i < n; ++i) {
    LunaElement *e = luna_element_at(i);
    if (e && e->id[0]) luna_set_on_click(i, overlay_element_clicked);
  }
}

/* Replays the queued pointer events on the presenting thread. */
static void overlay_drain_pointer(void)
{
  struct overlay_pointer_event batch[64];
  pthread_mutex_lock(&g_ptr_lock);
  int n = atomic_load_explicit(&g_ptr_count, memory_order_relaxed);
  memcpy(batch, g_ptr_queue, (size_t)n * sizeof batch[0]);
  atomic_store_explicit(&g_ptr_count, 0, memory_order_relaxed);
  pthread_mutex_unlock(&g_ptr_lock);
  for (int i = 0; i < n; ++i) {
    bool framework_touch = false;
    if (g_web_pointer_fn && !luna_guest_paused()) {
      if (batch[i].action == 1) {
        g_web_pointer_capture[0] = 0;
        g_web_pointer_framework = false;
      }
      int hit = g_web_pointer_capture[0]
                ? luna_get_element_by_id(g_web_pointer_capture)
                : luna_element_at_point(batch[i].x, batch[i].y);
      bool web_hit = false;
      if (getenv("LUNARIA_TRACE_TOUCH")) {
        LunaElement *h = hit >= 0 ? luna_element_at(hit) : NULL;
        fprintf(stderr, "[ovl-hit] act=%d %d,%d hit=%d id=%s cls=%s\n", batch[i].action, (int)batch[i].x, (int)batch[i].y, hit, h ? h->id : "-", h ? h->class_name : "-");
      }
      /* Capture belongs to the receiving window/root, which need not carry
       * the raster child's touchview class. Do not hit-test that root again:
       * MOVE/UP must reach it even after a redraw or outside its bounds. */
      if (g_web_pointer_capture[0]) {
        web_hit = true;
        framework_touch = g_web_pointer_framework;
        LunaElement *receiver = hit >= 0 ? luna_element_at(hit) : NULL;
        if (receiver)
          g_web_pointer_fn(receiver->id,
                           (int)(batch[i].x - receiver->x), (int)(batch[i].y - receiver->y),
                           batch[i].action, batch[i].event_ms);
      } else for (int parent = hit; parent >= 0;
           parent = luna_element_parent(parent)) {
        LunaElement *e = luna_element_at(parent);
        if (e && e->id[0] == 'v' &&
            (strstr(e->class_name, "lunaria-webview") ||
             strstr(e->class_name, "lunaria-touchview"))) {
          web_hit = true;
          framework_touch = strstr(e->class_name, "lunaria-touchview") != NULL;
          if (batch[i].action == 1) {
            pthread_mutex_lock(&g_ptr_lock);
            /* SurfaceView shares pointer forwarding with WebView,
             * but only WebView owns the browser keyboard channel. */
            if (strstr(e->class_name, "lunaria-webview"))
              snprintf(g_web_focus, sizeof g_web_focus, "%s", e->id);
            else
              g_web_focus[0] = 0;
            pthread_mutex_unlock(&g_ptr_lock);
          }
          /* A raster image represents a View subtree, not an input
           * window. Start framework dispatch at its content root so
           * ViewGroup interception and a parent's click handler still
           * run when the painted child declines the gesture. WebView
           * keeps its own browser-local input coordinates. */
          LunaElement *receiver = e;
          if (framework_touch) {
            for (int ancestor = luna_element_parent(parent); ancestor >= 0;
                 ancestor = luna_element_parent(ancestor)) {
              LunaElement *candidate = luna_element_at(ancestor);
              if (candidate && candidate->id[0] == 'v') receiver = candidate;
            }
          }
          if (batch[i].action == 1) {
            snprintf(g_web_pointer_capture,sizeof g_web_pointer_capture,"%s",receiver->id);
            g_web_pointer_framework = framework_touch;
          }
          if (g_web_pointer_capture[0])
            g_web_pointer_fn(receiver->id,
                             (int)(batch[i].x - receiver->x), (int)(batch[i].y - receiver->y),
                             batch[i].action,batch[i].event_ms);
          break;
        }
      }
      if (batch[i].action == 1 && !web_hit) {
        pthread_mutex_lock(&g_ptr_lock);
        g_web_focus[0] = 0;
        pthread_mutex_unlock(&g_ptr_lock);
      }
      if (batch[i].action == 0 || batch[i].action == 2) {
        g_web_pointer_capture[0] = 0;
        g_web_pointer_framework = false;
      }
    }
    /* A framework touch target owns the entire gesture. Sending the same
     * release through host click detection would also call performClick. */
    if (framework_touch) continue;
    /* A press is held back until it is known not to be a drag: dragged past
     * the slop it scrolls (and never reaches the element or selects text),
     * released in place it is the click it always was. */
    static bool pressed, dragging;
    static double last_x, last_y, start_x, start_y;
    if (g_scroll_fn && !luna_guest_paused()) {
      if (batch[i].action == 1) {
        pressed = true;
        dragging = false;
        start_x = last_x = batch[i].x;
        start_y = last_y = batch[i].y;
        continue;
      }
      if (batch[i].action < 0 && pressed) {
        const double slop = 8.0;
        if (!dragging && (fabs(batch[i].x - start_x) > slop || fabs(batch[i].y - start_y) > slop))
          dragging = true;
        if (dragging) {
          g_scroll_fn(batch[i].x, batch[i].y, last_x - batch[i].x, last_y - batch[i].y);
          last_x = batch[i].x;
          last_y = batch[i].y;
        }
        continue;
      }
      if (batch[i].action == 0 && pressed) {
        const bool was_drag = dragging;
        pressed = dragging = false;
        if (was_drag) continue;
        luna_mouse_move(start_x, start_y);
        luna_mouse_button(LUNA_MOUSE_BUTTON_LEFT, LUNA_PRESS, 0, start_x, start_y);
        luna_mouse_move(batch[i].x, batch[i].y);
        luna_mouse_button(LUNA_MOUSE_BUTTON_LEFT, LUNA_RELEASE, 0, batch[i].x, batch[i].y);
        continue;
      }
    }
    if (batch[i].action < 0) {
      luna_mouse_move(batch[i].x, batch[i].y);
    } else {
      /* A press has to move the pointer first: luna-ui hit-tests against
       * the last known position, and a touchscreen never reported one. */
      luna_mouse_move(batch[i].x, batch[i].y);
      luna_mouse_button(LUNA_MOUSE_BUTTON_LEFT,
                        batch[i].action ? LUNA_PRESS : LUNA_RELEASE, 0,
                        batch[i].x, batch[i].y);
    }
  }
}

/* LUNARIA_UI_TEST=1 puts a card on screen with no guest involvement.  The
 * overlay shares the guest's context, so "does the emulator's UI reach the
 * screen at all, and does the game still render afterwards" is a question
 * worth being able to ask on its own, before any widget code exists. */
static void overlay_maybe_test_card(void)
{
  const char *e = getenv("LUNARIA_UI_TEST");
  if (!e || !*e || luna_streq(e, "0")) return;
  /* A path names a document to load instead of the built-in card, so a known
   * good page can be put through this exact embedding. */
  if (strchr(e, '/')) {
    g_from_files = true;
    luna_overlay_set_document("", NULL);
    return;
  }
  luna_overlay_set_document(
    "<body><div class=\"card\">"
    "<div class=\"title\">Lunaria UI</div>"
    "<div class=\"body\">overlay compositing over the guest frame</div>"
    "</div></body>",
    "body{margin:0;background:transparent;}"
    ".card{position:absolute;left:40px;top:40px;width:380px;"
    "padding:20px;border-radius:14px;background:rgba(16,22,38,0.92);"
    "color:#e8eefc;font-size:18px;}"
    ".title{font-size:22px;padding-bottom:8px;}"
    ".body{font-size:15px;color:#9fb2d8;}");
}

bool luna_overlay_guest_window_up(void)
{
  return (visible_layers() & VIEW_GUEST) != 0;
}

/* Published by the Android UI thread after resolving window focus. */
void luna_overlay_set_native_input_focus(bool focused)
{
  pthread_mutex_lock(&g_doc_lock);
  if (g_native_input_focus != focused)
    fprintf(stderr, "[input] native input focus %s (guest window %s)\n",
            focused ? "gained" : "lost", g_guest_layer.html ? "up" : "down");
  g_native_input_focus = focused;
  publish_layers_and_unlock();
}

bool luna_overlay_guest_keys_captured(void)
{
  return (visible_layers() & VIEW_KEYS) != 0;
}

/* Whether the overlay's own content can still change by itself.  Everything
 * driven from outside (new document, text, bitmap, menu) calls
 * luna_overlay_wake(); this covers what moves on its own clock.  True until a
 * present has proved the page settled, so a frame that was never presented
 * is retried. */
static bool g_wants_frame = true;

bool luna_overlay_wants_frame(void)
{
  return __atomic_load_n(&g_wants_frame, __ATOMIC_ACQUIRE);
}

static unsigned overlay_views(void)
{
  static pthread_once_t once = PTHREAD_ONCE_INIT;
  pthread_once(&once, overlay_maybe_test_card);
  return visible_layers();
}

bool luna_overlay_active(void)
{
  return overlay_views() != 0;
}

/* luna-ui keeps its element tree, its layout and its GL objects in plain
 * globals and has no locking of its own, and this overlay is entered from
 * more than one host thread:
 *
 *   - the pump's arm_exec_egl_swap(),
 *   - the guest's own eglSwapBuffers(), on the thread guest GL is pinned to,
 *   - ANativeWindow_unlockAndPost(), from inside that SVC,
 *   - and, during a cold start, whichever dynarmic engine thread is
 *     translating, through the JIT progress hook and the boot card.
 *
 * The boot card's own pump is re-entrancy-guarded, but that guard is not
 * shared with the guest's swap, so a translating engine and the guest's
 * presenting thread could be inside luna_update()/luna_render() at the same
 * time.  The observed shape is a storm of GL_INVALID_OPERATION out of render
 * — after which the emulator's UI and the guest's GL state are both wrong and
 * the guest stops making progress at all (measured: 0.2 Mips, flat).
 *
 * So: one thread inside the emulator's UI at a time, and never a wait.  A
 * frame that arrives while another thread is compositing skips its own
 * composite instead of blocking — the guest's swap must not queue behind a
 * JIT translation thread, and the emulator's UI is a frame late at worst. */
static pthread_mutex_t g_present_lock = PTHREAD_MUTEX_INITIALIZER;

/* LUNARIA_OVERLAY_TAP="x,y@seconds[;x,y>x2,y2@seconds...]": touches the overlay at those
 * points, that long after start-up (press, then release a frame later).  "x,y>x2,y2" is a
 * drag: press at the first point, move in steps to the second, release there.  A way to
 * drive a screen without a hand on the mouse: for tests and diagnosis. */
static void overlay_scripted_tap(double now)
{
  enum { DRAG_STEPS = 8 };
  static double start = -1, next_at = -1, rx, ry, dx, dy;
  static int step = -1;           /* -1 idle, 0 pressed, 1..DRAG_STEPS moving */
  static const char *cursor;
  static bool init;
  if (!init) {
    init = true;
    cursor = getenv("LUNARIA_OVERLAY_TAP");
  }
  if (step < 0 && (!cursor || !*cursor)) return;   /* nothing left to start; a gesture under way is finished first */
  if (start < 0) start = now;
  if (step >= 0) {
    if (now < next_at) {
      luna_overlay_wake();   /* an idle overlay draws no frame: the gesture's next step needs one */
      return;
    }
    if (step < DRAG_STEPS && (dx != rx || dy != ry)) {
      ++step;
      (void)luna_overlay_pointer(rx + (dx - rx) * step / DRAG_STEPS,
                                 ry + (dy - ry) * step / DRAG_STEPS, -1);
      next_at = now + 0.03;
      luna_overlay_wake();
      return;
    }
    step = -1;
    if (getenv("LUNARIA_TRACE_TOUCH")) fprintf(stderr, "[overlay] scripted release %.0f,%.0f\n", dx, dy);
    (void)luna_overlay_pointer(dx, dy, 0);
    luna_overlay_wake();
    return;
  }
  double x, y, at, x2, y2;
  int used = 0;
  if (sscanf(cursor, "%lf,%lf>%lf,%lf@%lf%n", &x, &y, &x2, &y2, &at, &used) < 5) {
    used = 0;
    x2 = y2 = -1;
    if (sscanf(cursor, "%lf,%lf@%lf%n", &x, &y, &at, &used) < 3) {
      cursor = NULL;
      return;
    }
    x2 = x;
    y2 = y;
  }
  if (now - start < at) return;
  fprintf(stderr, "[overlay] scripted %s %.0f,%.0f -> %.0f,%.0f\n",
          x2 == x && y2 == y ? "tap" : "drag", x, y, x2, y2);
  cursor += used;
  if (*cursor == ';') ++cursor;
  rx = x;
  ry = y;
  dx = x2;
  dy = y2;
  step = 0;
  next_at = now + 0.05;
  (void)luna_overlay_pointer(x, y, 1);
  luna_overlay_wake();
}

/* Only the presenter switches screens. Take the document lock once for
 * the switch and its pending updates. On success the caller owns it. */
static bool overlay_lock_updates(int screen)
{
  if (screen == g_screen && !atomic_load_explicit(&g_updates_pending, memory_order_acquire))
    return false;
  pthread_mutex_lock(&g_doc_lock);
  if (screen != g_screen) {
    g_screen = screen;
    g_doc_dirty = true;
  }
  atomic_store_explicit(&g_updates_pending, false, memory_order_relaxed);
  return true;
}

static bool overlay_apply_updates(int w, int h, int screen)
{
  if (!overlay_lock_updates(screen)) return false;
  const bool reparsed = g_doc_dirty;
  const bool from_files = g_from_files;
  struct overlay_layer base = {0}, toast = {0}, ime = {0}, hud = {0};
  struct overlay_layer menu = {0}, service = {0};
  if (reparsed) {
    g_status_only = g_screen == OV_BOOT && g_status_layer.html != NULL;
    base = overlay_layer_hold(g_status_only ? g_status_layer : g_guest_layer);
    if (!g_status_only) {
      toast = overlay_layer_hold(g_toast_layer);
      ime = overlay_layer_hold(g_ime_layer);
      hud = overlay_layer_hold(g_hud_layer);
    }
    service = overlay_layer_hold(g_service_layer);
    menu = overlay_layer_hold(g_menu_layer);
    g_doc_dirty = false;
  }
  char *changed_image_path = g_changed_image_path;
  g_changed_image_path = NULL;
  struct overlay_image_update *image_updates = overlay_take_images();
  struct overlay_moves moves = overlay_take_moves();
  /* The store is what a partial update patches, so it takes the new
   * picture while the lock is held; only the GL upload runs unlocked. */
  for (struct overlay_image_update *u = image_updates; u; u = u->next)
    overlay_store_image(u);
  pthread_mutex_unlock(&g_doc_lock);
  if (reparsed) {
    /* parse_html() appends, so the previous document has to be dropped
     * first or every republish stacks another copy of the page behind the
     * one on screen — with its ids, its click wiring and its animations
     * still live. */
    luna_reset_document();
    /* What the guest shows is the guest's; luna-ui's file dialog opts back in. */
    luna_dom_set_root_attr("translate", "no");
    /* Styles are resolved while the HTML is parsed, so the sheet has to
     * be in place first. */
    luna_reset_css();
    if (from_files && base.html) {
      const char *path = getenv("LUNARIA_UI_TEST");
      char css_path[1024], base[1024];
      snprintf(base, sizeof base, "%s", path);
      char *slash = strrchr(base, '/');
      if (slash) *slash = '\0';
      luna_set_html_base_dir(base);
      snprintf(css_path, sizeof css_path, "%s", path);
      char *dot = strrchr(css_path, '.');
      if (dot) snprintf(dot, sizeof css_path - (size_t)(dot - css_path),
                          ".css");
      if (!luna_load_css_file(css_path))
        fprintf(stderr, "[overlay] no css at %s\n", css_path);
      if (!luna_load_html_file(path))
        fprintf(stderr, "[overlay] failed to load %s\n", path);
    } else overlay_layer_parse(base);
    /* Parsing appends in display order, with the keyboard above toasts. */
    overlay_layer_parse(toast);
    overlay_layer_parse(ime);
    overlay_layer_parse(hud);
    g_hud_shown_gen = 0;
    overlay_layer_parse(service);
    overlay_layer_parse(menu);
    luna_resize((float)w, (float)h);
    g_surface_holes = false;
    for (int i = 0; i < luna_element_count(); ++i) {
      if (!element_has_class(luna_element_at(i), "lunaria-surface-hole")) continue;
      luna_set_clear_before_paint(i, 1);
      g_surface_holes = true;
    }
    if (!g_surface_holes && g_window_fbo) overlay_release_window_buffer();
    pthread_mutex_lock(&g_doc_lock);
    overlay_layer_release(base);
    overlay_layer_release(toast);
    overlay_layer_release(ime);
    overlay_layer_release(hud);
    overlay_layer_release(service);
    overlay_layer_release(menu);
    pthread_mutex_unlock(&g_doc_lock);
    overlay_restore_images();
    overlay_wire_clicks();
    /* One layout pass so a dump of element boxes is meaningful. */
    luna_update(overlay_now(), 0.0);
    /* A reparse is not a rare event — the input method's panel, a guest
     * dialog and the status card all republish through it, and typing
     * into a field republishes the document it lives in.  Printing
     * thirteen lines every time turns a keystroke into a stderr flush
     * storm on the presenting thread, which is the guest's own swap
     * thread.  The count is cheap and stays; the element dump is a
     * layout diagnostic and goes behind its own flag. */
    {
      static unsigned long parses;
      const bool dump = getenv("LUNARIA_TRACE_OVERLAY") != NULL;
      if (dump || parses < 4 || (parses % 256) == 0)
        fprintf(stderr, "[overlay] parsed guest document: %d elements "
                        "at %dx%d (#%lu)\n", luna_element_count(), w, h,
                parses);
      if (dump) {
        int n = luna_element_count();
        for (int i = 0; i < n && i < 12; ++i) {
          LunaElement *e = luna_element_at(i);
          if (!e) continue;
          fprintf(stderr, "[overlay]   [%d] id=%s %.0fx%.0f @%.0f,%.0f "
                          "pe_none=%d\n", i, e->id[0] ? e->id : "-",
                  (double)e->w, (double)e->h, (double)e->x,
                  (double)e->y, e->pointer_events_none);
        }
      }
      ++parses;
    }
  }
  if (changed_image_path) {
    luna_invalidate_texture(changed_image_path);
    free(changed_image_path);
  }
  for (struct overlay_move *m = move_at(moves, moves.head); m; m = move_at(moves, m->next)) {
    const int idx = luna_get_element_by_id(m->id);
    if (idx >= 0) luna_set_position(idx, m->left, m->top);
  }
  free(moves.data);
  overlay_upload_image_list(image_updates, reparsed);
  return reparsed;
}

static void overlay_present_locked(int w, int h, int screen, bool hosted)
{
  const bool prof = overlay_prof_on();
  const uint64_t t_enter = prof ? overlay_ns() : 0;
  uint64_t t_mark = t_enter;

  EGLDisplay dpy = EGL_NO_DISPLAY;
  EGLContext prev_ctx = EGL_NO_CONTEXT;
  EGLSurface draw = EGL_NO_SURFACE, read = EGL_NO_SURFACE;
  if (hosted) goto bound;
  dpy = eglGetCurrentDisplay();
  draw = eglGetCurrentSurface(EGL_DRAW);
  if (dpy == EGL_NO_DISPLAY || draw == EGL_NO_SURFACE) return;
  prev_ctx = eglGetCurrentContext();
  read = eglGetCurrentSurface(EGL_READ);
  if (g_ov_ctx == EGL_NO_CONTEXT && !g_failed && !overlay_context_create()) {
    fprintf(stderr, "[overlay] no context — emulator UI disabled\n");
    g_failed = true;
    return;
  }
  if (!eglMakeCurrent(dpy, draw, read, g_ov_ctx)) {
    EGLint err = eglGetError();
    /* EGL_BAD_MATCH (0x3009): overlay context was built for a different
     * config than this surface — recreate once and retry. */
    if (err == 0x3009 && overlay_context_rebind() &&
        eglMakeCurrent(dpy, draw, read, g_ov_ctx)) {
      /* ok after rebind */
    } else {
      static unsigned long skipped;
      if ((skipped++ % 120) == 0)
        fprintf(stderr, "[overlay] makeCurrent failed (0x%04x) — skip present "
                        "(%lu)\n", (unsigned)err, skipped);
      return;
    }
  }
  /* Previous binding is gone until we restore below. */
  arm_exec_egl_invalidate_current();
  /* The guest may have left a GL error pending on this share-group / the
   * previous context.  Drain it so a later overlay_report_gl_errors does not
   * blame luna-ui for a guest mistake, and so luna-ui does not start with a
   * sticky INVALID_OPERATION. */
bound:
  while (glGetError() != GL_NO_ERROR) { }
  if (prof) {
    const uint64_t n = overlay_ns();
    g_prof.bind_ns += n - t_mark;
    t_mark = n;
  }

  if (overlay_start(w, h)) {
    if (luna_overlay_has_image_sources()) luna_overlay_poll_image_sources((int64_t)overlay_ns());
    luna_set_persistent_texture_prefix("lunaria-bitmap-");
    /* Absolute paths are the emulator's own files (a drawable unpacked from the
     * package, a converted vector); the same file is the same picture. */
    luna_set_persistent_texture_prefix("/");
    luna_invalidate_gl_state();
    if (w != g_w || h != g_h) {
      g_w = w;
      g_h = h;
      luna_resize((float)w, (float)h);
    }
    const bool reparsed = overlay_apply_updates(w, h, screen);
    const bool status_only = g_status_only;
    if (prof) {
      const uint64_t n = overlay_ns();
      g_prof.parse_ns += n - t_mark;
      t_mark = n;
    }

    /* Only the presenter writes the bounds. Clear them once on dismissal. */
    if (atomic_load_explicit(&g_service_until_ns, memory_order_relaxed) || g_service_close.valid) {
      /* Where the guidance panel's close button is, so a touch on it can be taken before the
       * guest sees it (the panel is no guest window: the check cannot ask the widget layer). */
      const int close_idx = luna_get_element_by_id("lunaria-google-close");
      const LunaElement *close = close_idx >= 0 ? luna_element_at(close_idx) : NULL;
      pthread_mutex_lock(&g_ptr_lock);
      g_service_close.valid = close != NULL;
      if (close) {
        g_service_close.x = close->x;
        g_service_close.y = close->y;
        g_service_close.w = close->w;
        g_service_close.h = close->h;
      }
      pthread_mutex_unlock(&g_ptr_lock);
    }
    if (atomic_load_explicit(&g_ptr_count, memory_order_relaxed)) overlay_drain_pointer();
    /* Keystrokes go in and the field's contents come back out here: the
     * document is parsed and luna-ui is live, which is the only state its
     * element API may be called in. */
    if (!luna_guest_paused()) luna_ime_frame(reparsed);
    if (prof) {
      const uint64_t n = overlay_ns();
      g_prof.ime_ns += n - t_mark;
      t_mark = n;
    }

    /* The document is parsed and luna-ui's state is live here, which is the
     * only moment a caller may mutate it.  The boot card pushes its stage
     * line and its progress through this instead of republishing the page:
     * a reparse restarts every @keyframes timeline on it. */
    if (g_frame_fn && !luna_guest_paused()) g_frame_fn();
    if (atomic_load_explicit(&g_hud_on, memory_order_relaxed)) hud_apply();

    /* Composited over the guest's finished frame: no clear, and the
     * document's own background is whatever its CSS paints.  The status
     * card is the whole frame before the guest has drawn anything, so it
     * clears to its own ink first — otherwise the previous swap's undefined
     * back buffer shows through.
     *
     * Bind with GL_FRAMEBUFFER, not the ES3 DRAW/READ split.  The overlay
     * context is created as ES2 so it does not depend on the guest's ES3
     * context; GL_DRAW_FRAMEBUFFER is not a legal target there and raised
     * GL_INVALID_OPERATION (0x0502) on every present after a rebind. */
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, w, h);
    if (status_only) {
      glDisable(GL_SCISSOR_TEST);
      glClearColor(0.043f, 0.059f, 0.078f, 1.f); /* #0b0f14 */
      glClear(GL_COLOR_BUFFER_BIT);
    }
    /* Everything below is composited onto the guest's finished frame, so
     * luna-ui must not start its pass by clearing the buffer — which it
     * otherwise does, because for a window it owns the previous back buffer
     * is undefined.  The status card is the exception: it *is* the whole
     * frame, and has already cleared to its own ink above. */
    luna_set_preserve_backdrop(!status_only);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glDisable(GL_SCISSOR_TEST);
    glDepthMask(GL_FALSE);
    glEnable(GL_BLEND);
    glBlendEquationSeparate(GL_FUNC_ADD, GL_FUNC_ADD);
    glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE,
                        GL_ONE_MINUS_SRC_ALPHA);

    double now = overlay_now();
    double dt = now - g_last_time;
    g_last_time = now;
    overlay_scripted_tap(now);
    {
      /* One step of luna-ui's clock, and the answer to "is anything still
       * moving?": a running transition/keyframe or a blinking caret needs
       * another frame, a settled page does not. */
      const int need = luna_needs_redraw(now, dt);
      __atomic_store_n(&g_wants_frame,
                       (need & (LUNA_REDRAW_ANIM | LUNA_REDRAW_PAINT)) != 0 ||
                       luna_next_wake_seconds() > 0.0 ||
                       getenv("LUNARIA_OVERLAY_TAP") != NULL,
                       __ATOMIC_RELEASE);
    }
    overlay_render_windows(w, h);
    overlay_maybe_dump_boot(w, h, status_only);
    overlay_report_gl_errors("render");
    if (prof) {
      const uint64_t n = overlay_ns();
      g_prof.render_ns += n - t_mark;
      t_mark = n;
    }
  }

  if (!hosted) {
    if (!eglMakeCurrent(dpy, draw, read, prev_ctx))
      fprintf(stderr, "[overlay] failed to restore previous context (0x%04x)\n",
              (unsigned)eglGetError());
    else if (prev_ctx != EGL_NO_CONTEXT)
      arm_exec_egl_note_current(prev_ctx, draw);
  }

  if (prof) {
    const uint64_t n = overlay_ns();
    g_prof.restore_ns += n - t_mark;
    g_prof.total_ns += n - t_enter;
    ++g_prof.frames;
    overlay_prof_report();
  }
}

static bool overlay_present_screen(int w, int h, int screen)
{
  unsigned views = overlay_views();
  if (!views || w <= 0 || h <= 0) return true;
  /* The two screens never share a frame.  While the card is up it is the
   * only thing drawn; a guest swap that arrives meanwhile is presented as
   * the guest drew it, with nothing of the emulator's on top. */
  if (screen == OV_APP && (views & VIEW_BOOT)) return true;
  if (screen == OV_BOOT && (views & VIEW_GUEST)) return true;
  /* The emulator's UI has one owner: with a compositor, its thread. */
  bool hosted = atomic_load(&g_hosted);
  if (hosted &&
      (!atomic_load(&g_host_thread_set) ||
       !pthread_equal(pthread_self(), g_host_thread)))
    return true;
  if (pthread_mutex_trylock(&g_present_lock) != 0) {
    static atomic_ulong skipped;
    unsigned long n = atomic_fetch_add_explicit(&skipped, 1, memory_order_relaxed);
    if (n % 256 == 0)
      fprintf(stderr, "[overlay] another thread is compositing — skipping "
                      "this one (%lu)\n", n + 1);
    return false;
  }
  /* Stays true if this present bails out before luna-ui has stepped. */
  __atomic_store_n(&g_wants_frame, true, __ATOMIC_RELEASE);
  overlay_present_locked(w, h, screen, hosted);
  pthread_mutex_unlock(&g_present_lock);
  return true;
}

void luna_overlay_present_boot(int w, int h)
{
  overlay_present_screen(w, h, OV_BOOT);
}

void luna_overlay_present(int w, int h)
{
  overlay_present_screen(w, h, OV_APP);
}

bool luna_overlay_present_checked(int w,int h,bool boot)
{
  return overlay_present_screen(w,h,boot ? OV_BOOT : OV_APP);
}

static bool overlay_service_hit(double x, double y)
{
  if (!atomic_load_explicit(&g_service_until_ns, memory_order_relaxed)) return false;
  bool service_close = false;
  pthread_mutex_lock(&g_ptr_lock);
  if (g_service_close.valid) {
    /* A finger is bigger than a 36px glyph box: the touch target is at least 48px square. */
    const float pad_x = g_service_close.w < 48.f ? (48.f - g_service_close.w) / 2.f : 0.f;
    const float pad_y = g_service_close.h < 48.f ? (48.f - g_service_close.h) / 2.f : 0.f;
    service_close = x >= g_service_close.x - pad_x && x < g_service_close.x + g_service_close.w + pad_x &&
                    y >= g_service_close.y - pad_y && y < g_service_close.y + g_service_close.h + pad_y;
  }
  pthread_mutex_unlock(&g_ptr_lock);
  return service_close;
}

/* A shown Android dialog is modal: the window above takes every touch, and
 * the application below sees none of them.  The JIT status card is not a
 * dialog — it must not eat the touches a title needs once it starts drawing. */
bool luna_overlay_pointer(double x, double y, int action)
{
  if (getenv("LUNARIA_TRACE_TOUCH")) fprintf(stderr, "[ovl-in] %.0f,%.0f act=%d paused=%d\n", x, y, action, (int)luna_guest_paused());
  unsigned views = visible_layers();
  bool guest = views & VIEW_KEYS;
  bool ime = views & VIEW_IME;
  bool menu = views & VIEW_MODAL;
  if (g_failed) return false;
  const bool service_close = overlay_service_hit(x, y);
  if (service_close) goto consume;   /* the guidance panel's close button */
  if (menu) goto consume;    /* the emulator's menu is modal */
  if (luna_guest_paused()) return true;
  if (guest) goto consume;   /* a dialog is modal: it takes every touch */
  if (!ime) return false;
  /* The input method is not modal — the application below it keeps working,
   * exactly as it does on a device — but the band it occupies is its own
   * window, and a touch there is the keyboard's, not the game's.  Before the
   * overlay has a size there is no band to be inside, so nothing is. */
  if (g_h <= 0 || y < g_h - luna_ime_band_height(g_h)) return false;
consume:
  /* Say so.  Swallowing a touch here is invisible from the guest's side --
   * it is indistinguishable from a button that does not respond -- and the
   * overlay is above the application, so it is the first thing to rule out
   * when a tap stops working.  Rate-limited, and the gate is named. */
  {
    static unsigned long taken;
    if (taken == 0 || (taken % 64) == 0)
      fprintf(stderr, "[overlay] took pointer %.0f,%.0f action=%d "
                      "(%s) — the guest does not see this touch\n", x, y, action,
              service_close ? "the Google guidance panel's close button"
              : menu ? "the emulator menu is up"
              : guest ? "a guest dialog is up and is modal"
              : "inside the input method's band");
    ++taken;
  }
  pthread_mutex_lock(&g_ptr_lock);
  /* A presenting turn can only show the latest pointer position. Keeping
   * every intervening MOVE makes a busy UI replay stale scroll positions and
   * can fill the queue before UP arrives. Never merge gesture boundaries. */
  int count = atomic_load_explicit(&g_ptr_count, memory_order_relaxed);
  int slot = count;
  if (action < 0 && slot && g_ptr_queue[slot - 1].action < 0) --slot;
  if (slot < (int)(sizeof g_ptr_queue / sizeof g_ptr_queue[0])) {
    g_ptr_queue[slot].x = x;
    g_ptr_queue[slot].y = y;
    g_ptr_queue[slot].action = action;
    g_ptr_queue[slot].event_ms = (long long)(overlay_ns()/1000000u);
    if (slot == count) atomic_store_explicit(&g_ptr_count, count + 1, memory_order_relaxed);
  }
  pthread_mutex_unlock(&g_ptr_lock);
  luna_overlay_wake();
  return true;
}

/* Shutdown holds both the presenter and document locks. */
static void overlay_clear_images(void)
{
  struct overlay_image_update *entry=overlay_take_images();
  while(entry) {
    struct overlay_image_update *next=entry->next;
    free(entry->rgba);
    free(entry);
    entry=next;
  }
  atomic_store_explicit(&g_image_buckets, 0, memory_order_release);
  for(unsigned i=0; i<OVERLAY_IMAGE_BUCKETS; ++i) {
    while(g_image_store[i]) {
      struct overlay_image_store *entry=g_image_store[i];
      g_image_store[i]=entry->next;
      free(entry->rgba);
      free(entry);
    }
  }
}

void luna_overlay_shutdown(void)
{
  /* Blocking, unlike a present: tearing luna-ui down under a thread that is
   * inside it is the race this lock exists for. */
  pthread_mutex_lock(&g_present_lock);
  if (g_ready) {
    overlay_release_window_buffer();
    if (g_window_program) glDeleteProgram(g_window_program);
    luna_shutdown();
  }
  overlay_window_objects_forget();
  g_ready = false;
  overlay_source_replace(NULL,NULL);
  pthread_mutex_lock(&g_doc_lock);
  overlay_layer_release(g_menu_layer);
  overlay_layer_release(g_service_layer);
  g_menu_layer = g_service_layer = (struct overlay_layer){0};
  g_service_failures = 0;
  g_service_until_ns = 0;
  overlay_layer_release(g_guest_layer);
  overlay_layer_release(g_status_layer);
  overlay_layer_release(g_ime_layer);
  overlay_layer_release(g_toast_layer);
  overlay_layer_release(g_hud_layer);
  g_guest_layer = g_status_layer = g_ime_layer = g_toast_layer = g_hud_layer = (struct overlay_layer){0};
  atomic_store(&g_hud_on, false);
  free(g_changed_image_path);
  g_changed_image_path = NULL;
  overlay_clear_images();
  free(overlay_take_moves().data);
  g_doc_dirty = false;
  atomic_store_explicit(&g_updates_pending, false, memory_order_relaxed);
  publish_layers_and_unlock();
  pthread_mutex_unlock(&g_present_lock);
}

unsigned char *luna_overlay_image_decode(const void *data, size_t len,
    int *w, int *h)
{
  int ch = 0;
  if (!data || !len || len > (size_t)INT_MAX) return NULL;
  stbi_set_flip_vertically_on_load_thread(0);   /* luna-ui turns it on for its textures */
  return stbi_load_from_memory((const stbi_uc *)data, (int)len, w, h, &ch, 4);
}

void luna_overlay_image_free(unsigned char *pixels)
{
  stbi_image_free(pixels);
}

/* Private C HarfBuzz adapter. Loaded through the OS bridge, using the same
 * fonts and stb_truetype rasterizer as luna-ui. Caller holds g_present_lock.
 * Stable public HarfBuzz ABI types; no build-time or FreeType dependency. */
struct text_hb_info {
  uint32_t glyph,mask,cluster,var1,var2;
};
struct text_hb_position {
  int32_t x_advance,y_advance,x_offset,y_offset;
  uint32_t var;
};
_Static_assert(sizeof(struct text_hb_info)==20,"HarfBuzz glyph info ABI");
_Static_assert(sizeof(struct text_hb_position)==20,"HarfBuzz glyph position ABI");
struct text_hb_api {
  void *library;
  void *(*blob_create)(const char *,unsigned,int,void *,void (*)(void *));
  void *(*face_create_for_tables)(void *(*)(void *,uint32_t,void *),void *,void (*)(void *));
  void (*face_destroy)(void *);
  void *(*font_create)(void *);
  void (*font_destroy)(void *);
  void (*ot_font_set_funcs)(void *);
  void (*font_set_scale)(void *,int,int);
  void *(*buffer_create)(void);
  void (*buffer_destroy)(void *);
  void (*buffer_reset)(void *);
  void (*buffer_add_utf16)(void *,const uint16_t *,int,unsigned,int);
  void (*buffer_guess_segment_properties)(void *);
  void (*buffer_set_direction)(void *,int);
  void (*shape)(void *,void *,const void *,unsigned);
  struct text_hb_info *(*buffer_get_glyph_infos)(void *,unsigned *);
  struct text_hb_position *(*buffer_get_glyph_positions)(void *,unsigned *);
  int (*buffer_allocation_successful)(void *);
};
static struct text_hb_api text_hb;
struct text_hb_face {
  stbtt_fontinfo *info;
  const unsigned char *data;
  long size;
  int offset;
  void *font;
};
static struct text_hb_face text_hb_faces[6];
struct text_custom_face {
  struct text_custom_face *next;
  uint32_t handle;
  size_t size;
  int index;
  unsigned char *bytes;
  stbtt_fontinfo info;
  struct text_hb_face hb;
};
static struct text_custom_face *text_custom_faces;
static uint32_t text_custom_count;
static struct text_custom_face *text_custom_find(uint32_t handle)
{
  for(struct text_custom_face *f=text_custom_faces; f; f=f->next)
    if(f->handle==handle) return f;
  return NULL;
}
static void text_hb_shutdown(void)
{
  while(text_custom_faces) {
    struct text_custom_face *f=text_custom_faces;
    text_custom_faces=f->next;
    if(f->hb.font) text_hb.font_destroy(f->hb.font);
    free(f->bytes);
    free(f);
  }
  text_custom_count=0;
  for(size_t i=0; i<6; ++i) if(text_hb_faces[i].font) {
      text_hb.font_destroy(text_hb_faces[i].font);
      text_hb_faces[i].font=NULL;
    }
  if(text_hb.library) {
    luna_os_library_close(text_hb.library);
    text_hb.library=NULL;
  }
}
static bool text_hb_load(void)
{
  if(text_hb.library) return true;
  const char *names[]= {
#if defined(_WIN32)
    "libharfbuzz-0.dll","harfbuzz.dll",
#elif defined(__APPLE__)
    "@rpath/libharfbuzz.0.dylib","libharfbuzz.0.dylib","/opt/homebrew/lib/libharfbuzz.0.dylib","/usr/local/lib/libharfbuzz.0.dylib",
#else
    "libharfbuzz.so.0","libharfbuzz.so",
#endif
    NULL
  };
  void *library=NULL;
  for(int i=0; names[i] && !library; ++i) library=luna_os_library_open_local(names[i]);
  if(!library) return false;
#define TEXT_HB_BIND(name) do {void *symbol=luna_os_library_symbol(library,"hb_" #name); \
 if(!symbol) {luna_os_library_close(library);memset(&text_hb,0,sizeof text_hb);return false;} \
 _Static_assert(sizeof text_hb.name==sizeof symbol,"host function pointer size");memcpy(&text_hb.name,&symbol,sizeof symbol);} while(0)
  TEXT_HB_BIND(blob_create);
  TEXT_HB_BIND(face_create_for_tables);
  TEXT_HB_BIND(face_destroy);
  TEXT_HB_BIND(font_create);
  TEXT_HB_BIND(font_destroy);
  TEXT_HB_BIND(ot_font_set_funcs);
  TEXT_HB_BIND(font_set_scale);
  TEXT_HB_BIND(buffer_create);
  TEXT_HB_BIND(buffer_destroy);
  TEXT_HB_BIND(buffer_reset);
  TEXT_HB_BIND(buffer_add_utf16);
  TEXT_HB_BIND(buffer_guess_segment_properties);
  TEXT_HB_BIND(buffer_set_direction);
  TEXT_HB_BIND(shape);
  TEXT_HB_BIND(buffer_get_glyph_infos);
  TEXT_HB_BIND(buffer_get_glyph_positions);
  TEXT_HB_BIND(buffer_allocation_successful);
#undef TEXT_HB_BIND
  text_hb.library=library;
  atexit(text_hb_shutdown);
  return true;
}
static uint32_t text_be32(const unsigned char *p)
{
  return ((uint32_t)p[0]<<24)|((uint32_t)p[1]<<16)|((uint32_t)p[2]<<8)|p[3];
}
static void *text_hb_table(void *face,uint32_t tag,void *data)
{
  (void)face;
  const struct text_hb_face *source=data;
  if(source->size<12 || source->offset<0 || (size_t)source->offset>(size_t)source->size-12) return NULL;
  const unsigned char *dir=source->data+source->offset;
  unsigned count=((unsigned)dir[4]<<8)|dir[5];
  if(count>((size_t)source->size-source->offset-12)/16) return NULL;
  for(unsigned i=0; i<count; ++i) {
    const unsigned char *table=dir+12+16*i;
    if(text_be32(table)!=tag) continue;
    uint32_t offset=text_be32(table+8),length=text_be32(table+12);
    if(offset>(size_t)source->size || length>(size_t)source->size-offset) return NULL;
    /* Duplicate tables: font reload/shutdown may release luna-ui's backing file. */
    return text_hb.blob_create((const char *)source->data+offset,length,0,NULL,NULL);
  }
  return NULL;
}
static void *text_hb_font(stbtt_fontinfo *info)
{
  stbtt_fontinfo *fonts[]= {&g_font_info,&g_bold_font_info,&g_cjk_font_info,&g_mono_font_info,&g_icon_font_info,&g_brand_font_info};
  size_t slot=0;
  while(slot<6 && fonts[slot]!=info) ++slot;
  struct text_hb_face *source=NULL;
  if(slot<6) source=&text_hb_faces[slot];
  else for(struct text_custom_face *f=text_custom_faces; f; f=f->next)
      if(&f->info==info) {
        source=&f->hb;
        break;
      }
  if(!source) return NULL;
  if(source->font && (source->data!=info->data || source->offset!=info->fontstart)) {
    text_hb.font_destroy(source->font);
    source->font=NULL;
  }
  if(!source->font) {
    source->info=info;
    source->data=info->data;
    source->offset=info->fontstart;
    source->size=slot<6 ? g_font_blob_sizes[slot] : source->size;
    void *face=text_hb.face_create_for_tables(text_hb_table,source,NULL);
    if(!face) return NULL;
    source->font=text_hb.font_create(face);
    text_hb.face_destroy(face);
    if(!source->font) return NULL;
    text_hb.ot_font_set_funcs(source->font);
  }
  return source->font;
}
static uint32_t text_codepoint(const uint16_t *text,size_t length,size_t *offset)
{
  uint32_t cp=text[(*offset)++];
  if(cp>=0xd800 && cp<=0xdbff && *offset<length && text[*offset]>=0xdc00 && text[*offset]<=0xdfff)
    cp=0x10000+((cp-0xd800)<<10)+(text[(*offset)++]-0xdc00);
  else if(cp>=0xd800 && cp<=0xdfff) cp=0xfffd;
  return cp;
}
/* A single face gets an exact allocation. When the font changes, reserve
 * space for the remaining UTF-16 units instead of growing on every switch. */
static bool text_reserve_glyphs(struct luna_text_run *run, size_t *capacity,
                                size_t count, size_t remaining)
{
  const size_t max = SIZE_MAX / sizeof *run->glyphs;
  if (count > max - run->count) return false;
  size_t need = run->count + count;
  if (need <= *capacity) return true;
  if (remaining <= max - need) need += remaining;
  struct luna_text_glyph *glyphs = realloc(run->glyphs, need * sizeof *glyphs);
  if (!glyphs) return false;
  run->glyphs = glyphs;
  *capacity = need;
  return true;
}

static stbtt_fontinfo *text_face(stbtt_fontinfo *custom, uint32_t cp)
{
  return custom && stbtt_FindGlyphIndex(custom, (int)cp) ? custom : font_for_codepoint((int)cp);
}

static bool text_shape_locked(const uint16_t *text,size_t length,size_t start,size_t item_count,float px,bool bold,stbtt_fontinfo *custom,int direction,struct luna_text_run *out)
{
  memset(out,0,sizeof *out);
  if(length>INT_MAX || start>length || item_count>length-start || !isfinite(px) || px<0 || px>32768 || (!text && length)) return false;
  if(!item_count || px==0) return true;
  /* No HarfBuzz on this host (macOS ships none): lay out one glyph per code
   * point with stb's advances.  No ligatures/kerning/RTL reordering, but the
   * guest's own dialogs (terms of service, ...) still measure and draw. */
  bool use_hb=text_hb_load();
  void *buffer=use_hb ? text_hb.buffer_create() : NULL;
  if(use_hb && !buffer) return false;
  int previous_bold=g_font_bold_hint;
  g_font_bold_hint=bold ? 1 : 0;
  bool good=true;
  size_t begin=start,limit=start+item_count,capacity=0;
  size_t end=begin;
  stbtt_fontinfo *next_face=text_face(custom,text_codepoint(text,limit,&end));
  while(begin<limit && good) {
    stbtt_fontinfo *info=next_face;
    if(!info) {
      good=false;
      break;
    }
    int ascent,descent,gap;
    stbtt_GetFontVMetrics(info,&ascent,&descent,&gap);
    float metric_scale=stbtt_ScaleForMappingEmToPixels(info,px);
    out->ascent=fminf(out->ascent,-ascent*metric_scale);
    out->descent=fmaxf(out->descent,-descent*metric_scale);
    size_t points=1;
    size_t next=end;
    while(end<limit) {
      next_face=text_face(custom,text_codepoint(text,limit,&next));
      if(next_face!=info) break;
      end=next;
      ++points;
    }
    if(!use_hb) {
      if(!text_reserve_glyphs(out,&capacity,points,limit-end)) {
        good=false;
        break;
      }
      size_t at=begin;
      while(at<end) {
        size_t from=at;
        uint32_t c=text_codepoint(text,end,&at);
        int index=stbtt_FindGlyphIndex(info,(int)c),adv=0,lsb=0;
        stbtt_GetGlyphHMetrics(info,index,&adv,&lsb);
        struct luna_text_glyph *g=&out->glyphs[out->count++];
        *g=(struct luna_text_glyph) {
          .font=info,.font_data=info->data,.glyph=(uint32_t)index,.cluster=(uint32_t)(from-start),
                                                                  .x=out->width,.y=0,.advance=adv*metric_scale
        };
        out->width+=g->advance;
        out->missing=out->missing || !g->glyph;
      }
      begin=end;
      end=next;
      continue;
    }
    void *font=text_hb_font(info);
    if(!font) {
      good=false;
      break;
    }
    if(begin!=start) text_hb.buffer_reset(buffer);
    int scale=(int)floorf(px*64+.5f);
    text_hb.font_set_scale(font,scale,scale);
    text_hb.buffer_add_utf16(buffer,text,(int)length,(unsigned)begin,(int)(end-begin));
    if(direction) text_hb.buffer_set_direction(buffer,direction==2 ? 5 : 4);
    text_hb.buffer_guess_segment_properties(buffer);
    text_hb.shape(font,buffer,NULL,0);
    unsigned count=0,positions_count=0;
    struct text_hb_info *glyphs=text_hb.buffer_get_glyph_infos(buffer,&count);
    struct text_hb_position *positions=text_hb.buffer_get_glyph_positions(buffer,&positions_count);
    if(!text_hb.buffer_allocation_successful(buffer) || positions_count!=count ||
       !text_reserve_glyphs(out,&capacity,count,limit-end)) {
      good=false;
      break;
    }
    for(unsigned i=0; i<count; ++i) {
      struct luna_text_glyph *g=&out->glyphs[out->count++];
      *g=(struct luna_text_glyph) {
        .font=info,.font_data=info->data,.glyph=glyphs[i].glyph,.cluster=(uint32_t)(glyphs[i].cluster-start),
                                                                .x=out->width+positions[i].x_offset/64.f,.y=-positions[i].y_offset/64.f,.advance=positions[i].x_advance/64.f
      };
      out->width+=g->advance;
      out->missing=out->missing || !g->glyph;
    }
    begin=end;
    end=next;
  }
  if(buffer) text_hb.buffer_destroy(buffer);
  g_font_bold_hint=previous_bold;
  if(!good) {
    free(out->glyphs);
    memset(out,0,sizeof *out);
  } else if (out->count && out->count < capacity) {
    /* Surrogate pairs and ligatures can leave unused slots in a mixed run. */
    struct luna_text_glyph *trimmed = realloc(out->glyphs, out->count * sizeof *trimmed);
    if (trimmed) out->glyphs = trimmed;
  }
  return good;
}
#include "luna_unicode.h"

bool luna_overlay_text_breaks(const uint16_t *text,size_t length,const char *locale,unsigned char *breaks)
{
  (void)locale;
  return luna_uc_breaks_utf16(text,length,breaks);
}

/* ICU supplies locale-tailored line boundaries when the host provides it.
 * The built-in Unicode tables still supply grapheme and mandatory breaks. */
struct UBreakIterator;
struct text_icu_break_api {
  struct UBreakIterator *(*open)(int, const char *, const uint16_t *, int32_t, int32_t *);
  void (*close)(struct UBreakIterator *);
  int32_t (*next)(struct UBreakIterator *);
};
static struct text_icu_break_api text_icu_break;
static pthread_once_t text_icu_break_once = PTHREAD_ONCE_INIT;

static bool text_icu_break_bind(void *library, int version)
{
  char suffix[12] = "";
  if (version) snprintf(suffix, sizeof suffix, "_%d", version);
  char name[48];
#define TEXT_ICU_BREAK_BIND(member) do { \
  snprintf(name, sizeof name, "ubrk_" #member "%s", suffix); \
  void *symbol = luna_os_library_symbol(library, name); \
  if (!symbol) return false; \
  _Static_assert(sizeof text_icu_break.member == sizeof symbol, "host function pointer size"); \
  memcpy(&text_icu_break.member, &symbol, sizeof symbol); \
} while (0)
  TEXT_ICU_BREAK_BIND(close);
  TEXT_ICU_BREAK_BIND(next);
  TEXT_ICU_BREAK_BIND(open);
#undef TEXT_ICU_BREAK_BIND
  return true;
}

static void text_icu_break_load(void)
{
#if defined(__APPLE__)
  const char *base = "/usr/lib/libicucore.A.dylib";
#elif defined(_WIN32)
  const char *base = "icu.dll";
#else
  const char *base = "libicuuc.so";
#endif
  void *library = luna_os_library_open_local(base);
  if (library) {
    if (text_icu_break_bind(library, 0)) return;
    for (int version = 100; version >= 72; --version)
      if (text_icu_break_bind(library, version)) return;
    luna_os_library_close(library);
  }
#if !defined(__APPLE__) && !defined(_WIN32)
  for (int version = 100; version >= 72; --version) {
    char name[32];
    snprintf(name, sizeof name, "libicuuc.so.%d", version);
    library = luna_os_library_open_local(name);
    if (!library) continue;
    if (text_icu_break_bind(library, version)) return;
    luna_os_library_close(library);
  }
#endif
}

bool luna_overlay_text_breaks_config(const uint16_t *text, size_t length, const char *locale,
                                    int style, int word_style, unsigned char *breaks)
{
  if (!luna_uc_breaks_utf16(text, length, breaks)) return false;
  if ((!style && !word_style) || !length || length > INT32_MAX) return true;
  pthread_once(&text_icu_break_once, text_icu_break_load);
  if (!text_icu_break.open) return true;

  static const char *const styles[] = { "", "lb=loose", "lb=normal", "lb=strict" };
  const char *line = (unsigned)style < sizeof styles / sizeof *styles ? styles[style] : "";
  const char *word = word_style == 1 ? "lw=phrase" : "";
  if (!*line && !*word) return true;
  char tailored_locale[80];
  snprintf(tailored_locale, sizeof tailored_locale, "%s@%s%s%s",
           locale && *locale ? locale : "root", line, *line && *word ? ";" : "", word);
  int32_t status = 0;
  enum { UBRK_LINE = 2 };
  struct UBreakIterator *iterator = text_icu_break.open(UBRK_LINE, tailored_locale, text, (int32_t)length, &status);
  if (status > 0 || !iterator) {
    if (iterator) text_icu_break.close(iterator);
    return true;
  }
  for (size_t i = 1; i < length; ++i)
    if (!(breaks[i] & 4)) breaks[i] &= (unsigned char)~1u;
  for (int32_t i; (i = text_icu_break.next(iterator)) >= 0;)
    if ((size_t)i <= length && (breaks[i] & 2)) breaks[i] |= 1;
  text_icu_break.close(iterator);
  return true;
}

/* Check the SFNT directory and every table range before handing data to stb.
 * Font parsing follows the same trusted-font model as the platform fonts. */
uint32_t luna_overlay_font_load(const void *data,size_t size,int index)
{
  if(!data || size<12 || size>INT_MAX || index<0) return 0;
  const unsigned char *bytes=data;
  size_t offset=0;
  if(!memcmp(bytes,"ttcf",4)) {
    uint32_t count=text_be32(bytes+8);
    if(count>(size-12)/4 || (uint32_t)index>=count) return 0;
    offset=text_be32(bytes+12+4*(size_t)index);
  } else if(index) return 0;
  if(offset>size-12) return 0;
  const unsigned char *dir=bytes+offset;
  if(text_be32(dir)!=0x00010000 && memcmp(dir,"OTTO",4) && memcmp(dir,"true",4)) return 0;
  unsigned count=((unsigned)dir[4]<<8)|dir[5];
  if(!count || count>(size-offset-12)/16) return 0;
  for(unsigned i=0; i<count; ++i) {
    const unsigned char *t=dir+12+16*i;
    size_t pos=text_be32(t+8),length=text_be32(t+12);
    if(pos>size || length>size-pos) return 0;
  }
  pthread_mutex_lock(&g_present_lock);
  for(struct text_custom_face *f=text_custom_faces; f; f=f->next)
    if(f->size==size && f->index==index && !memcmp(f->bytes,data,size)) {
      uint32_t handle=f->handle;
      pthread_mutex_unlock(&g_present_lock);
      return handle;
    }
  struct text_custom_face *f=calloc(1,sizeof *f);
  if(!f || text_custom_count==UINT32_MAX) {
    free(f);
    pthread_mutex_unlock(&g_present_lock);
    return 0;
  }
  f->bytes=malloc(size);
  if(!f->bytes) {
    free(f);
    pthread_mutex_unlock(&g_present_lock);
    return 0;
  }
  memcpy(f->bytes,data,size);
  if(!stbtt_InitFont(&f->info,f->bytes,(int)offset)) {
    free(f->bytes);
    free(f);
    pthread_mutex_unlock(&g_present_lock);
    return 0;
  }
  f->size=size;
  f->index=index;
  f->hb.size=(long)size;
  f->handle=++text_custom_count;
  f->next=text_custom_faces;
  text_custom_faces=f;
  uint32_t handle=f->handle;
  pthread_mutex_unlock(&g_present_lock);
  return handle;
}

bool luna_overlay_shape_font_context(uint32_t handle,const uint16_t *text,size_t length,size_t start,size_t count,float px,bool bold,int direction,struct luna_text_run *run)
{
  if(!run) return false;
  pthread_mutex_lock(&g_present_lock);
  if(!g_ready) luna_overlay_prepare_platform();
  struct text_custom_face *face=text_custom_find(handle);
  bool good=(!handle || face) && luna_prepare_font_metrics() &&
            text_shape_locked(text,length,start,count,px,bold,face ? &face->info : NULL,direction,run);
  if(!good) memset(run,0,sizeof *run);
  pthread_mutex_unlock(&g_present_lock);
  return good;
}
bool luna_overlay_shape_font_direction(uint32_t handle,const uint16_t *text,size_t length,float px,bool bold,int direction,struct luna_text_run *run)
{
  return luna_overlay_shape_font_context(handle,text,length,0,length,px,bold,direction,run);
}
bool luna_overlay_shape_font(uint32_t handle,const uint16_t *text,size_t length,float px,bool bold,struct luna_text_run *run)
{
  return luna_overlay_shape_font_direction(handle,text,length,px,bold,0,run);
}
bool luna_overlay_shape_text(const uint16_t *text,size_t length,float px,bool bold,struct luna_text_run *run)
{
  return luna_overlay_shape_font(0,text,length,px,bold,run);
}
/* Coverage bitmaps are shared: a screen of text is the same few hundred
 * (glyph, size) pairs every frame, and rasterizing them is the expensive part.
 * Direct-mapped; an entry still held by a caller is never replaced, the new
 * glyph is handed out uncached instead. */
#define GLYPH_CACHE_SLOTS 4096
struct glyph_slot {
  const void *font,*font_data;
  uint32_t glyph;
  uint32_t px_bits;
  unsigned char *coverage;
  int width,height,left,top;
  unsigned refs;
  bool used;
};
static struct glyph_slot g_glyph_cache[GLYPH_CACHE_SLOTS];

bool luna_overlay_raster_glyph(const struct luna_text_glyph *glyph,float px,struct luna_text_bitmap *bitmap)
{
  if(!glyph || !bitmap || !isfinite(px) || px<0 || px>32768) return false;
  memset(bitmap,0,sizeof *bitmap);
  pthread_mutex_lock(&g_present_lock);
  const stbtt_fontinfo *info=glyph->font;
  bool good=info && info->data==glyph->font_data && glyph->glyph<(uint32_t)info->numGlyphs;
  if(good && px>0) {
    uint32_t px_bits;
    memcpy(&px_bits,&px,sizeof px_bits);
    uint32_t h=((uint32_t)(uintptr_t)glyph->font_data>>4)*2654435761u^glyph->glyph*40503u^px_bits*2246822519u;
    struct glyph_slot *slot=&g_glyph_cache[(h^(h>>15))&(GLYPH_CACHE_SLOTS-1)];
    if(slot->used && slot->font==glyph->font && slot->font_data==glyph->font_data &&
        slot->glyph==glyph->glyph && slot->px_bits==px_bits) {
      __atomic_fetch_add(&slot->refs,1,__ATOMIC_RELAXED);
      bitmap->coverage=slot->coverage;
      bitmap->width=slot->width;
      bitmap->height=slot->height;
      bitmap->left=slot->left;
      bitmap->top=slot->top;
      bitmap->cache=slot;
      pthread_mutex_unlock(&g_present_lock);
      return true;
    }
    float scale=stbtt_ScaleForMappingEmToPixels(info,px);
    int x0,y0,x1,y1;
    stbtt_GetGlyphBitmapBox(info,(int)glyph->glyph,scale,scale,&x0,&y0,&x1,&y1);
    if(x1-x0>8192 || y1-y0>8192 || x1<x0 || y1<y0) good=false;
    else if(x1>x0 && y1>y0) {
      bitmap->coverage=stbtt_GetGlyphBitmap(info,scale,scale,(int)glyph->glyph,&bitmap->width,&bitmap->height,&bitmap->left,&bitmap->top);
      good=bitmap->coverage!=NULL;
      if(good && !__atomic_load_n(&slot->refs,__ATOMIC_ACQUIRE) && x1-x0<=256 && y1-y0<=256) {
        if(slot->used) stbtt_FreeBitmap(slot->coverage,NULL);
        *slot=(struct glyph_slot) {
          glyph->font,glyph->font_data,glyph->glyph,px_bits,bitmap->coverage,
                bitmap->width,bitmap->height,bitmap->left,bitmap->top,1,true
        };
        bitmap->cache=slot;
      }
    }
  }
  pthread_mutex_unlock(&g_present_lock);
  return good;
}
void luna_overlay_free_glyph(struct luna_text_bitmap *bitmap)
{
  if(!bitmap) return;
  if(bitmap->cache) {
    struct glyph_slot *slot=bitmap->cache;
    __atomic_fetch_sub(&slot->refs,1,__ATOMIC_RELEASE);
  } else stbtt_FreeBitmap(bitmap->coverage,NULL);
  memset(bitmap,0,sizeof *bitmap);
}

float luna_overlay_text_width(const char *text, float px, bool bold)
{
  if (!text || !*text || px <= 0.f) return 0.f;
  pthread_mutex_lock(&g_present_lock);
  if (!g_ready) luna_overlay_prepare_platform();
  bool ready=luna_prepare_font_metrics()!=0;
  float w=ready ? luna_measure_text(text,px,bold ? 1 : 0) : 0.f;
  pthread_mutex_unlock(&g_present_lock);
  return w;
}

float luna_overlay_line_height(float px)
{
  return luna_line_height(px > 0.f ? px : 14.f);
}

bool luna_overlay_font_metrics(uint32_t handle,float px, bool bold,
                               struct luna_overlay_font_metrics *metrics)
{
  if (!metrics || !isfinite(px) || px<0 || px>32768) return false;
  memset(metrics, 0, sizeof *metrics);
  pthread_mutex_lock(&g_present_lock);
  if (!g_ready) luna_overlay_prepare_platform();
  LunaFontMetrics face;
  struct text_custom_face *custom=text_custom_find(handle);
  bool ready=false;
  if(custom) {
    int ascent,descent,gap,x0,y0,x1,y1;
    stbtt_GetFontVMetrics(&custom->info,&ascent,&descent,&gap);
    stbtt_GetFontBoundingBox(&custom->info,&x0,&y0,&x1,&y1);
    float scale=stbtt_ScaleForMappingEmToPixels(&custom->info,px);
    face=(LunaFontMetrics) {
      .top=-y1*scale,.ascent=-ascent*scale,.descent=-descent*scale,
                                           .bottom=-y0*scale,.leading=gap*scale
    };
    ready=true;
  } else if(!handle) ready=luna_prepare_font_metrics() && luna_get_font_metrics(px,bold ? 1 : 0,&face);
  if (ready) {
    metrics->top = face.top;
    metrics->ascent = face.ascent;
    metrics->descent = face.descent;
    metrics->bottom = face.bottom;
    metrics->leading = face.leading;
  }
  pthread_mutex_unlock(&g_present_lock);
  return ready;
}

bool luna_overlay_get_font_metrics(float px,bool bold,struct luna_overlay_font_metrics *metrics)
{
  return luna_overlay_font_metrics(0,px,bold,metrics);
}

/* ======================================================================== *
 * The emulator's menu (right click)
 * ======================================================================== */

/* The right-click menu is a short main list; each group opens one panel beside it. */
enum { SUB_NONE, SUB_INPUT, SUB_DISPLAY, SUB_GRAPHICS, SUB_SOUND, SUB_LOCALE, SUB_WEBVIEW, SUB_PROFILE, SUB_GOOGLE, SUB_ENGINES, SUB_DEVICE, SUB_MEMORY, SUB_COUNT };

#define MENU_W 248
#define ROW_H 24
#define SEP_H 11
#define PAD 5
#define MAX_DEVICES 16
#define PROFILE_MAX 24

static pthread_mutex_t g_menu_lock = PTHREAD_MUTEX_INITIALIZER;
static atomic_bool g_guest_paused;
bool luna_guest_paused(void)
{
  return atomic_load_explicit(&g_guest_paused, memory_order_relaxed);
}
void luna_guest_set_paused(bool paused)
{
  atomic_store_explicit(&g_guest_paused, paused, memory_order_relaxed);
}
static bool   g_menu_open;
static double g_menu_x, g_menu_y;
static int    g_menu_w, g_menu_h;
static int    g_menu_sub;
static bool g_settings_open;
/* Pending API preference; driver state changes only on the next launch. */
static int g_graphics_choice = -1;
static char g_google_choice[65];
static int g_gl_identity_choice = -1;
static int g_locale_choice = -1;
static const struct {
  const char *tag, *label;
} g_locales[] = {
  {NULL,"System Default"}, {"ja-JP","日本語 (日本)"},
  {"en-US","English (United States)"}, {"ko-KR","한국어 (대한민국)"},
  {"zh-CN","简体中文 (中国)"}, {"zh-TW","繁體中文 (台灣)"},
  {"de-DE","Deutsch (Deutschland)"}, {"fr-FR","Français (France)"},
  {"es-ES","Español (España)"}, {"pt-BR","Português (Brasil)"}
};
static int locale_choice(void)
{
  if (g_locale_choice>=0) return g_locale_choice;
  const char *tag=getenv("LUNARIA_LOCALE");
  if (!tag || !*tag) return 0;
  for (size_t i=1; i<sizeof g_locales/sizeof *g_locales; ++i)
    if (!strcmp(tag,g_locales[i].tag)) return (int)i;
  return -1;
}
struct resolution {
  int width, height;
};
static const struct resolution g_resolutions[] = {
  {800, 450}, {1024, 576}, {1280, 720}, {1600, 900}, {1920, 1080}, {1024, 768}
};
static int g_settings_resolution = -1;
static int g_saved_resolution = -1;
static bool g_settings_loaded;
static bool g_resolution_dirty;
static void resolution_values(int index, int *width, int *height)
{
  *width = g_resolutions[index].width;
  *height = g_resolutions[index].height;
  if (g_menu_h > g_menu_w) {
    int t = *width;
    *width = *height;
    *height = t;
  }
}
struct menu_setting {
  const char *key, *label;
  int value, initial;
  const int *choices;
  size_t count;
};
static const int ram_choices[] = {512, 1024, 2048, 4096, 6144, 8192, 12288, 16384};
static const int cpu_choices[] = {1, 2, 4, 6, 8, 12, 16};
static const int engine_choices[] = {0, 1, 2, 3, 4, 6, 8};
static const int dpi_choices[] = {0, 160, 240, 320, 420, 480, 640};
#define SETTING(key, label, choices) {key, label, 0, 0, choices, sizeof choices / sizeof choices[0]}
static struct menu_setting g_settings[] = {
  SETTING("LUNARIA_MEM_TOTAL_MB", "Memory reported to Android (MiB)", ram_choices),
  SETTING("LUNARIA_CPU_COUNT", "CPU cores reported to Android", cpu_choices),
  SETTING("LUNARIA_A64_ENGINES", "Parallel execution engines", engine_choices),
  SETTING("LUNARIA_DPI", "Screen density (DPI)", dpi_choices),
};
#undef SETTING
static void settings_load(void)
{
  g_settings_resolution = g_saved_resolution;
  g_resolution_dirty = false;
  for (size_t i = 0; i < sizeof g_settings / sizeof g_settings[0]; ++i) {
    struct menu_setting *v = &g_settings[i];
    if (!g_settings_loaded) {
      const char *env = getenv(v->key);
      v->initial = env ? atoi(env) : i == 0 ? 6144 : i == 1 ? (int)lunaria_cpu_count() : 0;
    }
    v->value = v->initial;
  }
  g_settings_loaded = true;
}
static char   g_menu_dev_name[MAX_DEVICES][128], g_menu_dev_desc[MAX_DEVICES][128];
static int    g_menu_ndev;
static char   g_menu_notice[256];
static atomic_uint_fast64_t g_menu_notice_until_ns;
#define KEYMAP_PAGE 10
struct keymap_file {
  char name[256];
  int directory;
};
static struct keymap_file *g_keyfiles;
static int g_keyfiles_cap;
static char g_keydir[4096];
static int g_nkeyfiles, g_keypage;
static bool g_keydir_error;
static int keyfile_compare(const void *a, const void *b)
{
  const struct keymap_file *x = a, *y = b;
  return x->directory != y->directory ? y->directory - x->directory : strcmp(x->name, y->name);
}
static bool keyfile_path(char *out, size_t cap, const char *name)
{
  return snprintf(out, cap, "%s%s%s", g_keydir, luna_streq(g_keydir, "/") ? "" : "/", name) < (int)cap;
}
static void keyfiles_read(void)
{
  g_nkeyfiles = 0;
  g_keypage = 0;
  if (!g_keydir[0]) {
    char path[4096];
    luna_keymap_current(path, sizeof path);
    if (strcmp(path, "off")) snprintf(g_keydir, sizeof g_keydir, "%s", path);
    else if (luna_os_executable_path(g_keydir, sizeof g_keydir) < 0) strcpy(g_keydir, ".");
    char *slash = strrchr(g_keydir, '/');
    if (slash) {
      *slash = 0;
      if (luna_streq(path, "off")) {
        size_t n = strlen(g_keydir);
        if (n + 9 < sizeof g_keydir) strcpy(g_keydir + n, "/keymaps");
      }
    } else strcpy(g_keydir, ".");
    if (!g_keydir[0]) strcpy(g_keydir, "/");
  }
  char resolved[4096];
  if (luna_file_realpath(g_keydir, resolved, sizeof resolved)) snprintf(g_keydir, sizeof g_keydir, "%s", resolved);
  DIR *dir = opendir(g_keydir);
  g_keydir_error = !dir;
  if (!dir) return;
  struct dirent *entry;
  while ((entry = readdir(dir))) {
    if (luna_streq(entry->d_name, ".") || luna_streq(entry->d_name, "..")) continue;
    char path[4096];
    struct stat st;
    if (!keyfile_path(path, sizeof path, entry->d_name) || stat(path, &st) ||
        (!S_ISREG(st.st_mode) && !S_ISDIR(st.st_mode))) continue;
    if (g_nkeyfiles == g_keyfiles_cap) {
      int cap = g_keyfiles_cap ? g_keyfiles_cap * 2 : 32;
      void *files = realloc(g_keyfiles, (size_t)cap * sizeof g_keyfiles[0]);
      if (!files) {
        g_keydir_error = true;
        break;
      }
      g_keyfiles = files;
      g_keyfiles_cap = cap;
    }
    struct keymap_file *f = &g_keyfiles[g_nkeyfiles++];
    snprintf(f->name, sizeof f->name, "%s", entry->d_name);
    f->directory = S_ISDIR(st.st_mode);
  }
  closedir(dir);
  qsort(g_keyfiles, g_nkeyfiles, sizeof g_keyfiles[0], keyfile_compare);
}


/* macOS context-menu look: a translucent vibrancy panel, 13px system text,
 * rounded selection in the accent blue, hairline separators. */
static const char g_menu_style[] =
  "#luna-menu-backdrop{position:absolute;left:0;top:0;right:0;bottom:0;"
  "background:transparent;}"
  ".lm{position:absolute;width:" "248" "px;padding:5px;border-radius:10px;"
  "background:rgba(242,242,246,0.80);backdrop-filter:blur(24px) saturate(1.8);"
  "border:1px solid rgba(0,0,0,0.14);box-shadow:0 12px 36px rgba(0,0,0,0.30);"
  "font-size:13px;color:#1d1d1f;}"
  ".li{position:relative;height:24px;line-height:24px;padding:0 12px 0 24px;"
  "border-radius:5px;white-space:nowrap;overflow:hidden;cursor:pointer;}"
  ".li:hover{background:#0a64d8;color:#ffffff;}"
  ".li.dis{color:#a1a1a6;cursor:default;}"
  ".li.dis:hover{background:transparent;color:#a1a1a6;}"
  /* the checkmark is drawn, not a glyph: every font has a box */
  ".ck{display:block;position:absolute;left:10px;top:6px;width:4px;height:9px;"
  "border-right:2px solid #1d1d1f;border-bottom:2px solid #1d1d1f;transform:rotate(45deg);}"
  ".li:hover .ck{border-right:2px solid #ffffff;border-bottom:2px solid #ffffff;}"
  ".kb{position:absolute;right:12px;top:0;color:#8e8e93;font-size:12px;}"
  ".li:hover .kb{color:#ffffff;}"
  ".sep{height:1px;margin:5px 10px;background:rgba(0,0,0,0.13);}"
  ".hd{height:22px;line-height:22px;padding:0 12px;font-size:11px;"
  "font-weight:bold;color:#8e8e93;}"
  ".hud{position:absolute;left:50%;top:18px;transform:translate(-50%,0);"
  "padding:8px 16px;border-radius:10px;background:rgba(30,30,32,0.78);"
  "backdrop-filter:blur(20px);color:#ffffff;font-size:13px;white-space:nowrap;"
  "pointer-events:none;}";

struct menu_buf {
  struct overlay_text *text;
  size_t len, cap;
};

static void menu_append(struct menu_buf *b, const char *s, size_t n)
{
  if (!n || n > SIZE_MAX - b->len - 1) return;
  size_t need = b->len + n + 1;
  if (need > b->cap) {
    size_t cap = b->cap ? b->cap * 2 : 256;
    if (cap < need) cap = need <= SIZE_MAX - 256 ? need + 256 : need;
    struct overlay_text *g = overlay_text_resize(b->text, cap);
    if (!g) return;
    b->text = g;
    b->cap = cap;
  }
  memcpy(b->text->data + b->len, s, n);
  b->len += n;
  b->text->data[b->len] = 0;
}

static void menu_put(struct menu_buf *b, const char *s)
{
  menu_append(b, s, strlen(s));
}

static void menu_put_text(struct menu_buf *b, const char *s)
{
  while (*s) {
    size_t n = strcspn(s, "<>&\"");
    menu_append(b, s, n);
    s += n;
    if (!*s) break;
    switch (*s++) {
      case '<': menu_put(b, "&lt;"); break;
      case '>': menu_put(b, "&gt;"); break;
      case '&': menu_put(b, "&amp;"); break;
      case '"': menu_put(b, "&quot;"); break;
    }
  }
}

/* One row.  id NULL: disabled.  check: a ✓ in the gutter.  key: the
 * right-hand hint (a shortcut, a value, or ▸ for a submenu). */
static int menu_item(struct menu_buf *b, const char *id, const char *label, bool check, const char *key)
{
  if (id) {
    menu_put(b, "<div id=\"luna-menu-");
    menu_put(b, id);
    menu_put(b, "\" class=\"li\">");
  } else menu_put(b, "<div class=\"li dis\">");
  if (check) menu_put(b, "<span class=\"ck\"></span>");
  menu_put_text(b, label);
  if (key && *key) {
    menu_put(b, "<span class=\"kb\">");
    menu_put_text(b, key);
    menu_put(b, "</span>");
  }
  menu_put(b, "</div>");
  return ROW_H;
}

static int menu_sep(struct menu_buf *b) {
  menu_put(b, "<div class=\"sep\"></div>");
  return SEP_H;
}

static int menu_header(struct menu_buf *b, const char *label)
{
  menu_put(b, "<div class=\"hd\">");
  menu_put_text(b, label);
  menu_put(b, "</div>");
  return 22;
}

static int menu_clampi(int v, int lo, int hi) {
  return v < lo ? lo : v > hi ? hi : v;
}

/* The main panel's rows; returns its height and records the top of each
 * group's row in parent_y[], where its panel is anchored. */
static int menu_main_rows(struct menu_buf *b, int parent_y[SUB_COUNT])
{
  static const char arrow[] = "\xe2\x80\xba";
  int y = PAD;
  y += menu_item(b, "back", "Back", false, "Esc");
  enum dvm_browser_screen screen = dvm_browser_screen();
  if (screen != DVM_BROWSER_SCREEN_NONE) {
    y += menu_item(b, screen == DVM_BROWSER_SCREEN_WEBVIEW ? "screen-game" : NULL,
                   "Game Screen", screen == DVM_BROWSER_SCREEN_GAME, NULL);
    y += menu_item(b, screen == DVM_BROWSER_SCREEN_GAME ? "screen-webview" : NULL,
                   "WebView Screen", screen == DVM_BROWSER_SCREEN_WEBVIEW, NULL);
  }
  y += menu_item(b, "pause", luna_guest_paused() ? "Resume" : "Pause", false, NULL);
  y += menu_sep(b);
  parent_y[SUB_INPUT] = y;
  y += menu_item(b, "sub-input", "Input", false, arrow);
  parent_y[SUB_DISPLAY] = y;
  y += menu_item(b, "sub-display", "Display", false, arrow);
  parent_y[SUB_GRAPHICS] = y;
  y += menu_item(b, "sub-graphics", "Graphics API", false, arrow);
  parent_y[SUB_ENGINES] = y;
  y += menu_item(b, "sub-engines", "CPU engines", false, arrow);
  parent_y[SUB_MEMORY] = y;
  y += menu_item(b, "sub-memory", "Memory (RAM)", false, arrow);
  parent_y[SUB_SOUND] = y;
  y += menu_item(b, "sub-sound", "Sound", false, arrow);
  parent_y[SUB_LOCALE] = y;
  y += menu_item(b, "sub-locale", "Language", false, arrow);
  const bool network = arm_exec_network_enabled() != 0;
  y += menu_item(b, "network", "Network", network, network ? "On" : "Off");
  y += menu_sep(b);
  parent_y[SUB_WEBVIEW] = y;
  y += menu_item(b, "sub-webview", "WebView", false, arrow);
  y += menu_item(b, "settings", "Settings...", false, NULL);
  y += menu_sep(b);
  if (getenv("ANDROID_PACKAGE_NAME")) {
    parent_y[SUB_DEVICE] = y;
    y += menu_item(b, "sub-device", "Device profile", false, lunaria_device()->key);
    parent_y[SUB_PROFILE] = y;
    char label[256];
    snprintf(label, sizeof label, "%s", luna_apk_profile_current());
    y += menu_item(b, "sub-profile", "Profile", false, label);
    parent_y[SUB_GOOGLE] = y;
    y += menu_item(b, "sub-google", "Google services", false, arrow);
    y += menu_item(b, "restart", "Restart", false, NULL);
    y += menu_item(b, "launcher", "Back to launcher", false, NULL);
  }
  y += menu_item(b, "quit", "Quit Lunaria", false, NULL);
  return y + PAD;
}

/* One row of the keyboard-layout page size: what fits under the fixed rows. */
static int menu_keymap_page(void)
{
  const int fit = (g_menu_h - 330) / ROW_H;
  return fit < 4 ? 4 : fit > KEYMAP_PAGE ? KEYMAP_PAGE : fit;
}

static int menu_sub_rows(struct menu_buf *b)
{
  int y = PAD;
  char id[80];
  const int page = menu_keymap_page();
  if (g_menu_sub == SUB_INPUT) {
    y += menu_item(b, "paste", "Paste Clipboard as Typing", false, NULL);
    y += menu_item(b, "record", "Record Input", luna_record_active() != 0, "F9");
    {
      char last[8];
      luna_record_last_path(last, sizeof last);
      y += menu_item(b, last[0] || getenv("LUNARIA_PLAY") || luna_play_active() ? "play" : NULL,
                     "Play Recording", luna_play_active() != 0, "F10");
    }
    y += menu_sep(b);
    char current[4096];
    luna_keymap_current(current, sizeof current);
    y += menu_header(b, "KEYBOARD CONTROLS");
    y += menu_item(b, "km-off", "Off", luna_streq(current, "off"), NULL);
    y += menu_item(b, strcmp(current, "off") ? "km-reload" : NULL, "Reload Current File", false, NULL);
    y += menu_sep(b);
    y += menu_item(b, "km-up", "Parent Folder", false, "..");
    const char *base = strrchr(g_keydir, '/');
    y += menu_header(b, base && base[1] ? base + 1 : g_keydir);
    for (int i = g_keypage * page; i < g_nkeyfiles && i < (g_keypage + 1) * page; ++i) {
      char path[4096];
      keyfile_path(path, sizeof path, g_keyfiles[i].name);
      snprintf(id, sizeof id, "km-file-%d", i);
      y += menu_item(b, id, g_keyfiles[i].name, !strcmp(current, path), g_keyfiles[i].directory ? "\xe2\x80\xba" : NULL);
    }
    if (!g_nkeyfiles) y += menu_item(b, NULL, g_keydir_error ? "Cannot read folder" : "No files", false, NULL);
    if (g_nkeyfiles > page) {
      y += menu_sep(b);
      y += menu_item(b, g_keypage ? "km-prev" : NULL, "Previous Page", false, NULL);
      y += menu_item(b, (g_keypage + 1) * page < g_nkeyfiles ? "km-next" : NULL, "Next Page", false, NULL);
    }
  } else if (g_menu_sub == SUB_DISPLAY) {
    y += menu_item(b, "full", arm_exec_is_fullscreen() ? "Exit Full Screen" : "Enter Full Screen", false, NULL);
    y += menu_item(b, "rotate-device", g_menu_h > g_menu_w ? "Switch to Landscape" : "Switch to Portrait", false, NULL);
    y += menu_item(b, "shot", "Take Screenshot", false, "F12");
    y += menu_item(b, "hud", "Performance HUD", luna_hud_shown(), NULL);
    y += menu_sep(b);
    y += menu_header(b, "RESOLUTION");
    for (size_t i = 0; i < sizeof g_resolutions / sizeof g_resolutions[0]; ++i) {
      int width, height;
      char label[32];
      resolution_values((int)i, &width, &height);
      snprintf(id, sizeof id, "res-%zu", i);
      snprintf(label, sizeof label, "%d x %d", width, height);
      y += menu_item(b, id, label, width == g_menu_w && height == g_menu_h, NULL);
    }
    y += menu_sep(b);
    y += menu_header(b, "SCREEN DENSITY (DPI)");
    if (!g_settings_loaded) settings_load();
    int dpi = 0;
    for (size_t i = 0; i < sizeof g_settings / sizeof g_settings[0]; ++i)
      if (luna_streq(g_settings[i].key, "LUNARIA_DPI")) dpi = g_settings[i].initial;
    for (size_t i = 0; i < sizeof dpi_choices / sizeof dpi_choices[0]; ++i) {
      char label[32];
      snprintf(id, sizeof id, "dpi-%zu", i);
      snprintf(label, sizeof label, "%d DPI", dpi_choices[i]);
      if (!dpi_choices[i]) snprintf(label, sizeof label, "Automatic (now %d DPI)", lunaria_screen()->density);
      y += menu_item(b, id, label,
                     dpi == dpi_choices[i], NULL);
    }
    y += menu_item(b, NULL, "Applies on restart", false, NULL);
  } else if (g_menu_sub == SUB_MEMORY) {
    if (!g_settings_loaded) settings_load();
    int ram = 0;
    for (size_t i = 0; i < sizeof g_settings / sizeof g_settings[0]; ++i)
      if (luna_streq(g_settings[i].key, "LUNARIA_MEM_TOTAL_MB")) ram = g_settings[i].initial;
    y += menu_header(b, "MEMORY REPORTED TO ANDROID");
    for (size_t i = 0; i < sizeof ram_choices / sizeof ram_choices[0]; ++i) {
      char id[32], label[32];
      snprintf(id, sizeof id, "ram-%zu", i);
      if (ram_choices[i] < 1024) snprintf(label, sizeof label, "%d MiB", ram_choices[i]);
      else snprintf(label, sizeof label, "%d GiB", ram_choices[i] / 1024);
      y += menu_item(b, id, label, ram == ram_choices[i], NULL);
    }
    y += menu_item(b, NULL, "Applies on restart", false, NULL);
  } else if (g_menu_sub == SUB_GRAPHICS) {
    if (g_graphics_choice < 0) {
      const char *env = getenv("LUNARIA_VULKAN");
      g_graphics_choice = !env || env[0] != '0';
    }
    y += menu_header(b, "GRAPHICS API");
    y += menu_item(b, "gfx-vulkan", "Vulkan (default)", g_graphics_choice == 1, NULL);
    y += menu_item(b, "gfx-opengl", "OpenGL ES", g_graphics_choice == 0, NULL);
    y += menu_sep(b);
    if (g_gl_identity_choice < 0) {
      const char *env = getenv("LUNARIA_GL_IDENTITY");
      g_gl_identity_choice = env && luna_streq(env, "host");
    }
    y += menu_header(b, "GL IDENTITY");
    y += menu_item(b, "glid-device", "Device: ARM / Mali-G78", g_gl_identity_choice == 0, NULL);
    y += menu_item(b, "glid-host", "Host driver", g_gl_identity_choice == 1, NULL);
    y += menu_sep(b);
    y += menu_item(b, NULL, "Restart the app to apply", false, NULL);
  } else if (g_menu_sub == SUB_ENGINES) {
    /* How many guest threads run at the same time, each on its own host thread (0 = by core count). */
    const char *env = getenv("LUNARIA_A64_ENGINES");
    const int cur = env ? atoi(env) : 0;
    static const int counts[] = { 0, 1, 2, 3, 4, 6, 8 };
    y += menu_header(b, "A64 ENGINES");
    for (size_t i = 0; i < sizeof counts / sizeof counts[0]; ++i) {
      char label[32];
      snprintf(id, sizeof id, "ae-%d", counts[i]);
      if (counts[i]) snprintf(label, sizeof label, "%d", counts[i]);
      else snprintf(label, sizeof label, "Automatic (now %u)", arm_exec_engine_count());
      y += menu_item(b, id, label, cur == counts[i], NULL);
    }
    y += menu_sep(b);
    y += menu_item(b, NULL, "Restart the app to apply", false, NULL);
  } else if (g_menu_sub == SUB_SOUND) {
    char v[16];
    snprintf(v, sizeof v, "%d%%", (int)(luna_os_audio_volume() * 100.0f + 0.5f));
    y += menu_item(b, "volup", "Volume Up", false, v);
    y += menu_item(b, "voldown", "Volume Down", false, NULL);
    y += menu_item(b, "mute", "Mute", luna_os_audio_muted() != 0, NULL);
    y += menu_sep(b);
    y += menu_header(b, "SOUND OUTPUT");
    const char *cur = luna_os_audio_device();
    /* "None" closes the playback device so another program can open the
     * card.  Mute only zeros samples and still holds the PCM. */
    y += menu_item(b, "dev-off", "None", cur && luna_streq(cur, "off"), NULL);
    y += menu_sep(b);
    for (int i = 0; i < g_menu_ndev; ++i) {
      snprintf(id, sizeof id, "dev-%d", i);
      y += menu_item(b, id, g_menu_dev_desc[i], cur && !strcmp(cur, g_menu_dev_name[i]), NULL);
    }
    if (!g_menu_ndev) y += menu_item(b, NULL, "No output devices", false, NULL);
  } else if (g_menu_sub == SUB_LOCALE) {
    y += menu_header(b,"DEVICE LANGUAGE");
    y += menu_item(b,NULL,"Applies on restart",false,NULL);
    for (size_t i=0; i<sizeof g_locales/sizeof *g_locales; ++i) {
      snprintf(id,sizeof id,"locale-%zu",i);
      y += menu_item(b,id,g_locales[i].label,locale_choice()==(int)i,NULL);
    }
  } else if (g_menu_sub == SUB_WEBVIEW) {
    y += menu_item(b, dvm_webview_count() ? "reload" : NULL, "Reload WebView", false, NULL);
    y += menu_sep(b);
    {
      static const int pct[] = { 75, 100, 125, 150, 175, 200, 250, 300 };
      const int cur = (int)(dvm_webview_zoom() * 100.0f + 0.5f);
      y += menu_header(b, "WEBVIEW ZOOM");
      y += menu_item(b, "zoom-0", "Device Density", false, NULL);
      y += menu_sep(b);
      for (size_t i = 0; i < sizeof pct / sizeof pct[0]; ++i) {
        char label[16];
        snprintf(id, sizeof id, "zoom-%d", pct[i] * 10);
        snprintf(label, sizeof label, "%d%%", pct[i]);
        y += menu_item(b, id, label, cur == pct[i], NULL);
      }
    }
    y += menu_sep(b);
    {
      static const char *const names[] = { "auto", "chrome", "luna", "off" };
      static const char *const labels[] = { "Automatic", "Chrome / Chromium",
                                            "luna-browser", "Off"
                                          };
      const char *cur = dvm_webview_engine();
      y += menu_header(b, "WEBVIEW ENGINE");
      for (int i = 0; i < 4; ++i) {
        snprintf(id, sizeof id, "eng-%s", names[i]);
        y += menu_item(b, id, labels[i], cur && !strcmp(cur, names[i]), NULL);
      }
    }
  } else if (g_menu_sub == SUB_GOOGLE) {
    const bool installed = luna_apk_google_services_installed() != 0;
    const bool busy = luna_apk_google_services_busy() != 0;
    if (!g_google_choice[0]) snprintf(g_google_choice, sizeof g_google_choice, "%s", luna_google_profile_current());
    y += menu_header(b, "GOOGLE SERVICES");
    y += menu_item(b, NULL, installed ? "Play services installed" : "Play services not installed", false, NULL);
    y += menu_item(b, NULL, luna_apk_google_package_installed("com.android.vending") ? "Play Store installed" : "Play Store missing", false, NULL);
    y += menu_item(b, NULL, luna_apk_google_package_installed("com.google.android.gsf") ? "Services Framework installed" : "Services Framework missing", false, NULL);
    y += menu_item(b, "google-off", "Do not use Google services", !luna_google_services_enabled(), NULL);
    y += menu_item(b, busy ? NULL : "google-install", "Install Google APK / XAPK...", false, NULL);
    y += menu_item(b, installed && !busy ? "google-new" : NULL, "Sign in to a new environment...", false, NULL);
    y += menu_item(b, installed && !busy ? "google-signin" : NULL, "Sign in to selected environment...", false, NULL);
    y += menu_sep(b);
    y += menu_header(b, "SAVED ENVIRONMENTS");
    char profiles[PROFILE_MAX][65];
    const int count = luna_apk_google_profile_list(profiles, PROFILE_MAX);
    for (int i = 0; i < count; ++i) {
      char label[128];
      int accounts = luna_apk_google_profile_accounts(profiles[i]);
      snprintf(id, sizeof id, "google-use-%s", profiles[i]);
      snprintf(label, sizeof label, "%s (%d saved account%s)", profiles[i], accounts, accounts == 1 ? "" : "s");
      y += menu_item(b, id, label, !strcmp(profiles[i], g_google_choice), NULL);
    }
    y += menu_sep(b);
    y += menu_item(b, NULL, busy ? "Google services window is open" : "Uses this app's data folder", false, NULL);
    y += menu_item(b, NULL, "Restart app to apply changes", false, NULL);
  } else if (g_menu_sub == SUB_DEVICE) {
    const char *cur = lunaria_device()->key;
    y += menu_header(b, "DEVICE PROFILE");
    for (const struct lunaria_device *const *dev = lunaria_device_list(); *dev; ++dev) {
      snprintf(id, sizeof id, "device-id-%s", (*dev)->key);
      y += menu_item(b, id, (*dev)->model, !strcmp((*dev)->key, cur), (*dev)->key);
    }
    y += menu_sep(b);
    y += menu_item(b, NULL, "Switching restarts the app", false, NULL);
  } else if (g_menu_sub == SUB_PROFILE) {
    char names[PROFILE_MAX][65];
    const int n = luna_apk_profile_list(names, PROFILE_MAX);
    const char *cur = luna_apk_profile_current();
    y += menu_header(b, "PROFILE");
    y += menu_item(b, "profile-new", "New Profile", false, NULL);
    y += menu_sep(b);
    for (int i = 0; i < n; ++i) {
      snprintf(id, sizeof id, "profile-id-%s", names[i]);
      y += menu_item(b, id, names[i], !strcmp(names[i], cur), NULL);
    }
    y += menu_item(b, NULL, "Switching restarts the app", false, NULL);
  }
  return y + PAD;
}

static void menu_panel(struct menu_buf *doc, const struct menu_buf *rows,
                       int x, int y, int height, int room)
{
  char tag[160];
  if (height > room)
    snprintf(tag, sizeof tag, "<div class=\"lm\" style=\"left:%dpx;top:%dpx;max-height:%dpx;overflow-y:auto;\">",
             x, y, room - 2 * PAD);
  else
    snprintf(tag, sizeof tag, "<div class=\"lm\" style=\"left:%dpx;top:%dpx;\">", x, y);
  menu_put(doc, tag);
  if (rows->len) menu_append(doc, rows->text->data, rows->len);
  menu_put(doc, "</div>");
}

/* Publishes the current state; g_menu_lock held. */
static void menu_publish_locked(void)
{
  if (!g_menu_open) {
    if (g_menu_notice[0]) {
      struct menu_buf b = { 0 };
      menu_put(&b, "<div class=\"hud\">");
      menu_put_text(&b, g_menu_notice);
      menu_put(&b, "</div>");
      overlay_take_menu(b.text, g_menu_style, false);
    } else luna_overlay_set_menu(NULL, NULL, false);
    return;
  }
  if (g_settings_open) {
    struct menu_buf doc = {0};
    const int width = g_menu_w < 488 ? g_menu_w - 16 : 472;
    menu_put(&doc, "<div id=\"luna-menu-backdrop\"></div>");
    char tag[128];
    snprintf(tag, sizeof tag, "<div class=\"lm\" style=\"left:%dpx;top:%dpx;width:%dpx;\">",
              (g_menu_w - width) / 2, menu_clampi((g_menu_h - 310) / 2, 8, g_menu_h), width);
    menu_put(&doc, tag);
    menu_header(&doc, "SETTINGS — THIS APP");
    menu_item(&doc, NULL, "Resolution applies now; other changes on restart.", false, NULL);
    menu_sep(&doc);
    for (size_t i = 0; i < sizeof g_settings / sizeof g_settings[0]; ++i) {
      char id[32], value[32];
      snprintf(id, sizeof id, "setting-%zu", i);
      snprintf(value, sizeof value, "%d", g_settings[i].value);
      if (!g_settings[i].value) {
        if (luna_streq(g_settings[i].key, "LUNARIA_A64_ENGINES")) snprintf(value, sizeof value, "Auto (%u)", arm_exec_engine_count());
        else if (luna_streq(g_settings[i].key, "LUNARIA_DPI")) snprintf(value, sizeof value, "Auto (%d)", lunaria_screen()->density);
        else snprintf(value, sizeof value, "Automatic");
      }
      menu_item(&doc, id, g_settings[i].label, false, value);
    }
    char resolution[32];
    int rw = g_menu_w, rh = g_menu_h;
    if (g_settings_resolution >= 0) resolution_values(g_settings_resolution, &rw, &rh);
    snprintf(resolution, sizeof resolution, "%d x %d", rw, rh);
    menu_item(&doc, "settings-resolution", "Resolution", false, resolution);
    menu_item(&doc, NULL, "Click a value to choose the next preset.", false, NULL);
    menu_item(&doc, NULL, "Global config / environment overrides take priority.", false, NULL);
    menu_sep(&doc);
    menu_item(&doc, "settings-save", "Save", false, NULL);
    menu_item(&doc, "settings-cancel", "Cancel", false, NULL);
    if (g_menu_notice[0]) menu_item(&doc, NULL, g_menu_notice, false, NULL);
    menu_put(&doc, "</div>");
    overlay_take_menu(doc.text, g_menu_style, true);
    return;
  }
  struct menu_buf rows = { 0 }, doc = { 0 };
  int parent_y[SUB_COUNT] = { 0 };
  const int room = g_menu_h - 8;               /* a panel never outgrows the window */
  const int natural_h = menu_main_rows(&rows, parent_y);
  int h = natural_h;
  const int mx = menu_clampi((int)g_menu_x, 4, g_menu_w - MENU_W - 4 > 4 ? g_menu_w - MENU_W - 4 : 4);
  if (h > room) h = room;
  const int my = menu_clampi((int)g_menu_y, 4, g_menu_h - h - 4 > 4 ? g_menu_h - h - 4 : 4);
  menu_put(&doc, "<div id=\"luna-menu-backdrop\"></div>");
  menu_panel(&doc, &rows, mx, my, natural_h, room);
  if (g_menu_sub != SUB_NONE) {
    rows.len = 0;
    const int sub_natural = menu_sub_rows(&rows);
    int sh = sub_natural > room ? room : sub_natural;
    /* To the right of the menu, the parent row at its first item; to the
     * left when that would leave the surface. */
    int sx = mx + MENU_W - 4;
    if (sx + MENU_W > g_menu_w - 4) sx = mx - MENU_W + 4;
    const int sy = menu_clampi(my + parent_y[g_menu_sub] - PAD - 22, 4, g_menu_h - sh - 4 > 4 ? g_menu_h - sh - 4 : 4);
    menu_panel(&doc, &rows, sx, sy, sub_natural, room);
  }
  overlay_text_release(rows.text);
  if (g_menu_notice[0]) {
    menu_put(&doc, "<div class=\"hud\">");
    menu_put_text(&doc, g_menu_notice);
    menu_put(&doc, "</div>");
  }
  overlay_take_menu(doc.text, g_menu_style, true);
}

static void menu_notice_locked(const char *msg)
{
  snprintf(g_menu_notice, sizeof g_menu_notice, "%s", msg);
  g_menu_notice_until_ns = overlay_ns() + 2500000000ull;
}

/* The "Screenshot saved" notice names the file, so it is raised once the picture is
 * taken: up before, it would be in the picture.  Guarded by g_menu_lock. */
static char g_shot_notice[256];

void luna_overlay_screenshot_taken(void)
{
  pthread_mutex_lock(&g_menu_lock);
  if (g_shot_notice[0]) {
    menu_notice_locked(g_shot_notice);
    g_shot_notice[0] = '\0';
    menu_publish_locked();
  }
  pthread_mutex_unlock(&g_menu_lock);
}

/* The clipboard, typed into whatever has the text focus: the emulator's
 * input method, or a WebView page. */
static int menu_paste_clipboard(void)
{
  char *text = arm_exec_clipboard_get();
  if (!text) return -1;
  const bool ime = luna_ime_active();
  if (!ime && luna_overlay_web_text(text)) {
    const int typed = text[0] != 0;
    free(text);
    return typed;
  }
  int typed = 0;
  for (const unsigned char *p = (const unsigned char *)text; *p; ) {
    uint32_t cp = *p;
    int n = cp >= 0xf0 ? 3 : cp >= 0xe0 ? 2 : cp >= 0xc0 ? 1 : 0;
    cp &= n == 3 ? 7u : n == 2 ? 15u : n == 1 ? 31u : 127u;
    ++p;
    while (n-- > 0 && (*p & 0xc0) == 0x80) cp = (cp << 6) | (*p++ & 63u);
    if (cp == '\r') continue;
    if (ime) {
      luna_ime_char(cp);
      ++typed;
    }
    else if (luna_overlay_web_char(cp)) ++typed;
    else break;
  }
  free(text);
  return typed;
}

static void menu_stamp_path(char *out, size_t cap, const char *folder, const char *ext)
{
  const char *home = getenv("HOME");
  char dir[512];
  struct stat st;
  snprintf(dir, sizeof dir, "%s/%s", home && *home ? home : ".", folder);
  if (stat(dir, &st) != 0 || !S_ISDIR(st.st_mode))
    snprintf(dir, sizeof dir, "%s", home && *home ? home : ".");
  time_t t = time(NULL);
  struct tm tm = {0};
  luna_localtime(&t, &tm);
  snprintf(out, cap, "%s/Lunaria %04d-%02d-%02d %02d.%02d.%02d.%s", dir,
           tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec, ext);
}

static void menu_screenshot_path(char *out, size_t cap)
{
  menu_stamp_path(out, cap, "Pictures", "png");
}

/* Record / replay of touch input (F9 / F10 and the menu).  The recording is
 * what the guest was sent, so it replays whatever produced it: mouse, keymap
 * or a macro.  LUNARIA_PLAY names a recording to replay when none was made. */
static const char *input_play_path(char *out, size_t cap)
{
  luna_record_last_path(out, cap);
  if (!out[0]) {
    const char *env = getenv("LUNARIA_PLAY");
    snprintf(out, cap, "%s", env ? env : "");
  }
  return out[0] ? out : NULL;
}

void luna_input_record_toggle(void)
{
  char path[4096], msg[4300];
  if (luna_record_active()) {
    luna_record_stop();
    luna_record_last_path(path, sizeof path);
    snprintf(msg, sizeof msg, "Recording saved: %s", path);
  } else {
    menu_stamp_path(path, sizeof path, "Documents", "rec");
    if (luna_play_active()) luna_play_stop();
    snprintf(msg, sizeof msg, luna_record_start(path) ? "Recording input: %s" : "Cannot record to %s", path);
  }
  fprintf(stderr, "[input] %s\n", msg);
  pthread_mutex_lock(&g_menu_lock);
  menu_notice_locked(msg);
  pthread_mutex_unlock(&g_menu_lock);
}

void luna_input_play_toggle(void)
{
  char path[4096], msg[4300];
  if (luna_play_active()) {
    luna_play_stop();
    snprintf(msg, sizeof msg, "Replay stopped");
  } else if (!input_play_path(path, sizeof path)) {
    snprintf(msg, sizeof msg, "No recording to play (record with F9)");
  } else {
    if (luna_record_active()) {
      luna_record_stop();
    }
    const char *loop = getenv("LUNARIA_PLAY_LOOP");
    snprintf(msg, sizeof msg, luna_play_start(path, loop && *loop && *loop != '0') ? "Replaying: %s" : "Cannot replay %s", path);
  }
  fprintf(stderr, "[input] %s\n", msg);
  pthread_mutex_lock(&g_menu_lock);
  menu_notice_locked(msg);
  pthread_mutex_unlock(&g_menu_lock);
}

struct menu_conf_change {
  const char *key, *value;
  size_t line;
};

/* Reverse order matches successive insertions immediately after the header. */
static bool menu_conf_insert(FILE *out, const struct menu_conf_change *items, size_t count)
{
  while (count) {
    const struct menu_conf_change *item = &items[--count];
    if (!item->line && item->value &&
        fprintf(out, "%s=%s\n", item->key, item->value) < 0) return false;
  }
  return true;
}

/* Locate only the first matching block and first occurrence of each key.
 * Missing keys belong right after the header, before any comments. */
static bool menu_conf_copy(FILE *in, FILE *out, const char *pkg,
                           struct menu_conf_change *items, size_t count)
{
  char buf[4096];
  size_t section = 0, line = 0, pkg_len = strlen(pkg);
  if (in) {
    while (fgets(buf, sizeof buf, in)) {
      ++line;
      char *s = buf + strspn(buf, " \t");
      if (*s == '[') {
        if (section) break;
        size_t n = strlen(s);
        while (n && strchr(" \t\r\n", s[n-1])) --n;
        if (n == pkg_len + 2 && s[n-1] == ']' && !memcmp(s+1, pkg, pkg_len))
          section = line;
      } else if (section) {
        for (size_t i = 0; i < count; ++i) {
          size_t n = strlen(items[i].key);
          if (!items[i].line && !strncmp(buf, items[i].key, n) && buf[n] == '=')
            items[i].line = line;
        }
      }
    }
    if (ferror(in) || fseek(in, 0, SEEK_SET)) return false;
  }

  bool blank = true;
  line = 0;
  while (in && fgets(buf, sizeof buf, in)) {
    if (!strchr(buf, '\n') && !feof(in)) return false;
    size_t n = strlen(buf);
    while (n && (buf[n-1] == '\n' || buf[n-1] == '\r')) --n;
    blank = !n;
    ++line;
    size_t i = 0;
    while (i < count && items[i].line != line) ++i;
    if (i == count) {
      buf[n] = '\n';
      if (fwrite(buf, 1, n+1, out) != n+1) return false;
    } else if (items[i].value) {
      if (fprintf(out, "%s=%s\n", items[i].key, items[i].value) < 0) return false;
    }
    if (line == section && !menu_conf_insert(out, items, count)) return false;
  }
  if (in && ferror(in)) return false;
  if (!section) {
    for (size_t i = 0; i < count; ++i) {
      if (items[i].value)
        return fprintf(out, "%s[%s]\n", blank ? "" : "\n", pkg) >= 0 &&
               menu_conf_insert(out, items, count);
    }
  }
  return true;
}

static bool menu_conf_save(struct menu_conf_change *items, size_t count)
{
  const char *pkg = getenv("ANDROID_PACKAGE_NAME");
  const char *path = getenv("LUNARIA_CONF");
  char tmp[4096];
  if (!pkg || !*pkg || !path || !*path || strpbrk(pkg, "\n]")) return false;
  for (size_t i = 0; i < count; ++i) {
    const char *key = items[i].key, *value = items[i].value;
    if (!key || !*key || strpbrk(key, "\n=") || (value && strpbrk(value, "\n\r")))
      return false;
  }
  if (snprintf(tmp, sizeof tmp, "%s.tmp", path) >= (int)sizeof tmp) return false;
  FILE *in = fopen(path, "r");
  if (!in && errno != ENOENT) return false;
  FILE *out = fopen(tmp, "w");
  bool saved = out && menu_conf_copy(in, out, pkg, items, count);
  if (in) fclose(in);
  if (!out) return false;
  if (fclose(out) || !saved || rename(tmp, path)) {
    unlink(tmp);
    fprintf(stderr, "[menu] cannot update %s\n", path);
    return false;
  }
  return true;
}

static bool menu_conf_write(const char *key, const char *value, bool apply)
{
  struct menu_conf_change item = {key, value, 0};
  if (!menu_conf_save(&item, 1)) return false;
  if (apply) {
    if (value) luna_os_setenv(key, value, 1);
    else luna_os_unsetenv(key);
  }
  return true;
}

static bool menu_save_dimensions(int width, int height)
{
  char w[16], h[16];
  snprintf(w, sizeof w, "%d", width);
  snprintf(h, sizeof h, "%d", height);
  struct menu_conf_change items[] = {{"LUNARIA_WIDTH", w, 0}, {"LUNARIA_HEIGHT", h, 0}};
  return menu_conf_save(items, 2);
}

static void menu_conf_set(const char *key, const char *value)
{
  if (!menu_conf_write(key, value, true)) menu_notice_locked("Cannot save settings");
}

static bool resolution_save(int index)
{
  int width, height;
  resolution_values(index, &width, &height);
  bool saved = menu_save_dimensions(width, height);
  if (saved) {
    g_saved_resolution = index;
    arm_exec_request_view_resize(width, height);
  }
  return saved;
}

static void menu_clicked(const char *id)
{
  if (strncmp(id, "luna-menu", 9)) return;
  id += 9;
  if (*id == '-') ++id;
  pthread_mutex_lock(&g_menu_lock);
  bool keep_open = false;
  if (!strncmp(id, "google-use-", 11)) {
    const char *profile = id + 11;
    char names[PROFILE_MAX][65];
    int count = luna_apk_google_profile_list(names, PROFILE_MAX);
    bool found = false;
    for (int i = 0; i < count; ++i) if (!strcmp(profile, names[i])) found = true;
    if (found && menu_conf_write("LUNARIA_GMS_PROFILE", profile, false)) {
      snprintf(g_google_choice, sizeof g_google_choice, "%s", profile);
      menu_notice_locked("GMS environment selected; restart the app to apply");
    } else menu_notice_locked("Cannot save GMS environment");
    keep_open = true;
  } else if (luna_streq(id, "google-install") || luna_streq(id, "google-signin") || luna_streq(id, "google-new")) {
    char fresh[65];
    const char *profile = g_google_choice[0] ? g_google_choice : luna_google_profile_current();
    int result = 0;
    if (luna_streq(id, "google-new")) {
      result = luna_apk_google_profile_create(fresh, sizeof fresh);
      profile = fresh;
      if (!result) {
        if (menu_conf_write("LUNARIA_GMS_PROFILE", profile, false))
          snprintf(g_google_choice, sizeof g_google_choice, "%s", profile);
        else result = -1;
      }
    }
    if (!result && !luna_apk_google_services_open(luna_streq(id, "google-install"), profile))
      menu_notice_locked("Opening Google services...");
    else {
      menu_notice_locked("Cannot open Google services");
      keep_open = true;
    }
  } else if (luna_streq(id, "screen-game") || luna_streq(id, "screen-webview")) {
    dvm_browser_switch_screen(luna_streq(id, "screen-webview"));
  } else if (luna_streq(id, "pause")) {
    const bool paused = !luna_guest_paused();
    luna_guest_set_paused(paused);
    menu_notice_locked(paused ? "Paused" : "Resumed");
  } else if (luna_streq(id, "settings")) {
    settings_load();
    g_settings_open = true;
    g_menu_sub = SUB_NONE;
    keep_open = true;
  } else if (!strncmp(id, "setting-", 8)) {
    char *end = NULL;
    long i = strtol(id + 8, &end, 10);
    if (g_settings_open && end != id + 8 && !*end && i >= 0 && (size_t)i < sizeof g_settings / sizeof g_settings[0]) {
      struct menu_setting *v = &g_settings[i];
      size_t next = 0;
      while (next < v->count && v->choices[next] <= v->value) ++next;
      v->value = v->choices[next == v->count ? 0 : next];
    }
    keep_open = true;
  } else if (luna_streq(id, "settings-resolution")) {
    g_settings_resolution = (g_settings_resolution + 1) % (sizeof g_resolutions / sizeof g_resolutions[0]);
    g_resolution_dirty = true;
    keep_open = true;
  } else if (!strncmp(id,"locale-",7)) {
    char *end=NULL;
    long i=strtol(id+7,&end,10);
    if (end!=id+7 && !*end && i>=0 && (size_t)i<sizeof g_locales/sizeof *g_locales) {
      bool saved=menu_conf_write("LUNARIA_LOCALE",g_locales[i].tag,false);
      if (saved) g_locale_choice=(int)i;
      menu_notice_locked(saved ? "言語を保存しました。再起動すると反映されます。" : "言語の設定を保存できません。");
      keep_open=!saved;
    }
  } else if (!strncmp(id, "ram-", 4)) {
    char *end = NULL;
    long i = strtol(id + 4, &end, 10);
    if (end != id + 4 && !*end && i >= 0 && (size_t)i < sizeof ram_choices / sizeof ram_choices[0]) {
      char value[16];
      snprintf(value, sizeof value, "%d", ram_choices[i]);
      bool saved = menu_conf_write("LUNARIA_MEM_TOTAL_MB", value, false);
      if (saved) {
        if (!g_settings_loaded) settings_load();
        for (size_t j = 0; j < sizeof g_settings / sizeof g_settings[0]; ++j)
          if (luna_streq(g_settings[j].key, "LUNARIA_MEM_TOTAL_MB"))
            g_settings[j].value = g_settings[j].initial = ram_choices[i];
      }
      menu_notice_locked(saved ? "Memory saved. Restart to apply." : "Cannot save memory setting");
      keep_open = !saved;
    }
  } else if (!strncmp(id, "dpi-", 4)) {
    char *end = NULL;
    long i = strtol(id + 4, &end, 10);
    if (end != id + 4 && !*end && i >= 0 && (size_t)i < sizeof dpi_choices / sizeof dpi_choices[0]) {
      char value[16];
      snprintf(value, sizeof value, "%d", dpi_choices[i]);
      bool saved = menu_conf_write("LUNARIA_DPI", dpi_choices[i] ? value : NULL, false);
      if (saved) {
        if (!g_settings_loaded) settings_load();
        for (size_t j = 0; j < sizeof g_settings / sizeof g_settings[0]; ++j)
          if (luna_streq(g_settings[j].key, "LUNARIA_DPI"))
            g_settings[j].value = g_settings[j].initial = dpi_choices[i];
      }
      menu_notice_locked(saved ? "Screen density saved. Restart to apply." : "Cannot save screen density");
      keep_open = !saved;
    }
  } else if (!strncmp(id, "res-", 4)) {
    char *end = NULL;
    long i = strtol(id + 4, &end, 10);
    if (end != id + 4 && !*end && i >= 0 && (size_t)i < sizeof g_resolutions / sizeof g_resolutions[0]) {
      bool saved = resolution_save((int)i);
      menu_notice_locked(saved ? "Resolution changed and saved." : "Cannot save resolution");
      keep_open = !saved;
    }
  } else if (luna_streq(id, "settings-save")) {
    enum { total = sizeof g_settings / sizeof g_settings[0] };
    struct menu_conf_change changes[total];
    char values[total][16];
    size_t count = 0;
    for (size_t i = 0; i < total; ++i) {
      const struct menu_setting *v = &g_settings[i];
      if (v->value == v->initial) continue;
      snprintf(values[i], sizeof values[i], "%d", v->value);
      changes[count++] = (struct menu_conf_change){v->key, v->value ? values[i] : NULL, 0};
    }
    bool restart_required = count != 0;
    bool saved = !count || menu_conf_save(changes, count);
    if (saved)
      for (size_t i = 0; i < total; ++i) g_settings[i].initial = g_settings[i].value;
    if (g_resolution_dirty) {
      if (resolution_save(g_settings_resolution)) g_resolution_dirty = false;
      else saved = false;
    }
    g_settings_open = !saved;
    keep_open = !saved;
    menu_notice_locked(saved ? (restart_required ? "Settings saved. Restart to apply hardware settings." : "Settings saved. Resolution applies now.") : "Cannot save settings; check lunaria.conf");
  } else if (luna_streq(id, "settings-cancel")) {
    g_settings_open = false;
  } else if (luna_streq(id, "backdrop")) {
    g_settings_open = false;
    /* a click outside: close (a submenu first) */
    if (g_menu_sub != SUB_NONE) {
      g_menu_sub = SUB_NONE;
      keep_open = true;
    }
  } else if (luna_streq(id, "hud")) {
    luna_hud_set(!luna_hud_shown());
  } else if (luna_streq(id, "shot")) {
    char path[600];
    menu_screenshot_path(path, sizeof path);
    /* The notice names the file, so it is raised once the picture is taken
     * (luna_overlay_screenshot_taken): up now, it would be in the picture. */
    const char *base = strrchr(path, '/');
    snprintf(g_shot_notice, sizeof g_shot_notice, "Screenshot saved: %s", base ? base + 1 : path);
    arm_exec_request_screenshot(path);
  } else if (luna_streq(id, "paste")) {
    pthread_mutex_unlock(&g_menu_lock);
    const int typed = menu_paste_clipboard();
    pthread_mutex_lock(&g_menu_lock);
    if (typed <= 0) menu_notice_locked("No text field has the focus");
  } else if (luna_streq(id, "back")) {
    arm_exec_android_key(4 /* AKEYCODE_BACK */);
  } else if (luna_streq(id, "rotate-device")) {
    const int width = arm_exec_fb_height(), height = arm_exec_fb_width();
    const bool saved = menu_save_dimensions(width, height);
    arm_exec_request_view_resize(width, height);
    g_menu_w = width;
    g_menu_h = height;
    menu_notice_locked(saved ? "Device orientation changed and saved."
                       : "Device orientation changed; cannot save settings.");
  } else if (luna_streq(id, "network")) {
    const int enabled = !arm_exec_network_enabled();
    pthread_mutex_unlock(&g_menu_lock);
    arm_exec_set_network_enabled(enabled);
    pthread_mutex_lock(&g_menu_lock);
    const bool saved = menu_conf_write("LUNARIA_NET", enabled ? "1" : "0", false);
    menu_notice_locked(saved ? (enabled ? "Network on" : "Network off")
                       : "Network changed; cannot save settings");
    keep_open = true;
  } else if (luna_streq(id, "volup") || luna_streq(id, "voldown")) {
    float v = luna_os_audio_volume() + (id[3] == 'u' ? 0.1f : -0.1f);
    char saved[16];
    luna_os_audio_set_volume(v < 0.0f ? 0.0f : v > 1.0f ? 1.0f : v);
    if (luna_os_audio_muted()) luna_os_audio_set_muted(0);
    snprintf(saved, sizeof saved, "%.2f", luna_os_audio_volume());
    menu_conf_set("LUNARIA_AUDIO_VOLUME", saved);
    menu_conf_set("LUNARIA_AUDIO_MUTE", "0");
    keep_open = true;
  } else if (luna_streq(id, "mute")) {
    luna_os_audio_set_muted(!luna_os_audio_muted());
    menu_conf_set("LUNARIA_AUDIO_MUTE", luna_os_audio_muted() ? "1" : "0");
    menu_notice_locked(luna_os_audio_muted() ? "Sound muted" : "Sound on");
  } else if (!strncmp(id, "sub-", 4)) {
    static const struct {
      const char *name;
      int sub;
    } groups[] = {
      { "input", SUB_INPUT }, { "display", SUB_DISPLAY }, { "graphics", SUB_GRAPHICS },
      { "sound", SUB_SOUND }, { "locale", SUB_LOCALE }, { "webview", SUB_WEBVIEW },
      { "profile", SUB_PROFILE }, { "device", SUB_DEVICE },
      { "google", SUB_GOOGLE }, { "engines", SUB_ENGINES }, { "memory", SUB_MEMORY },
    };
    int sub = SUB_NONE;
    for (size_t i = 0; i < sizeof groups / sizeof groups[0]; ++i)
      if (!strcmp(id + 4, groups[i].name)) sub = groups[i].sub;
    g_menu_sub = g_menu_sub == sub ? SUB_NONE : sub;
    if (g_menu_sub == SUB_INPUT) {
      g_keypage = 0;
      keyfiles_read();
    }
    if (g_menu_sub == SUB_SOUND) g_menu_ndev = luna_os_audio_devices(g_menu_dev_name, g_menu_dev_desc, MAX_DEVICES);
    keep_open = true;
  } else if (luna_streq(id, "km-up")) {
    char *slash = strrchr(g_keydir, '/');
    if (slash) {
      if (slash == g_keydir) slash[1] = 0;
      else *slash = 0;
    }
    else snprintf(g_keydir, sizeof g_keydir, "..");
    keyfiles_read();
    keep_open = true;
  } else if (luna_streq(id, "km-next") || luna_streq(id, "km-prev")) {
    if (id[3] == 'n' && (g_keypage + 1) * menu_keymap_page() < g_nkeyfiles) ++g_keypage;
    else if (id[3] == 'p' && g_keypage) --g_keypage;
    keep_open = true;
  } else if (!strncmp(id, "km-file-", 8)) {
    int i = atoi(id + 8);
    char path[4096];
    if (i >= 0 && i < g_nkeyfiles && keyfile_path(path, sizeof path, g_keyfiles[i].name)) {
      if (g_keyfiles[i].directory) {
        snprintf(g_keydir, sizeof g_keydir, "%s", path);
        keyfiles_read();
        keep_open = true;
      } else if (luna_keymap_select(path)) {
        menu_conf_set("LUNARIA_KEYMAP", path);
        menu_notice_locked("Keyboard controls loaded");
      } else {
        menu_notice_locked("Cannot load keymap file");
        keep_open = true;
      }
    } else keep_open = true;
  } else if (luna_streq(id, "km-off") || luna_streq(id, "km-reload")) {
    char path[4096];
    luna_keymap_current(path, sizeof path);
    if (luna_streq(id, "km-off")) strcpy(path, "off");
    if (luna_keymap_select(path)) {
      if (luna_streq(id, "km-off")) menu_conf_set("LUNARIA_KEYMAP", "off");
      menu_notice_locked(luna_streq(path, "off") ? "Keyboard controls off" : "Keyboard controls reloaded");
    } else {
      menu_notice_locked("Cannot load keymap file");
      keep_open = true;
    }
  } else if (luna_streq(id, "dev-off")) {
    if (luna_os_audio_select_device("off") == 0) {
      menu_conf_set("LUNARIA_ALSA_DEVICE", "off");
      menu_notice_locked("Sound output off");
    } else menu_notice_locked("Cannot turn sound output off");
  } else if (!strncmp(id, "dev-", 4)) {
    const int i = atoi(id + 4);
    if (i >= 0 && i < g_menu_ndev) {
      char msg[256];
      if (luna_os_audio_select_device(g_menu_dev_name[i]) == 0) {
        menu_conf_set("LUNARIA_ALSA_DEVICE", g_menu_dev_name[i]);
        snprintf(msg, sizeof msg, "Switching sound output: %s", g_menu_dev_desc[i]);
      } else snprintf(msg, sizeof msg, "Cannot use %s", g_menu_dev_desc[i]);
      menu_notice_locked(msg);
    }
  } else if (!strncmp(id, "zoom-", 5)) {
    /* zoom-0 is "use the device density": the name is omitted, because a
     * stored 0 would read back as a zoom.  The getter never returns 0, it
     * answers the density in that case, so the choice is the menu id. */
    dvm_webview_set_zoom((float)atoi(id + 5) / 1000.0f);
    if (luna_streq(id, "zoom-0")) menu_conf_set("LUNARIA_WEB_ZOOM", NULL);
    else {
      char saved[16];
      snprintf(saved, sizeof saved, "%.3f", (float)atoi(id + 5) / 1000.0f);
      menu_conf_set("LUNARIA_WEB_ZOOM", saved);
    }
    char msg[64];
    snprintf(msg, sizeof msg, "WebView zoom %d%%", (int)(dvm_webview_zoom() * 100.0f + 0.5f));
    menu_notice_locked(msg);
  } else if (!strncmp(id, "ae-", 3)) {
    const int n = atoi(id + 3);
    char value[8];
    snprintf(value, sizeof value, "%d", n);
    if (menu_conf_write("LUNARIA_A64_ENGINES", n ? value : "0", false)) {
      luna_os_setenv("LUNARIA_A64_ENGINES", value, 1);
      menu_notice_locked("Engines saved: restart the app to apply");
    } else menu_notice_locked("Cannot save engine settings");
    keep_open = true;
  } else if (luna_streq(id, "gfx-vulkan") || luna_streq(id, "gfx-opengl")) {
    const int vulkan = luna_streq(id, "gfx-vulkan");
    if (menu_conf_write("LUNARIA_VULKAN", vulkan ? "1" : "0", false)) {
      g_graphics_choice = vulkan;
      menu_notice_locked(vulkan ? "Vulkan selected: restart the app"
                         : "OpenGL ES selected: restart the app");
    } else menu_notice_locked("Cannot save graphics settings");
    keep_open = true;
  } else if (luna_streq(id, "google-off")) {
    const bool off = luna_google_services_enabled();   /* toggle */
    if (menu_conf_write("LUNARIA_GOOGLE_SERVICES", off ? "0" : "1", false)) {
      luna_os_setenv("LUNARIA_GOOGLE_SERVICES", off ? "0" : "1", 1);
      menu_notice_locked(off ? "Google services off: restart the app"
                         : "Google services on: restart the app");
    } else menu_notice_locked("Cannot save Google services setting");
    keep_open = true;
  } else if (luna_streq(id, "glid-device") || luna_streq(id, "glid-host")) {
    const int host = luna_streq(id, "glid-host");
    if (menu_conf_write("LUNARIA_GL_IDENTITY", host ? "host" : "device", false)) {
      g_gl_identity_choice = host;
      menu_notice_locked("GL identity saved: restart the app to apply");
    } else menu_notice_locked("Cannot save GL identity settings");
    keep_open = true;
  } else if (!strncmp(id, "eng-", 4)) {
    dvm_webview_set_engine(id + 4);
    menu_conf_set("LUNARIA_WEB_ENGINE", id + 4);
    char msg[64];
    snprintf(msg, sizeof msg, "WebView engine: %s", id + 4);
    menu_notice_locked(msg);
  } else if (luna_streq(id, "reload")) {
    dvm_webview_reload();
  } else if (luna_streq(id, "full")) {
    /* The toggle lands on the window thread after this returns, so the
     * value to keep is the one the window is on its way to. */
    menu_conf_set("LUNARIA_FULLSCREEN", arm_exec_is_fullscreen() ? "0" : "1");
    arm_exec_toggle_fullscreen();
  } else if (!strncmp(id, "device-id-", 10)) {
    if (strcmp(id + 10, lunaria_device()->key)) {
      char device[64];
      snprintf(device, sizeof device, "%s", id + 10);
      pthread_mutex_unlock(&g_menu_lock);
      luna_apk_restart_device(device);
      pthread_mutex_lock(&g_menu_lock);
      menu_notice_locked("Cannot switch device profile");
    }
    keep_open = true;
  } else if (luna_streq(id, "restart") || luna_streq(id, "profile-new") ||
             !strncmp(id, "profile-id-", 11)) {
    /* Starting over is this command line again under the chosen profile.
     * A new profile is only a name until the app starts under it. */
    char names[PROFILE_MAX][65], fresh[65];
    const char *profile = NULL;
    if (luna_streq(id, "profile-new")) {
      if (luna_apk_profile_new_name(fresh, sizeof fresh) == 0) profile = fresh;
    } else if (id[0] == 'p') {
      const int n = luna_apk_profile_list(names, PROFILE_MAX);
      for (int i = 0; i < n; ++i)
        if (!strcmp(id + 11, names[i])) {
          profile = names[i];
          break;
        }
    } else profile = luna_apk_profile_current();
    if (profile) {
      pthread_mutex_unlock(&g_menu_lock);
      luna_apk_restart(profile);
      pthread_mutex_lock(&g_menu_lock);
    }
    menu_notice_locked("Cannot restart");
    keep_open = true;
  } else if (luna_streq(id, "launcher")) {
    pthread_mutex_unlock(&g_menu_lock);
    luna_apk_restart_launcher();
    pthread_mutex_lock(&g_menu_lock);
    menu_notice_locked("Cannot return to the launcher");
    keep_open = true;
  } else if (luna_streq(id, "record") || luna_streq(id, "play")) {
    pthread_mutex_unlock(&g_menu_lock);
    if (id[0] == 'r') luna_input_record_toggle();
    else luna_input_play_toggle();
    pthread_mutex_lock(&g_menu_lock);
  } else if (luna_streq(id, "quit")) {
    arm_exec_request_quit();
  } else keep_open = true;
  g_menu_open = keep_open;
  if (!g_menu_open) {
    g_menu_sub = SUB_NONE;
  }
  menu_publish_locked();
  pthread_mutex_unlock(&g_menu_lock);
}

void luna_menu_open(double x, double y, int w, int h)
{
  luna_overlay_set_menu_handler(menu_clicked);
  pthread_mutex_lock(&g_menu_lock);
  g_menu_open = true;
  g_settings_open = false;
  g_menu_sub = SUB_NONE;
  g_menu_x = x;
  g_menu_y = y;
  g_menu_w = w > 0 ? w : 1024;
  g_menu_h = h > 0 ? h : 576;
  menu_publish_locked();
  pthread_mutex_unlock(&g_menu_lock);
}

void luna_menu_close(void)
{
  pthread_mutex_lock(&g_menu_lock);
  g_menu_open = false;
  g_settings_open = false;
  g_menu_sub = SUB_NONE;
  menu_publish_locked();
  pthread_mutex_unlock(&g_menu_lock);
}

void luna_menu_tick(void)
{
  uint64_t service = atomic_load_explicit(&g_service_until_ns, memory_order_relaxed);
  uint64_t notice = atomic_load_explicit(&g_menu_notice_until_ns, memory_order_relaxed);
  if (!service && !notice) return;
  uint64_t now = overlay_ns();
  if (service && now >= service) overlay_service_dismiss(true);
  if (!notice || now < notice) return;
  pthread_mutex_lock(&g_menu_lock);
  if (g_menu_notice_until_ns == notice) {
    g_menu_notice_until_ns = 0;
    g_menu_notice[0] = '\0';
    menu_publish_locked();
  }
  pthread_mutex_unlock(&g_menu_lock);
}

/* No editable host menu fields currently consume keyboard input. */
bool luna_overlay_host_char(uint32_t cp)
{
  (void)cp;
  return false;
}
bool luna_overlay_host_key(int key, int action, int mods)
{
  (void)key;
  (void)action;
  (void)mods;
  return false;
}

/* Share the actual selected faces with native Android font consumers. */
bool luna_overlay_system_font(unsigned role,const void **data,size_t *size)
{
  if(role>=4 || !data || !size || !luna_prepare_font_metrics()) return false;
  const unsigned char *faces[]={g_font_ttf,g_bold_font_ttf,g_cjk_font_ttf,g_mono_font_ttf};
  const unsigned slots[]={0,1,2,3};
  long length=g_font_blob_sizes[slots[role]];
  if(!faces[role] || length<=0) return false;
  *data=faces[role];
  *size=(size_t)length;
  return true;
}

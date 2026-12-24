/*
 * Copyright © 2026 Yuichiro Nakada / Project Lunaria
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

/*
 * See luna_boot.h for what this is and why it exists.
 */

#include "luna_qfkey.h"
#include "lunaria_os.h"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#define LUNA_GL_SNAPSHOT
#include "luna_boot.h"
#include "arm_exec.h"
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define SLOTS 3

static EGLDisplay g_dpy = EGL_NO_DISPLAY;
static EGLContext g_ctx = EGL_NO_CONTEXT;
static EGLSurface g_win = EGL_NO_SURFACE;

static atomic_bool g_active, g_capture_ready;
static atomic_ullong g_frames;
static pthread_t g_thread;
static bool g_thread_started;

/* Frame slots.  A slot is free, queued (the newest submitted frame, not yet
 * taken) or shown (what the compositor samples).
 *
 * A guest context lives in the share group its creator chose — Android's
 * rule — which is usually not the compositor's.  So a frame crosses over as
 * an EGLImage, which belongs to the display rather than to a share group: the
 * guest side keeps a texture per slot in its own group and an image of it,
 * and the compositor binds that image to a texture of its own.  The fences
 * are EGL syncs for the same reason. */
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_cv_comp = PTHREAD_COND_INITIALIZER;   /* compositor waits */
static pthread_cond_t  g_cv_guest = PTHREAD_COND_INITIALIZER;  /* frame pacing */
static pthread_cond_t  g_cv_copy = PTHREAD_COND_INITIALIZER;   /* free image slot */
static unsigned g_guest_waiters; /* protected by g_mu */
struct frame_slot {
  EGLImage image;
  EGLSync release;
  int w, h;
  bool top_first, imported, copying;
  atomic_bool retired;
};
static struct frame_slot g_slots[SLOTS];
static EGLSync g_ready_fence; /* only the queued copy needs a fence */
/* A single mailbox. Nonnegative values index shared GPU images. */
enum { FRAME_EMPTY = -1, FRAME_PIXELS = -2, FRAME_EXPIRED = -3 };
/* Writers hold g_mu. Readers can check for pending work before locking. */
static atomic_int g_queued = FRAME_EMPTY;
static int g_shown = FRAME_EMPTY;
static atomic_uint g_drop_imports; /* textures to detach in the compositor context */
enum { COMP_AWAKE, COMP_WAITING, COMP_REDRAW };
static atomic_int g_wake;

/* Guest side: per guest share group (keyed by the presenting context), the
 * slot textures and their images. */
#define SOURCES 8
struct comp_source {
  EGLContext ctx;
  GLuint tex[SLOTS];
  bool readback_only, copying;
  EGLImage img[SLOTS];
  int w, h;
  unsigned long long used;
};
/* g_mu protects reservations, not GL calls. Each copy pins one source
 * and one destination until publication, including during a resize. */
static unsigned g_copy_waiters;
_Static_assert(SOURCES >= SLOTS, "each transfer needs its own source");
static struct comp_source g_src[SOURCES];
static unsigned long long g_src_clock;

/* A failed ES2 or Metal import stays on readback until resize or source eviction. */
static atomic_ulong g_readback_epoch;
static _Thread_local struct {
  EGLContext ctx;
  int w, h;
  unsigned long epoch;
} last_readback;

static void cache_readback(EGLContext ctx, int w, int h)
{
  last_readback.ctx = ctx;
  last_readback.w = w;
  last_readback.h = h;
  last_readback.epoch = atomic_load_explicit(&g_readback_epoch, memory_order_relaxed);
}

/* With g_mu held, only a queued or displayed frame can outlive its
 * source. Leave its import intact until the slot is released. */
static EGLImage detach_retired(int index)
{
  struct frame_slot *slot = &g_slots[index];
  if (!slot->retired) return EGL_NO_IMAGE;
  EGLImage image = slot->image;
  slot->image = EGL_NO_IMAGE;
  if (slot->imported) g_drop_imports |= 1u << index;
  slot->retired = slot->imported = false;
  return image;
}

/* Driver destruction may block. Only pass handles detached under g_mu. */
static void destroy_frame_handles(EGLImage image, EGLSync fence)
{
  if (fence != EGL_NO_SYNC) eglDestroySync(g_dpy, fence);
  if (image != EGL_NO_IMAGE) eglDestroyImage(g_dpy, image);
}

static PFNGLEGLIMAGETARGETTEXTURE2DOESPROC p_glEGLImageTargetTexture2DOES;

/* The compositor uploads a CPU frame to its own texture. Only the pending
 * frame and the upload in progress need access to the original pixels. */
struct pixel_layout {
  int w, h;
  bool top_first, bgra;
};
struct pixel_buffer {
  size_t capacity;
  _Alignas(max_align_t) uint8_t data[];
};
static struct pixel_buffer *g_px_buf;
/* A hint only while CPU pixels are queued. Recheck ownership under g_mu. */
static atomic_size_t g_px_capacity;
/* A producer can claim a superseded or uploaded buffer without g_mu. */
static _Atomic(struct pixel_buffer *) g_idle_pixels;
static struct pixel_layout g_px_layout;
/* A queued CPU frame owns g_px_buf or borrows g_mapped, never both.
 * Only the GL thread moves a borrowed pointer into g_uploading. */
static _Atomic(const void *) g_mapped, g_uploading;
/* Queued waiters are protected by g_mu. Only waiters arriving during
 * the GL call need to notify the uploader without holding that mutex. */
static unsigned g_mapping_waiters;
static atomic_uint g_upload_waiters;
static pthread_cond_t g_cv_mapping = PTHREAD_COND_INITIALIZER;

static uint64_t now_ns(void)
{
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* ---- guest side ---------------------------------------------------------- */

/* Detach the old images while we still own the reservation lock.
 * Destruction may call the driver, so finish it after unlocking. */
static void reset_source_and_unlock(struct comp_source *src, EGLContext ctx,
                                    int w, int h, bool readback_only)
{
  struct comp_source old = *src;
  if (old.readback_only) atomic_fetch_add_explicit(&g_readback_epoch, 1, memory_order_relaxed);
  if (readback_only) cache_readback(ctx, w, h);
  *src = (struct comp_source){.ctx = ctx, .w = w, .h = h, .used = old.used,
                              .readback_only = readback_only, .copying = old.copying};
  if (!old.ctx || old.readback_only) {
    pthread_mutex_unlock(&g_mu);
    return;
  }
  EGLSync fences[SLOTS] = {0};
  for (int i = 0; i < SLOTS; ++i) {
    struct frame_slot *frame = &g_slots[i];
    if (!old.img[i] || old.img[i] != frame->image) continue;
    frame->retired = true;
    if (i == g_queued || i == g_shown) {
      old.img[i] = EGL_NO_IMAGE; /* The slot now owns it. */
    } else {
      detach_retired(i);
      /* No future producer will write to this storage. */
      fences[i] = frame->release;
      frame->release = EGL_NO_SYNC;
    }
  }
  pthread_mutex_unlock(&g_mu);
  if (old.ctx == ctx) glDeleteTextures(SLOTS, old.tex);
  for (int i = 0; i < SLOTS; ++i) destroy_frame_handles(old.img[i], fences[i]);
}

/* Called under g_mu. A current EGL context belongs to a single thread.
 * Busy sources may be changing outside g_mu, so skip them before reading. */
static struct comp_source *frame_source(EGLContext ctx)
{
  struct comp_source *lru = NULL;
  for (int i = 0; i < SOURCES; ++i) {
    struct comp_source *src = &g_src[i];
    if (src->copying) continue;
    if (src->ctx == ctx) return src;
    if (!lru || src->used < lru->used) lru = src;
  }
  return lru;
}

enum frame_source_api { SOURCE_GL, SOURCE_ES2, SOURCE_METAL };

/* Only allocate slots that actually receive a frame. With a paced
 * producer the third slot normally stays unused. */
static EGLImage copy_frame(struct comp_source *src, int slot, enum frame_source_api api)
{
  bool es2 = api == SOURCE_ES2;
  EGLContext ctx = src->ctx;
  int w = src->w, h = src->h;
  GLuint *tex = &src->tex[slot];
  if (!*tex) glGenTextures(1, tex);
  glBindTexture(GL_TEXTURE_2D, *tex);
  if (!src->img[slot]) {
    /* One level, independent of the guest's pixel unpack buffer. RGB8
     * also matches default framebuffers without alpha on ANGLE. */
    if (es2) {
      /* Allocate and copy in one ES2 call, even with an unpack PBO bound.
       * Preserve the first frame when turning the texture into an image. */
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
      glCopyTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, 0, 0, w, h, 0);
    } else {
      glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGB8, w, h);
    }
    const EGLAttrib attrs[] = { EGL_IMAGE_PRESERVED, es2 ? EGL_TRUE : EGL_FALSE, EGL_NONE };
    src->img[slot] = eglCreateImage(g_dpy, ctx, EGL_GL_TEXTURE_2D,
                                    (EGLClientBuffer)(uintptr_t)*tex, attrs);
    if (!src->img[slot]) {
      static atomic_uint warned;
      if (atomic_fetch_add_explicit(&warned, 1, memory_order_relaxed) < 4)
        fprintf(stderr, "[compositor] eglCreateImage failed (0x%x)\n", eglGetError());
      /* Fallback sources release all textures together after unlocking. */
      if (api == SOURCE_GL) {
        glDeleteTextures(1, tex);
        *tex = 0;
      }
      return EGL_NO_IMAGE;
    }
    if (es2) return src->img[slot];
  }
  /* Unlike a blit, this copy ignores the guest's scissor. */
  glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0, w, h);
  return src->img[slot];
}

static struct timespec wait_deadline(uint64_t delay)
{
  struct timespec until;
  clock_gettime(CLOCK_REALTIME, &until);
  uint64_t ns = (uint64_t)until.tv_nsec + delay;
  until.tv_sec += (time_t)(ns / 1000000000ull);
  until.tv_nsec = (long)(ns % 1000000000ull);
  return until;
}

/* A timed-out Vulkan copy has already waited its full interval. */
static bool needs_pacing(int queued)
{
  return queued != FRAME_EMPTY && queued != FRAME_EXPIRED;
}

/* Called under g_mu. Report whether the caller must refresh references
 * into the source cache after releasing the mutex during pacing. */
static bool pace_frame(int swap_interval)
{
  if (swap_interval <= 0 || !needs_pacing(g_queued)) return false;
  struct timespec until = wait_deadline(100000000ull);
  ++g_guest_waiters;
  while (atomic_load(&g_active) && needs_pacing(g_queued) &&
         !pthread_cond_timedwait(&g_cv_guest, &g_mu, &until)) {
  }
  --g_guest_waiters;
  return true;
}

/* Each signal releases at most one producer of the matching kind. */
static void wake_copier(void)
{
  if (g_copy_waiters) pthread_cond_signal(&g_cv_copy);
}

static void wake_paced_guest(void)
{
  if (g_guest_waiters) pthread_cond_signal(&g_cv_guest);
}

/* Publish only after a successful copy. The newest frame wins regardless
 * of transport. Release the superseded fence outside the queue lock. */
static void publish_frame_and_unlock(int slot, EGLSync ready, const void *mapped)
{
  EGLSync stale = g_ready_fence;
  int previous = g_queued;
  EGLImage retired = previous >= 0 ? detach_retired(previous) : EGL_NO_IMAGE;
  /* Claim the wake while holding g_mu. A concurrent UI redraw must
   * survive, but it need not signal a compositor already waking up. */
  int waiting = COMP_WAITING;
  if (previous == FRAME_EMPTY && atomic_load(&g_wake) == COMP_WAITING &&
      atomic_compare_exchange_strong(&g_wake, &waiting, COMP_AWAKE))
    pthread_cond_signal(&g_cv_comp);
  bool replacing_mapping = previous == FRAME_PIXELS && g_mapped;
  if (replacing_mapping && g_mapping_waiters) pthread_cond_broadcast(&g_cv_mapping);
  if (replacing_mapping || mapped)
    atomic_store_explicit(&g_mapped, mapped, memory_order_release);
  if (previous >= 0) wake_copier();
  atomic_store_explicit(&g_queued, slot, memory_order_relaxed);
  g_ready_fence = ready;
  pthread_mutex_unlock(&g_mu);
  destroy_frame_handles(retired, stale);
}

/* Keep one spare after publication or upload. Return any displaced
 * storage to the caller for disposal outside the queue lock. */
static struct pixel_buffer *recycle_pixels(struct pixel_buffer *buf, size_t need)
{
  if (!buf || buf->capacity / 2 >= need) return buf;
  if (buf->capacity < need) {
    /* A smaller buffer must not evict a spare suitable after growth. */
    struct pixel_buffer *empty = NULL;
    return atomic_compare_exchange_strong(&g_idle_pixels, &empty, buf) ? NULL : buf;
  }
  return atomic_exchange(&g_idle_pixels, buf);
}

static bool submit_frame(int w, int h, int swap_interval, GLuint framebuffer, bool top_first,
                         enum frame_source_api api)
{
  if (!atomic_load_explicit(&g_active, memory_order_acquire) || w <= 0 || h <= 0 ||
      (size_t)w > SIZE_MAX / 4 / (size_t)h)
    return false;
  EGLContext ctx = eglGetCurrentContext();
  if (ctx == EGL_NO_CONTEXT) return false;

  if (last_readback.ctx == ctx && last_readback.w == w && last_readback.h == h &&
      last_readback.epoch == atomic_load_explicit(&g_readback_epoch, memory_order_relaxed))
    return false;

  pthread_mutex_lock(&g_mu);
  /* The caller paces readback separately. Don't wait twice for one frame. */
  struct comp_source *src = frame_source(ctx);
  if (src && src->ctx == ctx && src->readback_only && src->w == w && src->h == h) {
    cache_readback(ctx, w, h);
    pthread_mutex_unlock(&g_mu);
    return false;
  }
  if (pace_frame(swap_interval)) src = NULL;
  int slot;
  for (;;) {
    if (!atomic_load(&g_active)) {
      pthread_mutex_unlock(&g_mu);
      return false;
    }
    int queued = g_queued;
    for (slot = 0; slot < SLOTS; ++slot)
      if (slot != g_shown && slot != queued && !g_slots[slot].copying) break;
    if (slot < SLOTS) break;
    src = NULL;
    ++g_copy_waiters;
    pthread_cond_wait(&g_cv_copy, &g_mu);
    --g_copy_waiters;
  }
  /* A wait can release g_mu and change the LRU entry. */
  if (!src) src = frame_source(ctx);
  src->copying = g_slots[slot].copying = true;
  EGLSync release = g_slots[slot].release;
  g_slots[slot].release = EGL_NO_SYNC;
  src->used = ++g_src_clock;
  if (src->ctx != ctx || src->w != w || src->h != h)
    reset_source_and_unlock(src, ctx, w, h, false);
  else
    pthread_mutex_unlock(&g_mu);
  if (release != EGL_NO_SYNC) {
    eglWaitSync(g_dpy, release, 0);
    eglDestroySync(g_dpy, release);
  }

  GLint prev_tex = 0, prev_read = 0;
  glGetIntegerv(GL_TEXTURE_BINDING_2D, &prev_tex);
  if (api != SOURCE_ES2) glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &prev_read);

  if ((GLuint)prev_read != framebuffer) glBindFramebuffer(GL_READ_FRAMEBUFFER, framebuffer);
  EGLImage image = copy_frame(src, slot, api);
  if ((GLuint)prev_read != framebuffer) glBindFramebuffer(GL_READ_FRAMEBUFFER, (GLuint)prev_read);
  glBindTexture(GL_TEXTURE_2D, (GLuint)prev_tex);
  EGLSync ready = EGL_NO_SYNC;
  if (image) {
    ready = eglCreateSync(g_dpy, EGL_SYNC_FENCE, NULL);
    glFlush();
  }

  pthread_mutex_lock(&g_mu);
  src->copying = g_slots[slot].copying = false;
  if (!image || !atomic_load(&g_active)) {
    wake_copier();
    if (!image && api != SOURCE_GL)
      reset_source_and_unlock(src, ctx, w, h, true);
    else
      pthread_mutex_unlock(&g_mu);
    destroy_frame_handles(EGL_NO_IMAGE, ready);
    return false;
  }
  struct frame_slot *frame = &g_slots[slot];
  if (frame->imported && frame->image != image) {
    g_drop_imports |= 1u << slot;
    frame->imported = false;
  }
  frame->image = image;
  frame->top_first = top_first;
  frame->w = w;
  frame->h = h;
  struct pixel_buffer *old = recycle_pixels(g_px_buf, (size_t)w * h * 4);
  g_px_buf = NULL;
  publish_frame_and_unlock(slot, ready, NULL);
  free(old);
  return true;
}

bool luna_comp_submit_framebuffer(int w, int h, int swap_interval, unsigned int framebuffer, bool top_first)
{
  return submit_frame(w, h, swap_interval, framebuffer, top_first, SOURCE_GL);
}

bool luna_comp_submit_es2(int w, int h, int swap_interval)
{
  return submit_frame(w, h, swap_interval, 0, false, SOURCE_ES2);
}

bool luna_comp_submit_metal(int w, int h, unsigned int framebuffer)
{
  return submit_frame(w, h, 1, framebuffer, true, SOURCE_METAL);
}

void luna_comp_submit(int w, int h, int swap_interval)
{
  luna_comp_submit_framebuffer(w, h, swap_interval, 0, false);
}

static bool pixel_buffer_fits(size_t capacity, size_t need)
{
  return need <= capacity && need > capacity / 2;
}

/* Shared images and borrowed mappings need no CPU scratch. */
static size_t pending_pixel_capacity(size_t when_empty)
{
  int queued = atomic_load_explicit(&g_queued, memory_order_relaxed);
  if (queued == FRAME_EMPTY) return when_empty;
  return queued >= 0 ? 0 : atomic_load_explicit(&g_px_capacity, memory_order_relaxed);
}

static struct pixel_buffer *claim_idle_pixels(size_t need)
{
  if (!atomic_load_explicit(&g_idle_pixels, memory_order_relaxed)) return NULL;
  struct pixel_buffer *buf = atomic_exchange(&g_idle_pixels, NULL);
  if (!buf) return NULL;
  if (pixel_buffer_fits(buf->capacity, need)) return buf;
  /* The pending frame can cover this size. Keep a smaller spare for
   * alternating sizes without displacing a concurrent upload. */
  if (buf->capacity < need && pixel_buffer_fits(pending_pixel_capacity(0), need))
    buf = recycle_pixels(buf, need);
  free(buf);
  return NULL;
}

/* CPU copies and timed-out Vulkan mappings overwrite every byte. */
static struct pixel_buffer *allocate_pixels(size_t need, bool readback)
{
  size_t bytes = sizeof(struct pixel_buffer) + need;
  struct pixel_buffer *buf = readback ? calloc(1, bytes) : malloc(bytes);
  if (buf) buf->capacity = need;
  return buf;
}

/* Only pacing or reusing a pending CPU buffer needs the queue mutex.
 * A readback may be abandoned, so it must preserve any pending frame. */
static struct pixel_buffer *begin_pixels(size_t need, int swap_interval, bool readback)
{
  if (need > SIZE_MAX - sizeof(struct pixel_buffer) || !atomic_load(&g_active)) return NULL;
  if (swap_interval <= 0 || !needs_pacing(atomic_load_explicit(&g_queued, memory_order_relaxed))) {
    struct pixel_buffer *buf = claim_idle_pixels(need);
    if (buf) return buf;
    if (readback || !pixel_buffer_fits(pending_pixel_capacity(0), need))
      return allocate_pixels(need, readback);
  }

  pthread_mutex_lock(&g_mu);
  pace_frame(swap_interval);
  if (!atomic_load(&g_active)) {
    pthread_mutex_unlock(&g_mu);
    return NULL;
  }
  if (!readback && g_px_buf && pixel_buffer_fits(g_px_buf->capacity, need)) {
    struct pixel_buffer *buf = g_px_buf;
    g_px_buf = NULL;
    atomic_store_explicit(&g_queued, FRAME_EMPTY, memory_order_relaxed);
    wake_paced_guest();
    pthread_mutex_unlock(&g_mu);
    return buf;
  }
  pthread_mutex_unlock(&g_mu);
  /* A consumer may have finished an upload while we waited. */
  struct pixel_buffer *buf = claim_idle_pixels(need);
  return buf ? buf : allocate_pixels(need, readback);
}

static void publish_pixels(struct pixel_buffer *buf, struct pixel_layout layout, const void *mapped)
{
  pthread_mutex_lock(&g_mu);
  if (mapped) pace_frame(1);
  if (atomic_load(&g_active)) {
    atomic_store_explicit(&g_px_capacity, buf ? buf->capacity : 0, memory_order_relaxed);
    struct pixel_buffer *old = g_px_buf;
    g_px_buf = buf;
    buf = recycle_pixels(old, mapped ? 0 : (size_t)layout.w * layout.h * 4);
    g_px_layout = layout;
    publish_frame_and_unlock(FRAME_PIXELS, EGL_NO_SYNC, mapped);
  } else {
    pthread_mutex_unlock(&g_mu);
  }
  free(buf);
}

uint8_t *luna_comp_begin_readback(int w, int h, int swap_interval)
{
  if (w <= 0 || h <= 0 || (size_t)w > SIZE_MAX / 4 / (size_t)h) return NULL;
  struct pixel_buffer *buf = begin_pixels((size_t)w * h * 4, swap_interval, true);
  return buf ? buf->data : NULL;
}

void luna_comp_end_readback(int w, int h, uint8_t *pixels, bool top_first)
{
  if (!pixels) return;
  struct pixel_buffer *buf = (struct pixel_buffer *)(pixels - offsetof(struct pixel_buffer, data));
  if (!atomic_load(&g_active)) {
    free(buf);
    return;
  }
  publish_pixels(buf, (struct pixel_layout){w, h, top_first, false}, NULL);
}

void luna_comp_submit_pixels(int w, int h, const void *pixels, int stride,
                             bool bgra, int swap_interval)
{
  if (!pixels || w <= 0 || h <= 0 || stride / 4 < w || (size_t)stride > SIZE_MAX / (size_t)h) return;
  const size_t row = (size_t)w * 4, need = row * (size_t)h;
  struct pixel_buffer *buf = begin_pixels(need, swap_interval, false);
  if (!buf) return;
  uint8_t *dst = buf->data;
  /* Keep the source order. The texture handles BGRA and the vertex shader handles Y. */
  if ((size_t)stride == row)
    memcpy(dst, pixels, need);
  else
    for (int y = 0; y < h; ++y)
      memcpy(dst + (size_t)y * row, (const uint8_t *)pixels + (size_t)y * stride, row);
  publish_pixels(buf, (struct pixel_layout){w, h, true, bgra}, NULL);
}

void luna_comp_submit_mapping(int w, int h, const void *pixels, bool bgra)
{
  if (!pixels || w <= 0 || h <= 0 ||
      (size_t)w > (SIZE_MAX - sizeof(struct pixel_buffer)) / 4 / (size_t)h ||
      !atomic_load(&g_active)) return;
  publish_pixels(NULL, (struct pixel_layout){w, h, true, bgra}, pixels);
}

static bool mapping_in_use(const void *pixels)
{
  /* Read in handoff order. GL publishes g_uploading before clearing
   * g_mapped, so the same frame cannot slip between these two loads. */
  return g_mapped == pixels || g_uploading == pixels;
}

void luna_comp_reclaim_mapping(const void *pixels)
{
  if (!pixels || !mapping_in_use(pixels)) return;
  struct pixel_buffer *copy = NULL;
  pthread_mutex_lock(&g_mu);
  if (g_mapped == pixels) {
    struct timespec until = wait_deadline(100000000ull);
    ++g_mapping_waiters;
    while (g_mapped == pixels && !pthread_cond_timedwait(&g_cv_mapping, &g_mu, &until)) {}
    --g_mapping_waiters;
  }
  /* On timeout preserve the pending frame without pinning the swapchain.
   * The compositor may take or replace it while the queue is unlocked. */
  if (g_mapped == pixels) {
    size_t bytes = (size_t)g_px_layout.w * g_px_layout.h * 4;
    pthread_mutex_unlock(&g_mu);
    copy = claim_idle_pixels(bytes);
    if (!copy && g_mapped == pixels) copy = allocate_pixels(bytes, false);
    if (copy && g_mapped == pixels) memcpy(copy->data, pixels, bytes);
    /* Once GL has taken this frame only its upload may still need us. */
    if (g_mapped != pixels) {
      free(copy);
      copy = NULL;
      if (g_uploading != pixels) return;
    }
    pthread_mutex_lock(&g_mu);
    if (g_mapped == pixels) {
      g_mapped = NULL;
      g_px_buf = copy;
      if (copy) atomic_store_explicit(&g_px_capacity, copy->capacity, memory_order_relaxed);
      atomic_store_explicit(&g_queued, copy ? FRAME_EXPIRED : FRAME_EMPTY, memory_order_relaxed);
      /* Both states end pacing, including for guests that arrived
       * while we copied the expired mapping outside the mutex. */
      wake_paced_guest();
      copy = NULL;
    }
  }
  /* GL client memory remains live until glTex(Sub)Image2D returns. */
  if (g_uploading == pixels) {
    ++g_upload_waiters;
    while (g_uploading == pixels) pthread_cond_wait(&g_cv_mapping, &g_mu);
    --g_upload_waiters;
  }
  pthread_mutex_unlock(&g_mu);
  free(copy);
}

/* Coalesce bursts of UI notifications without bouncing the wake cache line
 * among producers. Only the transition from WAITING needs a signal. */
void luna_comp_wake(void)
{
  if (!atomic_load_explicit(&g_active, memory_order_acquire) || atomic_load(&g_wake) == COMP_REDRAW)
    return;
  if (atomic_exchange(&g_wake, COMP_REDRAW) != COMP_WAITING) return;
  pthread_mutex_lock(&g_mu);
  if (atomic_load(&g_wake) == COMP_REDRAW) pthread_cond_signal(&g_cv_comp);
  pthread_mutex_unlock(&g_mu);
}

/* A missing or oversized window leaves publication to the Vulkan producer. */
static void capture_window(int w, int h)
{
  bool fits = luna_qfkey_frame_fits(w, h);
  atomic_store_explicit(&g_capture_ready, fits, memory_order_relaxed);
  if (fits) luna_qfkey_capture_gl(w, h);
}

bool luna_comp_captures_qfkey(void)
{
  return atomic_load_explicit(&g_capture_ready, memory_order_relaxed);
}

bool luna_comp_active(void)
{
  return atomic_load_explicit(&g_active, memory_order_acquire);
}

unsigned long long luna_comp_frames(void)
{
  return atomic_load_explicit(&g_frames, memory_order_relaxed);
}

/* ---- compositor thread ---------------------------------------------------- */

static GLuint g_prog, g_vao;
static GLuint g_comp_tex[SLOTS];      /* the compositor's view of each slot */
static GLuint g_px_tex;               /* the last frame submitted as pixels */
static struct pixel_layout g_px_uploaded;

static GLuint compile(GLenum type, const char *src)
{
  GLuint s = glCreateShader(type);
  glShaderSource(s, 1, &src, NULL);
  glCompileShader(s);
  GLint ok = 0;
  glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
  if (!ok) {
    char log[512];
    glGetShaderInfoLog(s, sizeof log, NULL, log);
    fprintf(stderr, "[compositor] shader: %s\n", log);
  }
  return s;
}

static void bind_texture(GLuint *tex)
{
  if (*tex) {
    glBindTexture(GL_TEXTURE_2D, *tex);
    return;
  }
  glGenTextures(1, tex);
  glBindTexture(GL_TEXTURE_2D, *tex);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
}

static bool gl_setup(void)
{
  /* One oversized triangle covers the viewport without a vertex buffer. */
  static const char vs[] =
    "#version 300 es\n"
    "out highp vec2 uv;\n"
    "void main(){ vec2 p = vec2((gl_VertexID << 1) & 2, gl_VertexID & 2);\n"
    "uv = vec2(p.x, gl_VertexID < 4 ? p.y : 1.0 - p.y); gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0); }\n";
  static const char fs[] =
    "#version 300 es\n"
    "precision mediump float; in highp vec2 uv; out vec4 color;\n"
    "uniform sampler2D t;\n"
    "void main(){ color = vec4(texture(t, uv).rgb, 1.0); }\n";
  g_prog = glCreateProgram();
  GLuint vertex = compile(GL_VERTEX_SHADER, vs), fragment = compile(GL_FRAGMENT_SHADER, fs);
  glAttachShader(g_prog, vertex);
  glAttachShader(g_prog, fragment);
  glDeleteShader(vertex);
  glDeleteShader(fragment);
  glLinkProgram(g_prog);
  GLint ok = 0;
  glGetProgramiv(g_prog, GL_LINK_STATUS, &ok);
  if (!ok) return false;
  g_px_tex = 0;
  g_px_uploaded = (struct pixel_layout){0};
  p_glEGLImageTargetTexture2DOES = (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)
                                   eglGetProcAddress("glEGLImageTargetTexture2DOES");
  if (!p_glEGLImageTargetTexture2DOES) return false;
  /* Isolate the draw from enabled attributes in luna-ui's VAO. */
  glGenVertexArrays(1, &g_vao);
  return true;
}

/* The producer may publish another frame while the driver reads this one. */
static void upload_pixels(struct pixel_buffer *buf, const void *mapped, struct pixel_layout p,
                          bool notify_owner)
{
  const void *pixels = mapped ? mapped : buf->data;
  bind_texture(&g_px_tex);
  if (p.bgra != g_px_uploaded.bgra) {
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_R, p.bgra ? GL_BLUE : GL_RED);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_B, p.bgra ? GL_RED : GL_BLUE);
  }
  if (p.w != g_px_uploaded.w || p.h != g_px_uploaded.h)
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, p.w, p.h, 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
  else
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, p.w, p.h, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
  g_px_uploaded = p;

  if (mapped) {
    /* Sequential consistency pairs with the waiter registering before it
     * checks g_uploading. Either it sees completion or we see the waiter. */
    g_uploading = NULL;
    if (notify_owner || g_upload_waiters) {
      pthread_mutex_lock(&g_mu);
      pthread_cond_broadcast(&g_cv_mapping);
      pthread_mutex_unlock(&g_mu);
    }
    return;
  }
  free(recycle_pixels(buf, pending_pixel_capacity(buf->capacity)));
}

static void clear_background(void)
{
  glClearColor(0.f, 0.f, 0.f, 1.f);
  glClear(GL_COLOR_BUFFER_BIT);
}

static void draw_texture(GLuint tex, int fw, int fh, int win_w, int win_h, bool top_first)
{
  /* Letterboxed to the frame's aspect ratio: a window resized by the user
   * shows the guest's picture undistorted. */
  int vw = win_w, vh = win_h, vx = 0, vy = 0;
  if (fw > 0 && fh > 0) {
    if ((long long)win_w * fh > (long long)win_h * fw) {
      vw = (int)((long long)win_h * fw / fh);
      vx = (win_w - vw) / 2;
    } else {
      vh = (int)((long long)win_w * fh / fw);
      vy = (win_h - vh) / 2;
    }
  }
  /* The opaque triangle overwrites every pixel inside its viewport. */
  const bool bars = vw != win_w || vh != win_h;
  if (bars) clear_background();
  glViewport(vx, vy, vw, vh);
  glUseProgram(g_prog);
  glActiveTexture(GL_TEXTURE0);
  glBindTexture(GL_TEXTURE_2D, tex);
  glBindVertexArray(g_vao);
  /* IDs 0..2 and 4..6 share positions. Bit 2 selects the row order. */
  glDrawArrays(GL_TRIANGLES, top_first ? 4 : 0, 3);
  glBindVertexArray(0);
  if (bars) glViewport(0, 0, win_w, win_h);
}

/* The state the compositor's own draw expects, reset every frame: luna-ui
 * changes blending, scissor and program freely. */
static void reset_state(void)
{
  glBindFramebuffer(GL_FRAMEBUFFER, 0);
  glDisable(GL_BLEND);
  glDisable(GL_SCISSOR_TEST);
  glDisable(GL_DEPTH_TEST);
  glDisable(GL_CULL_FACE);
  glDisable(GL_STENCIL_TEST);
  glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
}

/* A finished display smaller than the screen it covers in full screen: take it
 * from the corner it was drawn in and show it centred, as large as fits. */
static void draw_inset(GLuint *tex, int dw, int dh, int win_w, int win_h)
{
  reset_state();
  bind_texture(tex);
  glCopyTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, 0, 0, dw, dh, 0);
  draw_texture(*tex, dw, dh, win_w, win_h, false);
}

bool luna_snapshot_save_window(const char *path, int w, int h)
{
  return snapshot_framebuffer(path, w, h, 0, true);
}

/* A picture of what the compositor puts on screen, asked for from any thread
 * and taken on its next present.  The guest's own framebuffer is black for a
 * game whose screen is the Java UI; this is the window as the user sees it. */
static _Atomic(char *) g_shot_path;
static char shots_closed;

/* Close only after the consumer exits. A delayed producer cannot install
 * a path after shutdown, even if it allocated the string before stop. */
static void close_shots(void)
{
  free(atomic_exchange(&g_shot_path, &shots_closed));
}

bool luna_comp_shot(const char *path)
{
  if (!path || !*path || !atomic_load(&g_active)) return false;
  char *copy = luna_strndup(path, 1023);
  if (!copy) return false;
  char *pending = atomic_load(&g_shot_path);
  while (pending != &shots_closed) {
    if (atomic_compare_exchange_weak(&g_shot_path, &pending, copy)) {
      free(pending);
      luna_comp_wake();
      return true;
    }
  }
  free(copy);
  return false;
}

/* LUNARIA_COMP_SHOT_S=<seconds>: every that many seconds, write what the
 * compositor is about to put on screen — the guest frame with the emulator's
 * own UI over it — to $LUNARIA_DUMP_DIR (default /tmp) as comp_NNNN.ppm.
 * The guest-side LUNARIA_SCREENSHOT_EVERY sees only the guest's frame; this
 * is the only picture of the boot card, dialogs and the input method as the
 * user sees them. */
static void comp_maybe_dump(int w, int h)
{
  static int probed;
  static uint64_t every_ns, next_ns;
  static unsigned seq;
  if (!probed) {
    probed = 1;
    const char *e = getenv("LUNARIA_COMP_SHOT_S");
    const double s = e ? atof(e) : 0.0;
    every_ns = s > 0.0 ? (uint64_t)(s * 1e9) : 0u;
    /* Capture the first present too. A static window may never redraw. */
    next_ns = 0;
  }
  if (w <= 0 || h <= 0 || (size_t)w > SIZE_MAX / 4 / (size_t)h) return;
  const uint64_t t = every_ns ? now_ns() : 0;
  const bool dump = every_ns && t >= next_ns;
  if (!dump && !atomic_load(&g_shot_path)) return;
  char *path = atomic_exchange(&g_shot_path, NULL);
  if (!path && !dump) return;
  char ppm[1024];
  if (dump) {
    next_ns = t + every_ns;
    const char *dir = getenv("LUNARIA_DUMP_DIR");
    snprintf(ppm, sizeof ppm, "%s/comp_%04u.ppm", dir && *dir ? dir : "/tmp", seq++);
  }
  glPixelStorei(GL_PACK_ALIGNMENT, 1);
  struct luna_snapshot_result saved = luna_snapshot_write(w, h, NULL, true, path, dump ? ppm : NULL);
  if (path) {
    fprintf(stderr, "[compositor] screenshot %s -> %s (%dx%d)\n", saved.shot ? "saved" : "FAILED", path, w, h);
    free(path);
    luna_overlay_screenshot_taken();
  }
  if (saved.dump) fprintf(stderr, "[compositor] shot -> %s\n", ppm);
}

struct frame_update {
  int slot;
  EGLSync ready;
  EGLImage image;
  unsigned discard;
};

/* Only the compositor consumes redraws. A request after the exchange
 * stays pending for the next draw. */
static bool frame_ready(void)
{
  if (atomic_load(&g_wake) == COMP_REDRAW) {
    atomic_exchange(&g_wake, COMP_AWAKE);
    return true;
  }
  return atomic_load_explicit(&g_queued, memory_order_relaxed) != FRAME_EMPTY;
}

/* Checking the overlay can take long enough for a frame or the timer
 * to arrive. Only lock if we may sleep, then recheck before waiting.
 * Pass the held lock to take_frame so it can consume the frame directly. */
static bool wait_for_update(uint64_t due, bool *locked)
{
  *locked = false;
  if (frame_ready()) return true;
  uint64_t now = now_ns();
  if (due <= now) return false;
  struct timespec until = wait_deadline(due - now);

  pthread_mutex_lock(&g_mu);
  *locked = true;
  int expected = COMP_AWAKE;
  if (g_queued == FRAME_EMPTY && atomic_compare_exchange_strong(&g_wake, &expected, COMP_WAITING)) {
    while (g_queued == FRAME_EMPTY && atomic_load(&g_wake) == COMP_WAITING &&
           !pthread_cond_timedwait(&g_cv_comp, &g_mu, &until)) {
    }
    return atomic_exchange(&g_wake, COMP_AWAKE) == COMP_REDRAW;
  }
  return frame_ready();
}

/* Only the compositor consumes this mask. A producer retiring another
 * texture during cleanup leaves its bit set for the next draw. */
static unsigned take_discards(void)
{
  if (!atomic_load_explicit(&g_drop_imports, memory_order_relaxed)) return 0;
  return atomic_exchange_explicit(&g_drop_imports, 0, memory_order_relaxed);
}

/* The compositor pins g_shown while flushing. With a frame already
 * queued, take the mutex just once, after the driver call. A producer
 * may replace or withdraw the pending frame before we take the snapshot. */
static struct frame_update take_frame(bool locked)
{
  /* A UI-only redraw keeps the pinned frame. A later publication will
   * still be in the mailbox on the next iteration. */
  if (atomic_load_explicit(&g_queued, memory_order_relaxed) == FRAME_EMPTY) {
    if (locked) pthread_mutex_unlock(&g_mu);
    return (struct frame_update){.slot = FRAME_EMPTY, .discard = take_discards()};
  }

  EGLSync release = EGL_NO_SYNC;
  if (g_shown >= 0 && !g_slots[g_shown].retired) {
    if (locked) pthread_mutex_unlock(&g_mu);
    release = eglCreateSync(g_dpy, EGL_SYNC_FENCE, NULL);
    glFlush();
    locked = false;
  }
  if (!locked) pthread_mutex_lock(&g_mu);

  struct frame_update update = {.slot = g_queued, .ready = g_ready_fence};
  if (update.slot == FRAME_EXPIRED) update.slot = FRAME_PIXELS;
  EGLImage retired = EGL_NO_IMAGE;
  struct pixel_buffer *buf = NULL;
  struct pixel_layout layout = {0};
  const void *mapped = NULL;
  bool notify_owner = false;
  if (update.slot != FRAME_EMPTY) {
    if (g_shown >= 0) {
      wake_copier();
      retired = detach_retired(g_shown);
      if (!retired) {
        g_slots[g_shown].release = release;
        release = EGL_NO_SYNC;
      }
    }
    g_shown = update.slot;
    atomic_store_explicit(&g_queued, FRAME_EMPTY, memory_order_relaxed);
    g_ready_fence = EGL_NO_SYNC;
    if (update.slot == FRAME_PIXELS) {
      buf = g_px_buf;
      g_px_buf = NULL;
      layout = g_px_layout;
      mapped = g_mapped;
      if (mapped) {
        /* A later queued frame has its own owner and must not make this
         * upload take the queue lock on completion. */
        notify_owner = g_mapping_waiters != 0;
        atomic_store_explicit(&g_uploading, mapped, memory_order_relaxed);
        atomic_store_explicit(&g_mapped, NULL, memory_order_release);
      }
    }
    if (g_shown >= 0 && !g_slots[g_shown].imported) {
      g_slots[g_shown].imported = true;
      update.image = g_slots[g_shown].image;
    }
    wake_paced_guest();
  }
  update.discard = take_discards();
  if (update.image) update.discard &= ~(1u << g_shown);
  pthread_mutex_unlock(&g_mu);

  destroy_frame_handles(retired, release);
  /* Switching to shared images or Vulkan mappings needs no CPU scratch. */
  if ((update.slot >= 0 || mapped) && atomic_load(&g_idle_pixels))
    free(atomic_exchange(&g_idle_pixels, NULL));
  if (update.slot == FRAME_PIXELS) upload_pixels(buf, mapped, layout, notify_owner);
  return update;
}

/* An idle third slot could otherwise pin a full-size backing store
 * indefinitely after a resize. Only the compositor owns these names. */
static void detach_imports(unsigned mask)
{
  for (int i = 0; i < SLOTS; ++i) {
    if (!(mask & (1u << i))) continue;
    glDeleteTextures(1, &g_comp_tex[i]);
    g_comp_tex[i] = 0;
  }
}

static void import_image(int index, EGLImage image)
{
  bind_texture(&g_comp_tex[index]);
  p_glEGLImageTargetTexture2DOES(GL_TEXTURE_2D, (GLeglImageOES)image);
}

static void *comp_main(void *arg)
{
  (void)arg;
  if (!eglMakeCurrent(g_dpy, g_win, g_win, g_ctx)) {
    fprintf(stderr, "[compositor] eglMakeCurrent failed (0x%x)\n", eglGetError());
    atomic_store(&g_active, false);
    luna_overlay_set_hosted(false);
    return NULL;
  }
  /* Blocking in eglSwapBuffers until the display's next refresh held the whole
   * compositor to about 41 frames a second while the UI was producing 74: each
   * wait began after the previous frame's work, and the compositor thread
   * holds the lock the frame pump publishes through.  The window system still
   * shows one finished frame per refresh; LUNARIA_COMP_SWAP_INTERVAL=1 waits
   * for the display again. */
  {
    const char *si=getenv("LUNARIA_COMP_SWAP_INTERVAL");
    eglSwapInterval(g_dpy, si ? atoi(si) : 0);
  }
  if (!gl_setup()) {
    fprintf(stderr, "[compositor] shader setup failed\n");
    atomic_store(&g_active, false);
    luna_overlay_set_hosted(false);
    return NULL;
  }
  luna_overlay_bind_host_thread();
  fprintf(stderr, "[compositor] running (window owned by its own thread)\n");

  /* Only the compositor advances this counter. Preserve it across restarts. */
  unsigned long long frames = luna_comp_frames();
  uint64_t last_draw = 0;
  GLuint inset_tex = 0;   /* goes with the context */
  while (atomic_load(&g_active)) {
    /* A pending frame already schedules a draw. Only the wait path enters
     * take_frame with the queue locked. */
    bool locked = false;
    if (!frame_ready()) {
      /* How long the picture may stay as it is: the boot card and the input
       * method's caret animate; a static screen needs nothing until the guest
       * or the UI changes it. */
      const bool boot = luna_boot_active() && g_shown == FRAME_EMPTY && !luna_overlay_guest_window_up();
      const bool ime = luna_ime_active();
      const bool image_sources = luna_overlay_has_image_sources();
      const bool overlay = luna_overlay_active() && luna_overlay_wants_frame();
      const uint64_t period = (boot || image_sources) ? 16000000ull : ime ? 33000000ull
                              : overlay ? 100000000ull
                              : 1000000000ull;

      bool redraw = wait_for_update(last_draw + period, &locked);
      if (!atomic_load(&g_active)) {
        if (locked) pthread_mutex_unlock(&g_mu);
        break;
      }
      /* The safety wake is not itself damage. Keep the last scanout when no
       * producer, overlay animation or remote viewer needs a new frame. */
      if (!redraw && g_queued == FRAME_EMPTY && !boot && !ime &&
          !overlay && !image_sources &&
          !luna_qfkey_wants_frame()) {
        if (locked) pthread_mutex_unlock(&g_mu);
        last_draw = now_ns();
        continue;
      }
    }
    struct frame_update update = take_frame(locked);
    const int shown = g_shown;
    if (update.discard) detach_imports(update.discard);
    if (update.slot >= 0) {
      if (update.ready != EGL_NO_SYNC) {
        eglWaitSync(g_dpy, update.ready, 0);
        eglDestroySync(g_dpy, update.ready);
      }
      if (update.image) import_image(update.slot, update.image);
      if (g_px_tex) {
        glDeleteTextures(1, &g_px_tex);
        g_px_tex = 0;
        g_px_uploaded = (struct pixel_layout){0};
      }
    }
    EGLint w = 0, h = 0;
    eglQuerySurface(g_dpy, g_win, EGL_WIDTH, &w);
    eglQuerySurface(g_dpy, g_win, EGL_HEIGHT, &h);
    if (w <= 0 || h <= 0) {
      capture_window(0, 0);
      last_draw = now_ns();
      continue;
    }

    /* The guest's frame and the UI above it share the display's own size. */
    const int win_w = w, win_h = h;
    const bool inset = arm_exec_display_inset(win_w, win_h, &w, &h);
    reset_state();
    if (shown == FRAME_PIXELS)
      draw_texture(g_px_tex, g_px_uploaded.w, g_px_uploaded.h, w, h, g_px_uploaded.top_first);
    else if (shown >= 0)
      draw_texture(g_comp_tex[shown], g_slots[shown].w, g_slots[shown].h, w, h, g_slots[shown].top_first);
    else {
      glViewport(0, 0, w, h);
      clear_background();
    }

    const bool draw_boot=luna_boot_active() && g_shown == FRAME_EMPTY && !luna_overlay_guest_window_up();
    if (!luna_overlay_present_checked(w,h,draw_boot)) {
      /* The front buffer is still the last complete frame. Font shaping
       * can hold the overlay lock while the guest builds a new document;
       * publishing just the cleared backdrop would flash black. */
      capture_window(0, 0);
      last_draw=now_ns();
      continue;
    }

    if (inset) {
      draw_inset(&inset_tex, w, h, win_w, win_h);
      w = win_w;
      h = win_h;
    }
    comp_maybe_dump(w, h);
    capture_window(w, h);
    eglSwapBuffers(g_dpy, g_win);
    atomic_store_explicit(&g_frames, ++frames, memory_order_relaxed);
    last_draw = now_ns();
  }
  capture_window(0, 0);
  eglMakeCurrent(g_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
  return NULL;
}

/* The display belongs to the host. Release only our private context
 * and surface, after the compositor thread has stopped using them. */
static void destroy_comp_target(void)
{
  if (g_ctx != EGL_NO_CONTEXT) eglDestroyContext(g_dpy, g_ctx);
  if (g_win != EGL_NO_SURFACE) eglDestroySurface(g_dpy, g_win);
  g_ctx = EGL_NO_CONTEXT;
  g_win = EGL_NO_SURFACE;
}

void luna_comp_stop(void)
{
  if (!g_thread_started) return;
  EGLImage images[SOURCES][SLOTS];
  atomic_store(&g_active, false);
  pthread_mutex_lock(&g_mu);
  atomic_store(&g_wake, COMP_REDRAW);
  struct pixel_buffer *idle = g_px_buf;
  g_px_buf = NULL;
  EGLSync stale = g_ready_fence;
  g_ready_fence = EGL_NO_SYNC;
  atomic_store_explicit(&g_queued, FRAME_EMPTY, memory_order_relaxed);
  g_mapped = NULL;
  if (g_mapping_waiters) pthread_cond_broadcast(&g_cv_mapping);
  pthread_cond_signal(&g_cv_comp);
  if (g_guest_waiters) pthread_cond_broadcast(&g_cv_guest);
  if (g_copy_waiters) pthread_cond_broadcast(&g_cv_copy);

  /* No new copy can reserve a slot. Let existing copies finish before
   * detaching the sources, then keep their images alive through join. */
  ++g_copy_waiters;
  for (int i = 0; i < SLOTS; ++i)
    while (g_slots[i].copying) pthread_cond_wait(&g_cv_copy, &g_mu);
  --g_copy_waiters;
  for (int i = 0; i < SOURCES; ++i)
    memcpy(images[i], g_src[i].img, sizeof images[i]);
  memset(g_src, 0, sizeof g_src);
  atomic_fetch_add_explicit(&g_readback_epoch, 1, memory_order_relaxed);
  pthread_mutex_unlock(&g_mu);
  destroy_frame_handles(EGL_NO_IMAGE, stale);
  free(idle);
  pthread_join(g_thread, NULL);
  close_shots();
  /* Only retired slots own their image. All others alias a source. */
  for (int i = 0; i < SLOTS; ++i) {
    struct frame_slot *slot = &g_slots[i];
    destroy_frame_handles(slot->retired ? slot->image : EGL_NO_IMAGE, slot->release);
    *slot = (struct frame_slot){0};
  }
  for (int i = 0; i < SOURCES; ++i)
    for (int j = 0; j < SLOTS; ++j)
      if (images[i][j]) eglDestroyImage(g_dpy, images[i][j]);
  g_shown = FRAME_EMPTY;
  g_drop_imports = 0;
  memset(g_comp_tex, 0, sizeof g_comp_tex);
  destroy_comp_target();
  free(atomic_exchange(&g_idle_pixels, NULL));
  g_thread_started = false;
  luna_overlay_set_hosted(false);
  fprintf(stderr, "[compositor] stopped\n");
}

bool luna_comp_start(void *egl_display, void *egl_config, void *native_window)
{
  if (atomic_load(&g_active)) return true;
  if (g_thread_started) luna_comp_stop(); /* Previous thread failed during setup. */
  g_dpy = (EGLDisplay)egl_display;
  EGLConfig config = (EGLConfig)egl_config;
  EGLNativeWindowType window = (EGLNativeWindowType)(uintptr_t)native_window;

  g_win = eglCreateWindowSurface(g_dpy, config, window, NULL);
  if (g_win == EGL_NO_SURFACE) {
    fprintf(stderr, "[compositor] eglCreateWindowSurface failed (0x%x)\n",
            eglGetError());
    return false;
  }
  static const EGLint ctx_attr[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
  /* A share group of its own.  Frames arrive as EGLImages, which belong
   * to the display, so nothing here needs the guest's objects — and the
   * guest must not reach the emulator's: GLES lets an application bind a
   * buffer name it never generated, and Genshin's writes landed in luna-ui's
   * quad buffer, so every dialog and the input method drew nothing once the
   * game was rendering. */
  g_ctx = eglCreateContext(g_dpy, config, EGL_NO_CONTEXT, ctx_attr);
  if (g_ctx == EGL_NO_CONTEXT) {
    fprintf(stderr, "[compositor] eglCreateContext failed (0x%x)\n", eglGetError());
    destroy_comp_target();
    return false;
  }
  luna_overlay_set_wake(luna_comp_wake);
  /* Before the thread starts: from here on only it draws the overlay. */
  luna_overlay_set_hosted(true);
  atomic_store(&g_shot_path, NULL);
  atomic_store(&g_active, true);
  if (pthread_create(&g_thread, NULL, comp_main, NULL) != 0) {
    atomic_store(&g_active, false);
    close_shots();
    luna_overlay_set_hosted(false);
    destroy_comp_target();
    return false;
  }
  g_thread_started = true;
  atexit(luna_comp_stop);
  return true;
}

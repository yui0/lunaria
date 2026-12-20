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

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#define LUNA_GL_SNAPSHOT
#include "luna_boot.h"
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define SLOTS 3

static EGLDisplay g_dpy = EGL_NO_DISPLAY;
static EGLConfig  g_cfg;
static EGLContext g_ctx = EGL_NO_CONTEXT;
static EGLSurface g_win = EGL_NO_SURFACE;
static EGLNativeWindowType g_native;

static atomic_bool g_active;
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
static pthread_cond_t  g_cv_guest = PTHREAD_COND_INITIALIZER;  /* submit waits */
struct frame_slot {
  EGLImage image;
  EGLSync release;
  int w, h;
  bool top_first, imported, retired;
};
static struct frame_slot g_slots[SLOTS];
static EGLSync g_ready_fence; /* only the queued copy needs a fence */
/* A single mailbox. Nonnegative values index shared GPU images. */
enum { FRAME_EMPTY = -1, FRAME_PIXELS = -2 };
static int g_queued = FRAME_EMPTY, g_shown = FRAME_EMPTY;
static unsigned g_drop_imports; /* textures to detach in the compositor context */
static bool     g_wake;

/* Guest side: per guest share group (keyed by the presenting context), the
 * slot textures and their images. */
#define SOURCES 8
struct comp_source {
  EGLContext ctx;
  GLuint tex[SLOTS];
  EGLImage img[SLOTS];
  int w, h;
  bool readback_only;
  unsigned long long used;
};
static struct comp_source g_src[SOURCES];
static unsigned long long g_src_clock;

/* With g_mu held, only a queued or displayed frame can outlive its
 * source. Leave its import intact until the slot is released. */
static void release_retired(int index)
{
  struct frame_slot *slot = &g_slots[index];
  if (!slot->retired) return;
  eglDestroyImage(g_dpy, slot->image);
  slot->image = EGL_NO_IMAGE;
  if (slot->imported) g_drop_imports |= 1u << index;
  slot->retired = slot->imported = false;
}

static PFNGLEGLIMAGETARGETTEXTURE2DOESPROC p_glEGLImageTargetTexture2DOES;

/* CPU frames from Vulkan and GL readback fallbacks.
 * One pending buffer, under g_mu; the
 * compositor uploads it to a texture of its own and shows that until the next
 * frame of either kind arrives. */
struct pixel_layout {
  int w, h;
  bool top_first, bgra;
};
struct pixel_buffer {
  size_t capacity;
  _Alignas(max_align_t) uint8_t data[];
};
static struct pixel_buffer *g_px_buf;
static struct pixel_layout g_px_layout;

static uint64_t now_ns(void)
{
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* ---- guest side ---------------------------------------------------------- */

/* Only allocate slots that actually receive a frame. With a paced
 * producer the third slot normally stays unused. */
static EGLImage copy_frame(EGLContext ctx, int w, int h, int slot, bool es2)
{
  struct comp_source *src = NULL, *lru = &g_src[0];
  for (int i = 0; i < SOURCES; ++i) {
    if (g_src[i].ctx == ctx) {
      src = &g_src[i];
      break;
    }
    if (g_src[i].used < lru->used) lru = &g_src[i];
  }
  if (!src) src = lru;
  if (src->ctx != ctx || src->w != w || src->h != h) {
    /* Images may still be sampled by the compositor. Texture names,
     * however, can only be deleted in their original context. */
    if (src->ctx == ctx) glDeleteTextures(SLOTS, src->tex);
    pthread_mutex_lock(&g_mu);
    for (int i = 0; i < SLOTS; ++i) {
      EGLImage image = src->img[i];
      if (!image) continue;
      if (image != g_slots[i].image) {
        eglDestroyImage(g_dpy, image);
        continue;
      }
      g_slots[i].retired = true;
      if (i != g_queued && i != g_shown) release_retired(i);
    }
    pthread_mutex_unlock(&g_mu);
    *src = (struct comp_source){.ctx = ctx, .w = w, .h = h};
  }
  src->used = ++g_src_clock;
  if (src->readback_only) return EGL_NO_IMAGE;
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
      glDeleteTextures(1, tex);
      *tex = 0;
      /* Avoid a failed allocation and copy on every ES2 swap. A new
       * size or context gets another chance to use image sharing. */
      src->readback_only = es2;
      static int warned;
      if (warned++ < 4)
        fprintf(stderr, "[compositor] eglCreateImage failed (0x%x)\n", eglGetError());
    }
    if (es2 || !src->img[slot]) return src->img[slot];
  }
  /* Unlike a blit, this copy ignores the guest's scissor. */
  glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0, w, h);
  return src->img[slot];
}

/* Called under g_mu. A stopped compositor must never hold up a producer. */
static bool wait_for_frame_slot(int swap_interval)
{
  if (swap_interval > 0 && g_queued != FRAME_EMPTY) {
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_nsec += 100000000;
    if (until.tv_nsec >= 1000000000) {
      ++until.tv_sec;
      until.tv_nsec -= 1000000000;
    }
    while (atomic_load(&g_active) && g_queued != FRAME_EMPTY &&
           pthread_cond_timedwait(&g_cv_guest, &g_mu, &until) != ETIMEDOUT) {
    }
  }
  return atomic_load(&g_active);
}

/* Publish only after a successful copy. The newest frame wins regardless
 * of transport. Release the superseded fence outside the queue lock. */
static void publish_frame_and_unlock(int slot, EGLSync ready)
{
  EGLSync stale = g_ready_fence;
  if (g_queued >= 0) release_retired(g_queued);
  g_queued = slot;
  g_ready_fence = ready;
  pthread_cond_signal(&g_cv_comp);
  pthread_mutex_unlock(&g_mu);
  if (stale != EGL_NO_SYNC) eglDestroySync(g_dpy, stale);
}

static bool submit_frame(int w, int h, int swap_interval, GLuint framebuffer, bool top_first, bool es2)
{
  if (!atomic_load_explicit(&g_active, memory_order_acquire) || w <= 0 || h <= 0)
    return false;
  EGLContext ctx = eglGetCurrentContext();
  if (ctx == EGL_NO_CONTEXT) return false;

  pthread_mutex_lock(&g_mu);
  if (!wait_for_frame_slot(swap_interval)) {
    pthread_mutex_unlock(&g_mu);
    return false;
  }
  int slot = 0;
  while (slot == g_shown || slot == g_queued) ++slot;
  EGLSync release = g_slots[slot].release;
  g_slots[slot].release = EGL_NO_SYNC;
  pthread_mutex_unlock(&g_mu);

  if (release != EGL_NO_SYNC) {
    eglWaitSync(g_dpy, release, 0);
    eglDestroySync(g_dpy, release);
  }

  GLint prev_tex = 0, prev_read = 0;
  glGetIntegerv(GL_TEXTURE_BINDING_2D, &prev_tex);
  if (!es2) glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &prev_read);

  if ((GLuint)prev_read != framebuffer) glBindFramebuffer(GL_READ_FRAMEBUFFER, framebuffer);
  EGLImage image = copy_frame(ctx, w, h, slot, es2);
  if ((GLuint)prev_read != framebuffer) glBindFramebuffer(GL_READ_FRAMEBUFFER, (GLuint)prev_read);
  glBindTexture(GL_TEXTURE_2D, (GLuint)prev_tex);
  if (!image) return false;

  EGLSync ready = eglCreateSync(g_dpy, EGL_SYNC_FENCE, NULL);
  glFlush();

  pthread_mutex_lock(&g_mu);
  struct frame_slot *frame = &g_slots[slot];
  if (frame->imported && frame->image != image) {
    g_drop_imports |= 1u << slot;
    frame->imported = false;
  }
  frame->image = image;
  frame->top_first = top_first;
  frame->w = w;
  frame->h = h;
  publish_frame_and_unlock(slot, ready);
  return true;
}

bool luna_comp_submit_framebuffer(int w, int h, int swap_interval, unsigned int framebuffer, bool top_first)
{
  return submit_frame(w, h, swap_interval, framebuffer, top_first, false);
}

bool luna_comp_submit_es2(int w, int h, int swap_interval)
{
  return submit_frame(w, h, swap_interval, 0, false, true);
}

void luna_comp_submit(int w, int h, int swap_interval)
{
  luna_comp_submit_framebuffer(w, h, swap_interval, 0, false);
}

/* Capacity travels with the frame, including while a producer owns it.
 * Drop oversized idle storage before allocating its replacement. */
static bool pixel_storage(struct pixel_buffer **slot, size_t need, bool readback)
{
  struct pixel_buffer *buf = *slot;
  if (buf && need <= buf->capacity && need > buf->capacity / 2) return true;
  /* Readback owns a detached buffer. Only the locked submission path
   * can have a pending image that must survive allocation failure. */
  const bool preserve = !readback && g_queued == FRAME_PIXELS;
  if (!preserve) {
    free(buf);
    *slot = NULL;
  }
  if (need > SIZE_MAX - sizeof *buf) return false;
  size_t bytes = sizeof *buf + need;
  buf = readback ? calloc(1, bytes) : malloc(bytes);
  if (!buf) return false;
  if (preserve) free(*slot);
  buf->capacity = need;
  *slot = buf;
  return true;
}

/* Detach idle storage so allocation and GPU readback never hold g_mu. */
uint8_t *luna_comp_begin_readback(int w, int h, int swap_interval)
{
  if (w <= 0 || h <= 0 || (size_t)w > SIZE_MAX / 4 / (size_t)h) return NULL;
  pthread_mutex_lock(&g_mu);
  bool active = wait_for_frame_slot(swap_interval);
  struct pixel_buffer *buf = active && g_queued != FRAME_PIXELS ? g_px_buf : NULL;
  if (buf) g_px_buf = NULL;
  pthread_mutex_unlock(&g_mu);
  if (!active || !pixel_storage(&buf, (size_t)w * h * 4, true)) return NULL;
  return buf->data;
}

void luna_comp_end_readback(int w, int h, uint8_t *pixels, bool top_first)
{
  if (!pixels) return;
  struct pixel_buffer *buf = (struct pixel_buffer *)(pixels - offsetof(struct pixel_buffer, data));
  pthread_mutex_lock(&g_mu);
  if (atomic_load(&g_active)) {
    struct pixel_buffer *old = g_px_buf;
    g_px_buf = buf;
    buf = old;
    g_px_layout = (struct pixel_layout){w, h, top_first, false};
    publish_frame_and_unlock(FRAME_PIXELS, EGL_NO_SYNC);
  } else {
    pthread_mutex_unlock(&g_mu);
  }
  free(buf);
}

void luna_comp_submit_pixels(int w, int h, const void *pixels, int stride,
                             bool bgra, int swap_interval)
{
  if (!atomic_load_explicit(&g_active, memory_order_acquire) || !pixels ||
      w <= 0 || h <= 0 || stride / 4 < w || (size_t)stride > SIZE_MAX / (size_t)h) return;
  const size_t row = (size_t)w * 4, need = row * (size_t)h;
  pthread_mutex_lock(&g_mu);
  if (!wait_for_frame_slot(swap_interval) || !pixel_storage(&g_px_buf, need, false)) {
    pthread_mutex_unlock(&g_mu);
    return;
  }
  uint8_t *dst = g_px_buf->data;
  /* Keep the source order. The texture handles BGRA and the vertex shader handles Y. */
  if ((size_t)stride == row)
    memcpy(dst, pixels, need);
  else
    for (int y = 0; y < h; ++y)
      memcpy(dst + (size_t)y * row, (const uint8_t *)pixels + (size_t)y * stride, row);
  g_px_layout = (struct pixel_layout){w, h, true, bgra};
  publish_frame_and_unlock(FRAME_PIXELS, EGL_NO_SYNC);
}

void luna_comp_wake(void)
{
  if (!atomic_load_explicit(&g_active, memory_order_acquire)) return;
  pthread_mutex_lock(&g_mu);
  g_wake = true;
  pthread_cond_signal(&g_cv_comp);
  pthread_mutex_unlock(&g_mu);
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

/* Called with g_mu held. Detach the frame while the driver reads it.
 * A new submission may replace both the buffer and layout meanwhile. */
static void upload_pixels(void)
{
  const struct pixel_layout p = g_px_layout;
  struct pixel_buffer *buf = g_px_buf;
  g_px_buf = NULL;
  pthread_mutex_unlock(&g_mu);

  bind_texture(&g_px_tex);
  if (p.bgra != g_px_uploaded.bgra) {
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_R, p.bgra ? GL_BLUE : GL_RED);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_B, p.bgra ? GL_RED : GL_BLUE);
  }
  if (p.w != g_px_uploaded.w || p.h != g_px_uploaded.h)
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, p.w, p.h, 0, GL_RGBA, GL_UNSIGNED_BYTE, buf->data);
  else
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, p.w, p.h, GL_RGBA, GL_UNSIGNED_BYTE, buf->data);
  g_px_uploaded = p;

  pthread_mutex_lock(&g_mu);
  if (!g_px_buf && g_queued == FRAME_EMPTY && atomic_load(&g_active)) g_px_buf = buf;
  else free(buf);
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

bool luna_snapshot_save_window(const char *path, int w, int h)
{
  return snapshot_framebuffer(path, w, h, 0, true);
}

/* A picture of what the compositor puts on screen, asked for from any thread
 * and taken on its next present.  The guest's own framebuffer is black for a
 * game whose screen is the Java UI; this is the window as the user sees it. */
static pthread_mutex_t g_shot_lock = PTHREAD_MUTEX_INITIALIZER;
static char g_shot_path[1024];
static atomic_bool g_shot_requested;

bool luna_comp_shot(const char *path)
{
  if (!path || !*path || !atomic_load(&g_active)) return false;
  pthread_mutex_lock(&g_shot_lock);
  snprintf(g_shot_path, sizeof g_shot_path, "%s", path);
  atomic_store(&g_shot_requested, true);
  pthread_mutex_unlock(&g_shot_lock);
  luna_comp_wake();   /* an idle screen presents nothing, and the picture is taken on a present */
  return true;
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
  const bool shot = atomic_load(&g_shot_requested);
  if (!shot && !dump) return;

  char path[sizeof g_shot_path], ppm[sizeof g_shot_path];
  if (shot) {
    pthread_mutex_lock(&g_shot_lock);
    snprintf(path, sizeof path, "%s", g_shot_path);
    atomic_store(&g_shot_requested, false);
    pthread_mutex_unlock(&g_shot_lock);
  }
  if (dump) {
    next_ns = t + every_ns;
    const char *dir = getenv("LUNARIA_DUMP_DIR");
    snprintf(ppm, sizeof ppm, "%s/comp_%04u.ppm", dir && *dir ? dir : "/tmp", seq++);
  }
  glPixelStorei(GL_PACK_ALIGNMENT, 1);
  struct luna_snapshot_result saved = luna_snapshot_write(w, h, NULL, true, shot ? path : NULL, dump ? ppm : NULL);
  if (shot) {
    fprintf(stderr, "[compositor] screenshot %s -> %s (%dx%d)\n", saved.shot ? "saved" : "FAILED", path, w, h);
    luna_overlay_screenshot_taken();
  }
  if (saved.dump) fprintf(stderr, "[compositor] shot -> %s\n", ppm);
}

/* Caller holds g_mu. Publish the release fence before the producer
 * can reuse the old slot. A fresh import replaces any stale attachment. */
static EGLImage take_frame(void)
{
  if (g_shown >= 0) {
    struct frame_slot *old = &g_slots[g_shown];
    if (old->retired) {
      /* Deleted storage cannot be written again. GL retains it for
       * already submitted draws, so no producer fence is needed. */
      release_retired(g_shown);
    } else {
      old->release = eglCreateSync(g_dpy, EGL_SYNC_FENCE, NULL);
      glFlush();
    }
  }
  g_shown = g_queued;
  g_queued = FRAME_EMPTY;
  g_ready_fence = EGL_NO_SYNC;
  if (g_shown == FRAME_PIXELS) {
    upload_pixels();
    return EGL_NO_IMAGE;
  }
  struct frame_slot *frame = &g_slots[g_shown];
  if (frame->imported) return EGL_NO_IMAGE;
  frame->imported = true;
  g_drop_imports &= ~(1u << g_shown);
  return frame->image;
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

  uint64_t last_draw = 0;
  while (atomic_load(&g_active)) {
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

    pthread_mutex_lock(&g_mu);
    if (g_queued == FRAME_EMPTY && !g_wake) {
      const uint64_t due = last_draw + period;
      const uint64_t t = now_ns();
      if (due > t) {
        struct timespec until;
        clock_gettime(CLOCK_REALTIME, &until);
        uint64_t ns = (uint64_t)until.tv_nsec + (due - t);
        until.tv_sec += (time_t)(ns / 1000000000ull);
        until.tv_nsec = (long)(ns % 1000000000ull);
        (void)pthread_cond_timedwait(&g_cv_comp, &g_mu, &until);
      }
    }
    if (!atomic_load(&g_active)) {
      pthread_mutex_unlock(&g_mu);
      break;
    }
    /* The safety wake is not itself damage. Keep the last scanout when no
     * producer, overlay animation or remote viewer needs a new frame. */
    if (!g_wake && g_queued == FRAME_EMPTY && !boot && !ime &&
        !overlay && !image_sources &&
        !luna_qfkey_wants_frame()) {
      pthread_mutex_unlock(&g_mu);
      last_draw = now_ns();
      continue;
    }
    g_wake = false;
    int take = g_queued;
    struct pixel_buffer *idle = NULL;
    EGLSync ready = g_ready_fence;
    EGLImage take_img = EGL_NO_IMAGE;
    if (take != FRAME_EMPTY) {
      take_img = take_frame();
      if (take >= 0) {
        idle = g_px_buf;
        g_px_buf = NULL;
      }
      pthread_cond_signal(&g_cv_guest);
    }
    const int shown = g_shown;
    unsigned discard = g_drop_imports;
    g_drop_imports = 0;
    pthread_mutex_unlock(&g_mu);

    if (discard) detach_imports(discard);
    if (take >= 0) {
      if (idle) free(idle);
      if (ready != EGL_NO_SYNC) {
        eglWaitSync(g_dpy, ready, 0);
        eglDestroySync(g_dpy, ready);
      }
      if (take_img) import_image(take, take_img);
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
      last_draw = now_ns();
      continue;
    }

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
      last_draw=now_ns();
      continue;
    }

    comp_maybe_dump(w, h);
    luna_qfkey_capture_gl(w, h);
    eglSwapBuffers(g_dpy, g_win);
    atomic_fetch_add_explicit(&g_frames, 1, memory_order_relaxed);
    last_draw = now_ns();
  }
  eglMakeCurrent(g_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
  return NULL;
}

void luna_comp_stop(void)
{
  if (!g_thread_started) return;
  atomic_store(&g_active, false);
  pthread_mutex_lock(&g_mu);
  g_wake = true;
  free(g_px_buf);
  g_px_buf = NULL;
  EGLSync stale = g_ready_fence;
  g_ready_fence = EGL_NO_SYNC;
  g_queued = FRAME_EMPTY;
  pthread_cond_broadcast(&g_cv_comp);
  pthread_cond_broadcast(&g_cv_guest);
  pthread_mutex_unlock(&g_mu);
  if (stale != EGL_NO_SYNC) eglDestroySync(g_dpy, stale);
  pthread_join(g_thread, NULL);
  g_thread_started = false;
  luna_overlay_set_hosted(false);
  fprintf(stderr, "[compositor] stopped\n");
}

bool luna_comp_start(void *egl_display, void *egl_config, void *native_window)
{
  if (atomic_load(&g_active)) return true;
  g_dpy = (EGLDisplay)egl_display;
  g_cfg = (EGLConfig)egl_config;
  g_native = (EGLNativeWindowType)(uintptr_t)native_window;

  g_win = eglCreateWindowSurface(g_dpy, g_cfg, g_native, NULL);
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
  g_ctx = eglCreateContext(g_dpy, g_cfg, EGL_NO_CONTEXT, ctx_attr);
  if (g_ctx == EGL_NO_CONTEXT) {
    fprintf(stderr, "[compositor] eglCreateContext failed (0x%x)\n", eglGetError());
    eglDestroySurface(g_dpy, g_win);
    g_win = EGL_NO_SURFACE;
    return false;
  }
  luna_overlay_set_wake(luna_comp_wake);
  /* Before the thread starts: from here on only it draws the overlay. */
  luna_overlay_set_hosted(true);
  atomic_store(&g_active, true);
  if (pthread_create(&g_thread, NULL, comp_main, NULL) != 0) {
    atomic_store(&g_active, false);
    luna_overlay_set_hosted(false);
    return false;
  }
  g_thread_started = true;
  atexit(luna_comp_stop);
  return true;
}

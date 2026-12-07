/*
 * Copyright © 2026 Yuichiro Nakada / Project Lunaria
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

/* Host-side services for the emulator core: fd readiness notification and the
 * GL draw inspector.  Neither holds guest state. */
#include "lunaria_os.h"
#include <errno.h>
#include <GLES3/gl3.h>
#include <EGL/egl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <strings.h>
#ifndef _WIN32
#include <netdb.h>
#include <pthread.h>
#endif

/* ---- fd readiness monitor ---- */
#ifdef __linux__
#include <pthread.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <time.h>
#include <limits.h>
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_t thread;
static int epfd = -1, wakefd = -1, stopping;
static struct pollfd *watched;
static size_t watched_count;
static int64_t deadline = INT64_MAX;
static void (*on_ready)(void);
static void notify(void) {
  uint64_t one = 1;
  ssize_t _wr = write(wakefd, &one, sizeof one);
  (void)_wr;
}
static int64_t now_ms(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}
static void *run(void *unused) {
  (void)unused;
  for (;;) {
    int timeout = -1;
    pthread_mutex_lock(&lock);
    int stop = stopping;
    if (deadline != INT64_MAX) {
      int64_t left = deadline - now_ms();
      timeout = left <= 0 ? 0 : left > INT_MAX ? INT_MAX : (int)left;
    }
    pthread_mutex_unlock(&lock);
    if (stop) break;
    struct epoll_event events[16];
    int n = epoll_wait(epfd, events, 16, timeout);
    if (n < 0) {
      if (errno == EINTR) continue;
      break;
    }
    int ready = 0;
    for (int i = 0; i < n; ++i) {
      if (events[i].data.fd == wakefd) {
        uint64_t value;
        while (read(wakefd, &value, sizeof value) > 0) {}
      } else ready = 1;
    }
    /* Consume the current deadline under the update lock. The timeout
     * passed to epoll_wait may belong to a replaced deadline (or be
     * capped at INT_MAX). Only the current expired deadline may fire.
     * Disarm before notifying, just as EPOLLONESHOT disarms descriptors;
     * the scheduler re-arms after inspecting its waiters. */
    pthread_mutex_lock(&lock);
    if (deadline != INT64_MAX && deadline <= now_ms()) {
      deadline = INT64_MAX;
      ready = 1;
    }
    stop = stopping;
    pthread_mutex_unlock(&lock);
    if (ready && !stop) on_ready();
  }
  return NULL;
}
int luna_fd_monitor_start(void (*ready)(void)) {
  if (epfd >= 0) return 0;
  epfd = epoll_create1(EPOLL_CLOEXEC);
  wakefd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
  if (epfd < 0 || wakefd < 0) goto fail;
  struct epoll_event event = {.events = EPOLLIN, .data.fd = wakefd};
  if (epoll_ctl(epfd, EPOLL_CTL_ADD, wakefd, &event)) goto fail;
  stopping = 0;
  deadline = INT64_MAX;
  on_ready = ready;
  int error = pthread_create(&thread, NULL, run, NULL);
  if (error) {
    errno = error;
    goto fail;
  }
  return 0;
fail:
  { int error = errno;
    if (epfd >= 0) close(epfd);
    if (wakefd >= 0) close(wakefd);
    epfd = wakefd = -1;
    errno = error;
    return -1;
  }
}
int luna_fd_monitor_update(const struct pollfd *fds, size_t count, int64_t due) {
  if (epfd < 0) {
    errno = ENOSYS;
    return -1;
  }
  struct pollfd *next = count ? malloc(count * sizeof *next) : NULL;
  if (count && !next) return -1;
  size_t n = 0;
  for (size_t i = 0; i < count; ++i) {
    if (fds[i].fd < 0) continue;
    size_t j;
    for (j = 0; j < n && next[j].fd != fds[i].fd; ++j) {}
    if (j == n) {
      next[n] = fds[i];
      next[n++].revents = 0;
    }
    else next[j].events |= fds[i].events;
  }
  pthread_mutex_lock(&lock);
  for (size_t i = 0; i < watched_count; ++i) {
    size_t j;
    for (j = 0; j < n && next[j].fd != watched[i].fd; ++j) {}
    if (j == n) (void)epoll_ctl(epfd, EPOLL_CTL_DEL, watched[i].fd, NULL);
  }
  int failed = 0;
  for (size_t i = 0; i < n; ++i) {
    struct epoll_event event = {.events = (uint16_t)next[i].events | EPOLLONESHOT,
                                  .data.fd = next[i].fd
    };
    if (epoll_ctl(epfd, EPOLL_CTL_MOD, next[i].fd, &event) &&
        epoll_ctl(epfd, EPOLL_CTL_ADD, next[i].fd, &event)) failed = 1;
  }
  free(watched);
  watched = next;
  watched_count = n;
  /* epoll_ctl already wakes epoll_wait when a descriptor is ready.
   * An earlier deadline must interrupt the old timeout. A later one is
   * checked against the current deadline when the old timeout expires. */
  int earlier = due < deadline;
  deadline = due;
  if (earlier) notify();
  pthread_mutex_unlock(&lock);
  return failed ? -1 : 0;
}
void luna_fd_monitor_stop(void) {
  if (epfd < 0) return;
  pthread_mutex_lock(&lock);
  stopping = 1;
  notify();
  pthread_mutex_unlock(&lock);
  pthread_join(thread, NULL);
  close(epfd);
  close(wakefd);
  epfd = wakefd = -1;
  free(watched);
  watched = NULL;
  watched_count = 0;
}
#elif defined(__APPLE__)
#include <limits.h>
#include <pthread.h>
#include <sys/event.h>
#include <time.h>
/* The same contract as the epoll monitor above, on kqueue: every watched
 * descriptor is armed one-shot, and the scheduler re-arms after it has looked
 * at its waiters.  A kqueue descriptor (a guest epoll instance here) is
 * itself readable when it has events pending, so it is watched like any
 * other. */
enum { WAKE_IDENT = 1 };
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_t thread;
static int kq = -1, stopping;
static struct pollfd *watched;
static size_t watched_count;
static int64_t deadline = INT64_MAX;
static void (*on_ready)(void);
static void notify(void) {
  struct kevent k;
  EV_SET(&k, WAKE_IDENT, EVFILT_USER, 0, NOTE_TRIGGER, 0, NULL);
  (void)kevent(kq, &k, 1, NULL, 0, NULL);
}
static int64_t now_ms(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}
static void *run(void *unused) {
  (void)unused;
  for (;;) {
    struct timespec wait, *timeout = NULL;
    pthread_mutex_lock(&lock);
    int stop = stopping;
    if (deadline != INT64_MAX) {
      int64_t left = deadline - now_ms();
      if (left < 0) left = 0;
      wait.tv_sec = (time_t)(left / 1000);
      wait.tv_nsec = (long)(left % 1000) * 1000000L;
      timeout = &wait;
    }
    pthread_mutex_unlock(&lock);
    if (stop) break;
    struct kevent events[16];
    int n = kevent(kq, NULL, 0, events, 16, timeout);
    if (n < 0) {
      if (errno == EINTR) continue;
      break;
    }
    int ready = 0;
    for (int i = 0; i < n; ++i)
      if (events[i].filter != EVFILT_USER) ready = 1;
    /* Only the current, expired deadline may fire; disarm it before
     * notifying, as the one-shot descriptors are. */
    pthread_mutex_lock(&lock);
    if (deadline != INT64_MAX && deadline <= now_ms()) {
      deadline = INT64_MAX;
      ready = 1;
    }
    stop = stopping;
    pthread_mutex_unlock(&lock);
    if (ready && !stop) on_ready();
  }
  return NULL;
}
int luna_fd_monitor_start(void (*ready)(void)) {
  if (kq >= 0) return 0;
  kq = kqueue();
  if (kq < 0) return -1;
  struct kevent k;
  EV_SET(&k, WAKE_IDENT, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, NULL);
  stopping = 0;
  deadline = INT64_MAX;
  on_ready = ready;
  if (kevent(kq, &k, 1, NULL, 0, NULL) < 0) goto fail;
  int error = pthread_create(&thread, NULL, run, NULL);
  if (error) {
    errno = error;
    goto fail;
  }
  return 0;
fail:
  {
    int error = errno;
    close(kq);
    kq = -1;
    errno = error;
    return -1;
  }
}
static void watch_change(struct kevent *k, int fd, short filter, unsigned short flags) {
  EV_SET(k, (uintptr_t)fd, filter, flags, 0, 0, NULL);
}
int luna_fd_monitor_update(const struct pollfd *fds, size_t count, int64_t due) {
  if (kq < 0) {
    errno = ENOSYS;
    return -1;
  }
  struct pollfd *next = count ? malloc(count * sizeof *next) : NULL;
  if (count && !next) return -1;
  size_t n = 0;
  for (size_t i = 0; i < count; ++i) {
    if (fds[i].fd < 0) continue;
    size_t j;
    for (j = 0; j < n && next[j].fd != fds[i].fd; ++j) {}
    if (j == n) {
      next[n] = fds[i];
      next[n++].revents = 0;
    }
    else next[j].events |= fds[i].events;
  }
  pthread_mutex_lock(&lock);
  int failed = 0;
  /* A descriptor no longer waited on is dropped; a one-shot that already
   * fired is gone, so ENOENT is the normal answer. */
  for (size_t i = 0; i < watched_count; ++i) {
    size_t j;
    for (j = 0; j < n && next[j].fd != watched[i].fd; ++j) {}
    if (j != n) continue;
    struct kevent k[2];
    watch_change(&k[0], watched[i].fd, EVFILT_READ, EV_DELETE);
    watch_change(&k[1], watched[i].fd, EVFILT_WRITE, EV_DELETE);
    for (int f = 0; f < 2; ++f) (void)kevent(kq, &k[f], 1, NULL, 0, NULL);
  }
  for (size_t i = 0; i < n; ++i) {
    const short ev = next[i].events;
    struct kevent k;
    if (ev & (POLLIN | POLLPRI)) {
      watch_change(&k, next[i].fd, EVFILT_READ, EV_ADD | EV_ONESHOT);
      if (kevent(kq, &k, 1, NULL, 0, NULL) < 0) failed = 1;
    }
    if (ev & POLLOUT) {
      watch_change(&k, next[i].fd, EVFILT_WRITE, EV_ADD | EV_ONESHOT);
      if (kevent(kq, &k, 1, NULL, 0, NULL) < 0) failed = 1;
    }
  }
  free(watched);
  watched = next;
  watched_count = n;
  deadline = due;
  notify();
  pthread_mutex_unlock(&lock);
  return failed ? -1 : 0;
}
void luna_fd_monitor_stop(void) {
  if (kq < 0) return;
  pthread_mutex_lock(&lock);
  stopping = 1;
  notify();
  pthread_mutex_unlock(&lock);
  pthread_join(thread, NULL);
  close(kq);
  kq = -1;
  free(watched);
  watched = NULL;
  watched_count = 0;
}
#else
int luna_fd_monitor_start(void (*ready)(void)) {
  (void)ready;
  errno = ENOSYS;
  return -1;
}
int luna_fd_monitor_update(const struct pollfd *fds, size_t count, int64_t due) {
  (void)fds;
  (void)count;
  (void)due;
  errno = ENOSYS;
  return -1;
}
void luna_fd_monitor_stop(void) {}
#endif

/* ---- GL draw inspector ---- */
/* Diagnostic only: create the LUNARIA_UNIFORM_DUMP marker to capture four
 * frames. Remove/recreate it to capture again. Never modifies guest data. */
struct block_sample {
  unsigned char *bytes;
  GLint length;
};
static void inspect_draw_state(GLuint program, GLint fbo)
{
  GLint viewport[4], scissor[4], depth, src, dst, draw, read, ref, func;
  glGetIntegerv(GL_VIEWPORT, viewport);
  glGetIntegerv(GL_SCISSOR_BOX, scissor);
  glGetIntegerv(GL_DEPTH_FUNC, &depth);
  glGetIntegerv(GL_BLEND_SRC_RGB, &src);
  glGetIntegerv(GL_BLEND_DST_RGB, &dst);
  glGetIntegerv(GL_DRAW_BUFFER0, &draw);
  glGetIntegerv(GL_READ_BUFFER, &read);
  glGetIntegerv(GL_STENCIL_REF, &ref);
  glGetIntegerv(GL_STENCIL_FUNC, &func);
  GLboolean color[4], write;
  glGetBooleanv(GL_COLOR_WRITEMASK, color);
  glGetBooleanv(GL_DEPTH_WRITEMASK, &write);
  fprintf(stderr, "[gl-state] p=%u vp=%d,%d,%d,%d scissor=%d:%d,%d,%d,%d depth=%d:%x:%d blend=%d:%x,%x stencil=%d:%x:%d cull=%d discard=%d color=%d%d%d%d draw=%x read=%x\n",
          program, viewport[0],viewport[1],viewport[2],viewport[3],
          glIsEnabled(GL_SCISSOR_TEST),scissor[0],scissor[1],scissor[2],scissor[3],
          glIsEnabled(GL_DEPTH_TEST),depth,write,glIsEnabled(GL_BLEND),src,dst,
          glIsEnabled(GL_STENCIL_TEST),func,ref,glIsEnabled(GL_CULL_FACE),
          glIsEnabled(GL_RASTERIZER_DISCARD),color[0],color[1],color[2],color[3],draw,read);
  if (fbo) return;
  GLuint shaders[8];
  GLsizei count = 0;
  glGetAttachedShaders(program, 8, &count, shaders);
  for (GLsizei i = 0; i < count; ++i) {
    GLint length = 0;
    glGetShaderiv(shaders[i], GL_SHADER_SOURCE_LENGTH, &length);
    if (length <= 1 || length > (1 << 20)) continue;
    char *text = malloc((size_t)length);
    if (!text) continue;
    GLsizei used = 0;
    glGetShaderSource(shaders[i], length, &used, text);
    char path[160];
    snprintf(path, sizeof path, "/tmp/lunaria-gl-%ld-p%u-s%u.glsl",
             (long)getpid(), program, shaders[i]);
    FILE *out = fopen(path, "wb");
    if (out) {
      fwrite(text, 1, (size_t)used, out);
      fclose(out);
    }
    free(text);
  }
}
static void inspect_attributes(GLuint program)
{
  GLint count = 0, previous = 0;
  glGetProgramiv(program, GL_ACTIVE_ATTRIBUTES, &count);
  glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &previous);
  for (GLuint a = 0; a < (GLuint)count && a < 32; ++a) {
    char name[256];
    GLint size;
    GLenum type;
    glGetActiveAttrib(program, a, sizeof name, NULL, &size, &type, name);
    GLint loc = glGetAttribLocation(program, name);
    if (loc < 0) continue;
    GLint enabled, buffer, stride, components, storage, normalized;
    void *offset = NULL;
    glGetVertexAttribiv(loc, GL_VERTEX_ATTRIB_ARRAY_ENABLED, &enabled);
    glGetVertexAttribiv(loc, GL_VERTEX_ATTRIB_ARRAY_BUFFER_BINDING, &buffer);
    glGetVertexAttribiv(loc, GL_VERTEX_ATTRIB_ARRAY_STRIDE, &stride);
    glGetVertexAttribiv(loc, GL_VERTEX_ATTRIB_ARRAY_SIZE, &components);
    glGetVertexAttribiv(loc, GL_VERTEX_ATTRIB_ARRAY_TYPE, &storage);
    glGetVertexAttribiv(loc, GL_VERTEX_ATTRIB_ARRAY_NORMALIZED, &normalized);
    glGetVertexAttribPointerv(loc, GL_VERTEX_ATTRIB_ARRAY_POINTER, &offset);
    fprintf(stderr, "[gl-attrib] p=%u %s loc=%d enabled=%d buffer=%d stride=%d components=%d type=%x norm=%d offset=%llu",
            program,name,loc,enabled,buffer,stride,components,storage,normalized,(unsigned long long)(uintptr_t)offset);
    if (!enabled) {
      GLfloat current[4] = {0};
      glGetVertexAttribfv(loc, GL_CURRENT_VERTEX_ATTRIB, current);
      fprintf(stderr, " current=%g,%g,%g,%g", current[0],current[1],current[2],current[3]);
    }
    if (enabled && buffer) {
      GLint64 length = 0;
      GLint mapped = 0;
      glBindBuffer(GL_ARRAY_BUFFER, buffer);
      glGetBufferParameteri64v(GL_ARRAY_BUFFER, GL_BUFFER_SIZE, &length);
      glGetBufferParameteriv(GL_ARRAY_BUFFER, GL_BUFFER_MAPPED, &mapped);
      if (!mapped && (uint64_t)length > (uintptr_t)offset + 32) {
        const unsigned char *data = glMapBufferRange(GL_ARRAY_BUFFER, (uintptr_t)offset, 32, GL_MAP_READ_BIT);
        if (data) {
          fprintf(stderr, " data=");
          for (int i = 0; i < 32; ++i) fprintf(stderr, "%02x", data[i]);
          glUnmapBuffer(GL_ARRAY_BUFFER);
        }
      }
    }
    fprintf(stderr, "\n");
  }
  glBindBuffer(GL_ARRAY_BUFFER, previous);
}
/* Sample on the owning GL thread, with an independent sampler and target.
 * Compressed textures cannot be attached directly to a colour framebuffer. */
static void inspect_texture(GLuint owner, const char *name, GLint unit)
{
  static GLuint sampled[1024];
  static int nsampled;
  GLint active, texture, sampler, filter, base, maxlevel;
  glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
  glActiveTexture(GL_TEXTURE0 + unit);
  glGetIntegerv(GL_TEXTURE_BINDING_2D, &texture);
  glGetIntegerv(GL_SAMPLER_BINDING, &sampler);
  glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, &filter);
  glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, &base);
  glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, &maxlevel);
  if (sampler) glGetSamplerParameteriv(sampler, GL_TEXTURE_MIN_FILTER, &filter);
  typedef void (*level_fn)(GLenum, GLint, GLenum, GLint *);
  level_fn level = (level_fn)eglGetProcAddress("glGetTexLevelParameteriv");
  GLint w = 0, h = 0, format = 0;
  if (level) {
    level(GL_TEXTURE_2D, base, 0x1000 /* WIDTH */, &w);
    level(GL_TEXTURE_2D, base, 0x1001 /* HEIGHT */, &h);
    level(GL_TEXTURE_2D, base, 0x1003 /* INTERNAL_FORMAT */, &format);
  }
  fprintf(stderr, "[gl-texture] p=%u %s unit=%d tex=%d sampler=%d filter=%x base=%d max=%d %dx%d format=%x\n",
          owner, name, unit, texture, sampler, filter, base, maxlevel, w, h, format);
  glActiveTexture(active);
  if (!texture || !w || !h || nsampled == 1024) return;
  for (int i = 0; i < nsampled; ++i) if (sampled[i] == (GLuint)texture) return;
  sampled[nsampled++] = texture;

  GLint program, vao, readfb, drawfb, view[4], tex0, samp0, pack;
  GLint pack_values[4];
  GLboolean mask[4];
  const GLenum pack_names[] = {GL_PACK_ALIGNMENT, GL_PACK_ROW_LENGTH, GL_PACK_SKIP_ROWS, GL_PACK_SKIP_PIXELS};
  const GLenum caps[] = {GL_BLEND, GL_CULL_FACE, GL_DEPTH_TEST, GL_STENCIL_TEST,
                         GL_SCISSOR_TEST, GL_RASTERIZER_DISCARD, GL_SAMPLE_ALPHA_TO_COVERAGE, GL_SAMPLE_COVERAGE
                        };
  GLboolean enabled[sizeof caps / sizeof caps[0]];
  glGetIntegerv(GL_CURRENT_PROGRAM, &program);
  glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &vao);
  glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &readfb);
  glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &drawfb);
  glGetIntegerv(GL_VIEWPORT, view);
  glGetBooleanv(GL_COLOR_WRITEMASK, mask);
  glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &pack);
  glActiveTexture(GL_TEXTURE0);
  glGetIntegerv(GL_TEXTURE_BINDING_2D, &tex0);
  glGetIntegerv(GL_SAMPLER_BINDING, &samp0);
  for (unsigned i = 0; i < sizeof caps / sizeof caps[0]; ++i) {
    enabled[i] = glIsEnabled(caps[i]);
    glDisable(caps[i]);
  }
  for (unsigned i = 0; i < 4; ++i) {
    glGetIntegerv(pack_names[i], &pack_values[i]);
    glPixelStorei(pack_names[i], i ? 0 : 1);
  }
  static GLuint probe, target, fb, array, nearest;
  if (!probe) {
    const char *vs = "#version 300 es\n out vec2 uv;void main(){vec2 p=vec2((gl_VertexID<<1)&2,gl_VertexID&2);uv=p;gl_Position=vec4(p*2.-1.,0.,1.);}";
    const char *fs = "#version 300 es\n precision highp float;in vec2 uv;uniform sampler2D image;out vec4 color;void main(){color=textureLod(image,uv,0.);}";
    GLuint v = glCreateShader(GL_VERTEX_SHADER), f = glCreateShader(GL_FRAGMENT_SHADER);
    glShaderSource(v, 1, &vs, NULL);
    glCompileShader(v);
    glShaderSource(f, 1, &fs, NULL);
    glCompileShader(f);
    probe = glCreateProgram();
    glAttachShader(probe, v);
    glAttachShader(probe, f);
    glLinkProgram(probe);
    glDeleteShader(v);
    glDeleteShader(f);
    glGenVertexArrays(1, &array);
    glGenFramebuffers(1, &fb);
    glGenTextures(1, &target);
    glBindTexture(GL_TEXTURE_2D, target);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, 32, 32);
    glGenSamplers(1, &nearest);
    glSamplerParameteri(nearest, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glSamplerParameteri(nearest, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glSamplerParameteri(nearest, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glSamplerParameteri(nearest, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  }
  glBindFramebuffer(GL_FRAMEBUFFER, fb);
  glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, target, 0);
  glBindVertexArray(array);
  glUseProgram(probe);
  glUniform1i(glGetUniformLocation(probe, "image"), 0);
  glBindTexture(GL_TEXTURE_2D, texture);
  glBindSampler(0, nearest);
  glViewport(0, 0, 32, 32);
  glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
  glDrawArrays(GL_TRIANGLES, 0, 3);
  unsigned char pixels[32 * 32 * 4] = {0};
  glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
  glReadPixels(0, 0, 32, 32, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
  unsigned lo[4] = {255,255,255,255}, hi[4] = {0}, sum[4] = {0};
  for (unsigned i = 0; i < sizeof pixels; ++i) {
    unsigned c = i % 4, v = pixels[i];
    if (v < lo[c]) lo[c] = v;
    if (v > hi[c]) hi[c] = v;
    sum[c] += v;
  }
  fprintf(stderr, "[gl-texture] sampled tex=%d min=%u,%u,%u,%u max=%u,%u,%u,%u avg=%u,%u,%u,%u\n",
          texture, lo[0],lo[1],lo[2],lo[3],hi[0],hi[1],hi[2],hi[3],sum[0]/1024,sum[1]/1024,sum[2]/1024,sum[3]/1024);
  const char *dir = getenv("LUNARIA_DUMP_DIR");
  if (dir) {
    char path[4096];
    snprintf(path, sizeof path, "%s/texture_%u.ppm", dir, texture);
    FILE *out = fopen(path, "wb");
    if (out) {
      fprintf(out, "P6\n32 32\n255\n");
      for (int y = 31; y >= 0; --y) for (int x = 0; x < 32; ++x) fwrite(pixels + (y * 32 + x) * 4, 1, 3, out);
      fclose(out);
    }
  }
  /* Compare with the guest's sampler: a readable base level can still be
   * incomplete under the selected mipmap filter. */
  glBindSampler(0, sampler);
  glDrawArrays(GL_TRIANGLES, 0, 3);
  glReadPixels(0, 0, 32, 32, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
  memset(sum, 0, sizeof sum);
  for (unsigned i = 0; i < sizeof pixels; ++i) sum[i % 4] += pixels[i];
  fprintf(stderr, "[gl-texture] guest-sampler tex=%d avg=%u,%u,%u,%u\n",
          texture, sum[0]/1024,sum[1]/1024,sum[2]/1024,sum[3]/1024);
  glBindTexture(GL_TEXTURE_2D, tex0);
  glBindSampler(0, samp0);
  glActiveTexture(active);
  glBindBuffer(GL_PIXEL_PACK_BUFFER, pack);
  for (unsigned i = 0; i < 4; ++i) glPixelStorei(pack_names[i], pack_values[i]);
  glUseProgram(program);
  glBindVertexArray(vao);
  glBindFramebuffer(GL_READ_FRAMEBUFFER, readfb);
  glBindFramebuffer(GL_DRAW_FRAMEBUFFER, drawfb);
  glViewport(view[0], view[1], view[2], view[3]);
  glColorMask(mask[0],mask[1],mask[2],mask[3]);
  for (unsigned i = 0; i < sizeof caps / sizeof caps[0]; ++i) if (enabled[i]) glEnable(caps[i]);
}
void luna_gl_inspect_draw(uint64_t frame)
{
  static int init, requested, seen_count;
  static const char *marker;
  static uint64_t checked = UINT64_MAX, start, seen_frame;
  static GLuint seen[128];
  if (!init) {
    init = 1;
    marker = getenv("LUNARIA_UNIFORM_DUMP");
  }
  if (!marker || !*marker) return;
  if (checked != frame) {
    checked = frame;
    int exists = access(marker, F_OK) == 0;
    if (exists && !requested) start = frame;
    requested = exists;
  }
  if (!requested || frame - start >= 4) return;
  if (seen_frame != frame) {
    seen_frame = frame;
    seen_count = 0;
  }
  GLint program = 0, n = 0, nb = 0, generic = 0, fbo = 0;
  glGetIntegerv(GL_CURRENT_PROGRAM, &program);
  if (!program) return;
  for (int i = 0; i < seen_count; ++i) if (seen[i] == (GLuint)program) return;
  if (seen_count == 128) return;
  seen[seen_count++] = (GLuint)program;
  glGetProgramiv(program, GL_ACTIVE_UNIFORMS, &n);
  glGetProgramiv(program, GL_ACTIVE_UNIFORM_BLOCKS, &nb);
  glGetIntegerv(GL_UNIFORM_BUFFER_BINDING, &generic);
  glGetIntegerv(GL_FRAMEBUFFER_BINDING, &fbo);
  fprintf(stderr, "[gl-inspect] frame=%llu program=%d fbo=%d uniforms=%d blocks=%d\n",
          (unsigned long long)frame, program, fbo, n, nb);
  inspect_draw_state((GLuint)program, fbo);
  const char *extensions = (const char *)glGetString(GL_EXTENSIONS);
  if (extensions && strstr(extensions, "GL_EXT_sRGB_write_control"))
    fprintf(stderr, "[gl-inspect] framebuffer-srgb=%d\n", glIsEnabled(0x8db9));
  if (fbo) {
    GLint count = 0;
    glGetIntegerv(GL_MAX_DRAW_BUFFERS, &count);
    for (int i = 0; i < count && i < 8; ++i) {
      GLint attachment = 0, type = 0, object = 0, encoding = 0;
      glGetIntegerv(GL_DRAW_BUFFER0 + i, &attachment);
      if (attachment == GL_NONE) continue;
      glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER, attachment,
                                            GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE, &type);
      if (type == GL_NONE) continue;
      glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER, attachment,
                                            GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME, &object);
      glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER, attachment,
                                            GL_FRAMEBUFFER_ATTACHMENT_COLOR_ENCODING, &encoding);
      fprintf(stderr, "[gl-inspect] draw-buffer=%d attachment=%x type=%x object=%d encoding=%x\n",
              i, attachment, type, object, encoding);
    }
  }
  inspect_attributes(program);
  if (nb > 32) nb = 32;
  struct block_sample blocks[32] = {{0}};
  for (int b = 0; b < nb; ++b) {
    GLint binding = 0, bytes = 0, buffer = 0, total = 0, mapped = 0;
    GLint64 offset = 0, range = 0;
    glGetActiveUniformBlockiv(program, b, GL_UNIFORM_BLOCK_BINDING, &binding);
    glGetActiveUniformBlockiv(program, b, GL_UNIFORM_BLOCK_DATA_SIZE, &bytes);
    glGetIntegeri_v(GL_UNIFORM_BUFFER_BINDING, binding, &buffer);
    glGetInteger64i_v(GL_UNIFORM_BUFFER_START, binding, &offset);
    glGetInteger64i_v(GL_UNIFORM_BUFFER_SIZE, binding, &range);
    fprintf(stderr, "[gl-inspect] block=%d binding=%d buffer=%d offset=%lld range=%lld bytes=%d\n",
            b, binding, buffer, (long long)offset, (long long)range, bytes);
    if (!buffer || bytes <= 0 || bytes > 65536) continue;
    glBindBuffer(GL_UNIFORM_BUFFER, buffer);
    glGetBufferParameteriv(GL_UNIFORM_BUFFER, GL_BUFFER_SIZE, &total);
    glGetBufferParameteriv(GL_UNIFORM_BUFFER, GL_BUFFER_MAPPED, &mapped);
    if (mapped || offset < 0 || offset + bytes > total || (range && range < bytes)) continue;
    void *ptr = glMapBufferRange(GL_UNIFORM_BUFFER, offset, bytes, GL_MAP_READ_BIT);
    if (!ptr) continue;
    blocks[b].bytes = malloc((size_t)bytes);
    if (blocks[b].bytes) {
      memcpy(blocks[b].bytes, ptr, (size_t)bytes);
      blocks[b].length = bytes;
    }
    glUnmapBuffer(GL_UNIFORM_BUFFER);
  }
  glBindBuffer(GL_UNIFORM_BUFFER, generic);
  for (GLuint u = 0; u < (GLuint)n && u < 2048; ++u) {
    char name[256] = {0};
    GLsizei length = 0;
    GLint size = 0, block = -1, offset = -1;
    GLenum type = 0;
    glGetActiveUniform(program, u, sizeof name, &length, &size, &type, name);
    glGetActiveUniformsiv(program, 1, &u, GL_UNIFORM_BLOCK_INDEX, &block);
    GLfloat values[16] = {0};
    GLint integers[16] = {0};
    int valid = 0, integral = 0;
    if (block >= 0 && block < nb) {
      glGetActiveUniformsiv(program, 1, &u, GL_UNIFORM_OFFSET, &offset);
      if (blocks[block].bytes && offset >= 0 && offset < blocks[block].length) {
        size_t bytes = (size_t)(blocks[block].length - offset);
        if (bytes > sizeof values) bytes = sizeof values;
        memcpy(values, blocks[block].bytes + offset, bytes);
        valid = 1;
      }
    } else {
      GLint location = glGetUniformLocation(program, name);
      if (location >= 0) {
        integral = !(type == GL_FLOAT || (type >= GL_FLOAT_VEC2 && type <= GL_FLOAT_VEC4) ||
                     (type >= GL_FLOAT_MAT2 && type <= GL_FLOAT_MAT4) ||
                     (type >= GL_FLOAT_MAT2x3 && type <= GL_FLOAT_MAT4x3));
        if (integral) glGetUniformiv(program, location, integers);
        else glGetUniformfv(program, location, values);
        valid = 1;
      }
    }
    fprintf(stderr, "[gl-inspect] p=%d %s type=%x size=%d block=%d offset=%d valid=%d ",
            program, name, type, size, block, offset, valid);
    if (integral) fprintf(stderr, "i=%d,%d,%d,%d\n", integers[0], integers[1], integers[2], integers[3]);
    else fprintf(stderr, "f=%.7g,%.7g,%.7g,%.7g\n", values[0], values[1], values[2], values[3]);
    if (valid && type == GL_SAMPLER_2D) inspect_texture(program, name, integers[0]);
  }
  for (int b = 0; b < nb; ++b) free(blocks[b].bytes);
}

#ifndef _WIN32
/* Name resolution with the user's host overrides (LUNARIA_HOSTS=/path/to/hosts, the /etc/hosts format, plus
 * "*.domain" wildcards): a game whose server is gone can be pointed at a replacement of the user's own. Shared
 * by every guest that resolves names through the host. */
static pthread_once_t hosts_once = PTHREAD_ONCE_INIT;
static char *hosts_table;

static void luna_hosts_load(void) {
  const char *path = getenv("LUNARIA_HOSTS");
  FILE *f = path && *path ? fopen(path, "r") : NULL;
  if (!f) return;
  char line[512];
  size_t cap = 0, len = 0;
  while (fgets(line, sizeof line, f)) {
    char *comment = strchr(line, '#');
    if (comment) {
      *comment = '\n';
      comment[1] = 0;
    }
    size_t n = strlen(line);
    if (len + n + 1 > cap) {
      cap = (len + n + 1) * 2;
      char *grown = realloc(hosts_table, cap);
      if (!grown) break;
      hosts_table = grown;
    }
    memcpy(hosts_table + len, line, n);
    len += n;
    hosts_table[len] = 0;
  }
  fclose(f);
}

static const char *luna_hosts_lookup(const char *node) {
  if (!node) return NULL;
  pthread_once(&hosts_once, luna_hosts_load);
  if (!hosts_table) return NULL;
  static _Thread_local char found[64];
  for (const char *p = hosts_table; *p; ) {
    const char *end = strchr(p, '\n');
    size_t n = end ? (size_t)(end - p) : strlen(p);
    char line[512];
    if (n >= sizeof line) n = sizeof line - 1;
    memcpy(line, p, n);
    line[n] = 0;
    p += n + (end ? 1 : 0);
    char *save = NULL, *addr = strtok_r(line, " \t\r", &save);
    if (!addr) continue;
    for (char *name = strtok_r(NULL, " \t\r", &save); name; name = strtok_r(NULL, " \t\r", &save)) {
      int hit = !strcasecmp(name, node);
      if (!hit && name[0] == '*' && name[1] == '.') {
        size_t suffix = strlen(name) - 1, have = strlen(node);
        hit = have > suffix && !strcasecmp(node + have - suffix, name + 1);
      }
      if (hit) { snprintf(found, sizeof found, "%s", addr); return found; }
    }
  }
  return NULL;
}
int luna_socket_dns(const char *node, const char *service, const struct addrinfo *h, struct addrinfo **out) {
  const char *override = luna_hosts_lookup(node);
  if (override) {
    struct addrinfo numeric = h ? *h : (struct addrinfo){0};
    numeric.ai_flags |= AI_NUMERICHOST;
    return getaddrinfo(override, service, &numeric, out);
  }
  return getaddrinfo(node,service,h,out);
}

/* getaddrinfo does not expose DNS TTLs. Keep only outstanding requests here;
 * the system resolver still controls caching and address selection. */
struct dns_request {
  struct dns_request *next;
  const char *node, *service;
  const struct addrinfo *hints;
  struct addrinfo *addresses;
  pthread_cond_t ready;
  unsigned refs;
  int done, status, error;
};

static pthread_mutex_t dns_lock = PTHREAD_MUTEX_INITIALIZER;
static struct dns_request *dns_pending[32];
static pthread_once_t dns_once = PTHREAD_ONCE_INIT;
static int dns_fork_ready;

static void dns_fork_prepare(void) {
  pthread_mutex_lock(&dns_lock);
}

static void dns_fork_parent(void) {
  pthread_mutex_unlock(&dns_lock);
}

static void dns_fork_child(void) {
  /* Resolver threads from the parent cannot publish replies in the child. */
  for (size_t i = 0; i < sizeof dns_pending / sizeof *dns_pending; ++i)
    dns_pending[i] = NULL;
  pthread_mutex_unlock(&dns_lock);
}

static void dns_initialize(void) {
  dns_fork_ready = pthread_atfork(dns_fork_prepare, dns_fork_parent,
                                dns_fork_child) == 0;
}

static uint32_t dns_hash_string(uint32_t hash, const char *text) {
  if (!text) return hash * 16777619u;
  for (const unsigned char *p = (const unsigned char *)text; *p; ++p)
    hash = (hash ^ *p) * 16777619u;
  return (hash ^ 255u) * 16777619u;
}

static int dns_equal_string(const char *a, const char *b) {
  return a == b || (a && b && strcmp(a, b) == 0);
}

static int dns_equal_hints(const struct addrinfo *a, const struct addrinfo *b) {
  return a == b || (a && b && a->ai_flags == b->ai_flags &&
      a->ai_family == b->ai_family && a->ai_protocol == b->ai_protocol &&
      a->ai_socktype == b->ai_socktype);
}

static int dns_direct(const char *node, const char *service,
    const struct addrinfo *hints, struct luna_dns_reply *reply) {
  struct addrinfo *addresses = NULL;
  int result = luna_socket_dns(node, service, hints, &addresses);
  reply->addresses = addresses;
  return result;
}

int luna_socket_dns_acquire(const char *node, const char *service,
    const struct addrinfo *hints, struct luna_dns_reply *reply) {
  reply->addresses = NULL;
  reply->pending = NULL;
  if (!node || (hints && (hints->ai_flags & AI_NUMERICHOST)))
    return dns_direct(node, service, hints, reply);
  pthread_once(&dns_once, dns_initialize);
  if (!dns_fork_ready) return dns_direct(node, service, hints, reply);

  uint32_t hash = dns_hash_string(dns_hash_string(2166136261u, node), service);
  struct dns_request **bucket = &dns_pending[hash % (sizeof dns_pending / sizeof *dns_pending)];
  pthread_mutex_lock(&dns_lock);
  struct dns_request *q = *bucket;
  while (q && !(dns_equal_string(q->node, node) &&
      dns_equal_string(q->service, service) && dns_equal_hints(q->hints, hints)))
    q = q->next;
  if (q) {
    ++q->refs;
    while (!q->done) pthread_cond_wait(&q->ready, &dns_lock);
  } else {
    q = calloc(1, sizeof *q);
    if (!q || pthread_cond_init(&q->ready, NULL)) {
      free(q);
      pthread_mutex_unlock(&dns_lock);
      return dns_direct(node, service, hints, reply);
    }
    q->node = node;
    q->service = service;
    q->hints = hints;
    q->refs = 1;
    q->next = *bucket;
    *bucket = q;
    pthread_mutex_unlock(&dns_lock);

    int status = luna_socket_dns(node, service, hints, &q->addresses);
    int error = errno;
    pthread_mutex_lock(&dns_lock);
    struct dns_request **link = bucket;
    while (*link != q) link = &(*link)->next;
    *link = q->next;
    q->status = status;
    q->error = error;
    q->done = 1;
    if (q->refs > 1) pthread_cond_broadcast(&q->ready);
  }
  reply->addresses = q->addresses;
  reply->pending = q;
  int status = q->status;
  int error = q->error;
  pthread_mutex_unlock(&dns_lock);
  errno = error;
  return status;
}

void luna_socket_dns_release(struct luna_dns_reply *reply) {
  struct dns_request *q = reply->pending;
  if (q) {
    pthread_mutex_lock(&dns_lock);
    int last = --q->refs == 0;
    pthread_mutex_unlock(&dns_lock);
    if (last) {
      if (q->addresses) freeaddrinfo(q->addresses);
      pthread_cond_destroy(&q->ready);
      free(q);
    }
  } else if (reply->addresses) {
    freeaddrinfo((struct addrinfo *)reply->addresses);
  }
}
#else
int luna_socket_dns_acquire(const char *node, const char *service,
    const struct addrinfo *hints, struct luna_dns_reply *reply) {
  struct addrinfo *addresses = NULL;
  int result = luna_socket_dns(node, service, hints, &addresses);
  reply->addresses = addresses;
  reply->pending = NULL;
  return result;
}

void luna_socket_dns_release(struct luna_dns_reply *reply) {
  if (reply->addresses) freeaddrinfo((struct addrinfo *)reply->addresses);
}
#endif

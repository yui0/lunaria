/*
 * Copyright © 2026 Yuichiro Nakada / Project Lunaria
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#pragma once

#include "jvm/jvm.h"

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Architectural state needed to resume one AArch64 thread. Guest addresses
 * and register values are independent of the host JIT and scheduler slot. */
struct luna_a64_resume_state {
  uint64_t x[31];
  uint64_t v[32][2];
  uint64_t sp, pc, tpidr_el0;
  uint32_t fpcr, fpsr, pstate;
  uint32_t reserved;
};

int arm_exec_network_enabled(void);
void arm_exec_set_network_enabled(int enabled);

/* MPL-2.0. Bionic's default random/srandom generator, with caller-owned state.
 * Algorithm: Android 12 libc/upstream-netbsd/common/lib/libc/stdlib/random.c
 * (TYPE_3: 31 words, separation 3, Park-Miller initialization, 310 warmups).
 * https://android.googlesource.com/platform/bionic/+/android-12.0.0_r1/libc/upstream-netbsd/common/lib/libc/stdlib/random.c
 * Callers serialize access to a shared state, as Bionic's random_mutex does.
 * This must never share the host libc PRNG or Java's Random state. */
struct luna_prng31 {
  uint32_t words[31];
  unsigned char front, rear;
  bool seeded;
};

static inline uint32_t luna_prng31_step(struct luna_prng31 *s)
{
  uint32_t sum = s->words[s->front] + s->words[s->rear];
  s->words[s->front] = sum;
  if (++s->front == 31) s->front = 0;
  if (++s->rear == 31) s->rear = 0;
  return sum >> 1;
}

static inline void luna_prng31_seed(struct luna_prng31 *s, uint32_t seed)
{
  /* Bionic interprets the seed as a signed 32-bit word during expansion.
   * Widen before multiplication; neither signed overflow nor a host's
   * implementation-defined conversion of large unsigned seeds is needed. */
  int64_t word = seed;
  if (word > INT32_MAX) word -= INT64_C(4294967296);
  s->words[0] = seed;
  for (unsigned i = 1; i < 31; ++i) {
    word = (word * 16807) % INT64_C(2147483647);
    if (word <= 0) word += INT64_C(2147483647);
    s->words[i] = (uint32_t)word;
  }
  s->front = 3;
  s->rear = 0;
  s->seeded = true;
  for (unsigned i = 0; i < 310; ++i) (void)luna_prng31_step(s);
}

static inline uint32_t luna_prng31_next(struct luna_prng31 *s)
{
  if (!s->seeded) luna_prng31_seed(s, 1);
  return luna_prng31_step(s);
}

/* ---- OpenSL PCM queues --------------------------------------------------
 * Borrowed buffers remain queued until the host accepts their mixed frames.
 * Preview with a local cursor, then advance by the accepted frame count.
 * NULL mix advances without copying; OpenSL results are 0, 2 and 7. */

#define LUNA_PCM_BUFFERS 64
struct luna_pcm_buffer {
  const uint8_t *data;
  unsigned frames, position;
};
struct luna_pcm_queue {
  struct luna_pcm_buffer buffers[LUNA_PCM_BUFFERS];
  unsigned head, count, capacity, rate, channels, phase;
  uint32_t retired;
};
static inline void luna_pcm_clear(struct luna_pcm_queue *q)
{
  q->head = q->count = q->phase = q->retired = 0;
  memset(q->buffers, 0, sizeof q->buffers);
}

static inline int luna_pcm_enqueue(struct luna_pcm_queue *q, const void *data, unsigned bytes)
{
  if (!data || !bytes || !q->rate || !q->channels ||
      bytes % (q->channels * sizeof(int16_t))) return 2;
  if (q->count >= q->capacity || q->count >= LUNA_PCM_BUFFERS) return 7;
  struct luna_pcm_buffer *b = &q->buffers[(q->head + q->count) % LUNA_PCM_BUFFERS];
  b->data = (const uint8_t *)data;
  b->frames = bytes / (q->channels * sizeof(int16_t));
  b->position = 0;
  ++q->count;
  return 0;
}

/* Preview and playback share the same resampling cursor. Only playback
 * commits positions, including frames skipped across buffer boundaries. */
static inline unsigned luna_pcm_render(struct luna_pcm_queue *q, int32_t *mix, unsigned frames,
                                       unsigned output_rate, unsigned output_channels,
                                       float volume, int commit)
{
  if (!output_rate || !output_channels || !q->rate || !q->channels) return 0;
  unsigned produced = 0, phase = q->phase, head = q->head, count = q->count;
  while (count) {
    struct luna_pcm_buffer *b = &q->buffers[head];
    unsigned pos = b->position;
    while (pos < b->frames) {
      if (phase >= output_rate) {
        phase -= output_rate;
        ++pos;
        continue;
      }
      if (produced == frames) break;
      if (!mix && q->rate == output_rate && !phase) {
        unsigned n = b->frames - pos;
        if (n > frames - produced) n = frames - produced;
        produced += n;
        pos += n;
        continue;
      }
      if (mix) {
        const uint8_t *src = b->data + (size_t)pos * q->channels * sizeof(int16_t);
        for (unsigned c = 0; c < output_channels; ++c) {
          int32_t sample = 0;
          if (output_channels == 1 && q->channels > 1) {
            for (unsigned j = 0; j < q->channels; ++j) {
              int16_t v;
              memcpy(&v, src + j * sizeof v, sizeof v);
              sample += v;
            }
            sample /= (int32_t)q->channels;
          } else {
            int16_t v;
            unsigned channel = c < q->channels ? c : c % q->channels;
            memcpy(&v, src + channel * sizeof v, sizeof v);
            sample = v;
          }
          mix[produced * output_channels + c] += (int32_t)(sample * volume);
        }
      }
      ++produced;
      phase += q->rate;
    }
    if (commit) b->position = pos;
    if (pos < b->frames) break;
    head = (head + 1) % LUNA_PCM_BUFFERS;
    --count;
  }
  if (commit) {
    q->retired += q->count - count;
    q->count = count;
    q->head = head;
    q->phase = phase;
  }
  return produced;
}

static inline unsigned luna_pcm_mix(struct luna_pcm_queue *q, int32_t *mix, unsigned frames,
                                    unsigned output_rate, unsigned output_channels)
{
  return luna_pcm_render(q, mix, frames, output_rate, output_channels, 1.0f, 1);
}

/* ---- guest RAM profile -------------------------------------------------- *
 *
 * What ActivityManager.getMemoryInfo() and /proc/meminfo tell the app it is
 * running on.  It lived in a header of its own, which bought nothing: the
 * three translation units that read it (arm_exec.cpp, jni_stubs.c,
 * dvm_runtime.c) all include this one already.
 *
 * Env (all optional):
 *   LUNARIA_MEM_TOTAL_MB      — total RAM advertised (default 6144 = 6 GiB)
 *   LUNARIA_MEM_AVAIL_MB      — available RAM (default ~5/6 of total)
 *   LUNARIA_MEM_THRESHOLD_MB  — low-memory threshold (default 48)
 *   LUNARIA_MEM_FREE_MB       — MemFree in /proc/meminfo (default ~2/3 avail)
 *
 * The 32-bit guest VA space is still ~4 GiB, so mmap arenas cannot back a full
 * 6 GiB mapping; the reported size drives Unity's heuristics while
 * LUNARIA_HEAP_MB / the MMAP2 layout control actual allocation. */
static inline long lunaria_env_long(const char *name, long def)
{
  const char *e = getenv(name);
  if (!e || !e[0])
    return def;
  char *end = NULL;
  long v = strtol(e, &end, 0);
  return (end != e) ? v : def;
}

/* Guest addresses are unsigned 32-bit values even on Windows, whose host
 * long is signed 32-bit. In particular 0xF0000000 must not become LONG_MAX. */
static inline uint32_t lunaria_env_u32(const char *name, uint32_t def)
{
  const char *e = getenv(name);
  if (!e || !*e) return def;
  char *end = NULL;
  unsigned long long value = strtoull(e, &end, 0);
  return end != e && value <= UINT32_MAX ? (uint32_t)value : def;
}

/* Clamp phone-class totals into a sane range for the emulator. */
static inline long lunaria_mem_total_mb(void)
{
  long mb = lunaria_env_long("LUNARIA_MEM_TOTAL_MB", 6144);
  if (mb < 512)
    mb = 512;
  if (mb > 16384)
    mb = 16384;
  return mb;
}

static inline long lunaria_mem_avail_mb(void)
{
  long mb = lunaria_env_long("LUNARIA_MEM_AVAIL_MB", 0);
  if (mb <= 0)
    mb = lunaria_mem_total_mb() * 5 / 6;
  if (mb < 256)
    mb = 256;
  if (mb > lunaria_mem_total_mb())
    mb = lunaria_mem_total_mb();
  return mb;
}

static inline long lunaria_mem_free_mb(void)
{
  long mb = lunaria_env_long("LUNARIA_MEM_FREE_MB", 0);
  if (mb <= 0)
    mb = lunaria_mem_avail_mb() * 2 / 3;
  if (mb < 128)
    mb = 128;
  if (mb > lunaria_mem_avail_mb())
    mb = lunaria_mem_avail_mb();
  return mb;
}

static inline long lunaria_mem_threshold_mb(void)
{
  long mb = lunaria_env_long("LUNARIA_MEM_THRESHOLD_MB", 48);
  if (mb < 8)
    mb = 8;
  return mb;
}

static inline uint64_t lunaria_mem_total_bytes(void)
{
  return (uint64_t)lunaria_mem_total_mb() * 1024ull * 1024ull;
}

static inline uint64_t lunaria_mem_avail_bytes(void)
{
  return (uint64_t)lunaria_mem_avail_mb() * 1024ull * 1024ull;
}

static inline uint64_t lunaria_mem_threshold_bytes(void)
{
  return (uint64_t)lunaria_mem_threshold_mb() * 1024ull * 1024ull;
}

static inline uint64_t lunaria_mem_total_kb(void)
{
  return (uint64_t)lunaria_mem_total_mb() * 1024ull;
}

static inline uint64_t lunaria_mem_avail_kb(void)
{
  return (uint64_t)lunaria_mem_avail_mb() * 1024ull;
}

static inline uint64_t lunaria_mem_free_kb(void)
{
  return (uint64_t)lunaria_mem_free_mb() * 1024ull;
}

/*
 * Detect whether the ELF at `path` is an ARM 32-bit shared object.
 * Returns 1 if ARM, 0 otherwise.
 */
int arm_elf_is_arm32(const char *path);

/*
 * Load and execute an ARM 32-bit JNI library under dynarmic emulation.
 *
 * Loads all PT_LOAD segments, resolves dynamic imports to SVC trampolines,
 * calls JNI_OnLoad, and registers native methods into `jvm`.
 *
 * Returns the JNI version returned by JNI_OnLoad, or -1 on error.
 */
int arm_exec_jni_onload(const char *path, struct jvm *jvm);

/*
 * Call an ARM native method previously registered via RegisterNatives.
 * `fn_va` is the ARM virtual address of the function.
 * `args`  is the jvalue array (A-variant of the JNI call).
 * `ret`   receives the return value as a jvalue.
 *
 * The caller is responsible for marshalling the correct argument types.
 * Returns 0 on success, -1 if no ARM execution context is active.
 */
int arm_exec_call_native(uint32_t fn_va, JNIEnv *env, jobject obj,
                         const jvalue *args, int nargs, jvalue *ret);

/* Look up the ARM virtual address of a native method registered via RegisterNatives.
 * Returns 0 if no ARM context is active or the method is not found. */
uint32_t arm_exec_lookup_native(const char *klass, const char *method);

/* Like arm_exec_lookup_native but also fills `sig_out` (up to sig_max bytes)
 * with the JNI signature string of the registered method. */
uint32_t arm_exec_lookup_native_sig(const char *klass, const char *method,
                                    char *sig_out, int sig_max);

/* Look up a loaded ELF export by name (e.g. "mono_file_map_override").
 * Returns the guest VA from the first library that exported it, or 0. */
uint32_t arm_exec_lookup_export(const char *sym);

/* Call an ARM function with up to 4 register arguments (r0–r3).
 * Returns the value of r0 after the call. */
int arm_exec_call(uint32_t fn_va, uint32_t r0, uint32_t r1,
                  uint32_t r2, uint32_t r3);

/* arm_exec_call + AAPCS スタック渡し引数 2 個 (JNI の 5 個目以降の引数)。
 * nativeResize(IIII) など、レジスタ 4 本に収まらないシグネチャ用。 */
int arm_exec_call6(uint32_t fn_va, uint32_t r0, uint32_t r1,
                   uint32_t r2, uint32_t r3, uint32_t stk0, uint32_t stk1);

/* 任意個数の 32bit 引数で ARM 関数を呼ぶ (AAPCS: r0-r3 + スタック)。
 * nativeSetGlobalActivity(ZZLjava/lang/String;Ljava/lang/String;ZLjava/lang/String;)
 * のように引数が 8 個ある JNI ネイティブ用。 */
int arm_exec_calln(uint32_t fn_va, const uint32_t *args, int nargs);

/* arm_exec_lookup_native と同じだが、オーバーロード時の long-form
 * (Java_Cls_method__SIG) 解決のために JNI シグネチャを渡せる。 */
uint32_t arm_exec_lookup_native_isig(const char *klass, const char *method,
                                     const char *sig);

/* Like arm_exec_call but with no tick limit.  Use for calls that MUST run to
 * completion — abandoning them mid-execution (e.g. mid-PlayerLoop) leaves
 * guest state inconsistent.  The caller must ensure the function terminates. */
int arm_exec_call_unlimited(uint32_t fn_va, uint32_t r0, uint32_t r1,
                            uint32_t r2, uint32_t r3);

/* Return the ARM virtual address used as JNIEnv* (ENV_SLOT_BASE),
 * or 0 if no ARM context is active. */
uint32_t arm_exec_env_va(void);

/* Poll GLFW events (call from the render loop). */
void arm_exec_glfw_poll(void);
/* Host input only, and only on the window owner, while execution is paused. */
void arm_exec_pause_poll(void);
int arm_exec_host_ui_thread(void);
/* Dispatch main-Looper NDK frame callbacks from the framework frame pump. */
void arm_exec_main_choreographer_tick(void);
void arm_exec_service_host_ui(void);

/* GL_VENDOR / GL_RENDERER / GL_VERSION / GL_SHADING_LANGUAGE_VERSION /
 * GL_EXTENSIONS of the host GL, cached while a context was current so Java-side
 * callers on context-less threads get the same answer a device would give.
 * NULL for anything else. */
const char *arm_exec_gl_string(unsigned name);

/* Host EGL for the Java android.opengl.EGL14 binding (src/dvm/dvm_runtime.c).
 * Android drives one EGL from both its native and its Java API; these are the
 * same operations the guest's EGL SVCs perform, in the same guest handle
 * space, so a context Java makes current is the one the scheduler restores for
 * that thread.  Handles: 0 is EGL_NO_*, everything else is opaque. */
uint32_t arm_exec_egl_get_display(void);
int      arm_exec_egl_initialize(int32_t *major, int32_t *minor);
int      arm_exec_egl_terminate(void);
int      arm_exec_egl_get_configs(uint32_t *out, int max, int32_t *num);
uint32_t arm_exec_egl_create_pbuffer_config(uint32_t config, const int32_t *attribs);
int      arm_exec_egl_choose_config(const int32_t *attribs, uint32_t *out,
                                    int max, int32_t *num);
uint32_t arm_exec_egl_create_context(uint32_t share, const int32_t *attribs);
uint32_t arm_exec_egl_create_pbuffer_surface(void);
uint32_t arm_exec_egl_create_context_config(uint32_t config, uint32_t share, const int32_t *attribs);
uint32_t arm_exec_egl_create_window_surface(uint32_t config, const int32_t *attribs);
int      arm_exec_egl_make_current(uint32_t draw, uint32_t read, uint32_t ctx);
int      arm_exec_egl_destroy_context(uint32_t ctx);
int      arm_exec_egl_destroy_surface(uint32_t surface);
int      arm_exec_egl_present_surface(uint32_t surface);
const char *arm_exec_egl_query_string(int name);
uint32_t arm_exec_egl_get_current_context(void);
uint32_t arm_exec_egl_get_current_display(void);
uint32_t arm_exec_egl_get_current_surface(void);
int      arm_exec_egl_query_context(uint32_t ctx, int attr, int32_t *value);
int      arm_exec_egl_get_config_attrib(uint32_t cfg, int attr, int32_t *value);
int      arm_exec_egl_get_error(void);
/* android::DrmFactory of the platform Widevine plugin: is `uuid` (16 bytes, big-endian) a supported
 * crypto scheme, and with `mime` (may be NULL) a supported content type. */
int      arm_exec_drm_is_scheme_supported(const uint8_t uuid[16], const char *mime);

/* One argument of an android::DrmPlugin member call (see arm_exec_drm_invoke).
 * kind: 's' String8 const& (s), 'v' Vector<uint8_t> const& (p, n), 'V' Vector<uint8_t>& out (out, outn;
 * malloc'd, the caller frees), 'S' String8& out (sout, smax), 'i' int32 by value (i), 'I' int32* out (iout),
 * 'z' bool& out (iout), 'k' empty KeyedVector<String8,String8> const&. */
struct drm_arg {
  char kind;
  const char *s;
  const uint8_t *p;
  size_t n;
  int32_t i;
  uint8_t **out;
  size_t *outn;
  char *sout;
  size_t smax;
  int32_t *iout;
};
/* Create / destroy the plugin's android::DrmPlugin for a scheme UUID (0 on success). */
int      arm_exec_drm_open(const uint8_t uuid[16], uint64_t *plugin);
void     arm_exec_drm_close(uint64_t plugin);
/* Call an exported WVDrmPlugin member by mangled name; returns its status_t. */
int      arm_exec_drm_invoke(uint64_t plugin, const char *sym, struct drm_arg *args, int nargs);

/* Overlay (and any other host path) that calls eglMakeCurrent itself must
 * drop the scheduler's binding ledger, or the next slice would restore from
 * a stale handle.  After restoring the guest binding, call
 * arm_exec_egl_note_current instead so the next slice skips eglMakeCurrent. */
void     arm_exec_egl_invalidate_current(void);
void     arm_exec_egl_note_current(void *egl_ctx, void *egl_draw_surf);

/* Upload decoded RGBA into a guest GL_TEXTURE_2D on the current context. */
void     arm_exec_upload_texture_rgba(int tex, const uint8_t *rgba, int w, int h);

/* Read one packaged asset by the name AssetManager.open() takes (relative to
 * assets/, or an absolute path the engine also feeds to AAssetManager).
 * Returns a malloc'd buffer the caller frees, or NULL when there is no such
 * asset.  This is the same lookup the native AAsset path uses — APK, split
 * APKs, OBB and the staged files tree. */
void arm_exec_audio_service(void);
unsigned char *arm_exec_asset_read(const char *name, size_t *len);
/* Read a classpath resource from the package root.  Unlike the asset helper
 * this does not prepend assets/ or search OBB/files trees. */
unsigned char *arm_exec_class_resource_read(const char *name, size_t *len);
/* Caller owns the descriptor. Compressed package members have no FD span. */
int arm_exec_asset_open_fd(const char *name,int64_t *start,int64_t *length);
/* Decode a whole Ogg Vorbis stream to interleaved 16-bit PCM.  On success
 * returns 1 and a malloc'd buffer of `*frames` frames (free() it); 0 when the
 * bytes are not decodable Vorbis. */
int arm_exec_vorbis_decode(const unsigned char *data, size_t len, int *channels,
                           int *rate, short **pcm, size_t *frames);
/* Immediate asset children (files and directories), sorted and deduplicated.
 * Both the array and its names are allocated with malloc; caller frees them. */
char **arm_exec_asset_list(const char *name, size_t *count);
/* Read a named member from a guest-visible zip/jar/apk.  Unlike the asset
 * helper this honours the archive argument and does not add assets/ prefixes. */
unsigned char *arm_exec_zip_read(const char *archive, const char *name,
                                 size_t *len);
/* The same member, mapped read-only for the life of the process, when it is
 * installed unpacked; NULL when only arm_exec_zip_read() can supply it. */
const unsigned char *arm_exec_apk_map(const char *archive, const char *name,
                                      size_t *len);

/* Central-directory metadata, without inflating the member. Returns 1 if found. */
struct arm_zip_metadata {
  uint64_t size, compressed_size;
  uint32_t crc;
  uint16_t method;
};
int arm_exec_zip_metadata(const char *archive, const char *name,
                          struct arm_zip_metadata *out);

/* Names and metadata of every member in one pass, in central-directory order.
 * Returns malloc'd names (free each, then the array) and fills *meta (malloc'd,
 * `count` items); NULL on failure. */
char **arm_exec_zip_entries(const char *archive, struct arm_zip_metadata **meta, size_t *count);

/* The member names of a zip/jar/apk, malloc'd array of malloc'd strings. */
char **arm_exec_zip_list(const char *archive, size_t *count);

/* Dump current framebuffer to PPM.  path may be NULL → /tmp/lunaria_NNNN.ppm.
 * Returns 1 on success.  Also: F12 in the window, or `touch /tmp/lunaria-shot`. */
int arm_exec_screenshot(const char *path);

/* Framebuffer / window size (LUNARIA_WIDTH / LUNARIA_HEIGHT, default 1024x768,
 * or the device panel scaled by LUNARIA_SCALE if that or LUNARIA_DEVICE_SCREEN_*
 * is set — see lunaria_screen() in src/jvm/jni_stubs.c). */
int arm_exec_fb_width(void);
/* The space arm_exec_touch_push() works in: the view the application asked for. */
void arm_exec_view_size(int *w, int *h);
/* NativeWindow buffer geometry can differ from the display's dimensions. */
bool arm_exec_native_window_size(uint64_t window, int *width, int *height);
void arm_exec_native_window_ref(uint64_t window, int delta);
/* Resolves an absolute guest path into the host path it names, applying the
 * guest's filesystem namespace (Android roots, external storage, app data).
 * Returns `path` itself when no rewrite applies, otherwise `buf`.  Callers
 * that touch the host filesystem on the guest's behalf must go through this:
 * without it an Android path such as "/etc" aliases the host's. */
const char *arm_exec_map_guest_path(const char *path, char *buf, size_t bufsz);
/* Project a staged host path into the Android namespace before publishing it
 * through framework APIs. Unknown paths are returned unchanged. */
const char *arm_exec_unmap_host_path(const char *path,char *buf,size_t bufsz);
const char *arm_exec_canonical_guest_path(const char *path,char *buf,size_t bufsz);
/* Read the emulated process environment.  This deliberately does not expose
 * the launcher's host environment to Java or guest libc.  The returned
 * pointer remains owned by the emulator and is copied by callers. */
const char *arm_exec_guest_getenv(const char *name);
/* Allocated NULL-terminated K=V snapshot; caller frees strings and array. */
char **arm_exec_guest_environ_snapshot(void);
/* Write the emulated process environment; the guest's getenv and `environ`
 * see the change.  Return 0, or -EINVAL for an empty name or one with '='. */
int arm_exec_guest_setenv(const char *name, const char *value, int overwrite);
int arm_exec_guest_unsetenv(const char *name);
/* The locale the emulated device is configured in, as two-letter language and
 * country (plus NUL).  One answer for the whole process: the VM's
 * java.util.Locale default and AConfiguration must not disagree, or an app
 * that reads both concludes the device is lying.  See arm_exec.cpp. */
void arm_exec_device_locale(char *lang2, char *country2);
const char *arm_exec_device_timezone(void);
void arm_exec_timezone_lock(void);
void arm_exec_timezone_unlock(void);

/* Give a host thread interpreting java.lang.Thread its own Android pthread
 * identity while it calls back through JNI into guest native code. */
void arm_exec_dvm_thread_attach(void);
void arm_exec_dvm_thread_detach(void);
/* Update an attached Java task; runnable < 0 leaves its state unchanged. */
void arm_exec_dvm_thread_update(uint64_t token, const char *name, int runnable);
/* Stable across engine migration; changes when a guest thread slot is reused.
 * The low byte of token - 1 identifies its slot (0..255). */
uint64_t arm_exec_jni_thread_token(void);
int arm_exec_jni_thread_alive(uint64_t token);
/* Create a JNI view into an existing direct buffer without taking ownership
 * of the underlying native storage. */
uint32_t arm_exec_direct_buffer_view(uint32_t source, uint64_t offset, uint64_t capacity);

/* Java Looper.prepare* and the NDK ALooper for a thread are one looper on a
 * device.  Call when the bytecode VM binds a Looper to the current thread so
 * ALooper_forThread() answers the same way. */
void arm_exec_alooper_mark_prepared(uint32_t tid);
void arm_exec_alooper_mark_current_prepared(void);
/* Nonblocking native FD delivery for Java Looper turns; call without GIL. */
int arm_exec_alooper_dispatch_main(void);
int arm_exec_alooper_dispatch_current(void);
/* A VM wait inside JNI occupies the worker until its Java frame returns. */
void arm_exec_worker_wait(int entering);
void arm_exec_alooper_watch_current(uintptr_t channel);
void arm_exec_alooper_unwatch_current(void);

/* Reports a guest operation that destroys something under a directory lunaria
 * staged — the extracted expansion, or the app's data.  Those are the two
 * trees the emulator cannot rebuild for free, so their removal is an event to
 * see happen rather than to deduce later from an empty directory. */
void arm_exec_note_destructive(const char *what, const char *host_path,
                               const char *dest);

/* AndroidManifest meta-data for the bytecode VM's ApplicationInfo.metaData
 * Bundle.  Returns 0 when absent, else the value kind ('Z','I','F' in *iv or
 * 'L' in *sv).  'F' supplies the IEEE-754 float bits in *iv. */
int arm_exec_apk_meta(const char *key, int32_t *iv, const char **sv);
int arm_exec_apk_component_meta(const char *component, const char *key, int32_t *iv, const char **sv);
const char *arm_exec_apk_meta_keys(void);
/* meta-data nested under one <service>/<activity>/<receiver>/<provider>,
 * keyed by the component's dotted class name.  Same ';' encoding as
 * arm_exec_apk_meta_keys(); empty when that component declares none. */
const char *arm_exec_apk_component_meta_keys(const char *component);
/* The audio output the emulator actually presents, as AudioManager reports it
 * (PROPERTY_OUTPUT_FRAMES_PER_BUFFER / PROPERTY_OUTPUT_SAMPLE_RATE).  An app
 * that asks Java for these must get the same numbers the OpenSL ES pump runs
 * at, or it sizes its mixer for a device that is not here. */
void arm_exec_audio_output_params(int32_t *frames_per_buffer, int32_t *rate);
/* The package version from the <manifest> element (PackageInfo.versionCode /
 * versionName).  Never yields 0 or NULL — see the definition. */
void arm_exec_apk_version(int32_t *code, const char **name);
/* Who this process is, as Android would answer it.
 *
 * One process has one pid and one uid, and every API that reports them has to
 * agree: native getpid(), /proc/<pid>/status, Process.myPid(),
 * ActivityManager.RunningAppProcessInfo.pid and ApplicationInfo.uid are all
 * the same two numbers on a device.  They were not here -- the bytecode side
 * was handing out the *host* process's pid and uid, so the app appeared to be
 * running as root under a pid the guest's own getpid() had never heard of. */
int arm_exec_guest_pid(void);
int arm_exec_java_spawn(const char *const *argv, int argc, const char *cwd);
int arm_exec_java_child(int tid, int terminate);
#ifdef _WIN32
int arm_exec_local_connect(const char *path);
#endif
int arm_exec_guest_tid(void);
int arm_exec_thread_priority(int set, int tid, int nice);
int arm_exec_guest_is_64bit(void);
int arm_exec_guest_uid(void);
/* Bounded C11 reader for ResTable_map_entry. No allocation or aligned reads. */
static inline uint16_t arsc_u16(const uint8_t *p)
{
  return (uint16_t)((uint16_t)p[0] | (uint16_t)p[1] << 8);
}
static inline uint32_t arsc_u32(const uint8_t *p)
{
  return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
struct arsc_bag_view {
  const uint8_t *maps;
  uint32_t count, parent;
};
typedef int (*arsc_score_fn)(const uint8_t *, size_t, uint8_t);
struct arsc_entry_view {
  const uint8_t *entry;
  size_t available;
  int score;
};
/* One RES_TABLE_TYPE chunk: pick the entry for `id` (when this chunk holds its
 * type) and keep it if its configuration scores at least as well as the best
 * so far.  Returns -1 for a malformed chunk, 0 otherwise. */
static inline int arsc_type_chunk(const uint8_t *b, size_t j, uint32_t ts, uint16_t th,
                                  uint32_t id, uint8_t orientation, arsc_score_fn score_config,
                                  int *best, int *found, struct arsc_entry_view *out)
{
  uint32_t count = arsc_u32(b+j+12), start = arsc_u32(b+j+16);
  uint32_t entry = id & 65535, off = UINT32_MAX;
  uint8_t flags = b[j+9];
  size_t width = (flags & 2) ? 2 : 4;
  if (start < th || start > ts || count > (start-th)/width) return -1;
  const uint8_t *indices = b+j+th;
  if (flags & 1) {
    if (flags & 2) return -1;
    /* Sparse indices are sorted; binary search keeps lookup bounded. */
    uint32_t lo=0, hi=count;
    while (lo < hi) {
      uint32_t mid=lo+(hi-lo)/2;
      if (arsc_u16(indices+mid*4) < entry) lo=mid+1;
      else hi=mid;
    }
    if (lo < count && arsc_u16(indices+lo*4) == entry)
      off=(uint32_t)arsc_u16(indices+lo*4+2)*4;
  } else if (entry < count) {
    if (flags & 2) {
      uint16_t v=arsc_u16(indices+entry*2);
      if (v != 65535) off=(uint32_t)v*4;
    } else off=arsc_u32(indices+entry*4);
  }
  if (off != UINT32_MAX) {
    if (off > ts-start || ts-start-off < 8) return -1;
    const uint8_t *e=b+j+start+off;
    size_t available=ts-start-off;
    uint16_t eh=arsc_u16(e);
    if (eh < 8 || eh > available) return -1;
    int score=score_config ? score_config(b+j+20,th-20,orientation) : 0;
    if (score >= 0 && score >= *best) {
      *best=score;
      *found=1;
      out->entry=e;
      out->available=available;
      out->score=score;
    }
  }
  return 0;
}

static inline int arsc_find_entry(const uint8_t *b, size_t n, uint32_t id,
                                  uint8_t orientation, arsc_score_fn score_config,
                                  struct arsc_entry_view *out)
{
  if (!b || n < 12 || arsc_u16(b) != 2) return 0;
  uint32_t table_size = arsc_u32(b + 4);
  uint16_t table_header = arsc_u16(b + 2);
  if (table_size > n || table_size < 12 || table_header < 12 || table_header > table_size) return 0;
  n = table_size;
  int best = -1, found = 0;
  for (size_t i = table_header; n - i >= 8;) {
    uint32_t size = arsc_u32(b+i+4);
    uint16_t header = arsc_u16(b+i+2);
    if (size < 8 || size > n-i || header < 8 || header > size) return 0;
    if (arsc_u16(b+i) == 0x200 && header >= 284 && arsc_u32(b+i+8) == (id >> 24)) {
      uint32_t type_offset = header >= 288 ? arsc_u32(b+i+284) : 0;
      size_t end = i + size;
      for (size_t j = i+header; end-j >= 8;) {
        uint32_t ts = arsc_u32(b+j+4);
        uint16_t th = arsc_u16(b+j+2);
        if (ts < 8 || ts > end-j || th < 8 || th > ts) return 0;
        if (arsc_u16(b+j) == 0x201 && th >= 20 &&
            (uint32_t)b[j+8] + type_offset == ((id >> 16) & 255)) {
          if (arsc_type_chunk(b,j,ts,th,id,orientation,score_config,&best,&found,out) < 0)
            return 0;
        }
        j+=ts;
      }
    }
    i+=size;
  }
  return found;
}

/* A table is walked once to list its type chunks by (package, type); a lookup
 * then touches only the configurations of that one type instead of every
 * chunk in the table (the framework table alone is tens of megabytes, and a
 * view inflates thousands of attributes). */
struct arsc_type_ref {
  uint32_t key, size;
  size_t off;
  uint16_t header;
};
struct arsc_index {
  struct arsc_type_ref *refs;
  size_t count;
  int ok;
};
static inline int arsc_type_ref_cmp(const void *x, const void *y)
{
  const struct arsc_type_ref *a=(const struct arsc_type_ref *)x, *c=(const struct arsc_type_ref *)y;
  if (a->key != c->key) return a->key < c->key ? -1 : 1;
  return a->off < c->off ? -1 : a->off > c->off;
}
static inline void arsc_index_free(struct arsc_index *idx)
{
  free(idx->refs);
  idx->refs=NULL;
  idx->count=0;
  idx->ok=0;
}
/* Same structural checks as arsc_find_entry; a table it rejects gets ok == 0
 * and arsc_find_entry_indexed falls back to the linear walk. */
static inline void arsc_index_build(const uint8_t *b, size_t n, struct arsc_index *idx)
{
  size_t cap=0;
  idx->refs=NULL;
  idx->count=0;
  idx->ok=0;
  if (!b || n < 12 || arsc_u16(b) != 2) return;
  uint32_t table_size = arsc_u32(b + 4);
  uint16_t table_header = arsc_u16(b + 2);
  if (table_size > n || table_size < 12 || table_header < 12 || table_header > table_size) return;
  n = table_size;
  for (size_t i = table_header; n - i >= 8;) {
    uint32_t size = arsc_u32(b+i+4);
    uint16_t header = arsc_u16(b+i+2);
    if (size < 8 || size > n-i || header < 8 || header > size) goto bad;
    if (arsc_u16(b+i) == 0x200 && header >= 284 && arsc_u32(b+i+8) <= 255) {
      uint32_t type_offset = header >= 288 ? arsc_u32(b+i+284) : 0;
      size_t end = i + size;
      for (size_t j = i+header; end-j >= 8;) {
        uint32_t ts = arsc_u32(b+j+4);
        uint16_t th = arsc_u16(b+j+2);
        if (ts < 8 || ts > end-j || th < 8 || th > ts) goto bad;
        if (arsc_u16(b+j) == 0x201 && th >= 20 && (uint32_t)b[j+8] + type_offset <= 255) {
          if (idx->count == cap) {
            size_t nc = cap ? cap*2 : 1024;
            struct arsc_type_ref *r = (struct arsc_type_ref *)realloc(idx->refs, nc*sizeof *r);
            if (!r) goto bad;
            idx->refs=r;
            cap=nc;
          }
          idx->refs[idx->count++] = (struct arsc_type_ref) {
            .key = arsc_u32(b+i+8) << 8 | ((uint32_t)b[j+8] + type_offset),
            .size = ts, .off = j, .header = th
          };
        }
        j+=ts;
      }
    }
    i+=size;
  }
  qsort(idx->refs, idx->count, sizeof *idx->refs, arsc_type_ref_cmp);
  idx->ok=1;
  return;
bad:
  arsc_index_free(idx);
}
static inline int arsc_find_entry_indexed(const struct arsc_index *idx,
    const uint8_t *b, size_t n, uint32_t id,
    uint8_t orientation, arsc_score_fn score_config,
    struct arsc_entry_view *out)
{
  if (!idx || !idx->ok) return arsc_find_entry(b,n,id,orientation,score_config,out);
  uint32_t key = (id >> 24) << 8 | ((id >> 16) & 255);
  size_t lo=0, hi=idx->count;
  while (lo < hi) {
    size_t mid=lo+(hi-lo)/2;
    if (idx->refs[mid].key < key) lo=mid+1;
    else hi=mid;
  }
  int best=-1, found=0;
  for (; lo < idx->count && idx->refs[lo].key == key; ++lo) {
    const struct arsc_type_ref *r=&idx->refs[lo];
    if (arsc_type_chunk(b,r->off,r->size,r->header,id,orientation,score_config,&best,&found,out) < 0)
      return 0;
  }
  return found;
}

static inline int arsc_find_bag(const uint8_t *b, size_t n, uint32_t id,
                                uint8_t orientation, arsc_score_fn score_config,
                                struct arsc_bag_view *out)
{
  struct arsc_entry_view view;
  if (!arsc_find_entry(b,n,id,orientation,score_config,&view)) return 0;
  const uint8_t *e=view.entry;
  uint16_t eh=arsc_u16(e), ef=arsc_u16(e+2);
  if (!(ef & 1) || eh < 16) return 0;
  uint32_t maps=arsc_u32(e+12);
  if (maps > (view.available-eh)/12) return 0;
  for (uint32_t k=0; k<maps; ++k)
    if (arsc_u16(e+eh+k*12+4) != 8) return 0;
  out->maps=e+eh;
  out->count=maps;
  out->parent=arsc_u32(e+8);
  return 1;
}

/* resources.arsc name/value lookup used by android.content.res.Resources. */
uint32_t arm_exec_apk_resource_id(const char *type, const char *name);
uint32_t arm_exec_framework_resource_id(const char *type, const char *name);
/* The type and entry name of a resource id (1), or 0 when it has none here. */
int arm_exec_apk_resource_name(uint32_t id, char *type, size_t type_cap,
                               char *entry, size_t entry_cap);
/* Value lookup returns the Res_value type, 'L' for a borrowed UTF-8 string,
 * or 0 if absent.  Preserve the type: dimensions are not integer literals. */
int arm_exec_apk_resource_value(uint32_t id, int32_t *iv, const char **sv);
/* Compiled string style, inclusive UTF-16 bounds. tag is borrowed; 1 span,
 * 0 end/unstyled, -1 malformed. No text or APK modification. */
int arm_exec_apk_resource_span(uint32_t id, size_t index, const char **tag,
                               uint32_t *first, uint32_t *last);
/* String-array bag: 1 success (including empty), 0 missing/invalid, -1 OOM.
 * Caller frees *values; strings are borrowed from the loaded resource table. */
int arm_exec_apk_string_array(uint32_t id, const char ***values, size_t *count);
/* Sorted bag entries, including inherited values and unresolved reference IDs.
 * The caller frees entries; text is borrowed from the resource string pool. */
typedef struct {
  uint32_t key, data;
  int type;
  const char *text;
} ArmExecResourceValue;
int arm_exec_apk_resource_bag(uint32_t id, ArmExecResourceValue **entries, size_t *count);
/* Tests the selected entry itself, without resolving its parent or allocating. */
int arm_exec_apk_resource_is_bag(uint32_t id);
/* Resolve an attribute from a compiled style bag, following app-resource
 * parents.  Returns the Res_value data type, or 0 when absent. */
int arm_exec_apk_style_value(uint32_t style_id, uint32_t attr_id,
                             int32_t *iv, const char **sv);
int arm_exec_fb_height(void);

/* Touch input bridge (GLFW mouse → Android MotionEvent).
 * arm_exec_touch_next() pops the next queued sample into *out (required).
 * Returns 0 when the queue is empty.  arm_exec_touch_* accessors reflect the
 * last popped sample for diagnostics only — MotionEvent JNI getters must use
 * jvm_motion_event_view(), not these. */
typedef luna_touch_event ArmExecTouchEvent;

int       arm_exec_touch_next(ArmExecTouchEvent *out);

/* Key input for the Java UI.  While an Android window (an Activity or Dialog
 * with Views) has the keyboard, window-system keys are queued here instead of
 * the NDK input queue; the frame pump pops them into the focused window's
 * dispatchKeyEvent().  *action is 0 (down) or 1 (up).  Returns 0 when empty. */
int       arm_exec_java_key_next(int *action, int *keycode, int *meta, int *repeat);
int       arm_exec_touch_action(void);
float     arm_exec_touch_x(void);
float     arm_exec_touch_y(void);
long long arm_exec_touch_time(void);
long long arm_exec_touch_down_time(void);
void      arm_exec_touch_push(int action, float x, float y);
/* Host pointer buttons: 0=left, 1=middle, 2=right; surface coordinates. */
void      arm_exec_pointer_button(int button, int down, float x, float y);

/* NDK input queue for NativeActivity titles (UE).  Creates the queue's pipe on
 * first call and returns the opaque AInputQueue* the guest will hand back to
 * AInputQueue_*; the caller publishes it to the native_app_glue as
 * android_app::pendingInputQueue and sends APP_CMD_INPUT_CHANGED. */
uint32_t  arm_exec_input_queue_handle(void);

/* The host clipboard, shared by the emulator's input method and the guest's
 * android.content.ClipboardManager — a device has one clipboard, so this is
 * it.  arm_exec_clipboard_get() returns a malloc'd UTF-8 string the caller
 * frees; it is never NULL. */
void  arm_exec_clipboard_set(const char *utf8);
char *arm_exec_clipboard_get(void);

/* Returns 1 if the GLFW window close button was pressed, 0 otherwise. */
int arm_exec_glfw_should_close(void);
void arm_exec_request_quit(void);

/* Host actions for the emulator's menu; callable from any thread, carried out
 * by the window thread.  The screenshot is the next presented frame, written
 * as PNG to path. */
void arm_exec_request_screenshot(const char *path);
void arm_exec_toggle_fullscreen(void);
int  arm_exec_is_fullscreen(void);
unsigned arm_exec_engine_count(void); /* engines in use; resolves "automatic" */
/* An Android key press (down then up), as a hardware key would send it. */
void arm_exec_android_key(int keycode);

/* Stop and join the A64 engine pool.  Call once the guest is finished and
 * before the process returns from main: the workers are host threads owned by
 * a static, and destroying a joinable std::thread calls std::terminate(). */
void arm_exec_shutdown_engines(void);
/* Stop new guest work and unwind active callbacks before joining Java host
 * threads. Keep engines and JNI alive until those threads have returned. */
void arm_exec_begin_shutdown(void);

/* Scheduler watchdog: names a guest thread or heap lock that is held by
 * something that will never release it.  Called from the pump loop. */
void arm_exec_watchdog_tick(void);

/* Run all pthread_create-queued ARM thread functions inline (up to 8 passes). */
void arm_exec_run_pending_threads(void);

/* Guest instructions retired by the cooperative scheduler so far (A32 + A64).
 * The host frame pump compares the value across a scheduler pass to tell "the
 * guest had work to do" from "every guest thread is parked"; see the pump
 * loops in loader.c. */
uint64_t arm_exec_sched_ticks(void);
/* Pre-create Mono generic JIT trampolines before initJni maps mscorlib. */
void arm_exec_ensure_mono_trampolines(void);

/* Alias: trampolines only (no host mono_jit_init_version). */
void arm_exec_ensure_mono_jit_init(void);

/* Register libunity machine.config + mono etc paths before mjiv. */
void arm_exec_prepare_mono_config(void);

/* Copy mono_get_root_domain into @0x3bd918 when Unity has inited Mono. */
void arm_exec_sync_mono_domain_slot(void);

/* Unity 4 GL thread job queue (ConcurrentLinkedQueue.add → executeGLThreadJobs). */
void arm_exec_gl_job_enqueue(uint32_t runnable_handle);
void arm_exec_drain_gl_thread_jobs(void);

/* Initialize the ARM execution context (JNI tables, stack, heap) without
 * loading any ELF.  Call this before arm_exec_load_library to pre-load
 * dependency libraries so their exports are visible when the main library
 * is patched. */
int arm_exec_context_init(struct jvm *jvm);

/* Load an additional ARM32 ELF shared library at `base_addr` into the current
 * ARM execution context. Exported symbols become available for cross-library
 * resolution. Calls JNI_OnLoad if present.
 * Call arm_exec_context_init first, then load dependencies before the main lib. */
int arm_exec_load_library(const char *path, uint32_t base_addr);

/* Initialize host EGL + GLES2 context and make it current.
 * Must be called before nativeRecreateGfxState so Unity's GL calls use a real context.
 * Returns 1 on success, 0 on failure. */
int arm_exec_host_egl_init(void);
/* Promote a component process when its first Activity needs a window. */
int arm_exec_host_activity_egl_init(void);
/* Main host thread only. Hiding an Activity window does not kill its Service. */
void arm_exec_host_window_visible(int visible);
int arm_exec_host_window_close_requested(void);

/* Call eglSwapBuffers on the host EGL surface (present the rendered frame). */
void arm_exec_egl_swap(void);

/* Read a 32-bit word from the ARM guest address space.
 * Returns 0 if the address is unmapped or no ARM context is active. */
uint32_t arm_exec_read32(uint32_t va);

/* Write a 32-bit word to the ARM guest address space (no-op if no context). */
void arm_exec_write32(uint32_t va, uint32_t val);

/* Bytes of guest heap consumed by the bump allocator (for leak diagnosis). */
uint32_t arm_exec_heap_used(void);

/* Present the boot / JIT status card once.  Safe during dex load (few SVCs):
 * opens the host window if needed and draws through the overlay's unshared
 * context.  No-op once the guest has presented its first frame. */
int arm_exec_boot_present(void);

/* How many times guest abort() has been called (mono g_assert, etc.). */
uint64_t arm_exec_guest_abort_count(void);
uint64_t arm_exec_guest_exit_count(void);
/* Process status after a non-child guest exit (valid when exit_count > 0). */
int arm_exec_guest_exit_status(void);

/* Consumes a pending SetDesiredViewSize change: returns 1 once per resize and
 * fills the width/height outputs with the new view size, so the pump can deliver the engine's
 * surfaceChanged notification. */
int arm_exec_take_view_resize(int *w, int *h);
/* Queue a host window resize for the main-thread event pump. */
void arm_exec_request_view_resize(int w, int h);

/* Return the directory of the main ARM library (set when arm_exec_jni_onload
 * is first called).  Used by libjvm-java.c findLibrary to return full paths. */
const char *arm_exec_get_main_lib_dir(void);

/* Set the APK process native-library directory without loading a library.
 * Android starts ordinary applications in Java and only loads native code
 * when System.loadLibrary() is reached; that startup path has no "main .so"
 * from which the directory could otherwise be inferred. */
void arm_exec_set_main_lib_dir(const char *dir);

/* Reset saved callee-saved registers (R4-R11) to zero.
 * Call after a run that may have corrupted ARM state (stack overflow / exception).
 * Prevents stale register values from being restored into the next JNI call. */
void arm_exec_reset_saved_regs(void);

/* Allocate `size` bytes in the guest heap.  Returns guest VA, or 0 on OOM. */
uint32_t arm_exec_malloc(uint32_t size);

/* Copy a host C string into guest memory (NUL-terminated).  Returns VA or 0. */
uint32_t arm_exec_strdup(const char *s);

/* Runtime file I/O through libartbase's guest ABI. Returns 0 when the guest
 * backend is unavailable, 1 on success, -1 on error. The caller frees *data. */
int arm_exec_runtime_read_file(const char *path, unsigned char **data, size_t *size);

/* Build a guest ANativeActivity (+ callbacks) for UE4 NativeActivity entry.
 * Returns the activity VA, or 0 on failure.  `clazz` is a jobject handle. */
uint32_t arm_exec_native_activity_create(uint32_t clazz_handle);

/* Ensure a fake ANativeWindow exists; return its guest VA (for onNativeWindowCreated). */
uint32_t arm_exec_native_window_va(void);

/* True if ANDROID_APK_FILE — the package path handed to the guest — contains
 * this zip entry.  Answers "is the expansion file inside the APK?" without
 * guessing from which env vars happen to be set. */
int arm_exec_apk_has_entry(const char *name);

/* The host path of that entry when the package was unpacked to a directory,
 * else NULL.  The widget layer resolves a drawable resource to an entry name
 * and needs a file the overlay's image loader can open.  Static buffer, valid
 * until the next call. */
const char *arm_exec_apk_entry_path(const char *name);

/* -------------------------------------------------------------------------
 * ARM64 (AArch64) execution engine — parallel to the ARM32 engine above.
 * All arm64_exec_* functions mirror their arm_exec_* counterparts but
 * operate on the A64 JIT (Dynarmic::A64::Jit) and load Elf64 binaries.
 * ---------------------------------------------------------------------- */

/* Detect whether the ELF at `path` is an AArch64 (arm64-v8a) shared object. */
int arm64_elf_is_arm64(const char *path);

/* Initialize the ARM64 execution context (JNI tables, stack, heap).
 * Must be called before arm64_exec_load_library or arm64_exec_jni_onload. */
int arm64_exec_context_init(struct jvm *jvm);
int arm64_exec_zygote_init(struct jvm *jvm);     /* package-independent part only; see arm64_exec_zygote_specialize */
int arm64_exec_zygote_specialize(void);          /* in the forked child, after its env names the package */

/* Load an additional ARM64 ELF shared library into the current A64 context.
 * `base_addr` == 0 → auto-place after previously loaded libraries. */
int arm64_exec_load_library(const char *path, uint64_t base_addr);
/* Map a zygote-preloaded runtime image without running it (see arm_exec.cpp). */
int arm64_exec_map_image(const char *path);
/* Map the installed AArch64 ELF interpreter and publish its load bias. */
int arm64_exec_map_interpreter(void);

/* The dynamic linker's DT_NEEDED walk for `path`, before `path` itself is
 * relocated: each dependency is loaded from beside `path` or, for a platform
 * library, from LUNARIA_SYSLIB_DIR.  Implemented by the loader (loader.c);
 * arm64_exec_load_library runs it for every load — the main library,
 * System.loadLibrary, System.load and dlopen alike. */
void arm64_loader_load_needed(const char *path);
bool arm_loader_load_needed(const char *path, bool elf64);
/* Dynamic-linker load: constructors, without Java's JNI_OnLoad notification. */
int arm_exec_link_library(const char *path);

/* The theme an Activity class starts with (its manifest android:theme, else
 * the application's), and whether a theme makes a floating window. */
uint32_t arm_exec_activity_theme(const char *cls);
/* The orientation (ActivityInfo.SCREEN_ORIENTATION_*) an Activity's manifest entry asks for; -1 when none. */
int arm_exec_activity_orientation(const char *cls);
/* An Activity that starts with a fixed orientation turns the display, as the window manager does. */
void lunaria_activity_apply_orientation(int orientation);
int arm_exec_theme_is_floating(uint32_t theme);

/* java.lang.System.load(filename): map the absolute path through the guest
 * ELF loader (APS2-aware).  Host/apkenv dlopen is a different ABI. */
int arm_exec_system_load(const char *path);

/* Load an ARM64 ELF and call JNI_OnLoad. Returns JNI version or -1. */
int arm64_exec_jni_onload(const char *path, struct jvm *jvm);

/* Call an ARM64 function with up to 4 register arguments (x0-x3). */
int64_t arm64_exec_call(uint64_t fn_va, uint64_t x0, uint64_t x1,
                        uint64_t x2, uint64_t x3);

/* A64: nativeResize etc. — first 8 args in x0–x7 (no stack needed for 6). */
int64_t arm64_exec_call6(uint64_t fn_va, uint64_t x0, uint64_t x1,
                         uint64_t x2, uint64_t x3, uint64_t x4, uint64_t x5);

/* AArch64 call with up to eight integer arguments (x0..x7).  UE4's
 * GameActivity natives take more than the six arm64_exec_call6 carries. */
int64_t arm64_exec_call8(uint64_t fn_va, const uint64_t *x, int n);

/* Like arm64_exec_call but with no tick limit. */
int64_t arm64_exec_call_unlimited(uint64_t fn_va, uint64_t x0, uint64_t x1,
                                  uint64_t x2, uint64_t x3);

/* Look up an exported symbol VA by name. Returns 0 if not found. */
uint64_t arm64_exec_lookup_export(const char *sym);

/* Look up a RegisterNatives-registered native method VA. */
uint64_t arm64_exec_lookup_native(const char *klass, const char *method);
/* Tell the A64 scheduler whether the engine itself runs on guest threads
 * (UE) or only its idle worker pool does (Unity).  See a64_thread_slice(). */
void arm64_exec_threads_run_engine(int on);

/* Like arm64_exec_lookup_native but also fills sig_out. */
uint64_t arm64_exec_lookup_native_sig(const char *klass, const char *method,
                                      char *sig_out, int sig_max);
/* Resolve the exact descriptor, including JNI's long overload name. */
uint64_t arm64_exec_lookup_native_isig(const char *klass, const char *method,
                                      const char *sig);

/* Return the A64 JNIEnv* guest VA (ENV_SLOT64_BASE). */
uint64_t arm64_exec_env_va(void);

/* Build and return an ANativeActivity guest struct for UE NativeActivity. */
uint64_t arm64_exec_native_activity_create(uint64_t clazz_handle);

/* Ensure a fake ANativeWindow exists; return its guest VA. */
uint64_t arm64_exec_native_window_va(void);

/* Read / write guest memory (64-bit addresses). */
uint32_t arm64_exec_read32(uint64_t va);
uint64_t arm64_exec_read64(uint64_t va);
void     arm64_exec_write32(uint64_t va, uint32_t val);
void     arm64_exec_write64(uint64_t va, uint64_t val);

/* True when read_fd/write_fd are the two ends of a pipe created for the
 * guest.  Pipe endpoints do not share an inode on every host (Darwin is one),
 * so NativeActivity lifecycle delivery must not infer this with fstat(). */
int arm_exec_guest_pipe_pair(int read_fd, int write_fd);

/* Allocate `size` bytes in the A64 guest heap. Returns guest VA or 0. */
uint64_t arm64_exec_malloc(uint64_t size);

/* Copy a host C string into A64 guest memory. Returns VA or 0. */
uint64_t arm64_exec_strdup(const char *s);

/* Initialize host EGL+GLES2 context (shared with A32 path). */
int arm64_exec_host_egl_init(void);

/* Poll GLFW events. */
void arm64_exec_glfw_poll(void);

/* Present host EGL surface. */
void arm64_exec_egl_swap(void);

/* Dump framebuffer to PPM. */
int arm64_exec_screenshot(const char *path);

/* Window dimensions. */
int arm64_exec_fb_width(void);
int arm64_exec_fb_height(void);

/* Touch input. */
void arm64_exec_touch_push(int action, float x, float y);

/* Run queued guest threads (cooperative scheduler). */
void arm64_exec_run_pending_threads(void);

/* GLFW window close requested? */
int arm64_exec_glfw_should_close(void);

/* Dump recent SVC ring for diagnostics. */
void arm64_exec_svc_ring_dump(void);
/* Print the calling guest thread's lr and frame-pointer chain on one line, tagged. */
void arm_exec_log_guest_chain(const char *tag);
/* Presents the guest itself drove through the EGL bridge.  The pump loop
 * watches this to notice that the guest has stopped producing frames. */
uint64_t arm_exec_guest_swap_count(void);

/*
 * Host calls: a guest-callable entry point for a host function, without an
 * SVC number of its own.
 *
 * Every trampoline runs the one SVC_HOSTCALL and carries, in the word after
 * its `ret`, the index of a descriptor: a function pointer and a word of data
 * for it.  Dispatch is that index and one indirect call — no switch, no symbol
 * table — and a new binding is a registration at run time, so there is no
 * number to pick and none to collide.  This is what a family of entry points
 * that is only known once a guest asks for it (Vulkan's hundreds of commands,
 * found through vkGetInstanceProcAddr) is built on.
 *
 * A64 guests only: the arguments are the AAPCS64 registers.
 */

/* The call as AAPCS64 made it.  Guest and host share an address space for
 * A64 (identity VA), so a pointer argument is a host pointer as it stands and
 * stack-passed arguments are 8-byte slots at `sp`. */
typedef struct HostCallArgs {
  uint64_t x[8];     /* x0..x7                                            */
  uint64_t v[8];     /* low 64 bits of v0..v7; filled for HOSTCALL_FLOATS */
  uint64_t sp;       /* guest SP at the call                              */
  uint64_t ret;      /* x0 on return                                      */
} HostCallArgs;

typedef void (*HostCallFn)(struct HostCallArgs *a, uintptr_t data);

enum {
  /* The function touches no emulator state: it runs without the ARM
   * execution lock.  Anything that may block (a driver wait, a present)
   * must have this, or every other engine stops while it waits. */
  HOSTCALL_LOCKFREE = 1u << 0,
  /* The function takes float arguments: read v0..v7 before the call. */
  HOSTCALL_FLOATS   = 1u << 1,
};

/* A new trampoline for `fn(args, data)`, as a guest VA, or 0 when guest
 * memory for it cannot be had.  `name` is kept for diagnostics and must stay
 * valid.  Each call makes a new trampoline; callers that bind a name more
 * than once keep their own map. */
uint64_t luna_host_call_tramp(const char *name, HostCallFn fn, uintptr_t data,
                              unsigned flags);

/* Declares host memory the guest may use directly — a Vulkan mapping, say —
 * in the guest's address-space table, so the SVCs that validate a guest
 * pointer accept it.  Only the pages not declared already are added. */
void arm64_exec_declare_host_range(uint64_t lo, uint64_t len);

/* luna_vulkan.c: the trampoline for a vk* name, as a guest VA, or 0 when
 * the Vulkan bridge is off (LUNARIA_VULKAN) or the host lacks the name. */
uint64_t luna_vk_symbol(const char *name);
bool luna_vk_available(void);

#ifdef __cplusplus
}
#endif

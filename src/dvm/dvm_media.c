/*
 * Copyright © 2026 Yuichiro Nakada / Project Lunaria
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

/*
 * See dvm_media.h.
 */

#include "dvm/dvm_media.h"
#include "lunaria_os.h"
#include "luna_media_codec.h"
#include "arm_exec.h"
#include <math.h>
#include <time.h>


#include <pthread.h>
#include <stdatomic.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#if defined(__SSE2__)
#include <emmintrin.h>
#if defined(__GNUC__) && (defined(__i386__) || defined(__x86_64__))
#include "thirdparty/cats_simd128.h"
#define LM_SSSE3 1
#endif
#endif

struct liq_image {
  union {
    struct liq_image *next;  /* queued */
    struct liq_queue *queue; /* acquired */
  };
  uint8_t *pixels;
  unsigned width, height;
  int64_t timestamp;
};
struct liq_queue {
  atomic_uint refs;
  pthread_mutex_t mutex;
  pthread_cond_t changed;
  struct liq_image *head, *tail;
  unsigned max_images, capacity, buffers, acquired;
  uint64_t sequence;
  bool closed;
  liq_notify_fn notify;
  void *notify_context;
};
static void image_free(struct liq_image *image)
{
  free(image->pixels);
  free(image);
}
static void discard_images(struct liq_image *image, const struct liq_image *stop)
{
  while (image != stop) {
    struct liq_image *next = image->next;
    image_free(image);
    image = next;
  }
}
struct liq_queue *liq_new(unsigned max_images, unsigned capacity)
{
  if (!max_images || capacity < max_images) return NULL;
  struct liq_queue *queue = calloc(1, sizeof *queue);
  if (!queue) return NULL;
  if (pthread_mutex_init(&queue->mutex, NULL)) {
    free(queue);
    return NULL;
  }
  if (pthread_cond_init(&queue->changed, NULL)) {
    pthread_mutex_destroy(&queue->mutex);
    free(queue);
    return NULL;
  }
  atomic_init(&queue->refs, 1);
  queue->max_images = max_images;
  queue->capacity = capacity;
  return queue;
}
void liq_ref(struct liq_queue *queue)
{
  if (queue) atomic_fetch_add_explicit(&queue->refs, 1, memory_order_relaxed);
}
void liq_unref(struct liq_queue *queue)
{
  if (!queue || atomic_fetch_sub_explicit(&queue->refs, 1, memory_order_acq_rel) != 1) return;
  discard_images(queue->head, NULL);
  pthread_mutex_destroy(&queue->mutex);
  pthread_cond_destroy(&queue->changed);
  free(queue);
}
void liq_close(struct liq_queue *queue)
{
  if (!queue) return;
  pthread_mutex_lock(&queue->mutex);
  if (queue->closed) {
    pthread_mutex_unlock(&queue->mutex);
    return;
  }
  queue->closed = true;
  struct liq_image *image = queue->head;
  queue->head = queue->tail = NULL;
  queue->buffers = queue->acquired;
  pthread_cond_broadcast(&queue->changed);
  if (queue->notify) queue->notify(queue->notify_context, queue->sequence, true);
  pthread_mutex_unlock(&queue->mutex);
  discard_images(image, NULL);
}
int liq_submit(struct liq_queue *queue, uint8_t **pixels, size_t bytes,
               unsigned width, unsigned height, int64_t timestamp_ns)
{
  if (!queue) return LIQ_INVALID_OBJECT;
  if (!pixels || !*pixels || !width || !height || width > SIZE_MAX / 4u / height ||
      bytes < (size_t)width * height * 4u) return LIQ_INVALID_PARAMETER;
  pthread_mutex_lock(&queue->mutex);
  int status = queue->closed ? LIQ_INVALID_OBJECT : queue->buffers >= queue->capacity ? LIQ_WOULD_BLOCK : LIQ_OK;
  struct liq_image *image = status == LIQ_OK ? malloc(sizeof *image) : NULL;
  if (status == LIQ_OK && !image) status = LIQ_NO_MEMORY;
  if (status == LIQ_OK) {
    image->next = NULL;
    image->pixels = *pixels;
    image->width = width;
    image->height = height;
    image->timestamp = timestamp_ns;
    if (queue->tail) queue->tail->next = image;
    else queue->head = image;
    queue->tail = image;
    ++queue->buffers;
    ++queue->sequence;
    *pixels = NULL;
    if (queue->notify) queue->notify(queue->notify_context, queue->sequence, false);
  }
  pthread_mutex_unlock(&queue->mutex);
  return status;
}
int liq_acquire(struct liq_queue *queue, bool latest, struct liq_image **out)
{
  if (!out) return LIQ_INVALID_PARAMETER;
  *out = NULL;
  if (!queue) return LIQ_INVALID_OBJECT;
  pthread_mutex_lock(&queue->mutex);
  int status = queue->closed ? LIQ_INVALID_OBJECT : queue->acquired >= queue->max_images ? LIQ_MAX_ACQUIRED : !queue->head ? LIQ_NO_BUFFER : LIQ_OK;
  if (status != LIQ_OK) {
    pthread_mutex_unlock(&queue->mutex);
    return status;
  }
  struct liq_image *first = queue->head;
  struct liq_image *image = first;
  /* acquireLatest needs room to temporarily acquire two images. */
  if (latest && first != queue->tail && queue->max_images - queue->acquired >= 2) {
    image = queue->tail;
    queue->buffers = queue->acquired + 1;
    pthread_cond_broadcast(&queue->changed);
  }
  queue->head = image->next;
  if (!queue->head) queue->tail = NULL;
  image->queue = queue;
  ++queue->acquired;
  liq_ref(queue);
  pthread_mutex_unlock(&queue->mutex);

  discard_images(first, image);
  *out = image;
  return status;
}
void liq_release(struct liq_image *image)
{
  if (!image) return;
  struct liq_queue *queue = image->queue;
  pthread_mutex_lock(&queue->mutex);
  --queue->acquired;
  --queue->buffers;
  pthread_cond_broadcast(&queue->changed);
  pthread_mutex_unlock(&queue->mutex);
  image_free(image);
  liq_unref(queue);
}
const uint8_t *liq_pixels(const struct liq_image *image) {
  return image ? image->pixels : NULL;
}
unsigned liq_width(const struct liq_image *image) {
  return image ? image->width : 0;
}
unsigned liq_height(const struct liq_image *image) {
  return image ? image->height : 0;
}
int64_t liq_timestamp(const struct liq_image *image) {
  return image ? image->timestamp : 0;
}
uint64_t liq_sequence(struct liq_queue *queue)
{
  if (!queue) return 0;
  pthread_mutex_lock(&queue->mutex);
  uint64_t sequence = queue->sequence;
  pthread_mutex_unlock(&queue->mutex);
  return sequence;
}
void liq_set_notify(struct liq_queue *queue, liq_notify_fn notify, void *context)
{
  if (!queue) return;
  pthread_mutex_lock(&queue->mutex);
  queue->notify = notify;
  queue->notify_context = notify ? context : NULL;
  if (notify) notify(context, queue->sequence, queue->closed);
  pthread_mutex_unlock(&queue->mutex);
}
int liq_wait_space(struct liq_queue *queue, unsigned timeout_ms)
{
  if (!queue) return LIQ_INVALID_OBJECT;
  struct timespec until;
  if (clock_gettime(CLOCK_REALTIME, &until)) return LIQ_INVALID_OBJECT;
  uint64_t ns = (uint64_t)until.tv_nsec + (uint64_t)timeout_ms * 1000000;
  until.tv_sec += (time_t)(ns / 1000000000);
  until.tv_nsec = (long)(ns % 1000000000);
  pthread_mutex_lock(&queue->mutex);
  while (!queue->closed && queue->buffers >= queue->capacity && timeout_ms) {
    if (pthread_cond_timedwait(&queue->changed, &queue->mutex, &until)) break;
  }
  int status = queue->closed ? LIQ_INVALID_OBJECT : queue->buffers >= queue->capacity ? LIQ_WOULD_BLOCK : LIQ_OK;
  pthread_mutex_unlock(&queue->mutex);
  return status;
}

/* ------------------------------------------------------------------------ *
 * openh264, through its C binding
 *
 * codec_api.h offers the vtable form for callers that are not C++; that is
 * what we declare here, so the emulator needs neither the headers nor a link
 * against the library.  The field order is the one openh264 has published
 * since 1.8 and the layout is checked against the decoder's own answers before
 * anything is read out of it (see decode_au).
 * ------------------------------------------------------------------------ */

typedef const struct ISVCDecoderVtbl *ISVCDecoder;

struct SSysMEMBuffer {
  int iWidth, iHeight, iFormat, iStride[2];
};

struct SBufferInfo {
  int iBufferStatus;
  unsigned long long uiInBsTimeStamp;
  unsigned long long uiOutYuvTimeStamp;
  union {
    struct SSysMEMBuffer sSystemBuffer;
  } UsrData;
  unsigned char *pDst[3];
};

struct SVideoProperty {
  unsigned int size;
  int eVideoBsType;
};

struct SDecodingParam {
  char *pFileNameRestructed;
  unsigned int uiCpuLoad;
  unsigned char uiTargetDqLayer;
  int eEcActiveIdc;
  bool bParseOnly;
  struct SVideoProperty sVideoProperty;
};

struct ISVCDecoderVtbl {
  long (*Initialize)(ISVCDecoder *, const struct SDecodingParam *);
  long (*Uninitialize)(ISVCDecoder *);
  int (*DecodeFrame)(ISVCDecoder *, const unsigned char *, int,
                     unsigned char **, int *, int *, int *);
  int (*DecodeFrameNoDelay)(ISVCDecoder *, const unsigned char *, int,
                            unsigned char **, struct SBufferInfo *);
  int (*DecodeFrame2)(ISVCDecoder *, const unsigned char *, int,
                      unsigned char **, struct SBufferInfo *);
  int (*FlushFrame)(ISVCDecoder *, unsigned char **, struct SBufferInfo *);
  int (*DecodeParser)(ISVCDecoder *, const unsigned char *, int, void *);
  int (*DecodeFrameEx)(ISVCDecoder *, const unsigned char *, int,
                       unsigned char *, int, int *, int *, int *, int *);
  long (*SetOption)(ISVCDecoder *, int, void *);
  long (*GetOption)(ISVCDecoder *, int, void *);
};

/* ERROR_CON_IDC: conceal a damaged slice from the frame before it rather than
 * dropping the picture — a stream that lost a packet keeps playing. */
#define LM_ERROR_CON_SLICE_COPY 2

static int (*lm_WelsCreateDecoder)(ISVCDecoder **);
static void (*lm_WelsDestroyDecoder)(ISVCDecoder *);

/* Where the openh264 binary can be: an explicit override, next to the running
 * lunaria (`make fetch-openh264` puts it in runtime/), the install directory,
 * or the system loader's own search. */
static void *openh264_dlopen(void)
{
  const char *env = getenv("LUNARIA_OPENH264");
  if (env && *env) return luna_os_library_open_local(env);

  char self[PATH_MAX];
  if (luna_os_resource_dir(self, sizeof self) == 0) {
    char path[PATH_MAX];
    if ((size_t)snprintf(path, sizeof path, "%s/runtime/%s",
                         self,
#ifdef _WIN32
                         "openh264.dll"
#elif defined(__APPLE__)
                         "libopenh264.dylib"
#else
                         "libopenh264.so"
#endif
                        ) < sizeof path) {
      void *h = luna_os_library_open_local(path);
      if (h) return h;
    }
  }

  static const char *const fallbacks[] = {
#ifdef _WIN32
    "openh264.dll",
    "libopenh264.dll",
#elif defined(__APPLE__)
    "/usr/local/lib/lunaria/libopenh264.dylib",
    "libopenh264.dylib",
#else
    "/usr/local/lib/lunaria/libopenh264.so",
    "libopenh264.so",
    "libopenh264.so.7",
#endif
  };
  for (size_t i = 0; i < sizeof fallbacks / sizeof *fallbacks; ++i) {
    void *h = luna_os_library_open_local(fallbacks[i]);
    if (h) return h;
  }
  return NULL;
}

/* True once the library is loaded and its two entry points resolved.  Reported
 * exactly once, so a run without it says so instead of going quiet. */
static bool openh264_ready(void)
{
  static int state = -1;
  if (state >= 0) return state == 1;

  void *h = openh264_dlopen();
  if (!h) {
    fprintf(stderr, "[media] no openh264: %s\n"
                    "[media] H.264 decoding is unavailable — run `make fetch-openh264`"
                    " or set LUNARIA_OPENH264\n", luna_os_library_error());
    state = 0;
    return false;
  }
  *(void **)&lm_WelsCreateDecoder = luna_os_library_symbol(h, "WelsCreateDecoder");
  *(void **)&lm_WelsDestroyDecoder = luna_os_library_symbol(h, "WelsDestroyDecoder");
  if (!lm_WelsCreateDecoder || !lm_WelsDestroyDecoder) {
    fprintf(stderr, "[media] openh264 loaded but WelsCreateDecoder is missing\n");
    state = 0;
    return false;
  }
  unsigned (*ver)(void) = NULL;
  *(void **)&ver = luna_os_library_symbol(h, "WelsGetCodecVersion");
  fprintf(stderr, "[media] openh264 ready%s\n", ver ? "" : " (version unknown)");
  state = 1;
  return true;
}

/* ------------------------------------------------------------------------ *
 * AAC, through libavcodec
 *
 * openh264 is a video codec; the AAC half of a stream needs its own decoder.
 * libavcodec's is native code under the LGPL, so it is opened with dlopen()
 * the same way openh264 is — no link-time dependency, and an emulator without
 * it reports that it has no AAC decoder instead of inventing silence.
 *
 * Only the entry points are declared here, not the structures: AVPacket and
 * AVFrame are ABI-versioned, so the two field offsets that are actually needed
 * are checked against what the library itself writes before anything is read
 * through them (avcodec_probe_layout / decode_aac).
 * ------------------------------------------------------------------------ */

/* AVPacket (libavcodec 55): buf, pts, dts, data, size, … */
#define AVPKT_PTS_OFF   8
#define AVPKT_DTS_OFF   16
#define AVPKT_DATA_OFF  24
#define AVPKT_SIZE_OFF  32
#define AVPKT_BYTES     256      /* comfortably larger than the real struct */

/* AVFrame (libavutil 52): data[8], linesize[8], extended_data, w, h, … */
#define AVFRAME_DATA_OFF        0
#define AVFRAME_LINESIZE_OFF    64
#define AVFRAME_WIDTH_OFF       104
#define AVFRAME_HEIGHT_OFF      108
#define AVFRAME_NB_SAMPLES_OFF  112
#define AVFRAME_FORMAT_OFF      116

enum { AV_PIX_FMT_YUV420P = 0, AV_PIX_FMT_YUVJ420P = 12 };
enum { AV_SAMPLE_FMT_S16 = 1, AV_SAMPLE_FMT_FLT = 3,
       AV_SAMPLE_FMT_S16P = 6, AV_SAMPLE_FMT_FLTP = 8
     };

static struct {
  void (*register_all)(void);
  void *(*find_decoder_by_name)(const char *);
  void *(*alloc_context3)(void *);
  int (*open2)(void *, void *, void **);
  int (*decode_audio4)(void *, void *, int *, const void *);
  int (*close)(void *);
  void (*free)(void *);
  void (*init_packet)(void *);
  void *(*frame_alloc)(void);
  void (*frame_free)(void **);
  int (*frame_channels)(const void *);
  int (*frame_sample_rate)(const void *);
  /* video: optional — a libavcodec without them still decodes AAC */
  int (*decode_video2)(void *, void *, int *, const void *);
  int64_t (*frame_best_effort_ts)(const void *);
  int (*frame_colorspace)(const void *);
  int (*frame_color_range)(const void *);
  void (*flush_buffers)(void *);
} av;

static void *dlopen_any(const char *const *names, size_t n)
{
  for (size_t i = 0; i < n; ++i) {
    void *h = luna_os_library_open_local(names[i]);
    if (h) return h;
  }
  return NULL;
}

/* av_init_packet() writes AV_NOPTS_VALUE into pts and dts and clears buf.
 * Seeing all three land at the offsets above is what says this libavcodec has
 * the layout assumed here; anything else and the decoder stays unavailable
 * rather than reading a struct it does not understand.  (data/size are left
 * alone by av_init_packet — the caller is expected to set them, which is what
 * decode_aac does.) */
static bool avcodec_probe_layout(void)
{
  unsigned char pkt[AVPKT_BYTES];
  memset(pkt, 0xA5, sizeof pkt);
  av.init_packet(pkt);
  int64_t pts, dts;
  void *buf;
  memcpy(&buf, pkt, sizeof buf);
  memcpy(&pts, pkt + AVPKT_PTS_OFF, 8);
  memcpy(&dts, pkt + AVPKT_DTS_OFF, 8);
  return buf == NULL && pts == INT64_MIN && dts == INT64_MIN;
}

static bool avcodec_ready(void)
{
  static int state = -1;
  if (state >= 0) return state == 1;
  state = 0;

  static const char *const codec_names[] = {
#ifdef _WIN32
    "avcodec-55.dll", "libavcodec-55.dll",
#else
    "libavcodec.so.55", "libavcodec.so",
#endif
  };
  static const char *const util_names[] = {
#ifdef _WIN32
    "avutil-52.dll", "libavutil-52.dll",
#else
    "libavutil.so.52", "libavutil.so",
#endif
  };
  const char *env = getenv("LUNARIA_LIBAVCODEC");
  void *c = env && *env ? luna_os_library_open_local(env)
            : dlopen_any(codec_names, 2);
  void *u = dlopen_any(util_names, 2);
  if (!c || !u) {
    fprintf(stderr, "[media] libavcodec backend unavailable: %s\n", luna_os_library_error());
    return false;
  }
#define AV_SYM(dst, lib, name) \
   do { *(void **)&av.dst = luna_os_library_symbol(lib, name); if (!av.dst) { \
        fprintf(stderr, "[media] libav: %s missing\n", name); return false; } } while (0)
  AV_SYM(register_all, c, "avcodec_register_all");
  AV_SYM(find_decoder_by_name, c, "avcodec_find_decoder_by_name");
  AV_SYM(alloc_context3, c, "avcodec_alloc_context3");
  AV_SYM(open2, c, "avcodec_open2");
  AV_SYM(decode_audio4, c, "avcodec_decode_audio4");
  AV_SYM(close, c, "avcodec_close");
  AV_SYM(free, u, "av_free");
  AV_SYM(init_packet, c, "av_init_packet");
  AV_SYM(frame_alloc, u, "av_frame_alloc");
  AV_SYM(frame_free, u, "av_frame_free");
  AV_SYM(frame_channels, u, "av_frame_get_channels");
  AV_SYM(frame_sample_rate, u, "av_frame_get_sample_rate");
#undef AV_SYM
  *(void **)&av.decode_video2 = luna_os_library_symbol(c, "avcodec_decode_video2");
  *(void **)&av.frame_best_effort_ts = luna_os_library_symbol(u, "av_frame_get_best_effort_timestamp");
  *(void **)&av.frame_colorspace = luna_os_library_symbol(u, "av_frame_get_colorspace");
  *(void **)&av.frame_color_range = luna_os_library_symbol(u, "av_frame_get_color_range");
  *(void **)&av.flush_buffers = luna_os_library_symbol(c, "avcodec_flush_buffers");

  if (!avcodec_probe_layout()) {
    fprintf(stderr, "[media] libavcodec AVPacket layout is not the one this "
                    "build understands — AAC decoding disabled\n");
    return false;
  }
  av.register_all();
  fprintf(stderr, "[media] libavcodec ready (aac %s, h264 %s, vp9 %s)\n",
          av.find_decoder_by_name("aac") ? "yes" : "no",
          av.decode_video2 && av.frame_best_effort_ts &&
          av.find_decoder_by_name("h264") ? "yes" : "no",
          av.decode_video2 && av.frame_best_effort_ts &&
          av.find_decoder_by_name("vp9") ? "yes" : "no");
  state = 1;
  return true;
}

static bool avcodec_aac_ready(void)
{
  return avcodec_ready() && av.find_decoder_by_name("aac");
}

/* Public FDK AAC decoder ABI. The stream-info prefix is shared by upstream
 * FDK and compatible providers. RAW accepts MediaCodec's ASC and access units. */
struct fdk_stream_info { int rate, frame_size, channels; };
static struct {
  void *(*open)(int, unsigned);
  void (*close)(void *);
  int (*config)(void *, uint8_t **, const unsigned *);
  int (*fill)(void *, uint8_t **, const unsigned *, unsigned *);
  int (*decode)(void *, int16_t *, int, unsigned);
  int (*set)(void *, int, int);
  const struct fdk_stream_info *(*info)(void *);
} fdk;
static pthread_once_t fdk_once = PTHREAD_ONCE_INIT;
enum { FDK_RAW = 0, FDK_NOT_ENOUGH_BITS = 0x1002, FDK_CLEAR_BUFFER = 0x0603, FDK_CLEAR_HISTORY = 8 };

/* The decoders of cats-codec (`make cats-decoder`). LUNARIA_MEDIA_DECODER=cats
 * selects them for video and AAC in place of the default ones; without it they
 * provide fallback decoders for AAC and HEVC. */
static void *cats_module;
static pthread_once_t cats_once = PTHREAD_ONCE_INIT;

static void cats_load(void)
{
#ifdef _WIN32
  static const char name[] = "liblunaria_cats.dll";
#elif defined(__APPLE__)
  static const char name[] = "liblunaria_cats.dylib";
#else
  static const char name[] = "liblunaria_cats.so";
#endif
  char self[PATH_MAX], path[PATH_MAX];
  if (luna_os_resource_dir(self, sizeof self) == 0 &&
      (size_t)snprintf(path, sizeof path, "%s/runtime/%s", self, name) < sizeof path)
    cats_module = luna_os_library_open_local(path);
  if (!cats_module) cats_module = luna_os_library_open_local(name);
  if (cats_module) fprintf(stderr, "[media] cats-codec decoders loaded\n");
  else fprintf(stderr, "[media] no %s: run `make cats-decoder`\n", name);
}

static void *cats_open(void)
{
  pthread_once(&cats_once, cats_load);
  return cats_module;
}

/* The module when it was asked for, else NULL. */
static void *cats_selected(void)
{
  const char *choice = getenv("LUNARIA_MEDIA_DECODER");
  if (!choice || !*choice || !strcasecmp(choice, "default")) return NULL;
  if (!strcasecmp(choice, "cats")) return cats_open();
  fprintf(stderr, "[media] LUNARIA_MEDIA_DECODER=%s is unknown (default, cats)\n", choice);
  return NULL;
}

static void fdk_load(void)
{
  static const char *const names[] = {
    "libfdk-aac.so.2", "libfdk-aac.so", "libfdk-aac.2.dylib", "fdk-aac.dll"
  };
  void *library = cats_selected();
  if (!library) library = dlopen_any(names, sizeof names / sizeof *names);
  if (!library && !avcodec_aac_ready()) library = cats_open();
  if (!library) return;
#define FDK_SYMBOL(member, name) do { \
  void *symbol = luna_os_library_symbol(library, "aacDecoder_" name); \
  if (!symbol) { luna_os_library_close(library); memset(&fdk, 0, sizeof fdk); return; } \
  _Static_assert(sizeof fdk.member == sizeof symbol, "host function pointer size"); \
  memcpy(&fdk.member, &symbol, sizeof symbol); \
} while (0)
  FDK_SYMBOL(open, "Open");
  FDK_SYMBOL(close, "Close");
  FDK_SYMBOL(config, "ConfigRaw");
  FDK_SYMBOL(fill, "Fill");
  FDK_SYMBOL(decode, "DecodeFrame");
  FDK_SYMBOL(set, "SetParam");
  FDK_SYMBOL(info, "GetStreamInfo");
#undef FDK_SYMBOL
}

static bool fdk_ready(void)
{
  pthread_once(&fdk_once, fdk_load);
  return fdk.open != NULL;
}

/* The optional host module uses its own FFmpeg headers, so no AVFrame
 * layout or library version crosses the module boundary. */
static const struct luna_video_api *video_api;
static luna_video_wait_fn *video_wait; /* only for a module that decodes in threads */
static pthread_once_t video_once = PTHREAD_ONCE_INIT;

static bool legacy_video_ready(const char *name)
{
  return avcodec_ready() && av.decode_video2 && av.frame_best_effort_ts &&
         av.flush_buffers && av.find_decoder_by_name(name);
}

static bool fallback_hevc;

static void load_video_api(void)
{
  void *cats = cats_selected();
  if (!cats) {
#ifdef __linux__
    void *lib = luna_os_library_open_local("liblunaria_video.so");
    if (lib) {
      video_api = luna_os_library_symbol(lib, "luna_video_v1");
      if (video_api) return;
      luna_os_library_close(lib);
    }
#endif
    /* Without a video track, a player can buffer the entire soundtrack
     * and wait forever for its first picture. Keep existing decoders for
     * other formats, including OpenH264 on low-memory hosts. */
    if (legacy_video_ready("hevc")) return;
    fallback_hevc = true;
    cats = cats_open();
  }
  if (!cats) return;
  video_api = luna_os_library_symbol(cats, "luna_video_v1");
  void *symbol = luna_os_library_symbol(cats, "luna_video_wait_v1");
  memcpy(&video_wait, &symbol, sizeof symbol);
}

static bool host_video_ready(const char *name)
{
  pthread_once(&video_once, load_video_api);
  return video_api && (!fallback_hevc || !strcmp(name, "hevc")) && video_api->supports(name);
}

/* A device's MediaCodec decodes every H.264 profile a movie is mastered in —
 * Main and High with CABAC and B-frames included.  openh264 only reads
 * Constrained Baseline, so it is the decoder of last resort: libavcodec's
 * h264 is used whenever it is present. */
static bool avcodec_video_ready(const char *name)
{
  return host_video_ready(name) || legacy_video_ready(name);
}

static bool avcodec_h264_ready(void)
{
  return avcodec_video_ready("h264");
}

static bool avcodec_vp9_ready(void)
{
  return avcodec_video_ready("vp9");
}

static bool is_mpeg4_mime(const char *mime)
{
  return !strcasecmp(mime, "video/mp4v-es");
}

static bool is_vp9_mime(const char *mime)
{
  return !strcasecmp(mime, "video/x-vnd.on2.vp9") ||
         !strcasecmp(mime, "video/vp9");
}

/* ------------------------------------------------------------------------ *
 * Frame sink
 * ------------------------------------------------------------------------ */

/* The producer owns back; the consumer owns front until its next acquire.
 * Timed frames keep their FIFO order. Immediate asynchronous submissions may
 * replace another immediate frame, but never an explicitly scheduled frame. */
#define LM_SINK_QUEUE_CAP 2u
struct lm_sinkbuf {
  uint8_t *rgba;
  size_t cap;
  int w, h;
  int64_t ts_ns, due_ns;
  bool timed;
};

struct lm_sink {
  atomic_uint refs;
  pthread_mutex_t mu;
  pthread_cond_t space;
  struct lm_sinkbuf front, queued[LM_SINK_QUEUE_CAP], back;
  unsigned head, count;
  int64_t ts_ns;
  uint64_t commit_id, front_serial;
  bool abandoned;
  struct liq_queue *images;
  int commit_status;       /* producer-owned; explains a rejected commit */
};

struct lm_sink *lm_sink_new(void)
{
  struct lm_sink *s = calloc(1, sizeof(struct lm_sink));
  if (s) {
    atomic_init(&s->refs, 1);
    pthread_mutex_init(&s->mu, NULL);
    pthread_cond_init(&s->space, NULL);
  }
  return s;
}

struct lm_sink *lm_sink_new_reader(unsigned max_images, unsigned capacity)
{
  struct lm_sink *s = lm_sink_new();
  if (!s) return NULL;
  s->images = liq_new(max_images, capacity);
  if (!s->images) {
    lm_sink_free(s);
    return NULL;
  }
  return s;
}
struct liq_queue *lm_sink_image_queue(struct lm_sink *s)
{
  return s ? s->images : NULL;
}

void lm_sink_ref(struct lm_sink *s)
{
  if (s) atomic_fetch_add_explicit(&s->refs, 1, memory_order_relaxed);
}

void lm_sink_free(struct lm_sink *s)
{
  if (!s || atomic_fetch_sub_explicit(&s->refs, 1, memory_order_acq_rel) != 1) return;
  free(s->front.rgba);
  for (unsigned i=0; i<LM_SINK_QUEUE_CAP; ++i) free(s->queued[i].rgba);
  free(s->back.rgba);
  liq_close(s->images);
  liq_unref(s->images);
  pthread_cond_destroy(&s->space);
  pthread_mutex_destroy(&s->mu);
  free(s);
}

static bool reserve_bytes(uint8_t **buf, size_t *cap, size_t need)
{
  if (need <= *cap) return true;
  uint8_t *grown = realloc(*buf, need);
  if (!grown) return false;
  *buf = grown;
  *cap = need;
  return true;
}

static void swap_sinkbuf(struct lm_sinkbuf *a, struct lm_sinkbuf *b)
{
  struct lm_sinkbuf tmp=*a;
  *a=*b;
  *b=tmp;
}

uint8_t *lm_sink_begin(struct lm_sink *s, int w, int h)
{
  if (!s || w <= 0 || h <= 0 || (size_t)w > SIZE_MAX / 4u / (size_t)h) return NULL;
  size_t need = (size_t)w * (size_t)h * 4u;
  struct lm_sinkbuf *b = &s->back;
  pthread_mutex_lock(&s->mu);
  if (s->abandoned) {
    pthread_mutex_unlock(&s->mu);
    return NULL;
  }
  /* take() leaves the previous front in a vacant queue slot. Reuse it
   * before growing the producer buffer, never touching pending frames. */
  for (unsigned i=s->count; b->cap<need && i<LM_SINK_QUEUE_CAP; ++i) {
    struct lm_sinkbuf *spare=&s->queued[(s->head+i)%LM_SINK_QUEUE_CAP];
    if (spare->cap>=need) swap_sinkbuf(b,spare);
  }
  pthread_mutex_unlock(&s->mu);
  return reserve_bytes(&b->rgba,&b->cap,need) ? b->rgba : NULL;
}

static bool sink_commit(struct lm_sink *s,int w,int h,int64_t timestamp_ns,bool timed)
{
  if (s) s->commit_status = LIQ_INVALID_PARAMETER;
  if (!s || !s->back.rgba || w <= 0 || h <= 0) return false;
  if ((size_t)w > SIZE_MAX / 4u / (size_t)h ||
      (size_t)w * (size_t)h * 4u > s->back.cap) return false;
  s->back.w = w;
  s->back.h = h;
  s->back.ts_ns = timestamp_ns;
  s->back.timed = timed;
  s->back.due_ns = timed ? timestamp_ns : 0;
  pthread_mutex_lock(&s->mu);
  if(s->abandoned) {
    s->commit_status=LIQ_INVALID_OBJECT;
    pthread_mutex_unlock(&s->mu);
    return false;
  }
  if (s->images) {
    int status = liq_submit(s->images, &s->back.rgba, s->back.cap,
                            (unsigned)w, (unsigned)h, timestamp_ns);
    s->commit_status = status;
    if (status == LIQ_OK) {
      s->back.cap = 0;
      s->ts_ns = timestamp_ns;
      ++s->commit_id;
    }
    pthread_mutex_unlock(&s->mu);
    return status == LIQ_OK;
  }
  unsigned tail=(s->head+s->count)%LM_SINK_QUEUE_CAP;
  bool replace=s->count && !timed && !s->queued[(tail+LM_SINK_QUEUE_CAP-1)%LM_SINK_QUEUE_CAP].timed;
  if (replace) tail=(tail+LM_SINK_QUEUE_CAP-1)%LM_SINK_QUEUE_CAP;
  else if (s->count==LM_SINK_QUEUE_CAP) {
    s->commit_status=LIQ_WOULD_BLOCK;
    pthread_mutex_unlock(&s->mu);
    return false;
  }
  swap_sinkbuf(&s->queued[tail],&s->back);
  if (!replace) ++s->count;
  s->ts_ns=timestamp_ns;
  ++s->commit_id;
  s->commit_status=LIQ_OK;
  pthread_mutex_unlock(&s->mu);
  return true;
}
bool lm_sink_commit(struct lm_sink *s,int w,int h,int64_t timestamp_ns)
{
  return sink_commit(s,w,h,timestamp_ns,false);
}
bool lm_sink_commit_at(struct lm_sink *s,int w,int h,int64_t timestamp_ns)
{
  return sink_commit(s,w,h,timestamp_ns,true);
}

/* A finite wait lets the codec recheck flush/stop independently of the sink.
 * There is no retry timer in acquisition: take/abandon signal available space. */
static void sink_wait_space(struct lm_sink *s)
{
  struct timespec until;
  clock_gettime(CLOCK_REALTIME,&until);
  until.tv_nsec+=10000000;
  if (until.tv_nsec>=1000000000) {
    ++until.tv_sec;
    until.tv_nsec-=1000000000;
  }
  pthread_mutex_lock(&s->mu);
  if (!s->abandoned && s->count==LM_SINK_QUEUE_CAP)
    (void)pthread_cond_timedwait(&s->space,&s->mu,&until);
  pthread_mutex_unlock(&s->mu);
}

void lm_sink_abandon(struct lm_sink *s)
{
  if(!s) return;
  pthread_mutex_lock(&s->mu);
  s->abandoned=true;
  s->count=0;
  pthread_cond_broadcast(&s->space);
  pthread_mutex_unlock(&s->mu);
  liq_close(s->images);
}
uint64_t lm_sink_commit_id(struct lm_sink *s)
{
  if(!s) return 0;
  pthread_mutex_lock(&s->mu);
  uint64_t serial=s->commit_id;
  pthread_mutex_unlock(&s->mu);
  return serial;
}
bool lm_sink_frame_ready(struct lm_sink *s,int64_t present_ns)
{
  if (!s) return false;
  pthread_mutex_lock(&s->mu);
  bool ready=s->count && (!s->queued[s->head].timed || s->queued[s->head].due_ns<=present_ns);
  pthread_mutex_unlock(&s->mu);
  return ready;
}
int64_t lm_sink_acquired_timestamp(struct lm_sink *s)
{
  if(!s) return 0;
  pthread_mutex_lock(&s->mu);
  int64_t timestamp=s->front.ts_ns;
  pthread_mutex_unlock(&s->mu);
  return timestamp;
}

void lm_sink_push(struct lm_sink *s, const uint8_t *rgba, int w, int h,
                  int64_t timestamp_ns)
{
  uint8_t *dst;
  if (!rgba) return;
  dst = lm_sink_begin(s, w, h);
  if (!dst) return;
  memcpy(dst, rgba, (size_t)w * (size_t)h * 4u);
  lm_sink_commit(s, w, h, timestamp_ns);
}

bool lm_sink_take_at(struct lm_sink *s,int64_t expected_present_ns,const uint8_t **rgba,int *w,int *h)
{
  if (!s) return false;
  pthread_mutex_lock(&s->mu);
  bool have=s->count && !s->abandoned;
  if (have && expected_present_ns>0) {
    /* BufferQueueConsumer::acquireBuffer: a newer frame can retire an older
     * timed frame only when the newer one is itself ready for this display.
     * Timestamps outside the platform's one-second range are not schedules. */
    const int64_t reasonable=1000000000;
    while (s->count>1 && s->queued[s->head].timed) {
      int64_t next=s->queued[(s->head+1)%LM_SINK_QUEUE_CAP].due_ns;
      if (next<expected_present_ns-reasonable || next>expected_present_ns) break;
      s->head=(s->head+1)%LM_SINK_QUEUE_CAP;
      --s->count;
    }
    const struct lm_sinkbuf *first=&s->queued[s->head];
    if (first->timed && first->due_ns>expected_present_ns &&
        (uint64_t)first->due_ns-(uint64_t)expected_present_ns<=1000000000u) have=false;
  }
  if (have) {
    swap_sinkbuf(&s->front,&s->queued[s->head]);
    ++s->front_serial;
    s->head=(s->head+1)%LM_SINK_QUEUE_CAP;
    --s->count;
    pthread_cond_broadcast(&s->space);
  }
  pthread_mutex_unlock(&s->mu);
  if (!have || !s->front.rgba) return false;
  if (rgba) *rgba=s->front.rgba;
  if (w) *w=s->front.w;
  if (h) *h=s->front.h;
  return true;
}
bool lm_sink_take(struct lm_sink *s,const uint8_t **rgba,int *w,int *h)
{
  /* SurfaceTexture/GLConsumer supplies no expected display time. Its buffer
   * timestamp is metadata; acquisition must not compare it to the clock. */
  return lm_sink_take_at(s,0,rgba,w,h);
}

#ifdef LM_SSSE3
__attribute__((target("ssse3")))
static size_t shuffle_argb(uint32_t *dst,const uint8_t *src,size_t count)
{
  const __m128i order=_mm_setr_epi8(2,1,0,3, 6,5,4,7, 10,9,8,11, 14,13,12,15);
  size_t i=0;
  for (; count-i>=4; i+=4) {
    __m128i rgba=_mm_loadu_si128((const __m128i *)(src+4*i));
    _mm_storeu_si128((__m128i *)(dst+i),_mm_shuffle_epi8(rgba,order));
  }
  return i;
}
#endif

void lm_rgba_to_argb(uint32_t *dst,const uint8_t *src,size_t count)
{
  size_t i=0;
#ifdef LM_SSSE3
  if (count>=4 && CATS_SSSE3) i=shuffle_argb(dst,src,count);
#endif
#if defined(__SSE2__)
  const __m128i green_alpha=_mm_set1_epi32((int)0xff00ff00u);
  const __m128i low_byte=_mm_set1_epi32(0xff);
  for(; count-i>=4; i+=4) {
    const __m128i rgba=_mm_loadu_si128((const __m128i *)(src+4*i));
    const __m128i red=_mm_slli_epi32(_mm_and_si128(rgba,low_byte),16);
    const __m128i blue=_mm_and_si128(_mm_srli_epi32(rgba,16),low_byte);
    _mm_storeu_si128((__m128i *)(dst+i),
                     _mm_or_si128(_mm_or_si128(_mm_and_si128(rgba,green_alpha),red),blue));
  }
#endif
  for(; i<count; ++i) {
    const uint8_t *p=src+4*i;
    dst[i]=((uint32_t)p[3]<<24)|((uint32_t)p[0]<<16)|((uint32_t)p[1]<<8)|p[2];
  }
}

bool lm_sink_snapshot_argb(struct lm_sink *s,uint64_t *serial,uint32_t **pixels,int *w,int *h)
{
  if(!s || !serial || !pixels || !w || !h) return false;
  pthread_mutex_lock(&s->mu);
  const struct lm_sinkbuf *front=&s->front;
  bool changed=front->rgba && front->w>0 && front->h>0 && *serial!=s->front_serial;
  if(changed) {
    size_t count=(size_t)front->w*front->h;
    uint32_t *dst=*pixels;
    if(!dst || *w<=0 || *h<=0 || (size_t)(*w)*(size_t)(*h)!=count) {
      dst=realloc(dst,count*sizeof *dst);
      if(!dst) {
        pthread_mutex_unlock(&s->mu);
        return false;
      }
      *pixels=dst;
    }
    lm_rgba_to_argb(dst,front->rgba,count);
    *w=front->w;
    *h=front->h;
    *serial=s->front_serial;
  }
  pthread_mutex_unlock(&s->mu);
  return changed;
}

bool lm_sink_peek(const struct lm_sink *s, const uint8_t **rgba, int *w, int *h)
{
  /* The consumer's own buffer: what the last take() handed out. */
  if (!s || !s->front.rgba || s->front.w <= 0 || s->front.h <= 0) return false;
  if (rgba) *rgba = s->front.rgba;
  if (w) *w = s->front.w;
  if (h) *h = s->front.h;
  return true;
}

int64_t lm_sink_timestamp(const struct lm_sink *s)
{
  if (!s) return 0;
  pthread_mutex_lock((pthread_mutex_t *)&s->mu);
  const int64_t ts = s->ts_ns;
  pthread_mutex_unlock((pthread_mutex_t *)&s->mu);
  return ts;
}

/* ------------------------------------------------------------------------ *
 * Codec
 * ------------------------------------------------------------------------ */

#define LM_IN_BUFS  6
#define LM_OUT_BUFS 6
#define LM_IN_CAP   (1u << 20)   /* one access unit; grown on demand */
#define LM_MAX_CSD  4

struct lm_inbuf {
  uint8_t *p;
  size_t cap;
  bool queued;
  bool submitted;          /* distinguishes a caller lease from a decode job */
  bool decoding;           /* the codec thread is reading it */
};

struct lm_outbuf {
  uint8_t *yuv;            /* I420, planes packed w*h + 2*(w/2 * h/2) */
  size_t cap, len;
  int w, h;
  int64_t pts_us;
  uint64_t sequence;
  int flags;
  bool busy;               /* handed to the caller, not yet released */
  bool ready;              /* holds a decoded picture */
  bool rendering;          /* the codec thread is converting it */
};

struct lm_codec {
  struct lm_render_event {
    int64_t pts_us,nano_time;
  } *rendered;
  size_t rendered_count,rendered_head,rendered_capacity;
  bool notify_rendered;
  uint64_t render_generation;
  int error;
  bool video;
  bool started;
  ISVCDecoder *dec;        /* openh264, when libavcodec has no h264 */
  void *host_video;
  struct luna_picture picture;
  void *vctx, *vframe;     /* libavcodec video (h264 or vp9) */
  uint8_t *packet_buf;           /* input copy with the padding libavcodec reads */
  size_t packet_buf_cap;
  bool vcsd_pending;       /* csd-0/1 still to go in front of the next AU */
  bool prepend_csd;        /* prefix decoder configuration to the first access unit */
  char mime[48];

  /* The video codec thread.  MediaCodec decodes on a thread of
   * its own; doing it inside queueInputBuffer / releaseOutputBuffer put the
   * whole H.264 decode and colour conversion of a background movie on
   * whichever guest thread drove the player -- the frame pump, which is also
   * where UE's game thread runs.  Everything below `mu` is shared with it;
   * dec/vctx/vframe/packet_buf are the thread's alone. */
  pthread_t th;
  bool th_on, th_stop;
  pthread_mutex_t mu;
  pthread_cond_t cv;
  struct lm_job {
    int kind, idx, off, size, flags;
    int64_t pts;
    struct lm_sink *sink;
    unsigned epoch;
    int64_t surface_timestamp_ns;
    bool timed;
  } jobs[16];
  int job_head, job_n;
  unsigned epoch;          /* bumped by flush(): older work is discarded */
  bool flush_decoder;      /* reset decoder state before the next job */
  bool draining, drained;  /* past END_OF_STREAM: pulling held-back pictures */
  bool owed;               /* the decoder's threads may hold pictures that are due */
  int pending_decodes;     /* queued or running, each may yield a picture */

  /* audio */
  void *actx, *aframe;
  void *fdk_decoder;
  bool fdk_clear_history;
  int rate, channels;
  int aac_profile, aac_freq_idx, aac_chan_cfg;   /* from csd-0 */
  bool aac_config;

  struct lm_inbuf in[LM_IN_BUFS];
  struct lm_outbuf out[LM_OUT_BUFS];
  uint64_t output_sequence;

  struct {
    uint8_t *p;
    size_t len;
  } csd[LM_MAX_CSD];
  int ncsd;

  int width, height;
  int color_matrix, color_range;
  bool announced_format;   /* the one INFO_OUTPUT_FORMAT_CHANGED was handed out */
  bool got_eos;            /* an input buffer carried END_OF_STREAM */
  bool sent_eos;

  /* A decoder that cannot decode this stream at all.
   *
   * openh264 decodes Constrained Baseline; a title's startup movie is
   * routinely Main or High with CABAC and B-frames, and the avcC's
   * profile_compatibility byte cannot be trusted to say so (Blade & Soul's
   * splash claims constraint_set1 and still carries B-frames).  There is no
   * honest static test, so the test is the decode itself: every access unit
   * comes back a bitstream error and no picture is ever produced.
   *
   * Reporting that matters more than it looks.  The old behaviour was to log
   * each error and carry on, so the player kept "playing" a movie that would
   * never show a frame — and an engine waiting on that movie waits for ever.
   * That is the whole of Blade & Soul Revolution's boot: a white screen at a
   * steady 21 fps, with nothing wrong anywhere the log was looking. */
  int  dec_errors;         /* consecutive errors with nothing decoded yet */
  bool produced_picture;   /* …until the first picture comes out */
  bool undecodable;        /* give up: this decoder cannot read this stream */
};

/* How many access units to let fail before calling it.  A stream that starts
 * on a non-IDR frame legitimately errors until the first keyframe, so this has
 * to be past any plausible run of those, and still well inside the fraction of
 * a second an engine spends waiting before it notices a stall. */
#define LM_DECODE_GIVE_UP 16

static bool is_aac_mime(const char *mime)
{
  return !strcasecmp(mime, "audio/mp4a-latm") || !strcasecmp(mime, "audio/aac");
}

const int32_t *lm_aac_sample_rates(size_t *count)
{
  static const int32_t rates[]= {7350,8000,11025,12000,16000,22050,24000,
                                 32000,44100,48000,64000,88200,96000
                                };
  if(count) *count=sizeof rates/sizeof *rates;
  return rates;
}

/* LUNARIA_DISABLE_MIME is a comma-separated list of MIME types to treat as
 * having no decoder, whatever libavcodec offers.  It lets a test exercise the
 * "unsupported codec" path on a host that happens to decode the stream. */
static bool mime_disabled(const char *mime)
{
  const char *list = getenv("LUNARIA_DISABLE_MIME");
  if (!list || !*list) return false;
  const size_t n = strlen(mime);
  for (const char *p = list; *p;) {
    const char *end = strchr(p, ',');
    const size_t len = end ? (size_t)(end - p) : strlen(p);
    if (len == n && !strncasecmp(p, mime, n)) return true;
    p += len + (end ? 1 : 0);
  }
  return false;
}

bool lm_codec_supported(const char *mime)
{
  if (!mime || mime_disabled(mime)) return false;
  if (!strcasecmp(mime, "video/avc"))
    return avcodec_h264_ready() || openh264_ready();
  if (!strcasecmp(mime, "video/hevc")) return avcodec_video_ready("hevc");
  if (is_vp9_mime(mime)) return avcodec_vp9_ready();
  if (is_mpeg4_mime(mime)) return avcodec_video_ready("mpeg4");
  if (is_aac_mime(mime)) return fdk_ready() || avcodec_aac_ready();
  return false;
}

static struct lm_codec *aac_codec_new(void)
{
  struct lm_codec *c = calloc(1, sizeof *c);
  if (!c) return NULL;
  if (fdk_ready()) {
    c->fdk_decoder = fdk.open(FDK_RAW, 1);
    if (c->fdk_decoder) return c;
  }
  if (!avcodec_aac_ready()) {
    free(c);
    return NULL;
  }
  void *codec = av.find_decoder_by_name("aac");
  c->actx = codec ? av.alloc_context3(codec) : NULL;
  c->aframe = c->actx ? av.frame_alloc() : NULL;
  if (!c->aframe || av.open2(c->actx, codec, NULL) < 0) {
    fprintf(stderr, "[media] libavcodec could not open the AAC decoder\n");
    if (c->aframe) av.frame_free(&c->aframe);
    if (c->actx) {
      av.close(c->actx);
      av.free(c->actx);
    }
    free(c);
    return NULL;
  }
  return c;
}

/* AVC, HEVC and MPEG-4 Visual need their configuration before the first
 * access unit. VP9 frames do not need a separate configuration prefix. */
static bool av_video_open(struct lm_codec *c, const char *decoder, bool prepend_csd)
{
  if (host_video_ready(decoder)) {
    c->host_video = video_api->open(decoder);
    if (!c->host_video) return false;
  } else {
    void *codec = av.find_decoder_by_name(decoder);
    c->vctx = codec ? av.alloc_context3(codec) : NULL;
    c->vframe = c->vctx ? av.frame_alloc() : NULL;
    if (!c->vframe || av.open2(c->vctx, codec, NULL) < 0) {
      fprintf(stderr, "[media] libavcodec could not open the %s decoder\n", decoder);
      if (c->vframe) av.frame_free(&c->vframe);
      if (c->vctx) {
        av.close(c->vctx);
        av.free(c->vctx);
        c->vctx = NULL;
      }
      return false;
    }
  }
  c->prepend_csd = prepend_csd;
  pthread_mutex_init(&c->mu, NULL);
  pthread_cond_init(&c->cv, NULL);
  return true;
}

static bool openh264_init(struct lm_codec *c)
{
  struct SDecodingParam param;
  memset(&param, 0, sizeof param);
  param.eEcActiveIdc = LM_ERROR_CON_SLICE_COPY;
  param.sVideoProperty.size = sizeof param.sVideoProperty;
  return (*c->dec)->Initialize(c->dec, &param) == 0;
}

struct lm_codec *lm_codec_new(const char *mime)
{
  if (!lm_codec_supported(mime)) return NULL;
  if (is_aac_mime(mime)) return aac_codec_new();

  struct lm_codec *c = calloc(1, sizeof *c);
  if (!c) return NULL;
  c->video = true;
  snprintf(c->mime, sizeof c->mime, "%s", mime ? mime : "video/avc");

  if (is_vp9_mime(mime)) {
    if (!av_video_open(c, "vp9", false)) {
      free(c);
      return NULL;
    }
    return c;
  }

  const char *decoder = NULL;
  if (is_mpeg4_mime(mime)) decoder = "mpeg4";
  else if (!strcasecmp(mime, "video/hevc")) decoder = "hevc";
  else if (avcodec_h264_ready()) decoder = "h264";
  if (decoder) {
    if (!av_video_open(c, decoder, true)) {
      free(c);
      return NULL;
    }
    return c;
  }

  if (lm_WelsCreateDecoder(&c->dec) != 0 || !c->dec) {
    fprintf(stderr, "[media] WelsCreateDecoder failed\n");
    free(c);
    return NULL;
  }
  if (!openh264_init(c)) {
    fprintf(stderr, "[media] openh264 Initialize failed\n");
    lm_WelsDestroyDecoder(c->dec);
    free(c);
    return NULL;
  }
  pthread_mutex_init(&c->mu, NULL);
  pthread_cond_init(&c->cv, NULL);
  return c;
}

void lm_codec_free(struct lm_codec *c)
{
  if (!c) return;
  if (c->video) {
    pthread_mutex_lock(&c->mu);
    c->th_stop = true;
    pthread_cond_broadcast(&c->cv);
    pthread_mutex_unlock(&c->mu);
    if (c->th_on) pthread_join(c->th, NULL);
    for (int i = 0; i < c->job_n; ++i)
      lm_sink_free(c->jobs[(c->job_head + i) % (int)(sizeof c->jobs / sizeof c->jobs[0])].sink);
    pthread_cond_destroy(&c->cv);
    pthread_mutex_destroy(&c->mu);
  }
  if (c->dec) {
    (*c->dec)->Uninitialize(c->dec);
    lm_WelsDestroyDecoder(c->dec);
  }
  if (c->actx) {
    av.close(c->actx);
    av.free(c->actx);
  }
  if (c->aframe) av.frame_free(&c->aframe);
  if (c->fdk_decoder) fdk.close(c->fdk_decoder);
  if (c->host_video) video_api->close(c->host_video);
  if (c->vctx) {
    av.close(c->vctx);
    av.free(c->vctx);
  }
  if (c->vframe) av.frame_free(&c->vframe);
  free(c->packet_buf);
  for (int i = 0; i < LM_IN_BUFS; ++i) free(c->in[i].p);
  for (int i = 0; i < LM_OUT_BUFS; ++i) free(c->out[i].yuv);
  for (int i = 0; i < c->ncsd; ++i) free(c->csd[i].p);
  free(c->rendered);
  free(c);
}

void lm_codec_add_csd(struct lm_codec *c, const uint8_t *data, size_t len)
{
  if (!c || !data || !len || c->ncsd >= LM_MAX_CSD) return;
  uint8_t *p = malloc(len);
  if (!p) return;
  memcpy(p, data, len);
  c->csd[c->ncsd].p = p;
  c->csd[c->ncsd].len = len;
  c->ncsd++;
}

/* LUNARIA_TRACE_MEDIA=1 logs the codec's own state machine — which buffers the
 * caller took, what came back — because a stalled player looks exactly like a
 * quiet one from outside. */
/* The asynchronous MediaCodec callbacks are posted by a pump on the host side.
 * Anything that makes a buffer available says so here, and the pump runs at
 * once instead of at the next frame: a player that gets one buffer back per
 * frame period decodes audio at two thirds of real time. */
static atomic_bool g_media_wake;
void lm_media_wake(void) {
  atomic_store_explicit(&g_media_wake, true, memory_order_release);
}
bool lm_media_take_wake(void) {
  return atomic_exchange_explicit(&g_media_wake, false, memory_order_acq_rel);
}

bool lm_media_trace(void)
{
  static int on = -1;
  if (on < 0) on = getenv("LUNARIA_TRACE_MEDIA") != NULL;
  return on == 1;
}
#define trace_media lm_media_trace

static void i420_to_rgba(const uint8_t *yuv, int w, int h, uint8_t *rgba);

static struct lm_outbuf *free_outbuf(struct lm_codec *c)
{
  for (int i = 0; i < LM_OUT_BUFS; ++i)
    if (!c->out[i].busy && !c->out[i].ready) return &c->out[i];
  return NULL;
}

static void copy_plane(uint8_t *dst, const uint8_t *src, size_t stride,
                       size_t width, size_t rows)
{
  if (stride == width) {
    memcpy(dst, src, width * rows);
    return;
  }
  for (size_t y = 0; y < rows; ++y)
    memcpy(dst + y * width, src + y * stride, width);
}

/* Copies one decoded I420 picture into a free output slot. */
static bool keep_picture(struct lm_codec *c, uint8_t *const planes[3],
                         const int stride[3], int w, int h, int64_t pts_us)
{
  struct lm_outbuf *o = free_outbuf(c);
  if (!o) {
    /* dequeue_input() keeps this from happening; if it ever does, dropping
     * the newest frame is what a full BufferQueue does. */
    fprintf(stderr, "[media] output buffers full — dropping a frame\n");
    return true;
  }
  int cw = (w + 1) / 2, ch = (h + 1) / 2;
  size_t need = (size_t)w * (size_t)h + 2u * (size_t)cw * (size_t)ch;
  if (c->width != w || c->height != h) {
    fprintf(stderr, "[media] %s picture %dx%d\n", c->mime, w, h);
    /* A smaller stream should not retain a pool of full-resolution frames. */
    for (int i = 0; i < LM_OUT_BUFS; ++i) {
      struct lm_outbuf *slot = &c->out[i];
      if (slot->cap > need && !slot->busy && !slot->ready && !slot->rendering) {
        free(slot->yuv);
        *slot = (struct lm_outbuf){0};
      }
    }
  }
  if (!reserve_bytes(&o->yuv, &o->cap, need)) return false;
  uint8_t *u = o->yuv + (size_t)w * h;
  uint8_t *v = u + (size_t)cw * ch;
  copy_plane(o->yuv, planes[0], stride[0], w, h);
  copy_plane(u, planes[1], stride[1], cw, ch);
  copy_plane(v, planes[2], stride[2], cw, ch);
  o->len = need;
  o->w = w;
  o->h = h;
  o->pts_us = pts_us;
  o->flags = 0;
  o->sequence = ++c->output_sequence;
  o->ready = true;
  c->width = w;
  c->height = h;
  return true;
}

static uint8_t *padded_packet(struct lm_codec *c, size_t prefix,
                              const uint8_t *data, size_t len)
{
  enum { PAD = 64 };
  if (prefix > INT32_MAX || len > INT32_MAX - prefix) return NULL;
  if (!reserve_bytes(&c->packet_buf, &c->packet_buf_cap, prefix + len + PAD))
    return NULL;
  memcpy(c->packet_buf + prefix, data, len);
  memset(c->packet_buf + prefix + len, 0, PAD);
  return c->packet_buf;
}

/* libavcodec h264, on the codec thread.  `data == NULL` drains a picture held
 * back for reordering (B-frames): that is how the end of stream gets its last
 * frames out.  Returns whether a picture came out into c->vframe. */
static bool avcodec_decode_packet(struct lm_codec *c, const uint8_t *data,
                                  size_t len, int64_t pts_us, bool with_csd)
{
  uint8_t *pdata = NULL;
  int32_t psize = 0;
  if (data && len) {
    /* The parameter sets travel with the first access unit: on their own
     * they are a packet with no picture, which libavcodec rejects. */
    size_t pre = 0;
    if (with_csd && c->prepend_csd)
      for (int i = 0; i < c->ncsd; ++i) pre += c->csd[i].len;
    pdata = padded_packet(c, pre, data, len);
    if (!pdata) return false;
    size_t at = 0;
    if (with_csd && c->prepend_csd)
      for (int i = 0; i < c->ncsd; ++i) {
        memcpy(pdata + at, c->csd[i].p, c->csd[i].len);
        at += c->csd[i].len;
      }
    psize = (int32_t)(at + len);
  }
  if (c->host_video) {
    int rc = video_api->send(c->host_video, pdata, psize, pts_us);
    if (rc < 0) fprintf(stderr, "[media] %s decode failed (%d)\n", c->mime, rc);
    /* From threads the error may be of an earlier picture: those behind it still come out. */
    if (rc < 0 && !video_wait) return false;
    bool room = true;
    if (video_wait) {
      /* Pictures of earlier packets may have taken the slot meant for this one. */
      pthread_mutex_lock(&c->mu);
      room = free_outbuf(c) != NULL;
      c->owed = true;
      pthread_mutex_unlock(&c->mu);
    }
    return room && video_api->receive(c->host_video, &c->picture) > 0;
  }
  unsigned char pkt[AVPKT_BYTES];
  memset(pkt, 0, sizeof pkt);
  av.init_packet(pkt);
  memcpy(pkt + AVPKT_DATA_OFF, &pdata, sizeof pdata);
  memcpy(pkt + AVPKT_SIZE_OFF, &psize, 4);
  /* MediaCodec supplies presentation time only. For reordered streams
   * it is not a decode timestamp. av_init_packet leaves DTS unset. */
  if (pdata) memcpy(pkt + AVPKT_PTS_OFF, &pts_us, sizeof pts_us);

  int got = 0;
  int used = av.decode_video2(c->vctx, c->vframe, &got, pkt);
  if (used < 0) {
    static int warned;
    if (warned++ < 8)
      fprintf(stderr, "[media] libavcodec %s decode failed (%d) on %zu bytes\n",
              c->mime, used, len);
    return false;
  }
  return got != 0;
}

/* Moves the picture in c->vframe into a free output slot.  Caller holds mu. */
static bool avcodec_keep_frame(struct lm_codec *c)
{
  struct luna_picture *p = &c->picture;
  if (!c->host_video) {
    const uint8_t *f = c->vframe;
    int32_t fmt;
    memcpy(p->planes, f + AVFRAME_DATA_OFF, sizeof p->planes);
    memcpy(p->stride, f + AVFRAME_LINESIZE_OFF, sizeof p->stride);
    memcpy(&p->width, f + AVFRAME_WIDTH_OFF, 4);
    memcpy(&p->height, f + AVFRAME_HEIGHT_OFF, 4);
    memcpy(&fmt, f + AVFRAME_FORMAT_OFF, 4);
    if (fmt != AV_PIX_FMT_YUV420P && fmt != AV_PIX_FMT_YUVJ420P) return false;
    p->matrix = av.frame_colorspace ? av.frame_colorspace(c->vframe) : 2;
    p->range = av.frame_color_range ? av.frame_color_range(c->vframe) : 0;
    if (!p->range && fmt == AV_PIX_FMT_YUVJ420P) p->range = 2;
    p->pts_us = av.frame_best_effort_ts(c->vframe);
  }
  int w = p->width, h = p->height;
  if (w <= 0 || h <= 0 || w > 8192 || h > 8192 || p->stride[0] < w ||
      p->stride[1] < (w + 1) / 2 || p->stride[2] < (w + 1) / 2 ||
      !p->planes[0] || !p->planes[1] || !p->planes[2]) return false;
  c->produced_picture = true;
  c->color_matrix = p->matrix;
  c->color_range = p->range;
  return keep_picture(c, p->planes, p->stride, w, h, p->pts_us);
}


static int64_t codec_render_clock(void)
{
  struct timespec now;
  clock_gettime(CLOCK_MONOTONIC,&now);
  return (int64_t)now.tv_sec*1000000000+now.tv_nsec;
}
/* Video calls this with mu held. Reuse storage between pump batches. */
static void codec_record_rendered(struct lm_codec *c,int64_t pts,int64_t nano_time)
{
  if(!c->notify_rendered) return;
  if(c->rendered_count==c->rendered_capacity && c->rendered_head) {
    size_t live=c->rendered_count-c->rendered_head;
    memmove(c->rendered,c->rendered+c->rendered_head,live*sizeof *c->rendered);
    c->rendered_count=live;
    c->rendered_head=0;
  }
  if(c->rendered_count==c->rendered_capacity) {
    if(c->rendered_capacity>SIZE_MAX/2/sizeof *c->rendered) {
      c->error=1100;
      return;
    }
    size_t capacity=c->rendered_capacity ? c->rendered_capacity*2 : 8;
    struct lm_render_event *events=realloc(c->rendered,capacity*sizeof *events);
    if(!events) {
      c->error=1100;
      return;
    }
    c->rendered=events;
    c->rendered_capacity=capacity;
  }
  c->rendered[c->rendered_count++]=(struct lm_render_event) {
    pts,nano_time
  };
}
void lm_codec_render_notifications(struct lm_codec *c,bool enabled)
{
  if(!c) return;
  if(c->video) pthread_mutex_lock(&c->mu);
  c->notify_rendered=enabled;
  ++c->render_generation;
  c->rendered_count=c->rendered_head=0;
  if(c->video) pthread_mutex_unlock(&c->mu);
}
bool lm_codec_dequeue_rendered(struct lm_codec *c,int64_t *pts_us,int64_t *nano_time)
{
  if(!c) return false;
  if(c->video) pthread_mutex_lock(&c->mu);
  bool available=c->rendered_head<c->rendered_count;
  if(available) {
    const struct lm_render_event *event=&c->rendered[c->rendered_head++];
    *pts_us=event->pts_us;
    *nano_time=event->nano_time;
    if(c->rendered_head==c->rendered_count) c->rendered_head=c->rendered_count=0;
  }
  if(c->video) pthread_mutex_unlock(&c->mu);
  return available;
}

enum { LM_JOB_DECODE = 1, LM_JOB_RENDER = 2 };

static bool codec_job_push(struct lm_codec *c, const struct lm_job *j)
{
  if (c->job_n >= (int)(sizeof c->jobs / sizeof c->jobs[0])) return false;
  c->jobs[(c->job_head + c->job_n) % (int)(sizeof c->jobs / sizeof c->jobs[0])] = *j;
  lm_sink_ref(j->sink);
  ++c->job_n;
  pthread_cond_broadcast(&c->cv);
  return true;
}

/* A full ImageReader owns its buffers until the consumer releases them.
 * Keep the converted frame and its output slot while waiting; do not report
 * a render or drop the frame. Cancellation is sampled under the codec lock,
 * independently of the sink's mutex, so flush/stop/free can finish. */
static bool codec_commit_sink(struct lm_codec *c, struct lm_sink *sink,
                              int w, int h, int64_t timestamp, unsigned epoch, bool timed)
{
  for (;;) {
    pthread_mutex_lock(&c->mu);
    const bool cancelled = c->th_stop || epoch != c->epoch;
    pthread_mutex_unlock(&c->mu);
    if (cancelled) return false;
    if (sink_commit(sink,w,h,timestamp,timed)) return true;
    if (sink->commit_status!=LIQ_WOULD_BLOCK) return false;
    if (sink->images) {
      int status=liq_wait_space(sink->images,10);
      if (status!=LIQ_OK && status!=LIQ_WOULD_BLOCK) return false;
    } else sink_wait_space(sink);
  }
}

/* Only the worker touches the decoder. Keep the input slot reserved while
 * decoding without the queue lock, then publish only in the original epoch. */
static bool openh264_decode_locked(struct lm_codec *c, const uint8_t *data, size_t len,
                      int64_t pts_us, unsigned epoch)
{
  unsigned char *planes[3] = { NULL, NULL, NULL };
  struct SBufferInfo info;
  memset(&info, 0, sizeof info);
  info.uiInBsTimeStamp = (unsigned long long)pts_us;

  pthread_mutex_unlock(&c->mu);
  int st = (*c->dec)->DecodeFrameNoDelay(c->dec, data, (int)len, planes, &info);
  pthread_mutex_lock(&c->mu);
  if (epoch != c->epoch || c->th_stop) return true;
  if (st != 0) {
    static _Thread_local int warned;
    if (warned++ < 8)
      fprintf(stderr, "[media] openh264 decode state 0x%x (%zu bytes)\n",
              st, len);
    /* A concealed or dropped picture is not a codec failure; the next AU
     * usually recovers.  Only report it — unless nothing has ever decoded,
     * in which case this is not a dropped frame, it is a stream the decoder
     * cannot read.  See lm_codec::undecodable. */
    if (!c->produced_picture && !c->undecodable &&
        ++c->dec_errors >= LM_DECODE_GIVE_UP) {
      c->undecodable = true;
      fprintf(stderr,
              "[media] this H.264 stream is not decodable here: %d access "
              "units, no picture.  openh264 decodes Constrained Baseline, "
              "and Main/High with CABAC or B-frames is not that — reporting "
              "the stream unsupported so the caller stops waiting on it.\n",
              c->dec_errors);
    }
  }
  if (info.iBufferStatus != 1) return true;   /* nothing came out this time */
  c->produced_picture = true;
  c->dec_errors = 0;

  const struct SSysMEMBuffer *b = &info.UsrData.sSystemBuffer;
  int w = b->iWidth, h = b->iHeight;
  if (w <= 0 || h <= 0 || w > 8192 || h > 8192 ||
      b->iStride[0] < w || b->iStride[1] < (w + 1) / 2 ||
      !planes[0] || !planes[1] || !planes[2]) {
    fprintf(stderr, "[media] openh264 handed back an unusable picture "
                    "(%dx%d stride %d/%d) — refusing it\n",
            w, h, b->iStride[0], b->iStride[1]);
    return false;
  }

  int stride[3] = { b->iStride[0], b->iStride[1], b->iStride[1] };
  return keep_picture(c, planes, stride, w, h, (int64_t)info.uiOutYuvTimeStamp);
}

struct media_timing {
  int64_t elapsed, second;
  uint64_t count;
};

static void record_media_time(struct media_timing *t, int64_t start,
                              const char *stage, const char *unit)
{
  int64_t now = codec_render_clock();
  int64_t second = now / 1000000000;
  t->elapsed += now - start;
  ++t->count;
  if (second == t->second) return;
  if (t->second)
    fprintf(stderr, "[media-time] %s %.2f ms avg over %llu %s\n", stage,
            t->elapsed / 1e6 / t->count, (unsigned long long)t->count, unit);
  *t = (struct media_timing){ .second = second };
}

static void *codec_thread_main(void *arg)
{
  const bool timing = getenv("LUNARIA_TRACE_MEDIA_TIME") != NULL;
  struct media_timing decode = {0}, convert = {0};
  struct lm_codec *c = arg;
  pthread_mutex_lock(&c->mu);
  for (;;) {
    /* Flush is work even when there are no queued packets.  Its signal
     * must not send an idle decoder straight back to sleep. */
    while (!c->th_stop && !c->flush_decoder && !c->job_n &&
           !((c->draining ? !c->drained : c->owed) && free_outbuf(c)))
      pthread_cond_wait(&c->cv, &c->mu);
    if (c->th_stop) break;
    if (c->flush_decoder) {
      c->flush_decoder = c->owed = false;
      pthread_mutex_unlock(&c->mu);
      bool ok = true;
      if (c->dec) {
        (*c->dec)->Uninitialize(c->dec);
        ok = openh264_init(c);
      } else if (c->host_video) video_api->flush(c->host_video);
      else av.flush_buffers(c->vctx);
      pthread_mutex_lock(&c->mu);
      if (!ok) c->error = INT32_MIN;
      continue;
    }
    if (!c->job_n && !c->draining) {
      /* No input for now: a picture that is due must not wait for the next packet. */
      const unsigned epoch = c->epoch;
      pthread_mutex_unlock(&c->mu);
      const int got = video_wait(c->host_video, &c->picture);
      pthread_mutex_lock(&c->mu);
      if (epoch != c->epoch) continue;
      if (got <= 0) c->owed = false;
      else (void)avcodec_keep_frame(c);
      lm_media_wake();
      pthread_cond_broadcast(&c->cv);
      continue;
    }
    if (!c->job_n) {
      /* Past END_OF_STREAM with a slot free: pull a held-back picture. */
      const unsigned epoch = c->epoch;
      pthread_mutex_unlock(&c->mu);
      const bool got = avcodec_decode_packet(c, NULL, 0, 0, false);
      pthread_mutex_lock(&c->mu);
      if (epoch != c->epoch) continue;
      if (!got || !avcodec_keep_frame(c)) c->drained = true;
      lm_media_wake();
      pthread_cond_broadcast(&c->cv);
      continue;
    }
    struct lm_job j = c->jobs[c->job_head];
    c->job_head = (c->job_head + 1) % (int)(sizeof c->jobs / sizeof c->jobs[0]);
    --c->job_n;
    if (j.kind == LM_JOB_DECODE) {
      const bool with_csd = c->vcsd_pending && j.epoch == c->epoch;
      if (with_csd) c->vcsd_pending = false;
      c->in[j.idx].decoding = true;
      if (c->dec) {
        if (with_csd && !c->error)
          for (int i = 0; i < c->ncsd && j.epoch == c->epoch && !c->th_stop; ++i)
            if (!openh264_decode_locked(c, c->csd[i].p, c->csd[i].len, 0, j.epoch))
              c->error = INT32_MIN;
        if (j.size && j.epoch == c->epoch && !c->th_stop && !c->error &&
            !openh264_decode_locked(c, c->in[j.idx].p + j.off, (size_t)j.size, j.pts, j.epoch))
          c->error = INT32_MIN;
      } else {
        pthread_mutex_unlock(&c->mu);
        int64_t start = timing ? codec_render_clock() : 0;
        const bool got = avcodec_decode_packet(c, c->in[j.idx].p + j.off, (size_t)j.size,
                                               j.pts, with_csd);
        if (timing) record_media_time(&decode, start, "decode", "packets");
        pthread_mutex_lock(&c->mu);
        if (got && j.epoch == c->epoch) (void)avcodec_keep_frame(c);
      }
      c->in[j.idx].decoding = false;
      c->in[j.idx].queued = false;
      if (c->pending_decodes > 0) --c->pending_decodes;
      if ((j.flags & LM_BUFFER_FLAG_END_OF_STREAM) && j.epoch == c->epoch) {
        if (c->dec) c->drained = true; /* DecodeFrameNoDelay emits each picture immediately. */
        else c->draining = true;
      }
    } else if (j.kind == LM_JOB_RENDER) {
      struct lm_outbuf *o = &c->out[j.idx];
      if (j.epoch == c->epoch && j.sink && o->len && o->w > 0 && o->h > 0) {
        o->rendering = true;
        const uint64_t render_generation=c->render_generation;
        pthread_mutex_unlock(&c->mu);
        uint8_t *rgba = lm_sink_begin(j.sink, o->w, o->h);
        int64_t rendered_ns=0;
        if (rgba) {
          int64_t start = timing ? codec_render_clock() : 0;
          i420_to_rgba(o->yuv, o->w, o->h, rgba);
          if (timing) record_media_time(&convert, start, "convert", "frames");
          /* releaseOutputBuffer(index, releaseTimeNs): the frame belongs on the
           * screen at that time, not whenever the decoder was done with it.
           * Showing it as soon as it was ready put frames on screen early by
           * a varying amount, which is what judder looks like. */
          if(codec_commit_sink(c, j.sink, o->w, o->h,
                               j.surface_timestamp_ns, j.epoch,j.timed)) rendered_ns=codec_render_clock();
        }
        pthread_mutex_lock(&c->mu);
        if(rendered_ns && j.epoch==c->epoch && render_generation==c->render_generation)
          codec_record_rendered(c,o->pts_us,rendered_ns);
        o->rendering = false;
      }
      o->busy = false;
      o->ready = false;
    }
    lm_sink_free(j.sink);
    lm_media_wake();
    pthread_cond_broadcast(&c->cv);
  }
  pthread_mutex_unlock(&c->mu);
  return NULL;
}

static bool codec_thread_ensure(struct lm_codec *c)
{
  if (c->th_on) return true;
  if (pthread_create(&c->th, NULL, codec_thread_main, c) != 0) return false;
  c->th_on = true;
  return true;
}

/* AAC frames arrive raw, with the configuration in csd-0 (an
 * AudioSpecificConfig).  libavcodec's decoder reads that configuration out of
 * an ADTS header, which the same three fields describe, so each frame is given
 * one instead of teaching the emulator where AVCodecContext keeps extradata. */
static void aac_take_config(struct lm_codec *c, const uint8_t *asc, size_t len)
{
  if (len < 2) return;
  if (c->fdk_decoder) {
    uint8_t *data = (uint8_t *)asc;
    const unsigned size = (unsigned)len;
    c->aac_config = len <= UINT_MAX && !fdk.config(c->fdk_decoder, &data, &size);
    if (!c->aac_config) c->error = -1007; /* ERROR_MALFORMED */
    return;
  }
  c->aac_profile = (asc[0] >> 3) & 0x1f;              /* audioObjectType */
  c->aac_freq_idx = ((asc[0] & 0x07) << 1) | (asc[1] >> 7);
  c->aac_chan_cfg = (asc[1] >> 3) & 0x0f;
  c->aac_config = c->aac_profile >= 1 && c->aac_profile <= 4 &&
                  c->aac_freq_idx <= 12 && c->aac_chan_cfg >= 1;
  if (!c->aac_config)
    fprintf(stderr, "[media] AAC csd-0 is not a usable AudioSpecificConfig "
                    "(objectType %d, freq idx %d, channels %d)\n",
            c->aac_profile, c->aac_freq_idx, c->aac_chan_cfg);
}

static void aac_write_adts(const struct lm_codec *c, uint8_t *h, size_t payload)
{
  size_t total = payload + 7;
  h[0] = 0xff;
  h[1] = 0xf1;                                   /* MPEG-4, no CRC */
  h[2] = (uint8_t)(((c->aac_profile - 1) << 6) | (c->aac_freq_idx << 2) |
                   ((c->aac_chan_cfg >> 2) & 1));
  h[3] = (uint8_t)(((c->aac_chan_cfg & 3) << 6) | ((total >> 11) & 0x03));
  h[4] = (uint8_t)((total >> 3) & 0xff);
  h[5] = (uint8_t)(((total & 7) << 5) | 0x1f);
  h[6] = 0xfc;
}

/* Interleaved signed 16-bit, which is what MediaCodec hands back by default
 * and what the caller asked for with pcm-encoding = ENCODING_PCM_16BIT. */
static size_t aac_pack_s16(int fmt, int channels, int nb, uint8_t *const *planes,
                           int16_t *dst)
{
  if (nb <= 0 || channels <= 0) return 0;
  switch (fmt) {
  case AV_SAMPLE_FMT_S16:
    memcpy(dst, planes[0], (size_t)nb * channels * 2);
    return (size_t)nb * channels * 2;
  case AV_SAMPLE_FMT_S16P:
    for (int i = 0; i < nb; ++i)
      for (int ch = 0; ch < channels; ++ch)
        dst[i * channels + ch] = ((const int16_t *)planes[ch])[i];
    return (size_t)nb * channels * 2;
  case AV_SAMPLE_FMT_FLT:
    for (int i = 0; i < nb * channels; ++i) {
      float v = ((const float *)planes[0])[i] * 32767.0f;
      dst[i] = (int16_t)(v > 32767.f ? 32767.f : v < -32768.f ? -32768.f : v);
    }
    return (size_t)nb * channels * 2;
  case AV_SAMPLE_FMT_FLTP:
    for (int i = 0; i < nb; ++i)
      for (int ch = 0; ch < channels; ++ch) {
        float v = ((const float *)planes[ch])[i] * 32767.0f;
        dst[i * channels + ch] =
          (int16_t)(v > 32767.f ? 32767.f : v < -32768.f ? -32768.f : v);
      }
    return (size_t)nb * channels * 2;
  default:
    return 0;
  }
}

static bool decode_fdk_aac(struct lm_codec *c, const uint8_t *data, size_t len, int64_t pts_us)
{
  struct lm_outbuf *o = free_outbuf(c);
  if (!o || len > UINT_MAX) return false;
  enum { PCM_CAPACITY = 4096 * LM_AAC_MAX_CHANNELS };
  const size_t capacity = PCM_CAPACITY * sizeof(int16_t);
  if (!reserve_bytes(&o->yuv, &o->cap, capacity)) return false;
  uint8_t *input = (uint8_t *)data;
  const unsigned size = (unsigned)len;
  unsigned valid = size;
  int status = fdk.fill(c->fdk_decoder, &input, &size, &valid);
  if (status || valid) {
    c->error = -1007;
    return false;
  }
  const unsigned flags = c->fdk_clear_history ? FDK_CLEAR_HISTORY : 0;
  c->fdk_clear_history = false;
  status = fdk.decode(c->fdk_decoder, (int16_t *)o->yuv, PCM_CAPACITY, flags);
  if (status == FDK_NOT_ENOUGH_BITS) return true;
  const struct fdk_stream_info *info = fdk.info(c->fdk_decoder);
  if (status || !info || info->rate <= 0 || info->frame_size <= 0 || info->frame_size > 4096 ||
      info->channels <= 0 || info->channels > LM_AAC_MAX_CHANNELS) {
    c->error = -1007;
    return false;
  }
  o->len = (size_t)info->frame_size * info->channels * sizeof(int16_t);
  o->w = o->h = 0;
  o->pts_us = pts_us;
  o->flags = 0;
  o->sequence = ++c->output_sequence;
  o->ready = true;
  if (c->rate != info->rate || c->channels != info->channels) {
    fprintf(stderr, "[media] FDK AAC %d Hz, %d channel(s)\n", info->rate, info->channels);
    c->announced_format = false;
  }
  c->rate = info->rate;
  c->channels = info->channels;
  return true;
}

static bool decode_aac(struct lm_codec *c, const uint8_t *data, size_t len,
                       int64_t pts_us)
{
  if (!c->aac_config || !len) return true;
  if (c->fdk_decoder) return decode_fdk_aac(c, data, len, pts_us);

  /* One ADTS frame: header + payload, in a buffer libavcodec may read a
   * little past (it wants FF_INPUT_BUFFER_PADDING_SIZE of slack). */
  uint8_t *pdata = padded_packet(c, 7, data, len);
  if (!pdata) return false;
  aac_write_adts(c, pdata, len);

  unsigned char pkt[AVPKT_BYTES];
  memset(pkt, 0, sizeof pkt);
  av.init_packet(pkt);
  int32_t psize = (int32_t)(len + 7);
  memcpy(pkt + AVPKT_DATA_OFF, &pdata, sizeof pdata);
  memcpy(pkt + AVPKT_SIZE_OFF, &psize, 4);

  int got = 0;
  int used = av.decode_audio4(c->actx, c->aframe, &got, pkt);
  if (used < 0 || !got) {
    static int warned;
    if (used < 0 && warned++ < 8)
      fprintf(stderr, "[media] AAC decode failed (%d) on %zu bytes\n", used, len);
    if(used<0) c->error=-1007; /* ERROR_MALFORMED */
    return used>=0;
  }

  uint8_t *planes[8];
  int32_t nb, fmt;
  memcpy(planes, (const uint8_t *)c->aframe + AVFRAME_DATA_OFF, sizeof planes);
  memcpy(&nb, (const uint8_t *)c->aframe + AVFRAME_NB_SAMPLES_OFF, 4);
  memcpy(&fmt, (const uint8_t *)c->aframe + AVFRAME_FORMAT_OFF, 4);
  int ch = av.frame_channels(c->aframe);
  int rate = av.frame_sample_rate(c->aframe);
  if (nb <= 0 || nb > 65536 || ch <= 0 || ch > LM_AAC_MAX_CHANNELS || rate <= 0 || !planes[0]) {
    fprintf(stderr, "[media] libavcodec AVFrame does not match the layout this "
                    "build assumes (%d samples, %d ch, %d Hz) — dropping audio\n",
            nb, ch, rate);
    return false;
  }

  struct lm_outbuf *o = free_outbuf(c);
  if (!o) return true;

  size_t need = (size_t)nb * ch * 2;
  if (!reserve_bytes(&o->yuv, &o->cap, need)) return false;
  o->len = aac_pack_s16(fmt, ch, nb, planes, (int16_t *)o->yuv);
  if (!o->len) {
    static int warned;
    if (warned++ < 4)
      fprintf(stderr, "[media] AAC sample format %d is not one this build "
                      "converts\n", fmt);
    return true;
  }
  o->w = o->h = 0;
  o->pts_us = pts_us;
  o->flags = 0;
  o->sequence = ++c->output_sequence;
  o->ready = true;
  if (c->rate != rate || c->channels != ch)
    fprintf(stderr, "[media] AAC %d Hz, %d channel(s)\n", rate, ch);
  c->rate = rate;
  c->channels = ch;
  return true;
}

void lm_codec_audio_format(const struct lm_codec *c, int *rate, int *channels)
{
  if (rate) *rate = c ? c->rate : 0;
  if (channels) *channels = c ? c->channels : 0;
}

bool lm_codec_undecodable(struct lm_codec *c)
{
  if (!c || !c->video) return false;
  pthread_mutex_lock(&c->mu);
  bool failed = c->undecodable;
  pthread_mutex_unlock(&c->mu);
  return failed;
}

int lm_codec_error(struct lm_codec *c)
{
  if(!c) return 0;
  if(c->video) pthread_mutex_lock(&c->mu);
  int error=c->error ? c->error : c->undecodable ? -1010 : 0;
  if(c->video) pthread_mutex_unlock(&c->mu);
  return error;
}

bool lm_codec_is_video(const struct lm_codec *c)
{
  return c && c->video;
}
bool lm_codec_image_reader_supported(const struct lm_codec *c)
{
  return c && c->video;
}

const char *lm_codec_mime(const struct lm_codec *c)
{
  if (!c || !c->video || !c->mime[0]) return NULL;
  return c->mime;
}

bool lm_codec_start(struct lm_codec *c)
{
  if (!c) return false;
  c->started = true;
  /* configure() collected csd-0 / csd-1; the platform feeds them at start(),
   * before any sample.  Doing it here means a caller that never queues its
   * own codec-config buffer still gets a configured decoder. */
  if (c->video) {
    pthread_mutex_lock(&c->mu);
    c->vcsd_pending = c->ncsd > 0;
    pthread_mutex_unlock(&c->mu);
  }
  else if (c->ncsd) aac_take_config(c, c->csd[0].p, c->csd[0].len);
  return true;
}

void lm_codec_stop(struct lm_codec *c)
{
  if (!c) return;
  c->started = false;
  lm_codec_flush(c);
}

static void codec_flush_locked(struct lm_codec *c)
{
  c->rendered_count=c->rendered_head=0;
  /* With a codec thread, an input buffer it is decoding and an output it
   * is converting stay its own until it hands them back; everything else is
   * returned now.  Queued-but-unstarted decodes are dropped below. */
  int inflight = 0;
  for (int i = 0; i < LM_IN_BUFS; ++i) {
    if (c->in[i].decoding) {
      ++inflight;
      continue;
    }
    c->in[i].queued = false;
  }
  if (c->video) c->pending_decodes = inflight;
  for (int i = 0; i < LM_OUT_BUFS; ++i) {
    if (c->out[i].rendering) continue;
    c->out[i].busy = false;
    c->out[i].ready = false;
  }
  c->got_eos = c->sent_eos = false;
  /* MediaCodec.flush() discards every reference picture too: the next
   * sample after a seek or a loop starts from its own keyframe.  The codec
   * thread owns the context, so it does the flushing; everything it had
   * queued or in hand belongs to the old epoch and is dropped. */
  if (c->video) {
    ++c->epoch;
    c->vcsd_pending = c->ncsd > 0;
    for (int i = 0; i < c->job_n; ++i)
      lm_sink_free(c->jobs[(c->job_head + i) % (int)(sizeof c->jobs / sizeof c->jobs[0])].sink);
    c->job_n = 0;
    c->flush_decoder = true;
    c->draining = c->drained = false;
    pthread_cond_broadcast(&c->cv);
  }
}

void lm_codec_flush(struct lm_codec *c)
{
  if (!c) return;
  if (c->video) pthread_mutex_lock(&c->mu);
  codec_flush_locked(c);
  if(c->actx) av.flush_buffers(c->actx);
  if (c->fdk_decoder) {
    (void)fdk.set(c->fdk_decoder, FDK_CLEAR_BUFFER, 1);
    c->fdk_clear_history = true;
  }
  if (c->video) pthread_mutex_unlock(&c->mu);
}

/* Caller holds the decoder mutex for threaded codecs. */
static int codec_input_credit(const struct lm_codec *c)
{
  int credit = c->video ? -c->pending_decodes : 0;
  for (int i = 0; i < LM_OUT_BUFS; ++i)
    if (!c->out[i].busy && !c->out[i].ready) ++credit;
  for (int i = 0; i < LM_IN_BUFS; ++i)
    if (c->in[i].queued && (!c->video || !c->in[i].submitted)) --credit;
  return credit;
}

bool lm_codec_dequeue_ready(struct lm_codec *c, bool output)
{
  if (!c || !c->started) return true;
  if (c->video) pthread_mutex_lock(&c->mu);
  bool ready = c->error != 0;
  if (output) {
    ready |= !c->announced_format && (c->video ? c->width : c->rate) > 0;
    ready |= c->got_eos && !c->sent_eos &&
             (!c->video || (!c->pending_decodes && c->drained)) &&
             free_outbuf(c) != NULL;
    for (int i = 0; !ready && i < LM_OUT_BUFS; ++i)
      ready = c->out[i].ready && !c->out[i].busy;
  } else if (codec_input_credit(c) > 0) {
    for (int i = 0; !ready && i < LM_IN_BUFS; ++i)
      ready = !c->in[i].queued;
  }
  if (c->video) pthread_mutex_unlock(&c->mu);
  return ready;
}

int lm_codec_dequeue_input(struct lm_codec *c)
{
  if (!c || !c->started) return -1;
  if (c->video) pthread_mutex_lock(&c->mu);
  int got = -1;
  if (codec_input_credit(c) > 0) {
    for (int i = 0; i < LM_IN_BUFS; ++i) {
      if (c->in[i].queued) continue;
      if (!c->in[i].p) {
        c->in[i].p = malloc(LM_IN_CAP);
        if (!c->in[i].p) break;
        c->in[i].cap = LM_IN_CAP;
      }
      c->in[i].queued = true;
      c->in[i].submitted = false;
      got = i;
      break;
    }
  }
  if (c->video) pthread_mutex_unlock(&c->mu);
  return got;
}

uint8_t *lm_codec_input_buffer(struct lm_codec *c, int idx, size_t *cap)
{
  if (!c || idx < 0 || idx >= LM_IN_BUFS || !c->in[idx].p) return NULL;
  if (cap) *cap = c->in[idx].cap;
  return c->in[idx].p;
}

bool lm_codec_queue_input(struct lm_codec *c, int idx, int offset, int size,
                          int64_t pts_us, int flags)
{
  if (!c || idx < 0 || idx >= LM_IN_BUFS || !c->in[idx].p) return false;
  if (offset < 0 || size < 0 ||
      (size_t)offset + (size_t)size > c->in[idx].cap) return false;

  if (c->video) {
    pthread_mutex_lock(&c->mu);
    c->in[idx].submitted = true;
    if (flags & LM_BUFFER_FLAG_END_OF_STREAM) c->got_eos = true;
    bool ok = false;
    if ((size > 0 || (flags & LM_BUFFER_FLAG_END_OF_STREAM)) &&
        codec_thread_ensure(c)) {
      struct lm_job j = { LM_JOB_DECODE, idx, offset, size, flags, pts_us,
               NULL, c->epoch, 0, false
      };
      ok = codec_job_push(c, &j);
      if (ok) ++c->pending_decodes;
    }
    if (!ok) {
      c->in[idx].queued = false;
      if(size>0 || (flags&LM_BUFFER_FLAG_END_OF_STREAM)) c->error=1100;
    }
    pthread_mutex_unlock(&c->mu);
    if (trace_media())
      fprintf(stderr, "[media] queueInput idx=%d size=%d pts=%lld flags=0x%x\n",
              idx, size, (long long)pts_us, flags);
    return true;
  }
  c->in[idx].queued = false;
  if (flags & LM_BUFFER_FLAG_END_OF_STREAM) c->got_eos = true;
  if (trace_media())
    fprintf(stderr, "[media] queueInput idx=%d size=%d pts=%lld flags=0x%x\n",
            idx, size, (long long)pts_us, flags);
  if (size > 0) {
    bool decoded=true;
    if (flags & LM_BUFFER_FLAG_CODEC_CONFIG)
      aac_take_config(c, c->in[idx].p + offset, (size_t)size);
    else
      decoded=decode_aac(c, c->in[idx].p + offset, (size_t)size, pts_us);
    if(!decoded && !c->error) c->error=INT32_MIN;
  }
  lm_media_wake();
  return true;
}

static int codec_dequeue_output_locked(struct lm_codec *c, int64_t *pts_us,
                                       int *size, int *flags)
{
  if (pts_us) *pts_us = 0;
  if (size) *size = 0;
  if (flags) *flags = 0;
  if (!c || !c->started) return LM_INFO_TRY_AGAIN_LATER;

  /* The format is known once the first picture has been decoded, and the
   * platform reports it before handing that picture over. */
  if ((c->video ? c->width : c->rate) > 0 && !c->announced_format) {
    c->announced_format = true;
    if (trace_media())
      fprintf(stderr, "[media] dequeueOutput -> format changed %dx%d/%dHz\n",
              c->width, c->height, c->rate);
    return LM_INFO_OUTPUT_FORMAT_CHANGED;
  }

  /* Buffer indices are reused as soon as the caller releases them. */
  int oldest = -1;
  for (int i = 0; i < LM_OUT_BUFS; ++i) {
    if (!c->out[i].ready || c->out[i].busy) continue;
    if (oldest < 0 || c->out[i].sequence < c->out[oldest].sequence) oldest = i;
  }
  if (oldest >= 0) {
    struct lm_outbuf *o = &c->out[oldest];
    o->busy = true;
    o->ready = false;
    if (pts_us) *pts_us = o->pts_us;
    if (size) *size = (int)o->len;
    if (flags) *flags = o->flags;
    if (trace_media())
      fprintf(stderr, "[media] dequeueOutput idx=%d size=%d pts=%lld\n",
              oldest, (int)o->len, (long long)o->pts_us);
    return oldest;
  }

  /* Pictures libavcodec holds back for B-frame reordering are pulled by the
   * codec thread once it has seen END_OF_STREAM; the stream ends only when
   * it has run out of them and nothing is still being decoded. */
  if (c->video && c->got_eos && (c->pending_decodes || !c->drained))
    return LM_INFO_TRY_AGAIN_LATER;

  /* Everything queued has come out; only then does the stream end. */
  if (c->got_eos && !c->sent_eos) {
    for (int i = 0; i < LM_OUT_BUFS; ++i) {
      if (c->out[i].busy) continue;
      c->sent_eos = true;
      c->out[i].busy = true;
      c->out[i].len = 0;
      c->out[i].pts_us = 0;
      c->out[i].flags = LM_BUFFER_FLAG_END_OF_STREAM;
      if (flags) *flags = LM_BUFFER_FLAG_END_OF_STREAM;
      return i;
    }
  }
  return LM_INFO_TRY_AGAIN_LATER;
}

int lm_codec_dequeue_output(struct lm_codec *c, int64_t *pts_us, int *size,
                            int *flags)
{
  if (c && c->video) {
    pthread_mutex_lock(&c->mu);
    int r = codec_dequeue_output_locked(c, pts_us, size, flags);
    pthread_mutex_unlock(&c->mu);
    return r;
  }
  return codec_dequeue_output_locked(c, pts_us, size, flags);
}

void lm_codec_output_size(struct lm_codec *c, int *w, int *h)
{
  if (c && c->video) pthread_mutex_lock(&c->mu);
  if (w) *w = c ? c->width : 0;
  if (h) *h = c ? c->height : 0;
  if (c && c->video) pthread_mutex_unlock(&c->mu);
}

/* Translate libavutil's matrix and range to MediaFormat values. When the
 * stream does not specify a matrix, use Android's size-based defaults. */
void lm_codec_output_color(struct lm_codec *c, int *standard, int *range)
{
  if (c->video) pthread_mutex_lock(&c->mu);
  int matrix = c->color_matrix, av_range = c->color_range;
  int w = c->width, h = c->height;
  if (c->video) pthread_mutex_unlock(&c->mu);

  *range = av_range == 2 ? 1 : 2; /* JPEG/full, MPEG/limited or unspecified */
  switch (matrix) {
  case 1: *standard = 1; return; /* BT.709 */
  case 5: *standard = 2; return; /* BT.470BG / BT.601 625 */
  case 6: *standard = 4; return; /* SMPTE 170M / BT.601 525 */
  case 9:
  case 10: *standard = 6; return; /* BT.2020 */
  }
  int major = w > h ? w : h;
  int minor = w > h ? h : w;
  *standard = major >= 3840 || (int64_t)w * h >= 3840 * 1634 ? 6 :
              major <= 720 && minor <= 480 ? 4 :
              major <= 720 && minor <= 576 ? 2 : 1;
}

const uint8_t *lm_codec_output_buffer(struct lm_codec *c, int idx, size_t *len)
{
  if (!c || idx < 0 || idx >= LM_OUT_BUFS || !c->out[idx].busy) return NULL;
  if (len) *len = c->out[idx].len;
  return c->out[idx].yuv;
}

/* BT.601 limited range, the matrix H.264 streams default to. */
static inline uint8_t clamp8(int v)
{
  return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
}

/* Chroma is shared by a 2x2 block, so its three products are computed once per
 * pair of pixels rather than once per pixel, and the luma row is walked with a
 * pointer instead of being re-indexed from the base on every sample.  At 720p
 * this runs 921,600 times a frame, at video rate, on the thread the guest is
 * waiting on -- the arithmetic per pixel is the whole cost. */
#if defined(__SSE2__)
/* Split the scalar coefficients into multiples of 256 and a remainder.
 * With Y in [-16,239] and U,V in [-128,127], even the largest rounded
 * remainder (42*Y - 100*U + 48*V + 128) fits in a signed 16-bit lane.
 * The shift therefore rounds exactly as the scalar and NEON paths do. */
static int i420_row_sse2(const uint8_t *yr, const uint8_t *ur, const uint8_t *vr,
                         uint8_t *dst, int w)
{
  const __m128i zero = _mm_setzero_si128();
  const __m128i c16 = _mm_set1_epi16(16), c128 = _mm_set1_epi16(128);
  const __m128i alpha = _mm_set1_epi8((char)255);
  int x = 0;
  for (; w - x >= 16; x += 16) {
    const __m128i y = _mm_loadu_si128((const void *)(yr + x));
    const __m128i u8 = _mm_loadl_epi64((const void *)(ur + x / 2));
    const __m128i v8 = _mm_loadl_epi64((const void *)(vr + x / 2));
    const __m128i u = _mm_sub_epi16(_mm_unpacklo_epi8(u8, zero), c128);
    const __m128i v = _mm_sub_epi16(_mm_unpacklo_epi8(v8, zero), c128);
    /* Keep even and odd luma samples in separate vectors so both can
     * use the same eight chroma values without expanding them. */
    const __m128i red = _mm_mullo_epi16(v, _mm_set1_epi16(-103));
    const __m128i green = _mm_sub_epi16(_mm_mullo_epi16(v, _mm_set1_epi16(48)),
                                        _mm_mullo_epi16(u, _mm_set1_epi16(100)));
    const __m128i blue = _mm_slli_epi16(u, 2);
    __m128i r[2], g[2], b[2];
    for (int odd = 0; odd < 2; ++odd) {
      const __m128i luma = odd ? _mm_srli_epi16(y, 8) : _mm_and_si128(y, _mm_set1_epi16(255));
      const __m128i yy = _mm_sub_epi16(luma, c16);
      const __m128i frac = _mm_add_epi16(_mm_mullo_epi16(yy, _mm_set1_epi16(42)), c128);
      r[odd] = _mm_add_epi16(_mm_add_epi16(yy, _mm_slli_epi16(v, 1)),
                             _mm_srai_epi16(_mm_add_epi16(frac, red), 8));
      g[odd] = _mm_add_epi16(_mm_sub_epi16(yy, v),
                             _mm_srai_epi16(_mm_add_epi16(frac, green), 8));
      b[odd] = _mm_add_epi16(_mm_add_epi16(yy, _mm_slli_epi16(u, 1)),
                             _mm_srai_epi16(_mm_add_epi16(frac, blue), 8));
    }
    const __m128i r8 = _mm_packus_epi16(_mm_unpacklo_epi16(r[0], r[1]), _mm_unpackhi_epi16(r[0], r[1]));
    const __m128i g8 = _mm_packus_epi16(_mm_unpacklo_epi16(g[0], g[1]), _mm_unpackhi_epi16(g[0], g[1]));
    const __m128i b8 = _mm_packus_epi16(_mm_unpacklo_epi16(b[0], b[1]), _mm_unpackhi_epi16(b[0], b[1]));
    const __m128i rg_lo = _mm_unpacklo_epi8(r8, g8), rg_hi = _mm_unpackhi_epi8(r8, g8);
    const __m128i ba_lo = _mm_unpacklo_epi8(b8, alpha), ba_hi = _mm_unpackhi_epi8(b8, alpha);
    uint8_t *d = dst + (size_t)x * 4;
    _mm_storeu_si128((void *)(d +  0), _mm_unpacklo_epi16(rg_lo, ba_lo));
    _mm_storeu_si128((void *)(d + 16), _mm_unpackhi_epi16(rg_lo, ba_lo));
    _mm_storeu_si128((void *)(d + 32), _mm_unpacklo_epi16(rg_hi, ba_hi));
    _mm_storeu_si128((void *)(d + 48), _mm_unpackhi_epi16(rg_hi, ba_hi));
  }
  return x;
}
#elif defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>

static inline uint8x8_t i420_pack_channel(int32x4_t lo, int32x4_t hi)
{
  /* Round, shift and clamp as in the scalar (value + 128) >> 8. */
  return vqmovn_u16(vcombine_u16(vqrshrun_n_s32(lo, 8), vqrshrun_n_s32(hi, 8)));
}

static inline uint8x8x4_t i420_neon_pixels(uint8x8_t y8, int16x8_t u, int16x8_t v)
{
  const int16x8_t y = vreinterpretq_s16_u16(vsubl_u8(y8, vdup_n_u8(16)));
  const int32x4_t lo = vmull_n_s16(vget_low_s16(y), 298);
  const int32x4_t hi = vmull_n_s16(vget_high_s16(y), 298);
  const int16x4_t ul = vget_low_s16(u), uh = vget_high_s16(u);
  const int16x4_t vl = vget_low_s16(v), vh = vget_high_s16(v);
  uint8x8x4_t rgba;
  rgba.val[0] = i420_pack_channel(vmlal_n_s16(lo, vl, 409), vmlal_n_s16(hi, vh, 409));
  rgba.val[1] = i420_pack_channel(vmlsl_n_s16(vmlsl_n_s16(lo, ul, 100), vl, 208),
                                 vmlsl_n_s16(vmlsl_n_s16(hi, uh, 100), vh, 208));
  rgba.val[2] = i420_pack_channel(vmlal_n_s16(lo, ul, 516), vmlal_n_s16(hi, uh, 516));
  rgba.val[3] = vdup_n_u8(255);
  return rgba;
}

static int i420_row_neon(const uint8_t *yr, const uint8_t *ur, const uint8_t *vr,
                         uint8_t *dst, int w)
{
  const uint8x8_t center = vdup_n_u8(128);
  int x = 0;
  /* Packed planes need no row or pointer alignment. Each load stays inside
   * the current row, with the scalar loop handling the remaining pixels. */
  for (; w - x >= 16; x += 16) {
    const uint8x16_t y = vld1q_u8(yr + x);
    const int16x8_t u = vreinterpretq_s16_u16(vsubl_u8(vld1_u8(ur + x / 2), center));
    const int16x8_t v = vreinterpretq_s16_u16(vsubl_u8(vld1_u8(vr + x / 2), center));
    uint8_t *d = dst + (size_t)x * 4;
    vst4_u8(d, i420_neon_pixels(vget_low_u8(y), vzip1q_s16(u, u), vzip1q_s16(v, v)));
    vst4_u8(d + 32, i420_neon_pixels(vget_high_u8(y), vzip2q_s16(u, u), vzip2q_s16(v, v)));
  }
  return x;
}
#endif

static void i420_to_rgba(const uint8_t *yuv, int w, int h, uint8_t *rgba)
{
  const int cw = (w + 1) / 2, ch = (h + 1) / 2;
  const uint8_t *yp = yuv;
  const uint8_t *up = yuv + (size_t)w * h;
  const uint8_t *vp = up + (size_t)cw * ch;
  int y;

  for (y = 0; y < h; ++y) {
    const uint8_t *yr = yp + (size_t)y * w;
    const uint8_t *ur = up + (size_t)(y / 2) * cw;
    const uint8_t *vr = vp + (size_t)(y / 2) * cw;
    uint8_t *dst = rgba + (size_t)y * w * 4;
    int x = 0;
#if defined(__SSE2__) || (defined(__aarch64__) && defined(__ARM_NEON))
    {
#if defined(__SSE2__)
      const int done = i420_row_sse2(yr, ur, vr, dst, w);
#else
      const int done = i420_row_neon(yr, ur, vr, dst, w);
#endif
      yr += done;
      ur += done / 2;
      vr += done / 2;
      dst += (size_t)done * 4;
      x = done;
    }
#endif
    for (; x + 1 < w; x += 2) {
      const int d = *ur++ - 128;
      const int e = *vr++ - 128;
      const int r = 409 * e + 128;
      const int g = -100 * d - 208 * e + 128;
      const int b = 516 * d + 128;
      int y298 = 298 * (*yr++ - 16);
      dst[0] = clamp8((y298 + r) >> 8);
      dst[1] = clamp8((y298 + g) >> 8);
      dst[2] = clamp8((y298 + b) >> 8);
      dst[3] = 255;
      y298 = 298 * (*yr++ - 16);
      dst[4] = clamp8((y298 + r) >> 8);
      dst[5] = clamp8((y298 + g) >> 8);
      dst[6] = clamp8((y298 + b) >> 8);
      dst[7] = 255;
      dst += 8;
    }
    if (x < w) {                      /* odd width: one trailing pixel */
      const int d = *ur - 128, e = *vr - 128;
      const int y298 = 298 * (*yr - 16);
      dst[0] = clamp8((y298 + 409 * e + 128) >> 8);
      dst[1] = clamp8((y298 - 100 * d - 208 * e + 128) >> 8);
      dst[2] = clamp8((y298 + 516 * d + 128) >> 8);
      dst[3] = 255;
    }
  }
}

static void codec_release_output(struct lm_codec *c, int idx, bool render,
                                 struct lm_sink *sink, bool update_timestamp,
                                 int64_t timestamp_ns)
{
  if (!c || idx < 0 || idx >= LM_OUT_BUFS) return;
  if (c->video) {
    pthread_mutex_lock(&c->mu);
    if (c->out[idx].busy) {
      struct lm_job j = { .kind=LM_JOB_RENDER, .idx=idx, .sink=sink,
                                                           .epoch=c->epoch, .surface_timestamp_ns=update_timestamp
                                                             ? timestamp_ns : (int64_t)((uint64_t)c->out[idx].pts_us * 1000u),
        .timed=update_timestamp
      };
      if (!(render && sink && codec_thread_ensure(c) && codec_job_push(c, &j))) {
        c->out[idx].busy = false;
        c->out[idx].ready = false;
        pthread_cond_broadcast(&c->cv);
      }
    }
    pthread_mutex_unlock(&c->mu);
    if (trace_media())
      fprintf(stderr, "[media] releaseOutput idx=%d render=%d sink=%p\n",
              idx, (int)render, (void *)sink);
    return;
  }
  c->out[idx].busy = false;
  c->out[idx].ready = false;
}

/* The Surface timestamp is independent of the media PTS reported by
 * onFrameRendered.  The boolean overload retains the decoded PTS. */
void lm_codec_release_output(struct lm_codec *c, int idx, bool render,
                             struct lm_sink *sink)
{
  codec_release_output(c, idx, render, sink, false, 0);
  lm_media_wake();
}

void lm_codec_release_output_at(struct lm_codec *c, int idx,
                                struct lm_sink *sink, int64_t timestamp_ns)
{
  codec_release_output(c, idx, true, sink, true, timestamp_ns);
}

/* ------------------------------------------------------------------------ *
 * MP4 demuxing
 *
 * The moov box is read into memory whole (it is the index, tens of KB); the
 * media data stays on disk and samples are luna_file_pread() on demand.  Everything the
 * players need is derived once at open() into a flat per-track sample table,
 * because both MediaExtractor and MediaPlayer walk samples in order and asking
 * the chunk tables per sample would be quadratic.
 * ------------------------------------------------------------------------ */

#define LM_MP4_MAX_TRACKS 8

struct lm_mp4_sample {
  int64_t  offset;
  int64_t  pts_us;
};

struct lm_mp4_track {
  char     mime[32];
  uint32_t timescale;
  int64_t  duration_us;
  int      width, height;
  int      rate, channels;
  uint8_t *csd;
  size_t   csd_len;
  int      nal_len;                 /* AVC/HEVC length-prefix width */
  struct lm_mp4_sample *s;
  int      ns;
  uint32_t fixed_size;
  uint32_t *sizes;        /* absent for fixed-size samples */
  uint32_t *sync;         /* one bit per sample, NULL means all sync */
  bool     ordered_pts;   /* nondecreasing presentation timestamps */
};

struct lm_mp4 {
  int      fd;                      /* our own dup() */
  int64_t  base;
  int64_t  length;
  lm_media_read_at reader;
  void *reader_context;
  void (*reader_destroy)(void *);
  struct lm_mp4_track t[LM_MP4_MAX_TRACKS];
  int      nt;
  uint8_t *buf;                     /* the sample handed to the last caller */
  size_t   buf_cap;
};

static uint32_t rd32(const uint8_t *p) {
  return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
         ((uint32_t)p[2] << 8) | p[3];
}
static uint16_t rd16(const uint8_t *p) {
  return (uint16_t)(((uint32_t)p[0] << 8) | p[1]);
}
static uint64_t rd64(const uint8_t *p) {
  return ((uint64_t)rd32(p) << 32) | rd32(p + 4);
}

/* Walks the children of one box body, calling `fn` per child. */
struct lm_box_walk {
  void (*fn)(void *ctx, const char *type, const uint8_t *body, size_t len);
  void *ctx;
};

static void lm_box_children(const uint8_t *p, size_t len,
                            const struct lm_box_walk *w)
{
  size_t off = 0;
  while (off + 8 <= len) {
    uint64_t size = rd32(p + off);
    char type[5] = { (char)p[off + 4], (char)p[off + 5],
                     (char)p[off + 6], (char)p[off + 7], 0
                   };
    size_t hdr = 8;
    if (size == 1) {
      if (off + 16 > len) return;
      size = rd64(p + off + 8);
      hdr = 16;
    } else if (size == 0) {
      size = len - off;
    }
    if (size < hdr || off + size > len) return;
    w->fn(w->ctx, type, p + off + hdr, (size_t)size - hdr);
    off += (size_t)size;
  }
}

/* --- one track's sample tables, as read out of stbl ---------------------- */
struct lm_stbl {
  struct lm_mp4_track *tr;
  /* stts */
  const uint8_t *stts;
  uint32_t stts_n;
  /* ctts */
  const uint8_t *ctts;
  uint32_t ctts_n;
  int ctts_ver;
  /* stss */
  const uint8_t *stss;
  uint32_t stss_n;
  /* stsz */
  const uint8_t *stsz;
  uint32_t stsz_n;
  uint32_t stsz_fixed;
  /* stsc */
  const uint8_t *stsc;
  uint32_t stsc_n;
  /* stco / co64 */
  const uint8_t *stco;
  uint32_t stco_n;
  bool co64;
};

/* Both configuration records contain arrays of length-prefixed NALs.
 * A NULL destination measures the Annex B output without writing it. */
static inline bool config_nals(const uint8_t *p, size_t len, bool hevc,
                               uint8_t *dst, size_t *size)
{
  size_t off = hevc ? 23 : 5, used = 0;
  unsigned arrays = hevc ? p[22] : 2;
  for (unsigned i = 0; i < arrays; ++i) {
    unsigned count;
    if (hevc) {
      if (len - off < 3) return false;
      count = rd16(p + off + 1);
      off += 3;
    } else {
      if (off == len) return false;
      count = p[off++];
      if (!i) count &= 31;  /* SPS count has three reserved bits. */
    }
    for (unsigned j = 0; j < count; ++j) {
      if (len - off < 2) return false;
      size_t n = rd16(p + off);
      off += 2;
      if (n > len - off || (hevc && n < 2)) return false;
      if (dst) {
        /* A malformed record can claim more array headers than it contains. */
        if (used + 4 + n > *size) return false;
        memcpy(dst + used, "\0\0\0\1", 4);
        memcpy(dst + used + 4, p + off, n);
      }
      off += n;
      used += 4 + n;
    }
  }
  *size = used;
  /* AVC may carry profile extensions after the PPS array. */
  return !hevc || (off == len && used);
}

static inline void video_config(struct lm_mp4_track *tr, const uint8_t *p, size_t len, bool hevc)
{
  if (len < (hevc ? 30u : 7u) || len > SIZE_MAX / 2) return;
  size_t size;
  if (hevc) {
    if (p[0] != 1 || !p[22]) return;
    /* Each array has a 3-byte header. Each NAL adds two bytes to
     * at least four input bytes when replacing its length. */
    size_t headers = 23 + 3u * p[22];
    if (headers >= len) return;
    size = len - headers;
    size += size / 2;
  } else if (!config_nals(p, len, false, NULL, &size)) return;
  uint8_t *out = size ? malloc(size) : NULL;
  if (size && !out) return;
  if (size && !config_nals(p, len, hevc, out, &size)) {
    free(out);
    return;
  }
  free(tr->csd);
  tr->csd = out;
  tr->csd_len = size;
  tr->nal_len = (p[hevc ? 21 : 4] & 3) + 1;
}

/* Extract DecoderSpecificInfo (tag 0x05) from an esds box. */
static void lm_esds_to_csd(struct lm_mp4_track *tr, const uint8_t *p, size_t len)
{
  size_t off = 4;                                 /* version + flags */
  while (off + 2 <= len) {
    uint8_t tag = p[off++];
    size_t size = 0;
    for (int i = 0; i < 4 && off < len; ++i) {
      uint8_t b = p[off++];
      size = (size << 7) | (b & 0x7f);
      if (!(b & 0x80)) break;
    }
    if (off + size > len) return;
    if (tag == 0x03) {                           /* ES_Descriptor */
      off += 3;                                 /* ES_ID + flags */
      continue;
    }
    if (tag == 0x04) {                           /* DecoderConfigDescriptor */
      off += 13;
      continue;
    }
    if (tag == 0x05) {                           /* DecoderSpecificInfo */
      uint8_t *csd = malloc(size ? size : 1);
      if (!csd) return;
      memcpy(csd, p + off, size);
      free(tr->csd);
      tr->csd = csd;
      tr->csd_len = size;
      return;
    }
    off += size;
  }
}

static void lm_stsd_child(void *ctx, const char *type, const uint8_t *body,
                          size_t len)
{
  struct lm_mp4_track *tr = ctx;
  if (!strcmp(type, "avcC")) video_config(tr, body, len, false);
  else if (!strcmp(type, "hvcC")) video_config(tr, body, len, true);
  else if (!strcmp(type, "esds")) lm_esds_to_csd(tr, body, len);
}

static void lm_stsd_entry(void *ctx, const char *type, const uint8_t *body,
                          size_t len)
{
  struct lm_mp4_track *tr = ctx;
  struct lm_box_walk w = { lm_stsd_child, tr };
  const bool mpeg4 = !strcmp(type, "mp4v");
  const bool hevc = !strcmp(type, "hvc1") || !strcmp(type, "hev1");
  if (mpeg4 || hevc || !strcmp(type, "avc1") || !strcmp(type, "avc3")) {
    snprintf(tr->mime, sizeof tr->mime, "%s",
             mpeg4 ? "video/mp4v-es" : hevc ? "video/hevc" : "video/avc");
    if (len >= 32) {
      tr->width  = rd16(body + 24);
      tr->height = rd16(body + 26);
    }
    if (len > 78) lm_box_children(body + 78, len - 78, &w);
  } else if (!strcmp(type, "mp4a")) {
    snprintf(tr->mime, sizeof tr->mime, "audio/mp4a-latm");
    if (len >= 28) {
      tr->channels = rd16(body + 16);
      tr->rate     = rd16(body + 24);            /* 16.16, integer part */
    }
    if (len > 28) lm_box_children(body + 28, len - 28, &w);
  }
}

static void lm_stbl_child(void *ctx, const char *type, const uint8_t *body,
                          size_t len)
{
  struct lm_stbl *st = ctx;
  if (!strcmp(type, "stsd")) {
    if (len < 8) return;
    struct lm_box_walk w = { lm_stsd_entry, st->tr };
    lm_box_children(body + 8, len - 8, &w);
  } else if (!strcmp(type, "stts") && len >= 8) {
    st->stts = body + 8;
    st->stts_n = rd32(body + 4);
    if (st->stts_n > (len - 8) / 8) st->stts_n = (uint32_t)(len - 8) / 8;
  } else if (!strcmp(type, "ctts") && len >= 8) {
    st->ctts = body + 8;
    st->ctts_n = rd32(body + 4);
    st->ctts_ver = body[0];
    if (st->ctts_n > (len - 8) / 8) st->ctts_n = (uint32_t)(len - 8) / 8;
  } else if (!strcmp(type, "stss") && len >= 8) {
    st->stss = body + 8;
    st->stss_n = rd32(body + 4);
    if (st->stss_n > (len - 8) / 4) st->stss_n = (uint32_t)(len - 8) / 4;
  } else if (!strcmp(type, "stsz") && len >= 12) {
    st->stsz_fixed = rd32(body + 4);
    st->stsz_n = rd32(body + 8);
    st->stsz = body + 12;
    if (!st->stsz_fixed && st->stsz_n > (len - 12) / 4)
      st->stsz_n = (uint32_t)(len - 12) / 4;
  } else if (!strcmp(type, "stsc") && len >= 8) {
    st->stsc = body + 8;
    st->stsc_n = rd32(body + 4);
    if (st->stsc_n > (len - 8) / 12) st->stsc_n = (uint32_t)(len - 8) / 12;
  } else if (!strcmp(type, "stco") && len >= 8) {
    st->stco = body + 8;
    st->stco_n = rd32(body + 4);
    st->co64 = false;
    if (st->stco_n > (len - 8) / 4) st->stco_n = (uint32_t)(len - 8) / 4;
  } else if (!strcmp(type, "co64") && len >= 8) {
    st->stco = body + 8;
    st->stco_n = rd32(body + 4);
    st->co64 = true;
    if (st->stco_n > (len - 8) / 8) st->stco_n = (uint32_t)(len - 8) / 8;
  }
}

/* Flattens the chunk/size/time tables into one entry per sample. */
static void lm_stbl_build(struct lm_stbl *st)
{
  struct lm_mp4_track *tr = st->tr;
  uint32_t n = st->stsz_fixed ? 0 : st->stsz_n;
  if (st->stsz_fixed) {
    /* Every sample the same size: the count comes from the time table. */
    for (uint32_t i = 0; i < st->stts_n; ++i)
      n += rd32(st->stts + i * 8);
  }
  if (!n || n > INT_MAX || !st->stco_n || !st->stsc_n) return;
  /* Keep the optional tables after the timestamps in one allocation. */
  size_t size_bytes = st->stsz_fixed ? 0 : sizeof(uint32_t);
  size_t stride = sizeof(struct lm_mp4_sample) + size_bytes;
  size_t sync_bytes = st->stss ? ((n + 31u) / 32u) * sizeof(uint32_t) : 0;
  if (n > (SIZE_MAX - sync_bytes) / stride) return;
  struct lm_mp4_sample *s = calloc(1, n * stride + sync_bytes);
  if (!s) return;
  uint32_t *sizes = st->stsz_fixed ? NULL : (uint32_t *)(s + n);
  uint32_t *sync = st->stss ? (uint32_t *)((uint8_t *)s + n * stride) : NULL;

  /* offsets: walk chunks, taking samples-per-chunk from stsc */
  uint32_t sample = 0, entry = 0;
  for (uint32_t chunk = 0; chunk < st->stco_n && sample < n; ++chunk) {
    while (entry + 1 < st->stsc_n &&
           rd32(st->stsc + (entry + 1) * 12) <= chunk + 1)
      ++entry;
    uint32_t per = rd32(st->stsc + entry * 12 + 4);
    uint64_t off = st->co64 ? rd64(st->stco + chunk * 8)
                   : rd32(st->stco + chunk * 4);
    for (uint32_t k = 0; k < per && sample < n; ++k) {
      uint32_t size = st->stsz_fixed ? st->stsz_fixed
                      : rd32(st->stsz + sample * 4);
      if (off > INT64_MAX) {
        free(s);
        return;
      }
      s[sample].offset = (int64_t)off;
      if (sizes) sizes[sample] = size;
      off += size;
      ++sample;
    }
  }
  uint32_t count = sample;

  /* decode times from stts, shifted by the ctts composition offset */
  uint32_t ts = tr->timescale ? tr->timescale : 1000;
  int64_t dts = 0;
  sample = 0;
  for (uint32_t i = 0; i < st->stts_n && sample < count; ++i) {
    uint32_t cnt = rd32(st->stts + i * 8);
    uint32_t delta = rd32(st->stts + i * 8 + 4);
    for (uint32_t k = 0; k < cnt && sample < count; ++k) {
      s[sample].pts_us = (int64_t)((double)dts * 1000000.0 / (double)ts);
      dts += delta;
      ++sample;
    }
  }
  if (st->ctts) {
    sample = 0;
    for (uint32_t i = 0; i < st->ctts_n && sample < count; ++i) {
      uint32_t cnt = rd32(st->ctts + i * 8);
      int64_t coff = st->ctts_ver ? (int32_t)rd32(st->ctts + i * 8 + 4)
                     : (int64_t)rd32(st->ctts + i * 8 + 4);
      int64_t shift = (int64_t)((double)coff * 1000000.0 / (double)ts);
      for (uint32_t k = 0; k < cnt && sample < count; ++k)
        s[sample++].pts_us += shift;
    }
  }

  /* stss lists the sync samples; without it every sample is one */
  if (sync) {
    for (uint32_t i = 0; i < st->stss_n; ++i) {
      uint32_t idx = rd32(st->stss + i * 4) - 1;
      if (idx < count) sync[idx / 32] |= UINT32_C(1) << (idx % 32);
    }
  }
  tr->ordered_pts = true;
  for (uint32_t i = 1; i < count; ++i) {
    if (s[i].pts_us < s[i - 1].pts_us) {
      tr->ordered_pts = false;
      break;
    }
  }

  tr->fixed_size = st->stsz_fixed;
  tr->sizes = sizes;
  tr->sync = sync;
  tr->s = s;
  tr->ns = (int)count;
}

struct lm_trak_ctx {
  struct lm_mp4_track *tr;
  bool wanted;                       /* a handler type we can decode */
};

static void lm_minf_child(void *ctx, const char *type, const uint8_t *body,
                          size_t len)
{
  struct lm_trak_ctx *tc = ctx;
  if (strcmp(type, "stbl")) return;
  struct lm_stbl st = { .tr = tc->tr };
  struct lm_box_walk w = { lm_stbl_child, &st };
  lm_box_children(body, len, &w);
  lm_stbl_build(&st);
}

static void lm_mdia_child(void *ctx, const char *type, const uint8_t *body,
                          size_t len)
{
  struct lm_trak_ctx *tc = ctx;
  if (!strcmp(type, "mdhd") && len >= 20) {
    if (body[0] == 1 && len >= 32) {
      tc->tr->timescale = rd32(body + 20);
      uint64_t dur = rd64(body + 24);
      if (tc->tr->timescale)
        tc->tr->duration_us =
          (int64_t)((double)dur * 1000000.0 / (double)tc->tr->timescale);
    } else {
      tc->tr->timescale = rd32(body + 12);
      uint32_t dur = rd32(body + 16);
      if (tc->tr->timescale)
        tc->tr->duration_us =
          (int64_t)((double)dur * 1000000.0 / (double)tc->tr->timescale);
    }
  } else if (!strcmp(type, "hdlr") && len >= 12) {
    tc->wanted = !memcmp(body + 8, "vide", 4) || !memcmp(body + 8, "soun", 4);
  } else if (!strcmp(type, "minf")) {
    struct lm_box_walk w = { lm_minf_child, tc };
    lm_box_children(body, len, &w);
  }
}

static void lm_trak_child(void *ctx, const char *type, const uint8_t *body,
                          size_t len)
{
  struct lm_trak_ctx *tc = ctx;
  if (!strcmp(type, "mdia")) {
    struct lm_box_walk w = { lm_mdia_child, tc };
    lm_box_children(body, len, &w);
  }
}

static void lm_moov_child(void *ctx, const char *type, const uint8_t *body,
                          size_t len)
{
  struct lm_mp4 *m = ctx;
  if (strcmp(type, "trak") || m->nt >= LM_MP4_MAX_TRACKS) return;
  struct lm_trak_ctx tc = { .tr = &m->t[m->nt] };
  struct lm_box_walk w = { lm_trak_child, &tc };
  lm_box_children(body, len, &w);
  if (tc.wanted && tc.tr->mime[0] && tc.tr->ns > 0) {
    ++m->nt;
  } else {
    free(tc.tr->csd);
    free(tc.tr->s);
    memset(tc.tr, 0, sizeof *tc.tr);
  }
}

static bool lm_read_at(struct lm_mp4 *m, int64_t off, void *dst, size_t len)
{
  size_t done = 0;
  while (done < len) {
    int64_t n = m->reader ?
      m->reader(m->reader_context, off + (int64_t)done, (char *)dst + done, len - done) :
      luna_file_pread(m->fd, (char *)dst + done, len - done, off + (int64_t)done);
    if (n <= 0 || (uint64_t)n > len - done) return false;
    done += (size_t)n;
  }
  return true;
}

static bool lm_mp4_parse(struct lm_mp4 *m)
{
  const int64_t offset = m->base;
  const int64_t end = offset + m->length;

  /* Find moov by walking the top-level boxes; mdat is skipped, not read. */
  uint8_t *moov = NULL;
  size_t moov_len = 0;
  for (int64_t pos = offset; end - pos >= 8; ) {
    uint8_t hdr[16];
    if (!lm_read_at(m, pos, hdr, 8)) break;
    uint64_t size = rd32(hdr);
    size_t hlen = 8;
    if (size == 1) {
      if (end - pos < 16 || !lm_read_at(m, pos, hdr, 16)) break;
      size = rd64(hdr + 8);
      hlen = 16;
    }
    else if (!size) size = (uint64_t)(end - pos);
    if (size < hlen || size > (uint64_t)(end - pos)) break;
    if (!memcmp(hdr + 4, "moov", 4)) {
      if (size - hlen > 64u * 1024u * 1024u) break;
      moov_len = (size_t)(size - hlen);
      moov = malloc(moov_len ? moov_len : 1);
      if (!moov) break;
      if (!lm_read_at(m, pos + (int64_t)hlen, moov, moov_len)) {
        free(moov);
        moov = NULL;
      }
      break;
    }
    pos += (int64_t)size;
  }
  if (!moov) {
    if (trace_media()) fprintf(stderr, "[media] mp4: no moov box\n");
    return false;
  }

  struct lm_box_walk w = { lm_moov_child, m };
  lm_box_children(moov, moov_len, &w);
  free(moov);

  if (!m->nt) return false;
  if (trace_media()) {
    fprintf(stderr, "[media] mp4: %d track(s)\n", m->nt);
    for (int i = 0; i < m->nt; ++i)
      fprintf(stderr, "[media]   #%d %s %dx%d %d samples %lldus csd=%zu\n",
              i, m->t[i].mime, m->t[i].width, m->t[i].height, m->t[i].ns,
              (long long)m->t[i].duration_us, m->t[i].csd_len);
  }
  return true;
}

struct lm_mp4 *lm_mp4_open(int fd, int64_t offset, int64_t length)
{
  struct stat info;
  if (fd < 0 || offset < 0 || fstat(fd, &info) || offset >= info.st_size)
    return NULL;
  int64_t available = (int64_t)info.st_size - offset;
  if (length <= 0 || length > available) length = available;

  struct lm_mp4 *m = calloc(1, sizeof *m);
  if (!m) return NULL;
  m->fd = dup(fd);
  m->base = offset;
  m->length = length;
  if (m->fd >= 0 && lm_mp4_parse(m)) return m;
  lm_mp4_free(m);
  return NULL;
}

void lm_mp4_free(struct lm_mp4 *m)
{
  if (!m) return;
  for (int i = 0; i < LM_MP4_MAX_TRACKS; ++i) {
    free(m->t[i].csd);
    free(m->t[i].s);
  }
  if (m->fd >= 0) close(m->fd);
  if (m->reader_destroy) m->reader_destroy(m->reader_context);
  free(m->buf);
  free(m);
}

int lm_mp4_tracks(const struct lm_mp4 *m) {
  return m ? m->nt : 0;
}

static const struct lm_mp4_track *track_of(const struct lm_mp4 *m, int t)
{
  if (!m || t < 0 || t >= m->nt) return NULL;
  return &m->t[t];
}

const char *lm_mp4_mime(const struct lm_mp4 *m, int t)
{
  const struct lm_mp4_track *tr = track_of(m, t);
  return tr ? tr->mime : NULL;
}

int64_t lm_mp4_duration_us(const struct lm_mp4 *m, int t)
{
  const struct lm_mp4_track *tr = track_of(m, t);
  return tr ? tr->duration_us : 0;
}

void lm_mp4_video_size(const struct lm_mp4 *m, int t, int *w, int *h)
{
  const struct lm_mp4_track *tr = track_of(m, t);
  if (w) *w = tr ? tr->width : 0;
  if (h) *h = tr ? tr->height : 0;
}

void lm_mp4_audio_format(const struct lm_mp4 *m, int t, int *rate, int *channels)
{
  const struct lm_mp4_track *tr = track_of(m, t);
  if (rate) *rate = tr ? tr->rate : 0;
  if (channels) *channels = tr ? tr->channels : 0;
}

const uint8_t *lm_mp4_csd(const struct lm_mp4 *m, int t, size_t *len)
{
  const struct lm_mp4_track *tr = track_of(m, t);
  if (len) *len = tr ? tr->csd_len : 0;
  return tr ? tr->csd : NULL;
}

int lm_mp4_samples(const struct lm_mp4 *m, int t)
{
  const struct lm_mp4_track *tr = track_of(m, t);
  return tr ? tr->ns : 0;
}

static size_t nal_size(const uint8_t *p, size_t width)
{
  if (width == 1) return p[0];
  if (width == 2) return rd16(p);
  return ((size_t)p[0] << 16) | rd16(p + 1);
}

/* The read left room for the first start code. Only shift the remaining
 * NALs, consuming the gap as their short prefixes expand to four bytes. */
static bool expand_nals(struct lm_mp4 *m, size_t width, size_t *len)
{
  if (*len < 4) return false;
  size_t first = nal_size(m->buf + 4 - width, width);
  if (first > *len - 4) return false;
  memcpy(m->buf, "\0\0\0\1", 4);
  size_t start = 4 + first, growth = 0;
  for (size_t off = start; off < *len; ) {
    if (*len - off < width) return false;
    size_t n = nal_size(m->buf + off, width);
    off += width;
    if (n > *len - off || SIZE_MAX - *len - growth < 4 - width) return false;
    off += n;
    growth += 4 - width;
  }
  if (!growth) return true;
  if (!reserve_bytes(&m->buf, &m->buf_cap, *len + growth)) return false;
  memmove(m->buf + start + growth, m->buf + start, *len - start);
  *len += growth;
  for (size_t src = start + growth, dst = start; src < *len; ) {
    size_t n = nal_size(m->buf + src, width);
    src += width;
    memcpy(m->buf + dst, "\0\0\0\1", 4);
    memmove(m->buf + dst + 4, m->buf + src, n);
    src += n;
    dst += 4 + n;
  }
  return true;
}

static bool sample_is_sync(const struct lm_mp4_track *tr, int i)
{
  return !tr->sync || ((tr->sync[i / 32] >> (i % 32)) & 1u);
}

const uint8_t *lm_mp4_sample(struct lm_mp4 *m, int t, int i, size_t *len,
                             int64_t *pts_us, bool *sync)
{
  const struct lm_mp4_track *tr = track_of(m, t);
  if (!tr || i < 0 || i >= tr->ns) return NULL;
  const struct lm_mp4_sample *s = &tr->s[i];
  size_t need = tr->sizes ? tr->sizes[i] : tr->fixed_size;
  if (s->offset < 0 || s->offset > m->length ||
      need > (uint64_t)(m->length - s->offset)) return NULL;
  if (pts_us) *pts_us = s->pts_us;
  if (sync) *sync = sample_is_sync(tr, i);

  size_t pad = need && tr->nal_len ? 4 - tr->nal_len : 0;
  if (need > SIZE_MAX - pad || !reserve_bytes(&m->buf, &m->buf_cap, need + pad)) return NULL;
  /* stco/co64 count from the start of the MP4, not of the file holding it:
   * a movie inside an OBB zip is handed over as (fd, offset, length), the
   * same DataSource window stagefright reads through. */
  if (need && !lm_read_at(m, m->base + s->offset, m->buf + pad, need)) return NULL;
  need += pad;

  /* Convert MP4 length prefixes to Annex B start codes. */
  if (tr->nal_len == 4) {
    for (size_t off = 0; need - off >= 4; ) {
      size_t n = rd32(m->buf + off);
      memcpy(m->buf + off, "\0\0\0\1", 4);
      if (n > need - off - 4) break;
      off += 4 + n;
    }
  } else if (pad && !expand_nals(m, tr->nal_len, &need)) return NULL;
  if (len) *len = need;
  return m->buf;
}

/* Lower bound for the extractor, upper bound for the player. */
static int pts_bound(const struct lm_mp4_track *tr, int64_t us, bool upper)
{
  int lo = 0, hi = tr->ns;
  while (lo < hi) {
    int mid = lo + (hi - lo) / 2;
    int64_t pts = tr->s[mid].pts_us;
    if (pts < us || (upper && pts == us)) lo = mid + 1;
    else hi = mid;
  }
  return lo;
}

/* Padding bits in the last word are zero. Return ns or -1 at the ends. */
static int next_sync(const struct lm_mp4_track *tr, int i)
{
  if (!tr->sync || i >= tr->ns) return i;
  int word = i / 32;
  uint32_t bits = tr->sync[word] & (UINT32_MAX << (i % 32));
  while (!bits) {
    if (++word > (tr->ns - 1) / 32) return tr->ns;
    bits = tr->sync[word];
  }
  return word * 32 + __builtin_ctz(bits);
}

static int prev_sync(const struct lm_mp4_track *tr, int i)
{
  if (!tr->sync || i < 0) return i;
  int word = i / 32;
  uint32_t bits = tr->sync[word] & (UINT32_MAX >> (31 - i % 32));
  while (!bits) {
    if (--word < 0) return -1;
    bits = tr->sync[word];
  }
  return word * 32 + 31 - __builtin_clz(bits);
}

int lm_mp4_sync_sample_at(const struct lm_mp4 *m, int t, int64_t us)
{
  const struct lm_mp4_track *tr = track_of(m, t);
  if (!tr || tr->ns <= 0) return 0;
  if (tr->ordered_pts) {
    int prev = prev_sync(tr, pts_bound(tr, us, true) - 1);
    return prev < 0 ? 0 : prev;
  }
  int best = 0;
  for (int i = next_sync(tr, 0); i < tr->ns; i = next_sync(tr, i + 1)) {
    if (tr->s[i].pts_us <= us) best = i;
    else break;
  }
  return best;
}

/* Java AudioTrack owned PCM queues and mixer timeline. */
struct luna_audio_track {
  struct luna_audio_track *next;
  struct luna_pcm_queue pcm;
  unsigned capacity, queued;
  uint64_t played;
  uint64_t clock_ns;  /* when the playback head was last advanced */
  int playing, logged;
  float volume;
};
static pthread_mutex_t tracks_mutex = PTHREAD_MUTEX_INITIALIZER;
static struct luna_audio_track *tracks;
static pthread_cond_t tracks_changed=PTHREAD_COND_INITIALIZER;

static uint64_t now_ns(void)
{
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC,&ts);
  return (uint64_t)ts.tv_sec*1000000000ull+(uint64_t)ts.tv_nsec;
}

static void clear_locked(struct luna_audio_track *t)
{
  for (unsigned n=0; n<t->pcm.count; ++n)
    free((void *)t->pcm.buffers[(t->pcm.head+n)%LUNA_PCM_BUFFERS].data);
  luna_pcm_clear(&t->pcm);
  t->queued=0;
}

struct luna_audio_track *luna_at_create(unsigned rate, unsigned channels, unsigned capacity)
{
  if (!rate || !channels || !capacity) return NULL;
  struct luna_audio_track *t=calloc(1,sizeof *t);
  if (!t) return NULL;
  t->pcm.rate=rate;
  t->pcm.channels=channels;
  t->pcm.capacity=LUNA_PCM_BUFFERS;
  t->capacity=capacity;
  t->volume=1.0f;
  pthread_mutex_lock(&tracks_mutex);
  t->next=tracks;
  tracks=t;
  pthread_mutex_unlock(&tracks_mutex);
  return t;
}

void luna_at_destroy(void *track)
{
  struct luna_audio_track *t=track;
  if (!t) return;
  pthread_mutex_lock(&tracks_mutex);
  struct luna_audio_track **p=&tracks;
  while (*p && *p!=t) p=&(*p)->next;
  if (*p) *p=t->next;
  clear_locked(t);
  pthread_mutex_unlock(&tracks_mutex);
  free(t);
}
void luna_at_play(struct luna_audio_track *t, int playing)
{
  if (!t) return;
  pthread_mutex_lock(&tracks_mutex);
  t->playing=playing;
  t->clock_ns=now_ns();
  pthread_cond_broadcast(&tracks_changed);
  pthread_mutex_unlock(&tracks_mutex);
}
void luna_at_flush(struct luna_audio_track *t)
{
  if (!t) return;
  pthread_mutex_lock(&tracks_mutex);
  clear_locked(t);
  pthread_cond_broadcast(&tracks_changed);
  pthread_mutex_unlock(&tracks_mutex);
}
void luna_at_volume(struct luna_audio_track *t, float volume)
{
  if (!t) return;
  pthread_mutex_lock(&tracks_mutex);
  t->volume=isfinite(volume) ? fmaxf(0.0f,fminf(1.0f,volume)) : 0.0f;
  pthread_mutex_unlock(&tracks_mutex);
}
unsigned luna_at_space(struct luna_audio_track *t)
{
  if (!t) return 0;
  pthread_mutex_lock(&tracks_mutex);
  unsigned n=t->pcm.count==LUNA_PCM_BUFFERS || t->queued>=t->capacity ? 0 : t->capacity-t->queued;
  pthread_mutex_unlock(&tracks_mutex);
  return n;
}
static unsigned write_pcm(struct luna_audio_track *t, const int16_t *data, unsigned frames,
                          int16_t **owned, bool ahead, uint64_t *drain_ns)
{
  if (!t || !data || !frames) return 0;
  pthread_mutex_lock(&tracks_mutex);
  unsigned n=frames;
  if (!ahead) {
    unsigned space=t->queued>=t->capacity ? 0 : t->capacity-t->queued;
    if (n>space) n=space;
  }
  if (t->pcm.count==LUNA_PCM_BUFFERS || n>UINT_MAX-t->queued ||
      n>UINT_MAX/sizeof(int16_t)/t->pcm.channels) n=0;
  if (!ahead && getenv("LUNARIA_TRACE_AUDIO_CLOCK")) {
    static uint64_t asked, took, calls, last_ns;
    const uint64_t now=now_ns();
    asked+=frames;
    ++calls;
    took+=n;
    if (now-last_ns>=1000000000ull) {
      if (last_ns) fprintf(stderr,"[audio-write] %llu frames offered, %llu fit (queued %u of %u), %llu calls in %.2f s\n",(unsigned long long)asked,(unsigned long long)took,t->queued,t->capacity,(unsigned long long)calls,(now-last_ns)/1e9);
      last_ns=now;
      asked=took=calls=0;
    }
  }
  if (!n) goto done;
  unsigned bytes=n*t->pcm.channels*sizeof(int16_t);
  bool transfer=owned && n==frames;
  int16_t *buf=transfer ? *owned : malloc(bytes);
  if (!buf || luna_pcm_enqueue(&t->pcm,buf,bytes)) {
    if (!transfer) free(buf);
    n=0;
    goto done;
  }
  if (transfer) *owned=NULL;
  else memcpy(buf,data,bytes);
  t->queued+=n;
  if (drain_ns && t->queued>t->capacity)
    *drain_ns=(uint64_t)(t->queued-t->capacity)*1000000000ull/t->pcm.rate;
  if (!ahead && !t->logged) {
    unsigned peak=0;
    for (unsigned i=0; i<n*t->pcm.channels; ++i) {
      unsigned value=(unsigned)abs(buf[i]);
      if (value>peak) peak=value;
    }
    if (peak) {
      t->logged=1;
      fprintf(stderr,"[audiotrack] PCM queued: %u Hz, %u channels, %u frames, peak=%u\n",
              t->pcm.rate,t->pcm.channels,n,peak);
    }
  }
done:
  pthread_mutex_unlock(&tracks_mutex);
  return n;
}

unsigned luna_at_write(struct luna_audio_track *t, const int16_t *data, unsigned frames)
{
  return write_pcm(t,data,frames,NULL,false,NULL);
}

unsigned luna_at_write_owned(struct luna_audio_track *t, int16_t **pcm, unsigned frames)
{
  return pcm ? write_pcm(t,*pcm,frames,pcm,false,NULL) : 0;
}
/* Accept the whole write at once, even past the track's capacity, and say how
 * long the output needs to drain the overflow.  A writer that can park (a guest
 * thread: see dvm_host_defer_sleep) sleeps that long after the call returns
 * instead of holding its execution engine in a condition wait: the thread is
 * paced exactly as a blocking write paces it, and the engine runs something
 * else meanwhile.  Returns the frames accepted: all of them, or 0 when every
 * PCM buffer slot is in use. */
unsigned luna_at_write_ahead(struct luna_audio_track *t, const int16_t *data,
                             unsigned frames, uint64_t *drain_ns)
{
  if (drain_ns) *drain_ns=0;
  return write_pcm(t,data,frames,NULL,true,drain_ns);
}
uint64_t luna_at_played(struct luna_audio_track *t)
{
  if (!t) return 0;
  pthread_mutex_lock(&tracks_mutex);
  uint64_t n=t->played;
  pthread_mutex_unlock(&tracks_mutex);
  return n;
}
int luna_at_active(void)
{
  pthread_mutex_lock(&tracks_mutex);
  int active=0;
  for (struct luna_audio_track *t=tracks; t; t=t->next)
    if (t->playing && t->pcm.count) {
      active=1;
      break;
    }
  pthread_mutex_unlock(&tracks_mutex);
  return active;
}
unsigned luna_at_mix(int32_t *mix, unsigned frames, unsigned rate, unsigned channels)
{
  if (!mix || frames>256 || !channels || channels>2) return 0;
  pthread_mutex_lock(&tracks_mutex);
  unsigned produced=0;
  for (struct luna_audio_track *t=tracks; t; t=t->next) {
    if (!t->playing) continue;
    unsigned n=luna_pcm_render(&t->pcm,mix,frames,rate,channels,t->volume,0);
    if (n>produced) produced=n;
  }
  pthread_mutex_unlock(&tracks_mutex);
  return produced;
}
/* Move one track's playback head forward by `frames` output frames at `rate`. */
static void advance_locked(struct luna_audio_track *t, unsigned frames,
                           unsigned rate, unsigned channels)
{
  unsigned head=t->pcm.head, old_count=t->pcm.count;
  unsigned old_position=old_count ? t->pcm.buffers[head].position : 0;
  luna_pcm_mix(&t->pcm,NULL,frames,rate,channels);
  unsigned retired=old_count-t->pcm.count;
  unsigned consumed=0;
  for (unsigned n=0; n<retired; ++n) {
    struct luna_pcm_buffer *b=&t->pcm.buffers[(head+n)%LUNA_PCM_BUFFERS];
    consumed+=b->frames;
    free((void *)b->data);
    b->data=NULL;
  }
  unsigned new_position=t->pcm.count ? t->pcm.buffers[t->pcm.head].position : 0;
  consumed+=new_position;
  consumed-=old_position;
  t->queued-=consumed;
  t->played+=consumed;
}

void luna_at_advance(unsigned frames, unsigned rate, unsigned channels)
{
  pthread_mutex_lock(&tracks_mutex);
  const uint64_t now=now_ns();
  static int trace=-1;
  if (trace<0) trace=getenv("LUNARIA_TRACE_AUDIO_CLOCK")!=NULL;
  if (trace) {
    static uint64_t sum, last_ns, calls;
    sum+=frames;
    ++calls;
    if (now-last_ns>=1000000000ull) {
      if (last_ns) fprintf(stderr,"[audio-clock] %llu output frames in %.2f s (%.0f/s at %u Hz, %llu calls)\n",(unsigned long long)sum,(now-last_ns)/1e9,sum*1e9/(double)(now-last_ns),rate,(unsigned long long)calls);
      last_ns=now;
      sum=calls=0;
    }
  }
  for (struct luna_audio_track *t=tracks; t; t=t->next) {
    if (!t->playing) continue;
    advance_locked(t,frames,rate,channels);
    t->clock_ns=now;
  }
  pthread_cond_broadcast(&tracks_changed);
  pthread_mutex_unlock(&tracks_mutex);
}

/* A blocking write() waits for the device to drain the track.  On a device
 * that is the audio thread's job and never depends on the writer; here the
 * output mixer runs on the frame pump, which can itself be the writer (a
 * native audio engine calling AudioTrack.write from a JNI callback on the
 * pump).  Waiting for a consumer that is the waiter deadlocks the process, so
 * a writer that finds the head standing still plays the track out in real
 * time itself. */
void luna_at_wait_space(struct luna_audio_track *t)
{
  if (!t) return;
  enum { POLL_NS=10000000, STALL_NS=30000000 };
  pthread_mutex_lock(&tracks_mutex);
  while (t->playing && (t->queued>=t->capacity || t->pcm.count==LUNA_PCM_BUFFERS)) {
    struct timespec until;
    clock_gettime(CLOCK_REALTIME,&until);
    until.tv_nsec+=POLL_NS;
    if (until.tv_nsec>=1000000000L) {
      until.tv_nsec-=1000000000L;
      ++until.tv_sec;
    }
    if (pthread_cond_timedwait(&tracks_changed,&tracks_mutex,&until)==0) continue;
    const uint64_t now=now_ns();
    if (now-t->clock_ns<STALL_NS) continue;
    uint64_t frames=(now-t->clock_ns)*t->pcm.rate/1000000000ull;
    if (frames>t->queued) frames=t->queued;
    t->clock_ns=now;
    if (frames) advance_locked(t,(unsigned)frames,t->pcm.rate,t->pcm.channels);
  }
  pthread_mutex_unlock(&tracks_mutex);
}

struct lm_extractor {
  struct lm_mp4 *movie;
  int cursor[LM_MP4_MAX_TRACKS];
  unsigned selected;
};

struct lm_extractor *lm_extractor_new(void)
{
  return calloc(1, sizeof(struct lm_extractor));
}

void lm_extractor_free(struct lm_extractor *e)
{
  if (!e) return;
  lm_mp4_free(e->movie);
  free(e);
}

bool lm_extractor_open_fd(struct lm_extractor *e, int fd, int64_t offset, int64_t length)
{
  if (!e || e->movie || length <= 0) return false;
  e->movie = lm_mp4_open(fd, offset, length);
  return e->movie != NULL;
}

bool lm_extractor_open_reader(struct lm_extractor *e, int64_t size, lm_media_read_at read,
                              void *context, void (*destroy)(void *))
{
  if (!e || e->movie || size <= 0 || !read) return false;
  struct lm_mp4 *m = calloc(1, sizeof *m);
  if (!m) return false;
  m->fd = -1;
  m->length = size;
  m->reader = read;
  m->reader_context = context;
  if (!lm_mp4_parse(m)) {
    lm_mp4_free(m);
    return false;
  }
  m->reader_destroy = destroy;
  e->movie = m;
  return true;
}

const struct lm_mp4 *lm_extractor_movie(const struct lm_extractor *e)
{
  return e ? e->movie : NULL;
}

bool lm_extractor_select(struct lm_extractor *e, size_t track, bool selected)
{
  if (!e || track >= (size_t)lm_mp4_tracks(e->movie)) return false;
  unsigned bit = 1u << track;
  if (selected) e->selected |= bit;
  else {
    e->selected &= ~bit;
    e->cursor[track] = 0;
  }
  return true;
}

int lm_extractor_track(const struct lm_extractor *e)
{
  int track = -1;
  int64_t time = INT64_MAX;
  for (int t = 0; e && t < lm_mp4_tracks(e->movie); ++t) {
    if (!(e->selected & (1u << t))) continue;
    const struct lm_mp4_track *tr = &e->movie->t[t];
    if (e->cursor[t] >= tr->ns) continue;
    int64_t pts = tr->s[e->cursor[t]].pts_us;
    if (track < 0 || pts < time) {
      track = t;
      time = pts;
    }
  }
  return track;
}

int64_t lm_extractor_time(const struct lm_extractor *e)
{
  int t = lm_extractor_track(e);
  return t < 0 ? -1 : e->movie->t[t].s[e->cursor[t]].pts_us;
}

int lm_extractor_flags(const struct lm_extractor *e)
{
  int t = lm_extractor_track(e);
  return t < 0 ? -1 : sample_is_sync(&e->movie->t[t], e->cursor[t]);
}

const uint8_t *lm_extractor_sample(struct lm_extractor *e, size_t *length)
{
  int t = lm_extractor_track(e);
  return t < 0 ? NULL : lm_mp4_sample(e->movie, t, e->cursor[t], length, NULL, NULL);
}

bool lm_extractor_advance(struct lm_extractor *e)
{
  int t = lm_extractor_track(e);
  if (t < 0) return false;
  ++e->cursor[t];
  return lm_extractor_track(e) >= 0;
}

bool lm_extractor_seek(struct lm_extractor *e, int64_t time, unsigned mode)
{
  if (!e || !e->movie || time < 0 || mode > 2) return false;
  for (int t = 0; t < e->movie->nt; ++t) {
    if (!(e->selected & (1u << t))) continue;
    const struct lm_mp4_track *tr = &e->movie->t[t];
    int prev = -1, next = -1;
    if (tr->ordered_pts) {
      int i = pts_bound(tr, time, false);
      int after = next_sync(tr, i);
      if (after < tr->ns) next = after;
      prev = next >= 0 && tr->s[next].pts_us == time ? next : prev_sync(tr, i - 1);
      /* For equal timestamps the extractor always selects the first sync frame. */
      if (prev > 0 && tr->s[prev - 1].pts_us == tr->s[prev].pts_us)
        prev = next_sync(tr, pts_bound(tr, tr->s[prev].pts_us, false));
    } else {
      for (int i = next_sync(tr, 0); i < tr->ns; i = next_sync(tr, i + 1)) {
        int64_t pts = tr->s[i].pts_us;
        if (pts <= time && (prev < 0 || pts > tr->s[prev].pts_us)) prev = i;
        if (pts >= time && (next < 0 || pts < tr->s[next].pts_us)) next = i;
      }
    }
    int sample = mode == 0 ? prev : next;
    if (mode == 2 && prev >= 0 && (next < 0 ||
        (uint64_t)time - (uint64_t)tr->s[prev].pts_us <= (uint64_t)(tr->s[next].pts_us - time)))
      sample = prev;
    if (mode == 0 && sample < 0) sample = next;
    e->cursor[t] = sample < 0 ? tr->ns : sample;
  }
  return true;
}

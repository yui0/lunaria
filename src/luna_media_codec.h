/* Copyright © 2026 Project Lunaria. SPDX-License-Identifier: MPL-2.0 */
/*
 * Native media codec support in one file: the NDK AMediaFormat key/value store
 * and its key names, the encoder that the NDK's AMediaCodec calls reach, and the
 * FDK AAC encoder behind it. LUNA_VIDEO_IMPLEMENTATION builds the optional
 * host video decoder separately so only that library needs FFmpeg;
 * LUNA_CATS_IMPLEMENTATION builds the FFmpeg-free alternative to it.
 *
 * The declarations are what every includer sees -- the emulator, and the guest
 * test libraries, which are built freestanding and read nothing else.  The
 * implementation is compiled into exactly one translation unit that defines
 * LUNA_MEDIA_CODEC_IMPLEMENTATION before including this file (and is built with
 * -D_GNU_SOURCE): the emulator's own object, or a test that links it directly.
 */
#ifndef LUNA_MEDIA_CODEC_H
#define LUNA_MEDIA_CODEC_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

/* MediaCodec queues one compressed access unit at a time. The I420 planes
 * remain valid until the next receive, flush or close. */
struct luna_picture {
  uint8_t *planes[3];
  int stride[3], width, height, matrix, range;
  int64_t pts_us;
};

struct luna_video_api {
  int (*supports)(const char *name);
  void *(*open)(const char *name);
  void (*close)(void *decoder);
  void (*flush)(void *decoder);
  int (*send)(void *decoder, uint8_t *data, int size, int64_t pts_us);
  int (*receive)(void *decoder, struct luna_picture *picture);
};
/* A module whose threads finish pictures after send() has returned also exports
 * luna_video_wait_v1. It is receive() for a caller without more input: it waits
 * for the next picture that is due and returns 0 only when none is. */
typedef int luna_video_wait_fn(void *decoder, struct luna_picture *picture);

/* ---- AMediaFormat ---- */

typedef struct AMediaFormat AMediaFormat;
typedef int32_t media_status_t;
/* Payload allocation may expose the same bytes at a guest address. */
struct luna_mf_allocator {
  void *context;
  void *(*allocate)(void *,size_t,uintptr_t *);
  void (*release)(void *,void *,uintptr_t);
};
AMediaFormat *luna_media_format_new(const struct luna_mf_allocator *);
uintptr_t luna_media_format_address(const AMediaFormat *,const void *);
const char *luna_media_format_key(const char *symbol);
AMediaFormat *AMediaFormat_new(void);
media_status_t AMediaFormat_delete(AMediaFormat *);
void AMediaFormat_clear(AMediaFormat *);
media_status_t AMediaFormat_copy(AMediaFormat *,AMediaFormat *);
const char *AMediaFormat_toString(AMediaFormat *);
#define LUNA_MF_SCALAR(NAME,TYPE) \
  bool AMediaFormat_get##NAME(AMediaFormat *,const char *,TYPE *); \
  void AMediaFormat_set##NAME(AMediaFormat *,const char *,TYPE);
LUNA_MF_SCALAR(Int32,int32_t)
LUNA_MF_SCALAR(Int64,int64_t)
LUNA_MF_SCALAR(Float,float)
LUNA_MF_SCALAR(Double,double)
LUNA_MF_SCALAR(Size,size_t)
#undef LUNA_MF_SCALAR
bool AMediaFormat_getRect(AMediaFormat *,const char *,int32_t *,int32_t *,int32_t *,int32_t *);
void AMediaFormat_setRect(AMediaFormat *,const char *,int32_t,int32_t,int32_t,int32_t);
bool AMediaFormat_getString(AMediaFormat *,const char *,const char **);
void AMediaFormat_setString(AMediaFormat *,const char *,const char *);
bool AMediaFormat_getBuffer(AMediaFormat *,const char *,void **,size_t *);
void AMediaFormat_setBuffer(AMediaFormat *,const char *,const void *,size_t);

/* ---- NDK MediaFormat key names (Android 12) ---- */
extern const char *AMEDIAFORMAT_KEY_AAC_DRC_ATTENUATION_FACTOR;
extern const char *AMEDIAFORMAT_KEY_AAC_DRC_BOOST_FACTOR;
extern const char *AMEDIAFORMAT_KEY_AAC_DRC_HEAVY_COMPRESSION;
extern const char *AMEDIAFORMAT_KEY_AAC_DRC_TARGET_REFERENCE_LEVEL;
extern const char *AMEDIAFORMAT_KEY_AAC_ENCODED_TARGET_LEVEL;
extern const char *AMEDIAFORMAT_KEY_AAC_MAX_OUTPUT_CHANNEL_COUNT;
extern const char *AMEDIAFORMAT_KEY_AAC_PROFILE;
extern const char *AMEDIAFORMAT_KEY_AAC_SBR_MODE;
extern const char *AMEDIAFORMAT_KEY_ALBUM;
extern const char *AMEDIAFORMAT_KEY_ALBUMART;
extern const char *AMEDIAFORMAT_KEY_ALBUMARTIST;
extern const char *AMEDIAFORMAT_KEY_ARTIST;
extern const char *AMEDIAFORMAT_KEY_AUDIO_PRESENTATION_INFO;
extern const char *AMEDIAFORMAT_KEY_AUDIO_PRESENTATION_PRESENTATION_ID;
extern const char *AMEDIAFORMAT_KEY_AUDIO_PRESENTATION_PROGRAM_ID;
extern const char *AMEDIAFORMAT_KEY_AUDIO_SESSION_ID;
extern const char *AMEDIAFORMAT_KEY_AUTHOR;
extern const char *AMEDIAFORMAT_KEY_BITRATE_MODE;
extern const char *AMEDIAFORMAT_KEY_BITS_PER_SAMPLE;
extern const char *AMEDIAFORMAT_KEY_BIT_RATE;
extern const char *AMEDIAFORMAT_KEY_CAPTURE_RATE;
extern const char *AMEDIAFORMAT_KEY_CDTRACKNUMBER;
extern const char *AMEDIAFORMAT_KEY_CHANNEL_COUNT;
extern const char *AMEDIAFORMAT_KEY_CHANNEL_MASK;
extern const char *AMEDIAFORMAT_KEY_COLOR_FORMAT;
extern const char *AMEDIAFORMAT_KEY_COLOR_RANGE;
extern const char *AMEDIAFORMAT_KEY_COLOR_STANDARD;
extern const char *AMEDIAFORMAT_KEY_COLOR_TRANSFER;
extern const char *AMEDIAFORMAT_KEY_COMPILATION;
extern const char *AMEDIAFORMAT_KEY_COMPLEXITY;
extern const char *AMEDIAFORMAT_KEY_COMPOSER;
extern const char *AMEDIAFORMAT_KEY_CREATE_INPUT_SURFACE_SUSPENDED;
extern const char *AMEDIAFORMAT_KEY_CRYPTO_DEFAULT_IV_SIZE;
extern const char *AMEDIAFORMAT_KEY_CRYPTO_ENCRYPTED_BYTE_BLOCK;
extern const char *AMEDIAFORMAT_KEY_CRYPTO_ENCRYPTED_SIZES;
extern const char *AMEDIAFORMAT_KEY_CRYPTO_IV;
extern const char *AMEDIAFORMAT_KEY_CRYPTO_KEY;
extern const char *AMEDIAFORMAT_KEY_CRYPTO_MODE;
extern const char *AMEDIAFORMAT_KEY_CRYPTO_PLAIN_SIZES;
extern const char *AMEDIAFORMAT_KEY_CRYPTO_SKIP_BYTE_BLOCK;
extern const char *AMEDIAFORMAT_KEY_CSD;
extern const char *AMEDIAFORMAT_KEY_CSD_0;
extern const char *AMEDIAFORMAT_KEY_CSD_1;
extern const char *AMEDIAFORMAT_KEY_CSD_2;
extern const char *AMEDIAFORMAT_KEY_CSD_AVC;
extern const char *AMEDIAFORMAT_KEY_CSD_HEVC;
extern const char *AMEDIAFORMAT_KEY_D263;
extern const char *AMEDIAFORMAT_KEY_DATE;
extern const char *AMEDIAFORMAT_KEY_DISCNUMBER;
extern const char *AMEDIAFORMAT_KEY_DISPLAY_CROP;
extern const char *AMEDIAFORMAT_KEY_DISPLAY_HEIGHT;
extern const char *AMEDIAFORMAT_KEY_DISPLAY_WIDTH;
extern const char *AMEDIAFORMAT_KEY_DURATION;
extern const char *AMEDIAFORMAT_KEY_ENCODER_DELAY;
extern const char *AMEDIAFORMAT_KEY_ENCODER_PADDING;
extern const char *AMEDIAFORMAT_KEY_ESDS;
extern const char *AMEDIAFORMAT_KEY_EXIF_OFFSET;
extern const char *AMEDIAFORMAT_KEY_EXIF_SIZE;
extern const char *AMEDIAFORMAT_KEY_FLAC_COMPRESSION_LEVEL;
extern const char *AMEDIAFORMAT_KEY_FRAME_COUNT;
extern const char *AMEDIAFORMAT_KEY_FRAME_RATE;
extern const char *AMEDIAFORMAT_KEY_GENRE;
extern const char *AMEDIAFORMAT_KEY_GRID_COLUMNS;
extern const char *AMEDIAFORMAT_KEY_GRID_ROWS;
extern const char *AMEDIAFORMAT_KEY_HAPTIC_CHANNEL_COUNT;
extern const char *AMEDIAFORMAT_KEY_HDR10_PLUS_INFO;
extern const char *AMEDIAFORMAT_KEY_HDR_STATIC_INFO;
extern const char *AMEDIAFORMAT_KEY_HEIGHT;
extern const char *AMEDIAFORMAT_KEY_ICC_PROFILE;
extern const char *AMEDIAFORMAT_KEY_INTRA_REFRESH_PERIOD;
extern const char *AMEDIAFORMAT_KEY_IS_ADTS;
extern const char *AMEDIAFORMAT_KEY_IS_AUTOSELECT;
extern const char *AMEDIAFORMAT_KEY_IS_DEFAULT;
extern const char *AMEDIAFORMAT_KEY_IS_FORCED_SUBTITLE;
extern const char *AMEDIAFORMAT_KEY_IS_SYNC_FRAME;
extern const char *AMEDIAFORMAT_KEY_I_FRAME_INTERVAL;
extern const char *AMEDIAFORMAT_KEY_LANGUAGE;
extern const char *AMEDIAFORMAT_KEY_LAST_SAMPLE_INDEX_IN_CHUNK;
extern const char *AMEDIAFORMAT_KEY_LATENCY;
extern const char *AMEDIAFORMAT_KEY_LEVEL;
extern const char *AMEDIAFORMAT_KEY_LOCATION;
extern const char *AMEDIAFORMAT_KEY_LOOP;
extern const char *AMEDIAFORMAT_KEY_LOW_LATENCY;
extern const char *AMEDIAFORMAT_KEY_LYRICIST;
extern const char *AMEDIAFORMAT_KEY_MANUFACTURER;
extern const char *AMEDIAFORMAT_KEY_MAX_BIT_RATE;
extern const char *AMEDIAFORMAT_KEY_MAX_FPS_TO_ENCODER;
extern const char *AMEDIAFORMAT_KEY_MAX_HEIGHT;
extern const char *AMEDIAFORMAT_KEY_MAX_INPUT_SIZE;
extern const char *AMEDIAFORMAT_KEY_MAX_PTS_GAP_TO_ENCODER;
extern const char *AMEDIAFORMAT_KEY_MAX_WIDTH;
extern const char *AMEDIAFORMAT_KEY_MIME;
extern const char *AMEDIAFORMAT_KEY_MPEG2_STREAM_HEADER;
extern const char *AMEDIAFORMAT_KEY_MPEG_USER_DATA;
extern const char *AMEDIAFORMAT_KEY_OPERATING_RATE;
extern const char *AMEDIAFORMAT_KEY_PCM_BIG_ENDIAN;
extern const char *AMEDIAFORMAT_KEY_PCM_ENCODING;
extern const char *AMEDIAFORMAT_KEY_PRIORITY;
extern const char *AMEDIAFORMAT_KEY_PROFILE;
extern const char *AMEDIAFORMAT_KEY_PSSH;
extern const char *AMEDIAFORMAT_KEY_PUSH_BLANK_BUFFERS_ON_STOP;
extern const char *AMEDIAFORMAT_KEY_REPEAT_PREVIOUS_FRAME_AFTER;
extern const char *AMEDIAFORMAT_KEY_ROTATION;
extern const char *AMEDIAFORMAT_KEY_SAMPLE_FILE_OFFSET;
extern const char *AMEDIAFORMAT_KEY_SAMPLE_RATE;
extern const char *AMEDIAFORMAT_KEY_SAMPLE_TIME_BEFORE_APPEND;
extern const char *AMEDIAFORMAT_KEY_SAR_HEIGHT;
extern const char *AMEDIAFORMAT_KEY_SAR_WIDTH;
extern const char *AMEDIAFORMAT_KEY_SEI;
extern const char *AMEDIAFORMAT_KEY_SLICE_HEIGHT;
extern const char *AMEDIAFORMAT_KEY_SLOW_MOTION_MARKERS;
extern const char *AMEDIAFORMAT_KEY_STRIDE;
extern const char *AMEDIAFORMAT_KEY_TARGET_TIME;
extern const char *AMEDIAFORMAT_KEY_TEMPORAL_LAYERING;
extern const char *AMEDIAFORMAT_KEY_TEMPORAL_LAYER_COUNT;
extern const char *AMEDIAFORMAT_KEY_TEMPORAL_LAYER_ID;
extern const char *AMEDIAFORMAT_KEY_TEXT_FORMAT_DATA;
extern const char *AMEDIAFORMAT_KEY_THUMBNAIL_CSD_AV1C;
extern const char *AMEDIAFORMAT_KEY_THUMBNAIL_CSD_HEVC;
extern const char *AMEDIAFORMAT_KEY_THUMBNAIL_HEIGHT;
extern const char *AMEDIAFORMAT_KEY_THUMBNAIL_TIME;
extern const char *AMEDIAFORMAT_KEY_THUMBNAIL_WIDTH;
extern const char *AMEDIAFORMAT_KEY_TILE_HEIGHT;
extern const char *AMEDIAFORMAT_KEY_TILE_WIDTH;
extern const char *AMEDIAFORMAT_KEY_TIME_US;
extern const char *AMEDIAFORMAT_KEY_TITLE;
extern const char *AMEDIAFORMAT_KEY_TRACK_ID;
extern const char *AMEDIAFORMAT_KEY_TRACK_INDEX;
extern const char *AMEDIAFORMAT_KEY_VALID_SAMPLES;
extern const char *AMEDIAFORMAT_KEY_WIDTH;
extern const char *AMEDIAFORMAT_KEY_XMP_OFFSET;
extern const char *AMEDIAFORMAT_KEY_XMP_SIZE;
extern const char *AMEDIAFORMAT_KEY_YEAR;

/* ---- Native encoder behind AMediaCodec ---- */
struct lmc_codec;
struct lmc_buffer_info { int32_t offset,size; int64_t time_us; uint32_t flags; };
struct lmc_codec *lmc_encoder(const char *,const struct luna_mf_allocator *);
struct lm_sink;
struct lmc_codec *lmc_decoder(const char *,const struct luna_mf_allocator *);
struct lmc_codec *lmc_create_by_name(const char *,const struct luna_mf_allocator *);
int lmc_configure_surface(struct lmc_codec *,AMediaFormat *,struct lm_sink *,unsigned flags);
int lmc_release_output_at(struct lmc_codec *,size_t,int64_t timestamp_ns);
void lmc_delete(struct lmc_codec *);
int lmc_configure(struct lmc_codec *,AMediaFormat *,unsigned flags);
int lmc_start(struct lmc_codec *);
int lmc_stop(struct lmc_codec *);
int lmc_flush(struct lmc_codec *);
int lmc_dequeue_input(struct lmc_codec *);
bool lmc_input_ready(struct lmc_codec *);
bool lmc_output_ready(struct lmc_codec *);
void *lmc_input(struct lmc_codec *,size_t index,size_t *size,uintptr_t *address);
int lmc_queue_input(struct lmc_codec *,size_t index,size_t offset,size_t bytes,int64_t time_us,unsigned flags);
int lmc_dequeue_output(struct lmc_codec *,struct lmc_buffer_info *);
void *lmc_output(struct lmc_codec *,size_t index,size_t *size,uintptr_t *address);
int lmc_release_output(struct lmc_codec *,size_t index,bool render);
AMediaFormat *lmc_output_format(struct lmc_codec *);
AMediaFormat *lmc_input_format(struct lmc_codec *);
bool lmc_is_started(const struct lmc_codec *);
const char *lmc_name(const struct lmc_codec *);

/* ---- FDK AAC encoder ---- */
struct luna_aac;
/* Raw AAC access units, interleaved signed 16-bit PCM input. All storage is
 * caller owned. A backend consumes no more than one frame per call. */
bool luna_aac_available(void);
struct luna_aac *luna_aac_new(int rate,int channels,int bitrate,int profile);
void luna_aac_free(struct luna_aac *);
const uint8_t *luna_aac_config(const struct luna_aac *,size_t *);
unsigned luna_aac_frame_samples(const struct luna_aac *);
unsigned luna_aac_delay(const struct luna_aac *);
size_t luna_aac_max_output(const struct luna_aac *);
/* 0 success, 1 fully drained, negative backend error. samples is the total
 * across channels, or -1 to drain. consumed/written are always initialized. */
int luna_aac_encode(struct luna_aac *,const int16_t *,int samples,
                    uint8_t *,size_t capacity,int *consumed,size_t *written);

#ifdef __cplusplus
}
#endif
#ifdef LUNA_VIDEO_IMPLEMENTATION
/* Keep the FFmpeg ABI private to this optional host library. */
#include <libavcodec/avcodec.h>
#include <stdlib.h>

struct decoder {
  AVCodecContext *ctx;
  AVFrame *frame;
};

static int supports(const char *name)
{
  return avcodec_find_decoder_by_name(name) != NULL;
}

static void close_decoder(void *opaque)
{
  struct decoder *d = opaque;
  av_frame_free(&d->frame);
  avcodec_free_context(&d->ctx);
  free(d);
}

static void *open_decoder(const char *name)
{
  const AVCodec *codec = avcodec_find_decoder_by_name(name);
  if (!codec) return NULL;
  struct decoder *d = calloc(1, sizeof *d);
  if (!d) return NULL;
  d->ctx = avcodec_alloc_context3(codec);
  d->frame = av_frame_alloc();
  if (!d->ctx || !d->frame || avcodec_open2(d->ctx, codec, NULL) < 0) {
    close_decoder(d);
    return NULL;
  }
  return d;
}

static void flush(void *opaque)
{
  struct decoder *d = opaque;
  av_frame_unref(d->frame);
  avcodec_flush_buffers(d->ctx);
}

static int send_packet(void *opaque, uint8_t *data, int size, int64_t pts_us)
{
  struct decoder *d = opaque;
  AVPacket packet = {.data = data, .size = size, .pts = pts_us,
                     .dts = AV_NOPTS_VALUE, .pos = -1};
  int rc = avcodec_send_packet(d->ctx, size ? &packet : NULL);
  /* MediaCodec drains one output slot at a time after sending EOS. */
  return !size && rc == AVERROR_EOF ? 0 : rc;
}

static int receive(void *opaque, struct luna_picture *picture)
{
  struct decoder *d = opaque;
  AVFrame *f = d->frame;
  int rc = avcodec_receive_frame(d->ctx, f);
  if (rc == AVERROR(EAGAIN) || rc == AVERROR_EOF) return 0;
  if (rc < 0) return rc;
  if (f->format != AV_PIX_FMT_YUV420P && f->format != AV_PIX_FMT_YUVJ420P)
    return AVERROR(ENOTSUP);
  *picture = (struct luna_picture){
    .planes = {f->data[0], f->data[1], f->data[2]},
    .stride = {f->linesize[0], f->linesize[1], f->linesize[2]},
    .width = f->width, .height = f->height, .matrix = f->colorspace,
    .range = f->format == AV_PIX_FMT_YUVJ420P ? AVCOL_RANGE_JPEG : f->color_range,
    .pts_us = f->best_effort_timestamp
  };
  return 1;
}

const struct luna_video_api luna_video_v1 = {
  supports, open_decoder, close_decoder, flush, send_packet, receive
};
#endif /* LUNA_VIDEO_IMPLEMENTATION */

#ifdef LUNA_CATS_IMPLEMENTATION
/* The alternative host module: the decoders of cats-codec (src/thirdparty),
 * offered as luna_video_v1 and, for AAC, through the FDK decoder's own ABI. */
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#define CATS_THREADS                      /* pictures are decoded in parallel */
#include "thirdparty/cats_aac.h"
#include "thirdparty/cats_avc.h"
#include "thirdparty/cats_hevc.h"
#include "thirdparty/cats_mpeg4v.h"
#include "thirdparty/cats_vpx.h"

enum luna_video_kind { LUNA_H264 = 1, LUNA_HEVC, LUNA_VP9, LUNA_MPEG4 };

/* A decoded picture in display order: planes held in the decoder, or a copy in data. */
struct luna_video_frame {
  struct luna_video_frame *next;
  struct luna_picture picture;
  size_t capacity;
  uint8_t *data;
  void *held[3];
  void (*release)(void *);
};

struct luna_video {
  enum luna_video_kind kind;
  struct luna_video_frame *head, *tail, *shown, *spare;
  int error;               /* sticky within one send */
  union {
    struct {
      cats_avc *d;
      int poc_step;
    } avc;
    struct {
      chd_dstate d;
      int64_t pts[CHD_DPB]; /* by DPB slot */
      bool ready;
    } hevc;
    cats_vp9d *vp9;
    struct {
      cats_m4v *d;
      int references;      /* decoded since the last flush, at most two */
      bool keyed, waiting; /* waiting: the newest reference is not shown yet */
      bool packed;         /* DivX packed bitstream: pts[] is a sorted pool */
      int pts_count;
      int64_t reference_pts, pts[4];
    } mpeg4;
  };
};

static enum luna_video_kind video_kind(const char *name)
{
  return !strcmp(name, "h264") ? LUNA_H264 : !strcmp(name, "hevc") ? LUNA_HEVC :
         !strcmp(name, "vp9") ? LUNA_VP9 : !strcmp(name, "mpeg4") ? LUNA_MPEG4 : 0;
}

/* Decoder threads: LUNARIA_MEDIA_THREADS, else half of the processors, at most
 * four. The host's other half runs the guest, and every thread may hold one
 * more picture back. */
static int video_threads(void)
{
  const char *text = getenv("LUNARIA_MEDIA_THREADS");
  int n = text ? atoi(text) : 0;
  if (n < 1) {
    n = cats_cpu_count() / 2;
    if (n > 4) n = 4;
  }
  return n < 1 ? 1 : n > CATS_THREADS_MAX ? CATS_THREADS_MAX : n;
}

/* An output picture; NULL when out of memory. It gets I420 planes of its own,
 * or with release the caller fills in planes, strides and held. */
static struct luna_video_frame *video_queue(struct luna_video *v, unsigned w, unsigned h, int64_t pts_us,
                                            void (*release)(void *))
{
  if (!w || !h || w > 8192 || h > 8192) {
    v->error = -EINVAL;
    return NULL;
  }
  const size_t cw = (w + 1) / 2, ch = (h + 1) / 2;
  const size_t luma = (size_t)w * h, bytes = release ? 0 : luma + 2 * cw * ch;
  struct luna_video_frame *f = v->spare;
  if (f) v->spare = f->next;
  else f = calloc(1, sizeof *f);
  if (f && f->capacity < bytes) {
    free(f->data);
    f->data = malloc(bytes);
    f->capacity = f->data ? bytes : 0;
  }
  if (!f || f->capacity < bytes) {
    free(f);
    v->error = -ENOMEM;
    return NULL;
  }
  f->next = NULL;
  f->release = release;
  f->picture = (struct luna_picture){
    .stride = {(int)w, (int)cw, (int)cw}, .width = (int)w, .height = (int)h,
    .matrix = 2, .range = 1, .pts_us = pts_us
  };
  if (!release) {
    f->picture.planes[0] = f->data;
    f->picture.planes[1] = f->data + luma;
    f->picture.planes[2] = f->data + luma + cw * ch;
  }
  if (v->tail) v->tail->next = f;
  else v->head = f;
  v->tail = f;
  return f;
}

static void video_recycle(struct luna_video *v, struct luna_video_frame *f)
{
  while (f) {
    struct luna_video_frame *next = f->next;
    if (f->release)
      for (int i = 0; i < 3; ++i) {
        if (f->held[i]) f->release(f->held[i]);
        f->held[i] = NULL;
      }
    f->release = NULL;
    f->next = v->spare;
    v->spare = f;
    f = next;
  }
}

static void plane_copy8(uint8_t *restrict out, size_t out_stride, const uint8_t *restrict in,
                        size_t in_stride, size_t w, size_t h)
{
  for (size_t y = 0; y < h; ++y) memcpy(out + y * out_stride, in + y * in_stride, w);
}

/* ---- H.264 ---- */
static void avc_picture(void *opaque, const cats_avc_frame *f)
{
  struct luna_video *v = opaque;
  struct luna_video_frame *out = video_queue(v, f->width, f->height, (int64_t)f->timestamp, cats_avc_release);
  if (!out) return;
  struct luna_picture *p = &out->picture;
  out->held[0] = cats_avc_hold(f);
  p->matrix = f->matrix;
  p->range = f->full_range ? 2 : 1;
  for (int i = 0; i < 3; ++i) {
    p->planes[i] = (uint8_t *)f->plane[i];
    p->stride[i] = (int)f->stride[i];
  }
}

/* One access unit is one picture, so it is finished without waiting for the
 * next one. A stream that declares no reordering depth is held for the full
 * window only until its picture order count is known to be consecutive. */
static int avc_send(struct luna_video *v, const uint8_t *data, size_t size, int64_t pts_us)
{
  cats_avc *d = v->avc.d;
  if (!size) return cats_avc_flush(d, avc_picture, v);
  d->input_timestamp = (uint64_t)pts_us;
  const int rc = cats_avc_decode(d, data, size, 0, avc_picture, v);
  cats_avc__finish_pic(d);
  for (;;) {
    int64_t poc = INT64_MAX;
    for (int i = 0; i < CATS_AVC_POOL; ++i)
      if (d->pics[i].pending) {
        if (d->pics[i].poc & 1) v->avc.poc_step = 1;
        if (d->pics[i].poc < poc) poc = d->pics[i].poc;
      }
    if (poc == INT64_MAX || poc > (d->shown ? d->shown_poc + v->avc.poc_step : 0)) break;
    cats_avc__bump(d);
  }
  return rc;
}

/* ---- HEVC ---- */
static void hevc_show(struct luna_video *v, chd_pic *best)
{
  if (best->failed) {
    v->error = -EINVAL;
    return;
  }
  if (best->fmt != 1) {
    v->error = -ENOTSUP;
    return;
  }
  struct luna_video_frame *f = video_queue(v, best->width, best->height, v->hevc.pts[best - v->hevc.d.dpb],
                                           best->hbd ? NULL : chd_buf_release);
  if (!f) return;
  struct luna_picture *out = &f->picture;
  if (best->has_colour) out->matrix = (int)best->matrix;
  out->range = best->full_range ? 2 : 1;
  for (int i = 0; i < 3; ++i) {
    const unsigned sub = i ? 1 : 0;
    if (!best->hbd) {
      f->held[i] = chd_buf_hold(best->pl[i]);
      out->planes[i] = best->pl[i] + (size_t)(best->crop_t >> sub) * best->stride[i] + (best->crop_l >> sub);
      out->stride[i] = (int)best->stride[i];
      continue;
    }
    for (size_t y = 0; y < (best->height + sub) >> sub; ++y)
      chd_pic_row8(best, (unsigned)i, best->crop_l >> sub, (best->crop_t >> sub) + y,
                   out->planes[i] + y * out->stride[i], out->stride[i]);
  }
}

/* Copies out the pictures that the threads have finished, or all of them. */
static void hevc_ready(struct luna_video *v, bool drain)
{
  chd_dstate *d = &v->hevc.d;
  if (!d->mt) return;
  cats_frame_threads *f = &d->mt->f;
  while (f->nqueue && chd_pic_ready(d, &d->dpb[f->queue[0]], drain)) {
    hevc_show(v, &d->dpb[f->queue[0]]);
    cats_frames_dequeue(f);
  }
}

static void hevc_output(struct luna_video *v, bool drain)
{
  chd_dstate *d = &v->hevc.d;
  for (;;) {
    unsigned waiting = 0;
    chd_pic *best = NULL;
    for (int i = 0; i < CHD_DPB; ++i) {
      chd_pic *p = &d->dpb[i];
      if (!p->used || !p->out || p == d->cur) continue;
      ++waiting;
      if (!best || p->cvs < best->cvs || (p->cvs == best->cvs && p->poc < best->poc)) best = p;
    }
    if (!best || (!drain && best->cvs >= d->cvs && waiting <= d->reorder)) break;
    if (d->mt) cats_frames_queue(&d->mt->f, (int)(best - d->dpb));
    else hevc_show(v, best);
    best->out = 0;
    if (!best->ref) chd_pic_release(best);
  }
  hevc_ready(v, drain);
}

static int hevc_finish(struct luna_video *v, int64_t pts_us)
{
  chd_dstate *d = &v->hevc.d;
  if (!d->started) return 0;
  const int rc = chd_finish_pic(d);
  if (!rc) v->hevc.pts[d->last - d->dpb] = pts_us;
  chd_reset_picture(d);
  hevc_output(v, false);
  return rc;
}

static int hevc_send(struct luna_video *v, const uint8_t *data, size_t size, int64_t pts_us)
{
  chd_dstate *d = &v->hevc.d;
  if (!size) {
    hevc_output(v, true);
    return 0;
  }
  size_t cursor = chd_annexb_start(data, size), length;
  if (cursor == SIZE_MAX) return -EINVAL;
  const uint8_t *nal;
  int rc = 0, status;
  while (chd_annexb_next(data, size, &cursor, &nal, &length)) {
    status = chd_nal(d, nal, length);
    if (!status && d->finished) {
      status = hevc_finish(v, pts_us);
      if (!rc) rc = status;
      status = chd_nal(d, nal, length);
    }
    if (status) {
      chd_reset_picture(d);
      if (!rc) rc = status;
    }
  }
  status = hevc_finish(v, pts_us);
  return rc ? rc : status;
}

/* ---- VP9 ---- */
static void vp9_release(void *held)
{
  cats_vp9d_frame *f = held;
  cats_vp9d_frame_unref(&f);
}

static int vp9_send(struct luna_video *v, const uint8_t *data, size_t size, int64_t pts_us)
{
  /* The bitstream's color_space in H.273 matrix numbers. */
  static const uint8_t matrix[8] = {2, 5, 1, 6, 7, 9, 2, 0};
  if (!size) return 0;
  const int rc = cats_vp9d_decode(v->vp9, data, size);
  cats_vp9d_frame *f = v->vp9->out;
  if (rc || !f) return rc;
  if (f->ssx != 1 || f->ssy != 1) return -ENOTSUP;
  struct luna_video_frame *out = video_queue(v, (unsigned)f->w, (unsigned)f->h, pts_us, f->hbd ? NULL : vp9_release);
  if (!out) return 0;
  struct luna_picture *p = &out->picture;
  p->matrix = matrix[v->vp9->color_space & 7];
  p->range = v->vp9->color_range ? 2 : 1;
  if (!f->hbd) {
    ++f->refs;
    out->held[0] = f;
    for (int i = 0; i < 3; ++i) {
      p->planes[i] = f->p[i];
      p->stride[i] = f->stride[i];
    }
    return 0;
  }
  for (int i = 0; i < 3; ++i)
    for (size_t y = 0, rows = i ? ((size_t)f->h + 1) / 2 : (size_t)f->h; y < rows; ++y)
      cats_vp9d_row8(f, i, y, p->planes[i] + y * p->stride[i], p->stride[i]);
  return 0;
}

/* ---- MPEG-4 Visual ---- */
static void mpeg4_add_pts(struct luna_video *v, int64_t pts_us)
{
  int n = v->mpeg4.pts_count;
  int64_t *pts = v->mpeg4.pts;
  if (n == 4) memmove(pts, pts + 1, --n * sizeof *pts);
  int at = n;
  for (; at && pts[at - 1] > pts_us; --at) pts[at] = pts[at - 1];
  pts[at] = pts_us;
  v->mpeg4.pts_count = n + 1;
}

static void mpeg4_output(struct luna_video *v, int index, int64_t pts_us)
{
  const cats_m4v *d = v->mpeg4.d;
  if (v->mpeg4.packed && v->mpeg4.pts_count) {
    pts_us = v->mpeg4.pts[0];
    memmove(v->mpeg4.pts, v->mpeg4.pts + 1, --v->mpeg4.pts_count * sizeof pts_us);
  }
  struct luna_video_frame *out = video_queue(v, d->w, d->h, pts_us, NULL);
  if (!out) return;
  struct luna_picture *p = &out->picture;
  for (int i = 0; i < 3; ++i)
    plane_copy8(p->planes[i], p->stride[i], d->fr[index][i], i ? d->cs : d->ys,
                p->stride[i], i ? (d->h + 1) / 2 : d->h);
}

static void mpeg4_drain(struct luna_video *v)
{
  if (v->mpeg4.waiting) mpeg4_output(v, v->mpeg4.d->ref_i, v->mpeg4.reference_pts);
  v->mpeg4.waiting = false;
}

static size_t mpeg4_vop(const uint8_t *data, size_t size, size_t at)
{
  for (; at + 4 < size; ++at)
    if (!data[at] && !data[at + 1] && data[at + 2] == 1 && data[at + 3] == 0xb6) return at;
  return size;
}

/* Whether the VOP after a start code carries a picture. */
static bool mpeg4_coded(const cats_m4v *d, const uint8_t *vop, size_t size)
{
  cats_m4v__br b = {.p = vop, .nbits = size * 8};
  cats_m4v__skip(&b, 2);
  while (cats_m4v__get(&b, 1) && !b.err) {}
  cats_m4v__skip(&b, 2 + d->time_bits);
  return cats_m4v__get(&b, 1) && !b.err;
}

static int mpeg4_send(struct luna_video *v, const uint8_t *data, size_t size, int64_t pts_us)
{
  if (!size) {
    mpeg4_drain(v);
    return 0;
  }
  size_t vop = mpeg4_vop(data, size, 0);
  size_t next = vop < size ? mpeg4_vop(data, size, vop + 4) : size;
  if (next < size && !v->mpeg4.packed) {
    v->mpeg4.packed = true;
    if (v->mpeg4.waiting) mpeg4_add_pts(v, v->mpeg4.reference_pts);
  }
  if (v->mpeg4.packed) mpeg4_add_pts(v, pts_us);
  for (size_t at = 0; at < size;) {
    cats_m4v *d = v->mpeg4.d;
    /* The placeholder that follows a packet of two pictures. */
    if (v->mpeg4.packed && d->have_vol && vop < size && !mpeg4_coded(d, data + vop + 4, next - vop - 4)) return 0;
    int rc = cats_m4v_decode(d, data + at, next - at);
    if (rc == -2 && d->have_vol) { /* a new sequence with another size */
      mpeg4_drain(v);
      cats_m4v *fresh = cats_m4v_new(NULL, 0);
      if (!fresh) return -ENOMEM;
      fresh->decode_b = 1;
      cats_m4v_free(d);
      v->mpeg4.d = d = fresh;
      v->mpeg4.keyed = false;
      v->mpeg4.references = 0;
      rc = cats_m4v_decode(d, data + at, next - at);
    }
    if (rc < 0) return rc;
    if (!rc && d->pict_type == 2) {
      if (v->mpeg4.references == 2) mpeg4_output(v, d->show_i, pts_us);
    } else if (!rc) {
      if (!d->pict_type) v->mpeg4.keyed = true;
      if (v->mpeg4.keyed) {
        if (v->mpeg4.waiting) mpeg4_output(v, d->old_i, v->mpeg4.reference_pts);
        v->mpeg4.reference_pts = pts_us;
        v->mpeg4.waiting = true;
        if (v->mpeg4.references < 2) ++v->mpeg4.references;
        if (d->low_delay || d->vo_type == 1) mpeg4_drain(v);
      }
    }
    at = vop = next;
    next = at < size ? mpeg4_vop(data, size, at + 4) : size;
  }
  return 0;
}

/* ---- Common interface ---- */
static bool luna_video_supported(const char *name)
{
  return video_kind(name) != 0;
}

/* Drops every picture; the parameter sets stay. */
static void luna_video_flush(struct luna_video *v)
{
  if (v->kind == LUNA_H264 && v->avc.d) (void)cats_avc_flush(v->avc.d, NULL, NULL);
  else if (v->kind == LUNA_HEVC) {
    chd_dstate *d = &v->hevc.d;
    chd_reset_picture(d);
    if (d->mt) {
      cats_threads_wait_all(&d->mt->f.t);
      while (d->mt->f.nqueue) cats_frames_dequeue(&d->mt->f);
    }
    for (int i = 0; i < CHD_DPB; ++i) if (d->dpb[i].used) chd_pic_release(&d->dpb[i]);
    d->after_eos = 1;
  } else if (v->kind == LUNA_MPEG4) {
    v->mpeg4.keyed = v->mpeg4.waiting = false;
    v->mpeg4.references = v->mpeg4.pts_count = 0;
  }
  video_recycle(v, v->head);
  video_recycle(v, v->shown);
  v->head = v->tail = v->shown = NULL;
}

static void luna_video_close(struct luna_video *v)
{
  if (!v) return;
  luna_video_flush(v);
  while (v->spare) {
    struct luna_video_frame *f = v->spare;
    v->spare = f->next;
    free(f->data);
    free(f);
  }
  if (v->kind == LUNA_H264) cats_avc_free(v->avc.d);
  else if (v->kind == LUNA_HEVC) chd_dec_free(&v->hevc.d);
  else if (v->kind == LUNA_VP9) cats_vp9d_free(v->vp9);
  else cats_m4v_free(v->mpeg4.d);
  free(v);
}

static struct luna_video *luna_video_open(const char *name)
{
  struct luna_video *v = calloc(1, sizeof *v);
  if (!v) return NULL;
  v->kind = video_kind(name);
  bool ok = false;
  switch (v->kind) {
  case LUNA_H264:
    v->avc.d = cats_avc_new();
    v->avc.poc_step = 2;
    ok = v->avc.d && !cats_avc_set_threads(v->avc.d, video_threads());
    break;
  case LUNA_HEVC:
    ok = !chd_dec_init(&v->hevc.d) && !chd_set_threads(&v->hevc.d, video_threads());
    break;
  case LUNA_VP9:
    v->vp9 = cats_vp9d_create();
    ok = v->vp9 && !cats_vp9d_set_threads(v->vp9, video_threads());
    break;
  case LUNA_MPEG4:
    v->mpeg4.d = cats_m4v_new(NULL, 0);
    ok = v->mpeg4.d != NULL;
    if (ok) v->mpeg4.d->decode_b = 1;
    break;
  default:
    free(v);
    return NULL;
  }
  if (ok) return v;
  luna_video_close(v);
  return NULL;
}

static int luna_video_send(struct luna_video *v, const uint8_t *data, size_t size, int64_t pts_us)
{
  v->error = 0;
  const int rc = v->kind == LUNA_H264 ? avc_send(v, data, size, pts_us) :
                 v->kind == LUNA_HEVC ? hevc_send(v, data, size, pts_us) :
                 v->kind == LUNA_VP9 ? vp9_send(v, data, size, pts_us) :
                 mpeg4_send(v, data, size, pts_us);
  return rc ? rc : v->error;
}

/* Whether a picture that is due is still with the threads; waits until it is finished. */
static bool video_wait_due(struct luna_video *v)
{
  if (v->kind == LUNA_H264 && v->avc.d->mt) {
    cats_avc *d = v->avc.d;
    if (!d->mt->f.nqueue) return false;
    cats_progress_wait(&d->mt->f.t, &d->pics[d->mt->f.queue[0]].lines, INT_MAX);
    return true;
  }
  if (v->kind == LUNA_HEVC && v->hevc.d.mt) {
    chd_dstate *d = &v->hevc.d;
    return d->mt->f.nqueue && chd_pic_ready(d, &d->dpb[d->mt->f.queue[0]], 1);
  }
  return false;
}

static bool luna_video_receive(struct luna_video *v, struct luna_picture *picture, bool wait)
{
  video_recycle(v, v->shown);
  v->shown = NULL;
  while (!v->head) {
    const bool more = wait && video_wait_due(v);
    if (v->kind == LUNA_H264 && v->avc.d->mt) cats_avc__drain(v->avc.d, 0);
    else if (v->kind == LUNA_HEVC) hevc_ready(v, false);
    if (!more) break;
  }
  struct luna_video_frame *f = v->head;
  if (!f) return false;
  v->head = f->next;
  if (!v->head) v->tail = NULL;
  f->next = NULL;
  v->shown = f;
  *picture = f->picture;
  return true;
}

/* ---- AAC ---- */
struct luna_aac_decoder {
  cats_aac__decoder d;
  uint8_t config[64];
  size_t config_bytes;
  bool probing;            /* SBR may turn up in the first access unit */
  double pcm[2048 * 8];
};

static int aac_restart(struct luna_aac_decoder *a)
{
  cats_aac__sbr_free(&a->d);
  memset(&a->d, 0, sizeof a->d);
  /* 2: a parametric-stereo stream plays as its mono downmix. */
  return cats_aac__asc_init_ex(&a->d, a->config, a->config_bytes, 2);
}

static void luna_aac_decoder_close(struct luna_aac_decoder *a)
{
  if (!a) return;
  cats_aac__sbr_free(&a->d);
  free(a);
}

static struct luna_aac_decoder *luna_aac_decoder_open(const uint8_t *config, size_t bytes)
{
  if (!config || bytes < 2 || bytes > sizeof ((struct luna_aac_decoder *)0)->config) return NULL;
  struct luna_aac_decoder *a = calloc(1, sizeof *a);
  if (!a) return NULL;
  memcpy(a->config, config, bytes);
  a->config_bytes = bytes;
  if (aac_restart(a)) {
    luna_aac_decoder_close(a);
    return NULL;
  }
  a->probing = !a->d.sbr && a->d.stats.sample_rate <= 24000;
  return a;
}

static void luna_aac_decoder_flush(struct luna_aac_decoder *a)
{
  const bool sbr = a->d.sbr != NULL;
  (void)aac_restart(a);
  if (sbr && !a->d.sbr) (void)cats_aac__sbr_enable(&a->d);
}

static int luna_aac_decode(struct luna_aac_decoder *a, const uint8_t *data, size_t bytes,
                    int16_t *out, size_t capacity, int *rate, int *channels)
{
  cats_aac__decoder *d = &a->d;
  const bool probe = a->probing;
  a->probing = false;
  d->sbr_probe = probe;
  if (cats_aac__read_au(d, data, bytes, a->pcm)) return -1;
  if (probe && d->sbr_seen) {
    /* Implicit HE-AAC signalling: start again at twice the core rate. */
    if (aac_restart(a) || cats_aac__sbr_enable(d) || cats_aac__read_au(d, data, bytes, a->pcm)) return -1;
  }
  const unsigned frames = cats_aac__au_frames(d);
  const size_t samples = (size_t)frames * d->layout.ch;
  if (!samples || samples > capacity) return -1;
  for (size_t i = 0; i < samples; ++i) {
    const double v = a->pcm[i] * 32768.0;
    out[i] = v >= 32767.0 ? 32767 : v <= -32768.0 ? -32768 : (int16_t)lrint(v);
  }
  *rate = (int)(d->sbr ? 2 * d->stats.sample_rate : d->stats.sample_rate);
  *channels = (int)d->layout.ch;
  return (int)frames;
}

static int cats_supports(const char *name)
{
  return luna_video_supported(name);
}

static void *cats_open(const char *name)
{
  return luna_video_open(name);
}

static void cats_close(void *decoder)
{
  luna_video_close(decoder);
}

static void cats_flush(void *decoder)
{
  luna_video_flush(decoder);
}

static int cats_send(void *decoder, uint8_t *data, int size, int64_t pts_us)
{
  return luna_video_send(decoder, data, size > 0 ? (size_t)size : 0, pts_us);
}

static int cats_receive(void *decoder, struct luna_picture *picture)
{
  return luna_video_receive(decoder, picture, false);
}

int luna_video_wait_v1(void *decoder, struct luna_picture *picture)
{
  return luna_video_receive(decoder, picture, true);
}

const struct luna_video_api luna_video_v1 = {
  cats_supports, cats_open, cats_close, cats_flush, cats_send, cats_receive
};

/* The subset of the FDK AAC decoder's interface that dvm_media.c calls, for
 * raw access units. */
struct cats_fdk {
  struct { int rate, frame_size, channels; } info;
  struct luna_aac_decoder *aac;
  uint8_t *unit;
  size_t unit_bytes, unit_capacity;
};
enum { CATS_FDK_NOT_ENOUGH_BITS = 0x1002, CATS_FDK_ERROR = 0x4002, CATS_FDK_CLEAR_BUFFER = 0x0603 };

void *aacDecoder_Open(int transport, unsigned layers)
{
  (void)layers;
  return transport ? NULL : calloc(1, sizeof(struct cats_fdk));
}

void aacDecoder_Close(void *decoder)
{
  struct cats_fdk *f = decoder;
  if (!f) return;
  luna_aac_decoder_close(f->aac);
  free(f->unit);
  free(f);
}

int aacDecoder_ConfigRaw(void *decoder, uint8_t **config, const unsigned *bytes)
{
  struct cats_fdk *f = decoder;
  luna_aac_decoder_close(f->aac);
  f->aac = luna_aac_decoder_open(config[0], bytes[0]);
  f->unit_bytes = 0;
  return f->aac ? 0 : CATS_FDK_ERROR;
}

int aacDecoder_Fill(void *decoder, uint8_t **data, const unsigned *bytes, unsigned *valid)
{
  struct cats_fdk *f = decoder;
  if (*bytes > f->unit_capacity) {
    uint8_t *grown = realloc(f->unit, *bytes);
    if (!grown) return CATS_FDK_ERROR;
    f->unit = grown;
    f->unit_capacity = *bytes;
  }
  if (*bytes) memcpy(f->unit, data[0], *bytes);
  f->unit_bytes = *bytes;
  *valid = 0;
  return 0;
}

int aacDecoder_DecodeFrame(void *decoder, int16_t *pcm, int capacity, unsigned flags)
{
  struct cats_fdk *f = decoder;
  (void)flags;               /* the history is cleared by SetParam already */
  if (!f->unit_bytes) return CATS_FDK_NOT_ENOUGH_BITS;
  const int frames = f->aac && capacity > 0 ?
                     luna_aac_decode(f->aac, f->unit, f->unit_bytes, pcm, (size_t)capacity,
                                     &f->info.rate, &f->info.channels) : -1;
  f->unit_bytes = 0;
  if (frames < 0) return CATS_FDK_ERROR;
  f->info.frame_size = frames;
  return frames ? 0 : CATS_FDK_NOT_ENOUGH_BITS;
}

int aacDecoder_SetParam(void *decoder, int parameter, int value)
{
  struct cats_fdk *f = decoder;
  if (parameter != CATS_FDK_CLEAR_BUFFER || !value) return 0;
  f->unit_bytes = 0;
  if (f->aac) luna_aac_decoder_flush(f->aac);
  return 0;
}

const void *aacDecoder_GetStreamInfo(void *decoder)
{
  return &((struct cats_fdk *)decoder)->info;
}
#endif /* LUNA_CATS_IMPLEMENTATION */
#endif /* LUNA_MEDIA_CODEC_H */

#ifdef LUNA_MEDIA_CODEC_IMPLEMENTATION
#ifndef LUNA_MEDIA_CODEC_IMPLEMENTED
#define LUNA_MEDIA_CODEC_IMPLEMENTED
#include "lunaria_os.h"
#ifdef LUNA_MEDIA_CODEC_DECODERS
#include "dvm/dvm_media.h"
#define LMC_DECODER(...) __VA_ARGS__
#else
#define LMC_DECODER(...)
#endif
#include <inttypes.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

/* ---- FDK AAC encoder ---------------------------------------------------- */
/* Public FDK AAC C ABI. No private codec structures or versioned field offsets.
 * Definitions: Android external/aac, libAACenc/include/aacenc_lib.h. */
struct aac_info {
  unsigned max_output,max_ancillary,fill,channels,frame_length,delay,core_delay;
  unsigned char config[64];
  unsigned config_size;
};
struct aac_buffers { int count; void **buffers; int *ids,*sizes,*elements; };
struct aac_input { int samples,ancillary; };
struct aac_output { int bytes,samples,ancillary,reservoir; };
static struct {
  void *library;
  int (*open)(void **,unsigned,unsigned);
  int (*close)(void **);
  int (*set)(void *,int,unsigned);
  int (*encode)(void *,const struct aac_buffers *,const struct aac_buffers *,
                const struct aac_input *,struct aac_output *);
  int (*info)(void *,struct aac_info *);
} api;
static pthread_once_t once=PTHREAD_ONCE_INIT;
static void load_api(void)
{
  static const char *const names[]={"libfdk-aac.so.2","libfdk-aac.so","libfdk-aac.2.dylib","fdk-aac.dll"};
  void *library=NULL;
  for (size_t i=0;i<sizeof names/sizeof *names && !library;++i)
    library=luna_os_library_open_local(names[i]);
  if (!library) return;
#define LOAD(F,N) do { void *p=luna_os_library_symbol(library,N); \
  if (!p) { luna_os_library_close(library); memset(&api,0,sizeof api); return; } \
  memcpy(&api.F,&p,sizeof p); } while (0)
  LOAD(open,"aacEncOpen"); LOAD(close,"aacEncClose");
  LOAD(set,"aacEncoder_SetParam"); LOAD(encode,"aacEncEncode"); LOAD(info,"aacEncInfo");
#undef LOAD
  api.library=library;
}
bool luna_aac_available(void) { pthread_once(&once,load_api); return api.library!=NULL; }
struct luna_aac { void *handle; struct aac_info info; int channels; bool drained; };
struct luna_aac *luna_aac_new(int rate,int channels,int bitrate,int profile)
{
  if (rate<=0 || channels<1 || channels>2 || bitrate<=0 ||
      (profile!=2 && profile!=5 && profile!=29) || !luna_aac_available()) return NULL;
  struct luna_aac *c=calloc(1,sizeof *c);
  if (!c) return NULL;
  c->channels=channels;
  if (api.open(&c->handle,0,(unsigned)channels) ||
      api.set(c->handle,0x100,(unsigned)profile) ||
      api.set(c->handle,0x103,(unsigned)rate) ||
      api.set(c->handle,0x106,(unsigned)channels) ||
      api.set(c->handle,0x101,(unsigned)bitrate) ||
      api.set(c->handle,0x300,0) || /* TT_MP4_RAW */
      api.encode(c->handle,NULL,NULL,NULL,NULL) || api.info(c->handle,&c->info) ||
      c->info.config_size>sizeof c->info.config || !c->info.frame_length ||
      !c->info.max_output) { luna_aac_free(c); return NULL; }
  return c;
}
void luna_aac_free(struct luna_aac *c)
{
  if (!c) return;
  if (c->handle) api.close(&c->handle);
  free(c);
}
const uint8_t *luna_aac_config(const struct luna_aac *c,size_t *size)
{ if (size) *size=c ? c->info.config_size : 0; return c ? c->info.config : NULL; }
unsigned luna_aac_frame_samples(const struct luna_aac *c) { return c ? c->info.frame_length : 0; }
unsigned luna_aac_delay(const struct luna_aac *c) { return c ? c->info.delay : 0; }
size_t luna_aac_max_output(const struct luna_aac *c) { return c ? c->info.max_output : 0; }
int luna_aac_encode(struct luna_aac *c,const int16_t *pcm,int samples,
                    uint8_t *data,size_t capacity,int *consumed,size_t *written)
{
  if (consumed) *consumed=0;
  if (written) *written=0;
  if (!c || !consumed || !written || !data || capacity>INT_MAX ||
      capacity<c->info.max_output || samples < -1 ||
      (samples>=0 && (samples%c->channels || (samples && !pcm)))) return -1;
  if (c->drained) return 1;
  if (samples>INT_MAX/(int)sizeof *pcm) return -1;
  void *in=(void *)pcm,*out=data;
  int in_id=0,out_id=3,in_size=samples<0 ? 0 : samples*(int)sizeof *pcm;
  int out_size=(int)capacity,in_element=sizeof *pcm,out_element=1;
  struct aac_buffers input={1,&in,&in_id,&in_size,&in_element};
  struct aac_buffers output={1,&out,&out_id,&out_size,&out_element};
  struct aac_input args={samples,0};
  struct aac_output result={0};
  int error=api.encode(c->handle,&input,&output,&args,&result);
  if (error==0x80) { c->drained=true; return 1; }
  if (error || result.samples<0 || result.samples>(samples<0 ? 0 : samples) ||
      result.bytes<0 || (size_t)result.bytes>capacity) return -1;
  *consumed=result.samples; *written=(size_t)result.bytes;
  return 0;
}

/* ---- AMediaFormat ------------------------------------------------------- */
enum mf_kind { MFK_NONE,MFK_I32,MFK_I64,MFK_FLOAT,MFK_DOUBLE,MFK_SIZE,MFK_RECT,MFK_STRING,MFK_BUFFER };
struct mf_bytes { void *data; size_t size; uintptr_t address; };
struct mf_buffer {
  unsigned refs;
  struct luna_mf_allocator allocator;
  struct mf_bytes bytes;
};
union mf_value {
  int32_t i32;
  int64_t i64;
  float f;
  double d;
  size_t size;
  int32_t rect[4];
  char *string;
  struct mf_buffer *buffer;
};
struct mf_entry {
  char *name;
  enum mf_kind kind;
  union mf_value value;
  /* Android getString caches a separate result until its next lookup. */
  struct mf_bytes cache;
};
struct AMediaFormat {
  struct luna_mf_allocator allocator;
  struct mf_entry *entries;
  size_t count,capacity;
  struct mf_bytes debug;
};
static void *host_allocate(void *unused,size_t size,uintptr_t *address)
{
  (void)unused;
  void *p=malloc(size ? size : 1);
  *address=(uintptr_t)p;
  return p;
}
static void host_release(void *unused,void *p,uintptr_t address)
{
  (void)unused; (void)address; free(p);
}
static char *mf_string(const char *s)
{
  if (!s) return NULL;
  size_t n=strlen(s)+1;
  char *p=malloc(n);
  if (p) memcpy(p,s,n);
  return p;
}
static struct mf_bytes mf_allocate(const struct luna_mf_allocator *a,size_t size)
{
  struct mf_bytes bytes={0};
  bytes.data=a->allocate(a->context,size ? size : 1,&bytes.address);
  if (bytes.data) bytes.size=size;
  return bytes;
}
static void mf_release(const struct luna_mf_allocator *a,struct mf_bytes *bytes)
{
  if (bytes->data) a->release(a->context,bytes->data,bytes->address);
  memset(bytes,0,sizeof *bytes);
}
static void mf_value_clear(struct mf_entry *e)
{
  if (e->kind==MFK_STRING) free(e->value.string);
  if (e->kind==MFK_BUFFER && !--e->value.buffer->refs) {
    struct mf_buffer *buffer=e->value.buffer;
    mf_release(&buffer->allocator,&buffer->bytes);
    free(buffer);
  }
  memset(&e->value,0,sizeof e->value);
  e->kind=MFK_NONE;
}
static struct mf_entry *mf_add(AMediaFormat *f,const char *name)
{
  if (f->count==f->capacity) {
    size_t capacity=f->capacity ? f->capacity*2 : 8;
    if (capacity<f->capacity || capacity>SIZE_MAX/sizeof *f->entries) return NULL;
    struct mf_entry *entries=realloc(f->entries,capacity*sizeof *entries);
    if (!entries) return NULL;
    f->entries=entries; f->capacity=capacity;
  }
  char *key=mf_string(name);
  if (!key) return NULL;
  struct mf_entry *e=&f->entries[f->count++];
  memset(e,0,sizeof *e); e->name=key;
  return e;
}
static struct mf_entry *mf_find(AMediaFormat *f,const char *name,bool create)
{
  if (!f || !name) return NULL;
  for (size_t i=0;i<f->count;++i)
    if (!strcmp(f->entries[i].name,name)) return &f->entries[i];
  return create ? mf_add(f,name) : NULL;
}
AMediaFormat *luna_media_format_new(const struct luna_mf_allocator *allocator)
{
  if (allocator && (!allocator->allocate || !allocator->release)) return NULL;
  AMediaFormat *f=calloc(1,sizeof *f);
  if (f) {
    const struct luna_mf_allocator host={NULL,host_allocate,host_release};
    f->allocator=allocator ? *allocator : host;
  }
  return f;
}
AMediaFormat *AMediaFormat_new(void) { return luna_media_format_new(NULL); }
void AMediaFormat_clear(AMediaFormat *f)
{
  if (f) for (size_t i=0;i<f->count;++i) mf_value_clear(&f->entries[i]);
}
media_status_t AMediaFormat_delete(AMediaFormat *f)
{
  if (!f) return 0;
  AMediaFormat_clear(f);
  for (size_t i=0;i<f->count;++i) {
    free(f->entries[i].name);
    mf_release(&f->allocator,&f->entries[i].cache);
  }
  free(f->entries);
  mf_release(&f->allocator,&f->debug);
  free(f);
  return 0;
}
#define MF_SCALAR(NAME,TYPE,KIND,MEMBER) \
bool AMediaFormat_get##NAME(AMediaFormat *f,const char *key,TYPE *out) { \
  struct mf_entry *e=mf_find(f,key,false); \
  if (!e || e->kind!=KIND || !out) return false; \
  *out=e->value.MEMBER; return true; \
} \
void AMediaFormat_set##NAME(AMediaFormat *f,const char *key,TYPE value) { \
  struct mf_entry *e=mf_find(f,key,true); \
  if (e) { mf_value_clear(e); e->kind=KIND; e->value.MEMBER=value; } \
}
MF_SCALAR(Int32,int32_t,MFK_I32,i32)
MF_SCALAR(Int64,int64_t,MFK_I64,i64)
MF_SCALAR(Float,float,MFK_FLOAT,f)
MF_SCALAR(Double,double,MFK_DOUBLE,d)
MF_SCALAR(Size,size_t,MFK_SIZE,size)
#undef MF_SCALAR
void AMediaFormat_setRect(AMediaFormat *f,const char *key,int32_t l,int32_t t,int32_t r,int32_t b)
{
  struct mf_entry *e=mf_find(f,key,true);
  if (!e) return;
  mf_value_clear(e); e->kind=MFK_RECT;
  e->value.rect[0]=l; e->value.rect[1]=t; e->value.rect[2]=r; e->value.rect[3]=b;
}
bool AMediaFormat_getRect(AMediaFormat *f,const char *key,int32_t *l,int32_t *t,int32_t *r,int32_t *b)
{
  struct mf_entry *e=mf_find(f,key,false);
  if (!e || e->kind!=MFK_RECT || !l || !t || !r || !b) return false;
  *l=e->value.rect[0]; *t=e->value.rect[1]; *r=e->value.rect[2]; *b=e->value.rect[3]; return true;
}
void AMediaFormat_setString(AMediaFormat *f,const char *key,const char *value)
{
  char *copy=mf_string(value);
  if (!copy) return;
  struct mf_entry *e=mf_find(f,key,true);
  if (!e) { free(copy); return; }
  mf_value_clear(e); e->kind=MFK_STRING; e->value.string=copy;
}
bool AMediaFormat_getString(AMediaFormat *f,const char *key,const char **out)
{
  struct mf_entry *e=mf_find(f,key,false);
  if (!e) return false;
  if (e->kind!=MFK_STRING || !out) {
    mf_release(&f->allocator,&e->cache);
    return false;
  }
  size_t size=strlen(e->value.string)+1;
  if (e->cache.size!=size) {
    mf_release(&f->allocator,&e->cache);
    e->cache=mf_allocate(&f->allocator,size);
    if (!e->cache.data) return false;
  }
  memcpy(e->cache.data,e->value.string,size);
  *out=e->cache.data;
  return true;
}
void AMediaFormat_setBuffer(AMediaFormat *f,const char *key,const void *data,size_t size)
{
  if (!f || (!data && size)) return;
  struct mf_buffer *buffer=calloc(1,sizeof *buffer);
  if (!buffer) return;
  buffer->allocator=f->allocator;
  buffer->bytes=mf_allocate(&buffer->allocator,size);
  if (!buffer->bytes.data) { free(buffer); return; }
  if (size) memcpy(buffer->bytes.data,data,size);
  buffer->refs=1;
  struct mf_entry *e=mf_find(f,key,true);
  if (!e) { mf_release(&buffer->allocator,&buffer->bytes); free(buffer); return; }
  mf_value_clear(e); e->kind=MFK_BUFFER; e->value.buffer=buffer;
}
bool AMediaFormat_getBuffer(AMediaFormat *f,const char *key,void **data,size_t *size)
{
  struct mf_entry *e=mf_find(f,key,false);
  if (!e || e->kind!=MFK_BUFFER || !data || !size) return false;
  *data=e->value.buffer->bytes.data; *size=e->value.buffer->bytes.size; return true;
}
media_status_t AMediaFormat_copy(AMediaFormat *to,AMediaFormat *from)
{
  if (!to || !from) return -10004;
  /* Source keys are unique. A fresh destination needs no duplicate checks. */
  bool fresh=!to->count;
  AMediaFormat_clear(to);
  for (size_t i=0;i<from->count;++i) {
    const struct mf_entry *src=&from->entries[i];
    if (src->kind==MFK_NONE) continue;
    struct mf_entry *dst=fresh ? mf_add(to,src->name) : mf_find(to,src->name,true);
    if (!dst) return -10000;
    if (src->kind==MFK_STRING) {
      char *copy=mf_string(src->value.string);
      if (!copy) return -10000;
      dst->value.string=copy;
    } else {
      dst->value=src->value;
      if (src->kind==MFK_BUFFER) ++dst->value.buffer->refs;
    }
    dst->kind=src->kind;
  }
  return 0;
}
static int mf_print_entry(const struct mf_entry *e,const char *sep,char *p,size_t size)
{
  switch (e->kind) {
  case MFK_I32: return snprintf(p,size,"%s%s: int32(%" PRId32 ")",sep,e->name,e->value.i32);
  case MFK_I64: return snprintf(p,size,"%s%s: int64(%" PRId64 ")",sep,e->name,e->value.i64);
  case MFK_FLOAT: return snprintf(p,size,"%s%s: float(%f)",sep,e->name,(double)e->value.f);
  case MFK_DOUBLE: return snprintf(p,size,"%s%s: double(%f)",sep,e->name,e->value.d);
  case MFK_SIZE: return snprintf(p,size,"%s%s: size_t(%zu)",sep,e->name,e->value.size);
  case MFK_RECT: return snprintf(p,size,"%s%s: Rect(%" PRId32 ", %" PRId32 ", %" PRId32 ", %" PRId32 ")",sep,e->name,
                                 e->value.rect[0],e->value.rect[1],e->value.rect[2],e->value.rect[3]);
  case MFK_STRING: return snprintf(p,size,"%s%s: string(%s)",sep,e->name,e->value.string);
  case MFK_BUFFER: return snprintf(p,size,"%s%s: data",sep,e->name);
  default: return -1;
  }
}

/* Like snprintf, count the full result even after the destination fills. */
static size_t mf_render(const AMediaFormat *f,char *p,size_t size)
{
  size_t used=0;
  for (size_t i=0;i<f->count;++i) {
    const struct mf_entry *e=&f->entries[i];
    if (e->kind==MFK_NONE) continue;
    int n=mf_print_entry(e,used ? ", " : "",p,size);
    if (n<0 || (size_t)n>SIZE_MAX-used) return 0;
    used+=n;
    if ((size_t)n<size) { p+=n; size-=n; } else size=0;
  }
  if (size>=2) memcpy(p,"}",2);
  return used<=SIZE_MAX-2 ? used+2 : 0;
}
const char *AMediaFormat_toString(AMediaFormat *f)
{
  if (!f) return NULL;
  char local[512];
  size_t size=mf_render(f,local,sizeof local);
  if (!size) return NULL;
  struct mf_bytes bytes=mf_allocate(&f->allocator,size);
  if (!bytes.data) return NULL;
  if (size<=sizeof local) memcpy(bytes.data,local,size);
  else if (mf_render(f,bytes.data,size)!=size) {
    mf_release(&f->allocator,&bytes);
    return NULL;
  }
  mf_release(&f->allocator,&f->debug);
  f->debug=bytes;
  return bytes.data;
}
uintptr_t luna_media_format_address(const AMediaFormat *f,const void *p)
{
  if (!f || !p) return 0;
  if (f->debug.data==p) return f->debug.address;
  for (size_t i=0;i<f->count;++i) {
    const struct mf_entry *e=&f->entries[i];
    if (e->cache.data==p) return e->cache.address;
    if (e->kind==MFK_BUFFER && e->value.buffer->bytes.data==p) return e->value.buffer->bytes.address;
  }
  return 0;
}
/* Android 12 NDK MediaFormat key values. SPDX-License-Identifier: MPL-2.0 */
const char *AMEDIAFORMAT_KEY_AAC_DRC_ATTENUATION_FACTOR="aac-drc-cut-level";
const char *AMEDIAFORMAT_KEY_AAC_DRC_BOOST_FACTOR="aac-drc-boost-level";
const char *AMEDIAFORMAT_KEY_AAC_DRC_HEAVY_COMPRESSION="aac-drc-heavy-compression";
const char *AMEDIAFORMAT_KEY_AAC_DRC_TARGET_REFERENCE_LEVEL="aac-target-ref-level";
const char *AMEDIAFORMAT_KEY_AAC_ENCODED_TARGET_LEVEL="aac-encoded-target-level";
const char *AMEDIAFORMAT_KEY_AAC_MAX_OUTPUT_CHANNEL_COUNT="aac-max-output-channel_count";
const char *AMEDIAFORMAT_KEY_AAC_PROFILE="aac-profile";
const char *AMEDIAFORMAT_KEY_AAC_SBR_MODE="aac-sbr-mode";
const char *AMEDIAFORMAT_KEY_ALBUM="album";
const char *AMEDIAFORMAT_KEY_ALBUMART="albumart";
const char *AMEDIAFORMAT_KEY_ALBUMARTIST="albumartist";
const char *AMEDIAFORMAT_KEY_ARTIST="artist";
const char *AMEDIAFORMAT_KEY_AUDIO_PRESENTATION_INFO="audio-presentation-info";
const char *AMEDIAFORMAT_KEY_AUDIO_PRESENTATION_PRESENTATION_ID="audio-presentation-presentation-id";
const char *AMEDIAFORMAT_KEY_AUDIO_PRESENTATION_PROGRAM_ID="audio-presentation-program-id";
const char *AMEDIAFORMAT_KEY_AUDIO_SESSION_ID="audio-session-id";
const char *AMEDIAFORMAT_KEY_AUTHOR="author";
const char *AMEDIAFORMAT_KEY_BITRATE_MODE="bitrate-mode";
const char *AMEDIAFORMAT_KEY_BITS_PER_SAMPLE="bits-per-sample";
const char *AMEDIAFORMAT_KEY_BIT_RATE="bitrate";
const char *AMEDIAFORMAT_KEY_CAPTURE_RATE="capture-rate";
const char *AMEDIAFORMAT_KEY_CDTRACKNUMBER="cdtracknum";
const char *AMEDIAFORMAT_KEY_CHANNEL_COUNT="channel-count";
const char *AMEDIAFORMAT_KEY_CHANNEL_MASK="channel-mask";
const char *AMEDIAFORMAT_KEY_COLOR_FORMAT="color-format";
const char *AMEDIAFORMAT_KEY_COLOR_RANGE="color-range";
const char *AMEDIAFORMAT_KEY_COLOR_STANDARD="color-standard";
const char *AMEDIAFORMAT_KEY_COLOR_TRANSFER="color-transfer";
const char *AMEDIAFORMAT_KEY_COMPILATION="compilation";
const char *AMEDIAFORMAT_KEY_COMPLEXITY="complexity";
const char *AMEDIAFORMAT_KEY_COMPOSER="composer";
const char *AMEDIAFORMAT_KEY_CREATE_INPUT_SURFACE_SUSPENDED="create-input-buffers-suspended";
const char *AMEDIAFORMAT_KEY_CRYPTO_DEFAULT_IV_SIZE="crypto-default-iv-size";
const char *AMEDIAFORMAT_KEY_CRYPTO_ENCRYPTED_BYTE_BLOCK="crypto-encrypted-byte-block";
const char *AMEDIAFORMAT_KEY_CRYPTO_ENCRYPTED_SIZES="crypto-encrypted-sizes";
const char *AMEDIAFORMAT_KEY_CRYPTO_IV="crypto-iv";
const char *AMEDIAFORMAT_KEY_CRYPTO_KEY="crypto-key";
const char *AMEDIAFORMAT_KEY_CRYPTO_MODE="crypto-mode";
const char *AMEDIAFORMAT_KEY_CRYPTO_PLAIN_SIZES="crypto-plain-sizes";
const char *AMEDIAFORMAT_KEY_CRYPTO_SKIP_BYTE_BLOCK="crypto-skip-byte-block";
const char *AMEDIAFORMAT_KEY_CSD="csd";
const char *AMEDIAFORMAT_KEY_CSD_0="csd-0";
const char *AMEDIAFORMAT_KEY_CSD_1="csd-1";
const char *AMEDIAFORMAT_KEY_CSD_2="csd-2";
const char *AMEDIAFORMAT_KEY_CSD_AVC="csd-avc";
const char *AMEDIAFORMAT_KEY_CSD_HEVC="csd-hevc";
const char *AMEDIAFORMAT_KEY_D263="d263";
const char *AMEDIAFORMAT_KEY_DATE="date";
const char *AMEDIAFORMAT_KEY_DISCNUMBER="discnum";
const char *AMEDIAFORMAT_KEY_DISPLAY_CROP="crop";
const char *AMEDIAFORMAT_KEY_DISPLAY_HEIGHT="display-height";
const char *AMEDIAFORMAT_KEY_DISPLAY_WIDTH="display-width";
const char *AMEDIAFORMAT_KEY_DURATION="durationUs";
const char *AMEDIAFORMAT_KEY_ENCODER_DELAY="encoder-delay";
const char *AMEDIAFORMAT_KEY_ENCODER_PADDING="encoder-padding";
const char *AMEDIAFORMAT_KEY_ESDS="esds";
const char *AMEDIAFORMAT_KEY_EXIF_OFFSET="exif-offset";
const char *AMEDIAFORMAT_KEY_EXIF_SIZE="exif-size";
const char *AMEDIAFORMAT_KEY_FLAC_COMPRESSION_LEVEL="flac-compression-level";
const char *AMEDIAFORMAT_KEY_FRAME_COUNT="frame-count";
const char *AMEDIAFORMAT_KEY_FRAME_RATE="frame-rate";
const char *AMEDIAFORMAT_KEY_GENRE="genre";
const char *AMEDIAFORMAT_KEY_GRID_COLUMNS="grid-cols";
const char *AMEDIAFORMAT_KEY_GRID_ROWS="grid-rows";
const char *AMEDIAFORMAT_KEY_HAPTIC_CHANNEL_COUNT="haptic-channel-count";
const char *AMEDIAFORMAT_KEY_HDR10_PLUS_INFO="hdr10-plus-info";
const char *AMEDIAFORMAT_KEY_HDR_STATIC_INFO="hdr-static-info";
const char *AMEDIAFORMAT_KEY_HEIGHT="height";
const char *AMEDIAFORMAT_KEY_ICC_PROFILE="icc-profile";
const char *AMEDIAFORMAT_KEY_INTRA_REFRESH_PERIOD="intra-refresh-period";
const char *AMEDIAFORMAT_KEY_IS_ADTS="is-adts";
const char *AMEDIAFORMAT_KEY_IS_AUTOSELECT="is-autoselect";
const char *AMEDIAFORMAT_KEY_IS_DEFAULT="is-default";
const char *AMEDIAFORMAT_KEY_IS_FORCED_SUBTITLE="is-forced-subtitle";
const char *AMEDIAFORMAT_KEY_IS_SYNC_FRAME="is-sync-frame";
const char *AMEDIAFORMAT_KEY_I_FRAME_INTERVAL="i-frame-interval";
const char *AMEDIAFORMAT_KEY_LANGUAGE="language";
const char *AMEDIAFORMAT_KEY_LAST_SAMPLE_INDEX_IN_CHUNK="last-sample-index-in-chunk";
const char *AMEDIAFORMAT_KEY_LATENCY="latency";
const char *AMEDIAFORMAT_KEY_LEVEL="level";
const char *AMEDIAFORMAT_KEY_LOCATION="location";
const char *AMEDIAFORMAT_KEY_LOOP="loop";
const char *AMEDIAFORMAT_KEY_LOW_LATENCY="low-latency";
const char *AMEDIAFORMAT_KEY_LYRICIST="lyricist";
const char *AMEDIAFORMAT_KEY_MANUFACTURER="manufacturer";
const char *AMEDIAFORMAT_KEY_MAX_BIT_RATE="max-bitrate";
const char *AMEDIAFORMAT_KEY_MAX_FPS_TO_ENCODER="max-fps-to-encoder";
const char *AMEDIAFORMAT_KEY_MAX_HEIGHT="max-height";
const char *AMEDIAFORMAT_KEY_MAX_INPUT_SIZE="max-input-size";
const char *AMEDIAFORMAT_KEY_MAX_PTS_GAP_TO_ENCODER="max-pts-gap-to-encoder";
const char *AMEDIAFORMAT_KEY_MAX_WIDTH="max-width";
const char *AMEDIAFORMAT_KEY_MIME="mime";
const char *AMEDIAFORMAT_KEY_MPEG2_STREAM_HEADER="mpeg2-stream-header";
const char *AMEDIAFORMAT_KEY_MPEG_USER_DATA="mpeg-user-data";
const char *AMEDIAFORMAT_KEY_OPERATING_RATE="operating-rate";
const char *AMEDIAFORMAT_KEY_PCM_BIG_ENDIAN="pcm-big-endian";
const char *AMEDIAFORMAT_KEY_PCM_ENCODING="pcm-encoding";
const char *AMEDIAFORMAT_KEY_PRIORITY="priority";
const char *AMEDIAFORMAT_KEY_PROFILE="profile";
const char *AMEDIAFORMAT_KEY_PSSH="pssh";
const char *AMEDIAFORMAT_KEY_PUSH_BLANK_BUFFERS_ON_STOP="push-blank-buffers-on-shutdown";
const char *AMEDIAFORMAT_KEY_REPEAT_PREVIOUS_FRAME_AFTER="repeat-previous-frame-after";
const char *AMEDIAFORMAT_KEY_ROTATION="rotation-degrees";
const char *AMEDIAFORMAT_KEY_SAMPLE_FILE_OFFSET="sample-file-offset";
const char *AMEDIAFORMAT_KEY_SAMPLE_RATE="sample-rate";
const char *AMEDIAFORMAT_KEY_SAMPLE_TIME_BEFORE_APPEND="sample-time-before-append";
const char *AMEDIAFORMAT_KEY_SAR_HEIGHT="sar-height";
const char *AMEDIAFORMAT_KEY_SAR_WIDTH="sar-width";
const char *AMEDIAFORMAT_KEY_SEI="sei";
const char *AMEDIAFORMAT_KEY_SLICE_HEIGHT="slice-height";
const char *AMEDIAFORMAT_KEY_SLOW_MOTION_MARKERS="slow-motion-markers";
const char *AMEDIAFORMAT_KEY_STRIDE="stride";
const char *AMEDIAFORMAT_KEY_TARGET_TIME="target-time";
const char *AMEDIAFORMAT_KEY_TEMPORAL_LAYERING="ts-schema";
const char *AMEDIAFORMAT_KEY_TEMPORAL_LAYER_COUNT="temporal-layer-count";
const char *AMEDIAFORMAT_KEY_TEMPORAL_LAYER_ID="temporal-layer-id";
const char *AMEDIAFORMAT_KEY_TEXT_FORMAT_DATA="text-format-data";
const char *AMEDIAFORMAT_KEY_THUMBNAIL_CSD_AV1C="thumbnail-csd-av1c";
const char *AMEDIAFORMAT_KEY_THUMBNAIL_CSD_HEVC="thumbnail-csd-hevc";
const char *AMEDIAFORMAT_KEY_THUMBNAIL_HEIGHT="thumbnail-height";
const char *AMEDIAFORMAT_KEY_THUMBNAIL_TIME="thumbnail-time";
const char *AMEDIAFORMAT_KEY_THUMBNAIL_WIDTH="thumbnail-width";
const char *AMEDIAFORMAT_KEY_TILE_HEIGHT="tile-height";
const char *AMEDIAFORMAT_KEY_TILE_WIDTH="tile-width";
const char *AMEDIAFORMAT_KEY_TIME_US="timeUs";
const char *AMEDIAFORMAT_KEY_TITLE="title";
const char *AMEDIAFORMAT_KEY_TRACK_ID="track-id";
const char *AMEDIAFORMAT_KEY_TRACK_INDEX="track-index";
const char *AMEDIAFORMAT_KEY_VALID_SAMPLES="valid-samples";
const char *AMEDIAFORMAT_KEY_WIDTH="width";
const char *AMEDIAFORMAT_KEY_XMP_OFFSET="xmp-offset";
const char *AMEDIAFORMAT_KEY_XMP_SIZE="xmp-size";
const char *AMEDIAFORMAT_KEY_YEAR="year";
static const struct { const char *name,*value; } mf_keys[]={
  {"AMEDIAFORMAT_KEY_AAC_DRC_ATTENUATION_FACTOR","aac-drc-cut-level"},
  {"AMEDIAFORMAT_KEY_AAC_DRC_BOOST_FACTOR","aac-drc-boost-level"},
  {"AMEDIAFORMAT_KEY_AAC_DRC_HEAVY_COMPRESSION","aac-drc-heavy-compression"},
  {"AMEDIAFORMAT_KEY_AAC_DRC_TARGET_REFERENCE_LEVEL","aac-target-ref-level"},
  {"AMEDIAFORMAT_KEY_AAC_ENCODED_TARGET_LEVEL","aac-encoded-target-level"},
  {"AMEDIAFORMAT_KEY_AAC_MAX_OUTPUT_CHANNEL_COUNT","aac-max-output-channel_count"},
  {"AMEDIAFORMAT_KEY_AAC_PROFILE","aac-profile"},
  {"AMEDIAFORMAT_KEY_AAC_SBR_MODE","aac-sbr-mode"},
  {"AMEDIAFORMAT_KEY_ALBUM","album"},
  {"AMEDIAFORMAT_KEY_ALBUMART","albumart"},
  {"AMEDIAFORMAT_KEY_ALBUMARTIST","albumartist"},
  {"AMEDIAFORMAT_KEY_ARTIST","artist"},
  {"AMEDIAFORMAT_KEY_AUDIO_PRESENTATION_INFO","audio-presentation-info"},
  {"AMEDIAFORMAT_KEY_AUDIO_PRESENTATION_PRESENTATION_ID","audio-presentation-presentation-id"},
  {"AMEDIAFORMAT_KEY_AUDIO_PRESENTATION_PROGRAM_ID","audio-presentation-program-id"},
  {"AMEDIAFORMAT_KEY_AUDIO_SESSION_ID","audio-session-id"},
  {"AMEDIAFORMAT_KEY_AUTHOR","author"},
  {"AMEDIAFORMAT_KEY_BITRATE_MODE","bitrate-mode"},
  {"AMEDIAFORMAT_KEY_BITS_PER_SAMPLE","bits-per-sample"},
  {"AMEDIAFORMAT_KEY_BIT_RATE","bitrate"},
  {"AMEDIAFORMAT_KEY_CAPTURE_RATE","capture-rate"},
  {"AMEDIAFORMAT_KEY_CDTRACKNUMBER","cdtracknum"},
  {"AMEDIAFORMAT_KEY_CHANNEL_COUNT","channel-count"},
  {"AMEDIAFORMAT_KEY_CHANNEL_MASK","channel-mask"},
  {"AMEDIAFORMAT_KEY_COLOR_FORMAT","color-format"},
  {"AMEDIAFORMAT_KEY_COLOR_RANGE","color-range"},
  {"AMEDIAFORMAT_KEY_COLOR_STANDARD","color-standard"},
  {"AMEDIAFORMAT_KEY_COLOR_TRANSFER","color-transfer"},
  {"AMEDIAFORMAT_KEY_COMPILATION","compilation"},
  {"AMEDIAFORMAT_KEY_COMPLEXITY","complexity"},
  {"AMEDIAFORMAT_KEY_COMPOSER","composer"},
  {"AMEDIAFORMAT_KEY_CREATE_INPUT_SURFACE_SUSPENDED","create-input-buffers-suspended"},
  {"AMEDIAFORMAT_KEY_CRYPTO_DEFAULT_IV_SIZE","crypto-default-iv-size"},
  {"AMEDIAFORMAT_KEY_CRYPTO_ENCRYPTED_BYTE_BLOCK","crypto-encrypted-byte-block"},
  {"AMEDIAFORMAT_KEY_CRYPTO_ENCRYPTED_SIZES","crypto-encrypted-sizes"},
  {"AMEDIAFORMAT_KEY_CRYPTO_IV","crypto-iv"},
  {"AMEDIAFORMAT_KEY_CRYPTO_KEY","crypto-key"},
  {"AMEDIAFORMAT_KEY_CRYPTO_MODE","crypto-mode"},
  {"AMEDIAFORMAT_KEY_CRYPTO_PLAIN_SIZES","crypto-plain-sizes"},
  {"AMEDIAFORMAT_KEY_CRYPTO_SKIP_BYTE_BLOCK","crypto-skip-byte-block"},
  {"AMEDIAFORMAT_KEY_CSD","csd"},
  {"AMEDIAFORMAT_KEY_CSD_0","csd-0"},
  {"AMEDIAFORMAT_KEY_CSD_1","csd-1"},
  {"AMEDIAFORMAT_KEY_CSD_2","csd-2"},
  {"AMEDIAFORMAT_KEY_CSD_AVC","csd-avc"},
  {"AMEDIAFORMAT_KEY_CSD_HEVC","csd-hevc"},
  {"AMEDIAFORMAT_KEY_D263","d263"},
  {"AMEDIAFORMAT_KEY_DATE","date"},
  {"AMEDIAFORMAT_KEY_DISCNUMBER","discnum"},
  {"AMEDIAFORMAT_KEY_DISPLAY_CROP","crop"},
  {"AMEDIAFORMAT_KEY_DISPLAY_HEIGHT","display-height"},
  {"AMEDIAFORMAT_KEY_DISPLAY_WIDTH","display-width"},
  {"AMEDIAFORMAT_KEY_DURATION","durationUs"},
  {"AMEDIAFORMAT_KEY_ENCODER_DELAY","encoder-delay"},
  {"AMEDIAFORMAT_KEY_ENCODER_PADDING","encoder-padding"},
  {"AMEDIAFORMAT_KEY_ESDS","esds"},
  {"AMEDIAFORMAT_KEY_EXIF_OFFSET","exif-offset"},
  {"AMEDIAFORMAT_KEY_EXIF_SIZE","exif-size"},
  {"AMEDIAFORMAT_KEY_FLAC_COMPRESSION_LEVEL","flac-compression-level"},
  {"AMEDIAFORMAT_KEY_FRAME_COUNT","frame-count"},
  {"AMEDIAFORMAT_KEY_FRAME_RATE","frame-rate"},
  {"AMEDIAFORMAT_KEY_GENRE","genre"},
  {"AMEDIAFORMAT_KEY_GRID_COLUMNS","grid-cols"},
  {"AMEDIAFORMAT_KEY_GRID_ROWS","grid-rows"},
  {"AMEDIAFORMAT_KEY_HAPTIC_CHANNEL_COUNT","haptic-channel-count"},
  {"AMEDIAFORMAT_KEY_HDR10_PLUS_INFO","hdr10-plus-info"},
  {"AMEDIAFORMAT_KEY_HDR_STATIC_INFO","hdr-static-info"},
  {"AMEDIAFORMAT_KEY_HEIGHT","height"},
  {"AMEDIAFORMAT_KEY_ICC_PROFILE","icc-profile"},
  {"AMEDIAFORMAT_KEY_INTRA_REFRESH_PERIOD","intra-refresh-period"},
  {"AMEDIAFORMAT_KEY_IS_ADTS","is-adts"},
  {"AMEDIAFORMAT_KEY_IS_AUTOSELECT","is-autoselect"},
  {"AMEDIAFORMAT_KEY_IS_DEFAULT","is-default"},
  {"AMEDIAFORMAT_KEY_IS_FORCED_SUBTITLE","is-forced-subtitle"},
  {"AMEDIAFORMAT_KEY_IS_SYNC_FRAME","is-sync-frame"},
  {"AMEDIAFORMAT_KEY_I_FRAME_INTERVAL","i-frame-interval"},
  {"AMEDIAFORMAT_KEY_LANGUAGE","language"},
  {"AMEDIAFORMAT_KEY_LAST_SAMPLE_INDEX_IN_CHUNK","last-sample-index-in-chunk"},
  {"AMEDIAFORMAT_KEY_LATENCY","latency"},
  {"AMEDIAFORMAT_KEY_LEVEL","level"},
  {"AMEDIAFORMAT_KEY_LOCATION","location"},
  {"AMEDIAFORMAT_KEY_LOOP","loop"},
  {"AMEDIAFORMAT_KEY_LOW_LATENCY","low-latency"},
  {"AMEDIAFORMAT_KEY_LYRICIST","lyricist"},
  {"AMEDIAFORMAT_KEY_MANUFACTURER","manufacturer"},
  {"AMEDIAFORMAT_KEY_MAX_BIT_RATE","max-bitrate"},
  {"AMEDIAFORMAT_KEY_MAX_FPS_TO_ENCODER","max-fps-to-encoder"},
  {"AMEDIAFORMAT_KEY_MAX_HEIGHT","max-height"},
  {"AMEDIAFORMAT_KEY_MAX_INPUT_SIZE","max-input-size"},
  {"AMEDIAFORMAT_KEY_MAX_PTS_GAP_TO_ENCODER","max-pts-gap-to-encoder"},
  {"AMEDIAFORMAT_KEY_MAX_WIDTH","max-width"},
  {"AMEDIAFORMAT_KEY_MIME","mime"},
  {"AMEDIAFORMAT_KEY_MPEG2_STREAM_HEADER","mpeg2-stream-header"},
  {"AMEDIAFORMAT_KEY_MPEG_USER_DATA","mpeg-user-data"},
  {"AMEDIAFORMAT_KEY_OPERATING_RATE","operating-rate"},
  {"AMEDIAFORMAT_KEY_PCM_BIG_ENDIAN","pcm-big-endian"},
  {"AMEDIAFORMAT_KEY_PCM_ENCODING","pcm-encoding"},
  {"AMEDIAFORMAT_KEY_PRIORITY","priority"},
  {"AMEDIAFORMAT_KEY_PROFILE","profile"},
  {"AMEDIAFORMAT_KEY_PSSH","pssh"},
  {"AMEDIAFORMAT_KEY_PUSH_BLANK_BUFFERS_ON_STOP","push-blank-buffers-on-shutdown"},
  {"AMEDIAFORMAT_KEY_REPEAT_PREVIOUS_FRAME_AFTER","repeat-previous-frame-after"},
  {"AMEDIAFORMAT_KEY_ROTATION","rotation-degrees"},
  {"AMEDIAFORMAT_KEY_SAMPLE_FILE_OFFSET","sample-file-offset"},
  {"AMEDIAFORMAT_KEY_SAMPLE_RATE","sample-rate"},
  {"AMEDIAFORMAT_KEY_SAMPLE_TIME_BEFORE_APPEND","sample-time-before-append"},
  {"AMEDIAFORMAT_KEY_SAR_HEIGHT","sar-height"},
  {"AMEDIAFORMAT_KEY_SAR_WIDTH","sar-width"},
  {"AMEDIAFORMAT_KEY_SEI","sei"},
  {"AMEDIAFORMAT_KEY_SLICE_HEIGHT","slice-height"},
  {"AMEDIAFORMAT_KEY_SLOW_MOTION_MARKERS","slow-motion-markers"},
  {"AMEDIAFORMAT_KEY_STRIDE","stride"},
  {"AMEDIAFORMAT_KEY_TARGET_TIME","target-time"},
  {"AMEDIAFORMAT_KEY_TEMPORAL_LAYERING","ts-schema"},
  {"AMEDIAFORMAT_KEY_TEMPORAL_LAYER_COUNT","temporal-layer-count"},
  {"AMEDIAFORMAT_KEY_TEMPORAL_LAYER_ID","temporal-layer-id"},
  {"AMEDIAFORMAT_KEY_TEXT_FORMAT_DATA","text-format-data"},
  {"AMEDIAFORMAT_KEY_THUMBNAIL_CSD_AV1C","thumbnail-csd-av1c"},
  {"AMEDIAFORMAT_KEY_THUMBNAIL_CSD_HEVC","thumbnail-csd-hevc"},
  {"AMEDIAFORMAT_KEY_THUMBNAIL_HEIGHT","thumbnail-height"},
  {"AMEDIAFORMAT_KEY_THUMBNAIL_TIME","thumbnail-time"},
  {"AMEDIAFORMAT_KEY_THUMBNAIL_WIDTH","thumbnail-width"},
  {"AMEDIAFORMAT_KEY_TILE_HEIGHT","tile-height"},
  {"AMEDIAFORMAT_KEY_TILE_WIDTH","tile-width"},
  {"AMEDIAFORMAT_KEY_TIME_US","timeUs"},
  {"AMEDIAFORMAT_KEY_TITLE","title"},
  {"AMEDIAFORMAT_KEY_TRACK_ID","track-id"},
  {"AMEDIAFORMAT_KEY_TRACK_INDEX","track-index"},
  {"AMEDIAFORMAT_KEY_VALID_SAMPLES","valid-samples"},
  {"AMEDIAFORMAT_KEY_WIDTH","width"},
  {"AMEDIAFORMAT_KEY_XMP_OFFSET","xmp-offset"},
  {"AMEDIAFORMAT_KEY_XMP_SIZE","xmp-size"},
  {"AMEDIAFORMAT_KEY_YEAR","year"},
};
const char *luna_media_format_key(const char *name)
{
  if (!name) return NULL;
  size_t low=0,high=sizeof mf_keys/sizeof mf_keys[0];
  while (low<high) {
    size_t mid=low+(high-low)/2;
    int order=strcmp(name,mf_keys[mid].name);
    if (!order) return mf_keys[mid].value;
    if (order<0) high=mid; else low=mid+1;
  }
  return NULL;
}

/* ---- Encoder state machine ---------------------------------------------- */
enum { OK=0,UNKNOWN=-10000,UNSUPPORTED=-10002,INVALID_OBJECT=-10003,
       INVALID_PARAMETER=-10004,INVALID_OPERATION=-38,CODEC_TRY_AGAIN=-1,FORMAT_CHANGED=-2 };
enum { FREE,DEQUEUED,QUEUED,READY };
enum { SLOTS=4,DECODER_SLOTS=6,CONFIG=2,EOS=4 };
struct codec_buffer {
  void *data;
  uintptr_t address;
  size_t capacity,offset,size;
  int state;
  int64_t pts;
  unsigned flags;
};
struct lmc_codec {
  struct luna_mf_allocator memory;
  struct luna_aac *aac;
  LMC_DECODER(struct lm_codec *decoder;
              struct lm_sink *surface;
              char mime[48];)
  AMediaFormat *format;
  int rate,channels,bitrate,profile;
  size_t input_capacity;
  bool configured,started,eos,draining,drained,changed,config_sent,has_time;
  int error;
  int64_t base_time;
  uint64_t output_samples;
  struct codec_buffer input[DECODER_SLOTS],output[DECODER_SLOTS];
  unsigned pending[SLOTS],head,count,ready[SLOTS],out_head,out_count;
};
static void *host_alloc(void *ctx,size_t size,uintptr_t *address)
{ (void)ctx; void *p=malloc(size); *address=(uintptr_t)p; return p; }
static void host_free(void *ctx,void *p,uintptr_t address)
{ (void)ctx; (void)address; free(p); }
struct lmc_codec *lmc_encoder(const char *mime,const struct luna_mf_allocator *memory)
{
  if (!mime || strcmp(mime,"audio/mp4a-latm") || !luna_aac_available() ||
      (memory && (!memory->allocate || !memory->release))) return NULL;
  struct lmc_codec *c=calloc(1,sizeof *c);
  const struct luna_mf_allocator host={NULL,host_alloc,host_free};
  if (c) c->memory=memory ? *memory : host;
  return c;
}
#ifdef LUNA_MEDIA_CODEC_DECODERS
static const struct { const char *name,*mime; } decoder_names[] = {
  {"c2.lunaria.avc.decoder","video/avc"},
  {"c2.lunaria.hevc.decoder","video/hevc"},
  {"c2.lunaria.vp9.decoder","video/x-vnd.on2.vp9"},
  {"c2.lunaria.aac.decoder","audio/mp4a-latm"},
};
struct lmc_codec *lmc_decoder(const char *mime,const struct luna_mf_allocator *memory)
{
  if (!mime || (memory && (!memory->allocate || !memory->release))) return NULL;
  struct lm_codec *decoder=lm_codec_new(mime);
  if (!decoder) return NULL;
  struct lmc_codec *c=calloc(1,sizeof *c);
  if (!c) { lm_codec_free(decoder); return NULL; }
  const struct luna_mf_allocator host={NULL,host_alloc,host_free};
  c->memory=memory ? *memory : host;
  c->decoder=decoder;
  snprintf(c->mime,sizeof c->mime,"%s",mime);
  return c;
}

struct lmc_codec *lmc_create_by_name(const char *name,const struct luna_mf_allocator *memory)
{
  if (!name) return NULL;
  for (size_t i=0;i<sizeof decoder_names/sizeof *decoder_names;++i)
    if (!strcmp(name,decoder_names[i].name)) return lmc_decoder(decoder_names[i].mime,memory);
  return NULL;
}
#endif

static void release_buffers(struct lmc_codec *c)
{
  for (int i=0;i<DECODER_SLOTS;++i) {
    struct codec_buffer *buffers[]={&c->input[i],&c->output[i]};
    for (unsigned j=0;j<2;++j) {
      struct codec_buffer *b=buffers[j];
      if (b->data) c->memory.release(c->memory.context,b->data,b->address);
      memset(b,0,sizeof *b);
    }
  }
  c->head=c->count=c->out_head=c->out_count=0;
}
void lmc_delete(struct lmc_codec *c)
{
  if (!c) return;
  LMC_DECODER(lm_codec_free(c->decoder); lm_sink_free(c->surface);)
  release_buffers(c); luna_aac_free(c->aac); AMediaFormat_delete(c->format); free(c);
}
#ifdef LUNA_MEDIA_CODEC_DECODERS
int lmc_configure_surface(struct lmc_codec *c,AMediaFormat *format,struct lm_sink *sink,unsigned flags)
{
  if (!c) return INVALID_OBJECT;
  if (!c->decoder) return sink ? UNSUPPORTED : lmc_configure(c,format,flags);
  if (c->configured || c->started) return INVALID_OPERATION;
  const char *mime=NULL;
  if (flags || !format || !AMediaFormat_getString(format,"mime",&mime) ||
      strcasecmp(mime,c->mime) || (sink && !lm_codec_is_video(c->decoder)))
    return INVALID_PARAMETER;
  AMediaFormat *copy=luna_media_format_new(&c->memory);
  if (!copy) return UNKNOWN;
  if (AMediaFormat_copy(copy,format) != OK) { AMediaFormat_delete(copy); return UNKNOWN; }
  void *bytes;
  size_t size;
  if (AMediaFormat_getBuffer(format,"csd-0",&bytes,&size)) lm_codec_add_csd(c->decoder,bytes,size);
  if (AMediaFormat_getBuffer(format,"csd-1",&bytes,&size)) lm_codec_add_csd(c->decoder,bytes,size);
  c->format=copy;
  c->surface=sink;
  lm_sink_ref(sink);
  c->configured=true;
  return OK;
}
#endif

int lmc_configure(struct lmc_codec *c,AMediaFormat *format,unsigned flags)
{
  if (!c) return INVALID_OBJECT;
  if (c->started) return INVALID_OPERATION;
  LMC_DECODER(if (c->decoder) return lmc_configure_surface(c,format,NULL,flags);)
  if (!format || flags!=1) return INVALID_PARAMETER;
  int32_t rate,channels,bitrate,profile=2,encoding=2,capacity=4096;
  const char *mime=NULL;
  if (!AMediaFormat_getString(format,"mime",&mime) || strcmp(mime,"audio/mp4a-latm") ||
      !AMediaFormat_getInt32(format,"sample-rate",&rate) ||
      !AMediaFormat_getInt32(format,"channel-count",&channels) ||
      !AMediaFormat_getInt32(format,"bitrate",&bitrate)) return INVALID_PARAMETER;
  AMediaFormat_getInt32(format,"aac-profile",&profile);
  AMediaFormat_getInt32(format,"pcm-encoding",&encoding);
  AMediaFormat_getInt32(format,"max-input-size",&capacity);
  if (encoding!=2) return UNSUPPORTED;
  if (capacity<=0 || capacity>INT_MAX/2 || channels<1 || channels>2) return INVALID_PARAMETER;
  struct luna_aac *aac=luna_aac_new(rate,channels,bitrate,profile);
  if (!aac) return UNSUPPORTED;
  AMediaFormat *copy=luna_media_format_new(&c->memory);
  if (!copy) { luna_aac_free(aac); return UNKNOWN; }
  AMediaFormat_copy(copy,format);
  size_t size=0;
  const uint8_t *config=luna_aac_config(aac,&size);
  AMediaFormat_setBuffer(copy,"csd-0",config,size);
  AMediaFormat_setInt32(copy,"encoder-delay",(int32_t)luna_aac_delay(aac));
  AMediaFormat_setInt32(copy,"pcm-encoding",2);
  luna_aac_free(c->aac); AMediaFormat_delete(c->format);
  c->aac=aac; c->format=copy; c->rate=rate; c->channels=channels;
  c->bitrate=bitrate; c->profile=profile; c->input_capacity=(size_t)capacity;
  c->configured=true;
  return OK;
}
int lmc_start(struct lmc_codec *c)
{
  if (!c) return INVALID_OBJECT;
  if (!c->configured || c->started) return INVALID_OPERATION;
  LMC_DECODER(if (c->decoder) {
    c->started=lm_codec_start(c->decoder);
    return c->started ? OK : UNKNOWN;
  })
  if (!c->aac) c->aac=luna_aac_new(c->rate,c->channels,c->bitrate,c->profile);
  if (!c->aac) return UNKNOWN;
  for (int i=0;i<SLOTS;++i) {
    struct codec_buffer *buffers[]={&c->input[i],&c->output[i]};
    for (unsigned j=0;j<2;++j) {
      struct codec_buffer *b=buffers[j];
      b->capacity=j ? luna_aac_max_output(c->aac) : c->input_capacity;
      b->data=c->memory.allocate(c->memory.context,b->capacity,&b->address);
      if (!b->data) { release_buffers(c); return UNKNOWN; }
    }
  }
  c->started=true; c->changed=true; c->config_sent=false;
  c->eos=c->draining=c->drained=c->has_time=false;
  c->error=0; c->output_samples=0;
  return OK;
}
int lmc_stop(struct lmc_codec *c)
{
  if (!c) return INVALID_OBJECT;
  if (!c->started) return INVALID_OPERATION;
  LMC_DECODER(if (c->decoder) {
    struct lm_codec *replacement=lm_codec_new(c->mime);
    if (!replacement) return UNKNOWN;
    lm_codec_free(c->decoder);
    c->decoder=replacement;
    lm_sink_free(c->surface);
    c->surface=NULL;
    AMediaFormat_delete(c->format);
    c->format=NULL;
    release_buffers(c);
    c->started=c->configured=c->eos=false;
    return OK;
  })
  release_buffers(c); luna_aac_free(c->aac); c->aac=NULL;
  c->started=false; c->configured=false;
  return OK;
}
/* Android does not define encoder flush support. Reject without losing data. */
int lmc_flush(struct lmc_codec *c)
{
  if (!c) return INVALID_OBJECT;
  LMC_DECODER(if (c->decoder && c->started) {
    lm_codec_flush(c->decoder);
    release_buffers(c);
    c->eos=false;
    return OK;
  })
  return INVALID_OPERATION;
}
static void ready(struct lmc_codec *c,unsigned index,size_t size,int64_t pts,unsigned flags)
{
  struct codec_buffer *out=&c->output[index];
  out->size=size; out->offset=0; out->pts=pts; out->flags=flags; out->state=READY;
  c->ready[(c->out_head+c->out_count)%SLOTS]=index; ++c->out_count;
}
static void pump(struct lmc_codec *c)
{
  while (!c->error && !c->drained) {
    unsigned idx=0;
    while (idx<SLOTS && c->output[idx].state!=FREE) ++idx;
    if (idx==SLOTS) return;
    struct codec_buffer *out=&c->output[idx];
    if (!c->config_sent) {
      size_t size=0; const uint8_t *config=luna_aac_config(c->aac,&size);
      if (size>out->capacity) { c->error=UNKNOWN; return; }
      memcpy(out->data,config,size); ready(c,idx,size,0,CONFIG); c->config_sent=true;
      continue;
    }
    if (!c->count && !c->draining) return;
    struct codec_buffer *in=c->count ? &c->input[c->pending[c->head]] : NULL;
    if (in && !c->has_time) { c->base_time=in->pts; c->has_time=true; }
    int samples=in ? (int)(in->size/sizeof(int16_t)) : -1,used=0;
    size_t written=0;
    if (in && !samples) {
      if (in->flags&EOS) c->draining=true;
      in->state=FREE; c->head=(c->head+1)%SLOTS; --c->count;
      continue;
    }
    int result=luna_aac_encode(c->aac,in ? (const int16_t *)((const uint8_t *)in->data+in->offset) : NULL,
                              samples,out->data,out->capacity,&used,&written);
    if (result<0 || (!result && !used && !written && in)) { c->error=UNKNOWN; return; }
    if (in) {
      in->offset+=(size_t)used*sizeof(int16_t); in->size-=(size_t)used*sizeof(int16_t);
      if (!in->size) {
        if (in->flags&EOS) c->draining=true;
        in->state=FREE; c->head=(c->head+1)%SLOTS; --c->count;
      }
    }
    int64_t pts=c->base_time+(int64_t)(c->output_samples*1000000u/(unsigned)c->rate);
    if (written) {
      ready(c,idx,written,pts,0);
      c->output_samples+=luna_aac_frame_samples(c->aac);
    }
    if (result==1) { ready(c,idx,0,pts,EOS); c->drained=true; }
  }
}
int lmc_dequeue_input(struct lmc_codec *c)
{
  if (!c) return INVALID_OBJECT;
  if (!c->started) return INVALID_OPERATION;
  LMC_DECODER(if (c->decoder) {
    int error=lm_codec_error(c->decoder);
    if (error) return error;
    if (c->eos) return CODEC_TRY_AGAIN;
    int index=lm_codec_dequeue_input(c->decoder);
    if (index>=0) c->input[index].state=DEQUEUED;
    return index;
  })
  pump(c);
  if (c->error) return c->error;
  if (!c->eos) for (int i=0;i<SLOTS;++i) if (c->input[i].state==FREE) {
    c->input[i].state=DEQUEUED; return i;
  }
  return CODEC_TRY_AGAIN;
}
bool lmc_input_ready(struct lmc_codec *c)
{
  if (!c || !c->started) return true;
  LMC_DECODER(if (c->decoder) return !c->eos && lm_codec_dequeue_ready(c->decoder,false);)
  pump(c);
  if (c->error) return true;
  if (!c->eos) for (int i=0;i<SLOTS;++i) if (c->input[i].state==FREE) return true;
  return false;
}
bool lmc_output_ready(struct lmc_codec *c)
{
  if (!c || !c->started) return true;
  LMC_DECODER(if (c->decoder) return lm_codec_dequeue_ready(c->decoder,true);)
  pump(c);
  return c->error || c->changed || c->out_count;
}
void *lmc_input(struct lmc_codec *c,size_t idx,size_t *size,uintptr_t *address)
{
  if (size) *size=0;
  if (address) *address=0;
  LMC_DECODER(if (c && c->decoder) {
    if (!c->started || idx>=DECODER_SLOTS || c->input[idx].state!=DEQUEUED) return NULL;
    struct codec_buffer *b=&c->input[idx];
    if (!b->data) {
      size_t capacity=0;
      if (!lm_codec_input_buffer(c->decoder,(int)idx,&capacity)) return NULL;
      b->data=c->memory.allocate(c->memory.context,capacity,&b->address);
      if (!b->data) return NULL;
      b->capacity=capacity;
    }
    if (size) *size=b->capacity;
    if (address) *address=b->address;
    return b->data;
  })
  if (!c || !c->started || idx>=SLOTS || c->input[idx].state!=DEQUEUED) return NULL;
  if (size) *size=c->input[idx].capacity;
  if (address) *address=c->input[idx].address;
  return c->input[idx].data;
}
int lmc_queue_input(struct lmc_codec *c,size_t idx,size_t offset,size_t bytes,int64_t pts,unsigned flags)
{
  if (!c) return INVALID_OBJECT;
  if (!c->started || c->eos) return INVALID_OPERATION;
  LMC_DECODER(if (c->decoder) {
    if (idx>=DECODER_SLOTS || c->input[idx].state!=DEQUEUED || flags&~(unsigned)(EOS|CONFIG|1) ||
        offset>c->input[idx].capacity || bytes>c->input[idx].capacity-offset)
      return INVALID_PARAMETER;
    if (bytes) {
      uint8_t *dst=lm_codec_input_buffer(c->decoder,(int)idx,NULL);
      if (!dst || !c->input[idx].data) return INVALID_PARAMETER;
      memcpy(dst,(const uint8_t *)c->input[idx].data+offset,bytes);
    }
    if (!lm_codec_queue_input(c->decoder,(int)idx,0,(int)bytes,pts,(int)flags)) return UNKNOWN;
    c->input[idx].state=FREE;
    c->eos=(flags&EOS)!=0;
    return OK;
  })
  if (idx>=SLOTS || c->input[idx].state!=DEQUEUED || flags&~(unsigned)(EOS|CONFIG) ||
      offset>c->input[idx].capacity || bytes>c->input[idx].capacity-offset ||
      offset%sizeof(int16_t) || bytes%(sizeof(int16_t)*(unsigned)c->channels)) return INVALID_PARAMETER;
  struct codec_buffer *in=&c->input[idx];
  in->offset=offset; in->size=bytes; in->pts=pts; in->flags=flags; in->state=QUEUED;
  c->pending[(c->head+c->count)%SLOTS]=(unsigned)idx; ++c->count;
  if (flags&EOS) c->eos=true;
  pump(c);
  return c->error;
}
int lmc_dequeue_output(struct lmc_codec *c,struct lmc_buffer_info *info)
{
  if (!c) return INVALID_OBJECT;
  if (!c->started) return INVALID_OPERATION;
  if (!info) return INVALID_PARAMETER;
  LMC_DECODER(if (c->decoder) {
    int error=lm_codec_error(c->decoder);
    if (error) return error;
    int size=0,flags=0;
    int slot=lm_codec_dequeue_output(c->decoder,&info->time_us,&size,&flags);
    if (slot>=0) {
      c->output[slot].state=DEQUEUED;
      c->output[slot].size=0;
      info->offset=0;
      info->size=size;
      info->flags=(uint32_t)flags;
    }
    return slot;
  })
  pump(c);
  if (c->error) return c->error;
  if (c->changed) { c->changed=false; return FORMAT_CHANGED; }
  if (!c->out_count) return CODEC_TRY_AGAIN;
  unsigned idx=c->ready[c->out_head]; c->out_head=(c->out_head+1)%SLOTS; --c->out_count;
  struct codec_buffer *out=&c->output[idx]; out->state=DEQUEUED;
  info->offset=0; info->size=(int32_t)out->size; info->time_us=out->pts; info->flags=out->flags;
  return (int)idx;
}
void *lmc_output(struct lmc_codec *c,size_t idx,size_t *size,uintptr_t *address)
{
  if (size) *size=0;
  if (address) *address=0;
  LMC_DECODER(if (c && c->decoder) {
    if (!c->started || c->surface || idx>=DECODER_SLOTS || c->output[idx].state!=DEQUEUED) return NULL;
    struct codec_buffer *b=&c->output[idx];
    size_t length=0;
    const uint8_t *bytes=lm_codec_output_buffer(c->decoder,(int)idx,&length);
    if (!bytes && length) return NULL;
    if (!b->data || b->capacity<length) {
      uintptr_t addr=0;
      void *data=c->memory.allocate(c->memory.context,length ? length : 1,&addr);
      if (!data) return NULL;
      if (b->data) c->memory.release(c->memory.context,b->data,b->address);
      b->data=data;
      b->address=addr;
      b->capacity=length;
    }
    if (!b->size && length) memcpy(b->data,bytes,length);
    b->size=length;
    if (size) *size=length;
    if (address) *address=b->address;
    return b->data;
  })
  if (!c || !c->started || idx>=SLOTS || c->output[idx].state!=DEQUEUED) return NULL;
  if (size) *size=c->output[idx].size;
  if (address) *address=c->output[idx].address;
  return c->output[idx].data;
}
int lmc_release_output(struct lmc_codec *c,size_t idx,bool render)
{
  if (!c) return INVALID_OBJECT;
  if (!c->started) return INVALID_OPERATION;
  LMC_DECODER(if (c->decoder) {
    if (idx>=DECODER_SLOTS || c->output[idx].state!=DEQUEUED) return INVALID_PARAMETER;
    lm_codec_release_output(c->decoder,(int)idx,render,c->surface);
    c->output[idx].state=FREE;
    return OK;
  })
  if (idx>=SLOTS || c->output[idx].state!=DEQUEUED || render) return INVALID_PARAMETER;
  c->output[idx].state=FREE; pump(c);
  return OK;
}
#ifdef LUNA_MEDIA_CODEC_DECODERS
int lmc_release_output_at(struct lmc_codec *c,size_t idx,int64_t timestamp_ns)
{
  if (!c) return INVALID_OBJECT;
  if (!c->started || !c->decoder) return INVALID_OPERATION;
  if (idx>=DECODER_SLOTS || c->output[idx].state!=DEQUEUED) return INVALID_PARAMETER;
  lm_codec_release_output_at(c->decoder,(int)idx,c->surface,timestamp_ns);
  c->output[idx].state=FREE;
  return OK;
}
#endif

bool lmc_is_started(const struct lmc_codec *c) { return c && c->started; }
const char *lmc_name(const struct lmc_codec *c)
{
  LMC_DECODER(if (c->decoder) {
    for (size_t i=0;i<sizeof decoder_names/sizeof *decoder_names;++i)
      if (!strcasecmp(c->mime,decoder_names[i].mime)) return decoder_names[i].name;
    return "c2.lunaria.decoder";
  })
  (void)c;
  return "c2.lunaria.aac.encoder";
}
AMediaFormat *lmc_input_format(struct lmc_codec *c)
{
  if (!c || !c->configured) return NULL;
  AMediaFormat *copy=luna_media_format_new(&c->memory);
  if (copy) AMediaFormat_copy(copy,c->format);
  return copy;
}
AMediaFormat *lmc_output_format(struct lmc_codec *c)
{
  if (!c || !c->started) return NULL;
  AMediaFormat *copy=luna_media_format_new(&c->memory);
  if (copy) AMediaFormat_copy(copy,c->format);
  LMC_DECODER(if (copy && c->decoder) {
    int w=0,h=0;
    lm_codec_output_size(c->decoder,&w,&h);
    if (lm_codec_is_video(c->decoder)) {
      if (w>0 && h>0) {
        int standard,range;
        lm_codec_output_color(c->decoder,&standard,&range);
        AMediaFormat_setInt32(copy,"width",w);
        AMediaFormat_setInt32(copy,"height",h);
        AMediaFormat_setInt32(copy,"stride",w);
        AMediaFormat_setInt32(copy,"slice-height",h);
        /* The visible rectangle, inclusive, as a device reports it; a client
         * (Unity's video player) derives its texture scale from it. */
        AMediaFormat_setInt32(copy,"crop-left",0);
        AMediaFormat_setInt32(copy,"crop-top",0);
        AMediaFormat_setInt32(copy,"crop-right",w-1);
        AMediaFormat_setInt32(copy,"crop-bottom",h-1);
        AMediaFormat_setInt32(copy,"color-standard",standard);
        AMediaFormat_setInt32(copy,"color-range",range);
        AMediaFormat_setInt32(copy,"color-format",19);
      }
    } else {
      int rate=0,channels=0;
      lm_codec_audio_format(c->decoder,&rate,&channels);
      AMediaFormat_setString(copy,"mime","audio/raw");
      if (rate) AMediaFormat_setInt32(copy,"sample-rate",rate);
      if (channels) AMediaFormat_setInt32(copy,"channel-count",channels);
      AMediaFormat_setInt32(copy,"pcm-encoding",2);
    }
  })
  return copy;
}

#undef LMC_DECODER
#endif /* LUNA_MEDIA_CODEC_IMPLEMENTED */
#endif /* LUNA_MEDIA_CODEC_IMPLEMENTATION */

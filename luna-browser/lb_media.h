/* Copyright © 2026 Project Lunaria. SPDX-License-Identifier: MPL-2.0 */
/*
 * Media playback for luna-browser: what <video>, <audio> and MediaSource need,
 * on the decoders of cats-codec (../src/thirdparty/cats_*.h, through
 * ../src/luna_media_codec.h).  No FFmpeg, no system codec.
 *
 *   containers  MP4 / fragmented MP4, WebM, MP3, ADTS
 *   video       H.264, HEVC, VP9, MPEG-4 part 2
 *   audio       AAC, MP3, Opus (CELT and SILK; not the hybrid mode)
 *
 * A player has up to three threads: one reads the file, one decodes pictures,
 * one decodes sound.  A source made by scripts (MediaSource) has no reader: its
 * bytes come through lbm_append().  Both kinds fill the same sample lists.
 * All times are microseconds inside and seconds in the interface.
 *
 * Every includer sees the declarations; the object built with
 * LB_MEDIA_IMPLEMENTATION holds the code.
 */
#ifndef LB_MEDIA_H
#define LB_MEDIA_H
#include <stddef.h>
#include <stdint.h>

struct lbm_host {
  /* Reads up to `count` bytes at `from`.  The bytes are malloc'd; *at is where
   * they start (0 when the server ignored the range), *total the size of the
   * file or -1.  Returns the HTTP status, 0 when there was no answer. */
  int (*fetch)(const char *url, int64_t from, int64_t count, unsigned char **data, size_t *len,
               int64_t *at, int64_t *total);
  void (*wake)(void);                      /* from any thread: call lbm_tick() soon */
};

struct lbm_state {
  int ready;                               /* HTMLMediaElement.readyState */
  int error;                               /* MediaError.code */
  int ended, seeking, stalled, playing, idle;
  int width, height, has_video, has_audio;
  unsigned frames, dropped;                /* pictures shown, pictures skipped */
  double time, duration;                   /* duration: -1 unknown */
};

struct lbm;
void lbm_init(const struct lbm_host *host);
void lbm_allow_sound(int on);              /* nothing is heard until this was called with 1 */
struct lbm *lbm_open(const char *url);     /* NULL: a MediaSource */
void lbm_close(struct lbm *);
void lbm_play(struct lbm *, int on);
void lbm_seek(struct lbm *, double t);
void lbm_set(struct lbm *, double rate, double volume);
/* Moves on to the picture that is due.  Returns the milliseconds until the
 * next one is, -1 when nothing will change by itself. */
double lbm_tick(struct lbm *, struct lbm_state *);
double lbm_time(struct lbm *);
/* The picture to show (RGBA, rows bottom-up) when it is a new one, else NULL.
 * It stays valid until the next lbm_tick(). */
const unsigned char *lbm_frame(struct lbm *, int *w, int *h);
const unsigned char *lbm_shown(struct lbm *, int *w, int *h);      /* the last one again, NULL: none yet */
/* 0 no, 1 maybe, 2 probably.  mse: for MediaSource, where a wrong yes cannot be corrected later. */
int lbm_supports(const char *mime, int mse);
/* Buffered [start, end] pairs of a source buffer (-1: of the player); returns the number of pairs. */
int lbm_buffered(struct lbm *, int sb, double *pairs, int max);
int lbm_sb_add(struct lbm *, const char *mime);
void lbm_sb_drop(struct lbm *, int sb);
struct lbm_append { double offset, from, to; int sequence; };
int lbm_append(struct lbm *, int sb, const unsigned char *data, size_t n, const struct lbm_append *);
void lbm_sb_reset(struct lbm *, int sb);
void lbm_sb_remove(struct lbm *, int sb, double from, double to);
size_t lbm_sb_bytes(struct lbm *, int sb);
void lbm_set_duration(struct lbm *, double d);
void lbm_end_of_stream(struct lbm *, int on);

#endif /* LB_MEDIA_H */

#ifdef LB_MEDIA_IMPLEMENTATION
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <pthread.h>
#include <time.h>
#include <unistd.h>
#define LUNA_CATS_IMPLEMENTATION
#include "../src/luna_media_codec.h"
#include "../src/thirdparty/cats_mpeg_audio.h"
#include "../src/thirdparty/cats_opus.h"

#define SEC 1000000LL
#define NEVER INT64_MIN

static struct lbm_host g_host;
static int g_sound;

static double mono_us(void)
{
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (double)ts.tv_sec * 1e6 + (double)ts.tv_nsec / 1e3;
}

/* Room for one more element in a growing array. */
static int grow(void **p, size_t *cap, size_t need, size_t size)
{
  if (need <= *cap) return 1;
  size_t c = *cap ? *cap : 64;
  while (c < need) c *= 2;
  void *q = realloc(*p, c * size);
  if (!q) return 0;
  *p = q;
  *cap = c;
  return 1;
}

/* ---- streams ---- */
enum codec { C_NONE, C_AVC, C_HEVC, C_VP9, C_MPEG4, C_AAC, C_OPUS, C_MP3 };
enum { VIDEO, AUDIO };

/* What a decoder must know; kept until the player is closed. */
struct config {
  struct config *next;
  enum codec codec;
  int w, h, nal;                 /* nal: bytes of a NAL length prefix */
  unsigned rate, ch;
  uint8_t *data;                 /* parameter sets as Annex B, AudioSpecificConfig, OpusHead */
  size_t n;
};

struct sample {
  int64_t pts, dts, dur;
  uint64_t off;                  /* in the file, when data is NULL */
  uint32_t size;
  int key;
  uint8_t *data;
  struct config *cfg;
};

/* In decoding order. */
struct track {
  struct sample *s;
  size_t n, cap, bytes;
};

static int kind_of(enum codec c) { return c >= C_AAC ? AUDIO : VIDEO; }

static size_t track_at(const struct track *t, int64_t dts)   /* the first sample later than dts */
{
  size_t lo = 0, hi = t->n;
  while (lo < hi) {
    const size_t mid = (lo + hi) / 2;
    if (t->s[mid].dts <= dts) lo = mid + 1;
    else hi = mid;
  }
  return lo;
}

static void track_erase(struct track *t, size_t a, size_t b)
{
  if (a >= b) return;
  for (size_t i = a; i < b; ++i) {
    if (t->s[i].data) t->bytes -= t->s[i].size;
    free(t->s[i].data);
  }
  memmove(t->s + a, t->s + b, (t->n - b) * sizeof *t->s);
  t->n -= b - a;
}

static int track_joined(const struct sample *a, const struct sample *b)
{
  const int64_t slack = a->dur > 60000 ? a->dur * 2 : 120000;
  return b->dts <= a->dts + a->dur + slack;
}

/* ---- parsers ---- */
static uint32_t be16(const uint8_t *p) { return (uint32_t)p[0] << 8 | p[1]; }
static uint32_t be24(const uint8_t *p) { return (uint32_t)p[0] << 16 | (uint32_t)p[1] << 8 | p[2]; }
static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | be24(p + 1); }
static uint64_t be64(const uint8_t *p) { return (uint64_t)be32(p) << 32 | be32(p + 4); }
#define TAG(a, b, c, d) ((uint32_t)(a) << 24 | (uint32_t)(b) << 16 | (uint32_t)(c) << 8 | (uint32_t)(d))

struct span { const uint8_t *p; size_t n; };

/* The next box of `s`; its contents go to *body. */
static int box_next(struct span *s, uint32_t *type, struct span *body)
{
  if (s->n < 8) return 0;
  uint64_t size = be32(s->p), head = 8;
  *type = be32(s->p + 4);
  if (size == 1) {
    if (s->n < 16) return 0;
    size = be64(s->p + 8);
    head = 16;
  } else if (!size) size = s->n;
  if (size < head || size > s->n) return 0;
  *body = (struct span) { s->p + head, (size_t)(size - head) };
  s->p += size;
  s->n -= (size_t)size;
  return 1;
}

static struct span box_find(struct span s, uint32_t want)
{
  uint32_t type;
  struct span body;
  while (box_next(&s, &type, &body)) if (type == want) return body;
  return (struct span) { NULL, 0 };
}

struct mp4_track {
  uint32_t id, scale;
  int64_t shift;                 /* ticks from the edit list, added to every time */
  struct config *cfg;            /* NULL: not one we play */
  uint32_t dur, size, flags;     /* trex */
};

struct webm_track {
  uint64_t num;
  int64_t dur;
  struct config *cfg;
  int stripped;
  int64_t delay;                 /* CodecDelay */
};

struct index_entry { int64_t t; uint64_t off; };

/* A parser that is given the bytes of a stream as they come. */
struct parser {
  enum { P_NEW, P_MP4, P_WEBM, P_MP3, P_ADTS, P_BAD } kind;
  uint8_t *b;
  size_t n, cap;
  uint64_t at, skip;             /* stream position of b[0]; bytes to pass over */
  int have_init;
  struct mp4_track mt[8];
  int nmt;
  struct sample *pend;           /* of the moof in front of the current mdat */
  size_t npend, pcap, ipend;
  uint64_t mdat_end;
  struct webm_track wt[8];
  int nwt;
  uint64_t tscale, body;         /* ns per tick; where the Segment's contents start */
  int64_t cluster;
  int64_t dur;                   /* of the whole, 0 unknown */
  struct index_entry *index;
  size_t nindex, icap;
  int64_t aclock;                /* MP3 and ADTS have no times */
  struct config *acfg;
  uint64_t end;                  /* size of the file, for the length of an MP3 */
  struct sample *out[2];         /* what the last call found */
  size_t nout[2], ocap[2];
};

/* ---- the player ---- */
#define CHUNK (256u * 1024u)
#define FRAMES 6
#define RING 32768u              /* frames of 48 kHz stereo */
#define RATE 48000.0
enum { SB_MAX = 8 };

struct picture { int w, h; size_t cap; uint8_t *rgba; int64_t pts, dur; unsigned serial; };

struct source_buffer {
  int used, kind[2];             /* which of the two tracks it feeds */
  struct parser parser;
  int64_t group_end;
  int fresh;                     /* sequence mode: the next sample starts a group */
};

struct lbm {
  pthread_mutex_t lock;
  pthread_cond_t cond;
  int refs, quit;
  char *url;                     /* NULL: MediaSource */
  struct config *configs;
  struct track track[2];
  int eos;                       /* no more samples will come */
  int64_t duration;
  int error, meta;

  /* the file */
  uint8_t **chunk;
  size_t nchunk, cached;
  uint8_t *whole;                /* the server sent all of it */
  int64_t total;
  int streaming;                 /* parsed as it comes, not from a sample table */
  struct parser parser;
  uint64_t feed;
  int64_t want[2];               /* what the decoders wait for */
  int started;                   /* was played: read ahead further */

  struct source_buffer sb[SB_MAX];

  /* clock */
  int playing, stalled, ended, seeking;
  int64_t base;                  /* media time at base_at */
  double base_at, rate, volume;
  unsigned serial;               /* of the last seek */
  int64_t target;

  /* pictures */
  struct picture frame[FRAMES + 1], shown;
  int nframes, vdone, vstarve, fresh, vhave;
  unsigned frames, dropped;
  int64_t vcur;                  /* dts of the sample sent last */

  /* sound; the ring has its own lock because the device waits for it */
  pthread_mutex_t alock;
  float *ring;
  size_t rhead, rused;
  int64_t rend;                  /* media time behind the last frame in the ring */
  int align, audible, adone, alate;
  double heard_at;               /* media time leaving the loudspeaker, at heard_when */
  double heard_when;
  double aclock_base, aclock_at, aclock_rate;   /* a copy of the clock */
  unsigned aserial;
  int64_t acur, atarget;
  struct lbm *mix_next;
  int mixing;
  double checked;
  int64_t ahead;
};

static struct config *config_new(struct lbm *p, enum codec codec)
{
  struct config *c = calloc(1, sizeof *c);
  if (!c) return NULL;
  c->codec = codec;
  c->next = p->configs;
  p->configs = c;
  return c;
}

static void config_put(struct config *c, const void *data, size_t n)
{
  uint8_t *q = realloc(c->data, c->n + n + 1);
  if (!q) return;
  memcpy(q + c->n, data, n);
  c->data = q;
  c->n += n;
}

static void config_nal(struct config *c, const uint8_t *nal, size_t n)
{
  config_put(c, "\0\0\0\1", 4);
  config_put(c, nal, n);
}

static int config_avc(struct config *c, struct span s)
{
  if (s.n < 7) return 0;
  c->nal = (s.p[4] & 3) + 1;
  size_t at = 6;
  int count = s.p[5] & 31;
  for (int pass = 0; pass < 2; ++pass) {
    for (int i = 0; i < count; ++i) {
      if (at + 2 > s.n) return 0;
      const size_t n = be16(s.p + at);
      at += 2;
      if (n > s.n - at) return 0;
      config_nal(c, s.p + at, n);
      at += n;
    }
    if (!pass) {
      if (at >= s.n) return 0;
      count = s.p[at++];
    }
  }
  return 1;
}

static int config_hevc(struct config *c, struct span s)
{
  if (s.n < 23) return 0;
  c->nal = (s.p[21] & 3) + 1;
  size_t at = 23;
  for (int a = 0; a < s.p[22]; ++a) {
    if (at + 3 > s.n) return 0;
    const int count = (int)be16(s.p + at + 1);
    at += 3;
    for (int i = 0; i < count; ++i) {
      if (at + 2 > s.n) return 0;
      const size_t n = be16(s.p + at);
      at += 2;
      if (n > s.n - at) return 0;
      config_nal(c, s.p + at, n);
      at += n;
    }
  }
  return 1;
}

/* One descriptor of an esds box: tag, contents. */
static int esds_next(struct span *s, int *tag, struct span *body)
{
  if (s->n < 2) return 0;
  *tag = s->p[0];
  size_t at = 1, n = 0;
  for (int i = 0; i < 4 && at < s->n; ++i) {
    const uint8_t v = s->p[at++];
    n = n << 7 | (v & 127);
    if (!(v & 128)) break;
  }
  if (n > s->n - at) n = s->n - at;
  *body = (struct span) { s->p + at, n };
  s->p += at + n;
  s->n -= at + n;
  return 1;
}

static struct config *config_esds(struct lbm *p, struct span s)
{
  if (s.n < 4) return NULL;
  s.p += 4;
  s.n -= 4;
  int tag;
  struct span es, dec, info;
  if (!esds_next(&s, &tag, &es) || tag != 3 || es.n < 3) return NULL;
  const int flags = es.p[2];
  size_t skip = 3 + (flags & 128 ? 2 : 0) + (flags & 32 ? 2 : 0);
  if (flags & 64 && skip < es.n) skip += 1 + (size_t)es.p[skip];
  if (skip > es.n) return NULL;
  es.p += skip;
  es.n -= skip;
  if (!esds_next(&es, &tag, &dec) || tag != 4 || dec.n < 13) return NULL;
  const int object = dec.p[0];
  dec.p += 13;
  dec.n -= 13;
  if (object == 0x6b || object == 0x69) return config_new(p, C_MP3);
  const enum codec codec = object == 0x20 ? C_MPEG4 : object == 0x40 || object == 0x66 || object == 0x67 || object == 0x68 ? C_AAC : C_NONE;
  if (!codec || !esds_next(&dec, &tag, &info) || tag != 5) return NULL;
  struct config *c = config_new(p, codec);
  if (c) config_put(c, info.p, info.n);
  return c;
}

static struct config *mp4_stsd(struct lbm *p, struct span s)
{
  if (s.n < 8) return NULL;
  s.p += 8;
  s.n -= 8;
  uint32_t type;
  struct span e;
  if (!box_next(&s, &type, &e)) return NULL;
  struct config *c = NULL;
  switch (type) {
  case TAG('a', 'v', 'c', '1'): case TAG('a', 'v', 'c', '3'):
  case TAG('h', 'v', 'c', '1'): case TAG('h', 'e', 'v', '1'):
  case TAG('v', 'p', '0', '9'): case TAG('m', 'p', '4', 'v'): {
    if (e.n < 78) return NULL;
    const struct span sub = { e.p + 78, e.n - 78 };
    if (type == TAG('v', 'p', '0', '9')) c = config_new(p, C_VP9);
    else if (type == TAG('m', 'p', '4', 'v')) c = config_esds(p, box_find(sub, TAG('e', 's', 'd', 's')));
    else {
      const int hevc = type == TAG('h', 'v', 'c', '1') || type == TAG('h', 'e', 'v', '1');
      c = config_new(p, hevc ? C_HEVC : C_AVC);
      if (c && !(hevc ? config_hevc(c, box_find(sub, TAG('h', 'v', 'c', 'C')))
                      : config_avc(c, box_find(sub, TAG('a', 'v', 'c', 'C'))))) return NULL;
    }
    if (!c || kind_of(c->codec) != VIDEO) return NULL;
    c->w = (int)be16(e.p + 24);
    c->h = (int)be16(e.p + 26);
    return c;
  }
  case TAG('m', 'p', '4', 'a'): case TAG('O', 'p', 'u', 's'): case TAG('.', 'm', 'p', '3'): {
    if (e.n < 28) return NULL;
    const unsigned version = be16(e.p + 8);
    const size_t head = version == 1 ? 44 : version == 2 ? 64 : 28;
    if (e.n < head) return NULL;
    struct span sub = { e.p + head, e.n - head };
    if (type == TAG('.', 'm', 'p', '3')) c = config_new(p, C_MP3);
    else if (type == TAG('O', 'p', 'u', 's')) {
      const struct span d = box_find(sub, TAG('d', 'O', 'p', 's'));
      if (d.n < 11 || d.p[10] || !(c = config_new(p, C_OPUS))) return NULL;
      const uint8_t h[19] = { 'O', 'p', 'u', 's', 'H', 'e', 'a', 'd', 1, d.p[1], d.p[3], d.p[2],
                              d.p[7], d.p[6], d.p[5], d.p[4], d.p[9], d.p[8], 0 };
      config_put(c, h, sizeof h);
    } else {
      struct span d = box_find(sub, TAG('e', 's', 'd', 's'));
      if (!d.p) d = box_find(box_find(sub, TAG('w', 'a', 'v', 'e')), TAG('e', 's', 'd', 's'));
      c = config_esds(p, d);
    }
    if (!c || kind_of(c->codec) != AUDIO) return NULL;
    c->ch = be16(e.p + 16);
    c->rate = be16(e.p + 24);
    return c;
  }
  default:
    return NULL;
  }
}

static int64_t ticks(int64_t t, uint32_t scale)
{
  return scale ? t / scale * SEC + t % scale * SEC / scale : 0;
}

static int emit(struct parser *q, int kind, struct sample s)
{
  if (!grow((void **)&q->out[kind], &q->ocap[kind], q->nout[kind] + 1, sizeof s)) {
    free(s.data);
    return 0;
  }
  q->out[kind][q->nout[kind]++] = s;
  return 1;
}

/* The sample table of a plain MP4. */
static void mp4_table(struct parser *q, const struct mp4_track *t, struct span stbl)
{
  const struct span stts = box_find(stbl, TAG('s', 't', 't', 's')), ctts = box_find(stbl, TAG('c', 't', 't', 's')),
                    stsc = box_find(stbl, TAG('s', 't', 's', 'c')), stss = box_find(stbl, TAG('s', 't', 's', 's')),
                    stsz = box_find(stbl, TAG('s', 't', 's', 'z')), stco = box_find(stbl, TAG('s', 't', 'c', 'o')),
                    co64 = box_find(stbl, TAG('c', 'o', '6', '4'));
  if (stts.n < 8 || stsc.n < 8 || stsz.n < 12) return;
  const struct span co = co64.p ? co64 : stco;
  const size_t wide = co64.p ? 8 : 4;
  if (co.n < 8) return;
#define ENTRIES(s, size) ((s).n < 8 ? 0 : (size_t)be32((s).p + 4) < ((s).n - 8) / (size) ? (size_t)be32((s).p + 4) : ((s).n - 8) / (size))
  const size_t nstts = ENTRIES(stts, 8), nctts = ENTRIES(ctts, 8), nstsc = ENTRIES(stsc, 12),
               nstss = ENTRIES(stss, 4), nco = ENTRIES(co, wide);
  const uint32_t fixed = be32(stsz.p + 4);
  size_t count = be32(stsz.p + 8);
  if (!fixed && count > (stsz.n - 12) / 4) count = (stsz.n - 12) / 4;
  if (count > 8000000) return;
  size_t i = 0, a = 0, c = 0, k = 0, m = 0;
  uint32_t aleft = nstts ? be32(stts.p + 8) : 0, cleft = nctts ? be32(ctts.p + 8) : 0;
  int64_t dts = t->shift;
  for (size_t chunk = 0; chunk < nco && i < count; ++chunk) {
    while (m + 1 < nstsc && be32(stsc.p + 8 + 12 * (m + 1)) <= chunk + 1) ++m;
    if (!nstsc) return;
    uint64_t off = wide == 8 ? be64(co.p + 8 + 8 * chunk) : be32(co.p + 8 + 4 * chunk);
    for (uint32_t per = be32(stsc.p + 12 + 12 * m); per && i < count; --per, ++i) {
      while (!aleft && a + 1 < nstts) aleft = be32(stts.p + 8 + 8 * ++a);
      while (!cleft && c + 1 < nctts) cleft = be32(ctts.p + 8 + 8 * ++c);
      const uint32_t dur = nstts ? be32(stts.p + 12 + 8 * a) : 0;
      const int32_t shift = nctts && cleft ? (int32_t)be32(ctts.p + 12 + 8 * c) : 0;
      if (aleft) --aleft;
      if (cleft) --cleft;
      int key = !stss.p;
      while (k < nstss && be32(stss.p + 8 + 4 * k) < i + 1) ++k;
      if (k < nstss && be32(stss.p + 8 + 4 * k) == i + 1) key = 1;
      const uint32_t size = fixed ? fixed : be32(stsz.p + 12 + 4 * i);
      const struct sample s = { ticks(dts + shift, t->scale), ticks(dts, t->scale), ticks(dur, t->scale),
                                off, size, key || kind_of(t->cfg->codec) == AUDIO, NULL, t->cfg };
      if (!emit(q, kind_of(t->cfg->codec), s)) return;
      off += size;
      dts += dur;
    }
  }
#undef ENTRIES
}

/* An edit list with one real entry: how far the times move, in track ticks. */
static int64_t mp4_edit(struct span elst, uint32_t movie, uint32_t scale)
{
  if (elst.n < 8 || !movie) return 0;
  const int wide = elst.p[0] == 1;
  const size_t size = wide ? 20 : 12;
  int64_t empty = 0;
  for (uint32_t i = 0; i < be32(elst.p + 4) && 8 + size * (i + 1) <= elst.n; ++i) {
    const uint8_t *e = elst.p + 8 + size * i;
    const int64_t dur = wide ? (int64_t)be64(e) : be32(e);
    const int64_t at = wide ? (int64_t)be64(e + 8) : (int32_t)be32(e + 4);
    if (at >= 0) return (int64_t)((double)empty * scale / movie) - at;
    empty += dur;
  }
  return 0;
}

static void mp4_moov(struct lbm *p, struct parser *q, struct span moov)
{
  struct span s = moov, b;
  uint32_t type;
  const struct span mvhd = box_find(moov, TAG('m', 'v', 'h', 'd')), mvex = box_find(moov, TAG('m', 'v', 'e', 'x'));
  uint32_t movie = 0;
  q->dur = 0;
  if (mvhd.n >= 32 && mvhd.p[0] == 1) q->dur = ticks((int64_t)be64(mvhd.p + 24), movie = be32(mvhd.p + 20));
  else if (mvhd.n >= 20 && be32(mvhd.p + 16) != 0xffffffffu) q->dur = ticks(be32(mvhd.p + 16), movie = be32(mvhd.p + 12));
  const struct span mehd = box_find(mvex, TAG('m', 'e', 'h', 'd'));
  if (!q->dur && mehd.n >= 8) q->dur = ticks(mehd.p[0] == 1 && mehd.n >= 12 ? (int64_t)be64(mehd.p + 4) : be32(mehd.p + 4), movie);
  if (q->dur < 0 || q->dur > 1000LL * 86400 * SEC) q->dur = 0;
  q->nmt = 0;
  int have[2] = { 0, 0 };
  while (box_next(&s, &type, &b)) {
    if (type != TAG('t', 'r', 'a', 'k') || q->nmt == 8) continue;
    struct mp4_track *t = &q->mt[q->nmt];
    memset(t, 0, sizeof *t);
    const struct span tkhd = box_find(b, TAG('t', 'k', 'h', 'd')), mdia = box_find(b, TAG('m', 'd', 'i', 'a'));
    const struct span mdhd = box_find(mdia, TAG('m', 'd', 'h', 'd'));
    const struct span stbl = box_find(box_find(mdia, TAG('m', 'i', 'n', 'f')), TAG('s', 't', 'b', 'l'));
    if (tkhd.n < 24 || mdhd.n < 24) continue;
    t->id = be32(tkhd.p + (tkhd.p[0] == 1 ? 20 : 12));
    t->scale = be32(mdhd.p + (mdhd.p[0] == 1 ? 20 : 12));
    t->shift = mp4_edit(box_find(box_find(b, TAG('e', 'd', 't', 's')), TAG('e', 'l', 's', 't')), movie, t->scale);
    t->cfg = t->scale ? mp4_stsd(p, box_find(stbl, TAG('s', 't', 's', 'd'))) : NULL;
    if (t->cfg && have[kind_of(t->cfg->codec)]++) t->cfg = NULL;       /* the first of each kind */
    struct span x = mvex, e;
    while (box_next(&x, &type, &e))
      if (type == TAG('t', 'r', 'e', 'x') && e.n >= 24 && be32(e.p + 4) == t->id) {
        t->dur = be32(e.p + 12);
        t->size = be32(e.p + 16);
        t->flags = be32(e.p + 20);
      }
    if (t->cfg && !mvex.p) mp4_table(q, t, stbl);
    q->nmt++;
  }
  q->have_init = have[VIDEO] || have[AUDIO];
}

static void mp4_moof(struct parser *q, struct span moof, uint64_t at)
{
  uint32_t type;
  struct span s = moof, traf;
  q->npend = q->ipend = 0;
  while (box_next(&s, &type, &traf)) {
    if (type != TAG('t', 'r', 'a', 'f')) continue;
    const struct span tfhd = box_find(traf, TAG('t', 'f', 'h', 'd')), tfdt = box_find(traf, TAG('t', 'f', 'd', 't'));
    if (tfhd.n < 8) continue;
    const struct mp4_track *t = NULL;
    for (int i = 0; i < q->nmt; ++i) if (q->mt[i].id == be32(tfhd.p + 4)) t = &q->mt[i];
    if (!t || !t->cfg) continue;
    const uint32_t f = be24(tfhd.p + 1);
    uint64_t base = at;
    uint32_t ddur = t->dur, dsize = t->size, dflags = t->flags;
    size_t o = 8;
#define FIELD(bit, size, code) if (f & (bit)) { if (o + (size) > tfhd.n) continue; code; o += (size); }
    FIELD(1, 8, base = be64(tfhd.p + o))
    FIELD(2, 4, (void)0)
    FIELD(8, 4, ddur = be32(tfhd.p + o))
    FIELD(16, 4, dsize = be32(tfhd.p + o))
    FIELD(32, 4, dflags = be32(tfhd.p + o))
#undef FIELD
    int64_t dts = 0;
    if (tfdt.n >= 8) dts = tfdt.p[0] == 1 && tfdt.n >= 12 ? (int64_t)be64(tfdt.p + 4) : be32(tfdt.p + 4);
    dts += t->shift;
    uint64_t off = base;
    struct span r = traf, run;
    while (box_next(&r, &type, &run)) {
      if (type != TAG('t', 'r', 'u', 'n') || run.n < 8) continue;
      const uint32_t rf = be24(run.p + 1), count = be32(run.p + 4);
      size_t i = 8;
      if (rf & 1) {
        if (i + 4 > run.n) break;
        off = base + (uint64_t)(int64_t)(int32_t)be32(run.p + i);
        i += 4;
      }
      uint32_t first = dflags;
      if (rf & 4) {
        if (i + 4 > run.n) break;
        first = be32(run.p + i);
        i += 4;
      }
      const size_t each = (rf & 0x100 ? 4 : 0) + (rf & 0x200 ? 4 : 0) + (rf & 0x400 ? 4 : 0) + (rf & 0x800 ? 4 : 0);
      if (count > 1000000 || (each && count > (run.n - i) / each)) break;
      for (uint32_t k = 0; k < count; ++k) {
        uint32_t dur = ddur, size = dsize, flags = k ? dflags : first;
        int32_t shift = 0;
        if (rf & 0x100) dur = be32(run.p + i), i += 4;
        if (rf & 0x200) size = be32(run.p + i), i += 4;
        if (rf & 0x400) flags = be32(run.p + i), i += 4;
        if (rf & 0x800) shift = (int32_t)be32(run.p + i), i += 4;
        if (!grow((void **)&q->pend, &q->pcap, q->npend + 1, sizeof *q->pend)) return;
        q->pend[q->npend++] = (struct sample) {
          ticks(dts + shift, t->scale), ticks(dts, t->scale), ticks(dur, t->scale), off, size,
          kind_of(t->cfg->codec) == AUDIO || !(flags & 0x10000), NULL, t->cfg
        };
        off += size;
        dts += dur;
      }
    }
  }
  /* The runs of several tracks: taken in file order. */
  for (size_t i = 1; i < q->npend; ++i)
    for (size_t k = i; k && q->pend[k].off < q->pend[k - 1].off; ) {
      /* whole runs are out of order, not single samples: move the run */
      size_t e = i;
      while (e < q->npend && (e == i || q->pend[e].off >= q->pend[e - 1].off)) ++e;
      size_t to = k;
      while (to && q->pend[to - 1].off > q->pend[i].off) --to;
      struct sample *tmp = malloc((e - i) * sizeof *tmp);
      if (!tmp) return;
      memcpy(tmp, q->pend + i, (e - i) * sizeof *tmp);
      memmove(q->pend + to + (e - i), q->pend + to, (i - to) * sizeof *tmp);
      memcpy(q->pend + to, tmp, (e - i) * sizeof *tmp);
      free(tmp);
      break;
    }
}

static void index_add(struct parser *q, int64_t t, uint64_t off)
{
  if (q->nindex && q->index[q->nindex - 1].t >= t) return;
  if (grow((void **)&q->index, &q->icap, q->nindex + 1, sizeof *q->index)) q->index[q->nindex++] = (struct index_entry) { t, off };
}

static void mp4_sidx(struct parser *q, struct span s, uint64_t after)
{
  if (s.n < 24 || q->nindex) return;
  const int wide = s.p[0] == 1;
  if (wide && s.n < 32) return;
  const uint32_t scale = be32(s.p + 8);
  int64_t t = wide ? (int64_t)be64(s.p + 12) : be32(s.p + 12);
  uint64_t off = after + (wide ? be64(s.p + 20) : be32(s.p + 16));
  size_t i = wide ? 30 : 22;
  const uint32_t count = be16(s.p + i);
  i += 2;
  for (uint32_t k = 0; k < count && i + 12 <= s.n; ++k, i += 12) {
    if (s.p[i] & 128) return;                       /* an index of indexes */
    index_add(q, ticks(t, scale), off);
    off += be32(s.p + i) & 0x7fffffffu;
    t += be32(s.p + i + 4);
  }
  if (!q->dur) q->dur = ticks(t, scale);
}

/* A copy of n bytes with room behind them for bit readers that look ahead. */
static uint8_t *copy_bytes(const uint8_t *s, size_t n)
{
  uint8_t *d = malloc(n + 16);
  if (d) {
    memcpy(d, s, n);
    memset(d + n, 0, 16);
  }
  return d;
}

/* Each step returns how many bytes it used, 0 when it needs more. */
static size_t mp4_step(struct lbm *p, struct parser *q)
{
  if (q->ipend < q->npend && q->mdat_end) {
    struct sample *s = &q->pend[q->ipend];
    if (s->off < q->at || s->off + s->size > q->mdat_end) {
      q->ipend++;                                   /* not in this mdat */
      return s->off < q->at ? SIZE_MAX : SIZE_MAX;
    }
    const uint64_t gap = s->off - q->at;
    if (gap) return gap < q->n ? (size_t)gap : q->n;
    if (q->n < s->size) return 0;
    struct sample v = *s;
    v.data = copy_bytes(q->b, v.size);
    q->ipend++;
    if (v.data) emit(q, kind_of(v.cfg->codec), v);
    return v.size ? v.size : SIZE_MAX;
  }
  if (q->mdat_end) {
    q->skip = q->mdat_end - q->at;
    q->mdat_end = 0;
    return SIZE_MAX;
  }
  if (q->n < 8) return 0;
  uint64_t size = be32(q->b), head = 8;
  const uint32_t type = be32(q->b + 4);
  if (size == 1) {
    if (q->n < 16) return 0;
    size = be64(q->b + 8);
    head = 16;
  }
  if (!size && type == TAG('m', 'd', 'a', 't')) size = UINT64_MAX / 2 - q->at;
  if (size < head) {
    q->kind = P_BAD;
    return 0;
  }
  if (type == TAG('m', 'd', 'a', 't')) {
    q->mdat_end = q->at + size;
    return (size_t)head;
  }
  if (type != TAG('m', 'o', 'o', 'v') && type != TAG('m', 'o', 'o', 'f') && type != TAG('s', 'i', 'd', 'x')) {
    q->skip = size;
    return SIZE_MAX;
  }
  if (size > (64u << 20)) {
    q->kind = P_BAD;
    return 0;
  }
  if (q->n < size) return 0;
  const struct span body = { q->b + head, (size_t)(size - head) };
  if (type == TAG('m', 'o', 'o', 'v')) mp4_moov(p, q, body);
  else if (type == TAG('m', 'o', 'o', 'f')) mp4_moof(q, body, q->at);
  else mp4_sidx(q, body, q->at + size);
  return (size_t)size;
}

/* An EBML number of up to eight bytes; keep: with its length marker (an ID). */
static int vint(const uint8_t *p, size_t n, int keep, uint64_t *v)
{
  if (!n || !p[0]) return 0;
  int len = 1;
  while (!(p[0] & (128 >> (len - 1)))) ++len;
  if ((size_t)len > n) return 0;
  uint64_t x = keep ? p[0] : p[0] & ((128 >> (len - 1)) - 1);
  int ones = !keep && x == (uint64_t)((128 >> (len - 1)) - 1);
  for (int i = 1; i < len; ++i) {
    x = x << 8 | p[i];
    if (p[i] != 255) ones = 0;
  }
  *v = ones ? UINT64_MAX : x;                       /* all ones: unknown size */
  return len;
}

static int ebml_next(struct span *s, uint64_t *id, struct span *body)
{
  uint64_t size;
  const int a = vint(s->p, s->n, 1, id);
  if (!a) return 0;
  const int b = vint(s->p + a, s->n - (size_t)a, 0, &size);
  if (!b) return 0;
  const size_t head = (size_t)(a + b), rest = s->n - head;
  if (size > rest) size = rest;
  *body = (struct span) { s->p + head, (size_t)size };
  s->p += head + size;
  s->n -= head + (size_t)size;
  return 1;
}

static uint64_t ebml_uint(struct span s)
{
  uint64_t v = 0;
  for (size_t i = 0; i < s.n && i < 8; ++i) v = v << 8 | s.p[i];
  return v;
}

static double ebml_float(struct span s)
{
  if (s.n == 4) {
    const uint32_t v = be32(s.p);
    float f;
    memcpy(&f, &v, 4);
    return f;
  }
  if (s.n != 8) return 0;
  const uint64_t v = be64(s.p);
  double d;
  memcpy(&d, &v, 8);
  return d;
}

static void webm_tracks(struct lbm *p, struct parser *q, struct span s)
{
  uint64_t id;
  struct span e;
  int have[2] = { 0, 0 };
  q->nwt = 0;
  while (ebml_next(&s, &id, &e)) {
    if (id != 0xAE || q->nwt == 8) continue;
    struct webm_track t = { 0 };
    struct span x, sub, priv = { NULL, 0 };
    char codec[32] = "";
    int w = 0, h = 0;
    while (ebml_next(&e, &id, &x)) {
      if (id == 0xD7) t.num = ebml_uint(x);
      else if (id == 0x23E383) t.dur = (int64_t)(ebml_uint(x) / 1000);
      else if (id == 0x86) snprintf(codec, sizeof codec, "%.*s", (int)(x.n < 31 ? x.n : 31), (const char *)x.p);
      else if (id == 0x56AA) t.delay = (int64_t)(ebml_uint(x) / 1000);
      else if (id == 0x63A2) priv = x;
      else if (id == 0x6D80) t.stripped = 1;        /* compressed blocks: not for the web */
      else if (id == 0xE0)
        while (ebml_next(&x, &id, &sub)) {
          if (id == 0xB0) w = (int)ebml_uint(sub);
          else if (id == 0xBA) h = (int)ebml_uint(sub);
        }
    }
    const enum codec c = !strcmp(codec, "V_VP9") ? C_VP9 : !strcmp(codec, "V_MPEG4/ISO/AVC") ? C_AVC :
                         !strcmp(codec, "V_MPEGH/ISO/HEVC") ? C_HEVC : !strcmp(codec, "A_OPUS") ? C_OPUS :
                         !strcmp(codec, "A_AAC") ? C_AAC : !strcmp(codec, "A_MPEG/L3") ? C_MP3 : C_NONE;
    if (c && !t.stripped && !have[kind_of(c)] && (t.cfg = config_new(p, c))) {
      int ok = 1;
      if (c == C_AVC) ok = config_avc(t.cfg, priv);
      else if (c == C_HEVC) ok = config_hevc(t.cfg, priv);
      else if (priv.n) config_put(t.cfg, priv.p, priv.n);
      t.cfg->w = w;
      t.cfg->h = h;
      if (ok) have[kind_of(c)] = 1;
      else t.cfg = NULL;
    }
    q->wt[q->nwt++] = t;
  }
  q->have_init = have[VIDEO] || have[AUDIO];
}

static int64_t opus_us(const uint8_t *p, size_t n)
{
  unsigned samples, frames;
  return n && !cats_native_opus_packet_samples(p, n, &samples, &frames) ? samples * SEC / 48000 : 20000;
}

static void webm_block(struct parser *q, struct span s, int key, int64_t dur)
{
  uint64_t num;
  const int a = vint(s.p, s.n, 0, &num);
  if (!a || s.n < (size_t)a + 3) return;
  const struct webm_track *t = NULL;
  for (int i = 0; i < q->nwt; ++i) if (q->wt[i].num == num) t = &q->wt[i];
  if (!t || !t->cfg) return;
  const int kind = kind_of(t->cfg->codec);
  const int flags = s.p[a + 2];
  if (flags & 6) return;                            /* laced: only seen with old audio */
  if (key < 0) key = flags >> 7;
  const int64_t rel = (int16_t)be16(s.p + a);
  const int64_t at = (int64_t)((double)(q->cluster + rel) * (double)q->tscale / 1000.0) - t->delay;
  s.p += a + 3;
  s.n -= (size_t)a + 3;
  if (t->cfg->codec == C_OPUS) dur = opus_us(s.p, s.n);
  else if (dur <= 0) dur = t->dur;
  if (q->nout[kind]) {
    struct sample *last = &q->out[kind][q->nout[kind] - 1];
    if (at > last->dts && at - last->dts < SEC && t->cfg->codec != C_OPUS) last->dur = at - last->dts;
  }
  const struct sample v = { at, at, dur > 0 ? dur : 33333, 0, (uint32_t)s.n, key || kind == AUDIO, copy_bytes(s.p, s.n), t->cfg };
  if (v.data) emit(q, kind, v);
}

static size_t webm_step(struct lbm *p, struct parser *q)
{
  uint64_t id, size;
  const int a = vint(q->b, q->n, 1, &id);
  if (!a) {
    if (q->n >= 8) q->kind = P_BAD;
    return 0;
  }
  const int b = vint(q->b + a, q->n - (size_t)a, 0, &size);
  if (!b) {
    if (q->n >= 16) q->kind = P_BAD;
    return 0;
  }
  const size_t head = (size_t)(a + b);
  if (id == 0x18538067) {                           /* Segment: go in */
    q->body = q->at + head;
    q->tscale = 1000000;
    return head;
  }
  if (id == 0x1F43B675) return head;                /* Cluster: go in */
  const int need = id == 0x1549A966 || id == 0x1654AE6B || id == 0x1C53BB6B || id == 0xE7 || id == 0xA3 || id == 0xA0;
  if (size == UINT64_MAX || (need && size > (64u << 20))) {
    q->kind = P_BAD;
    return 0;
  }
  if (!need) {
    q->skip = head + size;
    return SIZE_MAX;
  }
  if (q->n < head + size) return 0;
  struct span s = { q->b + head, (size_t)size }, x, y, z;
  uint64_t k;
  if (id == 0xE7) q->cluster = (int64_t)ebml_uint(s);
  else if (id == 0xA3) webm_block(q, s, -1, 0);
  else if (id == 0xA0) {
    struct span block = { NULL, 0 };
    int key = 1;
    int64_t dur = 0;
    while (ebml_next(&s, &k, &x)) {
      if (k == 0xA1) block = x;
      else if (k == 0xFB) key = 0;
      else if (k == 0x9B) dur = (int64_t)((double)ebml_uint(x) * (double)q->tscale / 1000.0);
    }
    if (block.p) webm_block(q, block, key, dur);
  } else if (id == 0x1549A966) {
    double dur = 0;
    while (ebml_next(&s, &k, &x)) {
      if (k == 0x2AD7B1) q->tscale = ebml_uint(x);
      else if (k == 0x4489) dur = ebml_float(x);
    }
    dur *= (double)q->tscale / 1000.0;
    if (dur > 0 && dur < 1e14) q->dur = (int64_t)dur;
  } else if (id == 0x1654AE6B) webm_tracks(p, q, s);
  else if (!q->nindex)
    while (ebml_next(&s, &k, &x)) {                 /* Cues */
      if (k != 0xBB) continue;
      uint64_t t = 0, off = UINT64_MAX;
      while (ebml_next(&x, &k, &y)) {
        if (k == 0xB3) t = ebml_uint(y);
        else if (k == 0xB7) while (ebml_next(&y, &k, &z)) if (k == 0xF1 && off == UINT64_MAX) off = ebml_uint(z);
      }
      if (off != UINT64_MAX) index_add(q, (int64_t)((double)t * (double)q->tscale / 1000.0), q->body + off);
    }
  return head + (size_t)size;
}

static const unsigned adts_rates[16] = { 96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000, 7350 };

/* MP3 frames and ADTS packets, one sample each. */
static size_t frames_step(struct lbm *p, struct parser *q)
{
  const uint8_t *b = q->b;
  if (q->n < 10) return 0;
  if (!memcmp(b, "ID3", 3)) {
    q->skip = 10 + ((uint64_t)(b[6] & 127) << 21 | (uint32_t)(b[7] & 127) << 14 | (uint32_t)(b[8] & 127) << 7 | (b[9] & 127));
    return SIZE_MAX;
  }
  if (b[0] != 255 || (b[1] & 0xe0) != 0xe0) return 1;
  size_t size;
  int64_t dur;
  if (q->kind == P_ADTS) {
    const unsigned rate = adts_rates[b[2] >> 2 & 15];
    size = (size_t)(b[3] & 3) << 11 | (size_t)b[4] << 3 | b[5] >> 5;
    const size_t head = b[1] & 1 ? 7 : 9;
    if ((b[1] & 0xf6) != 0xf0 || !rate || size <= head) return 1;
    if (q->n < size) return 0;
    dur = 1024 * SEC / rate;
    if (!q->acfg && (q->acfg = config_new(p, C_AAC))) {
      const unsigned object = (b[2] >> 6) + 1u, ch = (unsigned)(b[2] & 1) << 2 | b[3] >> 6;
      const uint8_t asc[2] = { (uint8_t)(object << 3 | (b[2] >> 2 & 15) >> 1), (uint8_t)((b[2] >> 2 & 1) << 7 | ch << 3) };
      config_put(q->acfg, asc, 2);
      if (q->end) q->dur = (int64_t)((double)q->end / (double)size * (double)dur);
    }
    const struct sample s = { q->aclock, q->aclock, dur, 0, (uint32_t)(size - head), 1, copy_bytes(b + head, size - head), q->acfg };
    if (s.data && s.cfg) emit(q, AUDIO, s);
  } else {
    cats_mpeg_audio_mp3_info h;
    if (cats_mpeg_audio_mp3_header(b, q->n, &h)) return 1;
    size = h.frame_bytes;
    if (q->n < size) return 0;
    dur = (int64_t)h.frame_samples * SEC / h.rate;
    if (!q->acfg) {
      q->acfg = config_new(p, C_MP3);
      if (q->end && h.bitrate) q->dur = (int64_t)((double)(q->end - q->at) / (double)size * (double)dur);
      for (size_t i = 4; i + 12 <= size && i < 40; ++i)
        if (!memcmp(b + i, "Xing", 4) || !memcmp(b + i, "Info", 4)) {
          if (b[i + 7] & 1) q->dur = be32(b + i + 8) * dur;
          return size;                              /* describes the file, holds no sound */
        }
    }
    const struct sample s = { q->aclock, q->aclock, dur, 0, (uint32_t)size, 1, copy_bytes(b, size), q->acfg };
    if (s.data && s.cfg) emit(q, AUDIO, s);
  }
  q->have_init = 1;
  q->aclock += dur;
  return size;
}

static void parser_feed(struct lbm *p, struct parser *q, const uint8_t *data, size_t n)
{
  size_t used = 0;
  if (q->skip && !q->n) {
    used = q->skip < n ? (size_t)q->skip : n;
    q->skip -= used;
    q->at += used;
  }
  if (n > used) {
    if (!grow((void **)&q->b, &q->cap, q->n + (n - used), 1)) {
      q->kind = P_BAD;
      return;
    }
    memcpy(q->b + q->n, data + used, n - used);
    q->n += n - used;
  }
  /* b keeps pointing at the unread part while the loop runs */
  uint8_t *start = q->b;
  while (q->kind != P_BAD) {
    if (q->skip) {
      const size_t k = q->skip < q->n ? (size_t)q->skip : q->n;
      q->b += k;
      q->n -= k;
      q->at += k;
      q->skip -= k;
      if (q->skip) break;
    }
    if (!q->n) break;
    if (q->kind == P_NEW) {
      if (q->n < 12) break;
      if (be32(q->b) == 0x1A45DFA3) q->kind = P_WEBM;
      else if (!memcmp(q->b, "ID3", 3) || (q->b[0] == 255 && (q->b[1] & 0xe6) == 0xe2)) q->kind = P_MP3;
      else if (q->b[0] == 255 && (q->b[1] & 0xf6) == 0xf0) q->kind = P_ADTS;
      else {
        const uint32_t t = be32(q->b + 4);
        q->kind = t == TAG('f', 't', 'y', 'p') || t == TAG('s', 't', 'y', 'p') || t == TAG('m', 'o', 'o', 'v') ||
                  t == TAG('m', 'o', 'o', 'f') || t == TAG('s', 'i', 'd', 'x') || t == TAG('f', 'r', 'e', 'e') ||
                  t == TAG('w', 'i', 'd', 'e') || t == TAG('m', 'd', 'a', 't') || t == TAG('e', 'm', 's', 'g') ||
                  t == TAG('s', 'k', 'i', 'p') || t == TAG('p', 'r', 'f', 't') ? P_MP4 : P_BAD;
      }
      continue;
    }
    const size_t k = q->kind == P_MP4 ? mp4_step(p, q) : q->kind == P_WEBM ? webm_step(p, q) : frames_step(p, q);
    if (!k) break;
    if (k == SIZE_MAX) continue;                    /* the state changed, no bytes were used */
    q->b += k;
    q->n -= k;
    q->at += k;
  }
  if (q->n) memmove(start, q->b, q->n);
  q->b = start;
}

/* Forgets a half-read element; what the init segment said stays. */
static void parser_restart(struct parser *q, uint64_t at)
{
  q->n = 0;
  q->skip = 0;
  q->at = at;
  q->npend = q->ipend = 0;
  q->mdat_end = 0;
  if (q->kind == P_BAD) q->kind = P_NEW;
}

static void parser_free(struct parser *q)
{
  for (int k = 0; k < 2; ++k) {
    for (size_t i = 0; i < q->nout[k]; ++i) free(q->out[k][i].data);
    free(q->out[k]);
  }
  free(q->b);
  free(q->pend);
  free(q->index);
  memset(q, 0, sizeof *q);
}

/* ---- the clock (p->lock held) ---- */
static int running(const struct lbm *p) { return p->playing && !p->stalled && !p->ended && !p->seeking && !p->error; }

static int64_t now_us(const struct lbm *p)
{
  if (!running(p)) return p->base;
  return p->base + (int64_t)((mono_us() - p->base_at) * p->rate);
}

static void clock_set(struct lbm *p, int64_t t)
{
  p->base = t;
  p->base_at = mono_us();
  pthread_mutex_lock(&p->alock);
  p->aclock_base = (double)t;
  p->aclock_at = p->base_at;
  p->aclock_rate = p->rate;
  p->audible = running(p);
  pthread_mutex_unlock(&p->alock);
}

static int sound_on(const struct lbm *p) { return g_sound && p->volume > 0 && p->track[AUDIO].n && p->rate > 0; }

/* The sound starts again at media time t. */
static void sound_restart(struct lbm *p, int64_t t)
{
  pthread_mutex_lock(&p->alock);
  p->rhead = p->rused = 0;
  p->align = 1;
  p->heard_when = 0;
  pthread_mutex_unlock(&p->alock);
  p->atarget = t;
  p->adone = 0;
  p->aserial++;
  pthread_cond_broadcast(&p->cond);
}

/* ---- the loudspeaker ---- */
static pthread_mutex_t g_mix_lock = PTHREAD_MUTEX_INITIALIZER;
static struct lbm *g_mix;        /* players with sound */

static void mix(float *out, size_t frames, double latency)
{
  memset(out, 0, frames * 2 * sizeof *out);
  pthread_mutex_lock(&g_mix_lock);
  for (struct lbm *p = g_mix; p; p = p->mix_next) {
    pthread_mutex_lock(&p->alock);
    if (p->audible && p->rused && p->volume > 0) {
      const double when = mono_us(), step = p->aclock_rate * 1e6 / RATE;
      size_t at = 0;
      if (p->align) {
        /* The first frame leaves the loudspeaker when the clock says so. */
        const double due = p->aclock_base + (when + latency - p->aclock_at) * p->aclock_rate;
        const double head = (double)p->rend - (double)p->rused * step;
        const double late = (due - head) / step;
        if (late >= 0) {
          const size_t drop = late < (double)p->rused ? (size_t)late : p->rused;
          p->rhead = (p->rhead + drop) % RING;
          p->rused -= drop;
        } else at = -late < (double)frames ? (size_t)-late : frames;
        if (p->rused && at < frames) p->align = 0;
      }
      if (!p->align) {
        p->heard_at = (double)p->rend - (double)p->rused * step - (double)at * step;
        p->heard_when = when + latency;
        const float gain = (float)p->volume;
        for (; at < frames && p->rused; ++at) {
          out[at * 2] += p->ring[p->rhead * 2] * gain;
          out[at * 2 + 1] += p->ring[p->rhead * 2 + 1] * gain;
          p->rhead = (p->rhead + 1) % RING;
          p->rused--;
        }
        if (at < frames && !p->adone) p->align = 1; /* ran dry: line up again */
      }
    }
    pthread_mutex_unlock(&p->alock);
  }
  pthread_mutex_unlock(&g_mix_lock);
  for (size_t i = 0; i < frames * 2; ++i) out[i] = out[i] > 1 ? 1 : out[i] < -1 ? -1 : out[i];
}

#define BLOCK 1024
#ifdef __APPLE__
#include <AudioToolbox/AudioToolbox.h>
static void speaker_block(void *user, AudioQueueRef q, AudioQueueBufferRef b)
{
  (void)user;
  mix(b->mAudioData, BLOCK, 2 * BLOCK * 1e6 / RATE);
  b->mAudioDataByteSize = BLOCK * 2 * sizeof(float);
  AudioQueueEnqueueBuffer(q, b, 0, NULL);
}

static void speaker(int on)
{
  static AudioQueueRef q;
  static int state;                /* 0 closed, 1 paused, 2 running, -1 no device */
  if (state < 0 || (on ? state == 2 : state < 2)) return;
  if (!state) {
    const AudioStreamBasicDescription f = {
      .mSampleRate = RATE, .mFormatID = kAudioFormatLinearPCM,
      .mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked, .mBitsPerChannel = 32,
      .mChannelsPerFrame = 2, .mFramesPerPacket = 1, .mBytesPerFrame = 8, .mBytesPerPacket = 8
    };
    if (AudioQueueNewOutput(&f, speaker_block, NULL, NULL, NULL, 0, &q)) {
      state = -1;
      return;
    }
    for (int i = 0; i < 3; ++i) {
      AudioQueueBufferRef b;
      if (AudioQueueAllocateBuffer(q, BLOCK * 8, &b)) break;
      speaker_block(NULL, q, b);
    }
    state = 1;
  }
  if (on ? AudioQueueStart(q, NULL) : AudioQueuePause(q)) return;
  state = on ? 2 : 1;
}
#elif defined(__linux__)
#include <dlfcn.h>
/* ALSA, when the machine has it: nothing is linked. */
static struct {
  void *pcm;
  int (*open)(void **, const char *, int, int);
  int (*set_params)(void *, int, int, unsigned, unsigned, int, unsigned);
  long (*writei)(void *, const void *, unsigned long);
  int (*delay)(void *, long *);
  int (*recover)(void *, int, int);
  int (*drop)(void *);
  int (*prepare)(void *);
} g_alsa;
static pthread_cond_t g_speaker_cond = PTHREAD_COND_INITIALIZER;
static int g_speaker_on;

static void *speaker_thread(void *arg)
{
  (void)arg;
  static float b[BLOCK * 2];
  for (;;) {
    pthread_mutex_lock(&g_mix_lock);
    if (!g_speaker_on) {
      pthread_mutex_unlock(&g_mix_lock);
      g_alsa.drop(g_alsa.pcm);
      pthread_mutex_lock(&g_mix_lock);
      while (!g_speaker_on) pthread_cond_wait(&g_speaker_cond, &g_mix_lock);
      pthread_mutex_unlock(&g_mix_lock);
      g_alsa.prepare(g_alsa.pcm);
    } else pthread_mutex_unlock(&g_mix_lock);
    long queued = 0;
    if (g_alsa.delay(g_alsa.pcm, &queued) || queued < 0) queued = 0;
    mix(b, BLOCK, (double)queued * 1e6 / RATE);
    for (size_t at = 0; at < BLOCK; ) {
      const long n = g_alsa.writei(g_alsa.pcm, b + at * 2, BLOCK - at);
      if (n >= 0) at += (size_t)n;
      else if (g_alsa.recover(g_alsa.pcm, (int)n, 1) < 0) {
        const struct timespec ts = { 0, 20000000 };
        nanosleep(&ts, NULL);
        break;
      }
    }
  }
  return NULL;
}

static void speaker(int on)
{
  static int state;                /* 0 closed, 1 open, -1 no device */
  if (state < 0 || (!state && !on)) return;
  if (!state) {
    state = -1;
    void *lib = dlopen("libasound.so.2", RTLD_NOW);
    if (!lib) return;
    const struct { const char *name; void *to; } f[] = {
      { "snd_pcm_open", &g_alsa.open }, { "snd_pcm_set_params", &g_alsa.set_params }, { "snd_pcm_writei", &g_alsa.writei },
      { "snd_pcm_delay", &g_alsa.delay }, { "snd_pcm_recover", &g_alsa.recover }, { "snd_pcm_drop", &g_alsa.drop },
      { "snd_pcm_prepare", &g_alsa.prepare }
    };
    for (size_t i = 0; i < sizeof f / sizeof f[0]; ++i) {
      void *s = dlsym(lib, f[i].name);
      if (!s) return;
      memcpy(f[i].to, &s, sizeof s);
    }
    pthread_t t;
    /* playback, float samples in the machine's order, interleaved */
    const uint16_t probe = 1;
    if (g_alsa.open(&g_alsa.pcm, "default", 0, 0) < 0 ||
        g_alsa.set_params(g_alsa.pcm, *(const uint8_t *)&probe ? 14 : 15, 3, 2, (unsigned)RATE, 1, 60000) < 0 ||
        pthread_create(&t, NULL, speaker_thread, NULL)) return;
    pthread_detach(t);
    state = 1;
  }
  pthread_mutex_lock(&g_mix_lock);
  if (g_speaker_on != on) {
    g_speaker_on = on;
    pthread_cond_signal(&g_speaker_cond);
  }
  pthread_mutex_unlock(&g_mix_lock);
}
#else
static void speaker(int on) { (void)on; }
#endif

static void mix_join(struct lbm *p, int on)      /* main thread */
{
  if (p->mixing != on) {
    pthread_mutex_lock(&g_mix_lock);
    if (on) {
      p->mix_next = g_mix;
      g_mix = p;
    } else for (struct lbm **q = &g_mix; *q; q = &(*q)->mix_next) if (*q == p) {
          *q = p->mix_next;
          break;
        }
    p->mixing = on;
    pthread_mutex_unlock(&g_mix_lock);
  }
  speaker(g_mix != NULL);
}

/* ---- the file ---- */
static int chunk_have(const struct lbm *p, uint64_t off, uint32_t size)
{
  if (p->whole) return off + size <= (uint64_t)p->total;
  for (uint64_t c = off / CHUNK; c * CHUNK < off + size; ++c) if (c >= p->nchunk || !p->chunk[c]) return 0;
  return 1;
}

static int sample_have(const struct lbm *p, const struct sample *s)
{
  return s->data || chunk_have(p, s->off, s->size);
}

static uint8_t *sample_bytes(const struct lbm *p, const struct sample *s)
{
  if (s->data) return copy_bytes(s->data, s->size);
  if (p->whole) return copy_bytes(p->whole + s->off, s->size);
  uint8_t *d = malloc((size_t)s->size + 16);
  if (!d) return NULL;
  for (uint32_t at = 0; at < s->size; ) {
    const uint64_t off = s->off + at;
    const uint32_t in = (uint32_t)(off % CHUNK), n = CHUNK - in < s->size - at ? CHUNK - in : s->size - at;
    memcpy(d + at, p->chunk[off / CHUNK] + in, n);
    at += n;
  }
  memset(d + s->size, 0, 16);
  return d;
}

/* How far, from time t, the samples are here without a hole (t: nowhere). */
static int64_t track_reach(const struct lbm *p, int k, int64_t t, int64_t limit)
{
  const struct track *tr = &p->track[k];
  size_t i = track_at(tr, t);
  if (i) --i;
  if (i >= tr->n) return t;
  if (tr->s[i].dts > t + 100000) return t;          /* starts later */
  int64_t end = tr->s[i].dts;
  const struct sample *last = NULL;
  for (; i < tr->n && end < limit; ++i) {
    if (last && !track_joined(last, &tr->s[i])) break;
    if (!sample_have(p, &tr->s[i])) break;
    last = &tr->s[i];
    end = last->dts + last->dur;
  }
  if (last && p->eos && i == tr->n) return INT64_MAX;      /* to the end */
  return end > t ? end : t;
}

static int64_t reach(const struct lbm *p, int64_t t, int64_t limit)
{
  int64_t r = INT64_MAX;
  for (int k = 0; k < 2; ++k) if (p->track[k].n) {
      const struct sample *last = &p->track[k].s[p->track[k].n - 1];
      if (p->eos && t >= last->dts) continue;         /* one track ends before the other */
      const int64_t e = track_reach(p, k, t, limit);
      if (e < r) r = e;
    }
  return r;
}

/* Reads one piece and keeps it; called without the lock.  0: failed. */
static int file_read(struct lbm *p, uint64_t from, uint64_t count)
{
  unsigned char *data = NULL;
  size_t n = 0;
  int64_t at = 0, total = -1;
  int status = 0;
  for (int attempt = 0; attempt < 3; ++attempt) {
    status = g_host.fetch(p->url, (int64_t)from, (int64_t)count, &data, &n, &at, &total);
    if (status) break;
    for (int i = 0; i < 10 << attempt; ++i) {
      pthread_mutex_lock(&p->lock);
      const int quit = p->quit;
      pthread_mutex_unlock(&p->lock);
      if (quit) return 0;
      const struct timespec ts = { 0, 50000000 };
      nanosleep(&ts, NULL);
    }
  }
  pthread_mutex_lock(&p->lock);
  int ok = data && n && (status == 200 || status == 206) && !p->quit;
  if (ok && status == 200) {
    if (!p->whole) {
      p->whole = data;
      p->total = (int64_t)n;
      data = NULL;
    }
  } else if (ok) {
    if (total > 0) p->total = total;
    const size_t need = p->total > 0 ? (size_t)((p->total + CHUNK - 1) / CHUNK) : (size_t)((at + (int64_t)n + CHUNK - 1) / CHUNK);
    if (need > p->nchunk && need < ((size_t)1 << 24)) {
      uint8_t **c = realloc(p->chunk, need * sizeof *c);
      if (c) {
        memset(c + p->nchunk, 0, (need - p->nchunk) * sizeof *c);
        p->chunk = c;
        p->nchunk = need;
      }
    }
    ok = 0;
    for (size_t i = 0; i < n; i += CHUNK) {
      const size_t c = ((size_t)at + i) / CHUNK, have = n - i < CHUNK ? n - i : CHUNK;
      if ((at + (int64_t)i) % CHUNK || c >= p->nchunk) break;
      if (have < CHUNK && at + (int64_t)(i + have) != p->total) break;       /* cut short */
      if (!p->chunk[c] && (p->chunk[c] = malloc(CHUNK))) {
        memcpy(p->chunk[c], data + i, have);
        p->cached++;
      }
      ok = 1;
    }
  }
  pthread_cond_broadcast(&p->cond);
  pthread_mutex_unlock(&p->lock);
  free(data);
  return ok;
}

/* Has the bytes [from, from + n) here (the reader's own needs); NULL: cannot. */
static uint8_t *file_take(struct lbm *p, uint64_t from, uint64_t n)
{
  if (n > (64u << 20)) return NULL;
  for (;;) {
    pthread_mutex_lock(&p->lock);
    if (p->total >= 0 && from + n > (uint64_t)p->total) {
      pthread_mutex_unlock(&p->lock);
      return NULL;
    }
    const struct sample s = { .off = from, .size = (uint32_t)n };
    if (chunk_have(p, from, (uint32_t)n)) {
      uint8_t *d = sample_bytes(p, &s);
      pthread_mutex_unlock(&p->lock);
      return d;
    }
    uint64_t c = from / CHUNK;
    while (c < p->nchunk && p->chunk[c]) ++c;
    const int quit = p->quit;
    pthread_mutex_unlock(&p->lock);
    uint64_t want = from + n - c * CHUNK;
    want = (want + CHUNK - 1) / CHUNK * CHUNK;
    if (quit || !file_read(p, c * CHUNK, want)) return NULL;
  }
}

static void fail(struct lbm *p, int code)
{
  pthread_mutex_lock(&p->lock);
  if (!p->error) {
    clock_set(p, now_us(p));
    p->error = code;
    clock_set(p, p->base);
  }
  pthread_cond_broadcast(&p->cond);
  pthread_mutex_unlock(&p->lock);
  g_host.wake();
}

/* What the parser found goes behind the samples there are. */
static void commit(struct lbm *p, struct parser *q)
{
  for (int k = 0; k < 2; ++k) {
    struct track *t = &p->track[k];
    for (size_t i = 0; i < q->nout[k]; ++i) {
      struct sample s = q->out[k][i];
      if ((t->n && t->s[t->n - 1].dts >= s.dts) || !grow((void **)&t->s, &t->cap, t->n + 1, sizeof s)) {
        free(s.data);
        continue;
      }
      if (t->n && s.data && s.cfg->codec == C_VP9 && s.dts - t->s[t->n - 1].dts < SEC) t->s[t->n - 1].dur = s.dts - t->s[t->n - 1].dts;
      if (s.data) t->bytes += s.size;
      t->s[t->n++] = s;
    }
    q->nout[k] = 0;
  }
}

static int64_t track_end(const struct track *t)
{
  int64_t end = 0;
  for (size_t i = t->n > 32 ? t->n - 32 : 0; i < t->n; ++i) if (t->s[i].pts + t->s[i].dur > end) end = t->s[i].pts + t->s[i].dur;
  return end;
}

static void meta_ready(struct lbm *p, const struct parser *q)
{
  p->duration = q->dur;
  if (!p->duration && p->eos)
    for (int k = 0; k < 2; ++k) if (track_end(&p->track[k]) > p->duration) p->duration = track_end(&p->track[k]);
  p->meta = 1;
}

/* The offset a decoder waits for, or the first missing one ahead; -1: enough. */
static int64_t file_next(struct lbm *p)
{
  for (int k = 0; k < 2; ++k) if (p->want[k] >= 0 && !chunk_have(p, (uint64_t)p->want[k], 1)) return p->want[k];
  const int64_t from = p->seeking ? p->target : now_us(p), limit = from + (p->started ? 40 : 3) * SEC;
  int64_t first = -1, when = INT64_MAX;
  for (int k = 0; k < 2; ++k) {
    const struct track *t = &p->track[k];
    size_t i = track_at(t, from);
    while (i && !t->s[--i].key) { }
    for (; i < t->n && t->s[i].dts < limit; ++i) {
      if (sample_have(p, &t->s[i])) continue;
      if (t->s[i].dts < when) {
        when = t->s[i].dts;
        uint64_t off = t->s[i].off;
        while (chunk_have(p, off, 1)) off = (off / CHUNK + 1) * CHUNK;
        first = (int64_t)off;
      }
      break;
    }
  }
  return first;
}

/* Lets go of what is behind the playing position. */
static void file_evict(struct lbm *p)
{
  if (p->cached * CHUNK < (96u << 20)) return;
  const int64_t from = now_us(p) - 10 * SEC;
  uint64_t low = UINT64_MAX;
  for (int k = 0; k < 2; ++k) {
    const size_t i = track_at(&p->track[k], from);
    if (i < p->track[k].n && p->track[k].s[i].off < low) low = p->track[k].s[i].off;
  }
  for (size_t c = 0; c < p->nchunk && (c + 1) * (uint64_t)CHUNK <= low; ++c) if (p->chunk[c]) {
      free(p->chunk[c]);
      p->chunk[c] = NULL;
      p->cached--;
    }
}

/* The moov of a file whose samples have a table; 0: parse it as a stream. */
static int file_table(struct lbm *p)
{
  uint64_t at = 0;
  for (int i = 0; i < 64; ++i) {
    uint8_t *h = file_take(p, at, 16);
    if (!h) break;
    uint64_t size = be32(h);
    const uint32_t type = be32(h + 4);
    if (size == 1) size = be64(h + 8);
    free(h);
    if (type == TAG('m', 'o', 'o', 'f') || size < 8) return 0;
    if (type == TAG('m', 'o', 'o', 'v')) {
      uint8_t *b = file_take(p, at, size);
      if (!b) return -1;
      struct span s = { b, (size_t)size }, body;
      uint32_t t;
      int found = 0;
      pthread_mutex_lock(&p->lock);
      if (box_next(&s, &t, &body) && !box_find(body, TAG('m', 'v', 'e', 'x')).p) {
        mp4_moov(p, &p->parser, body);
        /* tables of broken files point outside */
        for (int k = 0; k < 2; ++k) {
          size_t n = 0;
          for (size_t x = 0; x < p->parser.nout[k]; ++x) {
            const struct sample *v = &p->parser.out[k][x];
            if (v->size && v->size < (64u << 20) && v->off + v->size <= (uint64_t)p->total) p->parser.out[k][n++] = *v;
          }
          p->parser.nout[k] = n;
        }
        commit(p, &p->parser);
        found = p->track[VIDEO].n || p->track[AUDIO].n;
        if (found) {
          p->eos = 1;
          meta_ready(p, &p->parser);
        }
        if (!found) found = -1;
      }
      pthread_cond_broadcast(&p->cond);
      pthread_mutex_unlock(&p->lock);
      free(b);
      return found;
    }
    at += size;
  }
  return -1;
}

/* A stream is read on when less than this is ahead; a seek jumps with the index. */
static int stream_wait(struct lbm *p)
{
  const int64_t from = p->seeking ? p->target : now_us(p);
  int64_t end = INT64_MAX;
  for (int k = 0; k < 2; ++k) if (p->track[k].n) {
      const int64_t e = p->track[k].s[p->track[k].n - 1].dts;
      if (e < end) end = e;
    }
  if (end == INT64_MAX) return 0;
  const int64_t begin = p->track[VIDEO].n ? p->track[VIDEO].s[0].dts : p->track[AUDIO].s[0].dts;
  if (p->seeking && (p->target + 50000 < begin || p->target > end + 10 * SEC)) {
    const struct parser *q = &p->parser;
    size_t i = 0;
    while (i + 1 < q->nindex && q->index[i + 1].t <= p->target) ++i;
    if (q->nindex && (p->target < begin || q->index[i].t > end)) {
      for (int k = 0; k < 2; ++k) track_erase(&p->track[k], 0, p->track[k].n);
      parser_restart(&p->parser, p->feed = q->index[i].off);
      p->eos = 0;
      return 0;
    }
    if (p->target + 50000 < begin && !q->nindex && begin > SEC) {           /* from the start again */
      for (int k = 0; k < 2; ++k) track_erase(&p->track[k], 0, p->track[k].n);
      parser_restart(&p->parser, p->feed = 0);
      p->parser.aclock = 0;
      p->eos = 0;
      return 0;
    }
  }
  if (p->eos) return 1;
  /* what was played goes, once there is much of it */
  if (p->track[VIDEO].bytes + p->track[AUDIO].bytes > (128u << 20))
    for (int k = 0; k < 2; ++k) {
      size_t i = track_at(&p->track[k], from - 10 * SEC);
      while (i && i < p->track[k].n && !p->track[k].s[i].key) --i;
      track_erase(&p->track[k], 0, i < p->track[k].n ? i : 0);
    }
  return end > from + (p->started ? 40 : 3) * SEC;
}

static void lbm_unref(struct lbm *p);

static void *reader(void *arg)
{
  struct lbm *p = arg;
  uint8_t *head = NULL;
  int mode = -1;
  if (file_read(p, 0, CHUNK) && (head = file_take(p, 0, 12))) {
    struct parser probe = { 0 };
    parser_feed(p, &probe, head, 12);
    mode = probe.kind == P_BAD ? -1 : probe.kind == P_MP4 ? file_table(p) : 0;
    parser_free(&probe);
  }
  free(head);
  uint64_t burst = CHUNK;
  if (mode < 0) fail(p, 4);
  else g_host.wake();
  while (mode == 1) {                               /* from the sample table */
    pthread_mutex_lock(&p->lock);
    int64_t off;
    while (!p->quit && (p->whole || (off = file_next(p)) < 0)) pthread_cond_wait(&p->cond, &p->lock);
    const int quit = p->quit;
    if (!quit) file_evict(p);
    pthread_mutex_unlock(&p->lock);
    if (quit) break;
    const uint64_t from = (uint64_t)off / CHUNK * CHUNK;
    if (!file_read(p, from, burst)) {
      fail(p, 2);
      break;
    }
    g_host.wake();
    if (burst < 8 * CHUNK) burst *= 2;
  }
  while (mode == 0) {                               /* as a stream */
    pthread_mutex_lock(&p->lock);
    p->streaming = 1;
    p->parser.end = p->total > 0 ? (uint64_t)p->total : 0;
    while (!p->quit && p->meta && stream_wait(p)) pthread_cond_wait(&p->cond, &p->lock);
    const int quit = p->quit;
    const uint64_t from = p->feed, left = (uint64_t)p->total > from ? (uint64_t)p->total - from : 0;
    pthread_mutex_unlock(&p->lock);
    if (quit) break;
    const uint64_t n = left < CHUNK ? left : CHUNK;
    uint8_t *b = n ? file_take(p, from, n) : NULL;
    if (n && !b) {
      fail(p, 2);
      break;
    }
    pthread_mutex_lock(&p->lock);
    if (p->feed == from) {
      if (b) parser_feed(p, &p->parser, b, (size_t)n);
      p->feed += n;
      commit(p, &p->parser);
      if (!n || p->parser.kind == P_BAD) p->eos = 1;
      if (!p->meta && p->parser.have_init && (p->track[VIDEO].n || p->track[AUDIO].n)) meta_ready(p, &p->parser);
      else if (p->eos && p->meta && !p->duration) meta_ready(p, &p->parser);
    }
    for (size_t c = 0; !p->whole && c < p->feed / CHUNK && c < p->nchunk; ++c) if (p->chunk[c]) {
        free(p->chunk[c]);
        p->chunk[c] = NULL;
        p->cached--;
      }
    const int bad = p->eos && !p->meta;
    pthread_cond_broadcast(&p->cond);
    pthread_mutex_unlock(&p->lock);
    free(b);
    if (bad) {
      fail(p, 4);
      break;
    }
    g_host.wake();
  }
  lbm_unref(p);
  return NULL;
}

/* ---- pictures ---- */

/* BT.601 / BT.709 / BT.2020 to RGBA, rows bottom-up. */
static void to_rgba(const struct luna_picture *f, int step, uint8_t *out, int w, int h)
{
  const int m = f->matrix == 1 || (f->matrix == 2 && f->height >= 720) ? 1 : f->matrix == 9 || f->matrix == 10 ? 2 : 0;
  static const double kr[3] = { 0.299, 0.2126, 0.2627 }, kb[3] = { 0.114, 0.0722, 0.0593 };
  const int full = f->range == 2;
  const double ys = full ? 1.0 : 255.0 / 219.0, cs = full ? 1.0 : 255.0 / 224.0;
  const int y0 = full ? 0 : 16, cy = (int)lrint(ys * 8192), rv = (int)lrint(2 * (1 - kr[m]) * cs * 8192),
            bu = (int)lrint(2 * (1 - kb[m]) * cs * 8192),
            gv = (int)lrint(2 * (1 - kr[m]) * kr[m] / (1 - kr[m] - kb[m]) * cs * 8192),
            gu = (int)lrint(2 * (1 - kb[m]) * kb[m] / (1 - kr[m] - kb[m]) * cs * 8192);
  for (int y = 0; y < h; ++y) {
    const uint8_t *restrict sy = f->planes[0] + (ptrdiff_t)(y * step) * f->stride[0];
    const uint8_t *restrict su = f->planes[1] + (ptrdiff_t)(y * step / 2) * f->stride[1];
    const uint8_t *restrict sv = f->planes[2] + (ptrdiff_t)(y * step / 2) * f->stride[2];
    uint8_t *restrict d = out + (size_t)(h - 1 - y) * (size_t)w * 4;
#define PIXEL(X, C) do { \
      const int l = (sy[X] - y0) * cy + 4096, u = su[C] - 128, v = sv[C] - 128; \
      const int r = (l + rv * v) >> 13, g = (l - gu * u - gv * v) >> 13, b = (l + bu * u) >> 13; \
      d[x * 4] = (uint8_t)(r < 0 ? 0 : r > 255 ? 255 : r); \
      d[x * 4 + 1] = (uint8_t)(g < 0 ? 0 : g > 255 ? 255 : g); \
      d[x * 4 + 2] = (uint8_t)(b < 0 ? 0 : b > 255 ? 255 : b); \
      d[x * 4 + 3] = 255; \
    } while (0)
    if (step == 1) for (int x = 0; x < w; ++x) PIXEL(x, x >> 1);
    else for (int x = 0; x < w; ++x) PIXEL(x * step, x * step >> 1);
#undef PIXEL
  }
}

static int picture_fill(struct picture *o, const struct luna_picture *f)
{
  const int step = f->width > 2560 || f->height > 2560 ? 2 : 1;
  const int w = f->width / step, h = f->height / step;
  const size_t need = (size_t)w * (size_t)h * 4;
  if (!need) return 0;
  if (o->cap < need) {
    free(o->rgba);
    o->rgba = malloc(need);
    o->cap = o->rgba ? need : 0;
    if (!o->rgba) return 0;
  }
  o->w = w;
  o->h = h;
  to_rgba(f, step, o->rgba, w, h);
  return 1;
}

/* The access unit in the form the decoder wants; may replace *data. */
static int access_unit(const struct config *c, int key, uint8_t **data, size_t *n)
{
  if (!c->nal && !(key && c->codec == C_MPEG4)) return 1;
  size_t cap = *n + c->n + 64, at = 0, len = 0;
  uint8_t *b = NULL;
  if (!c->nal || c->nal < 4) cap += *n * 2;         /* start codes are longer than the prefixes */
  if (!(b = malloc(cap + 16))) return 0;
  if (key) {
    memcpy(b, c->data, c->n);
    len = c->n;
  }
  if (!c->nal) {
    memcpy(b + len, *data, *n);
    len += *n;
  } else while (at + (size_t)c->nal <= *n) {
      size_t size = 0;
      for (int i = 0; i < c->nal; ++i) size = size << 8 | (*data)[at + (size_t)i];
      at += (size_t)c->nal;
      if (size > *n - at || len + 4 + size > cap) break;
      memcpy(b + len, "\0\0\0\1", 4);
      memcpy(b + len + 4, *data + at, size);
      len += 4 + size;
      at += size;
    }
  memset(b + len, 0, 16);
  free(*data);
  *data = b;
  *n = len;
  return len != 0;
}

static void *video_thread(void *arg)
{
  struct lbm *p = arg;
  static const char *const names[] = { "", "h264", "hevc", "vp9", "mpeg4" };
  struct luna_video *v = NULL;
  const struct config *cfg = NULL;
  unsigned serial = 0;
  int64_t target = 0, last_dur = 33333;
  int begun = 0, flushed = 0, bad = 0;
  struct picture spare = { 0 };
  pthread_mutex_lock(&p->lock);
  for (;;) {
    if (p->quit) break;
    const struct track *t = &p->track[VIDEO];
    if (!begun || serial != p->serial) {            /* from the key picture before the target */
      if (!t->n) {
        pthread_cond_wait(&p->cond, &p->lock);
        continue;
      }
      serial = p->serial;
      target = p->target;
      begun = 1;
      flushed = 0;
      p->vdone = p->vhave = 0;
      p->vcur = NEVER;
      if (v) {
        pthread_mutex_unlock(&p->lock);
        luna_video_flush(v);
        pthread_mutex_lock(&p->lock);
        continue;
      }
    }
    if (p->nframes >= FRAMES || p->vdone) {
      pthread_cond_wait(&p->cond, &p->lock);
      continue;
    }
    size_t i;
    if (p->vcur == NEVER) {
      i = track_at(t, target);
      while (i && !(t->s[i - 1].key && t->s[i - 1].pts <= target)) --i;
      if (i) --i;
      while (i < t->n && !t->s[i].key) ++i;
      /* A source filled by scripts: the target itself may not be there yet. */
      if (i < t->n && !p->eos && track_reach(p, VIDEO, target, target + 1) <= target && t->s[i].pts > target + 100000) i = t->n;
    } else {
      i = track_at(t, p->vcur);
      /* Behind by a second: go on at the next key picture that is due. */
      if (running(p) && i < t->n && t->s[i].pts < now_us(p) - SEC) {
        size_t k = track_at(t, now_us(p));
        while (k > i && !t->s[k - 1].key) --k;
        if (k > i + 1) {
          p->dropped += (unsigned)(k - 1 - i);
          i = k - 1;
        }
      }
      if (i < t->n && i && !track_joined(&t->s[i - 1], &t->s[i]) && t->s[i - 1].dts == p->vcur &&
          t->s[i].pts > now_us(p) + SEC / 2) i = t->n;    /* a hole */
    }
    if (i < t->n && !sample_have(p, &t->s[i])) {
      p->want[VIDEO] = (int64_t)t->s[i].off;
      while (chunk_have(p, (uint64_t)p->want[VIDEO], 1)) p->want[VIDEO] = (p->want[VIDEO] / CHUNK + 1) * CHUNK;
      pthread_cond_broadcast(&p->cond);
      pthread_cond_wait(&p->cond, &p->lock);
      p->want[VIDEO] = -1;
      continue;
    }
    if (i >= t->n && (!p->eos || flushed)) {
      if (p->eos && flushed) p->vdone = 1;
      else pthread_cond_wait(&p->cond, &p->lock);
      continue;
    }
    struct sample s = { 0 };
    uint8_t *data = NULL;
    size_t n = 0;
    if (i < t->n) {
      s = t->s[i];
      data = sample_bytes(p, &s);
      n = s.size;
      p->vcur = s.dts;
      last_dur = s.dur;
      flushed = 0;
    } else flushed = 1;
    pthread_mutex_unlock(&p->lock);

    if (data) {
      if (s.cfg != cfg) {
        if (v && cfg && s.cfg->codec == cfg->codec) luna_video_send(v, NULL, 0, 0);
        else {
          luna_video_close(v);
          v = luna_video_open(names[s.cfg->codec]);
        }
        cfg = s.cfg;
      }
      if (v && access_unit(s.cfg, s.key, &data, &n)) {
        if (luna_video_send(v, data, n, s.pts) && ++bad > 200) fail(p, 3);
      }
      free(data);
    } else if (v) luna_video_send(v, NULL, 0, 0);
    struct luna_picture f;
    while (v && luna_video_receive(v, &f, flushed)) {
      bad = 0;
      pthread_mutex_lock(&p->lock);
      const int stale = p->quit || serial != p->serial;
      const int64_t now = now_us(p);
      const int late = running(p) && p->nframes && f.pts_us + last_dur < now;
      pthread_mutex_unlock(&p->lock);
      if (stale) continue;
      const int early = f.pts_us + last_dur <= target && !(flushed && !p->vhave);
      if (early && p->vcur != NEVER && !p->eos) continue;
      if (early) {
        /* the last picture of all stays, when the target lies behind it */
        pthread_mutex_lock(&p->lock);
        const struct track *tt = &p->track[VIDEO];
        const int final = tt->n && f.pts_us >= tt->s[tt->n - 1].pts;
        pthread_mutex_unlock(&p->lock);
        if (!final) continue;
      }
      if (late) {
        p->dropped++;
        continue;
      }
      if (!picture_fill(&spare, &f)) continue;
      spare.pts = f.pts_us;
      spare.dur = last_dur;
      spare.serial = serial;
      pthread_mutex_lock(&p->lock);
      while (!p->quit && p->nframes >= FRAMES && serial == p->serial) pthread_cond_wait(&p->cond, &p->lock);
      if (!p->quit && serial == p->serial) {
        const struct picture old = p->frame[p->nframes];
        p->frame[p->nframes++] = spare;
        spare = old;
        const int first = !p->vhave;
        p->vhave = 1;
        if (first || p->nframes == 1) g_host.wake();
      }
      pthread_mutex_unlock(&p->lock);
    }
    pthread_mutex_lock(&p->lock);
  }
  pthread_mutex_unlock(&p->lock);
  luna_video_close(v);
  free(spare.rgba);
  lbm_unref(p);
  return NULL;
}

/* ---- sound ---- */
enum { TAPS = 24, PHASES = 128 };

struct resampler {
  float hist[2][TAPS + 8192 + 8];
  size_t n;                        /* frames in hist */
  double at, ratio;                /* input frames per output frame */
  float table[PHASES + 1][TAPS];
};

static void resampler_set(struct resampler *r, double ratio)
{
  if (r->ratio == ratio) return;
  r->ratio = ratio;
  const double cut = ratio > 1 ? 0.95 / ratio : 0.95;
  for (int ph = 0; ph <= PHASES; ++ph) {
    double sum = 0;
    for (int i = 0; i < TAPS; ++i) {
      const double x = i - (TAPS / 2 - 1) - (double)ph / PHASES, w = 0.5 + 0.5 * cos(M_PI * x / (TAPS / 2.0 + 0.5));
      const double v = (fabs(x) < 1e-9 ? cut : sin(M_PI * x * cut) / (M_PI * x)) * (w > 0 ? w : 0);
      r->table[ph][i] = (float)v;
      sum += v;
    }
    for (int i = 0; i < TAPS; ++i) r->table[ph][i] /= (float)sum;
  }
}

static void resampler_clear(struct resampler *r)
{
  memset(r->hist, 0, sizeof r->hist);
  r->n = TAPS / 2 - 1;
  r->at = 0;
}

/* Takes n frames in; returns the frames written to out (stereo). */
static size_t resample(struct resampler *r, const float *in, size_t n, float *out, size_t cap)
{
  for (size_t i = 0; i < n; ++i) {
    r->hist[0][r->n + i] = in[i * 2];
    r->hist[1][r->n + i] = in[i * 2 + 1];
  }
  r->n += n;
  size_t k = 0;
  for (; k < cap && (size_t)r->at + TAPS <= r->n; ++k, r->at += r->ratio) {
    const size_t i = (size_t)r->at;
    const float *h = r->table[(int)((r->at - (double)i) * PHASES + 0.5)];
    float a = 0, b = 0;
    for (int x = 0; x < TAPS; ++x) {
      a += h[x] * r->hist[0][i + (size_t)x];
      b += h[x] * r->hist[1][i + (size_t)x];
    }
    out[k * 2] = a;
    out[k * 2 + 1] = b;
  }
  size_t used = (size_t)r->at;
  if (used > r->n) used = r->n;
  for (int c = 0; c < 2; ++c) memmove(r->hist[c], r->hist[c] + used, (r->n - used) * sizeof(float));
  r->n -= used;
  r->at -= (double)used;
  return k;
}

struct sound_decoder {
  const struct config *cfg;
  struct luna_aac_decoder *aac;
  cats_mpeg_audio_mp3_decoder *mp3;
  cats_native_opus_pcm_native *opus;
  int16_t s16[2048 * 8];
  double f64[1152 * 2 + 64];
  float pcm[5760 * 2];
};

static void sound_open(struct sound_decoder *d, const struct config *c)
{
  if (d->aac) luna_aac_decoder_close(d->aac);
  free(d->mp3);
  free(d->opus);
  d->aac = NULL;
  d->mp3 = NULL;
  d->opus = NULL;
  d->cfg = c;
  if (!c) return;
  if (c->codec == C_AAC) d->aac = luna_aac_decoder_open(c->data, c->n);
  else if (c->codec == C_MP3 && (d->mp3 = malloc(sizeof *d->mp3))) cats_mpeg_audio_mp3_decoder_init(d->mp3);
  else if (c->codec == C_OPUS && (d->opus = calloc(1, sizeof *d->opus)) &&
           cats_native_opus_pn_open(d->opus, c->data, c->n, 63u)) {
    free(d->opus);
    d->opus = NULL;
  }
}

/* One packet to stereo floats in d->pcm.  Returns the frames; 0 for a packet that cannot be read. */
static size_t sound_decode(struct sound_decoder *d, const uint8_t *data, size_t n, unsigned *rate)
{
  if (d->aac) {
    int r = 0, ch = 0;
    const int frames = luna_aac_decode(d->aac, data, n, d->s16, sizeof d->s16 / sizeof d->s16[0], &r, &ch);
    if (frames <= 0 || frames > 5760 || ch < 1) return 0;
    *rate = (unsigned)r;
    for (int i = 0; i < frames; ++i) {
      const int16_t *s = d->s16 + (size_t)i * (size_t)ch;
      float l, r2;
      if (ch == 1) l = r2 = s[0];
      else if (ch == 2) l = s[0], r2 = s[1];
      else {                                        /* centre, left, right, then the surrounds */
        l = 0.5f * s[0] + 0.7f * s[1];
        r2 = 0.5f * s[0] + 0.7f * s[2];
        if (ch >= 5) l += 0.5f * s[3], r2 += 0.5f * s[4];
      }
      d->pcm[i * 2] = l / 32768.0f;
      d->pcm[i * 2 + 1] = r2 / 32768.0f;
    }
    return (size_t)frames;
  }
  if (d->mp3) {
    size_t got = 0;
    cats_mpeg_audio_mp3_info h;
    if (cats_mpeg_audio_mp3_decode_frame(d->mp3, data, n, d->f64, sizeof d->f64 / sizeof d->f64[0], &got, &h)) {
      if (cats_mpeg_audio_mp3_header(data, n, &h)) return 0;
      *rate = h.rate;
      memset(d->pcm, 0, (size_t)h.frame_samples * 2 * sizeof(float));
      /* The bit reservoir is not filled yet: the decoder leaves a frame it
       * cannot read untouched, so its bytes are put there here. */
      const size_t side = 4 + 2 * (size_t)h.crc + (h.version == 3 ? h.channels == 1 ? 17 : 32 : h.channels == 1 ? 9 : 17);
      const size_t room = sizeof d->mp3->reservoir;
      size_t more = n > side ? n - side : 0, keep = d->mp3->reservoir_bytes;
      if (more > room) more = room;
      if (keep > room - more) keep = room - more;
      memmove(d->mp3->reservoir, d->mp3->reservoir + d->mp3->reservoir_bytes - keep, keep);
      memcpy(d->mp3->reservoir + keep, data + n - more, more);
      d->mp3->reservoir_bytes = keep + more;
      return h.frame_samples;
    }
    *rate = h.rate;
    const size_t frames = got / h.channels;
    for (size_t i = 0; i < frames; ++i) {
      d->pcm[i * 2] = (float)d->f64[i * h.channels];
      d->pcm[i * 2 + 1] = (float)d->f64[i * h.channels + h.channels - 1];
    }
    return frames;
  }
  if (d->opus) {
    unsigned got = 0;
    *rate = 48000;
    if (cats_native_opus_pn_packet(d->opus, data, n, -1, 0, d->pcm, 5760 * 2, &got)) return 0;
    if (d->opus->channels == 1) for (unsigned i = got; i-- > 0; ) d->pcm[i * 2] = d->pcm[i * 2 + 1] = d->pcm[i];
    return got;
  }
  return 0;
}

static void *audio_thread(void *arg)
{
  struct lbm *p = arg;
  struct sound_decoder *d = calloc(1, sizeof *d);
  struct resampler *r = calloc(1, sizeof *r);
  float *out = malloc(65536 * 2 * sizeof *out);
  unsigned serial = 0;
  int64_t target = 0;
  int begun = 0;
  pthread_mutex_lock(&p->lock);
  while (d && r && out) {
    if (p->quit) break;
    const struct track *t = &p->track[AUDIO];
    if (!sound_on(p)) {
      pthread_cond_wait(&p->cond, &p->lock);
      begun = 0;
      continue;
    }
    if (!begun || serial != p->aserial) {
      serial = p->aserial;
      target = p->atarget;
      begun = 1;
      p->acur = NEVER;
      sound_open(d, d->cfg);
      resampler_clear(r);
    }
    pthread_mutex_lock(&p->alock);
    const size_t used = p->rused;
    pthread_mutex_unlock(&p->alock);
    if (used > RING / 2 || p->adone) {
      struct timespec ts;
      clock_gettime(CLOCK_REALTIME, &ts);
      ts.tv_nsec += 50000000;
      if (ts.tv_nsec >= 1000000000) ts.tv_nsec -= 1000000000, ts.tv_sec++;
      pthread_cond_timedwait(&p->cond, &p->lock, &ts);
      continue;
    }
    size_t i;
    if (p->acur == NEVER) {                         /* a few packets early: they fill the decoder's memory */
      i = track_at(t, target - 80000);
      if (i) --i;
    } else i = track_at(t, p->acur);
    if (i < t->n && !sample_have(p, &t->s[i])) {
      p->want[AUDIO] = (int64_t)t->s[i].off;
      while (chunk_have(p, (uint64_t)p->want[AUDIO], 1)) p->want[AUDIO] = (p->want[AUDIO] / CHUNK + 1) * CHUNK;
      pthread_cond_broadcast(&p->cond);
      pthread_cond_wait(&p->cond, &p->lock);
      p->want[AUDIO] = -1;
      continue;
    }
    if (i >= t->n || t->s[i].dts > target + 40 * SEC) {
      if (i >= t->n && p->eos) p->adone = 1;
      else {
        pthread_cond_wait(&p->cond, &p->lock);
        if (p->acur == NEVER && serial == p->aserial) begun = 0;
      }
      continue;
    }
    const struct sample s = t->s[i];
    uint8_t *data = sample_bytes(p, &s);
    const double speed = p->rate;
    p->acur = s.dts;
    target = s.dts > target ? s.dts : target;
    const int64_t from = p->atarget;
    pthread_mutex_unlock(&p->lock);

    unsigned rate = 48000;
    if (d->cfg != s.cfg) sound_open(d, s.cfg);
    size_t n = data ? sound_decode(d, data, s.size, &rate) : 0;
    free(data);
    if (!n) {
      n = (size_t)(s.dur * rate / SEC);
      if (n > 5760) n = 5760;
      memset(d->pcm, 0, n * 2 * sizeof(float));
    }
    size_t skip = 0;
    int64_t pts = s.pts;
    if (s.cfg->codec == C_OPUS && (double)n < (double)s.dur * rate / 1e6 - 1)      /* it dropped the pre-skip */
      pts += s.dur - (int64_t)((double)n * 1e6 / rate);
    if (pts < from) skip = (size_t)((double)(from - pts) * rate / 1e6);
    size_t k = 0;
    if (skip < n) {
      resampler_set(r, rate * speed / RATE);
      k = resample(r, d->pcm + skip * 2, n - skip, out, 65536);
    }
    pthread_mutex_lock(&p->lock);
    size_t at = 0;
    while (at < k && !p->quit && serial == p->aserial) {
      pthread_mutex_lock(&p->alock);
      while (at < k && p->rused < RING) {
        const size_t w = (p->rhead + p->rused) % RING;
        p->ring[w * 2] = out[at * 2];
        p->ring[w * 2 + 1] = out[at * 2 + 1];
        p->rused++;
        ++at;
      }
      /* what the filter still holds back is not in the ring */
      p->rend = s.pts + s.dur - (int64_t)((double)(k - at) * speed * 1e6 / RATE) -
                (int64_t)((double)(TAPS / 2) * 1e6 / rate);
      pthread_mutex_unlock(&p->alock);
      if (at < k) {
        pthread_mutex_unlock(&p->lock);
        const struct timespec ts = { 0, 20000000 };
        nanosleep(&ts, NULL);
        pthread_mutex_lock(&p->lock);
      }
    }
  }
  pthread_mutex_unlock(&p->lock);
  if (d) sound_open(d, NULL);
  free(d);
  free(r);
  free(out);
  lbm_unref(p);
  return NULL;
}

/* ---- the interface ---- */
void lbm_init(const struct lbm_host *host) { g_host = *host; }
void lbm_allow_sound(int on) { g_sound = on; }

static void lbm_unref(struct lbm *p)
{
  pthread_mutex_lock(&p->lock);
  const int left = --p->refs;
  pthread_mutex_unlock(&p->lock);
  if (left) return;
  for (int k = 0; k < 2; ++k) {
    track_erase(&p->track[k], 0, p->track[k].n);
    free(p->track[k].s);
  }
  while (p->configs) {
    struct config *c = p->configs;
    p->configs = c->next;
    free(c->data);
    free(c);
  }
  for (size_t i = 0; i < p->nchunk; ++i) free(p->chunk[i]);
  free(p->chunk);
  free(p->whole);
  parser_free(&p->parser);
  for (int i = 0; i < SB_MAX; ++i) parser_free(&p->sb[i].parser);
  for (int i = 0; i <= FRAMES; ++i) free(p->frame[i].rgba);
  free(p->shown.rgba);
  free(p->ring);
  free(p->url);
  pthread_cond_destroy(&p->cond);
  pthread_mutex_destroy(&p->lock);
  pthread_mutex_destroy(&p->alock);
  free(p);
}

static int start(struct lbm *p, void *(*fn)(void *))
{
  pthread_t t;
  pthread_attr_t a;
  pthread_attr_init(&a);
  pthread_attr_setstacksize(&a, 8u << 20);
  pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
  pthread_mutex_lock(&p->lock);
  const int ok = !pthread_create(&t, &a, fn, p);
  if (ok) p->refs++;
  pthread_mutex_unlock(&p->lock);
  pthread_attr_destroy(&a);
  return ok;
}

struct lbm *lbm_open(const char *url)
{
  struct lbm *p = calloc(1, sizeof *p);
  if (!p) return NULL;
  p->ring = calloc(RING * 2, sizeof *p->ring);
  p->url = url ? strdup(url) : NULL;
  pthread_mutex_init(&p->lock, NULL);
  pthread_mutex_init(&p->alock, NULL);
  pthread_cond_init(&p->cond, NULL);
  p->refs = 1;
  p->total = -1;
  p->rate = p->volume = 1;
  p->want[0] = p->want[1] = -1;
  p->vcur = p->acur = NEVER;
  p->duration = url ? 0 : -1;
  p->seeking = 0;
  if (!p->ring || (url && !p->url) || !start(p, video_thread) || !start(p, audio_thread) || (url && !start(p, reader))) {
    lbm_close(p);
    return NULL;
  }
  return p;
}

void lbm_close(struct lbm *p)
{
  if (!p) return;
  mix_join(p, 0);
  pthread_mutex_lock(&p->lock);
  p->quit = 1;
  pthread_cond_broadcast(&p->cond);
  pthread_mutex_unlock(&p->lock);
  lbm_unref(p);
}

static void seek_locked(struct lbm *p, int64_t t)
{
  if (t < 0) t = 0;
  if (p->duration > 0 && t > p->duration) t = p->duration;
  p->target = t;
  p->serial++;
  p->nframes = 0;
  p->vdone = p->vhave = 0;
  p->ended = 0;
  p->stalled = 0;
  p->seeking = 1;
  clock_set(p, t);
  sound_restart(p, t);
}

void lbm_seek(struct lbm *p, double t)
{
  pthread_mutex_lock(&p->lock);
  seek_locked(p, (int64_t)(t * 1e6));
  pthread_mutex_unlock(&p->lock);
}

void lbm_play(struct lbm *p, int on)
{
  pthread_mutex_lock(&p->lock);
  const int64_t t = now_us(p);
  p->playing = on;
  if (on) p->started = 1;
  clock_set(p, t);
  p->checked = 0;
  pthread_cond_broadcast(&p->cond);
  pthread_mutex_unlock(&p->lock);
}

void lbm_set(struct lbm *p, double rate, double volume)
{
  pthread_mutex_lock(&p->lock);
  const int64_t t = now_us(p);
  const int was = sound_on(p);
  const double old = p->rate;
  p->rate = rate > 0.05 ? rate < 16 ? rate : 16 : 0.05;
  pthread_mutex_lock(&p->alock);
  p->volume = volume < 0 ? 0 : volume > 1 ? 1 : volume;
  pthread_mutex_unlock(&p->alock);
  clock_set(p, t);
  if (old != p->rate || was != sound_on(p)) sound_restart(p, t);
  pthread_mutex_unlock(&p->lock);
}

double lbm_time(struct lbm *p)
{
  pthread_mutex_lock(&p->lock);
  int64_t t = now_us(p);
  if (p->duration > 0 && t > p->duration) t = p->duration;
  pthread_mutex_unlock(&p->lock);
  return (double)t / 1e6;
}

double lbm_tick(struct lbm *p, struct lbm_state *st)
{
  double wait = -1;
  pthread_mutex_lock(&p->lock);
  const int video = p->track[VIDEO].n > 0, audio = p->track[AUDIO].n > 0;
  const double at = mono_us();
  int64_t now = now_us(p);
  const int busy = p->seeking || (p->playing && !p->ended);

  /* The clock follows the loudspeaker. */
  if (running(p) && sound_on(p)) {
    pthread_mutex_lock(&p->alock);
    const double heard = p->heard_when ? p->heard_at + (at - p->heard_when) * p->rate : NAN;
    const int fresh = p->heard_when && at - p->heard_when < 100000 && !p->align;
    pthread_mutex_unlock(&p->alock);
    if (fresh) {
      const double off = heard - (double)now;
      if (fabs(off) > 300000) sound_restart(p, now);
      else if (fabs(off) > 15000) {
        now += (int64_t)(off * 0.2);
        const int align = p->align;
        clock_set(p, now);
        p->align = align;
      }
    }
  }

  /* Is enough here to go on? */
  if (p->meta && (busy || p->checked == 0) && at - p->checked > 50000) {
    p->checked = at;
    const int64_t from = p->seeking ? p->target : now;
    int64_t r = reach(p, from, from + 6 * SEC);
    p->ahead = r == INT64_MAX ? INT64_MAX : r - from;
    if (p->duration > 0 && r != INT64_MAX && r >= p->duration - 50000) p->ahead = INT64_MAX;
  }
  if (p->seeking && p->meta) {
    const int here = p->ahead > 0;
    if (video ? p->vhave || (p->vdone && here) : here && audio) {
      p->seeking = 0;
      clock_set(p, p->target);
      now = p->target;
    }
  }
  if (p->playing && !p->seeking && !p->ended && !p->error && p->meta) {
    const int dry = p->ahead < 30000;
    if (!p->stalled && dry) {
      clock_set(p, now);
      p->stalled = 1;
      clock_set(p, now);
    } else if (p->stalled && p->ahead > (p->url ? 1000000 : 300000) && (!video || p->nframes || p->vdone)) {
      p->stalled = 0;
      clock_set(p, now);
      sound_restart(p, now);
    }
    /* The end: behind the last sample, or where the script says it is. */
    if (p->eos) {
      int64_t end = track_end(&p->track[VIDEO]);
      if (track_end(&p->track[AUDIO]) > end) end = track_end(&p->track[AUDIO]);
      if (p->duration > 0 && (p->duration < end || p->url)) end = p->duration;
      if (now >= end - 1000) {
        p->ended = 1;
        clock_set(p, now = end);
      }
    }
  }

  /* The picture that is due. */
  int take = -1;
  for (int i = 0; i < p->nframes; ++i) if (p->frame[i].pts <= now || (i == 0 && !running(p) && !p->fresh && p->shown.serial != p->serial) ||
                                           (i == 0 && !p->shown.rgba)) take = i;
  if (take >= 0) {
    if (take) p->dropped += (unsigned)take;
    const struct picture old = p->shown;
    p->shown = p->frame[take];
    struct picture used[FRAMES + 1];
    memcpy(used, p->frame, sizeof used);
    used[take] = old;
    const int left = p->nframes - take - 1;
    for (int i = 0; i < left; ++i) p->frame[i] = used[take + 1 + i];
    int k = left;
    for (int i = 0; i <= take; ++i) p->frame[k++] = used[i];
    p->nframes = left;
    p->fresh = 1;
    p->frames++;
    pthread_cond_broadcast(&p->cond);
  }
  if (running(p)) {
    if (p->nframes) wait = (double)(p->frame[0].pts - now) / p->rate / 1000.0;
    if (wait < 0 || wait > 100) wait = p->nframes && wait < 0 ? 0 : 100;
  } else if (busy) wait = 50;

  int ready = 0;
  if (p->meta) {
    const int picture = !video || (p->shown.rgba && p->shown.serial == p->serial);
    ready = !picture || p->ahead <= 0 ? 1 : p->ahead < 60000 ? 2 : p->ahead < 3 * SEC ? 3 : 4;
    if (p->seeking && ready > 1) ready = 1;
    if (p->ended) ready = 4;
  }
  if (st) {
    const struct sample *first = video ? &p->track[VIDEO].s[0] : NULL;
    *st = (struct lbm_state) {
      .ready = ready, .error = p->error, .ended = p->ended, .seeking = p->seeking, .stalled = p->stalled,
      .playing = p->playing, .idle = p->ahead == INT64_MAX || !p->url,
      .width = p->shown.rgba ? p->shown.w : first ? first->cfg->w : 0,
      .height = p->shown.rgba ? p->shown.h : first ? first->cfg->h : 0,
      .has_video = video, .has_audio = audio, .frames = p->frames, .dropped = p->dropped,
      .time = (double)now / 1e6, .duration = p->duration > 0 ? (double)p->duration / 1e6 : p->duration < 0 || !p->eos ? -1 : 0
    };
  }
  const int sound = running(p) && sound_on(p);
  pthread_cond_broadcast(&p->cond);
  pthread_mutex_unlock(&p->lock);
  mix_join(p, sound);
  return wait;
}

const unsigned char *lbm_frame(struct lbm *p, int *w, int *h)
{
  pthread_mutex_lock(&p->lock);
  const unsigned char *r = p->fresh ? p->shown.rgba : NULL;
  p->fresh = 0;
  *w = p->shown.w;
  *h = p->shown.h;
  pthread_mutex_unlock(&p->lock);
  return r;
}

const unsigned char *lbm_shown(struct lbm *p, int *w, int *h)
{
  *w = p->shown.w;                                  /* only the caller's thread changes it */
  *h = p->shown.h;
  return p->shown.rgba;
}

/* One name of a codecs="" list: 0 cannot, 1 can, 2 can but better not chosen by a script. */
static int codec_known(const char *s, size_t n)
{
  static const char *const good[] = { "avc1", "avc3", "vp9", "vp09.00", "hvc1", "hev1", "mp4a.40.2", "mp4a.40.5", "mp4a.40.02",
                                      "mp4a.40.05", "mp4a.40.29", "mp4a.67", "mp4a.6B", "mp4a.6b", "mp4a.69", "mp3", "mp4v.20", NULL };
  for (int i = 0; good[i]; ++i) {
    const size_t k = strlen(good[i]);
    if (n >= k && !strncmp(s, good[i], k) && (n == k || s[k] == '.')) return 1;
  }
  return n == 4 && !strncmp(s, "opus", 4) ? 2 : n == 4 && !strncmp(s, "Opus", 4) ? 2 : 0;
}

int lbm_supports(const char *mime, int mse)
{
  while (*mime == ' ') ++mime;
  const size_t n = strcspn(mime, "; ");
#define IS(x) (n == sizeof x - 1 && !strncasecmp(mime, x, n))
  const int mp4 = IS("video/mp4") || IS("audio/mp4") || IS("video/x-m4v") || IS("audio/x-m4a") || IS("video/quicktime");
  const int webm = IS("video/webm") || IS("audio/webm");
  const int raw = IS("audio/mpeg") || IS("audio/mp3") || IS("audio/aac");
#undef IS
  if (!mp4 && !webm && !raw) return 0;
  const char *c = strcasestr(mime + n, "codecs=");
  if (!c) return raw ? 2 : 1;
  c += 7;
  c += *c == '"' || *c == '\'';
  while (*c && *c != '"' && *c != '\'' && *c != ';') {
    c += strspn(c, " ,");
    const size_t k = strcspn(c, " ,\"';");
    if (!k) break;
    const int known = codec_known(c, k);
    if (!known || (known == 2 && mse)) return 0;
    c += k;
  }
  return 2;
}

static int buffered_track(const struct lbm *p, int k, int64_t *r, int max)
{
  const struct track *t = &p->track[k];
  int n = 0;
  for (size_t i = 0; i < t->n; ++i) {
    const struct sample *s = &t->s[i];
    if (!sample_have(p, s)) continue;
    const int joined = i && n && sample_have(p, s - 1) && track_joined(s - 1, s);
    const int64_t end = s->pts + s->dur;
    if (joined) {
      if (end > r[n * 2 - 1]) r[n * 2 - 1] = end;
      if (s->pts < r[n * 2 - 2]) r[n * 2 - 2] = s->pts;
    } else {
      if (n == max) break;
      r[n * 2] = s->pts;
      r[n * 2 + 1] = end;
      ++n;
    }
  }
  return n;
}

int lbm_buffered(struct lbm *p, int sb, double *pairs, int max)
{
  int64_t r[2][64];
  int n[2] = { 0, 0 }, out = 0;
  pthread_mutex_lock(&p->lock);
  int use[2] = { p->track[0].n > 0, p->track[1].n > 0 };
  if (sb >= 0 && sb < SB_MAX) for (int k = 0; k < 2; ++k) use[k] = p->sb[sb].kind[k];
  for (int k = 0; k < 2; ++k) if (use[k]) n[k] = buffered_track(p, k, r[k], 32);
  if (p->eos || p->ended)
    if (use[0] && use[1] && n[0] && n[1]) {         /* the shorter track counts to the end */
      const int k = r[0][n[0] * 2 - 1] < r[1][n[1] * 2 - 1] ? 0 : 1;
      if (r[!k][n[!k] * 2 - 1] - r[k][n[k] * 2 - 1] < SEC) r[k][n[k] * 2 - 1] = r[!k][n[!k] * 2 - 1];
    }
  pthread_mutex_unlock(&p->lock);
#define PAIR(a, b) do { if (out < max && (b) > (a)) { \
    pairs[out * 2] = (double)((a) < 0 ? 0 : (a)) / 1e6; pairs[out * 2 + 1] = (double)(b) / 1e6; ++out; } } while (0)
  if (use[0] && use[1]) {
    for (int i = 0, j = 0; i < n[0] && j < n[1]; ) {
      const int64_t a = r[0][i * 2] > r[1][j * 2] ? r[0][i * 2] : r[1][j * 2];
      const int64_t b = r[0][i * 2 + 1] < r[1][j * 2 + 1] ? r[0][i * 2 + 1] : r[1][j * 2 + 1];
      PAIR(a, b);
      if (r[0][i * 2 + 1] < r[1][j * 2 + 1]) ++i;
      else ++j;
    }
  } else for (int k = 0; k < 2; ++k) for (int i = 0; i < n[k]; ++i) PAIR(r[k][i * 2], r[k][i * 2 + 1]);
#undef PAIR
  return out;
}

int lbm_sb_add(struct lbm *p, const char *mime)
{
  if (!lbm_supports(mime, 1)) return -1;
  for (int i = 0; i < SB_MAX; ++i) if (!p->sb[i].used) {
      p->sb[i] = (struct source_buffer) { .used = 1, .fresh = 1 };
      return i;
    }
  return -1;
}

void lbm_sb_remove(struct lbm *p, int sb, double from, double to)
{
  if (sb < 0 || sb >= SB_MAX) return;
  const int64_t a = from < -1e12 ? NEVER + 1 : (int64_t)(from * 1e6), b = to > 1e12 ? INT64_MAX : (int64_t)(to * 1e6);
  pthread_mutex_lock(&p->lock);
  for (int k = 0; k < 2; ++k) if (p->sb[sb].kind[k]) {
      struct track *t = &p->track[k];
      size_t i = 0;
      while (i < t->n && t->s[i].pts < a) ++i;
      size_t e = i;
      while (e < t->n && t->s[e].pts < b) ++e;
      if (e > i) while (e < t->n && !t->s[e].key) ++e;       /* nothing can start inside a group */
      track_erase(t, i, e);
    }
  p->checked = 0;
  pthread_mutex_unlock(&p->lock);
}

void lbm_sb_reset(struct lbm *p, int sb)
{
  if (sb < 0 || sb >= SB_MAX) return;
  pthread_mutex_lock(&p->lock);
  parser_restart(&p->sb[sb].parser, 0);
  p->sb[sb].fresh = 1;
  pthread_mutex_unlock(&p->lock);
}

void lbm_sb_drop(struct lbm *p, int sb)
{
  if (sb < 0 || sb >= SB_MAX || !p->sb[sb].used) return;
  lbm_sb_remove(p, sb, -1e13, 1e13);
  pthread_mutex_lock(&p->lock);
  parser_free(&p->sb[sb].parser);
  memset(&p->sb[sb], 0, sizeof p->sb[sb]);
  pthread_mutex_unlock(&p->lock);
}

size_t lbm_sb_bytes(struct lbm *p, int sb)
{
  size_t n = 0;
  pthread_mutex_lock(&p->lock);
  for (int k = 0; k < 2; ++k) if (sb >= 0 && sb < SB_MAX && p->sb[sb].kind[k]) n += p->track[k].bytes;
  pthread_mutex_unlock(&p->lock);
  return n;
}

/* A run of samples replaces what was there at the same times. */
static void track_insert(struct track *t, struct sample *s, size_t n)
{
  const int64_t a = s[0].dts, b = s[n - 1].dts + s[n - 1].dur;
  size_t i = track_at(t, a - 1);
  /* a sample that ends just inside is only a rounding difference */
  size_t e = i;
  while (e < t->n && t->s[e].dts < b - 1000) ++e;
  if (e > i || (e < t->n && !t->s[e].key)) while (e < t->n && !t->s[e].key) ++e;
  track_erase(t, i, e);
  if (!grow((void **)&t->s, &t->cap, t->n + n, sizeof *s)) {
    for (size_t k = 0; k < n; ++k) free(s[k].data);
    return;
  }
  memmove(t->s + i + n, t->s + i, (t->n - i) * sizeof *s);
  memcpy(t->s + i, s, n * sizeof *s);
  t->n += n;
  for (size_t k = 0; k < n; ++k) t->bytes += s[k].size;
}

int lbm_append(struct lbm *p, int sb, const unsigned char *data, size_t n, const struct lbm_append *o)
{
  if (sb < 0 || sb >= SB_MAX || !p->sb[sb].used) return 0;
  struct source_buffer *b = &p->sb[sb];
  struct parser *q = &b->parser;
  pthread_mutex_lock(&p->lock);
  const int had = q->have_init;
  parser_feed(p, q, data, n);
  const int ok = q->kind != P_BAD;
  if (q->have_init)
    for (int k = 0; k < 2; ++k) {
      for (int i = 0; i < q->nmt; ++i) if (q->mt[i].cfg && kind_of(q->mt[i].cfg->codec) == k) b->kind[k] = 1;
      for (int i = 0; i < q->nwt; ++i) if (q->wt[i].cfg && kind_of(q->wt[i].cfg->codec) == k) b->kind[k] = 1;
      if (q->acfg && k == AUDIO) b->kind[k] = 1;
    }
  if (!had && q->have_init && p->duration < 0 && q->dur) p->duration = q->dur;
  int64_t shift = (int64_t)(o->offset * 1e6);
  const int64_t lo = (int64_t)(o->from * 1e6), hi = o->to > 1e12 ? INT64_MAX : (int64_t)(o->to * 1e6);
  if (o->sequence && b->fresh && (q->nout[0] || q->nout[1])) {
    const int64_t first = q->nout[0] ? q->out[0][0].pts : q->out[1][0].pts;
    b->group_end = b->group_end ? b->group_end - first : shift;
    b->fresh = 0;
  }
  if (o->sequence) shift = b->group_end;
  for (int k = 0; k < 2; ++k) {
    struct sample *s = q->out[k];
    size_t m = 0;
    for (size_t i = 0; i < q->nout[k]; ++i) {
      struct sample v = s[i];
      v.pts += shift;
      v.dts += shift;
      if (v.pts + v.dur <= lo || v.pts >= hi) {
        free(v.data);
        continue;
      }
      s[m++] = v;
    }
    /* runs without a jump in time */
    for (size_t i = 0; i < m; ) {
      size_t e = i + 1;
      while (e < m && s[e].dts > s[e - 1].dts && track_joined(&s[e - 1], &s[e])) ++e;
      track_insert(&p->track[k], s + i, e - i);
      i = e;
    }
    q->nout[k] = 0;
  }
  /* The player is ready when every source buffer has said what it holds. */
  int all = 0;
  for (int i = 0; i < SB_MAX; ++i) if (p->sb[i].used) {
      if (!p->sb[i].parser.have_init) all = -8;
      ++all;
    }
  if (all > 0 && (p->track[0].n || p->track[1].n)) p->meta = 1;
  p->checked = 0;
  pthread_cond_broadcast(&p->cond);
  pthread_mutex_unlock(&p->lock);
  return ok;
}

void lbm_set_duration(struct lbm *p, double d)
{
  pthread_mutex_lock(&p->lock);
  p->duration = d >= 0 && d < 1e12 ? (int64_t)(d * 1e6) : -1;
  pthread_mutex_unlock(&p->lock);
}

void lbm_end_of_stream(struct lbm *p, int on)
{
  pthread_mutex_lock(&p->lock);
  p->eos = on;
  if (!on) p->vdone = p->adone = 0;
  p->checked = 0;
  pthread_cond_broadcast(&p->cond);
  pthread_mutex_unlock(&p->lock);
}
#endif /* LB_MEDIA_IMPLEMENTATION */

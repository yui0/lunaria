/*
 * Copyright © 2026 Yuichiro Nakada / Project Lunaria
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

/*
 * Host audio for the iOS guest: the RemoteIO AudioUnit (a render callback the
 * app fills with PCM) played through ALSA, and OpenAL/AudioQueue entry points
 * that report "no device" so engines fall back cleanly.
 *
 * The render callback runs on a guest thread of its own: its runner asks
 * ios_audio_next() for work, which hands over the callback call once the sound
 * device wants more samples and writes the finished buffer when it returns.
 */

#define _GNU_SOURCE
#include <stdint.h>
#include <stdbool.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <time.h>
#include <alsa/asoundlib.h>
#ifdef __SSE2__
#include <emmintrin.h>
#endif

#include "ios_host.h"
#include "ios_objc.h"

#include "thirdparty/cats_mpeg_audio.h"

extern void arm_exec_a32_image_yield(void);

static inline void *gp(ios_va va) { return ios_gp(va); }

#define FRAMES 1024

struct unit {
    int used, initialized, running;
    uint32_t callback, refcon;            /* AURenderCallbackStruct */
    double rate;
    uint32_t channels, bits, flags;       /* stream format the app asked for */
};
#define MAX_UNITS 8
static struct unit units[MAX_UNITS];

static snd_pcm_t *pcm;
static int pcm_ready;
static uint32_t buf_list, buf_data, desc, flags_cell, timestamp, active_unit;
static int thread_started, waiting_result;

static ios_va audio_session, category, category_options;
static int session_active;
static void session_shared(ios_reg *r)
{
    if (!audio_session) {
        audio_session = ios_objc_new_object(r[0], 0);
        category = ios_objc_retain(ns_string("AVAudioSessionCategorySoloAmbient"));
    }
    r[0] = audio_session;
}
static void session_category(ios_reg *r) { r[0] = category; }
static void session_zero(ios_reg *r) { r[0] = 0; }
static void session_yes(ios_reg *r) { r[0] = 1; }
static void session_rate(ios_reg *r) { ios_ret_double(r, 44100.0); }
static void session_options(ios_reg *r) { r[0] = category_options; }
static void session_set_category(ios_reg *r)
{
    if (!r[2]) { r[0] = 0; return; }
    ios_va next = ios_objc_send(r[2], "copy", 0, 0, 0);
    ios_objc_release(NULL, category);
    category = next;
    category_options = r[1] == ios_objc_sel("setCategory:withOptions:error:") ? r[3] : 0;
    r[0] = 1;
}
static void session_set_active(ios_reg *r)
{
    session_active = (int8_t)r[2] != 0;
    if (!session_active && pcm_ready == 1) { snd_pcm_drop(pcm); snd_pcm_prepare(pcm); }
    r[0] = 1;
}
static void session_volume(ios_reg *r)
{
    /* PCM is submitted at unity gain to the system mixer. */
    float gain = 1.0f;
    memcpy(r, &gain, sizeof gain);
}
static double now_s(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + t.tv_nsec / 1e9;
}

static void open_pcm(double rate)
{
    if (pcm_ready) return;
    pcm_ready = -1;
    if (snd_pcm_open(&pcm, "default", SND_PCM_STREAM_PLAYBACK, SND_PCM_NONBLOCK) < 0) { pcm = NULL; return; }
    if (snd_pcm_set_params(pcm, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED, 2, (unsigned)rate, 1, 100000) < 0) {
        snd_pcm_close(pcm);
        pcm = NULL;
        return;
    }
    pcm_ready = 1;
}

/* ---- the runner ------------------------------------------------------------------------------------------------ */

static void audio_next(ios_reg *r)
{
    struct unit *u = &units[active_unit];
    if (waiting_result) {                                /* the callback returned: play what it wrote */
        waiting_result = 0;
        if (pcm_ready == 1) {
            const int16_t *src = gp(buf_data);
            int left = FRAMES;
            while (left > 0) {
                snd_pcm_sframes_t n = snd_pcm_writei(pcm, src + (FRAMES - left) * 2, (snd_pcm_uframes_t)left);
                if (n == -EAGAIN) break;
                if (n < 0) { if (snd_pcm_recover(pcm, (int)n, 1) < 0) break; continue; }
                left -= (int)n;
            }
        }
    }
    if (!u->running || !u->callback) { arm_exec_a32_image_yield(); r[0] = 0; return; }
    open_pcm(u->rate ? u->rate : 44100);
    if (pcm_ready == 1) {
        snd_pcm_sframes_t avail = snd_pcm_avail_update(pcm);
        if (avail < 0) snd_pcm_recover(pcm, (int)avail, 1);
        else if (avail < FRAMES) { arm_exec_a32_image_yield(); r[0] = 0; return; }
    } else {                                            /* no device: run the callback at the device's pace */
        static double next;
        double t = now_s();
        if (t < next) { arm_exec_a32_image_yield(); r[0] = 0; return; }
        next = (next && t - next < 0.1 ? next : t) + (double)FRAMES / (u->rate ? u->rate : 44100);
    }
    /* AudioBufferList {1, {channels, bytes, data}} */
    ios_wr32(buf_list, 1);
    ios_wr32(buf_list + 4, 2);
    ios_wr32(buf_list + 8, FRAMES * 4);
    ios_wr32(buf_list + 12, buf_data);
    memset(gp(buf_data), 0, FRAMES * 4);
    ios_wr32(flags_cell, 0);
    uint32_t *d = gp(desc);
    d[0] = u->callback; d[1] = u->refcon; d[2] = flags_cell; d[3] = timestamp; d[4] = 0;
    d[5] = FRAMES; d[6] = buf_list;                     /* stack arguments: inNumberFrames, ioData */
    waiting_result = 1;
    r[0] = desc;
}

void ios_audio_init(void)
{
    if (buf_list) return;
    buf_list = ios_host_data_alloc(32);
    buf_data = ios_host_data_alloc(FRAMES * 4 + 16);
    desc = ios_host_data_alloc(48);
    flags_cell = ios_host_data_alloc(16);
    timestamp = ios_host_data_alloc(64);
}


/* ---- AudioUnit ------------------------------------------------------------------------------------------------------ */

static void au_find_next(ios_reg *r)               /* AudioComponentFindNext(component, desc*): one RemoteIO */
{
    static uint32_t component;
    if (r[0]) { r[0] = 0; return; }
    if (!component) component = ios_host_data_alloc(16);
    r[0] = component;
}
static void au_new(ios_reg *r)                      /* AudioComponentInstanceNew(component, AudioUnit *) */
{
    for (uint32_t i = 1; i < MAX_UNITS; i++)
        if (!units[i].used) {
            memset(&units[i], 0, sizeof units[i]);
            units[i].used = 1;
            units[i].rate = 44100;
            units[i].channels = 2;
            units[i].bits = 16;
            ios_wr32(r[1], i);
            r[0] = 0;
            return;
        }
    r[0] = (uint32_t)-50;
}
static struct unit *unit_of(uint32_t handle) { return handle && handle < MAX_UNITS && units[handle].used ? &units[handle] : NULL; }
static void au_set_property(ios_reg *r)             /* (unit, property, scope, element, data, size) */
{
    struct unit *u = unit_of(r[0]);
    uint32_t data = ios_rd32(r[13]);
    if (!u) { r[0] = (uint32_t)-10868; return; }
    if (r[1] == 23 && data) {                        /* kAudioUnitProperty_SetRenderCallback */
        u->callback = ios_rd32(data);
        u->refcon = ios_rd32(data + 4);
        active_unit = r[0];
    } else if (r[1] == 8 && data) {                  /* kAudioUnitProperty_StreamFormat: ASBD */
        uint64_t bits = (uint64_t)ios_rd32(data + 4) << 32 | ios_rd32(data);
        double rate;
        memcpy(&rate, &bits, 8);
        if (r[2] == 1 || r[2] == 0) u->rate = rate;
        u->flags = ios_rd32(data + 12);
        u->channels = ios_rd32(data + 28);
        u->bits = ios_rd32(data + 32);
    }
    r[0] = 0;
}
static void au_get_property(ios_reg *r)             /* (unit, property, scope, element, data*, size*) */
{
    uint32_t data = ios_rd32(r[13]), size = ios_rd32(r[13] + 4);
    if (r[1] == 8 && data) {                         /* stream format: 44.1 kHz, 16-bit interleaved stereo */
        double rate = 44100;
        uint64_t bits;
        memcpy(&bits, &rate, 8);
        ios_wr32(data, (uint32_t)bits); ios_wr32(data + 4, (uint32_t)(bits >> 32));
        ios_wr32(data + 8, 0x6c70636d);      /* 'lpcm' */
        ios_wr32(data + 12, 0xc);            /* signed integer, packed */
        ios_wr32(data + 16, 4); ios_wr32(data + 20, 1); ios_wr32(data + 24, 4);
        ios_wr32(data + 28, 2); ios_wr32(data + 32, 16);
        if (size) ios_wr32(size, 40);
    } else if (data && size) {
        uint32_t n = ios_rd32(size);
        memset(gp(data), 0, n > 64 ? 64 : n);
    }
    r[0] = 0;
}
static void au_initialize(ios_reg *r) { struct unit *u = unit_of(r[0]); if (u) u->initialized = 1; r[0] = 0; }
static void au_start(ios_reg *r)
{
    struct unit *u = unit_of(r[0]);
    if (u) {
        u->running = 1;
        active_unit = r[0];
        if (!thread_started) {
            ios_audio_init();
            thread_started = 1;
            ios_host_runner_thread(audio_next);
        }
    }
    r[0] = 0;
}
static void au_stop(ios_reg *r) { struct unit *u = unit_of(r[0]); if (u) u->running = 0; r[0] = 0; }
static void au_dispose(ios_reg *r) { struct unit *u = unit_of(r[0]); if (u) u->used = 0; r[0] = 0; }
static void au_noerr(ios_reg *r) { r[0] = 0; }
static void au_fail(ios_reg *r) { r[0] = (uint32_t)-50; }
static void al_zero(ios_reg *r) { r[0] = 0; }

/* ---- OpenAL: a software mixer onto ALSA (64-bit guests; their pointers are the host's own) ------------------ */

enum { AL_BUFFER_PARAM = 0x1009, AL_LOOPING_PARAM = 0x1007, AL_GAIN_PARAM = 0x100A, AL_PITCH_PARAM = 0x1003,
       AL_POSITION_PARAM = 0x1004, AL_SOURCE_STATE_PARAM = 0x1010, AL_BUFFERS_QUEUED_PARAM = 0x1015,
       AL_BUFFERS_PROCESSED_PARAM = 0x1016, AL_SAMPLE_OFFSET_PARAM = 0x1025, AL_SEC_OFFSET_PARAM = 0x1024,
       AL_SIZE_PARAM = 0x2004, AL_FREQUENCY_PARAM = 0x2001, AL_CHANNELS_PARAM = 0x2003, AL_BITS_PARAM = 0x2002,
       AL_INITIAL = 0x1011, AL_PLAYING = 0x1012, AL_PAUSED = 0x1013, AL_STOPPED = 0x1014 };
#define AL_RATE 44100
#define AL_MAX_BUFFERS 4096
#define AL_MAX_SOURCES 256
#define AL_QUEUE 64
#define AL_INLINE 4
/* The byte-sized head wraps independently of each power-of-two ring size. */
_Static_assert(256 % AL_QUEUE == 0 && 256 % AL_INLINE == 0, "OpenAL ring size");
struct al_buffer {
    int frames, freq;
    uint8_t used, channels, bytes;
    void *pcm; /* Original U8 or native S16 samples. NULL represents silence. */
};
struct al_source {
    uint16_t state;
    uint8_t used, looping, relative, head, queued, processed;
    float gain, pitch, x, y, z;
    uint8_t stream_capacity; /* Zero selects the inline ring. */
    union {
        unsigned queue[AL_INLINE];
        unsigned *stream;
    };
    double position;                      /* frames into the current buffer */
};
static struct al_buffer al_buffers[AL_MAX_BUFFERS];
static struct al_source al_sources[AL_MAX_SOURCES];
static unsigned al_last_source;
/* IDs below each cursor are occupied. Deletion reopens the lowest hole. */
static unsigned al_next_buffer = 1, al_next_source = 1;
static float al_listener_gain = 1;
static snd_pcm_t *al_pcm;
static int al_pcm_state;                  /* 0 unopened, 1 ready, -1 unavailable */
static unsigned al_error;

static struct al_buffer *al_buffer_of(unsigned id) { return id && id < AL_MAX_BUFFERS && al_buffers[id].used ? &al_buffers[id] : NULL; }
static struct al_source *al_source_of(unsigned id) { return id && id < AL_MAX_SOURCES && al_sources[id].used ? &al_sources[id] : NULL; }

static void al_open_device(void)
{
    if (al_pcm_state) return;
    al_pcm_state = -1;
    if (snd_pcm_open(&al_pcm, "default", SND_PCM_STREAM_PLAYBACK, SND_PCM_NONBLOCK) < 0) { al_pcm = NULL; return; }
    if (snd_pcm_set_params(al_pcm, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED, 2, AL_RATE, 1, 100000) < 0) {
        snd_pcm_close(al_pcm);
        al_pcm = NULL;
        return;
    }
    al_pcm_state = 1;
}
static void alc_open_device(ios_reg *r) { al_open_device(); r[0] = 0xA1DE0001; }     /* an opaque, non-null handle */
static void alc_create_context(ios_reg *r) { r[0] = 0xA1C00001; }
static void alc_one(ios_reg *r) { r[0] = 1; }
static void alc_current_context(ios_reg *r) { r[0] = 0xA1C00001; }
static void alc_context_device(ios_reg *r) { r[0] = 0xA1DE0001; }
static void alc_get_string(ios_reg *r)
{
    static ios_va device, extensions;
    if (!device) { device = ios_strdup("Lunaria Audio"); extensions = ios_strdup(""); }
    r[0] = r[1] == 0x1005 || r[1] == 0x310 ? device : extensions;
}
static void alc_get_integerv(ios_reg *r)           /* (device, param, size, int *values) */
{
    int *out = r[3] ? gp(r[3]) : NULL;
    if (!out || !r[2]) return;
    switch (r[1]) {
    case 0x1007: out[0] = AL_RATE; break;          /* ALC_FREQUENCY */
    case 0x1008: out[0] = 60; break;               /* ALC_REFRESH */
    case 0x1010: out[0] = 1; break;                /* ALC_MONO_SOURCES */
    case 0x1011: out[0] = 255; break;              /* ALC_STEREO_SOURCES */
    case 0x1000: out[0] = 1; break;                /* ALC_MAJOR_VERSION */
    case 0x1001: out[0] = 1; break;                /* ALC_MINOR_VERSION */
    default: out[0] = 0;
    }
}
static void al_get_string(ios_reg *r)
{
    static ios_va vendor, version, renderer, extensions;
    if (!vendor) {
        vendor = ios_strdup("Lunaria"); version = ios_strdup("1.1 Lunaria"); renderer = ios_strdup("Lunaria Software Mixer");
        extensions = ios_strdup("");
    }
    r[0] = r[0] == 0xB001 ? vendor : r[0] == 0xB002 ? version : r[0] == 0xB003 ? renderer : extensions;
}
static void al_noop(ios_reg *r) { (void)r; }
static void al_error_get(ios_reg *r) { r[0] = al_error; al_error = 0; }

static void al_gen_buffers(ios_reg *r)             /* (n, ALuint *ids) */
{
    unsigned *ids = gp(r[1]);
    unsigned id = al_next_buffer;
    for (int i = 0; i < (int)r[0]; i++) {
        while (id < AL_MAX_BUFFERS && al_buffers[id].used) id++;
        if (id == AL_MAX_BUFFERS) { al_error = 0xA005; return; }
        al_buffers[id] = (struct al_buffer){ .used = 1, .channels = 1, .freq = AL_RATE };
        ids[i] = id++;
        al_next_buffer = id;
    }
}
static void al_delete_buffers(ios_reg *r)
{
    unsigned *ids = gp(r[1]);
    for (int i = 0; i < (int)r[0]; i++) {
        struct al_buffer *b = al_buffer_of(ids[i]);
        if (!b) continue;
        free(b->pcm);
        *b = (struct al_buffer){0};
        if (ids[i] < al_next_buffer) al_next_buffer = ids[i];
    }
}
static void al_is_buffer(ios_reg *r) { r[0] = al_buffer_of((unsigned)r[0]) != NULL; }
static void al_buffer_data(ios_reg *r)             /* (buffer, format, data, size, freq) */
{
    struct al_buffer *b = al_buffer_of((unsigned)r[0]);
    if (!b) { al_error = 0xA001; return; }
    int fmt = (int)r[1], size = (int)r[3];
    if (fmt < 0x1100 || fmt > 0x1103) { al_error = 0xA002; return; }
    if (size < 0) { al_error = 0xA003; return; }
    int channels = fmt < 0x1102 ? 1 : 2;
    int bytes = (fmt & 1) + 1;
    int frames = size / (channels * bytes);
    size_t length = (size_t)frames * channels * bytes;
    const uint8_t *src = length && r[2] ? gp(r[2]) : NULL;
    /* Silent PCM needs only its timing. U8 is centred on 128, S16 on zero. */
    if (src && src[0] == (bytes == 1 ? 128 : 0) && !memcmp(src, src + 1, length - 1))
        src = NULL;
    void *pcm = b->pcm;
    if (!src) {
        free(pcm);
        pcm = NULL;
    } else {
        if (!pcm || length != (size_t)b->frames * b->channels * b->bytes) {
            pcm = realloc(pcm, length);
            if (!pcm) { al_error = 0xA005; return; }
        }
#if __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
        if (bytes == 2) {
            for (size_t i = 0; i < length; i += 2)
                ((int16_t *)pcm)[i / 2] = (int16_t)(src[i] | src[i + 1] << 8);
        } else
#endif
        memcpy(pcm, src, length);
    }
    b->pcm = pcm;
    b->bytes = bytes;
    b->channels = channels;
    b->frames = frames;
    b->freq = (int)r[4] > 0 ? (int)r[4] : AL_RATE;
}
static void al_buffer_noop(ios_reg *r) { (void)r; }
static void al_get_bufferi(ios_reg *r)             /* (buffer, param, int *value) */
{
    struct al_buffer *b = al_buffer_of((unsigned)r[0]);
    if (!b || !r[2]) return;
    int *out = gp(r[2]);
    switch (r[1]) {
    case AL_SIZE_PARAM: *out = b->frames * b->channels * 2; break;
    case AL_FREQUENCY_PARAM: *out = b->freq; break;
    case AL_CHANNELS_PARAM: *out = b->channels; break;
    case AL_BITS_PARAM: *out = 16; break;
    default: *out = 0;
    }
}

static void al_gen_sources(ios_reg *r)
{
    unsigned *ids = gp(r[1]);
    unsigned id = al_next_source;
    for (int i = 0; i < (int)r[0]; i++) {
        while (id < AL_MAX_SOURCES && al_sources[id].used) id++;
        if (id == AL_MAX_SOURCES) { al_error = 0xA005; return; }
        al_sources[id] = (struct al_source){ .used = 1, .state = AL_INITIAL, .gain = 1, .pitch = 1 };
        if (id > al_last_source) al_last_source = id;
        ids[i] = id++;
        al_next_source = id;
    }
}
static void al_delete_sources(ios_reg *r)
{
    unsigned *ids = gp(r[1]);
    for (int i = 0; i < (int)r[0]; i++) {
        struct al_source *s = al_source_of(ids[i]);
        if (!s) continue;
        if (s->stream_capacity) free(s->stream);
        *s = (struct al_source){0};
        if (ids[i] < al_next_source) al_next_source = ids[i];
    }
    while (al_last_source && !al_sources[al_last_source].used) --al_last_source;
}
static void al_is_source(ios_reg *r) { r[0] = al_source_of((unsigned)r[0]) != NULL; }
static void source_set_buffer(struct al_source *s, unsigned buffer)
{
    s->head = s->processed = 0;
    s->queued = buffer != 0;
    s->position = 0;
    if (s->stream_capacity) free(s->stream);
    s->stream_capacity = 0;
    s->queue[0] = buffer;
    if (s->state != AL_PLAYING && s->state != AL_PAUSED) s->state = AL_INITIAL;
}
static void al_sourcei(ios_reg *r)                 /* (source, param, value) */
{
    struct al_source *s = al_source_of((unsigned)r[0]);
    if (!s) { al_error = 0xA001; return; }
    switch (r[1]) {
    case AL_BUFFER_PARAM: source_set_buffer(s, (unsigned)r[2]); break;
    case AL_LOOPING_PARAM: s->looping = (int)r[2] != 0; break;
    case 0x202: s->relative = (int)r[2] != 0; break;
    default: break;
    }
}
static void source_set_float(struct al_source *s, int param, float v)
{
    if (param == AL_GAIN_PARAM) s->gain = v;
    else if (param == AL_PITCH_PARAM) s->pitch = v > 0 ? v : 1;
}
static void al_sourcef(ios_reg *r)                 /* (source, param, float) */
{
    struct al_source *s = al_source_of((unsigned)r[0]);
    if (s) source_set_float(s, (int)r[1], ios_arg_float(r, 0, 2));
}
static void al_source3f(ios_reg *r)                /* (source, param, x, y, z) */
{
    struct al_source *s = al_source_of((unsigned)r[0]);
    if (!s || (int)r[1] != AL_POSITION_PARAM) return;
    s->x = ios_arg_float(r, 0, 2); s->y = ios_arg_float(r, 1, 3); s->z = ios_arg_float(r, 2, 4);
}
static void al_sourcefv(ios_reg *r)                /* (source, param, const float *) */
{
    struct al_source *s = al_source_of((unsigned)r[0]);
    if (!s || !r[2]) return;
    const float *v = gp(r[2]);
    if ((int)r[1] == AL_POSITION_PARAM) { s->x = v[0]; s->y = v[1]; s->z = v[2]; }
    else source_set_float(s, (int)r[1], v[0]);
}
static unsigned al_buffer_at(const struct al_source *s, unsigned index)
{
    unsigned slot = s->head + index;
    return s->stream_capacity ? s->stream[slot & (s->stream_capacity - 1)] : s->queue[slot % AL_INLINE];
}
static unsigned al_current_buffer(const struct al_source *s)
{
    return s->processed < s->queued ? al_buffer_at(s, s->processed) : 0;
}
static void al_get_sourcei(ios_reg *r)             /* (source, param, int *value) */
{
    struct al_source *s = al_source_of((unsigned)r[0]);
    if (!s || !r[2]) return;
    int *out = gp(r[2]);
    switch (r[1]) {
    case AL_SOURCE_STATE_PARAM: *out = s->state; break;
    case AL_BUFFERS_QUEUED_PARAM: *out = s->queued; break;
    case AL_BUFFERS_PROCESSED_PARAM: *out = s->processed; break;
    case AL_BUFFER_PARAM: *out = (int)al_current_buffer(s); break;
    case AL_LOOPING_PARAM: *out = s->looping; break;
    case AL_SAMPLE_OFFSET_PARAM: *out = (int)s->position; break;
    default: *out = 0;
    }
}
static void al_get_sourcef(ios_reg *r)             /* (source, param, float *value) */
{
    struct al_source *s = al_source_of((unsigned)r[0]);
    if (!s || !r[2]) return;
    float *out = gp(r[2]);
    struct al_buffer *b = al_buffer_of(al_current_buffer(s));
    switch (r[1]) {
    case AL_GAIN_PARAM: *out = s->gain; break;
    case AL_PITCH_PARAM: *out = s->pitch; break;
    case AL_SEC_OFFSET_PARAM: *out = b ? (float)(s->position / b->freq) : 0; break;
    default: *out = 0;
    }
}
static void al_get_source3f(ios_reg *r)            /* (source, param, float *x, *y, *z) */
{
    struct al_source *s = al_source_of((unsigned)r[0]);
    float v[3] = { s ? s->x : 0, s ? s->y : 0, s ? s->z : 0 };
    for (int i = 0; i < 3; i++) if (ios_arg(r, 2 + i)) *(float *)gp(ios_arg(r, 2 + i)) = v[i];
}
static void al_get_sourcefv(ios_reg *r)
{
    struct al_source *s = al_source_of((unsigned)r[0]);
    if (!s || !r[2]) return;
    float *out = gp(r[2]);
    if ((int)r[1] == AL_POSITION_PARAM) { out[0] = s->x; out[1] = s->y; out[2] = s->z; }
    else al_get_sourcef(r);
}
static void al_get_listenerf(ios_reg *r) { if (r[1]) *(float *)gp(r[1]) = (int)r[0] == AL_GAIN_PARAM ? al_listener_gain : 0; }
static void al_get_listener3f(ios_reg *r)
{
    for (int i = 0; i < 3; i++) if (r[1 + i]) *(float *)gp(r[1 + i]) = 0;
}
static void al_get_float(ios_reg *r) { ios_ret_float(r, 0); }
static void al_listenerf(ios_reg *r) { if ((int)r[0] == AL_GAIN_PARAM) al_listener_gain = ios_arg_float(r, 0, 1); }
static void al_listenerfv(ios_reg *r) { if ((int)r[0] == AL_GAIN_PARAM && r[1]) al_listener_gain = *(float *)gp(r[1]); }
static void source_play(struct al_source *s)
{
    if (s->state == AL_PLAYING) return;
    if (s->state == AL_STOPPED) { s->processed = 0; s->position = 0; }
    if (s->queued) s->state = AL_PLAYING;
}
static void source_pause(struct al_source *s) { if (s->state == AL_PLAYING) s->state = AL_PAUSED; }
static void source_stop(struct al_source *s) { if (s->state != AL_INITIAL) s->state = AL_STOPPED; }
static void source_rewind(struct al_source *s) { s->state = AL_INITIAL; s->processed = 0; s->position = 0; }

static void al_apply(unsigned id, void (*action)(struct al_source *))
{
    struct al_source *s = al_source_of(id);
    if (s) action(s);
}

static void al_apply_many(ios_reg *r, void (*action)(struct al_source *))
{
    const unsigned *ids = gp(r[1]);
    for (int i = 0; i < (int)r[0]; ++i) al_apply(ids[i], action);
}

static void al_source_play(ios_reg *r) { al_apply((unsigned)r[0], source_play); }
static void al_source_playv(ios_reg *r) { al_apply_many(r, source_play); }
static void al_source_pause(ios_reg *r) { al_apply((unsigned)r[0], source_pause); }
static void al_source_pausev(ios_reg *r) { al_apply_many(r, source_pause); }
static void al_source_stop(ios_reg *r) { al_apply((unsigned)r[0], source_stop); }
static void al_source_stopv(ios_reg *r) { al_apply_many(r, source_stop); }
static void al_source_rewind(ios_reg *r) { al_apply((unsigned)r[0], source_rewind); }
static void al_source_rewindv(ios_reg *r) { al_apply_many(r, source_rewind); }

static void al_drop_buffers(struct al_source *s, unsigned n)
{
    s->queued -= n;
    s->processed -= n;
    s->head += n;
}
static inline void al_copy_buffers(struct al_source *s, unsigned *ids, unsigned n)
{
    if (!s->stream_capacity) {
        for (unsigned i = 0; i < n; ++i) ids[i] = s->queue[(s->head + i) % AL_INLINE];
        return;
    }
    if (!n) return;
    if (n == 1) { *ids = al_buffer_at(s, 0); return; }
    unsigned capacity = s->stream_capacity;
    const unsigned *ring = s->stream;
    unsigned head = s->head & (capacity - 1);
    unsigned first = n < capacity - head ? n : capacity - head;
    memcpy(ids, ring + head, first * sizeof *ids);
    if (n > first) memcpy(ids + first, ring, (n - first) * sizeof *ids);
}
static unsigned al_grow_queue(struct al_source *s, unsigned capacity, unsigned needed)
{
    do capacity *= 2; while (capacity < AL_QUEUE && capacity < needed);
    unsigned *stream = malloc(capacity * sizeof *stream);
    if (!stream) { al_error = 0xA005; return 0; }
    al_copy_buffers(s, stream, s->queued);
    if (s->stream_capacity) free(s->stream);
    s->stream = stream;
    s->stream_capacity = capacity;
    s->head = 0;
    return capacity;
}
static __attribute__((noinline)) void al_append_stream(struct al_source *s, const unsigned *ids, unsigned n)
{
    unsigned capacity = s->stream_capacity ? s->stream_capacity : AL_INLINE;
    if (s->queued + n > capacity && capacity < AL_QUEUE) {
        capacity = al_grow_queue(s, capacity, s->queued + n);
        if (!capacity) return;
    }
    unsigned *ring = s->stream;
    /* Reclaim processed entries only when the batch would overflow. */
    if (s->queued + n > AL_QUEUE) {
        al_drop_buffers(s, s->processed);
        if (s->queued + n > AL_QUEUE) {
            al_error = 0xA004;
            n = AL_QUEUE - s->queued;
            if (!n) return;
        }
    }
    unsigned tail = (s->head + s->queued) & (capacity - 1);
    s->queued += n;
    if (n == 1) { ring[tail] = *ids; return; }
    unsigned first = n < capacity - tail ? n : capacity - tail;
    memcpy(ring + tail, ids, first * sizeof *ids);
    if (n > first) memcpy(ring, ids + first, (n - first) * sizeof *ids);
}
static void al_queue_buffers(ios_reg *r)           /* (source, n, const ALuint *) */
{
    struct al_source *s = al_source_of((unsigned)r[0]);
    if (!s) { al_error = 0xA001; return; }
    if ((int)r[1] <= 0) return;
    unsigned n = (unsigned)r[1];
    const unsigned *ids = gp(r[2]);
    if (!s->stream_capacity && s->queued + n <= AL_INLINE) {
        for (unsigned i = 0; i < n; ++i)
            s->queue[(s->head + s->queued + i) % AL_INLINE] = ids[i];
        s->queued += n;
        return;
    }
    al_append_stream(s, ids, n);
}
static void al_unqueue_buffers(ios_reg *r)         /* (source, n, ALuint *) */
{
    struct al_source *s = al_source_of((unsigned)r[0]);
    unsigned *ids = gp(r[2]);
    int n = (int)r[1];
    if (!s || n < 0 || n > s->processed) { al_error = 0xA004; return; }
    al_copy_buffers(s, ids, n);
    al_drop_buffers(s, n);
}

static inline void al_mix_frame(int32_t *out, const struct al_buffer *b,
                                int offset, float left, float right)
{
    int first = offset * b->channels;
    int last = first + b->channels - 1;
    int l, r;
    if (b->bytes == 1) {
        const uint8_t *pcm = b->pcm;
        l = pcm[first] - 128;
        r = pcm[last] - 128;
    } else {
        const int16_t *pcm = b->pcm;
        l = pcm[first];
        r = pcm[last];
    }
    out[0] += (int32_t)(l * left);
    out[1] += (int32_t)(r * right);
}

/* Native-rate S16. Keep the channel layout outside the sample loop. */
static void al_mix_s16(int32_t *restrict out, const int16_t *restrict pcm,
                       int frames, int channels, float left, float right)
{
    if (left != right) {
        for (int i = 0; i < frames; ++i) {
            out[2*i] += (int32_t)(pcm[i * channels] * left);
            out[2*i+1] += (int32_t)(pcm[(i + 1) * channels - 1] * right);
        }
    } else if (channels == 1) {
        for (int i = 0; i < frames; ++i) {
            int32_t sample = (int32_t)(pcm[i] * left);
            out[2*i] += sample;
            out[2*i+1] += sample;
        }
    } else if (left == 1) {
        for (int i = 0; i < 2 * frames; ++i) out[i] += pcm[i];
    } else {
        for (int i = 0; i < 2 * frames; ++i) out[i] += (int32_t)(pcm[i] * left);
    }
}

/* Return the number of output frames consumed from one source buffer. */
static int al_mix_buffer(const struct al_buffer *b, struct al_source *s, int32_t *out,
                         int frames, float left, float right)
{
    double position = s->position;
    const double step = (double)b->freq * s->pitch / AL_RATE;
    if (!b->pcm || (!left && !right)) out = NULL;
    /* Scale gain once instead of expanding U8 samples on upload. */
    if (b->bytes == 1) { left *= 256; right *= 256; }

    int start = (int)position;
    if (step == 1 && position == start) {
        int n = b->frames - start;
        if (n > frames) n = frames;
        if (out && b->bytes == 2) {
            const int16_t *pcm = (const int16_t *)b->pcm + start * b->channels;
            al_mix_s16(out, pcm, n, b->channels, left, right);
        } else if (out) {
            for (int i = 0; i < n; ++i)
                al_mix_frame(out + 2 * i, b, start + i, left, right);
        }
        s->position += n;
        return n;
    }
    int n = 0;
    while (n < frames && position < b->frames) {
        if (out) al_mix_frame(out + 2 * n, b, (int)position, left, right);
        position += step;
        ++n;
    }
    s->position = position;
    return n;
}

static unsigned al_next_playing(unsigned id)
{
    while (++id <= al_last_source)
        if (al_sources[id].used && al_sources[id].state == AL_PLAYING) return id;
    return 0;
}

/* A NULL accumulator advances playback without reading or mixing samples. */
static void al_advance(int32_t *sum, int frames)
{
    for (unsigned id = al_next_playing(0); id; id = al_next_playing(id)) {
        struct al_source *s = &al_sources[id];
        float left = s->gain * al_listener_gain, right = left;
        if (sum && (!s->relative || s->x || s->z)) {
            float pan = s->x / (fabsf(s->x) + fabsf(s->z) + 1e-6f);
            if (pan > 0) left *= 1 - pan; else right *= 1 + pan;
        }
        int f = 0;
        while (f < frames) {
            const struct al_buffer *b = al_buffer_of(al_current_buffer(s));
            if (b && s->position < b->frames) {
                f += al_mix_buffer(b, s, sum ? sum + 2 * f : NULL, frames - f, left, right);
                if (f == frames) break;
            }
            /* A queue transition consumes one silent frame, as before. */
            ++f;
            s->position = 0;
            if (s->processed < s->queued) ++s->processed;
            if (s->processed < s->queued) continue;
            if (!b || !s->looping) { s->state = AL_STOPPED; break; }
            s->processed = 0;
            if (!b->frames) break;
        }
    }
}

/* Pack the clipped S16 output into the consumed half of the S32 accumulator.
 * Read each group before writing it. ALSA consumes the resulting native bytes. */
static void al_mix_pcm(int32_t *sum, int frames)
{
    int samples = frames * 2;
    memset(sum, 0, (size_t)samples * sizeof *sum);
    al_advance(sum, frames);
    uint8_t *out = (uint8_t *)sum;
    int i = 0;
#ifdef __SSE2__
    for (; i + 8 <= samples; i += 8) {
        __m128i lo = _mm_loadu_si128((const __m128i_u *)(sum + i));
        __m128i hi = _mm_loadu_si128((const __m128i_u *)(sum + i + 4));
        _mm_storeu_si128((__m128i_u *)(out + 2*i), _mm_packs_epi32(lo, hi));
    }
#endif
    for (; i < samples; ++i) {
        int16_t sample = (int16_t)(sum[i] > 32767 ? 32767 : sum[i] < -32768 ? -32768 : sum[i]);
        memcpy(out + 2*i, &sample, sizeof sample);
    }
}

/* Shared by OpenAL S16 and AudioQueue signed PCM up to stereo S32. */
_Alignas(int32_t) static const int16_t pcm_silence[FRAMES * 4];

/* ALSA can read a single unmodified stereo span directly from the buffer.
 * Leave queue transitions, panning, resampling and clipping to the mixer. */
static const int16_t *al_direct_pcm(unsigned id, int frames)
{
    struct al_source *s = &al_sources[id];
    if (!al_listener_gain || (!s->gain && !al_next_playing(id))) {
        al_advance(NULL, frames);
        return pcm_silence;
    }
    if (s->gain != 1 || al_listener_gain != 1 || s->pitch != 1 || s->x)
        return NULL;
    const struct al_buffer *b = al_buffer_of(al_current_buffer(s));
    if (!b || b->freq != AL_RATE ||
        s->position > b->frames - frames || s->position != (int)s->position || al_next_playing(id))
        return NULL;
    if (b->pcm && (b->bytes != 2 || b->channels != 2)) return NULL;
    const int16_t *pcm = b->pcm ? (const int16_t *)b->pcm + 2 * (int)s->position : pcm_silence;
    s->position += frames;
    return pcm;
}
/* Keep the accumulator off the direct playback stack. */
static __attribute__((noinline)) snd_pcm_sframes_t al_write_mixed(int frames)
{
    int32_t out[FRAMES * 2];
    al_mix_pcm(out, frames);
    return snd_pcm_writei(al_pcm, out, (snd_pcm_uframes_t)frames);
}

static void al_pump(void)
{
    if (!al_pcm_state) return;
    unsigned first = al_next_playing(0);
    if (!first) return;
    if (al_pcm_state == -1) {                      /* no sound device: sources still play out in real time */
        static double last;
        double now = now_s();
        int frames = last ? (int)((now - last) * AL_RATE) : 0;
        if (frames > 2048) frames = 2048;
        if (frames > 0 || !last) {
            if (frames > 0) al_advance(NULL, frames);
            last = now;
        }
        return;
    }
    snd_pcm_sframes_t room = snd_pcm_avail_update(al_pcm);
    if (room < 0) { snd_pcm_recover(al_pcm, (int)room, 1); return; }
    if (room > FRAMES) room = FRAMES;
    if (room < 64) return;
    const int16_t *samples = al_direct_pcm(first, (int)room);
    snd_pcm_sframes_t n = samples ? snd_pcm_writei(al_pcm, samples, (snd_pcm_uframes_t)room)
                                 : al_write_mixed((int)room);
    if (n < 0 && n != -EAGAIN) snd_pcm_recover(al_pcm, (int)n, 1);
}


/* Output queues own their buffers until playback returns them to the client. */

/* AudioFile's packet indices count MPEG frames, not bytes or PCM samples. */
/* The longest supported Layer III frame is 1441 bytes including padding.
 * A block of 32 end offsets therefore fits in 16-bit deltas from its first. */
enum { MP3_BLOCK = 32 };
_Static_assert((MP3_BLOCK - 1) * 1441 <= UINT16_MAX, "MP3 offset range");
struct packet_block {
    uint32_t first;
    uint16_t delta[MP3_BLOCK];
};

struct audio_file {
    struct audio_file *next;
    uint32_t ref, count, max_packet, frames, rate, channels;
    uint32_t first, stride, uniform;
    struct packet_block *offset; /* Only the variable-length suffix. */
    uint8_t *data;
    size_t size;
};
static struct audio_file *files;
static struct audio_file *file_for(uint32_t ref)
{
    for (struct audio_file *f = files; f; f = f->next)
        if (f->ref == ref) return f;
    return NULL;
}
static void file_destroy(struct audio_file *f)
{
    if (f->data) munmap(f->data, f->size);
    if (f->ref) ios_free(f->ref);
    free(f->offset);
    free(f);
}
static unsigned mp3_packet_size(const uint8_t *h, unsigned *rate, unsigned *frames)
{
    static const unsigned rates[] = {44100, 48000, 32000};
    static const unsigned kbps[2][15] = {
        {0,8,16,24,32,40,48,56,64,80,96,112,128,144,160},
        {0,32,40,48,56,64,80,96,112,128,160,192,224,256,320}
    };
    unsigned version = (h[1] >> 3) & 3, br = h[2] >> 4, sr = (h[2] >> 2) & 3;
    if (h[0] != 255 || (h[1] & 0xe6) != 0xe2 || version == 1 || !br || br == 15 || sr == 3)
        return 0;
    *rate = rates[sr] >> (version == 3 ? 0 : version == 2 ? 1 : 2);
    *frames = version == 3 ? 1152 : 576;
    return (*frames / 8) * kbps[version == 3][br] * 1000 / *rate + ((h[2] >> 1) & 1);
}
static size_t mp3_tag_size(const uint8_t *header)
{
    size_t size = 10;
    for (unsigned i = 6; i < 10; i++)
        size += (size_t)(header[i] & 127) << (7 * (9-i));
    if (header[3] == 4 && (header[5] & 16)) size += 10;
    return size;
}
static int file_index_mp3(struct audio_file *f)
{
    size_t pos = 0, cap = 0;
    if (f->size >= 10 && !memcmp(f->data, "ID3", 3))
        pos = mp3_tag_size(f->data);
    while (pos+4 <= f->size) {
        const uint8_t *h = f->data + pos;
        unsigned rate, frames;
        unsigned length = mp3_packet_size(h, &rate, &frames);
        if (!length || length > f->size-pos) break;
        if (!f->count) {
            f->rate = rate; f->frames = frames; f->channels = (h[3]>>6)==3 ? 1 : 2;
            f->first = (uint32_t)pos;
            f->stride = length;
        }
        if (f->count == f->uniform && length == f->stride) {
            ++f->uniform;
        } else {
            size_t i = f->count - f->uniform;
            size_t block = i / MP3_BLOCK, slot = i % MP3_BLOCK;
            if (block == cap) {
                cap = cap ? 2 * cap : 1;
                void *grown = realloc(f->offset, cap * sizeof *f->offset);
                if (!grown) return 0;
                f->offset = grown;
            }
            struct packet_block *b = &f->offset[block];
            uint32_t end = (uint32_t)(pos + length);
            if (!slot) b->first = end;
            b->delta[slot] = (uint16_t)(end - b->first);
        }
        ++f->count;
        if (length > f->max_packet) f->max_packet = length;
        pos += length;
    }
    return f->count != 0;
}

static uint32_t packet_offset(const struct audio_file *f, uint32_t index)
{
    if (index <= f->uniform) return f->first + index * f->stride;
    uint32_t i = index - f->uniform - 1;
    const struct packet_block *b = &f->offset[i / MP3_BLOCK];
    return b->first + b->delta[i % MP3_BLOCK];
}

/* Return only complete packets. Most reads fit without a search. */
static uint32_t packet_count(const struct audio_file *f, uint32_t start,
                             uint32_t count, uint32_t capacity)
{
    if (count > f->count - start) count = f->count - start;
    uint32_t base = packet_offset(f, start);
    if (packet_offset(f, start + count) - base <= capacity) return count;
    if (start + count <= f->uniform) return capacity / f->stride;
    uint32_t lo = 0;
    while (lo + 1 < count) {
        uint32_t mid = lo + (count - lo) / 2;
        if (packet_offset(f, start + mid) - base <= capacity) lo = mid;
        else count = mid;
    }
    return lo;
}
static size_t audio_file_size(int fd, size_t limit)
{
    struct stat st;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
        (uint64_t)st.st_size > limit) return 0;
    return (size_t)st.st_size;
}

static uint8_t *audio_map(int fd, size_t size)
{
    if (!size) return NULL;
    void *data = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
    return data == MAP_FAILED ? NULL : data;
}

static void file_open_url(ios_reg *r)
{
    if (!r[0] || !r[3]) { r[0] = -50; return; }
    ios_wr32(r[3], 0);
    if (r[1] != 1) { r[0] = -54; return; }
    uint32_t path = ios_objc_send(r[0], "path", 0, 0, 0);
    char host[2048], *name = path ? ns_utf8(path) : NULL;
    int fd = name ? open(ios_host_path(name, host, sizeof host), O_RDONLY) : -1;
    if (getenv("LUNARIA_TRACE_IOS_AUDIO"))
        fprintf(stderr, "[audio] AudioFileOpenURL %s fd=%d\n", name ? name : "(null)", fd);
    free(name);
    if (fd < 0) { r[0] = -43; return; }
    struct audio_file *f = calloc(1, sizeof *f);
    if (f) {
        f->size = audio_file_size(fd, UINT32_MAX);
        f->data = audio_map(fd, f->size);
    }
    close(fd);
    if (!f || !f->data || !file_index_mp3(f)) {
        if (f) file_destroy(f);
        r[0] = 0x7479703f; return;
    }
    f->ref = ios_calloc(4);
    if (!f->ref) { file_destroy(f); r[0] = -108; return; }
    f->next = files; files = f;
    ios_wr32(r[3], f->ref);
    r[0] = 0;
}
static void file_close(ios_reg *r)
{
    struct audio_file **link = &files;
    while (*link && (*link)->ref != r[0]) link = &(*link)->next;
    if (!*link) { r[0] = -38; return; }
    struct audio_file *f = *link;
    *link = f->next; file_destroy(f); r[0] = 0;
}
static void file_property(ios_reg *r, int info)
{
    struct audio_file *f = file_for(r[0]);
    if (!f) { r[0] = -38; return; }
    uint32_t value[10] = {0}, size = 4;
    uint64_t bytes = packet_offset(f, f->count) - f->first;
    uint64_t packets = f->count;
    double rate = f->rate, duration = (double)packets*f->frames/rate;
    if (getenv("LUNARIA_TRACE_IOS_AUDIO"))
        fprintf(stderr, "[audio] AudioFile property %#x info=%d\n", (unsigned)r[1], info);
    switch (r[1]) {
    case 0x64666d74: /* dfmt */
        size = 40; memcpy(value,&rate,8); value[2] = 0x2e6d7033;
        value[5] = f->frames; value[7] = f->channels; break;
    case 0x66666d74: value[0] = 0x4d504733; break; /* ffmt */
    case 0x70737a65: case 0x706b7562: value[0] = f->max_packet; break;
    case 0x70636e74: size = 8; memcpy(value,&packets,8); break;
    case 0x62636e74: size = 8; memcpy(value,&bytes,8); break;
    case 0x646f6666: size = 8; value[0] = f->first; break;
    case 0x65647572: size = 8; memcpy(value,&duration,8); break;
    case 0x62726174: value[0] = (uint32_t)(bytes*8/duration); break;
    default: r[0] = 0x7074793f; return;
    }
    if (info) {
        if (r[3]) ios_wr32(r[3],0);
    } else {
        if (!r[2] || !r[3] || ios_rd32(r[2]) < size) { r[0] = 0x2173697a; return; }
        memcpy(gp(r[3]),value,size);
    }
    if (r[2]) ios_wr32(r[2],size);
    r[0] = 0;
}
static void file_get(ios_reg *r) { file_property(r,0); }
static void file_info(ios_reg *r) { file_property(r,1); }
static void file_packets(ios_reg *r, int bounded)
{
    struct audio_file *f = file_for(r[0]);
    uint32_t *stack = gp(r[13]);
    if (!f || !stack[2] || !stack[3]) { r[0] = -50; return; }
    uint32_t start = stack[0], count = ios_rd32(stack[2]);
    uint32_t capacity = bounded && r[2] ? ios_rd32(r[2]) : UINT32_MAX;
    uint32_t n = 0, bytes = 0;
    if (!stack[1] && start < f->count) {
        uint32_t base = packet_offset(f, start);
        n = packet_count(f, start, count, capacity);
        bytes = packet_offset(f, start + n) - base;
        if (r[3]) {
            uint32_t pos = 0;
            for (uint32_t i = 0; i < n; ++i) {
                uint32_t end = packet_offset(f, start + i + 1) - base;
                uint32_t *d = gp(r[3]+16*i);
                d[0] = pos; d[1] = d[2] = 0; d[3] = end - pos;
                pos = end;
            }
        }
        memcpy(gp(stack[3]), f->data + base, bytes);
    }
    ios_wr32(stack[2],n);
    if (r[2]) ios_wr32(r[2],bytes);
    r[0] = !n && count && (stack[1] || start >= f->count) ? (uint32_t)-39 : 0;
}
static void file_read(ios_reg *r) { file_packets(r,0); }
static void file_read_data(ios_reg *r) { file_packets(r,1); }

/* Layer III decoding on cats_mpeg_audio.h: S16 frames for the audio queue,
 * and a gapless stream (encoder delay and padding trimmed) for the file player. */
static int mp3_decode_s16(cats_mpeg_audio_mp3_decoder *dec, const uint8_t *packet, size_t bytes,
                          int16_t *out, cats_mpeg_audio_mp3_info *info)
{
    double pcm[2 * 1152];
    size_t written = 0;
    if (cats_mpeg_audio_mp3_decode_frame(dec, packet, bytes, pcm, sizeof pcm / sizeof *pcm, &written, info))
        return -1;
    for (size_t i = 0; i < written; i++) out[i] = cats_mpeg_audio__mp3_stream_s16(pcm[i]);
    return 0;
}

/* The decoder borrows its input until close. Map bundled tracks, but keep
 * a snapshot of writable files that may be truncated during playback. */
struct mp3_file {
    uint8_t *data;
    size_t mapped_size;
    cats_mpeg_audio_mp3_stream *stream;
};
static void mp3_file_close(struct mp3_file *m)
{
    if (!m) return;
    cats_mpeg_audio_mp3_stream_close(m->stream);
    if (m->mapped_size) munmap(m->data, m->mapped_size);
    else free(m->data);
    free(m);
}
static struct mp3_file *mp3_file_open(const char *path, int bundled)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    size_t size = audio_file_size(fileno(f), (1u << 29) - 1);
    struct mp3_file *m = size ? calloc(1, sizeof *m) : NULL;
    if (!m) { fclose(f); return NULL; }
    if (bundled) m->data = audio_map(fileno(f), size);
    if (m->data) m->mapped_size = size;
    else {
        m->data = malloc(size);
        if (!m->data || fread(m->data, 1, size, f) != size) goto failed;
    }
    m->stream = cats_mpeg_audio_mp3_stream_open(m->data, size);
    if (m->stream) { fclose(f); return m; }
failed:
    fclose(f);
    mp3_file_close(m);
    return NULL;
}

/* One maximum-sized MPEG Layer III packet, including padding. */
#define MP3_PACKET_MAX 1441
struct mp3_feed {
    cats_mpeg_audio_mp3_decoder decoder;
    size_t pending, tag_remaining;
    uint8_t tail[MP3_PACKET_MAX];
};

struct aq_buffer {
    struct aq_buffer *owned, *next;
    uint32_t ref, offset, length;
    uint8_t *decoded;
    size_t capacity;
    int queued;
};
struct aq_listener {
    struct aq_listener *next;
    uint32_t callback, user;
    int last_running;
};
struct output_queue {
    struct output_queue *next;
    struct aq_buffer *buffers, *head, *tail;
    struct aq_listener *listeners;
    uint64_t submitted;
    uint32_t ref, callback, user, stride, channels;
    double rate, deadline;
    float volume;
    struct mp3_feed *decoder;
    snd_pcm_format_t format;
    snd_pcm_t *device;
    int running, draining;
};
static struct output_queue *queues;
static int queue_runner;
static uint32_t queue_call;
/* The sole queue runner consumes each conversion with snd_pcm_writei
 * before moving on to the next queue. */
static uint8_t *queue_scratch;
static size_t queue_capacity;

static struct output_queue *queue_for(uint32_t ref)
{
    for (struct output_queue *q = queues; q; q = q->next)
        if (q->ref == ref) return q;
    return NULL;
}
static void queue_listener(ios_reg *r)
{
    struct output_queue *q = queue_for(r[0]);
    if (!q || !r[2]) { r[0] = -50; return; }
    if (r[1] != 0x6171726e) { r[0] = -66684; return; }
    struct aq_listener *l = calloc(1,sizeof *l);
    if (!l) { r[0] = -108; return; }
    l->callback = r[2]; l->user = r[3]; l->last_running = q->running;
    l->next = q->listeners; q->listeners = l; r[0] = 0;
}
static void queue_get_property(ios_reg *r)
{
    struct output_queue *q = queue_for(r[0]);
    if (!q || !r[2] || !r[3]) { r[0] = -50; return; }
    if (r[1] != 0x6171726e) { r[0] = -66684; return; }
    if (ios_rd32(r[3]) < 4) { r[0] = -66683; return; }
    ios_wr32(r[2],q->running); ios_wr32(r[3],4); r[0] = 0;
}
static void queue_current_time(ios_reg *r)
{
    struct output_queue *q = queue_for(r[0]);
    if (!q || !r[2]) { r[0] = -50; return; }
    double t = now_s();
    double queued = q->running ? fmax(0,q->deadline-t)*q->rate : 0;
    double frame = fmax(0,(double)q->submitted-queued);
    uint64_t host = (uint64_t)(t*1e9);
    uint8_t *stamp = gp(r[2]);
    memset(stamp,0,64);
    memcpy(stamp,&frame,8); memcpy(stamp+8,&host,8);
    ios_wr32(r[2]+56,3);
    if (r[3]) *(uint8_t *)gp(r[3]) = 0;
    r[0] = 0;
}
/* Match lrint(sample * (double)volume), including ties and the current
 * rounding mode. PCM buffers can start at an unaligned guest address. */
static void scale_s16(uint8_t *dst, const uint8_t *src, size_t bytes, double volume)
{
    size_t i = 0;
#ifdef __SSE2__
    const __m128d gain = _mm_set1_pd(volume);
    for (; i + 8 <= bytes; i += 8) {
        __m128i samples = _mm_loadl_epi64((const __m128i_u *)(src + i));
        __m128i words = _mm_srai_epi32(_mm_unpacklo_epi16(samples, samples), 16);
        __m128d lo = _mm_cvtepi32_pd(words);
        __m128d hi = _mm_cvtepi32_pd(_mm_srli_si128(words, 8));
        __m128i a = _mm_cvtpd_epi32(_mm_mul_pd(lo, gain));
        __m128i b = _mm_cvtpd_epi32(_mm_mul_pd(hi, gain));
        __m128i scaled = _mm_unpacklo_epi64(a, b);
        _mm_storel_epi64((__m128i_u *)(dst + i), _mm_packs_epi32(scaled, scaled));
    }
#endif
    for (; i < bytes; i += 2) {
        int16_t sample;
        memcpy(&sample, src + i, 2);
        sample = (int16_t)lrint(sample * volume);
        memcpy(dst + i, &sample, 2);
    }
}

/* Nonblocking writes may consume only a prefix. Bound both the scratch
 * buffer and the amount of work repeated after a short write. */
static const void *queue_samples(struct output_queue *q, const uint8_t *src, uint32_t *frames)
{
    if (q->volume == 1) return src;
    if (*frames > FRAMES) *frames = FRAMES;
    size_t bytes = (size_t)*frames * q->stride;
    /* All signed integer PCM formats encode silence as zero in either
     * byte order. Keep floating-point scaling and unsigned bias separate. */
    bool silent = q->volume == 0 && (q->format == SND_PCM_FORMAT_S16 ||
                  (snd_pcm_format_float(q->format) == 0 && snd_pcm_format_signed(q->format) > 0));
    if (silent && bytes <= sizeof pcm_silence) return pcm_silence;
    if (bytes > queue_capacity) {
        uint8_t *data = realloc(queue_scratch, bytes);
        if (!data) return NULL;
        queue_scratch = data;
        queue_capacity = bytes;
    }
    if (silent || (q->volume == 0 && q->format == SND_PCM_FORMAT_U8))
        return memset(queue_scratch, silent ? 0 : 128, bytes);
    if (q->format == SND_PCM_FORMAT_S16) {
        scale_s16(queue_scratch, src, bytes, q->volume);
        return queue_scratch;
    }
    if (snd_pcm_format_float(q->format) > 0) {
        bool swap = q->format != SND_PCM_FORMAT_FLOAT;
        for (size_t i = 0; i < bytes; i += 4) {
            uint32_t word;
            float sample;
            memcpy(&word, src + i, 4);
            if (swap) word = __builtin_bswap32(word);
            memcpy(&sample, &word, 4);
            sample *= q->volume;
            memcpy(&word, &sample, 4);
            if (swap) word = __builtin_bswap32(word);
            memcpy(queue_scratch + i, &word, 4);
        }
        return queue_scratch;
    }
    unsigned width = snd_pcm_format_physical_width(q->format) / 8;
    unsigned bits = snd_pcm_format_width(q->format);
    bool big = snd_pcm_format_big_endian(q->format) > 0;
    uint32_t bias = UINT32_C(1) << (bits - 1);
    uint32_t sign = snd_pcm_format_signed(q->format) > 0 ? bias : 0;
    for (size_t off = 0; off < bytes; off += width) {
        uint32_t value = 0;
        for (unsigned i = 0; i < width; i++)
            value |= (uint32_t)src[off+i] << (8*(big ? width-i-1 : i));
        int64_t sample = (int64_t)((value ^ sign) & (bias*2u-1)) - bias;
        value = (uint32_t)(llrint(sample * (double)q->volume) + bias) ^ sign;
        for (unsigned i = 0; i < width; i++)
            queue_scratch[off+i] = (uint8_t)(value >> (8*(big ? width-i-1 : i)));
    }
    return queue_scratch;
}
static void queue_parameter(ios_reg *r)
{
    struct output_queue *q = queue_for(r[0]);
    if (!q || r[1] != 1) { r[0] = -66684; return; }
    float value;
    memcpy(&value, r+2, 4);
    q->volume = fminf(1, fmaxf(0, value));
    r[0] = 0;
}
static void queue_next(ios_reg *r)
{
    double now = now_s();
    for (struct output_queue *q = queues; q; q = q->next) {
        for (struct aq_listener *l = q->listeners; l; l = l->next) {
            if (l->last_running == q->running) continue;
            l->last_running = q->running;
            uint32_t *call = gp(queue_call);
            call[0] = l->callback; call[1] = l->user; call[2] = q->ref; call[3] = 0x6171726e;
            r[0] = queue_call;
            return;
        }
        struct aq_buffer *b = q->head;
        if (!q->running || !b || now < q->deadline) continue;
        uint32_t bytes = b->length;
        uint32_t frames = (bytes - b->offset) / q->stride;
        snd_pcm_sframes_t n = frames;
        if (q->device && frames) {
            const uint8_t *src = q->decoder ? b->decoded : gp(b->ref + 28);
            const void *samples = queue_samples(q, src + b->offset, &frames);
            if (!samples) continue;
            n = snd_pcm_writei(q->device, samples, frames);
            if (n == -EAGAIN) continue;
            if (n < 0) {
                if (snd_pcm_recover(q->device, (int)n, 1) < 0) {
                    snd_pcm_close(q->device);
                    q->device = NULL;
                }
                continue;
            }
        }
        b->offset += (uint32_t)n * q->stride;
        q->submitted += n;
        q->deadline = now + (double)n / q->rate;
        if (b->offset < bytes) continue;
        q->head = b->next;
        if (!q->head) {
            q->tail = NULL;
            if (q->draining) q->running = q->draining = 0;
        }
        b->queued = 0;
        uint32_t *call = gp(queue_call);
        call[0] = q->callback; call[1] = q->user; call[2] = q->ref; call[3] = b->ref;
        r[0] = queue_call;
        return;
    }
    arm_exec_a32_image_yield();
    r[0] = 0;
}
static void queue_new(ios_reg *r)
{
    uint32_t out = ios_rd32(r[13]+8);
    if (!r[0] || !r[1] || !out) { r[0] = -50; return; }
    ios_wr32(out, 0);
    uint32_t *asbd = gp(r[0]);
    double rate;
    memcpy(&rate, asbd, sizeof rate);
    uint32_t flags = asbd[3], stride = asbd[6], channels = asbd[7], bits = asbd[8];
    snd_pcm_format_t format = snd_pcm_build_linear_format(bits, channels ? stride*8/channels : 0,
                                                          !(flags & 4), !!(flags & 2));
    if ((flags & 1) && bits == 32) format = flags & 2 ? SND_PCM_FORMAT_FLOAT_BE : SND_PCM_FORMAT_FLOAT_LE;
    int compressed = asbd[2] == 0x2e6d7033;
    if (compressed) { format = SND_PCM_FORMAT_S16; stride = 2 * channels; }
    if ((!compressed && asbd[2] != 0x6c70636d) || !(rate > 0) || !channels || !stride || stride/channels > 4 ||
        stride % channels || (flags & 32) || format == SND_PCM_FORMAT_UNKNOWN ||
        snd_pcm_format_physical_width(format) != (int)(stride / channels * 8)) {
        r[0] = 0x666d743f; return;
    }
    struct output_queue *q = calloc(1, sizeof *q);
    if (!q || !(q->ref = ios_calloc(4))) { free(q); r[0] = -108; return; }
    if (compressed) {
        if (channels > 2 || rate > UINT32_MAX) {
            ios_free(q->ref); free(q); r[0] = 0x666d743f; return;
        }
        q->decoder = calloc(1, sizeof *q->decoder);
        if (!q->decoder) { ios_free(q->ref); free(q); r[0] = -108; return; }
        cats_mpeg_audio_mp3_decoder_init(&q->decoder->decoder);
    }
    q->volume = 1; q->format = format;
    q->callback = r[1]; q->user = r[2]; q->rate = rate; q->stride = stride; q->channels = channels;
    if (!snd_pcm_open(&q->device, "default", SND_PCM_STREAM_PLAYBACK, SND_PCM_NONBLOCK)) {
        if (snd_pcm_set_params(q->device, format, SND_PCM_ACCESS_RW_INTERLEAVED, channels, (unsigned)rate, 1, 80000) < 0) {
            snd_pcm_close(q->device); q->device = NULL;
        }
    }
    q->next = queues; queues = q;
    ios_wr32(out, q->ref);
    r[0] = 0;
}
static void queue_alloc(ios_reg *r)
{
    struct output_queue *q = queue_for(r[0]);
    if (!q || !r[2] || !r[1] || r[1] > UINT32_MAX - 28) { r[0] = -50; return; }
    struct aq_buffer *b = calloc(1, sizeof *b);
    if (!b || !(b->ref = ios_calloc(28 + r[1]))) { free(b); r[0] = -108; return; }
    ios_wr32(b->ref, r[1]);
    ios_wr32(b->ref + 4, b->ref + 28);
    b->owned = q->buffers; q->buffers = b;
    ios_wr32(r[2], b->ref);
    r[0] = 0;
}
static uint32_t queue_decode_mp3(struct output_queue *q, struct aq_buffer *b,
                                 const uint8_t *input, size_t size)
{
    /* Commit stream state only after this buffer has been accepted. */
    struct mp3_feed feed = *q->decoder;
    size_t used = 0;
    while (size) {
        size_t copy = sizeof feed.tail - feed.pending;
        if (copy > size) copy = size;
        memcpy(feed.tail + feed.pending, input, copy);
        feed.pending += copy;
        input += copy;
        size -= copy;

        size_t pos = 0;
        while (feed.pending - pos >= 4) {
            const uint8_t *packet = feed.tail + pos;
            size_t available = feed.pending - pos;
            if (!feed.tag_remaining && !memcmp(packet, "ID3", 3)) {
                if (available < 10) break;
                feed.tag_remaining = mp3_tag_size(packet);
            }
            if (feed.tag_remaining) {
                size_t skip = feed.tag_remaining < available ? feed.tag_remaining : available;
                feed.tag_remaining -= skip;
                pos += skip;
                continue;
            }
            unsigned rate, frames;
            unsigned bytes = mp3_packet_size(packet, &rate, &frames);
            if (!bytes) { pos++; continue; }
            if (bytes > feed.pending - pos) break;
            if (rate != (unsigned)q->rate || ((packet[3] >> 6) == 3 ? 1u : 2u) != q->channels)
                return 0x64617461;
            size_t needed = frames * q->stride;
            if (needed > UINT32_MAX - used) return -108;
            if (b->capacity - used < needed) {
                size_t capacity = b->capacity <= UINT32_MAX / 2 ? b->capacity * 2 : UINT32_MAX;
                if (capacity < used + needed) capacity = used + needed;
                void *data = realloc(b->decoded, capacity);
                if (!data) return -108;
                b->decoded = data; b->capacity = capacity;
            }
            if (!mp3_decode_s16(&feed.decoder, packet, bytes, (int16_t *)(b->decoded + used), NULL))
                used += needed;
            pos += bytes;
        }
        feed.pending -= pos;
        memmove(feed.tail, feed.tail + pos, feed.pending);
    }
    *q->decoder = feed;
    b->length = (uint32_t)used;
    return 0;
}

static void queue_enqueue(ios_reg *r)
{
    struct output_queue *q = queue_for(r[0]);
    struct aq_buffer *b = q ? q->buffers : NULL;
    while (b && b->ref != r[1]) b = b->owned;
    if (!b || b->queued) { r[0] = -66687; return; }
    uint32_t bytes = ios_rd32(b->ref+8);
    if (!bytes || bytes > ios_rd32(b->ref) || (!q->decoder && bytes % q->stride)) { r[0] = -50; return; }
    b->length = bytes;
    if (q->decoder) {
        uint32_t status = queue_decode_mp3(q, b, gp(b->ref+28), bytes);
        if (status) { r[0] = status; return; }
    }
    b->queued = 1; b->offset = 0; b->next = NULL;
    if (q->tail) q->tail->next = b;
    else q->head = b;
    q->tail = b;
    r[0] = 0;
}
static void queue_prime(ios_reg *r)
{
    struct output_queue *q = queue_for(r[0]);
    if (!q) { r[0] = -50; return; }
    /* LPCM buffers are already decoded. Count the frames ready at the output. */
    uint64_t frames = 0;
    for (struct aq_buffer *b = q->head; b; b = b->next)
        frames += (b->length - b->offset) / q->stride;
    if (r[1] && frames > r[1]) frames = r[1];
    if (r[2]) ios_wr32(r[2], frames > UINT32_MAX ? UINT32_MAX : (uint32_t)frames);
    r[0] = 0;
}
static void queue_start(ios_reg *r)
{
    struct output_queue *q = queue_for(r[0]);
    if (!q) { r[0] = -50; return; }
    if (!queue_runner) {
        if (!queue_call) queue_call = ios_host_data_alloc(36);
        if (!queue_call || ios_host_runner_thread(queue_next) < 0) { r[0] = -108; return; }
        queue_runner = 1;
    }
    q->running = 1; q->draining = 0;
    q->deadline = now_s();
    r[0] = 0;
}
static void queue_clear(struct output_queue *q)
{
    for (struct aq_buffer *b = q->head; b; b = b->next) b->queued = 0;
    q->submitted = 0;
    q->head = q->tail = NULL;
    if (q->decoder) {
        cats_mpeg_audio_mp3_decoder_init(&q->decoder->decoder);
        q->decoder->pending = q->decoder->tag_remaining = 0;
    }
    if (q->device) { snd_pcm_drop(q->device); snd_pcm_prepare(q->device); }
}
static void queue_stop(ios_reg *r)
{
    struct output_queue *q = queue_for(r[0]);
    if (!q) { r[0] = -50; return; }
    if (!r[1] && q->head) q->draining = 1;
    else { q->running = q->draining = 0; queue_clear(q); }
    r[0] = 0;
}
static void queue_pause(ios_reg *r)
{
    struct output_queue *q = queue_for(r[0]);
    if (!q) { r[0] = -50; return; }
    q->running = 0; r[0] = 0;
}
static void queue_reset(ios_reg *r)
{
    struct output_queue *q = queue_for(r[0]);
    if (!q) { r[0] = -50; return; }
    queue_clear(q); r[0] = 0;
}
static void queue_dispose(ios_reg *r)
{
    struct output_queue **link = &queues;
    while (*link && (*link)->ref != r[0]) link = &(*link)->next;
    if (!*link) { r[0] = -50; return; }
    struct output_queue *q = *link;
    *link = q->next;
    free(q->decoder);
    if (q->device) snd_pcm_close(q->device);
    while (q->listeners) {
        struct aq_listener *next = q->listeners->next; free(q->listeners); q->listeners = next;
    }
    while (q->buffers) {
        struct aq_buffer *b = q->buffers;
        q->buffers = b->owned; ios_free(b->ref); free(b->decoded); free(b);
    }
    if (!queues) {
        free(queue_scratch);
        queue_scratch = NULL;
        queue_capacity = 0;
    }
    ios_free(q->ref); free(q); r[0] = 0;
}
struct player {
    struct player *next;
    uint32_t object, delegate, url;
    struct mp3_file *decoder;
    snd_pcm_t *pcm;
    long rate;
    int channels, playing, loops, remaining, prepared;
    float volume;
    double deadline;
    int16_t samples[4096];
    size_t count, offset;
};
static struct player *players;
static struct player *player_get(uint32_t object)
{
    for (struct player *p = players; p; p = p->next)
        if (p->object == object) return p;
    return NULL;
}
static void player_init(ios_reg *r)
{
    uint32_t path = ios_objc_send(r[2], "path", 0, 0, 0);
    char host[2048], *name = path ? ns_utf8(path) : NULL;
    struct player *p = calloc(1, sizeof *p);
    char absolute[1024];
    if (p && name && !ios_host_absolute(name, absolute)) {
        const char *bundle = ios_host_bundle_virtual();
        size_t n = strlen(bundle);
        int bundled = !strncmp(absolute, bundle, n) && absolute[n] == '/';
        p->decoder = mp3_file_open(ios_host_path(absolute, host, sizeof host), bundled);
    }
    if (!p || !name || !p->decoder) {
        free(p); free(name); r[0] = 0; return;
    }
    p->rate = p->decoder->stream->rate;
    p->channels = p->decoder->stream->channels;
    free(name);
    p->object = r[0]; p->url = ios_objc_retain(r[2]); p->volume = 1;
    p->next = players; players = p;
}
static void player_prepare(ios_reg *r)
{
    struct player *p = player_get(r[0]);
    if (!p) { r[0] = 0; return; }
    if (!p->prepared && !snd_pcm_open(&p->pcm,"default",SND_PCM_STREAM_PLAYBACK,SND_PCM_NONBLOCK)) {
        if (snd_pcm_set_params(p->pcm,SND_PCM_FORMAT_S16,SND_PCM_ACCESS_RW_INTERLEAVED,
                               p->channels,p->rate,1,120000) < 0) {
            snd_pcm_close(p->pcm); p->pcm = NULL;
        }
    }
    p->prepared = 1; r[0] = 1;
}
static void player_play(ios_reg *r)
{
    struct player *p = player_get(r[0]);
    player_prepare(r);
    if (!p || p->playing) return;
    p->playing = 1; p->remaining = p->loops; p->deadline = now_s();
}
static void player_pause(ios_reg *r)
{
    struct player *p = player_get(r[0]);
    if (p) p->playing = 0;
}
static void player_stop(ios_reg *r)
{
    struct player *p = player_get(r[0]);
    if (!p) return;
    p->playing = p->prepared = 0;
    if (p->pcm) { snd_pcm_close(p->pcm); p->pcm = NULL; }
}
static void player_dealloc(ios_reg *r)
{
    struct player **link = &players;
    while (*link && (*link)->object != r[0]) link = &(*link)->next;
    if (*link) {
        struct player *p = *link;
        *link = p->next;
        if (p->pcm) snd_pcm_close(p->pcm);
        mp3_file_close(p->decoder); ios_objc_release(NULL,p->url); free(p);
    }
    ios_free(r[0]-8);
}
static void player_time(ios_reg *r)
{
    struct player *p = player_get(r[0]);
    double t = 0;
    if (p) {
        uint64_t frame;
        if (r[1] == ios_objc_sel("duration")) {
            frame = p->decoder->stream->total_frames;
        } else {
            uint64_t queued = (p->count - p->offset) / p->channels;
            frame = p->decoder->stream->position > queued ? p->decoder->stream->position - queued : 0;
        }
        t = (double)frame / p->rate;
    }
    ios_ret_double(r,t);
}
static void player_seek(ios_reg *r)
{
    struct player *p = player_get(r[0]);
    double t;
    memcpy(&t,r+2,8);
    double target = p ? fmax(0, t) * p->rate : 0;
    if (p && isfinite(t) && target < 0x1p64) {
        /* Decode up to the target; the delay is dropped as in playback. */
        cats_mpeg_audio_mp3_stream_seek(p->decoder->stream, (uint64_t)target);
        p->count = p->offset = 0; p->deadline = now_s();
        if (p->pcm) { snd_pcm_drop(p->pcm); snd_pcm_prepare(p->pcm); }
    }
}
static void player_property(ios_reg *r)
{
    struct player *p = player_get(r[0]);
    if (!p) { r[0] = 0; return; }
    if (r[1] == ios_objc_sel("setDelegate:")) p->delegate = r[2];
    else if (r[1] == ios_objc_sel("delegate")) r[0] = p->delegate;
    else if (r[1] == ios_objc_sel("setNumberOfLoops:")) p->remaining = p->loops = (int32_t)r[2];
    else if (r[1] == ios_objc_sel("numberOfLoops")) r[0] = p->loops;
    else if (r[1] == ios_objc_sel("setVolume:")) {
        float v; memcpy(&v,r+2,4); p->volume = fmaxf(0,fminf(1,v));
    } else if (r[1] == ios_objc_sel("volume")) memcpy(r,&p->volume,4);
    else if (r[1] == ios_objc_sel("url")) r[0] = p->url;
    else r[0] = p->playing;
}
void ios_audio_pump(void)
{
    al_pump();
    double now = now_s();
    for (struct player *p = players; p; p = p->next) {
        if (!p->playing || (!p->pcm && now < p->deadline)) continue;
        if (p->offset == p->count) {
            size_t frames = cats_mpeg_audio_mp3_stream_read_s16(p->decoder->stream,
                sizeof p->samples / sizeof *p->samples / p->channels, p->samples);
            p->count = frames * p->channels; p->offset = 0;
            if (!frames) {
                int finished = p->decoder->stream->at_end;
                cats_mpeg_audio_mp3_stream_rewind(p->decoder->stream);
                if (finished && p->remaining) {
                    if (p->remaining > 0) p->remaining--;
                    continue;
                }
                p->playing = 0;
                uint32_t sel = ios_objc_sel("audioPlayerDidFinishPlaying:successfully:");
                if (p->delegate && ios_objc_responds(ios_objc_isa(p->delegate),sel))
                    ios_objc_send_sel(p->delegate,sel,p->object,finished);
                return;
            }
            if (p->volume != 1)
                for (size_t i=0; i<p->count; i++) p->samples[i]=(int16_t)lrintf(p->samples[i]*p->volume);
        }
        size_t frames = (p->count-p->offset)/p->channels;
        if (p->pcm) {
            snd_pcm_sframes_t n = snd_pcm_writei(p->pcm,p->samples+p->offset,frames);
            if (n < 0) {
                if (n != -EAGAIN) snd_pcm_recover(p->pcm,(int)n,1);
                continue;
            }
            frames = (size_t)n;
        }
        p->offset += frames*p->channels;
        p->deadline = fmax(now-0.1,p->deadline) + (double)frames/p->rate;
    }
}
void ios_audio_register(void)
{
    static const struct ios_method session_methods[] = {
        { "AVAudioPlayer", "-initWithContentsOfURL:error:", player_init },
        { "AVAudioPlayer", "-prepareToPlay", player_prepare },
        { "AVAudioPlayer", "-play", player_play },
        { "AVAudioPlayer", "-stop", player_stop },
        { "AVAudioPlayer", "-pause", player_pause },
        { "AVAudioPlayer", "-currentTime", player_time },
        { "AVAudioPlayer", "-duration", player_time },
        { "AVAudioPlayer", "-setCurrentTime:", player_seek },
        { "AVAudioPlayer", "-dealloc", player_dealloc },
        { "AVAudioPlayer", "-delegate", player_property },
        { "AVAudioPlayer", "-setDelegate:", player_property },
        { "AVAudioPlayer", "-numberOfLoops", player_property },
        { "AVAudioPlayer", "-setNumberOfLoops:", player_property },
        { "AVAudioPlayer", "-volume", player_property },
        { "AVAudioPlayer", "-setVolume:", player_property },
        { "AVAudioPlayer", "-url", player_property },
        { "AVAudioPlayer", "-isPlaying", player_property },
        { "AVAudioSession", "+sharedInstance", session_shared },
        { "AVAudioSession", "-category", session_category },
        { "AVAudioSession", "-categoryOptions", session_options },
        { "AVAudioSession", "-setCategory:error:", session_set_category },
        { "AVAudioSession", "-setCategory:withOptions:error:", session_set_category },
        { "AVAudioSession", "-setActive:error:", session_set_active },
        { "AVAudioSession", "-outputVolume", session_volume },
        { "AVAudioSession", "-isOtherAudioPlaying", session_zero }, { "AVAudioSession", "-secondaryAudioShouldBeSilencedHint", session_zero },
        { "AVAudioSession", "-setPreferredSampleRate:error:", session_yes }, { "AVAudioSession", "-setPreferredIOBufferDuration:error:", session_yes },
        { "AVAudioSession", "-sampleRate", session_rate },
    };
    ios_objc_add_methods(session_methods, sizeof session_methods / sizeof *session_methods);
    static const char *const names[] = {
        "_AudioComponentFindNext", "_AudioComponentInstanceNew", "_AudioUnitSetProperty", "_AudioUnitGetProperty",
        "_AudioUnitInitialize", "_AudioUnitUninitialize", "_AudioOutputUnitStart", "_AudioOutputUnitStop",
        "_AudioComponentInstanceDispose", "_AudioUnitRender",
        "_AudioQueueAddPropertyListener", "_AudioQueueGetProperty", "_AudioQueueGetCurrentTime",
        "_AudioQueuePrime", "_AudioQueueSetParameter", "_AudioQueueAllocateBuffer", "_AudioQueueEnqueueBuffer", "_AudioQueueStart", "_AudioQueueStop",
        "_AudioQueuePause", "_AudioQueueReset", "_AudioQueueDispose", "_AudioQueueNewOutput", "_AudioFileOpenWithCallbacks", "_AudioFileClose", "_AudioFileGetProperty",
        "_AudioFileGetPropertyInfo", "_AudioFileReadPacketData", "_AudioFileReadPackets", "_AudioFileOpenURL",
    };
    static const ios_host_fn_t fns[] = {
        au_find_next, au_new, au_set_property, au_get_property,
        au_initialize, au_noerr, au_start, au_stop,
        au_dispose, au_noerr,
        queue_listener, queue_get_property, queue_current_time,
        queue_prime, queue_parameter, queue_alloc, queue_enqueue, queue_start, queue_stop,
        queue_pause, queue_reset, queue_dispose, queue_new, au_fail, file_close, file_get,
        file_info, file_read_data, file_read, file_open_url,
    };
    ios_host_add_functions(names, fns, sizeof names / sizeof *names);
    if (ios_guest64) {
        static const char *const al_names[] = {
            "_alcOpenDevice", "_alcCloseDevice", "_alcCreateContext", "_alcDestroyContext", "_alcMakeContextCurrent",
            "_alcGetCurrentContext", "_alcGetContextsDevice", "_alcProcessContext", "_alcSuspendContext", "_alcGetString",
            "_alcGetIntegerv", "_alcGetError", "_alcIsExtensionPresent", "_alGetString", "_alGetError", "_alIsExtensionPresent",
            "_alGetEnumValue", "_alGetProcAddress", "_alEnable", "_alDisable", "_alDistanceModel", "_alDopplerFactor", "_alSpeedOfSound",
            "_alGenBuffers", "_alDeleteBuffers", "_alIsBuffer", "_alBufferData", "_alBufferi", "_alBufferf", "_alGetBufferi",
            "_alGenSources", "_alDeleteSources", "_alIsSource", "_alSourcei", "_alSourcef", "_alSource3f", "_alSourcefv",
            "_alGetSourcei", "_alGetSourcef", "_alListenerf", "_alListenerfv", "_alListener3f", "_alListeneri",
            "_alGetSource3f", "_alGetSourcefv", "_alGetListenerf", "_alGetListener3f", "_alGetListenerfv", "_alGetListeneri",
            "_alGetFloat", "_alGetInteger", "_alGetBoolean", "_alGetDouble", "_alGetBufferf", "_alSourceiv", "_alSource3i",
            "_alListener3i", "_alListeneriv", "_alListeneri_", "_alBufferiv", "_alBuffer3f", "_alBuffer3i", "_alBufferfv",
            "_alSourcePlay", "_alSourcePlayv", "_alSourcePause", "_alSourcePausev", "_alSourceStop", "_alSourceStopv",
            "_alSourceRewind", "_alSourceRewindv", "_alSourceQueueBuffers", "_alSourceUnqueueBuffers",
        };
        static const ios_host_fn_t al_fns[] = {
            alc_open_device, al_noop, alc_create_context, al_noop, alc_one,
            alc_current_context, alc_context_device, al_noop, al_noop, alc_get_string,
            alc_get_integerv, al_zero, al_zero, al_get_string, al_error_get, al_zero,
            al_zero, al_zero, al_noop, al_noop, al_noop, al_noop, al_noop,
            al_gen_buffers, al_delete_buffers, al_is_buffer, al_buffer_data, al_buffer_noop, al_buffer_noop, al_get_bufferi,
            al_gen_sources, al_delete_sources, al_is_source, al_sourcei, al_sourcef, al_source3f, al_sourcefv,
            al_get_sourcei, al_get_sourcef, al_listenerf, al_listenerfv, al_noop, al_noop,
            al_get_source3f, al_get_sourcefv, al_get_listenerf, al_get_listener3f, al_get_listenerf, al_zero,
            al_get_float, al_zero, al_zero, al_get_float, al_buffer_noop, al_noop, al_noop,
            al_noop, al_noop, al_noop, al_noop, al_noop, al_noop, al_noop,
            al_source_play, al_source_playv, al_source_pause, al_source_pausev, al_source_stop, al_source_stopv,
            al_source_rewind, al_source_rewindv, al_queue_buffers, al_unqueue_buffers,
        };
        ios_host_add_functions(al_names, al_fns, sizeof al_names / sizeof *al_names);
    } else {
        static const char *const al_names[] = {
            "_alGetError", "_alGetSourcei", "_alListener3f", "_alListenerfv", "_alSourcef", "_alSourcefv", "_alSourcei",
            "_alcCloseDevice", "_alcDestroyContext", "_alcMakeContextCurrent", "_alcProcessContext", "_alcSuspendContext",
        };
        static const ios_host_fn_t al_fns[] = {
            al_zero, al_zero, al_zero, al_zero, al_zero, al_zero, al_zero, al_zero, al_zero, al_zero, al_zero, al_zero,
        };
        ios_host_add_functions(al_names, al_fns, sizeof al_names / sizeof *al_names);
    }
}

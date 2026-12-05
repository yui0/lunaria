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

#include "ios_host.h"
#include "ios_objc.h"
#include "ios_foundation.h"

#define DR_MP3_IMPLEMENTATION
#define DR_MP3_ONLY_MP3
#define DRMP3_API static __attribute__((unused))
#include "thirdparty/dr_mp3.h"

extern uint32_t arm_exec_read32(uint32_t);
extern void arm_exec_write32(uint32_t, uint32_t);
extern void *arm_exec_a32_host_ptr(uint32_t);
extern void arm_exec_a32_image_yield(void);

static inline void *gp(uint32_t va) { return arm_exec_a32_host_ptr(va); }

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

static uint32_t audio_session, category, category_options;
static int session_active;
static void session_shared(uint32_t *r)
{
    if (!audio_session) {
        audio_session = ios_objc_new_object(r[0], 0);
        category = ios_objc_retain(ns_string("AVAudioSessionCategorySoloAmbient"));
    }
    r[0] = audio_session;
}
static void session_category(uint32_t *r) { r[0] = category; }
static void session_options(uint32_t *r) { r[0] = category_options; }
static void session_set_category(uint32_t *r)
{
    if (!r[2]) { r[0] = 0; return; }
    uint32_t next = ios_objc_send(r[2], "copy", 0, 0, 0);
    ios_objc_release(NULL, category);
    category = next;
    category_options = r[1] == ios_objc_sel("setCategory:withOptions:error:") ? r[3] : 0;
    r[0] = 1;
}
static void session_set_active(uint32_t *r)
{
    session_active = (int8_t)r[2] != 0;
    if (!session_active && pcm_ready == 1) { snd_pcm_drop(pcm); snd_pcm_prepare(pcm); }
    r[0] = 1;
}
static void session_volume(uint32_t *r)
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

static void audio_next(uint32_t *r)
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
    arm_exec_write32(buf_list, 1);
    arm_exec_write32(buf_list + 4, 2);
    arm_exec_write32(buf_list + 8, FRAMES * 4);
    arm_exec_write32(buf_list + 12, buf_data);
    memset(gp(buf_data), 0, FRAMES * 4);
    arm_exec_write32(flags_cell, 0);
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

static void au_find_next(uint32_t *r)               /* AudioComponentFindNext(component, desc*): one RemoteIO */
{
    static uint32_t component;
    if (r[0]) { r[0] = 0; return; }
    if (!component) component = ios_host_data_alloc(16);
    r[0] = component;
}
static void au_new(uint32_t *r)                      /* AudioComponentInstanceNew(component, AudioUnit *) */
{
    for (uint32_t i = 1; i < MAX_UNITS; i++)
        if (!units[i].used) {
            memset(&units[i], 0, sizeof units[i]);
            units[i].used = 1;
            units[i].rate = 44100;
            units[i].channels = 2;
            units[i].bits = 16;
            arm_exec_write32(r[1], i);
            r[0] = 0;
            return;
        }
    r[0] = (uint32_t)-50;
}
static struct unit *unit_of(uint32_t handle) { return handle && handle < MAX_UNITS && units[handle].used ? &units[handle] : NULL; }
static void au_set_property(uint32_t *r)             /* (unit, property, scope, element, data, size) */
{
    struct unit *u = unit_of(r[0]);
    uint32_t data = arm_exec_read32(r[13]);
    if (!u) { r[0] = (uint32_t)-10868; return; }
    if (r[1] == 23 && data) {                        /* kAudioUnitProperty_SetRenderCallback */
        u->callback = arm_exec_read32(data);
        u->refcon = arm_exec_read32(data + 4);
        active_unit = r[0];
    } else if (r[1] == 8 && data) {                  /* kAudioUnitProperty_StreamFormat: ASBD */
        uint64_t bits = (uint64_t)arm_exec_read32(data + 4) << 32 | arm_exec_read32(data);
        double rate;
        memcpy(&rate, &bits, 8);
        if (r[2] == 1 || r[2] == 0) u->rate = rate;
        u->flags = arm_exec_read32(data + 12);
        u->channels = arm_exec_read32(data + 28);
        u->bits = arm_exec_read32(data + 32);
    }
    r[0] = 0;
}
static void au_get_property(uint32_t *r)             /* (unit, property, scope, element, data*, size*) */
{
    uint32_t data = arm_exec_read32(r[13]), size = arm_exec_read32(r[13] + 4);
    if (r[1] == 8 && data) {                         /* stream format: 44.1 kHz, 16-bit interleaved stereo */
        double rate = 44100;
        uint64_t bits;
        memcpy(&bits, &rate, 8);
        arm_exec_write32(data, (uint32_t)bits); arm_exec_write32(data + 4, (uint32_t)(bits >> 32));
        arm_exec_write32(data + 8, 0x6c70636d);      /* 'lpcm' */
        arm_exec_write32(data + 12, 0xc);            /* signed integer, packed */
        arm_exec_write32(data + 16, 4); arm_exec_write32(data + 20, 1); arm_exec_write32(data + 24, 4);
        arm_exec_write32(data + 28, 2); arm_exec_write32(data + 32, 16);
        if (size) arm_exec_write32(size, 40);
    } else if (data && size) {
        uint32_t n = arm_exec_read32(size);
        memset(gp(data), 0, n > 64 ? 64 : n);
    }
    r[0] = 0;
}
static void au_initialize(uint32_t *r) { struct unit *u = unit_of(r[0]); if (u) u->initialized = 1; r[0] = 0; }
static void au_start(uint32_t *r)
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
static void au_stop(uint32_t *r) { struct unit *u = unit_of(r[0]); if (u) u->running = 0; r[0] = 0; }
static void au_dispose(uint32_t *r) { struct unit *u = unit_of(r[0]); if (u) u->used = 0; r[0] = 0; }
static void au_noerr(uint32_t *r) { r[0] = 0; }
static void au_fail(uint32_t *r) { r[0] = (uint32_t)-50; }
static void al_zero(uint32_t *r) { r[0] = 0; }

/* Output queues own their buffers until playback returns them to the client. */
extern uint32_t arm_exec_calloc(uint32_t);
extern void arm_exec_free(uint32_t);

/* AudioFile's packet indices count MPEG frames, not bytes or PCM samples. */
struct audio_file {
    struct audio_file *next;
    uint32_t ref, count, max_packet, frames, rate, channels;
    uint32_t *offset;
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
    if (f->ref) arm_exec_free(f->ref);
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
        }
        if (f->count+1 >= cap) {
            cap = cap ? 2*cap : 256;
            void *grown = realloc(f->offset, cap*sizeof *f->offset);
            if (!grown) return 0;
            f->offset = grown;
        }
        f->offset[f->count++] = (uint32_t)pos;
        if (length > f->max_packet) f->max_packet = length;
        pos += length;
    }
    if (!f->count) return 0;
    f->offset[f->count] = (uint32_t)pos;
    return 1;
}
static void file_open_url(uint32_t *r)
{
    if (!r[0] || !r[3]) { r[0] = -50; return; }
    arm_exec_write32(r[3], 0);
    if (r[1] != 1) { r[0] = -54; return; }
    uint32_t path = ios_objc_send(r[0], "path", 0, 0, 0);
    char host[2048], *name = path ? ns_utf8(path) : NULL;
    int fd = name ? open(ios_host_path(name, host, sizeof host), O_RDONLY) : -1;
    if (getenv("LUNARIA_TRACE_IOS_AUDIO"))
        fprintf(stderr, "[audio] AudioFileOpenURL %s fd=%d\n", name ? name : "(null)", fd);
    free(name);
    if (fd < 0) { r[0] = -43; return; }
    struct stat st;
    struct audio_file *f = calloc(1, sizeof *f);
    if (f && !fstat(fd,&st) && S_ISREG(st.st_mode) && st.st_size > 0 && st.st_size <= UINT32_MAX) {
        f->size = st.st_size;
        f->data = mmap(NULL,f->size,PROT_READ,MAP_PRIVATE,fd,0);
        if (f->data == MAP_FAILED) f->data = NULL;
    }
    close(fd);
    if (!f || !f->data || !file_index_mp3(f)) {
        if (f) file_destroy(f);
        r[0] = 0x7479703f; return;
    }
    f->ref = arm_exec_calloc(4);
    if (!f->ref) { file_destroy(f); r[0] = -108; return; }
    f->next = files; files = f;
    arm_exec_write32(r[3], f->ref);
    r[0] = 0;
}
static void file_close(uint32_t *r)
{
    struct audio_file **link = &files;
    while (*link && (*link)->ref != r[0]) link = &(*link)->next;
    if (!*link) { r[0] = -38; return; }
    struct audio_file *f = *link;
    *link = f->next; file_destroy(f); r[0] = 0;
}
static void file_property(uint32_t *r, int info)
{
    struct audio_file *f = file_for(r[0]);
    if (!f) { r[0] = -38; return; }
    uint32_t value[10] = {0}, size = 4;
    uint64_t bytes = f->offset[f->count] - f->offset[0];
    uint64_t packets = f->count;
    double rate = f->rate, duration = (double)packets*f->frames/rate;
    if (getenv("LUNARIA_TRACE_IOS_AUDIO"))
        fprintf(stderr, "[audio] AudioFile property %#x info=%d\n", r[1], info);
    switch (r[1]) {
    case 0x64666d74: /* dfmt */
        size = 40; memcpy(value,&rate,8); value[2] = 0x2e6d7033;
        value[5] = f->frames; value[7] = f->channels; break;
    case 0x66666d74: value[0] = 0x4d504733; break; /* ffmt */
    case 0x70737a65: case 0x706b7562: value[0] = f->max_packet; break;
    case 0x70636e74: size = 8; memcpy(value,&packets,8); break;
    case 0x62636e74: size = 8; memcpy(value,&bytes,8); break;
    case 0x646f6666: size = 8; value[0] = f->offset[0]; break;
    case 0x65647572: size = 8; memcpy(value,&duration,8); break;
    case 0x62726174: value[0] = (uint32_t)(bytes*8/duration); break;
    default: r[0] = 0x7074793f; return;
    }
    if (info) {
        if (r[3]) arm_exec_write32(r[3],0);
    } else {
        if (!r[2] || !r[3] || arm_exec_read32(r[2]) < size) { r[0] = 0x2173697a; return; }
        memcpy(gp(r[3]),value,size);
    }
    if (r[2]) arm_exec_write32(r[2],size);
    r[0] = 0;
}
static void file_get(uint32_t *r) { file_property(r,0); }
static void file_info(uint32_t *r) { file_property(r,1); }
static void file_packets(uint32_t *r, int bounded)
{
    struct audio_file *f = file_for(r[0]);
    uint32_t *stack = gp(r[13]);
    if (!f || !stack[2] || !stack[3]) { r[0] = -50; return; }
    uint32_t start = stack[0], count = arm_exec_read32(stack[2]);
    uint32_t capacity = bounded && r[2] ? arm_exec_read32(r[2]) : UINT32_MAX;
    uint32_t n = 0, bytes = 0;
    if (!stack[1] && start < f->count) {
        for (; n < count && n < f->count-start; n++) {
            uint32_t len = f->offset[start+n+1] - f->offset[start+n];
            if (len > capacity-bytes) break;
            if (r[3]) {
                uint32_t *d = gp(r[3]+16*n);
                d[0] = bytes; d[1] = d[2] = 0; d[3] = len;
            }
            bytes += len;
        }
        memcpy(gp(stack[3]),f->data+f->offset[start],bytes);
    }
    arm_exec_write32(stack[2],n);
    if (r[2]) arm_exec_write32(r[2],bytes);
    r[0] = !n && count && (stack[1] || start >= f->count) ? (uint32_t)-39 : 0;
}
static void file_read(uint32_t *r) { file_packets(r,0); }
static void file_read_data(uint32_t *r) { file_packets(r,1); }

/* One maximum-sized MPEG Layer III packet, including padding. */
#define MP3_PACKET_MAX 1441
struct mp3_feed {
    drmp3dec decoder;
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
    uint8_t *scratch;
    size_t capacity;
    snd_pcm_t *device;
    int running, draining;
};
static struct output_queue *queues;
static int queue_runner;
static uint32_t queue_call;

static struct output_queue *queue_for(uint32_t ref)
{
    for (struct output_queue *q = queues; q; q = q->next)
        if (q->ref == ref) return q;
    return NULL;
}
static void queue_listener(uint32_t *r)
{
    struct output_queue *q = queue_for(r[0]);
    if (!q || !r[2]) { r[0] = -50; return; }
    if (r[1] != 0x6171726e) { r[0] = -66684; return; }
    struct aq_listener *l = calloc(1,sizeof *l);
    if (!l) { r[0] = -108; return; }
    l->callback = r[2]; l->user = r[3]; l->last_running = q->running;
    l->next = q->listeners; q->listeners = l; r[0] = 0;
}
static void queue_get_property(uint32_t *r)
{
    struct output_queue *q = queue_for(r[0]);
    if (!q || !r[2] || !r[3]) { r[0] = -50; return; }
    if (r[1] != 0x6171726e) { r[0] = -66684; return; }
    if (arm_exec_read32(r[3]) < 4) { r[0] = -66683; return; }
    arm_exec_write32(r[2],q->running); arm_exec_write32(r[3],4); r[0] = 0;
}
static void queue_current_time(uint32_t *r)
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
    arm_exec_write32(r[2]+56,3);
    if (r[3]) *(uint8_t *)gp(r[3]) = 0;
    r[0] = 0;
}
static const void *queue_samples(struct output_queue *q, const uint8_t *src, size_t bytes)
{
    if (q->volume == 1) return src;
    if (bytes > q->capacity) {
        uint8_t *data = realloc(q->scratch, bytes);
        if (!data) return NULL;
        q->scratch = data;
        q->capacity = bytes;
    }
    unsigned width = snd_pcm_format_physical_width(q->format) / 8;
    unsigned bits = snd_pcm_format_width(q->format);
    int big = snd_pcm_format_big_endian(q->format) > 0;
    for (size_t off = 0; off < bytes; off += width) {
        uint32_t value = 0;
        for (unsigned i = 0; i < width; i++)
            value |= (uint32_t)src[off+i] << (8*(big ? width-i-1 : i));
        if (snd_pcm_format_float(q->format) > 0) {
            float f;
            memcpy(&f, &value, 4);
            f *= q->volume;
            memcpy(&value, &f, 4);
        } else {
            uint32_t bias = UINT32_C(1) << (bits-1);
            if (snd_pcm_format_signed(q->format) > 0) value ^= bias;
            int64_t sample = (int64_t)(value & (bias*2u-1)) - bias;
            value = (uint32_t)(llrint(sample * (double)q->volume) + bias);
            if (snd_pcm_format_signed(q->format) > 0) value ^= bias;
        }
        for (unsigned i = 0; i < width; i++)
            q->scratch[off+i] = (uint8_t)(value >> (8*(big ? width-i-1 : i)));
    }
    return q->scratch;
}
static void queue_parameter(uint32_t *r)
{
    struct output_queue *q = queue_for(r[0]);
    if (!q || r[1] != 1) { r[0] = -66684; return; }
    float value;
    memcpy(&value, r+2, 4);
    q->volume = fminf(1, fmaxf(0, value));
    r[0] = 0;
}
static void queue_next(uint32_t *r)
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
            const void *samples = queue_samples(q, (q->decoder ? b->decoded : (uint8_t *)gp(b->ref + 28)) + b->offset, bytes - b->offset);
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
static void queue_new(uint32_t *r)
{
    uint32_t out = arm_exec_read32(r[13]+8);
    if (!r[0] || !r[1] || !out) { r[0] = -50; return; }
    arm_exec_write32(out, 0);
    uint32_t *asbd = gp(r[0]);
    double rate;
    memcpy(&rate, asbd, sizeof rate);
    uint32_t flags = asbd[3], stride = asbd[6], channels = asbd[7], bits = asbd[8];
    snd_pcm_format_t format = snd_pcm_build_linear_format(bits, channels ? stride*8/channels : 0,
                                                          !(flags & 4), !!(flags & 2));
    if ((flags & 1) && bits == 32) format = flags & 2 ? SND_PCM_FORMAT_FLOAT_BE : SND_PCM_FORMAT_FLOAT_LE;
    int compressed = asbd[2] == 0x2e6d7033;
    if (compressed) { format = SND_PCM_FORMAT_S16; stride = 2 * channels; }
    if ((!compressed && asbd[2] != 0x6c70636d) || !(rate > 0) || !channels || !stride || stride/channels > 4 || stride % channels || (flags & 32) || format == SND_PCM_FORMAT_UNKNOWN) {
        r[0] = 0x666d743f; return;
    }
    struct output_queue *q = calloc(1, sizeof *q);
    if (!q || !(q->ref = arm_exec_calloc(4))) { free(q); r[0] = -108; return; }
    if (compressed) {
        if (channels > 2 || rate > UINT32_MAX) {
            arm_exec_free(q->ref); free(q); r[0] = 0x666d743f; return;
        }
        q->decoder = calloc(1, sizeof *q->decoder);
        if (!q->decoder) { arm_exec_free(q->ref); free(q); r[0] = -108; return; }
        drmp3dec_init(&q->decoder->decoder);
    }
    q->volume = 1; q->format = format;
    q->callback = r[1]; q->user = r[2]; q->rate = rate; q->stride = stride; q->channels = channels;
    if (!snd_pcm_open(&q->device, "default", SND_PCM_STREAM_PLAYBACK, SND_PCM_NONBLOCK)) {
        if (snd_pcm_set_params(q->device, format, SND_PCM_ACCESS_RW_INTERLEAVED, channels, (unsigned)rate, 1, 80000) < 0) {
            snd_pcm_close(q->device); q->device = NULL;
        }
    }
    q->next = queues; queues = q;
    arm_exec_write32(out, q->ref);
    r[0] = 0;
}
static void queue_alloc(uint32_t *r)
{
    struct output_queue *q = queue_for(r[0]);
    if (!q || !r[2] || !r[1] || r[1] > UINT32_MAX - 28) { r[0] = -50; return; }
    struct aq_buffer *b = calloc(1, sizeof *b);
    if (!b || !(b->ref = arm_exec_calloc(28 + r[1]))) { free(b); r[0] = -108; return; }
    arm_exec_write32(b->ref, r[1]);
    arm_exec_write32(b->ref + 4, b->ref + 28);
    b->owned = q->buffers; q->buffers = b;
    arm_exec_write32(r[2], b->ref);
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
            drmp3dec_frame_info info = {0};
            int decoded = drmp3dec_decode_frame(&feed.decoder, packet, bytes, b->decoded + used, &info);
            used += decoded * q->stride;
            pos += bytes;
        }
        feed.pending -= pos;
        memmove(feed.tail, feed.tail + pos, feed.pending);
    }
    *q->decoder = feed;
    b->length = (uint32_t)used;
    return 0;
}

static void queue_enqueue(uint32_t *r)
{
    struct output_queue *q = queue_for(r[0]);
    struct aq_buffer *b = q ? q->buffers : NULL;
    while (b && b->ref != r[1]) b = b->owned;
    if (!b || b->queued) { r[0] = -66687; return; }
    uint32_t bytes = arm_exec_read32(b->ref+8);
    if (!bytes || bytes > arm_exec_read32(b->ref) || (!q->decoder && bytes % q->stride)) { r[0] = -50; return; }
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
static void queue_prime(uint32_t *r)
{
    struct output_queue *q = queue_for(r[0]);
    if (!q) { r[0] = -50; return; }
    /* LPCM buffers are already decoded. Count the frames ready at the output. */
    uint64_t frames = 0;
    for (struct aq_buffer *b = q->head; b; b = b->next)
        frames += (b->length - b->offset) / q->stride;
    if (r[1] && frames > r[1]) frames = r[1];
    if (r[2]) arm_exec_write32(r[2], frames > UINT32_MAX ? UINT32_MAX : (uint32_t)frames);
    r[0] = 0;
}
static void queue_start(uint32_t *r)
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
        drmp3dec_init(&q->decoder->decoder);
        q->decoder->pending = q->decoder->tag_remaining = 0;
    }
    if (q->device) { snd_pcm_drop(q->device); snd_pcm_prepare(q->device); }
}
static void queue_stop(uint32_t *r)
{
    struct output_queue *q = queue_for(r[0]);
    if (!q) { r[0] = -50; return; }
    if (!r[1] && q->head) q->draining = 1;
    else { q->running = q->draining = 0; queue_clear(q); }
    r[0] = 0;
}
static void queue_pause(uint32_t *r)
{
    struct output_queue *q = queue_for(r[0]);
    if (!q) { r[0] = -50; return; }
    q->running = 0; r[0] = 0;
}
static void queue_reset(uint32_t *r)
{
    struct output_queue *q = queue_for(r[0]);
    if (!q) { r[0] = -50; return; }
    queue_clear(q); r[0] = 0;
}
static void queue_dispose(uint32_t *r)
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
        q->buffers = b->owned; arm_exec_free(b->ref); free(b->decoded); free(b);
    }
    arm_exec_free(q->ref); free(q->scratch); free(q); r[0] = 0;
}
struct player {
    struct player *next;
    uint32_t object, delegate, url;
    drmp3 decoder;
    uint64_t duration_frames;
    int duration_known;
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
static void player_init(uint32_t *r)
{
    uint32_t path = ios_objc_send(r[2], "path", 0, 0, 0);
    char host[2048], *name = path ? ns_utf8(path) : NULL;
    struct player *p = calloc(1, sizeof *p);
    if (!p || !name || !drmp3_init_file(&p->decoder, ios_host_path(name, host, sizeof host), NULL)) {
        free(p); free(name); r[0] = 0; return;
    }
    p->rate = p->decoder.sampleRate;
    p->channels = p->decoder.channels;
    free(name);
    p->object = r[0]; p->url = ios_objc_retain(r[2]); p->volume = 1;
    p->next = players; players = p;
}
static void player_prepare(uint32_t *r)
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
static void player_play(uint32_t *r)
{
    struct player *p = player_get(r[0]);
    player_prepare(r);
    if (!p || p->playing) return;
    p->playing = 1; p->remaining = p->loops; p->deadline = now_s();
}
static void player_pause(uint32_t *r)
{
    struct player *p = player_get(r[0]);
    if (p) p->playing = 0;
}
static void player_stop(uint32_t *r)
{
    struct player *p = player_get(r[0]);
    if (!p) return;
    p->playing = p->prepared = 0;
    if (p->pcm) { snd_pcm_close(p->pcm); p->pcm = NULL; }
}
static void player_dealloc(uint32_t *r)
{
    struct player **link = &players;
    while (*link && (*link)->object != r[0]) link = &(*link)->next;
    if (*link) {
        struct player *p = *link;
        *link = p->next;
        if (p->pcm) snd_pcm_close(p->pcm);
        drmp3_uninit(&p->decoder); ios_objc_release(NULL,p->url); free(p);
    }
    arm_exec_free(r[0]-8);
}
static void player_time(uint32_t *r)
{
    struct player *p = player_get(r[0]);
    double t = 0;
    if (p) {
        uint64_t frame;
        if (r[1] == ios_objc_sel("duration")) {
            if (!p->duration_known) {
                p->duration_frames = drmp3_get_pcm_frame_count(&p->decoder);
                p->duration_known = 1;
            }
            frame = p->duration_frames;
        } else {
            uint64_t skipped = p->decoder.delayInPCMFrames + (p->count - p->offset) / p->channels;
            frame = p->decoder.currentPCMFrame > skipped ? p->decoder.currentPCMFrame - skipped : 0;
        }
        t = (double)frame / p->rate;
    }
    memcpy(r,&t,8);
}
static void player_seek(uint32_t *r)
{
    struct player *p = player_get(r[0]);
    double t;
    memcpy(&t,r+2,8);
    double target = p ? fmax(0, t) * p->rate : 0;
    if (p && isfinite(t) && target < 0x1p64 && drmp3_seek_to_pcm_frame(&p->decoder, 0)) {
        /* Read past encoder delay in the same way as normal playback. */
        drmp3_read_pcm_frames_s16(&p->decoder, (uint64_t)target, NULL);
        p->count = p->offset = 0; p->deadline = now_s();
        if (p->pcm) { snd_pcm_drop(p->pcm); snd_pcm_prepare(p->pcm); }
    }
}
static void player_property(uint32_t *r)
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
    double now = now_s();
    for (struct player *p = players; p; p = p->next) {
        if (!p->playing || (!p->pcm && now < p->deadline)) continue;
        if (p->offset == p->count) {
            size_t frames = drmp3_read_pcm_frames_s16(&p->decoder,
                sizeof p->samples / sizeof *p->samples / p->channels, p->samples);
            p->count = frames * p->channels; p->offset = 0;
            if (!frames) {
                int finished = p->decoder.atEnd ||
                    p->decoder.currentPCMFrame >= p->decoder.totalPCMFrameCount - p->decoder.paddingInPCMFrames;
                int rewound = drmp3_seek_to_pcm_frame(&p->decoder, 0);
                if (finished && rewound && p->remaining) {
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
        "_alGetError", "_alGetSourcei", "_alListener3f", "_alListenerfv", "_alSourcef", "_alSourcefv", "_alSourcei",
        "_alcCloseDevice", "_alcDestroyContext", "_alcMakeContextCurrent", "_alcProcessContext", "_alcSuspendContext",
    };
    static const ios_host_fn_t fns[] = {
        au_find_next, au_new, au_set_property, au_get_property,
        au_initialize, au_noerr, au_start, au_stop,
        au_dispose, au_noerr,
        queue_listener, queue_get_property, queue_current_time,
        queue_prime, queue_parameter, queue_alloc, queue_enqueue, queue_start, queue_stop,
        queue_pause, queue_reset, queue_dispose, queue_new, au_fail, file_close, file_get,
        file_info, file_read_data, file_read, file_open_url,
        al_zero, al_zero, al_zero, al_zero, al_zero, al_zero, al_zero,
        al_zero, al_zero, al_zero, al_zero, al_zero,
    };
    ios_host_add_functions(names, fns, sizeof names / sizeof *names);
}

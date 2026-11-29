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
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <alsa/asoundlib.h>

#include "ios_host.h"
#include "ios_objc.h"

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
void ios_audio_pump(void) {}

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

void ios_audio_register(void)
{
    static const char *const names[] = {
        "_AudioComponentFindNext", "_AudioComponentInstanceNew", "_AudioUnitSetProperty", "_AudioUnitGetProperty",
        "_AudioUnitInitialize", "_AudioUnitUninitialize", "_AudioOutputUnitStart", "_AudioOutputUnitStop",
        "_AudioComponentInstanceDispose", "_AudioUnitRender",
        "_AudioQueueNewOutput", "_AudioFileOpenWithCallbacks", "_AudioFileClose", "_AudioFileGetProperty",
        "_AudioFileGetPropertyInfo", "_AudioFileReadPacketData",
        "_alGetError", "_alGetSourcei", "_alListener3f", "_alListenerfv", "_alSourcef", "_alSourcefv", "_alSourcei",
        "_alcCloseDevice", "_alcDestroyContext", "_alcMakeContextCurrent", "_alcProcessContext", "_alcSuspendContext",
    };
    static const ios_host_fn_t fns[] = {
        au_find_next, au_new, au_set_property, au_get_property,
        au_initialize, au_noerr, au_start, au_stop,
        au_dispose, au_noerr,
        au_fail, au_fail, au_fail, au_fail,
        au_fail, au_fail,
        al_zero, al_zero, al_zero, al_zero, al_zero, al_zero, al_zero,
        al_zero, al_zero, al_zero, al_zero, al_zero,
    };
    ios_host_add_functions(names, fns, sizeof names / sizeof *names);
}

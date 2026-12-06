/*
 * Copyright © 2026 Yuichiro Nakada / Project Lunaria
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

/*
 * Host-implemented iOS user space for an ARMv7 Mach-O app.
 *
 * Every import of the app is bound to a guest stub `svc #IOS_HOST_SVC+n; bx lr`.
 * The stub traps into ios_host_svc(), which runs the C handler on the host with
 * the guest registers (AAPCS softfp: r0-r3, then the stack). Data imports get
 * zeroed guest storage. An import without a handler is bound too, and stops the
 * process with its name when it is first called, so the log names exactly the
 * next missing piece.
 */

#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <time.h>
#include <errno.h>
#include <dirent.h>
#include <sys/time.h>
#include <sys/mman.h>
#include <unistd.h>
#include <sys/stat.h>

#include "ios_host.h"
#include "ios_objc.h"

extern uint32_t arm_exec_svc_for_symbol(const char *);
extern int arm_exec_a32_image_segment(void *, uint32_t, uint32_t, uint32_t,
                                      const uint8_t *, uint32_t, uint32_t);
extern uint32_t arm_exec_read32(uint32_t);
extern void arm_exec_write32(uint32_t, uint32_t);
extern void *arm_exec_a32_host_ptr(uint32_t);
extern uint32_t arm_exec_malloc(uint32_t);
extern uint32_t arm_exec_calloc(uint32_t);
extern void arm_exec_free(uint32_t);
extern uint32_t arm_exec_realloc(uint32_t, uint32_t);
extern uint32_t arm_exec_a32_call(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, const uint32_t *, int);
extern uint32_t arm_exec_a32_image_tid(void);
extern uint32_t arm_exec_usable_size(uint32_t);

#define STUB_BASE 0xff000000u
#define STUB_SIZE 0x10000u
#define DATA_BASE 0xff100000u
#define DATA_SIZE 0x100000u
#define MAX_SYMBOLS (STUB_SIZE / 8)
#define IOS_NATIVE_SVC 0x200000u

typedef void (*host_fn)(ios_reg *r);

struct host_symbol {
    const char *name;
    host_fn fn;
};

static struct {
    char *name;
    host_fn fn;
    uint32_t address;
    int data;
    uint32_t native;
    unsigned next_native;
} slots[MAX_SYMBOLS];
static unsigned slot_count;
static uint32_t data_top = DATA_BASE;
static int mapped;

/* ---- guest memory helpers ------------------------------------------------ */

static inline void *gp(uint32_t va) { return arm_exec_a32_host_ptr(va); }
static inline const char *gstr(uint32_t va) { return va ? gp(va) : "(null)"; }

static inline double dbl(const ios_reg *r, int i)
{
    uint64_t bits = (uint64_t)r[i + 1] << 32 | r[i];
    double d;
    memcpy(&d, &bits, 8);
    return d;
}

static inline float flt(uint32_t v)
{
    float f;
    memcpy(&f, &v, 4);
    return f;
}

static inline void ret_dbl(ios_reg *r, double d)
{
    uint64_t bits;
    memcpy(&bits, &d, 8);
    r[0] = (uint32_t)bits;
    r[1] = (uint32_t)(bits >> 32);
}

static inline void ret_flt(ios_reg *r, float f) { memcpy(&r[0], &f, 4); }

static inline uint32_t stack_arg(const ios_reg *r, unsigned i)
{
    return arm_exec_read32(r[13] + 4 * i);
}

/* ---- libc ---------------------------------------------------------------- */

/* libmalloc serves a large block from fresh virtual-memory pages, which read as zero; the guest heap recycles
 * blocks, so a large allocation is cleared to give the app the memory it was written against. */
#define LARGE_ALLOC 0x4000u
static uint32_t alloc_zeroed_if_large(uint32_t size)
{
    uint32_t p = arm_exec_malloc(size ? size : 1);
    static int off = -1;
    if (off < 0) off = getenv("LUNARIA_IOS_NOZERO") != NULL;
    if (p && size >= LARGE_ALLOC && !off) memset(gp(p), 0, size);
    return p;
}
static void h_malloc(ios_reg *r) { r[0] = alloc_zeroed_if_large(r[0]); }
static void h_calloc(ios_reg *r)
{
    uint64_t n = (uint64_t)r[0] * r[1];
    r[0] = n > UINT32_MAX ? 0 : arm_exec_calloc(n ? (uint32_t)n : 1);
}
static void h_free(ios_reg *r) { arm_exec_free(r[0]); }
static void h_realloc(ios_reg *r)
{
    if (!r[0]) r[0] = arm_exec_malloc(r[1] ? r[1] : 1);
    else r[0] = arm_exec_realloc(r[0], r[1] ? r[1] : 1);
}
static void h_new(ios_reg *r) { r[0] = alloc_zeroed_if_large(r[0]); }
static void h_delete(ios_reg *r) { arm_exec_free(r[0]); }

/* LUNARIA_TRACE_IOS_RANGE=lo:hi (hex): log host-side writes into that guest range. */
static void trace_range(const char *what, uint32_t dst, uint32_t src, uint32_t n, uint32_t lr)
{
    static int init;
    static uint32_t lo, hi;
    if (!init) {
        init = 1;
        const char *e = getenv("LUNARIA_TRACE_IOS_RANGE");
        if (e) sscanf(e, "%x:%x", &lo, &hi);
    }
    if (hi && dst < hi && dst + n > lo) fprintf(stderr, "[range] %s dst=%#x src=%#x n=%u lr=%#x\n", what, dst, src, n, lr);
}
static void h_memcpy(ios_reg *r)
{
    trace_range("memcpy", r[0], r[1], r[2], r[14]);
    uint32_t dst = r[0];
    if (r[2]) memmove(gp(r[0]), gp(r[1]), r[2]);
    r[0] = dst;
}
static void h_memset(ios_reg *r)
{
    trace_range("memset", r[0], r[1], r[2], r[14]);
    uint32_t dst = r[0];
    if (r[2]) memset(gp(r[0]), (int)r[1], r[2]);
    r[0] = dst;
}
static void h_bzero(ios_reg *r) { if (r[1]) memset(gp(r[0]), 0, r[1]); }
static void h_strlen(ios_reg *r) { r[0] = (uint32_t)strlen(gp(r[0])); }
static void h_strcmp(ios_reg *r) { r[0] = (uint32_t)strcmp(gp(r[0]), gp(r[1])); }
static void h_strncmp(ios_reg *r) { r[0] = (uint32_t)strncmp(gp(r[0]), gp(r[1]), r[2]); }
static void h_strcpy(ios_reg *r) { uint32_t d = r[0]; strcpy(gp(r[0]), gp(r[1])); r[0] = d; }
static void h_strncat(ios_reg *r) { strncat(gp(r[0]), gp(r[1]), r[2]); }
static void h_strcat(ios_reg *r) { uint32_t d = r[0]; strcat(gp(r[0]), gp(r[1])); r[0] = d; }
static void h_abs(ios_reg *r) { if ((int32_t)r[0] < 0) r[0] = 0u - r[0]; }
static void h_atoi(ios_reg *r) { r[0] = (uint32_t)atoi(gp(r[0])); }
static void h_atof(ios_reg *r) { ret_dbl(r, atof(gp(r[0]))); }
static int stop_requested;
static uint32_t jump_target;
void ios_host_jump(uint32_t pc) { jump_target = pc; }

uint32_t ios_host_data_alloc(uint32_t size)
{
    uint32_t at = data_top;
    data_top += (size + 15) & ~15u;
    return at;
}
static void h_abort(ios_reg *r)
{
    fprintf(stderr, "[ios] abort() called from lr=%#x\n", (unsigned)r[14]);
    stop_requested = 1;
}

/* ---- math (softfp: floats in r0.., doubles in aligned pairs) ------------- */

#define F1(n, fn) static void h_##n(ios_reg *r) { ret_flt(r, fn(flt(r[0]))); }
#define F2(n, fn) static void h_##n(ios_reg *r) { ret_flt(r, fn(flt(r[0]), flt(r[1]))); }
#define D1(n, fn) static void h_##n(ios_reg *r) { ret_dbl(r, fn(dbl(r, 0))); }
#define D2(n, fn) static void h_##n(ios_reg *r) { ret_dbl(r, fn(dbl(r, 0), dbl(r, 2))); }
F1(cosf, cosf) F1(sinf, sinf) F1(tanf, tanf) F1(acosf, acosf) F1(asinf, asinf)
F1(atanf, atanf) F1(sqrtf, sqrtf) F1(floorf, floorf) F1(roundf, roundf) F1(ceilf, ceilf)
F1(log10f, log10f) F1(expf, expf) F1(logf, logf) F1(fabsf, fabsf)
F2(atan2f, atan2f) F2(powf, powf) F2(fmodf, fmodf)
D1(cos, cos) D1(sin, sin) D1(tan, tan) D1(acos, acos) D1(asin, asin) D1(atan, atan)
D1(sqrt, sqrt) D1(floor, floor) D1(ceil, ceil) D1(log, log) D1(log10, log10)
D1(exp, exp) D1(exp2, exp2) D1(fabs, fabs)
D2(atan2, atan2) D2(pow, pow) D2(fmod, fmod)
static void h_ldexp(ios_reg *r) { ret_dbl(r, ldexp(dbl(r, 0), (int)r[2])); }
static void h_lrintf(ios_reg *r) { r[0] = (uint32_t)lrintf(flt(r[0])); }
static void h_lround(ios_reg *r) { r[0] = (uint32_t)lround(dbl(r, 0)); }
static void h_exp10(ios_reg *r) { ret_dbl(r, pow(10.0, dbl(r, 0))); }
/* __sincosf_stret returns {sin, cos} in r0,r1 (floats), the double form in r0-r3. */
static void h_sincosf_stret(ios_reg *r)
{
    float a = flt(r[0]);
    ret_flt(r, sinf(a));
    float c = cosf(a);
    memcpy(&r[1], &c, 4);
}
static void h_sincos_stret(ios_reg *r)
{
    double a = dbl(r, 0), s = sin(a), c = cos(a);
    uint64_t sb, cb;
    memcpy(&sb, &s, 8);
    memcpy(&cb, &c, 8);
    r[0] = (uint32_t)sb; r[1] = (uint32_t)(sb >> 32);
    r[2] = (uint32_t)cb; r[3] = (uint32_t)(cb >> 32);
}

/* ---- compiler runtime ---------------------------------------------------- */

static void h_divsi3(ios_reg *r) { r[0] = r[1] ? (uint32_t)((int32_t)r[0] / (int32_t)r[1]) : 0; }
static void h_udivsi3(ios_reg *r) { r[0] = r[1] ? r[0] / r[1] : 0; }
static void h_modsi3(ios_reg *r) { r[0] = r[1] ? (uint32_t)((int32_t)r[0] % (int32_t)r[1]) : 0; }
static void h_umodsi3(ios_reg *r) { r[0] = r[1] ? r[0] % r[1] : 0; }
static void ret64(ios_reg *r, uint64_t v) { r[0] = (uint32_t)v; r[1] = (uint32_t)(v >> 32); }
static void h_udivdi3(ios_reg *r)
{
    uint64_t a = (uint64_t)r[1] << 32 | r[0], b = (uint64_t)r[3] << 32 | r[2];
    ret64(r, b ? a / b : 0);
}
static void h_umoddi3(ios_reg *r)
{
    uint64_t a = (uint64_t)r[1] << 32 | r[0], b = (uint64_t)r[3] << 32 | r[2];
    ret64(r, b ? a % b : 0);
}
static void h_moddi3(ios_reg *r)
{
    int64_t a = (int64_t)((uint64_t)r[1] << 32 | r[0]);
    int64_t b = (int64_t)((uint64_t)r[3] << 32 | r[2]);
    ret64(r, b && b != -1 ? (uint64_t)(a % b) : 0);
}
static void h_divdi3(ios_reg *r)
{
    int64_t a = (int64_t)((uint64_t)r[1] << 32 | r[0]), b = (int64_t)((uint64_t)r[3] << 32 | r[2]);
    ret64(r, b ? (uint64_t)(a / b) : 0);
}
static void h_addsf3(ios_reg *r) { ret_flt(r, flt(r[0]) + flt(r[1])); }
static void h_subsf3(ios_reg *r) { ret_flt(r, flt(r[0]) - flt(r[1])); }
static void h_mulsf3(ios_reg *r) { ret_flt(r, flt(r[0]) * flt(r[1])); }
static void h_divsf3(ios_reg *r) { ret_flt(r, flt(r[0]) / flt(r[1])); }
static void h_lesf2(ios_reg *r) { double a = flt(r[0]), b = flt(r[1]); r[0] = isunordered(a, b) ? 1 : (a > b) - (a < b); }
static void h_gesf2(ios_reg *r) { double a = flt(r[0]), b = flt(r[1]); r[0] = isunordered(a, b) ? -1 : (a > b) - (a < b); }
static void h_unordsf2(ios_reg *r) { r[0] = isunordered(flt(r[0]), flt(r[1])) != 0; }
static void h_adddf3(ios_reg *r) { ret_dbl(r, dbl(r, 0) + dbl(r, 2)); }
static void h_subdf3(ios_reg *r) { ret_dbl(r, dbl(r, 0) - dbl(r, 2)); }
static void h_muldf3(ios_reg *r) { ret_dbl(r, dbl(r, 0) * dbl(r, 2)); }
static void h_divdf3(ios_reg *r) { ret_dbl(r, dbl(r, 0) / dbl(r, 2)); }
static void h_ledf2(ios_reg *r) { double a = dbl(r, 0), b = dbl(r, 2); r[0] = isunordered(a, b) ? 1 : (a > b) - (a < b); }
static void h_gedf2(ios_reg *r) { double a = dbl(r, 0), b = dbl(r, 2); r[0] = isunordered(a, b) ? -1 : (a > b) - (a < b); }
static void h_unorddf2(ios_reg *r) { r[0] = isunordered(dbl(r, 0), dbl(r, 2)) != 0; }
static void h_extendsfdf2(ios_reg *r) { ret_dbl(r, flt(r[0])); }
static void h_truncdfsf2(ios_reg *r) { ret_flt(r, (float)dbl(r, 0)); }
static void h_floatdidf(ios_reg *r) { ret_dbl(r, (double)(int64_t)(((uint64_t)r[1] << 32) | r[0])); }
static void h_floatunsidf(ios_reg *r) { ret_dbl(r, (double)r[0]); }
static void h_floatunsisf(ios_reg *r) { ret_flt(r, (float)r[0]); }
static void h_floatsidf(ios_reg *r) { ret_dbl(r, (double)(int32_t)r[0]); }
static void h_floatsisf(ios_reg *r) { ret_flt(r, (float)(int32_t)r[0]); }
static void h_fixsfsi(ios_reg *r) { double v = flt(r[0]); r[0] = isnan(v) ? 0 : v >= 0x1p31 ? INT32_MAX : v <= -0x1p31 ? (uint32_t)INT32_MIN : (uint32_t)(int32_t)v; }
static void h_fixdfsi(ios_reg *r) { double v = dbl(r, 0); r[0] = isnan(v) ? 0 : v >= 0x1p31 ? INT32_MAX : v <= -0x1p31 ? (uint32_t)INT32_MIN : (uint32_t)(int32_t)v; }
static void h_fixunsdfsi(ios_reg *r) { double v = dbl(r, 0); r[0] = !(v > 0) ? 0 : v >= 0x1p32 ? UINT32_MAX : (uint32_t)v; }
static void h_fixunsdfdi(ios_reg *r) { double v = dbl(r, 0); ret64(r, !(v > 0) ? 0 : v >= 0x1p64 ? UINT64_MAX : (uint64_t)v); }
static void h_fixdfdi(ios_reg *r) { ret64(r, (uint64_t)(int64_t)dbl(r, 0)); }
static void h_fixsfdi(ios_reg *r) { ret64(r, (uint64_t)(int64_t)flt(r[0])); }
static void h_fixunssfdi(ios_reg *r) { ret64(r, (uint64_t)flt(r[0])); }
static void h_floatdisf(ios_reg *r) { ret_flt(r, (float)(int64_t)((uint64_t)r[1] << 32 | r[0])); }
static void h_floatundidf(ios_reg *r) { ret_dbl(r, (double)((uint64_t)r[1] << 32 | r[0])); }
static void h_stack_chk_fail(ios_reg *r)
{
    fprintf(stderr, "[ios] stack smashing detected, lr=%#x\n", (unsigned)r[14]);
    stop_requested = 1;
}

/* ---- time ---------------------------------------------------------------- */

/* Darwin armv7 uses 32-bit time_t, long and pointers in struct tm. */
struct ios_tm {
    int32_t sec, min, hour, mday, mon, year, wday, yday, isdst, gmtoff;
    uint32_t zone;
};
static uint32_t tz_cell, shared_tm;

/* tm_zone pointers returned to the guest must remain valid across calls. */
static uint32_t zone_string(const char *name)
{
    struct zone_entry { struct zone_entry *next; uint32_t address; };
    static struct zone_entry *zones;
    for (struct zone_entry *e = zones; e; e = e->next)
        if (!strcmp(gp(e->address), name)) return e->address;
    struct zone_entry *e = malloc(sizeof *e);
    if (!e) return 0;
    size_t size = strlen(name) + 1;
    e->address = arm_exec_malloc(size);
    if (!e->address) { free(e); return 0; }
    memcpy(gp(e->address), name, size);
    e->next = zones;
    zones = e;
    return e->address;
}

static void publish_zone(void)
{
    tzset();
    for (int i = 0; i < 2; i++) {
        if (tz_cell) arm_exec_write32(tz_cell + 4 * i, zone_string(tzname[i]));
    }
}
static void h_tzset(ios_reg *r) { (void)r; publish_zone(); }

static void h_localtime_r(ios_reg *r)
{
    time_t seconds = (int32_t)arm_exec_read32(r[0]);
    struct tm t;
    publish_zone();
    if (!localtime_r(&seconds, &t)) { r[0] = 0; return; }
    struct ios_tm result = { t.tm_sec, t.tm_min, t.tm_hour, t.tm_mday, t.tm_mon,
        t.tm_year, t.tm_wday, t.tm_yday, t.tm_isdst, t.tm_gmtoff, t.tm_zone ? zone_string(t.tm_zone) : 0 };
    memcpy(gp(r[1]), &result, sizeof result);
    r[0] = r[1];
}
static void h_localtime(ios_reg *r)
{
    if (!shared_tm) shared_tm = arm_exec_malloc(sizeof(struct ios_tm));
    if (!shared_tm) { r[0] = 0; return; }
    r[1] = shared_tm;
    h_localtime_r(r);
}
static void h_strftime(ios_reg *r)
{
    struct ios_tm v;
    memcpy(&v, gp(r[3]), sizeof v);
    struct tm t = { .tm_sec=v.sec, .tm_min=v.min, .tm_hour=v.hour, .tm_mday=v.mday,
        .tm_mon=v.mon, .tm_year=v.year, .tm_wday=v.wday, .tm_yday=v.yday,
        .tm_isdst=v.isdst, .tm_gmtoff=v.gmtoff, .tm_zone=v.zone ? gp(v.zone) : NULL };
    r[0] = strftime(gp(r[0]), r[1], gp(r[2]), &t);
}

static void h_gettimeofday(ios_reg *r)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    if (r[0]) {
        arm_exec_write32(r[0], (uint32_t)tv.tv_sec);
        arm_exec_write32(r[0] + 4, (uint32_t)tv.tv_usec);
    }
    r[0] = 0;
}
/* The Darwin signal table belongs to the guest process. */
struct signal_action32 { uint32_t handler, mask, flags; };
static struct signal_action32 signal_actions[32];
static uint32_t signal_actions_set;
static int valid_signal(uint32_t sig)
{
    return sig > 0 && sig < 32 && sig != 9 && sig != 17;
}
static void signal_error(ios_reg *r);
static void h_sigaction(ios_reg *r)
{
    uint32_t sig = r[0];
    if (!valid_signal(sig)) { signal_error(r); return; }
    struct signal_action32 next, old = signal_actions[sig];
    if (!(signal_actions_set & (1u << sig))) old.flags = 2;
    if (r[1]) memcpy(&next, gp(r[1]), sizeof next);
    if (r[2]) memcpy(gp(r[2]), &old, sizeof old);
    if (r[1]) {
        next.mask &= ~((1u << 8) | (1u << 16));
        signal_actions[sig] = next;
        signal_actions_set |= 1u << sig;
    }
    r[0] = 0;
}
static void h_signal(ios_reg *r)
{
    uint32_t sig = r[0];
    if (!valid_signal(sig)) { signal_error(r); return; }
    uint32_t prior = signal_actions[sig].handler;
    signal_actions[sig] = (struct signal_action32){r[1], 0, 2}; /* SA_RESTART */
    signal_actions_set |= 1u << sig;
    r[0] = prior;
}
static void h_clock(ios_reg *r) { r[0] = (uint32_t)clock(); }
static void h_mach_absolute_time(ios_reg *r)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    ret64(r, (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec);
}

/* ---- error / stdio streams ---------------------------------------------- */

static uint32_t errno_cell;
static void h_error(ios_reg *r)
{
    if (!errno_cell) errno_cell = arm_exec_calloc(4);
    r[0] = errno_cell;
}
void ios_host_set_errno(int value)
{
    ios_reg r[1];
    h_error(r);
    arm_exec_write32(r[0], value);
}
static void signal_error(ios_reg *r)
{
    h_error(r);
    arm_exec_write32(r[0], 22);
    r[0] = UINT32_MAX;
}


/* ---- printf family ---------------------------------------------------------
 * Arguments come from the call registers and stack (variadic call) or from an
 * ARM va_list, which is one pointer to the next argument word. */
struct va {
    const ios_reg *r;   /* variadic call: registers, else NULL */
    uint32_t sp;         /* stack words after r3 */
    uint32_t idx;        /* word index counted from r0 */
    uint32_t ptr;        /* va_list cursor */
};

static uint32_t va_word(struct va *a)
{
    if (a->r) {
        uint32_t i = a->idx++;
        return i < 4 ? a->r[i] : arm_exec_read32(a->sp + 4 * (i - 4));
    }
    uint32_t v = arm_exec_read32(a->ptr);
    a->ptr += 4;
    return v;
}
static uint64_t va_dword(struct va *a)
{
    if (a->r) { if (a->idx & 1) a->idx++; }
    else a->ptr = (a->ptr + 7) & ~7u;
    uint32_t lo = va_word(a), hi = va_word(a);
    return (uint64_t)hi << 32 | lo;
}

static uint32_t (*string_maker)(const char *);
void ios_host_set_string_maker(uint32_t (*fn)(const char *)) { string_maker = fn; }
static int (*object_formatter)(uint32_t, char *, size_t);
void ios_host_set_object_formatter(int (*fn)(uint32_t, char *, size_t)) { object_formatter = fn; }

static int guest_format(char *out, size_t cap, const char *fmt, struct va *a)
{
    size_t n = 0;
    char *tmp = NULL;
    size_t total = 0;
#define EMIT(buf, len) do { size_t l_ = (len); \
        if (n < cap) memcpy(out + n, (buf), l_ < cap - n ? l_ : cap - n); n += l_; } while (0)
    for (; *fmt; fmt++) {
        if (*fmt != '%') { EMIT(fmt, 1); continue; }
        char spec[32];
        unsigned k = 0;
        spec[k++] = *fmt++;
        int longs = 0, star;
        while (*fmt && strchr("-+ #0", *fmt) && k < 24) spec[k++] = *fmt++;
        for (star = 0; star < 2; star++) {
            if (*fmt == '*') {
                k += (unsigned)snprintf(spec + k, 8, "%d", (int)va_word(a));
                fmt++;
            } else while (*fmt >= '0' && *fmt <= '9' && k < 24) spec[k++] = *fmt++;
            if (star == 0 && *fmt == '.') spec[k++] = *fmt++; else break;
        }
        while (*fmt && strchr("hlqjzt", *fmt)) { if (*fmt == 'l' || *fmt == 'q' || *fmt == 'j') longs++; fmt++; }
        char c = *fmt;
        if (!c) break;
        char buf[512];
        int len = 0;
        if (c == '%') { EMIT("%", 1); continue; }
        if (strchr("di", c)) {
            spec[k++] = 'l'; spec[k++] = 'l'; spec[k++] = c; spec[k] = 0;
            long long v = longs ? (long long)va_dword(a) : (long long)(int32_t)va_word(a);
            len = snprintf(buf, sizeof buf, spec, v);
        } else if (strchr("uxXo", c)) {
            spec[k++] = 'l'; spec[k++] = 'l'; spec[k++] = c; spec[k] = 0;
            unsigned long long v = longs ? va_dword(a) : va_word(a);
            len = snprintf(buf, sizeof buf, spec, v);
        } else if (strchr("fFeEgGaA", c)) {
            spec[k++] = c; spec[k] = 0;
            uint64_t bits = va_dword(a);
            double d;
            memcpy(&d, &bits, 8);
            len = snprintf(buf, sizeof buf, spec, d);
        } else if (c == 'c') {
            buf[0] = (char)va_word(a); len = 1;
        } else if (c == 'p') {
            len = snprintf(buf, sizeof buf, "0x%x", va_word(a));
        } else if (c == 's') {
            uint32_t sv = va_word(a);
            spec[k++] = 's'; spec[k] = 0;
            const char *str = sv ? gp(sv) : "(null)";
            size_t need = strlen(str) + 64;
            if (need > total) { tmp = realloc(tmp, need); total = need; }
            len = snprintf(tmp, total, spec, str);
            EMIT(tmp, (size_t)len);
            continue;
        } else if (c == '@') {
{
            uint32_t obj = va_word(a);
            len = object_formatter ? object_formatter(obj, buf, sizeof buf) : snprintf(buf, sizeof buf, "<object %#x>", obj);
            if (len >= (int)sizeof buf) len = (int)sizeof buf - 1;
        }
        } else {
            buf[0] = '%'; buf[1] = c; len = 2;
        }
        EMIT(buf, (size_t)len);
    }
    free(tmp);
    if (cap) out[n < cap ? n : cap - 1] = 0;
    return (int)n;
#undef EMIT
}

/* Format into guest memory; returns the length the full output needs. */
static int format_to_guest(uint32_t dst, uint32_t cap, const char *fmt, struct va *a)
{
    size_t size = cap ? cap : 1;
    char *tmp = malloc(size < 4096 ? 4096 : size);
    char *buf = tmp;
    int n = guest_format(buf, 4096, fmt, a);
    if (n >= 4096) { /* re-run with a big enough buffer */
        free(tmp);
        return -1;
    }
    if (cap) {
        uint32_t copy = (uint32_t)n < cap - 1 ? (uint32_t)n : cap - 1;
        memcpy(gp(dst), buf, copy);
        ((char *)gp(dst))[copy] = 0;
    }
    free(tmp);
    return n;
}

static void sprintf_common(ios_reg *r, uint32_t dst, uint32_t cap, uint32_t fmt, struct va a)
{
    int n = format_to_guest(dst, cap, gp(fmt), &a);
    if (n < 0) n = 0;
    if (getenv("LUNARIA_TRACE_IOS_FORMAT")) fprintf(stderr, "[format] \"%s\" -> \"%s\"\n", (char *)gp(fmt), (char *)gp(dst));
    r[0] = (uint32_t)n;
}
static void h_snprintf(ios_reg *r)
{
    struct va a = { r, r[13], 3, 0 };
    sprintf_common(r, r[0], r[1], r[2], a);
}
static void h_sprintf(ios_reg *r)
{
    struct va a = { r, r[13], 2, 0 };
    sprintf_common(r, r[0], 0x7fffffff, r[1], a);
}
static void h_snprintf_chk(ios_reg *r) /* (dst, len, flag, slen, fmt, ...) */
{
    struct va a = { r, r[13], 5, 0 };
    sprintf_common(r, r[0], r[1], stack_arg(r, 0) /* fmt is arg 4 */, a);
}
static void h_sprintf_chk(ios_reg *r) /* (dst, flag, slen, fmt, ...) */
{
    struct va a = { r, r[13], 4, 0 };
    sprintf_common(r, r[0], 0x7fffffff, r[3], a);
}
static void h_vsnprintf(ios_reg *r)
{
    struct va a = { NULL, 0, 0, r[3] };
    sprintf_common(r, r[0], r[1], r[2], a);
}
static void h_vsprintf(ios_reg *r)
{
    struct va a = { NULL, 0, 0, r[2] };
    sprintf_common(r, r[0], 0x7fffffff, r[1], a);
}
static void h_vsnprintf_chk(ios_reg *r) /* (dst, len, flag, slen, fmt, ap) */
{
    struct va a = { NULL, 0, 0, stack_arg(r, 1) };
    sprintf_common(r, r[0], r[1], stack_arg(r, 0), a);
}
static void h_printf(ios_reg *r)
{
    char buf[4096];
    struct va a = { r, r[13], 1, 0 };
    int n = guest_format(buf, sizeof buf, gp(r[0]), &a);
    fwrite(buf, 1, (size_t)(n < (int)sizeof buf ? n : (int)sizeof buf - 1), stdout);
    r[0] = (uint32_t)n;
}
static void h_puts(ios_reg *r) { puts(gp(r[0])); r[0] = 1; }

/* Format with a variadic argument list that starts at register r[first] (stack after r3). */
int ios_host_format(char *out, size_t cap, const char *fmt, const ios_reg *r, uint32_t first)
{
    struct va a = { r, r[13], first, 0 };
    return guest_format(out, cap, fmt, &a);
}
/* Format with an ARM va_list (a pointer to the next argument word). */
int ios_host_vformat(char *out, size_t cap, const char *fmt, uint32_t ap)
{
    struct va a = { NULL, 0, 0, ap };
    return guest_format(out, cap, fmt, &a);
}

/* ---- more libc ---------------------------------------------------------- */

static void h_memchr(ios_reg *r)
{
    const char *p = memchr(gp(r[0]), (int)r[1], r[2]);
    r[0] = p ? r[0] + (uint32_t)(p - (const char *)gp(r[0])) : 0;
}
static void h_memcmp(ios_reg *r) { r[0] = (uint32_t)memcmp(gp(r[0]), gp(r[1]), r[2]); }
static void h_memset_pattern16(ios_reg *r)
{
    uint8_t *d = gp(r[0]);
    const uint8_t *p = gp(r[1]);
    for (uint32_t i = 0; i < r[2]; i++) d[i] = p[i & 15];
}
static void h_strncpy(ios_reg *r) { uint32_t d = r[0]; strncpy(gp(r[0]), gp(r[1]), r[2]); r[0] = d; }
static void h_strcasecmp(ios_reg *r) { r[0] = (uint32_t)strcasecmp(gp(r[0]), gp(r[1])); }
static void h_strcspn(ios_reg *r) { r[0] = (uint32_t)strcspn(gp(r[0]), gp(r[1])); }
static void h_strchr(ios_reg *r)
{
    const char *p = strchr(gp(r[0]), (int)r[1]);
    r[0] = p ? r[0] + (uint32_t)(p - (const char *)gp(r[0])) : 0;
}
static void h_strrchr(ios_reg *r)
{
    const char *p = strrchr(gp(r[0]), (int)r[1]);
    r[0] = p ? r[0] + (uint32_t)(p - (const char *)gp(r[0])) : 0;
}
static void h_strstr(ios_reg *r)
{
    const char *p = strstr(gp(r[0]), gp(r[1]));
    r[0] = p ? r[0] + (uint32_t)(p - (const char *)gp(r[0])) : 0;
}
static void h_strdup(ios_reg *r)
{
    size_t n = strlen(gp(r[0])) + 1;
    uint32_t d = arm_exec_malloc((uint32_t)n);
    if (d) memcpy(gp(d), gp(r[0]), n);
    r[0] = d;
}
static void h_strerror(ios_reg *r)
{
    static uint32_t cell;
    if (!cell) cell = arm_exec_malloc(128);
    snprintf(gp(cell), 128, "%s", strerror((int)r[0]));
    r[0] = cell;
}
/* strtod/strtol/...: the end pointer is translated back to a guest address. */

static void h_strtod(ios_reg *r)
{
    char *end;
    double v = strtod(gp(r[0]), &end);
    if (r[1]) arm_exec_write32(r[1], r[0] + (uint32_t)(end - (char *)gp(r[0])));
    ret_dbl(r, v);
}
static void h_strtol(ios_reg *r)
{
    char *end;
    long v = strtol(gp(r[0]), &end, (int)r[2]);
    if (r[1]) arm_exec_write32(r[1], r[0] + (uint32_t)(end - (char *)gp(r[0])));
    r[0] = (uint32_t)v;
}
static void h_strtoll(ios_reg *r)
{
    char *end;
    long long v = strtoll(gp(r[0]), &end, (int)r[2]);
    if (r[1]) arm_exec_write32(r[1], r[0] + (uint32_t)(end - (char *)gp(r[0])));
    ret64(r, (uint64_t)v);
}
static void h_strtoull(ios_reg *r)
{
    char *end;
    unsigned long long v = strtoull(gp(r[0]), &end, (int)r[2]);
    if (r[1]) arm_exec_write32(r[1], r[0] + (uint32_t)(end - (char *)gp(r[0])));
    ret64(r, v);
}
static void h_rand(ios_reg *r) { r[0] = (uint32_t)rand(); }
static void h_srand(ios_reg *r) { srand(r[0]); }
static void h_time(ios_reg *r)
{
    uint32_t t = (uint32_t)time(NULL);
    if (r[0]) arm_exec_write32(r[0], t);
    r[0] = t;
}
static void h_rintf(ios_reg *r) { ret_flt(r, rintf(flt(r[0]))); }
static void h_zero(ios_reg *r) { r[0] = 0; }
static void h_one(ios_reg *r) { r[0] = 1; }
static void h_mach_timebase_info(ios_reg *r)
{
    arm_exec_write32(r[0], 1);
    arm_exec_write32(r[0] + 4, 1);
    r[0] = 0;
}

/* ---- guest paths and stdio ---------------------------------------------------
 * The app sees the paths of a real install; they map onto host directories. */
#define BUNDLE_VIRT "/var/containers/Bundle/Application/00000000-0000-0000-0000-000000000001"
#define DATA_VIRT "/var/mobile/Containers/Data/Application/00000000-0000-0000-0000-000000000002"
static char bundle_dir[1024], data_dir[1024], guest_cwd[1024] = "/";

void ios_host_set_dirs(const char *bundle, const char *data)
{
    snprintf(bundle_dir, sizeof bundle_dir, "%s", bundle);
    snprintf(data_dir, sizeof data_dir, "%s", data);
    /* Guest daemons (installd, lsd) see the app's containers too: they inherit these. */
    setenv("LUNARIA_IOS_BUNDLE_BASE", bundle, 1);
    setenv("LUNARIA_IOS_DATA_BASE", data, 1);
}

const char *ios_host_bundle_virtual(void) { return BUNDLE_VIRT; }
const char *ios_host_data_virtual(void) { return DATA_VIRT; }

/* Resolve relative names in the guest process, without changing host cwd. */
int ios_host_absolute(const char *name, char path[1024])
{
    if (!*name) { errno = ENOENT; return -1; }
    size_t n = *name == '/' ? 1 : strlen(guest_cwd);
    memcpy(path, *name == '/' ? "/" : guest_cwd, n);
    while (*name) {
        while (*name == '/') name++;
        size_t k = strcspn(name, "/");
        if (!k) break;
        if (k == 2 && !strncmp(name, "..", 2)) {
            while (n > 1 && path[n - 1] != '/') n--;
            if (n > 1) n--;
        } else if (!(k == 1 && *name == '.')) {
            if (n + k + (n > 1) >= 1024) { errno = ENAMETOOLONG; return -1; }
            if (n > 1) path[n++] = '/';
            memcpy(path + n, name, k);
            n += k;
        }
        name += k;
    }
    path[n] = 0;
    return 0;
}

const char *ios_host_path(const char *guest, char *out, size_t cap)
{
    char absolute[1024];
    if (ios_host_absolute(guest, absolute)) return "";
    if (!bundle_dir[0] && getenv("LUNARIA_IOS_BUNDLE_BASE"))
        ios_host_set_dirs(getenv("LUNARIA_IOS_BUNDLE_BASE"), getenv("LUNARIA_IOS_DATA_BASE"));
    const char *root = "", *suffix = absolute, *payload = "";
    size_t bundle_len = sizeof BUNDLE_VIRT - 1, data_len = sizeof DATA_VIRT - 1;
    if (!strncmp(absolute, BUNDLE_VIRT, bundle_len) && (!absolute[bundle_len] || absolute[bundle_len] == '/')) {
        root = bundle_dir; payload = "/Payload"; suffix += bundle_len;
    } else if (!strncmp(absolute, DATA_VIRT, data_len) && (!absolute[data_len] || absolute[data_len] == '/')) {
        root = data_dir; suffix += data_len;
    }
    if (snprintf(out, cap, "%s%s%s", root, payload, suffix) >= (int)cap) {
        errno = ENAMETOOLONG;
        return "";
    }
    return out;
}

static void h_chdir(ios_reg *r)
{
    char absolute[1024], host[2048];
    struct stat st;
    int error = 0;
    if (!r[0]) error = EFAULT;
    else if (ios_host_absolute(gp(r[0]), absolute) || stat(ios_host_path(absolute, host, sizeof host), &st))
        error = errno;
    else if (!S_ISDIR(st.st_mode)) error = ENOTDIR;
    else if (access(host, X_OK)) error = errno;
    if (!error) strcpy(guest_cwd, absolute);
    else {
        h_error(r);
        arm_exec_write32(r[0], error == ENAMETOOLONG ? 63 : error);
    }
    r[0] = error ? UINT32_MAX : 0;
}

static void h_access(ios_reg *r)
{
    char host[2048];
    int error = 0;
    if (!r[0]) error = EFAULT;
    else if (r[1] & ~7u) error = EINVAL;
    else {
        const char *path = ios_host_path(gp(r[0]), host, sizeof host);
        if (!*path || access(path, (int)r[1])) error = errno;
    }
    if (error) {
        h_error(r);
        arm_exec_write32(r[0], error == ENAMETOOLONG ? 63 : error == ELOOP ? 62 : error);
    }
    r[0] = error ? UINT32_MAX : 0;
}

struct guest_dir_stream {
    struct guest_dir_stream *next;
    DIR *dir;
    uint32_t cell;
};
static struct guest_dir_stream *dir_streams;

static void directory_error(ios_reg *r, int error, uint32_t result)
{
    h_error(r);
    arm_exec_write32(r[0], error == ENAMETOOLONG ? 63 : error == ELOOP ? 62 : error);
    r[0] = result;
}
static void h_opendir(ios_reg *r)
{
    char host[2048];
    const char *path = ios_host_path(gstr(r[0]), host, sizeof host);
    DIR *dir = *path ? opendir(path) : NULL;
    if (!dir) { directory_error(r, errno, 0); return; }
    struct guest_dir_stream *s = malloc(sizeof *s);
    uint32_t cell = s ? arm_exec_malloc(4 + 24 + 1024) : 0;
    if (!cell) { free(s); closedir(dir); directory_error(r, ENOMEM, 0); return; }
    s->cell = cell; s->dir = dir; s->next = dir_streams;
    dir_streams = s;
    r[0] = cell;
}
static void h_readdir(ios_reg *r)
{
    struct guest_dir_stream *s = dir_streams;
    while (s && s->cell != r[0]) s = s->next;
    if (!s) { directory_error(r, EBADF, 0); return; }
    errno = 0;
    struct dirent *entry = readdir(s->dir);
    if (!entry) {
        if (errno) directory_error(r, errno, 0);
        else r[0] = 0;
        return;
    }
    size_t len = strlen(entry->d_name);
    if (len >= 1024) { directory_error(r, ENAMETOOLONG, 0); return; }
    uint16_t n = len, record = (21 + len + 1 + 3) & ~3u;
    uint64_t ino = entry->d_ino, offset = telldir(s->dir);
    uint8_t *out = gp(s->cell + 4);
    memcpy(out, &ino, 8); memcpy(out + 8, &offset, 8);
    memcpy(out + 16, &record, 2); memcpy(out + 18, &n, 2);
    out[20] = entry->d_type;
    memcpy(out + 21, entry->d_name, len + 1);
    r[0] = s->cell + 4;
}
static void h_closedir(ios_reg *r)
{
    struct guest_dir_stream **link = &dir_streams;
    while (*link && (*link)->cell != r[0]) link = &(*link)->next;
    if (!*link) { directory_error(r, EBADF, UINT32_MAX); return; }
    struct guest_dir_stream *s = *link;
    *link = s->next;
    int error = closedir(s->dir) ? errno : 0;
    arm_exec_free(s->cell); free(s);
    if (error) directory_error(r, error, UINT32_MAX);
    else r[0] = 0;
}
#define MAX_FILES 256
static FILE *files[MAX_FILES];
static uint32_t file_cells[MAX_FILES];

static uint32_t file_cell(unsigned index)
{
    if (!file_cells[index]) {
        file_cells[index] = ios_host_data_alloc(16);
        arm_exec_write32(file_cells[index], index);
    }
    return file_cells[index];
}
static FILE *file_of(uint32_t cell)
{
    uint32_t i = cell ? arm_exec_read32(cell) : MAX_FILES;
    if (i >= MAX_FILES) return NULL;
    if (i == 0) return stdin;
    if (i == 1) return stdout;
    if (i == 2) return stderr;
    return files[i];
}
static void h_fopen(ios_reg *r)
{
    char path[2048];
    FILE *f = fopen(ios_host_path(gp(r[0]), path, sizeof path), gp(r[1]));
    if (getenv("LUNARIA_TRACE_IOS_FILES")) fprintf(stderr, "[ios] fopen(%s, %s) -> %s\n", (char *)gp(r[0]), (char *)gp(r[1]), f ? "ok" : "fail");
    if (!f) { r[0] = 0; return; }
    for (unsigned i = 3; i < MAX_FILES; i++)
        if (!files[i]) { files[i] = f; r[0] = file_cell(i); return; }
    fclose(f);
    r[0] = 0;
}
static void h_fclose(ios_reg *r)
{
    FILE *f = file_of(r[0]);
    uint32_t i = arm_exec_read32(r[0]);
    r[0] = f && i >= 3 ? (uint32_t)fclose(f) : 0;
    if (i >= 3 && i < MAX_FILES) files[i] = NULL;
}
static void h_fread(ios_reg *r)
{
    FILE *f = file_of(r[3]);
    r[0] = f && r[1] && r[2] ? (uint32_t)fread(gp(r[0]), r[1], r[2], f) : 0;
}
static void h_fwrite(ios_reg *r)
{
    FILE *f = file_of(r[3]);
    r[0] = f && r[1] && r[2] ? (uint32_t)fwrite(gp(r[0]), r[1], r[2], f) : 0;
}
static void h_fseek(ios_reg *r) { FILE *f = file_of(r[0]); r[0] = f ? (uint32_t)fseek(f, (int32_t)r[1], (int)r[2]) : (uint32_t)-1; }
static void h_ftell(ios_reg *r) { FILE *f = file_of(r[0]); r[0] = f ? (uint32_t)ftell(f) : (uint32_t)-1; }
static void h_rewind(ios_reg *r) { FILE *f = file_of(r[0]); if (f) rewind(f); }
static void h_feof(ios_reg *r) { FILE *f = file_of(r[0]); r[0] = f ? (uint32_t)feof(f) : 1; }
static void h_ferror(ios_reg *r) { FILE *f = file_of(r[0]); r[0] = f ? (uint32_t)ferror(f) : 1; }
static void h_fputs(ios_reg *r) { FILE *f = file_of(r[1]); r[0] = f ? (uint32_t)fputs(gp(r[0]), f) : (uint32_t)-1; }
static void h_fputc(ios_reg *r) { FILE *f = file_of(r[1]); r[0] = f ? (uint32_t)fputc((int)r[0], f) : (uint32_t)-1; }
static void h_fprintf(ios_reg *r)
{
    FILE *f = file_of(r[0]);
    char *buf = malloc(65536);
    int n = ios_host_format(buf, 65536, gp(r[1]), r, 2);
    if (f) fwrite(buf, 1, (size_t)(n < 65535 ? n : 65535), f);
    free(buf);
    r[0] = (uint32_t)n;
}

/* ---- C++ ABI, setjmp, dispatch --------------------------------------------------- */

static void h_cxa_atexit(ios_reg *r) { r[0] = 0; }
static void h_guard_acquire(ios_reg *r) { r[0] = *(uint8_t *)gp(r[0]) == 0; }
static void h_guard_release(ios_reg *r) { *(uint8_t *)gp(r[0]) = 1; }
static void h_nothing(ios_reg *r) { (void)r; }
static void h_pure_virtual(ios_reg *r)
{
    fprintf(stderr, "[ios] pure virtual function called, lr=%#x\n", (unsigned)r[14]);
    stop_requested = 1;
}

/* jmp_buf is ours alone: r4-r11, sp, lr. */
static void h_setjmp(ios_reg *r)
{
    for (int i = 0; i < 8; i++) arm_exec_write32(r[0] + 4 * i, r[4 + i]);
    arm_exec_write32(r[0] + 32, r[13]);
    arm_exec_write32(r[0] + 36, r[14]);
    r[0] = 0;
}
static void h_longjmp(ios_reg *r)
{
    uint32_t buf = r[0], val = r[1] ? r[1] : 1;
    for (int i = 0; i < 8; i++) r[4 + i] = arm_exec_read32(buf + 4 * i);
    r[13] = arm_exec_read32(buf + 32);
    r[14] = arm_exec_read32(buf + 36);
    r[0] = val;
}

extern uint32_t arm_exec_a32_call(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t,
                                  const uint32_t *, int);
static void retry(void);
static void dispatch_once32(ios_reg *r, uint32_t function)
{
    uint32_t state=arm_exec_read32(r[0]);
    if (state==UINT32_MAX) return;
    if (state) { retry(); return; }
    /* Run on the caller's guest stack so a blocked initializer can yield.
     * Publish completion only after the client function returns. */
    static uint32_t entry;
    if (!entry) {
        static const uint32_t code[] = {
            0xe92d4001, /* push {r0, lr} */
            0xe1a00001, /* mov r0, r1 */
            0xe12fff32, /* blx r2 */
            0xe8bd4002, /* pop {r1, lr} */
            0xe3e02000, /* mvn r2, #0 */
            0xe5812000, /* str r2, [r1] */
            0xe12fff1e  /* bx lr */
        };
        entry=ios_host_data_alloc(sizeof code);
        memcpy(gp(entry),code,sizeof code);
    }
    arm_exec_write32(r[0],1);
    r[2]=function;
    ios_host_jump(entry);
}
static void h_dispatch_once(ios_reg *r) { dispatch_once32(r,arm_exec_read32(r[1]+12)); }
static void h_dispatch_once_f(ios_reg *r) { dispatch_once32(r,r[2]); }

/* ---- environment ------------------------------------------------------------------- */

static void h_arc4random(ios_reg *r) { r[0]=arc4random(); }
static void h_getenv(ios_reg *r) { r[0] = 0; }
static void h_sysctlbyname(ios_reg *r)  /* (name, old, oldlenp, new, newlen) */
{
    const char *name = gp(r[0]);
    const char *text = !strcmp(name, "hw.machine") ? "iPhone5,2" :
                       !strcmp(name, "hw.model") ? "N42AP" : NULL;
    if (text && r[1] && r[2]) {
        uint32_t n = (uint32_t)strlen(text) + 1;
        if (arm_exec_read32(r[2]) >= n) memcpy(gp(r[1]), text, n);
        arm_exec_write32(r[2], n);
        r[0] = 0;
        return;
    }
    uint32_t value = !strcmp(name, "hw.ncpu") || !strcmp(name, "hw.activecpu") ? 2 :
                     !strcmp(name, "hw.memsize") ? 1u << 30 : !strcmp(name, "hw.cpufrequency") ? 1300000000u : 0;
    if (r[1] && r[2] && arm_exec_read32(r[2]) >= 4) {
        arm_exec_write32(r[1], value);
        arm_exec_write32(r[2], 4);
        r[0] = 0;
    } else r[0] = (uint32_t)-1;
}
static void h_fail(ios_reg *r) { r[0] = (uint32_t)-1; }
/* Darwin 32-bit struct stat (64-bit inode): dev 0, mode 4 (u16), nlink 6 (u16), ino 8, uid 16, gid 20,
 * rdev 24, atime 28, mtime 36, ctime 44, birthtime 52, size 60, blocks 68, blksize 76 (108 bytes). */
static void put_stat(uint32_t at, const struct stat *st)
{
    uint8_t *d = gp(at);
    memset(d, 0, 108);
    uint32_t v;
    v = (uint32_t)st->st_dev; memcpy(d, &v, 4);
    uint16_t m = (uint16_t)st->st_mode, n = (uint16_t)st->st_nlink;
    memcpy(d + 4, &m, 2); memcpy(d + 6, &n, 2);
    uint64_t ino = st->st_ino; memcpy(d + 8, &ino, 8);
    v = st->st_uid; memcpy(d + 16, &v, 4);
    v = st->st_gid; memcpy(d + 20, &v, 4);
    uint32_t t[2] = { (uint32_t)st->st_atime, 0 }; memcpy(d + 28, t, 8);
    t[0] = (uint32_t)st->st_mtime; memcpy(d + 36, t, 8);
    t[0] = (uint32_t)st->st_ctime; memcpy(d + 44, t, 8);
    memcpy(d + 52, t, 8);
    uint64_t size = (uint64_t)st->st_size; memcpy(d + 60, &size, 8);
    uint64_t blocks = (uint64_t)st->st_blocks; memcpy(d + 68, &blocks, 8);
    v = (uint32_t)st->st_blksize; memcpy(d + 76, &v, 4);
}
static void h_stat(ios_reg *r)
{
    char path[2048];
    struct stat st;
    int bad = stat(ios_host_path(gp(r[0]), path, sizeof path), &st);
    if (getenv("LUNARIA_TRACE_IOS_FILES")) fprintf(stderr, "[ios] stat(%s) -> %d\n", (char *)gp(r[0]), bad);
    if (bad) { r[0] = (uint32_t)-1; return; }
    put_stat(r[1], &st);
    r[0] = 0;
}

/* ---- zlib: a guest z_stream (32-bit layout) drives a host z_stream ------------------------------ */
#include <zlib.h>
#define MAX_Z 64
static z_stream *zs[MAX_Z];

static z_stream *z_of(uint32_t g)
{
    uint32_t id = arm_exec_read32(g + 28);          /* guest `state` field holds our index */
    return id && id < MAX_Z ? zs[id] : NULL;
}
static void z_in(uint32_t g, z_stream *z)
{
    z->next_in = gp(arm_exec_read32(g));
    z->avail_in = arm_exec_read32(g + 4);
    z->next_out = gp(arm_exec_read32(g + 12));
    z->avail_out = arm_exec_read32(g + 16);
}
static void z_out(uint32_t g, z_stream *z)
{
    arm_exec_write32(g, arm_exec_read32(g) + (arm_exec_read32(g + 4) - z->avail_in));
    arm_exec_write32(g + 4, z->avail_in);
    arm_exec_write32(g + 8, (uint32_t)z->total_in);
    arm_exec_write32(g + 12, arm_exec_read32(g + 12) + (arm_exec_read32(g + 16) - z->avail_out));
    arm_exec_write32(g + 16, z->avail_out);
    arm_exec_write32(g + 20, (uint32_t)z->total_out);
    arm_exec_write32(g + 48, (uint32_t)z->adler);
}
static int z_start(uint32_t g, int window)
{
    unsigned id = 1;
    while (id < MAX_Z && zs[id]) id++;
    if (id == MAX_Z) return Z_MEM_ERROR;
    z_stream *z = calloc(1, sizeof *z);
    int rc = inflateInit2(z, window);
    if (rc != Z_OK) { free(z); return rc; }
    zs[id] = z;
    arm_exec_write32(g + 28, id);
    return Z_OK;
}
static void h_inflateInit(ios_reg *r) { r[0] = (uint32_t)z_start(r[0], 15); }
static void h_inflateInit2(ios_reg *r) { r[0] = (uint32_t)z_start(r[0], (int)r[1]); }
static void h_inflate(ios_reg *r)
{
    z_stream *z = z_of(r[0]);
    if (!z) { r[0] = (uint32_t)Z_STREAM_ERROR; return; }
    z_in(r[0], z);
    int rc = inflate(z, (int)r[1]);
    z_out(r[0], z);
    r[0] = (uint32_t)rc;
}
static void h_inflateEnd(ios_reg *r)
{
    z_stream *z = z_of(r[0]);
    if (!z) { r[0] = (uint32_t)Z_STREAM_ERROR; return; }
    inflateEnd(z);
    free(z);
    zs[arm_exec_read32(r[0] + 28)] = NULL;
    arm_exec_write32(r[0] + 28, 0);
    r[0] = Z_OK;
}
static void h_inflateReset(ios_reg *r)
{
    z_stream *z = z_of(r[0]);
    r[0] = z ? (uint32_t)inflateReset(z) : (uint32_t)Z_STREAM_ERROR;
}
static void h_crc32(ios_reg *r) { r[0] = (uint32_t)crc32(r[0], r[1] ? gp(r[1]) : NULL, r[2]); }

/* ---- <ctype.h>: the macros index __DefaultRuneLocale in the guest, so it must be a real table ---- */
#include <ctype.h>
static uint32_t rune_type(int c)
{
    uint32_t t = 0;
    if (c >= 128) return 0;
    if (isalpha(c)) t |= 0x100;
    if (iscntrl(c)) t |= 0x200;
    if (isdigit(c)) t |= 0x400 | (uint32_t)(c - '0');
    if (isgraph(c)) t |= 0x800;
    if (islower(c)) t |= 0x1000;
    if (ispunct(c)) t |= 0x2000;
    if (isspace(c)) t |= 0x4000;
    if (isupper(c)) t |= 0x8000;
    if (isxdigit(c)) { t |= 0x10000; if (!isdigit(c)) t |= (uint32_t)((tolower(c) - 'a') + 10); }
    if (c == ' ' || c == '\t') t |= 0x20000;
    if (isprint(c)) t |= 0x40000;
    return t;
}
static void fill_rune_locale(uint32_t at)
{
    memcpy(gp(at), "RuneMagi", 8);
    memcpy((char *)gp(at) + 8, "NONE", 5);
    arm_exec_write32(at + 48, 0xfffd);                       /* __invalid_rune */
    for (int c = 0; c < 256; c++) {
        arm_exec_write32(at + 52 + 4 * c, rune_type(c));
        arm_exec_write32(at + 52 + 1024 + 4 * c, (uint32_t)(c < 128 ? tolower(c) : c));
        arm_exec_write32(at + 52 + 2048 + 4 * c, (uint32_t)(c < 128 ? toupper(c) : c));
    }
}
static void h_tolower(ios_reg *r) { r[0] = r[0] < 128 ? (uint32_t)tolower((int)r[0]) : r[0]; }
static void h_toupper(ios_reg *r) { r[0] = r[0] < 128 ? (uint32_t)toupper((int)r[0]) : r[0]; }
static void h_maskrune(ios_reg *r) { r[0] = (rune_type((int)r[0]) & r[1]) != 0; }

/* ---- sscanf: each conversion runs on the host, results are stored through guest pointers ---------- */
static int guest_sscanf(const char *s, const char *fmt, const ios_reg *r, uint32_t first)
{
    struct va a = { r, r[13], first, 0 };
    int assigned = 0;
    const char *p = s;
    for (; *fmt; fmt++) {
        if (isspace((unsigned char)*fmt)) { while (isspace((unsigned char)*p)) p++; continue; }
        if (*fmt != '%') { if (*p != *fmt) return assigned ? assigned : (*p ? 0 : -1); p++; continue; }
        fmt++;
        if (*fmt == '%') { if (*p != '%') return assigned; p++; continue; }
        int suppress = 0, width = 0, lng = 0, half = 0;
        if (*fmt == '*') { suppress = 1; fmt++; }
        while (isdigit((unsigned char)*fmt)) width = width * 10 + *fmt++ - '0';
        for (;; fmt++) {
            if (*fmt == 'l') lng++; else if (*fmt == 'h') half++; else if (*fmt == 'L' || *fmt == 'q' || *fmt == 'j') lng = 2;
            else break;
        }
        char conv = *fmt, spec[64];
        if (!conv) break;
        int used = 0;
        if (conv == 'n') {
            if (!suppress) arm_exec_write32(va_word(&a), (uint32_t)(p - s));
            continue;
        }
        if (conv == '[') {                               /* scan set: copy the bracket expression verbatim */
            const char *e = fmt + 1;
            if (*e == '^') e++;
            if (*e == ']') e++;
            while (*e && *e != ']') e++;
            size_t set = (size_t)(e - fmt) + 1;
            char *buf = malloc(strlen(p) + 1);
            snprintf(spec, sizeof spec, "%%%.*s%%n", (int)set, fmt);
            if (width) snprintf(spec, sizeof spec, "%%%d%.*s%%n", width, (int)set, fmt);
            if (sscanf(p, spec, buf, &used) < 1) { free(buf); return assigned; }
            if (!suppress) { uint32_t d = va_word(&a); strcpy(gp(d), buf); assigned++; }
            free(buf);
            p += used;
            fmt = e;
            continue;
        }
        if (conv != 'c') while (isspace((unsigned char)*p)) p++;
        if (!*p) return assigned ? assigned : -1;
        snprintf(spec, sizeof spec, "%%%s%.0d%c%%n", width ? "" : "", 0, conv);
        if (width) snprintf(spec, sizeof spec, "%%%d%c%%n", width, conv);
        else snprintf(spec, sizeof spec, "%%%c%%n", conv);
        if (strchr("diuxXo", conv)) {
            long long v = 0;
            char sp2[64];
            snprintf(sp2, sizeof sp2, width ? "%%%dll%c%%n" : "%%ll%c%%n", width ? width : 0, conv);
            if (!width) snprintf(sp2, sizeof sp2, "%%ll%c%%n", conv);
            else snprintf(sp2, sizeof sp2, "%%%dll%c%%n", width, conv);
            if (sscanf(p, sp2, &v, &used) < 1) return assigned;
            if (!suppress) {
                uint32_t d = va_word(&a);
                if (lng >= 2) { uint64_t u = (uint64_t)v; memcpy(gp(d), &u, 8); }
                else if (half == 1) *(uint16_t *)gp(d) = (uint16_t)v;
                else if (half >= 2) *(uint8_t *)gp(d) = (uint8_t)v;
                else arm_exec_write32(d, (uint32_t)v);
                assigned++;
            }
        } else if (strchr("fFeEgG", conv)) {
            double v = 0;
            char sp2[64];
            if (width) snprintf(sp2, sizeof sp2, "%%%dlf%%n", width); else snprintf(sp2, sizeof sp2, "%%lf%%n");
            if (sscanf(p, sp2, &v, &used) < 1) return assigned;
            if (!suppress) {
                uint32_t d = va_word(&a);
                if (lng) memcpy(gp(d), &v, 8); else { float f = (float)v; memcpy(gp(d), &f, 4); }
                assigned++;
            }
        } else if (conv == 's') {
            char *buf = malloc(strlen(p) + 1);
            if (sscanf(p, spec, buf, &used) < 1) { free(buf); return assigned; }
            if (!suppress) { uint32_t d = va_word(&a); strcpy(gp(d), buf); assigned++; }
            free(buf);
        } else if (conv == 'c') {
            int n = width ? width : 1;
            if ((int)strlen(p) < n) return assigned;
            if (!suppress) { uint32_t d = va_word(&a); memcpy(gp(d), p, (size_t)n); assigned++; }
            used = n;
        } else return assigned;
        p += used;
    }
    return assigned;
}
static void h_sscanf(ios_reg *r) { r[0] = (uint32_t)guest_sscanf(gp(r[0]), gp(r[1]), r, 2); }

/* ---- threads and synchronisation ------------------------------------------------------------------------------
 * Guest threads are scheduled on one host thread, so a blocked call cannot wait on the host: it re-arms its own stub
 * (the stub ends in `bx ip`) and ends the slice, and the call runs again when the thread is next scheduled. */
extern uint32_t arm_exec_a32_image_tid(void);
extern void arm_exec_a32_image_yield(void);
extern int arm_exec_a32_image_thread(uint32_t, uint32_t, const uint32_t *, uint32_t);
extern int arm_exec_a32_image_map(uint32_t *, uint32_t, uint32_t, _Bool, uint32_t);

static uint32_t current_stub;
static void retry(void) { jump_target = current_stub; arm_exec_a32_image_yield(); }

#define MAX_TID 128
static uint64_t now_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}

/* mutexes, keyed by guest address */
struct mutex { uint32_t addr, owner, count, type; };
static struct mutex mutexes[512];
static struct mutex *mutex_of(uint32_t addr)
{
    for (unsigned i = 0; i < 512; i++)
        if (mutexes[i].addr == addr) return &mutexes[i];
    for (unsigned i = 0; i < 512; i++)
        if (!mutexes[i].addr) { mutexes[i].addr = addr; return &mutexes[i]; }
    return &mutexes[0];
}
static uint32_t me(void) { return arm_exec_a32_image_tid() + 1; }
static void h_mutex_init(ios_reg *r)
{
    struct mutex *m = mutex_of(r[0]);
    m->owner = m->count = 0;
    m->type = r[1] ? arm_exec_read32(r[1] + 4) : 0;
    r[0] = 0;
}
static void h_mutex_destroy(ios_reg *r) { struct mutex *m = mutex_of(r[0]); memset(m, 0, sizeof *m); r[0] = 0; }
static int mutex_take(struct mutex *m)
{
    if (!m->owner) { m->owner = me(); m->count = 1; return 1; }
    if (m->owner == me() && m->type == 2) { m->count++; return 1; }
    return 0;
}
static void h_mutex_lock(ios_reg *r)
{
    struct mutex *m = mutex_of(r[0]);
    if (m->owner == me() && m->type != 2) { r[0] = 35; return; }     /* EDEADLK */
    if (mutex_take(m)) { r[0] = 0; return; }
    retry();
}
static void h_mutex_trylock(ios_reg *r) { r[0] = mutex_take(mutex_of(r[0])) ? 0 : 16; }   /* EBUSY */
static void h_mutex_unlock(ios_reg *r)
{
    struct mutex *m = mutex_of(r[0]);
    if (m->owner == me() && --m->count == 0) m->owner = 0;
    r[0] = 0;
}
/* @synchronized(obj): a recursive lock per object. */
static void h_sync_enter(ios_reg *r)
{
    struct mutex *m = mutex_of(r[0]);
    m->type = 2;
    if (mutex_take(m)) { r[0] = 0; return; }
    retry();
}
static void h_sync_exit(ios_reg *r)
{
    struct mutex *m = mutex_of(r[0]);
    if (m->owner == me() && --m->count == 0) m->owner = 0;
    r[0] = 0;
}
static void h_mutexattr_settype(ios_reg *r) { arm_exec_write32(r[0] + 4, r[1]); r[0] = 0; }

/* condition variables: a sequence number per cond; each waiter remembers the one it saw */
struct waiter { uint32_t cond, seq, phase; uint64_t deadline; };
static struct waiter waiters[MAX_TID];
static uint32_t cond_seq[64], cond_addr[64];
static uint32_t *cond_of(uint32_t addr)
{
    for (unsigned i = 0; i < 64; i++) if (cond_addr[i] == addr) return &cond_seq[i];
    for (unsigned i = 0; i < 64; i++) if (!cond_addr[i]) { cond_addr[i] = addr; return &cond_seq[i]; }
    return &cond_seq[0];
}
static void cond_wait(ios_reg *r, int timed)
{
    struct waiter *w = &waiters[me() % MAX_TID];
    struct mutex *m = mutex_of(r[1]);
    uint32_t *seq = cond_of(r[0]);
    if (w->phase == 0) {                             /* enter the wait: release the mutex */
        w->cond = r[0]; w->seq = *seq; w->phase = 1;
        w->deadline = 0;
        if (timed) {
            uint64_t sec = arm_exec_read32(r[2]), nsec = arm_exec_read32(r[2] + 4);
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            int64_t wait = ((int64_t)sec - ts.tv_sec) * 1000000000 + ((int64_t)nsec - ts.tv_nsec);
            w->deadline = now_ns() + (wait > 0 ? (uint64_t)wait : 0);
        }
        if (m->owner == me()) { m->owner = 0; m->count = 0; }
    }
    if (w->phase == 1) {
        int woken = *seq != w->seq, expired = timed && w->deadline && now_ns() >= w->deadline;
        if (!woken && !expired) { retry(); return; }
        w->phase = expired && !woken ? 3 : 2;
    }
    if (!mutex_take(m)) { retry(); return; }         /* reacquire */
    r[0] = w->phase == 3 ? 60 : 0;                   /* ETIMEDOUT */
    w->phase = 0;
}
static void h_cond_wait(ios_reg *r) { cond_wait(r, 0); }
static void h_cond_timedwait(ios_reg *r) { cond_wait(r, 1); }
static void h_cond_signal(ios_reg *r) { (*cond_of(r[0]))++; r[0] = 0; }

/* sleeping */
struct sleeper { uint64_t deadline; int armed; };
static struct sleeper sleepers[MAX_TID];
static void sleep_for(ios_reg *r, uint64_t ns)
{
    struct sleeper *s = &sleepers[me() % MAX_TID];
    if (!s->armed) { s->armed = 1; s->deadline = now_ns() + ns; }
    if (now_ns() < s->deadline) { retry(); return; }
    s->armed = 0;
    r[0] = 0;
}
static void h_usleep(ios_reg *r) { sleep_for(r, (uint64_t)r[0] * 1000u); }
static void h_sleep(ios_reg *r) { sleep_for(r, (uint64_t)r[0] * 1000000000u); }
static void h_nanosleep(ios_reg *r) { sleep_for(r, (uint64_t)arm_exec_read32(r[0]) * 1000000000u + arm_exec_read32(r[0] + 4)); }
static void h_sched_yield(ios_reg *r) { arm_exec_a32_image_yield(); r[0] = 0; }

/* semaphores: dispatch_semaphore_t, semaphore_t (mach) and sem_t share one guest cell {count} */
static void h_sem_create(ios_reg *r)               /* dispatch_semaphore_create(value) */
{
    uint32_t cell = ios_host_data_alloc(16);
    arm_exec_write32(cell, r[0]);
    r[0] = cell;
}
static void h_mach_sem_create(ios_reg *r)          /* semaphore_create(task, semaphore_t *, policy, value) */
{
    uint32_t cell = ios_host_data_alloc(16);
    arm_exec_write32(cell, r[3]);
    arm_exec_write32(r[1], cell);
    r[0] = 0;
}
static struct sleeper sem_waiters[MAX_TID];
static int sem_wait_common(uint32_t cell, uint64_t timeout_ns, int forever)
{
    int32_t count = (int32_t)arm_exec_read32(cell);
    struct sleeper *w0 = &sem_waiters[me() % MAX_TID];
    if (count > 0) { arm_exec_write32(cell, (uint32_t)count - 1); w0->armed = 0; return 0; }
    if (forever) return 1;
    struct sleeper *w = &sem_waiters[me() % MAX_TID];
    if (!w->armed) { w->armed = 1; w->deadline = now_ns() + timeout_ns; }
    if (now_ns() >= w->deadline) { w->armed = 0; return 2; }
    return 1;
}
static void h_dispatch_sem_wait(ios_reg *r)         /* (sem, dispatch_time_t as 64-bit: r1:r2) */
{
    uint64_t when = (uint64_t)r[2] << 32 | r[1];
    int forever = when == ~0ull;
    uint64_t t = when == 0 ? 0 : (when > now_ns() ? when - now_ns() : 0);
    int rc = sem_wait_common(r[0], when == 0 ? 0 : t, forever);
    if (rc == 1 && when != 0) { retry(); return; }
    r[0] = rc == 0 ? 0 : 49;                         /* timeout */
}
static void h_dispatch_sem_signal(ios_reg *r) { arm_exec_write32(r[0], arm_exec_read32(r[0]) + 1); r[0] = 0; }
static void h_mach_sem_wait(ios_reg *r)
{
    int rc = sem_wait_common(r[0], 0, 1);
    if (rc == 1) { retry(); return; }
    r[0] = 0;
}
static void h_mach_sem_signal(ios_reg *r) { arm_exec_write32(r[0], arm_exec_read32(r[0]) + 1); r[0] = 0; }

/* thread creation: a guest start routine that calls fn(arg), stores the result and marks the record done */
static uint32_t thread_stub;
static uint32_t thread_records[MAX_TID];
static void h_thread_done(ios_reg *r) { arm_exec_write32(r[0], 1); }
static uint32_t record_for_tid(uint32_t tid)
{
    if (!thread_records[tid % MAX_TID]) {
        thread_records[tid % MAX_TID] = ios_host_data_alloc(16);
        arm_exec_write32(thread_records[tid % MAX_TID] + 8, tid);
    }
    return thread_records[tid % MAX_TID];
}
static void dump_slots(void);
static void h_pthread_create(ios_reg *r)           /* (thread*, attr, fn, arg) */
{
    if (getenv("LUNARIA_TRACE_IOS_SLOTS")) dump_slots();
    if (!thread_stub) {
        thread_stub = ios_host_data_alloc(64) ;
        static const uint32_t code[] = { 0xe92d4070, 0xe5904000, 0xe5905008, 0xe590600c, 0xe5900004,
                                         0xe12fff34, 0xe5850004, 0xe1a00005, 0xe12fff36, 0xe8bd8070 };
        for (unsigned i = 0; i < 10; i++) arm_exec_write32(thread_stub + 4 * i, code[i]);
    }
    uint32_t stack = 0, size = 1u << 20;
    if (arm_exec_a32_image_map(&stack, size, 4095, 1, 3)) { r[0] = 12; return; }
    uint32_t block = ios_host_data_alloc(32), tls = ios_host_data_alloc(512);
    uint32_t rec = ios_host_data_alloc(16);
    arm_exec_write32(block, r[2]);
    arm_exec_write32(block + 4, r[3]);
    arm_exec_write32(block + 8, rec);
    arm_exec_write32(block + 12, ios_host_make_stub(h_thread_done));
    uint32_t args[6] = { block, 0, 0, 0, 0, 0 };
    int tid = arm_exec_a32_image_thread(thread_stub, stack + size - 16, args, tls);
    if (tid < 0) { r[0] = 11; return; }
    arm_exec_write32(rec + 8, (uint32_t)tid + 1);
    thread_records[((uint32_t)tid + 1) % MAX_TID] = rec;
    if (r[0]) arm_exec_write32(r[0], rec);
    r[0] = 0;
}
static void h_pthread_join(ios_reg *r)
{
    if (!arm_exec_read32(r[0])) { retry(); return; }
    if (r[1]) arm_exec_write32(r[1], arm_exec_read32(r[0] + 4));
    r[0] = 0;
}
static void h_pthread_self(ios_reg *r) { r[0] = record_for_tid(me()); }
static void h_pthread_main_np(ios_reg *r) { r[0] = me() == 1; }
static void h_pthread_threadid_np(ios_reg *r)
{
    if (r[1]) { arm_exec_write32(r[1], me()); arm_exec_write32(r[1] + 4, 0); }
    r[0] = 0;
}
static void h_pthread_equal(ios_reg *r) { r[0] = r[0] == r[1]; }

/* thread-specific data */
static uint32_t tsd[64][MAX_TID];
static uint32_t tsd_next = 1;
static void h_key_create(ios_reg *r) { if (tsd_next >= 64) { r[0] = 12; return; } arm_exec_write32(r[0], tsd_next++); r[0] = 0; }
static void h_getspecific(ios_reg *r) { r[0] = r[0] < 64 ? tsd[r[0]][me() % MAX_TID] : 0; }
static void h_setspecific(ios_reg *r) { if (r[0] < 64) tsd[r[0]][me() % MAX_TID] = r[1]; r[0] = 0; }
static void h_pthread_once(ios_reg *r)             /* (once {sig, state}, fn) */
{
    if (arm_exec_read32(r[0] + 4)) { r[0] = 0; return; }
    arm_exec_write32(r[0] + 4, 1);
    arm_exec_a32_call(r[1], 0, 0, 0, 0, NULL, 0);
    r[0] = 0;
}

/* ---- runners: a guest thread that executes calls the host hands it ---------------------------------------------------
 * The loop below calls `next` (a host function), which returns the address of a call descriptor
 *   {fn, a0, a1, a2, a3, stack0, stack1, result0, result1}
 * or 0 when idle (after yielding). The calls run natively on that guest thread, so anything they wait for
 * (locks, semaphores, other threads) is scheduled normally. */
uint32_t ios_host_runner_code(ios_host_fn next)
{
    static const uint32_t loop[] = { 0xe92d40f0, 0xe59f6048, 0xe12fff36, 0xe3500000, 0x0afffffb, 0xe1a04000, 0xe5945000,
        0xe5941008, 0xe594200c, 0xe5943010, 0xe24dd008, 0xe5946014, 0xe58d6000, 0xe5946018, 0xe58d6004, 0xe5940004,
        0xe12fff35, 0xe28dd008, 0xe584001c, 0xe5841020, 0xeaffffeb, 0x00000000 };
    uint32_t code = ios_host_data_alloc(sizeof loop);
    for (unsigned i = 0; i < 22; i++) arm_exec_write32(code + 4 * i, loop[i]);
    arm_exec_write32(code + 4 * 21, ios_host_make_stub(next));
    return code;
}
/* Start the runner on a new guest thread. */
int ios_host_runner_thread(ios_host_fn next)
{
    uint32_t stack = 0, size = 1u << 20, tls = ios_host_data_alloc(512);
    if (arm_exec_a32_image_map(&stack, size, 4095, 1, 3)) return -1;
    uint32_t args[6] = { 0 };
    return arm_exec_a32_image_thread(ios_host_runner_code(next), stack + size - 16, args, tls);
}

enum { BLOCK_HEAP = 1u<<24, BLOCK_HELPERS = 1u<<25, BLOCK_GLOBAL = 1u<<28 };
static uint32_t block_copy32(uint32_t b)
{
    if (!b) return 0;
    uint32_t flags = arm_exec_read32(b+4), desc = arm_exec_read32(b+16);
    if (flags & BLOCK_GLOBAL) return b;
    if (flags & BLOCK_HEAP) {
        if ((flags & 0xffff) != 0xffff) arm_exec_write32(b+4, flags+1);
        return b;
    }
    uint32_t size = arm_exec_read32(desc+4), dst = arm_exec_malloc(size);
    if (!dst) return 0;
    memcpy(gp(dst), gp(b), size);
    arm_exec_write32(dst, ios_objc_class("__NSMallocBlock__"));
    arm_exec_write32(dst+4, (flags & ~0xffffu) | BLOCK_HEAP | 1);
    if (flags & BLOCK_HELPERS) arm_exec_a32_call(arm_exec_read32(desc+8), dst,b,0,0,NULL,0);
    return dst;
}
static void block_release32(uint32_t b)
{
    if (!b) return;
    uint32_t flags = arm_exec_read32(b+4);
    if (!(flags & BLOCK_HEAP) || (flags & 0xffff)==0xffff) return;
    arm_exec_write32(b+4, --flags);
    if (flags & 0xffff) return;
    if (flags & BLOCK_HELPERS)
        arm_exec_a32_call(arm_exec_read32(arm_exec_read32(b+16)+12),b,0,0,0,NULL,0);
    arm_exec_free(b);
}
static void h_block_assign(ios_reg *r)
{
    uint32_t dst=r[0], src=r[1], field=r[2];
    if (src && !(field & 128)) {
        if (field & 8) {
            uint32_t cell=arm_exec_read32(src+4), flags=arm_exec_read32(cell+8);
            if (!(flags & BLOCK_HEAP)) {
                uint32_t size=arm_exec_read32(cell+12), heap=arm_exec_malloc(size);
                if (!heap) { stop_requested=1; return; }
                memcpy(gp(heap),gp(cell),size);
                arm_exec_write32(heap+8,flags|BLOCK_HEAP|2);
                arm_exec_write32(cell+4,heap);
                arm_exec_write32(heap+4,heap);
                if (flags & BLOCK_HELPERS) arm_exec_a32_call(arm_exec_read32(cell+16),heap,cell,0,0,NULL,0);
                cell=heap;
            } else if ((flags & 0xffff)!=0xffff) arm_exec_write32(cell+8,flags+1);
            src=cell;
        } else if ((field & 7)==7) src=block_copy32(src);
        else if ((field & 7)==3 && !(field & 16)) ios_objc_retain(src);
    }
    arm_exec_write32(dst,src);
}
static void h_block_dispose(ios_reg *r)
{
    uint32_t src=r[0], field=r[1];
    if (!src || (field & 128)) return;
    if (field & 8) {
        uint32_t cell=arm_exec_read32(src+4), flags=arm_exec_read32(cell+8);
        if (!(flags & BLOCK_HEAP) || (flags & 0xffff)==0xffff) return;
        arm_exec_write32(cell+8,--flags);
        if (flags & 0xffff) return;
        if (flags & BLOCK_HELPERS) arm_exec_a32_call(arm_exec_read32(cell+20),cell,0,0,0,NULL,0);
        arm_exec_free(cell);
    } else if ((field & 7)==7) block_release32(src);
    else if ((field & 7)==3 && !(field & 16)) ios_objc_release(r,src);
}
struct dispatch_q {
    uint32_t refs, context, finalizer, busy, concurrent, immortal;
    char label[];
};
struct dispatch_job {
    struct dispatch_job *next;
    uint32_t q, block;
    uint64_t when;
    int sync, done;
};
struct dispatch_worker { struct dispatch_job *active; uint32_t descriptor; };
static struct dispatch_job *jobs, **jobs_tail = &jobs, *sync_jobs[MAX_TID];
static struct dispatch_worker workers[MAX_TID];
static uint32_t main_queue;
static unsigned worker_count;
static uint32_t queue_new(const char *label, int concurrent, int immortal)
{
    uint32_t q = arm_exec_calloc(sizeof(struct dispatch_q) + strlen(label) + 1);
    if (q) {
        struct dispatch_q *p = gp(q);
        p->refs = 1; p->concurrent = concurrent; p->immortal = immortal;
        strcpy(p->label, label);
    }
    return q;
}
static void h_queue_create(ios_reg *r)
{
    r[0] = queue_new(r[0] ? gp(r[0]) : "", r[1] != 0, 0);
}
static void h_dispatch_queue(ios_reg *r)
{
    static uint32_t queues[4];
    unsigned i;
    switch ((int32_t)r[0]) {
    case 2: i=0; break; case 0: i=1; break; case -2: i=2; break;
    case INT16_MIN: i=3; break; default: r[0]=0; return;
    }
    if (r[1]) { r[0]=0; return; }
    if (!queues[i]) queues[i]=queue_new("com.apple.root",1,1);
    r[0]=queues[i];
}
static void queue_drop(uint32_t q)
{
    struct dispatch_q *p=gp(q);
    if (p->immortal || --p->refs) return;
    uint32_t fn=p->finalizer, context=p->context;
    arm_exec_free(q);
    if (fn && context) arm_exec_a32_call(fn,context,0,0,0,NULL,0);
}
static void h_dispatch_release(ios_reg *r)
{
    /* Semaphore cells allocated in the static import arena live until exit. */
    if (r[0] && !(r[0]>=DATA_BASE && r[0]<DATA_BASE+DATA_SIZE)) queue_drop(r[0]);
}
static void h_queue_context(ios_reg *r) { ((struct dispatch_q *)gp(r[0]))->context=r[1]; }
static void h_queue_finalizer(ios_reg *r) { ((struct dispatch_q *)gp(r[0]))->finalizer=r[1]; }

uint32_t ios_dispatch_next(void)
{
    unsigned tid=arm_exec_a32_image_tid();
    if (tid>=MAX_TID) return 0;
    struct dispatch_worker *w=&workers[tid];
    if (w->active) {
        struct dispatch_job *j=w->active;
        w->active=NULL;
        ((struct dispatch_q *)gp(j->q))->busy--;
        if (!j->sync) block_release32(j->block);
        queue_drop(j->q);
        if (j->sync) j->done=1; else free(j);
    }
    uint64_t now=now_ns();
    for (struct dispatch_job **link=&jobs; *link; link=&(*link)->next) {
        struct dispatch_job *j=*link;
        struct dispatch_q *q=gp(j->q);
        if ((j->q==main_queue)!=(tid==0) || j->when>now || (!q->concurrent && q->busy)) continue;
        *link=j->next;
        if (!*link) jobs_tail=link;
        w->active=j;
        q->busy++;
        if (!w->descriptor) w->descriptor=ios_host_data_alloc(36);
        arm_exec_write32(w->descriptor,arm_exec_read32(j->block+12));
        arm_exec_write32(w->descriptor+4,j->block);
        return w->descriptor;
    }
    return 0;
}
static void dispatch_worker_next(ios_reg *r)
{
    r[0]=ios_dispatch_next();
    if (!r[0]) arm_exec_a32_image_yield();
}
static void submit_block(uint32_t q, uint32_t b, int sync, uint64_t when)
{
    unsigned tid=arm_exec_a32_image_tid();
    if (sync && sync_jobs[tid]) {
        struct dispatch_job *j=sync_jobs[tid];
        if (!j->done) { retry(); return; }
        free(j); sync_jobs[tid]=NULL; return;
    }
    struct dispatch_job *j=calloc(1,sizeof *j);
    if (!j) { stop_requested=1; return; }
    j->q=q; j->block=sync ? b : block_copy32(b); j->when=when; j->sync=sync;
    struct dispatch_q *p=gp(q);
    if (!p->immortal) p->refs++;
    *jobs_tail=j; jobs_tail=&j->next;
    if (q!=main_queue && worker_count<2 && ios_host_runner_thread(dispatch_worker_next)>=0) worker_count++;
    if (sync) { sync_jobs[tid]=j; retry(); }
}
static void h_dispatch_async(ios_reg *r) { submit_block(r[0],r[1],0,0); }
static void h_dispatch_sync(ios_reg *r) { submit_block(r[0],r[1],1,0); }
static void h_dispatch_after(ios_reg *r) { submit_block(r[2],r[3],0,((uint64_t)r[1]<<32)|r[0]); }
static void h_dispatch_time(ios_reg *r)
{
    uint64_t t=((uint64_t)r[1]<<32)|r[0];
    int64_t delta=(int64_t)(((uint64_t)r[3]<<32)|r[2]);
    if (!t) t=now_ns();
    if (t!=UINT64_MAX) {
        if (delta<0 && (0-(uint64_t)delta)>=t) t=1;
        else if (delta>0 && UINT64_MAX-t<(uint64_t)delta) t=UINT64_MAX;
        else t+=(uint64_t)delta;
    }
    r[0]=t; r[1]=t>>32;
}

/* qsort: sort a host copy, comparing through the guest comparator on scratch copies of the two elements. */
struct sort_ctx { uint32_t cmp, a, b, size; };
static int sort_compare(const void *x, const void *y, void *arg)
{
    struct sort_ctx *c = arg;
    memcpy(gp(c->a), x, c->size);
    memcpy(gp(c->b), y, c->size);
    return (int32_t)arm_exec_a32_call(c->cmp, c->a, c->b, 0, 0, NULL, 0);
}
static void h_qsort(ios_reg *r)                    /* (base, n, size, cmp) */
{
    if (r[1] < 2 || !r[2]) return;
    struct sort_ctx c = { r[3], arm_exec_malloc(r[2]), arm_exec_malloc(r[2]), r[2] };
    void *copy = malloc((size_t)r[1] * r[2]);
    memcpy(copy, gp(r[0]), (size_t)r[1] * r[2]);
    qsort_r(copy, r[1], r[2], sort_compare, &c);
    memcpy(gp(r[0]), copy, (size_t)r[1] * r[2]);
    free(copy);
    arm_exec_free(c.a);
    arm_exec_free(c.b);
}

/* ---- SjLj unwinding -------------------------------------------------------
 * Each function with cleanups links an on-stack context {prev, call_site,
 * data[4], personality, lsda, jbuf[5]} into a chain; a throw walks it. */
static uint32_t sjlj_head;
static void h_sjlj_register(ios_reg *r) { arm_exec_write32(r[0], sjlj_head); sjlj_head = r[0]; }
static void h_sjlj_unregister(ios_reg *r) { sjlj_head = arm_exec_read32(r[0]); }

/* ---- table --------------------------------------------------------------- */

static void h_dlsym(ios_reg *r);
#define H(n) { "_" #n, h_##n }
static const struct host_symbol table[] = {
    H(malloc), H(calloc), H(free), H(realloc),
    { "__Znwm", h_new }, { "__Znam", h_new }, { "__ZdlPv", h_delete }, { "__ZdaPv", h_delete },
    H(memset), H(bzero), H(strlen), H(strcmp), H(strncmp), H(strcpy), H(strcat), H(strncat),
    { "_memcpy", h_memcpy }, { "_memmove", h_memcpy },
    { "___memcpy_chk", h_memcpy }, { "___memset_chk", h_memset },
    H(atoi), { "_atol", h_atoi }, H(atof), H(abort),
    H(cosf), H(sinf), H(tanf), H(acosf), H(asinf), H(atanf), H(sqrtf), H(floorf), H(roundf), H(abs),
    H(ceilf), H(log10f), H(expf), H(logf), H(fabsf), H(atan2f), H(powf), H(fmodf),
    H(cos), H(sin), H(tan), H(acos), H(asin), H(atan), H(sqrt), H(floor), H(ceil),
    H(log), H(log10), H(exp), H(exp2), H(fabs), H(atan2), H(pow), H(fmod),
    H(ldexp), H(lrintf), H(lround), { "___exp10", h_exp10 },
    { "___sincosf_stret", h_sincosf_stret }, { "___sincos_stret", h_sincos_stret },
    { "___divsi3", h_divsi3 }, { "___udivsi3", h_udivsi3 }, { "___modsi3", h_modsi3 },
    { "___umodsi3", h_umodsi3 }, { "___udivdi3", h_udivdi3 }, { "___umoddi3", h_umoddi3 },
    { "___addsf3", h_addsf3 },
    { "___subsf3", h_subsf3 },
    { "___mulsf3", h_mulsf3 },
    { "___divsf3", h_divsf3 },
    { "___lesf2", h_lesf2 },
    { "___gesf2", h_gesf2 },
    { "___unordsf2", h_unordsf2 },
    { "___adddf3", h_adddf3 },
    { "___subdf3", h_subdf3 },
    { "___muldf3", h_muldf3 },
    { "___divdf3", h_divdf3 },
    { "___ledf2", h_ledf2 },
    { "___gedf2", h_gedf2 },
    { "___unorddf2", h_unorddf2 },
    { "___extendsfdf2", h_extendsfdf2 },
    { "___truncdfsf2", h_truncdfsf2 },
    { "___floatdidf", h_floatdidf },
    { "___floatunsidf", h_floatunsidf },
    { "___floatunsisf", h_floatunsisf },
    { "___floatsidf", h_floatsidf },
    { "___floatsisf", h_floatsisf },
    { "___fixsfsi", h_fixsfsi },
    { "___fixdfsi", h_fixdfsi },
    { "___fixunsdfsi", h_fixunsdfsi },
    { "___fixunsdfdi", h_fixunsdfdi },
    { "___gtdf2", h_gedf2 },
    { "___ltdf2", h_ledf2 },
    { "___eqdf2", h_ledf2 },
    { "___nedf2", h_ledf2 },
    { "___gtsf2", h_gesf2 },
    { "___ltsf2", h_lesf2 },
    { "___eqsf2", h_lesf2 },
    { "___nesf2", h_lesf2 },
    { "___moddi3", h_moddi3 }, { "___divdi3", h_divdi3 }, { "___fixdfdi", h_fixdfdi }, { "___fixsfdi", h_fixsfdi },
    { "___fixunssfdi", h_fixunssfdi }, { "___floatdisf", h_floatdisf },
    { "___floatundidf", h_floatundidf }, { "___stack_chk_fail", h_stack_chk_fail },
    { "__Unwind_SjLj_Register", h_sjlj_register }, { "__Unwind_SjLj_Unregister", h_sjlj_unregister },
    H(snprintf), H(sprintf), { "___snprintf_chk", h_snprintf_chk }, { "___sprintf_chk", h_sprintf_chk },
    H(vsnprintf), H(vsprintf), { "___vsnprintf_chk", h_vsnprintf_chk }, H(printf), H(puts),
    H(memchr), H(memcmp), H(memset_pattern16), H(strncpy), H(strcasecmp), H(strcspn),
    H(strchr), H(strrchr), H(strstr), H(strdup), H(strerror), H(strtod), H(strtol),
    H(strtoll), H(strtoull), H(rand), { "_random", h_rand }, H(srand), { "_srandom", h_srand },
    H(time), H(tzset), H(localtime), H(localtime_r), H(strftime), H(rintf), H(mach_timebase_info),
    { "_reallocf", h_realloc },
    H(fopen), H(fclose), H(fread), H(fwrite), H(fseek), H(ftell), H(rewind), H(feof), H(ferror),
    H(fputs), H(fputc), H(fprintf), { "___cxa_atexit", h_cxa_atexit },
    { "___cxa_guard_acquire", h_guard_acquire }, { "___cxa_guard_release", h_guard_release },
    { "___cxa_guard_abort", h_nothing }, { "___cxa_pure_virtual", h_pure_virtual },
    { "_setjmp", h_setjmp }, { "__setjmp", h_setjmp }, { "_longjmp", h_longjmp },
    { "_arc4random", h_arc4random }, { "_dispatch_once", h_dispatch_once }, { "_dispatch_once_f", h_dispatch_once_f },
    { "__Block_object_assign", h_block_assign }, { "__Block_object_dispose", h_block_dispose },
    { "_dispatch_queue_create", h_queue_create }, { "_dispatch_set_context", h_queue_context },
    { "_dispatch_set_finalizer_f", h_queue_finalizer }, { "_dispatch_release", h_dispatch_release },
    { "_dispatch_sync", h_dispatch_sync }, { "_dispatch_time", h_dispatch_time }, { "_dispatch_after", h_dispatch_after },
    { "_dispatch_async", h_dispatch_async }, { "_dispatch_get_global_queue", h_dispatch_queue },
    H(getenv), H(sysctlbyname), H(stat), { "_lstat", h_stat }, { "_socket", h_fail }, { "_connect", h_fail },
    { "_bind", h_fail }, { "_listen", h_fail }, { "_accept", h_fail }, { "_send", h_fail },
    { "_recv", h_fail }, { "_select", h_fail }, { "_setsockopt", h_fail }, { "_fcntl", h_fail },
    { "_uname", h_fail }, { "_getifaddrs", h_fail },
    { "_freeifaddrs", h_nothing }, { "_gethostbyname", h_zero },
    { "_inflateInit_", h_inflateInit }, { "_inflateInit2_", h_inflateInit2 }, H(inflate), H(inflateEnd),
    H(inflateReset), H(crc32),
    { "___tolower", h_tolower }, { "___toupper", h_toupper }, { "___maskrune", h_maskrune },
    { "_tolower", h_tolower }, { "_toupper", h_toupper },
    H(sscanf), H(qsort),
    { "_objc_sync_enter", h_sync_enter }, { "_objc_sync_exit", h_sync_exit },
    { "_pthread_mutex_init", h_mutex_init }, { "_pthread_mutex_destroy", h_mutex_destroy },
    { "_pthread_mutex_lock", h_mutex_lock }, { "_pthread_mutex_trylock", h_mutex_trylock },
    { "_pthread_mutex_unlock", h_mutex_unlock },
    { "_pthread_mutexattr_init", h_zero }, { "_pthread_mutexattr_destroy", h_zero },
    { "_pthread_mutexattr_settype", h_mutexattr_settype },
    { "_pthread_cond_init", h_zero }, { "_pthread_cond_destroy", h_zero },
    { "_pthread_cond_wait", h_cond_wait }, { "_pthread_cond_timedwait", h_cond_timedwait },
    { "_pthread_cond_signal", h_cond_signal }, { "_pthread_cond_broadcast", h_cond_signal },
    { "_pthread_attr_init", h_zero }, { "_pthread_attr_destroy", h_zero },
    { "_pthread_attr_setdetachstate", h_zero }, { "_pthread_attr_setschedparam", h_zero },
    { "_pthread_attr_setschedpolicy", h_zero }, { "_pthread_attr_setstacksize", h_zero },
    { "_pthread_create", h_pthread_create }, { "_pthread_join", h_pthread_join },
    { "_pthread_detach", h_zero }, { "_pthread_self", h_pthread_self },
    { "_pthread_main_np", h_pthread_main_np }, { "_pthread_threadid_np", h_pthread_threadid_np },
    { "_pthread_equal", h_pthread_equal }, { "_pthread_key_create", h_key_create },
    { "_pthread_getspecific", h_getspecific }, { "_pthread_setspecific", h_setspecific },
    { "_pthread_once", h_pthread_once }, { "_pthread_setname_np", h_zero },
    { "_usleep", h_usleep }, { "_sleep", h_sleep }, { "_nanosleep", h_nanosleep }, { "_sched_yield", h_sched_yield },
    { "_dispatch_semaphore_create", h_sem_create }, { "_dispatch_semaphore_wait", h_dispatch_sem_wait },
    { "_dispatch_semaphore_signal", h_dispatch_sem_signal },
    { "_semaphore_create", h_mach_sem_create }, { "_semaphore_wait", h_mach_sem_wait },
    { "_semaphore_signal", h_mach_sem_signal }, { "_semaphore_destroy", h_zero },
    { "_dlsym", h_dlsym },
    H(signal), H(sigaction), H(opendir), H(readdir), H(closedir), H(access), H(chdir), H(gettimeofday), H(clock), H(mach_absolute_time), { "___error", h_error },
};

/* ---- binding ------------------------------------------------------------- */

static int map_regions(void)
{
    if (mapped) return 0;
    /* svc #imm ; bx ip (ip = lr unless a handler jumps), one pair per symbol; filled on demand below. */
    static uint8_t blank[STUB_SIZE];
    if (arm_exec_a32_image_segment((void *)"[ios stubs]", STUB_BASE, STUB_SIZE, 7,
                                   blank, STUB_SIZE, 0) ||
        arm_exec_a32_image_segment((void *)"[ios data]", DATA_BASE, DATA_SIZE, 3,
                                   NULL, 0, 0))
        return -1;
    mapped = 1;
    return 0;
}

/* Imports that are data, not code: classes, constants, C++ type info, stdio. */
static int has_suffix(const char *s, const char *suffix)
{
    size_t a = strlen(s), b = strlen(suffix);
    return a >= b && !strcmp(s + a - b, suffix);
}

static int is_data_symbol(const char *s)
{
    static const char *const prefix[] = {
        "_OBJC_", "__OBJC_", "__objc_empty", "__NSConcrete", "___CFConstant", "__ZTV",
        "__ZTI", "___stdinp", "___stderrp", "___stdoutp", "___stack_chk_guard",
        "_NSFileSystem", "_NSHTTPCookie", "_AVAudioSessionCategory", "__DefaultRuneLocale", "_CGRectZero", "_CGPointZero", "_CGSizeZero", "_NSFoundationVersionNumber",
    };
    static const char *const suffix[] = {
        "Notification", "Key", "Mode", "Domain", "Name", "Type", "Option", "Options",
        "Property", "Class",
    };
    for (size_t i = 0; i < sizeof prefix / sizeof *prefix; i++)
        if (!strncmp(s, prefix[i], strlen(prefix[i]))) return 1;
    if (s[0] == '_' && s[1] == 'k' && s[2] >= 'A' && s[2] <= 'Z') return 1;
    for (size_t i = 0; i < sizeof suffix / sizeof *suffix; i++)
        if (has_suffix(s, suffix[i]) && s[0] == '_' && s[1] >= 'A' && s[1] <= 'Z') return 1;
    return 0;
}

/* Extra C functions registered by other host modules (Foundation, UIKit, ...). */
static struct { const char *name; host_fn fn; } *extra;
static size_t extra_count, extra_cap;
void ios_host_add_functions(const char *const *names, const void *fns, size_t count)
{
    const host_fn *f = fns;
    for (size_t i = 0; i < count; i++) {
        if (extra_count == extra_cap) {
            extra_cap = extra_cap ? extra_cap * 2 : 64;
            extra = realloc(extra, extra_cap * sizeof *extra);
        }
        extra[extra_count].name = names[i];
        extra[extra_count++].fn = f[i];
    }
}

/* dlsym: only symbols this host really implements resolve; the rest are absent, as an optional API would be. */
static int has_handler(const char *name)
{
    for (size_t i = 0; i < sizeof table / sizeof *table; i++) if (!strcmp(table[i].name, name)) return 1;
    for (size_t i = 0; i < extra_count; i++) if (!strcmp(extra[i].name, name)) return 1;
    return ios_objc_function(name) != NULL || !strncmp(name, "_gl", 3);
}
static void h_dlsym(ios_reg *r)
{
    char name[256];
    snprintf(name, sizeof name, "_%s", (char *)gp(r[1]));
    uint32_t address = 0;
    r[0] = has_handler(name) && ios_host_resolve(name, &address) ? address : 0;
}

static void dump_slots(void)
{
    for (unsigned i = 0; i < slot_count; i++)
        fprintf(stderr, "[slot] %#x %s%s\n", slots[i].address, slots[i].name, slots[i].native ? " (native)" : slots[i].data ? " (data)" : "");
}

int ios_host_resolve(const char *name, uint32_t *address)
{
    static int registered;
    if (!registered && getenv("LUNARIA_TRACE_IOS_SLOTS")) { registered = 1; atexit(dump_slots); }
    for (unsigned i = 0; i < slot_count; i++)
        if (!strcmp(slots[i].name, name)) { *address = slots[i].address; return 1; }
    if (map_regions() || slot_count >= MAX_SYMBOLS) return 0;
    unsigned n = slot_count++;
    slots[n].name = strdup(name);
    for (size_t i = 0; i < sizeof table / sizeof *table; i++)
        if (!strcmp(table[i].name, name)) slots[n].fn = table[i].fn;
    if (!slots[n].fn) slots[n].fn = ios_objc_function(name);
    for (size_t i = 0; !slots[n].fn && i < extra_count; i++)
        if (!strcmp(extra[i].name, name)) slots[n].fn = extra[i].fn;
    if (!strcmp(name, "___CFConstantStringClassReference") || !strcmp(name, "__NSConcreteStackBlock") ||
        !strcmp(name, "__NSConcreteGlobalBlock")) {
        const char *cls = !strncmp(name, "___CF", 5) ? "__NSCFConstantString" :
                          strstr(name, "Stack") ? "__NSStackBlock__" : "__NSGlobalBlock__";
        slots[n].data = 1;
        slots[n].address = ios_objc_class_cell(cls, 0);
        *address = slots[n].address;
        return 1;
    }
    if (!strncmp(name, "_OBJC_CLASS_$_", 14) || !strncmp(name, "_OBJC_METACLASS_$_", 18)) {
        int meta = name[6] == 'M';
        slots[n].data = 1;
        slots[n].address = ios_objc_class_cell(name + (meta ? 18 : 14), meta);
        *address = slots[n].address;
        return 1;
    }
    /* GL and other emulator services: the stub traps straight into the emulator's own handler. */
    if (!slots[n].fn && !is_data_symbol(name) && (!strncmp(name, "_gl", 3) || !strncmp(name, "_egl", 4))) {
        char base[128];
        snprintf(base, sizeof base, "%s", name + 1);
        uint32_t svc = arm_exec_svc_for_symbol(base);
        size_t len = strlen(base);
        if (svc == UINT32_MAX && len > 3 && !strcmp(base + len - 3, "OES")) {
            base[len - 3] = 0;
            svc = arm_exec_svc_for_symbol(base);
        }
        if (svc != UINT32_MAX) {
            slots[n].native = IOS_NATIVE_SVC + svc;
            slots[n].address = STUB_BASE + 8 * n;
            arm_exec_write32(slots[n].address, 0xef000000u | slots[n].native);
            arm_exec_write32(slots[n].address + 4, 0xe12fff1eu);   /* bx lr */
            *address = slots[n].address;
            return 1;
        }
    }
    if (!strcmp(name, "__dispatch_main_q")) {
        if (!main_queue) main_queue=queue_new("com.apple.main-thread",0,1);
        slots[n].data=1;
        *address=slots[n].address=main_queue;
        return 1;
    }
    if (!strcmp(name, "_mach_task_self_")) {
        slots[n].data=1;
        slots[n].address=ios_host_data_alloc(4);
        arm_exec_write32(slots[n].address,ios_task_self_port());
        *address=slots[n].address;
        return 1;
    }
    if (!strcmp(name, "_tzname")) {
        slots[n].data = 1;
        slots[n].address = tz_cell = data_top;
        data_top += 8;
        publish_zone();
        *address = tz_cell;
        return 1;
    }
    if (!strcmp(name, "__ZNSs4_Rep20_S_empty_rep_storageE") ||
        !strcmp(name, "__ZNSs4_Rep11_S_terminalE")) {
        slots[n].data = 1;
        slots[n].address = ios_host_data_alloc(16);
        *address = slots[n].address;
        return *address != 0;
    }
    if (!slots[n].fn && is_data_symbol(name)) {
        slots[n].data = 1;
        slots[n].address = data_top;
        data_top += !strcmp(name, "__DefaultRuneLocale") ? 4224 : 64;
        /* Named string constants (notification names, dictionary keys, run loop modes). */
        if (string_maker && strncmp(name, "_OBJC_", 6) && strncmp(name, "__", 2) && strncmp(name, "___", 3) &&
            strncmp(name, "_CG", 3) && strncmp(name, "_NSFoundation", 13))
        {
            const char *value = name + 1;
            if (!strncmp(name, "_NSHTTPCookie", 13)) value = name + 13;
            if (!strncmp(name, "_kCAGravity", 11) || !strncmp(name, "_kCAFilter", 10)) {
                value += !strncmp(name, "_kCAGravity", 11) ? 10 : 9;
                char literal[64];
                snprintf(literal, sizeof literal, "%s", value);
                if (literal[0] >= 'A' && literal[0] <= 'Z') literal[0] += 'a' - 'A';
                arm_exec_write32(slots[n].address, string_maker(literal));
            } else arm_exec_write32(slots[n].address, string_maker(value));
        }
        if (!strcmp(name, "_NSFoundationVersionNumber")) {
            double v = 1349.0;
            uint64_t bits;
            memcpy(&bits, &v, 8);
            arm_exec_write32(slots[n].address, (uint32_t)bits);
            arm_exec_write32(slots[n].address + 4, (uint32_t)(bits >> 32));
        }
        if (!strcmp(name, "__DefaultRuneLocale")) fill_rune_locale(slots[n].address);
        if (!strcmp(name, "___stdinp")) arm_exec_write32(slots[n].address, file_cell(0));
        if (!strcmp(name, "___stdoutp")) arm_exec_write32(slots[n].address, file_cell(1));
        if (!strcmp(name, "___stderrp")) arm_exec_write32(slots[n].address, file_cell(2));
        if (!strcmp(name, "___stack_chk_guard")) arm_exec_write32(slots[n].address, 0xc0ffee00u);
        if (data_top > DATA_BASE + DATA_SIZE) return 0;
    } else {
        slots[n].address = STUB_BASE + 8 * n;
        arm_exec_write32(slots[n].address, 0xef000000u | (IOS_HOST_SVC + n)); /* svc */
        arm_exec_write32(slots[n].address + 4, 0xe12fff1cu);                    /* bx ip */
    }
    *address = slots[n].address;
    return 1;
}

/* A callable guest address for a host handler (an IMP for a host method). */
uint32_t ios_host_make_stub(host_fn fn)
{
    for (unsigned i = 0; i < slot_count; i++)
        if (slots[i].fn == fn && !slots[i].data) return slots[i].address;
    if (map_regions() || slot_count >= MAX_SYMBOLS) return 0;
    unsigned n = slot_count++;
    slots[n].name = strdup("<imp>");
    slots[n].fn = fn;
    slots[n].address = STUB_BASE + 8 * n;
    arm_exec_write32(slots[n].address, 0xef000000u | (IOS_HOST_SVC + n));
    arm_exec_write32(slots[n].address + 4, 0xe12fff1cu);
    return slots[n].address;
}

int ios_host_stopped(void) { return stop_requested; }

int ios_host_svc(uint32_t immediate, uint32_t *guest)
{
    /* Handlers take registers as ios_reg, which is wider than an ARMv7 register. */
    ios_reg regs[16];
    for (unsigned i = 0; i < 16; i++) regs[i] = guest[i];
    unsigned n = immediate - IOS_HOST_SVC;
    if (n >= slot_count || slots[n].data) return -1;
    if (!slots[n].fn) {
        fprintf(stderr, "[ios] unimplemented import %s called from lr=%#x (r0-r3 %#x %#x %#x %#x)\n",
                slots[n].name, regs[14], regs[0], regs[1], regs[2], regs[3]);
        return -1;
    }
    static int trace = -1;
    if (trace < 0) trace = getenv("LUNARIA_TRACE_IOS_CALLS") != NULL;
    if (trace) fprintf(stderr, "[call] t%u %s(%#x, %#x, %#x, %#x) lr=%#x\n", arm_exec_a32_image_tid(), slots[n].name, (unsigned)regs[0], (unsigned)regs[1], (unsigned)regs[2], (unsigned)regs[3], (unsigned)regs[14]);
    static uint32_t watch = 1, last;
    if (watch == 1) { const char *w = getenv("LUNARIA_TRACE_IOS_WATCH"); watch = w ? (uint32_t)strtoul(w, NULL, 16) : 0; }
    if (watch) {
        uint32_t now_value = arm_exec_read32(watch);
        if (now_value != last) fprintf(stderr, "[watch] %#x: %#x -> %#x before %s lr=%#x\n", watch, last, now_value, slots[n].name, (unsigned)regs[14]);
        last = now_value;
    }
    /* Handlers may run guest code (nested calls) that enters this function again: keep this call's own
     * jump target and stub apart from the outer one. */
    uint32_t outer_jump = jump_target, outer_stub = current_stub;
    jump_target = 0;
    current_stub = slots[n].address;
    slots[n].fn(regs);
    for (unsigned i = 0; i < 16; i++) guest[i] = (uint32_t)regs[i];
    uint32_t mine = jump_target;
    jump_target = outer_jump;
    current_stub = outer_stub;
    if (watch && arm_exec_read32(watch) != last) {
        fprintf(stderr, "[watch] %#x: %#x -> %#x BY %s(%#x,%#x,%#x) lr=%#x\n", watch, last, arm_exec_read32(watch), slots[n].name, (unsigned)regs[0], (unsigned)regs[1], (unsigned)regs[2], (unsigned)regs[14]);
        last = arm_exec_read32(watch);
    }
    if (mine == 0xffffffffu) stop_requested = 1;
    if (stop_requested) return -1;
    guest[12] = mine ? mine : (uint32_t)regs[14];
    return 0;
}

/* A stub that traps into emulator service `svc` (for a host method that hands over to it). */
uint32_t ios_host_native_stub(const char *symbol)
{
    static unsigned head;
    for (unsigned link = head; link; link = slots[link - 1].next_native) {
        if (!strcmp(slots[link - 1].name, symbol)) return slots[link - 1].address;
    }
    uint32_t svc = arm_exec_svc_for_symbol(symbol);
    if (svc == UINT32_MAX || map_regions() || slot_count >= MAX_SYMBOLS) return 0;
    unsigned n = slot_count++;
    slots[n].next_native = head;
    head = n + 1;
    slots[n].name = strdup(symbol);
    slots[n].native = IOS_NATIVE_SVC + svc;
    slots[n].address = STUB_BASE + 8 * n;
    arm_exec_write32(slots[n].address, 0xef000000u | slots[n].native);
    arm_exec_write32(slots[n].address + 4, 0xe12fff1eu);
    return slots[n].address;
}

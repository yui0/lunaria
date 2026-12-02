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

typedef void (*host_fn)(uint32_t *r);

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

static inline double dbl(const uint32_t *r, int i)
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

static inline void ret_dbl(uint32_t *r, double d)
{
    uint64_t bits;
    memcpy(&bits, &d, 8);
    r[0] = (uint32_t)bits;
    r[1] = (uint32_t)(bits >> 32);
}

static inline void ret_flt(uint32_t *r, float f) { memcpy(&r[0], &f, 4); }

static inline uint32_t stack_arg(const uint32_t *r, unsigned i)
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
static void h_malloc(uint32_t *r) { r[0] = alloc_zeroed_if_large(r[0]); }
static void h_calloc(uint32_t *r)
{
    uint64_t n = (uint64_t)r[0] * r[1];
    r[0] = n > UINT32_MAX ? 0 : arm_exec_calloc(n ? (uint32_t)n : 1);
}
static void h_free(uint32_t *r) { arm_exec_free(r[0]); }
static void h_realloc(uint32_t *r)
{
    if (!r[0]) r[0] = arm_exec_malloc(r[1] ? r[1] : 1);
    else r[0] = arm_exec_realloc(r[0], r[1] ? r[1] : 1);
}
static void h_new(uint32_t *r) { r[0] = alloc_zeroed_if_large(r[0]); }
static void h_delete(uint32_t *r) { arm_exec_free(r[0]); }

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
static void h_memcpy(uint32_t *r)
{
    trace_range("memcpy", r[0], r[1], r[2], r[14]);
    uint32_t dst = r[0];
    if (r[2]) memmove(gp(r[0]), gp(r[1]), r[2]);
    r[0] = dst;
}
static void h_memset(uint32_t *r)
{
    trace_range("memset", r[0], r[1], r[2], r[14]);
    uint32_t dst = r[0];
    if (r[2]) memset(gp(r[0]), (int)r[1], r[2]);
    r[0] = dst;
}
static void h_bzero(uint32_t *r) { if (r[1]) memset(gp(r[0]), 0, r[1]); }
static void h_strlen(uint32_t *r) { r[0] = (uint32_t)strlen(gp(r[0])); }
static void h_strcmp(uint32_t *r) { r[0] = (uint32_t)strcmp(gp(r[0]), gp(r[1])); }
static void h_strncmp(uint32_t *r) { r[0] = (uint32_t)strncmp(gp(r[0]), gp(r[1]), r[2]); }
static void h_strcpy(uint32_t *r) { uint32_t d = r[0]; strcpy(gp(r[0]), gp(r[1])); r[0] = d; }
static void h_strcat(uint32_t *r) { uint32_t d = r[0]; strcat(gp(r[0]), gp(r[1])); r[0] = d; }
static void h_atoi(uint32_t *r) { r[0] = (uint32_t)atoi(gp(r[0])); }
static void h_atof(uint32_t *r) { ret_dbl(r, atof(gp(r[0]))); }
static int stop_requested;
static uint32_t jump_target;
void ios_host_jump(uint32_t pc) { jump_target = pc; }

uint32_t ios_host_data_alloc(uint32_t size)
{
    uint32_t at = data_top;
    data_top += (size + 15) & ~15u;
    return at;
}
static void h_abort(uint32_t *r)
{
    fprintf(stderr, "[ios] abort() called from lr=%#x\n", r[14]);
    stop_requested = 1;
}

/* ---- math (softfp: floats in r0.., doubles in aligned pairs) ------------- */

#define F1(n, fn) static void h_##n(uint32_t *r) { ret_flt(r, fn(flt(r[0]))); }
#define F2(n, fn) static void h_##n(uint32_t *r) { ret_flt(r, fn(flt(r[0]), flt(r[1]))); }
#define D1(n, fn) static void h_##n(uint32_t *r) { ret_dbl(r, fn(dbl(r, 0))); }
#define D2(n, fn) static void h_##n(uint32_t *r) { ret_dbl(r, fn(dbl(r, 0), dbl(r, 2))); }
F1(cosf, cosf) F1(sinf, sinf) F1(tanf, tanf) F1(acosf, acosf) F1(asinf, asinf)
F1(atanf, atanf) F1(sqrtf, sqrtf) F1(floorf, floorf) F1(ceilf, ceilf)
F1(log10f, log10f) F1(expf, expf) F1(logf, logf) F1(fabsf, fabsf)
F2(atan2f, atan2f) F2(powf, powf) F2(fmodf, fmodf)
D1(cos, cos) D1(sin, sin) D1(tan, tan) D1(acos, acos) D1(asin, asin) D1(atan, atan)
D1(sqrt, sqrt) D1(floor, floor) D1(ceil, ceil) D1(log, log) D1(log10, log10)
D1(exp, exp) D1(exp2, exp2) D1(fabs, fabs)
D2(atan2, atan2) D2(pow, pow) D2(fmod, fmod)
static void h_ldexp(uint32_t *r) { ret_dbl(r, ldexp(dbl(r, 0), (int)r[2])); }
static void h_lrintf(uint32_t *r) { r[0] = (uint32_t)lrintf(flt(r[0])); }
static void h_lround(uint32_t *r) { r[0] = (uint32_t)lround(dbl(r, 0)); }
static void h_exp10(uint32_t *r) { ret_dbl(r, pow(10.0, dbl(r, 0))); }
/* __sincosf_stret returns {sin, cos} in r0,r1 (floats), the double form in r0-r3. */
static void h_sincosf_stret(uint32_t *r)
{
    float a = flt(r[0]);
    ret_flt(r, sinf(a));
    float c = cosf(a);
    memcpy(&r[1], &c, 4);
}
static void h_sincos_stret(uint32_t *r)
{
    double a = dbl(r, 0), s = sin(a), c = cos(a);
    uint64_t sb, cb;
    memcpy(&sb, &s, 8);
    memcpy(&cb, &c, 8);
    r[0] = (uint32_t)sb; r[1] = (uint32_t)(sb >> 32);
    r[2] = (uint32_t)cb; r[3] = (uint32_t)(cb >> 32);
}

/* ---- compiler runtime ---------------------------------------------------- */

static void h_divsi3(uint32_t *r) { r[0] = r[1] ? (uint32_t)((int32_t)r[0] / (int32_t)r[1]) : 0; }
static void h_udivsi3(uint32_t *r) { r[0] = r[1] ? r[0] / r[1] : 0; }
static void h_modsi3(uint32_t *r) { r[0] = r[1] ? (uint32_t)((int32_t)r[0] % (int32_t)r[1]) : 0; }
static void h_umodsi3(uint32_t *r) { r[0] = r[1] ? r[0] % r[1] : 0; }
static void ret64(uint32_t *r, uint64_t v) { r[0] = (uint32_t)v; r[1] = (uint32_t)(v >> 32); }
static void h_udivdi3(uint32_t *r)
{
    uint64_t a = (uint64_t)r[1] << 32 | r[0], b = (uint64_t)r[3] << 32 | r[2];
    ret64(r, b ? a / b : 0);
}
static void h_umoddi3(uint32_t *r)
{
    uint64_t a = (uint64_t)r[1] << 32 | r[0], b = (uint64_t)r[3] << 32 | r[2];
    ret64(r, b ? a % b : 0);
}
static void h_divdi3(uint32_t *r)
{
    int64_t a = (int64_t)((uint64_t)r[1] << 32 | r[0]), b = (int64_t)((uint64_t)r[3] << 32 | r[2]);
    ret64(r, b ? (uint64_t)(a / b) : 0);
}
static void h_fixdfdi(uint32_t *r) { ret64(r, (uint64_t)(int64_t)dbl(r, 0)); }
static void h_fixsfdi(uint32_t *r) { ret64(r, (uint64_t)(int64_t)flt(r[0])); }
static void h_fixunssfdi(uint32_t *r) { ret64(r, (uint64_t)flt(r[0])); }
static void h_floatdisf(uint32_t *r) { ret_flt(r, (float)(int64_t)((uint64_t)r[1] << 32 | r[0])); }
static void h_floatundidf(uint32_t *r) { ret_dbl(r, (double)((uint64_t)r[1] << 32 | r[0])); }
static void h_stack_chk_fail(uint32_t *r)
{
    fprintf(stderr, "[ios] stack smashing detected, lr=%#x\n", r[14]);
    stop_requested = 1;
}

/* ---- time ---------------------------------------------------------------- */

static void h_gettimeofday(uint32_t *r)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    if (r[0]) {
        arm_exec_write32(r[0], (uint32_t)tv.tv_sec);
        arm_exec_write32(r[0] + 4, (uint32_t)tv.tv_usec);
    }
    r[0] = 0;
}
static void h_clock(uint32_t *r) { r[0] = (uint32_t)clock(); }
static void h_mach_absolute_time(uint32_t *r)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    ret64(r, (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec);
}

/* ---- error / stdio streams ---------------------------------------------- */

static uint32_t errno_cell;
static void h_error(uint32_t *r)
{
    if (!errno_cell) errno_cell = arm_exec_calloc(4);
    r[0] = errno_cell;
}

/* ---- printf family ---------------------------------------------------------
 * Arguments come from the call registers and stack (variadic call) or from an
 * ARM va_list, which is one pointer to the next argument word. */
struct va {
    const uint32_t *r;   /* variadic call: registers, else NULL */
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

static void sprintf_common(uint32_t *r, uint32_t dst, uint32_t cap, uint32_t fmt, struct va a)
{
    int n = format_to_guest(dst, cap, gp(fmt), &a);
    if (n < 0) n = 0;
    if (getenv("LUNARIA_TRACE_IOS_FORMAT")) fprintf(stderr, "[format] \"%s\" -> \"%s\"\n", (char *)gp(fmt), (char *)gp(dst));
    r[0] = (uint32_t)n;
}
static void h_snprintf(uint32_t *r)
{
    struct va a = { r, r[13], 3, 0 };
    sprintf_common(r, r[0], r[1], r[2], a);
}
static void h_sprintf(uint32_t *r)
{
    struct va a = { r, r[13], 2, 0 };
    sprintf_common(r, r[0], 0x7fffffff, r[1], a);
}
static void h_snprintf_chk(uint32_t *r) /* (dst, len, flag, slen, fmt, ...) */
{
    struct va a = { r, r[13], 5, 0 };
    sprintf_common(r, r[0], r[1], stack_arg(r, 0) /* fmt is arg 4 */, a);
}
static void h_sprintf_chk(uint32_t *r) /* (dst, flag, slen, fmt, ...) */
{
    struct va a = { r, r[13], 4, 0 };
    sprintf_common(r, r[0], 0x7fffffff, r[3], a);
}
static void h_vsnprintf(uint32_t *r)
{
    struct va a = { NULL, 0, 0, r[3] };
    sprintf_common(r, r[0], r[1], r[2], a);
}
static void h_vsprintf(uint32_t *r)
{
    struct va a = { NULL, 0, 0, r[2] };
    sprintf_common(r, r[0], 0x7fffffff, r[1], a);
}
static void h_vsnprintf_chk(uint32_t *r) /* (dst, len, flag, slen, fmt, ap) */
{
    struct va a = { NULL, 0, 0, stack_arg(r, 1) };
    sprintf_common(r, r[0], r[1], stack_arg(r, 0), a);
}
static void h_printf(uint32_t *r)
{
    char buf[4096];
    struct va a = { r, r[13], 1, 0 };
    int n = guest_format(buf, sizeof buf, gp(r[0]), &a);
    fwrite(buf, 1, (size_t)(n < (int)sizeof buf ? n : (int)sizeof buf - 1), stdout);
    r[0] = (uint32_t)n;
}
static void h_puts(uint32_t *r) { puts(gp(r[0])); r[0] = 1; }

/* Format with a variadic argument list that starts at register r[first] (stack after r3). */
int ios_host_format(char *out, size_t cap, const char *fmt, const uint32_t *r, uint32_t first)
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

static void h_memchr(uint32_t *r)
{
    const char *p = memchr(gp(r[0]), (int)r[1], r[2]);
    r[0] = p ? r[0] + (uint32_t)(p - (const char *)gp(r[0])) : 0;
}
static void h_memcmp(uint32_t *r) { r[0] = (uint32_t)memcmp(gp(r[0]), gp(r[1]), r[2]); }
static void h_memset_pattern16(uint32_t *r)
{
    uint8_t *d = gp(r[0]);
    const uint8_t *p = gp(r[1]);
    for (uint32_t i = 0; i < r[2]; i++) d[i] = p[i & 15];
}
static void h_strncpy(uint32_t *r) { uint32_t d = r[0]; strncpy(gp(r[0]), gp(r[1]), r[2]); r[0] = d; }
static void h_strcasecmp(uint32_t *r) { r[0] = (uint32_t)strcasecmp(gp(r[0]), gp(r[1])); }
static void h_strcspn(uint32_t *r) { r[0] = (uint32_t)strcspn(gp(r[0]), gp(r[1])); }
static void h_strchr(uint32_t *r)
{
    const char *p = strchr(gp(r[0]), (int)r[1]);
    r[0] = p ? r[0] + (uint32_t)(p - (const char *)gp(r[0])) : 0;
}
static void h_strrchr(uint32_t *r)
{
    const char *p = strrchr(gp(r[0]), (int)r[1]);
    r[0] = p ? r[0] + (uint32_t)(p - (const char *)gp(r[0])) : 0;
}
static void h_strstr(uint32_t *r)
{
    const char *p = strstr(gp(r[0]), gp(r[1]));
    r[0] = p ? r[0] + (uint32_t)(p - (const char *)gp(r[0])) : 0;
}
static void h_strdup(uint32_t *r)
{
    size_t n = strlen(gp(r[0])) + 1;
    uint32_t d = arm_exec_malloc((uint32_t)n);
    if (d) memcpy(gp(d), gp(r[0]), n);
    r[0] = d;
}
static void h_strerror(uint32_t *r)
{
    static uint32_t cell;
    if (!cell) cell = arm_exec_malloc(128);
    snprintf(gp(cell), 128, "%s", strerror((int)r[0]));
    r[0] = cell;
}
/* strtod/strtol/...: the end pointer is translated back to a guest address. */

static void h_strtod(uint32_t *r)
{
    char *end;
    double v = strtod(gp(r[0]), &end);
    if (r[1]) arm_exec_write32(r[1], r[0] + (uint32_t)(end - (char *)gp(r[0])));
    ret_dbl(r, v);
}
static void h_strtol(uint32_t *r)
{
    char *end;
    long v = strtol(gp(r[0]), &end, (int)r[2]);
    if (r[1]) arm_exec_write32(r[1], r[0] + (uint32_t)(end - (char *)gp(r[0])));
    r[0] = (uint32_t)v;
}
static void h_strtoll(uint32_t *r)
{
    char *end;
    long long v = strtoll(gp(r[0]), &end, (int)r[2]);
    if (r[1]) arm_exec_write32(r[1], r[0] + (uint32_t)(end - (char *)gp(r[0])));
    ret64(r, (uint64_t)v);
}
static void h_strtoull(uint32_t *r)
{
    char *end;
    unsigned long long v = strtoull(gp(r[0]), &end, (int)r[2]);
    if (r[1]) arm_exec_write32(r[1], r[0] + (uint32_t)(end - (char *)gp(r[0])));
    ret64(r, v);
}
static void h_rand(uint32_t *r) { r[0] = (uint32_t)rand(); }
static void h_srand(uint32_t *r) { srand(r[0]); }
static void h_time(uint32_t *r)
{
    uint32_t t = (uint32_t)time(NULL);
    if (r[0]) arm_exec_write32(r[0], t);
    r[0] = t;
}
static void h_rintf(uint32_t *r) { ret_flt(r, rintf(flt(r[0]))); }
static void h_zero(uint32_t *r) { r[0] = 0; }
static void h_one(uint32_t *r) { r[0] = 1; }
static void h_mach_timebase_info(uint32_t *r)
{
    arm_exec_write32(r[0], 1);
    arm_exec_write32(r[0] + 4, 1);
    r[0] = 0;
}

/* ---- guest paths and stdio ---------------------------------------------------
 * The app sees the paths of a real install; they map onto host directories. */
#define BUNDLE_VIRT "/var/containers/Bundle/Application/00000000-0000-0000-0000-000000000001"
#define DATA_VIRT "/var/mobile/Containers/Data/Application/00000000-0000-0000-0000-000000000002"
static char bundle_dir[1024], data_dir[1024];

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

/* Translate a guest path to a host path; returns out. */
const char *ios_host_path(const char *guest, char *out, size_t cap)
{
    if (!bundle_dir[0] && getenv("LUNARIA_IOS_BUNDLE_BASE"))
        ios_host_set_dirs(getenv("LUNARIA_IOS_BUNDLE_BASE"), getenv("LUNARIA_IOS_DATA_BASE"));
    if (!strncmp(guest, BUNDLE_VIRT, sizeof BUNDLE_VIRT - 1))
        snprintf(out, cap, "%s/Payload%s", bundle_dir, guest + sizeof BUNDLE_VIRT - 1);
    else if (!strncmp(guest, DATA_VIRT, sizeof DATA_VIRT - 1))
        snprintf(out, cap, "%s%s", data_dir, guest + sizeof DATA_VIRT - 1);
    else snprintf(out, cap, "%s", guest);
    return out;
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
static void h_fopen(uint32_t *r)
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
static void h_fclose(uint32_t *r)
{
    FILE *f = file_of(r[0]);
    uint32_t i = arm_exec_read32(r[0]);
    r[0] = f && i >= 3 ? (uint32_t)fclose(f) : 0;
    if (i >= 3 && i < MAX_FILES) files[i] = NULL;
}
static void h_fread(uint32_t *r)
{
    FILE *f = file_of(r[3]);
    r[0] = f && r[1] && r[2] ? (uint32_t)fread(gp(r[0]), r[1], r[2], f) : 0;
}
static void h_fwrite(uint32_t *r)
{
    FILE *f = file_of(r[3]);
    r[0] = f && r[1] && r[2] ? (uint32_t)fwrite(gp(r[0]), r[1], r[2], f) : 0;
}
static void h_fseek(uint32_t *r) { FILE *f = file_of(r[0]); r[0] = f ? (uint32_t)fseek(f, (int32_t)r[1], (int)r[2]) : (uint32_t)-1; }
static void h_ftell(uint32_t *r) { FILE *f = file_of(r[0]); r[0] = f ? (uint32_t)ftell(f) : (uint32_t)-1; }
static void h_rewind(uint32_t *r) { FILE *f = file_of(r[0]); if (f) rewind(f); }
static void h_feof(uint32_t *r) { FILE *f = file_of(r[0]); r[0] = f ? (uint32_t)feof(f) : 1; }
static void h_ferror(uint32_t *r) { FILE *f = file_of(r[0]); r[0] = f ? (uint32_t)ferror(f) : 1; }
static void h_fputs(uint32_t *r) { FILE *f = file_of(r[1]); r[0] = f ? (uint32_t)fputs(gp(r[0]), f) : (uint32_t)-1; }
static void h_fputc(uint32_t *r) { FILE *f = file_of(r[1]); r[0] = f ? (uint32_t)fputc((int)r[0], f) : (uint32_t)-1; }
static void h_fprintf(uint32_t *r)
{
    FILE *f = file_of(r[0]);
    char *buf = malloc(65536);
    int n = ios_host_format(buf, 65536, gp(r[1]), r, 2);
    if (f) fwrite(buf, 1, (size_t)(n < 65535 ? n : 65535), f);
    free(buf);
    r[0] = (uint32_t)n;
}

/* ---- C++ ABI, setjmp, dispatch --------------------------------------------------- */

static void h_cxa_atexit(uint32_t *r) { r[0] = 0; }
static void h_guard_acquire(uint32_t *r) { r[0] = *(uint8_t *)gp(r[0]) == 0; }
static void h_guard_release(uint32_t *r) { *(uint8_t *)gp(r[0]) = 1; }
static void h_nothing(uint32_t *r) { (void)r; }
static void h_pure_virtual(uint32_t *r)
{
    fprintf(stderr, "[ios] pure virtual function called, lr=%#x\n", r[14]);
    stop_requested = 1;
}

/* jmp_buf is ours alone: r4-r11, sp, lr. */
static void h_setjmp(uint32_t *r)
{
    for (int i = 0; i < 8; i++) arm_exec_write32(r[0] + 4 * i, r[4 + i]);
    arm_exec_write32(r[0] + 32, r[13]);
    arm_exec_write32(r[0] + 36, r[14]);
    r[0] = 0;
}
static void h_longjmp(uint32_t *r)
{
    uint32_t buf = r[0], val = r[1] ? r[1] : 1;
    for (int i = 0; i < 8; i++) r[4 + i] = arm_exec_read32(buf + 4 * i);
    r[13] = arm_exec_read32(buf + 32);
    r[14] = arm_exec_read32(buf + 36);
    r[0] = val;
}

extern uint32_t arm_exec_a32_call(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t,
                                  const uint32_t *, int);
/* A block's invoke pointer sits at offset 12. */
static void call_block(uint32_t block) { arm_exec_a32_call(arm_exec_read32(block + 12), block, 0, 0, 0, NULL, 0); }
static void h_dispatch_once(uint32_t *r)
{
    if (arm_exec_read32(r[0]) == ~0u) return;
    arm_exec_write32(r[0], ~0u);
    call_block(r[1]);
}
static void h_dispatch_once_f(uint32_t *r)
{
    if (arm_exec_read32(r[0]) == ~0u) return;
    arm_exec_write32(r[0], ~0u);
    arm_exec_a32_call(r[2], r[1], 0, 0, 0, NULL, 0);
}
static void h_dispatch_async(uint32_t *r) { call_block(r[1]); }   /* runs inline for now */
static void h_dispatch_queue(uint32_t *r) { static uint32_t q; if (!q) q = ios_host_data_alloc(16); r[0] = q; }

/* ---- environment ------------------------------------------------------------------- */

static void h_getenv(uint32_t *r) { r[0] = 0; }
static void h_sysctlbyname(uint32_t *r)  /* (name, old, oldlenp, new, newlen) */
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
static void h_fail(uint32_t *r) { r[0] = (uint32_t)-1; }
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
static void h_stat(uint32_t *r)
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
static void h_inflateInit(uint32_t *r) { r[0] = (uint32_t)z_start(r[0], 15); }
static void h_inflateInit2(uint32_t *r) { r[0] = (uint32_t)z_start(r[0], (int)r[1]); }
static void h_inflate(uint32_t *r)
{
    z_stream *z = z_of(r[0]);
    if (!z) { r[0] = (uint32_t)Z_STREAM_ERROR; return; }
    z_in(r[0], z);
    int rc = inflate(z, (int)r[1]);
    z_out(r[0], z);
    r[0] = (uint32_t)rc;
}
static void h_inflateEnd(uint32_t *r)
{
    z_stream *z = z_of(r[0]);
    if (!z) { r[0] = (uint32_t)Z_STREAM_ERROR; return; }
    inflateEnd(z);
    free(z);
    zs[arm_exec_read32(r[0] + 28)] = NULL;
    arm_exec_write32(r[0] + 28, 0);
    r[0] = Z_OK;
}
static void h_inflateReset(uint32_t *r)
{
    z_stream *z = z_of(r[0]);
    r[0] = z ? (uint32_t)inflateReset(z) : (uint32_t)Z_STREAM_ERROR;
}
static void h_crc32(uint32_t *r) { r[0] = (uint32_t)crc32(r[0], r[1] ? gp(r[1]) : NULL, r[2]); }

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
static void h_tolower(uint32_t *r) { r[0] = r[0] < 128 ? (uint32_t)tolower((int)r[0]) : r[0]; }
static void h_toupper(uint32_t *r) { r[0] = r[0] < 128 ? (uint32_t)toupper((int)r[0]) : r[0]; }
static void h_maskrune(uint32_t *r) { r[0] = (rune_type((int)r[0]) & r[1]) != 0; }

/* ---- sscanf: each conversion runs on the host, results are stored through guest pointers ---------- */
static int guest_sscanf(const char *s, const char *fmt, const uint32_t *r, uint32_t first)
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
static void h_sscanf(uint32_t *r) { r[0] = (uint32_t)guest_sscanf(gp(r[0]), gp(r[1]), r, 2); }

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
static void h_mutex_init(uint32_t *r)
{
    struct mutex *m = mutex_of(r[0]);
    m->owner = m->count = 0;
    m->type = r[1] ? arm_exec_read32(r[1] + 4) : 0;
    r[0] = 0;
}
static void h_mutex_destroy(uint32_t *r) { struct mutex *m = mutex_of(r[0]); memset(m, 0, sizeof *m); r[0] = 0; }
static int mutex_take(struct mutex *m)
{
    if (!m->owner) { m->owner = me(); m->count = 1; return 1; }
    if (m->owner == me() && m->type == 2) { m->count++; return 1; }
    return 0;
}
static void h_mutex_lock(uint32_t *r)
{
    struct mutex *m = mutex_of(r[0]);
    if (m->owner == me() && m->type != 2) { r[0] = 35; return; }     /* EDEADLK */
    if (mutex_take(m)) { r[0] = 0; return; }
    retry();
}
static void h_mutex_trylock(uint32_t *r) { r[0] = mutex_take(mutex_of(r[0])) ? 0 : 16; }   /* EBUSY */
static void h_mutex_unlock(uint32_t *r)
{
    struct mutex *m = mutex_of(r[0]);
    if (m->owner == me() && --m->count == 0) m->owner = 0;
    r[0] = 0;
}
/* @synchronized(obj): a recursive lock per object. */
static void h_sync_enter(uint32_t *r)
{
    struct mutex *m = mutex_of(r[0]);
    m->type = 2;
    if (mutex_take(m)) { r[0] = 0; return; }
    retry();
}
static void h_sync_exit(uint32_t *r)
{
    struct mutex *m = mutex_of(r[0]);
    if (m->owner == me() && --m->count == 0) m->owner = 0;
    r[0] = 0;
}
static void h_mutexattr_settype(uint32_t *r) { arm_exec_write32(r[0] + 4, r[1]); r[0] = 0; }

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
static void cond_wait(uint32_t *r, int timed)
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
static void h_cond_wait(uint32_t *r) { cond_wait(r, 0); }
static void h_cond_timedwait(uint32_t *r) { cond_wait(r, 1); }
static void h_cond_signal(uint32_t *r) { (*cond_of(r[0]))++; r[0] = 0; }

/* sleeping */
struct sleeper { uint64_t deadline; int armed; };
static struct sleeper sleepers[MAX_TID];
static void sleep_for(uint32_t *r, uint64_t ns)
{
    struct sleeper *s = &sleepers[me() % MAX_TID];
    if (!s->armed) { s->armed = 1; s->deadline = now_ns() + ns; }
    if (now_ns() < s->deadline) { retry(); return; }
    s->armed = 0;
    r[0] = 0;
}
static void h_usleep(uint32_t *r) { sleep_for(r, (uint64_t)r[0] * 1000u); }
static void h_sleep(uint32_t *r) { sleep_for(r, (uint64_t)r[0] * 1000000000u); }
static void h_nanosleep(uint32_t *r) { sleep_for(r, (uint64_t)arm_exec_read32(r[0]) * 1000000000u + arm_exec_read32(r[0] + 4)); }
static void h_sched_yield(uint32_t *r) { arm_exec_a32_image_yield(); r[0] = 0; }

/* semaphores: dispatch_semaphore_t, semaphore_t (mach) and sem_t share one guest cell {count} */
static void h_sem_create(uint32_t *r)               /* dispatch_semaphore_create(value) */
{
    uint32_t cell = ios_host_data_alloc(16);
    arm_exec_write32(cell, r[0]);
    r[0] = cell;
}
static void h_mach_sem_create(uint32_t *r)          /* semaphore_create(task, semaphore_t *, policy, value) */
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
static void h_dispatch_sem_wait(uint32_t *r)         /* (sem, dispatch_time_t as 64-bit: r1:r2) */
{
    uint64_t when = (uint64_t)r[2] << 32 | r[1];
    int forever = when == ~0ull;
    uint64_t t = when == 0 ? 0 : (when > now_ns() ? when - now_ns() : 0);
    int rc = sem_wait_common(r[0], when == 0 ? 0 : t, forever);
    if (rc == 1 && when != 0) { retry(); return; }
    r[0] = rc == 0 ? 0 : 49;                         /* timeout */
}
static void h_dispatch_sem_signal(uint32_t *r) { arm_exec_write32(r[0], arm_exec_read32(r[0]) + 1); r[0] = 0; }
static void h_mach_sem_wait(uint32_t *r)
{
    int rc = sem_wait_common(r[0], 0, 1);
    if (rc == 1) { retry(); return; }
    r[0] = 0;
}
static void h_mach_sem_signal(uint32_t *r) { arm_exec_write32(r[0], arm_exec_read32(r[0]) + 1); r[0] = 0; }

/* thread creation: a guest start routine that calls fn(arg), stores the result and marks the record done */
static uint32_t thread_stub;
static uint32_t thread_records[MAX_TID];
static void h_thread_done(uint32_t *r) { arm_exec_write32(r[0], 1); }
static uint32_t record_for_tid(uint32_t tid)
{
    if (!thread_records[tid % MAX_TID]) {
        thread_records[tid % MAX_TID] = ios_host_data_alloc(16);
        arm_exec_write32(thread_records[tid % MAX_TID] + 8, tid);
    }
    return thread_records[tid % MAX_TID];
}
static void dump_slots(void);
static void h_pthread_create(uint32_t *r)           /* (thread*, attr, fn, arg) */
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
static void h_pthread_join(uint32_t *r)
{
    if (!arm_exec_read32(r[0])) { retry(); return; }
    if (r[1]) arm_exec_write32(r[1], arm_exec_read32(r[0] + 4));
    r[0] = 0;
}
static void h_pthread_self(uint32_t *r) { r[0] = record_for_tid(me()); }
static void h_pthread_main_np(uint32_t *r) { r[0] = me() == 1; }
static void h_pthread_threadid_np(uint32_t *r)
{
    if (r[1]) { arm_exec_write32(r[1], me()); arm_exec_write32(r[1] + 4, 0); }
    r[0] = 0;
}
static void h_pthread_equal(uint32_t *r) { r[0] = r[0] == r[1]; }

/* thread-specific data */
static uint32_t tsd[64][MAX_TID];
static uint32_t tsd_next = 1;
static void h_key_create(uint32_t *r) { if (tsd_next >= 64) { r[0] = 12; return; } arm_exec_write32(r[0], tsd_next++); r[0] = 0; }
static void h_getspecific(uint32_t *r) { r[0] = r[0] < 64 ? tsd[r[0]][me() % MAX_TID] : 0; }
static void h_setspecific(uint32_t *r) { if (r[0] < 64) tsd[r[0]][me() % MAX_TID] = r[1]; r[0] = 0; }
static void h_pthread_once(uint32_t *r)             /* (once {sig, state}, fn) */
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

/* qsort: sort a host copy, comparing through the guest comparator on scratch copies of the two elements. */
struct sort_ctx { uint32_t cmp, a, b, size; };
static int sort_compare(const void *x, const void *y, void *arg)
{
    struct sort_ctx *c = arg;
    memcpy(gp(c->a), x, c->size);
    memcpy(gp(c->b), y, c->size);
    return (int32_t)arm_exec_a32_call(c->cmp, c->a, c->b, 0, 0, NULL, 0);
}
static void h_qsort(uint32_t *r)                    /* (base, n, size, cmp) */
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
static void h_sjlj_register(uint32_t *r) { arm_exec_write32(r[0], sjlj_head); sjlj_head = r[0]; }
static void h_sjlj_unregister(uint32_t *r) { sjlj_head = arm_exec_read32(r[0]); }

/* ---- table --------------------------------------------------------------- */

static void h_dlsym(uint32_t *r);
#define H(n) { "_" #n, h_##n }
static const struct host_symbol table[] = {
    H(malloc), H(calloc), H(free), H(realloc),
    { "__Znwm", h_new }, { "__Znam", h_new }, { "__ZdlPv", h_delete }, { "__ZdaPv", h_delete },
    H(memset), H(bzero), H(strlen), H(strcmp), H(strncmp), H(strcpy), H(strcat),
    { "_memcpy", h_memcpy }, { "_memmove", h_memcpy },
    { "___memcpy_chk", h_memcpy }, { "___memset_chk", h_memset },
    H(atoi), { "_atol", h_atoi }, H(atof), H(abort),
    H(cosf), H(sinf), H(tanf), H(acosf), H(asinf), H(atanf), H(sqrtf), H(floorf),
    H(ceilf), H(log10f), H(expf), H(logf), H(fabsf), H(atan2f), H(powf), H(fmodf),
    H(cos), H(sin), H(tan), H(acos), H(asin), H(atan), H(sqrt), H(floor), H(ceil),
    H(log), H(log10), H(exp), H(exp2), H(fabs), H(atan2), H(pow), H(fmod),
    H(ldexp), H(lrintf), H(lround), { "___exp10", h_exp10 },
    { "___sincosf_stret", h_sincosf_stret }, { "___sincos_stret", h_sincos_stret },
    { "___divsi3", h_divsi3 }, { "___udivsi3", h_udivsi3 }, { "___modsi3", h_modsi3 },
    { "___umodsi3", h_umodsi3 }, { "___udivdi3", h_udivdi3 }, { "___umoddi3", h_umoddi3 },
    { "___divdi3", h_divdi3 }, { "___fixdfdi", h_fixdfdi }, { "___fixsfdi", h_fixsfdi },
    { "___fixunssfdi", h_fixunssfdi }, { "___floatdisf", h_floatdisf },
    { "___floatundidf", h_floatundidf }, { "___stack_chk_fail", h_stack_chk_fail },
    { "__Unwind_SjLj_Register", h_sjlj_register }, { "__Unwind_SjLj_Unregister", h_sjlj_unregister },
    H(snprintf), H(sprintf), { "___snprintf_chk", h_snprintf_chk }, { "___sprintf_chk", h_sprintf_chk },
    H(vsnprintf), H(vsprintf), { "___vsnprintf_chk", h_vsnprintf_chk }, H(printf), H(puts),
    H(memchr), H(memcmp), H(memset_pattern16), H(strncpy), H(strcasecmp), H(strcspn),
    H(strchr), H(strrchr), H(strstr), H(strdup), H(strerror), H(strtod), H(strtol),
    H(strtoll), H(strtoull), H(rand), { "_random", h_rand }, H(srand), { "_srandom", h_srand },
    H(time), H(rintf), H(mach_timebase_info),
    { "_reallocf", h_realloc },
    H(fopen), H(fclose), H(fread), H(fwrite), H(fseek), H(ftell), H(rewind), H(feof), H(ferror),
    H(fputs), H(fputc), H(fprintf), { "___cxa_atexit", h_cxa_atexit },
    { "___cxa_guard_acquire", h_guard_acquire }, { "___cxa_guard_release", h_guard_release },
    { "___cxa_guard_abort", h_nothing }, { "___cxa_pure_virtual", h_pure_virtual },
    { "_setjmp", h_setjmp }, { "__setjmp", h_setjmp }, { "_longjmp", h_longjmp },
    { "_dispatch_once", h_dispatch_once }, { "_dispatch_once_f", h_dispatch_once_f },
    { "_dispatch_async", h_dispatch_async }, { "_dispatch_get_global_queue", h_dispatch_queue },
    H(getenv), H(sysctlbyname), H(stat), { "_lstat", h_stat }, { "_socket", h_fail }, { "_connect", h_fail },
    { "_bind", h_fail }, { "_listen", h_fail }, { "_accept", h_fail }, { "_send", h_fail },
    { "_recv", h_fail }, { "_select", h_fail }, { "_setsockopt", h_fail }, { "_fcntl", h_fail },
    { "_close", h_fail }, { "_uname", h_fail }, { "_getifaddrs", h_fail },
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
    H(gettimeofday), H(clock), H(mach_absolute_time), { "___error", h_error },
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
        "__DefaultRuneLocale", "_CGRectZero", "_CGPointZero", "_CGSizeZero", "_NSFoundationVersionNumber",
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
static void h_dlsym(uint32_t *r)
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
    if (!slots[n].fn && is_data_symbol(name)) {
        slots[n].data = 1;
        slots[n].address = data_top;
        data_top += !strcmp(name, "__DefaultRuneLocale") ? 4224 : 64;
        /* Named string constants (notification names, dictionary keys, run loop modes). */
        if (string_maker && strncmp(name, "_OBJC_", 6) && strncmp(name, "__", 2) && strncmp(name, "___", 3) &&
            strncmp(name, "_CG", 3) && strncmp(name, "_NSFoundation", 13))
            arm_exec_write32(slots[n].address, string_maker(name + 1));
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

int ios_host_svc(uint32_t immediate, uint32_t *regs)
{
    unsigned n = immediate - IOS_HOST_SVC;
    if (n >= slot_count || slots[n].data) return -1;
    if (!slots[n].fn) {
        fprintf(stderr, "[ios] unimplemented import %s called from lr=%#x (r0-r3 %#x %#x %#x %#x)\n",
                slots[n].name, regs[14], regs[0], regs[1], regs[2], regs[3]);
        return -1;
    }
    static int trace = -1;
    if (trace < 0) trace = getenv("LUNARIA_TRACE_IOS_CALLS") != NULL;
    if (trace) fprintf(stderr, "[call] t%u %s(%#x, %#x, %#x, %#x) lr=%#x\n", arm_exec_a32_image_tid(), slots[n].name, regs[0], regs[1], regs[2], regs[3], regs[14]);
    static uint32_t watch = 1, last;
    if (watch == 1) { const char *w = getenv("LUNARIA_TRACE_IOS_WATCH"); watch = w ? (uint32_t)strtoul(w, NULL, 16) : 0; }
    if (watch) {
        uint32_t now_value = arm_exec_read32(watch);
        if (now_value != last) fprintf(stderr, "[watch] %#x: %#x -> %#x before %s lr=%#x\n", watch, last, now_value, slots[n].name, regs[14]);
        last = now_value;
    }
    /* Handlers may run guest code (nested calls) that enters this function again: keep this call's own
     * jump target and stub apart from the outer one. */
    uint32_t outer_jump = jump_target, outer_stub = current_stub;
    jump_target = 0;
    current_stub = slots[n].address;
    slots[n].fn(regs);
    uint32_t mine = jump_target;
    jump_target = outer_jump;
    current_stub = outer_stub;
    if (watch && arm_exec_read32(watch) != last) {
        fprintf(stderr, "[watch] %#x: %#x -> %#x BY %s(%#x,%#x,%#x) lr=%#x\n", watch, last, arm_exec_read32(watch), slots[n].name, regs[0], regs[1], regs[2], regs[14]);
        last = arm_exec_read32(watch);
    }
    if (mine == 0xffffffffu) stop_requested = 1;
    if (stop_requested) return -1;
    regs[12] = mine ? mine : regs[14];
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

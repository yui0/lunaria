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
#include <inttypes.h>
#include <stdbool.h>
#include "lunaria_os.h"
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
#include <pthread.h>
#include <sys/statvfs.h>
#include <sys/socket.h>
#include <netdb.h>
#include <netinet/in.h>
#include <dlfcn.h>
#include <sys/stat.h>

#include "ios_host.h"
#include "ios_objc.h"

extern uint32_t arm_exec_svc_for_symbol(const char *);
extern int arm_exec_a32_image_segment(void *, uint32_t, uint32_t, uint32_t,
                                      const uint8_t *, uint32_t, uint32_t);
extern uint32_t arm_exec_a32_image_tid(void);

/* ---- guest memory by word size -------------------------------------------- */

int ios_guest64;
uint64_t ios_fp_result;
int ios_fp_result_set;

extern uint32_t arm_exec_read32(uint32_t);
extern void arm_exec_write32(uint32_t, uint32_t);
extern void *arm_exec_a32_host_ptr(uint32_t);
extern uint32_t arm_exec_malloc(uint32_t);
extern uint32_t arm_exec_calloc(uint32_t);
extern void arm_exec_free(uint32_t);
extern uint32_t arm_exec_realloc(uint32_t, uint32_t);
extern uint32_t arm_exec_strdup(const char *);
extern uint32_t arm_exec_usable_size(uint32_t);
extern uint32_t arm_exec_a32_call(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, const uint32_t *, int);
extern uint64_t arm_exec_a64_image_allocate(uint64_t, uint64_t, uint64_t, uint32_t, int);
extern void *arm_exec_a64_image_pointer(uint64_t, size_t, unsigned);
extern int arm_exec_a64_image_segment(uint64_t, uint64_t, uint32_t, const uint8_t *, size_t);
extern int arm_exec_a64_image_protect(uint64_t, uint64_t, unsigned);

/* Zero-filled guest memory at an address of the emulator's choosing, or 0. */
extern int arm_exec_a64_image_region(uint64_t, uint64_t *, uint64_t *, uint32_t *);
static ios_va guest64_map(uint64_t size, uint32_t prot)
{
    uint64_t base = arm_exec_a64_image_allocate(0, size, 0, prot, 1);
    if (!base) fprintf(stderr, "[ios] no guest address space for %llu bytes\n", (unsigned long long)size);
    if (getenv("LUNARIA_TRACE_VM")) fprintf(stderr, "[ios] guest64_map %#llx +%#llx\n", (unsigned long long)base, (unsigned long long)size);
    return base;
}

/* The 64-bit guest heap: power-of-two blocks behind a 16-byte header that holds the block's size. */
#define HEAP64_CHUNK (16u << 20)
#define HEAP64_HEADER 16u
static struct { uint64_t next, end; ios_va free_list[64]; } heap64;
static pthread_mutex_t heap64_lock = PTHREAD_MUTEX_INITIALIZER;

static unsigned heap64_class(uint64_t size)
{
    unsigned c = 5;                       /* 32 bytes including the header */
    while (c < 63 && ((uint64_t)1 << c) < size+HEAP64_HEADER) c++;
    return c;
}

static ios_va heap64_alloc(uint64_t size)
{
    unsigned c = heap64_class(size ? size : 1);
    pthread_mutex_lock(&heap64_lock);
    ios_va p = heap64.free_list[c];
    if (p) heap64.free_list[c] = *(ios_va *)(uintptr_t)p;
    else {
        uint64_t block = (uint64_t)1 << c;
        if (heap64.end-heap64.next < block) {
            uint64_t map = block > HEAP64_CHUNK ? (block+16383) & ~(uint64_t)16383 : HEAP64_CHUNK;
            uint64_t base = guest64_map(map, 3);
            if (!base) { pthread_mutex_unlock(&heap64_lock); return 0; }
            heap64.next = base;
            heap64.end = base+map;
        }
        p = heap64.next+HEAP64_HEADER;
        heap64.next += block;
    }
    pthread_mutex_unlock(&heap64_lock);
    *(uint64_t *)(uintptr_t)(p-HEAP64_HEADER) = c;
    return p;
}

void *ios_gp(ios_va va) { return ios_guest64 ? (void *)(uintptr_t)va : arm_exec_a32_host_ptr((uint32_t)va); }
uint32_t ios_rd32(ios_va va)
{
    if (!ios_guest64) return arm_exec_read32((uint32_t)va);
    const uint32_t *p = arm_exec_a64_image_pointer(va, 4, 1);
    return p ? *p : 0;
}
void ios_wr32(ios_va va, uint32_t value)
{
    if (!ios_guest64) { arm_exec_write32((uint32_t)va, value); return; }
    uint32_t *p = arm_exec_a64_image_pointer(va, 4, 2);
    if (p) *p = value;
}
ios_va ios_rdp(ios_va va)
{
    if (!ios_guest64) return arm_exec_read32((uint32_t)va);
    const uint64_t *p = arm_exec_a64_image_pointer(va, 8, 1);
    return p ? *p : 0;
}
void ios_wrp(ios_va va, ios_va value)
{
    if (!ios_guest64) { arm_exec_write32((uint32_t)va, (uint32_t)value); return; }
    uint64_t *p = arm_exec_a64_image_pointer(va, 8, 2);
    if (p) *p = value;
}
ios_va ios_malloc(uint64_t size)
{
    if (!ios_guest64) return size > UINT32_MAX ? 0 : arm_exec_malloc((uint32_t)size);
    return heap64_alloc(size);
}
ios_va ios_calloc(uint64_t size)
{
    if (!ios_guest64) return size > UINT32_MAX ? 0 : arm_exec_calloc((uint32_t)size);
    ios_va p = heap64_alloc(size);
    if (p) memset((void *)(uintptr_t)p, 0, size);
    return p;
}
uint64_t ios_usable_size(ios_va p)
{
    if (!ios_guest64) return arm_exec_usable_size((uint32_t)p);
    return p ? ((uint64_t)1 << *(uint64_t *)(uintptr_t)(p-HEAP64_HEADER))-HEAP64_HEADER : 0;
}
void ios_free(ios_va p)
{
    if (!ios_guest64) { arm_exec_free((uint32_t)p); return; }
    if (!p) return;
    unsigned c = (unsigned)*(uint64_t *)(uintptr_t)(p-HEAP64_HEADER);
    pthread_mutex_lock(&heap64_lock);
    *(ios_va *)(uintptr_t)p = heap64.free_list[c];
    heap64.free_list[c] = p;
    pthread_mutex_unlock(&heap64_lock);
}
ios_va ios_realloc(ios_va p, uint64_t size)
{
    if (!ios_guest64) return size > UINT32_MAX ? 0 : arm_exec_realloc((uint32_t)p, (uint32_t)size);
    if (!p) return heap64_alloc(size);
    uint64_t have = ios_usable_size(p);
    if (size <= have) return p;
    ios_va q = heap64_alloc(size);
    if (q) { memcpy((void *)(uintptr_t)q, (void *)(uintptr_t)p, have); ios_free(p); }
    return q;
}
ios_va ios_strdup(const char *s)
{
    if (!ios_guest64) return arm_exec_strdup(s);
    size_t n = strlen(s)+1;
    ios_va p = heap64_alloc(n);
    if (p) memcpy((void *)(uintptr_t)p, s, n);
    return p;
}
extern uint64_t arm_exec_a64_nested_call(uint64_t, const uint64_t *, const uint64_t *, int);
ios_va ios_call(ios_va fn, ios_va a, ios_va b, ios_va c, ios_va d, const ios_va *stack, int nstack)
{
    if (ios_guest64) {
        uint64_t regs[8] = {a, b, c, d};
        uint64_t extra[16];
        if (nstack > 16) nstack = 16;
        for (int i = 0; i < nstack; i++) extra[i] = stack[i];
        return arm_exec_a64_nested_call(fn, regs, extra, nstack);
    }
    uint32_t args[16];
    if (nstack > 16) nstack = 16;
    for (int i = 0; i < nstack; i++) args[i] = (uint32_t)stack[i];
    return arm_exec_a32_call((uint32_t)fn, (uint32_t)a, (uint32_t)b, (uint32_t)c, (uint32_t)d, args, nstack);
}

/* fn(a, b, d) for a function whose third argument is a CGFloat: it travels in d0, which ios_call cannot set, so a
 * guest stub moves it there and jumps. */
ios_va ios_call_double(ios_va fn, ios_va a, ios_va b, double d)
{
    static ios_va stub;
    uint64_t bits;
    memcpy(&bits, &d, 8);
    if (!stub) {
        static const uint32_t code[2] = { 0x9e670040u /* fmov d0, x2 */, 0xd61f0060u /* br x3 */ };
        stub = guest64_map(1u << 14, 7);
        if (!stub) return 0;
        memcpy(ios_gp(stub), code, sizeof code);
    }
    return ios_call(stub, a, b, bits, fn, NULL, 0);
}

#define STUB_BASE 0xff000000u
#define STUB_SIZE 0x10000u
#define DATA_BASE 0xff100000u
#define DATA_SIZE 0x100000u
#define MAX_SYMBOLS (STUB_SIZE / 8)
#define IOS_NATIVE_SVC 0x200000u

typedef void (*host_fn)(ios_reg *r);
typedef uint64_t (*passthrough_fn)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);

struct host_symbol {
    const char *name;
    host_fn fn;
};

enum slot_kind { SLOT_HANDLER, SLOT_DATA, SLOT_NATIVE, SLOT_PASSTHROUGH };
struct host_slot {
    const char *name;
    ios_va address;
    union {
        host_fn fn;
        passthrough_fn host;
    };
    uint16_t next, next_handler, registration_index;
    uint8_t kind, native_stub;
};
static struct host_slot slots[MAX_SYMBOLS];
static unsigned slot_count;
_Static_assert(MAX_SYMBOLS <= UINT16_MAX, "slot links store index + 1");
enum { SYMBOL_BUCKETS = 2048 };
static uint16_t slot_tails[SYMBOL_BUCKETS];

static unsigned symbol_bucket(const char *name)
{
    uint32_t hash = 5381;
    while (*name) hash = hash * 33 + (uint8_t)*name++;
    return (hash ^ (hash >> 16)) & (SYMBOL_BUCKETS - 1);
}

struct symbol_key {
    const char *name;
    unsigned bucket;
};

static struct symbol_key symbol_key(const char *name)
{
    return (struct symbol_key){name, symbol_bucket(name)};
}

/* A native stub may share its name with an import. Ordinary lookups keep
 * the earliest registration, while native calls only use explicit stubs. */
static const struct host_slot *slot_find(struct symbol_key key, int native_only)
{
    unsigned tail = slot_tails[key.bucket];
    if (!tail) return NULL;
    unsigned link = tail;
    do {
        link = slots[link - 1].next;
        const struct host_slot *slot = &slots[link - 1];
        if ((!native_only || slot->native_stub) && !strcmp(slot->name, key.name)) return slot;
    } while (link != tail);
    return NULL;
}

static unsigned slot_add(struct symbol_key key, int native_stub)
{
    unsigned n = slot_count++;
    uint16_t *tail = &slot_tails[key.bucket];
    slots[n].name = key.name;
    slots[n].registration_index = UINT16_MAX;
    slots[n].native_stub = native_stub;
    /* A circular bucket keeps registration order with one index per bucket. */
    slots[n].next = *tail ? slots[*tail - 1].next : n + 1;
    if (*tail) slots[*tail - 1].next = n + 1;
    *tail = n + 1;
    return n;
}

/* Reuse the earliest callable stub even when several imports alias a handler. */
enum { HANDLER_BUCKETS = 1024 };
static uint16_t handler_heads[HANDLER_BUCKETS];

static uint16_t *handler_link(host_fn fn)
{
    uintptr_t key = (uintptr_t)fn;
    unsigned bucket = ((key >> 4) ^ (key >> 15)) & (HANDLER_BUCKETS - 1);
    uint16_t *link = &handler_heads[bucket];
    while (*link && slots[*link - 1].fn != fn) link = &slots[*link - 1].next_handler;
    return link;
}

static void slot_bind_handler(unsigned n, host_fn fn)
{
    slots[n].fn = fn;
    uint16_t *link = handler_link(fn);
    if (!*link) *link = n + 1;
}

static const struct host_slot *handler_find(host_fn fn)
{
    unsigned link = *handler_link(fn);
    return link ? &slots[link - 1] : NULL;
}

static uint32_t data_top = DATA_BASE;
static int mapped;

/* ---- guest memory helpers ------------------------------------------------ */

static inline void *gp(ios_va va) { return ios_gp(va); }
#define W (ios_guest64 ? 8u : 4u)
static inline const char *gstr(ios_va va) { return va ? gp(va) : "(null)"; }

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
    return ios_rd32(r[13] + 4 * i);
}

/* ---- libc ---------------------------------------------------------------- */

/* libmalloc serves a large block from fresh virtual-memory pages, which read as zero; the guest heap recycles
 * blocks, so a large allocation is cleared to give the app the memory it was written against. */
#define LARGE_ALLOC 0x4000u
static ios_va alloc_zeroed_if_large(ios_va size)
{
    ios_va p = ios_malloc(size ? size : 1);
    static int off = -1;
    if (off < 0) off = getenv("LUNARIA_IOS_NOZERO") != NULL;
    if (p && size >= LARGE_ALLOC && !off) memset(gp(p), 0, size);
    return p;
}
static void h_malloc(ios_reg *r) { r[0] = alloc_zeroed_if_large(r[0]); }
static void h_calloc(ios_reg *r)
{
    uint64_t n = (uint64_t)r[0] * r[1];
    r[0] = n > UINT32_MAX ? 0 : ios_calloc(n ? (ios_va)n : 1);
}
static void h_free(ios_reg *r) { ios_free(r[0]); }
static void h_realloc(ios_reg *r)
{
    if (!r[0]) r[0] = ios_malloc(r[1] ? r[1] : 1);
    else r[0] = ios_realloc(r[0], r[1] ? r[1] : 1);
}
static void h_new(ios_reg *r) { r[0] = alloc_zeroed_if_large(r[0]); }
static void h_delete(ios_reg *r) { ios_free(r[0]); }

/* LUNARIA_TRACE_IOS_RANGE=lo:hi (hex): log host-side writes into that guest range. */
static void trace_range(const char *what, ios_va dst, ios_va src, ios_va n, ios_va lr)
{
    static int init;
    static ios_va lo, hi;
    if (!init) {
        init = 1;
        const char *e = getenv("LUNARIA_TRACE_IOS_RANGE");
        if (e) sscanf(e, "%" SCNx64 ":%" SCNx64, &lo, &hi);
    }
    if (hi && dst < hi && dst + n > lo)
        fprintf(stderr, "[range] %s dst=%#" PRIx64 " src=%#" PRIx64 " n=%" PRIu64 " lr=%#" PRIx64 "\n",
                what, dst, src, n, lr);
}
static void h_memcpy(ios_reg *r)
{
    trace_range("memcpy", r[0], r[1], r[2], r[14]);
    ios_va dst = r[0];
    if (r[2]) memmove(gp(r[0]), gp(r[1]), r[2]);
    r[0] = dst;
}
static void h_memset(ios_reg *r)
{
    trace_range("memset", r[0], r[1], r[2], r[14]);
    ios_va dst = r[0];
    if (r[2]) memset(gp(r[0]), (int)r[1], r[2]);
    r[0] = dst;
}
static void h_bzero(ios_reg *r) { if (r[1]) memset(gp(r[0]), 0, r[1]); }
static void h_strlen(ios_reg *r) { r[0] = (ios_va)strlen(gp(r[0])); }
static void h_strcmp(ios_reg *r) { r[0] = (ios_va)strcmp(gp(r[0]), gp(r[1])); }
static void h_strncmp(ios_reg *r) { r[0] = (ios_va)strncmp(gp(r[0]), gp(r[1]), r[2]); }
static void h_strcpy(ios_reg *r) { ios_va d = r[0]; strcpy(gp(r[0]), gp(r[1])); r[0] = d; }
static void h_strncat(ios_reg *r) { strncat(gp(r[0]), gp(r[1]), r[2]); }
static void h_strcat(ios_reg *r) { ios_va d = r[0]; strcat(gp(r[0]), gp(r[1])); r[0] = d; }
static void h_abs(ios_reg *r) { if ((int32_t)r[0] < 0) r[0] = 0u - r[0]; }
static void h_atoi(ios_reg *r) { r[0] = (ios_va)atoi(gp(r[0])); }
static void h_atof(ios_reg *r) { ret_dbl(r, atof(gp(r[0]))); }
static int stop_requested;
static ios_va jump_target;
void ios_host_jump(ios_va pc) { jump_target = pc; }


ios_va ios_host_data_alloc(uint32_t size)
{
    if (ios_guest64) return ios_calloc(size);
    ios_va at = data_top;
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
static void h_lrintf(ios_reg *r) { r[0] = (ios_va)lrintf(flt(r[0])); }
static void h_lround(ios_reg *r) { r[0] = (ios_va)lround(dbl(r, 0)); }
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
    r[0] = (ios_va)sb; r[1] = (ios_va)(sb >> 32);
    r[2] = (ios_va)cb; r[3] = (ios_va)(cb >> 32);
}

/* ---- compiler runtime ---------------------------------------------------- */

static void h_divsi3(ios_reg *r) { r[0] = r[1] ? (ios_va)((int32_t)r[0] / (int32_t)r[1]) : 0; }
static void h_udivsi3(ios_reg *r) { r[0] = r[1] ? r[0] / r[1] : 0; }
static void h_modsi3(ios_reg *r) { r[0] = r[1] ? (ios_va)((int32_t)r[0] % (int32_t)r[1]) : 0; }
static void h_umodsi3(ios_reg *r) { r[0] = r[1] ? r[0] % r[1] : 0; }
static void ret64(ios_reg *r, uint64_t v) { r[0] = (ios_va)v; r[1] = (ios_va)(v >> 32); }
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
static void h_fixsfsi(ios_reg *r) { double v = flt(r[0]); r[0] = isnan(v) ? 0 : v >= 0x1p31 ? INT32_MAX : v <= -0x1p31 ? (ios_va)INT32_MIN : (ios_va)(int32_t)v; }
static void h_fixdfsi(ios_reg *r) { double v = dbl(r, 0); r[0] = isnan(v) ? 0 : v >= 0x1p31 ? INT32_MAX : v <= -0x1p31 ? (ios_va)INT32_MIN : (ios_va)(int32_t)v; }
static void h_fixunsdfsi(ios_reg *r) { double v = dbl(r, 0); r[0] = !(v > 0) ? 0 : v >= 0x1p32 ? UINT32_MAX : (ios_va)v; }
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
static ios_va tz_cell, shared_tm;

/* tm_zone pointers returned to the guest must remain valid across calls. */
static ios_va zone_string(const char *name)
{
    struct zone_entry { struct zone_entry *next; ios_va address; };
    static struct zone_entry *zones;
    for (struct zone_entry *e = zones; e; e = e->next)
        if (!strcmp(gp(e->address), name)) return e->address;
    struct zone_entry *e = malloc(sizeof *e);
    if (!e) return 0;
    size_t size = strlen(name) + 1;
    e->address = ios_malloc(size);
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
        if (tz_cell) ios_wr32(tz_cell + 4 * i, zone_string(tzname[i]));
    }
}
static void h_tzset(ios_reg *r) { (void)r; publish_zone(); }

static void h_localtime_r(ios_reg *r)
{
    time_t seconds = (int32_t)ios_rd32(r[0]);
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
    if (!shared_tm) shared_tm = ios_malloc(sizeof(struct ios_tm));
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
        ios_wr32(r[0], (ios_va)tv.tv_sec);
        ios_wr32(r[0] + 4, (ios_va)tv.tv_usec);
    }
    r[0] = 0;
}
/* The Darwin signal table belongs to the guest process. */
struct signal_action32 { uint32_t handler, mask, flags; };
static struct signal_action32 signal_actions[32];
static ios_va signal_actions_set;
static int valid_signal(ios_va sig)
{
    return sig > 0 && sig < 32 && sig != 9 && sig != 17;
}
static void signal_error(ios_reg *r);
static void h_sigaction(ios_reg *r)
{
    ios_va sig = r[0];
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
    ios_va sig = r[0];
    if (!valid_signal(sig)) { signal_error(r); return; }
    ios_va prior = signal_actions[sig].handler;
    signal_actions[sig] = (struct signal_action32){r[1], 0, 2}; /* SA_RESTART */
    signal_actions_set |= 1u << sig;
    r[0] = prior;
}
static void h_clock(ios_reg *r) { r[0] = (ios_va)clock(); }
static void h_mach_absolute_time(ios_reg *r)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    ret64(r, (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec);
}

/* CACurrentMediaTime: seconds on the same clock as mach_absolute_time. */
static void h64_media_time(ios_reg *r)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    ios_ret_double(r, (double)t.tv_sec + (double)t.tv_nsec * 1e-9);
}
/* statvfs(path, struct statvfs *) in Darwin's 64-bit layout. */
static void h64_statvfs(ios_reg *r)
{
    char host[1024];
    struct statvfs v;
    if (statvfs(ios_host_path(gp(r[0]), host, sizeof host), &v)) { r[0] = (ios_va)-1; return; }
    uint8_t *d = gp(r[1]);
    memset(d, 0, 64);
    uint64_t u;
    uint32_t w;
    u = v.f_bsize; memcpy(d, &u, 8);
    u = v.f_frsize; memcpy(d + 8, &u, 8);
    w = (uint32_t)v.f_blocks; memcpy(d + 16, &w, 4);
    w = (uint32_t)v.f_bfree; memcpy(d + 20, &w, 4);
    w = (uint32_t)v.f_bavail; memcpy(d + 24, &w, 4);
    w = (uint32_t)v.f_files; memcpy(d + 28, &w, 4);
    w = (uint32_t)v.f_ffree; memcpy(d + 32, &w, 4);
    w = (uint32_t)v.f_favail; memcpy(d + 36, &w, 4);
    u = v.f_flag; memcpy(d + 48, &u, 8);
    u = v.f_namemax; memcpy(d + 56, &u, 8);
    r[0] = 0;
}

/* ---- error / stdio streams ---------------------------------------------- */

static ios_va errno_cell;
static void h_error(ios_reg *r)
{
    if (!errno_cell) errno_cell = ios_calloc(4);
    r[0] = errno_cell;
}
void ios_host_set_errno(int value)
{
    ios_reg r[1];
    h_error(r);
    ios_wr32(r[0], value);
}
static void signal_error(ios_reg *r)
{
    h_error(r);
    ios_wr32(r[0], 22);
    r[0] = UINT32_MAX;
}


/* ---- printf family ---------------------------------------------------------
 * Arguments come from the call registers and stack (variadic call) or from an
 * ARM va_list, which is one pointer to the next argument word. */
struct va {
    const ios_reg *r;   /* variadic call: registers, else NULL */
    ios_va sp;         /* stack words after r3 */
    ios_va idx;        /* word index counted from r0 */
    ios_va ptr;        /* va_list cursor */
};

/* AAPCS64 (Apple): every variadic argument sits in an 8-byte stack slot, and a va_list is the cursor. */
static ios_va va_word(struct va *a)
{
    if (ios_guest64) {
        if (a->r) { a->ptr = a->sp; a->r = NULL; }
        ios_va v = ios_rdp(a->ptr);
        a->ptr += 8;
        return v;
    }
    if (a->r) {
        ios_va i = a->idx++;
        return i < 4 ? a->r[i] : ios_rd32(a->sp + 4 * (i - 4));
    }
    ios_va v = ios_rd32(a->ptr);
    a->ptr += 4;
    return v;
}
static uint64_t va_dword(struct va *a)
{
    if (ios_guest64) return va_word(a);
    if (a->r) { if (a->idx & 1) a->idx++; }
    else a->ptr = (a->ptr + 7) & ~7u;
    ios_va lo = va_word(a), hi = va_word(a);
    return (uint64_t)hi << 32 | lo;
}

static ios_va (*string_maker)(const char *);
void ios_host_set_string_maker(ios_va (*fn)(const char *)) { string_maker = fn; }
static int (*object_formatter)(ios_va, char *, size_t);
void ios_host_set_object_formatter(int (*fn)(ios_va, char *, size_t)) { object_formatter = fn; }

static int guest_format(char *out, size_t cap, const char *fmt, struct va *a)
{
    size_t n = 0;
    while (*fmt) {
        size_t room = n < cap ? cap - n : 0;
        char *dst = room ? out + n : NULL;
        if (*fmt != '%') {
            size_t run = strcspn(fmt, "%");
            if (room) memcpy(dst, fmt, run < room ? run : room - 1);
            n += run;
            fmt += run;
            continue;
        }

        /* Leave room for two expanded int arguments and the "ll" suffix. */
        char spec[64] = "%";
        unsigned k = 1;
        ++fmt;
        while (*fmt && strchr("-+ #0", *fmt) && k < 24) spec[k++] = *fmt++;
        for (int precision = 0; precision < 2; ++precision) {
            if (*fmt == '*') {
                int value = (int)va_word(a);
                if (precision && value < 0) --k; /* omit the decimal point */
                else k += (unsigned)snprintf(spec + k, sizeof spec - k, "%d", value);
                ++fmt;
            } else {
                while (*fmt >= '0' && *fmt <= '9' && k < 48) spec[k++] = *fmt++;
            }
            if (precision || *fmt != '.') break;
            spec[k++] = *fmt++;
        }
        int longs = 0;
        while (*fmt && strchr("hlqjzt", *fmt)) {
            if (*fmt == 'l' || *fmt == 'q' || *fmt == 'j') ++longs;
            ++fmt;
        }
        if (!*fmt) break;
        char c = *fmt++;
        if (strchr("diuxXo", c)) {
            spec[k++] = 'l';
            spec[k++] = 'l';
        }
        spec[k++] = c;
        spec[k] = 0;
        int len;
        if (c == 'd' || c == 'i') {
            long long v = longs ? (long long)va_dword(a) : (int32_t)va_word(a);
            len = snprintf(dst, room, spec, v);
        } else if (strchr("uxXo", c)) {
            unsigned long long v = longs ? va_dword(a) : va_word(a);
            len = snprintf(dst, room, spec, v);
        } else if (strchr("fFeEgGaA", c)) {
            uint64_t bits = va_dword(a);
            double d;
            memcpy(&d, &bits, sizeof d);
            len = snprintf(dst, room, spec, d);
        } else if (c == 'p') {
            len = snprintf(dst, room, "0x%llx", (unsigned long long)va_word(a));
        } else if (c == 's') {
            ios_va sv = va_word(a);
            const char *str = sv ? gp(sv) : "(null)";
            if (k == 2) {
                size_t size = strlen(str);
                if (room) memcpy(dst, str, size < room ? size : room - 1);
                n += size;
                continue;
            }
            len = snprintf(dst, room, spec, str);
        } else if (c == '@') {
            ios_va obj = va_word(a);
            len = object_formatter ? object_formatter(obj, dst, room)
                                   : snprintf(dst, room, "<object %#llx>", (unsigned long long)obj);
        } else {
            if (c == 'c') c = (char)va_word(a);
            else if (c != '%') {
                if (room > 1) *dst++ = '%';
                if (room) --room;
                ++n;
            }
            if (room > 1) *dst = c;
            len = 1;
        }
        if (len < 0) break;
        n += (size_t)len;
    }
    if (cap) out[n < cap ? n : cap - 1] = 0;
    return n > INT32_MAX ? INT32_MAX : (int)n;
}

/* Stage the result so overlapping guest arguments and failed oversized
 * writes leave the input intact. sprintf's sentinel cap is not a size. */
static int format_to_guest(ios_va dst, ios_va cap, const char *fmt, struct va *a)
{
    char buf[4096];
    size_t room = cap < sizeof buf ? (size_t)cap : sizeof buf;
    int n = guest_format(buf, room, fmt, a);
    if (n >= (int)sizeof buf) return -1;
    if (room) memcpy(gp(dst), buf, (size_t)n < room ? (size_t)n + 1 : room);
    return n;
}

static void sprintf_common(ios_reg *r, ios_va dst, ios_va cap, ios_va fmt, struct va a)
{
    int n = format_to_guest(dst, cap, gp(fmt), &a);
    if (n < 0) n = 0;
    if (cap && getenv("LUNARIA_TRACE_IOS_FORMAT")) fprintf(stderr, "[format] \"%s\" -> \"%s\"\n", (char *)gp(fmt), (char *)gp(dst));
    r[0] = (ios_va)n;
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
static void h_snprintf_l(ios_reg *r)                /* (dst, len, locale, fmt, ...) */
{
    struct va a = { r, r[13], 4, 0 };
    sprintf_common(r, r[0], r[1], r[3], a);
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
    r[0] = (ios_va)n;
}
static void h_puts(ios_reg *r) { puts(gp(r[0])); r[0] = 1; }

/* Format with a variadic argument list that starts at register r[first] (stack after r3). */
int ios_host_format(char *out, size_t cap, const char *fmt, const ios_reg *r, ios_va first)
{
    struct va a = { r, r[13], first, 0 };
    return guest_format(out, cap, fmt, &a);
}
/* Format with an ARM va_list (a pointer to the next argument word). */
int ios_host_vformat(char *out, size_t cap, const char *fmt, ios_va ap)
{
    struct va a = { NULL, 0, 0, ap };
    return guest_format(out, cap, fmt, &a);
}

/* ---- more libc ---------------------------------------------------------- */

static void h_memchr(ios_reg *r)
{
    const char *p = memchr(gp(r[0]), (int)r[1], r[2]);
    r[0] = p ? r[0] + (ios_va)(p - (const char *)gp(r[0])) : 0;
}
static void h_memcmp(ios_reg *r) { r[0] = (ios_va)memcmp(gp(r[0]), gp(r[1]), r[2]); }
static void h_memset_pattern16(ios_reg *r)
{
    uint8_t *d = gp(r[0]);
    const uint8_t *p = gp(r[1]);
    for (ios_va i = 0; i < r[2]; i++) d[i] = p[i & 15];
}
static void h_strncpy(ios_reg *r) { ios_va d = r[0]; strncpy(gp(r[0]), gp(r[1]), r[2]); r[0] = d; }
static void h_strcasecmp(ios_reg *r) { r[0] = (ios_va)strcasecmp(gp(r[0]), gp(r[1])); }
static void h_strcspn(ios_reg *r) { r[0] = (ios_va)strcspn(gp(r[0]), gp(r[1])); }
static void h_strchr(ios_reg *r)
{
    const char *p = strchr(gp(r[0]), (int)r[1]);
    r[0] = p ? r[0] + (ios_va)(p - (const char *)gp(r[0])) : 0;
}
static void h_strrchr(ios_reg *r)
{
    const char *p = strrchr(gp(r[0]), (int)r[1]);
    r[0] = p ? r[0] + (ios_va)(p - (const char *)gp(r[0])) : 0;
}
static void h_strstr(ios_reg *r)
{
    const char *p = strstr(gp(r[0]), gp(r[1]));
    r[0] = p ? r[0] + (ios_va)(p - (const char *)gp(r[0])) : 0;
}
static void h_strdup(ios_reg *r)
{
    size_t n = strlen(gp(r[0])) + 1;
    ios_va d = ios_malloc((ios_va)n);
    if (d) memcpy(gp(d), gp(r[0]), n);
    r[0] = d;
}
static void h_strerror(ios_reg *r)
{
    static ios_va cell;
    if (!cell) cell = ios_malloc(128);
    snprintf(gp(cell), 128, "%s", strerror((int)r[0]));
    r[0] = cell;
}
/* strtod/strtol/...: the end pointer is translated back to a guest address. */

static void h_strtod(ios_reg *r)
{
    char *end;
    double v = strtod(gp(r[0]), &end);
    if (r[1]) ios_wr32(r[1], r[0] + (ios_va)(end - (char *)gp(r[0])));
    ret_dbl(r, v);
}
static void h_strtol(ios_reg *r)
{
    char *end;
    long v = strtol(gp(r[0]), &end, (int)r[2]);
    if (r[1]) ios_wr32(r[1], r[0] + (ios_va)(end - (char *)gp(r[0])));
    r[0] = (ios_va)v;
}
static void h_strtoll(ios_reg *r)
{
    char *end;
    long long v = strtoll(gp(r[0]), &end, (int)r[2]);
    if (r[1]) ios_wr32(r[1], r[0] + (ios_va)(end - (char *)gp(r[0])));
    ret64(r, (uint64_t)v);
}
static void h_strtoull(ios_reg *r)
{
    char *end;
    unsigned long long v = strtoull(gp(r[0]), &end, (int)r[2]);
    if (r[1]) ios_wr32(r[1], r[0] + (ios_va)(end - (char *)gp(r[0])));
    ret64(r, v);
}
static void h_rand(ios_reg *r) { r[0] = (ios_va)rand(); }
static void h_srand(ios_reg *r) { srand(r[0]); }
static void h_time(ios_reg *r)
{
    ios_va t = (ios_va)time(NULL);
    if (r[0]) ios_wr32(r[0], t);
    r[0] = t;
}
static void h_rintf(ios_reg *r) { ret_flt(r, rintf(flt(r[0]))); }
static void h_zero(ios_reg *r) { r[0] = 0; }
static void h_one(ios_reg *r) { r[0] = 1; }
static void h_mach_timebase_info(ios_reg *r)
{
    ios_wr32(r[0], 1);
    ios_wr32(r[0] + 4, 1);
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
        ios_wr32(r[0], error == ENAMETOOLONG ? 63 : error);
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
        ios_wr32(r[0], error == ENAMETOOLONG ? 63 : error == ELOOP ? 62 : error);
    }
    r[0] = error ? UINT32_MAX : 0;
}

struct guest_dir_stream {
    struct guest_dir_stream *next;
    DIR *dir;
    ios_va cell;
};
static struct guest_dir_stream *dir_streams;

static void directory_error(ios_reg *r, int error, ios_va result)
{
    h_error(r);
    ios_wr32(r[0], error == ENAMETOOLONG ? 63 : error == ELOOP ? 62 : error);
    r[0] = result;
}
static void h_opendir(ios_reg *r)
{
    char host[2048];
    const char *path = ios_host_path(gstr(r[0]), host, sizeof host);
    DIR *dir = *path ? opendir(path) : NULL;
    if (!dir) { directory_error(r, errno, 0); return; }
    struct guest_dir_stream *s = malloc(sizeof *s);
    ios_va cell = s ? ios_malloc(4 + 24 + 1024) : 0;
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
    ios_free(s->cell); free(s);
    if (error) directory_error(r, error, UINT32_MAX);
    else r[0] = 0;
}
#define MAX_FILES 256
static FILE *files[MAX_FILES];
static ios_va file_cells[MAX_FILES];

static ios_va file_cell(unsigned index)
{
    if (!file_cells[index]) {
        file_cells[index] = ios_host_data_alloc(16);
        ios_wr32(file_cells[index], index);
    }
    return file_cells[index];
}
static FILE *file_of(ios_va cell)
{
    ios_va i = cell ? ios_rd32(cell) : MAX_FILES;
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
    ios_va i = ios_rd32(r[0]);
    r[0] = f && i >= 3 ? (ios_va)fclose(f) : 0;
    if (i >= 3 && i < MAX_FILES) files[i] = NULL;
}
static void h_fread(ios_reg *r)
{
    FILE *f = file_of(r[3]);
    r[0] = f && r[1] && r[2] ? (ios_va)fread(gp(r[0]), r[1], r[2], f) : 0;
}
static void h_fwrite(ios_reg *r)
{
    FILE *f = file_of(r[3]);
    r[0] = f && r[1] && r[2] ? (ios_va)fwrite(gp(r[0]), r[1], r[2], f) : 0;
}
static void h_fseek(ios_reg *r) { FILE *f = file_of(r[0]); r[0] = f ? (ios_va)fseek(f, (int32_t)r[1], (int)r[2]) : (ios_va)-1; }
static void h_ftell(ios_reg *r) { FILE *f = file_of(r[0]); r[0] = f ? (ios_va)ftell(f) : (ios_va)-1; }
static void h_rewind(ios_reg *r) { FILE *f = file_of(r[0]); if (f) rewind(f); }
static void h_feof(ios_reg *r) { FILE *f = file_of(r[0]); r[0] = f ? (ios_va)feof(f) : 1; }
static void h_ferror(ios_reg *r) { FILE *f = file_of(r[0]); r[0] = f ? (ios_va)ferror(f) : 1; }
static void h_fputs(ios_reg *r) { FILE *f = file_of(r[1]); r[0] = f ? (ios_va)fputs(gp(r[0]), f) : (ios_va)-1; }
static void h_fputc(ios_reg *r) { FILE *f = file_of(r[1]); r[0] = f ? (ios_va)fputc((int)r[0], f) : (ios_va)-1; }
static void h_fprintf(ios_reg *r)
{
    FILE *f = file_of(r[0]);
    char *buf = malloc(65536);
    int n = ios_host_format(buf, 65536, gp(r[1]), r, 2);
    if (f) fwrite(buf, 1, (size_t)(n < 65535 ? n : 65535), f);
    free(buf);
    r[0] = (ios_va)n;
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
    for (int i = 0; i < 8; i++) ios_wr32(r[0] + 4 * i, r[4 + i]);
    ios_wr32(r[0] + 32, r[13]);
    ios_wr32(r[0] + 36, r[14]);
    r[0] = 0;
}
static void h_longjmp(ios_reg *r)
{
    ios_va buf = r[0], val = r[1] ? r[1] : 1;
    for (int i = 0; i < 8; i++) r[4 + i] = ios_rd32(buf + 4 * i);
    r[13] = ios_rd32(buf + 32);
    r[14] = ios_rd32(buf + 36);
    r[0] = val;
}

static void retry(void);
static void dispatch_once32(ios_reg *r, ios_va function)
{
    ios_va state=ios_rdp(r[0]);
    if (state==(ios_guest64 ? ~(ios_va)0 : UINT32_MAX)) return;
    if (state) { retry(); return; }
    /* Run on the caller's guest stack so a blocked initializer can yield.
     * Publish completion only after the client function returns. */
    static ios_va entry;
    if (!entry && ios_guest64) {          /* {save pred, lr; fn(arg); pred = ~0; return} */
        static const uint32_t code64[] = { 0xa9bf7be0, 0xaa0103e0, 0xd63f0040, 0xa8c17be1, 0x92800002, 0xf9000022, 0xd65f03c0 };
        entry=guest64_map(4096,7);
        memcpy(gp(entry),code64,sizeof code64);
    }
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
    ios_wrp(r[0],1);
    r[2]=function;
    ios_host_jump(entry);
}
static void h_dispatch_once(ios_reg *r) { dispatch_once32(r,ios_rdp(r[1]+(ios_guest64?16:12))); }
static void h_dispatch_once_f(ios_reg *r) { dispatch_once32(r,r[2]); }

/* ---- environment ------------------------------------------------------------------- */

static void h_arc4random(ios_reg *r) { r[0]=arc4random(); }
static void h_getenv(ios_reg *r) { r[0] = 0; }
static void h_sysctlbyname(ios_reg *r)  /* (name, old, oldlenp, new, newlen) */
{
    const char *name = gp(r[0]);
    const char *text = luna_streq(name, "hw.machine") ? "iPhone5,2" :
                       luna_streq(name, "hw.model") ? "N42AP" : NULL;
    if (text && r[1] && r[2]) {
        ios_va n = (ios_va)strlen(text) + 1;
        if (ios_rd32(r[2]) >= n) memcpy(gp(r[1]), text, n);
        ios_wr32(r[2], n);
        r[0] = 0;
        return;
    }
    ios_va value = luna_streq(name, "hw.ncpu") || luna_streq(name, "hw.activecpu") ? 2 :
                     luna_streq(name, "hw.memsize") ? 1u << 30 : luna_streq(name, "hw.cpufrequency") ? 1300000000u : 0;
    if (r[1] && r[2] && ios_rd32(r[2]) >= 4) {
        ios_wr32(r[1], value);
        ios_wr32(r[2], 4);
        r[0] = 0;
    } else r[0] = (ios_va)-1;
}
static void h_fail(ios_reg *r) { r[0] = (ios_va)-1; }
/* Darwin 32-bit struct stat (64-bit inode): dev 0, mode 4 (u16), nlink 6 (u16), ino 8, uid 16, gid 20,
 * rdev 24, atime 28, mtime 36, ctime 44, birthtime 52, size 60, blocks 68, blksize 76 (108 bytes). */
static void put_stat(ios_va at, const struct stat *st)
{
    uint8_t *d = gp(at);
    memset(d, 0, 108);
    ios_va v;
    v = (ios_va)st->st_dev; memcpy(d, &v, 4);
    uint16_t m = (uint16_t)st->st_mode, n = (uint16_t)st->st_nlink;
    memcpy(d + 4, &m, 2); memcpy(d + 6, &n, 2);
    uint64_t ino = st->st_ino; memcpy(d + 8, &ino, 8);
    v = st->st_uid; memcpy(d + 16, &v, 4);
    v = st->st_gid; memcpy(d + 20, &v, 4);
    ios_va t[2] = { (ios_va)st->st_atime, 0 }; memcpy(d + 28, t, 8);
    t[0] = (ios_va)st->st_mtime; memcpy(d + 36, t, 8);
    t[0] = (ios_va)st->st_ctime; memcpy(d + 44, t, 8);
    memcpy(d + 52, t, 8);
    uint64_t size = (uint64_t)st->st_size; memcpy(d + 60, &size, 8);
    uint64_t blocks = (uint64_t)st->st_blocks; memcpy(d + 68, &blocks, 8);
    v = (ios_va)st->st_blksize; memcpy(d + 76, &v, 4);
}
static void h_stat(ios_reg *r)
{
    char path[2048];
    struct stat st;
    int bad = stat(ios_host_path(gp(r[0]), path, sizeof path), &st);
    if (getenv("LUNARIA_TRACE_IOS_FILES")) fprintf(stderr, "[ios] stat(%s) -> %d\n", (char *)gp(r[0]), bad);
    if (bad) { r[0] = (ios_va)-1; return; }
    put_stat(r[1], &st);
    r[0] = 0;
}

/* ---- zlib: a guest z_stream (32-bit layout) drives a host z_stream ------------------------------ */
#include <zlib.h>
#define MAX_Z 64
static z_stream *zs[MAX_Z];

static z_stream *z_of(ios_va g)
{
    ios_va id = ios_rd32(g + 28);          /* guest `state` field holds our index */
    return id && id < MAX_Z ? zs[id] : NULL;
}
static void z_in(ios_va g, z_stream *z)
{
    z->next_in = gp(ios_rd32(g));
    z->avail_in = ios_rd32(g + 4);
    z->next_out = gp(ios_rd32(g + 12));
    z->avail_out = ios_rd32(g + 16);
}
static void z_out(ios_va g, z_stream *z)
{
    ios_wr32(g, ios_rd32(g) + (ios_rd32(g + 4) - z->avail_in));
    ios_wr32(g + 4, z->avail_in);
    ios_wr32(g + 8, (ios_va)z->total_in);
    ios_wr32(g + 12, ios_rd32(g + 12) + (ios_rd32(g + 16) - z->avail_out));
    ios_wr32(g + 16, z->avail_out);
    ios_wr32(g + 20, (ios_va)z->total_out);
    ios_wr32(g + 48, (ios_va)z->adler);
}
static int z_start(ios_va g, int window)
{
    unsigned id = 1;
    while (id < MAX_Z && zs[id]) id++;
    if (id == MAX_Z) return Z_MEM_ERROR;
    z_stream *z = calloc(1, sizeof *z);
    int rc = inflateInit2(z, window);
    if (rc != Z_OK) { free(z); return rc; }
    zs[id] = z;
    ios_wr32(g + 28, id);
    return Z_OK;
}
static void h_inflateInit(ios_reg *r) { r[0] = (ios_va)z_start(r[0], 15); }
static void h_inflateInit2(ios_reg *r) { r[0] = (ios_va)z_start(r[0], (int)r[1]); }
static void h_inflate(ios_reg *r)
{
    z_stream *z = z_of(r[0]);
    if (!z) { r[0] = (ios_va)Z_STREAM_ERROR; return; }
    z_in(r[0], z);
    int rc = inflate(z, (int)r[1]);
    z_out(r[0], z);
    r[0] = (ios_va)rc;
}
static void h_inflateEnd(ios_reg *r)
{
    z_stream *z = z_of(r[0]);
    if (!z) { r[0] = (ios_va)Z_STREAM_ERROR; return; }
    inflateEnd(z);
    free(z);
    zs[ios_rd32(r[0] + 28)] = NULL;
    ios_wr32(r[0] + 28, 0);
    r[0] = Z_OK;
}
static void h_inflateReset(ios_reg *r)
{
    z_stream *z = z_of(r[0]);
    r[0] = z ? (ios_va)inflateReset(z) : (ios_va)Z_STREAM_ERROR;
}
static void h_crc32(ios_reg *r) { r[0] = (ios_va)crc32(r[0], r[1] ? gp(r[1]) : NULL, r[2]); }

/* ---- <ctype.h>: the macros index __DefaultRuneLocale in the guest, so it must be a real table ---- */
#include <ctype.h>
static ios_va rune_type(int c)
{
    ios_va t = 0;
    if (c >= 128) return 0;
    if (isalpha(c)) t |= 0x100;
    if (iscntrl(c)) t |= 0x200;
    if (isdigit(c)) t |= 0x400 | (ios_va)(c - '0');
    if (isgraph(c)) t |= 0x800;
    if (islower(c)) t |= 0x1000;
    if (ispunct(c)) t |= 0x2000;
    if (isspace(c)) t |= 0x4000;
    if (isupper(c)) t |= 0x8000;
    if (isxdigit(c)) { t |= 0x10000; if (!isdigit(c)) t |= (ios_va)((tolower(c) - 'a') + 10); }
    if (c == ' ' || c == '\t') t |= 0x20000;
    if (isprint(c)) t |= 0x40000;
    return t;
}
static void fill_rune_locale(ios_va at)
{
    memcpy(gp(at), "RuneMagi", 8);
    memcpy((char *)gp(at) + 8, "NONE", 5);
    ios_wr32(at + 48, 0xfffd);                       /* __invalid_rune */
    for (int c = 0; c < 256; c++) {
        ios_wr32(at + 52 + 4 * c, rune_type(c));
        ios_wr32(at + 52 + 1024 + 4 * c, (ios_va)(c < 128 ? tolower(c) : c));
        ios_wr32(at + 52 + 2048 + 4 * c, (ios_va)(c < 128 ? toupper(c) : c));
    }
}
static void h_tolower(ios_reg *r) { r[0] = r[0] < 128 ? (ios_va)tolower((int)r[0]) : r[0]; }
static void h_toupper(ios_reg *r) { r[0] = r[0] < 128 ? (ios_va)toupper((int)r[0]) : r[0]; }
static void h_maskrune(ios_reg *r) { r[0] = (rune_type((int)r[0]) & r[1]) != 0; }

/* ---- sscanf: each conversion runs on the host, results are stored through guest pointers ---------- */
static int guest_sscanf(const char *s, const char *fmt, const ios_reg *r, ios_va first)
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
            if (!suppress) ios_wr32(va_word(&a), (ios_va)(p - s));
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
            if (!suppress) { ios_va d = va_word(&a); strcpy(gp(d), buf); assigned++; }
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
                ios_va d = va_word(&a);
                if (lng >= 2) { uint64_t u = (uint64_t)v; memcpy(gp(d), &u, 8); }
                else if (half == 1) *(uint16_t *)gp(d) = (uint16_t)v;
                else if (half >= 2) *(uint8_t *)gp(d) = (uint8_t)v;
                else ios_wr32(d, (ios_va)v);
                assigned++;
            }
        } else if (strchr("fFeEgG", conv)) {
            double v = 0;
            char sp2[64];
            if (width) snprintf(sp2, sizeof sp2, "%%%dlf%%n", width); else snprintf(sp2, sizeof sp2, "%%lf%%n");
            if (sscanf(p, sp2, &v, &used) < 1) return assigned;
            if (!suppress) {
                ios_va d = va_word(&a);
                if (lng) memcpy(gp(d), &v, 8); else { float f = (float)v; memcpy(gp(d), &f, 4); }
                assigned++;
            }
        } else if (conv == 's') {
            char *buf = malloc(strlen(p) + 1);
            if (sscanf(p, spec, buf, &used) < 1) { free(buf); return assigned; }
            if (!suppress) { ios_va d = va_word(&a); strcpy(gp(d), buf); assigned++; }
            free(buf);
        } else if (conv == 'c') {
            int n = width ? width : 1;
            if ((int)strlen(p) < n) return assigned;
            if (!suppress) { ios_va d = va_word(&a); memcpy(gp(d), p, (size_t)n); assigned++; }
            used = n;
        } else return assigned;
        p += used;
    }
    return assigned;
}
static void h_sscanf(ios_reg *r) { r[0] = (ios_va)guest_sscanf(gp(r[0]), gp(r[1]), r, 2); }

/* ---- threads and synchronisation ------------------------------------------------------------------------------
 * Guest threads are scheduled on one host thread, so a blocked call cannot wait on the host: it re-arms its own stub
 * (the stub ends in `bx ip`) and ends the slice, and the call runs again when the thread is next scheduled. */

extern void arm_exec_a32_image_yield(void);
extern void arm_exec_a64_image_yield(int);
extern uint32_t arm_exec_a64_image_tid(void);
extern int arm_exec_a64_image_thread(uint64_t, uint64_t, const uint64_t *, uint64_t);
extern int arm_exec_a32_image_thread(uint32_t, uint32_t, const uint32_t *, uint32_t);
extern int arm_exec_a32_image_map(uint32_t *, uint32_t, uint32_t, _Bool, uint32_t);

static ios_va current_stub;
static unsigned current_slot;
static void retry(void) { jump_target = current_stub; if (ios_guest64) arm_exec_a64_image_yield(0); else arm_exec_a32_image_yield(); }

extern uint32_t arm_exec_a64_image_tid(void);
static unsigned cur_tid(void) { return ios_guest64 ? arm_exec_a64_image_tid() - 1 : (unsigned)arm_exec_a32_image_tid(); }
static void yield_now(void) { if (ios_guest64) arm_exec_a64_image_yield(0); else arm_exec_a32_image_yield(); }
#define MAX_TID 128
static uint64_t now_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}

/* mutexes, keyed by guest address */
struct mutex { ios_va addr, owner, count, type; };
static struct mutex mutexes[512];
static struct mutex *mutex_of(ios_va addr)
{
    for (unsigned i = 0; i < 512; i++)
        if (mutexes[i].addr == addr) return &mutexes[i];
    for (unsigned i = 0; i < 512; i++)
        if (!mutexes[i].addr) { mutexes[i].addr = addr; return &mutexes[i]; }
    return &mutexes[0];
}
static ios_va me(void) { return ios_guest64 ? arm_exec_a64_image_tid() : arm_exec_a32_image_tid() + 1; }
static void h_mutex_init(ios_reg *r)
{
    struct mutex *m = mutex_of(r[0]);
    m->owner = m->count = 0;
    m->type = r[1] ? ios_rd32(r[1] + W) : 0;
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
static void h_mutexattr_settype(ios_reg *r) { ios_wr32(r[0] + W, r[1]); r[0] = 0; }

/* condition variables: a sequence number per cond; each waiter remembers the one it saw */
struct waiter { ios_va cond, seq, phase; uint64_t deadline; };
static struct waiter waiters[MAX_TID];
static ios_va cond_seq[64], cond_addr[64];
static ios_va *cond_of(ios_va addr)
{
    for (unsigned i = 0; i < 64; i++) if (cond_addr[i] == addr) return &cond_seq[i];
    for (unsigned i = 0; i < 64; i++) if (!cond_addr[i]) { cond_addr[i] = addr; return &cond_seq[i]; }
    return &cond_seq[0];
}
static void cond_wait(ios_reg *r, int timed)
{
    struct waiter *w = &waiters[me() % MAX_TID];
    struct mutex *m = mutex_of(r[1]);
    ios_va *seq = cond_of(r[0]);
    if (w->phase == 0) {                             /* enter the wait: release the mutex */
        w->cond = r[0]; w->seq = *seq; w->phase = 1;

        w->deadline = 0;
        if (timed) {
            uint64_t sec = ios_guest64 ? ios_rdp(r[2]) : ios_rd32(r[2]), nsec = ios_guest64 ? ios_rdp(r[2] + 8) : ios_rd32(r[2] + 4);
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
static void h_cond_signal(ios_reg *r) {(*cond_of(r[0]))++; r[0] = 0; }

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
static void h_nanosleep(ios_reg *r) { sleep_for(r, (uint64_t)ios_rdp(r[0]) * 1000000000u + ios_rdp(r[0] + (ios_guest64 ? 8 : 4))); }
static void h_sched_yield(ios_reg *r) { arm_exec_a32_image_yield(); r[0] = 0; }

/* semaphores: dispatch_semaphore_t, semaphore_t (mach) and sem_t share one guest cell {count} */
static void h_sem_create(ios_reg *r)               /* dispatch_semaphore_create(value) */
{
    ios_va cell = ios_host_data_alloc(16);
    ios_wr32(cell, r[0]);
    r[0] = cell;
}
static void h_mach_sem_create(ios_reg *r)          /* semaphore_create(task, semaphore_t *, policy, value) */
{
    ios_va cell = ios_host_data_alloc(16);
    ios_wr32(cell, r[3]);
    ios_wr32(r[1], cell);
    r[0] = 0;
}
static struct sleeper sem_waiters[MAX_TID];
static int sem_wait_common(ios_va cell, uint64_t timeout_ns, int forever)
{
    int32_t count = (int32_t)ios_rd32(cell);
    struct sleeper *w0 = &sem_waiters[me() % MAX_TID];
    if (count > 0) { ios_wr32(cell, (ios_va)count - 1); w0->armed = 0; return 0; }
    if (forever) return 1;
    struct sleeper *w = &sem_waiters[me() % MAX_TID];
    if (!w->armed) { w->armed = 1; w->deadline = now_ns() + timeout_ns; }
    if (now_ns() >= w->deadline) { w->armed = 0; return 2; }
    return 1;
}
static void h_dispatch_sem_wait(ios_reg *r)         /* (sem, dispatch_time_t as 64-bit: r1:r2) */
{
    uint64_t when = ios_guest64 ? r[1] : (uint64_t)r[2] << 32 | r[1];
    int forever = when == ~0ull;
    uint64_t t = when == 0 ? 0 : (when > now_ns() ? when - now_ns() : 0);
    int rc = sem_wait_common(r[0], when == 0 ? 0 : t, forever);
    if (rc == 1 && when != 0) { retry(); return; }
    r[0] = rc == 0 ? 0 : 49;                         /* timeout */
}
static void h_dispatch_sem_signal(ios_reg *r) { ios_wr32(r[0], ios_rd32(r[0]) + 1); r[0] = 0; }
static void h_mach_sem_wait(ios_reg *r)
{
    int rc = sem_wait_common(r[0], 0, 1);
    if (rc == 1) { retry(); return; }
    r[0] = 0;
}
static void h_mach_sem_signal(ios_reg *r) { ios_wr32(r[0], ios_rd32(r[0]) + 1); r[0] = 0; }

/* thread creation: a guest start routine that calls fn(arg), stores the result and marks the record done */
static ios_va thread_stub;
static ios_va thread_records[MAX_TID];
static void h_thread_done(ios_reg *r) { ios_wrp(r[0], 1); }
static ios_va record_for_tid(ios_va tid)
{
    if (!thread_records[tid % MAX_TID]) {
        thread_records[tid % MAX_TID] = ios_host_data_alloc(4 * W);
        ios_wrp(thread_records[tid % MAX_TID] + 2 * W, tid);
    }
    return thread_records[tid % MAX_TID];
}
static void dump_slots(void);
/* The 64-bit start routine of a thread: x0 = {fn, arg, record, done}; the result lands in the record, `done`
 * marks it finished, and the exit trap ends the thread. */
#define IOS_THREAD_EXIT64 0x7fe2u
static void create_thread64(ios_reg *r)           /* (thread*, attr, fn, arg) */
{
    static ios_va start;
    if (!start) {
        const uint32_t code[] = {
            0xa9be7bfd, 0xf9000bf3, 0xaa0003f3, 0xf9400261, 0xf9400660, 0xd63f0020,   /* r = fn(arg) */
            0xf9400a61, 0xf9000420, 0xaa0103e0, 0xf9400e62, 0xd63f0040,               /* rec->result = r; done(rec) */
            0xd2800010 | (IOS_THREAD_EXIT64 << 5), 0xd4001001 };                      /* exit trap */
        start = guest64_map(16384, 7);
        if (!start) { r[0] = 12; return; }
        memcpy(gp(start), code, sizeof code);
    }
    const uint64_t size = 1u << 20;
    ios_va stack = guest64_map(size, 3), block = ios_host_data_alloc(32), tls = ios_host_data_alloc(512),
           rec = ios_host_data_alloc(32);
    if (!stack || !block || !tls || !rec) { r[0] = 12; return; }
    ios_wrp(block, r[2]);
    ios_wrp(block + 8, r[3]);
    ios_wrp(block + 16, rec);
    ios_wrp(block + 24, ios_host_make_stub(h_thread_done));
    uint64_t args[6] = { block, 0, 0, 0, 0, 0 };
    int tid = arm_exec_a64_image_thread(start, stack + size - 16, args, tls);
    if (tid < 0) { r[0] = 11; return; }

    ios_wrp(rec + 16, tid);
    ios_wrp(rec + 24, stack + size);
    thread_records[(ios_va)tid % MAX_TID] = rec;
    if (r[0]) ios_wrp(r[0], rec);
    r[0] = 0;
}
static void h_pthread_create(ios_reg *r)           /* (thread*, attr, fn, arg) */
{
    if (getenv("LUNARIA_TRACE_IOS_SLOTS")) dump_slots();
    if (ios_guest64) { create_thread64(r); return; }
    if (!thread_stub) {
        thread_stub = ios_host_data_alloc(64) ;
        static const ios_va code[] = { 0xe92d4070, 0xe5904000, 0xe5905008, 0xe590600c, 0xe5900004,
                                         0xe12fff34, 0xe5850004, 0xe1a00005, 0xe12fff36, 0xe8bd8070 };
        for (unsigned i = 0; i < 10; i++) ios_wr32(thread_stub + 4 * i, code[i]);
    }
    uint32_t stack = 0, size = 1u << 20;
    if (arm_exec_a32_image_map(&stack, size, 4095, 1, 3)) { r[0] = 12; return; }
    ios_va block = ios_host_data_alloc(32), tls = ios_host_data_alloc(512);
    ios_va rec = ios_host_data_alloc(16);
    ios_wr32(block, r[2]);
    ios_wr32(block + 4, r[3]);
    ios_wr32(block + 8, rec);
    ios_wr32(block + 12, ios_host_make_stub(h_thread_done));
    uint32_t args[6] = { (uint32_t)block, 0, 0, 0, 0, 0 };
    int tid = arm_exec_a32_image_thread(thread_stub, stack + size - 16, args, tls);
    if (tid < 0) { r[0] = 11; return; }
    ios_wr32(rec + 8, (ios_va)tid + 1);
    thread_records[((ios_va)tid + 1) % MAX_TID] = rec;
    if (r[0]) ios_wr32(r[0], rec);
    r[0] = 0;
}
static void h_pthread_join(ios_reg *r)
{
    if (!ios_rdp(r[0])) { retry(); return; }
    if (r[1]) ios_wrp(r[1], ios_rdp(r[0] + W));
    r[0] = 0;
}
static void h_pthread_self(ios_reg *r) { r[0] = record_for_tid(me()); }
static void h_pthread_main_np(ios_reg *r) { r[0] = me() == 1; }
static void h_pthread_threadid_np(ios_reg *r)
{
    if (r[1]) { ios_wr32(r[1], me()); ios_wr32(r[1] + 4, 0); }
    r[0] = 0;
}
static void h_pthread_equal(ios_reg *r) { r[0] = r[0] == r[1]; }

/* thread-specific data */
static ios_va tsd[64][MAX_TID];
static ios_va tsd_next = 1;
static void h_key_create(ios_reg *r) { if (tsd_next >= 64) { r[0] = 12; return; } ios_wrp(r[0], tsd_next++); r[0] = 0; }
static void h_getspecific(ios_reg *r) { r[0] = r[0] < 64 ? tsd[r[0]][me() % MAX_TID] : 0; }
static void h_setspecific(ios_reg *r) { if (r[0] < 64) tsd[r[0]][me() % MAX_TID] = r[1]; r[0] = 0; }
static void h_pthread_once(ios_reg *r)             /* (once {sig, state}, fn) */
{
    if (ios_rd32(r[0] + W)) { r[0] = 0; return; }
    ios_wr32(r[0] + W, 1);
    ios_call(r[1], 0, 0, 0, 0, NULL, 0);
    r[0] = 0;
}

/* ---- runners: a guest thread that executes calls the host hands it ---------------------------------------------------
 * The loop below calls `next` (a host function), which returns the address of a call descriptor
 *   {fn, a0, a1, a2, a3, stack0, stack1, result0, result1}
 * or 0 when idle (after yielding). The calls run natively on that guest thread, so anything they wait for
 * (locks, semaphores, other threads) is scheduled normally. */
ios_va ios_host_runner_code(ios_host_fn next)
{
    static const uint32_t loop[] = { 0xe92d40f0, 0xe59f6048, 0xe12fff36, 0xe3500000, 0x0afffffb, 0xe1a04000, 0xe5945000,
        0xe5941008, 0xe594200c, 0xe5943010, 0xe24dd008, 0xe5946014, 0xe58d6000, 0xe5946018, 0xe58d6004, 0xe5940004,
        0xe12fff35, 0xe28dd008, 0xe584001c, 0xe5841020, 0xeaffffeb, 0x00000000 };
    /* 64-bit guest: the same loop over 8-byte descriptor words {fn, a0..a3, -, -, result0, result1}. */
    static const uint32_t loop64[] = { 0xa9be7bfd, 0xa90153f3, 0x580001d3, 0xd63f0260, 0xb4ffffe0, 0xaa0003f4,
        0xf9400289, 0xf9400680, 0xf9400a81, 0xf9400e82, 0xf9401283, 0xd63f0120, 0xf9001e80, 0xf9002281, 0x17fffff5,
        0xd503201f };
    if (ios_guest64) {
        ios_va code64 = guest64_map(4096, 7);              /* the heap is not executable */
        for (unsigned i = 0; i < 16; i++) ios_wr32(code64 + 4 * i, loop64[i]);
        ios_wrp(code64 + sizeof loop64, ios_host_make_stub(next));
        return code64;
    }
    ios_va code = ios_host_data_alloc(sizeof loop);
    for (unsigned i = 0; i < 22; i++) ios_wr32(code + 4 * i, loop[i]);
    ios_wr32(code + 4 * 21, ios_host_make_stub(next));
    return code;
}
/* Start the runner on a new guest thread. */
int ios_host_runner_thread(ios_host_fn next)
{
    if (ios_guest64) {
        const uint64_t size64 = 1u << 20;
        ios_va stack64 = guest64_map(size64, 3), tls64 = ios_host_data_alloc(512);
        const uint64_t none[6] = { 0 };
        if (!stack64 || !tls64) return -1;
        return arm_exec_a64_image_thread(ios_host_runner_code(next), stack64 + size64 - 16, none, tls64);
    }
    uint32_t stack = 0, size = 1u << 20, tls = ios_host_data_alloc(512);
    if (arm_exec_a32_image_map(&stack, size, 4095, 1, 3)) return -1;
    uint32_t args[6] = { 0 };
    return arm_exec_a32_image_thread(ios_host_runner_code(next), stack + size - 16, args, tls);
}

enum { BLOCK_HEAP = 1u<<24, BLOCK_HELPERS = 1u<<25, BLOCK_GLOBAL = 1u<<28 };
/* Block ABI: {isa, int flags, int reserved, invoke, descriptor}; descriptor {reserved, size, copy, dispose}.
 * A 64-bit guest has 8-byte pointers, so the fields move.  A byref cell is {isa, forwarding, int flags, int size, copy,
 * dispose}. */
#define BLK_FLAGS W
#define BLK_INVOKE (ios_guest64 ? 16u : 12u)
#define BLK_DESC (ios_guest64 ? 24u : 16u)
#define DESC_SIZE W
#define DESC_COPY (2 * W)
#define DESC_DISPOSE (3 * W)
#define REF_FORWARD W
#define REF_FLAGS (ios_guest64 ? 16u : 8u)
#define REF_SIZE (ios_guest64 ? 20u : 12u)
#define REF_COPY (ios_guest64 ? 24u : 16u)
#define REF_DISPOSE (ios_guest64 ? 32u : 20u)
static ios_va block_copy32(ios_va b)
{
    if (!b) return 0;
    ios_va flags = ios_rd32(b+BLK_FLAGS), desc = ios_rdp(b+BLK_DESC);
    if (flags & BLOCK_GLOBAL) return b;
    if (flags & BLOCK_HEAP) {
        if ((flags & 0xffff) != 0xffff) ios_wr32(b+BLK_FLAGS, flags+1);
        return b;
    }
    ios_va size = ios_rdp(desc+DESC_SIZE), dst = ios_malloc(size);
    if (!dst) return 0;
    memcpy(gp(dst), gp(b), size);
    ios_wrp(dst, ios_objc_class("__NSMallocBlock__"));
    ios_wr32(dst+BLK_FLAGS, (flags & ~0xffffu) | BLOCK_HEAP | 1);
    if (flags & BLOCK_HELPERS) ios_call(ios_rdp(desc+DESC_COPY), dst,b,0,0,NULL,0);
    return dst;
}
static void block_release32(ios_va b)
{
    if (!b) return;
    ios_va flags = ios_rd32(b+BLK_FLAGS);
    if (!(flags & BLOCK_HEAP) || (flags & 0xffff)==0xffff) return;
    ios_wr32(b+BLK_FLAGS, --flags);
    if (flags & 0xffff) return;
    if (flags & BLOCK_HELPERS)
        ios_call(ios_rdp(ios_rdp(b+BLK_DESC)+DESC_DISPOSE),b,0,0,0,NULL,0);
    ios_free(b);
}
static void h_block_copy(ios_reg *r) { r[0] = block_copy32(r[0]); }
static void h_block_release(ios_reg *r) { block_release32(r[0]); }
static void h_block_self(ios_reg *r) { (void)r; }
/* A block is an object too: copying or retaining it gives the heap copy, releasing drops a reference. */
void ios_host_block_methods(void)
{
    static const char *const classes[] = { "__NSStackBlock__", "__NSGlobalBlock__", "__NSMallocBlock__" };
    struct ios_method list[3 * 6];
    size_t n = 0;
    for (unsigned i = 0; i < 3; i++) {
        list[n++] = (struct ios_method){ classes[i], "-copy", h_block_copy };
        list[n++] = (struct ios_method){ classes[i], "-copyWithZone:", h_block_copy };
        list[n++] = (struct ios_method){ classes[i], "-retain", h_block_copy };
        list[n++] = (struct ios_method){ classes[i], "-release", h_block_release };
        list[n++] = (struct ios_method){ classes[i], "-autorelease", h_block_self };
        list[n++] = (struct ios_method){ classes[i], "-dealloc", h_block_self };
    }
    ios_objc_add_methods(list, n);
}
static void h_block_assign(ios_reg *r)
{
    ios_va dst=r[0], src=r[1], field=r[2];
    if (src && !(field & 128)) {
        if (field & 8) {
            ios_va cell=ios_rdp(src+REF_FORWARD), flags=ios_rd32(cell+REF_FLAGS);
            if (!(flags & BLOCK_HEAP)) {
                ios_va size=ios_rd32(cell+REF_SIZE), heap=ios_malloc(size);
                if (!heap) { stop_requested=1; return; }
                memcpy(gp(heap),gp(cell),size);
                ios_wr32(heap+REF_FLAGS,flags|BLOCK_HEAP|2);
                ios_wrp(cell+REF_FORWARD,heap);
                ios_wrp(heap+REF_FORWARD,heap);
                if (flags & BLOCK_HELPERS) ios_call(ios_rdp(cell+REF_COPY),heap,cell,0,0,NULL,0);
                cell=heap;
            } else if ((flags & 0xffff)!=0xffff) ios_wr32(cell+REF_FLAGS,flags+1);
            src=cell;
        } else if ((field & 7)==7) src=block_copy32(src);
        else if ((field & 7)==3 && !(field & 16)) ios_objc_retain(src);
    }
    ios_wrp(dst,src);
}
static void h_block_dispose(ios_reg *r)
{
    ios_va src=r[0], field=r[1];
    if (!src || (field & 128)) return;
    if (field & 8) {
        ios_va cell=ios_rdp(src+REF_FORWARD), flags=ios_rd32(cell+REF_FLAGS);
        if (!(flags & BLOCK_HEAP) || (flags & 0xffff)==0xffff) return;
        ios_wr32(cell+REF_FLAGS,--flags);
        if (flags & 0xffff) return;
        if (flags & BLOCK_HELPERS) ios_call(ios_rdp(cell+REF_DISPOSE),cell,0,0,0,NULL,0);
        ios_free(cell);
    } else if ((field & 7)==7) block_release32(src);
    else if ((field & 7)==3 && !(field & 16)) ios_objc_release(r,src);
}
struct dispatch_q {
    ios_va refs, context, finalizer, busy, concurrent, immortal;
    char label[];
};
struct dispatch_job {
    struct dispatch_job *next;
    ios_va q, block;
    uint64_t when;
    int sync, done;
    ios_va group, source;                 /* a group to leave, or a timer source to rearm, when it finishes */
};
struct dispatch_worker { struct dispatch_job *active; ios_va descriptor; };
static struct dispatch_job *jobs, **jobs_tail = &jobs, *sync_jobs[MAX_TID];
static struct dispatch_worker workers[MAX_TID];
static ios_va main_queue;
static unsigned worker_count;
static ios_va queue_new(const char *label, int concurrent, int immortal)
{
    ios_va q = ios_calloc(sizeof(struct dispatch_q) + strlen(label) + 1);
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
    static ios_va queues[4];
    unsigned i;
    switch ((int32_t)r[0]) {
    case 2: i=0; break; case 0: i=1; break; case -2: i=2; break;
    case INT16_MIN: i=3; break; default: r[0]=0; return;
    }
    if (r[1]) { r[0]=0; return; }
    if (!queues[i]) queues[i]=queue_new("com.apple.root",1,1);
    r[0]=queues[i];
}
static void queue_drop(ios_va q)
{
    struct dispatch_q *p=gp(q);
    if (p->immortal || --p->refs) return;
    ios_va fn=p->finalizer, context=p->context;
    ios_free(q);
    if (fn && context) ios_call(fn,context,0,0,0,NULL,0);
}
static void h_dispatch_release(ios_reg *r)
{
    /* Semaphore cells allocated in the static import arena live until exit. */
    if (r[0] && !(r[0]>=DATA_BASE && r[0]<DATA_BASE+DATA_SIZE)) queue_drop(r[0]);
}
static void h_queue_context(ios_reg *r) { ((struct dispatch_q *)gp(r[0]))->context=r[1]; }
static void h_queue_finalizer(ios_reg *r) { ((struct dispatch_q *)gp(r[0]))->finalizer=r[1]; }

struct dispatch_source;
static void source_fired(struct dispatch_job *j);
ios_va ios_dispatch_next(void)
{
    unsigned tid=cur_tid();
    if (tid>=MAX_TID) return 0;
    struct dispatch_worker *w=&workers[tid];
    if (w->active) {
        struct dispatch_job *j=w->active;
        w->active=NULL;
        ((struct dispatch_q *)gp(j->q))->busy--;
        if (!j->sync && !j->source) block_release32(j->block);
        if (j->group) ios_wrp(j->group, ios_rdp(j->group) - 1);
        if (j->source) source_fired(j);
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
        if (!w->descriptor) w->descriptor=ios_host_data_alloc(80);
        ios_wrp(w->descriptor,ios_rdp(j->block+BLK_INVOKE));
        ios_wrp(w->descriptor+W,j->block);
        return w->descriptor;
    }
    return 0;
}
static void dispatch_worker_next(ios_reg *r)
{
    r[0]=ios_dispatch_next();
    if (!r[0]) yield_now();
}
static void submit_block(ios_va q, ios_va b, int sync, uint64_t when)
{
    unsigned tid=cur_tid();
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
static void h_dispatch_after(ios_reg *r)
{
    if (ios_guest64) submit_block(r[1],r[2],0,r[0]);
    else submit_block(r[2],r[3],0,((uint64_t)r[1]<<32)|r[0]);
}
static void h_dispatch_time(ios_reg *r)
{
    uint64_t t=ios_guest64 ? r[0] : ((uint64_t)r[1]<<32)|r[0];
    int64_t delta=ios_guest64 ? (int64_t)r[1] : (int64_t)(((uint64_t)r[3]<<32)|r[2]);
    if (!t) t=now_ns();
    if (t!=UINT64_MAX) {
        if (delta<0 && (0-(uint64_t)delta)>=t) t=1;
        else if (delta>0 && UINT64_MAX-t<(uint64_t)delta) t=UINT64_MAX;
        else t+=(uint64_t)delta;
    }
    r[0]=ios_guest64 ? t : (uint32_t)t; r[1]=ios_guest64 ? 0 : t>>32;
}

/* Dispatch groups count outstanding blocks in the first word of the group object. */
static void h_group_create(ios_reg *r) { r[0] = ios_calloc(16); }
static void h_group_enter(ios_reg *r) { ios_wrp(r[0], ios_rdp(r[0]) + 1); }
static void h_group_leave(ios_reg *r) { if (ios_rdp(r[0])) ios_wrp(r[0], ios_rdp(r[0]) - 1); }
static void h_group_wait(ios_reg *r)
{
    if (ios_rdp(r[0])) { retry(); return; }
    r[0] = 0;
}
static struct dispatch_job *submit_job(ios_va q, ios_va b, uint64_t when)
{
    struct dispatch_job *j=calloc(1,sizeof *j);
    if (!j) { stop_requested=1; return NULL; }
    j->q=q; j->block=b; j->when=when;
    struct dispatch_q *p=gp(q);
    if (!p->immortal) p->refs++;
    *jobs_tail=j; jobs_tail=&j->next;
    if (q!=main_queue && worker_count<2 && ios_host_runner_thread(dispatch_worker_next)>=0) worker_count++;
    return j;
}
static void h_group_async(ios_reg *r)              /* (group, queue, block) */
{
    ios_va block = block_copy32(r[2]);
    struct dispatch_job *j = submit_job(r[1], block, 0);
    if (!j) return;
    ios_wrp(r[0], ios_rdp(r[0]) + 1);
    j->group = r[0];
}
/* Timer sources: {handler, interval ns, next due ns, queue, cancelled, resumed}. */
struct dispatch_source { ios_va handler, interval, due, queue, cancelled, resumed; };
static void source_arm(ios_va src)
{
    struct dispatch_source *d = gp(src);
    if (!d->handler || d->cancelled || !d->resumed) return;
    struct dispatch_job *j = submit_job(d->queue, d->handler, d->due);
    if (j) j->source = src;
}
static void source_fired(struct dispatch_job *j)
{
    struct dispatch_source *d = gp(j->source);
    if (d->interval && !d->cancelled) { d->due = now_ns() + d->interval; source_arm(j->source); }
}
static void h_source_create(ios_reg *r)            /* (type, handle, mask, queue) */
{
    ios_va src = ios_calloc(sizeof(struct dispatch_source));
    if (src) ((struct dispatch_source *)gp(src))->queue = r[3];
    r[0] = src;
}
static void h_source_handler(ios_reg *r)
{
    struct dispatch_source *d = gp(r[0]);
    d->handler = block_copy32(r[1]);
}
static void h_source_timer(ios_reg *r)             /* (source, start, interval, leeway) */
{
    struct dispatch_source *d = gp(r[0]);
    d->due = r[1] == 0 ? now_ns() : r[1];
    d->interval = r[2] == UINT64_MAX ? 0 : r[2];
}
static void h_source_resume(ios_reg *r)
{
    if (!r[0]) return;
    struct dispatch_source *d = gp(r[0]);
    if (d->handler && !d->resumed) { d->resumed = 1; source_arm(r[0]); }
}
static void h_source_cancel(ios_reg *r) { if (r[0]) ((struct dispatch_source *)gp(r[0]))->cancelled = 1; }

/* qsort: sort a host copy, comparing through the guest comparator on scratch copies of the two elements. */
struct sort_ctx { ios_va cmp, a, b, size; };
static int sort_compare(const void *x, const void *y, void *arg)
{
    struct sort_ctx *c = arg;
    memcpy(gp(c->a), x, c->size);
    memcpy(gp(c->b), y, c->size);
    return (int32_t)ios_call(c->cmp, c->a, c->b, 0, 0, NULL, 0);
}
static void h_qsort(ios_reg *r)                    /* (base, n, size, cmp) */
{
    if (r[1] < 2 || !r[2]) return;
    struct sort_ctx c = { r[3], ios_malloc(r[2]), ios_malloc(r[2]), r[2] };
    void *copy = malloc((size_t)r[1] * r[2]);
    memcpy(copy, gp(r[0]), (size_t)r[1] * r[2]);
    qsort_r(copy, r[1], r[2], sort_compare, &c);
    memcpy(gp(r[0]), copy, (size_t)r[1] * r[2]);
    free(copy);
    ios_free(c.a);
    ios_free(c.b);
}

/* ---- SjLj unwinding -------------------------------------------------------
 * Each function with cleanups links an on-stack context {prev, call_site,
 * data[4], personality, lsda, jbuf[5]} into a chain; a throw walks it. */
static ios_va sjlj_head;
static void h_sjlj_register(ios_reg *r) { ios_wr32(r[0], sjlj_head); sjlj_head = r[0]; }
static void h_sjlj_unregister(ios_reg *r) { sjlj_head = ios_rd32(r[0]); }

/* ---- table --------------------------------------------------------------- */

static void h_dlsym(ios_reg *r);
#define H(n) { "_" #n, h_##n }
/* ---- the system as a 64-bit guest sees it ------------------------------------------------------------- */

static ios_va thread_port(ios_va tid) { return 0x1003 + tid * 0x100; }
static void h_pthread_mach_thread_np(ios_reg *r) { r[0] = thread_port(ios_rdp(r[0] + 2 * W)); }
static void h_pthread_from_mach_thread_np(ios_reg *r) { r[0] = record_for_tid((r[0] - 0x1003) / 0x100); }
static void h_mach_thread_self(ios_reg *r) { r[0] = thread_port(me()); }
static void h_mach_task_self(ios_reg *r) { r[0] = ios_task_self_port(); }
static void h_getpid(ios_reg *r) { r[0] = (ios_reg)getpid(); }
static void h_getpagesize(ios_reg *r) { r[0] = 16384; }
static void h_exit(ios_reg *r)
{
    fprintf(stderr, "[ios] exit(%d)\n", (int)r[0]);
    stop_requested = 1;
}
static void h_clock_gettime(ios_reg *r)           /* (clock id, struct timespec *): two 64-bit words */
{
    static const clockid_t clocks[] = {CLOCK_REALTIME, 0, 0, 0, CLOCK_MONOTONIC_RAW, CLOCK_MONOTONIC_RAW,
                                       CLOCK_MONOTONIC, 0, CLOCK_MONOTONIC_RAW, CLOCK_MONOTONIC_RAW};
    unsigned id = (unsigned)r[0];
    clockid_t clock = id < sizeof clocks / sizeof *clocks && (id == 0 || clocks[id]) ? clocks[id]
                    : id == 12 ? CLOCK_PROCESS_CPUTIME_ID : id == 16 ? CLOCK_THREAD_CPUTIME_ID : -1;
    struct timespec t;
    if (clock == (clockid_t)-1 || clock_gettime(clock, &t)) { r[0] = (ios_reg)-1; return; }
    ios_wrp(r[1], (ios_va)t.tv_sec);
    ios_wrp(r[1] + 8, (ios_va)t.tv_nsec);
    r[0] = 0;
}
static void h_sysconf(ios_reg *r)
{
    switch ((int)r[0]) {
    case 29: r[0] = 16384; break;                 /* _SC_PAGESIZE */
    case 57: case 58: r[0] = 2; break;            /* _SC_NPROCESSORS_CONF / _ONLN */
    case 3: r[0] = 256; break;                    /* _SC_OPEN_MAX */
    default: r[0] = (ios_reg)-1;
    }
}
/* os_unfair_lock: one word, zero when free. */
static void h_unfair_lock(ios_reg *r)
{
    if (ios_rd32(r[0])) { retry(); return; }
    ios_wr32(r[0], (uint32_t)me());
}
static void h_unfair_trylock(ios_reg *r)
{
    if (ios_rd32(r[0])) { r[0] = 0; return; }
    ios_wr32(r[0], (uint32_t)me());
    r[0] = 1;
}
static void h_unfair_unlock(ios_reg *r) { ios_wr32(r[0], 0); }
static void h_setlocale(ios_reg *r)               /* only the C locale exists */
{
    static ios_va name;
    if (!name) name = ios_strdup("C");
    r[0] = name;
}
/* reader/writer locks: `count` readers, or one writer in `owner` */
static void h_rwlock_init(ios_reg *r) { struct mutex *m = mutex_of(r[0]); m->owner = m->count = 0; r[0] = 0; }
static void h_rwlock_rdlock(ios_reg *r)
{
    struct mutex *m = mutex_of(r[0]);
    if (m->owner) { retry(); return; }
    m->count++;
    r[0] = 0;
}
static void h_rwlock_wrlock(ios_reg *r)
{
    struct mutex *m = mutex_of(r[0]);
    if (m->owner || m->count) { retry(); return; }
    m->owner = me();
    r[0] = 0;
}
static void h_rwlock_tryrdlock(ios_reg *r)
{
    struct mutex *m = mutex_of(r[0]);
    if (m->owner) { r[0] = 16; return; }
    m->count++;
    r[0] = 0;
}
static void h_rwlock_trywrlock(ios_reg *r)
{
    struct mutex *m = mutex_of(r[0]);
    if (m->owner || m->count) { r[0] = 16; return; }
    m->owner = me();
    r[0] = 0;
}
static void h_rwlock_unlock(ios_reg *r)
{
    struct mutex *m = mutex_of(r[0]);
    if (m->owner == me()) m->owner = 0;
    else if (m->count) m->count--;
    r[0] = 0;
}
/* A thread's stack: the top is recorded in its record, the main thread's is where the kernel put it. */
static void h_pthread_get_stackaddr_np(ios_reg *r)
{
    ios_va top = r[0] ? ios_rdp(r[0] + 3 * W) : 0;
    r[0] = top ? top : UINT64_C(0x16f800000) + (8u << 20);
}
static void h_pthread_get_stacksize_np(ios_reg *r) { r[0] = r[0] && ios_rdp(r[0] + 3 * W) ? (1u << 20) : (8u << 20); }
static void h_pthread_getname_np(ios_reg *r) { if (r[2]) ios_wr32(r[1], 0), r[0] = 0; else r[0] = 22; }
static void h_pthread_kill(ios_reg *r) { r[0] = 0; }
/* mach_vm_region(task, *address, *size, flavor, info, *count, *object): VM_REGION_BASIC_INFO_64 only. */
static void h_mach_vm_region(ios_reg *r)
{
    uint64_t lo, hi;
    uint32_t prot;
    if (r[3] != 9 || !r[4] || arm_exec_a64_image_region(ios_rdp(r[1]), &lo, &hi, &prot)) { r[0] = r[3] == 9 ? 1 : 4; return; }
    uint8_t *info = gp(r[4]);
    memset(info, 0, 36);
    int32_t fields[3] = {(int32_t)prot, 7, 1};         /* protection, max protection, inheritance */
    memcpy(info, fields, sizeof fields);
    ios_wrp(r[1], lo);
    ios_wrp(r[2], hi - lo);
    if (r[5]) ios_wr32(r[5], 9);
    if (r[6]) ios_wr32(r[6], 0);
    r[0] = 0;
}
/* confstr: the per-user temporary and cache directories live in the app's data container. */
static void h_confstr(ios_reg *r)                 /* (name, buf, len) */
{
    const char *leaf = r[0] == 0x10001 ? "tmp/" : r[0] == 0x10002 || r[0] == 0x10003 ? "Library/Caches/" : NULL;
    if (!leaf) { r[0] = 0; return; }
    char path[1100];
    int n = snprintf(path, sizeof path, "%s/%s", ios_host_data_virtual(), leaf);
    if (r[1] && r[2]) {
        size_t copy = (size_t)n < r[2] ? (size_t)n : (size_t)r[2] - 1;
        memcpy(gp(r[1]), path, copy);
        ((char *)gp(r[1]))[copy] = 0;
    }
    r[0] = (ios_reg)n + 1;
}
/* The one user an iOS app knows: "mobile", whose home is the app's data container. */
static void fill_passwd(ios_reg *r)                /* (…, struct passwd *, char *buf, size_t len, struct passwd **) */
{
    ios_va pwd = r[1], buf = r[2], len = r[3], result = r[4];
    const char *home = ios_host_data_virtual();
    size_t need = 7 + 2 + 7 + strlen(home) + 1 + 8;
    if (!pwd || !buf || len < need) { r[0] = 34; return; }       /* ERANGE */
    char *at = gp(buf);
    ios_va name = buf, passwd = buf + 7, gecos = buf + 9, dir = buf + 16, shell = buf + 16 + strlen(home) + 1;
    memcpy(at, "mobile", 7); memcpy(at + 7, "*", 2); memcpy(at + 9, "mobile", 7);
    memcpy(at + 16, home, strlen(home) + 1);
    memcpy(at + 16 + strlen(home) + 1, "/bin/sh", 8);
    memset(gp(pwd), 0, 72);
    ios_wrp(pwd, name); ios_wrp(pwd + 8, passwd);
    ios_wr32(pwd + 16, 501); ios_wr32(pwd + 20, 501);
    ios_wrp(pwd + 40, gecos); ios_wrp(pwd + 48, dir); ios_wrp(pwd + 56, shell);
    if (result) ios_wrp(result, pwd);
    r[0] = 0;
}
static void h_getpwuid_r(ios_reg *r) { fill_passwd(r); }
static void h_getpwnam_r(ios_reg *r) { fill_passwd(r); }
static void h_getgrgid_r(ios_reg *r)               /* (gid, struct group *, buf, len, struct group **) */
{
    ios_va grp = r[1], buf = r[2], result = r[4];
    if (!grp || !buf || r[3] < 16) { r[0] = 34; return; }
    memcpy(gp(buf), "mobile", 7);
    memset((char *)gp(buf) + 8, 0, 8);
    memset(gp(grp), 0, 32);
    ios_wrp(grp, buf);
    ios_wr32(grp + 16, (uint32_t)r[0]);
    ios_wrp(grp + 24, buf + 8);                    /* an empty member list */
    if (result) ios_wrp(result, grp);
    r[0] = 0;
}
/* ---- libm and string helpers: AAPCS64 passes floating-point arguments in v registers ------------------------------ */
static void h64_sin(ios_reg *r) { ios_ret_double(r, sin(ios_arg_double(r, 0, 0))); }
static void h64_sinf(ios_reg *r) { ios_ret_float(r, sinf(ios_arg_float(r, 0, 0))); }
static void h64_cos(ios_reg *r) { ios_ret_double(r, cos(ios_arg_double(r, 0, 0))); }
static void h64_cosf(ios_reg *r) { ios_ret_float(r, cosf(ios_arg_float(r, 0, 0))); }
static void h64_tan(ios_reg *r) { ios_ret_double(r, tan(ios_arg_double(r, 0, 0))); }
static void h64_tanf(ios_reg *r) { ios_ret_float(r, tanf(ios_arg_float(r, 0, 0))); }
static void h64_asin(ios_reg *r) { ios_ret_double(r, asin(ios_arg_double(r, 0, 0))); }
static void h64_asinf(ios_reg *r) { ios_ret_float(r, asinf(ios_arg_float(r, 0, 0))); }
static void h64_acos(ios_reg *r) { ios_ret_double(r, acos(ios_arg_double(r, 0, 0))); }
static void h64_acosf(ios_reg *r) { ios_ret_float(r, acosf(ios_arg_float(r, 0, 0))); }
static void h64_atan(ios_reg *r) { ios_ret_double(r, atan(ios_arg_double(r, 0, 0))); }
static void h64_atanf(ios_reg *r) { ios_ret_float(r, atanf(ios_arg_float(r, 0, 0))); }
static void h64_sinh(ios_reg *r) { ios_ret_double(r, sinh(ios_arg_double(r, 0, 0))); }
static void h64_sinhf(ios_reg *r) { ios_ret_float(r, sinhf(ios_arg_float(r, 0, 0))); }
static void h64_cosh(ios_reg *r) { ios_ret_double(r, cosh(ios_arg_double(r, 0, 0))); }
static void h64_coshf(ios_reg *r) { ios_ret_float(r, coshf(ios_arg_float(r, 0, 0))); }
static void h64_tanh(ios_reg *r) { ios_ret_double(r, tanh(ios_arg_double(r, 0, 0))); }
static void h64_tanhf(ios_reg *r) { ios_ret_float(r, tanhf(ios_arg_float(r, 0, 0))); }
static void h64_asinh(ios_reg *r) { ios_ret_double(r, asinh(ios_arg_double(r, 0, 0))); }
static void h64_asinhf(ios_reg *r) { ios_ret_float(r, asinhf(ios_arg_float(r, 0, 0))); }
static void h64_acosh(ios_reg *r) { ios_ret_double(r, acosh(ios_arg_double(r, 0, 0))); }
static void h64_acoshf(ios_reg *r) { ios_ret_float(r, acoshf(ios_arg_float(r, 0, 0))); }
static void h64_atanh(ios_reg *r) { ios_ret_double(r, atanh(ios_arg_double(r, 0, 0))); }
static void h64_atanhf(ios_reg *r) { ios_ret_float(r, atanhf(ios_arg_float(r, 0, 0))); }
static void h64_exp(ios_reg *r) { ios_ret_double(r, exp(ios_arg_double(r, 0, 0))); }
static void h64_expf(ios_reg *r) { ios_ret_float(r, expf(ios_arg_float(r, 0, 0))); }
static void h64_exp2(ios_reg *r) { ios_ret_double(r, exp2(ios_arg_double(r, 0, 0))); }
static void h64_exp2f(ios_reg *r) { ios_ret_float(r, exp2f(ios_arg_float(r, 0, 0))); }
static void h64_log(ios_reg *r) { ios_ret_double(r, log(ios_arg_double(r, 0, 0))); }
static void h64_logf(ios_reg *r) { ios_ret_float(r, logf(ios_arg_float(r, 0, 0))); }
static void h64_log2(ios_reg *r) { ios_ret_double(r, log2(ios_arg_double(r, 0, 0))); }
static void h64_log2f(ios_reg *r) { ios_ret_float(r, log2f(ios_arg_float(r, 0, 0))); }
static void h64_log10(ios_reg *r) { ios_ret_double(r, log10(ios_arg_double(r, 0, 0))); }
static void h64_log10f(ios_reg *r) { ios_ret_float(r, log10f(ios_arg_float(r, 0, 0))); }
static void h64_sqrt(ios_reg *r) { ios_ret_double(r, sqrt(ios_arg_double(r, 0, 0))); }
static void h64_sqrtf(ios_reg *r) { ios_ret_float(r, sqrtf(ios_arg_float(r, 0, 0))); }
static void h64_fabs(ios_reg *r) { ios_ret_double(r, fabs(ios_arg_double(r, 0, 0))); }
static void h64_fabsf(ios_reg *r) { ios_ret_float(r, fabsf(ios_arg_float(r, 0, 0))); }
static void h64_floor(ios_reg *r) { ios_ret_double(r, floor(ios_arg_double(r, 0, 0))); }
static void h64_floorf(ios_reg *r) { ios_ret_float(r, floorf(ios_arg_float(r, 0, 0))); }
static void h64_ceil(ios_reg *r) { ios_ret_double(r, ceil(ios_arg_double(r, 0, 0))); }
static void h64_ceilf(ios_reg *r) { ios_ret_float(r, ceilf(ios_arg_float(r, 0, 0))); }
static void h64_round(ios_reg *r) { ios_ret_double(r, round(ios_arg_double(r, 0, 0))); }
static void h64_roundf(ios_reg *r) { ios_ret_float(r, roundf(ios_arg_float(r, 0, 0))); }
static void h64_trunc(ios_reg *r) { ios_ret_double(r, trunc(ios_arg_double(r, 0, 0))); }
static void h64_truncf(ios_reg *r) { ios_ret_float(r, truncf(ios_arg_float(r, 0, 0))); }
static void h64_cbrt(ios_reg *r) { ios_ret_double(r, cbrt(ios_arg_double(r, 0, 0))); }
static void h64_cbrtf(ios_reg *r) { ios_ret_float(r, cbrtf(ios_arg_float(r, 0, 0))); }
static void h64_expm1(ios_reg *r) { ios_ret_double(r, expm1(ios_arg_double(r, 0, 0))); }
static void h64_expm1f(ios_reg *r) { ios_ret_float(r, expm1f(ios_arg_float(r, 0, 0))); }
static void h64_log1p(ios_reg *r) { ios_ret_double(r, log1p(ios_arg_double(r, 0, 0))); }
static void h64_log1pf(ios_reg *r) { ios_ret_float(r, log1pf(ios_arg_float(r, 0, 0))); }
static void h64_pow(ios_reg *r) { ios_ret_double(r, pow(ios_arg_double(r, 0, 0), ios_arg_double(r, 1, 0))); }
static void h64_powf(ios_reg *r) { ios_ret_float(r, powf(ios_arg_float(r, 0, 0), ios_arg_float(r, 1, 0))); }
static void h64_atan2(ios_reg *r) { ios_ret_double(r, atan2(ios_arg_double(r, 0, 0), ios_arg_double(r, 1, 0))); }
static void h64_atan2f(ios_reg *r) { ios_ret_float(r, atan2f(ios_arg_float(r, 0, 0), ios_arg_float(r, 1, 0))); }
static void h64_fmod(ios_reg *r) { ios_ret_double(r, fmod(ios_arg_double(r, 0, 0), ios_arg_double(r, 1, 0))); }
static void h64_fmodf(ios_reg *r) { ios_ret_float(r, fmodf(ios_arg_float(r, 0, 0), ios_arg_float(r, 1, 0))); }
static void h64_hypot(ios_reg *r) { ios_ret_double(r, hypot(ios_arg_double(r, 0, 0), ios_arg_double(r, 1, 0))); }
static void h64_hypotf(ios_reg *r) { ios_ret_float(r, hypotf(ios_arg_float(r, 0, 0), ios_arg_float(r, 1, 0))); }
static void h64_fmin(ios_reg *r) { ios_ret_double(r, fmin(ios_arg_double(r, 0, 0), ios_arg_double(r, 1, 0))); }
static void h64_fminf(ios_reg *r) { ios_ret_float(r, fminf(ios_arg_float(r, 0, 0), ios_arg_float(r, 1, 0))); }
static void h64_fmax(ios_reg *r) { ios_ret_double(r, fmax(ios_arg_double(r, 0, 0), ios_arg_double(r, 1, 0))); }
static void h64_fmaxf(ios_reg *r) { ios_ret_float(r, fmaxf(ios_arg_float(r, 0, 0), ios_arg_float(r, 1, 0))); }
static void h64_copysign(ios_reg *r) { ios_ret_double(r, copysign(ios_arg_double(r, 0, 0), ios_arg_double(r, 1, 0))); }
static void h64_copysignf(ios_reg *r) { ios_ret_float(r, copysignf(ios_arg_float(r, 0, 0), ios_arg_float(r, 1, 0))); }
static void h64_modf(ios_reg *r)
{
    double whole, part = modf(ios_arg_double(r, 0, 0), &whole);
    memcpy(gp(r[0]), &whole, 8);
    ios_ret_double(r, part);
}
static void h64_modff(ios_reg *r)
{
    float whole, part = modff(ios_arg_float(r, 0, 0), &whole);
    memcpy(gp(r[0]), &whole, 4);
    ios_ret_float(r, part);
}
static void h64_ldexp(ios_reg *r) { ios_ret_double(r, ldexp(ios_arg_double(r, 0, 0), (int)r[0])); }
static void h64_ldexpf(ios_reg *r) { ios_ret_float(r, ldexpf(ios_arg_float(r, 0, 0), (int)r[0])); }
static void h64_frexp(ios_reg *r)
{
    int e;
    double m = frexp(ios_arg_double(r, 0, 0), &e);
    ios_wr32(r[0], (uint32_t)e);
    ios_ret_double(r, m);
}
static void h64_strtod(ios_reg *r)                 /* strtod(s, end) and its locale form strtod_l(s, end, loc) */
{
    char *end;
    double d = strtod(gp(r[0]), &end);
    if (r[1]) ios_wrp(r[1], r[0] + (ios_va)(end - (char *)gp(r[0])));
    ios_ret_double(r, d);
}
static void h64_strtof(ios_reg *r)
{
    char *end;
    float f = strtof(gp(r[0]), &end);
    if (r[1]) ios_wrp(r[1], r[0] + (ios_va)(end - (char *)gp(r[0])));
    ios_ret_float(r, f);
}
static void h64_atof(ios_reg *r) { ios_ret_double(r, atof(gp(r[0]))); }

static void h64_getcwd(ios_reg *r)
{
    const char *cwd = ios_host_data_virtual();
    if (!r[0] || strlen(cwd) + 1 > r[1]) { ios_host_set_errno(34); r[0] = 0; return; }
    memcpy(gp(r[0]), cwd, strlen(cwd) + 1);
}
static void h64_gethostname(ios_reg *r)
{
    if (strlen("iPhone") + 1 > r[1]) { r[0] = (ios_reg)-1; return; }
    memcpy(gp(r[0]), "iPhone", 7);
    r[0] = 0;
}
static void h64_realpath(ios_reg *r)
{
    const char *path = gp(r[0]);
    ios_va out = r[1] ? r[1] : ios_malloc(strlen(path) + 1);
    if (out) memcpy(gp(out), path, strlen(path) + 1);
    r[0] = out;
}
static void h64_malloc_size(ios_reg *r) { r[0] = r[0] ? ios_usable_size(r[0]) : 0; }
static void h64_malloc_good_size(ios_reg *r) { r[0] = (r[0] + 15) & ~(ios_reg)15; }
static void h64_posix_memalign(ios_reg *r)         /* blocks are 16-byte aligned; a larger alignment over-allocates */
{
    ios_va p = ios_malloc(r[2] + (r[1] > 16 ? r[1] : 0));
    if (!p) { r[0] = 12; return; }
    ios_wrp(r[0], r[1] > 16 ? (p + r[1] - 1) & ~(ios_va)(r[1] - 1) : p);
    r[0] = 0;
}
static void h64_aligned_alloc(ios_reg *r)
{
    ios_va p = ios_malloc(r[1] + (r[0] > 16 ? r[0] : 0));
    r[0] = p && r[0] > 16 ? (p + r[0] - 1) & ~(ios_va)(r[0] - 1) : p;
}
static void h64_strerror_r(ios_reg *r)             /* (errno, buf, len) */
{
    char text[128];
    snprintf(text, sizeof text, "%s", strerror((int)r[0]));
    if (r[2]) { snprintf(gp(r[1]), r[2], "%s", text); r[0] = 0; } else r[0] = 34;
}
static void h64_isatty(ios_reg *r) { r[0] = 0; }
static void h64_strcpy_chk(ios_reg *r) { strcpy(gp(r[0]), gp(r[1])); }
static void h64_strcat_chk(ios_reg *r) { strcat(gp(r[0]), gp(r[1])); }
static void h64_strncpy_chk(ios_reg *r) { strncpy(gp(r[0]), gp(r[1]), r[2]); }
static void h64_strlcpy_chk(ios_reg *r)
{
    size_t n = strlen(gp(r[1]));
    if (r[2]) { size_t c = n < r[2] - 1 ? n : r[2] - 1; memcpy(gp(r[0]), gp(r[1]), c); ((char *)gp(r[0]))[c] = 0; }
    r[0] = n;
}
static void h64_memset_s(ios_reg *r) { memset(gp(r[0]), (int)r[2], r[3]); r[0] = 0; }

/* ---- OSAtomic: guest threads are scheduled cooperatively, so a host handler is already atomic ---------------- */
static void h_cas32(ios_reg *r)                    /* (old, new, ptr) */
{
    uint32_t *p = gp(r[2]);
    r[0] = *p == (uint32_t)r[0] ? (*p = (uint32_t)r[1], 1) : 0;
}
static void h_cas64(ios_reg *r)
{
    uint64_t *p = gp(r[2]);
    r[0] = *p == r[0] ? (*p = r[1], 1) : 0;
}
static void h_add32(ios_reg *r) { uint32_t *p = gp(r[1]); *p += (uint32_t)r[0]; r[0] = *p; }
static void h_add64(ios_reg *r) { uint64_t *p = gp(r[1]); *p += r[0]; r[0] = *p; }
static void h_inc32(ios_reg *r) { uint32_t *p = gp(r[0]); r[0] = ++*p; }
static void h_dec32(ios_reg *r) { uint32_t *p = gp(r[0]); r[0] = --*p; }
static void h_inc64(ios_reg *r) { uint64_t *p = gp(r[0]); r[0] = ++*p; }
static void h_dec64(ios_reg *r) { uint64_t *p = gp(r[0]); r[0] = --*p; }
static void h_or32(ios_reg *r) { uint32_t *p = gp(r[1]); *p |= (uint32_t)r[0]; r[0] = *p; }
static void h_and32(ios_reg *r) { uint32_t *p = gp(r[1]); *p &= (uint32_t)r[0]; r[0] = *p; }
static void h_xor32(ios_reg *r) { uint32_t *p = gp(r[1]); *p ^= (uint32_t)r[0]; r[0] = *p; }
static void h_or32_orig(ios_reg *r) { uint32_t *p = gp(r[1]), o = *p; *p |= (uint32_t)r[0]; r[0] = o; }
static void h_and32_orig(ios_reg *r) { uint32_t *p = gp(r[1]), o = *p; *p &= (uint32_t)r[0]; r[0] = o; }
static void h_xor32_orig(ios_reg *r) { uint32_t *p = gp(r[1]), o = *p; *p ^= (uint32_t)r[0]; r[0] = o; }
static void h_test_and_set(ios_reg *r)             /* (bit, addr): bit 0 is the top bit of the first byte */
{
    uint8_t *p = (uint8_t *)gp(r[1]) + (r[0] >> 3), mask = (uint8_t)(0x80 >> (r[0] & 7));
    r[0] = (*p & mask) != 0;
    *p |= mask;
}
static void h_test_and_clear(ios_reg *r)
{
    uint8_t *p = (uint8_t *)gp(r[1]) + (r[0] >> 3), mask = (uint8_t)(0x80 >> (r[0] & 7));
    r[0] = (*p & mask) != 0;
    *p &= (uint8_t)~mask;
}
static void h_spin_lock(ios_reg *r)
{
    uint32_t *p = gp(r[0]);
    if (*p) { retry(); return; }
    *p = 1;
}
static void h_spin_trylock(ios_reg *r) { uint32_t *p = gp(r[0]); r[0] = !*p ? (*p = 1, 1) : 0; }
static void h_spin_unlock(ios_reg *r) { *(uint32_t *)gp(r[0]) = 0; }

static void h_vm_remap2(ios_reg *r);
extern uint32_t ios_vm_remap_host64(uint64_t *, uint64_t, uint64_t, uint32_t, uint64_t, uint32_t *, uint32_t *);
/* vm_remap(task, *target, size, mask, flags, src_task, src, copy, *cur_prot, *max_prot, inheritance) */
static void h_vm_remap(ios_reg *r) { if (getenv("LUNARIA_TRACE_VM")) fprintf(stderr, "[ios] vm_remap enter\n"); h_vm_remap2(r); }
static void h_vm_remap2(ios_reg *r)
{
    uint64_t target = ios_rdp(r[1]);
    uint32_t cur, max;
    uint32_t code = ios_vm_remap_host64(&target, r[2], r[3], (uint32_t)r[4], r[6], &cur, &max);
    if (!code) {
        ios_wrp(r[1], target);
        if (ios_arg(r, 8)) ios_wr32(ios_arg(r, 8), cur);
        if (ios_arg(r, 9)) ios_wr32(ios_arg(r, 9), max);
    }
    if (getenv("LUNARIA_TRACE_VM")) fprintf(stderr, "[ios] vm_remap -> %u target %#llx\n", code, (unsigned long long)target);
    if (getenv("LUNARIA_TRACE_VM")) {
        uint64_t lo, hi, at = 0xfbe000000; uint32_t prot;
        while (!arm_exec_a64_image_region(at, &lo, &hi, &prot) && lo < 0xfc0000000) { fprintf(stderr, "  map %#llx-%#llx prot %u\n", (unsigned long long)lo, (unsigned long long)hi, prot); at = hi; }
    }
    r[0] = code;
}

/* _NSGetEnviron() -> char ***: the app's environment is empty. */
static void h_NSGetEnviron(ios_reg *r)
{
    static ios_va cell;
    if (!cell) {
        cell = ios_calloc(16);
        ios_wrp(cell, cell + 8);                   /* environ -> a NULL-terminated empty vector */
    }
    r[0] = cell;
}

static ios_va slot_address_of(const char *name)
{
    const struct host_slot *slot = slot_find(symbol_key(name), 0);
    return slot ? slot->address : 0;
}
/* ---- std::ostream: output goes to the host's stdout/stderr ------------------------------------------------- */
static FILE *ostream_file(ios_va stream) { return stream == slot_address_of("__ZNSt3__14cerrE") ? stderr : stdout; }
/* The standard streams have no streambuf here, so a sentry reports a stream that is not good and the
 * inlined insertion code skips its output. */
static void h_sentry_ctor(ios_reg *r) { ios_wr32(r[0], 1); ios_wrp(r[0] + 8, r[1]); }
static void h_ostream_put(ios_reg *r) { fputc((int)(r[1] & 0xff), ostream_file(r[0])); }
static void h_ostream_flush(ios_reg *r) { fflush(ostream_file(r[0])); }
static void h_ostream_int(ios_reg *r) { fprintf(ostream_file(r[0]), "%d", (int)r[1]); }
static void h_ostream_uint(ios_reg *r) { fprintf(ostream_file(r[0]), "%u", (unsigned)r[1]); }
static void h_ostream_ulong(ios_reg *r) { fprintf(ostream_file(r[0]), "%llu", (unsigned long long)r[1]); }

/* A locale is one pointer; the only locale is "C", whose facets the host does not model. */
static void h_getloc(ios_reg *r)                /* locale is returned through x8: {shared_count *impl} */
{
    static ios_va impl;
    if (!impl) { impl = ios_calloc(32); ios_wr32(impl + 8, 0x40000000u); }   /* never reaches zero owners */
    if (r[8]) ios_wrp(r[8], impl);
    r[0] = r[8];
}

/* locale::use_facet: every facet is one object whose virtual calls return their first argument, which is what
 * ctype<char>::widen/narrow do for the C locale. */
static void h_use_facet(ios_reg *r)
{
    static ios_va facet;
    if (!facet) {
        ios_va code = guest64_map(16384, 7), vtable = ios_calloc(256);
        const uint32_t ident[2] = {0xaa0103e0u, 0xd65f03c0u};      /* mov x0, x1; ret */
        memcpy(gp(code), ident, sizeof ident);
        for (unsigned i = 0; i < 32; i++) ios_wrp(vtable + 8 * i, code);
        facet = ios_calloc(64);
        ios_wrp(facet, vtable);
    }
    r[0] = facet;
}

/* std::__call_once(flag, arg, fn): run fn(arg) the first time; a flag of ~0 means done. */
static void h_call_once(ios_reg *r)
{
    ios_va flag = r[0];
    if (ios_rdp(flag) == ~(ios_va)0) return;
    ios_call(r[2], r[1], 0, 0, 0, NULL, 0);
    ios_wrp(flag, ~(ios_va)0);
}

/* ---- dlopen: the app's own images are already loaded; a handle is only a token ------------------------------- */
extern int ios_dl_lookup64(const char *name, uint64_t *address);
static const char *dl_message;
static void h_dlopen(ios_reg *r)
{
    char host[1024];
    if (!r[0]) { r[0] = 1; return; }
    const char *path = gp(r[0]);
    if (ios_host_path(path, host, sizeof host) && !access(host, R_OK)) { r[0] = 2; return; }
    if (!strchr(path, '/')) { r[0] = 2; return; }       /* a system library: its symbols are the host's */
    dl_message = "image not found";
    r[0] = 0;
}
static void h_dlerror(ios_reg *r)
{
    static ios_va text;
    if (!dl_message) { r[0] = 0; return; }
    if (text) ios_free(text);
    text = ios_strdup(dl_message);
    dl_message = NULL;
    r[0] = text;
}
static void h_noop(ios_reg *r) { (void)r; }
static void h_return_zero(ios_reg *r) { r[0] = 0; }
static void h_return_true(ios_reg *r) { r[0] = 1; }

/* Thread-local variables (Mach-O __thread_vars): a descriptor is {thunk, key, offset}.  The thunk is bound to this
 * handler, which returns the calling thread's copy: each thread gets its own block per image, laid out like the
 * image's template (__thread_data initialised, __thread_bss zero) and addressed by the descriptor's offset. */
struct tls_image { uint64_t vars, vars_end, start, size; struct { uint64_t addr, size; } data[8]; unsigned ndata; };
static struct tls_image tls_images[64];
static unsigned tls_image_count;
static struct { unsigned image; ios_va tid; ios_va block; } tls_blocks[1024];
static unsigned tls_block_count;
static pthread_mutex_t tls_lock = PTHREAD_MUTEX_INITIALIZER;

void ios_tls_register(const uint8_t *header, uint64_t slide)
{
    struct tls_image t = {0};
    uint64_t lo = ~0ull, hi = 0;
    uint32_t ncmds = *(const uint32_t *)(header + 16);
    for (const uint8_t *c = header + 32; ncmds--; c += *(const uint32_t *)(c + 4)) {
        if (*(const uint32_t *)c != 0x19) continue;
        for (uint32_t j = 0; j < *(const uint32_t *)(c + 64); j++) {
            const uint8_t *sec = c + 72 + 80 * j;
            uint64_t addr = *(const uint64_t *)(sec + 32), size = *(const uint64_t *)(sec + 40);
            unsigned type = *(const uint32_t *)(sec + 64) & 255;
            if (type == 0x13) { t.vars = slide + addr; t.vars_end = slide + addr + size; }
            if (type != 0x11 && type != 0x12) continue;
            if (addr < lo) lo = addr;
            if (addr + size > hi) hi = addr + size;
            if (type == 0x11 && t.ndata < 8) { t.data[t.ndata].addr = slide + addr; t.data[t.ndata++].size = size; }
        }
    }
    if (!t.vars || lo == ~0ull || tls_image_count == 64) return;
    t.start = slide + lo;
    t.size = hi - lo;
    tls_images[tls_image_count++] = t;
}

static void h64_tlv_bootstrap(ios_reg *r)
{
    uint64_t desc = r[0];
    unsigned n;
    for (n = 0; n < tls_image_count; n++)
        if (desc >= tls_images[n].vars && desc < tls_images[n].vars_end) break;
    if (n == tls_image_count) { fprintf(stderr, "[ios] thread-local descriptor %#llx has no image\n", (unsigned long long)desc); r[0] = 0; return; }
    struct tls_image *t = &tls_images[n];
    ios_va tid = me();
    ios_va block = 0;
    pthread_mutex_lock(&tls_lock);
    for (unsigned i = 0; i < tls_block_count; i++)
        if (tls_blocks[i].image == n && tls_blocks[i].tid == tid) { block = tls_blocks[i].block; break; }
    if (!block && tls_block_count < 1024) {
        block = ios_calloc(t->size + 16);               /* guest memory: the thread's variables are read through guest pointers */
        for (unsigned i = 0; block && i < t->ndata; i++)
            memcpy((uint8_t *)gp(block) + (t->data[i].addr - t->start), (void *)t->data[i].addr, t->data[i].size);
        tls_blocks[tls_block_count].image = n;
        tls_blocks[tls_block_count].tid = tid;
        tls_blocks[tls_block_count++].block = block;
    }
    pthread_mutex_unlock(&tls_lock);
    r[0] = block ? block + *(uint64_t *)(desc + 16) : 0;
}

/* A thread-local destructor only releases memory; the block's owner thread keeps it until the process ends. */
static void h64_tlv_atexit(ios_reg *r) { (void)r; }

/* dispatch_data_t: an immutable byte range.  The object is {isa, pointer, size}; the bytes are copied in. */
static void h64_dispatch_data_create(ios_reg *r)        /* (buffer, size, queue, destructor) */
{
    ios_va data = ios_objc_new_object(ios_objc_class("OS_dispatch_data"), 16);
    ios_va bytes = r[1] ? ios_calloc(r[1]) : 0;
    if (!data || (r[1] && !bytes)) { r[0] = 0; return; }
    if (bytes) memcpy(gp(bytes), gp(r[0]), r[1]);
    ios_wrp(data + 8, bytes);
    ios_wrp(data + 16, r[1]);
    r[0] = data;
}
static void h64_dispatch_data_map(ios_reg *r)           /* (data, const void **buffer, size_t *size) */
{
    if (!r[0]) return;
    if (r[1]) ios_wrp(r[1], ios_rdp(r[0] + 8));
    if (r[2]) ios_wrp(r[2], ios_rdp(r[0] + 16));
}
static void h64_dispatch_data_map_ret(ios_reg *r) { ios_va data = r[0]; h64_dispatch_data_map(r); r[0] = data; }
static void h64_dispatch_data_size(ios_reg *r) { r[0] = r[0] ? ios_rdp(r[0] + 16) : 0; }
/* __availability_version_check(count, {platform, version}[]): the device runs iOS 15.0. */
static void h64_availability(ios_reg *r)
{
    const uint32_t *want = gp(r[1]);
    uint32_t ok = 1;
    for (uint32_t i = 0; i < (uint32_t)r[0]; i++)
        if (want[2 * i] == 2 && want[2 * i + 1] > 0x000f0000u) ok = 0;      /* platform 2 is iOS; versions are x.y.z packed */
    r[0] = ok;
}
static void h64_remove(ios_reg *r)                  /* remove(path): a file or an empty directory */
{
    int error = ios_remove_item(gp(r[0]));
    if (error) ios_host_set_errno(-error);
    r[0] = error ? (ios_va)-1 : 0;
}
/* ---- zlib for a 64-bit guest: its z_stream is the host's own layout, at the host's address ---- */
static void h64_inflateInit(ios_reg *r) { r[0] = (ios_va)(int)inflateInit_(gp(r[0]), ZLIB_VERSION, (int)sizeof(z_stream)); }
static void h64_inflateInit2(ios_reg *r) { r[0] = (ios_va)(int)inflateInit2_(gp(r[0]), (int)r[1], ZLIB_VERSION, (int)sizeof(z_stream)); }
static void h64_inflate(ios_reg *r) { r[0] = (ios_va)(int)inflate(gp(r[0]), (int)r[1]); }
static void h64_inflateEnd(ios_reg *r) { r[0] = (ios_va)(int)inflateEnd(gp(r[0])); }
static void h64_inflateReset(ios_reg *r) { r[0] = (ios_va)(int)inflateReset(gp(r[0])); }
static void h64_inflateSetDictionary(ios_reg *r) { r[0] = (ios_va)(int)inflateSetDictionary(gp(r[0]), gp(r[1]), (uInt)r[2]); }
static void h64_deflateInit(ios_reg *r) { r[0] = (ios_va)(int)deflateInit_(gp(r[0]), (int)r[1], ZLIB_VERSION, (int)sizeof(z_stream)); }
static void h64_deflateInit2(ios_reg *r) { r[0] = (ios_va)(int)deflateInit2_(gp(r[0]), (int)r[1], (int)r[2], (int)r[3], (int)r[4], (int)r[5], ZLIB_VERSION, (int)sizeof(z_stream)); }
static void h64_deflate(ios_reg *r) { r[0] = (ios_va)(int)deflate(gp(r[0]), (int)r[1]); }
static void h64_deflateEnd(ios_reg *r) { r[0] = (ios_va)(int)deflateEnd(gp(r[0])); }
static void h64_deflateReset(ios_reg *r) { r[0] = (ios_va)(int)deflateReset(gp(r[0])); }
static void h64_deflateSetDictionary(ios_reg *r) { r[0] = (ios_va)(int)deflateSetDictionary(gp(r[0]), gp(r[1]), (uInt)r[2]); }
static void h64_deflateParams(ios_reg *r) { r[0] = (ios_va)(int)deflateParams(gp(r[0]), (int)r[1], (int)r[2]); }
static void h64_deflateBound(ios_reg *r) { r[0] = deflateBound(gp(r[0]), r[1]); }
static void h64_crc32(ios_reg *r) { r[0] = crc32((uLong)r[0], r[1] ? gp(r[1]) : NULL, (uInt)r[2]); }
static void h64_adler32(ios_reg *r) { r[0] = adler32((uLong)r[0], r[1] ? gp(r[1]) : NULL, (uInt)r[2]); }


/* ---- name resolution: Darwin's addrinfo and sockaddr layouts over the host's resolver --------------------------- */

/* struct addrinfo of Darwin (64-bit): flags, family, socktype, protocol, addrlen (ints), canonname, addr, next. */
#define AI_FLAGS 0
#define AI_FAMILY 4
#define AI_SOCKTYPE 8
#define AI_PROTOCOL 12
#define AI_ADDRLEN 16
#define AI_CANONNAME_AT 24
#define AI_ADDR_AT 32
#define AI_NEXT_AT 40
#define AI_SIZE 48
#define DARWIN_AF_INET6 30

static int ai_flags_to_host(int flags)
{
    static const struct { int darwin, host; } map[] = {
        { 0x1, AI_PASSIVE }, { 0x2, AI_CANONNAME }, { 0x4, AI_NUMERICHOST }, { 0x1000, AI_NUMERICSERV },
        { 0x400, AI_ADDRCONFIG }, { 0x800, AI_V4MAPPED }, { 0x100, AI_ALL },
    };
    int host = 0;
    for (unsigned i = 0; i < sizeof map / sizeof *map; i++) if (flags & map[i].darwin) host |= map[i].host;
    return host;
}
static int ai_family_to_host(int family) { return family == DARWIN_AF_INET6 ? AF_INET6 : family; }
static int ai_error_to_darwin(int error)
{
    switch (error) {
    case 0: return 0;
    case EAI_AGAIN: return 2;
    case EAI_BADFLAGS: return 3;
    case EAI_FAIL: return 4;
    case EAI_FAMILY: return 5;
    case EAI_MEMORY: return 6;
    case EAI_NONAME: return 8;
    case EAI_SERVICE: return 9;
    case EAI_SOCKTYPE: return 10;
    case EAI_OVERFLOW: return 14;
    default: return 11;                                          /* EAI_SYSTEM */
    }
}
/* A sockaddr of Darwin: a length byte, then the family byte. */
static ios_va guest_sockaddr(const struct sockaddr *host, unsigned *length)
{
    uint8_t bytes[28] = {0};
    if (host->sa_family == AF_INET) {
        const struct sockaddr_in *in = (const struct sockaddr_in *)host;
        bytes[0] = 16; bytes[1] = AF_INET;
        memcpy(bytes + 2, &in->sin_port, 2);
        memcpy(bytes + 4, &in->sin_addr, 4);
        *length = 16;
    } else if (host->sa_family == AF_INET6) {
        const struct sockaddr_in6 *in6 = (const struct sockaddr_in6 *)host;
        bytes[0] = 28; bytes[1] = DARWIN_AF_INET6;
        memcpy(bytes + 2, &in6->sin6_port, 2);
        memcpy(bytes + 4, &in6->sin6_flowinfo, 4);
        memcpy(bytes + 8, &in6->sin6_addr, 16);
        memcpy(bytes + 24, &in6->sin6_scope_id, 4);
        *length = 28;
    } else return 0;
    ios_va at = ios_calloc(*length);
    if (at) memcpy(ios_gp(at), bytes, *length);
    return at;
}
/* getaddrinfo(node, service, hints, res) */
static void h_getaddrinfo(ios_reg *r)
{
    struct addrinfo hints, *found = NULL;
    memset(&hints, 0, sizeof hints);
    if (r[2]) {
        hints.ai_flags = ai_flags_to_host((int)ios_rd32(r[2] + AI_FLAGS));
        hints.ai_family = ai_family_to_host((int)ios_rd32(r[2] + AI_FAMILY));
        hints.ai_socktype = (int)ios_rd32(r[2] + AI_SOCKTYPE);
        hints.ai_protocol = (int)ios_rd32(r[2] + AI_PROTOCOL);
    }
    int error = getaddrinfo(r[0] ? (const char *)ios_gp(r[0]) : NULL, r[1] ? (const char *)ios_gp(r[1]) : NULL, &hints, &found);
    if (error) { r[0] = (ios_reg)ai_error_to_darwin(error); return; }
    ios_va first = 0, *tail = &first;
    for (const struct addrinfo *a = found; a; a = a->ai_next) {
        unsigned length;
        ios_va addr = guest_sockaddr(a->ai_addr, &length);
        if (!addr) continue;
        ios_va node = ios_calloc(AI_SIZE);
        if (!node) break;
        ios_wr32(node + AI_FLAGS, 0);
        ios_wr32(node + AI_FAMILY, a->ai_family == AF_INET6 ? DARWIN_AF_INET6 : a->ai_family);
        ios_wr32(node + AI_SOCKTYPE, a->ai_socktype);
        ios_wr32(node + AI_PROTOCOL, a->ai_protocol);
        ios_wr32(node + AI_ADDRLEN, length);
        ios_wrp(node + AI_CANONNAME_AT, a->ai_canonname ? ios_strdup(a->ai_canonname) : 0);
        ios_wrp(node + AI_ADDR_AT, addr);
        *tail = node;
        tail = (ios_va *)ios_gp(node + AI_NEXT_AT);
    }
    freeaddrinfo(found);
    ios_wrp(r[3], first);
    r[0] = first ? 0 : 8;                                         /* EAI_NONAME */
}
static void h_freeaddrinfo(ios_reg *r)
{
    for (ios_va node = r[0], next; node; node = next) {
        next = ios_rdp(node + AI_NEXT_AT);
        ios_free(ios_rdp(node + AI_CANONNAME_AT));
        ios_free(ios_rdp(node + AI_ADDR_AT));
        ios_free(node);
    }
}
static void h_gai_strerror(ios_reg *r)
{
    static const char *const text[] = { "Success", "", "Temporary failure in name resolution", "Invalid value for ai_flags",
        "Non-recoverable failure in name resolution", "ai_family not supported", "Memory allocation failure",
        "No address associated with nodename", "nodename nor servname provided, or not known", "Servname not supported for ai_socktype",
        "ai_socktype not supported", "System error returned in errno", "Invalid value for hints", "Resolved protocol is unknown", "Argument buffer overflow" };
    int e = (int)r[0];
    r[0] = ios_strdup(e >= 0 && e < (int)(sizeof text / sizeof *text) ? text[e] : "Unknown error");
}

static const struct host_symbol table64[] = {
    { "_inflateInit_", h64_inflateInit }, { "_inflateInit2_", h64_inflateInit2 }, { "_inflate", h64_inflate }, { "_inflateEnd", h64_inflateEnd }, { "_inflateReset", h64_inflateReset }, { "_inflateSetDictionary", h64_inflateSetDictionary },
    { "_deflateInit_", h64_deflateInit }, { "_deflateInit2_", h64_deflateInit2 }, { "_deflate", h64_deflate }, { "_deflateEnd", h64_deflateEnd }, { "_deflateReset", h64_deflateReset }, { "_deflateSetDictionary", h64_deflateSetDictionary }, { "_deflateParams", h64_deflateParams }, { "_deflateBound", h64_deflateBound },
    { "_remove", h64_remove }, { "_CACurrentMediaTime", h64_media_time }, { "_statvfs", h64_statvfs }, { "__tlv_bootstrap", h64_tlv_bootstrap }, { "__tlv_atexit", h64_tlv_atexit }, { "_dispatch_data_create", h64_dispatch_data_create },
    { "_dispatch_data_create_map", h64_dispatch_data_map_ret }, { "_dispatch_data_get_size", h64_dispatch_data_size }, { "__availability_version_check", h64_availability }, { "_crc32", h64_crc32 }, { "_adler32", h64_adler32 },
    { "_pthread_mach_thread_np", h_pthread_mach_thread_np }, { "_pthread_from_mach_thread_np", h_pthread_from_mach_thread_np },
    { "_mach_task_self", h_mach_task_self }, { "_getaddrinfo", h_getaddrinfo }, { "_freeaddrinfo", h_freeaddrinfo }, { "_gai_strerror", h_gai_strerror },
    { "_pthread_condattr_init", h_return_zero }, { "_pthread_condattr_destroy", h_return_zero },
    { "_pthread_key_delete", h_return_zero }, { "_pthread_attr_setstack", h_return_zero },
    { "_pthread_getname_np", h_pthread_getname_np }, { "_pthread_kill", h_pthread_kill },
    { "_pthread_get_stackaddr_np", h_pthread_get_stackaddr_np }, { "_pthread_get_stacksize_np", h_pthread_get_stacksize_np },
    { "_pthread_rwlock_init", h_rwlock_init }, { "_pthread_rwlock_destroy", h_return_zero },
    { "_pthread_rwlock_rdlock", h_rwlock_rdlock }, { "_pthread_rwlock_wrlock", h_rwlock_wrlock },
    { "_pthread_rwlock_tryrdlock", h_rwlock_tryrdlock }, { "_pthread_rwlock_trywrlock", h_rwlock_trywrlock },
    { "_pthread_rwlock_unlock", h_rwlock_unlock },
    { "_sin", h64_sin }, { "_sinf", h64_sinf }, { "_cos", h64_cos }, { "_cosf", h64_cosf }, { "_tan", h64_tan }, { "_tanf", h64_tanf }, { "_asin", h64_asin }, { "_asinf", h64_asinf }, { "_acos", h64_acos }, { "_acosf", h64_acosf }, { "_atan", h64_atan }, { "_atanf", h64_atanf }, { "_sinh", h64_sinh }, { "_sinhf", h64_sinhf }, { "_cosh", h64_cosh }, { "_coshf", h64_coshf }, { "_tanh", h64_tanh }, { "_tanhf", h64_tanhf }, { "_asinh", h64_asinh }, { "_asinhf", h64_asinhf }, { "_acosh", h64_acosh }, { "_acoshf", h64_acoshf }, { "_atanh", h64_atanh }, { "_atanhf", h64_atanhf }, { "_exp", h64_exp }, { "_expf", h64_expf }, { "_exp2", h64_exp2 }, { "_exp2f", h64_exp2f }, { "_log", h64_log }, { "_logf", h64_logf }, { "_log2", h64_log2 }, { "_log2f", h64_log2f }, { "_log10", h64_log10 }, { "_log10f", h64_log10f }, { "_sqrt", h64_sqrt }, { "_sqrtf", h64_sqrtf }, { "_fabs", h64_fabs }, { "_fabsf", h64_fabsf }, { "_floor", h64_floor }, { "_floorf", h64_floorf }, { "_ceil", h64_ceil }, { "_ceilf", h64_ceilf }, { "_round", h64_round }, { "_roundf", h64_roundf }, { "_trunc", h64_trunc }, { "_truncf", h64_truncf }, { "_cbrt", h64_cbrt }, { "_cbrtf", h64_cbrtf }, { "_expm1", h64_expm1 }, { "_expm1f", h64_expm1f }, { "_log1p", h64_log1p }, { "_log1pf", h64_log1pf }, { "_pow", h64_pow }, { "_powf", h64_powf }, { "_atan2", h64_atan2 }, { "_atan2f", h64_atan2f }, { "_fmod", h64_fmod }, { "_fmodf", h64_fmodf }, { "_hypot", h64_hypot }, { "_hypotf", h64_hypotf }, { "_fmin", h64_fmin }, { "_fminf", h64_fminf }, { "_fmax", h64_fmax }, { "_fmaxf", h64_fmaxf }, { "_copysign", h64_copysign }, { "_copysignf", h64_copysignf }, { "_modf", h64_modf }, { "_modff", h64_modff }, { "_ldexp", h64_ldexp }, { "_ldexpf", h64_ldexpf }, { "_frexp", h64_frexp }, { "_strtod", h64_strtod }, { "_strtod_l", h64_strtod }, { "_strtof", h64_strtof }, { "_strtof_l", h64_strtof }, { "_atof", h64_atof }, { "_getcwd", h64_getcwd }, { "_gethostname", h64_gethostname }, { "_realpath", h64_realpath }, { "_realpath$DARWIN_EXTSN", h64_realpath }, { "_malloc_size", h64_malloc_size }, { "_malloc_good_size", h64_malloc_good_size }, { "_posix_memalign", h64_posix_memalign }, { "_aligned_alloc", h64_aligned_alloc }, { "_strerror_r", h64_strerror_r }, { "_isatty", h64_isatty }, { "___strcpy_chk", h64_strcpy_chk }, { "___strcat_chk", h64_strcat_chk }, { "___strncpy_chk", h64_strncpy_chk }, { "___strlcpy_chk", h64_strlcpy_chk }, { "_memset_s", h64_memset_s },
    { "_OSAtomicCompareAndSwapInt", h_cas32 }, { "_OSAtomicCompareAndSwapIntBarrier", h_cas32 }, { "_OSAtomicCompareAndSwap32", h_cas32 }, { "_OSAtomicCompareAndSwap32Barrier", h_cas32 }, { "_OSAtomicCompareAndSwapLong", h_cas64 }, { "_OSAtomicCompareAndSwapLongBarrier", h_cas64 }, { "_OSAtomicCompareAndSwapPtr", h_cas64 }, { "_OSAtomicCompareAndSwapPtrBarrier", h_cas64 }, { "_OSAtomicCompareAndSwap64", h_cas64 }, { "_OSAtomicCompareAndSwap64Barrier", h_cas64 }, { "_OSAtomicAdd32", h_add32 }, { "_OSAtomicAdd32Barrier", h_add32 }, { "_OSAtomicAdd64", h_add64 }, { "_OSAtomicAdd64Barrier", h_add64 }, { "_OSAtomicIncrement32", h_inc32 }, { "_OSAtomicIncrement32Barrier", h_inc32 }, { "_OSAtomicDecrement32", h_dec32 }, { "_OSAtomicDecrement32Barrier", h_dec32 }, { "_OSAtomicIncrement64", h_inc64 }, { "_OSAtomicIncrement64Barrier", h_inc64 }, { "_OSAtomicDecrement64", h_dec64 }, { "_OSAtomicDecrement64Barrier", h_dec64 }, { "_OSAtomicOr32", h_or32 }, { "_OSAtomicOr32Barrier", h_or32 }, { "_OSAtomicAnd32", h_and32 }, { "_OSAtomicAnd32Barrier", h_and32 }, { "_OSAtomicXor32", h_xor32 }, { "_OSAtomicXor32Barrier", h_xor32 }, { "_OSAtomicOr32Orig", h_or32_orig }, { "_OSAtomicOr32OrigBarrier", h_or32_orig }, { "_OSAtomicAnd32Orig", h_and32_orig }, { "_OSAtomicAnd32OrigBarrier", h_and32_orig }, { "_OSAtomicXor32Orig", h_xor32_orig }, { "_OSAtomicXor32OrigBarrier", h_xor32_orig }, { "_OSAtomicTestAndSet", h_test_and_set }, { "_OSAtomicTestAndSetBarrier", h_test_and_set }, { "_OSAtomicTestAndClear", h_test_and_clear }, { "_OSAtomicTestAndClearBarrier", h_test_and_clear }, { "_OSSpinLockLock", h_spin_lock }, { "_OSSpinLockTry", h_spin_trylock }, { "_OSSpinLockUnlock", h_spin_unlock }, { "_OSMemoryBarrier", h_noop },
    { "_vm_remap", h_vm_remap }, { "_mach_vm_remap", h_vm_remap }, { "__NSGetEnviron", h_NSGetEnviron }, { "__ZNSt3__111__call_onceERVmPvPFvS2_E", h_call_once }, { "__ZNKSt3__16locale9use_facetERNS0_2idE", h_use_facet }, { "__ZNKSt3__18ios_base6getlocEv", h_getloc }, { "__ZNSt3__113basic_ostreamIcNS_11char_traitsIcEEE6sentryC1ERS3_", h_sentry_ctor }, { "__ZNSt3__113basic_ostreamIcNS_11char_traitsIcEEE6sentryD1Ev", h_noop }, { "__ZNSt3__113basic_ostreamIcNS_11char_traitsIcEEE3putEc", h_ostream_put }, { "__ZNSt3__113basic_ostreamIcNS_11char_traitsIcEEE5flushEv", h_ostream_flush }, { "__ZNSt3__113basic_ostreamIcNS_11char_traitsIcEEElsEi", h_ostream_int }, { "__ZNSt3__113basic_ostreamIcNS_11char_traitsIcEEElsEj", h_ostream_uint }, { "__ZNSt3__113basic_ostreamIcNS_11char_traitsIcEEElsEm", h_ostream_ulong }, { "__ZNSt3__18ios_base4initEPv", h_noop }, { "__ZNSt3__18ios_base5clearEj", h_noop }, { "__ZNSt3__15mutexD1Ev", h_noop }, { "__ZNSt3__16localeC1Ev", h_noop }, { "__ZNSt3__15mutex4lockEv", h_mutex_lock }, { "__ZNSt3__15mutex6unlockEv", h_mutex_unlock }, { "__ZNSt3__15mutex8try_lockEv", h_mutex_trylock }, { "_dlopen", h_dlopen }, { "_dlsym", h_dlsym }, { "_dlerror", h_dlerror }, { "_dlclose", h_return_zero }, { "_MTLCreateSystemDefaultDevice", h_return_zero }, { "_confstr", h_confstr }, { "_getpwuid_r", h_getpwuid_r }, { "_getpwnam_r", h_getpwnam_r }, { "_getgrgid_r", h_getgrgid_r }, { "_getgrnam_r", h_getgrgid_r }, { "_mach_vm_region", h_mach_vm_region }, { "_setlocale", h_setlocale }, { "_getpid", h_getpid }, { "_getpagesize", h_getpagesize }, { "_exit", h_exit }, { "_clock_gettime", h_clock_gettime },
    { "_sysconf", h_sysconf },
    { "_os_unfair_lock_lock", h_unfair_lock }, { "_os_unfair_lock_trylock", h_unfair_trylock },
    { "_os_unfair_lock_unlock", h_unfair_unlock },
    { "_os_release", h_noop }, { "_voucher_adopt", h_return_zero }, { "___chkstk_darwin", h_noop },
    { "_os_log_create", h_return_true }, { "_os_log_type_enabled", h_return_zero }, { "__os_log_impl", h_noop },
    { "_os_trace_debug_enabled", h_return_zero }, { "_os_trace_info_enabled", h_return_zero },
};

void ios_host64_init(void)
{
    static int done;
    if (done) return;
    done = 1;
    const char *names[sizeof table64 / sizeof *table64];
    host_fn fns[sizeof table64 / sizeof *table64];
    for (size_t i = 0; i < sizeof table64 / sizeof *table64; i++) { names[i] = table64[i].name; fns[i] = table64[i].fn; }
    ios_host_add_functions(names, fns, sizeof table64 / sizeof *table64);
}

static const struct host_symbol table[] = {
    H(malloc), H(calloc), H(free), H(realloc),
    { "__Znwm", h_new }, { "__Znam", h_new }, { "__ZdlPv", h_delete }, { "__ZdaPv", h_delete }, { "__ZdlPvm", h_delete }, { "__ZdaPvm", h_delete }, { "__ZnwmRKSt9nothrow_t", h_new }, { "__ZnamRKSt9nothrow_t", h_new },
    { "__ZdlPvRKSt9nothrow_t", h_delete }, { "__ZdaPvRKSt9nothrow_t", h_delete },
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
    H(snprintf), H(sprintf), { "___snprintf_chk", h_snprintf_chk }, { "_snprintf_l", h_snprintf_l }, { "___sprintf_chk", h_sprintf_chk },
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
    { "__Block_object_assign", h_block_assign }, { "__Block_copy", h_block_copy }, { "__Block_release", h_block_release }, { "_objc_retainBlock", h_block_copy }, { "__Block_object_dispose", h_block_dispose },
    { "_dispatch_queue_create", h_queue_create }, { "_dispatch_set_context", h_queue_context },
    { "_dispatch_set_finalizer_f", h_queue_finalizer }, { "_dispatch_release", h_dispatch_release },
    { "_dispatch_sync", h_dispatch_sync }, { "_dispatch_time", h_dispatch_time }, { "_dispatch_after", h_dispatch_after },
    { "_dispatch_async", h_dispatch_async }, { "_dispatch_group_create", h_group_create }, { "_dispatch_group_enter", h_group_enter }, { "_dispatch_group_leave", h_group_leave }, { "_dispatch_group_wait", h_group_wait }, { "_dispatch_group_async", h_group_async }, { "_dispatch_set_target_queue", h_noop }, { "_dispatch_resume", h_source_resume }, { "_dispatch_suspend", h_noop }, { "_dispatch_source_create", h_source_create }, { "_dispatch_source_set_event_handler", h_source_handler }, { "_dispatch_source_set_timer", h_source_timer }, { "_dispatch_source_cancel", h_source_cancel }, { "_dispatch_get_global_queue", h_dispatch_queue },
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

/* Build once in reverse so the first table entry wins on duplicate names. */
enum { BUILTIN_COUNT = sizeof table / sizeof *table, BUILTIN_BUCKETS = 512 };
_Static_assert(BUILTIN_COUNT <= UINT16_MAX, "builtin links store index + 1");
static uint16_t builtin_heads[BUILTIN_BUCKETS], builtin_next[BUILTIN_COUNT];

static void index_builtins(void)
{
    for (unsigned i = BUILTIN_COUNT; i; --i) {
        uint16_t *head = &builtin_heads[symbol_bucket(table[i - 1].name) & (BUILTIN_BUCKETS - 1)];
        builtin_next[i - 1] = *head;
        *head = i;
    }
}

static const struct host_symbol *builtin_find(struct symbol_key key)
{
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, index_builtins);
    for (unsigned i = builtin_heads[key.bucket & (BUILTIN_BUCKETS - 1)]; i; i = builtin_next[i - 1])
        if (!strcmp(table[i - 1].name, key.name)) return &table[i - 1];
    return NULL;
}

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
        "_NSFile", "_UIWindowSceneSessionRole", "_NSHTTPCookie", "_AVAudioSessionCategory", "_UTTypeText", "_UTTypeData", "_UTTypeImage", "_UTTypeContent", "_UTTypeSourceCode", "__DefaultRuneLocale", "_CGRectZero", "_CGPointZero", "_CGSizeZero", "_NSFoundationVersionNumber",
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
struct extra_symbol {
    const char *name;
    host_fn fn;
    uint32_t next, registration_index;
};
static struct extra_symbol *extra;
static size_t extra_count, extra_cap;
static uint32_t extra_heads[SYMBOL_BUCKETS];

void ios_host_add_functions(const char *const *names, const void *fns, size_t count)
{
    const host_fn *f = fns;
    if (count > UINT32_MAX - extra_count || count > SIZE_MAX / sizeof *extra - extra_count) return;
    if (extra_count + count > extra_cap) {
        size_t cap = extra_count + count;
        if (cap < extra_cap + extra_cap / 2) cap = extra_cap + extra_cap / 2;
        if (cap > SIZE_MAX / sizeof *extra) return;
        struct extra_symbol *grown = realloc(extra, cap * sizeof *extra);
        if (!grown) return;
        extra = grown;
        extra_cap = cap;
    }
    for (size_t i = 0; i < count; ++i) {
        uint32_t *head = &extra_heads[symbol_bucket(names[i])];
        extra[extra_count] = (struct extra_symbol){names[i], f[i], *head, (uint32_t)i};
        *head = ++extra_count;
    }
}

/* ARM64 overrides use the last registration. ARMv7 keeps the first. */
static const struct extra_symbol *extra_find(struct symbol_key key, int latest)
{
    const struct extra_symbol *found = NULL;
    for (uint32_t link = extra_heads[key.bucket]; link; link = extra[link - 1].next) {
        const struct extra_symbol *entry = &extra[link - 1];
        if (strcmp(entry->name, key.name)) continue;
        if (!found || entry->fn) found = entry;
        if (latest) break;
    }
    return found;
}

/* dlsym: only symbols this host really implements resolve; the rest are absent, as an optional API would be. */
static int has_handler(const char *name)
{
    struct symbol_key key = symbol_key(name);
    if (builtin_find(key) || extra_find(key, 1)) return 1;
    return ios_objc_function(name) != NULL || !strncmp(name, "_gl", 3);
}
static void dump_slots(void)
{
    for (unsigned i = 0; i < slot_count; i++) {
        const struct host_slot *slot = &slots[i];
        const char *label = slot->kind == SLOT_NATIVE ? " (native)" :
                            slot->kind == SLOT_DATA ? " (data)" :
                            slot->kind == SLOT_HANDLER && !slot->fn ? " (missing)" : "";
        fprintf(stderr, "[slot] %#llx %s%s\n", (unsigned long long)slot->address, slot->name, label);
    }
}

/* Where a slot's code or data lives: the 32-bit arena's fixed stub and data areas, or, for a 64-bit guest,
 * 16-byte trap stubs in an executable chunk and data cells on the guest heap. */
#define IOS_HOST_SVC64 0x7fe1u
static ios_va stub_chunk, stub_chunk_next, stub_chunk_end;

static ios_va slot_stub32(unsigned n, ios_va native)
{
    ios_va at = STUB_BASE + 8 * n;
    ios_wr32(at, 0xef000000u | (native ? native : IOS_HOST_SVC + n)); /* svc */
    ios_wr32(at + 4, native ? 0xe12fff1eu : 0xe12fff1cu);            /* bx lr / bx ip */
    return at;
}

static ios_va slot_stub(unsigned n)
{
    if (!ios_guest64) return slot_stub32(n, 0);
    if (stub_chunk_next == stub_chunk_end) {
        stub_chunk = guest64_map(1u << 16, 7);
        if (!stub_chunk) return 0;
        stub_chunk_next = stub_chunk;
        stub_chunk_end = stub_chunk + (1u << 16);
    }
    ios_va at = stub_chunk_next;
    stub_chunk_next += 16;
    uint32_t code[4] = {0xd2800011u | ((n & 0xffffu) << 5),                     /* movz x17, #n */
                        0xd2800010u | (IOS_HOST_SVC64 << 5),                   /* movz x16, #svc */
                        0xd4001001u,                                            /* svc #0x80 */
                        0xd61f0200u};                                           /* br x16: the handler leaves its jump target there */
    memcpy(ios_gp(at), code, sizeof code);
    return at;
}

static ios_va slot_data(ios_va size)
{
    if (ios_guest64) return ios_calloc(size);
    ios_va at = data_top;
    data_top += size;
    return data_top > DATA_BASE + DATA_SIZE ? 0 : at;
}

/* A 64-bit guest shares this process's address space, so a C library function that takes only integers and
 * pointers can serve an import directly from the host's own library. */
static void *passthrough_symbol(const char *name)
{
    static const char *const prefixes[] = {"_archive_", "_sqlite3_", "_deflate", "_inflate", "_crc32", "_adler32",
                                           "_compress", "_uncompress", "_zlib"};
    static const char *const libraries[] = {"libarchive.so.13", "libsqlite3.so.0", "libz.so.1"};
    static void *handles[3];
    static int opened;
    if (!ios_guest64 || !name[0]) return NULL;
    /* Darwin's locale-taking forms: the locale is the last argument, which the host function never reads. */
    static const struct { const char *name, *host; } aliases[] = {
        {"_mbtowc_l", "mbtowc"}, {"_mbrtowc_l", "mbrtowc"}, {"_wcrtomb_l", "wcrtomb"}, {"_mbsnrtowcs_l", "mbsnrtowcs"},
        {"_wcsnrtombs_l", "wcsnrtombs"}, {"_mbrlen_l", "mbrlen"}, {"_mbsrtowcs_l", "mbsrtowcs"},
        {"_strtoll_l", "strtoll"}, {"_strtoull_l", "strtoull"}, {"_wmemchr", "wmemchr"}, {"_wcslen", "wcslen"},
        {"_strnlen", "strnlen"}, {"_strtoul", "strtoul"}, {"_isdigit", "isdigit"},
    };
    for (unsigned i = 0; i < sizeof aliases / sizeof *aliases; i++)
        if (!strcmp(name, aliases[i].name)) return dlsym(RTLD_DEFAULT, aliases[i].host);
    int match = 0;
    for (unsigned i = 0; i < sizeof prefixes / sizeof *prefixes; i++)
        if (!strncmp(name, prefixes[i], strlen(prefixes[i]))) match = 1;
    if (!match) return NULL;
    if (!opened) {
        opened = 1;
        for (unsigned i = 0; i < 3; i++) handles[i] = dlopen(libraries[i], RTLD_NOW | RTLD_LOCAL);
    }
    for (unsigned i = 0; i < 3; i++) {
        void *fn = handles[i] ? dlsym(handles[i], name+1) : NULL;
        if (fn) return fn;
    }
    return NULL;
}

/* ---- Darwin system calls and Mach traps ---------------------------------------------------------------------
 * A libsystem_kernel function is a stub that traps into the kernel emulation with the call number in x16 and
 * returns, or, when the carry flag reports an error, stores errno and returns -1. The 64-bit guest's kernel
 * emulation lives in ios_macho.c; these stubs are all that sits between a guest call and it. */
static const struct { const char *name; int number; } kernel_calls[] = {
    {"_read",3},{"_write",4},{"_open",5},{"_close",6},{"_link",9},{"_unlink",10},{"_chdir",12},{"_fchdir",13},
    {"_mknod",14},{"_chmod",15},{"_chown",16},{"_getuid",24},{"_geteuid",25},{"_recvmsg",27},{"_sendmsg",28},
    {"_recvfrom",29},{"_accept",30},{"_getpeername",31},{"_getsockname",32},{"_access",33},{"_kill",37},
    {"_getppid",39},{"_dup",41},{"_getegid",43},{"_getgid",47},{"_ioctl",54},{"_symlink",57},{"_readlink",58},
    {"_umask",60},{"_msync",65},{"_munmap",73},{"_mprotect",74},{"_madvise",75},{"_mincore",78},{"_dup2",90},
    {"_fcntl",92},{"_select",93},{"_fsync",95},{"_socket",97},{"_connect",98},{"_bind",104},{"_setsockopt",105},
    {"_listen",106},{"_getrusage",117},{"_getsockopt",118},{"_readv",120},{"_writev",121},{"_fchown",123},
    {"_fchmod",124},{"_rename",128},{"_sendto",133},{"_shutdown",134},{"_socketpair",135},{"_mkdir",136},
    {"_rmdir",137},{"_utimes",138},{"_futimes",139},{"_pread",153},{"_pwrite",154},{"_statfs",345},{"_fstatfs",346},
    {"_getrlimit",194},{"_setrlimit",195},{"_mmap",197},{"_lseek",199},{"_truncate",200},{"_ftruncate",201},
    {"_open_dprotected_np",216},{"_poll",230},{"_fgetxattr",235},{"_setxattr",236},{"_fsetxattr",237},
    {"_fremovexattr",239},{"_flistxattr",241},{"_posix_spawn",244},{"_sem_open",268},{"_sem_close",269},
    {"_sem_unlink",270},{"_sem_wait",271},{"_sem_post",273},{"_pathconf",191},{"_sendfile",337},
    {"_stat",338},{"_fstat",339},{"_lstat",340},{"_lchown",364},{"_kqueue",362},{"_kevent",363},
    {"_fstatat",470},{"_openat",463},{"_readlinkat",473},{"_unlinkat",472},{"_mkdirat",475},{"_symlinkat",474},
    {"_renameat",465},{"_faccessat",466},{"_fchmodat",467},{"_fchownat",468},{"_linkat",471},
    {"_sysctl",202},{"_sysctlbyname",274},{"_gettimeofday",116},{"_getentropy",500},{"_getgroups",79},
    {"__exit",1},{"_getdirentries64",344},{"___pthread_kill",328},{"___pthread_sigmask",329},
    {"_sigprocmask",329},{"_waitid",173},{"_msgsys",252},{"_fsetattrlist",229},{"_setattrlist",221},
    {"_getattrlist",220},{"_fgetattrlist",228},{"_copyfile",227},{"_clonefile",462},{"_getfsstat",347},
    {"_gettid",286},{"_thread_selfid",372},{"___semwait_signal",334},{"_proc_info",336},{"_madvise",75},
    {"_mach_reply_port",-26},{"_mach_thread_self",-27},{"_mach_host_self",-29},{"_mach_msg",-31},
    {"_vm_allocate",-10},{"_vm_deallocate",-12},{"_vm_protect",-14},{"_mach_vm_allocate",-10},
    {"_mach_vm_deallocate",-12},{"_mach_vm_protect",-14},{"_mach_port_allocate",-16},{"_mach_port_destroy",-17},
    {"_mach_port_deallocate",-18},{"_mach_port_mod_refs",-19},{"_mach_port_insert_right",-21},
    {"_mach_port_construct",-24},{"_mach_port_destruct",-25},{"_semaphore_signal",-33},{"_semaphore_signal_all",-34},
    {"_semaphore_wait",-36},{"_thread_switch",-61},{"_swtch_pri",-59},
};

static int kernel_call_number(const char *name, int *number)
{
    for (unsigned i = 0; i < sizeof kernel_calls / sizeof *kernel_calls; i++)
        if (!strcmp(name, kernel_calls[i].name)) { *number = kernel_calls[i].number; return 1; }
    return 0;
}

/* dlsym: only what the host really provides resolves. JNI asks for a native method's short name first and then its
 * signature-mangled one, so a stub for the absent short name would hide the real symbol. */
static void h_dlsym(ios_reg *r)
{
    char name[256];
    int number;
    ios_va address = 0;
    snprintf(name, sizeof name, "_%s", (char *)gp(r[1]));
    if (ios_guest64 && ios_gles_owns(name) && ios_host_resolve(name, &address)) { r[0] = address; return; }
    if (ios_guest64 && ios_dl_lookup64(gp(r[1]), &address)) { r[0] = address; return; }
    int provided = has_handler(name) || (ios_guest64 && is_data_symbol(name)) || (ios_guest64 && kernel_call_number(name, &number)) || passthrough_symbol(name);
    if (provided && ios_host_resolve(name, &address)) { r[0] = address; return; }
    dl_message = ios_guest64 ? "symbol not found" : NULL;
    r[0] = 0;
}

/* movz x16,#n / svc #0x80 / b.cs err / ret / err: store errno, return -1; the errno cell's address follows. */
static ios_va kernel_stub(int number)
{
    static ios_va stubs, next, end;
    if (next + 64 > end) {
        stubs = guest64_map(1u << 16, 7);
        if (!stubs) return 0;
        next = stubs;
        end = stubs + (1u << 16);
    }
    if (!errno_cell) errno_cell = ios_calloc(4);
    ios_va at = next;
    next += 64;
    uint32_t code[10] = {
        number >= 0 ? 0xd2800010u | ((uint32_t)number << 5)
                    : 0x92800010u | ((uint32_t)(~number) << 5),      /* movz / movn x16, #n */
        0xd4001001u,                                                  /* svc #0x80 */
        0x54000000u | (2u << 5) | 2u,                                 /* b.cs +8: the error path */
        0xd65f03c0u,                                                  /* ret */
        0xaa0003e1u,                                                  /* mov x1, x0 */
        0x58000000u | (4u << 5) | 2u,                                 /* ldr x2, errno cell (+16) */
        0xb9000041u,                                                  /* str w1, [x2] */
        0x92800000u,                                                  /* mov x0, #-1 */
        0xd65f03c0u,                                                  /* ret */
        0,
    };
    if (number < 0) code[2] = 0xd65f03c0u;               /* a Mach trap returns kern_return_t: no carry flag */
    memcpy(gp(at), code, sizeof code);
    uint64_t cell = errno_cell;
    memcpy((uint8_t *)gp(at) + 36, &cell, 8);
    return at;
}

/* A std::ostream's writes go through its streambuf (rdbuf at +0x28 of the stream, fill character at +0x90): the buffer
 * is a guest object whose xsputn and overflow entries (vtable slots 12 and 13) are host traps that write to the
 * process's stdout or stderr, the stream's tag. */
static void streambuf_xsputn(ios_reg *r)           /* (this, const char *s, streamsize n) */
{
    FILE *f = ios_rdp(r[0] + 56) == 2 ? stderr : stdout;
    if (r[2]) fwrite(gp(r[1]), 1, r[2], f);
    r[0] = r[2];
}
static void streambuf_overflow(ios_reg *r)         /* (this, int c) */
{
    FILE *f = ios_rdp(r[0] + 56) == 2 ? stderr : stdout;
    if ((int)r[1] != -1) fputc((int)r[1] & 0xff, f);
    r[0] = (int)r[1] == -1 ? 0 : r[1];
}
static void streambuf_zero(ios_reg *r) { r[0] = 0; }
static void make_stream_buffer(ios_va stream, int tag)
{
    ios_va buffer = ios_calloc(64), table = ios_calloc(16 * W);
    if (!buffer || !table) return;
    for (unsigned i = 0; i < 16; i++) ios_wrp(table + i * W, ios_host_make_stub(streambuf_zero));
    ios_wrp(table + 12 * W, ios_host_make_stub(streambuf_xsputn));
    ios_wrp(table + 13 * W, ios_host_make_stub(streambuf_overflow));
    ios_wrp(buffer, table);
    ios_wrp(buffer + 56, tag);
    ios_wrp(stream + 0x28, buffer);
    ios_wr32(stream + 0x90, ' ');
}

static int is_std_stream(const char *name)
{
    return luna_streq(name, "__ZNSt3__14coutE") || luna_streq(name, "__ZNSt3__14cerrE") || luna_streq(name, "__ZNSt3__14clogE") ||
           luna_streq(name, "__ZNSt3__13cinE");
}

static int bind_data(struct host_slot *slot, ios_va *address, ios_va value)
{
    slot->kind = SLOT_DATA;
    *address = slot->address = value;
    return 1;
}

int ios_host_resolve(const char *name, ios_va *address)
{
    static int registered;
    if (!registered && getenv("LUNARIA_TRACE_IOS_SLOTS")) { registered = 1; atexit(dump_slots); }
    struct symbol_key key = symbol_key(name);
    const struct host_slot *slot = slot_find(key, 0);
    if (slot) { *address = slot->address; return 1; }
    if ((!ios_guest64 && map_regions()) || slot_count >= MAX_SYMBOLS) return 0;
    const struct extra_symbol *entry = extra_find(key, ios_guest64);
    host_fn fn = ios_guest64 && entry ? entry->fn : NULL;
    const struct host_symbol *builtin = fn ? NULL : builtin_find(key);
    /* Only loader scratch strings and guest names need a private copy. */
    key.name = entry ? entry->name : builtin ? builtin->name : strdup(name);
    if (!key.name) return 0;
    unsigned n = slot_add(key, 0);
    struct host_slot *resolved = &slots[n];
    int number;
    if (ios_guest64 && kernel_call_number(name, &number)) {
        resolved->address = kernel_stub(number);
        if (!resolved->address) return 0;
        resolved->kind = SLOT_NATIVE;
        *address = resolved->address;
        return 1;
    }
    if (builtin) fn = builtin->fn;
    if (!fn) fn = ios_objc_function(name);
    if (!fn && entry) {
        if (ios_guest64 && !entry->fn) entry = extra_find(key, 0);
        fn = entry->fn;
    }
    if (luna_streq(name, "___CFConstantStringClassReference") || luna_streq(name, "__NSConcreteStackBlock") ||
        luna_streq(name, "__NSConcreteGlobalBlock")) {
        const char *cls = !strncmp(name, "___CF", 5) ? "__NSCFConstantString" :
                          strstr(name, "Stack") ? "__NSStackBlock__" : "__NSGlobalBlock__";
        return bind_data(resolved, address, ios_objc_class_cell(cls, 0));
    }
    if (!strncmp(name, "_OBJC_CLASS_$_", 14) || !strncmp(name, "_OBJC_METACLASS_$_", 18)) {
        int meta = name[6] == 'M';
        return bind_data(resolved, address, ios_objc_class_cell(name + (meta ? 18 : 14), meta));
    }
    /* GL and other emulator services: the stub traps straight into the emulator's own handler. */
    if (!ios_guest64 && !fn && (!strncmp(name, "_gl", 3) || !strncmp(name, "_egl", 4)) && !is_data_symbol(name)) {
        char base[128];
        snprintf(base, sizeof base, "%s", name + 1);
        ios_va svc = arm_exec_svc_for_symbol(base);
        size_t len = strlen(base);
        if (svc == UINT32_MAX && len > 3 && !strcmp(base + len - 3, "OES")) {
            base[len - 3] = 0;
            svc = arm_exec_svc_for_symbol(base);
        }
        if (svc != UINT32_MAX) {
            resolved->kind = SLOT_NATIVE;
            *address = resolved->address = slot_stub32(n, IOS_NATIVE_SVC + svc);
            return 1;
        }
    }
    if (luna_streq(name, "__dispatch_main_q")) {
        if (!main_queue) main_queue=queue_new("com.apple.main-thread",0,1);
        return bind_data(resolved, address, main_queue);
    }
    if (luna_streq(name, "_mach_task_self_")) {
        ios_va cell = ios_host_data_alloc(8);
        if (!cell) return 0;
        ios_wr32(cell, ios_task_self_port());
        return bind_data(resolved, address, cell);
    }
    if (luna_streq(name, "_tzname")) {
        tz_cell = data_top;
        data_top += 8;
        publish_zone();
        return bind_data(resolved, address, tz_cell);
    }
    if (luna_streq(name, "__ZNSs4_Rep20_S_empty_rep_storageE") ||
        luna_streq(name, "__ZNSs4_Rep11_S_terminalE")) {
        bind_data(resolved, address, ios_host_data_alloc(16));
        return *address != 0;
    }
    void *host = fn ? NULL : passthrough_symbol(name);
    if (host) {
        resolved->kind = SLOT_PASSTHROUGH;
        _Static_assert(sizeof resolved->host == sizeof host, "dlsym pointer size");
        memcpy(&resolved->host, &host, sizeof host);
    }
    bool unbound = !fn && !host;
    bool stream = unbound && is_std_stream(name);
    if (unbound && (stream || is_data_symbol(name))) {
        resolved->kind = SLOT_DATA;
        resolved->address = slot_data(luna_streq(name, "__DefaultRuneLocale") ? 4224 : stream ? 256 : 64);
        if (!resolved->address) return 0;
        if (stream) {
            ios_va vtable = ios_calloc(128);
            if (vtable) ios_wrp(resolved->address, vtable + 64);
            if (strcmp(name, "__ZNSt3__13cinE")) make_stream_buffer(resolved->address, strcmp(name, "__ZNSt3__14coutE") ? 2 : 1);
        }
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
                ios_wrp(resolved->address, string_maker(literal));
            } else ios_wrp(resolved->address, string_maker(value));
        }
        if (luna_streq(name, "_NSFoundationVersionNumber")) {
            double v = 1349.0;
            uint64_t bits;
            memcpy(&bits, &v, 8);
            ios_wr32(resolved->address, (ios_va)bits);
            ios_wr32(resolved->address + 4, (ios_va)(bits >> 32));
        }
        if (luna_streq(name, "__DefaultRuneLocale")) fill_rune_locale(resolved->address);
        if (luna_streq(name, "___stdinp")) ios_wrp(resolved->address, file_cell(0));
        if (luna_streq(name, "___stdoutp")) ios_wrp(resolved->address, file_cell(1));
        if (luna_streq(name, "___stderrp")) ios_wrp(resolved->address, file_cell(2));
        if (luna_streq(name, "___stack_chk_guard")) ios_wrp(resolved->address, 0xc0ffee00u);
    } else {
        if (resolved->kind == SLOT_HANDLER) {
            if (entry && entry->fn == fn)
                resolved->registration_index = entry->registration_index < UINT16_MAX ? entry->registration_index : UINT16_MAX;
            slot_bind_handler(n, fn);
        }
        resolved->address = slot_stub(n);
        if (!resolved->address) return 0;
    }
    *address = resolved->address;
    return 1;
}

/* A callable guest address for a host handler (an IMP for a host method). */
ios_va ios_host_make_stub(host_fn fn)
{
    const struct host_slot *slot = handler_find(fn);
    if (slot) return slot->address;
    if ((!ios_guest64 && map_regions()) || slot_count >= MAX_SYMBOLS) return 0;
    unsigned n = slot_add(symbol_key("<imp>"), 0);
    slot_bind_handler(n, fn);
    slots[n].address = slot_stub(n);
    return slots[n].address;
}

int ios_host_stopped(void) { return stop_requested; }

int ios_host_svc(uint32_t immediate, uint32_t *guest)
{
    unsigned n = immediate - IOS_HOST_SVC;
    if (n >= slot_count || slots[n].kind == SLOT_DATA) return -1;
    if (slots[n].kind != SLOT_HANDLER || !slots[n].fn) {
        fprintf(stderr, "[ios] unimplemented import %s called from lr=%#x (r0-r3 %#x %#x %#x %#x)\n",
                slots[n].name, guest[14], guest[0], guest[1], guest[2], guest[3]);
        return -1;
    }
    static int trace = -1;
    if (trace < 0) trace = getenv("LUNARIA_TRACE_IOS_CALLS") != NULL;
    if (trace) fprintf(stderr, "[call] t%u %s(%#x, %#x, %#x, %#x) lr=%#x\n", arm_exec_a32_image_tid(), slots[n].name, guest[0], guest[1], guest[2], guest[3], guest[14]);
    static uint32_t watch = 1, last;
    if (watch == 1) { const char *w = getenv("LUNARIA_TRACE_IOS_WATCH"); watch = w ? (uint32_t)strtoul(w, NULL, 16) : 0; }
    if (watch) {
        uint32_t now_value = ios_rd32(watch);
        if (now_value != last) fprintf(stderr, "[watch] %#x: %#x -> %#x before %s lr=%#x\n", watch, last, now_value, slots[n].name, guest[14]);
        last = now_value;
    }
    /* Widen ARMv7 registers only for an actual handler call. */
    ios_reg regs[16];
    for (unsigned i = 0; i < 16; i++) regs[i] = guest[i];
    /* Handlers may run guest code (nested calls) that enters this function again: keep this call's own
     * jump target and stub apart from the outer one. */
    ios_va outer_jump = jump_target, outer_stub = current_stub;
    jump_target = 0;
    current_stub = slots[n].address;
    slots[n].fn(regs);
    for (unsigned i = 0; i < 16; i++) guest[i] = (uint32_t)regs[i];
    ios_va mine = jump_target;
    jump_target = outer_jump;
    current_stub = outer_stub;
    if (watch) {
        uint32_t value = ios_rd32(watch);
        if (value != last)
            fprintf(stderr, "[watch] %#x: %#x -> %#x BY %s(%#x,%#x,%#x) lr=%#x\n",
                    watch, last, value, slots[n].name, guest[0], guest[1], guest[2], guest[14]);
        last = value;
    }
    if (mine == 0xffffffffu) stop_requested = 1;
    if (stop_requested) return -1;
    guest[12] = mine ? mine : (ios_va)regs[14];
    return 0;
}

/* The 64-bit guest's way into a host function: x17 holds the slot, x0-x7 the arguments. Handlers see them as
 * r[0]-r[7], with the stack pointer in r[13] and the return address in r[14], as for the 32-bit guest. */
extern uint64_t arm_exec_a64_trap_sp(void);
extern uint64_t arm_exec_a64_trap_vector(unsigned, int);
extern void arm_exec_a64_trap_set_vector(unsigned, uint64_t, uint64_t);
uint64_t ios_fp_arg_bits(unsigned n) { return arm_exec_a64_trap_vector(n, 0); }
/* The import (with its underscore) the running handler was entered through, for a handler that serves many. */
const char *ios_host_stub_symbol(void) { return current_slot < slot_count ? slots[current_slot].name : ""; }
unsigned ios_host_stub_index(void) { return current_slot < slot_count ? slots[current_slot].registration_index : UINT16_MAX; }
int ios_host_svc64(uint64_t *x)
{
    unsigned n = (unsigned)x[17];
    if (n >= slot_count || slots[n].kind == SLOT_DATA) return -1;
    static int trace = -1;
    if (trace < 0) trace = getenv("LUNARIA_TRACE_SLOTCALL") != NULL;
    if (trace) fprintf(stderr, "[call] t%u %s lr=%#llx\n", (unsigned)me(), slots[n].name, (unsigned long long)x[30]);
    if (slots[n].kind == SLOT_PASSTHROUGH) {
        x[0] = slots[n].host(x[0], x[1], x[2], x[3], x[4], x[5]);
        x[16] = x[30];
        return 0;
    }
    if (slots[n].kind != SLOT_HANDLER || !slots[n].fn) {
        fprintf(stderr, "[ios] unimplemented import %s called from lr=%#llx (x0-x3 %#llx %#llx %#llx %#llx)\n",
                slots[n].name, (unsigned long long)x[30], (unsigned long long)x[0], (unsigned long long)x[1],
                (unsigned long long)x[2], (unsigned long long)x[3]);
        return -1;
    }
    ios_reg regs[16] = {0};
    for (unsigned i = 0; i < 8; i++) regs[i] = x[i];
    regs[8] = x[8];                    /* the address a struct result is returned through */
    regs[13] = arm_exec_a64_trap_sp();
    regs[14] = x[30];
    ios_va outer_jump = jump_target, outer_stub = current_stub;
    unsigned outer_slot = current_slot;
    jump_target = 0;
    current_stub = slots[n].address;
    current_slot = n;
    slots[n].fn(regs);
    ios_va mine = jump_target;
    jump_target = outer_jump;
    current_stub = outer_stub;
    current_slot = outer_slot;
    for (unsigned i = 0; i < 8; i++) x[i] = regs[i];
    if (ios_fp_result_set) { arm_exec_a64_trap_set_vector(0, ios_fp_result, 0); ios_fp_result_set = 0; }
    if (mine == 0xffffffffu) stop_requested = 1;
    x[16] = mine ? mine : x[30];
    return stop_requested ? -1 : 0;
}

/* A stub that traps into emulator service `svc` (for a host method that hands over to it). */
ios_va ios_host_native_stub(const char *symbol)
{
    struct symbol_key key = symbol_key(symbol);
    const struct host_slot *slot = slot_find(key, 1);
    if (slot) return slot->address;
    ios_va svc = arm_exec_svc_for_symbol(symbol);
    if (svc == UINT32_MAX || map_regions() || slot_count >= MAX_SYMBOLS) return 0;
    key.name = strdup(symbol);
    if (!key.name) return 0;
    unsigned n = slot_add(key, 1);
    slots[n].kind = SLOT_NATIVE;
    slots[n].address = slot_stub32(n, IOS_NATIVE_SVC + svc);
    return slots[n].address;
}

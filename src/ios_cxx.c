/*
 * Copyright © 2026 Yuichiro Nakada / Project Lunaria
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

/*
 * libc++ (std::__1) out-of-line pieces the iOS app imports.
 *
 * std::string keeps libc++'s 32-bit layout because the app inlines size(),
 * data() and operator[]: 12 bytes, short form {byte size<<1, char[11]}, long
 * form {cap|1, size, data*}. Only the functions the app imports are provided.
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ios_host.h"
#include "ios_objc.h"

extern uint32_t arm_exec_read32(uint32_t);
extern void arm_exec_write32(uint32_t, uint32_t);
extern void *arm_exec_a32_host_ptr(uint32_t);
extern uint32_t arm_exec_malloc(uint32_t);
extern void arm_exec_free(uint32_t);

static inline void *gp(uint32_t va) { return arm_exec_a32_host_ptr(va); }

#define SHORT_CAP 10u   /* __min_cap (11) includes the NUL */

static int is_long(uint32_t s) { return *(uint8_t *)gp(s) & 1; }
static uint32_t str_size(uint32_t s) { return is_long(s) ? arm_exec_read32(s + 4) : *(uint8_t *)gp(s) >> 1; }
static uint32_t str_data(uint32_t s) { return is_long(s) ? arm_exec_read32(s + 8) : s + 1; }
static uint32_t str_cap(uint32_t s) { return is_long(s) ? (arm_exec_read32(s) & ~1u) - 1 : SHORT_CAP; }

static void set_size(uint32_t s, uint32_t n)
{
    if (is_long(s)) arm_exec_write32(s + 4, n);
    else *(uint8_t *)gp(s) = (uint8_t)(n << 1);
    ((char *)gp(str_data(s)))[n] = 0;
}

/* Make room for `need` characters, keeping the current contents. */
static void reserve(uint32_t s, uint32_t need)
{
    if (need <= str_cap(s)) return;
    uint32_t grow = str_cap(s) * 2;
    uint32_t cap = need > grow ? need : grow;
    cap = (cap + 16) & ~15u;                 /* allocation size including the NUL */
    uint32_t buf = arm_exec_malloc(cap);
    uint32_t n = str_size(s);
    memcpy(gp(buf), gp(str_data(s)), n + 1);
    if (is_long(s)) arm_exec_free(arm_exec_read32(s + 8));
    arm_exec_write32(s, cap | 1);
    arm_exec_write32(s + 4, n);
    arm_exec_write32(s + 8, buf);
}

static void replace_range(uint32_t s, uint32_t pos, uint32_t del, const void *src, uint32_t n)
{
    uint32_t size = str_size(s);
    if (pos > size) pos = size;
    if (del > size - pos) del = size - pos;
    /* src may point into s: copy first. */
    char *tmp = malloc(n ? n : 1);
    memcpy(tmp, src, n);
    reserve(s, size - del + n);
    char *d = gp(str_data(s));
    memmove(d + pos + n, d + pos + del, size - pos - del);
    memcpy(d + pos, tmp, n);
    free(tmp);
    set_size(s, size - del + n);
}

static void h_assign(uint32_t *r)          /* assign(const char *) */
{
    const char *p = gp(r[1]);
    replace_range(r[0], 0, str_size(r[0]), p, (uint32_t)strlen(p));
}
static void h_append(uint32_t *r)          /* append(const char *) */
{
    const char *p = gp(r[1]);
    replace_range(r[0], str_size(r[0]), 0, p, (uint32_t)strlen(p));
}
static void h_append_n(uint32_t *r)        /* append(const char *, size_t) */
{
    replace_range(r[0], str_size(r[0]), 0, gp(r[1]), r[2]);
}
static void h_insert(uint32_t *r)          /* insert(pos, const char *) */
{
    const char *p = gp(r[2]);
    replace_range(r[0], r[1], 0, p, (uint32_t)strlen(p));
}
static void h_insert_n(uint32_t *r)        /* insert(pos, const char *, n) */
{
    replace_range(r[0], r[1], 0, gp(r[2]), r[3]);
}
static void h_erase(uint32_t *r)           /* erase(pos, n) */
{
    replace_range(r[0], r[1], r[2], "", 0);
}
static void h_resize(uint32_t *r)          /* resize(n, char) */
{
    uint32_t s = r[0], n = r[1], size = str_size(s);
    if (n > size) {
        char *fill = malloc(n - size);
        memset(fill, (char)r[2], n - size);
        replace_range(s, size, 0, fill, n - size);
        free(fill);
    } else set_size(s, n);
}
static void h_dtor(uint32_t *r)
{
    if (is_long(r[0])) arm_exec_free(arm_exec_read32(r[0] + 8));
}
static void h_assign_str(uint32_t *r)      /* operator=(const string &) */
{
    uint32_t dst = r[0], src = r[1];
    if (dst != src) replace_range(dst, 0, str_size(dst), gp(str_data(src)), str_size(src));
}
static void h_find_char(uint32_t *r)       /* find(char, pos) */
{
    uint32_t s = r[0], pos = r[2], n = str_size(s);
    const char *d = gp(str_data(s));
    uint32_t i = pos;
    while (i < n && d[i] != (char)r[1]) i++;
    r[0] = i < n ? i : 0xffffffffu;
}
static void h_compare(uint32_t *r)         /* compare(const char *) */
{
    uint32_t s = r[0];
    const char *p = gp(r[1]);
    uint32_t n = str_size(s);
    int c = strncmp(gp(str_data(s)), p, n);
    if (!c) c = strlen(p) > n ? -1 : 0;
    r[0] = (uint32_t)(c < 0 ? -1 : c > 0);
}
static void h_compare_range(uint32_t *r)   /* compare(pos, n, const char *, n2) */
{
    uint32_t s = r[0], pos = r[1], n = r[2], size = str_size(s);
    if (pos > size) pos = size;
    if (n > size - pos) n = size - pos;
    uint32_t n2 = arm_exec_read32(r[13]);
    const char *a = (const char *)gp(str_data(s)) + pos, *b = gp(r[3]);
    int c = memcmp(a, b, n < n2 ? n : n2);
    if (!c) c = n < n2 ? -1 : n > n2;
    r[0] = (uint32_t)(c < 0 ? -1 : c > 0);
}
static void h_throw(uint32_t *r)
{
    fprintf(stderr, "[ios] std::length_error thrown from lr=%#x\n", r[14]);
    ios_host_jump(0xffffffffu);
}

void ios_cxx_init(void)
{
#define S "__ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE"
#define CS "__ZNKSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE"
    static const char *const names[] = {
        S "6assignEPKc", S "6appendEPKc", S "6appendEPKcm", S "6insertEmPKc",
        S "6insertEmPKcm", S "5eraseEmm", S "6resizeEmc", S "D1Ev", S "aSERKS5_",
        CS "4findEcm", CS "7compareEPKc", CS "7compareEmmPKcm",
        "__ZNKSt3__120__vector_base_commonILb1EE20__throw_length_errorEv",
        "__ZNKSt3__121__basic_string_commonILb1EE20__throw_length_errorEv",
        "__ZSt9terminatev",
    };
    static const ios_host_fn_t fns[] = {
        h_assign, h_append, h_append_n, h_insert, h_insert_n, h_erase, h_resize, h_dtor,
        h_assign_str, h_find_char, h_compare, h_compare_range, h_throw, h_throw, h_throw,
    };
    ios_host_add_functions(names, fns, sizeof names / sizeof *names);
}

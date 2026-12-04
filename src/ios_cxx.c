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

/* GNU libstdc++ armv7 string ABI. The sole object field points just past
 * {length, capacity, owners_minus_one}. A negative count denotes a leaked
 * reference (mutable iterators exist), so copying requires a fresh buffer. */
static uint32_t cow_empty(void)
{
    static uint32_t rep;
    if (!rep) ios_host_resolve("__ZNSs4_Rep20_S_empty_rep_storageE", &rep);
    return rep + 12;
}
static uint32_t cow_new(uint32_t len, uint32_t cap)
{
    if (!cap) return cow_empty();
    if (cap > UINT32_MAX - 13) return 0;
    uint32_t rep = arm_exec_malloc(13 + cap);
    if (!rep) return 0;
    arm_exec_write32(rep, len);
    arm_exec_write32(rep + 4, cap);
    arm_exec_write32(rep + 8, 0);
    ((char *)gp(rep + 12))[len] = 0;
    return rep + 12;
}
static void cow_drop(uint32_t data)
{
    if (data == cow_empty()) return;
    int32_t refs = (int32_t)arm_exec_read32(data - 4);
    if (refs <= 0) arm_exec_free(data - 12);
    else arm_exec_write32(data - 4, refs - 1);
}
static uint32_t cow_copy(uint32_t data)
{
    if (data == cow_empty()) return data;
    int32_t refs = (int32_t)arm_exec_read32(data - 4);
    if (refs >= 0) {
        arm_exec_write32(data - 4, (uint32_t)refs + 1);
        return data;
    }
    uint32_t len = arm_exec_read32(data - 12), copy = cow_new(len, len);
    if (copy && len) memcpy(gp(copy), gp(data), len);
    return copy;
}
static void cow_ctor(uint32_t *r)
{
    uint32_t len = strlen(gp(r[1])), data = cow_new(len, len);
    if (!data) { h_throw(r); return; }
    if (len) memcpy(gp(data), gp(r[1]), len);
    arm_exec_write32(r[0], data);
}
static void cow_copy_ctor(uint32_t *r)
{
    uint32_t copy = cow_copy(arm_exec_read32(r[1]));
    if (!copy) { h_throw(r); return; }
    arm_exec_write32(r[0], copy);
}
static void cow_assign(uint32_t *r)
{
    uint32_t old = arm_exec_read32(r[0]), src = arm_exec_read32(r[1]);
    if (old == src) return;
    uint32_t copy = cow_copy(src);
    if (!copy) { h_throw(r); return; }
    cow_drop(old);
    arm_exec_write32(r[0], copy);
}
static void cow_assign_bytes(uint32_t *r)
{
    uint32_t old = arm_exec_read32(r[0]), n = r[2];
    if (old != cow_empty() && (int32_t)arm_exec_read32(old - 4) <= 0 && n <= arm_exec_read32(old - 8)) {
        if (n) memmove(gp(old), gp(r[1]), n);
        ((char *)gp(old))[n] = 0;
        arm_exec_write32(old - 12, n);
        arm_exec_write32(old - 4, 0);
        return;
    }
    uint32_t data = cow_new(n, n);
    if (!data) { h_throw(r); return; }
    if (n) memcpy(gp(data), gp(r[1]), n);
    arm_exec_write32(r[0], data);
    cow_drop(old);
}
static void cow_destroy(uint32_t *r) { if (r[0] + 12 != cow_empty()) arm_exec_free(r[0]); }
static void cow_compare(uint32_t *r)
{
    uint32_t data = arm_exec_read32(r[0]), n = arm_exec_read32(data - 12);
    const char *other = gp(r[1]);
    size_t len = strlen(other);
    int cmp = memcmp(gp(data), other, len < n ? len : n);
    r[0] = cmp ? cmp : (n > len) - (n < len);
}
static void cow_reserve(uint32_t *r)
{
    uint32_t old = arm_exec_read32(r[0]), len = arm_exec_read32(old - 12);
    uint32_t size = r[1] < len ? len : r[1];
    if (size == arm_exec_read32(old - 8) && (int32_t)arm_exec_read32(old - 4) <= 0) return;
    uint32_t data = cow_new(len, size);
    if (!data) { h_throw(r); return; }
    if (len) memcpy(gp(data), gp(old), len);
    cow_drop(old);
    arm_exec_write32(r[0], data);
}
static void cow_mutate(uint32_t *r)
{
    uint32_t old = arm_exec_read32(r[0]), len = arm_exec_read32(old - 12);
    uint32_t pos = r[1], del = r[2], add = r[3];
    if (pos > len || del > len - pos || add > UINT32_MAX - (len - del)) { h_throw(r); return; }
    uint32_t size = len - del + add, tail = len - pos - del, cap = arm_exec_read32(old - 8);
    uint32_t data = old;
    if (size > cap || old == cow_empty() || (int32_t)arm_exec_read32(old - 4) > 0) {
        uint32_t grow = size > cap && cap <= (UINT32_MAX - 13) / 2 ? cap * 2 : size;
        data = cow_new(size, size > grow ? size : grow);
        if (!data) { h_throw(r); return; }
        if (pos) memcpy(gp(data), gp(old), pos);
        arm_exec_write32(r[0], data);
    }
    if (tail) memmove(gp(data + pos + add), gp(old + pos + del), tail);
    if (data != old) cow_drop(old);
    if (data != cow_empty()) {
        arm_exec_write32(data - 12, size);
        arm_exec_write32(data - 4, 0);
        ((char *)gp(data))[size] = 0;
    }
}

/* GNU list nodes are a circular pair of guest next/prev pointers. */
static void list_hook(uint32_t *r)
{
    uint32_t node = r[0], pos = r[1], prev = arm_exec_read32(pos + 4);
    arm_exec_write32(node, pos);
    arm_exec_write32(node + 4, prev);
    arm_exec_write32(prev, node);
    arm_exec_write32(pos + 4, node);
}
static void list_unhook(uint32_t *r)
{
    uint32_t next = arm_exec_read32(r[0]), prev = arm_exec_read32(r[0] + 4);
    arm_exec_write32(prev, next);
    arm_exec_write32(next + 4, prev);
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
        "__ZNSt15_List_node_base4hookEPS_", "__ZNSt15_List_node_base6unhookEv", "__ZSt9terminatev",
        "__ZNSsC1EPKcRKSaIcE", "__ZNSsC1ERKSs", "__ZNSs6assignERKSs", "__ZNSs6assignEPKcm",
        "__ZNSs4_Rep10_M_destroyERKSaIcE", "__ZNKSs7compareEPKc", "__ZNSs7reserveEm", "__ZNSs9_M_mutateEmmm",
    };
    static const ios_host_fn_t fns[] = {
        h_assign, h_append, h_append_n, h_insert, h_insert_n, h_erase, h_resize, h_dtor,
        h_assign_str, h_find_char, h_compare, h_compare_range, h_throw, h_throw, list_hook, list_unhook, h_throw,
        cow_ctor, cow_copy_ctor, cow_assign, cow_assign_bytes, cow_destroy, cow_compare, cow_reserve, cow_mutate,
    };
    ios_host_add_functions(names, fns, sizeof names / sizeof *names);
}

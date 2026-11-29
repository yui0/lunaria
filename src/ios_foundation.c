/*
 * Copyright © 2026 Yuichiro Nakada / Project Lunaria
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

/*
 * Host Foundation: NSObject, strings, numbers, collections and data.
 *
 * Guest layout of a host object: {isa, payload...}. A string uses the
 * CFConstantString layout {isa, flags, data, length} so the app's `@"..."`
 * literals are valid strings without conversion: data is 8-bit Latin-1/ASCII
 * or UTF-16 (flags & 0x10), length counts characters. Every other host object
 * keeps one word: a handle into the host table `objs`.
 */

#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/time.h>

#include "ios_host.h"
#include "ios_objc.h"

#include "ios_foundation.h"
extern uint32_t arm_exec_read32(uint32_t);
extern void arm_exec_write32(uint32_t, uint32_t);
extern void *arm_exec_a32_host_ptr(uint32_t);
extern uint32_t arm_exec_malloc(uint32_t);
extern uint32_t arm_exec_calloc(uint32_t);
extern void arm_exec_free(uint32_t);
extern uint32_t arm_exec_realloc(uint32_t, uint32_t);

static inline void *gp(uint32_t va) { return arm_exec_a32_host_ptr(va); }
static inline const char *gstr(uint32_t va) { return va ? (const char *)gp(va) : ""; }

/* ---- host object table ------------------------------------------------------ */

enum kind { K_NONE, K_NUMBER, K_ARRAY, K_DICT, K_DATA, K_DATE, K_NULL };

struct hobj {
    enum kind kind;
    uint32_t guest;                 /* back pointer, 0 when free */
    uint32_t pos;                   /* enumerator position */
    union {
        struct { int is_float; int64_t i; double d; } num;
        struct { uint32_t *item; uint32_t n, cap; } arr;
        struct { uint32_t *key, *val; uint32_t n, cap; } dict;
        struct { uint8_t *p; uint32_t n, cap; } data;
        double date;
    } u;
};

static struct hobj **objs;
static uint32_t obj_count, obj_cap;
static uint32_t *obj_free;
static uint32_t obj_free_n, obj_free_cap;

static struct hobj *H(uint32_t obj)
{
    if (!obj) return NULL;
    uint32_t h = arm_exec_read32(obj + 4);
    return h && h < obj_count && objs[h] && objs[h]->guest == obj ? objs[h] : NULL;
}

static uint32_t hobj_new(enum kind kind, uint32_t cls)
{
    uint32_t obj = ios_objc_new_object(cls, 0);
    if (!obj) return 0;
    struct hobj *h = calloc(1, sizeof *h);
    h->kind = kind;
    h->guest = obj;
    uint32_t id;
    if (obj_free_n) id = obj_free[--obj_free_n];
    else {
        if (!obj_count) obj_count = 1;
        if (obj_count >= obj_cap) {
            obj_cap = obj_cap ? obj_cap * 2 : 1024;
            objs = realloc(objs, obj_cap * sizeof *objs);
        }
        id = obj_count++;
    }
    objs[id] = h;
    arm_exec_write32(obj + 4, id);
    return obj;
}

/* ---- strings --------------------------------------------------------------- */

#define STR_UTF16 0x10u
#define STR_FLAGS 0x7c8u

static uint32_t cls_string, cls_mstring, cls_array, cls_marray, cls_dict, cls_mdict;
static uint32_t cls_enum, cls_number, cls_data, cls_mdata, cls_date, cls_null;

static int is_string(uint32_t obj)
{
    return obj && ios_objc_is_kind_of(obj, "NSString");
}

static uint32_t str_length(uint32_t s) { return arm_exec_read32(s + 12); }

static uint32_t str_char(uint32_t s, uint32_t i)
{
    uint32_t flags = arm_exec_read32(s + 4), data = arm_exec_read32(s + 8);
    return flags & STR_UTF16 ? *(uint16_t *)gp(data + 2 * i) : *(uint8_t *)gp(data + i);
}

/* Malloc'd UTF-8 copy of a string object. */
char *ns_utf8(uint32_t s)
{
    if (!s) return strdup("(null)");
    uint32_t n = str_length(s);
    char *out = malloc(n * 3 + 1), *w = out;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t c = str_char(s, i);
        if (c >= 0xd800 && c < 0xdc00 && i + 1 < n) {
            c = 0x10000 + ((c - 0xd800) << 10) + (str_char(s, ++i) - 0xdc00);
        }
        if (c < 0x80) *w++ = (char)c;
        else if (c < 0x800) { *w++ = (char)(0xc0 | c >> 6); *w++ = (char)(0x80 | (c & 63)); }
        else if (c < 0x10000) { *w++ = (char)(0xe0 | c >> 12); *w++ = (char)(0x80 | (c >> 6 & 63)); *w++ = (char)(0x80 | (c & 63)); }
        else { out = realloc(out, n * 3 + 8); w = out + (w - out);
               *w++ = (char)(0xf0 | c >> 18); *w++ = (char)(0x80 | (c >> 12 & 63));
               *w++ = (char)(0x80 | (c >> 6 & 63)); *w++ = (char)(0x80 | (c & 63)); }
    }
    *w = 0;
    return out;
}

static void str_set_utf8(uint32_t s, const char *u, size_t len)
{
    uint16_t *tmp = malloc((len + 1) * 2);
    uint32_t n = 0;
    for (size_t i = 0; i < len;) {
        uint8_t b = (uint8_t)u[i];
        uint32_t c, extra;
        if (b < 0x80) { c = b; extra = 0; }
        else if (b >= 0xf0) { c = b & 7; extra = 3; }
        else if (b >= 0xe0) { c = b & 15; extra = 2; }
        else if (b >= 0xc0) { c = b & 31; extra = 1; }
        else { c = 0xfffd; extra = 0; }
        i++;
        while (extra-- && i < len) c = c << 6 | ((uint8_t)u[i++] & 63);
        if (c >= 0x10000) {
            tmp[n++] = (uint16_t)(0xd800 + ((c - 0x10000) >> 10));
            tmp[n++] = (uint16_t)(0xdc00 + ((c - 0x10000) & 1023));
        } else tmp[n++] = (uint16_t)c;
    }
    uint32_t old = arm_exec_read32(s + 8), flags = arm_exec_read32(s + 4);
    uint32_t buf = arm_exec_malloc(n * 2 + 2);
    memcpy(gp(buf), tmp, n * 2);
    free(tmp);
    if (old && (flags & 0x1000)) arm_exec_free(old);
    arm_exec_write32(s + 4, STR_FLAGS | STR_UTF16 | 0x1000);
    arm_exec_write32(s + 8, buf);
    arm_exec_write32(s + 12, n);
}

static uint32_t str_new(const char *u, size_t len, uint32_t cls)
{
    uint32_t s = ios_objc_new_object(cls, 0);
    str_set_utf8(s, u, len);
    return s;
}

uint32_t ns_string(const char *utf8)
{
    return ios_objc_autorelease(str_new(utf8, strlen(utf8), cls_string));
}

static int str_equal(uint32_t a, uint32_t b)
{
    if (a == b) return 1;
    if (!is_string(a) || !is_string(b) || str_length(a) != str_length(b)) return 0;
    for (uint32_t i = 0; i < str_length(a); i++)
        if (str_char(a, i) != str_char(b, i)) return 0;
    return 1;
}

static uint32_t str_hash(uint32_t s)
{
    uint32_t h = 5381;
    for (uint32_t i = 0; i < str_length(s); i++) h = h * 33 + str_char(s, i);
    return h;
}

/* ---- numbers, equality, hashing ---------------------------------------------- */

static uint32_t num_new(int is_float, int64_t i, double d)
{
    uint32_t n = hobj_new(K_NUMBER, cls_number);
    struct hobj *h = H(n);
    h->u.num.is_float = is_float;
    h->u.num.i = is_float ? (int64_t)d : i;
    h->u.num.d = is_float ? d : (double)i;
    return ios_objc_autorelease(n);
}

static int is_number(uint32_t o) { struct hobj *h = H(o); return h && h->kind == K_NUMBER && ios_objc_is_kind_of(o, "NSNumber"); }

static int obj_equal(uint32_t a, uint32_t b)
{
    if (a == b) return 1;
    if (!a || !b) return 0;
    if (is_string(a)) return str_equal(a, b);
    if (is_number(a) && is_number(b)) return H(a)->u.num.d == H(b)->u.num.d;
    return 0;
}

static uint32_t obj_hash(uint32_t o)
{
    if (is_string(o)) return str_hash(o);
    if (is_number(o)) return (uint32_t)H(o)->u.num.i;
    return o >> 3;
}

/* Description used by %@ and NSLog. */
static int describe(uint32_t obj, char *buf, size_t cap)
{
    if (!obj) return snprintf(buf, cap, "(null)");
    if (is_string(obj)) {
        char *u = ns_utf8(obj);
        int n = snprintf(buf, cap, "%s", u);
        free(u);
        return n;
    }
    if (is_number(obj)) {
        struct hobj *h = H(obj);
        return h->u.num.is_float ? snprintf(buf, cap, "%g", h->u.num.d)
                                 : snprintf(buf, cap, "%lld", (long long)h->u.num.i);
    }
    return snprintf(buf, cap, "<%s: %#x>", ios_objc_class_name(ios_objc_isa(obj)), obj);
}

/* ---- arrays ------------------------------------------------------------------- */

static void arr_add(struct hobj *h, uint32_t item)
{
    if (h->u.arr.n == h->u.arr.cap) {
        h->u.arr.cap = h->u.arr.cap ? h->u.arr.cap * 2 : 8;
        h->u.arr.item = realloc(h->u.arr.item, h->u.arr.cap * sizeof(uint32_t));
    }
    h->u.arr.item[h->u.arr.n++] = ios_objc_retain(item);
}

static uint32_t arr_new(uint32_t cls) { return hobj_new(K_ARRAY, cls); }
static struct hobj *arr_of(uint32_t o)
{
    struct hobj *h = H(o);
    return h && h->kind == K_ARRAY ? h : NULL;
}

/* ---- dictionaries -------------------------------------------------------------- */

static int dict_index(struct hobj *h, uint32_t key)
{
    for (uint32_t i = 0; i < h->u.dict.n; i++)
        if (obj_equal(h->u.dict.key[i], key)) return (int)i;
    return -1;
}

static void dict_set(struct hobj *h, uint32_t key, uint32_t val)
{
    int i = dict_index(h, key);
    if (i >= 0) {
        ios_objc_retain(val);
        ios_objc_release(NULL, h->u.dict.val[i]);
        h->u.dict.val[i] = val;
        return;
    }
    if (h->u.dict.n == h->u.dict.cap) {
        h->u.dict.cap = h->u.dict.cap ? h->u.dict.cap * 2 : 8;
        h->u.dict.key = realloc(h->u.dict.key, h->u.dict.cap * sizeof(uint32_t));
        h->u.dict.val = realloc(h->u.dict.val, h->u.dict.cap * sizeof(uint32_t));
    }
    h->u.dict.key[h->u.dict.n] = ios_objc_retain(key);
    h->u.dict.val[h->u.dict.n++] = ios_objc_retain(val);
}

static struct hobj *dict_of(uint32_t o)
{
    struct hobj *h = H(o);
    return h && h->kind == K_DICT ? h : NULL;
}

/* ---- data ----------------------------------------------------------------------- */

static void data_set(struct hobj *h, const void *p, uint32_t n)
{
    if (n > h->u.data.cap) {
        h->u.data.cap = n;
        h->u.data.p = realloc(h->u.data.p, n ? n : 1);
    }
    if (n && p) memcpy(h->u.data.p, p, n);
    h->u.data.n = n;
}

/* ---- NSObject ---------------------------------------------------------------------- */

static void m_alloc(uint32_t *r) { r[0] = ios_objc_new_object(r[0], 0); }
static void m_new(uint32_t *r)
{
    uint32_t obj = ios_objc_new_object(r[0], 0);
    r[0] = ios_objc_send(obj, "init", 0, 0, 0);
}
static void m_self(uint32_t *r) { (void)r; }
static void m_class(uint32_t *r) { r[0] = ios_objc_isa(r[0]); }
static void m_retain(uint32_t *r) { ios_objc_retain(r[0]); }
static void m_release(uint32_t *r) { ios_objc_release(r, r[0]); r[0] = 0; }
static void m_autorelease(uint32_t *r) { ios_objc_autorelease(r[0]); }
static void m_dealloc(uint32_t *r)
{
    uint32_t obj = r[0];
    struct hobj *h = H(obj);
    if (h && h->guest == obj && !is_string(obj)) {   /* H() verifies the back pointer */
        switch (h->kind) {
        case K_ARRAY:
            for (uint32_t i = 0; i < h->u.arr.n; i++) ios_objc_release(NULL, h->u.arr.item[i]);
            free(h->u.arr.item);
            break;
        case K_DICT:
            for (uint32_t i = 0; i < h->u.dict.n; i++) {
                ios_objc_release(NULL, h->u.dict.key[i]);
                ios_objc_release(NULL, h->u.dict.val[i]);
            }
            free(h->u.dict.key);
            free(h->u.dict.val);
            break;
        case K_DATA: free(h->u.data.p); break;
        default: break;
        }
        uint32_t id = arm_exec_read32(obj + 4);
        free(h);
        objs[id] = NULL;
        if (obj_free_n == obj_free_cap) {
            obj_free_cap = obj_free_cap ? obj_free_cap * 2 : 256;
            obj_free = realloc(obj_free, obj_free_cap * sizeof *obj_free);
        }
        obj_free[obj_free_n++] = id;
    } else if (is_string(obj) && (arm_exec_read32(obj + 4) & 0x1000)) {
        arm_exec_free(arm_exec_read32(obj + 8));
    }
    arm_exec_free(obj - 8);
}
static void m_isKindOfClass(uint32_t *r) { r[0] = ios_objc_is_kind_of(r[0], ios_objc_class_name(r[2])); }
static void m_yes(uint32_t *r) { r[0] = 1; }
static void m_zero(uint32_t *r) { r[0] = 0; }
static void m_isEqual(uint32_t *r) { r[0] = obj_equal(r[0], r[2]); }
static void m_hash(uint32_t *r) { r[0] = obj_hash(r[0]); }
static void m_retainCount(uint32_t *r) { r[0] = arm_exec_read32(r[0] - 8); }
static void m_description(uint32_t *r)
{
    char buf[256];
    describe(r[0], buf, sizeof buf);
    r[0] = ns_string(buf);
}
static void m_respondsTo(uint32_t *r)
{
    r[0] = ios_objc_responds(ios_objc_isa(r[0]), r[2]);
}
static void m_instancesRespondTo(uint32_t *r) { r[0] = ios_objc_responds(r[0], r[2]); }

static void m_perform(uint32_t *r)  /* performSelector[:withObject:[withObject:]] */
{
    r[0] = ios_objc_send_sel(r[0], r[2], r[3], arm_exec_read32(r[13]));
}

/* ---- NSString -------------------------------------------------------------------------- */

static void s_alloc(uint32_t *r) { r[0] = ios_objc_new_object(r[0], 0); arm_exec_write32(r[0] + 4, STR_FLAGS | STR_UTF16); }
static void s_init_utf8(uint32_t *r)
{
    uint32_t self = r[0];
    const char *u = gstr(r[2]);
    str_set_utf8(self, u, strlen(u));
    r[0] = self;
}
static void s_init(uint32_t *r) { r[0] = r[0]; }
static void s_stringWithUTF8(uint32_t *r)
{
    const char *u = gstr(r[2]);
    r[0] = ios_objc_autorelease(str_new(u, strlen(u), r[0] == ios_objc_class("NSMutableString") ? cls_mstring : cls_string));
}
static void s_string(uint32_t *r) { r[0] = ios_objc_autorelease(str_new("", 0, r[0])); }
static void s_format_into(uint32_t self, const char *fmt, const uint32_t *r, uint32_t first)
{
    char *buf = malloc(65536);
    int n = ios_host_format(buf, 65536, fmt, r, first);
    str_set_utf8(self, buf, n < 65536 ? (size_t)n : 65535);
    free(buf);
}
static void s_stringWithFormat(uint32_t *r)
{
    char *fmt = ns_utf8(r[2]);
    uint32_t s = ios_objc_new_object(r[0], 0);
    s_format_into(s, fmt, r, 3);
    free(fmt);
    r[0] = ios_objc_autorelease(s);
}
static void s_initWithFormat(uint32_t *r)
{
    char *fmt = ns_utf8(r[2]);
    s_format_into(r[0], fmt, r, 3);
    free(fmt);
}
static void s_initWithFormatArgs(uint32_t *r)
{
    char *fmt = ns_utf8(r[2]);
    char *buf = malloc(65536);
    int n = ios_host_vformat(buf, 65536, fmt, r[3]);
    str_set_utf8(r[0], buf, n < 65536 ? (size_t)n : 65535);
    free(buf);
    free(fmt);
}
static void s_UTF8String(uint32_t *r)
{
    char *u = ns_utf8(r[0]);
    uint32_t g = arm_exec_malloc((uint32_t)strlen(u) + 1);
    memcpy(gp(g), u, strlen(u) + 1);
    free(u);
    ios_objc_autorelease_raw(g);
    r[0] = g;
}
static void s_length(uint32_t *r) { r[0] = str_length(r[0]); }
static void s_characterAtIndex(uint32_t *r) { r[0] = str_char(r[0], r[2]); }
static void s_isEqualToString(uint32_t *r) { r[0] = str_equal(r[0], r[2]); }
static void s_hasPrefix(uint32_t *r)
{
    char *a = ns_utf8(r[0]), *b = ns_utf8(r[2]);
    r[0] = !strncmp(a, b, strlen(b));
    free(a); free(b);
}
static void s_hasSuffix(uint32_t *r)
{
    char *a = ns_utf8(r[0]), *b = ns_utf8(r[2]);
    size_t la = strlen(a), lb = strlen(b);
    r[0] = lb <= la && !strcmp(a + la - lb, b);
    free(a); free(b);
}
static void s_lowercase(uint32_t *r)
{
    char *a = ns_utf8(r[0]);
    for (char *p = a; *p; p++) if (*p >= 'A' && *p <= 'Z') *p += 32;
    r[0] = ns_string(a);
    free(a);
}
static void s_intValue(uint32_t *r) { char *a = ns_utf8(r[0]); r[0] = (uint32_t)atoi(a); free(a); }
static void s_floatValue(uint32_t *r) { char *a = ns_utf8(r[0]); float f = (float)atof(a); free(a); memcpy(&r[0], &f, 4); }
static void s_doubleValue(uint32_t *r)
{
    char *a = ns_utf8(r[0]);
    double d = atof(a);
    free(a);
    memcpy(&r[0], &d, 8);
}
static void s_appendPath(uint32_t *r)
{
    char *a = ns_utf8(r[0]), *b = ns_utf8(r[2]);
    size_t la = strlen(a);
    char *out = malloc(la + strlen(b) + 2);
    sprintf(out, "%s%s%s", a, la && a[la - 1] != '/' ? "/" : "", b);
    r[0] = ns_string(out);
    free(a); free(b); free(out);
}
static void s_appendString(uint32_t *r)
{
    char *a = ns_utf8(r[0]), *b = ns_utf8(r[2]);
    char *out = malloc(strlen(a) + strlen(b) + 1);
    sprintf(out, "%s%s", a, b);
    str_set_utf8(r[0], out, strlen(out));
    free(a); free(b); free(out);
}
static void s_appendFormat(uint32_t *r)
{
    char *a = ns_utf8(r[0]), *fmt = ns_utf8(r[2]);
    char *buf = malloc(65536);
    int n = ios_host_format(buf, 65536, fmt, r, 3);
    char *out = malloc(strlen(a) + (size_t)n + 1);
    sprintf(out, "%s%s", a, buf);
    str_set_utf8(r[0], out, strlen(out));
    free(a); free(fmt); free(buf); free(out);
}
static void s_replace(uint32_t *r)  /* stringByReplacingOccurrencesOfString:withString: */
{
    char *a = ns_utf8(r[0]), *from = ns_utf8(r[2]), *to = ns_utf8(r[3]);
    size_t lf = strlen(from), lt = strlen(to);
    char *out = malloc(strlen(a) * (lt > lf && lf ? lt / lf + 1 : 1) + 1), *w = out;
    for (const char *p = a; *p;) {
        if (lf && !strncmp(p, from, lf)) { memcpy(w, to, lt); w += lt; p += lf; }
        else *w++ = *p++;
    }
    *w = 0;
    r[0] = ns_string(out);
    free(a); free(from); free(to); free(out);
}
static void s_components(uint32_t *r)  /* componentsSeparatedByString: */
{
    char *a = ns_utf8(r[0]), *sep = ns_utf8(r[2]);
    uint32_t arr = arr_new(cls_array);
    size_t ls = strlen(sep);
    const char *p = a;
    for (;;) {
        const char *q = ls ? strstr(p, sep) : NULL;
        size_t n = q ? (size_t)(q - p) : strlen(p);
        uint32_t piece = str_new(p, n, cls_string);
        arr_add(H(arr), piece);
        ios_objc_release(NULL, piece);
        if (!q) break;
        p = q + ls;
    }
    free(a); free(sep);
    r[0] = ios_objc_autorelease(arr);
}
static void s_rangeOfString(uint32_t *r)  /* returns NSRange via r12 (stret) */
{
    char *a = ns_utf8(r[0]), *b = ns_utf8(r[2]);
    const char *q = strstr(a, b);
    uint32_t loc = q ? (uint32_t)(q - a) : 0x7fffffffu, len = q ? (uint32_t)strlen(b) : 0;
    arm_exec_write32(r[12], loc);
    arm_exec_write32(r[12] + 4, len);
    free(a); free(b);
}
static void s_dataUsingEncoding(uint32_t *r)
{
    char *a = ns_utf8(r[0]);
    uint32_t d = hobj_new(K_DATA, cls_data);
    data_set(H(d), a, (uint32_t)strlen(a));
    free(a);
    r[0] = ios_objc_autorelease(d);
}
static void s_compare(uint32_t *r)
{
    char *a = ns_utf8(r[0]), *b = ns_utf8(r[2]);
    int c = strcmp(a, b);
    free(a); free(b);
    r[0] = (uint32_t)(c < 0 ? -1 : c > 0);
}
static void s_copy(uint32_t *r)
{
    char *a = ns_utf8(r[0]);
    r[0] = str_new(a, strlen(a), cls_string);
    free(a);
}
static void s_mutableCopy(uint32_t *r)
{
    char *a = ns_utf8(r[0]);
    r[0] = str_new(a, strlen(a), cls_mstring);
    free(a);
}
static void s_initWithData(uint32_t *r)  /* initWithData:encoding: */
{
    struct hobj *d = H(r[2]);
    if (d && d->kind == K_DATA) str_set_utf8(r[0], (const char *)d->u.data.p, d->u.data.n);
}
static void s_initWithBytes(uint32_t *r)  /* initWithBytes:length:encoding: */
{
    str_set_utf8(r[0], gp(r[2]), r[3]);
}

/* ---- NSNumber ------------------------------------------------------------------------------- */

static void n_int(uint32_t *r) { r[0] = num_new(0, (int32_t)r[2], 0); }
static void n_uint(uint32_t *r) { r[0] = num_new(0, r[2], 0); }
static void n_ll(uint32_t *r) { r[0] = num_new(0, (int64_t)((uint64_t)r[3] << 32 | r[2]), 0); }
static void n_double(uint32_t *r)
{
    uint64_t bits = (uint64_t)r[3] << 32 | r[2];
    double d;
    memcpy(&d, &bits, 8);
    r[0] = num_new(1, 0, d);
}
static void n_float(uint32_t *r)
{
    float f;
    memcpy(&f, &r[2], 4);
    r[0] = num_new(1, 0, f);
}
static void n_intValue(uint32_t *r) { struct hobj *h = H(r[0]); r[0] = h ? (uint32_t)(h->u.num.is_float ? (int64_t)h->u.num.d : h->u.num.i) : 0; }
static void n_longLong(uint32_t *r)
{
    struct hobj *h = H(r[0]);
    int64_t v = h ? (h->u.num.is_float ? (int64_t)h->u.num.d : h->u.num.i) : 0;
    r[0] = (uint32_t)v;
    r[1] = (uint32_t)((uint64_t)v >> 32);
}
static void n_doubleValue(uint32_t *r)
{
    struct hobj *h = H(r[0]);
    double d = h ? h->u.num.d : 0;
    memcpy(&r[0], &d, 8);
}
static void n_floatValue(uint32_t *r)
{
    struct hobj *h = H(r[0]);
    float f = h ? (float)h->u.num.d : 0;
    memcpy(&r[0], &f, 4);
}
static void n_isEqualToNumber(uint32_t *r) { r[0] = obj_equal(r[0], r[2]); }
static void n_stringValue(uint32_t *r)
{
    char buf[64];
    describe(r[0], buf, sizeof buf);
    r[0] = ns_string(buf);
}

/* ---- NSArray ---------------------------------------------------------------------------------- */

static void a_array(uint32_t *r) { r[0] = ios_objc_autorelease(arr_new(r[0])); }
static void a_init(uint32_t *r) { (void)r; }
static void a_arrayWithObject(uint32_t *r)
{
    uint32_t a = arr_new(r[0]);
    arr_add(H(a), r[2]);
    r[0] = ios_objc_autorelease(a);
}
static void a_arrayWithObjects(uint32_t *r)  /* nil-terminated */
{
    uint32_t a = arr_new(r[0]);
    for (uint32_t i = 2;; i++) {
        uint32_t v = i < 4 ? r[i] : arm_exec_read32(r[13] + 4 * (i - 4));
        if (!v) break;
        arr_add(H(a), v);
    }
    r[0] = ios_objc_autorelease(a);
}
static void a_arrayWithObjectsCount(uint32_t *r)
{
    uint32_t a = arr_new(r[0]);
    for (uint32_t i = 0; i < r[3]; i++) arr_add(H(a), arm_exec_read32(r[2] + 4 * i));
    r[0] = ios_objc_autorelease(a);
}
static void a_count(uint32_t *r) { struct hobj *h = arr_of(r[0]); r[0] = h ? h->u.arr.n : 0; }
static void a_objectAtIndex(uint32_t *r)
{
    struct hobj *h = arr_of(r[0]);
    r[0] = h && r[2] < h->u.arr.n ? h->u.arr.item[r[2]] : 0;
}
static void a_lastObject(uint32_t *r) { struct hobj *h = arr_of(r[0]); r[0] = h && h->u.arr.n ? h->u.arr.item[h->u.arr.n - 1] : 0; }
static void a_firstObject(uint32_t *r) { struct hobj *h = arr_of(r[0]); r[0] = h && h->u.arr.n ? h->u.arr.item[0] : 0; }
static void a_addObject(uint32_t *r) { arr_add(arr_of(r[0]), r[2]); }
static void a_contains(uint32_t *r)
{
    struct hobj *h = arr_of(r[0]);
    r[0] = 0;
    for (uint32_t i = 0; h && i < h->u.arr.n; i++)
        if (obj_equal(h->u.arr.item[i], r[2])) r[0] = 1;
}
static void a_removeAtIndex(uint32_t *r)
{
    struct hobj *h = arr_of(r[0]);
    if (!h || r[2] >= h->u.arr.n) return;
    ios_objc_release(NULL, h->u.arr.item[r[2]]);
    memmove(h->u.arr.item + r[2], h->u.arr.item + r[2] + 1, (h->u.arr.n - r[2] - 1) * sizeof(uint32_t));
    h->u.arr.n--;
}
static void a_replace(uint32_t *r)
{
    struct hobj *h = arr_of(r[0]);
    if (!h || r[2] >= h->u.arr.n) return;
    ios_objc_retain(r[3]);
    ios_objc_release(NULL, h->u.arr.item[r[2]]);
    h->u.arr.item[r[2]] = r[3];
}
static void a_removeAll(uint32_t *r)
{
    struct hobj *h = arr_of(r[0]);
    for (uint32_t i = 0; h && i < h->u.arr.n; i++) ios_objc_release(NULL, h->u.arr.item[i]);
    if (h) h->u.arr.n = 0;
}
static void a_insert(uint32_t *r)
{
    struct hobj *h = arr_of(r[0]);
    if (!h || r[3] > h->u.arr.n) return;
    arr_add(h, r[2]);
    memmove(h->u.arr.item + r[3] + 1, h->u.arr.item + r[3], (h->u.arr.n - 1 - r[3]) * sizeof(uint32_t));
    h->u.arr.item[r[3]] = r[2];
}
static void a_copy(uint32_t *r)
{
    struct hobj *h = arr_of(r[0]);
    uint32_t a = arr_new(cls_array);
    for (uint32_t i = 0; h && i < h->u.arr.n; i++) arr_add(H(a), h->u.arr.item[i]);
    r[0] = a;
}
static void a_mutableCopy(uint32_t *r) { a_copy(r); arm_exec_write32(r[0], cls_marray); }
/* NSFastEnumeration: state = {state, itemsPtr, mutationsPtr, extra[5]}. */
static void a_countByEnumerating(uint32_t *r)
{
    struct hobj *h = arr_of(r[0]);
    uint32_t state = r[2], buf = r[3], cap = arm_exec_read32(r[13]);   /* the fourth argument is on the stack */
    uint32_t pos = arm_exec_read32(state);
    uint32_t n = 0;
    while (h && pos < h->u.arr.n && n < cap) arm_exec_write32(buf + 4 * n++, h->u.arr.item[pos++]);
    arm_exec_write32(state, pos);
    arm_exec_write32(state + 4, buf);
    arm_exec_write32(state + 8, state + 12);
    r[0] = n;
}

/* ---- NSDictionary --------------------------------------------------------------------------------- */

static void d_dictionary(uint32_t *r) { r[0] = ios_objc_autorelease(hobj_new(K_DICT, r[0])); }
static void d_withObjectsAndKeys(uint32_t *r)  /* obj, key, obj, key, ... nil */
{
    uint32_t d = hobj_new(K_DICT, r[0]);
    for (uint32_t i = 2;; i += 2) {
        uint32_t v = i < 4 ? r[i] : arm_exec_read32(r[13] + 4 * (i - 4));
        uint32_t k = i + 1 < 4 ? r[i + 1] : arm_exec_read32(r[13] + 4 * (i + 1 - 4));
        if (!v) break;
        dict_set(H(d), k, v);
    }
    r[0] = ios_objc_autorelease(d);
}
static void d_withObjectForKey(uint32_t *r)
{
    uint32_t d = hobj_new(K_DICT, r[0]);
    dict_set(H(d), r[3], r[2]);
    r[0] = ios_objc_autorelease(d);
}
static void d_withObjectsForKeysCount(uint32_t *r)
{
    uint32_t d = hobj_new(K_DICT, r[0]);
    uint32_t count = arm_exec_read32(r[13]);                          /* dictionaryWithObjects:forKeys:count: */
    for (uint32_t i = 0; i < count; i++)
        dict_set(H(d), arm_exec_read32(r[3] + 4 * i), arm_exec_read32(r[2] + 4 * i));
    r[0] = ios_objc_autorelease(d);
}
static void d_objectForKey(uint32_t *r)
{
    struct hobj *h = dict_of(r[0]);
    int i = h ? dict_index(h, r[2]) : -1;
    r[0] = i >= 0 ? h->u.dict.val[i] : 0;
}
static void d_count(uint32_t *r) { struct hobj *h = dict_of(r[0]); r[0] = h ? h->u.dict.n : 0; }
static void d_setObjectForKey(uint32_t *r) { struct hobj *h = dict_of(r[0]); if (h && r[2] && r[3]) dict_set(h, r[3], r[2]); }
static void d_removeObjectForKey(uint32_t *r)
{
    struct hobj *h = dict_of(r[0]);
    int i = h ? dict_index(h, r[2]) : -1;
    if (i < 0) return;
    ios_objc_release(NULL, h->u.dict.key[i]);
    ios_objc_release(NULL, h->u.dict.val[i]);
    h->u.dict.n--;
    h->u.dict.key[i] = h->u.dict.key[h->u.dict.n];
    h->u.dict.val[i] = h->u.dict.val[h->u.dict.n];
}
static void d_allKeys(uint32_t *r)
{
    struct hobj *h = dict_of(r[0]);
    uint32_t a = arr_new(cls_array);
    for (uint32_t i = 0; h && i < h->u.dict.n; i++) arr_add(H(a), h->u.dict.key[i]);
    r[0] = ios_objc_autorelease(a);
}
static void d_allValues(uint32_t *r)
{
    struct hobj *h = dict_of(r[0]);
    uint32_t a = arr_new(cls_array);
    for (uint32_t i = 0; h && i < h->u.dict.n; i++) arr_add(H(a), h->u.dict.val[i]);
    r[0] = ios_objc_autorelease(a);
}
static void d_addEntries(uint32_t *r)
{
    struct hobj *h = dict_of(r[0]), *o = dict_of(r[2]);
    for (uint32_t i = 0; h && o && i < o->u.dict.n; i++) dict_set(h, o->u.dict.key[i], o->u.dict.val[i]);
}
static void d_keyEnumerator(uint32_t *r)
{
    struct hobj *h = dict_of(r[0]);
    uint32_t e = arr_new(cls_enum);
    for (uint32_t i = 0; h && i < h->u.dict.n; i++) arr_add(H(e), h->u.dict.key[i]);
    r[0] = ios_objc_autorelease(e);
}
static void e_nextObject(uint32_t *r)
{
    struct hobj *h = arr_of(r[0]);
    r[0] = h && h->pos < h->u.arr.n ? h->u.arr.item[h->pos++] : 0;
}
static void e_allObjects(uint32_t *r)
{
    struct hobj *h = arr_of(r[0]);
    uint32_t a = arr_new(cls_array);
    for (uint32_t i = h ? h->pos : 0; h && i < h->u.arr.n; i++) arr_add(H(a), h->u.arr.item[i]);
    r[0] = ios_objc_autorelease(a);
}

/* ---- NSData ------------------------------------------------------------------------------------------ */

static void dt_withBytes(uint32_t *r)
{
    uint32_t d = hobj_new(K_DATA, r[0]);
    data_set(H(d), gp(r[2]), r[3]);
    r[0] = ios_objc_autorelease(d);
}
static void dt_withLength(uint32_t *r)
{
    uint32_t d = hobj_new(K_DATA, r[0]);
    struct hobj *h = H(d);
    data_set(h, NULL, r[2]);
    memset(h->u.data.p, 0, r[2]);
    r[0] = ios_objc_autorelease(d);
}
static void dt_length(uint32_t *r) { struct hobj *h = H(r[0]); r[0] = h ? h->u.data.n : 0; }
static void dt_bytes(uint32_t *r)
{
    struct hobj *h = H(r[0]);
    uint32_t g = h ? arm_exec_malloc(h->u.data.n + 1) : 0;
    if (g) memcpy(gp(g), h->u.data.p, h->u.data.n);
    ios_objc_autorelease_raw(g);
    r[0] = g;
}
static void dt_appendBytes(uint32_t *r)
{
    struct hobj *h = H(r[0]);
    uint32_t old = h->u.data.n;
    h->u.data.p = realloc(h->u.data.p, old + r[3] + 1);
    memcpy(h->u.data.p + old, gp(r[2]), r[3]);
    h->u.data.n = old + r[3];
    h->u.data.cap = h->u.data.n;
}

/* ---- NSDate -------------------------------------------------------------------------------------------- */

static double now_seconds(void)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (double)tv.tv_sec + tv.tv_usec / 1e6;
}
static void dd_date(uint32_t *r)
{
    uint32_t d = hobj_new(K_DATE, r[0]);
    H(d)->u.date = now_seconds();
    r[0] = ios_objc_autorelease(d);
}
static void dd_since1970(uint32_t *r)
{
    struct hobj *h = H(r[0]);
    double v = h ? h->u.date : 0;
    memcpy(&r[0], &v, 8);
}

/* ---- NSNull / misc ------------------------------------------------------------------------------------------ */

static uint32_t null_obj;
static void nu_null(uint32_t *r)
{
    if (!null_obj) null_obj = hobj_new(K_NULL, cls_null);
    r[0] = null_obj;
}

/* ---- NSLog -------------------------------------------------------------------------------------------------------- */

static void f_NSLog(uint32_t *r)
{
    char *fmt = ns_utf8(r[0]);
    char *buf = malloc(65536);
    ios_host_format(buf, 65536, fmt, r, 1);
    fprintf(stderr, "[NSLog] %s\n", buf);
    free(buf);
    free(fmt);
}
static void f_NSStringFromClass(uint32_t *r) { r[0] = ns_string(ios_objc_class_name(r[0])); }
static void f_NSClassFromString(uint32_t *r)
{
    char *n = ns_utf8(r[0]);
    r[0] = ios_objc_class(n);
    free(n);
}


/* ---- CoreFoundation C API (toll-free bridged onto the objects above) ------------------------------ */

static void cf_noop_ret0(uint32_t *r) { r[0] = 0; }
static void cf_retain(uint32_t *r) { ios_objc_retain(r[0]); }
static void cf_release(uint32_t *r) { ios_objc_release(r, r[0]); }
static void cf_equal(uint32_t *r) { r[0] = obj_equal(r[0], r[1]); }
static void cf_hash(uint32_t *r) { r[0] = obj_hash(r[0]); }
static void cf_identity(uint32_t *r) { (void)r; }

static void cf_dict_create_mutable(uint32_t *r) { r[0] = hobj_new(K_DICT, cls_mdict); }
static void cf_dict_set(uint32_t *r) { struct hobj *h = dict_of(r[0]); if (h) dict_set(h, r[1], r[2]); }
static void cf_dict_get(uint32_t *r) { uint32_t a[4] = { r[0], 0, r[1] }; d_objectForKey(a); r[0] = a[0]; }
static void cf_dict_count(uint32_t *r) { struct hobj *h = dict_of(r[0]); r[0] = h ? h->u.dict.n : 0; }
static void cf_dict_remove(uint32_t *r) { uint32_t a[4] = { r[0], 0, r[1] }; d_removeObjectForKey(a); }
static void cf_dict_contains_value(uint32_t *r)
{
    struct hobj *h = dict_of(r[0]);
    r[0] = 0;
    for (uint32_t i = 0; h && i < h->u.dict.n; i++)
        if (obj_equal(h->u.dict.val[i], r[1])) r[0] = 1;
}
static void cf_dict_keys_values(uint32_t *r)   /* (dict, keys*, values*) */
{
    struct hobj *h = dict_of(r[0]);
    for (uint32_t i = 0; h && i < h->u.dict.n; i++) {
        if (r[1]) arm_exec_write32(r[1] + 4 * i, h->u.dict.key[i]);
        if (r[2]) arm_exec_write32(r[2] + 4 * i, h->u.dict.val[i]);
    }
}
static void cf_array_count(uint32_t *r) { struct hobj *h = arr_of(r[0]); r[0] = h ? h->u.arr.n : 0; }
static void cf_array_at(uint32_t *r) { uint32_t a[3] = { r[0], 0, r[1] }; a_objectAtIndex(a); r[0] = a[0]; }
static void cf_array_values(uint32_t *r)       /* (array, CFRange{loc,len}, values*) */
{
    struct hobj *h = arr_of(r[0]);
    for (uint32_t i = 0; h && i < r[2] && r[1] + i < h->u.arr.n; i++)
        arm_exec_write32(r[3] + 4 * i, h->u.arr.item[r[1] + i]);
}
static void cf_number_create(uint32_t *r)      /* (alloc, type, valuePtr) */
{
    uint32_t t = r[1], p = r[2];
    /* kCFNumberSInt8..SInt64, Float32, Float64, Char, Short, Int, Long, LongLong, Float, Double, ... */
    switch (t) {
    case 1: case 7: r[0] = num_new(0, (int8_t)*(uint8_t *)gp(p), 0); break;
    case 2: case 8: r[0] = num_new(0, (int16_t)*(uint16_t *)gp(p), 0); break;
    case 3: case 9: case 10: case 12: case 13: r[0] = num_new(0, (int32_t)arm_exec_read32(p), 0); break;
    case 4: case 11: case 15: { int64_t v; memcpy(&v, gp(p), 8); r[0] = num_new(0, v, 0); break; }
    case 5: case 14: { float f; memcpy(&f, gp(p), 4); r[0] = num_new(1, 0, f); break; }
    default: { double d; memcpy(&d, gp(p), 8); r[0] = num_new(1, 0, d); break; }
    }
    ios_objc_retain(r[0]);
}
static void cf_number_get(uint32_t *r)         /* (number, type, valuePtr) */
{
    struct hobj *h = H(r[0]);
    uint32_t t = r[1], p = r[2];
    if (!h) { r[0] = 0; return; }
    int64_t i = h->u.num.is_float ? (int64_t)h->u.num.d : h->u.num.i;
    double d = h->u.num.d;
    switch (t) {
    case 1: case 7: *(uint8_t *)gp(p) = (uint8_t)i; break;
    case 2: case 8: *(uint16_t *)gp(p) = (uint16_t)i; break;
    case 3: case 9: case 10: case 12: case 13: arm_exec_write32(p, (uint32_t)i); break;
    case 4: case 11: case 15: memcpy(gp(p), &i, 8); break;
    case 5: case 14: { float f = (float)d; memcpy(gp(p), &f, 4); break; }
    default: memcpy(gp(p), &d, 8); break;
    }
    r[0] = 1;
}
static void cf_data_create(uint32_t *r)        /* CFDataCreate(alloc, bytes, length) */
{
    uint32_t d = hobj_new(K_DATA, cls_data);
    data_set(H(d), gp(r[1]), r[2]);
    r[0] = d;
}
static void cf_data_create_mutable(uint32_t *r) { r[0] = hobj_new(K_DATA, cls_mdata); }
static void cf_data_bytes(uint32_t *r)         /* CFDataGetMutableBytePtr: stable guest copy not possible; mirror */
{
    struct hobj *h = H(r[0]);
    uint32_t g = h ? arm_exec_malloc(h->u.data.n + 1) : 0;
    if (g) memcpy(gp(g), h->u.data.p, h->u.data.n);
    ios_objc_autorelease_raw(g);
    r[0] = g;
}
static void cf_data_set_length(uint32_t *r)
{
    struct hobj *h = H(r[0]);
    if (!h) return;
    h->u.data.p = realloc(h->u.data.p, r[1] + 1);
    if (r[1] > h->u.data.n) memset(h->u.data.p + h->u.data.n, 0, r[1] - h->u.data.n);
    h->u.data.n = r[1];
    h->u.data.cap = r[1];
}
static void cf_string_create_bytes(uint32_t *r)  /* (alloc, bytes, len, encoding, isExternal) */
{
    r[0] = str_new(gp(r[1]), r[2], cls_string);
}
static void cf_string_create_chars(uint32_t *r)  /* (alloc, UniChar*, count) */
{
    uint32_t s = ios_objc_new_object(cls_string, 0);
    uint32_t buf = arm_exec_malloc(r[2] * 2 + 2);
    memcpy(gp(buf), gp(r[1]), r[2] * 2);
    arm_exec_write32(s + 4, STR_FLAGS | STR_UTF16 | 0x1000);
    arm_exec_write32(s + 8, buf);
    arm_exec_write32(s + 12, r[2]);
    r[0] = s;
}
static void cf_string_length(uint32_t *r) { r[0] = str_length(r[0]); }
static void cf_string_append_chars(uint32_t *r)  /* (mutable, chars, count) */
{
    char *a = ns_utf8(r[0]);
    uint32_t tmp = ios_objc_new_object(cls_string, 0);
    uint32_t args[3] = { 0, r[1], r[2] };
    cf_string_create_chars(args);
    (void)tmp;
    char *b = ns_utf8(args[0]);
    char *out = malloc(strlen(a) + strlen(b) + 1);
    sprintf(out, "%s%s", a, b);
    str_set_utf8(r[0], out, strlen(out));
    free(a); free(b); free(out);
}
static void cf_string_get_cstring(uint32_t *r)   /* (string, buffer, size, encoding) */
{
    char *u = ns_utf8(r[0]);
    size_t n = strlen(u);
    if (n + 1 > r[2]) { r[0] = 0; free(u); return; }
    memcpy(gp(r[1]), u, n + 1);
    free(u);
    r[0] = 1;
}
static void cf_string_get_bytes(uint32_t *r)     /* (string, CFRange{loc,len}, encoding, lossByte, isExternal, buf, max, *used) */
{
    char *u = ns_utf8(r[0]);
    uint32_t buf = arm_exec_read32(r[13] + 8), max = arm_exec_read32(r[13] + 12), used = arm_exec_read32(r[13] + 16);
    uint32_t n = (uint32_t)strlen(u);
    if (buf && n > max) n = max;
    if (buf) memcpy(gp(buf), u, n);
    if (used) arm_exec_write32(used, n);
    free(u);
    r[0] = str_length(r[0]);
}
static void cf_string_max_size(uint32_t *r) { r[0] = r[0] * 4 + 1; }
static void cf_runloop_current(uint32_t *r) { r[0] = 0x1000; }
static void cf_url_escape(uint32_t *r)           /* (alloc, original, charsToLeaveUnescaped, charsToEscape, encoding) */
{
    char *a = ns_utf8(r[1]);
    char *out = malloc(strlen(a) * 3 + 1), *w = out;
    for (const char *p = a; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || strchr("-._~/:?=&%", c))
            *w++ = (char)c;
        else w += sprintf(w, "%%%02X", c);
    }
    *w = 0;
    r[0] = str_new(out, strlen(out), cls_string);
    free(a); free(out);
}
static void f_NSSelectorFromString(uint32_t *r) { char *n = ns_utf8(r[0]); r[0] = ios_objc_sel(n); free(n); }
static void f_NSStringFromSelector(uint32_t *r) { r[0] = ns_string(gstr(r[0])); }
static void f_NSLogv(uint32_t *r)
{
    char *fmt = ns_utf8(r[0]);
    char *buf = malloc(65536);
    ios_host_vformat(buf, 65536, fmt, r[1]);
    fprintf(stderr, "[NSLog] %s\n", buf);
    free(buf);
    free(fmt);
}
static void f_NSSearchPaths(uint32_t *r)         /* (directory, domainMask, expandTilde) */
{
    uint32_t a = ns_array();
    const char *base = ios_host_data_virtual();
    char path[1200];
    uint32_t dir = r[0];                        /* 5 Library, 9 Documents, 13 Caches */
    snprintf(path, sizeof path, "%s/%s", base, dir == 9 ? "Documents" : dir == 13 ? "Library/Caches" : "Library");
    ns_array_add(a, ns_string(path));
    r[0] = a;
}
static uint32_t persistent_string(const char *name)
{
    uint32_t s = str_new(name, strlen(name), cls_string);
    return s;
}

static void f_objc_copyStruct(uint32_t *r);
static const char *const cf_names[] = {
    "_CFRetain", "_CFRelease", "_CFEqual", "_CFHash", "_CFMakeCollectable", "_CFDictionaryCreateMutable",
    "_CFDictionarySetValue", "_CFDictionaryGetValue", "_CFDictionaryGetCount", "_CFDictionaryRemoveValue",
    "_CFDictionaryContainsValue", "_CFDictionaryGetKeysAndValues", "_CFArrayGetCount", "_CFArrayGetValueAtIndex",
    "_CFArrayGetValues", "_CFNumberCreate", "_CFNumberGetValue", "_CFDataCreate", "_CFDataCreateMutable",
    "_CFDataCreateWithBytesNoCopy", "_CFDataGetMutableBytePtr", "_CFDataSetLength", "_CFStringCreateWithBytes",
    "_CFStringCreateWithBytesNoCopy", "_CFStringCreateWithCharacters", "_CFStringGetLength",
    "_CFStringAppendCharacters", "_CFStringGetCString", "_CFStringGetCStringPtr", "_CFStringGetBytes",
    "_CFStringGetMaximumSizeForEncoding", "_CFRunLoopGetCurrent", "_CFURLCreateStringByAddingPercentEscapes",
    "_objc_copyStruct", "_NSSelectorFromString", "_NSStringFromSelector", "_NSLogv", "_NSSearchPathForDirectoriesInDomains",
};
static const ios_host_fn_t cf_fns[] = {
    cf_retain, cf_release, cf_equal, cf_hash, cf_identity, cf_dict_create_mutable,
    cf_dict_set, cf_dict_get, cf_dict_count, cf_dict_remove, cf_dict_contains_value, cf_dict_keys_values,
    cf_array_count, cf_array_at, cf_array_values, cf_number_create, cf_number_get, cf_data_create,
    cf_data_create_mutable, cf_data_create, cf_data_bytes, cf_data_set_length, cf_string_create_bytes,
    cf_string_create_bytes, cf_string_create_chars, cf_string_length, cf_string_append_chars,
    cf_string_get_cstring, cf_noop_ret0, cf_string_get_bytes, cf_string_max_size, cf_runloop_current,
    cf_url_escape, f_objc_copyStruct, f_NSSelectorFromString, f_NSStringFromSelector, f_NSLogv, f_NSSearchPaths,
};


/* ---- collection allocation and initialisers -------------------------------------------------------- */

static void alloc_array(uint32_t *r) { r[0] = hobj_new(K_ARRAY, r[0]); }
static void alloc_dict(uint32_t *r) { r[0] = hobj_new(K_DICT, r[0]); }
static void alloc_data(uint32_t *r) { r[0] = hobj_new(K_DATA, r[0]); }
static void alloc_number(uint32_t *r) { r[0] = hobj_new(K_NUMBER, r[0]); }
static void alloc_date(uint32_t *r) { r[0] = hobj_new(K_DATE, r[0]); H(r[0])->u.date = now_seconds(); }

static uint32_t va_obj(const uint32_t *r, uint32_t i) { return i < 4 ? r[i] : arm_exec_read32(r[13] + 4 * (i - 4)); }
static void d_initWithObjectsAndKeys(uint32_t *r)
{
    struct hobj *h = dict_of(r[0]);
    for (uint32_t i = 2; h; i += 2) {
        uint32_t v = va_obj(r, i), k = va_obj(r, i + 1);
        if (!v) break;
        dict_set(h, k, v);
    }
}
static void d_initWithDictionary(uint32_t *r)
{
    struct hobj *h = dict_of(r[0]), *o = dict_of(r[2]);
    for (uint32_t i = 0; h && o && i < o->u.dict.n; i++) dict_set(h, o->u.dict.key[i], o->u.dict.val[i]);
}
static void d_withDictionary(uint32_t *r)
{
    uint32_t d = hobj_new(K_DICT, r[0]);
    uint32_t a[4] = { d, 0, r[2] };
    d_initWithDictionary(a);
    r[0] = ios_objc_autorelease(d);
}
static void d_copy(uint32_t *r)
{
    uint32_t d = hobj_new(K_DICT, cls_dict);
    uint32_t a[4] = { d, 0, r[0] };
    d_initWithDictionary(a);
    r[0] = d;
}
static void d_mutableCopy(uint32_t *r) { d_copy(r); arm_exec_write32(r[0], cls_mdict); }
static void a_initWithObjects(uint32_t *r)
{
    struct hobj *h = arr_of(r[0]);
    for (uint32_t i = 2; h; i++) {
        uint32_t v = va_obj(r, i);
        if (!v) break;
        arr_add(h, v);
    }
}
static void a_initWithObjectsCount(uint32_t *r)
{
    struct hobj *h = arr_of(r[0]);
    for (uint32_t i = 0; h && i < r[3]; i++) arr_add(h, arm_exec_read32(r[2] + 4 * i));
}
static void a_initWithArray(uint32_t *r)
{
    struct hobj *h = arr_of(r[0]), *o = arr_of(r[2]);
    for (uint32_t i = 0; h && o && i < o->u.arr.n; i++) arr_add(h, o->u.arr.item[i]);
}
static void a_withArray(uint32_t *r)
{
    uint32_t a = hobj_new(K_ARRAY, r[0]);
    uint32_t args[4] = { a, 0, r[2] };
    a_initWithArray(args);
    r[0] = ios_objc_autorelease(a);
}
static void dt_initWithBytes(uint32_t *r) { struct hobj *h = H(r[0]); if (h) data_set(h, gp(r[2]), r[3]); }
static void dt_initWithData(uint32_t *r) { struct hobj *h = H(r[0]), *o = H(r[2]); if (h && o) data_set(h, o->u.data.p, o->u.data.n); }
static void dt_withData(uint32_t *r)
{
    uint32_t d = hobj_new(K_DATA, r[0]);
    uint32_t a[4] = { d, 0, r[2] };
    dt_initWithData(a);
    r[0] = ios_objc_autorelease(d);
}
static void dt_getBytes(uint32_t *r)           /* getBytes:length: */
{
    struct hobj *h = H(r[0]);
    if (h) memcpy(gp(r[2]), h->u.data.p, r[3] < h->u.data.n ? r[3] : h->u.data.n);
}
static void dt_getBytesRange(uint32_t *r)      /* getBytes:range: (buffer, NSRange): the range is split r3 / first stack word */
{
    struct hobj *h = H(r[0]);
    uint32_t loc = r[3], len = arm_exec_read32(r[13]);
    if (h && loc <= h->u.data.n && len <= h->u.data.n - loc) memcpy(gp(r[2]), h->u.data.p + loc, len);
}
static void dt_subdata(uint32_t *r)            /* subdataWithRange: (loc, len) */
{
    struct hobj *h = H(r[0]);
    uint32_t d = hobj_new(K_DATA, cls_data);
    if (h && r[2] <= h->u.data.n && r[3] <= h->u.data.n - r[2]) data_set(H(d), h->u.data.p + r[2], r[3]);
    r[0] = ios_objc_autorelease(d);
}
static void dt_appendData(uint32_t *r)
{
    struct hobj *h = H(r[0]), *o = H(r[2]);
    if (!h || !o) return;
    uint32_t old = h->u.data.n;
    h->u.data.p = realloc(h->u.data.p, old + o->u.data.n + 1);
    memcpy(h->u.data.p + old, o->u.data.p, o->u.data.n);
    h->u.data.n = old + o->u.data.n;
    h->u.data.cap = h->u.data.n;
}
static void dt_setLength(uint32_t *r) { uint32_t a[2] = { r[0], r[2] }; cf_data_set_length(a); }
static void dt_withContentsOfFile(uint32_t *r)
{
    char *p = ns_utf8(r[2]), host[2048];
    FILE *f = fopen(ios_host_path(p, host, sizeof host), "rb");
    free(p);
    if (!f) { r[0] = 0; return; }
    uint32_t d = hobj_new(K_DATA, r[0]);
    struct hobj *h = H(d);
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    data_set(h, NULL, (uint32_t)n);
    if (fread(h->u.data.p, 1, (size_t)n, f) != (size_t)n) h->u.data.n = 0;
    fclose(f);
    r[0] = ios_objc_autorelease(d);
}
static void d_withContentsOfFile(uint32_t *r)  /* plist loading is not implemented: report no file */
{
    r[0] = 0;
}
static void f_objc_copyStruct(uint32_t *r)     /* (dest, src, size, atomic, hasStrong) */
{
    memmove(gp(r[0]), gp(r[1]), r[2]);
}
static void s_stringByAppendingString(uint32_t *r)
{
    char *a = ns_utf8(r[0]), *b = ns_utf8(r[2]);
    char *out = malloc(strlen(a) + strlen(b) + 1);
    sprintf(out, "%s%s", a, b);
    r[0] = ns_string(out);
    free(a); free(b); free(out);
}
static void s_initWithCString(uint32_t *r) { const char *u = gstr(r[2]); str_set_utf8(r[0], u, strlen(u)); }
static void s_initWithBytesNoCopy(uint32_t *r) { str_set_utf8(r[0], gp(r[2]), r[3]); }
static void s_cStringUsingEncoding(uint32_t *r) { s_UTF8String(r); }
static void s_lengthOfBytes(uint32_t *r) { char *u = ns_utf8(r[0]); r[0] = (uint32_t)strlen(u); free(u); }
static void s_stringWithCString(uint32_t *r)
{
    const char *u = gstr(r[2]);
    r[0] = ios_objc_autorelease(str_new(u, strlen(u), cls_string));
}
static void s_pad(uint32_t *r)                 /* stringByPaddingToLength:withString:startingAtIndex: */
{
    char *a = ns_utf8(r[0]), *pad = ns_utf8(r[3]);
    uint32_t n = r[2], start = arm_exec_read32(r[13]);
    size_t la = strlen(a), lp = strlen(pad);
    char *out = malloc(n + 1);
    for (uint32_t i = 0; i < n; i++) out[i] = i < la ? a[i] : lp ? pad[(start + i - la) % lp] : ' ';
    out[n] = 0;
    r[0] = ns_string(out);
    free(a); free(pad); free(out);
}


extern uint32_t arm_exec_a32_call(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, const uint32_t *, int);
/* A block's invoke pointer is at +12; its arguments follow the block itself. */
static uint32_t block_call(uint32_t block, uint32_t a, uint32_t b, uint32_t c)
{
    return arm_exec_a32_call(arm_exec_read32(block + 12), block, a, b, c, NULL, 0);
}
static void d_enumerate(uint32_t *r)             /* enumerateKeysAndObjectsUsingBlock: */
{
    static uint32_t stop;
    if (!stop) stop = arm_exec_calloc(8);
    struct hobj *h = dict_of(r[0]);
    for (uint32_t i = 0; h && i < h->u.dict.n; i++) {
        arm_exec_write32(stop, 0);
        block_call(r[2], h->u.dict.key[i], h->u.dict.val[i], stop);
        h = dict_of(r[0]);
        if (arm_exec_read32(stop) & 0xff) break;
    }
}
static void d_allKeysForObject(uint32_t *r)
{
    struct hobj *h = dict_of(r[0]);
    uint32_t a = arr_new(cls_array);
    for (uint32_t i = 0; h && i < h->u.dict.n; i++)
        if (obj_equal(h->u.dict.val[i], r[2])) arr_add(H(a), h->u.dict.key[i]);
    r[0] = ios_objc_autorelease(a);
}
static void loc_objectForKey(uint32_t *r)
{
    char *k = ns_utf8(r[2]);
    r[0] = ns_string(!strcmp(k, "NSLocaleCountryCode") ? "US" : !strcmp(k, "NSLocaleLanguageCode") ? "en" :
                     !strcmp(k, "NSLocaleCurrencyCode") ? "USD" : "en_US");
    free(k);
}
static void loc_identifier(uint32_t *r) { r[0] = ns_string("en_US"); }


/* NSSet: an array-backed set (membership by isEqual:). */
static void set_add(uint32_t *r)
{
    struct hobj *h = arr_of(r[0]);
    if (!h) return;
    for (uint32_t i = 0; i < h->u.arr.n; i++) if (obj_equal(h->u.arr.item[i], r[2])) return;
    arr_add(h, r[2]);
}
static void set_anyObject(uint32_t *r) { a_firstObject(r); }
static void set_allObjects(uint32_t *r) { a_copy(r); arm_exec_write32(r[0], cls_array); ios_objc_autorelease(r[0]); }
static void set_set(uint32_t *r) { r[0] = ios_objc_autorelease(arr_new(r[0])); }
static void set_withArray(uint32_t *r)
{
    uint32_t s = arr_new(r[0]), src = r[2];
    struct hobj *o = arr_of(src);
    for (uint32_t i = 0; o && i < o->u.arr.n; i++) { uint32_t a[3] = { s, 0, o->u.arr.item[i] }; set_add(a); }
    r[0] = ios_objc_autorelease(s);
}
static void set_objectEnumerator(uint32_t *r)
{
    struct hobj *h = arr_of(r[0]);
    uint32_t e = arr_new(cls_enum);
    for (uint32_t i = 0; h && i < h->u.arr.n; i++) arr_add(H(e), h->u.arr.item[i]);
    r[0] = ios_objc_autorelease(e);
}
uint32_t ns_set(void) { return ios_objc_autorelease(arr_new(ios_objc_class("NSMutableSet"))); }
void ns_set_add(uint32_t set, uint32_t object) { uint32_t a[3] = { set, 0, object }; set_add(a); }

static const struct ios_method methods[] = {
    { "NSObject", "+alloc", m_alloc },
    { "NSObject", "+allocWithZone:", m_alloc },
    { "NSObject", "+new", m_new },
    { "NSObject", "+class", m_self },
    { "NSObject", "+initialize", m_self },
    { "NSObject", "+load", m_self },
    { "NSObject", "+instancesRespondToSelector:", m_instancesRespondTo },
    { "NSObject", "-init", m_self },
    { "NSObject", "-self", m_self },
    { "NSObject", "-class", m_class },
    { "NSObject", "-retain", m_retain },
    { "NSObject", "-release", m_release },
    { "NSObject", "-autorelease", m_autorelease },
    { "NSObject", "-retainCount", m_retainCount },
    { "NSObject", "-dealloc", m_dealloc },
    { "NSObject", "-isKindOfClass:", m_isKindOfClass },
    { "NSObject", "-isMemberOfClass:", m_isKindOfClass },
    { "NSObject", "-isProxy", m_zero },
    { "NSObject", "-isEqual:", m_isEqual },
    { "NSObject", "-hash", m_hash },
    { "NSObject", "-respondsToSelector:", m_respondsTo },
    { "NSObject", "-description", m_description },
    { "NSObject", "-debugDescription", m_description },
    { "NSObject", "-performSelector:", m_perform },
    { "NSObject", "-performSelector:withObject:", m_perform },
    { "NSObject", "-performSelector:withObject:withObject:", m_perform },
    { "NSObject", "-conformsToProtocol:", m_yes },
    { "NSAutoreleasePool", "-drain", m_release },

    { "NSString", "+alloc", s_alloc },
    { "NSString", "+string", s_string },
    { "NSString", "+stringWithUTF8String:", s_stringWithUTF8 },
    { "NSString", "+stringWithFormat:", s_stringWithFormat },
    { "NSString", "+stringWithCapacity:", s_string },
    { "NSString", "-init", s_init },
    { "NSString", "-initWithUTF8String:", s_init_utf8 },
    { "NSString", "-initWithString:", s_copy },
    { "NSString", "-initWithFormat:", s_initWithFormat },
    { "NSString", "-initWithFormat:arguments:", s_initWithFormatArgs },
    { "NSString", "-initWithData:encoding:", s_initWithData },
    { "NSString", "-initWithBytes:length:encoding:", s_initWithBytes },
    { "NSString", "-UTF8String", s_UTF8String },
    { "NSString", "-length", s_length },
    { "NSString", "-characterAtIndex:", s_characterAtIndex },
    { "NSString", "-isEqualToString:", s_isEqualToString },
    { "NSString", "-hasPrefix:", s_hasPrefix },
    { "NSString", "-hasSuffix:", s_hasSuffix },
    { "NSString", "-lowercaseString", s_lowercase },
    { "NSString", "-intValue", s_intValue },
    { "NSString", "-integerValue", s_intValue },
    { "NSString", "-floatValue", s_floatValue },
    { "NSString", "-doubleValue", s_doubleValue },
    { "NSString", "-stringByAppendingPathComponent:", s_appendPath },
    { "NSString", "-stringByReplacingOccurrencesOfString:withString:", s_replace },
    { "NSString", "-componentsSeparatedByString:", s_components },
    { "NSString", "-rangeOfString:", s_rangeOfString },
    { "NSString", "-dataUsingEncoding:", s_dataUsingEncoding },
    { "NSString", "-compare:", s_compare },
    { "NSString", "-copy", s_copy },
    { "NSString", "-mutableCopy", s_mutableCopy },
    { "NSString", "-description", m_retain },
    { "NSMutableString", "-appendString:", s_appendString },
    { "NSMutableString", "-appendFormat:", s_appendFormat },

    { "NSNumber", "+numberWithInt:", n_int },
    { "NSNumber", "+numberWithShort:", n_int },
    { "NSNumber", "+numberWithBool:", n_int },
    { "NSNumber", "+numberWithUnsignedLong:", n_uint },
    { "NSNumber", "+numberWithLongLong:", n_ll },
    { "NSNumber", "+numberWithDouble:", n_double },
    { "NSNumber", "+numberWithFloat:", n_float },
    { "NSNumber", "-intValue", n_intValue },
    { "NSNumber", "-integerValue", n_intValue },
    { "NSNumber", "-boolValue", n_intValue },
    { "NSNumber", "-longLongValue", n_longLong },
    { "NSNumber", "-doubleValue", n_doubleValue },
    { "NSNumber", "-floatValue", n_floatValue },
    { "NSNumber", "-isEqualToNumber:", n_isEqualToNumber },
    { "NSNumber", "-stringValue", n_stringValue },

    { "NSArray", "+array", a_array },
    { "NSArray", "+arrayWithCapacity:", a_array },
    { "NSArray", "+arrayWithObject:", a_arrayWithObject },
    { "NSArray", "+arrayWithObjects:", a_arrayWithObjects },
    { "NSArray", "+arrayWithObjects:count:", a_arrayWithObjectsCount },
    { "NSArray", "-init", m_self },
    { "NSArray", "-initWithCapacity:", m_self },
    { "NSArray", "-count", a_count },
    { "NSArray", "-objectAtIndex:", a_objectAtIndex },
    { "NSArray", "-objectAtIndexedSubscript:", a_objectAtIndex },
    { "NSArray", "-lastObject", a_lastObject },
    { "NSArray", "-firstObject", a_firstObject },
    { "NSArray", "-containsObject:", a_contains },
    { "NSArray", "-copy", a_copy },
    { "NSArray", "-mutableCopy", a_mutableCopy },
    { "NSArray", "-countByEnumeratingWithState:objects:count:", a_countByEnumerating },
    { "NSMutableArray", "-addObject:", a_addObject },
    { "NSMutableArray", "-removeObjectAtIndex:", a_removeAtIndex },
    { "NSMutableArray", "-replaceObjectAtIndex:withObject:", a_replace },
    { "NSMutableArray", "-removeAllObjects", a_removeAll },
    { "NSMutableArray", "-insertObject:atIndex:", a_insert },

    { "NSSet", "+alloc", alloc_array }, { "NSSet", "+set", set_set }, { "NSSet", "+setWithArray:", set_withArray },
    { "NSSet", "-init", m_self }, { "NSSet", "-count", a_count }, { "NSSet", "-anyObject", set_anyObject },
    { "NSSet", "-allObjects", set_allObjects }, { "NSSet", "-containsObject:", a_contains },
    { "NSSet", "-objectEnumerator", set_objectEnumerator },
    { "NSSet", "-countByEnumeratingWithState:objects:count:", a_countByEnumerating },
    { "NSMutableSet", "-addObject:", set_add },
    { "NSArray", "+alloc", alloc_array }, { "NSDictionary", "+alloc", alloc_dict },
    { "NSData", "+alloc", alloc_data }, { "NSNumber", "+alloc", alloc_number }, { "NSDate", "+alloc", alloc_date },
    { "NSEnumerator", "+alloc", alloc_array },
    { "NSDictionary", "-initWithObjectsAndKeys:", d_initWithObjectsAndKeys },
    { "NSDictionary", "-initWithDictionary:", d_initWithDictionary },
    { "NSDictionary", "+dictionaryWithDictionary:", d_withDictionary },
    { "NSDictionary", "+dictionaryWithContentsOfFile:", d_withContentsOfFile },
    { "NSDictionary", "-copy", d_copy },
    { "NSDictionary", "-mutableCopy", d_mutableCopy },
    { "NSArray", "-initWithObjects:", a_initWithObjects },
    { "NSArray", "-initWithObjects:count:", a_initWithObjectsCount },
    { "NSArray", "-initWithArray:", a_initWithArray },
    { "NSArray", "+arrayWithArray:", a_withArray },
    { "NSData", "-initWithBytes:length:", dt_initWithBytes },
    { "NSData", "-initWithData:", dt_initWithData },
    { "NSData", "+dataWithData:", dt_withData },
    { "NSData", "-getBytes:length:", dt_getBytes },
    { "NSData", "-getBytes:range:", dt_getBytesRange },
    { "NSData", "-subdataWithRange:", dt_subdata },
    { "NSData", "+dataWithContentsOfFile:", dt_withContentsOfFile },
    { "NSMutableData", "-appendData:", dt_appendData },
    { "NSMutableData", "-setLength:", dt_setLength },
    { "NSString", "-stringByAppendingString:", s_stringByAppendingString },
    { "NSString", "-initWithCString:encoding:", s_initWithCString },
    { "NSString", "-initWithBytesNoCopy:length:encoding:freeWhenDone:", s_initWithBytesNoCopy },
    { "NSString", "-cStringUsingEncoding:", s_cStringUsingEncoding },
    { "NSString", "-lengthOfBytesUsingEncoding:", s_lengthOfBytes },
    { "NSString", "+stringWithCString:encoding:", s_stringWithCString },
    { "NSString", "-stringByPaddingToLength:withString:startingAtIndex:", s_pad },
    { "NSDictionary", "-enumerateKeysAndObjectsUsingBlock:", d_enumerate },
    { "NSDictionary", "-allKeysForObject:", d_allKeysForObject },
    { "NSLocale", "-objectForKey:", loc_objectForKey },
    { "NSLocale", "-localeIdentifier", loc_identifier },
    { "NSDictionary", "+dictionary", d_dictionary },
    { "NSDictionary", "+dictionaryWithCapacity:", d_dictionary },
    { "NSDictionary", "+dictionaryWithObjectsAndKeys:", d_withObjectsAndKeys },
    { "NSDictionary", "+dictionaryWithObject:forKey:", d_withObjectForKey },
    { "NSDictionary", "+dictionaryWithObjects:forKeys:count:", d_withObjectsForKeysCount },
    { "NSDictionary", "-init", m_self },
    { "NSDictionary", "-initWithCapacity:", m_self },
    { "NSDictionary", "-objectForKey:", d_objectForKey },
    { "NSDictionary", "-objectForKeyedSubscript:", d_objectForKey },
    { "NSDictionary", "-count", d_count },
    { "NSDictionary", "-allKeys", d_allKeys },
    { "NSDictionary", "-allValues", d_allValues },
    { "NSDictionary", "-keyEnumerator", d_keyEnumerator },
    { "NSEnumerator", "-nextObject", e_nextObject },
    { "NSEnumerator", "-allObjects", e_allObjects },
    { "NSMutableDictionary", "-setObject:forKey:", d_setObjectForKey },
    { "NSMutableDictionary", "-setObject:forKeyedSubscript:", d_setObjectForKey },
    { "NSMutableDictionary", "-removeObjectForKey:", d_removeObjectForKey },
    { "NSMutableDictionary", "-addEntriesFromDictionary:", d_addEntries },

    { "NSData", "+dataWithBytes:length:", dt_withBytes },
    { "NSData", "+dataWithLength:", dt_withLength },
    { "NSData", "-length", dt_length },
    { "NSData", "-bytes", dt_bytes },
    { "NSMutableData", "-appendBytes:length:", dt_appendBytes },
    { "NSMutableData", "-mutableBytes", dt_bytes },

    { "NSDate", "+date", dd_date },
    { "NSDate", "-timeIntervalSince1970", dd_since1970 },

    { "NSNull", "+null", nu_null },
};

/* A host class instance is {isa, payload}; give each class the room it needs. */
static void size_class(const char *name, uint32_t size)
{
    ios_objc_set_instance_size(name, size);
}

void ios_foundation_init(void)
{
    ios_objc_add_methods(methods, sizeof methods / sizeof *methods);
    ios_objc_core_methods();
    static const char *const names[] = { "_NSLog", "_NSStringFromClass", "_NSClassFromString" };
    static const ios_host_fn fns[] = { f_NSLog, f_NSStringFromClass, f_NSClassFromString };
    ios_host_add_functions(names, fns, 3);
    ios_host_set_object_formatter(describe);
    ios_host_add_functions(cf_names, cf_fns, sizeof cf_names / sizeof *cf_names);
    ios_host_set_string_maker(persistent_string);
    size_class("NSString", 16); size_class("NSMutableString", 16);
    size_class("__NSCFConstantString", 16);
    size_class("NSSet", 8); size_class("NSMutableSet", 8); size_class("NSNumber", 8); size_class("NSArray", 8); size_class("NSMutableArray", 8);
    size_class("NSDictionary", 8); size_class("NSMutableDictionary", 8);
    size_class("NSData", 8); size_class("NSMutableData", 8);
    size_class("NSEnumerator", 8); size_class("NSDate", 8); size_class("NSNull", 8);
    cls_string = ios_objc_class("NSString"); cls_mstring = ios_objc_class("NSMutableString");
    cls_array = ios_objc_class("NSArray"); cls_marray = ios_objc_class("NSMutableArray");
    cls_dict = ios_objc_class("NSDictionary"); cls_mdict = ios_objc_class("NSMutableDictionary");
    cls_number = ios_objc_class("NSNumber"); cls_data = ios_objc_class("NSData");
    cls_mdata = ios_objc_class("NSMutableData"); cls_date = ios_objc_class("NSDate");
    cls_null = ios_objc_class("NSNull"); cls_enum = ios_objc_class("NSEnumerator");
    (void)cls_dict; (void)cls_mdict; (void)cls_mdata; (void)cls_date;
}

uint32_t ns_array(void) { return ios_objc_autorelease(arr_new(cls_marray)); }
void ns_array_add(uint32_t a, uint32_t o) { struct hobj *h = arr_of(a); if (h) arr_add(h, o); }
uint32_t ns_array_count(uint32_t a) { struct hobj *h = arr_of(a); return h ? h->u.arr.n : 0; }
uint32_t ns_array_at(uint32_t a, uint32_t i) { struct hobj *h = arr_of(a); return h && i < h->u.arr.n ? h->u.arr.item[i] : 0; }
uint32_t ns_dict(void) { return ios_objc_autorelease(hobj_new(K_DICT, cls_mdict)); }
void ns_dict_set(uint32_t d, uint32_t k, uint32_t v) { struct hobj *h = dict_of(d); if (h && k && v) dict_set(h, k, v); }
uint32_t ns_dict_get(uint32_t d, uint32_t k)
{
    struct hobj *h = dict_of(d);
    int i = h ? dict_index(h, k) : -1;
    return i >= 0 ? h->u.dict.val[i] : 0;
}
uint32_t ns_number_int(int64_t v) { return num_new(0, v, 0); }
int ns_is_string(uint32_t o) { return is_string(o); }

uint32_t ns_data(const void *p, uint32_t n)
{
    uint32_t d = hobj_new(K_DATA, cls_data);
    data_set(H(d), p, n);
    return ios_objc_autorelease(d);
}
const uint8_t *ns_data_bytes(uint32_t d, uint32_t *n)
{
    struct hobj *h = H(d);
    if (!h || h->kind != K_DATA) { *n = 0; return NULL; }
    *n = h->u.data.n;
    return h->u.data.p;
}

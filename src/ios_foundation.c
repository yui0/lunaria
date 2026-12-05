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
#include <iconv.h>
#include <glib.h>
#include <plist/plist.h>
#include <unistd.h>
#include <sys/stat.h>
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
extern uint32_t arm_exec_usable_size(uint32_t);
extern uint32_t arm_exec_realloc(uint32_t, uint32_t);

static inline void *gp(uint32_t va) { return arm_exec_a32_host_ptr(va); }
static inline const char *gstr(uint32_t va) { return va ? (const char *)gp(va) : ""; }

/* ---- host object table ------------------------------------------------------ */

enum kind { K_NONE, K_NUMBER, K_ARRAY, K_DICT, K_DATA, K_DATE, K_NULL, K_FILE_URL, K_CODER };

struct hobj {
    enum kind kind;
    uint32_t guest;                 /* back pointer, 0 when free */
    uint32_t pos;                   /* enumerator position */
    union {
        struct { int is_float; int64_t i; double d; } num;
        struct { uint32_t *item; uint32_t n, cap; } arr;
        struct { uint32_t *key, *val; uint32_t n, cap; } dict;
        struct { uint8_t *p; uint32_t n, cap; } data;
        struct { uint32_t path, text, host, scheme; int directory; } url;
        struct { plist_t node; struct keyed_writer *writer; struct keyed_reader *reader; } coder;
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
    char *out = malloc((size_t)n * 3 + 1), *w = out;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t c = str_char(s, i);
        if (c >= 0xd800 && c < 0xdc00 && i + 1 < n) {
            c = 0x10000 + ((c - 0xd800) << 10) + (str_char(s, ++i) - 0xdc00);
        }
        if (c < 0x80) *w++ = (char)c;
        else if (c < 0x800) { *w++ = (char)(0xc0 | c >> 6); *w++ = (char)(0x80 | (c & 63)); }
        else if (c < 0x10000) { *w++ = (char)(0xe0 | c >> 12); *w++ = (char)(0x80 | (c >> 6 & 63)); *w++ = (char)(0x80 | (c & 63)); }
        else { *w++ = (char)(0xf0 | c >> 18); *w++ = (char)(0x80 | (c >> 12 & 63));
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
    uint32_t needed=n*2+2;
    uint32_t buf=old && (flags & 0x1000) ? old : 0;
    if (!buf) buf=arm_exec_malloc(needed);
    else if (arm_exec_usable_size(buf)<needed) buf=arm_exec_realloc(buf,needed);
    if (!buf) { free(tmp); return; }
    tmp[n]=0;
    memcpy(gp(buf),tmp,needed);
    free(tmp);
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
    uint32_t obj = ios_objc_send(r[0], "alloc", 0, 0, 0);
    r[0] = ios_objc_send(obj, "init", 0, 0, 0);
}
static void m_self(uint32_t *r) { (void)r; }
static void m_class(uint32_t *r) { r[0] = ios_objc_isa(r[0]); }
static void m_retain(uint32_t *r) { ios_objc_retain(r[0]); }
static void m_release(uint32_t *r) { ios_objc_release(r, r[0]); r[0] = 0; }
static void m_autorelease(uint32_t *r) { ios_objc_autorelease(r[0]); }
static void dict_clear(struct hobj *h)
{
    while (h && h->u.dict.n) {
        uint32_t i=--h->u.dict.n;
        ios_objc_release(NULL,h->u.dict.key[i]);
        ios_objc_release(NULL,h->u.dict.val[i]);
    }
}
static void d_remove_all(uint32_t *r) { dict_clear(dict_of(r[0])); }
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
            dict_clear(h);
            free(h->u.dict.key);
            free(h->u.dict.val);
            break;
        case K_FILE_URL:
            ios_objc_release(NULL,h->u.url.path); ios_objc_release(NULL,h->u.url.text);
            ios_objc_release(NULL,h->u.url.host); ios_objc_release(NULL,h->u.url.scheme);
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
static const uint16_t *str_utf16(uint32_t obj, uint32_t len, uint16_t **storage)
{
    if (arm_exec_read32(obj + 4) & STR_UTF16) return gp(arm_exec_read32(obj + 8));
    *storage = g_try_new(uint16_t, len ? len : 1);
    if (*storage)
        for (uint32_t i = 0; i < len; i++) (*storage)[i] = str_char(obj, i);
    return *storage;
}

static char *fold_utf16_segment(const uint16_t *s, uint32_t len)
{
    char *utf8 = g_utf16_to_utf8(s, len, NULL, NULL, NULL);
    if (!utf8) return NULL;
    char *decomposed = g_utf8_normalize(utf8, -1, G_NORMALIZE_NFD);
    g_free(utf8);
    if (!decomposed) return NULL;
    char *folded = g_utf8_casefold(decomposed, -1);
    g_free(decomposed);
    char *key = g_utf8_normalize(folded, -1, G_NORMALIZE_NFD);
    g_free(folded);
    return key;
}

static void s_caseInsensitiveCompare(uint32_t *r)
{
    uint32_t na = str_length(r[0]), nb = str_length(r[2]);
    uint16_t *ta = NULL, *tb = NULL;
    const uint16_t *a = str_utf16(r[0], na, &ta), *b = str_utf16(r[2], nb, &tb);
    int cmp = 0;
    int failed = !a || !b;
    /* GLib's string operations stop at NUL, which NSString can store. */
    while (!failed) {
        uint32_t la = 0, lb = 0;
        while (la < na && a[la]) la++;
        while (lb < nb && b[lb]) lb++;
        char *ka = la ? fold_utf16_segment(a, la) : g_strdup("");
        char *kb = lb ? fold_utf16_segment(b, lb) : g_strdup("");
        failed = !ka || !kb;
        if (!failed) cmp = strcmp(ka, kb);
        g_free(ka); g_free(kb);
        if (failed || cmp) break;
        if (la == na || lb == nb) {
            cmp = (lb == nb) - (la == na);
            break;
        }
        a += la + 1; na -= la + 1;
        b += lb + 1; nb -= lb + 1;
    }
    g_free(ta); g_free(tb);
    if (failed) { ios_host_jump(UINT32_MAX); return; }
    r[0] = (cmp > 0) - (cmp < 0);
}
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
static void s_with_string(uint32_t *r)
{
    uint32_t src=r[2], n=str_length(src);
    uint32_t obj=ios_objc_new_object(r[0],0);
    uint32_t buf=arm_exec_malloc(n*2+2);
    if (!buf) { ios_objc_release(NULL,obj); r[0]=0; return; }
    uint16_t *out=gp(buf);
    if (arm_exec_read32(src+4)&STR_UTF16) memcpy(out,gp(arm_exec_read32(src+8)),n*2);
    else for (uint32_t i=0; i<n; i++) out[i]=str_char(src,i);
    out[n]=0;
    arm_exec_write32(obj+4,STR_FLAGS|STR_UTF16|0x1000);
    arm_exec_write32(obj+8,buf); arm_exec_write32(obj+12,n);
    r[0]=ios_objc_autorelease(obj);
}
static void s_init_capacity(uint32_t *r)
{
    uint32_t capacity=r[2];
    if (capacity>(UINT32_MAX-2)/2) capacity=0;
    uint32_t buf=arm_exec_malloc(capacity*2+2);
    if (!buf) { ios_objc_release(NULL,r[0]); r[0]=0; return; }
    *(uint16_t *)gp(buf)=0;
    arm_exec_write32(r[0]+4,STR_FLAGS|STR_UTF16|0x1000);
    arm_exec_write32(r[0]+8,buf);
    arm_exec_write32(r[0]+12,0);
}
static void s_appendString(uint32_t *r)
{
    uint32_t self=r[0], src=r[2], n=str_length(self), extra=str_length(src);
    if (!extra || (uint64_t)n+extra>(UINT32_MAX-2)/2) return;
    uint32_t buf=arm_exec_read32(self+8), needed=(n+extra+1)*2;
    uint32_t cap=buf ? arm_exec_usable_size(buf) : 0;
    if (cap<needed) {
        if (cap<=UINT32_MAX/2 && cap*2>needed) needed=cap*2;
        buf=buf ? arm_exec_realloc(buf,needed) : arm_exec_malloc(needed);
        if (!buf) return;
        arm_exec_write32(self+8,buf);
        arm_exec_write32(self+4,STR_FLAGS|STR_UTF16|0x1000);
    }
    uint16_t *out=gp(buf);
    if (arm_exec_read32(src+4)&STR_UTF16)
        memmove(out+n,gp(arm_exec_read32(src+8)),extra*2);
    else for (uint32_t i=0; i<extra; i++) out[n+i]=str_char(src,i);
    out[n+extra]=0;
    arm_exec_write32(self+12,n+extra);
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
static uint32_t string_find(uint32_t haystack,uint32_t needle)
{
    uint32_t haylen=str_length(haystack), n=str_length(needle);
    if (!n || n>haylen) return INT32_MAX;
    uint16_t *a = NULL, *b = NULL;
    const uint16_t *hay = str_utf16(haystack, haylen, &a), *sub = str_utf16(needle, n, &b);
    uint32_t pos = INT32_MAX;
    if (hay && sub) {
        for (uint32_t i = 0; i <= haylen - n; i++) {
            if (memcmp(hay + i, sub, n * sizeof *sub)) continue;
            /* A match cannot begin or end inside a surrogate pair. */
            if (i && (hay[i] & 0xfc00) == 0xdc00 && (hay[i-1] & 0xfc00) == 0xd800) continue;
            uint32_t end = i + n;
            if (end < haylen && (hay[end] & 0xfc00) == 0xdc00 && (hay[end-1] & 0xfc00) == 0xd800) continue;
            pos = i;
            break;
        }
    }
    g_free(a); g_free(b);
    return pos;
}
static void s_contains(uint32_t *r) { r[0]=string_find(r[0],r[2])!=INT32_MAX; }
static void s_rangeOfString(uint32_t *r)
{
    uint32_t pos=string_find(r[0],r[2]);
    arm_exec_write32(r[12],pos);
    arm_exec_write32(r[12]+4,pos==INT32_MAX ? 0 : str_length(r[2]));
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
static void collection_enumerate(uint32_t *r)
{
    struct hobj *h=H(r[0]);
    uint32_t state=r[2], buf=r[3], cap=arm_exec_read32(r[13]);
    uint32_t pos=arm_exec_read32(state), n=0;
    if (h && (h->kind==K_ARRAY || h->kind==K_DICT)) {
        uint32_t count=h->kind==K_DICT ? h->u.dict.n : h->u.arr.n;
        const uint32_t *items=h->kind==K_DICT ? h->u.dict.key : h->u.arr.item;
        if (pos<count) {
            n=count-pos < cap ? count-pos : cap;
            memcpy(gp(buf),items+pos,(size_t)n*4);
            pos+=n;
        }
    }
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
static void d_valueForKey(uint32_t *r)
{
    uint32_t key = r[2];
    if (!key || !str_length(key) || str_char(key, 0) != '@') {
        d_objectForKey(r);
        return;
    }
    char *name = ns_utf8(key);
    uint32_t value = ios_objc_send(r[0], name + 1, 0, 0, 0);
    r[0] = !strcmp(name + 1, "count") ? ns_number_int(value) : value;
    free(name);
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
static void d_set_value(uint32_t *r)
{
    if (r[2]) d_setObjectForKey(r);
    else {
        uint32_t args[]={r[0],0,r[3]};
        d_removeObjectForKey(args);
    }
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
struct sort_keys_context { struct hobj *dict; uint32_t selector; };
static gint dict_compare_values(gconstpointer a, gconstpointer b, gpointer context)
{
    struct sort_keys_context *c=context;
    uint32_t *values=c->dict->u.dict.val;
    return (int32_t)ios_objc_send_sel(values[*(const uint32_t *)a],c->selector,values[*(const uint32_t *)b],0);
}
static void d_sorted_keys(uint32_t *r)
{
    struct sort_keys_context c={dict_of(r[0]), r[2]};
    uint32_t result=arr_new(cls_array);
    if (c.dict && c.dict->u.dict.n) {
        uint32_t n=c.dict->u.dict.n;
        GArray *indices=g_array_sized_new(FALSE,FALSE,sizeof(uint32_t),n);
        for (uint32_t i=0; i<n; i++) g_array_append_val(indices,i);
        g_array_sort_with_data(indices,dict_compare_values,&c);
        for (uint32_t i=0; i<n; i++) arr_add(H(result),c.dict->u.dict.key[g_array_index(indices,uint32_t,i)]);
        g_array_free(indices,TRUE);
    }
    r[0]=ios_objc_autorelease(result);
}
static void n_compare(uint32_t *r)
{
    struct hobj *a=H(r[0]), *b=H(r[2]);
    long double x=a->u.num.is_float ? (long double)a->u.num.d : (long double)a->u.num.i;
    long double y=b->u.num.is_float ? (long double)b->u.num.d : (long double)b->u.num.i;
    r[0]=(x>y)-(x<y);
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

static void dt_empty(uint32_t *r) { r[0]=ios_objc_autorelease(hobj_new(K_DATA,r[0])); }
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
static int string_to_buffer(uint32_t obj,uint32_t dst,uint32_t capacity,const char *encoding)
{
    if (!dst || !capacity || !encoding) return 0;
    uint32_t flags=arm_exec_read32(obj+4);
    size_t bytes=(size_t)str_length(obj)*((flags & STR_UTF16) ? 2 : 1);
    char *src=gp(arm_exec_read32(obj+8)), *out=gp(dst);
    size_t remaining=capacity-1;
    iconv_t conv=iconv_open(encoding,(flags & STR_UTF16) ? "UTF-16LE" : "ISO-8859-1");
    if (conv==(iconv_t)-1) return 0;
    int ok=iconv(conv,&src,&bytes,&out,&remaining)!=(size_t)-1;
    if (ok) *out=0;
    iconv_close(conv);
    return ok;
}
static void cf_string_fastest(uint32_t *r)
{
    r[0]=(arm_exec_read32(r[0]+4)&STR_UTF16) ? 0x100 : 0x201;
}
static void cf_string_get_cstring(uint32_t *r)
{
    const char *encoding=NULL;
    switch (r[3]) {
    case 0: encoding="MACINTOSH"; break;
    case 0x100: case 0x14000100: encoding="UTF-16LE"; break;
    case 0x10000100: encoding="UTF-16BE"; break;
    case 0x201: encoding="ISO-8859-1"; break;
    case 0x600: encoding="ASCII"; break;
    case 0x8000100: encoding="UTF-8"; break;
    }
    r[0]=string_to_buffer(r[0],r[1],r[2],encoding);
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
static void s_url_escape(uint32_t *r)
{
    const char *encoding;
    switch (r[2]) {
    case 1: encoding = "ASCII"; break;
    case 4: encoding = "UTF-8"; break;
    case 5: encoding = "ISO-8859-1"; break;
    case 8: encoding = "SHIFT_JIS"; break;
    case 10: encoding = "UTF-16"; break;
    case 12: encoding = "WINDOWS-1252"; break;
    default: r[0] = 0; return;
    }
    char *source = ns_utf8(r[0]);
    gsize size;
    char *bytes = g_convert(source, -1, encoding, "UTF-8", NULL, &size, NULL);
    free(source);
    if (!bytes) { r[0] = 0; return; }
    char *escaped = g_uri_escape_bytes((const guint8 *)bytes, size, ":/?@&=+$,;!*'()~-._");
    r[0] = ns_string(escaped);
    g_free(escaped); g_free(bytes);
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
static void f_NSTemporaryDirectory(uint32_t *r)
{
    char path[1024];
    snprintf(path, sizeof path, "%s/tmp/", ios_host_data_virtual());
    r[0] = ns_string(path);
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
static uint32_t uuid_from_bytes(const unsigned char bytes[16])
{
    uint32_t uuid=ios_objc_new_object(ios_objc_class("__NSCFUUID"),0);
    if (uuid) memcpy(gp(uuid+4),bytes,16);
    return uuid;
}
static void cf_uuid_create(uint32_t *r)
{
    unsigned char bytes[16];
    if (getentropy(bytes,sizeof bytes)) { r[0]=0; return; }
    bytes[6]=(bytes[6]&15)|0x40;
    bytes[8]=(bytes[8]&63)|0x80;
    r[0]=uuid_from_bytes(bytes);
}
static void cf_uuid_from_bytes(uint32_t *r)
{
    unsigned char bytes[16];
    memcpy(bytes,r+1,12);
    memcpy(bytes+12,gp(r[13]),4);
    r[0]=uuid_from_bytes(bytes);
}
static void cf_uuid_get_bytes(uint32_t *r) { memcpy(gp(r[0]),gp(r[1]+4),16); }
static void cf_uuid_string(uint32_t *r)
{
    const unsigned char *bytes=gp(r[1]+4);
    char str[37], *p=str;
    static const char hex[]="0123456789ABCDEF";
    for (unsigned i=0; i<16; i++) {
        if (i==4 || i==6 || i==8 || i==10) *p++='-';
        *p++=hex[bytes[i]>>4]; *p++=hex[bytes[i]&15];
    }
    *p=0;
    r[0]=ios_objc_retain(ns_string(str));
}
static uint32_t file_url(uint32_t cls, const char *name, int directory);
static void cf_url_from_fs(uint32_t *r)
{
    int32_t length = (int32_t)r[2];
    if (!r[1] || length <= 0 || length >= 1024) { r[0] = 0; return; }
    char path[1024];
    memcpy(path, gp(r[1]), (size_t)length);
    path[length] = 0;
    r[0] = ios_objc_retain(file_url(ios_objc_class("NSURL"), path, r[3] != 0));
}
static const char *const cf_names[] = {
    "_CFURLCreateFromFileSystemRepresentation", "_CFStringGetFastestEncoding",
    "_CFUUIDCreate", "_CFUUIDCreateFromUUIDBytes", "_CFUUIDGetUUIDBytes", "_CFUUIDCreateString",
    "_CFRetain", "_CFRelease", "_CFEqual", "_CFHash", "_CFMakeCollectable", "_CFDictionaryCreateMutable",
    "_CFDictionarySetValue", "_CFDictionaryGetValue", "_CFDictionaryGetCount", "_CFDictionaryRemoveValue",
    "_CFDictionaryContainsValue", "_CFDictionaryGetKeysAndValues", "_CFArrayGetCount", "_CFArrayGetValueAtIndex",
    "_CFArrayGetValues", "_CFNumberCreate", "_CFNumberGetValue", "_CFDataCreate", "_CFDataCreateMutable",
    "_CFDataCreateWithBytesNoCopy", "_CFDataGetMutableBytePtr", "_CFDataSetLength", "_CFStringCreateWithBytes",
    "_CFStringCreateWithBytesNoCopy", "_CFStringCreateWithCharacters", "_CFStringGetLength",
    "_CFStringAppendCharacters", "_CFStringGetCString", "_CFStringGetCStringPtr", "_CFStringGetBytes",
    "_CFStringGetMaximumSizeForEncoding", "_CFRunLoopGetCurrent", "_CFURLCreateStringByAddingPercentEscapes",
    "_objc_copyStruct", "_NSSelectorFromString", "_NSStringFromSelector", "_NSLogv", "_NSSearchPathForDirectoriesInDomains", "_NSTemporaryDirectory",
};
static const ios_host_fn_t cf_fns[] = {
    cf_url_from_fs, cf_string_fastest,
    cf_uuid_create, cf_uuid_from_bytes, cf_uuid_get_bytes, cf_uuid_string,
    cf_retain, cf_release, cf_equal, cf_hash, cf_identity, cf_dict_create_mutable,
    cf_dict_set, cf_dict_get, cf_dict_count, cf_dict_remove, cf_dict_contains_value, cf_dict_keys_values,
    cf_array_count, cf_array_at, cf_array_values, cf_number_create, cf_number_get, cf_data_create,
    cf_data_create_mutable, cf_data_create, cf_data_bytes, cf_data_set_length, cf_string_create_bytes,
    cf_string_create_bytes, cf_string_create_chars, cf_string_length, cf_string_append_chars,
    cf_string_get_cstring, cf_noop_ret0, cf_string_get_bytes, cf_string_max_size, cf_runloop_current,
    cf_url_escape, f_objc_copyStruct, f_NSSelectorFromString, f_NSStringFromSelector, f_NSLogv, f_NSSearchPaths, f_NSTemporaryDirectory,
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
    uint32_t n=o ? o->u.arr.n : 0;
    for (uint32_t i=0; h && i<n; i++) arr_add(h,o->u.arr.item[i]);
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
static void s_getCString(uint32_t *r)
{
    uint32_t obj = r[0], dst = r[2], capacity = r[3];
    const char *encoding;
    switch (arm_exec_read32(r[13])) {
    case 1: encoding = "ASCII"; break;
    case 4: encoding = "UTF-8"; break;
    case 5: encoding = "ISO-8859-1"; break;
    case 8: encoding = "SHIFT_JIS"; break;
    case 9: encoding = "ISO-8859-2"; break;
    case 10: case 0x94000100: encoding = "UTF-16LE"; break;
    case 0x90000100: encoding = "UTF-16BE"; break;
    case 12: encoding = "WINDOWS-1252"; break;
    default: r[0] = 0; return;
    }
    r[0]=string_to_buffer(obj,dst,capacity,encoding);
}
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
static void collection_objectEnumerator(uint32_t *r)
{
    struct hobj *h = arr_of(r[0]);
    uint32_t e = arr_new(cls_enum);
    for (uint32_t i = 0; h && i < h->u.arr.n; i++) arr_add(H(e), h->u.arr.item[i]);
    r[0] = ios_objc_autorelease(e);
}
uint32_t ns_set(void) { return ios_objc_autorelease(arr_new(ios_objc_class("NSMutableSet"))); }
void ns_set_add(uint32_t set, uint32_t object) { uint32_t a[3] = { set, 0, object }; set_add(a); }

static uint32_t cookie_key(uint32_t props, const char *key)
{
    return ns_dict_get(props, ns_string(key));
}
static void cookie_create(uint32_t *r)
{
    uint32_t props = r[2];
    const char *required[] = { "Name", "Value", "Domain", "Path" };
    r[0] = 0;
    for (unsigned i=0; i<4; i++) {
        uint32_t s = cookie_key(props, required[i]);
        if (!is_string(s) || (i!=1 && !str_length(s))) return;
    }
    uint32_t cookie = hobj_new(K_DICT, ios_objc_class("NSHTTPCookie"));
    uint32_t args[] = {cookie,0,props};
    d_initWithDictionary(args);
    r[0] = ios_objc_autorelease(cookie);
}
static void cookie_prop(uint32_t *r)
{
    char key[64];
    snprintf(key,sizeof key,"%s",gstr(r[1]));
    key[0] -= 'a'-'A';
    r[0]=cookie_key(r[0],key);
}
static void cookie_properties(uint32_t *r) { d_copy(r); r[0]=ios_objc_autorelease(r[0]); }
static uint32_t cookie_store, stored_cookies;
static void cookie_shared(uint32_t *r)
{
    if (!cookie_store) {
        cookie_store=ios_objc_new_object(r[0],0);
        stored_cookies=arr_new(cls_marray);
    }
    r[0]=cookie_store;
}
static void cookie_set(uint32_t *r)
{
    uint32_t c=r[2];
    if (!c) return;
    struct hobj *items=arr_of(stored_cookies);
    if (!items) return;
    for (unsigned i=0; i<items->u.arr.n; i++) {
        uint32_t old=items->u.arr.item[i];
        if (obj_equal(cookie_key(old,"Name"),cookie_key(c,"Name")) &&
            obj_equal(cookie_key(old,"Domain"),cookie_key(c,"Domain")) &&
            obj_equal(cookie_key(old,"Path"),cookie_key(c,"Path"))) {
            items->u.arr.item[i]=ios_objc_retain(c);
            ios_objc_release(NULL,old);
            return;
        }
    }
    arr_add(items,c);
}
struct keyed_writer {
    plist_t objects;
    uint32_t *seen;
    size_t count, capacity;
    int failed;
};

/* Property lists are trees. Reject recursive containers instead of
 * serializing them as keyed-archive object references. */
static plist_t property_list(uint32_t obj, GSList *parents)
{
    if (!obj) return NULL;
    if (is_string(obj)) {
        char *utf=ns_utf8(obj);
        plist_t p=plist_new_string(utf);
        free(utf);
        return p;
    }
    struct hobj *h=H(obj);
    if (!h) return NULL;
    switch (h->kind) {
    case K_NUMBER: return h->u.num.is_float ? plist_new_real(h->u.num.d) : plist_new_int(h->u.num.i);
    case K_DATA: return plist_new_data((const char *)h->u.data.p,h->u.data.n);
    case K_DATE:
#ifdef LUNARIA_LEGACY_PLIST_DATE
        if (!(h->u.date >= (double)INT32_MIN + 978307200.0 &&
              h->u.date < (double)INT32_MAX + 978307201.0)) return NULL;
        return plist_new_date((int32_t)((int64_t)h->u.date - 978307200), 0);
#else
        return plist_new_unix_date((int64_t)h->u.date);
#endif
    case K_ARRAY: case K_DICT: break;
    default: return NULL;
    }
    if (g_slist_find(parents,h)) return NULL;
    GSList link={h,parents};
    int dict=h->kind==K_DICT;
    uint32_t n=dict ? h->u.dict.n : h->u.arr.n;
    plist_t result=dict ? plist_new_dict() : plist_new_array();
    for (uint32_t i=0; i<n; i++) {
        plist_t v=property_list(dict ? h->u.dict.val[i] : h->u.arr.item[i],&link);
        if (!v || (dict && !is_string(h->u.dict.key[i]))) {
            plist_free(v); plist_free(result); return NULL;
        }
        if (dict) {
            char *key=ns_utf8(h->u.dict.key[i]);
            plist_dict_set_item(result,key,v);
            free(key);
        } else plist_array_append_item(result,v);
    }
    return result;
}
plist_t ns_property_list(uint32_t obj) { return property_list(obj,NULL); }
uint32_t ns_date(double seconds)
{
    uint32_t obj=hobj_new(K_DATE,cls_date);
    H(obj)->u.date=seconds;
    return ios_objc_autorelease(obj);
}
static void archive_class(struct keyed_writer *a,plist_t node,uint32_t type)
{
        const char *name=ios_objc_class_name(type);
        plist_t cls=plist_new_dict(), chain=plist_new_array();
        for (uint32_t c=type; c; c=arm_exec_read32(c+4))
            plist_array_append_item(chain,plist_new_string(ios_objc_class_name(c)));
        plist_dict_set_item(cls, "$classes", chain);
        plist_dict_set_item(cls, "$classname", plist_new_string(name));
        plist_dict_set_item(node, "$class", plist_new_uid(plist_array_get_size(a->objects)));
        plist_array_append_item(a->objects, cls);
        /* Keep UID indices aligned across class records. */
        if (a->count == a->capacity) {
            size_t n = a->capacity * 2;
            uint32_t *items = realloc(a->seen, n * sizeof *items);
            if (items) { a->capacity = n; a->seen = items; } else a->failed = 1;
        }
        if (!a->failed) a->seen[a->count++] = 0;
}
static plist_t archive_ref(struct keyed_writer *a, uint32_t obj)
{
    if (!obj || a->failed) return plist_new_uid(0);
    for (size_t i = 0; i < a->count; i++)
        if (a->seen[i] == obj) return plist_new_uid(i + 1);
    if (a->count == a->capacity) {
        size_t n = a->capacity ? a->capacity * 2 : 16;
        uint32_t *items = realloc(a->seen, n * sizeof *items);
        if (!items) { a->failed = 1; return plist_new_uid(0); }
        a->seen = items;
        a->capacity = n;
    }
    uint32_t index = plist_array_get_size(a->objects);
    a->seen[a->count++] = obj;
    plist_array_append_item(a->objects, plist_new_string("$null"));
    plist_t node = NULL;
    struct hobj *h = H(obj);
    if (is_string(obj)) {
        char *s = ns_utf8(obj);
        node = plist_new_string(s);
        free(s);
    } else if (h && h->kind == K_NUMBER) {
        node = h->u.num.is_float ? plist_new_real(h->u.num.d) : plist_new_uint((uint64_t)h->u.num.i);
    } else if (h && h->kind == K_DATA) {
        node = plist_new_data((const char *)h->u.data.p, h->u.data.n);
    } else if (h && (h->kind == K_DICT || h->kind == K_ARRAY)) {
        int dict = h->kind == K_DICT;
        uint32_t count = dict ? h->u.dict.n : h->u.arr.n;
        plist_t values = plist_new_array();
        plist_t keys = dict ? plist_new_array() : NULL;
        node = plist_new_dict();
        for (uint32_t i = 0; i < count; i++) {
            if (dict) plist_array_append_item(keys, archive_ref(a, h->u.dict.key[i]));
            plist_array_append_item(values, archive_ref(a, dict ? h->u.dict.val[i] : h->u.arr.item[i]));
        }
        if (dict) plist_dict_set_item(node, "NS.keys", keys);
        plist_dict_set_item(node, "NS.objects", values);
        archive_class(a,node,ios_objc_isa(obj));
    } else if (h && h->kind==K_DATE) {
        node=plist_new_dict();
        plist_dict_set_item(node,"NS.time",plist_new_real(h->u.date-978307200.0));
        archive_class(a,node,cls_date);
    } else if (ios_objc_responds(ios_objc_isa(obj),ios_objc_sel("encodeWithCoder:"))) {
        node=plist_new_dict();
        uint32_t coder=hobj_new(K_CODER,ios_objc_class("NSKeyedArchiver"));
        H(coder)->u.coder.node=node;
        H(coder)->u.coder.writer=a;
        ios_objc_send(obj,"encodeWithCoder:",coder,0,0);
        ios_objc_release(NULL,coder);
        archive_class(a,node,ios_objc_isa(obj));
    } else {
        fprintf(stderr, "[foundation] unsupported keyed archive class %s\n", ios_objc_class_name(ios_objc_isa(obj)));
        a->failed = 1;
    }
    if (node) plist_array_set_item(a->objects, node, index);
    return plist_new_uid(index);
}
static char *archive_bytes(uint32_t root,uint32_t *length)
{
    struct keyed_writer a = { .objects = plist_new_array() };
    plist_array_append_item(a.objects, plist_new_string("$null"));
    plist_t doc = plist_new_dict(), top = plist_new_dict();
    plist_dict_set_item(top, "root", archive_ref(&a, root));
    plist_dict_set_item(doc, "$objects", a.objects);
    plist_dict_set_item(doc, "$top", top);
    plist_dict_set_item(doc, "$archiver", plist_new_string("NSKeyedArchiver"));
    plist_dict_set_item(doc, "$version", plist_new_uint(100000));
    char *bytes=NULL;
    if (!a.failed) plist_to_bin(doc,&bytes,length);
    plist_free(doc); free(a.seen);
    return bytes;
}
static void archive_to_data(uint32_t *r)
{
    uint32_t n=0;
    char *bytes=archive_bytes(r[2],&n);
    r[0]=bytes ? ns_data(bytes,n) : 0;
    plist_mem_free(bytes);
}
static void archive_to_file(uint32_t *r)
{
    char *name=ns_utf8(r[3]);
    uint32_t length=0;
    char *bytes=archive_bytes(r[2],&length);
    r[0]=bytes && !ios_write_file(name,bytes,length,1);
    plist_mem_free(bytes); free(name);
}
static void dt_write_file(uint32_t *r)
{
    char *name=ns_utf8(r[2]);
    struct hobj *h=H(r[0]);
    r[0]=h && !ios_write_file(name,h->u.data.p,h->u.data.n,(uint8_t)r[3]!=0);
    free(name);
}

struct keyed_reader { plist_t objects; uint32_t *cache, count; int failed; };

static uint32_t unarchive_ref(struct keyed_reader *a, plist_t ref)
{
    uint64_t i = 0;
    if (plist_get_node_type(ref) != PLIST_UID) { a->failed = 1; return 0; }
    plist_get_uid_val(ref, &i);
    if (!i || a->failed) return 0;
    if (i >= a->count) { a->failed = 1; return 0; }
    if (a->cache[i]) return a->cache[i];
    plist_t node = plist_array_get_item(a->objects, i);
    uint32_t obj = 0;
    switch (plist_get_node_type(node)) {
    case PLIST_STRING: obj = ns_string(plist_get_string_ptr(node, NULL)); break;
    case PLIST_INT: { uint64_t v; plist_get_uint_val(node, &v); obj = ns_number_int(v); break; }
    case PLIST_BOOLEAN: { uint8_t v; plist_get_bool_val(node, &v); obj = ns_number_int(v); break; }
    case PLIST_REAL: { double v; plist_get_real_val(node, &v); obj = num_new(1, 0, v); break; }
    case PLIST_DATA: {
        uint64_t len;
        const char *bytes = plist_get_data_ptr(node, &len);
        if (len <= UINT32_MAX) obj = ns_data(bytes, len);
        break;
    }
    case PLIST_DICT: {
        uint64_t cls_id = 0;
        plist_get_uid_val(plist_dict_get_item(node, "$class"), &cls_id);
        if (cls_id >= a->count) break;
        plist_t desc = plist_array_get_item(a->objects, cls_id);
        const char *name = plist_get_string_ptr(plist_dict_get_item(desc, "$classname"), NULL);
        if (!name) break;
        if (!strcmp(name,"NSDate")) {
            double t;
            plist_t time=plist_dict_get_item(node,"NS.time");
            if (plist_get_node_type(time)!=PLIST_REAL) break;
            plist_get_real_val(time,&t);
            obj=ios_objc_autorelease(hobj_new(K_DATE,cls_date));
            H(obj)->u.date=t+978307200.0;
            break;
        }
        int dict = !strcmp(name, "NSDictionary") || !strcmp(name, "NSMutableDictionary");
        if (!dict && strcmp(name, "NSArray") && strcmp(name, "NSMutableArray") &&
            strcmp(name, "NSSet") && strcmp(name, "NSMutableSet")) {
            uint32_t cls=ios_objc_class(name);
            if (!ios_objc_responds(cls,ios_objc_sel("initWithCoder:"))) break;
            uint32_t coder=hobj_new(K_CODER,ios_objc_class("NSKeyedUnarchiver"));
            H(coder)->u.coder.node=node;
            H(coder)->u.coder.reader=a;
            obj=ios_objc_send(cls,"alloc",0,0,0);
            a->cache[i]=obj;
            obj=ios_objc_autorelease(ios_objc_send(obj,"initWithCoder:",coder,0,0));
            ios_objc_release(NULL,coder);
            break;
        }
        plist_t values = plist_dict_get_item(node, "NS.objects");
        plist_t keys = plist_dict_get_item(node, "NS.keys");
        unsigned count = plist_array_get_size(values);
        if (plist_get_node_type(values) != PLIST_ARRAY || (dict &&
            (plist_get_node_type(keys) != PLIST_ARRAY || plist_array_get_size(keys) != count))) break;
        obj = ios_objc_autorelease(hobj_new(dict ? K_DICT : K_ARRAY, ios_objc_class(name)));
        a->cache[i] = obj;
        for (unsigned j = 0; j < count && !a->failed; j++) {
            uint32_t v = unarchive_ref(a, plist_array_get_item(values,j));
            if (dict) {
                uint32_t k = unarchive_ref(a, plist_array_get_item(keys,j));
                if (k && v) dict_set(H(obj), k, v); else a->failed = 1;
            } else if (v) arr_add(H(obj), v); else a->failed = 1;
        }
        break;
    }
    default: break;
    }
    if (!obj) a->failed = 1;
    return a->cache[i] = obj;
}
static char *coder_key(uint32_t obj)
{
    char *s=ns_utf8(obj);
    if (*s!='$') return s;
    char *escaped=malloc(strlen(s)+2);
    escaped[0]='$'; strcpy(escaped+1,s); free(s);
    return escaped;
}
static void coder_encode(uint32_t *r)
{
    struct hobj *c=H(r[0]);
    const char *sel=gstr(r[1]);
    plist_t v;
    uint32_t key=r[3];
    if (!strcmp(sel,"encodeObject:forKey:")) v=archive_ref(c->u.coder.writer,r[2]);
    else if (!strcmp(sel,"encodeBool:forKey:")) v=plist_new_bool((uint8_t)r[2]!=0);
    else if (!strcmp(sel,"encodeFloat:forKey:")) {
        float f; memcpy(&f,r+2,4); v=plist_new_real(f);
    } else if (!strcmp(sel,"encodeDouble:forKey:") || !strcmp(sel,"encodeInt64:forKey:")) {
        key=arm_exec_read32(r[13]);
        if (sel[6]=='D') { double d; memcpy(&d,r+2,8); v=plist_new_real(d); }
        else v=plist_new_int((int64_t)(((uint64_t)r[3]<<32)|r[2]));
    } else v=plist_new_int((int32_t)r[2]);
    char *name=coder_key(key);
    plist_dict_set_item(c->u.coder.node,name,v);
    free(name);
}
static void coder_decode(uint32_t *r)
{
    struct hobj *c=H(r[0]);
    char *key=coder_key(r[2]);
    plist_t v=plist_dict_get_item(c->u.coder.node,key);
    free(key);
    const char *sel=gstr(r[1]);
    if (!strcmp(sel,"containsValueForKey:")) { r[0]=v!=NULL; return; }
    if (!strcmp(sel,"decodeObjectForKey:")) { r[0]=v ? unarchive_ref(c->u.coder.reader,v) : 0; return; }
    int64_t n=0; double d=0;
    if (v && plist_get_node_type(v)==PLIST_REAL) plist_get_real_val(v,&d);
    else {
        if (v && plist_get_node_type(v)==PLIST_BOOLEAN) { uint8_t b; plist_get_bool_val(v,&b); n=b; }
        else if (v) plist_get_int_val(v,&n);
        d=(double)n;
    }
    if (!strcmp(sel,"decodeDoubleForKey:")) memcpy(r,&d,8);
    else if (!strcmp(sel,"decodeFloatForKey:")) { float f=d; memcpy(r,&f,4); }
    else { r[0]=n; r[1]=(uint64_t)n>>32; }
}
static uint32_t unarchive_doc(plist_t doc)
{
    uint32_t obj=0;
        struct keyed_reader a = { .objects = plist_dict_get_item(doc, "$objects") };
        a.count = plist_array_get_size(a.objects);
        a.cache = calloc(a.count, sizeof *a.cache);
        if (a.count && a.cache) {
            uint32_t root = unarchive_ref(&a, plist_dict_get_item(plist_dict_get_item(doc,"$top"), "root"));
            if (!a.failed) obj = root;
        }
        free(a.cache);
    return obj;
}
static void unarchive_from_data(uint32_t *r)
{
    uint32_t n=0;
    const uint8_t *bytes=ns_data_bytes(r[2],&n);
    plist_t doc=NULL;
    r[0]=bytes && plist_from_bin((const char *)bytes,n,&doc)==PLIST_ERR_SUCCESS ? unarchive_doc(doc) : 0;
    plist_free(doc);
}
static void unarchive_from_file(uint32_t *r)
{
    char *path = ns_utf8(r[2]), host[2048];
    plist_t doc = NULL;
    r[0] = 0;
    if (*ios_host_path(path, host, sizeof host) &&
        plist_read_from_file(host, &doc, NULL) == PLIST_ERR_SUCCESS) {
        r[0]=unarchive_doc(doc);
    }
    plist_free(doc);
    free(path);
}

static uint32_t url_parse(uint32_t cls, const char *str)
{
    char *scheme=NULL, *host=NULL, *path=NULL;
    if (strpbrk(str," \t\r\n") || !g_uri_split(str,G_URI_FLAGS_NONE,&scheme,NULL,&host,NULL,&path,NULL,NULL,NULL)) return 0;
    uint32_t obj=hobj_new(K_FILE_URL,cls);
    if (obj) {
        struct hobj *h=H(obj);
        h->u.url.text=ios_objc_retain(ns_string(str));
        h->u.url.scheme=scheme ? ios_objc_retain(ns_string(scheme)) : 0;
        h->u.url.host=host ? ios_objc_retain(ns_string(host)) : 0;
        size_t n=path ? strlen(path) : 0;
        h->u.url.directory=n && path[n-1]=='/';
        if (n>1 && h->u.url.directory) path[n-1]=0;
        h->u.url.path=n ? ios_objc_retain(ns_string(path)) : 0;
    }
    g_free(path); g_free(host); g_free(scheme);
    return ios_objc_autorelease(obj);
}
static void url_from_string(uint32_t *r)
{
    if (!is_string(r[2])) { r[0]=0; return; }
    char *s=ns_utf8(r[2]);
    r[0]=url_parse(r[0],s);
    free(s);
}
static void url_host(uint32_t *r) { r[0]=H(r[0])->u.url.host; }
static void url_scheme(uint32_t *r) { r[0]=H(r[0])->u.url.scheme; }
static void url_string(uint32_t *r) { r[0]=H(r[0])->u.url.text; }
static uint32_t file_url(uint32_t cls, const char *name, int directory)
{
    char path[1024];
    if (ios_host_absolute(name, path)) return 0;
    char *escaped=g_filename_to_uri(path,NULL,NULL);
    if (!escaped) return 0;
    char *str=directory && path[1] ? g_strconcat(escaped,"/",NULL) : g_strdup(escaped);
    uint32_t url=url_parse(cls,str);
    g_free(str); g_free(escaped);
    return url;
}
static void url_from_path(uint32_t *r)
{
    if (!is_string(r[2])) { r[0] = 0; return; }
    char *path = ns_utf8(r[2]);
    int directory;
    if (r[1] == ios_objc_sel("fileURLWithPath:") || !strcmp(gstr(r[1]), "fileURLWithPath:")) {
        struct stat st;
        char host[2048];
        size_t len = strlen(path);
        directory = (len && path[len-1] == '/') ||
            (!stat(ios_host_path(path, host, sizeof host), &st) && S_ISDIR(st.st_mode));
    } else directory = r[3] != 0;
    r[0] = file_url(r[0], path, directory);
    free(path);
}
static void url_path(uint32_t *r)
{
    struct hobj *h = H(r[0]);
    r[0] = h && h->kind == K_FILE_URL ? h->u.url.path : 0;
}
static void url_append_component(uint32_t *r)
{
    struct hobj *h = H(r[0]);
    if (!h || h->kind != K_FILE_URL || !is_string(r[2])) { r[0] = 0; return; }
    char *base = ns_utf8(h->u.url.path), *component = ns_utf8(r[2]), *path = NULL;
    r[0] = asprintf(&path, "%s/%s", base, component) < 0 ? 0 :
        file_url(ios_objc_class("NSURL"), path, r[3] != 0);
    free(path); free(base); free(component);
}
struct url_request {
    uint32_t isa, url, policy, method, body, headers, cookies;
    double timeout;
};
static void request_init(uint32_t *r)
{
    struct url_request *q=gp(r[0]);
    q->url=ios_objc_retain(r[2]); q->policy=r[3]; q->cookies=1;
    memcpy(&q->timeout,gp(r[13]),sizeof q->timeout);
    q->method=ios_objc_retain(ns_string("GET"));
}
static void request_factory(uint32_t *r)
{
    r[0]=ios_objc_new_object(r[0],0);
    request_init(r);
    if (!strcmp(gstr(r[1]),"requestWithURL:")) {
        struct url_request *q=gp(r[0]);
        q->policy=0; q->timeout=60;
    }
    r[0]=ios_objc_autorelease(r[0]);
}
static void request_property(uint32_t *r)
{
    struct url_request *q=gp(r[0]);
    const char *sel=gstr(r[1]);
    uint32_t *slot=strstr(sel,"Method") ? &q->method : strstr(sel,"Body") ? &q->body :
                   strstr(sel,"Header") ? &q->headers : &q->url;
    if (!strncmp(sel,"set",3)) {
        uint32_t value=ios_objc_retain(r[2]);
        ios_objc_release(NULL,*slot); *slot=value;
    } else r[0]=*slot;
}
static void request_cookie_policy(uint32_t *r) { r[0]=((struct url_request *)gp(r[0]))->cookies; }
static void request_set_cookie_policy(uint32_t *r) { ((struct url_request *)gp(r[0]))->cookies=(uint8_t)r[2]!=0; }
static void request_cache_policy(uint32_t *r) { r[0]=((struct url_request *)gp(r[0]))->policy; }
static void request_set_cache_policy(uint32_t *r) { ((struct url_request *)gp(r[0]))->policy=r[2]; }
static void request_dealloc(uint32_t *r)
{
    struct url_request *q=gp(r[0]);
    ios_objc_release(NULL,q->url); ios_objc_release(NULL,q->method);
    ios_objc_release(NULL,q->body); ios_objc_release(NULL,q->headers);
    arm_exec_free(r[0]-8);
}
static const struct ios_method methods[] = {
    { "NSURLRequest", "-initWithURL:cachePolicy:timeoutInterval:", request_init },
    { "NSURLRequest", "+requestWithURL:", request_factory },
    { "NSURLRequest", "+requestWithURL:cachePolicy:timeoutInterval:", request_factory },
    { "NSURLRequest", "-dealloc", request_dealloc },
    { "NSURLRequest", "-URL", request_property },
    { "NSURLRequest", "-HTTPMethod", request_property },
    { "NSURLRequest", "-HTTPBody", request_property },
    { "NSURLRequest", "-allHTTPHeaderFields", request_property },
    { "NSURLRequest", "-HTTPShouldHandleCookies", request_cookie_policy },
    { "NSMutableURLRequest", "-setHTTPShouldHandleCookies:", request_set_cookie_policy },
    { "NSURLRequest", "-cachePolicy", request_cache_policy },
    { "NSMutableURLRequest", "-setCachePolicy:", request_set_cache_policy },
    { "NSMutableURLRequest", "-setURL:", request_property },
    { "NSMutableURLRequest", "-setHTTPMethod:", request_property },
    { "NSMutableURLRequest", "-setHTTPBody:", request_property },
    { "NSMutableURLRequest", "-setAllHTTPHeaderFields:", request_property },
    { "NSHTTPCookie", "+cookieWithProperties:", cookie_create },
    { "NSHTTPCookie", "-properties", cookie_properties },
    { "NSHTTPCookie", "-name", cookie_prop },
    { "NSHTTPCookie", "-value", cookie_prop },
    { "NSHTTPCookie", "-domain", cookie_prop },
    { "NSHTTPCookie", "-path", cookie_prop },
    { "NSHTTPCookieStorage", "+sharedHTTPCookieStorage", cookie_shared },
    { "NSHTTPCookieStorage", "-setCookie:", cookie_set },
    { "NSKeyedUnarchiver", "+unarchiveObjectWithFile:", unarchive_from_file },
    { "NSKeyedUnarchiver", "+unarchiveObjectWithData:", unarchive_from_data },
    { "NSKeyedArchiver", "-encodeObject:forKey:", coder_encode },
    { "NSKeyedUnarchiver", "-decodeObjectForKey:", coder_decode },
    { "NSKeyedArchiver", "-encodeBool:forKey:", coder_encode },
    { "NSKeyedUnarchiver", "-decodeBoolForKey:", coder_decode },
    { "NSKeyedArchiver", "-encodeInt:forKey:", coder_encode },
    { "NSKeyedUnarchiver", "-decodeIntForKey:", coder_decode },
    { "NSKeyedArchiver", "-encodeInteger:forKey:", coder_encode },
    { "NSKeyedUnarchiver", "-decodeIntegerForKey:", coder_decode },
    { "NSKeyedArchiver", "-encodeInt64:forKey:", coder_encode },
    { "NSKeyedUnarchiver", "-decodeInt64ForKey:", coder_decode },
    { "NSKeyedArchiver", "-encodeFloat:forKey:", coder_encode },
    { "NSKeyedUnarchiver", "-decodeFloatForKey:", coder_decode },
    { "NSKeyedArchiver", "-encodeDouble:forKey:", coder_encode },
    { "NSKeyedUnarchiver", "-decodeDoubleForKey:", coder_decode },
    { "NSKeyedUnarchiver", "-containsValueForKey:", coder_decode },
    { "NSKeyedArchiver", "+archivedDataWithRootObject:", archive_to_data },
    { "NSKeyedArchiver", "+archiveRootObject:toFile:", archive_to_file },
    { "NSURL", "+fileURLWithPath:", url_from_path },
    { "NSURL", "+fileURLWithPath:isDirectory:", url_from_path },
    { "NSURL", "+URLWithString:", url_from_string },
    { "NSURL", "-host", url_host },
    { "NSURL", "-scheme", url_scheme },
    { "NSURL", "-absoluteString", url_string },
    { "NSURL", "-path", url_path },
    { "NSURL", "-URLByAppendingPathComponent:isDirectory:", url_append_component },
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
    { "NSError", "-copy", m_retain },
    { "NSError", "-copyWithZone:", m_retain },
    { "NSDate", "-copy", m_retain },
    { "NSDate", "-copyWithZone:", m_retain },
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
    { "NSString", "+stringWithString:", s_with_string },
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
    { "NSString", "-fileSystemRepresentation", s_UTF8String },
    { "NSString", "-length", s_length },
    { "NSString", "-characterAtIndex:", s_characterAtIndex },
    { "NSString", "-caseInsensitiveCompare:", s_caseInsensitiveCompare },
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
    { "NSString", "-containsString:", s_contains },
    { "NSString", "-rangeOfString:", s_rangeOfString },
    { "NSString", "-stringByAddingPercentEscapesUsingEncoding:", s_url_escape },
    { "NSString", "-dataUsingEncoding:", s_dataUsingEncoding },
    { "NSString", "-compare:", s_compare },
    { "NSString", "-copy", s_copy },
    { "NSString", "-mutableCopy", s_mutableCopy },
    { "NSString", "-description", m_retain },
    { "NSMutableString", "-initWithCapacity:", s_init_capacity },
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
    { "NSNumber", "-unsignedLongLongValue", n_longLong },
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
    { "NSArray", "-objectEnumerator", collection_objectEnumerator },
    { "NSArray", "-objectAtIndex:", a_objectAtIndex },
    { "NSArray", "-objectAtIndexedSubscript:", a_objectAtIndex },
    { "NSArray", "-lastObject", a_lastObject },
    { "NSArray", "-firstObject", a_firstObject },
    { "NSArray", "-containsObject:", a_contains },
    { "NSArray", "-copy", a_copy },
    { "NSArray", "-mutableCopy", a_mutableCopy },
    { "NSArray", "-countByEnumeratingWithState:objects:count:", collection_enumerate },
    { "NSMutableArray", "-addObject:", a_addObject },
    { "NSMutableArray", "-removeObjectAtIndex:", a_removeAtIndex },
    { "NSMutableArray", "-replaceObjectAtIndex:withObject:", a_replace },
    { "NSMutableArray", "-addObjectsFromArray:", a_initWithArray },
    { "NSMutableArray", "-removeAllObjects", a_removeAll },
    { "NSMutableArray", "-insertObject:atIndex:", a_insert },

    { "NSSet", "+alloc", alloc_array }, { "NSSet", "+set", set_set }, { "NSSet", "+setWithArray:", set_withArray },
    { "NSSet", "-init", m_self }, { "NSSet", "-count", a_count }, { "NSSet", "-anyObject", set_anyObject },
    { "NSSet", "-allObjects", set_allObjects }, { "NSSet", "-containsObject:", a_contains },
    { "NSSet", "-objectEnumerator", collection_objectEnumerator },
    { "NSSet", "-countByEnumeratingWithState:objects:count:", collection_enumerate },
    { "NSMutableSet", "-addObject:", set_add },
    { "NSArray", "+allocWithZone:", alloc_array }, { "NSDictionary", "+allocWithZone:", alloc_dict },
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
    { "NSString", "-getCString:maxLength:encoding:", s_getCString },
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
    { "NSDictionary", "-valueForKey:", d_valueForKey },
    { "NSDictionary", "-objectForKeyedSubscript:", d_objectForKey },
    { "NSDictionary", "-count", d_count },
    { "NSDictionary", "-allKeys", d_allKeys },
    { "NSDictionary", "-allValues", d_allValues },
    { "NSNumber", "-compare:", n_compare },
    { "NSDictionary", "-keysSortedByValueUsingSelector:", d_sorted_keys },
    { "NSDictionary", "-countByEnumeratingWithState:objects:count:", collection_enumerate },
    { "NSDictionary", "-keyEnumerator", d_keyEnumerator },
    { "NSEnumerator", "-nextObject", e_nextObject },
    { "NSEnumerator", "-allObjects", e_allObjects },
    { "NSMutableDictionary", "-setObject:forKey:", d_setObjectForKey },
    { "NSMutableDictionary", "-setObject:forKeyedSubscript:", d_setObjectForKey },
    { "NSMutableDictionary", "-setValue:forKey:", d_set_value },
    { "NSMutableDictionary", "-removeAllObjects", d_remove_all },
    { "NSMutableDictionary", "-removeObjectForKey:", d_removeObjectForKey },
    { "NSMutableDictionary", "-addEntriesFromDictionary:", d_addEntries },

    { "NSData", "-writeToFile:atomically:", dt_write_file },
    { "NSData", "+data", dt_empty },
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
    size_class("NSKeyedArchiver",8); size_class("NSKeyedUnarchiver",8);
    size_class("__NSCFUUID", 20); size_class("NSURLRequest", sizeof(struct url_request)); size_class("NSMutableURLRequest", sizeof(struct url_request));
    size_class("NSHTTPCookie", 8); size_class("NSURL", 8); size_class("NSEnumerator", 8); size_class("NSDate", 8); size_class("NSNull", 8);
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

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
#include "lunaria_os.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <iconv.h>
#include <glib.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/time.h>

#include "ios_host.h"
#include "luna_unicode.h"
#include "ios_objc.h"


static inline void *gp(ios_va va) { return ios_gp(va); }

/* A host object's own fields follow its isa, one guest word apart. */
#define W (ios_guest64 ? 8u : 4u)
#define F1 (W)
#define F2 (2 * W)
#define F3 (3 * W)
static inline const char *gstr(ios_va va) { return va ? (const char *)gp(va) : ""; }

/* ---- host object table ------------------------------------------------------ */

enum kind { K_NONE, K_NUMBER, K_ARRAY, K_DICT, K_DATA, K_DATE, K_NULL, K_FILE_URL, K_CODER, K_CSET, K_PRED, K_SCANNER, K_EXCEPTION };

struct hobj {
    enum kind kind;
    ios_va guest;                 /* back pointer, 0 when free */
    ios_va pos;                   /* enumerator position */
    union {
        struct { int is_float; int64_t i; double d; } num;
        struct { ios_va *item; ios_va n, cap, small[2]; } arr;
        struct { ios_va *key, *val; uint32_t n, cap; ios_va small[2]; } dict;
        struct { uint8_t *p; ios_va n, cap, guest; } data;
        struct { ios_va path, text, host, scheme; int directory; } url;
        struct { plist_t node; struct keyed_writer *writer; struct keyed_reader *reader; } coder;
        double date;
    } u;
};

static struct hobj **objs;
static ios_va obj_count, obj_cap;
static ios_va *obj_free;
static ios_va obj_free_n, obj_free_cap;

static struct hobj *H(ios_va obj)
{
    if (!obj) return NULL;
    ios_va h = ios_rd32(obj +F1);
    return h && h < obj_count && objs[h] && objs[h]->guest == obj ? objs[h] : NULL;
}

static void arr_init(struct hobj *h)
{
    h->u.arr.item = h->u.arr.small;
    h->u.arr.cap = 2;
    h->u.arr.n = 0;
}

static void dict_init(struct hobj *h)
{
    h->u.dict.key = h->u.dict.small;
    h->u.dict.val = h->u.dict.small + 1;
    h->u.dict.cap = 1;
    h->u.dict.n = 0;
}

static ios_va hobj_new(enum kind kind, ios_va cls)
{
    ios_va obj = ios_objc_new_object(cls, 0);
    if (!obj) return 0;
    struct hobj *h = calloc(1, sizeof *h);
    h->kind = kind;
    if (kind == K_ARRAY) arr_init(h);
    if (kind == K_DICT) dict_init(h);
    h->guest = obj;
    ios_va id;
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
    ios_wr32(obj +F1, id);
    return obj;
}

/* ---- strings --------------------------------------------------------------- */

#define STR_UTF16 0x10u
#define STR_FLAGS 0x7c8u
#define STR_OWNED 0x1000u

static ios_va cls_string, cls_mstring, cls_array, cls_marray, cls_dict, cls_mdict;
static ios_va cls_enum, cls_number, cls_data, cls_mdata, cls_date, cls_null;

static int is_string(ios_va obj)
{
    return obj && ios_objc_is_kind_of(obj, "NSString");
}

static ios_va str_length(ios_va s) { return ios_rd32(s + F3); }

static ios_va str_char(ios_va s, ios_va i)
{
    ios_va flags = ios_rd32(s +F1), data = ios_rdp(s +F2);
    return flags & STR_UTF16 ? *(uint16_t *)gp(data + 2 * i) : *(uint8_t *)gp(data + i);
}

/* Borrow the backing store, without widening Latin-1 literals. */
struct str_view {
    const uint8_t *bytes;
    const uint16_t *units;
};

static struct str_view str_view_of(ios_va s)
{
    const void *data = gp(ios_rdp(s + F2));
    if (ios_rd32(s + F1) & STR_UTF16) return (struct str_view){.units = data};
    return (struct str_view){.bytes = data};
}

static inline uint16_t str_unit(struct str_view v, size_t i)
{
    return v.units ? v.units[i] : v.bytes[i];
}

struct str_reader {
    struct str_view view;
    size_t index, length;
};

static struct str_reader str_reader(ios_va s)
{
    static const uint8_t missing[] = "(null)";
    if (!s) return (struct str_reader){.view.bytes = missing, .length = sizeof missing - 1};
    struct str_reader reader = {.length = str_length(s)};
    if (reader.length) reader.view = str_view_of(s);
    return reader;
}

static inline uint32_t str_decode_pair(uint32_t c, struct str_reader *reader)
{
    if (c >= 0xd800 && c < 0xdc00 && reader->index < reader->length) {
        uint32_t low = reader->view.units[reader->index];
        if (low >= 0xdc00 && low < 0xe000) {
            ++reader->index;
            return 0x10000 + ((c - 0xd800) << 10) + low - 0xdc00;
        }
    }
    return c;
}

static inline uint32_t str_read_codepoint(struct str_reader *reader)
{
    if (reader->index == reader->length) return 0;
    size_t i = reader->index++;
    if (reader->view.bytes) return reader->view.bytes[i];
    return str_decode_pair(reader->view.units[i], reader);
}

/* The caller owns any trailing NUL. */
static size_t str_encode_utf8(ios_va s, char *out, size_t capacity)
{
    struct str_reader reader = str_reader(s);
    size_t used = 0;
    while (reader.index < reader.length) {
        size_t i = reader.index++;
        uint32_t c = str_unit(reader.view, i);
        if (c < 0x80) {
            if (used == capacity) break;
            out[used++] = (char)c;
            continue;
        }
        c = str_decode_pair(c, &reader);
        size_t width = 2 + (c >= 0x800) + (c >= 0x10000);
        if (width > capacity - used) break;
        static const uint8_t lead[] = {0, 0, 0xc0, 0xe0, 0xf0};
        for (size_t j = width - 1; j; --j) {
            out[used + j] = (char)(0x80 | (c & 63));
            c >>= 6;
        }
        out[used] = (char)(lead[width] | c);
        used += width;
    }
    return used;
}

static size_t str_utf8_length(ios_va s)
{
    size_t n = str_length(s), bytes = n;
    if (!n) return 0;
    struct str_view v = str_view_of(s);
    if (v.bytes) {
        for (size_t i = 0; i < n; ++i) bytes += v.bytes[i] >= 0x80;
    } else {
        for (size_t i = 0; i < n; ++i) {
            uint16_t c = v.units[i];
            bytes += (c >= 0x80) + (c >= 0x800);
            /* A pair takes four bytes instead of two three-byte units. */
            if ((c & 0xfc00) == 0xdc00 && i && (v.units[i-1] & 0xfc00) == 0xd800) bytes -= 2;
        }
    }
    return bytes;
}

/* Use caller storage for short-lived UTF-8, or return an owned string. */
static char *str_utf8_buffer(ios_va s, char *local, size_t capacity)
{
    size_t n = s ? str_utf8_length(s) : sizeof "(null)" - 1;
    char *out = n < capacity ? local : malloc(n + 1);
    if (out) out[str_encode_utf8(s, out, n)] = 0;
    return out;
}

char *ns_utf8(ios_va s)
{
    return str_utf8_buffer(s, NULL, 0);
}

/* NSString ranges count UTF-16 units. Constant strings may store Latin-1. */
#define STR_MAX_UNITS ((UINT32_MAX - 2u) / 2u)
#define STR_LOCAL_UNITS 256

static void str_copy_bytes(uint16_t *dst, const uint8_t *src, size_t n)
{
    for (size_t i = 0; i < n; ++i) dst[i] = src[i];
}

static void str_copy_view(uint16_t *dst, struct str_view view, size_t start, size_t n)
{
    if (!n) return;
    if (view.units) memmove(dst, view.units + start, n * sizeof *dst);
    else str_copy_bytes(dst, view.bytes + start, n);
}

static void str_copy_units(uint16_t *dst, ios_va src, ios_va start, ios_va n)
{
    if (n) str_copy_view(dst, str_view_of(src), start, n);
}

/* Preserve the prefix only for appends. Never resize borrowed literals. */
static uint16_t *str_reserve(ios_va s, ios_va prefix, ios_va extra)
{
    if (prefix > STR_MAX_UNITS || extra > STR_MAX_UNITS - prefix) return NULL;
    ios_va needed = (prefix + extra + 1) * 2;
    uint32_t flags = ios_rd32(s + F1);
    ios_va buf = (flags & STR_OWNED) ? ios_rdp(s + F2) : 0;
    ios_va cap = buf ? ios_usable_size(buf) : 0;
    if (cap < needed) {
        if (prefix && cap <= UINT32_MAX / 2 && cap * 2 > needed) needed = cap * 2;
        ios_va grown = buf ? ios_realloc(buf, needed) : ios_malloc(needed);
        if (!grown) return NULL;
        if (!buf && prefix) str_copy_units(gp(grown), s, 0, prefix);
        buf = grown;
        ios_wrp(s + F2, buf);
    }
    uint16_t *out = gp(buf);
    if ((flags & STR_OWNED) && !(flags & STR_UTF16)) {
        /* Expand owned byte strings backwards so unread bytes survive. */
        const uint8_t *bytes = (const uint8_t *)out;
        for (size_t i = prefix; i; --i) out[i - 1] = bytes[i - 1];
    }
    if (!(flags & STR_OWNED) || !(flags & STR_UTF16))
        ios_wr32(s + F1, STR_FLAGS | STR_UTF16 | STR_OWNED);
    return out + prefix;
}

/* A truncated sequence still emits a single unit. Only a complete
 * four-byte sequence whose value reaches U+10000 needs a surrogate pair. */
static size_t str_decoded_length(const uint8_t *src, size_t len)
{
    size_t n = 0;
    for (size_t i = 0; i < len; ++n) {
        uint8_t c = src[i];
        if (c < 0xc0) ++i;
        else if (c < 0xe0) i += 2;
        else if (c < 0xf0) i += 3;
        else {
            if (len - i >= 4 && ((c & 7) || (src[i + 1] & 0x30))) ++n;
            i += 4;
        }
    }
    return n;
}

static size_t str_decode_utf8(const uint8_t *src, size_t len, uint16_t *out, size_t capacity)
{
    size_t n = 0;
    for (size_t i = 0; i < len && n < capacity;) {
        uint32_t c = src[i++];
        if (c < 0x80) { out[n++] = (uint16_t)c; continue; }
        if (c < 0xc0) c = 0xfffd;
        else {
            uint8_t lead = c;
            c &= lead < 0xe0 ? 31 : lead < 0xf0 ? 15 : 7;
            if (i < len) c = (c << 6) | (src[i++] & 63);
            if (lead >= 0xe0 && i < len) c = (c << 6) | (src[i++] & 63);
            if (lead >= 0xf0 && i < len) c = (c << 6) | (src[i++] & 63);
        }
        if (c >= 0x10000) {
            if (capacity - n < 2) break;
            out[n++] = (uint16_t)(0xd800 + ((c - 0x10000) >> 10));
            c = 0xdc00 + (c & 1023);
        }
        out[n++] = (uint16_t)c;
    }
    return n;
}

static int str_write_utf8(ios_va s, ios_va prefix, const char *u, size_t len)
{
    if (!s || len > SIZE_MAX / 2) return 0;
    const uint8_t *src = (const uint8_t *)u;
    uint16_t *out;
    size_t n;
    if (len <= STR_LOCAL_UNITS) {
        uint16_t local[STR_LOCAL_UNITS];
        n = str_decode_utf8(src, len, local, len);
        out = str_reserve(s, prefix, n);
        if (!out) return 0;
        memcpy(out, local, n * sizeof *out);
    } else {
        /* A mutable string may borrow input from its own allocation.
         * Preserve that input before str_reserve can move or overwrite it. */
        uint8_t *copy = NULL;
        ios_va old = (ios_rd32(s + F1) & STR_OWNED) ? ios_rdp(s + F2) : 0;
        if (old && (uintptr_t)src - (uintptr_t)gp(old) < ios_usable_size(old)) {
            copy = malloc(len);
            if (!copy) return 0;
            src = memcpy(copy, src, len);
        }
        size_t ascii = luna_ascii_prefix(src, len);
        n = ascii + str_decoded_length(src + ascii, len - ascii);
        out = str_reserve(s, prefix, n);
        if (out) {
            str_copy_bytes(out, src, ascii);
            n = ascii + str_decode_utf8(src + ascii, len - ascii, out + ascii, n - ascii);
        }
        free(copy);
        if (!out) return 0;
    }
    out[n] = 0;
    ios_wr32(s + F3, prefix + n);
    return 1;
}

static void str_set_utf8(ios_va s, const char *u, size_t len)
{
    str_write_utf8(s, 0, u, len);
}

/* Retain the one-byte layout for Latin-1 and ASCII results. */
static ios_va str_alloc_storage(ios_va cls, ios_va n, int wide)
{
    if (n > STR_MAX_UNITS) return 0;
    ios_va obj = ios_objc_new_object(cls, 0);
    if (!obj) return 0;
    size_t width = wide ? 2 : 1;
    ios_va buf = ios_malloc((n + 1) * width);
    if (!buf) { ios_objc_release(NULL, obj); return 0; }
    memset((uint8_t *)gp(buf) + n * width, 0, width);
    ios_wr32(obj + F1, STR_FLAGS | STR_OWNED | (wide ? STR_UTF16 : 0));
    ios_wrp(obj + F2, buf);
    ios_wr32(obj + F3, n);
    return obj;
}

static ios_va str_alloc_units(ios_va cls, ios_va n) { return str_alloc_storage(cls, n, 1); }
static ios_va str_alloc_ascii(ios_va n) { return str_alloc_storage(cls_string, n, 0); }

static ios_va str_new(const char *u, size_t len, ios_va cls)
{
    ios_va s = ios_objc_new_object(cls, 0);
    if (s && !str_write_utf8(s, 0, u, len)) {
        ios_objc_release(NULL, s);
        return 0;
    }
    return s;
}

ios_va ns_string(const char *utf8)
{
    return ios_objc_autorelease(str_new(utf8, strlen(utf8), cls_string));
}

static ios_va str_slice(ios_va cls, ios_va src, ios_va start, ios_va n)
{
    ios_va len = str_length(src);
    if (start > len || n > len - start) return 0;
    int wide = ios_rd32(src + F1) & STR_UTF16;
    ios_va obj = str_alloc_storage(cls, n, wide);
    if (obj && n) {
        size_t width = wide ? 2 : 1;
        memcpy(gp(ios_rdp(obj + F2)), gp(ios_rdp(src + F2) + start * width), n * width);
    }
    return obj;
}

static int str_matches(struct str_view a, ios_va start, struct str_view b, ios_va n)
{
    if (a.units && b.units) return !memcmp(a.units + start, b.units, n * 2);
    if (a.bytes && b.bytes) return !memcmp(a.bytes + start, b.bytes, n);
    const uint16_t *wide = a.units ? a.units + start : b.units;
    const uint8_t *bytes = a.bytes ? a.bytes + start : b.bytes;
    for (ios_va i = 0; i < n; ++i) if (wide[i] != bytes[i]) return 0;
    return 1;
}

static int str_at(ios_va a, ios_va start, ios_va b, ios_va n)
{
    return !n || str_matches(str_view_of(a), start, str_view_of(b), n);
}

static int inside_pair(const uint16_t *u, ios_va i)
{
    return (u[i] & 0xfc00) == 0xdc00 && (u[i - 1] & 0xfc00) == 0xd800;
}

/* Return len when there is no nonempty match. */
static size_t str_next(const struct str_reader *src, size_t start, const struct str_reader *key)
{
    size_t len = src->length, n = key->length;
    if (!n || n > len || start > len - n) return len;
    struct str_view a = src->view, b = key->view;
    uint16_t first = str_unit(b, 0), last = str_unit(b, n - 1);
    if (a.bytes && (first > 255 || last > 255)) return len;
    /* Search for the final unit first to skip repeated prefixes. */
    for (size_t end = start + n - 1; end < len; ++end) {
        if (a.units) {
            while (end < len && a.units[end] != last) ++end;
            if (end == len) return len;
        } else if (a.bytes[end] != last) {
            const uint8_t *hit = memchr(a.bytes + end, last, len - end);
            if (!hit) return len;
            end = hit - a.bytes;
        }
        size_t i = end + 1 - n;
        if (n > 1 && str_unit(a, i) != first) continue;
        if (n > 2 && !str_matches(a, i, b, n)) continue;
        if (a.units && ((i && inside_pair(a.units, i)) ||
                        (i + n < len && inside_pair(a.units, i + n)))) continue;
        return i;
    }
    return len;
}

static int str_equal(ios_va a, ios_va b)
{
    if (a == b) return 1;
    if (!is_string(a) || !is_string(b)) return 0;
    ios_va n = str_length(a);
    return n == str_length(b) && str_at(a, 0, b, n);
}

static uint32_t str_hash(ios_va s)
{
    uint32_t h = 5381;
    ios_va n = str_length(s);
    if (!n) return h;
    const void *data = gp(ios_rdp(s + F2));
    if (ios_rd32(s + F1) & STR_UTF16) {
        const uint16_t *units = data;
        for (ios_va i = 0; i < n; ++i) h = h * 33 + units[i];
    } else {
        const uint8_t *bytes = data;
        for (ios_va i = 0; i < n; ++i) h = h * 33 + bytes[i];
    }
    return h;
}

/* ---- numbers, equality, hashing ---------------------------------------------- */

static ios_va num_new(int is_float, int64_t i, double d)
{
    ios_va n = hobj_new(K_NUMBER, cls_number);
    struct hobj *h = H(n);
    h->u.num.is_float = is_float;
    h->u.num.i = is_float ? (int64_t)d : i;
    h->u.num.d = is_float ? d : (double)i;
    return ios_objc_autorelease(n);
}

ios_va ns_number_double(double value) { return num_new(1, 0, value); }

static int is_number(ios_va o) { struct hobj *h = H(o); return h && h->kind == K_NUMBER && ios_objc_is_kind_of(o, "NSNumber"); }

static int obj_equal(ios_va a, ios_va b)
{
    if (a == b) return 1;
    if (!a || !b) return 0;
    if (is_string(a)) return str_equal(a, b);
    if (is_number(a) && is_number(b)) return H(a)->u.num.d == H(b)->u.num.d;
    return 0;
}

static uint32_t obj_hash(ios_va o)
{
    if (is_string(o)) return str_hash(o);
    if (is_number(o)) return (ios_va)H(o)->u.num.i;
    return o >> 3;
}

/* Description used by %@ and NSLog. */
static int describe(ios_va obj, char *buf, size_t cap)
{
    if (!obj) return snprintf(buf, cap, "(null)");
    if (is_string(obj)) {
        char local[128];
        char *u = str_utf8_buffer(obj, local, sizeof local);
        int n = u ? snprintf(buf, cap, "%s", u) : -1;
        if (u != local) free(u);
        return n;
    }
    if (is_number(obj)) {
        struct hobj *h = H(obj);
        return h->u.num.is_float ? snprintf(buf, cap, "%g", h->u.num.d)
                                 : snprintf(buf, cap, "%lld", (long long)h->u.num.i);
    }
    const char *cname = ios_objc_class_name(obj);          /* a class describes itself by its name */
    if (strcmp(cname, "?")) return snprintf(buf, cap, "%s", cname);
    return snprintf(buf, cap, "<%s: %#llx>", ios_objc_class_name(ios_objc_isa(obj)), (unsigned long long)obj);
}

/* ---- arrays ------------------------------------------------------------------- */

/* Two inline elements fit in the existing object union. For bulk copies
 * allocate the exact initial size, then grow geometrically on mutation. */
static int arr_reserve(struct hobj *h, ios_va extra)
{
    if (!h || extra > SIZE_MAX / sizeof(ios_va) - h->u.arr.n) return 0;
    ios_va cap = h->u.arr.n + extra;
    if (cap <= h->u.arr.cap) return 1;
    if (h->u.arr.n && cap < h->u.arr.cap * 2 && h->u.arr.cap <= SIZE_MAX / sizeof(ios_va) / 2)
        cap = h->u.arr.cap * 2;
    int small = h->u.arr.item == h->u.arr.small;
    ios_va *items = realloc(small ? NULL : h->u.arr.item, cap * sizeof *items);
    if (!items) return 0;
    if (small) memcpy(items, h->u.arr.small, h->u.arr.n * sizeof *items);
    h->u.arr.item = items;
    h->u.arr.cap = cap;
    return 1;
}

static int arr_add(struct hobj *h, ios_va item)
{
    if (!h || (h->u.arr.n == h->u.arr.cap && !arr_reserve(h, 1))) return 0;
    h->u.arr.item[h->u.arr.n++] = ios_objc_retain(item);
    return 1;
}

static void arr_extend(struct hobj *dst, const struct hobj *src, ios_va start, ios_va count)
{
    if (!src || start >= src->u.arr.n) return;
    if (count > src->u.arr.n - start) count = src->u.arr.n - start;
    if (!arr_reserve(dst, count)) return;
    /* Read the source pointer after growing: src and dst can be identical. */
    for (ios_va i = 0; i < count; ++i)
        dst->u.arr.item[dst->u.arr.n++] = ios_objc_retain(src->u.arr.item[start + i]);
}

static void arr_guest_items(struct hobj *h, ios_va guest, ios_va count)
{
    if (!arr_reserve(h, count)) return;
    for (ios_va i = 0; i < count; ++i)
        h->u.arr.item[h->u.arr.n++] = ios_objc_retain(ios_rdp(guest + W * i));
}

static ios_va arr_new(ios_va cls) { return hobj_new(K_ARRAY, cls); }
static struct hobj *arr_of(ios_va o)
{
    struct hobj *h = H(o);
    return h && h->kind == K_ARRAY ? h : NULL;
}

static ios_va arr_find(const struct hobj *h, ios_va key)
{
    for (ios_va i = 0; h && i < h->u.arr.n; ++i)
        if (obj_equal(h->u.arr.item[i], key)) return i;
    return UINT64_MAX;
}

static void arr_clear(struct hobj *h, int keep_storage)
{
    if (!h) return;
    for (ios_va i = 0; i < h->u.arr.n; ++i) ios_objc_release(NULL, h->u.arr.item[i]);
    h->u.arr.n = 0;
    if (!keep_storage && h->u.arr.item != h->u.arr.small) {
        free(h->u.arr.item);
        arr_init(h);
    }
}

/* ---- dictionaries -------------------------------------------------------------- */

/* Large dictionaries keep one filter byte per key after the value array.
 * Zero means compare normally (mutable strings, numbers and other objects). */
enum { DICT_TAG_MIN = 16 };

static uint8_t *dict_tags(struct hobj *h)
{
    return h->u.dict.cap >= DICT_TAG_MIN ? (uint8_t *)(h->u.dict.val + h->u.dict.cap) : NULL;
}

static uint8_t dict_tag(ios_va key)
{
    if (!is_string(key) || ios_objc_is_kind_of(key, "NSMutableString")) return 0;
    uint32_t hash = str_hash(key);
    return 1 + hash % 255;
}

static int dict_index(struct hobj *h, ios_va key)
{
    const uint8_t *tags = dict_tags(h);
    uint8_t tag = tags && is_string(key) ? 1 + str_hash(key) % 255 : 0;
    size_t n = h->u.dict.n;
    /* Zero tags must participate in the same order as exact tag matches. */
    if (tags && (!tag || !memchr(tags, 0, n))) {
        const uint8_t *end = tags + n;
        for (const uint8_t *p = tags; (p = memchr(p, tag, end - p)); ++p) {
            size_t i = p - tags;
            if (obj_equal(h->u.dict.key[i], key)) return (int)i;
        }
        return -1;
    }
    for (uint32_t i = 0; i < n; ++i) {
        if (tags && tags[i] && tags[i] != tag) continue;
        if (obj_equal(h->u.dict.key[i], key)) return (int)i;
    }
    return -1;
}

static int dict_reserve(struct hobj *h, size_t cap)
{
    if (cap <= h->u.dict.cap) return 1;
    if (cap > INT32_MAX || cap > SIZE_MAX / (2 * sizeof(ios_va) + 1)) return 0;
    size_t n = h->u.dict.n;
    int small = h->u.dict.key == h->u.dict.small;
    size_t bytes = 2 * cap * sizeof(ios_va) + (cap >= DICT_TAG_MIN ? cap : 0);
    ios_va *items = realloc(small ? NULL : h->u.dict.key, bytes);
    if (!items) return 0;
    /* Move the tags first: the expanded value array may overlap their old location. */
    size_t old_cap = h->u.dict.cap;
    if (old_cap >= DICT_TAG_MIN) memmove(items + 2 * cap, items + 2 * old_cap, n);
    if (small && n) items[0] = h->u.dict.small[0];
    if (n) memmove(items + cap, small ? h->u.dict.small + 1 : items + old_cap,
                   n * sizeof *items);
    h->u.dict.key = items;
    h->u.dict.val = items + cap;
    h->u.dict.cap = cap;
    uint8_t *tags = dict_tags(h);
    if (tags && old_cap < DICT_TAG_MIN)
        for (size_t i = 0; i < n; ++i) tags[i] = dict_tag(items[i]);
    return 1;
}

static void dict_set(struct hobj *h, ios_va key, ios_va val)
{
    int i = dict_index(h, key);
    if (i >= 0) {
        ios_objc_retain(val);
        ios_objc_release(NULL, h->u.dict.val[i]);
        h->u.dict.val[i] = val;
        return;
    }
    size_t n = h->u.dict.n;
    if (n == h->u.dict.cap && !dict_reserve(h, n + (n + 1) / 2)) return;
    uint8_t *tags = dict_tags(h);
    if (tags) tags[n] = dict_tag(key);
    h->u.dict.key[n] = ios_objc_retain(key);
    h->u.dict.val[n] = ios_objc_retain(val);
    ++h->u.dict.n;
}

static struct hobj *dict_of(ios_va o)
{
    struct hobj *h = H(o);
    return h && h->kind == K_DICT ? h : NULL;
}

/* ---- data ----------------------------------------------------------------------- */

/* Host-only data stays compact. Once bytes are exposed, the guest allocation
 * becomes the backing store so mutableBytes writes are visible to both sides. */
static void data_clear(struct hobj *h)
{
    if (h->u.data.guest) ios_free(h->u.data.guest);
    else free(h->u.data.p);
    memset(&h->u.data, 0, sizeof h->u.data);
}

static int data_reserve(struct hobj *h, ios_va n)
{
    if (!h || h->kind != K_DATA || n > PTRDIFF_MAX || (!ios_guest64 && n >= UINT32_MAX)) return 0;
    if (n <= h->u.data.cap) return 1;
    ios_va cap = h->u.data.cap;
    if (cap <= UINT32_MAX / 2 && cap * 2 > n) n = cap * 2;
    if (h->u.data.guest) {
        ios_va g = ios_realloc(h->u.data.guest, n);
        if (!g) return 0;
        h->u.data.guest = g;
        h->u.data.p = gp(g);
        h->u.data.cap = ios_usable_size(g);
    } else {
        uint8_t *p = realloc(h->u.data.p, n);
        if (!p) return 0;
        h->u.data.p = p;
        h->u.data.cap = n;
    }
    return 1;
}

static int data_set(struct hobj *h, const void *p, ios_va n)
{
    if (!data_reserve(h, n)) return 0;
    if (n && p) memmove(h->u.data.p, p, n);
    h->u.data.n = n;
    return 1;
}

static void data_resize(struct hobj *h, ios_va n)
{
    if (!h || h->kind != K_DATA) return;
    if (!n) { data_clear(h); return; }
    if (!data_reserve(h, n)) return;
    if (n > h->u.data.n) memset(h->u.data.p + h->u.data.n, 0, n - h->u.data.n);
    h->u.data.n = n;
}

static void data_append(struct hobj *h, const void *bytes, ios_va n)
{
    if (!h || h->kind != K_DATA || !bytes || !n) return;
    ios_va old = h->u.data.n;
    if (n > PTRDIFF_MAX - old) return;
    /* appendData:self and subranges of mutableBytes may move on growth. */
    uintptr_t offset = (uintptr_t)bytes - (uintptr_t)h->u.data.p;
    if (offset < h->u.data.cap && (offset >= old || n > old - offset)) return;
    if (!data_reserve(h, old + n)) return;
    if (offset < old) bytes = h->u.data.p + offset;
    memcpy(h->u.data.p + old, bytes, n);
    h->u.data.n = old + n;
}

/* ---- NSObject ---------------------------------------------------------------------- */

static void m_copy(ios_reg *r) { r[0] = ios_objc_send(r[0], "copyWithZone:", 0, 0, 0); }
static void m_mutableCopy(ios_reg *r) { r[0] = ios_objc_send(r[0], "mutableCopyWithZone:", 0, 0, 0); }
static void m_alloc(ios_reg *r) { r[0] = ios_objc_new_object(r[0], 0); }
static void m_new(ios_reg *r)
{
    ios_va obj = ios_objc_send(r[0], "alloc", 0, 0, 0);
    r[0] = ios_objc_send(obj, "init", 0, 0, 0);
}
static void m_self(ios_reg *r) { (void)r; }
static void m_class(ios_reg *r) { r[0] = ios_objc_isa(r[0]); }
static void m_retain(ios_reg *r) { ios_objc_retain(r[0]); }
static void m_release(ios_reg *r) { ios_objc_release(r, r[0]); }
static void m_autorelease(ios_reg *r) { ios_objc_autorelease(r[0]); }
static void dict_clear(struct hobj *h)
{
    if (!h) return;
    while (h->u.dict.n) {
        ios_va i=--h->u.dict.n;
        ios_objc_release(NULL,h->u.dict.key[i]);
        ios_objc_release(NULL,h->u.dict.val[i]);
    }
    if (h->u.dict.key != h->u.dict.small) free(h->u.dict.key);
    dict_init(h);
}
static void d_remove_all(ios_reg *r) { dict_clear(dict_of(r[0])); }
static void m_dealloc(ios_reg *r)
{
    ios_va obj = r[0];
    ios_objc_cxx_destruct(obj);
    struct hobj *h = H(obj);
    if (h && h->guest == obj && !is_string(obj)) {   /* H() verifies the back pointer */
        switch (h->kind) {
        case K_ARRAY:
            arr_clear(h, 0);
            break;
        case K_DICT:
            dict_clear(h);
            break;
        case K_FILE_URL:
            ios_objc_release(NULL,h->u.url.path); ios_objc_release(NULL,h->u.url.text);
            ios_objc_release(NULL,h->u.url.host); ios_objc_release(NULL,h->u.url.scheme);
            break;
        case K_DATA: data_clear(h); break;
        case K_CSET: ios_objc_release(NULL, h->u.url.text); break;
        case K_EXCEPTION:
            ios_objc_release(NULL,h->u.url.path); ios_objc_release(NULL,h->u.url.text); ios_objc_release(NULL,h->u.url.host);
            break;
        case K_PRED: case K_SCANNER: ios_objc_release(NULL, (ios_va)h->u.num.i); break;
        default: break;
        }
        ios_va id = ios_rd32(obj +F1);
        free(h);
        objs[id] = NULL;
        if (obj_free_n == obj_free_cap) {
            obj_free_cap = obj_free_cap ? obj_free_cap * 2 : 256;
            obj_free = realloc(obj_free, obj_free_cap * sizeof *obj_free);
        }
        obj_free[obj_free_n++] = id;
    } else if (is_string(obj) && (ios_rd32(obj +F1) & STR_OWNED)) {
        ios_free(ios_rdp(obj +F2));
    }
    ios_free(obj - (ios_guest64 ? 16u : 8u));
}
static void m_isSubclassOfClass(ios_reg *r) { r[0] = ios_objc_class_inherits(r[0], r[2]); }
static void m_isKindOfClass(ios_reg *r) { r[0] = ios_objc_is_kind_of(r[0], ios_objc_class_name(r[2])); }
static void m_yes(ios_reg *r) { r[0] = 1; }
static void m_zero(ios_reg *r) { r[0] = 0; }
static void m_isEqual(ios_reg *r) { r[0] = obj_equal(r[0], r[2]); }
static void m_hash(ios_reg *r) { r[0] = obj_hash(r[0]); }
static void m_retainCount(ios_reg *r) { r[0] = ios_rd32(r[0] - (ios_guest64 ? 16 : 8)); }
static void m_description(ios_reg *r)
{
    char buf[256];
    describe(r[0], buf, sizeof buf);
    r[0] = ns_string(buf);
}
static void m_respondsTo(ios_reg *r)
{
    r[0] = ios_objc_responds(ios_objc_isa(r[0]), r[2]);
}
static void m_instancesRespondTo(ios_reg *r) { r[0] = ios_objc_responds(r[0], r[2]); }

static void m_perform(ios_reg *r)  /* performSelector[:withObject:[withObject:]] */
{
    r[0] = ios_objc_send_sel(r[0], r[2], r[3], ios_arg(r, 4));
}

/* ---- NSString -------------------------------------------------------------------------- */

static void s_alloc(ios_reg *r) { r[0] = ios_objc_new_object(r[0], 0); ios_wr32(r[0] +F1, STR_FLAGS | STR_UTF16); }
static void s_init_utf8(ios_reg *r)
{
    ios_va self = r[0];
    const char *u = gstr(r[2]);
    if (getenv("LUNARIA_TRACE_IOS_STR")) fprintf(stderr, "[str] %.3000s\n", u);
    str_set_utf8(self, u, strlen(u));
    r[0] = self;
}
static void s_init(ios_reg *r) { r[0] = r[0]; }
static void s_stringWithUTF8(ios_reg *r)
{
    const char *u = gstr(r[2]);
    r[0] = ios_objc_autorelease(str_new(u, strlen(u), r[0] == ios_objc_class("NSMutableString") ? cls_mstring : cls_string));
}
static void s_string(ios_reg *r) { r[0] = ios_objc_autorelease(str_new("", 0, r[0])); }
/* Foundation limits formatted output to 65535 bytes. Only messages over 255 bytes
 * need heap storage. Both formatters restart from the original guest args. */
struct formatted_text {
    char local[256];
    char *text;
    size_t length;
};

static void format_release(struct formatted_text *out)
{
    if (out->text != out->local) free(out->text);
}

static bool foundation_format(struct formatted_text *out, const ios_reg *r, unsigned index, bool list)
{
    char local[128];
    char *fmt = str_utf8_buffer(r[index], local, sizeof local);
    if (!fmt) return false;
    size_t cap = sizeof out->local;
    out->text = out->local;
    int n;
    for (;;) {
        n = list ? ios_host_vformat(out->text, cap, fmt, r[index + 1])
                 : ios_host_format(out->text, cap, fmt, r, index + 1);
        if (n < 0 || (size_t)n < cap || out->text != out->local) break;
        cap = n < 65536 ? (size_t)n + 1 : 65536;
        out->text = malloc(cap);
        if (!out->text) break;
    }
    if (fmt != local) free(fmt);
    if (!out->text) return false;
    if (n < 0) {
        format_release(out);
        return false;
    }
    out->length = (size_t)n < cap ? (size_t)n : cap - 1;
    return true;
}

static void s_format_into(ios_va self, ios_va prefix, const ios_reg *r, bool list)
{
    struct formatted_text out;
    if (!foundation_format(&out, r, 2, list)) return;
    str_write_utf8(self, prefix, out.text, out.length);
    format_release(&out);
}
static void s_stringWithFormat(ios_reg *r)
{
    ios_va s = ios_objc_new_object(r[0], 0);
    s_format_into(s, 0, r, false);
    r[0] = ios_objc_autorelease(s);
}
/* There is no unwinder behind an Objective-C exception, so +raise:format: reports the reason and ends the run. */
static void exception_raise_format(ios_reg *r)
{
    struct formatted_text out;
    bool formatted = foundation_format(&out, r, 3, false);
    char *name = ns_utf8(r[2]);
    fprintf(stderr, "[ios] *** NSException %s: %s (lr=%#llx)\n", name ? name : "", formatted ? out.text : "", (unsigned long long)r[14]);
    free(name);
    if (formatted) format_release(&out);
    ios_host_jump(0xffffffffu);
}
/* Compiler-made constant literals (iOS 14+): the object lives in the app's data and has no host header, so every
 * message it does not answer goes to an ordinary collection built from it (-forwardingTargetForSelector:). */
static void constant_array_target(ios_reg *r)     /* {isa, count, objects*} */
{
    ios_va self = r[0], a = ns_array();
    for (ios_va i = 0; i < ios_rdp(self + W); i++) ns_array_add(a, ios_rdp(ios_rdp(self + 2 * W) + i * W));
    r[0] = a;
}
static void constant_dictionary_target(ios_reg *r)   /* {isa, flags, count, keys*, objects*} */
{
    ios_va self = r[0], d = ns_dict();
    for (ios_va i = 0; i < ios_rdp(self + 2 * W); i++)
        ns_dict_set(d, ios_rdp(ios_rdp(self + 3 * W) + i * W), ios_rdp(ios_rdp(self + 4 * W) + i * W));
    r[0] = d;
}
static void constant_integer_target(ios_reg *r) { r[0] = ns_number_int((int64_t)ios_rdp(r[0] + 2 * W)); }
static void constant_double_target(ios_reg *r)    /* {isa, encoding, double} */
{
    double d;
    memcpy(&d, gp(r[0] + 2 * W), 8);
    r[0] = num_new(1, 0, d);
}
static void constant_float_target(ios_reg *r)
{
    float f;
    memcpy(&f, gp(r[0] + 2 * W), 4);
    r[0] = num_new(1, 0, f);
}
/* Messages every object answers itself must reach the collection too. */
static void constant_forward_msg(ios_reg *r, void (*target)(ios_reg *), const char *sel)
{
    ios_reg t[16];
    memcpy(t, r, sizeof t);
    target(t);
    ios_va obj = t[0];
    ios_va arg = r[2];
    r[0] = ios_objc_send(obj, sel, arg, 0, 0);
}
static void constant_array_msg(ios_reg *r) { constant_forward_msg(r, constant_array_target, gstr(r[1])); }
static void constant_dict_msg(ios_reg *r) { constant_forward_msg(r, constant_dictionary_target, gstr(r[1])); }
static void constant_integer_msg(ios_reg *r) { constant_forward_msg(r, constant_integer_target, gstr(r[1])); }
static void constant_double_msg(ios_reg *r) { constant_forward_msg(r, constant_double_target, gstr(r[1])); }
static void constant_float_msg(ios_reg *r) { constant_forward_msg(r, constant_float_target, gstr(r[1])); }
static void constant_self(ios_reg *r) { (void)r; }

static int cset_has(ios_va set, ios_va c);
/* ---- NSScanner: u.num.i is the string, pos the scan location ---- */
static struct hobj *scanner_of(ios_va o) { struct hobj *h = H(o); return h && h->kind == K_SCANNER ? h : NULL; }
static void scanner_init(ios_va obj, ios_va string)
{
    struct hobj *h = H(obj);
    h->u.num.i = (int64_t)ios_objc_retain(string);
    h->pos = 0;
}
static void scan_with_string(ios_reg *r)
{
    ios_va o = hobj_new(K_SCANNER, r[0]);
    scanner_init(o, r[2]);
    r[0] = ios_objc_autorelease(o);
}
static void scan_init(ios_reg *r)
{
    ios_va o = hobj_new(K_SCANNER, ios_objc_isa(r[0]));
    scanner_init(o, r[2]);
    r[0] = o;
}
static ios_va scan_nonspace(ios_va s, ios_va i, ios_va n)
{
    if (i >= n) return i;
    struct str_view v = str_view_of(s);
    while (i < n) {
        uint16_t c = str_unit(v, i);
        if (c != ' ' && (c < 9 || c > 13)) break;
        ++i;
    }
    return i;
}
static void scan_skip(struct hobj *h)
{
    ios_va s = h->u.num.i;
    h->pos = scan_nonspace(s, h->pos, str_length(s));
}
static void scan_string(ios_reg *r)               /* scanString:intoString: */
{
    struct hobj *h = scanner_of(r[0]);
    if (!h) { r[0] = 0; return; }
    scan_skip(h);
    ios_va s = (ios_va)h->u.num.i, n = str_length(s), m = str_length(r[2]);
    if (h->pos > n || m > n - h->pos || !str_at(s, h->pos, r[2], m)) { r[0] = 0; return; }
    h->pos += m;
    if (r[3]) ios_wrp(r[3], r[2]);
    r[0] = 1;
}
static void scan_up_to_string(ios_reg *r)         /* scanUpToString:intoString: */
{
    struct hobj *h = scanner_of(r[0]);
    if (!h) { r[0] = 0; return; }
    scan_skip(h);
    ios_va s = (ios_va)h->u.num.i, from = h->pos;
    struct str_reader src = str_reader(s), key = str_reader(r[2]);
    ios_va i = str_next(&src, from, &key);
    if (i <= from) { r[0] = 0; return; }
    h->pos = i;
    if (r[3]) ios_wrp(r[3], ios_objc_autorelease(str_slice(cls_string, s, from, i - from)));
    r[0] = 1;
}
static void scan_up_to_set(ios_reg *r, int stop_in_set)
{
    struct hobj *h = scanner_of(r[0]);
    if (!h) { r[0] = 0; return; }
    if (stop_in_set) scan_skip(h);
    ios_va s = (ios_va)h->u.num.i, n = str_length(s), from = h->pos, i = from;
    while (i < n && (cset_has(r[2], str_char(s, i)) != 0) != (stop_in_set != 0)) i++;
    if (i == from) { r[0] = 0; return; }
    h->pos = i;
    if (r[3]) ios_wrp(r[3], ios_objc_autorelease(str_slice(cls_string, s, from, i - from)));
    r[0] = 1;
}
static void scan_up_to_chars(ios_reg *r) { scan_up_to_set(r, 1); }
static void scan_chars(ios_reg *r) { scan_up_to_set(r, 0); }
static void scan_number(ios_reg *r, int width, int is_double)
{
    struct hobj *h = scanner_of(r[0]);
    if (!h) { r[0] = 0; return; }
    scan_skip(h);
    ios_va s = (ios_va)h->u.num.i, n = str_length(s), i = h->pos, k = 0;
    char buf[64];
    if (i >= n) { r[0] = 0; return; }
    struct str_view v = str_view_of(s);
    uint16_t first = str_unit(v, i);
    if (first == '-' || first == '+') { buf[k++] = (char)first; ++i; }
    ios_va start = i;
    while (i < n && k < 60) {
        uint16_t c = str_unit(v, i);
        if ((c < '0' || c > '9') && !(is_double && c == '.')) break;
        buf[k++] = (char)c;
        ++i;
    }
    if (i == start) { r[0] = 0; return; }
    buf[k] = 0;
    h->pos = i;
    if (r[2]) {
        if (is_double) { double d = strtod(buf, NULL); memcpy(gp(r[2]), &d, 8); }
        else if (width == 4) ios_wr32(r[2], (uint32_t)strtol(buf, NULL, 10));
        else { int64_t v = strtoll(buf, NULL, 10); memcpy(gp(r[2]), &v, 8); }
    }
    r[0] = 1;
}
static void scan_hex(ios_reg *r, int width)
{
    struct hobj *h = scanner_of(r[0]);
    if (!h) { r[0] = 0; return; }
    scan_skip(h);
    ios_va s = (ios_va)h->u.num.i, n = str_length(s), i = h->pos;
    if (i + 1 < n && str_char(s, i) == '0' && (str_char(s, i + 1) | 32) == 'x') i += 2;
    uint64_t v = 0;
    ios_va digits = 0;
    for (; i < n; i++, digits++) {
        ios_va c = str_char(s, i);
        int d = c >= '0' && c <= '9' ? (int)(c - '0') : (c | 32) >= 'a' && (c | 32) <= 'f' ? (int)((c | 32) - 'a' + 10) : -1;
        if (d < 0) break;
        v = v << 4 | (uint64_t)d;
    }
    if (!digits) { r[0] = 0; return; }
    h->pos = i;
    if (r[2]) { if (width == 4) ios_wr32(r[2], (uint32_t)v); else memcpy(gp(r[2]), &v, 8); }
    r[0] = 1;
}
static void scan_hex_int(ios_reg *r) { scan_hex(r, 4); }
static void scan_hex_long_long(ios_reg *r) { scan_hex(r, 8); }
static void scan_int(ios_reg *r) { scan_number(r, 4, 0); }
static void scan_integer(ios_reg *r) { scan_number(r, ios_guest64 ? 8 : 4, 0); }
static void scan_long_long(ios_reg *r) { scan_number(r, 8, 0); }
static void scan_double(ios_reg *r) { scan_number(r, 8, 1); }
static void scan_at_end(ios_reg *r)
{
    struct hobj *h = scanner_of(r[0]);
    if (!h) { r[0] = 1; return; }
    ios_va s = h->u.num.i, n = str_length(s);
    r[0] = scan_nonspace(s, h->pos, n) >= n;
}
static void scan_location(ios_reg *r) { struct hobj *h = scanner_of(r[0]); r[0] = h ? h->pos : 0; }
static void scan_set_location(ios_reg *r) { struct hobj *h = scanner_of(r[0]); if (h) h->pos = r[2]; }
static void scan_get_string(ios_reg *r) { struct hobj *h = scanner_of(r[0]); r[0] = h ? (ios_va)h->u.num.i : 0; }

/* NSException keeps name, reason and userInfo (url.path, url.text, url.host). */
static void exception_fill(ios_va o, ios_va name, ios_va reason, ios_va info)
{
    struct hobj *h = H(o);
    if (!h) return;
    h->u.url.path = ios_objc_retain(name); h->u.url.text = ios_objc_retain(reason); h->u.url.host = ios_objc_retain(info);
}
static void exception_alloc(ios_reg *r) { r[0] = hobj_new(K_EXCEPTION, r[0]); }
static void exception_init(ios_reg *r)            /* initWithName:reason:userInfo: */
{
    if (!H(r[0])) { ios_va o = hobj_new(K_EXCEPTION, ios_objc_isa(r[0])); r[0] = o; }
    exception_fill(r[0], r[2], r[3], ios_arg(r, 4));
}
static void exception_with(ios_reg *r)            /* +exceptionWithName:reason:userInfo: */
{
    ios_va o = hobj_new(K_EXCEPTION, r[0]);
    exception_fill(o, r[2], r[3], ios_arg(r, 4));
    r[0] = ios_objc_autorelease(o);
}
static void exception_name(ios_reg *r) { struct hobj *h = H(r[0]); r[0] = h && h->kind == K_EXCEPTION ? h->u.url.path : 0; }
static void exception_reason(ios_reg *r) { struct hobj *h = H(r[0]); r[0] = h && h->kind == K_EXCEPTION ? h->u.url.text : 0; }
static void exception_info(ios_reg *r) { struct hobj *h = H(r[0]); r[0] = h && h->kind == K_EXCEPTION ? h->u.url.host : 0; }
static void exception_raise(ios_reg *r)
{
    struct hobj *h = H(r[0]);
    char *name = h && h->u.url.path ? ns_utf8(h->u.url.path) : strdup("?"), *why = h && h->u.url.text ? ns_utf8(h->u.url.text) : strdup("");
    fprintf(stderr, "[ios] *** NSException %s: %s (lr=%#llx)\n", name, why, (unsigned long long)r[14]);
    free(name); free(why);
    ios_host_jump(0xffffffffu);
}
static void exception_symbols(ios_reg *r) { r[0] = ns_array(); }

/* Crashlytics is Swift and cannot load; the crash reporter is a no-op object that takes every message. */
static void crashlytics_shared(ios_reg *r)
{
    static ios_va shared;
    if (!shared) shared = ios_objc_new_object(r[0], 0);
    r[0] = shared;
}
static void s_initWithFormat(ios_reg *r)
{
    s_format_into(r[0], 0, r, false);
}
static void s_initWithFormatArgs(ios_reg *r)
{
    s_format_into(r[0], 0, r, true);
}
static void s_UTF8String(ios_reg *r)
{
    size_t n = str_utf8_length(r[0]);
    ios_va g = ios_malloc(n + 1);
    if (g) {
        char *out = gp(g);
        out[str_encode_utf8(r[0], out, n)] = 0;
        ios_objc_autorelease_raw(g);
    }
    r[0] = g;
}
static void s_length(ios_reg *r) { r[0] = str_length(r[0]); }
static void s_characterAtIndex(ios_reg *r) { r[0] = str_char(r[0], r[2]); }
static void s_isEqualToString(ios_reg *r) { r[0] = str_equal(r[0], r[2]); }
static bool str_is_ascii(struct str_reader s)
{
    if (s.view.bytes) return luna_ascii_prefix(s.view.bytes, s.length) == s.length;
    for (size_t i = 0; i < s.length; ++i)
        if (s.view.units[i] >= 128) return false;
    return true;
}

static const uint16_t *str_utf16(struct str_reader s, uint16_t **storage)
{
    if (s.view.units) return s.view.units;
    *storage = g_try_new(uint16_t, s.length ? s.length : 1);
    if (*storage) str_copy_bytes(*storage, s.view.bytes, s.length);
    return *storage;
}

static char *fold_utf16_segment(const uint16_t *s, ios_va len)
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

static void s_caseInsensitiveCompare(ios_reg *r)
{
    struct str_reader lhs = str_reader(r[0]), rhs = str_reader(r[2]);
    size_t na = lhs.length, nb = rhs.length;
    /* Check both strings before comparing so invalid UTF-16 still takes
     * the Unicode error path, even after a mismatched ASCII prefix. */
    if (str_is_ascii(lhs) && str_is_ascii(rhs)) {
        for (size_t i = 0; i < na && i < nb; ++i) {
            unsigned x = str_unit(lhs.view, i), y = str_unit(rhs.view, i);
            if (x - 'A' < 26) x += 32;
            if (y - 'A' < 26) y += 32;
            if (x != y) { r[0] = (ios_va)((x > y) - (x < y)); return; }
        }
        r[0] = (ios_va)((na > nb) - (na < nb));
        return;
    }
    uint16_t *ta = NULL, *tb = NULL;
    const uint16_t *a = str_utf16(lhs, &ta), *b = str_utf16(rhs, &tb);
    int cmp = 0;
    int failed = !a || !b;
    /* GLib's string operations stop at NUL, which NSString can store. */
    while (!failed) {
        ios_va la = 0, lb = 0;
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
static void s_hasPrefix(ios_reg *r)
{
    if (!r[2]) { r[0] = 0; return; }
    ios_va len = str_length(r[0]), n = str_length(r[2]);
    r[0] = n <= len && str_at(r[0], 0, r[2], n);
}
static void s_hasSuffix(ios_reg *r)
{
    if (!r[2]) { r[0] = 0; return; }
    ios_va len = str_length(r[0]), n = str_length(r[2]);
    r[0] = n <= len && str_at(r[0], len - n, r[2], n);
}
/* Preserve non-ASCII units and embedded NULs when changing ASCII case. */
static void str_ascii_case(ios_reg *r, uint16_t first)
{
    ios_va n = str_length(r[0]);
    ios_va obj = str_slice(cls_string, r[0], 0, n);
    if (obj && n) {
        void *out = gp(ios_rdp(obj + F2));
        if (ios_rd32(obj + F1) & STR_UTF16) {
            uint16_t *units = out;
            for (size_t i = 0; i < n; ++i)
                if ((unsigned)(units[i] - first) < 26) units[i] ^= 0x20;
        } else {
            uint8_t *bytes = out;
            for (size_t i = 0; i < n; ++i)
                if ((unsigned)(bytes[i] - first) < 26) bytes[i] ^= 0x20;
        }
    }
    r[0] = ios_objc_autorelease(obj);
}
static void s_lowercase(ios_reg *r) { str_ascii_case(r, 'A'); }
static void s_uppercase(ios_reg *r) { str_ascii_case(r, 'a'); }
/* libc needs only the first token. Keep its full parsing rules for long
 * tokens and non-ASCII text, including locale-dependent decimal points. */
static char *str_number_token(ios_va s, char *local, size_t capacity)
{
    struct str_reader reader = str_reader(s);
    size_t n = 0;
    for (size_t i = 0; i < reader.length; ++i) {
        uint16_t c = str_unit(reader.view, i);
        if (!c) break;
        if (c >= 128 || n == capacity - 1) return ns_utf8(s);
        if (c == ' ' || (c >= '\t' && c <= '\r')) {
            if (n) break;
            continue;
        }
        local[n++] = (char)c;
    }
    local[n] = 0;
    return local;
}

static void s_longLongValue(ios_reg *r)
{
    char local[64];
    char *text = str_number_token(r[0], local, sizeof local);
    r[0] = text ? (ios_va)strtoll(text, NULL, 10) : 0;
    if (text != local) free(text);
}

static void s_intValue(ios_reg *r)
{
    s_longLongValue(r);
    r[0] = (ios_va)(int)r[0];
}

static double str_double(ios_va s)
{
    char local[64];
    char *text = str_number_token(s, local, sizeof local);
    double value = text ? atof(text) : 0;
    if (text != local) free(text);
    return value;
}

static void s_floatValue(ios_reg *r) { ios_ret_float(r, (float)str_double(r[0])); }
static void s_doubleValue(ios_reg *r) { ios_ret_double(r, str_double(r[0])); }
/* Append a span to a fresh result whose width is known before allocation. */
static uint8_t *str_emit(uint8_t *out, int wide, struct str_view src, size_t start, size_t n)
{
    if (!n) return out;
    if (wide) str_copy_view((uint16_t *)out, src, start, n);
    else memcpy(out, src.bytes + start, n);
    return out + n * (wide ? 2 : 1);
}

static void str_concat(ios_reg *r, uint8_t separator)
{
    struct str_reader a = str_reader(r[0]), b = str_reader(r[2]);
    size_t n = a.length;
    if (separator == '/' && (!n || str_unit(a.view, n - 1) == '/')) separator = 0;
    ios_va total = (ios_va)n + b.length + (separator != 0);
    int wide = a.view.units || b.view.units;
    ios_va obj = str_alloc_storage(cls_string, total, wide);
    if (obj) {
        uint8_t *out = str_emit(gp(ios_rdp(obj + F2)), wide, a.view, 0, n);
        if (separator) out = str_emit(out, wide, (struct str_view){.bytes = &separator}, 0, 1);
        str_emit(out, wide, b.view, 0, b.length);
    }
    r[0] = ios_objc_autorelease(obj);
}
static void s_appendPath(ios_reg *r) { str_concat(r, '/'); }
static void s_appendPathExtension(ios_reg *r) { str_concat(r, '.'); }
static void s_stringByAppendingString(ios_reg *r) { str_concat(r, 0); }
static void s_with_string(ios_reg *r)
{
    r[0] = ios_objc_autorelease(str_slice(r[0], r[2], 0, str_length(r[2])));
}
static void s_init_capacity(ios_reg *r)
{
    uint16_t *out = str_reserve(r[0], 0, r[2] <= STR_MAX_UNITS ? r[2] : 0);
    if (!out) { ios_objc_release(NULL, r[0]); r[0] = 0; return; }
    out[0] = 0;
    ios_wr32(r[0] + F3, 0);
}
static void s_appendString(ios_reg *r)
{
    ios_va self = r[0], src = r[2], n = str_length(self), extra = str_length(src);
    if (!extra) return;
    uint16_t *out = str_reserve(self, n, extra);
    if (!out) return;
    str_copy_units(out, src, 0, extra);
    out[extra] = 0;
    ios_wr32(self + F3, n + extra);
}
static void s_appendFormat(ios_reg *r)
{
    s_format_into(r[0], str_length(r[0]), r, false);
}
static void s_replace(ios_reg *r)  /* stringByReplacingOccurrencesOfString:withString: */
{
    ios_va s = r[0], from = r[2], to = r[3];
    if (!from || !to) { r[0] = 0; return; }
    struct str_reader src = str_reader(s), key = str_reader(from), replacement = str_reader(to);
    size_t len = src.length, n = key.length, m = replacement.length;
    size_t first = str_next(&src, 0, &key);
    if (first == len) {
        r[0] = ios_objc_autorelease(str_slice(cls_string, s, 0, len));
        return;
    }
    ios_va total = len;
    if (n != m) {
        for (size_t pos = first; pos < len; pos = str_next(&src, pos + n, &key)) {
            total = total - n + m;
            if (total > STR_MAX_UNITS) { r[0] = 0; return; }
        }
    }
    int wide = src.view.units || replacement.view.units;
    ios_va obj = str_alloc_storage(cls_string, total, wide);
    if (!obj) { r[0] = 0; return; }
    uint8_t *out = gp(ios_rdp(obj + F2));
    size_t start = 0;
    for (size_t pos = first; pos < len; pos = str_next(&src, start, &key)) {
        out = str_emit(out, wide, src.view, start, pos - start);
        out = str_emit(out, wide, replacement.view, 0, m);
        start = pos + n;
    }
    str_emit(out, wide, src.view, start, len - start);
    r[0] = ios_objc_autorelease(obj);
}
static void s_components(ios_reg *r)  /* componentsSeparatedByString: */
{
    ios_va s = r[0], sep = r[2];
    if (!sep) { r[0] = 0; return; }
    struct str_reader src = str_reader(s), key = str_reader(sep);
    size_t len = src.length, n = key.length;
    ios_va arr = arr_new(cls_array);
    struct hobj *h = H(arr);
    if (!h) { r[0] = 0; return; }
    for (ios_va start = 0;;) {
        ios_va end = str_next(&src, start, &key);
        ios_va piece = str_slice(cls_string, s, start, end - start);
        if (!piece) { ios_objc_release(NULL, arr); r[0] = 0; return; }
        arr_add(h, piece);
        ios_objc_release(NULL, piece);
        if (end == len) break;
        start = end + n;
    }
    r[0] = ios_objc_autorelease(arr);
}
static ios_va string_find(ios_va haystack, ios_va needle)
{
    struct str_reader src = str_reader(haystack), key = str_reader(needle);
    size_t pos = str_next(&src, 0, &key);
    return pos == src.length ? INT32_MAX : pos;
}
static void s_contains(ios_reg *r) { r[0]=string_find(r[0],r[2])!=INT32_MAX; }
static void s_rangeOfString(ios_reg *r)
{
    ios_va pos=string_find(r[0],r[2]);
    if (ios_guest64) {                          /* an NSRange fits two registers */
        r[0]=pos==INT32_MAX ? (ios_va)INT64_MAX : pos;
        r[1]=pos==INT32_MAX ? 0 : str_length(r[2]);
        return;
    }
    ios_wr32(r[12],pos);
    ios_wr32(r[12]+4,pos==INT32_MAX ? 0 : str_length(r[2]));
}
static ios_va str_utf8_data(ios_va string, int stop_at_nul)
{
    size_t n = str_utf8_length(string);
    ios_va d = hobj_new(K_DATA, cls_data);
    struct hobj *h = H(d);
    if (!data_reserve(h, n)) {
        ios_objc_release(NULL, d);
        return 0;
    }
    if (n) {
        uint8_t *bytes = h->u.data.p;
        size_t used = str_encode_utf8(string, (char *)bytes, n);
        uint8_t *nul = stop_at_nul ? memchr(bytes, 0, used) : NULL;
        h->u.data.n = nul ? (size_t)(nul - bytes) : used;
    }
    return ios_objc_autorelease(d);
}
static void s_dataUsingEncoding(ios_reg *r) { r[0] = str_utf8_data(r[0], 0); }
/* UTF-8 byte order follows code point order. Keep strcmp's NUL boundary. */
static void s_compare(ios_reg *r)
{
    struct str_reader a = str_reader(r[0]), b = str_reader(r[2]);
    uint32_t x, y;
    do {
        x = str_read_codepoint(&a);
        y = str_read_codepoint(&b);
    } while (x && x == y);
    r[0] = (ios_va)((x > y) - (x < y));
}
static void s_copy(ios_reg *r)
{
    r[0] = str_slice(cls_string, r[0], 0, str_length(r[0]));
}
static void s_mutableCopy(ios_reg *r)
{
    r[0] = str_slice(cls_mstring, r[0], 0, str_length(r[0]));
}
static void s_initWithData(ios_reg *r)  /* initWithData:encoding: */
{
    struct hobj *d = H(r[2]);
    if (d && d->kind == K_DATA) str_set_utf8(r[0], (const char *)d->u.data.p, d->u.data.n);
}
static void s_initWithBytes(ios_reg *r)  /* initWithBytes:length:encoding: */
{
    str_set_utf8(r[0], gp(r[2]), r[3]);
}

/* ---- NSNumber ------------------------------------------------------------------------------- */

/* NSInteger/long are the guest's word; long long and double are 64-bit in both ABIs. */
static int64_t arg_word(const ios_reg *r) { return ios_guest64 ? (int64_t)r[2] : (int32_t)r[2]; }
static int64_t arg_ll(const ios_reg *r) { return ios_guest64 ? (int64_t)r[2] : (int64_t)((uint64_t)r[3] << 32 | r[2]); }
static double arg_double(const ios_reg *r) { return ios_arg_double(r, 0, 2); }
static double arg_float(const ios_reg *r) { return ios_arg_float(r, 0, 2); }
static void n_int(ios_reg *r) { r[0] = num_new(0, (int32_t)r[2], 0); }
static void n_uint(ios_reg *r) { r[0] = num_new(0, (uint32_t)r[2], 0); }
static void n_long(ios_reg *r) { r[0] = num_new(0, arg_word(r), 0); }
static void n_ulong(ios_reg *r) { r[0] = num_new(0, ios_guest64 ? (int64_t)r[2] : (int64_t)(uint32_t)r[2], 0); }
static void n_ll(ios_reg *r) { r[0] = num_new(0, arg_ll(r), 0); }
static void n_double(ios_reg *r) { r[0] = ns_number_double(arg_double(r)); }
static void n_float(ios_reg *r) { r[0] = num_new(1, 0, arg_float(r)); }
/* -initWith…: the receiver was allocated; give it the value and return it. */
static void n_fill(ios_reg *r, int is_float, int64_t i, double d)
{
    struct hobj *h = H(r[0]);
    if (!h) return;
    h->u.num.is_float = is_float;
    h->u.num.i = is_float ? (int64_t)d : i;
    h->u.num.d = is_float ? d : (double)i;
}
static void n_init_int(ios_reg *r) { n_fill(r, 0, (int32_t)r[2], 0); }
static void n_init_uint(ios_reg *r) { n_fill(r, 0, (uint32_t)r[2], 0); }
static void n_init_long(ios_reg *r) { n_fill(r, 0, arg_word(r), 0); }
static void n_init_ulong(ios_reg *r) { n_fill(r, 0, ios_guest64 ? (int64_t)r[2] : (int64_t)(uint32_t)r[2], 0); }
static void n_init_ll(ios_reg *r) { n_fill(r, 0, arg_ll(r), 0); }
static void n_init_double(ios_reg *r) { n_fill(r, 1, 0, arg_double(r)); }
static void n_init_float(ios_reg *r) { n_fill(r, 1, 0, arg_float(r)); }
static void n_intValue(ios_reg *r)
{
    struct hobj *h = H(r[0]);
    int64_t v = h ? (h->u.num.is_float ? (int64_t)h->u.num.d : h->u.num.i) : 0;
    r[0] = ios_guest64 ? (ios_va)v : (ios_va)(uint32_t)v;
}
static void n_int32Value(ios_reg *r) { n_intValue(r); r[0] = (uint32_t)r[0]; }
static void n_longLong(ios_reg *r)
{
    struct hobj *h = H(r[0]);
    int64_t v = h ? (h->u.num.is_float ? (int64_t)h->u.num.d : h->u.num.i) : 0;
    r[0] = (ios_va)v;
    if (!ios_guest64) r[1] = (ios_va)((uint64_t)v >> 32);
}
static void n_doubleValue(ios_reg *r)
{
    struct hobj *h = H(r[0]);
    double d = h ? h->u.num.d : 0;
    ios_ret_double(r, d);
}
static void n_floatValue(ios_reg *r)
{
    struct hobj *h = H(r[0]);
    ios_ret_float(r, h ? (float)h->u.num.d : 0);
}
static void n_isEqualToNumber(ios_reg *r) { r[0] = obj_equal(r[0], r[2]); }
static void n_stringValue(ios_reg *r)
{
    char buf[64];
    describe(r[0], buf, sizeof buf);
    r[0] = ns_string(buf);
}

/* ---- NSArray ---------------------------------------------------------------------------------- */

static void a_array(ios_reg *r) { r[0] = ios_objc_autorelease(arr_new(r[0])); }
static void a_init(ios_reg *r) { (void)r; }
static void a_arrayWithObject(ios_reg *r)
{
    ios_va a = arr_new(r[0]);
    arr_add(H(a), r[2]);
    r[0] = ios_objc_autorelease(a);
}
static void arr_arguments(struct hobj *h, const ios_reg *r)
{
    for (unsigned i = 2; h; ++i) {
        ios_va v = ios_arg(r, i);
        if (!v || !arr_add(h, v)) break;
    }
}
static void a_initWithObjects(ios_reg *r) { arr_arguments(arr_of(r[0]), r); }
static void a_arrayWithObjects(ios_reg *r)
{
    ios_va a = arr_new(r[0]);
    arr_arguments(H(a), r);
    r[0] = ios_objc_autorelease(a);
}
static void a_arrayWithObjectsCount(ios_reg *r)
{
    ios_va a = arr_new(r[0]);
    arr_guest_items(H(a), r[2], r[3]);
    r[0] = ios_objc_autorelease(a);
}
static void a_count(ios_reg *r) { struct hobj *h = arr_of(r[0]); r[0] = h ? h->u.arr.n : 0; }
static void a_objectAtIndex(ios_reg *r)
{
    struct hobj *h = arr_of(r[0]);
    r[0] = h && r[2] < h->u.arr.n ? h->u.arr.item[r[2]] : 0;
}
static void a_lastObject(ios_reg *r) { struct hobj *h = arr_of(r[0]); r[0] = h && h->u.arr.n ? h->u.arr.item[h->u.arr.n - 1] : 0; }
static void a_firstObject(ios_reg *r) { struct hobj *h = arr_of(r[0]); r[0] = h && h->u.arr.n ? h->u.arr.item[0] : 0; }
static void a_addObject(ios_reg *r) { arr_add(arr_of(r[0]), r[2]); }
static void a_contains(ios_reg *r) { r[0] = arr_find(arr_of(r[0]), r[2]) != UINT64_MAX; }

static int arr_after(ios_va a, ios_va b, ios_va sel)
{
    ios_va order = ios_objc_send_sel(a, sel, b, 0);
    return (ios_guest64 ? (int64_t)order : (int32_t)order) > 0;
}

static void arr_sort_by_selector(struct hobj *h, ios_va sel)
{
    if (!h) return;
    ios_va n = h->u.arr.n;
    for (ios_va i = 1; i < n; ++i) {
        ios_va item = h->u.arr.item[i];
        int move = arr_after(h->u.arr.item[i - 1], item, sel);
        if (h->u.arr.n != n) return; /* Guest comparisons may mutate the array. */
        if (!move) continue;
        /* Insert after equal elements to preserve their original order. */
        ios_va lo = 0, hi = i - 1;
        while (lo < hi) {
            ios_va mid = lo + (hi - lo) / 2;
            if (arr_after(h->u.arr.item[mid], item, sel)) hi = mid;
            else lo = mid + 1;
            if (h->u.arr.n != n) return;
        }
        ios_va *items = h->u.arr.item;
        memmove(items + lo + 1, items + lo, (i - lo) * sizeof *items);
        items[lo] = item;
    }
}
static void a_sortUsingSelector(ios_reg *r) { arr_sort_by_selector(arr_of(r[0]), r[2]); }
static void a_sortedUsingSelector(ios_reg *r)
{
    struct hobj *h = arr_of(r[0]);
    ios_va copy = ns_array();
    arr_extend(arr_of(copy), h, 0, UINT64_MAX);
    arr_sort_by_selector(arr_of(copy), r[2]);
    r[0] = copy;
}
static void a_removeAtIndex(ios_reg *r)
{
    struct hobj *h = arr_of(r[0]);
    if (!h || r[2] >= h->u.arr.n) return;
    ios_objc_release(NULL, h->u.arr.item[r[2]]);
    memmove(h->u.arr.item + r[2], h->u.arr.item + r[2] + 1, (h->u.arr.n - r[2] - 1) * sizeof(ios_va));
    h->u.arr.n--;
}
static void a_replace(ios_reg *r)
{
    struct hobj *h = arr_of(r[0]);
    if (!h || r[2] >= h->u.arr.n) return;
    ios_objc_retain(r[3]);
    ios_objc_release(NULL, h->u.arr.item[r[2]]);
    h->u.arr.item[r[2]] = r[3];
}
static void a_removeAll(ios_reg *r) { arr_clear(arr_of(r[0]), 0); }
static void a_insert(ios_reg *r)
{
    struct hobj *h = arr_of(r[0]);
    if (!h || r[3] > h->u.arr.n) return;
    if (!arr_add(h, r[2])) return;
    memmove(h->u.arr.item + r[3] + 1, h->u.arr.item + r[3], (h->u.arr.n - 1 - r[3]) * sizeof(ios_va));
    h->u.arr.item[r[3]] = r[2];
}
static void a_copy(ios_reg *r)
{
    struct hobj *h = arr_of(r[0]);
    ios_va a = arr_new(cls_array);
    arr_extend(H(a), h, 0, UINT64_MAX);
    r[0] = a;
}
static void a_mutableCopy(ios_reg *r) { a_copy(r); ios_wrp(r[0], cls_marray); }
/* NSFastEnumeration: state = {state, itemsPtr, mutationsPtr, extra[5]}. */
static void collection_enumerate(ios_reg *r)
{
    struct hobj *h=H(r[0]);
    ios_va state=r[2], buf=r[3], cap=ios_arg(r,4);
    ios_va pos=ios_rdp(state), n=0;
    if (h && (h->kind==K_ARRAY || h->kind==K_DICT)) {
        ios_va count=h->kind==K_DICT ? h->u.dict.n : h->u.arr.n;
        const ios_va *items=h->kind==K_DICT ? h->u.dict.key : h->u.arr.item;
        if (pos<count) {
            n=count-pos < cap ? count-pos : cap;
            for (ios_va i=0; i<n; i++) ios_wrp(buf+i*W,items[pos+i]);   /* guest-word entries */
            pos+=n;
        }
    }
    ios_wrp(state, pos);
    ios_wrp(state + W, buf);
    ios_wrp(state + 2 * W, state + 3 * W);
    r[0] = n;
}

/* ---- NSDictionary --------------------------------------------------------------------------------- */

static void d_dictionary(ios_reg *r) { r[0] = ios_objc_autorelease(hobj_new(K_DICT, r[0])); }
static void dict_pairs(struct hobj *h, const ios_reg *r)
{
    for (ios_va i = 2; h; i += 2) {
        ios_va v = ios_arg(r, i);
        if (!v) break;
        dict_set(h, ios_arg(r, i + 1), v);
    }
}
static void d_initWithObjectsAndKeys(ios_reg *r) { dict_pairs(dict_of(r[0]), r); }
static void d_withObjectsAndKeys(ios_reg *r)
{
    ios_va d = hobj_new(K_DICT, r[0]);
    dict_pairs(H(d), r);
    r[0] = ios_objc_autorelease(d);
}
static void d_withObjectForKey(ios_reg *r)
{
    ios_va d = hobj_new(K_DICT, r[0]);
    dict_set(H(d), r[3], r[2]);
    r[0] = ios_objc_autorelease(d);
}
static void d_withObjectsForKeysCount(ios_reg *r)
{
    ios_va d = hobj_new(K_DICT, r[0]);
    struct hobj *h = H(d);
    ios_va count = ios_arg(r, 4);
    if (h && count <= INT32_MAX && dict_reserve(h, count)) {
        for (ios_va i = 0; i < count; ++i)
            dict_set(h, ios_rdp(r[3] + W * i), ios_rdp(r[2] + W * i));
    }
    r[0] = ios_objc_autorelease(d);
}
static void d_objectForKey(ios_reg *r)
{
    struct hobj *h = dict_of(r[0]);
    int i = h ? dict_index(h, r[2]) : -1;
    r[0] = i >= 0 ? h->u.dict.val[i] : 0;
}
static void d_valueForKey(ios_reg *r)
{
    ios_va key = r[2];
    if (!key || !str_length(key) || str_char(key, 0) != '@') {
        d_objectForKey(r);
        return;
    }
    char *name = ns_utf8(key);
    ios_va value = ios_objc_send(r[0], name + 1, 0, 0, 0);
    r[0] = !strcmp(name + 1, "count") ? ns_number_int(value) : value;
    free(name);
}
static void d_count(ios_reg *r) { struct hobj *h = dict_of(r[0]); r[0] = h ? h->u.dict.n : 0; }
static void d_setObjectForKey(ios_reg *r) { struct hobj *h = dict_of(r[0]); if (h && r[2] && r[3]) dict_set(h, r[3], r[2]); }
static void d_removeObjectForKey(ios_reg *r)
{
    struct hobj *h = dict_of(r[0]);
    int i = h ? dict_index(h, r[2]) : -1;
    if (i < 0) return;
    ios_objc_release(NULL, h->u.dict.key[i]);
    ios_objc_release(NULL, h->u.dict.val[i]);
    h->u.dict.n--;
    h->u.dict.key[i] = h->u.dict.key[h->u.dict.n];
    h->u.dict.val[i] = h->u.dict.val[h->u.dict.n];
    uint8_t *tags = dict_tags(h);
    if (tags) tags[i] = tags[h->u.dict.n];
}
static void d_set_value(ios_reg *r)
{
    if (r[2]) d_setObjectForKey(r);
    else {
        ios_reg args[]={r[0],0,r[3]};
        d_removeObjectForKey(args);
    }
}
static ios_va dict_items(struct hobj *h, ios_va cls, int values)
{
    ios_va a = arr_new(cls);
    struct hobj *dst = H(a);
    if (h && arr_reserve(dst, h->u.dict.n)) {
        const ios_va *items = values ? h->u.dict.val : h->u.dict.key;
        for (ios_va i = 0; i < h->u.dict.n; ++i)
            dst->u.arr.item[dst->u.arr.n++] = ios_objc_retain(items[i]);
    }
    return ios_objc_autorelease(a);
}
static void d_allKeys(ios_reg *r) { r[0] = dict_items(dict_of(r[0]), cls_array, 0); }
static void d_allValues(ios_reg *r) { r[0] = dict_items(dict_of(r[0]), cls_array, 1); }
static void d_addEntries(ios_reg *r)
{
    struct hobj *dst = dict_of(r[0]), *src = dict_of(r[2]);
    if (!dst || !src || dst == src) return;
    size_t n = src->u.dict.n;
    if (dst->u.dict.n) {
        for (size_t i = 0; i < n; ++i) dict_set(dst, src->u.dict.key[i], src->u.dict.val[i]);
        return;
    }
    /* Source keys are already unique. Preserve their enumeration order. */
    if (!dict_reserve(dst, n)) return;
    uint8_t *tags = dict_tags(dst), *source_tags = dict_tags(src);
    for (size_t i = 0; i < n; ++i) {
        dst->u.dict.key[i] = ios_objc_retain(src->u.dict.key[i]);
        dst->u.dict.val[i] = ios_objc_retain(src->u.dict.val[i]);
        if (tags) tags[i] = source_tags ? source_tags[i] : dict_tag(src->u.dict.key[i]);
    }
    dst->u.dict.n = n;
}
struct sort_keys_context { struct hobj *dict; ios_va selector; };
static gint dict_compare_values(gconstpointer a, gconstpointer b, gpointer context)
{
    struct sort_keys_context *c=context;
    ios_va *values=c->dict->u.dict.val;
    return (int32_t)ios_objc_send_sel(values[*(const ios_va *)a],c->selector,values[*(const ios_va *)b],0);
}
static void d_sorted_keys(ios_reg *r)
{
    struct sort_keys_context c = {dict_of(r[0]), r[2]};
    ios_va result = arr_new(cls_array);
    struct hobj *dst = H(result);
    uint32_t n = c.dict ? c.dict->u.dict.n : 0;
    if (n && arr_reserve(dst, n)) {
        /* Sort indices in the result storage before publishing any keys. */
        ios_va *items = dst->u.arr.item;
        for (uint32_t i = 0; i < n; ++i) items[i] = i;
#if GLIB_CHECK_VERSION(2, 82, 0)
        g_sort_array(items, n, sizeof *items, dict_compare_values, &c);
#else
        g_qsort_with_data(items, n, sizeof *items, dict_compare_values, &c);
#endif
        for (uint32_t i = 0; i < n; ++i)
            items[i] = ios_objc_retain(c.dict->u.dict.key[items[i]]);
        dst->u.arr.n = n;
    }
    r[0] = ios_objc_autorelease(result);
}
static void n_compare(ios_reg *r)
{
    struct hobj *a=H(r[0]), *b=H(r[2]);
    long double x=a->u.num.is_float ? (long double)a->u.num.d : (long double)a->u.num.i;
    long double y=b->u.num.is_float ? (long double)b->u.num.d : (long double)b->u.num.i;
    r[0]=(x>y)-(x<y);
}
static void d_keyEnumerator(ios_reg *r) { r[0] = dict_items(dict_of(r[0]), cls_enum, 0); }
static void e_nextObject(ios_reg *r)
{
    struct hobj *h = arr_of(r[0]);
    r[0] = h && h->pos < h->u.arr.n ? h->u.arr.item[h->pos++] : 0;
}
static void e_allObjects(ios_reg *r)
{
    struct hobj *h = arr_of(r[0]);
    ios_va a = arr_new(cls_array);
    if (h) arr_extend(H(a), h, h->pos, UINT64_MAX);
    r[0] = ios_objc_autorelease(a);
}

/* ---- NSData ------------------------------------------------------------------------------------------ */

static void dt_empty(ios_reg *r) { r[0]=ios_objc_autorelease(hobj_new(K_DATA,r[0])); }
static void dt_withBytes(ios_reg *r)
{
    ios_va d = hobj_new(K_DATA, r[0]);
    data_set(H(d), gp(r[2]), r[3]);
    r[0] = ios_objc_autorelease(d);
}
static void dt_withLength(ios_reg *r)
{
    ios_va d = hobj_new(K_DATA, r[0]);
    struct hobj *h = H(d);
    data_resize(h, r[2]);
    r[0] = ios_objc_autorelease(d);
}
static void dt_base64_encode(ios_reg *r)
{
    struct hobj *h = H(r[0]);
    r[0] = 0;
    if (!h || h->kind != K_DATA || h->u.data.n > (STR_MAX_UNITS / 4) * 3) return;
    size_t n = h->u.data.n, len = ((n + 2) / 3) * 4;
    ios_va obj = str_alloc_ascii(len);
    if (!obj) return;
    if (n) {
        char *text = gp(ios_rdp(obj + F2));
        int state = 0, save = 0;
        size_t used = g_base64_encode_step(h->u.data.p, n, FALSE, text, &state, &save);
        g_base64_encode_close(FALSE, text + used, &state, &save);
    }
    r[0] = ios_objc_autorelease(obj);
}
static void dt_base64_decode(ios_reg *r)
{
    if (!is_string(r[2])) { r[0] = 0; return; }
    ios_va len = str_length(r[2]);
    ios_va d = hobj_new(K_DATA, r[0]);
    struct hobj *h = H(d);
    if (!data_reserve(h, (len / 4 + 1) * 3)) {
        ios_objc_release(NULL, d);
        r[0] = 0;
        return;
    }
    /* Base64 is ASCII. Decode straight into the data object and narrow
     * UTF-16 in small blocks without allocating an entire UTF-8 copy. */
    if (len) {
        struct str_view src = str_view_of(r[2]);
        gint state = 0;
        guint save = 0;
        if (src.bytes) {
            h->u.data.n = g_base64_decode_step((const char *)src.bytes, len,
                                               h->u.data.p, &state, &save);
        } else {
            char block[1024];
            for (ios_va i = 0; i < len;) {
                size_t n = len - i < sizeof block ? len - i : sizeof block;
                for (size_t j = 0; j < n; ++j, ++i)
                    block[j] = src.units[i] < 128 ? (char)src.units[i] : ' ';
                h->u.data.n += g_base64_decode_step(block, n, h->u.data.p + h->u.data.n,
                                                     &state, &save);
            }
        }
    }
    r[0] = ios_objc_autorelease(d);
}
static void dt_length(ios_reg *r) { struct hobj *h = H(r[0]); r[0] = h ? h->u.data.n : 0; }
static void dt_bytes(ios_reg *r)
{
    struct hobj *h = H(r[0]);
    r[0] = 0;
    if (!h || h->kind != K_DATA) return;
    if (!h->u.data.guest) {
        ios_va g = ios_malloc(h->u.data.n ? h->u.data.n : 1);
        if (!g) return;
        if (h->u.data.n) memcpy(gp(g), h->u.data.p, h->u.data.n);
        free(h->u.data.p);
        h->u.data.guest = g;
        h->u.data.p = gp(g);
        h->u.data.cap = ios_usable_size(g);
    }
    r[0] = h->u.data.guest;
}
static void dt_appendBytes(ios_reg *r)
{
    if (r[2] && r[3]) data_append(H(r[0]), gp(r[2]), r[3]);
}

/* ---- NSDate -------------------------------------------------------------------------------------------- */

static double now_seconds(void)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (double)tv.tv_sec + tv.tv_usec / 1e6;
}
static void dd_date(ios_reg *r)
{
    ios_va d = hobj_new(K_DATE, r[0]);
    H(d)->u.date = now_seconds();
    r[0] = ios_objc_autorelease(d);
}
static void dd_since1970(ios_reg *r)
{
    struct hobj *h = H(r[0]);
    double v = h ? h->u.date : 0;
    ios_ret_double(r, v);
}

/* ---- NSNull / misc ------------------------------------------------------------------------------------------ */

static ios_va null_obj;
static void nu_null(ios_reg *r)
{
    if (!null_obj) null_obj = hobj_new(K_NULL, cls_null);
    r[0] = null_obj;
}

/* ---- NSLog -------------------------------------------------------------------------------------------------------- */

static void log_format(ios_reg *r, bool list)
{
    struct formatted_text out;
    if (!foundation_format(&out, r, 0, list)) return;
    fprintf(stderr, "[NSLog] %s\n", out.text);
    format_release(&out);
}
static void f_NSLog(ios_reg *r) { log_format(r, false); }
static void f_NSLogv(ios_reg *r) { log_format(r, true); }
static void f_NSStringFromClass(ios_reg *r) { r[0] = ns_string(ios_objc_class_name(r[0])); }
/* The handler is kept, and called by nothing: an exception that reaches it ends the run (see -raise). */
static ios_va exception_handler;
static void f_set_exception_handler(ios_reg *r) { exception_handler = r[0]; }
static void f_get_exception_handler(ios_reg *r) { r[0] = exception_handler; }
static void f_NSClassFromString(ios_reg *r)
{
    char *n = ns_utf8(r[0]);
    r[0] = ios_objc_class(n);
    free(n);
}


/* ---- CoreFoundation C API (toll-free bridged onto the objects above) ------------------------------ */

static void cf_noop_ret0(ios_reg *r) { r[0] = 0; }
static void cf_retain(ios_reg *r) { ios_objc_retain(r[0]); }
static void cf_release(ios_reg *r) { ios_objc_release(r, r[0]); }
static void cf_equal(ios_reg *r) { r[0] = obj_equal(r[0], r[1]); }
static void cf_hash(ios_reg *r) { r[0] = obj_hash(r[0]); }
static void cf_identity(ios_reg *r) { (void)r; }

static void cf_dict_create_mutable(ios_reg *r) { r[0] = hobj_new(K_DICT, cls_mdict); }
static void cf_dict_set(ios_reg *r) { struct hobj *h = dict_of(r[0]); if (h) dict_set(h, r[1], r[2]); }
static void cf_dict_get(ios_reg *r) { ios_reg a[4] = { r[0], 0, r[1] }; d_objectForKey(a); r[0] = a[0]; }
static void cf_dict_remove(ios_reg *r) { ios_reg a[4] = { r[0], 0, r[1] }; d_removeObjectForKey(a); }
static void cf_dict_contains_value(ios_reg *r)
{
    struct hobj *h = dict_of(r[0]);
    r[0] = 0;
    for (ios_va i = 0; h && i < h->u.dict.n; i++)
        if (obj_equal(h->u.dict.val[i], r[1])) { r[0] = 1; break; }
}
static void cf_dict_keys_values(ios_reg *r)   /* (dict, keys*, values*) */
{
    struct hobj *h = dict_of(r[0]);
    for (ios_va i = 0; h && i < h->u.dict.n; i++) {
        if (r[1]) ios_wrp(r[1] + W * i, h->u.dict.key[i]);
        if (r[2]) ios_wrp(r[2] + W * i, h->u.dict.val[i]);
    }
}
static void cf_array_count(ios_reg *r) { struct hobj *h = arr_of(r[0]); r[0] = h ? h->u.arr.n : 0; }
static void cf_array_at(ios_reg *r) { ios_reg a[3] = { r[0], 0, r[1] }; a_objectAtIndex(a); r[0] = a[0]; }
static void cf_array_values(ios_reg *r)       /* (array, CFRange{loc,len}, values*) */
{
    struct hobj *h = arr_of(r[0]);
    for (ios_va i = 0; h && i < r[2] && r[1] + i < h->u.arr.n; i++)
        ios_wrp(r[3] + W * i, h->u.arr.item[r[1] + i]);
}
static void cf_number_create(ios_reg *r)      /* (alloc, type, valuePtr) */
{
    ios_va t = r[1], p = r[2];
    /* kCFNumberSInt8..SInt64, Float32, Float64, Char, Short, Int, Long, LongLong, Float, Double, ... */
    switch (t) {
    case 1: case 7: r[0] = num_new(0, (int8_t)*(uint8_t *)gp(p), 0); break;
    case 2: case 8: r[0] = num_new(0, (int16_t)*(uint16_t *)gp(p), 0); break;
    case 3: case 9: case 10: case 12: case 13: r[0] = num_new(0, (int32_t)ios_rd32(p), 0); break;
    case 4: case 11: case 15: { int64_t v; memcpy(&v, gp(p), 8); r[0] = num_new(0, v, 0); break; }
    case 5: case 14: { float f; memcpy(&f, gp(p), 4); r[0] = num_new(1, 0, f); break; }
    default: { double d; memcpy(&d, gp(p), 8); r[0] = num_new(1, 0, d); break; }
    }
    ios_objc_retain(r[0]);
}
static void cf_number_get(ios_reg *r)         /* (number, type, valuePtr) */
{
    struct hobj *h = H(r[0]);
    ios_va t = r[1], p = r[2];
    if (!h) { r[0] = 0; return; }
    int64_t i = h->u.num.is_float ? (int64_t)h->u.num.d : h->u.num.i;
    double d = h->u.num.d;
    switch (t) {
    case 1: case 7: *(uint8_t *)gp(p) = (uint8_t)i; break;
    case 2: case 8: *(uint16_t *)gp(p) = (uint16_t)i; break;
    case 3: case 9: case 10: case 12: case 13: ios_wr32(p, (ios_va)i); break;
    case 4: case 11: case 15: memcpy(gp(p), &i, 8); break;
    case 5: case 14: { float f = (float)d; memcpy(gp(p), &f, 4); break; }
    default: memcpy(gp(p), &d, 8); break;
    }
    r[0] = 1;
}
static void cf_data_create(ios_reg *r)        /* CFDataCreate(alloc, bytes, length) */
{
    ios_va d = hobj_new(K_DATA, cls_data);
    data_set(H(d), gp(r[1]), r[2]);
    r[0] = d;
}
static void cf_data_create_mutable(ios_reg *r) { r[0] = hobj_new(K_DATA, cls_mdata); }
static void cf_data_set_length(ios_reg *r) { data_resize(H(r[0]), r[1]); }
static void cf_string_create_bytes(ios_reg *r)  /* (alloc, bytes, len, encoding, isExternal) */
{
    r[0] = str_new(gp(r[1]), r[2], cls_string);
}
static void cf_string_create_chars(ios_reg *r)  /* (alloc, UniChar*, count) */
{
    ios_va s = str_alloc_units(cls_string, r[2]);
    if (s && r[2]) memcpy(gp(ios_rdp(s + F2)), gp(r[1]), r[2] * 2);
    r[0] = s;
}
static void cf_string_length(ios_reg *r) { r[0] = str_length(r[0]); }
static void cf_string_append_chars(ios_reg *r)  /* (mutable, chars, count) */
{
    ios_va self = r[0], src = r[1], extra = r[2], n = str_length(self);
    if (!extra || extra > STR_MAX_UNITS || !src) return;
    ios_va old = ios_rdp(self + F2);
    /* CFStringGetCharactersPtr may point into the allocation we grow. */
    int alias = (ios_rd32(self + F1) & STR_UTF16) && src >= old && src - old < n * 2;
    uint16_t *out = str_reserve(self, n, extra);
    if (!out) return;
    if (alias) src = ios_rdp(self + F2) + (src - old);
    memmove(out, gp(src), extra * 2);
    out[extra] = 0;
    ios_wr32(self + F3, n + extra);
}
static int string_to_buffer(ios_va obj,ios_va dst,ios_va capacity,const char *encoding)
{
    if (!dst || !capacity || !encoding) return 0;
    ios_va flags=ios_rd32(obj+F1);
    size_t bytes=(size_t)str_length(obj)*((flags & STR_UTF16) ? 2 : 1);
    char *src=gp(ios_rdp(obj+F2)), *out=gp(dst);
    size_t remaining=capacity-1;
    iconv_t conv=iconv_open(encoding,(flags & STR_UTF16) ? "UTF-16LE" : "ISO-8859-1");
    if (conv==(iconv_t)-1) return 0;
    int ok=iconv(conv,&src,&bytes,&out,&remaining)!=(size_t)-1;
    if (ok) *out=0;
    iconv_close(conv);
    return ok;
}
static void cf_string_fastest(ios_reg *r)
{
    r[0]=(ios_rd32(r[0]+F1)&STR_UTF16) ? 0x100 : 0x201;
}
static void cf_string_get_cstring(ios_reg *r)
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
static void cf_string_get_bytes(ios_reg *r)     /* (string, CFRange{loc,len}, encoding, lossByte, isExternal, buf, max, *used) */
{
    char *u = ns_utf8(r[0]);
    ios_va buf = ios_arg(r, 6), max = ios_arg(r, 7), used = ios_arg(r, 8);
    ios_va n = (ios_va)strlen(u);
    if (buf && n > max) n = max;
    if (buf) memcpy(gp(buf), u, n);
    if (used) ios_wr32(used, n);
    free(u);
    r[0] = str_length(r[0]);
}
static void cf_string_max_size(ios_reg *r) { r[0] = r[0] * 4 + 1; }
static void cf_runloop_current(ios_reg *r) { r[0] = 0x1000; }
/* Escaped URLs are ASCII. Write directly into the final NSString storage. */
static ios_va url_from_bytes(const char *bytes, size_t size, const char *reserved)
{
    static const char hex[] = "0123456789ABCDEF";
    const uint8_t *src = (const uint8_t *)bytes;
    uint8_t safe[256] = {0};
    memset(safe + '0', 1, 10);
    memset(safe + 'A', 1, 26);
    memset(safe + 'a', 1, 26);
    for (; *reserved; ++reserved) safe[(uint8_t)*reserved] = 1;
    if (size > STR_MAX_UNITS) return 0;
    uint64_t length = size;
    for (size_t i = 0; i < size; ++i) length += 2 * !safe[src[i]];
    ios_va result = str_alloc_ascii(length);
    if (!result) return 0;
    uint8_t *out = gp(ios_rdp(result + F2));
    for (size_t i = 0; i < size; ++i) {
        uint8_t c = src[i];
        if (safe[c]) *out++ = c;
        else {
            *out++ = '%';
            *out++ = hex[c >> 4];
            *out++ = hex[c & 15];
        }
    }
    return result;
}

static ios_va url_escape(ios_va string, const char *encoding, const char *reserved)
{
    char local[256];
    char *src = str_utf8_buffer(string, local, sizeof local);
    if (!src) return 0;
    gsize size = strlen(src);
    char *bytes = encoding ? g_convert(src, size, encoding, "UTF-8", NULL, &size, NULL) : src;
    ios_va result = 0;
    if (bytes && encoding && memchr(bytes, 0, size)) {
        /* Preserve GLib's handling of embedded NULs in converted encodings. */
        char *escaped = g_uri_escape_bytes((const guint8 *)bytes, size, reserved);
        if (escaped) result = str_new(escaped, strlen(escaped), cls_string);
        g_free(escaped);
    } else if (bytes) result = url_from_bytes(bytes, size, reserved);
    if (bytes != src) g_free(bytes);
    if (src != local) free(src);
    return result;
}

static void cf_url_escape(ios_reg *r)
{
    r[0] = url_escape(r[1], NULL, "-._~/:?=&%");
}

static void s_url_escape(ios_reg *r)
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
    r[0] = ios_objc_autorelease(url_escape(r[0], encoding, ":/?@&=+$,;!*'()~-._"));
}
static void f_NSSelectorFromString(ios_reg *r) { char *n = ns_utf8(r[0]); r[0] = ios_objc_sel(n); free(n); }
static void f_NSStringFromSelector(ios_reg *r) { r[0] = ns_string(gstr(r[0])); }
static void f_NSTemporaryDirectory(ios_reg *r)
{
    char path[1024];
    snprintf(path, sizeof path, "%s/tmp/", ios_host_data_virtual());
    r[0] = ns_string(path);
}
/* NSSearchPathDirectory -> the directory in the app's data container: 5 Library, 9 Documents, 13 Caches,
 * 14 Application Support. */
static void search_path(ios_va dir, char path[1200])
{
    const char *sub = dir == 9 ? "Documents" : dir == 13 ? "Library/Caches" : dir == 14 ? "Library/Application Support" : "Library";
    snprintf(path, 1200, "%s/%s", ios_host_data_virtual(), sub);
}
static void f_NSSearchPaths(ios_reg *r)         /* (directory, domainMask, expandTilde) */
{
    ios_va a = ns_array();
    char path[1200];
    search_path(r[0], path);
    ns_array_add(a, ns_string(path));
    r[0] = a;
}
static void fm_urls_for_directory(ios_reg *r)   /* -URLsForDirectory:inDomains: */
{
    ios_va a = ns_array();
    char path[1200];
    search_path(r[2], path);
    ns_array_add(a, ns_file_url(path, 1));
    r[0] = a;
}
static ios_va persistent_string(const char *name)
{
    ios_va s = str_new(name, strlen(name), cls_string);
    return s;
}

static void f_objc_copyStruct(ios_reg *r);
static ios_va uuid_from_bytes(const unsigned char bytes[16])
{
    ios_va uuid=ios_objc_new_object(ios_objc_class("__NSCFUUID"),0);
    if (uuid) memcpy(gp(uuid+4),bytes,16);
    return uuid;
}
static void cf_uuid_create(ios_reg *r)
{
    unsigned char bytes[16];
    if (getentropy(bytes,sizeof bytes)) { r[0]=0; return; }
    bytes[6]=(bytes[6]&15)|0x40;
    bytes[8]=(bytes[8]&63)|0x80;
    r[0]=uuid_from_bytes(bytes);
}
static void cf_uuid_from_bytes(ios_reg *r)
{
    unsigned char bytes[16];
    memcpy(bytes,r+1,12);
    memcpy(bytes+12,gp(r[13]),4);
    r[0]=uuid_from_bytes(bytes);
}
static void cf_uuid_get_bytes(ios_reg *r) { memcpy(gp(r[0]),gp(r[1]+4),16); }
static void cf_uuid_string(ios_reg *r)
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
static ios_va file_url(ios_va cls, const char *name, int directory);
static void cf_url_from_fs(ios_reg *r)
{
    int32_t length = (int32_t)r[2];
    if (!r[1] || length <= 0 || length >= 1024) { r[0] = 0; return; }
    char path[1024];
    memcpy(path, gp(r[1]), (size_t)length);
    path[length] = 0;
    r[0] = ios_objc_retain(file_url(ios_objc_class("NSURL"), path, r[3] != 0));
}
/* ---- more CoreFoundation: strings, arrays, type ids, preferences ------------------------------------ */

static void cf_string_create_cstring(ios_reg *r) { r[0] = str_new(gp(r[1]), strlen(gp(r[1])), cls_string); }
static void cf_string_create_mutable(ios_reg *r) { r[0] = str_new("", 0, cls_mstring); }
static void cf_string_copy(ios_reg *r)
{
    r[0] = str_slice(cls_string, r[1], 0, str_length(r[1]));
}
static void cf_string_mutable_copy(ios_reg *r)       /* (alloc, maxLength, string) */
{
    r[0] = str_slice(cls_mstring, r[2], 0, str_length(r[2]));
}
static void cf_string_append_cstring(ios_reg *r)     /* (mutable, cstr, encoding) */
{
    const char *tail = gstr(r[1]);
    str_write_utf8(r[0], str_length(r[0]), tail, strlen(tail));
}
static void cf_string_has_suffix(ios_reg *r) { ios_reg a[4] = { r[0], 0, r[1] }; s_hasSuffix(a); r[0] = a[0]; }
static void cf_string_find(ios_reg *r)               /* (string, needle, flags) -> CFRange */
{
    ios_va pos = string_find(r[0], r[1]);
    ios_va len = pos == INT32_MAX ? 0 : str_length(r[1]);
    r[0] = pos == INT32_MAX ? (ios_va)-1 : pos;
    r[1] = len;
}
static void cf_string_char_at(ios_reg *r) { r[0] = r[1] < str_length(r[0]) ? str_char(r[0], r[1]) : 0; }
static void cf_string_get_characters(ios_reg *r)     /* (string, CFRange{loc,len}, UniChar *buffer) */
{
    str_copy_units(gp(r[3]), r[0], r[1], r[2]);
}
static void cf_string_characters_ptr(ios_reg *r)
{
    r[0] = ios_rd32(r[0] + F1) & STR_UTF16 ? ios_rdp(r[0] + F2) : 0;
}
static void cf_string_substring(ios_reg *r)          /* (alloc, string, CFRange) */
{
    r[0] = str_slice(cls_string, r[1], r[2], r[3]);
}
static void cf_string_with_format(ios_reg *r)        /* (alloc, options, format, ...) */
{
    struct formatted_text out;
    if (!foundation_format(&out, r, 2, false)) { r[0] = 0; return; }
    r[0] = str_new(out.text, out.length, cls_string);
    format_release(&out);
}
static void cf_zero(ios_reg *r) { r[0] = 0; }
static void cf_prop_copy(ios_reg *r) { r[0] = ios_objc_retain(r[1]); }
static void cf_system_encoding(ios_reg *r) { r[0] = 0; }
static void cf_absolute_time(ios_reg *r)
{
    ios_ret_double(r, now_seconds() - 978307200.0);
}
static void cf_allocator_default(ios_reg *r) { r[0] = 0; }
static void cf_array_create_mutable(ios_reg *r) { r[0] = hobj_new(K_ARRAY, cls_marray); }
static void cf_array_append(ios_reg *r) { arr_add(arr_of(r[0]), r[1]); }
static void cf_array_append_array(ios_reg *r)        /* (array, other, CFRange) */
{
    struct hobj *o = arr_of(r[1]);
    arr_extend(arr_of(r[0]), o, r[2], r[3]);
}
static void cf_dict_add(ios_reg *r)
{
    ios_reg a[4] = { r[0], 0, r[1] };
    d_objectForKey(a);
    if (!a[0]) cf_dict_set(r);
}
static void cf_type_id(ios_reg *r)
{
    ios_va o = r[0];
    struct hobj *h = H(o);
    r[0] = is_string(o) ? 7 : !h ? 1 : h->kind == K_NUMBER ? 22 : h->kind == K_ARRAY ? 19 : h->kind == K_DICT ? 18
         : h->kind == K_DATA ? 20 : h->kind == K_DATE ? 42 : 1;
}
static void cf_type_string(ios_reg *r) { r[0] = 7; }
static void cf_type_array(ios_reg *r) { r[0] = 19; }
static void cf_type_dict(ios_reg *r) { r[0] = 18; }
static void cf_type_number(ios_reg *r) { r[0] = 22; }
static void cf_type_boolean(ios_reg *r) { r[0] = 21; }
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
    "_CFStringCreateWithCString", "_CFStringCreateMutable", "_CFStringCreateCopy", "_CFStringCreateMutableCopy",
    "_CFStringAppendCString", "_CFStringHasSuffix", "_CFStringFind", "_CFStringGetCharacterAtIndex",
    "_CFStringGetCharacters", "_CFStringGetCharactersPtr", "_CFStringCreateWithSubstring", "_CFStringCreateWithFormat",
    "_CFStringGetSystemEncoding", "_CFAbsoluteTimeGetCurrent", "_CFAllocatorGetDefault", "_CFArrayCreateMutable",
    "_CFArrayAppendValue", "_CFArrayAppendArray", "_CFDictionaryAddValue", "_CFGetTypeID", "_CFStringGetTypeID",
    "_CFArrayGetTypeID", "_CFDictionaryGetTypeID", "_CFNumberGetTypeID", "_CFBooleanGetTypeID", "_CFDataGetBytePtr",
    "_CFPreferencesCopyValue", "_CFPreferencesSetValue", "_CFPreferencesSynchronize", "_CFLocaleCopyCurrent",
    "_CFLocaleCopyPreferredLanguages", "_CFBundleGetMainBundle", "_CFCopyDescription",
    "_CFStringNormalize", "_CFRunLoopAddSource", "_CFRunLoopRemoveSource", "_CFRunLoopStop", "_CFStringDelete",
    "_CFPropertyListCreateDeepCopy",
    "_objc_copyStruct", "_NSSelectorFromString", "_NSStringFromSelector", "_NSLogv", "_NSSearchPathForDirectoriesInDomains", "_NSTemporaryDirectory",
};
static const ios_host_fn_t cf_fns[] = {
    cf_url_from_fs, cf_string_fastest,
    cf_uuid_create, cf_uuid_from_bytes, cf_uuid_get_bytes, cf_uuid_string,
    cf_retain, cf_release, cf_equal, cf_hash, cf_identity, cf_dict_create_mutable,
    cf_dict_set, cf_dict_get, d_count, cf_dict_remove, cf_dict_contains_value, cf_dict_keys_values,
    cf_array_count, cf_array_at, cf_array_values, cf_number_create, cf_number_get, cf_data_create,
    cf_data_create_mutable, cf_data_create, dt_bytes, cf_data_set_length, cf_string_create_bytes,
    cf_string_create_bytes, cf_string_create_chars, cf_string_length, cf_string_append_chars,
    cf_string_get_cstring, cf_noop_ret0, cf_string_get_bytes, cf_string_max_size, cf_runloop_current,
    cf_url_escape,
    cf_string_create_cstring, cf_string_create_mutable, cf_string_copy, cf_string_mutable_copy,
    cf_string_append_cstring, cf_string_has_suffix, cf_string_find, cf_string_char_at,
    cf_string_get_characters, cf_string_characters_ptr, cf_string_substring, cf_string_with_format,
    cf_system_encoding, cf_absolute_time, cf_allocator_default, cf_array_create_mutable,
    cf_array_append, cf_array_append_array, cf_dict_add, cf_type_id, cf_type_string,
    cf_type_array, cf_type_dict, cf_type_number, cf_type_boolean, dt_bytes,
    cf_zero, cf_zero, cf_zero, cf_zero,
    cf_zero, cf_zero, cf_zero,
    cf_zero, cf_zero, cf_zero, cf_zero, cf_zero, cf_prop_copy,
    f_objc_copyStruct, f_NSSelectorFromString, f_NSStringFromSelector, f_NSLogv, f_NSSearchPaths, f_NSTemporaryDirectory,
};


/* ---- collection allocation and initialisers -------------------------------------------------------- */

static void alloc_array(ios_reg *r) { r[0] = hobj_new(K_ARRAY, r[0]); }
static void alloc_dict(ios_reg *r) { r[0] = hobj_new(K_DICT, r[0]); }
static void alloc_data(ios_reg *r) { r[0] = hobj_new(K_DATA, r[0]); }
static void alloc_number(ios_reg *r) { r[0] = hobj_new(K_NUMBER, r[0]); }
static void alloc_date(ios_reg *r) { r[0] = hobj_new(K_DATE, r[0]); H(r[0])->u.date = now_seconds(); }

static void d_withDictionary(ios_reg *r)
{
    ios_va d = hobj_new(K_DICT, r[0]);
    ios_reg a[4] = { d, 0, r[2] };
    d_addEntries(a);
    r[0] = ios_objc_autorelease(d);
}
static void d_copy(ios_reg *r)
{
    ios_va d = hobj_new(K_DICT, cls_dict);
    ios_reg a[4] = { d, 0, r[0] };
    d_addEntries(a);
    r[0] = d;
}
static void d_mutableCopy(ios_reg *r) { d_copy(r); ios_wrp(r[0], cls_mdict); }
static void a_initWithObjectsCount(ios_reg *r)
{
    struct hobj *h = arr_of(r[0]);
    arr_guest_items(h, r[2], r[3]);
}
static void a_initWithArray(ios_reg *r)
{
    struct hobj *h = arr_of(r[0]), *o = arr_of(r[2]);
    arr_extend(h, o, 0, UINT64_MAX);
}
static void a_withArray(ios_reg *r)
{
    ios_va a = hobj_new(K_ARRAY, r[0]);
    ios_reg args[4] = { a, 0, r[2] };
    a_initWithArray(args);
    r[0] = ios_objc_autorelease(a);
}
static void dt_initWithBytes(ios_reg *r) { struct hobj *h = H(r[0]); if (h) data_set(h, gp(r[2]), r[3]); }
static void dt_initWithData(ios_reg *r) { struct hobj *h = H(r[0]), *o = H(r[2]); if (h && o) data_set(h, o->u.data.p, o->u.data.n); }
static void dt_withData(ios_reg *r)
{
    ios_va d = hobj_new(K_DATA, r[0]);
    ios_reg a[4] = { d, 0, r[2] };
    dt_initWithData(a);
    r[0] = ios_objc_autorelease(d);
}
static void dt_getBytes(ios_reg *r)           /* getBytes:length: */
{
    struct hobj *h = H(r[0]);
    if (h && r[3] && h->u.data.n) memmove(gp(r[2]), h->u.data.p, r[3] < h->u.data.n ? r[3] : h->u.data.n);
}
static void dt_getBytesRange(ios_reg *r)      /* getBytes:range: (buffer, NSRange): the range is split r3 / first stack word */
{
    struct hobj *h = H(r[0]);
    ios_va loc = r[3], len = ios_arg(r, 4);
    if (h && len && loc <= h->u.data.n && len <= h->u.data.n - loc) memmove(gp(r[2]), h->u.data.p + loc, len);
}
static void dt_subdata(ios_reg *r)            /* subdataWithRange: (loc, len) */
{
    struct hobj *h = H(r[0]);
    ios_va d = hobj_new(K_DATA, cls_data);
    if (h && r[3] && r[2] <= h->u.data.n && r[3] <= h->u.data.n - r[2]) data_set(H(d), h->u.data.p + r[2], r[3]);
    r[0] = ios_objc_autorelease(d);
}
static void dt_appendData(ios_reg *r)
{
    struct hobj *o = H(r[2]);
    if (o && o->kind == K_DATA) data_append(H(r[0]), o->u.data.p, o->u.data.n);
}
static void dt_setLength(ios_reg *r) { data_resize(H(r[0]), r[2]); }
static int file_remaining(FILE *f, uint64_t *length)
{
    long start = ftell(f);
    if (start < 0 || fseek(f, 0, SEEK_END)) return 0;
    long end = ftell(f);
    if (fseek(f, start, SEEK_SET) || end < 0) return 0;
    *length = end > start ? (uint64_t)(end - start) : 0;
    return 1;
}

/* Fill the final NSData storage directly. Only whole-file loads require
 * an exact read. NSFileHandle returns the bytes available at EOF. */
static ios_va data_read(ios_va cls, FILE *f, uint64_t length, int exact)
{
    if (!f) length = 0;
    if (length == UINT64_MAX && !file_remaining(f, &length)) return 0;
    ios_va d = hobj_new(K_DATA, cls);
    if (!d) return 0;
    struct hobj *h = H(d);
    if (!data_reserve(h, length)) goto fail;
    if (length) {
        size_t n = fread(h->u.data.p, 1, length, f);
        if (exact && n != length) goto fail;
        if (!n) data_clear(h);
        else if (n < length / 2) {
            uint8_t *p = realloc(h->u.data.p, n);
            if (p) {
                h->u.data.p = p;
                h->u.data.cap = n;
            }
        }
        h->u.data.n = n;
    }
    return ios_objc_autorelease(d);
fail:
    ios_objc_release(NULL, d);
    return 0;
}

ios_va ns_data_read(FILE *f, uint64_t length)
{
    return data_read(cls_data, f, length, 0);
}

/* A newly opened file starts at offset zero. Query the open descriptor so
 * a path replacement cannot change the size used for this read. */
static FILE *open_contents(ios_va path, size_t *length)
{
    char local[256], host[2048];
    char *name = str_utf8_buffer(path, local, sizeof local);
    if (!name) return NULL;
    FILE *f = fopen(ios_host_path(name, host, sizeof host), "rb");
    if (name != local) free(name);
    if (!f) return NULL;
    struct stat st;
    uint64_t size;
    if (!fstat(fileno(f), &st) && S_ISREG(st.st_mode)) size = st.st_size;
    else if (!file_remaining(f, &size)) { fclose(f); return NULL; }
    if (size > PTRDIFF_MAX) { fclose(f); return NULL; }
    *length = (size_t)size;
    return f;
}

static ios_va file_data(ios_va cls, ios_va path)
{
    size_t length;
    FILE *f = open_contents(path, &length);
    if (!f) return 0;
    ios_va result = data_read(cls, f, length, 1);
    fclose(f);
    return result;
}

static void dt_withContentsOfFile(ios_reg *r) { r[0] = file_data(r[0], r[2]); }
static void dt_withContentsOfFileOptions(ios_reg *r)
{
    dt_withContentsOfFile(r);
    if (!r[0] && r[4]) ios_wrp(r[4], 0);
}
static void dt_withContentsOfURL(ios_reg *r)
{
    struct hobj *u = H(r[2]);
    r[0] = u && u->kind == K_FILE_URL ? file_data(r[0], u->u.url.path) : 0;
}
static void dt_initWithContentsOfFile(ios_reg *r)
{
    ios_va data = file_data(cls_data, r[2]);
    r[0] = data ? ios_objc_retain(data) : 0;
}

static void f_objc_copyStruct(ios_reg *r)     /* (dest, src, size, atomic, hasStrong) */
{
    memmove(gp(r[0]), gp(r[1]), r[2]);
}
/* ---- strings and data from files; paths and substrings ------------------------------------------------- */

static ios_va file_text(ios_va path, ios_va error_slot)
{
    size_t length;
    FILE *f = path ? open_contents(path, &length) : NULL;
    ios_va result = 0;
    if (f) {
        char local[4096];
        char *text = length <= sizeof local ? local : malloc(length);
        if (text && fread(text, 1, length, f) == length) {
            /* Keep the original C-string semantics for embedded NULs. */
            const char *end = memchr(text, 0, length);
            result = str_new(text, end ? (size_t)(end - text) : length, cls_string);
        }
        if (text != local) free(text);
        fclose(f);
    }
    if (!result && error_slot) ios_wrp(error_slot, 0);
    return ios_objc_autorelease(result);
}
static void s_withContentsOfFile(ios_reg *r)       /* (+stringWithContentsOfFile:encoding:error:) */
{
    r[0] = file_text(r[2], r[4]);
}
static void s_withContentsOfFileUsed(ios_reg *r)   /* (+stringWithContentsOfFile:usedEncoding:error:) */
{
    if (r[3]) ios_wr32(r[3], 4);
    s_withContentsOfFile(r);
}
static void s_withContentsOfURL(ios_reg *r)
{
    struct hobj *u = H(r[2]);
    r[0] = file_text(u && u->kind == K_FILE_URL ? u->u.url.path : 0, r[4]);
}
static void s_writeToFile(ios_reg *r)              /* (-writeToFile:atomically:encoding:error:) */
{
    char *name = ns_utf8(r[2]), *text = ns_utf8(r[0]);
    r[0] = !ios_write_file(name, text, strlen(text), (uint8_t)r[3] != 0);
    free(name); free(text);
}
enum path_part { PATH_COMPONENT, PATH_EXTENSION, PATH_WITHOUT_EXTENSION };

/* Keep indices in NSString units and stop at the first NUL, as C paths do. */
static ios_va path_slice(ios_va path, enum path_part part)
{
    if (!path) return ns_string("");
    struct str_reader src = str_reader(path);
    size_t start = 0, dot = SIZE_MAX, end = 0;
    for (; end < src.length; ++end) {
        uint16_t c = str_unit(src.view, end);
        if (!c) break;
        if (c == '/') {
            start = end + 1;
            dot = SIZE_MAX;
        } else if (c == '.' && (!start || end > start)) dot = end;
    }
    if (part == PATH_COMPONENT) {
        if (start && start == end) --start; /* A trailing slash yields "/". */
    } else if (part == PATH_EXTENSION) {
        start = dot == SIZE_MAX ? end : dot + 1;
    } else {
        start = 0;
        if (dot != SIZE_MAX) end = dot;
    }
    return ios_objc_autorelease(str_slice(cls_string, path, start, end - start));
}

static void s_deletePathExtension(ios_reg *r) { r[0] = path_slice(r[0], PATH_WITHOUT_EXTENSION); }
static void s_substring(ios_reg *r, ios_va from, ios_va length)
{
    r[0] = ios_objc_autorelease(str_slice(cls_string, r[0], from, length));
}
static void s_substringFromIndex(ios_reg *r) { s_substring(r, r[2], str_length(r[0]) >= r[2] ? str_length(r[0]) - r[2] : 0); }
static void s_substringToIndex(ios_reg *r) { s_substring(r, 0, r[2]); }
static void s_substringWithRange(ios_reg *r) { s_substring(r, r[2], r[3]); }
static void s_boolValue(ios_reg *r)
{
    struct str_reader reader = str_reader(r[0]);
    uint32_t c;
    do {
        c = str_read_codepoint(&reader);
    } while (c == ' ' || c == '\t' || c == '\n');
    r[0] = c == 'Y' || c == 'y' || c == 'T' || c == 't' || (c >= '1' && c <= '9');
}
static void s_isEqual(ios_reg *r) { r[0] = obj_equal(r[0], r[2]); }
static void s_hash(ios_reg *r) { r[0] = str_hash(r[0]); }
static void s_isAbsolutePath(ios_reg *r) { r[0] = str_length(r[0]) && str_char(r[0], 0) == '/'; }
static void s_selfReturn(ios_reg *r) { (void)r; }
static void s_rangeOfStringOptions(ios_reg *r) { s_rangeOfString(r); }
static void dt_writeToFileOptions(ios_reg *r)      /* -writeToFile:options:error: */
{
    char *name = ns_utf8(r[2]);
    struct hobj *h = H(r[0]);
    r[0] = h && !ios_write_file(name, h->u.data.p, h->u.data.n, (r[3] & 1) != 0);
    free(name);
}

/* ---- NSCharacterSet: a predefined class (or a string of members), optionally inverted ------------------------------ */

enum { CS_WHITESPACE = 1, CS_NEWLINE, CS_WHITESPACE_NEWLINE, CS_ALNUM, CS_DIGIT, CS_LETTER, CS_LOWER, CS_UPPER, CS_PUNCT,
       CS_CUSTOM, CS_URL };
static ios_va cset_new(int cls_id, ios_va members, int inverted)
{
    ios_va set = hobj_new(K_CSET, ios_objc_class("NSCharacterSet"));
    struct hobj *h = H(set);
    h->u.url.directory = cls_id | (inverted ? 0x100 : 0);
    h->u.url.text = members ? ios_objc_retain(members) : 0;
    return ios_objc_autorelease(set);
}
static int cset_has(ios_va set, ios_va c)
{
    struct hobj *h = H(set);
    if (!h || h->kind != K_CSET) return 0;
    int id = h->u.url.directory & 255, inverted = (h->u.url.directory & 0x100) != 0, in;
    switch (id) {
    case CS_WHITESPACE: in = c == ' ' || c == '\t' || c == 0xa0; break;
    case CS_NEWLINE: in = (c >= 10 && c <= 13) || c == 0x85 || c == 0x2028 || c == 0x2029; break;
    case CS_WHITESPACE_NEWLINE: in = c == ' ' || c == '\t' || c == 0xa0 || (c >= 10 && c <= 13) || c == 0x85; break;
    case CS_DIGIT: in = c >= '0' && c <= '9'; break;
    case CS_LOWER: in = c >= 'a' && c <= 'z'; break;
    case CS_UPPER: in = c >= 'A' && c <= 'Z'; break;
    case CS_LETTER: in = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c >= 0xc0; break;
    case CS_ALNUM: in = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c >= 0xc0; break;
    case CS_PUNCT: in = c < 128 && strchr("!\"#%&'()*,-./:;?@[\\]_{}", (int)c) && c; break;
    case CS_URL: in = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c < 128 && c && strchr("-._~:/?#[]@!$&'()*+,;=%", (int)c)); break;
    case CS_CUSTOM:
        in = 0;
        for (ios_va i = 0; h->u.url.text && i < str_length(h->u.url.text); i++) if (str_char(h->u.url.text, i) == c) in = 1;
        break;
    default: in = 0;
    }
    return in != inverted;
}
static void cs_whitespace(ios_reg *r) { r[0] = cset_new(CS_WHITESPACE, 0, 0); }
static void cs_newline(ios_reg *r) { r[0] = cset_new(CS_NEWLINE, 0, 0); }
static void cs_whitespace_newline(ios_reg *r) { r[0] = cset_new(CS_WHITESPACE_NEWLINE, 0, 0); }
static void cs_alnum(ios_reg *r) { r[0] = cset_new(CS_ALNUM, 0, 0); }
static void cs_digit(ios_reg *r) { r[0] = cset_new(CS_DIGIT, 0, 0); }
static void cs_letter(ios_reg *r) { r[0] = cset_new(CS_LETTER, 0, 0); }
static void cs_lower(ios_reg *r) { r[0] = cset_new(CS_LOWER, 0, 0); }
static void cs_upper(ios_reg *r) { r[0] = cset_new(CS_UPPER, 0, 0); }
static void cs_punct(ios_reg *r) { r[0] = cset_new(CS_PUNCT, 0, 0); }
static void cs_url_allowed(ios_reg *r) { r[0] = cset_new(CS_URL, 0, 0); }
static void cs_with_chars(ios_reg *r) { r[0] = cset_new(CS_CUSTOM, r[2], 0); }
static void cs_inverted(ios_reg *r)
{
    struct hobj *h = H(r[0]);
    r[0] = h ? cset_new(h->u.url.directory & 255, h->u.url.text, !(h->u.url.directory & 0x100)) : 0;
}
static void cs_is_member(ios_reg *r) { r[0] = cset_has(r[0], (ios_va)(r[2] & 0xffff)); }
static void s_componentsBySet(ios_reg *r)          /* -componentsSeparatedByCharactersInSet: */
{
    ios_va set = r[2], arr = arr_new(cls_array), n = str_length(r[0]), start = 0;
    for (ios_va i = 0; i <= n; i++) {
        if (i < n && !cset_has(set, str_char(r[0], i))) continue;
        ios_reg a[4] = { r[0], 0, start, i - start };
        s_substringWithRange(a);
        arr_add(H(arr), a[0]);
        start = i + 1;
    }
    r[0] = ios_objc_autorelease(arr);
}
static void s_trimBySet(ios_reg *r)                /* -stringByTrimmingCharactersInSet: */
{
    ios_va set = r[2], n = str_length(r[0]), a = 0, b = n;
    while (a < b && cset_has(set, str_char(r[0], a))) a++;
    while (b > a && cset_has(set, str_char(r[0], b - 1))) b--;
    ios_reg x[4] = { r[0], 0, a, b - a };
    s_substringWithRange(x);
    r[0] = x[0];
}
static void s_rangeOfSet(ios_reg *r)               /* -rangeOfCharacterFromSet: (an NSRange in two registers) */
{
    ios_va n = str_length(r[0]), found = (ios_va)INT64_MAX;
    for (ios_va i = 0; i < n; i++) if (cset_has(r[2], str_char(r[0], i))) { found = i; break; }
    if (ios_guest64) { r[0] = found; r[1] = found == (ios_va)INT64_MAX ? 0 : 1; return; }
    ios_wr32(r[12], found == (ios_va)INT64_MAX ? INT32_MAX : (uint32_t)found);
    ios_wr32(r[12] + 4, found == (ios_va)INT64_MAX ? 0 : 1);
}

static ios_va block_call(ios_va block, ios_va a, ios_va b, ios_va c);
/* ---- NSPredicate (block form), and the collection methods that take or return arrays ------------------------ */

static void pred_with_block(ios_reg *r)            /* +predicateWithBlock: */
{
    ios_va p = hobj_new(K_PRED, ios_objc_class("NSPredicate"));
    H(p)->u.num.i = (int64_t)ios_objc_retain(r[2]);
    r[0] = ios_objc_autorelease(p);
}
static int pred_test(ios_va pred, ios_va object)
{
    struct hobj *h = H(pred);
    return h && h->kind == K_PRED && (ios_call(ios_rdp((ios_va)h->u.num.i + (ios_guest64 ? 16 : 12)),
                                               (ios_va)h->u.num.i, object, 0, 0, NULL, 0) & 0xff);
}
static void pred_evaluate(ios_reg *r) { r[0] = pred_test(r[0], r[2]); }
static void a_filteredByPredicate(ios_reg *r)
{
    struct hobj *h = arr_of(r[0]);
    ios_va out = arr_new(cls_array);
    for (ios_va i = 0; h && i < h->u.arr.n; i++)
        if (pred_test(r[2], h->u.arr.item[i])) arr_add(H(out), h->u.arr.item[i]);
    r[0] = ios_objc_autorelease(out);
}
static void a_filterUsingPredicate(ios_reg *r)     /* -[NSMutableArray filterUsingPredicate:] */
{
    struct hobj *h = arr_of(r[0]);
    ios_va kept = 0;
    for (ios_va i = 0; h && i < h->u.arr.n; i++) {
        if (pred_test(r[2], h->u.arr.item[i])) h->u.arr.item[kept++] = h->u.arr.item[i];
        else ios_objc_release(NULL, h->u.arr.item[i]);
    }
    if (h) h->u.arr.n = kept;
}
static void a_indexOfObject(ios_reg *r)
{
    ios_va index = arr_find(arr_of(r[0]), r[2]);
    r[0] = index != UINT64_MAX ? index : (ios_guest64 ? INT64_MAX : INT32_MAX);
}
static void a_subarray(ios_reg *r)                 /* -subarrayWithRange: */
{
    struct hobj *h = arr_of(r[0]);
    ios_va out = arr_new(cls_array);
    arr_extend(H(out), h, r[2], r[3]);
    r[0] = ios_objc_autorelease(out);
}
static void a_arrayByAddingObject(ios_reg *r)
{
    struct hobj *h = arr_of(r[0]);
    ios_va out = arr_new(cls_array);
    struct hobj *dst = H(out);
    if (!arr_reserve(dst, h ? h->u.arr.n + 1 : 1)) {
        ios_objc_release(NULL, out);
        r[0] = 0;
        return;
    }
    arr_extend(dst, h, 0, UINT64_MAX);
    arr_add(dst, r[2]);
    r[0] = ios_objc_autorelease(out);
}
static void a_joined(ios_reg *r)                   /* -componentsJoinedByString: */
{
    struct hobj *h = arr_of(r[0]);
    ios_va count = h ? h->u.arr.n : 0, sep = r[2];
    /* Preserve ns_utf8(NULL) for a missing separator or array entry. */
    ios_va null_text = 0;
    if (count > 1 && !sep) sep = null_text = ns_string("(null)");
    ios_va gap = count > 1 ? str_length(sep) : 0, total = 0;
    for (ios_va i = 0; i < count; ++i) {
        ios_va piece = h->u.arr.item[i];
        if (!piece && !null_text) null_text = ns_string("(null)");
        total += str_length(piece ? piece : null_text) + (i ? gap : 0);
        if (total > STR_MAX_UNITS) { r[0] = 0; return; }
    }
    ios_va obj = str_alloc_units(cls_string, total);
    if (!obj) { r[0] = 0; return; }
    uint16_t *out = gp(ios_rdp(obj + F2));
    for (ios_va i = 0; i < count; ++i) {
        if (i && gap) {
            str_copy_units(out, sep, 0, gap);
            out += gap;
        }
        ios_va piece = h->u.arr.item[i] ? h->u.arr.item[i] : null_text;
        ios_va n = str_length(piece);
        str_copy_units(out, piece, 0, n);
        out += n;
    }
    r[0] = ios_objc_autorelease(obj);
}
static void a_isEqualToArray(ios_reg *r)
{
    struct hobj *a = arr_of(r[0]), *b = arr_of(r[2]);
    int equal = a && b && a->u.arr.n == b->u.arr.n;
    for (ios_va i = 0; equal && i < a->u.arr.n; i++) equal = obj_equal(a->u.arr.item[i], b->u.arr.item[i]);
    r[0] = equal;
}
static void a_enumerate(ios_reg *r)                /* -enumerateObjectsUsingBlock: (obj, idx, BOOL *stop) */
{
    static ios_va stop;
    if (!stop) stop = ios_calloc(8);
    struct hobj *h = arr_of(r[0]);
    for (ios_va i = 0; h && i < h->u.arr.n; i++) {
        ios_wr32(stop, 0);
        block_call(r[2], h->u.arr.item[i], i, stop);
        h = arr_of(r[0]);
        if (ios_rd32(stop) & 0xff) break;
    }
}
static void ma_removeObject(ios_reg *r)
{
    struct hobj *h = arr_of(r[0]);
    ios_va kept = arr_find(h, r[2]);
    if (kept == UINT64_MAX) return;
    ios_va first = h->u.arr.item[kept];
    for (ios_va i = kept + 1; i < h->u.arr.n; ++i) {
        ios_va item = h->u.arr.item[i];
        if (obj_equal(item, first)) ios_objc_release(NULL, item);
        else h->u.arr.item[kept++] = item;
    }
    h->u.arr.n = kept;
    ios_objc_release(NULL, first);
}
static void ma_removeLastObject(ios_reg *r)
{
    struct hobj *h = arr_of(r[0]);
    if (h && h->u.arr.n) ios_objc_release(NULL, h->u.arr.item[--h->u.arr.n]);
}
static void ma_setArray(ios_reg *r)
{
    struct hobj *h = arr_of(r[0]), *o = arr_of(r[2]);
    if (!h || h == o) return;
    arr_clear(h, o && o->u.arr.n > 2);
    arr_extend(h, o, 0, UINT64_MAX);
}
static void dd_since_now(ios_reg *r)               /* -timeIntervalSinceNow */
{
    struct hobj *h = H(r[0]);
    ios_ret_double(r, (h ? h->u.date : 0) - now_seconds());
}
static void dd_with_1970(ios_reg *r)               /* +dateWithTimeIntervalSince1970: */
{
    ios_va d = hobj_new(K_DATE, r[0]);
    H(d)->u.date = ios_arg_double(r, 0, 2);
    r[0] = ios_objc_autorelease(d);
}
static void dd_reference(ios_reg *r)               /* -timeIntervalSinceReferenceDate: 2001-01-01 */
{
    struct hobj *h = H(r[0]);
    ios_ret_double(r, (h ? h->u.date : 0) - 978307200.0);
}
static void dd_compare(ios_reg *r)
{
    struct hobj *a = H(r[0]), *b = H(r[2]);
    double x = a ? a->u.date : 0, y = b ? b->u.date : 0;
    r[0] = x < y ? (ios_va)-1 : x > y;
}
/* NSValue holding a pointer or an unretained object. */
static void v_with_pointer(ios_reg *r)
{
    ios_va v = hobj_new(K_NUMBER, r[0]);
    H(v)->u.num.i = (int64_t)r[2];
    r[0] = ios_objc_autorelease(v);
}
static void v_pointer_value(ios_reg *r) { struct hobj *h = H(r[0]); r[0] = h ? (ios_va)h->u.num.i : 0; }


/* NSValue holding a struct: the raw bytes and their @encode string.  CGFloat is a double on a 64-bit guest, a float
 * on a 32-bit one, and a homogeneous float aggregate comes back in the vector registers. */
static ios_va v_make_struct(ios_va cls, const void *bytes, size_t size, ios_va encoding)
{
    ios_va v = hobj_new(K_DATA, cls);
    struct hobj *h = H(v);
    if (!h) return 0;
    if (!data_set(h, bytes, size)) { ios_objc_release(NULL, v); return 0; }
    h->pos = encoding ? ios_strdup(gstr(encoding)) : 0;
    return v;
}
static size_t v_encoded_size(const char *type)       /* the size of a struct of CGFloat-typed fields, or a scalar */
{
    if (!strncmp(type, "{CGRect", 7) || !strncmp(type, "{CGRect=", 8)) return ios_guest64 ? 32 : 16;
    if (!strncmp(type, "{CGSize", 7) || !strncmp(type, "{CGPoint", 8)) return ios_guest64 ? 16 : 8;
    if (!strncmp(type, "{CGAffineTransform", 18)) return ios_guest64 ? 48 : 24;
    if (!strncmp(type, "{_NSRange", 9) || !strncmp(type, "{NSRange", 8)) return 2 * W;
    switch (type[0]) { case 'c': case 'C': case 'B': return 1; case 's': case 'S': return 2; case 'i': case 'I': case 'f': return 4;
                       case 'd': case 'q': case 'Q': case 'l': case 'L': case '^': case '@': return 8; default: return 0; }
}
static void v_value_withType(ios_reg *r)             /* +value:withObjCType: (bytes, type) */
{
    const char *type = r[3] ? gstr(r[3]) : "";
    size_t size = v_encoded_size(type);
    r[0] = ios_objc_autorelease(v_make_struct(r[0], gp(r[2]), size, r[3]));
}
static void v_getValue(ios_reg *r)                   /* -getValue: */
{
    struct hobj *h = H(r[0]);
    if (h && h->kind == K_DATA && r[2]) memcpy(gp(r[2]), h->u.data.p, h->u.data.n);
}
static void v_objCType(ios_reg *r) { struct hobj *h = H(r[0]); r[0] = h ? h->pos : 0; }
static void v_hfa_result(ios_reg *r)                 /* CGPoint/CGSize/CGRect values: doubles in d0.. */
{
    struct hobj *h = H(r[0]);
    if (!ios_guest64 || !h || h->kind != K_DATA) return;
    ios_ret_hfa((const double *)h->u.data.p, (unsigned)(h->u.data.n / 8));
}
static void v_with_hfa(ios_reg *r)                   /* +valueWithCGPoint:/CGSize:/CGRect: (doubles in d0..) */
{
    double d[4];
    size_t fields = r[1] == ios_objc_sel("valueWithCGRect:") ? 4 : 2;
    for (size_t i = 0; i < fields; i++) d[i] = ios_arg_double(r, (unsigned)i, 0);
    r[0] = ios_objc_autorelease(v_make_struct(r[0], d, fields * 8, 0));
}

static void s_setCharacters(ios_va s, ios_va chars, ios_va n)
{
    ios_va buf = ios_malloc(n * 2 + 2);
    memcpy(gp(buf), gp(chars), n * 2);
    ((uint16_t *)gp(buf))[n] = 0;
    ios_wr32(s + F1, STR_FLAGS | STR_UTF16 | STR_OWNED);
    ios_wrp(s + F2, buf);
    ios_wr32(s + F3, (uint32_t)n);
}
static void s_initWithCharacters(ios_reg *r)
{
    s_setCharacters(r[0], r[2], r[3]);
    if (getenv("LUNARIA_TRACE_IOS_STR")) {
        char *text = ns_utf8(r[0]);
        fprintf(stderr, "[str] %.3000s\n", text);
        free(text);
    }
}
static void s_withCharacters(ios_reg *r)
{
    ios_va s = ios_objc_new_object(r[0], 0);
    s_setCharacters(s, r[2], r[3]);
    r[0] = ios_objc_autorelease(s);
}
static void s_getCharactersRange(ios_reg *r)        /* -getCharacters:range: (buffer, NSRange) */
{
    ios_va len = str_length(r[0]), start = r[3];
    if (start >= len || !r[4]) return;
    ios_va n = len - start;
    str_copy_units(gp(r[2]), r[0], start, n < r[4] ? n : r[4]);
}
static void s_getCharacters(ios_reg *r)
{
    str_copy_units(gp(r[2]), r[0], 0, str_length(r[0]));
}
static void s_initWithCString(ios_reg *r) { const char *u = gstr(r[2]); str_set_utf8(r[0], u, strlen(u)); }
static void s_initWithBytesNoCopy(ios_reg *r) { str_set_utf8(r[0], gp(r[2]), r[3]); }
static void s_getCString(ios_reg *r)
{
    ios_va obj = r[0], dst = r[2], capacity = r[3];
    const char *encoding;
    switch (ios_arg(r, 4)) {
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
static void s_cStringUsingEncoding(ios_reg *r) { s_UTF8String(r); }
static void s_lengthOfBytes(ios_reg *r) { r[0] = str_utf8_length(r[0]); }
static void s_stringWithCString(ios_reg *r)
{
    const char *u = gstr(r[2]);
    r[0] = ios_objc_autorelease(str_new(u, strlen(u), cls_string));
}
static void s_pad(ios_reg *r)                 /* stringByPaddingToLength:withString:startingAtIndex: */
{
    ios_va n = r[2];
    ios_va obj = str_alloc_units(cls_string, n);
    if (!obj) { r[0] = 0; return; }
    uint16_t *out = gp(ios_rdp(obj + F2));
    struct str_reader src = str_reader(r[0]);
    size_t prefix = MIN(src.length, n);
    str_copy_view(out, src.view, 0, prefix);
    if (prefix < n) {
        struct str_reader pad = str_reader(r[3]);
        if (!pad.length) pad = (struct str_reader){.view.bytes = (const uint8_t *)" ", .length = 1};
        size_t start = ios_arg(r, 4) % pad.length;
        size_t remaining = n - prefix;
        size_t filled = MIN(pad.length, remaining);
        size_t tail = MIN(pad.length - start, filled);
        out += prefix;
        str_copy_view(out, pad.view, start, tail);
        str_copy_view(out + tail, pad.view, 0, filled - tail);
        /* Repeat the rotated pattern by doubling the initialized region. */
        while (filled < remaining) {
            size_t count = MIN(remaining - filled, filled);
            memcpy(out + filled, out, count * sizeof *out);
            filled += count;
        }
    }
    r[0] = ios_objc_autorelease(obj);
}

/* A block's invoke pointer is at +12; its arguments follow the block itself. */
static ios_va block_call(ios_va block, ios_va a, ios_va b, ios_va c)
{
    return ios_call(ios_rdp(block + (ios_guest64 ? 16 : 12)), block, a, b, c, NULL, 0);
}
static void d_enumerate(ios_reg *r)             /* enumerateKeysAndObjectsUsingBlock: */
{
    static ios_va stop;
    if (!stop) stop = ios_calloc(8);
    struct hobj *h = dict_of(r[0]);
    for (ios_va i = 0; h && i < h->u.dict.n; i++) {
        ios_wr32(stop, 0);
        block_call(r[2], h->u.dict.key[i], h->u.dict.val[i], stop);
        h = dict_of(r[0]);
        if (ios_rd32(stop) & 0xff) break;
    }
}
static void d_allKeysForObject(ios_reg *r)
{
    struct hobj *h = dict_of(r[0]);
    ios_va a = arr_new(cls_array);
    for (ios_va i = 0; h && i < h->u.dict.n; i++)
        if (obj_equal(h->u.dict.val[i], r[2])) arr_add(H(a), h->u.dict.key[i]);
    r[0] = ios_objc_autorelease(a);
}
static void loc_objectForKey(ios_reg *r)
{
    char *k = ns_utf8(r[2]);
    r[0] = ns_string(luna_streq(k, "NSLocaleCountryCode") ? "US" : luna_streq(k, "NSLocaleLanguageCode") ? "en" :
                     luna_streq(k, "NSLocaleCurrencyCode") ? "USD" : "en_US");
    free(k);
}
static void loc_identifier(ios_reg *r) { r[0] = ns_string("en_US"); }


/* NSSet: an array-backed set (membership by isEqual:). */
static void set_add(ios_reg *r)
{
    struct hobj *h = arr_of(r[0]);
    if (h && arr_find(h, r[2]) == UINT64_MAX) arr_add(h, r[2]);
}
static void set_anyObject(ios_reg *r) { a_firstObject(r); }
static void set_allObjects(ios_reg *r) { a_copy(r); ios_wrp(r[0], cls_array); ios_objc_autorelease(r[0]); }
static void set_set(ios_reg *r) { r[0] = ios_objc_autorelease(arr_new(r[0])); }
static void set_withArray(ios_reg *r)
{
    ios_va s = arr_new(r[0]), src = r[2];
    struct hobj *o = arr_of(src);
    for (ios_va i = 0; o && i < o->u.arr.n; i++) { ios_reg a[3] = { s, 0, o->u.arr.item[i] }; set_add(a); }
    r[0] = ios_objc_autorelease(s);
}
static void collection_objectEnumerator(ios_reg *r)
{
    struct hobj *h = arr_of(r[0]);
    ios_va e = arr_new(cls_enum);
    arr_extend(H(e), h, 0, UINT64_MAX);
    r[0] = ios_objc_autorelease(e);
}
static void collection_reverseEnumerator(ios_reg *r)
{
    struct hobj *h = arr_of(r[0]);
    ios_va e = arr_new(cls_enum);
    struct hobj *dst = H(e);
    if (h && arr_reserve(dst, h->u.arr.n))
        for (ios_va i = h->u.arr.n; i; --i)
            dst->u.arr.item[dst->u.arr.n++] = ios_objc_retain(h->u.arr.item[i - 1]);
    r[0] = ios_objc_autorelease(e);
}
ios_va ns_set(void) { return ios_objc_autorelease(arr_new(ios_objc_class("NSMutableSet"))); }
void ns_set_add(ios_va set, ios_va object) { ios_reg a[3] = { set, 0, object }; set_add(a); }

static ios_va cookie_key(ios_va props, const char *key)
{
    return ns_dict_get(props, ns_string(key));
}
static void cookie_create(ios_reg *r)
{
    ios_va props = r[2];
    const char *required[] = { "Name", "Value", "Domain", "Path" };
    r[0] = 0;
    for (unsigned i=0; i<4; i++) {
        ios_va s = cookie_key(props, required[i]);
        if (!is_string(s) || (i!=1 && !str_length(s))) return;
    }
    ios_va cookie = hobj_new(K_DICT, ios_objc_class("NSHTTPCookie"));
    ios_reg args[] = {cookie,0,props};
    d_addEntries(args);
    r[0] = ios_objc_autorelease(cookie);
}
static void cookie_prop(ios_reg *r)
{
    char key[64];
    snprintf(key,sizeof key,"%s",gstr(r[1]));
    key[0] -= 'a'-'A';
    r[0]=cookie_key(r[0],key);
}
static void cookie_properties(ios_reg *r) { d_copy(r); r[0]=ios_objc_autorelease(r[0]); }
static ios_va cookie_store, stored_cookies;
static void cookie_shared(ios_reg *r)
{
    if (!cookie_store) {
        cookie_store=ios_objc_new_object(r[0],0);
        stored_cookies=arr_new(cls_marray);
    }
    r[0]=cookie_store;
}
static void cookie_set(ios_reg *r)
{
    ios_va c=r[2];
    if (!c) return;
    struct hobj *items=arr_of(stored_cookies);
    if (!items) return;
    for (unsigned i=0; i<items->u.arr.n; i++) {
        ios_va old=items->u.arr.item[i];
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
    ios_va *seen;
    size_t count, capacity;
    int failed;
};

/* Property lists are trees. Reject recursive containers instead of
 * serializing them as keyed-archive object references. */
static plist_t property_list(ios_va obj, GSList *parents)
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
    ios_va n=dict ? h->u.dict.n : h->u.arr.n;
    plist_t result=dict ? plist_new_dict() : plist_new_array();
    for (ios_va i=0; i<n; i++) {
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
plist_t ns_property_list(ios_va obj) { return property_list(obj,NULL); }
ios_va ns_date(double seconds)
{
    ios_va obj=hobj_new(K_DATE,cls_date);
    H(obj)->u.date=seconds;
    return ios_objc_autorelease(obj);
}
static void archive_class(struct keyed_writer *a,plist_t node,ios_va type)
{
        const char *name=ios_objc_class_name(type);
        plist_t cls=plist_new_dict(), chain=plist_new_array();
        for (ios_va c=type; c; c=ios_rdp(c+W))
            plist_array_append_item(chain,plist_new_string(ios_objc_class_name(c)));
        plist_dict_set_item(cls, "$classes", chain);
        plist_dict_set_item(cls, "$classname", plist_new_string(name));
        plist_dict_set_item(node, "$class", plist_new_uid(plist_array_get_size(a->objects)));
        plist_array_append_item(a->objects, cls);
        /* Keep UID indices aligned across class records. */
        if (a->count == a->capacity) {
            size_t n = a->capacity * 2;
            ios_va *items = realloc(a->seen, n * sizeof *items);
            if (items) { a->capacity = n; a->seen = items; } else a->failed = 1;
        }
        if (!a->failed) a->seen[a->count++] = 0;
}
static plist_t archive_ref(struct keyed_writer *a, ios_va obj)
{
    if (!obj || a->failed) return plist_new_uid(0);
    for (size_t i = 0; i < a->count; i++)
        if (a->seen[i] == obj) return plist_new_uid(i + 1);
    if (a->count == a->capacity) {
        size_t n = a->capacity ? a->capacity * 2 : 16;
        ios_va *items = realloc(a->seen, n * sizeof *items);
        if (!items) { a->failed = 1; return plist_new_uid(0); }
        a->seen = items;
        a->capacity = n;
    }
    ios_va index = plist_array_get_size(a->objects);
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
        ios_va count = dict ? h->u.dict.n : h->u.arr.n;
        plist_t values = plist_new_array();
        plist_t keys = dict ? plist_new_array() : NULL;
        node = plist_new_dict();
        for (ios_va i = 0; i < count; i++) {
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
        ios_va coder=hobj_new(K_CODER,ios_objc_class("NSKeyedArchiver"));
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
static char *archive_bytes(ios_va root,uint32_t *length)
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
static void archive_to_data(ios_reg *r)
{
    uint32_t n=0;
    char *bytes=archive_bytes(r[2],&n);
    r[0]=bytes ? ns_data(bytes,n) : 0;
    plist_mem_free(bytes);
}
static void archive_to_file(ios_reg *r)
{
    char *name=ns_utf8(r[3]);
    uint32_t length=0;
    char *bytes=archive_bytes(r[2],&length);
    r[0]=bytes && !ios_write_file(name,bytes,length,1);
    plist_mem_free(bytes); free(name);
}
static void dt_write_file(ios_reg *r)
{
    char *name=ns_utf8(r[2]);
    struct hobj *h=H(r[0]);
    r[0]=h && !ios_write_file(name,h->u.data.p,h->u.data.n,(uint8_t)r[3]!=0);
    free(name);
}

struct keyed_reader { plist_t objects; ios_va *cache, count; int failed; };

static ios_va unarchive_ref(struct keyed_reader *a, plist_t ref)
{
    uint64_t i = 0;
    if (plist_get_node_type(ref) != PLIST_UID) { a->failed = 1; return 0; }
    plist_get_uid_val(ref, &i);
    if (!i || a->failed) return 0;
    if (i >= a->count) { a->failed = 1; return 0; }
    if (a->cache[i]) return a->cache[i];
    plist_t node = plist_array_get_item(a->objects, i);
    ios_va obj = 0;
    switch (plist_get_node_type(node)) {
    case PLIST_STRING: obj = ns_string(plist_get_string_ptr(node, NULL)); break;
    case PLIST_INT: { uint64_t v; plist_get_uint_val(node, &v); obj = ns_number_int(v); break; }
    case PLIST_BOOLEAN: { uint8_t v; plist_get_bool_val(node, &v); obj = ns_number_int(v); break; }
    case PLIST_REAL: { double v; plist_get_real_val(node, &v); obj = ns_number_double(v); break; }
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
        if (luna_streq(name, "NSDate")) {
            double t;
            plist_t time=plist_dict_get_item(node,"NS.time");
            if (plist_get_node_type(time)!=PLIST_REAL) break;
            plist_get_real_val(time,&t);
            obj=ios_objc_autorelease(hobj_new(K_DATE,cls_date));
            H(obj)->u.date=t+978307200.0;
            break;
        }
        int dict = luna_streq(name, "NSDictionary") || luna_streq(name, "NSMutableDictionary");
        if (!dict && strcmp(name, "NSArray") && strcmp(name, "NSMutableArray") &&
            strcmp(name, "NSSet") && strcmp(name, "NSMutableSet")) {
            ios_va cls=ios_objc_class(name);
            if (!ios_objc_responds(cls,ios_objc_sel("initWithCoder:"))) break;
            ios_va coder=hobj_new(K_CODER,ios_objc_class("NSKeyedUnarchiver"));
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
            ios_va v = unarchive_ref(a, plist_array_get_item(values,j));
            if (dict) {
                ios_va k = unarchive_ref(a, plist_array_get_item(keys,j));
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
static char *coder_key(ios_va obj)
{
    char *s=ns_utf8(obj);
    if (*s!='$') return s;
    char *escaped=malloc(strlen(s)+2);
    escaped[0]='$'; strcpy(escaped+1,s); free(s);
    return escaped;
}
static void coder_encode(ios_reg *r)
{
    struct hobj *c=H(r[0]);
    const char *sel=gstr(r[1]);
    plist_t v;
    ios_va key=r[3];
    if (luna_streq(sel, "encodeObject:forKey:")) v=archive_ref(c->u.coder.writer,r[2]);
    else if (luna_streq(sel, "encodeBool:forKey:")) v=plist_new_bool((uint8_t)r[2]!=0);
    else if (luna_streq(sel, "encodeFloat:forKey:")) {
        float f; memcpy(&f,r+2,4); v=plist_new_real(f);
    } else if (luna_streq(sel, "encodeDouble:forKey:") || luna_streq(sel, "encodeInt64:forKey:")) {
        key=ios_arg(r,4);
        if (sel[6]=='D') { double d; memcpy(&d,r+2,8); v=plist_new_real(d); }
        else v=plist_new_int((int64_t)(((uint64_t)r[3]<<32)|r[2]));
    } else v=plist_new_int((int32_t)r[2]);
    char *name=coder_key(key);
    plist_dict_set_item(c->u.coder.node,name,v);
    free(name);
}
static void coder_decode(ios_reg *r)
{
    struct hobj *c=H(r[0]);
    char *key=coder_key(r[2]);
    plist_t v=plist_dict_get_item(c->u.coder.node,key);
    free(key);
    const char *sel=gstr(r[1]);
    if (luna_streq(sel, "containsValueForKey:")) { r[0]=v!=NULL; return; }
    if (luna_streq(sel, "decodeObjectForKey:")) { r[0]=v ? unarchive_ref(c->u.coder.reader,v) : 0; return; }
    int64_t n=0; double d=0;
    if (v && plist_get_node_type(v)==PLIST_REAL) plist_get_real_val(v,&d);
    else {
        if (v && plist_get_node_type(v)==PLIST_BOOLEAN) { uint8_t b; plist_get_bool_val(v,&b); n=b; }
        else if (v) plist_get_int_val(v,&n);
        d=(double)n;
    }
    if (luna_streq(sel, "decodeDoubleForKey:")) ios_ret_double(r,d);
    else if (luna_streq(sel, "decodeFloatForKey:")) { float f=d; memcpy(r,&f,4); }
    else { r[0]=n; r[1]=(uint64_t)n>>32; }
}
static ios_va unarchive_doc(plist_t doc)
{
    ios_va obj=0;
        struct keyed_reader a = { .objects = plist_dict_get_item(doc, "$objects") };
        a.count = plist_array_get_size(a.objects);
        a.cache = calloc(a.count, sizeof *a.cache);
        if (a.count && a.cache) {
            ios_va root = unarchive_ref(&a, plist_dict_get_item(plist_dict_get_item(doc,"$top"), "root"));
            if (!a.failed) obj = root;
        }
        free(a.cache);
    return obj;
}
static void unarchive_from_data(ios_reg *r)
{
    uint32_t n=0;
    const uint8_t *bytes=ns_data_bytes(r[2],&n);
    plist_t doc=NULL;
    r[0]=bytes && plist_from_bin((const char *)bytes,n,&doc)==PLIST_ERR_SUCCESS ? unarchive_doc(doc) : 0;
    plist_free(doc);
}
static void unarchive_from_file(ios_reg *r)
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

static ios_va url_parse(ios_va cls, const char *str)
{
    char *scheme=NULL, *host=NULL, *path=NULL;
    if (strpbrk(str," \t\r\n") || !g_uri_split(str,G_URI_FLAGS_NONE,&scheme,NULL,&host,NULL,&path,NULL,NULL,NULL)) return 0;
    ios_va obj=hobj_new(K_FILE_URL,cls);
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
static void url_from_string(ios_reg *r)
{
    if (!is_string(r[2])) { r[0]=0; return; }
    char *s=ns_utf8(r[2]);
    r[0]=url_parse(r[0],s);
    free(s);
}
static void url_host(ios_reg *r) { r[0]=H(r[0])->u.url.host; }
static void url_scheme(ios_reg *r) { r[0]=H(r[0])->u.url.scheme; }
static void url_string(ios_reg *r) { r[0]=H(r[0])->u.url.text; }
static ios_va file_url(ios_va cls, const char *name, int directory)
{
    char path[1024];
    if (ios_host_absolute(name, path)) return 0;
    char *escaped=g_filename_to_uri(path,NULL,NULL);
    if (!escaped) return 0;
    char *dir = directory && path[1] ? g_strconcat(escaped, "/", NULL) : NULL;
    ios_va url = url_parse(cls, dir ? dir : escaped);
    g_free(dir);
    g_free(escaped);
    return url;
}
ios_va ns_file_url(const char *path, int directory) { return ios_objc_autorelease(file_url(ios_objc_class("NSURL"), path, directory)); }
/* Access to a file the app was handed is granted to the sandbox on request and never needs releasing. */
static void url_scoped_access(ios_reg *r)
{
    ios_va path = ios_objc_send(r[0], "path", 0, 0, 0);
    if (path) ios_host_grant_file(ns_utf8(path));
    r[0] = 1;
}
static void url_scoped_release(ios_reg *r) { (void)r; }
/* A bookmark of a plain host file is its path; resolving it makes the file URL again. */
static void url_bookmark(ios_reg *r)
{
    ios_va path = ios_objc_send(r[0], "path", 0, 0, 0);
    r[0] = path ? str_utf8_data(path, 1) : 0;
}
static void url_resolve_bookmark(ios_reg *r)
{
    struct hobj *h = r[2] ? H(r[2]) : NULL;
    if (r[5]) ios_wr32(r[5], 0);                                            /* never stale */
    if (!h || h->kind != K_DATA) { r[0] = 0; return; }
    char *path = g_strndup((const char *)h->u.data.p, h->u.data.n);
    r[0] = ios_objc_autorelease(file_url(ios_objc_class("NSURL"), path, 0));
    g_free(path);
}
static void url_not_reference(ios_reg *r) { r[0] = 0; }                   /* paths, never /.file/id= references */
static void url_from_path(ios_reg *r)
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
static void url_path(ios_reg *r)
{
    struct hobj *h = H(r[0]);
    r[0] = h && h->kind == K_FILE_URL ? h->u.url.path : 0;
}
static void url_with_string_relative(ios_reg *r)    /* +URLWithString:relativeToURL: */
{
    if (!is_string(r[2])) { r[0] = 0; return; }
    struct hobj *base = H(r[3]);
    char *s = ns_utf8(r[2]);
    if (base && base->kind == K_FILE_URL && base->u.url.text) {
        char *b = ns_utf8(base->u.url.text);
        char *joined = g_uri_resolve_relative(b, s, G_URI_FLAGS_NONE, NULL);
        r[0] = joined ? url_parse(r[0], joined) : 0;
        g_free(joined);
        free(b);
    } else r[0] = url_parse(r[0], s);
    free(s);
}
static void url_nothing(ios_reg *r) { r[0] = 0; }
static void url_self(ios_reg *r) { (void)r; }
static void url_is_file(ios_reg *r)
{
    struct hobj *h = H(r[0]);
    ios_va scheme = h && h->kind == K_FILE_URL ? h->u.url.scheme : 0;
    struct str_view file = {.bytes = (const uint8_t *)"file"};
    r[0] = scheme && str_length(scheme) == 4 && str_matches(str_view_of(scheme), 0, file, 4);
}
static void url_last_component(ios_reg *r)
{
    url_path(r);
    r[0] = path_slice(r[0], PATH_COMPONENT);
}
static void url_path_extension(ios_reg *r)
{
    url_path(r);
    r[0] = path_slice(r[0], PATH_EXTENSION);
}
static void url_delete_last(ios_reg *r)
{
    struct hobj *h = H(r[0]);
    if (!h || h->kind != K_FILE_URL || !h->u.url.path) { r[0] = 0; return; }
    char *path = ns_utf8(h->u.url.path);
    char *slash = strrchr(path, '/');
    if (slash && slash != path) *slash = 0; else if (slash) slash[1] = 0;
    r[0] = ns_file_url(path, 1);
    free(path);
}
static void url_append_component(ios_reg *r)
{
    struct hobj *h = H(r[0]);
    if (!h || h->kind != K_FILE_URL || !is_string(r[2])) { r[0] = 0; return; }
    char *base = ns_utf8(h->u.url.path), *component = ns_utf8(r[2]), *path = NULL;
    r[0] = asprintf(&path, "%s/%s", base, component) < 0 ? 0 :
        file_url(ios_objc_class("NSURL"), path, r[3] != 0);
    free(path); free(base); free(component);
}
struct url_request {
    ios_va isa, url, policy, method, body, headers, cookies;
    double timeout;
};
static void request_init(ios_reg *r)
{
    struct url_request *q=gp(r[0]);
    q->url=ios_objc_retain(r[2]); q->policy=r[3]; q->cookies=1;
    memcpy(&q->timeout,gp(r[13]),sizeof q->timeout);
    q->method=ios_objc_retain(ns_string("GET"));
}
static void request_factory(ios_reg *r)
{
    r[0]=ios_objc_new_object(r[0],0);
    request_init(r);
    if (!strcmp(gstr(r[1]),"requestWithURL:")) {
        struct url_request *q=gp(r[0]);
        q->policy=0; q->timeout=60;
    }
    r[0]=ios_objc_autorelease(r[0]);
}
static void request_property(ios_reg *r)
{
    struct url_request *q=gp(r[0]);
    const char *sel=gstr(r[1]);
    ios_va *slot=strstr(sel,"Method") ? &q->method : strstr(sel,"Body") ? &q->body :
                   strstr(sel,"Header") ? &q->headers : &q->url;
    if (!strncmp(sel,"set",3)) {
        ios_va value=ios_objc_retain(r[2]);
        ios_objc_release(NULL,*slot); *slot=value;
    } else r[0]=*slot;
}
static void request_cookie_policy(ios_reg *r) { r[0]=((struct url_request *)gp(r[0]))->cookies; }
static void request_set_cookie_policy(ios_reg *r) { ((struct url_request *)gp(r[0]))->cookies=(uint8_t)r[2]!=0; }
static void request_cache_policy(ios_reg *r) { r[0]=((struct url_request *)gp(r[0]))->policy; }
static void request_set_cache_policy(ios_reg *r) { ((struct url_request *)gp(r[0]))->policy=r[2]; }
static void request_dealloc(ios_reg *r)
{
    struct url_request *q=gp(r[0]);
    ios_objc_release(NULL,q->url); ios_objc_release(NULL,q->method);
    ios_objc_release(NULL,q->body); ios_objc_release(NULL,q->headers);
    ios_free(r[0]-8);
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
    { "NSURL", "-bookmarkDataWithOptions:includingResourceValuesForKeys:relativeToURL:error:", url_bookmark },
    { "NSURL", "+URLByResolvingBookmarkData:options:relativeToURL:bookmarkDataIsStale:error:", url_resolve_bookmark },
    { "NSData", "-base64EncodedStringWithOptions:", dt_base64_encode },
    { "NSData", "+dataWithBase64EncodedString:options:", dt_base64_decode },
    { "NSURL", "-isFileReferenceURL", url_not_reference },
    { "NSURL", "-startAccessingSecurityScopedResource", url_scoped_access }, { "NSURL", "-stopAccessingSecurityScopedResource", url_scoped_release },
    { "NSURL", "+fileURLWithPath:", url_from_path },
    { "NSURL", "+fileURLWithPath:isDirectory:", url_from_path },
    { "NSURL", "+URLWithString:", url_from_string },
    { "NSURL", "+URLWithString:relativeToURL:", url_with_string_relative },
    { "NSURL", "-baseURL", url_nothing }, { "NSURL", "-absoluteURL", url_self }, { "NSURL", "-standardizedURL", url_self },
    { "NSURL", "-relativeString", url_string }, { "NSURL", "-isFileURL", url_is_file },
    { "NSURL", "-lastPathComponent", url_last_component }, { "NSURL", "-pathExtension", url_path_extension },
    { "NSURL", "-URLByDeletingLastPathComponent", url_delete_last },
    { "NSURL", "-host", url_host },
    { "NSURL", "-scheme", url_scheme },
    { "NSURL", "-absoluteString", url_string },
    { "NSURL", "-path", url_path },
    { "NSURL", "-URLByAppendingPathComponent:isDirectory:", url_append_component },
    { "NSObject", "+alloc", m_alloc },
    { "NSObject", "+allocWithZone:", m_alloc },
    { "NSObject", "+new", m_new },
    { "NSObject", "+class", m_self },
    { "NSObject", "+isSubclassOfClass:", m_isSubclassOfClass },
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
    { "NSObject", "-copy", m_copy }, { "NSObject", "-mutableCopy", m_mutableCopy },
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
    { "NSString", "-localizedCaseInsensitiveCompare:", s_caseInsensitiveCompare }, { "NSString", "-localizedCompare:", s_compare },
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
    { "NSNumber", "+numberWithInteger:", n_long }, { "NSNumber", "+numberWithLong:", n_long },
    { "NSNumber", "+numberWithUnsignedInt:", n_uint }, { "NSNumber", "+numberWithUnsignedInteger:", n_ulong },
    { "NSNumber", "+numberWithUnsignedLongLong:", n_ll }, { "NSNumber", "+numberWithChar:", n_int },
    { "NSNumber", "+numberWithUnsignedChar:", n_uint }, { "NSNumber", "+numberWithUnsignedShort:", n_uint },
    { "NSNumber", "-initWithInt:", n_init_int }, { "NSNumber", "-initWithShort:", n_init_int },
    { "NSNumber", "-initWithBool:", n_init_int }, { "NSNumber", "-initWithChar:", n_init_int },
    { "NSNumber", "-initWithInteger:", n_init_long }, { "NSNumber", "-initWithLong:", n_init_long },
    { "NSNumber", "-initWithUnsignedInt:", n_init_uint }, { "NSNumber", "-initWithUnsignedChar:", n_init_uint },
    { "NSNumber", "-initWithUnsignedShort:", n_init_uint }, { "NSNumber", "-initWithUnsignedInteger:", n_init_ulong },
    { "NSNumber", "-initWithUnsignedLong:", n_init_ulong }, { "NSNumber", "-initWithLongLong:", n_init_ll },
    { "NSNumber", "-initWithUnsignedLongLong:", n_init_ll }, { "NSNumber", "-initWithDouble:", n_init_double },
    { "NSNumber", "-initWithFloat:", n_init_float },
    { "NSNumber", "-longValue", n_longLong }, { "NSNumber", "-unsignedLongValue", n_longLong },
    { "NSNumber", "-unsignedIntegerValue", n_longLong }, { "NSNumber", "-unsignedIntValue", n_int32Value },
    { "NSNumber", "-shortValue", n_int32Value }, { "NSNumber", "-charValue", n_int32Value },
    { "NSNumber", "+numberWithShort:", n_int },
    { "NSNumber", "+numberWithBool:", n_int },
    { "NSNumber", "+numberWithUnsignedLong:", n_uint },
    { "NSNumber", "+numberWithLongLong:", n_ll },
    { "NSNumber", "+numberWithDouble:", n_double },
    { "NSNumber", "+numberWithFloat:", n_float },
    { "NSNumber", "-intValue", n_intValue },
    { "NSNumber", "-integerValue", n_longLong },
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
    { "NSArray", "-objectEnumerator", collection_objectEnumerator }, { "NSArray", "-reverseObjectEnumerator", collection_reverseEnumerator },
    { "NSArray", "-objectAtIndex:", a_objectAtIndex },
    { "NSArray", "-objectAtIndexedSubscript:", a_objectAtIndex },
    { "NSArray", "-lastObject", a_lastObject },
    { "NSArray", "-firstObject", a_firstObject },
    { "NSArray", "-containsObject:", a_contains },
    { "NSMutableArray", "-sortUsingSelector:", a_sortUsingSelector }, { "NSArray", "-sortedArrayUsingSelector:", a_sortedUsingSelector },
    { "NSArray", "-copy", a_copy },
    { "NSArray", "-mutableCopy", a_mutableCopy },
    { "NSArray", "-countByEnumeratingWithState:objects:count:", collection_enumerate },
    { "NSEnumerator", "-countByEnumeratingWithState:objects:count:", collection_enumerate },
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
    { "NSDictionary", "-initWithDictionary:", d_addEntries },
    { "NSDictionary", "+dictionaryWithDictionary:", d_withDictionary },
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
    { "NSCharacterSet", "+whitespaceCharacterSet", cs_whitespace }, { "NSCharacterSet", "+newlineCharacterSet", cs_newline },
    { "NSCharacterSet", "+whitespaceAndNewlineCharacterSet", cs_whitespace_newline },
    { "NSCharacterSet", "+alphanumericCharacterSet", cs_alnum }, { "NSCharacterSet", "+decimalDigitCharacterSet", cs_digit },
    { "NSCharacterSet", "+letterCharacterSet", cs_letter }, { "NSCharacterSet", "+lowercaseLetterCharacterSet", cs_lower },
    { "NSCharacterSet", "+uppercaseLetterCharacterSet", cs_upper }, { "NSCharacterSet", "+punctuationCharacterSet", cs_punct },
    { "NSCharacterSet", "+URLQueryAllowedCharacterSet", cs_url_allowed }, { "NSCharacterSet", "+URLPathAllowedCharacterSet", cs_url_allowed },
    { "NSCharacterSet", "+URLHostAllowedCharacterSet", cs_url_allowed }, { "NSCharacterSet", "+URLFragmentAllowedCharacterSet", cs_url_allowed },
    { "NSCharacterSet", "+characterSetWithCharactersInString:", cs_with_chars },
    { "NSCharacterSet", "-invertedSet", cs_inverted }, { "NSCharacterSet", "-characterIsMember:", cs_is_member },
    { "NSString", "-componentsSeparatedByCharactersInSet:", s_componentsBySet },
    { "NSString", "-stringByTrimmingCharactersInSet:", s_trimBySet },
    { "NSString", "-rangeOfCharacterFromSet:", s_rangeOfSet },
    { "NSException", "+raise:format:", exception_raise_format },
    { "NSFileManager", "-URLsForDirectory:inDomains:", fm_urls_for_directory },
    { "FIRCrashlytics", "+crashlytics", crashlytics_shared },
    { "NSException", "+alloc", exception_alloc }, { "NSException", "-initWithName:reason:userInfo:", exception_init },
    { "NSException", "+exceptionWithName:reason:userInfo:", exception_with }, { "NSException", "-name", exception_name },
    { "NSException", "-reason", exception_reason }, { "NSException", "-userInfo", exception_info },
    { "NSException", "-raise", exception_raise }, { "NSException", "-callStackSymbols", exception_symbols },
    { "NSException", "-callStackReturnAddresses", exception_symbols },
    { "NSScanner", "+scannerWithString:", scan_with_string }, { "NSScanner", "-initWithString:", scan_init },
    { "NSScanner", "-scanString:intoString:", scan_string }, { "NSScanner", "-scanUpToString:intoString:", scan_up_to_string },
    { "NSScanner", "-scanUpToCharactersFromSet:intoString:", scan_up_to_chars }, { "NSScanner", "-scanCharactersFromSet:intoString:", scan_chars },
    { "NSScanner", "-scanInt:", scan_int }, { "NSScanner", "-scanInteger:", scan_integer }, { "NSScanner", "-scanLongLong:", scan_long_long },
    { "NSScanner", "-scanDouble:", scan_double }, { "NSScanner", "-isAtEnd", scan_at_end },
    { "NSScanner", "-setCharactersToBeSkipped:", constant_self }, { "NSScanner", "-setCaseSensitive:", constant_self },
    { "NSScanner", "-scanHexInt:", scan_hex_int }, { "NSScanner", "-scanHexLongLong:", scan_hex_long_long },
    { "NSScanner", "-scanLocation", scan_location }, { "NSScanner", "-setScanLocation:", scan_set_location }, { "NSScanner", "-string", scan_get_string },
    { "NSConstantArray", "-forwardingTargetForSelector:", constant_array_target },
    { "NSConstantDictionary", "-forwardingTargetForSelector:", constant_dictionary_target },
    { "NSConstantIntegerNumber", "-forwardingTargetForSelector:", constant_integer_target },
    { "NSConstantDoubleNumber", "-forwardingTargetForSelector:", constant_double_target },
    { "NSConstantFloatNumber", "-forwardingTargetForSelector:", constant_float_target },
    { "NSConstantArray", "-isKindOfClass:", constant_array_msg }, { "NSConstantDictionary", "-isKindOfClass:", constant_dict_msg },
    { "NSConstantIntegerNumber", "-isKindOfClass:", constant_integer_msg }, { "NSConstantDoubleNumber", "-isKindOfClass:", constant_double_msg },
    { "NSConstantFloatNumber", "-isKindOfClass:", constant_float_msg },
    { "NSConstantArray", "-isEqual:", constant_array_msg }, { "NSConstantDictionary", "-isEqual:", constant_dict_msg },
    { "NSConstantArray", "-respondsToSelector:", constant_array_msg },
    { "NSConstantArray", "-hash", constant_array_msg },
    { "NSConstantArray", "-description", constant_array_msg },
    { "NSConstantDictionary", "-respondsToSelector:", constant_dict_msg },
    { "NSConstantDictionary", "-hash", constant_dict_msg },
    { "NSConstantDictionary", "-description", constant_dict_msg },
    { "NSConstantArray", "-copy", constant_self }, { "NSConstantDictionary", "-copy", constant_self },
    { "NSConstantArray", "-retain", constant_self }, { "NSConstantDictionary", "-retain", constant_self },
    { "NSConstantArray", "-autorelease", constant_self }, { "NSConstantDictionary", "-autorelease", constant_self },
    { "NSConstantArray", "-release", constant_self }, { "NSConstantDictionary", "-release", constant_self },
    { "NSString", "-initWithCharacters:length:", s_initWithCharacters }, { "NSString", "+stringWithCharacters:length:", s_withCharacters },
    { "NSString", "-getCharacters:range:", s_getCharactersRange }, { "NSString", "-getCharacters:", s_getCharacters },
    { "NSValue", "+valueWithPointer:", v_with_pointer }, { "NSValue", "+valueWithNonretainedObject:", v_with_pointer },
    { "NSValue", "+value:withObjCType:", v_value_withType }, { "NSValue", "+valueWithBytes:objCType:", v_value_withType },
    { "NSValue", "-getValue:", v_getValue }, { "NSValue", "-objCType", v_objCType },
    { "NSValue", "-CGPointValue", v_hfa_result }, { "NSValue", "-CGSizeValue", v_hfa_result }, { "NSValue", "-CGRectValue", v_hfa_result },
    { "NSValue", "+valueWithCGPoint:", v_with_hfa }, { "NSValue", "+valueWithCGSize:", v_with_hfa }, { "NSValue", "+valueWithCGRect:", v_with_hfa },
    { "NSValue", "-pointerValue", v_pointer_value }, { "NSValue", "-nonretainedObjectValue", v_pointer_value },
    { "NSPredicate", "+predicateWithBlock:", pred_with_block }, { "NSPredicate", "-evaluateWithObject:", pred_evaluate },
    { "NSArray", "-filteredArrayUsingPredicate:", a_filteredByPredicate },
    { "NSMutableArray", "-filterUsingPredicate:", a_filterUsingPredicate },
    { "NSArray", "-indexOfObject:", a_indexOfObject }, { "NSArray", "-subarrayWithRange:", a_subarray },
    { "NSArray", "-arrayByAddingObject:", a_arrayByAddingObject }, { "NSArray", "-componentsJoinedByString:", a_joined },
    { "NSArray", "-isEqualToArray:", a_isEqualToArray }, { "NSArray", "-enumerateObjectsUsingBlock:", a_enumerate },
    { "NSMutableArray", "-removeObject:", ma_removeObject }, { "NSMutableArray", "-removeLastObject", ma_removeLastObject },
    { "NSMutableArray", "-setArray:", ma_setArray },
    { "NSDate", "-timeIntervalSinceNow", dd_since_now }, { "NSDate", "+dateWithTimeIntervalSince1970:", dd_with_1970 },
    { "NSDate", "-timeIntervalSinceReferenceDate", dd_reference }, { "NSDate", "-compare:", dd_compare },
    { "NSData", "+dataWithContentsOfFile:", dt_withContentsOfFile },
    { "NSData", "+dataWithContentsOfFile:options:error:", dt_withContentsOfFileOptions },
    { "NSData", "+dataWithContentsOfURL:", dt_withContentsOfURL },
    { "NSData", "+dataWithContentsOfURL:options:error:", dt_withContentsOfURL },
    { "NSData", "-initWithContentsOfFile:", dt_initWithContentsOfFile },
    { "NSData", "-writeToFile:options:error:", dt_writeToFileOptions },
    { "NSString", "+stringWithContentsOfFile:encoding:error:", s_withContentsOfFile },
    { "NSString", "+stringWithContentsOfFile:usedEncoding:error:", s_withContentsOfFileUsed },
    { "NSString", "+stringWithContentsOfURL:encoding:error:", s_withContentsOfURL },
    { "NSString", "-writeToFile:atomically:encoding:error:", s_writeToFile },
    { "NSString", "-stringByDeletingPathExtension", s_deletePathExtension },
    { "NSString", "-stringByAppendingPathExtension:", s_appendPathExtension },
    { "NSString", "-uppercaseString", s_uppercase },
    { "NSString", "-substringFromIndex:", s_substringFromIndex }, { "NSString", "-substringToIndex:", s_substringToIndex },
    { "NSString", "-substringWithRange:", s_substringWithRange },
    { "NSString", "-longLongValue", s_longLongValue }, { "NSString", "-boolValue", s_boolValue },
    { "NSString", "-isEqual:", s_isEqual }, { "NSString", "-hash", s_hash },
    { "NSString", "-isAbsolutePath", s_isAbsolutePath },
    { "NSString", "-stringByStandardizingPath", s_selfReturn }, { "NSString", "-stringByExpandingTildeInPath", s_selfReturn },
    { "NSString", "-rangeOfString:options:", s_rangeOfStringOptions },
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
    { "NSMutableDictionary", "-setValuesForKeysWithDictionary:", d_addEntries },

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
static void size_class(const char *name, ios_va size)
{
    ios_objc_set_instance_size(name, ios_guest64 ? size * 2 : size);   /* fields are guest words */
}

void ios_foundation_init(void)
{
    ios_objc_add_methods(methods, sizeof methods / sizeof *methods);
    ios_objc_core_methods();
    static const char *const names[] = { "_NSLog", "_NSStringFromClass", "_NSClassFromString", "_NSSetUncaughtExceptionHandler", "_NSGetUncaughtExceptionHandler" };
    static const ios_host_fn fns[] = { f_NSLog, f_NSStringFromClass, f_NSClassFromString, f_set_exception_handler, f_get_exception_handler };
    ios_host_add_functions(names, fns, 5);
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
    size_class("NSHTTPCookie", 8); size_class("NSURL", 8); size_class("NSCharacterSet", 8); size_class("NSPredicate", 8); size_class("NSValue", 8); size_class("NSEnumerator", 8); size_class("NSDate", 8); size_class("NSNull", 8);
    cls_string = ios_objc_class("NSString"); cls_mstring = ios_objc_class("NSMutableString");
    cls_array = ios_objc_class("NSArray"); cls_marray = ios_objc_class("NSMutableArray");
    cls_dict = ios_objc_class("NSDictionary"); cls_mdict = ios_objc_class("NSMutableDictionary");
    cls_number = ios_objc_class("NSNumber"); cls_data = ios_objc_class("NSData");
    cls_mdata = ios_objc_class("NSMutableData"); cls_date = ios_objc_class("NSDate");
    cls_null = ios_objc_class("NSNull"); cls_enum = ios_objc_class("NSEnumerator");
    (void)cls_dict; (void)cls_mdict; (void)cls_mdata; (void)cls_date;
}

ios_va ns_array(void) { return ios_objc_autorelease(arr_new(cls_marray)); }
void ns_array_add(ios_va a, ios_va o) { struct hobj *h = arr_of(a); if (h) arr_add(h, o); }
ios_va ns_array_count(ios_va a) { struct hobj *h = arr_of(a); return h ? h->u.arr.n : 0; }
ios_va ns_array_at(ios_va a, ios_va i) { struct hobj *h = arr_of(a); return h && i < h->u.arr.n ? h->u.arr.item[i] : 0; }
ios_va ns_dict(void) { return ios_objc_autorelease(hobj_new(K_DICT, cls_mdict)); }
void ns_dict_set(ios_va d, ios_va k, ios_va v) { struct hobj *h = dict_of(d); if (h && k && v) dict_set(h, k, v); }
ios_va ns_dict_get(ios_va d, ios_va k)
{
    struct hobj *h = dict_of(d);
    int i = h ? dict_index(h, k) : -1;
    return i >= 0 ? h->u.dict.val[i] : 0;
}
ios_va ns_number_int(int64_t v) { return num_new(0, v, 0); }
int ns_is_string(ios_va o) { return is_string(o); }

ios_va ns_data(const void *p, uint32_t n)
{
    ios_va d = hobj_new(K_DATA, cls_data);
    data_set(H(d), p, n);
    return ios_objc_autorelease(d);
}
const uint8_t *ns_data_bytes(ios_va d, uint32_t *n)
{
    struct hobj *h = H(d);
    if (!h || h->kind != K_DATA) { *n = 0; return NULL; }
    *n = h->u.data.n;
    return h->u.data.p;
}

/*
 * Copyright © 2026 Yuichiro Nakada / Project Lunaria
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

/*
 * Objective-C runtime (ObjC 2 ABI, 32-bit) for the iOS ARMv7 guest.
 *
 * The app's classes live in its own binary; the runtime only registers them.
 * System classes are host classes: a class cell in guest memory plus handlers
 * written in C (ios_foundation.c, ios_uikit.c). objc_msgSend finds the method
 * through one hash table keyed by (class, selector); a guest IMP is entered by
 * a tail jump (the stub ends in `bx r12`), a host IMP runs on the guest
 * registers. Objects carry an 8-byte hidden header {retain count, magic}.
 */

#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ios_objc.h"

extern uint32_t arm_exec_read32(uint32_t);
extern void arm_exec_write32(uint32_t, uint32_t);
extern void *arm_exec_a32_host_ptr(uint32_t);
extern uint32_t arm_exec_calloc(uint32_t);
extern void arm_exec_free(uint32_t);
extern uint32_t arm_exec_strdup(const char *);
extern uint32_t arm_exec_a32_call(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t,
                                  const uint32_t *, int);

static inline const char *gstr(uint32_t va) { return va ? arm_exec_a32_host_ptr(va) : ""; }

/* ---- selectors ----------------------------------------------------------- */

struct sel_entry { char *name; uint32_t guest; };
static struct sel_entry *sels;           /* id-1 */
static uint32_t sel_count, sel_cap;
static uint32_t *sel_hash;               /* open addressing over ids */
static uint32_t sel_hash_cap;
static struct { uint32_t ptr, id; } sel_ptr_cache[4096];

static uint32_t str_hash(const char *s)
{
    uint32_t h = 5381;
    while (*s) h = h * 33 + (uint8_t)*s++;
    return h;
}

static uint32_t sel_intern(const char *name, uint32_t guest)
{
    if (sel_count * 2 >= sel_hash_cap) {
        uint32_t cap = sel_hash_cap ? sel_hash_cap * 2 : 4096;
        uint32_t *table = calloc(cap, sizeof *table);
        for (uint32_t id = 1; id <= sel_count; id++) {
            uint32_t i = str_hash(sels[id - 1].name) & (cap - 1);
            while (table[i]) i = (i + 1) & (cap - 1);
            table[i] = id;
        }
        free(sel_hash);
        sel_hash = table;
        sel_hash_cap = cap;
    }
    uint32_t i = str_hash(name) & (sel_hash_cap - 1);
    while (sel_hash[i]) {
        if (!strcmp(sels[sel_hash[i] - 1].name, name)) {
            if (guest && !sels[sel_hash[i] - 1].guest) sels[sel_hash[i] - 1].guest = guest;
            return sel_hash[i];
        }
        i = (i + 1) & (sel_hash_cap - 1);
    }
    if (sel_count == sel_cap) {
        sel_cap = sel_cap ? sel_cap * 2 : 4096;
        sels = realloc(sels, sel_cap * sizeof *sels);
    }
    sels[sel_count].name = strdup(name);
    sels[sel_count].guest = guest;
    sel_hash[i] = ++sel_count;
    return sel_count;
}

/* Selector id for a guest SEL (a pointer to the selector's C string). */
static uint32_t sel_of(uint32_t ptr)
{
    uint32_t slot = (ptr >> 2) & 4095;
    if (sel_ptr_cache[slot].ptr == ptr) return sel_ptr_cache[slot].id;
    uint32_t id = sel_intern(gstr(ptr), ptr);
    sel_ptr_cache[slot].ptr = ptr;
    sel_ptr_cache[slot].id = id;
    return id;
}

uint32_t ios_objc_sel(const char *name)
{
    uint32_t id = sel_intern(name, 0);
    if (!sels[id - 1].guest) sels[id - 1].guest = arm_exec_strdup(name);
    return sels[id - 1].guest;
}

/* ---- classes -------------------------------------------------------------- */

struct cls {
    uint32_t addr;
    char *name;
    struct cls *super;
    int meta;
    uint32_t ro;            /* guest class_ro_t, 0 for host classes */
    uint32_t instance_size;
    int slid;
};

static struct cls **cls_table;           /* by guest address */
static uint32_t cls_table_cap, cls_count;

static struct cls *cls_find(uint32_t addr)
{
    if (!cls_table_cap) return NULL;
    uint32_t i = (addr >> 4) * 2654435761u & (cls_table_cap - 1);
    while (cls_table[i]) {
        if (cls_table[i]->addr == addr) return cls_table[i];
        i = (i + 1) & (cls_table_cap - 1);
    }
    return NULL;
}

static void cls_add(struct cls *c)
{
    if (cls_count * 2 >= cls_table_cap) {
        uint32_t cap = cls_table_cap ? cls_table_cap * 2 : 1024;
        struct cls **table = calloc(cap, sizeof *table);
        for (uint32_t k = 0; k < cls_table_cap; k++) {
            if (!cls_table[k]) continue;
            uint32_t i = (cls_table[k]->addr >> 4) * 2654435761u & (cap - 1);
            while (table[i]) i = (i + 1) & (cap - 1);
            table[i] = cls_table[k];
        }
        free(cls_table);
        cls_table = table;
        cls_table_cap = cap;
    }
    uint32_t i = (c->addr >> 4) * 2654435761u & (cls_table_cap - 1);
    while (cls_table[i]) i = (i + 1) & (cls_table_cap - 1);
    cls_table[i] = c;
    cls_count++;
}

/* Name -> class (instance side) for host and app classes. */
struct name_entry { char *name; struct cls *cls; struct cls *meta; };
static struct name_entry *names;
static uint32_t name_count, name_cap;

static struct name_entry *name_find(const char *name)
{
    for (uint32_t i = 0; i < name_count; i++)
        if (!strcmp(names[i].name, name)) return &names[i];
    return NULL;
}

/* Superclasses of the host classes the apps name; unknown ones derive from NSObject. */
static const char *const host_super[][2] = {
    {"NSMutableString", "NSString"}, {"NSMutableArray", "NSArray"},
    {"NSMutableDictionary", "NSDictionary"}, {"NSMutableData", "NSData"},
    {"NSMutableCharacterSet", "NSObject"}, {"NSDecimalNumber", "NSNumber"},
    {"NSNumber", "NSValue"}, {"NSMutableURLRequest", "NSURLRequest"},
    {"UIResponder", "NSObject"}, {"UIView", "UIResponder"}, {"UIWindow", "UIView"},
    {"UIImageView", "UIView"}, {"UITextView", "UIScrollView"}, {"UIScrollView", "UIView"},
    {"UIViewController", "UIResponder"}, {"UIApplication", "UIResponder"},
    {"CAEAGLLayer", "CALayer"}, {"UIAlertView", "UIView"},
    {"NSAutoreleasePool", "NSObject"}, {"NSException", "NSObject"},
    {"__NSCFConstantString", "NSString"}, {"NSMutableSet", "NSSet"}, {"NSEnumerator", "NSObject"},
    {"__NSStackBlock__", "NSObject"}, {"__NSGlobalBlock__", "NSObject"},
};

static struct name_entry *host_class(const char *name)
{
    struct name_entry *e = name_find(name);
    if (e) return e;
    const char *super = strcmp(name, "NSObject") ? "NSObject" : NULL;
    for (size_t i = 0; i < sizeof host_super / sizeof *host_super; i++)
        if (!strcmp(host_super[i][0], name)) super = host_super[i][1];
    struct name_entry *parent = super ? host_class(super) : NULL;
    if (name_count == name_cap) {
        /* host_class recursion may have grown the table: re-find the slot after growing. */
        name_cap = name_cap ? name_cap * 2 : 256;
        names = realloc(names, name_cap * sizeof *names);
        parent = super ? name_find(super) : NULL;
    }
    struct cls *c = calloc(1, sizeof *c), *m = calloc(1, sizeof *m);
    uint32_t ca = ios_host_data_alloc(32), ma = ios_host_data_alloc(32);
    c->addr = ca; c->name = strdup(name); c->super = parent ? parent->cls : NULL; c->instance_size = parent ? parent->cls->instance_size : 4;
    m->addr = ma; m->name = c->name; m->meta = 1;
    struct name_entry *root = name_find("NSObject");
    m->super = parent ? parent->meta : (root ? root->cls : c);
    arm_exec_write32(ca, ma);
    arm_exec_write32(ca + 4, c->super ? c->super->addr : 0);
    arm_exec_write32(ma, root ? root->meta->addr : ma);
    arm_exec_write32(ma + 4, m->super ? m->super->addr : 0);
    cls_add(c);
    cls_add(m);
    names[name_count].name = c->name;
    names[name_count].cls = c;
    names[name_count].meta = m;
    return &names[name_count++];
}

uint32_t ios_objc_class_cell(const char *name, int meta)
{
    struct name_entry *e = host_class(name);
    return meta ? e->meta->addr : e->cls->addr;
}

uint32_t ios_objc_class(const char *name)
{
    struct name_entry *e = name_find(name);
    return e ? e->cls->addr : 0;
}

const char *ios_objc_class_name(uint32_t cls)
{
    struct cls *c = cls_find(cls);
    return c ? c->name : "?";
}

uint32_t ios_objc_isa(uint32_t obj) { return obj ? arm_exec_read32(obj) : 0; }

static int is_subclass(struct cls *c, struct cls *of)
{
    for (; c; c = c->super)
        if (c == of) return 1;
    return 0;
}

int ios_objc_is_kind_of(uint32_t obj, const char *cls)
{
    struct name_entry *e = name_find(cls);
    return obj && e && is_subclass(cls_find(arm_exec_read32(obj)), e->cls);
}

/* ---- methods -------------------------------------------------------------- */

struct method { uint32_t cls, sel, imp; ios_host_fn fn; };
static struct method *mtab;
static uint32_t mtab_cap, mtab_count;

static uint32_t mkey(uint32_t cls, uint32_t sel)
{
    return (cls * 2654435761u) ^ (sel * 40503u);
}

static struct method *method_find(uint32_t cls, uint32_t sel)
{
    if (!mtab_cap) return NULL;
    uint32_t i = mkey(cls, sel) & (mtab_cap - 1);
    while (mtab[i].cls) {
        if (mtab[i].cls == cls && mtab[i].sel == sel) return &mtab[i];
        i = (i + 1) & (mtab_cap - 1);
    }
    return NULL;
}

static void method_put(uint32_t cls, uint32_t sel, uint32_t imp, ios_host_fn fn)
{
    if (mtab_count * 2 >= mtab_cap) {
        uint32_t cap = mtab_cap ? mtab_cap * 2 : 4096;
        struct method *table = calloc(cap, sizeof *table);
        for (uint32_t k = 0; k < mtab_cap; k++) {
            if (!mtab[k].cls) continue;
            uint32_t i = mkey(mtab[k].cls, mtab[k].sel) & (cap - 1);
            while (table[i].cls) i = (i + 1) & (cap - 1);
            table[i] = mtab[k];
        }
        free(mtab);
        mtab = table;
        mtab_cap = cap;
    }
    struct method *m = method_find(cls, sel);
    if (!m) {
        uint32_t i = mkey(cls, sel) & (mtab_cap - 1);
        while (mtab[i].cls) i = (i + 1) & (mtab_cap - 1);
        m = &mtab[i];
        mtab_count++;
    }
    m->cls = cls; m->sel = sel; m->imp = imp; m->fn = fn;
}

void ios_objc_add_methods(const struct ios_method *list, size_t count)
{
    for (size_t i = 0; i < count; i++) {
        const char *sel = list[i].sel;
        int meta = sel[0] == '+';
        if (meta || sel[0] == '-') sel++;
        struct name_entry *e = host_class(list[i].cls);
        method_put(meta ? e->meta->addr : e->cls->addr, sel_intern(sel, 0), 0, list[i].fn);
    }
}

static struct method *lookup(struct cls *c, uint32_t sel)
{
    for (; c; c = c->super) {
        struct method *m = method_find(c->addr, sel);
        if (m) return m;
    }
    return NULL;
}

/* Walk a guest method_list_t {entsize_flags, count, {name, types, imp}...}. */
static void add_guest_methods(uint32_t cls, uint32_t list)
{
    if (!list) return;
    uint32_t count = arm_exec_read32(list + 4);
    uint32_t step = arm_exec_read32(list) & ~3u;
    if (step < 12) step = 12;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t m = list + 8 + i * step;
        method_put(cls, sel_of(arm_exec_read32(m)), arm_exec_read32(m + 8), NULL);
    }
}

static struct cls *add_guest_class(uint32_t addr, int meta)
{
    struct cls *c = cls_find(addr);
    if (c) return c;
    c = calloc(1, sizeof *c);
    c->addr = addr;
    c->meta = meta;
    c->ro = arm_exec_read32(addr + 16) & ~3u;
    c->name = c->ro ? strdup(gstr(arm_exec_read32(c->ro + 16))) : "?";
    c->instance_size = c->ro ? arm_exec_read32(c->ro + 8) : 4;
    cls_add(c);
    return c;
}

/* The compiler lays an app class out from its superclass's size at build time; the runtime
 * slides the ivars when the real superclass is larger (non-fragile ivars). */
static void slide_ivars(struct cls *c)
{
    if (!c || c->meta || c->slid) return;
    c->slid = 1;
    if (c->super) slide_ivars(c->super);
    if (!c->ro) return;
    uint32_t start = arm_exec_read32(c->ro + 4), super_size = c->super ? c->super->instance_size : 0;
    if (!c->super || super_size <= start) return;
    uint32_t shift = super_size - start;
    uint32_t list = arm_exec_read32(c->ro + 28);
    uint32_t count = list ? arm_exec_read32(list + 4) : 0, step = list ? arm_exec_read32(list) & ~3u : 0;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t offset = arm_exec_read32(list + 8 + i * step);
        arm_exec_write32(offset, arm_exec_read32(offset) + shift);
    }
    c->instance_size += shift;
}

int ios_objc_load(uint32_t classlist, uint32_t classes, uint32_t catlist, uint32_t cats)
{
    for (uint32_t i = 0; i < classes; i++) {
        uint32_t addr = arm_exec_read32(classlist + 4 * i);
        uint32_t isa = arm_exec_read32(addr);
        struct cls *c = add_guest_class(addr, 0), *m = add_guest_class(isa, 1);
        add_guest_methods(addr, c->ro ? arm_exec_read32(c->ro + 20) : 0);
        add_guest_methods(isa, m->ro ? arm_exec_read32(m->ro + 20) : 0);
        if (name_count == name_cap) {
            name_cap = name_cap ? name_cap * 2 : 256;
            names = realloc(names, name_cap * sizeof *names);
        }
        names[name_count].name = (char *)c->name;
        names[name_count].cls = c;
        names[name_count].meta = m;
        name_count++;
    }
    /* Superclass links, once every app class is known. */
    for (uint32_t i = 0; i < classes; i++) {
        uint32_t addr = arm_exec_read32(classlist + 4 * i);
        struct cls *c = cls_find(addr), *m = cls_find(arm_exec_read32(addr));
        c->super = cls_find(arm_exec_read32(addr + 4));
        m->super = cls_find(arm_exec_read32(arm_exec_read32(addr) + 4));
    }
    for (uint32_t i = 0; i < classes; i++) slide_ivars(cls_find(arm_exec_read32(classlist + 4 * i)));
    for (uint32_t i = 0; i < cats; i++) {
        uint32_t cat = arm_exec_read32(catlist + 4 * i);
        uint32_t target = arm_exec_read32(cat + 4);
        struct cls *c = cls_find(target);
        if (!c) {
            fprintf(stderr, "[objc] category %s on unknown class %#x\n",
                    gstr(arm_exec_read32(cat)), target);
            continue;
        }
        add_guest_methods(target, arm_exec_read32(cat + 8));
        add_guest_methods(arm_exec_read32(target), arm_exec_read32(cat + 12));
    }
    return 0;
}

/* ---- objects ------------------------------------------------------------- */

#define OBJ_MAGIC 0x0b1ec700u

uint32_t ios_objc_new_object(uint32_t cls, uint32_t extra)
{
    struct cls *c = cls_find(cls);
    uint32_t size = c ? c->instance_size : 4;
    if (size < 4) size = 4;
    uint32_t p = arm_exec_calloc(8 + size + extra);
    if (!p) return 0;
    arm_exec_write32(p, 1);
    arm_exec_write32(p + 4, OBJ_MAGIC);
    arm_exec_write32(p + 8, cls);
    return p + 8;
}

static int is_heap_object(uint32_t obj)
{
    return obj >= 8 && arm_exec_read32(obj - 4) == OBJ_MAGIC;
}

uint32_t ios_objc_retain(uint32_t obj)
{
    if (is_heap_object(obj)) arm_exec_write32(obj - 8, arm_exec_read32(obj - 8) + 1);
    return obj;
}

static uint32_t sel_dealloc;

void ios_objc_release(uint32_t *r, uint32_t obj)
{
    if (!is_heap_object(obj)) return;
    uint32_t n = arm_exec_read32(obj - 8);
    if (n > 1) { arm_exec_write32(obj - 8, n - 1); return; }
    arm_exec_write32(obj - 8, 0);
    if (!sel_dealloc) sel_dealloc = sel_intern("dealloc", 0);
    struct method *m = lookup(cls_find(arm_exec_read32(obj)), sel_dealloc);
    if (m && m->imp && r) {          /* tail-call the app's dealloc, which ends in [super dealloc] */
        r[0] = obj;
        r[1] = ios_objc_sel("dealloc");
        ios_host_jump(m->imp);
    } else if (m && m->fn) {
        uint32_t regs[16] = { obj, ios_objc_sel("dealloc") };
        m->fn(regs);
    }
}

int ios_objc_responds(uint32_t cls, uint32_t sel)
{
    return lookup(cls_find(cls), sel_of(sel)) != NULL;
}

void ios_objc_set_instance_size(const char *name, uint32_t size)
{
    struct cls *base = host_class(name)->cls;
    for (uint32_t i = 0; i < name_count; i++)         /* host subclasses grow with their superclass */
        if (is_subclass(names[i].cls, base) && names[i].cls->instance_size < size && !names[i].cls->ro)
            names[i].cls->instance_size = size;
}

uint32_t ios_objc_send_sel(uint32_t obj, uint32_t sel, uint32_t a, uint32_t b)
{
    if (!obj) return 0;
    struct method *m = lookup(cls_find(arm_exec_read32(obj)), sel_of(sel));
    if (!m) {
        fprintf(stderr, "[objc] performSelector: -[%s %s] not implemented\n",
                ios_objc_class_name(arm_exec_read32(obj)), gstr(sel));
        return 0;
    }
    if (m->imp) return arm_exec_a32_call(m->imp, obj, sel, a, b, NULL, 0);
    uint32_t regs[16] = { obj, sel, a, b };
    m->fn(regs);
    return regs[0];
}

/* Autorelease pools: a stack of pending objects with pool markers. */
static uint32_t *pending;
static uint32_t pending_count, pending_cap;

uint32_t ios_objc_autorelease(uint32_t obj)
{
    if (!is_heap_object(obj)) return obj;
    if (pending_count == pending_cap) {
        pending_cap = pending_cap ? pending_cap * 2 : 1024;
        pending = realloc(pending, pending_cap * sizeof *pending);
    }
    pending[pending_count++] = obj;
    return obj;
}

void ios_objc_autorelease_raw(uint32_t buffer)
{
    if (!buffer) return;
    if (pending_count == pending_cap) {
        pending_cap = pending_cap ? pending_cap * 2 : 1024;
        pending = realloc(pending, pending_cap * sizeof *pending);
    }
    pending[pending_count++] = buffer | 1;
}

static uint32_t pool_push(void) { return pending_count; }
static void pool_pop(uint32_t mark)
{
    while (pending_count > mark) {
        uint32_t obj = pending[--pending_count];
        if (obj & 1) arm_exec_free(obj & ~1u);
        else ios_objc_release(NULL, obj);
    }
}

/* ---- sending ---------------------------------------------------------------- */

static int fatal;
int ios_objc_failed(void) { return fatal; }

static void unrecognized(uint32_t *r, struct cls *c, const char *how)
{
    fatal = 1;
    fprintf(stderr, "[objc] %s: -[%s %s] not implemented (self=%#x lr=%#x)\n", how,
            c ? c->name : "?", gstr(r[1]), r[0], r[14]);
    ios_host_jump(0xffffffffu);        /* host stops the process */
}

static void h_msgSend(uint32_t *r)
{
    uint32_t self = r[0];
    if (!self) { r[0] = r[1] = 0; return; }
    struct cls *c = cls_find(arm_exec_read32(self));
    struct method *m = lookup(c, sel_of(r[1]));
    static int trace = -1;
    if (trace < 0) trace = getenv("LUNARIA_TRACE_IOS_CALLS") != NULL;
    if (trace) fprintf(stderr, "[send] %c[%s %s] self=%#x a=%#x,%#x lr=%#x %s\n", c && c->meta ? '+' : '-', c ? c->name : "?", gstr(r[1]), self, r[2], r[3], r[14], m ? (m->imp ? "guest" : "host") : "MISSING");
    if (!m) { unrecognized(r, c, "objc_msgSend"); return; }
    if (m->imp) ios_host_jump(m->imp);
    else m->fn(r);
}

/* Struct return: r0 = result pointer, r1 = self, r2 = _cmd. */
static void h_msgSend_stret(uint32_t *r)
{
    uint32_t self = r[1];
    if (!self) return;
    struct cls *c = cls_find(arm_exec_read32(self));
    struct method *m = lookup(c, sel_of(r[2]));
    if (getenv("LUNARIA_TRACE_IOS_CALLS")) fprintf(stderr, "[send] stret %c[%s %s] self=%#x lr=%#x %s\n", c && c->meta ? '+' : '-', c ? c->name : "?", gstr(r[2]), self, r[14], m ? (m->imp ? "guest" : "host") : "MISSING");
    if (!m) { uint32_t s[16]; memcpy(s, r, sizeof s); s[0] = s[1]; s[1] = s[2];
              unrecognized(s, c, "objc_msgSend_stret"); return; }
    if (m->imp) { ios_host_jump(m->imp); return; }
    uint32_t s[16];
    memcpy(s, r, sizeof s);
    s[12] = r[0];
    s[0] = r[1]; s[1] = r[2]; s[2] = r[3];
    s[3] = arm_exec_read32(r[13]);
    s[13] = r[13] + 4;
    m->fn(s);
}

/* objc_super {receiver, class}; Super2 starts at the superclass of that class. */
static void h_msgSendSuper2(uint32_t *r)
{
    uint32_t sup = r[0];
    struct cls *start = cls_find(arm_exec_read32(sup + 4));
    struct cls *c = start ? start->super : NULL;
    struct method *m = lookup(c, sel_of(r[1]));
    r[0] = arm_exec_read32(sup);
    if (!m) { unrecognized(r, start, "objc_msgSendSuper2"); return; }
    if (m->imp) ios_host_jump(m->imp);
    else m->fn(r);
}

/* The guest IMP that answers `sel` for `obj`, or 0 (no method, or a host method). */
uint32_t ios_objc_imp(uint32_t obj, uint32_t sel)
{
    if (!obj) return 0;
    struct method *m = lookup(cls_find(arm_exec_read32(obj)), sel_of(sel));
    return m ? m->imp : 0;
}

uint32_t ios_objc_send(uint32_t obj, const char *sel, uint32_t a, uint32_t b, uint32_t c)
{
    if (!obj) return 0;
    struct method *m = lookup(cls_find(arm_exec_read32(obj)), sel_intern(sel, 0));
    if (!m) {
        fprintf(stderr, "[objc] host send: -[%s %s] not implemented\n",
                ios_objc_class_name(arm_exec_read32(obj)), sel);
        return 0;
    }
    uint32_t selp = ios_objc_sel(sel);
    if (m->imp) return arm_exec_a32_call(m->imp, obj, selp, a, b, (uint32_t[]){c}, 1);
    uint32_t regs[16] = { obj, selp, a, b };
    uint32_t stack = arm_exec_calloc(4);
    if (!stack) return 0;
    arm_exec_write32(stack,c);
    regs[13] = stack;
    m->fn(regs);
    arm_exec_free(stack);
    return regs[0];
}

/* ---- C API ---------------------------------------------------------------- */

static void h_retain(uint32_t *r) { ios_objc_retain(r[0]); }
static void h_release(uint32_t *r) { ios_objc_release(r, r[0]); }
static void h_autorelease(uint32_t *r) { ios_objc_autorelease(r[0]); }
static void h_pool_push(uint32_t *r) { r[0] = pool_push(); }
static void h_pool_pop(uint32_t *r) { pool_pop(r[0]); }
static void h_store_strong(uint32_t *r)   /* (id *slot, id value) */
{
    uint32_t old = arm_exec_read32(r[0]);
    ios_objc_retain(r[1]);
    arm_exec_write32(r[0], r[1]);
    ios_objc_release(r, old);
}
static void h_sel_getUid(uint32_t *r) { r[0] = ios_objc_sel(gstr(r[0])); }
static void h_zero(uint32_t *r) { r[0] = 0; }
static void h_getClass(uint32_t *r) { r[0] = ios_objc_class(gstr(r[0])); }
static void h_getMetaClass(uint32_t *r)
{
    struct name_entry *e = name_find(gstr(r[0]));
    r[0] = e ? e->meta->addr : 0;
}
static void h_object_getClass(uint32_t *r) { r[0] = r[0] ? arm_exec_read32(r[0]) : 0; }
static void h_class_getName(uint32_t *r)
{
    struct cls *c = cls_find(r[0]);
    r[0] = c ? arm_exec_strdup(c->name) : 0;
}
static void h_class_getSuperclass(uint32_t *r)
{
    struct cls *c = cls_find(r[0]);
    r[0] = c && c->super ? c->super->addr : 0;
}
static void h_class_respondsToSelector(uint32_t *r)
{
    r[0] = lookup(cls_find(r[0]), sel_of(r[1])) != NULL;
}
/* Property accessors synthesised by the compiler: (self, _cmd, offset, atomic[, ...]). */
static void h_getProperty(uint32_t *r)
{
    uint32_t v = arm_exec_read32(r[0] + r[2]);
    ios_objc_retain(v);
    ios_objc_autorelease(v);
    r[0] = v;
}
static void set_property(uint32_t *r, int copy)
{
    uint32_t slot = r[0] + r[2], old = arm_exec_read32(slot), value = r[3];
    if (copy) value = ios_objc_send(value, "copy", 0, 0, 0);
    else ios_objc_retain(value);
    arm_exec_write32(slot, value);
    ios_objc_release(r, old);
}
/* (self, _cmd, offset, new, atomic, shouldCopy) */
static void h_setProperty(uint32_t *r) { set_property(r, arm_exec_read32(r[13]) != 0); }
static void h_setProperty_copy(uint32_t *r) { set_property(r, 1); }
static void h_setProperty_plain(uint32_t *r) { set_property(r, 0); }


/* ---- reflection ------------------------------------------------------------------- */

static void h_class_getInstanceSize(uint32_t *r)
{
    struct cls *c = cls_find(r[0]);
    r[0] = c ? c->instance_size : 0;
}
/* ivar_t {offset*, name, type, alignment, size}; ivar_list_t {entsize_flags, count, ...}. */
static uint32_t find_ivar(struct cls *c, const char *name)
{
    for (; c; c = c->super) {
        uint32_t list = c->ro ? arm_exec_read32(c->ro + 28) : 0;
        if (!list) continue;
        uint32_t count = arm_exec_read32(list + 4), step = arm_exec_read32(list) & ~3u;
        for (uint32_t i = 0; i < count; i++) {
            uint32_t iv = list + 8 + i * step;
            if (!strcmp(gstr(arm_exec_read32(iv + 4)), name)) return iv;
        }
    }
    return 0;
}
static void h_class_getInstanceVariable(uint32_t *r) { r[0] = find_ivar(cls_find(r[0]), gstr(r[1])); }
static void h_ivar_getName(uint32_t *r) { r[0] = arm_exec_read32(r[0] + 4); }
static void h_ivar_getOffset(uint32_t *r) { r[0] = arm_exec_read32(arm_exec_read32(r[0])); }
static void h_object_getIvar(uint32_t *r) { r[0] = arm_exec_read32(r[0] + arm_exec_read32(arm_exec_read32(r[1]))); }
static void h_object_setIvar(uint32_t *r) { arm_exec_write32(r[0] + arm_exec_read32(arm_exec_read32(r[1])), r[2]); }
static void h_object_setClass(uint32_t *r)
{
    uint32_t old = arm_exec_read32(r[0]);
    arm_exec_write32(r[0], r[1]);
    r[0] = old;
}
static void h_class_isMetaClass(uint32_t *r) { struct cls *c = cls_find(r[0]); r[0] = c && c->meta; }

/* Method handles handed to the app: {sel, types, imp, class}. */
static void h_class_getInstanceMethod(uint32_t *r)
{
    struct cls *c = cls_find(r[0]);
    uint32_t id = sel_of(r[1]);
    struct method *m = lookup(c, id);
    if (!m) { r[0] = 0; return; }
    static uint32_t cells[256][1];
    (void)cells;
    uint32_t cell = arm_exec_calloc(16);
    arm_exec_write32(cell, r[1]);
    arm_exec_write32(cell + 8, m->imp);
    arm_exec_write32(cell + 12, c->addr);
    r[0] = cell;
}
static void h_method_setImplementation(uint32_t *r)
{
    uint32_t old = arm_exec_read32(r[0] + 8);
    arm_exec_write32(r[0] + 8, r[1]);
    method_put(arm_exec_read32(r[0] + 12), sel_of(arm_exec_read32(r[0])), r[1], NULL);
    r[0] = old;
}
static void h_class_addMethod(uint32_t *r)      /* (cls, sel, imp, types) */
{
    uint32_t id = sel_of(r[1]);
    if (method_find(r[0], id)) { r[0] = 0; return; }
    method_put(r[0], id, r[2], NULL);
    r[0] = 1;
}
static void h_class_replaceMethod(uint32_t *r)
{
    uint32_t id = sel_of(r[1]);
    struct method *m = method_find(r[0], id);
    uint32_t old = m ? m->imp : 0;
    method_put(r[0], id, r[2], NULL);
    r[0] = old;
}
static void h_one(uint32_t *r) { r[0] = 1; }
/* methodForSelector: / instanceMethodForSelector: give an IMP the app can call. */
static uint32_t imp_for(struct cls *c, uint32_t sel)
{
    struct method *m = lookup(c, sel_of(sel));
    return !m ? 0 : m->imp ? m->imp : ios_host_make_stub(m->fn);
}
static void m_methodForSelector(uint32_t *r) { r[0] = imp_for(cls_find(arm_exec_read32(r[0])), r[2]); }
static void m_instanceMethodForSelector(uint32_t *r) { r[0] = imp_for(cls_find(r[0]), r[2]); }

static const struct { const char *name; ios_host_fn fn; } functions[] = {
    { "_objc_msgSend", h_msgSend },
    { "_objc_msgSend_stret", h_msgSend_stret },
    { "_objc_msgSendSuper2", h_msgSendSuper2 },
    { "_objc_retain", h_retain },
    { "_objc_release", h_release },
    { "_objc_autorelease", h_autorelease },
    { "_objc_retainAutoreleasedReturnValue", h_retain },
    { "_objc_autoreleaseReturnValue", h_autorelease },
    { "_objc_autoreleasePoolPush", h_pool_push },
    { "_objc_autoreleasePoolPop", h_pool_pop },
    { "_objc_storeStrong", h_store_strong },
    { "_objc_sync_enter", h_zero },
    { "_objc_sync_exit", h_zero },
    { "_sel_getUid", h_sel_getUid },
    { "_sel_registerName", h_sel_getUid },
    { "_objc_getClass", h_getClass },
    { "_objc_lookUpClass", h_getClass },
    { "_objc_getRequiredClass", h_getClass },
    { "_objc_getMetaClass", h_getMetaClass },
    { "_object_getClass", h_object_getClass },
    { "_class_getName", h_class_getName },
    { "_class_getSuperclass", h_class_getSuperclass },
    { "_class_respondsToSelector", h_class_respondsToSelector },
    { "_class_getInstanceSize", h_class_getInstanceSize },
    { "_class_getInstanceVariable", h_class_getInstanceVariable },
    { "_ivar_getName", h_ivar_getName },
    { "_ivar_getOffset", h_ivar_getOffset },
    { "_object_getIvar", h_object_getIvar },
    { "_object_setIvar", h_object_setIvar },
    { "_object_setClass", h_object_setClass },
    { "_class_isMetaClass", h_class_isMetaClass },
    { "_class_getIvarLayout", h_zero },
    { "_class_getInstanceMethod", h_class_getInstanceMethod },
    { "_method_setImplementation", h_method_setImplementation },
    { "_class_addMethod", h_class_addMethod },
    { "_class_replaceMethod", h_class_replaceMethod },
    { "_class_addProtocol", h_one },
    { "_class_addProperty", h_one },
    { "_objc_getProtocol", h_zero },
    { "_objc_getProperty", h_getProperty },
    { "_objc_setProperty", h_setProperty },
    { "_objc_setProperty_atomic", h_setProperty_plain },
    { "_objc_setProperty_nonatomic", h_setProperty_plain },
    { "_objc_setProperty_atomic_copy", h_setProperty_copy },
    { "_objc_setProperty_nonatomic_copy", h_setProperty_copy },
};

void ios_objc_core_methods(void)
{
    static const struct ios_method core[] = {
        { "NSObject", "-methodForSelector:", m_methodForSelector },
        { "NSObject", "+methodForSelector:", m_methodForSelector },
        { "NSObject", "+instanceMethodForSelector:", m_instanceMethodForSelector },
    };
    ios_objc_add_methods(core, sizeof core / sizeof *core);
}

ios_host_fn ios_objc_function(const char *name)
{
    for (size_t i = 0; i < sizeof functions / sizeof *functions; i++)
        if (!strcmp(functions[i].name, name)) return functions[i].fn;
    return NULL;
}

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

#include "ios_host.h"
#include "ios_objc.h"


static inline const char *gstr(ios_va va) { return va ? ios_gp(va) : ""; }

/* ObjC 2 structure layouts: every pointer field is one guest word. */
#define W (ios_guest64 ? 8u : 4u)
#define CLS_SUPER W
#define CLS_BITS (4 * W)                                   /* isa, superclass, cache, vtable, bits */
#define RO_START 4u
#define RO_SIZE 8u
#define RO_NAME (ios_guest64 ? 24u : 16u)
#define RO_METHODS (ios_guest64 ? 32u : 20u)
#define RO_IVARS (ios_guest64 ? 48u : 28u)
#define METHOD_STEP (3 * W)                                  /* {name, types, imp} */
#define CAT_CLASS W
#define CAT_INST (2 * W)
#define CAT_CLASSM (3 * W)


/* ---- selectors ----------------------------------------------------------- */

struct sel_entry { const char *name; ios_va guest; };
static struct sel_entry *sels;
static size_t sel_count, sel_cap;
/* Each of the 2*sel_cap slots holds a one-based ID in its low bits.
 * Keep the unused high bits of the hash to reject collisions before strcmp. */
static uint32_t *sel_hash;
static char *sel_names;
static size_t sel_left;
/* Keep full guest addresses and the same 32-bit IDs as sel_hash. */
static ios_va sel_ptr_cache[4096];
static uint32_t sel_id_cache[4096];

static uint32_t str_hash(const char *s)
{
    uint32_t h = 5381;
    while (*s) h = h * 33 + (uint8_t)*s++;
    return h ^ (h >> 16);
}

static size_t sel_empty_slot(uint32_t hash)
{
    size_t mask = 2 * sel_cap - 1;
    size_t i = hash & mask;
    while (sel_hash[i]) i = (i + 1) & mask;
    return i;
}

static uint32_t sel_intern(const char *name, ios_va guest)
{
    uint32_t hash = str_hash(name);
    size_t mask = 2 * sel_cap - 1;
    size_t slot = hash & mask;
    uint32_t tag = hash & ~mask;
    while (sel_cap && sel_hash[slot]) {
        uint32_t value = sel_hash[slot];
        uint32_t id = value & mask;
        if ((value & ~mask) == tag && !strcmp(sels[id - 1].name, name)) {
            struct sel_entry *entry = &sels[id - 1];
            if (guest && !entry->guest) entry->guest = guest;
            return id;
        }
        slot = (slot + 1) & mask;
    }
    if (sel_count == sel_cap) {
        sel_cap = sel_cap ? sel_cap * 2 : 256;
        sels = realloc(sels, sel_cap * sizeof *sels);
        free(sel_hash);
        sel_hash = calloc(2 * sel_cap, sizeof *sel_hash);
        mask = 2 * sel_cap - 1;
        for (size_t i = 0; i < sel_count; i++) {
            uint32_t h = str_hash(sels[i].name);
            sel_hash[sel_empty_slot(h)] = (h & ~mask) | (i + 1);
        }
        slot = sel_empty_slot(hash);
        tag = hash & ~mask;
    }
    size_t len = strlen(name) + 1;
    /* Names live as long as the runtime. Existing entries retain older blocks. */
    if (len > sel_left) {
        sel_left = len > 16384 ? len : 16384;
        sel_names = malloc(sel_left);
    }
    memcpy(sel_names, name, len);
    sels[sel_count] = (struct sel_entry){sel_names, guest};
    sel_names += len;
    sel_left -= len;
    sel_hash[slot] = tag | ++sel_count;
    return sel_count;
}

/* Selector id for a guest SEL (a pointer to the selector's C string). */
static ios_va sel_of(ios_va ptr)
{
    if (!ptr) return 0;
    ios_va slot = (ptr >> 2) & 4095;
    if (sel_ptr_cache[slot] == ptr) return sel_id_cache[slot];
    uint32_t id = sel_intern(gstr(ptr), ptr);
    sel_ptr_cache[slot] = ptr;
    sel_id_cache[slot] = id;
    return id;
}

ios_va ios_objc_sel(const char *name)
{
    ios_va id = sel_intern(name, 0);
    if (!sels[id - 1].guest) sels[id - 1].guest = ios_strdup(name);
    return sels[id - 1].guest;
}

/* ---- classes -------------------------------------------------------------- */

struct cls {
    ios_va addr;
    char *name;
    struct cls *super;
    ios_va ro;            /* guest class_ro_t, 0 for host classes */
    ios_va instance_size;
    uint8_t has_methods;                 /* Methods may be replaced but never removed. */
    uint8_t meta, slid, imported;         /* named by an import: a host class unless an image defines it */
};

static struct cls **cls_table;           /* by guest address */
static ios_va cls_table_cap, cls_count;

static struct cls **cls_slot(struct cls **table, size_t cap, ios_va addr)
{
    size_t i = (addr >> 4) * 2654435761u & (cap - 1);
    while (table[i] && table[i]->addr != addr) i = (i + 1) & (cap - 1);
    return &table[i];
}

static struct cls *cls_find(ios_va addr)
{
    return cls_table_cap ? *cls_slot(cls_table, cls_table_cap, addr) : NULL;
}

static void cls_add(struct cls *c)
{
    if (cls_count * 2 >= cls_table_cap) {
        size_t cap = cls_table_cap ? cls_table_cap * 2 : 1024;
        struct cls **table = calloc(cap, sizeof *table);
        for (size_t k = 0; k < cls_table_cap; k++) {
            struct cls *entry = cls_table[k];
            if (entry) *cls_slot(table, cap, entry->addr) = entry;
        }
        free(cls_table);
        cls_table = table;
        cls_table_cap = cap;
    }
    *cls_slot(cls_table, cls_table_cap, c->addr) = c;
    cls_count++;
}

/* Name -> class (instance side) for host and app classes. */
struct name_entry { struct cls *cls, *meta; };
static struct name_entry *names;
static uint32_t *name_index; /* dense array index + 1, zero marks an empty slot */
static size_t name_count, name_cap;

static uint32_t *name_slot(const char *name)
{
    size_t mask = 2 * name_cap - 1;
    size_t i = str_hash(name) & mask;
    while (name_index[i] && strcmp(names[name_index[i] - 1].cls->name, name))
        i = (i + 1) & mask;
    return &name_index[i];
}

static struct name_entry *name_find(const char *name)
{
    uint32_t id = name_cap ? *name_slot(name) : 0;
    return id ? &names[id - 1] : NULL;
}

/* Keep all classes for instance-size propagation, but resolve duplicate
 * names to the first registration, including after a resize. */
static struct name_entry *name_add(struct cls *c, struct cls *m)
{
    if (name_count == name_cap) {
        name_cap = name_cap ? name_cap * 2 : 256;
        names = realloc(names, name_cap * sizeof *names);
        free(name_index);
        name_index = calloc(2 * name_cap, sizeof *name_index);
        for (size_t i = name_count; i; --i)
            *name_slot(names[i - 1].cls->name) = i;
    }
    uint32_t *slot = name_slot(c->name);
    if (!*slot) *slot = name_count + 1;
    names[name_count] = (struct name_entry){c, m};
    return &names[name_count++];
}

static struct name_entry *class_pair(const char *name, struct cls *parent,
                                     struct cls *pmeta, uint32_t extra)
{
    struct cls *c = calloc(2, sizeof *c), *m = c + 1;
    ios_va ca = ios_host_data_alloc(8 * W + extra), ma = ios_host_data_alloc(8 * W);
    c->addr = ca;
    c->name = strdup(name);
    c->super = parent;
    c->instance_size = parent ? parent->instance_size : W;
    m->addr = ma;
    m->name = c->name;
    m->meta = 1;
    m->super = parent ? pmeta : c;
    struct name_entry *root = name_find("NSObject");
    ios_wrp(ca, ma);
    ios_wrp(ca + CLS_SUPER, parent ? parent->addr : 0);
    ios_wrp(ma, root ? root->meta->addr : ma);
    ios_wrp(ma + CLS_SUPER, m->super ? m->super->addr : 0);
    cls_add(c);
    cls_add(m);
    return name_add(c, m);
}

/* Superclasses of the host classes the apps name; unknown ones derive from NSObject. */
static const char *const host_super[][2] = {
    {"NSMutableString", "NSString"}, {"NSMutableArray", "NSArray"},
    {"NSMutableDictionary", "NSDictionary"}, {"NSMutableData", "NSData"},
    {"NSMutableCharacterSet", "NSObject"}, {"NSDecimalNumber", "NSNumber"},
    {"NSNumber", "NSValue"}, {"NSMutableURLRequest", "NSURLRequest"},
    {"UIResponder", "NSObject"}, {"UIScene", "UIResponder"}, {"UIWindowScene", "UIScene"}, {"UIView", "UIResponder"}, {"UIWindow", "UIView"},
    {"UIImageView", "UIView"}, {"UITextView", "UIScrollView"}, {"UIScrollView", "UIView"},
    {"UIViewController", "UIResponder"}, {"UIDocumentPickerViewController", "UIViewController"}, {"UIApplication", "UIResponder"},
    {"CAEAGLLayer", "CALayer"}, {"CAMetalLayer", "CALayer"}, {"UIAlertView", "UIView"},
    {"NSAutoreleasePool", "NSObject"}, {"NSException", "NSObject"},
    {"__NSCFConstantString", "NSString"}, {"NSMutableSet", "NSSet"}, {"NSEnumerator", "NSObject"},
    {"NSCharacterSet", "NSObject"}, {"NSPredicate", "NSObject"}, {"NSValue", "NSObject"}, {"NSScanner", "NSObject"}, {"NSConstantArray", "NSObject"}, {"NSConstantDictionary", "NSObject"}, {"NSConstantIntegerNumber", "NSObject"}, {"NSConstantFloatNumber", "NSObject"}, {"NSConstantDoubleNumber", "NSObject"}, {"NSMutableCharacterSet", "NSCharacterSet"},
    {"__NSStackBlock__", "NSObject"}, {"__NSGlobalBlock__", "NSObject"}, {"__NSMallocBlock__", "NSObject"},
};

static struct name_entry *host_class(const char *name)
{
    struct name_entry *e = name_find(name);
    if (e) return e;
    const char *super = strcmp(name, "NSObject") ? "NSObject" : NULL;
    for (size_t i = 0; i < sizeof host_super / sizeof *host_super; i++)
        if (!strcmp(host_super[i][0], name)) super = host_super[i][1];
    struct name_entry *parent = super ? host_class(super) : NULL;
    return class_pair(name, parent ? parent->cls : NULL, parent ? parent->meta : NULL, 0);
}

ios_va ios_objc_class_cell(const char *name, int meta)
{
    struct name_entry *e = host_class(name);
    e->cls->imported = 1;
    return meta ? e->meta->addr : e->cls->addr;
}

ios_va ios_objc_class(const char *name)
{
    struct name_entry *e = name_find(name);
    return e ? e->cls->addr : 0;
}

const char *ios_objc_class_name(ios_va cls)
{
    struct cls *c = cls_find(cls);
    return c ? c->name : "?";
}

ios_va ios_objc_isa(ios_va obj) { return obj ? ios_rdp(obj) : 0; }

static int is_subclass(struct cls *c, struct cls *of)
{
    for (; c; c = c->super)
        if (c == of) return 1;
    return 0;
}

int ios_objc_class_inherits(ios_va cls, ios_va of)     /* +isSubclassOfClass: */
{
    struct cls *c = cls_find(cls), *o = cls_find(of);
    return c && o && is_subclass(c, o);
}

int ios_objc_is_kind_of(ios_va obj, const char *cls)
{
    struct name_entry *e = name_find(cls);
    return obj && e && is_subclass(cls_find(ios_rdp(obj)), e->cls);
}

/* ---- methods -------------------------------------------------------------- */

struct method { ios_va cls, sel, imp; ios_host_fn fn; };
static struct method *mtab;
static ios_va mtab_cap, mtab_count;

/* Fold the high bits into the probe index: class addresses are aligned,
 * and many classes implement the same selector. */
static struct method *method_slot(struct method *table, size_t cap, ios_va cls, ios_va sel)
{
    uint32_t hash = (uint32_t)(cls * 2654435761u) ^ (uint32_t)(sel * 40503u);
    size_t i = (hash ^ (hash >> 16)) & (cap - 1);
    while (table[i].cls && (table[i].cls != cls || table[i].sel != sel))
        i = (i + 1) & (cap - 1);
    return &table[i];
}

static struct method *method_find(ios_va cls, ios_va sel)
{
    if (!mtab_cap) return NULL;
    struct method *m = method_slot(mtab, mtab_cap, cls, sel);
    return m->cls ? m : NULL;
}

static void method_put(ios_va cls, ios_va sel, ios_va imp, ios_host_fn fn)
{
    struct method *m = mtab_cap ? method_slot(mtab, mtab_cap, cls, sel) : NULL;
    if (!m || (!m->cls && mtab_count * 2 >= mtab_cap)) {
        size_t cap = mtab_cap ? mtab_cap * 2 : 4096;
        struct method *table = calloc(cap, sizeof *table);
        for (size_t k = 0; k < mtab_cap; ++k) {
            if (mtab[k].cls)
                *method_slot(table, cap, mtab[k].cls, mtab[k].sel) = mtab[k];
        }
        free(mtab);
        mtab = table;
        mtab_cap = cap;
        m = method_slot(mtab, cap, cls, sel);
    }
    if (!m->cls) {
        ++mtab_count;
        struct cls *owner = cls_find(cls);
        if (owner) owner->has_methods = 1;
    }
    *m = (struct method){cls, sel, imp, fn};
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

static struct method *lookup(struct cls *c, ios_va sel)
{
    for (; c; c = c->super) {
        struct method *m = method_find(c->addr, sel);
        if (m) return m;
    }
    return NULL;
}

/* Walk a guest method_list_t {entsize_flags, count, {name, types, imp}...}. */
static void add_guest_methods(ios_va cls, ios_va list)
{
    if (!list) return;
    ios_va count = ios_rd32(list + 4);
    ios_va step = ios_rd32(list) & ~3u;
    if (step < METHOD_STEP) step = METHOD_STEP;
    for (ios_va i = 0; i < count; i++) {
        ios_va m = list + 8 + i * step;
        method_put(cls, sel_of(ios_rdp(m)), ios_rdp(m + 2 * W), NULL);
    }
}

static struct cls *add_guest_class(ios_va addr, int meta)
{
    struct cls *c = cls_find(addr);
    if (c) return c;
    c = calloc(1, sizeof *c);
    c->addr = addr;
    c->meta = meta;
    c->ro = ios_rdp(addr + CLS_BITS) & (ios_guest64 ? UINT64_C(0x7ffffffffff8) : ~(ios_va)3);
    c->name = c->ro ? strdup(gstr(ios_rdp(c->ro + RO_NAME))) : "?";
    c->instance_size = c->ro ? ios_rd32(c->ro + RO_SIZE) : W;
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
    ios_va start = ios_rd32(c->ro + RO_START), super_size = c->super ? c->super->instance_size : 0;
    if (!c->super || super_size <= start) return;
    ios_va shift = super_size - start;
    ios_va list = ios_rdp(c->ro + RO_IVARS);
    ios_va count = list ? ios_rd32(list + 4) : 0, step = list ? ios_rd32(list) & ~3u : 0;
    for (ios_va i = 0; i < count; i++) {
        ios_va offset = ios_rdp(list + 8 + i * step);
        ios_wr32(offset, ios_rd32(offset) + shift);
    }
    c->instance_size += shift;
}

int ios_objc_load(ios_va classlist, ios_va classes, ios_va catlist, ios_va cats)
{
    for (ios_va i = 0; i < classes; i++) {
        ios_va addr = ios_rdp(classlist + W * i);
        ios_va isa = ios_rdp(addr);
        struct cls *c = add_guest_class(addr, 0), *m = add_guest_class(isa, 1);
        add_guest_methods(addr, c->ro ? ios_rdp(c->ro + RO_METHODS) : 0);
        add_guest_methods(isa, m->ro ? ios_rdp(m->ro + RO_METHODS) : 0);
        name_add(c, m);
    }
    /* Superclass links, once every app class is known. */
    for (ios_va i = 0; i < classes; i++) {
        ios_va addr = ios_rdp(classlist + W * i);
        struct cls *c = cls_find(addr), *m = cls_find(ios_rdp(addr));
        c->super = cls_find(ios_rdp(addr + CLS_SUPER));
        m->super = cls_find(ios_rdp(ios_rdp(addr) + CLS_SUPER));
    }
    for (ios_va i = 0; i < classes; i++) slide_ivars(cls_find(ios_rdp(classlist + W * i)));
    for (ios_va i = 0; i < cats; i++) {
        ios_va cat = ios_rdp(catlist + W * i);
        ios_va target = ios_rdp(cat + CAT_CLASS);
        struct cls *c = cls_find(target);
        if (!c) {
            fprintf(stderr, "[objc] category %s on unknown class %#llx\n",
                    gstr(ios_rdp(cat)), (unsigned long long)target);
            continue;
        }
        add_guest_methods(target, ios_rdp(cat + CAT_INST));
        add_guest_methods(ios_rdp(target), ios_rdp(cat + CAT_CLASSM));
    }
    return 0;
}

/* ---- objects ------------------------------------------------------------- */

#define OBJ_MAGIC 0x0b1ec700u
#define HDR (ios_guest64 ? 16u : 8u)      /* hidden header {retain count, magic} before an object */

/* Objective-C++ classes hold C++ ivars: .cxx_construct (super first) runs at allocation, .cxx_destruct (derived first)
 * before the storage goes. */
static void cxx_run(struct cls *c, ios_va obj, int construct)
{
    if (!c) return;
    static ios_va sel_c, sel_d;
    if (!sel_c) { sel_c = sel_intern(".cxx_construct", 0); sel_d = sel_intern(".cxx_destruct", 0); }
    if (construct) cxx_run(c->super, obj, 1);
    struct method *m = method_find(c->addr, construct ? sel_c : sel_d);
    if (m && m->imp) ios_call(m->imp, obj, construct ? sel_c : sel_d, 0, 0, NULL, 0);
    if (!construct) cxx_run(c->super, obj, 0);
}

void ios_objc_cxx_destruct(ios_va obj) { cxx_run(cls_find(ios_rdp(obj)), obj, 0); }

ios_va ios_objc_new_object(ios_va cls, ios_va extra)
{
    struct cls *c = cls_find(cls);
    ios_va size = c ? c->instance_size : W;
    if (size < W) size = W;
    ios_va p = ios_calloc(HDR + size + extra);
    if (!p) return 0;
    ios_wr32(p, 1);
    ios_wr32(p + 4, OBJ_MAGIC);
    ios_wrp(p + HDR, cls);
    if (c && c->ro) cxx_run(c, p + HDR, 1);
    return p + HDR;
}

static int is_heap_object(ios_va obj)
{
    return obj >= HDR && ios_rd32(obj - HDR + 4) == OBJ_MAGIC;
}

ios_va ios_objc_retain(ios_va obj)
{
    if (is_heap_object(obj)) ios_wr32(obj - HDR, ios_rd32(obj - HDR) + 1);
    return obj;
}

static ios_va sel_dealloc;

void ios_objc_release(ios_reg *r, ios_va obj)
{
    if (!is_heap_object(obj)) return;
    ios_va n = ios_rd32(obj - HDR);
    if (n > 1) { ios_wr32(obj - HDR, n - 1); return; }
    ios_wr32(obj - HDR, 0);
    if (!sel_dealloc) sel_dealloc = sel_intern("dealloc", 0);
    struct method *m = lookup(cls_find(ios_rdp(obj)), sel_dealloc);
    if (m && m->imp && r) {          /* tail-call the app's dealloc, which ends in [super dealloc] */
        r[0] = obj;
        r[1] = ios_objc_sel("dealloc");
        ios_host_jump(m->imp);
    } else if (m && m->fn) {
        ios_reg regs[16] = { obj, ios_objc_sel("dealloc") };
        m->fn(regs);
    }
}

int ios_objc_responds(ios_va cls, ios_va sel)
{
    return lookup(cls_find(cls), sel_of(sel)) != NULL;
}

void ios_objc_set_instance_size(const char *name, uint32_t size)
{
    struct cls *base = host_class(name)->cls;
    for (ios_va i = 0; i < name_count; i++)         /* host subclasses grow with their superclass */
        if (is_subclass(names[i].cls, base) && names[i].cls->instance_size < size && !names[i].cls->ro)
            names[i].cls->instance_size = size;
}

ios_va ios_objc_send_sel(ios_va obj, ios_va sel, ios_va a, ios_va b)
{
    if (!obj) return 0;
    struct method *m = lookup(cls_find(ios_rdp(obj)), sel_of(sel));
    if (!m) {
        fprintf(stderr, "[objc] performSelector: -[%s %s] not implemented\n",
                ios_objc_class_name(ios_rdp(obj)), gstr(sel));
        return 0;
    }
    if (m->imp) return ios_call(m->imp, obj, sel, a, b, NULL, 0);
    ios_reg regs[16] = { obj, sel, a, b };
    m->fn(regs);
    return regs[0];
}

/* Autorelease pools: a stack of pending objects with pool markers. */
static ios_va *pending;
static ios_va pending_count, pending_cap;

static void pending_push(ios_va value)
{
    if (pending_count == pending_cap) {
        pending_cap = pending_cap ? pending_cap * 2 : 64;
        pending = realloc(pending, pending_cap * sizeof *pending);
    }
    pending[pending_count++] = value;
}

ios_va ios_objc_autorelease(ios_va obj)
{
    if (is_heap_object(obj)) pending_push(obj);
    return obj;
}

void ios_objc_autorelease_raw(ios_va buffer)
{
    if (buffer) pending_push(buffer | 1);
}

static ios_va pool_push(void) { return pending_count; }
static void pool_pop(ios_va mark)
{
    while (pending_count > mark) {
        ios_va obj = pending[--pending_count];
        if (obj & 1) ios_free(obj & ~(ios_va)1);
        else ios_objc_release(NULL, obj);
    }
}

/* ---- sending ---------------------------------------------------------------- */

static int fatal;
int ios_objc_failed(void) { return fatal; }

/* A class that an image imports, that no image defines and the host does not implement (its code is Swift, whose
 * runtime cannot be supplied): the class is unavailable and a message to it answers nil. */
static int class_absent(struct cls *c)
{
    for (; c; c = c->super) {
        if (!strcmp(c->name, "NSObject")) return 0;
        if (!c->imported || c->has_methods) return 0;
        if (c->super && strcmp(c->super->name, "NSObject")) continue;
        return 1;
    }
    return 0;
}

static void unrecognized(ios_reg *r, struct cls *c, const char *how)
{
    fatal = 1;
    fprintf(stderr, "[objc] %s: -[%s %s] not implemented (self=%#llx lr=%#llx)\n", how,
            c ? c->name : "?", gstr(r[1]), (unsigned long long)r[0], (unsigned long long)r[14]);
    ios_host_jump(0xffffffffu);        /* host stops the process */
}

static void h_msgSend(ios_reg *r)
{
    ios_va self = r[0];
    if (!self) { r[0] = r[1] = 0; return; }
    struct cls *c = cls_find(ios_rdp(self));
    struct method *m = lookup(c, sel_of(r[1]));
    static int trace = -1;
    if (trace < 0) trace = getenv("LUNARIA_TRACE_IOS_CALLS") != NULL;
    if (trace) fprintf(stderr, "[send] %c[%s %s] self=%#llx a=%#llx,%#llx lr=%#llx %s\n", c && c->meta ? '+' : '-', c ? c->name : "?", gstr(r[1]), (unsigned long long)self, (unsigned long long)r[2], (unsigned long long)r[3], (unsigned long long)r[14], m ? (m->imp ? "guest" : "host") : "MISSING");
    if (!m) {                                  /* -forwardingTargetForSelector: names another receiver */
        struct method *fwd = lookup(c, sel_intern("forwardingTargetForSelector:", 0));
        if (fwd && fwd->fn) {
            ios_reg q[16];
            memcpy(q, r, sizeof q);
            q[2] = q[1];
            fwd->fn(q);
            if (q[0] && q[0] != self) {
                r[0] = q[0];
                c = cls_find(ios_rdp(r[0]));
                m = lookup(c, sel_of(r[1]));
            }
        }
    }
    if (!m && c && !c->meta) {                 /* +resolveInstanceMethod: may supply the method on demand */
        struct method *resolve = lookup(cls_find(ios_rdp(c->addr)), sel_intern("resolveInstanceMethod:", 0));
        if (resolve && resolve->imp) {
            ios_call(resolve->imp, c->addr, ios_objc_sel("resolveInstanceMethod:"), r[1], 0, NULL, 0);
            m = lookup(c, sel_of(r[1]));
        }
    }
    struct cls *instance = c;
    if (!m && c && c->meta) {
        struct name_entry *entry = name_find(c->name);
        instance = entry ? entry->cls : NULL;
    }
    if (!m && class_absent(instance)) {
        static int said;
        if (said++ < 8) fprintf(stderr, "[objc] %s is not available (its framework is Swift): -%s answers nil\n", c->name, gstr(r[1]));
        r[0] = r[1] = 0;
        return;
    }
    if (!m) { unrecognized(r, c, "objc_msgSend"); return; }
    if (m->imp) ios_host_jump(m->imp);
    else m->fn(r);
}

/* Struct return: r0 = result pointer, r1 = self, r2 = _cmd. */
static void h_msgSend_stret(ios_reg *r)
{
    ios_va self = r[1];
    if (!self) return;
    struct cls *c = cls_find(ios_rdp(self));
    struct method *m = lookup(c, sel_of(r[2]));
    if (getenv("LUNARIA_TRACE_IOS_CALLS")) fprintf(stderr, "[send] stret %c[%s %s] self=%#llx lr=%#llx %s\n", c && c->meta ? '+' : '-', c ? c->name : "?", gstr(r[2]), (unsigned long long)self, (unsigned long long)r[14], m ? (m->imp ? "guest" : "host") : "MISSING");
    if (!m) { ios_reg s[16]; memcpy(s, r, sizeof s); s[0] = s[1]; s[1] = s[2];
              unrecognized(s, c, "objc_msgSend_stret"); return; }
    if (m->imp) { ios_host_jump(m->imp); return; }
    ios_reg s[16];
    memcpy(s, r, sizeof s);
    s[12] = r[0];
    s[0] = r[1]; s[1] = r[2]; s[2] = r[3];
    s[3] = ios_rdp(r[13]);
    s[13] = r[13] + W;
    m->fn(s);
}

/* objc_super {receiver, class}; Super2 starts at the superclass of that class. */
static void h_msgSendSuper2(ios_reg *r)
{
    ios_va sup = r[0];
    struct cls *start = cls_find(ios_rdp(sup + W));
    struct method *m = lookup(start ? start->super : NULL, sel_of(r[1]));
    r[0] = ios_rdp(sup);
    if (!m) { unrecognized(r, start, "objc_msgSendSuper2"); return; }
    if (m->imp) ios_host_jump(m->imp);
    else m->fn(r);
}

/* The guest IMP that answers `sel` for `obj`, or 0 (no method, or a host method). */
ios_va ios_objc_imp(ios_va obj, ios_va sel)
{
    if (!obj) return 0;
    struct method *m = lookup(cls_find(ios_rdp(obj)), sel_of(sel));
    return m ? m->imp : 0;
}

ios_va ios_objc_send(ios_va obj, const char *sel, ios_va a, ios_va b, ios_va c)
{
    if (!obj) return 0;
    struct method *m = lookup(cls_find(ios_rdp(obj)), sel_intern(sel, 0));
    if (!m) {
        fprintf(stderr, "[objc] host send: -[%s %s] not implemented\n",
                ios_objc_class_name(ios_rdp(obj)), sel);
        return 0;
    }
    ios_va selp = ios_objc_sel(sel);
    if (m->imp) return ios_call(m->imp, obj, selp, a, b, (ios_va[]){c}, 1);
    ios_reg regs[16] = { obj, selp, a, b };
    if (ios_guest64) { regs[4] = c; m->fn(regs); return regs[0]; }
    ios_va stack = ios_calloc(4);
    if (!stack) return 0;
    ios_wr32(stack,c);
    regs[13] = stack;
    m->fn(regs);
    ios_free(stack);
    return regs[0];
}

/* ---- C API ---------------------------------------------------------------- */

static void h_retain(ios_reg *r) { ios_objc_retain(r[0]); }
static void h_release(ios_reg *r) { ios_objc_release(r, r[0]); }
static void h_autorelease(ios_reg *r) { ios_objc_autorelease(r[0]); }
static void h_pool_push(ios_reg *r) { r[0] = pool_push(); }
static void h_pool_pop(ios_reg *r) { pool_pop(r[0]); }
static void h_store_strong(ios_reg *r)   /* (id *slot, id value) */
{
    ios_va old = ios_rdp(r[0]);
    ios_objc_retain(r[1]);
    ios_wrp(r[0], r[1]);
    ios_objc_release(r, old);
}
static void h_sel_getName(ios_reg *r) { r[0] = r[0] ? r[0] : ios_objc_sel("<null selector>"); }   /* a SEL is its name's address */
static void h_sel_getUid(ios_reg *r) { r[0] = ios_objc_sel(gstr(r[0])); }
static void h_zero(ios_reg *r) { r[0] = 0; }
static void h_getClass(ios_reg *r) { const char *n = gstr(r[0]); r[0] = ios_objc_class(n);}
static void h_getMetaClass(ios_reg *r)
{
    struct name_entry *e = name_find(gstr(r[0]));
    r[0] = e ? e->meta->addr : 0;
}
static void h_object_getClass(ios_reg *r) { r[0] = r[0] ? ios_rdp(r[0]) : 0; }
static void h_class_getName(ios_reg *r)
{
    struct cls *c = cls_find(r[0]);

    r[0] = c ? ios_strdup(c->name) : 0;
}
static void h_class_getSuperclass(ios_reg *r)
{
    struct cls *c = cls_find(r[0]);

    r[0] = c && c->super ? c->super->addr : 0;
}
static void h_class_respondsToSelector(ios_reg *r)
{
    r[0] = lookup(cls_find(r[0]), sel_of(r[1])) != NULL;
}
/* Property accessors synthesised by the compiler: (self, _cmd, offset, atomic[, ...]). */
static void h_getProperty(ios_reg *r)
{
    ios_va v = ios_rdp(r[0] + r[2]);
    ios_objc_retain(v);
    ios_objc_autorelease(v);
    r[0] = v;
}
static void set_property(ios_reg *r, int copy)
{
    ios_va slot = r[0] + r[2], old = ios_rdp(slot), value = r[3];
    if (copy) value = ios_objc_send(value, "copy", 0, 0, 0);
    else ios_objc_retain(value);
    ios_wrp(slot, value);
    ios_objc_release(r, old);
}
/* (self, _cmd, offset, new, atomic, shouldCopy) */
static void h_setProperty(ios_reg *r) { set_property(r, ios_arg(r, 4) != 0); }
static void h_setProperty_copy(ios_reg *r) { set_property(r, 1); }
static void h_setProperty_plain(ios_reg *r) { set_property(r, 0); }


/* ---- reflection ------------------------------------------------------------------- */

static void h_class_getInstanceSize(ios_reg *r)
{
    struct cls *c = cls_find(r[0]);
    r[0] = c ? c->instance_size : 0;
}
/* ivar_t {offset*, name, type, alignment, size}; ivar_list_t {entsize_flags, count, ...}. */
static ios_va find_ivar(struct cls *c, const char *name)
{
    for (; c; c = c->super) {
        ios_va list = c->ro ? ios_rdp(c->ro + RO_IVARS) : 0;
        if (!list) continue;
        ios_va count = ios_rd32(list + 4), step = ios_rd32(list) & ~3u;
        for (ios_va i = 0; i < count; i++) {
            ios_va iv = list + 8 + i * step;
            if (!strcmp(gstr(ios_rdp(iv + W)), name)) return iv;
        }
    }
    return 0;
}
static void h_class_getInstanceVariable(ios_reg *r) { r[0] = find_ivar(cls_find(r[0]), gstr(r[1])); }
static void h_ivar_getName(ios_reg *r) { r[0] = ios_rdp(r[0] + W); }
static void h_ivar_getOffset(ios_reg *r) { r[0] = ios_rd32(ios_rdp(r[0])); }
static void h_object_getIvar(ios_reg *r) { r[0] = ios_rdp(r[0] + ios_rd32(ios_rdp(r[1]))); }
static void h_object_setIvar(ios_reg *r) { ios_wrp(r[0] + ios_rd32(ios_rdp(r[1])), r[2]); }
static void h_object_setClass(ios_reg *r)
{
    ios_va old = ios_rdp(r[0]);
    ios_wrp(r[0], r[1]);
    r[0] = old;
}
static void h_class_isMetaClass(ios_reg *r) { struct cls *c = cls_find(r[0]); r[0] = c && c->meta; }

/* Method handles handed to the app: {sel, types, imp, class}. */
static void h_class_getInstanceMethod(ios_reg *r)
{
    struct cls *c = cls_find(r[0]);
    ios_va id = sel_of(r[1]);
    struct method *m = lookup(c, id);
    if (!m) { r[0] = 0; return; }
    static ios_va cells[256][1];
    (void)cells;
    ios_va cell = ios_calloc(4 * W);
    ios_wrp(cell, r[1]);
    ios_wrp(cell + 2 * W, m->imp);
    ios_wrp(cell + 3 * W, c->addr);
    r[0] = cell;
}
static void h_method_setImplementation(ios_reg *r)
{
    ios_va old = ios_rdp(r[0] + 2 * W);
    ios_wrp(r[0] + 2 * W, r[1]);
    method_put(ios_rdp(r[0] + 3 * W), sel_of(ios_rdp(r[0])), r[1], NULL);
    r[0] = old;
}
static void h_class_addMethod(ios_reg *r)      /* (cls, sel, imp, types) */
{
    ios_va id = sel_of(r[1]);
    if (getenv("LUNARIA_TRACE_IOS_CALLS")) fprintf(stderr, "[addMethod] %s %s\n", ios_objc_class_name(r[0]), gstr(r[1]));
    if (method_find(r[0], id)) { r[0] = 0; return; }
    method_put(r[0], id, r[2], NULL);
    r[0] = 1;
}
static void h_class_replaceMethod(ios_reg *r)
{
    ios_va id = sel_of(r[1]);
    struct method *m = method_find(r[0], id);
    ios_va old = m ? m->imp : 0;
    method_put(r[0], id, r[2], NULL);
    r[0] = old;
}
static void h_one(ios_reg *r) { r[0] = 1; }
static void h_noop_objc(ios_reg *r) { (void)r; }
static void h_getIndexedIvars(ios_reg *r)          /* the extra bytes follow the instance variables */
{
    struct cls *c = r[0] ? cls_find(ios_rdp(r[0])) : NULL;
    r[0] = !c ? 0 : c->meta ? r[0] + 8 * W : r[0] + c->instance_size;   /* a class keeps them after its own struct */
}
/* Classes the app makes at run time: a host-held class and metaclass under the named superclass. */
static void h_readClassPair(ios_reg *r)            /* (class, objc_image_info *): register a statically built class */
{
    if (!cls_find(r[0])) {
        ios_va list = ios_host_data_alloc(8);
        ios_wrp(list, r[0]);
        ios_objc_load(list, 1, 0, 0);
    }
}
static void h_allocateClassPair(ios_reg *r)        /* (superclass, name, extraBytes) */
{
    struct cls *parent = cls_find(r[0]);
    const char *name = gstr(r[1]);
    if (!parent || name_find(name)) { r[0] = 0; return; }
    struct cls *pmeta = cls_find(ios_rdp(parent->addr));
    r[0] = class_pair(name, parent, pmeta, r[2])->cls->addr;
}
static void h_class_addIvar(ios_reg *r)            /* (cls, name, size, alignment (log2), types) */
{
    struct cls *c = cls_find(r[0]);
    if (!c) { r[0] = 0; return; }
    ios_va align = (ios_va)1 << (r[3] & 15);
    c->instance_size = (c->instance_size + align - 1) & ~(align - 1);
    c->instance_size += r[2];
    r[0] = 1;
}
/* methodForSelector: / instanceMethodForSelector: give an IMP the app can call. */
static ios_va imp_for(struct cls *c, ios_va sel)
{
    struct method *m = lookup(c, sel_of(sel));
    return !m ? 0 : m->imp ? m->imp : ios_host_make_stub(m->fn);
}
static void m_methodForSelector(ios_reg *r) { r[0] = imp_for(cls_find(ios_rdp(r[0])), r[2]); }
static void m_instanceMethodForSelector(ios_reg *r) { r[0] = imp_for(cls_find(r[0]), r[2]); }

/* ---- the rest of the C API ---------------------------------------------------------- */

static void h_objc_alloc(ios_reg *r) { r[0] = ios_objc_send(r[0], "alloc", 0, 0, 0); }
static void h_objc_alloc_init(ios_reg *r)
{
    ios_va obj = ios_objc_send(r[0], "alloc", 0, 0, 0);
    r[0] = ios_objc_send(obj, "init", 0, 0, 0);
}
static void h_objc_opt_new(ios_reg *r) { h_objc_alloc_init(r); }
static void h_objc_opt_class(ios_reg *r) { r[0] = r[0] ? ios_objc_send(r[0], "class", 0, 0, 0) : 0; }
static void h_objc_opt_self(ios_reg *r) { (void)r; }
static void h_objc_opt_isKindOfClass(ios_reg *r) { r[0] = r[0] ? ios_objc_send(r[0], "isKindOfClass:", r[2], 0, 0) & 0xff : 0; }
static void h_objc_opt_responds(ios_reg *r) { r[0] = r[0] ? ios_objc_send(r[0], "respondsToSelector:", r[2], 0, 0) & 0xff : 0; }
static void h_retainAutorelease(ios_reg *r) { ios_objc_retain(r[0]); ios_objc_autorelease(r[0]); }
static void h_identity(ios_reg *r) { (void)r; }
/* Weak references are plain references: the host keeps no table to zero them when the object dies. */
static void h_storeWeak(ios_reg *r) { ios_wrp(r[0], r[1]); r[0] = r[1]; }
static void h_loadWeakRetained(ios_reg *r) { r[0] = ios_rdp(r[0]); ios_objc_retain(r[0]); }
static void h_destroyWeak(ios_reg *r) { ios_wrp(r[0], 0); }
static void h_copyWeak(ios_reg *r) { ios_wrp(r[0], ios_rdp(r[1])); }

/* objc_setAssociatedObject: (object, key) -> value, retained for the retaining policies. */
static struct { ios_va object, key, value; } *assoc;
static unsigned assoc_count, assoc_cap;
static unsigned assoc_find(ios_va object, ios_va key)
{
    for (unsigned i = 0; i < assoc_count; i++)
        if (assoc[i].object == object && assoc[i].key == key) return i + 1;
    return 0;
}
static void h_setAssociatedObject(ios_reg *r)     /* (object, key, value, policy) */
{
    unsigned at = assoc_find(r[0], r[1]);
    if ((r[3] & 3) == 1 || (r[3] & 3) == 3) ios_objc_retain(r[2]);
    if (at) { ios_objc_release(NULL, assoc[at - 1].value); assoc[at - 1].value = r[2]; return; }
    if (assoc_count == assoc_cap) {
        assoc_cap = assoc_cap ? assoc_cap * 2 : 64;
        assoc = realloc(assoc, assoc_cap * sizeof *assoc);
    }
    assoc[assoc_count].object = r[0];
    assoc[assoc_count].key = r[1];
    assoc[assoc_count++].value = r[2];
}
static void h_getAssociatedObject(ios_reg *r)
{
    unsigned at = assoc_find(r[0], r[1]);
    r[0] = at ? assoc[at - 1].value : 0;
}
/* objc_msgSendSuper(objc_super {receiver, class}, sel): the lookup starts at `class` itself. */
static void h_msgSendSuper(ios_reg *r)
{
    ios_va sup = r[0];
    struct method *m = lookup(cls_find(ios_rdp(sup + W)), sel_of(r[1]));
    r[0] = ios_rdp(sup);
    if (!m) { unrecognized(r, cls_find(ios_rdp(sup + W)), "objc_msgSendSuper"); return; }
    if (m->imp) ios_host_jump(m->imp);
    else m->fn(r);
}
static void h_class_createInstance(ios_reg *r) { r[0] = ios_objc_new_object(r[0], (ios_va)r[1]); }
static void h_class_getMethodImplementation(ios_reg *r) { r[0] = imp_for(cls_find(r[0]), r[1]); }
static void h_method_getImplementation(ios_reg *r) { r[0] = ios_rdp(r[0] + 2 * W); }
static void h_class_getClassMethod(ios_reg *r)
{
    ios_va meta = r[0] ? ios_rdp(r[0]) : 0;
    ios_reg regs[16] = { meta, r[1] };
    h_class_getInstanceMethod(regs);
    r[0] = regs[0];
}
static void h_exception_throw(ios_reg *r)
{
    ios_va name = ios_objc_send(r[0], "name", 0, 0, 0), reason = ios_objc_send(r[0], "reason", 0, 0, 0);
    ios_va name_text = name ? ios_objc_send(name, "UTF8String", 0, 0, 0) : 0, reason_text = reason ? ios_objc_send(reason, "UTF8String", 0, 0, 0) : 0;
    fprintf(stderr, "[objc] uncaught exception %s (%s: %s) thrown: Objective-C exceptions are not supported\n",
            ios_objc_class_name(ios_rdp(r[0])), name_text ? (const char *)ios_gp(name_text) : "", reason_text ? (const char *)ios_gp(reason_text) : "");
    ios_host_jump(0xffffffffu);
}

static const struct { const char *name; ios_host_fn fn; } functions[] = {
    { "_objc_alloc", h_objc_alloc }, { "_objc_alloc_init", h_objc_alloc_init }, { "_objc_allocWithZone", h_objc_alloc },
    { "_objc_opt_new", h_objc_opt_new }, { "_objc_opt_class", h_objc_opt_class }, { "_objc_opt_self", h_objc_opt_self },
    { "_objc_opt_isKindOfClass", h_objc_opt_isKindOfClass }, { "_objc_opt_respondsToSelector", h_objc_opt_responds },
    { "_objc_retainAutorelease", h_retainAutorelease }, { "_objc_retainAutoreleaseReturnValue", h_retainAutorelease },
    { "_objc_unsafeClaimAutoreleasedReturnValue", h_identity }, { "_objc_retainBlock", h_identity },
    { "_objc_initWeak", h_storeWeak }, { "_objc_storeWeak", h_storeWeak }, { "_objc_loadWeakRetained", h_loadWeakRetained },
    { "_objc_destroyWeak", h_destroyWeak }, { "_objc_copyWeak", h_copyWeak },
    { "_objc_setAssociatedObject", h_setAssociatedObject }, { "_objc_getAssociatedObject", h_getAssociatedObject },
    { "_objc_msgSendSuper", h_msgSendSuper }, { "_class_createInstance", h_class_createInstance },
    { "_class_getMethodImplementation", h_class_getMethodImplementation },
    { "_method_getImplementation", h_method_getImplementation }, { "_class_getClassMethod", h_class_getClassMethod },
    { "_objc_exception_throw", h_exception_throw },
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
    { "_sel_getName", h_sel_getName },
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
    { "_objc_readClassPair", h_readClassPair }, { "_objc_allocateClassPair", h_allocateClassPair }, { "_class_addIvar", h_class_addIvar },
    { "_objc_registerClassPair", h_noop_objc }, { "_object_getIndexedIvars", h_getIndexedIvars },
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

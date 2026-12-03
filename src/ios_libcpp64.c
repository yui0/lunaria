/*
 * Copyright © 2026 Yuichiro Nakada / Project Lunaria
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

/* Guest-callable libc++ and libc++abi entry points (Darwin ARM64). */
const void *shared_weak_count_get_deleter(const void *, const void *)
    __asm__("__ZNKSt3__119__shared_weak_count13__get_deleterERKSt9type_info");
const void *shared_weak_count_get_deleter(const void *self, const void *type)
{
    (void)self;
    (void)type;
    /* The base control block has no stored deleter. */
    return 0;
}

const char *exception_what(const void *) __asm__("__ZNKSt9exception4whatEv");
const char *exception_what(const void *self)
{
    (void)self;
    return "std::exception";
}

#include <stddef.h>
#include <stdint.h>
#include <stdatomic.h>

/* Small objects share a Darwin VM page. Larger objects own their mapping. */
enum { page_size = 16384, min_block = 16, classes = 10 };
struct slab {
    struct slab *next, **link;
    void *free;
    size_t extent, used, cursor, block;
};
static struct slab *available[classes];
static atomic_flag heap_lock = ATOMIC_FLAG_INIT;

static void *map_pages(size_t size)
{
    register uintptr_t addr __asm__("x0") = 0;
    register size_t length __asm__("x1") = size;
    register unsigned long prot __asm__("x2") = 3, flags __asm__("x3") = 0x1002;
    register long fd __asm__("x4") = -1, off __asm__("x5") = 0, call __asm__("x16") = 197;
    __asm__ volatile("svc #0x80\n\tcsel %0, xzr, %0, cs" : "+r"(addr)
        : "r"(length),"r"(prot),"r"(flags),"r"(fd),"r"(off),"r"(call) : "cc","memory");
    return (void *)addr;
}

static void unmap_pages(struct slab *page)
{
    register uintptr_t addr __asm__("x0") = (uintptr_t)page;
    register size_t size __asm__("x1") = page->extent;
    register long call __asm__("x16") = 73;
    __asm__ volatile("svc #0x80" : "+r"(addr) : "r"(size),"r"(call) : "cc","memory");
}

static void unlink_page(struct slab *p)
{
    *p->link = p->next;
    if (p->next) p->next->link = p->link;
    p->link = 0;
}

static void link_page(struct slab **head, struct slab *p)
{
    p->next = *head;
    if (*head) (*head)->link = &p->next;
    *head = p;
    p->link = head;
}

static void *allocate(size_t size)
{
    const size_t start = (sizeof(struct slab)+15u) & ~(size_t)15;
    size_t block = min_block;
    unsigned i = 0;
    while (block < size && i < classes) { block *= 2; i++; }
    if (i == classes) {
        if (size > SIZE_MAX-start-(page_size-1)) return 0;
        size_t extent = (size+start+page_size-1) & ~(size_t)(page_size-1);
        struct slab *p = map_pages(extent);
        if (!p) return 0;
        p->extent = extent;
        return (char *)p+start;
    }
    while (atomic_flag_test_and_set_explicit(&heap_lock,memory_order_acquire)) {}
    struct slab *p = available[i];
    if (!p) {
        p = map_pages(page_size);
        if (!p) {
            atomic_flag_clear_explicit(&heap_lock,memory_order_release);
            return 0;
        }
        p->extent = page_size;
        p->block = block;
        p->cursor = start;
        link_page(&available[i],p);
    }
    void *ptr = p->free;
    if (ptr) p->free = *(void **)ptr;
    else {
        ptr = (char *)p+p->cursor;
        p->cursor += block;
    }
    p->used++;
    if (!p->free && p->cursor+block > page_size) unlink_page(p);
    atomic_flag_clear_explicit(&heap_lock,memory_order_release);
    return ptr;
}

void *nothrow_new(size_t, const void *) __asm__("__ZnwmRKSt9nothrow_t");
void *nothrow_new(size_t size, const void *tag)
{
    (void)tag;
    return allocate(size);
}

const char nothrow_tag __asm__("__ZSt7nothrow") = 0;

void operator_delete(void *) __asm__("__ZdlPv");
void operator_delete(void *ptr)
{
    if (!ptr) return;
    struct slab *p = (struct slab *)((uintptr_t)ptr & ~(uintptr_t)(page_size-1));
    if (p->block) {
        while (atomic_flag_test_and_set_explicit(&heap_lock,memory_order_acquire)) {}
        if (!p->link) {
            unsigned i = 0;
            for (size_t block = min_block; block < p->block; block *= 2) i++;
            link_page(&available[i],p);
        }
        *(void **)ptr = p->free;
        p->free = ptr;
        int empty = --p->used == 0;
        if (empty) unlink_page(p);
        atomic_flag_clear_explicit(&heap_lock,memory_order_release);
        if (!empty) return;
    }
    unmap_pages(p);
}

struct message_header {
    size_t length, capacity;
    _Atomic int extra_owners;
};
struct message_exception {
    const void *vtable;
    const char *message;
};

static void release_message(struct message_exception *self)
{
    struct message_header *rep = (struct message_header *)self->message-1;
    if (atomic_fetch_sub_explicit(&rep->extra_owners,1,memory_order_acq_rel) == 0)
        operator_delete(rep);
}

#define MESSAGE_DESTRUCTOR(name, symbol) \
    void *name(struct message_exception *) __asm__(symbol); \
    void *name(struct message_exception *self) { release_message(self); return self; }

MESSAGE_DESTRUCTOR(length_error_d1,"__ZNSt12length_errorD1Ev")
MESSAGE_DESTRUCTOR(out_of_range_d1,"__ZNSt12out_of_rangeD1Ev")
MESSAGE_DESTRUCTOR(invalid_argument_d1,"__ZNSt16invalid_argumentD1Ev")

/* Apple ARM64 uses libc++'s alternate string layout. */
struct long_string {
    char *data;
    size_t size, capacity_and_tag;
};
void *string_d1(struct long_string *) __asm__("__ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEED1Ev");
void *string_d1(struct long_string *self)
{
    if (((const unsigned char *)self)[23] & 0x80) operator_delete(self->data);
    return self;
}

struct streambuf;
struct streambuf_vtable {
    void (*destroy[2])(struct streambuf *);
    void (*imbue)(struct streambuf *, const void *);
    struct streambuf *(*setbuf)(struct streambuf *, char *, long);
    void (*seekoff)(void), (*seekpos)(void);
    int (*sync)(struct streambuf *);
    long (*showmanyc)(struct streambuf *);
    long (*xsgetn)(struct streambuf *, char *, long);
    int (*underflow)(struct streambuf *), (*uflow)(struct streambuf *);
    int (*pbackfail)(struct streambuf *, int);
    long (*xsputn)(struct streambuf *, const char *, long);
    int (*overflow)(struct streambuf *, int);
};
struct streambuf {
    const struct streambuf_vtable *vtable;
    void *locale;
    char *get_base, *get_next, *get_end;
    char *put_base, *put_next, *put_end;
};
#define STREAMBUF(method) __asm__("__ZNSt3__115basic_streambufIcNS_11char_traitsIcEEE" method)

void buf_imbue(struct streambuf *,const void *) STREAMBUF("5imbueERKNS_6localeE");
void buf_imbue(struct streambuf *self,const void *locale)
{
    /* pubimbue replaces the stored locale after this virtual hook. */
    (void)self;
    (void)locale;
}

struct streambuf *buf_set(struct streambuf *,char *,long) STREAMBUF("6setbufEPcl");
struct streambuf *buf_set(struct streambuf *self,char *data,long size)
{
    (void)data;
    (void)size;
    return self;
}

int buf_sync(struct streambuf *) STREAMBUF("4syncEv");
int buf_sync(struct streambuf *self)
{
    (void)self;
    return 0;
}

long buf_available(struct streambuf *) STREAMBUF("9showmanycEv");
long buf_available(struct streambuf *self)
{
    (void)self;
    return 0;
}

int buf_uflow(struct streambuf *) STREAMBUF("5uflowEv");
int buf_uflow(struct streambuf *self)
{
    if (self->vtable->underflow(self) == -1) return -1;
    return (unsigned char)*self->get_next++;
}

long buf_read(struct streambuf *,char *,long) STREAMBUF("6xsgetnEPcl");
long buf_read(struct streambuf *self,char *dst,long count)
{
    long done = 0;
    while (done < count) {
        if (self->get_next == self->get_end) {
            int c = self->vtable->uflow(self);
            if (c == -1) break;
            dst[done++] = (char)c;
        } else {
            long n = self->get_end - self->get_next;
            if (n > count-done) n = count-done;
            for (long i = 0; i < n; i++) dst[done+i] = self->get_next[i];
            self->get_next += n;
            done += n;
        }
    }
    return done;
}

long buf_write(struct streambuf *,const char *,long) STREAMBUF("6xsputnEPKcl");
long buf_write(struct streambuf *self,const char *src,long count)
{
    long done = 0;
    while (done < count) {
        if (self->put_next == self->put_end) {
            if (self->vtable->overflow(self,(unsigned char)src[done]) == -1) break;
            done++;
        } else {
            long n = self->put_end - self->put_next;
            if (n > count-done) n = count-done;
            for (long i = 0; i < n; i++) self->put_next[i] = src[done+i];
            self->put_next += n;
            done += n;
        }
    }
    return done;
}

/* Both libc++ control blocks count owners beyond the first. */
struct shared_count;
struct shared_vtable {
    void (*destroy[2])(struct shared_count *);
    void (*last_owner)(struct shared_count *);
    const void *(*get_deleter)(const struct shared_count *,const void *);
    void (*last_weak_owner)(struct shared_count *);
};
struct shared_count {
    const struct shared_vtable *vtable;
    _Atomic long owners;
};
struct shared_weak_count {
    struct shared_count shared;
    _Atomic long weak_owners;
};

_Bool release_shared(struct shared_count *) __asm__("__ZNSt3__114__shared_count16__release_sharedEv");
_Bool release_shared(struct shared_count *self)
{
    if (atomic_fetch_sub_explicit(&self->owners,1,memory_order_acq_rel) != 0) return 0;
    self->vtable->last_owner(self);
    return 1;
}

void release_weak(struct shared_weak_count *) __asm__("__ZNSt3__119__shared_weak_count14__release_weakEv");
void release_weak(struct shared_weak_count *self)
{
    if (atomic_fetch_sub_explicit(&self->weak_owners,1,memory_order_acq_rel) == 0)
        self->shared.vtable->last_weak_owner(&self->shared);
}

void release_owner(struct shared_weak_count *) __asm__("__ZNSt3__119__shared_weak_count16__release_sharedEv");
void release_owner(struct shared_weak_count *self)
{
    if (release_shared(&self->shared)) release_weak(self);
}

struct locale {
    struct shared_count *impl;
};

void retain_shared(struct shared_count *) __asm__("__ZNSt3__114__shared_count12__add_sharedEv");
void retain_shared(struct shared_count *self)
{
    atomic_fetch_add_explicit(&self->owners,1,memory_order_relaxed);
}

struct locale *locale_copy(struct locale *, const struct locale *) __asm__("__ZNSt3__16localeC1ERKS0_");
struct locale *locale_copy(struct locale *self, const struct locale *other)
{
    self->impl = other->impl;
    retain_shared(self->impl);
    return self;
}

struct locale *locale_assign(struct locale *, const struct locale *) __asm__("__ZNSt3__16localeaSERKS0_");
struct locale *locale_assign(struct locale *self, const struct locale *other)
{
    struct shared_count *next = other->impl;
    retain_shared(next);
    release_shared(self->impl);
    self->impl = next;
    return self;
}

struct locale *locale_destroy(struct locale *) __asm__("__ZNSt3__16localeD1Ev");
struct locale *locale_destroy(struct locale *self)
{
    release_shared(self->impl);
    return self;
}

struct ios_base;
typedef void (*ios_callback)(int, struct ios_base *, int);
struct ios_base {
    const void *vtable;
    unsigned fmtflags;
    long precision, width;
    unsigned state, exceptions;
    void *buf;
    struct locale locale;
    ios_callback *callbacks;
    int *indices;
    size_t callback_count, callback_capacity;
    long *iwords;
    size_t iword_count, iword_capacity;
    void **pwords;
    size_t pword_count, pword_capacity;
};

void ios_callbacks(struct ios_base *,int) __asm__("__ZNSt3__18ios_base16__call_callbacksENS0_5eventE");
void ios_callbacks(struct ios_base *self, int event)
{
    for (size_t i = self->callback_count; i > 0; i--)
        self->callbacks[i-1](event,self,self->indices[i-1]);
}

/*
 * Copyright © 2026 Yuichiro Nakada / Project Lunaria
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

/*
 * Host Metal for the ARM64 iOS guest.
 *
 * This file is built for the guest (arm64-apple-ios, see the Makefile) and inserted by dyld through
 * DYLD_INSERT_LIBRARIES. It replaces the system's Metal device with one whose objects are
 * implemented here; work that needs the host (GPU, shader translation, presentation) is sent to
 * the host with the custom system call below. It uses only the Objective-C runtime's C API and
 * system calls, so it needs no SDK headers.
 */
#include <stdint.h>
#include <stddef.h>
#include "ios_metal.h"

typedef void *id;
typedef void *Class;
typedef void *SEL;
typedef void *IMP;
typedef signed char BOOL;

extern id objc_getClass(const char *);
extern id objc_getProtocol(const char *);
extern Class objc_allocateClassPair(Class, const char *, size_t);
extern void objc_registerClassPair(Class);
extern Class object_getClass(id);
extern BOOL class_addMethod(Class, SEL, IMP, const char *);
extern BOOL class_addProtocol(Class, id);
extern SEL sel_registerName(const char *);
extern const char *sel_getName(SEL);
extern id objc_msgSend(id, SEL, ...);
extern long write(int, const void *, unsigned long);
extern IMP class_replaceMethod(Class, SEL, IMP, const char *);

#define LOG_FD 2

static unsigned long length(const char *s)
{
    unsigned long n = 0;
    while (s[n]) n++;
    return n;
}

static void say(const char *a, const char *b)
{
    write(LOG_FD, "[metal-host] ", 13);
    write(LOG_FD, a, length(a));
    if (b) write(LOG_FD, b, length(b));
    write(LOG_FD, "\n", 1);
}


/* While the Metal surface is being built up, an unimplemented selector is reported once and answered
 * with zero (nil, NO, 0), so the app's sequence of calls can be followed past it. */
static id answer_zero(id self, SEL cmd)
{
    (void)self; (void)cmd;
    return 0;
}

static BOOL resolve_instance_method(id self, SEL cmd, SEL name)
{
    (void)cmd; (void)self;
    say("unimplemented ", sel_getName(name));
    class_addMethod(self, name, (IMP)answer_zero, "@16@0:8");
    return 1;
}

static id make_string(const char *text)
{
    typedef id (*string_fn)(id, SEL, const char *);
    return ((string_fn)objc_msgSend)(objc_getClass("NSString"), sel_registerName("stringWithUTF8String:"), text);
}

/* Objects. Each host class instance carries its state after the NSObject header. */
extern id class_createInstance(Class, size_t);
extern size_t class_getInstanceSize(Class);
extern void *calloc(size_t, size_t);
extern void *realloc(void *, size_t);
extern void free(void *);
extern unsigned long strlen(const char *);
extern void *memcpy(void *, const void *, unsigned long);
extern void *memset(void *, int, unsigned long);
extern void *_Block_copy(const void *);
extern void _Block_release(const void *);

static void *state(id object)
{
    return (char *)object + class_getInstanceSize(object_getClass(object));
}

static Class define_class(const char *name, const char *protocol)
{
    Class cls = objc_allocateClassPair(objc_getClass("NSObject"), name, 0);
    if (!cls) return objc_getClass(name);
    class_addMethod(object_getClass(cls), sel_registerName("resolveInstanceMethod:"),
                    (IMP)resolve_instance_method, "B24@0:8:16");
    if (protocol) class_addProtocol(cls, objc_getProtocol(protocol));
    return cls;
}

static id make_object(Class cls, size_t bytes)
{
    typedef id (*init_fn)(id, SEL);
    id object = class_createInstance(cls, bytes);
    return ((init_fn)objc_msgSend)(object, sel_registerName("init"));
}

#define METHOD(cls, name, fn, types) class_addMethod((cls), sel_registerName(name), (IMP)(fn), (types))
#define SEL_(name) sel_registerName(name)

/* A block is a structure whose invoke function sits after the isa, flags and a reserved word. */
struct block { void *isa; int flags, reserved; void (*invoke)(void *, ...); };

/* Reading the application's descriptors: plain Objective-C messages. */
static unsigned long ask_ulong(id object, const char *selector)
{
    typedef unsigned long (*fn)(id, SEL);
    return ((fn)objc_msgSend)(object, sel_registerName(selector));
}

static id ask_id(id object, const char *selector)
{
    typedef id (*fn)(id, SEL);
    return ((fn)objc_msgSend)(object, sel_registerName(selector));
}

static id ask_at(id object, const char *selector, unsigned long index)
{
    typedef id (*fn)(id, SEL, unsigned long);
    return ((fn)objc_msgSend)(object, sel_registerName(selector), index);
}

static float ask_float(id object, const char *selector)
{
    typedef float (*fn)(id, SEL);
    return ((fn)objc_msgSend)(object, sel_registerName(selector));
}

static double ask_double(id object, const char *selector)
{
    typedef double (*fn)(id, SEL);
    return ((fn)objc_msgSend)(object, sel_registerName(selector));
}

static id retain(id object)
{
    return object ? ask_id(object, "retain") : 0;
}

static void answer_void(id self, SEL cmd) { (void)self; (void)cmd; }
static unsigned long answer_one(id self, SEL cmd) { (void)self; (void)cmd; return 1; }

/* The host. One system call carries every request; the argument block is read in place. */
static long host(unsigned long op, void *args)
{
    register long x0 __asm__("x0") = (long)op;
    register void *x1 __asm__("x1") = args;
    register long x16 __asm__("x16") = IOS_METAL_SYSCALL;
    __asm__ volatile("svc #0x80" : "+r"(x0) : "r"(x1), "r"(x16) : "memory", "cc");
    return x0;
}

static unsigned long next_id = 1;
static unsigned long new_id(void) { return __atomic_fetch_add(&next_id, 1, __ATOMIC_RELAXED); }

static id retain_name(id name) { return retain(name); }

/* The object a descriptor's resource carries: its host identifier is the first word of its state. */
static unsigned long resource_id(id object)
{
    return object ? *(unsigned long *)state(object) : 0;
}

/* Every host-backed object has a release hook: [super dealloc] after the host forgets the resource. */
struct objc_super { id receiver; Class super_class; };
extern id objc_msgSendSuper(struct objc_super *, SEL, ...);
extern Class class_getSuperclass(Class);

static void release_resource(unsigned long kind, unsigned long id_)
{
    unsigned long args[2] = {kind, id_};
    host(MTL_RELEASE, args);
}

#define DEFINE_RELEASE(name, kind) \
    static void name##_dealloc(id self, SEL cmd) \
    { \
        (void)cmd; \
        release_resource(kind, resource_id(self)); \
        struct objc_super sup = {self, class_getSuperclass(object_getClass(self))}; \
        objc_msgSendSuper(&sup, sel_registerName("dealloc")); \
    }

/* MTLBuffer: shared CPU/GPU memory. */
struct buffer { unsigned long id; void *contents; unsigned long length; };
static Class buffer_class;

static void *buffer_contents(id self, SEL cmd) { (void)cmd; return ((struct buffer *)state(self))->contents; }
static unsigned long buffer_length(id self, SEL cmd) { (void)cmd; return ((struct buffer *)state(self))->length; }
static unsigned long answer_zero_ulong(id self, SEL cmd) { (void)self; (void)cmd; return 0; }

static void buffer_dealloc(id self, SEL cmd)
{
    (void)cmd;
    free(((struct buffer *)state(self))->contents);
    struct objc_super sup = {self, class_getSuperclass(object_getClass(self))};
    objc_msgSendSuper(&sup, sel_registerName("dealloc"));
}

static id buffer_new_texture(id self, SEL cmd, id descriptor, unsigned long offset, unsigned long row);

static id new_buffer(unsigned long length, const void *bytes)
{
    if (!buffer_class) {
        buffer_class = define_class("LunaMTLBuffer", "MTLBuffer");
        METHOD(buffer_class, "contents", buffer_contents, "^v16@0:8");
        METHOD(buffer_class, "length", buffer_length, "Q16@0:8");
        METHOD(buffer_class, "didModifyRange:", answer_void, "v32@0:8{_NSRange=QQ}16");
        METHOD(buffer_class, "setLabel:", answer_void, "v24@0:8@16");
        METHOD(buffer_class, "setPurgeableState:", answer_one, "Q24@0:8Q16");
        METHOD(buffer_class, "heap", answer_zero, "@16@0:8"); /* Device-allocated resource. */
        METHOD(buffer_class, "storageMode", answer_zero_ulong, "Q16@0:8");
        METHOD(buffer_class, "cpuCacheMode", answer_zero_ulong, "Q16@0:8");
        METHOD(buffer_class, "newTextureWithDescriptor:offset:bytesPerRow:", buffer_new_texture, "@40@0:8@16Q24Q32");
        METHOD(buffer_class, "dealloc", buffer_dealloc, "v16@0:8");
        objc_registerClassPair(buffer_class);
    }
    id object = make_object(buffer_class, sizeof(struct buffer));
    struct buffer *b = state(object);
    b->id = new_id();
    b->length = length;
    /* Page-sized alignment: vertex and index data may be read at any offset by the GPU. */
    b->contents = calloc(1, length ? length + 16 : 16);
    if (bytes && b->contents) memcpy(b->contents, bytes, length);
    return object;
}

static id device_new_buffer(id self, SEL cmd, unsigned long length, unsigned long options)
{
    (void)self; (void)cmd; (void)options;
    return new_buffer(length, 0);
}

static id device_new_buffer_with_bytes(id self, SEL cmd, const void *bytes, unsigned long length, unsigned long options)
{
    (void)self; (void)cmd; (void)options;
    return new_buffer(length, bytes);
}

/* MTLTexture: its description; the pixels live in the host. */
struct texture {
    unsigned long id;
    unsigned long type, format, width, height, depth, mipmaps, samples, array, usage, storage;
};
static Class texture_class;

#define TEXTURE_GETTER(name, field) \
    static unsigned long texture_##name(id self, SEL cmd) { (void)cmd; return ((struct texture *)state(self))->field; }
TEXTURE_GETTER(type, type)
TEXTURE_GETTER(format, format)
TEXTURE_GETTER(width, width)
TEXTURE_GETTER(height, height)
TEXTURE_GETTER(depth, depth)
TEXTURE_GETTER(mipmaps, mipmaps)
TEXTURE_GETTER(samples, samples)
TEXTURE_GETTER(array, array)
TEXTURE_GETTER(usage, usage)
TEXTURE_GETTER(storage, storage)
DEFINE_RELEASE(texture, MTL_KIND_TEXTURE)

struct origin { unsigned long x, y, z; };
struct size { unsigned long width, height, depth; };
struct region { struct origin origin; struct size size; };

static void texture_replace(id self, SEL cmd, struct region region, unsigned long level, unsigned long slice,
                            const void *bytes, unsigned long row, unsigned long image)
{
    (void)cmd;
    unsigned long args[12] = {resource_id(self), level, slice, region.origin.x, region.origin.y, region.origin.z,
                              region.size.width, region.size.height, region.size.depth, row, image,
                              (unsigned long)bytes};
    host(MTL_TEXTURE_UPLOAD, args);
}

static void texture_replace_level(id self, SEL cmd, struct region region, unsigned long level,
                                  const void *bytes, unsigned long row)
{
    texture_replace(self, cmd, region, level, 0, bytes, row, 0);
}

static void texture_get_bytes(id self, SEL cmd, void *bytes, unsigned long row, unsigned long image,
                              struct region region, unsigned long level, unsigned long slice)
{
    (void)cmd;
    unsigned long args[12] = {resource_id(self), level, slice, region.origin.x, region.origin.y, region.origin.z,
                              region.size.width, region.size.height, region.size.depth, row, image,
                              (unsigned long)bytes};
    host(MTL_TEXTURE_READ, args);
}

static void texture_get_bytes_level(id self, SEL cmd, void *bytes, unsigned long row, struct region region,
                                    unsigned long level)
{
    texture_get_bytes(self, cmd, bytes, row, 0, region, level, 0);
}

static id texture_view(id self, SEL cmd, ...)
{
    (void)cmd;
    return retain(self); /* a view over the same pixels */
}

static Class texture_class_define(void)
{
    if (!texture_class) {
        texture_class = define_class("LunaMTLTexture", "MTLTexture");
        METHOD(texture_class, "textureType", texture_type, "Q16@0:8");
        METHOD(texture_class, "pixelFormat", texture_format, "Q16@0:8");
        METHOD(texture_class, "width", texture_width, "Q16@0:8");
        METHOD(texture_class, "height", texture_height, "Q16@0:8");
        METHOD(texture_class, "depth", texture_depth, "Q16@0:8");
        METHOD(texture_class, "mipmapLevelCount", texture_mipmaps, "Q16@0:8");
        METHOD(texture_class, "sampleCount", texture_samples, "Q16@0:8");
        METHOD(texture_class, "arrayLength", texture_array, "Q16@0:8");
        METHOD(texture_class, "usage", texture_usage, "Q16@0:8");
        METHOD(texture_class, "heap", answer_zero, "@16@0:8"); /* Device-allocated resource. */
        METHOD(texture_class, "storageMode", texture_storage, "Q16@0:8");
        METHOD(texture_class, "setLabel:", answer_void, "v24@0:8@16");
        METHOD(texture_class, "setPurgeableState:", answer_one, "Q24@0:8Q16");
        METHOD(texture_class, "replaceRegion:mipmapLevel:slice:withBytes:bytesPerRow:bytesPerImage:", texture_replace, "v@:");
        METHOD(texture_class, "replaceRegion:mipmapLevel:withBytes:bytesPerRow:", texture_replace_level, "v@:");
        METHOD(texture_class, "getBytes:bytesPerRow:bytesPerImage:fromRegion:mipmapLevel:slice:", texture_get_bytes, "v@:");
        METHOD(texture_class, "getBytes:bytesPerRow:fromRegion:mipmapLevel:", texture_get_bytes_level, "v@:");
        METHOD(texture_class, "newTextureViewWithPixelFormat:", texture_view, "@@:");
        METHOD(texture_class, "newTextureViewWithPixelFormat:textureType:levels:slices:", texture_view, "@@:");
        METHOD(texture_class, "dealloc", texture_dealloc, "v16@0:8");
        objc_registerClassPair(texture_class);
    }
    return texture_class;
}

static id make_texture(unsigned long type, unsigned long format, unsigned long width, unsigned long height,
                       unsigned long depth, unsigned long mipmaps, unsigned long samples, unsigned long array,
                       unsigned long usage, unsigned long storage)
{
    id object = make_object(texture_class_define(), sizeof(struct texture));
    struct texture *t = state(object);
    t->id = new_id();
    t->type = type; t->format = format; t->width = width; t->height = height; t->depth = depth ? depth : 1;
    t->mipmaps = mipmaps ? mipmaps : 1; t->samples = samples ? samples : 1; t->array = array ? array : 1;
    t->usage = usage; t->storage = storage;
    unsigned long args[10] = {t->id, type, format, width, height, t->depth, t->mipmaps, t->samples, t->array, usage};
    host(MTL_TEXTURE_CREATE, args);
    return object;
}

static id device_new_texture(id self, SEL cmd, id descriptor)
{
    (void)self; (void)cmd;
    return make_texture(ask_ulong(descriptor, "textureType"), ask_ulong(descriptor, "pixelFormat"),
                        ask_ulong(descriptor, "width"), ask_ulong(descriptor, "height"),
                        ask_ulong(descriptor, "depth"), ask_ulong(descriptor, "mipmapLevelCount"),
                        ask_ulong(descriptor, "sampleCount"), ask_ulong(descriptor, "arrayLength"),
                        ask_ulong(descriptor, "usage"), ask_ulong(descriptor, "storageMode"));
}

/* A CAMetalLayer drawable's texture: the surface is owned by the host presentation path. */
static id device_new_texture_iosurface(id self, SEL cmd, id descriptor, void *surface, unsigned long plane)
{
    (void)surface; (void)plane;
    return device_new_texture(self, cmd, descriptor);
}

/* A texture whose pixels are the buffer's contents. */
static id buffer_new_texture(id self, SEL cmd, id descriptor, unsigned long offset, unsigned long row)
{
    (void)self; (void)cmd; (void)offset; (void)row;
    return device_new_texture(0, 0, descriptor);
}

/* MTLSamplerState. */
struct sampler { unsigned long id; };
static Class sampler_class;
DEFINE_RELEASE(sampler, MTL_KIND_SAMPLER)

static id device_new_sampler(id self, SEL cmd, id descriptor)
{
    (void)self; (void)cmd;
    if (!sampler_class) {
        sampler_class = define_class("LunaMTLSamplerState", "MTLSamplerState");
        METHOD(sampler_class, "setLabel:", answer_void, "v24@0:8@16");
        METHOD(sampler_class, "dealloc", sampler_dealloc, "v16@0:8");
        objc_registerClassPair(sampler_class);
    }
    id object = make_object(sampler_class, sizeof(struct sampler));
    struct sampler *s = state(object);
    s->id = new_id();
    struct ios_metal_sampler d = {
        ask_ulong(descriptor, "minFilter"), ask_ulong(descriptor, "magFilter"), ask_ulong(descriptor, "mipFilter"),
        ask_ulong(descriptor, "sAddressMode"), ask_ulong(descriptor, "tAddressMode"), ask_ulong(descriptor, "rAddressMode"),
        ask_ulong(descriptor, "maxAnisotropy"), ask_ulong(descriptor, "compareFunction"),
        ask_float(descriptor, "lodMinClamp"), ask_float(descriptor, "lodMaxClamp"), 0};
    unsigned long args[2] = {s->id, (unsigned long)&d};
    host(MTL_SAMPLER_CREATE, args);
    return object;
}

/* MTLLibrary and MTLFunction: the host keeps the MSL source; pipelines compile it. */
struct library { unsigned long id; id entries; };
struct function { unsigned long library; id library_object; id name; unsigned long type; struct ios_metal_air air; };
static Class library_class, function_class;
static void library_dealloc(id self, SEL cmd)
{
    (void)cmd;
    ask_id(((struct library *)state(self))->entries, "release");
    release_resource(MTL_KIND_LIBRARY, resource_id(self));
    struct objc_super sup = {self, class_getSuperclass(object_getClass(self))};
    objc_msgSendSuper(&sup, sel_registerName("dealloc"));
}

static id library_names(id self, SEL cmd)
{
    (void)cmd;
    return ask_id(((struct library *)state(self))->entries, "allKeys");
}

static unsigned long function_type(id self, SEL cmd)
{
    (void)cmd;
    return ((struct function *)state(self))->type;
}

static id function_name(id self, SEL cmd) { (void)cmd; return ((struct function *)state(self))->name; }

/* A function keeps its library alive: pipelines are built from the library's source later. */
static void function_dealloc(id self, SEL cmd)
{
    (void)cmd;
    struct function *f = state(self);
    ask_id(f->library_object, "release");
    ask_id(f->name, "release");
    struct objc_super sup = {self, class_getSuperclass(object_getClass(self))};
    objc_msgSendSuper(&sup, sel_registerName("dealloc"));
}

/* Darwin ARM64 passes variadic arguments on the stack. Message sends must use
 * the method's fixed signature so its arguments occupy the expected registers. */
typedef id (*metal_object_arg)(id, SEL, id);
typedef id (*metal_object_pair)(id, SEL, id, id);
typedef id (*metal_data_arg)(id, SEL, const void *, unsigned long);
struct metal_function_info { struct ios_metal_air air; unsigned long type; };
typedef void (*metal_set_pair)(id, SEL, id, id);

static id library_new_function(id self, SEL cmd, id name)
{
    (void)cmd;
    id entries = ((struct library *)state(self))->entries;
    id stage = entries ? ((metal_object_arg)objc_msgSend)(entries, SEL_("objectForKey:"), name) : 0;
    if (entries && !stage) return 0;
    if (!function_class) {
        function_class = define_class("LunaMTLFunction", "MTLFunction");
        METHOD(function_class, "functionType", function_type, "Q16@0:8");
        METHOD(function_class, "name", function_name, "@16@0:8");
        METHOD(function_class, "setLabel:", answer_void, "v24@0:8@16");
        METHOD(function_class, "dealloc", function_dealloc, "v16@0:8");
        objc_registerClassPair(function_class);
    }
    id object = make_object(function_class, sizeof(struct function));
    struct function *f = state(object);
    if (stage) {
        struct metal_function_info info;
        memcpy(&info, ask_id(stage, "bytes"), sizeof info);
        f->type = info.type;
        f->air = info.air;
    }
    f->library = resource_id(self);
    f->library_object = retain(self);
    f->name = retain_name(name);
    return object;
}

static id make_library(const void *bytes, size_t size, id entries)
{
    if (!bytes || !size) return 0;
    if (!library_class) {
        library_class = define_class("LunaMTLLibrary", "MTLLibrary");
        METHOD(library_class, "functionNames", library_names, "@16@0:8");
        METHOD(library_class, "newFunctionWithName:", library_new_function, "@24@0:8@16");
        METHOD(library_class, "setLabel:", answer_void, "v24@0:8@16");
        METHOD(library_class, "dealloc", library_dealloc, "v16@0:8");
        objc_registerClassPair(library_class);
    }
    id object = make_object(library_class, sizeof(struct library));
    struct library *l = state(object);
    l->id = new_id();
    l->entries = retain(entries);
    unsigned long args[3] = {l->id, (unsigned long)bytes, size};
    if (host(MTL_LIBRARY_CREATE, args)) {
        ask_id(object, "release");
        return 0;
    }
    return object;
}

static id device_new_library_with_source(id self, SEL cmd, id source, id options, id *error)
{
    (void)self; (void)cmd; (void)options;
    if (error) *error = 0;
    const char *text = ask_id(source, "UTF8String");
    return make_library(text, text ? strlen(text) : 0, 0);
}

extern int memcmp(const void *, const void *, size_t);

struct ios_metal_entry { const char *name; unsigned type; struct ios_metal_air air; };

static uint64_t ios_metal_le(const uint8_t *p, unsigned n)
{
    uint64_t v = 0;
    for (unsigned i = 0; i < n; i++) v |= (uint64_t)p[i] << (i * 8);
    return v;
}

static int ios_metal_entry_read(const uint8_t **cursor, const uint8_t *end,
                                       const uint8_t *bytes, size_t size, struct ios_metal_entry *out)
{
    const uint8_t *p = *cursor;
    if (size < 88 || end - p < 8) return -1;
    uint64_t base = ios_metal_le(bytes + 72, 8), section_size = ios_metal_le(bytes + 80, 8);
    if (base > size || section_size > size - base) return -1;
    uint32_t span = (uint32_t)ios_metal_le(p, 4);
    if (span < 8 || span > (size_t)(end - p)) return -1;
    const uint8_t *last = p + span - 4;
    if (memcmp(last, "ENDT", 4)) return -1;
    uint64_t offset = UINT64_MAX, module_size = 0;
    out->name = NULL;
    out->type = 0;
    for (p += 4; p < last;) {
        if (last - p < 6) return -1;
        size_t n = ios_metal_le(p + 4, 2);
        const uint8_t *value = p + 6;
        if (n > (size_t)(last - value)) return -1;
        if (!memcmp(p, "NAME", 4) && n && !value[n-1]) out->name = (const char *)value;
        if (!memcmp(p, "TYPE", 4) && n == 1) out->type = value[0] + 1u;
        if (!memcmp(p, "OFFT", 4) && n == 24) offset = ios_metal_le(value + 16, 8);
        if (!memcmp(p, "MDSZ", 4) && n == 8) module_size = ios_metal_le(value, 8);
        p = value + n;
    }
    if (!out->name || !out->type || offset > section_size || module_size < 20 ||
        module_size > section_size - offset) return -1;
    const uint8_t *wrapper = bytes + base + offset;
    if (ios_metal_le(wrapper, 4) != 0x0b17c0de) return -1;
    uint32_t start = (uint32_t)ios_metal_le(wrapper + 8, 4), length = (uint32_t)ios_metal_le(wrapper + 12, 4);
    if (start < 20 || start > module_size || length < 4 || length > module_size - start ||
        ios_metal_le(wrapper + start, 4) != 0xdec04342) return -1;
    out->air.offset = base + offset + start;
    out->air.size = length;
    *cursor = last + 4;
    return 0;
}

static id device_new_default_library(id self, SEL cmd)
{
    (void)self; (void)cmd;
    id bundle = ask_id(objc_getClass("NSBundle"), "mainBundle");
    id path = ((metal_object_pair)objc_msgSend)(bundle, SEL_("pathForResource:ofType:"), make_string("default"), make_string("metallib"));
    if (!path) return 0;
    id data = ((metal_object_arg)objc_msgSend)(objc_getClass("NSData"), SEL_("dataWithContentsOfFile:"), path);
    size_t size = ask_ulong(data, "length");
    const uint8_t *bytes = ask_id(data, "bytes");
    if (size < 88 || memcmp(bytes, "MTLB", 4)) return 0;
    uint64_t offset, length;
    memcpy(&offset, bytes + 24, 8);
    memcpy(&length, bytes + 32, 8);
    if (offset > size - 4 || length > size - offset - 4) return 0;
    const uint8_t *p = bytes + offset;
    uint32_t count;
    memcpy(&count, p, 4);
    p += 4;
    const uint8_t *end = p + length;
    id entries = ask_id(objc_getClass("NSMutableDictionary"), "dictionary");
    for (uint32_t i = 0; i < count; i++) {
        struct ios_metal_entry entry;
        if (ios_metal_entry_read(&p, end, bytes, size, &entry)) return 0;
        struct metal_function_info info = {entry.air, entry.type};
        id record = ((metal_data_arg)objc_msgSend)(objc_getClass("NSData"), SEL_("dataWithBytes:length:"), &info, sizeof info);
        id name = make_string(entry.name);
        if (!name || !record) return 0;
        ((metal_set_pair)objc_msgSend)(entries, SEL_("setObject:forKey:"), record, name);
    }
    return make_library(bytes, size, entries);
}

/* MTLRenderPipelineState and MTLDepthStencilState. */
struct pipeline { unsigned long id; };
static Class pipeline_class, depthstencil_class;
DEFINE_RELEASE(pipeline, MTL_KIND_PIPELINE)
DEFINE_RELEASE(depthstencil, MTL_KIND_DEPTHSTENCIL)

static void copy_function(id function, unsigned long *library, char *name, struct ios_metal_air *air)
{
    if (!function) { *library = 0; name[0] = 0; return; }
    struct function *f = state(function);
    typedef const char *(*utf8_fn)(id, SEL);
    const char *text = ((utf8_fn)objc_msgSend)(f->name, sel_registerName("UTF8String"));
    unsigned long n = text ? strlen(text) : 0;
    if (n > 63) n = 63;
    *library = f->library;
    *air = f->air;
    memcpy(name, text, n);
    name[n] = 0;
}

static id device_new_pipeline(id self, SEL cmd, id descriptor, ...)
{
    (void)self; (void)cmd;
    if (!pipeline_class) {
        pipeline_class = define_class("LunaMTLRenderPipelineState", "MTLRenderPipelineState");
        METHOD(pipeline_class, "setLabel:", answer_void, "v24@0:8@16");
        METHOD(pipeline_class, "dealloc", pipeline_dealloc, "v16@0:8");
        objc_registerClassPair(pipeline_class);
    }
    struct ios_metal_pipeline *p = calloc(1, sizeof *p);
    if (!p) return 0;
    unsigned long vertex_library, fragment_library;
    copy_function(ask_id(descriptor, "vertexFunction"), &vertex_library, p->vertex_name, &p->vertex_air);
    copy_function(ask_id(descriptor, "fragmentFunction"), &fragment_library, p->fragment_name, &p->fragment_air);
    p->vertex_library = vertex_library;
    p->fragment_library = fragment_library;
    id colors = ask_id(descriptor, "colorAttachments");
    for (unsigned long i = 0; i < 8; i++) {
        id c = ask_at(colors, "objectAtIndexedSubscript:", i);
        struct ios_metal_attachment_blend *b = &p->color[i];
        b->format = ask_ulong(c, "pixelFormat");
        b->blending = ask_ulong(c, "isBlendingEnabled") & 1;
        b->rgb_op = ask_ulong(c, "rgbBlendOperation");
        b->alpha_op = ask_ulong(c, "alphaBlendOperation");
        b->src_rgb = ask_ulong(c, "sourceRGBBlendFactor");
        b->src_alpha = ask_ulong(c, "sourceAlphaBlendFactor");
        b->dst_rgb = ask_ulong(c, "destinationRGBBlendFactor");
        b->dst_alpha = ask_ulong(c, "destinationAlphaBlendFactor");
        b->write_mask = ask_ulong(c, "writeMask");
    }
    p->depth_format = ask_ulong(descriptor, "depthAttachmentPixelFormat");
    p->stencil_format = ask_ulong(descriptor, "stencilAttachmentPixelFormat");
    p->sample_count = ask_ulong(descriptor, "sampleCount");
    p->rasterization = ask_ulong(descriptor, "isRasterizationEnabled") & 1;
    id vd = ask_id(descriptor, "vertexDescriptor");
    if (vd) {
        id attributes = ask_id(vd, "attributes"), layouts = ask_id(vd, "layouts");
        for (unsigned long i = 0; i < 31; i++) {
            id a = ask_at(attributes, "objectAtIndexedSubscript:", i);
            p->attribute[i].format = ask_ulong(a, "format");
            p->attribute[i].offset = ask_ulong(a, "offset");
            p->attribute[i].buffer = ask_ulong(a, "bufferIndex");
            id l = ask_at(layouts, "objectAtIndexedSubscript:", i);
            p->layout[i].stride = ask_ulong(l, "stride");
            p->layout[i].step_function = ask_ulong(l, "stepFunction");
            p->layout[i].step_rate = ask_ulong(l, "stepRate");
        }
    }
    unsigned long id_ = new_id();
    unsigned long args[2] = {id_, (unsigned long)p};
    long failed = host(MTL_PIPELINE_CREATE, args);
    free(p);
    if (failed) return 0;
    id object = make_object(pipeline_class, sizeof(struct pipeline));
    ((struct pipeline *)state(object))->id = id_;
    return object;
}

static void copy_stencil(id stencil, struct ios_metal_stencil *out)
{
    if (!stencil) return;
    out->compare = ask_ulong(stencil, "stencilCompareFunction");
    out->fail = ask_ulong(stencil, "stencilFailureOperation");
    out->depth_fail = ask_ulong(stencil, "depthFailureOperation");
    out->depth_pass = ask_ulong(stencil, "depthStencilPassOperation");
    out->read_mask = ask_ulong(stencil, "readMask");
    out->write_mask = ask_ulong(stencil, "writeMask");
}

static id device_new_depthstencil(id self, SEL cmd, id descriptor)
{
    (void)self; (void)cmd;
    if (!depthstencil_class) {
        depthstencil_class = define_class("LunaMTLDepthStencilState", "MTLDepthStencilState");
        METHOD(depthstencil_class, "setLabel:", answer_void, "v24@0:8@16");
        METHOD(depthstencil_class, "dealloc", depthstencil_dealloc, "v16@0:8");
        objc_registerClassPair(depthstencil_class);
    }
    struct ios_metal_depthstencil d;
    memset(&d, 0, sizeof d);
    d.depth_compare = ask_ulong(descriptor, "depthCompareFunction");
    d.depth_write = ask_ulong(descriptor, "isDepthWriteEnabled") & 1;
    copy_stencil(ask_id(descriptor, "frontFaceStencil"), &d.front);
    copy_stencil(ask_id(descriptor, "backFaceStencil"), &d.back);
    d.stencil_enabled = d.front.compare != 7 || d.back.compare != 7 || d.front.fail || d.back.fail ||
                        d.front.depth_fail || d.back.depth_fail || d.front.depth_pass || d.back.depth_pass;
    id object = make_object(depthstencil_class, sizeof(struct pipeline));
    struct pipeline *p = state(object);
    p->id = new_id();
    unsigned long args[2] = {p->id, (unsigned long)&d};
    host(MTL_DEPTHSTENCIL_CREATE, args);
    return object;
}

/* Command streams. Encoders append words; commit hands the stream to the host. */
struct stream { unsigned long *words; unsigned long count, capacity; };

static unsigned long *stream_reserve(struct stream *s, unsigned long n)
{
    if (s->count + n > s->capacity) {
        unsigned long capacity = s->capacity ? s->capacity * 2 : 1024;
        while (capacity < s->count + n) capacity *= 2;
        unsigned long *words = realloc(s->words, capacity * sizeof *words);
        if (!words) return 0;
        s->words = words;
        s->capacity = capacity;
    }
    unsigned long *out = s->words + s->count;
    s->count += n;
    return out;
}

static void emit(struct stream *s, unsigned long op, unsigned long n, const unsigned long *args)
{
    unsigned long *out = stream_reserve(s, n + 1);
    if (!out) return;
    out[0] = op;
    for (unsigned long i = 0; i < n; i++) out[i+1] = args[i];
}

#define EMIT(s, op, ...) do { unsigned long a_[] = {__VA_ARGS__}; emit((s), (op), sizeof a_ / sizeof *a_, a_); } while (0)

static unsigned long double_bits(double v)
{
    union { double d; unsigned long u; } c = {v};
    return c.u;
}

/* MTLCommandBuffer and MTLCommandQueue. */
struct command_buffer {
    struct stream stream;
    id drawable;
    id *completed, *scheduled;
    unsigned long completed_count, scheduled_count, status;
};
static Class command_buffer_class, queue_class, render_class, blit_class;

static void handlers_add(id **list, unsigned long *count, struct block *handler)
{
    id *grown = realloc(*list, (*count + 1) * sizeof *grown);
    if (!grown) return;
    *list = grown;
    grown[(*count)++] = (id)_Block_copy(handler);
}

static void command_buffer_add_completed(id self, SEL cmd, struct block *handler)
{
    (void)cmd;
    struct command_buffer *c = state(self);
    handlers_add(&c->completed, &c->completed_count, handler);
}

static void command_buffer_add_scheduled(id self, SEL cmd, struct block *handler)
{
    (void)cmd;
    struct command_buffer *c = state(self);
    handlers_add(&c->scheduled, &c->scheduled_count, handler);
}

static void run_handlers(id self, id *list, unsigned long count)
{
    for (unsigned long i = 0; i < count; i++) {
        struct block *h = (struct block *)list[i];
        if (h && h->invoke) h->invoke(h, self);
        _Block_release(h);
    }
}

static void command_buffer_present(id self, SEL cmd, id drawable)
{
    (void)cmd;
    struct command_buffer *c = state(self);
    if (c->drawable) ask_id(c->drawable, "release");
    c->drawable = retain(drawable);
}

static void command_buffer_present_at(id self, SEL cmd, id drawable, double when)
{
    (void)when;
    command_buffer_present(self, cmd, drawable);
}

static void command_buffer_commit(id self, SEL cmd)
{
    (void)cmd;
    struct command_buffer *c = state(self);
    unsigned long present = 0;
    if (c->drawable) {
        id texture = ask_id(c->drawable, "texture");
        present = resource_id(texture);
    }
    unsigned long args[3] = {(unsigned long)c->stream.words, c->stream.count, present};
    host(MTL_SUBMIT, args);
    c->status = 4; /* completed */
    run_handlers(self, c->scheduled, c->scheduled_count);
    run_handlers(self, c->completed, c->completed_count);
    free(c->scheduled); free(c->completed);
    c->scheduled = c->completed = 0;
    c->scheduled_count = c->completed_count = 0;
    free(c->stream.words);
    c->stream.words = 0;
    c->stream.count = c->stream.capacity = 0;
    if (c->drawable) { ask_id(c->drawable, "release"); c->drawable = 0; }
}

static unsigned long command_buffer_status(id self, SEL cmd)
{
    (void)cmd;
    return ((struct command_buffer *)state(self))->status;
}

static void command_buffer_dealloc(id self, SEL cmd)
{
    (void)cmd;
    struct command_buffer *c = state(self);
    free(c->stream.words);
    if (c->drawable) ask_id(c->drawable, "release");
    struct objc_super sup = {self, class_getSuperclass(object_getClass(self))};
    objc_msgSendSuper(&sup, sel_registerName("dealloc"));
}

/* The render encoder: a thin recorder over the command buffer's stream. */
struct encoder { struct stream *stream; id command_buffer; };

static struct stream *encoder_stream(id self) { return ((struct encoder *)state(self))->stream; }

static void render_set_pipeline(id self, SEL cmd, id p) { (void)cmd; EMIT(encoder_stream(self), MC_PIPELINE, resource_id(p)); }
static void render_set_depthstencil(id self, SEL cmd, id d) { (void)cmd; EMIT(encoder_stream(self), MC_DEPTHSTENCIL, resource_id(d)); }

static void set_buffer(id self, unsigned long stage, id buffer, unsigned long offset, unsigned long index)
{
    struct buffer *b = buffer ? state(buffer) : 0;
    EMIT(encoder_stream(self), MC_BUFFER, stage, index, b ? (unsigned long)b->contents : 0, offset, b ? b->length : 0);
}

static void render_set_vertex_buffer(id self, SEL cmd, id buffer, unsigned long offset, unsigned long index)
{ (void)cmd; set_buffer(self, 0, buffer, offset, index); }
static void render_set_fragment_buffer(id self, SEL cmd, id buffer, unsigned long offset, unsigned long index)
{ (void)cmd; set_buffer(self, 1, buffer, offset, index); }

static void set_buffer_offset(id self, unsigned long stage, unsigned long offset, unsigned long index)
{
    EMIT(encoder_stream(self), MC_BUFFER_OFFSET, stage, index, offset);
}
static void render_set_vertex_offset(id self, SEL cmd, unsigned long offset, unsigned long index)
{ (void)cmd; set_buffer_offset(self, 0, offset, index); }
static void render_set_fragment_offset(id self, SEL cmd, unsigned long offset, unsigned long index)
{ (void)cmd; set_buffer_offset(self, 1, offset, index); }

struct nsrange { unsigned long location, length; };

static void render_set_vertex_buffers(id self, SEL cmd, id const *buffers, const unsigned long *offsets, struct nsrange r)
{
    (void)cmd;
    for (unsigned long i = 0; i < r.length; i++) set_buffer(self, 0, buffers[i], offsets[i], r.location + i);
}
static void render_set_fragment_buffers(id self, SEL cmd, id const *buffers, const unsigned long *offsets, struct nsrange r)
{
    (void)cmd;
    for (unsigned long i = 0; i < r.length; i++) set_buffer(self, 1, buffers[i], offsets[i], r.location + i);
}
static void render_set_fragment_textures(id self, SEL cmd, id const *textures, struct nsrange r)
{
    (void)cmd;
    for (unsigned long i = 0; i < r.length; i++) EMIT(encoder_stream(self), MC_TEXTURE, 1, r.location + i, resource_id(textures[i]));
}
static void render_set_vertex_textures(id self, SEL cmd, id const *textures, struct nsrange r)
{
    (void)cmd;
    for (unsigned long i = 0; i < r.length; i++) EMIT(encoder_stream(self), MC_TEXTURE, 0, r.location + i, resource_id(textures[i]));
}
static void render_set_fragment_samplers(id self, SEL cmd, id const *samplers, struct nsrange r)
{
    (void)cmd;
    for (unsigned long i = 0; i < r.length; i++) EMIT(encoder_stream(self), MC_SAMPLER, 1, r.location + i, resource_id(samplers[i]));
}
static void render_set_vertex_samplers(id self, SEL cmd, id const *samplers, struct nsrange r)
{
    (void)cmd;
    for (unsigned long i = 0; i < r.length; i++) EMIT(encoder_stream(self), MC_SAMPLER, 0, r.location + i, resource_id(samplers[i]));
}

static void set_bytes(id self, unsigned long stage, const void *bytes, unsigned long length, unsigned long index)
{
    struct stream *s = encoder_stream(self);
    unsigned long words = (length + 7) / 8;
    unsigned long *out = stream_reserve(s, 4 + words);
    if (!out) return;
    out[0] = MC_BYTES; out[1] = stage; out[2] = index; out[3] = length;
    out[3 + words] = 0;
    memcpy(out + 4, bytes, length);
}

static void render_set_vertex_bytes(id self, SEL cmd, const void *bytes, unsigned long length, unsigned long index)
{ (void)cmd; set_bytes(self, 0, bytes, length, index); }
static void render_set_fragment_bytes(id self, SEL cmd, const void *bytes, unsigned long length, unsigned long index)
{ (void)cmd; set_bytes(self, 1, bytes, length, index); }

static void render_set_vertex_texture(id self, SEL cmd, id t, unsigned long index)
{ (void)cmd; EMIT(encoder_stream(self), MC_TEXTURE, 0, index, resource_id(t)); }
static void render_set_fragment_texture(id self, SEL cmd, id t, unsigned long index)
{ (void)cmd; EMIT(encoder_stream(self), MC_TEXTURE, 1, index, resource_id(t)); }
static void render_set_vertex_sampler(id self, SEL cmd, id s, unsigned long index)
{ (void)cmd; EMIT(encoder_stream(self), MC_SAMPLER, 0, index, resource_id(s)); }
static void render_set_fragment_sampler(id self, SEL cmd, id s, unsigned long index)
{ (void)cmd; EMIT(encoder_stream(self), MC_SAMPLER, 1, index, resource_id(s)); }
static void render_set_vertex_sampler_lod(id self, SEL cmd, id s, float lo, float hi, unsigned long index)
{ (void)cmd; (void)lo; (void)hi; EMIT(encoder_stream(self), MC_SAMPLER, 0, index, resource_id(s)); }
static void render_set_fragment_sampler_lod(id self, SEL cmd, id s, float lo, float hi, unsigned long index)
{ (void)cmd; (void)lo; (void)hi; EMIT(encoder_stream(self), MC_SAMPLER, 1, index, resource_id(s)); }

struct viewport { double x, y, width, height, znear, zfar; };
struct scissor { unsigned long x, y, width, height; };

static void render_set_viewport(id self, SEL cmd, struct viewport v)
{
    (void)cmd;
    EMIT(encoder_stream(self), MC_VIEWPORT, double_bits(v.x), double_bits(v.y), double_bits(v.width),
         double_bits(v.height), double_bits(v.znear), double_bits(v.zfar));
}
static void render_set_scissor(id self, SEL cmd, struct scissor r)
{ (void)cmd; EMIT(encoder_stream(self), MC_SCISSOR, r.x, r.y, r.width, r.height); }
static void render_set_cull(id self, SEL cmd, unsigned long m) { (void)cmd; EMIT(encoder_stream(self), MC_CULL, m); }
static void render_set_winding(id self, SEL cmd, unsigned long w) { (void)cmd; EMIT(encoder_stream(self), MC_WINDING, w); }
static void render_set_fill(id self, SEL cmd, unsigned long m) { (void)cmd; EMIT(encoder_stream(self), MC_FILL, m); }
static void render_set_depth_bias(id self, SEL cmd, float bias, float slope, float clamp)
{ (void)cmd; EMIT(encoder_stream(self), MC_DEPTH_BIAS, double_bits(bias), double_bits(slope), double_bits(clamp)); }
static void render_set_stencil_ref(id self, SEL cmd, unsigned int v)
{ (void)cmd; EMIT(encoder_stream(self), MC_STENCIL_REF, v, v); }
static void render_set_stencil_refs(id self, SEL cmd, unsigned int f, unsigned int b)
{ (void)cmd; EMIT(encoder_stream(self), MC_STENCIL_REF, f, b); }
static void render_set_blend_color(id self, SEL cmd, float r, float g, float b, float a)
{ (void)cmd; EMIT(encoder_stream(self), MC_BLEND_COLOR, double_bits(r), double_bits(g), double_bits(b), double_bits(a)); }

static void render_draw(id self, SEL cmd, unsigned long prim, unsigned long start, unsigned long count)
{ (void)cmd; EMIT(encoder_stream(self), MC_DRAW, prim, start, count, 1, 0); }
static void render_draw_instanced(id self, SEL cmd, unsigned long prim, unsigned long start, unsigned long count,
                                  unsigned long instances)
{ (void)cmd; EMIT(encoder_stream(self), MC_DRAW, prim, start, count, instances, 0); }
static void render_draw_instanced_base(id self, SEL cmd, unsigned long prim, unsigned long start, unsigned long count,
                                       unsigned long instances, unsigned long base)
{ (void)cmd; EMIT(encoder_stream(self), MC_DRAW, prim, start, count, instances, base); }

static void draw_indexed(id self, unsigned long prim, unsigned long count, unsigned long type, id buffer,
                         unsigned long offset, unsigned long instances, long base_vertex, unsigned long base_instance)
{
    struct buffer *b = state(buffer);
    EMIT(encoder_stream(self), MC_DRAW_INDEXED, prim, count, type, (unsigned long)b->contents, offset,
         instances, (unsigned long)base_vertex, base_instance);
}
static void render_draw_indexed(id self, SEL cmd, unsigned long prim, unsigned long count, unsigned long type,
                                id buffer, unsigned long offset)
{ (void)cmd; draw_indexed(self, prim, count, type, buffer, offset, 1, 0, 0); }
static void render_draw_indexed_instanced(id self, SEL cmd, unsigned long prim, unsigned long count,
                                          unsigned long type, id buffer, unsigned long offset, unsigned long instances)
{ (void)cmd; draw_indexed(self, prim, count, type, buffer, offset, instances, 0, 0); }
static void render_draw_indexed_instanced_base(id self, SEL cmd, unsigned long prim, unsigned long count,
                                               unsigned long type, id buffer, unsigned long offset,
                                               unsigned long instances, long base_vertex, unsigned long base_instance)
{ (void)cmd; draw_indexed(self, prim, count, type, buffer, offset, instances, base_vertex, base_instance); }

static void render_end(id self, SEL cmd)
{
    (void)cmd;
    EMIT(encoder_stream(self), MC_PASS_END, 0);
}

static void encoder_dealloc(id self, SEL cmd)
{
    (void)cmd;
    struct encoder *e = state(self);
    ask_id(e->command_buffer, "release");
    struct objc_super sup = {self, class_getSuperclass(object_getClass(self))};
    objc_msgSendSuper(&sup, sel_registerName("dealloc"));
}

static id make_encoder(Class cls, id command_buffer)
{
    id object = make_object(cls, sizeof(struct encoder));
    struct encoder *e = state(object);
    e->command_buffer = retain(command_buffer);
    e->stream = &((struct command_buffer *)state(command_buffer))->stream;
    return object;
}

static void pass_color(struct ios_metal_pass_color *out, id attachment)
{
    typedef struct { double r, g, b, a; } color_t;
    typedef color_t (*color_fn)(id, SEL);
    id texture = ask_id(attachment, "texture");
    id resolve = ask_id(attachment, "resolveTexture");
    out->texture = resource_id(texture);
    out->level = ask_ulong(attachment, "level");
    out->slice = ask_ulong(attachment, "slice");
    out->load = ask_ulong(attachment, "loadAction");
    out->store = ask_ulong(attachment, "storeAction");
    out->resolve = resource_id(resolve);
    color_t c = ((color_fn)objc_msgSend)(attachment, sel_registerName("clearColor"));
    out->clear[0] = c.r; out->clear[1] = c.g; out->clear[2] = c.b; out->clear[3] = c.a;
}

static id command_buffer_render(id self, SEL cmd, id descriptor)
{
    (void)cmd;
    if (!render_class) {
        render_class = define_class("LunaMTLRenderCommandEncoder", "MTLRenderCommandEncoder");
        METHOD(render_class, "setRenderPipelineState:", render_set_pipeline, "v@:");
        METHOD(render_class, "setDepthStencilState:", render_set_depthstencil, "v@:");
        METHOD(render_class, "setVertexBuffer:offset:atIndex:", render_set_vertex_buffer, "v@:");
        METHOD(render_class, "setFragmentBuffer:offset:atIndex:", render_set_fragment_buffer, "v@:");
        METHOD(render_class, "setVertexBufferOffset:atIndex:", render_set_vertex_offset, "v@:");
        METHOD(render_class, "setFragmentBufferOffset:atIndex:", render_set_fragment_offset, "v@:");
        METHOD(render_class, "setVertexBuffers:offsets:withRange:", render_set_vertex_buffers, "v@:");
        METHOD(render_class, "setFragmentBuffers:offsets:withRange:", render_set_fragment_buffers, "v@:");
        METHOD(render_class, "setVertexTextures:withRange:", render_set_vertex_textures, "v@:");
        METHOD(render_class, "setFragmentTextures:withRange:", render_set_fragment_textures, "v@:");
        METHOD(render_class, "setVertexSamplerStates:withRange:", render_set_vertex_samplers, "v@:");
        METHOD(render_class, "setFragmentSamplerStates:withRange:", render_set_fragment_samplers, "v@:");
        METHOD(render_class, "setVertexBytes:length:atIndex:", render_set_vertex_bytes, "v@:");
        METHOD(render_class, "setFragmentBytes:length:atIndex:", render_set_fragment_bytes, "v@:");
        METHOD(render_class, "setVertexTexture:atIndex:", render_set_vertex_texture, "v@:");
        METHOD(render_class, "setFragmentTexture:atIndex:", render_set_fragment_texture, "v@:");
        METHOD(render_class, "setVertexSamplerState:atIndex:", render_set_vertex_sampler, "v@:");
        METHOD(render_class, "setFragmentSamplerState:atIndex:", render_set_fragment_sampler, "v@:");
        METHOD(render_class, "setVertexSamplerState:lodMinClamp:lodMaxClamp:atIndex:", render_set_vertex_sampler_lod, "v@:");
        METHOD(render_class, "setFragmentSamplerState:lodMinClamp:lodMaxClamp:atIndex:", render_set_fragment_sampler_lod, "v@:");
        METHOD(render_class, "setViewport:", render_set_viewport, "v@:");
        METHOD(render_class, "setScissorRect:", render_set_scissor, "v@:");
        METHOD(render_class, "setCullMode:", render_set_cull, "v@:");
        METHOD(render_class, "setFrontFacingWinding:", render_set_winding, "v@:");
        METHOD(render_class, "setTriangleFillMode:", render_set_fill, "v@:");
        METHOD(render_class, "setDepthBias:slopeScale:clamp:", render_set_depth_bias, "v@:");
        METHOD(render_class, "setStencilReferenceValue:", render_set_stencil_ref, "v@:");
        METHOD(render_class, "setStencilFrontReferenceValue:backReferenceValue:", render_set_stencil_refs, "v@:");
        METHOD(render_class, "setBlendColorRed:green:blue:alpha:", render_set_blend_color, "v@:");
        METHOD(render_class, "drawPrimitives:vertexStart:vertexCount:", render_draw, "v@:");
        METHOD(render_class, "drawPrimitives:vertexStart:vertexCount:instanceCount:", render_draw_instanced, "v@:");
        METHOD(render_class, "drawPrimitives:vertexStart:vertexCount:instanceCount:baseInstance:", render_draw_instanced_base, "v@:");
        METHOD(render_class, "drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferOffset:", render_draw_indexed, "v@:");
        METHOD(render_class, "drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferOffset:instanceCount:", render_draw_indexed_instanced, "v@:");
        METHOD(render_class, "drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferOffset:instanceCount:baseVertex:baseInstance:", render_draw_indexed_instanced_base, "v@:");
        METHOD(render_class, "endEncoding", render_end, "v16@0:8");
        METHOD(render_class, "setLabel:", answer_void, "v24@0:8@16");
        METHOD(render_class, "pushDebugGroup:", answer_void, "v24@0:8@16");
        METHOD(render_class, "popDebugGroup", answer_void, "v16@0:8");
        METHOD(render_class, "insertDebugSignpost:", answer_void, "v24@0:8@16");
        METHOD(render_class, "setVisibilityResultMode:offset:", answer_void, "v@:");
        METHOD(render_class, "dealloc", encoder_dealloc, "v16@0:8");
        objc_registerClassPair(render_class);
    }
    struct command_buffer *c = state(self);
    struct ios_metal_pass pass;
    memset(&pass, 0, sizeof pass);
    id colors = ask_id(descriptor, "colorAttachments");
    for (unsigned long i = 0; i < 4; i++) pass_color(&pass.color[i], ask_at(colors, "objectAtIndexedSubscript:", i));
    id depth = ask_id(descriptor, "depthAttachment"), stencil = ask_id(descriptor, "stencilAttachment");
    pass.depth_texture = resource_id(ask_id(depth, "texture"));
    pass.depth_load = ask_ulong(depth, "loadAction");
    pass.depth_store = ask_ulong(depth, "storeAction");
    pass.depth_clear = ask_double(depth, "clearDepth");
    pass.stencil_texture = resource_id(ask_id(stencil, "texture"));
    pass.stencil_load = ask_ulong(stencil, "loadAction");
    pass.stencil_store = ask_ulong(stencil, "storeAction");
    pass.stencil_clear = ask_ulong(stencil, "clearStencil");
    unsigned long *out = stream_reserve(&c->stream, 1 + IOS_METAL_PASS_WORDS);
    if (out) { out[0] = MC_PASS_BEGIN; memcpy(out + 1, &pass, sizeof pass); }
    return make_encoder(render_class, self);
}

/* The blit encoder. */
struct blit_origin { unsigned long x, y, z; };
struct blit_size { unsigned long w, h, d; };

static void blit_copy_texture(id self, SEL cmd, id src, unsigned long sslice, unsigned long slevel,
                              struct blit_origin so, struct blit_size sz, id dst, unsigned long dslice,
                              unsigned long dlevel, struct blit_origin dorigin)
{
    (void)cmd;
    EMIT(encoder_stream(self), MC_BLIT_TEXTURE, resource_id(src), slevel, sslice, so.x, so.y, so.z, sz.w, sz.h, sz.d,
         resource_id(dst), dlevel, dslice, dorigin.x, dorigin.y, dorigin.z);
}

static void blit_copy_buffer_texture(id self, SEL cmd, id buffer, unsigned long offset, unsigned long row,
                                     unsigned long image, struct blit_size sz, id dst, unsigned long dslice,
                                     unsigned long dlevel, struct blit_origin dorigin)
{
    (void)cmd;
    struct buffer *b = state(buffer);
    EMIT(encoder_stream(self), MC_BLIT_BUFFER_TO_TEXTURE, (unsigned long)b->contents, offset, row, image,
         sz.w, sz.h, sz.d, resource_id(dst), dlevel, dslice, dorigin.x, dorigin.y, dorigin.z);
}

static void blit_copy_buffer_texture_options(id self, SEL cmd, id buffer, unsigned long offset, unsigned long row,
                                             unsigned long image, struct blit_size sz, id dst, unsigned long dslice,
                                             unsigned long dlevel, struct blit_origin dorigin, unsigned long options)
{
    (void)options;
    blit_copy_buffer_texture(self, cmd, buffer, offset, row, image, sz, dst, dslice, dlevel, dorigin);
}

static void blit_copy_texture_buffer(id self, SEL cmd, id src, unsigned long sslice, unsigned long slevel,
                                     struct blit_origin so, struct blit_size sz, id buffer, unsigned long offset,
                                     unsigned long row, unsigned long image)
{
    (void)cmd;
    struct buffer *b = state(buffer);
    EMIT(encoder_stream(self), MC_BLIT_TEXTURE_TO_BUFFER, resource_id(src), slevel, sslice, so.x, so.y, so.z,
         sz.w, sz.h, sz.d, (unsigned long)b->contents, offset, row, image);
}

static void blit_copy_buffer(id self, SEL cmd, id src, unsigned long soff, id dst, unsigned long doff, unsigned long n)
{
    (void)self; (void)cmd;
    struct buffer *a = state(src), *b = state(dst);
    char *to = (char *)b->contents + doff;
    const char *from = (const char *)a->contents + soff;
    if (to < from) for (unsigned long i = 0; i < n; i++) to[i] = from[i];
    else for (unsigned long i = n; i; i--) to[i-1] = from[i-1];
}

struct blit_range { unsigned long location, length; };

static void blit_fill_buffer(id self, SEL cmd, id buffer, struct blit_range range, unsigned char value)
{
    (void)self; (void)cmd;
    struct buffer *b = state(buffer);
    memset((char *)b->contents + range.location, value, range.length);
}

static void blit_generate_mipmaps(id self, SEL cmd, id texture)
{ (void)cmd; EMIT(encoder_stream(self), MC_BLIT_GENERATE_MIPMAPS, resource_id(texture)); }

static id command_buffer_blit(id self, SEL cmd)
{
    (void)cmd;
    if (!blit_class) {
        blit_class = define_class("LunaMTLBlitCommandEncoder", "MTLBlitCommandEncoder");
        METHOD(blit_class, "copyFromTexture:sourceSlice:sourceLevel:sourceOrigin:sourceSize:toTexture:destinationSlice:destinationLevel:destinationOrigin:", blit_copy_texture, "v@:");
        METHOD(blit_class, "copyFromBuffer:sourceOffset:sourceBytesPerRow:sourceBytesPerImage:sourceSize:toTexture:destinationSlice:destinationLevel:destinationOrigin:", blit_copy_buffer_texture, "v@:");
        METHOD(blit_class, "copyFromBuffer:sourceOffset:sourceBytesPerRow:sourceBytesPerImage:sourceSize:toTexture:destinationSlice:destinationLevel:destinationOrigin:options:", blit_copy_buffer_texture_options, "v@:");
        METHOD(blit_class, "copyFromTexture:sourceSlice:sourceLevel:sourceOrigin:sourceSize:toBuffer:destinationOffset:destinationBytesPerRow:destinationBytesPerImage:", blit_copy_texture_buffer, "v@:");
        METHOD(blit_class, "copyFromBuffer:sourceOffset:toBuffer:destinationOffset:size:", blit_copy_buffer, "v@:");
        METHOD(blit_class, "fillBuffer:range:value:", blit_fill_buffer, "v@:");
        METHOD(blit_class, "generateMipmapsForTexture:", blit_generate_mipmaps, "v@:");
        METHOD(blit_class, "synchronizeResource:", answer_void, "v@:");
        METHOD(blit_class, "synchronizeTexture:slice:level:", answer_void, "v@:");
        METHOD(blit_class, "endEncoding", answer_void, "v16@0:8");
        METHOD(blit_class, "setLabel:", answer_void, "v24@0:8@16");
        METHOD(blit_class, "pushDebugGroup:", answer_void, "v24@0:8@16");
        METHOD(blit_class, "popDebugGroup", answer_void, "v16@0:8");
        METHOD(blit_class, "dealloc", encoder_dealloc, "v16@0:8");
        objc_registerClassPair(blit_class);
    }
    return make_encoder(blit_class, self);
}

static id queue_command_buffer(id self, SEL cmd)
{
    (void)self; (void)cmd;
    if (!command_buffer_class) {
        command_buffer_class = define_class("LunaMTLCommandBuffer", "MTLCommandBuffer");
        METHOD(command_buffer_class, "commit", command_buffer_commit, "v16@0:8");
        METHOD(command_buffer_class, "enqueue", answer_void, "v16@0:8");
        METHOD(command_buffer_class, "waitUntilCompleted", answer_void, "v16@0:8");
        METHOD(command_buffer_class, "waitUntilScheduled", answer_void, "v16@0:8");
        METHOD(command_buffer_class, "addCompletedHandler:", command_buffer_add_completed, "v24@0:8@?16");
        METHOD(command_buffer_class, "addScheduledHandler:", command_buffer_add_scheduled, "v24@0:8@?16");
        METHOD(command_buffer_class, "presentDrawable:", command_buffer_present, "v24@0:8@16");
        METHOD(command_buffer_class, "presentDrawable:atTime:", command_buffer_present_at, "v@:");
        METHOD(command_buffer_class, "presentDrawable:afterMinimumDuration:", command_buffer_present_at, "v@:");
        METHOD(command_buffer_class, "renderCommandEncoderWithDescriptor:", command_buffer_render, "@24@0:8@16");
        METHOD(command_buffer_class, "blitCommandEncoder", command_buffer_blit, "@16@0:8");
        METHOD(command_buffer_class, "status", command_buffer_status, "Q16@0:8");
        METHOD(command_buffer_class, "setLabel:", answer_void, "v24@0:8@16");
        METHOD(command_buffer_class, "pushDebugGroup:", answer_void, "v24@0:8@16");
        METHOD(command_buffer_class, "popDebugGroup", answer_void, "v16@0:8");
        METHOD(command_buffer_class, "dealloc", command_buffer_dealloc, "v16@0:8");
        objc_registerClassPair(command_buffer_class);
    }
    return make_object(command_buffer_class, sizeof(struct command_buffer));
}

static id device_new_queue(id self, SEL cmd, ...)
{
    (void)self; (void)cmd;
    if (!queue_class) {
        queue_class = define_class("LunaMTLCommandQueue", "MTLCommandQueue");
        METHOD(queue_class, "commandBuffer", queue_command_buffer, "@16@0:8");
        METHOD(queue_class, "commandBufferWithUnretainedReferences", queue_command_buffer, "@16@0:8");
        METHOD(queue_class, "setLabel:", answer_void, "v24@0:8@16");
        objc_registerClassPair(queue_class);
    }
    return make_object(queue_class, 0);
}

/* MTLDevice. */
static id device_name(id self, SEL cmd)
{
    (void)self; (void)cmd;
    return make_string("Apple A7 GPU");
}

static BOOL device_supports_feature_set(id self, SEL cmd, long set)
{
    (void)self; (void)cmd;
    return set == 0 || set == 1; /* MTLFeatureSet_iOS_GPUFamily1_v1 and _v2 */
}

static BOOL device_supports_sample_count(id self, SEL cmd, unsigned long count)
{
    (void)self; (void)cmd;
    return count == 1 || count == 2 || count == 4; /* A7 resolves up to four samples */
}

/*
 * CADisplayLink. The system's link is driven by vertical-blank messages from the render server;
 * there is no display behind this process, so the link is a 60 Hz timer on the run loop it was added to.
 */
struct display_link { id target; SEL selector; id timer; id run_loop; long interval; long preferred; unsigned char paused; double timestamp, duration; };
static Class link_class;
extern double CACurrentMediaTime(void);

/*
 * Pointer input. The host window's pointer events are turned into the digitizer event backboardd would
 * deliver, and handed to UIKit the way an HID event arrives: a hand event with one finger child.
 */
typedef void *IOHIDEventRef;
extern IOHIDEventRef IOHIDEventCreateDigitizerEvent(void *allocator, unsigned long timestamp, unsigned type, unsigned index,
    unsigned identity, unsigned mask, unsigned buttons, double x, double y, double z, double pressure,
    double barrel, unsigned range, unsigned touch, unsigned options);
extern IOHIDEventRef IOHIDEventCreateDigitizerFingerEvent(void *allocator, unsigned long timestamp, unsigned index,
    unsigned identity, unsigned mask, double x, double y, double z, double pressure, double twist, unsigned range,
    unsigned touch, unsigned options);
extern void IOHIDEventAppendEvent(IOHIDEventRef parent, IOHIDEventRef child, unsigned options);
extern void IOHIDEventSetIntegerValue(IOHIDEventRef event, unsigned field, long value);
extern void IOHIDEventSetSenderID(IOHIDEventRef event, unsigned long sender);
extern void BKSHIDEventSetDigitizerInfo(IOHIDEventRef event, unsigned context, unsigned char possible,
                                        BOOL state_change, void *display, double initial, float max_force);
extern void CFRelease(const void *);
extern unsigned long mach_absolute_time(void);

static void inject_touch(int action, double x, double y)
{
    id app = ask_id(objc_getClass("UIApplication"), "sharedApplication");
    if (!app) return;
    unsigned long now = mach_absolute_time();
    BOOL touching = action != 1 && action != 3;
    /* Range and touch change together on contact transitions. */
    unsigned mask = action == 2 ? 4 : 3;
    if (action == 3) mask |= 1u << 7; /* kIOHIDDigitizerEventCancel */
    IOHIDEventRef hand = IOHIDEventCreateDigitizerEvent(0, now, 3, 0, 0, mask, 0, x, y, 0, 0, 0, touching, touching, 0);
    IOHIDEventSetIntegerValue(hand, 0xb0019, 1); /* kIOHIDEventFieldDigitizerIsDisplayIntegrated */
    IOHIDEventSetSenderID(hand, 0x8000000817319372ul);
    IOHIDEventRef finger = IOHIDEventCreateDigitizerFingerEvent(0, now, 1, 2, mask, x, y, 0, 0, 0, touching, touching, 0);
    IOHIDEventAppendEvent(hand, finger, 0);
    CFRelease(finger);
    /* backboardd tags the event with the render context of the window under the finger. */
    id window = ask_id(app, "keyWindow");
    typedef unsigned (*context_fn)(id, SEL);
    unsigned context = window ? ((context_fn)objc_msgSend)(window, sel_registerName("_contextId")) : 0;
    BKSHIDEventSetDigitizerInfo(hand, context, 0, 0, 0, 0, 0);
    typedef void (*enqueue_fn)(id, SEL, IOHIDEventRef);
    ((enqueue_fn)objc_msgSend)(app, sel_registerName("_enqueueHIDEvent:"), hand);
    CFRelease(hand);
}

static void deliver_pointer_events(void)
{
    struct ios_metal_touch t;
    /* One event per frame: Unity samples touches once per frame, so a press and its release must not
     * arrive together. */
    if (host(MTL_INPUT_POLL, &t) == 1) {
        id screen = ask_id(objc_getClass("UIScreen"), "mainScreen");
        double scale = screen ? ask_double(screen, "scale") : 1;
        if (scale < 1) scale = 1;
        inject_touch(t.action, t.x / scale, t.y / scale);
    }
}

static void link_fire(id self, SEL cmd, id timer)
{
    (void)cmd; (void)timer;
    struct display_link *l = state(self);
    if (l->paused) return;
    double now = CACurrentMediaTime();
    l->duration = (l->interval > 0 ? l->interval : 1) / 60.0;
    l->timestamp = now;
    deliver_pointer_events();
    typedef void (*call_fn)(id, SEL, id);
    ((call_fn)objc_msgSend)(l->target, l->selector, self);
}

static id link_create(id cls, SEL cmd, id target, SEL selector)
{
    (void)cls; (void)cmd;
    id object = make_object(link_class, sizeof(struct display_link));
    struct display_link *l = state(object);
    l->target = retain(target);
    l->selector = selector;
    l->interval = 1;
    l->duration = 1.0 / 60.0;
    return object;
}

static void link_add(id self, SEL cmd, id run_loop, id mode)
{
    (void)cmd;
    struct display_link *l = state(self);
    if (l->timer) return;
    typedef id (*timer_fn)(id, SEL, double, id, SEL, id, BOOL);
    typedef void (*add_fn)(id, SEL, id, id);
    double period = (l->interval > 0 ? l->interval : 1) / 60.0;
    l->timer = ((timer_fn)objc_msgSend)(objc_getClass("NSTimer"),
        sel_registerName("timerWithTimeInterval:target:selector:userInfo:repeats:"), period, self,
        sel_registerName("fire:"), 0, 1);
    retain(l->timer);
    l->run_loop = run_loop;
    ((add_fn)objc_msgSend)(run_loop, sel_registerName("addTimer:forMode:"), l->timer, mode);
}

static void link_invalidate(id self, SEL cmd)
{
    (void)cmd;
    struct display_link *l = state(self);
    if (l->timer) { ask_id(l->timer, "invalidate"); ask_id(l->timer, "release"); l->timer = 0; }
    if (l->target) { ask_id(l->target, "release"); l->target = 0; }
}

static void link_set_paused(id self, SEL cmd, BOOL p) { (void)cmd; (void)p; ((struct display_link *)state(self))->paused = p; }
static BOOL link_paused(id self, SEL cmd) { (void)cmd; return ((struct display_link *)state(self))->paused; }
static void link_set_interval(id self, SEL cmd, long n)
{
    (void)cmd;
    struct display_link *l = state(self);
    l->interval = n > 0 ? n : 1;
    if (l->timer) { /* a new period needs a new timer */
        id loop = l->run_loop;
        typedef void (*remove_fn)(id, SEL);
        ((remove_fn)objc_msgSend)(l->timer, sel_registerName("invalidate"));
        ask_id(l->timer, "release");
        l->timer = 0;
        link_add(self, cmd, loop, make_string("kCFRunLoopCommonModes"));
    }
}
static long link_interval(id self, SEL cmd) { (void)cmd; return ((struct display_link *)state(self))->interval; }
static void link_set_preferred(id self, SEL cmd, long fps)
{
    (void)cmd;
    link_set_interval(self, cmd, fps > 0 && fps < 60 ? 60 / fps : 1);
    ((struct display_link *)state(self))->preferred = fps;
}
static long link_preferred(id self, SEL cmd) { (void)cmd; return ((struct display_link *)state(self))->preferred; }
static double link_timestamp(id self, SEL cmd) { (void)cmd; return ((struct display_link *)state(self))->timestamp; }
static double link_duration(id self, SEL cmd) { (void)cmd; return ((struct display_link *)state(self))->duration; }
static double link_target(id self, SEL cmd)
{
    (void)cmd;
    struct display_link *l = state(self);
    return l->timestamp + l->duration;
}

static void install_display_link(void)
{
    Class real = objc_getClass("CADisplayLink");
    if (!real || link_class) return;
    link_class = define_class("LunaDisplayLink", 0);
    METHOD(link_class, "fire:", link_fire, "v24@0:8@16");
    METHOD(link_class, "addToRunLoop:forMode:", link_add, "v32@0:8@16@24");
    METHOD(link_class, "removeFromRunLoop:forMode:", answer_void, "v32@0:8@16@24");
    METHOD(link_class, "invalidate", link_invalidate, "v16@0:8");
    METHOD(link_class, "setPaused:", link_set_paused, "v20@0:8B16");
    METHOD(link_class, "isPaused", link_paused, "B16@0:8");
    METHOD(link_class, "setFrameInterval:", link_set_interval, "v24@0:8q16");
    METHOD(link_class, "frameInterval", link_interval, "q16@0:8");
    METHOD(link_class, "setPreferredFramesPerSecond:", link_set_preferred, "v24@0:8q16");
    METHOD(link_class, "preferredFramesPerSecond", link_preferred, "q16@0:8");
    METHOD(link_class, "timestamp", link_timestamp, "d16@0:8");
    METHOD(link_class, "duration", link_duration, "d16@0:8");
    METHOD(link_class, "targetTimestamp", link_target, "d16@0:8");
    objc_registerClassPair(link_class);
    class_replaceMethod(object_getClass(real), sel_registerName("displayLinkWithTarget:selector:"), (IMP)link_create,
                        "@32@0:8@16:24");
}

/*
 * CAMetalLayer. The system's layer hands out drawables backed by IOSurfaces that travel to the render
 * server; here the host presents the frame itself, so the layer's drawables are plain textures of the
 * layer's size. A small pool is rotated, as the real layer does.
 */
struct drawable { unsigned long id; id texture; id layer; };
static Class drawable_class;

static id drawable_texture(id self, SEL cmd) { (void)cmd; return ((struct drawable *)state(self))->texture; }
static id drawable_layer(id self, SEL cmd) { (void)cmd; return ((struct drawable *)state(self))->layer; }
static unsigned long drawable_id(id self, SEL cmd) { (void)cmd; return ((struct drawable *)state(self))->id; }
static double drawable_presented_time(id self, SEL cmd) { (void)self; (void)cmd; return 0; }
static void drawable_present_at(id self, SEL cmd, double when) { (void)self; (void)cmd; (void)when; }
static void drawable_add_presented(id self, SEL cmd, struct block *handler)
{
    (void)cmd;
    if (handler && handler->invoke) handler->invoke(handler, self);
}
static void drawable_dealloc(id self, SEL cmd)
{
    (void)cmd;
    struct drawable *d = state(self);
    ask_id(d->texture, "release");
    struct objc_super sup = {self, class_getSuperclass(object_getClass(self))};
    objc_msgSendSuper(&sup, sel_registerName("dealloc"));
}

#define LAYER_POOL 3
struct layer_pool { id layer; id texture[LAYER_POOL]; unsigned long width, height, format; unsigned next, drawable_id; };
static struct layer_pool pools[4];

static id layer_next_drawable(id layer, SEL cmd)
{
    (void)cmd;
    typedef struct { double width, height; } size_t_;
    typedef size_t_ (*size_fn)(id, SEL);
    size_t_ size = ((size_fn)objc_msgSend)(layer, sel_registerName("drawableSize"));
    /* An unset drawableSize leaves sizing to the layer. Its backing extent
     * follows the current bounds in points and contentsScale on each acquire. */
    if (size.width == 0 && size.height == 0) {
        typedef struct { double x, y, width, height; } layer_rect;
        typedef layer_rect (*bounds_fn)(id, SEL);
        layer_rect bounds = ((bounds_fn)objc_msgSend)(layer, sel_registerName("bounds"));
        double scale = ask_double(layer, "contentsScale");
        size.width = bounds.width * scale;
        size.height = bounds.height * scale;
    }
    unsigned long format = ask_ulong(layer, "pixelFormat");
    if (!format) format = 80;
    if (size.width < 1 || size.height < 1) return 0;
    struct layer_pool *pool = 0;
    for (unsigned i = 0; i < 4; i++) if (pools[i].layer == layer) pool = &pools[i];
    for (unsigned i = 0; i < 4 && !pool; i++) if (!pools[i].layer) { pool = &pools[i]; pool->layer = layer; }
    if (!pool) return 0;
    unsigned long w = (unsigned long)size.width, h = (unsigned long)size.height;
    if (pool->width != w || pool->height != h || pool->format != format) {
        for (unsigned i = 0; i < LAYER_POOL; i++) { if (pool->texture[i]) ask_id(pool->texture[i], "release"); pool->texture[i] = 0; }
        pool->width = w; pool->height = h; pool->format = format;
    }
    unsigned slot = pool->next++ % LAYER_POOL;
    if (!pool->texture[slot]) pool->texture[slot] = make_texture(2, format, w, h, 1, 1, 1, 1, 5 /* render target | shader read */, 0);
    if (!drawable_class) {
        drawable_class = define_class("LunaCAMetalDrawable", "CAMetalDrawable");
        METHOD(drawable_class, "texture", drawable_texture, "@16@0:8");
        METHOD(drawable_class, "layer", drawable_layer, "@16@0:8");
        METHOD(drawable_class, "drawableID", drawable_id, "Q16@0:8");
        METHOD(drawable_class, "present", answer_void, "v16@0:8");
        METHOD(drawable_class, "presentAtTime:", drawable_present_at, "v24@0:8d16");
        METHOD(drawable_class, "presentAfterMinimumDuration:", drawable_present_at, "v24@0:8d16");
        METHOD(drawable_class, "addPresentedHandler:", drawable_add_presented, "v24@0:8@?16");
        METHOD(drawable_class, "presentedTime", drawable_presented_time, "d16@0:8");
        METHOD(drawable_class, "dealloc", drawable_dealloc, "v16@0:8");
        objc_registerClassPair(drawable_class);
    }
    id object = make_object(drawable_class, sizeof(struct drawable));
    struct drawable *d = state(object);
    d->id = ++pool->drawable_id;
    d->texture = retain(pool->texture[slot]);
    d->layer = layer;
    return object;
}

static void install_layer(void)
{
    Class layer = objc_getClass("CAMetalLayer");
    if (!layer) { say("CAMetalLayer not found", 0); return; }
    class_replaceMethod(layer, sel_registerName("nextDrawable"), (IMP)layer_next_drawable, "@16@0:8");
}

static id device_object;

static id host_default_device(void)
{
    if (device_object) return retain(device_object);
    Class cls = define_class("LunaMTLDevice", "MTLDevice");
    METHOD(cls, "name", device_name, "@16@0:8");
    METHOD(cls, "supportsFeatureSet:", device_supports_feature_set, "B24@0:8q16");
    METHOD(cls, "supportsTextureSampleCount:", device_supports_sample_count, "B24@0:8Q16");
    METHOD(cls, "newCommandQueue", device_new_queue, "@16@0:8");
    METHOD(cls, "newCommandQueueWithMaxCommandBufferCount:", device_new_queue, "@24@0:8Q16");
    METHOD(cls, "newBufferWithLength:options:", device_new_buffer, "@32@0:8Q16Q24");
    METHOD(cls, "newBufferWithBytes:length:options:", device_new_buffer_with_bytes, "@40@0:8r^v16Q24Q32");
    METHOD(cls, "newBufferWithBytesNoCopy:length:options:deallocator:", device_new_buffer_with_bytes, "@48@0:8^v16Q24Q32@?40");
    METHOD(cls, "newTextureWithDescriptor:", device_new_texture, "@24@0:8@16");
    METHOD(cls, "newTextureWithDescriptor:iosurface:plane:", device_new_texture_iosurface, "@40@0:8@16^{__IOSurface=}24Q32");
    METHOD(cls, "newSamplerStateWithDescriptor:", device_new_sampler, "@24@0:8@16");
    METHOD(cls, "newDefaultLibrary", device_new_default_library, "@16@0:8");
    METHOD(cls, "newLibraryWithSource:options:error:", device_new_library_with_source, "@40@0:8@16@24^@32");
    METHOD(cls, "newRenderPipelineStateWithDescriptor:error:", device_new_pipeline, "@32@0:8@16^@24");
    METHOD(cls, "newRenderPipelineStateWithDescriptor:options:reflection:error:", device_new_pipeline, "@48@0:8@16Q24^@32^@40");
    METHOD(cls, "newDepthStencilStateWithDescriptor:", device_new_depthstencil, "@24@0:8@16");
    objc_registerClassPair(cls);
    device_object = make_object(cls, 0);
    install_layer();
    install_display_link();
    say("device created", 0);
    return retain(device_object);
}

extern id MTLCreateSystemDefaultDevice(void);

struct interpose { const void *replacement, *replacee; };

__attribute__((used, section("__DATA,__interpose")))
static const struct interpose interpose_default_device = {(const void *)host_default_device,
                                                          (const void *)MTLCreateSystemDefaultDevice};

__attribute__((constructor))
static void host_install_display_link(void)
{
    install_display_link();
}

/*
 * Runtime entry points that iOS 11 to 15 added to libobjc and libSystem. The system image is iOS 10, while
 * an app built for iOS 15 calls them directly (compilers emit objc_alloc_init for [[C alloc] init], and so
 * on). The loader binds the app's calls to them with a flat lookup when the system library lacks them.
 * Each does exactly what the newer runtime's does through the message sends the iOS 10 runtime has.
 */
typedef struct { long sec, nsec; } compat_timespec;
typedef struct { long sec; int usec; } compat_timeval;
extern int *__error(void);
extern int futimes(int, const compat_timeval *);
extern int utimes(const char *, const compat_timeval *);
extern int gettimeofday(compat_timeval *, void *);

typedef id (*compat_send0)(id, SEL);
typedef id (*compat_send1)(id, SEL, id);
typedef BOOL (*compat_send1b)(id, SEL, id);

id objc_alloc(id cls) { return ((compat_send0)objc_msgSend)(cls, sel_registerName("alloc")); }
id objc_alloc_init(id cls)
{
    return ((compat_send0)objc_msgSend)(objc_alloc(cls), sel_registerName("init"));
}
id objc_opt_new(id cls) { return cls ? ((compat_send0)objc_msgSend)(cls, sel_registerName("new")) : 0; }
id objc_opt_class(id object) { return object ? ((compat_send0)objc_msgSend)(object, sel_registerName("class")) : 0; }
id objc_opt_self(id object) { return object ? ((compat_send0)objc_msgSend)(object, sel_registerName("self")) : 0; }
BOOL objc_opt_isKindOfClass(id object, id cls)
{
    return object ? ((compat_send1b)objc_msgSend)(object, sel_registerName("isKindOfClass:"), cls) : 0;
}
BOOL objc_opt_respondsToSelector(id object, SEL selector)
{
    return object ? ((compat_send1b)objc_msgSend)(object, sel_registerName("respondsToSelector:"), (id)selector) : 0;
}

/* The stack is mapped whole: there are no guard pages to probe. */
__asm__(".globl ___chkstk_darwin\n___chkstk_darwin:\n\tret\n");

static int compat_times(const compat_timespec *times, compat_timeval out[2])
{
    compat_timeval now;
    gettimeofday(&now, 0);
    for (int i = 0; i < 2; i++) {
        if (!times || times[i].nsec == -1 /* UTIME_NOW */) out[i] = now;
        else if (times[i].nsec == -2 /* UTIME_OMIT */) return -1;
        else out[i] = (compat_timeval){times[i].sec, (int)(times[i].nsec/1000)};
    }
    return 0;
}

int futimens(int fd, const compat_timespec *times)
{
    compat_timeval tv[2];
    return compat_times(times, tv) ? (*__error() = 22, -1) : futimes(fd, tv);
}

int utimensat(int dirfd, const char *path, const compat_timespec *times, int flags)
{
    compat_timeval tv[2];
    (void)flags;
    if (dirfd != -2 /* AT_FDCWD */ && path[0] != '/') return *__error() = 38, -1;
    return compat_times(times, tv) ? (*__error() = 22, -1) : utimes(path, tv);
}

/*
 * Constant objects that compilers for iOS 14 and later emit in the app's own data (@[...], @{...}, @42 with
 * constant elements) and the framework constants such code names. They are classes and data of the newer
 * Foundation, CoreFoundation, UIKit and Security. The layouts are the compiler's:
 *   NSConstantArray         { isa, count, id *objects }
 *   NSConstantDictionary    { isa, flags, count, id *keys, id *objects }   (no slot is empty)
 *   NSConstantIntegerNumber { isa, const char *encoding, int64 value }
 */
struct compat_class { void *isa, *superclass, *cache, *vtable; uintptr_t bits; };
struct compat_ro {
    uint32_t flags, start, size, reserved;
    const void *ivar_layout; const char *name; const void *methods, *protocols, *ivars, *weak_layout, *properties;
};
struct compat_method { const char *name, *types; IMP imp; };
struct compat_methods { uint32_t entsize, count; struct compat_method method[24]; };
extern Class objc_readClassPair(Class, const void *);
extern id objc_autoreleaseReturnValue(id);
extern int printf(const char *, ...);

#define COMPAT_WORD(self, n) (((uintptr_t *)(self))[n])

static id compat_raise(const char *reason)
{
    typedef id (*raise_fn)(id, SEL, id, id);
    ((raise_fn)objc_msgSend)(objc_getClass("NSException"), sel_registerName("raise:format:"),
                             make_string("NSRangeException"), make_string(reason));
    return 0;
}

static uintptr_t array_count(id self, SEL cmd) { (void)cmd; return COMPAT_WORD(self, 1); }
static id array_object(id self, SEL cmd, uintptr_t index)
{
    (void)cmd;
    return index < COMPAT_WORD(self, 1) ? ((id *)COMPAT_WORD(self, 2))[index] : compat_raise("index beyond bounds");
}

static uintptr_t dict_count(id self, SEL cmd) { (void)cmd; return COMPAT_WORD(self, 2); }
static id dict_object(id self, SEL cmd, id key)
{
    (void)cmd;
    if (!key) return 0;
    id *keys = (id *)COMPAT_WORD(self, 3), *objects = (id *)COMPAT_WORD(self, 4);
    for (uintptr_t i = 0; i < COMPAT_WORD(self, 2); i++)
        if (keys[i] == key || ((compat_send1b)objc_msgSend)(key, sel_registerName("isEqual:"), keys[i])) return objects[i];
    return 0;
}
static id dict_keys(id self, SEL cmd)
{
    typedef id (*make_fn)(id, SEL, const id *, uintptr_t);
    (void)cmd;
    id keys = ((make_fn)objc_msgSend)(objc_getClass("NSArray"), sel_registerName("arrayWithObjects:count:"),
                                      (const id *)COMPAT_WORD(self, 3), COMPAT_WORD(self, 2));
    return ((compat_send0)objc_msgSend)(keys, sel_registerName("objectEnumerator"));
}

static int64_t number_value(id self) { return (int64_t)COMPAT_WORD(self, 2); }
static const char *number_type(id self, SEL cmd) { (void)cmd; return (const char *)COMPAT_WORD(self, 1); }
static int64_t number_long(id self, SEL cmd) { (void)cmd; return number_value(self); }
static int32_t number_int(id self, SEL cmd) { (void)cmd; return (int32_t)number_value(self); }
static double number_double(id self, SEL cmd) { (void)cmd; return (double)number_value(self); }
static float number_float(id self, SEL cmd) { (void)cmd; return (float)number_value(self); }
static BOOL number_bool(id self, SEL cmd) { (void)cmd; return number_value(self) != 0; }
static void number_get(id self, SEL cmd, void *out)
{
    (void)cmd;
    int64_t v = number_value(self);
    switch (number_type(self, 0)[0]) {
    case 'c': case 'C': case 'B': *(int8_t *)out = (int8_t)v; break;
    case 's': case 'S': *(int16_t *)out = (int16_t)v; break;
    case 'i': case 'I': *(int32_t *)out = (int32_t)v; break;
    default: *(int64_t *)out = v;
    }
}
static uintptr_t number_hash(id self, SEL cmd) { (void)cmd; return (uintptr_t)number_value(self); }
static BOOL number_equal(id self, SEL cmd, id other)
{
    (void)cmd;
    if (!other || !((compat_send1b)objc_msgSend)(other, sel_registerName("isKindOfClass:"), objc_getClass("NSNumber")))
        return 0;
    typedef int64_t (*value_fn)(id, SEL);
    return ((value_fn)objc_msgSend)(other, sel_registerName("longLongValue")) == number_value(self);
}
static long number_compare(id self, SEL cmd, id other)
{
    (void)cmd;
    typedef int64_t (*value_fn)(id, SEL);
    int64_t a = number_value(self), b = ((value_fn)objc_msgSend)(other, sel_registerName("longLongValue"));
    return a < b ? -1 : a > b;
}
static id number_description(id self, SEL cmd)
{
    char text[24];
    (void)cmd;
    int64_t v = number_value(self);
    unsigned n = 0, i = 0;
    uint64_t u = v < 0 ? -(uint64_t)v : (uint64_t)v;
    char digits[24];
    do { digits[i++] = '0'+(char)(u % 10); u /= 10; } while (u);
    if (v < 0) text[n++] = '-';
    while (i) text[n++] = digits[--i];
    text[n] = 0;
    return make_string(text);
}

#define METHOD(sel, types, imp) {sel, types, (IMP)(imp)}
static const struct compat_methods array_methods = {24, 2, {
    METHOD("count", "Q16@0:8", array_count), METHOD("objectAtIndex:", "@24@0:8Q16", array_object)}};
static const struct compat_methods dict_methods = {24, 3, {
    METHOD("count", "Q16@0:8", dict_count), METHOD("objectForKey:", "@24@0:8@16", dict_object),
    METHOD("keyEnumerator", "@16@0:8", dict_keys)}};
static const struct compat_methods number_methods = {24, 20, {
    METHOD("objCType", "r*16@0:8", number_type), METHOD("getValue:", "v24@0:8^v16", number_get),
    METHOD("longLongValue", "q16@0:8", number_long), METHOD("unsignedLongLongValue", "Q16@0:8", number_long),
    METHOD("longValue", "q16@0:8", number_long), METHOD("unsignedLongValue", "Q16@0:8", number_long),
    METHOD("integerValue", "q16@0:8", number_long), METHOD("unsignedIntegerValue", "Q16@0:8", number_long),
    METHOD("intValue", "i16@0:8", number_int), METHOD("unsignedIntValue", "I16@0:8", number_int),
    METHOD("shortValue", "s16@0:8", number_int), METHOD("unsignedShortValue", "S16@0:8", number_int),
    METHOD("charValue", "c16@0:8", number_int), METHOD("unsignedCharValue", "C16@0:8", number_int),
    METHOD("boolValue", "B16@0:8", number_bool), METHOD("doubleValue", "d16@0:8", number_double),
    METHOD("floatValue", "f16@0:8", number_float), METHOD("hash", "Q16@0:8", number_hash),
    METHOD("isEqual:", "B24@0:8@16", number_equal), METHOD("compare:", "q24@0:8@16", number_compare)}};
/* NSNumber's description is its own: a number prints as its decimal value. */
static const struct compat_methods number_text_methods = {24, 1, {METHOD("description", "@16@0:8", number_description)}};

extern struct compat_class compat_array_class __asm__("_OBJC_CLASS_$_NSConstantArray");
extern struct compat_class compat_array_meta __asm__("_OBJC_METACLASS_$_NSConstantArray");
extern struct compat_class compat_dict_class __asm__("_OBJC_CLASS_$_NSConstantDictionary");
extern struct compat_class compat_dict_meta __asm__("_OBJC_METACLASS_$_NSConstantDictionary");
extern struct compat_class compat_number_class __asm__("_OBJC_CLASS_$_NSConstantIntegerNumber");
extern struct compat_class compat_number_meta __asm__("_OBJC_METACLASS_$_NSConstantIntegerNumber");
extern struct compat_class compat_nsarray __asm__("_OBJC_CLASS_$_NSArray");
extern struct compat_class compat_nsarray_meta __asm__("_OBJC_METACLASS_$_NSArray");
extern struct compat_class compat_nsdict __asm__("_OBJC_CLASS_$_NSDictionary");
extern struct compat_class compat_nsdict_meta __asm__("_OBJC_METACLASS_$_NSDictionary");
extern struct compat_class compat_nsnumber __asm__("_OBJC_CLASS_$_NSNumber");
extern struct compat_class compat_nsnumber_meta __asm__("_OBJC_METACLASS_$_NSNumber");
extern struct compat_class compat_nsobject_meta __asm__("_OBJC_METACLASS_$_NSObject");

#define CONSTANT_CLASS(id_, name, size, methods, super, supermeta)                                      \
    static const struct compat_ro id_##_meta_ro = {1, 40, 40, 0, 0, name, 0, 0, 0, 0, 0};                     \
    static const struct compat_ro id_##_ro = {0, 8, size, 0, 0, name, methods, 0, 0, 0, 0};                   \
    struct compat_class compat_##id_##_class = {&compat_##id_##_meta, &super, 0, 0, (uintptr_t)&id_##_ro};     \
    struct compat_class compat_##id_##_meta = {&compat_nsobject_meta, &supermeta, 0, 0, (uintptr_t)&id_##_meta_ro}

CONSTANT_CLASS(array, "NSConstantArray", 24, &array_methods, compat_nsarray, compat_nsarray_meta);
CONSTANT_CLASS(dict, "NSConstantDictionary", 40, &dict_methods, compat_nsdict, compat_nsdict_meta);
CONSTANT_CLASS(number, "NSConstantIntegerNumber", 24, &number_methods, compat_nsnumber, compat_nsnumber_meta);

/* CoreFoundation's own constants (the objects themselves, not pointers to them) and the framework strings. */
uint8_t compat_cf_true[32] __asm__("___kCFBooleanTrue");
uint8_t compat_cf_false[32] __asm__("___kCFBooleanFalse");
uint8_t compat_array0[64] __asm__("___NSArray0__struct");
uint8_t compat_dict0[64] __asm__("___NSDictionary0__struct");
id compat_scene_background __asm__("_UISceneWillDeactivateNotification");
id compat_scene_foreground __asm__("_UISceneWillEnterForegroundNotification");
id compat_keychain __asm__("_kSecUseDataProtectionKeychain");
id compat_radio_nr __asm__("_CTRadioAccessTechnologyNR");
id compat_radio_nsa __asm__("_CTRadioAccessTechnologyNRNSA");
extern const void *kCFBooleanTrue, *kCFBooleanFalse;

__attribute__((constructor))
static void compat_install_constants(void)
{
    objc_readClassPair((Class)&compat_array_class, 0);
    objc_readClassPair((Class)&compat_dict_class, 0);
    objc_readClassPair((Class)&compat_number_class, 0);
    id empty_array = ((compat_send0)objc_msgSend)(objc_getClass("NSArray"), sel_registerName("array"));
    id empty_dict = ((compat_send0)objc_msgSend)(objc_getClass("NSDictionary"), sel_registerName("dictionary"));
    memcpy(compat_array0, empty_array, sizeof compat_array0);
    memcpy(compat_dict0, empty_dict, sizeof compat_dict0);
    memcpy(compat_cf_true, kCFBooleanTrue, sizeof compat_cf_true);
    memcpy(compat_cf_false, kCFBooleanFalse, sizeof compat_cf_false);
    compat_scene_background = make_string("UISceneWillDeactivateNotification");
    compat_scene_foreground = make_string("UISceneWillEnterForegroundNotification");
    compat_keychain = make_string("kSecUseDataProtectionKeychain");
    compat_radio_nr = make_string("CTRadioAccessTechnologyNR");
    compat_radio_nsa = make_string("CTRadioAccessTechnologyNRNSA");
}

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
        METHOD(texture_class, "iosurface", answer_zero, "^v16@0:8");
        METHOD(texture_class, "parentTexture", answer_zero, "@16@0:8");
        METHOD(texture_class, "buffer", answer_zero, "@16@0:8");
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
struct function { unsigned long library; id library_object; id name; unsigned long type; struct ios_metal_air air; struct ios_metal_constants constants; };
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

/* The function constants arrive in an MTLFunctionConstantValues, which keeps them for lunaConstants. */
static id library_new_function_constants(id self, SEL cmd, id name, id values, id *error)
{
    id object = library_new_function(self, cmd, name);
    if (error) *error = 0;
    if (object && values) ((struct function *)state(object))->constants = *(const struct ios_metal_constants *)ask_id(values, "lunaConstants");
    return object;
}

static id make_library(const void *bytes, size_t size, id entries)
{
    if (!bytes || !size) return 0;
    if (!library_class) {
        library_class = define_class("LunaMTLLibrary", "MTLLibrary");
        METHOD(library_class, "functionNames", library_names, "@16@0:8");
        METHOD(library_class, "newFunctionWithName:", library_new_function, "@24@0:8@16");
        METHOD(library_class, "newFunctionWithName:constantValues:error:", library_new_function_constants, "@40@0:8@16@24^@32");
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

/* A metallib: a header, then the function list; every function carries its AIR module. */
static id library_from_bytes(const uint8_t *bytes, size_t size)
{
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

static id device_new_default_library(id self, SEL cmd)
{
    (void)self; (void)cmd;
    id bundle = ask_id(objc_getClass("NSBundle"), "mainBundle");
    id path = ((metal_object_pair)objc_msgSend)(bundle, SEL_("pathForResource:ofType:"), make_string("default"), make_string("metallib"));
    if (!path) return 0;
    id data = ((metal_object_arg)objc_msgSend)(objc_getClass("NSData"), SEL_("dataWithContentsOfFile:"), path);
    return library_from_bytes(ask_id(data, "bytes"), ask_ulong(data, "length"));
}

extern id dispatch_data_create_map(id data, const void **buffer, size_t *size);
static id device_new_library_with_data(id self, SEL cmd, id data, id *error)
{
    (void)self; (void)cmd;
    const void *bytes = 0;
    size_t size = 0;
    if (error) *error = 0;
    if (!data || !dispatch_data_create_map(data, &bytes, &size)) return 0;
    return library_from_bytes(bytes, size);
}

/* MTLRenderPipelineState and MTLDepthStencilState. */
struct pipeline { unsigned long id; };
static Class pipeline_class, depthstencil_class;
DEFINE_RELEASE(pipeline, MTL_KIND_PIPELINE)
DEFINE_RELEASE(depthstencil, MTL_KIND_DEPTHSTENCIL)

static void copy_function(id function, unsigned long *library, char *name, struct ios_metal_air *air,
                          struct ios_metal_constants *constants)
{
    if (!function) { *library = 0; name[0] = 0; return; }
    struct function *f = state(function);
    *constants = f->constants;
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
    copy_function(ask_id(descriptor, "vertexFunction"), &vertex_library, p->vertex_name, &p->vertex_air, &p->vertex_constants);
    copy_function(ask_id(descriptor, "fragmentFunction"), &fragment_library, p->fragment_name, &p->fragment_air, &p->fragment_constants);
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
    const size_t limit = SIZE_MAX / sizeof *s->words;
    if (n > limit - s->count) return 0;
    size_t needed = s->count + n;
    if (needed > s->capacity) {
        size_t capacity = s->capacity ? s->capacity : 128;
        while (capacity < needed) capacity = capacity > limit / 2 ? needed : capacity * 2;
        unsigned long *words = realloc(s->words, capacity * sizeof *words);
        if (!words) return 0;
        s->words = words;
        s->capacity = capacity;
    }
    unsigned long *out = s->words + s->count;
    s->count += n;
    return out;
}

#define EMIT(s, ...) do { \
    const unsigned long words_[] = {__VA_ARGS__}; \
    unsigned long *out_ = stream_reserve((s), sizeof words_ / sizeof *words_); \
    if (out_) __builtin_memcpy(out_, words_, sizeof words_); \
} while (0)

static unsigned long double_bits(double v)
{
    union { double d; unsigned long u; } c = {v};
    return c.u;
}

/* MTLCommandBuffer and MTLCommandQueue. */
struct handlers {
    struct block *first, **items;
    size_t count, capacity;
};

struct command_buffer {
    struct stream stream;
    id drawable;
    struct handlers completed, scheduled;
    unsigned long status;
};
static Class command_buffer_class, queue_class, render_class, blit_class;

static void handlers_add(struct handlers *list, struct block *handler)
{
    if (!list->count) {
        list->items = &list->first;
        list->capacity = 1;
    } else if (list->count == list->capacity) {
        size_t cap = list->capacity * 2;
        struct block **items = realloc(list->capacity == 1 ? 0 : list->items, cap * sizeof *items);
        if (!items) return;
        if (list->capacity == 1) items[0] = list->first;
        list->items = items;
        list->capacity = cap;
    }
    list->items[list->count++] = _Block_copy(handler);
}

static void command_buffer_add_completed(id self, SEL cmd, struct block *handler)
{
    (void)cmd;
    struct command_buffer *c = state(self);
    handlers_add(&c->completed, handler);
}

static void command_buffer_add_scheduled(id self, SEL cmd, struct block *handler)
{
    (void)cmd;
    struct command_buffer *c = state(self);
    handlers_add(&c->scheduled, handler);
}

static void handlers_finish(struct handlers *list, id sender)
{
    for (size_t i = 0; i < list->count; ++i) {
        struct block *h = list->items[i];
        if (sender && h && h->invoke) h->invoke(h, sender);
        _Block_release(h);
    }
    if (list->capacity > 1) free(list->items);
    *list = (struct handlers){0};
}

static void command_buffer_clear(struct command_buffer *c, id sender)
{
    handlers_finish(&c->scheduled, sender);
    handlers_finish(&c->completed, sender);
    free(c->stream.words);
    c->stream = (struct stream){0};
    if (c->drawable) { ask_id(c->drawable, "release"); c->drawable = 0; }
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
    command_buffer_clear(c, self);
}

static unsigned long command_buffer_status(id self, SEL cmd)
{
    (void)cmd;
    return ((struct command_buffer *)state(self))->status;
}

static void command_buffer_dealloc(id self, SEL cmd)
{
    (void)cmd;
    command_buffer_clear(state(self), 0);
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
static void set_resources(id self, unsigned long op, unsigned long stage, id const *objects, struct nsrange r)
{
    if (!r.length || r.length > SIZE_MAX / 4) return;
    unsigned long *out = stream_reserve(encoder_stream(self), 4 * r.length);
    if (!out) return;
    for (unsigned long i = 0; i < r.length; ++i) {
        *out++ = op;
        *out++ = stage;
        *out++ = r.location + i;
        *out++ = resource_id(objects[i]);
    }
}
static void render_set_fragment_textures(id self, SEL cmd, id const *textures, struct nsrange r)
{ (void)cmd; set_resources(self, MC_TEXTURE, 1, textures, r); }
static void render_set_vertex_textures(id self, SEL cmd, id const *textures, struct nsrange r)
{ (void)cmd; set_resources(self, MC_TEXTURE, 0, textures, r); }
static void render_set_fragment_samplers(id self, SEL cmd, id const *samplers, struct nsrange r)
{ (void)cmd; set_resources(self, MC_SAMPLER, 1, samplers, r); }
static void render_set_vertex_samplers(id self, SEL cmd, id const *samplers, struct nsrange r)
{ (void)cmd; set_resources(self, MC_SAMPLER, 0, samplers, r); }

static void set_bytes(id self, unsigned long stage, const void *bytes, unsigned long length, unsigned long index)
{
    struct stream *s = encoder_stream(self);
    unsigned long words = length / 8 + (length % 8 != 0);
    unsigned long *out = stream_reserve(s, 4 + words);
    if (!out) return;
    out[0] = MC_BYTES; out[1] = stage; out[2] = index; out[3] = length;
    if (length % 8) out[3 + words] = 0;
    if (length) memcpy(out + 4, bytes, length);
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
    return set >= 0 && set <= 16;                      /* every iOS feature set up to GPUFamily5; the macOS sets are not */
}

static BOOL device_supports_family(id self, SEL cmd, long family)
{
    (void)self; (void)cmd;
    return (family >= 1001 && family <= 1007) || (family >= 3001 && family <= 3003); /* Apple1-7, Common1-3 */
}

static unsigned long device_max_buffer_length(id self, SEL cmd) { (void)self; (void)cmd; return 256ul << 20; }
static BOOL device_yes(id self, SEL cmd) { (void)self; (void)cmd; return 1; }
static BOOL device_no(id self, SEL cmd) { (void)self; (void)cmd; return 0; }

static BOOL device_supports_sample_count(id self, SEL cmd, unsigned long count)
{
    (void)self; (void)cmd;
    return count == 1 || count == 2 || count == 4; /* A7 resolves up to four samples */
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

/*
 * The Metal descriptor objects. An app (or MetalANGLE) builds its textures, passes and pipelines by filling in
 * descriptor objects: plain property bags. Each class below is a table of properties; the getter and setter of a
 * property are the shared accessors for its kind, which find their property from the selector they were sent.
 * An object keeps its properties in 8-byte slots after the isa; object properties are retained, and a property
 * marked with a child class is created with the object (colorAttachments, depthAttachment, ...).
 */
extern int class_addIvar(Class, const char *, size_t, unsigned char, const char *);
extern Class class_getSuperclass(Class);

enum { K_OBJ, K_BOOL, K_U32, K_U64, K_F32, K_F64, K_CLEAR };

struct prop {
    const char *name;
    unsigned char kind;
    unsigned char slot;
    unsigned long dflt;                  /* default bits for a scalar */
    const char *child;                   /* class of the object created with the descriptor */
    SEL get, get_alt, set;
};

#define F32_BITS_MAX 0x7f7fffffUL        /* FLT_MAX */
#define F64_ONE 0x3ff0000000000000UL

#define MAX_DESC_PROPS 24
struct desc {
    const char *name;
    Class cls;
    unsigned nprops, slots;
    struct prop props[MAX_DESC_PROPS];
    const char *element;                 /* an array class: the class of its elements */
};

#define STATE_OFFSET 8                   /* the slots follow the isa */
#define ARRAY_LENGTH 32

static struct desc descs[32];
static unsigned desc_count;

static unsigned long *slots_of(id self) { return (unsigned long *)((char *)self + STATE_OFFSET); }

static struct desc *desc_of(id self)
{
    Class cls = object_getClass(self);
    for (unsigned i = 0; i < desc_count; i++)
        if (descs[i].cls == cls) return &descs[i];
    return 0;
}

static struct prop *prop_for(id self, SEL cmd)
{
    struct desc *d = desc_of(self);
    if (!d) return 0;
    for (unsigned i = 0; i < d->nprops; i++)
        if (d->props[i].get == cmd || d->props[i].get_alt == cmd || d->props[i].set == cmd) return &d->props[i];
    return 0;
}

static void release_object(id object) { if (object) ask_id(object, "release"); }

/* Getters and setters, one pair per kind. A slot holds the value in its low bytes. */
static id get_obj(id self, SEL cmd) { struct prop *p = prop_for(self, cmd); return p ? (id)slots_of(self)[p->slot] : 0; }
static void set_obj(id self, SEL cmd, id value)
{
    struct prop *p = prop_for(self, cmd);
    if (!p) return;
    retain(value);
    release_object((id)slots_of(self)[p->slot]);
    slots_of(self)[p->slot] = (unsigned long)value;
}
static BOOL get_bool(id self, SEL cmd) { struct prop *p = prop_for(self, cmd); return p ? (BOOL)(slots_of(self)[p->slot] != 0) : 0; }
static void set_bool(id self, SEL cmd, BOOL value) { struct prop *p = prop_for(self, cmd); if (p) slots_of(self)[p->slot] = value != 0; }
static unsigned get_u32(id self, SEL cmd) { struct prop *p = prop_for(self, cmd); return p ? (unsigned)slots_of(self)[p->slot] : 0; }
static void set_u32(id self, SEL cmd, unsigned value) { struct prop *p = prop_for(self, cmd); if (p) slots_of(self)[p->slot] = value; }
static unsigned long get_u64(id self, SEL cmd)
{
    struct prop *p = prop_for(self, cmd);
    return p ? slots_of(self)[p->slot] : 0;
}
static void set_u64(id self, SEL cmd, unsigned long value) { struct prop *p = prop_for(self, cmd); if (p) slots_of(self)[p->slot] = value; }
static float get_f32(id self, SEL cmd)
{
    struct prop *p = prop_for(self, cmd);
    float v = 0;
    if (p) memcpy(&v, &slots_of(self)[p->slot], 4);
    return v;
}
static void set_f32(id self, SEL cmd, float value) { struct prop *p = prop_for(self, cmd); if (p) { slots_of(self)[p->slot] = 0; memcpy(&slots_of(self)[p->slot], &value, 4); } }
static double get_f64(id self, SEL cmd)
{
    struct prop *p = prop_for(self, cmd);
    double v = 0;
    if (p) memcpy(&v, &slots_of(self)[p->slot], 8);
    return v;
}
static void set_f64(id self, SEL cmd, double value) { struct prop *p = prop_for(self, cmd); if (p) memcpy(&slots_of(self)[p->slot], &value, 8); }
struct clear_color { double red, green, blue, alpha; };
static struct clear_color get_clear(id self, SEL cmd)
{
    struct prop *p = prop_for(self, cmd);
    struct clear_color c = {0, 0, 0, 0};
    if (p) memcpy(&c, &slots_of(self)[p->slot], sizeof c);
    return c;
}
static void set_clear(id self, SEL cmd, struct clear_color value) { struct prop *p = prop_for(self, cmd); if (p) memcpy(&slots_of(self)[p->slot], &value, sizeof value); }

static id new_instance(const char *class_name)
{
    id cls = objc_getClass(class_name);
    return cls ? ask_id(ask_id(cls, "alloc"), "init") : 0;
}

/* -init: scalar defaults, and the children a descriptor owns. */
static id desc_init(id self, SEL cmd)
{
    (void)cmd;
    struct desc *d = desc_of(self);
    unsigned long *s = slots_of(self);
    for (unsigned i = 0; d && i < d->nprops; i++) {
        struct prop *p = &d->props[i];
        if (p->kind == K_OBJ && p->child) s[p->slot] = (unsigned long)new_instance(p->child);
        else if (p->kind == K_CLEAR) { struct clear_color c = {0, 0, 0, 1}; memcpy(&s[p->slot], &c, sizeof c); }
        else if (p->kind != K_OBJ) s[p->slot] = p->dflt;
    }
    return self;
}

static void desc_dealloc(id self, SEL cmd)
{
    struct desc *d = desc_of(self);
    unsigned long *s = slots_of(self);
    for (unsigned i = 0; d && i < d->nprops; i++)
        if (d->props[i].kind == K_OBJ) release_object((id)s[d->props[i].slot]);
    struct objc_super sup = {self, class_getSuperclass(object_getClass(self))};
    if (!sup.super_class) sup.super_class = objc_getClass("NSObject");   /* a class the app only names has no superclass */
    objc_msgSendSuper(&sup, cmd);
}

/* -reset: back to the state -init left it in. */
static void desc_reset(id self, SEL cmd)
{
    struct desc *d = desc_of(self);
    unsigned long *s = slots_of(self);
    for (unsigned i = 0; d && i < d->nprops; i++)
        if (d->props[i].kind == K_OBJ) { release_object((id)s[d->props[i].slot]); s[d->props[i].slot] = 0; }
    desc_init(self, cmd);
}

static id desc_copy(id self, SEL cmd)
{
    (void)cmd;
    struct desc *d = desc_of(self);
    id copy = ask_id(ask_id((id)object_getClass(self), "alloc"), "init");
    unsigned long *from = slots_of(self), *to = slots_of(copy);
    for (unsigned i = 0; d && i < d->nprops; i++) {
        struct prop *p = &d->props[i];
        unsigned n = p->kind == K_CLEAR ? 4 : 1;
        if (p->kind == K_OBJ) {
            id value = (id)from[p->slot];
            id duplicate = !value ? 0 : p->child ? ask_id(value, "copy") : retain(value);
            release_object((id)to[p->slot]);
            to[p->slot] = (unsigned long)duplicate;
        } else for (unsigned k = 0; k < n; k++) to[p->slot + k] = from[p->slot + k];
    }
    return copy;
}
static id desc_copy_with_zone(id self, SEL cmd, void *zone) { (void)zone; return desc_copy(self, cmd); }

static id factory_plain(id cls, SEL cmd)               /* +renderPassDescriptor, +vertexDescriptor, ... */
{
    (void)cmd;
    return ask_id(ask_id(ask_id(cls, "alloc"), "init"), "autorelease");
}

/* An array of descriptors (colorAttachments, attributes, ...): the elements appear when first asked for. */
static id array_at(id self, SEL cmd, unsigned long index)
{
    (void)cmd;
    struct desc *d = desc_of(self);
    if (!d || index >= ARRAY_LENGTH) return 0;
    unsigned long *s = slots_of(self);
    if (!s[index]) s[index] = (unsigned long)new_instance(d->element);
    return (id)s[index];
}
static void array_set(id self, SEL cmd, id value, unsigned long index)
{
    (void)cmd;
    if (index >= ARRAY_LENGTH) return;
    unsigned long *s = slots_of(self);
    retain(value);
    release_object((id)s[index]);
    s[index] = (unsigned long)value;
}
static void array_dealloc(id self, SEL cmd)
{
    unsigned long *s = slots_of(self);
    for (unsigned i = 0; i < ARRAY_LENGTH; i++) release_object((id)s[i]);
    struct objc_super sup = {self, class_getSuperclass(object_getClass(self))};
    if (!sup.super_class) sup.super_class = objc_getClass("NSObject");
    objc_msgSendSuper(&sup, cmd);
}
static id array_copy(id self, SEL cmd)
{
    (void)cmd;
    id copy = ask_id(ask_id((id)object_getClass(self), "alloc"), "init");
    unsigned long *from = slots_of(self), *to = slots_of(copy);
    for (unsigned i = 0; i < ARRAY_LENGTH; i++) to[i] = from[i] ? (unsigned long)ask_id((id)from[i], "copy") : 0;
    return copy;
}
static id array_copy_with_zone(id self, SEL cmd, void *zone) { (void)zone; return array_copy(self, cmd); }
static id array_init(id self, SEL cmd) { (void)cmd; return self; }

/* Registration. */
static void make_selector_names(struct prop *p, int is_bool)
{
    char name[96], set[96];
    unsigned long n = length(p->name);
    memcpy(set, "set", 3);
    memcpy(set + 3, p->name, n);
    if (set[3] >= 'a' && set[3] <= 'z') set[3] -= 32;
    set[3 + n] = ':';
    set[4 + n] = 0;
    p->set = sel_registerName(set);
    p->get = sel_registerName(p->name);
    p->get_alt = 0;
    if (is_bool) {                                       /* isBlendingEnabled for blendingEnabled */
        memcpy(name, "is", 2);
        memcpy(name + 2, p->name, n + 1);
        if (name[2] >= 'a' && name[2] <= 'z') name[2] -= 32;
        p->get_alt = sel_registerName(name);
    }
}

static struct desc *add_desc(const char *name)
{
    Class cls = objc_getClass(name);
    if (!cls || desc_count == sizeof descs / sizeof *descs) return 0;     /* the app never names the class */
    struct desc *d = &descs[desc_count++];
    memset(d, 0, sizeof *d);
    d->name = name;
    d->cls = cls;
    return d;
}

static void add_prop(struct desc *d, const char *name, unsigned char kind, unsigned long dflt, const char *child)
{
    if (!d || d->nprops == MAX_DESC_PROPS) return;
    struct prop *p = &d->props[d->nprops++];
    p->name = name;
    p->kind = kind;
    p->slot = d->slots;
    p->dflt = dflt;
    p->child = child;
    d->slots += kind == K_CLEAR ? 4 : 1;
    make_selector_names(p, kind == K_BOOL);
}

/* Another name for the property most recently added (rasterSampleCount for sampleCount). */
static void add_alias(struct desc *d, const char *name)
{
    if (!d || d->nprops == MAX_DESC_PROPS) return;
    struct prop *last = &d->props[d->nprops - 1], *p = &d->props[d->nprops++];
    *p = *last;
    p->name = name;
    make_selector_names(p, last->kind == K_BOOL);
    p->slot = last->slot;
}

static void install_accessors(struct desc *d)
{
    Class cls = d->cls;
    for (unsigned i = 0; i < d->nprops; i++) {
        struct prop *p = &d->props[i];
        IMP get = 0, set = 0;
        const char *get_types = "@16@0:8", *set_types = "v24@0:8@16";
        switch (p->kind) {
        case K_OBJ: get = (IMP)get_obj; set = (IMP)set_obj; break;
        case K_BOOL: get = (IMP)get_bool; set = (IMP)set_bool; get_types = "B16@0:8"; set_types = "v20@0:8B16"; break;
        case K_U32: get = (IMP)get_u32; set = (IMP)set_u32; get_types = "I16@0:8"; set_types = "v20@0:8I16"; break;
        case K_U64: get = (IMP)get_u64; set = (IMP)set_u64; get_types = "Q16@0:8"; set_types = "v24@0:8Q16"; break;
        case K_F32: get = (IMP)get_f32; set = (IMP)set_f32; get_types = "f16@0:8"; set_types = "v20@0:8f16"; break;
        case K_F64: get = (IMP)get_f64; set = (IMP)set_f64; get_types = "d16@0:8"; set_types = "v24@0:8d16"; break;
        case K_CLEAR: get = (IMP)get_clear; set = (IMP)set_clear; get_types = "{?=dddd}16@0:8"; set_types = "v48@0:8{?=dddd}16"; break;
        }
        class_replaceMethod(cls, p->get, get, get_types);
        if (p->get_alt) class_replaceMethod(cls, p->get_alt, get, get_types);
        class_replaceMethod(cls, p->set, set, set_types);
    }
    class_addIvar(cls, "_properties", (size_t)d->slots * 8, 3, "?");
    class_replaceMethod(cls, sel_registerName("init"), (IMP)desc_init, "@16@0:8");
    class_replaceMethod(cls, sel_registerName("dealloc"), (IMP)desc_dealloc, "v16@0:8");
    class_replaceMethod(cls, sel_registerName("reset"), (IMP)desc_reset, "v16@0:8");
    class_replaceMethod(cls, sel_registerName("copy"), (IMP)desc_copy, "@16@0:8");
    class_replaceMethod(cls, sel_registerName("copyWithZone:"), (IMP)desc_copy_with_zone, "@24@0:8^v16");
}

static void install_array(const char *name, const char *element)
{
    struct desc *d = add_desc(name);
    if (!d) return;
    d->element = element;
    class_addIvar(d->cls, "_elements", ARRAY_LENGTH * 8, 3, "?");
    class_replaceMethod(d->cls, sel_registerName("init"), (IMP)array_init, "@16@0:8");
    class_replaceMethod(d->cls, sel_registerName("objectAtIndexedSubscript:"), (IMP)array_at, "@24@0:8Q16");
    class_replaceMethod(d->cls, sel_registerName("setObject:atIndexedSubscript:"), (IMP)array_set, "v32@0:8@16Q24");
    class_replaceMethod(d->cls, sel_registerName("dealloc"), (IMP)array_dealloc, "v16@0:8");
    class_replaceMethod(d->cls, sel_registerName("copy"), (IMP)array_copy, "@16@0:8");
    class_replaceMethod(d->cls, sel_registerName("copyWithZone:"), (IMP)array_copy_with_zone, "@24@0:8^v16");
}

/* +texture2DDescriptorWithPixelFormat:width:height:mipmapped: and +textureCubeDescriptorWithPixelFormat:size:mipmapped: */
static unsigned long mip_levels(unsigned long width, unsigned long height)
{
    unsigned long largest = width > height ? width : height, levels = 1;
    while (largest > 1) { largest >>= 1; levels++; }
    return levels;
}
static id texture_descriptor(id cls, unsigned long type, unsigned long format, unsigned long width, unsigned long height, BOOL mipmapped)
{
    id d = factory_plain(cls, 0);
    typedef void (*set_u)(id, SEL, unsigned long);
    set_u set = (set_u)objc_msgSend;
    set(d, sel_registerName("setTextureType:"), type);
    set(d, sel_registerName("setPixelFormat:"), format);
    set(d, sel_registerName("setWidth:"), width);
    set(d, sel_registerName("setHeight:"), height);
    set(d, sel_registerName("setMipmapLevelCount:"), mipmapped ? mip_levels(width, height) : 1);
    return d;
}
static id factory_texture_2d(id cls, SEL cmd, unsigned long format, unsigned long width, unsigned long height, BOOL mipmapped)
{
    (void)cmd;
    return texture_descriptor(cls, 2 /* MTLTextureType2D */, format, width, height, mipmapped);
}
static id factory_texture_cube(id cls, SEL cmd, unsigned long format, unsigned long size, BOOL mipmapped)
{
    (void)cmd;
    return texture_descriptor(cls, 5 /* MTLTextureTypeCube */, format, size, size, mipmapped);
}

/* MTLFunctionConstantValues: the values a specialised function is built with, kept as-is. */
static void constants_ignore(id self, SEL cmd) { (void)self; (void)cmd; }
static struct ios_metal_constants *constants_of(id self) { return (struct ios_metal_constants *)slots_of(self); }
static void constants_set(id self, SEL cmd, const void *value, unsigned long type, unsigned long index)
{
    (void)cmd;
    struct ios_metal_constants *c = constants_of(self);
    unsigned i = 0;
    while (i < c->count && c->item[i].index != index) i++;
    if (i == c->count) {
        if (c->count == IOS_METAL_CONSTANTS) return;
        c->count++;
    }
    c->item[i].index = (uint32_t)index;
    c->item[i].type = (uint32_t)type;
    c->item[i].value = 0;
    memcpy(&c->item[i].value, value, type == 53 /* MTLDataTypeBool */ ? 1 : 4);
}
static void constants_reset(id self, SEL cmd) { (void)cmd; constants_of(self)->count = 0; }
static void *constants_pointer(id self, SEL cmd) { (void)cmd; return constants_of(self); }

#define U(name, dflt) add_prop(d, name, K_U64, dflt, 0)
#define OBJ(name) add_prop(d, name, K_OBJ, 0, 0)
#define CHILD(name, cls) add_prop(d, name, K_OBJ, 0, cls)
#define BL(name, dflt) add_prop(d, name, K_BOOL, dflt, 0)

static void attachment_base(struct desc *d)
{
    OBJ("texture"); U("level", 0); U("slice", 0); U("depthPlane", 0);
    OBJ("resolveTexture"); U("resolveLevel", 0); U("resolveSlice", 0); U("resolveDepthPlane", 0);
    U("loadAction", 0); U("storeAction", 0); U("storeActionOptions", 0);
}

static void install_descriptors(void)
{
    static int done;
    if (done) return;
    done = 1;
    struct desc *d;

    d = add_desc("MTLTextureDescriptor");
    if (d) {
        U("textureType", 2); U("pixelFormat", 0); U("width", 1); U("height", 1); U("depth", 1);
        U("mipmapLevelCount", 1); U("sampleCount", 1); U("arrayLength", 1); U("resourceOptions", 0);
        U("cpuCacheMode", 0); U("storageMode", 0); U("hazardTrackingMode", 0); U("usage", 1);
        add_prop(d, "swizzle", K_U32, 0x05040302, 0); BL("allowGPUOptimizedContents", 1);
        install_accessors(d);
        class_replaceMethod(object_getClass(d->cls), sel_registerName("texture2DDescriptorWithPixelFormat:width:height:mipmapped:"),
                            (IMP)factory_texture_2d, "@40@0:8Q16Q24Q32B40");
        class_replaceMethod(object_getClass(d->cls), sel_registerName("textureCubeDescriptorWithPixelFormat:size:mipmapped:"),
                            (IMP)factory_texture_cube, "@32@0:8Q16Q24B32");
    }
    d = add_desc("MTLSamplerDescriptor");
    if (d) {
        U("minFilter", 0); U("magFilter", 0); U("mipFilter", 0);
        U("sAddressMode", 0); U("tAddressMode", 0); U("rAddressMode", 0);
        U("maxAnisotropy", 1); U("borderColor", 0); BL("normalizedCoordinates", 1);
        add_prop(d, "lodMinClamp", K_F32, 0, 0); add_prop(d, "lodMaxClamp", K_F32, F32_BITS_MAX, 0);
        BL("lodAverage", 0); U("compareFunction", 0); BL("supportArgumentBuffers", 0); OBJ("label");
        install_accessors(d);
    }
    install_array("MTLRenderPassColorAttachmentDescriptorArray", "MTLRenderPassColorAttachmentDescriptor");
    d = add_desc("MTLRenderPassColorAttachmentDescriptor");
    if (d) { attachment_base(d); add_prop(d, "clearColor", K_CLEAR, 0, 0); install_accessors(d); }
    d = add_desc("MTLRenderPassDepthAttachmentDescriptor");
    if (d) { attachment_base(d); add_prop(d, "clearDepth", K_F64, F64_ONE, 0); U("depthResolveFilter", 0); install_accessors(d); }
    d = add_desc("MTLRenderPassStencilAttachmentDescriptor");
    if (d) { attachment_base(d); add_prop(d, "clearStencil", K_U32, 0, 0); U("stencilResolveFilter", 0); install_accessors(d); }
    d = add_desc("MTLRenderPassDescriptor");
    if (d) {
        CHILD("colorAttachments", "MTLRenderPassColorAttachmentDescriptorArray");
        CHILD("depthAttachment", "MTLRenderPassDepthAttachmentDescriptor");
        CHILD("stencilAttachment", "MTLRenderPassStencilAttachmentDescriptor");
        OBJ("visibilityResultBuffer"); U("renderTargetArrayLength", 0); U("renderTargetWidth", 0); U("renderTargetHeight", 0);
        U("defaultRasterSampleCount", 0); OBJ("rasterizationRateMap");
        install_accessors(d);
        class_replaceMethod(object_getClass(d->cls), sel_registerName("renderPassDescriptor"), (IMP)factory_plain, "@16@0:8");
    }
    install_array("MTLRenderPipelineColorAttachmentDescriptorArray", "MTLRenderPipelineColorAttachmentDescriptor");
    d = add_desc("MTLRenderPipelineColorAttachmentDescriptor");
    if (d) {
        U("pixelFormat", 0); BL("blendingEnabled", 0);
        U("sourceRGBBlendFactor", 1); U("destinationRGBBlendFactor", 0); U("rgbBlendOperation", 0);
        U("sourceAlphaBlendFactor", 1); U("destinationAlphaBlendFactor", 0); U("alphaBlendOperation", 0);
        U("writeMask", 15);
        install_accessors(d);
    }
    install_array("MTLVertexAttributeDescriptorArray", "MTLVertexAttributeDescriptor");
    d = add_desc("MTLVertexAttributeDescriptor");
    if (d) { U("format", 0); U("offset", 0); U("bufferIndex", 0); install_accessors(d); }
    install_array("MTLVertexBufferLayoutDescriptorArray", "MTLVertexBufferLayoutDescriptor");
    d = add_desc("MTLVertexBufferLayoutDescriptor");
    if (d) { U("stride", 0); U("stepFunction", 1); U("stepRate", 1); install_accessors(d); }
    d = add_desc("MTLVertexDescriptor");
    if (d) {
        CHILD("attributes", "MTLVertexAttributeDescriptorArray");
        CHILD("layouts", "MTLVertexBufferLayoutDescriptorArray");
        install_accessors(d);
        class_replaceMethod(object_getClass(d->cls), sel_registerName("vertexDescriptor"), (IMP)factory_plain, "@16@0:8");
    }
    install_array("MTLPipelineBufferDescriptorArray", "MTLPipelineBufferDescriptor");
    d = add_desc("MTLPipelineBufferDescriptor");
    if (d) { U("mutability", 0); install_accessors(d); }
    d = add_desc("MTLRenderPipelineDescriptor");
    if (d) {
        OBJ("label"); OBJ("vertexFunction"); OBJ("fragmentFunction"); OBJ("vertexDescriptor");
        CHILD("colorAttachments", "MTLRenderPipelineColorAttachmentDescriptorArray");
        CHILD("vertexBuffers", "MTLPipelineBufferDescriptorArray");
        CHILD("fragmentBuffers", "MTLPipelineBufferDescriptorArray");
        U("depthAttachmentPixelFormat", 0); U("stencilAttachmentPixelFormat", 0);
        U("sampleCount", 1); add_alias(d, "rasterSampleCount");
        BL("alphaToCoverageEnabled", 0); BL("alphaToOneEnabled", 0); BL("rasterizationEnabled", 1);
        U("inputPrimitiveTopology", 0); BL("supportIndirectCommandBuffers", 0); OBJ("binaryArchives");
        install_accessors(d);
    }
    d = add_desc("MTLStencilDescriptor");
    if (d) {
        U("stencilCompareFunction", 7); U("stencilFailureOperation", 0); U("depthFailureOperation", 0);
        U("depthStencilPassOperation", 0);
        add_prop(d, "readMask", K_U32, 0xffffffffUL, 0); add_prop(d, "writeMask", K_U32, 0xffffffffUL, 0);
        install_accessors(d);
    }
    d = add_desc("MTLDepthStencilDescriptor");
    if (d) {
        U("depthCompareFunction", 7); BL("depthWriteEnabled", 0);
        CHILD("frontFaceStencil", "MTLStencilDescriptor"); CHILD("backFaceStencil", "MTLStencilDescriptor"); OBJ("label");
        install_accessors(d);
    }
    d = add_desc("MTLCompileOptions");
    if (d) {
        OBJ("preprocessorMacros"); BL("fastMathEnabled", 1); U("languageVersion", 0x10000 | 2);
        BL("preserveInvariance", 0); U("libraryType", 0); OBJ("installName");
        install_accessors(d);
    }
    d = add_desc("MTLFunctionConstantValues");
    if (d) {
        d->slots = (sizeof(struct ios_metal_constants) + 7) / 8;
        install_accessors(d);
        class_replaceMethod(d->cls, sel_registerName("setConstantValue:type:atIndex:"), (IMP)constants_set, "v36@0:8r^v16Q24Q32");
        class_replaceMethod(d->cls, sel_registerName("setConstantValue:type:withName:"), (IMP)constants_ignore, "v40@0:8r^v16Q24@32");
        class_replaceMethod(d->cls, sel_registerName("reset"), (IMP)constants_reset, "v16@0:8");
        class_replaceMethod(d->cls, sel_registerName("lunaConstants"), (IMP)constants_pointer, "^v16@0:8");
    }
}
#undef U
#undef OBJ
#undef CHILD
#undef BL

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
    METHOD(cls, "maxBufferLength", device_max_buffer_length, "Q16@0:8");
    METHOD(cls, "supports32BitFloatFiltering", device_yes, "B16@0:8");     /* the host GL filters float textures */
    METHOD(cls, "supports32BitMSAA", device_no, "B16@0:8");
    METHOD(cls, "supportsPullModelInterpolation", device_no, "B16@0:8");
    METHOD(cls, "isDepth24Stencil8PixelFormatSupported", device_no, "B16@0:8");
    METHOD(cls, "isLowPower", device_no, "B16@0:8");
    METHOD(cls, "isHeadless", device_no, "B16@0:8");
    METHOD(cls, "supportsFamily:", device_supports_family, "B24@0:8q16");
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
    METHOD(cls, "newLibraryWithData:error:", device_new_library_with_data, "@32@0:8@16^@24");
    METHOD(cls, "newLibraryWithSource:options:error:", device_new_library_with_source, "@40@0:8@16@24^@32");
    METHOD(cls, "newRenderPipelineStateWithDescriptor:error:", device_new_pipeline, "@32@0:8@16^@24");
    METHOD(cls, "newRenderPipelineStateWithDescriptor:options:reflection:error:", device_new_pipeline, "@48@0:8@16Q24^@32^@40");
    METHOD(cls, "newDepthStencilStateWithDescriptor:", device_new_depthstencil, "@24@0:8@16");
    objc_registerClassPair(cls);
    device_object = make_object(cls, 0);
    install_descriptors();
    install_layer();
    say("device created", 0);
    return retain(device_object);
}

extern id MTLCreateSystemDefaultDevice(void);

struct interpose { const void *replacement, *replacee; };

__attribute__((used, section("__DATA,__interpose")))
static const struct interpose interpose_default_device = {(const void *)host_default_device,
                                                          (const void *)MTLCreateSystemDefaultDevice};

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

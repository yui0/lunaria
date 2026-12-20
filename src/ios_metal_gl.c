/*
 * Copyright © 2026 Yuichiro Nakada / Project Lunaria
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

/*
 * Host renderer for the iOS guest's Metal objects (see ios_metal.h and ios_metal.c).
 *
 * The guest records Metal work and this file runs it on OpenGL ES 3.2. One thread owns the GL context;
 * every request is handed to it and waited for, so the guest sees Metal's own ordering.
 *
 * Metal differs from GL in three ways that matter here:
 *  - clip space z runs 0..1 and y of a render target is stored top row first, so the vertex shader's
 *    epilogue maps z to -1..1 and negates y (see msl.c-style translation below), and the front-face
 *    winding is reversed to match;
 *  - shaders arrive as MSL source, which is translated to GLSL ES 3.20 when a pipeline is created;
 *  - constant buffers are raw bytes, read through a shader storage buffer so that MSL's layout
 *    (half types, packed vectors) is honoured exactly.
 */

#define _GNU_SOURCE
#include <stdint.h>
#include "lunaria_os.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <time.h>
#include <ctype.h>
#include <setjmp.h>
#include <stdbool.h>
#include <EGL/egl.h>
#include <GLES3/gl32.h>
#include <GLES2/gl2ext.h>

#define IOS_PVRTC_DECODE
#include "ios_metal.h"
#define LUNA_GL_SNAPSHOT
#include "luna_boot.h"

/* The result of translating one MSL entry point (see the translator at the end of this file). */
struct msl_tex { char name[48]; uint8_t index, sampler; GLenum target; };
struct msl_buf { int index; unsigned size; };
struct msl_stage {
    char *glsl;
    int nbuf, ntex;
    struct msl_buf buf[8];
    struct msl_tex tex[16];
};
int msl_translate(const char *source, const char *entry, int vertex, const struct ios_metal_constants *constants,
                  struct msl_stage *out, char *error, size_t error_size);
void msl_stage_free(struct msl_stage *stage);

extern int arm_exec_host_egl_init(void);
extern int arm_exec_host_egl_handles(void **display, void **config);
extern void *arm_exec_a64_image_pointer(uint64_t address, size_t size, unsigned prot);
extern void luna_touch_test_tick(int frame_count);

static int trace_enabled;
#define TRACE(...) do { if (trace_enabled) fprintf(stderr, "[metal-gl] " __VA_ARGS__); } while (0)

/* ---- resources --------------------------------------------------------------------------------------- */

struct texture {
    GLuint gl;
    GLenum target;
    unsigned type, format, width, height, depth, mipmaps, samples, array;
    GLenum internal, pixel_format, pixel_type;
    unsigned bytes_per_pixel;
    int swap_rb;          /* BGRA formats are stored as RGBA; uploads and readbacks swap */
    int is_depth, has_stencil, is_integer;
    unsigned block_bytes; /* compressed formats: bytes per 4x4 block, 0 for none */
};


struct library { char *source; size_t length; };

/* Shader source and uniform names are needed only during linking. */
struct texture_binding { uint8_t index, sampler; GLenum target; };
struct stage_bindings {
    int nbuf, ntex;
    struct msl_buf buf[8];
    struct texture_binding tex[16];
};

struct pipeline {
    GLuint program;
    unsigned attributes;
    struct stage_bindings vertex, fragment;
    struct ios_metal_pipeline desc;
};

struct depthstencil { struct ios_metal_depthstencil desc; };

struct resource {
    int kind;
    union {
        struct texture *texture;
        GLuint sampler;
        struct library *library;
        struct pipeline *pipeline;
        struct depthstencil *depthstencil;
    } u;
};

static struct resource *resources;
static size_t resource_count;

static struct resource *resource_at(unsigned long id, int kind)
{
    if (!id || id >= resource_count || resources[id].kind != kind) return NULL;
    return &resources[id];
}

static struct resource *resource_new(unsigned long id, int kind)
{
    if (id >= resource_count) {
        size_t count = resource_count ? resource_count : 1024;
        while (count <= id) count *= 2;
        struct resource *grown = realloc(resources, count * sizeof *grown);
        if (!grown) return NULL;
        memset(grown + resource_count, 0, (count - resource_count) * sizeof *grown);
        resources = grown;
        resource_count = count;
    }
    resources[id].kind = kind;
    return &resources[id];
}

static struct texture *texture_of(unsigned long id)
{
    struct resource *r = resource_at(id, MTL_KIND_TEXTURE);
    return r ? r->u.texture : NULL;
}

/* ---- the GL thread ------------------------------------------------------------------------------------ */

static pthread_t gl_thread;
static pthread_mutex_t gl_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t gl_request_cv = PTHREAD_COND_INITIALIZER, gl_done_cv = PTHREAD_COND_INITIALIZER;
static int (*gl_job)(void *);
static void *gl_job_arg;
static int gl_job_result, gl_job_done, gl_started, gl_failed;
static pthread_mutex_t call_lock = PTHREAD_MUTEX_INITIALIZER;

static EGLDisplay egl_display;
static EGLContext egl_context;

static int gl_setup(void);

static void *gl_main(void *unused)
{
    (void)unused;
    pthread_mutex_lock(&gl_lock);
    if (gl_setup()) gl_failed = 1;
    gl_started = 1;
    pthread_cond_broadcast(&gl_done_cv);
    while (!gl_failed) {
        while (!gl_job) pthread_cond_wait(&gl_request_cv, &gl_lock);
        int (*job)(void *) = gl_job;
        void *arg = gl_job_arg;
        pthread_mutex_unlock(&gl_lock);
        int result = job(arg);
        pthread_mutex_lock(&gl_lock);
        gl_job_result = result;
        gl_job = NULL;
        gl_job_done = 1;
        pthread_cond_broadcast(&gl_done_cv);
    }
    pthread_mutex_unlock(&gl_lock);
    return NULL;
}

static int on_gl(int (*fn)(void *), void *arg)
{
    pthread_mutex_lock(&call_lock);
    pthread_mutex_lock(&gl_lock);
    if (!gl_started && !gl_failed) {
        trace_enabled = getenv("LUNARIA_TRACE_METAL") != NULL;
        if (pthread_create(&gl_thread, NULL, gl_main, NULL)) gl_failed = 1;
        else while (!gl_started) pthread_cond_wait(&gl_done_cv, &gl_lock);
    }
    int result = -1;
    if (!gl_failed) {
        gl_job = fn;
        gl_job_arg = arg;
        gl_job_done = 0;
        pthread_cond_signal(&gl_request_cv);
        while (!gl_job_done) pthread_cond_wait(&gl_done_cv, &gl_lock);
        result = gl_job_result;
    }
    pthread_mutex_unlock(&gl_lock);
    pthread_mutex_unlock(&call_lock);
    return result;
}

/* ---- formats ------------------------------------------------------------------------------------------- */

static int pixel_format_describe(unsigned format, struct texture *t)
{
    t->swap_rb = t->is_depth = t->has_stencil = t->is_integer = 0;
    t->block_bytes = 0;
    switch (format) {
    case 1:   t->internal = GL_R8; t->pixel_format = GL_RED; t->pixel_type = GL_UNSIGNED_BYTE; t->bytes_per_pixel = 1; break;
    case 10:  t->internal = GL_R8; t->pixel_format = GL_RED; t->pixel_type = GL_UNSIGNED_BYTE; t->bytes_per_pixel = 1; break;
    case 12:  t->internal = GL_R8_SNORM; t->pixel_format = GL_RED; t->pixel_type = GL_BYTE; t->bytes_per_pixel = 1; break;
    case 13:  t->internal = GL_R8UI; t->pixel_format = GL_RED_INTEGER; t->pixel_type = GL_UNSIGNED_BYTE; t->bytes_per_pixel = 1; t->is_integer = 1; break;
    case 20:  t->internal = 0x822A /* GL_R16_EXT */; t->pixel_format = GL_RED; t->pixel_type = GL_UNSIGNED_SHORT; t->bytes_per_pixel = 2; break;
    case 41:  t->internal = GL_RGB5_A1; t->pixel_format = GL_RGBA; t->pixel_type = GL_UNSIGNED_SHORT_1_5_5_5_REV_EXT; t->bytes_per_pixel = 2; break;
    case 42:  t->internal = GL_RGBA4; t->pixel_format = GL_RGBA; t->pixel_type = GL_UNSIGNED_SHORT_4_4_4_4; t->bytes_per_pixel = 2; break;
    case 60:  t->internal = 0x822C /* GL_RG16_EXT */; t->pixel_format = GL_RG; t->pixel_type = GL_UNSIGNED_SHORT; t->bytes_per_pixel = 4; break;
    case 110: t->internal = 0x805B /* GL_RGBA16_EXT */; t->pixel_format = GL_RGBA; t->pixel_type = GL_UNSIGNED_SHORT; t->bytes_per_pixel = 8; break;
    case 25:  t->internal = GL_R16F; t->pixel_format = GL_RED; t->pixel_type = GL_HALF_FLOAT; t->bytes_per_pixel = 2; break;
    case 23:  t->internal = GL_R16UI; t->pixel_format = GL_RED_INTEGER; t->pixel_type = GL_UNSIGNED_SHORT; t->bytes_per_pixel = 2; t->is_integer = 1; break;
    case 30:  t->internal = GL_RG8; t->pixel_format = GL_RG; t->pixel_type = GL_UNSIGNED_BYTE; t->bytes_per_pixel = 2; break;
    case 40:  t->internal = GL_RGB565; t->pixel_format = GL_RGB; t->pixel_type = GL_UNSIGNED_SHORT_5_6_5; t->bytes_per_pixel = 2; break;
    case 53:  t->internal = GL_R32UI; t->pixel_format = GL_RED_INTEGER; t->pixel_type = GL_UNSIGNED_INT; t->bytes_per_pixel = 4; t->is_integer = 1; break;
    case 55:  t->internal = GL_R32F; t->pixel_format = GL_RED; t->pixel_type = GL_FLOAT; t->bytes_per_pixel = 4; break;
    case 65:  t->internal = GL_RG16F; t->pixel_format = GL_RG; t->pixel_type = GL_HALF_FLOAT; t->bytes_per_pixel = 4; break;
    case 70:  t->internal = GL_RGBA8; t->pixel_format = GL_RGBA; t->pixel_type = GL_UNSIGNED_BYTE; t->bytes_per_pixel = 4; break;
    case 71:  t->internal = GL_SRGB8_ALPHA8; t->pixel_format = GL_RGBA; t->pixel_type = GL_UNSIGNED_BYTE; t->bytes_per_pixel = 4; break;
    case 72:  t->internal = GL_RGBA8_SNORM; t->pixel_format = GL_RGBA; t->pixel_type = GL_BYTE; t->bytes_per_pixel = 4; break;
    case 73:  t->internal = GL_RGBA8UI; t->pixel_format = GL_RGBA_INTEGER; t->pixel_type = GL_UNSIGNED_BYTE; t->bytes_per_pixel = 4; t->is_integer = 1; break;
    case 80:  t->internal = GL_RGBA8; t->pixel_format = GL_RGBA; t->pixel_type = GL_UNSIGNED_BYTE; t->bytes_per_pixel = 4; t->swap_rb = 1; break;
    case 81:  t->internal = GL_SRGB8_ALPHA8; t->pixel_format = GL_RGBA; t->pixel_type = GL_UNSIGNED_BYTE; t->bytes_per_pixel = 4; t->swap_rb = 1; break;
    case 90:  t->internal = GL_RGB10_A2; t->pixel_format = GL_RGBA; t->pixel_type = GL_UNSIGNED_INT_2_10_10_10_REV; t->bytes_per_pixel = 4; break;
    case 92:  t->internal = GL_R11F_G11F_B10F; t->pixel_format = GL_RGB; t->pixel_type = GL_UNSIGNED_INT_10F_11F_11F_REV; t->bytes_per_pixel = 4; break;
    case 105: t->internal = GL_RG32F; t->pixel_format = GL_RG; t->pixel_type = GL_FLOAT; t->bytes_per_pixel = 8; break;
    case 115: t->internal = GL_RGBA16F; t->pixel_format = GL_RGBA; t->pixel_type = GL_HALF_FLOAT; t->bytes_per_pixel = 8; break;
    case 125: t->internal = GL_RGBA32F; t->pixel_format = GL_RGBA; t->pixel_type = GL_FLOAT; t->bytes_per_pixel = 16; break;
    case 252: t->internal = GL_DEPTH_COMPONENT32F; t->pixel_format = GL_DEPTH_COMPONENT; t->pixel_type = GL_FLOAT; t->bytes_per_pixel = 4; t->is_depth = 1; break;
    case 253: t->internal = GL_DEPTH32F_STENCIL8; t->pixel_format = GL_STENCIL_INDEX; t->pixel_type = GL_UNSIGNED_BYTE; t->bytes_per_pixel = 1; t->has_stencil = 1; break;
    case 260: t->internal = GL_DEPTH32F_STENCIL8; t->pixel_format = GL_DEPTH_STENCIL; t->pixel_type = GL_FLOAT_32_UNSIGNED_INT_24_8_REV; t->bytes_per_pixel = 8; t->is_depth = 1; t->has_stencil = 1; break;
    /* PVRTC 4bpp is decoded to RGBA8 on upload: the host GL has no such format. */
    case 162: case 163: case 166: case 167:
        t->internal = (format & 1) ? GL_SRGB8_ALPHA8 : GL_RGBA8; t->pixel_format = GL_RGBA; t->pixel_type = GL_UNSIGNED_BYTE;
        t->bytes_per_pixel = 4; t->block_bytes = 8; break;
    case 178: case 179: /* EAC_RGBA8, EAC_RGBA8_sRGB */
        t->internal = format == 178 ? GL_COMPRESSED_RGBA8_ETC2_EAC : GL_COMPRESSED_SRGB8_ALPHA8_ETC2_EAC;
        t->block_bytes = 16;
        break;
    default: return -1;
    }
    return 0;
}

/* ---- GL state -------------------------------------------------------------------------------------------- */

static GLuint fbo, resolve_fbo_read, resolve_fbo_draw, vao, ring_buffer;
/* GLES requires a common image when depth and stencil are both attached. */
static GLuint packed_ds, aspect_fbo;
static unsigned packed_width, packed_height, packed_samples;
static size_t ring_size, ring_head, submission_bytes;
static unsigned enabled_attributes;

#define RING_BYTES (16u << 20)

/* The private VAO retains its element buffer across storage changes. */
static void setup_draw_buffers(void)
{
    glGenVertexArrays(1, &vao);
    glBindVertexArray(vao);
    glGenBuffers(1, &ring_buffer);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ring_buffer);
}

static int gl_setup(void)
{
    void *dpy, *cfg;
    /* The display is made when the process starts; only a process that has none asks for it. */
    if (!arm_exec_host_egl_handles(&dpy, &cfg) && (!arm_exec_host_egl_init() || !arm_exec_host_egl_handles(&dpy, &cfg))) { fprintf(stderr, "[metal-gl] host EGL handles unavailable\n"); return -1; }
    egl_display = (EGLDisplay)dpy;
    eglBindAPI(EGL_OPENGL_ES_API);
    const EGLint attrs[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 2, EGL_NONE};
    egl_context = eglCreateContext(egl_display, (EGLConfig)cfg, EGL_NO_CONTEXT, attrs);
    if (egl_context == EGL_NO_CONTEXT) { fprintf(stderr, "[metal-gl] eglCreateContext failed (0x%x)\n", eglGetError()); return -1; }
    if (!eglMakeCurrent(egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE, egl_context)) {
        fprintf(stderr, "[metal-gl] surfaceless context unavailable (0x%x)\n", eglGetError());
        return -1;
    }
    fprintf(stderr, "[metal-gl] %s / %s\n", glGetString(GL_RENDERER), glGetString(GL_VERSION));
    glGenFramebuffers(1, &aspect_fbo);
    glGenRenderbuffers(1, &packed_ds);
    glGenFramebuffers(1, &fbo);
    glGenFramebuffers(1, &resolve_fbo_read);
    glGenFramebuffers(1, &resolve_fbo_draw);
    setup_draw_buffers();
    return 0;
}

/* Reserve the whole draw before writing. Orphaning between two bindings
 * would invalidate earlier SSBO ranges belonging to the same draw. */
static size_t ring_reserve(size_t at, size_t bytes)
{
    if (submission_bytes < RING_BYTES) submission_bytes += bytes;
    glBindBuffer(GL_ARRAY_BUFFER, ring_buffer);
    if (at + bytes > ring_size) {
        if (!ring_size) ring_size = 256u << 10;
        while (ring_size < submission_bytes && ring_size < RING_BYTES) ring_size *= 2;
        glBufferData(GL_ARRAY_BUFFER, ring_size, NULL, GL_STREAM_DRAW);
        at = 0;
    }
    ring_head = at + bytes;
    return at;
}

/* Only addresses from the current submission identify uploaded data.
 * Reuse GL names by upload order, even when the guest moves its buffers. */
struct mirror { const void *contents; size_t size; GLuint gl; uint32_t next; };
static struct mirror *mirrors;
static size_t mirror_count, mirror_capacity, mirror_live, mirror_previous;
/* One-based indices survive realloc. The link fits in the padding after gl. */
static uint32_t mirror_heads[256];

static void finish_mirrors(void)
{
    /* A draw submission may alternate with a small blit submission. */
    size_t keep = mirror_count > mirror_previous ? mirror_count : mirror_previous;
    mirror_previous = mirror_count;
    if (mirror_live > 16 && keep < mirror_live / 2) {
        while (mirror_live > keep) {
            GLuint *name = &mirrors[--mirror_live].gl;
            glDeleteBuffers(1, name);
            *name = 0;
        }
    }
    if (mirror_capacity > 64 && keep <= mirror_capacity / 4) {
        size_t cap = keep < 8 ? 16 : keep * 2;
        struct mirror *smaller = realloc(mirrors, cap * sizeof *smaller);
        if (smaller) {
            mirrors = smaller;
            mirror_capacity = cap;
        }
    }
    if (mirror_count) memset(mirror_heads, 0, sizeof mirror_heads);
    mirror_count = 0;
}

static struct mirror *mirror_slot(const void *contents)
{
    /* Consecutive attributes usually share a vertex buffer. */
    if (mirror_count && mirrors[mirror_count - 1].contents == contents)
        return &mirrors[mirror_count - 1];
    uintptr_t key = (uintptr_t)contents;
    uint32_t *head = &mirror_heads[((key >> 4) ^ (key >> 12) ^ (key >> 20)) & 255];
    for (uint32_t i = *head; i; i = mirrors[i - 1].next)
        if (mirrors[i - 1].contents == contents) return &mirrors[i - 1];

    if (mirror_count == UINT32_MAX) return NULL;
    if (mirror_count == mirror_capacity) {
        size_t cap = mirror_capacity ? mirror_capacity * 2 : 16;
        struct mirror *grown = realloc(mirrors, cap * sizeof *grown);
        if (!grown) return NULL;
        memset(grown + mirror_capacity, 0, (cap - mirror_capacity) * sizeof *grown);
        mirrors = grown;
        mirror_capacity = cap;
    }
    struct mirror *m = &mirrors[mirror_count++];
    m->next = *head;
    *head = (uint32_t)mirror_count;
    if (mirror_count > mirror_live) mirror_live = mirror_count;
    m->contents = contents;
    m->size = 0;
    return m;
}

static GLuint mirror_for(const void *contents, size_t size)
{
    struct mirror *m = mirror_slot(contents);
    if (!m) return 0;
    if (m->size >= size) return m->gl;
    if (!m->gl) glGenBuffers(1, &m->gl);
    glBindBuffer(GL_COPY_WRITE_BUFFER, m->gl);
    glBufferData(GL_COPY_WRITE_BUFFER, size, contents, GL_STREAM_DRAW);
    m->size = size;
    return m->gl;
}

/* ---- texture, sampler, library, pipeline, depth-stencil creation --------------------------------------------- */

static GLenum texture_target(unsigned type, unsigned samples)
{
    switch (type) {
    case 3: return GL_TEXTURE_2D_ARRAY;
    case 4: return GL_TEXTURE_2D_MULTISAMPLE;
    case 5: return GL_TEXTURE_CUBE_MAP;
    case 6: return GL_TEXTURE_CUBE_MAP_ARRAY;
    case 7: return GL_TEXTURE_3D;
    default: return samples > 1 ? GL_TEXTURE_2D_MULTISAMPLE : GL_TEXTURE_2D;
    }
}

struct create_texture_args { unsigned long id, type, format, width, height, depth, mipmaps, samples, array, usage; };

static int job_texture_create(void *p)
{
    struct create_texture_args *a = p;
    struct texture *t = calloc(1, sizeof *t);
    if (!t) return -1;
    t->type = a->type; t->format = a->format; t->width = a->width; t->height = a->height;
    t->depth = a->depth; t->mipmaps = a->mipmaps; t->samples = a->samples; t->array = a->array;
    if (pixel_format_describe(a->format, t)) {
        fprintf(stderr, "[metal-gl] unsupported pixel format %lu (%lux%lu)\n", a->format, a->width, a->height);
        free(t);
        return -1;
    }
    t->target = texture_target(a->type, a->samples);
    glGenTextures(1, &t->gl);
    glBindTexture(t->target, t->gl);
    switch (t->target) {
    case GL_TEXTURE_2D:
        glTexStorage2D(t->target, t->mipmaps, t->internal, t->width, t->height); break;
    case GL_TEXTURE_2D_MULTISAMPLE:
        glTexStorage2DMultisample(t->target, t->samples, t->internal, t->width, t->height, GL_TRUE); break;
    case GL_TEXTURE_CUBE_MAP:
        glTexStorage2D(t->target, t->mipmaps, t->internal, t->width, t->height); break;
    case GL_TEXTURE_2D_ARRAY:
        glTexStorage3D(t->target, t->mipmaps, t->internal, t->width, t->height, t->array); break;
    case GL_TEXTURE_3D:
        glTexStorage3D(t->target, t->mipmaps, t->internal, t->width, t->height, t->depth); break;
    default:
        glTexStorage3D(t->target, t->mipmaps, t->internal, t->width, t->height, t->array * 6); break;
    }
    if (t->format==253) glTexParameteri(t->target,GL_DEPTH_STENCIL_TEXTURE_MODE,GL_STENCIL_INDEX);
    if (a->format == 1) { /* A8Unorm: alpha only */
        glTexParameteri(t->target, GL_TEXTURE_SWIZZLE_R, GL_ZERO);
        glTexParameteri(t->target, GL_TEXTURE_SWIZZLE_G, GL_ZERO);
        glTexParameteri(t->target, GL_TEXTURE_SWIZZLE_B, GL_ZERO);
        glTexParameteri(t->target, GL_TEXTURE_SWIZZLE_A, GL_RED);
    }
    struct resource *r = resource_new(a->id, MTL_KIND_TEXTURE);
    if (!r) { glDeleteTextures(1, &t->gl); free(t); return -1; }
    r->u.texture = t;
    return 0;
}

struct io_args {
    unsigned long id, level, slice, x, y, z, w, h, d, row, image;
    uint8_t *data;
};

static GLenum face_target(struct texture *t, unsigned long slice)
{
    return t->target == GL_TEXTURE_CUBE_MAP ? GL_TEXTURE_CUBE_MAP_POSITIVE_X + (GLenum)slice : t->target;
}

/* ES accepts tightly packed ETC2/EAC blocks. Preserve Metal's source row
 * and image strides, submitting a whole slice when its rows are contiguous. */
static int upload_etc2(struct texture *t, const struct io_args *a)
{
    if (!a->w || !a->h || a->w > t->width || a->h > t->height) return -1;
    size_t row = ((a->w + 3) / 4) * t->block_bytes, rows = (a->h + 3) / 4;
    size_t stride = a->row ? a->row : row;
    if (stride < row || rows > SIZE_MAX / stride || row > INT32_MAX / rows) return -1;
    size_t image = a->image ? a->image : rows * stride;
    size_t depth = t->target == GL_TEXTURE_3D ? a->d : 1;
    if (!depth || image < (rows-1)*stride + row || depth > SIZE_MAX/image) return -1;
    GLenum target = face_target(t, a->slice);
    glBindTexture(t->target, t->gl);
    for (size_t z = 0; z < depth; z++) {
        size_t step = stride == row ? rows : 1;
        for (size_t r = 0; r < rows; r += step) {
            size_t h = a->h - r*4;
            if (h > step*4) h = step*4;
            const void *data = a->data + z*image + r*stride;
            if (t->target == GL_TEXTURE_2D || t->target == GL_TEXTURE_CUBE_MAP)
                glCompressedTexSubImage2D(target, a->level, a->x, a->y+r*4, a->w, h,
                                          t->internal, row*step, data);
            else
                glCompressedTexSubImage3D(target, a->level, a->x, a->y+r*4,
                                          t->target == GL_TEXTURE_3D ? a->z+z : a->slice,
                                          a->w, h, 1, t->internal, row*step, data);
        }
    }
    return 0;
}

static void upload_region(struct texture *t, const struct io_args *a, GLenum format,
                          GLenum type, const void *data)
{
    if (t->target == GL_TEXTURE_2D || t->target == GL_TEXTURE_CUBE_MAP)
        glTexSubImage2D(face_target(t, a->slice), a->level, a->x, a->y, a->w, a->h, format, type, data);
    else {
        bool volume = t->target == GL_TEXTURE_3D;
        glTexSubImage3D(t->target, a->level, a->x, a->y, volume ? a->z : a->slice,
                        a->w, a->h, volume && a->d ? a->d : 1, format, type, data);
    }
}

struct pvrtc_region {
    struct texture *texture;
    struct io_args part;
    unsigned long y;
};

static void upload_pvrtc_strip(void *ctx, unsigned y, unsigned rows, const uint8_t *pixels)
{
    struct pvrtc_region *r = ctx;
    struct texture *t = r->texture;
    r->part.y = r->y + y;
    r->part.h = rows;
    upload_region(t, &r->part, t->pixel_format, t->pixel_type, pixels);
}

static int upload_pvrtc(struct texture *t, const struct io_args *a)
{
    if (a->w > t->width || a->h > t->height ||
        (t->target == GL_TEXTURE_3D && a->d > 1)) return -1;
    struct pvrtc_region region = {t, *a, a->y};
    return pvrtc_upload(a->data, a->w, a->h, 4, 4, t->format < 164,
                        upload_pvrtc_strip, &region) ? 0 : -1;
}

/* Convert only active pixels. Metal row and image padding need not be present
 * after the last row, and need not be a whole number of pixels or rows. */
static int upload_converted(struct texture *t, const struct io_args *a)
{
    const bool stencil = t->format == 253;
    const size_t depth = t->target == GL_TEXTURE_3D && a->d ? a->d : 1;
    if (!a->data || !a->w || !a->h || a->w > t->width || a->h > t->height ||
        a->w > SIZE_MAX / 8) return -1;
    size_t row = a->w * t->bytes_per_pixel;
    size_t stride = a->row ? a->row : row;
    if (stride < row || a->h > SIZE_MAX / stride) return -1;
    size_t image = a->image ? a->image : stride * a->h;
    if (depth > 1 && (image < (a->h - 1) * stride + row || depth > SIZE_MAX / image)) return -1;

    size_t pitch = a->w * (stencil ? 8 : 4);
    size_t rows = upload_rows(pitch, a->h);
    uint8_t *block = malloc(rows * pitch);
    if (!block) return -1;

    struct io_args part = *a;
    part.d = 1;
    for (size_t z = 0; z < depth; ++z) {
        part.z = a->z + z;
        for (size_t y = 0; y < a->h; y += rows) {
            part.y = a->y + y;
            part.h = a->h - y < rows ? a->h - y : rows;
            for (size_t i = 0; i < part.h; ++i) {
                const uint8_t *src = a->data + z * image + (y + i) * stride;
                uint8_t *dst = block + i * pitch;
                if (stencil) {
                    uint32_t *words = (uint32_t *)dst;
                    for (size_t x = 0; x < a->w; ++x) {
                        words[2*x] = 0;
                        words[2*x+1] = src[x];
                    }
                } else {
                    luna_swap_rb(dst, src, a->w);
                }
            }
            upload_region(t, &part, stencil ? GL_DEPTH_STENCIL : t->pixel_format,
                          stencil ? GL_FLOAT_32_UNSIGNED_INT_24_8_REV : t->pixel_type, block);
        }
    }
    free(block);
    return 0;
}

static int job_texture_upload(void *p)
{
    struct io_args *a = p;
    struct texture *t = texture_of(a->id);
    if (!t) return -1;
    if (t->block_bytes && !t->bytes_per_pixel) return upload_etc2(t, a);
    glBindTexture(t->target, t->gl);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    bool packed = t->format == 253 || t->swap_rb || t->block_bytes;
    size_t row = !packed && t->bytes_per_pixel ? a->row / t->bytes_per_pixel : 0;
    size_t height = !packed && a->row ? a->image / a->row : 0;
    glPixelStorei(GL_UNPACK_ROW_LENGTH, row == a->w ? 0 : row);
    glPixelStorei(GL_UNPACK_IMAGE_HEIGHT, height);
    if (t->format == 253 || t->swap_rb) return upload_converted(t, a);
    if (t->block_bytes) return upload_pvrtc(t, a);
    upload_region(t, a, t->pixel_format, t->pixel_type, a->data);
    if (row && row != a->w) glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    if (height) glPixelStorei(GL_UNPACK_IMAGE_HEIGHT, 0);
    return 0;
}

static void attach_texture(GLenum fb_target, GLenum attachment, struct texture *t, unsigned level, unsigned slice)
{
    switch (t->target) {
    case GL_TEXTURE_2D: case GL_TEXTURE_2D_MULTISAMPLE:
        glFramebufferTexture2D(fb_target, attachment, t->target, t->gl, level); break;
    case GL_TEXTURE_CUBE_MAP:
        glFramebufferTexture2D(fb_target, attachment, GL_TEXTURE_CUBE_MAP_POSITIVE_X + slice, t->gl, level); break;
    default:
        glFramebufferTextureLayer(fb_target, attachment, t->gl, level, slice); break;
    }
}

static int job_texture_read(void *p)
{
    struct io_args *a = p;
    struct texture *t = texture_of(a->id);
    if (!t || t->is_depth || t->has_stencil || t->block_bytes || t->target == GL_TEXTURE_3D) return -1;
    if (t->swap_rb && (a->w > t->width || a->h > t->height ||
                       (a->row && (a->row % 4 || a->row / 4 < a->w)))) return -1;
    glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo);
    attach_texture(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, t, (unsigned)a->level, (unsigned)a->slice);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glPixelStorei(GL_PACK_ROW_LENGTH, t->bytes_per_pixel ? (GLint)(a->row / t->bytes_per_pixel) : 0);
    glReadPixels(a->x, a->y, a->w, a->h, t->pixel_format, t->pixel_type, a->data);
    glPixelStorei(GL_PACK_ROW_LENGTH, 0);
    if (t->swap_rb) {
        size_t stride = a->row ? a->row : a->w * 4;
        for (size_t y = 0; y < a->h; ++y) {
            uint8_t *row = a->data + y * stride;
            luna_swap_rb(row, row, a->w);
        }
    }
    return 0;
}

static GLenum wrap_mode(unsigned m)
{
    switch (m) {
    case 1: case 3: return GL_MIRRORED_REPEAT;
    case 2: return GL_REPEAT;
    case 4: return GL_CLAMP_TO_BORDER;
    default: return GL_CLAMP_TO_EDGE;
    }
}

static GLenum compare_func(unsigned f)
{
    static const GLenum map[] = {GL_NEVER, GL_LESS, GL_EQUAL, GL_LEQUAL, GL_GREATER, GL_NOTEQUAL, GL_GEQUAL, GL_ALWAYS};
    return f < 8 ? map[f] : GL_ALWAYS;
}

struct sampler_args { unsigned long id; struct ios_metal_sampler d; };

static int job_sampler_create(void *p)
{
    struct sampler_args *a = p;
    GLuint sampler = 0;
    glGenSamplers(1, &sampler);
    if (!sampler) return -1;
    const struct ios_metal_sampler *d = &a->d;
    GLenum minf;
    if (d->mip_filter == 0) minf = d->min_filter ? GL_LINEAR : GL_NEAREST;
    else if (d->mip_filter == 1) minf = d->min_filter ? GL_LINEAR_MIPMAP_NEAREST : GL_NEAREST_MIPMAP_NEAREST;
    else minf = d->min_filter ? GL_LINEAR_MIPMAP_LINEAR : GL_NEAREST_MIPMAP_LINEAR;
    glSamplerParameteri(sampler, GL_TEXTURE_MIN_FILTER, minf);
    glSamplerParameteri(sampler, GL_TEXTURE_MAG_FILTER, d->mag_filter ? GL_LINEAR : GL_NEAREST);
    glSamplerParameteri(sampler, GL_TEXTURE_WRAP_S, wrap_mode(d->address_s));
    glSamplerParameteri(sampler, GL_TEXTURE_WRAP_T, wrap_mode(d->address_t));
    glSamplerParameteri(sampler, GL_TEXTURE_WRAP_R, wrap_mode(d->address_r));
    glSamplerParameterf(sampler, GL_TEXTURE_MIN_LOD, d->lod_min);
    glSamplerParameterf(sampler, GL_TEXTURE_MAX_LOD, d->lod_max > 0 ? d->lod_max : 1000.0f);
    glSamplerParameteri(sampler, GL_TEXTURE_COMPARE_MODE, d->compare ? GL_COMPARE_REF_TO_TEXTURE : GL_NONE);
    glSamplerParameteri(sampler, GL_TEXTURE_COMPARE_FUNC, compare_func(d->compare));
    struct resource *r = resource_new(a->id, MTL_KIND_SAMPLER);
    if (!r) { glDeleteSamplers(1, &sampler); return -1; }
    r->u.sampler = sampler;
    return 0;
}

struct library_args { unsigned long id; const char *source; size_t length; };

static int job_library_create(void *p)
{
    struct library_args *a = p;
    struct library *l = calloc(1, sizeof *l);
    if (!l) return -1;
    l->source = malloc(a->length + 1);
    if (!l->source) { free(l); return -1; }
    memcpy(l->source, a->source, a->length);
    l->source[a->length] = 0;
    l->length = a->length;
    struct resource *r = resource_new(a->id, MTL_KIND_LIBRARY);
    if (!r) { free(l->source); free(l); return -1; }
    r->u.library = l;
    return 0;
}

static GLuint compile_shader(GLenum type, const char *source, const char *name)
{
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &source, NULL);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[2048];
        glGetShaderInfoLog(s, sizeof log, NULL, log);
        fprintf(stderr, "[metal-gl] %s shader '%s' failed:\n%s\n", type == GL_VERTEX_SHADER ? "vertex" : "fragment", name, log);
        if (getenv("LUNARIA_TRACE_METAL")) fprintf(stderr, "----\n%s\n----\n", source);
        glDeleteShader(s);
        return 0;
    }
    return s;
}

static int translate_library(struct library *, struct ios_metal_air, const char *, int,
                             struct msl_stage *, char *, size_t, struct ios_metal_pipeline *);

static unsigned attribute_mask(const struct ios_metal_pipeline *desc)
{
    unsigned mask = 0;
    for (unsigned i = 0; i < 16; ++i)
        if (desc->attribute[i].format && desc->attribute[i].buffer < 31) mask |= 1u << i;
    return mask;
}

struct pipeline_args { unsigned long id; const struct ios_metal_pipeline *desc; };

static int job_pipeline_create(void *p)
{
    struct pipeline_args *a = p;
    struct resource *vl = resource_at(a->desc->vertex_library, MTL_KIND_LIBRARY);
    struct resource *fl = a->desc->fragment_library ? resource_at(a->desc->fragment_library, MTL_KIND_LIBRARY) : NULL;
    if (!vl) { fprintf(stderr, "[metal-gl] pipeline: vertex library %llu is unknown (fragment %llu)\n", (unsigned long long)a->desc->vertex_library, (unsigned long long)a->desc->fragment_library); return -1; }
    struct pipeline *pl = calloc(1, sizeof *pl);
    if (!pl) return -1;
    pl->desc = *a->desc;
    struct msl_stage stages[2] = {0};
    char error[256] = "";
    if (translate_library(vl->u.library, a->desc->vertex_air, a->desc->vertex_name, 1, &stages[0], error, sizeof error, &pl->desc) ||
        (fl && translate_library(fl->u.library, a->desc->fragment_air, a->desc->fragment_name, 0, &stages[1], error, sizeof error, &pl->desc))) {
        fprintf(stderr, "[metal-gl] shader translation of %s/%s failed: %s\n", a->desc->vertex_name,
                a->desc->fragment_name, error);
        if (getenv("LUNARIA_TRACE_METAL")) fprintf(stderr, "---- vertex library\n%s\n---- fragment library\n%s\n----\n", vl->u.library->source, fl ? fl->u.library->source : "");
        goto fail;
    }
    GLuint vs = compile_shader(GL_VERTEX_SHADER, stages[0].glsl, a->desc->vertex_name);
    GLuint fs = fl ? compile_shader(GL_FRAGMENT_SHADER, stages[1].glsl, a->desc->fragment_name) :
                     compile_shader(GL_FRAGMENT_SHADER, "#version 320 es\nprecision mediump float;\nvoid main(){}\n", "empty");
    if (!vs || !fs) {
        if (vs) glDeleteShader(vs);
        if (fs) glDeleteShader(fs);
        goto fail;
    }
    pl->program = glCreateProgram();
    glAttachShader(pl->program, vs);
    glAttachShader(pl->program, fs);
    glLinkProgram(pl->program);
    GLint ok = 0;
    glGetProgramiv(pl->program, GL_LINK_STATUS, &ok);
    glDetachShader(pl->program, vs);
    glDetachShader(pl->program, fs);
    glDeleteShader(vs);
    glDeleteShader(fs);
    if (!ok) {
        char log[2048];
        glGetProgramInfoLog(pl->program, sizeof log, NULL, log);
        fprintf(stderr, "[metal-gl] link of %s/%s failed:\n%s\n", a->desc->vertex_name, a->desc->fragment_name, log);
        goto fail;
    }
    /* Texture units are fixed by the translation: sampler uniforms are set once. */
    glUseProgram(pl->program);
    pl->attributes = attribute_mask(&pl->desc);
    for (int s = 0; s < 2; s++) {
        const struct msl_stage *st = &stages[s];
        struct stage_bindings *bindings = s ? &pl->fragment : &pl->vertex;
        bindings->nbuf = st->nbuf;
        memcpy(bindings->buf, st->buf, st->nbuf * sizeof *st->buf);
        for (int i = 0; i < st->ntex; i++) {
            const struct msl_tex *t = &st->tex[i];
            GLint loc = glGetUniformLocation(pl->program, t->name);
            if (loc < 0) continue;
            glUniform1i(loc, s * 16 + t->index);
            bindings->tex[bindings->ntex++] = (struct texture_binding){t->index, t->sampler, t->target};
        }
    }
    struct resource *r = resource_new(a->id, MTL_KIND_PIPELINE);
    if (!r) goto fail;
    free(stages[0].glsl);
    free(stages[1].glsl);
    r->u.pipeline = pl;
    TRACE("pipeline %lu %s/%s ok\n", a->id, a->desc->vertex_name, a->desc->fragment_name);
    return 0;

fail:
    if (pl->program) glDeleteProgram(pl->program);
    free(stages[0].glsl);
    free(stages[1].glsl);
    free(pl);
    return -1;
}

struct depthstencil_args { unsigned long id; const struct ios_metal_depthstencil *desc; };

static int job_depthstencil_create(void *p)
{
    struct depthstencil_args *a = p;
    struct depthstencil *d = calloc(1, sizeof *d);
    if (!d) return -1;
    d->desc = *a->desc;
    struct resource *r = resource_new(a->id, MTL_KIND_DEPTHSTENCIL);
    if (!r) { free(d); return -1; }
    r->u.depthstencil = d;
    return 0;
}

struct release_args { unsigned long kind, id; };

static int job_release(void *p)
{
    struct release_args *a = p;
    struct resource *r = resource_at(a->id, (int)a->kind);
    if (!r) return 0;
    switch (r->kind) {
    case MTL_KIND_TEXTURE: glDeleteTextures(1, &r->u.texture->gl); free(r->u.texture); break;
    case MTL_KIND_SAMPLER: glDeleteSamplers(1, &r->u.sampler); break;
    case MTL_KIND_LIBRARY: free(r->u.library->source); free(r->u.library); break;
    case MTL_KIND_PIPELINE:
        glDeleteProgram(r->u.pipeline->program);
        free(r->u.pipeline);
        break;
    case MTL_KIND_DEPTHSTENCIL: free(r->u.depthstencil); break;
    }
    r->kind = 0;
    return 0;
}

/* ---- command execution --------------------------------------------------------------------------------------- */

struct stage_buffer { const void *contents; size_t offset, length; const uint8_t *bytes; };

static struct {
    struct pipeline *pipeline;
    struct depthstencil *depthstencil;
    struct stage_buffer buffer[2][31];
    unsigned long texture[2][16], sampler[2][16];
    bool state_applied, textures_applied, constants_applied, vertices_applied;
    unsigned base_instance;
    bool scissor_enabled;
    unsigned stencil_ref[2];
    bool separate_aspects;
    unsigned colors;
    const struct ios_metal_pass *pass, *attachments;
} cs;

static GLenum blend_factor(unsigned f)
{
    static const GLenum map[] = {GL_ZERO, GL_ONE, GL_SRC_COLOR, GL_ONE_MINUS_SRC_COLOR, GL_SRC_ALPHA,
        GL_ONE_MINUS_SRC_ALPHA, GL_DST_COLOR, GL_ONE_MINUS_DST_COLOR, GL_DST_ALPHA, GL_ONE_MINUS_DST_ALPHA,
        GL_SRC_ALPHA_SATURATE, GL_CONSTANT_COLOR, GL_ONE_MINUS_CONSTANT_COLOR, GL_CONSTANT_ALPHA,
        GL_ONE_MINUS_CONSTANT_ALPHA};
    return f < sizeof map / sizeof *map ? map[f] : GL_ONE;
}

static GLenum blend_op(unsigned o)
{
    static const GLenum map[] = {GL_FUNC_ADD, GL_FUNC_SUBTRACT, GL_FUNC_REVERSE_SUBTRACT, GL_MIN, GL_MAX};
    return o < 5 ? map[o] : GL_FUNC_ADD;
}

static GLenum stencil_op(unsigned o)
{
    static const GLenum map[] = {GL_KEEP, GL_ZERO, GL_REPLACE, GL_INCR, GL_DECR, GL_INVERT, GL_INCR_WRAP, GL_DECR_WRAP};
    return o < 8 ? map[o] : GL_KEEP;
}

static double bits_double(uint64_t w) { double d; memcpy(&d, &w, 8); return d; }

/* Copy only the aspect whose Metal load/store action preserves contents. */
static void copy_pass_aspect(struct texture *t, GLenum mask, int store)
{
    GLenum target=store ? GL_DRAW_FRAMEBUFFER : GL_READ_FRAMEBUFFER;
    GLenum point=mask==GL_DEPTH_BUFFER_BIT ? GL_DEPTH_ATTACHMENT : GL_STENCIL_ATTACHMENT;
    GLenum none=GL_NONE;
    glBindFramebuffer(target,aspect_fbo);
    attach_texture(target,point,t,0,0);
    if (store) glDrawBuffers(1,&none);
    else glReadBuffer(GL_NONE);
    glDisable(GL_SCISSOR_TEST);
    glBlitFramebuffer(0,0,packed_width,packed_height,0,0,packed_width,packed_height,mask,GL_NEAREST);
    glFramebufferTexture2D(target,point,GL_TEXTURE_2D,0,0);
    glBindFramebuffer(target,fbo);
}

static void pass_begin(const struct ios_metal_pass *pass)
{
    /* Command words remain valid until the synchronous submission ends. */
    cs.pass = pass;
    cs.scissor_enabled = false;
    cs.pipeline = NULL;
    cs.depthstencil = NULL;
    unsigned pass_width = 0, pass_height = 0, colors = 0, integers = 0;
    /* Resources cannot be replaced during this synchronous command list. */
    const struct ios_metal_pass *previous = cs.attachments;
    cs.attachments = pass;
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    GLenum draws[4] = {GL_NONE, GL_NONE, GL_NONE, GL_NONE};
    for (unsigned i = 0; i < 4; i++) {
        const struct ios_metal_pass_color *c = &pass->color[i];
        const struct ios_metal_pass_color *old = previous ? &previous->color[i] : NULL;
        struct texture *t = texture_of(c->texture);
        if (!t) {
            if (!old || (cs.colors & (1u << i)))
                glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0 + i, GL_TEXTURE_2D, 0, 0);
            continue;
        }
        if (!old || old->texture != c->texture || old->level != c->level || old->slice != c->slice)
            attach_texture(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0 + i, t, (unsigned)c->level, (unsigned)c->slice);
        draws[i] = GL_COLOR_ATTACHMENT0 + i;
        colors |= 1u << i;
        if (t->is_integer) integers |= 1u << i;
        if (!pass_width) {
            pass_width = t->width >> c->level;
            pass_height = t->height >> c->level;
            if (!pass_width) pass_width = 1;
            if (!pass_height) pass_height = 1;
        }
    }
    if (!previous || colors != cs.colors) glDrawBuffers(4, draws);
    cs.colors = colors;
    struct texture *dt = texture_of(pass->depth_texture), *st = texture_of(pass->stencil_texture);
    bool changed = !previous || previous->depth_texture != pass->depth_texture ||
                   previous->stencil_texture != pass->stencil_texture;
    if (changed) glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, 0, 0);
    cs.separate_aspects = dt && st && dt != st;
    if (cs.separate_aspects) {
        unsigned width=dt->width<st->width ? dt->width : st->width;
        unsigned height=dt->height<st->height ? dt->height : st->height;
        if (width!=packed_width || height!=packed_height || dt->samples!=packed_samples) {
            glBindRenderbuffer(GL_RENDERBUFFER,packed_ds);
            if (dt->samples>1)
                glRenderbufferStorageMultisample(GL_RENDERBUFFER,dt->samples,GL_DEPTH32F_STENCIL8,width,height);
            else glRenderbufferStorage(GL_RENDERBUFFER,GL_DEPTH32F_STENCIL8,width,height);
            packed_width=width; packed_height=height; packed_samples=dt->samples;
        }
        if (changed) glFramebufferRenderbuffer(GL_FRAMEBUFFER,GL_DEPTH_STENCIL_ATTACHMENT,GL_RENDERBUFFER,packed_ds);
        if (pass->depth_load==1) copy_pass_aspect(dt,GL_DEPTH_BUFFER_BIT,0);
        if (pass->stencil_load==1) copy_pass_aspect(st,GL_STENCIL_BUFFER_BIT,0);
        if (!pass_width) { pass_width=width; pass_height=height; }
    } else if (dt) {
        if (changed) attach_texture(GL_FRAMEBUFFER, dt->has_stencil ? GL_DEPTH_STENCIL_ATTACHMENT : GL_DEPTH_ATTACHMENT, dt, 0, 0);
        if (!pass_width) { pass_width = dt->width; pass_height = dt->height; }
    }
    if (st && !dt) {
        if (changed) attach_texture(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, st, 0, 0);
        if (!pass_width) { pass_width = st->width; pass_height = st->height; }
    }
    TRACE("pass color %llu depth %llu stencil %llu %ux%u status %#x\n",
          (unsigned long long)pass->color[0].texture,(unsigned long long)pass->depth_texture,
          (unsigned long long)pass->stencil_texture,pass_width,pass_height,glCheckFramebufferStatus(GL_FRAMEBUFFER));
    glDisable(GL_SCISSOR_TEST);
    glViewport(0, 0, pass_width, pass_height);
    glDepthRangef(0, 1);
    glDisable(GL_CULL_FACE);
    /* Metal defaults to clockwise, with Y flipped by the vertex shader. */
    glFrontFace(GL_CCW);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glDepthMask(GL_TRUE);
    glStencilMask(0xff);
    for (int i = 0; i < 4; i++) {
        const struct ios_metal_pass_color *c = &pass->color[i];
        if (!(colors & (1u << i)) || c->load != 2) continue;
        if (integers & (1u << i)) {
            GLuint v[4] = {(GLuint)c->clear[0], (GLuint)c->clear[1], (GLuint)c->clear[2], (GLuint)c->clear[3]};
            glClearBufferuiv(GL_COLOR, i, v);
        } else {
            GLfloat v[4] = {(float)c->clear[0], (float)c->clear[1], (float)c->clear[2], (float)c->clear[3]};
            glClearBufferfv(GL_COLOR, i, v);
        }
    }
    if (dt && pass->depth_load == 2) {
        GLfloat d = (float)pass->depth_clear;
        if (st && pass->stencil_load == 2) glClearBufferfi(GL_DEPTH_STENCIL, 0, d, (GLint)pass->stencil_clear);
        else glClearBufferfv(GL_DEPTH, 0, &d);
    } else if (st && pass->stencil_load == 2) {
        GLint s = (GLint)pass->stencil_clear;
        glClearBufferiv(GL_STENCIL, 0, &s);
    }
}

static void pass_end(void)
{
    const struct ios_metal_pass *pass = cs.pass;
    if (!pass) return;
    cs.pass = NULL;
    if (cs.separate_aspects) {
        if (pass->depth_store==1 || pass->depth_store==3)
            copy_pass_aspect(texture_of(pass->depth_texture),GL_DEPTH_BUFFER_BIT,1);
        if (pass->stencil_store==1 || pass->stencil_store==3)
            copy_pass_aspect(texture_of(pass->stencil_texture),GL_STENCIL_BUFFER_BIT,1);
    }
    for (int i = 0; i < 4; i++) {
        const struct ios_metal_pass_color *c = &pass->color[i];
        if (!c->resolve || c->resolve == c->texture) continue;
        struct texture *src = texture_of(c->texture), *dst = texture_of(c->resolve);
        if (!src || !dst) continue;
        glBindFramebuffer(GL_READ_FRAMEBUFFER, resolve_fbo_read);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, resolve_fbo_draw);
        attach_texture(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, src, (unsigned)c->level, (unsigned)c->slice);
        attach_texture(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, dst, 0, 0);
        glReadBuffer(GL_COLOR_ATTACHMENT0);
        glDisable(GL_SCISSOR_TEST);
        glBlitFramebuffer(0, 0, src->width, src->height, 0, 0, dst->width, dst->height, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    }
}

static GLenum primitive(unsigned p)
{
    static const GLenum map[] = {GL_POINTS, GL_LINES, GL_LINE_STRIP, GL_TRIANGLES, GL_TRIANGLE_STRIP};
    return p < 5 ? map[p] : GL_TRIANGLES;
}

static void apply_fixed_state(struct pipeline *pl)
{
    const struct ios_metal_pipeline *d = &pl->desc;
    for (unsigned i = 0; i < 4; i++) {
        const struct ios_metal_attachment_blend *b = &d->color[i];
        if (!(cs.colors & (1u << i))) continue;
        glColorMaski(i, !!(b->write_mask & 8), !!(b->write_mask & 4), !!(b->write_mask & 2), !!(b->write_mask & 1));
        if (b->blending) {
            glEnablei(GL_BLEND, i);
            glBlendEquationSeparatei(i, blend_op(b->rgb_op), blend_op(b->alpha_op));
            glBlendFuncSeparatei(i, blend_factor(b->src_rgb), blend_factor(b->dst_rgb),
                                 blend_factor(b->src_alpha), blend_factor(b->dst_alpha));
        } else glDisablei(GL_BLEND, i);
    }
}

static void apply_draw_state(struct pipeline *pl)
{
    apply_fixed_state(pl);
    glUseProgram(pl->program);
    if (cs.depthstencil) {
        const struct ios_metal_depthstencil *d = &cs.depthstencil->desc;
        int has_depth = pl->desc.depth_format != 0;
        if (has_depth && (d->depth_compare != 7 || d->depth_write)) {
            glEnable(GL_DEPTH_TEST);
            glDepthFunc(compare_func(d->depth_compare));
        } else glDisable(GL_DEPTH_TEST);
        glDepthMask(d->depth_write && has_depth);
        if (d->stencil_enabled && pl->desc.stencil_format) {
            glEnable(GL_STENCIL_TEST);
            glStencilFuncSeparate(GL_FRONT, compare_func(d->front.compare), cs.stencil_ref[0], d->front.read_mask);
            glStencilOpSeparate(GL_FRONT, stencil_op(d->front.fail), stencil_op(d->front.depth_fail), stencil_op(d->front.depth_pass));
            glStencilMaskSeparate(GL_FRONT, d->front.write_mask);
            glStencilFuncSeparate(GL_BACK, compare_func(d->back.compare), cs.stencil_ref[1], d->back.read_mask);
            glStencilOpSeparate(GL_BACK, stencil_op(d->back.fail), stencil_op(d->back.depth_fail), stencil_op(d->back.depth_pass));
            glStencilMaskSeparate(GL_BACK, d->back.write_mask);
        } else glDisable(GL_STENCIL_TEST);
    } else {
        glDisable(GL_DEPTH_TEST);
        glDepthMask(GL_FALSE);
        glDisable(GL_STENCIL_TEST);
    }
}

/* Pack both shader stages and optional indices into one GL transfer. */
static size_t upload_draw(struct pipeline *pl, const void *indices, size_t index_bytes)
{
    if (index_bytes > RING_BYTES || (index_bytes && !indices)) return SIZE_MAX;
    /* Index-only uploads need at most four-byte alignment. */
    size_t next = (ring_head + 3) & ~(size_t)3;
    /* Inline command bytes are immutable for this submission. Orphaning
     * the ring would discard their bindings, so rebuild before a wrap. */
    if (cs.constants_applied && !index_bytes) return 0;
    if (next + index_bytes > ring_size) cs.constants_applied = false;
    bool immutable = true;
    struct binding {
        const uint8_t *data;
        uint32_t available, size, offset, slot; /* All ranges fit in RING_BYTES. */
    } bindings[16];
    unsigned count = 0;
    size_t total = 0;
    for (int s = 0; s < 2 && !cs.constants_applied; s++) {
        const struct stage_bindings *st = s ? &pl->fragment : &pl->vertex;
        for (int i = 0; i < st->nbuf; i++) {
            const struct msl_buf *param = &st->buf[i];
            const struct stage_buffer *b = &cs.buffer[s][param->index];
            if (b->contents) immutable = false;
            const uint8_t *data = b->bytes ? b->bytes : b->contents;
            size_t offset = b->bytes ? 0 : b->offset;
            size_t available = offset < b->length ? b->length - offset : 0;
            size_t size = param->size;
            if (!size) {
                /* Pointer parameters cover the bound range, capped at 1 MiB. */
                size = available > (1u << 20) ? 1u << 20 : available;
                size = size ? (size + 15) & ~(size_t)15 : 16;
            }
            total = (total + 255) & ~(size_t)255;
            if (size > RING_BYTES - total) return SIZE_MAX;
            if (!data) available = 0;
            if (available > size) available = size;
            bindings[count++] = (struct binding){available ? data + offset : NULL,
                available, size, total, s * 8 + param->index};
            total += size;
        }
    }
    if (index_bytes) total = (total + 3) & ~(size_t)3;
    if (index_bytes > RING_BYTES - total) return SIZE_MAX;
    size_t bytes = total + index_bytes;
    if (!bytes) return 0;
    if (count) next = (ring_head + 255) & ~(size_t)255;
    size_t at = ring_reserve(next, bytes);
    if (!count) {
        glBufferSubData(GL_ARRAY_BUFFER, at, index_bytes, indices);
        return at;
    }
    uint8_t *dst = glMapBufferRange(GL_ARRAY_BUFFER, at, bytes,
                                   GL_MAP_WRITE_BIT | GL_MAP_UNSYNCHRONIZED_BIT);
    if (!dst) return SIZE_MAX;
    for (unsigned i = 0; i < count; ++i) {
        const struct binding *b = &bindings[i];
        uint8_t *out = dst + b->offset;
        if (b->available) memcpy(out, b->data, b->available);
        if (b->available < b->size) memset(out + b->available, 0, b->size - b->available);
        glBindBufferRange(GL_SHADER_STORAGE_BUFFER, b->slot, ring_buffer, at + b->offset, b->size);
    }
    if (index_bytes) memcpy(dst + total, indices, index_bytes);
    if (!glUnmapBuffer(GL_ARRAY_BUFFER)) return SIZE_MAX;
    cs.constants_applied = immutable;
    return at + total;
}

static void set_texture_binding(unsigned long *slot, unsigned long id)
{
    if (*slot == id) return;
    *slot = id;
    cs.textures_applied = false;
}

static void bind_textures(const struct pipeline *pl)
{
    if (cs.textures_applied) return;
    for (int s = 0; s < 2; s++) {
        const struct stage_bindings *st = s ? &pl->fragment : &pl->vertex;
        for (int i = 0; i < st->ntex; i++) {
            const struct texture_binding *binding = &st->tex[i];
            unsigned unit = s * 16 + binding->index;
            struct texture *t = texture_of(cs.texture[s][binding->index]);
            struct resource *sr = resource_at(cs.sampler[s][binding->sampler], MTL_KIND_SAMPLER);
            glActiveTexture(GL_TEXTURE0 + unit);
            glBindTexture(t ? t->target : binding->target, t ? t->gl : 0);
            glBindSampler(unit, sr ? sr->u.sampler : 0);
        }
    }
    cs.textures_applied = true;
}

static GLenum vertex_type(unsigned format, int *size, int *normalized, int *integer)
{
    *normalized = *integer = 0;
    if (format >= 1 && format <= 3)   { *size = format + 1; return GL_UNSIGNED_BYTE; }
    if (format >= 4 && format <= 6)   { *size = format - 2; return GL_BYTE; }
    if (format >= 7 && format <= 9)   { *size = format - 5; *normalized = 1; return GL_UNSIGNED_BYTE; }
    if (format >= 10 && format <= 12) { *size = format - 8; *normalized = 1; return GL_BYTE; }
    if (format >= 13 && format <= 15) { *size = format - 11; return GL_UNSIGNED_SHORT; }
    if (format >= 16 && format <= 18) { *size = format - 14; return GL_SHORT; }
    if (format >= 19 && format <= 21) { *size = format - 17; *normalized = 1; return GL_UNSIGNED_SHORT; }
    if (format >= 22 && format <= 24) { *size = format - 20; *normalized = 1; return GL_SHORT; }
    if (format >= 25 && format <= 27) { *size = format - 23; return GL_HALF_FLOAT; }
    if (format >= 28 && format <= 31) { *size = format - 27; return GL_FLOAT; }
    if (format >= 32 && format <= 35) { *size = format - 31; *integer = 1; return GL_INT; }
    if (format >= 36 && format <= 39) { *size = format - 35; *integer = 1; return GL_UNSIGNED_INT; }
    if (format == 40) { *size = 4; *normalized = 1; return GL_INT_2_10_10_10_REV; }
    if (format == 41) { *size = 4; *normalized = 1; return GL_UNSIGNED_INT_2_10_10_10_REV; }
    *size = 4;
    return GL_FLOAT;
}

static unsigned vertex_format_bytes(unsigned format)
{
    int size, n, i;
    GLenum t = vertex_type(format, &size, &n, &i);
    unsigned each = (t == GL_UNSIGNED_BYTE || t == GL_BYTE) ? 1 : (t == GL_UNSIGNED_SHORT || t == GL_SHORT || t == GL_HALF_FLOAT) ? 2 : 4;
    return (t == GL_INT_2_10_10_10_REV || t == GL_UNSIGNED_INT_2_10_10_10_REV) ? 4 : each * size;
}

static void bind_vertices(struct pipeline *pl, unsigned base_instance)
{
    if (cs.vertices_applied && cs.base_instance == base_instance) return;
    cs.base_instance = base_instance;
    cs.vertices_applied = true;
    GLuint bound = 0;
    unsigned enabled = 0;
    const struct ios_metal_pipeline *d = &pl->desc;
    for (unsigned mask = pl->attributes; mask; mask &= mask - 1) {
        unsigned a = __builtin_ctz(mask);
        const struct ios_metal_vertex_attribute *attr = &d->attribute[a];
        const struct ios_metal_vertex_layout *lay = &d->layout[attr->buffer];
        const struct stage_buffer *vb = &cs.buffer[0][attr->buffer];
        const uint8_t *contents = vb->bytes ? vb->bytes : vb->contents;
        if (!contents) { glVertexAttrib4f(a, 0, 0, 0, 1); continue; }
        int size, normalized, integer;
        GLenum type = vertex_type(attr->format, &size, &normalized, &integer);
        size_t length = vb->length > vb->offset ? vb->length - vb->offset : 0;
        if (attr->offset >= length) continue;
        size_t offset = vb->offset + attr->offset;
        if (lay->step_function == 0) {
            /* Constant attributes in guest memory are read on every draw. */
            if (vb->contents) cs.vertices_applied = false;
            float v[4] = {0, 0, 0, 1};
            size_t bytes = size * sizeof(float);
            if (type == GL_FLOAT && bytes <= length - attr->offset)
                memcpy(v, contents + offset, bytes);
            glVertexAttrib4fv(a, v);
            continue;
        }
        GLuint buffer = mirror_for(contents, vb->length);
        if (!buffer) { cs.vertices_applied = false; continue; }
        if (bound != buffer) {
            glBindBuffer(GL_ARRAY_BUFFER, buffer);
            bound = buffer;
        }
        enabled |= 1u << a;
        unsigned stride = lay->stride ? lay->stride : vertex_format_bytes(attr->format);
        if (lay->step_function == 2) {
            unsigned rate = lay->step_rate ? lay->step_rate : 1;
            offset += (size_t)(base_instance / rate) * stride;
            glVertexAttribDivisor(a, rate);
        } else glVertexAttribDivisor(a, 0);
        if (integer) glVertexAttribIPointer(a, size, type, stride, (const void *)offset);
        else glVertexAttribPointer(a, size, type, normalized, stride, (const void *)offset);
    }
    /* This VAO belongs exclusively to the Metal context. */
    for (unsigned changed = enabled ^ enabled_attributes; changed; changed &= changed - 1) {
        unsigned a = __builtin_ctz(changed);
        if (enabled & (1u << a)) glEnableVertexAttribArray(a);
        else glDisableVertexAttribArray(a);
    }
    enabled_attributes = enabled;
}

static void exec_draw(const uint64_t *w, bool indexed)
{
    struct pipeline *pl = cs.pipeline;
    if (!pl || !cs.pass || !pl->desc.rasterization) return;
    size_t bytes = 0;
    const uint8_t *indices = NULL;
    if (indexed) {
        size_t width = w[2] ? 4 : 2;
        if (w[1] > RING_BYTES / width || !w[3]) return;
        bytes = width * w[1];
        indices = (const uint8_t *)w[3] + w[4];
    }
    size_t at = upload_draw(pl, indices, bytes);
    if (at == SIZE_MAX) return;
    if (!cs.state_applied) {
        apply_draw_state(pl);
        cs.state_applied = true;
    }
    bind_textures(pl);
    bind_vertices(pl, (unsigned)w[indexed ? 7 : 4]);
    if (!indexed) {
        if (w[3] > 1 || w[4]) glDrawArraysInstanced(primitive((unsigned)w[0]), (GLint)w[1], (GLsizei)w[2], (GLsizei)w[3]);
        else glDrawArrays(primitive((unsigned)w[0]), (GLint)w[1], (GLsizei)w[2]);
        return;
    }
    GLenum type = w[2] ? GL_UNSIGNED_INT : GL_UNSIGNED_SHORT;
    glDrawElementsInstancedBaseVertex(primitive((unsigned)w[0]), (GLsizei)w[1], type, (const void *)at,
                                      (GLsizei)w[5], (GLint)(int64_t)w[6]);
    TRACE("indexed %s count %llu instances %llu GL error %#x\n",pl->desc.vertex_name,
          (unsigned long long)w[1],(unsigned long long)w[5],glGetError());
}

static void exec_blit_texture(const uint64_t *w)
{
    struct texture *src = texture_of(w[0]), *dst = texture_of(w[9]);
    if (!src || !dst) return;
    if (src->block_bytes && !src->bytes_per_pixel && dst->block_bytes && !dst->bytes_per_pixel) {
        glCopyImageSubData(src->gl, src->target, w[1], w[3], w[4],
                           src->target == GL_TEXTURE_3D ? w[5] : w[2],
                           dst->gl, dst->target, w[10], w[12], w[13],
                           dst->target == GL_TEXTURE_3D ? w[14] : w[11],
                           w[6], w[7], w[8]);
        return;
    }
    glBindFramebuffer(GL_READ_FRAMEBUFFER, resolve_fbo_read);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, resolve_fbo_draw);
    attach_texture(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, src, (unsigned)w[1], (unsigned)w[2]);
    attach_texture(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, dst, (unsigned)w[10], (unsigned)w[11]);
    glReadBuffer(GL_COLOR_ATTACHMENT0);
    GLenum draw = GL_COLOR_ATTACHMENT0;
    glDrawBuffers(1, &draw);
    glDisable(GL_SCISSOR_TEST);
    glBlitFramebuffer((GLint)w[3], (GLint)w[4], (GLint)(w[3] + w[6]), (GLint)(w[4] + w[7]),
                      (GLint)w[12], (GLint)w[13], (GLint)(w[12] + w[6]), (GLint)(w[13] + w[7]),
                      GL_COLOR_BUFFER_BIT, GL_NEAREST);
}

static void exec_blit_buffer_to_texture(const uint64_t *w)
{
    struct io_args a = {w[7], w[8], w[9], w[10], w[11], w[12], w[4], w[5], w[6], w[2], w[3],
                        (uint8_t *)w[0] + w[1]};
    job_texture_upload(&a);
}

static void exec_blit_texture_to_buffer(const uint64_t *w)
{
    struct io_args a = {w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7], w[8], w[11], w[12],
                        (uint8_t *)w[9] + w[10]};
    job_texture_read(&a);
}

static void exec_generate_mipmaps(const uint64_t *w)
{
    struct texture *t = texture_of(w[0]);
    if (!t || t->target == GL_TEXTURE_2D_MULTISAMPLE) return;
    glBindTexture(t->target, t->gl);
    glGenerateMipmap(t->target);
}

struct submit_args { const uint64_t *words; size_t count; unsigned long present; };

static struct stage_buffer *update_buffer_slot(const uint64_t *w)
{
    if (w[1] >= 31) return NULL;
    unsigned stage = w[0] & 1;
    cs.constants_applied = false;
    if (!stage) cs.vertices_applied = false;
    return &cs.buffer[stage][w[1]];
}

static int execute_commands(const struct submit_args *a)
{
    submission_bytes = 0;
    memset(&cs, 0, sizeof cs);
    TRACE("submit: %zu words, present texture %lu\n", a->count, a->present);
    for (size_t i = 0; i < a->count;) {
        const uint64_t *w = a->words + i + 1;
        switch (a->words[i]) {
        case MC_PASS_BEGIN: pass_begin((const struct ios_metal_pass *)w); i += 1 + IOS_METAL_PASS_WORDS; continue;
        case MC_PASS_END: pass_end(); i += 2; continue;
        case MC_PIPELINE: {
            struct resource *r = resource_at(w[0], MTL_KIND_PIPELINE);
            struct pipeline *pl = r ? r->u.pipeline : NULL;
            if (cs.pipeline != pl) {
                cs.pipeline = pl;
                cs.state_applied = cs.textures_applied = false;
                cs.constants_applied = cs.vertices_applied = false;
            }
            i += 2; continue;
        }
        case MC_DEPTHSTENCIL: {
            struct resource *r = resource_at(w[0], MTL_KIND_DEPTHSTENCIL);
            cs.depthstencil = r ? r->u.depthstencil : NULL;
            cs.state_applied = false;
            i += 2; continue;
        }
        case MC_BUFFER: {
            struct stage_buffer *slot = update_buffer_slot(w);
            if (slot) *slot = (struct stage_buffer){.contents = (const void *)w[2], .offset = w[3], .length = w[4]};
            i += 6; continue;
        }
        case MC_BUFFER_OFFSET: {
            struct stage_buffer *slot = update_buffer_slot(w);
            if (slot) slot->offset = w[2];
            i += 4; continue;
        }
        case MC_BYTES: {
            struct stage_buffer *slot = update_buffer_slot(w);
            if (slot) *slot = (struct stage_buffer){.bytes = (const uint8_t *)(w + 3), .length = w[2]};
            i += 4 + (w[2] + 7) / 8; continue;
        }
        case MC_TEXTURE:
        case MC_SAMPLER:
            if (w[1] < 16) {
                unsigned long *slots = a->words[i] == MC_TEXTURE ? cs.texture[w[0] & 1] : cs.sampler[w[0] & 1];
                set_texture_binding(&slots[w[1]], w[2]);
            }
            i += 4; continue;
        /* These states are independent of the linked program and blend state. */
        case MC_VIEWPORT:
            glViewport((GLint)bits_double(w[0]), (GLint)bits_double(w[1]),
                       (GLsizei)bits_double(w[2]), (GLsizei)bits_double(w[3]));
            glDepthRangef((float)bits_double(w[4]), (float)bits_double(w[5]));
            i += 7; continue;
        case MC_SCISSOR:
            if (!cs.scissor_enabled) glEnable(GL_SCISSOR_TEST);
            cs.scissor_enabled = true;
            glScissor((GLint)w[0], (GLint)w[1], (GLsizei)w[2], (GLsizei)w[3]);
            i += 5; continue;
        case MC_CULL:
            if (!w[0]) glDisable(GL_CULL_FACE);
            else {
                glEnable(GL_CULL_FACE);
                glCullFace(w[0] == 1 ? GL_FRONT : GL_BACK);
            }
            i += 2; continue;
        case MC_WINDING:
            glFrontFace(w[0] ? GL_CW : GL_CCW);
            i += 2; continue;
        case MC_FILL: i += 2; continue;
        case MC_DEPTH_BIAS:
            if (bits_double(w[0]) != 0 || bits_double(w[1]) != 0) {
                glEnable(GL_POLYGON_OFFSET_FILL);
                glPolygonOffset((float)bits_double(w[1]), (float)bits_double(w[0]));
            } else glDisable(GL_POLYGON_OFFSET_FILL);
            i += 4; continue;
        case MC_STENCIL_REF: cs.state_applied = false; cs.stencil_ref[0] = (unsigned)w[0]; cs.stencil_ref[1] = (unsigned)w[1]; i += 3; continue;
        case MC_BLEND_COLOR: glBlendColor((float)bits_double(w[0]), (float)bits_double(w[1]), (float)bits_double(w[2]), (float)bits_double(w[3])); i += 5; continue;
        case MC_DRAW: TRACE("draw prim %llu start %llu count %llu inst %llu pipeline %p\n", (unsigned long long)w[0], (unsigned long long)w[1], (unsigned long long)w[2], (unsigned long long)w[3], (void *)cs.pipeline); exec_draw(w, false); i += 6; continue;
        case MC_DRAW_INDEXED: exec_draw(w, true); i += 9; continue;
        case MC_BLIT_TEXTURE:
            exec_blit_texture(w);
            if (cs.pass) {
                glBindFramebuffer(GL_FRAMEBUFFER, fbo);
                if (cs.scissor_enabled) glEnable(GL_SCISSOR_TEST);
            }
            i += 16; continue;
        case MC_BLIT_BUFFER_TO_TEXTURE: cs.textures_applied = false; exec_blit_buffer_to_texture(w); i += 14; continue;
        case MC_BLIT_TEXTURE_TO_BUFFER:
            exec_blit_texture_to_buffer(w);
            cs.attachments = NULL; /* Readback replaces color attachment zero. */
            i += 14; continue;
        case MC_BLIT_GENERATE_MIPMAPS: cs.textures_applied = false; exec_generate_mipmaps(w); i += 2; continue;
        default:
            finish_mirrors();
            fprintf(stderr, "[metal-gl] bad command %llu at %zu\n", (unsigned long long)a->words[i], i);
            return -1;
        }
    }
    pass_end();
    finish_mirrors();
    return 0;
}

static int job_submit(void *p)
{
    const struct submit_args *a = p;
    if (execute_commands(a)) return -1;
    if (a->present) {
        struct texture *t = texture_of(a->present);
        if (t) {
            size_t bytes = (size_t)t->width * t->height * 4;
            if (bytes) {
                static int frames;
                static long every = -1;
                if (every < 0) {
                    const char *e = getenv("LUNARIA_SCREENSHOT_EVERY");
                    every = e ? atol(e) : 0;
                }
                bool snapshot = every > 0 && frames % every == 0;
                glBindFramebuffer(GL_READ_FRAMEBUFFER, resolve_fbo_read);
                attach_texture(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, t, 0, 0);
                glReadBuffer(GL_COLOR_ATTACHMENT0);
                bool shared = luna_comp_submit_framebuffer(t->width, t->height, 1, resolve_fbo_read, true);
                uint8_t *frame = shared ? NULL : luna_comp_begin_readback(t->width, t->height, 1);
                /* Only tracing needs a CPU copy when the shared texture is available. */
                uint8_t *pixels = frame;
                if (!pixels && trace_enabled) {
                    pixels = malloc(bytes);
                    if (!pixels) return -1;
                }
                if (pixels || snapshot) glPixelStorei(GL_PACK_ALIGNMENT, 1);
                if (pixels) {
                    glReadPixels(0, 0, t->width, t->height, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
                    if (trace_enabled) {
                        size_t lit = 0;
                        for (size_t k = 0; k < bytes; k += 4) lit += pixels[k] | pixels[k+1] | pixels[k+2];
                        fprintf(stderr, "[metal-gl] present %ux%u, pixel sum %zu, compositor %d\n", t->width, t->height, lit, (int)luna_comp_active());
                    }
                }
                if (snapshot) {
                    const char *dir = getenv("LUNARIA_DUMP_DIR");
                    char path[1024];
                    snprintf(path, sizeof path, "%s/ios_%06d.ppm", dir && *dir ? dir : "/tmp", frames);
                    /* Metal stores the top row at GL y=0. Reuse a CPU frame only if already read. */
                    luna_snapshot_write(t->width, t->height, pixels, false, path, NULL);
                }
                if (frame) luna_comp_end_readback(t->width, t->height, frame, true);
                else free(pixels);
                static struct timespec report;
                struct timespec now_ts;
                clock_gettime(CLOCK_MONOTONIC, &now_ts);
                if (getenv("LUNARIA_TRACE_SCHED") && now_ts.tv_sec - report.tv_sec >= 5) {
                    static int last_frames;
                    fprintf(stderr, "[sched] presented %d frames in the last %ld s\n", frames - last_frames, (long)(now_ts.tv_sec - report.tv_sec));
                    last_frames = frames;
                    report = now_ts;
                }
                luna_touch_test_tick(++frames); /* LUNARIA_TOUCH_TEST / _FRAME / _HOLD / _GAP, shared with Android */
            }
        }
    } else glFlush();
    return 0;
}

/* ---- entry from the guest's system call ------------------------------------------------------------------------- */

int64_t ios_metal_call(uint64_t op, uint64_t block)
{
    const uint64_t *w = arm_exec_a64_image_pointer(block, 8 * 3, 1);
    if (getenv("LUNARIA_TRACE_METAL")) fprintf(stderr, "[metal-gl] call %llu block %#llx\n", (unsigned long long)op, (unsigned long long)block);
    if (!w) return -1;
    switch (op) {
    case MTL_TEXTURE_CREATE: {
        const uint64_t *b = arm_exec_a64_image_pointer(block, 8 * 10, 1);
        if (!b) return -1;
        struct create_texture_args a = {b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7], b[8], b[9]};
        return on_gl(job_texture_create, &a);
    }
    case MTL_TEXTURE_UPLOAD: case MTL_TEXTURE_READ: {
        const uint64_t *b = arm_exec_a64_image_pointer(block, 8 * 12, 1);
        if (!b) return -1;
        struct io_args a = {b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7], b[8], b[9], b[10], (uint8_t *)b[11]};
        return on_gl(op == MTL_TEXTURE_UPLOAD ? job_texture_upload : job_texture_read, &a);
    }
    case MTL_SAMPLER_CREATE: {
        const struct ios_metal_sampler *d = arm_exec_a64_image_pointer(w[1], sizeof *d, 1);
        if (!d) return -1;
        struct sampler_args a = {w[0], *d};
        return on_gl(job_sampler_create, &a);
    }
    case MTL_LIBRARY_CREATE: {
        const char *source = arm_exec_a64_image_pointer(w[1], w[2] ? w[2] : 1, 1);
        if (!source) return -1;
        struct library_args a = {w[0], source, w[2]};
        return on_gl(job_library_create, &a);
    }
    case MTL_PIPELINE_CREATE: {
        const struct ios_metal_pipeline *d = arm_exec_a64_image_pointer(w[1], sizeof *d, 1);
        if (!d) return -1;
        struct pipeline_args a = {w[0], d};
        return on_gl(job_pipeline_create, &a);
    }
    case MTL_DEPTHSTENCIL_CREATE: {
        const struct ios_metal_depthstencil *d = arm_exec_a64_image_pointer(w[1], sizeof *d, 1);
        if (!d) return -1;
        struct depthstencil_args a = {w[0], d};
        return on_gl(job_depthstencil_create, &a);
    }
    case MTL_SUBMIT: {
        const uint64_t *words = w[1] ? arm_exec_a64_image_pointer(w[0], w[1] * 8, 1) : (const uint64_t *)w;
        if (!words) return -1;
        struct submit_args a = {words, w[1], w[2]};
        return on_gl(job_submit, &a);
    }
    case MTL_RELEASE: {
        struct release_args a = {w[0], w[1]};
        return on_gl(job_release, &a);
    }
    }
    return -1;
}

/* ======================================================================================================
 * MSL to GLSL ES 3.20
 *
 * The shaders are the Metal Shading Language produced by Unity's HLSLcc: a C-like subset with vectors,
 * texture methods and attribute-annotated entry points. The translator parses it with real types
 * (GLSL ES has neither implicit conversions nor vector operators for comparisons), and emits
 * one GLSL shader for the requested entry point.
 * ====================================================================================================== */

struct sb { char *p; size_t n, cap; };

static void sb_add(struct sb *b, const char *s, size_t n)
{
    if (b->n + n + 1 > b->cap) {
        size_t cap = b->cap ? b->cap * 2 : 256;
        while (cap < b->n + n + 1) cap *= 2;
        b->p = realloc(b->p, cap);
        b->cap = cap;
    }
    memcpy(b->p + b->n, s, n);
    b->n += n;
    b->p[b->n] = 0;
}
static void sb_puts(struct sb *b, const char *s) { sb_add(b, s, strlen(s)); }
static void sb_printf(struct sb *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

#include <stdarg.h>
static void sb_printf(struct sb *b, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    char tmp[512];
    int n = vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    if (n < (int)sizeof tmp) { sb_add(b, tmp, n); return; }
    char *big = malloc(n + 1);
    va_start(ap, fmt);
    vsnprintf(big, n + 1, fmt, ap);
    va_end(ap);
    sb_add(b, big, n);
    free(big);
}

/* ---- tokens ---- */
enum { TK_END, TK_ID, TK_NUM, TK_PUNCT };
struct tok { int kind; const char *s; };

struct lexer { struct tok *t; size_t n, cap; };

/* Macro expansions and expressions keep stable pointers until translation ends. */
struct string_block { struct string_block *next; size_t used, size; char data[]; };
enum { MACRO_BUCKETS = 64 };
struct macro {
    struct macro *next;
    struct lexer body;
    size_t length;
    char name[];
};
struct pp {
    struct macro *macros[MACRO_BUCKETS];
    int stack[32], depth;   /* 1 = active, 0 = skipping this branch, 2 = branch already taken */
    struct string_block *strings;
    jmp_buf jb;
};

static char *string_space(struct pp *pp, size_t n)
{
    struct string_block *b = pp->strings;
    if (!b || n > b->size - b->used) {
        size_t size = n > 4096 ? n : 4096;
        if (size > SIZE_MAX - sizeof *b || !(b = malloc(sizeof *b + size))) longjmp(pp->jb, 2);
        b->next = pp->strings;
        b->size = size;
        b->used = 0;
        pp->strings = b;
    }
    char *start = b->data + b->used;
    b->used += n;
    return start;
}

static char *save_text(struct pp *pp, const char *s, size_t n)
{
    char *text = string_space(pp, n + 1);
    memcpy(text, s, n);
    text[n] = 0;
    return text;
}

static void lex_push(struct pp *pp, struct lexer *l, struct tok token)
{
    if (l->n == l->cap) {
        size_t cap = l->cap ? l->cap * 2 : 1;
        struct tok *tokens = realloc(l->t, cap * sizeof *tokens);
        if (!tokens) longjmp(pp->jb, 2);
        l->t = tokens;
        l->cap = cap;
    }
    l->t[l->n++] = token;
}

/* Names are slices of the input, not necessarily NUL-terminated. */
static struct macro **macro_slot(struct pp *pp, const char *name, size_t n)
{
    unsigned hash = 0;
    for (size_t i = 0; i < n; ++i) hash = hash * 31 + (unsigned char)name[i];
    struct macro **slot = &pp->macros[hash % MACRO_BUCKETS];
    while (*slot && ((*slot)->length != n || memcmp((*slot)->name, name, n)))
        slot = &(*slot)->next;
    return slot;
}

static void macro_remove(struct macro **slot)
{
    struct macro *m = *slot;
    *slot = m->next;
    free(m->body.t);
    free(m);
}

static int pp_active(struct pp *pp)
{
    for (int i = 0; i < pp->depth; i++) if (pp->stack[i] != 1) return 0;
    return 1;
}

/* Evaluate a preprocessor condition: ! ( ) && || == != < > <= >= defined() numbers and macros. */
struct cond { const char *p; struct pp *pp; };

static long cond_or(struct cond *c);
static void cond_ws(struct cond *c) { while (*c->p == ' ' || *c->p == '\t') c->p++; }

static long cond_primary(struct cond *c)
{
    cond_ws(c);
    if (*c->p == '!') { c->p++; return !cond_primary(c); }
    if (*c->p == '(') { c->p++; long v = cond_or(c); cond_ws(c); if (*c->p == ')') c->p++; return v; }
    if ((*c->p >= '0' && *c->p <= '9')) { char *e; long v = strtol(c->p, &e, 0); c->p = e; return v; }
    if (isalpha((unsigned char)*c->p) || *c->p == '_') {
        const char *s = c->p;
        while (isalnum((unsigned char)*c->p) || *c->p == '_') c->p++;
        size_t n = c->p - s;
        if (n == 7 && !memcmp(s, "defined", 7)) {
            cond_ws(c);
            int paren = *c->p == '(';
            if (paren) c->p++;
            cond_ws(c);
            const char *t = c->p;
            while (isalnum((unsigned char)*c->p) || *c->p == '_') c->p++;
            long v = *macro_slot(c->pp, t, c->p - t) != NULL;
            cond_ws(c);
            if (paren && *c->p == ')') c->p++;
            return v;
        }
        struct macro *m = *macro_slot(c->pp, s, n);
        if (m && m->body.n) return strtol(m->body.t[0].s, NULL, 0);
        return 0;
    }
    return 0;
}

static long cond_cmp(struct cond *c)
{
    long a = cond_primary(c);
    for (;;) {
        cond_ws(c);
        if (!strncmp(c->p, ">=", 2)) { c->p += 2; a = a >= cond_primary(c); }
        else if (!strncmp(c->p, "<=", 2)) { c->p += 2; a = a <= cond_primary(c); }
        else if (!strncmp(c->p, "==", 2)) { c->p += 2; a = a == cond_primary(c); }
        else if (!strncmp(c->p, "!=", 2)) { c->p += 2; a = a != cond_primary(c); }
        else if (*c->p == '>') { c->p++; a = a > cond_primary(c); }
        else if (*c->p == '<') { c->p++; a = a < cond_primary(c); }
        else return a;
    }
}

static long cond_and(struct cond *c)
{
    long a = cond_cmp(c);
    for (;;) { cond_ws(c); if (!strncmp(c->p, "&&", 2)) { c->p += 2; long b = cond_cmp(c); a = a && b; } else return a; }
}

static long cond_or(struct cond *c)
{
    long a = cond_and(c);
    for (;;) { cond_ws(c); if (!strncmp(c->p, "||", 2)) { c->p += 2; long b = cond_and(c); a = a || b; } else return a; }
}

static void lex_text(struct lexer *l, const char *text, size_t length, struct pp *pp, int expand);

static void pp_directive(struct pp *pp, const char *line, size_t n)
{
    char buf[1024];
    if (n >= sizeof buf) n = sizeof buf - 1;
    memcpy(buf, line, n);
    buf[n] = 0;
    const char *p = buf + 1;
    while (*p == ' ' || *p == '\t') p++;
    const char *word = p;
    while (isalpha((unsigned char)*p)) p++;
    size_t wn = p - word;
    while (*p == ' ' || *p == '\t') p++;
    #define IS(w) (wn == sizeof(w) - 1 && !memcmp(word, w, wn))
    if (IS("if") || IS("ifdef") || IS("ifndef")) {
        int value;
        if (IS("if")) { struct cond c = {p, pp}; value = cond_or(&c) != 0; }
        else {
            const char *t = p;
            while (isalnum((unsigned char)*p) || *p == '_') p++;
            value = *macro_slot(pp, t, p - t) != NULL;
            if (IS("ifndef")) value = !value;
        }
        if (pp->depth < 32) pp->stack[pp->depth++] = value ? 1 : 0;
    } else if (IS("elif")) {
        if (pp->depth) {
            int *top = &pp->stack[pp->depth - 1];
            if (*top == 0) { struct cond c = {p, pp}; *top = cond_or(&c) ? 1 : 0; }
            else *top = 2;
        }
    } else if (IS("else")) {
        if (pp->depth) { int *top = &pp->stack[pp->depth - 1]; *top = *top == 0 ? 1 : 2; }
    } else if (IS("endif")) {
        if (pp->depth) pp->depth--;
    } else if (pp_active(pp) && IS("define")) {
        const char *t = p;
        while (isalnum((unsigned char)*p) || *p == '_') p++;
        size_t nn = p - t;
        if (*p == '(') return; /* function-like macros are not used by the generated shaders */
        struct macro **slot = macro_slot(pp, t, nn);
        struct macro *m = *slot;
        if (!m) {
            m = calloc(1, sizeof *m + nn);
            if (!m) longjmp(pp->jb, 2);
            m->length = nn;
            memcpy(m->name, t, nn);
            *slot = m;
        } else m->body.n = 0;
        lex_text(&m->body, p, strlen(p), pp, 0);
    } else if (pp_active(pp) && IS("undef")) {
        const char *t = p;
        while (isalnum((unsigned char)*p) || *p == '_') p++;
        struct macro **slot = macro_slot(pp, t, p - t);
        if (*slot) macro_remove(slot);
    }
    #undef IS
}

/* Punctuation is immutable and shared across all tokens. */
static const char *punctuation(const char *p, size_t left)
{
    static const char single[128][2] = {
        ['(']="(", [')']=")", ['[']="[", [']']="]", ['{']="{", ['}']="}", [';']=";", [',']=",", ['.']=".", ['?']="?", [':']=":",
        ['+']="+", ['-']="-", ['*']="*", ['/']="/", ['%']="%", ['<']="<", ['>']=">", ['=']="=", ['!']="!", ['&']="&", ['|']="|", ['^']="^", ['~']="~"
    };
    if (left >= 2 && strchr("<>=!&|+-*/%^:", *p)) {
        static const char ops[][4] = {"<<=", ">>=", "<<", ">>", "<=", ">=", "==", "!=", "&&", "||",
                                "++", "--", "+=", "-=", "*=", "/=", "%=", "&=", "|=", "^=", "::", "->"};
        for (size_t i = 0; i < sizeof ops / sizeof *ops; ++i)
            if (p[0] == ops[i][0] && p[1] == ops[i][1] &&
                (!ops[i][2] || (left >= 3 && p[2] == ops[i][2]))) return ops[i];
    }
    unsigned c = (unsigned char)*p;
    return c < 128 && single[c][0] ? single[c] : NULL;
}

static void lex_text(struct lexer *l, const char *text, size_t length, struct pp *pp, int expand)
{
    const char *p = text, *end = text + length;
    int line_start = 1;
    while (p < end) {
        if (*p == '\n') { line_start = 1; p++; continue; }
        if (*p == ' ' || *p == '\t' || *p == '\r') { p++; continue; }
        if (p + 1 < end && p[0] == '/' && p[1] == '/') { while (p < end && *p != '\n') p++; continue; }
        if (p + 1 < end && p[0] == '/' && p[1] == '*') { p += 2; while (p + 1 < end && !(p[0] == '*' && p[1] == '/')) p++; p += 2; continue; }
        if (*p == '#' && line_start) {
            const char *e = p;
            while (e < end && *e != '\n') {
                if (*e == '\\' && e + 1 < end && e[1] == '\n') e++;
                e++;
            }
            if (expand) pp_directive(pp, p, e - p);
            p = e;
            continue;
        }
        line_start = 0;
        if (expand && !pp_active(pp)) { p++; continue; }
        if (isalpha((unsigned char)*p) || *p == '_') {
            const char *s = p;
            while (p < end && (isalnum((unsigned char)*p) || *p == '_')) p++;
            size_t n = p - s;
            struct macro *m = expand ? *macro_slot(pp, s, n) : NULL;
            if (m) {
                for (size_t i = 0; i < m->body.n; i++) lex_push(pp, l, m->body.t[i]);
                continue;
            }
            /* Namespaces are dropped: metal::, fast::, precise::. */
            if ((n == 5 && !memcmp(s, "metal", 5)) || (n == 4 && !memcmp(s, "fast", 4)) || (n == 7 && !memcmp(s, "precise", 7))) {
                const char *q = p;
                while (q < end && (*q == ' ' || *q == '\t')) q++;
                if (q + 1 < end && q[0] == ':' && q[1] == ':') { p = q + 2; continue; }
            }
            lex_push(pp, l, (struct tok){TK_ID, save_text(pp, s, n)});
            continue;
        }
        if (isdigit((unsigned char)*p) || (*p == '.' && p + 1 < end && isdigit((unsigned char)p[1]))) {
            const char *s = p;
            if (p[0] == '0' && p + 1 < end && (p[1] == 'x' || p[1] == 'X')) { p += 2; while (p < end && isxdigit((unsigned char)*p)) p++; }
            else {
                while (p < end && (isdigit((unsigned char)*p) || *p == '.')) p++;
                if (p < end && (*p == 'e' || *p == 'E')) { p++; if (p < end && (*p == '+' || *p == '-')) p++; while (p < end && isdigit((unsigned char)*p)) p++; }
            }
            while (p < end && (*p == 'f' || *p == 'h' || *p == 'u' || *p == 'U' || *p == 'F' || *p == 'H')) p++;
            lex_push(pp, l, (struct tok){TK_NUM, save_text(pp, s, p - s)});
            continue;
        }
        const char *op = punctuation(p, end - p);
        lex_push(pp, l, (struct tok){TK_PUNCT, op ? op : save_text(pp, p, 1)});
        p += op ? strlen(op) : 1;
    }
}

/* ---- types ---- */
enum { B_VOID, B_BOOL, B_INT, B_UINT, B_FLOAT, B_STRUCT, B_TEX, B_SAMPLER };
enum { TX_2D = 1, TX_3D, TX_CUBE, TX_2DARRAY, TX_DEPTH2D, TX_DEPTHCUBE, TX_DEPTH2DARRAY };

struct ty { int base, n, cols, bits, packed, sidx, arr, tk; };

static struct ty mk(int base, int n) { struct ty t = {base, n, 0, 32, 0, 0, 0, 0}; return t; }

static int rank_of(int base)
{
    switch (base) { case B_BOOL: return 0; case B_INT: return 1; case B_UINT: return 2; case B_FLOAT: return 3; }
    return -1;
}

struct member { char name[64]; struct ty t; int attr, flat; long value; char user[64]; unsigned offset; };
enum { A_NONE, A_ATTRIBUTE, A_USER, A_POSITION, A_COLOR, A_DEPTH, A_POINT_SIZE, A_CLIP, A_VERTEX_ID, A_INSTANCE_ID,
       A_FRONT_FACING, A_BUFFER, A_TEXTURE, A_SAMPLER, A_STAGE_IN, A_BASE_INSTANCE, A_BASE_VERTEX, A_SAMPLE_ID };

struct sdef { char name[64]; struct member m[96]; int count; unsigned size, align; };

enum { S_VAR, S_BUFSTRUCT, S_BUFPTR, S_INPUT, S_OUTPUT, S_TEX, S_SAMPLER, S_EXPR };
struct sym { char name[64]; struct ty t; int kind, idx, sidx; char glsl[96]; };
struct func { char name[64]; struct ty ret; };

struct ex {
    char *s;
    struct ty t;
    int bufref;          /* the value lives in a constant buffer: s holds the byte offset */
    int buf;
    int sym;             /* texture or sampler symbol */
};

struct tr {
    struct lexer lx;
    size_t pos;
    struct pp pp;
    struct sdef *structs; int nstructs, cstructs;
    struct sym syms[512]; int nsyms;
    int scope[64], nscope;
    struct func funcs[64]; int nfuncs;
    char *err; size_t err_size;
    int vertex;
    struct sb globals, helpers, main_body, final;
    struct msl_stage *st;
    int buf_used[32];
    unsigned buf_size[32];
    int in_used[96];
    int out_sidx, in_sidx;
    int tex_shadow[16], tex_sampler[16], tex_kind[16];
    const struct ios_metal_constants *constants;       /* the function constants the entry point is specialised with */
    int in_main;
    int ret_plain;
    struct ty ret_ty;
};

static char *xs(struct tr *t, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static char *xs(struct tr *t, const char *fmt, ...)
{
    va_list ap;
    /* Format in the unused tail. Only a block boundary needs a retry. */
    struct string_block *b = t->pp.strings;
    size_t available = b ? b->size - b->used : 0;
    char *s = b ? b->data + b->used : NULL;
    va_start(ap, fmt);
    int n = vsnprintf(s, available, fmt, ap);
    va_end(ap);
    if (n < 0) longjmp(t->pp.jb, 2);
    if ((size_t)n < available) {
        b->used += (size_t)n + 1;
        return s;
    }
    s = string_space(&t->pp, (size_t)n + 1);
    va_start(ap, fmt);
    vsnprintf(s, (size_t)n + 1, fmt, ap);
    va_end(ap);
    return s;
}

static void fail(struct tr *t, const char *fmt, ...) __attribute__((noreturn, format(printf, 2, 3)));
static void fail(struct tr *t, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    char msg[200];
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    const char *near = t->pos < t->lx.n ? t->lx.t[t->pos].s : "<end>";
    snprintf(t->err, t->err_size, "%s (near '%s', token %zu)", msg, near, t->pos);
    longjmp(t->pp.jb, 1);
}

/* ---- token access ---- */
static const char *tk(struct tr *t) { return t->pos < t->lx.n ? t->lx.t[t->pos].s : ""; }
static int tk_kind(struct tr *t) { return t->pos < t->lx.n ? t->lx.t[t->pos].kind : TK_END; }
static const char *tk_at(struct tr *t, size_t k) { return t->pos + k < t->lx.n ? t->lx.t[t->pos + k].s : ""; }
static int is(struct tr *t, const char *s) { return t->pos < t->lx.n && !strcmp(t->lx.t[t->pos].s, s); }
static int accept_token(struct tr *t, const char *s) { if (is(t, s)) { t->pos++; return 1; } return 0; }
static void expect(struct tr *t, const char *s) { if (!accept_token(t, s)) fail(t, "expected '%s'", s); }
static const char *ident(struct tr *t)
{
    if (tk_kind(t) != TK_ID) fail(t, "identifier expected");
    return t->lx.t[t->pos++].s;
}

/* ---- type names ---- */
static int scalar_base(const char *s, int *bits)
{
    *bits = 32;
    if (luna_streq(s, "float")) return B_FLOAT;
    if (luna_streq(s, "half")) { *bits = 16; return B_FLOAT; }
    if (luna_streq(s, "int")) return B_INT;
    if (luna_streq(s, "uint")) return B_UINT;
    if (luna_streq(s, "short")) { *bits = 16; return B_INT; }
    if (luna_streq(s, "ushort")) { *bits = 16; return B_UINT; }
    if (luna_streq(s, "char")) { *bits = 8; return B_INT; }
    if (luna_streq(s, "uchar")) { *bits = 8; return B_UINT; }
    if (luna_streq(s, "bool")) { *bits = 8; return B_BOOL; }
    return -1;
}

/* Parse a builtin type spelled as one identifier; 0 if it is not one. */
static int builtin_type(const char *name, struct ty *out)
{
    struct ty r = mk(B_VOID, 1);
    if (luna_streq(name, "void")) { *out = r; return 1; }
    static const char *const sized[][2] = {{"uint32_t", "uint"}, {"int32_t", "int"}, {"uint16_t", "ushort"},
                                           {"int16_t", "short"}, {"uint8_t", "uchar"}, {"int8_t", "char"}};
    for (unsigned i = 0; i < sizeof sized / sizeof *sized; i++)
        if (!strcmp(name, sized[i][0])) name = sized[i][1];
    if (!strncmp(name, "packed_", 7)) { r.packed = 1; name += 7; }
    char base[16];
    size_t n = 0;
    while (name[n] && !isdigit((unsigned char)name[n]) && n < sizeof base - 1) { base[n] = name[n]; n++; }
    base[n] = 0;
    int bits, b = scalar_base(base, &bits);
    if (b < 0) return 0;
    r.base = b; r.bits = bits;
    const char *rest = name + n;
    if (!*rest) { *out = r; return 1; }
    if (rest[0] >= '2' && rest[0] <= '4' && !rest[1]) { r.n = rest[0] - '0'; *out = r; return 1; }
    if (rest[0] >= '2' && rest[0] <= '4' && rest[1] == 'x' && rest[2] >= '2' && rest[2] <= '4' && !rest[3] && b == B_FLOAT) {
        r.cols = rest[0] - '0'; r.n = rest[2] - '0'; *out = r; return 1;
    }
    return 0;
}

static struct sdef *struct_find(struct tr *t, const char *name)
{
    for (int i = 0; i < t->nstructs; i++) if (!strcmp(t->structs[i].name, name)) return &t->structs[i];
    return NULL;
}

static int is_qualifier(const char *s)
{
    return luna_streq(s, "const") || luna_streq(s, "constant") || luna_streq(s, "device") || luna_streq(s, "thread") ||
           luna_streq(s, "threadgroup") || luna_streq(s, "static") || luna_streq(s, "constexpr") || luna_streq(s, "volatile");
}

static int texture_kind(const char *s)
{
    if (luna_streq(s, "texture2d")) return TX_2D;
    if (luna_streq(s, "texture3d")) return TX_3D;
    if (luna_streq(s, "texturecube")) return TX_CUBE;
    if (luna_streq(s, "texture2d_array")) return TX_2DARRAY;
    if (luna_streq(s, "depth2d")) return TX_DEPTH2D;
    if (luna_streq(s, "depthcube")) return TX_DEPTHCUBE;
    if (luna_streq(s, "depth2d_array")) return TX_DEPTH2DARRAY;
    return 0;
}

static int is_type_start(struct tr *t)
{
    if (tk_kind(t) != TK_ID) return 0;
    const char *s = tk(t);
    struct ty tmp;
    if (is_qualifier(s)) return 1;
    if (builtin_type(s, &tmp)) return 1;
    if (struct_find(t, s)) return 1;
    return texture_kind(s) || luna_streq(s, "sampler");
}

struct tqual { int constant, device, thread; };

static int parse_type(struct tr *t, struct ty *ty, struct tqual *q)
{
    struct tqual local = {0};
    if (!q) q = &local;
    while (tk_kind(t) == TK_ID && is_qualifier(tk(t))) {
        if (!strcmp(tk(t), "constant")) q->constant = 1;
        if (!strcmp(tk(t), "device")) q->device = 1;
        if (!strcmp(tk(t), "thread")) q->thread = 1;
        t->pos++;
    }
    if (tk_kind(t) != TK_ID) return 0;
    const char *s = tk(t);
    if (builtin_type(s, ty)) { t->pos++; return 1; }
    struct sdef *sd = struct_find(t, s);
    if (sd) { *ty = mk(B_STRUCT, 1); ty->sidx = (int)(sd - t->structs); t->pos++; return 1; }
    int kind = texture_kind(s);
    if (kind) {
        t->pos++;
        *ty = mk(B_TEX, 1);
        ty->tk = kind;
        if (accept_token(t, "<")) { int depth = 1; while (depth && t->pos < t->lx.n) { if (is(t, "<")) depth++; if (is(t, ">")) depth--; t->pos++; } }
        return 1;
    }
    if (luna_streq(s, "sampler")) { t->pos++; *ty = mk(B_SAMPLER, 1); return 1; }
    return 0;
}

static const char *ty_name(struct tr *t, struct ty y)
{
    static const char *vec_f[] = {"float", "vec2", "vec3", "vec4"};
    static const char *vec_i[] = {"int", "ivec2", "ivec3", "ivec4"};
    static const char *vec_u[] = {"uint", "uvec2", "uvec3", "uvec4"};
    static const char *vec_b[] = {"bool", "bvec2", "bvec3", "bvec4"};
    if (y.cols) return y.cols == y.n ? xs(t, "mat%d", y.cols) : xs(t, "mat%dx%d", y.cols, y.n);
    switch (y.base) {
    case B_FLOAT: return vec_f[y.n - 1];
    case B_INT: return vec_i[y.n - 1];
    case B_UINT: return vec_u[y.n - 1];
    case B_BOOL: return vec_b[y.n - 1];
    case B_VOID: return "void";
    }
    fail(t, "type has no GLSL spelling");
}

/* ---- MSL memory layout of a type (constant buffers are read as raw bytes) ---- */
static void ty_layout(struct tr *t, struct ty y, unsigned *size, unsigned *align)
{
    unsigned elem;
    if (y.base == B_STRUCT) {
        struct sdef *sd = &t->structs[y.sidx];
        *size = sd->size; *align = sd->align;
    } else {
        elem = y.bits / 8;
        if (y.cols) { unsigned a = elem * (y.n == 3 ? 4 : y.n); *size = a * y.cols; *align = a; }
        else if (y.n == 1) { *size = *align = elem; }
        else if (y.packed) { *size = elem * y.n; *align = elem; }
        else { unsigned a = elem * (y.n == 3 ? 4 : y.n); *size = a; *align = a; }
    }
    if (y.arr > 0) {
        unsigned stride = (*size + *align - 1) & ~(*align - 1);
        *size = stride * y.arr;
    }
}

static unsigned ty_stride(struct tr *t, struct ty y)
{
    unsigned s, a;
    struct ty e = y;
    e.arr = 0;
    ty_layout(t, e, &s, &a);
    return (s + a - 1) & ~(a - 1);
}

/* ---- symbols ---- */
static struct sym *sym_find(struct tr *t, const char *name)
{
    for (int i = t->nsyms - 1; i >= 0; i--) if (!strcmp(t->syms[i].name, name)) return &t->syms[i];
    return NULL;
}

static struct sym *sym_add(struct tr *t, const char *name, struct ty ty, int kind)
{
    if (t->nsyms >= 512) fail(t, "too many symbols");
    struct sym *s = &t->syms[t->nsyms++];
    memset(s, 0, sizeof *s);
    snprintf(s->name, sizeof s->name, "%s", name);
    s->t = ty;
    s->kind = kind;
    snprintf(s->glsl, sizeof s->glsl, "m_%s", name);
    return s;
}

static void scope_push(struct tr *t) { t->scope[t->nscope++] = t->nsyms; }
static void scope_pop(struct tr *t) { t->nsyms = t->scope[--t->nscope]; }

/* ---- expressions ---- */
static struct ex ev(char *s, struct ty ty) { struct ex e = {s, ty, 0, 0, -1}; return e; }
static struct ex parse_assign(struct tr *t);
static struct ex parse_ternary(struct tr *t);

/* Constant buffer access: the load of a scalar or vector at a byte offset. */
static struct ex buf_load(struct tr *t, struct ex e)
{
    struct ty y = e.t;
    if (y.base == B_STRUCT || y.arr) fail(t, "constant buffer aggregate used as a value");
    const char *w = xs(t, "w_%d", e.buf + (t->vertex ? 0 : 8));
    if (y.cols) {
        unsigned col = ty_stride(t, (struct ty){y.base, y.n, 0, y.bits, 0, 0, 0, 0});
        struct sb b = {0};
        sb_printf(&b, "%s(", ty_name(t, y));
        for (int c = 0; c < y.cols; c++) {
            struct ex ce = {xs(t, "(%s + %uu)", e.s, col * c), (struct ty){y.base, y.n, 0, y.bits, 0, 0, 0, 0}, 1, e.buf, -1};
            struct ex v = buf_load(t, ce);
            sb_printf(&b, "%s%s", c ? ", " : "", v.s);
        }
        sb_puts(&b, ")");
        struct ex r = ev(xs(t, "%s", b.p), y);
        free(b.p);
        return r;
    }
    const char *kind = NULL;
    if (y.bits == 32) kind = y.base == B_FLOAT ? "LDF" : y.base == B_INT ? "LDI" : "LDU";
    else if (y.bits == 16) kind = y.base == B_FLOAT ? "LDH" : y.base == B_INT ? "LDS" : "LDUS";
    else if (y.base == B_BOOL) kind = "LDB";
    if (!kind) fail(t, "unsupported constant buffer element type");
    if (y.bits != 32 && y.n > 1 && y.base != B_FLOAT) fail(t, "unsupported narrow integer vector in constant buffer");
    return ev(xs(t, "%s%d(%s, %s)", kind, y.n, w, e.s), (struct ty){y.base, y.n, 0, 32, 0, 0, 0, 0});
}

static struct ex val(struct tr *t, struct ex e) { return e.bufref ? buf_load(t, e) : e; }

static struct ex conv(struct tr *t, struct ex e, int base)
{
    e = val(t, e);
    if (e.t.base == base || e.t.base > B_FLOAT || e.t.base < B_BOOL || e.t.cols) return e;
    struct ty y = e.t;
    y.base = base;
    y.bits = 32;
    return ev(xs(t, "%s(%s)", ty_name(t, y), e.s), y);
}

static struct ex to_bool(struct tr *t, struct ex e)
{
    e = val(t, e);
    if (e.t.base == B_BOOL) return e;
    if (e.t.n != 1) fail(t, "vector used as a condition");
    return ev(xs(t, "(%s != %s)", e.s, e.t.base == B_FLOAT ? "0.0" : e.t.base == B_UINT ? "0u" : "0"), mk(B_BOOL, 1));
}

static int max_base(struct ex *a, int n)
{
    int base = B_BOOL;
    for (int i = 0; i < n; i++) if (rank_of(a[i].t.base) > rank_of(base)) base = a[i].t.base;
    return base;
}

static struct ex swizzle(struct tr *t, struct ex e, const char *name)
{
    e = val(t, e);
    size_t n = strlen(name);
    if (n < 1 || n > 4 || e.t.arr || e.t.base > B_FLOAT) fail(t, "bad member '%s'", name);
    for (size_t i = 0; i < n; i++) if (!strchr("xyzwrgbastpq", name[i])) fail(t, "bad swizzle '%s'", name);
    struct ty y = e.t;
    y.n = (int)n;
    y.cols = 0;
    if (e.t.n == 1) {
        /* A scalar swizzled by repeating its only component. */
        if (n == 1) return e;
        return ev(xs(t, "%s(%s)", ty_name(t, y), e.s), y);
    }
    return ev(xs(t, "%s.%s", e.s, name), y);
}

static struct ex arith(struct tr *t, const char *op, struct ex a, struct ex b)
{
    a = val(t, a);
    b = val(t, b);
    if (a.t.cols || b.t.cols) {
        struct ty r = a.t.cols ? a.t : b.t;
        if (a.t.cols && b.t.cols) { r = a.t; r.cols = b.t.cols; }
        else if (a.t.cols && b.t.n > 1 && !b.t.cols) { r = mk(B_FLOAT, a.t.n); }
        else if (b.t.cols && a.t.n > 1 && !a.t.cols) { r = mk(B_FLOAT, b.t.cols); }
        return ev(xs(t, "(%s %s %s)", a.s, op, b.s), r);
    }
    int base = rank_of(a.t.base) >= rank_of(b.t.base) ? a.t.base : b.t.base;
    if (base == B_BOOL) base = B_INT;
    a = conv(t, a, base);
    b = conv(t, b, base);
    struct ty r = mk(base, a.t.n > b.t.n ? a.t.n : b.t.n);
    return ev(xs(t, "(%s %s %s)", a.s, op, b.s), r);
}

static struct ex compare(struct tr *t, const char *op, struct ex a, struct ex b)
{
    a = val(t, a);
    b = val(t, b);
    int base = rank_of(a.t.base) >= rank_of(b.t.base) ? a.t.base : b.t.base;
    a = conv(t, a, base);
    b = conv(t, b, base);
    int n = a.t.n > b.t.n ? a.t.n : b.t.n;
    if (n == 1) return ev(xs(t, "(%s %s %s)", a.s, op, b.s), mk(B_BOOL, 1));
    if (a.t.n == 1) a = ev(xs(t, "%s(%s)", ty_name(t, mk(base, n)), a.s), mk(base, n));
    if (b.t.n == 1) b = ev(xs(t, "%s(%s)", ty_name(t, mk(base, n)), b.s), mk(base, n));
    const char *fn = luna_streq(op, "<") ? "lessThan" : luna_streq(op, ">") ? "greaterThan" : luna_streq(op, "<=") ? "lessThanEqual" :
                     luna_streq(op, ">=") ? "greaterThanEqual" : luna_streq(op, "==") ? "equal" : "notEqual";
    return ev(xs(t, "%s(%s, %s)", fn, a.s, b.s), mk(B_BOOL, n));
}

static void parse_args_list(struct tr *t, struct ex *args, int *count, int max)
{
    *count = 0;
    expect(t, "(");
    if (!is(t, ")")) {
        do {
            if (*count >= max) fail(t, "too many arguments");
            args[(*count)++] = parse_assign(t);
        } while (accept_token(t, ","));
    }
    expect(t, ")");
}

static struct ex join_args(struct tr *t, const char *fn, struct ex *a, int n, struct ty result)
{
    size_t length[16], prefix = strlen(fn), size = prefix + 3;
    if (n > 16) fail(t, "too many arguments");
    for (int i = 0; i < n; ++i) {
        a[i] = val(t, a[i]);
        length[i] = strlen(a[i].s);
        if (size > SIZE_MAX - 2 - length[i]) longjmp(t->pp.jb, 2);
        size += length[i] + (i ? 2 : 0);
    }
    char *call = string_space(&t->pp, size);
    memcpy(call, fn, prefix);
    char *p = call + prefix;
    *p++ = '(';
    for (int i = 0; i < n; ++i) {
        if (i) { *p++ = ','; *p++ = ' '; }
        memcpy(p, a[i].s, length[i]);
        p += length[i];
    }
    *p++ = ')';
    *p = 0;
    return ev(call, result);
}

static void unify(struct tr *t, struct ex *a, int n)
{
    int base = max_base(a, n);
    if (base == B_BOOL) return;
    for (int i = 0; i < n; i++) a[i] = conv(t, a[i], base);
}

static int max_n(struct ex *a, int n) { int m = 1; for (int i = 0; i < n; i++) if (a[i].t.n > m) m = a[i].t.n; return m; }

/* Builtin functions: name, GLSL name, kind. */
enum { F_UNARY, F_BINARY, F_TERNARY, F_SCALAR, F_BOOLVEC, F_ANYALL };
static const struct { const char *msl, *glsl; int kind; } builtins[] = {
    {"abs","abs",F_UNARY},{"sign","sign",F_UNARY},{"floor","floor",F_UNARY},{"ceil","ceil",F_UNARY},
    {"fract","fract",F_UNARY},{"trunc","trunc",F_UNARY},{"round","round",F_UNARY},{"rint","roundEven",F_UNARY},
    {"sqrt","sqrt",F_UNARY},{"rsqrt","inversesqrt",F_UNARY},{"exp","exp",F_UNARY},{"exp2","exp2",F_UNARY},
    {"log","log",F_UNARY},{"log2","log2",F_UNARY},{"sin","sin",F_UNARY},{"cos","cos",F_UNARY},{"tan","tan",F_UNARY},
    {"asin","asin",F_UNARY},{"acos","acos",F_UNARY},{"atan","atan",F_UNARY},{"sinh","sinh",F_UNARY},
    {"cosh","cosh",F_UNARY},{"tanh","tanh",F_UNARY},{"normalize","normalize",F_UNARY},
    {"dfdx","dFdx",F_UNARY},{"dfdy","dFdy",F_UNARY},{"fwidth","fwidth",F_UNARY},{"transpose","transpose",F_UNARY},
    {"min","min",F_BINARY},{"max","max",F_BINARY},{"pow","pow",F_BINARY},{"atan2","atan",F_BINARY},
    {"step","step",F_BINARY},{"cross","cross",F_BINARY},{"reflect","reflect",F_BINARY},
    {"clamp","clamp",F_TERNARY},{"mix","mix",F_TERNARY},{"smoothstep","smoothstep",F_TERNARY},{"fma","fma",F_TERNARY},
    {"length","length",F_SCALAR},{"distance","distance",F_SCALAR},{"dot","dot",F_SCALAR},
    {"isnan","isnan",F_BOOLVEC},{"isinf","isinf",F_BOOLVEC},{"any","any",F_ANYALL},{"all","all",F_ANYALL},
    {NULL,NULL,0}
};

static struct ex parse_texture_method(struct tr *t, struct ex tex, const char *method);

static struct ex call_builtin(struct tr *t, const char *name)
{
    struct ex a[8];
    int n;
    parse_args_list(t, a, &n, 8);
    for (int i = 0; i < n; i++) if (a[i].s && a[i].s[0] != '\1') a[i] = val(t, a[i]);
    if (luna_streq(name, "saturate")) {
        a[0] = conv(t, a[0], B_FLOAT);
        return ev(xs(t, "clamp(%s, 0.0, 1.0)", a[0].s), a[0].t);
    }
    if (luna_streq(name, "fmod")) {
        unify(t, a, 2);
        struct ty r = mk(B_FLOAT, max_n(a, 2));
        return ev(xs(t, "(%s - %s * trunc(%s / %s))", a[0].s, a[1].s, a[0].s, a[1].s), r);
    }
    if (luna_streq(name, "isfinite")) return ev(xs(t, "(!isnan(%s) && !isinf(%s))", a[0].s, a[0].s), mk(B_BOOL, 1));
    if (luna_streq(name, "length_squared")) return ev(xs(t, "dot(%s, %s)", a[0].s, a[0].s), mk(B_FLOAT, 1));
    if (luna_streq(name, "select")) {
        a[0] = val(t, a[0]); a[1] = val(t, a[1]);
        struct ex sel[2] = {a[0], a[1]};
        unify(t, sel, 2);
        struct ex c = val(t, a[2]);
        struct ty r = sel[0].t;
        if (c.t.base != B_BOOL) c = to_bool(t, c);
        r.n = sel[0].t.n > sel[1].t.n ? sel[0].t.n : sel[1].t.n;
        return ev(xs(t, "mix(%s, %s, %s)", sel[0].s, sel[1].s, c.s), r);
    }
    if (luna_streq(name, "level") || luna_streq(name, "bias") || luna_streq(name, "gradient2d") || luna_streq(name, "gradientcube") ||
        luna_streq(name, "gradient3d") || luna_streq(name, "min_lod_clamp")) {
        struct sb b = {0};
        sb_printf(&b, "\1%s", name);
        for (int i = 0; i < n; i++) sb_printf(&b, "\2%s", conv(t, a[i], B_FLOAT).s);
        struct ex r = ev(xs(t, "%s", b.p), mk(B_VOID, 1));
        free(b.p);
        return r;
    }
    if (luna_streq(name, "popcount")) return ev(xs(t, "uint(bitCount(%s))", a[0].s), mk(B_UINT, a[0].t.n));
    if (luna_streq(name, "mulhi") || luna_streq(name, "ctz") || luna_streq(name, "clz")) fail(t, "unsupported builtin '%s'", name);
    for (int i = 0; builtins[i].msl; i++) {
        if (strcmp(builtins[i].msl, name)) continue;
        switch (builtins[i].kind) {
        case F_UNARY:
            if (a[0].t.base == B_INT || a[0].t.base == B_UINT) { if (strcmp(name, "abs") && strcmp(name, "sign")) a[0] = conv(t, a[0], B_FLOAT); }
            return join_args(t, builtins[i].glsl, a, 1, a[0].t);
        case F_BINARY: case F_TERNARY: {
            int count = builtins[i].kind == F_BINARY ? 2 : 3;
            if (n < count) fail(t, "too few arguments to '%s'", name);
            if (luna_streq(name, "mix") && a[2].t.base == B_BOOL) {
                struct ex m[2] = {a[0], a[1]};
                unify(t, m, 2);
                a[0] = m[0]; a[1] = m[1];
            } else unify(t, a, count);
            if (luna_streq(name, "fma") || luna_streq(name, "pow") || luna_streq(name, "atan2") || luna_streq(name, "cross") ||
                luna_streq(name, "reflect") || (luna_streq(name, "mix") && a[2].t.base != B_BOOL)) {
                int width = max_n(a, count), from = luna_streq(name, "mix") ? 2 : count;
                for (int k = 0; k < from; k++)
                    if (a[k].t.n == 1 && width > 1)
                        a[k] = ev(xs(t, "%s(%s)", ty_name(t, mk(a[k].t.base, width)), a[k].s), mk(a[k].t.base, width));
            }
            struct ty r = a[0].t;
            r.n = max_n(a, count);
            if (luna_streq(name, "step")) r = a[1].t;
            return join_args(t, builtins[i].glsl, a, count, r);
        }
        case F_SCALAR: {
            unify(t, a, n);
            return join_args(t, builtins[i].glsl, a, n, mk(B_FLOAT, 1));
        }
        case F_BOOLVEC: return join_args(t, builtins[i].glsl, a, 1, mk(B_BOOL, a[0].t.n));
        case F_ANYALL: return join_args(t, builtins[i].glsl, a, 1, mk(B_BOOL, 1));
        }
    }
    fail(t, "unknown function '%s'", name);
}

static struct ex parse_primary(struct tr *t)
{
    if (tk_kind(t) == TK_NUM) {
        const char *s = t->lx.t[t->pos++].s;
        size_t n = strlen(s);
        int hex = n > 1 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X');
        char buf[64];
        snprintf(buf, sizeof buf, "%s", s);
        size_t bn = strlen(buf);
        int is_float = 0, is_uint = 0;
        while (bn && (strchr(hex ? "uU" : "fFhHuU", buf[bn - 1]))) {
            if (!hex && strchr("fFhH", buf[bn - 1])) is_float = 1;
            if (strchr("uU", buf[bn - 1])) is_uint = 1;
            buf[--bn] = 0;
        }
        if (!hex && (strchr(buf, '.') || strchr(buf, 'e') || strchr(buf, 'E'))) is_float = 1;
        if (is_float) {
            if (!strchr(buf, '.') && !strchr(buf, 'e') && !strchr(buf, 'E')) strcat(buf, ".0");
            else if (buf[strlen(buf) - 1] == '.') strcat(buf, "0");
            return ev(xs(t, "%s", buf), mk(B_FLOAT, 1));
        }
        if (is_uint) return ev(xs(t, "%su", buf), mk(B_UINT, 1));
        return ev(xs(t, "%s", buf), mk(B_INT, 1));
    }
    if (accept_token(t, "(")) {
        /* A C-style cast or a parenthesised expression. */
        size_t save = t->pos;
        struct ty ty;
        if (is_type_start(t) && parse_type(t, &ty, NULL) && accept_token(t, ")")) {
            struct ex v = conv(t, parse_ternary(t), ty.base);
            if (v.t.n != ty.n && v.t.n == 1) return ev(xs(t, "%s(%s)", ty_name(t, ty), v.s), ty);
            return v;
        }
        t->pos = save;
        struct ex e = parse_assign(t);
        expect(t, ")");
        e = val(t, e);
        return ev(xs(t, "(%s)", e.s), e.t);
    }
    if (tk_kind(t) != TK_ID) fail(t, "expression expected");
    const char *name = tk(t);
    /* as_type<T>(x) */
    if (luna_streq(name, "as_type")) {
        t->pos++;
        expect(t, "<");
        struct ty to;
        if (!parse_type(t, &to, NULL)) fail(t, "type expected in as_type");
        expect(t, ">");
        expect(t, "(");
        struct ex v = val(t, parse_assign(t));
        expect(t, ")");
        const char *fn = NULL;
        if (to.base == B_FLOAT && v.t.base == B_UINT) fn = "uintBitsToFloat";
        else if (to.base == B_FLOAT && v.t.base == B_INT) fn = "intBitsToFloat";
        else if (to.base == B_UINT && v.t.base == B_FLOAT) fn = "floatBitsToUint";
        else if (to.base == B_INT && v.t.base == B_FLOAT) fn = "floatBitsToInt";
        else if (to.base == v.t.base) return v;
        else if (to.base == B_INT && v.t.base == B_UINT) return ev(xs(t, "%s(%s)", ty_name(t, to), v.s), to);
        else if (to.base == B_UINT && v.t.base == B_INT) return ev(xs(t, "%s(%s)", ty_name(t, to), v.s), to);
        if (!fn) fail(t, "unsupported as_type");
        return ev(xs(t, "%s(%s)", fn, v.s), to);
    }
    struct ty ty;
    if (builtin_type(name, &ty) && !strcmp(tk_at(t, 1), "(")) {
        t->pos++;
        struct ex a[16];
        int n;
        parse_args_list(t, a, &n, 16);
        ty.bits = 32;
        return join_args(t, ty_name(t, ty), a, n, ty);
    }
    if (luna_streq(name, "true") || luna_streq(name, "false")) { t->pos++; return ev(xs(t, "%s", name), mk(B_BOOL, 1)); }
    struct sym *s = sym_find(t, name);
    if (s) {
        t->pos++;
        switch (s->kind) {
        case S_BUFSTRUCT: case S_BUFPTR: {
            struct ex e = ev(xs(t, "0u"), s->t);
            e.bufref = 1;
            e.buf = s->idx;
            e.sym = (int)(s - t->syms);
            if (s->kind == S_BUFPTR) e.t.arr = -1;
            return e;
        }
        default: {
            struct ex e = ev(xs(t, "%s", s->glsl), s->t);
            e.sym = (int)(s - t->syms);
            return e;
        }
        }
    }
    for (int i = 0; i < t->nfuncs; i++) {
        if (strcmp(t->funcs[i].name, name) || strcmp(tk_at(t, 1), "(")) continue;
        t->pos++;
        struct ex a[16];
        int n;
        parse_args_list(t, a, &n, 16);
        return join_args(t, xs(t, "m_%s", name), a, n, t->funcs[i].ret);
    }
    if (!strcmp(tk_at(t, 1), "(")) {
        t->pos++;
        if (luna_streq(name, "discard_fragment")) { expect(t, "("); expect(t, ")"); return ev(xs(t, "discard"), mk(B_VOID, 1)); }
        return call_builtin(t, name);
    }
    fail(t, "undeclared identifier '%s'", name);
}

static struct member *find_member(struct tr *t, struct sdef *sd, const char *name)
{
    (void)t;
    for (int i = 0; i < sd->count; i++) if (!strcmp(sd->m[i].name, name)) return &sd->m[i];
    return NULL;
}

static const char *vary_name(struct tr *t, struct member *m)
{
    return xs(t, "v_%s", m->user[0] ? m->user : m->name);
}

static const char *out_member_glsl(struct tr *t, struct member *m)
{
    switch (m->attr) {
    case A_POSITION: return "gl_Position";
    case A_POINT_SIZE: return "gl_PointSize";
    case A_DEPTH: return "gl_FragDepth";
    case A_COLOR: return xs(t, "fo_%ld", m->value);
    case A_CLIP: return "gl_Position.x";
    default: return vary_name(t, m);
    }
}

static struct ex parse_postfix(struct tr *t)
{
    struct ex e = parse_primary(t);
    for (;;) {
        if (accept_token(t, ".")) {
            const char *name = ident(t);
            if (e.bufref && e.t.base == B_STRUCT && !e.t.arr) {
                struct sdef *sd = &t->structs[e.t.sidx];
                struct member *m = find_member(t, sd, name);
                if (!m) fail(t, "no member '%s' in %s", name, sd->name);
                int buf = e.buf;
                e = ev(xs(t, "(%s + %uu)", e.s, m->offset), m->t);
                e.bufref = 1;
                e.buf = buf;
                continue;
            }
            if (e.t.base == B_TEX) { e = parse_texture_method(t, e, name); continue; }
            struct sym *base = e.sym >= 0 && e.sym < t->nsyms ? &t->syms[e.sym] : NULL;
            if (base && base->kind == S_INPUT && !strcmp(e.s, base->glsl)) {
                struct sdef *sd = &t->structs[base->t.sidx];
                struct member *m = find_member(t, sd, name);
                if (!m) fail(t, "no member '%s' in %s", name, sd->name);
                t->in_used[m - sd->m] = 1;
                const char *g = t->vertex ? xs(t, "in_%s", m->name) :
                    m->attr == A_POSITION ? "gl_FragCoord" : vary_name(t, m);
                e = ev((char *)g, m->t);
                if (!t->vertex && m->attr == A_FRONT_FACING) e = ev("gl_FrontFacing", m->t);
                continue;
            }
            if (base && base->kind == S_OUTPUT && !strcmp(e.s, base->glsl)) {
                struct sdef *sd = &t->structs[base->t.sidx];
                struct member *m = find_member(t, sd, name);
                if (!m) fail(t, "no member '%s' in %s", name, sd->name);
                const char *g;
                switch (m->attr) {
                case A_POSITION: g = "gl_Position"; break;
                case A_POINT_SIZE: g = "gl_PointSize"; break;
                case A_DEPTH: g = "gl_FragDepth"; break;
                case A_COLOR: g = xs(t, "fo_%ld", m->value); break;
                case A_CLIP: g = "gl_Position.x"; break; /* clip distances are not forwarded */
                default: g = vary_name(t, m); break;
                }
                e = ev((char *)g, m->t);
                if (m->attr == A_CLIP) e.t = mk(B_FLOAT, 1);
                continue;
            }
            e = swizzle(t, e, name);
            continue;
        }
        if (is(t, "[") ) {
            if (e.bufref && (e.t.arr)) {
                t->pos++;
                struct ex i = conv(t, parse_assign(t), B_UINT);
                i = val(t, i);
                expect(t, "]");
                unsigned stride = ty_stride(t, e.t);
                struct ty el = e.t;
                el.arr = 0;
                int buf = e.buf;
                e = ev(xs(t, "(%s + %uu * uint(%s))", e.s, stride, i.s), el);
                e.bufref = 1;
                e.buf = buf;
                continue;
            }
            e = val(t, e);
            t->pos++;
            struct ex i = val(t, parse_assign(t));
            expect(t, "]");
            if (i.t.base == B_FLOAT) i = conv(t, i, B_INT);
            struct ty el = e.t;
            if (e.t.arr) el.arr = 0;
            else if (e.t.cols) { el.cols = 0; }
            else el.n = 1;
            e = ev(xs(t, "%s[%s]", e.s, i.s), el);
            continue;
        }
        if (is(t, "++") || is(t, "--")) {
            const char *op = t->lx.t[t->pos++].s;
            e = val(t, e);
            e = ev(xs(t, "%s%s", e.s, op), e.t);
            continue;
        }
        break;
    }
    return e;
}

static struct ex parse_unary(struct tr *t)
{
    if (is(t, "-") || is(t, "+") || is(t, "!") || is(t, "~")) {
        const char *op = t->lx.t[t->pos++].s;
        struct ex e = val(t, parse_unary(t));
        if (luna_streq(op, "!")) {
            if (e.t.base != B_BOOL) e = to_bool(t, e);
            return ev(xs(t, e.t.n > 1 ? "not(%s)" : "(!%s)", e.s), e.t);
        }
        if (luna_streq(op, "+")) return e;
        return ev(xs(t, "(%s%s)", op, e.s), e.t);
    }
    if (is(t, "++") || is(t, "--")) {
        const char *op = t->lx.t[t->pos++].s;
        struct ex e = val(t, parse_unary(t));
        return ev(xs(t, "(%s%s)", op, e.s), e.t);
    }
    return parse_postfix(t);
}

static int binary_prec(const char *op)
{
    if (luna_streq(op, "||")) return 1;
    if (luna_streq(op, "&&")) return 2;
    if (luna_streq(op, "|")) return 3;
    if (luna_streq(op, "^")) return 4;
    if (luna_streq(op, "&")) return 5;
    if (luna_streq(op, "==") || luna_streq(op, "!=")) return 6;
    if (luna_streq(op, "<") || luna_streq(op, ">") || luna_streq(op, "<=") || luna_streq(op, ">=")) return 7;
    if (luna_streq(op, "<<") || luna_streq(op, ">>")) return 8;
    if (luna_streq(op, "+") || luna_streq(op, "-")) return 9;
    if (luna_streq(op, "*") || luna_streq(op, "/") || luna_streq(op, "%")) return 10;
    return 0;
}

static struct ex parse_binary(struct tr *t, int min_prec)
{
    struct ex a = parse_unary(t);
    for (;;) {
        if (tk_kind(t) != TK_PUNCT) return a;
        const char *op = tk(t);
        int prec = binary_prec(op);
        if (!prec || prec < min_prec) return a;
        t->pos++;
        struct ex b = parse_binary(t, prec + 1);
        a = val(t, a); b = val(t, b);
        if (prec <= 2) {
            a = to_bool(t, a); b = to_bool(t, b);
            a = ev(xs(t, "(%s %s %s)", a.s, op, b.s), mk(B_BOOL, 1));
        } else if (prec == 6 || prec == 7) a = compare(t, op, a, b);
        else if (prec == 3 || prec == 4 || prec == 5) {
            if (a.t.base == B_BOOL && b.t.base == B_BOOL)
                a = ev(xs(t, "(%s %s %s)", a.s, op[0] == '&' ? "&&" : op[0] == '|' ? "||" : "!=", b.s), mk(B_BOOL, 1));
            else {
                int base = rank_of(a.t.base) >= rank_of(b.t.base) ? a.t.base : b.t.base;
                if (base == B_BOOL) base = B_INT;
                a = conv(t, a, base); b = conv(t, b, base);
                a = ev(xs(t, "(%s %s %s)", a.s, op, b.s), mk(base, a.t.n > b.t.n ? a.t.n : b.t.n));
            }
        } else if (prec == 8) {
            a = ev(xs(t, "(%s %s %s)", a.s, op, b.s), a.t);
        } else a = arith(t, op, a, b);
    }
}

static struct ex parse_ternary(struct tr *t)
{
    struct ex c = parse_binary(t, 1);
    if (!accept_token(t, "?")) return c;
    c = to_bool(t, c);
    struct ex a = val(t, parse_assign(t));
    expect(t, ":");
    struct ex b = val(t, parse_assign(t));
    struct ex u[2] = {a, b};
    unify(t, u, 2);
    return ev(xs(t, "(%s ? %s : %s)", c.s, u[0].s, u[1].s), u[0].t);
}

static struct ex parse_assign(struct tr *t)
{
    struct ex l = parse_ternary(t);
    if (tk_kind(t) == TK_PUNCT) {
        const char *op = tk(t);
        if (luna_streq(op, "=") || luna_streq(op, "+=") || luna_streq(op, "-=") || luna_streq(op, "*=") || luna_streq(op, "/=") ||
            luna_streq(op, "%=") || luna_streq(op, "&=") || luna_streq(op, "|=") || luna_streq(op, "^=") || luna_streq(op, "<<=") ||
            luna_streq(op, ">>=")) {
            t->pos++;
            l = val(t, l);
            struct ex r = val(t, parse_assign(t));
            if (l.t.base <= B_FLOAT && l.t.base >= B_BOOL && !l.t.cols) {
                r = conv(t, r, l.t.base);
                if (r.t.n == 1 && l.t.n > 1 && luna_streq(op, "=")) r = ev(xs(t, "%s(%s)", ty_name(t, l.t), r.s), l.t);
            }
            return ev(xs(t, "%s %s %s", l.s, op, r.s), l.t);
        }
    }
    return l;
}

/* ---- texture methods ---- */
static const char *marker_arg(const char *m, int index)
{
    /* "\1name\2arg0\2arg1" */
    const char *p = m + 1;
    while (*p && *p != '\2') p++;
    for (int i = 0; i <= index; i++) {
        if (*p != '\2') return NULL;
        p++;
        if (i == index) return p;
        while (*p && *p != '\2') p++;
    }
    return NULL;
}

static char *marker_arg_dup(struct tr *t, const char *m, int index)
{
    const char *p = marker_arg(m, index);
    if (!p) return NULL;
    const char *e = p;
    while (*e && *e != '\2') e++;
    return xs(t, "%.*s", (int)(e - p), p);
}

static int is_marker(struct ex e, const char *name)
{
    return e.s && e.s[0] == '\1' && !strncmp(e.s + 1, name, strlen(name)) && (e.s[1 + strlen(name)] == '\2' || !e.s[1 + strlen(name)]);
}

static struct ex parse_texture_method(struct tr *t, struct ex tex, const char *method)
{
    struct sym *ts = &t->syms[tex.sym];
    int ti = ts->idx, kind = ts->t.tk;
    struct ex a[8];
    int n;
    parse_args_list(t, a, &n, 8);
    struct msl_tex *binding = &t->st->tex[ti];
    if (!binding->name[0])
        snprintf(binding->name, sizeof binding->name, "%.*s", (int)sizeof binding->name - 1, ts->glsl);
    t->tex_kind[ti] = kind;
    int depth = kind == TX_DEPTH2D || kind == TX_DEPTHCUBE || kind == TX_DEPTH2DARRAY;
    int array = kind == TX_2DARRAY || kind == TX_DEPTH2DARRAY;
    int dims = (kind == TX_3D || kind == TX_CUBE || kind == TX_DEPTHCUBE) ? 3 : 2;
    const char *T = ts->glsl;
    if (luna_streq(method, "get_width") || luna_streq(method, "get_height") || luna_streq(method, "get_depth")) {
        int level = n > 0 ? 1 : 0;
        const char *c = luna_streq(method, "get_width") ? "x" : luna_streq(method, "get_height") ? "y" : "z";
        return ev(xs(t, "uint(textureSize(%s, %s).%s)", T, level ? conv(t, a[0], B_INT).s : "0", c), mk(B_UINT, 1));
    }
    if (luna_streq(method, "read")) {
        struct ex c = conv(t, a[0], B_INT);
        int idx = 1;
        const char *coord = c.s;
        if (array) { struct ex slice = conv(t, a[idx++], B_INT); coord = xs(t, "ivec%d(%s, %s)", dims + 1, c.s, slice.s); }
        const char *lod = n > idx ? conv(t, a[idx], B_INT).s : "0";
        return ev(xs(t, "texelFetch(%s, %s, %s)%s", T, coord, lod, depth ? ".x" : ""), depth ? mk(B_FLOAT, 1) : mk(B_FLOAT, 4));
    }
    int compare = luna_streq(method, "sample_compare");
    if (!compare && strcmp(method, "sample")) fail(t, "unsupported texture method '%s'", method);
    if (n < 2) fail(t, "too few texture arguments");
    if (a[0].sym >= 0 && t->syms[a[0].sym].kind == S_SAMPLER && t->tex_sampler[ti] == 0)
        t->tex_sampler[ti] = t->syms[a[0].sym].idx + 1;
    struct ex c = conv(t, a[1], B_FLOAT);
    int idx = 2;
    const char *coord = c.s;
    const char *slice = NULL;
    if (array) { slice = conv(t, a[idx++], B_FLOAT).s; }
    const char *ref = NULL;
    if (compare) ref = conv(t, a[idx++], B_FLOAT).s;
    if (compare) {
        t->tex_shadow[ti] = 1;
        if (slice) coord = xs(t, "vec4(%s, %s, %s)", c.s, slice, ref);
        else coord = xs(t, "vec%d(%s, %s)", dims + 1, c.s, ref);
    } else if (slice) coord = xs(t, "vec%d(%s, %s)", dims + 1, c.s, slice);
    const char *form = "texture";
    char *extra = NULL, *extra2 = NULL;
    for (; idx < n; idx++) {
        if (is_marker(a[idx], "level")) { form = "textureLod"; extra = marker_arg_dup(t, a[idx].s, 0); }
        else if (is_marker(a[idx], "bias")) { form = "texture"; extra = marker_arg_dup(t, a[idx].s, 0); }
        else if (is_marker(a[idx], "gradient2d") || is_marker(a[idx], "gradient3d") || is_marker(a[idx], "gradientcube")) {
            form = "textureGrad"; extra = marker_arg_dup(t, a[idx].s, 0); extra2 = marker_arg_dup(t, a[idx].s, 1);
        } else if (is_marker(a[idx], "min_lod_clamp")) { /* a clamp of the lod: not representable, ignored */ }
        else fail(t, "unsupported texture sample argument");
    }
    char *call = extra2 ? xs(t, "%s(%s, %s, %s, %s)", form, T, coord, extra, extra2) :
                 extra ? xs(t, "%s(%s, %s, %s)", form, T, coord, extra) : xs(t, "%s(%s, %s)", form, T, coord);
    if (compare) return ev(call, mk(B_FLOAT, 1));
    if (depth) return ev(xs(t, "%s.x", call), mk(B_FLOAT, 1));
    return ev(call, mk(B_FLOAT, 4));
}

/* ---- attributes ---- */
struct attrs { int attr, flat; long value; char user[64]; int bind; int has_constant, constant; };

/* The value a function constant was specialised with; one that was not set reads as zero. */
static uint64_t constant_bits(struct tr *t, int index)
{
    const struct ios_metal_constants *c = t->constants;
    for (unsigned i = 0; c && i < c->count; i++)
        if ((int)c->item[i].index == index) return c->item[i].value;
    return 0;
}

static void parse_attrs(struct tr *t, struct attrs *a)
{
    memset(a, 0, sizeof *a);
    while (is(t, "[") && !strcmp(tk_at(t, 1), "[")) {
        t->pos += 2;
        for (;;) {
            if (is(t, "]")) { t->pos++; expect(t, "]"); break; }
            const char *name = ident(t);
            char arg[96] = "";
            if (accept_token(t, "(")) {
                int depth = 1;
                while (depth && t->pos < t->lx.n) {
                    if (is(t, "(")) depth++;
                    else if (is(t, ")")) { if (--depth == 0) { t->pos++; break; } }
                    if (strlen(arg) + strlen(tk(t)) < sizeof arg - 1) strcat(arg, tk(t));
                    t->pos++;
                }
            }
            const char *digits = arg;
            while (*digits && !isdigit((unsigned char)*digits)) digits++;
            long number = *digits ? strtol(digits, NULL, 10) : 0;
            if (luna_streq(name, "attribute")) { a->attr = A_ATTRIBUTE; a->value = number; }
            else if (luna_streq(name, "user")) { a->attr = A_USER; snprintf(a->user, sizeof a->user, "%s", arg); }
            else if (luna_streq(name, "position")) a->attr = A_POSITION;
            else if (luna_streq(name, "color")) { a->attr = A_COLOR; a->value = number; }
            else if (luna_streq(name, "depth")) a->attr = A_DEPTH;
            else if (luna_streq(name, "point_size")) a->attr = A_POINT_SIZE;
            else if (luna_streq(name, "clip_distance")) a->attr = A_CLIP;
            else if (luna_streq(name, "vertex_id")) a->attr = A_VERTEX_ID;
            else if (luna_streq(name, "instance_id")) a->attr = A_INSTANCE_ID;
            else if (luna_streq(name, "front_facing")) a->attr = A_FRONT_FACING;
            else if (luna_streq(name, "base_instance")) a->attr = A_BASE_INSTANCE;
            else if (luna_streq(name, "base_vertex")) a->attr = A_BASE_VERTEX;
            else if (luna_streq(name, "sample_id")) a->attr = A_SAMPLE_ID;
            else if (luna_streq(name, "buffer")) { a->attr = A_BUFFER; a->bind = (int)number; }
            else if (luna_streq(name, "texture")) { a->attr = A_TEXTURE; a->bind = (int)number; }
            else if (luna_streq(name, "sampler")) { a->attr = A_SAMPLER; a->bind = (int)number; }
            else if (luna_streq(name, "stage_in")) a->attr = A_STAGE_IN;
            else if (luna_streq(name, "flat")) a->flat = 1;
            else if (luna_streq(name, "function_constant")) { a->has_constant = 1; a->constant = (int)number; }
            accept_token(t, ",");
        }
    }
}

/* ---- statements ---- */
static void stmt(struct tr *t, struct sb *o);

static int const_int(struct tr *t)
{
    if (tk_kind(t) == TK_NUM) return atoi(t->lx.t[t->pos++].s);
    struct ex e = parse_ternary(t);
    return atoi(e.s);
}

static void parse_declaration(struct tr *t, struct sb *o, int global)
{
    struct tqual q = {0};
    int is_const = 0;
    for (size_t p = t->pos; p < t->lx.n && tk_kind(t) == TK_ID; p++) {
        const char *s = t->lx.t[p].s;
        if (!is_qualifier(s)) break;
        if (luna_streq(s, "constant") || luna_streq(s, "constexpr") || luna_streq(s, "const")) is_const = 1;
    }
    struct ty ty;
    if (!parse_type(t, &ty, &q)) fail(t, "type expected");
    do {
        struct ty y = ty;
        accept_token(t, "&");
        const char *name = ident(t);
        int unsized = 0;
        while (is(t, "[") && strcmp(tk_at(t, 1), "[")) {
            t->pos++;
            if (accept_token(t, "]")) unsized = 1;
            else { y.arr = const_int(t); expect(t, "]"); }
        }
        struct attrs at;
        parse_attrs(t, &at);
        if (y.base == B_STRUCT && !global) {
            struct sdef *sd = &t->structs[y.sidx];
            if (sd == &t->structs[t->out_sidx] && t->out_sidx >= 0) {
                struct sym *s = sym_add(t, name, y, S_OUTPUT);
                (void)s;
                continue;
            }
            fail(t, "local variables of structure type are not supported");
        }
        char *init = NULL;
        if (at.has_constant) {                              /* constant T name [[function_constant(N)]]; */
            uint64_t bits = constant_bits(t, at.constant);
            float f;
            memcpy(&f, &bits, sizeof f);
            init = y.base == B_BOOL ? xs(t, "%s", bits & 255 ? "true" : "false") :
                   y.base == B_FLOAT ? xs(t, "float(%.9g)", f) :
                   y.base == B_UINT ? xs(t, "%uu", (unsigned)bits) : xs(t, "%d", (int)bits);
        } else if (accept_token(t, "=")) {
            if (accept_token(t, "{")) {
                int count = 0;
                struct ty el = y;
                el.arr = 0;
                struct sb items = {0};
                while (!is(t, "}")) {
                    struct ex e = val(t, parse_assign(t));
                    if (e.t.base != el.base && rank_of(e.t.base) >= 0) e = conv(t, e, el.base);
                    if (count) sb_puts(&items, ", ");
                    sb_puts(&items, e.s);
                    count++;
                    if (!accept_token(t, ",")) break;
                }
                expect(t, "}");
                if (unsized || !y.arr) y.arr = count;
                init = xs(t, "%s[%d](%s)", ty_name(t, el), y.arr, items.p ? items.p : "");
                free(items.p);
            } else {
                struct ex e = val(t, parse_assign(t));
                if (e.t.base != y.base && rank_of(e.t.base) >= 0 && rank_of(y.base) >= 0) e = conv(t, e, y.base);
                if (e.t.n == 1 && y.n > 1 && !y.cols) e = ev(xs(t, "%s(%s)", ty_name(t, y), e.s), y);
                init = e.s;
            }
        }
        struct sym *s = sym_add(t, name, y, S_VAR);
        struct ty el = y;
        el.arr = 0;
        char dims[32] = "";
        if (y.arr > 0) snprintf(dims, sizeof dims, "[%d]", y.arr);
        sb_printf(o, "%s%s %s%s%s%s;\n", is_const && (init || global) ? "const " : "", ty_name(t, el), s->glsl, dims,
                  init ? " = " : "", init ? init : "");
    } while (accept_token(t, ","));
    expect(t, ";");
}

static void epilogue(struct tr *t, struct sb *o)
{
    (void)t;
    if (t->vertex) sb_puts(o, "gl_Position.z = gl_Position.z * 2.0 - gl_Position.w; gl_Position.y = -gl_Position.y;\n");
}

static void stmt(struct tr *t, struct sb *o)
{
    if (accept_token(t, ";")) return;
    if (accept_token(t, "{")) {
        sb_puts(o, "{\n");
        scope_push(t);
        while (!is(t, "}")) {
            if (t->pos >= t->lx.n) fail(t, "unterminated block");
            stmt(t, o);
        }
        t->pos++;
        scope_pop(t);
        sb_puts(o, "}\n");
        return;
    }
    if (accept_token(t, "if")) {
        expect(t, "(");
        struct ex c = to_bool(t, parse_assign(t));
        expect(t, ")");
        sb_printf(o, "if (%s) ", c.s);
        scope_push(t);
        stmt(t, o);
        scope_pop(t);
        if (accept_token(t, "else")) {
            sb_puts(o, "else ");
            scope_push(t);
            stmt(t, o);
            scope_pop(t);
        }
        return;
    }
    if (accept_token(t, "for")) {
        expect(t, "(");
        scope_push(t);
        struct sb init = {0};
        if (is_type_start(t)) {
            parse_declaration(t, &init, 0);
            if (init.n && init.p[init.n - 2] == ';') init.p[init.n - 2] = 0; /* "...;\n" */
            else if (init.n) init.p[init.n - 1] = 0;
        } else if (!accept_token(t, ";")) {
            struct ex e = val(t, parse_assign(t));
            sb_puts(&init, e.s);
            expect(t, ";");
        }
        struct ex c = ev("true", mk(B_BOOL, 1));
        if (!is(t, ";")) c = to_bool(t, parse_assign(t));
        expect(t, ";");
        struct ex step = ev("", mk(B_VOID, 1));
        if (!is(t, ")")) step = val(t, parse_assign(t));
        expect(t, ")");
        sb_printf(o, "for (%s; %s; %s) ", init.p ? init.p : "", c.s, step.s);
        free(init.p);
        stmt(t, o);
        scope_pop(t);
        return;
    }
    if (accept_token(t, "while")) {
        expect(t, "(");
        struct ex c = to_bool(t, parse_assign(t));
        expect(t, ")");
        sb_printf(o, "while (%s) ", c.s);
        scope_push(t);
        stmt(t, o);
        scope_pop(t);
        return;
    }
    if (accept_token(t, "do")) {
        sb_puts(o, "do ");
        scope_push(t);
        stmt(t, o);
        scope_pop(t);
        expect(t, "while");
        expect(t, "(");
        struct ex c = to_bool(t, parse_assign(t));
        expect(t, ")");
        expect(t, ";");
        sb_printf(o, "while (%s);\n", c.s);
        return;
    }
    if (accept_token(t, "switch")) {
        expect(t, "(");
        struct ex c = val(t, parse_assign(t));
        expect(t, ")");
        sb_printf(o, "switch (%s) ", c.s);
        expect(t, "{");
        sb_puts(o, "{\n");
        scope_push(t);
        while (!is(t, "}")) {
            if (accept_token(t, "case")) { struct ex v = val(t, parse_ternary(t)); expect(t, ":"); sb_printf(o, "case %s:\n", v.s); }
            else if (accept_token(t, "default")) { expect(t, ":"); sb_puts(o, "default:\n"); }
            else stmt(t, o);
        }
        t->pos++;
        scope_pop(t);
        sb_puts(o, "}\n");
        return;
    }
    if (accept_token(t, "break")) { expect(t, ";"); sb_puts(o, "break;\n"); return; }
    if (accept_token(t, "continue")) { expect(t, ";"); sb_puts(o, "continue;\n"); return; }
    if (accept_token(t, "return")) {
        if (t->in_main) {
            size_t save = t->pos;
            struct ty lit;
            if (t->ret_plain) {
                struct ex e = conv(t, parse_assign(t), t->ret_ty.base);
                expect(t, ";");
                sb_printf(o, "fo_0 = %s;\n", e.s);
            } else if (accept_token(t, "(") && is_type_start(t) && parse_type(t, &lit, NULL) && lit.base == B_STRUCT &&
                       accept_token(t, ")") && accept_token(t, "{")) {
                /* (Output){ .member = value, ... }: each member is assigned to its stage output. */
                struct sdef *sd = &t->structs[lit.sidx];
                for (int index = 0; !is(t, "}"); index++) {
                    struct member *m = &sd->m[index < sd->count ? index : 0];
                    if (accept_token(t, ".")) {
                        const char *name = ident(t);
                        expect(t, "=");
                        m = find_member(t, sd, name);
                        if (!m) fail(t, "no member '%s' in %s", name, sd->name);
                    }
                    struct ex e = val(t, parse_assign(t));
                    if (rank_of(e.t.base) >= 0 && m->t.base <= B_FLOAT) e = conv(t, e, m->t.base);
                    sb_printf(o, "%s = %s;\n", out_member_glsl(t, m), e.s);
                    if (!accept_token(t, ",")) break;
                }
                expect(t, "}");
                expect(t, ";");
            } else {
                t->pos = save;
                if (!is(t, ";")) parse_assign(t);
                expect(t, ";");
            }
            epilogue(t, o);
            sb_puts(o, "return;\n");
        } else if (accept_token(t, ";")) sb_puts(o, "return;\n");
        else {
            struct ex e = val(t, parse_assign(t));
            expect(t, ";");
            sb_printf(o, "return %s;\n", e.s);
        }
        return;
    }
    if (is_type_start(t)) { parse_declaration(t, o, 0); return; }
    struct ex e = val(t, parse_assign(t));
    expect(t, ";");
    sb_printf(o, "%s;\n", e.s);
}

/* ---- top level ---- */
static void parse_struct(struct tr *t)
{
    expect(t, "struct");
    const char *name = ident(t);
    if (t->nstructs == t->cstructs) { t->cstructs = t->cstructs ? t->cstructs * 2 : 16; t->structs = realloc(t->structs, t->cstructs * sizeof *t->structs); }
    struct sdef *sd = &t->structs[t->nstructs];
    memset(sd, 0, sizeof *sd);
    snprintf(sd->name, sizeof sd->name, "%s", name);
    expect(t, "{");
    unsigned offset = 0, align = 1;
    while (!is(t, "}")) {
        struct ty ty;
        if (!parse_type(t, &ty, NULL)) fail(t, "member type expected");
        do {
            struct ty y = ty;
            const char *mname = ident(t);
            while (is(t, "[") && strcmp(tk_at(t, 1), "[")) { t->pos++; y.arr = const_int(t); expect(t, "]"); }
            struct attrs at;
            parse_attrs(t, &at);
            if (at.has_constant && !(constant_bits(t, at.constant) & 255)) continue;   /* the member exists only if the constant is true */
            if (sd->count >= 96) fail(t, "struct too large");
            struct member *m = &sd->m[sd->count++];
            snprintf(m->name, sizeof m->name, "%s", mname);
            m->t = y;
            m->attr = at.attr; m->flat = at.flat; m->value = at.value;
            snprintf(m->user, sizeof m->user, "%s", at.user);
            unsigned size, a;
            ty_layout(t, y, &size, &a);
            unsigned al = y.arr > 0 ? (y.base == B_STRUCT ? t->structs[y.sidx].align : a) : a;
            if (y.arr > 0) { struct ty e = y; e.arr = 0; unsigned es, ea; ty_layout(t, e, &es, &ea); al = ea; }
            offset = (offset + al - 1) & ~(al - 1);
            m->offset = offset;
            offset += size;
            if (al > align) align = al;
        } while (accept_token(t, ","));
        expect(t, ";");
    }
    expect(t, "}");
    accept_token(t, ";");
    sd->align = align;
    sd->size = (offset + align - 1) & ~(align - 1);
    t->nstructs++;
}

/* __attribute__((always_inline)) and the like do not change what a function computes. */
static void skip_gnu_attributes(struct tr *t)
{
    while (is(t, "__attribute__")) {
        t->pos++;
        int depth = 0;
        do {
            if (is(t, "(")) depth++;
            else if (is(t, ")")) depth--;
            t->pos++;
        } while (depth && t->pos < t->lx.n);
    }
}

static void skip_braces(struct tr *t)
{
    expect(t, "{");
    int depth = 1;
    while (depth && t->pos < t->lx.n) {
        if (is(t, "{")) depth++;
        else if (is(t, "}")) depth--;
        t->pos++;
    }
}

static int is_entry_qualifier(const char *s) { return luna_streq(s, "vertex") || luna_streq(s, "fragment") || luna_streq(s, "kernel"); }

static void decl_attr_in(struct tr *t, struct sb *g, struct sdef *sd)
{
    for (int i = 0; i < sd->count; i++) {
        struct member *m = &sd->m[i];
        if (!t->in_used[i]) continue;
        if (t->vertex) {
            if (m->attr != A_ATTRIBUTE) continue;
            sb_printf(g, "layout(location = %ld) in %s in_%s;\n", m->value, ty_name(t, m->t), m->name);
        } else {
            if (m->attr != A_USER && m->attr != A_NONE) continue;
            int integer = m->t.base == B_INT || m->t.base == B_UINT;
            sb_printf(g, "%s in %s %s;\n", m->flat || integer ? "flat" : "", ty_name(t, m->t), vary_name(t, m));
        }
    }
}

static void decl_outputs(struct tr *t, struct sb *g, struct sdef *sd)
{
    for (int i = 0; i < sd->count; i++) {
        struct member *m = &sd->m[i];
        int integer = m->t.base == B_INT || m->t.base == B_UINT;
        if (t->vertex) {
            if (m->attr == A_USER || m->attr == A_NONE)
                sb_printf(g, "%s out %s %s;\n", m->flat || integer ? "flat" : "", ty_name(t, m->t), vary_name(t, m));
        } else if (m->attr == A_COLOR) {
            sb_printf(g, "layout(location = %ld) out %s fo_%ld;\n", m->value, ty_name(t, m->t), m->value);
        }
    }
}

static const char *const ld_macros =
    "#define LDF1(W,o) uintBitsToFloat(W[(o)>>2u])\n"
    "#define LDF2(W,o) vec2(LDF1(W,o), LDF1(W,(o)+4u))\n"
    "#define LDF3(W,o) vec3(LDF1(W,o), LDF1(W,(o)+4u), LDF1(W,(o)+8u))\n"
    "#define LDF4(W,o) vec4(LDF1(W,o), LDF1(W,(o)+4u), LDF1(W,(o)+8u), LDF1(W,(o)+12u))\n"
    "#define LDI1(W,o) int(W[(o)>>2u])\n"
    "#define LDI2(W,o) ivec2(LDI1(W,o), LDI1(W,(o)+4u))\n"
    "#define LDI3(W,o) ivec3(LDI1(W,o), LDI1(W,(o)+4u), LDI1(W,(o)+8u))\n"
    "#define LDI4(W,o) ivec4(LDI1(W,o), LDI1(W,(o)+4u), LDI1(W,(o)+8u), LDI1(W,(o)+12u))\n"
    "#define LDU1(W,o) W[(o)>>2u]\n"
    "#define LDU2(W,o) uvec2(LDU1(W,o), LDU1(W,(o)+4u))\n"
    "#define LDU3(W,o) uvec3(LDU1(W,o), LDU1(W,(o)+4u), LDU1(W,(o)+8u))\n"
    "#define LDU4(W,o) uvec4(LDU1(W,o), LDU1(W,(o)+4u), LDU1(W,(o)+8u), LDU1(W,(o)+12u))\n"
    "#define LDH1(W,o) unpackHalf2x16(W[(o)>>2u])[((o)>>1u)&1u]\n"
    "#define LDH2(W,o) unpackHalf2x16(W[(o)>>2u])\n"
    "#define LDH3(W,o) vec3(unpackHalf2x16(W[(o)>>2u]), LDH1(W,(o)+4u))\n"
    "#define LDH4(W,o) vec4(unpackHalf2x16(W[(o)>>2u]), unpackHalf2x16(W[((o)>>2u)+1u]))\n"
    "#define LDB1(W,o) (((W[(o)>>2u] >> (((o)&3u)*8u)) & 255u) != 0u)\n"
    "#define LDS1(W,o) (int((W[(o)>>2u] >> (((o)&2u)*8u)) & 65535u) << 16 >> 16)\n"
    "#define LDUS1(W,o) ((W[(o)>>2u] >> (((o)&2u)*8u)) & 65535u)\n";

static const char *sampler_type(int kind, int shadow)
{
    switch (kind) {
    case TX_2D: return "sampler2D";
    case TX_3D: return "sampler3D";
    case TX_CUBE: return "samplerCube";
    case TX_2DARRAY: return "sampler2DArray";
    case TX_DEPTH2D: return shadow ? "sampler2DShadow" : "sampler2D";
    case TX_DEPTHCUBE: return shadow ? "samplerCubeShadow" : "samplerCube";
    case TX_DEPTH2DARRAY: return shadow ? "sampler2DArrayShadow" : "sampler2DArray";
    }
    return "sampler2D";
}

static GLenum sampler_target(int kind)
{
    switch (kind) {
    case TX_3D: return GL_TEXTURE_3D;
    case TX_CUBE: case TX_DEPTHCUBE: return GL_TEXTURE_CUBE_MAP;
    case TX_2DARRAY: case TX_DEPTH2DARRAY: return GL_TEXTURE_2D_ARRAY;
    }
    return GL_TEXTURE_2D;
}

static void parse_params(struct tr *t, struct sb *decl_params)
{
    expect(t, "(");
    int first = 1;
    while (!is(t, ")")) {
        struct tqual q = {0};
        struct ty ty;
        if (!parse_type(t, &ty, &q)) fail(t, "parameter type expected");
        int ref = accept_token(t, "&"), ptr = accept_token(t, "*");
        const char *name = ident(t);
        while (is(t, "[") && strcmp(tk_at(t, 1), "[")) { t->pos++; if (!accept_token(t, "]")) { ty.arr = const_int(t); expect(t, "]"); } }
        struct attrs at;
        parse_attrs(t, &at);
        if (!decl_params) {
            struct sym *s;
            switch (at.attr) {
            case A_STAGE_IN:
                s = sym_add(t, name, ty, S_INPUT);
                t->in_sidx = ty.sidx;
                break;
            case A_BUFFER: {
                if (at.bind < 0 || at.bind >= 8) fail(t, "constant buffer index %d is out of range", at.bind);
                s = sym_add(t, name, ty, ptr ? S_BUFPTR : S_BUFSTRUCT);
                s->idx = at.bind;
                t->buf_used[at.bind] = 1;
                t->buf_size[at.bind] = !ptr && ty.base == B_STRUCT ? t->structs[ty.sidx].size : 0;
                break;
            }
            case A_TEXTURE:
                if (at.bind < 0 || at.bind >= 16) fail(t, "texture index out of range");
                s = sym_add(t, name, ty, S_TEX);
                s->idx = at.bind;
                break;
            case A_SAMPLER:
                s = sym_add(t, name, ty, S_SAMPLER);
                s->idx = at.bind;
                break;
            case A_VERTEX_ID: s = sym_add(t, name, mk(B_UINT, 1), S_EXPR); snprintf(s->glsl, sizeof s->glsl, "uint(gl_VertexID)"); break;
            case A_INSTANCE_ID: s = sym_add(t, name, mk(B_UINT, 1), S_EXPR); snprintf(s->glsl, sizeof s->glsl, "uint(gl_InstanceID)"); break;
            case A_BASE_INSTANCE: case A_BASE_VERTEX: s = sym_add(t, name, mk(B_UINT, 1), S_EXPR); snprintf(s->glsl, sizeof s->glsl, "0u"); break;
            case A_POSITION: s = sym_add(t, name, mk(B_FLOAT, 4), S_EXPR); snprintf(s->glsl, sizeof s->glsl, "gl_FragCoord"); break;
            case A_FRONT_FACING: s = sym_add(t, name, mk(B_BOOL, 1), S_EXPR); snprintf(s->glsl, sizeof s->glsl, "gl_FrontFacing"); break;
            default: fail(t, "unsupported entry parameter '%s'", name);
            }
            (void)ref;
        } else {
            struct sym *s = sym_add(t, name, ty, S_VAR);
            sb_printf(decl_params, "%s%s%s %s", first ? "" : ", ", ref && !q.constant ? "inout " : "", ty_name(t, ty), s->glsl);
            first = 0;
        }
        if (!accept_token(t, ",")) break;
    }
    expect(t, ")");
}

static void finish_stage(struct tr *t, struct sb *out, struct sdef *in_def, struct sdef *out_def, struct sb *main_body)
{
    sb_puts(out, "#version 320 es\nprecision highp float;\nprecision highp int;\nprecision highp sampler2D;\n"
                 "precision highp sampler3D;\nprecision highp samplerCube;\nprecision highp sampler2DArray;\n"
                 "precision highp sampler2DShadow;\nprecision highp samplerCubeShadow;\nprecision highp sampler2DArrayShadow;\n");
    sb_puts(out, ld_macros);
    struct msl_stage *st = t->st;
    for (int i = 0; i < 8; i++) {
        if (!t->buf_used[i]) continue;
        int binding = i + (t->vertex ? 0 : 8);
        sb_printf(out, "layout(std430, binding = %d) readonly buffer B%d { uint w_%d[]; };\n", binding, binding, binding);
        st->buf[st->nbuf].index = i;
        st->buf[st->nbuf].size = t->buf_size[i];
        st->nbuf++;
    }
    for (int i = 0; i < 16; i++) {
        /* Compact active bindings in slot order. The destination never exceeds i. */
        if (!st->tex[i].name[0]) continue;
        struct msl_tex *x = &st->tex[st->ntex++];
        if (x != &st->tex[i]) *x = st->tex[i];
        sb_printf(out, "uniform highp %s %s;\n", sampler_type(t->tex_kind[i], t->tex_shadow[i]), x->name);
        x->index = i;
        x->sampler = t->tex_sampler[i] ? t->tex_sampler[i] - 1 : i;
        x->target = sampler_target(t->tex_kind[i]);
    }
    if (in_def) decl_attr_in(t, out, in_def);
    if (out_def) decl_outputs(t, out, out_def);
    if (t->ret_plain) sb_printf(out, "layout(location = 0) out %s fo_0;\n", ty_name(t, t->ret_ty));
    if (t->globals.n) sb_add(out, t->globals.p, t->globals.n);
    if (t->helpers.n) sb_add(out, t->helpers.p, t->helpers.n);
    sb_puts(out, "void main()\n");
    if (main_body->n) sb_add(out, main_body->p, main_body->n);
    else sb_puts(out, "{}\n");
}

static void free_translator(struct tr *t)
{
    free(t->lx.t);
    while (t->pp.strings) {
        struct string_block *b = t->pp.strings;
        t->pp.strings = b->next;
        free(b);
    }
    for (size_t i = 0; i < MACRO_BUCKETS; ++i)
        while (t->pp.macros[i]) macro_remove(&t->pp.macros[i]);
    free(t->structs);
    free(t->globals.p); free(t->helpers.p);
}

void msl_stage_free(struct msl_stage *stage)
{
    free(stage->glsl);
    memset(stage, 0, sizeof *stage);
}

int msl_translate(const char *source, const char *entry, int vertex, const struct ios_metal_constants *constants,
                  struct msl_stage *out, char *error, size_t error_size)
{
    struct tr *t = calloc(1, sizeof *t);
    if (!t) return -1;
    t->err = error;
    t->err_size = error_size;
    t->vertex = vertex;
    t->constants = constants;
    t->st = out;
    t->out_sidx = -1;
    t->in_sidx = -1;
    memset(out, 0, sizeof *out);
    int result = -1;
    switch (setjmp(t->pp.jb)) {
    case 2: snprintf(error, error_size, "shader translation buffer failed"); goto done;
    case 1: goto done;
    }
    /* Predefined macros of the Metal compiler for this device. */
    static const char defs[] = "#define __HAVE_FMA__ 1\n#define __METAL_VERSION__ 120\n#define __METAL_IOS__ 1\n";
    lex_text(&t->lx, defs, sizeof defs - 1, &t->pp, 1);
    lex_text(&t->lx, source, strlen(source), &t->pp, 1);
    t->nsyms = 0;
    while (t->pos < t->lx.n) {
        skip_gnu_attributes(t);
        if (accept_token(t, ";")) continue;                       /* the empty declaration after a function body */
        if (is(t, "using")) { while (!is(t, ";")) t->pos++; t->pos++; continue; }
        if (is(t, "struct")) { parse_struct(t); continue; }
        int qualifier = tk_kind(t) == TK_ID && is_entry_qualifier(tk(t));
        if (qualifier) t->pos++;
        /* Global constants (constexpr constant ...) and functions. */
        size_t start = t->pos;
        struct ty ty;
        struct tqual q = {0};
        if (!parse_type(t, &ty, &q)) fail(t, "declaration expected");
        const char *name = ident(t);
        if (!is(t, "(")) {
            t->pos = start;
            parse_declaration(t, &t->globals, 1);
            continue;
        }
        int wanted = qualifier ? !strcmp(name, entry) : 0;
        if (qualifier && !wanted) { while (!is(t, "{")) t->pos++; skip_braces(t); continue; }
        if (wanted) {
            /* Entry point: its return structure carries the stage outputs. */
            struct sdef *ret = ty.base == B_STRUCT ? &t->structs[ty.sidx] : NULL;
            if (ret) t->out_sidx = ty.sidx;
            else if (!vertex && ty.base >= B_BOOL && ty.base <= B_FLOAT) { t->ret_plain = 1; t->ret_ty = ty; }
            else fail(t, "entry point must return a structure or a fragment colour");
            scope_push(t);
            parse_params(t, NULL);
            struct attrs at;
            parse_attrs(t, &at);
            t->in_main = 1;
            stmt(t, &t->main_body);
            t->in_main = 0;
            scope_pop(t);
            finish_stage(t, &t->final, t->in_sidx >= 0 ? &t->structs[t->in_sidx] : NULL, ret, &t->main_body);
            result = 0;
            goto done;
        }
        /* A helper function. */
        if (t->nfuncs >= 64) fail(t, "too many functions");
        struct func *f = &t->funcs[t->nfuncs++];
        snprintf(f->name, sizeof f->name, "%s", name);
        f->ret = ty;
        scope_push(t);
        sb_printf(&t->helpers, "%s m_%s(", ty_name(t, ty), name);
        parse_params(t, &t->helpers);
        sb_puts(&t->helpers, ")\n");
        size_t start_body = t->helpers.n;
        stmt(t, &t->helpers);
        if (t->helpers.n == start_body) sb_puts(&t->helpers, "{}\n");
        scope_pop(t);
    }
    snprintf(error, error_size, "entry point '%s' not found", entry);
done:
    if (result == 0) { out->glsl = t->final.p; t->final.p = NULL; }
    free(t->final.p);
    free(t->main_body.p);
    free_translator(t);
    free(t);
    return result;
}

/* Read the AIR module with LLVM's stable C API. Keep this dependency local to
 * compiled Metal libraries; source libraries still use the MSL compiler. */
#include <dlfcn.h>
typedef void *air_ref;
#define AIR_API(X) \
 X(air_ref,ContextCreate,(void)) X(void,ContextDispose,(air_ref)) \
 X(air_ref,CreateMemoryBufferWithMemoryRangeCopy,(const char *,size_t,const char *)) \
 X(void,DisposeMemoryBuffer,(air_ref)) X(int,ParseBitcodeInContext2,(air_ref,air_ref,air_ref *)) \
 X(void,DisposeModule,(air_ref)) X(air_ref,GetNamedFunction,(air_ref,const char *)) \
 X(unsigned,GetNamedMetadataNumOperands,(air_ref,const char *)) X(void,GetNamedMetadataOperands,(air_ref,const char *,air_ref *)) \
 X(unsigned,GetMDNodeNumOperands,(air_ref)) X(void,GetMDNodeOperands,(air_ref,air_ref *)) X(const char *,GetMDString,(air_ref,unsigned *)) \
 X(air_ref,IsAInstruction,(air_ref)) X(air_ref,IsAMDString,(air_ref)) X(air_ref,IsAConstantInt,(air_ref)) X(air_ref,IsAConstantFP,(air_ref)) \
 X(unsigned long long,ConstIntGetZExtValue,(air_ref)) X(double,ConstRealGetDouble,(air_ref,int *)) \
 X(unsigned,GetIntTypeWidth,(air_ref)) X(air_ref,TypeOf,(air_ref)) X(int,GetTypeKind,(air_ref)) X(unsigned,GetVectorSize,(air_ref)) X(air_ref,GetElementType,(air_ref)) \
 X(air_ref,GetParam,(air_ref,unsigned)) X(unsigned,CountParams,(air_ref)) X(air_ref,GetFirstBasicBlock,(air_ref)) \
 X(air_ref,GetNextBasicBlock,(air_ref)) X(air_ref,GetFirstInstruction,(air_ref)) X(air_ref,GetNextInstruction,(air_ref)) X(int,GetInstructionOpcode,(air_ref)) \
 X(int,GetNumOperands,(air_ref)) X(air_ref,GetOperand,(air_ref,unsigned)) X(air_ref,GetAggregateElement,(air_ref,unsigned)) \
 X(air_ref,GetFirstUse,(air_ref)) X(air_ref,GetNextUse,(air_ref)) X(air_ref,GetUser,(air_ref)) \
 X(air_ref,GetSuccessor,(air_ref,unsigned)) X(unsigned,GetNumSuccessors,(air_ref)) X(air_ref,GetCondition,(air_ref)) \
 X(unsigned,CountIncoming,(air_ref)) X(air_ref,GetIncomingValue,(air_ref,unsigned)) X(air_ref,GetIncomingBlock,(air_ref,unsigned)) \
 X(int,GetICmpPredicate,(air_ref)) X(int,GetFCmpPredicate,(air_ref)) \
 X(int,GetMaskValue,(air_ref,unsigned)) X(int,IsUndef,(air_ref)) X(air_ref,GetCalledValue,(air_ref)) \
 X(const char *,GetValueName2,(air_ref,size_t *)) X(air_ref,GetGEPSourceElementType,(air_ref)) X(air_ref,GetModuleDataLayout,(air_ref)) \
 X(unsigned long long,OffsetOfElement,(air_ref,air_ref,unsigned)) X(air_ref,StructGetTypeAtIndex,(air_ref,unsigned)) \
 X(unsigned,CountStructElementTypes,(air_ref)) X(const unsigned *,GetIndices,(air_ref)) X(unsigned,GetNumIndices,(air_ref)) \
 X(unsigned long long,ABISizeOfType,(air_ref,air_ref))
#define AIR_DECLARE(ret,name,params) ret (*name) params;
static struct { AIR_API(AIR_DECLARE) air_ref (*GetSwitchCaseValue)(air_ref,unsigned); } air;
static int air_init(void)
{
    static int loaded;
    if (loaded) return loaded > 0;
    void *lib = dlopen("libLLVM.so", RTLD_LAZY | RTLD_LOCAL);
    for (int v = 22; !lib && v >= 15; --v) {
        char path[48];
        snprintf(path, sizeof path, "libLLVM-%d.so", v);
        lib = dlopen(path, RTLD_LAZY | RTLD_LOCAL);
    }
    loaded = -1;
    if (!lib) return 0;
#define AIR_LOAD(ret,name,params) if (!(air.name = dlsym(lib, "LLVM" #name))) { dlclose(lib); return 0; }
    AIR_API(AIR_LOAD)
#undef AIR_LOAD
    air.GetSwitchCaseValue=dlsym(lib,"LLVMGetSwitchCaseValue");
    loaded = 1;
    return 1;
}

struct air_value { air_ref value; char text[192]; int binding; unsigned offset; size_t dynamic_word; };
struct air_shader {
    struct sb gl, declarations;
    air_ref first_block;
    struct air_value *values;
    size_t count, capacity;
    struct msl_stage *stage;
    air_ref layout;
    char output[16][96];
    char reason[144];
    int vertex;
    unsigned fetch_mask;
    air_ref blend_sum[4], blend_source[4];
};

static struct air_value *air_value_add(struct air_shader *s, air_ref v)
{
    if (s->count == s->capacity) {
        size_t cap = s->capacity ? 2*s->capacity : 128;
        void *p = realloc(s->values, cap*sizeof(*s->values));
        if (!p) return NULL;
        s->values = p;
        s->capacity = cap;
    }
    struct air_value *val = &s->values[s->count++];
    *val = (struct air_value){.value=v,.binding=-1};
    snprintf(val->text,sizeof val->text,"v%zu",s->count);
    return val;
}

static struct air_value *air_find(struct air_shader *s, air_ref v)
{
    for (size_t i=s->count; i; i--) if (s->values[i-1].value == v) return &s->values[i-1];
    return NULL;
}

static unsigned air_width(air_ref t)
{
    return air.GetTypeKind(t)==13 ? air.GetVectorSize(t) : 1;
}

static const char *air_float_type(unsigned n)
{
    static const char *const types[] = {"", "float", "vec2", "vec3", "vec4"};
    return n <= 4 ? types[n] : "";
}

static int air_expr(struct air_shader *s, air_ref v, char text[192])
{
    struct air_value *a = air_find(s,v);
    if (a) { snprintf(text,192,"%s",a->text); return 1; }
    air_ref t=air.TypeOf(v);
    unsigned n=air_width(t);
    if (air.IsUndef(v)) { snprintf(text,192,"%s(0.)",air_float_type(n)); return 1; }
    if (air.IsAConstantFP(v)) {
        int lossy;
        snprintf(text,192,"float(%.17g)",air.ConstRealGetDouble(v,&lossy));
        return 1;
    }
    if (air.IsAConstantInt(v)) {
        unsigned long long bits=air.ConstIntGetZExtValue(v);
        if (air.GetIntTypeWidth(t)==32) snprintf(text,192,"int(%uu)",(uint32_t)bits);
        else snprintf(text,192,"%llu",bits);
        return 1;
    }
    if (n<2 || n>4) return 0;
    size_t len=snprintf(text,192,"%s(",air_float_type(n));
    for (unsigned i=0;i<n;i++) {
        air_ref elem=air.GetAggregateElement(v,i);
        char scalar[192];
        if (!elem || !air_expr(s,elem,scalar)) return 0;
        int wrote=snprintf(text+len,192-len,"%s%s",scalar,i+1==n?")":",");
        if (wrote<0 || (size_t)wrote>=192-len) return 0;
        len+=(size_t)wrote;
    }
    return 1;
}

static const char *air_mdstr(air_ref v)
{
    unsigned n;
    return v && air.IsAMDString(v) ? air.GetMDString(v,&n) : "";
}

static int air_fetch_mask(air_ref list, unsigned *mask)
{
    air_ref nodes[64], fields[64];
    unsigned count=air.GetMDNodeNumOperands(list);
    if (count>64) return 0;
    air.GetMDNodeOperands(list,nodes);
    for (unsigned i=0;i<count;i++) {
        unsigned n=air.GetMDNodeNumOperands(nodes[i]);
        if (n<3 || n>64) return 0;
        air.GetMDNodeOperands(nodes[i],fields);
        if (strcmp(air_mdstr(fields[1]),"air.render_target")) continue;
        if (!air.IsAConstantInt(fields[2])) return 0;
        unsigned index=air.ConstIntGetZExtValue(fields[2]);
        if (index>=8) return 0;
        *mask |= 1u<<index;
    }
    return 1;
}

static int air_only_user(air_ref value, air_ref user)
{
    air_ref use=air.GetFirstUse(value);
    return use && air.GetUser(use)==user && !air.GetNextUse(use);
}

/* Fold a componentwise destination + source result into fixed-function blending.
 * Require a floating attachment of the same precision and a single return. */
static void air_fold_additive_fetch(struct air_shader *s, air_ref fn, air_ref inputs,
                                    air_ref outputs, struct ios_metal_pipeline *pipeline)
{
    if (!s->fetch_mask || (s->fetch_mask & (s->fetch_mask-1)) ||
        air.GetMDNodeNumOperands(outputs)!=1) return;
    unsigned target=0;
    while (!(s->fetch_mask & (1u<<target))) target++;
    struct ios_metal_attachment_blend *blend=&pipeline->color[target];
    unsigned width=blend->format==25 || blend->format==55 ? 1 :
                   blend->format==65 || blend->format==105 ? 2 :
                   blend->format==115 || blend->format==125 ? 4 : 0;
    if (!width || blend->blending) return;
    air_ref node, fields[64], nodes[64];
    air.GetMDNodeOperands(outputs,&node);
    unsigned n=air.GetMDNodeNumOperands(node);
    if (n<2 || n>64) return;
    air.GetMDNodeOperands(node,fields);
    if (strcmp(air_mdstr(fields[0]),"air.render_target") ||
        !air.IsAConstantInt(fields[1]) || air.ConstIntGetZExtValue(fields[1])!=target) return;
    air_ref block=air.GetFirstBasicBlock(fn);
    if (!block || air.GetNextBasicBlock(block)) return;
    air_ref input=NULL;
    unsigned count=air.GetMDNodeNumOperands(inputs);
    air.GetMDNodeOperands(inputs,nodes); /* bounded by air_fetch_mask */
    for (unsigned i=0;i<count;i++) {
        air.GetMDNodeOperands(nodes[i],fields);
        if (!strcmp(air_mdstr(fields[1]),"air.render_target")) {
            if (input || !air.IsAConstantInt(fields[0])) return;
            unsigned arg=air.ConstIntGetZExtValue(fields[0]);
            if (arg>=air.CountParams(fn)) return;
            input=air.GetParam(fn,arg);
        }
    }
    if (!input || air_width(air.TypeOf(input))!=width) return;
    air_ref scalar=width==1 ? air.TypeOf(input) : air.GetElementType(air.TypeOf(input));
    int half=blend->format==25 || blend->format==65 || blend->format==115;
    if (air.GetTypeKind(scalar)!=(half?1:2)) return;
    air_ref ret=air.GetFirstInstruction(block);
    while (ret && air.GetNextInstruction(ret)) ret=air.GetNextInstruction(ret);
    if (!ret || air.GetInstructionOpcode(ret)!=1 || air.GetNumOperands(ret)!=1) return;
    air_ref v=air.GetOperand(ret,0), sums[4]={0}, sources[4]={0};
    if (air.TypeOf(v)!=air.TypeOf(input)) return;
    air_ref user=ret;
    for (unsigned j=0;j<width;j++) {
        unsigned lane=0;
        air_ref sum=v;
        if (width>1) {
            if (!air.IsAInstruction(v) || air.GetInstructionOpcode(v)!=51 || !air_only_user(v,user)) return;
            user=v;
            air_ref idx=air.GetOperand(v,2);
            if (!air.IsAConstantInt(idx) || air.ConstIntGetZExtValue(idx)>=width) return;
            lane=air.ConstIntGetZExtValue(idx);
            if (sums[lane]) return;
            sum=air.GetOperand(v,1);
            v=air.GetOperand(v,0);
        }
        if (!air.IsAInstruction(sum) || air.GetInstructionOpcode(sum)!=9 || !air_only_user(sum,user)) return;
        for (int k=0;k<2;k++) {
            air_ref value=air.GetOperand(sum,k);
            if (width>1) {
                if (!air.IsAInstruction(value) || air.GetInstructionOpcode(value)!=50 ||
                    air.GetOperand(value,0)!=input || !air_only_user(value,sum)) continue;
                air_ref idx=air.GetOperand(value,1);
                if (!air.IsAConstantInt(idx) || air.ConstIntGetZExtValue(idx)!=lane) continue;
            } else if (value!=input) continue;
            sums[lane]=sum;
            sources[lane]=air.GetOperand(sum,1-k);
            break;
        }
        if (!sums[lane]) return;
    }
    /* Each lane accounted for one use. Any additional read needs a real fetch. */
    count=0;
    for (air_ref use=air.GetFirstUse(input);use;use=air.GetNextUse(use)) count++;
    if (count!=width) return;
    memcpy(s->blend_sum,sums,sizeof sums);
    memcpy(s->blend_source,sources,sizeof sources);
    blend->blending=1;
    blend->rgb_op=blend->alpha_op=0;
    blend->src_rgb=blend->dst_rgb=blend->src_alpha=blend->dst_alpha=1;
    s->fetch_mask=0;
}

static int air_interface(struct air_shader *s, air_ref list, air_ref fn, int input)
{
    unsigned count=air.GetMDNodeNumOperands(list);
    if (count>64) return 0;
    air_ref nodes[64];
    air.GetMDNodeOperands(list,nodes);
    for (unsigned i=0;i<count;i++) {
        unsigned n=air.GetMDNodeNumOperands(nodes[i]);
        air_ref fields[64];
        if (n>64 || n<2) return 0;
        air.GetMDNodeOperands(nodes[i],fields);
        unsigned arg=input ? (unsigned)air.ConstIntGetZExtValue(fields[0]) : i;
        if ((input && arg>=air.CountParams(fn)) || (!input && i>=16)) return 0;
        const char *kind=air_mdstr(fields[input?1:0]), *type="", *varying="";
        unsigned index=0, size=0;
        for (unsigned k=0;k<n;k++) {
            const char *key=air_mdstr(fields[k]);
            if (!strncmp(key,"generated(",10)) varying=key;
            if (k+1==n) continue;
            if (luna_streq(key, "air.arg_type_name")) type=air_mdstr(fields[k+1]);
            if (luna_streq(key, "air.location_index") || luna_streq(key, "air.render_target")) index=air.ConstIntGetZExtValue(fields[k+1]);
            if (luna_streq(key, "air.buffer_size")) size=air.ConstIntGetZExtValue(fields[k+1]);
        }
        struct air_value *a=input ? air_value_add(s,air.GetParam(fn,arg)) : NULL;
        if (input && !a) return 0;
        char *name=input?a->text:s->output[i];
        size_t cap=input?sizeof a->text:sizeof s->output[i];
        unsigned width=1;
        if (!strncmp(type,"float",5) || !strncmp(type,"half",4)) {
            char last=type[strlen(type)-1];
            if (last>='2' && last<='4') width=(unsigned)(last-'0');
        }
        if (luna_streq(kind, "air.position")) snprintf(name,cap,"%s",input?"gl_FragCoord":"gl_Position");
        else if (luna_streq(kind, "air.vertex_input") || luna_streq(kind, "air.render_target")) {
            snprintf(name,cap,"a%u",index);
            if (input && !s->vertex && s->blend_sum[0])
                snprintf(name,cap,"%s(0.)",air_float_type(width));
            if (index>=32) return 0;
            if (!(input && !s->vertex)) {
                const char *storage=input?"in":(s->fetch_mask & (1u<<index))?"inout":"out";
                sb_printf(&s->gl,"layout(location=%u) %s %s %s;\n",index,storage,air_float_type(width),name);
            }
        } else if (luna_streq(kind, "air.vertex_output") || luna_streq(kind, "air.fragment_input")) {
            if (!*varying || strlen(varying)+2>cap) return 0;
            name[0]='u';
            for (size_t j=0;j<=strlen(varying);j++)
                name[j+1]=!varying[j] ? 0 : isalnum((unsigned char)varying[j]) ? varying[j] : '_';
            sb_printf(&s->gl,"%s %s %s;\n",input?"in":"out",air_float_type(width),name);
        } else if (input && luna_streq(kind, "air.buffer") && index<8 && s->stage->nbuf<8) {
            a->binding=(int)index+(s->vertex?0:8);
            sb_printf(&s->gl,"layout(std430,binding=%d) readonly buffer B%d { uint w%d[]; };\n",a->binding,a->binding,a->binding);
            s->stage->buf[s->stage->nbuf++]=(struct msl_buf){(int)index,size};
        } else if (input && luna_streq(kind, "air.texture") && index<16 && s->stage->ntex<16 && !strncmp(type,"texture2d<",10)) {
            a->binding=(int)index;
            snprintf(name,cap,"tex%d_%u",s->vertex,index);
            sb_printf(&s->gl,"uniform highp sampler2D %s;\n",name);
            struct msl_tex *t=&s->stage->tex[s->stage->ntex++];
            snprintf(t->name,sizeof t->name,"tex%d_%u",s->vertex,index);
            t->index=t->sampler=index; t->target=GL_TEXTURE_2D;
        } else if (input && luna_streq(kind, "air.sampler") && index<16) a->binding=(int)index;
        else { snprintf(s->reason,sizeof s->reason,"unsupported AIR interface %.80s",kind); return 0; }
    }
    return 1;
}

/* Values defined in one basic block may be used in a successor. Give them
 * function scope in multi-block shaders; keep straight-line declarations local. */
static const char *air_decl(struct air_shader *s, const char *type, const char *name)
{
    if (!s->first_block) return type;
    sb_printf(&s->declarations,"%s %s;\n",type,name);
    return "";
}

static int air_block_index(struct air_shader *s, air_ref block)
{
    int index=0;
    for (air_ref b=s->first_block;b;b=air.GetNextBasicBlock(b),index++)
        if (b==block) return index;
    return -1;
}

static int air_instruction(struct air_shader *s, air_ref inst)
{
    int op=air.GetInstructionOpcode(inst), argc=air.GetNumOperands(inst);
    struct air_value *dst=air_value_add(s,inst);
    if (!dst) return 0;
    air_ref args[3]={0};
    char x[3][192]={{0}};
    for (int i=0;i<argc && i<3;i++) args[i]=air.GetOperand(inst,i);
    unsigned width=air_width(air.TypeOf(inst));
    const char *type=air_float_type(width);
    for (unsigned i=0;i<4;i++)
        if (s->blend_sum[i]==inst) return air_expr(s,s->blend_source[i],dst->text);
    if (op==1) { /* ret */
        if (air.GetTypeKind(air.TypeOf(args[0]))==10) {
            unsigned written=0;
            air_ref v=args[0];
            while (!air.IsUndef(v)) {
                if (!air_find(s,v) || air.GetInstructionOpcode(v)!=54 || air.GetNumIndices(v)!=1) return 0;
                unsigned i=air.GetIndices(v)[0];
                if (i>=16 || !*s->output[i]) return 0;
                if (!(written & (1u<<i))) {
                    if (!air_expr(s,air.GetOperand(v,1),x[0])) return 0;
                    sb_printf(&s->gl,"%s=%s;\n",s->output[i],x[0]);
                    written |= 1u<<i;
                }
                v=air.GetOperand(v,0);
            }
        } else if (!s->vertex && *s->output[0]) {
            if (!air_expr(s,args[0],x[0])) return 0;
            sb_printf(&s->gl,"%s=%s;\n",s->output[0],x[0]);
        }
        if (s->vertex) sb_puts(&s->gl,"gl_Position.z=2.*gl_Position.z-gl_Position.w; gl_Position.y=-gl_Position.y;\n");
        if (s->first_block) sb_puts(&s->gl,"return;\n");
        return 1;
    }
    if (op==29 || op==41) { /* typed GEP or bitcast of a resource */
        struct air_value *src=air_find(s,args[0]);
        if (!src || src->binding<0) return 0;
        dst->binding=src->binding; dst->offset=src->offset;
        dst->dynamic_word=src->dynamic_word;
        if (op==41) { memcpy(dst->text,src->text,sizeof dst->text); return 1; }
        air_ref t=air.GetGEPSourceElementType(inst);
        for (int i=1;i<argc;i++) {
            air_ref idx=air.GetOperand(inst,i);
            unsigned long long add;
            if (i>1 && air.GetTypeKind(t)==10) {
                if (!air.IsAConstantInt(idx)) return 0;
                unsigned long long k=air.ConstIntGetZExtValue(idx);
                if (k>=air.CountStructElementTypes(t)) return 0;
                add=air.OffsetOfElement(s->layout,t,k); t=air.StructGetTypeAtIndex(t,k);
            } else {
                if (i>1) {
                    if (air.GetTypeKind(t)!=11 && air.GetTypeKind(t)!=13) return 0;
                    t=air.GetElementType(t);
                }
                unsigned long long stride=air.ABISizeOfType(s->layout,t);
                if (!air.IsAConstantInt(idx)) {
                    /* GLSL SSBO indices address words; keep the constant byte offset folded. */
                    if (stride%4 || stride/4>INT32_MAX || !air_expr(s,idx,x[0])) return 0;
                    if (dst->dynamic_word!=s->count) {
                        char word[48];
                        snprintf(word,sizeof word,"word%zu",s->count);
                        sb_printf(&s->gl,"%s %s=",air_decl(s,"int",word),word);
                        if (dst->dynamic_word) sb_printf(&s->gl,"word%zu+",dst->dynamic_word);
                        dst->dynamic_word=s->count;
                    } else sb_printf(&s->gl,"word%zu+=",s->count);
                    sb_printf(&s->gl,"int(%s)*%llu;\n",x[0],stride/4);
                    continue;
                }
                add=air.ConstIntGetZExtValue(idx)*stride;
            }
            if (add>UINT32_MAX-dst->offset) return 0;
            dst->offset+=(unsigned)add;
        }
        return 1;
    }
    if (op==27) { /* load a float scalar or vector */
        struct air_value *src=air_find(s,args[0]);
        air_ref t=air.TypeOf(inst);
        if (width>1) t=air.GetElementType(t);
        if (!src || src->binding<0 || src->offset%4 || air.GetTypeKind(t)!=2 || !*type) return 0;
        sb_printf(&s->gl,"%s %s=%s(",air_decl(s,type,dst->text),dst->text,type);
        for (unsigned i=0;i<width;i++) {
            sb_printf(&s->gl,"%suintBitsToFloat(w%d[",i?",":"",src->binding);
            if (src->dynamic_word) sb_printf(&s->gl,"word%zu+",src->dynamic_word);
            sb_printf(&s->gl,"%u])",src->offset/4+i);
        }
        sb_puts(&s->gl,");\n"); return 1;
    }
    if (op==44) { /* phi: only the value from the incoming edge is live */
        unsigned count=air.CountIncoming(inst);
        if (!count || !*type) return 0;
        air_ref scalar=air.TypeOf(inst);
        if (width>1) scalar=air.GetElementType(scalar);
        if (air.GetTypeKind(scalar)!=1 && air.GetTypeKind(scalar)!=2) return 0;
        sb_printf(&s->gl,"%s %s=",air_decl(s,type,dst->text),dst->text);
        for (unsigned j=0;j<count;j++) {
            if (!air_expr(s,air.GetIncomingValue(inst,j),x[0])) return 0;
            if (j+1<count) sb_printf(&s->gl,"pred==%d?%s:",air_block_index(s,air.GetIncomingBlock(inst,j)),x[0]);
            else sb_printf(&s->gl,"%s;\n",x[0]);
        }
        return 1;
    }
    if (op==54) return 1; /* Assemble the returned aggregate at ret. */
    if (!*type || !argc || !air_expr(s,args[0],x[0])) return 0;
    if (op==32 && air.GetIntTypeWidth(air.TypeOf(args[0]))==32 && air.GetIntTypeWidth(air.TypeOf(inst))==64) {
        /* Keep the signed 32-bit index for SSBO addressing. Other i64 uses
         * would require an actual 64-bit arithmetic representation. */
        for (air_ref use=air.GetFirstUse(inst);use;use=air.GetNextUse(use))
            if (air.GetInstructionOpcode(air.GetUser(use))!=29) return 0;
        snprintf(dst->text,sizeof dst->text,"%s",x[0]);
    } else if ((op==8 || op==15) && air.GetTypeKind(air.TypeOf(inst))==8 && air.GetIntTypeWidth(air.TypeOf(inst))==32) {
        if (!air_expr(s,args[1],x[1])) return 0;
        sb_printf(&s->gl,"%s %s=int(%s)%cint(%s);\n",air_decl(s,"int",dst->text),dst->text,x[0],op==8?'+':'/',x[1]);
    } else if (op==42 || op==43 || op==23) { /* scalar comparisons and boolean and */
        if (width!=1 || !air_expr(s,args[1],x[1])) return 0;
        const char *cmp=NULL;
        if (op==42 && air.GetTypeKind(air.TypeOf(args[0]))==8 && air.GetIntTypeWidth(air.TypeOf(args[0]))==32) {
            int pred=air.GetICmpPredicate(inst);
            cmp=pred==32?"==":pred==33?"!=":pred==38?">":pred==39?">=":pred==40?"<":pred==41?"<=":NULL;
        } else if (op==43) {
            int pred=air.GetFCmpPredicate(inst);
            /* Predicates 8..15 are the negations of 7..0, including
             * unordered operands. GLSL relational operators are ordered. */
            if ((unsigned)pred > 15) return 0;
            int ordered = pred < 8 ? pred : 15-pred;
            static const char *const rel[] = {NULL,"==",">",">=","<","<=","!="};
            sb_printf(&s->gl,"%s %s=%s(",air_decl(s,"bool",dst->text),dst->text,pred >= 8 ? "!" : "");
            if (ordered == 0) sb_puts(&s->gl,"false");
            else {
                if (ordered >= 6) sb_printf(&s->gl,"!isnan(%s)&&!isnan(%s)",x[0],x[1]);
                if (ordered == 6) sb_puts(&s->gl,"&&");
                if (ordered < 7) sb_printf(&s->gl,"%s%s%s",x[0],rel[ordered],x[1]);
            }
            sb_puts(&s->gl,");\n");
            return 1;
        } else if (op==23 && air.GetIntTypeWidth(air.TypeOf(inst))==1) cmp="&&";
        if (!cmp) return 0;
        sb_printf(&s->gl,"%s %s=%s%s%s;\n",air_decl(s,"bool",dst->text),dst->text,x[0],cmp,x[1]);
    } else if (op==9 || op==11 || op==13 || op==16) {
        if (!air_expr(s,args[1],x[1])) return 0;
        sb_printf(&s->gl,"%s %s=%s%c%s;\n",air_decl(s,type,dst->text),dst->text,x[0],op==9?'+':op==11?'-':op==13?'*':'/',x[1]);
    } else if (op==37 || op==38) { /* fptrunc / fpext between float and half */
        sb_printf(&s->gl,"%s %s=%s(%s);\n",air_decl(s,type,dst->text),dst->text,type,x[0]);
    } else if (op==50 || op==51) {
        if (!air_expr(s,args[1],x[1])) return 0;
        if (op==50) sb_printf(&s->gl,"%s %s=%s[%s];\n",air_decl(s,type,dst->text),dst->text,x[0],x[1]);
        else {
            if (!air_expr(s,args[2],x[2])) return 0;
            sb_printf(&s->gl,"%s %s=%s; %s[%s]=%s;\n",air_decl(s,type,dst->text),dst->text,x[0],dst->text,x[2],x[1]);
        }
    } else if (op==52) {
        if (!air_expr(s,args[1],x[1])) return 0;
        unsigned in=air_width(air.TypeOf(args[0]));
        sb_printf(&s->gl,"%s %s=%s(",air_decl(s,type,dst->text),dst->text,type);
        for (unsigned i=0;i<width;i++) {
            int k=air.GetMaskValue(inst,i);
            if (i) sb_puts(&s->gl,",");
            if (k<0) sb_puts(&s->gl,"0.");
            else sb_printf(&s->gl,"%s[%u]",x[(unsigned)k>=in],(unsigned)k%in);
        }
        sb_puts(&s->gl,");\n");
    } else if (op==45) {
        size_t len;
        const char *fn=air.GetValueName2(air.GetCalledValue(inst),&len);
        if (!strncmp(fn,"air.convert.f.",14)) sb_printf(&s->gl,"%s %s=%s(%s);\n",air_decl(s,type,dst->text),dst->text,type,x[0]);
        else if (luna_streq(fn, "air.convert.s.i32.f.f32")) sb_printf(&s->gl,"%s %s=int(%s);\n",air_decl(s,"int",dst->text),dst->text,x[0]);
        else if (luna_streq(fn, "air.fast_sqrt.f32") || luna_streq(fn, "air.fast_cos.f32") ||
                 luna_streq(fn, "air.fast_sin.f32")) {
            const char *func = luna_streq(fn, "air.fast_sqrt.f32") ? "sqrt" :
                               luna_streq(fn, "air.fast_cos.f32") ? "cos" : "sin";
            sb_printf(&s->gl,"%s %s=%s(%s);\n",air_decl(s,type,dst->text),dst->text,func,x[0]);
        } else if ((luna_streq(fn, "air.fmax.f16") || luna_streq(fn, "air.fmin.f16")) && air_expr(s,args[1],x[1])) {
            sb_printf(&s->gl,"%s %s=isnan(%s)?%s:isnan(%s)?%s:%s(%s,%s);\n",
                      air_decl(s,type,dst->text),dst->text,x[0],x[1],x[1],x[0],
                      luna_streq(fn, "air.fmax.f16")?"max":"min",x[0],x[1]);
        }
        else if (luna_streq(fn, "air.fast_fmod.f32") && air_expr(s,args[1],x[1]))
            sb_printf(&s->gl,"%s %s=%s-trunc(%s/%s)*%s;\n",air_decl(s,type,dst->text),dst->text,x[0],x[0],x[1],x[1]);
        else if (luna_streq(fn, "air.fast_clamp.f32") && air_expr(s,args[1],x[1]) && air_expr(s,args[2],x[2]))
            sb_printf(&s->gl,"%s %s=clamp(%s,%s,%s);\n",air_decl(s,type,dst->text),dst->text,x[0],x[1],x[2]);
        else if (!strncmp(fn,"air.dot.",8) && air_expr(s,args[1],x[1])) sb_printf(&s->gl,"%s %s=dot(%s,%s);\n",air_decl(s,"float",dst->text),dst->text,x[0],x[1]);
        else if (!strncmp(fn,"air.sample_texture_2d.",22) && argc==8 && air_expr(s,args[2],x[2])) {
            struct air_value *texture=air_find(s,args[0]), *sampler=air_find(s,args[1]);
            if (!texture || !sampler || !air.IsAConstantInt(air.GetOperand(inst,3)) ||
                !air.ConstIntGetZExtValue(air.GetOperand(inst,3)) || !air.IsAConstantInt(air.GetOperand(inst,5)) ||
                air.ConstIntGetZExtValue(air.GetOperand(inst,5))) return 0;
            air_ref off=air.GetOperand(inst,4);
            for (unsigned i=0;i<2;i++) {
                air_ref elem=air.GetAggregateElement(off,i);
                if (!elem || !air.IsAConstantInt(elem) || air.ConstIntGetZExtValue(elem)) return 0;
            }
            for (int i=0;i<s->stage->ntex;i++) if (s->stage->tex[i].index==texture->binding) s->stage->tex[i].sampler=sampler->binding;
            sb_printf(&s->gl,"%s %s=texture(%s,%s);\n",air_decl(s,type,dst->text),dst->text,x[0],x[2]);
        } else { snprintf(s->reason,sizeof s->reason,"unsupported AIR intrinsic %.96s",fn); return 0; }
    } else return 0;
    return 1;
}

/* Emit forward edges in layout order. Each block executes at most once and
 * pred selects PHI inputs. Back edges need a loop and are rejected here. */
static int air_body(struct air_shader *s, air_ref fn)
{
    air_ref first=air.GetFirstBasicBlock(fn);
    if (!first) return 0;
    if (air.GetNextBasicBlock(first)) s->first_block=first;
    struct sb prefix={0};
    if (s->first_block) { prefix=s->gl; s->gl=(struct sb){0}; }
    int index=0, ok=1;
    if (s->first_block) sb_puts(&s->gl,"int block=0,pred=-1;\n");
    for (air_ref b=first;b && ok;b=air.GetNextBasicBlock(b),index++) {
        if (s->first_block) sb_printf(&s->gl,"if(block==%d){\n",index);
        for (air_ref i=air.GetFirstInstruction(b);i && ok;i=air.GetNextInstruction(i)) {
            int op=air.GetInstructionOpcode(i);
            if (op!=2 && op!=3) {
                ok=air_instruction(s,i);
                if (!ok && !*s->reason) snprintf(s->reason,sizeof s->reason,"unsupported AIR opcode %d",op);
                continue;
            }
            unsigned count=air.GetNumSuccessors(i);
            for (unsigned j=0;j<count;j++) {
                if (air_block_index(s,air.GetSuccessor(i,j))<=index) {
                    snprintf(s->reason,sizeof s->reason,"AIR branch requires non-forward control flow");
                    ok=0; break;
                }
            }
            if (!ok || !count) { ok=0;break; }
            int target=air_block_index(s,air.GetSuccessor(i,0));
            char expr[192];
            sb_printf(&s->gl,"pred=%d;\n",index);
            if (op==2 && count==1) sb_printf(&s->gl,"block=%d;\n",target);
            else if (op==2 && count==2 && air_expr(s,air.GetCondition(i),expr))
                sb_printf(&s->gl,"block=%s?%d:%d;\n",expr,target,air_block_index(s,air.GetSuccessor(i,1)));
            else if (op==3 && air_expr(s,air.GetOperand(i,0),expr)) {
                sb_printf(&s->gl,"switch(%s){\n",expr);
                for (unsigned j=1;j<count;j++) {
                    air_ref value=air.GetSwitchCaseValue ? air.GetSwitchCaseValue(i,j) : air.GetOperand(i,2*j);
                    if (!air_expr(s,value,expr)) { ok=0;break; }
                    sb_printf(&s->gl,"case %s:block=%d;break;\n",expr,air_block_index(s,air.GetSuccessor(i,j)));
                }
                sb_printf(&s->gl,"default:block=%d;break;}\n",target);
            } else ok=0;
        }
        if (s->first_block) sb_puts(&s->gl,"}\n");
    }
    if (!s->first_block) return ok;
    if (s->declarations.n) sb_add(&prefix,s->declarations.p,s->declarations.n);
    if (s->gl.n) sb_add(&prefix,s->gl.p,s->gl.n);
    free(s->declarations.p);free(s->gl.p);s->gl=prefix;
    return ok;
}

static int translate_library(struct library *l, struct ios_metal_air slice, const char *entry, int vertex,
                             struct msl_stage *out, char *error, size_t cap, struct ios_metal_pipeline *pipeline)
{
    if (!slice.size) return msl_translate(l->source,entry,vertex,vertex ? &pipeline->vertex_constants : &pipeline->fragment_constants,out,error,cap);
    if (slice.offset>l->length || slice.size>l->length-slice.offset || !air_init()) {
        snprintf(error,cap,"invalid AIR slice or LLVM bitcode reader unavailable"); return -1;
    }
    air_ref ctx=air.ContextCreate(), mod=NULL;
    air_ref buf=air.CreateMemoryBufferWithMemoryRangeCopy(l->source+slice.offset,slice.size,entry);
    struct air_shader s={.stage=out,.vertex=vertex};
    int ok=0;
    if (!air.ParseBitcodeInContext2(ctx,buf,&mod)) {
        const char *stage=vertex?"air.vertex":"air.fragment";
        air_ref fn=air.GetNamedFunction(mod,entry), node, fields[3];
        if (fn && air.GetNamedMetadataNumOperands(mod,stage)==1) {
            air.GetNamedMetadataOperands(mod,stage,&node);
            if (air.GetMDNodeNumOperands(node)==3) {
                air.GetMDNodeOperands(node,fields);
                s.layout=air.GetModuleDataLayout(mod);
                ok=vertex || air_fetch_mask(fields[2],&s.fetch_mask);
                if (ok && s.fetch_mask) air_fold_additive_fetch(&s,fn,fields[2],fields[1],pipeline);
                sb_puts(&s.gl,"#version 320 es\n");
                if (s.fetch_mask) sb_puts(&s.gl,"#extension GL_EXT_shader_framebuffer_fetch : require\n");
                sb_puts(&s.gl,"precision highp float; precision highp int;\n");
                ok=ok && air_interface(&s,fields[1],fn,0) && air_interface(&s,fields[2],fn,1);
                sb_puts(&s.gl,"void main(){\n");
                ok=ok && air_body(&s,fn);
                sb_puts(&s.gl,"}\n");
            }
        }
        air.DisposeModule(mod);
    }
    air.DisposeMemoryBuffer(buf);
    air.ContextDispose(ctx);
    free(s.values);
    if (ok) { out->glsl=s.gl.p; return 0; }
    free(s.gl.p);
    snprintf(error,cap,"%s: %s",entry,*s.reason?s.reason:"invalid AIR module or stage metadata");
    return -1;
}

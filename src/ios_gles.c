/*
 * Copyright © 2026 Yuichiro Nakada / Project Lunaria
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

/*
 * OpenGL ES and EGL for the 64-bit iOS guest, on the host's own GL.
 *
 * The guest's libEGL and libGLESv2 are ANGLE, which would turn every call into Metal and have the host turn
 * that back into GL. The host takes those imports itself instead: an OpenGL ES entry point is forwarded to the
 * host's function of the same name, with its arguments moved from the guest's AAPCS64 registers and stack to the
 * host's calling convention. The signature of each entry point comes from ios_gles_table.h, generated from the
 * OpenGL ES headers; only the few calls that differ between ANGLE and a native driver are written out below.
 *
 * EGL is reduced to what MetalANGLEKit does with it: a context per MGLContext, and a window surface per
 * CAMetalLayer, which is a framebuffer object of the layer's size that eglSwapBuffers hands to the compositor.
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl32.h>
#include <GLES2/gl2ext.h>

#include "ios_host.h"

/* Write a GLES framebuffer as a top-down binary RGB PPM. */
int ios_gles_snapshot_ppm(const char *path, int w, int h, GLuint fbo)
{
    enum { STRIP = 64 };
    if (w <= 0 || h <= 0 || (size_t)w > SIZE_MAX / 4 / STRIP) return -1;
    size_t stride = (size_t)w * 4;
    uint8_t *pixels = calloc(h < STRIP ? h : STRIP, stride);
    if (!pixels) return -1;
    FILE *file = fopen(path, "wb");
    if (!file) { free(pixels); return -1; }

    /* Guest row strides, skips and buffer bindings must not affect host memory. */
    const GLenum pack[] = {GL_PACK_ALIGNMENT, GL_PACK_ROW_LENGTH, GL_PACK_SKIP_ROWS, GL_PACK_SKIP_PIXELS};
    GLint saved[4], read_fbo, buffer, source;
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read_fbo);
    glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &buffer);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo);
    glGetIntegerv(GL_READ_BUFFER, &source);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    for (int i = 0; i < 4; ++i) {
        glGetIntegerv(pack[i], &saved[i]);
        glPixelStorei(pack[i], i == 0 ? 4 : 0);
    }

    int ok = source != GL_NONE && glCheckFramebufferStatus(GL_READ_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE &&
             fprintf(file, "P6\n%d %d\n255\n", w, h) > 0;
    while (ok && h) {
        int rows = h < STRIP ? h : STRIP;
        h -= rows;
        glReadPixels(0, h, w, rows, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
        while (ok && rows) {
            uint8_t *row = pixels + --rows * stride;
            /* Compact RGBA to RGB in place. The write cursor never overtakes the read cursor. */
            uint8_t *dst = row;
            for (const uint8_t *src = row; src < row + stride; src += 4) {
                *dst++ = src[0];
                *dst++ = src[1];
                *dst++ = src[2];
            }
            ok = fwrite(row, 3, w, file) == (size_t)w;
        }
    }
    for (int i = 0; i < 4; ++i) glPixelStorei(pack[i], saved[i]);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, (GLuint)buffer);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, (GLuint)read_fbo);
    free(pixels);
    return fclose(file) == 0 && ok ? 0 : -1;
}

extern int arm_exec_host_egl_init(void);
extern int arm_exec_host_egl_handles(void **display, void **config);
extern bool luna_comp_submit_framebuffer(int w, int h, int swap_interval, unsigned int framebuffer, bool top_first);
extern void luna_touch_test_tick(int frame_count);

/* ---- the OpenGL ES entry points ---------------------------------------------------------------------------- */

/* A signature: the result's letter, then the argument's: v void, i 32-bit integer, b boolean, p pointer or 64-bit
 * integer, f float. */
struct gl_entry { const char *name, *sig; void *host; int resolved; };
static struct gl_entry gl_entries[] = {
#include "ios_gles_table.h"
};
#define GL_ENTRY_COUNT (sizeof gl_entries / sizeof *gl_entries)

static int entry_compare(const void *key, const void *entry)
{
    return strcmp(key, ((const struct gl_entry *)entry)->name);
}
static struct gl_entry *entry_named(const char *name)
{
    return bsearch(name, gl_entries, GL_ENTRY_COUNT, sizeof *gl_entries, entry_compare);
}

/* The host's function for an entry point; a vendor suffix is dropped when the core function exists, since the
 * host is a native ES 3.2 driver. */
static void *host_function(const struct gl_entry *e)
{
    static const char *const vendors[] = { "OES", "EXT", "ANGLE", "KHR", "NV", "IMG", "APPLE", "QCOM", "ARM", "MESA" };
    size_t n = strlen(e->name);
    for (unsigned i = 0; i < sizeof vendors / sizeof *vendors; i++) {
        size_t v = strlen(vendors[i]);
        char core[128];
        if (n <= v + 2 || strcmp(e->name + n - v, vendors[i]) || n - v >= sizeof core) continue;
        memcpy(core, e->name, n - v);
        core[n - v] = 0;
        if (entry_named(core)) return (void *)eglGetProcAddress(core);
    }
    return (void *)eglGetProcAddress(e->name);
}

/* Darwin packs an argument that does not fit the registers at its own alignment on the stack. */
static uint64_t stack_argument(uint64_t *sp, unsigned size)
{
    uint64_t value = 0;
    *sp = (*sp + size - 1) & ~(uint64_t)(size - 1);
    memcpy(&value, ios_gp(*sp), size);
    *sp += size;
    return value;
}

/* The host side receives six integers in registers, eight floats in vector registers, and the rest of the
 * integers on the stack: a function of this shape reads whichever of them the real prototype has. */
typedef uint64_t (*gl_function)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
                                double, double, double, double, double, double, double, double,
                                uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);

static uint64_t forward(ios_reg *r, const struct gl_entry *e, void *host)
{
    uint64_t ints[12] = {0}, sp = r[13];
    double floats[8] = {0};
    unsigned gp = 0, fp = 0, ni = 0, nf = 0;
    for (const char *c = e->sig + 1; *c; c++) {
        if (*c == 'f') {
            uint64_t bits = fp < 8 ? ios_fp_arg_bits(fp++) : stack_argument(&sp, 4);
            bits &= 0xffffffffu;
            if (nf < 8) memcpy(&floats[nf++], &bits, 8);
            continue;
        }
        unsigned size = *c == 'b' ? 1 : *c == 'i' ? 4 : 8;
        uint64_t value = gp < 8 ? r[gp++] : stack_argument(&sp, size);
        if (size < 8) value &= size == 1 ? 0xffu : 0xffffffffu;
        if (ni < 12) ints[ni++] = value;
    }
    uint64_t result = ((gl_function)host)(ints[0], ints[1], ints[2], ints[3], ints[4], ints[5],
                                          floats[0], floats[1], floats[2], floats[3], floats[4], floats[5], floats[6], floats[7],
                                          ints[6], ints[7], ints[8], ints[9], ints[10], ints[11]);
    switch (e->sig[0]) {
    case 'b': return result & 0xffu;
    case 'i': return result & 0xffffffffu;
    default: return result;
    }
}

/* ---- the default framebuffer: what the guest's "framebuffer 0" is ---------------------------------------------- */

struct surface { ios_va layer; unsigned width, height; GLuint fbo, color, depth_stencil; };
struct context { EGLContext host; int started; };

static EGLDisplay host_display;
static EGLConfig host_config;
static struct context *current_context;
static struct surface *current_surface;
static GLuint default_fbo;

static int host_start(void)
{
    void *dpy, *cfg;
    if (host_display) return 1;
    if (!arm_exec_host_egl_handles(&dpy, &cfg) && (!arm_exec_host_egl_init() || !arm_exec_host_egl_handles(&dpy, &cfg))) {
        fprintf(stderr, "[gles] host EGL handles unavailable\n");
        return 0;
    }
    host_display = (EGLDisplay)dpy;
    host_config = (EGLConfig)cfg;
    eglBindAPI(EGL_OPENGL_ES_API);
    return 1;
}

/* The window surface's pixels: a colour and a depth-stencil renderbuffer of the layer's size. */
static void surface_attach(struct surface *s)
{
    unsigned w, h;
    ios_layer_drawable_size(s->layer, &w, &h);
    if (!w || !h) { w = 1; h = 1; }
    if (s->fbo && s->width == w && s->height == h) return;
    GLint renderbuffer, framebuffer;
    glGetIntegerv(GL_RENDERBUFFER_BINDING, &renderbuffer);
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &framebuffer);
    if (!s->fbo) {
        glGenFramebuffers(1, &s->fbo);
        glGenRenderbuffers(1, &s->color);
        glGenRenderbuffers(1, &s->depth_stencil);
    }
    s->width = w;
    s->height = h;
    glBindRenderbuffer(GL_RENDERBUFFER, s->color);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, w, h);
    glBindRenderbuffer(GL_RENDERBUFFER, s->depth_stencil);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, w, h);
    glBindFramebuffer(GL_FRAMEBUFFER, s->fbo);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, s->color);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, s->depth_stencil);
    glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)framebuffer);
    glBindRenderbuffer(GL_RENDERBUFFER, (GLuint)renderbuffer);
}

/* ---- calls that differ from the host's driver ------------------------------------------------------------------- */

/* A string the guest may read: guest memory, kept for the life of the process. */
static ios_va guest_string(const char *text)
{
    static struct { const char *host; ios_va guest; } cache[64];
    static unsigned used;
    if (!text) return 0;
    for (unsigned i = 0; i < used; i++) if (cache[i].host == text || !strcmp(cache[i].host, text)) return cache[i].guest;
    ios_va guest = ios_strdup(text);
    if (used < sizeof cache / sizeof *cache) { cache[used].host = strdup(text); cache[used++].guest = guest; }
    return guest;
}

static void gl_get_string(ios_reg *r)
{
    const char *text = (const char *)glGetString((GLenum)r[0]);
    r[0] = guest_string(text);
}
static void gl_get_stringi(ios_reg *r)
{
    const char *text = (const char *)glGetStringi((GLenum)r[0], (GLuint)r[1]);
    r[0] = guest_string(text);
}
static void gl_bind_framebuffer(ios_reg *r)
{
    glBindFramebuffer((GLenum)r[0], r[1] ? (GLuint)r[1] : default_fbo);
}
/* The guest never sees the host object that stands for its framebuffer 0. */
static void gl_get_integerv(ios_reg *r)
{
    GLint *out = (GLint *)ios_gp(r[1]);
    GLenum name = (GLenum)r[0];
    glGetIntegerv(name, out);
    if ((name == GL_FRAMEBUFFER_BINDING || name == GL_READ_FRAMEBUFFER_BINDING) && default_fbo && (GLuint)*out == default_fbo) *out = 0;
}
static GLenum buffer_name(GLenum buffer) { return buffer == GL_BACK ? GL_COLOR_ATTACHMENT0 : buffer; }
static void gl_draw_buffers(ios_reg *r)
{
    GLenum buffers[16];
    GLsizei n = (GLsizei)r[0] < 16 ? (GLsizei)r[0] : 16;
    const GLenum *given = ios_gp(r[1]);
    for (GLsizei i = 0; i < n; i++) buffers[i] = buffer_name(given[i]);
    glDrawBuffers(n, buffers);
}
static void gl_read_buffer(ios_reg *r) { glReadBuffer(buffer_name((GLenum)r[0])); }
/* EXT_multisampled_render_to_texture: an ordinary attachment; the samples are the driver's business. */
static void gl_framebuffer_texture_multisample(ios_reg *r)
{
    glFramebufferTexture2D((GLenum)r[0], (GLenum)r[1], (GLenum)r[2], (GLuint)r[3], (GLint)r[4]);
}
static void gl_nothing(ios_reg *r) { (void)r; }

static void (*special_function(const char *name))(ios_reg *)
{
    static const struct { const char *name; void (*fn)(ios_reg *); } specials[] = {
        { "glGetString", gl_get_string }, { "glGetStringi", gl_get_stringi },
        { "glBindFramebuffer", gl_bind_framebuffer }, { "glGetIntegerv", gl_get_integerv },
        { "glDrawBuffers", gl_draw_buffers }, { "glDrawBuffersEXT", gl_draw_buffers }, { "glReadBuffer", gl_read_buffer },
        { "glFramebufferTexture2DMultisampleEXT", gl_framebuffer_texture_multisample },
        { "glFramebufferTexture2DMultisampleIMG", gl_framebuffer_texture_multisample },
        { "glDiscardFramebufferEXT", gl_nothing },
    };
    for (unsigned i = 0; i < sizeof specials / sizeof *specials; i++)
        if (!strcmp(specials[i].name, name)) return specials[i].fn;
    return NULL;
}

/* One handler serves every OpenGL ES import; the stub it was entered through says which. */
static void gl_dispatch(ios_reg *r)
{
    const char *symbol = ios_host_stub_symbol();
    struct gl_entry *e = entry_named(symbol + 1);
    if (!e) { fprintf(stderr, "[gles] %s is not an OpenGL ES entry point\n", symbol); r[0] = 0; return; }
    void (*special)(ios_reg *) = special_function(e->name);
    if (special) { special(r); return; }
    if (!e->resolved) { e->host = host_function(e); e->resolved = 1; }
    if (!e->host) {
        fprintf(stderr, "[gles] the host has no %s\n", e->name);
        r[0] = 0;
        return;
    }
    r[0] = forward(r, e, e->host);
}

/* ---- EGL ------------------------------------------------------------------------------------------------------ */

static void egl_display(ios_reg *r) { r[0] = 1; }
static void egl_initialize(ios_reg *r)
{
    if (!host_start()) { r[0] = 0; return; }
    if (r[1]) ios_wr32(r[1], 1);
    if (r[2]) ios_wr32(r[2], 5);
    r[0] = 1;
}
static void egl_choose_config(ios_reg *r)
{
    if (r[2] && r[3]) ios_wrp(r[2], 1);
    if (r[4]) ios_wr32(r[4], 1);
    r[0] = 1;
}
static void egl_create_context(ios_reg *r)
{
    struct context *share = (struct context *)(uintptr_t)r[2];
    static const EGLint attributes[] = { EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 2, EGL_NONE };
    struct context *c = host_start() ? calloc(1, sizeof *c) : NULL;
    if (c) {
        c->host = eglCreateContext(host_display, host_config, share ? share->host : EGL_NO_CONTEXT, attributes);
        if (c->host == EGL_NO_CONTEXT) { fprintf(stderr, "[gles] eglCreateContext failed (0x%x)\n", eglGetError()); free(c); c = NULL; }
    }
    r[0] = (ios_va)(uintptr_t)c;
}
static void egl_create_window_surface(ios_reg *r)
{
    struct surface *s = calloc(1, sizeof *s);
    if (s) s->layer = r[2];
    r[0] = (ios_va)(uintptr_t)s;
}
static void egl_make_current(ios_reg *r)
{
    struct surface *s = (struct surface *)(uintptr_t)r[1];
    struct context *c = (struct context *)(uintptr_t)r[3];
    if (!c) {
        eglMakeCurrent(host_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        current_context = NULL;
        current_surface = NULL;
        default_fbo = 0;
        r[0] = 1;
        return;
    }
    if (!eglMakeCurrent(host_display, EGL_NO_SURFACE, EGL_NO_SURFACE, c->host)) {
        fprintf(stderr, "[gles] eglMakeCurrent failed (0x%x)\n", eglGetError());
        r[0] = 0;
        return;
    }
    current_context = c;
    current_surface = s;
    if (s) {
        surface_attach(s);
        default_fbo = s->fbo;
        if (!c->started) {                               /* a new context starts on the window's framebuffer */
            c->started = 1;
            glBindFramebuffer(GL_FRAMEBUFFER, default_fbo);
            glViewport(0, 0, s->width, s->height);
            glScissor(0, 0, s->width, s->height);
        }
    } else default_fbo = 0;
    r[0] = 1;
}
/* LUNARIA_SCREENSHOT_EVERY=n writes every n-th frame to LUNARIA_DUMP_DIR (default /tmp) as a PPM. */
static void dump_frame(const struct surface *s, int frame)
{
    static long every = -1;
    if (every < 0) { const char *e = getenv("LUNARIA_SCREENSHOT_EVERY"); every = e ? atol(e) : 0; }
    if (every <= 0 || frame % every) return;
    const char *dir = getenv("LUNARIA_DUMP_DIR");
    char path[1024];
    snprintf(path, sizeof path, "%s/ios_%06d.ppm", dir && *dir ? dir : "/tmp", frame);
    (void)ios_gles_snapshot_ppm(path, s->width, s->height, s->fbo);
}
static void egl_swap_buffers(ios_reg *r)
{
    static int frames;
    struct surface *s = (struct surface *)(uintptr_t)r[1];
    if (!s || !s->fbo) { r[0] = 0; return; }
    glFlush();
    dump_frame(s, frames);
    luna_comp_submit_framebuffer(s->width, s->height, 1, s->fbo, false);
    luna_touch_test_tick(++frames);                      /* LUNARIA_TOUCH_TEST, shared with Android */
    surface_attach(s);                                   /* the layer may have been resized */
    r[0] = 1;
}
static void egl_get_current_context(ios_reg *r) { r[0] = (ios_va)(uintptr_t)current_context; }
static void egl_get_current_surface(ios_reg *r) { r[0] = (ios_va)(uintptr_t)current_surface; }
static void egl_destroy_surface(ios_reg *r)
{
    struct surface *s = (struct surface *)(uintptr_t)r[1];
    if (s == current_surface) { current_surface = NULL; default_fbo = 0; }
    if (s && s->fbo && current_context) {
        glDeleteFramebuffers(1, &s->fbo);
        glDeleteRenderbuffers(1, &s->color);
        glDeleteRenderbuffers(1, &s->depth_stencil);
    }
    free(s);
    r[0] = 1;
}
static void egl_destroy_context(ios_reg *r)
{
    struct context *c = (struct context *)(uintptr_t)r[1];
    if (c == current_context) current_context = NULL;
    if (c) eglDestroyContext(host_display, c->host);
    free(c);
    r[0] = 1;
}
static void egl_true(ios_reg *r) { r[0] = 1; }
static void egl_no_error(ios_reg *r) { r[0] = EGL_SUCCESS; }
static void egl_get_proc_address(ios_reg *r)
{
    char symbol[130];
    ios_va address = 0;
    snprintf(symbol, sizeof symbol, "_%s", (const char *)ios_gp(r[0]));
    r[0] = ios_host_resolve(symbol, &address) ? address : 0;
}

/* ---- registration ---------------------------------------------------------------------------------------------- */

static const struct { const char *name; void (*fn)(ios_reg *); } egl_functions[] = {
    { "_eglGetPlatformDisplay", egl_display }, { "_eglGetPlatformDisplayEXT", egl_display }, { "_eglGetDisplay", egl_display },
    { "_eglGetCurrentDisplay", egl_display },
    { "_eglInitialize", egl_initialize }, { "_eglTerminate", egl_true }, { "_eglChooseConfig", egl_choose_config },
    { "_eglCreateContext", egl_create_context }, { "_eglDestroyContext", egl_destroy_context },
    { "_eglCreateWindowSurface", egl_create_window_surface }, { "_eglDestroySurface", egl_destroy_surface },
    { "_eglMakeCurrent", egl_make_current }, { "_eglSwapBuffers", egl_swap_buffers },
    { "_eglGetCurrentContext", egl_get_current_context }, { "_eglGetCurrentSurface", egl_get_current_surface },
    { "_eglSurfaceAttrib", egl_true }, { "_eglSwapInterval", egl_true }, { "_eglBindAPI", egl_true },
    { "_eglReleaseThread", egl_true }, { "_eglWaitClient", egl_true }, { "_eglWaitGL", egl_true },
    { "_eglGetError", egl_no_error }, { "_eglGetProcAddress", egl_get_proc_address },
};

/* Whether the host serves this import (with its leading underscore) in place of the guest's ANGLE. */
int ios_gles_owns(const char *symbol)
{
    if (!strncmp(symbol, "_egl", 4)) {
        for (unsigned i = 0; i < sizeof egl_functions / sizeof *egl_functions; i++)
            if (!strcmp(egl_functions[i].name, symbol)) return 1;
        return 0;
    }
    return !strncmp(symbol, "_gl", 3) && entry_named(symbol + 1) != NULL;
}

void ios_gles_init(void)
{
    size_t count = GL_ENTRY_COUNT + sizeof egl_functions / sizeof *egl_functions, n = 0;
    const char **names = malloc(count * sizeof *names);
    ios_host_fn_t *fns = malloc(count * sizeof *fns);
    if (!names || !fns) return;
    for (size_t i = 0; i < GL_ENTRY_COUNT; i++) {
        char *symbol = malloc(strlen(gl_entries[i].name) + 2);
        if (!symbol) return;
        sprintf(symbol, "_%s", gl_entries[i].name);
        names[n] = symbol;
        fns[n++] = gl_dispatch;
    }
    for (unsigned i = 0; i < sizeof egl_functions / sizeof *egl_functions; i++) {
        names[n] = egl_functions[i].name;
        fns[n++] = egl_functions[i].fn;
    }
    ios_host_add_functions(names, fns, n);
    free(names);
    free(fns);
}

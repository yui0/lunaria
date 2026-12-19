/*
 * Copyright © 2026 Yuichiro Nakada / Project Lunaria
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

/*
 * Wire format between the guest's Metal objects (ios_metal.c, built for arm64-apple-ios) and the host
 * renderer (ios_metal_gl.c). The guest address space is mapped at the same addresses in the host, so
 * the guest passes pointers to its own memory and the host reads them in place.
 *
 * Resource calls (create, upload, read) are made one at a time through the system call below. Draw
 * work is recorded by the guest's encoders into a stream of 64-bit words that the host executes when
 * the command buffer is committed.
 */
#ifndef IOS_METAL_H
#define IOS_METAL_H

#include <stdint.h>
#include <stddef.h>

/* MTLB function records reference wrapped LLVM bitcode in a separate section.
 * Parse once at library creation; a pipeline needs only each function's slice. */
struct ios_metal_air { uint64_t offset, size; };

/* BSD system call number of the host Metal entry: x0 = operation, x1 = argument block. */
#define IOS_METAL_SYSCALL 900

enum ios_metal_op {
    MTL_TEXTURE_CREATE = 1,  /* {id, type, format, width, height, depth, mipmaps, samples, array, usage} */
    MTL_TEXTURE_UPLOAD,      /* {id, level, slice, x, y, z, w, h, d, bytesPerRow, bytesPerImage, data} */
    MTL_TEXTURE_READ,        /* the same block; copies from the texture into data */
    MTL_SAMPLER_CREATE,      /* {id, struct ios_metal_sampler *} */
    MTL_LIBRARY_CREATE,      /* {id, source, length} */
    MTL_PIPELINE_CREATE,     /* {id, struct ios_metal_pipeline *}; 0 on success */
    MTL_DEPTHSTENCIL_CREATE, /* {id, struct ios_metal_depthstencil *} */
    MTL_SUBMIT,              /* {stream, words, drawable texture id or 0} */
    MTL_RELEASE              /* {kind, id} */
};

enum ios_metal_kind { MTL_KIND_TEXTURE = 1, MTL_KIND_SAMPLER, MTL_KIND_LIBRARY, MTL_KIND_PIPELINE, MTL_KIND_DEPTHSTENCIL };

struct ios_metal_sampler {
    uint32_t min_filter, mag_filter, mip_filter;
    uint32_t address_s, address_t, address_r;
    uint32_t max_anisotropy, compare;
    float lod_min, lod_max;
    uint32_t border;
};

struct ios_metal_attachment_blend {
    uint32_t format, blending;
    uint32_t rgb_op, alpha_op, src_rgb, src_alpha, dst_rgb, dst_alpha;
    uint32_t write_mask;
};

struct ios_metal_vertex_attribute { uint32_t format, offset, buffer; };
struct ios_metal_vertex_layout { uint32_t stride, step_function, step_rate; };

/* The function constants a function was specialised with: MTLDataType (Float 3, Int 29, UInt 33, Bool 53) and the value's bits. */
struct ios_metal_constant { uint32_t index, type; uint64_t value; };
#define IOS_METAL_CONSTANTS 24
struct ios_metal_constants { uint32_t count; struct ios_metal_constant item[IOS_METAL_CONSTANTS]; };

struct ios_metal_pipeline {
    uint64_t vertex_library, fragment_library;
    struct ios_metal_constants vertex_constants, fragment_constants;
    char vertex_name[64], fragment_name[64];
    struct ios_metal_air vertex_air, fragment_air;
    struct ios_metal_attachment_blend color[8];
    uint32_t depth_format, stencil_format, sample_count, rasterization;
    struct ios_metal_vertex_attribute attribute[31];
    struct ios_metal_vertex_layout layout[31];
};

struct ios_metal_stencil {
    uint32_t compare, fail, depth_fail, depth_pass, read_mask, write_mask;
};

struct ios_metal_depthstencil {
    uint32_t depth_compare, depth_write;
    struct ios_metal_stencil front, back;
    uint32_t stencil_enabled;
};

/* Command stream: each command is its opcode word followed by a fixed number of words. */
enum ios_metal_cmd {
    MC_PASS_BEGIN = 1, /* struct ios_metal_pass follows (pass_words words) */
    MC_PASS_END,
    MC_PIPELINE,       /* id */
    MC_DEPTHSTENCIL,   /* id */
    MC_BUFFER,         /* stage, index, contents, offset, length */
    MC_BYTES,          /* stage, index, length, then the bytes padded to words */
    MC_TEXTURE,        /* stage, index, id */
    MC_SAMPLER,        /* stage, index, id */
    MC_VIEWPORT,       /* originX, originY, width, height, znear, zfar (doubles) */
    MC_SCISSOR,        /* x, y, w, h */
    MC_CULL,           /* mode */
    MC_WINDING,        /* winding */
    MC_FILL,           /* mode */
    MC_DEPTH_BIAS,     /* bias, slope, clamp (doubles of floats) */
    MC_STENCIL_REF,    /* front, back */
    MC_BLEND_COLOR,    /* r, g, b, a (doubles) */
    MC_DRAW,           /* primitive, start, count, instances, base instance */
    MC_DRAW_INDEXED,   /* primitive, count, index type, contents, offset, instances, base vertex, base instance */
    MC_BLIT_TEXTURE,   /* src id, src level, src slice, sx, sy, sz, w, h, d, dst id, dst level, dst slice, dx, dy, dz */
    MC_BLIT_BUFFER_TO_TEXTURE, /* contents, offset, bytesPerRow, bytesPerImage, w, h, d, dst id, level, slice, dx, dy, dz */
    MC_BLIT_TEXTURE_TO_BUFFER, /* src id, level, slice, sx, sy, sz, w, h, d, contents, offset, bytesPerRow, bytesPerImage */
    MC_BLIT_GENERATE_MIPMAPS,  /* id */
    MC_BUFFER_OFFSET           /* stage, index, offset: the bound buffer is kept */
};

struct ios_metal_pass_color {
    uint64_t texture, level, slice, load, store, resolve;
    double clear[4];
};

struct ios_metal_pass {
    struct ios_metal_pass_color color[4];
    uint64_t depth_texture, depth_load, depth_store;
    double depth_clear;
    uint64_t stencil_texture, stencil_load, stencil_store, stencil_clear;
};
#define IOS_METAL_PASS_WORDS (sizeof(struct ios_metal_pass) / 8)

#ifdef IOS_PVRTC_DECODE
#include <GLES3/gl3.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>

/* PVRTC1 2/4 bits per pixel to RGB or RGBA. Each 8-byte block holds 32 bits of modulation
 * and two 16-bit colours A and B. A and B are low resolution images with one sample per block, centred
 * in it; a pixel bilinearly interpolates both from the four nearest blocks and then mixes them by its
 * modulation. Blocks are stored in Morton order, wrapping at the edges. */
/* Interleave low bits up to the shorter axis, then append the high bits
 * of the longer axis. X occupies odd bits, Y occupies even bits. */
static unsigned pvrtc_axis(unsigned value, unsigned limit, unsigned bit)
{
    unsigned offset = 0;
    for (unsigned mask = 1; mask < limit; mask <<= 1) {
        if (value & 1) offset |= bit;
        value >>= 1;
        bit <<= 2;
    }
    return offset | (value * limit * limit);
}

/* Decode endpoint colours once per word in their native 5:5:5:4 precision.
 * The bilinear interpolation takes place before expansion to eight bits. */
struct pvrtc_block {
    uint8_t endpoint[2][4], weight[32], mode;
};

static void pvrtc_endpoint(unsigned v, int second, uint8_t c[4])
{
    if (v & 0x8000) {
        c[0] = v >> 10 & 31; c[1] = v >> 5 & 31;
        c[2] = second ? v & 31 : (v & 30) | ((v >> 4) & 1);
        c[3] = 15;
    } else {
        unsigned r = v >> 8 & 15, g = v >> 4 & 15, b = v & 15;
        c[0] = r * 2 + (r >> 3); c[1] = g * 2 + (g >> 3);
        c[2] = second ? b * 2 + (b >> 3) : (b & 14) * 2 + (b >> 2);
        c[3] = (v >> 11) & 14;
    }
}

static void pvrtc_unpack(struct pvrtc_block *block, const uint8_t *src, unsigned width)
{
    static const uint8_t weights[] = {0,3,5,8}, punch[] = {0,4,12,8};
    uint32_t bits = (uint32_t)src[3]<<24 | src[2]<<16 | src[1]<<8 | src[0];
    pvrtc_endpoint(src[4] | src[5]<<8, 0, block->endpoint[0]);
    pvrtc_endpoint(src[6] | src[7]<<8, 1, block->endpoint[1]);
    block->mode = src[4] & 1;
    if (width == 4) {
        const uint8_t *table = block->mode ? punch : weights;
        for (unsigned i = 0; i < 16; i++, bits >>= 2) block->weight[i] = table[bits & 3];
    } else if (!block->mode) {
        for (unsigned i = 0; i < 32; i++, bits >>= 1) block->weight[i] = (bits & 1) * 8;
    } else {
        if (bits & 1) {
            block->mode = 2 + ((bits >> 20) & 1);
            bits = (bits & ~(1u<<20)) | ((bits >> 1) & (1u<<20));
        }
        bits = (bits & ~1u) | ((bits >> 1) & 1);
        for (unsigned y = 0; y < 4; y++)
            for (unsigned x = y & 1; x < 8; x += 2, bits >>= 2)
                block->weight[y*8+x] = weights[bits & 3];
    }
}

/* Both interpolation and 2bpp modulation use only the two block rows
 * bracketing this scanline. Even and odd rows alternate, also at the wrap. */
struct pvrtc_column {
    unsigned x_offset;
    struct pvrtc_block row[2];
    uint8_t vertical[2][4];
};

static unsigned pvrtc_sample(const struct pvrtc_column *columns, unsigned nx, unsigned x, unsigned y)
{
    const struct pvrtc_block *b = &columns[(x / 8) & (nx - 1)].row[(y / 4) & 1];
    return b->weight[(y & 3) * 8 + (x & 7)];
}

static unsigned pvrtc_weight(const struct pvrtc_column *columns, unsigned nx,
                             unsigned log_width, unsigned x, unsigned y)
{
    unsigned width = 1u << log_width;
    const struct pvrtc_block *b = &columns[x >> log_width].row[(y / 4) & 1];
    if (width == 4 || !b->mode || !((x ^ y) & 1))
        return b->weight[(y & 3) * width + (x & (width - 1))];

    unsigned h = 0, v = 0;
    if (b->mode != 3)
        h = pvrtc_sample(columns, nx, x - 1, y) + pvrtc_sample(columns, nx, x + 1, y);
    if (b->mode != 2)
        v = pvrtc_sample(columns, nx, x, y - 1) + pvrtc_sample(columns, nx, x, y + 1);
    return b->mode == 1 ? (h + v + 2) / 4 : (h + v + 1) / 2;
}

/* Expand RGB from five bits and alpha from four only after interpolation. */
static inline uint8_t pvrtc_component(const struct pvrtc_column *a, const struct pvrtc_column *b,
                                      unsigned width, unsigned fx, unsigned weight, unsigned c)
{
    unsigned shift = (width == 8) + (c != 3);
    unsigned bits = c == 3 ? 4 : 5;
    unsigned v[2];
    for (unsigned e = 0; e < 2; ++e) {
        unsigned n = (a->vertical[e][c] * (width - fx) + b->vertical[e][c] * fx) >> shift;
        v[e] = n + (n >> bits);
    }
    return (v[0] * (8 - weight) + v[1] * weight) / 8;
}

struct pvrtc_decoder {
    const uint8_t *data;
    struct pvrtc_column *columns;
    unsigned w, nx, ny, limit, loaded[2];
};

static bool pvrtc_init(struct pvrtc_decoder *d, const uint8_t *data, unsigned w, unsigned h, unsigned width)
{
    if (!data || !w || !h || (w & (w-1)) || (h & (h-1))) return false;
    d->data = data;
    d->w = w;
    d->nx = w / width < 2 ? 2 : w / width;
    d->ny = h / 4 < 2 ? 2 : h / 4;
    d->limit = d->nx < d->ny ? d->nx : d->ny;
    d->loaded[0] = d->loaded[1] = UINT32_MAX;
    d->columns = calloc(d->nx, sizeof *d->columns);
    if (!d->columns) return false;
    /* Morton order interleaves disjoint x and y bits. */
    for (unsigned x = 0; x < d->nx; ++x)
        d->columns[x].x_offset = pvrtc_axis(x, d->limit, 2);
    return true;
}

/* Keep the block width constant inside the pixel loop. */
static inline __attribute__((always_inline)) void
pvrtc_rows(struct pvrtc_decoder *d, unsigned width, unsigned channels, int opaque,
           uint8_t *out, unsigned first, unsigned end)
{
    struct pvrtc_column *columns = d->columns;
    unsigned nx = d->nx, ny = d->ny;
    unsigned log_width = width == 8 ? 3 : 2;
    for (unsigned y = first; y < end; ++y) {
        unsigned top = ((y - 2) / 4) & (ny - 1), fy = (y - 2) & 3;
        for (unsigned i = 0; i < 2; ++i) {
            unsigned row = (top + i) & (ny - 1), slot = row & 1;
            if (d->loaded[slot] == row) continue;
            unsigned y_offset = pvrtc_axis(row, d->limit, 1);
            for (unsigned x = 0; x < nx; ++x)
                pvrtc_unpack(&columns[x].row[slot], d->data + 8ull * (y_offset | columns[x].x_offset), width);
            d->loaded[slot] = row;
        }
        /* Interpolate vertically once for all pixels sharing a column.
         * The largest value is 31 * 4, so no rounding is needed here. */
        for (unsigned x = 0; x < nx; ++x) {
            struct pvrtc_column *col = &columns[x];
            const struct pvrtc_block *a = &col->row[top & 1], *b = &col->row[(top + 1) & 1];
            for (unsigned e = 0; e < 2; ++e)
                for (unsigned c = 0; c < 4; ++c)
                    col->vertical[e][c] = a->endpoint[e][c] * (4 - fy) + b->endpoint[e][c] * fy;
        }
        for (unsigned x = 0; x < d->w; ++x) {
            unsigned dx = x - width / 2, fx = dx & (width - 1);
            unsigned left = (dx >> log_width) & (nx - 1);
            const struct pvrtc_column *a = &columns[left], *b = &columns[(left + 1) & (nx - 1)];
            unsigned weight = pvrtc_weight(columns, nx, log_width, x, y);
            bool transparent = weight == 12;
            if (transparent) weight = 4;
            for (unsigned c = 0; c < 3; ++c)
                out[c] = pvrtc_component(a, b, width, fx, weight, c);
            if (channels == 4)
                out[3] = opaque ? 255 : transparent ? 0 : pvrtc_component(a, b, width, fx, weight, 3);
            out += channels;
        }
    }
}

static inline int ios_pvrtc_decode(const uint8_t *data, unsigned w, unsigned h, unsigned width, unsigned channels, int opaque, uint8_t *out)
{
    struct pvrtc_decoder d;
    if (!out || (width != 4 && width != 8) || (channels != 3 && channels != 4) ||
        !pvrtc_init(&d, data, w, h, width)) return 0;
    pvrtc_rows(&d, width, channels, opaque, out, 0, h);
    free(d.columns);
    return 1;
}

static inline size_t upload_rows(size_t pitch, size_t height)
{
    size_t rows = (256 * 1024) / pitch;
    if (!rows) return 1;
    if (height <= rows) return height;
    /* Balance the strips without increasing the number of GL calls. */
    size_t strips = 1 + (height - 1) / rows;
    return 1 + (height - 1) / strips;
}

/* Keep decoded block rows across strips, including the wrap at y=0. */
static inline bool pvrtc_upload(const uint8_t *data, unsigned w, unsigned h, unsigned width,
                                unsigned channels, bool opaque,
                                void (*send)(void *, unsigned, unsigned, const uint8_t *), void *ctx)
{
    struct pvrtc_decoder d;
    if ((channels != 3 && channels != 4) || (width != 4 && width != 8) ||
        w > SIZE_MAX / channels || !pvrtc_init(&d, data, w, h, width)) return false;
    size_t pitch = (size_t)w * channels;
    unsigned rows = upload_rows(pitch, h);
    uint8_t *pixels = malloc(rows * pitch);
    if (!pixels) { free(d.columns); return false; }
    for (unsigned y = 0; y < h; ) {
        unsigned count = h - y < rows ? h - y : rows;
        if (width == 4)
            pvrtc_rows(&d, 4, channels, opaque, pixels, y, y + count);
        else
            pvrtc_rows(&d, 8, channels, opaque, pixels, y, y + count);
        send(ctx, y, count, pixels);
        y += count;
    }
    free(pixels);
    free(d.columns);
    return true;
}

/* ES1 defines a new texture level, while Metal uploads into existing storage. */
struct pvrtc_level {
    GLenum target, format;
    GLint level;
    GLsizei w, h;
};

static inline void pvrtc_send_level(void *ctx, unsigned y, unsigned rows, const uint8_t *pixels)
{
    const struct pvrtc_level *t = ctx;
    bool whole = rows == (unsigned)t->h;
    if (!y)
        glTexImage2D(t->target, t->level, t->format, t->w, t->h, 0, t->format,
                     GL_UNSIGNED_BYTE, whole ? pixels : NULL);
    if (!whole)
        glTexSubImage2D(t->target, t->level, 0, y, t->w, rows, t->format, GL_UNSIGNED_BYTE, pixels);
}

static inline void pvrtc_tex_image(GLenum target, GLint level, unsigned w, unsigned h,
                                   unsigned width, bool opaque, const uint8_t *data)
{
    struct pvrtc_level t = {target, opaque ? GL_RGB : GL_RGBA, level, w, h};
    if (!data) {
        pvrtc_send_level(&t, 0, h, NULL);
        return;
    }
    GLint alignment;
    glGetIntegerv(GL_UNPACK_ALIGNMENT, &alignment);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    pvrtc_upload(data, w, h, width, opaque ? 3 : 4, opaque, pvrtc_send_level, &t);
    glPixelStorei(GL_UNPACK_ALIGNMENT, alignment);
}
#endif /* IOS_PVRTC_DECODE */

#endif

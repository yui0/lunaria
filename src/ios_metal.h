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

#endif

/*
 * Copyright © 2026 Yuichiro Nakada / Project Lunaria
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

/*
 * OpenGL ES 1.1 fixed-function pipeline on the host's ES 3 context.
 *
 * An iOS 2D/3D title may drive ES 1.1 (matrix stacks, client vertex arrays,
 * texture environment, alpha test). The host has no ES 1 context, so the
 * fixed-function state is kept here and each draw runs a generated shader:
 *   - matrices: modelview, projection and two texture matrices (LoadMatrixf,
 *     LoadIdentity, MatrixMode and the transform calls);
 *   - client arrays: position, colour, normal, two texture-coordinate sets;
 *     client memory is streamed into one buffer per draw, buffer-backed
 *     arrays are used in place;
 *   - texture environment: MODULATE, REPLACE, DECAL, ADD per unit;
 *   - alpha test, current colour, point size, enable bits that ES 2 lacks.
 * Everything ES 2 has too (textures, blending, depth, clears, viewports) is
 * left to the emulator's own GL service.
 */

#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <GLES3/gl3.h>
#include <GLES/gl.h>
#include <GLES/glext.h>
#include <EGL/egl.h>

#include "ios_host.h"
#define IOS_GL_HELPERS
#include "ios_metal.h"
#include "ios_objc.h"


#define GL_VERTEX_ARRAY 0x8074
#define GL_NORMAL_ARRAY 0x8075
#define GL_COLOR_ARRAY 0x8076
#define GL_TEXTURE_COORD_ARRAY 0x8078
#define GL_POINT_SIZE_ARRAY_OES 0x8B9C
#define GL_MODELVIEW 0x1700
#define GL_PROJECTION 0x1701
#define GL_TEXTURE 0x1702
#define GL_TEXTURE_2D_CAP 0x0DE1
#define GL_ALPHA_TEST 0x0BC0
#define GL_LIGHTING 0x0B50
#define GL_FOG 0x0B60
#define GL_TEXTURE_ENV 0x2300
#define GL_TEXTURE_ENV_COLOR 0x2201
#define GL_TEXTURE_ENV_MODE 0x2200
#define GL_MODULATE 0x2100
#define GL_DECAL 0x2101
#define GL_ADD 0x0104
#define GL_REPLACE_ENV 0x1E01
#define GL_GENERATE_MIPMAP_PARAM 0x8191

static inline float flt(uint32_t v) { float f; memcpy(&f, &v, 4); return f; }
static inline void *gp(uint32_t va) { return ios_gp(va); }

struct array {
    int enabled;
    int size, type, stride;
    uint32_t pointer;       /* guest pointer, or an offset into `buffer` */
    uint32_t buffer;        /* ARRAY_BUFFER binding when the pointer was set */
};

typedef void (GL_APIENTRYP draw_base_fn)(GLenum, GLsizei, GLenum, const void *, GLint);

struct fixed_program {
    uint32_t key;
    GLuint id;
    uint64_t matrix_version;
    GLint plane, mv, fogParams, fogColor, mvp, t0, t1, psize, env0, env1, aref, s1;
};

struct light {
    float ambient[4], diffuse[4], specular[4], position[4], direction[3];
    float exponent, cutoff, attenuation[3];
};
static struct {
    uint64_t matrix_version;
    float m[2][16][16];     /* Modelview and projection stacks. */
    float texture[3][16];    /* Units 0, 1 and scratch for higher units. */
    struct light lights[8];
    float scene_ambient[4], material[5][4], current_normal[3];
    int two_sided;
    unsigned clip_mask;
    float clip_plane[6][4];
    int fog, fog_mode;
    float fog_color[4], fog_density, fog_start, fog_end;
    int depth[2];
    int mode;               /* 0 modelview, 1 projection, 2 texture */
    int active_unit, client_unit;
    float env_color[8][4];
    int tex_enabled[8], env_mode[8];
    int alpha_test, alpha_func;
    float alpha_ref;
    float color[4];
    float current_coord[8][4];
    float point_size;
    struct array vertex, colour, normal, texcoord[8];
    unsigned enabled_arrays;
    int ready, trace, solid;
    GLuint vao, vbo, ibo;
    draw_base_fn draw_base;
    struct fixed_program program[64];
    int programs;
} S;

static const float identity[16] = { 1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1 };

/* All matrix writes except PopMatrix go through this accessor. Pushing
 * an identical matrix leaves the uniforms valid. */
static float *edit_matrix(void)
{
    ++S.matrix_version;
    if (S.mode == 2) return S.texture[S.active_unit < 2 ? S.active_unit : 2];
    return S.m[S.mode][S.depth[S.mode]];
}

static void init_state(void)
{
    if (S.ready) return;
    S.ready = 1;
    S.trace = getenv("LUNARIA_TRACE_GLES1") != NULL;
    const char *solid = getenv("LUNARIA_GLES1_SOLID");
    S.solid = solid ? atoi(solid) : 0;
    S.matrix_version = 1;
    for (int i = 0; i < 2; i++) {
        memcpy(S.m[i][0], identity, sizeof identity);
        memcpy(S.texture[i], identity, sizeof identity);
    }
    for (int i = 0; i < 8; i++) S.env_mode[i] = GL_MODULATE;
    for (unsigned i = 0; i < 8; i++) {
        struct light *l = &S.lights[i];
        l->ambient[3] = l->diffuse[3] = l->specular[3] = 1;
        l->position[2] = l->attenuation[0] = 1;
        l->direction[2] = -1;
        l->cutoff = 180;
    }
    for (unsigned c = 0; c < 3; c++)
        S.lights[0].diffuse[c] = S.lights[0].specular[c] = 1;
    S.two_sided = 0;
    S.current_normal[2] = 1;
    for (unsigned i = 0; i < 3; i++) {
        S.scene_ambient[i] = S.material[0][i] = 0.2f;
        S.material[1][i] = 0.8f;
    }
    S.scene_ambient[3] = 1;
    for (unsigned i = 0; i < 4; i++) S.material[i][3] = 1;
    S.fog_mode = GL_EXP;
    S.fog_density = S.fog_end = 1;
    S.alpha_func = GL_ALWAYS;
    S.color[0] = S.color[1] = S.color[2] = S.color[3] = 1.0f;
    S.point_size = 1.0f;
    S.vertex.size = 4; S.vertex.type = GL_FLOAT;
    S.colour.size = 4; S.colour.type = GL_FLOAT;
    for (int i = 0; i < 8; i++) { S.current_coord[i][3] = 1.0f; S.texcoord[i].size = 4; S.texcoord[i].type = GL_FLOAT; }
    GLint major = 0, minor = 0;
    glGetIntegerv(GL_MAJOR_VERSION, &major);
    glGetIntegerv(GL_MINOR_VERSION, &minor);
    if (major > 3 || (major == 3 && minor >= 2))
        S.draw_base = (draw_base_fn)eglGetProcAddress("glDrawElementsBaseVertex");
    glGenVertexArrays(1, &S.vao);
    glGenBuffers(1, &S.vbo);
    glGenBuffers(1, &S.ibo);
}

static void mul4(float *out, const float *a, const float *b)   /* column-major a*b */
{
    float t[16];
    for (int c = 0; c < 4; c++)
        for (int r = 0; r < 4; r++)
            t[c * 4 + r] = a[r] * b[c * 4] + a[4 + r] * b[c * 4 + 1] + a[8 + r] * b[c * 4 + 2] + a[12 + r] * b[c * 4 + 3];
    memcpy(out, t, sizeof t);
}

/* ---- matrix calls ------------------------------------------------------------------------ */

static void f_MatrixMode(ios_reg *r)
{
    init_state();
    S.mode = r[0] == GL_PROJECTION ? 1 : r[0] == GL_TEXTURE ? 2 : 0;
}
static void f_LoadIdentity(ios_reg *r) { (void)r; init_state(); memcpy(edit_matrix(), identity, sizeof identity); }
static void f_LoadMatrixf(ios_reg *r) { init_state(); memcpy(edit_matrix(), gp(r[0]), 64); }
static void f_MultMatrixf(ios_reg *r) { init_state(); float *m = edit_matrix(); mul4(m, m, gp(r[0])); }
static void f_PushMatrix(ios_reg *r)
{
    (void)r;
    init_state();
    if (S.mode == 2 || S.depth[S.mode] >= 15) return;
    memcpy(S.m[S.mode][S.depth[S.mode] + 1], S.m[S.mode][S.depth[S.mode]], 64);
    S.depth[S.mode]++;
}
static void f_PopMatrix(ios_reg *r)
{
    (void)r;
    init_state();
    if (S.mode == 2 || !S.depth[S.mode]) return;
    --S.depth[S.mode];
    ++S.matrix_version;
}
static void f_Translatef(ios_reg *r)
{
    init_state();
    float *m = edit_matrix();
    const float x = flt(r[0]), y = flt(r[1]), z = flt(r[2]);
    for (int i = 0; i < 4; ++i)
        m[12+i] += m[i]*x + m[4+i]*y + m[8+i]*z;
}
static void f_Scalef(ios_reg *r)
{
    init_state();
    float *m = edit_matrix();
    for (int c = 0; c < 3; ++c) {
        float scale = flt(r[c]);
        for (int i = 0; i < 4; ++i) m[4*c+i] *= scale;
    }
}
static void f_Rotatef(ios_reg *r)
{
    init_state();
    float a = flt(r[0]) * (float)M_PI / 180.0f, x = flt(r[1]), y = flt(r[2]), z = flt(r[3]);
    float n = sqrtf(x * x + y * y + z * z);
    if (n == 0) return;
    x /= n; y /= n; z /= n;
    float c = cosf(a), s = sinf(a), k = 1 - c, t[16] = { 0 };
    t[0] = x * x * k + c;     t[1] = y * x * k + z * s; t[2] = z * x * k - y * s;
    t[4] = x * y * k - z * s; t[5] = y * y * k + c;     t[6] = z * y * k + x * s;
    t[8] = x * z * k + y * s; t[9] = y * z * k - x * s; t[10] = z * z * k + c;
    t[15] = 1;
    float *m = edit_matrix();
    mul4(m, m, t);
}
static void f_Orthof(ios_reg *r)         /* (l, r, b, t) then n, f on the stack */
{
    init_state();
    float l = flt(r[0]), rr = flt(r[1]), b = flt(r[2]), t = flt(r[3]);
    float n = flt(ios_rd32(r[13])), f = flt(ios_rd32(r[13] + 4));
    float o[16] = { 0 };
    o[0] = 2 / (rr - l); o[5] = 2 / (t - b); o[10] = -2 / (f - n);
    o[12] = -(rr + l) / (rr - l); o[13] = -(t + b) / (t - b); o[14] = -(f + n) / (f - n); o[15] = 1;
    float *m = edit_matrix();
    mul4(m, m, o);
}
static void f_Frustumf(ios_reg *r)
{
    init_state();
    float l = flt(r[0]), rr = flt(r[1]), b = flt(r[2]), t = flt(r[3]);
    float n = flt(ios_rd32(r[13])), f = flt(ios_rd32(r[13] + 4));
    float o[16] = { 0 };
    o[0] = 2 * n / (rr - l); o[5] = 2 * n / (t - b);
    o[8] = (rr + l) / (rr - l); o[9] = (t + b) / (t - b); o[10] = -(f + n) / (f - n); o[11] = -1;
    o[14] = -2 * f * n / (f - n);
    float *m = edit_matrix();
    mul4(m, m, o);
}

/* ---- client state ---------------------------------------------------------------------------- */

static struct array *array_for(uint32_t cap)
{
    switch (cap) {
    case GL_VERTEX_ARRAY: return &S.vertex;
    case GL_COLOR_ARRAY: return &S.colour;
    case GL_NORMAL_ARRAY: return &S.normal;
    case GL_TEXTURE_COORD_ARRAY: return &S.texcoord[S.client_unit];
    default: return NULL;
    }
}
static void f_EnableClientState(ios_reg *r) { init_state(); struct array *a = array_for(r[0]); if (a) a->enabled = 1; }
static void f_DisableClientState(ios_reg *r) { init_state(); struct array *a = array_for(r[0]); if (a) a->enabled = 0; }
static void f_ClientActiveTexture(ios_reg *r) { init_state(); S.client_unit = (int)((r[0] - 0x84c0) & 7); }

static void set_pointer(struct array *a, uint32_t size, uint32_t type, uint32_t stride, uint32_t ptr)
{
    GLint buffer = 0;
    glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &buffer);
    a->size = (int)size; a->type = (int)type; a->stride = (int)stride; a->pointer = ptr; a->buffer = (uint32_t)buffer;
}
static void f_VertexPointer(ios_reg *r) { init_state(); set_pointer(&S.vertex, r[0], r[1], r[2], r[3]); }
static void f_ColorPointer(ios_reg *r) { init_state(); set_pointer(&S.colour, r[0], r[1], r[2], r[3]); }
static void f_NormalPointer(ios_reg *r) { init_state(); set_pointer(&S.normal, 3, r[0], r[1], r[2]); }
static void f_MultiTexCoord4f(ios_reg *r)
{
    unsigned unit = r[0] - GL_TEXTURE0;
    init_state();
    if (unit >= 8) return;
    float *coord = S.current_coord[unit];
    coord[0] = flt(r[1]);
    coord[1] = flt(r[2]);
    coord[2] = flt(r[3]);
    coord[3] = flt(ios_rd32(r[13]));
}
static void f_TexCoordPointer(ios_reg *r) { init_state(); set_pointer(&S.texcoord[S.client_unit], r[0], r[1], r[2], r[3]); }

static void f_Color4f(ios_reg *r) { init_state(); for (int i = 0; i < 4; i++) S.color[i] = flt(r[i]); }
static void f_Color4ub(ios_reg *r) { init_state(); for (int i = 0; i < 4; i++) S.color[i] = (r[i] & 255) / 255.0f; }
static void f_Color4x(ios_reg *r) { init_state(); for (int i = 0; i < 4; i++) S.color[i] = (int32_t)r[i] / 65536.0f; }
static void f_PointSize(ios_reg *r) { init_state(); S.point_size = flt(r[0]); }
static void f_AlphaFunc(ios_reg *r) { init_state(); S.alpha_func = (int)r[0]; S.alpha_ref = flt(r[1]); }
static void f_TexEnv(ios_reg *r)         /* (target, pname, param): f -> float bits in r[2], i -> int */
{
    init_state();
    if (r[0] == GL_TEXTURE_ENV && r[1] == GL_TEXTURE_ENV_MODE) {
        uint32_t v = r[2];
        if (v > 0xffff) v = (uint32_t)flt(v);     /* the float variant passes the enum as a float */
        S.env_mode[S.active_unit] = (int)v;
    }
}
static void f_TexEnvf(ios_reg *r)
{
    init_state();
    if (r[0] == GL_TEXTURE_ENV && r[1] == GL_TEXTURE_ENV_MODE) S.env_mode[S.active_unit] = (int)flt(r[2]);
}
static void f_TexEnvfv(ios_reg *r)
{
    init_state();
    if (r[0] != GL_TEXTURE_ENV) return;
    if (r[1] == GL_TEXTURE_ENV_COLOR) {
        for (unsigned i = 0; i < 4; i++) {
            float value = flt(ios_rd32(r[2] + 4 * i));
            S.env_color[S.active_unit][i] = fminf(1, fmaxf(0, value));
        }
    } else if (r[1] == GL_TEXTURE_ENV_MODE) {
        S.env_mode[S.active_unit] = (int)flt(ios_rd32(r[2]));
    }
}
static void light_parameter(ios_reg *r, int vector, int fixed, int query)
{
    unsigned unit = r[0] - GL_LIGHT0;
    init_state();
    if (unit >= 8) return;
    struct light *l = &S.lights[unit];
    float *field;
    unsigned count = 1;
    switch (r[1]) {
    case GL_AMBIENT: field = l->ambient; count = 4; break;
    case GL_DIFFUSE: field = l->diffuse; count = 4; break;
    case GL_SPECULAR: field = l->specular; count = 4; break;
    case GL_POSITION: field = l->position; count = 4; break;
    case GL_SPOT_DIRECTION: field = l->direction; count = 3; break;
    case GL_SPOT_EXPONENT: field = &l->exponent; break;
    case GL_SPOT_CUTOFF: field = &l->cutoff; break;
    case GL_CONSTANT_ATTENUATION: case GL_LINEAR_ATTENUATION: case GL_QUADRATIC_ATTENUATION:
        field = &l->attenuation[r[1] - GL_CONSTANT_ATTENUATION]; break;
    default: return;
    }
    if (!vector && count > 1) return;
    float values[4];
    for (unsigned i = 0; i < count; i++) {
        if (query) {
            uint32_t bits;
            if (fixed) bits = (uint32_t)(int32_t)lrintf(field[i] * 65536.0f);
            else memcpy(&bits, field + i, 4);
            ios_wr32(r[2] + 4 * i, bits);
        } else {
            uint32_t bits = vector ? ios_rd32(r[2] + 4 * i) : r[2];
            values[i] = fixed ? (int32_t)bits / 65536.0f : flt(bits);
        }
    }
    if (query) return;
    const float *m = S.m[0][S.depth[0]];
    if (r[1] == GL_POSITION) {
        for (unsigned i = 0; i < 4; i++)
            field[i] = m[i]*values[0] + m[4+i]*values[1] + m[8+i]*values[2] + m[12+i]*values[3];
    } else if (r[1] == GL_SPOT_DIRECTION) {
        /* Transform the direction by the inverse transpose of the linear part. */
        float cofactor[9];
        for (unsigned i = 0; i < 3; i++)
            for (unsigned j = 0; j < 3; j++) {
                unsigned a = (i+1)%3, b = (i+2)%3, c = (j+1)%3, d = (j+2)%3;
                cofactor[3*j+i] = m[4*c+a]*m[4*d+b] - m[4*d+a]*m[4*c+b];
            }
        float det = m[0]*cofactor[0] + m[1]*cofactor[1] + m[2]*cofactor[2];
        if (det != 0) for (unsigned i = 0; i < 3; i++)
            field[i] = (cofactor[i]*values[0] + cofactor[3+i]*values[1] + cofactor[6+i]*values[2]) / det;
    } else memcpy(field, values, count * sizeof(float));
}
static void f_Lightf(ios_reg *r) { light_parameter(r, 0, 0, 0); }
static void f_Lightfv(ios_reg *r) { light_parameter(r, 1, 0, 0); }
static void f_Lightx(ios_reg *r) { light_parameter(r, 0, 1, 0); }
static void f_Lightxv(ios_reg *r) { light_parameter(r, 1, 1, 0); }
static void f_GetLightfv(ios_reg *r) { light_parameter(r, 1, 0, 1); }
static void f_GetLightxv(ios_reg *r) { light_parameter(r, 1, 1, 1); }
static void lighting_model(ios_reg *r, int vector, int fixed)
{
    init_state();
    if (r[0] == GL_LIGHT_MODEL_TWO_SIDE) {
        uint32_t bits = vector ? ios_rd32(r[1]) : r[1];
        S.two_sided = fixed ? bits != 0 : flt(bits) != 0.0f;
    } else if (r[0] == GL_LIGHT_MODEL_AMBIENT && vector) {
        for (unsigned i = 0; i < 4; i++) {
            uint32_t bits = ios_rd32(r[1] + 4*i);
            S.scene_ambient[i] = fixed ? (int32_t)bits / 65536.0f : flt(bits);
        }
    }
}
static void material(ios_reg *r, int vector, int fixed, int query)
{
    init_state();
    if (r[0] != (query ? GL_FRONT : GL_FRONT_AND_BACK)) return;
    unsigned index, count = 4;
    switch (r[1]) {
    case GL_AMBIENT: case GL_AMBIENT_AND_DIFFUSE: index = 0; break;
    case GL_DIFFUSE: index = 1; break;
    case GL_SPECULAR: index = 2; break;
    case GL_EMISSION: index = 3; break;
    case GL_SHININESS: index = 4; count = 1; break;
    default: return;
    }
    if (!vector && count != 1) return;
    for (unsigned i = 0; i < count; i++) {
        float *field = &S.material[index][i];
        if (query) {
            uint32_t bits;
            if (fixed) bits = (uint32_t)(int32_t)lrintf(*field * 65536.0f);
            else memcpy(&bits, field, 4);
            ios_wr32(r[2] + 4*i, bits);
        } else {
            uint32_t bits = vector ? ios_rd32(r[2] + 4*i) : r[2];
            float value = fixed ? (int32_t)bits / 65536.0f : flt(bits);
            if (index == 4 && (value < 0 || value > 128)) return;
            *field = value;
            if (r[1] == GL_AMBIENT_AND_DIFFUSE) S.material[1][i] = value;
        }
    }
}
static void f_Normal3f(ios_reg *r) { init_state(); for (unsigned i=0; i<3; i++) S.current_normal[i]=flt(r[i]); }
static void f_Normal3x(ios_reg *r) { init_state(); for (unsigned i=0; i<3; i++) S.current_normal[i]=(int32_t)r[i]/65536.0f; }
static void f_GetMaterialxv(ios_reg *r) { material(r, 1, 1, 1); }
static void f_GetMaterialfv(ios_reg *r) { material(r, 1, 0, 1); }
static void f_Materialxv(ios_reg *r) { material(r, 1, 1, 0); }
static void f_Materialx(ios_reg *r) { material(r, 0, 1, 0); }
static void f_Materialfv(ios_reg *r) { material(r, 1, 0, 0); }
static void f_Materialf(ios_reg *r) { material(r, 0, 0, 0); }
static void f_LightModelxv(ios_reg *r) { lighting_model(r, 1, 1); }
static void f_LightModelx(ios_reg *r) { lighting_model(r, 0, 1); }
static void f_LightModelfv(ios_reg *r) { lighting_model(r, 1, 0); }
static void f_LightModelf(ios_reg *r) { lighting_model(r, 0, 0); }
static void clip_plane(ios_reg *r, int fixed, int query)
{
    init_state();
    unsigned plane = r[0] - GL_CLIP_PLANE0;
    if (plane >= 6) return;
    float *equation = S.clip_plane[plane];
    if (query) {
        for (unsigned i = 0; i < 4; i++) {
            uint32_t bits;
            if (fixed) bits = (uint32_t)(int32_t)lrintf(equation[i] * 65536.0f);
            else memcpy(&bits, equation + i, 4);
            ios_wr32(r[1] + 4*i, bits);
        }
        return;
    }
    /* Solve transpose(modelview) * eyePlane = objectPlane at specification time. */
    float rows[4][5];
    const float *m = S.m[0][S.depth[0]];
    for (unsigned i = 0; i < 4; i++) {
        memcpy(rows[i], m + 4*i, 4*sizeof(float));
        uint32_t bits = ios_rd32(r[1] + 4*i);
        rows[i][4] = fixed ? (int32_t)bits / 65536.0f : flt(bits);
    }
    for (unsigned col = 0; col < 4; col++) {
        unsigned pivot = col;
        for (unsigned i = col+1; i < 4; i++)
            if (fabsf(rows[i][col]) > fabsf(rows[pivot][col])) pivot = i;
        float divisor = rows[pivot][col];
        if (!divisor) return;
        for (unsigned j = col; j < 5; j++) {
            float v = rows[pivot][j];
            rows[pivot][j] = rows[col][j];
            rows[col][j] = v / divisor;
        }
        for (unsigned i = 0; i < 4; i++) {
            if (i == col) continue;
            float factor = rows[i][col];
            for (unsigned j = col; j < 5; j++) rows[i][j] -= factor * rows[col][j];
        }
    }
    for (unsigned i = 0; i < 4; i++) equation[i] = rows[i][4];
}
static void f_ClipPlanef(ios_reg *r) { clip_plane(r, 0, 0); }
static void f_ClipPlanex(ios_reg *r) { clip_plane(r, 1, 0); }
static void f_GetClipPlanef(ios_reg *r) { clip_plane(r, 0, 1); }
static void f_GetClipPlanex(ios_reg *r) { clip_plane(r, 1, 1); }
static void fog_parameter(ios_reg *r, int vector, int fixed)
{
    init_state();
    unsigned count = r[0] == GL_FOG_COLOR ? 4 : 1;
    if (count > 1 && !vector) return;
    float value[4];
    for (unsigned i = 0; i < count; i++) {
        uint32_t bits = vector ? ios_rd32(r[1] + 4*i) : r[1];
        value[i] = fixed ? (int32_t)bits / (r[0] == GL_FOG_MODE ? 1.0f : 65536.0f) : flt(bits);
    }
    switch (r[0]) {
    case GL_FOG_MODE: S.fog_mode = (int)value[0]; break;
    case GL_FOG_DENSITY: if (value[0] >= 0) S.fog_density = value[0]; break;
    case GL_FOG_START: S.fog_start = value[0]; break;
    case GL_FOG_END: S.fog_end = value[0]; break;
    case GL_FOG_COLOR:
        for (unsigned i = 0; i < 4; i++) S.fog_color[i] = fminf(1, fmaxf(0, value[i]));
        break;
    }
}
static void f_Fogf(ios_reg *r) { fog_parameter(r, 0, 0); }
static void f_Fogfv(ios_reg *r) { fog_parameter(r, 1, 0); }
static void f_Fogx(ios_reg *r) { fog_parameter(r, 0, 1); }
static void f_Fogxv(ios_reg *r) { fog_parameter(r, 1, 1); }
static void f_ActiveTexture(ios_reg *r)
{
    init_state();
    S.active_unit = (int)((r[0] - 0x84c0) & 7);
    glActiveTexture(r[0]);
    ios_host_jump(ios_host_native_stub("glActiveTexture"));
}

static void f_Enable_common(ios_reg *r, int on)
{
    init_state();
    unsigned plane = r[0] - GL_CLIP_PLANE0;
    if (plane < 6) {
        if (on) S.clip_mask |= 1u << plane;
        else S.clip_mask &= ~(1u << plane);
        return;
    }
    switch (r[0]) {
    case GL_TEXTURE_2D_CAP: S.tex_enabled[S.active_unit] = on; return;
    case GL_ALPHA_TEST: S.alpha_test = on; return;
    case GL_FOG: S.fog = on; return;
    case GL_LIGHTING: case 0x4000: case 0x4001: case 0x0BA1: case 0x0B57: return;
    default: break;
    }
    ios_host_jump(ios_host_native_stub(on ? "glEnable" : "glDisable"));
}
static void f_Enable(ios_reg *r) { f_Enable_common(r, 1); }
static void f_Disable(ios_reg *r) { f_Enable_common(r, 0); }
static void f_Hint(ios_reg *r)
{
    if (r[0] == 0x0C50 /* PERSPECTIVE_CORRECTION_HINT */ || r[0] == 0x0C52 || r[0] == 0x0C53 || r[0] == 0x0C54 ||
        r[0] == 0x8192 /* GENERATE_MIPMAP_HINT: ES 1 only */) return;
    ios_host_jump(ios_host_native_stub("glHint"));
}
/* GL_GENERATE_MIPMAP is a texture parameter in ES 1: the levels are built whenever level 0 is specified.
 * ES 2 has only glGenerateMipmap, so remember the flag per texture and build after each upload. */
#define MAX_TEX 16384
static uint8_t auto_mipmap[MAX_TEX / 8];
static uint32_t bound_tex[8];
static int auto_mipmap_on(uint32_t id) { return id < MAX_TEX && (auto_mipmap[id >> 3] >> (id & 7) & 1); }
static void f_BindTexture(ios_reg *r)
{
    init_state();
    if (r[0] == GL_TEXTURE_2D) bound_tex[S.active_unit] = r[1];
    ios_host_jump(ios_host_native_stub("glBindTexture"));
}
static void set_auto_mipmap(uint32_t value)
{
    uint32_t id = bound_tex[S.active_unit];
    if (id >= MAX_TEX) return;
    if (value) auto_mipmap[id >> 3] |= (uint8_t)(1u << (id & 7)); else auto_mipmap[id >> 3] &= (uint8_t)~(1u << (id & 7));
}
static void f_TexParameter(ios_reg *r)
{
    if (r[1] == GL_GENERATE_MIPMAP_PARAM) { init_state(); set_auto_mipmap(r[2]); return; }
    ios_host_jump(ios_host_native_stub("glTexParameteri"));
}
static void f_TexParameterf(ios_reg *r)
{
    if (r[1] == GL_GENERATE_MIPMAP_PARAM) { init_state(); set_auto_mipmap(flt(r[2]) != 0); return; }
    ios_host_jump(ios_host_native_stub("glTexParameterf"));
}
/* Uploads go straight to the emulator's service. A texture with the ES 1 GENERATE_MIPMAP flag gets its levels built
 * by glGenerateMipmap on the next draw that samples it (the flag is rare: the nested-call alternative cost
 * correctness for every upload). */
static uint8_t mipmap_pending[MAX_TEX / 8];
static void upload(ios_reg *r, const char *symbol)
{
    init_state();
    uint32_t id = bound_tex[S.active_unit];
    if (r[0] == GL_TEXTURE_2D && r[1] == 0 && auto_mipmap_on(id))
        mipmap_pending[id >> 3] |= (uint8_t)(1u << (id & 7));
    ios_host_jump(ios_host_native_stub(symbol));
}
static void f_TexImage2D(ios_reg *r) { upload(r, "glTexImage2D"); }
static void f_TexSubImage2D(ios_reg *r) { upload(r, "glTexSubImage2D"); }
static void f_CompressedTexImage2D(ios_reg *r) { upload(r, "glCompressedTexImage2D"); }

/* ---- shader generation -------------------------------------------------------------------------- */

static const char *vs_src =
    "#version 100\n"
    "attribute vec4 a_pos; attribute vec4 a_col; attribute vec4 a_uv0; attribute vec4 a_uv1;\n"
    "uniform mat4 u_mv; uniform mat4 u_mvp; uniform mat4 u_t0; uniform mat4 u_t1; uniform float u_psize;\n"
    "varying lowp vec4 v_col; varying mediump vec3 v_uv0; varying mediump vec3 v_uv1;\n"
    "#if CLIP\nvarying highp vec4 v_eye;\n#endif\n"
    "#if FOG\nvarying mediump float v_depth;\n#endif\n"
    "void main() {\n"
    "#if CLIP\n v_eye = u_mv * a_pos;\n#endif\n"
    "#if FOG\n v_depth = abs((u_mv * a_pos).z);\n#endif\n"
    "  gl_Position = u_mvp * a_pos;\n"
    "  v_col = a_col;\n"
    "  v_uv0 = (u_t0 * a_uv0).xyw;\n"
    "  v_uv1 = (u_t1 * a_uv1).xyw;\n"
    "  gl_PointSize = u_psize;\n"
    "}\n";

static const char *fs_src =
    "#version 100\n"
    "precision mediump float;\n"
    "varying lowp vec4 v_col; varying mediump vec3 v_uv0; varying mediump vec3 v_uv1;\n"
    "#if CLIP\nuniform highp vec4 u_plane[6];\n#endif\n"
    "uniform vec3 u_fogParams; uniform vec4 u_fogColor;\n"
    "uniform lowp vec4 u_env0, u_env1; uniform sampler2D u_s0; uniform sampler2D u_s1; uniform float u_aref;\n"
    "#if CLIP\nvarying highp vec4 v_eye;\n#endif\n"
    "#if FOG\nvarying mediump float v_depth;\n#endif\n"
    "void main() {\n"
    "#if CLIP\n for(int i=0;i<6;i++) if(dot(u_plane[i],v_eye)<0.0) discard;\n#endif\n"
    "  vec4 c = v_col;\n"
    "#if TEX0 == 1\n  { vec4 t = texture2DProj(u_s0, v_uv0);\n"
    "#if ENV0 == 1\n    c = t;\n#elif ENV0 == 2\n    c = vec4(mix(c.rgb, t.rgb, t.a), c.a);\n#elif ENV0 == 4\n    c = vec4(mix(c.rgb, u_env0.rgb, t.rgb), c.a * t.a);\n#elif ENV0 == 3\n    c = vec4(c.rgb + t.rgb, c.a * t.a);\n#else\n    c *= t;\n#endif\n  }\n#endif\n"
    "#if TEX1 == 1\n  { vec4 t = texture2DProj(u_s1, v_uv1);\n"
    "#if ENV1 == 1\n    c = t;\n#elif ENV1 == 4\n    c = vec4(mix(c.rgb, u_env1.rgb, t.rgb), c.a * t.a);\n#elif ENV1 == 3\n    c = vec4(c.rgb + t.rgb, c.a * t.a);\n#else\n    c *= t;\n#endif\n  }\n#endif\n"
    "#if ALPHA == 1\n  discard;\n#elif ALPHA == 2\n  if (!(c.a < u_aref)) discard;\n#elif ALPHA == 3\n  if (!(c.a == u_aref)) discard;\n"
    "#elif ALPHA == 4\n  if (!(c.a <= u_aref)) discard;\n#elif ALPHA == 5\n  if (!(c.a > u_aref)) discard;\n"
    "#elif ALPHA == 6\n  if (!(c.a != u_aref)) discard;\n#elif ALPHA == 7\n  if (!(c.a >= u_aref)) discard;\n#endif\n"
    "#if FOG == 1\n float fog = (u_fogParams.z-v_depth)/(u_fogParams.z-u_fogParams.y);\n#elif FOG == 2\n float fog = exp(-u_fogParams.x*v_depth);\n#elif FOG == 3\n float z = u_fogParams.x*v_depth; float fog = exp(-z*z);\n#endif\n#if FOG\n c.rgb = mix(u_fogColor.rgb,c.rgb,clamp(fog,0.0,1.0));\n#endif\n"
    "#if SOLID == 1\n  c = vec4(1.0, 0.0, 1.0, 1.0);\n#elif SOLID == 2\n  c = vec4(v_col.rgb, 1.0);\n#elif SOLID == 3\n  c = vec4(texture2DProj(u_s0, v_uv0).rgb, 1.0);\n#elif SOLID == 4\n  c = vec4(v_uv0.xy, 0.0, 1.0);\n#endif\n  gl_FragColor = c;\n"
    "}\n";

static int env_code(int mode)
{
    return mode == GL_REPLACE_ENV ? 1 : mode == GL_DECAL ? 2 : mode == GL_ADD ? 3 : mode == GL_BLEND ? 4 : 0;
}
static int alpha_code(void)
{
    if (!S.alpha_test) return 0;
    return S.alpha_func == GL_NEVER ? 1 : S.alpha_func == GL_LESS ? 2 : S.alpha_func == GL_EQUAL ? 3 :
           S.alpha_func == GL_LEQUAL ? 4 : S.alpha_func == GL_GREATER ? 5 : S.alpha_func == GL_NOTEQUAL ? 6 :
           S.alpha_func == GL_GEQUAL ? 7 : 0;
}

static GLuint compile(GLenum type, const char *defines, const char *src)
{
    const char *head = strstr(src, "\n") + 1;               /* keep "#version" first */
    char version[32];
    snprintf(version, sizeof version, "%.*s\n", (int)(head - src - 1), src);
    const char *parts[3] = { version, defines, head };
    GLuint s = glCreateShader(type);
    glShaderSource(s, 3, parts, NULL);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512];
        glGetShaderInfoLog(s, sizeof log, NULL, log);
        fprintf(stderr, "[gles1] shader error: %s\n", log);
    }
    return s;
}

static struct fixed_program *program_for(uint32_t key)
{
    for (int i = 0; i < S.programs; i++)
        if (S.program[i].key == key) return &S.program[i];
    if (S.programs == 64) return NULL;
    char def[256];
    snprintf(def, sizeof def, "#define SOLID %d\n#define TEX0 %u\n#define TEX1 %u\n#define ENV0 %u\n#define ENV1 %u\n#define ALPHA %u\n#define FOG %u\n#define CLIP %u\n",
             S.solid, (key >> 1) & 1, (key >> 2) & 1, (key >> 3) & 7, (key >> 6) & 7, (key >> 9) & 7, (key >> 12) & 3, (key >> 14) & 1);
    GLuint p = glCreateProgram();
    GLuint vs = compile(GL_VERTEX_SHADER, def, vs_src), fs = compile(GL_FRAGMENT_SHADER, def, fs_src);
    glAttachShader(p, vs);
    glAttachShader(p, fs);
    glBindAttribLocation(p, 0, "a_pos");
    glBindAttribLocation(p, 1, "a_col");
    glBindAttribLocation(p, 2, "a_uv0");
    glBindAttribLocation(p, 3, "a_uv1");
    glLinkProgram(p);
    GLint ok = 0;
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) fprintf(stderr, "[gles1] program link failed (key %#x)\n", key);
    glDetachShader(p, vs);
    glDetachShader(p, fs);
    glDeleteShader(vs);
    glDeleteShader(fs);
    if (!ok) {
        glDeleteProgram(p);
        return NULL;
    }
    /* Locations stay valid until relink. Each shader variant is linked once. */
    struct fixed_program *program = &S.program[S.programs++];
    *program = (struct fixed_program){
        .key = key, .id = p,
#define UNIFORM(name) .name = glGetUniformLocation(p, "u_" #name)
        UNIFORM(plane), UNIFORM(mv), UNIFORM(fogParams), UNIFORM(fogColor),
        UNIFORM(mvp), UNIFORM(t0), UNIFORM(t1), UNIFORM(psize),
        UNIFORM(env0), UNIFORM(env1), UNIFORM(aref), UNIFORM(s1)
#undef UNIFORM
    };
    return program;
}

/* ---- drawing -------------------------------------------------------------------------------------- */

static unsigned type_size(int type)
{
    return type == GL_FLOAT || type == GL_FIXED || type == GL_UNSIGNED_INT ? 4 : type == GL_SHORT || type == GL_UNSIGNED_SHORT ? 2 : 1;
}

/* Interleaved attributes overlap in guest memory. Upload their union once,
 * keeping independent arrays in aligned regions of the same streaming VBO. */
struct vertex_range {
    size_t begin, end, offset;
    unsigned attributes, alignment;
};

/* Ranges arrive in address order. Combine overlaps, then replace each
 * client pointer with its byte offset in the streaming buffer. */
static void stream_vertices(struct vertex_range *ranges, unsigned nr, size_t address[4])
{
    unsigned merged = 0;
    for (unsigned j = 1; j < nr; ++j) {
        struct vertex_range *r = &ranges[merged];
        if (ranges[j].begin > r->end) {
            ranges[++merged] = ranges[j];
            continue;
        }
        if (ranges[j].end > r->end) r->end = ranges[j].end;
        if (ranges[j].alignment > r->alignment) r->alignment = ranges[j].alignment;
        r->attributes |= ranges[j].attributes;
    }
    nr = merged + 1;
    size_t bytes = 0;
    for (unsigned j = 0; j < nr; ++j) {
        struct vertex_range *r = &ranges[j];
        /* Preserve alignment without reading before a guest pointer. */
        r->offset = bytes + ((r->begin - bytes) & (r->alignment - 1));
        bytes = r->offset + (r->end - r->begin);
        for (unsigned mask = r->attributes; mask; mask &= mask - 1) {
            unsigned i = __builtin_ctz(mask);
            address[i] = r->offset + (address[i] - r->begin);
        }
    }
    glBindBuffer(GL_ARRAY_BUFFER, S.vbo);
    if (nr == 1 && !ranges[0].offset) {
        glBufferData(GL_ARRAY_BUFFER, bytes, gp(ranges[0].begin), GL_STREAM_DRAW);
    } else {
        glBufferData(GL_ARRAY_BUFFER, bytes, NULL, GL_STREAM_DRAW);
        for (unsigned j = 0; j < nr; ++j)
            glBufferSubData(GL_ARRAY_BUFFER, ranges[j].offset, ranges[j].end - ranges[j].begin,
                            gp(ranges[j].begin));
    }
}

static int bind_arrays(const struct array *arrays[4], uint32_t first, uint32_t count)
{
    struct vertex_range ranges[4];
    size_t address[4];
    unsigned nr = 0, enabled = 0;
    for (unsigned i = 0; i < 4; ++i) {
        const struct array *a = arrays[i];
        if (!a) continue;
        enabled |= 1u << i;
        if (a->size < 1 || a->size > 4 || a->stride < 0) return 0;
        unsigned alignment = type_size(a->type);
        unsigned elem = (unsigned)a->size * alignment;
        unsigned stride = a->stride ? (unsigned)a->stride : elem;
        size_t begin = a->pointer + (size_t)first * stride;
        address[i] = begin;
        if (a->buffer) continue;
        size_t end = begin + (size_t)(count - 1) * stride + elem;
        if (end > UINT64_C(0x100000000)) return 0;
        /* Insert by address so a later attribute can bridge two ranges. */
        unsigned j = nr++;
        while (j && begin < ranges[j-1].begin) {
            ranges[j] = ranges[j-1];
            --j;
        }
        ranges[j] = (struct vertex_range){begin, end, 0, 1u << i, alignment};
    }
    if (nr) stream_vertices(ranges, nr, address);
    GLuint bound = nr ? S.vbo : 0;
    for (GLuint i = 0; i < 4; ++i) {
        const struct array *a = arrays[i];
        if ((enabled ^ S.enabled_arrays) & (1u << i)) {
            if (a) glEnableVertexAttribArray(i);
            else glDisableVertexAttribArray(i);
        }
        if (!a) continue;
        size_t offset = address[i];
        GLuint buffer = a->buffer ? a->buffer : S.vbo;
        if (bound != buffer) glBindBuffer(GL_ARRAY_BUFFER, buffer);
        bound = buffer;
        glVertexAttribPointer(i, a->size, a->type, i == 1 && a->type != GL_FLOAT,
                              a->stride, (const void *)(uintptr_t)offset);
    }
    S.enabled_arrays = enabled;
    return 1;
}

static int index_range(const uint8_t *data, uint32_t count, unsigned width,
                       uint32_t *first, uint32_t *span)
{
    uint32_t low, high;
    if (!ios_index_bounds(data, count, width, &low, &high)) return 0;
    if (high == UINT32_MAX) return 0;
    *first = S.draw_base && low <= INT32_MAX ? low : 0;
    *span = high - *first + 1;
    return 1;
}

static void apply_matrices(struct fixed_program *program)
{
    if (program->matrix_version == S.matrix_version) return;
    const float *mv = S.m[0][S.depth[0]];
    float mvp[16];
    mul4(mvp, S.m[1][S.depth[1]], mv);
    glUniformMatrix4fv(program->mvp, 1, GL_FALSE, mvp);
    if (program->mv >= 0) glUniformMatrix4fv(program->mv, 1, GL_FALSE, mv);
    if (program->t0 >= 0) glUniformMatrix4fv(program->t0, 1, GL_FALSE, S.texture[0]);
    if (program->t1 >= 0) glUniformMatrix4fv(program->t1, 1, GL_FALSE, S.texture[1]);
    /* Samplers default to unit zero. Unit one only needs setting once. */
    if (!program->matrix_version && program->s1 >= 0) glUniform1i(program->s1, 1);
    program->matrix_version = S.matrix_version;
}

static void draw(GLenum mode, uint32_t first, uint32_t count, GLenum index_type, uint32_t indices, int indexed)
{
    init_state();
    if (!count || count > INT32_MAX || first > INT32_MAX) return;
    GLint old_program = 0, old_vao = 0, old_abuf = 0, old_ebuf = 0;
    glGetIntegerv(GL_CURRENT_PROGRAM, &old_program);
    glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &old_vao);
    glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &old_abuf);
    if (indexed) glGetIntegerv(GL_ELEMENT_ARRAY_BUFFER_BINDING, &old_ebuf);

    uint32_t span = count;
    unsigned width = type_size(index_type);
    GLsizeiptr index_bytes = (GLsizeiptr)count * width;
    const void *client_indices = indexed && !old_ebuf ? gp(indices) : NULL;
    /* REPLACE discards all earlier inputs. Debug shaders can still
     * display the original colour or unit zero directly. */
    int unit_on[2] = {0};
    int uses_color = 1;
    uint32_t key = (uint32_t)alpha_code() << 9;
    for (int u = 1; u >= 0; --u) {
        uint32_t id = bound_tex[u];
        unit_on[u] = S.tex_enabled[u] && id;
        if (!unit_on[u]) continue;
        key |= 1u << (1 + u);
        key |= (uint32_t)env_code(S.env_mode[u]) << (3 + 3 * u);
        if (id < MAX_TEX && (mipmap_pending[id >> 3] & (1u << (id & 7)))) {
            GLint active = 0;
            glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
            glActiveTexture(GL_TEXTURE0 + (GLenum)u);
            glGenerateMipmap(GL_TEXTURE_2D);
            glActiveTexture((GLenum)active);
            mipmap_pending[id >> 3] &= (uint8_t)~(1u << (id & 7));
        }
        if (!S.solid && S.env_mode[u] == GL_REPLACE_ENV) {
            uses_color = 0;
            break;
        }
    }
    if (S.clip_mask) key |= 1u << 14;
    if (S.fog) key |= (S.fog_mode == GL_LINEAR ? 1u : S.fog_mode == GL_EXP ? 2u : 3u) << 12;
    struct fixed_program *program = program_for(key);
    if (!program) return;

    const struct array *arrays[4] = {
        S.vertex.enabled ? &S.vertex : NULL,
        uses_color && S.colour.enabled ? &S.colour : NULL,
        unit_on[0] && S.texcoord[0].enabled ? &S.texcoord[0] : NULL,
        unit_on[1] && S.texcoord[1].enabled ? &S.texcoord[1] : NULL
    };
    if (indexed) {
        for (unsigned i = 0; i < 4; ++i) {
            if (!arrays[i] || arrays[i]->buffer) continue;
            /* Only client arrays need a CPU-side range. Scan once for all
             * attributes, including mixed client and buffer-backed draws. */
            const void *data = old_ebuf ? glMapBufferRange(GL_ELEMENT_ARRAY_BUFFER,
                indices, index_bytes, GL_MAP_READ_BIT) : client_indices;
            if (!data) return;
            int valid = index_range(data, count, width, &first, &span);
            if (old_ebuf && !glUnmapBuffer(GL_ELEMENT_ARRAY_BUFFER)) return;
            if (!valid) return;
            break;
        }
    }
    glBindVertexArray(S.vao);
    if (!bind_arrays(arrays, first, span)) {
        glBindVertexArray((GLuint)old_vao);
        return;
    }
    glUseProgram(program->id);
    for (unsigned u = 0; u < 2; ++u)
        if (unit_on[u] && !arrays[2 + u]) glVertexAttrib4fv(2 + u, S.current_coord[u]);

    apply_matrices(program);
    if (S.clip_mask) {
        float planes[6][4] = {{0}};
        for (unsigned i = 0; i < 6; i++)
            if (S.clip_mask & (1u << i)) memcpy(planes[i], S.clip_plane[i], sizeof planes[i]);
        glUniform4fv(program->plane, 6, planes[0]);
    }
    if (S.fog) {
        glUniform3f(program->fogParams, S.fog_density, S.fog_start, S.fog_end);
        glUniform4fv(program->fogColor, 1, S.fog_color);
    }
    if (uses_color && !arrays[1]) glVertexAttrib4fv(1, S.color);
    if (mode == GL_POINTS && program->psize >= 0) glUniform1f(program->psize, S.point_size);
    if (unit_on[0] && S.env_mode[0] == GL_BLEND) glUniform4fv(program->env0, 1, S.env_color[0]);
    if (unit_on[1] && S.env_mode[1] == GL_BLEND) glUniform4fv(program->env1, 1, S.env_color[1]);
    if (program->aref >= 0) glUniform1f(program->aref, S.alpha_ref);

    if (!indexed) {
        glDrawArrays(mode, 0, (GLsizei)count);
    } else {
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, old_ebuf ? (GLuint)old_ebuf : S.ibo);
        if (!old_ebuf)
            glBufferData(GL_ELEMENT_ARRAY_BUFFER, index_bytes, client_indices, GL_STREAM_DRAW);
        const void *offset = old_ebuf ? (const void *)(uintptr_t)indices : NULL;
        if (first) S.draw_base(mode, (GLsizei)count, index_type, offset, -(GLint)first);
        else glDrawElements(mode, (GLsizei)count, index_type, offset);
    }
    if (S.trace) {
        static unsigned n;
        float mvp[16];
        mul4(mvp, S.m[1][S.depth[1]], S.m[0][S.depth[0]]);
        GLenum e = glGetError();
        if (n++ < 40 || e) fprintf(stderr, "[gles1] draw mode=%#x count=%u indexed=%d key=%#x vtx=%d/%d/%u col=%d tex0=%d err=%#x mvp0=%g uv0=%d,%d,%d,%#x,buf%u en%d uv1en=%d vtx=%d,%d,%#x col=%d,%d,%d,%#x\n", mode, count, indexed, key, S.vertex.size, S.vertex.type, S.vertex.buffer, S.colour.enabled, S.tex_enabled[0], e, mvp[0], S.texcoord[0].size, S.texcoord[0].type, S.texcoord[0].stride, S.texcoord[0].pointer, S.texcoord[0].buffer, S.texcoord[0].enabled, S.texcoord[1].enabled, S.vertex.size, S.vertex.stride, S.vertex.pointer, S.colour.size, S.colour.type, S.colour.stride, S.colour.pointer);
    }
    glBindVertexArray((GLuint)old_vao); /* Also restores the element buffer. */
    glUseProgram((GLuint)old_program);
    glBindBuffer(GL_ARRAY_BUFFER, (GLuint)old_abuf);
}

/* A draw goes through the emulation only when the app uses the ES 1 vertex array state. */
static int fixed_function_draw(void) { return S.ready && S.vertex.enabled; }

static void f_DrawArrays(ios_reg *r)
{
    if (!fixed_function_draw()) { ios_host_jump(ios_host_native_stub("glDrawArrays")); return; }
    draw(r[0], r[1], r[2], 0, 0, 0);
}
static void f_DrawElements(ios_reg *r)
{
    if (!fixed_function_draw()) { ios_host_jump(ios_host_native_stub("glDrawElements")); return; }
    draw(r[0], 0, r[1], r[2], r[3], 1);
}

/* State queries whose answer is the ES 1 fixed-function state kept here (the host context has none). */
static void f_GetIntegerv(ios_reg *r)               /* (pname, int *) */
{
    init_state();
    uint32_t value = 0;
    int handled = 1;
    switch (r[0]) {
    case 0x84E2: value = 2; break;                    /* GL_MAX_TEXTURE_UNITS */
    case 0x0D36: value = 16; break;                   /* MAX_MODELVIEW_STACK_DEPTH */
    case 0x0D38: case 0x0D39: value = 4; break;       /* MAX_PROJECTION/TEXTURE_STACK_DEPTH */
    case 0x0BA0: value = S.mode == 1 ? GL_PROJECTION : S.mode == 2 ? GL_TEXTURE : GL_MODELVIEW; break;
    case 0x86A4: case 0x8842: value = 0; break;       /* MAX_VERTEX_UNITS_OES, MAX_PALETTE_MATRICES_OES: no skinning */
    case 0x84E0: value = 0x84C0 + (uint32_t)S.active_unit; break;   /* ACTIVE_TEXTURE is valid in ES 2 too */
    default: handled = 0; break;
    }
    if (getenv("LUNARIA_TRACE_GLES1")) fprintf(stderr, "[gles1] glGetIntegerv(%#x)%s\n", (unsigned)r[0], handled ? "" : " -> host");
    if (!handled) { ios_host_jump(ios_host_native_stub("glGetIntegerv")); return; }
    ios_wr32(r[1], value);
}
static void f_GetFloatv(ios_reg *r)                 /* matrices */
{
    init_state();
    if (r[0] == 0x0BA6 || r[0] == 0x0BA7 || r[0] == 0x0BA8) {      /* MODELVIEW/PROJECTION/TEXTURE_MATRIX */
        const float *m = r[0] == 0x0BA6 ? S.m[0][S.depth[0]] : r[0] == 0x0BA7 ? S.m[1][S.depth[1]] : S.texture[0];
        memcpy(gp(r[1]), m, 64);
        return;
    }
    ios_host_jump(ios_host_native_stub("glGetFloatv"));
}
static void f_IsEnabled(ios_reg *r)
{
    init_state();
    if (r[0] == GL_TEXTURE_2D_CAP) { r[0] = (uint32_t)S.tex_enabled[S.active_unit]; return; }
    unsigned plane = r[0] - GL_CLIP_PLANE0;
    if (plane < 6) { r[0] = (S.clip_mask >> plane) & 1; return; }
    if (r[0] == GL_FOG) { r[0] = S.fog; return; }
    if (r[0] == GL_ALPHA_TEST) { r[0] = (uint32_t)S.alpha_test; return; }
    ios_host_jump(ios_host_native_stub("glIsEnabled"));
}

static void f_GetError(ios_reg *r)
{
    uint32_t stub = ios_host_native_stub("glGetError");
    uint32_t e = stub ? ios_call(stub, 0, 0, 0, 0, NULL, 0) : 0;
    if (getenv("LUNARIA_TRACE_GLERR") && e) fprintf(stderr, "[gles1] glGetError -> %#x (lr=%#x)\n", e, (unsigned)r[14]);
    r[0] = e;
}


/* EAGL ES1 contexts share drawable storage with the ES3 presentation context. */
extern int arm_exec_host_egl_handles(void **display, void **config);
static EGLDisplay es_display;
static EGLContext present_context, selected_context;
static EGLSurface draw_surface, read_surface;

uintptr_t ios_gles1_create_context(void)
{
    EGLConfig config;
    if (!arm_exec_host_egl_handles((void **)&es_display, (void **)&config)) return 0;
    if (!present_context) {
        present_context = eglGetCurrentContext();
        draw_surface = eglGetCurrentSurface(EGL_DRAW);
        read_surface = eglGetCurrentSurface(EGL_READ);
    }
    EGLint attrs[] = { EGL_CONTEXT_CLIENT_VERSION, 1, EGL_NONE };
    return (uintptr_t)eglCreateContext(es_display, config, present_context, attrs);
}

static int use_context(EGLContext context)
{
    return eglGetCurrentContext() == context ||
           eglMakeCurrent(es_display, draw_surface, read_surface, context);
}

static int software_pvrtc = -1;

int ios_gles1_select_context(uintptr_t handle)
{
    if (present_context && !use_context(handle ? (EGLContext)handle : present_context)) return 0;
    if (handle && software_pvrtc < 0) {
        const char *extensions = (const char *)glGetString(GL_EXTENSIONS);
        software_pvrtc = extensions && !strstr(extensions, "GL_IMG_texture_compression_pvrtc");
    }
    selected_context = (EGLContext)handle;
    return 1;
}

static void *buffer_pointer(uint32_t address, GLenum binding)
{
    GLint buffer = 0;
    glGetIntegerv(binding, &buffer);
    return buffer ? (void *)(uintptr_t)address : address ? gp(address) : NULL;
}

static uint32_t guest_gl_string(GLenum name, const GLubyte *str)
{
    static uint32_t strings[4];
    if (!str || name < GL_VENDOR || name > GL_EXTENSIONS) return 0;
    unsigned index = name - GL_VENDOR;
    if (!strings[index]) {
        size_t size = strlen((const char *)str) + 1;
        const char extension[] = " GL_IMG_texture_compression_pvrtc";
        int append = name == GL_EXTENSIONS && software_pvrtc;
        strings[index] = ios_host_data_alloc(size + (append ? sizeof extension - 1 : 0));
        if (strings[index]) {
            char *result = gp(strings[index]);
            memcpy(result, str, size);
            if (append) memcpy(result + size - 1, extension, sizeof extension);
        }
    }
    return strings[index];
}

/* The AAPCS passes the first four words in registers and the rest on the stack. */
#define ES1_CALL(name, fallback, type, params, result, args) \
static void guest_##name(ios_reg *r) \
{ \
    if (!selected_context) { fallback; return; } \
    if (!use_context(selected_context)) return; \
    typedef type (*proc) params; static proc fn; \
    if (!fn) fn = (proc)eglGetProcAddress(#name); \
    if (fn) { result fn args; } \
}
ES1_CALL(glAlphaFunc, f_AlphaFunc(r), void, (GLenum func, GLfloat ref), , (r[0], flt(r[1])))
ES1_CALL(glClearColor, ios_host_jump(ios_host_native_stub("glClearColor")), void, (GLfloat red, GLfloat green, GLfloat blue, GLfloat alpha), , (flt(r[0]), flt(r[1]), flt(r[2]), flt(r[3])))
ES1_CALL(glClearDepthf, ios_host_jump(ios_host_native_stub("glClearDepthf")), void, (GLfloat d), , (flt(r[0])))
ES1_CALL(glClipPlanef, f_ClipPlanef(r), void, (GLenum p, const GLfloat *eqn), , (r[0], (r[1] ? gp(r[1]) : NULL)))
ES1_CALL(glColor4f, f_Color4f(r), void, (GLfloat red, GLfloat green, GLfloat blue, GLfloat alpha), , (flt(r[0]), flt(r[1]), flt(r[2]), flt(r[3])))
ES1_CALL(glDepthRangef, ios_host_jump(ios_host_native_stub("glDepthRangef")), void, (GLfloat n, GLfloat f), , (flt(r[0]), flt(r[1])))
ES1_CALL(glFogf, f_Fogf(r), void, (GLenum pname, GLfloat param), , (r[0], flt(r[1])))
ES1_CALL(glFogfv, f_Fogfv(r), void, (GLenum pname, const GLfloat *params), , (r[0], (r[1] ? gp(r[1]) : NULL)))
ES1_CALL(glFrustumf, f_Frustumf(r), void, (GLfloat l, GLfloat r, GLfloat b, GLfloat t, GLfloat n, GLfloat f), , (flt(r[0]), flt(r[1]), flt(r[2]), flt(r[3]), flt(ios_rd32(r[13] + 0)), flt(ios_rd32(r[13] + 4))))
ES1_CALL(glGetClipPlanef, f_GetClipPlanef(r), void, (GLenum plane, GLfloat *equation), , (r[0], (r[1] ? gp(r[1]) : NULL)))
ES1_CALL(glGetFloatv, f_GetFloatv(r), void, (GLenum pname, GLfloat *data), , (r[0], (r[1] ? gp(r[1]) : NULL)))
ES1_CALL(glGetLightfv, f_GetLightfv(r), void, (GLenum light, GLenum pname, GLfloat *params), , (r[0], r[1], (r[2] ? gp(r[2]) : NULL)))
ES1_CALL(glGetMaterialfv, f_GetMaterialfv(r), void, (GLenum face, GLenum pname, GLfloat *params), , (r[0], r[1], (r[2] ? gp(r[2]) : NULL)))
ES1_CALL(glGetTexEnvfv, ios_host_jump(ios_host_native_stub("glGetTexEnvfv")), void, (GLenum target, GLenum pname, GLfloat *params), , (r[0], r[1], (r[2] ? gp(r[2]) : NULL)))
ES1_CALL(glGetTexParameterfv, ios_host_jump(ios_host_native_stub("glGetTexParameterfv")), void, (GLenum target, GLenum pname, GLfloat *params), , (r[0], r[1], (r[2] ? gp(r[2]) : NULL)))
ES1_CALL(glLightModelf, f_LightModelf(r), void, (GLenum pname, GLfloat param), , (r[0], flt(r[1])))
ES1_CALL(glLightModelfv, f_LightModelfv(r), void, (GLenum pname, const GLfloat *params), , (r[0], (r[1] ? gp(r[1]) : NULL)))
ES1_CALL(glLightf, f_Lightf(r), void, (GLenum light, GLenum pname, GLfloat param), , (r[0], r[1], flt(r[2])))
ES1_CALL(glLightfv, f_Lightfv(r), void, (GLenum light, GLenum pname, const GLfloat *params), , (r[0], r[1], (r[2] ? gp(r[2]) : NULL)))
ES1_CALL(glLineWidth, ios_host_jump(ios_host_native_stub("glLineWidth")), void, (GLfloat width), , (flt(r[0])))
ES1_CALL(glLoadMatrixf, f_LoadMatrixf(r), void, (const GLfloat *m), , ((r[0] ? gp(r[0]) : NULL)))
ES1_CALL(glMaterialf, f_Materialf(r), void, (GLenum face, GLenum pname, GLfloat param), , (r[0], r[1], flt(r[2])))
ES1_CALL(glMaterialfv, f_Materialfv(r), void, (GLenum face, GLenum pname, const GLfloat *params), , (r[0], r[1], (r[2] ? gp(r[2]) : NULL)))
ES1_CALL(glMultMatrixf, f_MultMatrixf(r), void, (const GLfloat *m), , ((r[0] ? gp(r[0]) : NULL)))
ES1_CALL(glMultiTexCoord4f, f_MultiTexCoord4f(r), void, (GLenum target, GLfloat s, GLfloat t, GLfloat r, GLfloat q), , (r[0], flt(r[1]), flt(r[2]), flt(r[3]), flt(ios_rd32(r[13] + 0))))
ES1_CALL(glNormal3f, f_Normal3f(r), void, (GLfloat nx, GLfloat ny, GLfloat nz), , (flt(r[0]), flt(r[1]), flt(r[2])))
ES1_CALL(glOrthof, f_Orthof(r), void, (GLfloat l, GLfloat r, GLfloat b, GLfloat t, GLfloat n, GLfloat f), , (flt(r[0]), flt(r[1]), flt(r[2]), flt(r[3]), flt(ios_rd32(r[13] + 0)), flt(ios_rd32(r[13] + 4))))
ES1_CALL(glPointParameterf, ios_host_jump(ios_host_native_stub("glPointParameterf")), void, (GLenum pname, GLfloat param), , (r[0], flt(r[1])))
ES1_CALL(glPointParameterfv, ios_host_jump(ios_host_native_stub("glPointParameterfv")), void, (GLenum pname, const GLfloat *params), , (r[0], (r[1] ? gp(r[1]) : NULL)))
ES1_CALL(glPointSize, f_PointSize(r), void, (GLfloat size), , (flt(r[0])))
ES1_CALL(glPolygonOffset, ios_host_jump(ios_host_native_stub("glPolygonOffset")), void, (GLfloat factor, GLfloat units), , (flt(r[0]), flt(r[1])))
ES1_CALL(glRotatef, f_Rotatef(r), void, (GLfloat angle, GLfloat x, GLfloat y, GLfloat z), , (flt(r[0]), flt(r[1]), flt(r[2]), flt(r[3])))
ES1_CALL(glScalef, f_Scalef(r), void, (GLfloat x, GLfloat y, GLfloat z), , (flt(r[0]), flt(r[1]), flt(r[2])))
ES1_CALL(glTexEnvf, f_TexEnvf(r), void, (GLenum target, GLenum pname, GLfloat param), , (r[0], r[1], flt(r[2])))
ES1_CALL(glTexEnvfv, f_TexEnvfv(r), void, (GLenum target, GLenum pname, const GLfloat *params), , (r[0], r[1], (r[2] ? gp(r[2]) : NULL)))
ES1_CALL(glTexParameterf, f_TexParameterf(r), void, (GLenum target, GLenum pname, GLfloat param), , (r[0], r[1], flt(r[2])))
ES1_CALL(glTexParameterfv, ios_host_jump(ios_host_native_stub("glTexParameterfv")), void, (GLenum target, GLenum pname, const GLfloat *params), , (r[0], r[1], (r[2] ? gp(r[2]) : NULL)))
ES1_CALL(glTranslatef, f_Translatef(r), void, (GLfloat x, GLfloat y, GLfloat z), , (flt(r[0]), flt(r[1]), flt(r[2])))
ES1_CALL(glActiveTexture, f_ActiveTexture(r), void, (GLenum texture), , (r[0]))
ES1_CALL(glAlphaFuncx, ios_host_jump(ios_host_native_stub("glAlphaFuncx")), void, (GLenum func, GLfixed ref), , (r[0], r[1]))
ES1_CALL(glBindBuffer, ios_host_jump(ios_host_native_stub("glBindBuffer")), void, (GLenum target, GLuint buffer), , (r[0], r[1]))
ES1_CALL(glBindTexture, f_BindTexture(r), void, (GLenum target, GLuint texture), , (r[0], r[1]))
ES1_CALL(glBlendFunc, ios_host_jump(ios_host_native_stub("glBlendFunc")), void, (GLenum sfactor, GLenum dfactor), , (r[0], r[1]))
ES1_CALL(glBufferData, ios_host_jump(ios_host_native_stub("glBufferData")), void, (GLenum target, GLsizeiptr size, const void *data, GLenum usage), , (r[0], (int32_t)r[1], (r[2] ? gp(r[2]) : NULL), r[3]))
ES1_CALL(glBufferSubData, ios_host_jump(ios_host_native_stub("glBufferSubData")), void, (GLenum target, GLintptr offset, GLsizeiptr size, const void *data), , (r[0], (int32_t)r[1], (int32_t)r[2], (r[3] ? gp(r[3]) : NULL)))
ES1_CALL(glClear, ios_host_jump(ios_host_native_stub("glClear")), void, (GLbitfield mask), , (r[0]))
ES1_CALL(glClearColorx, ios_host_jump(ios_host_native_stub("glClearColorx")), void, (GLfixed red, GLfixed green, GLfixed blue, GLfixed alpha), , (r[0], r[1], r[2], r[3]))
ES1_CALL(glClearDepthx, ios_host_jump(ios_host_native_stub("glClearDepthx")), void, (GLfixed depth), , (r[0]))
ES1_CALL(glClearStencil, ios_host_jump(ios_host_native_stub("glClearStencil")), void, (GLint s), , (r[0]))
ES1_CALL(glClientActiveTexture, f_ClientActiveTexture(r), void, (GLenum texture), , (r[0]))
ES1_CALL(glClipPlanex, f_ClipPlanex(r), void, (GLenum plane, const GLfixed *equation), , (r[0], (r[1] ? gp(r[1]) : NULL)))
ES1_CALL(glColor4ub, f_Color4ub(r), void, (GLubyte red, GLubyte green, GLubyte blue, GLubyte alpha), , (r[0], r[1], r[2], r[3]))
ES1_CALL(glColor4x, f_Color4x(r), void, (GLfixed red, GLfixed green, GLfixed blue, GLfixed alpha), , (r[0], r[1], r[2], r[3]))
ES1_CALL(glColorMask, ios_host_jump(ios_host_native_stub("glColorMask")), void, (GLboolean red, GLboolean green, GLboolean blue, GLboolean alpha), , (r[0], r[1], r[2], r[3]))
ES1_CALL(glColorPointer, f_ColorPointer(r), void, (GLint size, GLenum type, GLsizei stride, const void *pointer), , (r[0], r[1], r[2], buffer_pointer(r[3], GL_ARRAY_BUFFER_BINDING)))
static void guest_glCompressedTexImage2D(ios_reg *r)
{
    if (!selected_context) { f_CompressedTexImage2D(r); return; }
    if (!use_context(selected_context)) return;
    uint32_t *args = gp(r[13]);
    if (getenv("LUNARIA_TRACE_GLES1"))
        fprintf(stderr,"[gles1] compressed texture %#x %ux%u level %u bytes %u\n",(unsigned)r[2],(unsigned)r[3],args[0],(unsigned)r[1],args[2]);
    unsigned format = r[2], w = r[3], h = args[0];
    if (software_pvrtc && format >= GL_COMPRESSED_RGB_PVRTC_4BPPV1_IMG &&
        format <= GL_COMPRESSED_RGBA_PVRTC_2BPPV1_IMG && w && h && !(w & (w-1)) && !(h & (h-1))) {
        unsigned width = (format & 1) ? 8 : 4;
        uint64_t bytes = 8ull * (w/width < 2 ? 2 : w/width) * (h/4 < 2 ? 2 : h/4);
        if (bytes == args[2] && (size_t)w <= SIZE_MAX/4/h && args[1] == 0) {
            int opaque = format < GL_COMPRESSED_RGBA_PVRTC_4BPPV1_IMG;
            const uint8_t *data = args[3] ? gp(args[3]) : NULL;
            if (!args[3] || data)
                pvrtc_tex_image(r[0], r[1], w, h, width, opaque, data);
            return;
        }
    }
    glCompressedTexImage2D(r[0],r[1],r[2],r[3],args[0],args[1],args[2],args[3] ? gp(args[3]) : NULL);
}

ES1_CALL(glCompressedTexSubImage2D, ios_host_jump(ios_host_native_stub("glCompressedTexSubImage2D")), void, (GLenum target, GLint level, GLint xoffset, GLint yoffset, GLsizei width, GLsizei height, GLenum format, GLsizei imageSize, const void *data), , (r[0], r[1], r[2], r[3], ios_rd32(r[13] + 0), ios_rd32(r[13] + 4), ios_rd32(r[13] + 8), ios_rd32(r[13] + 12), (ios_rd32(r[13] + 16) ? gp(ios_rd32(r[13] + 16)) : NULL)))
ES1_CALL(glCopyTexImage2D, ios_host_jump(ios_host_native_stub("glCopyTexImage2D")), void, (GLenum target, GLint level, GLenum internalformat, GLint x, GLint y, GLsizei width, GLsizei height, GLint border), , (r[0], r[1], r[2], r[3], ios_rd32(r[13] + 0), ios_rd32(r[13] + 4), ios_rd32(r[13] + 8), ios_rd32(r[13] + 12)))
ES1_CALL(glCopyTexSubImage2D, ios_host_jump(ios_host_native_stub("glCopyTexSubImage2D")), void, (GLenum target, GLint level, GLint xoffset, GLint yoffset, GLint x, GLint y, GLsizei width, GLsizei height), , (r[0], r[1], r[2], r[3], ios_rd32(r[13] + 0), ios_rd32(r[13] + 4), ios_rd32(r[13] + 8), ios_rd32(r[13] + 12)))
ES1_CALL(glCullFace, ios_host_jump(ios_host_native_stub("glCullFace")), void, (GLenum mode), , (r[0]))
ES1_CALL(glDeleteBuffers, ios_host_jump(ios_host_native_stub("glDeleteBuffers")), void, (GLsizei n, const GLuint *buffers), , (r[0], (r[1] ? gp(r[1]) : NULL)))
ES1_CALL(glDeleteTextures, ios_host_jump(ios_host_native_stub("glDeleteTextures")), void, (GLsizei n, const GLuint *textures), , (r[0], (r[1] ? gp(r[1]) : NULL)))
ES1_CALL(glDepthFunc, ios_host_jump(ios_host_native_stub("glDepthFunc")), void, (GLenum func), , (r[0]))
ES1_CALL(glDepthMask, ios_host_jump(ios_host_native_stub("glDepthMask")), void, (GLboolean flag), , (r[0]))
ES1_CALL(glDepthRangex, ios_host_jump(ios_host_native_stub("glDepthRangex")), void, (GLfixed n, GLfixed f), , (r[0], r[1]))
ES1_CALL(glDisable, f_Disable(r), void, (GLenum cap), , (r[0]))
ES1_CALL(glDisableClientState, f_DisableClientState(r), void, (GLenum array), , (r[0]))
ES1_CALL(glDrawArrays, f_DrawArrays(r), void, (GLenum mode, GLint first, GLsizei count), , (r[0], r[1], r[2]))
ES1_CALL(glDrawElements, f_DrawElements(r), void, (GLenum mode, GLsizei count, GLenum type, const void *indices), , (r[0], r[1], r[2], buffer_pointer(r[3], GL_ELEMENT_ARRAY_BUFFER_BINDING)))
ES1_CALL(glEnable, f_Enable(r), void, (GLenum cap), , (r[0]))
ES1_CALL(glEnableClientState, f_EnableClientState(r), void, (GLenum array), , (r[0]))
ES1_CALL(glFinish, ios_host_jump(ios_host_native_stub("glFinish")), void, (void), , ())
ES1_CALL(glFlush, ios_host_jump(ios_host_native_stub("glFlush")), void, (void), , ())
ES1_CALL(glFogx, f_Fogx(r), void, (GLenum pname, GLfixed param), , (r[0], r[1]))
ES1_CALL(glFogxv, f_Fogxv(r), void, (GLenum pname, const GLfixed *param), , (r[0], (r[1] ? gp(r[1]) : NULL)))
ES1_CALL(glFrontFace, ios_host_jump(ios_host_native_stub("glFrontFace")), void, (GLenum mode), , (r[0]))
ES1_CALL(glFrustumx, ios_host_jump(ios_host_native_stub("glFrustumx")), void, (GLfixed l, GLfixed r, GLfixed b, GLfixed t, GLfixed n, GLfixed f), , (r[0], r[1], r[2], r[3], ios_rd32(r[13] + 0), ios_rd32(r[13] + 4)))
ES1_CALL(glGetBooleanv, ios_host_jump(ios_host_native_stub("glGetBooleanv")), void, (GLenum pname, GLboolean *data), , (r[0], (r[1] ? gp(r[1]) : NULL)))
ES1_CALL(glGetBufferParameteriv, ios_host_jump(ios_host_native_stub("glGetBufferParameteriv")), void, (GLenum target, GLenum pname, GLint *params), , (r[0], r[1], (r[2] ? gp(r[2]) : NULL)))
ES1_CALL(glGetClipPlanex, f_GetClipPlanex(r), void, (GLenum plane, GLfixed *equation), , (r[0], (r[1] ? gp(r[1]) : NULL)))
ES1_CALL(glGenBuffers, ios_host_jump(ios_host_native_stub("glGenBuffers")), void, (GLsizei n, GLuint *buffers), , (r[0], (r[1] ? gp(r[1]) : NULL)))
ES1_CALL(glGenTextures, ios_host_jump(ios_host_native_stub("glGenTextures")), void, (GLsizei n, GLuint *textures), , (r[0], (r[1] ? gp(r[1]) : NULL)))
static void guest_glGetError(ios_reg *r)
{
    if (!selected_context) { f_GetError(r); return; }
    if (!use_context(selected_context)) return;
    r[0]=glGetError();
    if (r[0] && getenv("LUNARIA_TRACE_GLES1")) fprintf(stderr,"[gles1] error %#x\n",(unsigned)r[0]);
}
ES1_CALL(glGetFixedv, ios_host_jump(ios_host_native_stub("glGetFixedv")), void, (GLenum pname, GLfixed *params), , (r[0], (r[1] ? gp(r[1]) : NULL)))
static void guest_glGetIntegerv(ios_reg *r)
{
    if (!selected_context) { f_GetIntegerv(r); return; }
    if (!use_context(selected_context) || !r[1]) return;
    GLint *values = gp(r[1]);
    glGetIntegerv(r[0], values);
    if (software_pvrtc && r[0] == GL_NUM_COMPRESSED_TEXTURE_FORMATS) *values += 4;
    if (software_pvrtc && r[0] == GL_COMPRESSED_TEXTURE_FORMATS) {
        GLint n = 0;
        glGetIntegerv(GL_NUM_COMPRESSED_TEXTURE_FORMATS, &n);
        for (int i = 0; i < 4; i++) values[n+i] = GL_COMPRESSED_RGB_PVRTC_4BPPV1_IMG + i;
    }
}
ES1_CALL(glGetLightxv, f_GetLightxv(r), void, (GLenum light, GLenum pname, GLfixed *params), , (r[0], r[1], (r[2] ? gp(r[2]) : NULL)))
ES1_CALL(glGetMaterialxv, f_GetMaterialxv(r), void, (GLenum face, GLenum pname, GLfixed *params), , (r[0], r[1], (r[2] ? gp(r[2]) : NULL)))
static void guest_glGetString(ios_reg *r)
{
    if (!selected_context) { ios_host_jump(ios_host_native_stub("glGetString")); return; }
    if (use_context(selected_context)) r[0] = guest_gl_string(r[0], glGetString(r[0]));
}
ES1_CALL(glGetTexEnviv, ios_host_jump(ios_host_native_stub("glGetTexEnviv")), void, (GLenum target, GLenum pname, GLint *params), , (r[0], r[1], (r[2] ? gp(r[2]) : NULL)))
ES1_CALL(glGetTexEnvxv, ios_host_jump(ios_host_native_stub("glGetTexEnvxv")), void, (GLenum target, GLenum pname, GLfixed *params), , (r[0], r[1], (r[2] ? gp(r[2]) : NULL)))
ES1_CALL(glGetTexParameteriv, ios_host_jump(ios_host_native_stub("glGetTexParameteriv")), void, (GLenum target, GLenum pname, GLint *params), , (r[0], r[1], (r[2] ? gp(r[2]) : NULL)))
ES1_CALL(glGetTexParameterxv, ios_host_jump(ios_host_native_stub("glGetTexParameterxv")), void, (GLenum target, GLenum pname, GLfixed *params), , (r[0], r[1], (r[2] ? gp(r[2]) : NULL)))
ES1_CALL(glHint, f_Hint(r), void, (GLenum target, GLenum mode), , (r[0], r[1]))
ES1_CALL(glIsBuffer, ios_host_jump(ios_host_native_stub("glIsBuffer")), GLboolean, (GLuint buffer), r[0] =, (r[0]))
ES1_CALL(glIsEnabled, f_IsEnabled(r), GLboolean, (GLenum cap), r[0] =, (r[0]))
ES1_CALL(glIsTexture, ios_host_jump(ios_host_native_stub("glIsTexture")), GLboolean, (GLuint texture), r[0] =, (r[0]))
ES1_CALL(glLightModelx, f_LightModelx(r), void, (GLenum pname, GLfixed param), , (r[0], r[1]))
ES1_CALL(glLightModelxv, f_LightModelxv(r), void, (GLenum pname, const GLfixed *param), , (r[0], (r[1] ? gp(r[1]) : NULL)))
ES1_CALL(glLightx, f_Lightx(r), void, (GLenum light, GLenum pname, GLfixed param), , (r[0], r[1], r[2]))
ES1_CALL(glLightxv, f_Lightxv(r), void, (GLenum light, GLenum pname, const GLfixed *params), , (r[0], r[1], (r[2] ? gp(r[2]) : NULL)))
ES1_CALL(glLineWidthx, ios_host_jump(ios_host_native_stub("glLineWidthx")), void, (GLfixed width), , (r[0]))
ES1_CALL(glLoadIdentity, f_LoadIdentity(r), void, (void), , ())
ES1_CALL(glLoadMatrixx, ios_host_jump(ios_host_native_stub("glLoadMatrixx")), void, (const GLfixed *m), , ((r[0] ? gp(r[0]) : NULL)))
ES1_CALL(glLogicOp, ios_host_jump(ios_host_native_stub("glLogicOp")), void, (GLenum opcode), , (r[0]))
ES1_CALL(glMaterialx, f_Materialx(r), void, (GLenum face, GLenum pname, GLfixed param), , (r[0], r[1], r[2]))
ES1_CALL(glMaterialxv, f_Materialxv(r), void, (GLenum face, GLenum pname, const GLfixed *param), , (r[0], r[1], (r[2] ? gp(r[2]) : NULL)))
ES1_CALL(glMatrixMode, f_MatrixMode(r), void, (GLenum mode), , (r[0]))
ES1_CALL(glMultMatrixx, ios_host_jump(ios_host_native_stub("glMultMatrixx")), void, (const GLfixed *m), , ((r[0] ? gp(r[0]) : NULL)))
ES1_CALL(glMultiTexCoord4x, ios_host_jump(ios_host_native_stub("glMultiTexCoord4x")), void, (GLenum texture, GLfixed s, GLfixed t, GLfixed r, GLfixed q), , (r[0], r[1], r[2], r[3], ios_rd32(r[13] + 0)))
ES1_CALL(glNormal3x, f_Normal3x(r), void, (GLfixed nx, GLfixed ny, GLfixed nz), , (r[0], r[1], r[2]))
ES1_CALL(glNormalPointer, f_NormalPointer(r), void, (GLenum type, GLsizei stride, const void *pointer), , (r[0], r[1], buffer_pointer(r[2], GL_ARRAY_BUFFER_BINDING)))
ES1_CALL(glOrthox, ios_host_jump(ios_host_native_stub("glOrthox")), void, (GLfixed l, GLfixed r, GLfixed b, GLfixed t, GLfixed n, GLfixed f), , (r[0], r[1], r[2], r[3], ios_rd32(r[13] + 0), ios_rd32(r[13] + 4)))
ES1_CALL(glPixelStorei, ios_host_jump(ios_host_native_stub("glPixelStorei")), void, (GLenum pname, GLint param), , (r[0], r[1]))
ES1_CALL(glPointParameterx, ios_host_jump(ios_host_native_stub("glPointParameterx")), void, (GLenum pname, GLfixed param), , (r[0], r[1]))
ES1_CALL(glPointParameterxv, ios_host_jump(ios_host_native_stub("glPointParameterxv")), void, (GLenum pname, const GLfixed *params), , (r[0], (r[1] ? gp(r[1]) : NULL)))
ES1_CALL(glPointSizex, ios_host_jump(ios_host_native_stub("glPointSizex")), void, (GLfixed size), , (r[0]))
ES1_CALL(glPolygonOffsetx, ios_host_jump(ios_host_native_stub("glPolygonOffsetx")), void, (GLfixed factor, GLfixed units), , (r[0], r[1]))
ES1_CALL(glPopMatrix, f_PopMatrix(r), void, (void), , ())
ES1_CALL(glPushMatrix, f_PushMatrix(r), void, (void), , ())
ES1_CALL(glReadPixels, ios_host_jump(ios_host_native_stub("glReadPixels")), void, (GLint x, GLint y, GLsizei width, GLsizei height, GLenum format, GLenum type, void *pixels), , (r[0], r[1], r[2], r[3], ios_rd32(r[13] + 0), ios_rd32(r[13] + 4), (ios_rd32(r[13] + 8) ? gp(ios_rd32(r[13] + 8)) : NULL)))
ES1_CALL(glRotatex, ios_host_jump(ios_host_native_stub("glRotatex")), void, (GLfixed angle, GLfixed x, GLfixed y, GLfixed z), , (r[0], r[1], r[2], r[3]))
ES1_CALL(glSampleCoverage, ios_host_jump(ios_host_native_stub("glSampleCoverage")), void, (GLfloat value, GLboolean invert), , (flt(r[0]), r[1]))
ES1_CALL(glSampleCoveragex, ios_host_jump(ios_host_native_stub("glSampleCoveragex")), void, (GLclampx value, GLboolean invert), , (r[0], r[1]))
ES1_CALL(glScalex, ios_host_jump(ios_host_native_stub("glScalex")), void, (GLfixed x, GLfixed y, GLfixed z), , (r[0], r[1], r[2]))
ES1_CALL(glScissor, ios_host_jump(ios_host_native_stub("glScissor")), void, (GLint x, GLint y, GLsizei width, GLsizei height), , (r[0], r[1], r[2], r[3]))
ES1_CALL(glShadeModel, ios_host_jump(ios_host_native_stub("glShadeModel")), void, (GLenum mode), , (r[0]))
ES1_CALL(glStencilFunc, ios_host_jump(ios_host_native_stub("glStencilFunc")), void, (GLenum func, GLint ref, GLuint mask), , (r[0], r[1], r[2]))
ES1_CALL(glStencilMask, ios_host_jump(ios_host_native_stub("glStencilMask")), void, (GLuint mask), , (r[0]))
ES1_CALL(glStencilOp, ios_host_jump(ios_host_native_stub("glStencilOp")), void, (GLenum fail, GLenum zfail, GLenum zpass), , (r[0], r[1], r[2]))
ES1_CALL(glTexCoordPointer, f_TexCoordPointer(r), void, (GLint size, GLenum type, GLsizei stride, const void *pointer), , (r[0], r[1], r[2], buffer_pointer(r[3], GL_ARRAY_BUFFER_BINDING)))
ES1_CALL(glTexEnvi, f_TexEnv(r), void, (GLenum target, GLenum pname, GLint param), , (r[0], r[1], r[2]))
ES1_CALL(glTexEnvx, ios_host_jump(ios_host_native_stub("glTexEnvx")), void, (GLenum target, GLenum pname, GLfixed param), , (r[0], r[1], r[2]))
ES1_CALL(glTexEnviv, ios_host_jump(ios_host_native_stub("glTexEnviv")), void, (GLenum target, GLenum pname, const GLint *params), , (r[0], r[1], (r[2] ? gp(r[2]) : NULL)))
ES1_CALL(glTexEnvxv, ios_host_jump(ios_host_native_stub("glTexEnvxv")), void, (GLenum target, GLenum pname, const GLfixed *params), , (r[0], r[1], (r[2] ? gp(r[2]) : NULL)))
static void guest_glTexImage2D(ios_reg *r)
{
    if (!selected_context) { f_TexImage2D(r); return; }
    if (!use_context(selected_context)) return;
    uint32_t *a = gp(r[13]);
    if (getenv("LUNARIA_TRACE_GLES1"))
        fprintf(stderr,"[gles1] texture %ux%u internal=%#x format=%#x type=%#x level=%u data=%#x\n",
                (unsigned)r[3],a[0],(unsigned)r[2],a[2],a[3],(unsigned)r[1],a[4]);
    glTexImage2D(r[0],r[1],r[2],r[3],a[0],a[1],a[2],a[3],a[4] ? gp(a[4]) : NULL);
}

ES1_CALL(glTexParameteri, f_TexParameter(r), void, (GLenum target, GLenum pname, GLint param), , (r[0], r[1], r[2]))
ES1_CALL(glTexParameterx, ios_host_jump(ios_host_native_stub("glTexParameterx")), void, (GLenum target, GLenum pname, GLfixed param), , (r[0], r[1], r[2]))
ES1_CALL(glTexParameteriv, ios_host_jump(ios_host_native_stub("glTexParameteriv")), void, (GLenum target, GLenum pname, const GLint *params), , (r[0], r[1], (r[2] ? gp(r[2]) : NULL)))
ES1_CALL(glTexParameterxv, ios_host_jump(ios_host_native_stub("glTexParameterxv")), void, (GLenum target, GLenum pname, const GLfixed *params), , (r[0], r[1], (r[2] ? gp(r[2]) : NULL)))
ES1_CALL(glTexSubImage2D, f_TexSubImage2D(r), void, (GLenum target, GLint level, GLint xoffset, GLint yoffset, GLsizei width, GLsizei height, GLenum format, GLenum type, const void *pixels), , (r[0], r[1], r[2], r[3], ios_rd32(r[13] + 0), ios_rd32(r[13] + 4), ios_rd32(r[13] + 8), ios_rd32(r[13] + 12), (ios_rd32(r[13] + 16) ? gp(ios_rd32(r[13] + 16)) : NULL)))
ES1_CALL(glTranslatex, ios_host_jump(ios_host_native_stub("glTranslatex")), void, (GLfixed x, GLfixed y, GLfixed z), , (r[0], r[1], r[2]))
ES1_CALL(glVertexPointer, f_VertexPointer(r), void, (GLint size, GLenum type, GLsizei stride, const void *pointer), , (r[0], r[1], r[2], buffer_pointer(r[3], GL_ARRAY_BUFFER_BINDING)))
ES1_CALL(glViewport, ios_host_jump(ios_host_native_stub("glViewport")), void, (GLint x, GLint y, GLsizei width, GLsizei height), , (r[0], r[1], r[2], r[3]))
ES1_CALL(glPointSizePointerOES, ios_host_jump(ios_host_native_stub("glPointSizePointer")), void, (GLenum type, GLsizei stride, const void *pointer), , (r[0], r[1], buffer_pointer(r[2], GL_ARRAY_BUFFER_BINDING)))
ES1_CALL(glIsRenderbufferOES, ios_host_jump(ios_host_native_stub("glIsRenderbuffer")), GLboolean, (GLuint renderbuffer), r[0] =, (r[0]))
ES1_CALL(glBindRenderbufferOES, ios_host_jump(ios_host_native_stub("glBindRenderbuffer")), void, (GLenum target, GLuint renderbuffer), , (r[0], r[1]))
ES1_CALL(glDeleteRenderbuffersOES, ios_host_jump(ios_host_native_stub("glDeleteRenderbuffers")), void, (GLsizei n, const GLuint *renderbuffers), , (r[0], (r[1] ? gp(r[1]) : NULL)))
ES1_CALL(glGenRenderbuffersOES, ios_host_jump(ios_host_native_stub("glGenRenderbuffers")), void, (GLsizei n, GLuint *renderbuffers), , (r[0], (r[1] ? gp(r[1]) : NULL)))
ES1_CALL(glRenderbufferStorageOES, ios_host_jump(ios_host_native_stub("glRenderbufferStorage")), void, (GLenum target, GLenum internalformat, GLsizei width, GLsizei height), , (r[0], r[1], r[2], r[3]))
ES1_CALL(glGetRenderbufferParameterivOES, ios_host_jump(ios_host_native_stub("glGetRenderbufferParameteriv")), void, (GLenum target, GLenum pname, GLint *params), , (r[0], r[1], (r[2] ? gp(r[2]) : NULL)))
ES1_CALL(glIsFramebufferOES, ios_host_jump(ios_host_native_stub("glIsFramebuffer")), GLboolean, (GLuint framebuffer), r[0] =, (r[0]))
ES1_CALL(glBindFramebufferOES, ios_host_jump(ios_host_native_stub("glBindFramebuffer")), void, (GLenum target, GLuint framebuffer), , (r[0], r[1]))
ES1_CALL(glDeleteFramebuffersOES, ios_host_jump(ios_host_native_stub("glDeleteFramebuffers")), void, (GLsizei n, const GLuint *framebuffers), , (r[0], (r[1] ? gp(r[1]) : NULL)))
ES1_CALL(glGenFramebuffersOES, ios_host_jump(ios_host_native_stub("glGenFramebuffers")), void, (GLsizei n, GLuint *framebuffers), , (r[0], (r[1] ? gp(r[1]) : NULL)))
ES1_CALL(glCheckFramebufferStatusOES, ios_host_jump(ios_host_native_stub("glCheckFramebufferStatus")), GLenum, (GLenum target), r[0] =, (r[0]))
ES1_CALL(glFramebufferRenderbufferOES, ios_host_jump(ios_host_native_stub("glFramebufferRenderbuffer")), void, (GLenum target, GLenum attachment, GLenum renderbuffertarget, GLuint renderbuffer), , (r[0], r[1], r[2], r[3]))
ES1_CALL(glFramebufferTexture2DOES, ios_host_jump(ios_host_native_stub("glFramebufferTexture2D")), void, (GLenum target, GLenum attachment, GLenum textarget, GLuint texture, GLint level), , (r[0], r[1], r[2], r[3], ios_rd32(r[13] + 0)))
ES1_CALL(glGetFramebufferAttachmentParameterivOES, ios_host_jump(ios_host_native_stub("glGetFramebufferAttachmentParameteriv")), void, (GLenum target, GLenum attachment, GLenum pname, GLint *params), , (r[0], r[1], r[2], (r[3] ? gp(r[3]) : NULL)))
ES1_CALL(glGenerateMipmapOES, ios_host_jump(ios_host_native_stub("glGenerateMipmap")), void, (GLenum target), , (r[0]))
ES1_CALL(glMatrixIndexPointerOES, ios_host_jump(ios_host_native_stub("glMatrixIndexPointer")), void, (GLint size, GLenum type, GLsizei stride, const void *pointer), , (r[0], r[1], r[2], buffer_pointer(r[3], GL_ARRAY_BUFFER_BINDING)))
ES1_CALL(glWeightPointerOES, ios_host_jump(ios_host_native_stub("glWeightPointer")), void, (GLint size, GLenum type, GLsizei stride, const void *pointer), , (r[0], r[1], r[2], buffer_pointer(r[3], GL_ARRAY_BUFFER_BINDING)))

void ios_gles1_init(void)
{
    static const char *const names[] = {
        "_glAlphaFunc", "_glClearColor", "_glClearDepthf", "_glClipPlanef",
        "_glColor4f", "_glDepthRangef", "_glFogf", "_glFogfv",
        "_glFrustumf", "_glGetClipPlanef", "_glGetFloatv", "_glGetLightfv",
        "_glGetMaterialfv", "_glGetTexEnvfv", "_glGetTexParameterfv", "_glLightModelf",
        "_glLightModelfv", "_glLightf", "_glLightfv", "_glLineWidth",
        "_glLoadMatrixf", "_glMaterialf", "_glMaterialfv", "_glMultMatrixf",
        "_glMultiTexCoord4f", "_glNormal3f", "_glOrthof", "_glPointParameterf",
        "_glPointParameterfv", "_glPointSize", "_glPolygonOffset", "_glRotatef",
        "_glScalef", "_glTexEnvf", "_glTexEnvfv", "_glTexParameterf",
        "_glTexParameterfv", "_glTranslatef", "_glActiveTexture", "_glAlphaFuncx",
        "_glBindBuffer", "_glBindTexture", "_glBlendFunc", "_glBufferData",
        "_glBufferSubData", "_glClear", "_glClearColorx", "_glClearDepthx",
        "_glClearStencil", "_glClientActiveTexture", "_glClipPlanex", "_glColor4ub",
        "_glColor4x", "_glColorMask", "_glColorPointer", "_glCompressedTexImage2D",
        "_glCompressedTexSubImage2D", "_glCopyTexImage2D", "_glCopyTexSubImage2D", "_glCullFace",
        "_glDeleteBuffers", "_glDeleteTextures", "_glDepthFunc", "_glDepthMask",
        "_glDepthRangex", "_glDisable", "_glDisableClientState", "_glDrawArrays",
        "_glDrawElements", "_glEnable", "_glEnableClientState", "_glFinish",
        "_glFlush", "_glFogx", "_glFogxv", "_glFrontFace",
        "_glFrustumx", "_glGetBooleanv", "_glGetBufferParameteriv", "_glGetClipPlanex",
        "_glGenBuffers", "_glGenTextures", "_glGetError", "_glGetFixedv",
        "_glGetIntegerv", "_glGetLightxv", "_glGetMaterialxv", "_glGetString",
        "_glGetTexEnviv", "_glGetTexEnvxv", "_glGetTexParameteriv", "_glGetTexParameterxv",
        "_glHint", "_glIsBuffer", "_glIsEnabled", "_glIsTexture",
        "_glLightModelx", "_glLightModelxv", "_glLightx", "_glLightxv",
        "_glLineWidthx", "_glLoadIdentity", "_glLoadMatrixx", "_glLogicOp",
        "_glMaterialx", "_glMaterialxv", "_glMatrixMode", "_glMultMatrixx",
        "_glMultiTexCoord4x", "_glNormal3x", "_glNormalPointer", "_glOrthox",
        "_glPixelStorei", "_glPointParameterx", "_glPointParameterxv", "_glPointSizex",
        "_glPolygonOffsetx", "_glPopMatrix", "_glPushMatrix", "_glReadPixels",
        "_glRotatex", "_glSampleCoverage", "_glSampleCoveragex", "_glScalex",
        "_glScissor", "_glShadeModel", "_glStencilFunc", "_glStencilMask",
        "_glStencilOp", "_glTexCoordPointer", "_glTexEnvi", "_glTexEnvx",
        "_glTexEnviv", "_glTexEnvxv", "_glTexImage2D", "_glTexParameteri",
        "_glTexParameterx", "_glTexParameteriv", "_glTexParameterxv", "_glTexSubImage2D",
        "_glTranslatex", "_glVertexPointer", "_glViewport", "_glPointSizePointerOES",
        "_glIsRenderbufferOES", "_glBindRenderbufferOES", "_glDeleteRenderbuffersOES",
        "_glGenRenderbuffersOES", "_glRenderbufferStorageOES", "_glGetRenderbufferParameterivOES", "_glIsFramebufferOES",
        "_glBindFramebufferOES", "_glDeleteFramebuffersOES", "_glGenFramebuffersOES", "_glCheckFramebufferStatusOES",
        "_glFramebufferRenderbufferOES", "_glFramebufferTexture2DOES", "_glGetFramebufferAttachmentParameterivOES", "_glGenerateMipmapOES",
        "_glMatrixIndexPointerOES", "_glWeightPointerOES",
    };
    static const ios_host_fn_t fns[] = {
        guest_glAlphaFunc, guest_glClearColor, guest_glClearDepthf, guest_glClipPlanef,
        guest_glColor4f, guest_glDepthRangef, guest_glFogf, guest_glFogfv,
        guest_glFrustumf, guest_glGetClipPlanef, guest_glGetFloatv, guest_glGetLightfv,
        guest_glGetMaterialfv, guest_glGetTexEnvfv, guest_glGetTexParameterfv, guest_glLightModelf,
        guest_glLightModelfv, guest_glLightf, guest_glLightfv, guest_glLineWidth,
        guest_glLoadMatrixf, guest_glMaterialf, guest_glMaterialfv, guest_glMultMatrixf,
        guest_glMultiTexCoord4f, guest_glNormal3f, guest_glOrthof, guest_glPointParameterf,
        guest_glPointParameterfv, guest_glPointSize, guest_glPolygonOffset, guest_glRotatef,
        guest_glScalef, guest_glTexEnvf, guest_glTexEnvfv, guest_glTexParameterf,
        guest_glTexParameterfv, guest_glTranslatef, guest_glActiveTexture, guest_glAlphaFuncx,
        guest_glBindBuffer, guest_glBindTexture, guest_glBlendFunc, guest_glBufferData,
        guest_glBufferSubData, guest_glClear, guest_glClearColorx, guest_glClearDepthx,
        guest_glClearStencil, guest_glClientActiveTexture, guest_glClipPlanex, guest_glColor4ub,
        guest_glColor4x, guest_glColorMask, guest_glColorPointer, guest_glCompressedTexImage2D,
        guest_glCompressedTexSubImage2D, guest_glCopyTexImage2D, guest_glCopyTexSubImage2D, guest_glCullFace,
        guest_glDeleteBuffers, guest_glDeleteTextures, guest_glDepthFunc, guest_glDepthMask,
        guest_glDepthRangex, guest_glDisable, guest_glDisableClientState, guest_glDrawArrays,
        guest_glDrawElements, guest_glEnable, guest_glEnableClientState, guest_glFinish,
        guest_glFlush, guest_glFogx, guest_glFogxv, guest_glFrontFace,
        guest_glFrustumx, guest_glGetBooleanv, guest_glGetBufferParameteriv, guest_glGetClipPlanex,
        guest_glGenBuffers, guest_glGenTextures, guest_glGetError, guest_glGetFixedv,
        guest_glGetIntegerv, guest_glGetLightxv, guest_glGetMaterialxv, guest_glGetString,
        guest_glGetTexEnviv, guest_glGetTexEnvxv, guest_glGetTexParameteriv, guest_glGetTexParameterxv,
        guest_glHint, guest_glIsBuffer, guest_glIsEnabled, guest_glIsTexture,
        guest_glLightModelx, guest_glLightModelxv, guest_glLightx, guest_glLightxv,
        guest_glLineWidthx, guest_glLoadIdentity, guest_glLoadMatrixx, guest_glLogicOp,
        guest_glMaterialx, guest_glMaterialxv, guest_glMatrixMode, guest_glMultMatrixx,
        guest_glMultiTexCoord4x, guest_glNormal3x, guest_glNormalPointer, guest_glOrthox,
        guest_glPixelStorei, guest_glPointParameterx, guest_glPointParameterxv, guest_glPointSizex,
        guest_glPolygonOffsetx, guest_glPopMatrix, guest_glPushMatrix, guest_glReadPixels,
        guest_glRotatex, guest_glSampleCoverage, guest_glSampleCoveragex, guest_glScalex,
        guest_glScissor, guest_glShadeModel, guest_glStencilFunc, guest_glStencilMask,
        guest_glStencilOp, guest_glTexCoordPointer, guest_glTexEnvi, guest_glTexEnvx,
        guest_glTexEnviv, guest_glTexEnvxv, guest_glTexImage2D, guest_glTexParameteri,
        guest_glTexParameterx, guest_glTexParameteriv, guest_glTexParameterxv, guest_glTexSubImage2D,
        guest_glTranslatex, guest_glVertexPointer, guest_glViewport, guest_glPointSizePointerOES,
        guest_glIsRenderbufferOES, guest_glBindRenderbufferOES, guest_glDeleteRenderbuffersOES,
        guest_glGenRenderbuffersOES, guest_glRenderbufferStorageOES, guest_glGetRenderbufferParameterivOES, guest_glIsFramebufferOES,
        guest_glBindFramebufferOES, guest_glDeleteFramebuffersOES, guest_glGenFramebuffersOES, guest_glCheckFramebufferStatusOES,
        guest_glFramebufferRenderbufferOES, guest_glFramebufferTexture2DOES, guest_glGetFramebufferAttachmentParameterivOES, guest_glGenerateMipmapOES,
        guest_glMatrixIndexPointerOES, guest_glWeightPointerOES,
    };
    ios_host_add_functions(names, fns, sizeof names / sizeof *names);
}

/* Write the current window framebuffer as a PPM (bottom-up GL rows flipped); for unattended checks. */
int ios_gles1_snapshot(const char *path, int w, int h, uint32_t host_fbo)
{
    if (selected_context) {
        glFlush();
        if (!use_context(present_context)) return -1;
    }
    return ios_gles_snapshot_ppm(path, w, h, host_fbo);
}

uint32_t ios_gles1_drawable_storage(uint32_t target, int width, int height)
{
    static GLuint drawable_fbo;
    GLint rb, read;
    glGetIntegerv(GL_RENDERBUFFER_BINDING, &rb);
    if (target != GL_RENDERBUFFER || !rb || width <= 0 || height <= 0) return 0;
    glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, width, height);
    if (selected_context) {
        glFlush();
        if (!use_context(present_context)) return 0;
    }
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read);
    if (!drawable_fbo) glGenFramebuffers(1, &drawable_fbo);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, drawable_fbo);
    glFramebufferRenderbuffer(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, target, (GLuint)rb);
    GLenum status = glCheckFramebufferStatus(GL_READ_FRAMEBUFFER);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, (GLuint)read);
    if (selected_context) use_context(selected_context);
    return status == GL_FRAMEBUFFER_COMPLETE ? drawable_fbo : 0;
}

void ios_gles1_present_blit(uint32_t host_fbo, int w, int h)
{
    if (selected_context) { glFlush(); use_context(present_context); }
    GLint read = 0, draw = 0;
    GLboolean scissor = glIsEnabled(GL_SCISSOR_TEST);
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read);
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &draw);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, host_fbo);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
    if (scissor) glDisable(GL_SCISSOR_TEST);
    glBlitFramebuffer(0, 0, w, h, 0, 0, w, h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    if (scissor) glEnable(GL_SCISSOR_TEST);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, (GLuint)read);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, (GLuint)draw);
}

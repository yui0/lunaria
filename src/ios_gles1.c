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

#include "ios_host.h"
#include "ios_objc.h"

extern uint32_t arm_exec_read32(uint32_t);
extern void arm_exec_write32(uint32_t, uint32_t);
extern void *arm_exec_a32_host_ptr(uint32_t);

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
#define GL_TEXTURE_ENV_MODE 0x2200
#define GL_MODULATE 0x2100
#define GL_DECAL 0x2101
#define GL_ADD 0x0104
#define GL_REPLACE_ENV 0x1E01
#define GL_GENERATE_MIPMAP_PARAM 0x8191

static inline float flt(uint32_t v) { float f; memcpy(&f, &v, 4); return f; }
static inline void *gp(uint32_t va) { return arm_exec_a32_host_ptr(va); }

struct array {
    int enabled;
    int size, type, stride;
    uint32_t pointer;       /* guest pointer, or an offset into `buffer` */
    uint32_t buffer;        /* ARRAY_BUFFER binding when the pointer was set */
};

static struct {
    float m[3][16][16];     /* MODELVIEW, PROJECTION, TEXTURE (+ unit) stacks use depth 0 only for unit 1 */
    float tex1[16];
    int depth[3];
    int mode;               /* 0 modelview, 1 projection, 2 texture */
    int active_unit, client_unit;
    int tex_enabled[8], env_mode[8];
    int alpha_test, alpha_func;
    float alpha_ref;
    float color[4];
    float point_size;
    struct array vertex, colour, normal, texcoord[8];
    int ready;
    GLuint vao, vbo, ibo;
    GLuint program[64];
    uint32_t program_key[64];
    int programs;
} S;

static const float identity[16] = { 1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1 };

static float *current_matrix(void)
{
    if (S.mode == 2 && S.active_unit == 1) return S.tex1;
    if (S.mode == 2 && S.active_unit > 1) return S.m[2][15];   /* scratch: units above 1 are not drawn with */
    return S.m[S.mode][S.depth[S.mode]];
}

static void init_state(void)
{
    if (S.ready) return;
    S.ready = 1;
    for (int i = 0; i < 3; i++) memcpy(S.m[i][0], identity, sizeof identity);
    memcpy(S.tex1, identity, sizeof identity);
    for (int i = 0; i < 8; i++) S.env_mode[i] = GL_MODULATE;
    S.alpha_func = GL_ALWAYS;
    S.color[0] = S.color[1] = S.color[2] = S.color[3] = 1.0f;
    S.point_size = 1.0f;
    S.vertex.size = 4; S.vertex.type = GL_FLOAT;
    S.colour.size = 4; S.colour.type = GL_FLOAT;
    for (int i = 0; i < 8; i++) { S.texcoord[i].size = 4; S.texcoord[i].type = GL_FLOAT; }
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

static void f_MatrixMode(uint32_t *r)
{
    init_state();
    S.mode = r[0] == GL_PROJECTION ? 1 : r[0] == GL_TEXTURE ? 2 : 0;
}
static void f_LoadIdentity(uint32_t *r) { (void)r; init_state(); memcpy(current_matrix(), identity, sizeof identity); }
static void f_LoadMatrixf(uint32_t *r) { init_state(); memcpy(current_matrix(), gp(r[0]), 64); }
static void f_MultMatrixf(uint32_t *r) { init_state(); float *m = current_matrix(); mul4(m, m, gp(r[0])); }
static void f_PushMatrix(uint32_t *r)
{
    (void)r;
    init_state();
    if (S.mode == 2 || S.depth[S.mode] >= 15) return;
    memcpy(S.m[S.mode][S.depth[S.mode] + 1], S.m[S.mode][S.depth[S.mode]], 64);
    S.depth[S.mode]++;
}
static void f_PopMatrix(uint32_t *r) { (void)r; init_state(); if (S.mode != 2 && S.depth[S.mode] > 0) S.depth[S.mode]--; }
static void f_Translatef(uint32_t *r)
{
    init_state();
    float t[16];
    memcpy(t, identity, 64);
    t[12] = flt(r[0]); t[13] = flt(r[1]); t[14] = flt(r[2]);
    float *m = current_matrix();
    mul4(m, m, t);
}
static void f_Scalef(uint32_t *r)
{
    init_state();
    float t[16];
    memcpy(t, identity, 64);
    t[0] = flt(r[0]); t[5] = flt(r[1]); t[10] = flt(r[2]);
    float *m = current_matrix();
    mul4(m, m, t);
}
static void f_Rotatef(uint32_t *r)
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
    float *m = current_matrix();
    mul4(m, m, t);
}
static void f_Orthof(uint32_t *r)         /* (l, r, b, t) then n, f on the stack */
{
    init_state();
    float l = flt(r[0]), rr = flt(r[1]), b = flt(r[2]), t = flt(r[3]);
    float n = flt(arm_exec_read32(r[13])), f = flt(arm_exec_read32(r[13] + 4));
    float o[16] = { 0 };
    o[0] = 2 / (rr - l); o[5] = 2 / (t - b); o[10] = -2 / (f - n);
    o[12] = -(rr + l) / (rr - l); o[13] = -(t + b) / (t - b); o[14] = -(f + n) / (f - n); o[15] = 1;
    float *m = current_matrix();
    mul4(m, m, o);
}
static void f_Frustumf(uint32_t *r)
{
    init_state();
    float l = flt(r[0]), rr = flt(r[1]), b = flt(r[2]), t = flt(r[3]);
    float n = flt(arm_exec_read32(r[13])), f = flt(arm_exec_read32(r[13] + 4));
    float o[16] = { 0 };
    o[0] = 2 * n / (rr - l); o[5] = 2 * n / (t - b);
    o[8] = (rr + l) / (rr - l); o[9] = (t + b) / (t - b); o[10] = -(f + n) / (f - n); o[11] = -1;
    o[14] = -2 * f * n / (f - n);
    float *m = current_matrix();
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
static void f_EnableClientState(uint32_t *r) { init_state(); struct array *a = array_for(r[0]); if (a) a->enabled = 1; }
static void f_DisableClientState(uint32_t *r) { init_state(); struct array *a = array_for(r[0]); if (a) a->enabled = 0; }
static void f_ClientActiveTexture(uint32_t *r) { init_state(); S.client_unit = (int)((r[0] - 0x84c0) & 7); }

static void set_pointer(struct array *a, uint32_t size, uint32_t type, uint32_t stride, uint32_t ptr)
{
    GLint buffer = 0;
    glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &buffer);
    a->size = (int)size; a->type = (int)type; a->stride = (int)stride; a->pointer = ptr; a->buffer = (uint32_t)buffer;
}
static void f_VertexPointer(uint32_t *r) { init_state(); set_pointer(&S.vertex, r[0], r[1], r[2], r[3]); }
static void f_ColorPointer(uint32_t *r) { init_state(); set_pointer(&S.colour, r[0], r[1], r[2], r[3]); }
static void f_NormalPointer(uint32_t *r) { init_state(); set_pointer(&S.normal, 3, r[0], r[1], r[2]); }
static void f_TexCoordPointer(uint32_t *r) { init_state(); set_pointer(&S.texcoord[S.client_unit], r[0], r[1], r[2], r[3]); }

static void f_Color4f(uint32_t *r) { init_state(); for (int i = 0; i < 4; i++) S.color[i] = flt(r[i]); }
static void f_Color4ub(uint32_t *r) { init_state(); for (int i = 0; i < 4; i++) S.color[i] = (r[i] & 255) / 255.0f; }
static void f_Color4x(uint32_t *r) { init_state(); for (int i = 0; i < 4; i++) S.color[i] = (int32_t)r[i] / 65536.0f; }
static void f_PointSize(uint32_t *r) { init_state(); S.point_size = flt(r[0]); }
static void f_AlphaFunc(uint32_t *r) { init_state(); S.alpha_func = (int)r[0]; S.alpha_ref = flt(r[1]); }
static void f_TexEnv(uint32_t *r)         /* (target, pname, param): f -> float bits in r[2], i -> int */
{
    init_state();
    if (r[0] == GL_TEXTURE_ENV && r[1] == GL_TEXTURE_ENV_MODE) {
        uint32_t v = r[2];
        if (v > 0xffff) v = (uint32_t)flt(v);     /* the float variant passes the enum as a float */
        S.env_mode[S.active_unit] = (int)v;
    }
}
static void f_TexEnvf(uint32_t *r)
{
    init_state();
    if (r[0] == GL_TEXTURE_ENV && r[1] == GL_TEXTURE_ENV_MODE) S.env_mode[S.active_unit] = (int)flt(r[2]);
}
static void f_ActiveTexture(uint32_t *r)
{
    init_state();
    S.active_unit = (int)((r[0] - 0x84c0) & 7);
    glActiveTexture(r[0]);
    ios_host_jump(ios_host_native_stub("glActiveTexture"));
}

static void f_Enable_common(uint32_t *r, int on)
{
    init_state();
    switch (r[0]) {
    case GL_TEXTURE_2D_CAP: S.tex_enabled[S.active_unit] = on; return;
    case GL_ALPHA_TEST: S.alpha_test = on; return;
    case GL_LIGHTING: case GL_FOG: case 0x4000: case 0x4001: case 0x0BA1: case 0x0B57: return;
    default: break;
    }
    ios_host_jump(ios_host_native_stub(on ? "glEnable" : "glDisable"));
}
static void f_Enable(uint32_t *r) { f_Enable_common(r, 1); }
static void f_Disable(uint32_t *r) { f_Enable_common(r, 0); }
static void f_Hint(uint32_t *r)
{
    if (r[0] == 0x0C50 /* PERSPECTIVE_CORRECTION_HINT */ || r[0] == 0x0C52 || r[0] == 0x0C53 || r[0] == 0x0C54 ||
        r[0] == 0x8192 /* GENERATE_MIPMAP_HINT: ES 1 only */) return;
    ios_host_jump(ios_host_native_stub("glHint"));
}
/* GL_GENERATE_MIPMAP is a texture parameter in ES 1: the levels are built whenever level 0 is specified.
 * ES 2 has only glGenerateMipmap, so remember the flag per texture and build after each upload. */
extern uint32_t arm_exec_a32_call(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, const uint32_t *, int);
#define MAX_TEX 16384
static uint8_t auto_mipmap[MAX_TEX / 8];
static uint32_t bound_tex[8];
static int auto_mipmap_on(uint32_t id) { return id < MAX_TEX && (auto_mipmap[id >> 3] >> (id & 7) & 1); }
static void f_BindTexture(uint32_t *r)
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
static void f_TexParameter(uint32_t *r)
{
    if (r[1] == GL_GENERATE_MIPMAP_PARAM) { init_state(); set_auto_mipmap(r[2]); return; }
    ios_host_jump(ios_host_native_stub("glTexParameteri"));
}
static void f_TexParameterf(uint32_t *r)
{
    if (r[1] == GL_GENERATE_MIPMAP_PARAM) { init_state(); set_auto_mipmap(flt(r[2]) != 0); return; }
    ios_host_jump(ios_host_native_stub("glTexParameterf"));
}
/* Uploads go straight to the emulator's service. A texture with the ES 1 GENERATE_MIPMAP flag gets its levels built
 * by glGenerateMipmap on the next draw that samples it (the flag is rare: the nested-call alternative cost
 * correctness for every upload). */
static uint8_t mipmap_pending[MAX_TEX / 8];
static void upload(uint32_t *r, const char *symbol)
{
    init_state();
    uint32_t id = bound_tex[S.active_unit];
    if (r[0] == GL_TEXTURE_2D && r[1] == 0 && auto_mipmap_on(id))
        mipmap_pending[id >> 3] |= (uint8_t)(1u << (id & 7));
    ios_host_jump(ios_host_native_stub(symbol));
}
static void f_TexImage2D(uint32_t *r) { upload(r, "glTexImage2D"); }
static void f_TexSubImage2D(uint32_t *r) { upload(r, "glTexSubImage2D"); }
static void f_CompressedTexImage2D(uint32_t *r) { upload(r, "glCompressedTexImage2D"); }

/* ---- shader generation -------------------------------------------------------------------------- */

static const char *vs_src =
    "#version 100\n"
    "attribute vec4 a_pos; attribute vec4 a_col; attribute vec4 a_uv0; attribute vec4 a_uv1;\n"
    "uniform mat4 u_mvp; uniform mat4 u_t0; uniform mat4 u_t1; uniform vec4 u_color; uniform float u_psize;\n"
    "varying lowp vec4 v_col; varying mediump vec2 v_uv0; varying mediump vec2 v_uv1;\n"
    "void main() {\n"
    "  gl_Position = u_mvp * a_pos;\n"
    "#ifdef COLOR_ARRAY\n  v_col = a_col;\n#else\n  v_col = u_color;\n#endif\n"
    "  v_uv0 = (u_t0 * vec4(a_uv0.xy, 0.0, 1.0)).xy;\n"
    "  v_uv1 = (u_t1 * vec4(a_uv1.xy, 0.0, 1.0)).xy;\n"
    "  gl_PointSize = u_psize;\n"
    "}\n";

static const char *fs_src =
    "#version 100\n"
    "precision mediump float;\n#ifndef SOLID\n#define SOLID 0\n#endif\n"
    "varying lowp vec4 v_col; varying mediump vec2 v_uv0; varying mediump vec2 v_uv1;\n"
    "uniform sampler2D u_s0; uniform sampler2D u_s1; uniform float u_aref;\n"
    "void main() {\n"
    "  vec4 c = v_col;\n"
    "#if TEX0 == 1\n  { vec4 t = texture2D(u_s0, v_uv0);\n"
    "#if ENV0 == 1\n    c = t;\n#elif ENV0 == 2\n    c = vec4(mix(c.rgb, t.rgb, t.a), c.a);\n#elif ENV0 == 3\n    c = vec4(c.rgb + t.rgb, c.a * t.a);\n#else\n    c *= t;\n#endif\n  }\n#endif\n"
    "#if TEX1 == 1\n  { vec4 t = texture2D(u_s1, v_uv1);\n"
    "#if ENV1 == 1\n    c = t;\n#elif ENV1 == 3\n    c = vec4(c.rgb + t.rgb, c.a * t.a);\n#else\n    c *= t;\n#endif\n  }\n#endif\n"
    "#if ALPHA == 1\n  discard;\n#elif ALPHA == 2\n  if (!(c.a < u_aref)) discard;\n#elif ALPHA == 3\n  if (!(c.a == u_aref)) discard;\n"
    "#elif ALPHA == 4\n  if (!(c.a <= u_aref)) discard;\n#elif ALPHA == 5\n  if (!(c.a > u_aref)) discard;\n"
    "#elif ALPHA == 6\n  if (!(c.a != u_aref)) discard;\n#elif ALPHA == 7\n  if (!(c.a >= u_aref)) discard;\n#endif\n"
    "#if SOLID == 1\n  c = vec4(1.0, 0.0, 1.0, 1.0);\n#elif SOLID == 2\n  c = vec4(v_col.rgb, 1.0);\n#elif SOLID == 3\n  c = vec4(texture2D(u_s0, v_uv0).rgb, 1.0);\n#elif SOLID == 4\n  c = vec4(v_uv0, 0.0, 1.0);\n#endif\n  gl_FragColor = c;\n"
    "}\n";

static int env_code(int mode)
{
    return mode == GL_REPLACE_ENV ? 1 : mode == GL_DECAL ? 2 : mode == GL_ADD ? 3 : 0;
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

static const char *solid_define(void)
{
    static char buf[32];
    snprintf(buf, sizeof buf, "#define SOLID %d\n", atoi(getenv("LUNARIA_GLES1_SOLID")));
    return buf;
}

static GLuint program_for(uint32_t key)
{
    for (int i = 0; i < S.programs; i++)
        if (S.program_key[i] == key) return S.program[i];
    if (S.programs == 64) return 0;
    char def[256];
    snprintf(def, sizeof def, "%s%s#define TEX0 %u\n#define TEX1 %u\n#define ENV0 %u\n#define ENV1 %u\n#define ALPHA %u\n",
             getenv("LUNARIA_GLES1_SOLID") ? solid_define() : "", (key & 1) ? "#define COLOR_ARRAY\n" : "", (key >> 1) & 1, (key >> 2) & 1, (key >> 3) & 3, (key >> 5) & 3, (key >> 7) & 7);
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
    glDeleteShader(vs);
    glDeleteShader(fs);
    S.program[S.programs] = p;
    S.program_key[S.programs++] = key;
    return p;
}

/* ---- drawing -------------------------------------------------------------------------------------- */

static unsigned type_size(int type)
{
    return type == GL_FLOAT || type == GL_FIXED || type == GL_UNSIGNED_INT ? 4 : type == GL_SHORT || type == GL_UNSIGNED_SHORT ? 2 : 1;
}

/* Bind one array to attribute `index`; client memory goes into `staging` at *used. */
static void bind_array(const struct array *a, GLuint index, int normalized, uint32_t count,
                       uint8_t *staging, size_t *used)
{
    unsigned elem = (unsigned)a->size * type_size(a->type);
    unsigned stride = a->stride ? (unsigned)a->stride : elem;
    glEnableVertexAttribArray(index);
    if (a->buffer) {
        glBindBuffer(GL_ARRAY_BUFFER, a->buffer);
        glVertexAttribPointer(index, a->size, (GLenum)a->type, (GLboolean)normalized, (GLsizei)stride,
                              (const void *)(uintptr_t)a->pointer);
        return;
    }
    size_t bytes = (size_t)stride * (count - 1) + elem;
    memcpy(staging + *used, gp(a->pointer), bytes);
    glBindBuffer(GL_ARRAY_BUFFER, S.vbo);
    glVertexAttribPointer(index, a->size, (GLenum)a->type, (GLboolean)normalized, (GLsizei)stride,
                          (const void *)(uintptr_t)*used);
    *used += (bytes + 15) & ~(size_t)15;
}

static void draw(GLenum mode, uint32_t first, uint32_t count, GLenum index_type, uint32_t indices, int indexed)
{
    init_state();
    GLint old_program = 0, old_vao = 0, old_abuf = 0, old_ebuf = 0;
    glGetIntegerv(GL_CURRENT_PROGRAM, &old_program);
    glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &old_vao);
    glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &old_abuf);
    glGetIntegerv(GL_ELEMENT_ARRAY_BUFFER_BINDING, &old_ebuf);

    if (!count || count > INT32_MAX || first > INT32_MAX) return;
    uint32_t span = first + count;
    GLint ebuf = old_ebuf;
    /* A unit samples only when enabled, fed by a coordinate array and holding a texture (texture 0 is
     * incomplete, which ES 1 treats as texturing off). */
    int unit_on[2];
    for (int u = 0; u < 2; u++)
        unit_on[u] = S.tex_enabled[u] && S.texcoord[u].enabled && (S.texcoord[u].pointer || S.texcoord[u].buffer) &&
                     bound_tex[u];
    for (int u = 0; u < 2; u++) {
        uint32_t id = bound_tex[u];
        if (unit_on[u] && id < MAX_TEX && (mipmap_pending[id >> 3] & (1u << (id & 7)))) {
            GLint active = 0;
            glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
            glActiveTexture(GL_TEXTURE0 + (GLenum)u);
            glGenerateMipmap(GL_TEXTURE_2D);
            glActiveTexture((GLenum)active);
            mipmap_pending[id >> 3] &= (uint8_t)~(1u << (id & 7));
        }
    }
    uint32_t key = S.colour.enabled | (uint32_t)unit_on[0] << 1 |
                   (uint32_t)unit_on[1] << 2 |
                   (uint32_t)env_code(S.env_mode[0]) << 3 | (uint32_t)env_code(S.env_mode[1]) << 5 |
                   (uint32_t)alpha_code() << 7;
    GLuint program = program_for(key);
    if (!program) return;

    size_t cap = 0;
    const struct array *all[4] = { &S.vertex, &S.colour, &S.texcoord[0], &S.texcoord[1] };
    int active[4] = { S.vertex.enabled, S.colour.enabled, unit_on[0], unit_on[1] };
    if (indexed) {
        int need_span = 0;
        for (unsigned i = 0; i < 4; i++)
            if (active[i] && !all[i]->buffer) need_span = 1;
        if (need_span) {
            unsigned width = type_size(index_type);
            const uint8_t *data = ebuf ? glMapBufferRange(GL_ELEMENT_ARRAY_BUFFER, indices,
                                         (GLsizeiptr)count * width, GL_MAP_READ_BIT) : gp(indices);
            if (!data) return;
            uint32_t maximum = 0;
            for (uint32_t i = 0; i < count; i++) {
                uint32_t index = 0;
                memcpy(&index, data + (size_t)i * width, width);
                if (index > maximum) maximum = index;
            }
            if (ebuf) glUnmapBuffer(GL_ELEMENT_ARRAY_BUFFER);
            if (maximum == UINT32_MAX) return;
            span = maximum + 1;
        }
    }
    for (int i = 0; i < 4; i++) {
        if (!active[i] || all[i]->buffer) continue;
        unsigned elem = (unsigned)all[i]->size * type_size(all[i]->type);
        unsigned stride = all[i]->stride ? (unsigned)all[i]->stride : elem;
        cap += ((size_t)stride * (span - 1) + elem + 15) & ~(size_t)15;
    }
    uint8_t *staging = cap ? malloc(cap) : NULL;
    if (cap && !staging) return;
    size_t used = 0;

    glBindVertexArray(S.vao);
    glUseProgram(program);
    for (GLuint i = 0; i < 4; i++) glDisableVertexAttribArray(i);
    if (S.vertex.enabled) bind_array(&S.vertex, 0, 0, span, staging, &used);
    if (S.colour.enabled) bind_array(&S.colour, 1, S.colour.type != GL_FLOAT, span, staging, &used);
    if ((key >> 1) & 1) bind_array(&S.texcoord[0], 2, 0, span, staging, &used);
    if ((key >> 2) & 1) bind_array(&S.texcoord[1], 3, 0, span, staging, &used);
    if (used) {
        glBindBuffer(GL_ARRAY_BUFFER, S.vbo);
        glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)used, staging, GL_STREAM_DRAW);
    }
    free(staging);

    float mvp[16];
    mul4(mvp, S.m[1][S.depth[1]], S.m[0][S.depth[0]]);
    glUniformMatrix4fv(glGetUniformLocation(program, "u_mvp"), 1, GL_FALSE, mvp);
    glUniformMatrix4fv(glGetUniformLocation(program, "u_t0"), 1, GL_FALSE, S.m[2][0]);
    glUniformMatrix4fv(glGetUniformLocation(program, "u_t1"), 1, GL_FALSE, S.tex1);
    glUniform4fv(glGetUniformLocation(program, "u_color"), 1, S.color);
    glUniform1f(glGetUniformLocation(program, "u_psize"), S.point_size);
    glUniform1f(glGetUniformLocation(program, "u_aref"), S.alpha_ref);
    glUniform1i(glGetUniformLocation(program, "u_s0"), 0);
    glUniform1i(glGetUniformLocation(program, "u_s1"), 1);

    if (!indexed) {
        glDrawArrays(mode, (GLint)first, (GLsizei)count);
    } else if (ebuf) {
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, (GLuint)ebuf);
        glDrawElements(mode, (GLsizei)count, index_type, (const void *)(uintptr_t)indices);
    } else {
        unsigned isz = type_size((int)index_type);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, S.ibo);
        glBufferData(GL_ELEMENT_ARRAY_BUFFER, (GLsizeiptr)(count * isz), gp(indices), GL_STREAM_DRAW);
        glDrawElements(mode, (GLsizei)count, index_type, (const void *)0);
    }
    if (getenv("LUNARIA_TRACE_GLES1")) {
        static unsigned n;
        GLenum e = glGetError();
        if (n++ < 40 || e) fprintf(stderr, "[gles1] draw mode=%#x count=%u indexed=%d key=%#x vtx=%d/%d/%u col=%d tex0=%d err=%#x mvp0=%g uv0=%d,%d,%d,%#x,buf%u en%d uv1en=%d vtx=%d,%d,%#x col=%d,%d,%d,%#x\n", mode, count, indexed, key, S.vertex.size, S.vertex.type, S.vertex.buffer, S.colour.enabled, S.tex_enabled[0], e, mvp[0], S.texcoord[0].size, S.texcoord[0].type, S.texcoord[0].stride, S.texcoord[0].pointer, S.texcoord[0].buffer, S.texcoord[0].enabled, S.texcoord[1].enabled, S.vertex.size, S.vertex.stride, S.vertex.pointer, S.colour.size, S.colour.type, S.colour.stride, S.colour.pointer);
    }
    glBindVertexArray((GLuint)old_vao);
    glUseProgram((GLuint)old_program);
    glBindBuffer(GL_ARRAY_BUFFER, (GLuint)old_abuf);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, (GLuint)old_ebuf);
}

/* A draw goes through the emulation only when the app uses the ES 1 vertex array state. */
static int fixed_function_draw(void) { return S.ready && S.vertex.enabled; }

static void f_DrawArrays(uint32_t *r)
{
    if (!fixed_function_draw()) { ios_host_jump(ios_host_native_stub("glDrawArrays")); return; }
    draw(r[0], r[1], r[2], 0, 0, 0);
}
static void f_DrawElements(uint32_t *r)
{
    if (!fixed_function_draw()) { ios_host_jump(ios_host_native_stub("glDrawElements")); return; }
    draw(r[0], 0, r[1], r[2], r[3], 1);
}

/* State queries whose answer is the ES 1 fixed-function state kept here (the host context has none). */
static void f_GetIntegerv(uint32_t *r)               /* (pname, int *) */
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
    if (getenv("LUNARIA_TRACE_GLES1")) fprintf(stderr, "[gles1] glGetIntegerv(%#x)%s\n", r[0], handled ? "" : " -> host");
    if (!handled) { ios_host_jump(ios_host_native_stub("glGetIntegerv")); return; }
    arm_exec_write32(r[1], value);
}
static void f_GetFloatv(uint32_t *r)                 /* matrices */
{
    init_state();
    if (r[0] == 0x0BA6 || r[0] == 0x0BA7 || r[0] == 0x0BA8) {      /* MODELVIEW/PROJECTION/TEXTURE_MATRIX */
        const float *m = r[0] == 0x0BA6 ? S.m[0][S.depth[0]] : r[0] == 0x0BA7 ? S.m[1][S.depth[1]] : S.m[2][0];
        memcpy(gp(r[1]), m, 64);
        return;
    }
    ios_host_jump(ios_host_native_stub("glGetFloatv"));
}
static void f_IsEnabled(uint32_t *r)
{
    init_state();
    if (r[0] == GL_TEXTURE_2D_CAP) { r[0] = (uint32_t)S.tex_enabled[S.active_unit]; return; }
    if (r[0] == GL_ALPHA_TEST) { r[0] = (uint32_t)S.alpha_test; return; }
    ios_host_jump(ios_host_native_stub("glIsEnabled"));
}

static void f_GetError(uint32_t *r)
{
    uint32_t stub = ios_host_native_stub("glGetError");
    uint32_t e = stub ? arm_exec_a32_call(stub, 0, 0, 0, 0, NULL, 0) : 0;
    if (getenv("LUNARIA_TRACE_GLERR") && e) fprintf(stderr, "[gles1] glGetError -> %#x (lr=%#x)\n", e, r[14]);
    r[0] = e;
}

void ios_gles1_init(void)
{
    static const char *const names[] = {
        "_glMatrixMode", "_glLoadIdentity", "_glLoadMatrixf", "_glMultMatrixf", "_glPushMatrix", "_glPopMatrix",
        "_glTranslatef", "_glScalef", "_glRotatef", "_glOrthof", "_glFrustumf",
        "_glEnableClientState", "_glDisableClientState", "_glClientActiveTexture",
        "_glVertexPointer", "_glColorPointer", "_glNormalPointer", "_glTexCoordPointer",
        "_glColor4f", "_glColor4ub", "_glColor4x", "_glPointSize", "_glAlphaFunc", "_glTexEnvi", "_glTexEnvf",
        "_glActiveTexture", "_glEnable", "_glDisable", "_glHint", "_glTexParameteri", "_glTexParameterf",
        "_glDrawArrays", "_glDrawElements", "_glBindTexture", "_glTexImage2D", "_glTexSubImage2D", "_glCompressedTexImage2D", "_glGetError", "_glGetIntegerv", "_glGetFloatv", "_glIsEnabled",
    };
    static const ios_host_fn_t fns[] = {
        f_MatrixMode, f_LoadIdentity, f_LoadMatrixf, f_MultMatrixf, f_PushMatrix, f_PopMatrix,
        f_Translatef, f_Scalef, f_Rotatef, f_Orthof, f_Frustumf,
        f_EnableClientState, f_DisableClientState, f_ClientActiveTexture,
        f_VertexPointer, f_ColorPointer, f_NormalPointer, f_TexCoordPointer,
        f_Color4f, f_Color4ub, f_Color4x, f_PointSize, f_AlphaFunc, f_TexEnv, f_TexEnvf,
        f_ActiveTexture, f_Enable, f_Disable, f_Hint, f_TexParameter, f_TexParameterf,
        f_DrawArrays, f_DrawElements, f_BindTexture, f_TexImage2D, f_TexSubImage2D, f_CompressedTexImage2D, f_GetError, f_GetIntegerv, f_GetFloatv, f_IsEnabled,
    };
    ios_host_add_functions(names, fns, sizeof names / sizeof *names);
}

/* Write the current window framebuffer as a PPM (bottom-up GL rows flipped); for unattended checks. */
int ios_gles1_snapshot(const char *path, int w, int h, uint32_t host_fbo)
{
    uint8_t *px = malloc((size_t)w * h * 4);
    if (!px) return -1;
    GLint fb = 0;
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &fb);
    glBindFramebuffer(GL_FRAMEBUFFER, host_fbo);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px);
    glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)fb);
    FILE *f = fopen(path, "wb");
    if (!f) { free(px); return -1; }
    fprintf(f, "P6\n%d %d\n255\n", w, h);
    for (int y = h - 1; y >= 0; y--)
        for (int x = 0; x < w; x++) fwrite(px + ((size_t)y * w + x) * 4, 1, 3, f);
    fclose(f);
    free(px);
    return 0;
}

uint32_t ios_gles1_drawable_storage(uint32_t target, int width, int height)
{
    static GLuint drawable_fbo;
    GLint rb, read;
    glGetIntegerv(GL_RENDERBUFFER_BINDING, &rb);
    if (target != GL_RENDERBUFFER || !rb || width <= 0 || height <= 0) return 0;
    glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, width, height);
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read);
    if (!drawable_fbo) glGenFramebuffers(1, &drawable_fbo);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, drawable_fbo);
    glFramebufferRenderbuffer(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, target, (GLuint)rb);
    GLenum status = glCheckFramebufferStatus(GL_READ_FRAMEBUFFER);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, (GLuint)read);
    return status == GL_FRAMEBUFFER_COMPLETE ? drawable_fbo : 0;
}

void ios_gles1_present_blit(uint32_t host_fbo, int w, int h)
{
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

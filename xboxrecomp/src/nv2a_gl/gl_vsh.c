/*
 * gl_vsh.c -- NV2A vertex microcode to GLSL.
 *
 * The translation mirrors the executor's CPU interpreter (vp_run in
 * nv2a_pb_exec.c) instruction for instruction: the same field decode (the
 * 128-bit layout documented by xemu's vsh.c), the same parallel issue -- MAC
 * and ILU read every source before either writes -- and the same output
 * registers. The two are kept deliberately alike so a picture that differs
 * between the CPU and GPU renderers points at the renderer, not at the
 * decode.
 *
 * All three transform paths end the same way. The shader produces a
 * position in real surface pixels with w still the clip w, and turns that
 * into GL clip space as (screen * w) mapped to NDC. For every path the
 * executor handles, screen*w is linear in the clip-space position, so the
 * GPU's own near-plane clipping is exact -- no CPU clipping is needed.
 *
 * Surface rows are top-first in guest memory and in the framebuffer objects
 * alike (y_ndc = 2y/H - 1), so a surface later sampled as a texture needs no
 * flip; only presentation flips.
 */
#include "gl_vsh.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    char  *p;
    size_t left;
    int    overflow;
} Out;

static void emit(Out *o, const char *fmt, ...)
{
    va_list ap;
    int n;

    if (o->overflow)
        return;
    va_start(ap, fmt);
    n = vsnprintf(o->p, o->left, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= o->left) {
        o->overflow = 1;
        return;
    }
    o->p += n;
    o->left -= (size_t)n;
}

static uint32_t f(const uint32_t *t, int dw, int pos, int bits)
{
    return (t[dw] >> pos) & ((1u << bits) - 1u);
}

static const char *const s_swz = "xyzw";
extern int nv2a_shader_vk;

/* GLSL ES (Vita): rebase the c[] constant array by this many rows.  The SGX543
 * has only 128 vertex uniform vectors, so a program that reads e.g. c[58..124]
 * is declared as c[67] and its literal indices shifted down by 58.  Relative
 * reads are clamped into the declared span.  Zero on every other path.  Set
 * immediately before nv2a_gl_vsh_program(). */
static uint32_t s_es_c_base;
static uint32_t s_es_c_rows = 192;      /* declared c[] rows (<=88 on Vita) */
void nv2a_gl_vsh_es_set_c_base(uint32_t base)
{
    s_es_c_base = base;
}
void nv2a_gl_vsh_es_set_c_rows(uint32_t rows)
{
    s_es_c_rows = rows ? rows : 1;
}

/* Source A (0), B (1) or C (2) as a GLSL vec4 expression. */
static void src(Out *o, const uint32_t *t, int which, int consts_local)
{
    uint32_t mux, reg, neg, sw;
    char comp[5];

    switch (which) {
    case 0:  mux = f(t, 2, 26, 2); reg = f(t, 2, 28, 4);
             neg = f(t, 1, 8, 1);  sw = f(t, 1, 0, 8);  break;
    case 1:  mux = f(t, 2, 11, 2); reg = f(t, 2, 13, 4);
             neg = f(t, 2, 25, 1); sw = f(t, 2, 17, 8); break;
    default: mux = f(t, 3, 28, 2);
             reg = (f(t, 2, 0, 2) << 2) | f(t, 3, 30, 2);
             neg = f(t, 2, 10, 1); sw = f(t, 2, 2, 8);  break;
    }
    comp[0] = s_swz[(sw >> 6) & 3];
    comp[1] = s_swz[(sw >> 4) & 3];
    comp[2] = s_swz[(sw >> 2) & 3];
    comp[3] = s_swz[sw & 3];
    comp[4] = 0;

    emit(o, "%s", neg ? "-" : "");
    if (mux == 1) {
        if (reg < 12)
            emit(o, "R%u.%s", reg, comp);
        else if (reg == 12)
            emit(o, "oPos.%s", comp);
        else
            emit(o, "vec4(0.0).%s", comp);
    } else if (mux == 2) {
        emit(o, "v%u.%s", f(t, 1, 9, 4), comp);
    } else if (mux == 3) {
        uint32_t ci = f(t, 1, 13, 8);
        /* Vulkan: one 192-constant set per instance (nv2a_vk instancing). */
        const char *base = nv2a_shader_vk && !consts_local ? "nv2a_ib + " : "";
        if (consts_local) {
#if defined(__vita__)
            int lo = (int)s_es_c_base;
            if (f(t, 3, 1, 1))
                emit(o, "cl[int(clamp(float((int)%u + a0 - %d), 0.0, 87.0))].%s", ci, lo, comp);
            else {
                int idx = (int)(ci < 192 ? ci : 191) - lo;
                if (idx < 0) idx = 0;
                if (idx > 87) idx = 87;
                emit(o, "cl[%d].%s", idx, comp);
            }
#else
            /* cl[] keeps the original 0..191 numbering (constant writes). */
            if (f(t, 3, 1, 1))
                emit(o, "cl[clamp(%u + a0, 0, 191)].%s", ci, comp);
            else
                emit(o, "cl[%u].%s", ci < 192 ? ci : 191, comp);
#endif
        } else {
            int lo = (int)s_es_c_base;
            int hi = lo + (int)s_es_c_rows - 1;
            if (f(t, 3, 1, 1)) {
                /* A relative read is clamped into the declared span; the
                 * literal is the window's base.  Indices outside it would
                 * not fit the SGX543's 128 vertex uniforms anyway. */
                emit(o, "c[%sint(clamp(float((int)%u + a0 - %d), 0.0, %d.0))].%s",
                     base, ci, lo, (int)s_es_c_rows - 1, comp);
            } else {
                int idx = (int)(ci < 192 ? ci : 191) - lo;
                if (idx < 0) idx = 0;
                if (idx > hi - lo) idx = hi - lo;
                emit(o, "c[%s%d].%s", base, idx, comp);
            }
        }
    } else {
        emit(o, "vec4(0.0).%s", comp);
    }
}

/* ".xz" for mask bits 3=x .. 0=w; empty when nothing is written. */
static void mask_str(uint32_t mask, char out[6])
{
    int i, n = 0;

    out[n++] = '.';
    for (i = 0; i < 4; i++)
        if (mask & (8u >> i))
            out[n++] = s_swz[i];
    out[n] = 0;
}

/* dst.mask = val.mask; */
static void write_masked(Out *o, const char *dst, uint32_t mask, const char *val)
{
    char m[6];

    if (!mask)
        return;
    mask_str(mask, m);
    emit(o, "        %s%s = (%s)%s;\n", dst, m, val, m);
}

static const char *const s_out_names[13] = {
    "oPos", "o1", "o2", "oD0", "oD1", "oFog", "oPts", "oB0", "oB1",
    "oT0", "oT1", "oT2", "oT3",
};

int nv2a_gl_vsh_program(const uint32_t (*prog)[4], uint32_t slots,
                        uint32_t start, char *buf, size_t cap)
{
    Out o = { buf, cap, 0 };
    uint32_t pc;
    int writes_consts = 0;

    for (pc = start; pc < slots; pc++) {
        const uint32_t *t = prog[pc];
        if (f(t, 3, 12, 4) && !f(t, 3, 11, 1))
            writes_consts = 1;
        if (f(t, 3, 0, 1))
            break;
    }

    emit(&o, "void nv2a_program(void)\n{\n");
    emit(&o, "    int a0 = 0;\n");
    if (writes_consts) {
#if defined(__vita__)
        emit(&o, "    vec4 cl[88];\n    for (int i = 0; i < 88; i++) cl[i] = vec4(0.0);\n");
        if (s_es_c_rows)
            emit(&o, "    for (int i = 0; i < %u; i++) cl[i] = c[%si];\n",
                 s_es_c_rows, nv2a_shader_vk ? "nv2a_ib + " : "");
#else
        emit(&o, "    vec4 cl[192];\n    for (int i = 0; i < 192; i++) cl[i] = vec4(0.0);\n");
        if (s_es_c_rows)
            emit(&o, "    for (int i = 0; i < %u; i++) cl[%u + i] = c[%si];\n",
                 s_es_c_rows, s_es_c_base,
                 nv2a_shader_vk ? "nv2a_ib + " : "");
#endif
    }

    for (pc = start; pc < slots; pc++) {
        const uint32_t *t = prog[pc];
        uint32_t mac = f(t, 1, 21, 4), ilu = f(t, 1, 25, 3);
        uint32_t omask = f(t, 3, 12, 4);
        uint32_t rd = f(t, 3, 20, 4);

        emit(&o, "    { /* %u */\n        vec4 A = ", pc);
        src(&o, t, 0, writes_consts);
        emit(&o, ";\n        vec4 B = ");
        src(&o, t, 1, writes_consts);
        emit(&o, ";\n        vec4 C = ");
        src(&o, t, 2, writes_consts);
        emit(&o, ";\n        vec4 m = vec4(0.0), l = vec4(0.0);\n");

        switch (mac) {
        case 1:  emit(&o, "        m = A;\n"); break;
        case 2:  emit(&o, "        m = A * B;\n"); break;
        case 3:  emit(&o, "        m = A + C;\n"); break;
        case 4:  emit(&o, "        m = A * B + C;\n"); break;
        case 5:  emit(&o, "        m = vec4(dot(A.xyz, B.xyz));\n"); break;
        case 6:  emit(&o, "        m = vec4(dot(A.xyz, B.xyz) + B.w);\n"); break;
        case 7:  emit(&o, "        m = vec4(dot(A, B));\n"); break;
        case 8:  emit(&o, "        m = vec4(1.0, A.y * B.y, A.z, B.w);\n"); break;
        case 9:  emit(&o, "        m = min(A, B);\n"); break;
        case 10: emit(&o, "        m = max(A, B);\n"); break;
        case 11: emit(&o, "        m = vec4(lessThan(A, B));\n"); break;
        case 12: emit(&o, "        m = vec4(greaterThanEqual(A, B));\n"); break;
        default: break;
        }
        switch (ilu) {
        case 1: emit(&o, "        l = C;\n"); break;
        case 2: emit(&o, "        l = vec4(nv2a_rcp(C.x));\n"); break;
        case 3: emit(&o, "        l = vec4(nv2a_rcc(C.x));\n"); break;
        case 4: emit(&o, "        l = vec4(nv2a_rcp(sqrt(abs(C.x))));\n"); break;
        case 5: emit(&o, "        l = nv2a_exp(C.x);\n"); break;
        case 6: emit(&o, "        l = nv2a_log(C.x);\n"); break;
        case 7: emit(&o, "        l = nv2a_lit(C);\n"); break;
        default: break;
        }

        if (mac == 13) {
            emit(&o, "        a0 = int(floor(A.x + 0.001));\n");
        } else if (mac && rd < 13) {
            char dst[8];
            if (rd == 12) snprintf(dst, sizeof dst, "oPos");
            else          snprintf(dst, sizeof dst, "R%u", rd);
            write_masked(&o, dst, f(t, 3, 24, 4), "m");
        }
        if (ilu) {
            uint32_t ld = mac ? 1 : rd;              /* paired ILU -> R1 */
            if (ld < 13) {
                char dst[8];
                if (ld == 12) snprintf(dst, sizeof dst, "oPos");
                else          snprintf(dst, sizeof dst, "R%u", ld);
                write_masked(&o, dst, f(t, 3, 16, 4), "l");
            }
        }
        if (omask) {
            const char *val = f(t, 3, 2, 1) ? "l" : "m";
            uint32_t addr = f(t, 3, 3, 8);
            if (f(t, 3, 11, 1)) {
                if (addr < 13)
                    write_masked(&o, s_out_names[addr], omask, val);
            } else {
                char dst[48];
                if (f(t, 3, 1, 1))
                    snprintf(dst, sizeof dst, "cl[clamp(%u + a0, 0, 191)]", addr);
                else
                    snprintf(dst, sizeof dst, "cl[%u]", addr < 192 ? addr : 191);
                write_masked(&o, dst, omask, val);
            }
        }
        emit(&o, "    }\n");
        if (f(t, 3, 0, 1))                          /* FINAL */
            break;
    }
    emit(&o, "}\n");
    return o.overflow ? -1 : (int)(cap - o.left);
}

/* The NV2A rasterizer takes screen positions as fixed point with a 4-bit
 * fraction, truncated (xemu's roundScreenCoords). Xbox D3D's viewport
 * offset carries a +0.53125 bias, so a clip-space full-screen pass starts at
 * 0.53125 -- 0.5 on the hardware, which covers row and column 0; unsnapped,
 * GL left them out and NFSU2's glow buffer kept a stale edge that its
 * composite added back as a light line at the top and left.
 * Under a render scale k (RECOMP_GL_SCALE) a title pixel is k x k real
 * pixels, and the first real centre of title pixel i sits at i + 0.5/k, not
 * i + 0.5: an edge snapped to 0.5 still missed real row/column 0. u_surf.w =
 * 0.5 - 0.5/k moves positions so that real centre lands on i + 0.5 (0 at
 * k = 1). */
#define NV2A_SNAP_GLSL \
    "vec2 nv2a_snap(vec2 sw, float w) {\n" \
    "    return w > 0.0 ? (trunc(sw / w * 16.0) / 16.0 - u_surf.w) * w : sw;\n" \
    "}\n"
/* Vulkan: the scale may differ per axis (RECOMP_GL_SCALE_X), so y has its
 * own offset, u_snap_y. */
#define NV2A_SNAP_VK_GLSL \
    "vec2 nv2a_snap(vec2 sw, float w) {\n" \
    "    vec2 off = vec2(u_surf.w, u_snap_y);\n" \
    "    return w > 0.0 ? (trunc(sw / w * 16.0) / 16.0 - off) * w : sw;\n" \
    "}\n"

/* Everything around the program body: inputs, the register file, the ILU
 * helpers (same constants as the interpreter), and the three position
 * paths. u_xform selects the path at run time so one program object serves
 * a vertex program under any surface. */
/* Vulkan GLSL (nv2a_vk): the same shader with explicit locations, the
 * uniforms in a std140 block (binding 0) and Vulkan's 0..1 clip depth. */
static const char s_vk_prelude[] =
    "#version 450\n"
    "layout(location = 0) in vec4 v0;\n"
    "layout(location = 1) in vec4 v1;\n"
    "layout(location = 2) in vec4 v2;\n"
    "layout(location = 3) in vec4 v3;\n"
    "layout(location = 4) in vec4 v4;\n"
    "layout(location = 5) in vec4 v5;\n"
    "layout(location = 6) in vec4 v6;\n"
    "layout(location = 7) in vec4 v7;\n"
    "layout(location = 8) in vec4 v8;\n"
    "layout(location = 9) in vec4 v9;\n"
    "layout(location = 10) in vec4 v10;\n"
    "layout(location = 11) in vec4 v11;\n"
    "layout(location = 12) in vec4 v12;\n"
    "layout(location = 13) in vec4 v13;\n"
    "layout(location = 14) in vec4 v14;\n"
    "layout(location = 15) in vec4 v15;\n"
    "layout(std140, set = 0, binding = 0) uniform VsU {\n"
    "    vec4 u_surf;\n"
    "    vec4 u_m[4];\n"
    "    vec4 u_vpoff;\n"
    "    vec2 u_aa;\n"
    "    int u_xform;\n"
    "    float u_snap_y;\n"
    "};\n"
    /* Transform constants, 192 per instance: an instanced draw (nv2a_vk.c)
     * repeats one mesh with each instance's own set. NV2A_VK_INSTANCES. */
    "layout(std140, set = 0, binding = 6) uniform VsC { vec4 c[192 * 16]; };\n"
    "int nv2a_ib;\n"
    "layout(location = 0) out vec4 vD0; layout(location = 1) out vec4 vD1;\n"
    "layout(location = 2) out vec4 vT0; layout(location = 3) out vec4 vT1;\n"
    "layout(location = 4) out vec4 vT2; layout(location = 5) out vec4 vT3;\n"
    "layout(location = 6) out float vFog;\n"
    "vec4 R0, R1, R2, R3, R4, R5, R6, R7, R8, R9, R10, R11;\n"
    "vec4 oPos, o1, o2, oD0, oD1, oFog, oPts, oB0, oB1, oT0, oT1, oT2, oT3;\n"
    "float nv2a_rcp(float x) { return x != 0.0 ? 1.0 / x : 1.884467e+19; }\n"
    "float nv2a_rcc(float x) {\n"
    "    float y = nv2a_rcp(x); float a = clamp(abs(y), 5.42101e-20, 1.884467e+19);\n"
    "    return y < 0.0 ? -a : a;\n"
    "}\n"
    "vec4 nv2a_exp(float x) { float f = floor(x); return vec4(exp2(f), x - f, exp2(x), 1.0); }\n"
    "vec4 nv2a_log(float x) {\n"
    "    float a = abs(x);\n"
    "    if (a == 0.0) return vec4(-1.884467e+19, 1.0, -1.884467e+19, 1.0);\n"
    "    float e = floor(log2(a));\n"
    "    return vec4(e, a / exp2(e), log2(a), 1.0);\n"
    "}\n"
    "vec4 nv2a_lit(vec4 s) {\n"
    "    float lx = max(s.x, 0.0), ly = max(s.y, 0.0), w = clamp(s.w, -127.996, 127.996);\n"
    "    return vec4(1.0, lx, (lx > 0.0 && ly > 0.0) ? exp2(w * log2(ly)) : 0.0, 1.0);\n"
    "}\n"
    NV2A_SNAP_VK_GLSL;

/* Vulkan clip depth. Without depthClamp: z clamped only in front of the eye
 * (w > 0). Behind it (w < 0) the vertex is clipped by x/y anyway and its true
 * z is about w: clamping it to 0 skewed the interpolated depth of triangles
 * crossing the eye plane (walls in hood view turned transparent, objects
 * showed through them). */
static const char s_vk_clip_clamp[] =
    "vec4 nv2a_clip(vec3 sw, float w) {\n"
    "    float z = sw.z * u_surf.z;\n"
    "    sw.xy = nv2a_snap(sw.xy, w);\n"
    "    return vec4(sw.x * u_surf.x - w, sw.y * u_surf.y - w,\n"
    "                w > 0.0 ? clamp(z, 0.0, w) : z, w);\n"
    "}\n";
/* With depthClamp the rasteriser clamps each fragment's depth, as the NV2A
 * does, and z stays linear in clip space. Any clamp per vertex bends the
 * depth plane of a triangle with a vertex near or behind the eye: Carbon's
 * front-end floor (a few huge triangles) came out deeper than the mirrored
 * car under it, and the translucent floor depth-failed over the
 * reflection, which then showed as a solid upside-down car. */
static const char s_vk_clip_free[] =
    "vec4 nv2a_clip(vec3 sw, float w) {\n"
    "    sw.xy = nv2a_snap(sw.xy, w);\n"
    "    return vec4(sw.x * u_surf.x - w, sw.y * u_surf.y - w, sw.z * u_surf.z, w);\n"
    "}\n";

int nv2a_shader_vk;
int nv2a_shader_depth_clamp;

const char *nv2a_gl_vsh_prelude(void)
{
    if (nv2a_shader_vk) {
        static char *pre[2];
        int dc = nv2a_shader_depth_clamp != 0;
        if (!pre[dc]) {
            const char *clip = dc ? s_vk_clip_free : s_vk_clip_clamp;
            size_t a = sizeof s_vk_prelude - 1, c = strlen(clip);
            pre[dc] = (char *)malloc(a + c + 1);
            if (!pre[dc])
                return s_vk_prelude;
            memcpy(pre[dc], s_vk_prelude, a);
            memcpy(pre[dc] + a, clip, c + 1);
        }
        return pre[dc];
    }
    return
        "#version 330 core\n"
        "layout(location = 0) in vec4 v0;\n"
        "layout(location = 1) in vec4 v1;\n"
        "layout(location = 2) in vec4 v2;\n"
        "layout(location = 3) in vec4 v3;\n"
        "layout(location = 4) in vec4 v4;\n"
        "layout(location = 5) in vec4 v5;\n"
        "layout(location = 6) in vec4 v6;\n"
        "layout(location = 7) in vec4 v7;\n"
        "layout(location = 8) in vec4 v8;\n"
        "layout(location = 9) in vec4 v9;\n"
        "layout(location = 10) in vec4 v10;\n"
        "layout(location = 11) in vec4 v11;\n"
        "layout(location = 12) in vec4 v12;\n"
        "layout(location = 13) in vec4 v13;\n"
        "layout(location = 14) in vec4 v14;\n"
        "layout(location = 15) in vec4 v15;\n"
        "uniform vec4 c[192];\n"
        "uniform vec4 u_surf;      /* 2/W, 2/H, 1/zmax, scale offset */\n"
        "uniform vec2 u_aa;        /* logical -> real pixels */\n"
        "uniform vec4 u_m[4];      /* fixed-function composite rows */\n"
        "uniform vec4 u_vpoff;     /* fixed-function viewport offset */\n"
        "out vec4 vD0; out vec4 vD1; out vec4 vT0; out vec4 vT1;\n"
        "out vec4 vT2; out vec4 vT3; out float vFog;\n"
        "vec4 R0, R1, R2, R3, R4, R5, R6, R7, R8, R9, R10, R11;\n"
        "vec4 oPos, o1, o2, oD0, oD1, oFog, oPts, oB0, oB1, oT0, oT1, oT2, oT3;\n"
        "float nv2a_rcp(float x) { return x != 0.0 ? 1.0 / x : 1.884467e+19; }\n"
        "float nv2a_rcc(float x) {\n"
        "    float y = nv2a_rcp(x); float a = clamp(abs(y), 5.42101e-20, 1.884467e+19);\n"
        "    return y < 0.0 ? -a : a;\n"
        "}\n"
        "vec4 nv2a_exp(float x) { float f = floor(x); return vec4(exp2(f), x - f, exp2(x), 1.0); }\n"
        "vec4 nv2a_log(float x) {\n"
        "    float a = abs(x);\n"
        "    if (a == 0.0) return vec4(-1.884467e+19, 1.0, -1.884467e+19, 1.0);\n"
        "    float e = floor(log2(a));\n"
        "    return vec4(e, a / exp2(e), log2(a), 1.0);\n"
        "}\n"
        "vec4 nv2a_lit(vec4 s) {\n"
        "    float lx = max(s.x, 0.0), ly = max(s.y, 0.0), w = clamp(s.w, -127.996, 127.996);\n"
        "    return vec4(1.0, lx, (lx > 0.0 && ly > 0.0) ? exp2(w * log2(ly)) : 0.0, 1.0);\n"
        "}\n"
        "/* screen*w (real pixels) and clip w to GL clip space. */\n"
        /* z clamped to the clip volume: the NV2A clamps depth rather than
         * clipping at the near and far planes, and GL_DEPTH_CLAMP alone did
         * not reach every driver -- on Eden NFSU2's loading screen, drawn at
         * z = 1.0, still vanished. */
        NV2A_SNAP_GLSL
        "vec4 nv2a_clip(vec3 sw, float w) {\n"
        "    float z = sw.z * u_surf.z * 2.0 - w;\n"
        "    sw.xy = nv2a_snap(sw.xy, w);\n"
        "    return vec4(sw.x * u_surf.x - w, sw.y * u_surf.y - w,\n"
        "                clamp(z, -abs(w), abs(w)), w);\n"
        "}\n";
}

#define NV2A_VSH_MAIN(set_ib) \
    "void main() {\n" \
    "    R0 = vec4(0.0); R1 = vec4(0.0); R2 = vec4(0.0); R3 = vec4(0.0);\n" \
    "    R4 = vec4(0.0); R5 = vec4(0.0); R6 = vec4(0.0); R7 = vec4(0.0);\n" \
    "    R8 = vec4(0.0); R9 = vec4(0.0); R10 = vec4(0.0); R11 = vec4(0.0);\n" \
    "    oPos = vec4(0.0); o1 = vec4(0.0); o2 = vec4(0.0);\n" \
    "    oFog = vec4(0.0); oPts = vec4(0.0);\n" \
    "    oD0 = vec4(0.0, 0.0, 0.0, 1.0); oD1 = vec4(0.0, 0.0, 0.0, 1.0);\n" \
    "    oB0 = vec4(0.0, 0.0, 0.0, 1.0); oB1 = vec4(0.0, 0.0, 0.0, 1.0);\n" \
    "    oT0 = vec4(0.0, 0.0, 0.0, 1.0); oT1 = vec4(0.0, 0.0, 0.0, 1.0);\n" \
    "    oT2 = vec4(0.0, 0.0, 0.0, 1.0); oT3 = vec4(0.0, 0.0, 0.0, 1.0);\n" \
    set_ib \
    "    nv2a_program();\n" \
    "    float w = abs(oPos.w) < 1e-6 ? 1e-6 : oPos.w;\n" \
    "    vec3 s = vec3(oPos.xy * u_aa, oPos.z);\n" \
    "    gl_Position = nv2a_clip(s * w, w);\n" \
    "    vD0 = clamp(oD0, 0.0, 1.0); vD1 = clamp(oD1, 0.0, 1.0);\n" \
    "    vT0 = oT0; vT1 = oT1; vT2 = oT2; vT3 = oT3; vFog = oFog.x;\n" \
    "}\n"

const char *nv2a_gl_vsh_main_program(void)
{
    if (nv2a_shader_vk)
        return NV2A_VSH_MAIN("    nv2a_ib = gl_InstanceIndex * 192;\n");
    return NV2A_VSH_MAIN("");
}

const char *nv2a_gl_vsh_fixed(void)
{
    /* Vulkan: u_xform is a member of the prelude's uniform block. */
    static const char decl[] = "uniform int u_xform;      /* 0 pre-transformed, 1 fixed-function */\n";
    static const char body[] =
        "uniform int u_xform;      /* 0 pre-transformed, 1 fixed-function */\n"
        "void main() {\n"
        "    if (u_xform == 1) {\n"
        "        vec4 clip = vec4(dot(u_m[0], v0), dot(u_m[1], v0),\n"
        "                         dot(u_m[2], v0), dot(u_m[3], v0));\n"
        "        float w = abs(clip.w) < 1e-6 ? 1e-6 : clip.w;\n"
        "        vec3 sw = clip.xyz + u_vpoff.xyz * w;\n"
        "        sw.xy *= u_aa;\n"
        "        gl_Position = nv2a_clip(sw, w);\n"
        "    } else {\n"
        "        float w = (v0.w > 0.0) ? 1.0 / v0.w : 1.0;\n"
        "        gl_Position = nv2a_clip(v0.xyz * w, w);\n"
        "    }\n"
        "    vD0 = clamp(v3, 0.0, 1.0); vD1 = clamp(v4, 0.0, 1.0);\n"
        "    vT0 = v9; vT1 = v10; vT2 = v11; vT3 = v12; vFog = 0.0;\n"
        "}\n";
    return nv2a_shader_vk ? body + sizeof decl - 1 : body;
}

#if defined(__vita__)
/* VitaGL's Cg front end is picky about extreme single-precision literals; the
 * ES path uses tame ones (the exact clamp edges do not matter visually). */
static const char s_vita_vsh_prelude[] =
    "vec4 R0, R1, R2, R3, R4, R5, R6, R7, R8, R9, R10, R11;\n"
    "vec4 oPos, o1, o2, oD0, oD1, oFog, oPts, oB0, oB1, oT0, oT1, oT2, oT3;\n"
    "float nv2a_rcp(float x) { return x != 0.0 ? 1.0 / x : 1.0e10; }\n"
    "float nv2a_rcc(float x) {\n"
    "    float y = nv2a_rcp(x); float a = clamp(abs(y), 1.0e-10, 1.0e10);\n"
    "    return y < 0.0 ? -a : a;\n"
    "}\n"
    "vec4 nv2a_clip(vec3 sw, float w) {\n"
    "    float z = sw.z * u_surf.z * 2.0 - w;\n"
    "    return vec4(sw.x * u_surf.x - w, w - sw.y * u_surf.y, clamp(z, -abs(w), abs(w)), w);\n"
    "}\n";
/* ILU helpers are included only when the program body calls them: VitaGL's
 * parser chokes on exp2/log2 in shaders that never use them. */
static const char s_vita_helper_exp[] =
    "vec4 nv2a_exp(float x) { float f = floor(x); return vec4(exp2(f), x - f, exp2(x), 1.0); }\n";
static const char s_vita_helper_log[] =
    "vec4 nv2a_log(float x) {\n"
    "    float a = abs(x);\n"
    "    if (a == 0.0) return vec4(-1.0e10, 1.0, -1.0e10, 1.0);\n"
    "    float e = floor(log2(a));\n"
    "    return vec4(e, a / exp2(e), log2(a), 1.0);\n"
    "}\n";
static const char s_vita_helper_lit[] =
    "vec4 nv2a_lit(vec4 s) {\n"
    "    float lx = max(s.x, 0.0), ly = max(s.y, 0.0), w = clamp(s.w, -127.996, 127.996);\n"
    "    return vec4(1.0, lx, (lx > 0.0 && ly > 0.0) ? exp2(w * log2(ly)) : 0.0, 1.0);\n"
    "}\n";

static int es_ident_char_2(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_';
}

static int es_has_token_2(const char *s, const char *tok)
{
    size_t n = strlen(tok);
    const char *p = s;
    while ((p = strstr(p, tok)) != NULL) {
        if ((p == s || !es_ident_char_2(p[-1])) && !es_ident_char_2(p[n]))
            return 1;
        p++;
    }
    return 0;
}

uint32_t nv2a_gl_es_varying_mask(const char *fsrc)
{
    static const char *const names[7] = { "vD0", "vD1", "vT0", "vT1", "vT2", "vT3", "vFog" };
    const char *body = strstr(fsrc, "void main()");
    uint32_t mask = 0;
    int i;
    if (!body) body = fsrc;
    for (i = 0; i < 7; i++)
        if (es_has_token_2(body, names[i]))
            mask |= 1u << i;
    return mask;
}

const char *nv2a_gl_es_varying_text(uint32_t mask)
{
    static const char *const decls[7] = {
        "varying vec4 vD0;\n", "varying vec4 vD1;\n", "varying vec4 vT0;\n",
        "varying vec4 vT1;\n", "varying vec4 vT2;\n", "varying vec4 vT3;\n",
        "varying float vFog;\n"
    };
    static char buf[256];
    size_t o = 0;
    int i;
    buf[0] = 0;
    for (i = 0; i < 7; i++)
        if (mask & (1u << i))
            o += (size_t)snprintf(buf + o, sizeof buf - o, "%s", decls[i]);
    return buf;
}

uint32_t nv2a_gl_vsh_es_used_attribs(const char *const *parts, int n)
{
    uint32_t mask = 0;
    int part;
    for (part = 0; part < n; part++) {
        const char *s = parts[part];
        for (; s && *s; s++) {
            const char *q = s + 1;
            unsigned num = 0;
            if (*s != 'v' || (s > parts[part] && es_ident_char_2(s[-1])))
                continue;
            if (*q < '0' || *q > '9')
                continue;
            while (*q >= '0' && *q <= '9') {
                if (num < 1000) num = num * 10 + (unsigned)(*q - '0');
                q++;
            }
            if (es_ident_char_2(*q))
                continue;
            if (num < 16)
                mask |= 1u << num;
        }
    }
    return mask;
}

const char *nv2a_gl_vsh_es_attribs(uint32_t mask, const uint8_t loc[16])
{
    static char buf[512];
    size_t o = 0;
    int i;
    buf[0] = 0;
    /* VitaGL translates to NVIDIA Cg, where v0..v15 are the built-in vertex
     * input registers: declaring `attribute vec4 v1;` makes the Cg linker
     * reject the program. Prefix them so the names are ordinary. */
    for (i = 0; i < 16; i++)
        if (mask & (1u << i))
            o += (size_t)snprintf(buf + o, sizeof buf - o,
                                  "attribute vec4 a_v%u;\n", (unsigned)loc[i]);
    return buf;
}

/* GLSL ES (Vita): the span of c[] rows the program touches.  *base receives
 * the lowest literal index read (so the array can be declared c[count] and
 * uploaded from &vp_consts[*base]); it is 0 for relative addressing and for
 * constant writes, which keep the full 192 rows.  The count keeps the uniform
 * array inside the PowerVR/VitaGL vertex-uniform budget (128 vec4). */
uint32_t nv2a_gl_vsh_const_rows(const uint32_t (*prog)[4], uint32_t slots,
                                uint32_t start, uint32_t *base)
{
    uint32_t pc, max = 0, min = 0xFFFFFFFFu;
    int rel = 0;

    *base = 0;
    for (pc = start; pc < slots; pc++) {
        const uint32_t *t = prog[pc];
        int which;
        for (which = 0; which < 3; which++) {
            uint32_t mux = which == 0 ? f(t, 2, 26, 2)
                         : which == 1 ? f(t, 2, 11, 2)
                                      : f(t, 3, 28, 2);
            uint32_t ci;
            if (mux != 3)
                continue;
            ci = f(t, 1, 13, 8);
            if (ci > 191) ci = 191;
            if (f(t, 3, 1, 1))
                rel = 1;
            if (ci > max) max = ci;
            if (ci < min) min = ci;
        }
        if (f(t, 3, 0, 1))
            break;
    }
    if (min > max)                      /* the program reads no constant */
        return 1;
    *base = min;
    if (rel) {
        /* Relative addressing can reach any of the 192 rows.  The SGX543
         * has only 128 vertex uniform vectors (and the prelude also carries
         * the MVP etc.), so declare the largest window that fits, anchored
         * at the lowest literal, and clamp the dynamic index into it. */
        uint32_t span = 88;
        if (min + span > 192)
            span = 192 - min;
        return span;
    }
    if (max - min + 1 > 88)
        max = min + 87;
    return max - min + 1;
}

int nv2a_gl_vsh_es_locs(uint32_t mask, uint8_t loc[16])
{
    int i, n = 0;
    for (i = 0; i < 16; i++) {
        loc[i] = 0xFF;
        if (!(mask & (1u << i)))
            continue;
        if (n >= NV2A_ES_MAX_LOCS)
            return -1;
        loc[i] = (uint8_t)n++;
    }
    return n;
}

long nv2a_gl_vsh_es_rename(const char *src, char *dst, size_t cap,
                           const uint8_t loc[16], uint32_t mask)
{
    size_t o = 0;
    const char *s = src;
    while (*s) {
        if (*s == 'v' && (s == src || !es_ident_char_2(s[-1])) && s[1] >= '0' && s[1] <= '9') {
            const char *q = s + 1;
            unsigned num = 0;
            while (*q >= '0' && *q <= '9') {
                if (num < 1000) num = num * 10 + (unsigned)(*q - '0');
                q++;
            }
            if (!es_ident_char_2(*q) && num < 16 && (mask & (1u << num))) {
                /* Rename to the Cg-safe prefixed name (see es_attribs). */
                int w = snprintf(dst + o, cap > o ? cap - o : 0, "a_v%u", (unsigned)loc[num]);
                if (w < 0 || o + (size_t)w >= cap) return -1;
                o += (size_t)w;
                s = q;
                continue;
            }
        }
        if (o + 1 >= cap) return -1;
        dst[o++] = *s++;
    }
    if (o >= cap) return -1;
    dst[o] = 0;
    return (long)o;
}

const char *nv2a_gl_vsh_es_prelude(const char *const *parts, int n,
                                   const char *fsrc, uint32_t rows)
{
    static char buf[16384];
    size_t o = 0;
    /* SceGxmShaderPatcher binds the vertex and fragment varying streams by
     * name and wants *the same fixed set on both sides*.  VitaGL's front end
     * gives no log when a pair mismatches, and trimming each side to only the
     * varyings it reads produced different sets -> link ok=0.  Both the vertex
     * prelude and the fragment prelude (psh_es_trim, now a no-op) therefore
     * declare all seven, whether or not the body writes/reads every one. */
    int i, has_m = 0, has_vpoff = 0;
    static const char *const vdecl[7] = {
        "varying vec4 vD0;\n", "varying vec4 vD1;\n", "varying vec4 vT0;\n",
        "varying vec4 vT1;\n", "varying vec4 vT2;\n", "varying vec4 vT3;\n",
        "varying float vFog;\n"
    };
    (void)fsrc;
    for (i = 0; i < n; i++) {
        if (parts[i] && es_has_token_2(parts[i], "u_m")) has_m = 1;
        if (parts[i] && es_has_token_2(parts[i], "u_vpoff")) has_vpoff = 1;
    }
    if (!rows) rows = 1;
    if (rows > 88) rows = 88;      /* SGX543: 128 vertex uniform vectors */
    s_es_c_rows = rows;
    o += (size_t)snprintf(buf + o, sizeof buf - o,
        "precision highp float;\n"
        "uniform vec4 u_surf;\n"
        "uniform vec2 u_aa;\n"
        "uniform vec4 c[%u];\n", (unsigned)rows);
    if (has_m)
        o += (size_t)snprintf(buf + o, sizeof buf - o, "uniform vec4 u_m[4];\n");
    if (has_vpoff)
        o += (size_t)snprintf(buf + o, sizeof buf - o, "uniform vec4 u_vpoff;\n");
    for (i = 0; i < 7; i++)
        o += (size_t)snprintf(buf + o, sizeof buf - o, "%s", vdecl[i]);
    o += (size_t)snprintf(buf + o, sizeof buf - o, "%s", s_vita_vsh_prelude);
    /* ILU helpers only if the program body (parts[0]) actually calls them. */
    for (i = 0; i < n; i++) {
        if (!parts[i]) continue;
        if (es_has_token_2(parts[i], "nv2a_exp"))
            o += (size_t)snprintf(buf + o, sizeof buf - o, "%s", s_vita_helper_exp);
        if (es_has_token_2(parts[i], "nv2a_log"))
            o += (size_t)snprintf(buf + o, sizeof buf - o, "%s", s_vita_helper_log);
        if (es_has_token_2(parts[i], "nv2a_lit"))
            o += (size_t)snprintf(buf + o, sizeof buf - o, "%s", s_vita_helper_lit);
    }
    return o < sizeof buf ? buf : NULL;
}
#endif

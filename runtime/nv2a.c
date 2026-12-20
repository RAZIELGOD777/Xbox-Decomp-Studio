/* The NV2A's 3D engine (the "kelvin" class, 0x97): vertices come from arrays in memory, from the
 * command stream itself or one attribute at a time; a vertex program (or the fixed transform) turns
 * them into screen positions, colours and texture coordinates; primitives are assembled and
 * rasterized into the render target. Written from scratch from how the hardware behaves. */
#pragma GCC optimize("O2")
#pragma GCC target("sse2", "fpmath=sse")
#include "xbox.h"
#include <math.h>
#include <pthread.h>
#include <unistd.h>
#include <stdlib.h>
#include <string.h>

static inline volatile u32 *ram(u32 phys) { return hw_ram(phys); }
static inline float f32(u32 v) { float f; memcpy(&f, &v, 4); return f; }
static inline int ifloor(float x) { int i = (int)x; return (float)i > x ? i - 1 : i; }

/* ---- state */
static u32 arr_off[16], arr_fmt[16];           /* vertex arrays: SET_VERTEX_DATA_ARRAY_OFFSET/FORMAT */
static float attr[16][4];                      /* the current (immediate) value of each attribute */
static u32 prog[136][4], prog_load, prog_start, prog_word;
static float cnst[192][4];
static u32 cnst_load, cnst_word, exec_mode;
static float composite[16], vp_off[4], vp_scale[4];
static u32 prim;                               /* BEGIN_END: 0 none, 1 points … 10 polygon */
static u32 tris, verts, draws;
static int trace_verts = -1;

/* ---- the transformed vertex */
typedef struct { float pos[4], col[4], spec[4], tex[4][4]; } Vtx;
static Vtx last_vtx;            /* the last vertex transformed */

/* ---- vertex programs. An instruction is 4 words (the first unused): two units work on it, the
 * multiply-add unit (MAC: MOV MUL ADD MAD DP3 DPH DP4 DST MIN MAX SLT SGE ARL) on inputs A, B, C, and the
 * scalar unit (ILU: MOV RCP RCC RSQ EXP LOG LIT) on C. Each input is a temporary (r0-r11, r12 = the
 * position output), a vertex attribute (v0-v15) or a constant (c0-c191, optionally + a0.x), swizzled
 * and maybe negated. Results go to a temporary and to an output (o: position 0, colours 3/4, fog 5,
 * point size 6, back colours 7/8, texture coordinates 9-12) or a constant. */
#define BITS(w, lo, n) (((w) >> (lo)) & ((1u << (n)) - 1))
static void operand(const u32 *in, int which, float r[16][4], float v[16][4], float o[13][4], int a0, float out[4]) {
    u32 w1 = in[1], w2 = in[2], w3 = in[3], mux, ri, neg, sw;
    if (which == 0) { mux = BITS(w2, 26, 2); ri = BITS(w2, 28, 4); neg = BITS(w1, 8, 1); sw = BITS(w1, 0, 8); }
    else if (which == 1) { mux = BITS(w2, 11, 2); ri = BITS(w2, 13, 4); neg = BITS(w2, 25, 1); sw = BITS(w2, 17, 8); }
    else { mux = BITS(w3, 28, 2); ri = BITS(w2, 0, 2) << 2 | BITS(w3, 30, 2); neg = BITS(w2, 10, 1); sw = BITS(w2, 2, 8); }
    const float *src;
    static const float zero[4] = {0, 0, 0, 0};
    if (mux == 1) src = ri == 12 ? o[0] : ri < 12 ? r[ri] : zero;
    else if (mux == 2) src = v[BITS(w1, 9, 4)];
    else if (mux == 3) {
        int c = (int)BITS(w1, 13, 8) + (BITS(w3, 1, 1) ? a0 : 0);
        src = c >= 0 && c < 192 ? cnst[c] : zero;
    } else src = zero;
    for (int k = 0; k < 4; k++) {
        float x = src[(sw >> (6 - 2 * k)) & 3];
        out[k] = neg ? -x : x;
    }
}
static void run_program(float v[16][4], float o[13][4]) {
    float r[12][4];
    memset(r, 0, sizeof r);
    int a0 = 0;
    for (u32 pc = prog_start; pc < 136; pc++) {
        const u32 *in = prog[pc];
        u32 ilu = BITS(in[1], 25, 3), mac = BITS(in[1], 21, 4), w3 = in[3];
        float A[4], B[4], C[4], m[4] = {0, 0, 0, 0}, s[4] = {0, 0, 0, 0};
        operand(in, 0, r, v, o, a0, A);
        operand(in, 1, r, v, o, a0, B);
        operand(in, 2, r, v, o, a0, C);
        switch (mac) {
        case 1: memcpy(m, A, sizeof m); break;
        case 2: for (int k = 0; k < 4; k++) m[k] = A[k] * B[k]; break;
        case 3: for (int k = 0; k < 4; k++) m[k] = A[k] + C[k]; break;
        case 4: for (int k = 0; k < 4; k++) m[k] = A[k] * B[k] + C[k]; break;
        case 5: m[0] = m[1] = m[2] = m[3] = A[0] * B[0] + A[1] * B[1] + A[2] * B[2]; break;
        case 6: m[0] = m[1] = m[2] = m[3] = A[0] * B[0] + A[1] * B[1] + A[2] * B[2] + B[3]; break;
        case 7: m[0] = m[1] = m[2] = m[3] = A[0] * B[0] + A[1] * B[1] + A[2] * B[2] + A[3] * B[3]; break;
        case 8: m[0] = 1; m[1] = A[1] * B[1]; m[2] = A[2]; m[3] = B[3]; break;
        case 9: for (int k = 0; k < 4; k++) m[k] = A[k] < B[k] ? A[k] : B[k]; break;
        case 10: for (int k = 0; k < 4; k++) m[k] = A[k] > B[k] ? A[k] : B[k]; break;
        case 11: for (int k = 0; k < 4; k++) m[k] = A[k] < B[k] ? 1.0f : 0.0f; break;
        case 12: for (int k = 0; k < 4; k++) m[k] = A[k] >= B[k] ? 1.0f : 0.0f; break;
        case 13: a0 = (int)floorf(A[0] + 0.001f); break;
        }
        float x = C[0];
        switch (ilu) {
        case 1: memcpy(s, C, sizeof s); break;
        case 2: s[0] = s[1] = s[2] = s[3] = x == 0 ? 1e30f : 1.0f / x; break;
        case 3: { float y = x == 0 ? 1e30f : 1.0f / x;
                  if (y > 0) y = y < 5.42101e-20f ? 5.42101e-20f : y > 1.884467e19f ? 1.884467e19f : y;
                  else y = y > -5.42101e-20f ? -5.42101e-20f : y < -1.884467e19f ? -1.884467e19f : y;
                  s[0] = s[1] = s[2] = s[3] = y; break; }
        case 4: s[0] = s[1] = s[2] = s[3] = x == 0 ? 1e30f : 1.0f / sqrtf(fabsf(x)); break;
        case 5: { float f = floorf(x); s[0] = exp2f(f); s[1] = x - f; s[2] = exp2f(x); s[3] = 1; break; }
        case 6: { float a = fabsf(x);
                  if (a == 0) { s[0] = s[2] = -1e30f; s[1] = 1; }
                  else { int e; float mant = frexpf(a, &e); s[0] = (float)(e - 1); s[1] = mant * 2; s[2] = log2f(a); }
                  s[3] = 1; break; }
        case 7: { float d = C[0] > 0 ? C[0] : 0, sp = C[1] > 0 ? C[1] : 0, pw = C[3];
                  if (pw < -127.9961f) pw = -127.9961f;
                  if (pw > 127.9961f) pw = 127.9961f;
                  s[0] = 1; s[1] = d; s[2] = C[0] > 0 ? powf(sp, pw) : 0; s[3] = 1; break; }
        }
        u32 mac_mask = BITS(w3, 24, 4), ilu_mask = BITS(w3, 16, 4), o_mask = BITS(w3, 12, 4), out_r = BITS(w3, 20, 4);
        u32 orb = BITS(w3, 11, 1), addr = BITS(w3, 3, 8), omux = BITS(w3, 2, 1);
        /* temporaries */
        if (mac && mac != 13 && mac_mask && out_r <= 12) {
            float *d = out_r == 12 ? o[0] : r[out_r];
            for (int k = 0; k < 4; k++) if (mac_mask & (8 >> k)) d[k] = m[k];
        }
        if (ilu && ilu_mask) {
            u32 t = mac ? 1 : out_r;
            if (t <= 12) {
                float *d = t == 12 ? o[0] : r[t];
                for (int k = 0; k < 4; k++) if (ilu_mask & (8 >> k)) d[k] = s[k];
            }
        }
        /* the output or constant */
        if (o_mask && (omux ? ilu != 0 : (mac != 0 && mac != 13))) {
            const float *res = omux ? s : m;
            float *d = NULL;
            if (orb) { if (addr < 13) d = o[addr]; }
            else { int c = (int)addr + (BITS(w3, 1, 1) ? a0 : 0); if (c >= 0 && c < 192) d = cnst[c]; }
            if (d) for (int k = 0; k < 4; k++) if (o_mask & (8 >> k)) d[k] = res[k];
        }
        if (w3 & 1) break;                                  /* the final instruction */
    }
}

/* ---- vertex attributes from memory. Format: bits 0-3 type (0 bytes B,G,R,A; 1 signed shorts scaled
 * to ±1; 2 floats; 4 bytes R,G,B,A; 5 signed shorts as they are; 6 packed 11:11:10 normal), bits 4-7
 * the number of components (0: the array is off), bits 8-31 the stride */
static int attr_words(u32 fmt) {
    u32 type = fmt & 15, size = (fmt >> 4) & 15;
    switch (type) {
    case 0: case 4: case 6: return 1;
    case 1: case 5: return (int)(size + 1) / 2;
    default: return (int)size;
    }
}
static void decode_attr(u32 fmt, const volatile u8 *p, float out[4]) {
    u32 type = fmt & 15, size = (fmt >> 4) & 15;
    out[0] = out[1] = out[2] = 0; out[3] = 1;
    switch (type) {
    case 0: out[0] = p[2] / 255.0f; out[1] = p[1] / 255.0f; out[2] = p[0] / 255.0f; out[3] = p[3] / 255.0f; break;
    case 4: for (u32 k = 0; k < 4; k++) out[k] = p[k] / 255.0f; break;
    case 1: for (u32 k = 0; k < size && k < 4; k++) { int16_t s; memcpy(&s, (const void *)(p + 2 * k), 2); out[k] = s / 32767.0f; } break;
    case 5: for (u32 k = 0; k < size && k < 4; k++) { int16_t s; memcpy(&s, (const void *)(p + 2 * k), 2); out[k] = s; } break;
    case 6: { u32 w; memcpy(&w, (const void *)p, 4);
              out[0] = ((int32_t)(w << 21) >> 21) / 1023.0f; out[1] = ((int32_t)(w << 10) >> 21) / 1023.0f;
              out[2] = ((int32_t)w >> 22) / 511.0f; break; }
    default: for (u32 k = 0; k < size && k < 4; k++) { u32 w; memcpy(&w, (const void *)(p + 4 * k), 4); out[k] = f32(w); } break;
    }
}

/* ---- primitives */
static Vtx pv[3];                  /* the vertices a primitive is being built from */
static u32 nprim_v;                /* vertices since BEGIN */
static Target tgt;
static void raster(const Vtx *a, const Vtx *b, const Vtx *c);
static void emit(const Vtx *x) {
    u32 n = nprim_v++;
    switch (prim) {
    case 5:                                                   /* triangles */
        pv[n % 3] = *x;
        if (n % 3 == 2) raster(&pv[0], &pv[1], &pv[2]);
        break;
    case 6:                                                   /* triangle strip */
        if (n >= 2) { if (n & 1) raster(&pv[(n - 1) % 3], &pv[(n - 2) % 3], x); else raster(&pv[(n - 2) % 3], &pv[(n - 1) % 3], x); }
        pv[n % 3] = *x;
        break;
    case 7: case 10:                                          /* fan, polygon */
        if (n == 0) pv[0] = *x;
        else { if (n >= 2) raster(&pv[0], &pv[1], x); pv[1] = *x; }
        break;
    case 8:                                                   /* quads */
        if (n % 4 == 0) pv[0] = *x;
        else if (n % 4 == 1) pv[1] = *x;
        else if (n % 4 == 2) { raster(&pv[0], &pv[1], x); pv[2] = *x; }
        else raster(&pv[0], &pv[2], x);
        break;
    case 9:                                                   /* quad strip */
        if (n >= 2 && (n & 1)) { raster(&pv[0], &pv[1], x); raster(&pv[1], &pv[2], x); }
        if (n >= 2 && (n & 1)) { pv[0] = pv[2]; pv[1] = *x; }
        else if (n < 2) pv[n] = *x; else pv[2] = *x;
        break;
    default: break;                                           /* points and lines: not drawn yet */
    }
}

static void vertex(float in[16][4]) {
    float o[13][4];
    memset(o, 0, sizeof o);
    o[3][3] = o[4][3] = 1;
    o[9][3] = o[10][3] = o[11][3] = o[12][3] = 1;
    if ((exec_mode & 3) == 2) run_program(in, o);
    else {                                                    /* the fixed transform: position by the composite matrix */
        for (int j = 0; j < 4; j++)
            o[0][j] = in[0][0] * composite[4 * j] + in[0][1] * composite[4 * j + 1] + in[0][2] * composite[4 * j + 2] + in[0][3] * composite[4 * j + 3];   /* rows */
        if (o[0][3] != 0) { float w = 1.0f / o[0][3]; o[0][0] = o[0][0] * w + vp_off[0]; o[0][1] = o[0][1] * w + vp_off[1]; o[0][2] = o[0][2] * w + vp_off[2]; }
        memcpy(o[3], in[3], sizeof o[3]);
        memcpy(o[4], in[4], sizeof o[4]);
        for (int t = 0; t < 4; t++) memcpy(o[9 + t], in[9 + t], sizeof o[9]);
    }
    Vtx x;
    memcpy(x.pos, o[0], sizeof x.pos);
    x.pos[0] *= (float)tgt.ax; x.pos[1] *= (float)tgt.ay;    /* anti-aliased surfaces: samples, not pixels */
    memcpy(x.col, o[3], sizeof x.col);
    memcpy(x.spec, o[4], sizeof x.spec);
    for (int t = 0; t < 4; t++) memcpy(x.tex[t], o[9 + t], sizeof x.tex[t]);
    verts++;
    last_vtx = x;
    static int vskip = -1;
    if (vskip < 0) vskip = getenv("XR_TRACE_VERTS_SKIP") ? atoi(getenv("XR_TRACE_VERTS_SKIP")) : 0;
    if (trace_verts > 0 && vskip > 0) vskip--;
    else if (trace_verts > 0) {
        trace_verts--;
        rt_log("nv2a: vertex (%s, prim %u) in v0 %.2f %.2f %.2f %.2f v3 %.2f %.2f %.2f %.2f -> pos %.2f %.2f %.4f %.3f col %.2f %.2f %.2f %.2f",
               (exec_mode & 3) == 2 ? "program" : "fixed", prim, in[0][0], in[0][1], in[0][2], in[0][3], in[3][0], in[3][1], in[3][2], in[3][3],
               x.pos[0], x.pos[1], x.pos[2], x.pos[3], x.col[0], x.col[1], x.col[2], x.col[3]);
        if ((exec_mode & 3) != 2) rt_log("   composite %.3g %.3g %.3g %.3g / %.3g %.3g %.3g %.3g / %.3g %.3g %.3g %.3g / %.3g %.3g %.3g %.3g; viewport offset %.3g %.3g %.3g %.3g",
               composite[0], composite[1], composite[2], composite[3], composite[4], composite[5], composite[6], composite[7],
               composite[8], composite[9], composite[10], composite[11], composite[12], composite[13], composite[14], composite[15], vp_off[0], vp_off[1], vp_off[2], vp_off[3]);
    }
    emit(&x);
}

/* indexed draws use vertices again: the last few transformed ones are kept (cleared at BEGIN) */
static struct { u32 index; int valid; Vtx v; } vcache[32];
static int vcache_on;
static void array_vertex(u32 index) {
    if (vcache_on) {
        int k = index & 31;
        if (vcache[k].valid && vcache[k].index == index) { verts++; emit(&vcache[k].v); return; }
    }
    float in[16][4];
    memcpy(in, attr, sizeof in);
    for (int i = 0; i < 16; i++) {
        u32 f = arr_fmt[i];
        if (!((f >> 4) & 15)) continue;
        u32 base = gpu_dma_base((arr_off[i] & 0x80000000u) ? 0x1A0 : 0x19C) + (arr_off[i] & 0x7FFFFFFFu);
        decode_attr(f, (const volatile u8 *)ram(base + index * (f >> 8)), in[i]);
    }
    vertex(in);
    if (vcache_on) { int k = index & 31; vcache[k].index = index; vcache[k].valid = 1; vcache[k].v = last_vtx; }
}

/* INLINE_ARRAY: the vertices' attributes straight from the command stream, packed */
static u32 inl[64], ninl;
static void inline_word(u32 w) {
    int need = 0;
    for (int i = 0; i < 16; i++) if ((arr_fmt[i] >> 4) & 15) need += attr_words(arr_fmt[i]);
    if (!need || need > 64) return;
    inl[ninl++] = w;
    if ((int)ninl < need) return;
    float in[16][4];
    memcpy(in, attr, sizeof in);
    u32 at = 0;
    for (int i = 0; i < 16; i++) {
        u32 f = arr_fmt[i];
        if (!((f >> 4) & 15)) continue;
        decode_attr(f, (const volatile u8 *)&inl[at], in[i]);
        at += (u32)attr_words(f);
    }
    ninl = 0;
    vertex(in);
}

/* ---- textures. Each of the 4 stages (methods 0x1B00 + 64·i): offset; format (bits 0-1 which DMA
 * object, 4-7 dimensions, 8-15 colour format, 20-23 / 24-27 log2 of width / height); address modes;
 * control (bit 30 on); pitch (linear textures); filter; size (linear textures); palette. Swizzled
 * textures keep texels in Morton order (x and y bits interleaved) and take coordinates 0…1; linear
 * ("image") ones are rows, addressed in texels. */
static u32 tex_reg[4][9];
enum { T_OFF, T_FMT, T_ADDR, T_CTL0, T_CTL1, T_FILT, T_UNUSED, T_RECT, T_PAL };
typedef struct {
    int on, w, h, fmt, swz, bpp, wrapu, wrapv;
    u32 base, pitch, pal;
    u32 *mx, *my;                 /* swizzled: each x's and y's bits spread to their Morton places */
    const u32 *px;                /* decoded to A8R8G8B8, rows of w */
    int norm;                     /* coordinates 0…1 (swizzled, compressed), not texels */
} Tex;
static Tex tex[4];
static u32 tex_unknown[256];
static inline u32 morton(u32 x, u32 y, u32 w, u32 h) {
    u32 o = 0, bit = 0;
    for (u32 m = 1; m < w || m < h; m <<= 1) {
        if (m < w) { o |= (x & m) ? 1u << bit : 0; bit++; }
        if (m < h) { o |= (y & m) ? 1u << bit : 0; bit++; }
    }
    return o;
}
static void tex_setup(void) {
    for (int i = 0; i < 4; i++) {
        Tex *t = &tex[i];
        u32 *r = tex_reg[i];
        t->on = (r[T_CTL0] >> 30) & 1;
        if (!t->on) continue;
        u32 f = r[T_FMT];
        t->fmt = (f >> 8) & 0xFF;
        t->base = gpu_dma_base((f & 3) == 2 ? 0x188 : 0x184) + r[T_OFF];
        t->pal = gpu_dma_base((r[T_PAL] & 3) == 2 ? 0x188 : 0x184) + (r[T_PAL] & ~63u);
        t->wrapu = r[T_ADDR] & 15;
        t->wrapv = (r[T_ADDR] >> 8) & 15;
        static const signed char kind[64] = {   /* bytes per texel; 0: compressed; -1: linear (image) of n bytes is -n */
            1, 1, 2, 2, 2, 2, 4, 4, 0, 0, 0, 1, 0, 0, 0, 0,  -2, -2, -4, -1, 0, 0, 0, 0, 0, 1, 2, -1, -2, -2, -4, -1,
            -2, 0, 0, 0, -2, -2, 2, 2, 2, 0, 0, 0, 0, 0, 0, 0,  -4, 0, 0, 0, 0, 0, 0, 0, 0, 0, 4, 4, 4, 0, -4, -4};
        int k = t->fmt < 64 ? kind[t->fmt] : 0;
        int dxt = t->fmt == 0x0C || t->fmt == 0x0E || t->fmt == 0x0F;
        if (k > 0 || dxt) {
            t->swz = !dxt;
            t->w = 1 << ((f >> 20) & 15);
            t->h = 1 << ((f >> 24) & 15);
            t->bpp = k;
        } else if (k < 0) {
            t->swz = 0;
            t->bpp = -k;
            t->w = (int)(r[T_RECT] >> 16);
            t->h = (int)(r[T_RECT] & 0xFFFF);
            t->pitch = r[T_CTL1] >> 16;
        } else {
            if (!tex_unknown[t->fmt]++) rt_log("nv2a: texture format %02X not known yet", t->fmt);
            t->on = 0;
        }
        if (t->w <= 0 || t->h <= 0 || t->w > 4096 || t->h > 4096) t->on = 0;
        if (getenv("XR_TRACE_TEX")) { static u32 seen[512]; static int ns; u32 key = (u32)t->fmt << 24 ^ (u32)t->w << 12 ^ (u32)t->h ^ t->base * 7; int k;
            for (k = 0; k < ns && seen[k] != key; k++) ;
            if (k == ns && ns < 512) { seen[ns++] = key; rt_log("nv2a: texture %d: format %02X %dx%d %s pitch %u at %08X", i, t->fmt, t->w, t->h, t->swz ? "swizzled" : "linear", t->pitch, t->base);
                if (t->fmt == 0x06 && t->w <= 256) {   /* small 32-bit textures (colour ramps): the first texels as stored */
                    const u32 *px = (const u32 *)ram(t->base); char b[400]; int o = 0;
                    for (int q = 0; q < 12 && q < t->w * t->h; q++) o += snprintf(b + o, sizeof b - o, " %08X", px[q]);
                    rt_log("nv2a:   first texels:%s", b);
                } } }
        t->norm = t->swz || dxt;
        if (t->on && t->swz) {
            static u32 tabs[4][2][4096], tw[4], th[4];
            t->mx = tabs[i][0]; t->my = tabs[i][1];
            if (tw[i] != (u32)t->w || th[i] != (u32)t->h) {
                for (int x = 0; x < t->w; x++) t->mx[x] = morton((u32)x, 0, (u32)t->w, (u32)t->h);
                for (int y = 0; y < t->h; y++) t->my[y] = morton(0, (u32)y, (u32)t->w, (u32)t->h);
                tw[i] = (u32)t->w; th[i] = (u32)t->h;
            }
        }
    }
}
static inline u32 c565(u32 c) { return 0xFF000000u | ((c >> 11) & 31) * 255 / 31 << 16 | ((c >> 5) & 63) * 255 / 63 << 8 | (c & 31) * 255 / 31; }
/* the texel at (x, y) as A8R8G8B8 */
static u32 texel(const Tex *t, int x, int y) {
    const volatile u8 *p;
    if (t->fmt == 0x0C || t->fmt == 0x0E || t->fmt == 0x0F) {       /* DXT1 / DXT3 / DXT5: 4×4 blocks */
        int bs = t->fmt == 0x0C ? 8 : 16;
        p = (const volatile u8 *)ram(t->base + ((y >> 2) * ((t->w + 3) >> 2) + (x >> 2)) * bs);
        const volatile u8 *cb = p + (bs - 8);
        u32 c0 = cb[0] | cb[1] << 8, c1 = cb[2] | cb[3] << 8, bits = cb[4] | cb[5] << 8 | cb[6] << 16 | (u32)cb[7] << 24;
        int i = (y & 3) * 4 + (x & 3), sel = (bits >> (2 * i)) & 3;
        u32 a = c565(c0), b = c565(c1), col;
        if (sel == 0) col = a;
        else if (sel == 1) col = b;
        else if (c0 > c1 || bs == 16) {
            int w0 = sel == 2 ? 2 : 1, w1 = 3 - w0;
            col = 0xFF000000u;
            for (int s = 0; s < 24; s += 8) col |= (((a >> s) & 255) * w0 + ((b >> s) & 255) * w1) / 3 << s;
        } else if (sel == 2) {
            col = 0xFF000000u;
            for (int s = 0; s < 24; s += 8) col |= (((a >> s) & 255) + ((b >> s) & 255)) / 2 << s;
        } else col = 0;                                              /* DXT1: transparent black */
        if (t->fmt == 0x0E) {                                        /* explicit 4-bit alpha */
            u32 al = (p[i / 2] >> ((i & 1) * 4)) & 15;
            col = (col & 0xFFFFFF) | (al * 17) << 24;
        } else if (t->fmt == 0x0F) {                                 /* interpolated alpha */
            u32 a0 = p[0], a1 = p[1];
            u64 ab = 0;
            for (int k = 0; k < 6; k++) ab |= (u64)p[2 + k] << (8 * k);
            u32 s = (u32)(ab >> (3 * i)) & 7, al;
            if (s == 0) al = a0;
            else if (s == 1) al = a1;
            else if (a0 > a1) al = (a0 * (8 - s) + a1 * (s - 1)) / 7;
            else if (s == 6) al = 0;
            else if (s == 7) al = 255;
            else al = (a0 * (6 - s) + a1 * (s - 1)) / 5;
            col = (col & 0xFFFFFF) | al << 24;
        }
        return col;
    }
    if (t->fmt == 0x24 || t->fmt == 0x25) {                        /* YUV: two texels share U and V */
        const volatile u8 *q = (const volatile u8 *)ram(t->base + (u32)y * t->pitch + (u32)(x & ~1) * 2);
        int Y, U, V;
        if (t->fmt == 0x24) { Y = q[(x & 1) * 2]; U = q[1]; V = q[3]; }      /* Y0 U Y1 V */
        else { Y = q[1 + (x & 1) * 2]; U = q[0]; V = q[2]; }                 /* U Y0 V Y1 */
        int c = (Y - 16) * 298, d = U - 128, e = V - 128;
        int r = (c + 409 * e + 128) >> 8, g = (c - 100 * d - 208 * e + 128) >> 8, b = (c + 516 * d + 128) >> 8;
        r = r < 0 ? 0 : r > 255 ? 255 : r; g = g < 0 ? 0 : g > 255 ? 255 : g; b = b < 0 ? 0 : b > 255 ? 255 : b;
        return 0xFF000000u | (u32)r << 16 | (u32)g << 8 | (u32)b;
    }
    u32 off = t->swz ? (t->mx[x] | t->my[y]) * (u32)t->bpp : (u32)y * t->pitch + (u32)x * (u32)t->bpp;
    p = (const volatile u8 *)ram(t->base + off);
    u32 v = t->bpp == 4 ? (p[0] | p[1] << 8 | p[2] << 16 | (u32)p[3] << 24) : t->bpp == 2 ? (u32)(p[0] | p[1] << 8) : p[0];
    switch (t->fmt) {
    case 0x00: case 0x13: return 0xFF000000u | v * 0x010101u;                         /* Y8 */
    case 0x01: case 0x1B: return v << 24 | v * 0x010101u;                             /* AY8 */
    case 0x02: case 0x10: return ((v & 0x8000) ? 0xFF000000u : 0) | ((v >> 10) & 31) * 255 / 31 << 16 | ((v >> 5) & 31) * 255 / 31 << 8 | (v & 31) * 255 / 31;
    case 0x03: case 0x1C: return 0xFF000000u | ((v >> 10) & 31) * 255 / 31 << 16 | ((v >> 5) & 31) * 255 / 31 << 8 | (v & 31) * 255 / 31;
    case 0x04: case 0x1D: return ((v >> 12) & 15) * 17 << 24 | ((v >> 8) & 15) * 17 << 16 | ((v >> 4) & 15) * 17 << 8 | (v & 15) * 17;
    case 0x05: case 0x11: return c565(v);
    case 0x06: case 0x12: return v;
    case 0x07: case 0x1E: return v | 0xFF000000u;
    case 0x0B: { const volatile u8 *q = (const volatile u8 *)ram(t->pal + v * 4); return q[0] | q[1] << 8 | q[2] << 16 | (u32)q[3] << 24; }
    case 0x19: case 0x1F: return v << 24 | 0xFFFFFF;                                   /* A8 */
    case 0x1A: case 0x20: return (v >> 8) << 24 | (v & 255) * 0x010101u;               /* A8Y8 */
    case 0x3A: case 0x3F: return (v & 0xFF00FF00u) | (v & 255) << 16 | ((v >> 16) & 255);   /* A8B8G8R8 */
    case 0x3B: return (v & 255) << 24 | v >> 8;                                         /* B8G8R8A8 */
    case 0x3C: return (v >> 24) << 24 | (v & 0xFF) << 16 | ((v >> 8) & 255) << 8 | ((v >> 16) & 255);   /* R8G8B8A8 */
    case 0x28: return 0xFF000000u | (v & 0xFF00) | ((v & 255) << 0);                   /* G8B8 */
    default: return v;
    }
}
/* textures decoded once a frame (games change them between frames): a hash of decoded copies in an
 * arena that empties at every flip */
static void dxt_decode(const Tex *t, u32 *px);
static int queued_target_overlaps(u32 base, u32 size);
#define ARENA (48u << 20)
static u32 *arena;
static u32 arena_used, decoded;
static struct { u32 base, fmt, w, h, pitch, pal; const u32 *px; } dcache[512];
void nv2a_flush(void);
void nv2a_frame(void) {
    nv2a_flush();
    arena_used = 0;
    memset(dcache, 0, sizeof dcache);
}
static const u32 *decode(Tex *t) {
    u32 key = (t->base * 2654435761u ^ (u32)t->fmt * 40503u ^ (u32)t->w * 97u ^ (u32)t->h) & 511;
    for (u32 probe = 0; probe < 8; probe++) {
        u32 k = (key + probe) & 511;
        if (dcache[k].px && dcache[k].base == t->base && dcache[k].fmt == (u32)t->fmt && dcache[k].w == (u32)t->w &&
            dcache[k].h == (u32)t->h && dcache[k].pitch == t->pitch && dcache[k].pal == t->pal) return dcache[k].px;
        if (!dcache[k].px) { key = k; goto fresh; }
    }
    nv2a_frame();                                             /* the table is full: start again */
fresh:;
    u32 n = (u32)t->w * (u32)t->h;
    if (queued_target_overlaps(t->base, n * 4)) nv2a_flush();      /* drawn into, then used: draw first */
    if (!arena) arena = malloc(ARENA);
    if (!arena || n > ARENA / 4) return NULL;
    if (arena_used + n > ARENA / 4) { nv2a_frame(); }
    u32 *px = arena + arena_used;
    arena_used += n;
    if (t->fmt == 0x0C || t->fmt == 0x0E || t->fmt == 0x0F) dxt_decode(t, px);
    else if (t->swz && t->bpp == 4 && (t->fmt == 0x06 || t->fmt == 0x07)) {     /* the common case, straight */
        const u32 *src = (const u32 *)hw_ram(t->base);
        u32 or = t->fmt == 0x07 ? 0xFF000000u : 0;
        for (int y = 0; y < t->h; y++) for (int x = 0; x < t->w; x++) px[y * t->w + x] = src[t->mx[x] | t->my[y]] | or;
    } else for (int y = 0; y < t->h; y++) for (int x = 0; x < t->w; x++) px[y * t->w + x] = texel(t, x, y);
    dcache[key].base = t->base; dcache[key].fmt = (u32)t->fmt; dcache[key].w = (u32)t->w; dcache[key].h = (u32)t->h;
    dcache[key].pitch = t->pitch; dcache[key].pal = t->pal; dcache[key].px = px;
    decoded++;
    return px;
}
/* DXT1/3/5, a 4×4 block at a time */
static void dxt_decode(const Tex *t, u32 *px) {
    int bs = t->fmt == 0x0C ? 8 : 16, bw = (t->w + 3) >> 2, bh = (t->h + 3) >> 2;
    const u8 *base = (const u8 *)hw_ram(t->base);
    for (int by = 0; by < bh; by++)
        for (int bx = 0; bx < bw; bx++) {
            const u8 *p = base + (by * bw + bx) * bs, *cb = p + (bs - 8);
            u32 c0 = cb[0] | cb[1] << 8, c1 = cb[2] | cb[3] << 8, bits = cb[4] | cb[5] << 8 | cb[6] << 16 | (u32)cb[7] << 24;
            u32 pal[4], a = c565(c0), b = c565(c1);
            pal[0] = a; pal[1] = b;
            if (c0 > c1 || bs == 16) {
                pal[2] = pal[3] = 0xFF000000u;
                for (int sh = 0; sh < 24; sh += 8) {
                    u32 x = (a >> sh) & 255, y = (b >> sh) & 255;
                    pal[2] |= ((2 * x + y) / 3) << sh; pal[3] |= ((x + 2 * y) / 3) << sh;
                }
            } else {
                pal[2] = 0xFF000000u;
                for (int sh = 0; sh < 24; sh += 8) pal[2] |= ((((a >> sh) & 255) + ((b >> sh) & 255)) / 2) << sh;
                pal[3] = 0;
            }
            u32 al[8] = {0};
            u64 ab = 0;
            if (t->fmt == 0x0F) {
                u32 a0 = p[0], a1 = p[1];
                al[0] = a0; al[1] = a1;
                for (int k = 2; k < 8; k++) al[k] = a0 > a1 ? (a0 * (8 - k) + a1 * (k - 1)) / 7 : k == 6 ? 0 : k == 7 ? 255 : (a0 * (6 - k) + a1 * (k - 1)) / 5;
                for (int k = 0; k < 6; k++) ab |= (u64)p[2 + k] << (8 * k);
            }
            for (int i = 0; i < 16; i++) {
                int x = bx * 4 + (i & 3), y = by * 4 + (i >> 2);
                if (x >= t->w || y >= t->h) continue;
                u32 c = pal[(bits >> (2 * i)) & 3];
                if (t->fmt == 0x0E) c = (c & 0xFFFFFF) | (((p[i / 2] >> ((i & 1) * 4)) & 15) * 17) << 24;
                else if (t->fmt == 0x0F) c = (c & 0xFFFFFF) | al[(ab >> (3 * i)) & 7] << 24;
                px[y * t->w + x] = c;
            }
        }
}
static inline int wrap(int i, int n, int mode) {
    if (mode <= 1) return (n & (n - 1)) ? ((i % n) + n) % n : i & (n - 1);   /* repeat */
    if (mode == 2) { int p = ((i % (2 * n)) + 2 * n) % (2 * n); return p < n ? p : 2 * n - 1 - p; }   /* mirror */
    return i < 0 ? 0 : i >= n ? n - 1 : i;                       /* clamp */
}
/* sample with bilinear filtering; s, t in 0…1 (swizzled, compressed) or texels (linear) */
static inline void sample(const Tex *t, float s, float tt, float out[4]) {
    float x = t->norm ? s * t->w : s, y = t->norm ? tt * t->h : tt;
    x -= 0.5f; y -= 0.5f;
    int x0 = ifloor(x), y0 = ifloor(y);
    float fx = x - x0, fy = y - y0;
    int xa = wrap(x0, t->w, t->wrapu), xb = wrap(x0 + 1, t->w, t->wrapu), ya = wrap(y0, t->h, t->wrapv), yb = wrap(y0 + 1, t->h, t->wrapv);
    const u32 *px = t->px;
    u32 c0 = px[ya * t->w + xa], c1 = px[ya * t->w + xb], c2 = px[yb * t->w + xa], c3 = px[yb * t->w + xb];
    float w0 = (1 - fx) * (1 - fy), w1 = fx * (1 - fy), w2 = (1 - fx) * fy, w3 = fx * fy;
    for (int k = 0; k < 4; k++) {
        int sh = k == 3 ? 24 : 16 - 8 * k;                       /* r, g, b, a */
        out[k] = (((c0 >> sh) & 255) * w0 + ((c1 >> sh) & 255) * w1 + ((c2 >> sh) & 255) * w2 + ((c3 >> sh) & 255) * w3) * (1.0f / 255);
    }
}

/* ---- the pixel pipeline's fixed parts: alpha test (0x0300 on, 0x033C function, 0x0340 reference),
 * blending (0x0304 on, 0x0344 / 0x0348 source / destination factor, 0x034C constant colour,
 * 0x0350 equation), colour mask (0x0358); the functions and factors are OpenGL's numbers */
static u32 alpha_test, alpha_func = 0x207, alpha_ref, blend_on, blend_src = 1, blend_dst = 0, blend_col, blend_eq = 0x8006, color_mask = 0x01010101;
static u32 depth_test, depth_func = 0x201, depth_write = 1;
/* the register combiners: per general stage, colour and alpha input words (A B C D, 8 bits each),
 * output words, two constant colours; the control word (stages, mux bit, per-stage constants); the
 * final combiner's two words and constants; fog colour; the texture stages' modes (5 bits each) */
static u32 cc_in[8], ca_in[8], cc_out[8], ca_out[8], cf0[8], cf1[8], comb_ctl, fin0, fin1, fin_c[2], fog_col, shader_prog, comb_seen;
/* what a draw's pixels need, kept with its triangles until they are drawn */
typedef struct {
    Target tgt;
    Tex tex[4];
    u32 alpha_test, alpha_func, alpha_ref, blend_on, blend_src, blend_dst, blend_col, blend_eq, color_mask;
    u32 depth_test, depth_func, depth_write;
    u32 simple, comb, cc_in[8], ca_in[8], cc_out[8], ca_out[8], cf0[8], cf1[8], comb_ctl, fin0, fin1, fin_c[2], fog_col, shader_prog;
    const u32 *smx, *smy;          /* swizzled target: Morton tables */
} PixState;
static inline int compare(u32 func, float a, float b) {
    switch (func & 7) {
    case 0: return 0; case 1: return a < b; case 2: return a == b; case 3: return a <= b;
    case 4: return a > b; case 5: return a != b; case 6: return a >= b; default: return 1;
    }
}
static inline float factor(const PixState *ps, u32 f, int k, const float *s, const float *d) {
    switch (f) {
    case 0: return 0; case 1: return 1;
    case 0x300: return s[k]; case 0x301: return 1 - s[k];
    case 0x302: return s[3]; case 0x303: return 1 - s[3];
    case 0x304: return d[3]; case 0x305: return 1 - d[3];
    case 0x306: return d[k]; case 0x307: return 1 - d[k];
    case 0x308: return k == 3 ? 1 : fminf(s[3], 1 - d[3]);
    case 0x8001: return ((ps->blend_col >> (k == 3 ? 24 : 16 - 8 * k)) & 255) / 255.0f;
    case 0x8002: return 1 - ((ps->blend_col >> (k == 3 ? 24 : 16 - 8 * k)) & 255) / 255.0f;
    case 0x8003: return (ps->blend_col >> 24) / 255.0f;
    case 0x8004: return 1 - (ps->blend_col >> 24) / 255.0f;
    default: return 1;
    }
}

/* ---- rasterizing: each pixel of a triangle gets its colour (vertex colour × texture 0, as a
 * stand-in for the register combiners), tested and blended into the render target. Triangles are
 * queued and drawn by several threads at once, each taking its own bands of rows, in order. */
void gpu_target(Target *t);
static inline float clampf(float x) { return x < 0 ? 0 : x > 1 ? 1 : x; }
static inline float mn3(float a, float b, float c) { float m = a < b ? a : b; return m < c ? m : c; }
static inline float mx3(float a, float b, float c) { float m = a > b ? a : b; return m > c ? m : c; }
#define NA 25                                  /* interpolated: colour 4, specular 4, 4 × texture 4, q */
/* ---- the register combiners, per pixel. Registers: 0 zero, 1/2 the constant colours, 3 fog, 4/5
 * the vertex colours, 8-11 the textures, 12/13 spare 0/1; the final combiner also has 14 (spare 0 +
 * colour 1) and 15 (E × F). An input is a register's colour or alpha (bit 4), mapped (bits 5-7). */
static inline float cmap(float x, u32 m) {
    switch (m) {
    case 0: return x < 0 ? 0 : x;                               /* unsigned */
    case 1: return 1 - clampf(x);                               /* unsigned, inverted */
    case 2: return 2 * (x < 0 ? 0 : x) - 1;                     /* expand */
    case 3: return 1 - 2 * (x < 0 ? 0 : x);                     /* expand, negated */
    case 4: return (x < 0 ? 0 : x) - 0.5f;                      /* half bias */
    case 5: return 0.5f - (x < 0 ? 0 : x);
    case 6: return x;                                           /* signed */
    default: return -x;
    }
}
static inline void in_rgb(float r[16][4], u32 b, float o[3]) {
    const float *g = r[b & 15];
    for (int k = 0; k < 3; k++) o[k] = cmap((b & 16) ? g[3] : g[k], (b >> 5) & 7);
}
static inline float in_a(float r[16][4], u32 b) { const float *g = r[b & 15]; return cmap((b & 16) ? g[3] : g[2], (b >> 5) & 7); }
static inline void unpack(u32 c, float o[4]) { o[0] = ((c >> 16) & 255) / 255.0f; o[1] = ((c >> 8) & 255) / 255.0f; o[2] = (c & 255) / 255.0f; o[3] = (c >> 24) / 255.0f; }
static inline float cop(float x, u32 op) {
    switch (op) {
    case 1: x -= 0.5f; break;
    case 2: x *= 2; break;
    case 3: x = 2 * (x - 0.5f); break;
    case 4: x *= 4; break;
    case 6: x *= 0.5f; break;
    }
    return x < -1 ? -1 : x > 1 ? 1 : x;
}
static void combine(const PixState *ps, float r[16][4], float out[4]) {
    u32 n = ps->comb_ctl & 0xFF;
    if (n > 8) n = 8;
    for (u32 st = 0; st < n; st++) {
        unpack(ps->cf0[(ps->comb_ctl & 0x1000) ? st : 0], r[1]);
        unpack(ps->cf1[(ps->comb_ctl & 0x10000) ? st : 0], r[2]);
        u32 ci = ps->cc_in[st], co = ps->cc_out[st], ai = ps->ca_in[st], ao = ps->ca_out[st];
        float A[3], B[3], C[3], D[3], ab[3], cd[3], sum[3];
        in_rgb(r, ci >> 24, A); in_rgb(r, ci >> 16, B); in_rgb(r, ci >> 8, C); in_rgb(r, ci, D);
        if (co & 0x2000) { float d = A[0] * B[0] + A[1] * B[1] + A[2] * B[2]; ab[0] = ab[1] = ab[2] = d; }
        else for (int k = 0; k < 3; k++) ab[k] = A[k] * B[k];
        if (co & 0x1000) { float d = C[0] * D[0] + C[1] * D[1] + C[2] * D[2]; cd[0] = cd[1] = cd[2] = d; }
        else for (int k = 0; k < 3; k++) cd[k] = C[k] * D[k];
        int mux = (ps->comb_ctl & 0x100) ? r[12][3] >= 0.5f : ((int)(r[12][3] * 255 + 0.5f) & 1);
        for (int k = 0; k < 3; k++) sum[k] = (co & 0x4000) ? (mux ? cd[k] : ab[k]) : ab[k] + cd[k];
        u32 op = (co >> 15) & 7;
        float aA = in_a(r, ai >> 24), aB = in_a(r, ai >> 16), aC = in_a(r, ai >> 8), aD = in_a(r, ai);
        float aab = aA * aB, acd = aC * aD, asum = (ao & 0x4000) ? (mux ? acd : aab) : aab + acd;
        u32 aop = (ao >> 15) & 7;
        /* write: colour parts, then alpha parts (all from the values before this stage) */
        float res[3][3] = {{0}}, ares[3];
        for (int k = 0; k < 3; k++) { res[0][k] = cop(ab[k], op); res[1][k] = cop(cd[k], op); res[2][k] = cop(sum[k], op); }
        ares[0] = cop(aab, aop); ares[1] = cop(acd, aop); ares[2] = cop(asum, aop);
        u32 cd_dst = co & 15, ab_dst = (co >> 4) & 15, sum_dst = (co >> 8) & 15;
        if (ab_dst) memcpy(r[ab_dst], res[0], sizeof res[0]);
        if (cd_dst) memcpy(r[cd_dst], res[1], sizeof res[1]);
        if (sum_dst) memcpy(r[sum_dst], res[2], sizeof res[2]);
        u32 acd_dst = ao & 15, aab_dst = (ao >> 4) & 15, asum_dst = (ao >> 8) & 15;
        if (aab_dst) r[aab_dst][3] = ares[0];
        if (acd_dst) r[acd_dst][3] = ares[1];
        if (asum_dst) r[asum_dst][3] = ares[2];
        if ((co & 0x80000) && ab_dst) r[ab_dst][3] = res[0][2];        /* blue to alpha */
        if ((co & 0x40000) && cd_dst) r[cd_dst][3] = res[1][2];
    }
    /* the final combiner: A·B + (1 − A)·C + D, alpha G */
    unpack(ps->fin_c[0], r[1]);
    unpack(ps->fin_c[1], r[2]);
    float E[3], F[3];
    in_rgb(r, ps->fin1 >> 24, E); in_rgb(r, ps->fin1 >> 16, F);
    for (int k = 0; k < 3; k++) { r[15][k] = E[k] * F[k]; r[14][k] = clampf(r[12][k] + r[5][k]); }
    r[14][3] = r[12][3]; r[15][3] = 0;
    for (int k = 0; k < 16; k++) for (int c = 0; c < 4; c++) if (k != 0) r[k][c] = r[k][c];
    float A[3], B[3], C[3], D[3];
    in_rgb(r, ps->fin0 >> 24, A); in_rgb(r, ps->fin0 >> 16, B); in_rgb(r, ps->fin0 >> 8, C); in_rgb(r, ps->fin0, D);
    for (int k = 0; k < 3; k++) {
        float a = clampf(A[k]);
        out[k] = clampf(a * clampf(B[k]) + (1 - a) * clampf(C[k]) + clampf(D[k]));
    }
    out[3] = clampf(in_a(r, ps->fin1 >> 8));
}
#define BAND 4                                 /* rows a band */
static void raster_one(const PixState *ps, const Vtx *a, const Vtx *b, const Vtx *c, int part, int parts) {
    const Target *tg = &ps->tgt;
    float x0 = a->pos[0], y0 = a->pos[1], x1 = b->pos[0], y1 = b->pos[1], x2 = c->pos[0], y2 = c->pos[1];
    float area = (x1 - x0) * (y2 - y0) - (x2 - x0) * (y1 - y0);
    int minx = ifloor(mn3(x0, x1, x2)), maxx = ifloor(mx3(x0, x1, x2)) + 1;
    int miny = ifloor(mn3(y0, y1, y2)), maxy = ifloor(mx3(y0, y1, y2)) + 1;
    if (minx < (int)tg->x0) minx = (int)tg->x0;
    if (miny < (int)tg->y0) miny = (int)tg->y0;
    if (maxx > (int)(tg->x0 + tg->w)) maxx = (int)(tg->x0 + tg->w);
    if (maxy > (int)(tg->y0 + tg->h)) maxy = (int)(tg->y0 + tg->h);
    if (minx >= maxx || miny >= maxy) return;
    /* this thread's first row */
    int y = miny;
    while (((y / BAND) % parts) != part) { y++; if (y >= maxy) return; }
    float inv = 1.0f / area;
    float e0 = (x1 * y2 - x2 * y1) * inv, dx0 = (y1 - y2) * inv, dy0 = (x2 - x1) * inv;
    float e1 = (x2 * y0 - x0 * y2) * inv, dx1 = (y2 - y0) * inv, dy1 = (x0 - x2) * inv;
    float e2 = 1 - e0 - e1, dx2 = -dx0 - dx1, dy2 = -dy0 - dy1;
    /* attributes, divided by w for perspective (q = 1/w), interpolated linearly, then multiplied back */
    const Vtx *v[3] = {a, b, c};
    int comb = ps->comb && !ps->simple, t0 = ps->tex[0].on && ps->simple != 1;
    int na = comb ? 24 : ps->simple >= 2 ? 12 : t0 ? 10 : 4;
    float at[3][NA];
    for (int i = 0; i < 3; i++) {
        float w = v[i]->pos[3], q = (w > 1e-6f && isfinite(w)) ? 1.0f / w : 1.0f;
        for (int k = 0; k < 4; k++) { at[i][k] = v[i]->col[k] * q; at[i][4 + k] = v[i]->spec[k] * q; }
        for (int t = 0; t < 4; t++) for (int k = 0; k < 4; k++) at[i][8 + 4 * t + k] = v[i]->tex[t][k] * q;
        at[i][24] = q;
    }
    float g0[NA], gx[NA], gy[NA];
    for (int k = 0; k < NA; k++) {
        if (k >= na && k < 24) continue;
        if (!comb && k >= 4 && k < 8) continue;
        float A = at[0][k], B = at[1][k] - A, C = at[2][k] - A;
        g0[k] = A + e1 * B + e2 * C; gx[k] = dx1 * B + dx2 * C; gy[k] = dy1 * B + dy2 * C;
    }
    float zg0, zgx, zgy;
    {   float A = a->pos[2], B = b->pos[2] - A, C = c->pos[2] - A;
        zg0 = A + e1 * B + e2 * C; zgx = dx1 * B + dx2 * C; zgy = dy1 * B + dy2 * C; }
    const float eps = -1e-5f;
    for (; y < maxy; y++) {
        if (((y / BAND) % parts) != part) { y += BAND * (parts - 1) - 1; continue; }   /* the others' bands */
        float py = y + 0.5f;
        float lo = (float)minx, hi = (float)maxx;
        float ws[3] = {e0 + dy0 * py, e1 + dy1 * py, e2 + dy2 * py}, ds[3] = {dx0, dx1, dx2};
        int empty = 0;
        for (int k = 0; k < 3; k++) {
            if (ds[k] > 0) { float t = (eps - ws[k]) / ds[k] - 0.5f; if (t > lo) lo = t; }
            else if (ds[k] < 0) { float t = (eps - ws[k]) / ds[k] - 0.5f; if (t < hi) hi = t; }
            else if (ws[k] < eps) empty = 1;
        }
        if (empty) continue;
        int xs = ifloor(lo), xe = ifloor(hi);
        if ((float)xs < lo) xs++;
        if (xs < minx) xs = minx;
        if (xe >= maxx) xe = maxx - 1;
        if (xs > xe) continue;
        u8 *row = tg->swizzled ? (u8 *)ram(tg->base) : (u8 *)ram(tg->base + (u32)y * tg->pitch);
        u8 *zrow = tg->zbase ? (u8 *)ram(tg->zbase + (u32)y * tg->zpitch) : NULL;
        for (int x = xs; x <= xe; x++) {
            float px = x + 0.5f, q = g0[24] + gx[24] * px + gy[24] * py, iq = q != 0 ? 1.0f / q : 1.0f;
            float s[4], d[4];
            u32 zv = 0;
            if (ps->depth_test || ps->depth_write) {          /* depth: screen-space z, linear */
                float z = zg0 + zgx * px + zgy * py;
                float zmax = tg->zfmt == 2 ? 16777215.0f : 65535.0f;
                if (xbe.title_id == 0x45410079 && !(z >= 0 && z <= zmax)) continue;
                zv = z <= 0 ? 0 : z >= zmax ? (u32)zmax : (u32)z;
                if (ps->depth_test) {
                    u32 old = tg->zfmt == 2 ? ((u32 *)zrow)[x] >> 8 : ((u16 *)zrow)[x];
                    if (!compare(ps->depth_func, (float)zv, (float)old)) continue;
                }
            }
            if (comb) {
                float r[16][4];
                memset(r, 0, sizeof r);
                for (int k = 0; k < 4; k++) { r[4][k] = clampf((g0[k] + gx[k] * px + gy[k] * py) * iq); r[5][k] = clampf((g0[4 + k] + gx[4 + k] * px + gy[4 + k] * py) * iq); }
                unpack(ps->fog_col, r[3]); r[3][3] = 1;
                for (int t = 0; t < 4; t++) {
                    u32 mode = (ps->shader_prog >> (5 * t)) & 31;
                    if (!mode) continue;
                    float tc[4];
                    for (int k = 0; k < 4; k++) tc[k] = (g0[8 + 4 * t + k] + gx[8 + 4 * t + k] * px + gy[8 + 4 * t + k] * py) * iq;
                    if (mode == 4) { for (int k = 0; k < 4; k++) r[8 + t][k] = clampf(tc[k]); continue; }   /* pass through */
                    if (mode > 3 || !ps->tex[t].on) continue;
                    float qq = mode == 1 && tc[3] != 0 ? 1.0f / tc[3] : 1.0f;
                    sample(&ps->tex[t], tc[0] * qq, tc[1] * qq, r[8 + t]);
                }
                r[12][3] = r[8][3];                               /* spare 0's alpha starts as texture 0's */
                combine(ps, r, s);
                {   /* XR_SHOW_REG=n: draw one combiner register instead (4 diffuse, 5 specular, 8-11 textures) */
                    static int show = -2;
                    if (show == -2) show = getenv("XR_SHOW_REG") ? atoi(getenv("XR_SHOW_REG")) : -1;
                    if (show >= 0 && show < 16) for (int k = 0; k < 3; k++) s[k] = clampf(r[show][k]);
                }
            } else {
            for (int k = 0; k < 4; k++) s[k] = clampf((g0[k] + gx[k] * px + gy[k] * py) * iq);
            if (t0) {
                float tc[4];
                if (ps->simple) {
                    float w = (g0[11] + gx[11] * px + gy[11] * py) * iq;
                    float scale = w != 0 ? 1.0f / w : 1.0f;
                    sample(&ps->tex[0], (g0[8] + gx[8] * px + gy[8] * py) * iq * scale,
                           (g0[9] + gx[9] * px + gy[9] * py) * iq * scale, tc);
                } else sample(&ps->tex[0], (g0[8] + gx[8] * px + gy[8] * py) * iq, (g0[9] + gx[9] * px + gy[9] * py) * iq, tc);
                if (ps->simple == 3) memcpy(s, tc, 3 * sizeof(float));
                else for (int k = 0; k < 4; k++) s[k] *= tc[k];
            }
            }
            if (ps->alpha_test && !compare(ps->alpha_func, s[3] * 255.0f, (float)(ps->alpha_ref & 255))) continue;
            if (ps->depth_write) {
                if (tg->zfmt == 2) ((u32 *)zrow)[x] = (((u32 *)zrow)[x] & 0xFF) | zv << 8;
                else ((u16 *)zrow)[x] = (u16)zv;
            }
            u8 *pp = tg->swizzled ? row + (ps->smx[x] | ps->smy[y]) * tg->bpp : row + x * tg->bpp;
            u32 old;
            if (tg->bpp == 4) { old = *(u32 *)pp; d[0] = ((old >> 16) & 255) / 255.0f; d[1] = ((old >> 8) & 255) / 255.0f; d[2] = (old & 255) / 255.0f; d[3] = (old >> 24) / 255.0f; }
            else if (tg->r555) { old = *(u16 *)pp; d[0] = ((old >> 10) & 31) / 31.0f; d[1] = ((old >> 5) & 31) / 31.0f; d[2] = (old & 31) / 31.0f; d[3] = 1; }
            else { old = *(u16 *)pp; d[0] = ((old >> 11) & 31) / 31.0f; d[1] = ((old >> 5) & 63) / 63.0f; d[2] = (old & 31) / 31.0f; d[3] = 1; }
            float o[4];
            if (ps->blend_on) {
                for (int k = 0; k < 4; k++) {
                    float sf = factor(ps, ps->blend_src, k, s, d), df = factor(ps, ps->blend_dst, k, s, d);
                    switch (ps->blend_eq) {
                    case 0x800A: o[k] = s[k] * sf - d[k] * df; break;
                    case 0x800B: o[k] = d[k] * df - s[k] * sf; break;
                    case 0x8007: o[k] = fminf(s[k], d[k]); break;
                    case 0x8008: o[k] = fmaxf(s[k], d[k]); break;
                    default: o[k] = s[k] * sf + d[k] * df;
                    }
                    o[k] = clampf(o[k]);
                }
            } else memcpy(o, s, sizeof o);
            /* colour mask: bytes for alpha, red, green, blue (bits 24, 16, 8, 0) */
            u32 cm = ps->color_mask;
            if (!(cm & 0x00010000)) o[0] = d[0];
            if (!(cm & 0x00000100)) o[1] = d[1];
            if (!(cm & 0x00000001)) o[2] = d[2];
            if (!(cm & 0x01000000)) o[3] = d[3];
            if (tg->bpp == 4)
                *(u32 *)pp = (u32)(o[3] * 255 + 0.5f) << 24 | (u32)(o[0] * 255 + 0.5f) << 16 | (u32)(o[1] * 255 + 0.5f) << 8 | (u32)(o[2] * 255 + 0.5f);
            else
                *(u16 *)pp = tg->r555 ? (u16)((u32)(o[0] * 31 + 0.5f) << 10 | (u32)(o[1] * 31 + 0.5f) << 5 | (u32)(o[2] * 31 + 0.5f))
                                      : (u16)((u32)(o[0] * 31 + 0.5f) << 11 | (u32)(o[1] * 63 + 0.5f) << 5 | (u32)(o[2] * 31 + 0.5f));
        }
    }
}

/* the queue: triangles and the pixel states they use */
#define QTRIS 8192
#define QSTATES 2048
typedef struct { Vtx v[3]; u32 ps; } Tri;
static Tri *queue;
static PixState *states;
static u32 nq, nstates;
static int cur_state = -1;                     /* the state for the draw going on (-1: not made yet) */
static int workers = -1;
static pthread_t worker_t[32];
static pthread_mutex_t wm = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t wgo = PTHREAD_COND_INITIALIZER, wdone = PTHREAD_COND_INITIALIZER;
static u32 wgen, wpending;
static void draw_part(int part) {
    for (u32 i = 0; i < nq; i++) raster_one(&states[queue[i].ps], &queue[i].v[0], &queue[i].v[1], &queue[i].v[2], part, workers + 1);
}
static void *worker(void *arg) {
    int id = (int)(intptr_t)arg;
    u32 seen = 0;
    for (;;) {
        pthread_mutex_lock(&wm);
        while (wgen == seen) pthread_cond_wait(&wgo, &wm);
        seen = wgen;
        pthread_mutex_unlock(&wm);
        draw_part(id);
        pthread_mutex_lock(&wm);
        if (--wpending == 0) pthread_cond_signal(&wdone);
        pthread_mutex_unlock(&wm);
    }
    return NULL;
}
/* draw everything queued (before anything else reads or writes the render targets) */
void nv2a_flush(void) {
    if (nq) {
        if (workers < 0) {
            long n = sysconf(_SC_NPROCESSORS_ONLN) - 2;
            workers = getenv("XR_RASTER_THREADS") ? atoi(getenv("XR_RASTER_THREADS")) - 1 : (int)(n > 8 ? 8 : n < 1 ? 1 : n) - 1;
            if (workers < 0) workers = 0;
            if (workers > 31) workers = 31;
            for (int i = 0; i < workers; i++) pthread_create(&worker_t[i], NULL, worker, (void *)(intptr_t)(i + 1));
            rt_log("nv2a: drawing with %d threads", workers + 1);
        }
        if (workers) {
            pthread_mutex_lock(&wm);
            wpending = (u32)workers;
            wgen++;
            pthread_cond_broadcast(&wgo);
            pthread_mutex_unlock(&wm);
        }
        draw_part(0);
        if (workers) {
            pthread_mutex_lock(&wm);
            while (wpending) pthread_cond_wait(&wdone, &wm);
            pthread_mutex_unlock(&wm);
        }
    }
    nq = 0;
    nstates = 0;
    cur_state = -1;
}
/* a render target (of the queued draws) overlaps [base, base + size)? */
static int queued_target_overlaps(u32 base, u32 size) {
    for (u32 i = 0; i < nstates; i++) {
        const Target *t = &states[i].tgt;
        u32 tb = t->base & 0x03FFFFFFu, te = tb + t->pitch * (t->y0 + t->h), b = base & 0x03FFFFFFu;
        if (b < te && b + size > tb) return 1;
    }
    return 0;
}
static u32 cull_on, cull_face = 0x405, front_face = 0x901;
static u32 rej_target, rej_nan, rej_area, rej_off, rej_near;
static void enqueue(const Vtx *a, const Vtx *b, const Vtx *c) {
    if (!tgt.base || (tgt.swizzled && (tgt.sw > 4096 || tgt.sh > 4096))) { rej_target++; return; }
    float x0 = a->pos[0], y0 = a->pos[1], x1 = b->pos[0], y1 = b->pos[1], x2 = c->pos[0], y2 = c->pos[1];
    if (!(isfinite(x0) && isfinite(y0) && isfinite(x1) && isfinite(y1) && isfinite(x2) && isfinite(y2))) { rej_nan++; return; }
    float area = (x1 - x0) * (y2 - y0) - (x2 - x0) * (y1 - y0);
    if (fabsf(area) < 1e-6f) { rej_area++; return; }
    if (xbe.title_id == 0x45410079 && cull_on) {
        int front = (area < 0) == (front_face == 0x901);
        if (cull_face == 0x408 || cull_face == (front ? 0x404 : 0x405)) return;
    }
    {   /* XR_SKIP_DRAW=shader:blendsrc:blenddst (hex, * for any): leave such draws out, to find which one
         * does something to the picture */
        static int on = -1; static u32 sp, bs, bd, any;
        if (on < 0) { const char *e = getenv("XR_SKIP_DRAW"); on = 0;
            if (e) { char a1[16], a2[16], a3[16]; if (sscanf(e, "%15[^:]:%15[^:]:%15s", a1, a2, a3) == 3) { on = 1;
                if (*a1 == '*') any |= 1; else sp = strtoul(a1, 0, 16);
                if (*a2 == '*') any |= 2; else bs = strtoul(a2, 0, 16);
                if (*a3 == '*') any |= 4; else bd = strtoul(a3, 0, 16); } } }
        if (on && ((any & 1) || shader_prog == sp) && ((any & 2) || (blend_on && blend_src == bs)) && ((any & 4) || (blend_on && blend_dst == bd))) return;
    }
    if (mx3(x0, x1, x2) < (float)tgt.x0 || mn3(x0, x1, x2) > (float)(tgt.x0 + tgt.w) ||
        mx3(y0, y1, y2) < (float)tgt.y0 || mn3(y0, y1, y2) > (float)(tgt.y0 + tgt.h)) { rej_off++; return; }
    tris++;
    {   /* XR_TRACE_DIFFUSE=n: every n-th triangle's first vertex colours and screen size, with its setup */
        static int every = -1;
        if (every < 0) every = getenv("XR_TRACE_DIFFUSE") ? atoi(getenv("XR_TRACE_DIFFUSE")) : 0;
        if (every > 0 && tris % (u32)every == 0)
            rt_log("nv2a: tri area %.0f shader %08X blend %u %X/%X tex0 %02X tex1 %02X: diffuse %.2f %.2f %.2f %.2f specular %.2f %.2f %.2f, tex1 uv %.2f %.2f",
                   fabsf(area) / 2, shader_prog, blend_on, blend_src, blend_dst, tex[0].on ? tex[0].fmt : 0xFF, tex[1].on ? tex[1].fmt : 0xFF,
                   a->col[0], a->col[1], a->col[2], a->col[3], a->spec[0], a->spec[1], a->spec[2], a->tex[1][0], a->tex[1][1]);
    }
    if (!queue) { queue = malloc(sizeof(Tri) * QTRIS); states = malloc(sizeof(PixState) * QSTATES); }
    if (nq == QTRIS || (cur_state < 0 && nstates == QSTATES)) nv2a_flush();
    if (cur_state < 0) {
        PixState *ps = &states[nstates];
        ps->tgt = tgt;
        memcpy(ps->tex, tex, sizeof tex);
        ps->alpha_test = alpha_test; ps->alpha_func = alpha_func; ps->alpha_ref = alpha_ref;
        ps->blend_on = blend_on; ps->blend_src = blend_src; ps->blend_dst = blend_dst; ps->blend_col = blend_col;
        ps->blend_eq = blend_eq; ps->color_mask = color_mask;
        ps->comb = comb_seen && (comb_ctl & 0xFF);
        /* Bond uses these one-stage programs for its video, menus and full-screen resolve.
         * Avoid interpreting every combiner register for every sample. */
        ps->simple = 0;
        if (xbe.title_id == 0x45410079 && ps->comb && comb_ctl == 1 &&
            fin0 == 0x0C && fin1 == 0x1C80 && cc_out[0] == 0xC00 && ca_out[0] == 0xC00 &&
            !getenv("XR_SHOW_REG")) {
            if (!shader_prog && cc_in[0] == 0x04200000 && ca_in[0] == 0x14200000)
                ps->simple = 1; /* diffuse */
            if (shader_prog == 1 && tex[0].on) {
                if (cc_in[0] == 0x04080000 && ca_in[0] == 0x14180000) ps->simple = 2;
                if (cc_in[0] == 0x08200000 && ca_in[0] == 0x14200000) ps->simple = 3;
            }
        }
        if (getenv("XR_TRACE_COMB")) { static u32 seen[512]; static int ns; u32 key = comb_ctl * 31 + shader_prog * 7 + fin0 * 13 + fin1 * 17 + cc_in[0] * 3 + cc_out[0] * 5 + ca_in[0] * 11 + (tex[0].on ? tex[0].fmt : 0xFF) * 19 + tgt.base * 41 + tgt.w * 43 + blend_on * 23 + blend_src * 29 + blend_dst * 37; int k;
            for (k = 0; k < ns && seen[k] != key; k++) ;
            if (k == ns && ns < 512) { seen[ns++] = key;
            rt_log("nv2a: draw state: blend %u (%X %X eq %X), alpha test %u, target %08X %ux%u bpp %u%s, tex0 format %02X at %08X %dx%d", blend_on, blend_src, blend_dst, blend_eq, alpha_test, tgt.base, tgt.w, tgt.h, tgt.bpp, tgt.swizzled ? " swizzled" : "", tex[0].on ? tex[0].fmt : 0xFF, tex[0].base, tex[0].w, tex[0].h);
            rt_log("nv2a: combiners: control %08X, shader %08X, final %08X %08X, consts %08X %08X tex0 %d", comb_ctl, shader_prog, fin0, fin1, fin_c[0], fin_c[1], tex[0].on);
            for (u32 st = 0; st < (comb_ctl & 0xFF) && st < 8; st++)
                rt_log("   stage %u: colour in %08X out %08X, alpha in %08X out %08X, c0 %08X c1 %08X", st, cc_in[st], cc_out[st], ca_in[st], ca_out[st], cf0[st], cf1[st]); } }
        if (ps->comb) {
            memcpy(ps->cc_in, cc_in, sizeof cc_in); memcpy(ps->ca_in, ca_in, sizeof ca_in);
            memcpy(ps->cc_out, cc_out, sizeof cc_out); memcpy(ps->ca_out, ca_out, sizeof ca_out);
            memcpy(ps->cf0, cf0, sizeof cf0); memcpy(ps->cf1, cf1, sizeof cf1);
            ps->comb_ctl = comb_ctl; ps->fin0 = fin0; ps->fin1 = fin1; ps->fin_c[0] = fin_c[0]; ps->fin_c[1] = fin_c[1];
            ps->fog_col = fog_col; ps->shader_prog = shader_prog;
        }
        ps->depth_test = depth_test && tgt.zbase; ps->depth_func = depth_func; ps->depth_write = depth_write && tgt.zbase;
        ps->smx = ps->smy = NULL;
        if (tgt.swizzled) {                                   /* Morton tables for the target's size */
            static u32 tabs[8][2][4096], tw[8], th[8];
            int k;
            for (k = 0; k < 8 && !(tw[k] == tgt.sw && th[k] == tgt.sh); k++) ;
            if (k == 8) {
                static int next;
                k = next++ & 7;
                for (u32 x = 0; x < tgt.sw && x < 4096; x++) tabs[k][0][x] = morton(x, 0, tgt.sw, tgt.sh);
                for (u32 y = 0; y < tgt.sh && y < 4096; y++) tabs[k][1][y] = morton(0, y, tgt.sw, tgt.sh);
                tw[k] = tgt.sw; th[k] = tgt.sh;
            }
            ps->smx = tabs[k][0]; ps->smy = tabs[k][1];
        }
        cur_state = (int)nstates++;
    }
    Tri *t = &queue[nq++];
    t->v[0] = *a; t->v[1] = *b; t->v[2] = *c;
    t->ps = (u32)cur_state;
}

/* near-plane clipping: screen positions are clip·scale/w + offset, so position·w is linear in clip
 * space; a triangle with vertices behind the eye (w <= 0) is cut at w = epsilon there */
static void lerp_vtx(const Vtx *a, const Vtx *b, float t, Vtx *o) {
    const float *pa = (const float *)a, *pb = (const float *)b;
    float *po = (float *)o;
    for (unsigned k = 0; k < sizeof(Vtx) / sizeof(float); k++) po[k] = pa[k] + (pb[k] - pa[k]) * t;
}
static void raster(const Vtx *a, const Vtx *b, const Vtx *c) {
    const float NEAR = 1e-4f;
    int in = (a->pos[3] > NEAR) + (b->pos[3] > NEAR) + (c->pos[3] > NEAR);
    /* The linear HUD strip in 007 uses all-zero positions as separators. */
    if (xbe.title_id == 0x45410079 && in == 0 && shader_prog == 1 && tex[0].fmt == 0x1E && !depth_test) {
        const Vtx *vs[3] = {a,b,c};
        for (int k = 0; k < 3; k++) if (!vs[k]->pos[0] && !vs[k]->pos[1] && !vs[k]->pos[2] && !vs[k]->pos[3]) return;
    }
    if (in == 3 || (a->pos[3] == 0 && b->pos[3] == 0 && c->pos[3] == 0)) { enqueue(a, b, c); return; }
    if (in == 0) { rej_near++; return; }
    /* homogeneous copies (position × w), clipped, then divided again */
    Vtx h[3] = {*a, *b, *c}, poly[4];
    for (int i = 0; i < 3; i++) for (int k = 0; k < 3; k++) h[i].pos[k] *= h[i].pos[3];
    int n = 0;
    for (int i = 0; i < 3; i++) {
        const Vtx *p = &h[i], *q = &h[(i + 1) % 3];
        int pin = p->pos[3] > NEAR, qin = q->pos[3] > NEAR;
        if (pin) poly[n++] = *p;
        if (pin != qin) lerp_vtx(p, q, (NEAR - p->pos[3]) / (q->pos[3] - p->pos[3]), &poly[n++]);
    }
    for (int i = 0; i < n; i++) for (int k = 0; k < 3; k++) poly[i].pos[k] /= poly[i].pos[3];
    for (int i = 1; i + 1 < n; i++) enqueue(&poly[0], &poly[i], &poly[i + 1]);
}

/* ---- methods */
static void attr_write(int i, int k, float x) {
    attr[i][k] = x;
}
void nv2a_method(u32 m, u32 v) {
    if (trace_verts < 0) trace_verts = getenv("XR_TRACE_VERTS") ? atoi(getenv("XR_TRACE_VERTS")) : 0;
    if (m >= 0x1720 && m < 0x1760) { arr_off[(m - 0x1720) / 4] = v; return; }
    if (m >= 0x1760 && m < 0x17A0) { arr_fmt[(m - 0x1760) / 4] = v; return; }
    if (m >= 0x0B00 && m < 0x0B80) {                          /* TRANSFORM_PROGRAM: 4 words an instruction */
        if (prog_load < 136) prog[prog_load][prog_word] = v;
        if (++prog_word == 4) { prog_word = 0; prog_load++; }
        return;
    }
    if (m >= 0x0B80 && m < 0x0C00) {                          /* TRANSFORM_CONSTANT */
        if (cnst_load < 192) cnst[cnst_load][cnst_word] = f32(v);
        if (++cnst_word == 4) { cnst_word = 0; cnst_load++; }
        return;
    }
    if (m >= 0x0680 && m < 0x06C0) { composite[(m - 0x0680) / 4] = f32(v); return; }
    /* the viewport's offset and scale are also the vertex programs' constants 59 and 58 (D3D's c-37, c-38) */
    if (m >= 0x0A20 && m < 0x0A30) { vp_off[(m - 0x0A20) / 4] = cnst[59][(m - 0x0A20) / 4] = f32(v); return; }
    if (m >= 0x0AF0 && m < 0x0B00) { vp_scale[(m - 0x0AF0) / 4] = cnst[58][(m - 0x0AF0) / 4] = f32(v); return; }
    /* immediate attributes; writing the position's last component sends a vertex */
    if (m >= 0x1880 && m < 0x1900) {                          /* 2 floats */
        int i = (int)(m - 0x1880) / 8, k = (int)((m >> 2) & 1);
        attr_write(i, k, f32(v));
        if (k == 0) { attr[i][2] = 0; attr[i][3] = 1; }
        if (i == 0 && k == 1) { float in[16][4]; memcpy(in, attr, sizeof in); vertex(in); }
        return;
    }
    if (m >= 0x1A00 && m < 0x1B00) {                          /* 4 floats */
        int i = (int)(m - 0x1A00) / 16, k = (int)((m >> 2) & 3);
        attr_write(i, k, f32(v));
        if (i == 0 && k == 3) { float in[16][4]; memcpy(in, attr, sizeof in); vertex(in); }
        return;
    }
    if (m >= 0x1940 && m < 0x1980) {                          /* 4 bytes */
        int i = (int)(m - 0x1940) / 4;
        for (int k = 0; k < 4; k++) attr[i][k] = ((v >> (8 * k)) & 255) / 255.0f;
        if (i == 0) { float in[16][4]; memcpy(in, attr, sizeof in); vertex(in); }
        return;
    }
    if (m >= 0x1900 && m < 0x1940) {                          /* 2 shorts */
        int i = (int)(m - 0x1900) / 4;
        attr[i][0] = (int16_t)(v & 0xFFFF); attr[i][1] = (int16_t)(v >> 16); attr[i][2] = 0; attr[i][3] = 1;
        if (i == 0) { float in[16][4]; memcpy(in, attr, sizeof in); vertex(in); }
        return;
    }
    if (m >= 0x1980 && m < 0x1A00) {                          /* 4 shorts */
        int i = (int)(m - 0x1980) / 8, k = (int)((m >> 2) & 1);
        attr[i][k * 2] = (int16_t)(v & 0xFFFF); attr[i][k * 2 + 1] = (int16_t)(v >> 16);
        if (i == 0 && k == 1) { float in[16][4]; memcpy(in, attr, sizeof in); vertex(in); }
        return;
    }
    if (m >= 0x0260 && m < 0x0280) { ca_in[(m - 0x0260) / 4] = v; return; }
    if (m >= 0x0A60 && m < 0x0A80) { cf0[(m - 0x0A60) / 4] = v; return; }
    if (m >= 0x0A80 && m < 0x0AA0) { cf1[(m - 0x0A80) / 4] = v; return; }
    if (m >= 0x0AA0 && m < 0x0AC0) { ca_out[(m - 0x0AA0) / 4] = v; return; }
    if (m >= 0x0AC0 && m < 0x0AE0) { cc_in[(m - 0x0AC0) / 4] = v; return; }
    if (m >= 0x1E40 && m < 0x1E60) { cc_out[(m - 0x1E40) / 4] = v; return; }
    if (m >= 0x1B00 && m < 0x1C00) { u32 r = ((m - 0x1B00) & 0x3F) / 4; if (r < 9) tex_reg[(m - 0x1B00) / 0x40][r] = v; return; }
    switch (m) {
    case 0x0308: cull_on = v; break;
    case 0x039C: cull_face = v; break;
    case 0x03A0: front_face = v; break;
    case 0x0300: alpha_test = v; break;
    case 0x030C: depth_test = v; break;
    case 0x0288: fin0 = v; break;                             /* final combiner: A B C D */
    case 0x028C: fin1 = v; break;                             /* … E F G, flags */
    case 0x02A8: fog_col = v; break;
    case 0x1E20: fin_c[0] = v; break;
    case 0x1E24: fin_c[1] = v; break;
    case 0x1E60: comb_ctl = v; comb_seen = 1; break;          /* combiner control: stages, mux, constants */
    case 0x1E70: shader_prog = v; break;
    case 0x0354: depth_func = v; break;
    case 0x035C: depth_write = v; break;
    case 0x0304: blend_on = v; break;
    case 0x033C: alpha_func = v; break;
    case 0x0340: alpha_ref = v; break;
    case 0x0344: blend_src = v; break;
    case 0x0348: blend_dst = v; break;
    case 0x034C: blend_col = v; break;
    case 0x0350: blend_eq = v; break;
    case 0x0358: color_mask = v; break;
    case 0x1E94: exec_mode = v; break;                        /* TRANSFORM_EXECUTION_MODE */
    case 0x1E9C: prog_load = v; prog_word = 0; break;         /* TRANSFORM_PROGRAM_LOAD */
    case 0x1EA0: prog_start = v < 136 ? v : 0; break;         /* TRANSFORM_PROGRAM_START */
    case 0x1EA4: cnst_load = v; cnst_word = 0;                /* TRANSFORM_CONSTANT_LOAD */
        { static int n; if (getenv("XR_TRACE_CLOAD") && n++ < 40) rt_log("nv2a: constant load at %u", v); }
        break;
    case 0x17FC:                                              /* BEGIN_END */
        prim = v;
        nprim_v = 0;
        ninl = 0;
        cur_state = -1;                                       /* the next draw's state is made afresh */
        if (v) {
            gpu_target(&tgt); draws++;
            tex_setup();
            for (int i = 0; i < 4; i++) if (tex[i].on && !(tex[i].px = decode(&tex[i]))) tex[i].on = 0;
            { static int dumped; if (getenv("XR_DUMP_VP") && (exec_mode & 3) == 2 && dumped++ < atoi(getenv("XR_DUMP_VP"))) {
                rt_log("nv2a: program from %u:", prog_start);
                for (u32 pc = prog_start; pc < 136; pc++) { rt_log("  %3u: %08X %08X %08X %08X", pc, prog[pc][0], prog[pc][1], prog[pc][2], prog[pc][3]); if (prog[pc][3] & 1) break; } } }
            static u32 seen[16][3]; static int nseen;
            int k;
            for (k = 0; k < nseen && !(seen[k][0] == tgt.base && seen[k][1] == tgt.pitch && seen[k][2] == (tgt.w << 16 | tgt.h)); k++) ;
            if (k == nseen && nseen < 16) {
                seen[nseen][0] = tgt.base; seen[nseen][1] = tgt.pitch; seen[nseen][2] = tgt.w << 16 | tgt.h; nseen++;
                rt_log("nv2a: drawing into %08X, pitch %u, %u bytes a pixel, clip %u,%u %ux%u%s", tgt.base, tgt.pitch, tgt.bpp,
                       tgt.x0, tgt.y0, tgt.w, tgt.h, tgt.swizzled ? " (swizzled)" : "");
            }
        }
        for (int k = 0; k < 32; k++) vcache[k].valid = 0;
        vcache_on = 1;
        break;
    case 0x1800: array_vertex(v & 0xFFFF); array_vertex(v >> 16); break;   /* ARRAY_ELEMENT16 */
    case 0x1808: array_vertex(v); break;                                   /* ARRAY_ELEMENT32 */
    case 0x1810: for (u32 i = 0, s = v & 0xFFFFFF; i <= (v >> 24); i++) array_vertex(s + i); break;   /* DRAW_ARRAYS */
    case 0x1818: inline_word(v); break;                                    /* INLINE_ARRAY */
    }
}

void nv2a_summary(void) {
    rt_log("nv2a: %u draws, %u vertices, %u triangles drawn, %u textures decoded; vertex program at %u, mode %X", draws, verts, tris, decoded, prog_start, exec_mode);
    rt_log("nv2a: triangles not drawn: %u no target, %u not finite, %u no area, %u off the target, %u behind the camera", rej_target, rej_nan, rej_area, rej_off, rej_near);
}

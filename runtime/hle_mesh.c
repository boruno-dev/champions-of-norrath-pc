/* High-level model of the skinned-mesh VU1 program 0210 (code image 768edc5a61221fd9).
 *
 * What the microprogram does (from tools/vudis.py on vu/img_768edc5a61221fd9.bin, 1670..1bd0):
 *   input at TOP, n = ITOP vertices:  [TOP, +n) positions (int xyz, itof4)   [+n, +2n) normals (int xyz, itof15)
 *   [+2n, +3n) index table (x: output slot of the vertex, y -> z: a slot copied to another slot; bit 15 = ADC)
 *   then the matrix command list from TOP + 3n + 2: (x: matrix A, y: weight A, z: matrix B or 0xff, w: count or
 *   weight B); blends of 2 to 4 matrices take one command (plus one extension for 3-4) per vertex
 *   then the copy list (count, then x->y and z->w slot copies) and the GIF tag of the output packet.
 *   Output: a GIF strip at vi3 = 0x181 or 0x2fc, 3 qwords per slot (ST prefilled by the EE, RGBA, XYZF2).
 * Per vertex: P = M * (pos, 1); N = M3 * normal; D = max(L * N, 0) (4 lights, L columns vf6..vf8);
 *   C = vf5 + LC * D (LC columns vf9..vf12); RGBA bits = min(C, vf1.w) (floats biased by 2^23: the low bits are the
 *   colour bytes); XYZ bits = P.xyz / P.w + vf2.xyz (2^19+2048 / 2^65 biases: 12.4 fixed point / 24-bit depth);
 *   XYZ.w = the slot address (bit 15: ADC).
 * The loop is software-pipelined: iteration i transforms vertex i and stores vertex i - 2 (iterations 0 and 1
 * store garbage).
 *
 * hle0210_build() turns the program inputs into an HleMesh: per output slot the vertex it ends up holding, per
 * vertex its matrices and weights. hle0210_eval() computes the slot contents from it as the program would (same
 * operation order). CON_HLECHECK=1 compares that with the translated program on every call (vu.c). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stddef.h>
#include <math.h>
#include <stdint.h>
#include "vu.h"
#include "hle_mesh.h"

static inline float u2f(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }
static inline uint32_t f2u(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
#define QW(m, a) ((const uint32_t *)((m) + (((uint32_t)(a) * 16u) & 0x3fffu)))

/* slot state during the replay: which vertex each slot's RGBA and XYZ hold, and the XYZ w word */
#define V_STALE  (-3)                 /* never written by this program: whatever an earlier packet left */
#define V_GARB   (-1)                 /* the pipeline's two fill iterations */
static int16_t hb_rg[0x400], hb_xy[0x400]; static int32_t hb_xw[0x400]; static uint32_t hb_p; static HleVert hb_last;   /* left by hle0210_build for the GPU path */

static int mesh_build(const VU *v, const uint8_t *m, HleMesh *h, int one);
int hle0210_build(const VU *v, const uint8_t *m, HleMesh *h) { return mesh_build(v, m, h, 0); }
static int mesh_build(const VU *v, const uint8_t *m, HleMesh *h, int one) {   /* one: 0230, the matrix in vf1..vf4 and no command list */
    if (!one && QW(m, 1019)[3] & 0xffff) return 0;                     /* the 21f0 variant: not modelled */
    uint32_t top = v->top, n = v->itop;
    if (n == 0 || n > HLE_MAXV) return 0;
    uint32_t vi3 = top == 0x27b ? 0x181 : 0x2fc;
    h->n = n; h->top = top; h->vi3 = vi3;
    /* matrices per vertex: walk the command list as the program does */
    uint32_t c = top + 3 * n + 2;
    uint32_t cx = QW(m, c)[0] & 0xffff, cy = QW(m, c)[1], cz = QW(m, c)[2] & 0xffff, cw = QW(m, c)[3];
    c++;
    uint32_t bound = (uint16_t)(top + 1);
    int nb = one; uint16_t ma[4] = {0}; uint32_t wt[4] = {0};
    if (one) bound = 0xffff;                         /* never reached */
    for (uint32_t i = 0; i < n + 2; i++) {          /* n + 2 iterations: boundaries in the fill ones read commands too */
        uint32_t vi1 = top + i + 1;
        if ((uint16_t)vi1 == bound) {
            if (cz == 0xff) {                                      /* one matrix for the next cw vertices */
                bound = (uint16_t)(cw + vi1);
                nb = 1; ma[0] = (uint16_t)cx; wt[0] = 0;
            } else {
                nb = 2; ma[0] = (uint16_t)cz; wt[0] = cw; ma[1] = (uint16_t)cx; wt[1] = cy;   /* B * wB + A * wA */
                bound = (uint16_t)(vi1 + 1);
                if ((float)cw + (float)cy != 255.0f) {             /* more: the next command extends this vertex */
                    uint32_t ex = QW(m, c)[0] & 0xffff, ey = QW(m, c)[1], ez = QW(m, c)[2] & 0xffff, ew = QW(m, c)[3];
                    c++;
                    ma[nb] = (uint16_t)ex; wt[nb] = ey; nb++;
                    if (ez != 0xff) { ma[nb] = (uint16_t)ez; wt[nb] = ew; nb++; }
                }
            }
            cx = QW(m, c)[0] & 0xffff; cy = QW(m, c)[1]; cz = QW(m, c)[2] & 0xffff; cw = QW(m, c)[3];
            c++;
        }
        if (i == n) { hb_last.nb = (uint8_t)nb; memcpy(hb_last.ma, ma, sizeof ma); memcpy(hb_last.w, wt, sizeof wt); }
        if (i >= n) continue;
        HleVert *hv = &h->v[i];
        hv->nb = (uint8_t)nb; memcpy(hv->ma, ma, sizeof ma); memcpy(hv->w, wt, sizeof wt);
    }
    /* replay the slot stores and copies */
    int16_t *rg = hb_rg, *xy = hb_xy; int32_t *xw = hb_xw;
    for (int a = 0; a < 0x400; a++) { rg[a] = xy[a] = V_STALE; }
    uint32_t it = top + 2 * n;
    for (uint32_t i = 0; i < n + 2; i++) {
        const uint32_t *ix = QW(m, it + i);
        uint32_t s = (uint16_t)((ix[0] & 0xffff) + vi3), y = (uint16_t)((ix[1] & 0xffff) + vi3), z = (uint16_t)((ix[2] & 0xffff) + vi3);
        /* copy y -> z (reads the slots as the previous iteration left them) */
        rg[(z + 1) & 0x3ff] = rg[(y + 1) & 0x3ff];
        xy[(z + 2) & 0x3ff] = xy[(y + 2) & 0x3ff]; xw[(z + 2) & 0x3ff] = (int16_t)z;
        /* this iteration's vertex: i - 2 */
        int vid = i >= 2 ? (int)i - 2 : V_GARB;
        rg[(s + 1) & 0x3ff] = (int16_t)vid; xy[(s + 2) & 0x3ff] = (int16_t)vid; xw[(s + 2) & 0x3ff] = (int16_t)s;
    }
    /* the copy list */
    uint32_t p = c;                                  /* the program's vi7 after the loop: one past the last command read */
    uint32_t cnt = QW(m, p - 1)[0] & 0xffff;
    uint32_t endp = (uint16_t)(p + cnt);
    if (cnt) for (; p != endp; p++) {
        const uint32_t *e = QW(m, p);
        uint32_t x = (uint16_t)((e[0] & 0xffff) + vi3), yy = (uint16_t)((e[1] & 0xffff) + vi3), z = (uint16_t)((e[2] & 0xffff) + vi3), w = (uint16_t)((e[3] & 0xffff) + vi3);
        int r1 = rg[(z + 1) & 0x3ff], x1 = xy[(z + 2) & 0x3ff], r2 = rg[(x + 1) & 0x3ff], x2 = xy[(x + 2) & 0x3ff];
        rg[(w + 1) & 0x3ff] = (int16_t)r1;
        xy[(yy + 2) & 0x3ff] = (int16_t)x2; xw[(yy + 2) & 0x3ff] = (int16_t)yy;
        rg[(yy + 1) & 0x3ff] = (int16_t)r2;
        xy[(w + 2) & 0x3ff] = (int16_t)x1; xw[(w + 2) & 0x3ff] = (int16_t)w;
    }
    hb_p = p;
    const uint32_t *tag = QW(m, p);
    h->tag[0] = tag[0]; h->tag[1] = tag[1]; h->tag[2] = tag[2]; h->tag[3] = tag[3];
    h->clip = (QW(m, 1022)[3] & 0xffff) != 0;
    uint32_t nloop = tag[0] & 0x7fff;
    if (nloop > HLE_MAXS) return 0;
    h->ns = nloop;
    for (uint32_t j = 0; j < nloop; j++) {
        uint32_t b = vi3 + 3 * j;
        int r = rg[(b + 1) & 0x3ff], x = xy[(b + 2) & 0x3ff];
        h->s[j].rv = (int16_t)r; h->s[j].xv = (int16_t)x; h->s[j].w = xw[(b + 2) & 0x3ff];
    }
    return 1;
}

/* the vertex math, in the program's operation order (multiply, then add, each rounded) */
static void mat_of(const VU *v, const uint8_t *m, const HleVert *hv, float M[4][4]) {
    const float s255 = u2f(QW(m, 1023)[1]);
    if (hv->nb == 1) { for (int r = 0; r < 4; r++) memcpy(M[r], QW(m, hv->ma[0] + r), 16); return; }
    float wb = (float)(int32_t)hv->w[0] * s255, wa = (float)(int32_t)hv->w[1] * s255;
    for (int r = 0; r < 4; r++) {
        const float *B = (const float *)QW(m, hv->ma[0] + r), *A = (const float *)QW(m, hv->ma[1] + r);
        for (int k = 0; k < 4; k++) { float acc = B[k] * wb; M[r][k] = acc + A[k] * wa; }
    }
    for (int e = 2; e < hv->nb; e++) {
        float we = (float)(int32_t)hv->w[e] * s255;
        for (int r = 0; r < 4; r++) {
            const float *C = (const float *)QW(m, hv->ma[e] + r);
            for (int k = 0; k < 4; k++) { float acc = C[k] * we; M[r][k] = acc + M[r][k] * 1.0f; }
        }
    }
    (void)v;
}

void hle0210_eval_vertex(const VU *v, const uint8_t *m, const HleMesh *h, int i, uint32_t rgba[4], uint32_t xyz[3]) {
    const vf_t *F = v->vf;
    float M[4][4]; mat_of(v, m, &h->v[i], M);
    const int32_t *pi = (const int32_t *)QW(m, h->top + i), *ni = (const int32_t *)QW(m, h->top + h->n + i);
    float px = (float)pi[0] * (1.0f / 16), py = (float)pi[1] * (1.0f / 16), pz = (float)pi[2] * (1.0f / 16);
    float nx = (float)ni[0] * (1.0f / 32768), ny = (float)ni[1] * (1.0f / 32768), nz = (float)ni[2] * (1.0f / 32768);
    float P[4], N[3], D[4], C[4];
    for (int k = 0; k < 4; k++) { float a = M[0][k] * px; a = a + M[1][k] * py; a = a + M[2][k] * pz; P[k] = a + M[3][k] * 1.0f; }
    for (int k = 0; k < 3; k++) { float a = M[0][k] * nx; a = a + M[1][k] * ny; N[k] = a + M[2][k] * nz; }
    for (int k = 0; k < 4; k++) { float a = F[6].f[k] * N[0]; a = a + F[7].f[k] * N[1]; a = a + F[8].f[k] * N[2]; D[k] = a > 0 ? a : 0; }
    for (int k = 0; k < 4; k++) { float a = F[9].f[k] * D[0]; a = a + F[10].f[k] * D[1]; a = a + F[11].f[k] * D[2]; a = a + F[12].f[k] * D[3]; C[k] = F[5].f[k] + a; }
    float lim = u2f(QW(m, 1023)[3]);                 /* vf1.w */
    for (int k = 0; k < 4; k++) rgba[k] = f2u(C[k] < lim ? C[k] : lim);
    float q = P[3] == 0 ? u2f(0x7f7fffffu ^ (f2u(P[3]) & 0x80000000u)) : 1.0f / P[3];
    xyz[0] = f2u(P[0] * q + u2f(0x49008000u)); xyz[1] = f2u(P[1] * q + u2f(0x49008000u)); xyz[2] = f2u(P[2] * q + u2f(0x60000000u));
}

/* CON_HLECHECK: the model against the program's own output */
static unsigned long hc_calls, hc_built, hc_bad, hc_slots, hc_badslots, hc_stale;
void hle0210_check(const VU *before, const uint8_t *m_before, const uint8_t *m_after) {
    static HleMesh h; hc_calls++;
    if (!hle0210_build(before, m_before, &h)) goto out;
    hc_built++;
    int bad = 0;
    for (uint32_t j = 0; j < h.ns; j++) {
        uint32_t b = h.vi3 + 3 * j; const uint32_t *R = QW(m_after, b + 1), *X = QW(m_after, b + 2);
        HleSlot *s = &h.s[j]; hc_slots++;
        if (s->rv < 0 || s->xv < 0 || s->rv != s->xv) { hc_stale++; if (s->rv == V_STALE || s->xv == V_STALE) continue; }
        uint32_t rgba[4], xyz[3];
        int ok = 1;
        if (s->rv >= 0) { hle0210_eval_vertex(before, m_before, &h, s->rv, rgba, xyz); if (memcmp(rgba, R, 16)) ok = 0; }
        if (s->xv >= 0) { hle0210_eval_vertex(before, m_before, &h, s->xv, rgba, xyz); if (memcmp(xyz, X, 12)) ok = 0; }
        if (!h.clip && (int32_t)X[3] != s->w) ok = 0;
        if (!ok) { hc_badslots++; if (bad++ == 0 && hc_bad < 12) {
            fprintf(stderr, "[hlecheck] slot %u (vertex %d/%d, %d matrices): got rgba %08x %08x %08x %08x xyz %08x %08x %08x w %08x, model w %08x",
                    j, s->rv, s->xv, s->rv >= 0 ? h.v[s->rv].nb : -1, R[0], R[1], R[2], R[3], X[0], X[1], X[2], X[3], (uint32_t)s->w);
            if (s->xv >= 0) { hle0210_eval_vertex(before, m_before, &h, s->xv, rgba, xyz); fprintf(stderr, " xyz %08x %08x %08x", xyz[0], xyz[1], xyz[2]); }
            if (s->rv >= 0) { hle0210_eval_vertex(before, m_before, &h, s->rv, rgba, xyz); fprintf(stderr, " rgba %08x %08x %08x %08x", rgba[0], rgba[1], rgba[2], rgba[3]); }
            fprintf(stderr, "\n"); } }
    }
    if (bad) hc_bad++;
out:
    if (!(hc_calls & 0x3fff)) fprintf(stderr, "[hlecheck] %lu calls, %lu modelled, %lu with differences; %lu slots, %lu differ, %lu not from this call's vertices\n",
                                      hc_calls, hc_built, hc_bad, hc_slots, hc_badslots, hc_stale);
}

/* CON_HLECHECK: the maths the vertex shader uses for 0230 against the program's own output (the program runs on the
   CPU when the GPU path is off or declines: CON_GPUMESH=0) */
void hle0230_check(const VU *v, const uint8_t *m, const uint8_t *after) {
    static HleMesh h; static unsigned long calls, slots, badc, badp, decl; static float worst; const vf_t *F = v->vf;
    calls++;
    if (!mesh_build(v, m, &h, 1)) { decl++; return; }
    const float *amb = (const float *)QW(m, 1020);
    for (uint32_t j = 0; j < h.ns; j++) {
        int i = h.s[j].rv; if (i < 0 || i != h.s[j].xv) continue;
        const uint32_t *R = QW(after, h.vi3 + 3 * j + 1), *X = QW(after, h.vi3 + 3 * j + 2); slots++;
        const int32_t *pi = (const int32_t *)QW(m, h.top + i), *ni = (const int32_t *)QW(m, h.top + h.n + i);
        float p[3], n[3], D[4], P[4]; int bc = 0;
        for (int k = 0; k < 3; k++) { p[k] = pi[k] / 16.0f; n[k] = ni[k] / 32768.0f; }
        for (int l = 0; l < 4; l++) {
            float d[3], d2 = 0, L = 0; for (int k = 0; k < 3; k++) { d[k] = F[6 + k].f[l] - p[k]; d2 += d[k] * d[k]; L += d[k] * n[k]; }
            L = L * 255.0f / __builtin_sqrtf(d2 > 1e-6f ? d2 : 1e-6f);
            float a = (d2 - F[5].f[l]) * F[15].f[l]; if (a < 0) a = 0; if (L < F[18].f[l]) L = F[18].f[l]; if (L > 1) L = 1;
            D[l] = a * L > 1 ? 1 : a * L;
            P[l] = F[1].f[l] * p[0] + F[2].f[l] * p[1] + F[3].f[l] * p[2] + F[4].f[l];
        }
        for (int k = 0; k < 4; k++) {
            float c = amb[k] - 8388608.0f; for (int l = 0; l < 4; l++) c += F[9 + l].f[k] * D[l];
            c = c < 0 ? 0 : c > 255 ? 255 : c; float e = c - (u2f(R[k]) - 8388608.0f); if (e < 0) e = -e; if (e > worst) worst = e; if (e > 1.5f) bc = 1;
        }
        for (int k = 0; k < 2; k++) { float e = P[k] / P[3] - (u2f(X[k]) - 526336.0f); if (e > 0.13f || e < -0.13f) { badp++; break; } }
        if (bc && badc++ < 8) fprintf(stderr, "[hlecheck] 0230 vertex %d: program %08x %08x %08x %08x, D %g %g %g %g r2 %g %g %g %g scale %g %g %g %g least %g %g %g %g vi13 %x\n", i, R[0], R[1], R[2], R[3],
            D[0], D[1], D[2], D[3], F[5].f[0], F[5].f[1], F[5].f[2], F[5].f[3], F[15].f[0], F[15].f[1], F[15].f[2], F[15].f[3], F[18].f[0], F[18].f[1], F[18].f[2], F[18].f[3], v->vi[13]);
    }
    if (!(calls & 0x3fff)) fprintf(stderr, "[hlecheck] 0230: %lu calls, %lu not modelled, %lu slots, %lu colours and %lu positions differ, worst colour %.2f of 255\n", calls, decl, slots, badc, badp, worst);
}

/* ---------------------------------------------------------------- stage A: 0210 run natively, exactly
 * The vertex math once per vertex (in the program's operation order), then the program's slot stores and copies
 * replayed on VU memory in its order, the copy list, the clip pass (ADC on triangles beyond the guard band), the
 * GIF tag and the kick. Registers: only vf1..vf4 are left as the program leaves them (CON_HLELIVE found nothing
 * else of 0210's read later). Returns 0 where the program must run instead (the 21f0 variant, odd sizes). */
void gif_path1(uint32_t qaddr);
extern volatile uint32_t ee_ph, dj_ph; extern uintptr_t dj_stk_lo, dj_stk_n;   /* eesamp.c */
static inline volatile uint32_t *ph_ptr(void) { uintptr_t sp = (uintptr_t)__builtin_frame_address(0); return sp - dj_stk_lo < dj_stk_n ? &dj_ph : &ee_ph; }
#define MQ(a) ((uint32_t *)(m + (((uint32_t)(a) * 16u) & 0x3fffu)))
static inline float clampf(float x) { return x > 3.4028234663852886e38f ? 3.4028234663852886e38f : x < -3.4028234663852886e38f ? -3.4028234663852886e38f : x; }
unsigned long hle_nclip, hle_ncopy;
/* the vertex maths in 4-lane vectors (NEON on the Vita, SSE on PC): each lane does the scalar code's operations in
   its order (no FMA on either: Cortex-A9 has none, x86 builds without -mfma), so the results are the same bits.
   Selects are compare masks. CON_HLESCALAR=1: the scalar loop instead. */
typedef float v4f __attribute__((vector_size(16)));
typedef int32_t v4i __attribute__((vector_size(16)));
static inline v4f ldf(const void *p) { v4f r; memcpy(&r, p, 16); return r; }
static inline v4i ldi(const void *p) { v4i r; memcpy(&r, p, 16); return r; }
static unsigned long long hw_frames_(void) { extern unsigned long long hw_frames; return hw_frames; }
#ifdef __ARM_NEON
/* GCC keeps plain float vectors on scalar VFP here (NEON flushes denormals, as the VU does): intrinsics */
#include <arm_neon.h>
#define VMUL(a, b) ((v4f)vmulq_f32((float32x4_t)(a), (float32x4_t)(b)))
#define VADD(a, b) ((v4f)vaddq_f32((float32x4_t)(a), (float32x4_t)(b)))
#define VMULS(a, s) ((v4f)vmulq_n_f32((float32x4_t)(a), (s)))
#define VMULL(a, v, l) ((v4f)((l) < 2 ? vmulq_lane_f32((float32x4_t)(a), vget_low_f32((float32x4_t)(v)), (l) & 1) \
                                       : vmulq_lane_f32((float32x4_t)(a), vget_high_f32((float32x4_t)(v)), (l) & 1)))
#define VCVT(i) ((v4f)vcvtq_f32_s32((int32x4_t)(i)))
/* this GCC's arm_neon.h writes the float compares as generic vector '>', which it then keeps off NEON (scalar,
   through the stack): the instruction itself */
static inline v4i vgt_(v4f a, v4f b) { v4i r; __asm__("vcgt.f32 %q0, %q1, %q2" : "=w"(r) : "w"(a), "w"(b)); return r; }
#define VGT(a, b) vgt_((a), (b))
#define VLT(a, b) vgt_((b), (a))
static inline v4f sel(v4i m, v4f a, v4f b) { return (v4f)vbslq_f32((uint32x4_t)m, (float32x4_t)a, (float32x4_t)b); }
static inline v4f vmax0_(v4f d) { v4i m; __asm__("vcgt.f32 %q0, %q1, #0" : "=w"(m) : "w"(d)); return (v4f)vandq_s32((int32x4_t)m, (int32x4_t)d); }
#define VMAX0(d) vmax0_(d)
#else
#define VMUL(a, b) ((a) * (b))
#define VADD(a, b) ((a) + (b))
#define VMULS(a, s) ((a) * (s))
#define VMULL(a, v, l) ((a) * (v)[l])
#define VCVT(i) __builtin_convertvector((i), v4f)
#define VGT(a, b) ((a) > (b))
#define VLT(a, b) ((a) < (b))
static inline v4f sel(v4i m, v4f a, v4f b) { return (v4f)((m & (v4i)a) | (~m & (v4i)b)); }
#define VMAX0(d) ((v4f)(((d) > 0) & (v4i)(d)))
#endif
static inline v4f clampv(v4f x) {                    /* clampf per lane: +-inf to +-FLT_MAX, NaN kept */
    const v4f mx = {3.4028234663852886e38f, 3.4028234663852886e38f, 3.4028234663852886e38f, 3.4028234663852886e38f};
    const v4f mn = {-3.4028234663852886e38f, -3.4028234663852886e38f, -3.4028234663852886e38f, -3.4028234663852886e38f};
    x = sel(VGT(x, mx), mx, x); return sel(VLT(x, mn), mn, x);
}
unsigned long hle210_nc, hle210_nv, hle210_nm, hle210_nb, hle210_nx;   /* calls, vertices, matrix changes, blends, 3-4 bone extensions */
int hle0210_run(VU *v) {
    *ph_ptr() = 13u << 24 | 0x210;                          /* CON_EESAMP: setup (vu_run restores the phase) */
    static int brk = -1; if (brk < 0) brk = getenv("CON_HLEBREAK") != NULL && getenv("CON_HLEBREAK")[0] != '2';
    uint8_t *m = v->mem;
    if (QW(m, 1019)[3] & 0xffff) return 0;
    uint32_t top = v->top, n = v->itop;
    if (n == 0 || n + 2 > HLE_MAXV) return 0;
    uint32_t vi3 = top == 0x27b ? 0x181 : 0x2fc;
    const vf_t *F = v->vf;
    const float s255 = u2f(QW(m, 1023)[1]), lim = u2f(QW(m, 1023)[3]);
    static uint32_t VR[HLE_MAXV][4], VX[HLE_MAXV][4];
    static int vec0 = -1, vtg; if (vec0 < 0) { vec0 = getenv("CON_HLESCALAR") == NULL; vtg = getenv("CON_HLEVEC_TOGGLE") != NULL; }
    extern uint64_t k_now_ns(void);
    int vec = vec0 && !(vtg && (k_now_ns() / 20000000000ull) % 2 == 0);   /* CON_HLEVEC_TOGGLE=1: scalar every other 20 s */
    const v4f F5 = ldf(F[5].f), F6 = ldf(F[6].f), F7 = ldf(F[7].f), F8 = ldf(F[8].f), F9 = ldf(F[9].f), F10 = ldf(F[10].f), F11 = ldf(F[11].f), F12 = ldf(F[12].f);
    const v4f limv = {lim, lim, lim, lim}, bias = {u2f(0x49008000u), u2f(0x49008000u), u2f(0x60000000u), 0};
    float M[4][4] __attribute__((aligned(16))); for (int r = 0; r < 4; r++) { v4f z = {0, 0, 0, 0}; memcpy(M[r], &z, 16); }
    uint32_t c = top + 3 * n + 2;
    const uint32_t *cm = QW(m, c);
    float f3y = (float)(int32_t)cm[1], f3w = (float)(int32_t)cm[3];
    uint32_t vi10 = cm[0] & 0xffff, vi11 = cm[2] & 0xffff;
    c++;
    float v2w = F[2].f[3];
    uint32_t bound = (uint16_t)(top + 1);
    float v4[3] = {0, 0, 0}; int blend = 0; uint32_t r28[4];
    hle210_nc++; hle210_nv += n;
    *ph_ptr() = 10u << 24 | 0x210;                          /* the vertex loop */
    for (uint32_t i = 0; i <= n; i++) {
        uint32_t vi1 = (uint16_t)(top + i + 1);
        if (vi1 == bound) {
            *ph_ptr() = 14u << 24 | 0x210;                  /* a matrix change */
            hle210_nm++;
            v2w = f3w + f3y;
            float wy = f3y * s255, ww = f3w * s255;
            if (vi11 == 0xff) {
                for (int r = 0; r < 4; r++) memcpy(M[r], QW(m, vi10 + r), 16);
                bound = (uint16_t)((QW(m, c - 1)[3] & 0xffff) + vi1);
                const uint32_t *nx = QW(m, c); c++;
                f3y = (float)(int32_t)nx[1]; f3w = (float)(int32_t)nx[3]; vi10 = nx[0] & 0xffff; vi11 = nx[2] & 0xffff;
            } else {
                blend = 1; memcpy(r28, QW(m, vi10 + 3), 16); hle210_nb++;
                for (int r = 0; r < 4; r++) { v4f t = VMULS(ldf(QW(m, vi11 + r)), ww); t = VADD(t, VMULS(ldf(QW(m, vi10 + r)), wy)); memcpy(M[r], &t, 16); }
                const uint32_t *nx = QW(m, c); c++;
                f3y = (float)(int32_t)nx[1]; f3w = (float)(int32_t)nx[3]; vi10 = nx[0] & 0xffff; vi11 = nx[2] & 0xffff;
                bound = (uint16_t)(vi1 + 1);
                if (v2w - 255.0f != 0.0f) {                    /* 3 or 4 matrices: the command just read extends this vertex */
                    uint32_t vi14 = vi10, vi13 = vi11; hle210_nx++;
                    float wc = f3y * s255, wd = f3w * s255;
                    const uint32_t *nx2 = QW(m, c); c++;
                    f3y = (float)(int32_t)nx2[1]; f3w = (float)(int32_t)nx2[3]; vi10 = nx2[0] & 0xffff; vi11 = nx2[2] & 0xffff;
                    for (int r = 0; r < 4; r++) { v4f t = VMULS(ldf(QW(m, vi14 + r)), wc); t = VADD(t, VMULS(ldf(M[r]), 1.0f)); memcpy(M[r], &t, 16); }
                    if (vi13 != 0xff) for (int r = 0; r < 4; r++) { v4f t = VMULS(ldf(QW(m, vi13 + r)), wd); t = VADD(t, VMULS(ldf(M[r]), 1.0f)); memcpy(M[r], &t, 16); }
                }
            }
        }
        *ph_ptr() = 10u << 24 | 0x210;
        if (vec) {
            v4f M0 = ldf(M[0]), M1 = ldf(M[1]), M2 = ldf(M[2]), M3 = ldf(M[3]);
            v4f pp = VMULS(VCVT(ldi(QW(m, top + i))), 1.0f / 16);
            v4f P = VMULL(M0, pp, 0); P = VADD(P, VMULL(M1, pp, 1)); P = VADD(P, VMULL(M2, pp, 2)); P = VADD(P, VMULS(M3, 1.0f));
            float w = P[3], q = w == 0 ? u2f(0x7f7fffffu ^ (f2u(w) & 0x80000000u)) : 1.0f / w;
            v4f X = clampv(VMULS(P, q));
            if (i == n) { v4[0] = X[0]; v4[1] = X[1]; v4[2] = X[2]; break; }
            v4f nn = VMULS(VCVT(ldi(QW(m, top + n + i))), 1.0f / 32768);
            v4f N = VMULL(M0, nn, 0); N = VADD(N, VMULL(M1, nn, 1)); N = VADD(N, VMULL(M2, nn, 2));
            v4f D = VMULL(F6, N, 0); D = VADD(D, VMULL(F7, N, 1)); D = VADD(D, VMULL(F8, N, 2));
            D = VMAX0(D);
            v4f A = VMULL(F9, D, 0); A = VADD(A, VMULL(F10, D, 1)); A = VADD(A, VMULL(F11, D, 2)); A = VADD(A, VMULL(F12, D, 3));
            v4f C = VADD(F5, A); C = sel(VLT(C, limv), C, limv);
            memcpy(VR[i], &C, 16);
            v4f XB = VADD(X, bias); memcpy(VX[i], &XB, 16);
            continue;
        }
        const int32_t *pi = (const int32_t *)QW(m, top + i);
        float px = (float)pi[0] * (1.0f / 16), py = (float)pi[1] * (1.0f / 16), pz = (float)pi[2] * (1.0f / 16), P[4];
        for (int k = 0; k < 4; k++) { float a = M[0][k] * px; a = a + M[1][k] * py; a = a + M[2][k] * pz; P[k] = a + M[3][k] * 1.0f; }
        float q = P[3] == 0 ? u2f(0x7f7fffffu ^ (f2u(P[3]) & 0x80000000u)) : 1.0f / P[3];
        if (i == n) { for (int k = 0; k < 3; k++) v4[k] = clampf(P[k] * q); break; }
        const int32_t *ni = (const int32_t *)QW(m, top + n + i);
        float nx = (float)ni[0] * (1.0f / 32768), ny = (float)ni[1] * (1.0f / 32768), nz = (float)ni[2] * (1.0f / 32768), N[3], D[4];
        for (int k = 0; k < 3; k++) { float a = M[0][k] * nx; a = a + M[1][k] * ny; N[k] = a + M[2][k] * nz; }
        for (int k = 0; k < 4; k++) { float a = F[6].f[k] * N[0]; a = a + F[7].f[k] * N[1]; a = a + F[8].f[k] * N[2]; D[k] = a > 0 ? a : 0; }
        for (int k = 0; k < 4; k++) { float a = F[9].f[k] * D[0]; a = a + F[10].f[k] * D[1]; a = a + F[11].f[k] * D[2]; a = a + F[12].f[k] * D[3];
            float cc = F[5].f[k] + a; VR[i][k] = f2u(cc < lim ? cc : lim); }
        VX[i][0] = f2u(clampf(P[0] * q) + u2f(0x49008000u)); VX[i][1] = f2u(clampf(P[1] * q) + u2f(0x49008000u)); VX[i][2] = f2u(clampf(P[2] * q) + u2f(0x60000000u));
    }
    *ph_ptr() = 13u << 24 | 0x210;
    if (brk) VR[0][1] ^= 1;
    if ((uint16_t)(top + n + 2) == bound) return 0;   /* a matrix change in the last fill iteration (never seen): the program */
    /* the fill iterations' garbage: XYZ = the biases, RGBA = min(vf5, vf1.w) */
    uint32_t GR[4], GX[3] = {0x49008000u, 0x49008000u, 0x60000000u};
    for (int k = 0; k < 4; k++) GR[k] = f2u(F[5].f[k] < lim ? F[5].f[k] : lim);
    /* stores and copies */
    *ph_ptr() = 11u << 24 | 0x210;                          /* slot replay */
    uint32_t it = top + 2 * n;
    for (uint32_t i = 0; i < n + 2; i++) {
        const uint32_t *ix = QW(m, it + i);
        uint32_t s = (uint16_t)((ix[0] & 0xffff) + vi3), y = (uint16_t)((ix[1] & 0xffff) + vi3), z = (uint16_t)((ix[2] & 0xffff) + vi3);
        uint32_t r[4], x[3]; memcpy(r, QW(m, y + 1), 16); memcpy(x, QW(m, y + 2), 12);
        memcpy(MQ(z + 1), r, 16); uint32_t *dz = MQ(z + 2); memcpy(dz, x, 12); dz[3] = (uint32_t)(int32_t)(int16_t)z;
        const uint32_t *sr = i >= 2 ? VR[i - 2] : GR, *sx = i >= 2 ? VX[i - 2] : GX;
        uint32_t *dx = MQ(s + 2); memcpy(dx, sx, 12); dx[3] = (uint32_t)(int32_t)(int16_t)s;
        memcpy(MQ(s + 1), sr, 16);
    }
    /* the copy list */
    *ph_ptr() = 12u << 24 | 0x210;                          /* copy list + clip pass */
    uint32_t p = c;
    uint32_t cnt = QW(m, p - 1)[0] & 0xffff;
    uint32_t r1[4], r2[4], x1[4], x2[4]; int copied = 0;
    if (cnt) { uint32_t endp = (uint16_t)(p + cnt); for (; p != endp; p = (uint16_t)(p + 1)) {
        const uint32_t *e = QW(m, p);
        uint32_t x = (uint16_t)((e[0] & 0xffff) + vi3), yy = (uint16_t)((e[1] & 0xffff) + vi3), z = (uint16_t)((e[2] & 0xffff) + vi3), w = (uint16_t)((e[3] & 0xffff) + vi3);
        memcpy(x1, QW(m, z + 2), 12); memcpy(r1, QW(m, z + 1), 16); memcpy(x2, QW(m, x + 2), 12); memcpy(r2, QW(m, x + 1), 16);
        x2[3] = (uint32_t)(int32_t)(int16_t)yy; x1[3] = (uint32_t)(int32_t)(int16_t)w;
        memcpy(MQ(w + 1), r1, 16); memcpy(MQ(yy + 2), x2, 16); memcpy(MQ(yy + 1), r2, 16); memcpy(MQ(w + 2), x1, 16);
        copied = 1;
    } }
    uint32_t tag[4]; memcpy(tag, QW(m, p), 16);
    { static int lg = -1; static uint64_t seen[32]; static int ns; if (lg < 0) lg = getenv("CON_HLETAG") != NULL;
      if (lg) { uint64_t k = (uint64_t)tag[1] << 32 | tag[2]; int f = 0; for (int i = 0; i < ns; i++) f |= seen[i] == k;
        if (!f && ns < 32) { seen[ns++] = k; fprintf(stderr, "[hletag] %08x %08x %08x %08x clip %d\n", tag[0], tag[1], tag[2], tag[3], (int)(QW(m, 1022)[3] & 0xffff)); } } }
    hle_ncopy += copied;
    /* the clip pass */
    uint32_t v2[4] = {0x49008000u, 0x49008000u, 0x60000000u, f2u(v2w)};
    if (copied) memcpy(v2, x2, 16);
    if (QW(m, 1022)[3] & 0xffff) {
        hle_nclip++;
        uint32_t nl = tag[0] & 0x1ff;
        if (nl < 2) return 0;                          /* (never seen: the program's loop would run 65535 times) */
        const float bx = u2f(0x49008000u), bz = u2f(0x60000000u), cw = 1000.0f;
        uint32_t flags = 0, vi5 = 0;
        for (uint32_t k = 0; k < nl; k++) {
            const uint32_t *q = QW(m, vi3 + 2 + 3 * k);
            float d[3] = {u2f(q[0]) - bx, u2f(q[1]) - bx, u2f(q[2]) - bz};
            uint32_t w = q[3];
            if (k) { uint32_t vi1 = ((flags & 0x2fbef) ? 1u : 0u) + 0x7fff; vi1 = (vi1 | vi5) & 0xffff; MQ(vi3 + 2 + 3 * (k - 1))[3] = vi1; }
            vi5 = w & 0xffff;
            uint32_t cf = (d[0] > cw) | (d[0] < -cw) << 1 | (d[1] > cw) << 2 | (d[1] < -cw) << 3 | (d[2] > cw) << 4 | (d[2] < -cw) << 5;
            flags = ((flags << 6) | cf) & 0xffffff;
            v2[0] = f2u(d[0]); v2[1] = f2u(d[1]); v2[2] = f2u(d[2]); v2[3] = w;
        }
        uint32_t vi1 = ((flags & 0x2fbef) ? 1u : 0u) + 0x7fff; vi1 = (vi1 | vi5) & 0xffff; MQ(vi3 + 2 + 3 * (nl - 1))[3] = vi1;
    }
    memcpy(MQ(vi3 - 1), tag, 16);
    /* the registers later programs read */
    memcpy(v->vf[1].f, tag, 16);
    memcpy(v->vf[2].f, v2, 16);
    if (copied) { memcpy(v->vf[3].f, r2, 16); memcpy(v->vf[4].f, r1, 16); }
    else { v->vf[3].f[1] = f3y; v->vf[3].f[3] = f3w; v->vf[4].f[0] = v4[0]; v->vf[4].f[1] = v4[1]; v->vf[4].f[2] = v4[2]; }
    /* and what program 00b8/00c0's pipelined first iteration reads: the last matrix's rows 1 and 2, the last blend's
       first matrix's row 3, the last store's XYZ with its slot address */
    memcpy(v->vf[17].f, M[1], 16); memcpy(v->vf[18].f, M[2], 16);
    if (blend) memcpy(v->vf[28].f, r28, 16);
    { uint32_t sl = (uint16_t)((QW(m, it + n + 1)[0] & 0xffff) + vi3), t21[4] = {VX[n - 1][0], VX[n - 1][1], VX[n - 1][2], (uint32_t)(int32_t)(int16_t)sl}; memcpy(v->vf[21].f, t21, 16); }
    gif_path1((uint16_t)(vi3 - 1));
    return 1;
}

/* ---------------------------------------------------------------- program 0220, natively and exactly
 * 0210's skinning and lighting (same command list and matrix blends; matrix rows in vf17..vf20 there), plus an
 * environment UV per vertex: slot+0 .xy = (M * normal).xy * (mem[1022].xy * 64) + 524480. Per iteration the
 * copy y -> z moves all three qwords (UV, RGBA, XYZ). After the copy list (also three qwords each) and the clip pass
 * (which reads vi3 + 3 + 4k: kept as the program does it), three kicks: the packet with the tag at p + 1, the fixed
 * packet at 0x3f6, the packet again with the tag at p. Later programs read only vf1..vf4 of what it leaves
 * (CON_HLELIVE_PC=220). */
unsigned long hle220_n, hle220_clip, hle220_copy;
int hle0220_run(VU *v) {
    *ph_ptr() = 10u << 24 | 0x220;                          /* CON_EESAMP: maths (vu_run restores the phase) */
    static int brk = -1; if (brk < 0) brk = getenv("CON_HLEBREAK") != NULL;
    uint8_t *m = v->mem;
    if (QW(m, 1019)[3] & 0xffff) return 0;
    uint32_t top = v->top, n = v->itop;
    if (n == 0 || n + 2 > HLE_MAXV) return 0;
    uint32_t vi3 = top == 0x27b ? 0x181 : 0x2fc;
    const vf_t *F = v->vf;
    const float s255 = u2f(QW(m, 1023)[1]), lim = u2f(QW(m, 1023)[3]);
    static uint32_t VR[HLE_MAXV][4], VX[HLE_MAXV][4], VT[HLE_MAXV][2];
    const v4f F5 = ldf(F[5].f), F6 = ldf(F[6].f), F7 = ldf(F[7].f), F8 = ldf(F[8].f), F9 = ldf(F[9].f), F10 = ldf(F[10].f), F11 = ldf(F[11].f), F12 = ldf(F[12].f);
    const v4f limv = {lim, lim, lim, lim}, bias = {u2f(0x49008000u), u2f(0x49008000u), u2f(0x60000000u), 0};
    const float e64x = u2f(QW(m, 1022)[0]) * 64.0f, e64y = u2f(QW(m, 1022)[1]) * 64.0f, ebias = 524480.0f;
    const v4f escale = {e64x, e64y, 0, 0}, ebv = {ebias, ebias, 0, 0};
    float M[4][4] __attribute__((aligned(16))); for (int r = 0; r < 4; r++) { v4f z = {0, 0, 0, 0}; memcpy(M[r], &z, 16); }
    uint32_t c = top + 3 * n + 2;
    const uint32_t *cm = QW(m, c);
    float f3y = (float)(int32_t)cm[1], f3w = (float)(int32_t)cm[3];
    uint32_t vi10 = cm[0] & 0xffff, vi11 = cm[2] & 0xffff;
    c++;
    float v2w = F[2].f[3];
    uint32_t bound = (uint16_t)(top + 1);
    for (uint32_t i = 0; i <= n; i++) {                 /* i == n: only a matrix change (the program's first fill iteration) */
        uint32_t vi1 = (uint16_t)(top + i + 1);
        if (vi1 == bound) {
            v2w = f3w + f3y;
            float wy = f3y * s255, ww = f3w * s255;
            if (vi11 == 0xff) {
                for (int r = 0; r < 4; r++) memcpy(M[r], QW(m, vi10 + r), 16);
                bound = (uint16_t)((QW(m, c - 1)[3] & 0xffff) + vi1);
                const uint32_t *nx = QW(m, c); c++;
                f3y = (float)(int32_t)nx[1]; f3w = (float)(int32_t)nx[3]; vi10 = nx[0] & 0xffff; vi11 = nx[2] & 0xffff;
            } else {
                for (int r = 0; r < 4; r++) { v4f t = VMULS(ldf(QW(m, vi11 + r)), ww); t = VADD(t, VMULS(ldf(QW(m, vi10 + r)), wy)); memcpy(M[r], &t, 16); }
                const uint32_t *nx = QW(m, c); c++;
                f3y = (float)(int32_t)nx[1]; f3w = (float)(int32_t)nx[3]; vi10 = nx[0] & 0xffff; vi11 = nx[2] & 0xffff;
                bound = (uint16_t)(vi1 + 1);
                if (v2w - 255.0f != 0.0f) {
                    uint32_t vi14 = vi10, vi13 = vi11;
                    float wc = f3y * s255, wd = f3w * s255;
                    const uint32_t *nx2 = QW(m, c); c++;
                    f3y = (float)(int32_t)nx2[1]; f3w = (float)(int32_t)nx2[3]; vi10 = nx2[0] & 0xffff; vi11 = nx2[2] & 0xffff;
                    for (int r = 0; r < 4; r++) { v4f t = VMULS(ldf(QW(m, vi14 + r)), wc); t = VADD(t, VMULS(ldf(M[r]), 1.0f)); memcpy(M[r], &t, 16); }
                    if (vi13 != 0xff) for (int r = 0; r < 4; r++) { v4f t = VMULS(ldf(QW(m, vi13 + r)), wd); t = VADD(t, VMULS(ldf(M[r]), 1.0f)); memcpy(M[r], &t, 16); }
                }
            }
        }
        if (i == n) break;
        v4f M0 = ldf(M[0]), M1 = ldf(M[1]), M2 = ldf(M[2]), M3 = ldf(M[3]);
        v4f pp = VMULS(VCVT(ldi(QW(m, top + i))), 1.0f / 16);
        v4f P = VMULL(M0, pp, 0); P = VADD(P, VMULL(M1, pp, 1)); P = VADD(P, VMULL(M2, pp, 2)); P = VADD(P, VMULS(M3, 1.0f));
        float w = P[3], q = w == 0 ? u2f(0x7f7fffffu ^ (f2u(w) & 0x80000000u)) : 1.0f / w;
        v4f X = clampv(VMULS(P, q));
        v4f nn = VMULS(VCVT(ldi(QW(m, top + n + i))), 1.0f / 32768);
        v4f N = VMULL(M0, nn, 0); N = VADD(N, VMULL(M1, nn, 1)); N = VADD(N, VMULL(M2, nn, 2));
        v4f D = VMULL(F6, N, 0); D = VADD(D, VMULL(F7, N, 1)); D = VADD(D, VMULL(F8, N, 2));
        D = VMAX0(D);
        v4f A = VMULL(F9, D, 0); A = VADD(A, VMULL(F10, D, 1)); A = VADD(A, VMULL(F11, D, 2)); A = VADD(A, VMULL(F12, D, 3));
        v4f C = VADD(F5, A); C = sel(VLT(C, limv), C, limv);
        memcpy(VR[i], &C, 16);
        v4f XB = VADD(X, bias); memcpy(VX[i], &XB, 16);
        v4f T = VADD(VMUL(N, escale), ebv); memcpy(VT[i], &T, 8);
    }
    if ((uint16_t)(top + n + 2) == bound) return 0;   /* a matrix change in the last fill iteration (never seen): the program */   /* a matrix change in a fill iteration: the program */
    if (brk && n) VT[0][0] ^= 1;
    hle220_n++;
    uint32_t GR[4], GX[3] = {0x49008000u, 0x49008000u, 0x60000000u}, GT[2] = {f2u(ebias), f2u(ebias)};
    for (int k = 0; k < 4; k++) GR[k] = f2u(F[5].f[k] < lim ? F[5].f[k] : lim);
    /* stores and copies, in the program's order: x.XYZ, z.XYZ, z.UV, x.RGBA, z.RGBA, x.UV.xy */
    *ph_ptr() = 11u << 24 | 0x220;                          /* slot replay */
    uint32_t it = top + 2 * n;
    for (uint32_t i = 0; i < n + 2; i++) {
        const uint32_t *ix = QW(m, it + i);
        uint32_t s = (uint16_t)((ix[0] & 0xffff) + vi3), y = (uint16_t)((ix[1] & 0xffff) + vi3), z = (uint16_t)((ix[2] & 0xffff) + vi3);
        uint32_t u0[4], r[4], x[4]; memcpy(u0, QW(m, y), 16); memcpy(r, QW(m, y + 1), 16); memcpy(x, QW(m, y + 2), 12);
        x[3] = (uint32_t)(int32_t)(int16_t)z;
        const uint32_t *sr = i >= 2 ? VR[i - 2] : GR, *sx = i >= 2 ? VX[i - 2] : GX, *st = i >= 2 ? VT[i - 2] : GT;
        uint32_t *dx = MQ(s + 2); memcpy(dx, sx, 12); dx[3] = (uint32_t)(int32_t)(int16_t)s;
        memcpy(MQ(z + 2), x, 16);
        memcpy(MQ(z), u0, 16);
        memcpy(MQ(s + 1), sr, 16);
        memcpy(MQ(z + 1), r, 16);
        memcpy(MQ(s), st, 8);
    }
    /* the copy list: x -> y and z -> w, three qwords each */
    *ph_ptr() = 12u << 24 | 0x220;                          /* copy list + clip pass */
    uint32_t p = c;
    uint32_t cnt = QW(m, p - 1)[0] & 0xffff;
    uint32_t a1[4], a14[4], a13[4], a2[4], a4[4], a3[4]; int copied = 0;
    if (cnt) { uint32_t endp = (uint16_t)(p + cnt); for (; p != endp; p = (uint16_t)(p + 1)) {
        const uint32_t *e = QW(m, p);
        uint32_t x = (uint16_t)((e[0] & 0xffff) + vi3), yy = (uint16_t)((e[1] & 0xffff) + vi3), z = (uint16_t)((e[2] & 0xffff) + vi3), w = (uint16_t)((e[3] & 0xffff) + vi3);
        memcpy(a1, QW(m, z + 2), 12); memcpy(a14, QW(m, z + 1), 16); memcpy(a13, QW(m, z), 16);
        memcpy(a2, QW(m, x + 2), 12); memcpy(a4, QW(m, x + 1), 16); memcpy(a3, QW(m, x), 16);
        a2[3] = (uint32_t)(int32_t)(int16_t)yy; a1[3] = (uint32_t)(int32_t)(int16_t)w;
        memcpy(MQ(w + 1), a14, 16); memcpy(MQ(w), a13, 16); memcpy(MQ(yy + 2), a2, 16); memcpy(MQ(yy + 1), a4, 16); memcpy(MQ(yy), a3, 16); memcpy(MQ(w + 2), a1, 16);
        copied = 1;
    } }
    uint32_t tag0[4], tag1[4]; memcpy(tag0, QW(m, p), 16); memcpy(tag1, QW(m, p + 1), 16);
    uint32_t v2[4] = {0x49008000u, 0x49008000u, 0x60000000u, f2u(v2w)};
    if (copied) { memcpy(v2, a2, 16); hle220_copy++; }
    if (QW(m, 1022)[3] & 0xffff) {                   /* the clip pass, at vi3 + 3 + 4k as the program reads it */
        hle220_clip++;
        uint32_t nl = tag0[0] & 0x1ff;
        if (nl < 2) return 0;
        const float bx = u2f(0x49008000u), bz = u2f(0x60000000u), cw = 1000.0f;
        uint32_t flags = 0, vi5 = 0;
        for (uint32_t k = 0; k < nl; k++) {
            const uint32_t *q = MQ(vi3 + 3 + 4 * k);
            float d[3] = {u2f(q[0]) - bx, u2f(q[1]) - bx, u2f(q[2]) - bz};
            uint32_t w = q[3];
            if (k) { uint32_t vi1 = ((flags & 0x2fbef) ? 1u : 0u) + 0x7fff; vi1 = (vi1 | vi5) & 0xffff; MQ(vi3 + 3 + 4 * (k - 1))[3] = vi1; }
            vi5 = w & 0xffff;
            uint32_t cf = (d[0] > cw) | (d[0] < -cw) << 1 | (d[1] > cw) << 2 | (d[1] < -cw) << 3 | (d[2] > cw) << 4 | (d[2] < -cw) << 5;
            flags = ((flags << 6) | cf) & 0xffffff;
            v2[0] = f2u(d[0]); v2[1] = f2u(d[1]); v2[2] = f2u(d[2]); v2[3] = w;
        }
        uint32_t vi1 = ((flags & 0x2fbef) ? 1u : 0u) + 0x7fff; vi1 = (vi1 | vi5) & 0xffff; MQ(vi3 + 3 + 4 * (nl - 1))[3] = vi1;
    }
    /* the registers later programs read: vf1..vf4 */
    memcpy(v->vf[2].f, v2, 16);
    if (copied) { memcpy(v->vf[3].f, a3, 16); memcpy(v->vf[4].f, a4, 16); }
    else { v->vf[3].f[1] = f3y; v->vf[3].f[3] = f3w; v->vf[4].f[0] = e64x; v->vf[4].f[1] = e64y; }
    memcpy(MQ(vi3 - 1), tag1, 16);
    gif_path1((uint16_t)(vi3 - 1));
    gif_path1(0x3f6);
    memcpy(MQ(vi3 - 1), tag0, 16);
    memcpy(v->vf[1].f, tag0, 16);
    gif_path1((uint16_t)(vi3 - 1));
    return 1;
}

/* ---------------------------------------------------------------- 0210 / 0220 on the GPU (Vita)
 * The model inputs repeat from frame to frame: only the matrices and lights change. So each model packet is turned
 * once into an indexed mesh (MeshE, kept by content), and a call sends the GS worker its matrices and lights; the
 * vertex shader (gl_render.c) does the skinning, lighting and projection. The program runs on the CPU instead where
 * its box may reach the guard band or the eye plane (the clip pass drops whole triangles there), and for packets the
 * mesh form cannot hold. Of what the program leaves behind, only 0210's vf17 and vf18 are kept up:
 * 00b8 / 00c0 use them for their first vertex (CON_HLELIVE finds no other difference in what is drawn).
 * CON_GPUMESH=0: off; CON_GPUMESH_TOGGLE=1: off in every other 10 s. */
#include "gpu.h"
void *gsw_mesh_room(uint32_t nq, uint32_t prog);
void gsw_mesh_commit(void *p);
void gsw_mesh_retire(void);
enum { GM_OK, GM_BAD, GM_EYE, GM_BOX, GM_LIGHT, GM_OTHER, GM_N };
int gm_rr_now; unsigned long gm_ivok, gm_ivx, gm_ivbad; unsigned long gm_hby[4]; unsigned long gm_n[GM_N], gm_built, gm_resets, gm_hk, gm_hq, gm_kn, gm_bm, gm_probe; uint32_t gm_used, gm_count;
/* The mesh store (22 Dec): 16 segments of 1 MB, filled one after the other. It was emptied whole when full: on the Vita every minute or two of
   walking, ~3000 meshes and all replay records made again, a freeze. Now the next segment is always emptied ahead of time: what was used
   in the last 10 s moves to the present one (at most 3/4 of it, the last second's first), the pointers in the table and in the replay's
   records follow, the rest goes. It is written again only when the GS worker and the renderer are past all that was sent before
   (gsw_mesh_fence). CON_GMSEGS=n: only n segments (a test: at least 3) */
#define GM_TAB 16384
#define GM_ARENA (16u << 20)
#define GM_SEG (1u << 20)
#define GM_NSEG (GM_ARENA / GM_SEG)
static MeshE *gm_tab[GM_TAB]; static uint32_t gm_tk[GM_TAB]; static uint8_t *gm_mem;   /* gm_tk: k1's low half, so that other meshes are not read on the way */
static uint32_t gm_wp, gm_cur, gm_ns = GM_NSEG, gm_sfill[GM_NSEG]; static volatile int gm_spass[GM_NSEG];
static uint32_t gm_fseg = ~0u, gm_fser; uint32_t gm_serial;                             /* a segment whose fence is not sent yet, the piece it was emptied in: that piece may still use the old places */
uint64_t gm_tb[3]; unsigned long gm_moves, gm_mv_n, gm_mv_drop; uint64_t gm_mv_ns, gm_mv_wait;
void gsw_mesh_fence(volatile int *p); extern uint64_t k_now_ns(void); void k_sleep_us(uint32_t us);
static int gm_on = -1; static float last_lt[LT_N][4] __attribute__((aligned(16))); static int lt_have;   /* the lights of the last record that had them */

#ifdef __ARM_NEON
typedef uint32x4_t h4;
static inline h4 hmix(h4 h, h4 x) { h = vmulq_n_u32(veorq_u32(h, x), 0x9E3779B1u); return veorq_u32(h, vshrq_n_u32(h, 15)); }
static inline h4 hpair(const uint32_t *a, const uint32_t *b) {   /* the low halves of two quadwords, w left out */
    return vreinterpretq_u32_u16(vcombine_u16(vset_lane_u16(0, vmovn_u32(vld1q_u32(a)), 3), vset_lane_u16(0, vmovn_u32(vld1q_u32(b)), 3))); }
#else
typedef uint32_t h4 __attribute__((vector_size(16)));
static inline h4 hmix(h4 h, h4 x) { h = (h ^ x) * 0x9E3779B1u; return h ^ (h >> 15); }
static inline h4 hpair(const uint32_t *a, const uint32_t *b) {
    h4 r = {(a[0] & 0xffff) | a[1] << 16, a[2] & 0xffff, (b[0] & 0xffff) | b[1] << 16, b[2] & 0xffff}; return r; }
#endif
static inline h4 huv(const uint32_t *u, uint32_t st) {          /* x, y of two slots (z, w hold whatever the EE left) */
    h4 r = {u[0], u[1], u[4 * st], u[4 * st + 1]}; return r; }
static inline uint64_t hfold(h4 a, h4 b) {
    uint32_t w[4]; a = hmix(a, b); memcpy(w, &a, 16);
    uint64_t h = (w[0] | (uint64_t)w[1] << 32) * 0x9E3779B97F4A7C15ull; h ^= h >> 29; h = (h ^ (w[2] | (uint64_t)w[3] << 32)) * 0xD6E8FEB86659FD93ull; return h ^ h >> 32;
}
/* (23 Dec: without the address: a mesh is the same in either of VU1's two buffers; it was kept twice) */
static uint64_t gm_key1(const uint8_t *m, uint32_t top, uint32_t n) {
    h4 a = {n, 0, 1, 2}, b = {3, 4, 5, 6};
    const uint32_t *p = QW(m, top), *q = p + 4 * n, *x = q + 4 * n;
    for (uint32_t i = 0; i < n; i++) a = hmix(a, hpair(p + 4 * i, q + 4 * i));
    for (uint32_t i = 0; i < n + 2; i += 2) b = hmix(b, hpair(x + 4 * i, x + 4 * (i + 1 < n + 2 ? i + 1 : i)));
    return hfold(a, b);
}
static uint64_t gm_key2(const uint8_t *m, uint32_t cmds, uint32_t clen, uint32_t uv, uint32_t st, uint32_t nl) {
    h4 a = {clen, 0, 1, 2}, b = {3, 4, 5, 6};
    const uint32_t *p = QW(m, cmds), *u = QW(m, uv);
    for (uint32_t i = 0; i < clen; i++) { h4 x; memcpy(&x, p + 4 * i, 16); a = hmix(a, x); }
    for (uint32_t i = 0; i < nl; i += 2) b = hmix(b, huv(u + 4 * st * i, i + 1 < nl ? st : 0));
    return hfold(a, b);
}

unsigned long gm_why[16];                                    /* the refusals by place (in the report) */
#define GMNO(k) do { gm_why[k]++; return 0; } while (0)
static int gm_far;
static int gm_fill1(MeshE *e, const VU *v, int q, const HleMesh *h, int sh) {   /* 0: not a mesh the GPU path can draw */
    const uint8_t *m = v->mem; static MVtx V[HLE_MAXS]; static uint16_t I[3 * HLE_MAXS]; static int16_t slot[HLE_MAXS], head[HLE_MAXV], nxt[HLE_MAXS];
    uint32_t st = 3 + q, nl = e->nl, n = h->n;
    for (int k = 0; k <= q; k++) {          /* PACKED, PRE, EOP, a Gouraud strip with UV, no fog; registers UV RGBAQ XYZF2 (0220: and one NOP) */
        const uint32_t *t = QW(m, hb_p + k); uint32_t pr = t[1] >> 15 & 0x7ff, r = t[2];
        if ((t[0] & 0x7fff) != nl || !(t[0] >> 15 & 1) || !(t[1] >> 14 & 1) || (t[1] >> 26 & 3) || t[1] >> 28 != st || t[3] || (pr & 7) != 4 || !(pr >> 3 & 1) || (pr >> 5 & 1) || !(pr >> 8 & 1)) GMNO(1);
        if (q ? r != 0x413f && r != 0x41f3 : r != 0x413) GMNO(2);
        e->prim[k] = (uint16_t)pr; e->env[k] = q && r == 0x413f;
    }
    if (nl < 3) GMNO(3);
    /* the matrices: which, and the box of the vertices each one moves */
    int nb = 0;
#ifdef __ARM_NEON
    int16x4_t lo[MESH_MAXB], hi[MESH_MAXB]; int32x4_t far_ = vdupq_n_s32(0); const int32x4_t SH = vcombine_s32(vdup_n_s32(16 * sh), vdup_n_s32(0));     /* (whole sixteenths: the same boxes as in floats, no compare flags to wait for; the 16-bit test once at the end) */
#else
    float lo[MESH_MAXB][3], hi[MESH_MAXB][3];
#endif
    uint32_t nv = 0, ni = 0;
    for (uint32_t i = 0; i < n; i++) head[i] = -1;
    for (uint32_t j = 0; j < nl; j++) slot[j] = -1;
    int un = 1 << 20, ux = -1, vn = 1 << 20, vx = -1, tu = -1, tv = -1;
    for (uint32_t j = 2; j < nl; j++) {
        uint32_t b = h->vi3 + q;
        if ((uint32_t)hb_xw[(b + st * j + 2) & 0x3ff] >> 15 & 1) continue;   /* ADC */
        int d[3], mu = 1 << 20, mv = 1 << 20;
        for (int k = 0; k < 3; k++) {
            uint32_t s = j - 2 + k, a = b + st * s;
            if (slot[s] < 0) {
                int id = hb_xy[(a + 2) & 0x3ff]; if (id < 0 || id != hb_rg[(a + 1) & 0x3ff]) GMNO(4);
                const uint32_t *uv = QW(m, h->vi3 + st * s); int16_t u0 = uv[0] & 0x3fff, v0 = uv[1] & 0x3fff; int f = head[id];
                while (f >= 0 && (V[f].uv[0] != u0 || V[f].uv[1] != v0)) f = nxt[f];
                if (f < 0) {
                    const int32_t *p = (const int32_t *)QW(m, h->top + id), *nr = (const int32_t *)QW(m, h->top + n + id); const HleVert *hv = &h->v[id];
                    MVtx *o = &V[f = nv]; nxt[nv] = head[id]; head[id] = (int16_t)nv++; memset(o, 0, sizeof *o);
#ifdef __ARM_NEON
                    int32x4_t P = vsubq_s32(vld1q_s32(p), SH), N = vld1q_s32(nr); int16x4_t p4 = vmovn_s32(P), n4 = vmovn_s32(N);
                    far_ = vorrq_s32(far_, vorrq_s32(veorq_s32(vmovl_s16(p4), P), veorq_s32(vmovl_s16(n4), N)));
                    vst1_lane_s32((int32_t *)(void *)o->p, vreinterpret_s32_s16(p4), 0); vst1_lane_s16(&o->p[2], p4, 2);
                    vst1_lane_s32((int32_t *)(void *)o->n, vreinterpret_s32_s16(n4), 0); vst1_lane_s16(&o->n[2], n4, 2);
#else
                    for (int c = 0; c < 3; c++) { int x = p[c] - (c < 2 ? 16 * sh : 0); if (x != (int16_t)x || nr[c] != (int16_t)nr[c]) { gm_far = 1; GMNO(5); } o->p[c] = (int16_t)x; o->n[c] = (int16_t)nr[c]; }
#endif
                    o->uv[0] = u0; o->uv[1] = v0; o->p3 = (int16_t)sh;
                    for (int c = 0; c < hv->nb; c++) {
                        int g = 0; while (g < nb && e->ma[g] != hv->ma[c]) g++;
                        if (g == nb) { if (nb == MESH_MAXB) GMNO(6); e->ma[nb] = hv->ma[c];
#ifdef __ARM_NEON
                            lo[nb] = vdup_n_s16(32767); hi[nb] = vdup_n_s16(-32768); nb++; }
#else
                            for (int a_ = 0; a_ < 3; a_++) { lo[nb][a_] = 1e9f; hi[nb][a_] = -1e9f; } nb++; }
#endif
                        uint32_t w = hv->nb == 1 ? 255 : hv->w[c]; if (w > 255) GMNO(7);
                        o->b[c] = (uint8_t)g; o->w[c] = (uint8_t)w;
#ifdef __ARM_NEON
                        lo[g] = vmin_s16(lo[g], p4); hi[g] = vmax_s16(hi[g], p4);
#else
                        for (int a_ = 0; a_ < 3; a_++) { float x = o->p[a_] * (1.0f / 16); if (x < lo[g][a_]) lo[g][a_] = x; if (x > hi[g][a_]) hi[g][a_] = x; }
#endif
                    }
                    if (o->w[0] + o->w[1] + o->w[2] + o->w[3] != 255) GMNO(8);      /* the box test needs a true blend */
                }
                slot[s] = (int16_t)f;
            }
            d[k] = slot[s];
            int u0 = V[d[k]].uv[0], v0 = V[d[k]].uv[1];
            if (u0 < mu) mu = u0; if (v0 < mv) mv = v0; if (u0 > ux) ux = u0; if (v0 > vx) vx = v0;
        }
        if (mu < un) un = mu; if (mv < vn) vn = mv; if (mu > tu) tu = mu; if (mv > tv) tv = mv;
        if (d[0] == d[1] || d[1] == d[2] || d[0] == d[2]) continue;      /* no area */
        I[ni] = (uint16_t)d[0]; I[ni + 1] = (uint16_t)d[1]; I[ni + 2] = (uint16_t)d[2]; ni += 3;
    }
    e->nb = (uint16_t)nb; e->nv = nv; e->ni = ni; e->un = un; e->ux = ux; e->vn = vn; e->vx = vx; e->tu = tu; e->tv = tv;
#ifdef __ARM_NEON
    if (vgetq_lane_s32(far_, 0) | vgetq_lane_s32(far_, 1) | vgetq_lane_s32(far_, 2)) { gm_far = 1; GMNO(9); }
    for (int g = 0; g < nb; g++) { int32x4_t a = vsetq_lane_s32(0, vmovl_s16(lo[g]), 3), b = vsetq_lane_s32(0, vmovl_s16(hi[g]), 3);      /* centre and half size */
        vst1q_f32(e->c[g], vcvtq_n_f32_s32(vaddq_s32(b, a), 5)); vst1q_f32(e->e[g], vcvtq_n_f32_s32(vsubq_s32(b, a), 5)); }
#else
    for (int g = 0; g < nb; g++) for (int c = 0; c < 4; c++) { e->c[g][c] = c < 3 ? (lo[g][c] + hi[g][c]) * 0.5f : 0; e->e[g][c] = c < 3 ? (hi[g][c] - lo[g][c]) * 0.5f : 0; }
#endif
    if (sh) for (int g = 0; g < nb; g++) { e->c[g][0] += (float)sh; e->c[g][1] += (float)sh; }
    e->v = (MVtx *)(gm_mem + gm_wp); memcpy(e->v, V, nv * sizeof(MVtx)); gm_wp += nv * sizeof(MVtx);
    e->ix = (uint16_t *)(gm_mem + gm_wp); memcpy(e->ix, I, ni * 2); gm_wp = (gm_wp + ni * 2 + 15) & ~15u;
    return 1;
}

/* The outer pieces of the largest levels (the Plane of Hate: 630 a frame, all on the CPU until 23 Dec) lie past the 16 bits of a vertex's place, by
   a tenth: x and y less one whole number then, which the shader adds again (MVtx p3). CON_NOFAR=1: not */
unsigned long gm_farn;
static int gm_fill(MeshE *e, const VU *v, int q, const HleMesh *h) {
    gm_far = 0; int ok = gm_fill1(e, v, q, h, 0); if (ok || !gm_far) return ok;
    static int no = -1; if (no < 0) no = getenv("CON_NOFAR") != NULL;
    int lo = 1 << 30, hi = -(1 << 30); for (uint32_t i = 0; i < h->n; i++) { const int32_t *p = (const int32_t *)QW(v->mem, h->top + i); for (int k = 0; k < 2; k++) { if (p[k] < lo) lo = p[k]; if (p[k] > hi) hi = p[k]; } }
    if (no || lo < -400000 || hi > 400000) return 0;
    int sh = (lo + hi) / 32; if (lo - 16 * sh < -32768 || hi - 16 * sh > 32767) sh = lo < -32768 ? -((-32768 - lo + 15) / 16) : (hi - 32767 + 15) / 16;
    if (lo - 16 * sh < -32768 || hi - 16 * sh > 32767) return 0;
    ok = gm_fill1(e, v, q, h, sh); if (ok) { gm_farn++; gm_why[5] = gm_why[9] = 0; } return ok;
}

/* the screen box of the mesh (before the programs' bias): the corners of each matrix's box. A blended vertex lies
   between the points its matrices give. 0: a corner is at or behind the eye */
#ifdef __ARM_NEON
/* the same box, four corners at a time, with reciprocal estimates for the divides (8 VDIVs a matrix, ~15 cycles each,
   unpipelined on the A9, each after a VMRS stall for the w > 0 test): two Newton steps give about full float precision; the box
   is padded by a pixel anyway (CON_BOXCHECK=1: at most 0.0015 px apart inside the guard band). Vita3K runs VRECPE/VRECPS
   slowly: there it is ~2x slower than the divides. On the Vita (21 Dec A/B, 54 windows) it was also slower: DMA thread 48.8 against
   47.1 ms a frame. So the divides are the default; CON_BOXNEON=1: this one; CON_BOX_TOGGLE=1: A/B */
static inline float32x4_t rcp4(float32x4_t w) { float32x4_t r = vrecpeq_f32(w); r = vmulq_f32(r, vrecpsq_f32(w, r)); return vmulq_f32(r, vrecpsq_f32(w, r)); }
static inline float32x4_t lane4(float32x4_t v, int l) { return l == 0 ? vdupq_lane_f32(vget_low_f32(v), 0) : l == 1 ? vdupq_lane_f32(vget_low_f32(v), 1) : l == 2 ? vdupq_lane_f32(vget_high_f32(v), 0) : vdupq_lane_f32(vget_high_f32(v), 1); }
static int gm_box_div(const uint8_t *m, const MeshE *e, float bb[4], float *zmin);
static int gm_box(const uint8_t *m, const MeshE *e, float bb[4], float *zmin) {
    static int div = -1, tog; if (div < 0) { div = getenv("CON_BOXNEON") == NULL; tog = getenv("CON_BOX_TOGGLE") != NULL; }
    if (tog) { int d = (hw_frames_() / 1200) % 2; if (d != div) { div = d; fprintf(stderr, "[box] %s at vblank %llu\n", d ? "off" : "on", hw_frames_()); } }   /* A/B: the divides every other 20 s */
    if (div) return gm_box_div(m, e, bb, zmin);
    static const float sa[4] = {1, 1, -1, -1}, sb[4] = {1, -1, 1, -1};
    const float32x4_t SA = vld1q_f32(sa), SB = vld1q_f32(sb), Z = vdupq_n_f32(0);
    float32x4_t mnx = vdupq_n_f32(1e30f), mny = mnx, mnz = mnx, mxx = vdupq_n_f32(-1e30f), mxy = mxx; uint32x4_t ok = vdupq_n_u32(~0u);
    for (int g = 0; g < e->nb; g++) {
        const float *M = (const float *)QW(m, e->ma[g]);
        float32x4_t r0 = vld1q_f32(M), r1 = vld1q_f32(M + 4), r2 = vld1q_f32(M + 8), o = vld1q_f32(M + 12), c = vld1q_f32(e->c[g]), x = vld1q_f32(e->e[g]);
        o = vmlaq_lane_f32(o, r0, vget_low_f32(c), 0); o = vmlaq_lane_f32(o, r1, vget_low_f32(c), 1); o = vmlaq_lane_f32(o, r2, vget_high_f32(c), 0);
        r0 = vmulq_lane_f32(r0, vget_low_f32(x), 0); r1 = vmulq_lane_f32(r1, vget_low_f32(x), 1); r2 = vmulq_lane_f32(r2, vget_high_f32(x), 0);
        float32x4_t P[4], Q[4];                                    /* per component: the corners with +r2, with -r2 */
        for (int k = 0; k < 4; k++) { float32x4_t b = vmlaq_f32(vmlaq_f32(lane4(o, k), SA, lane4(r0, k)), SB, lane4(r1, k)), d = lane4(r2, k);
            P[k] = vaddq_f32(b, d); Q[k] = vsubq_f32(b, d); }
        ok = vandq_u32(ok, vandq_u32(vcgtq_f32(P[3], Z), vcgtq_f32(Q[3], Z)));   /* w > 0 (NaN fails too) */
        float32x4_t ip = rcp4(P[3]), iq = rcp4(Q[3]);
        float32x4_t x0 = vmulq_f32(P[0], ip), x1 = vmulq_f32(Q[0], iq), y0 = vmulq_f32(P[1], ip), y1 = vmulq_f32(Q[1], iq), z0 = vmulq_f32(P[2], ip), z1 = vmulq_f32(Q[2], iq);
        mnx = vbslq_f32(vcltq_f32(x0, mnx), x0, mnx); mnx = vbslq_f32(vcltq_f32(x1, mnx), x1, mnx);
        mxx = vbslq_f32(vcgtq_f32(x0, mxx), x0, mxx); mxx = vbslq_f32(vcgtq_f32(x1, mxx), x1, mxx);
        mny = vbslq_f32(vcltq_f32(y0, mny), y0, mny); mny = vbslq_f32(vcltq_f32(y1, mny), y1, mny);
        mxy = vbslq_f32(vcgtq_f32(y0, mxy), y0, mxy); mxy = vbslq_f32(vcgtq_f32(y1, mxy), y1, mxy);
        mnz = vbslq_f32(vcltq_f32(z0, mnz), z0, mnz); mnz = vbslq_f32(vcltq_f32(z1, mnz), z1, mnz);
    }
    uint32x2_t a2 = vand_u32(vget_low_u32(ok), vget_high_u32(ok)); if (!(vget_lane_u32(a2, 0) & vget_lane_u32(a2, 1))) return 0;
    float t[20]; vst1q_f32(t, mnx); vst1q_f32(t + 4, mny); vst1q_f32(t + 8, mxx); vst1q_f32(t + 12, mxy); vst1q_f32(t + 16, mnz);
    float r[5]; for (int i = 0; i < 5; i++) { float v = t[4 * i]; for (int l = 1; l < 4; l++) { float u = t[4 * i + l]; if (i == 2 || i == 3 ? u > v : u < v) v = u; } r[i] = v; }
    bb[0] = r[0] - 1; bb[1] = r[1] - 1; bb[2] = r[2] + 1; bb[3] = r[3] + 1; *zmin = r[4];
    static int chk = -1; if (chk < 0) chk = getenv("CON_BOXCHECK") != NULL;
    if (chk) { static unsigned long n, bad, okd; static float worst; float b2[4], z2; int o2 = gm_box_div(m, e, b2, &z2); n++;
        if (!o2) okd++;
        else { float d = 0; for (int i = 0; i < 4; i++) { float u = fabsf(b2[i] - bb[i]); if (u > d) d = u; } float dz = fabsf(z2 - *zmin) / (fabsf(z2) > 1 ? fabsf(z2) : 1);
            int near = fabsf(b2[0]) < 4096 && fabsf(b2[1]) < 4096 && fabsf(b2[2]) < 4096 && fabsf(b2[3]) < 4096;   /* outside: refused by the guard band either way */
            if (near && d > worst) worst = d; if (near && (d > 0.01f || dz > 1e-5f)) bad++; }
        if (n % 200000 == 0) fprintf(stderr, "[boxcheck] %lu boxes: %lu differ by over 0.01 px (worst %.4f), %lu where only the divide refused\n", n, bad, worst, okd); }
    return 1;
}
static int gm_box_div(const uint8_t *m, const MeshE *e, float bb[4], float *zmin) {
#else
static int gm_box(const uint8_t *m, const MeshE *e, float bb[4], float *zmin) {
#endif
    v4f mn = {1e30f, 1e30f, 1e30f, 1e30f}, mx = {-1e30f, -1e30f, -1e30f, -1e30f};
    for (int g = 0; g < e->nb; g++) {
        const uint8_t *M = (const uint8_t *)QW(m, e->ma[g]); v4f r0 = ldf(M), r1 = ldf(M + 16), r2 = ldf(M + 32), c = ldf(e->c[g]), x = ldf(e->e[g]);
        v4f o = ldf(M + 48); o = VADD(o, VMULL(r0, c, 0)); o = VADD(o, VMULL(r1, c, 1)); o = VADD(o, VMULL(r2, c, 2));
        r0 = VMULL(r0, x, 0); r1 = VMULL(r1, x, 1); r2 = VMULL(r2, x, 2);
        v4f a[4] = {VADD(r0, r1), r0 - r1, r1 - r0, -r0 - r1};
        for (int k = 0; k < 8; k++) {
            v4f P = VADD(o, a[k & 3]); P = k & 4 ? P - r2 : VADD(P, r2);
            float w = P[3]; if (!(w > 0)) return 0;
            P = VMULS(P, 1.0f / w); mn = sel(VLT(P, mn), P, mn); mx = sel(VGT(P, mx), P, mx);
        }
    }
    bb[0] = mn[0] - 1; bb[1] = mn[1] - 1; bb[2] = mx[0] + 1; bb[3] = mx[1] + 1; *zmin = mn[2];
    return 1;
}

/* A cheap bound first (Vita profile 21 Dec: the 8-corner box was 20% of the DMA thread): per bone, each of x, y, z, w of the
   box's points lies in o +- (|x0 r0| + |x1 r1| + |x2 r2|), so with w > 0 over the box, x/w lies between the four quotients of
   the ends: 2 divides a bone instead of 8. The bound holds the exact box, so where it passes the guard band and eye tests the
   exact box would too, and the decision is the same; otherwise the exact box decides. Its bb is looser (the worker's off-screen
   cull draws a few more). CON_BOXEXACT=1: the exact box always; CON_BOXIVCHECK=1: both, counting any decision that differs. */
static int gm_box_iv(const uint8_t *m, const MeshE *e, float bb[4], float *zmin) {
    v4f mn = {1e30f, 1e30f, 1e30f, 1e30f}, mx = {-1e30f, -1e30f, -1e30f, -1e30f}, z0 = {0, 0, 0, 0};
    for (int g = 0; g < e->nb; g++) {
        const uint8_t *M = (const uint8_t *)QW(m, e->ma[g]); v4f r0 = ldf(M), r1 = ldf(M + 16), r2 = ldf(M + 32), c = ldf(e->c[g]), x = ldf(e->e[g]);
        v4f o = ldf(M + 48); o = VADD(o, VMULL(r0, c, 0)); o = VADD(o, VMULL(r1, c, 1)); o = VADD(o, VMULL(r2, c, 2));
        r0 = VMULL(r0, x, 0); r1 = VMULL(r1, x, 1); r2 = VMULL(r2, x, 2);
        r0 = sel(VLT(r0, z0), -r0, r0); r1 = sel(VLT(r1, z0), -r1, r1); r2 = sel(VLT(r2, z0), -r2, r2);
        v4f R = VADD(VADD(r0, r1), r2), lo = o - R, hi = VADD(o, R);
        float wl = lo[3], wh = hi[3]; if (!(wl > 0)) return 0;
        float il = 1.0f / wl, ih = 1.0f / wh;
        v4f a = VMULS(lo, il), b = VMULS(lo, ih), cc = VMULS(hi, il), d = VMULS(hi, ih);
        v4f l2 = sel(VLT(a, b), a, b), h2 = sel(VGT(cc, d), cc, d);
        mn = sel(VLT(l2, mn), l2, mn); mx = sel(VGT(h2, mx), h2, mx);
    }
    bb[0] = mn[0] - 1; bb[1] = mn[1] - 1; bb[2] = mx[0] + 1; bb[3] = mx[1] + 1; *zmin = mn[2];
    return 1;
}

/* The bound's decision without its box (22 Dec): with the guard band gone (CON_GBGPU), the bound only decides "w > 0 and z >= 0
   over the whole box", i.e. lo.w > 0 and lo.z >= 0 per bone, no divides; the GS worker (mostly idle) makes the screen box for its
   off-screen cull from the record's matrices (bb[0] = NaN asks it to). CON_BBWORKER=0: the box here as before. */
static int gm_eye_ok(const uint8_t *m, const MeshE *e) {
    for (int g = 0; g < e->nb; g++) {
        const float *M = (const float *)QW(m, e->ma[g]); const float *c = e->c[g], *x = e->e[g];
        float ow = M[15] + M[3] * c[0] + M[7] * c[1] + M[11] * c[2], rw = fabsf(M[3] * x[0]) + fabsf(M[7] * x[1]) + fabsf(M[11] * x[2]);
        float oz = M[14] + M[2] * c[0] + M[6] * c[1] + M[10] * c[2], rz = fabsf(M[2] * x[0]) + fabsf(M[6] * x[1]) + fabsf(M[10] * x[2]);
        if (!(ow - rw > 0) || !(oz - rz >= 0)) return 0;
    }
    return 1;
}
#ifdef __ARM_NEON
/* gm_box_iv in NEON only: no generic vector ops (this GCC does those on the stack), the w > 0 check once per mesh
   instead of a flags transfer per bone, reciprocals by VRECPE + 2 Newton steps (~1e-7 relative, far inside the
   box's 1-pixel margin) instead of 2 VFP divides per bone. Same bound otherwise (CON_BOXIVNCHECK=1 compares). */
static int gm_box_ivn(const uint8_t *m, const MeshE *e, float bb[4], float *zmin) {
    float32x4_t mn = vdupq_n_f32(1e30f), mx = vdupq_n_f32(-1e30f); float32x2_t wm = vdup_n_f32(1e30f);
    for (int g = 0; g < e->nb; g++) {
        const float *M = (const float *)QW(m, e->ma[g]);
        float32x4_t r0 = vld1q_f32(M), r1 = vld1q_f32(M + 4), r2 = vld1q_f32(M + 8), o = vld1q_f32(M + 12);
        float32x4_t c = vld1q_f32(e->c[g]), x = vld1q_f32(e->e[g]);
        o = vaddq_f32(o, vmulq_lane_f32(r0, vget_low_f32(c), 0)); o = vaddq_f32(o, vmulq_lane_f32(r1, vget_low_f32(c), 1)); o = vaddq_f32(o, vmulq_lane_f32(r2, vget_high_f32(c), 0));
        float32x4_t R = vaddq_f32(vaddq_f32(vabsq_f32(vmulq_lane_f32(r0, vget_low_f32(x), 0)), vabsq_f32(vmulq_lane_f32(r1, vget_low_f32(x), 1))), vabsq_f32(vmulq_lane_f32(r2, vget_high_f32(x), 0)));
        float32x4_t lo = vsubq_f32(o, R), hi = vaddq_f32(o, R);
        float32x2_t w = vzip_f32(vget_high_f32(lo), vget_high_f32(hi)).val[1];      /* (lo.w, hi.w) */
        wm = vmin_f32(wm, w);
        float32x2_t r = vrecpe_f32(w); r = vmul_f32(r, vrecps_f32(w, r)); r = vmul_f32(r, vrecps_f32(w, r));
        float32x4_t a = vmulq_lane_f32(lo, r, 0), b = vmulq_lane_f32(lo, r, 1), cc = vmulq_lane_f32(hi, r, 0), d = vmulq_lane_f32(hi, r, 1);
        mn = vminq_f32(mn, vminq_f32(a, b)); mx = vmaxq_f32(mx, vmaxq_f32(cc, d));
    }
    float t[12] __attribute__((aligned(16))); vst1q_f32(t, mn); vst1q_f32(t + 4, mx); vst1_f32(t + 8, wm);
    if (!(t[8] > 0) || t[0] != t[0] || t[1] != t[1] || t[2] != t[2] || t[4] != t[4] || t[5] != t[5]) return 0;   /* behind the eye plane, or NaN */
    bb[0] = t[0] - 1; bb[1] = t[1] - 1; bb[2] = t[4] + 1; bb[3] = t[5] + 1; *zmin = t[2];
    return 1;
}
#else
#define gm_box_ivn gm_box_iv
#endif

void *gm_last_e, *gm_last_known;   /* known: a mesh found or built, drawn on the GPU or not (gif.c replay) */
int hle_gpumesh_ex(VU *v, uint32_t prog, void *known);
int hle_gpumesh(VU *v, uint32_t prog) { return hle_gpumesh_ex(v, prog, NULL); }
static int gm_dry;
int gm_gclip = -1;   /* CON_GPUCLIP=0: meshes that reach the eye or far plane run on the CPU, as before 23 Dec; CON_GPUCLIP_TOGGLE=1: every other 1200 vblanks */
static inline int gclip_on(void) {
    static int tg; if (gm_gclip < 0) { const char *x = getenv("CON_GPUCLIP"); gm_gclip = !x || x[0] != '0'; tg = getenv("CON_GPUCLIP_TOGGLE") != NULL;
        static const char *const old[] = {"CON_GBGPU", "CON_GBGPU_TOGGLE", "CON_BOXEXACT", "CON_BOXIVCHECK", "CON_BOXIV_TOGGLE", "CON_BOXIVNCHECK", "CON_BBWORKER", "CON_BBW_TOGGLE", "CON_AB4OLD"};
        for (unsigned k = 0; k < sizeof old / sizeof *old; k++) if (getenv(old[k])) gm_gclip = tg = 0; }
    if (tg) { int on = (hw_frames_() / 1200) % 2 == 0; if (on != gm_gclip) { gm_gclip = on; fprintf(stderr, "[c9] %s at vblank %llu\n", on ? "on" : "off", hw_frames_()); } }
    return gm_gclip; }
int gm_seg_of(const void *e) { uintptr_t o = (uintptr_t)e - (uintptr_t)gm_mem; return gm_mem && o < GM_ARENA ? (int)(o / GM_SEG) : -1; }
static void gm_fence(void) { if (gm_fseg != ~0u) { gsw_mesh_fence(&gm_spass[gm_fseg]); gm_fseg = ~0u; } }
/* empties segment s into the present one */
static void gm_evict(uint32_t s) {
    extern unsigned long long hw_frames; extern void rp_mesh_mark(uint32_t s, uint32_t since), rp_mesh_fix(uint32_t s, uint32_t to);
    uint8_t *b = gm_mem + s * GM_SEG; uint32_t fill = gm_sfill[s]; if (!fill) return;
    uint64_t t0 = k_now_ns(); uint32_t now = (uint32_t)hw_frames, top = (gm_cur + 1) * GM_SEG - 65536, lim = gm_wp + GM_SEG * 3 / 4;
    if (lim > top) lim = top;
    rp_mesh_mark(s, now > 600 ? now - 600 : 0);                   /* meshes of replayed pieces carry the piece's last use */
    for (int k = 0; k < 2; k++) { uint32_t since = k ? now > 600 ? now - 600 : 0 : now > 60 ? now - 60 : 0;
        for (uint32_t o = 0; o < fill; ) { MeshE *e = (MeshE *)(b + o); o += e->size;
            if (e->fwd || e->last < since || gm_wp + e->size > lim) continue;
            MeshE *n = (MeshE *)(gm_mem + gm_wp); memcpy(n, e, e->size); gm_wp += e->size;
            if (n->v) { n->v = (MVtx *)((uint8_t *)n + ((uint8_t *)e->v - (uint8_t *)e)); n->ix = (uint16_t *)((uint8_t *)n + ((uint8_t *)e->ix - (uint8_t *)e)); }
            e->fwd = n; gm_mv_n++; } }
    static MeshE *t[GM_TAB]; static uint32_t tk[GM_TAB]; memcpy(t, gm_tab, sizeof t); memcpy(tk, gm_tk, sizeof tk); memset(gm_tab, 0, sizeof gm_tab); gm_count = 0;
    for (uint32_t j = 0; j < GM_TAB; j++) { MeshE *e = t[j]; if (!e) continue;
        if ((uintptr_t)e - (uintptr_t)b < GM_SEG && !(e = e->fwd)) { gm_mv_drop++; continue; }
        uint32_t i = tk[j] & (GM_TAB - 1); while (gm_tab[i]) i = (i + 1) & (GM_TAB - 1); gm_tab[i] = e; gm_tk[i] = tk[j]; gm_count++; }
    rp_mesh_fix(s, gm_cur);
    for (int k = 0; k < 2; k++) { void **q = k ? &gm_last_known : &gm_last_e; MeshE *e = *q; if (e && (uintptr_t)e - (uintptr_t)b < GM_SEG) *q = e->fwd; }
    gm_sfill[s] = 0; gm_moves++; gm_spass[s] = 0; gm_fseg = s; gm_fser = gm_serial; gm_mv_ns += k_now_ns() - t0;
}
static void gm_room(void) {                                       /* 64 KB at gm_wp (a mesh with its data is smaller) */
    if (gm_fseg != ~0u && gm_serial != gm_fser) gm_fence();
    if (gm_wp + 65536 <= (gm_cur + 1) * GM_SEG && gm_count <= GM_TAB * 3 / 4) return;
    gm_sfill[gm_cur] = gm_wp - gm_cur * GM_SEG;
    uint32_t nx = (gm_cur + 1) % gm_ns; if (gm_fseg == nx) gm_fence();
    if (!gm_spass[nx]) { uint64_t t0 = k_now_ns(); while (!__atomic_load_n(&gm_spass[nx], __ATOMIC_ACQUIRE)) k_sleep_us(100); gm_mv_wait += k_now_ns() - t0; }
    gm_cur = nx; gm_wp = nx * GM_SEG; gm_sfill[nx] = 0; gm_evict((nx + 1) % gm_ns);
}
int hle_gpumesh_dry(VU *v, uint32_t prog, void *known) { gm_dry = 1; int r = hle_gpumesh_ex(v, prog, known); gm_dry = 0; return r; }   /* would it go to the GPU? records nothing */
static int gpumesh_(VU *v, uint32_t prog, void *known);
int hle_gpumesh_ex(VU *v, uint32_t prog, void *known) { volatile uint32_t *p = ph_ptr(); uint32_t sv = *p; *p = 15u << 24 | prog; int r = gpumesh_(v, prog, known); *p = sv; return r; }
/* 0230 and 0240 (ev): the shader needs lights that fade to nothing at their radius. A light whose radius^2 is negative is off; the scale being
   negative it gives nothing by itself. (0230 with one: left to the program, as ever) */
static int lights_ok(const uint8_t *m, const vf_t *F, int ev) {
    for (int k = 0; k < 4; k++) if (QW(m, 1020)[k] >> 23 != 0x4b000000u >> 23 || F[15].f[k] > 0 || (!ev && F[5].f[k] < 0)) return 0;
    return 1;
}
static void lights_put(float (*L)[4], const uint8_t *m, const vf_t *F, int pl, int ev) {
    memcpy(L, F[5].f, 128); memset(L[8], 0, 16 * (LT_N - 8));
    if (pl) { memcpy(L[0], QW(m, 1020), 16); memcpy(L[8], F[5].f, 16); memcpy(L[9], F[15].f, 16); memcpy(L[10], ev ? (const float *)(const void *)QW(m, 1015) : F[18].f, 16); }
    if (ev) { memcpy(L[11], F[14].f, 16); memcpy(L[12], F[17].f, 16); }
}
/* CON_240CHECK=1: what the shader makes of a 0240 mesh, worked out here, against what the program (run on a copy) put in its packet */
void hle0240_check(const VU *v, const uint8_t *m, const uint8_t *after) {
    static HleMesh h; static unsigned long n, nv, bad[4], no; static float w[4];
    uint32_t vi3 = v->top == 0x27b ? 0x181 : 0x2fc; if (!lights_ok(m, v->vf, 1) || !mesh_build(v, m, &h, 1)) { no++; return; }
    float L[LT_N][4]; lights_put(L, m, v->vf, 1, 1); for (int c = 0; c < 4; c++) L[0][c] -= 8388608.0f;
    const float (*M)[4] = (const float (*)[4])(const void *)v->vf[1].f; n++;
    for (uint32_t s = 0; s < h.ns; s++) { uint32_t a = vi3 + 1 + 4 * s; int id = hb_xy[(a + 2) & 0x3ff]; if (id < 0 || id != hb_rg[(a + 1) & 0x3ff]) continue;
        const int32_t *p = (const int32_t *)QW(m, v->top + id), *q = (const int32_t *)QW(m, v->top + h.n + id); float P[4], C[4], x[3] = {p[0] / 16.0f, p[1] / 16.0f, p[2] / 16.0f}, D[4];
        for (int c = 0; c < 4; c++) P[c] = M[0][c] * x[0] + M[1][c] * x[1] + M[2][c] * x[2] + M[3][c];
        for (int k = 0; k < 4; k++) { float dx = L[1][k] - x[0], dy = L[2][k] - x[1], dz = L[3][k] - x[2], d2 = dx * dx + dy * dy + dz * dz, l = (dx * q[0] + dy * q[1] + dz * q[2]) / 32768 * 255 / sqrtf(d2);
            float f = (d2 - L[8][k]) * L[9][k]; if (l < L[10][k]) l = L[10][k]; if (l > 1) l = 1; D[k] = f > 0 ? f * l : 0; if (D[k] > 1) D[k] = 1; }
        for (int c = 0; c < 4; c++) { C[c] = L[0][c]; for (int k = 0; k < 4; k++) C[c] += L[4 + k][c] * D[k]; C[c] = C[c] < 0 ? 0 : C[c] > 255 ? 255 : C[c]; }
        const uint32_t *o = QW(after, a), *g = QW(after, a + 1), *z = QW(after, a + 2); float X = P[0] / P[3], Y = P[1] / P[3];
        if (!(P[3] > 0) || fabsf(X) > 1000 || fabsf(Y) > 1000) continue;
        nv++; int b = 0; float e[2]; for (int c = 0; c < 2; c++) e[c] = (L[11][c] * q[0] + L[11][2 + c] * q[1] + L[12][c] * q[2]) / 16 + L[12][2 + c] + (c ? Y : X) * 0.07f;
        for (int c = 0; c < 2; c++) { float d = fabsf(e[c] * 16 - (float)(int32_t)o[c]); if (d > w[0]) w[0] = d; if (d > 2) b |= 1; }
        for (int c = 0; c < 4; c++) { float d = fabsf(C[c] - (float)(g[c] & 0xff)); if (d > w[1]) w[1] = d; if (d > 1.6f) b |= 2; }
        float dx = fabsf((X + 2048) * 16 - (float)(z[0] & 0xffff)), dy = fabsf((Y + 2048) * 16 - (float)(z[1] & 0xffff)); if (dx < dy) dx = dy; if (dx > w[2]) w[2] = dx; if (dx > 2) b |= 4;
        for (int k = 0; k < 3; k++) if (b >> k & 1) { if (bad[k]++ < 4) fprintf(stderr, "[240check] %s of vertex %d of %u: %.2f %.2f / %d %d; %.1f %.1f %.1f %.1f / %02x %02x %02x %02x; %.2f %.2f / %x %x; lights %g %g %g %g\n", k == 0 ? "glow uv" : k == 1 ? "colour" : "place", id, h.n, e[0] * 16, e[1] * 16, (int)o[0], (int)o[1],
            C[0], C[1], C[2], C[3], g[0] & 255, g[1] & 255, g[2] & 255, g[3] & 255, (X + 2048) * 16, (Y + 2048) * 16, z[0], z[1], L[8][0], L[8][1], L[8][2], L[8][3]); } }
    if (n % 20000 == 1) fprintf(stderr, "[240check] %lu meshes, %lu vertices; wrong: glow uv %lu, colour %lu, place %lu; furthest apart %.2f, %.2f, %.2f; not for the GPU %lu\n", n, nv, bad[0], bad[1], bad[2], w[0], w[1], w[2], no);
}
static int gpumesh_(VU *v, uint32_t prog, void *known) {   /* known: the mesh, found by its source (gif.c), no hashing */
    volatile uint32_t *ph_p_ = ph_ptr();
    static int tog; extern uint64_t k_now_ns(void);
#define on gm_on
    if (on < 0) {
#ifdef __vita__
        const char *s = getenv("CON_GPUMESH"); on = !s || s[0] != '0'; tog = getenv("CON_GPUMESH_TOGGLE") != NULL;
        if (on && !(gm_mem = malloc(GM_ARENA))) { fprintf(stderr, "[gpumesh] no memory: off\n"); on = 0; }
        if (getenv("CON_GMSEGS")) { gm_ns = (uint32_t)atoi(getenv("CON_GMSEGS")); if (gm_ns < 3 || gm_ns > GM_NSEG) gm_ns = GM_NSEG; }
        for (int k = 0; k < (int)GM_NSEG; k++) gm_spass[k] = 1;
#else
        on = 0;                                        /* the shader is written for the Vita only */
#endif
    }
    if (!on || (tog && (k_now_ns() / 10000000000ull) % 2 == 0)) return 0;
#undef on
    const uint8_t *m = v->mem; uint32_t top = v->top, n = v->itop, ev = prog == 0x240, q = prog == 0x220 || ev, pl = prog == 0x230 || ev, cmds = top + 3 * n + 2, st = 3 + q;
    if ((!pl && QW(m, 1019)[3] & 0xffff) || n == 0 || n + 2 > HLE_MAXV || cmds + 2 > 0x400) { gm_n[GM_OTHER]++; return 0; }
    uint32_t vi3 = top == 0x27b ? 0x181 : 0x2fc;
    const vf_t *F = v->vf;
    const float s255 = u2f(QW(m, 1023)[1]), lim = u2f(QW(m, 1023)[3]);
    if (pl) {                                        /* the shader needs lights that fade to nothing at their radius */
        if (!lights_ok(m, F, ev)) { gm_n[GM_LIGHT]++; return 0; }
    } else {
    if (lim != 8388863.0f || !(s255 > 0.00392f && s255 < 0.00393f)) { gm_n[GM_OTHER]++; return 0; }
    for (int k = 0; k < 4; k++) if (F[5].f[k] < 8388608.0f || F[9].f[k] < 0 || F[10].f[k] < 0 || F[11].f[k] < 0 || F[12].f[k] < 0) { gm_n[GM_LIGHT]++; return 0; }
    }
    const uint8_t *mm = pl ? (const uint8_t *)F[1].f : m;    /* where the matrices are */
    MeshE *e = known; uint64_t k1 = 0; uint32_t i = 0;
    { static int rc = -1; if (rc < 0) rc = getenv("CON_RRCHECK") != NULL;   /* a rerun's mesh from the record: the keys of what is in VU memory now agree? */
      if (rc && e && gm_rr_now) { uint64_t c1 = gm_key1(m, top, n) ^ prog; int ok = c1 == e->k1 && gm_key2(m, cmds, e->clen, vi3, st, e->nl) == e->k2;
          static unsigned long nok, nbad; ok ? nok++ : nbad++; if (((nok + nbad) & 4095) == 0 || (!ok && nbad < 5)) fprintf(stderr, "[rrcheck] %lu agree, %lu differ\n", nok, nbad); } }
    gm_rr_now = 0;
    if (e) gm_kn++; else { extern int rp_ctx_now(void); extern unsigned long gm_hby[4]; gm_hk++; gm_hq += 2 * n + 2; gm_hby[rp_ctx_now()]++; }
    if (!e) { *ph_p_ = 21u << 24 | prog; k1 = gm_key1(m, top, n) ^ prog; i = (uint32_t)k1 & (GM_TAB - 1); }
    if (!e) for (; (e = gm_tab[i]); i = (i + 1) & (GM_TAB - 1))
        if (gm_probe++, gm_tk[i] == (uint32_t)k1 && e->k1 == k1 && gm_key2(m, cmds, e->clen, vi3, st, e->nl) == e->k2) break;
    if (!e) {
        static HleMesh h;
        uint64_t tb0 = k_now_ns(); int bok = mesh_build(v, m, &h, pl); gm_tb[0] += k_now_ns() - tb0;
        if (!bok || hb_p + 1 + q > 0x400 || hb_p < cmds || vi3 + st * h.ns > 0x400) { gm_n[GM_OTHER]++; return 0; }
        tb0 = k_now_ns(); gm_room(); i = (uint32_t)k1 & (GM_TAB - 1); while (gm_tab[i]) i = (i + 1) & (GM_TAB - 1);
        uint32_t w0 = gm_wp; e = (MeshE *)(gm_mem + gm_wp); memset(e, 0, sizeof *e); gm_wp += (sizeof *e + 15) & ~15u;
        e->k1 = k1; e->nl = h.ns; e->clen = hb_p + 1 + q - cmds; e->k2 = gm_key2(m, cmds, e->clen, vi3, st, e->nl);
        e->lnb = hb_last.nb; memcpy(e->lma, hb_last.ma, sizeof e->lma); memcpy(e->lw, hb_last.w, sizeof e->lw);
        e->ok = (uint8_t)gm_fill(e, v, q, &h); gm_tab[i] = e; gm_tk[i] = (uint32_t)k1; gm_count++; gm_built++;
        gm_tb[1] += k_now_ns() - tb0; gm_tb[2]++;
        e->size = gm_wp - w0; gm_sfill[gm_cur] = gm_wp - gm_cur * GM_SEG; gm_used = 0; for (uint32_t k = 0; k < GM_NSEG; k++) gm_used += gm_sfill[k];
    }
    { extern unsigned long long hw_frames; uint32_t now = (uint32_t)hw_frames; if (now - e->last > 20) e->last = now; }   /* (not each time: the GS worker reads this line) */
    if (!e->ok) { gm_n[GM_BAD]++; return 0; }
    gm_last_known = e;
    float bb[4] = {0}, zmin = 0; *ph_p_ = 16u << 24 | prog;
    if (e->ni && gclip_on()) { bb[0] = __builtin_nanf(""); gm_ivok++; }     /* the shader drops the triangles the clip pass would; the GS worker makes the box */
    else if (e->ni) {
        float g = (pl ? v->vi[11] : QW(m, 1022)[3] & 0xffff) ? 1000.0f : 2040.0f;      /* the clip pass's limit, else the GS's 12-bit range */
        static int ivm = -1, ivt; if (ivm < 0) { ivm = getenv("CON_BOXEXACT") ? 0 : getenv("CON_BOXIVCHECK") ? 2 : 1; ivt = getenv("CON_BOXIV_TOGGLE") != NULL; }
        { extern int con_ab4old(void); int s4 = con_ab4old(); if (s4 >= 0) ivm = s4 != 1; }
        if (ivt) { int on = (hw_frames_() / 1200) % 2 == 0; if (on != ivm) { ivm = on; fprintf(stderr, "[box] %s at vblank %llu\n", on ? "on" : "off", hw_frames_()); } }   /* A/B: the bound every other 20 s */
        static int ivn = -1, ivnc; if (ivn < 0) { ivn = getenv("CON_BOXIVN") != NULL; ivnc = getenv("CON_BOXIVNCHECK") != NULL; }
        { extern int con_ab4old(void); int s4 = con_ab4old(); if (s4 >= 0) ivn = 0; }
        if (ivnc && ivm) { float b1[4], b2[4], z1, z2; int k1 = gm_box_iv(mm, e, b1, &z1), k2 = gm_box_ivn(mm, e, b2, &z2); static unsigned long n, nd, nb;
            n++; if (k1 != k2) nd++; else if (k1) for (int k = 0; k < 4; k++) if (fabsf(b1[k] - b2[k]) > 0.01f + 1e-5f * fabsf(b1[k])) { nb++; if (nb < 6) fprintf(stderr, "[boxivn] %d: %g vs %g\n", k, b1[k], b2[k]); break; }
            if (!(n & 65535)) fprintf(stderr, "[boxivn] %lu compared: %lu decided differently, %lu boxes apart\n", n, nd, nb); }
        /* the guard band (22 Dec): the program's clip pass drops whole triangles past it, so such meshes ran on the CPU (~11% of meshes
           in-game, plus a rerun of their piece). The GPU draws them whole instead: what is on screen is the same unless a dropped
           triangle also covered the screen (then the PS2 showed a hole). Vita3K: DMA thread -5..7%, pictures alike. CON_GBGPU=0: as
           before; CON_GBGPU_TOGGLE=1: A/B every 20 s ([c9] lines). The eye-plane test stays (the shader divides by w itself). */
        static int gbg = -1, gbt; if (gbg < 0) { const char *x = getenv("CON_GBGPU"); gbg = !x || x[0] != '0'; gbt = getenv("CON_GBGPU_TOGGLE") != NULL; }
        { extern int con_ab4old(void); int s4 = con_ab4old(); if (s4 >= 0) gbg = s4 != 1; }
        if (gbt) { int on = (hw_frames_() / 1200) % 2 == 0; if (on != gbg) { gbg = on; fprintf(stderr, "[c9] %s at vblank %llu\n", on ? "on" : "off", hw_frames_()); } }
        if (gbg) g = 1e30f;
        static int bbw = -1, bbt; if (bbw < 0) { const char *x = getenv("CON_BBWORKER"); bbw = !x || x[0] != '0'; bbt = getenv("CON_BBW_TOGGLE") != NULL; }
        if (bbt) { int on = (hw_frames_() / 1200) % 2 == 0; if (on != bbw) { bbw = on; fprintf(stderr, "[c9] %s at vblank %llu\n", on ? "on" : "off", hw_frames_()); } }
        { extern int con_ab4old(void); int s4 = con_ab4old(); if (s4 >= 0) bbw = s4 != 1 && s4 != 3; }
        int iv;
        if (bbw && gbg && ivm == 1 && !ivnc) { iv = gm_eye_ok(mm, e); if (iv) bb[0] = __builtin_nanf(""); }
        else iv = ivm && (ivn ? gm_box_ivn(mm, e, bb, &zmin) : gm_box_iv(mm, e, bb, &zmin)) && !(bb[0] < -g || bb[1] < -g || bb[2] > g || bb[3] > g || zmin < 0);
        if (iv) gm_ivok++;
        if (!iv || ivm == 2) {
            float b2[4], z2; int ex = gm_box(mm, e, b2, &z2), ok = ex && !(b2[0] < -g || b2[1] < -g || b2[2] > g || b2[3] > g || z2 < 0);
            if (iv && !ok) gm_ivbad++;                  /* (CON_BOXIVCHECK) the bound passed where the exact box refuses: never, by the maths */
            if (!iv) { gm_ivx++; memcpy(bb, b2, 16); zmin = z2;
                if (!ex) { gm_n[GM_EYE]++; return 0; }
                if (!ok) { gm_n[GM_BOX]++; return 0; } }
        }
    }
    { static int sp = -1; if (sp < 0) sp = getenv("CON_PHSPLIT") != NULL; if (sp) *ph_p_ = 24u << 24 | prog; }
    if (bb[0] == bb[0]) for (int k = 0; k < 4; k++) bb[k] = bb[k] < -8192 ? -8192 : bb[k] > 8192 ? 8192 : bb[k];   /* (CON_GBGPU: past the guard band; the worker makes 1/16-pixel ints of it) */
    if (gm_dry) return 1;
    gm_bm += e->nb;
    static int lt_off = -1;
    static int lt_chk; if (lt_off < 0) { lt_off = getenv("CON_NOLTSAME") != NULL; lt_chk = getenv("CON_LTCHECK") != NULL; }
    float L[LT_N][4] __attribute__((aligned(16)));                   /* the lights, as the shader takes them */
    lights_put(L, m, F, pl, ev);
    for (int c = 0; c < 4; c++) L[0][c] -= 8388608.0f;
    *ph_p_ = 17u << 24 | prog;
    for (int k = q; k >= 0; k--) {
        int same = lt_have && !lt_off && !memcmp(L, last_lt, sizeof L), would = 0;
        if (lt_chk && same) { same = 0; would = 4; }                 /* CON_LTCHECK: send them anyway, marked: the worker compares with what it kept */
        uint32_t nq = ((uint32_t)(same ? offsetof(MeshRec, lt) : sizeof(MeshRec)) + 64 * e->nb + 15) / 16;                                   /* 0220: the tag at p + 1, the fixed packet, the tag at p */
        *ph_p_ = 22u << 24 | prog; MeshRec *r = gsw_mesh_room(nq, prog); *ph_p_ = 17u << 24 | prog;
        if (!r) return 0;                                            /* no worker (CON_GSSYNC): k is still the first */
        memcpy(r->bb, bb, 16); r->e = e; r->pass = k; r->plit = (uint16_t)(pl | (same ? MR_SAMELT : 0) | would | ((pl ? v->vi[11] : QW(m, 1022)[3] & 0xffff) ? 0 : MR_NOLIM));
        float env[4] = {0, 0, 0, 1.0f / 16};
        if (e->env[k] && ev) { env[0] = env[1] = 1; env[3] = 0; }
        else if (e->env[k]) { env[0] = u2f(QW(m, 1022)[0]) * 64.0f; env[1] = u2f(QW(m, 1022)[1]) * 64.0f; env[2] = 192; env[3] = 0; }
        memcpy(r->env, env, 16);
        if (!same) memcpy(r->lt, L, sizeof L);
        float (*rm)[16] = same ? (float (*)[16])(void *)r->lt : r->m;
        for (int g = 0; g < e->nb; g++) memcpy(rm[g], QW(mm, e->ma[g]), 64);
        *ph_p_ = 25u << 24 | prog; gsw_mesh_commit(r);
        if (!same && !would) { memcpy(last_lt, L, sizeof L); lt_have = 1; }
        if (k) gif_path1(0x3f6);
    }
    if (!q && !pl) {
        *ph_p_ = 24u << 24 | prog; HleVert lv; float M[4][4]; lv.nb = e->lnb; memcpy(lv.ma, e->lma, sizeof lv.ma); memcpy(lv.w, e->lw, sizeof lv.w);
        mat_of(v, m, &lv, M); memcpy(v->vf[17].f, M[1], 16); memcpy(v->vf[18].f, M[2], 16);
    }
    if (ev) memcpy(v->vf[18].f, QW(m, 1015), 16);                    /* what it leaves there, and 0230 takes for its lights' floor */
    gm_n[GM_OK]++; gm_last_e = e;
    return 1;
}

/* A replayed piece's entries from i on as one record (gpu.h PBat, gif.c rp_try). Returns the end of what was sent; i: entry i has to go the
   old way (its box reaches the eye plane: the exact box decides, or the program runs); -1: this piece cannot go as one now (lights or
   constants the shader has no form for, a diagnostic switch that needs the old path). */
void *gsw_piece_room(uint32_t nq, uint32_t range); void gsw_piece_commit(void *p);
unsigned long gp_sent, gp_ent, gp_split, gp_no;
/* w > 0 and z >= 0 over the boxes of all the piece's meshes, a box per matrix (gm_eye_ok's bound) */
static int gm_eye_all(const uint8_t *mm, const PBat *b) {
#ifdef __ARM_NEON
    float32x4_t mn = vdupq_n_f32(1e30f);
    for (uint32_t g = 0; g < b->nmat; g++) {
        const float *M = (const float *)QW(mm, b->ma[g]), *c = b->box[2 * g];
        float32x4_t r0 = vld1q_f32(M), r1 = vld1q_f32(M + 4), r2 = vld1q_f32(M + 8), o = vld1q_f32(M + 12), C = vld1q_f32(c), X = vld1q_f32(c + 4);
        o = vmlaq_lane_f32(o, r0, vget_low_f32(C), 0); float32x4_t R = vabsq_f32(vmulq_lane_f32(r0, vget_low_f32(X), 0));
        o = vmlaq_lane_f32(o, r1, vget_low_f32(C), 1); R = vaddq_f32(R, vabsq_f32(vmulq_lane_f32(r1, vget_low_f32(X), 1)));
        o = vmlaq_lane_f32(o, r2, vget_high_f32(C), 0); R = vaddq_f32(R, vabsq_f32(vmulq_lane_f32(r2, vget_high_f32(X), 0)));
        mn = vminq_f32(mn, vsubq_f32(o, R)); }                       /* (NaN stays NaN: refused below) */
    float t[2]; vst1_f32(t, vget_high_f32(mn)); return t[0] >= 0 && t[1] > 0;
#else
    for (uint32_t g = 0; g < b->nmat; g++) {
        const float *M = (const float *)QW(mm, b->ma[g]), *c = b->box[2 * g], *x = b->box[2 * g + 1];
        float ow = M[15] + M[3] * c[0] + M[7] * c[1] + M[11] * c[2], rw = fabsf(M[3] * x[0]) + fabsf(M[7] * x[1]) + fabsf(M[11] * x[2]);
        float oz = M[14] + M[2] * c[0] + M[6] * c[1] + M[10] * c[2], rz = fabsf(M[2] * x[0]) + fabsf(M[6] * x[1]) + fabsf(M[10] * x[2]);
        if (!(ow - rw > 0) || !(oz - rz >= 0)) return 0; }
    return 1;
#endif
}
int gm_piece(VU *v, const PBat *b, uint32_t i) {
    static int on = -1;
    if (on < 0) { static const char *const old[] = {"CON_NOPIECE", "CON_GPUMESH_TOGGLE", "CON_AB4OLD", "CON_BOXIV_TOGGLE", "CON_BOXEXACT", "CON_BOXIVCHECK", "CON_BOXIVNCHECK", "CON_GBGPU", "CON_GBGPU_TOGGLE",
                                                    "CON_BBWORKER", "CON_BBW_TOGGLE", "CON_NOLTSAME", "CON_LTCHECK", "CON_RRCHECK", "CON_NOHLE"};
        on = 1; for (unsigned k = 0; k < sizeof old / sizeof *old; k++) if (getenv(old[k])) on = 0; }
    if (!on || gm_on <= 0) return -1;
    const uint8_t *m = v->mem; const vf_t *F = v->vf; const float s255 = u2f(QW(m, 1023)[1]), lim = u2f(QW(m, 1023)[3]);
    const int ev = b->pl && b->two;
    if (b->pl) { if (!lights_ok(m, F, ev)) { gp_no++; return -1; } }
    else {
        if ((QW(m, 1019)[3] & 0xffff) || lim != 8388863.0f || !(s255 > 0.00392f && s255 < 0.00393f)) { gp_no++; return -1; }
        for (int k = 0; k < 4; k++) if (F[5].f[k] < 8388608.0f || F[9].f[k] < 0 || F[10].f[k] < 0 || F[11].f[k] < 0 || F[12].f[k] < 0) { gp_no++; return -1; } }
    uint32_t npk = 0;
    if (b->two) {                                                    /* the packet between a mesh's two passes, as gif_path1 reads it */
        for (;;) { const uint32_t *t = QW(m, 0x3f6 + npk); uint32_t nl = t[0] & 0x7fff, fl = t[1] >> 26 & 3, nr = t[1] >> 28; if (!nr) nr = 16;
            npk += 1 + (fl == 0 ? nl * nr : fl == 1 ? (nl * nr + 1) / 2 : nl); if (npk > 10) { gp_no++; return -1; } if (t[0] >> 15 & 1) break; if (npk == 10) { gp_no++; return -1; } } }
    volatile uint32_t *ph = ph_ptr(); uint32_t sv = *ph; *ph = 16u << 24;
    const uint8_t *mm = b->pl ? (const uint8_t *)F[1].f : m; uint32_t end = b->n;
    if (!gclip_on() && !gm_eye_all(mm, b)) {
        for (end = i; end < b->n; end++) { const PEnt *x = &b->ent[end]; if ((x->a & 3) && ((const MeshE *)x->p)->ni && !gm_eye_ok(mm, x->p)) break; }
        if (end < b->n) gp_split++;
        if (end == i) { *ph = sv; return (int)i; } }
    *ph = 17u << 24;
    float L[LT_N][4] __attribute__((aligned(16)));                   /* the lights, as gpumesh_ */
    lights_put(L, m, F, b->pl, ev);
    for (int c = 0; c < 4; c++) L[0][c] -= 8388608.0f;
    int same = lt_have && !memcmp(L, last_lt, sizeof L);
    PRec *r = gsw_piece_room(sizeof(PRec) / 16 + npk + (same ? 0 : LT_N) + 4 * b->nmat, i | end << 16);
    if (!r) { *ph = sv; return -1; }                                 /* no worker (CON_GSSYNC) */
    r->b = b; r->f = (same ? PR_SAMELT : 0) | ((b->pl ? v->vi[11] : QW(m, 1022)[3] & 0xffff) ? 0 : PR_NOLIM); r->npk = npk;
    r->env[0] = u2f(QW(m, 1022)[0]) * 64.0f; r->env[1] = u2f(QW(m, 1022)[1]) * 64.0f; r->env[2] = 192; r->env[3] = 0;
    if (ev) { r->env[0] = r->env[1] = 1; r->env[2] = 0; memcpy(v->vf[18].f, QW(m, 1015), 16); }
    uint8_t *o = (uint8_t *)(r + 1);
    if (npk) { memcpy(o, QW(m, 0x3f6), 16 * npk); o += 16 * npk; }
    if (!same) { memcpy(o, L, sizeof L); o += sizeof L; memcpy(last_lt, L, sizeof L); lt_have = 1; }
#ifdef __ARM_NEON
    for (uint32_t g = 0; g < b->nmat; g++, o += 64) { const uint32_t *s = QW(mm, b->ma[g]); uint32_t *d = (uint32_t *)o;
        uint32x4_t a0 = vld1q_u32(s), a1 = vld1q_u32(s + 4), a2 = vld1q_u32(s + 8), a3 = vld1q_u32(s + 12); vst1q_u32(d, a0); vst1q_u32(d + 4, a1); vst1q_u32(d + 8, a2); vst1q_u32(d + 12, a3); }
#else
    for (uint32_t g = 0; g < b->nmat; g++, o += 64) memcpy(o, QW(mm, b->ma[g]), 64);
#endif
    gsw_piece_commit(r);
    gp_sent++; gp_ent += end - i;
    { uint32_t k = b->nm; if (end - i != b->n) { k = 0; for (uint32_t j = i; j < end; j++) k += (b->ent[j].a & 3) != 0; } gm_n[GM_OK] += k; gm_kn += k; gm_ivok += k; }
    if (!b->pl) for (uint32_t k = end; k-- > i; ) if ((b->ent[k].a & 3) == 1) {   /* what the last 0210 leaves (gpumesh_): only the last one's is ever read */
        const MeshE *e = b->ent[k].p; HleVert lv; float M[4][4]; lv.nb = e->lnb; memcpy(lv.ma, e->lma, sizeof lv.ma); memcpy(lv.w, e->lw, sizeof lv.w);
        mat_of(v, m, &lv, M); memcpy(v->vf[17].f, M[1], 16); memcpy(v->vf[18].f, M[2], 16); break; }
    *ph = sv; return (int)end;
}
/* CON_PIECECHECK (gif.c): the lights' state, so that both ways can run on the same start */
void gm_lt_swap(void *save, int put) { struct S { float l[LT_N][4]; int h; } *s = save; if (put) { memcpy(last_lt, s->l, sizeof last_lt); lt_have = s->h; } else { memcpy(s->l, last_lt, sizeof last_lt); s->h = lt_have; } }

/* gif.c's piece replay: 1 if a quadword the draw reads live (matrices, the constants at 0x3f0-0x3ff) is in wr,
   a bitmap of the quadwords the piece itself unpacked into, so a replay could not give it this draw's value */
int gm_reads_wr(const void *ep, uint32_t prog, const uint32_t *wr) {
    const MeshE *e = ep;
#define WR(a) ((a) < 1024 && (wr[(a) >> 5] >> ((a) & 31) & 1))
    for (uint32_t a = 0x3f6; a < 0x400; a++) if (WR(a)) return 1;
    if (prog >= 0x230) return 0;                       /* matrices in registers */
    for (int g = 0; g < e->nb; g++) for (uint32_t k = 0; k < 4; k++) if (WR(e->ma[g] + k)) return 1;
    for (int g = 0; g < e->lnb; g++) for (uint32_t k = 0; k < 4; k++) if (WR(e->lma[g] + k)) return 1;
    return 0;
#undef WR
}
/* the quadwords a draw of mesh ep reads live (gif.c replay): returns how many, up to max */
int gm_reads_list(const void *ep, uint32_t prog, uint16_t *out, int max) {
    const MeshE *e = ep; int n = 0;
    for (uint32_t a = 0x3f6; a < 0x400 && n < max; a++) out[n++] = (uint16_t)a;   /* (0x3f0-0x3f5 only the VU program reads: 0230 pieces unpack 0x3f2 before every mesh; a rerun unpacks them itself) */
    if (prog >= 0x230) return n;
    for (int g = 0; g < e->nb; g++) for (uint32_t k = 0; k < 4 && n < max; k++) out[n++] = (uint16_t)((e->ma[g] + k) & 0x3ff);
    for (int g = 0; g < e->lnb; g++) for (uint32_t k = 0; k < 4 && n < max; k++) out[n++] = (uint16_t)((e->lma[g] + k) & 0x3ff);
    return n;
}

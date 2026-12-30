/* The water's and the lava's surface (VU1 programs 01b0, 01c0) drawn by the GPU (23 Dec). drawWaterPatch sends each patch as a matrix and
   32 rows of 32 heights, one run of 01c0 a row: 1200-1900 runs a frame in the lava caves, 7 us each in Vita3K, and as many packets of 62
   vertices for the GS worker: 19 ms a frame on either thread there, three times that on the Vita. All patches of one kind of water have the
   same heights; only their matrices differ. So: one mesh per set of heights (31 x 31 points, in GPU memory), and a record of 5 quadwords per
   patch, drawn as a model mesh with one matrix, no normals and the GS's RGBAQ as its light.
   Point n of row r (both 1 .. 31): (h / 16, (n - 1) w, r w), w in the packet's tag; UV = 32 + .04992 * (the height of row r - 1, of point
   n - 1, less this one). The first rows and points are only the others' neighbours.
   CON_NOWATER=1: the programs; CON_WATER_TOGGLE=1: every other 10 s; CON_WATCHECK=1: the programs, compared with what the shader would make. */
#include <stdio.h>
#include <malloc.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "ee.h"
#include "vu.h"
#include "gpu.h"
#include "hle_mesh.h"
#if defined(__ARM_NEON) && defined(__vita__)
#include <arm_neon.h>
extern unsigned long long hw_frames; uint64_t k_now_ns(void);
void gsw_mesh_fence(volatile int *p); void *gsw_water_room(void); void gsw_mesh_commit(void *p);
extern uint8_t *gx_wat; extern uint32_t gx_wat_n; int gx_wat_free(uint32_t i);       /* gxm_be.inc: room for the meshes, WAT_SZ each */
typedef struct { MeshE e; int16_t h[32][32] __attribute__((aligned(16))); uint64_t k; uint32_t last; } WSlot;   /* last: the group of its last use, 0: none */
static WSlot *ws; static uint32_t ws_next, gr = 1; static unsigned long long gr_vb; static volatile int gr_ok[16];
static unsigned long wn[6];                                  /* patches; meshes made, found; left to the programs: no slot, not as expected, no worker */
extern unsigned long gs_wat_seen; static int on = -1, tog, chk; static uint64_t w_ns;
static WSlot *wc; static int wc_row; static float wc_m[4][4]; static int wc_nl;             /* CON_WATCHECK */

static int slot_free(uint32_t i) {
    uint32_t l = ws[i].last; if (!l) return 1;
    if (l == gr || (gr - l < 16 && !__atomic_load_n(&gr_ok[l & 15], __ATOMIC_ACQUIRE))) return 0;    /* the render thread has yet to draw it */
    return gx_wat_free(i);                                    /* the GPU too */
}
static WSlot *water_mesh(const uint32_t *W) {
    uint32x4_t a = vdupq_n_u32(2166136261u), b = vdupq_n_u32(0x9e3779b9u); const uint32x4_t p = vdupq_n_u32(16777619u);
    for (int r = 0; r < 32; r++) { const uint32_t *q = W + 20 * r + 4;
        a = vmlaq_u32(vld1q_u32(q), a, p); b = vmlaq_u32(vld1q_u32(q + 4), b, p); a = veorq_u32(vmlaq_u32(vld1q_u32(q + 8), a, p), vshrq_n_u32(b, 15)); b = veorq_u32(vmlaq_u32(vld1q_u32(q + 12), b, p), vshrq_n_u32(a, 13)); }
    a = vmlaq_u32(vextq_u32(b, b, 1), a, p); uint32x2_t d = vmla_u32(vget_low_u32(a), vget_high_u32(a), vget_low_u32(p)); uint64_t k = vget_lane_u64(vreinterpret_u64_u32(d), 0);
    for (uint32_t j = 1; j <= gx_wat_n; j++) { WSlot *s = &ws[(ws_next + gx_wat_n - j) % gx_wat_n]; if (!s->last || s->k != k) continue;
        int r = 0; while (r < 32 && !memcmp(s->h[r], W + 20 * r + 4, 64)) r++;
        if (r == 32) { wn[2]++; s->last = gr; return s; } }
    uint32_t j = 0; while (j < gx_wat_n && !slot_free((ws_next + j) % gx_wat_n)) j++;
    if (j == gx_wat_n) { wn[3]++; return NULL; }
    uint32_t i = (ws_next + j) % gx_wat_n; ws_next = (i + 1) % gx_wat_n; WSlot *s = &ws[i]; MeshE *e = &s->e; wn[1]++;
    for (int r = 0; r < 32; r++) memcpy(s->h[r], W + 20 * r + 4, 64);
    s->k = k; s->last = gr;
    uint32_t *o = (uint32_t *)(void *)e->v; int16x8_t lo = vdupq_n_s16(32767), hi = vdupq_n_s16(-32768); uint16x8_t ulo = vdupq_n_u16(65535), uhi = vdupq_n_u16(0);
    const float32x4_t f = vdupq_n_f32(0.0499200001358986f), bias = vdupq_n_f32(32.0f), sx = vdupq_n_f32(16.0f); static const int16_t y0[8] = {0, 16, 32, 48, 64, 80, 96, 112};
    for (int r = 1; r < 32; r++) {
        const int16_t *h = s->h[r], *q = s->h[r - 1]; int16x8_t y = vld1q_s16(y0), z = vreinterpretq_s16_u32(vdupq_n_u32((uint32_t)r * 16));
        for (int n = 1; n < 32; n += 8, y = vaddq_s16(y, vdupq_n_s16(128))) {
            int m = n == 25 ? 7 : 8; int16x8_t c = m == 8 ? vld1q_s16(h + n) : vextq_s16(vld1q_s16(h + 24), vdupq_n_s16(h[31]), 1), t = m == 8 ? vld1q_s16(q + n) : vextq_s16(vld1q_s16(q + 24), vdupq_n_s16(q[31]), 1), l = vld1q_s16(h + n - 1);
            uint16x8_t uv[2];
            for (int k = 0; k < 2; k++) { int16x8_t g = k ? l : t;
#define UV1(H) vmovn_u32(vreinterpretq_u32_s32(vcvtq_s32_f32(vmulq_f32(vaddq_f32(vmulq_f32(vcvtq_n_f32_s32(vsubl_s16(H(g), H(c)), 4), f), bias), sx))))
                uv[k] = vandq_u16(vcombine_u16(UV1(vget_low_s16), UV1(vget_high_s16)), vdupq_n_u16(0x3fff)); }      /* (the register keeps 14 bits) */
            if (m == 7) { c = vsetq_lane_s16(h[31], c, 7); uv[0] = vsetq_lane_u16(vgetq_lane_u16(uv[0], 6), uv[0], 7); uv[1] = vsetq_lane_u16(vgetq_lane_u16(uv[1], 6), uv[1], 7); }
            lo = vminq_s16(lo, c); hi = vmaxq_s16(hi, c); uint16x8x2_t z2 = vzipq_u16(uv[0], uv[1]); int16x8x2_t py = vzipq_s16(c, y);
            uint16x8_t mn = vminq_u16(uv[0], uv[1]), mx = vmaxq_u16(uv[0], uv[1]); ulo = vminq_u16(ulo, mn); uhi = vmaxq_u16(uhi, mx);
            const uint32x4_t zz = vreinterpretq_u32_s16(z), ff = vdupq_n_u32(255); const uint32x2_t no = vdup_n_u32(0);
            for (int k = 0; k < 2; k++) {                     /* four vertices: height, y; z; no normal; weight 255; UV; matrix 0 */
                uint32x4x2_t A = vzipq_u32(vreinterpretq_u32_s16(py.val[k]), zz), B = vzipq_u32(ff, vreinterpretq_u32_u16(z2.val[k]));
#define VX(j, D) vst1q_u32(o, vcombine_u32(D(A.val[j]), no)); vst1q_u32(o + 4, vcombine_u32(D(B.val[j]), no)); o += 8;
                VX(0, vget_low_u32) VX(0, vget_high_u32) VX(1, vget_low_u32) if (k && m == 7) break; VX(1, vget_high_u32) }
        } }
    int16_t a0[8], a1[8]; uint16_t b0[8], b1[8]; vst1q_s16(a0, lo); vst1q_s16(a1, hi); vst1q_u16(b0, ulo); vst1q_u16(b1, uhi);
    int l0 = a0[0], h0 = a1[0], u0 = b0[0], u1 = b1[0]; for (int k = 1; k < 8; k++) { if (a0[k] < l0) l0 = a0[k]; if (a1[k] > h0) h0 = a1[k]; if (b0[k] < u0) u0 = b0[k]; if (b1[k] > u1) u1 = b1[k]; }
    e->c[0][0] = (float)(l0 + h0) / 32; e->e[0][0] = (float)(h0 - l0) / 32; e->un = e->vn = u0; e->ux = e->vx = e->tu = e->tv = u1;
    return s;
}
static int water_start(void) {
    on = !getenv("CON_NOWATER") && !getenv("CON_VUINTERP") && !getenv("CON_VUCHECK") && !getenv("CON_HLELIVE") && !getenv("CON_NOMESHREF") && !getenv("CON_MESHREF_TOGGLE") && gx_wat;
    tog = getenv("CON_WATER_TOGGLE") != NULL; chk = getenv("CON_WATCHECK") != NULL; if (!on) return 0;
    if (!(ws = memalign(16, gx_wat_n * sizeof *ws))) { on = 0; return 0; } memset(ws, 0, gx_wat_n * sizeof *ws); uint16_t *ix = (uint16_t *)(void *)(gx_wat + gx_wat_n * WAT_SZ);
    for (uint32_t i = 0; i < gx_wat_n; i++) { MeshE *e = &ws[i].e; uint8_t *g = gx_wat + i * WAT_SZ;
        e->ok = e->st = 1; e->nb = 1; e->prim[0] = e->prim[1] = 0x15c; e->nv = WAT_NV; e->ni = WAT_NI; e->v = (MVtx *)(void *)g; e->ix = ix;
        e->c[0][1] = 15; e->c[0][2] = 16; e->c[0][3] = 1; e->e[0][1] = e->e[0][2] = 15; }
    uint16_t *x = ix; for (int r = 1; r < 31; r++) for (int n = 0; n < 30; n++, x += 6) { uint16_t c = (uint16_t)(31 * r + n), p = (uint16_t)(c - 31); x[0] = c; x[1] = x[3] = p; x[2] = x[4] = (uint16_t)(c + 1); x[5] = (uint16_t)(p + 1); }
    return 1;
}
/* VU1 has just run 01b0 and W[2] is the ITOP of the first row (W[0 .. 1]: no commands). 1: the patch goes to the GPU, all of it */
int hle_water(VU *v, const uint32_t *W) {
    if (on < 0) water_start();
    if (!on || (tog && (k_now_ns() / 10000000000ull) % 2 == 0)) return 0;
    const uint32_t *t = v->vf[14].u; const float w = v->vf[14].f[3];
    for (int r = 0; r <= 32; r++) { const uint32_t *q = W + 20 * r; uint32_t a = 300u * ((r + 1) % 3u);
        if ((r && (q[0] != 0x14000038 || q[1])) || (r < 32 && (q[2] != (0x04000000 | a) || q[3] != (0x61200000 | a)))) { wn[4]++; return 0; } }
    if (t[0] != 0x803e || t[1] != 0x20ae4000 || t[2] != 0x43 || !(w > 0 && w < 65536) || (int16_t)v->vi[9] != 2) { wn[4]++; return 0; }
    uint64_t t0 = k_now_ns();
    if (gr_vb != hw_frames) { gr_vb = hw_frames;              /* what was used since the last vblank is one group; its mark: the render thread is past it */
        if (!__atomic_load_n(&gr_ok[(gr + 1) & 15], __ATOMIC_ACQUIRE) && gr > 15) { wn[3]++; gr_vb = 0; return 0; }
        gr_ok[gr & 15] = 0; gsw_mesh_fence(&gr_ok[gr & 15]); gr++; }
    WSlot *s = water_mesh(W); if (!s) return 0;
    float M[4][4]; for (int c = 0; c < 4; c++) { M[0][c] = v->vf[1].f[c]; M[1][c] = v->vf[2].f[c] * w; M[2][c] = v->vf[3].f[c] * w; M[3][c] = v->vf[4].f[c]; }
    if (chk) { wc = s; wc_row = 0; memcpy(wc_m, M, sizeof M); wc_nl = !v->vi[13]; return 0; }
    uint32_t *r = gsw_water_room(); if (!r) { wn[5]++; return 0; }
    r[0] = (uint32_t)(uintptr_t)&s->e; r[1] = !v->vi[13]; r[2] = r[3] = 0; memcpy(r + 4, M, sizeof M); gsw_mesh_commit(r); wn[0]++;
    v->vi[9] = (uint16_t)-30; v->pc = 0xbb0; w_ns += k_now_ns() - t0;
    return 1;
}
/* waterStep(heights, speeds, mask): one step of the waves of a patch (23 Dec: two thirds of the game thread in the lava caves, a third in the
   island's). 32 rows of 32 heights, 80 bytes apart; a point is pulled to the mean of the nine around it, slowed by 1/128 a step, held where the
   mask (a bit a row, two sets of 16) is 0. Row y is done when row y + 1 has been read: rows -1 .. 30 are written. The same operations in the
   same order as the game's MMI code, so the same values (CON_WSTEPCHECK=1: both, compared). CON_NOWSTEP=1: the game's code. */
void f_00187798_gen(R5900 *c);
static unsigned long st_n; static uint64_t st_ns;
static void water_step(R5900 *c, int16_t *h, int16_t *v, const uint16_t *mk, uint32_t ah, uint32_t av) {
    int16x8_t raw[4], s1[4], s2[4], z = vdupq_n_s16(0); for (int k = 0; k < 4; k++) raw[k] = s1[k] = s2[k] = z;
    for (int y = 0; y < 32; y++, h += 40, v += 32, ah += 80, av += 64) {
        if (c) { EE_PGWA(av - 64); EE_PGWA(av - 8); EE_PGWA(ah - 80); EE_PGWA(ah - 24); }
        const uint16_t *m = mk + (y & 16) * 2; const uint16x8_t bit = vdupq_n_u16((uint16_t)(0x8000u >> (y & 15)));
        int16x8_t l = z, n = vld1q_s16(h);
        for (int k = 0; k < 4; k++) {
            int16x8_t q = n, o = raw[k], u = s1[k]; n = k < 3 ? vld1q_s16(h + 8 * k + 8) : z;
            int16x8_t s = vqaddq_s16(vqaddq_s16(q, vextq_s16(q, n, 1)), vextq_s16(l, q, 7)); l = q;
            int16x8_t a = vqaddq_s16(vqaddq_s16(s, u), s2[k]); raw[k] = q; s2[k] = u; s1[k] = s;
            a = vshrq_n_s16(vqsubq_s16(vshrq_n_s16(vqsubq_s16(a, o), 3), o), 2);
            int16x8_t w = vandq_s16(vqaddq_s16(vld1q_s16(v - 32 + 8 * k), a), vreinterpretq_s16_u16(vtstq_u16(vld1q_u16(m + 8 * k), bit)));
            w = vqsubq_s16(w, vshrq_n_s16(w, 7)); vst1q_s16(v - 32 + 8 * k, w); vst1q_s16(h - 40 + 8 * k, vqaddq_s16(o, w));
        } }
}
int hle_waterStep(R5900 *c) {
    static int son = -1, scheck; if (son < 0) { son = !getenv("CON_NOWSTEP"); scheck = getenv("CON_WSTEPCHECK") != NULL; }
    uint32_t h = (uint32_t)c->r[4], v = (uint32_t)c->r[5], m = (uint32_t)c->r[6]; uint64_t t0 = k_now_ns(); st_n++;
    if (!son || ((h | v | m) & 15) || h - 80 >= 0x01ff0000u || v - 64 >= 0x01ff0000u || m >= 0x01ff0000u) { f_00187798_gen(c); st_ns += k_now_ns() - t0; return 1; }
    if (scheck) {
        static int16_t H[33 * 40] __attribute__((aligned(16))), V[33 * 32] __attribute__((aligned(16))); static unsigned long n, bad, moved;
        memcpy(H, c->ram + h - 80, sizeof H); memcpy(V, c->ram + v - 64, sizeof V); water_step(NULL, H + 40, V + 32, (const uint16_t *)(const void *)(c->ram + m), 0, 0);
        f_00187798_gen(c); n++; for (int i = 0; i < 1024; i++) if (V[i]) { moved++; break; }
        if (memcmp(H, c->ram + h - 80, sizeof H) || memcmp(V, c->ram + v - 64, sizeof V)) { if (bad++ < 5) fprintf(stderr, "[wstepcheck] patch %x differs\n", h); }
        if (n % 5000 == 0) fprintf(stderr, "[wstepcheck] %lu patches, %lu of them moving, %lu differ\n", n, moved, bad);
        return 1; }
    water_step(c, (int16_t *)(void *)(c->ram + h), (int16_t *)(void *)(c->ram + v), (const uint16_t *)(const void *)(c->ram + m), h, v);
    st_ns += k_now_ns() - t0; return 1;
}
/* CON_WATCHECK: after each run of 01c0 */
void hle_water_row(VU *v) {
    if (!wc) return; int r = wc_row++;
    static unsigned long np, nv, bad[5]; static int worst[2]; if (r < 2) return;
    const uint8_t *m = v->mem; uint32_t a = v->vi[7]; int b[2][32]; np++;
    for (int n = 1; n < 32; n++) for (int k = 0; k < 2; k++) {                       /* k 0: row r, 1: row r - 1 */
        const uint32_t *u = (const uint32_t *)(m + 16 * (a + 1 + 4 * (n - 1) + 2 * k)), *x = u + 4; MVtx o = wc->e.v[31 * (r - 1 - k) + n - 1]; float P[4]; nv++;
        for (int c = 0; c < 4; c++) P[c] = wc_m[0][c] * (o.p[0] / 16.0f) + wc_m[1][c] * (o.p[1] / 16.0f) + wc_m[2][c] * (o.p[2] / 16.0f) + wc_m[3][c];
        float X = P[0] / P[3], Y = P[1] / P[3], Z = P[2] / P[3] * 1.4210854715202004e-14f, L = wc_nl ? 30000.0f : 1000.0f; int wrong = 0;
        b[k][n] = !(P[3] > 0 && Z >= -0.03f && fabsf(X) <= L && fabsf(Y) <= L);
        if ((u[0] & 0x3fff) != (uint32_t)o.uv[0] || (u[1] & 0x3fff) != (uint32_t)o.uv[1]) { bad[0]++; wrong = 1; }
        if (!b[k][n] && fabsf(X) < 2000 && fabsf(Y) < 2000) { int dx = abs((int)floorf(X * 16 + .5f) + 32768 - (int)(x[0] & 0xffff)), dy = abs((int)floorf(Y * 16 + .5f) + 32768 - (int)(x[1] & 0xffff)), dz = abs((int)floorf(Z) - (int)(x[2] >> 4 & 0xffffff));
            if (dy > dx) dx = dy; if (dx > worst[0]) worst[0] = dx; if (dz > worst[1]) worst[1] = dz; if (dx > 1) { bad[1]++; wrong = 1; } if (dz > 8) { bad[2]++; wrong = 1; } }
        int st = 2 * (n - 1) + k; if (st > 1) { int i0 = k ? b[0][n] | b[1][n] | b[1][n - 1] : b[0][n] | b[0][n - 1] | b[1][n - 1], ad = x[3] >> 15 & 1; if (i0 != ad) { bad[3]++; wrong = 1; } }
        if (wrong) { static int k0; if (k0++ < 12) fprintf(stderr, "[watcheck] row %d point %d %s: uv %x %x / %x %x, at %.2f %.2f z %.1f w %g / %x %x %x, drawn %d/%d, itop %x\n", r, n, k ? "(row before)" : "", o.uv[0], o.uv[1], u[0], u[1], X, Y, Z, P[3], x[0], x[1], x[2] >> 4, !b[k][n], !(x[3] >> 15 & 1), v->itop); }
    }
    if (np % 20000 == 0) fprintf(stderr, "[watcheck] %lu rows, %lu vertices: UV wrong %lu, place %lu, depth %lu, drawn or not %lu; furthest %d/16 pixel, depth %d\n", np, nv, bad[0], bad[1], bad[2], bad[3], worst[0], worst[1]);
    if (r == 31) wc = NULL;
}
void hle_water_report(void) {
    if (st_n) { fprintf(stderr, "  [water] %lu patches stepped, %.2f ms\n", st_n, st_ns / 1e6); st_n = 0; st_ns = 0; }
    if (!(wn[0] + wn[1] + wn[3] + wn[4] + wn[5])) return;
    fprintf(stderr, "  [water] %lu patches on the GPU, %lu meshes made, %lu found again; for the programs: no room %lu, form %lu, no worker %lu; %lu seen; %.2f ms\n", wn[0], wn[1], wn[2], wn[3], wn[4], wn[5], gs_wat_seen, w_ns / 1e6); gs_wat_seen = 0; memset(wn, 0, sizeof wn); w_ns = 0;
}
#else
int hle_water(VU *v, const uint32_t *W) { (void)v; (void)W; return 0; }
void hle_water_row(VU *v) { (void)v; }
int hle_waterStep(R5900 *c) { (void)c; return 0; }
void hle_water_report(void) { }
#endif

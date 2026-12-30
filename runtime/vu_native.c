/* Hand-written versions of small VU1 programs that run all the time (22 Dec): the DMA thread spent 6.6 ms a frame on the Vita in
   translated programs. Per frame at the busy spot: 0010 / 0080 / 0120 / 00f0 (an object's matrix, lights and 64 copies of its matrix)
   ~170 times each, 0070 ~40, 0060 / 0160 / 01d0 (bone matrices, ~20-30 a run) and 0180 (a list of sprites) ~10-25.
   Same operations and rounding as out/vu1_gen.c, so memory, registers and packets are bit for bit the same (CON_VNCHECK=1 compares each run
   with the translated program). Matrix products leave out the clamp after every step: a step that overflowed ends as Inf / NaN in the
   result, which is looked for once per matrix, and then the translated program does the run. CON_NOVN=1: translated programs only.
   A function returns 0 when it did nothing (a case it does not model). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ee.h"
#include "vu.h"
#include "vu_rt.h"

#define M_(a) ((float *)(V->mem + (uint32_t)(a) * 16u))
#define LDV(r) vld1q_f32(V->vf[r].f)
#ifdef __ARM_NEON
typedef uint32x4_t vu4;
/* 1 if a lane is Inf or NaN */
static inline vu4 bad_or(vu4 m, vq_t r) { return vmaxq_u32(m, vshlq_n_u32(vreinterpretq_u32_f32(r), 1)); }
static inline int bad_any(vu4 m) { uint32x2_t x = vpmax_u32(vget_low_u32(m), vget_high_u32(m)); return vget_lane_u32(vpmax_u32(x, x), 0) >= 0xff000000u; }

static int n0010(VU *V) {                    /* a matrix to vf1-vf4; 256 / the length of each axis (x, y, z of the squares' sum) to 0x3fe */
    uint32_t t = V->top & 0xffff; if (t > 0x3fb) return 0;
    const float *m = M_(t); vq_t r1 = VLD(m), r2 = VLD(m + 4), r3 = VLD(m + 8), r4 = VLD(m + 12);
    VST(V->vf[1].f, r1); VST(V->vf[2].f, r2); VST(V->vf[3].f, r3); VST(V->vf[4].f, r4);
    r1 = VCLV(r1); r2 = VCLV(r2); r3 = VCLV(r3);
    vq_t a = V_MUL(r1, r1); a = V_MADD(a, r2, r2); VST(V->acc.f, a);
    float s[4] __attribute__((aligned(16))); VST(s, V_MADD(a, r3, r3));
    float one = V->vf[0].f[3], q = 0;
    for (int k = 0; k < 3; k++) { float b = s[k]; q = b == 0 ? U2F((F2U(one) & 0x80000000u) | 0x7f7fffffu) : CL(one / sqrtf(fabsf(b))); s[k] = CL(V->vf[0].f[k] + q); }
    s[0] = CL(CI(s[0]) * 256.0f); s[1] = CL(CI(s[1]) * 256.0f); s[2] = CL(CI(s[2]) * 256.0f);
    { int32_t w = (int16_t)(V->itop & 0xffff); memcpy(&s[3], &w, 4); }
    memcpy(V->vf[31].f, s, 16); memcpy(M_(1022), s, 16);
    V->q = q; V->i = 256.0f; V->vi[1] = (uint16_t)(t + 4); V->vi[2] = (uint16_t)V->itop; V->pc = 0x1058; return 1;
}
static int n0080(VU *V) {                    /* three light directions, by the axis scales */
    uint32_t t = V->top & 0xffff; if (t > 0x3fc) return 0;
    const float *m = M_(t); vq_t s = VLD(M_(1022)); VST(V->vf[31].f, s); s = VCLV(s);
    VST(V->vf[6].f, V_MUL(VCLV(VLD(m)), VBCV(s, 0))); VST(V->vf[7].f, V_MUL(VCLV(VLD(m + 4)), VBCV(s, 1))); VST(V->vf[8].f, V_MUL(VCLV(VLD(m + 8)), VBCV(s, 2)));
    V->vi[1] = (uint16_t)(t + 3); V->pc = 0x11e0; return 1;
}
static int n0070(VU *V) {                    /* four integer colours */
    uint32_t t = V->top & 0xffff; if (t > 0x3fb) return 0;
    const float *m = M_(t); for (int k = 0; k < 4; k++) VST(V->vf[9 + k].f, VITOF(m + 4 * k, 1.0f));
    V->vi[1] = (uint16_t)(t + 4); V->pc = 0x10f8; return 1;
}
static int n0120(VU *V) {                    /* the same and the ambient colour added to 0x3fd's */
    uint32_t t = V->top & 0xffff; if (t > 0x3fa) return 0;
    const float *m = M_(t); vq_t a = VITOF(m + 16, 1.0f); VST(V->vf[31].f, a);
    for (int k = 0; k < 4; k++) VST(V->vf[9 + k].f, VITOF(m + 4 * k, 1.0f));
    VST(V->vf[5].f, V_ADD(VCLV(VLD(M_(1021))), a));
    V->vi[1] = (uint16_t)(t + 4); V->pc = 0x1150; return 1;
}
static int n00f0(VU *V) {                    /* vf1-vf4 into all 64 matrices at 0 */
    vq_t a = LDV(1), b = LDV(2), c = LDV(3), d = LDV(4); float *m = M_(0);
    for (int k = 0; k < 64; k += 2, m += 32) { VST(m, a); VST(m + 4, b); VST(m + 8, c); VST(m + 12, d); VST(m + 16, a); VST(m + 20, b); VST(m + 24, c); VST(m + 28, d); }
    V->vi[1] = 0x40; V->vi[2] = 0x100; V->vi[3] = 0xfb; V->pc = 0x1328; return 1;
}
/* dst[i] = (a b c d) * the 3 x 4 matrix at src[i] (its rows at +0, +1, +2), n matrices. 0: something overflowed */
#define ROW4(r0, r1, r2, o0, o1, o2, o3) \
    vq_t o0 = vmulq_lane_f32(a, vget_low_f32(r0), 0), o1 = vmulq_lane_f32(a, vget_low_f32(r0), 1), o2 = vmulq_lane_f32(a, vget_high_f32(r0), 0), o3 = vmulq_lane_f32(a, vget_high_f32(r0), 1); \
    o0 = vmlaq_lane_f32(o0, b, vget_low_f32(r1), 0); o1 = vmlaq_lane_f32(o1, b, vget_low_f32(r1), 1); o2 = vmlaq_lane_f32(o2, b, vget_high_f32(r1), 0); o3 = vmlaq_lane_f32(o3, b, vget_high_f32(r1), 1); \
    o0 = vmlaq_lane_f32(o0, c, vget_low_f32(r2), 0); o1 = vmlaq_lane_f32(o1, c, vget_low_f32(r2), 1); o2 = vmlaq_lane_f32(o2, c, vget_high_f32(r2), 0); o3 = vmlaq_lane_f32(o3, c, vget_high_f32(r2), 1); \
    o3 = vaddq_f32(o3, d);
static int mats(float *dst, const float *src, uint32_t n, vq_t a, vq_t b, vq_t c, vq_t d) {
    vu4 bad = vdupq_n_u32(0); static float tmp[256 * 16] __attribute__((aligned(16))); float *o = dst == src ? tmp : dst;   /* (in place: kept aside, so that an overflow leaves the input whole) */
    for (uint32_t i = 0; i < n; i++, src += 16, o += 16) {
        vq_t r0 = VLD(src), r1 = VLD(src + 4), r2 = VLD(src + 8); __builtin_prefetch(src + 32);
        ROW4(r0, r1, r2, o0, o1, o2, o3)
        VST(o, o0); VST(o + 4, o1); VST(o + 8, o2); VST(o + 12, o3);
        bad = bad_or(bad, o0); bad = bad_or(bad, o1); bad = bad_or(bad, o2); bad = bad_or(bad, o3);
    }
    if (bad_any(bad)) return 0;
    if (dst == src - 16 * n) memcpy(dst, tmp, 64 * n);
    return 1;
}
/* what both leave in registers: the matrix after the last one worked out too (vf24-vf27), the rows after that (vf28-vf30), its first product */
static void mats_end(VU *V, const float *src, vq_t a, vq_t b, vq_t c, vq_t d, vq_t vf0) {
    vq_t r0 = VCLV(VLD(src)), r1 = VCLV(VLD(src + 4)), r2 = VCLV(VLD(src + 8));
#define ENDROW(R, k) { vq_t x = V_MUL(a, VBCV(r0, k)); x = V_MADD(x, b, VBCV(r1, k)); x = V_MADD(x, c, VBCV(r2, k)); VST(V->vf[R].f, x); }
    ENDROW(24, 0) ENDROW(25, 1) ENDROW(26, 2)
    { vq_t x = V_MUL(a, VBCV(r0, 3)); x = V_MADD(x, b, VBCV(r1, 3)); x = V_MADD(x, c, VBCV(r2, 3)); VST(V->vf[27].f, V_MADD(x, d, VBCV(vf0, 3))); }
    vq_t s = VLD(src + 16); VST(V->vf[28].f, s); VST(V->vf[29].f, VLD(src + 20)); VST(V->vf[30].f, VLD(src + 24)); VST(V->acc.f, V_MUL(a, VBCV(VCLV(s), 0)));
}
static int n0060(VU *V) {                    /* bones at 0: by vf1-vf4, in place */
    uint32_t n = ((const uint32_t *)M_(1023))[2] & 0xffff; if (!n || n > 0xfd || V->vf[0].f[3] != 1.0f) return 0;
    vq_t a = VLDI(V->vf[1].f), b = VLDI(V->vf[2].f), c = VLDI(V->vf[3].f), d = VLDI(V->vf[4].f), z = LDV(0);
    if (!mats(M_(0), M_(0), n, a, b, c, d)) return 0;
    mats_end(V, M_(4 * n), a, b, c, d, z);
    V->vi[1] = (uint16_t)(4 * n + 7); V->vi[2] = (uint16_t)(4 * n); V->vi[3] = 0; V->pc = 0x1570; return 1;
}
static int n0160(VU *V) {                    /* bones at 0: by the matrix at ITOP, to 0x100 */
    uint32_t n = ((const uint32_t *)M_(1023))[2] & 0xffff, t = V->itop & 0xffff; if (!n || n > 0x40 || t > 0x3fa || V->vf[0].f[3] != 1.0f) return 0;
    if (t + 6 > 0x100 && t < 0x100 + 4 * n) return 0;                        /* (the quadword after the matrix is read at the end) */
    const float *m = M_(t); vq_t r[5]; for (int k = 0; k < 5; k++) r[k] = VLD(m + 4 * k);
    vq_t a = VCLV(r[0]), b = VCLV(r[1]), c = VCLV(r[2]), d = VCLV(r[3]), z = LDV(0);
    if (!mats(M_(0x100), M_(0), n, a, b, c, d)) return 0;
    mats_end(V, M_(4 * n), a, b, c, d, z);
    VST(V->vf[21].f, r[1]); VST(V->vf[22].f, r[2]); VST(V->vf[23].f, r[3]); VST(V->vf[14].f, r[4]); VST(V->vf[20].f, VLD(m + 20));
    V->vi[1] = (uint16_t)(4 * n + 7); V->vi[2] = (uint16_t)(0x100 + 4 * n); V->vi[3] = 0; V->vi[4] = 0x100; V->vi[9] = 0x8000; V->pc = 0x870; return 1;
}
static int n01d0(VU *V) {                    /* packed bones (12-bit fractions, w 6-bit) after TOP, to 0 */
    uint32_t t = V->top & 0xffff; if (t > 0x3f0) return 0;
    uint32_t n = *(const uint32_t *)M_(t) & 0xffff; if (!n || t + 7 + 3 * n > 0x3ff || 4 * n > t) return 0;
    static const float sc[4] __attribute__((aligned(16))) = {1.0f / 4096, 1.0f / 4096, 1.0f / 4096, 1.0f / 64};
    vq_t z = LDV(0), k22 = V_ADDN(z, VBCV(z, 3)), k23 = V_ADDN(z, VBCV(z, 0)), s = VLD(sc), k0 = VBCV(k23, 0), x = z, y = z, w = z, p = z;
    if (F2U(VGETF(k22, 0)) != 0x3f800000u) return 0;
    const float *q = M_(t + 1); float *o = M_(0); ((uint32_t *)M_(1023))[2] = n;
    for (uint32_t i = 0; i < n; i++, q += 12, o += 16) { __builtin_prefetch(q + 24);
        vq_t r0 = vmulq_f32(vcvtq_f32_s32(vreinterpretq_s32_f32(VLD(q))), s), r1 = vmulq_f32(vcvtq_f32_s32(vreinterpretq_s32_f32(VLD(q + 4))), s); p = vmulq_f32(vcvtq_f32_s32(vreinterpretq_s32_f32(VLD(q + 8))), s);
        x = V_MADD(r0, VCLV(VLD(o)), k0); y = V_MADD(r1, VCLV(VLD(o + 4)), k0); w = V_MADD(p, VCLV(VLD(o + 8)), k0);
        VST(o, x); VST(o + 4, y); VST(o + 8, w); }
    static const float se[4] __attribute__((aligned(16))) = {1.0f / 4096, 1.0f / 4096, 1.0f / 4096, 1.0f / 16}; vq_t e = VLD(se);
    for (int k = 0; k < 3; k++) VST(V->vf[31 - k].f, vmulq_f32(vcvtq_f32_s32(vreinterpretq_s32_f32(VLD(q + 4 * k))), e));
    VST(V->vf[20].f, x); VST(V->vf[19].f, y); VST(V->vf[17].f, w); VST(V->acc.f, p); VST(V->vf[22].f, k22); VST(V->vf[23].f, k23);
    VST(V->vf[27].f, VLD(o)); VST(V->vf[26].f, VLD(o + 4)); VST(V->vf[25].f, VLD(o + 8));
    V->i = 0.25f; V->vi[1] = (uint16_t)(t + 4 + 3 * n); V->vi[2] = (uint16_t)(4 * n); V->vi[3] = (uint16_t)(t + 4 + 3 * n); V->vi[4] = (uint16_t)(4 * n + 4); V->vi[5] = (uint16_t)n; V->pc = 0x1460; return 1;
}
static int n0180(VU *V) {                    /* a list of points, each a sprite of its own size, by its bone at 0x100 */
    uint32_t b4 = ((V->vi[4] & 0x100) + 0x100) & 0x100, i2 = b4 + 0x201, i3 = i2 + 0x32, i7 = i3 - 1, n = *(const uint32_t *)M_(i2 - 1) & 0xffff;
    if (!n || n > 50 || i3 + 4 * n > 0x3ff || V->vf[0].f[3] != 1.0f) return 0;
    vq_t z = LDV(0), k27 = VFTOI(V_ADD(z, VDUP(4.0f)), 16.0f), k26 = VFTOI(V_ADD(z, VDUP(26.0f)), 16.0f), sum = z, sub = V_SUBN(z, z), r30 = z, acc = z, r31 = z; vu4 bad = vdupq_n_u32(0);
    vq_t r29 = sub, r28 = sub; float sz = CI(V->vf[20].f[0]); const float *q = M_(i2); float *o = M_(i3); uint32_t bone = 0; const float *m = M_(0x100);
    float32x2_t zz = vget_high_f32(sub);
    for (uint32_t i = 0; i < n; i++, q += 4, o += 16) {
        bone = (((const uint32_t *)q)[3] & 0xff) + 0x100; m = M_(bone);
        r31 = vmulq_n_f32(vcvtq_f32_s32(vreinterpretq_s32_f32(VLD(q))), 1.0f / 16);
        float32x2_t lo = vget_low_f32(r31), hi = vget_high_f32(r31); float32x2_t hw = vmul_n_f32(hi, sz);
        acc = vmulq_lane_f32(VLD(m), lo, 0); acc = vmlaq_lane_f32(acc, VLD(m + 4), lo, 1); acc = vmlaq_lane_f32(acc, VLD(m + 8), hi, 0);
        r30 = vaddq_f32(acc, VLD(m + 12)); sum = vaddq_f32(r30, vdupq_lane_f32(hw, 1)); vq_t dif = vsubq_f32(r30, vdupq_lane_f32(hw, 1));
        bad = bad_or(bad, r30); bad = bad_or(bad, sum); bad = bad_or(bad, dif);
        r29 = vcombine_f32(vget_low_f32(sum), zz); r28 = vcombine_f32(vget_low_f32(dif), zz); r31 = vcombine_f32(lo, vset_lane_f32(vget_lane_f32(hw, 1), hi, 1));
        VST(o, k27); VST(o + 4, r29); VST(o + 8, k26); VST(o + 12, r28);
    }
    if (bad_any(bad)) return 0;                 /* (only the packet's own space was written: the program writes all of it again) */
    for (int k = 0; k < 4; k++) VST(V->vf[1 + k].f, VLD(m + 4 * k));
    VST(V->vf[31].f, r31); VST(V->vf[30].f, r30); VST(V->vf[29].f, r29); VST(V->vf[28].f, r28); VST(V->vf[27].f, k27); VST(V->vf[26].f, k26); VST(V->acc.f, acc);
    uint32_t *g = (uint32_t *)M_(i7); const uint32_t *t14 = (const uint32_t *)V->vf[14].f; uint16_t i5 = (uint16_t)(n | V->vi[9]); g[0] = i5; g[1] = t14[1]; g[2] = t14[2]; g[3] = t14[3];
    V->i = 26.0f; V->vi[1] = 0x100; V->vi[4] = (uint16_t)b4; V->vi[15] = 0xff; V->vi[14] = 0x100; V->vi[13] = (uint16_t)bone; V->vi[2] = (uint16_t)(i2 + n); V->vi[3] = (uint16_t)(i3 + 4 * n); V->vi[7] = (uint16_t)i7;
    V->vi[6] = (uint16_t)(i2 + n); V->vi[5] = i5; V->pc = 0xa48; gif_path1(i7); return 1;
}
/* 00c0 (and 00b8, its other entry): particles, 32 in at ITOP (position and start time; speed and where their kind's four quadwords are),
   the first 30 out as sprites in one packet (23 Dec: 3-9 ms a frame on the Vita in the busy places). Most are behind the camera or beyond
   the screen's sides (84-95% in the village): the program sends those too, marked not to be drawn. Here the packet has only the drawn
   ones, and the last one whatever it is, for the registers it leaves. The packet's place in VU memory is not written (a scratch area: its
   users write it before they read it). The registers end as the program leaves them; those of particles 30 and 31, whatever lies after the
   list there, are only right when that is sound data (pt_tail; no program reads them first). The trails (VI5 set) stay with the program. */
/* 30 Dec: the program's own test is of a particle's centre against an area larger than the picture: in beachhub 43% of the 15000 a frame it kept lay
   outside. Here the whole sprite is tested against the picture (spr_win: from the lists the GS worker drew in the last second), before the
   division, so by w: centre * scale -+ half the size against (edge - offset) * w. CON_NOPTCUT=1: not */
extern volatile uint32_t spr_win[2];              /* x, y: first | last << 16, 12.4; 0: not known */
int pt_tail; unsigned long pt_cut; unsigned long pt_runs, pt_drawn, pt_no; uint32_t pt_pkt[4 * 151] __attribute__((aligned(16))); extern int vu_kick_capture, vu_nkicks;
uint32_t *gsw_kick_room(uint32_t nq); void gsw_kick_commit(uint32_t *p);
static int n00c0(VU *V) {
    uint32_t t = V->itop & 0xffff; const uint32_t *tag = V->vf[8].u;
    if (V->vi[5] || t > 0x3c0 || (tag[0] & 0xffff) != 0x801e || (tag[1] >> 26) != (5u << 2) || (tag[2] & 0xfffff) != 0x43431 || V->vf[0].f[3] != 1.0f) { pt_no++; return 0; }
    float R[32][4] __attribute__((aligned(16))), W[32][2] __attribute__((aligned(8))); const float *K[32]; uint64_t fl[32];
    vq_t m0 = VCLV(LDV(1)), m1 = VCLV(LDV(2)), m2 = VCLV(LDV(3)), m3 = VCLV(LDV(4)), a = m0, v = m0, p = m0, acc = m0; vu4 bad = vdupq_n_u32(0);
    const float32x2_t now = vdup_n_f32(CI(V->vf[5].f[3])), one = vdup_n_f32(1.0f); float32x2_t tt = now, zw = now;
    const float *q = M_(t);
    static int nocut = -1; if (nocut < 0) nocut = getenv("CON_NOPTCUT") != NULL;
    const uint32_t wx = spr_win[0], wy = spr_win[1]; const int cutting = wx && wy && !nocut && !vu_kick_capture;
    const float32x2_t s6 = vget_low_f32(VCLV(LDV(6))), s9 = vabs_f32(vget_low_f32(VCLV(LDV(9)))), s7 = vget_low_f32(VCLV(LDV(7)));
    const float lo_[2] = {524287.0f + (float)(wx & 0xffff) * 0.0625f, 524287.0f + (float)(wy & 0xffff) * 0.0625f}, hi_[2] = {524289.0f + (float)(wx >> 16) * 0.0625f, 524289.0f + (float)(wy >> 16) * 0.0625f};   /* a pixel to spare; 2^19: how the program makes 12.4 */
    const float32x2_t wlo = cutting ? vsub_f32(vld1_f32(lo_), s7) : vdup_n_f32(-1e18f), whi = cutting ? vsub_f32(vld1_f32(hi_), s7) : vdup_n_f32(1e18f);
    for (uint32_t k = 0; k < 32; k++, q += 8) {
        uint32_t at = ((const uint32_t *)q)[7] & 0x3ff; if (__builtin_expect(at > 0x3fc, 0)) { pt_no++; return 0; }
        const float *T = K[k] = M_(at);
        a = vcvtq_f32_s32(vreinterpretq_s32_f32(VLD(q))); v = vcvtq_n_f32_s32(vreinterpretq_s32_f32(VLD(q + 4)), 12);
        tt = vsub_f32(now, vdup_lane_f32(vget_high_f32(a), 1)); v = vmulq_lane_f32(v, tt, 0);
        zw = vmul_f32(vmul_f32(vld1_f32(T + 2), tt), vtrn_f32(tt, one).val[0]);             /* fall by the time's square, growth by the time */
        p = vaddq_f32(a, v);
        float32x2_t s = vadd_f32(zw, vld1_lane_f32(T + 7, vget_high_f32(p), 1)), xy = vget_low_f32(p);
        acc = vmulq_lane_f32(m0, xy, 0); acc = vmlaq_lane_f32(acc, m1, xy, 1); vq_t r = vmlaq_lane_f32(vaddq_f32(acc, m3), m2, s, 0);
        float32x2_t rw = vdup_lane_f32(vget_high_f32(r), 1), ce = vmul_f32(vget_low_f32(r), s6), ha = vmul_lane_f32(s9, s, 1);
        uint32x2_t off = vorr_u32(vclt_f32(vadd_f32(ce, ha), vmul_f32(wlo, rw)), vcgt_f32(vsub_f32(ce, ha), vmul_f32(whi, rw)));
        vst1_u16((uint16_t *)&fl[k], vorr_u16(vmovn_u32(vcagtq_f32(r, vcombine_f32(rw, rw))), vreinterpret_u16_u32(off)));
        if (k < 30) bad = bad_or(bad, r); VST(R[k], r); vst1_f32(W[k], vtrn_f32(vdup_lane_f32(s, 1), tt).val[0]);          /* its size, its age */
    }
    if (__builtin_expect(bad_any(bad), 0)) { pt_no++; return 0; }
    uint8_t id[32]; uint32_t n = 0; for (uint32_t k = 0; k < 30; k++) { id[n] = (uint8_t)k; n += !fl[k]; }
    if (!n || id[n - 1] != 29) id[n++] = 29;                /* not drawn: its place in the packet says so */
    uint32_t *o = vu_kick_capture ? pt_pkt : gsw_kick_room(1 + 5 * n); if (!o) return 0;
    float *g = (float *)o; VST(g, LDV(8)); o[0] = (tag[0] & ~0x7fffu) | n; g += 4;
    const vq_t v6 = VCLV(LDV(6)), v7 = VCLV(LDV(7)), v9 = VCLV(LDV(9)), lo = VDUP(CI(V->vf[5].f[1])), hi = VDUP(CI(V->vf[5].f[2]));
    const float32x2_t z18 = vget_high_f32(LDV(18)), zero = vdup_n_f32(0); static const uint32_t adc[2] = {0, 0xffffffffu};
    vq_t x24 = v9, x18 = v9, x26 = v9;
#define PT_E(k) float w_ = R[k][3], Q = w_ == 0 ? U2F((F2U(w_) & 0x80000000u) | 0x7f7fffffu) : CL(1.0f / w_); \
        vq_t N = vld1q_lane_f32(&W[k][0], vmulq_f32(VLD(R[k]), v6), 3), E = vmulq_n_f32(N, Q)
    for (uint32_t i = 0; i < n; i++, g += 20) {
        uint32_t k = id[i]; const float *T = K[k]; __builtin_prefetch(g + 40);
        vq_t c = vmlaq_lane_f32(VCLV(VLD(T + 8)), VCLV(VLD(T + 12)), vld1_f32(W[k]), 1);
        PT_E(k); x24 = vmulq_lane_f32(v9, vget_high_f32(E), 1); vq_t e = vaddq_f32(E, v7);
        x26 = vaddq_f32(e, x24); x18 = vsubq_f32(e, x24);
        bad = bad_or(bad, c); bad = bad_or(bad, x24); bad = bad_or(bad, x26); bad = bad_or(bad, x18);
        x26 = vld1q_lane_f32((const float *)&adc[fl[k] != 0], x26, 3); x18 = vcombine_f32(vget_low_f32(x18), z18);
        VST(g, vminq_f32(vmaxq_f32(c, lo), hi)); VST(g + 4, vcombine_f32(vld1_f32(T), zero)); VST(g + 8, x18); VST(g + 12, vcombine_f32(vld1_f32(T + 4), zero)); VST(g + 16, x26);
    }
    static int pck = -1; if (pck < 0) pck = getenv("CON_PTCHECK") != NULL;
    if (__builtin_expect(pck && cutting, 0)) {       /* CON_PTCHECK=1: every particle left out for its place is worked out after all: none may touch the picture */
        static unsigned long all, wrong; const float X0 = 524288.0f + (float)(wx & 0xffff) * 0.0625f, X1 = 524287.0f + (float)(wx >> 16) * 0.0625f, Y0 = 524288.0f + (float)(wy & 0xffff) * 0.0625f, Y1 = 524287.0f + (float)(wy >> 16) * 0.0625f;
        for (uint32_t k = 0; k < 30; k++) { const float *r = R[k], aw = fabsf(r[3]); if (!fl[k] || fabsf(r[0]) > aw || fabsf(r[1]) > aw || fabsf(r[2]) > aw || fabsf(r[3]) > aw) continue;
            PT_E(k); vq_t h_ = vmulq_lane_f32(v9, vget_high_f32(E), 1), e_ = vaddq_f32(E, v7); float a_[4], b_[4]; VST(a_, vsubq_f32(e_, h_)); VST(b_, vaddq_f32(e_, h_));
            for (int j = 0; j < 2; j++) if (a_[j] > b_[j]) { float z_ = a_[j]; a_[j] = b_[j]; b_[j] = z_; }
            all++; if (b_[0] > X0 && a_[0] <= X1 && b_[1] > Y0 && a_[1] <= Y1 && wrong++ < 10) fprintf(stderr, "[ptcheck] WRONG: left out though at %g,%g-%g,%g\n", a_[0] - 524288, a_[1] - 524288, b_[0] - 524288, b_[1] - 524288);
            if (all % 100000 == 0) fprintf(stderr, "[ptcheck] %lu left out, %lu wrongly\n", all, wrong); }
    }
    /* what the program leaves: the last three particles were in different steps of its loop */
    const float *T = K[31]; vq_t c = vmlaq_lane_f32(VCLV(VLD(T + 8)), VCLV(VLD(T + 12)), tt, 0); PT_E(30); vq_t e = vaddq_f32(E, v7);
    if (__builtin_expect(bad_any(bad), 0)) { pt_no++; return 0; }
    if (vu_kick_capture) { vu_nkicks++; vu4 b2 = bad_or(bad_or(bad_or(bad_or(vdupq_n_u32(0), c), e), acc), p); b2 = bad_or(bad_or(b2, VLD(R[30])), vcombine_f32(vld1_f32(W[30]), zw)); pt_tail = !bad_any(b2);
        for (int k = 30; k < 32; k++) { uint32_t at = (uint32_t)(((const uint8_t *)K[k] - V->mem) >> 4); if (at + 3 >= t + 0x80 && at < t + 0x126) pt_tail = 0; } }   /* (it reads its own packet) */
    else gsw_kick_commit(o);
    VST(V->vf[17].f, vmaxq_f32(c, lo)); VST(V->vf[18].f, x18); VST(V->vf[19].f, VLD(T + 12)); VST(V->vf[20].f, VLD(T + 8));
    VST(V->vf[21].f, vsetq_lane_f32(vgetq_lane_f32(E, 3), e, 3)); VST(V->vf[22].f, N); { float w = V->vf[23].f[3]; VST(V->vf[23].f, p); V->vf[23].f[3] = w; }
    VST(V->vf[24].f, x24); VST(V->vf[26].f, x26); VST(V->vf[27].f, VLD(R[30])); VST(V->vf[28].f, VLD(T + 4)); V->vf[28].f[2] = V->vf[23].f[2];
    VST(V->vf[29].f, vcombine_f32(vld1_f32(T), zw)); VST(V->vf[30].f, v); VST(V->vf[31].f, vsetq_lane_f32(W[31][1], a, 3)); VST(V->acc.f, acc); V->q = Q;
    uint32_t cl = 0; for (int k = 27; k < 31; k++) { const float *r = R[k]; float w = fabsf(r[3]);
        cl = cl << 6 | (uint32_t)(r[0] > w) | (uint32_t)(r[0] < -w) << 1 | (uint32_t)(r[1] > w) << 2 | (uint32_t)(r[1] < -w) << 3 | (uint32_t)(r[2] > w) << 4 | (uint32_t)(r[2] < -w) << 5; }
    V->clip = cl; V->vi[1] = (cl & 63) != 0; V->vi[2] = (uint16_t)(t + 0x120); V->vi[3] = V->vi[4] = (uint16_t)(t + 0x40); V->vi[7] = (uint16_t)(t + 0x89);
    V->vi[12] = (uint16_t)((const uint32_t *)q)[-1]; V->pc = 0x538; pt_runs++; pt_drawn += n; return 1;
}
/* VU0 program 0020, on the EE's registers themselves (22 Dec): a bone's quaternion (vf5) and packed offset (vf10) times the matrix at VI1,
   packed again to vf25-vf27. The animation code calls it ~400 times a frame; the translated program copied all VU0 registers in and out
   twice for it: 2.4 ms a frame of the game thread on the Vita. */
int vu0_native_bone(R5900 *c) {
    uint32_t at = c->vi[1] & 0xffff; if (at > 0xfa) return 0;
    float *m = (float *)(c->vu0mem + at * 16u); vu4 bad = vdupq_n_u32(0);
    vq_t z = VLD(c->vf[0].f), q = VLD(c->vf[5].f), t = VLD(c->vf[10].f), g = VLD(c->vf[12].f), m0 = VLD(m), m1 = VLD(m + 4), m2 = VLD(m + 8), one = V_ADDN(z, VBCV(z, 3));
    vq_t q2 = vaddq_f32(q, q), v7 = vmulq_lane_f32(q, vget_low_f32(q2), 0), v8 = vmulq_lane_f32(q, vget_low_f32(q2), 1), v9 = vmulq_lane_f32(q, vget_high_f32(q2), 0);
    bad = bad_or(bad, q2); bad = bad_or(bad, v7); bad = bad_or(bad, v8); bad = bad_or(bad, v9);
    vq_t n7 = vnegq_f32(v7), n8 = vnegq_f32(v8), n9 = vnegq_f32(v9);
    /* rows = A + B + C; an A of -0 changes nothing */
    static const float a28[4] __attribute__((aligned(16))) = {1, 0, 0, 0}, a29[4] __attribute__((aligned(16))) = {-0.0f, 1, 0, 0}, a30[4] __attribute__((aligned(16))) = {-0.0f, -0.0f, 1, 0};
#define L7(v) vget_low_f32(v)
#define H7(v) vget_high_f32(v)
    vq_t b28 = vcombine_f32(vext_f32(L7(n8), L7(v8), 1), L7(v9));                                      /* -8y 8x | 9x 9y */
    vq_t c28 = vcombine_f32(H7(n9), vdup_lane_f32(H7(v8), 1));                                         /* -9z -9w | 8w */
    vq_t b29 = vcombine_f32(vzip_f32(L7(v8), L7(n7)).val[0], vdup_lane_f32(L7(v9), 1));                /* 8x -7x | 9y */
    vq_t c29 = vcombine_f32(vext_f32(H7(v9), H7(n9), 1), vdup_lane_f32(H7(n7), 1));                    /* 9w -9z | -7w */
    vq_t b30 = vcombine_f32(L7(v9), L7(n7));                                                           /* 9x 9y | -7x */
    vq_t c30 = vcombine_f32(vzip_f32(H7(n8), H7(v7)).val[1], vdup_lane_f32(L7(n8), 1));                /* -8w 7w | -8y */
    vq_t r28 = vaddq_f32(vaddq_f32(VLD(a28), b28), c28), r29 = vaddq_f32(vaddq_f32(VLD(a29), b29), c29), r30 = vaddq_f32(vaddq_f32(VLD(a30), b30), c30);
    r28 = vcombine_f32(L7(r28), vset_lane_f32(vget_lane_f32(L7(g), 0), H7(r28), 1)); r29 = vcombine_f32(L7(r29), vset_lane_f32(vget_lane_f32(L7(g), 1), H7(r29), 1)); r30 = vcombine_f32(L7(r30), vset_lane_f32(vget_lane_f32(H7(g), 0), H7(r30), 1));
    bad = bad_or(bad, r28); bad = bad_or(bad, r29); bad = bad_or(bad, r30);
#define BONEROW(r, acc, m) vq_t acc = vmulq_lane_f32(r28, L7(m), 0); acc = vmlaq_lane_f32(acc, r29, L7(m), 1); acc = vmlaq_lane_f32(acc, r30, H7(m), 0); vq_t r = vmlaq_lane_f32(acc, z, H7(m), 1);
    BONEROW(r25, a25, m0) BONEROW(r26, a26, m1) BONEROW(r27, a27, m2)
    vq_t tf = vmulq_n_f32(vcvtq_f32_s32(vreinterpretq_s32_f32(t)), 1.0f / 4096), w = vcombine_f32(L7(tf), vset_lane_f32(vget_lane_f32(H7(z), 1), H7(tf), 1));
    float32x4x2_t p = vtrnq_f32(vmulq_f32(r25, w), vmulq_f32(r26, w)); vq_t p3 = vmulq_f32(r27, w);    /* 25x 26x 25z 26z, 25y 26y 25w 26w */
    vq_t X = vcombine_f32(L7(p.val[0]), vdup_lane_f32(L7(p3), 0)), Y = vcombine_f32(L7(p.val[1]), vdup_lane_f32(L7(p3), 1)), Z = vcombine_f32(H7(p.val[0]), vdup_lane_f32(H7(p3), 0)), W = vcombine_f32(H7(p.val[1]), vdup_lane_f32(H7(p3), 1));
    vq_t s3 = vaddq_f32(vaddq_f32(X, Y), Z), f = vmulq_n_f32(vaddq_f32(s3, W), 4.0f);
    bad = bad_or(bad, r25); bad = bad_or(bad, r26); bad = bad_or(bad, r27); bad = bad_or(bad, f);
    if (__builtin_expect(bad_any(bad), 0)) return 0;                         /* the program does it, with its clamps */
    VST(m + 12, r25); VST(m + 16, r26); VST(m + 20, r27);
    vq_t i25 = VFTOI(r25, 4096.0f), i26 = VFTOI(r26, 4096.0f), i27 = VFTOI(r27, 4096.0f), iw = VFTOI(f, 16.0f);
#define PUTW(r, k) vcombine_f32(L7(r), vset_lane_f32(vgetq_lane_f32(iw, k), H7(r), 1))
    VST(c->vf[25].f, PUTW(i25, 0)); VST(c->vf[26].f, PUTW(i26, 1)); VST(c->vf[27].f, PUTW(i27, 2));
    VST(c->vf[1].f, m0); VST(c->vf[2].f, m1); VST(c->vf[3].f, m2); VST(c->vf[4].f, vextq_f32(tf, tf, 1)); VST(c->vf[5].f, vextq_f32(tf, tf, 2)); VST(c->vf[6].f, vextq_f32(tf, tf, 3));
    VST(c->vf[7].f, v7); VST(c->vf[8].f, v8); VST(c->vf[9].f, v9); VST(c->vf[10].f, tf); VST(c->vf[11].f, one); VST(c->vf[28].f, r28); VST(c->vf[29].f, r29); VST(c->vf[30].f, r30);
    VST(c->vacc.f, vcombine_f32(L7(a27), vset_lane_f32(vgetq_lane_f32(s3, 2), H7(a27), 1))); c->vI = 4.0f;
    return 1;
}
int (*vu_native(uint32_t pc))(VU *) {
    static int off = -1; if (off < 0) off = getenv("CON_NOVN") != NULL; if (off) return NULL;
    switch (pc) { case 0x10: return n0010; case 0x60: return n0060; case 0x70: return n0070; case 0x80: return n0080; case 0xf0: return n00f0; case 0x120: return n0120;
                  case 0xb8: case 0xc0: return getenv("CON_NOVN00C0") ? NULL : n00c0; case 0x160: return n0160; case 0x180: return n0180; case 0x1d0: return n01d0; }
    return NULL;
}
#else
int pt_tail; unsigned long pt_runs, pt_drawn, pt_no; uint32_t pt_pkt[4 * 151];   /* the native programs are NEON only: the PC runs the translated ones */
int (*vu_native(uint32_t pc))(VU *) { (void)pc; return NULL; }
int vu0_native_bone(R5900 *c) { (void)c; return 0; }
#endif

/* The automap (vu1map 3ce0; one run a row of up to 30 of its 216 x 216 cells). The game sends every cell in reach of the map's window, 12
   quadwords and 4 triangles each, though what has not been discovered yet is transparent: on the Vita ~10-15 ms a frame of the GS worker's
   time for ~200 cells one can see (log 23e, 23 Dec). Here only cells with a corner of some strength go out, as strips the GS worker's short way
   takes. A cell: byte 0 the tile's column (5 bits) and how it is turned (3), byte 1 its strength, the low 4 bits also the tile's row.
   A quad's corners have the strength of the cells of the row above and this one, left and right. The first row and the first cell of each are
   only such neighbours. CON_NOMAPCELLS=1: the translated program */
unsigned long mc_rows, mc_seen, mc_sent;
int vu_map_cells(VU *V) {
    static uint8_t up[30]; void gif_path1(uint32_t); uint32_t *gsw_kick_room(uint32_t); void gsw_kick_commit(uint32_t *); extern int vu_kick_capture;
    const uint32_t in = V->vi[12] & 0x3ff, n = V->vi[13], *tag = V->vf[27].u;
    if (n < 2 || n > 30 || (in & 0x1ff) || tag[1] >> 28 != 12 || tag[2] != 0x31531531u || (tag[3] & 0xffff) != 0x5315u) return 0;
    const uint32_t *w = (const uint32_t *)(V->mem + in * 16); uint8_t t[30], s[30], id[30]; uint32_t m = 0;
    for (uint32_t i = 0; i < n; i++) { t[i] = (uint8_t)w[4 * i]; s[i] = (uint8_t)w[4 * i + 1]; }
    mc_rows++;
    if (!V->vi[11]) { for (uint32_t i = 1; i < n; i++) if ((up[i - 1] | up[i] | s[i - 1] | s[i]) >= 8) id[m++] = (uint8_t)i; mc_seen += n - 1; }
    const float *p = V->vf[26].f, *dx = V->vf[31].f, *dy = V->vf[30].f;
    if (m) {
        uint32_t *o = vu_kick_capture ? NULL : gsw_kick_room(1 + 12 * m), *g = o ? o : (uint32_t *)(V->mem + (in + 75) * 16); mc_sent += m;
        g[0] = (tag[0] & ~0x7fffu) | 0x8000u | 4 * m; g[1] = (tag[1] & 0x0fffffffu) | 3u << 28; g[2] = 0x431; g[3] = 0; g += 4;
        const float e = V->vf[28].f[0], x0 = p[0], y0 = p[1];
        for (uint32_t k = 0; k < m; k++) {
            uint32_t i = id[k]; const uint32_t *q = (const uint32_t *)(V->mem + (1004 + (t[i] >> 5)) * 16);   /* which vertex (x 3) has the tile's corner 0, 1 (down), 2 (right), 3 */
            const float u = (float)((t[i] & 31) * 10), v = (float)((s[i] & 15) * 10); const uint8_t al[4] = {up[i - 1], s[i - 1], up[i], s[i]};
            for (int c = 0; c < 4; c++) { uint32_t *r = g + 12 * (q[c] / 3 & 3); r[4] = (uint32_t)(int32_t)((c & 2 ? u + e : u) * 16.0f); r[5] = (uint32_t)(int32_t)((c & 1 ? v + e : v) * 16.0f); r[6] = r[7] = 0; }
            for (uint32_t c = 0; c < 4; c++, g += 12) {
                float a = (float)(i + (c >> 1)), b = (float)(c & 1);
                g[0] = g[1] = g[2] = 255; g[3] = al[c];
                g[8] = (uint32_t)(int32_t)((x0 + a * dx[0] + b * dy[0]) * 16.0f); g[9] = (uint32_t)(int32_t)((y0 + a * dx[1] + b * dy[1]) * 16.0f); g[10] = 0; g[11] = c < 2 ? 0x8000u : 0;
            }
        }
        if (o) gsw_kick_commit(o); else gif_path1(in + 75);
    }
    memcpy(up, s, n);
    for (int c = 0; c < 4; c++) V->vf[26].f[c] += dy[c];
    V->vi[11] = 0; V->vi[12] = (uint16_t)(V->vi[12] + 512); V->pc = 0x3ff8; return 1;
}

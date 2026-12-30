/* Helpers for the translated VU1 microprograms (out/vu1_gen.c). Semantics match runtime/vu.c. */
#ifndef VU_RT_H
#define VU_RT_H
#include <string.h>
#include <math.h>
#include "vu_gen.h"

static inline uint32_t F2U(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static inline float U2F(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }
/* an operand: the VU has no Inf / NaN, exponent 255 is just a huge number. As +-max the result does not depend
   on how the CPU treats NaN (NEON drops its sign: x86 kept it, so only the Vita drew those meshes black) */
#ifdef __ARM_NEON
#include <arm_neon.h>
/* the same test in NEON registers: on the A9 each VFP -> core register move (the integer test) stalls */
static inline float CI(float x) {
    uint32x2_t u = vreinterpret_u32_f32(vdup_n_f32(x)), m = vdup_n_u32(0x7fffffffu);   /* |x| = min(|x|, max), sign kept */
    return vget_lane_f32(vreinterpret_f32_u32(vbsl_u32(m, vmin_u32(vand_u32(u, m), vdup_n_u32(0x7f7fffffu)), u)), 0);
}
#else
static inline float CI(float x) { uint32_t u = F2U(x); return (u & 0x7f800000u) == 0x7f800000u ? U2F((u & 0x80000000u) | 0x7f7fffffu) : x; }
#endif
#ifdef __ARM_NEON
/* NEON max/min keep the value in FP registers (the integer test below costs VFP->core moves on the A9);
   NEON flushes denormals itself. NaN (from VU data the PS2 reads as huge numbers) becomes +-max as on the PC:
   left as NaN it turned vertex colours to 0, drawing whole meshes black */
static inline float CL(float x) {
    /* No NaN reaches here: every operand went through CI / VLDI (exponent 255 as +-max) or is an earlier clamped
       result, and +, -, *, multiply-add, min, max and a / b (b != 0) of finite numbers give a finite number or
       +-Inf. So the clamp is just min / max (1 cycle each instead of a NaN select) */
    float32x2_t v = vdup_n_f32(x);
    return vget_lane_f32(vmin_f32(vmax_f32(v, vdup_n_f32(-3.4028234663852886e38f)), vdup_n_f32(3.4028234663852886e38f)), 0);
}
#else
static inline float CL(float x) {                  /* clamp Inf/NaN to max, flush denormals (VU float range) */
    uint32_t u = F2U(x);
    if ((u & 0x7f800000u) == 0x7f800000u) return U2F((u & 0x80000000u) | 0x7f7fffffu);
    if ((u & 0x7f800000u) == 0) return U2F(u & 0x80000000u);
    return x;
}
#endif
/* 4-lane upper ops: VST(uq, V_op(a, b)) computes all four fields clamped; the caller keeps the ones it writes */
#ifdef __ARM_NEON
typedef float32x4_t vq_t;
#define VQ_LOCALS float uq[4] __attribute__((aligned(16))); vq_t uv;
/* store the lanes of v whose flag is 1 (x y z w), keep the others */
/* masked store as lane / half stores (no read-merge-write of the destination); the mask is a constant */
#define VSTM(p, v, X, Y, Z, W) do { float *p_ = (p); vq_t v_ = (v); \
    if (X && Y && Z && W) vst1q_f32(p_, v_); \
    else { if (X && Y) vst1_f32(p_, vget_low_f32(v_)); else { if (X) vst1q_lane_f32(p_, v_, 0); if (Y) vst1q_lane_f32(p_ + 1, v_, 1); } \
           if (Z && W) vst1_f32(p_ + 2, vget_high_f32(v_)); else { if (Z) vst1q_lane_f32(p_ + 2, v_, 2); if (W) vst1q_lane_f32(p_ + 3, v_, 3); } } \
} while (0)
#define VLD(p) vld1q_f32(p)
#define VLQM(d, s, X, Y, Z, W) VSTM(d, vld1q_f32(s), X, Y, Z, W)   /* LQ / SQ with a field mask */
#define VDUP(x) vdupq_n_f32(x)
#define VST(p, v) vst1q_f32(p, v)
static inline vq_t CLQ(vq_t v) {                    /* as CL: operands are finite, so only +-Inf to clamp */
    return vminq_f32(vmaxq_f32(v, vdupq_n_f32(-3.4028234663852886e38f)), vdupq_n_f32(3.4028234663852886e38f));
}
static inline vq_t VLDI(const float *p) {           /* VLD + CI on each lane: |x| = min(|x|, max) as integers, sign kept */
    uint32x4_t u = vld1q_u32((const uint32_t *)p), m = vdupq_n_u32(0x7fffffffu);
    return vreinterpretq_f32_u32(vbslq_u32(m, vminq_u32(vandq_u32(u, m), vdupq_n_u32(0x7f7fffffu)), u));
}
static inline vq_t VCLV(vq_t v) {                   /* CI on each lane of a vector already in a register */
    uint32x4_t u = vreinterpretq_u32_f32(v), m = vdupq_n_u32(0x7fffffffu);
    return vreinterpretq_f32_u32(vbslq_u32(m, vminq_u32(vandq_u32(u, m), vdupq_n_u32(0x7f7fffffu)), u));
}
/* broadcast field i of a register as an operand: clamp the 4 lanes in NEON, then duplicate one */
#define VBC(p, i) vdupq_lane_f32((i) < 2 ? vget_low_f32(VLDI(p)) : vget_high_f32(VLDI(p)), (i) & 1)
#define VBCV(v, i) vdupq_lane_f32((i) < 2 ? vget_low_f32(v) : vget_high_f32(v), (i) & 1)   /* lane i of a vector, broadcast */
#define VBCF(p, i) vdupq_n_f32((p)[i])          /* field known finite: no clamp */
/* ITOF / FTOI on 4 lanes: int -> float rounds to nearest as the scalar VFP does, the scales are powers of two
   (exact); float -> int truncates and saturates as FTOI does (operands are finite, so no NaN case) */
#define VITOF(p, sc) vmulq_n_f32(vcvtq_f32_s32(vld1q_s32((const int32_t *)(p))), sc)
#define VFTOI(v, sc) vreinterpretq_f32_s32(vcvtq_s32_f32(vmulq_n_f32(v, sc)))
#define V_ADD(a, b) CLQ(vaddq_f32(a, b))
#define V_SUB(a, b) CLQ(vsubq_f32(a, b))
#define V_MADD(c, a, b) CLQ(vmlaq_f32(c, a, b))
#define V_MSUB(c, a, b) CLQ(vmlsq_f32(c, a, b))
#define V_MAX(a, b) vmaxq_f32(a, b)                /* operands finite: the result is too (no clamp) */
#define V_MIN(a, b) vminq_f32(a, b)
#define V_MUL(a, b) CLQ(vmulq_f32(a, b))
/* no overflow clamp (results known not to reach +-Inf) */
#define V_ADDN(a, b) vaddq_f32(a, b)
#define V_SUBN(a, b) vsubq_f32(a, b)
#define V_MADDN(c, a, b) vmlaq_f32(c, a, b)
#define V_MSUBN(c, a, b) vmlsq_f32(c, a, b)
#define V_MULN(a, b) vmulq_f32(a, b)
/* the fields of n whose flag is 1, the others from o (a masked register write kept in a NEON register) */
#define VMRG(o, n, X, Y, Z, W) vbslq_f32((uint32x4_t){(X) ? ~0u : 0u, (Y) ? ~0u : 0u, (Z) ? ~0u : 0u, (W) ? ~0u : 0u}, n, o)
#define VSETF(v, x, k) vsetq_lane_f32(x, v, k)                       /* one field of a register kept in a variable */
#define VSETS(v, x, k) vreinterpretq_f32_s32(vsetq_lane_s32(x, vreinterpretq_s32_f32(v), k))
#define VSETU(v, x, k) vreinterpretq_f32_u32(vsetq_lane_u32(x, vreinterpretq_u32_f32(v), k))
#define VGETF(v, k) vgetq_lane_f32(v, k)
#define VGETS(v, k) vgetq_lane_s32(vreinterpretq_s32_f32(v), k)
#define VGETU(v, k) vgetq_lane_u32(vreinterpretq_u32_f32(v), k)
#define VITOFV(v, sc) vmulq_n_f32(vcvtq_f32_s32(vreinterpretq_s32_f32(v)), sc)
#define VF0C ((vq_t){0.0f, 0.0f, 0.0f, 1.0f})
#else
typedef struct { float f[4]; } vq_t;
#define VQ_LOCALS float uq[4]; vq_t uv;
#define VSTM(p, v, X, Y, Z, W) do { const int m_[4] = {X, Y, Z, W}; for (int i_ = 0; i_ < 4; i_++) if (m_[i_]) (p)[i_] = (v).f[i_]; } while (0)
static inline vq_t VLD(const float *p) { vq_t v; memcpy(v.f, p, 16); return v; }
static inline vq_t VDUP(float x) { vq_t v = {{x, x, x, x}}; return v; }
#define VST(p, v) memcpy(p, (v).f, 16)
#define VLQM(d, s, X, Y, Z, W) do { const float *s_ = (s); float t_[4]; memcpy(t_, s_, 16); const int m_[4] = {X, Y, Z, W}; for (int i_ = 0; i_ < 4; i_++) if (m_[i_]) (d)[i_] = t_[i_]; } while (0)
#define VQ_MAP(name, expr) static inline vq_t name(vq_t c, vq_t a, vq_t b) { vq_t r; (void)c; for (int i = 0; i < 4; i++) r.f[i] = CL(expr); return r; }
VQ_MAP(vq_add, a.f[i] + b.f[i]) VQ_MAP(vq_sub, a.f[i] - b.f[i]) VQ_MAP(vq_madd, c.f[i] + a.f[i] * b.f[i]) VQ_MAP(vq_msub, c.f[i] - a.f[i] * b.f[i])
VQ_MAP(vq_max, a.f[i] > b.f[i] ? a.f[i] : b.f[i]) VQ_MAP(vq_min, a.f[i] < b.f[i] ? a.f[i] : b.f[i]) VQ_MAP(vq_mul, a.f[i] * b.f[i])
#define V_ADD(a, b) vq_add(a, a, b)
#define V_SUB(a, b) vq_sub(a, a, b)
#define V_MADD(c, a, b) vq_madd(c, a, b)
#define V_MSUB(c, a, b) vq_msub(c, a, b)
#define V_MAX(a, b) vq_max(a, a, b)
#define V_MIN(a, b) vq_min(a, a, b)
#define V_MUL(a, b) vq_mul(a, a, b)
static inline float FZ(float x) { uint32_t u = F2U(x); return (u & 0x7f800000u) == 0 ? U2F(u & 0x80000000u) : x; }
#define VQ_MAPN(name, expr) static inline vq_t name(vq_t c, vq_t a, vq_t b) { vq_t r; (void)c; for (int i = 0; i < 4; i++) r.f[i] = FZ(expr); return r; }
VQ_MAPN(vq_addn, a.f[i] + b.f[i]) VQ_MAPN(vq_subn, a.f[i] - b.f[i]) VQ_MAPN(vq_maddn, c.f[i] + a.f[i] * b.f[i]) VQ_MAPN(vq_msubn, c.f[i] - a.f[i] * b.f[i]) VQ_MAPN(vq_muln, a.f[i] * b.f[i])
#define V_ADDN(a, b) vq_addn(a, a, b)
#define V_SUBN(a, b) vq_subn(a, a, b)
#define V_MADDN(c, a, b) vq_maddn(c, a, b)
#define V_MSUBN(c, a, b) vq_msubn(c, a, b)
#define V_MULN(a, b) vq_muln(a, a, b)
static inline vq_t vq_mrg(vq_t o, vq_t n, int x, int y, int z, int w) { const int m[4] = {x, y, z, w}; for (int i = 0; i < 4; i++) if (m[i]) o.f[i] = n.f[i]; return o; }
#define VMRG(o, n, X, Y, Z, W) vq_mrg(o, n, X, Y, Z, W)
static inline vq_t VSETF(vq_t v, float x, int k) { v.f[k] = x; return v; }
static inline vq_t VSETS(vq_t v, int32_t x, int k) { memcpy(&v.f[k], &x, 4); return v; }
static inline vq_t VSETU(vq_t v, uint32_t x, int k) { memcpy(&v.f[k], &x, 4); return v; }
#define VGETF(v, k) ((v).f[k])
static inline int32_t VGETS(vq_t v, int k) { int32_t x; memcpy(&x, &v.f[k], 4); return x; }
static inline uint32_t VGETU(vq_t v, int k) { uint32_t x; memcpy(&x, &v.f[k], 4); return x; }
static inline vq_t VITOFV(vq_t v, float sc) { vq_t r; for (int i = 0; i < 4; i++) { int32_t x; memcpy(&x, &v.f[i], 4); r.f[i] = (float)x * sc; } return r; }
#define VF0C ((vq_t){{0.0f, 0.0f, 0.0f, 1.0f}})
static inline vq_t VLDI(const float *p) { vq_t r; for (int i = 0; i < 4; i++) r.f[i] = CI(p[i]); return r; }
static inline vq_t VCLV(vq_t v) { vq_t r; for (int i = 0; i < 4; i++) r.f[i] = CI(v.f[i]); return r; }
#define VBC(p, i) VDUP(CI((p)[i]))
#define VBCF(p, i) VDUP((p)[i])
#define VBCV(v, i) VDUP((v).f[i])
#endif
static inline float FTOI(float s, float sc) {
    double d = (double)s * sc;
    int32_t q = d >= 2147483647.0 ? 0x7fffffff : d <= -2147483648.0 ? (int32_t)0x80000000 : d == d ? (int32_t)d
              : (F2U(s) >> 31) ? (int32_t)0x80000000 : 0x7fffffff;   /* NaN bits: a huge number to the PS2 (C gave 0 on ARM) */
    return U2F((uint32_t)q);
}
#ifndef __ARM_NEON
static inline vq_t VITOF(const float *p, float sc) { vq_t r; for (int i = 0; i < 4; i++) r.f[i] = (float)((const int32_t *)p)[i] * sc; return r; }
static inline vq_t VFTOI(vq_t v, float sc) { vq_t r; for (int i = 0; i < 4; i++) r.f[i] = FTOI(v.f[i], sc); return r; }
#endif
static inline uint32_t RNEXT(uint32_t r) { uint32_t x = ((r >> 4) ^ (r >> 22)) & 1; r = ((r << 1) | x) & 0x7fffff; return r | 0x3f800000u; }
/* MAC bits for one field: zero, sign, overflow (k = 3 - field) */
#define FLAGBITS(u, k) ((((F2U(u) & 0x7fffffffu) == 0) << (k)) | ((F2U(u) >> 31) << (4 + (k))) | (((F2U(u) & 0x7fffffffu) == 0x7f7fffffu) << (12 + (k))))
#define STBITS(m) ((((m) & 0x000f) != 0) | ((((m) & 0x00f0) != 0) << 1) | ((((m) & 0x0f00) != 0) << 2) | ((((m) & 0xf000) != 0) << 3))
#ifndef VU_MEMMASK
#define VU_MEMMASK 0x3fffu                       /* VU1 data memory; out/vu0_gen.c defines 0xfffu for VU0 */
#endif
#define MEM(a) (mem + (((uint32_t)(a) * 16u) & VU_MEMMASK))

#define VU_LOCALS vf_t VF[32], ACC; uint16_t VI[16]; float Q, P, I, QP, PP; uint32_t R, MAC, ST, CLIP; uint8_t *mem = V->mem; uint32_t bail_pc = 0;
#define VU_LOAD memcpy(VF, V->vf, sizeof VF); ACC = V->acc; memcpy(VI, V->vi, sizeof VI); Q = V->q; P = V->p; I = V->i; QP = Q; PP = P; \
                R = V->r; MAC = V->mac; ST = V->status; CLIP = V->clip;
#define VU_STORE memcpy(V->vf, VF, sizeof VF); V->acc = ACC; memcpy(V->vi, VI, sizeof VI); V->q = Q; V->p = P; V->i = I; \
                 V->r = R; V->mac = MAC; V->status = ST; V->clip = CLIP; V->cycle += 64;
/* at a program's end (E bit): MAC and status are not kept, so the compiler drops every flag computation that no
   FMAND / FSAND of the same program reads (CoN's programs each set the flags they test); bail-outs keep them */
#define VU_STORE_END memcpy(V->vf, VF, sizeof VF); V->acc = ACC; memcpy(V->vi, VI, sizeof VI); V->q = Q; V->p = P; V->i = I; \
                 V->r = R; V->clip = CLIP; V->cycle += 64; (void)MAC; (void)ST;
/* the same without the 32 VF registers: tools/vu_selregs.py copies only those a program names (22 Dec) */
#define VU_LOAD_R ACC = V->acc; memcpy(VI, V->vi, sizeof VI); Q = V->q; P = V->p; I = V->i; QP = Q; PP = P; \
                R = V->r; MAC = V->mac; ST = V->status; CLIP = V->clip;
#define VU_STORE_R V->acc = ACC; memcpy(V->vi, VI, sizeof VI); V->q = Q; V->p = P; V->i = I; \
                 V->r = R; V->mac = MAC; V->status = ST; V->clip = CLIP; V->cycle += 64;
#define VU_STORE_END_R V->acc = ACC; memcpy(V->vi, VI, sizeof VI); V->q = Q; V->p = P; V->i = I; \
                 V->r = R; V->clip = CLIP; V->cycle += 64; (void)MAC; (void)ST;
#define BAIL(pc) do { bail_pc = (pc); goto bail; } while (0)
#define FLUSH_OUT() ((void)0)

void gif_path1(uint32_t qaddr);
void vu1_interp_from(VU *v, uint32_t pc);
#endif

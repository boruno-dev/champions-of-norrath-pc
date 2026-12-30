/* VU0 / VU1 microprogram interpreter.
 * Upper (FMAC) and lower instructions of a pair read their operands before either writes; when both write
 * the same register the upper result wins. Q (DIV/SQRT/RSQRT) and P (EFU) results arrive after their real
 * latencies, because software-pipelined microcode reads the previous Q while the next DIV is in flight.
 * FMAC results and flags are treated as immediate (the hardware stalls on those hazards). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <float.h>
#include "kernel.h"
#include "vu.h"
#include "gs.h"
#ifdef _WIN32
#include <direct.h>
#else
#include <sys/stat.h>
#define mkdir(p) mkdir(p, 0777)
#endif
#define DBGENV(name) __extension__({ static int dbg_v_ = -1; if (dbg_v_ < 0) dbg_v_ = getenv(name) != NULL; dbg_v_; })

VU vu1;
unsigned long long vu1_instrs, vu_total_instrs;

static inline float clampf(float x) {
    uint32_t u; memcpy(&u, &x, 4);
    if ((u & 0x7f800000u) == 0x7f800000u) { u = (u & 0x80000000u) | 0x7f7fffffu; memcpy(&x, &u, 4); }
    else if ((u & 0x7f800000u) == 0) { u &= 0x80000000u; memcpy(&x, &u, 4); }    /* denormals flush to zero */
    return x;
}
static inline uint32_t f2u(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static inline float opnd(float x) { uint32_t u = f2u(x); if ((u & 0x7f800000u) == 0x7f800000u) { u = (u & 0x80000000u) | 0x7f7fffffu; memcpy(&x, &u, 4); } return x; }
static inline float u2f(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }

#define DX(d) ((d) & 8)
#define DOF(d, i) ((d) & (8 >> (i)))

/* pending upper result */
static FILE *vu_trace_f; static int vu_trace_on;
typedef struct { int reg; int dest; float v[4]; int to_acc; int flags; int raw; uint32_t clip; int has_clip; } Up;

#define FMAC_LAT 4
static void fq_push(VU *v, int kind, uint32_t mac, uint32_t st, uint32_t clipf) {
    if (v->fq_n == 16) { v->fq_head = (v->fq_head + 1) & 15; v->fq_n--; }
    int i = (v->fq_head + v->fq_n++) & 15;
    v->fq[i].at = v->cycle + FMAC_LAT; v->fq[i].kind = kind; v->fq[i].mac = mac; v->fq[i].st = st; v->fq[i].clipf = clipf;
}
static void fq_apply(VU *v, uint64_t upto) {
    while (v->fq_n && v->fq[v->fq_head].at <= upto) {
        int i = v->fq_head;
        if (v->fq[i].kind == 0) { v->mac = v->fq[i].mac; uint32_t st = v->fq[i].st; v->status = (v->status & 0xff0) | st | (st << 6); }
        else v->clip = ((v->clip << 6) | v->fq[i].clipf) & 0xffffff;
        v->fq_head = (v->fq_head + 1) & 15; v->fq_n--;
    }
}
static void set_flags(VU *v, const float *r, int dest) {
    uint32_t mac = 0;
    for (int i = 0; i < 4; i++) if (DOF(dest, i)) {
        uint32_t u = f2u(r[i]);
        if ((u & 0x7fffffffu) == 0) mac |= 1u << (3 - i);
        if (u & 0x80000000u) mac |= 1u << (7 - i);
        if ((u & 0x7fffffffu) == 0x7f7fffffu) mac |= 1u << (15 - i);
    }
    uint32_t st = 0;
    if (mac & 0x000f) st |= 1; if (mac & 0x00f0) st |= 2; if (mac & 0x0f00) st |= 4; if (mac & 0xf000) st |= 8;
    fq_push(v, 0, mac, st, 0);
}

/* ---------- upper ---------- */
static void upper(VU *v, uint32_t in, Up *u) {
    int dest = (in >> 21) & 15, ft = (in >> 16) & 31, fs = (in >> 11) & 31, fd = (in >> 6) & 31, bc = in & 3;
    int op = in & 63;
    float Sv[4], Tv[4], Iv = opnd(v->i);                      /* operands: exponent 255 is +-huge, not Inf/NaN */
    for (int i = 0; i < 4; i++) { Sv[i] = opnd(v->vf[fs].f[i]); Tv[i] = opnd(v->vf[ft].f[i]); }
    const float *S = Sv, *T = Tv, *A = v->acc.f;
    float b[4], r[4] = {0, 0, 0, 0};
    u->reg = -1; u->to_acc = 0; u->flags = 1; u->dest = dest; u->raw = 0; u->has_clip = 0;
    int kind;                                   /* 0 add 1 sub 2 madd 3 msub 4 max 5 mini 6 mul */
    if (op < 0x3c) {
        u->reg = fd;
        if (op < 0x1c) { for (int i = 0; i < 4; i++) b[i] = T[bc]; kind = op >> 2; }
        else switch (op) {
            case 0x1c: for (int i = 0; i < 4; i++) b[i] = v->q; kind = 6; break;     /* MULq */
            case 0x1d: for (int i = 0; i < 4; i++) b[i] = Iv; kind = 4; break;     /* MAXi */
            case 0x1e: for (int i = 0; i < 4; i++) b[i] = Iv; kind = 6; break;     /* MULi */
            case 0x1f: for (int i = 0; i < 4; i++) b[i] = Iv; kind = 5; break;     /* MINIi */
            case 0x20: for (int i = 0; i < 4; i++) b[i] = v->q; kind = 0; break;     /* ADDq */
            case 0x21: for (int i = 0; i < 4; i++) b[i] = v->q; kind = 2; break;     /* MADDq */
            case 0x22: for (int i = 0; i < 4; i++) b[i] = Iv; kind = 0; break;     /* ADDi */
            case 0x23: for (int i = 0; i < 4; i++) b[i] = Iv; kind = 2; break;     /* MADDi */
            case 0x24: for (int i = 0; i < 4; i++) b[i] = v->q; kind = 1; break;     /* SUBq */
            case 0x25: for (int i = 0; i < 4; i++) b[i] = v->q; kind = 3; break;     /* MSUBq */
            case 0x26: for (int i = 0; i < 4; i++) b[i] = Iv; kind = 1; break;     /* SUBi */
            case 0x27: for (int i = 0; i < 4; i++) b[i] = Iv; kind = 3; break;     /* MSUBi */
            case 0x28: memcpy(b, T, 16); kind = 0; break;
            case 0x29: memcpy(b, T, 16); kind = 2; break;
            case 0x2a: memcpy(b, T, 16); kind = 6; break;
            case 0x2b: memcpy(b, T, 16); kind = 4; break;
            case 0x2c: memcpy(b, T, 16); kind = 1; break;
            case 0x2d: memcpy(b, T, 16); kind = 3; break;
            case 0x2e:                                                                 /* OPMSUB */
                r[0] = A[0] - S[1] * T[2]; r[1] = A[1] - S[2] * T[0]; r[2] = A[2] - S[0] * T[1];
                for (int i = 0; i < 4; i++) u->v[i] = clampf(r[i]);
                u->dest = 14; return;
            case 0x2f: memcpy(b, T, 16); kind = 5; break;
            default: u->reg = -1; u->flags = 0; return;
        }
    } else {
        int x = ((in >> 4) & 0x7c) | (in & 3);
        u->to_acc = 1;
        if (x < 0x10) { for (int i = 0; i < 4; i++) b[i] = T[bc]; kind = x >> 2; }
        else if (x >= 0x18 && x < 0x1c) { for (int i = 0; i < 4; i++) b[i] = T[bc]; kind = 6; }
        else switch (x) {
            case 0x10: case 0x11: case 0x12: case 0x13: {                              /* ITOF0/4/12/15 */
                static const float sc[4] = {1.0f, 1.0f / 16, 1.0f / 4096, 1.0f / 32768};
                for (int i = 0; i < 4; i++) u->v[i] = (float)v->vf[fs].s[i] * sc[x & 3];
                u->to_acc = 0; u->reg = ft; u->flags = 0; return;
            }
            case 0x14: case 0x15: case 0x16: case 0x17: {                              /* FTOI0/4/12/15 */
                static const float sc[4] = {1.0f, 16.0f, 4096.0f, 32768.0f};
                for (int i = 0; i < 4; i++) {
                    double d = (double)S[i] * sc[x & 3];
                    int32_t q = d >= 2147483647.0 ? 0x7fffffff : d <= -2147483648.0 ? (int32_t)0x80000000 : d == d ? (int32_t)d
                              : (f2u(S[i]) >> 31) ? (int32_t)0x80000000 : 0x7fffffff;   /* NaN bits: huge to the PS2 (C gave 0 on ARM) */
                    memcpy(&u->v[i], &q, 4);
                }
                u->to_acc = 0; u->reg = ft; u->flags = 0; u->raw = 1; return;
            }
            case 0x1c: for (int i = 0; i < 4; i++) b[i] = v->q; kind = 6; break;      /* MULAq */
            case 0x1d: for (int i = 0; i < 4; i++) u->v[i] = fabsf(S[i]);               /* ABS */
                u->to_acc = 0; u->reg = ft; u->flags = 0; return;
            case 0x1e: for (int i = 0; i < 4; i++) b[i] = Iv; kind = 6; break;      /* MULAi */
            case 0x1f: {                                                                /* CLIP */
                float w = fabsf(T[3]); uint32_t f = 0;
                if (S[0] > w) f |= 1; if (S[0] < -w) f |= 2; if (S[1] > w) f |= 4; if (S[1] < -w) f |= 8;
                if (S[2] > w) f |= 16; if (S[2] < -w) f |= 32;
                u->has_clip = 1; u->clip = f; u->to_acc = 0; u->reg = -1; return;
            }
            case 0x20: for (int i = 0; i < 4; i++) b[i] = v->q; kind = 0; break;
            case 0x21: for (int i = 0; i < 4; i++) b[i] = v->q; kind = 2; break;
            case 0x22: for (int i = 0; i < 4; i++) b[i] = Iv; kind = 0; break;
            case 0x23: for (int i = 0; i < 4; i++) b[i] = Iv; kind = 2; break;
            case 0x24: for (int i = 0; i < 4; i++) b[i] = v->q; kind = 1; break;
            case 0x25: for (int i = 0; i < 4; i++) b[i] = v->q; kind = 3; break;
            case 0x26: for (int i = 0; i < 4; i++) b[i] = Iv; kind = 1; break;
            case 0x27: for (int i = 0; i < 4; i++) b[i] = Iv; kind = 3; break;
            case 0x28: memcpy(b, T, 16); kind = 0; break;
            case 0x29: memcpy(b, T, 16); kind = 2; break;
            case 0x2a: memcpy(b, T, 16); kind = 6; break;
            case 0x2c: memcpy(b, T, 16); kind = 1; break;
            case 0x2d: memcpy(b, T, 16); kind = 3; break;
            case 0x2e:                                                                  /* OPMULA */
                u->v[0] = clampf(S[1] * T[2]); u->v[1] = clampf(S[2] * T[0]); u->v[2] = clampf(S[0] * T[1]); u->v[3] = 0;
                u->dest = 14; return;
            default: u->to_acc = 0; u->reg = -1; u->flags = 0; return;                  /* NOP */
        }
    }
    for (int i = 0; i < 4; i++) {
        float a = S[i], c = b[i];
        switch (kind) {
        case 0: r[i] = a + c; break;
        case 1: r[i] = a - c; break;
        case 2: r[i] = A[i] + a * c; break;
        case 3: r[i] = A[i] - a * c; break;
        case 4: r[i] = a > c ? a : c; break;
        case 5: r[i] = a < c ? a : c; break;
        default: r[i] = a * c; break;
        }
        u->v[i] = clampf(r[i]);
    }
    if (kind == 4 || kind == 5) u->flags = 0;
}

static void commit_upper(VU *v, Up *u) {
    if (u->has_clip) { fq_push(v, 1, 0, 0, u->clip); return; }
    float *dst = u->to_acc ? v->acc.f : (u->reg > 0 ? v->vf[u->reg].f : NULL);
    if (dst) for (int i = 0; i < 4; i++) if (DOF(u->dest, i)) memcpy(&dst[i], &u->v[i], 4);
    if (!u->to_acc && u->reg > 0) for (int i = 0; i < 4; i++) if (DOF(u->dest, i)) v->vf_ready[u->reg][i] = v->cycle + FMAC_LAT;
    if (u->flags) set_flags(v, u->v, u->dest);
}

/* ---------- lower ---------- */
static inline uint8_t *qw(VU *v, uint32_t a) { return v->mem + ((a * 16) & v->mem_mask); }

static void q_issue(VU *v, float val, int lat) {
    if (v->q_wait) { if (v->cycle < v->q_done) v->cycle = v->q_done; v->q = v->q_pend; }        /* a DIV in flight stalls the next */
    v->q_pend = val; v->q_done = v->cycle + lat; v->q_wait = 1;
}
static void p_issue(VU *v, float val, int lat) {
    if (v->p_wait) { if (v->cycle < v->p_done) v->cycle = v->p_done; v->p = v->p_pend; }
    v->p_pend = val; v->p_done = v->cycle + lat; v->p_wait = 1;
}

static void rnext(VU *v) {
    uint32_t x = ((v->r >> 4) ^ (v->r >> 22)) & 1;
    v->r = ((v->r << 1) | x) & 0x7fffff; v->r |= 0x3f800000u;
}

/* returns: 0 normal, 1 branch taken (target in *tgt) */
static int lower(VU *v, uint32_t in, uint32_t pc, uint32_t *tgt, int *wr_vf, int *wr_vi) {
    int dest = (in >> 21) & 15, it = (in >> 16) & 31, is = (in >> 11) & 31, id = (in >> 6) & 31;
    int fsf = (in >> 21) & 3, ftf = (in >> 23) & 3;
    int32_t imm11 = (int32_t)(in << 21) >> 21;
    uint16_t *vi = v->vi;
    float *Sf = v->vf[is].f, *Tf = v->vf[it].f;
    float So[4] = {opnd(Sf[0]), opnd(Sf[1]), opnd(Sf[2]), opnd(Sf[3])};   /* math operands (DIV, SQRT, EFU) */
    *wr_vf = -1; *wr_vi = -1;
    if (in >> 31) {
        int op = in & 63;
        switch (op) {
        case 0x30: if (id & 15) vi[id & 15] = vi[is & 15] + vi[it & 15]; return 0;     /* IADD */
        case 0x31: if (id & 15) vi[id & 15] = vi[is & 15] - vi[it & 15]; return 0;     /* ISUB */
        case 0x32: if (it & 15) vi[it & 15] = vi[is & 15] + ((int32_t)(id << 27) >> 27); return 0;  /* IADDI */
        case 0x34: if (id & 15) vi[id & 15] = vi[is & 15] & vi[it & 15]; return 0;     /* IAND */
        case 0x35: if (id & 15) vi[id & 15] = vi[is & 15] | vi[it & 15]; return 0;     /* IOR */
        case 0x3c: case 0x3d: case 0x3e: case 0x3f: break;
        default: return 0;
        }
        int x = ((in >> 4) & 0x7c) | (in & 3);
        float *dst;
        switch (x) {
        case 0x30: if (it) { float t[4]; memcpy(t, Sf, 16); for (int i = 0; i < 4; i++) if (DOF(dest, i)) v->vf[it].f[i] = t[i]; *wr_vf = it; } return 0;   /* MOVE */
        case 0x31: if (it) { float t[4] = {Sf[1], Sf[2], Sf[3], Sf[0]}; for (int i = 0; i < 4; i++) if (DOF(dest, i)) v->vf[it].f[i] = t[i]; *wr_vf = it; } return 0;  /* MR32 */
        case 0x34: case 0x36: {                                                         /* LQI / LQD */
            if (x == 0x36 && (is & 15)) vi[is & 15]--;
            uint8_t *m = qw(v, vi[is & 15]);
            if (it) { float t[4]; memcpy(t, m, 16); for (int i = 0; i < 4; i++) if (DOF(dest, i)) v->vf[it].f[i] = t[i]; *wr_vf = it; }
            if (x == 0x34 && (is & 15)) vi[is & 15]++;
            return 0;
        }
        case 0x35: case 0x37: {                                                         /* SQI / SQD: fs = is, base = it */
            if (x == 0x37 && (it & 15)) vi[it & 15]--;
            uint8_t *m = qw(v, vi[it & 15]);
            for (int i = 0; i < 4; i++) if (DOF(dest, i)) memcpy(m + 4 * i, &Sf[i], 4);
            if (x == 0x35 && (it & 15)) vi[it & 15]++;
            return 0;
        }
        case 0x38: {                                                                    /* DIV */
            float a = opnd(Sf[fsf]), b = opnd(Tf[ftf]);
            v->status &= ~0x30u;
            if (b == 0) { v->status |= (a == 0) ? 0x410 : 0x820; q_issue(v, u2f(((f2u(a) ^ f2u(b)) & 0x80000000u) | 0x7f7fffffu), 7); }
            else q_issue(v, clampf(a / b), 7);
            return 0;
        }
        case 0x39: { float b = opnd(Tf[ftf]); v->status &= ~0x30u; if (b < 0) v->status |= 0x410; q_issue(v, sqrtf(fabsf(b)), 7); return 0; }   /* SQRT */
        case 0x3a: {                                                                    /* RSQRT */
            float a = opnd(Sf[fsf]), b = opnd(Tf[ftf]);
            v->status &= ~0x30u;
            if (b == 0) { v->status |= 0x820; q_issue(v, u2f((f2u(a) & 0x80000000u) | 0x7f7fffffu), 13); }
            else { if (b < 0) v->status |= 0x410; q_issue(v, clampf(a / sqrtf(fabsf(b))), 13); }
            return 0;
        }
        case 0x3b: if (v->q_wait) { if (v->cycle < v->q_done) v->cycle = v->q_done; v->q = v->q_pend; v->q_wait = 0; } return 0;   /* WAITQ */
        case 0x3c: if (it & 15) vi[it & 15] = (uint16_t)f2u(Sf[fsf]); return 0;          /* MTIR */
        case 0x3d: if (it) { int32_t s = (int16_t)vi[is & 15]; for (int i = 0; i < 4; i++) if (DOF(dest, i)) memcpy(&v->vf[it].f[i], &s, 4); *wr_vf = it; } return 0;  /* MFIR */
        case 0x3e: {                                                                    /* ILWR */
            uint8_t *m = qw(v, vi[is & 15]);
            for (int i = 0; i < 4; i++) if (DOF(dest, i)) { uint32_t w; memcpy(&w, m + 4 * i, 4); if (it & 15) vi[it & 15] = (uint16_t)w; break; }
            return 0;
        }
        case 0x3f: {                                                                    /* ISWR */
            uint8_t *m = qw(v, vi[is & 15]); uint32_t w = vi[it & 15];
            for (int i = 0; i < 4; i++) if (DOF(dest, i)) memcpy(m + 4 * i, &w, 4);
            return 0;
        }
        case 0x40: case 0x41:                                                           /* RNEXT / RGET */
            if (x == 0x40) rnext(v);
            if (it) { for (int i = 0; i < 4; i++) if (DOF(dest, i)) memcpy(&v->vf[it].f[i], &v->r, 4); *wr_vf = it; }
            return 0;
        case 0x42: v->r = 0x3f800000u | (f2u(Sf[fsf]) & 0x7fffff); return 0;            /* RINIT */
        case 0x43: v->r = 0x3f800000u | ((v->r ^ f2u(Sf[fsf])) & 0x7fffff); return 0;   /* RXOR */
        case 0x64: if (it) { for (int i = 0; i < 4; i++) if (DOF(dest, i)) v->vf[it].f[i] = v->p; *wr_vf = it; } return 0;   /* MFP */
        case 0x68: if (it & 15) vi[it & 15] = (uint16_t)v->top; return 0;               /* XTOP */
        case 0x69: if (it & 15) vi[it & 15] = (uint16_t)v->itop; return 0;              /* XITOP */
        case 0x6c: if (v->id == 1) gif_path1(vi[is & 15]); return 0;                    /* XGKICK */
        case 0x70: p_issue(v, So[0] * So[0] + So[1] * So[1] + So[2] * So[2], 11); return 0;            /* ESADD */
        case 0x71: p_issue(v, clampf(1.0f / (So[0] * So[0] + So[1] * So[1] + So[2] * So[2])), 18); return 0;   /* ERSADD */
        case 0x72: p_issue(v, sqrtf(So[0] * So[0] + So[1] * So[1] + So[2] * So[2]), 18); return 0;     /* ELENG */
        case 0x73: p_issue(v, clampf(1.0f / sqrtf(So[0] * So[0] + So[1] * So[1] + So[2] * So[2])), 24); return 0;   /* ERLENG */
        case 0x74: p_issue(v, atan2f(So[1], So[0]), 54); return 0;                     /* EATANxy */
        case 0x75: p_issue(v, atan2f(So[2], So[0]), 54); return 0;                     /* EATANxz */
        case 0x76: p_issue(v, So[0] + So[1] + So[2] + So[3], 12); return 0;             /* ESUM */
        case 0x78: p_issue(v, sqrtf(fabsf(So[fsf])), 12); return 0;                    /* ESQRT */
        case 0x79: p_issue(v, clampf(1.0f / sqrtf(fabsf(So[fsf]))), 18); return 0;     /* ERSQRT */
        case 0x7a: p_issue(v, clampf(1.0f / So[fsf]), 12); return 0;                   /* ERCPR */
        case 0x7b: if (v->p_wait) { if (v->cycle < v->p_done) v->cycle = v->p_done; v->p = v->p_pend; v->p_wait = 0; } return 0;   /* WAITP */
        case 0x7c: p_issue(v, sinf(So[fsf]), 29); return 0;                            /* ESIN */
        case 0x7d: p_issue(v, atanf(So[fsf]), 54); return 0;                           /* EATAN */
        case 0x7e: p_issue(v, expf(-So[fsf]), 44); return 0;                           /* EEXP */
        default: (void)dst; return 0;
        }
    }
    int op = in >> 25;
    uint32_t imm12 = ((in >> 10) & 0x800) | (in & 0x7ff), imm24 = in & 0xffffff;
    uint32_t imm15 = (in & 0x7ff) | (((in >> 21) & 15) << 11);
    switch (op) {
    case 0x00: {                                                                        /* LQ */
        uint8_t *m = qw(v, vi[is & 15] + imm11);
        if (vu_trace_on) fprintf(vu_trace_f, "L %04x %x\n", pc, (vi[is & 15] + imm11) & 0x3ff);
        if (it) { float t[4]; memcpy(t, m, 16); for (int i = 0; i < 4; i++) if (DOF(dest, i)) v->vf[it].f[i] = t[i]; *wr_vf = it; }
        return 0;
    }
    case 0x01: {                                                                        /* SQ: fs = is, base = it */
        uint8_t *m = qw(v, vi[it & 15] + imm11);
        if (vu_trace_on) fprintf(vu_trace_f, "S %04x %x %d\n", pc, (vi[it & 15] + imm11) & 0x3ff, dest);
        if (v->id == 1 && (((vi[it & 15] + imm11) & 0x3ff) == v->top + 0x44) && DBGENV("CON_VULOG")) {
            static int k; if (k++ < 6) { fprintf(stderr, "[vu] SQ to top+44 at pc %04x base vi%d=%x imm %d; vi:", pc, it & 15, vi[it & 15], imm11);
                for (int j = 1; j < 16; j++) fprintf(stderr, " %x", vi[j]); fprintf(stderr, "\n"); } }
        for (int i = 0; i < 4; i++) if (DOF(dest, i)) memcpy(m + 4 * i, &Sf[i], 4);
        return 0;
    }
    case 0x04: {                                                                        /* ILW */
        uint8_t *m = qw(v, vi[is & 15] + imm11);
        for (int i = 0; i < 4; i++) if (DOF(dest, i)) { uint32_t w; memcpy(&w, m + 4 * i, 4); if (it & 15) vi[it & 15] = (uint16_t)w; break; }
        return 0;
    }
    case 0x05: {                                                                        /* ISW */
        uint8_t *m = qw(v, vi[is & 15] + imm11); uint32_t w = vi[it & 15];
        for (int i = 0; i < 4; i++) if (DOF(dest, i)) memcpy(m + 4 * i, &w, 4);
        return 0;
    }
    case 0x08: if (it & 15) vi[it & 15] = vi[is & 15] + imm15; return 0;               /* IADDIU */
    case 0x09: if (it & 15) vi[it & 15] = vi[is & 15] - imm15; return 0;               /* ISUBIU */
    case 0x10: vi[1] = (v->clip & 0xffffff) == imm24; return 0;                         /* FCEQ */
    case 0x11: v->clip = imm24; return 0;                                               /* FCSET */
    case 0x12: vi[1] = (v->clip & imm24) != 0; return 0;                                /* FCAND */
    case 0x13: vi[1] = ((v->clip | imm24) & 0xffffff) == 0xffffff; return 0;           /* FCOR */
    case 0x14: if (it & 15) vi[it & 15] = (v->status & 0xfff) == imm12; return 0;       /* FSEQ */
    case 0x15: v->status = (v->status & 0x3f) | (imm12 & 0xfc0); return 0;              /* FSSET */
    case 0x16: if (it & 15) vi[it & 15] = v->status & imm12; return 0;                  /* FSAND */
    case 0x17: if (it & 15) vi[it & 15] = ((v->status | imm12) & 0xfff) == 0xfff; return 0;   /* FSOR */
    case 0x18: if (it & 15) vi[it & 15] = (v->mac & 0xffff) == vi[is & 15]; return 0;   /* FMEQ */
    case 0x1a: if (it & 15) vi[it & 15] = v->mac & vi[is & 15]; return 0;               /* FMAND */
    case 0x1b: if (it & 15) vi[it & 15] = ((v->mac | vi[is & 15]) & 0xffff) == 0xffff; return 0;   /* FMOR */
    case 0x1c: if (it & 15) vi[it & 15] = v->clip & 0xfff; return 0;                    /* FCGET */
    case 0x20: *tgt = pc + 8 + imm11 * 8; return 1;                                     /* B */
    case 0x21: *tgt = pc + 8 + imm11 * 8; if (it & 15) vi[it & 15] = (uint16_t)((pc + 16) / 8); return 1;   /* BAL */
    case 0x24: *tgt = vi[is & 15] * 8u; return 1;                                       /* JR */
    case 0x25: *tgt = vi[is & 15] * 8u; if (it & 15) vi[it & 15] = (uint16_t)((pc + 16) / 8); return 1;    /* JALR */
    case 0x28: if (vi[it & 15] == vi[is & 15]) { *tgt = pc + 8 + imm11 * 8; return 1; } return 0;   /* IBEQ */
    case 0x29: if (vi[it & 15] != vi[is & 15]) { *tgt = pc + 8 + imm11 * 8; return 1; } return 0;   /* IBNE */
    case 0x2c: if ((int16_t)vi[is & 15] < 0) { *tgt = pc + 8 + imm11 * 8; return 1; } return 0;     /* IBLTZ */
    case 0x2d: if ((int16_t)vi[is & 15] > 0) { *tgt = pc + 8 + imm11 * 8; return 1; } return 0;     /* IBGTZ */
    case 0x2e: if ((int16_t)vi[is & 15] <= 0) { *tgt = pc + 8 + imm11 * 8; return 1; } return 0;    /* IBLEZ */
    case 0x2f: if ((int16_t)vi[is & 15] >= 0) { *tgt = pc + 8 + imm11 * 8; return 1; } return 0;    /* IBGEZ */
    }
    return 0;
}

static inline uint64_t rdy(const VU *v, int reg, int fields) {
    uint64_t m = 0;
    if (!reg) return 0;
    for (int i = 0; i < 4; i++) if ((fields & (8 >> i)) && v->vf_ready[reg][i] > m) m = v->vf_ready[reg][i];
    return m;
}
#define MAX2(a, b) ((a) > (b) ? (a) : (b))
/* cycle at which the pair's VF sources are all available */
static uint64_t need(const VU *v, uint32_t hi, uint32_t lo) {
    uint64_t m;
    int dest = (hi >> 21) & 15, ft = (hi >> 16) & 31, fs = (hi >> 11) & 31, op = hi & 63, bc = hi & 3;
    if (op < 0x3c) {
        if (op < 0x1c) m = MAX2(rdy(v, fs, dest), rdy(v, ft, 8 >> bc));
        else if (op < 0x28) m = rdy(v, fs, dest);
        else if (op == 0x2e) m = MAX2(rdy(v, fs, 14), rdy(v, ft, 14));
        else m = MAX2(rdy(v, fs, dest), rdy(v, ft, dest));
    } else {
        int x = ((hi >> 4) & 0x7c) | (hi & 3);
        if (x < 0x10 || (x >= 0x18 && x < 0x1c)) m = MAX2(rdy(v, fs, dest), rdy(v, ft, 8 >> (x & 3)));
        else if (x < 0x18 || x == 0x1d || x == 0x1c || x == 0x1e || (x >= 0x20 && x <= 0x27)) m = rdy(v, fs, dest);
        else if (x == 0x1f) m = MAX2(rdy(v, fs, 14), rdy(v, ft, 1));
        else if (x == 0x2e) m = MAX2(rdy(v, fs, 14), rdy(v, ft, 14));
        else if (x == 0x2f) m = 0;
        else m = MAX2(rdy(v, fs, dest), rdy(v, ft, dest));
    }
    if (hi & 0x80000000u) return m;
    int ld = (lo >> 21) & 15, it = (lo >> 16) & 31, is = (lo >> 11) & 31, fsf = 8 >> ((lo >> 21) & 3), ftf = 8 >> ((lo >> 23) & 3);
    if (lo >> 31) {
        if ((lo & 63) < 0x3c) return m;
        int x = ((lo >> 4) & 0x7c) | (lo & 3);
        uint64_t l = 0;
        switch (x) {
        case 0x30: case 0x31: l = rdy(v, is, 15); break;
        case 0x35: case 0x37: l = rdy(v, is, ld); break;
        case 0x38: case 0x3a: l = MAX2(rdy(v, is, fsf), rdy(v, it, ftf)); break;
        case 0x39: l = rdy(v, it, ftf); break;
        case 0x3c: case 0x42: case 0x43: case 0x78: case 0x79: case 0x7a: case 0x7c: case 0x7d: case 0x7e: l = rdy(v, is, fsf); break;
        case 0x70: case 0x71: case 0x72: case 0x73: case 0x74: case 0x75: case 0x76: l = rdy(v, is, 15); break;
        }
        return MAX2(m, l);
    }
    if ((lo >> 25) == 0x01) return MAX2(m, rdy(v, is, ld));
    return m;
}

/* VI register written by a lower instruction (-1 if none); *rf = it is a flag read (FSAND, FCAND, ...) */
static int vi_written(uint32_t lo, int *rf) {
    *rf = 0;
    int it = (lo >> 16) & 15, is = (lo >> 11) & 15, id = (lo >> 6) & 15;
    if (lo >> 31) {
        int op = lo & 63;
        if (op == 0x30 || op == 0x31 || op == 0x34 || op == 0x35) return id;
        if (op == 0x32) return it;
        if (op < 0x3c) return -1;
        int x = ((lo >> 4) & 0x7c) | (lo & 3);
        switch (x) {
        case 0x34: case 0x36: return is;
        case 0x35: case 0x37: return it;
        case 0x3c: case 0x3e: case 0x68: case 0x69: return it;
        }
        return -1;
    }
    switch (lo >> 25) {
    case 0x04: case 0x08: case 0x09: case 0x21: case 0x25: return it;
    case 0x10: case 0x12: case 0x13: *rf = 1; return 1;
    case 0x14: case 0x16: case 0x17: case 0x18: case 0x1a: case 0x1b: case 0x1c: *rf = 1; return it;
    }
    return -1;
}
typedef struct { int reg, rf, cyc; uint16_t vi[16]; } VHist;

uint32_t vu1_cur_prog;
/* CON_VUHIST=file (with CON_VUINTERP): VU1 instruction counts per address over 300 frames from CON_VUHIST_AT */
extern unsigned long long hw_frames;
static int vh_on = -1; static unsigned long long vh_cnt[2048], vh_from;
static long vu_ilimit = 50000000, vu_ilast;                  /* cycles before a run is given up (the tests on random data lower it) */
static void vu_interp(VU *v, uint32_t pc) {
    if (vh_on < 0) { vh_on = getenv("CON_VUHIST") != NULL; vh_from = getenv("CON_VUHIST_AT") ? strtoull(getenv("CON_VUHIST_AT"), 0, 10) : 0; }
    { extern unsigned long long hw_frames; static int k;
      vu_trace_on = 0;
      if (v->id == 1 && pc == 0x220 && hw_frames > 3000 && DBGENV("CON_VUTRACE") && k < 3) {
          k++; vu_trace_on = 1; if (!vu_trace_f) vu_trace_f = fopen("vutrace.txt", "w");
          fprintf(vu_trace_f, "RUN top %x itop %x\n", v->top, v->itop);
          for (int i = 0; i < 0x400; i++) { uint32_t *q = (uint32_t *)(v->mem + i * 16); fprintf(vu_trace_f, "M %x %08x %08x %08x %08x\n", i, q[0], q[1], q[2], q[3]); } } }
    PROF_START(t0);
    uint32_t start_pc = pc;
    static int vulog = -1; static uint32_t vuhist[2048];
    if (vulog < 0) vulog = getenv("CON_VULOG") != NULL;
    static int watch_q = -2; static uint8_t watch_old[16];
    if (watch_q == -2) watch_q = getenv("CON_VUWATCH") ? (int)strtol(getenv("CON_VUWATCH"), 0, 16) : -1;
    if (watch_q >= 0 && v->id == 1) memcpy(watch_old, v->mem + watch_q * 16, 16);
    { extern int gif_log_next; static int k; extern unsigned long long hw_frames;
      if (DBGENV("CON_GIFLOG") && v->id == 1 && pc == 0x220 && hw_frames > 3000 && k < 1) { k++; gif_log_next = 3; } }
    if (watch_q >= 0 && v->id == 1 && pc == 0x220) { static int k; uint32_t *m = (uint32_t *)(v->mem + (v->top + 0x44) * 16);
        if (k++ < 6) fprintf(stderr, "[vu] start 0220 top %x itop %x: mem[top+44] %08x %08x %08x %08x\n", v->top, v->itop, m[0], m[1], m[2], m[3]); }
    int stop_after = 0, have_branch = 0; uint32_t branch_to = 0;
    VHist hist[4]; int hn = 0;
    v->running = 1;
    for (long n = 0; n < vu_ilimit; n++) {
        pc &= v->code_mask; vu_ilast = n;
        if (vulog) vuhist[pc >> 3]++;
        if (v->id == 1 && vh_on) { if (hw_frames >= vh_from && hw_frames < vh_from + 300) vh_cnt[pc >> 3]++;
            else if (hw_frames >= vh_from + 300 && vh_on == 1) { vh_on = 2; FILE *f = fopen(getenv("CON_VUHIST"), "w");
                for (int i = 0; i < 2048; i++) if (vh_cnt[i]) fprintf(f, "%04x %llu\n", i * 8, vh_cnt[i]); fclose(f); fprintf(stderr, "[vuhist] written\n"); } }
        uint32_t lo, hi;
        memcpy(&lo, v->code + pc, 4); memcpy(&hi, v->code + pc + 4, 4);
        int stall;
        {
            uint64_t c = v->cycle + 1, r = need(v, hi, lo);
            stall = r > c ? (int)(r - c) : 0;
            v->cycle = r > c ? r : c;
        }
        if (v->q_wait && v->cycle >= v->q_done) { v->q = v->q_pend; v->q_wait = 0; }
        if (v->p_wait && v->cycle >= v->p_done) { v->p = v->p_pend; v->p_wait = 0; }
        fq_apply(v, v->cycle);
        Up u;
        upper(v, hi, &u);
        uint32_t tgt = 0; int wv = -1, wi;
        int br = 0;
        uint16_t vi_before[16]; memcpy(vi_before, v->vi, sizeof vi_before);
        if (hi & 0x80000000u) v->i = u2f(lo);                                          /* I bit: lower word is the immediate */
        else {
            /* conditional branch right after a write to its VI source: it reads the value from before the
               earliest write to that register in the last 4 cycles (see PCSX2 analyzeBranchVI) */
            int op = lo >> 25, sub[2] = {-1, -1}; uint16_t save[2] = {0, 0};
            if (!(lo >> 31) && op >= 0x28 && op <= 0x2f && op != 0x2a && op != 0x2b && !stall && hn) {
                int srcs[2] = {(lo >> 11) & 15, (op == 0x28 || op == 0x29) ? (int)((lo >> 16) & 15) : 0};
                for (int s2 = 0; s2 < 2; s2++) {
                    int R = srcs[s2], j = -1, cyc = 0;
                    if (!R) continue;
                    for (int i = 0; i < 4 && cyc < 4 && i < hn; i++) {
                        if (hist[i].reg == R) { if (hist[i].rf) break; j = i; }
                        else if (i == 0) break;
                        cyc += hist[i].cyc;
                    }
                    if (j >= 0) { sub[s2] = R; save[s2] = v->vi[R]; v->vi[R] = hist[j].vi[R]; }
                }
            }
            br = lower(v, lo, pc, &tgt, &wv, &wi);
            for (int s2 = 1; s2 >= 0; s2--) if (sub[s2] >= 0) v->vi[sub[s2]] = save[s2];
        }
        {
            int rf, w = (hi & 0x80000000u) ? -1 : vi_written(lo, &rf);
            memmove(&hist[1], &hist[0], sizeof hist[0] * 3);
            hist[0].reg = w; hist[0].rf = w >= 0 ? rf : 0; hist[0].cyc = stall + 1; memcpy(hist[0].vi, vi_before, sizeof vi_before);
            if (hn < 4) hn++;
        }
        commit_upper(v, &u);
        if (wv > 0) for (int i = 0; i < 4; i++) if (DOF((lo >> 21) & 15, i)) v->vf_ready[wv][i] = v->cycle + FMAC_LAT;
        v->vf[0].f[0] = 0; v->vf[0].f[1] = 0; v->vf[0].f[2] = 0; v->vf[0].f[3] = 1; v->vi[0] = 0;
        v->instrs++;
        if (watch_q >= 0 && start_pc == 0x220 && pc == 0x1d90) { static int k; if (k++ < 6) fprintf(stderr, "[vu] at 1d90: vi1=%x vi7=%x\n", v->vi[1], v->vi[7]); }
        if (watch_q >= 0 && v->id == 1 && start_pc == 0x220 && memcmp(watch_old, v->mem + watch_q * 16, 16)) {
            static int k; if (k++ < 12) fprintf(stderr, "[vu] qword %x changed at pc %04x (program %04x, top %x)\n", watch_q, pc, start_pc, v->top);
            memcpy(watch_old, v->mem + watch_q * 16, 16);
        }
        if (stop_after) break;
        if (hi & 0x40000000u) stop_after = 1;                                          /* E bit: one more pair */
        if (have_branch) { pc = branch_to; have_branch = 0; }
        else pc += 8;
        if (br) { have_branch = 1; branch_to = tgt; }
    }
    if (v->instrs > 50000 && DBGENV("CON_VULOG")) {
        static int n;
        if (n++ < 30) fprintf(stderr, "[vu] VU%d program at %04x ran %llu instructions, ended at %04x; vi:", v->id, start_pc, v->instrs, pc);
        if (n == 1) { FILE *f = fopen("vu1_code.bin", "wb"); if (f) { fwrite(v->code, 1, v->code_mask + 1, f); fclose(f); }
                      f = fopen("vu1_data.bin", "wb"); if (f) { fwrite(v->mem, 1, v->mem_mask + 1, f); fclose(f); } }
        if (n <= 30) { for (int i = 1; i < 16; i++) fprintf(stderr, " %x", v->vi[i]); fprintf(stderr, " top %x itop %x\n", v->top, v->itop);
            fprintf(stderr, "     hot:");
            for (int k = 0; k < 8; k++) { int best = 0; for (int j = 1; j < 2048; j++) if (vuhist[j] > vuhist[best]) best = j;
                fprintf(stderr, " %04x:%u", best * 8, vuhist[best]); vuhist[best] = 0; }
            fprintf(stderr, "\n"); if (n <= 3) { extern void vif1_dump_recent(void); vif1_dump_recent();
                extern uint32_t dbg_last6e[8], dbg_last6e_qa; uint32_t *m = (uint32_t *)(v->mem + (v->top + 0x44) * 16);
                fprintf(stderr, "   mem[top+44] %08x %08x %08x %08x; last V4-8 unpack at %x raw %08x %08x\n", m[0], m[1], m[2], m[3], dbg_last6e_qa, dbg_last6e[0], dbg_last6e[1]); } }
    }
    if (vulog) memset(vuhist, 0, sizeof vuhist);
    vu_total_instrs += v->instrs; v->instrs = 0;
    v->pc = pc + 8;
    if (v->q_wait) { v->q = v->q_pend; v->q_wait = 0; }
    if (v->p_wait) { v->p = v->p_pend; v->p_wait = 0; }
    fq_apply(v, ~0ull);
    v->cycle += 8;
    v->running = 0;
    PROF_END(v->id ? PROF_VU1 : PROF_VU0, t0);
}

/* ---------- translated VU1 microprograms (tools/vu_translate.py -> out/vu1_gen.c) ----------
   A program is found by the hash of the whole 16 KB code memory plus its entry address. Programs with no
   translation run in the interpreter and are recorded in vu/ for the next translation run. */
#include "vu_gen.h"
#include "hle_mesh.h"
static uint32_t code_gen = 1, main_gen = 1, hashed_gen; static uint64_t code_hash;   /* main_gen: changes below VU1_MAIN_END only */
unsigned long vu1_uploads;
void vu1_code_dirty(void) { code_gen++; main_gen++; }
/* the game loads its overlays again and again (each strip of the automap, each floor or weapon trail), so what was found out about the main
   programs stays when only the part above them is written: hashing it took the DMA thread ~0.15 ms every time (23 Dec) */
void vu1_code_dirty_at(uint32_t at) { vu1_uploads++; code_gen++; if ((at & 0x3fff) < 0x3a60) main_gen++; }
static uint64_t vu1_code_hash(void) {
    if (hashed_gen != code_gen) {
        uint64_t h = 0xcbf29ce484222325ull; const uint32_t *w = (const uint32_t *)hw_vu1_code;
        for (int i = 0; i < 0x1000; i++) { h ^= w[i]; h *= 0x100000001b3ull; }
        code_hash = h; hashed_gen = code_gen;
    }
    return code_hash;
}
static uint32_t code_gen0 = 1, hashed_gen0; static uint64_t code_hash0;
void vu0_code_dirty(void) { code_gen0++; }
static uint64_t vu0_code_hash(void) {                /* VU0: the whole 4 KB code memory */
    if (hashed_gen0 != code_gen0) {
        uint64_t h = 0xcbf29ce484222325ull; const uint32_t *w = (const uint32_t *)hw_vu0_code;
        for (int i = 0; i < 0x400; i++) { h ^= w[i]; h *= 0x100000001b3ull; }
        code_hash0 = h; hashed_gen0 = code_gen0;
    }
    return code_hash0;
}
static VuFn vu0_lookup(uint64_t h, uint32_t pc) {
    for (int i = 0; i < vu0_nprogs; i++) if (vu0_progs[i].hash == h && vu0_progs[i].pc == pc) return vu0_progs[i].fn;
    return NULL;
}
/* The game loads its main VU1 programs once (0 .. 0x3a60) and swaps small overlays in above them (0x3cd0 / 0x3cf0 .. 0x3ff8).
   Main programs never reach the overlay (their translations are the same in every image), so they are found by a hash of
   the main part: matched by all 16 KB, an overlay not seen before sent every program to the interpreter (1 frame in 5 s) */
#define VU1_MAIN_END 0x3a60
#define VU1_MAIN_HASH 0x86e56dd17ba0c6c2ull
static int vu1_main_loaded(void) {
    static uint32_t gen; static int ok;
    if (gen != main_gen) {
        uint64_t h = 0xcbf29ce484222325ull; const uint32_t *w = (const uint32_t *)hw_vu1_code;
        for (int i = 0; i < VU1_MAIN_END / 4; i++) { h ^= w[i]; h *= 0x100000001b3ull; }
        ok = h == VU1_MAIN_HASH; gen = main_gen;
    }
    return ok;
}
/* The overlays, by the images they were translated from (the game's vu1swoosh, vu1map, vu1floor: tools/vu_translate.py). An overlay is
   found by a hash of its own part only: what a longer one left below a shorter one made the whole unknown (Vita log 22f: the floor's
   programs, and the swoosh's after them, went to the interpreter) */
static const struct { uint64_t img; uint32_t start, elf; uint64_t hash; } vu1_ovl[] = {
    { 0x768edc5a61221fd9ull, 0x3cf0, 0x334450, 0xc3698c02ae6a85e6ull }, { 0xca19e25b518d5afaull, 0x3cd0, 0x334120, 0x5321be700e6a2355ull }, { 0x3b36956f7ca2136bull, 0x3cd0, 0x333df0, 0x274f27312b458120ull } };
static uint64_t vu1_part_hash(uint32_t start) {
    uint64_t h = 0xcbf29ce484222325ull; const uint32_t *w = (const uint32_t *)hw_vu1_code;
    for (uint32_t i = start / 4; i < 0x1000; i++) { h ^= w[i]; h *= 0x100000001b3ull; }
    return h;
}
static VuFn vu1_lookup(uint32_t pc) {
    if (pc < VU1_MAIN_END && vu1_main_loaded())
        for (int i = 0; i < vu1_nprogs; i++) if (vu1_progs[i].pc == pc) return vu1_progs[i].fn;
    if (pc >= VU1_MAIN_END) for (int k = 0; k < 3; k++) if (pc >= vu1_ovl[k].start && vu1_part_hash(vu1_ovl[k].start) == vu1_ovl[k].hash)
        for (int i = 0; i < vu1_nprogs; i++) if (vu1_progs[i].hash == vu1_ovl[k].img && vu1_progs[i].pc == pc) return vu1_progs[i].fn;
    uint64_t h = vu1_code_hash();
    for (int i = 0; i < vu1_nprogs; i++) if (vu1_progs[i].hash == h && vu1_progs[i].pc == pc) return vu1_progs[i].fn;
    return NULL;
}
static void vu_record(int id, uint64_t h, uint32_t pc) {   /* VU1 into vu/, VU0 into vu0/ */
#ifdef __vita__
    (void)id; (void)h; (void)pc; return;         /* recording code images is a PC-side tool */
#endif
    static struct { uint64_t h; uint32_t pc; int id; } seen[1024]; static int n;
    for (int i = 0; i < n; i++) if (seen[i].h == h && seen[i].pc == pc && seen[i].id == id) return;
    if (n < 1024) { seen[n].h = h; seen[n].pc = pc; seen[n].id = id; n++; }
    const char *d = id ? "vu" : "vu0";
    static int dir[2]; if (!dir[id]) { dir[id] = 1; mkdir(d); }
    char path[64]; snprintf(path, sizeof path, "%s/img_%016llx.bin", d, (unsigned long long)h);
    FILE *f = fopen(path, "rb");
    if (f) fclose(f); else if ((f = fopen(path, "wb"))) { fwrite(id ? hw_vu1_code : hw_vu0_code, 1, id ? 0x4000 : 0x1000, f); fclose(f); }
    snprintf(path, sizeof path, "%s/entries.txt", d);
    if ((f = fopen(path, "a"))) { fprintf(f, "%016llx %04x\n", (unsigned long long)h, pc); fclose(f); }
}

/* CON_VUCHECK=1: run each translated VU1 program and the interpreter on the same input and compare (=2: VU0 programs instead: they run on
   the game thread, the VU1 ones on the DMA thread, and both kinds at once spoil each other's buffers) */
int vu_kick_capture, vu_nkicks; uint64_t vu_kicks[64];
static int vu_same(const VU *a, const VU *b) {
    return !memcmp(a->vf, b->vf, sizeof a->vf) && !memcmp(&a->acc, &b->acc, sizeof a->acc) && !memcmp(a->vi, b->vi, sizeof a->vi) &&
           f2u(a->q) == f2u(b->q) && f2u(a->p) == f2u(b->p) && f2u(a->i) == f2u(b->i) && a->r == b->r &&
           a->mac == b->mac && a->status == b->status && a->clip == b->clip && !((a->pc ^ b->pc) & 0x3fff);
}
static void vu1_check(VU *v, VuFn fn, uint32_t pc, uint64_t h) {
    static VU s0, s1; static uint8_t m0[0x4000], m1[0x4000]; static uint64_t k1[64]; int nk1;
    static unsigned long checks, bad;
    uint32_t msz = v->mem_mask + 1;
    s0 = *v; memcpy(m0, v->mem, msz);
    vu_kick_capture = 1; vu_nkicks = 0;
    fn(v);
    s1 = *v; memcpy(m1, v->mem, msz); nk1 = vu_nkicks; memcpy(k1, vu_kicks, sizeof k1);
    *v = s0; memcpy(v->mem, m0, msz); vu_nkicks = 0;
    vu_interp(v, pc);
    checks++; static uint32_t pn[0x800], pb[0x800]; uint32_t pk = (pc >> 3) & 0x7ff; pn[pk]++;
    s1.mac = v->mac; s1.status = v->status;   /* translated programs do not keep MAC / status at their end (VU_STORE_END) */
    int ok = vu_same(&s1, v) && !memcmp(m1, v->mem, msz) && nk1 == vu_nkicks && !memcmp(k1, vu_kicks, sizeof(uint64_t) * (nk1 < 64 ? nk1 : 64));
    if (!ok) pb[pk]++;
    if (!ok && bad++, !ok && pb[pk] <= (getenv("CON_VUCHECK_N") ? (uint32_t)atoi(getenv("CON_VUCHECK_N")) : 3)) {   /* the first ones of each program */
        fprintf(stderr, "[vucheck] MISMATCH VU%d program %016llx:%04x (top %x itop %x):", v->id, (unsigned long long)h, pc, s0.top, s0.itop);
        for (int r = 0; r < 32; r++) if (memcmp(&s1.vf[r], &v->vf[r], 16)) { fprintf(stderr, " vf%d", r);
            for (int c = 0; c < 4; c++) if (f2u(s1.vf[r].f[c]) != f2u(v->vf[r].f[c])) fprintf(stderr, ".%c(%08x/%08x was %08x)", "xyzw"[c], f2u(s1.vf[r].f[c]), f2u(v->vf[r].f[c]), f2u(s0.vf[r].f[c])); }
        for (int r = 0; r < 16; r++) if (s1.vi[r] != v->vi[r]) fprintf(stderr, " vi%d(%x/%x)", r, s1.vi[r], v->vi[r]);
        if (memcmp(&s1.acc, &v->acc, 16)) fprintf(stderr, " acc");
        if (f2u(s1.q) != f2u(v->q)) fprintf(stderr, " q"); if (f2u(s1.p) != f2u(v->p)) fprintf(stderr, " p");
        if (s1.mac != v->mac) fprintf(stderr, " mac"); if (s1.status != v->status) fprintf(stderr, " status(%x/%x)", s1.status, v->status);
        if (s1.clip != v->clip) fprintf(stderr, " clip"); if ((s1.pc ^ v->pc) & 0x3fff) fprintf(stderr, " pc(%x/%x)", s1.pc, v->pc);
        if (nk1 != vu_nkicks) fprintf(stderr, " kicks(%d/%d)", nk1, vu_nkicks);
        int nm = 0; for (int q = 0; q < (int)msz / 16; q++) if (memcmp(m1 + q * 16, v->mem + q * 16, 16)) { if (nm++ < 4) fprintf(stderr, " mem[%x]", q); }
        if (nm) fprintf(stderr, " (%d qwords)", nm);
        fprintf(stderr, "\n");
    }
    if ((checks & 0x3fff) == 0) { static char b[1500]; int n = snprintf(b, sizeof b, "[vucheck] %lu programs compared, %lu mismatches; by program (runs/mismatches):", checks, bad);
        for (int i = 0; i < 0x800 && n < 1400; i++) if (pn[i]) n += snprintf(b + n, sizeof b - n, " %04x: %u/%u", i * 8, pn[i], pb[i]); fprintf(stderr, "%s\n", b); }
    *v = s0; memcpy(v->mem, m0, msz);
    vu_kick_capture = 0;
}

int con_ab4(void);
/* the particles' packet (vu_native.c n00c0: only the drawn ones and the last) against the program's, in its VU memory */
static int pt_same(const uint8_t *mem, uint32_t at) {
    extern uint32_t pt_pkt[]; const uint32_t *a = (const uint32_t *)mem + 4 * at, *b = pt_pkt + 4; uint32_t n = 0; static const uint8_t cmp[20] = {1, 1, 1, 1, 1, 1, 0, 0, 1, 1, 0, 0, 1, 1, 0, 0, 1, 1, 1, 1};
    for (uint32_t i = 0; i < 30; i++) { const uint32_t *w = a + 4 + 20 * i; if ((w[19] >> 15 & 1) && i != 29) continue; for (int k = 0; k < 20; k++) if (cmp[k] && w[k] != b[k]) return 0; b += 20; n++; }
    return pt_pkt[0] == ((a[0] & ~0x7fffu) | n) && pt_pkt[1] == a[1] && pt_pkt[2] == a[2] && pt_pkt[3] == a[3];
}
static unsigned long pt_soft;
static int pt_regs(const VU *a, VU *b) {
    extern int pt_tail; if (pt_tail) return vu_same(a, b);
    for (int r = 0; r < 32; r++) if ((r < 19 || r == 24 || r == 25 || r == 26) && r != 17 && memcmp(&a->vf[r], &b->vf[r], 16)) return 0;
    for (int r = 0; r < 16; r++) if (r != 1 && a->vi[r] != b->vi[r]) return 0;
    pt_soft++; return a->pc == b->pc;
}
/* CON_VNCHECK=1: a hand-written program (vu_native.c) against the translated one, on the same state; the caller then runs the translated one */
static void vn_check(VU *v, VuFn fn, int (*nf)(VU *), uint32_t pc) {
    static VU s0, s1; static uint8_t m0[0x4000], m1[0x4000]; static uint64_t k1[64]; int nk1; static unsigned long ok[64], no[64], bad[64], t; uint32_t x = pc >> 4 & 63;
    s0 = *v; memcpy(m0, v->mem, 0x4000); vu_kick_capture = 1; vu_nkicks = 0;
    fn(v); s1 = *v; memcpy(m1, v->mem, 0x4000); nk1 = vu_nkicks; memcpy(k1, vu_kicks, sizeof k1);
    *v = s0; memcpy(v->mem, m0, 0x4000); vu_nkicks = 0;
    if (!nf(v)) { no[x]++; if (memcmp(v->vf, s0.vf, sizeof s0.vf) || memcmp(v->vi, s0.vi, sizeof s0.vi) || vu_nkicks) bad[x]++; }
    else if ((pc == 0xb8 || pc == 0xc0) && pt_regs(&s1, v) && !memcmp(m0, v->mem, 0x4000) && nk1 == 1 && vu_nkicks == 1 && pt_same(m1, s1.vi[7] & 0x3ff)) ok[x]++;
    else if (vu_same(&s1, v) && !memcmp(m1, v->mem, 0x4000) && nk1 == vu_nkicks && !memcmp(k1, vu_kicks, sizeof(uint64_t) * (nk1 < 64 ? nk1 : 64))) ok[x]++;
    else if (bad[x]++ < 4) { fprintf(stderr, "[vncheck] program %04x differs (top %x itop %x):", pc, s0.top, s0.itop);
        for (int r = 0; r < 32; r++) if (memcmp(&s1.vf[r], &v->vf[r], 16)) fprintf(stderr, " vf%d(%08x %08x %08x %08x/%08x %08x %08x %08x)", r, s1.vf[r].u[0], s1.vf[r].u[1], s1.vf[r].u[2], s1.vf[r].u[3], v->vf[r].u[0], v->vf[r].u[1], v->vf[r].u[2], v->vf[r].u[3]);
        for (int r = 0; r < 16; r++) if (s1.vi[r] != v->vi[r]) fprintf(stderr, " vi%d(%x/%x)", r, s1.vi[r], v->vi[r]);
        if (memcmp(&s1.acc, &v->acc, 16)) fprintf(stderr, " acc"); if (f2u(s1.q) != f2u(v->q)) fprintf(stderr, " q"); if (f2u(s1.i) != f2u(v->i)) fprintf(stderr, " i(%08x/%08x)", f2u(s1.i), f2u(v->i));
        if (s1.mac != v->mac || s1.status != v->status || s1.clip != v->clip) fprintf(stderr, " flags"); if (s1.pc != v->pc) fprintf(stderr, " pc(%x/%x)", s1.pc, v->pc); if (nk1 != vu_nkicks) fprintf(stderr, " kicks(%d/%d)", nk1, vu_nkicks);
        int nm = 0; for (int q = 0; q < 0x400; q++) if (memcmp(m1 + q * 16, v->mem + q * 16, 16)) { if (nm++ < 4) fprintf(stderr, " mem[%x]", q); } fprintf(stderr, " (%d qwords)\n", nm); }
    if (t % 100000 == 0 && pt_soft) fprintf(stderr, "[vncheck] particles: %lu of the same ones with junk after the list\n", pt_soft);
    if (++t % 100000 == 0) { fprintf(stderr, "[vncheck] program: same / not modelled / differ:"); for (int i = 0; i < 64; i++) if (ok[i] + no[i] + bad[i]) fprintf(stderr, " %04x: %lu / %lu / %lu;", i << 4, ok[i], no[i], bad[i]); fprintf(stderr, "\n"); }
    *v = s0; memcpy(v->mem, m0, 0x4000); vu_kick_capture = 0;
}
unsigned long long vu1_native_runs, vu1_interp_runs, vu1_bails;
extern uint32_t vu1_cur_prog;
void vu1_interp_from(VU *v, uint32_t pc) {
    vu1_bails++;
    {   /* log each distinct (program, bail pc) once: translated code handing over to the interpreter */
        static uint32_t seen[64]; static int n;
        uint32_t key = vu1_cur_prog << 16 | (pc & 0xffff); int i;
        for (i = 0; i < n && seen[i] != key; i++) {}
        if (i == n && n < 64) { seen[n++] = key; fprintf(stderr, "[vumiss] VU1 program %04x bails to the interpreter at %04x\n", vu1_cur_prog, pc & 0xffff); }
    }
    vu_interp(v, pc);
}
static uint64_t vp_ns[1024], vp_calls[1024];
uint64_t prof_clock(void);
static void vu_run_(VU *v, uint32_t pc);
void rv_vu(uint32_t pc); int vu1_main_ok(void) { return vu1_main_loaded(); }
void vu_run(VU *v, uint32_t pc) { if (v->id == 1) rv_vu(pc); EE_PH_IN(v->id ? 1 : 7, pc & 0xffff); vu_run_(v, pc); EE_PH_OUT(); }
/* CON_VUOVLTEST=1: every overlay put in place as the game does (from its executable, also one over another), its programs run
   translated and interpreted on random data */
static void vu1_ovl_test(VU *v0) {
    static uint8_t code[0x4000], mem[0x4000] __attribute__((aligned(16))); static VU v; extern uint8_t *ee_ram; uint32_t s = 12345; int none = 0, found = 0; unsigned long runs = 0; uint64_t tn = 0, ti = 0;
#define RN() ((s = s * 1103515245u + 12345u) >> 8)
    memcpy(code, hw_vu1_code, 0x4000);
    for (int it = 0; it < 6000; it++) {
        int k = (int)(RN() % 3); memcpy(hw_vu1_code + vu1_ovl[k].start, ee_ram + vu1_ovl[k].elf, 0x4000 - vu1_ovl[k].start); code_gen++;
        for (int i = 0; i < vu1_nprogs; i++) if (vu1_progs[i].hash == vu1_ovl[k].img && vu1_progs[i].pc >= VU1_MAIN_END) {
            uint32_t pc = vu1_progs[i].pc; if (vu1_lookup(pc) != vu1_progs[i].fn) { none++; continue; } if (k != 2) { found++; continue; }   /* (the others' loop counts come from data: random ones run for ever) */
            memset(&v, 0, sizeof v); v = *v0; v.mem = mem; v.code = hw_vu1_code;
            uint32_t *w = (uint32_t *)mem; float *f = (float *)mem;
            for (int q = 0; q < 0x1000; q++) { uint32_t r = RN(); if (r & 7) f[q] = ((int)(RN() % 20001) - 10000) * (r & 8 ? .37f : .0021f); else w[q] = RN() & 1023; if ((q & 3) == 2 && (r & 16)) w[q] = 900 + (r >> 8) % 60; }
            for (int r = 1; r < 32; r++) for (int c = 0; c < 4; c++) v.vf[r].f[c] = ((int)(RN() % 20001) - 10000) * .013f;
            for (int r = 1; r < 16; r++) v.vi[r] = (uint16_t)(RN() & 1023);
            v.itop = 1 + RN() % 12; v.top = (RN() & 1) * 512; runs++;
            vu1_check(&v, vu1_progs[i].fn, pc, vu1_ovl[k].img);
            uint64_t a = prof_clock(); vu_kick_capture = 1; vu_nkicks = 0; VU q = v; vu1_progs[i].fn(&q); uint64_t b = prof_clock(); q = v; vu_nkicks = 0; vu_interp(&q, pc); ti += prof_clock() - b; tn += b - a; vu_kick_capture = 0;
        }
    }
    memcpy(hw_vu1_code, code, 0x4000); code_gen++;
    fprintf(stderr, "[vuovl] %lu runs of the floor programs compared with the interpreter; the others found %d times; %d not found; %.1f us translated, %.1f us interpreted; mismatches are listed above ([vucheck])\n", runs, found, none, tn / 1e3 / runs, ti / 1e3 / runs);
#undef RN
}
/* the translated VU1 program at pc for the code in memory now (NULL: none): which program a cached mesh belongs to (gif.c) */
void *vu1_fn_cur(uint32_t pc) {
    static uint32_t cg = ~0u; static VuFn c1[0x800]; static uint8_t ok[0x800];
    if (cg != code_gen) { memset(ok, 0, sizeof ok); cg = code_gen; }
    uint32_t k = (pc >> 3) & 0x7ff;
    if (!ok[k]) { c1[k] = vu1_lookup(pc); ok[k] = 1; }
    return (void *)c1[k];
}
/* CON_VUNEWTEST=1: the main programs that no recorded run had started (0040 lights, 0130 weapon trails, 0150 halo, 01b0 / 01c0 water,
   01e0), translated and interpreted on random data */
static void vu1_new_test(VU *v0) {
    static const uint16_t P[] = {0x40, 0x130, 0x150, 0x1b0, 0x1c0, 0x1e0}; static uint8_t mem[0x4000] __attribute__((aligned(16))), keep[0x4000]; static VU v, q; uint32_t s = 4711; unsigned ran[6] = {0}, cut[6] = {0}; long len[6] = {0};
#define RN() ((s = s * 1103515245u + 12345u) >> 8)
    for (int it = 0; it < 12000; it++) {
        int k = it % 6; VuFn fn = vu1_lookup(P[k]); if (!fn) { cut[k]++; continue; }
        v = *v0; v.mem = mem; uint32_t *w = (uint32_t *)mem; float *f = (float *)mem; int big = it % 5 == 0;
        for (int i = 0; i < 0x1000; i++) { uint32_t r = RN(); f[i] = ((int)(RN() % 20001) - 10000) * (r & 8 ? .37f : .0021f) * (big && !(r & 0x70) ? 1e15f : 1.f); if ((r & 0x700) == 0) w[i] = RN() % 40; if ((r & 0x3800) == 0) f[i] = 0; }
        for (int i = 0; i < 0x400; i++) if (RN() & 1) w[4 * i] = RN() % 40;
        w[4 * 1018 + 2] = 1 + RN() % 30;
        for (int r = 1; r < 32; r++) for (int c = 0; c < 4; c++) v.vf[r].f[c] = ((int)(RN() % 20001) - 10000) * .013f;
        for (int r = 1; r < 16; r++) v.vi[r] = (uint16_t)(RN() % (r & 1 ? 40 : 1000));
        v.itop = RN() % 700; v.top = RN() % 700; w[4 * v.top] = 1 + RN() % 30;
        memcpy(keep, mem, sizeof keep); q = v; vu_kick_capture = 1; vu_nkicks = 0; vu_ilimit = 20000; vu_interp(&q, P[k]); long n = vu_ilast; vu_ilimit = 50000000; vu_kick_capture = 0; memcpy(mem, keep, sizeof keep);
        if (n >= 19990) { cut[k]++; continue; }                /* a random loop count that never ends */
        ran[k]++; len[k] += n; vu1_check(&v, fn, P[k], VU1_MAIN_HASH);
    }
    for (int k = 0; k < 6; k++) fprintf(stderr, "[vunew] program %04x: %u runs compared (%ld instructions each on average), %u left out\n", P[k], ran[k], ran[k] ? len[k] / ran[k] : 0, cut[k]);
    fprintf(stderr, "[vunew] differences are listed above ([vucheck])\n");
#undef RN
}
static void vu_run_(VU *v, uint32_t pc) {
    if (v->id != 1) {                                /* VU0 microprograms: translated ones from out/vu0_gen.c */
        static int mode0 = -1; if (mode0 < 0) mode0 = getenv("CON_VUINTERP") ? 2 : getenv("CON_VUCHECK") && atoi(getenv("CON_VUCHECK")) == 2 ? 1 : 0;
        static uint32_t cgen0; static VuFn cache0[0x200]; static uint8_t cached0[0x200];
        if (cgen0 != code_gen0) { memset(cached0, 0, sizeof cached0); cgen0 = code_gen0; }
        uint32_t k0 = (pc >> 3) & 0x1ff;
        if (!cached0[k0]) { uint64_t h0 = vu0_code_hash(); cache0[k0] = mode0 == 2 ? NULL : vu0_lookup(h0, pc); cached0[k0] = 1; if (!cache0[k0]) vu_record(0, h0, pc); }
        VuFn fn0 = cache0[k0];
        if (!fn0) { vu_interp(v, pc); return; }
        if (mode0 == 1) vu1_check(v, fn0, pc, vu0_code_hash());
        PROF_START(t1);
        fn0(v);
        PROF_END(PROF_VU0, t1);
        return;
    }
    vu1_cur_prog = pc;
    { static int ot; if (!ot) { ot = 1; if (getenv("CON_VUOVLTEST")) vu1_ovl_test(v); if (getenv("CON_VUNEWTEST") && vu1_main_loaded()) vu1_new_test(v); } }
    static int mode = -1; if (mode < 0) mode = getenv("CON_VUINTERP") ? 2 : getenv("CON_VUCHECK") && atoi(getenv("CON_VUCHECK")) == 1 ? 1 : 0;
    static uint32_t cgen, mgen; static VuFn cache[0x800]; static uint8_t cached[0x800]; static int (*nat[0x800])(VU *);   /* nat: hand-written versions (vu_native.c) */
    if (cgen != code_gen) { if (mgen != main_gen) memset(cached, 0, sizeof cached); else memset(cached + VU1_MAIN_END / 8, 0, sizeof cached - VU1_MAIN_END / 8); cgen = code_gen; mgen = main_gen; }
    uint32_t k = (pc >> 3) & 0x7ff;
    if (!cached[k]) { cache[k] = mode == 2 ? NULL : vu1_lookup(pc); cached[k] = 1;
        { extern int (*vu_native(uint32_t pc))(VU *); nat[k] = mode == 0 && cache[k] && pc < VU1_MAIN_END && vu1_main_loaded() && !getenv("CON_HLELIVE") && !getenv("CON_HLECHECK") ? vu_native(pc) : NULL; }
        if (pc == 0x3ce0 && cache[k] && mode == 0 && vu1_part_hash(0x3cd0) == vu1_ovl[1].hash) { extern int vu_map_cells(VU *); static int off = -1; if (off < 0) off = getenv("CON_NOMAPCELLS") != NULL; if (!off) nat[k] = vu_map_cells; }
        if (!cache[k]) { uint64_t h = vu1_code_hash(); vu_record(1, h, pc);
            static int nm; if (mode != 2 && nm++ < 64) fprintf(stderr, "[vumiss] VU1 program %04x not translated (code hash %016llx)\n", pc, (unsigned long long)h); } }
    VuFn fn = cache[k];
    if (!fn) { vu1_interp_runs++; vu_interp(v, pc); return; }
    if (mode == 1) vu1_check(v, fn, pc, vu1_code_hash());
    vu1_native_runs++;
    if (nat[k]) { static int nc = -1; if (nc < 0) nc = getenv("CON_VNCHECK") != NULL; if (__builtin_expect(nc, 0)) vn_check(v, fn, nat[k], pc); else if (con_ab4() != 0 && nat[k](v)) return; }   /* (CON_AB4 state 0: the translated programs) */
    {   /* CON_VUREC=file: VU1 state and data memory at CON_VUREC_N (default 600) entries of programs 0210 / 0220 / 0230
           from vblank CON_VUREC_AT, for the replay benchmark (CON_VUBENCH, runtime/vubench.c) */
        static int rec = -1; static FILE *rf; static unsigned rn, rmax; static unsigned long long rat;
        if (rec < 0) { rec = getenv("CON_VUREC") != NULL; rmax = getenv("CON_VUREC_N") ? atoi(getenv("CON_VUREC_N")) : 600;
                       rat = getenv("CON_VUREC_AT") ? strtoull(getenv("CON_VUREC_AT"), 0, 10) : 0; }
        extern unsigned long long hw_frames;
        if (rec == 1 && hw_frames >= rat && (pc == 0x210 || pc == 0x220 || pc == 0x230)) {
            if (!rf) { rf = fopen(getenv("CON_VUREC"), "wb"); uint32_t hd[2] = {0x56554231u, (uint32_t)sizeof(VU)};
                       fwrite(hd, 4, 2, rf); fwrite(v->code, 1, 0x4000, rf); }
            uint32_t p32 = pc; fwrite(&p32, 4, 1, rf); fwrite(v, sizeof(VU), 1, rf); fwrite(v->mem, 1, 0x4000, rf);
            if (++rn >= rmax) { fclose(rf); rec = 2; fprintf(stderr, "[vurec] %u programs written\n", rn); }
        }
    }
    {   /* CON_HLELIVE=1: are 0210's results (registers, memory) read later? From the program after a 0210 until the
           next 0210, each program is run twice: as is, and on a shadow register file where what 0210 changed is put
           back as it was before 0210 (registers listed in CON_HLELIVE_KEEP, e.g. "1,2,3,4", stay real: modelled);
           for the first one also 0210's output memory where nothing has changed it since. The memory each run writes
           and the packets it sends are compared; the shadow follows its own run. */
        static int hl = -1; static VuFn g0210; static VU b0, a0, sh; static uint8_t mb[0x4000], ma_[0x4000]; static int have, first;
        static unsigned long runs, diff, pdiff; static uint32_t keep; static uint8_t m1[0x4000], m0[0x4000], m2[0x4000]; static VU s1;
        if (hl < 0) { hl = getenv("CON_HLELIVE") != NULL;
            if (getenv("CON_HLELIVE_KEEP")) { char *e = getenv("CON_HLELIVE_KEEP"); while (*e) { keep |= 1u << strtol(e, &e, 10); if (*e) e++; } }
            uint32_t lpc = getenv("CON_HLELIVE_PC") ? (uint32_t)strtoul(getenv("CON_HLELIVE_PC"), 0, 16) : 0x210;   /* the program studied */
            for (int i = 0; i < vu1_nprogs; i++) if (vu1_progs[i].hash == 0x768edc5a61221fd9ull && vu1_progs[i].pc == lpc) g0210 = vu1_progs[i].fn; }
        if (hl) {
            if (fn == g0210) { b0 = *v; memcpy(mb, v->mem, 0x4000); fn(v); a0 = *v; memcpy(ma_, v->mem, 0x4000);
                sh = *v;
                for (int r = 1; r < 32; r++) if (!(keep >> r & 1)) sh.vf[r] = b0.vf[r];
                sh.acc = b0.acc; memcpy(sh.vi, b0.vi, sizeof sh.vi); sh.q = b0.q; sh.p = b0.p; sh.i = b0.i; sh.status = b0.status; sh.mac = b0.mac; sh.clip = b0.clip;
                have = 1; first = 1; return; }
            if (have) {
                uint8_t *rm = v->mem; memcpy(m0, rm, 0x4000);
                static uint64_t k1[64]; int nk1; VU real = *v;
                vu_kick_capture = 1; vu_nkicks = 0;
                fn(v); s1 = *v; memcpy(m1, rm, 0x4000); nk1 = vu_nkicks; memcpy(k1, vu_kicks, sizeof k1);
                memcpy(rm, m0, 0x4000);
                VU t = real;                                  /* the shadow: real except the registers it tracks */
                memcpy(t.vf, sh.vf, sizeof t.vf); t.acc = sh.acc; memcpy(t.vi, sh.vi, sizeof t.vi); t.q = sh.q; t.p = sh.p; t.i = sh.i;
                t.status = sh.status; t.mac = sh.mac; t.clip = sh.clip;
                if (first) for (int q = 0; q < 0x4000; q += 16) if (memcmp(ma_ + q, mb + q, 16) && !memcmp(rm + q, ma_ + q, 16)) memcpy(rm + q, mb + q, 16);
                first = 0;
                memcpy(m2, rm, 0x4000); vu_nkicks = 0;
                *v = t; fn(v); sh = *v;
                vu_kick_capture = 0;
                runs++;
                int dm = nk1 != vu_nkicks || memcmp(k1, vu_kicks, sizeof(uint64_t) * (nk1 < 64 ? nk1 : 64));
                for (int q = 0; q < 0x4000 && !dm; q += 16)
                    if ((memcmp(m1 + q, m0 + q, 16) || memcmp(rm + q, m2 + q, 16)) && memcmp(m1 + q, rm + q, 16)) dm = 2;
                if (dm == 1) pdiff++;
                if (dm) { if (diff++ < 20 || (dm == 1 && pdiff < 20)) {
                    fprintf(stderr, "[hlelive] program %04x: %s differ; shadow differs in", pc, dm == 1 ? "packets sent" : "memory writes");
                    for (int r = 1; r < 32; r++) if (memcmp(&real.vf[r], &t.vf[r], 16)) fprintf(stderr, " vf%d", r);
                    for (int r = 1; r < 16; r++) if (real.vi[r] != t.vi[r]) fprintf(stderr, " vi%d", r);
                    if (memcmp(&real.acc, &t.acc, 16)) fprintf(stderr, " acc"); if (real.q != t.q) fprintf(stderr, " q"); if (real.i != t.i) fprintf(stderr, " i");
                    fprintf(stderr, "\n"); } }
                *v = s1; memcpy(rm, m1, 0x4000);              /* continue with the true result */
                if (!memcmp(sh.vf, s1.vf, sizeof sh.vf) && !memcmp(sh.vi, s1.vi, sizeof sh.vi) && !memcmp(&sh.acc, &s1.acc, 16) && sh.q == s1.q && sh.i == s1.i) have = 0;
                if (!(runs & 0x3fff)) fprintf(stderr, "[hlelive] %lu programs after 0210, %lu with differences, %lu in packets sent\n", runs, diff, pdiff);
                return;
            }
        }
    }
    {   /* CON_HLECHECK=1: the C model of program 0210 (hle_mesh.c) against the translated program */
        static int hc = -1, h220 = 1; static VuFn f0210, f0220, f0230, f0240;
        if (hc < 0) { hc = getenv("CON_HLECHECK") != NULL; h220 = getenv("CON_NOHLE220") == NULL;
            for (int i = 0; i < vu1_nprogs; i++) if (vu1_progs[i].hash == 0x768edc5a61221fd9ull && vu1_progs[i].pc == 0x210) f0210 = vu1_progs[i].fn;
            for (int i = 0; i < vu1_nprogs; i++) if (vu1_progs[i].hash == 0x768edc5a61221fd9ull && vu1_progs[i].pc == 0x220) f0220 = vu1_progs[i].fn;
            for (int i = 0; i < vu1_nprogs; i++) if (vu1_progs[i].hash == 0x768edc5a61221fd9ull && vu1_progs[i].pc == 0x230) f0230 = vu1_progs[i].fn;
            if (!getenv("CON_NO240GPU")) for (int i = 0; i < vu1_nprogs; i++) if (vu1_progs[i].hash == 0x768edc5a61221fd9ull && vu1_progs[i].pc == 0x240) f0240 = vu1_progs[i].fn; }
        static int t220 = -1; if (t220 < 0) t220 = getenv("CON_HLE220_TOGGLE") != NULL;   /* the program every other 20 s */
        int (*hrun)(VU *) = fn == f0210 ? hle0210_run : (fn == f0220 && h220 && !(t220 && (k_now_ns() / 20000000000ull) % 2 == 0)) ? hle0220_run : NULL;
        static int hr = -1; if (hr < 0) hr = getenv("CON_NOHLE") == NULL;
        if (hc == 1 && hrun && hr) {           /* CON_HLECHECK=1 with stage A: both on copies, everything compared */
            static VU sa, sb; static uint8_t ma0[0x4000], mfa[0x4000], m00[0x4000]; static uint64_t ka[64]; static unsigned long calls, bad, fall;
            static uint8_t *real; real = v->mem;
            sa = *v; memcpy(m00, real, 0x4000);
            vu_kick_capture = 1; vu_nkicks = 0;
            fn(v); sb = *v; memcpy(ma0, real, 0x4000); int nka = vu_nkicks; memcpy(ka, vu_kicks, sizeof ka);
            *v = sa; memcpy(real, m00, 0x4000); vu_nkicks = 0;
            int ran = hrun(v);
            vu_kick_capture = 0;
            calls++;
            if (!ran) fall++;
            else {
                int d = memcmp(real, ma0, 0x4000) ? 1 : 0;
                for (int r = 1; r <= 4; r++) if (memcmp(&v->vf[r], &sb.vf[r], 16)) d |= 2 << r;
                if (fn == f0210) { static const int xr[4] = {17, 18, 21, 28}; for (int k = 0; k < 4; k++) if (memcmp(&v->vf[xr[k]], &sb.vf[xr[k]], 16)) d |= 128 << k; }
                if (nka != vu_nkicks || memcmp(ka, vu_kicks, sizeof(uint64_t) * (nka < 64 ? nka : 64))) d |= 64;
                if (d && bad++ < 20) {
                    fprintf(stderr, "[hlecheck] %04x differs:%s%s%s%s%s%s", pc, d & 1 ? " memory" : "", d & 4 ? " vf1" : "", d & 8 ? " vf2" : "", d & 16 ? " vf3" : "", d & 32 ? " vf4" : "", d & 64 ? " packet" : ""); for (int k = 0; k < 4; k++) if (d & (128 << k)) fprintf(stderr, " vf%d", (int[]){17, 18, 21, 28}[k]);
                    if (d & 1) { int k = 0; for (int q = 0; q < 0x400 && k < 4; q++) if (memcmp(real + q * 16, ma0 + q * 16, 16)) { const uint32_t *A = (const uint32_t *)(real + q * 16), *B = (const uint32_t *)(ma0 + q * 16);
                        fprintf(stderr, " [%x] %08x %08x %08x %08x / %08x %08x %08x %08x", q, A[0], A[1], A[2], A[3], B[0], B[1], B[2], B[3]); k++; } }
                    for (int r = 2; r <= 4; r++) if (d & (2 << r)) fprintf(stderr, " vf%d %08x %08x %08x %08x / %08x %08x %08x %08x", r, ((uint32_t *)&v->vf[r])[0], ((uint32_t *)&v->vf[r])[1], ((uint32_t *)&v->vf[r])[2], ((uint32_t *)&v->vf[r])[3],
                        ((uint32_t *)&sb.vf[r])[0], ((uint32_t *)&sb.vf[r])[1], ((uint32_t *)&sb.vf[r])[2], ((uint32_t *)&sb.vf[r])[3]);
                    fprintf(stderr, "\n"); }
            }
            *v = sb; memcpy(real, ma0, 0x4000);              /* continue with the program's result */
            if (!(calls & 0x3fff)) { extern unsigned long hle_nclip, hle_ncopy, hle220_n, hle220_clip, hle220_copy; fprintf(stderr, "[hlecheck] stage A: %lu calls, %lu run by the program, %lu differ (0210: clip pass %lu, copy list %lu; 0220: %lu calls, clip pass %lu, copy list %lu)\n", calls, fall, bad, hle_nclip, hle_ncopy, hle220_n, hle220_clip, hle220_copy); }
            return;
        }
        { static int c4 = -1; if (c4 < 0) c4 = getenv("CON_240CHECK") != NULL;
          if (c4 && fn == f0240) { static VU sv; static uint8_t m0[0x4000], m1[0x4000]; extern void rv_cpu(void); extern void hle0240_check(const VU *, const uint8_t *, const uint8_t *); rv_cpu();
              sv = *v; memcpy(m0, v->mem, 0x4000); vu_kick_capture = 1; vu_nkicks = 0; fn(v); vu_kick_capture = 0; memcpy(m1, v->mem, 0x4000); *v = sv; memcpy(v->mem, m0, 0x4000); hle0240_check(v, m0, m1); } }
        if (hr && (hrun || fn == f0230 || (fn == f0240 && fn))) { extern void *gm_known_next; extern uint32_t gm_known_pc; extern int hle_gpumesh_ex(VU *, uint32_t, void *);
            void *kn = gm_known_pc == pc ? gm_known_next : NULL; gm_known_next = NULL; extern int gm_rr_now; gm_rr_now = kn != NULL;
            if (hle_gpumesh_ex(v, pc, kn)) return; }
        if (v->id == 1 && (pc == 0x210 || pc == 0x220 || pc == 0x230 || pc == 0x240)) { extern void rv_cpu(void); rv_cpu(); }
        if (hc && fn == f0230) { static VU sv; static uint8_t m0[0x4000]; sv = *v; memcpy(m0, v->mem, 0x4000); fn(v); hle0230_check(&sv, m0, v->mem); return; }
        if (hr && hrun) {
            static int vq = -1; if (vq < 0) vq = getenv("CON_VUPROF") != NULL;
            if (vq) {                                 /* timed like the programs, under the program's name */
                static unsigned n; int pi = -1;
                for (int i = 0; i < vu1_nprogs; i++) if (vu1_progs[i].fn == fn) { pi = i; break; }
                vp_calls[pi]++;
                if (!(++n & 7)) { uint64_t a = prof_clock(); int ok = hrun(v); if (ok) { vp_ns[pi] += (prof_clock() - a) * 8; return; } }
                else if (hrun(v)) return;
                vp_calls[pi]--;
            } else if (hrun(v)) return;
        }
        if (hc && fn == f0210) {
            static VU sv; static uint8_t m0[0x4000];
            sv = *v; memcpy(m0, v->mem, 0x4000);
            fn(v);
            hle0210_check(&sv, m0, v->mem);
            return;
        }
    }
    static int vp = -1; if (vp < 0) vp = getenv("CON_VUPROF") != NULL;
    if (vp) {                                        /* CON_VUPROF: time per program, every 8th call */
        static unsigned n; int pi = -1;
        for (int i = 0; i < vu1_nprogs; i++) if (vu1_progs[i].fn == fn) { pi = i; break; }
        if (pi >= 0 && pi < 1024) { vp_calls[pi]++;
            if (!(++n & 7)) { uint64_t a = prof_clock(); fn(v); vp_ns[pi] += (prof_clock() - a) * 8; return; } }
    }
    PROF_START(t0);
    fn(v);
    PROF_END(PROF_VU1, t0);
}
void vu_prof_report(void) {                          /* CON_VUPROF: the costliest programs in the last 5 s */
    uint64_t tot = 0; for (int i = 0; i < 1024; i++) tot += vp_ns[i];
    if (!tot) return;
    fprintf(stderr, "  [vuprof] total %.2f s:", tot / 1e9);
    for (int k = 0; k < 8; k++) { int b = -1; for (int i = 0; i < vu1_nprogs && i < 1024; i++) if (vp_ns[i] && (b < 0 || vp_ns[i] > vp_ns[b])) b = i;
        if (b < 0) break;
        fprintf(stderr, " %04x/%04llx %.3f s %llu calls %.1f us;", vu1_progs[b].pc, (unsigned long long)(vu1_progs[b].hash & 0xffff), vp_ns[b] / 1e9,
                (unsigned long long)vp_calls[b], vp_ns[b] / 1e3 / (vp_calls[b] ? vp_calls[b] : 1));
        vp_ns[b] = 0; }
    fprintf(stderr, "\n");
    memset(vp_ns, 0, sizeof vp_ns); memset(vp_calls, 0, sizeof vp_calls);
}

void vu1_init(void) {
    vu1.id = 1; vu1.mem = hw_vu1_data; vu1.mem_mask = 0x3fff; vu1.code = hw_vu1_code; vu1.code_mask = 0x3fff;
    vu1.vf[0].f[3] = 1;
}

/* VU0 microprograms from the EE (VCALLMS / VCALLMSR / VIF0 MSCAL): run on the EE's COP2 registers. */
static VU vu0;
static void vu0_run_ee_(R5900 *c, uint32_t addr);
void vu0_run_ee(R5900 *c, uint32_t addr) {
    if (addr == 0x20) {                                 /* the bone program: hand-written, on the EE's registers (vu_native.c) */
        static uint32_t gen0 = ~0u; static int nat, on = -1, chk; if (on < 0) { on = getenv("CON_NOVN") == NULL && getenv("CON_VUINTERP") == NULL && getenv("CON_VUCHECK") == NULL; chk = getenv("CON_VNCHECK") != NULL; }
        if (gen0 != code_gen0) { gen0 = code_gen0; nat = on && vu0_code_hash() == 0xd4c5a60a5051a3cbull; }
        extern int vu0_native_bone(R5900 *c); extern int con_ab4(void);
        if (nat && !chk && con_ab4() != 0) { EE_PH_IN(7, 0x20); int k = vu0_native_bone(c); EE_PH_OUT(); if (k) return; }
        else if (nat && chk) { static R5900 s0, s1; static uint8_t m0[4096], m1[4096]; static unsigned long ok, no, bad;
            s0 = *c; memcpy(m0, c->vu0mem, 4096); vu0_run_ee_(c, addr); s1 = *c; memcpy(m1, c->vu0mem, 4096); *c = s0; memcpy(c->vu0mem, m0, 4096);
            if (!vu0_native_bone(c)) no++;
            else if (!memcmp(c->vf, s1.vf, sizeof s1.vf) && !memcmp(&c->vacc, &s1.vacc, 16) && !memcmp(c->vi, s1.vi, sizeof s1.vi) && c->vq == s1.vq && c->vI == s1.vI && c->vstatus == s1.vstatus && c->vmac == s1.vmac && c->vclip == s1.vclip && !memcmp(m1, c->vu0mem, 4096)) ok++;
            else if (bad++ < 6) { fprintf(stderr, "[vn0check] differs:"); for (int k = 0; k < 32; k++) if (memcmp(&s1.vf[k], &c->vf[k], 16)) fprintf(stderr, " vf%d(%08x %08x %08x %08x/%08x %08x %08x %08x)", k, s1.vf[k].u[0], s1.vf[k].u[1], s1.vf[k].u[2], s1.vf[k].u[3], c->vf[k].u[0], c->vf[k].u[1], c->vf[k].u[2], c->vf[k].u[3]);
                if (memcmp(&c->vacc, &s1.vacc, 16)) fprintf(stderr, " acc(%08x %08x %08x %08x/%08x %08x %08x %08x)", s1.vacc.u[0], s1.vacc.u[1], s1.vacc.u[2], s1.vacc.u[3], c->vacc.u[0], c->vacc.u[1], c->vacc.u[2], c->vacc.u[3]); if (memcmp(m1, c->vu0mem, 4096)) fprintf(stderr, " memory"); if (memcmp(c->vi, s1.vi, sizeof s1.vi)) fprintf(stderr, " vi"); fprintf(stderr, "\n"); }
            if ((ok + no + bad) % 50000 == 0) fprintf(stderr, "[vn0check] %lu same, %lu not modelled, %lu differ\n", ok, no, bad);
            *c = s1; memcpy(c->vu0mem, m1, 4096); return; }
    }
    vu0_run_ee_(c, addr);
}
static void vu0_run_ee_(R5900 *c, uint32_t addr) {
    VU *v = &vu0;
    v->id = 0; v->mem = c->vu0mem; v->mem_mask = 0xfff; v->code = hw_vu0_code; v->code_mask = 0xfff;
    memcpy(v->vf, c->vf, sizeof v->vf); v->acc = c->vacc;
    for (int i = 0; i < 16; i++) v->vi[i] = (uint16_t)c->vi[i];
    v->q = c->vq; v->i = c->vI; v->status = c->vstatus; v->mac = c->vmac; v->clip = c->vclip; v->r = c->vR;
    vu_run(v, addr);
    memcpy(c->vf, v->vf, sizeof v->vf); c->vacc = v->acc;
    for (int i = 0; i < 16; i++) c->vi[i] = v->vi[i];
    c->vq = v->q; c->vI = v->i; c->vstatus = v->status; c->vmac = v->mac; c->vclip = v->clip; c->vR = v->r;
}

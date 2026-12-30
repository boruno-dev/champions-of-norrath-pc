/* Native versions of the world's drawing (23 Dec): worldDrawWorld with everything it calls for each piece - the tree walk, the frustum
   tests, the DMA packet of a piece (matrix, lights, tags) and drawAddToList. In the Vita profile of 22 Dec these were ~25% of the game
   thread's own code, spread over ten functions. As in hle_game.c they do exactly what the generated code does to memory, v0 and the
   saved registers (float operations in the same order); what they cannot do goes to the generated code before anything is changed.
   CON_HLDCHECK=n: every nth call of each is run twice, generated and native, from the same state, and the whole RAM, the scratchpad and
   the registers a caller may read are compared ("[hldcheck]"). CON_NOHLD=1 (or letters, CON_NOHLD=bc: the second and the third of the list below): the generated code. */
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include "ee.h"
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
#include <arm_neon.h>
#define NEON 1
#endif

#define GP 0x4879f0u
#define R8(a) (*(const uint8_t *)(ram + (a)))
#define RS8(a) (*(const int8_t *)(ram + (a)))
#define R16(a) (*(const ee_u16a *)(ram + (a)))
#define RS16(a) ((int16_t)R16(a))
#define R32(a) (*(const ee_u32a *)(ram + (a)))
#define RF(a) (*(const ee_f32a *)(ram + (a)))
#define P16(p, o) (*(ee_u16a *)((p) + (o)))
#define P32(p, o) (*(ee_u32a *)((p) + (o)))
#define P64(p, o) (*(ee_u64a *)((p) + (o)))
#define PF(p, o) (*(ee_f32a *)((p) + (o)))
#define W8(a, v) do { uint32_t a_ = (a); EE_PGC(a_); ram[a_] = (uint8_t)(v); } while (0)
#define W32(a, v) do { uint32_t a_ = (a); EE_PGC(a_); *(ee_u32a *)(ram + a_) = (v); } while (0)
#define SX(v) ((uint64_t)(int64_t)(int32_t)(v))
#define GLISTP 0x4844c8u
static inline int okp(uint32_t a) { return a >= 0x8000u && a < EE_TOP - 0x100u && !(a & 3); }      /* an ordinary aligned address in main RAM */
#ifndef EE_PGC
#define EE_PGC(a) EE_PGWA(a)
#define EE_PGC2(a, n) do { EE_PGWA(a); EE_PGWA((a) + (n) - 8); } while (0)
#endif

/* ---- which are on, and the check ---- */
enum { F_WORLD, F_POLY, F_OBJ, F_AMB, F_RESET, F_LWORLD, F_MODCH, F_EVAL, F_COLL, F_HEIGHT, F_STAND, F_OBJS, F_MAT, F_MEM, F_N };
static const char *const fname[F_N] = {"worldDrawWorld", "drawWorldPolyset", "drawWorldObject", "lightSetupAmbientOnly", "lightResetOptionalParams", "lightSetupForWorld", "modelDrawCharacter", "evaluateAnimation", "makeCollisionList", "worldFindHeight", "worldFindStandHeight", "drawObjectsTask", "matMul", "memInit"};
static int8_t on_[F_N], ready; static int chk_n, chk_in, chk_gen;     /* chk_gen: the checked call's generated turn: all of it generated */
static unsigned calls[F_N], left_[F_N], same[F_N], diff[F_N];
int ee_vif_batch = 6;           /* reloadDMA (tools/hle_patch.py) */
static void setup(void) {
    const char *e = getenv("CON_NOHLD"); ready = 1; for (int i = 0; i < F_N; i++) on_[i] = 1;
    if (e && !strcmp(e, "1")) memset(on_, 0, sizeof on_);
    else if (e) for (const char *p = e; *p; p++) if (*p >= 'a' && *p < 'a' + F_N) on_[*p - 'a'] = 0;
    { const char *b = getenv("CON_VIFBATCH"); int n = b ? atoi(b) : 100; ee_vif_batch = n < 1 ? 1 : n > 126 ? 126 : n; }      /* (its list holds 127 and the end) */
    chk_n = getenv("CON_HLDCHECK") ? atoi(getenv("CON_HLDCHECK")) : 0;
}
static uint8_t *ca, *cb; static uint8_t cpg[EE_PAGES];
static int check(R5900 *c, int id, int (*nat)(R5900 *), void (*gen)(R5900 *)) {
    static uint8_t sa[0x4000], sb[0x4000]; static R5900 ra, rb; uint8_t *ram = c->ram; int bud = ee_poll_budget;
    if (!ca) {
#ifdef __vita__
        extern uint8_t *plat_ram(uint32_t); if (!(ca = plat_ram(EE_TOP))) ca = malloc(EE_TOP); if (!(cb = plat_ram(EE_TOP))) cb = malloc(EE_TOP);
#else
        ca = malloc(EE_TOP); cb = malloc(EE_TOP);
#endif
        if (!ca || !cb) { fprintf(stderr, "[hldcheck] no memory\n"); chk_n = 0; return nat(c); }
    }
    chk_in = 1; ee_poll_budget = 1 << 30;                          /* no interrupts in between: they would come twice */
    memcpy(ca, ram, EE_TOP); memcpy(sa, c->spr, 0x4000); ra = *c;
    chk_gen = 1; gen(c); chk_gen = 0; rb = *c; memcpy(sb, c->spr, 0x4000);
    for (uint32_t p = 0; p < EE_TOP >> 12; p++) if ((cpg[p] = memcmp(ca + p * 4096, ram + p * 4096, 4096) != 0)) { memcpy(cb + p * 4096, ram + p * 4096, 4096); memcpy(ram + p * 4096, ca + p * 4096, 4096); }
    *c = ra; memcpy(c->spr, sa, 0x4000);
    ee_poll_budget = 1 << 30; int r = nat(c); int bad = 0;
    if (r) {
        uint32_t sp = (uint32_t)ra.r[29];
        for (uint32_t p = 0; p < EE_TOP >> 12; p++) { const uint8_t *w = cpg[p] ? cb + p * 4096 : ca + p * 4096;
            if (memcmp(w, ram + p * 4096, 4096)) for (uint32_t o = 0; o < 4096; o += 4) if (memcmp(w + o, ram + p * 4096 + o, 4)) {
                uint32_t a = p * 4096 + o; if (a < sp && a >= sp - 0x2000) continue;        /* the called functions' stack: dead */
                if (bad++ < 6 && diff[id] < 4) { uint32_t x, y, z; memcpy(&x, w + o, 4); memcpy(&y, ram + a, 4); memcpy(&z, ca + a, 4); fprintf(stderr, "[hldcheck] %s: %08x generated %08x native %08x (before %08x)\n", fname[id], a, x, y, z); } } }
        if (memcmp(sb, c->spr, 0x4000)) { bad++; fprintf(stderr, "[hldcheck] %s: scratchpad\n", fname[id]); }
        for (int i = 16; i < 31; i++) if (i != 24 && i != 25 && i != 26 && i != 27 && (uint32_t)c->r[i] != (uint32_t)rb.r[i]) { bad++; if (diff[id] < 4) fprintf(stderr, "[hldcheck] %s: r%d %08x %08x\n", fname[id], i, (unsigned)rb.r[i], (unsigned)c->r[i]); }
        if (id == F_LWORLD && c->r[2] != rb.r[2]) { bad++; fprintf(stderr, "[hldcheck] %s: v0 %llx %llx\n", fname[id], (unsigned long long)rb.r[2], (unsigned long long)c->r[2]); }
        if ((id == F_HEIGHT || id == F_STAND) && memcmp(&c->fpr[0], &rb.fpr[0], 4)) { bad++; fprintf(stderr, "[hldcheck] %s: f0 %f %f\n", fname[id], rb.fpr[0].f, c->fpr[0].f); }
        for (int i = 20; i < 32; i++) if (memcmp(&c->fpr[i], &rb.fpr[i], 4)) { bad++; if (diff[id] < 4) fprintf(stderr, "[hldcheck] %s: f%d\n", fname[id], i); }
        if (bad) diff[id]++; else same[id]++;
    }
    /* go on from the generated code's result */
    for (uint32_t p = 0; p < EE_TOP >> 12; p++) if (memcmp(cpg[p] ? cb + p * 4096 : ca + p * 4096, ram + p * 4096, 4096)) memcpy(ram + p * 4096, cpg[p] ? cb + p * 4096 : ca + p * 4096, 4096);
    memcpy(c->spr, sb, 0x4000); *c = rb; chk_in = 0; ee_poll_budget = bud;
    static unsigned t; if (++t % 200 == 0) { fprintf(stderr, "[hldcheck]"); for (int i = 0; i < F_N; i++) fprintf(stderr, " %s %u same %u differ (%u calls, %u left);", fname[i], same[i], diff[i], calls[i], left_[i]); fprintf(stderr, "\n"); }
    return 1;
}
#define HOOK(id, name, gen, nat) void gen(R5900 *c); int name(R5900 *c) { \
    if (__builtin_expect(!ready, 0)) setup(); if (!on_[id] || chk_gen) return 0; \
    if (__builtin_expect(chk_n != 0, 0)) { calls[id]++; if (!chk_in && calls[id] % (unsigned)chk_n == 0) return check(c, id, nat, gen); if (!nat(c)) { left_[id]++; return 0; } return 1; } \
    return nat(c); }

/* ---- lights ---- */
#define AMB 0x486850u          /* charAmbient, charDirect (+8), charDirect2 (+16), charScale R G B (+24): four halfwords each */
static uint8_t *l_ambient(const uint8_t *ram, uint8_t *p, uint32_t col) {       /* lightSetupAmbientOnly, lightSetupNonDirectionalDirectional: 0x68 bytes */
    P32(p, 0) = 0x6c03c000; memset(p + 4, 0, 0x30); P32(p, 0x34) = 0x14000010; P32(p, 0x38) = 0x6d058000; memset(p + 0x3c, 0, 0x20);
    memcpy(p + 0x5c, ram + col, 8); P32(p, 0x64) = 0x14000024; return p + 0x68;
}
static uint8_t *l_ambient_world(const uint8_t *ram, uint8_t *p, int v) {        /* lightSetupAmbientWorld: 0x90 bytes */
    P32(p, 0) = 0x6d048000; uint16_t h = (uint16_t)v; P16(p, 4) = h; P16(p, 6) = h; P16(p, 8) = h; P16(p, 10) = 0; memset(p + 12, 0, 24);
    P32(p, 0x24) = 0x1400000e; P32(p, 0x28) = 0x6c06c000; for (int i = 0; i < 4; i++) P32(p, 0x2c + 4 * i) = 0x3f800000; memset(p + 0x3c, 0, 0x50);
    P32(p, 0x6c) = R32(0x47fcc0); P32(p, 0x7c) = 0xbf800000; P32(p, 0x8c) = 0x14000004; return p + 0x90;
}
static void l_reset(uint8_t *ram) {                                             /* lightResetOptionalParams */
    const uint32_t S = 0x4f4060; float k = RF(0x47fcb8);
    EE_PGC(AMB); EE_PGC(0x4f40d0); EE_PGC(GP - 16200);
    uint16_t *o = (uint16_t *)(void *)(ram + AMB);
    int x = ee_cvtw((float)(int)R8(S + 0x30) * k), y = ee_cvtw((float)(int)R8(S + 0x31) * k), z = ee_cvtw((float)(int)R8(S + 0x32) * k);
    for (int i = 0; i < 4; i++) { P16((uint8_t *)o, 2 * i) = R8(S + 0x28 + i); P16((uint8_t *)o, 8 + 2 * i) = R8(S + 0x24 + i); }
    P16((uint8_t *)o, 16) = (uint16_t)x; P16((uint8_t *)o, 18) = (uint16_t)y; P16((uint8_t *)o, 20) = (uint16_t)z; P16((uint8_t *)o, 22) = R8(S + 0x27);
    P32((uint8_t *)o, 24) = 0x3f800000; P32((uint8_t *)o, 28) = 0x3f800000; P32((uint8_t *)o, 32) = 0x3f800000;
    int32_t m = (int32_t)R32(GP - 16196); if (m >= 10) P32(ram, GP - 16196) = (uint32_t)(m - 10);
    memcpy(ram + 0x4f40e0, ram + S + 0x18, 12); memcpy(ram + 0x4f40d0, ram + S + 0xc, 12);
    P32(ram, GP - 16192) = 0; P32(ram, GP - 16200) = 0;
}
/* findLightsInBox_forWorld: up to max - 1 lights whose range2 box meets the box (x0 y0 z0 x1 y1 z1); -1 = an odd pointer */
static int lights_in(const uint8_t *ram, const float *b, uint32_t *out, int max) {
    int y0 = (int32_t)((uint32_t)ee_cvtw(b[1]) + 0x2bd4) >> 8, y1 = (int32_t)((uint32_t)ee_cvtw(b[4]) + 0x2e2c) >> 8;
    int x0 = (int32_t)((uint32_t)ee_cvtw(b[0]) + 0x2bd4) >> 8, x1 = (int32_t)((uint32_t)ee_cvtw(b[3]) + 0x2e2c) >> 8, n = 0;
    if (y0 < 0) y0 = 0; if (y1 > 0x59) y1 = 0x59; if (x0 < 0) x0 = 0; if (x1 > 0x59) x1 = 0x59;
    int32_t mode = (int32_t)R32(GP - 16196);
    for (int y = y0; y <= y1; y++) { const ee_u32a *g = (const ee_u32a *)(ram + 0x4f40f0u + (uint32_t)(y * 90 + x0) * 4);
        for (int x = x0; x <= x1; x++) for (uint32_t l = *g++; l;) {
            if (!okp(l)) return -1;
            const uint8_t *q = ram + l; uint32_t nx = P32(q, 0); float r = PF(q, 36);
            if (r != 0.0f) { float px = PF(q, 48), py = PF(q, 52), pz = PF(q, 56);
                if (!(px + r < b[0]) && !(b[3] < px - r) && !(py + r < b[1]) && !(b[4] < py - r) && !(pz + r < b[2]) && !(b[5] < pz - r)
                    && n < max - 1 && (int32_t)(int8_t)q[8] == mode) out[n++] = l; }
            l = nx; } }
    out[n] = 0; return n;
}
/* lightSetupForWorld: the four nearest lights into the piece's packet (0x90 bytes); returns its value (0: no light), -1 = not done */
static int l_world(const uint8_t *ram, uint8_t *p, uint32_t ph) {
    uint32_t li[33], k[4] = {0x1000001f, 0x1000001f, 0x1000001f, 0x1000001f}, best[4]; const uint8_t *h = ram + ph; float b[6]; memcpy(b, h + 8, 24);
    int n = lights_in(ram, b, li, 32); if (n < 0) return -1;
    if (n) {
        float cx = (b[0] + b[3]) * 0.5f, cy = (b[1] + b[4]) * 0.5f, cz = (b[2] + b[5]) * 0.5f;
        for (int i = 0; i < n; i++) {
            const uint8_t *q = ram + li[i]; float dx = cx - PF(q, 48), dy = cy - PF(q, 52), dz = cz - PF(q, 56);
            dx = dx * dx; dy = dy * dy; dz = dz * dz; dx = dx + dy; dx = dx + dz;
            int32_t v = (int32_t)((uint32_t)ee_cvtw(dx) << 7 | (uint32_t)i);
            for (int j = 0; j < 4; j++) if (!((int32_t)k[j] < v)) { int32_t t = (int32_t)k[j]; k[j] = (uint32_t)v; v = t; }
        }
        li[31] = 0;
    } else memset(li, 0, sizeof li);
    for (int j = 0; j < 4; j++) best[j] = (k[j] & 31) < 31u && (int)(k[j] & 31) < n ? li[k[j] & 31] : (k[j] & 31) == 31 ? 0 : 0xffffffffu;
    for (int j = 0; j < 4; j++) if (best[j] == 0xffffffffu) return -1;
    P32(p, 0) = 0x6d048000; P32(p, 0x24) = 0x1400000e; P32(p, 0x28) = 0x6c06c000; P32(p, 0x8c) = 0x14000004;
    int lo = 0, hi = 3; uint32_t fl = P32(h, 36), o52 = P32(h, 52); float s = 0, t = 0;
    if (!(fl & 1)) { float m = RF(0x47fcc4); s = (float)(int)(int16_t)P16(h, 54) * m; t = (float)(int)(int16_t)P16(h, 56) * m; }
    for (int j = 0; j < 4 && best[j]; j++) {
        const uint8_t *q = ram + best[j]; float w = PF(q, 44); int i = 1.0f <= w ? hi-- : lo++;
        memcpy(p + 4 + 8 * i, q + 18, 8); uint8_t *o = p + 0x2c + 4 * i; PF(o, 0) = w; float px = PF(q, 48), py = PF(q, 52);
        if (fl & 1) { uint32_t a = o52 >> 18 & 1; float u = (a ? py : px) * 0.25f, v = (a ? px : py) * 0.25f; PF(o, 16) = o52 & 0x10000 ? -u : u; PF(o, 32) = o52 & 0x20000 ? -v : v; }
        else { float a = s * px, d = t * py, nt = -t; a = a + d; PF(o, 16) = a * 0.25f; float e = nt * px, f = s * py; e = e + f; PF(o, 32) = e * 0.25f; }
        PF(o, 48) = PF(q, 56) * 0.25f; float r = PF(q, 36); r = r * r; PF(o, 64) = r * 0.0625f; PF(o, 80) = -PF(q, 40) * 16.0f;
    }
    for (int i = lo; i <= hi; i++) { memset(p + 4 + 8 * i, 0, 8); uint8_t *o = p + 0x2c + 4 * i; P32(o, 0) = 0x3f800000; for (int j = 16; j <= 80; j += 16) P32(o, j) = 0; }
    return lo != 0 || hi != 3;
}
static int n_amb(R5900 *c) {
    uint8_t *ram = c->ram; uint32_t pk = (uint32_t)c->r[4]; if (!okp(pk)) return 0;
    uint32_t g = R32(pk), a = g & 0x0fffffff; if (g >> 28 && g >> 28 != 2 && g >> 28 != 3) return 0; if (!okp(a)) return 0;
    EE_PGC2(a, 0x68); l_ambient(ram, ram + a, AMB); W32(pk, g + 0x68); return 1;
}
static int n_lworld(R5900 *c) {
    uint8_t *ram = c->ram; uint32_t pk = (uint32_t)c->r[4], ph = (uint32_t)c->r[5]; if (!okp(pk) || !okp(ph)) return 0;
    uint32_t g = R32(pk), a = g & 0x0fffffff; if (g >> 28 && g >> 28 != 2 && g >> 28 != 3) return 0; if (!okp(a)) return 0;
    EE_PGC2(a, 0x90); int r = l_world(ram, ram + a, ph); if (r < 0) return 0; W32(pk, g + 0x90); c->r[2] = (uint64_t)r; return 1;
}
static int n_reset(R5900 *c) { l_reset(c->ram); return 1; }
HOOK(F_AMB, hle_lightSetupAmbientOnly, f_0013de48_gen, n_amb)
HOOK(F_LWORLD, hle_lightSetupForWorld, f_0013e230_gen, n_lworld)
HOOK(F_RESET, hle_lightResetOptionalParams, f_0013cb88_gen, n_reset)

/* ---- packets ---- */
/* the first two rows of a piece's matrix: M's x and y axes turned (quarter turns and mirrors by flags, or by a sine and cosine) */
static void rot_rows(uint8_t *o, const float *M, const uint8_t *h, uint32_t fl, float k) {
#ifdef NEON
    float32x4_t x = vld1q_f32(M), y = vld1q_f32(M + 4), a, b;
    if (fl & 1) { uint32_t v = P32(h, 52); a = v & 0x40000 ? y : x; b = v & 0x40000 ? x : y; if (v & 0x10000) a = vnegq_f32(a); if (v & 0x20000) b = vnegq_f32(b); }
    else {
        float s = (float)(int)(int16_t)P16(h, 54) * k, t = (float)(int)(int16_t)P16(h, 56) * k;
        a = vaddq_f32(vmulq_n_f32(x, s), vmulq_n_f32(y, t));
        b = fl & 0x40 ? vsubq_f32(vmulq_n_f32(x, t), vmulq_n_f32(y, s)) : vaddq_f32(vmulq_n_f32(x, -t), vmulq_n_f32(y, s));
    }
    vst1q_u32((uint32_t *)(void *)o, vreinterpretq_u32_f32(a)); vst1q_u32((uint32_t *)(void *)(o + 16), vreinterpretq_u32_f32(b));
#else
    float a[4], b[4];
    if (fl & 1) { uint32_t v = P32(h, 52); int i = v >> 18 & 1; for (int j = 0; j < 4; j++) { a[j] = v & 0x10000 ? -M[4 * i + j] : M[4 * i + j]; b[j] = v & 0x20000 ? -M[4 * (i ^ 1) + j] : M[4 * (i ^ 1) + j]; } }
    else {
        float s = (float)(int)(int16_t)P16(h, 54) * k, t = (float)(int)(int16_t)P16(h, 56) * k;
        for (int j = 0; j < 4; j++) { a[j] = ee_fclamp(ee_fclamp(s * M[j]) + ee_fclamp(t * M[4 + j])); b[j] = fl & 0x40 ? ee_fclamp(ee_fclamp(t * M[j]) - ee_fclamp(s * M[4 + j])) : ee_fclamp(ee_fclamp(-t * M[j]) + ee_fclamp(s * M[4 + j])); }
    }
    memcpy(o, a, 16); memcpy(o + 16, b, 16);
#endif
}
/* drawAddToList(packet, bucket, texture, no record, 0) */
extern int ws_flat_now(void);
static void add_list(R5900 *c, uint32_t g, uint32_t bucket, uint32_t tex) {
    uint8_t *ram = c->ram;
    if (ws_flat_now()) { void f_0015eb80(R5900 *); c->r[4] = SX(g); c->r[5] = bucket; c->r[6] = SX(tex); c->r[7] = 0; c->r[8] = 0; f_0015eb80(c); return; }
    int32_t n = (int32_t)R32(0x4868e4); if (n >= 0x800) return;
    uint32_t rb = R32(GP - 15100), t = 0x604200u + ((rb << 11) + (uint32_t)n) * 16, in = 0;
    W32(0x4868e4, (uint32_t)n + 1);
    if (tex && (int32_t)R16(tex + 4) >= (int32_t)R32(GP - 14656)) tex = 0;
    EE_PGC(t); uint8_t *q = ram + t; P32(q, 4) = 0; P32(q, 8) = tex; P32(q, 0) = g & 0x0fffffff;
    if (tex) {
        uint32_t fr = R32(GP - 13640); uint8_t *x = ram + tex; EE_PGC2(tex + 28, 36);
        if (P32(x, 28) == fr) in = P32(x, 32 + 4 * bucket); else { memset(x + 32, 0, 32); P32(x, 28) = fr; }
        P32(x, 32 + 4 * bucket) = t;
    }
    if (in) {
        while (R32(in + 4) & 2) in = R32(in + 12);
        P32(q, 12) = R32(in + 12); W32(in + 12, t);
    } else { uint32_t hd = R32(0x614200u + ((rb << 3) + bucket) * 4); P32(q, 12) = R32(hd + 12); W32(hd + 12, t); }
}
static uint32_t end_tag(uint8_t *ram, uint32_t last, uint32_t cur) {            /* closes the chain: the last tag becomes its end, or an own one is added */
    uint8_t *l = ram + (last & 0x0fffffff), *q = ram + (cur & 0x0fffffff); uint64_t v = P64(l, 0);
    if ((v >> 28 & 7) == 1) { P64(l, 0) = (v & 0xffffffff8fffffffull) | 0x60000000u; return cur; }
    P64(q, 0) = 0x60000000u; P64(q, 8) = 0; return cur + 16;
}
#define PKT_MAX 0x400          /* more than any of these packets */
static int pkt_ok(const uint8_t *ram, uint32_t *a) { uint32_t g = R32(GLISTP), s = g >> 28; *a = g & 0x0fffffff; return (s == 0 || s == 2 || s == 3) && !(g & 15) && *a >= 0x8000 && *a < 0x01ff0000u; }

/* drawWorldPolyset: a piece of the world's static geometry. 1 = done, 0 = the generated code has to do it (nothing changed) */
static int d_object(R5900 *c, uint32_t w, uint32_t ph, uint32_t clip);
void f_00179248(R5900 *c);
static unsigned ah_miss;                                                        /* pieces of the world left out of this frame, their texture not being unpacked yet */
static int d_polyset(R5900 *c, uint32_t w, uint32_t ph, uint32_t clip) {
    uint8_t *ram = c->ram; uint8_t *h = ram + ph; uint32_t fl = P32(h, 36), a;
    if (fl & 0xc880) {
        if ((fl & 0x880) != 0x800) return 0;
        if (on_[F_OBJ] && d_object(c, w, ph, clip)) return 1;
        c->r[4] = SX(w); c->r[5] = SX(ph); c->r[6] = clip; f_00179248(c); return 1;
    }
    if (RS8(GP - 14670)) return 1;                                              /* textureUncompBufferLocked */
    int tp = RS16(ph + 52); if (!tp) return 1;
    int pg = RS8(0x34c030 + tp);
    if (pg == -1) { W8(GP - 14531, 0); return 1; }                              /* its texture page is not in: worldLastDrawSucceded = 0 */
    uint32_t tx = R32(0x355c70 + pg * 4) + P32(h, 32); if (!okp(tx)) return 0;
    if (!R32(tx + 20)) { if (R16(tx + 8) & 0x100) ah_miss++; return 0; }         /* not unpacked: the generated code asks for it (and leaves the piece out) */
    if (!pkt_ok(ram, &a)) return 0;
    uint32_t g = R32(GLISTP), lf = R32(GP - 13616); uint8_t *q = ram + a, *t = q + 16, *e;
    int lw = 1; uint8_t light[0x90];
    if (!(fl & 0x2300)) { lw = l_world(ram, light, ph); if (lw < 0) return 0; }
    EE_PGC2(a, PKT_MAX);
    P32(q, 8) = 0x11000000; P32(q, 12) = 0x50000000u | (fl & 0x10 ? 6 : 5);
    P64(t, 8) = 0xe; P64(t, 0x10) = 0; P64(t, 0x18) = 0x3f; P64(t, 0x20) = 0; P64(t, 0x28) = 6;
    if (fl & 0x10) { P64(t, 0x30) = 0x2a; P64(t, 0x38) = 0x43; P64(t, 0x40) = 9; P64(t, 0x48) = 0x42; e = t + 0x50; }
    else { P64(t, 0x30) = fl & 0x10000 ? 0x48 : fl & 0x600 ? 1 : 2; P64(t, 0x38) = 0x42; e = t + 0x40; }
    P64(e, 0) = fl & 0x400 ? 0x582f5 : 0x587f4; P64(e, 8) = 0x47; e += 16;
    P64(t, 0) = 0x1000000000008000ull | (uint64_t)(((e - t) >> 3) - 2) >> 1;
    P32(e, 0) = clip | 0x4000000; P32(e, 4) = ((fl >> 3 & 2) + 4) << 16 | 0x6c00c000;
    const uint8_t *M = ram + 0x37ef70; rot_rows(e + 8, (const float *)(const void *)M, h, fl, RF(0x48005c)); memcpy(e + 0x28, M + 32, 32); e += 0x48;
    if (fl & 0x10) {
        const uint8_t *m = ram + 0x37ef00; float x0, y0, x1, y1;
        if (fl & 1) { uint32_t v = P32(h, 52); int i = v >> 18 & 1, j = i ^ 1; x0 = PF(m, 12 * i); y0 = PF(m, 12 * i + 4); x1 = PF(m, 12 * j); y1 = PF(m, 12 * j + 4);
            if (v & 0x10000) { x0 = -x0; y0 = -y0; } if (v & 0x20000) { x1 = -x1; y1 = -y1; } }
        else { x0 = PF(m, 0); y0 = PF(m, 4); x1 = PF(m, 12); y1 = PF(m, 16); }
        PF(e, 0) = x0 * 6.0f; PF(e, 4) = y0 * 6.0f; PF(e, 8) = x1 * 6.0f; PF(e, 12) = y1 * 6.0f; PF(e, 16) = PF(m, 24) * 6.0f; PF(e, 20) = PF(m, 28) * 6.0f;
        PF(e, 24) = lf & 4 ? (float)(int)(R32(GP - 13644) & 0x3ff) * 0.25f + 192.0f : 192.0f; PF(e, 28) = 192.0f; e += 32;
    }
    P32(e, 0) = 0x14000016; e += 4;
    if (fl & 0x100) { EE_PGC(ph + 36); P32(h, 36) = fl & ~0x100u; e = l_ambient_world(ram, e, -0xe6); }
    else if (fl & 0x2000) e = l_ambient_world(ram, e, 0xe6);
    else if (fl & 0x200) e = l_ambient_world(ram, e, 0);
    else { memcpy(e, light, 0x90); e += 0x90; }
    P32(e, 0) = lw ? 0x4000000 : 0x4000001; P32(e, 4) = 0x14000034; P32(e, 8) = 0x30000000; memcpy(e + 12, h + 40, 12); P32(e, 24) = 0; e += 28;
    while ((uintptr_t)(e - q) & 15) *e++ = 0;
    uint64_t ref = (uint64_t)P32(h, 0) << 32 | SX(P32(h, 4)) | 0x30000000u;
    P64(q, 0) = (uint64_t)(((e - q) >> 3) - 2) >> 1 | 0x10000000u; P64(e, 0) = ref; P64(e, 8) = 0;
    uint32_t last = g + (uint32_t)(e - q), cur = last + 16;
    if (lf & 1) { P64(e, 16) = 0x10000000; P64(e, 24) = 0x1400003c; P64(e, 32) = ref; P64(e, 40) = 0; last += 32; cur = last + 16; }
    cur = end_tag(ram, last, cur); W32(GLISTP, cur);
    add_list(c, g, P32(h, 36) & 0x200 ? 4 : 0, tx); return 1;
}
/* modelDrawCharacter: tags for the parts of a model whose bit in skip is clear; *last = the last tag written */
static uint32_t model_tags(uint8_t *ram, uint32_t cur, uint32_t *last, uint32_t md, uint64_t skip, int lod) {
    int n = RS8(md + 18), nl = RS8(md + 38) - 1; if (lod < 0) lod = 0; if (nl < lod) lod = nl;
    uint32_t b = md + 40 + (uint32_t)(lod * (n * 4 + 4)), v = R32(b); skip &= ~(1ull << (n & 63));
    for (int i = 0; i <= n; i++, b += 4) {
        int s = (int)(skip & 1); skip = (uint64_t)((int64_t)skip >> 1); if (s) continue;
        uint32_t x = R32(b);
        if (v != x) { uint8_t *q = ram + (cur & 0x0fffffff); EE_PGC((uint32_t)(q - ram)); P64(q, 0) = SX((int32_t)(x - v) >> 4) | (uint64_t)v << 32 | 0x30000000u; P64(q, 8) = 0; *last = cur; cur += 16; }
        v = R32(b + 4);
    }
    return cur;
}
static int n_modch(R5900 *c) {
    uint8_t *ram = c->ram; uint32_t pk = (uint32_t)c->r[4], md = (uint32_t)c->r[5]; if (!okp(pk) || !okp(md)) return 0;
    uint32_t g = R32(pk), a = g & 0x0fffffff, l = R32(pk + 4), l0 = l; if ((g >> 28 && g >> 28 != 2 && g >> 28 != 3) || !okp(a)) return 0;
    uint32_t e = model_tags(ram, g, &l, md, c->r[6], (int)(int32_t)c->r[7]); if (e != g) { W32(pk, e); } if (l != l0) { W32(pk + 4, l); } return 1;
}
HOOK(F_MODCH, hle_modelDrawCharacter, f_0016c680_gen, n_modch)

/* ---- evaluateAnimation: an animated model's bones for this frame (0x161df0) ---- */
/* The channels of the animation (32 bytes each from +8: header, state, weight, .., time +24, flags +28) are evaluated and blended to a
   quaternion and a place per bone, then turned to matrices (12-bit fractions) by the VU0 program 0020, as a tree. */
void vu0_run_ee(R5900 *c, uint32_t addr);
void f_00161528(R5900 *c); void f_0015fc08(R5900 *c); void f_00159330(R5900 *c); void f_00159f90(R5900 *c);
#ifdef NEON
#define VF(p) ((float *)(void *)(p))
static inline void ev_bone(const uint8_t *r, float t, float32x4_t *q, float32x4_t *ps) {      /* a bone of a channel at time t: value + slope * time since its key */
    float a = t - (float)(int)(int16_t)P16(r, 30), b = t - (float)(int)(int16_t)P16(r, 28);
    *q = vaddq_f32(vld1q_f32((const float *)(const void *)(r + 56)), vmulq_n_f32(vld1q_f32((const float *)(const void *)(r + 72)), a));
    *ps = vaddq_f32(vld1q_f32((const float *)(const void *)(r + 32)), vmulq_n_f32(vld1q_f32((const float *)(const void *)(r + 44)), b));      /* (the 4th is not used) */
}
static int n_eval(R5900 *c) {
    uint8_t *ram = c->ram; const uint32_t an = (uint32_t)c->r[4], force = (uint32_t)c->r[5], sp0 = (uint32_t)c->r[29], sp = sp0 - 0x970; if (!okp(an) || !okp(sp)) return 0;
    const uint32_t hd = R32(GP - 4316); uint32_t pv = R32(GP - 4312); int32_t fr = (int32_t)(R32(GP - 13640) - 3);
    while (pv != hd && !((int32_t)R32(pv + 1564) < fr)) pv = R32(pv + 1560);     /* the oldest result buffer, if it is old enough */
    if (pv == hd) { if (force) { W32(an, 0); return 1; } pv = 0x6ca800; }
    int s4; uint64_t left = ~0ull;                                              /* the first channel that matters: later ones cover all its bones */
    for (s4 = RS8(an + 4) - 1; s4 >= 0; s4--) {
        uint32_t e = an + 8 + 32 * (uint32_t)s4; float f = RF(e + 8), g = RF(e + 16); f = f < g ? f : g;
        if (1.0f <= f && 0.0f <= RF(e + 24)) { left &= P64(ram, R32(e) + 72); if (!left) break; }
    }
    if (s4 < 0) { W32(an, 0); return 1; }
    uint32_t own = R32(pv + 1552); if (own == an || (own && !okp(own))) return 0;
    W32(an, pv); if (own) W32(own, 0);
    uint32_t nx = R32(pv + 1560); W32(pv + 1552, an);
    if (nx) { uint32_t bk = R32(pv + 1556); if (bk) W32(bk + 1560, nx); else W32(GP - 4312, nx);
        uint32_t h = R32(GP - 4316); W32(R32(pv + 1560) + 1556, R32(pv + 1556)); W32(pv + 1556, h); W32(h + 1560, pv); W32(GP - 4316, pv); W32(pv + 1560, 0); }
    c->r[29] = SX(sp); uint8_t *bn = ram + sp;                                  /* per bone, 32 bytes: quaternion, place */
    uint32_t ch = an + 8 + 32 * (uint32_t)s4; const int n = (int32_t)R32(R32(ch));
    c->r[4] = SX(ch); f_00161528(c);
    { const uint8_t *r = ram + R32(ch + 4); float t = RF(ch + 24); uint32_t fl = R16(ch + 28);
      for (int i = 0; i < n; i++, r += 60) {
        float32x4_t q, ps; __builtin_prefetch(r + 124); ev_bone(r, t, &q, &ps); uint8_t *o = bn + 32 * i;
        if (i == 0 && (fl & 0x4800)) {
            if (fl & 0x4000) { vst1q_f32(VF(o), q); c->r[4] = SX(sp); f_0015fc08(c); q = vld1q_f32(VF(o)); }
            if (fl & 0x800) { ps = vsetq_lane_f32(0, ps, 0); ps = vsetq_lane_f32(0, ps, 1); }
        }
        vst1q_f32(VF(o), q); vst1q_f32(VF(o + 16), ps);
      } }
    while (++s4 < RS8(an + 4)) {
        ch = an + 8 + 32 * (uint32_t)s4; const float t = RF(ch + 24); if (t < 0.0f) continue;
        float w = RF(ch + 8), g = RF(ch + 16); w = w < g ? w : g; w = w > 0.0f ? w : 0.0f; w = w < 1.0f ? w : 1.0f; uint32_t fl = R16(ch + 28);
        if (fl & 0x100) { c->fpr[12].f = w; c->fpr[13].f = 0; c->fpr[14].f = 1.0f; c->fpr[15].f = 0; c->fpr[16].f = 0; f_00159330(c); w = c->fpr[0].f; }
        if (w < RF(0x47ff6c)) continue;
        c->r[4] = SX(ch); f_00161528(c);
        const uint8_t *r = ram + R32(ch + 4); int64_t skip = (int64_t)P64(ram, R32(ch) + 72); const float w1 = 1.0f - w, c1 = RF(0x47ff70), d1 = RF(0x47ff74), c2 = RF(0x47ff78), d2 = RF(0x47ff7c);
        for (int i = 0; i < n; i++, r += 60) {
            if (skip >> (i & 63) & 1) continue;
            float32x4_t q, ps; __builtin_prefetch(r + 124); ev_bone(r, t, &q, &ps); uint8_t *o = bn + 32 * i;
            if (i == 0 && (fl & 0x4000)) { vst1q_f32(VF(bn + 0x840), q); c->r[4] = SX(sp + 0x840); f_0015fc08(c); q = vld1q_f32(VF(bn + 0x840)); }
            const float32x4_t p = vld1q_f32(VF(o)); float32x4_t d = vsubq_f32(p, q), a = vaddq_f32(p, q); d = vmulq_f32(d, d); a = vmulq_f32(a, a);
            float32x4x2_t z = vzipq_f32(d, a);                                  /* dx ax dy ay | dz az dw aw: both sums at once, in the order w x y z */
            float32x2_t u = vadd_f32(vget_high_f32(z.val[1]), vget_low_f32(z.val[0])); u = vadd_f32(u, vget_high_f32(z.val[0])); u = vadd_f32(u, vget_low_f32(z.val[1]));
            uint32x4_t neg = vdupq_lane_u32(vclt_f32(vdup_lane_f32(u, 1), vdup_lane_f32(u, 0)), 0);        /* the nearer of q and -q */
            q = vreinterpretq_f32_u32(veorq_u32(vreinterpretq_u32_f32(q), vandq_u32(neg, vdupq_n_u32(0x80000000u))));
            float pw = vgetq_lane_f32(p, 3), qw = vgetq_lane_f32(q, 3), q0 = qw;
            if (c1 < qw - pw) do qw = qw - d1; while (c1 < qw - pw);
            if (pw - qw < c2) do qw = qw + d2; while (pw - qw < c2);
            if (qw != q0) q = vsetq_lane_f32(qw, q, 3);
            vst1q_f32(VF(o), vaddq_f32(vmulq_n_f32(p, w1), vmulq_n_f32(q, w)));
            float32x4_t v = vmulq_n_f32(vld1q_f32(VF(o + 16)), w1), v2 = vaddq_f32(v, vmulq_n_f32(ps, w));
            if (i == 0 && (fl & 0x800)) v2 = vcombine_f32(vget_low_f32(v), vget_high_f32(v2));
            vst1q_f32(VF(o + 16), v2);
        }
    }
    pv = R32(an); const uint32_t hh = R32(ch), val = R32(hh + 12), dep = R32(hh + 16); uint8_t *o = ram + pv;
    EE_PGC2(pv, 16 + 24 * 64); P32(o, 4) = (uint32_t)(3 * n + 1) << 16 | 0x6d008000u; P16(o, 8) = (uint16_t)n; o += 16;
    vu0_run_ee(c, 0x10); c->r[4] = SX(sp); f_00159f90(c); int i = 0;
    for (; i < n; i++, o += 24) {
        float *q = VF(bn + 32 * i); __builtin_prefetch(o + 64, 1);
        vst1q_f32(c->vf[5].f, vld1q_f32(q)); vst1q_f32(c->vf[12].f, vld1q_f32(q + 4));
        vst1q_s32((int32_t *)(void *)&c->vf[10], vshll_n_s16(vreinterpret_s16_u8(vld1_u8(ram + val + 8 * (uint32_t)i)), 6)); c->vi[1] = (uint32_t)(RS8(dep + (uint32_t)i) * 3);
        vu0_run_ee(c, 0x20);
        if (i + 1 < n) { float x = q[8], y = q[9], z = q[10], w = q[11], f = w * w + x * x; f = f + y * y; f = f + z * z; f = ee_fdiv(c, 1.0f, sqrtf(fabsf(f)));
            vst1q_f32(q + 8, vmulq_n_f32(vld1q_f32(q + 8), f)); }
        for (int k = 0; k < 3; k++) vst1_u8(o + 8 * k, vreinterpret_u8_s16(vmovn_s32(vld1q_s32((const int32_t *)(const void *)&c->vf[25 + k]))));
    }
    if (i < 64) memset(o, 0, 24);
    c->r[29] = SX(sp0); return 1;
}
#else
static int n_eval(R5900 *c) { (void)c; return 0; }
#endif
HOOK(F_EVAL, hle_evaluateAnimation, f_00161df0_gen, n_eval)

/* drawWorldObject: a model standing in the world (barrels, torches ..), with its lights and, if it moves, its animation */
void f_0013d970(R5900 *c); void f_00161df0(R5900 *c); void f_0017c368(R5900 *c); void f_00163830(R5900 *c); void f_001601f8(R5900 *c);
static int d_object(R5900 *c, uint32_t w, uint32_t ph, uint32_t clip) {
    (void)w; uint8_t *ram = c->ram; uint8_t *h = ram + ph; uint32_t ob = P32(h, 0), a, an = 0; if (!okp(ob)) return 0;
    uint32_t md = R32(ob + 160), ah = R32(ob + 168); if (!okp(md) || !pkt_ok(ram, &a)) return 0;
    uint32_t g = R32(GLISTP); const uint32_t sp0 = (uint32_t)c->r[29], sp = sp0 - 0x250; if (!okp(sp)) return 0;
    c->r[29] = SX(sp);
    if (ah) { an = P32(h, 4);
        if (!an) {                                                              /* the animation of this kind, shared: one of 64 */
            uint32_t s = 0x6ebb40; int i = 0;
            for (; i < 64; i++, s += 48) {
                if (!RS8(s + 4)) { c->r[4] = SX(s); c->r[5] = SX(ah); c->r[6] = 1; f_00163830(c); c->r[4] = SX(s); f_001601f8(c); ah = R32(ob + 168); }
                if (R32(s + 8) == ah) break;
            }
            if (i < 64) { W32(ph + 4, s); an = s; }
        } }
    EE_PGC2(a, PKT_MAX); uint8_t *q = ram + a, *t = q + 16;
    P32(q, 8) = 0x11000000; P32(q, 12) = 0x50000005; P64(t, 0) = 0x1000000000008004ull; P64(t, 8) = 0xe; P64(t, 0x10) = 0; P64(t, 0x18) = 0x3f; P64(t, 0x20) = 0; P64(t, 0x28) = 6;
    memcpy(t + 0x30, ram + md + 24, 8); P64(t, 0x38) = 0x42; P64(t, 0x40) = 0x507f5; P64(t, 0x48) = 0x47; P32(t, 0x50) = 0x6c04c000;
    const float *M = (const float *)(const void *)(ram + 0x37efb0); float x = (float)(int32_t)P32(h, 40) * 0.25f, y = (float)(int32_t)P32(h, 44) * 0.25f, z = (float)(int32_t)P32(h, 48) * 0.25f;
    rot_rows(t + 0x54, M, h, P32(h, 36), RF(0x480058)); memcpy(t + 0x74, M + 8, 16);
#ifdef NEON
    float32x4_t r = vaddq_f32(vld1q_f32(M + 12), vmulq_n_f32(vld1q_f32(M), x)); r = vaddq_f32(r, vmulq_n_f32(vld1q_f32(M + 4), y)); r = vaddq_f32(r, vmulq_n_f32(vld1q_f32(M + 8), z));
    vst1q_u32((uint32_t *)(void *)(t + 0x84), vreinterpretq_u32_f32(r));
#else
    for (int i = 0; i < 4; i++) { float f = M[12 + i] + M[i] * x; f = f + M[4 + i] * y; f = f + M[8 + i] * z; PF(t, 0x84 + 4 * i) = f; }
#endif
    P32(t, 0x94) = clip | 0x4000000; P32(t, 0x98) = 0x14000002; uint8_t *e = t + 0x9c;
    uint32_t f = R32(ob + 172); if (f & 4) W32(GP - 16200, 1);
    if (!(f & 1) && (f & 2)) e = l_ambient(ram, e, AMB + 8);
    else if (!(f & 1) && (f & 8)) { EE_PGC(AMB); memmove(ram + AMB, ram + 0x4841b8, 8); e = l_ambient(ram, e, AMB); }
    else {
        PF(ram, sp + 0x1f0) = x; PF(ram, sp + 0x1f4) = y; PF(ram, sp + 0x1f8) = z;
        if (f & 1) {
            P32(ram, sp + 0x1e0) = g + (uint32_t)(e - q); c->r[4] = SX(sp + 0x1e0); c->r[5] = SX(sp + 0x1f0); f_0013d970(c); e = q + (R32(sp + 0x1e0) - g); EE_PGC2(a, PKT_MAX);
        } else {                                                                /* lightSetupAmbientAndDirOnly */
            float k = RF(GP - 14536); uint8_t *p4 = e + 4; l_ambient(ram, e, AMB); memcpy(p4 + 0x48, ram + AMB + 16, 8);
            for (int i = 0; i < 3; i++) { P32(p4, 8 + 16 * i) = R32(0x4f40e0 + 4 * i); P32(p4, 12 + 16 * i) = R32(0x4f406c + 4 * i); }
            c->r[4] = SX(R32(GP - 13648)); c->r[5] = SX(sp + 0x1f0); f_0017c368(c); float v = c->fpr[0].f * k; EE_PGC2(a, PKT_MAX);
            for (int i = 0; i < 4; i++) P16(p4, 0x50 + 2 * i) = (uint16_t)ee_cvtw((float)(int)RS16(AMB + 8 + 2 * i) * v);
            e += 0x68;
        }
    }
    if (R32(ob + 172) & 9) l_reset(ram);
    while ((uintptr_t)(e - q) & 15) *e++ = 0;
    P64(q, 0) = (uint64_t)(((e - q) >> 3) - 2) >> 1 | 0x10000000u; uint32_t hi = 0x1400001e;
    if (an) {                                                                   /* animLoadBoneMatricies */
        uint32_t pv = R32(an); if (pv == 0x6ca800) { W32(an, 0); W32(pv + 1552, 0); pv = 0; }
        if (!pv) { c->r[4] = SX(an); c->r[5] = 1; f_00161df0(c); pv = R32(an); EE_PGC2(a, PKT_MAX); }
        if (pv) {
            uint32_t nx = R32(pv + 1560); W32(pv + 1564, R32(GP - 13640));
            if (nx) { uint32_t bk = R32(pv + 1556); if (bk) W32(bk + 1560, nx); else W32(GP - 4312, nx);
                uint32_t hd = R32(GP - 4316); W32(R32(pv + 1560) + 1556, R32(pv + 1556)); W32(pv + 1556, hd); W32(hd + 1560, pv); W32(GP - 4316, pv); W32(pv + 1560, 0); }
        } else pv = 0x6ca1c0;
        int n = RS16(pv + 8); P64(e, 0) = (uint64_t)pv << 32 | SX((n * 24 + 0x1f) >> 4) | 0x30000000u; P64(e, 8) = 0; P64(e, 16) = 0x10000000; P64(e, 24) = 0x1400003a; e += 32; hi = 0x1400000c;
    }
    P64(e, 0) = 0x10000000; P64(e, 8) = hi; uint32_t last = g + (uint32_t)(e - q), cur = last + 16;
    cur = model_tags(ram, cur, &last, md, ~0ull, 0);
    cur = end_tag(ram, last, cur); W32(GLISTP, cur);
    add_list(c, g, R16(md + 16) >> 1 & 4, R32(ob + 164)); c->r[29] = SX(sp0); return 1;
}
static int n_poly(R5900 *c) { uint32_t p = (uint32_t)c->r[5]; if (!okp(p)) return 0; return d_polyset(c, (uint32_t)c->r[4], p, (uint32_t)c->r[6]); }
static int n_obj(R5900 *c) { uint32_t p = (uint32_t)c->r[5]; if (!okp(p)) return 0; return d_object(c, (uint32_t)c->r[4], p, (uint32_t)c->r[6]); }
HOOK(F_POLY, hle_drawWorldPolyset, f_00179b40_gen, n_poly)
HOOK(F_OBJ, hle_drawWorldObject, f_00179248_gen, n_obj)

/* ---- the frustum tests: six planes at once ---- */
typedef struct {
#ifdef NEON
    float32x4_t x[2], y[2], z[2], d[2]; uint32x4_t mx[2], my[2], mz[2];         /* m*: which of the box's two values is the far corner's */
#else
    float x[8], y[8], z[8], d[8]; uint8_t bx[8], by[8], bz[8];
#endif
} Planes;
static int planes_set(Planes *p, const uint8_t *ram, uint32_t pl, uint32_t ix) {
    float x[8] = {0}, y[8] = {0}, z[8] = {0}, d[8] = {0}; uint32_t mx[8] = {0}, my[8] = {0}, mz[8] = {0};
    for (int i = 0; i < 6; i++) { x[i] = RF(pl + 16 * i); y[i] = RF(pl + 16 * i + 4); z[i] = RF(pl + 16 * i + 8); d[i] = RF(pl + 16 * i + 12);
        uint8_t a = R8(ix + 3 * i), b = R8(ix + 3 * i + 1), e = R8(ix + 3 * i + 2); if ((a | b | e) & ~1) return 0; mx[i] = -(uint32_t)a; my[i] = -(uint32_t)b; mz[i] = -(uint32_t)e; }
#ifdef NEON
    for (int k = 0; k < 2; k++) { p->x[k] = vld1q_f32(x + 4 * k); p->y[k] = vld1q_f32(y + 4 * k); p->z[k] = vld1q_f32(z + 4 * k); p->d[k] = vld1q_f32(d + 4 * k);
        p->mx[k] = vld1q_u32(mx + 4 * k); p->my[k] = vld1q_u32(my + 4 * k); p->mz[k] = vld1q_u32(mz + 4 * k); }
#else
    memcpy(p->x, x, 32); memcpy(p->y, y, 32); memcpy(p->z, z, 32); memcpy(p->d, d, 32); for (int i = 0; i < 8; i++) { p->bx[i] = mx[i] & 1; p->by[i] = my[i] & 1; p->bz[i] = mz[i] & 1; }
#endif
    return 1;
}
#ifdef NEON
static inline uint32_t bits(uint32x4_t a, uint32x4_t b) {
    static const uint16_t w[8] = {1, 2, 4, 8, 16, 32, 64, 128};
    uint16x8_t v = vandq_u16(vcombine_u16(vmovn_u32(a), vmovn_u32(b)), vld1q_u16(w)); uint16x4_t s = vadd_u16(vget_low_u16(v), vget_high_u16(v)); s = vpadd_u16(s, s); s = vpadd_u16(s, s);
    return vget_lane_u16(s, 0);
}
static inline float32x4_t side(const Planes *p, int k, float32x4_t x, float32x4_t y, float32x4_t z) {
    float32x4_t r = vaddq_f32(p->d[k], vmulq_f32(p->x[k], x)); r = vaddq_f32(r, vmulq_f32(p->y[k], y)); return vaddq_f32(r, vmulq_f32(p->z[k], z));
}
#endif
/* worldClipCubeToFrustum: 0 = outside, else the mask with the planes it is wholly inside of */
static uint32_t clip_box(const Planes *p, const float *b, uint32_t mask) {
#ifdef NEON
    float32x4_t x0 = vld1q_dup_f32(b), x1 = vld1q_dup_f32(b + 1), y0 = vld1q_dup_f32(b + 2), y1 = vld1q_dup_f32(b + 3), z0 = vld1q_dup_f32(b + 4), z1 = vld1q_dup_f32(b + 5), zr = vdupq_n_f32(0);
    uint32x4_t o[2], in[2];
    for (int k = 0; k < 2; k++) {
        o[k] = vcltq_f32(side(p, k, vbslq_f32(p->mx[k], x1, x0), vbslq_f32(p->my[k], y1, y0), vbslq_f32(p->mz[k], z1, z0)), zr);
        in[k] = vcleq_f32(zr, side(p, k, vbslq_f32(p->mx[k], x0, x1), vbslq_f32(p->my[k], y0, y1), vbslq_f32(p->mz[k], z0, z1)));
    }
    static const uint16_t w[8] = {1, 2, 4, 8, 16, 32, 64, 128}; uint16x8_t W = vld1q_u16(w);    /* both answers in one trip to the ARM registers */
    uint16x8_t u = vandq_u16(vcombine_u16(vmovn_u32(o[0]), vmovn_u32(o[1])), W), v = vandq_u16(vcombine_u16(vmovn_u32(in[0]), vmovn_u32(in[1])), W);
    uint16x4_t s = vpadd_u16(vadd_u16(vget_low_u16(u), vget_high_u16(u)), vadd_u16(vget_low_u16(v), vget_high_u16(v))); s = vpadd_u16(s, s);
    uint32_t r = vget_lane_u32(vreinterpret_u32_u16(s), 0);
    if (r & 63 & ~mask) return 0; return mask | (r >> 16 & 63 & ~mask);
#else
    for (int i = 0; i < 6; i++) { if (mask >> i & 1) continue; int k = p->bx[i], l = p->by[i], m = p->bz[i];
        float f = p->d[i] + p->x[i] * b[k]; f = f + p->y[i] * b[2 + l]; f = f + p->z[i] * b[4 + m]; float g = p->d[i] + p->x[i] * b[k ^ 1]; g = g + p->y[i] * b[2 + (l ^ 1)]; g = g + p->z[i] * b[4 + (m ^ 1)];
        if (f < 0.0f) return 0; if (0.0f <= g) mask |= 1u << i; }
    return mask;
#endif
}
static uint32_t clip_near(const Planes *p, const float *b, uint32_t mask) {     /* worldClipCubeToClipFrustum */
#ifdef NEON
    float32x4_t x0 = vld1q_dup_f32(b), x1 = vld1q_dup_f32(b + 1), y0 = vld1q_dup_f32(b + 2), y1 = vld1q_dup_f32(b + 3), z0 = vld1q_dup_f32(b + 4), z1 = vld1q_dup_f32(b + 5), zr = vdupq_n_f32(0); uint32x4_t in[2];
    for (int k = 0; k < 2; k++) in[k] = vcleq_f32(zr, side(p, k, vbslq_f32(p->mx[k], x0, x1), vbslq_f32(p->my[k], y0, y1), vbslq_f32(p->mz[k], z0, z1)));
    return mask | (bits(in[0], in[1]) & 63);
#else
    for (int i = 0; i < 6; i++) { if (mask >> i & 1) continue; float g = p->d[i] + p->x[i] * b[p->bx[i] ^ 1]; g = g + p->y[i] * b[2 + (p->by[i] ^ 1)]; g = g + p->z[i] * b[4 + (p->bz[i] ^ 1)]; if (0.0f <= g) mask |= 1u << i; }
    return mask;
#endif
}

void f_001d0e70(R5900 *c); void f_00160830(R5900 *c); void f_001727e0(R5900 *c); void f_00179b40(R5900 *c); void f_00179b40_gen(R5900 *c);
#define L32(a) ((uint32_t)(int32_t)RS16(a) | (uint32_t)R16((a) + 2) << 16)      /* (the low half sign-extended, as the original does it) */
/* The game unpacks a texture when a piece of the world with it is first in view, and leaves the piece out until then: a hole at the edge of the picture for some frames.
   So, every second frame: the pieces up to CON_AHEAD units (80; 0: off, as the original) outside the view, and their textures are asked for while the unpacker has nothing
   else to do. Not while its cache is full, and not twice within 5 s for one texture (the cache may have dropped it again for one in view). */
static unsigned ah_ask, ah_skip, ah_frames, ah_bad, ah_run, ah_long, ah_sum; static uint64_t ah_ns; static uint32_t ah_free = ~0u, ah_big = ~0u; static unsigned ah_used;
extern int uc_off, uc_pages;
unsigned long long world_at;                                 /* the vblank the world was last drawn at (iop.c: in play or loading) */
#ifdef __vita__
#define AHEAD0 80.0f
#define AHEADN0 4
#else
#define AHEAD0 160.0f      /* a PC has the time (hw.c: CON_TEXDEC_MS) */
#define AHEADN0 40
#endif
static void world_ahead(R5900 *c, uint32_t w) {
    { extern unsigned long long hw_frames; world_at = hw_frames; }
    extern unsigned long long hw_frames; extern unsigned vq_fulls; extern uint64_t k_now_ns(void); uint8_t *ram = c->ram;
    static float mar = -1; static int most = AHEADN0, alt; if (mar < 0) { mar = getenv("CON_AHEAD") ? (float)atof(getenv("CON_AHEAD")) : AHEAD0; if (getenv("CON_AHEADN")) most = atoi(getenv("CON_AHEADN")); alt = getenv("CON_AHEADALT") != NULL; }
    if (alt && ah_frames % 150 == 0) {                                          /* CON_AHEADALT=1: the settings in turn, 150 frames each (one run, the same places on average) */
        static const struct { float m; int n; } set[5] = {{25, 4}, {50, 4}, {80, 4}, {80, 2}, {80, 12}}; static unsigned tot[5][3], k, on;
        if (on) { tot[k][0] += ah_bad; tot[k][1] += ah_sum; tot[k][2] += ah_ask; k = (k + 1) % 5; for (int i = 0; i < 5; i++) fprintf(stderr, "%s%g/%d: %u frames, %u pieces, %u asked%s", i ? "; " : "[aheadalt] ", set[i].m, set[i].n, tot[i][0], tot[i][1], tot[i][2], i == 4 ? "\n" : ""); }
        on = 1; mar = set[k].m; most = set[k].n; ah_frames = ah_bad = ah_long = ah_sum = ah_ask = ah_skip = 0; ah_ns = 0;
    }
    static unsigned long long last, full_at; static unsigned fulls;
    if (hw_frames == last || chk_n) return;                                              /* once a frame: the first world drawn is the main view's */
    last = hw_frames; ah_frames++; if (ah_miss) { ah_bad++; ah_sum += ah_miss; if (++ah_run > ah_long) ah_long = ah_run; ah_miss = 0; } else ah_run = 0;
    if (ah_frames % 30 == 1) {                                                  /* the game's own memory: least free, least biggest free block; pages of the texture cache drawn in the last 3 frames: most */
        uint32_t f = R32(GP - 16072), b = 0, h = R32(GP - 4412), h0 = h; int k = 0; do { if (!okp(h)) break; if (!R16(h + 2) && R32(h + 4) > b) b = R32(h + 4); h = R32(h + 12); } while (h != h0 && ++k < 20000);
        if (f < ah_free) ah_free = f; if (b < ah_big) ah_big = b; unsigned u = 0; int fr = (int)R32(GP - 13640) - 3;
        for (int i = 0; i < uc_pages; i++) { uint32_t x = R32(0x6e0000u + (uint32_t)uc_off + 8 * i); if (x && okp(x) && fr < (int)R32(x + 0x1c)) u++; } if (u > ah_used) ah_used = u;
    }
    if (mar <= 0 || !w || !okp(w)) return;
    if (vq_fulls != fulls) { fulls = vq_fulls; full_at = hw_frames + 120; }
    if (hw_frames < full_at || R32(GP - 4216) != R32(GP - 4212) || RS8(GP - 14670)) { ah_skip++; return; }
    uint64_t t0 = k_now_ns(); Planes P; if (!planes_set(&P, ram, 0x37eea0, 0x6ec790)) return;
#ifdef NEON
    for (int k = 0; k < 2; k++) P.d[k] = vaddq_f32(P.d[k], vdupq_n_f32(mar));
#else
    for (int i = 0; i < 6; i++) P.d[i] += mar;
#endif
    static struct { uint32_t tx; unsigned at; } ask[256]; int left = most;
    struct { uint32_t p, m; float b[6]; } st[20]; int n = 1;
    st[0].p = R32(w + 4); st[0].m = 0x8000; st[0].b[0] = st[0].b[2] = RF(0x480064); st[0].b[1] = st[0].b[3] = RF(0x480068); st[0].b[4] = -60.0f; st[0].b[5] = 780.0f;
    while (n > 0 && left) {
        n--; if (n > 17) break;
        uint32_t s = st[n].p, m = st[n].m; int v = RS16(s);
        if (v < 0) {
            uint32_t ax = R16(s) & 0xfff;
            if (m == 0x803f) { s += 18; st[n + 1].p = s + (uint32_t)(RS16(s) * 2); st[n + 1].m = 0x803f; st[n].p = s + 2; n += 2; continue; }
            float hi = (float)(int32_t)(L32(s + 2) << 2), lo = (float)(int32_t)(L32(s + 6) << 2), *b = st[n].b; b[4] = (float)(int32_t)(L32(s + 10) << 2); b[5] = (float)(int32_t)(L32(s + 14) << 2);
            s += 18; if (ax > 2) continue;
            float o1 = b[2 * ax + 1], o0 = b[2 * ax]; b[2 * ax + 1] = hi; uint32_t r0 = clip_box(&P, b, m); b[2 * ax + 1] = o1; b[2 * ax] = lo; uint32_t r1 = clip_box(&P, b, m);
            if (r0) {
                if (r1) { st[n + 1] = st[n]; st[n + 1].m = r1; st[n + 1].p = s + (uint32_t)(RS16(s) * 2); }
                b[2 * ax] = o0; b[2 * ax + 1] = hi; st[n].m = r0; st[n].p = s + 2; n += r1 ? 2 : 1;
            } else if (r1) { st[n].m = r1; st[n].p = s + (uint32_t)(RS16(s) * 2); n++; }
            continue;
        }
        for (s += 2; v > 0 && left; v--, s += 2) {
            uint32_t ph = R32(w + 36) + (uint32_t)R16(s) * 60;
            if ((R32(ph + 36) & 0xc880) || !RS16(ph + 52)) continue;
            int pg = RS8(0x34c030 + RS16(ph + 52)); if (pg == -1) continue;
            uint32_t tx = R32(0x355c70 + pg * 4) + R32(ph + 32); if (!okp(tx) || !(R16(tx + 8) & 0x100) || R32(tx + 20)) continue;
            if (m != 0x803f) { const uint8_t *h = ram + ph; float b[6] = {PF(h, 8), PF(h, 20), PF(h, 12), PF(h, 24), PF(h, 16), PF(h, 28)}; if (!clip_box(&P, b, m)) continue; }
            unsigned k = (tx >> 4 ^ tx >> 12) & 255; if (ask[k].tx == tx && (unsigned)hw_frames - ask[k].at < 300) continue;
            ask[k].tx = tx; ask[k].at = (unsigned)hw_frames; c->r[4] = SX(tx); c->r[5] = SX(RS16(ph + 52)); f_001727e0(c); ah_ask++; left--;
        }
    }
    ah_ns += k_now_ns() - t0;
}
void ah_report(void) {
    extern uint32_t ee_mem_low; static int alt = -1; if (alt < 0) alt = getenv("CON_AHEADALT") != NULL; if (alt) return;
    if (ah_frames) fprintf(stderr, "  [ahead] frames with pieces of the world left out (texture not unpacked): %u of %u, longest %u in a row, %u pieces; asked for ahead %u, not looked %u times, %.2f ms a frame; cache pages in use %u of %d at most; the game's memory: %u KB free at least, in one piece %u KB; least free at any vblank %u KB\n",
                           ah_bad, ah_frames, ah_long, ah_sum, ah_ask, ah_skip, ah_ns / 1e6 / ah_frames, ah_used, uc_pages, ah_free >> 10, ah_big >> 10, ee_mem_low >> 10); ah_used = 0; ah_free = ah_big = ~0u;
    ah_frames = ah_bad = ah_long = ah_sum = ah_ask = ah_skip = 0; ah_ns = 0;
}
/* worldDrawWorld: the world's tree, front to back as it is stored; each node splits its box along x or y */
static int n_world(R5900 *c) {
    uint8_t *ram = c->ram; uint32_t w = (uint32_t)c->r[4]; const uint32_t sp0 = (uint32_t)c->r[29], sp = sp0 - 0x2e0; Planes P, N;
    if (!okp(sp) || (w && !okp(w))) return 0;
    if (!planes_set(&P, ram, 0x37eea0, 0x6ec790) || !planes_set(&N, ram, 0x6eb9f8, 0x6ec7a8)) return 0;
    W8(GP - 14531, 1); if (!w) return 1;
    c->r[29] = SX(sp); f_001d0e70(c);
    int an = 1;
#ifndef __vita__
    { extern int pc_anim_steps(void); an = pc_anim_steps(); }
#endif
    if (!c->r[2] && an) for (uint32_t i = 0, s = 0x6ebb40; i < 64 && RS8(s + 4); i++, s += 48) {     /* the shared animations go on by a step */
        P32(ram, sp + 16) = P32(ram, sp + 20) = P32(ram, sp + 24) = 0; c->r[4] = SX(s); c->r[5] = SX(sp + 16); c->r[6] = 0; c->r[7] = 0; c->fpr[12].f = (float)an; f_00160830(c); }
    struct { uint32_t p, m; float b[6]; } st[20]; int n = 1;
    st[0].p = R32(w + 4); st[0].m = 0x8000; st[0].b[0] = st[0].b[2] = RF(0x480064); st[0].b[1] = st[0].b[3] = RF(0x480068); st[0].b[4] = -60.0f; st[0].b[5] = 780.0f;
    while (n > 0) {
        n--; if (n > 17) { fprintf(stderr, "[hld] the world's tree is too deep\n"); break; }
        uint32_t s = st[n].p, m = st[n].m; int v = RS16(s);
        if (v < 0) {
            uint32_t ax = R16(s) & 0xfff;
            if (m == 0x803f) { s += 18; st[n + 1].p = s + (uint32_t)(RS16(s) * 2); st[n + 1].m = 0x803f; st[n].p = s + 2; n += 2; continue; }
            float hi = (float)(int32_t)(L32(s + 2) << 2), lo = (float)(int32_t)(L32(s + 6) << 2), *b = st[n].b; b[4] = (float)(int32_t)(L32(s + 10) << 2); b[5] = (float)(int32_t)(L32(s + 14) << 2);
            s += 18; if (ax > 2) { fprintf(stderr, "[hld] a node of the world's tree along axis %u\n", (unsigned)ax); continue; }
            float o1 = b[2 * ax + 1], o0 = b[2 * ax]; b[2 * ax + 1] = hi; uint32_t r0 = clip_box(&P, b, m); b[2 * ax + 1] = o1; b[2 * ax] = lo; uint32_t r1 = clip_box(&P, b, m);
            if (r0) {
                if (r1) { st[n + 1] = st[n]; st[n + 1].m = r1; st[n + 1].p = s + (uint32_t)(RS16(s) * 2); }
                b[2 * ax] = o0; b[2 * ax + 1] = hi; st[n].m = r0; st[n].p = s + 2; n += r1 ? 2 : 1;
            } else if (r1) { st[n].m = r1; st[n].p = s + (uint32_t)(RS16(s) * 2); n++; }
            continue;
        }
        for (s += 2; v > 0; v--, s += 2) {
            uint32_t ph = R32(w + 36) + (uint32_t)R16(s) * 60, clip = 0; EE_POLL(c);
            if (v > 1) __builtin_prefetch(ram + R32(w + 36) + (uint32_t)R16(s + 2) * 60);
            if (m != 0x803f) {
                const uint8_t *h = ram + ph; float b[6] = {PF(h, 8), PF(h, 20), PF(h, 12), PF(h, 24), PF(h, 16), PF(h, 28)};
                uint32_t r = clip_box(&P, b, m); if (!r) continue; clip = clip_near(&N, b, r) != 0x803f;
            }
            if (RS8(GP - 14532)) {                                              /* worldDrawEnable */
                if ((int32_t)R32(GP - 13704) - ((int32_t)(R32(GLISTP) - R32(GP - 13612)) >> 3) < 3000) { c->r[29] = SX(sp0); return 1; }
                if (!on_[F_POLY] || !d_polyset(c, w, ph, clip)) { c->r[4] = SX(w); c->r[5] = SX(ph); c->r[6] = clip; f_00179b40_gen(c); }
            } else if (!(R32(ph + 36) & 0xc880) && RS16(ph + 52)) {             /* only fetch its texture */
                int pg = RS8(0x34c030 + RS16(ph + 52)); if (pg == -1) { W8(GP - 14531, 0); continue; }
                uint32_t tx = R32(0x355c70 + pg * 4) + R32(ph + 32);
                if (tx && (R16(tx + 8) & 0x100) && !R32(tx + 20)) { W8(GP - 14531, 0); c->r[4] = SX(tx); c->r[5] = SX(RS16(ph + 52)); f_001727e0(c); }
            }
        }
    }
    world_ahead(c, w); W8(GP - 14708, 0); c->r[29] = SX(sp0); return 1;
}
HOOK(F_WORLD, hle_worldDrawWorld, f_0017ab38_gen, n_world)

/* ---- the ground: which pieces of the collision map lie in a box, and how high it is at a place ---- */
static inline int iflr(float f) { int i = ee_cvtw(f); return i - (f < (float)i); }
static inline int icel(float f) { int i = ee_cvtw(f); return i + (f > (float)i); }
#define COLF 0x484188u         /* collisionFrame: a piece found is marked with it, so it comes once */
/* makeCollisionList: pieces (36 bytes) by the cells of the map (lists of numbers, -1 at the end); up to max - 1, then 0. -1: odd data */
static int coll_list(uint8_t *ram, uint32_t w, float x0, float y0, float x1, float y1, uint8_t *out, int max) {
    const uint8_t *h = ram + w; const float k = RF(0x48001c); const int ox = (int32_t)P32(h, 8), oy = (int32_t)P32(h, 12), wx = (int32_t)P32(h, 16), wy = (int32_t)P32(h, 20);
    int cx0 = iflr(x0 * k) - ox, cy0 = iflr(y0 * k) - oy, cx1 = iflr(x1 * k) - ox, cy1 = iflr(y1 * k) - oy, n = 0;
    if (cy0 < 0) cy0 = 0; if (cy1 > wy - 1) cy1 = wy - 1; if (cx1 > wx - 1) cx1 = wx - 1; if (cx0 < 0) cx0 = 0;
    const uint32_t cells = P32(h, 24), parts = P32(h, 32), fr = R32(COLF); const int X1 = iflr(x1), Y1 = iflr(y1), X0 = icel(x0), Y0 = icel(y0);
    for (int y = cy0; y <= cy1; y++) { const ee_u32a *g = (const ee_u32a *)(ram + cells + (uint32_t)(y * wx + cx0) * 4);
        for (int x = cx0; x <= cx1; x++) { const ee_u16a *l = (const ee_u16a *)(ram + *g++);
            for (int i; (i = (int16_t)*l) != -1; l++) {
                const uint32_t pa = parts + (uint32_t)(i * 36); uint8_t *q = ram + pa;
                if (P32(q, 8) == fr || (P16(q, 16) & 2) || (int16_t)P16(q, 0) > X1 || (int16_t)P16(q, 2) > Y1 || (int16_t)P16(q, 4) < X0 || (int16_t)P16(q, 6) < Y0) continue;
                EE_PGC(pa + 8); P32(q, 8) = fr; P32(out, 4 * n) = pa; if (++n == max - 1) goto full;
            } } }
full: P32(out, 4 * n) = 0; return n;
}
static int small(const R5900 *c, int f) { return fabsf(c->fpr[f].f) < 1e6f; }   /* the places are small numbers: the whole-number tests hold */
static int n_coll(R5900 *c) {
    uint8_t *ram = c->ram; uint32_t w = (uint32_t)c->r[4], o = (uint32_t)c->r[5]; int max = (int32_t)c->r[6];
    if (!okp(w) || !okp(o) || max < 2 || max > 1024 || !small(c, 12) || !small(c, 13) || !small(c, 14) || !small(c, 15)) return 0;
    EE_PGC2(o, 4 * (uint32_t)max); coll_list(ram, w, c->fpr[12].f, c->fpr[13].f, c->fpr[14].f, c->fpr[15].f, ram + o, max); return 1;
}
/* worldFindHeight / worldFindStandHeight (top: only ground up to 12 above the place): the highest point of the height maps within r */
static int height(R5900 *c, int stand) {
    uint8_t *ram = c->ram; uint32_t w = (uint32_t)c->r[4], p = (uint32_t)c->r[5]; ee_u32a li[64]; if (!okp(w) || !okp(p) || !small(c, 12) || c->fpr[12].f < 0.0f) return 0;
    float r = c->fpr[12].f; const float px = RF(p), py = RF(p + 4), top = RF(p + 8) + 12.0f; if (!(fabsf(px) < 1e6f) || !(fabsf(py) < 1e6f)) return 0;
    W32(COLF, R32(COLF) + 1); const int n = coll_list(ram, w, px - r, py - r, px + r, py + r, (uint8_t *)li, 64);
    r = r * 0.25f; const int ri = icel(r); r = r * r; const float k = RF(stand ? 0x480020 : 0x480024); int best = -1000000;
    for (int i = 0; i < n; i++) {
        const uint8_t *q = ram + li[i]; const uint32_t ma = P32(q, 12); const uint8_t *m = ram + ma; const int base = (int32_t)P32(q, 28), most = (int16_t)P16(m, 18) + base;
        if (!(best < most) || (stand && !((float)((int16_t)P16(m, 16) + base) <= top))) continue;
        float dx = px - (float)(int32_t)P32(q, 20), dy = py - (float)(int32_t)P32(q, 24), s = (float)(int)(int16_t)P16(q, 32) * k, t = (float)(int)(int16_t)P16(q, 34) * k, u, v;
        if (P16(q, 16) & 1) { float a = dx * t, b = dy * s; v = a - b; float d = dx * s, e = dy * t; u = d + e; }
        else { float a = -dx * t, b = dy * s; float d = dx * s, e = dy * t; u = d + e; v = a + b; }
        u = u * 0.25f; v = v * 0.25f; const int iu = iflr(u), iv = iflr(v), mx = (int32_t)P32(m, 0), my = (int32_t)P32(m, 4), nx = (int32_t)P32(m, 8), ny = (int32_t)P32(m, 12);
        int x0 = iu - ri, x1 = iu + ri + 1, y0 = iv - ri, y1 = iv + ri + 1; if (x0 < mx) x0 = mx; if (x1 > mx + nx - 1) x1 = mx + nx - 1; if (y0 < my) y0 = my; if (y1 > my + ny - 1) y1 = my + ny - 1;
        for (int y = y0; y <= y1; y++) { const ee_u16a *a = (const ee_u16a *)(m + 20 + 2 * ((y - my) * nx + x0 - mx));
            for (int x = x0; x <= x1; x++) { int z = ((int16_t)*a++ >> 4) + base; if (z <= best || (stand && !((float)z <= top))) continue;
                float e = (float)x - u, f = (float)y - v; e = e * e; f = f * f; if (!(e + f < r)) continue;
                best = z; if (most <= best) goto next; } }
next:;
    }
    c->fpr[0].f = (float)best; return 1;
}
static int n_height(R5900 *c) { return height(c, 0); }
static int n_stand(R5900 *c) { return height(c, 1); }
HOOK(F_COLL, hle_makeCollisionList, f_00175d88_gen, n_coll)
HOOK(F_HEIGHT, hle_worldFindHeight, f_00176378_gen, n_height)
HOOK(F_STAND, hle_worldFindStandHeight, f_00175fe0_gen, n_stand)

/* ---- strings: names are compared all the time, by the thousands when a level starts ---- */
static unsigned sc_n, sc_bad;                                   /* CON_HLDCHECK compares the results of these */
#define SCHK(gen) if (__builtin_expect(chk_n != 0, 0)) { R5900 *k = c; uint64_t a0 = k->r[4], a1 = k->r[5]; gen(c); uint64_t v = k->r[2]; k->r[4] = a0; k->r[5] = a1; sc_n++; \
    if ((int64_t)v != (int64_t)res && sc_bad++ < 20) fprintf(stderr, "[hldcheck] " #gen " '%.40s' '%.40s': %lld, native %lld\n", ram + (uint32_t)a0, ram + (uint32_t)a1, (long long)v, (long long)res); \
    if (sc_n % 200000 == 0) fprintf(stderr, "[hldcheck] %u string calls, %u differ\n", sc_n, sc_bad); }
#define STR_OK(a) ((a) - 0x1000u < 0x01fe0000u)
#define HASZ(w) (((w) - 0x01010101u) & ~(w) & 0x80808080u)
static int stroff(void) { if (__builtin_expect(!ready, 0)) setup(); return !on_[F_COLL]; }      /* CON_NOHLD=1, or with makeCollisionList */
void f_00303f50_gen(R5900 *c); void f_003044fc_gen(R5900 *c); void f_00304168_gen(R5900 *c); void f_00304cfc_gen(R5900 *c); void f_003052d8_gen(R5900 *c);
/* CON_STRWHO=1: who compares names, and what */
static int sw_on = -1; static struct { uint32_t ra; unsigned n; char a[24], b[24]; } sw[512]; static unsigned long long sw_f; static unsigned sw_t;
static void str_who(R5900 *c) { extern unsigned long long hw_frames; uint32_t ra = (uint32_t)c->r[31]; int i = ra >> 2 & 511, k = 0; while (sw[i].n && sw[i].ra != ra && k++ < 511) i = (i + 1) & 511;
    if (!sw[i].n) { sw[i].ra = ra; const uint8_t *p = ee_ptr(c, (uint32_t)c->r[4]), *q = ee_ptr(c, (uint32_t)c->r[5]); if (p) snprintf(sw[i].a, 24, "%s", (const char *)p); if (q) snprintf(sw[i].b, 24, "%s", (const char *)q); } sw[i].n++; sw_t++;
    if (hw_frames - sw_f >= 300) { sw_f = hw_frames; fprintf(stderr, "[strwho] %u calls:", sw_t); for (int j = 0; j < 14; j++) { int b = 0; for (int x = 1; x < 512; x++) if (sw[x].n > sw[b].n) b = x; if (!sw[b].n) break; fprintf(stderr, " %08x %u (%s/%s);", sw[b].ra, sw[b].n, sw[b].a, sw[b].b); sw[b].n = 0; } fprintf(stderr, "\n"); memset(sw, 0, sizeof sw); sw_t = 0; } }
/* CON_STRLOG=<vblank>: tests: vblanks from there on with more than 150 strcmp calls, by the place they come from; items made and sscanf calls */
static unsigned it_made, it_scan;
static void strlog(R5900 *c) { extern unsigned long long hw_frames; static unsigned long long f; static struct { uint32_t ra, n; } h[64]; static unsigned n; static int said;
    if (hw_frames != f) { static unsigned long long from; if (!from) from = strtoull(getenv("CON_STRLOG"), NULL, 0) + 1;
        if (f + 1 >= from && (n > 1000 || it_made || it_scan > 20) && said++ < 400) { fprintf(stderr, "[strlog] vblank %llu: %u items, %u sscanf, %u calls:", f, it_made, it_scan, n); for (int k = 0; k < 6; k++) { int b = 0; for (int i = 1; i < 64; i++) if (h[i].n > h[b].n) b = i; if (!h[b].n) break; fprintf(stderr, " %x %u", h[b].ra, h[b].n); h[b].n = 0; } fprintf(stderr, "\n"); }
        memset(h, 0, sizeof h); n = it_made = it_scan = 0; f = hw_frames; }
    uint32_t r = (uint32_t)c->r[31]; n++; for (int i = 0; i < 64; i++) if (h[i].ra == r || !h[i].n) { h[i].ra = r; h[i].n++; break; } }
int hle_strcmp(R5900 *c) {
    { static int l = -1; if (l < 0) l = getenv("CON_STRLOG") != NULL; if (__builtin_expect(l, 0)) strlog(c); }
    if (sw_on) { if (sw_on < 0) sw_on = getenv("CON_STRWHO") != NULL; if (sw_on) str_who(c); }
    uint8_t *ram = c->ram; uint32_t a = (uint32_t)c->r[4], b = (uint32_t)c->r[5]; if (!STR_OK(a) || !STR_OK(b) || stroff()) return 0;
    const uint8_t *p = ram + a, *q = ram + b; int x = p[0], y = q[0];
    if (x == y && x) { uint32_t u; while ((u = P32(p, 0)) == P32(q, 0) && !HASZ(u)) { p += 4; q += 4; } while ((x = *p++) == (y = *q++) && x) ; }
    const int64_t res = x - y; SCHK(f_003044fc_gen) c->r[2] = (uint64_t)res; return 1;
}
int hle_strcasecmp(R5900 *c) {
    uint8_t *ram = c->ram; uint32_t a = (uint32_t)c->r[4], b = (uint32_t)c->r[5]; if (!STR_OK(a) || !STR_OK(b) || stroff()) return 0;
    const uint8_t *p = ram + a, *q = ram + b, *t = ram + 0x47e1f1; int x, y;
#define LOW(v) ((v) + ((v) < 0x80 && (t[v] & 1) ? 0x20 : 0))
    do { x = *p++; y = *q++; if ((x | y) & 0x80) return 0; if (x != y) { x = LOW(x); y = LOW(y); if (x != y) break; } } while (x);
    const int64_t res = x - y; SCHK(f_00304168_gen) c->r[2] = (uint64_t)res; return 1;
}
int hle_strlen(R5900 *c) {
    uint8_t *ram = c->ram; uint32_t a = (uint32_t)c->r[4]; if (!STR_OK(a) || stroff()) return 0;
    const uint8_t *p = ram + a; uint32_t u; while (u = P32(p, 0), !HASZ(u)) p += 4; while (*p) p++;
    const int64_t res = (int64_t)(p - ram) - (int64_t)a; SCHK(f_00304cfc_gen) c->r[2] = (uint64_t)res; return 1;
}
int hle_strrchr(R5900 *c) {
    uint8_t *ram = c->ram; uint32_t a = (uint32_t)c->r[4]; const uint8_t ch = (uint8_t)c->r[5]; if (!STR_OK(a) || stroff()) return 0;
    const uint8_t *p = ram + a, *l = NULL; for (; *p; p++) if (*p == ch) l = p;
    if (!ch) l = p; const int64_t res = l ? (int64_t)(int32_t)(uint32_t)(l - ram) : 0; SCHK(f_003052d8_gen) c->r[2] = (uint64_t)res; return 1;
}

/* item::create looks its name up in one of two tables (732 made-up items, 428 plain ones: 64-byte rows, the name's address first, 0 ends it),
   a strcmp a row, then tries up to 42 sscanf patterns on each "+property". A monster that dies rolls its treasure this way: 20-40 ms on the
   Vita in one frame (23 Dec, "lags when enemies register damage"). The row now comes from an index; the walk starts there and compares once
   more (tools/hle_patch.py puts this in front of both walks). 0: not in the index, the whole walk. CON_NOITEMIX=1: the old way. */
uint32_t ee_item_row(R5900 *c, uint32_t table, uint32_t name) {
    static uint16_t ix[4096]; static int st; const uint8_t *ram = c->ram; it_made++;
    static const uint32_t tab[2] = {0x31fbe0, 0x32b320};
    if (st < 0 || !STR_OK(name)) return 0;
#define IHASH(p) ({ uint32_t h_ = 2166136261u; for (const uint8_t *s_ = (p); *s_; s_++) h_ = (h_ ^ *s_) * 16777619u; (h_ ^ h_ >> 15) & 4095; })
    if (!st) { st = 1; if (getenv("CON_NOITEMIX")) { st = -1; return 0; }
        for (int t = 0; t < 2; t++) for (uint32_t i = 0, a; i < 1500 && (a = R32(tab[t] + 64 * i)); i++) { if (!STR_OK(a)) { st = -1; return 0; }
            uint32_t h = (IHASH(ram + a) + 2048u * t) & 4095; while (ix[h]) h = (h + 1) & 4095; ix[h] = (uint16_t)((i + 1) | (unsigned)t << 15); } }
    int t = table == tab[1]; if (table != tab[t]) return 0;
    uint32_t r = 0; for (uint32_t h = (IHASH(ram + name) + 2048u * t) & 4095; ix[h]; h = (h + 1) & 4095) if (ix[h] >> 15 == t) {
        uint32_t i = (ix[h] & 0x7fffu) - 1, a = R32(table + 64 * i); if (STR_OK(a) && !strcmp((const char *)ram + a, (const char *)ram + name)) { r = i; break; } }
    if (__builtin_expect(chk_n != 0, 0)) { uint32_t i = 0, a; static unsigned n, bad; while ((a = R32(table + 64 * i)) && strcmp((const char *)ram + a, (const char *)ram + name)) i++;
        if (a ? i != r : r != 0) if (bad++ < 20) fprintf(stderr, "[hldcheck] item '%.60s': row %u, native %u\n", ram + name, i, r); if (++n % 50 == 0) fprintf(stderr, "[hldcheck] %u items looked up, %u differ\n", n, bad); }
    return r;
}
/* sscanf for the formats made of plain characters and %d (nearly all of the game's); the rest by the game's own. As newlib does it: a text that
   ends before the first number gives -1, one that differs the numbers read so far */
int hle_sscanf(R5900 *c) {
    uint8_t *ram = c->ram; const uint32_t a = (uint32_t)c->r[4], b = (uint32_t)c->r[5]; it_scan++; if (!STR_OK(a) || !STR_OK(b) || stroff()) return 0;
    const uint8_t *p = ram + a, *f = ram + b; int32_t v[6]; int n = 0, want = 0;
    for (const uint8_t *q = f; *q; q++) { if (*q == '%') { if (*++q != 'd' || ++want > 6) return 0; if (!STR_OK((uint32_t)c->r[5 + want])) return 0; } else if (*q <= ' ' || *q >= 0x7f) return 0; }
    int64_t res = -2;
    for (; *f; f++) {
        if (*f != '%') { if (!*p) { res = n ? n : -1; break; } if (*p != *f) { res = n; break; } p++; continue; }
        f++; while (*p == ' ' || (*p >= 9 && *p <= 13)) p++; if (!*p) { res = n ? n : -1; break; }
        int neg = *p == '-'; if (neg || *p == '+') p++; int32_t x = 0; int k = 0; while (*p >= '0' && *p <= '9') { if (++k > 9) return 0; x = x * 10 + (*p++ - '0'); }
        if (!k) { res = n; break; } v[n++] = neg ? -x : x; }
    if (res == -2) res = n;
    if (__builtin_expect(chk_n != 0, 0)) { uint32_t o[6]; uint64_t sv[8]; static unsigned m, bad; for (int i = 0; i < 8; i++) sv[i] = c->r[4 + i]; f_00303f50_gen(c); int64_t r = (int64_t)c->r[2]; int e = r != res;
        for (int i = 0; i < 8; i++) c->r[4 + i] = sv[i]; for (int i = 0; i < n; i++) { o[i] = R32((uint32_t)sv[2 + i]); e |= o[i] != (uint32_t)v[i]; }
        if (e && bad++ < 20) fprintf(stderr, "[hldcheck] sscanf '%.40s' '%.40s': %lld, native %lld\n", ram + a, ram + b, (long long)r, (long long)res); if (++m % 2000 == 0) fprintf(stderr, "[hldcheck] %u sscanf calls, %u differ\n", m, bad); }
    for (int i = 0; i < n; i++) W32((uint32_t)c->r[6 + i], (uint32_t)v[i]);
    c->r[2] = (uint64_t)res; return 1;
}

/* ---- drawObjectsTask: every object in sight draws itself ---- */
/* The objects hang in a grid of 120 x 120 cells (lists); the grid is halved until a part is out of sight, wholly in sight or one cell.
   The original makes its list iterator (which hangs in the list itself while it goes along it) twice for each cell seen, though nearly
   all are empty: here only for a list with something in it. */
void ee_call(R5900 *c, uint32_t addr);
static uint32_t it_skip(const uint8_t *ram, uint32_t n, uint32_t fl) { for (uint32_t o; n && (!(o = R32(n + 12)) || (R32(o + 12) & fl)); n = R32(n)) ; return n; }
static uint32_t it_set(uint8_t *ram, uint32_t it, uint32_t n) {                 /* the iterator goes in behind node n */
    uint8_t *i = ram + it; if (!n) { P32(i, 0) = 0; P32(i, 4) = 0; return 0; }
    uint32_t x = R32(n); P32(i, 4) = n; P32(i, 0) = x; if (x) W32(x + 4, it); W32(n, it); return n;
}
static uint32_t it_new(uint8_t *ram, uint32_t it, uint32_t head, uint32_t fl) { P32(ram, it + 20) = fl; uint32_t n = it_set(ram, it, it_skip(ram, R32(head), fl)); P32(ram, it + 12) = 0; return n; }
static uint32_t it_next(uint8_t *ram, uint32_t it) {
    uint32_t x = R32(it), n = it_skip(ram, x, R32(it + 20)), b = R32(it + 4); if (x) W32(x + 4, b); W32(b, x); return it_set(ram, it, n);
}
static void it_end(uint8_t *ram, uint32_t it) { uint32_t x = R32(it), b = R32(it + 4); if (x) W32(x + 4, b); if (b) W32(b, x); }
static inline int room(const uint8_t *ram) { return (int32_t)R32(GP - 13704) - ((int32_t)(R32(GLISTP) - R32(GP - 13612)) >> 3) >= 3000; }
static void obj_draw(R5900 *c, uint32_t node) { const uint8_t *ram = c->ram; uint32_t o = R32(node + 12), vt = R32(o + 72); c->r[4] = SX(o + (uint32_t)RS16(vt + 40)); ee_call(c, R32(vt + 44)); }
static void obj_box(const uint8_t *ram, uint32_t o, float *b) {
    float x = RF(o + 16), y = RF(o + 20), z = RF(o + 24), r = (float)(int)R8(o + 40), h = (float)(int)R8(o + 41); b[0] = x - r; b[1] = x + r; b[2] = y - r; b[3] = y + r; b[4] = z; b[5] = z + h;
}
typedef struct { Planes P, N; uint32_t raw[(96 + 18 + 2) / 2]; } Sight;         /* the planes, and what they were made from: an object's drawing could change them */
static int sight(Sight *v, const uint8_t *ram, int first) {
    if (!first && !memcmp(v->raw, ram + 0x37eea0, 96) && !memcmp(v->raw + 24, ram + 0x6eb9f8, 96)) return 1;
    memcpy(v->raw, ram + 0x37eea0, 96); memcpy(v->raw + 24, ram + 0x6eb9f8, 96);
    return planes_set(&v->P, ram, 0x37eea0, 0x6ec790) && planes_set(&v->N, ram, 0x6eb9f8, 0x6ec7a8);
}
static int n_objs(R5900 *c) {
    uint8_t *ram = c->ram; const uint32_t sp0 = (uint32_t)c->r[29], sp = sp0 - 0x350, it = sp + 0x1d0; if (!okp(sp)) return 0;
    if (!RS8(GP - 16168)) return 1;                                             /* objectDrawEnable */
    Sight V; if (!sight(&V, ram, 1)) return 0;
    c->r[29] = SX(sp); struct { uint32_t m; int16_t x0, y0, x1, y1; } st[64]; int n = 1; st[0].m = 0x8000; st[0].x0 = st[0].y0 = 0; st[0].x1 = st[0].y1 = 0x77; const float top = RF(0x37ee88);
    while (n > 0) {
        n--; uint32_t m = st[n].m; const int x0 = st[n].x0, y0 = st[n].y0, x1 = st[n].x1, y1 = st[n].y1; EE_POLL(c);
        if (m != 0x803f) {
            float b[6] = {(float)(x0 * 256 - 0x3c60), (float)(x1 * 256 - 0x3aa0), (float)(y0 * 256 - 0x3c60), (float)(y1 * 256 - 0x3aa0), top - 840.0f, top};
            if (!(m = clip_box(&V.P, b, m))) continue; }
        if (x0 < x1 || y0 < y1) {
            st[n].m = m; st[n + 1] = st[n]; st[n + 1].x0 = (int16_t)x0; st[n + 1].y0 = (int16_t)y0; st[n + 1].x1 = (int16_t)x1; st[n + 1].y1 = (int16_t)y1;
            if (y1 - y0 < x1 - x0) { int h = (x0 + x1) >> 1; st[n].x1 = (int16_t)h; st[n + 1].x0 = (int16_t)(h + 1); } else { int h = (y0 + y1) >> 1; st[n].y1 = (int16_t)h; st[n + 1].y0 = (int16_t)(h + 1); }
            n += 2; continue; }
        const uint32_t cell = (uint32_t)(y0 * 120 + x0) * 4, fl = R32(GP - 16176);
        if (m == 0x803f) W8(GP - 14708, 0);                                     /* modelClippingOn */
        for (int g = 0; g < 2; g++) {                                           /* the objects, then the ghosts */
            const uint32_t head = (g ? 0x50a1c0u : 0x4fc0c0u) + cell; if (!R32(head)) continue;
            for (uint32_t nd = it_new(ram, it, head, g ? R32(GP - 16176) : fl); nd; nd = it_next(ram, it)) {
                const uint32_t o = R32(nd + 12); if (R32(o + 12) & 2) continue;
                if (m != 0x803f) {
                    float b[6]; obj_box(ram, o, b); uint32_t k = clip_box(&V.P, b, m); if (!k) continue;
                    if (!room(ram)) { it_end(ram, it); goto out; }
                    if (!g) W8(GP - 14708, clip_near(&V.N, b, k) != 0x803f);
                } else if (!room(ram)) { it_end(ram, it); goto out; }
                obj_draw(c, nd); if (!sight(&V, ram, 0)) { fprintf(stderr, "[hld] odd planes\n"); it_end(ram, it); goto out; }
            }
            it_end(ram, it);
        }
    }
    W8(GP - 14708, 1);
    for (uint32_t nd = it_new(ram, it, 0x486888, R32(GP - 16176)); nd; nd = it_next(ram, it)) { if (!room(ram)) { it_end(ram, it); goto out; } obj_draw(c, nd); }
    it_end(ram, it); W8(GP - 14708, 0);
out: c->r[29] = SX(sp0); return 1;
}
HOOK(F_OBJS, hle_drawObjectsTask, f_0013f930_gen, n_objs)

/* ---- matMul: out = A B, row by row; w: floats a row of B and out, aw: of A, rows: of A; tr: the last row adds B's own fourth */
static int mat(R5900 *c, int w, int aw, int rows, int tr) {
#ifdef NEON
    uint8_t *ram = c->ram; const uint32_t o = (uint32_t)c->r[4], a = (uint32_t)c->r[5], b = (uint32_t)c->r[6]; if (!okp(o) || !okp(a) || !okp(b)) return 0;
    float32x4_t B[4], R[4]; const float *A = VF(ram + a); for (int i = 0; i < 4; i++) B[i] = i < 3 || aw == 4 || tr ? vld1q_f32(VF(ram + b + 4 * (uint32_t)(w * i))) : vdupq_n_f32(0);
    for (int i = 0; i < rows; i++, A += aw) {
        float32x4_t f = vaddq_f32(vmulq_n_f32(B[0], A[0]), vmulq_n_f32(B[1], A[1])); f = vaddq_f32(f, vmulq_n_f32(B[2], A[2]));
        if (aw == 4) f = vaddq_f32(f, vmulq_n_f32(B[3], A[3])); else if (i == 3) f = vaddq_f32(f, B[3]);
        R[i] = f; }
    int n = rows; if (tr == 2) R[n++] = B[3];
    EE_PGC2(o, 4 * (uint32_t)(w * n)); float *d = VF(ram + o);
    if (w == 4) for (int i = 0; i < n; i++) vst1q_f32(d + 4 * i, R[i]);
    else for (int i = 0; i < n; i++) { vst1_f32(d + 3 * i, vget_low_f32(R[i])); vst1q_lane_f32(d + 3 * i + 2, R[i], 2); }
    c->r[2] = c->r[4]; return 1;
#else
    (void)c; (void)w; (void)aw; (void)rows; (void)tr; return 0;
#endif
}
static int n_m3333(R5900 *c) { return mat(c, 3, 3, 3, 0); }
static int n_m4444(R5900 *c) { return mat(c, 4, 4, 4, 0); }
static int n_m3334(R5900 *c) { return mat(c, 3, 3, 3, 2); }
static int n_m3444(R5900 *c) { return mat(c, 4, 3, 4, 1); }
static int n_m3434(R5900 *c) { return mat(c, 3, 3, 4, 1); }
HOOK(F_MAT, hle_matMul3333, f_00159150_gen, n_m3333)
HOOK(F_MAT, hle_matMul4444, f_00159220_gen, n_m4444)
HOOK(F_MAT, hle_matMul3334, f_00156230_gen, n_m3334)
HOOK(F_MAT, hle_matMul3444, f_00156348_gen, n_m3444)
HOOK(F_MAT, hle_matMul3434, f_001564b8_gen, n_m3434)

/* ---- memory */
/* memInit: the level's heap, filled with 0xa5 byte by byte (some 20 MB: ~0.4 s on the Vita), and its first header */
static int n_mem(R5900 *c) {
    uint8_t *ram = c->ram; uint32_t b = (uint32_t)c->r[4], n = (uint32_t)c->r[5];
    if (!okp(b) || n < 64 || n > EE_TOP - 0x100u - b || (int64_t)c->r[5] <= 0) return 0;
    for (uint32_t a = b & ~4095u; a < b + n; a += 4096) EE_PGC(a);
    memset(ram + b, 0xa5, n);
    P16(ram + b, 0) = 0xabcd; P16(ram + b, 2) = 0; P32(ram + b, 4) = n - 28; P32(ram + b, 8) = 0; P32(ram + b, 12) = b; P32(ram + b, 16) = b;
    W32(GP - 4416, b); W32(GP - 4412, b); W32(GP - 16072, n - 28); W32(GP - 16068, n); W32(GP - 4420, 36); W32(GP - 16064, 0);
    c->r[2] = SX(n - 28); return 1;
}
HOOK(F_MEM, hle_memInit, f_001448e8_gen, n_mem)
/* engineFrameEnd's look at the 5120 bytes from 0x1fc0000 (the end of the stack, 0xa5 while unused): the index its loop starts at - its last
   byte if all are as they should be, else 0 as in the game, which then says so and stops (tools/hle_patch.py) */
uint32_t ee_stack_mark(R5900 *c) {
    const uint8_t *p = c->ram + 0x1fc0000u; uint32_t r = 0xa5a5a5a5u;
    for (int i = 0; i < 5120; i += 16) { uint32_t v[4]; memcpy(v, p + i, 16); r = r & v[0] & v[1] & v[2] & v[3]; if ((v[0] | v[1] | v[2] | v[3]) != 0xa5a5a5a5u) return 0; }
    return r == 0xa5a5a5a5u ? 5119 : 0;
}

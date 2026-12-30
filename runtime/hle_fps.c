/* The PC version's frame rate. The game computes in steps of 1/60 s and draws once a frame, one step a frame at 60 pictures a second, two at 30.
 * Above 60 its vblanks come at the rate that was asked for, a frame has a step only when 1/60 s of real time has gone, and what is drawn lies between the last
 * two steps: the camera's matrices and every object's place and direction are blended for the drawing and put back after it. So the game is never faster, only smoother.
 * Only while playing: menus, talks, films and online play stay at 60 (the consoles of a session have to compute the same frames).
 * CON_FPS=<n>: tests, instead of the settings' (0: no limit) */
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include <string.h>
#include "ee.h"
int hle_netLive(void);
/* Online the consoles go in step, so one that draws fewer than 30 pictures a second held everybody back: engineCalcSteps says 2 at the most, and 17 pictures of
 * two steps are 57% of the game's speed. Every use of it in a session (the buttons noted, the steps computed, the own hero ahead of them) is a loop over that number,
 * and the sums are compared by step: so up to four there. CON_NETSTEPS=2: the original's limit */
static int net_steps(R5900 *c) {
    static int m = -1; if (m < 0) { m = getenv("CON_NETSTEPS") ? atoi(getenv("CON_NETSTEPS")) : 4; if (m > 8) m = 8; }
    uint32_t gp = (uint32_t)c->r[28]; if (m <= 2 || !hle_netLive() || ee_rd32(c, gp - 13840)) return 0;
    int n = (int)ee_rd32(c, gp - 4024); c->r[2] = n < 1 ? 1 : n > m ? m : n; return 1;
}
#ifdef __vita__
int hle_aiSteps(R5900 *c) { return net_steps(c); } int hle_runTasks(R5900 *c) { (void)c; return 0; } int hle_stepOnly(R5900 *c) { (void)c; return 0; } uint32_t ee_blink(uint32_t frame) { return frame; }
#else
#include "pc.h"
extern unsigned long long hw_frames; extern uint64_t k_now_ns(void); extern uint64_t hw_period; int hle_netLive(void);
#define STEP 16683350ull                                  /* the PS2's 59.94 Hz */
int pc_hi, pc_nostep;                                     /* above 60; this frame has no step (iop.c: then no new buttons either, their edges would be lost) */
static uint64_t last; static int first; static unsigned n_fr, n_st, n_all, n_obj; static uint64_t t_rep; static int n_now; static uint32_t n_steps;
int pc_fps(void) { static int e = -2; if (e == -2) e = getenv("CON_FPS") ? atoi(getenv("CON_FPS")) : -1; return e >= 0 ? e : pc_cfg.fps; }

/* at the end of every frame (hle_fps30); 1: the game's 30 a second mode */
int fps_frame(R5900 *c) {
    int cap = pc_fps(), hi = (cap == 0 || cap > 60) && pc_play && !hle_netLive(); uint64_t now = k_now_ns();
    if (hi != pc_hi) { pc_hi = hi; first = 1; pc_nostep = 0; }
    hw_period = !hi ? STEP : cap == 0 ? 1000000 : 1000000000ull / (unsigned)cap;
    static int bf = -1; if (bf < 0) bf = getenv("CON_FASTBOOT") ? atoi(getenv("CON_FASTBOOT")) : 0; if (bf && hw_frames < (unsigned)bf) hw_period = STEP / 2;      /* tests: the way to the first level twice as fast */
    n_fr++; if (now - t_rep > 5000000000ull) { if (t_rep && getenv("CON_FPSLOG")) fprintf(stderr, "[fps] %.1f pictures and %.1f steps a second, cap %d, %s, %u objects\n", n_fr * 1e9 / (now - t_rep), (hi ? n_st : 0) * 1e9 / (now - t_rep), cap, hi ? "blended" : "the game's own", n_obj); t_rep = now; n_fr = n_st = 0; }
    return cap == 30;
}
static int pc_nostep_was; static uint8_t keep[32];
int hle_aiSteps(R5900 *c) {
    if (net_steps(c)) return 1;
    if ((uint32_t)c->r[31] != 0x002cf834u) return 0;      /* gameLoop's call only */
    pc_nostep = 0; if (!pc_hi) { pc_nostep_was = 0; return 0; }
    uint64_t now = k_now_ns(); int n = 0;
    if (first) { last = now; n = 1; }
    while (now - last >= STEP) { last += STEP; n++; }
    if (n > 2) { n = 2; last = now; }                       /* a long stop (loading): not made up for */
    if (pc_nostep_was) memcpy(c->ram + 0x4447a8, keep, 32);      /* gameLoop's own fades after a frame without a step */
    pc_nostep = !n; n_now = n; n_steps += n; n_st += n; pc_nostep_was = pc_nostep; if (!n) memcpy(keep, c->ram + 0x4447a8, 32); c->r[2] = n; return 1;
}
/* ---- the last step's state */
#define NO 4096
#define VW 0x37ee80u
#define VN 160                                            /* words: the eye, the view matrices and what is made of them (worldSetViewMatricies) */
typedef struct { uint32_t o, vt; float p[3]; int16_t yaw; } Ob;
static Ob ob[NO]; static uint16_t hs[8192]; static int nob; static float vw[VN]; static int have;
static struct { uint32_t a, was, put; } un[NO * 4 + VN]; static int nun;
static inline float F(const uint8_t *r, uint32_t a) { float f; memcpy(&f, r + a, 4); return f; }
static inline uint32_t U(const uint8_t *r, uint32_t a) { uint32_t u; memcpy(&u, r + a, 4); return u; }
#define EACH(r, o) for (uint32_t g_ = 0; g_ < 120 * 120; g_++) for (uint32_t e_ = U(r, 0x4fc0c0 + 4 * g_), k_ = 0, o; e_ && e_ < 0x01ffff00u && k_ < 400 && ((o = U(r, e_ + 12)), 1); e_ = U(r, e_), k_++) if (o && o < 0x01ffff00u)
static void snap(R5900 *c) {
    const uint8_t *r = c->ram; nob = 0; memset(hs, 0, sizeof hs);
    EACH(r, o) { if (nob >= NO - 1) break; unsigned h = (o >> 4) * 2654435761u >> 19; int dup = 0; while (hs[h]) { if (ob[hs[h] - 1].o == o) { dup = 1; break; } h = (h + 1) & 8191; } if (dup) continue;
        Ob *b = &ob[nob++]; hs[h] = (uint16_t)nob; b->o = o; b->vt = U(r, o + 72); memcpy(b->p, r + o + 16, 12); memcpy(&b->yaw, r + o + 56, 2); }
    memcpy(vw, r + VW, sizeof vw); have = 1;
}
static void put(R5900 *c, uint32_t a, uint32_t v) { un[nun].a = a; un[nun].was = U(c->ram, a); un[nun++].put = v; memcpy(c->ram + a, &v, 4); }
static void putf(R5900 *c, uint32_t a, float f) { uint32_t v; memcpy(&v, &f, 4); put(c, a, v); }
static void blend(R5900 *c, float t) {
    const uint8_t *r = c->ram; nun = 0; float d0 = 0; for (int i = 0; i < 3; i++) d0 += fabsf(F(r, VW + 4 * i) - vw[i]);
    if (!(d0 < 200)) return;                                /* the camera is somewhere else: a cut */
    for (int i = 0; i < VN; i++) { float a = vw[i], b = F(r, VW + 4 * i); if (a != b && fabsf(a) < 1e9f && fabsf(b) < 1e9f && (a == 0 || fabsf(a) > 1e-20f) && (b == 0 || fabsf(b) > 1e-20f)) putf(c, VW + 4 * i, a + (b - a) * t); }
    n_obj = 0;
    for (int i = 0; i < nob; i++) { Ob *b = &ob[i]; uint32_t o = b->o; if (U(r, o + 72) != b->vt) continue;
        float q[3]; memcpy(q, r + o + 16, 12); int16_t y; memcpy(&y, r + o + 56, 2); float dx = q[0] - b->p[0], dy = q[1] - b->p[1], dz = q[2] - b->p[2]; int dw = (int16_t)(y - b->yaw);
        if (fabsf(dx) + fabsf(dy) + fabsf(dz) > 150) continue;       /* put somewhere else */
        if (dx || dy || dz) { n_obj++; putf(c, o + 16, b->p[0] + dx * t); putf(c, o + 20, b->p[1] + dy * t); putf(c, o + 24, b->p[2] + dz * t); }
        if (dw && abs(dw) < 0x3000) { uint32_t w = U(r, o + 56); put(c, o + 56, (w & 0xffff0000u) | (uint16_t)(b->yaw + (int)(dw * t))); } }
}
static void unblend(R5900 *c) { while (nun) { nun--; if (U(c->ram, un[nun].a) == un[nun].put) memcpy(c->ram + un[nun].a, &un[nun].was, 4); } }      /* what the drawing itself changed stays */
void f_00191770_gen(R5900 *c);
/* what goes on by a step with every drawing, not with time: put back when the frame had no step (found with CON_FPSDIFF) */
static const uint32_t per_draw[] = {0x483ebc /* the automap's arrow */, 0x40e20c};
/* the frame counter where something blinks by it (tools/hle_patch.py: HUDDrawFrame): in steps */
uint32_t ee_blink(uint32_t frame) { return pc_hi ? n_steps : frame; }
/* sound and music count frames for their fades: only with a step */
int hle_stepOnly(R5900 *c) { (void)c; return pc_hi && pc_nostep; }
/* the world's own animations (hle_draw.c): how many steps to go on by */
int pc_anim_steps(void) { return pc_hi ? n_now : 1; }
static uint8_t *dbg_a;
int hle_runTasks(R5900 *c) {                                /* (tasks without these flags, with one of these): 1, -1 a step; 0, 1 the drawing */
    if (!pc_hi) return 0;
    int no = (int)c->r[4], yes = (int)c->r[5];
    if (no == 1 && yes == -1) { if (!pc_nostep) snap(c); first = 0; return 0; }
    if (no != 0 || yes != 1 || !have || first) return 0;
    uint64_t now = k_now_ns(); float t = (float)(now - last) / STEP; blend(c, t > 1 ? 1 : t); n_all++;
    static int dn = -1; if (dn < 0) dn = getenv("CON_FPSDIFF") ? atoi(getenv("CON_FPSDIFF")) : 0;      /* CON_FPSDIFF=<n>: what the drawing of the n-th frame without a step (and 11 more) changes in the game's memory */
    static int dl = 12; int dd = dn && pc_nostep && n_all >= (unsigned)dn && dl > 0; dl -= dd; if (dd) { if (!dbg_a) dbg_a = malloc(0x2000000); memcpy(dbg_a, c->ram, 0x2000000); }
    uint32_t pd[8]; for (unsigned i = 0; i < sizeof per_draw / 4; i++) pd[i] = U(c->ram, per_draw[i]);
    f_00191770_gen(c);
    if (pc_nostep) for (unsigned i = 0; i < sizeof per_draw / 4; i++) memcpy(c->ram + per_draw[i], &pd[i], 4);
    if (dd) { static FILE *f; if (!f) f = fopen("fpsdiff.txt", "w"); for (uint32_t a = 0; a < 0x2000000; a += 4) if (U(c->ram, a) != U(dbg_a, a)) fprintf(f, "%u %07x %08x %08x\n", n_all, a, U(dbg_a, a), U(c->ram, a)); fflush(f); }
    unblend(c); return 1;
}
#endif

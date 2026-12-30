/*
 * SPU2 stand-in: the sound chip as libsd sees it.
 *
 * 2 cores x 24 voices playing SPU ADPCM out of 2 MB of sound RAM, with ADSR envelopes, pitch,
 * per-voice volumes, the core mixers (core 0's output feeds core 1, core 1 is the final output)
 * and the transfer of sample data from IOP memory. The game talks to it through libsd calls:
 * sceSdRemote RPCs from the EE (iop.c) and the stream module HELLO.IRX running on the IOP
 * interpreter (iop_cpu.c). Reverb is not emulated yet: the effect send is dropped.
 *
 * A mixer thread makes 48 kHz stereo and hands it to the platform's audio output
 * (plat_audio_*), which paces it; without one it paces itself on the clock. Everything that
 * touches SPU or IOP-module state holds audio_lock.
 *
 * Addresses are bytes, as libsd gives them. Volumes in voice/master registers use the
 * hardware format: bit 15 clear = fixed volume (bits 14-0, signed, half scale).
 */
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define SPU_RAM 0x200000u
#define RATE 48000

pthread_mutex_t audio_lock = PTHREAD_MUTEX_INITIALIZER;
#include <time.h>
#include <unistd.h>
static uint64_t now_ns_(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000ull + t.tv_nsec; }
uint64_t audio_wait_ns, audio_waits, audio_calls;   /* the EE's waits for audio_lock (audio_lock_ee) */
int audio_tag; static volatile int audio_ee_want;   /* the game thread waits for the lock: the mixer gives it up between chunks */
void audio_lock_ee(void) {
    if (pthread_mutex_trylock(&audio_lock) == 0) { audio_calls++; return; }
    uint64_t t = now_ns_(); __atomic_store_n(&audio_ee_want, 1, __ATOMIC_SEQ_CST); pthread_mutex_lock(&audio_lock); __atomic_store_n(&audio_ee_want, 0, __ATOMIC_SEQ_CST);
    uint64_t t1 = now_ns_(); audio_wait_ns += t1 - t; audio_waits++; audio_calls++;
    static uint64_t last; if (t1 - last > 5000000000ull) { if (last) fprintf(stderr, "[audio] the EE waited for the mixer %.1f ms in %llu of %llu calls\n", audio_wait_ns / 1e6, (unsigned long long)audio_waits, (unsigned long long)audio_calls); last = t1; audio_wait_ns = audio_waits = audio_calls = 0; }
}
static uint8_t spu_ram[SPU_RAM];
static uint32_t half_wr[64], half_rd[64];  /* debug: stream ring halves (0x5010 + 2 KB units) written / played */
int spu_log;
#define SLOG(...) do { if (spu_log) fprintf(stderr, __VA_ARGS__); } while (0)
uint64_t spu_samples;                       /* samples mixed since start (IOP alarm clock) */

/* ---------------- envelopes (ADSR and volume sweep), after the PS1/PS2 hardware rules ---------------- */
typedef struct { int rate, dec, exp; uint32_t counter; } Env;
static int env_tick(Env *e, int level, int lo, int hi) {
    if (e->rate >= 0x7f) return level;                  /* rate 127: frozen */
    int step = 7 - (e->rate & 3), inc = 0x8000;
    if (e->dec) step = ~step;
    if (e->rate < 44) step <<= 11 - (e->rate >> 2);
    else if (e->rate >= 48) inc >>= (e->rate >> 2) - 11;
    if (e->exp) {
        if (e->dec) step = (step * level) >> 15;
        else if (level >= 0x6000) {
            if (e->rate < 40) step >>= 2;
            else if (e->rate >= 44) inc >>= 2;
            else { step >>= 1; inc >>= 1; }
        }
    }
    e->counter += inc;
    if (!(e->counter & 0x8000)) return level;
    e->counter = 0;
    level += step;
    return level < lo ? lo : level > hi ? hi : level;
}

enum { PH_OFF, PH_ATTACK, PH_DECAY, PH_SUSTAIN, PH_RELEASE };
typedef struct {
    uint32_t ssa, lsa, nax, blk;            /* start, loop start, next block, block being played */
    int lsa_set;                            /* software set LSAX after key-on: ignore loop-start flags */
    uint16_t pitch, adsr1, adsr2, voll, volr;
    int16_t vcur[2]; Env vsw[2];            /* current volume (sweep mode) */
    int phase, env; Env eenv;
    uint32_t counter;                       /* 12-bit fraction between decoded samples */
    int16_t hist[2], dec[28], last[4];
    int pos, flags;
} Voice;

typedef struct {
    Voice v[24];
    uint32_t endx, vmixl, vmixr, vmixel, vmixer, pmon, non;
    uint16_t mmix, mvol[2], evol[2], avol[2], bvol[2], attr;
    int16_t mcur[2]; Env msw[2];
    uint32_t esa, eea, tsa, irqa;
} Core;
static Core core[2];

static const int filt[5][2] = {{0, 0}, {60, 0}, {115, -52}, {98, -55}, {122, -60}};

static void decode_block(Voice *v) {
    const uint8_t *b = spu_ram + (v->nax & (SPU_RAM - 16));
    v->blk = v->nax & (SPU_RAM - 16);
    if (spu_log && v->blk >= 0x5010 && v->blk < 0xd010 && ((v->blk - 0x5010) & 2047) == 0) {
        static int stale, tot; int h = (v->blk - 0x5010) >> 11;
        tot++; if (half_wr[h] == half_rd[h]) stale++;
        half_rd[h] = half_wr[h];
        if (tot % 200 == 0) fprintf(stderr, "[spu] stream halves played %d, stale %d\n", tot, stale);
    }
    int shift = b[0] & 15, f = (b[0] >> 4) & 7;
    if (spu_log) { static unsigned long long nb[48], bad[48], t; int id = v >= core[1].v ? 24 + (int)(v - core[1].v) : (int)(v - core[0].v);
        nb[id]++; if (shift > 12 || (b[0] >> 4) > 4) bad[id]++;
        if (++t % 200000 == 0) { fprintf(stderr, "[spu] bad headers:"); for (int i = 0; i < 48; i++) if (nb[i]) fprintf(stderr, " %d:%llu/%llu", i, bad[i], nb[i]); fprintf(stderr, "\n"); } }
    if (shift > 12) shift = 9;
    if (f > 4) f = 4;
    v->flags = b[1];
    if ((v->flags & 4) && !v->lsa_set) v->lsa = v->blk;
    int h0 = v->hist[0], h1 = v->hist[1];
    for (int i = 0; i < 28; i++) {
        int n = (b[2 + i / 2] >> ((i & 1) * 4)) & 15;
        int s = (int16_t)(n << 12) >> shift;
        s += (h0 * filt[f][0] + h1 * filt[f][1] + 32) >> 6;
        s = s < -32768 ? -32768 : s > 32767 ? 32767 : s;
        v->dec[i] = (int16_t)s; h1 = h0; h0 = s;
    }
    v->hist[0] = (int16_t)h0; v->hist[1] = (int16_t)h1;
    v->pos = 0;
}

/* block finished: follow the loop flags */
static void next_block(Core *c, int vi) {
    Voice *v = &c->v[vi];
    if (v->flags & 1) {
        c->endx |= 1u << vi;
        v->nax = v->lsa;
        if (!(v->flags & 2)) { v->phase = PH_OFF; v->env = 0; }   /* end without repeat: release and mute */
    } else v->nax = v->blk + 16;
    decode_block(v);
}

static void key_on(Core *c, int vi) {
    Voice *v = &c->v[vi];
    v->nax = v->ssa; v->lsa_set = 0;
    v->hist[0] = v->hist[1] = 0; memset(v->last, 0, sizeof v->last);
    v->counter = 0; v->env = 0; v->phase = PH_ATTACK; v->eenv.counter = 0;
    c->endx &= ~(1u << vi);
    decode_block(v);
}
static void key_off(Core *c, int vi) { Voice *v = &c->v[vi]; if (v->phase != PH_OFF) { v->phase = PH_RELEASE; v->eenv.counter = 0; } }

static void adsr_step(Voice *v) {
    Env *e = &v->eenv;
    switch (v->phase) {
    case PH_ATTACK:
        e->rate = (v->adsr1 >> 8) & 0x7f; e->dec = 0; e->exp = v->adsr1 >> 15;
        v->env = env_tick(e, v->env, 0, 0x7fff);
        if (v->env >= 0x7fff) { v->phase = PH_DECAY; e->counter = 0; }
        break;
    case PH_DECAY: {
        e->rate = ((v->adsr1 >> 4) & 15) << 2; e->dec = 1; e->exp = 1;
        v->env = env_tick(e, v->env, 0, 0x7fff);
        int sl = ((v->adsr1 & 15) + 1) * 0x800;
        if (v->env <= sl) { v->phase = PH_SUSTAIN; e->counter = 0; }
        break;
    }
    case PH_SUSTAIN:
        e->rate = (v->adsr2 >> 6) & 0x7f; e->dec = (v->adsr2 >> 14) & 1; e->exp = v->adsr2 >> 15;
        v->env = env_tick(e, v->env, 0, 0x7fff);
        break;
    case PH_RELEASE:
        e->rate = (v->adsr2 & 31) << 2; e->dec = 1; e->exp = (v->adsr2 >> 5) & 1;
        v->env = env_tick(e, v->env, 0, 0x7fff);
        if (v->env <= 0) { v->env = 0; v->phase = PH_OFF; }
        break;
    }
}

/* volume register (fixed or sweep) -> current value */
static int vol_step(uint16_t reg, int16_t *cur, Env *e) {
    if (!(reg & 0x8000)) return *cur = (int16_t)(reg << 1);
    e->rate = reg & 0x7f; e->dec = (reg >> 13) & 1; e->exp = (reg >> 14) & 1;
    int lvl = *cur < 0 ? -*cur : *cur;
    lvl = env_tick(e, lvl, 0, 0x7fff);
    return *cur = (int16_t)lvl;
}

static inline int interp(const int16_t *p, uint32_t frac) {   /* cubic between p[1] and p[2] */
    int t = (int)frac;                                        /* 0..4095 */
    int a = p[0], b = p[1], c = p[2], d = p[3];
    int64_t c0 = b, c1 = (c - a) / 2, c2 = a - (5 * b) / 2 + 2 * c - d / 2, c3 = (d - a) / 2 + (3 * (b - c)) / 2;
    int64_t r = ((((c3 * t >> 12) + c2) * t >> 12) + c1) * t >> 12;
    r += c0;
    return r < -32768 ? -32768 : r > 32767 ? 32767 : (int)r;
}

static inline int clamp16(int x) { return x < -32768 ? -32768 : x > 32767 ? 32767 : x; }

/* one output sample of a core: dry L/R (wet send dropped) */
static void core_mix(Core *c, int *ol, int *orr) {
    int dl = 0, dr = 0;
    for (int vi = 0; vi < 24; vi++) {
        Voice *v = &c->v[vi];
        if (v->phase == PH_OFF) { vol_step(v->voll, &v->vcur[0], &v->vsw[0]); vol_step(v->volr, &v->vcur[1], &v->vsw[1]); continue; }
        uint32_t p = v->pitch > 0x3fff ? 0x3fff : v->pitch;
        v->counter += p;
        while (v->counter >= 0x1000) {
            v->counter -= 0x1000;
            v->last[0] = v->last[1]; v->last[1] = v->last[2]; v->last[2] = v->last[3];
            v->last[3] = v->dec[v->pos];
            if (++v->pos >= 28) { next_block(c, vi); if (v->phase == PH_OFF) break; }
        }
        if (v->phase == PH_OFF) continue;
        int s = interp(v->last, v->counter);
        adsr_step(v);
        s = (s * v->env) >> 15;
        int l = (s * vol_step(v->voll, &v->vcur[0], &v->vsw[0])) >> 15;
        int r = (s * vol_step(v->volr, &v->vcur[1], &v->vsw[1])) >> 15;
        if (c->vmixl >> vi & 1) dl += l;
        if (c->vmixr >> vi & 1) dr += r;
    }
    *ol = clamp16(dl); *orr = clamp16(dr);
}

static void mix(int16_t *out, int n) {
    for (int i = 0; i < n; i++) {
        int l0, r0, l1, r1;
        Core *c0 = &core[0], *c1 = &core[1];
        core_mix(c0, &l0, &r0);
        int a = (c0->mmix & 0x800) ? l0 : 0, b = (c0->mmix & 0x400) ? r0 : 0;
        a = (a * vol_step(c0->mvol[0], &c0->mcur[0], &c0->msw[0])) >> 15;
        b = (b * vol_step(c0->mvol[1], &c0->mcur[1], &c0->msw[1])) >> 15;
        if (c0->attr & 0x40) a = b = 0;                      /* mute */
        core_mix(c1, &l1, &r1);
        int x = (c1->mmix & 0x800) ? l1 : 0, y = (c1->mmix & 0x400) ? r1 : 0;
        if (c1->mmix & 0x8) x += (a * (int16_t)c1->avol[0]) >> 15;     /* core 0 output (external input) */
        if (c1->mmix & 0x4) y += (b * (int16_t)c1->avol[1]) >> 15;
        x = (clamp16(x) * vol_step(c1->mvol[0], &c1->mcur[0], &c1->msw[0])) >> 15;
        y = (clamp16(y) * vol_step(c1->mvol[1], &c1->mcur[1], &c1->msw[1])) >> 15;
        if (c1->attr & 0x40) x = y = 0;
        out[2 * i] = (int16_t)clamp16(x); out[2 * i + 1] = (int16_t)clamp16(y);
    }
}

/* The same mix, a voice at a time over a whole chunk (22 Dec: the mixer took about a third of a core on the Vita, a sample at a
   time through all 48 voices). Nothing outside changes between two samples of a chunk, so the order makes no difference:
   the same as mix() above but for the rounding between two samples (tools/bench/mixcheck.c). CON_MIXOLD=1: the old one. */
#define CHUNK 32
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
#include <arm_neon.h>
#endif
/* The cubic of interp() as four weights a position, 256 positions between two samples (23 Dec: 8 ms a frame on the Vita with 21 voices; the
   32-bit steps of interp() cost ~25 cycles a sample, this ~5). The sum differs from interp() by the rounding only: tools/bench/mixcheck.c. */
static int16_t ctab[257][4];
static void ctab_init(void) {
    for (int k = 0; k <= 256; k++) { double t = k / 256.0, t2 = t * t, t3 = t2 * t, c[4] = {-t / 2 + t2 - t3 / 2, 1 - 2.5 * t2 + 1.5 * t3, t / 2 + 2 * t2 - 1.5 * t3, -t2 / 2 + t3 / 2}; int sum = 0;
        for (int i = 0; i < 4; i++) { double x = c[i] * 16384; ctab[k][i] = (int16_t)(x < 0 ? x - .5 : x + .5); sum += ctab[k][i]; } ctab[k][t < .5 ? 1 : 2] += (int16_t)(16384 - sum); }
}
/* n samples (a multiple of 8): sample i lies at w[(cnt + (i+1)*p) >> 12 ...], position the low 12 bits; times the envelope */
static void interp_run(const int16_t *w, uint32_t cnt, uint32_t p, const int16_t *restrict ev, int16_t *restrict o, int n) {
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
#define T4(c) vmull_s16(vld1_s16(w + ((c) >> 12)), vld1_s16(ctab[(((c) & 4095) + 8) >> 4]))
#define P2(a) vpadd_s32(vget_low_s32(a), vget_high_s32(a))
    for (int i = 0; i < n; i += 8) {
        uint32_t c0 = cnt + p, c1 = c0 + p, c2 = c1 + p, c3 = c2 + p; int32x4_t a = T4(c0), b = T4(c1), c = T4(c2), d = T4(c3);
        int32x4_t x = vcombine_s32(vpadd_s32(P2(a), P2(b)), vpadd_s32(P2(c), P2(d)));
        c0 = c3 + p; c1 = c0 + p; c2 = c1 + p; c3 = c2 + p; cnt = c3; a = T4(c0); b = T4(c1); c = T4(c2); d = T4(c3);
        int32x4_t y = vcombine_s32(vpadd_s32(P2(a), P2(b)), vpadd_s32(P2(c), P2(d)));
        vst1q_s16(o + i, vqdmulhq_s16(vcombine_s16(vqrshrn_n_s32(x, 14), vqrshrn_n_s32(y, 14)), vld1q_s16(ev + i)));
    }
#undef T4
#undef P2
#else
    for (int i = 0; i < n; i++) {
        cnt += p; const int16_t *q = w + (cnt >> 12), *c = ctab[((cnt & 4095) + 8) >> 4];
        o[i] = (int16_t)((clamp16((q[0] * c[0] + q[1] * c[1] + q[2] * c[2] + q[3] * c[3] + 8192) >> 14) * ev[i]) >> 15);
    }
#endif
}
/* ol[i] += (s[i] * l) >> 15, the same for the right side; n a multiple of 8, the volumes -32768 .. 32767 */
static void add_run(int *restrict ol, int *restrict orr, const int16_t *restrict s, int l, int r, int n) {
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
    const int16x4_t v = vset_lane_s16((int16_t)r, vdup_n_s16((int16_t)l), 1);
    for (int i = 0; i < n; i += 8) {
        int16x8_t x = vld1q_s16(s + i), a = vqdmulhq_lane_s16(x, v, 0), b = vqdmulhq_lane_s16(x, v, 1);
        int32x4_t l0 = vld1q_s32(ol + i), l1 = vld1q_s32(ol + i + 4), r0 = vld1q_s32(orr + i), r1 = vld1q_s32(orr + i + 4);
        vst1q_s32(ol + i, vaddw_s16(l0, vget_low_s16(a))); vst1q_s32(ol + i + 4, vaddw_s16(l1, vget_high_s16(a)));
        vst1q_s32(orr + i, vaddw_s16(r0, vget_low_s16(b))); vst1q_s32(orr + i + 4, vaddw_s16(r1, vget_high_s16(b)));
    }
#else
    for (int i = 0; i < n; i++) { ol[i] += (s[i] * l) >> 15; orr[i] += (s[i] * r) >> 15; }
#endif
}
/* volumes of one register for n samples: 1 = the same for all (in *one), 0 = written to o[] */
static inline int vol_run(uint16_t reg, int16_t *cur, Env *e, int *one, int *o, int n, int skip) {
    if (!(reg & 0x8000)) { *one = *cur = (int16_t)(reg << 1); return 1; }
    if ((reg & 0x7f) == 0x7f) { *one = vol_step(reg, cur, e); return 1; }   /* rate 127: frozen */
    for (int i = 0; i < n; i++) o[i] = i == skip ? *cur : vol_step(reg, cur, e);
    return 0;
}
/* the envelope for up to n samples into o[]; returns how many the voice still sounds (its last one, at 0, included) */
static int env_run(Voice *v, int16_t *o, int n) {
    Env *e = &v->eenv;
    for (int i = 0; i < n;) {
        int ph = v->phase;
        adsr_step(v); o[i++] = (int16_t)v->env;
        if (v->phase == PH_OFF) return i;
        if (v->phase != ph || i >= n) continue;
        int k = n - i;                                        /* samples until the counter moves the level again */
        if (e->rate < 0x7f) {
            uint32_t inc = 0x8000;
            if (e->rate >= 48) inc >>= (e->rate >> 2) - 11;
            if (e->exp && !e->dec && v->env >= 0x6000 && e->rate >= 40) inc >>= e->rate >= 44 ? 2 : 1;
            if (inc) { int q = (int)((0x7fffu - e->counter) / inc); if (q < k) k = q; }
            e->counter += inc * (uint32_t)k;
        }
        for (int16_t lv = (int16_t)v->env; k > 0; k--) o[i++] = lv;
    }
    return n;
}
static int core_mix_n(Core *c, int *restrict dl, int *restrict dr, int n) {   /* 0: silence */
    int16_t s[CHUNK], ev[CHUNK]; int vl[CHUNK], vr[CHUNK], l1 = 0, r1 = 0; int16_t w[4 + 4 * CHUNK + 4], any = 0;
    memset(dl, 0, n * sizeof *dl); memset(dr, 0, n * sizeof *dr);
    for (int vi = 0; vi < 24; vi++) {
        Voice *v = &c->v[vi];
        if (v->phase == PH_OFF && !((v->voll | v->volr) & 0x8000)) { v->vcur[0] = (int16_t)(v->voll << 1); v->vcur[1] = (int16_t)(v->volr << 1); continue; }   /* silent, volumes fixed (most of the 48) */
        any = 1; int m = 0, skip = -1; uint32_t cnt0 = v->counter, p = v->pitch > 0x3fff ? 0x3fff : v->pitch;
        if (v->phase != PH_OFF) {
            m = env_run(v, ev, n);
            int released = v->phase == PH_OFF;
            uint32_t need = (cnt0 + (uint32_t)m * p) >> 12, got = 0;     /* decoded samples these m use up */
            memcpy(w, v->last, 8);
            while (got < need) {
                uint32_t k = 28 - v->pos; if (k > need - got) k = need - got;
                memcpy(w + 4 + got, v->dec + v->pos, k * 2); got += k; v->pos += (int)k;
                if (v->pos >= 28) {
                    if (released) v->phase = PH_RELEASE;       /* so that the end of the sample, if it comes first, shows */
                    next_block(c, vi);
                    if (v->phase == PH_OFF) {     /* the sample ended: the output sample that used up its last one is silent */
                        while (m > 0 && (cnt0 + (uint32_t)m * p) >> 12 >= got) m--;
                        skip = m; need = got; v->counter = cnt0 + (uint32_t)(m + 1) * p - (got << 12); break;
                    }
                    if (released) { v->phase = PH_OFF; v->env = 0; }
                }
            }
            if (skip < 0) v->counter = (cnt0 + (uint32_t)m * p) & 4095;
            memcpy(v->last, w + need, 8);
        }
        int fl = vol_run(v->voll, &v->vcur[0], &v->vsw[0], &l1, vl, n, skip), fr = vol_run(v->volr, &v->vcur[1], &v->vsw[1], &r1, vr, n, skip);
        int ul = (c->vmixl >> vi & 1) && !(fl && !l1), ur = (c->vmixr >> vi & 1) && !(fr && !r1);
        if (!m || !(ul | ur)) continue;
        for (int i = m; i & 7; i++) ev[i] = 0;                /* round up to 8: silent */
        int m8 = (m + 7) & ~7; if (m8 != m) for (uint32_t q = (cnt0 + (uint32_t)m * p) >> 12, z = q + 1; z <= ((cnt0 + (uint32_t)m8 * p) >> 12) && z + 3 < sizeof w / 2; z++) w[z + 3] = 0;
        interp_run(w, cnt0, p, ev, s, m8);
        if (!ul) { fl = 1; l1 = 0; } if (!ur) { fr = 1; r1 = 0; }
        if (fl | fr) add_run(dl, dr, s, fl ? l1 : 0, fr ? r1 : 0, m8);
        if (!fl) for (int i = 0; i < m; i++) dl[i] += (s[i] * vl[i]) >> 15;
        if (!fr) for (int i = 0; i < m; i++) dr[i] += (s[i] * vr[i]) >> 15;
    }
    if (!any) return 0;
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
    if (!(n & 3)) { for (int i = 0; i < n; i += 4) { vst1q_s32(dl + i, vmovl_s16(vqmovn_s32(vld1q_s32(dl + i)))); vst1q_s32(dr + i, vmovl_s16(vqmovn_s32(vld1q_s32(dr + i)))); } return 1; }
#endif
    for (int i = 0; i < n; i++) { dl[i] = clamp16(dl[i]); dr[i] = clamp16(dr[i]); }
    return 1;
}
static void mix_n(int16_t *restrict out, int n) {             /* n <= CHUNK */
    int l0[CHUNK], r0[CHUNK], l1[CHUNK], r1[CHUNK];
    Core *c0 = &core[0], *c1 = &core[1];
    int s0 = core_mix_n(c0, l0, r0, n), s1 = core_mix_n(c1, l1, r1, n);
    int m0 = c0->mmix, m1 = c1->mmix, av0 = (int16_t)c1->avol[0], av1 = (int16_t)c1->avol[1];
    if (!((c0->mvol[0] | c0->mvol[1] | c1->mvol[0] | c1->mvol[1]) & 0x8000)) {      /* (23 Dec) the four master volumes fixed, as nearly always: no step per sample */
        int va = c0->mcur[0] = (int16_t)(c0->mvol[0] << 1), vb = c0->mcur[1] = (int16_t)(c0->mvol[1] << 1), vx = c1->mcur[0] = (int16_t)(c1->mvol[0] << 1), vy = c1->mcur[1] = (int16_t)(c1->mvol[1] << 1);
        int u0 = s0 && !(c0->attr & 0x40); if (!(m0 & 0x800) || !(m1 & 0x8)) va = 0; if (!(m0 & 0x400) || !(m1 & 0x4)) vb = 0;
        if (c1->attr & 0x40 || !(s1 || (u0 && (va | vb)))) { memset(out, 0, (size_t)n * 4); return; }
        if (!(m1 & 0x800)) memset(l1, 0, sizeof l1); if (!(m1 & 0x400)) memset(r1, 0, sizeof r1);
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
        if (!(n & 3)) { for (int i = 0; i < n; i += 4) {
            int32x4_t x = vld1q_s32(l1 + i), y = vld1q_s32(r1 + i);
            if (u0) { x = vsraq_n_s32(x, vmulq_n_s32(vshrq_n_s32(vmulq_n_s32(vld1q_s32(l0 + i), va), 15), av0), 15); y = vsraq_n_s32(y, vmulq_n_s32(vshrq_n_s32(vmulq_n_s32(vld1q_s32(r0 + i), vb), 15), av1), 15); }
            int16x4x2_t z; z.val[0] = vqmovn_s32(vshrq_n_s32(vmulq_n_s32(vmovl_s16(vqmovn_s32(x)), vx), 15)); z.val[1] = vqmovn_s32(vshrq_n_s32(vmulq_n_s32(vmovl_s16(vqmovn_s32(y)), vy), 15));
            vst2_s16(out + 2 * i, z); } return; }
#endif
        for (int i = 0; i < n; i++) {
            int x = l1[i], y = r1[i]; if (u0) { x += (((l0[i] * va) >> 15) * av0) >> 15; y += (((r0[i] * vb) >> 15) * av1) >> 15; }
            out[2 * i] = (int16_t)clamp16((clamp16(x) * vx) >> 15); out[2 * i + 1] = (int16_t)clamp16((clamp16(y) * vy) >> 15); }
        return; }
    for (int i = 0; i < n; i++) {
        int a = (m0 & 0x800) ? l0[i] : 0, b = (m0 & 0x400) ? r0[i] : 0;
        a = (a * vol_step(c0->mvol[0], &c0->mcur[0], &c0->msw[0])) >> 15;
        b = (b * vol_step(c0->mvol[1], &c0->mcur[1], &c0->msw[1])) >> 15;
        if (c0->attr & 0x40) a = b = 0;
        int x = (m1 & 0x800) ? l1[i] : 0, y = (m1 & 0x400) ? r1[i] : 0;
        if (m1 & 0x8) x += (a * av0) >> 15;
        if (m1 & 0x4) y += (b * av1) >> 15;
        x = (clamp16(x) * vol_step(c1->mvol[0], &c1->mcur[0], &c1->msw[0])) >> 15;
        y = (clamp16(y) * vol_step(c1->mvol[1], &c1->mcur[1], &c1->msw[1])) >> 15;
        if (c1->attr & 0x40) x = y = 0;
        out[2 * i] = (int16_t)clamp16(x); out[2 * i + 1] = (int16_t)clamp16(y);
    }
}

/* ---------------- libsd ---------------- */

void sd_set_param(uint32_t e, uint32_t val) {
    Core *c = &core[e & 1];
    uint16_t v16 = (uint16_t)val;
    if ((e & 0xff00) < 0x800) {                  /* voice parameter */
        Voice *v = &c->v[((e >> 1) & 31) % 24];
        switch (e & 0xff00) {
        case 0x000: v->voll = v16; break;
        case 0x100: v->volr = v16; break;
        case 0x200: v->pitch = v16; break;
        case 0x300: v->adsr1 = v16; break;
        case 0x400: v->adsr2 = v16; break;
        case 0x500: v->env = v16 & 0x7fff; break;
        }
        return;
    }
    switch (e & 0xff80) {
    case 0x0800: c->mmix = v16; break;
    case 0x0980: c->mvol[0] = v16; break;
    case 0x0a80: c->mvol[1] = v16; break;
    case 0x0b80: c->evol[0] = v16; break;
    case 0x0c80: c->evol[1] = v16; break;
    case 0x0d80: c->avol[0] = v16; break;
    case 0x0e80: c->avol[1] = v16; break;
    case 0x0f80: c->bvol[0] = v16; break;
    case 0x1080: c->bvol[1] = v16; break;
    default: SLOG("[spu] set param %04x = %04x (ignored)\n", e, val);
    }
}
uint32_t sd_get_param(uint32_t e) {
    Core *c = &core[e & 1];
    if ((e & 0xff00) < 0x800) {
        Voice *v = &c->v[((e >> 1) & 31) % 24];
        switch (e & 0xff00) {
        case 0x000: return v->voll; case 0x100: return v->volr; case 0x200: return v->pitch;
        case 0x300: return v->adsr1; case 0x400: return v->adsr2; case 0x500: return (uint32_t)v->env;
        case 0x600: return (uint16_t)v->vcur[0]; case 0x700: return (uint16_t)v->vcur[1];
        }
        return 0;
    }
    switch (e & 0xff80) {
    case 0x0800: return c->mmix;
    case 0x0980: return c->mvol[0]; case 0x0a80: return c->mvol[1];
    case 0x0b80: return c->evol[0]; case 0x0c80: return c->evol[1];
    case 0x0d80: return c->avol[0]; case 0x0e80: return c->avol[1];
    case 0x1180: return (uint16_t)c->mcur[0]; case 0x1280: return (uint16_t)c->mcur[1];
    }
    return 0;
}
void sd_set_switch(uint32_t e, uint32_t val) {
    Core *c = &core[e & 1];
    val &= 0xffffff;
    switch (e & 0xff00) {
    case 0x1300: c->pmon = val; break;
    case 0x1400: c->non = val; break;
    case 0x1500: for (int i = 0; i < 24; i++) if (val >> i & 1) {
            key_on(c, i);
            Voice *v = &c->v[i];
            SLOG("[spu] KON c%d v%d ssa %x pitch %x adsr %04x/%04x vol %04x/%04x hdr %02x%02x mmix %x mvol %x/%x vmix %x\n", (int)(e & 1), i, v->ssa, v->pitch,
                 v->adsr1, v->adsr2, v->voll, v->volr, spu_ram[v->ssa], spu_ram[v->ssa + 1], c->mmix, c->mvol[0], c->mvol[1], c->vmixl);
        } break;
    case 0x1600: for (int i = 0; i < 24; i++) if (val >> i & 1) key_off(c, i); break;
    case 0x1700: c->endx = val; break;
    case 0x1800: c->vmixl = val; break;
    case 0x1900: c->vmixel = val; break;
    case 0x1a00: c->vmixr = val; break;
    case 0x1b00: c->vmixer = val; break;
    }
}
uint32_t sd_get_switch(uint32_t e) {
    Core *c = &core[e & 1];
    switch (e & 0xff00) {
    case 0x1300: return c->pmon; case 0x1400: return c->non;
    case 0x1700: return c->endx;
    case 0x1800: return c->vmixl; case 0x1900: return c->vmixel;
    case 0x1a00: return c->vmixr; case 0x1b00: return c->vmixer;
    }
    return 0;
}
void sd_set_addr(uint32_t e, uint32_t a) {
    Core *c = &core[e & 1];
    a &= SPU_RAM - 2;
    switch (e & 0xff00) {
    case 0x1c00: c->esa = a; break;
    case 0x1d00: c->eea = a; break;
    case 0x1e00: c->tsa = a; break;
    case 0x1f00: c->irqa = a; break;
    case 0x2000: c->v[((e >> 1) & 31) % 24].ssa = a & ~15u; break;
    case 0x2100: { Voice *v = &c->v[((e >> 1) & 31) % 24]; v->lsa = a & ~15u; v->lsa_set = 1; break; }
    case 0x2200: c->v[((e >> 1) & 31) % 24].nax = a & ~15u; break;
    }
}
uint32_t sd_get_addr(uint32_t e) {
    Core *c = &core[e & 1];
    switch (e & 0xff00) {
    case 0x1c00: return c->esa; case 0x1d00: return c->eea; case 0x1e00: return c->tsa; case 0x1f00: return c->irqa;
    case 0x2000: return c->v[((e >> 1) & 31) % 24].ssa;
    case 0x2100: return c->v[((e >> 1) & 31) % 24].lsa;
    case 0x2200: { Voice *v = &c->v[((e >> 1) & 31) % 24]; return v->blk + 2 + v->pos / 2; }
    }
    return 0;
}
void sd_set_core_attr(uint32_t e, uint32_t val) {
    Core *c = &core[e & 1];
    int bit = (int)((e >> 1) & 7);                   /* 1 effect, 2 irq, 3 mute, 4 noise clock, 5 spdif */
    if (bit == 3) c->attr = val ? (c->attr | 0x40) : (c->attr & ~0x40);
    else if (bit == 1) c->attr = val ? (c->attr | 0x80) : (c->attr & ~0x80);
}
uint32_t sd_get_core_attr(uint32_t e) {
    Core *c = &core[e & 1];
    int bit = (int)((e >> 1) & 7);
    return bit == 3 ? !!(c->attr & 0x40) : bit == 1 ? !!(c->attr & 0x80) : 0;
}
/* write: src -> sound RAM; read: sound RAM -> src */
void sd_trans(int write, uint8_t *mem, uint32_t spu_addr, uint32_t size) {
    spu_addr &= SPU_RAM - 1;
    if (spu_addr + size > SPU_RAM) size = SPU_RAM - spu_addr;
    if (write) memcpy(spu_ram + spu_addr, mem, size); else memcpy(mem, spu_ram + spu_addr, size);
    if (write && spu_addr >= 0x5010 && spu_addr < 0x5010 + 0x8000) for (uint32_t a = spu_addr; a < spu_addr + size; a += 2048) half_wr[(a - 0x5010) >> 11]++;
}
void sd_init(void) {
    ctab_init();
    memset(core, 0, sizeof core);
    for (int i = 0; i < 2; i++) { core[i].vmixl = core[i].vmixr = 0xffffff; core[i].mmix = 0xff0; }
}

/* ---------------- mixer thread ---------------- */
int plat_audio_open(int rate);               /* 0 = no device */
void plat_audio_write(const int16_t *s, int frames);   /* blocks while the device is full */
void iopm_alarms(uint64_t now_samples);      /* IOP-module alarms (iop_cpu.c) */

static FILE *wav;
static uint32_t wav_bytes;
static void wav_close(void) {
    if (!wav) return;
    uint32_t h[11] = {0x46464952, 36 + wav_bytes, 0x45564157, 0x20746d66, 16, 0x00020001, RATE, RATE * 4, 0x00100004, 0x61746164, wav_bytes};
    fseek(wav, 0, SEEK_SET); fwrite(h, 4, 11, wav); fclose(wav); wav = 0;
}
static uint64_t now_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000ull + t.tv_nsec; }

/* CON_MIXCHECK=1: both mixers on the same state, compared and timed */
static void mix_check(int16_t *out) {
    static Core c0[2], c1[2]; static int16_t o[2 * CHUNK]; static unsigned n, bad, on; static uint64_t ta, tb;
    memcpy(c0, core, sizeof core); uint64_t t = now_ns(); mix(o, CHUNK); ta += now_ns() - t; memcpy(c1, core, sizeof core);
    memcpy(core, c0, sizeof core); t = now_ns(); mix_n(out, CHUNK); tb += now_ns() - t;
    int b = 0; static int worst; static double es, ss; for (int i = 0; i < 2 * CHUNK; i++) { int d = abs(o[i] - out[i]); if (d > worst) worst = d; es += (double)d * d; ss += (double)o[i] * o[i]; }
    for (int i = 0; i < 2; i++) { b |= core[i].endx != c1[i].endx;
        for (int v = 0; v < 24; v++) { Voice *x = &core[i].v[v], *y = &c1[i].v[v]; on += y->phase != PH_OFF;
            b |= x->phase != y->phase || x->env != y->env || x->nax != y->nax || x->pos != y->pos || memcmp(x->vcur, y->vcur, 4)
              || (y->phase != PH_OFF && (x->counter != y->counter || x->eenv.counter != y->eenv.counter || memcmp(x->hist, y->hist, sizeof x->hist) || memcmp(x->last, y->last, sizeof x->last))); } }
    bad += b;
    if (++n % 15000 == 0) { fprintf(stderr, "[mixcheck] %u chunks, %u with another state; samples %d apart at most, error %.1e of the power; %.1f voices on; old %.1f us, new %.1f us a chunk (a chunk is 667 us of sound)\n", n, bad, worst, ss > 0 ? es / ss : 0, on / 15000.0, ta / 15e6, tb / 15e6); on = 0; ta = tb = 0; }
}
#define BUFN 512
/* where the sound thread's time goes (23 Dec: 15-20 ms of every 50 on the Vita): the stream module's alarms (interpreted), the mix */
static uint64_t mx_ns[2]; static unsigned mx_n;
void spu_report(unsigned frames) {
    extern int64_t iopm_steps; static int64_t s0; int64_t st = iopm_steps; unsigned f = frames ? frames : 1; int on = 0; for (int i = 0; i < 48; i++) on += core[i / 24].v[i % 24].phase != PH_OFF;
    fprintf(stderr, "  [sound] ms a frame: stream module %.2f (%.0f instructions), mix %.2f (%u chunks of 667 us, %d voices on now)", mx_ns[0] / 1e6 / f, (double)(st - s0) / f, mx_ns[1] / 1e6 / f, mx_n, on);
#ifdef __vita__
    { extern unsigned plat_audio_empty; fprintf(stderr, "; ran dry %u times", plat_audio_empty); plat_audio_empty = 0; }
#endif
    fprintf(stderr, "\n");
    s0 = st; mx_ns[0] = mx_ns[1] = 0; mx_n = 0;
}
static void *mixer(void *dev_) {
    { extern void k_cpu_reg(int); k_cpu_reg(4); }
#ifdef __vita__
    { extern void plat_audio_thread(void); plat_audio_thread(); }
#endif
    int dev = (int)(intptr_t)dev_;
    static int16_t buf[BUFN * 2];
    int old = getenv("CON_MIXOLD") != NULL, chk = getenv("CON_MIXCHECK") != NULL;
    uint64_t t0 = now_ns();
    for (;;) {
        static int whole = -1; if (whole < 0) whole = getenv("CON_MIXLOCKALL") != NULL;   /* the lock per chunk: the EE's sound calls wait one chunk's mix at most (CON_MIXLOCKALL=1: per buffer, as before) */
        if (whole) pthread_mutex_lock(&audio_lock);
        for (int i = 0; i < BUFN; i += CHUNK) {
            if (!whole) pthread_mutex_lock(&audio_lock);
            int tm = mx_n % 9 == 0; uint64_t t1 = tm ? now_ns() : 0; iopm_alarms(spu_samples); uint64_t t2 = tm ? now_ns() : 0; mx_ns[0] += 9 * (t2 - t1);   /* (one chunk in 9 timed: the clock is a system call) */
            if (old) mix(buf + 2 * i, CHUNK); else if (chk) mix_check(buf + 2 * i); else mix_n(buf + 2 * i, CHUNK);
            if (tm) mx_ns[1] += 9 * (now_ns() - t2); mx_n++;
            spu_samples += CHUNK;
            if (!whole) { pthread_mutex_unlock(&audio_lock);
                /* the game thread's sound call first (22 Dec: on the Vita sceSifCallRpc was ~6% of the EE, partly this wait): a mutex
                   is not fair, so the mixer would take it straight back; it waits up to ~2 ms for the game thread to get it */
                if (__atomic_load_n(&audio_ee_want, __ATOMIC_SEQ_CST)) for (int k = 0; k < 200 && __atomic_load_n(&audio_ee_want, __ATOMIC_SEQ_CST); k++) usleep(10); }
        }
        if (whole) pthread_mutex_unlock(&audio_lock);
        if (wav) { fwrite(buf, 4, BUFN, wav); wav_bytes += BUFN * 4; if ((wav_bytes & 0xfffff) < BUFN * 4) fflush(wav); }
        if (dev) plat_audio_write(buf, BUFN);
        else {                                                   /* no device: keep real time */
            uint64_t due = t0 + spu_samples * 1000000000ull / RATE, t = now_ns();
            if (due > t) { struct timespec ts = {0, (long)(due - t)}; nanosleep(&ts, 0); }
        }
    }
    return 0;
}

void spu_init(void) {
    spu_log = getenv("CON_SPULOG") != NULL;
    sd_init();
    if (getenv("CON_NOAUDIO")) return;
    const char *w = getenv("CON_WAV");
    if (w && (wav = fopen(w, "wb"))) { uint32_t z[11] = {0}; fwrite(z, 4, 11, wav); atexit(wav_close); }
    int dev = getenv("CON_NOWINDOW") ? 0 : plat_audio_open(RATE);
    pthread_t th;
    pthread_create(&th, 0, mixer, (void *)(intptr_t)dev);
}

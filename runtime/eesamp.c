/* CON_EESAMP=1: what the EE thread is doing, sampled from another thread about every 50 µs (works in Vita3K, where
   there is no way to read another thread's PC). The EE marks its phase in ee_ph (kind << 24 | detail) around the
   runtime's big parts; in game code the phase is 0 and ee_fn is the last game function entered (EE_PROF). The
   watchdog prints the shares every 5 s (ee_samp_report). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <pthread.h>
#include "kernel.h"
#include "ee.h"

volatile uint32_t ee_ph, ee_fn, dj_ph; uintptr_t dj_stk_lo, dj_stk_n;
#define FN_N 0x10800   /* game code 0x100000 .. 0x310000 in 32-byte steps */
static uint32_t H_kind[2][32], h_fn[FN_N], H_vu[2][0x800], H_tot[2], H_sub[2][16][3], H_un[2][16384];
#define h_kind H_kind[t]
#define h_vu H_vu[t]
#define h_tot H_tot[t]
#define h_sub H_sub[t]
#define h_un H_un[t]   /* h_sub: kind x program (0210, 0220, other) */
static int on = -1; static uint32_t C_kind[32], C_fn[FN_N], C_tot, D_kind[32], D_tot;   /* the EE since sampling began */
static const char *kn[32] = {"game code", "VU1 programs", "VIF unpacks", "XGKICK copies", "DMA chains (rest)", "idle", "waiting for GS worker ring",
                             "VU0", "interrupt delivery", "GS register writes on the EE", "native VU1: vertex loop", "native VU1: slot replay", "native VU1: copy list + clip", "native VU1: setup + tail", "native VU1: matrix changes",
    "GPU mesh: lookup + checks", "GPU mesh: box", "GPU mesh: record", "replay: check", "replay: VU data", "replay: GIF direct", "GPU mesh: hashing", "GPU mesh: ring room", "page holds", "GPU mesh: last matrix", "GPU mesh: commit", "GIF path 3 records", "GS ring copies", "finish scan + commit", "capture: deciding walk", "capture: kept page compares", "capture: copying walk"};

#ifdef __vita__
#include <psp2/kernel/threadmgr.h>
#endif
const char *ee_ph_name(int k) { return kn[k & 31] ? kn[k & 31] : "?"; }
/* the samples of the running frame, given to its kind of frame when it ends (ee_samp_frame, from gxm_be.inc: [event]); us per kind of frame */
static uint32_t cb[2][4096]; static volatile unsigned cbn[2]; static float *cf[4], ck[2][4][32]; static unsigned cfr[4];
static inline void cb_add(int t, uint32_t v) { unsigned n = cbn[t]; if (n < 4096) { cb[t][n] = v; cbn[t] = n + 1; } }
void ee_samp_frame(int c, float ms) {
    if (on <= 0) return;
    if (c >= 0) { if (!cf[c]) cf[c] = calloc(FN_N, sizeof(float));
        for (int t = 0; t < 2; t++) { unsigned n = cbn[t]; if (!n) continue; float w = ms * 1000 / n;
            for (unsigned i = 0; i < n; i++) { uint32_t v = cb[t][i]; if (v & 0x80000000u) { ck[t][c][0] += w; if (cf[c] && !t) cf[c][(v & 0x7fffffff) % FN_N] += w; } else ck[t][c][v & 31] += w; } }
        cfr[c]++; }
    cbn[0] = cbn[1] = 0;
}
static void *samp(void *a) {
    (void)a;
#ifdef __vita__
    /* (22 Dec) left unpinned, the sampler ran mostly while the EE was blocked (52% idle sampled against ~15% real), so blocking
       calls looked big. Pin it to the GS worker's core (busy ~13 ms a frame; CON_EESAMP_CORE: another) at the highest priority. */
    { extern void k_pin_core(int), k_cpu_reg(int); k_cpu_reg(5); const char *e = getenv("CON_EESAMP_CORE"); k_pin_core(e ? atoi(e) : 1);
      sceKernelChangeThreadPriority(sceKernelGetThreadId(), 64); }
#endif
    k_sleep_us(atoi(getenv("CON_EESAMP")) * 1000000ull);   /* CON_EESAMP=<s>: starts after s seconds */
    int spin = getenv("CON_EESAMP_SPIN") ? atoi(getenv("CON_EESAMP_SPIN")) : 0;   /* busy-wait this many loops instead of sleeping (Vita3K sleeps ~90 ms) */
    int us = getenv("CON_EESAMP_US") ? atoi(getenv("CON_EESAMP_US")) : 50;
    for (;;) {
        if (spin) { for (volatile int i = 0; i < spin; i++) ; } else k_sleep_us(us);
        for (int t = 0; t < (dj_stk_n ? 2 : 1); t++) {
        uint32_t p = t ? dj_ph : ee_ph, k = p >> 24 & 31;
        h_kind[k]++; h_tot++; if (k) cb_add(t, k);
        if (!t) { C_kind[k]++; C_tot++; } else { D_kind[k]++; D_tot++; }
#if defined(__arm__) && !defined(CON_EEPROF) && !defined(CON_PROF_EXCL)
        /* release builds do not keep ee_fn: by the return address of the last call, in 32-byte steps (h_fn), named in the report */
        if (k == 0 && !t) { extern uint32_t k_cur_ra(void); uint32_t f = (k_cur_ra() - 0x100000u) >> 5; if (f >= FN_N) f = 0; h_fn[f]++; C_fn[f]++; cb_add(0, f | 0x80000000u); } else if (k == 0) cb_add(t, 0);
#else
        if (k == 0) cb_add(t, t ? 0 : (ee_fn & 0xffff) | 0x80000000u); if (k == 0 && !t) { h_fn[ee_fn & 0xffff]++; C_fn[ee_fn & 0xffff]++; }
#endif
        else if (k == 1) h_vu[(p >> 3) & 0x7ff]++;
        else if (k == 2) h_un[p & 0x3fff]++;
        if (k == 3 || (k >= 10 && k <= 14)) { uint32_t d = p & 0xffff; h_sub[k][d == 0x210 ? 0 : d == 0x220 ? 1 : 2]++; }
        }
    }
    return NULL;
}
void ee_samp_start(void) {
    if (on < 0) on = getenv("CON_EESAMP") != NULL;
    if (!on) return;
    pthread_t th; pthread_create(&th, NULL, samp, NULL);
}
const char *ee_func_name(uint32_t addr, uint32_t *start);
/* the n largest of h (samples by game function), as shares of tot; h is used up */
static void top_fn(uint32_t *h, int n, uint32_t tot) {
#if defined(__arm__) && !defined(CON_EEPROF) && !defined(CON_PROF_EXCL)
    static struct { uint32_t st, c; const char *nm; } f[4096]; int m = 0;   /* neighbours in address order: one function's steps come together */
    for (uint32_t i = 0; i < FN_N; i++) if (h[i]) { uint32_t st = 0; const char *nm = ee_func_name(0x100000u + (i << 5 | 16), &st);
        if (m && f[m - 1].st == st) f[m - 1].c += h[i]; else if (m < 4096) { f[m].st = st; f[m].nm = nm; f[m++].c = h[i]; } }
    for (; n > 0; n--) { int b = -1; for (int i = 0; i < m; i++) if (f[i].c && (b < 0 || f[i].c > f[b].c)) b = i; if (b < 0) break;
        char un[16]; snprintf(un, sizeof un, "?%x", (unsigned)f[b].st); fprintf(stderr, " %s %.2f%%;", f[b].nm ? f[b].nm : un, 100.0 * f[b].c / tot); f[b].c = 0; }
    memset(h, 0, FN_N * 4);
#else
    for (; n > 0; n--) { int b = -1; for (int i = 0; i < ee_func_count && i < 65536; i++) if (h[i] && (b < 0 || h[i] > h[b])) b = i;
        if (b < 0) break; fprintf(stderr, " %s %.2f%%;", ee_func_table[b].name ? ee_func_table[b].name : "?", 100.0 * h[b] / tot); h[b] = 0; }
#endif
}
static void report1(int t) {
    if (on <= 0 || !h_tot) return;
    uint32_t tot = h_tot;
    fprintf(stderr, "  [eesamp] %s, %u samples:", t ? "DRAW THREAD (async DMA)" : dj_stk_n ? "EE THREAD" : "EE", tot);
    for (int k = 0; k < 32; k++) if (h_kind[k]) fprintf(stderr, " %s %.1f%%;", t && k == 0 ? "other" : kn[k], 100.0 * h_kind[k] / tot);
    fprintf(stderr, "\n  [eesamp] game functions:");
    if (!t) top_fn(h_fn, 25, tot);
    static const char *pn[3] = {"0210", "0220", "other"};
    for (int j = 0; j < 3; j++) { uint32_t ts = h_sub[3][j] + h_sub[10][j] + h_sub[11][j] + h_sub[12][j] + h_sub[13][j] + h_sub[14][j]; if (!ts) continue;
        fprintf(stderr, "\n  [eesamp] %s: setup %.1f%%, matrix changes %.1f%%, vertex loop %.1f%%, slot replay %.1f%%, copy list + clip %.1f%%, kicks %.1f%%", pn[j],
                100.0 * h_sub[13][j] / tot, 100.0 * h_sub[14][j] / tot, 100.0 * h_sub[10][j] / tot, 100.0 * h_sub[11][j] / tot, 100.0 * h_sub[12][j] / tot, 100.0 * h_sub[3][j] / tot); }
    { extern unsigned long hle210_nc, hle210_nv, hle210_nm, hle210_nb, hle210_nx; static unsigned long pc, pv, pm, pb, px;
      unsigned long dc = hle210_nc - pc; if (dc) fprintf(stderr, "\n  [eesamp] 0210 per call: %.1f vertices, %.2f matrix changes (%.2f blends, %.2f 3-4 bone)",
          (double)(hle210_nv - pv) / dc, (double)(hle210_nm - pm) / dc, (double)(hle210_nb - pb) / dc, (double)(hle210_nx - px) / dc);
      pc = hle210_nc; pv = hle210_nv; pm = hle210_nm; pb = hle210_nb; px = hle210_nx; }
    memset(h_sub, 0, sizeof h_sub);
    { extern uint32_t un_calls[8192], un_el[8192]; static uint32_t pcall[8192], pel[8192];
      static const char *pth[8] = {"fast", "unrolled", "general", "masked/other", "lean", "?", "?", "?"};
      fprintf(stderr, "\n  [eesamp] unpacks (format, path: share of EE, calls, elements in 5 s):");
      for (int n = 0; n < 10; n++) { int b = -1; for (int i = 0; i < 16384; i++) if (h_un[i] && (b < 0 || h_un[i] > h_un[b])) b = i;
        if (b < 0) break; int f = b & 0x7ff;
        fprintf(stderr, " V%d-%d%s m%d%s%s%s %s %.1f%% %u/%u;", (f & 3) + 1, 32 >> (f >> 2 & 3), f >> 4 & 1 ? "u" : "", f >> 5 & 3, f >> 7 & 1 ? " gap" : "",
                f >> 8 & 1 ? " MASK" : "", f >> 9 & 1 ? "" : " vif0", pth[b >> 11], 100.0 * h_un[b] / tot, un_calls[f] - pcall[f], un_el[f] - pel[f]); h_un[b] = 0; }
      uint32_t ac = 0, ae = 0; for (int i = 0; i < 2048; i++) { ac += un_calls[i] - pcall[i]; ae += un_el[i] - pel[i]; }
      fprintf(stderr, " all: %u calls, %u elements", ac, ae);
      memcpy(pcall, un_calls, sizeof pcall); memcpy(pel, un_el, sizeof pel); memset(h_un, 0, sizeof h_un); }
    fprintf(stderr, "\n  [eesamp] VU1 programs:");
    for (int n = 0; n < 8; n++) { int b = -1; for (int i = 0; i < 0x800; i++) if (h_vu[i] && (b < 0 || h_vu[i] > h_vu[b])) b = i;
        if (b < 0) break; fprintf(stderr, " %04x %.1f%%;", b << 3, 100.0 * h_vu[b] / tot); h_vu[b] = 0; }
    fprintf(stderr, "\n");
    memset(h_kind, 0, sizeof h_kind); memset(h_fn, 0, sizeof h_fn); memset(h_vu, 0, sizeof h_vu); h_tot = 0;
}
/* for each kind of frame against the calm ones: ms a frame, the largest differences */
static void ev_diff(void) {
    static const char *nm[4] = {"calm", "camera turning", "hits", "slow game thread"}; static int k; int z = 0; for (int c = 1; c < 4; c++) if (cfr[c] > cfr[z]) z = c; if (++k % 2 || cfr[z] < 30) return;   /* z: the usual kind */
    typedef struct { const char *nm; uint32_t st, no; float v[4]; } R; static R r[4096]; int m = 0;
    for (uint32_t i = 0; i < FN_N; i++) { int any = 0; for (int c = 0; c < 4; c++) any |= cf[c] && cf[c][i] > 0; if (!any) continue;
#if defined(__arm__) && !defined(CON_EEPROF) && !defined(CON_PROF_EXCL)
        uint32_t st = 0; const char *n = ee_func_name(0x100000u + (i << 5 | 16), &st);
#else
        uint32_t st = i; const char *n = i < (uint32_t)ee_func_count ? ee_func_table[i].name : NULL;
#endif
        if (!m || r[m - 1].st != st) { if (m == 4096) break; memset(&r[m], 0, sizeof(R)); r[m].nm = n; r[m++].st = st; }
        for (int c = 0; c < 4; c++) if (cf[c] && cfr[c]) r[m - 1].v[c] += cf[c][i] / 1000 / cfr[c]; }
    for (int c = 0; c < 4; c++) { if (cfr[c] < 20 || c == z) continue;
        fprintf(stderr, "  [eventfn] %s (%u frames) against %s (%u), ms a frame: game thread:", nm[c], cfr[c], nm[z], cfr[z]);
        for (int t = 0; t < 2; t++) { if (t) fprintf(stderr, " | DMA thread:"); for (int i = 0; i < 32; i++) { float a = ck[t][c][i] / 1000 / cfr[c], b = ck[t][z][i] / 1000 / cfr[z]; if (a - b > .15f || b - a > .15f) fprintf(stderr, " %s %.2f (%+.2f);", i ? kn[i] : "code", a, a - b); } }
        fprintf(stderr, "\n  [eventfn]   functions:");
        for (int j = 0; j < 24; j++) { int b = -1; for (int i = 0; i < m; i++) if (!(r[i].no & 1u << c) && (b < 0 || r[i].v[c] - r[i].v[z] > r[b].v[c] - r[b].v[z])) b = i;
            if (b < 0 || r[b].v[c] - r[b].v[z] < .02f) break; fprintf(stderr, " %s@%x %.2f (%+.2f);", r[b].nm ? r[b].nm : "?", (unsigned)r[b].st, r[b].v[c], r[b].v[c] - r[b].v[z]); r[b].no |= 1u << c; }
        fprintf(stderr, "\n"); }
}
void ee_samp_report(void) { ev_diff(); report1(0); if (dj_stk_n) report1(1);
    if (on > 0 && C_tot) { static uint32_t f2[65536]; memcpy(f2, C_fn, sizeof f2);
        fprintf(stderr, "  [eesamp] EE TOTAL, %u samples:", C_tot);
        for (int k = 0; k < 32; k++) if (C_kind[k]) fprintf(stderr, " %s %.2f%%;", kn[k], 100.0 * C_kind[k] / C_tot);
        fprintf(stderr, "\n  [eesamp] EE TOTAL functions:");
        top_fn(f2, 60, C_tot);
        fprintf(stderr, "\n"); }
    if (on > 0 && D_tot) { fprintf(stderr, "  [eesamp] DMA THREAD TOTAL, %u samples:", D_tot);
        for (int k = 0; k < 32; k++) if (D_kind[k]) fprintf(stderr, " %s %.2f%%;", k ? kn[k] : "other", 100.0 * D_kind[k] / D_tot);
        fprintf(stderr, "\n"); } }

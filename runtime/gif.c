#include <stdlib.h>
#include <malloc.h>
/* Front of the graphics pipeline: DMA chains on the VIF1 and GIF channels, VIF1 codes, GIF packets.
 * GS register writes found in the stream go to gs_write(); for now that handles the event registers
 * (SIGNAL / FINISH / LABEL) and counts the rest. VU1 microprograms (MSCAL/XGKICK) are not run yet.
 * The GS renderer (step 3) plugs in at gs_write(). */
#include <stdio.h>
#include "kernel.h"
#include "waits.h"
#include "gs.h"
#include "vu.h"
#include "gpu.h"
#ifndef EE_PROF_FRAME                                    /* the profiling builds count every function */
#define EE_PROF_FRAME 1319
#endif
#define DBGENV(name) __extension__({ static int dbg_v_ = -1; if (dbg_v_ < 0) dbg_v_ = getenv(name) != NULL; dbg_v_; })

uint8_t hw_vu0_code[0x1000], hw_vu1_code[0x4000], hw_vu1_data[0x4000];
uint32_t hw_gs_imr = 0xff00;
unsigned long long vif_mscals;

void gs_raise(int bit) {               /* CSR bit: 0 SIGNAL, 1 FINISH, 2 HSYNC, 3 VSYNC (GS worker thread) */
    __atomic_fetch_or(&hw_gs_csr, 1ull << bit, __ATOMIC_SEQ_CST);
    if (!(hw_gs_imr & (1u << (8 + bit)))) { __atomic_fetch_or(&hw_intc_stat, 1u << INTC_GS, __ATOMIC_SEQ_CST); __atomic_fetch_or(&hw_intc_edge, 1u << INTC_GS, __ATOMIC_SEQ_CST); k_wake(); }
}


/* ---------------- GIF packets ---------------- */
typedef struct { int nloop, flg, nreg, left, reg_i, rl; uint64_t regs; int eop; int active; } GifState;
static GifState gif[3];                    /* 0: PATH2 (VIF1 DIRECT), 1: PATH3 (GIF channel), 2: PATH1 (XGKICK) */
static void gsw_gif(int path, const uint32_t *q, uint32_t nq);   /* GS worker queue, below */
static int gref_on = 0; static uint32_t gref_stamp, gref_cap; static R5900 *gref_c;   /* PATH3 data being queued is unchanged RAM (CON_NOGIFREF=1: copy it) */
static void infl_add(const uint32_t *w, size_t n, R5900 *c, int d);

/* Feed one quadword to a GIF path. */
static void gif_qword(GifState *g, const uint32_t *q) {
    uint64_t lo = q[0] | (uint64_t)q[1] << 32, hi = q[2] | (uint64_t)q[3] << 32;
    if (!g->active || g->left == 0) {                               /* a GIFtag */
        g->nloop = lo & 0x7fff; g->eop = (lo >> 15) & 1;
        g->flg = (lo >> 58) & 3; g->nreg = (lo >> 60) & 15; if (!g->nreg) g->nreg = 16;
        g->regs = hi;
        if ((lo >> 46) & 1) gs_write(0x00, (lo >> 47) & 0x7ff);    /* PRE: PRIM */
        g->left = g->flg == 0 ? g->nloop * g->nreg : g->flg == 1 ? (g->nloop * g->nreg + 1) / 2 : g->nloop;
        g->reg_i = 0; g->rl = g->nloop * g->nreg;
        g->active = g->left > 0;
        gs_tag_start();
        return;
    }
    if (g->flg == 0) {                                              /* PACKED */
        int r = (g->regs >> (4 * g->reg_i)) & 15;
        if (r == 0xe) gs_write((int)(hi & 0xff), lo);               /* A+D */
        else if (r != 0xf) gs_packed(r, lo, hi);                    /* packed register (PRIM, RGBAQ, ST, UV, XYZ...) */
        if (++g->reg_i == g->nreg) g->reg_i = 0;
    } else if (g->flg == 1) {                                       /* REGLIST: two 64-bit values per quadword */
        for (int k = 0; k < 2; k++) {
            int r = (g->regs >> (4 * g->reg_i)) & 15;
            if (g->rl-- > 0 && r < 0xe) gs_write(r, k ? hi : lo);
            if (++g->reg_i == g->nreg) g->reg_i = 0;
        }
    } else {
        gs_write(0x54, lo); gs_write(0x54, hi);                     /* IMAGE data to HWREG */
    }
    g->left--;
}

/* ---------------- VIF0 / VIF1 ---------------- */
typedef struct {
    int id;
    int cmd_left, cmd, num, imm;
    uint32_t code;
    int cl, wl, mode;
    uint32_t mask, row[4], col[4];
    uint32_t base, ofst, tops, itops; int dbf;
    int pend; uint32_t pend_pc;                 /* VU1 program started by MSCAL, run once the VIF has to wait for it */
    uint32_t qbuf[4]; int qn;
    uint32_t mpg_at;
    int uvd;                                    /* the waiting program's texture coordinates have come (rp_carry) */
    uint32_t ubuf[1040]; int un, sub;
    const uint32_t *usrc;                       /* unpack data read in place (whole command in one call), else ubuf */
} VifState;
static VifState vifs[2] = {{.id = 0}, {.id = 1}};
unsigned long long vif_unpacks;
static uint32_t vif_ring[64], vif_ring_tops[64]; static unsigned vif_ring_n;
void vif1_dump_recent(void) {
    for (unsigned i = vif_ring_n > 40 ? vif_ring_n - 40 : 0; i < vif_ring_n; i++)
        fprintf(stderr, "   vif1 %08x (tops %x)%s", vif_ring[i & 63], vif_ring_tops[i & 63], (i % 4 == 3) ? "\n" : "");
    fprintf(stderr, "\n   cl %d wl %d mode %d mask %08x row %x %x %x %x base %x ofst %x\n", vifs[1].cl, vifs[1].wl, vifs[1].mode, vifs[1].mask,
            vifs[1].row[0], vifs[1].row[1], vifs[1].row[2], vifs[1].row[3], vifs[1].base, vifs[1].ofst);
}

static int unpack_words(VifState *v, uint32_t code) {
    int num = (code >> 16) & 0xff, vn = (code >> 26) & 3, vl = (code >> 24) & 3;
    if (!num) num = 256;
    int cl = v->cl ? v->cl : 1, wl = v->wl ? v->wl : 1;
    int n = wl <= cl ? num : cl * (num / wl) + (num % wl < cl ? num % wl : cl);
    int bits = (32 >> vl) * (vn + 1);
    return (n * bits + 31) / 32;
}

#ifdef __ARM_NEON
#include <arm_neon.h>
/* NEON front end of the unpack fast path: whole groups of 4 (16-bit) or 8 (8-bit) elements, destination quadwords
   written in place (lanes past the element count kept); returns the elements done, the caller's scalar loop takes
   the rest. gap: words skipped after every wl quadwords (cl > wl), handled for V2 only. */
static inline uint32x4_t unq_w16(uint16x4_t a, int usn) { return usn ? vmovl_u16(a) : vreinterpretq_u32_s32(vmovl_s16(vreinterpret_s16_u16(a))); }
static inline uint16x8_t unq_w8(uint8x8_t a, int usn) { return usn ? vmovl_u8(a) : vreinterpretq_u16_s16(vmovl_s8(vreinterpret_s8_u8(a))); }
static inline uint32x4_t unq_lo(uint16x8_t a, int usn) { return unq_w16(vget_low_u16(a), usn); }
static inline uint32x4_t unq_hi(uint16x8_t a, int usn) { return unq_w16(vget_high_u16(a), usn); }
static int unq_neon(uint32_t **qp, const uint8_t *src, int num, int ebits, int nel, int usn, int mode, int gap, int wl, int *posp, const uint32_t *row) {
    uint32_t *q = *qp; int n = 0;
    uint32x4_t r0 = vdupq_n_u32(mode ? row[0] : 0), r1 = vdupq_n_u32(mode ? row[1] : 0), r2 = vdupq_n_u32(mode ? row[2] : 0), r3 = vdupq_n_u32(mode ? row[3] : 0);
    if (gap == 0) {
        if (ebits == 16 && nel == 3) {
            const uint16_t *p = (const uint16_t *)src;
            for (; n + 4 <= num; n += 4, p += 12, q += 16) {
                uint16x4x3_t a = vld3_u16(p); uint32x4x4_t d = vld4q_u32(q);
                d.val[0] = vaddq_u32(unq_w16(a.val[0], usn), r0); d.val[1] = vaddq_u32(unq_w16(a.val[1], usn), r1); d.val[2] = vaddq_u32(unq_w16(a.val[2], usn), r2);
                vst4q_u32(q, d);
            }
        } else if (ebits == 16 && nel == 4) {
            const uint16_t *p = (const uint16_t *)src;
            for (; n + 4 <= num; n += 4, p += 16, q += 16) {
                uint16x4x4_t a = vld4_u16(p); uint32x4x4_t d;
                d.val[0] = vaddq_u32(unq_w16(a.val[0], usn), r0); d.val[1] = vaddq_u32(unq_w16(a.val[1], usn), r1);
                d.val[2] = vaddq_u32(unq_w16(a.val[2], usn), r2); d.val[3] = vaddq_u32(unq_w16(a.val[3], usn), r3);
                vst4q_u32(q, d);
            }
        } else if (ebits == 8 && nel == 3) {
            for (const uint8_t *p = src; n + 8 <= num; n += 8, p += 24, q += 32) {
                uint8x8x3_t a = vld3_u8(p);
                uint16x8_t x = unq_w8(a.val[0], usn), y = unq_w8(a.val[1], usn), z = unq_w8(a.val[2], usn);
                uint32x4x4_t d = vld4q_u32(q);
                d.val[0] = vaddq_u32(unq_lo(x, usn), r0); d.val[1] = vaddq_u32(unq_lo(y, usn), r1); d.val[2] = vaddq_u32(unq_lo(z, usn), r2);
                vst4q_u32(q, d);
                d = vld4q_u32(q + 16);
                d.val[0] = vaddq_u32(unq_hi(x, usn), r0); d.val[1] = vaddq_u32(unq_hi(y, usn), r1); d.val[2] = vaddq_u32(unq_hi(z, usn), r2);
                vst4q_u32(q + 16, d);
            }
        } else if (ebits == 8 && nel == 4) {
            for (const uint8_t *p = src; n + 8 <= num; n += 8, p += 32, q += 32) {
                uint8x8x4_t a = vld4_u8(p);
                uint16x8_t x = unq_w8(a.val[0], usn), y = unq_w8(a.val[1], usn), z = unq_w8(a.val[2], usn), w = unq_w8(a.val[3], usn);
                uint32x4x4_t d;
                d.val[0] = vaddq_u32(unq_lo(x, usn), r0); d.val[1] = vaddq_u32(unq_lo(y, usn), r1); d.val[2] = vaddq_u32(unq_lo(z, usn), r2); d.val[3] = vaddq_u32(unq_lo(w, usn), r3);
                vst4q_u32(q, d);
                d.val[0] = vaddq_u32(unq_hi(x, usn), r0); d.val[1] = vaddq_u32(unq_hi(y, usn), r1); d.val[2] = vaddq_u32(unq_hi(z, usn), r2); d.val[3] = vaddq_u32(unq_hi(w, usn), r3);
                vst4q_u32(q + 16, d);
            }
        } else if (ebits == 16 && nel == 2) {
            const uint16_t *p = (const uint16_t *)src;
            for (; n + 4 <= num; n += 4, p += 8, q += 16) {
                uint16x4x2_t a = vld2_u16(p); uint32x4x4_t d = vld4q_u32(q);
                d.val[0] = vaddq_u32(unq_w16(a.val[0], usn), r0); d.val[1] = vaddq_u32(unq_w16(a.val[1], usn), r1);
                vst4q_u32(q, d);
            }
        }
    } else if (ebits == 16 && nel == 2) {                    /* V2-16 with a gap (texture coordinates): lane stores */
        const uint16_t *p = (const uint16_t *)src; int pos = *posp;
#define UNQ_LANE(L) do { vst2q_lane_u32(q, d, L); q += 4; if (++pos == wl) { pos = 0; q += gap; } } while (0)
        for (; n + 4 <= num; n += 4, p += 8) {
            uint16x4x2_t a = vld2_u16(p); uint32x4x2_t d;
            d.val[0] = vaddq_u32(unq_w16(a.val[0], usn), r0); d.val[1] = vaddq_u32(unq_w16(a.val[1], usn), r1);
            UNQ_LANE(0); UNQ_LANE(1); UNQ_LANE(2); UNQ_LANE(3);
        }
#undef UNQ_LANE
        *posp = pos;
    }
    *qp = q;
    return n;
}
#endif
uint32_t dbg_last6e[8], dbg_last6e_qa;
/* Fetching ahead (22 Dec): the A9 has no prefetcher worth the name; the replay's word lists read 256 B ahead gave the DMA thread 3 ms a frame
   on the Vita. The same for VIF words, unpack data, DMA tags and the replay's records. CON_NOPLD=1: off; CON_AB4 state 3: off. */
static int pld_on = 1;
#define PLD(p) do { if (pld_on) __builtin_prefetch(p); } while (0)
static int dbg_dmaflush; static unsigned long dbg_late, dbg_flushes;
__attribute__((noinline)) static void unpack_run_(R5900 *c, VifState *v); static int unq_off;
static uint32_t un_key; uint32_t un_calls[8192], un_el[8192];   /* per format key: calls, elements (CON_EESAMP report) */
#define UN_PATH(pth) do { *ph_ptr() = 2u << 24 | un_key | (pth) << 11; } while (0)
static inline __attribute__((always_inline)) void unpack_run__(R5900 *c, VifState *v);
static inline __attribute__((always_inline)) void unpack_run(R5900 *c, VifState *v) { EE_PH_IN(2, 0); PROF_START(t0); unpack_run__(c, v); PROF_END(PROF_UNPACK, t0); EE_PH_OUT(); }
/* What a replay leaves in VU1 memory, written late (22 Dec). A replayed piece (rp_try) ends with writing the quadwords it unpacked: ~1100
   words each, ~180 pieces a frame, 1.2 MB of record read, and nearly all of it is written over by the next pieces before anything
   reads VU1 memory. Now the replay only notes its words as owed: rv_u, a bit per word, set by the latest record that has it in its
   map (RpE.lm); whatever else writes a word clears its bit. The words still owed are written (rv_flush) before a reader that may
   want them: any program but a few whose reads are known (rv_vu), a mesh of a replay that reads one (RpE.rd), a rerun, the EE; and before the records themselves move (rp_evict).
   CON_NORVLAZY=1: written at once; CON_RVLAZY_TOGGLE=1: every other 2400 vblanks ("[rvlazy] on/off" lines); CON_RVCHECK=1: compared with writing at once;
   CON_RVPOISON=1: owed words hold garbage until written (a reader not known here then shows on screen) */
#define RV_N 32
typedef struct { const uint32_t *lm, *wv, *fl, *qd; const uint16_t *wo, *li; uint32_t w0, wn, nw, nf; } RvP;
static RvP rv_p[RV_N]; static volatile int rv_n; static uint32_t rv_u[128]; static int rv_on = -1, rv_tg, rv_chk, rv_poi;
static unsigned long rv_why[8], rv_add_n, rv_wd, rv_wd0, rv_bad, rv_cks, rv_rg; static uint8_t *rv_t; static uint32_t *rv_k, rv_kn;   /* rv_t: (check) memory as if written at once; rv_k: words others wrote since */
static void rp_words(uint32_t *d, const uint16_t *wo, const uint32_t *wv, uint32_t k, int pld);
static void rv_put(uint32_t *d, const RvP *p) {
    for (uint32_t r = 0; r < p->nf; r++) memcpy(d + (p->fl[r] & 0xffff) * 4, p->qd + p->fl[p->nf + r], (p->fl[r] >> 16) * 16);
    rp_words(d, p->wo, p->wv, p->nw, 1);
}
/* writes the owed words x (a bit each) of memory words 32 * w on: each from the latest record that has it, found by the record's index
   (li: per 32 words, where they start in its list; bit 15: some are in a run (fl)) */
static void rv_word(uint32_t w, uint32_t x) {
    uint32_t *d = (uint32_t *)hw_vu1_data + 32 * w;
    for (int i = rv_n; i-- > 0; ) { const RvP *p = &rv_p[i]; uint32_t k = w - p->w0; if (k >= p->wn) continue; uint32_t y = x & p->lm[k]; if (!y) continue;
        x &= ~y; const uint16_t *li = p->li + k; uint32_t j = li[0] & 0x7fff, j1 = li[1] & 0x7fff;
        for (; j < j1; j++) { uint32_t o = p->wo[j] & 31; if (y >> o & 1) d[o] = p->wv[j]; }
        if (li[0] >> 15) for (uint32_t r = 0; r < p->nf; r++) { uint32_t b = (p->fl[r] & 0xffff) * 4, e = b + (p->fl[r] >> 16) * 4, o = b > 32 * w ? b : 32 * w; if (e > 32 * w + 32) e = 32 * w + 32;
            const uint32_t *q = p->qd + p->fl[p->nf + r]; for (; o < e; o++) if (y >> (o & 31) & 1) d[o & 31] = q[o - b]; }
        if (!x) return; }
}
static void rv_sync(int cmp) {                          /* (check) the others' writes into the copy; every word not owed the same in both? */
    uint32_t *h = (uint32_t *)hw_vu1_data, *t = (uint32_t *)rv_t;
    for (uint32_t i = 0; i < rv_kn; i++) { uint32_t a = rv_k[i] & 0xffff, ln = rv_k[i] >> 16; for (int l = 0; l < 4; l++) if (ln >> l & 1) t[a * 4 + l] = h[a * 4 + l]; }
    rv_kn = 0; if (!cmp) return;
    rv_cks++; for (uint32_t w = 0; w < 4096; w++) if (!(rv_u[w >> 5] >> (w & 31) & 1) && h[w] != t[w]) { if (rv_bad++ < 20) fprintf(stderr, "[rvcheck] qw %x.%u: %08x, should be %08x (%d owed)\n", w >> 2, w & 3, h[w], t[w], rv_n); break; }
}
__attribute__((noinline)) static void rv_flush(int why) {
    if (!rv_n) return;
    if (rv_chk) rv_sync(0);
    rv_why[why]++;
    for (uint32_t w = 0; w < 128; w++) { uint32_t x = rv_u[w]; if (x) { rv_u[w] = 0; rv_word(w, x); rv_wd0++; } }
    rv_n = 0; if (rv_chk) rv_sync(1);
}
static inline uint32_t rv_m8(uint32_t s, uint32_t k, uint32_t ln) { uint32_t m = k == 8 ? 0x11111111u : 0x11111111u & ((1u << 4 * k) - 1); return m * ln << 4 * s; }
static void rv_kill(uint32_t a, uint32_t n, uint32_t ln) {   /* n quadwords from a, lanes ln, are about to be written by someone else */
    if (rv_chk) for (uint32_t i = 0; i < n; i++) { if (rv_kn == 65536) { fprintf(stderr, "[rvcheck] list full\n"); exit(1); } rv_k[rv_kn++] = (a + i) | ln << 16; }
    while (n) { uint32_t s = a & 7, k = 8 - s < n ? 8 - s : n; rv_u[a >> 3] &= ~rv_m8(s, k, ln); a += k; n -= k; }
}
static void rv_range(uint32_t a, uint32_t n, uint32_t ln);
static inline void rv_fetch(uint32_t a, uint32_t n) {   /* n <= 9 */
    uint32_t w = a >> 3; uint64_t x = rv_u[w] | (uint64_t)(w < 127 ? rv_u[w + 1] : 0) << 32; if (x >> 4 * (a & 7) & (n < 16 ? (1ull << 4 * n) - 1 : ~0ull) || (a & 7) + n > 16) rv_range(a, n, 15);
}
/* writes the words owed in n quadwords from a, lanes ln: each from the latest record that has it */
static void rv_range(uint32_t a, uint32_t n, uint32_t ln) {
    uint32_t w = a >> 3, w1 = (a + n - 1) >> 3, m = (0x11111111u * ln) & ~0u << 4 * (a & 7), l = (a + n) & 7 ? (1u << 4 * ((a + n) & 7)) - 1 : ~0u;
    for (; w <= w1; w++, m = 0x11111111u * ln) { uint32_t x = rv_u[w] & m; if (w == w1) x &= l; if (x) { rv_u[w] &= ~x; rv_word(w, x); rv_rg++; } }
}
int vu1_main_ok(void);
__attribute__((noinline)) static void rv_vu_(uint32_t pc) {   /* a program starts: what it reads */
    uint32_t t = vu1.top & 0xffff; if (rv_chk) rv_sync(0);
    if (vu1_main_ok()) switch (pc) {
        case 0x210: case 0x220: case 0x230: case 0x240: {         /* a mesh: what hle_mesh.c looks at (positions, normals, indices without w; the command list; the UVs' x, y; matrices, constants). Not drawn there: vu.c writes the rest (rv_cpu) */
            uint32_t n = vu1.itop & 0xffff, cmds = t + 3 * n + 2, uv = t == 0x27b ? 0x181 : 0x2fc; if ((t != 0x100 && t != 0x27b) || !n || cmds + 2 > t + 0x81) break;
            rv_range(t, 3 * n + 2, 7); rv_range(cmds, t + 0x81 - cmds, 15); rv_range(uv, 0xfa, 3); rv_range(0, 0x100, 15); rv_range(0x3f6, 10, 15); return; }
        case 0x10: if (t > 0x3fb) break; rv_fetch(t, 4); rv_kill(0x3fe, 1, 15); return;                  /* a matrix, into registers; the axes' lengths to 0x3fe */
        case 0x70: if (t > 0x3fb) break; rv_fetch(t, 4); return;                                          /* colours, */
        case 0x80: if (t > 0x3fc) break; rv_fetch(t, 3); rv_fetch(0x3fe, 1); return;                      /* light directions, */
        case 0x120: if (t > 0x3fa) break; rv_fetch(t, 5); rv_fetch(0x3fd, 1); return;                     /* colours and the ambient one, */
        case 0x20: if (t > 0x3f9) break; rv_fetch(t, 6); rv_kill(0x3f7, 1, 15); return;                   /* six quadwords, one of them also to 0x3f7, */
        case 0xb0: if (t > 0x3f9) break; rv_fetch(t, 6); return;                                          /* six quadwords: into registers */
        case 0xa0: { if (t > 0x3e0) break; rv_fetch(t, 9); uint32_t n = *(const uint32_t *)(hw_vu1_data + (t + 4) * 16) & 0xffff;   /* n matrices from TOP + 10 to 0 */
            if (!n || t + 10 + 4 * n > 0x3ff || 4 * n > t) break; rv_range(t + 9, 4 * n + 1, 15); rv_kill(0, 4 * n, 15); return; }
        case 0xd0: { if (t > 0x3fb) break; rv_fetch(t, 4); uint32_t a = *(const uint32_t *)(hw_vu1_data + t * 16) & 0xffff; if (a > 0x3fb) break;      /* the matrix at TOP.x, changed, to 0 */
            rv_fetch(a, 4); rv_kill(0, 4, 15); return; }
        case 0x160: { uint32_t i = vu1.itop & 0xffff; rv_fetch(0x3ff, 1); uint32_t n = ((const uint32_t *)(hw_vu1_data + 0x3ff0))[2] & 0xffff;   /* bones at 0 by the matrix at ITOP, to 0x100 */
            if (!n || n > 0x3e || i > 0x3fa) break; rv_range(0, 4 * n + 8, 15); rv_fetch(i, 6); rv_kill(0x100, 4 * n, 15); return; }
        case 0x170: { uint32_t i = vu1.itop & 0xffff; if (i > 0x3fa) break; rv_fetch(i, 6); rv_kill(0x100, 256, 15); return; }   /* the matrix at ITOP to all 64 at 0x100 */
        case 0x180: { uint32_t a = ((vu1.vi[4] & 0x100) + 0x100 & 0x100) + 0x201; rv_fetch(a - 1, 1); uint32_t n = *(const uint32_t *)(hw_vu1_data + (a - 1) * 16) & 0xffff;   /* n points by the bones at 0x100, to a packet of its own */
            if (!n || n > 50) break; rv_range(a, n, 15); rv_range(0x100, 0x103, 15); rv_kill(a + 0x31, 4 * n + 1, 15); return; }
        case 0x1a0: rv_fetch(0x3fa, 1); rv_fetch(0x3f8, 1); if (rv_chk) rv_kill(0x3f8, 1, 15); return;   /* 0x3fa.z or ITOP to 0x3f8.x */
        case 0x60: { rv_fetch(0x3ff, 1); uint32_t n = ((const uint32_t *)(hw_vu1_data + 0x3ff0))[2] & 0xffff; if (!n || n > 0xf0) break;   /* bones at 0, in place */
            rv_range(0, 4 * n + 8, 15); if (rv_chk) rv_kill(0, 4 * n, 15); return; }
        case 0xf0: rv_kill(0, 256, 15); return;                                                         /* registers to all 64 matrices */
        case 0x1d0: { if (t > 0x3f0) break; rv_fetch(t, 1); uint32_t n = *(const uint32_t *)(hw_vu1_data + t * 16) & 0xffff;   /* packed bones after TOP, added to those at 0 */
            if (!n || t + 7 + 3 * n > 0x3ff || 4 * n + 4 > t) break; rv_range(t + 1, 3 * n + 6, 15); rv_range(0, 4 * n + 4, 15); rv_fetch(0x3ff, 1);
            if (rv_chk) { rv_kill(0, 4 * n + 4, 15); rv_kill(0x3ff, 1, 15); } return; } }
    rv_flush(0);
}
void rv_vu(uint32_t pc) { if (rv_n) rv_vu_(pc); }
void rv_cpu(void) { if (rv_n) rv_flush(1); }
static inline void rv_unpack(uint32_t a, uint32_t num, uint32_t cl, uint32_t wl, uint32_t ln) {
    if (cl == wl) { rv_kill(a, num, ln); return; }
    if (wl == 1 && !rv_chk) { for (; num; num--, a += cl) rv_u[a >> 3] &= ~(ln << 4 * (a & 7)); return; }
    while (num) { uint32_t k = num < wl ? num : wl; rv_kill(a, k, ln); a += cl; num -= k; }
}
static void rv_store(uint32_t off, uint32_t n) {        /* the EE stores n bytes there */
    if (!rv_n) return;
    if ((off | n) & 3 || (off & 15) + n > 16) { rv_flush(6); return; }
    rv_kill(off >> 4 & 0x3ff, 1, ((1u << (n >> 2)) - 1) << (off >> 2 & 3));
}
void rv_sync_mem(void) { rv_flush(6); }                 /* hw.c: the EE looks at VU1 memory (the DMA thread is idle) */
void rv_stats(void) {
    extern unsigned long long hw_frames; static unsigned long long f0; if (hw_frames - f0 < 300) return; f0 = hw_frames;
    if (rv_add_n) fprintf(stderr, "  [rvlazy] %lu replays, %lu K words; written for: programs %lu, meshes on the CPU %lu, a replay's mesh %lu, unpacks %lu, records %lu, reruns %lu, the EE %lu, list full %lu; written: %lu groups of 32 words then, %lu for a reader\n", rv_add_n, rv_wd / 1000,
        rv_why[0], rv_why[1], rv_why[2], rv_why[3], rv_why[4], rv_why[5], rv_why[6], rv_why[7], rv_wd0, rv_rg); rv_rg = 0;
    if (rv_chk) fprintf(stderr, "  [rvcheck] %lu compares, %lu wrong\n", rv_cks, rv_bad);
    memset(rv_why, 0, sizeof rv_why); rv_add_n = rv_wd = rv_wd0 = 0;
}
/* The lean entry: the game's unpacks are ~25 elements on average, so the general function's setup (all registers
   saved, a big frame, every field decoded) cost more than the data. This takes the common case (no mask, mode 0/1,
   V2-V4 of 8/16/32 bits, wl <= cl, no wrap) in a small function; 0: not handled, the general code runs. */
static int unq_dbg = -1; static void unpack_check(R5900 *c, VifState *v);
static inline __attribute__((always_inline)) int unpack_lean(R5900 *c, VifState *v) {
    uint32_t x = v->code;
    int vn = (x >> 26) & 3, vl = (x >> 24) & 3, mode = v->mode;
    if ((x & 0x10000000u) || vl == 3 || !vn || mode >= 2) return 0;
    int cl = v->cl ? v->cl : 1, wl = v->wl ? v->wl : 1;
    if (wl > cl) return 0;
    int num = (x >> 16) & 0xff; if (!num) num = 256;
    uint32_t addr = x & 0x3ff, qmask = v->id ? 0x3ff : 0xff;
    if (v->id && ((x >> 15) & 1)) addr += v->tops;
    /* no wrap: the last quadword is ((num-1)/wl)*cl + (num-1)%wl <= (num-1)*cl; no divide (the A9 has none: a call) */
    if (addr + (uint32_t)(num - 1) * (uint32_t)cl > qmask) return 0;
    if (v->id == 1 && dbg_dmaflush) return 0;
    const uint8_t *src = (const uint8_t *)(v->usrc ? v->usrc : v->ubuf);
    if ((x & 0x6f000000u) == 0x6e000000u && v->id == 1) { memcpy(dbg_last6e, src, 32); dbg_last6e_qa = addr; }
    vif_unpacks++; if (rv_n && v->id) rv_unpack(addr, (uint32_t)num, (uint32_t)cl, (uint32_t)wl, (2u << vn) - 1);
    int usn = (x >> 14) & 1, ebits = 32 >> vl, nel = vn + 1, gap = 4 * (cl - wl), pos = 0;
    if (pld_on) { uint32_t nb = (uint32_t)(num * nel * ebits) >> 3; if (nb > 256) nb = 256; for (uint32_t o = 32; o < nb; o += 32) __builtin_prefetch(src + o); }
    { extern volatile uint32_t ee_ph; uint32_t k = vn | vl << 2 | usn << 4 | mode << 5 | (cl != wl) << 7 | v->id << 9;
      *ph_ptr() = 2u << 24 | k | 1u << 13; un_calls[k]++; un_el[k] += num; }
    uint32_t *q = (uint32_t *)((v->id ? hw_vu1_data : c->vu0mem) + addr * 16);
    if (ebits == 32 && nel == 4 && !mode && !gap) {          /* whole quadwords: copied inline (mostly 1-2) */
#ifdef __ARM_NEON
        for (int n = 0; n < num; n++) vst1q_u32(q + 4 * n, vld1q_u32((const uint32_t *)src + 4 * n));
#else
        memcpy(q, src, (size_t)num * 16);
#endif
        return 1; }
    const uint32_t *row = v->row;
#ifdef __ARM_NEON
    if (ebits < 32) { int done = unq_neon(&q, src, num, ebits, nel, usn, mode, gap, wl, &pos, row); src += done * nel * (ebits / 8); num -= done; }
#endif
    uint32_t r[4] = {0, 0, 0, 0}; if (mode) memcpy(r, row, 16);
    for (int n = 0; n < num; n++) {
        for (int e = 0; e < nel; e++) {
            uint32_t val;
            if (ebits == 32) memcpy(&val, src, 4);
            else if (ebits == 16) { uint16_t h; memcpy(&h, src, 2); val = usn ? h : (uint32_t)(int32_t)(int16_t)h; }
            else val = usn ? src[0] : (uint32_t)(int32_t)(int8_t)src[0];
            src += ebits / 8; q[e] = val + r[e];
        }
        q += 4;
        if (gap && ++pos == wl) { pos = 0; q += gap; }
    }
    return 1;
}
static inline __attribute__((always_inline)) void unpack_run__(R5900 *c, VifState *v) {
    if (__builtin_expect(DBGENV("CON_UNPCHK"), 0)) { unpack_check(c, v); return; }
    if (unq_dbg < 0) unq_dbg = getenv("CON_UNPHIST") || getenv("CON_UNPLOG") || getenv("CON_NOUNQLEAN");
    { static int tg = -1; if (tg < 0) tg = getenv("CON_UNQLEAN_TOGGLE") != NULL;      /* the general code every other 20 s */
      if (!unq_dbg && !(tg && ({ extern unsigned long long hw_frames; hw_frames / 1200 % 2 == 0; })) && unpack_lean(c, v)) return; }
    unpack_run_(c, v);
}
__attribute__((noinline)) static void unpack_check(R5900 *c, VifState *v) {
    {                     /* the fast path against the general code on the same input */
        static uint8_t m0[0x4000], m1[0x4000]; static unsigned long long n, bad; uint8_t *mem = v->id ? hw_vu1_data : c->vu0mem; uint32_t sz = v->id ? 0x4000 : 0x1000;
        uint32_t row0[4], row1[4]; memcpy(m0, mem, sz); memcpy(row0, v->row, 16);
        if (!unpack_lean(c, v)) unpack_run_(c, v); memcpy(m1, mem, sz); memcpy(row1, v->row, 16);
        memcpy(mem, m0, sz); memcpy(v->row, row0, 16); unq_off = 1; unpack_run_(c, v); unq_off = 0;
        if (memcmp(m1, mem, sz) || memcmp(row1, v->row, 16)) { if (bad++ < 10) fprintf(stderr, "[unpchk] MISMATCH code %08x cl %d wl %d mode %d\n", v->code, v->cl, v->wl, v->mode); }
        if (++n % 1000000 == 0) fprintf(stderr, "[unpchk] %llu unpacks compared, %llu differ\n", n, bad);
        return; }
}
static void unpack_run_(R5900 *c, VifState *v) {
    uint32_t x = v->code;
    if (rv_n && v->id) { uint32_t cl = v->cl ? v->cl : 1, wl = v->wl ? v->wl : 1, num = x >> 16 & 0xff, a = (x & 0x3ff) + (x >> 15 & 1 ? v->tops : 0); if (!num) num = 256;
        if (!(x >> 28 & 1) && wl <= cl && a + (num - 1) * cl < 0x400) rv_unpack(a, num, cl, wl, x >> 26 & 3 ? (2u << (x >> 26 & 3)) - 1 : 15); else rv_flush(3); }
    if (v->id == 1 && dbg_dmaflush) { dbg_flushes++; if ((x & 0x3ff) == 0x81 && ((x >> 24) & 0x6f) == 0x65) dbg_late++; dbg_dmaflush = 0;
        if (DBGENV("CON_UNPLOG") && (dbg_flushes & 1023) == 0) fprintf(stderr, "[vif] DMA-end flushes %lu, followed by a UV unpack %lu\n", dbg_flushes, dbg_late); }
    const uint32_t *usrc = v->usrc ? v->usrc : v->ubuf;
    if (((x >> 24) & 0x6f) == 0x6e && v->id == 1) { memcpy(dbg_last6e, usrc, 32); dbg_last6e_qa = (x & 0x3ff) + ((x >> 15) & 1 ? v->tops : 0); }
    int num = (x >> 16) & 0xff; if (!num) num = 256;
    int vn = (x >> 26) & 3, vl = (x >> 24) & 3, usn = (x >> 14) & 1, msk = (x >> 28) & 1;
    uint8_t *mem = v->id ? hw_vu1_data : c->vu0mem;
    uint32_t qmask = v->id ? 0x3ff : 0xff;
    uint32_t addr = x & 0x3ff;
    if (v->id && ((x >> 15) & 1)) addr += v->tops;
    int cl = v->cl ? v->cl : 1, wl = v->wl ? v->wl : 1;
    const uint8_t *src = (const uint8_t *)usrc;
    int bitpos = 0, ebits = 32 >> vl, nel = vn + 1;
    vif_unpacks++;
    { extern volatile uint32_t ee_ph; extern uint32_t un_calls[8192], un_el[8192];   /* CON_EESAMP: the format (path added below) */
      uint32_t k = vn | vl << 2 | usn << 4 | (v->mode & 3) << 5 | (cl != wl) << 7 | msk << 8 | v->id << 9; un_key = k; *ph_ptr() = 2u << 24 | k; un_calls[k]++; un_el[k] += num; }
    if (DBGENV("CON_UNPHIST")) {                 /* elements per format (vn vl usn mode gap msk), printed every 2^22 elements */
        static unsigned long long h[2048], tot, calls[2048]; int k = vn | vl << 2 | usn << 4 | (v->mode & 3) << 5 | (cl != wl) << 7 | msk << 8 | v->id << 9;
        h[k] += num; calls[k]++; tot += num;
        if (!(tot >> 22) ) {} else { tot = 0; fprintf(stderr, "[unphist]");
            for (int t = 0; t < 8; t++) { int b = 0; for (int i = 0; i < 2048; i++) if (h[i] > h[b]) b = i; if (!h[b]) break;
                fprintf(stderr, " V%d-%d%s m%d%s%s%s: %llu el / %llu calls;", (b & 3) + 1, 32 >> (b >> 2 & 3), b >> 4 & 1 ? "u" : "", b >> 5 & 3, b >> 7 & 1 ? " gap" : "", b >> 8 & 1 ? " MASK" : "", b >> 9 & 1 ? "" : " vif0", h[b], calls[b]); h[b] = 0; calls[b] = 0; }
            memset(h, 0, sizeof h); memset(calls, 0, sizeof calls); fprintf(stderr, "\n"); } }
    if (v->id && DBGENV("CON_UNPLOG")) { extern unsigned long long hw_frames; static int k; if (hw_frames > 3000 && k++ < 3000)
        fprintf(stderr, "[unpack] code %08x vn %d vl %d num %d addr %x (flg %d tops %x base %x ofst %x dbf %d) cl %d wl %d mode %d mask %d\n", x, vn, vl, num, addr & 0x3ff, (x >> 15) & 1, v->tops, v->base, v->ofst, v->dbf, cl, wl, v->mode, msk); }
    if (!msk && wl <= cl && vl != 3) {          /* every unpack the game does: each element writes its own data */
        int have = vn ? nel : 4, mode = v->mode, pos = 0;
        uint32_t *row = v->row, qa = addr;
        /* the destination does not wrap: plain pointer steps, a loop per element type with the count, signedness
           and row addition fixed (mode 0: as is, mode 1: plus ROW); runs of wl elements every cl quadwords */
        if (!unq_off && !vn && ebits == 32 && mode == 0 && addr + (uint32_t)((num - 1) / wl) * cl + (uint32_t)((num - 1) % wl) <= qmask) {
            UN_PATH(0);                                     /* S-32: one value into all four lanes */
            uint32_t *q = (uint32_t *)(mem + addr * 16); int gap = 4 * (cl - wl), pos = 0;
            const uint32_t *p = (const uint32_t *)src;
            for (int n = 0; n < num; n++, p++) {
                q[0] = q[1] = q[2] = q[3] = *p; q += 4;
                if (gap && ++pos == wl) { pos = 0; q += gap; }
            }
            return;
        }
        if (!unq_off && vn && mode < 2 && addr + (uint32_t)((num - 1) / wl) * cl + (uint32_t)((num - 1) % wl) <= qmask) {
            UN_PATH(0);
            uint32_t *q = (uint32_t *)(mem + addr * 16), r0 = row[0], r1 = row[1], r2 = row[2], r3 = row[3];
            int gap = 4 * (cl - wl);
#ifdef __ARM_NEON
            if (ebits < 32 && !DBGENV("CON_NOUNQNEON")) { int done = unq_neon(&q, src, num, ebits, nel, usn, mode, gap, wl, &pos, row);
                src += done * nel * (ebits / 8); num -= done; }
#endif
#define UNQ(T, NEL, ADD) do { const T *p = (const T *)src; \
            if (gap == 0) for (int n = 0; n < num; n++, p += NEL, q += 4) { \
                q[0] = (uint32_t)(int32_t)p[0] + (ADD ? r0 : 0); q[1] = (uint32_t)(int32_t)p[1] + (ADD ? r1 : 0); \
                if (NEL > 2) q[2] = (uint32_t)(int32_t)p[2] + (ADD ? r2 : 0); if (NEL > 3) q[3] = (uint32_t)(int32_t)p[3] + (ADD ? r3 : 0); } \
            else for (int n = 0; n < num; n++, p += NEL, q += 4) { \
                q[0] = (uint32_t)(int32_t)p[0] + (ADD ? r0 : 0); q[1] = (uint32_t)(int32_t)p[1] + (ADD ? r1 : 0); \
                if (NEL > 2) q[2] = (uint32_t)(int32_t)p[2] + (ADD ? r2 : 0); if (NEL > 3) q[3] = (uint32_t)(int32_t)p[3] + (ADD ? r3 : 0); \
                if (++pos == wl) { pos = 0; q += gap; } } \
            return; } while (0)
#define UNQ2(T, NEL) do { if (mode) UNQ(T, NEL, 1); else UNQ(T, NEL, 0); } while (0)
            if (ebits == 32) { if (nel == 4 && !mode && !gap) { memcpy(q, src, (size_t)num * 16); return; }
                               if (nel == 4) UNQ2(uint32_t, 4); if (nel == 3) UNQ2(uint32_t, 3); UNQ2(uint32_t, 2); }
            if (ebits == 16) { if (usn) { if (nel == 2) UNQ2(uint16_t, 2); if (nel == 3) UNQ2(uint16_t, 3); UNQ2(uint16_t, 4); }
                               else { if (nel == 2) UNQ2(int16_t, 2); if (nel == 3) UNQ2(int16_t, 3); UNQ2(int16_t, 4); } }
            if (usn) { if (nel == 2) UNQ2(uint8_t, 2); if (nel == 3) UNQ2(uint8_t, 3); UNQ2(uint8_t, 4); }
            else { if (nel == 2) UNQ2(int8_t, 2); if (nel == 3) UNQ2(int8_t, 3); UNQ2(int8_t, 4); }
#undef UNQ2
#undef UNQ
        }
#define UNP(ST, UT, NEL) do { for (int n = 0; n < num; n++) {                     /* constant element count: unrolled */ \
            uint32_t *q = (uint32_t *)(mem + (qa & qmask) * 16); \
            if (usn) { const UT *p = (const UT *)src + n * NEL; for (int e = 0; e < NEL; e++) q[e] = p[e]; } \
            else { const ST *p = (const ST *)src + n * NEL; for (int e = 0; e < NEL; e++) q[e] = (uint32_t)(int32_t)p[e]; } \
            if (++pos == wl) { pos = 0; qa += (uint32_t)(cl - wl); } \
            qa++; } return; } while (0)
        UN_PATH(1);
        if (mode == 0 && vn) switch (ebits * 8 + nel) {
        case 16 * 8 + 2: UNP(int16_t, uint16_t, 2);
        case 16 * 8 + 3: UNP(int16_t, uint16_t, 3);
        case 16 * 8 + 4: UNP(int16_t, uint16_t, 4);
        case 8 * 8 + 3: UNP(int8_t, uint8_t, 3);
        case 8 * 8 + 4: UNP(int8_t, uint8_t, 4);
        }
#undef UNP
        UN_PATH(2);
        for (int n = 0; n < num; n++) {
            uint32_t d[4], *q = (uint32_t *)(mem + (qa & qmask) * 16);
            if (ebits == 16) { const uint16_t *p = (const uint16_t *)src + n * nel; for (int e = 0; e < nel; e++) d[e] = usn ? p[e] : (uint32_t)(int16_t)p[e]; }
            else if (ebits == 8) { const uint8_t *p = src + n * nel; for (int e = 0; e < nel; e++) d[e] = usn ? p[e] : (uint32_t)(int8_t)p[e]; }
            else memcpy(d, src + n * nel * 4, (size_t)nel * 4);
            if (!vn) d[1] = d[2] = d[3] = d[0];
            if (mode == 1) for (int i = 0; i < have; i++) q[i] = d[i] + row[i];
            else if (mode == 2) for (int i = 0; i < have; i++) q[i] = row[i] += d[i];
            else for (int i = 0; i < have; i++) q[i] = d[i];
            if (++pos == wl) { pos = 0; qa += (uint32_t)(cl - wl); }
            qa++;
        }
        return;
    }
    UN_PATH(3);
    for (int n = 0; n < num; n++) {
        int pos = n % wl;
        uint32_t qa = (wl <= cl ? addr + (uint32_t)(n / wl) * cl + pos : addr + (uint32_t)n) & qmask;
        int has_data = wl <= cl || pos < cl;
        uint32_t d[4] = {0, 0, 0, 0}; int have = 0;
        if (has_data) {
            if (vl == 3) {                                                  /* V4-5: RGBA 5551 */
                uint32_t h = src[bitpos / 8] | src[bitpos / 8 + 1] << 8; bitpos += 16;
                d[0] = (h & 31) << 3; d[1] = ((h >> 5) & 31) << 3; d[2] = ((h >> 10) & 31) << 3; d[3] = ((h >> 15) & 1) << 7;
                have = 4;
            } else {
                for (int e = 0; e < nel; e++) {
                    uint32_t val;
                    const uint8_t *p = src + bitpos / 8;
                    if (ebits == 32) val = p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
                    else if (ebits == 16) { val = p[0] | p[1] << 8; if (!usn) val = (uint32_t)(int32_t)(int16_t)val; }
                    else { val = p[0]; if (!usn) val = (uint32_t)(int32_t)(int8_t)val; }
                    d[e] = val; bitpos += ebits;
                }
                if (vn == 0) { d[1] = d[2] = d[3] = d[0]; have = 4; }
                else have = nel;
            }
        }
        int ri = pos < 3 ? pos : 3;
        uint32_t *q = (uint32_t *)(mem + qa * 16);
        for (int i = 0; i < 4; i++) {
            int m = msk ? (int)((v->mask >> ((ri * 4 + i) * 2)) & 3) : 0;
            if (m == 0 && !has_data) m = 1;
            uint32_t val;
            if (m == 0) {
                if (i >= have) continue;                                    /* V2 z/w, V3 w: left as they were */
                val = d[i];
                if (v->mode == 1) val += v->row[i];
                else if (v->mode == 2) { v->row[i] += val; val = v->row[i]; }
            } else if (m == 1) val = v->row[i];
            else if (m == 2) val = v->col[ri];
            else continue;
            q[i] = val;
        }
    }
}

/* Deferred static unpacks. A mesh draw (0210 / 0220 / 0230) unpacks its model (UVs, positions, normals, index
   table, commands) from data passed by reference: model data that does not change. Those unpacks wait here; when the
   program runs, the draw is known by where its data came from (addresses, unpack settings, when those pages were last
   written), and a mesh already built for it is drawn as is: no unpacking, no VU1 run, no hashing. Otherwise (a new
   draw, another program, any other unpack) the waiting unpacks run first, in their order. Only mesh programs read
   these inputs, so skipped ones are not run later (CON_DEFERPOISON: fill what they would have written with garbage,
   to see whether anything reads it). CON_NODEFER: off. */
typedef struct { const uint32_t *src; uint32_t code, tops, mask, row[4], col[4], stamp; int cl, wl, mode, grp; } DefU;
#define DQ_N 48
static DefU dq[DQ_N]; static int dq_n, dq_grp, dq_pgrp, def_on = -1, def_poison; static R5900 *dq_c;
static unsigned long def_hit, def_miss, def_other, def_flushed;
typedef struct { uint64_t key; void *e, *fn; unsigned long resets; } DefMap;
#define DM_N 16384
static DefMap *dmap;
static void dq_apply(VifState *v, const DefU *d) {
    uint32_t code = v->code, tops = v->tops, mask = v->mask, row[4], col[4]; int cl = v->cl, wl = v->wl, mode = v->mode; const uint32_t *us = v->usrc;
    memcpy(row, v->row, 16); memcpy(col, v->col, 16);
    v->code = d->code; v->tops = d->tops; v->mask = d->mask; memcpy(v->row, d->row, 16); memcpy(v->col, d->col, 16); v->cl = d->cl; v->wl = d->wl; v->mode = d->mode; v->usrc = d->src;
    unpack_run(dq_c, v);
    v->code = code; v->tops = tops; v->mask = mask; memcpy(v->row, row, 16); memcpy(v->col, col, 16); v->cl = cl; v->wl = wl; v->mode = mode; v->usrc = us;
}
/* What VU1 memory holds from deferred unpacks: one descriptor per unpack still visible there (latest first per
   range), run (mat) or skipped. A draw's key covers the descriptors of its buffer as well as its own unpacks, since a
   draw may read what an earlier one unpacked (a shared UV buffer); before any other program and before any other
   unpack, the skipped ones are run, in their order. igen: unpacks into a buffer that were not deferred. */
typedef struct { DefU u; uint32_t a0, a1; int mat; } Desc;
#define DS_N 64
static int getenv_lazy(void) { static int l = -1; if (l < 0) l = getenv("CON_DEFERLAZY") != NULL; return l; }
static Desc ds[DS_N]; static int ds_n; static uint32_t igen[1024], depoch;
static void du_range(const DefU *d, uint32_t *a0, uint32_t *a1) {
    int num = (d->code >> 16) & 0xff; if (!num) num = 256; int cl = d->cl ? d->cl : 1, wl = d->wl ? d->wl : 1;
    *a0 = (d->code & 0x3ff) + ((d->code >> 15) & 1 ? d->tops : 0);
    *a1 = *a0 + (uint32_t)((num - 1) / wl) * cl + (num - 1) % wl;
}
static void ds_materialize(VifState *v) {               /* runs the skipped unpacks, in their order */
    for (int k = 0; k < ds_n; k++) if (!ds[k].mat) { dq_apply(v, &ds[k].u); ds[k].mat = 1; def_flushed++; }
}
static void ds_add(VifState *v, const DefU *d, int mat) {
    uint32_t a0, a1; du_range(d, &a0, &a1);
    for (int k = 0; k < ds_n; k++) if (ds[k].a0 == a0 && ds[k].a1 == a1) {     /* the same range written again: superseded */
        memmove(ds + k, ds + k + 1, (size_t)(ds_n - k - 1) * sizeof *ds); ds_n--; break; }
    if (ds_n == DS_N) { ds_materialize(v); ds_n = 0; depoch++; }              /* forget all: keys change, draws rebuild once */
    ds[ds_n].u = *d; ds[ds_n].a0 = a0; ds[ds_n].a1 = a1; ds[ds_n].mat = mat; ds_n++;
}
static void ds_inline(VifState *v) {                    /* an unpack that is not deferred is about to run (v->code) */
    ds_materialize(v);
    DefU t; t.code = v->code; t.tops = v->tops; t.cl = v->cl; t.wl = v->wl; uint32_t a0, a1; du_range(&t, &a0, &a1);
    for (int k = 0; k < ds_n; ) if (ds[k].a0 <= a1 && a0 <= ds[k].a1) { memmove(ds + k, ds + k + 1, (size_t)(ds_n - k - 1) * sizeof *ds); ds_n--; } else k++;
    igen[(v->code >> 15) & 1 ? v->tops & 0x3ff : 0]++;
}
static void dq_flush(VifState *v, int upto) {          /* runs the waiting unpacks of groups <= upto (-1: all), in order */
    int k = 0;
    if (dq_n && (upto < 0 || dq[0].grp <= upto)) ds_materialize(v);
    while (k < dq_n && (upto < 0 || dq[k].grp <= upto)) { dq_apply(v, &dq[k]); ds_add(v, &dq[k], 1); k++; }
    def_flushed += k; memmove(dq, dq + k, (size_t)(dq_n - k) * sizeof *dq); dq_n -= k;
}
static void dq_poison(const DefU *d) {
    int num = (d->code >> 16) & 0xff; if (!num) num = 256; int cl = d->cl ? d->cl : 1, wl = d->wl ? d->wl : 1;
    uint32_t a = (d->code & 0x3ff) + ((d->code >> 15) & 1 ? d->tops : 0);
    for (int n = 0; n < num; n++) { uint32_t q = (a + (uint32_t)(n / wl) * cl + n % wl) & 0x3ff, *p = (uint32_t *)(hw_vu1_data + q * 16); p[0] = p[1] = p[2] = p[3] = 0x7fbadbadu; }
}
int hle_gpumesh_ex(VU *v, uint32_t prog, void *known); extern void *gm_last_e; extern unsigned long gm_resets, gm_epoch; void *vu1_fn_cur(uint32_t pc);
static int def_run(VifState *v, uint32_t pc) {         /* 1: done here */
    int g = dq_pgrp, m = 0;
    if (dq_n && dq[0].grp < g) dq_flush(v, g - 1);
    while (m < dq_n && dq[m].grp == g) m++;
    if (!m || (pc != 0x210 && pc != 0x220 && pc != 0x230 && pc != 0x240)) { def_other++; ds_materialize(v); dq_flush(v, g); return 0; }
    uint64_t key = 1469598103934665603ull ^ pc;
    #define DK(x) key = (key ^ (uint64_t)(x)) * 1099511628211ull
    #define DU(d) do { DK((uintptr_t)(d)->src); DK((d)->code); DK((d)->tops); DK((d)->cl | (d)->wl << 8 | (d)->mode << 16); DK((d)->stamp); \
        if ((d)->code & 0x10000000u) { DK((d)->mask); for (int i_ = 0; i_ < 4; i_++) { DK((d)->row[i_]); DK((d)->col[i_]); } } else if ((d)->mode) for (int i_ = 0; i_ < 4; i_++) DK((d)->row[i_]); } while (0)
    uint32_t tb = dq[0].tops & 0x3ff;
    DK(vu1.top); DK(vu1.itop); DK(igen[tb]); DK(depoch);
    for (int k = 0; k < ds_n; k++) if (((ds[k].u.code >> 15) & 1) && (ds[k].u.tops & 0x3ff) == tb) DU(&ds[k].u);
    for (int k = 0; k < m; k++) DU(&dq[k]);
    #undef DU
    #undef DK
    DefMap *s = &dmap[(key ^ key >> 29) & (DM_N - 1)];
    void *fn = vu1_fn_cur(pc);
    if (s->key == key && s->e && s->resets == gm_epoch && s->fn == fn && fn) {
        if (hle_gpumesh_ex(&vu1, pc, s->e)) {
            for (int k = 0; k < m; k++) { if (def_poison > 0) dq_poison(&dq[k]); ds_add(v, &dq[k], 0); }
            memmove(dq, dq + m, (size_t)(dq_n - m) * sizeof *dq); dq_n -= m; def_hit++; return 1; }
    }
    dq_flush(v, g); gm_last_e = NULL;
    vu_run(&vu1, pc);
    if (gm_last_e) { s->key = key; s->e = gm_last_e; s->resets = gm_epoch; s->fn = fn; }
    def_miss++;
    return 1;
}
/* The VIF keeps unpacking while VU1 runs (the game unpacks texture coordinates into the output buffer
   of the program it just started), so a program runs when the VIF reaches a command that waits for it. */
/* static piece replay (CON_REPLAY): what recording notes while a piece runs */
static uint8_t rp_sh[1024 * 16] __attribute__((aligned(16)));   /* what the recorded piece's unpacks wrote: a program run on the CPU may write over it */
static unsigned long rp_why[8], rp_stops, rp_dry[2]; static int rp_cpu, rp_rec, rp_bad, rp_skip, rp_dskip, rp_nm; static uint32_t rp_wr[32], rp_rd[32]; static uint8_t rp_ln[1024];   /* rp_ln: lanes written */        /* rp_wr: VU1 quadwords unpacked into */
typedef struct { uint32_t pc, top, itop; void *e, *fn; } RpM;   /* pc ~0: GS packets sent DIRECT, e the data, top their quadwords */
#define RP_MAXM 96
static RpM rp_m[RP_MAXM];
/* VU1's two buffers in the game's worlds: 0x100-0x27a and 0x27b-0x3f5 (BASE 0x100, OFFSET 0x17b). rp_flp: the piece recorded does not care which of
   the two is current: its unpacks go inside the current buffer by TOPS, or outside both; its meshes read nothing else there; see rp_flip */
#define FL_B 0x100u
#define FL_O 0x17bu
#define FL_E (FL_B + 2 * FL_O)
static int rp_flp;
/* What of the state left by earlier pieces a piece reads before it sets it itself: rp_dep, 1: ROW (an unpack with STMOD), 2: ITOP (a program started);
   rp_sets: which of them it sets. The rest is not part of the record's key (it differed for most pieces recorded again, once the buffers were dealt with) */
static int rp_dep, rp_sets;
#define RP_MAXL 2048
static uint32_t rp_lv[RP_MAXL][5]; static int rp_nl; static uint16_t rp_lvn[RP_MAXM];   /* per mesh: its live inputs the piece unpacked: addr | lanes << 12, the words */
void *vu1_fn_cur(uint32_t pc);
static void rp_note_unpack(VifState *v) {
    if (v->code & 0x10000000u) { rp_bad = 1; rp_why[0]++; return; }                      /* masked: may keep old lanes */
    DefU t; t.code = v->code; t.tops = v->tops; t.cl = v->cl; t.wl = v->wl; uint32_t a0, a1; du_range(&t, &a0, &a1);
    int cl = v->cl ? v->cl : 1, wl = v->wl ? v->wl : 1, num = (v->code >> 16) & 0xff; if (!num) num = 256;
    if (a1 > 0x3ff || wl > cl) { rp_bad = 1; rp_why[1]++; return; }
    if (v->mode) { if (!(rp_sets & 1)) rp_dep |= 1; if (v->mode == 2) rp_sets |= 1; }
    if ((v->code >> 15) & 1 ? a1 >= v->tops + FL_O : a1 >= FL_B && a0 < FL_E) rp_flp = 0;
    uint8_t ln = (uint8_t)((v->code >> 26 & 3) ? (1u << (((v->code >> 26) & 3) + 1)) - 1 : 15);         /* V2, V3: the other lanes keep their values (S: one value to all four) */
    for (int k = 0; k < num; k++) { uint32_t a = a0 + (uint32_t)(k / wl * cl + k % wl); rp_wr[a >> 5] |= 1u << (a & 31); rp_ln[a] |= ln; }   /* cl > wl: the gaps keep their values */
}
int hle_water(VU *v, const uint32_t *W); void hle_water_row(VU *v);
static void vif_vu1_wait(VifState *v) {
    if (!v->pend) return;
    v->pend = 0;
    if (v->id == 1 && def_on > 0 && def_run(v, v->pend_pc)) return;
    if (v->id == 1 && rp_rec) {
        uint32_t pc = v->pend_pc;
        if ((pc != 0x210 && pc != 0x220 && pc != 0x230 && pc != 0x240) || rp_nm == RP_MAXM) { rp_bad = 1; rp_why[2]++; }
        { extern void *gm_last_known; gm_last_known = NULL; } gm_last_e = NULL; RpM *m = &rp_m[rp_nm < RP_MAXM ? rp_nm : RP_MAXM - 1]; m->pc = pc; m->top = vu1.top; m->itop = vu1.itop;
        vu_run(&vu1, pc);
        { extern void *gm_last_known; if (!gm_last_e) { gm_last_e = gm_last_known; rp_cpu = 1; } }
        if (!gm_last_e) { rp_bad = 1; rp_why[3]++; }                                         /* drawn on the CPU: not repeatable */
        m->e = gm_last_e; m->fn = vu1_fn_cur(pc);
        if (m->e) { extern int gm_reads_list(const void *, uint32_t, uint16_t *, int); uint16_t la[64]; int k = gm_reads_list(m->e, pc, la, 64), c0 = rp_nl;
            if (pc != 0x230 && k == 64) rp_flp = 0; if (m->top != FL_B && m->top != FL_B + FL_O) rp_flp = 0;
            for (int j = 0; j < k; j++) { uint32_t a = la[j]; if (a - FL_B < 2 * FL_O) rp_flp = 0; if (!(rp_wr[a >> 5] >> (a & 31) & 1)) { rp_rd[a >> 5] |= 1u << (a & 31); continue; } if (rp_ln[a] != 15) rp_rd[a >> 5] |= 1u << (a & 31);
                int dup = 0; for (int x = c0; x < rp_nl; x++) if ((rp_lv[x][0] & 0x3ff) == a) dup = 1;
                if (dup) continue; if (rp_nl == RP_MAXL) { rp_bad = 1; break; }
                rp_lv[rp_nl][0] = a | (uint32_t)rp_ln[a] << 12; memcpy(&rp_lv[rp_nl][1], rp_sh + a * 16, 16);
                for (int l = 0; l < 4; l++) if (!(rp_ln[a] >> l & 1)) rp_lv[rp_nl][1 + l] = 0;   /* lanes the piece left: not its own */
                rp_nl++; }
            rp_lvn[rp_nm < RP_MAXM ? rp_nm : RP_MAXM - 1] = (uint16_t)(rp_nl - c0); }
        rp_nm++;
        return; }
    vu_run(&vu1, v->pend_pc);
    if (__builtin_expect(v->pend_pc == 0x1c0, 0) && v->id == 1) hle_water_row(&vu1);
}
static void rp_shadow(const VifState *v) {
    int cl = v->cl ? v->cl : 1, wl = v->wl ? v->wl : 1, num = (v->code >> 16) & 0xff; if (!num) num = 256;
    DefU t; t.code = v->code; t.tops = v->tops; t.cl = v->cl; t.wl = v->wl; uint32_t a0, a1; du_range(&t, &a0, &a1);
    if (a1 > 0x3ff) return;
    for (int k = 0; k < num; k++) { uint32_t a = a0 + (uint32_t)(k / wl * cl + k % wl); memcpy(rp_sh + a * 16, hw_vu1_data + a * 16, 16); }
}
static inline void unpack_now(R5900 *c, VifState *v) { int rec = v->id == 1 && rp_rec; if (rec) rp_note_unpack(v); if (v->id == 1 && def_on > 0) { if (dq_n) dq_flush(v, -1); ds_inline(v); } unpack_run(c, v); if (rec && !rp_bad) rp_shadow(v);
    if (v->pend && v->id == 1 && (v->code & 0x3ff) + (v->code >> 15 & 1 ? v->tops : 0) == (vu1.top == 0x27b ? 0x181u : 0x2fcu)) v->uvd = 1; }
static int seq_on = -1; static char seq_buf[2048]; static int seq_len;
static int rp_rerun; static const struct RpE *rp_rr_e; static uint32_t rp_rr_j; static int rp_rrk = -1, rp_rr_stop = -1, rp_abort; static uint32_t rp_abort_j; void *gm_known_next; uint32_t gm_known_pc;
int rp_ctx_now(void); static void rp_lanes(uint8_t *d, const uint32_t *sq, uint32_t len, uint32_t ln); int con_ab4(void); int con_ab4old(void);
static void rp_words(uint32_t *d, const uint16_t *wo, const uint32_t *wv, uint32_t k, int pld);
int vif_seg_static; static int ps_on = -1; static unsigned long ps_ms[2][2], ps_pieces, ps_words, ps_cut; static uint64_t ps_ns[2];   /* CON_PIECESTAT */
static int rp_rr_next(uint32_t pc);
static void vif_mscal(R5900 *c, VifState *v, uint32_t pc) {
    vif_mscals++;
    if (ps_on > 0 && v->id == 1) ps_ms[vif_seg_static][pc == 0x210 || pc == 0x220 || pc == 0x230 || pc == 0x240]++;
    if (seq_on < 0) seq_on = getenv("CON_SEQLOG") != NULL;
    if (seq_on > 0 && v->id == 1) { extern unsigned long long hw_frames; static int k; if (hw_frames > 4000 && k++ < 300) fprintf(stderr, "[seq] %04x itop %03x:%s\n", pc, v->itops & 0x3ff, seq_buf); seq_len = 0; seq_buf[0] = 0; }
    if (v->id == 0) { vu0_run_ee(c, pc); return; }
    vif_vu1_wait(v);
    vu1.top = v->tops & 0x3ff; vu1.itop = v->itops & 0x3ff; if (!(rp_sets & 2)) rp_dep |= 2;
    if (DBGENV("CON_UNPLOG")) { extern unsigned long long hw_frames; static int k; if (hw_frames > 3000 && k++ < 1000) fprintf(stderr, "[mscal] pc %x top %x itop %x\n", pc, vu1.top, vu1.itop); }
    v->dbf ^= 1; v->tops = v->base + (v->dbf ? v->ofst : 0);
    if (v->id == 1 && rp_rerun && rp_rr_e && rp_rr_next(pc)) return;   /* the record knows each program's mesh: no hashing in the rerun; past the refused one: stop */
    if (v->id == 1 && rp_skip > 0) { rp_skip--; return; }           /* already drawn by a replay */
    v->pend = 1; v->pend_pc = pc; v->uvd = 0;
    if (v->id == 1) { dq_pgrp = dq_grp++;
        if (def_on > 0) { extern unsigned long long hw_frames; static unsigned long long f0; if (hw_frames - f0 >= 300) { f0 = hw_frames;
            if (getenv("CON_DEFERLOG")) fprintf(stderr, "[defer] mesh draws: %lu from cache, %lu built or run; %lu other programs; %lu unpacks run late\n", def_hit, def_miss, def_other, def_flushed);
            def_hit = def_miss = def_other = def_flushed = 0; } } }
}

/* CON_SEQLOG: per VU1 program start, the unpacks since the last one: destination, size, static (read in place from
   data passed by reference) or not */
static void seq_note(VifState *v, int st) {
    if (v->id != 1 || seq_len > 1900) return;
    uint32_t x = v->code, a = (x & 0x3ff) + (((x >> 15) & 1) ? v->tops : 0); int num = (x >> 16) & 0xff;
    seq_len += sprintf(seq_buf + seq_len, " %c%03x+%d/%02x", st ? 'S' : 'i', a, num ? num : 256, (x >> 24) & 0x7f);
}
/* Feed words of a VIF stream. */
static void vif_words(R5900 *c, VifState *v, const uint32_t *w, int n) {
    for (int i = 0; i < n; i++) {
        if (__builtin_expect(rp_abort, 0)) return;
        if (v->cmd_left >= 4 && (v->cmd == 0x50 || v->cmd == 0x51) && !v->qn && n - i >= 4) {   /* DIRECT data: whole quadwords in bulk */
            int k = (n - i < v->cmd_left ? n - i : v->cmd_left) & ~3;
            if (v->id == 1 && rp_rec) { if (rp_nm == RP_MAXM || k != v->cmd_left) { rp_bad = 1; rp_why[5]++; } else { RpM *m = &rp_m[rp_nm++]; m->pc = ~0u; m->e = (void *)(w + i); m->top = (uint32_t)k / 4; m->itop = 0; m->fn = NULL; rp_lvn[rp_nm - 1] = 0; } }
            if (v->id == 1 && rp_dskip > 0) rp_dskip--;                     /* sent by a replay already */
            else gsw_gif(0, w + i, k / 4);
            v->cmd_left -= k; i += k - 1;
            continue;
        }
        if (v->cmd_left > 0 && v->cmd >= 0x60) {                           /* UNPACK data: in bulk */
            int k = n - i < v->cmd_left ? n - i : v->cmd_left, m = k < 1040 - v->un ? k : 1040 - v->un;
            if (!v->un && k == v->cmd_left && k <= 1040) {                  /* the whole command is here: no copy */
                v->usrc = w + i; v->cmd_left = 0; i += k - 1;
                if (seq_on > 0) seq_note(v, vif_seg_static);
                if (def_on < 0) { def_on = getenv("CON_DEFER") != NULL && getenv("CON_HLECHECK") == NULL && (dmap = calloc(DM_N, sizeof *dmap)) != NULL; def_poison = getenv("CON_DEFERPOISON") != NULL; }
                if (v->id == 1 && vif_seg_static && def_on > 0 && v->mode < 2 && dq_n < DQ_N) {
                    DefU *d = &dq[dq_n++]; d->src = v->usrc; d->code = v->code; d->tops = v->tops; d->mask = v->mask; memcpy(d->row, v->row, 16); memcpy(d->col, v->col, 16);
                    d->cl = v->cl; d->wl = v->wl; d->mode = v->mode; d->grp = dq_grp; dq_c = c;
                    { extern uint32_t ee_pgw[EE_PAGES]; size_t o = (size_t)((const uint8_t *)v->usrc - c->ram), e = o + (size_t)k * 4 - 1; uint32_t s = 0;
                      if (o < EE_TOP && e < EE_TOP) for (size_t pg = o >> 12; pg <= e >> 12; pg++) if (ee_pgw[pg] > s) s = ee_pgw[pg];
                      d->stamp = s; }
                    v->usrc = NULL; continue; }
                unpack_now(c, v); v->usrc = NULL;
                continue;
            }
            if (m > 0) { memcpy(v->ubuf + v->un, w + i, (size_t)m * 4); v->un += m; }
            v->cmd_left -= k; i += k - 1;
            if (!v->cmd_left) { if (seq_on > 0) seq_note(v, 0); unpack_now(c, v); }
            continue;
        }
        uint32_t x = w[i];
        if (!x && !v->cmd_left) continue;                                   /* NOP (padding): nothing to do */
        if (v->cmd_left > 0) {
            int cmd = v->cmd;
            if (cmd == 0x50 || cmd == 0x51) {                               /* DIRECT data: whole quadwords */
                v->qbuf[v->qn++] = x;
                if (v->qn == 4) { if (v->id == 1 && rp_rec) { rp_bad = 1; rp_why[5]++; } gsw_gif(0, v->qbuf, 1); v->qn = 0; }
            } else if (cmd == 0x4a) {                                       /* MPG data: microcode words */
                uint8_t *code = v->id ? hw_vu1_code : hw_vu0_code; uint32_t sz = v->id ? 0x4000 : 0x1000;
                memcpy(code + (v->mpg_at & (sz - 1)), &x, 4);
                v->mpg_at += 4;
            } else if (cmd == 0x20) v->mask = x;                            /* STMASK */
            else if (cmd == 0x30) v->row[v->sub++ & 3] = x;                 /* STROW */
            else if (cmd == 0x31) v->col[v->sub++ & 3] = x;                 /* STCOL */
            else if (cmd >= 0x60) {                                         /* UNPACK data */
                if (v->un < 1040) v->ubuf[v->un++] = x;
                if (v->cmd_left == 1) unpack_now(c, v);
            }
            v->cmd_left--;
            continue;
        }
        if (__builtin_expect(x == 0x0400012cu, 0) && v->pend && v->pend_pc == 0x1b0 && v->id == 1 && i >= 2 && n - i >= 639 && w[i + 1] == 0x6120012cu && !v->mode && v->cl == v->wl && !rp_rerun && rp_skip <= 0) {
            vif_vu1_wait(v); if (rp_rec) { rp_bad = 1; rp_why[2]++; }                         /* a patch of water: all its 32 runs at once (hle_water.c) */
            if (hle_water(&vu1, w + i - 2)) { v->itops = 600; vu1.itop = 600; rp_sets |= 2; v->cmd = 0x14; i += 638; continue; } }
        int cmd = (x >> 24) & 0x7f; PLD(w + i + 16);
        if (v->id == 1) { vif_ring[vif_ring_n++ & 63] = x; vif_ring_tops[(vif_ring_n - 1) & 63] = v->tops; }
        v->cmd = cmd; v->num = (x >> 16) & 0xff; v->imm = x & 0xffff; v->code = x; v->sub = 0;
        if (v->pend && (cmd == 0x10 || cmd == 0x11 || cmd == 0x13 || cmd == 0x4a || cmd == 0x50 || cmd == 0x51)) vif_vu1_wait(v);
        switch (cmd) {
        case 0x01: v->cl = x & 0xff; v->wl = (x >> 8) & 0xff;                          /* STCYCL */
            if (v->id && DBGENV("CON_UNPLOG")) { extern unsigned long long hw_frames; static int k; if (hw_frames > 3000 && k++ < 3000) fprintf(stderr, "[stcycl] %08x\n", x); } break;
        case 0x02: rp_flp = 0; v->ofst = x & 0x3ff; v->dbf = 0; v->tops = v->base; break;          /* OFFSET */
        case 0x03: rp_flp = 0; v->base = x & 0x3ff; break;                                         /* BASE */
        case 0x04: v->itops = x & 0x3ff; if (v->id) rp_sets |= 2; break;                                        /* ITOP */
        case 0x05: v->mode = x & 3; break;                                             /* STMOD */
        case 0x06: if (DBGENV("CON_GSLOG")) { static int k; if (k++ < 20) fprintf(stderr, "[vif%d] MSKPATH3 %d\n", v->id, (x >> 15) & 1); } break;
        case 0x14: case 0x15: vif_mscal(c, v, (x & 0xffff) * 8); break;                /* MSCAL / MSCALF */
        case 0x17: vif_vu1_wait(v); vif_mscal(c, v, v->id ? vu1.pc : 0); break;        /* MSCNT */
        case 0x20: v->cmd_left = 1; break;                                             /* STMASK */
        case 0x30: if (v->id) rp_sets |= 1; v->cmd_left = 4; break;
        case 0x31: v->cmd_left = 4; break;                                  /* STROW / STCOL */
        case 0x4a: if (v->id == 1 && rp_rec) { rp_bad = 1; rp_why[4]++; } v->cmd_left = (v->num ? v->num : 256) * 2; v->mpg_at = (uint32_t)v->imm * 8;      /* MPG */
            { extern void vu1_code_dirty_at(uint32_t), vu0_code_dirty(void); if (v->id) vu1_code_dirty_at(v->mpg_at); else vu0_code_dirty(); } break;
        case 0x50: case 0x51:                              /* DIRECT / DIRECTHL */
            v->cmd_left = (v->imm ? v->imm : 65536) * 4; v->qn = 0; break;
        default:
            if (cmd >= 0x60) { v->cmd_left = unpack_words(v, x); v->un = 0; if (!v->cmd_left) unpack_now(c, v); }
            break;
        }
    }
}

/* ---------------- GS worker ----------------
 * GIF packets from all three paths and the vblanks go through a ring to one thread that owns the GIF and
 * GS state (and the GPU front end), so the GS runs beside the EE as on the PS2. CON_GSSYNC=1: inline. */
#include <pthread.h>
#ifdef __vita__
#include <psp2/kernel/threadmgr.h>
#endif
#define GSW_WORDS (2u << 20)                    /* 8 MB ring of 32-bit words; records are whole quadwords (texture data goes by address: 16 MB left the heap short) */
#define GSW_CHUNK 16384u                        /* most quadwords in one record */
enum { GSW_WRAP = 1, GSW_GIF, GSW_KICK, GSW_VSYNC, GSW_MESH, GSW_GIFREF, GSW_MFLUSH, GSW_PIECE, GSW_FRAME, GSW_GIFRUN, GSW_WATER, GSW_GIFLIST };
typedef struct { int left, nreg, reg_i, flg, has_ad; uint64_t regs; } FinScan;
/* (23 Dec) A texture is sent as a list the game made once: links of 4096 bytes one behind the other (a "next" tag, 255 quadwords), ~370 a frame in a
   fight, which all three threads took link by link though nothing in them changes. A run of them on pages unwritten for half a second is now one record:
   the game thread remembers it by its first tag's address (rm_tab) and only looks at its pages' marks, the DMA thread passes it on with its holds,
   the GS worker goes through its links as before and gives the holds up. CON_NORUNS=1: off; CON_RUNCHECK=1: each use against the tags and marks. */
#define RUN_W 1024u                                     /* words from link to link; 1020 of them data */
typedef struct RunFx RunFx; typedef struct { const uint32_t *p; uint32_t n, lim; int fk; FinScan s0, s1; RunFx *fx; uint32_t st[]; } RunM;       /* p: the first link's data; lim: its pages' last writes are not after this vblank; st: each link's, as rp_stamp; fk, s0, s1 (DMA thread): what fin_scan makes of it */
static uint32_t *gsw_ring; static uint32_t gsw_w, gsw_r;   /* free-running word counters */
static int gsw_mode = -1;                       /* 0 inline, 1 worker thread */
static uint32_t fr_done, fr_put; uint64_t fr_wait_ns; unsigned fr_wait_n;   /* game frames the GS worker has finished / handed over (gs_frame_limit) */
uint64_t gs_priv_snap[0x18];                    /* privileged registers as of the vblank being shown */

/* quadwords of one path; IMAGE data goes to the GS in bulk */
static void gif_feed(GifState *g, const uint32_t *q, int nq) {
    while (nq > 0) {
        if (g->active && g->flg == 2 && g->left > 0) {
            int k = nq < g->left ? nq : g->left;
            gs_image((const uint64_t *)q, 2 * k);
            g->left -= k; q += 4 * k; nq -= k;
            continue;
        }
        if (g->active && g->flg == 0 && g->left > 0) {               /* PACKED: the rest of the tag's data in one go */
            int k = nq < g->left ? nq : g->left;
            gs_packed_n(q, k, g->regs, g->nreg, &g->reg_i);
            g->left -= k; q += 4 * k; nq -= k;
            continue;
        }
        gif_qword(g, q); q += 4; nq--;
    }
}

static void gsw_kick(const uint32_t *q, uint32_t nq) {
    extern int gs_mesh(const uint32_t *q, uint32_t nq);            /* a whole-mesh strip packet: gs_gpu.inc */
    if (gs_mesh(q, nq)) return;
    gif[2].active = 0; gif[2].left = 0; gif[2].eop = 0; gif_feed(&gif[2], q, (int)nq);
}
extern const StSeg *st_get(const PBat *b, uint32_t *ns);
/* a replayed piece in one record (gpu.h PBat): its entries drawn as the records per mesh would have been */
static void gsw_piece(const uint32_t *h) {
    extern void gs_mesh_lights(const void *), gs_mesh_one(const MeshE *, int, int, const float *, const float (*)[16], int); extern uint32_t gs_mesh_prog;
    static const float e0[4] = {0, 0, 0, 1.0f / 16}; static float tmp[MESH_MAXB][16] __attribute__((aligned(16)));
    const PRec *r = (const PRec *)(h + 4); const PBat *b = r->b; const uint32_t *q = (const uint32_t *)(r + 1), *pk = q; q += 4 * r->npk;
    if (!(r->f & PR_SAMELT)) { gs_mesh_lights(q); q += 4 * LT_N; }
    const float (*M)[16] = (const float (*)[16])(const void *)q; uint32_t end = h[2] >> 16;
    const StSeg *sg = NULL; uint32_t ns = 0; if (!(h[2] & 0xffff) && end == b->n) sg = st_get(b, &ns);
    for (uint32_t i = h[2] & 0xffff; i < end; i++) {
        if (ns && sg->i0 == i) {                            /* a run of meshes as one, ready in GPU memory (gs_gpu.inc st_get) */
            const MeshE *e = &sg->sm; const float (*rm)[16] = M + sg->mi[0]; if (ns > 1) __builtin_prefetch(sg + 1);
            if (!sg->contig) { for (uint32_t k = 0; k < e->nb; k++) memcpy(tmp[k], M[sg->mi[k]], 64); rm = (const float (*)[16])tmp; }
            for (int k = sg->kind == 2; k >= 0; k--) {
                gs_mesh_one(e, k, b->pl, e->env[k] ? r->env : e0, rm, r->f & PR_NOLIM); gif[2].active = 0; gif[2].left = 0; gif[2].eop = 0;
                if (k) { gs_mesh_prog = 0x220; gsw_kick(pk, r->npk); } }
            i = sg->i1 - 1u; sg++; ns--; continue; }
        const PEnt *x = &b->ent[i]; uint32_t kind = x->a & 3;
        if (i + 2 < end) {                                  /* a mesh's head (count, PRIM), first box and UV range: four lines of its 650 bytes */
            const MeshE *n = b->ent[i + 2].p; __builtin_prefetch((const uint8_t *)n + 28);
            if (gs_pld && (b->ent[i + 2].a & 3)) { __builtin_prefetch(n->c); __builtin_prefetch(n->e); __builtin_prefetch(&n->nv); __builtin_prefetch(M[b->mi[b->ent[i + 2].a >> 2]]); __builtin_prefetch(M[b->mi[b->ent[i + 2].a >> 2]] + 8); } }
        if (!kind) { gif_feed(&gif[0], x->p, (int)(x->a >> 2)); continue; }
        const MeshE *e = x->p; const uint8_t *mi = b->mi + (x->a >> 2); const float (*rm)[16] = M + mi[0];
        for (uint32_t k = 1; k < e->nb; k++) if (mi[k] != mi[0] + k) { for (k = 0; k < e->nb; k++) memcpy(tmp[k], M[mi[k]], 64); rm = (const float (*)[16])tmp; break; }
        for (int k = kind == 2; k >= 0; k--) {
            gs_mesh_one(e, k, b->pl, e->env[k] ? r->env : e0, rm, r->f & PR_NOLIM);
            gif[2].active = 0; gif[2].left = 0; gif[2].eop = 0;
            if (k) { gs_mesh_prog = 0x220; gsw_kick(pk, r->npk); } }
    }
}
void gs_infl_sub(const void *p, size_t bytes);
/* S to PATH3 on the GS worker, its holds with it; fx (gs_lists.inc, 24 Dec): what is known of it, whole transfers go in one go */
#include "fx_src.h"
extern RunFx *gs_fx_get(RunFx **, const FxSrc *, uint32_t), *gs_fx_ref(const FxSrc *, uint32_t); extern void gs_fx_span(const RunFx *, uint32_t *, uint32_t *, uint32_t *, uint32_t *), gs_fx_end(const RunFx *), gs_fx_trash(RunFx *);
extern int gs_fx_do(RunFx *, int, int *, int *, int *, int *, uint64_t *);
extern RunFx *gs_fx_more(const RunFx *);
extern uint32_t gs_refs_run(const FxSrc *, uint32_t, uint32_t, uint32_t, uint8_t *);
#define FX_NEXT() do { fx = gs_fx_more(fx); if (fx) gs_fx_span(fx, &a, &b, &o0, &o1); } while (0)      /* its next part, further on */
static inline uint32_t gif_open(void) { return gif[1].active && gif[1].left > 0 ? gif[1].flg == 2 ? (uint32_t)gif[1].left : ~0u : 0; }      /* of a transfer's data still to come */
/* CON_RFPROF=1: ns by part (lookup, one go, pieces, tags and the rest, holds given up) and counts, [0] with gs_refs_run, [1] without */
int rf_on = -1; uint64_t rf_ns[2][5], rf_c[2][5]; extern int gs_rr_on;
#define RF(k) do { if (__builtin_expect(rf_on > ((k) != 4), 0)) { uint64_t n_ = k_now_ns(); rf_ns[!gs_rr_on][k] += n_ - rf_t; rf_c[!gs_rr_on][k]++; rf_t = n_; } } while (0)
static uint64_t rf_t;
static void ref_feed(const FxSrc *S, RunFx *fx, int kind) {
    if (rf_on < 0) rf_on = getenv("CON_RFPROF") ? atoi(getenv("CON_RFPROF")) : 0; RF(0);
    extern int gs_img_ref; extern uint32_t gs_img_stamp, gs_img_cap; extern const uint8_t *gs_img_rec, *gs_img_end; GifState *g = &gif[1];
    uint8_t own[FXS_N]; int k = 0, cmp = 0; uint32_t a = 0, b = 0, o0 = 0, o1 = 0, n = S->n; if (fx) gs_fx_span(fx, &a, &b, &o0, &o1);
    uint32_t x = 0, i = 0, e = S->at[n]; memset(own, 0, n);  /* own: pieces whose hold a recorded one has taken over */
    while (x < e) {
        if (fx && !cmp && x == a) {
            int d = g->active && g->left > 0 ? 0 : gs_fx_do(fx, kind, &g->nloop, &g->eop, &g->flg, &g->nreg, &g->regs);
            RF(1); if (d == 1) { g->left = 0; g->active = 1; g->reg_i = 0; g->rl = g->nloop * g->nreg; memset(own + o0, 1, o1 - o0); x = b; }
            if (d == 2) cmp = 1; else if (d == 1) FX_NEXT(); else fx = NULL;
            if (x >= e) break;
        }
        while (S->at[i + 1] <= x) i++;
        if (g->active && g->flg == 2 && g->left > 0) {       /* image data: as many pieces as there are, in one call (gs.c) */
            uint32_t m = (cmp && b > x ? b : fx && !cmp && a > x ? a : e) - x; if (m > (uint32_t)g->left) m = (uint32_t)g->left;
            RF(3); m = gs_refs_run(S, i, x, m, own); if (m) RF(2);
            if (m) { g->left -= (int)m; x += m; if (cmp && x == b) { gs_fx_end(fx); cmp = 0; FX_NEXT(); } continue; }
        }
        uint32_t q = x - S->at[i], m = S->at[i + 1] - x; const uint32_t *p = S->p[i];
        if (fx && !cmp && a - x < m) m = a - x;
        if (cmp && b > x && b - x < m) m = b - x;
        if (m == 0) continue;
        if (i + 1 < n) { __builtin_prefetch(S->p[i + 1]); __builtin_prefetch(S->p[i + 1] + 8); }
        gs_img_ref = 1; gs_img_stamp = S->st[i]; gs_img_cap = ~0u; gs_img_rec = own[i] ? NULL : (const uint8_t *)p; gs_img_end = (const uint8_t *)(p + 4 * (S->at[i + 1] - S->at[i]));
        const int im_ = g->active && g->flg == 2 && g->left > 0; RF(3); gif_feed(g, p + 4 * q, (int)m); if (im_) RF(2); else RF(3); gs_img_ref = 0; x += m;
        if (!gs_img_rec) own[i] = 1;
        if (cmp && x == b) { gs_fx_end(fx); cmp = 0; FX_NEXT(); }
    }
    gs_img_rec = NULL; for (i = 0; i < n; i++) if (!own[i]) k = 1;
    if (k) { __atomic_thread_fence(__ATOMIC_RELEASE); for (i = 0; i < n; i++) if (!own[i]) gs_infl_sub(S->p[i], (S->at[i + 1] - S->at[i]) * 16); }
    RF(4);
}
static FxSrc fx_src;                                       /* (the GS worker's) */
static void run_feed(const RunM *r) {                   /* GS worker: a run's links, each as a GSW_GIFREF record */
    if (rf_on > 0) rf_t = k_now_ns(); FxSrc *S = &fx_src; S->n = r->n; for (uint32_t i = 0; i < r->n; i++) { S->p[i] = r->p + RUN_W * i; S->at[i] = 255 * i; S->st[i] = r->st[i]; } S->at[r->n] = 255 * r->n;
    uint32_t left = gif_open(); ref_feed(S, left < 255u * r->n ? gs_fx_get((RunFx **)&r->fx, S, left) : NULL, 0);
}
static void list_feed(const uint32_t *q, uint32_t n) {  /* GS worker: a GSW_GIFLIST record's pieces */
    if (rf_on > 0) rf_t = k_now_ns(); FxSrc *S = &fx_src; uint32_t x = 0; S->n = n; for (uint32_t i = 0; i < n; i++, q += 4) { S->p[i] = (const uint32_t *)(uintptr_t)((uint64_t)q[0] | (uint64_t)q[1] << 32); S->at[i] = x; x += q[2]; S->st[i] = q[3]; } S->at[n] = x;
    ref_feed(S, gs_fx_ref(S, gif_open()), 1);
}
static void gsw_run(const uint32_t *h) {
    const uint32_t *q = h + 4; { extern uint32_t gs_rec_kind, gs_rec_len; gs_rec_kind = h[0] & 15; gs_rec_len = h[1]; extern uint32_t gs_rec_no; gs_rec_no++; }
    { static int lg = -1; static uint32_t n0; extern unsigned long long hw_frames; if (lg < 0) lg = getenv("CON_RECLOG") ? atoi(getenv("CON_RECLOG")) : 0;      /* CON_RECLOG=<vblank>: the records of a frame from there, with the image data still open before each */
      if (__builtin_expect(lg > 0, 0) && hw_frames >= (unsigned)lg && n0 < 900) { static const char *const kn[16] = {"", "wrap", "GIF", "kick", "VSYNC", "mesh", "REF", "mflush", "piece", "frame", "RUN", "water", "LIST"}; uint32_t k = h[0] & 15; n0++;
          uint32_t qw = k == GSW_GIF ? h[1] : k == GSW_GIFREF ? h[2] : 0, pc = 1; if (k == GSW_GIFLIST) { pc = h[2]; for (uint32_t i = 0; i < pc; i++) qw += q[4 * i + 2]; } if (k == GSW_GIFRUN) { const RunM *r = (const RunM *)(uintptr_t)((uint64_t)q[0] | (uint64_t)q[1] << 32); pc = r->n; qw = 255 * pc; }
          fprintf(stderr, "[rec] %s%u %u qw in %u, open %d\n", kn[k], h[0] >> 4 & 3, qw, pc, gif[1].active ? gif[1].left : 0); } }
    switch (h[0] & 15) {
    case GSW_GIF: {
        extern int gph_on;
        if (gph_on > 0) {   /* CON_GSPHASE: GIF records by path and first tag kind (gr_* in the report) */
            extern uint64_t gr_ns[64], gr_n[64], gr_q[64], gr_tags[64];
            GifState *g = &gif[h[0] >> 4]; int path = (h[0] >> 4) & 3, kind;
            if (g->active && g->left > 0) kind = 8 + (g->flg & 3);                    /* continues a tag: 8 packed, 9 reglist, 10/11 image */
            else { uint32_t lo1 = q[1]; int flg = lo1 >> 26 & 3, pre = lo1 >> 14 & 1, pr = (lo1 >> 15) & 7;
                   kind = flg == 0 ? (pre ? pr : 7) : flg == 1 ? 12 : 13; }                /* 0-6 packed with PRIM type, 7 packed no PRE, 12 reglist, 13 image */
            int k = path * 16 + kind; int nt = 0;
            { const uint32_t *t = q; int left = (int)h[1]; if (!(g->active && g->left > 0)) while (left > 0) { uint32_t nl = t[0] & 0x7fff, fl = t[1] >> 26 & 3, nr = t[1] >> 28; if (!nr) nr = 16;
                  int d = fl == 0 ? (int)(nl * nr) : fl == 1 ? (int)((nl * nr + 1) / 2) : (int)nl; nt++; t += 4 * (1 + d); left -= 1 + d; } }
            uint64_t t0 = k_now_ns(); gif_feed(g, q, (int)h[1]);
            gr_ns[k] += k_now_ns() - t0; gr_n[k]++; gr_q[k] += h[1]; gr_tags[k] += nt;
        } else gif_feed(&gif[h[0] >> 4], q, (int)h[1]);
        break; }
    case GSW_KICK: { extern uint32_t gs_mesh_prog; gs_mesh_prog = h[2]; gsw_kick(q, h[1]); break; }
    case GSW_PIECE: gsw_piece(h); break;
    case GSW_GIFREF: {                                              /* PATH3 data read in place (texture uploads), then released */
        extern int gs_img_ref; extern uint32_t gs_img_stamp, gs_img_cap;
        const uint32_t *p = (const uint32_t *)(uintptr_t)((uint64_t)q[0] | (uint64_t)q[1] << 32);
        gs_img_ref = 1; gs_img_stamp = q[2]; gs_img_cap = q[3];
        extern const uint8_t *gs_img_rec, *gs_img_end; gs_img_rec = (const uint8_t *)p; gs_img_end = (const uint8_t *)(p + 4 * (size_t)h[2]);   /* its hold: gs.c may take it over (gs_img_rec = NULL) */
        gif_feed(&gif[1], p, (int)h[2]); gs_img_ref = 0;
        if (gs_img_rec) infl_add(p, (size_t)h[2] * 4, gref_c, -1);
        gs_img_rec = NULL; break; }
    case GSW_GIFRUN: run_feed((const RunM *)(uintptr_t)((uint64_t)q[0] | (uint64_t)q[1] << 32)); break;
    case GSW_GIFLIST: list_feed(q, h[2]); break;
    case GSW_MESH: { extern void gs_mesh_gpu(const void *rec); gs_mesh_gpu(q); gif[2].active = 0; gif[2].left = 0; gif[2].eop = 0; break; }
    case GSW_WATER: { extern void gs_water(const void *); gs_water(q); gif[2].active = 0; gif[2].left = 0; gif[2].eop = 0; break; }
    case GSW_MFLUSH: { extern void gs_mesh_flush(void), gs_mark(volatile int *); gs_mesh_flush();
        if (h[2]) { volatile int *p = (volatile int *)(uintptr_t)((uint64_t)q[0] | (uint64_t)q[1] << 32); if (h[2] == 1) gs_mark(p); else __atomic_store_n(p, 1, __ATOMIC_RELEASE); } break; }
    case GSW_FRAME: { extern void frame_lag(int); frame_lag(1); } __atomic_store_n(&fr_done, h[2], __ATOMIC_RELEASE); break;
    case GSW_VSYNC: { static int tg = -1; if (tg < 0) tg = getenv("CON_GSPLD_TOGGLE") != NULL;      /* off in every other 1200 vblanks */
        if (tg) { extern unsigned long long hw_frames; int on = (int)((hw_frames / 1200) & 1) == 0; if (on != gs_pld) { gs_pld = on; fprintf(stderr, "[gspld] %s at vblank %llu\n", on ? "on" : "off", hw_frames); } } }
        memcpy(gs_priv_snap, q, sizeof gs_priv_snap); gs_vsync(); break;
    }
}

#include "ws_names.h"
volatile uint8_t ws_site; static uint32_t ws_cnt[WS_N]; static uint64_t ws_t0;
static uint32_t dj_cum[32], ee_cum[32], dj_vp[0x800];     /* the DMA and the game thread's phases (dj_ph, ee_ph), and the VU1 programs of the first */
volatile uint8_t rs_site; static uint32_t ws_cum[WS_N], rs_cum[32];        /* rs_site: the render thread's command (gl_render.c), 1 + its code; cum: since the start, for ws_gap */
#ifdef CON_PROF_EXCL          /* (profiling build) the game functions of each frame, for [slow] */
static uint16_t wf_r[16384]; static uint32_t wf_w, wf_r0; static uint64_t wf_sum;
int ws_fns(char *o, int n, double ms, uint32_t smp) {
    static uint16_t h[65536]; uint32_t w = wf_w, k0 = w - wf_r0 > 16384 ? w - 16384 : wf_r0; wf_r0 = w; uint64_t s = 0; for (int i = 0; i < 16384; i++) s += ee_prof[i]; uint32_t calls = (uint32_t)(s - wf_sum); wf_sum = s;
    if (!o) return 0; memset(h, 0, sizeof h); for (uint32_t i = k0; i != w; i++) h[wf_r[i & 16383]]++;
    int k = snprintf(o, (size_t)n, "; %u calls; functions:", calls);
    for (int j = 0; j < 6; j++) { int b = 0; for (int i = 1; i < 65536; i++) if (h[i] > h[b]) b = i; if (!h[b] || k > n - 80) break; k += snprintf(o + k, (size_t)(n - k), " %s %.1f,", ee_func_table[b].name, h[b] * ms / (smp ? smp : 1)); h[b] = 0; }
    return k;
}
#endif
static void *ws_main(void *arg) { (void)arg;
#ifdef __vita__
    /* on another core, above everything: at the default priority it ran only while the threads slept, and so saw the GS worker idle 50-78% of the
       time when it was busy all of it (22 Dec: "the GS worker needs only ~13 ms" came from that) */
    { extern void k_pin_core(int), k_cpu_reg(int); k_cpu_reg(5); const char *e = getenv("CON_SITES_CORE"); k_pin_core(e ? atoi(e) : 0); sceKernelChangeThreadPriority(sceKernelGetThreadId(), 64); }
#endif
    int us = getenv("CON_SITES_US") ? atoi(getenv("CON_SITES_US")) : 100;
    for (;;) { k_sleep_us(us); int s = ws_site; if (s < WS_N) ws_cnt[s]++, ws_cum[s]++; rs_cum[rs_site & 31]++;
        uint32_t d = dj_ph; dj_cum[d >> 24 & 31]++; if ((d >> 24 & 31) == 1) dj_vp[d >> 3 & 0x7ff]++; ee_cum[ee_ph >> 24 & 31]++;
#ifdef CON_PROF_EXCL
        if (!(ee_ph >> 24)) wf_r[wf_w++ & 16383] = (uint16_t)ee_fn;
#endif
    } return NULL; }
/* CON_SITES: the largest parts of the time since the last call (between two shown frames), as shares of ms: for the [gap] lines */
int ws_gap(char *o, int n, double ms) {
    static const char *const nm[WS_N] = {WS_NAMES}; static const char *const rn[] = {"idle", "draw", "texture", "texture free", "target new", "target free", "target write", "target read", "present", "present pixels", "sync", "target copy", "texture patch", "texture check"};
    static uint32_t pw[WS_N], pr[32], pd[32], pe[32], pv[0x800]; uint32_t w[WS_N], r[32], d[32], e[32], t = 0; int k = 0, vb = 0; uint32_t vn = 0; extern const char *ee_ph_name(int);
    for (int i = 0; i < 32; i++) d[i] = dj_cum[i] - pd[i], pd[i] += d[i], e[i] = ee_cum[i] - pe[i], pe[i] += e[i];
    if (d[1]) for (int i = 0; i < 0x800; i++) { uint32_t x = dj_vp[i] - pv[i]; pv[i] += x; if (x > vn) { vn = x; vb = i; } }
    for (int i = 0; i < WS_N; i++) t += w[i] = ws_cum[i] - pw[i], pw[i] += w[i]; for (int i = 0; i < 32; i++) r[i] = rs_cum[i] - pr[i], pr[i] += r[i];
#ifdef CON_PROF_EXCL
    if (!o || !t) ws_fns(NULL, 0, 0, 0);
#endif
    if (o) o[0] = 0; if (!t || !o) return 0;
    k += snprintf(o + k, n - k, "GS worker in"); for (int j = 0; j < 5; j++) { int b = 1; for (int i = 2; i < WS_N; i++) if (w[i] > w[b]) b = i; if (!w[b]) break; k += snprintf(o + k, n - k, " %s %.0f,", nm[b] ? nm[b] : "?", w[b] * ms / t); w[b] = 0; }
    k += snprintf(o + k, n - k, " renderer in"); for (int j = 0; j < 4; j++) { int b = 1; for (int i = 2; i < 32; i++) if (r[i] > r[b]) b = i; if (!r[b]) break; k += snprintf(o + k, n - k, " %s %.0f,", b < 14 ? rn[b] : b == 20 ? "shader" : b == 21 ? "wait for the GPU" : "?", r[b] * ms / t); r[b] = 0; }
    d[5] = e[5] = 0; k += snprintf(o + k, n - k, " DMA in"); for (int j = 0; j < 6; j++) { int b = 0; for (int i = 1; i < 32; i++) if (d[i] > d[b]) b = i; if (!d[b]) break; k += snprintf(o + k, n - k, " %s %.0f,", b ? ee_ph_name(b) : "other", d[b] * ms / t); if (b == 1) k += snprintf(o + k, n - k, " (%04x %.0f),", vb << 3, vn * ms / t); d[b] = 0; }
    k += snprintf(o + k, n - k, " game in"); for (int j = 0; j < 4; j++) { int b = 0; for (int i = 1; i < 32; i++) if (e[i] > e[b]) b = i; if (!e[b]) break; k += snprintf(o + k, n - k, " %s %.0f,", ee_ph_name(b), e[b] * ms / t); e[b] = 0; }
#ifdef CON_PROF_EXCL
    k += ws_fns(o + k, n - k, ms, t);
#endif
    return k; }

void ws_stats(void) {                         /* every 5 s: ms per second of the worker's time in each part, without the parts inside it */
    static const char *const nm[WS_N] = {WS_NAMES}; static int on = -1; uint64_t now = k_now_ns();
    if (on < 0) { on = getenv("CON_SITES") != NULL; if (on) { pthread_t t; pthread_create(&t, NULL, ws_main, NULL); } ws_t0 = now; return; }
    if (!on) return;
    uint32_t c[WS_N], tot = 0; for (int i = 0; i < WS_N; i++) tot += c[i] = ws_cnt[i], ws_cnt[i] = 0;
    if (!tot) return;
    fprintf(stderr, "  [sites] %u samples in %.2f s; ms per second:", tot, (now - ws_t0) / 1e9); ws_t0 = now;
    for (int n = 0; n < WS_N; n++) { int b = 0; for (int i = 1; i < WS_N; i++) if (c[i] > c[b]) b = i; if (!c[b]) break; fprintf(stderr, " %s %.1f,", nm[b], c[b] * 1000.0 / tot); c[b] = 0; }
    fprintf(stderr, "\n");
    extern const char *ee_ph_name(int); for (int t = 0; t < 2; t++) { static uint32_t p[2][32]; uint32_t x[32]; volatile uint32_t *q = t ? ee_cum : dj_cum;     /* the DMA and the game thread the same way */
        for (int i = 0; i < 32; i++) { x[i] = q[i] - p[t][i]; p[t][i] += x[i]; } if (!t) x[5] = 0;
        fprintf(stderr, "  [%s phases] ms per second:", t ? "game" : "DMA"); for (int n = 0; n < 20; n++) { int b = 0; for (int i = 1; i < 32; i++) if (x[i] > x[b]) b = i; if (!x[b]) break; fprintf(stderr, " %s %.1f,", b ? ee_ph_name(b) : "other", x[b] * 1000.0 / tot); x[b] = 0; }
        fprintf(stderr, "\n"); }
}

int con_ab4(void);
uint64_t gsw_idle_ns, gsw_full_ns;            /* CON_TIMING: GS worker waiting for work, EE waiting for ring space */
int gs_pld = 1;
static void *gsw_main(void *arg) {
    (void)arg; gs_pld = getenv("CON_NOGSPLD") == NULL;
    k_pin_core(1);
    extern uint32_t lu_rel_any;
    extern void gs_lu_release_pages(void);
    for (;;) {
        if (__builtin_expect(__atomic_load_n(&lu_rel_any, __ATOMIC_ACQUIRE), 0)) gs_lu_release_pages();
        uint32_t r = gsw_r, w = __atomic_load_n(&gsw_w, __ATOMIC_ACQUIRE);
        if (r == w) { ws_site = 0; uint64_t t = k_now_ns(); WAIT_IN(1, t); k_sleep_us(100); WAIT_OUT(1); gsw_idle_ns += k_now_ns() - t; continue; }
        const uint32_t *h = gsw_ring + (r & (GSW_WORDS - 1));
        uint32_t len = (h[0] & 15) == GSW_WRAP ? GSW_WORDS - (r & (GSW_WORDS - 1)) : 4 + 4 * h[1];
        if (gs_pld) for (uint32_t o = 0, n = len < 64 ? len : 64; o < n + 16; o += 8) __builtin_prefetch(h + 8 + o);   /* this record's first lines, or it and the next one's head */
        static const uint8_t ws_of[16] = {0, 0, 1, 3, 5, 4, 2, 4, 4, 0, 2, 4, 2}; ws_site = ws_of[h[0] & 15];
        if ((h[0] & 15) != GSW_WRAP) { extern int gph_on; extern uint64_t gph_ns[10], gph_n[10]; uint64_t t0 = gph_on > 0 ? k_now_ns() : 0; gsw_run(h);
            if (t0) { uint64_t dt = k_now_ns() - t0; gph_ns[3] += dt; gph_n[3]++;
                if ((h[0] & 15) == GSW_KICK) { int k = h[2] == 0x210 ? 8 : 9; gph_ns[k] += dt; gph_n[k]++; }
                { extern uint64_t gph_ty_ns[16], gph_ty_n[16], gph_pg_ns[0x800], gph_pg_n[0x800]; gph_ty_ns[h[0] & 15] += dt; gph_ty_n[h[0] & 15]++;
                  if ((h[0] & 15) == GSW_KICK) { gph_pg_ns[(h[2] >> 3) & 0x7ff] += dt; gph_pg_n[(h[2] >> 3) & 0x7ff]++; } } } }
        __atomic_store_n(&gsw_r, r + len, __ATOMIC_RELEASE);
    }
    return NULL;
}

static void gsw_start(void) {
    gsw_mode = getenv("CON_GSSYNC") ? 0 : 1;
    if (!gsw_mode) return;
    uint8_t *m = malloc(GSW_WORDS * 4 + 16);
    gsw_ring = (uint32_t *)(((uintptr_t)m + 15) & ~(uintptr_t)15);
    pthread_t th; pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setstacksize(&at, 2u << 20);
    pthread_create(&th, &at, gsw_main, NULL);
#ifdef _WIN32
    { extern void prof_sample_thread(pthread_t); if (!getenv("CON_SAMPLE_EE")) prof_sample_thread(th); }
#endif
}

/* Short laps (22 Dec): a ring used end to end puts every record on memory that has long left the L2 (a miss per 32 bytes written, again when
   read). When the reader is close behind, the writer starts over early, on lines still in the cache. CON_NOSHORTLAP=1: whole laps. */
#define LAP_MIN (128u << 10)                                /* words before the start may be used again: 512 KB */
#define LAP_LAG (32u << 10)                                 /* the reader at most this far behind */
static unsigned long lap_n[2], lap_sk[2];                   /* early starts and the words skipped: GS ring, capture ring */
static int lap_on(void) { static int on = -1; if (on < 0) on = getenv("CON_NOSHORTLAP") == NULL; return on && con_ab4() != 2; }
/* room for a record of nq quadwords (header in the first 4 words); NULL: run inline */
static uint32_t *gsw_room(uint32_t type, uint32_t nq) {
    if (gsw_mode < 0) gsw_start();
    if (!gsw_mode) return NULL;
    uint32_t need = 4 + 4 * nq;
    for (;;) {
        uint32_t w = gsw_w, used = w - __atomic_load_n(&gsw_r, __ATOMIC_ACQUIRE);
        uint32_t pos = w & (GSW_WORDS - 1), tail = GSW_WORDS - pos;
        if (__builtin_expect(pos >= LAP_MIN && used <= LAP_LAG && tail > 4 && need < LAP_MIN / 2, 0) && lap_on()) {   /* (the start is free: the reader is past it in this lap) */
            gsw_ring[pos] = GSW_WRAP; __atomic_store_n(&gsw_w, w + tail, __ATOMIC_RELEASE); lap_n[0]++; lap_sk[0] += tail; continue; }
        if (need > tail) {                                  /* not enough before the end: skip to the start */
            if (GSW_WORDS - used >= tail) { gsw_ring[pos] = GSW_WRAP; __atomic_store_n(&gsw_w, w + tail, __ATOMIC_RELEASE); continue; }
        } else if (GSW_WORDS - used >= need) { uint32_t *h = gsw_ring + pos; h[0] = type; h[1] = nq; return h; }
        EE_PH_IN(6, 0); uint64_t t = k_now_ns(); k_sleep_us(100); gsw_full_ns += k_now_ns() - t; EE_PH_OUT();   /* full: the GS is behind */
    }
}
/* Early FINISH: the FINISH register write is found as its packet is queued, and the interrupt is raised then, not
   when the GS worker reaches it. The game waits for FINISH before its next frame's logic; everything after it
   (flips, uploads, readbacks) goes through the same queue in order, so the logic may overlap the worker's tail.
   gs_fin_early counts the FINISHes raised this way: the worker skips that many. CON_NOEARLYFIN=1: off;
   CON_EARLYFIN_TOGGLE=1: off in every other 10 s (A/B in one scene). */
static FinScan fin_sc[3]; static unsigned long fin_hits;
int gs_fin_early;
static int fin_on(void) {
    static int on = -1, tog;
    if (on < 0) { on = !getenv("CON_NOEARLYFIN"); tog = getenv("CON_EARLYFIN_TOGGLE") != NULL; }
    return on && !(tog && (k_now_ns() / 10000000000ull) % 2 == 0);
}
static void fin_scan(FinScan *s, const uint32_t *q, uint32_t nq) {   /* always tracks the packets; raises only when on */
    int on = fin_on();
    while (nq) {
        if (s->left <= 0) {                                         /* a GIFtag, read as gif_qword reads it */
            uint64_t lo = q[0] | (uint64_t)q[1] << 32;
            int nloop = lo & 0x7fff; s->flg = (lo >> 58) & 3; s->nreg = (lo >> 60) & 15; if (!s->nreg) s->nreg = 16;
            s->regs = q[2] | (uint64_t)q[3] << 32;
            s->left = s->flg == 0 ? nloop * s->nreg : s->flg == 1 ? (nloop * s->nreg + 1) / 2 : nloop;
            s->reg_i = 0; s->has_ad = 0;
            if (s->flg == 0) for (int i = 0; i < s->nreg; i++) if ((s->regs >> (4 * i) & 15) == 0xe) s->has_ad = 1;
            q += 4; nq--; continue;
        }
        if (s->has_ad) {                                            /* PACKED with A+D: look at each A+D */
            if (on && (s->regs >> (4 * s->reg_i) & 15) == 0xe && (q[2] & 0xff) == 0x61) {
                __atomic_fetch_add(&gs_fin_early, 1, __ATOMIC_SEQ_CST); gs_raise(1); fin_hits++;
            }
            if (++s->reg_i == s->nreg) s->reg_i = 0;
            s->left--; q += 4; nq--; continue;
        }
        uint32_t k = nq < (uint32_t)s->left ? nq : (uint32_t)s->left;
        s->left -= k; q += 4 * k; nq -= k;
    }
}
/* CON_PIECECHECK=1: every piece about to go as one record is first made both ways without sending either, and the two streams are compared as
   the worker would see them: packets, meshes with their pass, lights, matrices and env */
static int pc_mode; static uint64_t pc_h; static uint32_t pc_nev; static uint32_t pc_lt[4 * LT_N]; static uint32_t pc_buf[4096] __attribute__((aligned(16)));   /* 1: the old way, 2: as one record; neither is sent */
static void pc_mix(const void *p, size_t n) { const uint32_t *w = p; for (n /= 4; n--; w++) pc_h = (pc_h ^ *w) * 0x100000001b3ull, pc_h ^= pc_h >> 31; }
static void pc_mesh(const MeshE *e, uint32_t pass, uint32_t pl, const float *env, const float (*rm)[16]) {
    uint32_t t[4] = {(uint32_t)(uintptr_t)e, pass, pl, 5}; pc_mix(t, 16); pc_mix(env, 16); pc_mix(pc_lt, sizeof pc_lt); pc_mix(rm, 64 * (size_t)e->nb); pc_nev++; }
static void pc_note(const uint32_t *h) {
    const uint32_t *q = h + 4; uint32_t ty = h[0] & 15;
    if (ty == GSW_GIF || ty == GSW_KICK) { uint32_t t = ty == GSW_KICK ? 2 : 4 + (h[0] >> 4); pc_mix(&t, 4); pc_mix(q, 16 * (size_t)h[1]); pc_nev++; }
    else if (ty == GSW_MESH) { const MeshRec *r = (const MeshRec *)q; if (!(r->plit & MR_SAMELT)) memcpy(pc_lt, r->lt, sizeof pc_lt); pc_mesh(r->e, r->pass, r->plit & 1, r->env, MR_M(r)); }
    else if (ty == GSW_PIECE) {
        static const float e0[4] = {0, 0, 0, 1.0f / 16}; const PRec *r = (const PRec *)q; const PBat *b = r->b; const uint32_t *p = (const uint32_t *)(r + 1), *pk = p; p += 4 * r->npk;
        if (!(r->f & PR_SAMELT)) { memcpy(pc_lt, p, sizeof pc_lt); p += 4 * LT_N; }
        for (uint32_t i = h[2] & 0xffff; i < h[2] >> 16; i++) { const PEnt *x = &b->ent[i]; uint32_t kind = x->a & 3;
            if (!kind) { uint32_t t = 4; pc_mix(&t, 4); pc_mix(x->p, 16 * (size_t)(x->a >> 2)); pc_nev++; continue; }
            const MeshE *e = x->p; float M[MESH_MAXB][16]; for (int k = 0; k < e->nb; k++) memcpy(M[k], p + 16 * b->mi[(x->a >> 2) + k], 64);
            for (int k = kind == 2; k >= 0; k--) { pc_mesh(e, (uint32_t)k, b->pl, e->env[k] ? r->env : e0, (const float (*)[16])M);
                if (k) { uint32_t t = 2; pc_mix(&t, 4); pc_mix(pk, 16 * (size_t)r->npk); pc_nev++; } } } }
    else { pc_h ^= ty; pc_nev++; }
}
static void gsw_commit(const uint32_t *h) { if (__builtin_expect(pc_mode, 0)) { pc_note(h); return; } __atomic_store_n(&gsw_w, gsw_w + 4 + 4 * h[1], __ATOMIC_RELEASE); }
/* a model mesh for the GPU (hle_mesh.c), in order with the packets */
void *gsw_mesh_room(uint32_t nq, uint32_t prog) { uint32_t *h = gsw_room(GSW_MESH, nq); if (!h) return NULL; h[2] = prog; return h + 4; }
void *gsw_water_room(void) { uint32_t *h = gsw_room(GSW_WATER, 5); if (!h) return NULL; h[2] = 0x1c0; return h + 4; }
/* room for a PATH1 packet its maker writes itself (vu_native.c); no FINISH in it. NULL: no worker */
uint32_t *gsw_kick_room(uint32_t nq) { extern uint32_t vu1_cur_prog; uint32_t *h = gsw_room(GSW_KICK, nq); if (!h) return NULL; h[2] = vu1_cur_prog; return h + 4; }
void gsw_kick_commit(uint32_t *p) { fin_sc[2].left = 0; gsw_commit(p - 4); }
void gsw_mesh_commit(void *p) { fin_sc[2].left = 0; gsw_commit((uint32_t *)p - 4); }
void *gsw_piece_room(uint32_t nq, uint32_t range) {
    if (__builtin_expect(pc_mode == 2, 0)) { pc_buf[0] = GSW_PIECE; pc_buf[1] = nq; pc_buf[2] = range; return 4 + 4 * nq <= 4096 ? pc_buf + 4 : NULL; }
    uint32_t *h = gsw_room(GSW_PIECE, nq); if (!h) return NULL; h[2] = range; return h + 4; }
void gsw_piece_commit(void *p) { if (__builtin_expect(pc_mode == 2, 0)) { pc_note(pc_buf); return; } fin_sc[2].left = 0; gsw_commit((uint32_t *)p - 4); }
/* before the meshes' memory is reused: nothing queued, batched or waiting for the render thread refers to them */
void gsw_mesh_retire(void) {
    extern void gsw_drain(void), gq_drain(void);
    uint32_t *h = gsw_room(GSW_MFLUSH, 0); if (h) gsw_commit(h);
    gsw_drain(); gq_drain();
}
/* sets *p when nothing sent before reads the mesh store (or, records: the replay's) any more: in the background */
static void gsw_mark(volatile int *p, uint32_t kind) { uint32_t *h = gsw_room(GSW_MFLUSH, 1); if (!h) { *p = 1; return; }
    h[2] = kind; h[4] = (uint32_t)(uintptr_t)p; h[5] = (uint32_t)((uint64_t)(uintptr_t)p >> 32); h[6] = h[7] = 0; gsw_commit(h); }
void gsw_mesh_fence(volatile int *p) { gsw_mark(p, 1); }
void gsw_drain(void) { while (__atomic_load_n(&gsw_r, __ATOMIC_ACQUIRE) != gsw_w) k_sleep_us(100); }

/* (24 Dec) A texture that lies in RAM in one block is sent in pieces where some of its pages are read from a kept copy: the DMA thread sends the pieces that
   follow each other in RAM as one record (gs_lists.inc works on the whole). CON_NOGIFLIST=1: a record each, as before. */
#define LI_N 64
static struct { uint32_t n, next; uint32_t q[4 * LI_N]; } li; static unsigned long li_n, li_p;
static void li_flush(void) {
    if (!li.n) return;
    uint32_t *h = gsw_room(GSW_GIFLIST | 1u << 4, li.n); h[2] = li.n; h[3] = 0; memcpy(h + 4, li.q, 16 * li.n); gsw_commit(h); li_n++; li_p += li.n; li.n = 0;
}
static int li_add(const uint32_t *d, uint32_t nq, uint32_t ea, uint32_t stamp, uint32_t cap, R5900 *c) {      /* ea: where the game has it */
    static int on = -1; if (on < 0) on = !getenv("CON_NOGIFLIST"); if (gsw_mode < 0) gsw_start();
    if (!on || !gsw_mode || stamp >= cap) { li_flush(); return 0; }
    if (li.n && (li.n == LI_N || ea != li.next)) li_flush();
    fin_scan(&fin_sc[1], d, nq); infl_add(d, (size_t)nq * 4, c, 1);
    uint32_t *q = li.q + 4 * li.n++; q[0] = (uint32_t)(uintptr_t)d; q[1] = (uint32_t)((uint64_t)(uintptr_t)d >> 32); q[2] = nq; q[3] = stamp; li.next = ea + 16 * nq; return 1;
}
static void gsw_gif(int path, const uint32_t *q, uint32_t nq) {     /* path 0: PATH2, 1: PATH3 */
    if (path == 1 && gref_on && nq) {                               /* unchanged RAM: the worker reads it in place */
        uint32_t *h = gsw_room(GSW_GIFREF | 1u << 4, 1);
        if (h) { h[2] = nq; h[4] = (uint32_t)(uintptr_t)q; h[5] = (uint32_t)((uint64_t)(uintptr_t)q >> 32); h[6] = gref_stamp; h[7] = gref_cap;
            fin_scan(&fin_sc[1], q, nq); infl_add(q, (size_t)nq * 4, gref_c, 1); gsw_commit(h); return; } }
    while (nq) {
        uint32_t k = nq < GSW_CHUNK ? nq : GSW_CHUNK;
        uint32_t *h = gsw_room(GSW_GIF | (uint32_t)path << 4, k);
        if (!h) gif_feed(&gif[path], q, (int)k);
        else { volatile uint32_t *pp = ph_ptr(); uint32_t sv = *pp; *pp = 27u << 24 | (uint32_t)path; memcpy(h + 4, q, 16 * k); *pp = 28u << 24 | (uint32_t)path; fin_scan(&fin_sc[path], q, k); gsw_commit(h); *pp = sv; }
        q += 4 * k; nq -= k;
    }
}

/* PATH3 DMA data at EE address addr */
static void gsw_gif_mem(R5900 *c, uint32_t addr, uint32_t n) {
    while (n) {
        uint32_t k = n < GSW_CHUNK ? n : GSW_CHUNK;
        uint8_t *p = ee_ptr(c, addr);
        if (p && ee_ptr(c, addr + 16 * k - 1) == p + 16 * k - 1) gsw_gif(1, (const uint32_t *)p, k);
        else { k = 1; uint32_t q[4]; for (int i = 0; i < 4; i++) q[i] = ee_rd32(c, addr + 4 * i); gsw_gif(1, q, 1); }
        addr += 16 * k; n -= k;
    }
}

static void gsw_vsync_now(const void *priv) {
    uint32_t *h = gsw_room(GSW_VSYNC, sizeof gs_priv_snap / 16);
    if (!h) { memcpy(gs_priv_snap, priv, sizeof gs_priv_snap); gs_vsync(); return; }
    memcpy(h + 4, priv, sizeof gs_priv_snap); gsw_commit(h);
}
static int dj_put(int kind, R5900 *c, int ch, uint32_t chcr, uint32_t madr, uint32_t qwc, uint32_t tadr);
uint64_t vs_tq[256]; static uint32_t vs_tw;                /* when the game's side reached each vblank; gs_vsync takes them in the same order */
void frame_lag(int t);
static void gsw_frame_now(uint32_t n) { frame_lag(0); uint32_t *h = gsw_room(GSW_FRAME, 0); if (!h) { fr_done = n; return; } h[2] = n; gsw_commit(h); }
/* The game reads the pad at the start of a frame: here it waits until the GS worker has at most one frame before this one still to do
   (22 Dec). Since FINISH is raised early (fin_scan) nothing else held the game back but a full GS ring, 8 MB: ~20 frames. With the GS
   worker the slowest thread the ring stood full, so a button showed about a second later. CON_NOFRLIMIT=1: off; CON_FRLIMIT=n: n frames. */
int hw_lead_on(void);
void gs_frame_limit(void) {
    static int lim = -1; static uint32_t last; if (lim < 0) lim = getenv("CON_NOFRLIMIT") ? 0 : getenv("CON_FRLIMIT") ? atoi(getenv("CON_FRLIMIT")) : hw_lead_on() > 0 ? 2 : 1;   /* 2 with the game ahead (24 Dec): with every thread near 30 ms 1 gave 26 frames a second, 2 gives 30, 10 ms later */
    static int tg = -1; if (tg < 0) tg = getenv("CON_FRLIMIT_TOGGLE") != NULL;   /* 1 and 2 frames in turn, to compare the speed */
    if (tg) { extern unsigned long long hw_frames; int l = 1 + (int)((hw_frames / 1200) & 1); if (l != lim) { lim = l; fprintf(stderr, "[frlimit] %d at vblank %llu\n", l, hw_frames); } }
    uint32_t f = (uint32_t)ee_prof[EE_PROF_FRAME]; if (!lim || f == last) return; last = f;
    extern volatile uint32_t ee_fr_n; ee_fr_n++; uint32_t n = ++fr_put; if (!dj_put(4, NULL, 0, 0, 0, 0, n)) gsw_frame_now(n);
    if ((int32_t)(n - (uint32_t)lim - __atomic_load_n(&fr_done, __ATOMIC_ACQUIRE)) <= 0) return;
    extern uint64_t k_idle_ns; extern void hw_update(uint64_t); uint64_t t0 = k_now_ns(), t = t0;
    EE_PH_IN(6, 0); WAIT_IN(0, t0);
    while ((int32_t)(n - (uint32_t)lim - __atomic_load_n(&fr_done, __ATOMIC_ACQUIRE)) > 0 && t - t0 < 2000000000ull) { k_sleep_us(200); t = k_now_ns(); hw_update(t); }   /* the vblanks go on */
    EE_PH_OUT(); WAIT_OUT(0);
    fr_wait_ns += t - t0; fr_wait_n++; k_idle_ns += t - t0;
}
/* its low 16 bits (65 us): the vblank's number, for even_wait */
void gsw_vsync(void) { extern unsigned long long hw_frames; vs_tq[vs_tw++ & 255] = (k_now_ns() & ~0xffffull) | (hw_frames & 0xffff); if (!dj_put(1, NULL, 0, 0, 0, 0, 0)) gsw_vsync_now(hw_gs_priv); }

/* XGKICK: one GIF packet (up to EOP) from VU1 data memory through PATH1. */
int gif_log_next;
static void gif_path1_(uint32_t qa);
int vub_on; unsigned long long vub_kicks;
void gif_path1(uint32_t qa) { if (vub_on) { vub_kicks += qa; return; } extern uint32_t vu1_cur_prog; EE_PH_IN(3, vu1_cur_prog & 0xffff); PROF_START(t0); gif_path1_(qa); PROF_END(PROF_KICK, t0); EE_PH_OUT(); }
static void gif_path1_(uint32_t qa) {
    GifState *g = &gif[2];
    { extern int vu_kick_capture, vu_nkicks; extern uint64_t vu_kicks[64];
      if (vu_kick_capture) {                 /* CON_VUCHECK: record what would be sent instead of drawing */
          uint64_t h = 0xcbf29ce484222325ull ^ qa; const uint32_t *w = (const uint32_t *)hw_vu1_data;
          uint32_t a = qa & 0x3ff;                    /* the packet: tags to EOP, as the GIF reads it */
          for (int t = 0; t < 64; t++) {
              const uint32_t *tg = w + 4 * a; uint32_t nloop = tg[0] & 0x7fff, eop = tg[0] >> 15 & 1, flg = tg[1] >> 26 & 3, nreg = tg[1] >> 28; if (!nreg) nreg = 16;
              uint32_t nq = flg == 0 ? nloop * nreg : flg == 1 ? (nloop * nreg + 1) / 2 : nloop;
              for (uint32_t i = 0; i <= nq && i < 0x400; i++) { const uint32_t *q = w + 4 * ((a + i) & 0x3ff); for (int k = 0; k < 4; k++) { h ^= q[k]; h *= 0x100000001b3ull; } }
              a = (a + 1 + nq) & 0x3ff;
              if (eop) break;
          }
          if (vu_nkicks < 64) vu_kicks[vu_nkicks] = h; vu_nkicks++; return; } }
    { extern uint32_t gs_cur_prog, vu1_cur_prog; gs_cur_prog = vu1_cur_prog;
      if (DBGENV("CON_PROGLOG")) { static uint32_t seen[64]; static int n; int f = 0; for (int i = 0; i < n; i++) if (seen[i] == vu1_cur_prog) f = 1;
        if (!f && n < 64) { seen[n++] = vu1_cur_prog; uint32_t h = vu1_cur_prog * 2654435761u; fprintf(stderr, "[prog] %x color %02x%02x%02x\n", vu1_cur_prog, h >> 8 & 255, h >> 16 & 255, h >> 24); } } }
    if (gif_log_next > 0) {
        gif_log_next--;
        fprintf(stderr, "[gif] XGKICK at %x:\n", qa);
        for (int i = 0; i < (qa == 0x3f6 ? 10 : 2); i++) { uint32_t *q = (uint32_t *)(hw_vu1_data + ((qa + i) & 0x3ff) * 16);
            float f[4]; memcpy(f, q, 16);
            fprintf(stderr, "   %08x %08x %08x %08x   (%g %g %g %g)\n", q[0], q[1], q[2], q[3], f[0], f[1], f[2], f[3]); }
    }
    {   /* the packet's length up to EOP, read the way gif_qword reads it, then hand a copy to the GS worker */
        uint32_t n = 0;
        for (int guard = 0; guard < 0x1000; guard++) {
            const uint32_t *t = (const uint32_t *)(hw_vu1_data + ((qa + n) & 0x3ff) * 16);
            uint64_t lo = t[0] | (uint64_t)t[1] << 32;
            uint32_t nloop = lo & 0x7fff, eop = (lo >> 15) & 1, flg = (lo >> 58) & 3, nreg = (lo >> 60) & 15; if (!nreg) nreg = 16;
            n += 1 + (flg == 0 ? nloop * nreg : flg == 1 ? (nloop * nreg + 1) / 2 : nloop);
            if (eop) break;
        }
        uint32_t *h = gsw_room(GSW_KICK, n);
        if (h) {
            { extern uint32_t vu1_cur_prog; h[2] = vu1_cur_prog; }
            uint32_t a = qa & 0x3ff, k = n < 0x400 - a ? n : 0x400 - a;              /* one copy, two if it wraps */
            memcpy(h + 4, hw_vu1_data + a * 16, 16 * k);
            for (uint32_t i = k; i < n; i++) memcpy(h + 4 + 4 * i, hw_vu1_data + ((a + i) & 0x3ff) * 16, 16);
            fin_sc[2].left = 0; fin_scan(&fin_sc[2], h + 4, n);
            gsw_commit(h);
            return;
        }
    }
    g->active = 0; g->left = 0; g->eop = 0;
    for (int guard = 0; guard < 0x400 * 4; guard++) {
        uint32_t q[4];
        memcpy(q, hw_vu1_data + (qa & 0x3ff) * 16, 16); qa++;
        gif_qword(g, q);
        if ((!g->active || g->left == 0) && g->eop) return;
    }
}

/* ---------------- DMA chains ---------------- */
/* Capture (async DMA): the EE walks the chain at kick time, as the synchronous path does, and copies the words it
   would feed into a private buffer; the DMA thread then works from that copy. Without it the next frame's game
   logic rewrote data (light colours) the lagging DMA thread had not read yet: characters drew black in Vita3K. */
static uint32_t *cap_buf; static size_t cap_n, cap_cap; static int cap_active;
static int cap_mode; static uint32_t *cap_dst;     /* bit 0: decide and count, bit 1: write to cap_dst. 1 then 2: two walks, sized by the first; 3: one walk into room for ONEW words */
static size_t cap_lim; static int cap_ovf; static unsigned long ow_n, ow_ovf;
#define ONEW (64u << 10)
static inline void cap_cpy(uint32_t *d, const uint32_t *w, size_t n) { if (n <= 8) { while (n--) *d++ = *w++; } else memcpy(d, w, n * 4); }   /* (most are a tag's two words; memcpy is a system library call) */
/* CON_REFSTAT: what the captured words are: by DMA tag kind, and for data a tag points to (ref/refs/refe) whether
   it is the same as the last time that address was sent (static model data) */
static uint64_t ref_words, ref_pieces;
static int ref_on = -1, cap_id; static uint64_t ref_w[8], ref_same, ref_chg, ref_new, ref_n;
#define RH_N (1u << 16)
static struct { const uint32_t *p; uint32_t n; uint64_t h; } rh[RH_N];
static void ref_note(const uint32_t *w, size_t n) {
    ref_w[cap_id & 7] += n;
    if (cap_id != 0 && cap_id != 3 && cap_id != 4) return;
    uint64_t h = 1469598103934665603ull; for (size_t i = 0; i < n; i++) h = (h ^ w[i]) * 1099511628211ull;
    uint32_t k = (uint32_t)(((uintptr_t)w >> 4) * 2654435761u) & (RH_N - 1);
    if (rh[k].p == w && rh[k].n == n) { if (rh[k].h == h) ref_same += n; else ref_chg += n; } else ref_new += n;
    rh[k].p = w; rh[k].n = (uint32_t)n; rh[k].h = h; ref_n++;
}
uint32_t ee_gen = 1, ee_pgw[EE_PAGES], ee_infl[EE_PAGES];   /* ee_gen: never 0 */
static uint32_t yh[EE_PAGES][8];   /* a held page: its quadwords that pieces lie on */
struct EePg ee_pg;           /* ok[pg]: 1 = marked written this vblank, no holds; 0 = check (cleared at each vblank, on this thread: hw.c) */
/* Watched pages (22 Dec). Of the kept pieces compared each frame (sn_get), ~4 in 5 sat on pages where not one byte had changed: the game
   writes the same values into its textures' headers every frame. A page whose compares keep finding nothing is watched: it never gets
   its ok mark, so every store to it comes here and notes its 256-byte part with the number of the last look; a piece then is compared
   only where something was written since its own last look, mostly nowhere. Given up for pages with many stores or not looked at for 2 s.
   CON_NOWATCH=1: off; CON_SNAPGENCHECK=1 compares anyway and counts wrong skips. Game thread only (as the marks). */
uint8_t ee_watch[EE_PAGES]; static uint8_t ws_no[EE_PAGES];
/* (23 Dec) q: which of a part's 16 quadwords were written since the watch began (seq0): the game rewrites a few of them each frame with what they
   held, so only those are compared, not the whole part (compares were ~1.3 ms of the game thread's frame on the Vita). CON_NOWATCHQ=1: off */
static int ws_noq = -1; static unsigned long ws_beside;
static struct { uint32_t pg, n, gen0, used, seq[16], seq0; uint16_t q[16]; } ws[256]; static uint32_t ws_look = 1, ws_at; static int ws_nw;
static unsigned long ws_st, ws_skip, ws_part, ws_pw, ws_beg, ws_fin, ws_give;
static void ee_pg_mark(uint32_t pg, int ok); static uint32_t ic_pg = ~0u;
void ee_watch_all(uint32_t pg) { uint32_t s = ee_watch[pg]; for (int k = 0; k < 16; k++) { ws[s].seq[k] = ws_look; ws[s].q[k] = 0xffff; } ws[s].n++; }
static inline void ws_hold(uint32_t pg) { if (ee_pgw[pg] != ee_gen || __atomic_load_n(&ee_infl[pg], __ATOMIC_ACQUIRE)) ee_pg_mark(pg, 0); }
/* (23 Dec) A store to a held page that misses the pieces on it need not wait (the game goes on filling its list buffer behind and between what it
   has already sent: ~10 waits of 1 ms a frame without this). yh: the page's quadwords under pieces, since nothing held it last. The page gets no
   ok mark meanwhile: each store is looked at. CON_NOYHULL=1: off. */
static int yh_off = -1; static unsigned long yh_n[2];
static inline int yh_beside(uint32_t pg, uint32_t o, uint32_t n) {
    if (yh_off) { if (yh_off < 0) yh_off = getenv("CON_NOYHULL") != NULL; if (yh_off) return 0; }
    uint32_t e = (o + n - 1) >> 4; if (e > 255) e = 255;
    for (uint32_t q = o >> 4; q <= e; q++) if (yh[pg][q >> 5] >> (q & 31) & 1) { yh_n[1]++; return 0; }
    yh_n[0]++; return 1;
}
int ee_infl_beside(uint32_t a, uint32_t n) { return yh_beside(a >> 12 & (EE_PAGES - 1u), a & 0xfff, n); }   /* ee.c: a store through a mirror */
static inline void yh_add(uint32_t pg, uint32_t lo, uint32_t hi) {       /* a piece at its bytes lo..hi-1 is about to be held (game thread) */
    uint32_t *m = yh[pg]; if (!__atomic_load_n(&ee_infl[pg], __ATOMIC_RELAXED) && pg != ic_pg) memset(m, 0, sizeof yh[0]);
    uint32_t a = lo >> 4, b = (hi - 1) >> 4, x = a >> 5, y = b >> 5, f = ~0u << (a & 31), g = ~0u >> (31 - (b & 31));
    if (x == y) { m[x] |= f & g; return; } m[x] |= f; while (++x < y) m[x] = ~0u; m[y] |= g;
}
void ee_pg_slow_a(uint32_t a) {
    uint32_t pg = a >> 12 & (EE_PAGES - 1u), s = ee_watch[pg]; int f = ee_infl[pg] ? yh_beside(pg, a & 0xff0, 16) : 0; if (__builtin_expect(!s, 1)) { if (f) ee_pgw[pg] = ee_gen; else ee_pg_mark(pg, 1); return; }
    ws[s].seq[a >> 8 & 15] = ws_look; ws[s].q[a >> 8 & 15] |= (uint16_t)(1u << (a >> 4 & 15)); ws[s].n++; if (f) ee_pgw[pg] = ee_gen; else ws_hold(pg);
}
void ee_pg_slow_n(uint32_t a, uint32_t n) {
    uint32_t pg = a >> 12 & (EE_PAGES - 1u), s = ee_watch[pg]; int f = ee_infl[pg] ? yh_beside(pg, a & 0xfff, n) : 0; if (__builtin_expect(!s, 1)) { if (f) ee_pgw[pg] = ee_gen; else ee_pg_mark(pg, 1); return; }
    uint32_t e = (a & 0xfff) + n - 1; if (e > 0xfff) e = 0xfff;
    for (uint32_t k = (a & 0xfff) >> 8; k <= e >> 8; k++) ws[s].seq[k] = ws_look;
    for (uint32_t k = (a & 0xfff) >> 4; k <= e >> 4; k++) ws[s].q[k >> 4] |= (uint16_t)(1u << (k & 15));
    ws[s].n++; if (f) ee_pgw[pg] = ee_gen; else ws_hold(pg);
}
void ee_pg_slow(uint32_t pg) { if (ee_watch[pg]) { ee_watch_all(pg); ws_hold(pg); } else ee_pg_mark(pg, 1); }
static void ws_drop(uint32_t s) { ee_watch[ws[s].pg] = 0; ws[s].pg = 0; ws_nw--; ws_fin++; }
void ee_watch_never(uint32_t pg) { ws_no[pg] = 1; if (ee_watch[pg]) ws_drop(ee_watch[pg]); }   /* a stack on it: stores through $sp are not noted */
static void ws_begin(uint32_t pg) {
    static int off = -1; if (off < 0) off = getenv("CON_NOWATCH") != NULL; if (off || ws_no[pg] || ee_watch[pg] || !pg) return;
    for (uint32_t s = 1; s < 256; s++) if (!ws[s].pg) { ws[s].pg = pg; ws[s].n = 0; ws[s].gen0 = ws[s].used = ee_gen; ee_watch[pg] = (uint8_t)s;
        for (int k = 0; k < 16; k++) { ws[s].seq[k] = ws_look; ws[s].q[k] = 0; } ws[s].seq0 = ws_look;                  /* earlier stores are not known: written, for every piece not compared just now */
        __atomic_store_n(&ee_pg.ok[pg], 0, __ATOMIC_SEQ_CST); ws_nw++; ws_beg++; return; }
}
static void ws_tick(void) {                             /* one slot a call */
    uint32_t s = ws_at = ws_at % 255 + 1; if (!ws[s].pg) return; ws_st += ws[s].n; uint32_t dt = ee_gen - ws[s].gen0;
    if (ee_gen - ws[s].used > 120) { ws_drop(s); return; }
    if (dt >= 8) { if (ws[s].n > 100 * dt) { ws_no[ws[s].pg] = 1; ws_give++; ws_drop(s); return; } ws[s].n = 0; ws[s].gen0 = ee_gen; } else ws_st -= ws[s].n;
}
static void ee_pg_mark(uint32_t pg, int ok) {   /* a hold added by another thread while this marks the page: its "check" must win (seq_cst on both sides) */
    uint32_t g = ee_gen;
    for (;;) {
        if (__atomic_load_n(&ee_infl[pg], __ATOMIC_SEQ_CST)) ee_infl_wait(pg);
        ee_pgw[pg] = g; if (ok) __atomic_store_n(&ee_pg.ok[pg], 1, __ATOMIC_SEQ_CST); else __atomic_thread_fence(__ATOMIC_SEQ_CST);
        if (!__atomic_load_n(&ee_infl[pg], __ATOMIC_SEQ_CST)) return;
        if (ok) __atomic_store_n(&ee_pg.ok[pg], 0, __ATOMIC_SEQ_CST);
    }
}
uint32_t lu_rel_pg[EE_PAGES / 32], lu_rel_any;
static uint32_t yb_till[EE_PAGES]; static uint16_t iw_n[EE_PAGES]; static unsigned long infl_waits; static uint64_t infl_wns, infl_wmax;
int gq_cur_op = -1; uint64_t gq_cur_t; static size_t dj_wp(void), dj_rp(void);
uint64_t ee_gsw_ns; volatile uint32_t ee_fr_n;             /* for [slow]: the game's waits here, the game's frames */
void ee_infl_wait(uint32_t pg) {                        /* the game writes a page a queued job still reads in place */
    infl_waits++; iw_n[pg & (EE_PAGES - 1u)]++; yb_till[pg & (EE_PAGES - 1u)] = ee_gen + 600; uint64_t t0 = k_now_ns(); uint32_t r0 = ee_infl[pg]; int told = 0;
    uint32_t gw0 = gsw_w - gsw_r, dj0 = (uint32_t)(dj_wp() - dj_rp()); uint64_t worst = 0; int wop = -1;
    while (__atomic_load_n(&ee_infl[pg], __ATOMIC_ACQUIRE)) {
        { int o = __atomic_load_n(&gq_cur_op, __ATOMIC_RELAXED); uint64_t n = k_now_ns(), s = gq_cur_t; if (o >= 0 && n > s && n - s > worst) { worst = n - s; wop = o; } }
        __atomic_fetch_or(&lu_rel_pg[pg >> 5], 1u << (pg & 31), __ATOMIC_SEQ_CST);
        __atomic_store_n(&lu_rel_any, 1, __ATOMIC_SEQ_CST);
        if (!told && k_now_ns() - t0 > 2000000000ull) { extern void gs_lu_who(uint32_t pg); told = 1; fprintf(stderr, "[ref] STUCK: page %x has %u holds after 2 s, %u queue words, %u DMA jobs\n", pg, ee_infl[pg], gsw_w - gsw_r, (unsigned)(dj_wp() - dj_rp())); gs_lu_who(pg); }
        k_sleep_us(20);
    }
    t0 = k_now_ns() - t0; infl_wns += t0; ee_gsw_ns += t0; if (t0 > infl_wmax) infl_wmax = t0;
    if (t0 > 3000000) { static int k; extern unsigned long long hw_frames; if (k++ < 60) fprintf(stderr, "[ref] the game waited %.1f ms at vblank %llu to write page %x (%u holds); queued: %u DMA jobs, %u KB of records; longest render command seen: op %d, %.1f ms\n", t0 / 1e6, hw_frames, pg, r0, dj0, gw0 >> 8, wop, worst / 1e6); }
}
/* Kept copies. The first and last page of most textures also hold something the game writes every frame, so those parts
   cannot be read in place; they were copied by three threads and hashed, though the texture itself never changes. The
   capture keeps a copy of each (at most a page) and hands on a reference while the bytes are still the same. A copy is
   replaced only when nothing refers to it: refs counts the queues and the recorded uploads (gs.c), like ee_infl for RAM
   pages. CON_NOSNAP=1: off; CON_SNAP_TOGGLE=1: on / off every 10 s. */
#define SN_SETS 128                                    /* (23 Dec) 256: no fewer copies, those pushed out had changed anyway */
static unsigned long sn_chg, sn_evi, sn_fst; static uint32_t sn_seen[4096];   /* why a copy was made: the bytes differ; pushed out before; not seen lately */
#define SN_W 1024                                       /* words in a slot */
typedef struct { const uint32_t *p; uint32_t n, ver, refs, used, gen, look, same; } Snap;   /* gen: the vblank before the bytes were last known equal */
static Snap sn[SN_SETS * 4]; static uint32_t *sn_mem, sn_ver, sn_clk; static int sn_on = -1, sn_tg, sn_hold;   /* CON_SNAPHOLD=1: pieces once copied whole also hold their old pages in RAM (as at first): the game then waited to write them, up to 291 ms when the render thread was slow */
static unsigned long sn_hit, sn_new, sn_busy; static uint64_t sn_hw, sn_nw, sn_bw;
static int *snh; static size_t snh_n, snh_i, snh_cap;       /* the slots chosen while sizing a chain, in order */
static inline int sn_idx(const void *p) { size_t o = (size_t)((const uint8_t *)p - (const uint8_t *)sn_mem); return sn_mem && o < sizeof(uint32_t) * SN_W * SN_SETS * 4 ? (int)(o / (SN_W * 4)) : -1; }
static int sn_same(const uint32_t *a, const uint32_t *b, size_t n) {
#ifdef __ARM_NEON
    for (; n >= 16; n -= 16, a += 16, b += 16) {
        __builtin_prefetch(a + 48); __builtin_prefetch(b + 48);
        uint32x4_t x = vorrq_u32(veorq_u32(vld1q_u32(a), vld1q_u32(b)), veorq_u32(vld1q_u32(a + 4), vld1q_u32(b + 4)));
        x = vorrq_u32(x, vorrq_u32(veorq_u32(vld1q_u32(a + 8), vld1q_u32(b + 8)), veorq_u32(vld1q_u32(a + 12), vld1q_u32(b + 12))));
        uint32x2_t y = vorr_u32(vget_low_u32(x), vget_high_u32(x));
        if (vget_lane_u64(vreinterpret_u64_u32(y), 0)) return 0;
    }
#endif
    return !memcmp(a, b, n * 4);
}
/* a kept copy's contents as an upload tag (the sum gs.c takes of a copied piece), taken once per copy and place in it */
static struct { uint32_t ver, off, k, a, b; } snt[SN_SETS * 4][2];
int sn_hash(const void *d, uint32_t k, uint32_t *a, uint32_t *b) {      /* GS worker only; the slot is held meanwhile */
    int i = sn_idx(d); if (i < 0) return 0;
    uint32_t off = (uint32_t)((const uint32_t *)d - (sn_mem + (size_t)i * SN_W)), ver = sn[i].ver; if (off + 2 * k > SN_W) return 0;
    for (int j = 0; j < 2; j++) if (snt[i][j].ver == ver && snt[i][j].off == off && snt[i][j].k == k) { *a = snt[i][j].a; *b = snt[i][j].b; return 1; }
    const uint32_t *w = d; uint32_t x = 0x9E3779B9u, y = 0x7F4A7C15u;
    for (uint32_t q = 0; q < 2 * k; q += 2) { x = (x ^ w[q]) * 0x01000193u; y = (y ^ w[q + 1]) * 0x01000193u; }
    int j = snt[i][0].ver == ver; snt[i][j].ver = ver; snt[i][j].off = off; snt[i][j].k = k; *a = snt[i][j].a = x; *b = snt[i][j].b = y; return 1;
}
static void sn_tick(void) {
    ws_tick();
    extern unsigned long long hw_frames;
    if (sn_on < 0) { sn_on = getenv("CON_NOSNAP") == NULL; sn_tg = getenv("CON_SNAP_TOGGLE") != NULL; sn_hold = getenv("CON_SNAPHOLD") != NULL;
        if (sn_on && !(sn_mem = memalign(64, sizeof(uint32_t) * SN_W * SN_SETS * 4))) { fprintf(stderr, "[snap] no memory: off\n"); sn_on = sn_tg = 0; } }
    if (sn_tg) sn_on = (int)((hw_frames / 600) & 1) == 0;
}
/* Unwritten pages (22 Dec): where no page of the part was written since the vblank before the bytes were last found equal, they still
   are (the game's stores mark ee_pgw, as the by-reference path relies on), so the compare is skipped. CON_SNAPGEN=0: always compare;
   CON_SNAPGENCHECK=1: compare anyway and count skips that would have been wrong. */
static int sn_gen_on = -1, sn_gen_chk; unsigned long sn_gskip, sn_gbad; extern R5900 *gref_c;
static int sn_unwritten(const uint32_t *w, size_t n, uint32_t g) {
    if (!gref_c) return 0; size_t o = (size_t)((const uint8_t *)w - gref_c->ram); if (o >= EE_TOP || o + n * 4 > EE_TOP) return 0;
    for (size_t pg = o >> 12; pg <= (o + n * 4 - 1) >> 12; pg++) if ((int32_t)(ee_pgw[pg] - g) >= 0) return 0;
    return 1;
}
int con_ab4(void);
static int sn_get(const uint32_t *w, size_t n) {            /* a held slot with these bytes, or -1: every candidate is in use */
    uint32_t set = ((uint32_t)((uintptr_t)w >> 4) ^ (uint32_t)n << 20) * 2654435761u >> 25; int v = -1, chg = 0; const uint32_t sk = ((uint32_t)(uintptr_t)w ^ (uint32_t)n << 21) * 2654435761u;
    if (sn_gen_on < 0) { const char *x = getenv("CON_SNAPGEN"); sn_gen_on = !x || x[0] != '0'; sn_gen_chk = getenv("CON_SNAPGENCHECK") != NULL; }
    { int s4 = con_ab4old(); if (s4 >= 0) sn_gen_on = s4 != 1; }
    for (int i = (int)set * 4, k = 0; k < 4; k++, i++) {
        if (sn[i].p == w && sn[i].n == n) {
            int un = sn_gen_on && sn_unwritten(w, n, sn[i].gen);
            if (un && sn_gen_chk && !sn_same(w, sn_mem + (size_t)i * SN_W, n)) { sn_gbad++; un = 0; }
            if (un) sn_gskip++;
            else { size_t o = (size_t)((const uint8_t *)w - gref_c->ram); uint32_t pg = (uint32_t)(o >> 12), s = pg < EE_PAGES && (o & 0xfff) + n * 4 <= 4096 ? ee_watch[pg] : 0; const uint32_t *q = sn_mem + (size_t)i * SN_W; int ok = 1;
                if (ws_noq < 0) ws_noq = getenv("CON_NOWATCHQ") != NULL;
                if (s && con_ab4() != 0) { ws[s].used = ee_gen; int any = 0;            /* only the parts written since this piece was last looked at */
                    for (uint32_t b = (uint32_t)o & 0xfff, e = b + (uint32_t)n * 4; b < e && ok; ) { uint32_t k = b >> 8, b2 = (k + 1) << 8; if (b2 > e) b2 = e;
                        uint32_t qm = (0xffffu >> (15 - ((b2 - 1) >> 4 & 15))) & (0xffffu << (b >> 4 & 15));
                        if ((int32_t)(ws[s].seq[k] - sn[i].look) > 0 && !ws_noq && (int32_t)(ws[s].seq0 - sn[i].look) < 0) {      /* only the quadwords ever written, usually a few of the 16 */
                            if (!(qm &= ws[s].q[k])) ws_beside++; else any = 1;
                            const uint8_t *pa = (const uint8_t *)w - ((uint32_t)o & 0xfff) + (k << 8), *qa = (const uint8_t *)q - ((uint32_t)o & 0xfff) + (k << 8);
                            for (; qm && ok; qm &= qm - 1) { int z = __builtin_ctz(qm) * 16; uint64_t u[2], v[2]; memcpy(u, pa + z, 16); memcpy(v, qa + z, 16); ok = !((u[0] ^ v[0]) | (u[1] ^ v[1])); ws_pw += 4; } }
                        else if ((int32_t)(ws[s].seq[k] - sn[i].look) > 0) { uint32_t x = (b - ((uint32_t)o & 0xfff)) / 4; ok = sn_same(w + x, q + x, (b2 - b) / 4); any = 1; ws_pw += (b2 - b) / 4; }
                        b = b2; }
                    if (any) ws_part++; else ws_skip++;
                    if (ok && sn_gen_chk && !sn_same(w, q, n)) { sn_gbad++; ok = 0; } }
                else { ok = sn_same(w, q, n); if (!ok) sn[i].same = 0; else if (!s && ++sn[i].same >= 8 && pg < EE_PAGES && (o & 0xfff) + n * 4 <= 4096) ws_begin(pg); }
                if (!ok) { sn_chg++; chg = 1; goto miss; }
                sn[i].gen = ee_gen - 1; sn[i].look = ws_look++; } }
        if (sn[i].p == w && sn[i].n == n) { __atomic_add_fetch(&sn[i].refs, 1, __ATOMIC_RELAXED); sn[i].used = ++sn_clk; sn_hit++; sn_hw += n; return i; }
      miss:
        if (!__atomic_load_n(&sn[i].refs, __ATOMIC_ACQUIRE) && (v < 0 || (int32_t)(sn[i].used - sn[v].used) < 0)) v = i;
    }
    if (!chg) { if (sn_seen[sk >> 20] == sk) sn_evi++; else sn_fst++; } sn_seen[sk >> 20] = sk;
    if (v < 0) { sn_busy++; sn_bw += n; return -1; }
    memcpy(sn_mem + (size_t)v * SN_W, w, n * 4);
    sn[v].p = w; sn[v].n = (uint32_t)n; sn[v].gen = ee_gen - 1; sn[v].look = ws_look++; sn[v].same = 0; sn[v].ver = ++sn_ver; sn[v].used = ++sn_clk; __atomic_store_n(&sn[v].refs, 1, __ATOMIC_RELEASE);
    sn_new++; sn_nw += n; return v;
}
static void cz_print(void), ip_stats(void); static uint64_t cap_st[2][3];                               /* capture by channel (1, 2): ns, chains, words queued */
void sn_stats(void) {
    fprintf(stderr, "  [cap] lists: %llu chains %.0f ms %llu KB; textures: %llu chains %.0f ms %llu KB\n", (unsigned long long)cap_st[0][1], cap_st[0][0] / 1e6, (unsigned long long)cap_st[0][2] >> 8, (unsigned long long)cap_st[1][1], cap_st[1][0] / 1e6, (unsigned long long)cap_st[1][2] >> 8); memset(cap_st, 0, sizeof cap_st); cz_print(); ip_stats();
    if (sn_on < 0 || !sn_mem) return;
    int held = 0; for (int i = 0; i < SN_SETS * 4; i++) held += __atomic_load_n(&sn[i].refs, __ATOMIC_RELAXED) != 0;
    fprintf(stderr, "  [snap] %s: %lu unchanged (%llu KB), %lu new (%llu KB), %lu no free slot (%llu KB); %d of %d held; %lu not compared (pages unwritten), %lu wrong skips; watched pages %d (%lu begun, %lu ended, %lu too busy), %lu stores to them, pieces untouched %lu, compared in part %lu (%lu KB), written only beside them %lu; copies made: changed %lu, pushed out %lu, first seen %lu\n", sn_on ? "on" : "off",
            sn_hit, (unsigned long long)sn_hw >> 8, sn_new, (unsigned long long)sn_nw >> 8, sn_busy, (unsigned long long)sn_bw >> 8, held, SN_SETS * 4, sn_gskip, sn_gbad, ws_nw, ws_beg, ws_fin, ws_give, ws_st, ws_skip, ws_part, ws_pw >> 8, ws_beside, sn_chg, sn_evi, sn_fst); sn_chg = sn_evi = sn_fst = 0; ws_beside = 0; ws_beg = ws_fin = ws_give = ws_st = ws_skip = ws_part = ws_pw = 0; sn_gskip = sn_gbad = 0;
    sn_hit = sn_new = sn_busy = 0; sn_hw = sn_nw = sn_bw = 0;
}
static void infl_add(const uint32_t *w, size_t n, R5900 *c, int d) {
    { int k = sn_idx(w); if (k >= 0) { __atomic_add_fetch(&sn[k].refs, (uint32_t)d, __ATOMIC_ACQ_REL); return; } }
    size_t o = (size_t)((const uint8_t *)w - c->ram);
    if (d < 0) {     /* a release only orders the reads before it (the race with the game's marking is on adds) */
        static int sc = -1; if (sc < 0) sc = getenv("CON_RELSEQ") != NULL;
        if (!sc) { __atomic_thread_fence(__ATOMIC_RELEASE); for (size_t pg = o >> 12; pg <= (o + n * 4 - 1) >> 12; pg++) __atomic_sub_fetch(&ee_infl[pg], 1u, __ATOMIC_RELAXED); return; } }
    for (size_t pg = o >> 12; pg <= (o + n * 4 - 1) >> 12; pg++) { __atomic_add_fetch(&ee_infl[pg], (uint32_t)d, __ATOMIC_SEQ_CST); if (d > 0) __atomic_store_n(&ee_pg.ok[pg], 0, __ATOMIC_SEQ_CST); }
}
/* the capture's holds, batched (22 Dec): consecutive pieces by reference mostly sit on the same pages, so the walk counts
   holds per page and adds them when the page changes and at its end (infl_cap_flush, before the job is queued; the game
   thread doing the walk is the only writer they guard against). CON_HOLDBATCH=0: one atomic add per page and piece. */
static uint32_t ic_n; static int ic_on = -1;
static uint32_t *lw_hc;      /* CON_LISTCHECK: the holds taken, by page */
static void infl_cap_flush(void) {
    if (ic_n) { if (__builtin_expect(lw_hc != NULL, 0)) lw_hc[ic_pg] += ic_n; __atomic_add_fetch(&ee_infl[ic_pg], ic_n, __ATOMIC_RELAXED); ((volatile uint8_t *)ee_pg.ok)[ic_pg] = 0; }   /* (23 Dec: no barriers: the stores it guards against are this thread's own, and queueing the job orders it for the readers) */
    ic_pg = ~0u; ic_n = 0;
}
/* the DMA thread's releases, batched the same way: consecutive pieces of a job mostly end on the page the next one begins on */
static struct { uint32_t pg, n; } rl[64]; static int rl_k = -1;      /* given up together at the job's end: one barrier (a store that has to wait for one is rare now) */
static void rl_flush(void) { if (rl_k < 0) return; __atomic_thread_fence(__ATOMIC_RELEASE); for (; rl_k >= 0; rl_k--) __atomic_sub_fetch(&ee_infl[rl[rl_k].pg], rl[rl_k].n, __ATOMIC_RELAXED); }
static void rl_sub(const uint32_t *w, size_t n, R5900 *c) {
    if (sn_idx(w) >= 0) { infl_add(w, n, c, -1); return; }
    size_t o = (size_t)((const uint8_t *)w - c->ram);
    for (uint32_t pg = (uint32_t)(o >> 12), e = (uint32_t)((o + n * 4 - 1) >> 12); pg <= e; pg++) { if (rl_k < 0 || pg != rl[rl_k].pg) { if (rl_k == 63) rl_flush(); rl[++rl_k].pg = pg; rl[rl_k].n = 0; } rl[rl_k].n++; }
}
static void infl_add_cap(const uint32_t *w, size_t n, R5900 *c) {
    if (ic_on < 0) { const char *x = getenv("CON_HOLDBATCH"); ic_on = !x || x[0] != '0'; }
    { int s4 = con_ab4old(); if (s4 >= 0) ic_on = s4 != 1; }
    if (sn_idx(w) >= 0) { infl_add(w, n, c, 1); return; }
    size_t o = (size_t)((const uint8_t *)w - c->ram);
    for (uint32_t pg = (uint32_t)(o >> 12), e = (uint32_t)((o + n * 4 - 1) >> 12), p = pg; p <= e; p++) yh_add(p, p == pg ? (uint32_t)o & 0xfff : 0, p == e ? (uint32_t)((o + n * 4 - 1) & 0xfff) + 1 : 4096);
    if (!ic_on) { infl_add(w, n, c, 1); return; }
    for (uint32_t pg = (uint32_t)(o >> 12); pg <= (uint32_t)((o + n * 4 - 1) >> 12); pg++) { if (pg != ic_pg) { infl_cap_flush(); ic_pg = pg; } ic_n++; }
}
int gs_infl_same(const void *a, const void *b) {        /* do holds from a and from b on start with the same page? (numbered from the RAM's start, which is not aligned) */
    int k = sn_idx(a); if (k >= 0 || !gref_c) return k >= 0 && sn_idx(b) == k;
    return ((size_t)((const uint8_t *)a - gref_c->ram) >> 12) == ((size_t)((const uint8_t *)b - gref_c->ram) >> 12);
}
int gs_infl_ram(const void *p, size_t bytes) { size_t o = gref_c ? (size_t)((const uint8_t *)p - gref_c->ram) : ~(size_t)0; return o < EE_TOP && o + bytes <= EE_TOP; }
void gs_infl_sub(const void *p, size_t bytes) {            /* a hold given up; the caller made the release barrier */
    if (!bytes) return;
    { int k = sn_idx(p); if (k >= 0) { __atomic_sub_fetch(&sn[k].refs, 1u, __ATOMIC_RELAXED); return; } }
    if (!gref_c) return;
    size_t o = (size_t)((const uint8_t *)p - gref_c->ram);
    if (o >= EE_TOP || o + bytes > EE_TOP) return;
    for (size_t pg = o >> 12; pg <= (o + bytes - 1) >> 12; pg++) __atomic_sub_fetch(&ee_infl[pg], 1u, __ATOMIC_RELAXED);
}
void gs_infl_add(const void *p, size_t bytes, int d) {
    if (!bytes) return;
    { int k = sn_idx(p); if (k >= 0) { __atomic_add_fetch(&sn[k].refs, (uint32_t)d, d > 0 ? __ATOMIC_RELAXED : __ATOMIC_ACQ_REL); return; } }
    if (!gref_c) return;
    size_t o = (size_t)((const uint8_t *)p - gref_c->ram);
    if (o >= EE_TOP || o + bytes > EE_TOP) return;
    /* (23 Dec) one more hold on what the record being read still holds: the pages have no ok mark and cannot get one, so nothing to order */
    if (d == 1) { for (size_t pg = o >> 12; pg <= (o + bytes - 1) >> 12; pg++) __atomic_add_fetch(&ee_infl[pg], 1u, __ATOMIC_RELAXED); return; }
    if (d == -1) { __atomic_thread_fence(__ATOMIC_RELEASE); for (size_t pg = o >> 12; pg <= (o + bytes - 1) >> 12; pg++) __atomic_sub_fetch(&ee_infl[pg], 1u, __ATOMIC_RELAXED); return; }   /* as infl_add: one barrier, not two a page */
    for (size_t pg = o >> 12; pg <= (o + bytes - 1) >> 12; pg++) { __atomic_add_fetch(&ee_infl[pg], (uint32_t)d, __ATOMIC_SEQ_CST); if (d > 0) __atomic_store_n(&ee_pg.ok[pg], 0, __ATOMIC_SEQ_CST); }
}
void gs_ref_where(const void *p, size_t n, char *out, size_t cap) {       /* for CON_LUCHECK's report */
    int k = sn_idx(p); if (k >= 0) { snprintf(out, cap, "kept copy %d of %07x, version %u, refs %u", k, gref_c ? (unsigned)((const uint8_t *)sn[k].p - gref_c->ram) : 0, sn[k].ver, sn[k].refs); return; }
    size_t o = gref_c ? (size_t)((const uint8_t *)p - gref_c->ram) : ~(size_t)0;
    if (o >= EE_TOP) { snprintf(out, cap, "copied"); return; }
    uint32_t s = 0, z = 0; for (size_t pg = o >> 12; pg <= (o + n - 1) >> 12; pg++) { if (ee_pgw[pg] > s) s = ee_pgw[pg]; z += !ee_infl[pg]; }
    snprintf(out, cap, "RAM %07x, written %u vblanks ago, %u pages not held", (unsigned)o, ee_gen - s, z);
}
int gs_infl_hits_bm(const void *p, size_t bytes, const uint32_t *bm) {
    if (!bytes || !gref_c) return 0;
    size_t o = (size_t)((const uint8_t *)p - gref_c->ram);
    if (o >= EE_TOP || o + bytes > EE_TOP) return 0;
    for (size_t pg = o >> 12; pg <= (o + bytes - 1) >> 12; pg++) if (bm[pg >> 5] & (1u << (pg & 31))) return 1;
    return 0;
}
/* By reference: data a tag points to (ref/refs/refe) on RAM pages nobody wrote for half a second is model data that
   does not change between the kick and the DMA thread reading it; the ring then holds its address, not a copy.
   Pages written lately (light colours, per-frame buffers) are copied as before. CON_NOREF: copy everything. */
static int ref_mode = -1, cap_ch; static R5900 *cap_c; static uint8_t *cap_dec; static size_t cap_ndec, cap_capdec, cap_idec, cap_hdr;
static int ref_chk = -1;   /* CON_REFCHECK: the DMA thread checks each piece is what was kicked */
unsigned long rq_w[8][4];   /* ch2 words by tag kind: short, kind refused, young pages, by reference */
static int ref_ok_(const uint32_t *w, size_t n);
/* CON_YOUNGSTAT=1: the texture data copied because its pages were written lately: from where, how often, does it change */
static int yst_on = -1; static struct { const uint32_t *p; uint32_t n, cnt, same, ypg, pg, wr, gen0; uint32_t h, lastgen; } yst[4096]; static uint64_t yst_t;
static void yst_note(const uint32_t *w, size_t n, int res) {
    extern uint64_t k_now_ns(void);
    uint32_t h = 2166136261u; for (size_t i = 0; i < n; i++) h = (h ^ w[i]) * 16777619u;
    uint32_t k = (uint32_t)((uintptr_t)w >> 4) * 2654435761u >> 20; for (int t = 0; t < 64 && yst[k].p && (yst[k].p != w || yst[k].n != n); t++) k = (k + 1) & 4095;
    if (yst[k].p != w || yst[k].n != n) { memset(&yst[k], 0, sizeof yst[0]); yst[k].p = w; yst[k].n = (uint32_t)n; }
    size_t o = (size_t)((const uint8_t *)w - cap_c->ram); uint32_t y = 0, np = 0, nw = 0;
    for (size_t pg = o >> 12; pg <= (o + n * 4 - 1) >> 12; pg++) { np++; y += ee_gen - ee_pgw[pg] < 30; nw += (int32_t)(ee_pgw[pg] - yst[k].lastgen) >= 0; }
    if (yst[k].cnt) { yst[k].same += h == yst[k].h; yst[k].wr += nw; } yst[k].cnt++; yst[k].h = h; yst[k].ypg += y; yst[k].pg += np; yst[k].lastgen = ee_gen; (void)res;
    if (k_now_ns() - yst_t > 5000000000ull) { yst_t = k_now_ns();
        fprintf(stderr, "[young] source: KB x times, unchanged, pages young / all, pages written since the last send\n");
        for (int c = 0; c < 24; c++) { int b = -1; for (int i = 0; i < 4096; i++) if (yst[i].ypg && (b < 0 || (uint64_t)yst[i].n * yst[i].cnt * yst[i].ypg / yst[i].pg > (uint64_t)yst[b].n * yst[b].cnt * yst[b].ypg / yst[b].pg)) b = i;
            if (b < 0) break; fprintf(stderr, "[young] %07x: %u.%u x %u, same %u, %u / %u, %u\n", (unsigned)((const uint8_t *)yst[b].p - cap_c->ram), yst[b].n / 256, yst[b].n % 256 * 10 / 256, yst[b].cnt, yst[b].same, yst[b].ypg, yst[b].pg, yst[b].wr); yst[b].ypg = 0; }
        memset(yst, 0, sizeof yst); }
}
static int ref_ok(const uint32_t *w, size_t n) { int r = ref_ok_(w, n); if (cap_ch == 2) rq_w[cap_id & 7][r] += n; if (yst_on < 0) yst_on = getenv("CON_YOUNGSTAT") != NULL; if (yst_on > 0 && cap_ch == 2 && r >= 2) yst_note(w, n, r); return r == 3 ? 1 : r == 2 && n >= 2048 ? 2 : 0; }   /* 2: some pages young: split */
static int ref_ok_(const uint32_t *w, size_t n) {
    if (n < 64) return 0;
    if (cap_id != 0 && cap_id != 3 && cap_id != 4 && !((cap_id == 1 || cap_id == 2) && cap_ch == 2)) return 1;   /* texture uploads (ch2) also come as cnt/next data */   /* texture uploads (ch2) also come as cnt data */
    { static int only = -1; if (only < 0) only = getenv("CON_REFCH") ? atoi(getenv("CON_REFCH")) : 0; if (only && only != cap_ch) return 0; }
    if (!gref_c) return 0; size_t o = (size_t)((const uint8_t *)w - gref_c->ram); if (o >= EE_TOP || o + n * 4 > EE_TOP) return 0;
    static uint32_t age = 0; if (!age) age = getenv("CON_REFAGE") ? (uint32_t)atoi(getenv("CON_REFAGE")) : 30;   /* vblanks unwritten */
    for (size_t pg = o >> 12; pg <= (o + n * 4 - 1) >> 12; pg++) if (ee_gen - ee_pgw[pg] < age) return 2;
    return 3;
}
static void dec_put(uint8_t v) { if (cap_ndec == cap_capdec) cap_dec = realloc(cap_dec, cap_capdec = cap_capdec ? cap_capdec * 2 : 4096); cap_dec[cap_ndec++] = v; }
static void rec_one(const uint32_t *w, size_t n, int ref); static size_t open_n; static uint32_t cap_al = 3;   /* open_n: words of the open inline record since its header; cap_al: an open record is extended while its length & cap_al is 0 (VIF1: always, so a tag's two words and its data are one record, not two: 22 Dec, CON_NOJOIN=1: off) */
static inline int cap_full(size_t n) { if (cap_mode == 3 && (cap_ovf || cap_n + n + 8 > cap_lim)) { cap_ovf = 1; return 1; } return 0; }
static void rec_snap(const uint32_t *w, size_t n) {        /* a kept copy of one page's part, else inline */
    int k; if (cap_full(n)) return;
    if (cap_mode & 1) {
        *ph_ptr() = 30u << 24; k = n >= 64 && n <= SN_W ? sn_get(w, n) : -1; *ph_ptr() = 29u << 24;
        if (snh_n == snh_cap) { snh = realloc(snh, (snh_cap = snh_cap ? snh_cap * 2 : 1024) * sizeof *snh); if (!snh) { fprintf(stderr, "[snap] out of memory\n"); exit(3); } }
        snh[snh_n++] = k;
    } else k = snh[snh_i++];
    if (k < 0) { rec_one(w, n, 0); return; }
    cap_n = (cap_n + 3) & ~(size_t)3;
    if (cap_mode & 2) { uint32_t *h = cap_dst + cap_n; uintptr_t p = (uintptr_t)(sn_mem + (size_t)k * SN_W); h[0] = (uint32_t)n; h[1] = 1;
        if (ref_chk > 0) { uint32_t x = 2166136261u; for (size_t i = 0; i < n; i++) x = (x ^ w[i]) * 16777619u; h[1] = 1 | (x << 1); }
        h[2] = (uint32_t)p; h[3] = (uint32_t)((uint64_t)p >> 32); }
    cap_n += 4; cap_hdr = (size_t)-1;
}
/* (23 Dec) CON_YREF=<words>: VIF1 pieces from there on that the game wrote lately are read in place as well, not copied (0: copied, as before). The
   game builds a frame's lists in one buffer while the other is drawn, so nothing changes before it is read (CON_INPLACE=1 looks: not one
   word but the chains' heads, even 30 ms late); their pages are held like the old ones', so a store that came too early would wait.
   On the Vita the copy was 4 ms of the game thread's frame. They are not "static": no records, no replay. */
static uint32_t yref = 64; static unsigned long yr_n, yr_w, yr_in, yr_inw;
static void yref_set(void) { static int tg = -1; static uint32_t v; if (tg < 0) { const char *x = getenv("CON_YREF"); if (x) yref = (uint32_t)atoi(x); v = yref; tg = getenv("CON_YREF_TOGGLE") != NULL; }
    if (tg) { extern unsigned long long hw_frames; int on = (hw_frames / 1200) % 2 == 0; uint32_t y = on ? v : 0; if (y != yref) { yref = y; fprintf(stderr, "[c9] %s at vblank %llu\n", on ? "on" : "off", hw_frames); } } }
/* A page that holds pieces and also something the game writes while they wait (~26 of some 200) cost a wait each frame: once waited for, the
   fresh pieces on it are copied for the next 10 s. */
static inline int yref_ok(const uint32_t *w, size_t n) {
    if (!yref || cap_ch != 1 || n < yref) return 0; size_t o = (size_t)((const uint8_t *)w - cap_c->ram); if (o >= EE_TOP || o + n * 4 > EE_TOP) return 0;
    for (size_t pg = o >> 12; pg <= (o + n * 4 - 1) >> 12; pg++) if ((int32_t)(yb_till[pg] - ee_gen) > 0) return 0;
    return 1;
}
static void rec_put(const uint32_t *w, size_t n) {       /* cap_mode 1 decides and sizes, 2 writes the same layout */
    int ref;
    if (cap_mode & 1) { ref = ref_ok(w, n);
        if (cap_ch == 2 && ref != 1 && sn_on > 0 && n >= 64 && (size_t)((const uint8_t *)w - cap_c->ram) + n * 4 <= EE_TOP) ref = ref == 2 || sn_hold ? 3 : 4;   /* split, young parts from kept copies; 4: every page (it was copied whole before) */
        dec_put((uint8_t)ref); }
    else ref = cap_dec[cap_idec++];
    if (ref >= 2) {                                      /* split at pages: young pages copied, runs of old ones by reference */
        size_t o = (size_t)((const uint8_t *)w - cap_c->ram), i = 0;
        static uint32_t age = 0; if (!age) age = getenv("CON_REFAGE") ? (uint32_t)atoi(getenv("CON_REFAGE")) : 30;
        int hold = ref != 4;      /* old pages in place; else a kept copy of each page: nothing for the game to wait on */
        while (i < n) {
            size_t pg = (o + i * 4) >> 12, e = ((pg + 1) << 12) - o; e = e / 4 < n ? e / 4 : n;   /* this page's words: [i, e) */
            uint8_t old;
            if (cap_mode & 1) { old = ee_gen - ee_pgw[pg] >= age; dec_put(old); } else old = cap_dec[cap_idec++];
            size_t j = e;                                /* an old run: extend over the next old pages */
            if (old && hold) while (j < n) { size_t pg2 = (o + j * 4) >> 12, e2 = ((pg2 + 1) << 12) - o; e2 = e2 / 4 < n ? e2 / 4 : n;
                uint8_t o2; if (cap_mode & 1) { o2 = ee_gen - ee_pgw[pg2] >= age; dec_put(o2); } else o2 = cap_dec[cap_idec++];
                if (!o2) { if (cap_mode == 2) cap_idec--; else cap_ndec--; break; } j = e2; }
            if (ref >= 3 && !(hold && old && j - i >= 64)) rec_snap(w + i, j - i); else
            rec_one(w + i, j - i, old && j - i >= 64 ? 1 : yref_ok(w + i, j - i) ? 2 : 0);
            i = j;
        }
        return;
    }
    rec_one(w, n, ref == 0 && yref_ok(w, n) ? 2 : ref);
}
static unsigned long cz_n[2][16], cz_k[2][16], ci_n[2][16], ci_k[2][16]; static int cz_on = -1;   /* CON_CAPSTAT=1: the pieces queued, by size (2^k words) and channel: how many, KB; ci: those copied */
static void rec_one(const uint32_t *w, size_t n, int ref) {
    if (cap_full(ref ? 0 : n)) return;
    if (ref) {
        cap_n = (cap_n + 3) & ~(size_t)3;                    /* headers start on a quadword, as the reader expects */
        if (cap_mode & 2) { uint32_t *h = cap_dst + cap_n; uintptr_t p = (uintptr_t)w; h[0] = (uint32_t)n | (ref == 2 ? 0x80000000u : 0); h[1] = 1; if (ref == 2) { yr_n++; yr_w += n; }
            if (ref_chk > 0) { uint32_t x = 2166136261u; for (size_t i = 0; i < n; i++) x = (x ^ w[i]) * 16777619u; h[1] = 1 | (x << 1); } h[2] = (uint32_t)p; h[3] = (uint32_t)((uint64_t)p >> 32); }
        if (cap_mode & 2) infl_add_cap(w, n, cap_c);
        cap_n += 4; cap_hdr = (size_t)-1; ref_words += n; ref_pieces++; return;
    }
    if (cap_mode & 2) { yr_in++; yr_inw += n; if (cz_on > 0) { int b = 31 - __builtin_clz((unsigned)n | 1); if (b > 15) b = 15; ci_n[cap_ch == 2][b]++; ci_k[cap_ch == 2][b] += n; } }
    /* inline: extend the open inline record when it ends on a quadword, else open a new one */
    static int split = -1; if (split < 0) split = getenv("CON_REFSPLIT") != NULL;
    if (cap_hdr == (size_t)-1 || (open_n & cap_al) || split) {
        cap_n = (cap_n + 3) & ~(size_t)3; cap_hdr = cap_n;
        if (cap_mode & 2) { cap_dst[cap_n] = 0; cap_dst[cap_n + 1] = 0; cap_dst[cap_n + 2] = cap_dst[cap_n + 3] = 0; }
        cap_n += 4; open_n = 0;
    }
    if (cap_mode & 2) { cap_cpy(cap_dst + cap_n, w, n); cap_dst[cap_hdr] += (uint32_t)n; }
    cap_n += n; open_n += n;
}
static void iw_print(void) { unsigned np = 0, tot = 0; for (int i = 0; i < EE_PAGES; i++) if (iw_n[i]) { np++; tot += iw_n[i]; } if (tot < 20) { memset(iw_n, 0, sizeof iw_n); return; }
    fprintf(stderr, "  [infl] %u waits on %u pages:", tot, np); for (int q = 0; q < 24; q++) { int b = 0; for (int i = 1; i < EE_PAGES; i++) if (iw_n[i] > iw_n[b]) b = i; if (!iw_n[b]) break; fprintf(stderr, " %x: %u,", b, iw_n[b]); iw_n[b] = 0; } fprintf(stderr, "\n"); memset(iw_n, 0, sizeof iw_n); }
static unsigned long rm_n, rm_links, rm_new, rm_drop, rm_bad, lw_n, lw_ck, lw_bad;
static void cz_print(void) { iw_print(); if (rm_n) fprintf(stderr, "  [runs] texture lists sent whole: %lu, %lu links; made %lu, given up %lu, wrong %lu\n", rm_n, rm_links, rm_new, rm_drop, rm_bad); if (lw_n) fprintf(stderr, "  [lists] tags the short way %lu; checked %lu lists, %lu wrong\n", lw_n, lw_ck, lw_bad); lw_n = 0; rm_n = rm_links = rm_new = rm_drop = 0; if (yr_n) fprintf(stderr, "  [cap] fresh pieces read in place: %lu, %lu KB; copied: %lu, %lu KB; stores to their pages %lu beside them, %lu on them\n", yr_n, yr_w >> 8, yr_in, yr_inw >> 8, yh_n[0], yh_n[1]); memset(yh_n, 0, sizeof yh_n); yr_n = yr_w = yr_in = yr_inw = 0; if (cz_on > 0) for (int c = 0; c < 2; c++) { fprintf(stderr, "  [capsize] channel %d, words: pieces (KB)", c + 1); for (int b = 0; b < 16; b++) if (cz_n[c][b]) fprintf(stderr, " %d: %lu (%lu),", 1 << b, cz_n[c][b], cz_k[c][b] >> 8); fprintf(stderr, "; copied:"); for (int b = 0; b < 16; b++) if (ci_n[c][b]) fprintf(stderr, " %d: %lu (%lu),", 1 << b, ci_n[c][b], ci_k[c][b] >> 8); fprintf(stderr, "\n"); } memset(ci_n, 0, sizeof ci_n); memset(ci_k, 0, sizeof ci_k); memset(cz_n, 0, sizeof cz_n); memset(cz_k, 0, sizeof cz_k); }
static void cap_put(const uint32_t *w, size_t n) {
    if (cz_on) { if (cz_on < 0) cz_on = getenv("CON_CAPSTAT") != NULL; if (cz_on) { int b = 31 - __builtin_clz((unsigned)n | 1); if (b > 15) b = 15; cz_n[cap_ch == 2][b]++; cz_k[cap_ch == 2][b] += n; } }
    if (cap_mode == 3 && n < 64 && ref_mode > 0 && ref_on <= 0 && cap_hdr != (size_t)-1 && !(open_n & cap_al)) {   /* the usual case (a tag's two words, a small piece): on to the open inline record */
        if (cap_full(n)) return;
        cap_cpy(cap_dst + cap_n, w, n); cap_dst[cap_hdr] += (uint32_t)n; cap_n += n; open_n += n; return; }
    if ((cap_mode & 1) && ref_on > 0) ref_note(w, n);
    if (cap_mode && ref_mode > 0) { rec_put(w, n); return; }
    if (cap_mode == 1) { cap_n += n; return; }
    if (cap_mode == 2) { memcpy(cap_dst + cap_n, w, n * 4); cap_n += n; return; }
    if (cap_n + n > cap_cap) { while (cap_n + n > cap_cap) cap_cap = cap_cap ? cap_cap * 2 : 1 << 16; cap_buf = realloc(cap_buf, cap_cap * 4); }
    memcpy(cap_buf + cap_n, w, n * 4); cap_n += n;
}
static void sink_cap(R5900 *c, const uint32_t *w, int n) { (void)c; cap_put(w, (size_t)n); }
static void cap_gif_mem(R5900 *c, uint32_t addr, uint32_t n) {
    while (n) {
        uint32_t k = n < GSW_CHUNK ? n : GSW_CHUNK;                             /* (4096 until 24 Dec: a big texture was cut in the middle of its rectangles) */
        uint8_t *p = ee_ptr(c, addr);
        if (p && ee_ptr(c, addr + 16 * k - 1) == p + 16 * k - 1) cap_put((const uint32_t *)p, 4 * k);
        else { k = 1; uint32_t q[4]; for (int i = 0; i < 4; i++) q[i] = ee_rd32(c, addr + 4 * i); cap_put(q, 4); }
        addr += 16 * k; n -= k;
    }
}
/* n quadwords at addr to a VIF: whole contiguous runs in one call */
static void dma_feed(R5900 *c, uint32_t addr, uint32_t n, void (*sink)(R5900 *, const uint32_t *, int)) {
    while (n) {
        uint32_t k = n < 4096 ? n : 4096;
        uint8_t *p = ee_ptr(c, addr);
        if (p && ee_ptr(c, addr + 16 * k - 1) == p + 16 * k - 1) sink(c, (const uint32_t *)p, (int)(4 * k));
        else { k = 1; uint32_t q[4]; for (int i = 0; i < 4; i++) q[i] = ee_rd32(c, addr + 4 * i); sink(c, q, 4); }
        addr += 16 * k; n -= k;
    }
}
static struct { uint32_t t, used; RunM *r; } rm_tab[1024];     /* two places each */
static struct { RunM *r; uint32_t gen; } rm_dead[2048]; static uint32_t rd_w, rd_r;
static void run_hold(const RunM *r, int d) {            /* one hold per link and page it lies on */
    uint32_t o = (uint32_t)((const uint8_t *)r->p - cap_c->ram), e = o + RUN_W * 4 * r->n - 17, a = o >> 12, b = e >> 12, two = b - a + 1 != r->n;
    if (d < 0) { __atomic_thread_fence(__ATOMIC_RELEASE); for (uint32_t pg = a; pg <= b; pg++) __atomic_sub_fetch(&ee_infl[pg], two && pg != a && pg != b ? 2u : 1u, __ATOMIC_RELAXED); return; }
    infl_cap_flush();
    for (uint32_t pg = a; pg <= b; pg++) {
        if (pg == a || pg == b) yh_add(pg, pg == a ? o & 0xfff : 0, pg == b ? (e & 0xfff) + 1 : 4096); else memset(yh[pg], 0xff, sizeof yh[0]);
        __atomic_add_fetch(&ee_infl[pg], two && pg != a && pg != b ? 2u : 1u, __ATOMIC_RELAXED); ((volatile uint8_t *)ee_pg.ok)[pg] = 0;     /* (as infl_cap_flush) */
    }
}
static int run_try(R5900 *c, uint32_t t) {              /* the links from the tag at t on as one record: how many (0: not now) */
    static int on = -1, chk; static uint32_t age; if (on < 0) { on = !getenv("CON_NORUNS") && !getenv("CON_NOGIFREF") && !getenv("CON_REFLATECOPY") && !getenv("CON_REFCH"); chk = getenv("CON_RUNCHECK") != NULL; age = getenv("CON_REFAGE") ? (uint32_t)atoi(getenv("CON_REFAGE")) : 30; }
    if (!on || t < 0x8000u || t >= EE_TOP - 0x10000u || ref_on > 0 || yst_on > 0 || !gref_c) return 0;
    if (ee_gen - ee_pgw[t >> 12] < age || ee_gen - ee_pgw[(t + 4095) >> 12] < age) return 0;      /* (often a texture's first page: something else on it is written each frame) */
    uint32_t h = (t >> 4) * 2654435761u >> 22; if (rm_tab[h].t != t && (rm_tab[h ^ 1].t == t || (int32_t)(rm_tab[h ^ 1].used - rm_tab[h].used) < 0)) h ^= 1;
    RunM *r = rm_tab[h].r;
    if (r && rm_tab[h].t == t) { uint32_t bad = 0, lim = r->lim; for (uint32_t pg = t >> 12, e = (t + 4096 * r->n - 1) >> 12; pg <= e; pg++) bad |= lim - ee_pgw[pg]; if (bad >> 31) r = NULL; } else r = NULL;
    if (r && chk) for (uint32_t i = 0; i < r->n; i++) { uint32_t a = t + 4096 * i; const uint32_t *w = (const uint32_t *)(c->ram + a); uint32_t s = ee_pgw[(a + 16) >> 12], s2 = ee_pgw[(a + 4095) >> 12]; if (s2 > s) s = s2;
        if (w[0] != 0x200000ffu || w[1] != a + 4096 || r->st[i] != s || r->p + RUN_W * i != w + 4) { if (rm_bad++ < 20) fprintf(stderr, "[runs] WRONG: link %u of %u at %x: tag %08x %08x, stamp %u, was %u\n", i, r->n, t, w[0], w[1], s, r->st[i]); } }
    if (!r) {
        uint32_t n = 0, a = t, st[255];
        for (; n < 255 && a < EE_TOP - 0x10000u; n++, a += 4096) { const uint32_t *w = (const uint32_t *)(c->ram + a); uint32_t s = ee_pgw[a >> 12], s1 = ee_pgw[(a + 16) >> 12], s2 = ee_pgw[(a + 4095) >> 12];
            if (ee_gen - s < age || ee_gen - s2 < age || w[0] != 0x200000ffu || w[1] != a + 4096) break; st[n] = s1 > s2 ? s1 : s2; PLD(w + 1024); }
        if (n < 2) return 0;
        while (rd_r != rd_w && (ee_gen - rm_dead[rd_r & 2047].gen > 600 || rd_w - rd_r >= 2047)) { RunM *z = rm_dead[rd_r++ & 2047].r; gs_fx_trash(z->fx); free(z); }      /* (nothing queued is that old) */
        if (rm_tab[h].r) { rm_dead[rd_w & 2047].r = rm_tab[h].r; rm_dead[rd_w++ & 2047].gen = ee_gen; rm_tab[h].r = NULL; rm_drop++; }
        if (!(r = malloc(sizeof *r + n * 4))) return 0;
        r->p = (const uint32_t *)(c->ram + t + 16); r->n = n; r->lim = ee_gen - age; r->fk = 0; r->fx = NULL; memcpy(r->st, st, n * 4); rm_tab[h].t = t; rm_tab[h].r = r; rm_new++;
    }
    if (cap_full(0)) return 0;
    rm_tab[h].used = ee_gen; run_hold(r, 1);
    cap_n = (cap_n + 3) & ~(size_t)3; uint32_t *q = cap_dst + cap_n; uintptr_t p = (uintptr_t)r; q[0] = r->n | 0x40000000u; q[1] = 1; q[2] = (uint32_t)p; q[3] = (uint32_t)((uint64_t)p >> 32);
    if (ref_chk > 0) { uint32_t x = 2166136261u; for (size_t i = 0; i < RUN_W * r->n - 4; i++) x = (x ^ r->p[i]) * 16777619u; q[1] = 1 | (x << 1); }
    cap_n += 4; cap_hdr = (size_t)-1; ref_words += 1020 * r->n; ref_pieces += r->n; rq_w[2][3] += 1020 * r->n; rm_n++; rm_links += r->n; return (int)r->n;
}
/* DMA thread: on to the GS worker, holds and all */
static void run_send(R5900 *c, const uint32_t *h) {
    RunM *r = (RunM *)(uintptr_t)((uint64_t)h[2] | (uint64_t)h[3] << 32); FinScan *s = &fin_sc[1]; gref_c = c;
    if (ref_chk > 0) { uint32_t x = 2166136261u; for (size_t i = 0; i < RUN_W * r->n - 4; i++) x = (x ^ r->p[i]) * 16777619u; static int nb; if (h[1] != (1 | (x << 1)) && nb++ < 40) fprintf(stderr, "[ref] changed before drawing: a run of %u links at %07x\n", r->n, (unsigned)((const uint8_t *)r->p - c->ram)); }
    if (r->fk && r->s0.left == s->left && r->s0.nreg == s->nreg && r->s0.reg_i == s->reg_i && r->s0.flg == s->flg && r->s0.has_ad == s->has_ad && r->s0.regs == s->regs) *s = r->s1;
    else { unsigned long b = fin_hits; r->s0 = *s; for (uint32_t i = 0; i < r->n; i++) fin_scan(s, r->p + RUN_W * i, 255); r->s1 = *s; r->fk = fin_hits == b; }
    uint32_t *q = gsw_room(GSW_GIFRUN | 1u << 4, 1); if (!q) { run_feed(r); return; }
    q[2] = 0; q[4] = h[2]; q[5] = h[3]; q[6] = ee_gen; q[7] = 0; gsw_commit(q);
}
/* (23 Dec) The capture of the drawing lists: ~1500 tags and ~700 pieces a frame in a fight, each through sink_cap, cap_put, rec_put, ref_ok and
   infl_add_cap. The usual ones go straight to what those would write: a tag's two words and short data onto the open record, longer data in
   place as a header and a hold. Anything else returns 0 and goes the general way. CON_LISTOLD=1: off; CON_LISTCHECK=1: both, compared. */
static int lw_on; static uint32_t lw_pg, lw_cls;
static inline uint32_t lw_class(uint32_t pg) {          /* 1: unwritten for half a second, 2: not to be read in place when fresh */
    if (pg == lw_pg) return lw_cls;
    static uint32_t age = 0; if (!age) age = getenv("CON_REFAGE") ? (uint32_t)atoi(getenv("CON_REFAGE")) : 30;
    lw_pg = pg; return lw_cls = (ee_gen - ee_pgw[pg] >= age) | ((int32_t)(yb_till[pg] - ee_gen) > 0) << 1;
}
static inline void lw_hold(uint32_t pg, uint32_t lo, uint32_t hi) { yh_add(pg, lo, hi); if (pg != ic_pg) { infl_cap_flush(); ic_pg = pg; } ic_n++; }
static inline int lw_tag(R5900 *c, const uint32_t *t, uint32_t id, uint32_t data, uint32_t n) {
    if (data + 16 * n > EE_TOP || n > 511 || cap_n + 80 > cap_lim) return 0;        /* (from 2048 words on a piece may be split) */
    uint32_t *d = cap_dst; const uint32_t *w = (const uint32_t *)(c->ram + data); uint32_t ref = 0, nw = 4 * n, pg = data >> 12, e = (data + 4 * nw - 1) >> 12;
    if (nw >= 64) { uint32_t k = lw_class(pg); for (uint32_t p = pg + 1; p <= e; p++) { uint32_t k2 = lw_class(p); k = (k & k2 & 1) | ((k | k2) & 2); }
        ref = (id == 0 || id == 3 || id == 4) && k & 1 ? 1 : yref && nw >= yref && !(k & 2) ? 2 : 0; if (!ref) return 0; }
    if (cap_hdr == (size_t)-1) { cap_n = (cap_n + 3) & ~(size_t)3; cap_hdr = cap_n; d[cap_n] = 0; d[cap_n + 1] = 0; d[cap_n + 2] = d[cap_n + 3] = 0; cap_n += 4; open_n = 0; }
    d[cap_n] = t[2]; d[cap_n + 1] = t[3]; cap_n += 2; yr_in++;
    if (!ref) { cap_cpy(d + cap_n, w, nw); d[cap_hdr] += 2 + nw; cap_n += nw; open_n += 2 + nw; yr_inw += 2 + nw; lw_n++; return 1; }
    d[cap_hdr] += 2; yr_inw += 2;
    cap_n = (cap_n + 3) & ~(size_t)3; uint32_t *h = d + cap_n; uintptr_t p = (uintptr_t)w; h[0] = nw | (ref == 2 ? 0x80000000u : 0); h[1] = 1; h[2] = (uint32_t)p; h[3] = (uint32_t)((uint64_t)p >> 32);
    if (ref == 2) { yr_n++; yr_w += nw; }
    if (pg == e) lw_hold(pg, data & 0xfff, (data & 0xfff) + 4 * nw); else { lw_hold(pg, data & 0xfff, 4096); for (uint32_t p = pg + 1; p < e; p++) lw_hold(p, 0, 4096); lw_hold(e, 0, ((data + 4 * nw - 1) & 0xfff) + 1); }
    cap_n += 4; cap_hdr = (size_t)-1; ref_words += nw; ref_pieces++; lw_n++; return 1;
}
static int dma_chain(R5900 *c, int ch, uint32_t chcr, uint32_t tadr, uint32_t madr, uint32_t qwc,
                     void (*sink)(R5900 *, const uint32_t *, int)) {
    uint32_t q[4];
    int mode = (chcr >> 2) & 3;
    if (mode == 0) {                                                           /* normal */
        if (madr & 0x80000000u) madr = 0x70000000u | (madr & 0x3ff0);                 /* SPR bit: scratchpad */
        if (ch == 2) { if (cap_active) cap_gif_mem(c, madr, qwc); else gsw_gif_mem(c, madr, qwc); return 1; }
        dma_feed(c, madr, qwc, sink);
        return 1;
    }
    int tte = (chcr >> 6) & 1, tie = (chcr >> 7) & 1;
    uint32_t stack[2] = {0, 0}; int sp = 0; const int lw = lw_on && ch == 1 && cap_mode == 3 && tte && !tie;
    for (int guard = 0; guard < 1000000; guard++) {
        if (lw && tadr < EE_TOP - 0x10000u) {                                         /* the usual tags of a drawing list */
            const uint32_t *t = (const uint32_t *)(c->ram + tadr); PLD(t + 16); uint32_t n = t[0] & 0xffff, id = t[0] >> 28 & 7, a = t[1] & ~15u, d = tadr + 16, nx, end = 0; int sp2 = sp; uint32_t st = 0;
            if (a < EE_TOP) {
                switch (id) { case 0: d = a; nx = 0; end = 1; break; case 1: nx = d + n * 16; break; case 2: nx = a; break; case 3: case 4: d = a; nx = tadr + 16; break;
                    case 5: nx = a; if (sp < 2) { st = d + n * 16; sp2++; } break; case 6: if (sp) nx = stack[--sp2]; else { nx = 0; end = 1; } break; default: nx = 0; end = 1; }
                if (lw_tag(c, t, id, d, n)) { if (sp2 > sp) stack[sp] = st; sp = sp2; if (end) return 1; tadr = nx; continue; }
            }
        }
        uint32_t t0 = ee_rd32(c, tadr), t1 = ee_rd32(c, tadr + 4); if (tadr < (EE_TOP - 0x100u)) PLD(c->ram + tadr + 64);
        uint32_t n = t0 & 0xffff, id = (t0 >> 28) & 7, irq = t0 >> 31, addr = t1 & 0x7ffffff0u;
        if (t1 & 0x80000000u) addr |= 0x70000000u;                             /* SPR bit: scratchpad */
        { static long cl = -1; extern unsigned long long hw_frames; static uint32_t n0; if (cl < 0) cl = getenv("CON_CHLOG") ? atol(getenv("CON_CHLOG")) : 0;      /* CON_CHLOG=<vblank>: the GIF channel's tags of the next chains */
          if (cl && ch == 2 && cap_mode == 3 && (long)hw_frames >= cl && n0 < 3000) { n0++; uint32_t pg = (tadr & 0x3ffffff) >> 12, pd = (tadr + 16 + n * 16 - 1) >> 12 & 0x3fff; fprintf(stderr, "[ch] %07x: %08x %08x id %u n %u ages %u %u %s\n", tadr, t0, t1, id, n, ee_gen - ee_pgw[pg], ee_gen - ee_pgw[pd], t1 == tadr + 4096 ? "seq" : ""); } }
        if (t0 == 0x200000ffu && ch == 2 && cap_mode == 3 && t1 == tadr + 4096) { int k = run_try(c, tadr); if (k) { tadr += 4096u * (uint32_t)k; continue; } }
        cap_id = 8;
        if (tte && ch <= 1) { q[0] = ee_rd32(c, tadr + 8); q[1] = ee_rd32(c, tadr + 12); sink(c, q, 2); }
        cap_id = (int)id;
        uint32_t data, next;
        int end = 0;
        switch (id) {
        case 0: data = addr; next = 0; end = 1; break;                          /* refe */
        case 1: data = tadr + 16; next = tadr + 16 + n * 16; break;             /* cnt */
        case 2: data = tadr + 16; next = addr; break;                           /* next */
        case 3: case 4: data = addr; next = tadr + 16; break;                   /* ref / refs */
        case 5: data = tadr + 16; next = addr;                                  /* call */
            if (sp < 2) stack[sp++] = tadr + 16 + n * 16; break;
        case 6: data = tadr + 16; if (sp) next = stack[--sp]; else { next = 0; end = 1; } break;   /* ret */
        default: data = tadr + 16; next = 0; end = 1; break;                    /* end */
        }
        if (ch == 2) { if (cap_active) cap_gif_mem(c, data, n); else gsw_gif_mem(c, data, n); }
        else dma_feed(c, data, n, sink);
        if (end || (irq && tie)) return 1;
        tadr = next;
    }
    fprintf(stderr, "[gif] DMA chain on channel %d did not end after 1,000,000 tags\n", ch);
    return 0;
}

static void sink_vif1(R5900 *c, const uint32_t *w, int n) { vif_words(c, &vifs[1], w, n); }
static void sink_vif0(R5900 *c, const uint32_t *w, int n) { vif_words(c, &vifs[0], w, n); }
static void sink_gif(R5900 *c, const uint32_t *w, int n) { (void)c; extern uint32_t gs_cur_prog; gs_cur_prog = 0xf0003; if (n == 4) gif_qword(&gif[1], w); }

static void gif_dma_now(R5900 *c, int ch, uint32_t chcr, uint32_t madr, uint32_t qwc, uint32_t tadr);

/* VIF1 and GIF DMA on a thread of their own, as the PS2's VIF1 + VU1 run beside the EE: jobs (and the vblanks
   between them, for the GS worker's order) in issue order; the DMA thread is then the GS worker queue's only producer */
typedef struct { int kind, ch, early, rec; uint32_t chcr, madr, qwc, tadr; R5900 *c; uint64_t priv[0x18]; uint32_t *buf; size_t nw, rend; struct IpR *ip; size_t ipn; uint64_t ipt; } DJob;
/* CON_INPLACE=1 (a test): does what a chain points to stay as it was at the kick until the DMA thread is done with it? */
typedef struct IpR { uint32_t a, n, h, tag; } IpR; static int ip_on = -1; static unsigned long ip_c[2][2], ip_b[2][3]; static uint64_t ip_lag[2], ip_lagm[2];
static uint32_t ip_h(const uint8_t *r, uint32_t a, uint32_t n) { const uint32_t *w = (const uint32_t *)(r + a); uint32_t h = 2166136261u; for (uint32_t i = 0; i < n; i++) h = (h ^ w[i]) * 16777619u; return h; }
static void ip_kick(R5900 *c, DJob *j, int ch, uint32_t chcr, uint32_t madr, uint32_t qwc, uint32_t tadr) {
    static IpR t[65536]; size_t k = 0; j->ip = NULL; j->ipn = 0; j->ipt = k_now_ns(); int c2 = ch == 2;
#define IPA(a_, n_, g_) do { uint32_t x_ = (a_); if (x_ >= 0x20000000u && x_ < 0x40000000u) x_ &= 0x0fffffffu; if ((n_) && k < 65536) { if (x_ >= EE_TOP) ip_b[c2][2]++; else { t[k].a = x_; t[k].n = (n_); t[k].tag = (g_); t[k].h = ip_h(c->ram, x_, (n_)); k++; } } } while (0)
    if (((chcr >> 2) & 3) == 0) { IPA(madr, qwc * 4, 9); }
    else { uint32_t stack[2]; int sp = 0;
        for (int g = 0; g < 100000; g++) { uint32_t t0 = ee_rd32(c, tadr), t1 = ee_rd32(c, tadr + 4), n = t0 & 0xffff, id = t0 >> 28 & 7, irq = t0 >> 31, addr = t1 & 0x7ffffff0u, data, next; int end = 0; if (t1 & 0x80000000u) addr |= 0x70000000u;
            IPA(tadr, 4, 8);
            switch (id) { case 0: data = addr; next = 0; end = 1; break; case 1: data = tadr + 16; next = tadr + 16 + n * 16; break; case 2: data = tadr + 16; next = addr; break; case 3: case 4: data = addr; next = tadr + 16; break;
                case 5: data = tadr + 16; next = addr; if (sp < 2) stack[sp++] = tadr + 16 + n * 16; break; case 6: data = tadr + 16; if (sp) next = stack[--sp]; else { next = 0; end = 1; } break; default: data = tadr + 16; next = 0; end = 1; }
            IPA(data, n * 4, id); if (end || (irq && (chcr >> 7 & 1))) break; tadr = next; } }
    j->ip = malloc(k * sizeof *t + 1); if (j->ip) { memcpy(j->ip, t, k * sizeof *t); j->ipn = k; ip_c[c2][0]++; ip_c[c2][1] += k; }
}
static struct { uint32_t k; unsigned long n, w; } ip_t[2][512];   /* changed pieces by 64 KB region and kind */
static void ip_check(DJob *j, int at) {
    if (!j->ip) return; int c2 = j->ch == 2; static int said;
    if (!at) { static int lag = -1; if (lag < 0) lag = getenv("CON_INPLACELAG") ? atoi(getenv("CON_INPLACELAG")) : 0; int64_t d = (int64_t)(j->ipt + lag * 1000000ull - k_now_ns()); if (lag && d > 0) k_sleep_us((uint32_t)(d / 1000)); }
    if (!at) { uint64_t l = k_now_ns() - j->ipt; ip_lag[c2] += l; if (l > ip_lagm[c2]) ip_lagm[c2] = l; }
    for (size_t i = 0; i < j->ipn; i++) { const IpR *r = &j->ip[i]; if (ip_h(j->c->ram, r->a, r->n) == r->h) continue; ip_b[c2][at]++;
        if (at) { uint32_t q = (r->a >> 16) << 4 | r->tag; int z = 0; while (z < 511 && ip_t[c2][z].n && ip_t[c2][z].k != q) z++; ip_t[c2][z].k = q; ip_t[c2][z].n++; ip_t[c2][z].w += r->n; }
        if (said < 60) { said++; fprintf(stderr, "[inplace] ch %d %s: %u words at %07x (kind %u) changed, piece %u of %u, %.1f ms after the kick\n", j->ch, at ? "at the end" : "before", r->n, r->a, r->tag, (unsigned)i, (unsigned)j->ipn, (k_now_ns() - j->ipt) / 1e6); } }
    if (at) { free(j->ip); j->ip = NULL; }
}
static void ip_stats(void) { if (ip_on > 0) for (int c = 0; c < 2; c++) { fprintf(stderr, "  [inplace] ch %d: %lu chains, %lu pieces, changed before %lu, at the end %lu, not in RAM %lu; started %.1f ms after the kick, at most %.1f\n", c + 1, ip_c[c][0], ip_c[c][1], ip_b[c][0], ip_b[c][1], ip_b[c][2], ip_c[c][0] ? ip_lag[c] / 1e6 / ip_c[c][0] : 0, ip_lagm[c] / 1e6);
    ip_c[c][0] = ip_c[c][1] = ip_b[c][0] = ip_b[c][1] = ip_b[c][2] = 0; ip_lag[c] = ip_lagm[c] = 0; fprintf(stderr, "    region:kind changed (words):"); for (int q = 0; q < 24; q++) { int b = 0; for (int z = 1; z < 512; z++) if (ip_t[c][z].n > ip_t[c][b].n) b = z; if (!ip_t[c][b].n) break; fprintf(stderr, " %x:%x %lu (%lu),", ip_t[c][b].k >> 4, ip_t[c][b].k & 15, ip_t[c][b].n, ip_t[c][b].w); ip_t[c][b].n = 0; } memset(ip_t[c], 0, sizeof ip_t[c]); fprintf(stderr, "\n"); } }
/* Captured chains go into one ring, as PCSX2 hands VIF data to its VU1 thread: walked once to size, copied once,
   no malloc / free per job. rend: the ring position after this job (rend 0: the buffer was malloc'd) */
#define DJR_W (4u << 20)                     /* 16 MB (texture data goes by reference; 24 MB left the heap short) */
static uint32_t *djr; static size_t djr_w, djr_r;
static void gif_dma_buf(R5900 *c, int ch, const uint32_t *buf, size_t nw, int fin);
/* Static piece replay. A piece of VIF1 data read in place from unchanged RAM (world geometry) has the same effect
   every frame, given the same VIF state on entry: the same meshes (drawn from the GPU mesh cache with this frame's
   matrices) and the same VU1 quadwords unpacked. The first run records that; later runs draw the meshes, write the
   quadwords and set the VIF state, with no parsing or unpacking. A mesh the GPU path refuses this frame (near the
   eye, off the guard band) runs the piece the normal way, its earlier programs skipped. CON_REPLAYCHECK=1: run
   normally and compare with the record instead. */
typedef struct { int cl, wl, mode; uint32_t mask, row[4], col[4], base, ofst, tops, itops; int dbf; int cmd_left, cmd, num, imm; uint32_t code; int pend; uint32_t pc, top, itop, pid; } RpVif;
/* (24 Dec) The game sends a mesh's texture coordinates after the MSCAL that starts its program (they go straight to where the program writes its
   strip), so a program waits here for them. A piece that ends before they are complete leaves it to the next piece: started and waiting is part
   of the state (pend, pc, top, itop), and pid says which record brought its vertices (uid; 0: none, then the next piece is not replayed). Before, such a mesh was in no
   record and not drawn by a replay (holes in the sky and in a face), or run too early, with the coordinates of the mesh before it. */
static uint32_t rp_pid, rp_uid;
static inline int rp_carry(const VifState *v) { return v->pend && !v->uvd && (v->pend_pc == 0x210 || v->pend_pc == 0x220 || v->pend_pc == 0x230 || v->pend_pc == 0x240); }
/* A piece may also start inside an UNPACK or DIRECT command whose header came in the piece before (a cnt tag with the
   VIF codes, then a ref tag to the model's data: the usual layout), as long as none of its data was read yet: the
   command is then part of the state on entry; for an UNPACK begun before, with the words it already has. CON_REPLAYMID=0: only pieces that start at a command. */
static int rp_mid = -1, rp_mtg;
typedef struct RpE { uint64_t key; const uint32_t *src; uint32_t n, gen, nm, nq, un, last, size, mseg, uid; uint32_t *ub; unsigned long resets; RpVif out; RpM *m; uint32_t *qa; uint32_t *qd; uint16_t *lvn; uint32_t (*lv)[5]; uint32_t ng; uint32_t *rg; uint8_t *qm; uint32_t wn, nf; uint16_t *wo; uint32_t *wv, *fl, *lm; uint8_t lm0, lmn; uint16_t rdn; uint32_t fq, bsz; int flp, dep, sets; PBat *b; uint32_t npf; struct { uint32_t pc; void *fn; } pf[3]; } RpE;   /* lm: lmn words from word lm0, a bit per written word; then rdn pairs (word, bits): what its meshes read that it does not write first; then lmn + 1 places in the word list; rg: ng ranges of written quadwords (start | length << 16, then offsets into qd), qm: each one's lanes */
#define RP_TAB 16384
extern int gm_seg_of(const void *e); static void gsw_mark(volatile int *p, uint32_t kind);
static RpE *rp_tab; static uint8_t *rp_mem; static size_t rp_used; static int rp_on = -1, rp_chk;
static unsigned long rp_live, rp_hit, rp_recd, rp_fail, rp_nobase, rp_badn, rp_chkok, rp_chkbad;
#define RP_ARENA (12u << 20)              /* (22 Dec: 8 -> 12 MB for the word lists; the night run kept ~7.8 MB) */
/* its store: 12 segments of 1 MB in turn, as the mesh store's (hle_mesh.c): it was emptied whole when full, all pieces recorded again.
   last: vblank of the last replay; size: its bytes, all of them from m on; mseg: mesh store segments its meshes lie in.
   CON_RPSEGS=n: only n segments (a test) */
#define RP_SEG (1u << 20)
#define RP_NSEG (RP_ARENA / RP_SEG)
#define RP_SLN 4096
static uint16_t rp_sl[RP_NSEG][RP_SLN]; static uint32_t rp_sn[RP_NSEG], rp_cur, rp_ns = RP_NSEG, rp_sf[RP_NSEG]; static volatile int rp_spass[RP_NSEG];
unsigned long rp_moves, rp_mv_n, rp_mv_drop, gm_epoch; uint64_t rp_mv_ns, rp_mv_wait;
static inline int rp_in(const RpE *e, uint32_t s) { return e->key && (uintptr_t)e->m - (uintptr_t)rp_mem - s * RP_SEG < RP_SEG; }
/* empties segment s into the present one: records replayed in the last 10 s move, at most 3/4 of a segment, the last second's first */
static void rp_evict(uint32_t s) {
    extern unsigned long long hw_frames; uint64_t t0 = k_now_ns(); uint32_t now = (uint32_t)hw_frames, end = (rp_cur + 1) * RP_SEG; size_t lim = rp_used + RP_SEG * 3 / 4;
    if (!rp_sn[s]) return;
    rv_flush(4);
    for (int k = 0; k < 3; k++) { uint32_t since = k ? now > 600 ? now - 600 : 0 : now > 60 ? now - 60 : 0;
        for (uint32_t i = 0; i < rp_sn[s]; i++) { RpE *e = &rp_tab[rp_sl[s][i]]; if (!rp_in(e, s)) continue;
            if (k == 2) { e->key = 0; e->n = 0; rp_mv_drop++; continue; }
            if (e->last < since || rp_used + e->size > lim || rp_used + e->size > end || rp_sn[rp_cur] == RP_SLN) continue;
            uint8_t *o = (uint8_t *)e->m, *p = rp_mem + rp_used; ptrdiff_t d = p - o; memcpy(p, o, e->size); rp_used += e->size;
#define MV(f) e->f = (void *)((uint8_t *)e->f + d)
            MV(m); MV(qa); MV(qd); MV(ub); MV(lv); MV(lvn); MV(rg); MV(qm); MV(wo); MV(wv); MV(fl); MV(lm);
            if (e->b) { MV(b); PBat *b = e->b;
#undef MV
                b->ent = (const PEnt *)((const uint8_t *)b->ent + d); b->ma = (const uint16_t *)((const uint8_t *)b->ma + d); b->mi += d; b->box = (float (*)[4])((uint8_t *)b->box + d);
                for (uint32_t j = 0; j < b->n; j++) if (!(b->ent[j].a & 3)) ((PEnt *)b->ent)[j].p = (const uint8_t *)b->ent[j].p + d; }
            rp_sl[rp_cur][rp_sn[rp_cur]++] = (uint16_t)(e - rp_tab); rp_mv_n++; } }
    rp_sn[s] = 0; rp_sf[s] = 0; rp_spass[s] = 0; gsw_mark(&rp_spass[s], 2); rp_moves++; rp_mv_ns += k_now_ns() - t0;
}
static uint8_t *rp_room(size_t need, RpE *e) {               /* for slot e */
    static int first = 1; if (first) { first = 0; for (int k = 0; k < (int)RP_NSEG; k++) rp_spass[k] = 1; const char *x = getenv("CON_RPSEGS"); if (x) { rp_ns = (uint32_t)atoi(x); if (rp_ns < 3 || rp_ns > RP_NSEG) rp_ns = RP_NSEG; } }
    if (need > RP_SEG / 4) return NULL;
    while (rp_used + need > (rp_cur + 1) * RP_SEG || rp_sn[rp_cur] == RP_SLN) {
        rp_sf[rp_cur] = (uint32_t)(rp_used - rp_cur * RP_SEG); uint32_t nx = (rp_cur + 1) % rp_ns;
        if (!rp_spass[nx]) { uint64_t t0 = k_now_ns(); while (!__atomic_load_n(&rp_spass[nx], __ATOMIC_ACQUIRE)) k_sleep_us(100); rp_mv_wait += k_now_ns() - t0; }
        rp_cur = nx; rp_used = nx * RP_SEG; rp_sn[nx] = 0; rp_evict((nx + 1) % rp_ns); }
    uint8_t *p = rp_mem + rp_used; rp_used += need; rp_sl[rp_cur][rp_sn[rp_cur]++] = (uint16_t)(e - rp_tab); rp_sf[rp_cur] = (uint32_t)(rp_used - rp_cur * RP_SEG);
    return p;
}
/* hle_mesh.c gm_evict: the meshes of segment s in use by records replayed since then; afterwards the records follow the meshes, or go with them */
void rp_mesh_mark(uint32_t s, uint32_t since) { if (rp_tab) for (uint32_t t = 0; t < RP_NSEG; t++) for (uint32_t i = 0; i < rp_sn[t]; i++) {
    const RpE *e = &rp_tab[rp_sl[t][i]]; if (!(e->mseg >> s & 1) || e->last < since || !rp_in(e, t)) continue;
    for (uint32_t j = 0; j < e->nm; j++) if (e->m[j].pc != ~0u && gm_seg_of(e->m[j].e) == (int)s) { MeshE *x = e->m[j].e; if (x->last < e->last) x->last = e->last; } } }
void rp_mesh_fix(uint32_t s, uint32_t to) { gm_epoch++; if (rp_tab) for (uint32_t t = 0; t < RP_NSEG; t++) for (uint32_t i = 0; i < rp_sn[t]; i++) {
        RpE *e = &rp_tab[rp_sl[t][i]]; if (!(e->mseg >> s & 1) || !rp_in(e, t)) continue; int gone = 0;
        for (uint32_t j = 0; j < e->nm; j++) if (e->m[j].pc != ~0u && gm_seg_of(e->m[j].e) == (int)s) { MeshE *n = ((MeshE *)e->m[j].e)->fwd; if (!n) { gone = 1; break; } }
        if (gone) { e->key = 0; e->n = 0; continue; }                 /* (its memory stays as it is: a replay of it may be under way) */
        for (uint32_t j = 0; j < e->nm; j++) if (e->m[j].pc != ~0u && gm_seg_of(e->m[j].e) == (int)s) e->m[j].e = ((MeshE *)e->m[j].e)->fwd;
        if (e->b) for (uint32_t j = 0; j < e->b->n; j++) { PEnt *x = (PEnt *)&e->b->ent[j]; if ((x->a & 3) && gm_seg_of(x->p) == (int)s) x->p = ((const MeshE *)x->p)->fwd; }
        e->mseg = (e->mseg & ~(1u << s)) | 1u << to; }
    if (rp_rec) for (int j = 0; j < rp_nm && j < RP_MAXM; j++) if (rp_m[j].pc != ~0u && gm_seg_of(rp_m[j].e) == (int)s && !(rp_m[j].e = ((MeshE *)rp_m[j].e)->fwd)) { rp_bad = 1; rp_why[3]++; } }
extern unsigned long gm_resets;
static void rp_get(const VifState *v, RpVif *s) { s->cl = v->cl; s->wl = v->wl; s->mode = v->mode; s->mask = v->mask; memcpy(s->row, v->row, 16); memcpy(s->col, v->col, 16);
    s->base = v->base; s->ofst = v->ofst; s->tops = v->tops; s->itops = v->itops; s->dbf = v->dbf;
    s->cmd_left = v->cmd_left; s->cmd = v->cmd; s->num = v->num; s->imm = v->imm; s->code = v->code;
    if (v->pend) s->pend = 1, s->pc = v->pend_pc, s->top = vu1.top, s->itop = vu1.itop, s->pid = rp_pid; else s->pend = 0, s->pc = s->top = s->itop = s->pid = 0; }
static void rp_set(VifState *v, const RpVif *s) { v->cl = s->cl; v->wl = s->wl; v->mode = s->mode; v->mask = s->mask; memcpy(v->row, s->row, 16); memcpy(v->col, s->col, 16);
    v->base = s->base; v->ofst = s->ofst; v->tops = s->tops; v->itops = s->itops; v->dbf = s->dbf;
    v->cmd_left = s->cmd_left; v->cmd = s->cmd; v->num = s->num; v->imm = s->imm; v->code = s->code;
    v->pend = s->pend; v->uvd = 0; if (s->pend) v->pend_pc = s->pc, vu1.top = s->top, vu1.itop = s->itop; }
static uint64_t rp_key(const uint32_t *d, size_t n, const RpVif *s) {
    uint64_t k = 1469598103934665603ull; const uint32_t *w = (const uint32_t *)s;
    k = (k ^ (uintptr_t)d) * 1099511628211ull; k = (k ^ n) * 1099511628211ull;
    for (size_t i = 0; i < sizeof *s / 4; i++) k = (k ^ w[i]) * 1099511628211ull;
    return k;
}
static uint32_t rp_stamp(R5900 *c, const uint32_t *d, size_t n) {          /* the last vblank the piece's pages were written */
    extern uint32_t ee_pgw[EE_PAGES]; size_t o = (size_t)((const uint8_t *)d - c->ram), e = o + n * 4 - 1; uint32_t s = 0;
    if (o >= EE_TOP || e >= EE_TOP) return ~0u;
    for (size_t pg = o >> 12; pg <= e >> 12; pg++) if (ee_pgw[pg] > s) s = ee_pgw[pg];
    return s;
}
static RpE *rp_slot(uint64_t key) {   /* its place, else the one of its two places that is free or was used longer ago */
    RpE *a = &rp_tab[(key ^ key >> 31) & (RP_TAB - 2)], *b = a + 1; return a->key == key ? a : b->key == key ? b : !a->key ? a : !b->key ? b : a->last <= b->last ? a : b; }
static int rp_valid(R5900 *c, const RpE *e, uint64_t key, const uint32_t *d, size_t n) {
    if (!(e->key == key && e->src == d && e->n == n && e->resets == gm_resets && rp_stamp(c, d, n) < e->gen)) return 0;
    for (uint32_t i = 0; i < e->npf; i++) if (e->pf[i].fn != vu1_fn_cur(e->pf[i].pc)) return 0;
    return 1;
}
typedef struct { uint32_t tag; uint16_t dep, lost; } DepT; static DepT dep_t[8192][2];       /* lost: recorded that many times in a row and not once replayed (data the game writes every frame) */
#define RP_LOST 4
 static RpVif rp_in0;   /* (by piece) what it depends on, once recorded; the state before the piece at hand */
static inline uint32_t dep_h(const uint32_t *d, size_t n, const RpVif *in) { uint32_t h = (uint32_t)(uintptr_t)d * 2654435761u; h = (h ^ (uint32_t)n) * 16777619u; h = (h ^ (uint32_t)in->cmd_left) * 16777619u; h = (h ^ in->code) * 16777619u; return h ^ h >> 15; }
static DepT *dep_at(uint32_t h) { DepT *t = dep_t[h & 8191]; return t[0].tag == h || (t[1].tag != h && !t[0].tag) ? t : t + 1; }   /* its place, or one to use */
static uint64_t rp_keyd(const uint32_t *d, size_t n, const RpVif *in, uint32_t dep) { RpVif k = *in; if (!(dep & 1)) memset(k.row, 0, sizeof k.row); if (!(dep & 2)) k.itops = 0; return rp_key(d, n, &k) ^ dep * 0x9e3779b97f4a7c15ull; }
static void rp_outs(RpVif *o, const RpE *e, const RpVif *in) { *o = e->out; if (!(e->sets & 1)) memcpy(o->row, in->row, 16); if (!(e->sets & 2)) o->itops = in->itops; }
static uint64_t rp_key_un(uint64_t key, const VifState *v) {   /* an unpack begun in the piece before: its words so far */
    if (v->cmd_left && v->un) { key = (key ^ (uint32_t)v->un) * 1099511628211ull; for (int i = 0; i < v->un; i++) key = (key ^ v->ubuf[i]) * 1099511628211ull; } return key; }
/* (23 Dec) The mirrored record. The game sends its world through VU1's two buffers in turn, so one object more or less in front swaps the buffers of
   everything behind it, and every piece after it (up to 140 in one frame, 15-48 ms of the DMA thread in Vita3K: the stutters in new places) was recorded
   again, although a record for the other buffer was there. A piece that stands inside its buffers (rp_flp) does the same in either, 0x17b quadwords
   apart: its record for the one is made from the other's by swapping the two halves of its word lists. CON_NOFLIP=1: as before; CON_FLIPCHECK=1: record as
   before and compare with the mirrored record */
static void bitcpy(uint32_t *d, uint32_t db, const uint32_t *s, uint32_t sb, uint32_t n) {   /* n bits; d's are 0 */
    while (n) { uint32_t o = db & 31, k = 32 - o < n ? 32 - o : n, so = sb & 31; uint32_t x = s[sb >> 5] >> so; if (so && 32 - so < k) x |= s[(sb >> 5) + 1] << (32 - so);
        if (k < 32) x &= (1u << k) - 1; d[db >> 5] |= x << o; db += k; sb += k; n -= k; } }
static void bitclr(uint32_t *d, uint32_t b, uint32_t n) { while (n) { uint32_t o = b & 31, k = 32 - o < n ? 32 - o : n; d[b >> 5] &= ~((k == 32 ? ~0u : (1u << k) - 1) << o); b += k; n -= k; } }
static uint32_t rp_lob(const uint16_t *w, uint32_t n, uint32_t x) { uint32_t a = 0; while (n) { uint32_t h = n / 2; if (w[a + h] < x) a += h + 1, n -= h + 1; else n = h; } return a; }   /* the first >= x */
typedef struct { uint32_t lm[129], lm0, lmn; } FlMap;
static size_t rp_flip_size(const RpE *s, FlMap *m) {
    uint32_t t[129] = {0}; memcpy(t + s->lm0, s->lm, 4 * (size_t)s->lmn); memset(m->lm, 0, sizeof m->lm);
    memcpy(m->lm, t, FL_B / 2); bitcpy(m->lm, 4 * FL_B, t, 4 * (FL_B + FL_O), 4 * FL_O); bitcpy(m->lm, 4 * (FL_B + FL_O), t, 4 * FL_B, 4 * FL_O); bitcpy(m->lm, 4 * FL_E, t, 4 * FL_E, 4096 - 4 * FL_E);
    uint32_t a = 0, b = 128; while (a < 128 && !m->lm[a]) a++; while (b > a && !m->lm[b - 1]) b--; m->lm0 = a < 128 ? a : 127; m->lmn = b - a;
    size_t nl = 0; for (uint32_t i = 0; i < s->nm; i++) nl += s->lvn[i];
    return ((4 * m->lmn + 8 * s->rdn + 2 * m->lmn + 4 + sizeof(RpM) * s->nm + 16 * s->fq + 2 * s->nm + 20 * nl + 4 * s->un + 4 + 15 + 8 + 3 + 8 * s->nf + 6 * s->wn) & ~(size_t)15) + ((s->bsz + 31) & ~(size_t)15);
}
static void rp_flip(const RpE *s, RpE *e, uint8_t *p, const FlMap *fm) {   /* fills all but key, last, size */
    e->src = s->src; e->dep = s->dep; e->sets = s->sets; e->n = s->n; e->gen = s->gen; e->resets = s->resets; e->mseg = s->mseg; e->uid = s->uid; e->flp = 1; e->out = s->out; e->out.dbf ^= 1; e->out.tops = FL_B + (e->out.dbf ? FL_O : 0); if (e->out.pend) e->out.top = 2 * FL_B + FL_O - e->out.top;
    e->nm = s->nm; e->m = (RpM *)p; memcpy(e->m, s->m, sizeof(RpM) * s->nm); p += sizeof(RpM) * s->nm; for (uint32_t i = 0; i < s->nm; i++) if (e->m[i].pc != ~0u) e->m[i].top = 2 * FL_B + FL_O - e->m[i].top;
    size_t nl = 0; for (uint32_t i = 0; i < s->nm; i++) nl += s->lvn[i];
    e->nq = e->ng = 0; e->qa = e->rg = (uint32_t *)p; e->qm = p; e->lv = (uint32_t (*)[5])p; memcpy(p, s->lv, 20 * nl); p += 20 * nl; e->lvn = (uint16_t *)p; memcpy(p, s->lvn, 2 * (size_t)s->nm); p += (2 * s->nm + 3) & ~3u;
    e->fq = s->fq; e->qd = (uint32_t *)p; memcpy(p, s->qd, 16 * (size_t)s->fq); p += 16 * s->fq; e->un = s->un; e->ub = (uint32_t *)p; memcpy(p, s->ub, 4 * (size_t)s->un); p += 4 * s->un;
    uint32_t nf = s->nf, nw = s->wn, lmn = fm->lmn, lm0 = fm->lm0, q = 0, lw[129]; e->nf = nf; e->fl = (uint32_t *)p; p += 8 * nf; memcpy(lw, fm->lm, sizeof lw);
    /* the parts in their new order: below both, the second buffer's, the first's, above */
    { uint32_t k[5] = {0, 0, 0, 0, nf}; for (uint32_t r = 0; r < nf; r++) { uint32_t a = s->fl[r] & 0xffff; if (a < FL_B) k[1]++; if (a < FL_B + FL_O) k[2]++; if (a < FL_E) k[3]++; }
      static const uint8_t od[4] = {0, 2, 1, 3}; for (int j = 0; j < 4; j++) for (uint32_t r = k[od[j]]; r < k[od[j] + 1]; r++, q++) {
          uint32_t a = (s->fl[r] & 0xffff) + (od[j] == 2 ? -FL_O : od[j] == 1 ? FL_O : 0); e->fl[q] = a | (s->fl[r] & 0xffff0000u); e->fl[nf + q] = s->fl[nf + r]; bitclr(lw, 4 * a, (s->fl[r] >> 16) * 4); } }
    e->lm = (uint32_t *)p; e->lm0 = (uint8_t)lm0; e->lmn = (uint8_t)lmn; e->rdn = s->rdn; memcpy(p, fm->lm + lm0, 4 * lmn); p += 4 * lmn; memcpy(p, s->lm + s->lmn, 8 * (size_t)s->rdn); p += 8 * (size_t)s->rdn;
    uint16_t *li = (uint16_t *)p; p += (2 * lmn + 5) & ~3u; { uint32_t k = 0; for (uint32_t w = 0; w < lmn; w++) { uint32_t x = lw[lm0 + w]; li[w] = (uint16_t)(k | (x != fm->lm[lm0 + w] ? 0x8000 : 0)); k += (uint32_t)__builtin_popcount(x); } li[lmn] = (uint16_t)k; }
    e->wn = nw; e->wv = (uint32_t *)p; p += 4 * nw; e->wo = (uint16_t *)p;
    { uint32_t k0 = rp_lob(s->wo, nw, 4 * FL_B), k1 = k0 + rp_lob(s->wo + k0, nw - k0, 4 * (FL_B + FL_O)), k2 = k1 + rp_lob(s->wo + k1, nw - k1, 4 * FL_E), na = k1 - k0, nb = k2 - k1; const uint16_t *so = s->wo; uint16_t *o = e->wo;
      memcpy(o, so, 2 * k0); for (uint32_t i = 0; i < nb; i++) o[k0 + i] = (uint16_t)(so[k1 + i] - 4 * FL_O); for (uint32_t i = 0; i < na; i++) o[k0 + nb + i] = (uint16_t)(so[k0 + i] + 4 * FL_O); memcpy(o + k2, so + k2, 2 * (size_t)(nw - k2));
      memcpy(e->wv, s->wv, 4 * k0); memcpy(e->wv + k0, s->wv + k1, 4 * nb); memcpy(e->wv + k0 + nb, s->wv + k0, 4 * na); memcpy(e->wv + k2, s->wv + k2, 4 * (size_t)(nw - k2)); }
    p += 2 * nw; e->b = NULL; e->bsz = s->bsz;
    if (s->b) { PBat *b = (PBat *)(((uintptr_t)p + 15) & ~(uintptr_t)15); ptrdiff_t d = (uint8_t *)b - (uint8_t *)s->b; memcpy(b, s->b, s->bsz); e->b = b;
        b->ent = (const PEnt *)((const uint8_t *)b->ent + d); b->ma = (const uint16_t *)((const uint8_t *)b->ma + d); b->mi += d; b->box = (float (*)[4])((uint8_t *)b->box + d);
        for (uint32_t j = 0; j < b->n; j++) if (!(b->ent[j].a & 3)) ((PEnt *)b->ent)[j].p = (const uint8_t *)b->ent[j].p + d; }
    e->npf = s->npf; memcpy(e->pf, s->pf, sizeof e->pf);
}
static int rp_leg, fl_on, fl_chk, fc_on; static RpE fc_e; static unsigned long fl_n, fl_ok, fl_bad, fl_not, vn_n; static uint64_t fl_ns;   /* rp_leg: the records also have the arrays the old ways and checks read */
static void rp_flip_cmp(const RpE *a, const RpE *b, const R5900 *c) {      /* a: recorded, b: mirrored */
    uint32_t bad = 0; if (a->nm != b->nm || a->wn != b->wn || a->nf != b->nf || a->fq != b->fq || a->lmn != b->lmn || a->lm0 != b->lm0 || a->rdn != b->rdn || a->un != b->un || a->npf != b->npf || a->bsz != b->bsz || !a->b != !b->b || a->dep != b->dep || a->sets != b->sets) bad |= 1;
    else { for (uint32_t i = 0; i < a->nm; i++) { const RpM *x = &a->m[i], *y = &b->m[i]; if (x->pc != y->pc || x->top != y->top || x->itop != y->itop || x->e != y->e || x->fn != y->fn) bad |= 2; }
        if (memcmp(a->wo, b->wo, 2 * a->wn)) bad |= 4; if (memcmp(a->wv, b->wv, 4 * a->wn)) bad |= 8; if (memcmp(a->fl, b->fl, 4 * a->nf)) bad |= 16;
        else for (uint32_t r = 0; r < a->nf; r++) if (memcmp(a->qd + a->fl[a->nf + r], b->qd + b->fl[a->nf + r], (a->fl[r] >> 16) * 16)) bad |= 32;
        if (memcmp(a->lm, b->lm, 4 * a->lmn + 8 * a->rdn)) bad |= 64; if (memcmp(a->lm + a->lmn + 2 * a->rdn, b->lm + a->lmn + 2 * a->rdn, 2 * a->lmn + 2)) bad |= 128;
        size_t nl = 0; for (uint32_t i = 0; i < a->nm; i++) nl += a->lvn[i]; if (memcmp(a->lvn, b->lvn, 2 * a->nm) || memcmp(a->lv, b->lv, 20 * nl)) bad |= 256;
        { RpVif x, y; rp_outs(&x, a, &rp_in0); rp_outs(&y, b, &rp_in0); x.pid = y.pid = 0; if (memcmp(&x, &y, sizeof x)) bad |= 512; } if (memcmp(a->ub, b->ub, 4 * a->un)) bad |= 1024; if (a->mseg != b->mseg) bad |= 2048;
        if (a->b) { const PBat *x = a->b, *y = b->b; if (x->n != y->n || x->nmat != y->nmat || x->pl != y->pl || x->two != y->two || memcmp(x->ma, y->ma, 2 * x->nmat) || memcmp(x->box, y->box, 32 * (size_t)x->nmat)) bad |= 4096;
            else for (uint32_t j = 0; j < x->n; j++) if (x->ent[j].a != y->ent[j].a || ((x->ent[j].a & 3) ? x->ent[j].p != y->ent[j].p : memcmp(x->ent[j].p, y->ent[j].p, 16 * (size_t)(x->ent[j].a >> 2)) != 0)) bad |= 8192; } }
    if (bad && fl_bad++ < 30) fprintf(stderr, "[flipcheck] differs (%x): piece %08x, %u words, %u meshes\n", bad, (uint32_t)((const uint8_t *)a->src - c->ram), a->n, a->nm);
    if (!bad) fl_ok++;
}
/* pieces that cannot be recorded (a program that is no mesh, ...), by their key: only every 64th time tried again */
#define VN_N 1024
static struct { uint64_t key; uint32_t gen, k; } vn_t[VN_N];
static uint32_t rp_unn, rp_unb[1040];             /* the words of an unpack begun in the piece before */
static inline uint32_t vn_i(uint64_t key) { return (uint32_t)(key ^ key >> 29) & (VN_N - 1); }
/* CON_PIECECHECK=1: entries i.. as one record against the same entries one by one, from the same state, neither of them sent */
static void rp_piece_check(const RpE *e, uint32_t i, const uint32_t (**lvp)[5]) {
    extern int gm_piece(VU *v, const PBat *b, uint32_t i); extern void gm_lt_swap(void *, int); (void)lvp;
    static VU v0, v1; static struct { float l[LT_N][4]; int h; } l0; static uint32_t p0[48]; static unsigned long ok, bad, ents;
    v0 = vu1; gm_lt_swap(&l0, 0); memcpy(p0, pc_lt, 192); FinScan f0 = fin_sc[0], f2 = fin_sc[2]; uint32_t w0 = gsw_w;
    pc_mode = 2; pc_h = 1; pc_nev = 0; int k = gm_piece(&vu1, e->b, i); pc_mode = 0; uint64_t h1 = pc_h; uint32_t n1 = pc_nev; v1 = vu1;
    vu1 = v0; gm_lt_swap(&l0, 1); memcpy(pc_lt, p0, 192); fin_sc[0] = f0; fin_sc[2] = f2;
    if (k <= (int)i) return;
    pc_mode = 1; pc_h = 1; pc_nev = 0; int ref = 0;
    for (uint32_t j = i; j < (uint32_t)k; j++) {
        if (e->m[j].pc == ~0u) { gsw_gif(0, (const uint32_t *)e->m[j].e, e->m[j].top); continue; }
        vu1.top = e->m[j].top; vu1.itop = e->m[j].itop; if (!hle_gpumesh_ex(&vu1, e->m[j].pc, e->m[j].e)) { ref = 1; break; } }
    pc_mode = 0; (void)w0;
    int d = (ref ? 1 : 0) | (pc_h != h1 ? 2 : 0) | (pc_nev != n1 ? 4 : 0) | (memcmp(v1.vf, vu1.vf, sizeof v1.vf) ? 8 : 0);
    if (d) { if (bad++ < 20) fprintf(stderr, "[piececheck] differs (%d): entries %u-%d of %u, events %u / %u\n", d, i, k, e->nm, n1, pc_nev); } else ok++;
    ents += (uint32_t)k - i;
    if (((ok + bad) & 16383) == 0) fprintf(stderr, "[piececheck] %lu records same, %lu differ; %lu entries\n", ok, bad, ents);
    vu1 = v0; gm_lt_swap(&l0, 1); memcpy(pc_lt, p0, 192); fin_sc[0] = f0; fin_sc[2] = f2;
}
/* CON_RPWHY=1: why a piece is recorded (again): new; its data written since; another VIF state before it (which parts); another piece in its slot */
static struct { const uint32_t *d; uint32_t n; RpVif s; uint64_t key; uint32_t last; } *rw_t; static unsigned long rw_c[8], rw_f[16];
static void rp_why_note(R5900 *c, const uint32_t *d, size_t n, const RpVif *in, uint64_t key, const RpE *e) {
    extern unsigned long long hw_frames; if (!rw_t && !(rw_t = calloc(16384, sizeof *rw_t))) return;
    uint32_t k = (uint32_t)(((uintptr_t)d >> 4) * 2654435761u >> 18); int t = 0; while (t < 64 && rw_t[k].d && (rw_t[k].d != d || rw_t[k].n != n)) { k = (k + 1) & 16383; t++; }
    if (rw_t[k].d != d || rw_t[k].n != n) rw_c[0]++;
    else if (rw_t[k].key != key) { rw_c[1]++; const RpVif *o = &rw_t[k].s;
        rw_f[0] += o->cl != in->cl || o->wl != in->wl; rw_f[1] += o->mode != in->mode; rw_f[2] += o->mask != in->mask; rw_f[3] += memcmp(o->row, in->row, 16) != 0; rw_f[4] += memcmp(o->col, in->col, 16) != 0; rw_f[5] += o->base != in->base || o->ofst != in->ofst;
        rw_f[6] += o->tops != in->tops; rw_f[7] += o->itops != in->itops; rw_f[8] += o->dbf != in->dbf; rw_f[9] += o->cmd_left != in->cmd_left; rw_f[10] += o->cmd != in->cmd; rw_f[11] += o->num != in->num; rw_f[12] += o->imm != in->imm; rw_f[13] += o->code != in->code; }
    else if (e->key != key) rw_c[e->key && (uint32_t)hw_frames - e->last < 60 ? 2 : 3]++;
    else if (rp_stamp(c, d, n) >= e->gen) rw_c[4]++; else rw_c[5]++;
    rw_t[k].d = d; rw_t[k].n = (uint32_t)n; rw_t[k].s = *in; rw_t[k].key = key; rw_t[k].last = (uint32_t)hw_frames;
    static unsigned long long f0; if (hw_frames - f0 >= 300) { f0 = hw_frames;
        fprintf(stderr, "[rpwhy] recorded: new %lu, another state before it %lu, slot in use by another %lu, gone from its slot %lu, written since %lu, else %lu; state: cl %lu mode %lu mask %lu row %lu col %lu base/ofst %lu tops %lu itops %lu dbf %lu left %lu cmd %lu num %lu imm %lu code %lu\n",
            rw_c[0], rw_c[1], rw_c[2], rw_c[3], rw_c[4], rw_c[5], rw_f[0], rw_f[1], rw_f[2], rw_f[3], rw_f[4], rw_f[5], rw_f[6], rw_f[7], rw_f[8], rw_f[9], rw_f[10], rw_f[11], rw_f[12], rw_f[13]); memset(rw_c, 0, sizeof rw_c); memset(rw_f, 0, sizeof rw_f); }
}
static int rp_try(R5900 *c, const uint32_t *d, size_t n, int fin, RpE **rec_slot, uint64_t *rkey) {   /* 1: replayed */
    VifState *v = &vifs[1]; *rec_slot = NULL; { extern uint32_t gm_serial; gm_serial++; }
    if (rp_on < 0) { rp_on = getenv("CON_REPLAY") != NULL && getenv("CON_DEFER") == NULL && (rp_tab = calloc(RP_TAB, sizeof *rp_tab)) != NULL;
        rp_chk = getenv("CON_REPLAYCHECK") != NULL; fl_chk = getenv("CON_FLIPCHECK") != NULL; { const char *x = getenv("CON_RPWL");
        rp_leg = rp_chk || (x && x[0] == '0') || getenv("CON_WLCHECK") || getenv("CON_RGCHECK") || getenv("CON_AB4OLD") || getenv("CON_RPLANES") || getenv("CON_RPBSL_TOGGLE"); } fl_on = !rp_leg && !getenv("CON_NOFLIP"); }
    { static int tg = -1; if (tg < 0) tg = getenv("CON_REPLAY_TOGGLE") != NULL; extern unsigned long long hw_frames;   /* A/B: off every other 30 s */
      if (tg && rp_on > 0 && (hw_frames / 1800) % 2) return 0; }
    if (rp_mid < 0) { const char *s = getenv("CON_REPLAYMID"); rp_mid = !s || s[0] != '0'; rp_mtg = getenv("CON_REPLAYMID_TOGGLE") != NULL; }
    if (rp_mtg) { extern unsigned long long hw_frames; int on = (hw_frames / 1200) % 2 == 0;   /* A/B: mid-command pieces and CPU meshes off every other 20 s */
        if (on != rp_mid) { rp_mid = on; memset(rp_tab, 0, RP_TAB * sizeof *rp_tab); fprintf(stderr, "[replaymid] %s at vblank %llu\n", on ? "on" : "off", hw_frames); } }
    if (rp_on <= 0 || v->qn || n < 16 || (v->cmd_left && (!rp_mid || (v->un && v->cmd < 0x60) || !(v->cmd >= 0x60 || v->cmd == 0x50 || v->cmd == 0x51)))) { rp_nobase++;
        if (DBGENV("CON_RPMIDLOG")) { static int k; if (k++ < 60) fprintf(stderr, "[rpmid] piece %u words: cmd %02x left %d un %d qn %d num %d code %08x; first words %08x %08x\n", (unsigned)n, v->cmd, v->cmd_left, v->un, v->qn, v->num, v->code, d[0], n > 1 ? d[1] : 0); }
        return 0; }
    const int cy = rp_carry(v);                                              /* the program before the piece: it waits for data in this one, */
    if (cy && !rp_pid) { rp_nobase++; return 0; }
    if (v->pend && !cy) vif_vu1_wait(v);                                    /* or it can run */
    RpVif in; rp_get(v, &in); uint32_t dh = dep_h(d, n, &in), dep; DepT *dt = dep_at(dh); dep = dt->tag == dh ? dt->dep : 3; rp_in0 = in; uint64_t key = rp_keyd(d, n, &in, dep);
    key = rp_key_un(key, v); *rkey = key; fc_on = 0;
    RpE *e = rp_slot(key); extern uint32_t ee_gen; if (pld_on) for (uint32_t o = 0; o < sizeof(RpE); o += 32) __builtin_prefetch((const uint8_t *)e + o);
    int ok = rp_valid(c, e, key, d, n);
    if (!ok && fl_on && in.base == FL_B && in.ofst == FL_O && in.tops == FL_B + (in.dbf ? FL_O : 0)) {   /* one for the other buffer? */
        RpVif x = in; x.dbf ^= 1; x.tops = FL_B + (x.dbf ? FL_O : 0); if (x.pend) x.top = 2 * FL_B + FL_O - x.top; uint64_t k2 = rp_key_un(rp_keyd(d, n, &x, dep), v); RpE *s = rp_slot(k2); extern unsigned long long hw_frames; FlMap fm;
        if (s != e && rp_valid(c, s, k2, d, n)) { if (!s->flp) fl_not++; else {
            uint64_t t0 = k_now_ns(); size_t need = rp_flip_size(s, &fm); s->last = (uint32_t)hw_frames;
            if (fl_chk) { static uint8_t *fb; static size_t fz; if (need > fz) fb = realloc(fb, fz = need + 65536); if (fb) { rp_flip(s, &fc_e, fb, &fm); fc_on = 1; } }
            else { e->key = 0; e->n = 0; uint8_t *p = rp_room(need, e); if (p && s->key == k2) { rp_flip(s, e, p, &fm); e->key = key; e->size = (uint32_t)need; ok = 1; fl_n++; } }
            fl_ns += k_now_ns() - t0; } } }
    if (ok && dt->lost && dt->tag == dh) dt->lost = 0;
    if (!ok && !rp_chk && dt->tag == dh && dt->lost >= RP_LOST && (++dt->lost & 15)) { vn_n++; return 0; }
    if (!ok && !rp_chk) { uint64_t vk = (uint64_t)dh << 32 | (uint32_t)(uintptr_t)d; uint32_t i = vn_i(vk); if (vn_t[i].key == vk && rp_stamp(c, d, n) < vn_t[i].gen && (++vn_t[i].k & 63)) { vn_n++; return 0; } }
    if (ok) { extern unsigned long long hw_frames; e->last = (uint32_t)hw_frames; }
    { static int wy = -1; if (wy < 0) wy = getenv("CON_RPWHY") != NULL; if (wy && !ok) rp_why_note(c, d, n, &in, key, e); }
    if (!ok || rp_chk) { *rec_slot = e; rp_unn = v->cmd_left ? (uint32_t)v->un : 0; if (rp_unn) memcpy(rp_unb, v->ubuf, 4 * rp_unn); return 0; }
    if (rv_n) { const uint32_t *rd = e->lm + e->lmn; uint32_t o = 0; for (uint32_t k = 0; k < e->rdn; k++, rd += 2) o |= rv_u[rd[0]] & rd[1]; if (o) rv_flush(2); }
    uint32_t i = 0; int nmesh = 0, ndir = 0; const uint32_t (*lv)[5] = (const uint32_t (*)[5])e->lv;
    static int stop_on = -1; if (stop_on < 0) stop_on = getenv("CON_NORRSTOP") == NULL;
    int nrr = 0; static RpVif rr_in; static uint32_t rr_ub[1040]; static int rr_un; static const uint32_t *rr_usrc;   /* the VIF at the piece's start, for a second rerun */
    if (pld_on) { __builtin_prefetch(e->b); __builtin_prefetch(e->wo); __builtin_prefetch(e->wo + 16); __builtin_prefetch(e->wv); __builtin_prefetch(e->wv + 8); __builtin_prefetch(e->wv + 16); __builtin_prefetch(e->wv + 24); }
    const PBat *pb = e->b; static int pchk = -1; if (pchk < 0) pchk = getenv("CON_PIECECHECK") != NULL;
    if (pb && fin_sc[0].left > 0) pb = NULL;
    { int s4 = con_ab4(); if (s4 == 0) pb = NULL; }
  again:
    for (; i < e->nm; i++) {
        if (pb) {
            extern int gm_piece(VU *v, const PBat *b, uint32_t i);
            if (__builtin_expect(pchk, 0)) { rp_piece_check(e, i, &lv); }
            int k = gm_piece(&vu1, pb, i);
            if (k < 0) pb = NULL;
            else if ((uint32_t)k > i) {
                for (uint32_t j = i; j < (uint32_t)k; j++) if (e->m[j].pc == ~0u) ndir++; else nmesh++;
                for (uint32_t j = (uint32_t)k; j-- > i; ) if (e->m[j].pc != ~0u) { vu1.top = e->m[j].top; vu1.itop = e->m[j].itop; break; }
                i = (uint32_t)k; if (i >= e->nm) break; } }
        if (e->m[i].pc == ~0u) { *ph_ptr() = 20u << 24; gsw_gif(0, (const uint32_t *)e->m[i].e, e->m[i].top); *ph_ptr() = 18u << 24; ndir++; continue; }
        for (uint32_t k = 0; k < e->lvn[i]; k++, lv++) { uint32_t a = (*lv)[0] & 0x3ff, ln = (*lv)[0] >> 12; uint32_t *dq = (uint32_t *)(hw_vu1_data + a * 16);
            for (int l = 0; l < 4; l++) if (ln >> l & 1) dq[l] = (*lv)[1 + l]; }
        vu1.top = e->m[i].top; vu1.itop = e->m[i].itop; if (!hle_gpumesh_ex(&vu1, e->m[i].pc, e->m[i].e)) break; nmesh++; }
    if (i < e->nm) {                                                        /* refused this frame: run it, skipping what was done */
        if (rp_rrk < 0) rp_rrk = getenv("CON_NORRKNOWN") == NULL;
        { int s4 = con_ab4old(); if (s4 >= 0) rp_rrk = s4 != 1; }
        { static int tg = -1; if (tg < 0) tg = getenv("CON_RR_TOGGLE") != NULL;   /* A/B every other 20 s */
          if (tg) { extern unsigned long long hw_frames; int on = (hw_frames / 1200) % 2 == 0; if (on != rp_rrk) { rp_rrk = on; fprintf(stderr, "[c9] %s at vblank %llu\n", on ? "on" : "off", hw_frames); } } }
        if (!nrr) { rr_in = in; rr_un = v->un; rr_usrc = v->usrc; if (v->un > 0) memcpy(rr_ub, v->ubuf, 4 * (size_t)v->un); }
        else { v->un = rr_un; v->usrc = rr_usrc; if (rr_un > 0) memcpy(v->ubuf, rr_ub, 4 * (size_t)rr_un); v->qn = 0; }
        rp_set(v, &rr_in); if (cy && i) v->pend = 0;                         /* (carried in: entry 0, whose MSCAL is not in this piece) */
        nrr++;
        rv_flush(5); rp_rr_e = rp_rrk ? e : NULL; rp_rr_j = (uint32_t)cy; rp_abort = 0; if (cy && !i && rp_rrk) gm_known_next = e->m[0].e, gm_known_pc = e->m[0].pc;
        rp_rr_stop = rp_rrk && stop_on && def_on <= 0 ? (int)i : -1;     /* (CON_NORRSTOP=1: run the piece to its end) */
        rp_fail++; rp_skip = cy && i ? nmesh - 1 : nmesh; rp_dskip = ndir; vif_seg_static = 1; rp_rerun = 1; gif_dma_buf(c, 1, d, n, 0); rp_rerun = 0; rp_skip = 0; rp_dskip = 0;
        rp_rr_e = NULL; gm_known_next = NULL; rp_rr_stop = -1;
        if (!rp_abort) { rp_pid = e->uid; if (fin) gif_dma_buf(c, 1, d, 0, 1); return 1; }
        rp_abort = 0; rp_stops++;                                        /* stopped at entry rp_abort_j's program: i .. rp_abort_j - 1 were run */
        for (uint32_t k = i; k < rp_abort_j; k++) { if (e->m[k].pc == ~0u) ndir++; else { nmesh++; if (k > i) lv += e->lvn[k]; } }
        v->qn = 0; i = rp_abort_j; goto again; }
    *ph_ptr() = 19u << 24;
    static int rp_bsl = -1; static uint32_t rp_lmask[16][4] __attribute__((aligned(16)));   /* CON_RPLANES=0: the lane loop, 1: NEON select, 2 (default): a copy per mask */
    if (rp_bsl < 0) { rp_bsl = getenv("CON_RPLANES") ? atoi(getenv("CON_RPLANES")) : 2; for (int m = 0; m < 16; m++) for (int l = 0; l < 4; l++) rp_lmask[m][l] = m >> l & 1 ? ~0u : 0; }
    { static int tg = -1, tgm; if (tg < 0) { tg = getenv("CON_RPBSL_TOGGLE") != NULL; tgm = tg ? atoi(getenv("CON_RPBSL_TOGGLE")) : 0; if (tgm < 3) tgm = 3; }   /* A/B every other 20 s ([c9] lines for tools/bench/eesamp_ab.py) */
      if (tg) { extern unsigned long long hw_frames; int on = (hw_frames / 1200) % 2 == 0; if (on != (rp_bsl == tgm)) { rp_bsl = on ? tgm : 2; fprintf(stderr, "[c9] %s at vblank %llu\n", on ? "on" : "off", hw_frames); } }
      extern int con_ab4old(void); int s4 = con_ab4old(); if (s4 >= 0) rp_bsl = s4 == 1 ? 0 : s4 == 0 ? 3 : 2; }
    /* (22 Dec) the recorded data is read once per replay, ~1.2 MB a frame, from records that do not fit the Vita's L2: fetch ~256 B
       ahead. OFF by default: in Vita3K it made the DMA thread 27% slower (7.0 -> 8.9 ms/frame, same-run toggle), unknown on the
       Vita. CON_RPPLD=1: on; CON_RPPLD_TOGGLE=1: on / off every 20 s ([c9] lines) */
    static int rp_pld = -1, pld_t; if (rp_pld < 0) { const char *x = getenv("CON_RPPLD"); rp_pld = x && x[0] == '1'; pld_t = getenv("CON_RPPLD_TOGGLE") != NULL; }
    if (pld_t) { extern unsigned long long hw_frames; int on = (hw_frames / 1200) % 2 == 0; if (on != rp_pld) { rp_pld = on; fprintf(stderr, "[c9] %s at vblank %llu\n", on ? "on" : "off", hw_frames); } }
    /* (22 Dec) the word list (default; CON_RPWL=0: by runs; CON_AB4 states 1-2): no runs, no lane switch, one store per written word; CON_WLCHECK=1:
       also write it into a copy and compare with the runs' result */
    static int rp_wl = -1, wl_chk; if (rp_wl < 0) { const char *x = getenv("CON_RPWL"); rp_wl = !x || x[0] != '0'; wl_chk = getenv("CON_WLCHECK") != NULL; }
    static int wpld_on = -1; if (wpld_on < 0) { const char *x = getenv("CON_WLPLD"); wpld_on = !x || x[0] != '0'; }   /* prefetch: on the Vita (22 Dec) DMA thread 39.0 -> 35.8 ms/frame; CON_WLPLD=0: off */
    int wl = rp_wl, wpld = wpld_on;
    if (rv_on < 0) { static const char *const no[] = {"CON_NORVLAZY", "CON_WLCHECK", "CON_RGCHECK", "CON_UNPCHK", "CON_DEFER", "CON_AB4", "CON_AB4OLD", "CON_HLECHECK", "CON_HLELIVE", "CON_VUREC", "CON_NOHLE", "CON_GPUMESH", "CON_GPUMESH_TOGGLE",
                                                       "CON_VUCHECK", "CON_VUINTERP", "CON_VNCHECK", "CON_PIECECHECK"};
        rv_on = 1; for (unsigned k = 0; k < sizeof no / sizeof *no; k++) if (getenv(no[k])) rv_on = 0;
        rv_tg = getenv("CON_RVLAZY_TOGGLE") != NULL;
        rv_poi = getenv("CON_RVPOISON") != NULL; if (getenv("CON_RVCHECK") && (rv_t = malloc(0x4000)) && (rv_k = malloc(4 * 65536))) rv_chk = 1; }
    if (rv_tg) { extern unsigned long long hw_frames; int on = (hw_frames / 2400) % 2 == 0; if (on != rv_on) { rv_flush(4); rv_on = on; fprintf(stderr, "[rvlazy] %s at vblank %llu\n", on ? "on" : "off", hw_frames); } }
    if (wl && !wl_chk && rv_on > 0 && e->lmn) {             /* written later, if at all */
        if (rv_n == RV_N) {                                  /* those with nothing left leave the list */
            uint32_t T[128]; memcpy(T, rv_u, sizeof T); uint32_t keep = 0;
            for (int k = RV_N; k-- > 0; ) { const RvP *p = &rv_p[k]; uint32_t any = 0; for (uint32_t w = 0; w < p->wn; w++) { uint32_t x = T[p->w0 + w] & p->lm[w]; any |= x; T[p->w0 + w] &= ~x; } if (any) keep |= 1u << k; }
            int m = 0; for (int k = 0; k < RV_N; k++) if (keep >> k & 1) rv_p[m++] = rv_p[k]; rv_n = m; if (m > RV_N * 3 / 4) rv_flush(7); }
        if (rv_chk) { if (!rv_n) { memcpy(rv_t, hw_vu1_data, 0x4000); rv_kn = 0; memset(rv_u, 0, sizeof rv_u); } else rv_sync(0); }
        else if (!rv_n) memset(rv_u, 0, sizeof rv_u);
        RvP *p = &rv_p[rv_n]; *p = (RvP){e->lm, e->wv, e->fl, e->qd, e->wo, (const uint16_t *)(e->lm + e->lmn + 2 * e->rdn), e->lm0, e->lmn, e->wn, e->nf}; rv_n++;
        uint32_t *u = rv_u + e->lm0; for (uint32_t w = 0; w < e->lmn; w++) u[w] |= e->lm[w];
        rv_add_n++; rv_wd += e->wn;
        if (rv_chk) { rv_put((uint32_t *)rv_t, p); rv_sync(1); }
        if (rv_poi) for (uint32_t w = 0; w < 4096; w++) if ((w >> 5) - e->lm0 < e->lmn && e->lm[(w >> 5) - e->lm0] >> (w & 31) & 1) ((uint32_t *)hw_vu1_data)[w] = 0x7fbadbadu;
        goto written; }
    rv_flush(4);
    if (wl && !wl_chk) {
        for (uint32_t r = 0; r < e->nf; r++) memcpy(hw_vu1_data + (e->fl[r] & 0xffff) * 16, e->qd + e->fl[e->nf + r], (e->fl[r] >> 16) * 16);
        rp_words((uint32_t *)hw_vu1_data, e->wo, e->wv, e->wn, wpld);
        goto written; }
    static uint8_t wl_t[0x4000] __attribute__((aligned(16)));
    if (wl_chk) { memcpy(wl_t, hw_vu1_data, 0x4000);
        for (uint32_t r = 0; r < e->nf; r++) memcpy(wl_t + (e->fl[r] & 0xffff) * 16, e->qd + e->fl[e->nf + r], (e->fl[r] >> 16) * 16);
        rp_words((uint32_t *)wl_t, e->wo, e->wv, e->wn, wpld); }
    static int rg_chk = -1; static uint8_t rg_t[0x4000] __attribute__((aligned(16))); if (rg_chk < 0) rg_chk = getenv("CON_RGCHECK") != NULL;   /* the ranges against the runs */
    if (rg_chk) memcpy(rg_t, hw_vu1_data, 0x4000);
#ifdef __ARM_NEON
    if (rp_bsl >= 3 || rg_chk) {                                            /* by ranges of quadwords, each with its lanes: no run per lane mask (~2.5 quadwords) */
        uint8_t *base = rg_chk ? rg_t : hw_vu1_data;
        for (uint32_t r = 0; r < e->ng; r++) { uint32_t a = e->rg[r] & 0xffff, len = e->rg[r] >> 16, o = e->rg[e->ng + r]; const uint32_t *sq = e->qd + o; const uint8_t *mk = e->qm + o / 4;
            if (rp_pld) { __builtin_prefetch(sq + 64); __builtin_prefetch(sq + 72); }
            uint32_t *dq = (uint32_t *)(base + a * 16);
            if (rp_bsl == 4) for (uint32_t q = 0; q < len; q++, dq += 4, sq += 4) { uint32_t m = mk[q];   /* (4: the same in ARM registers) */
                if (m & 1) dq[0] = sq[0]; if (m & 2) dq[1] = sq[1]; if (m & 4) dq[2] = sq[2]; if (m & 8) dq[3] = sq[3]; }
            else for (uint32_t q = 0; q < len; q++, dq += 4, sq += 4) vst1q_u32(dq, vbslq_u32(vld1q_u32(rp_lmask[mk[q]]), vld1q_u32(sq), vld1q_u32(dq))); }
    }
    if (rp_bsl < 3 || rg_chk)
#endif
    for (uint32_t r = 0; r < e->nq; r++) { uint32_t a = e->qa[r] & 0xffff, len = (e->qa[r] >> 16) & 0xfff, ln = e->qa[r] >> 28; const uint32_t *sq = e->qd + e->qa[r + e->nq];
        if (rp_pld) { __builtin_prefetch(sq + 64); __builtin_prefetch(sq + 72); if (!(r & 7)) __builtin_prefetch(e->qa + r + 16), __builtin_prefetch(e->qa + e->nq + r + 16); }
        if (ln == 15) memcpy(hw_vu1_data + a * 16, sq, len * 16);
#ifdef __ARM_NEON
        else if (rp_bsl == 2) rp_lanes(hw_vu1_data + a * 16, sq, len, ln);
        else if (rp_bsl == 1) { uint32x4_t M = vld1q_u32(rp_lmask[ln]); uint32_t *dq = (uint32_t *)(hw_vu1_data + a * 16);   /* 92% of these quadwords are partial, 94% of runs one long (Vita3K, 21 Dec) */
            for (uint32_t q = 0; q < len; q++, dq += 4, sq += 4) vst1q_u32(dq, vbslq_u32(M, vld1q_u32(sq), vld1q_u32(dq))); }
#endif
        else for (uint32_t q = 0; q < len; q++) { uint32_t *dq = (uint32_t *)(hw_vu1_data + (a + q) * 16); for (int l = 0; l < 4; l++) if (ln >> l & 1) dq[l] = sq[q * 4 + l]; } }
    if (rg_chk) { static unsigned long ok, bad; memcmp(rg_t, hw_vu1_data, 0x4000) ? bad++ : ok++; if (((ok + bad) & 16383) == 0) fprintf(stderr, "[rgcheck] %lu same, %lu differ\n", ok, bad); }
    if (wl_chk) { static unsigned long ok, bad, words; words += e->wn; memcmp(wl_t, hw_vu1_data, 0x4000) ? bad++ : ok++;
        if (((ok + bad) & 16383) == 0) fprintf(stderr, "[wlcheck] %lu same, %lu differ; %lu words listed\n", ok, bad, words); }
  written:
    { RpVif o; rp_outs(&o, e, &in); rp_set(v, &o); } rp_pid = e->uid; rp_hit++;
    if (e->un) memcpy(v->ubuf, e->ub, 4 * (size_t)e->un); v->un = (int)e->un; v->usrc = NULL;
    if (fin) gif_dma_buf(c, 1, d, 0, 1);
    return 1;
}
/* CON_AB4=1 (Vita A/B in one run, 22 Dec 3rd version): state (vblank / 1200) % 4, printed as "[ab4] state N" (tools/bench/ab4tab.py):
   1 = the default; 0 = as in the 22d build's best state: replayed pieces a record per mesh (CON_NOPIECE=1), two capture walks
   (CON_TWOWALKS=1), no watched pages (CON_NOWATCH=1), translated VU programs (CON_NOVN=1); 2 = 1 with whole ring laps
   (CON_NOSHORTLAP=1); 3 = 1 without the fetching ahead (CON_NOPLD=1). (2nd version, builds 22c-22d: 1 = word lists, 2 = word lists + prefetch, 0 and 3 = by runs.)
   CON_AB4OLD=1: the first version (21-22 Dec night): 2 default, 0 = replay writes by ranges with NEON (vbsl), 3 = the mesh's screen
   box on the DMA thread, 1 = all old as far as a switch reaches (exact box, reruns hash and run to the end, the lane loop, the EE
   waits for the DMA thread at its VU1 stores, 200 us per synchronous IOP call, meshes past the guard band on the CPU, kept texture
   edges always compared, one hold per page and piece). Vita 22 Dec 04:20: state 2 18.9 fps, 1 14.7, 0 18.3, 3 17.2 */
static int ab4_state(int *on, int *last, unsigned long long *f0, const char *env, const char *tag) {
    extern unsigned long long hw_frames; if (*on < 0) *on = getenv(env) != NULL; if (!*on) return -1;
    unsigned long long f = hw_frames; if (f == *f0) return *last; *f0 = f;      /* (once per vblank: a 64-bit divide is a library call here) */
    int s = (int)((f / 1200) % 4); if (s != *last) { *last = s; fprintf(stderr, "[%s] state %d at vblank %llu\n", tag, s, f); } return s; }
int con_ab4(void) { static int on = -1, last = -1; static unsigned long long f0 = ~0ull; return ab4_state(&on, &last, &f0, "CON_AB4", "ab4"); }
int con_ab4old(void) { static int on = -1, last = -1; static unsigned long long f0 = ~0ull; return ab4_state(&on, &last, &f0, "CON_AB4OLD", "ab4old"); }
static inline __attribute__((always_inline)) void rp_lanes_k(uint8_t *d, const uint32_t *sq, uint32_t len, const uint32_t ln) {
    for (uint32_t q = 0; q < len; q++, d += 16, sq += 4) { uint32_t *dq = (uint32_t *)d;
        if (ln & 1) dq[0] = sq[0]; if (ln & 2) dq[1] = sq[1]; if (ln & 4) dq[2] = sq[2]; if (ln & 8) dq[3] = sq[3]; } }
#define RP_W4(x) { uint32_t o0 = wo[x], o1 = wo[x + 1], o2 = wo[x + 2], o3 = wo[x + 3], v0 = wv[x], v1 = wv[x + 1], v2 = wv[x + 2], v3 = wv[x + 3]; \
    d[o0] = v0; d[o1] = v1; d[o2] = v2; d[o3] = v3; }                  /* (groups of 4: 8 values fit the registers) */
static void rp_words(uint32_t *d, const uint16_t *wo, const uint32_t *wv, uint32_t k, int pld) {   /* a record's word list: d[offset] = value */
    if (pld) for (; k >= 8; k -= 8, wo += 8, wv += 8) { __builtin_prefetch(wv + 64); __builtin_prefetch(wo + 128); RP_W4(0) RP_W4(4) }
    for (; k >= 8; k -= 8, wo += 8, wv += 8) { RP_W4(0) RP_W4(4) }
    for (; k; k--) d[*wo++] = *wv++;
}
static void rp_lanes(uint8_t *d, const uint32_t *sq, uint32_t len, uint32_t ln) {   /* the lane tests folded: one straight copy per mask */
    switch (ln) { case 1: rp_lanes_k(d, sq, len, 1); break; case 2: rp_lanes_k(d, sq, len, 2); break; case 3: rp_lanes_k(d, sq, len, 3); break;
        case 4: rp_lanes_k(d, sq, len, 4); break; case 5: rp_lanes_k(d, sq, len, 5); break; case 6: rp_lanes_k(d, sq, len, 6); break;
        case 7: rp_lanes_k(d, sq, len, 7); break; case 8: rp_lanes_k(d, sq, len, 8); break; case 9: rp_lanes_k(d, sq, len, 9); break;
        case 10: rp_lanes_k(d, sq, len, 10); break; case 11: rp_lanes_k(d, sq, len, 11); break; case 12: rp_lanes_k(d, sq, len, 12); break;
        case 13: rp_lanes_k(d, sq, len, 13); break; case 14: rp_lanes_k(d, sq, len, 14); break; default: rp_lanes_k(d, sq, len, 15); } }
/* in a rerun (a replayed piece with a mesh refused this frame): the record's mesh for this program start. The piece's
   data passed the replay's checks, so each program builds the mesh it built when recorded (CON_NORRKNOWN=1: hash them) */
static int rp_rr_next(uint32_t pc) {
    const RpE *e = rp_rr_e; while (rp_rr_j < e->nm && e->m[rp_rr_j].pc == ~0u) rp_rr_j++;
    if (rp_rr_j >= e->nm || e->m[rp_rr_j].pc != pc) { rp_rr_e = NULL; gm_known_next = NULL; return 0; }   /* out of step: run to the end */
    if (rp_rr_stop >= 0 && rp_rr_j > (uint32_t)rp_rr_stop) {             /* the refused mesh has run: the replay takes over, unless this one is refused too */
        extern int hle_gpumesh_dry(VU *, uint32_t, void *); int ok = hle_gpumesh_dry(&vu1, pc, e->m[rp_rr_j].e);   /* (vu1.top/itop: this program's) */
        rp_dry[ok]++;
        if (ok) { rp_abort = 1; rp_abort_j = rp_rr_j; gm_known_next = NULL; return 1; } }
    gm_known_next = e->m[rp_rr_j].e; gm_known_pc = pc; rp_rr_j++; return 0;
}
static int rp_cmp(const uint8_t *m, const uint32_t *d, uint32_t len, uint32_t ln) {
    const uint32_t *a = (const uint32_t *)m;
    for (uint32_t i = 0; i < len * 4; i++) if ((ln >> (i & 3) & 1) && a[i] != d[i]) return 1;
    return 0;
}
int rp_ctx_now(void) { return rp_rec ? 1 : rp_rerun ? 2 : vif_seg_static ? 3 : 0; }
static void rp_begin(void) { const VifState *v = &vifs[1]; rp_dep = rp_sets = 0; rp_flp = v->base == FL_B && v->ofst == FL_O && v->tops == FL_B + (v->dbf ? FL_O : 0); memset(rp_rd, 0, sizeof rp_rd); rp_rec = 1; rp_bad = 0; rp_cpu = 0; rp_nm = 0; rp_nl = 0; memset(rp_wr, 0, sizeof rp_wr); memset(rp_ln, 0, sizeof rp_ln); }
/* The recorded piece as a batch (gpu.h PBat), built in static memory; its size in the arena, 0: it stays a record per mesh. Not batched: a mesh
   whose live inputs the piece itself unpacks (its matrices change between meshes), both kinds of lighting in one piece, packets with a
   FINISH or cut short, or many packets. The packets are copied: the game may write over the piece once the DMA thread has let go of it. */
static unsigned long pbw[6];                  /* batched, own inputs, mixed, packets, form, matrices */
static PEnt pb_ent[RP_MAXM]; static uint8_t pb_mi[RP_MAXM * MESH_MAXB]; static uint16_t pb_ma[256]; static float pb_box[256][4]; static uint32_t pb_nmi, pb_dq; static PBat pb_b;
static int fin_plain(const uint32_t *q, uint32_t nq) {   /* whole packets, no FINISH written */
    while (nq) { uint32_t nl = q[0] & 0x7fff, fl = q[1] >> 26 & 3, nr = q[1] >> 28; if (!nr) nr = 16; uint64_t rg = q[2] | (uint64_t)q[3] << 32;
        uint32_t k = fl == 0 ? nl * nr : fl == 1 ? (nl * nr + 1) / 2 : nl; q += 4; nq--; if (k > nq) return 0;
        if (fl == 0) for (uint32_t i = 0; i < k; i++) if ((rg >> 4 * (i % nr) & 15) == 0xe && (q[4 * i + 2] & 0xff) == 0x61) return 0;
        q += 4 * k; nq -= k; }
    return 1;
}
static size_t rp_batch(void) {
    PBat *b = &pb_b; memset(b, 0, sizeof *b); pb_nmi = pb_dq = 0; int kinds = 0; static float lo[256][3], hi[256][3];
    if (rp_nl) { pbw[1]++;
        static int lg = -1, k; if (lg < 0) lg = getenv("CON_LVLOG") != NULL;
        if (lg && k++ < 400 && k % 5 == 0) { int x = 0; fprintf(stderr, "[lv] %d entries:", rp_nm); for (int i = 0; i < rp_nm; i++) { fprintf(stderr, " | %x", rp_m[i].pc & 0xffff); for (int j = 0; j < rp_lvn[i]; j++, x++) fprintf(stderr, " %x/%x", rp_lv[x][0] & 0x3ff, rp_lv[x][0] >> 12); } fprintf(stderr, "\n"); }
        return 0; }
    for (int i = 0; i < rp_nm; i++) { const RpM *m = &rp_m[i]; PEnt *x = &pb_ent[i];
        if (m->pc == ~0u) { if (!fin_plain(m->e, m->top) || (pb_dq += m->top) > 1024) { pbw[3]++; return 0; } x->p = m->e; x->a = m->top << 2; continue; }
        const MeshE *e = m->e; if (!e->ok || !e->nb) { pbw[4]++; return 0; }
        int pl = m->pc >= 0x230; uint32_t kind = m->pc == 0x210 ? 1 : m->pc != 0x230 ? 2 : 3; kinds |= pl ? 2 : 1; x->p = e; x->a = kind | pb_nmi << 2; b->nm++; if (kind == 2) b->two = 1;
        for (int g = 0; g < e->nb; g++) { uint32_t a = pl ? 0 : e->ma[g] & 0x3ff, j = 0; while (j < b->nmat && pb_ma[j] != a) j++;
            if (j == b->nmat) { if (j == 64) { pbw[5]++; return 0; } pb_ma[j] = (uint16_t)a; b->nmat++; for (int k = 0; k < 3; k++) lo[j][k] = 1e30f, hi[j][k] = -1e30f; }
            pb_mi[pb_nmi++] = (uint8_t)j;
            if (e->ni) for (int k = 0; k < 3; k++) { float p = e->c[g][k] - e->e[g][k], q = e->c[g][k] + e->e[g][k]; if (p < lo[j][k]) lo[j][k] = p; if (q > hi[j][k]) hi[j][k] = q; } } }
    if (!b->nm || kinds == 3) { pbw[2]++; return 0; }
    { uint64_t h = 1469598103934665603ull ^ b->nmat; for (int i = 0; i < rp_nm; i++) { const PEnt *x = &pb_ent[i]; const MeshE *e = x->p; h = (h ^ (x->a & 3)) * 1099511628211ull; if (x->a & 3) { h = (h ^ e->k1) * 1099511628211ull; h = (h ^ e->k2 ^ h >> 29) * 1099511628211ull; } }
      for (uint32_t i = 0; i < pb_nmi; i++) h = (h ^ pb_mi[i]) * 1099511628211ull; b->ck = (h ^ h >> 31) | 1; }
    b->pl = kinds == 2; b->n = (uint32_t)rp_nm;
    for (uint32_t j = 0; j < b->nmat; j++) { float *c = pb_box[2 * j], *x = pb_box[2 * j + 1]; c[3] = 1; x[3] = 0;   /* a hair larger, for the rounding */
        for (int k = 0; k < 3; k++) { if (lo[j][k] > hi[j][k]) { c[k] = x[k] = 0; continue; } c[k] = (lo[j][k] + hi[j][k]) * 0.5f; x[k] = (hi[j][k] - lo[j][k]) * 0.5f; x[k] += (fabsf(c[k]) + x[k]) * 1e-6f; } }
    pbw[0]++;
    return sizeof(PBat) + 32 * (size_t)b->nmat + sizeof(PEnt) * (size_t)rp_nm + 2 * (size_t)b->nmat + pb_nmi + 16 * (size_t)pb_dq + 64;
}
static size_t pb_len;
static PBat *rp_batch_put(uint8_t *p) {
    PBat *b = (PBat *)(((uintptr_t)p + 15) & ~(uintptr_t)15); *b = pb_b; p = (uint8_t *)(((uintptr_t)(b + 1) + 15) & ~(uintptr_t)15);
    b->box = (float (*)[4])p; memcpy(p, pb_box, 32 * (size_t)b->nmat); p += 32 * (size_t)b->nmat;
    PEnt *x = (PEnt *)p; memcpy(x, pb_ent, sizeof(PEnt) * b->n); b->ent = x; p += (sizeof(PEnt) * b->n + 15) & ~(size_t)15;
    for (uint32_t i = 0; i < b->n; i++) if (!(x[i].a & 3)) { memcpy(p, x[i].p, 16 * (size_t)(x[i].a >> 2)); x[i].p = p; p += 16 * (size_t)(x[i].a >> 2); }
    b->ma = (const uint16_t *)p; memcpy(p, pb_ma, 2 * (size_t)b->nmat); p += 2 * (size_t)b->nmat; b->mi = p; memcpy(p, pb_mi, pb_nmi); pb_len = (size_t)(p + pb_nmi - (uint8_t *)b);
    return b;
}
static void rp_end(R5900 *c, const uint32_t *d, size_t n, RpE *e, uint64_t key) {
    VifState *v = &vifs[1];
    if (!v->qn && !rp_bad && !rp_carry(v)) vif_vu1_wait(v);                  /* the piece's last program, so its mesh is known */
    rp_rec = 0;
    if (rp_bad == 2) rp_live++;
    static int rcpu = -1; if (rcpu < 0) { const char *s = getenv("CON_REPLAYCPU"); rcpu = !s || s[0] != '0'; }
    if (!rp_bad && rp_cpu && (!rcpu || !rp_mid)) { rp_why[3]++; rp_badn++; return; }    /* else a mesh drawn on the CPU now is offered to the GPU path again at each replay */
    int cut = v->qn || (v->cmd_left && !(rp_mid > 0 && (v->cmd >= 0x60 || v->cmd == 0x50 || v->cmd == 0x51)));   /* ends inside a command: its state so far is kept */
    uint32_t un = v->cmd_left && v->cmd >= 0x60 ? (uint32_t)v->un : 0;
    if (!rp_bad && cut) rp_why[6]++; else if (!rp_bad && !rp_nm) rp_why[7]++;
    if (rp_bad || cut || !rp_nm) { rp_badn++; if (rp_bad && !rp_chk) { extern uint32_t ee_gen; uint64_t vk = (uint64_t)dep_h(d, n, &rp_in0) << 32 | (uint32_t)(uintptr_t)d; uint32_t i = vn_i(vk); vn_t[i].key = vk; vn_t[i].gen = ee_gen; vn_t[i].k = 0; } return; }
    /* runs of unpacked quadwords: start | length << 16, then their offsets into the data */
    uint32_t runs[1024], offs[1024], nr = 0, nq = 0;
    for (uint32_t a = 0; a < 1024; ) { if (!(rp_wr[a >> 5] >> (a & 31) & 1)) { a++; continue; }
        uint32_t b = a; do b++; while (b < 1024 && (rp_wr[b >> 5] >> (b & 31) & 1) && rp_ln[b] == rp_ln[a] && b != FL_B && b != FL_B + FL_O && b != FL_E);   /* (no run across the buffers' ends: rp_flip) */
        runs[nr] = a | (b - a) << 16 | (uint32_t)rp_ln[a] << 28; offs[nr] = nq * 4; nr++; nq += b - a; a = b; }
    if (rp_chk && rp_mem && e->key == key && e->src == d && e->n == n && e->resets == gm_resets) {          /* compare with the record */
        RpVif o, o1; rp_get(v, &o); rp_outs(&o1, e, &rp_in0); o.pid = o1.pid = 0; rp_pid = e->uid; int bad = (memcmp(&o, &o1, sizeof o) != 0) | (e->nm != (uint32_t)rp_nm) << 1 | (e->nq != nr) << 2; int bm = -1, bq = -1;
        for (uint32_t i = 0; !(bad & 2) && i < e->nm; i++) if (e->m[i].e != rp_m[i].e || e->m[i].top != rp_m[i].top || e->m[i].itop != rp_m[i].itop || e->m[i].pc != rp_m[i].pc) { bad |= 8; bm = (int)i; break; }
        for (uint32_t r = 0; !(bad & 4) && r < nr; r++) if (runs[r] != e->qa[r] || rp_cmp(rp_sh + (runs[r] & 0xffff) * 16, e->qd + offs[r], (runs[r] >> 16) & 0xfff, runs[r] >> 28)) { bad |= 16; bq = (int)(runs[r] & 0xffff);
            static int nd; if (nd++ < 12) for (uint32_t q = 0; q < ((runs[r] >> 16) & 0xfff); q++) { const uint32_t *A = (const uint32_t *)(rp_sh + (bq + q) * 16), *B = e->qd + offs[r] + q * 4;
                if (rp_cmp((const uint8_t *)A, B, 1, runs[r] >> 28)) { fprintf(stderr, "[replay] qw %x now %08x %08x %08x %08x, recorded %08x %08x %08x %08x (run %x+%u)\n", bq + q, A[0], A[1], A[2], A[3], B[0], B[1], B[2], B[3], bq, (runs[r] >> 16) & 0xfff); break; } }
            break; }
        { uint32_t tl = 0; for (uint32_t i = 0; i < e->nm; i++) if (e->m[i].pc != ~0u) { if (e->lvn[i] != rp_lvn[i]) bad |= 32; tl += e->lvn[i]; }
          if (!(bad & 32) && (tl != (uint32_t)rp_nl || memcmp(e->lv, rp_lv, 20 * (size_t)rp_nl))) bad |= 32; }
        if (e->un != un || (un && memcmp(e->ub, v->ubuf, 4 * (size_t)un))) bad |= 64;
        if (bad) { rp_chkbad++; static int nb; if (nb++ < 30) fprintf(stderr, "[replay] differs (%s%s%s%s%s%s%s): piece %08x, %u words, %d meshes (was %u), mesh %d e %p/%p top %x/%x, run at %x\n",
            bad & 1 ? " vif" : "", bad & 2 ? " count" : "", bad & 4 ? " runs" : "", bad & 8 ? " mesh" : "", bad & 16 ? " data" : "", bad & 32 ? " live" : "", bad & 64 ? " partial unpack" : "",
            (uint32_t)((const uint8_t *)d - c->ram), (unsigned)n, rp_nm, e->nm, bm, bm >= 0 ? e->m[bm].e : 0, bm >= 0 ? rp_m[bm].e : 0, bm >= 0 ? e->m[bm].top : 0, bm >= 0 ? rp_m[bm].top : 0, bq); }
        else rp_chkok++;
        return; }
    { uint32_t dh = dep_h(d, n, &rp_in0); DepT *dt = dep_at(dh); if (dt->tag != dh) { DepT *t = dep_t[dh & 8191]; if (t[0].tag && t[1].tag) { t[0] = t[1]; } dt = t[0].tag ? t + 1 : t; dt->lost = 0; } dt->tag = dh; dt->dep = (uint16_t)rp_dep; dt->lost = dt->lost < 0xfff0 ? dt->lost + 1 : RP_LOST;     /* now its key is known */
      uint64_t k = rp_keyd(d, n, &rp_in0, (uint32_t)rp_dep); if (rp_in0.cmd_left && rp_unn) { k = (k ^ rp_unn) * 1099511628211ull; for (uint32_t i = 0; i < rp_unn; i++) k = (k ^ rp_unb[i]) * 1099511628211ull; }
      if (k != key) { key = k; e = rp_slot(k); } }
    if (!rp_mem && !(rp_mem = malloc(RP_ARENA))) { fprintf(stderr, "[replay] no memory: off\n"); rp_on = 0; return; }
    uint32_t ng = 0; for (uint32_t r = 0; r < nr; r++) if (!r || (runs[r] & 0xffff) != (runs[r - 1] & 0xffff) + ((runs[r - 1] >> 16) & 0xfff)) ng++;
    uint32_t nf = 0, nw = 0, fq = 0; int leg = rp_leg;                   /* the word list: full-lane runs of 2+ quadwords copied, every other written word listed */
    for (uint32_t r = 0; r < nr; r++) { uint32_t len = (runs[r] >> 16) & 0xfff, ln = runs[r] >> 28; if (ln == 15 && len >= 2) nf++, fq += len; else nw += len * (uint32_t)__builtin_popcount(ln); }
    uint32_t lmw[128] = {0}, lm0 = 127, lm1 = 0, rdp[64][2], rdn = 0;
    for (uint32_t a = 0; a < 1024; a++) if (rp_wr[a >> 5] >> (a & 31) & 1) { lmw[a >> 3] |= (uint32_t)rp_ln[a] << 4 * (a & 7); if (a >> 3 < lm0) lm0 = a >> 3; lm1 = a >> 3; }
    for (uint32_t w = 0; w < 128; w++) { uint32_t b = rp_rd[w >> 2] >> 8 * (w & 3) & 0xff, m = 0; for (int k = 0; k < 8; k++) if (b >> k & 1) m |= 15u << 4 * k; if (!m) continue; if (rdn == 64) { rp_badn++; return; } rdp[rdn][0] = w; rdp[rdn++][1] = m; }
    uint32_t lmn = lm1 >= lm0 ? lm1 - lm0 + 1 : 0;
    size_t need = (4 * lmn + 8 * rdn + 2 * lmn + 4 + sizeof(RpM) * rp_nm + (leg ? 8 * nr + 16 * nq + 8 * ng + nq : 16 * fq) + 2 * rp_nm + 20 * rp_nl + 4 * un + 4 + 15 + 8 + 3 + 8 * nf + 6 * nw) & ~(size_t)15, nb = rp_batch();
    need += (nb + 15) & ~(size_t)15;
    e->key = 0; e->n = 0; uint8_t *p = rp_room(need, e); extern uint32_t ee_gen; extern unsigned long long hw_frames; if (!p) { rp_badn++; return; }
    e->last = (uint32_t)hw_frames; e->size = (uint32_t)need; e->mseg = 0; for (int i = 0; i < rp_nm; i++) if (rp_m[i].pc != ~0u) { int g = gm_seg_of(rp_m[i].e); if (g >= 0) e->mseg |= 1u << g; }
    e->key = key; e->src = d; e->n = (uint32_t)n; e->gen = ee_gen; e->resets = gm_resets; if (!++rp_uid) rp_uid = 1; rp_pid = e->uid = rp_uid; rp_get(v, &e->out);
    e->nm = (uint32_t)rp_nm; e->m = (RpM *)p; memcpy(e->m, rp_m, sizeof(RpM) * rp_nm); p += sizeof(RpM) * rp_nm;
    e->flp = rp_flp; e->dep = rp_dep; e->sets = rp_sets; e->fq = fq; e->nq = leg ? nr : 0; e->qa = (uint32_t *)p; if (leg) { memcpy(e->qa, runs, 4 * nr); memcpy(e->qa + nr, offs, 4 * nr); p += 8 * nr; }
    e->lv = (uint32_t (*)[5])p; memcpy(p, rp_lv, 20 * (size_t)rp_nl); p += 20 * rp_nl; e->lvn = (uint16_t *)p; memcpy(p, rp_lvn, 2 * (size_t)rp_nm); p += (2 * rp_nm + 3) & ~3;
    e->qd = (uint32_t *)p; if (leg) for (uint32_t r = 0; r < nr; r++) memcpy(e->qd + offs[r], rp_sh + (runs[r] & 0xffff) * 16, ((runs[r] >> 16) & 0xfff) * 16);
    p += 16 * (leg ? nq : fq); e->un = un; e->ub = (uint32_t *)p; if (un) memcpy(e->ub, v->ubuf, 4 * (size_t)un); p += 4 * un;
    e->ng = leg ? ng : 0; e->rg = (uint32_t *)p; p += 8 * e->ng; e->qm = p; ng = 0;
    if (leg) for (uint32_t r = 0; r < nr; r++) { uint32_t a = runs[r] & 0xffff, len = (runs[r] >> 16) & 0xfff;
        if (!r || a != (runs[r - 1] & 0xffff) + ((runs[r - 1] >> 16) & 0xfff)) { e->rg[ng] = a; e->rg[e->ng + ng] = offs[r]; ng++; }
        e->rg[ng - 1] += len << 16; memset(e->qm + offs[r] / 4, (int)(runs[r] >> 28), len); }
    p = e->qm + (leg ? nq : 0); p = (uint8_t *)(((uintptr_t)p + 3) & ~(uintptr_t)3);
    e->nf = nf; e->fl = (uint32_t *)p; p += 8 * nf; e->lm = (uint32_t *)p; e->lm0 = (uint8_t)lm0; e->lmn = (uint8_t)lmn; e->rdn = (uint16_t)rdn; memcpy(p, lmw + lm0, 4 * lmn); p += 4 * lmn; memcpy(p, rdp, 8 * rdn); p += 8 * rdn; uint16_t *li = (uint16_t *)p; p += (2 * lmn + 5) & ~3u; e->wn = nw; e->wv = (uint32_t *)p; p += 4 * nw; e->wo = (uint16_t *)p; nf = nw = fq = 0;
    for (uint32_t r = 0; r < nr; r++) { uint32_t a = runs[r] & 0xffff, len = (runs[r] >> 16) & 0xfff, ln = runs[r] >> 28;
        const uint32_t *sq = (const uint32_t *)(rp_sh + a * 16);
        if (ln == 15 && len >= 2) { e->fl[nf] = a | len << 16; e->fl[e->nf + nf] = leg ? offs[r] : fq * 4; if (!leg) memcpy(e->qd + fq * 4, sq, len * 16); fq += len; nf++; continue; }
        for (uint32_t q = 0; q < len; q++) for (uint32_t l = 0; l < 4; l++) if (ln >> l & 1) { e->wo[nw] = (uint16_t)((a + q) * 4 + l); e->wv[nw] = sq[q * 4 + l]; nw++; } }
    for (uint32_t w = 0, k = 0; w <= lmn; w++) { while (k < nw && e->wo[k] < (lm0 + w) * 32) k++; li[w] = (uint16_t)k; }
    for (uint32_t r = 0; r < nf; r++) for (uint32_t a = e->fl[r] & 0xffff, z = a + (e->fl[r] >> 16); a < z; a++) li[(a >> 3) - lm0] |= 0x8000;
    pb_len = 0; e->b = nb ? rp_batch_put((uint8_t *)(e->wo + nw)) : NULL; e->bsz = (uint32_t)pb_len;
    e->npf = 0; for (int i = 0; i < rp_nm; i++) if (rp_m[i].pc != ~0u) { uint32_t k = 0; while (k < e->npf && e->pf[k].pc != rp_m[i].pc) k++; if (k == e->npf) { e->pf[k].pc = rp_m[i].pc; e->pf[k].fn = rp_m[i].fn; e->npf++; } }
    if (fc_on) { fc_on = 0; rp_flip_cmp(e, &fc_e, c); }
    rp_recd++;
}
/* for [slow] and [gap]: what the DMA thread did since the last call: pieces replayed / recorded / run again (a mesh refused) / tried in vain,
   meshes hashed, built (ms), segments of the two stores emptied (ms) */
int dj_counts(char *b, int size) {
    extern unsigned long gm_hk, gm_built, gm_moves; extern uint64_t gm_tb[3], gm_mv_ns; static unsigned long o[11]; unsigned long d[11];
    unsigned long n[11] = {rp_hit, rp_recd, rp_fail, rp_badn, rp_nobase, gm_hk, gm_built, (unsigned long)((gm_tb[0] + gm_tb[1]) / 1000), gm_moves + rp_moves, (unsigned long)((gm_mv_ns + rp_mv_ns) / 1000), fl_n};
    for (int i = 0; i < 11; i++) { d[i] = n[i] >= o[i] ? n[i] - o[i] : n[i]; o[i] = n[i]; }
    char y[200] = ""; if (rw_t) { static unsigned long q[8]; unsigned long z[8]; for (int i = 0; i < 8; i++) { z[i] = rw_c[i] >= q[i] ? rw_c[i] - q[i] : rw_c[i]; q[i] = rw_c[i]; }
        snprintf(y, sizeof y, " (why: new %lu, state %lu, slot taken %lu, dropped %lu, written %lu, else %lu)", z[0], z[1], z[2], z[3], z[4], z[5]); }
    return b ? snprintf(b, (size_t)size, "; pieces %lu, recorded %lu, mirrored %lu, run again %lu, in vain %lu + %lu%s; meshes hashed %lu, built %lu (%.1f ms), stores moved %lu (%.1f ms)", d[0], d[1], d[10], d[2], d[3], d[4], y, d[5], d[6], d[7] / 1e3, d[8], d[9] / 1e3) : 0;
}
static size_t dj_bytes;                    /* captured data queued: bounded, the intro once queued more than the heap holds */
static int dj_cap = -1;                      /* CON_DMANOCAP: the DMA thread reads game memory itself (racy) */
#define DJ_N 256
static DJob dj[DJ_N];
static uint32_t dj_w, dj_r;
static int dj_on = -1;
uint64_t dj_busy_ns, dj_span_last, dj_idle_ns;              /* CON_FRAMEPROF: DMA thread time in jobs; first-to-last job of the last frame's draw */
static volatile uint64_t dj_empty_t;            /* CON_DJLOG: when the DMA thread last ran out of jobs */
static uint64_t dj_gap_ns, dj_gap_n, dj_long_ns, dj_long_n;
static pthread_mutex_t dj_m = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t dj_c = PTHREAD_COND_INITIALIZER;
static int dj_sl;                            /* the DMA thread sleeps, or is about to look once more and sleep */
static void dj_push(void) {                  /* the job in the next slot is ready: the lock and a signal only for a sleeper (23 Dec) */
    __atomic_store_n(&dj_w, dj_w + 1, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&dj_sl, __ATOMIC_SEQ_CST)) { pthread_mutex_lock(&dj_m); pthread_cond_signal(&dj_c); pthread_mutex_unlock(&dj_m); }
}
static void *dj_main(void *arg) {
    (void)arg;
    { extern void k_cores_join(int); k_cores_join(1); }
    if (getenv("CON_DMACORE")) k_pin_core(atoi(getenv("CON_DMACORE")));   /* CON_DMACORE: 0 EE, 1 GS worker, 2 render */
    { char here; dj_stk_lo = (uintptr_t)&here - (2u << 20); dj_stk_n = (2u << 20) + 65536; }   /* the sampler's phase for this thread */
    for (;;) {
        dj_ph = 5u << 24;
        if (__atomic_load_n(&dj_r, __ATOMIC_ACQUIRE) == __atomic_load_n(&dj_w, __ATOMIC_ACQUIRE)) {   /* the lock and the clock only when it sleeps */
            pthread_mutex_lock(&dj_m); __atomic_store_n(&dj_sl, 1, __ATOMIC_SEQ_CST);
            uint64_t t0 = k_now_ns(); WAIT_IN(2, t0);
            while (__atomic_load_n(&dj_r, __ATOMIC_ACQUIRE) == __atomic_load_n(&dj_w, __ATOMIC_SEQ_CST)) pthread_cond_wait(&dj_c, &dj_m);
            __atomic_store_n(&dj_sl, 0, __ATOMIC_SEQ_CST); pthread_mutex_unlock(&dj_m);
            WAIT_OUT(2); dj_idle_ns += k_now_ns() - t0; }
        dj_ph = 0;
        DJob *j = &dj[dj_r % DJ_N]; { static int np = -1; if (np < 0) np = getenv("CON_NOPLD") != NULL; pld_on = !np && con_ab4() != 3; }
        static int fp = -1; static uint64_t run0, last_end; uint64_t tj = 0;
        if (fp < 0) fp = getenv("CON_FRAMEPROF") != NULL;
        if (fp) { tj = k_now_ns(); if (tj - last_end > 2000000) { if (run0) dj_span_last = last_end - run0; run0 = tj; } }
        if (j->kind == 3) { dj_ph = 19u << 24; for (size_t k = 0; k < j->nw; k++) { uint32_t o = (uint32_t)j->priv[2 * k]; rv_store(o & 0x3fff, o >> 16); memcpy(hw_vu1_data + (o & 0x3fff), &j->priv[2 * k + 1], o >> 16); } dj_ph = 0; }   /* the EE's VU1 stores */
        else if (j->kind == 1) gsw_vsync_now(j->priv);
        else if (j->kind == 4) gsw_frame_now(j->tadr);
        else {
            if (j->ip) ip_check(j, 0);
            if (j->buf && j->rec) {                     /* records: inline pieces and pieces by reference */
                for (size_t i = 0; i < j->nw; ) { uint32_t *h = j->buf + i; if (h[0] >> 30 == 1) { li_flush(); i += 4; PLD(j->buf + i); run_send(j->c, h); continue; }
                    size_t n = h[0] & 0x7fffffffu; int stat = h[1] && !(h[0] >> 31);   /* bit 31: a fresh piece read in place (CON_YREF) */
                    const uint32_t *d = h[1] ? (const uint32_t *)(uintptr_t)((uint64_t)h[2] | (uint64_t)h[3] << 32) : h + 4;
                    if (h[1] && ref_chk > 0) { static unsigned long nck; if (++nck % 20000 == 1) fprintf(stderr, "[ref] %lu pieces checked\n", nck); } 
                    if (h[1] && ref_chk > 0) { uint32_t x = 2166136261u; for (size_t k = 0; k < n; k++) x = (x ^ d[k]) * 16777619u;
                        if ((h[1] | 1) != (1 | (x << 1))) { static int nb; uint32_t ea = (uint32_t)((const uint8_t *)d - j->c->ram); extern uint32_t ee_gen, ee_pgw[EE_PAGES];
                            if (nb++ < 40) fprintf(stderr, "[ref] changed before drawing: %08x, %u words, ch %d, page written %u vblanks ago\n", ea, (unsigned)n, j->ch, ee_gen - ee_pgw[ea >> 12]); } }
                    i += 4 + (h[1] ? 0 : (n + 3) & ~(size_t)3); PLD(j->buf + i); if (h[1]) PLD(j->buf + i + 8);
                    { static int late = -1; static uint32_t *tb; static size_t tn; if (late < 0) late = getenv("CON_REFLATECOPY") != NULL;
                      if (late && h[1] && n) { if (n > tn) tb = realloc(tb, (tn = n) * 4); memcpy(tb, d, n * 4); d = tb; } }
                    vif_seg_static = stat;
                    if (ps_on < 0) ps_on = getenv("CON_PIECESTAT") != NULL;
                    { uint64_t t0 = ps_on > 0 ? k_now_ns() : 0;
                    RpE *rs = NULL; uint64_t rk = 0; int done = 0;
                    if (stat && j->ch == 1 && n) { dj_ph = 18u << 24; done = rp_try(j->c, d, n, i >= j->nw, &rs, &rk); dj_ph = 0; }
                    if (rs) rp_begin();
                    { static int gr = -1; if (gr < 0) gr = !getenv("CON_NOGIFREF");
                      if (gr && h[1] && j->ch == 2 && n) { extern uint32_t ee_gen; gref_on = 1; gref_stamp = rp_stamp(j->c, d, n); gref_cap = ee_gen; gref_c = j->c;
                          int k = sn_idx(d); if (k >= 0) { gref_stamp = sn[k].ver; gref_cap = ~0u; }   /* a kept copy: its version stands for its contents */
                          if (!(n & 3)) done = li_add(d, (uint32_t)(n >> 2), (uint32_t)((const uint8_t *)(k >= 0 ? sn[k].p : d) - j->c->ram), gref_stamp, gref_cap, j->c); } }
                    if (j->ch == 2 && !done) li_flush();
                    if (!done && (n || i >= j->nw)) gif_dma_buf(j->c, j->ch, d, n, i >= j->nw);
                    gref_on = 0;
                    if (rs) rp_end(j->c, d, n, rs, rk);
                    if (rp_on > 0) { extern unsigned long long hw_frames; static unsigned long long f0; if (hw_frames - f0 >= 300) { f0 = hw_frames;
                        fprintf(stderr, "[replay] (%s) %lu pieces replayed, %lu recorded, %lu ran (a mesh refused), %lu not repeatable (%lu: own matrices), %lu not at a command start; checked %lu same, %lu differ; %lu KB kept; why: mask %lu wrap %lu prog %lu cpu %lu mpg %lu direct %lu cut %lu nomesh %lu\n",
                            getenv("CON_REPLAY_TOGGLE") && (hw_frames / 1800) % 2 ? "off" : "on", rp_hit, rp_recd, rp_fail, rp_badn, rp_live, rp_nobase, rp_chkok, rp_chkbad, ({ uint32_t k_ = 0; for (int x_ = 0; x_ < (int)RP_NSEG; x_++) k_ += rp_sf[x_]; (unsigned long)(k_ >> 10); }), rp_why[0], rp_why[1], rp_why[2], rp_why[3], rp_why[4], rp_why[5], rp_why[6], rp_why[7]); memset(rp_why, 0, sizeof rp_why); fprintf(stderr, "[replay] reruns stopped after the refused mesh: %lu (next mesh refused too: %lu)\n", rp_stops, rp_dry[0]);
                        { extern unsigned long gp_sent, gp_ent, gp_split, gp_no; static uint32_t w0; static size_t d0;
                          fprintf(stderr, "[piece1] %lu records of %lu entries, %lu split at the eye plane, %lu not now; recorded: %lu in one, own inputs %lu, mixed %lu, packets %lu, form %lu, matrices %lu; GS ring %u KB, capture ring %u KB, short laps %lu + %lu; chains in one walk %lu, too long %lu\n",
                              gp_sent, gp_ent, gp_split, gp_no, pbw[0], pbw[1], pbw[2], pbw[3], pbw[4], pbw[5], (uint32_t)(gsw_w - w0 - lap_sk[0]) >> 8, (unsigned)((djr_w - d0 - lap_sk[1]) >> 8), lap_n[0], lap_n[1], ow_n, ow_ovf); ow_n = ow_ovf = 0;
                          w0 = gsw_w; d0 = djr_w; gp_sent = gp_ent = gp_split = gp_no = 0; memset(pbw, 0, sizeof pbw); lap_n[0] = lap_n[1] = lap_sk[0] = lap_sk[1] = 0; } rp_stops = rp_dry[0] = rp_dry[1] = 0;
#ifdef __vita__
                        { struct mallinfo mi = mallinfo(); static size_t top; if ((size_t)mi.arena > top) { top = (size_t)mi.arena;      /* (22 Dec) the C heap is 128 MB on the Vita */
                            fprintf(stderr, "[heap] %lu KB taken from the heap's 128 MB, %lu KB in use\n", (unsigned long)(mi.arena >> 10), (unsigned long)(mi.uordblks >> 10)); } }
#endif
                        if (fl_n || fl_ok || fl_bad || fl_not || vn_n) fprintf(stderr, "[flip] %lu records mirrored (%.2f ms), %lu tied to their buffer; not tried again %lu; checked %lu same, %lu differ\n", fl_n, fl_ns / 1e6, fl_not, vn_n, fl_ok, fl_bad); fl_n = fl_not = vn_n = 0; fl_ns = 0;
                        rp_live = rp_hit = rp_recd = rp_fail = rp_badn = rp_nobase = rp_chkok = rp_chkbad = 0; } }
                    if (ps_on > 0 && j->ch == 1) { ps_ns[h[1] != 0] += k_now_ns() - t0; if (h[1]) { ps_pieces++; ps_words += n; if (vifs[1].cmd_left) ps_cut++; }
                        extern unsigned long long hw_frames; static unsigned long long f0; if (hw_frames - f0 >= 300) { f0 = hw_frames;
                        fprintf(stderr, "[piece] VIF1 time: static %.2f s, per-frame %.2f s; static pieces %lu (%lu words, %lu end inside a command); MSCAL static: %lu mesh %lu other; per-frame: %lu mesh %lu other\n",
                            ps_ns[1] / 1e9, ps_ns[0] / 1e9, ps_pieces, ps_words, ps_cut, ps_ms[1][1], ps_ms[1][0], ps_ms[0][1], ps_ms[0][0]);
                        memset(ps_ms, 0, sizeof ps_ms); ps_ns[0] = ps_ns[1] = 0; ps_pieces = ps_words = ps_cut = 0; } } }
                    if (h[1] && n) { dj_ph = 23u << 24; rl_sub((const uint32_t *)(uintptr_t)((uint64_t)h[2] | (uint64_t)h[3] << 32), n, j->c); dj_ph = 0; } }
                li_flush(); rl_flush();
                vif_seg_static = 0;
                __atomic_store_n(&djr_r, j->rend, __ATOMIC_RELEASE); j->buf = NULL;
            }
            else if (j->buf) { gif_dma_buf(j->c, j->ch, j->buf, j->nw, 1);
                if (j->rend) __atomic_store_n(&djr_r, j->rend, __ATOMIC_RELEASE); else { free(j->buf); __atomic_sub_fetch(&dj_bytes, j->nw * 4, __ATOMIC_RELEASE); }
                j->buf = NULL; }
            else gif_dma_now(j->c, j->ch, j->chcr, j->madr, j->qwc, j->tadr);
            if (!j->early) hw_dma_done(j->ch);
            if (j->ip) ip_check(j, 1);
        }
        if (fp) { last_end = k_now_ns(); dj_busy_ns += last_end - tj; }
        __atomic_store_n(&dj_r, dj_r + 1, __ATOMIC_RELEASE);
        if (DBGENV("CON_DJLOG") && dj_r == __atomic_load_n(&dj_w, __ATOMIC_ACQUIRE)) dj_empty_t = k_now_ns();
    }
    return NULL;
}
/* where in the capture ring the next n words go: contiguous and free (waits for the DMA thread if it must) */
static size_t djr_start(size_t n) {
    size_t p = djr_w % DJR_W, w0 = djr_w, r;
    { size_t lag = w0 - __atomic_load_n(&djr_r, __ATOMIC_ACQUIRE);        /* a short lap (gsw_room): what is read already holds this chain with room to spare */
      if (p >= 2 * LAP_MIN && lag <= p / 2 && n + LAP_MIN / 2 <= p - lag && lap_on()) { djr_w += DJR_W - p; lap_sk[1] += DJR_W - p; p = 0; lap_n[1]++; } }
    if (p + n > DJR_W) { djr_w += DJR_W - p; p = 0; }                       /* no room before the end: start over */
    uint64_t tw = k_now_ns();
    while ((r = __atomic_load_n(&djr_r, __ATOMIC_ACQUIRE)) != w0 && djr_w + n - r > DJR_W) k_sleep_us(50);   /* all read: free */
    prof_ns[PROF_CAPWAIT] += k_now_ns() - tw;
    return p;
}
static void dj_vs_pub(void);
/* CON_CH2LOG=<vblank>: a test: the tags of the texture chains of the next few frames */
static void ch2_log(R5900 *c, uint32_t chcr, uint32_t madr, uint32_t qwc, uint32_t tadr) {
    static int at = -1, left = 90; extern unsigned long long hw_frames; if (at < 0) at = getenv("CON_CH2LOG") ? atoi(getenv("CON_CH2LOG")) : 0;
    if (!at || hw_frames < (unsigned)at || left <= 0) return;
    left--; fprintf(stderr, "[ch2] vblank %u chcr %x madr %x qwc %x tadr %x\n", (unsigned)hw_frames, chcr, madr, qwc, tadr);
    if (((chcr >> 2) & 3) != 1) return;
    uint32_t st[2]; int sp = 0;
    for (int g = 0; g < 400; g++) { uint32_t t0 = ee_rd32(c, tadr), t1 = ee_rd32(c, tadr + 4), n = t0 & 0xffff, id = t0 >> 28 & 7, addr = t1 & 0x7ffffff0u, d = tadr + 16, nx; int end = 0;
        switch (id) { case 0: d = addr; nx = 0; end = 1; break; case 1: nx = tadr + 16 + n * 16; break; case 2: nx = addr; break; case 3: case 4: d = addr; nx = tadr + 16; break; case 5: nx = addr; if (sp < 2) st[sp++] = tadr + 16 + n * 16; break;
            case 6: if (sp) nx = st[--sp]; else { nx = 0; end = 1; } break; default: nx = 0; end = 1; }
        fprintf(stderr, "[ch2]  %07x id %u qwc %x data %07x next %07x young %u:", tadr, id, n, d, nx, ee_gen - ee_pgw[(tadr & 0x3ffffff) >> 12]);
        for (uint32_t q = 0; q < 6 && q < n; q++) fprintf(stderr, " %08x_%08x.%x", ee_rd32(c, d + 16 * q + 4), ee_rd32(c, d + 16 * q), ee_rd32(c, d + 16 * q + 8)); fprintf(stderr, "\n");
        if (end) break; tadr = nx; }
}
static int dj_put(int kind, R5900 *c, int ch, uint32_t chcr, uint32_t madr, uint32_t qwc, uint32_t tadr) {
    dj_vs_pub();
    if (dj_on < 0) {
        /* Vita default: +13% engine frames in Vita3K (same-run toggle). The black meshes it once caused came from the
           game rewriting data the DMA thread had not read yet; capture (dj_cap) fixed that. PC: opt-in (exact reference). */
#ifdef __vita__
        dj_on = !getenv("CON_GSSYNC") && !getenv("CON_DMASYNC");
#else
        dj_on = !getenv("CON_GSSYNC") && getenv("CON_DMAASYNC");
#endif
        if (dj_on) { pthread_t th; pthread_attr_t at; pthread_attr_init(&at); pthread_attr_setstacksize(&at, 2u << 20); pthread_create(&th, &at, dj_main, NULL); }
    }
    if (!dj_on) return 0;
    {   /* CON_DMAASYNC_TOGGLE: alternate async and sync every 1200 vblanks (same-run comparison) */
        static int tg = -1; static int last = -1; extern unsigned long long hw_frames;
        if (tg < 0) tg = getenv("CON_DMAASYNC_TOGGLE") != NULL;
        if (tg) {
            int on = (int)((hw_frames / 1200) & 1) == 0;
            if (on != last) { last = on; fprintf(stderr, "[dmaasync] %s at vblank %llu\n", on ? "async" : "sync", hw_frames); }
            if (!on) { while (__atomic_load_n(&dj_r, __ATOMIC_ACQUIRE) != dj_w) k_sleep_us(50); return 0; }
        }
    }
    if (dj_w - __atomic_load_n(&dj_r, __ATOMIC_ACQUIRE) >= DJ_N) { uint64_t t = k_now_ns();
        while (dj_w - __atomic_load_n(&dj_r, __ATOMIC_ACQUIRE) >= DJ_N) k_sleep_us(50); prof_ns[PROF_QWAIT] += k_now_ns() - t; }
    static R5900 dj_ctx;                     /* its own: the caller's context may be the interrupt one, rebuilt per handler */
    if (c && !dj_ctx.ram) { dj_ctx.ram = c->ram; dj_ctx.spr = c->spr; dj_ctx.vu0mem = c->vu0mem; }
    DJob *j = &dj[dj_w % DJ_N];
    j->buf = NULL; j->nw = 0; j->early = 0; j->rec = 0;
    if (DBGENV("CON_DJLOG")) { static unsigned long long n0, f0, nb; extern unsigned long long hw_frames; static unsigned long long n; n++;
        if (kind == 0) nb++;
        if (dj_empty_t && dj_w == __atomic_load_n(&dj_r, __ATOMIC_ACQUIRE)) { uint64_t g = k_now_ns() - dj_empty_t; dj_empty_t = 0;
            if (g < 2000000) { dj_gap_ns += g; dj_gap_n++; } else { dj_long_ns += g; dj_long_n++; } }
        if (hw_frames - f0 >= 300) { fprintf(stderr, "[dj] %llu jobs (%llu DMA kicks) in %llu vblanks; DMA thread starved between jobs: %llu short gaps %.1f ms (avg %.0f us), %llu long %.1f ms\n",
            n - n0, nb, hw_frames - f0, (unsigned long long)dj_gap_n, dj_gap_ns / 1e6, dj_gap_n ? dj_gap_ns / 1e3 / dj_gap_n : 0.0, (unsigned long long)dj_long_n, dj_long_ns / 1e6);
            n0 = n; nb = 0; f0 = hw_frames; dj_gap_ns = dj_gap_n = dj_long_ns = dj_long_n = 0; } }
    j->ip = NULL; if (ip_on < 0) ip_on = getenv("CON_INPLACE") != NULL; if (ip_on && kind == 0) ip_kick(c, j, ch, chcr, madr, qwc, tadr);
    if (kind == 0) {
        if (dj_cap < 0) dj_cap = getenv("CON_DMANOCAP") == NULL;
        if (dj_cap) {
            if (ch == 2) ch2_log(c, chcr, madr, qwc, tadr);
            EE_PH_IN(4, 0x100 | ch);
            uint64_t tcap = k_now_ns();
            { extern unsigned long long hw_frames; static unsigned long long f1; static unsigned long w0; if (hw_frames - f1 >= 300) { f1 = hw_frames; if (infl_waits != w0) fprintf(stderr, "[ref] %lu game writes waited for a queued job reading the page: %.1f ms, longest %.1f\n", infl_waits - w0, infl_wns / 1e6, infl_wmax / 1e6); w0 = infl_waits; infl_wns = infl_wmax = 0; } }
            if (ref_on < 0) ref_on = getenv("CON_REFSTAT") != NULL;
            if (ref_on > 0) { extern unsigned long long hw_frames; static unsigned long long f0;
                if (hw_frames - f0 >= 300) { uint64_t t = 0; for (int i = 0; i < 8; i++) t += ref_w[i];
                    if (t) fprintf(stderr, "[refstat] %.1f MB in 300 vblanks: refe %.1f%% cnt %.1f%% next %.1f%% ref %.1f%% refs %.1f%% call %.1f%% ret %.1f%% end %.1f%%; pointed-to data: same as last time %.1f MB, changed %.1f MB, first seen %.1f MB (%llu pieces)\n",
                        t / 262144.0, 100.0 * ref_w[0] / t, 100.0 * ref_w[1] / t, 100.0 * ref_w[2] / t, 100.0 * ref_w[3] / t, 100.0 * ref_w[4] / t, 100.0 * ref_w[5] / t, 100.0 * ref_w[6] / t, 100.0 * ref_w[7] / t,
                        ref_same / 262144.0, ref_chg / 262144.0, ref_new / 262144.0, (unsigned long long)ref_n);
                    fprintf(stderr, "[refstat] by reference: %.1f MB in %llu pieces\n", ref_words / 262144.0, (unsigned long long)ref_pieces); ref_words = ref_pieces = 0;
                    memset(ref_w, 0, sizeof ref_w); ref_same = ref_chg = ref_new = ref_n = 0; f0 = hw_frames; } }
            static int ring = -1; if (ring < 0) { ring = getenv("CON_NODJRING") == NULL && (djr = memalign(16, DJR_W * 4)) != NULL; }
            cap_active = 1;
            if (ring) {                                  /* the walk reads only tags and pointers when counting */
                if (ref_mode < 0) { ref_mode = getenv("CON_NOREF") == NULL; ref_chk = getenv("CON_REFCHECK") != NULL; }
                yref_set(); cap_c = c; cap_ch = ch; cap_ndec = cap_idec = 0; cap_hdr = (size_t)-1; sn_tick(); snh_n = snh_i = 0;
                /* one walk (22 Dec): decided and written at once into room for ONEW words; a longer chain gives back its holds and goes the
                   old way, sized by a walk of its own. CON_TWOWALKS=1: always; CON_ONEWALKCHECK=1: both, comparing the sizes */
                static int one = -1, onec; if (one < 0) { one = getenv("CON_TWOWALKS") == NULL && ref_mode > 0; onec = getenv("CON_ONEWALKCHECK") != NULL; }
                { static int nj = -1; if (nj < 0) nj = getenv("CON_NOJOIN") != NULL; cap_al = ch == 1 && !nj && con_ab4() != 0 ? 0 : 3; }
                if (one && con_ab4() != 0) {
                    size_t mc = 0; uint32_t sg = 7, sg2 = 7; if (onec) { cap_n = 0; cap_mode = 1; dma_chain(c, ch, chcr, tadr, madr, qwc, sink_cap); mc = cap_n; for (size_t k = 0; k < snh_n; k++) sg = sg * 31 + (snh[k] < 0); for (size_t k = 0; k < snh_n; k++) if (snh[k] >= 0) __atomic_sub_fetch(&sn[snh[k]].refs, 1, __ATOMIC_ACQ_REL);
                        cap_ndec = cap_idec = 0; cap_hdr = (size_t)-1; snh_n = snh_i = 0; }
                    size_t w1 = djr_w, p = djr_start(ONEW);
                    static int lwe = -1, lwc; if (lwe < 0) { lwe = !getenv("CON_LISTOLD") && !getenv("CON_REFCH") && !getenv("CON_REFSPLIT") && !getenv("CON_CAPSTAT") && !getenv("CON_REFSTAT") && !getenv("CON_AB4") && ref_chk <= 0 && !getenv("CON_NOJOIN"); { const char *x = getenv("CON_HOLDBATCH"); if (x && x[0] == '0') lwe = 0; } lwc = getenv("CON_LISTCHECK") != NULL; }
                    lw_on = 0; lw_pg = ~0u;
                    static uint32_t *lwb; size_t lwn = 0; unsigned long yv[4] = {yr_n, yr_w, yr_in, yr_inw};
                    if (lwe && lwc && ch == 1 && (lwb || (lwb = calloc(ONEW + 2 * EE_PAGES, 4)))) {      /* first the general way, given back again */
                        lw_hc = lwb + ONEW; memset(lw_hc, 0, EE_PAGES * 8);
                        cap_dst = djr + p; cap_n = 0; cap_lim = ONEW; cap_ovf = 0; cap_mode = 3; dma_chain(c, ch, chcr, tadr, madr, qwc, sink_cap); infl_cap_flush(); lw_hc += EE_PAGES; lwn = cap_ovf ? 0 : cap_n; memcpy(lwb, cap_dst, cap_n * 4);
                        for (size_t i = 0; i < cap_n; ) { const uint32_t *h = cap_dst + i; size_t k = h[0] & 0x7fffffffu; if (h[1]) infl_add((const uint32_t *)(uintptr_t)((uint64_t)h[2] | (uint64_t)h[3] << 32), k, c, -1); i += 4 + (h[1] ? 0 : (k + 3) & ~(size_t)3); }
                        cap_ndec = cap_idec = 0; cap_hdr = (size_t)-1; snh_n = snh_i = 0; yr_n = yv[0]; yr_w = yv[1]; yr_in = yv[2]; yr_inw = yv[3]; memset(djr + p, 0xee, lwn * 4); }
                    lw_on = lwe;
                    cap_dst = djr + p; cap_n = 0; cap_lim = ONEW; cap_ovf = 0; cap_mode = 3; *ph_p_ = 31u << 24 | ch; dma_chain(c, ch, chcr, tadr, madr, qwc, sink_cap); infl_cap_flush(); *ph_p_ = 4u << 24 | 0x100 | ch; lw_on = 0;
                    if (lwn && !cap_ovf) { lw_ck++; int bad = cap_n != lwn || memcmp(lw_hc, lw_hc - EE_PAGES, EE_PAGES * 4) != 0; size_t at = 0;       /* record by record: the padding is not looked at */
                        for (size_t i = 0; i < lwn && !bad; ) { const uint32_t *a = lwb + i, *b = cap_dst + i; size_t k = a[1] ? 0 : a[0] & 0x7fffffffu; bad = memcmp(a, b, (4 + k) * 4) != 0; at = i; i += 4 + ((k + 3) & ~(size_t)3); }
                        if (bad && lw_bad++ < 20) fprintf(stderr, "[lists] WRONG: %u words, were %u, first at %u\n", (unsigned)cap_n, (unsigned)lwn, (unsigned)at); }
                    lw_hc = NULL;
                    if (!cap_ovf) { if (onec) for (size_t k = 0; k < snh_n; k++) sg2 = sg2 * 31 + (snh[k] < 0);   /* (a kept copy's slot may come free in between: then the sizes may differ) */
                        if (onec && sg == sg2 && mc != cap_n) { fprintf(stderr, "[onewalk] sized %u words, then wrote %u\n", (unsigned)mc, (unsigned)cap_n); exit(3); }
                        ow_n++; djr_w += (cap_n + 3) & ~(size_t)3; j->buf = cap_dst; j->nw = cap_n; j->rend = djr_w; j->rec = 1; goto walked; }
                    ow_ovf++; djr_w = w1;                                   /* nothing was queued: as if it had not started (a skipped tail nobody will read past would block the next wait) */
                    for (size_t i = 0; i < cap_n; ) { const uint32_t *h = cap_dst + i; size_t k = h[0] & 0x7fffffffu; if (h[0] >> 30 == 1) run_hold((const RunM *)(uintptr_t)((uint64_t)h[2] | (uint64_t)h[3] << 32), -1); else if (h[1]) infl_add((const uint32_t *)(uintptr_t)((uint64_t)h[2] | (uint64_t)h[3] << 32), k, c, -1); i += 4 + (h[1] ? 0 : (k + 3) & ~(size_t)3); }
                    cap_ndec = cap_idec = 0; cap_hdr = (size_t)-1; snh_n = snh_i = 0; }
                cap_n = 0; cap_mode = 1; *ph_p_ = 29u << 24 | ch; dma_chain(c, ch, chcr, tadr, madr, qwc, sink_cap); *ph_p_ = 4u << 24 | 0x100 | ch; prof_ns[PROF_CAPCOUNT] += k_now_ns() - tcap;
                size_t m = cap_n, n = (cap_n + 4 + 3) & ~(size_t)3;   /* whole quadwords: positions stay 16-byte aligned */
                if (n <= DJR_W / 2) {
                    size_t p = djr_start(n);
                    cap_dst = djr + p; cap_n = 0; cap_mode = 2; cap_hdr = (size_t)-1; *ph_p_ = 31u << 24 | ch; dma_chain(c, ch, chcr, tadr, madr, qwc, sink_cap); infl_cap_flush(); *ph_p_ = 4u << 24 | 0x100 | ch;
                    if (cap_n != m) { fprintf(stderr, "[gif] DMA chain walked to %u words, then %u\n", (unsigned)m, (unsigned)cap_n); exit(3); }
                    djr_w += n; j->buf = cap_dst; j->nw = cap_n; j->rend = djr_w; j->rec = ref_mode > 0;
                }
                else for (size_t k = 0; k < snh_n; k++) if (snh[k] >= 0) __atomic_sub_fetch(&sn[snh[k]].refs, 1, __ATOMIC_ACQ_REL);   /* too long for the ring: copied whole below */
              walked:
                cap_mode = 0;
            }
            if (!j->buf) {                               /* off, or a chain over half the ring: the copy as before */
                cap_n = 0; dma_chain(c, ch, chcr, tadr, madr, qwc, sink_cap);
                uint64_t tw = k_now_ns();
                while (__atomic_load_n(&dj_bytes, __ATOMIC_ACQUIRE) > (24u << 20) && __atomic_load_n(&dj_r, __ATOMIC_ACQUIRE) != dj_w) k_sleep_us(50);
                prof_ns[PROF_CAPWAIT] += k_now_ns() - tw;
                j->buf = malloc(cap_n * 4 + 16);
                if (!j->buf) { fprintf(stderr, "[gif] out of memory queueing a DMA chain (%u KB)\n", (unsigned)(cap_n >> 8)); exit(3); }
                memcpy(j->buf, cap_buf, cap_n * 4); j->nw = cap_n; j->rend = 0; __atomic_add_fetch(&dj_bytes, cap_n * 4, __ATOMIC_RELEASE);
            }
            EE_PH_OUT();
            cap_active = 0; { uint64_t dt = k_now_ns() - tcap; prof_ns[PROF_CAP] += dt; cap_st[ch == 2][0] += dt; cap_st[ch == 2][1]++; cap_st[ch == 2][2] += j->nw; }
            /* Early completion: the data is captured, so the DMA is finished as far as the game can tell (as in the
               synchronous path). Its completion handler kicks the next piece at once instead of waiting a round trip
               through the DMA thread (~80 pieces a frame, ~90 us each in Vita3K). EE accesses to VU1 state wait
               (dj_drain). CON_NODJEARLY: complete when the DMA thread is done. */
            static int early = -1, etg; if (early < 0) { early = getenv("CON_NODJEARLY") == NULL; etg = getenv("CON_DJEARLY_TOGGLE") != NULL; }
            j->early = early;
            if (etg) { extern unsigned long long hw_frames; static int last = -1; int on = (int)((hw_frames / 1200) & 1) == 0;
                if (on != last) { last = on; fprintf(stderr, "[dmaasync] %s at vblank %llu\n", on ? "async" : "sync", hw_frames); }   /* (tgparse labels: async = early on) */
                j->early = on; }
        }
    }
    j->kind = kind; j->c = &dj_ctx; j->ch = ch; j->chcr = chcr; j->madr = madr; j->qwc = qwc; j->tadr = tadr;
    if (kind == 1) memcpy(j->priv, hw_gs_priv, sizeof j->priv);
    dj_push();
    return 1;
}

static size_t dj_wp(void) { return dj_w; } static size_t dj_rp(void) { return dj_r; }
/* The EE's stores into VU1 memory (the game writes light constants there): queued in order with the DMA work, as a job
   of up to 12 stores, instead of waiting for the DMA thread to finish all queued work (dj_drain). The job fills in the
   next ring slot, unpublished, until another job is queued, the EE waits for the DMA thread, or it is full.
   CON_VU1STOREWAIT=1: the old wait. */
static int dj_vs_n, dj_vs_on = -1;
static void dj_vs_pub(void) {
    if (!dj_vs_n) return;
    DJob *j = &dj[dj_w % DJ_N]; j->nw = (size_t)dj_vs_n; dj_vs_n = 0;
    dj_push();
}
int dj_vu1_store(uint32_t off, const void *v, int size) {   /* 1: done (queued or written) */
    static int tg = -1; if (dj_vs_on < 0) { dj_vs_on = getenv("CON_VU1STOREWAIT") == NULL; tg = getenv("CON_VS_TOGGLE") != NULL; }
    if (tg) { extern unsigned long long hw_frames; int on = (hw_frames / 1200) % 2 == 0; if (on != dj_vs_on) { dj_vs_on = on; fprintf(stderr, "[c9] %s at vblank %llu\n", on ? "on" : "off", hw_frames); } }
    if (!dj_vs_on || dj_on <= 0 || con_ab4old() == 1) return 0;         /* (CON_AB4OLD state 1: the old wait) */
    if (!dj_vs_n && __atomic_load_n(&dj_r, __ATOMIC_ACQUIRE) == dj_w) { rv_store(off, (uint32_t)size); memcpy(hw_vu1_data + off, v, (size_t)size); return 1; }   /* the DMA thread is idle */
    for (int h = 0; h < size; h += 8) {
        if (!dj_vs_n) {                                     /* a new job in the next slot: wait for room */
            if (dj_w - __atomic_load_n(&dj_r, __ATOMIC_ACQUIRE) >= DJ_N) { uint64_t t = k_now_ns(); while (dj_w - __atomic_load_n(&dj_r, __ATOMIC_ACQUIRE) >= DJ_N) k_sleep_us(50); prof_ns[PROF_QWAIT] += k_now_ns() - t; }
            DJob *j = &dj[dj_w % DJ_N]; j->kind = 3; j->buf = NULL; j->nw = 0; j->early = 0; j->rec = 0; j->ch = 0; }
        DJob *j = &dj[dj_w % DJ_N]; int n = size - h < 8 ? size - h : 8;
        j->priv[2 * dj_vs_n] = (off + (uint32_t)h) | (uint32_t)n << 16; j->priv[2 * dj_vs_n + 1] = 0; memcpy(&j->priv[2 * dj_vs_n + 1], (const uint8_t *)v + h, (size_t)n);
        if (++dj_vs_n == 12) dj_vs_pub(); }
    return 1;
}
/* EE code that touches VU1 state (its memory, CMSAR1) waits for the DMA thread to finish queued work */
void dj_drain(void) { dj_vs_pub(); if (dj_on > 0 && __atomic_load_n(&dj_r, __ATOMIC_ACQUIRE) != dj_w) { uint64_t t = k_now_ns(); while (__atomic_load_n(&dj_r, __ATOMIC_ACQUIRE) != __atomic_load_n(&dj_w, __ATOMIC_ACQUIRE)) k_sleep_us(20); prof_ns[PROF_DRAIN] += k_now_ns() - t; } }
/* Called by hw.c when the game starts DMA on channel 1 (VIF1) or 2 (GIF); 1: queued (hw_dma_done ends it). */
int gif_dma(R5900 *c, int ch, uint32_t chcr, uint32_t madr, uint32_t qwc, uint32_t tadr) {
    if (ch >= 1 && dj_put(0, c, ch, chcr, madr, qwc, tadr)) return dj[(dj_w - 1) % DJ_N].early ? 0 : 1;
    gif_dma_now(c, ch, chcr, madr, qwc, tadr);
    return 0;
}
static void gif_dma_buf(R5900 *c, int ch, const uint32_t *buf, size_t nw, int fin) {   /* fin: the chain's last piece */
    EE_PH_IN(4, ch); PROF_START(t0);
    if (ch == 1) {
        if (nw) rp_pid = 0;
        for (size_t i = 0; i < nw; ) { size_t k = nw - i < (1u << 20) ? nw - i : (1u << 20); vif_words(c, &vifs[1], buf + i, (int)k); i += k; }
        if (fin && !DBGENV("CON_NODMAFLUSH")) { if (vifs[1].pend) dbg_dmaflush = 1; vif_vu1_wait(&vifs[1]); }
        if (fin && dq_n) dq_flush(&vifs[1], -1);   /* nothing waits past the end of a chain */
        if (fin && def_on > 0 && !getenv_lazy()) ds_materialize(&vifs[1]);   /* the EE may read VU1 memory next */
    } else {
        *ph_p_ = 26u << 24 | ch;
        for (size_t i = 0; i < nw / 4; ) { size_t k = nw / 4 - i < GSW_CHUNK ? nw / 4 - i : GSW_CHUNK; gsw_gif(1, buf + 4 * i, (uint32_t)k); i += k; }
    }
    PROF_END(PROF_DMA, t0); EE_PH_OUT();
}
static void gif_dma_now(R5900 *c, int ch, uint32_t chcr, uint32_t madr, uint32_t qwc, uint32_t tadr) {
    if (DBGENV("CON_GSLOG")) { static int k; extern unsigned long long hw_frames; if (hw_frames > 3000 && k++ < 60) fprintf(stderr, "[dma] frame %llu ch %d chcr %x madr %x qwc %x tadr %x\n", hw_frames, ch, chcr, madr, qwc, tadr); }
    EE_PH_IN(4, ch); PROF_START(t0);
    dma_chain(c, ch, chcr, tadr, madr, qwc, ch == 0 ? sink_vif0 : ch == 1 ? sink_vif1 : sink_gif);
    if (ch == 1 && !DBGENV("CON_NODMAFLUSH")) { if (vifs[1].pend) dbg_dmaflush = 1; vif_vu1_wait(&vifs[1]); }
    PROF_END(PROF_DMA, t0); EE_PH_OUT();
}

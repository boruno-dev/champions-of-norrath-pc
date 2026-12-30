/* GS (Graphics Synthesizer) in software.
 * Local memory with the real swizzled layouts, host<->local and local->local transfers, CLUT, and a
 * rasterizer for points, lines, triangles and sprites with texturing, fog, alpha/depth tests and blending.
 * At vblank the display buffer named by the privileged registers is converted and handed to disp_present().
 * Swizzle tables: PCSX2 GSTables.cpp. Register layouts: GS User's Manual. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "kernel.h"
#include "gs.h"
#ifdef __ARM_NEON
#include <arm_neon.h>
#endif
#define DBGENV(name) __extension__({ static int dbg_v_ = -1; if (dbg_v_ < 0) dbg_v_ = getenv(name) != NULL; dbg_v_; })

uint32_t gs_vram[1 << 20];
static uint8_t *const vram8 = (uint8_t *)gs_vram;
static uint16_t *const vram16 = (uint16_t *)gs_vram;

/* ---------------- swizzle tables ---------------- */
static const uint8_t bt32[4][8] = {
    {0, 1, 4, 5, 16, 17, 20, 21}, {2, 3, 6, 7, 18, 19, 22, 23},
    {8, 9, 12, 13, 24, 25, 28, 29}, {10, 11, 14, 15, 26, 27, 30, 31}};
static const uint8_t bt16[8][4] = {
    {0, 2, 8, 10}, {1, 3, 9, 11}, {4, 6, 12, 14}, {5, 7, 13, 15},
    {16, 18, 24, 26}, {17, 19, 25, 27}, {20, 22, 28, 30}, {21, 23, 29, 31}};
static const uint8_t bt16s[8][4] = {
    {0, 2, 16, 18}, {1, 3, 17, 19}, {8, 10, 24, 26}, {9, 11, 25, 27},
    {4, 6, 20, 22}, {5, 7, 21, 23}, {12, 14, 28, 30}, {13, 15, 29, 31}};
static const uint8_t ct32[8][8] = {
    {0, 1, 4, 5, 8, 9, 12, 13}, {2, 3, 6, 7, 10, 11, 14, 15},
    {16, 17, 20, 21, 24, 25, 28, 29}, {18, 19, 22, 23, 26, 27, 30, 31},
    {32, 33, 36, 37, 40, 41, 44, 45}, {34, 35, 38, 39, 42, 43, 46, 47},
    {48, 49, 52, 53, 56, 57, 60, 61}, {50, 51, 54, 55, 58, 59, 62, 63}};
static const uint8_t ct16[8][16] = {
    {0, 2, 8, 10, 16, 18, 24, 26, 1, 3, 9, 11, 17, 19, 25, 27},
    {4, 6, 12, 14, 20, 22, 28, 30, 5, 7, 13, 15, 21, 23, 29, 31},
    {32, 34, 40, 42, 48, 50, 56, 58, 33, 35, 41, 43, 49, 51, 57, 59},
    {36, 38, 44, 46, 52, 54, 60, 62, 37, 39, 45, 47, 53, 55, 61, 63},
    {64, 66, 72, 74, 80, 82, 88, 90, 65, 67, 73, 75, 81, 83, 89, 91},
    {68, 70, 76, 78, 84, 86, 92, 94, 69, 71, 77, 79, 85, 87, 93, 95},
    {96, 98, 104, 106, 112, 114, 120, 122, 97, 99, 105, 107, 113, 115, 121, 123},
    {100, 102, 108, 110, 116, 118, 124, 126, 101, 103, 109, 111, 117, 119, 125, 127}};
static const uint8_t ct8[16][16] = {
    {0, 4, 16, 20, 32, 36, 48, 52, 2, 6, 18, 22, 34, 38, 50, 54},
    {8, 12, 24, 28, 40, 44, 56, 60, 10, 14, 26, 30, 42, 46, 58, 62},
    {33, 37, 49, 53, 1, 5, 17, 21, 35, 39, 51, 55, 3, 7, 19, 23},
    {41, 45, 57, 61, 9, 13, 25, 29, 43, 47, 59, 63, 11, 15, 27, 31},
    {96, 100, 112, 116, 64, 68, 80, 84, 98, 102, 114, 118, 66, 70, 82, 86},
    {104, 108, 120, 124, 72, 76, 88, 92, 106, 110, 122, 126, 74, 78, 90, 94},
    {65, 69, 81, 85, 97, 101, 113, 117, 67, 71, 83, 87, 99, 103, 115, 119},
    {73, 77, 89, 93, 105, 109, 121, 125, 75, 79, 91, 95, 107, 111, 123, 127},
    {128, 132, 144, 148, 160, 164, 176, 180, 130, 134, 146, 150, 162, 166, 178, 182},
    {136, 140, 152, 156, 168, 172, 184, 188, 138, 142, 154, 158, 170, 174, 186, 190},
    {161, 165, 177, 181, 129, 133, 145, 149, 163, 167, 179, 183, 131, 135, 147, 151},
    {169, 173, 185, 189, 137, 141, 153, 157, 171, 175, 187, 191, 139, 143, 155, 159},
    {224, 228, 240, 244, 192, 196, 208, 212, 226, 230, 242, 246, 194, 198, 210, 214},
    {232, 236, 248, 252, 200, 204, 216, 220, 234, 238, 250, 254, 202, 206, 218, 222},
    {193, 197, 209, 213, 225, 229, 241, 245, 195, 199, 211, 215, 227, 231, 243, 247},
    {201, 205, 217, 221, 233, 237, 249, 253, 203, 207, 219, 223, 235, 239, 251, 255}};
static const uint16_t ct4[16][32] = {
    {0, 8, 32, 40, 64, 72, 96, 104, 2, 10, 34, 42, 66, 74, 98, 106, 4, 12, 36, 44, 68, 76, 100, 108, 6, 14, 38, 46, 70, 78, 102, 110},
    {16, 24, 48, 56, 80, 88, 112, 120, 18, 26, 50, 58, 82, 90, 114, 122, 20, 28, 52, 60, 84, 92, 116, 124, 22, 30, 54, 62, 86, 94, 118, 126},
    {65, 73, 97, 105, 1, 9, 33, 41, 67, 75, 99, 107, 3, 11, 35, 43, 69, 77, 101, 109, 5, 13, 37, 45, 71, 79, 103, 111, 7, 15, 39, 47},
    {81, 89, 113, 121, 17, 25, 49, 57, 83, 91, 115, 123, 19, 27, 51, 59, 85, 93, 117, 125, 21, 29, 53, 61, 87, 95, 119, 127, 23, 31, 55, 63},
    {192, 200, 224, 232, 128, 136, 160, 168, 194, 202, 226, 234, 130, 138, 162, 170, 196, 204, 228, 236, 132, 140, 164, 172, 198, 206, 230, 238, 134, 142, 166, 174},
    {208, 216, 240, 248, 144, 152, 176, 184, 210, 218, 242, 250, 146, 154, 178, 186, 212, 220, 244, 252, 148, 156, 180, 188, 214, 222, 246, 254, 150, 158, 182, 190},
    {129, 137, 161, 169, 193, 201, 225, 233, 131, 139, 163, 171, 195, 203, 227, 235, 133, 141, 165, 173, 197, 205, 229, 237, 135, 143, 167, 175, 199, 207, 231, 239},
    {145, 153, 177, 185, 209, 217, 241, 249, 147, 155, 179, 187, 211, 219, 243, 251, 149, 157, 181, 189, 213, 221, 245, 253, 151, 159, 183, 191, 215, 223, 247, 255},
    {256, 264, 288, 296, 320, 328, 352, 360, 258, 266, 290, 298, 322, 330, 354, 362, 260, 268, 292, 300, 324, 332, 356, 364, 262, 270, 294, 302, 326, 334, 358, 366},
    {272, 280, 304, 312, 336, 344, 368, 376, 274, 282, 306, 314, 338, 346, 370, 378, 276, 284, 308, 316, 340, 348, 372, 380, 278, 286, 310, 318, 342, 350, 374, 382},
    {321, 329, 353, 361, 257, 265, 289, 297, 323, 331, 355, 363, 259, 267, 291, 299, 325, 333, 357, 365, 261, 269, 293, 301, 327, 335, 359, 367, 263, 271, 295, 303},
    {337, 345, 369, 377, 273, 281, 305, 313, 339, 347, 371, 379, 275, 283, 307, 315, 341, 349, 373, 381, 277, 285, 309, 317, 343, 351, 375, 383, 279, 287, 311, 319},
    {448, 456, 480, 488, 384, 392, 416, 424, 450, 458, 482, 490, 386, 394, 418, 426, 452, 460, 484, 492, 388, 396, 420, 428, 454, 462, 486, 494, 390, 398, 422, 430},
    {464, 472, 496, 504, 400, 408, 432, 440, 466, 474, 498, 506, 402, 410, 434, 442, 468, 476, 500, 508, 404, 412, 436, 444, 470, 478, 502, 510, 406, 414, 438, 446},
    {385, 393, 417, 425, 449, 457, 481, 489, 387, 395, 419, 427, 451, 459, 483, 491, 389, 397, 421, 429, 453, 461, 485, 493, 391, 399, 423, 431, 455, 463, 487, 495},
    {401, 409, 433, 441, 465, 473, 497, 505, 403, 411, 435, 443, 467, 475, 499, 507, 405, 413, 437, 445, 469, 477, 501, 509, 407, 415, 439, 447, 471, 479, 503, 511}};

/* pixel formats */
enum { CT32 = 0x00, CT24 = 0x01, CT16 = 0x02, CT16S = 0x0a, T8 = 0x13, T4 = 0x14, T8H = 0x1b, T4HL = 0x24, T4HH = 0x2c,
       Z32 = 0x30, Z24 = 0x31, Z16 = 0x32, Z16S = 0x3a };

/* addresses: word / halfword / byte / nibble index into local memory. bp in blocks (256 bytes), bw in 64-pixel units */
static inline uint32_t a32(uint32_t bp, uint32_t bw, uint32_t x, uint32_t y, int z) {
    uint32_t b = bp + (y & ~31u) * bw + ((x >> 1) & ~31u) + (bt32[(y >> 3) & 3][(x >> 3) & 7] ^ (z ? 24 : 0));
    return ((b << 6) + ct32[y & 7][x & 7]) & 0xfffff;
}
static inline uint32_t a16(uint32_t bp, uint32_t bw, uint32_t x, uint32_t y, int s, int z) {
    uint32_t t = s ? bt16s[(y >> 3) & 7][(x >> 4) & 3] : bt16[(y >> 3) & 7][(x >> 4) & 3];
    uint32_t b = bp + ((y >> 1) & ~31u) * bw + ((x >> 1) & ~31u) + (t ^ (z ? 24 : 0));
    return ((b << 7) + ct16[y & 7][x & 15]) & 0x1fffff;
}
static inline uint32_t a8(uint32_t bp, uint32_t bw, uint32_t x, uint32_t y) {
    uint32_t b = bp + ((y >> 1) & ~31u) * (bw >> 1) + ((x >> 2) & ~31u) + bt32[(y >> 4) & 3][(x >> 4) & 7];
    return ((b << 8) + ct8[y & 15][x & 15]) & 0x3fffff;
}
static inline uint32_t a4(uint32_t bp, uint32_t bw, uint32_t x, uint32_t y) {
    uint32_t b = bp + ((y >> 2) & ~31u) * (bw >> 1) + ((x >> 2) & ~31u) + bt16[(y >> 4) & 7][(x >> 5) & 3];
    return ((b << 9) + ct4[y & 15][x & 31]) & 0x7fffff;
}

/* raw pixel read/write in any format */
static uint32_t px_rd(int psm, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y) {
    switch (psm) {
    case CT32: case CT24: return gs_vram[a32(bp, bw, x, y, 0)];
    case Z32: case Z24: return gs_vram[a32(bp, bw, x, y, 1)];
    case CT16: return vram16[a16(bp, bw, x, y, 0, 0)];
    case CT16S: return vram16[a16(bp, bw, x, y, 1, 0)];
    case Z16: return vram16[a16(bp, bw, x, y, 0, 1)];
    case Z16S: return vram16[a16(bp, bw, x, y, 1, 1)];
    case T8: return vram8[a8(bp, bw, x, y)];
    case T4: { uint32_t n = a4(bp, bw, x, y); return (vram8[n >> 1] >> ((n & 1) * 4)) & 15; }
    case T8H: return gs_vram[a32(bp, bw, x, y, 0)] >> 24;
    case T4HL: return (gs_vram[a32(bp, bw, x, y, 0)] >> 24) & 15;
    case T4HH: return gs_vram[a32(bp, bw, x, y, 0)] >> 28;
    }
    return gs_vram[a32(bp, bw, x, y, 0)];
}
static void lu_ref_px_wr(int psm, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y, uint32_t v);
static int lu_chk;
static void px_wr(int psm, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y, uint32_t v) {
    if (__builtin_expect(lu_chk, 0)) lu_ref_px_wr(psm, bp, bw, x, y, v);
    uint32_t *w;
    switch (psm) {
    case CT32: gs_vram[a32(bp, bw, x, y, 0)] = v; return;
    case Z32: gs_vram[a32(bp, bw, x, y, 1)] = v; return;
    case CT24: w = &gs_vram[a32(bp, bw, x, y, 0)]; *w = (*w & 0xff000000u) | (v & 0xffffff); return;
    case Z24: w = &gs_vram[a32(bp, bw, x, y, 1)]; *w = (*w & 0xff000000u) | (v & 0xffffff); return;
    case CT16: vram16[a16(bp, bw, x, y, 0, 0)] = (uint16_t)v; return;
    case CT16S: vram16[a16(bp, bw, x, y, 1, 0)] = (uint16_t)v; return;
    case Z16: vram16[a16(bp, bw, x, y, 0, 1)] = (uint16_t)v; return;
    case Z16S: vram16[a16(bp, bw, x, y, 1, 1)] = (uint16_t)v; return;
    case T8: vram8[a8(bp, bw, x, y)] = (uint8_t)v; return;
    case T4: { uint32_t n = a4(bp, bw, x, y); uint8_t *b = &vram8[n >> 1];
               *b = (n & 1) ? (uint8_t)((*b & 0x0f) | (v << 4)) : (uint8_t)((*b & 0xf0) | (v & 15)); return; }
    case T8H: w = &gs_vram[a32(bp, bw, x, y, 0)]; *w = (*w & 0x00ffffffu) | (v << 24); return;
    case T4HL: w = &gs_vram[a32(bp, bw, x, y, 0)]; *w = (*w & 0xf0ffffffu) | ((v & 15) << 24); return;
    case T4HH: w = &gs_vram[a32(bp, bw, x, y, 0)]; *w = (*w & 0x0fffffffu) | ((v & 15) << 28); return;
    }
    gs_vram[a32(bp, bw, x, y, 0)] = v;
}

/* ---------------- registers ---------------- */
typedef struct {
    uint64_t tex0, clamp, tex1, xyoffset, scissor, alpha, test, fba, frame, zbuf, miptbp1, miptbp2;
} Ctx;
static Ctx ctx[2];
static uint64_t prim, prmode, prmodecont = 1, texclut, texa, fogcol, dthe, colclamp = 1, pabe;
static uint64_t bitbltbuf, trxpos, trxreg;
static uint32_t pr_gen;                    /* st_gen bumps that came from PRIM alone: st_gen - pr_gen tells whether anything else changed */
static uint32_t st_gen = 1, d_gen;          /* bumped by every write that can change the draw state */
static uint32_t rgba = 0x80808080u;      /* R G B A bytes */
static float cur_q = 1.0f, cur_s, cur_t, st_q = 1.0f;
static uint32_t cur_uv;
static uint32_t cur_fog;

#define F(v, lo, n) ((uint32_t)(((v) >> (lo)) & ((1ull << (n)) - 1)))
static inline float u2f(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }

/* ---------------- GPU front end (gs_gpu.inc, included at the end) ---------------- */
extern int gs_gpu;
static void gpu_flush_at(int site);
static int gpu_batch_uses_clut(void);
#define gpu_flush() gpu_flush_at(__LINE__ + (strstr(__FILE__, ".inc") ? 100000 : 0))   /* CON_SPLITLOG: flushes counted by call site */
static int gpu_sh_copy(uint32_t sbp, uint32_t sbw, int spsm, int sx, int sy, uint32_t dbp, uint32_t dbw, int dpsm, int dx, int dy, int w, int h);
static void gpu_vram_need(uint32_t b0, uint32_t b1);
static int clut_noflush_ok(uint32_t b0, uint32_t b1);
static void gpu_vram_need_except(uint32_t b0, uint32_t b1, int except);
static void gpu_vram_written(uint32_t b0, uint32_t b1);
static void gpu_vram_written_keep(uint32_t b0, uint32_t b1);
static void sh_overwritten(uint32_t b0, uint32_t b1);
static void gpu_vram_need_rect(int psm, uint32_t bp, uint32_t bw, int x0, int y0, int x1, int y1);
static void blk_range(int psm, uint32_t bp, uint32_t bw, int x0, int y0, int x1, int y1, uint32_t *b0, uint32_t *b1);
static uint32_t blk_of(int psm, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y);
static uint32_t clut_hash;
static uint32_t trx_b0, trx_b1;
static const char *need_why;

static uint32_t blk_tag[16384], vg_blk[16384]; static uint8_t blk_clr[16384];
/* A block with an upload pending (blk_lu: which one, see the lazy uploads below) has its tag and its version with the upload's entry,
   and its place in the picture is worked out from its address; the tables get them when its data is written out. An upload marked
   five tables block by block before (22 Dec), though almost every one is written over by the next before anything asks. */
#define LU_NONE 0xffffu
#define LU_MAX 1024u
#define LU_MASK (LU_MAX - 1u)
typedef struct RunFx RunFx; typedef struct FxGrp FxGrp; int fx_rs;
typedef struct {
    uint32_t refs, tg, vg, p0, np, n0; uint64_t buf_start;            /* what the next uploads look at: one cache line. n0: the blocks it would have if none had been taken by another texture */
    uint32_t dbp, dbw, dpsm, dx, dy, rrw, rrh, stride, b0, b1, bw, bh, prt; const FxGrp *g; RunFx *f;   /* g: made of several rectangles (gs_fx.inc), dx..stride are the last one's */ /* prt: rows past the whole block rows */
} __attribute__((aligned(32))) LuEntry;
static uint16_t blk_lu[16384] __attribute__((aligned(32))) = {[0 ... 16383] = LU_NONE};
static LuEntry lu_tab[LU_MAX];
/* An upload's last rows often fill their blocks only in part. Such a block is pending too (LU_PART in its number), over what was there:
   another upload pending below (blk_un) or gs_vram. Both are put together only if someone reads it. Its tag and version are its own. */
#define LU_PART 0x400u                                      /* = LU_MAX: numbers from it on (LU_NONE too) have their tag in the tables */
static uint16_t blk_un[16384] = {[0 ... 16383] = LU_NONE};
static inline uint32_t tag_of(uint32_t b) { uint32_t s = blk_lu[b]; return s < LU_MAX ? lu_tab[s].tg : blk_tag[b]; }
static inline uint32_t vg_of(uint32_t b) { uint32_t s = blk_lu[b]; return s < LU_MAX ? lu_tab[s].vg : vg_blk[b]; }
static void lu_swizzle_blk(uint32_t b);
int lu_why;                                    /* who is materializing: 1 texture, 2 clut, 3 rt upload, 4 shadow, 5 eager, 6 hwreg, 7 evict */

/* ---------------- CLUT ---------------- */
static uint16_t clut[512];               /* CLUT buffer: 32-bit entries split into halves 0-255 / 256-511 */
static uint32_t cbp0 = ~0u, cbp1 = ~0u;

/* Recent palettes by the upload tags of their source blocks: a palette seen before is copied, not read from GS memory
   and hashed again. clut_hash is made of one hash per 16 halfwords, so a 16-colour load rehashes only its own.
   CON_NOTXFAST=1: this and the shorter transfer start (trx_start) off; CON_TXFAST_TOGGLE=1: on / off every 10 s;
   CON_TXCHECK=1: compare with the long way. */
typedef struct { uint64_t key; uint32_t bh[32]; uint16_t d[512]; } ClutE;
#define CL_SETS 256u                                        /* of 4 (64 until 24 Dec: in fights up to 60 palettes a frame were read again) */
static ClutE cl_e[CL_SETS * 4]; static uint32_t clut_bh[32]; static uint64_t cl_key[CL_SETS][4] __attribute__((aligned(32)));   /* the keys on their own: a line a set */
/* Uploads whose last block row is only partly covered (376x52 images): the whole rows are recorded like any other, the
   rest is written at the end. CON_NOUPTAIL=1: off; CON_UPTAIL_TOGGLE=1: on / off every 10 s. */
static int upt_on = 1, upt_tg = -1; static unsigned long upt_n, upt_btag;
static int txf_on = 1, txf_chk, txf_tg = -1;
static unsigned long txf_hit, txf_miss, txf_untag, txf_nodefer, txf_ok, txf_bad, txf_late, txf_one;
static int clut_tag_ok(uint32_t b0, uint32_t b1), clut_batch_clear(uint32_t b0, uint32_t b1);
static void trx_late_start(void); static int trx_pend;
static void txf_tick(void) {
    extern unsigned long long hw_frames;
    if (txf_tg < 0) { txf_tg = getenv("CON_TXFAST_TOGGLE") != NULL; txf_chk = getenv("CON_TXCHECK") != NULL; txf_on = getenv("CON_NOTXFAST") == NULL; }
    if (txf_tg) txf_on = (int)((hw_frames / 600) & 1) == 0;
    if (upt_tg < 0) { upt_tg = getenv("CON_UPTAIL_TOGGLE") != NULL; upt_on = getenv("CON_NOUPTAIL") == NULL; }
    if (upt_tg) upt_on = (int)((hw_frames / 600) & 1) == 0;
}
static uint32_t cl_bank(const uint16_t *p) { uint32_t h = 2166136261u; for (int i = 0; i < 16; i++) h = (h ^ p[i]) * 16777619u; return h; }
static uint32_t cl_comb(void) { uint32_t h = 2166136261u; for (int i = 0; i < 32; i++) { h = (h ^ clut_bh[i]) * 16777619u; h ^= h >> 15; } return h; }

uint64_t cl_ns[4], cl_n, cl_same;             /* CON_GSPHASE: clut_load parts (flush, vram need, reads, hash), loads, unchanged loads */
/* A new palette whose blocks are all still pending with one upload is read from the upload's own rows (they lie as sent), not written to
   gs_vram and gathered again (24 Dec). CON_NOCLUTLU=1: off. 1: done, out = the n colours in the palette's order. */
static int lu_clut_rows(uint32_t cbp, int n, uint32_t *out);
static unsigned long cl_lu, cl_vr;
static void clut_load(uint64_t t) { WS(6);
    extern int gph_on; uint64_t ct = gph_on > 0 ? k_now_ns() : 0, ct1; uint32_t oldh = clut_hash;
    uint32_t ck2 = 0, ch2 = 0; int ct2 = 0;                  /* CLUT source key/tags for the unchanged check */
    uint32_t cld = F(t, 61, 3), cbp = F(t, 37, 14), cpsm = F(t, 51, 4), csm = F(t, 55, 1), csa = F(t, 56, 5);
    uint32_t psm = F(t, 20, 6);
    if (psm != T8 && psm != T8H && psm != T4 && psm != T4HL && psm != T4HH) return;   /* only indexed formats load the CLUT */
    switch (cld) {
    case 0: return;
    case 1: break;
    case 2: cbp0 = cbp; break;
    case 3: cbp1 = cbp; break;
    case 4: if (cbp == cbp0) return; cbp0 = cbp; break;
    case 5: if (cbp == cbp1) return; cbp1 = cbp; break;
    default: return;
    }
    int n = (psm == T8 || psm == T8H) ? 256 : 16;
    /* Most loads (~70% in gameplay) leave the CLUT as it was. When no GPU-drawn data can be in its source blocks
       (no dirty render target there, the pending batch not drawing there), it is read into a copy first and the
       batch is flushed only if the CLUT changes. CON_NOCLUTSKIP=1: always flush first. */
    static int skip_on = -1; if (skip_on < 0) skip_on = getenv("CON_NOCLUTSKIP") == NULL;
    int defer = 0; ClutE *ce = NULL, *chke = NULL; uint64_t ckey = 0;
    uint32_t cmask = n == 256 ? (cpsm <= 1 ? 0xffffffffu : 0xffffu) : cpsm <= 1 ? 0x10001u << (csa & 15) : 1u << csa;   /* the 16-halfword parts loaded */
    int got = 0; uint32_t cv[256];
    if (trx_pend) trx_late_start();
    if (gs_gpu) {
        uint32_t b0, b1;
        if (csm) blk_range(CT16, cbp, F(texclut, 0, 6), F(texclut, 6, 6) * 16, F(texclut, 12, 10), F(texclut, 6, 6) * 16 + n - 1, F(texclut, 12, 10), &b0, &b1);
        else blk_range(cpsm == 0 || cpsm == 1 ? CT32 : cpsm == CT16S ? CT16S : CT16, cbp, 1, 0, 0, n == 256 ? 15 : 7, n == 256 ? 15 : 1, &b0, &b1);
        { uint32_t h = 2166136261u, g = 0x9E3779B9u; ct2 = 1; if (csm) h ^= F(texclut, 0, 22) * 0x9E3779B1u;
          for (uint32_t b = b0; b <= b1; b++) { uint32_t q = tag_of(b); if (!q) { ct2 = 0; break; } h = (h ^ q) * 16777619u; g = (g ^ q) * 0x85EBCA6Bu; g ^= g >> 13; }
          ckey = ((uint64_t)(g ^ (cbp ^ cpsm << 14 ^ csm << 18 ^ csa << 19 ^ (uint32_t)n << 24) * 0xC2B2AE35u) << 32 | h) | 1;
          ck2 = cbp ^ cpsm << 14 ^ csm << 18 ^ csa << 19 ^ (uint32_t)n << 24; ch2 = h; }
        int son = skip_on;
        { static int tg = -1, last = -1; extern unsigned long long hw_frames; if (tg < 0) tg = getenv("CON_CLUTSKIP_TOGGLE") != NULL;   /* A/B (tgparse "async" = on) */
          if (tg) { int on = (int)((hw_frames / 1200) & 1) == 0; if (on != last) { last = on; fprintf(stderr, "[dmaasync] %s at vblank %llu\n", on ? "async" : "sync", hw_frames); } son = on; } }
        if (son && (clut_noflush_ok(b0, b1) || (ct2 && txf_on && clut_batch_clear(b0, b1)))) defer = 1;
        else gpu_flush();
        { static uint32_t ck, ch; static int cok;             /* same CLUT source and parameters: nothing to load */
          if (defer && ct2 && cok && ck2 == ck && ch2 == ch) return;
          ck = ck2; ch = ch2; cok = ct2; }                   /* an untagged load ends the match: the CLUT is no longer the last tagged one */
        if (!defer) txf_nodefer++; else if (!ct2) txf_untag++;
        else if ((txf_on || txf_chk) && clut_tag_ok(b0, b1)) {
            static uint8_t vic[CL_SETS]; static int few = -1; if (few < 0) few = getenv("CON_CLUTFEW") != NULL;      /* CON_CLUTFEW=1: 64 sets, as before */
            uint32_t set = (uint32_t)(ckey ^ ckey >> 32) * 0x9E3779B1u >> (few ? 26 : 24); ClutE *w = &cl_e[set * 4]; const uint64_t *wk = cl_key[set];
            for (int k = 0; k < 4 && !ce; k++) if (wk[k] == ckey) ce = &w[k];
            if (!ce) ce = &w[vic[set]++ & 3];
            if (ce->key != ckey) txf_miss++;
            else if (txf_chk) chke = ce;
            else {
                txf_hit++;
                int diff = 0;
                for (uint32_t m = cmask; m && !diff; m &= m - 1) { int k = __builtin_ctz(m); diff = ce->bh[k] != clut_bh[k] || memcmp(ce->d + 16 * k, clut + 16 * k, 32); }
                if (diff) {
                    if (gpu_batch_uses_clut()) gpu_flush();
                    if (cmask == 0xffffffffu) { memcpy(clut, ce->d, sizeof clut); memcpy(clut_bh, ce->bh, sizeof clut_bh); }
                    else for (uint32_t m = cmask; m; m &= m - 1) { int k = __builtin_ctz(m); memcpy(clut + 16 * k, ce->d + 16 * k, 32); clut_bh[k] = ce->bh[k]; }
                    clut_hash = cl_comb(); st_gen++;
                }
                if (ct) { cl_ns[0] += k_now_ns() - ct; cl_n++; cl_same += !diff; }
                return;
            }
        }
        if (ct) { ct1 = k_now_ns(); cl_ns[0] += ct1 - ct; ct = ct1; }
        got = ce && !csm && cpsm <= 1 && lu_clut_rows(cbp, n, cv);
        if (!got || txf_chk) { need_why = "clut"; int w0 = lu_why; lu_why = 2; gpu_vram_need(b0, b1); lu_why = w0; }
        if (ct) { ct1 = k_now_ns(); cl_ns[1] += ct1 - ct; ct = ct1; }
    }
    uint16_t nc[512]; memcpy(nc, clut, sizeof nc);
    if (cpsm != 0 && cpsm != 1) cpsm = 2;                  /* CT16 / CT16S */
    if (!csm && cpsm != 2) {                               /* the usual kind: eight colours of a block's row at a time */
        uint32_t vv[256], *v = got ? cv : vv; got ? cl_lu++ : cl_vr++;
        if (!got || txf_chk) for (int i = 0; i < n; i += 8) {
            uint32_t x = n == 256 ? (uint32_t)(i & 0x10) >> 1 : 0, y = n == 256 ? (uint32_t)(((i >> 3) & 1) | ((i >> 5) << 1)) : (uint32_t)i >> 3;
            const uint32_t *p = gs_vram + (a32(cbp, 1, x, y, 0) & ~63u); const uint8_t *q = ct32[y & 7]; for (int k = 0; k < 8; k++) vv[i + k] = p[q[k]]; }
        if (got && txf_chk) { if (memcmp(cv, vv, (size_t)n * 4)) { if (txf_bad++ < 10) fprintf(stderr, "[txfast] palette from its upload differs: cbp %x n %d\n", cbp, n); } else txf_ok++; }
        uint32_t o = n == 16 ? (csa & 15) * 16 : 0; for (int i = 0; i < n; i++) { nc[o + (uint32_t)i] = (uint16_t)v[i]; nc[256 + o + (uint32_t)i] = (uint16_t)(v[i] >> 16); }
    } else for (int i = 0; i < n; i++) {
        uint32_t x, y, v;
        if (csm) { x = F(texclut, 6, 6) * 16 + i; y = F(texclut, 12, 10); v = px_rd(CT16, cbp, F(texclut, 0, 6), x, y); }
        else {
            if (n == 256) { x = (i & 7) | ((i & 0x10) >> 1); y = ((i >> 3) & 1) | ((i >> 5) << 1); }
            else { x = i & 7; y = i >> 3; }
            v = px_rd(cpsm == 2 ? (F(t, 51, 4) == CT16S ? CT16S : CT16) : CT32, cbp, 1, x, y);
        }
        if (cpsm == 2) nc[(n == 16 ? csa * 16 : 0) + i & 511] = (uint16_t)v;
        else {
            int o = (n == 16 ? (csa & 15) * 16 : 0) + i;
            nc[o & 255] = (uint16_t)v; nc[256 + (o & 255)] = (uint16_t)(v >> 16);
        }
    }
    if (ct) { ct1 = k_now_ns(); cl_ns[2] += ct1 - ct; ct = ct1; }
    if (chke) {                                              /* CON_TXCHECK: the kept palette against the one just read */
        int bad = 0; for (uint32_t m = cmask; m; m &= m - 1) { int k = __builtin_ctz(m); if (memcmp(ce->d + 16 * k, nc + 16 * k, 32) || ce->bh[k] != cl_bank(nc + 16 * k)) bad = 1; }
        if (bad) { txf_bad++; if (txf_bad < 10) fprintf(stderr, "[txfast] kept palette differs: cbp %x cpsm %u n %d csa %u\n", cbp, cpsm, n, csa); } else txf_ok++;
    } else if (ce) {
        ce->key = ckey; cl_key[(ce - cl_e) >> 2][(ce - cl_e) & 3] = ckey;
        for (uint32_t m = cmask; m; m &= m - 1) { int k = __builtin_ctz(m); memcpy(ce->d + 16 * k, nc + 16 * k, 32); ce->bh[k] = cl_bank(nc + 16 * k); }
    }
    if (defer) {
        if (!memcmp(nc, clut, sizeof nc)) { if (ct) { cl_n++; cl_same++; } return; }   /* unchanged: no flush, no state change */
        if (gpu_batch_uses_clut()) gpu_flush();                                        /* only a palettized batch depends on it */
    }
    memcpy(clut, nc, sizeof nc);
    for (uint32_t m = cmask; m; m &= m - 1) { int k = __builtin_ctz(m); clut_bh[k] = cl_bank(clut + 16 * k); }
    clut_hash = cl_comb(); st_gen++;
    if (ct) { cl_ns[3] += k_now_ns() - ct; cl_n++; cl_same += clut_hash == oldh; }
}

/* ---------------- transfers ---------------- */
static int trx_dir = 3, trx_x, trx_y;
static uint8_t trx_buf[8]; static int trx_bn;           /* PSMCT24 leftovers */

/* transfer parameters, latched at TRXDIR */
static uint32_t tx_dbp, tx_dbw, tx_dpsm, tx_rrw, tx_rrh, tx_dx, tx_dy;
/* Upload tags. The game streams its textures through one small area of GS memory, so a texture there is written
   again before every use and the texture cache had to hash it to see it was the same. A transfer is tagged by what
   its data is: for parts read in place from RAM unchanged since before they were queued (gs_img_ref: gif.c) their
   address and age, for copied parts (small) a hash of the words. The tag goes on the blocks the transfer covers
   whole; anything else that writes a block clears it (vg_mark, blk_set_gpu). Equal tags over a texture's blocks mean
   equal contents: no hash. CON_NOUPTAG=1: off. */
const uint8_t *gs_img_rec, *gs_img_end;                /* the queue record being read in place, while it holds its pages itself */
int gs_img_ref; uint32_t gs_img_stamp, gs_img_cap;     /* set by gif.c around data read in place: its pages' last write, the capture's vblank */
static uint32_t tag_save[16384], trx_tag; static int trx_first, trx_saved; static uint8_t clr_code = 3; static uint64_t trx_tag_left;
static unsigned long n_tagged, tag_why[6];
static unsigned long tag_own;                              /* blocks written out because they got a tag of their own */
static inline void tag_put(uint32_t b, uint32_t v) {
    if (blk_lu[b] != LU_NONE) { lu_swizzle_blk(b); tag_own++; }
    blk_tag[b] = v;
}
/* What an upload tag stands for, to know a texture again at another address (gs_gpu.inc txv_moved): rel = the same tag without the
   address the data went to, dbp = that address, seq = how many uploads came before. 4096 sets of 4, the oldest goes.
   up_ep: when something was last uploaded to an address (vepoch). */
typedef struct { uint32_t tag, rel, seq, dbp; } UpInf;
static UpInf up_inf[4096][4]; static uint32_t up_seq, trx_rel; static uint32_t vepoch;
/* The uses of an address: the uploads to it since the last draw with it are of the texture drawn next; older ones there are of an
   earlier texture (up_gs: the first upload of the present use, up_used: drawn with since, up_bw: another width is another texture) */
/* ... and all of a use's uploads in one number (h: what each brought and where, without the address): the same number means the same
   picture, without a look at its blocks (gs_gpu.inc txu_find), as long as none of them was taken since: each upload is a node
   (last, prev), with its entry in the queue of pending uploads, whose count of blocks tells, and the blocks it wrote in part
   (loose), whose tags tell. bad: something in it could not be followed. */
typedef struct { uint64_t h; uint32_t last, gs, ep, vg0; uint8_t used, bw, bad; } UpUse;      /* (one cache line per address) */
static UpUse up_u[16384] __attribute__((aligned(32)));
#define UN_N 4096u
#define UL_N 8192u
static struct { uint32_t prev, lu, l0, nl; } up_nd[UN_N]; static uint32_t un_h = 1;
static struct { uint32_t b, tag; } up_lo[UL_N]; static uint32_t ul_h, ul_s;        /* ul_s: where the present upload's begin */
static unsigned long txu_n[12];
static void up_loose(uint32_t b, uint32_t tag) { up_lo[ul_h & (UL_N - 1)].b = b; up_lo[ul_h++ & (UL_N - 1)].tag = tag; }
static void up_begin(uint32_t dbp, uint32_t dbw) {
    UpUse *u = &up_u[dbp & 16383]; if (!u->used && u->bw == dbw && u->last) return;
    u->used = 0; u->bw = (uint8_t)dbw; u->gs = up_seq + 1; u->h = 0x9E3779B97F4A7C15ull ^ dbw; u->last = 0; u->bad = 0; u->vg0 = vepoch;
}
/* an upload finished: lu, its place in the queue of pending ones (~0: written directly); its loose blocks from ul_s on */
static void up_add(uint32_t dbp, uint32_t rel, uint32_t lu, int ok) {
    UpUse *u = &up_u[dbp & 16383]; uint32_t nl = ul_h - ul_s;
    if (!ok || nl > 256) u->bad = 1;
    if (nl && u->last && un_h - u->last < UN_N && up_nd[u->last & (UN_N - 1)].nl && !u->bad) {       /* a block two pieces meet in: the later one has it */
        uint32_t p0 = up_nd[u->last & (UN_N - 1)].l0, pn = up_nd[u->last & (UN_N - 1)].nl;
        if (ul_h - p0 < UL_N) for (uint32_t i = 0; i < pn; i++) for (uint32_t k = ul_s; k != ul_h; k++) if (up_lo[(p0 + i) & (UL_N - 1)].b == up_lo[k & (UL_N - 1)].b) up_lo[(p0 + i) & (UL_N - 1)].b = ~0u;
    }
    u->h = (u->h ^ rel) * 0x100000001B3ull; u->h ^= u->h >> 29;
    up_nd[un_h & (UN_N - 1)].prev = u->last; up_nd[un_h & (UN_N - 1)].lu = lu; up_nd[un_h & (UN_N - 1)].l0 = ul_s; up_nd[un_h & (UN_N - 1)].nl = nl;
    u->last = un_h++; if (!un_h) un_h = 1; ul_s = ul_h;
}
static uint64_t up_hash(uint32_t dbp);
static inline int up_mine(const UpInf *u, uint32_t dbp) { return u && u->dbp == dbp && u->seq >= up_u[dbp & 16383].gs; }
static uint32_t up_cov[4096][4];                         /* a partly written block, for the check: its written columns (a quarter of its rows, the same bytes in every format): first << 8 | last << 24 | 1; 0: all, or not known */
static void up_note_(uint32_t tag, uint32_t dbp, uint32_t rel, uint32_t cov) {
    UpInf *u = up_inf[(tag * 0x9E3779B1u) >> 20], *v = u;
    for (int i = 0; i < 4; i++) { if (u[i].tag == tag) { v = &u[i]; break; } if (u[i].seq < v->seq) v = &u[i]; }
    up_cov[(tag * 0x9E3779B1u) >> 20][v - u] = cov;
    v->tag = tag; v->rel = rel | 1; v->dbp = dbp; v->seq = ++up_seq; up_u[dbp & 16383].ep = vepoch;
}
static struct { uint32_t dbp, dbw, psm, x, y, w, h, tag, seq; } up_log[4096]; static uint32_t up_ln;   /* CON_TXVERCHECK */
static void up_logit(uint32_t tag) { uint32_t i = up_ln++ & 4095; up_log[i].dbp = tx_dbp; up_log[i].dbw = tx_dbw; up_log[i].psm = tx_dpsm; up_log[i].x = tx_dx; up_log[i].y = tx_dy; up_log[i].w = tx_rrw; up_log[i].h = tx_rrh; up_log[i].tag = tag; up_log[i].seq = up_seq; }
static int txv_chk;
static void up_note(uint32_t tag, uint32_t dbp) { up_note_(tag, dbp, trx_rel, 0); }
static const UpInf *up_find(uint32_t tag) {
    const UpInf *u = up_inf[(tag * 0x9E3779B1u) >> 20]; if (!tag) return NULL;
    for (int i = 0; i < 4; i++) if (u[i].tag == tag) return &u[i];
    return NULL;
}
static uint32_t blk_bytes_tag(uint32_t b) {                  /* a tag from the block's bytes in gs_vram */
    const uint32_t *w = (const uint32_t *)gs_vram + (size_t)b * 64; uint32_t t = 2166136261u;
    for (int i = 0; i < 64; i++) t = (t ^ w[i]) * 16777619u;
    return t | 1;
}
/* A block an upload wrote in part: its bytes make the tag, with where they went. What it is of: this upload, and the one before it if that
   went to the same address too (two pieces meet in the block); what else is in it is left over, as whole blocks can be (txv_moved). */
static uint32_t blk_part_tag(uint32_t b, uint32_t dbp, uint32_t cov) {
    static int on = -1; if (on < 0) on = !getenv("CON_NOUPPART");
    uint32_t t = blk_bytes_tag(b), o = tag_of(b); const UpInf *u = up_find(o); if (!on || !u) return t;
    if ((up_mine(u, dbp) || u->rel == (trx_rel | 1)) && u->dbp == dbp && o == (((t ^ dbp) * 16777619u ^ u->rel) * 16777619u | 1)) {   /* the same bytes again */
        up_note_(o, dbp, u->rel, up_cov[u - up_inf[0] >> 2][u - up_inf[0] & 3]); return o; }
    uint32_t rel = trx_rel; if (up_mine(u, dbp)) { rel = ((rel ^ u->rel) * 16777619u ^ u->rel >> 15) * 16777619u; cov = 0; }
    rel |= 1; t = ((t ^ dbp) * 16777619u ^ rel) * 16777619u | 1; up_note_(t, dbp, rel, cov);
    return t;
}
/* the same for a block that stays pending: from the tag of what lies below (o) and the upload's (tg) */
static uint32_t blk_part_tag2(uint32_t o, uint32_t tg, uint32_t dbp, uint32_t cov) {
    const UpInf *u = up_find(o); uint32_t rel = trx_rel;
    if (u && u->dbp == dbp && u->rel == (rel | 1)) { up_note_(o, dbp, u->rel, up_cov[u - up_inf[0] >> 2][u - up_inf[0] & 3]); return o; }    /* the same upload again over itself */
    if (up_mine(u, dbp)) { rel = ((rel ^ u->rel) * 16777619u ^ u->rel >> 15) * 16777619u; cov = 0; }
    rel |= 1; uint32_t t = (((o ^ tg) * 16777619u ^ o >> 13) * 16777619u ^ tg >> 7) * 16777619u | 1; up_note_(t, dbp, rel, cov);
    return t;
}
/* the tag of a finished transfer; one that could not be tagged by its data gets a tag no other has: it still says where its blocks come from */
static uint32_t trx_tagv(void) {
    if (trx_tag && !trx_tag_left) return trx_tag;
    static int on = -1; if (on < 0) on = !getenv("CON_NOUPPART") && !getenv("CON_NOUPTAG"); if (!on) return 0;
    static uint32_t n; uint32_t h = (++n ^ 0x5bd1e995u) * 0x85EBCA6Bu; h = (h ^ h >> 13) * 0xC2B2AE35u; h ^= h >> 16; trx_rel = h * 3; return h | 1;
}
static int trx_blk(int f, int *bw, int *bh) {               /* block size in pixels; 0: not tagged */
    *bw = *bh = 8;
    if (f == CT16 || f == CT16S) *bw = 16; else if (f == T8) *bw = *bh = 16; else if (f == T4) { *bw = 32; *bh = 16; } else if (f != CT32 && f != CT24) return 0;
    return 1;
}
static void trx_tag_first(void) {
    static int on = -1; if (on < 0) on = !getenv("CON_NOUPTAG");
    {                                        /* the first: the layout */
        int bw, bh, f = tx_dpsm & 63; trx_tag = 0; trx_first = 0;
        if (!on || !trx_blk(f, &bw, &bh) || !tx_rrw || !tx_rrh) { tag_why[2]++; return; }
        uint32_t bits = f == T4 ? 4 : f == T8 ? 8 : f == CT16 || f == CT16S ? 16 : f == CT24 ? 24 : 32;
        trx_tag_left = ((uint64_t)tx_rrw * tx_rrh * bits + 63) / 64;
        uint32_t h = 2166136261u, v[7] = { tx_dbp, tx_dbw, tx_dpsm, tx_dx, tx_dy, tx_rrw, tx_rrh };
        for (int i = 0; i < 7; i++) h = (h ^ v[i]) * 16777619u;
        trx_tag = h | 1;
        h = 2166136261u; for (int i = 1; i < 7; i++) h = (h ^ v[i]) * 16777619u;
        trx_rel = h;
    }
}
static void trx_tag_data(const void *d, int n) { WS(19);          /* each piece of a host -> local transfer's data */
    if (trx_first) trx_tag_first();
    if (!trx_tag) return;
    uint64_t k = (uint64_t)n < trx_tag_left ? (uint64_t)n : trx_tag_left; trx_tag_left -= k;
    uint32_t h = trx_tag, rl = trx_rel, ha, hb; extern int sn_hash(const void *d, uint32_t k, uint32_t *a, uint32_t *b);
    if (gs_img_ref && k <= 2048 && sn_hash(d, (uint32_t)k, &ha, &hb)) { rl = ((rl ^ ha) * 16777619u ^ hb ^ (uint32_t)k) * 16777619u; h = ((h ^ ha) * 16777619u ^ hb ^ (uint32_t)k) * 16777619u; tag_why[5]++; }   /* a kept copy: by contents, as a copied piece */
    else if (gs_img_ref && gs_img_stamp < gs_img_cap) { uint32_t v[4] = { (uint32_t)(uintptr_t)d, (uint32_t)((uint64_t)(uintptr_t)d >> 32), gs_img_stamp, (uint32_t)k };
        for (int i = 0; i < 4; i++) { h = (h ^ v[i]) * 16777619u; rl = (rl ^ v[i]) * 16777619u; } tag_why[5]++; }
    else if (!gs_img_ref && k <= 2048) { const uint32_t *w = d; uint32_t a = 0x9E3779B9u, b = 0x7F4A7C15u;   /* copied: up to 16 KB */
        for (uint64_t i = 0; i < 2 * k; i += 2) { a = (a ^ w[i]) * 0x01000193u; b = (b ^ w[i + 1]) * 0x01000193u; }
        h = ((h ^ a) * 16777619u ^ b ^ (uint32_t)k) * 16777619u; rl = ((rl ^ a) * 16777619u ^ b ^ (uint32_t)k) * 16777619u; tag_why[0]++; }
    else { trx_tag = 0; tag_why[gs_img_ref ? 1 : 3]++; return; }
    trx_tag = h | 1; trx_rel = rl;
}
/* the span's blocks beside the rect keep their tags: saved at the start (trx_mark_start), put back at the end; those written by something else meanwhile have a new one */
static void trx_save_upd(void) { if (trx_saved && trx_b1 >= trx_b0 && trx_b1 < 16384) for (uint32_t b = trx_b0; b <= trx_b1; b++) if (blk_clr[b] != 1) tag_save[b] = blk_tag[b]; }
static void trx_save_back(void) { if (trx_saved) for (uint32_t b = trx_b0; b <= trx_b1; b++) if (blk_lu[b] == LU_NONE) blk_tag[b] = tag_save[b]; }
static void trx_done(void) { WS(20);
    trx_save_upd();
    trx_dir = 3; if (gs_gpu) { clr_code = 2; gpu_vram_written(trx_b0, trx_b1); clr_code = 3; }
    int bw, bh, f = tx_dpsm & 63;
    if (gs_gpu && trx_blk(f, &bw, &bh) && trx_b1 >= trx_b0 && trx_b1 < 16384) {   /* the rect's blocks get the tag (or none), the rest of the span its old ones */
        uint32_t tg = trx_tagv(); up_begin(tx_dbp, tx_dbw);
        trx_save_back();
        uint32_t x0 = tx_dx & ~(uint32_t)(bw - 1), y0 = tx_dy & ~(uint32_t)(bh - 1), x1 = tx_dx + tx_rrw, y1 = tx_dy + tx_rrh;
        for (uint32_t y = y0; y < y1; y += bh) for (uint32_t x = x0; x < x1; x += bw) {
            uint32_t b = blk_of(f, tx_dbp, tx_dbw, x & 2047, y & 2047) & 16383, t = tg;
            if (tg && (x < tx_dx || y < tx_dy || x + bw > x1 || y + bh > y1)) {   /* partly written: the rest is older data, so its bytes */
                uint32_t q0 = y < tx_dy ? tx_dy - y : 0, q1 = y + bh > y1 ? y1 - y - 1 : (uint32_t)bh - 1;
                t = blk_part_tag(b, tx_dbp, 1 | q0 * 4 / bh << 8 | q1 * 4 / bh << 24); }
            tag_put(b, t); up_loose(b, t); }
        n_tagged += tg != 0; if (tg) up_note(tg, tx_dbp); if (txv_chk) up_logit(tg);
        up_add(tx_dbp, trx_rel, ~0u, tg != 0);
    }
    trx_tag = 0; trx_saved = 0;
}

/* ---------------- lazy texture uploads ----------------
 * Whole-block host->local transfers (CT32, CT16, CT16S, T8, T4) are recorded instead of swizzled into gs_vram:
 *   - in-place RAM pieces (gs_img_ref) keep their ee_infl page lock until materialized or overwritten;
 *   - copied pieces (GSW_GIF) are copied into a small ring (lu_buf).
 * Each VRAM block holds at most one pending owner (blk_lu[b]). Overwriting a block drops its old owner's ref;
 * when an entry's refs hit 0 it is freed immediately (no swizzle). Any reader or non-whole-block writer calls
 * lu_materialize(b0, b1). tc_get checks upload tags first, so unchanged re-uploaded textures never swizzle.
 * CON_NOLAZY=1: off. CON_LUCHECK=1: mirror writes to a 4 MB reference VRAM and compare every materialized block. */
#define LU_MAX_PIECES 4096u
#define LU_PMASK (LU_MAX_PIECES - 1u)
extern void gs_infl_add(const void *p, size_t bytes, int d);
extern int gs_infl_same(const void *a, const void *b);
extern int gs_infl_hits_bm(const void *p, size_t bytes, const uint32_t *bm);
typedef struct { const uint8_t *ptr; uint32_t byte_off, byte_len, is_ref; } LuPiece;
static LuPiece lu_pieces[LU_MAX_PIECES];
static uint32_t lu_head, lu_tail, lu_pc_head, lu_pc_tail;
static uint8_t *lu_buf; static uint64_t lu_buf_sz, lu_buf_mask, lu_buf_w, lu_buf_r;
static int lu_inited, lu_off, lu_cur_active;
static uint64_t lu_cur_bytes, lu_cur_total;
static uint32_t *lu_ref_vram;
static int lu_ref_dir = 3, lu_ref_x, lu_ref_y, lu_ref_bn; static uint8_t lu_ref_buf[8];
static uint32_t lu_ref_dbp, lu_ref_dbw, lu_ref_dpsm, lu_ref_rrw, lu_ref_rrh, lu_ref_dx, lu_ref_dy;
static unsigned long lu_st_def_tx, lu_st_eager_tx, lu_st_drop_blk, lu_st_mat_blk, lu_st_evict_blk, lu_st_rel_tx, lu_st_chk_bad, lu_st_chk_ok;
static uint64_t lu_st_def_kb, lu_st_eager_kb, lu_st_copy_kb, lu_st_ref_kb, lu_st_rec_ns, lu_st_mat_ns, lu_st_peak_buf, lu_st_peak_tab;
static uint64_t lu_why_ns[8]; static unsigned long lu_why_blk[8];
static void gs_image_carry(const uint64_t *d, int n);

/* read side: a texture fetch of a pending block is served from the recorded source, not from gs_vram:
   the within-block VRAM index maps back to the uploaded source's (row, col) through these inverse tables */
static uint16_t inv32[64], inv16[128], inv8[256], inv4[512];
static uint8_t ib32[32], ib16[32], ib16s[32];              /* a block's place in its page: x | y << 4 */
static void lu_build_inv(void) {
    for (int y = 0; y < 4; y++) for (int x = 0; x < 8; x++) ib32[bt32[y][x]] = (uint8_t)(x | y << 4);
    for (int y = 0; y < 8; y++) for (int x = 0; x < 4; x++) ib16[bt16[y][x]] = ib16s[bt16s[y][x]] = (uint8_t)(x | y << 4);
    for (int y = 0; y < 8; y++) for (int x = 0; x < 4; x++) ib16s[bt16s[y][x]] = (uint8_t)(x | y << 4);
    for (int y = 0; y < 8; y++) for (int x = 0; x < 8; x++) inv32[ct32[y][x]] = (uint16_t)(y * 8 + x);
    for (int y = 0; y < 8; y++) for (int x = 0; x < 16; x++) inv16[ct16[y][x]] = (uint16_t)(y * 16 + x);
    for (int y = 0; y < 16; y++) for (int x = 0; x < 16; x++) inv8[ct8[y][x]] = (uint16_t)(y * 16 + x);
    for (int y = 0; y < 16; y++) for (int x = 0; x < 32; x++) inv4[ct4[y][x]] = (uint16_t)(y * 32 + x);
}

static void lu_init(void) {
    if (lu_inited) return;
    lu_inited = 1;
    lu_build_inv();
    lu_off = getenv("CON_NOLAZY") != NULL;
    lu_chk = getenv("CON_LUCHECK") != NULL;
    if (lu_chk && !lu_ref_vram) lu_ref_vram = calloc(1, sizeof gs_vram);
    if (!lu_off) {
#ifdef __vita__
        size_t mb = getenv("CON_LUBUF") ? (size_t)atoi(getenv("CON_LUBUF")) : 2;
#else
        size_t mb = getenv("CON_LUBUF") ? (size_t)atoi(getenv("CON_LUBUF")) : 8;
#endif
        size_t sz = 1u << 20;
        while (sz < (mb << 20) && sz < (32u << 20)) sz <<= 1;
        lu_buf = malloc(sz);
        if (lu_buf) { lu_buf_sz = sz; lu_buf_mask = sz - 1; }
        else { lu_off = 1; fprintf(stderr, "[lazyup] out of memory for %u KB buffer: off\n", (unsigned)(sz >> 10)); }
    }
}
static void lu_ref_px_wr_to(uint32_t *vr, int psm, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y, uint32_t v) {
    uint8_t *v8 = (uint8_t *)vr; uint16_t *v16 = (uint16_t *)vr; uint32_t *w;
    switch (psm) {
    case CT32: vr[a32(bp, bw, x, y, 0)] = v; return;
    case Z32: vr[a32(bp, bw, x, y, 1)] = v; return;
    case CT24: w = &vr[a32(bp, bw, x, y, 0)]; *w = (*w & 0xff000000u) | (v & 0xffffff); return;
    case Z24: w = &vr[a32(bp, bw, x, y, 1)]; *w = (*w & 0xff000000u) | (v & 0xffffff); return;
    case CT16: v16[a16(bp, bw, x, y, 0, 0)] = (uint16_t)v; return;
    case CT16S: v16[a16(bp, bw, x, y, 1, 0)] = (uint16_t)v; return;
    case Z16: v16[a16(bp, bw, x, y, 0, 1)] = (uint16_t)v; return;
    case Z16S: v16[a16(bp, bw, x, y, 1, 1)] = (uint16_t)v; return;
    case T8: v8[a8(bp, bw, x, y)] = (uint8_t)v; return;
    case T4: { uint32_t n = a4(bp, bw, x, y); uint8_t *b = &v8[n >> 1];
               *b = (n & 1) ? (uint8_t)((*b & 0x0f) | (v << 4)) : (uint8_t)((*b & 0xf0) | (v & 15)); return; }
    case T8H: w = &vr[a32(bp, bw, x, y, 0)]; *w = (*w & 0x00ffffffu) | (v << 24); return;
    case T4HL: w = &vr[a32(bp, bw, x, y, 0)]; *w = (*w & 0xf0ffffffu) | ((v & 15) << 24); return;
    case T4HH: w = &vr[a32(bp, bw, x, y, 0)]; *w = (*w & 0x0fffffffu) | ((v & 15) << 28); return;
    }
    vr[a32(bp, bw, x, y, 0)] = v;
}
static void lu_ref_px_wr(int psm, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y, uint32_t v) {
    if (lu_ref_vram) lu_ref_px_wr_to(lu_ref_vram, psm, bp, bw, x, y, v);
}
static void lu_ref_trx_px(uint32_t v) {
    if (lu_ref_y >= (int)lu_ref_rrh) return;
    lu_ref_px_wr(lu_ref_dpsm, lu_ref_dbp, lu_ref_dbw, (lu_ref_dx + lu_ref_x) & 2047, (lu_ref_dy + lu_ref_y) & 2047, v);
    if (++lu_ref_x >= (int)lu_ref_rrw) { lu_ref_x = 0; if (++lu_ref_y >= (int)lu_ref_rrh) lu_ref_dir = 3; }
}
static void lu_ref_hwreg(uint64_t d) {
    if (!lu_ref_vram || lu_ref_dir != 0) return;
    switch (lu_ref_dpsm) {
    case CT32: case Z32: lu_ref_trx_px((uint32_t)d); lu_ref_trx_px((uint32_t)(d >> 32)); break;
    case CT24: case Z24:
        for (int i = 0; i < 8; i++) { lu_ref_buf[lu_ref_bn++] = (uint8_t)(d >> (8 * i));
            if (lu_ref_bn == 3) { lu_ref_trx_px(lu_ref_buf[0] | lu_ref_buf[1] << 8 | (uint32_t)lu_ref_buf[2] << 16); lu_ref_bn = 0; } }
        break;
    case CT16: case CT16S: case Z16: case Z16S: for (int i = 0; i < 4; i++) lu_ref_trx_px((uint16_t)(d >> (16 * i))); break;
    case T8: case T8H: for (int i = 0; i < 8; i++) lu_ref_trx_px((uint8_t)(d >> (8 * i))); break;
    case T4: case T4HL: case T4HH: for (int i = 0; i < 16; i++) lu_ref_trx_px((uint32_t)(d >> (4 * i)) & 15); break;
    default: lu_ref_trx_px((uint32_t)d); lu_ref_trx_px((uint32_t)(d >> 32)); break;
    }
}
static void lu_ref_image(const uint64_t *d, int n) { for (int i = 0; i < n && lu_ref_dir == 0; i++) lu_ref_hwreg(d[i]); }
/* CON_LUCHECK: a bad block's pieces: where each came from and whether its bytes are still those recorded */
static uint32_t lu_ph[LU_MAX_PIECES];
static uint32_t lu_hash(const uint8_t *p, uint32_t n) { const uint32_t *w = (const uint32_t *)p; uint32_t h = 2166136261u; for (uint32_t i = 0; i < n / 4; i++) h = (h ^ w[i]) * 16777619u; return h; }
static uint32_t lu_blk_of(int f, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y);
static void lu_diag(const LuEntry *e) {
    extern void gs_ref_where(const void *p, size_t n, char *out, size_t cap);
    static uint32_t last = ~0u; static int cnt; if (last == e->p0 + e->np * 7919u || cnt >= 12) return; last = e->p0 + e->np * 7919u; cnt++;
    fprintf(stderr, "[lucheck] pieces of that upload (%u, refs %u):\n", e->np, e->refs);
    for (uint32_t k = 0; k < e->np; k++) { const LuPiece *p = &lu_pieces[(e->p0 + k) & LU_PMASK]; char s[160]; gs_ref_where(p->ptr, p->byte_len, s, sizeof s);
        fprintf(stderr, "[lucheck]   at %u, %u bytes, ref %u, %s: %s\n", p->byte_off, p->byte_len, p->is_ref, s, lu_hash(p->ptr, p->byte_len) == lu_ph[(e->p0 + k) & LU_PMASK] ? "same bytes as recorded" : "BYTES CHANGED"); }
}
/* The reference memory gets an upload as its pieces arrive; an older upload under it, written out before the newer one is
   complete, then differs from it rightly. Such a block is redone pixel by pixel from its recorded bytes and compared
   with that; its pieces must also still hold the bytes recorded. 0: not under an incomplete upload, 1: right, -1: wrong */
static int lu_flushing; static LuEntry lu_flush_e; static unsigned long lu_st_under;
static int lu_under(const LuEntry *e, uint32_t b, uint32_t bx, uint32_t by) {
    const LuEntry *c = lu_cur_active ? &lu_tab[lu_head & LU_MASK] : lu_flushing ? &lu_flush_e : NULL; int in = 0;
    if (!c || c == e) return 0;
    for (uint32_t y = c->dy; y < c->dy + tx_rrh && !in; y += c->bh) for (uint32_t x = c->dx; x < c->dx + c->rrw; x += c->bw) if (lu_blk_of((int)c->dpsm, c->dbp, c->dbw, x, y) == b) { in = 1; break; }
    if (!in) return 0;
    static uint32_t *sv; if (!sv && !(sv = calloc(1, sizeof gs_vram))) return 0;
    for (uint32_t k = 0; k < e->np; k++) { const LuPiece *p = &lu_pieces[(e->p0 + k) & LU_PMASK]; if (lu_hash(p->ptr, p->byte_len) != lu_ph[(e->p0 + k) & LU_PMASK]) return -1; }
    int bpp = e->dpsm == T4 ? 4 : e->dpsm == T8 ? 8 : e->dpsm == CT32 ? 32 : 16;
    for (uint32_t y = 0; y < e->bh; y++) for (uint32_t x = 0; x < e->bw; x++) {
        uint64_t bit = ((uint64_t)(by + y) * e->rrw + (bx + x)) * (uint32_t)bpp; uint32_t off = (uint32_t)(bit >> 3), v = 0; int got = 0;
        for (uint32_t k = 0; k < e->np; k++) { const LuPiece *p = &lu_pieces[(e->p0 + k) & LU_PMASK]; if (off >= p->byte_off && off < p->byte_off + p->byte_len) { memcpy(&v, p->ptr + off - p->byte_off, bpp < 8 ? 1 : bpp / 8); got = 1; break; } }
        if (!got) return -1;
        if (bpp == 4) v = (v >> (bit & 4)) & 15;
        lu_ref_px_wr_to(sv, (int)e->dpsm, e->dbp, e->dbw, e->dx + bx + x, e->dy + by + y, v); }
    if (memcmp(sv + (b << 6), gs_vram + (b << 6), 256)) return -1;
    lu_st_under++; return 1;
}
extern void gs_infl_sub(const void *p, size_t bytes); extern int gs_infl_ram(const void *p, size_t bytes);
#include "fx_src.h"
extern int sn_hash(const void *d, uint32_t k, uint32_t *a, uint32_t *b);
#include "gs_par.inc"
#include "gs_fx.inc"
static void lu_release_refs(LuEntry *e) {                  /* (one barrier for all its pieces) */
    if (e->g) { fx_release(e); return; }
    __atomic_thread_fence(__ATOMIC_RELEASE);
    for (uint32_t k = 0; k < e->np; k++) {
        LuPiece *p = &lu_pieces[(e->p0 + k) & LU_PMASK];
        if (p->is_ref) { gs_infl_sub(p->ptr, p->byte_len); p->is_ref = 0; }
    }
}
static void lu_trim_tail(void) {
    while (lu_tail != lu_head && !lu_tab[lu_tail & LU_MASK].refs) lu_tail++;
    if (lu_tail != lu_head) {
        LuEntry *t = &lu_tab[lu_tail & LU_MASK];
        lu_buf_r = t->buf_start; lu_pc_tail = t->p0;
    } else if (lu_cur_active) {
        LuEntry *c = &lu_tab[lu_head & LU_MASK];
        lu_buf_r = c->buf_start; lu_pc_tail = c->p0;
    } else {
        lu_buf_r = lu_buf_w; lu_pc_tail = lu_pc_head;
    }
}
static uint32_t lu_blk_of(int f, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y) {
    switch (f) {
    case CT32: return (bp + (y & ~31u) * bw + ((x >> 1) & ~31u) + bt32[(y >> 3) & 3][(x >> 3) & 7]) & 0x3fff;
    case CT16: return (bp + ((y >> 1) & ~31u) * bw + ((x >> 1) & ~31u) + bt16[(y >> 3) & 7][(x >> 4) & 3]) & 0x3fff;
    case CT16S: return (bp + ((y >> 1) & ~31u) * bw + ((x >> 1) & ~31u) + bt16s[(y >> 3) & 7][(x >> 4) & 3]) & 0x3fff;
    case T8: return (bp + ((y >> 1) & ~31u) * (bw >> 1) + ((x >> 2) & ~31u) + bt32[(y >> 4) & 3][(x >> 4) & 7]) & 0x3fff;
    case T4: return (bp + ((y >> 2) & ~31u) * (bw >> 1) + ((x >> 2) & ~31u) + bt16[(y >> 4) & 7][(x >> 5) & 3]) & 0x3fff;
    }
    return 0;
}
static const uint8_t *lu_get_row(const LuEntry *e, uint32_t byte_off, uint32_t len, uint32_t *hint, uint8_t tmp[32]);
static int lu_clut_rows(uint32_t cbp, int n, uint32_t *out) {
    static int on = -1; if (on < 0) on = !getenv("CON_NOCLUTLU"); if (!on || lu_cur_active || cbp + 4 > 16384) return 0;
    uint32_t s = blk_lu[cbp]; if (s >= LU_MAX) return 0;                     /* a palette's 16 x 16 pixels: the page's first four blocks */
    if (n == 256 && (blk_lu[cbp + 1] != s || blk_lu[cbp + 2] != s || blk_lu[cbp + 3] != s)) return 0;
    const LuEntry *e = &lu_tab[s]; if (e->dpsm != CT32 || e->dbp != cbp || e->dx || e->dy || e->g) return 0;
    uint32_t hint = 0; uint8_t tmp[32];
    for (int i = 0; i < n; i += 8) { uint32_t x = n == 256 ? (uint32_t)(i & 0x10) >> 1 : 0, y = n == 256 ? (uint32_t)(((i >> 3) & 1) | ((i >> 5) << 1)) : (uint32_t)i >> 3;
        memcpy(out + i, lu_get_row(e, y * e->stride + x * 4, 32, &hint, tmp), 32); }
    return 1;
}
static int lu_eligible(void) {
    if (!gs_gpu || lu_off || !lu_buf) return 0;
    int f = tx_dpsm & 63, bw, bh;
    if (f != CT32 && f != CT16 && f != CT16S && f != T8 && f != T4) return 0;
    if (!trx_blk(f, &bw, &bh) || !tx_rrw || !tx_rrh || !tx_dbw) return 0;
    if ((f == T8 || f == T4) && (tx_dbw < 2 || (tx_dbw & 1))) return 0;
    if (tx_dx + tx_rrw > 2048 || tx_dy + tx_rrh > 2048 || tx_dx + tx_rrw > tx_dbw * 64) return 0;
    { int p8 = f == T8 || f == T4; uint32_t py = f == CT32 ? 5 : f == T4 ? 7 : 6;      /* past 4 MB from its base: more than one place for a block */
      if ((((tx_dy + tx_rrh - 1) >> py) * (p8 ? tx_dbw >> 1 : tx_dbw) + ((tx_dx + tx_rrw - 1) >> (p8 ? 7 : 6)) + 1) * 32 > 16384) return 0; }
    if ((tx_dx | tx_rrw) & (bw - 1)) return 0;
    if (tx_dy & (bh - 1)) return 0;
    if ((tx_rrh & (bh - 1)) && (!upt_on || tx_rrh < (uint32_t)bh)) return 0;
    uint32_t bpp = f == T4 ? 4 : f == T8 ? 8 : f == CT32 ? 32 : 16;
    uint64_t total = (uint64_t)tx_rrw * tx_rrh * bpp / 8;
    if (!total || total > (4u << 20)) return 0;
    return 1;
}
static const uint8_t *lu_get_row(const LuEntry *e, uint32_t byte_off, uint32_t len, uint32_t *hint, uint8_t tmp[32]) {
    if (e->g) return fx_row(e->g, byte_off, len, tmp);
    uint32_t i = *hint;
    for (uint32_t tries = 0; tries < e->np; tries++) {
        if (i >= e->np) i = 0;
        const LuPiece *p = &lu_pieces[(e->p0 + i) & LU_PMASK];
        if (byte_off >= p->byte_off && byte_off < p->byte_off + p->byte_len) {
            uint32_t in = byte_off - p->byte_off;
            *hint = i;
            if (in + len <= p->byte_len) return p->ptr + in;
            uint32_t got = 0;
            while (got < len && i < e->np) {
                const LuPiece *q = &lu_pieces[(e->p0 + i) & LU_PMASK];
                uint32_t qin = (byte_off + got) - q->byte_off;
                uint32_t k = q->byte_len - qin; if (k > len - got) k = len - got;
                memcpy(tmp + got, q->ptr + qin, k);
                got += k; i++;
            }
            return tmp;
        }
        i = byte_off >= p->byte_off + p->byte_len ? i + 1 : 0;
    }
    memset(tmp, 0, len);
    return tmp;
}
static void lu_materialize(uint32_t b0, uint32_t b1);
static unsigned long lu_st_edrop;
static void lu_un_drop(uint32_t b) {                       /* what lies below a part block is no longer wanted */
    uint32_t u = blk_un[b]; if (u == LU_NONE) return;
    blk_un[b] = LU_NONE; if (!--lu_tab[u].refs) lu_release_refs(&lu_tab[u]);
}
static void lu_drop_blk(uint32_t b) {
    uint16_t slot = blk_lu[b];
    if (slot == LU_NONE) return;
    LuEntry *oe = &lu_tab[slot & LU_MASK]; if (slot & LU_PART) lu_un_drop(b);
    blk_lu[b] = LU_NONE; blk_tag[b] = 0; vg_blk[b] = oe->vg;     /* (its new ones: vg_mark, trx_done) */
    if (!--oe->refs) lu_release_refs(oe);
    lu_st_edrop++;
}
/* an eager host -> local write is about to overwrite [dx,dx+rrw) x [dy,dy+rrh): blocks it covers whole
   drop their pending entry instead of being swizzled first; partly written blocks still materialize */
static int lu_eager_dest(void) {
    int f = (int)tx_dpsm & 63, bw, bh;
    if (!trx_blk(f, &bw, &bh)) return 0;
    if (tx_dx + tx_rrw > 2048 || tx_dy + tx_rrh > 2048) return 0;   /* wrapping rect: keep the old path */
    uint32_t x1 = tx_dx + tx_rrw, y1 = tx_dy + tx_rrh;
    for (uint32_t y = tx_dy & ~(uint32_t)(bh - 1); y < y1; y += (uint32_t)bh)
        for (uint32_t x = tx_dx & ~(uint32_t)(bw - 1); x < x1; x += (uint32_t)bw) {
            uint32_t b = lu_blk_of(f, tx_dbp, tx_dbw, x, y);
            if (blk_lu[b] == LU_NONE) continue;
            { LuEntry *o = &lu_tab[blk_lu[b] & LU_MASK]; const UpUse *u = &up_u[tx_dbp & 16383];       /* (written over by its own texture's next piece: no loss) */
              if (o->dbp == tx_dbp && !u->used && u->bw == tx_dbw && o->vg >= u->vg0) o->n0--; }
            if (x >= tx_dx && y >= tx_dy && x + (uint32_t)bw <= x1 && y + (uint32_t)bh <= y1) lu_drop_blk(b);
            else lu_materialize(b, b);
        }
    lu_trim_tail();
    return 1;
}
/* where a pending block lies in its upload (lu_blk_of the other way round) */
static inline void lu_blk_xy(const LuEntry *e, uint32_t b, uint32_t *bx, uint32_t *by) {
    uint32_t f = e->dpsm, off = (b - e->dbp) & 0x3fff, p8 = f == T8 || f == T4, w = p8 ? e->dbw >> 1 : e->dbw, pg = off >> 5, py = pg / w, px = pg - py * w;
    uint32_t wide = f == CT32 || f == T8, i = (wide ? ib32 : f == CT16S ? ib16s : ib16)[off & 31];
    *bx = (px * (wide ? 8 : 4) + (i & 15)) * e->bw; *by = (py * (wide ? 4 : 8) + (i >> 4)) * e->bh;
}
static unsigned long pt_n[6];                               /* part blocks: kept pending, over a pending one, over another part block, written at once; put together; pending ones below written out */
static void lu_part_rows(const LuEntry *e, uint32_t b, uint32_t bx);
static int lu_nochk;
/* the pending upload below a part block to gs_vram; the part block stays */
static void lu_un_flush(uint32_t b) {
    uint32_t s = blk_lu[b], t = blk_tag[b], v = vg_blk[b]; uint8_t cl = blk_clr[b];
    blk_lu[b] = blk_un[b]; blk_un[b] = LU_NONE; lu_nochk++; lu_swizzle_blk(b); lu_nochk--; pt_n[5]++;
    blk_lu[b] = (uint16_t)s; blk_tag[b] = t; vg_blk[b] = v; blk_clr[b] = cl;
}
static void lu_swz_copy(const LuEntry *e, uint32_t b); static void lu_swz_done(LuEntry *e, uint32_t b);
static void lu_swizzle_blk(uint32_t b) {
    uint16_t slot = blk_lu[b];
    if (slot == LU_NONE) return;
    LuEntry *e = &lu_tab[slot & LU_MASK];
    if (slot & LU_PART) {
        if (blk_un[b] != LU_NONE) lu_un_flush(b);
        uint32_t px, py; lu_blk_xy(e, b, &px, &py); lu_part_rows(e, b, px - e->dx); blk_lu[b] = LU_NONE; pt_n[4]++;
        if (lu_chk && lu_ref_vram && !lu_nochk) { if (memcmp(gs_vram + (b << 6), lu_ref_vram + (b << 6), 256) && !lu_cur_active && !lu_flushing) { if (lu_st_chk_bad++ < 10) fprintf(stderr, "[lucheck] part block %x mismatch (psm %x bp %x bw %u at %u,%u, %u rows)\n", b, e->dpsm, e->dbp, e->dbw, px, py, e->prt); } else lu_st_chk_ok++; }
        if (!--e->refs) lu_release_refs(e);
        return;
    }
    lu_swz_copy(e, b); lu_swz_done(e, b);
}
static void lu_swz_done(LuEntry *e, uint32_t b) {
    uint32_t bx = 0, by = 0; if (lu_chk) lu_blk_xy(e, b, &bx, &by);
    blk_lu[b] = LU_NONE; blk_tag[b] = e->tg; vg_blk[b] = e->vg; blk_clr[b] = 2;
    if (lu_chk && lu_ref_vram && !lu_nochk) {
        int un = 0; if (memcmp(gs_vram + (b << 6), lu_ref_vram + (b << 6), 256) && (un = lu_under(e, b, bx, by)) <= 0) {
            lu_st_chk_bad++; if (lu_st_chk_bad <= 10) fprintf(stderr, "[lucheck] block %x mismatch (psm %x bp %x bw %u at %u,%u size %ux%u)\n", b, e->dpsm, e->dbp, e->dbw, bx, by, e->rrw, e->rrh);
            if (lu_st_chk_bad < 3) fprintf(stderr, "[lucheck] during another upload %d, flushing %d, redone %d\n", lu_cur_active, lu_flushing, un);
            lu_diag(e);
        } else lu_st_chk_ok++;
    }
    if (!--e->refs) lu_release_refs(e);
}
static void lu_swz_copy(const LuEntry *e, uint32_t b) {      /* only the copy: what may run on two cores at once */
    uint32_t bx, by; lu_blk_xy(e, b, &bx, &by);
    int f = (int)e->dpsm;
    uint32_t hint = 0; uint8_t tmp[32];
    if (f == CT32) {
        uint32_t *dst = gs_vram + (b << 6);
        uint32_t off = (by - e->dy) * e->stride + (bx - e->dx) * 4, st = e->stride;
        if (e->g) { const FxRect *s = fx_rect(e->g, bx, by); st = (uint32_t)s->w * 4; off = s->base + (by - s->dy) * st + (bx - s->dx) * 4; }
#ifdef __ARM_NEON
        uint8_t tmp1[32];
        for (int ry = 0; ry < 8; ry += 2, off += 2 * st) {
            const uint8_t *r0 = lu_get_row(e, off, 32, &hint, tmp);
            const uint8_t *r1 = lu_get_row(e, off + st, 32, &hint, tmp1);
            uint32x4_t a0 = vld1q_u32((const uint32_t *)r0), a1 = vld1q_u32((const uint32_t *)r0 + 4);
            uint32x4_t b0 = vld1q_u32((const uint32_t *)r1), b1 = vld1q_u32((const uint32_t *)r1 + 4);
            uint32_t *q = dst + ry * 8;
            vst1q_u32(q, vcombine_u32(vget_low_u32(a0), vget_low_u32(b0)));
            vst1q_u32(q + 4, vcombine_u32(vget_high_u32(a0), vget_high_u32(b0)));
            vst1q_u32(q + 8, vcombine_u32(vget_low_u32(a1), vget_low_u32(b1)));
            vst1q_u32(q + 12, vcombine_u32(vget_high_u32(a1), vget_high_u32(b1)));
        }
#else
        for (int ry = 0; ry < 8; ry++, off += st) {
            const uint32_t *row = (const uint32_t *)lu_get_row(e, off, 32, &hint, tmp);
            const uint8_t *ct = ct32[ry];
            for (int rx = 0; rx < 8; rx++) dst[ct[rx]] = row[rx];
        }
#endif
    } else if (f == CT16 || f == CT16S) {
        uint16_t *dst = vram16 + (b << 7);
        uint32_t off = (by - e->dy) * e->stride + (bx - e->dx) * 2;
        for (int ry = 0; ry < 8; ry++, off += e->stride) {
            const uint16_t *row = (const uint16_t *)lu_get_row(e, off, 32, &hint, tmp);
            const uint8_t *ct = ct16[ry];
            for (int rx = 0; rx < 16; rx++) dst[ct[rx]] = row[rx];
        }
    } else if (f == T8) {
        uint8_t *dst = vram8 + (b << 8);
        uint32_t off = (by - e->dy) * e->stride + (bx - e->dx);
#ifdef __ARM_NEON
        /* 4 rows at a time (23 Dec): rows y and y + 2 share bytes, one of them with its 4-byte halves swapped (the first in odd groups) */
#define ROT(v) vreinterpretq_u8_u32(vrev64q_u32(vreinterpretq_u32_u8(v)))
        for (int g = 0; g < 4; g++, off += 4 * e->stride) {
            uint8_t tb[4][32];
            uint8x16_t r0 = vld1q_u8(lu_get_row(e, off, 16, &hint, tb[0])), r1 = vld1q_u8(lu_get_row(e, off + e->stride, 16, &hint, tb[1]));
            uint8x16_t r2 = vld1q_u8(lu_get_row(e, off + 2 * e->stride, 16, &hint, tb[2])), r3 = vld1q_u8(lu_get_row(e, off + 3 * e->stride, 16, &hint, tb[3]));
            if (g & 1) { r0 = ROT(r0); r1 = ROT(r1); } else { r2 = ROT(r2); r3 = ROT(r3); }
            uint8x8x2_t a = vzip_u8(vget_low_u8(r0), vget_high_u8(r0)), c = vzip_u8(vget_low_u8(r2), vget_high_u8(r2));
            uint8x8x2_t b_ = vzip_u8(vget_low_u8(r1), vget_high_u8(r1)), d = vzip_u8(vget_low_u8(r3), vget_high_u8(r3));
            uint8x8x2_t p0 = vzip_u8(a.val[0], c.val[0]), p1 = vzip_u8(a.val[1], c.val[1]), q0 = vzip_u8(b_.val[0], d.val[0]), q1 = vzip_u8(b_.val[1], d.val[1]);
            uint8_t *o = dst + 64 * g;
            vst1q_u8(o, vcombine_u8(p0.val[0], q0.val[0])); vst1q_u8(o + 16, vcombine_u8(p0.val[1], q0.val[1]));
            vst1q_u8(o + 32, vcombine_u8(p1.val[0], q1.val[0])); vst1q_u8(o + 48, vcombine_u8(p1.val[1], q1.val[1]));
        }
#undef ROT
#else
        for (int ry = 0; ry < 16; ry++, off += e->stride) {
            const uint8_t *row = lu_get_row(e, off, 16, &hint, tmp);
            const uint8_t *ct = ct8[ry];
            for (int rx = 0; rx < 16; rx++) dst[ct[rx]] = row[rx];
        }
#endif
    } else if (f == T4) {
        uint8_t *dst = vram8 + (b << 8);
        uint32_t off = (by - e->dy) * e->stride + ((bx - e->dx) >> 1);
#ifdef __ARM_NEON
        /* 4 rows at a time, the nibble interleave and byte permutation image_cols uses for T4:
           rows y and y+2 share bytes; in odd 4-row groups the first pair is rotated */
#define ROT(v) vreinterpretq_u8_u16(vrev32q_u16(vreinterpretq_u16_u8(v)))
#define PAIR(a, c, out) do { \
        uint8x16_t ev = vsliq_n_u8(a, c, 4), od = vsriq_n_u8(c, a, 4); \
        uint8x8x2_t z = vzip_u8(vget_low_u8(ev), vget_high_u8(ev)), k = vzip_u8(vget_low_u8(od), vget_high_u8(od)); \
        z = vzip_u8(z.val[0], z.val[1]); k = vzip_u8(k.val[0], k.val[1]); \
        uint32x2x2_t u = vzip_u32(vreinterpret_u32_u8(z.val[0]), vreinterpret_u32_u8(k.val[0])), v = vzip_u32(vreinterpret_u32_u8(z.val[1]), vreinterpret_u32_u8(k.val[1])); \
        out.val[0] = vreinterpret_u8_u32(u.val[0]); out.val[1] = vreinterpret_u8_u32(u.val[1]); \
        out.val[2] = vreinterpret_u8_u32(v.val[0]); out.val[3] = vreinterpret_u8_u32(v.val[1]); } while (0)
        for (int g = 0; g < 4; g++, off += 4 * e->stride) {
            uint8_t tb[4][32];
            uint8x16_t r0 = vld1q_u8(lu_get_row(e, off, 16, &hint, tb[0]));
            uint8x16_t r1 = vld1q_u8(lu_get_row(e, off + e->stride, 16, &hint, tb[1]));
            uint8x16_t r2 = vld1q_u8(lu_get_row(e, off + 2 * e->stride, 16, &hint, tb[2]));
            uint8x16_t r3 = vld1q_u8(lu_get_row(e, off + 3 * e->stride, 16, &hint, tb[3]));
            if (g & 1) { r0 = ROT(r0); r1 = ROT(r1); } else { r2 = ROT(r2); r3 = ROT(r3); }
            uint8x8x4_t dd, ee;
            PAIR(r0, r2, dd); PAIR(r1, r3, ee);
            for (int k = 0; k < 4; k++) { vst1_u8(dst + 64 * g + 16 * k, dd.val[k]); vst1_u8(dst + 64 * g + 16 * k + 8, ee.val[k]); }
        }
#undef PAIR
#undef ROT
#else
        for (int ry = 0; ry < 16; ry++, off += e->stride) {
            const uint8_t *row = lu_get_row(e, off, 16, &hint, tmp);
            const uint16_t *ct = ct4[ry];
            for (int rx = 0; rx < 32; rx++) {
                uint32_t a = ct[rx]; uint8_t v = (row[rx >> 1] >> ((rx & 1) * 4)) & 15;
                uint8_t *p = &dst[a >> 1];
                *p = (a & 1) ? (uint8_t)((*p & 0x0f) | (v << 4)) : (uint8_t)((*p & 0xf0) | v);
            }
        }
#endif
    }
}
static void lu_materialize_entry(uint32_t idx, int is_evict) { WS(7);
    LuEntry *e = &lu_tab[idx & LU_MASK];
    if (!e->refs) { lu_trim_tail(); return; }
    uint64_t t0 = prof_on ? prof_clock() : 0;
    uint32_t slot = idx & LU_MASK, x1 = e->dx + e->rrw, y1 = e->dy + e->rrh, nb = 0;
    for (uint32_t k = 0; e->refs && e->g && k < e->g->nrect; k++) { const FxRect s = e->g->r[k];
        for (uint32_t y = s.dy; y < (uint32_t)s.dy + s.h && e->refs; y += 8) for (uint32_t x = s.dx; x < (uint32_t)s.dx + s.w && e->refs; x += 8) {
            uint32_t b = lu_blk_of(CT32, e->dbp, e->dbw, x, y); if (blk_lu[b] == slot) { lu_swizzle_blk(b); nb++; } else if (blk_un[b] == slot) { lu_un_flush(b); nb++; } } }
    for (uint32_t y = e->dy; y < y1 && e->refs; y += e->bh)
        for (uint32_t x = e->dx; x < x1 && e->refs; x += e->bw) {
            uint32_t b = lu_blk_of((int)e->dpsm, e->dbp, e->dbw, x, y);
            if (blk_lu[b] == slot) { lu_swizzle_blk(b); nb++; }
            else if (blk_un[b] == slot) { lu_un_flush(b); nb++; }
        }
    if (e->prt) for (uint32_t x = e->dx; x < x1 && e->refs; x += e->bw) { uint32_t b = lu_blk_of((int)e->dpsm, e->dbp, e->dbw, x, y1); if (blk_lu[b] == (slot | LU_PART)) { lu_swizzle_blk(b); nb++; } }
    if (is_evict) lu_st_evict_blk += nb; else lu_st_mat_blk += nb;
    if (t0) lu_st_mat_ns += prof_sub(prof_clock() - t0);
    lu_trim_tail();
}
static void lu_flush_cur(void);
static inline uint32_t lu_next(uint32_t b, uint32_t b1) {   /* the first pending block from b on; past b1: none */
    for (; b <= b1 && (b & 7); b++) if (blk_lu[b] != LU_NONE) return b;
    for (; b + 7 <= b1; b += 8) { const uint32_t *w = (const uint32_t *)(const void *)(blk_lu + b); if ((w[0] & w[1] & w[2] & w[3]) != ~0u) break; }
    while (b <= b1 && blk_lu[b] == LU_NONE) b++;
    return b;
}
/* the number of an address's present use, 0: none, or a block of it was taken since */
static uint64_t up_hash(uint32_t dbp) {
    const UpUse *u = &up_u[dbp & 16383]; if (!u->last) { txu_n[2]++; return 0; } if (u->bad) { txu_n[3]++; return 0; }
    for (uint32_t i = u->last; i; ) {
        if (un_h - i >= UN_N) { txu_n[4]++; return 0; }
        uint32_t k = i & (UN_N - 1), l = up_nd[k].lu; txu_n[8]++;
        if (l != ~0u) { if (l - lu_tail >= lu_head - lu_tail) { txu_n[5]++; return 0; } const LuEntry *e = &lu_tab[l & LU_MASK]; if (e->refs != e->n0) { txu_n[6]++; return 0; } }
        if (up_nd[k].nl) { if (ul_h - up_nd[k].l0 >= UL_N) { txu_n[4]++; return 0; }
            for (uint32_t j = 0; j < up_nd[k].nl; j++) { uint32_t b = up_lo[(up_nd[k].l0 + j) & (UL_N - 1)].b; if (b != ~0u && tag_of(b) != up_lo[(up_nd[k].l0 + j) & (UL_N - 1)].tag) { txu_n[7]++; return 0; } } }
        i = up_nd[k].prev;
    }
    return u->h | 1;
}
static void lu_materialize(uint32_t b0, uint32_t b1) { WS(8);
    if (!lu_inited || (lu_tail == lu_head && !lu_cur_active)) return;
    if (b1 > 16383) b1 = 16383;
    if (b0 > b1) return;
    if (lu_cur_active) {
        LuEntry *c = &lu_tab[lu_head & LU_MASK];
        if (b0 <= c->b1 && c->b0 <= b1) lu_flush_cur();
    }
    if (lu_tail == lu_head) return;
    uint64_t t0 = 0; uint32_t nb = 0;
    for (uint32_t b = lu_next(b0, b1); b <= b1; b = lu_next(b + 1, b1)) {
        if (!t0 && prof_on) t0 = prof_clock();
        lu_swizzle_blk(b); nb++;
    }
    if (nb) { uint64_t dt = t0 ? prof_sub(prof_clock() - t0) : 0; lu_st_mat_blk += nb; lu_st_mat_ns += dt;
              lu_why_blk[lu_why & 7] += nb; lu_why_ns[lu_why & 7] += dt; lu_trim_tail(); }
    if (lu_chk && lu_ref_vram && !lu_cur_active && !lu_flushing) {
        for (uint32_t b = b0; b <= b1; b++) {
            if (blk_lu[b] == LU_NONE && memcmp(gs_vram + (b << 6), lu_ref_vram + (b << 6), 256)) {
                lu_st_chk_bad++; if (lu_st_chk_bad <= 10) fprintf(stderr, "[lucheck] read block %x differs from ref\n", b);
            }
        }
    }
}
/* only these blocks, all in [b0, b1] */
struct SwzJob { const uint16_t *bl; int n; };
static void swz_part(void *a, uint32_t k) { const struct SwzJob *j = a;
    for (int i = (int)k * 16, e = i + 16 < j->n ? i + 16 : j->n; i < e; i++) { uint32_t b = j->bl[i], s = blk_lu[b]; if (s != LU_NONE && !(s & LU_PART)) lu_swz_copy(&lu_tab[s & LU_MASK], b); } }
static void lu_materialize_list(const uint16_t *bl, int n, uint32_t b0, uint32_t b1) {
    if (!lu_inited || (lu_tail == lu_head && !lu_cur_active)) return;
    if (lu_cur_active) { LuEntry *c = &lu_tab[lu_head & LU_MASK]; if (b0 <= c->b1 && c->b0 <= b1) lu_flush_cur(); }
    uint64_t t0 = 0; uint32_t nb = 0;
    if (n >= 48 && par_ok()) { if (prof_on) t0 = prof_clock(); struct SwzJob j = {bl, n}; par_run(swz_part, &j, (uint32_t)(n + 15) / 16);
        for (int i = 0; i < n; i++) { uint32_t b = bl[i], s = blk_lu[b]; if (s == LU_NONE) continue; if (s & LU_PART) lu_swizzle_blk(b); else lu_swz_done(&lu_tab[s & LU_MASK], b); nb++; } }
    else for (int i = 0; i < n; i++) if (blk_lu[bl[i]] != LU_NONE) { if (!t0 && prof_on) t0 = prof_clock(); lu_swizzle_blk(bl[i]); nb++; }
    if (nb) { uint64_t dt = t0 ? prof_sub(prof_clock() - t0) : 0; lu_st_mat_blk += nb; lu_st_mat_ns += dt; lu_why_blk[lu_why & 7] += nb; lu_why_ns[lu_why & 7] += dt; lu_trim_tail(); }
}
static void lu_flush_cur(void) { WS(9);
    if (!lu_cur_active) return;
    lu_cur_active = 0; txf_one++; int late = trx_pend; trx_pend = 0;
    LuEntry e = lu_tab[lu_head & LU_MASK];
    lu_tab[lu_head & LU_MASK].refs = 0;
    { int w0 = lu_why; lu_why = 6; lu_flushing = 1; lu_flush_e = e; lu_materialize(e.b0, e.b1); lu_flushing = 0; lu_why = w0; }
    if (late) trx_late_start();                             /* (after what lay under it was written out: that brings the old tags) */
    lu_st_eager_tx++; lu_st_eager_kb += lu_cur_bytes >> 10;
    for (uint32_t k = 0; k < e.np; k++) {
        LuPiece *p = &lu_pieces[(e.p0 + k) & LU_PMASK];
        if (trx_dir == 0 && p->byte_len) gs_image_carry((const uint64_t *)p->ptr, (int)(p->byte_len / 8));
        if (p->is_ref) { gs_infl_add(p->ptr, p->byte_len, -1); p->is_ref = 0; }
    }
    lu_trim_tail();
}
/* an upload's rows past its last whole block row, in one block (x: from the upload's left edge), over what is in gs_vram */
static void lu_part_rows(const LuEntry *e, uint32_t b, uint32_t x) {
    int f = (int)e->dpsm; uint32_t hint = 0, y0 = e->dy + e->rrh, y1 = y0 + e->prt; uint8_t tmp[32];
    uint32_t len = f == T4 || f == T8 ? 16 : 32;                            /* bytes a block row takes in the source */
    for (uint32_t y = y0; y < y1; y++) {
        uint32_t off = (e->g ? e->g->r[e->g->nrect - 1].base : 0) + (y - e->dy) * e->stride + (f == T4 ? x >> 1 : f == T8 ? x : f == CT32 ? x * 4 : x * 2);
        const uint8_t *row = lu_get_row(e, off, len, &hint, tmp);
        if (f == CT32) { uint32_t *d = gs_vram + ((size_t)b << 6), v[8]; const uint8_t *q = ct32[y & 7]; memcpy(v, row, 32);
            for (int i = 0; i < 8; i++) d[q[i]] = v[i]; }
        else for (uint32_t i = 0; i < e->bw; i++) {
            uint32_t v = f == T4 ? (row[i >> 1] >> ((i & 1) * 4)) & 15 : f == T8 ? row[i] : (uint32_t)(row[2 * i] | row[2 * i + 1] << 8);
            px_wr(f, e->dbp, e->dbw, e->dx + x + i, y, v); }
    }
}
static int pt_on = -1;                                      /* CON_NOPART=1: written at once, as until 22 Dec */
static void lu_lastrow(LuEntry *e, uint32_t slot, uint32_t tg, uint32_t use_dbp, uint32_t use_vg) { WS(10);
    uint32_t y0 = e->dy + e->rrh, cov = 1 | (e->prt - 1) * 4 / e->bh << 24;
    if (pt_on < 0) pt_on = getenv("CON_NOPART") == NULL;
    for (uint32_t x = 0; x < e->rrw; x += e->bw) {
        uint32_t b = lu_blk_of((int)e->dpsm, e->dbp, e->dbw, e->dx + x, y0), old = blk_lu[b], ot, t;
        if (old != LU_NONE && (old & LU_PART)) { lu_nochk++; lu_swizzle_blk(b); lu_nochk--; old = LU_NONE; pt_n[2]++; }   /* (CON_LUCHECK's memory has the new rows already) */
        if (pt_on && tg && (ot = tag_of(b))) {
            t = blk_part_tag2(ot, tg, e->dbp, cov);
            if (old != LU_NONE) { LuEntry *o = &lu_tab[old]; blk_un[b] = (uint16_t)old; if (o->dbp != use_dbp || o->vg < use_vg) o->n0 = ~0u; pt_n[1]++; }
            blk_lu[b] = (uint16_t)(slot | LU_PART); e->refs++; pt_n[0]++;
        } else {
            lu_nochk++; lu_swizzle_blk(b); lu_nochk--; lu_part_rows(e, b, x); t = tg ? blk_part_tag(b, e->dbp, cov) : 0; up_loose(b, t); pt_n[3]++;
        }
        blk_tag[b] = t; vg_blk[b] = vepoch; blk_clr[b] = 2;
    }
    upt_n++;
}
unsigned long lu_ev_n; uint64_t lu_ev_blk;
static uint32_t fx_tr, fx_dr; extern uint32_t gs_rec_no;      /* the records the transfer and its data began in (CON_FXSTAT) */
static void lu_begin_cur(void) { WS(11); fx_tr = gs_rec_no;
    while (lu_head - lu_tail >= LU_MAX - 1) { extern unsigned long lu_ev_n; extern uint64_t lu_ev_blk; const LuEntry *z = &lu_tab[lu_tail & LU_MASK]; lu_ev_n++; lu_ev_blk += (uint64_t)(z->rrw / z->bw) * (z->rrh / z->bh); lu_materialize_entry(lu_tail, 1); }
    int f = tx_dpsm & 63, bw, bh; trx_blk(f, &bw, &bh);
    uint32_t stride = f == T4 ? tx_rrw >> 1 : f == T8 ? tx_rrw : f == CT32 ? tx_rrw * 4 : tx_rrw * 2;
    uint32_t bpp = f == T4 ? 4 : f == T8 ? 8 : f == CT32 ? 32 : 16;
    LuEntry *e = &lu_tab[lu_head & LU_MASK];
    e->dbp = tx_dbp; e->dbw = tx_dbw; e->dpsm = (uint32_t)f;
    e->dx = tx_dx; e->dy = tx_dy; e->rrw = tx_rrw; e->rrh = tx_rrh;
    e->prt = e->rrh & (uint32_t)(bh - 1); e->rrh -= e->prt;  /* the whole block rows; the rest: lu_lastrow */
    e->stride = stride; e->b0 = trx_b0; e->b1 = trx_b1;
    e->p0 = lu_pc_head; e->np = 0; e->n0 = 0; e->buf_start = lu_buf_w;
    e->refs = 0; e->bw = (uint32_t)bw; e->bh = (uint32_t)bh; e->tg = 0; e->vg = 0; e->g = NULL; e->f = NULL;
    lu_cur_bytes = 0; lu_cur_total = (uint64_t)tx_rrw * tx_rrh * bpp / 8;
    lu_cur_active = 1;
}
/* the blocks of a whole-block transfer, row by row, relative to its base: the same few hundred layouts come every frame */
#define TL_MAX 1024
typedef struct { uint32_t k0, k1, k2, n, nr, hi, a0, a1; uint16_t *off, (*run)[2]; } TlE;   /* run: the blocks in order, as nr stretches without a hole (start, length); nr 0: too scattered. a0, a1: first and last, with a part row's */
#define TL_N 1024                                           /* 128, one place each, until 22 Dec: most were worked out again every frame */
static TlE tl_e[TL_N]; static uint16_t tl_pool[256 << 10]; static uint32_t tl_used; static unsigned long tl_new, tl_reset;   /* the lists, 512 KB; full: all forgotten */
static const TlE *trx_layout(int f, uint32_t bw, uint32_t bh) {      /* of the transfer in tx_*; only what lu_eligible accepts */
    uint32_t nx = tx_rrw / bw, ny = tx_rrh / bh;
    if (nx * ny > TL_MAX || !ny) return NULL;
    uint32_t k0 = (uint32_t)f | tx_dbw << 8 | 1u << 31, k1 = tx_dx | tx_dy << 16, k2 = tx_rrw | tx_rrh << 16;
    uint32_t h = k0 * 0x9E3779B1u ^ k1 * 0x85EBCA6Bu ^ k2 * 0xC2B2AE35u; h = (h ^ h >> 15) * 0x2C1B3C6Du;
    TlE *t = &tl_e[h >> 22], *u = t; for (int i = 1; i < 4 && u->k0 && (u->k0 != k0 || u->k1 != k1 || u->k2 != k2); i++) u = &tl_e[((h >> 22) + (uint32_t)i) & (TL_N - 1)];   /* 4 places */
    if (!u->k0 || (u->k0 == k0 && u->k1 == k1 && u->k2 == k2)) t = u;
    if (t->k0 != k0 || t->k1 != k1 || t->k2 != k2) {
        uint32_t need = nx * ny + 2 * (nx * ny / 3 + 2);
        if (tl_used + need > sizeof tl_pool / 2) { memset(tl_e, 0, sizeof tl_e); tl_used = 0; tl_reset++; }
        tl_new++; t->off = tl_pool + tl_used; t->run = (uint16_t (*)[2])(void *)(t->off + nx * ny); tl_used += need;
        t->k0 = k0; t->k1 = k1; t->k2 = k2; t->n = 0;
        for (uint32_t y = 0; y < ny; y++) for (uint32_t x = 0; x < nx; x++) t->off[t->n++] = (uint16_t)lu_blk_of(f, 0, tx_dbw, tx_dx + x * bw, tx_dy + y * bh);
        static uint16_t at[16384]; uint32_t lo = 0xffff, hi = 0; int bad = 0;
        for (uint32_t i = 0; i < t->n; i++) { uint32_t o = t->off[i]; if (at[o]) bad = 1; at[o] = (uint16_t)(i + 1); if (o < lo) lo = o; if (o > hi) hi = o; }
        t->nr = 0; t->hi = t->a1 = hi; t->a0 = lo;
        if (tx_rrh & (bh - 1)) for (uint32_t x = 0; x < nx; x++) { uint32_t o = lu_blk_of(f, 0, tx_dbw, tx_dx + x * bw, tx_dy + ny * bh); if (o < t->a0) t->a0 = o; if (o > t->a1) t->a1 = o; }
        for (uint32_t o = lo; o <= hi && t->n; o++) { if (!at[o]) continue; at[o] = 0;
            if (!t->nr || o != (uint32_t)t->run[t->nr - 1][0] + t->run[t->nr - 1][1]) { if (t->nr > nx * ny / 3) { bad = 1; t->nr--; } t->run[t->nr][0] = (uint16_t)o; t->run[t->nr++][1] = 0; }
            t->run[t->nr - 1][1]++; }
        if (bad || t->nr * 3 > t->n + 2) t->nr = 0;
    }
    if (txf_chk) { uint32_t i = 0, b0, b1; int bad = 0;
        for (uint32_t y = 0; y < ny; y++) for (uint32_t x = 0; x < nx; x++, i++) if (((tx_dbp + t->off[i]) & 0x3fff) != lu_blk_of(f, tx_dbp, tx_dbw, tx_dx + x * bw, tx_dy + y * bh)) bad = 1;
        blk_range(f, tx_dbp, tx_dbw, (int)tx_dx, (int)tx_dy, (int)(tx_dx + tx_rrw) - 1, (int)(tx_dy + tx_rrh) - 1, &b0, &b1);
        if (tx_dbp + t->a1 < 16384 && (b0 != tx_dbp + t->a0 || b1 != tx_dbp + t->a1)) bad = 1;
        if (bad) txf_bad++; else txf_ok++; }
    return t;
}
static const TlE *trx_tl;                                   /* the recorded transfer's (trx_start) */
static inline void fill32(uint32_t *d, uint32_t v, uint32_t n) {
#ifdef __ARM_NEON
    uint32x4_t q = vdupq_n_u32(v); for (; n >= 8; n -= 8, d += 8) { vst1q_u32(d, q); vst1q_u32(d + 4, q); }
#endif
    while (n--) *d++ = v;
}
/* The blocks of a transfer in stretches instead of one by one (22 Dec): ~14,000 blocks a frame on the Vita.
   CON_NODENSE=1: one by one; CON_TXCHECK=1 checks the result. */
static unsigned long dn_n[3], dn_b[3];                      /* transfers and blocks: in stretches, by a remembered layout, neither */ static unsigned long dn_r;
static uint32_t dr_old = LU_NONE, dr_n, dr_dbp, dr_vg;      /* blocks taken from an older upload, not counted off there yet; dr_vg: when the present use of dr_dbp began */
static void lu_drop_n(void) {
    if (dr_old != LU_NONE) { LuEntry *oe = &lu_tab[dr_old & LU_MASK]; lu_st_drop_blk += dr_n; if (oe->vg >= dr_vg && oe->dbp == dr_dbp) oe->n0 -= dr_n; if (!(oe->refs -= dr_n)) lu_release_refs(oe); }
    dr_old = LU_NONE; dr_n = 0;
}
static inline void lu_drop_run(uint32_t old, uint32_t n) { if (old != dr_old) { lu_drop_n(); dr_old = old; } dr_n += n; }
static void lu_mark_dense(uint32_t base, uint32_t n, uint32_t slot) {
    uint16_t *L = blk_lu + base;
    for (uint32_t i = 0; i < n; ) {                         /* who had them: runs of the same upload */
        uint32_t old = L[i], j = i + 1, pat = old | old << 16, v[2];
        for (; j + 4 <= n; j += 4) { memcpy(v, L + j, 8); if ((v[0] ^ pat) | (v[1] ^ pat)) break; }
        while (j < n && L[j] == old) j++;
        if (old != LU_NONE && (old & LU_PART)) for (uint32_t k = i; k < j; k++) lu_un_drop(base + k);
        lu_drop_run(old, j - i); i = j;
    }
    uint32_t s = slot | slot << 16, k = 0; if (base & 1) L[k++] = (uint16_t)slot;
    fill32((uint32_t *)(void *)(L + k), s, (n - k) >> 1); if ((n - k) & 1) L[n - 1] = (uint16_t)slot;
}
static int fx_chk; static void fx_note(const LuEntry *e);
static void lu_commit_cur(void) { WS(12);
    uint32_t slot = lu_head & LU_MASK;
    LuEntry *e = &lu_tab[slot];
    lu_cur_active = 0;
    trx_save_upd();
    trx_dir = 3;
    int pend = trx_pend; trx_pend = 0;
    { static int on = -1; extern uint32_t gs_rec_kind, gs_rec_len; if (on < 0) on = getenv("CON_FXSTAT") != NULL;     /* CON_FXSTAT=1: transfers by the kind and length of the record they end in */
      if (on) { extern unsigned long fxw[16][3][4]; uint32_t z = gs_rec_kind & 15, w = fx_dr != gs_rec_no ? 2 : fx_tr != gs_rec_no ? 0 : 1; fxw[z][w][0]++; fxw[z][w][1] += e->np; fxw[z][w][2] += (uint32_t)(lu_cur_total >> 10); fxw[z][w][3] += tx_dpsm != CT32 || ((tx_dx | tx_dy | tx_rrw) & 7) || tx_rrh < 8; }
      if (on) { extern unsigned long fxs[16][5]; uint32_t k = gs_rec_kind & 15; fxs[k][0]++; fxs[k][1] += (uint32_t)(lu_cur_total >> 4); fxs[k][2] += gs_rec_len; if (k == 12) { extern unsigned long fxz[8][3]; extern int fx_rs; fxz[fx_rs & 7][(tx_dpsm != CT32 || ((tx_dx | tx_dy | tx_rrw | tx_rrh) & 7)) ? 1 : 0]++; } fxs[k][3] += up_u[tx_dbp & 16383].used || !up_u[tx_dbp & 16383].last; } }
    if (gs_gpu) { clr_code = 2; if (pend) gpu_vram_written_keep(trx_b0, trx_b1); else gpu_vram_written(trx_b0, trx_b1); clr_code = 3; }
    if (!pend) trx_save_back();
    uint32_t tg = trx_tagv();
    e->tg = tg; e->vg = vepoch; up_begin(e->dbp, e->dbw); dr_dbp = e->dbp; dr_vg = up_u[e->dbp & 16383].vg0;
    const TlE *tl = trx_tl;
    static int nd = -1; if (nd < 0) nd = getenv("CON_NODENSE") != NULL;
    if (tl && tl->nr && !nd && e->dbp + tl->hi < 16384) {
        dn_n[0]++; dn_b[0] += tl->n; dn_r += tl->nr;
        for (uint32_t r = 0; r < tl->nr; r++) lu_mark_dense(e->dbp + tl->run[r][0], tl->run[r][1], slot);
        e->refs = tl->n;
    } else if (tl) {
        dn_n[1]++; dn_b[1] += tl->n;
        for (uint32_t i = 0; i < tl->n; i++) { uint32_t b = (e->dbp + tl->off[i]) & 0x3fff, old = blk_lu[b]; blk_lu[b] = (uint16_t)slot; if (old == slot) continue; if (old != LU_NONE && (old & LU_PART)) lu_un_drop(b); lu_drop_run(old, 1); e->refs++; }
    } else {
        dn_n[2]++; dn_b[2] += (e->rrw / e->bw) * (e->rrh / e->bh);
        for (uint32_t y = e->dy; y < e->dy + e->rrh; y += e->bh) for (uint32_t x = e->dx; x < e->dx + e->rrw; x += e->bw) {
            uint32_t b = lu_blk_of((int)e->dpsm, e->dbp, e->dbw, x, y), old = blk_lu[b]; blk_lu[b] = (uint16_t)slot; if (old == slot) continue; if (old != LU_NONE && (old & LU_PART)) lu_un_drop(b); lu_drop_run(old, 1); e->refs++; }
    }
    lu_drop_n();
    if (txf_chk) { int bad = 0; uint32_t n = 0;
        for (uint32_t y = e->dy; y < e->dy + e->rrh; y += e->bh) for (uint32_t x = e->dx; x < e->dx + e->rrw; x += e->bw) {
            uint32_t b = lu_blk_of((int)e->dpsm, e->dbp, e->dbw, x, y), bx, by; lu_blk_xy(e, b, &bx, &by); n++;
            if (blk_lu[b] != slot || bx != x || by != y || tag_of(b) != tg || vg_of(b) != vepoch) bad = 1; }
        if (n != e->refs) bad = 1;
        if (bad) { if (txf_bad < 5) fprintf(stderr, "[txcheck] WRONG: psm %x bp %x bw %u at %u,%u size %ux%u, %u blocks, %u counted\n", e->dpsm, e->dbp, e->dbw, e->dx, e->dy, e->rrw, e->rrh, n, e->refs); txf_bad++; } else txf_ok++; }
    if (e->prt) lu_lastrow(e, slot, tg, dr_dbp, dr_vg);
    e->n0 = e->refs;
    n_tagged += tg != 0; if (tg) up_note(tg, e->dbp); if (txv_chk) up_logit(tg);
    up_add(e->dbp, trx_rel, lu_head, tg != 0); if (__builtin_expect(fx_chk, 0)) fx_note(e);
    trx_tag = 0; trx_saved = 0;
    lu_head++;
    if (lu_head - lu_tail > lu_st_peak_tab) lu_st_peak_tab = lu_head - lu_tail;
    if (lu_buf_w - lu_buf_r > lu_st_peak_buf) lu_st_peak_buf = lu_buf_w - lu_buf_r;
    lu_st_def_tx++; lu_st_def_kb += lu_cur_total >> 10;
    lu_trim_tail();
}
static int lu_add_piece(const uint64_t *d, int n) { WS(13);
    uint64_t t0 = prof_on ? prof_clock() : 0;
    uint64_t avail = (uint64_t)n * 8, left = lu_cur_total - lu_cur_bytes;
    uint32_t take = (uint32_t)(avail < left ? avail : left);
    if (!take) return 1;
    while (lu_pc_head - lu_pc_tail >= LU_MAX_PIECES) {
        if (lu_tail == lu_head) { lu_flush_cur(); return 0; }
        lu_materialize_entry(lu_tail, 1);
    }
    if (!lu_cur_bytes) fx_dr = gs_rec_no;
    const uint8_t *ptr; uint32_t is_ref = 0;
    if (gs_img_ref) {
        ptr = (const uint8_t *)d; is_ref = 1;
        if (gs_img_rec && ptr + take == gs_img_end && gs_infl_same(ptr, gs_img_rec)) gs_img_rec = NULL;   /* the same pages, nothing left to read: the record's hold becomes the piece's */
        else gs_infl_add(d, take, 1);
        lu_st_ref_kb += take >> 10;
    } else {
        if (take > lu_buf_sz / 2) { lu_flush_cur(); return 0; }
        uint64_t pos = lu_buf_w & lu_buf_mask;
        uint64_t pad = (take > lu_buf_sz - pos) ? (lu_buf_sz - pos) : 0;
        uint64_t need = pad + take;
        while (lu_buf_w + need - lu_buf_r > lu_buf_sz) {
            if (lu_tail == lu_head) { lu_flush_cur(); return 0; }
            lu_materialize_entry(lu_tail, 1);
        }
        lu_buf_w += pad;
        uint8_t *dst = lu_buf + (lu_buf_w & lu_buf_mask);
        memcpy(dst, d, take);
        lu_buf_w += take;
        ptr = dst;
        lu_st_copy_kb += take >> 10;
    }
    LuPiece *p = &lu_pieces[lu_pc_head & LU_PMASK];
    p->ptr = ptr; p->byte_off = (uint32_t)lu_cur_bytes; p->byte_len = take; p->is_ref = is_ref;
    if (__builtin_expect(lu_chk, 0)) lu_ph[lu_pc_head & LU_PMASK] = lu_hash(ptr, take);
    lu_pc_head++;
    lu_tab[lu_head & LU_MASK].np++;
    lu_cur_bytes += take;
    if (t0) lu_st_rec_ns += prof_sub(prof_clock() - t0);
    if (lu_cur_bytes == lu_cur_total) lu_commit_cur();
    return 1;
}
/* Data read in place, many pieces in one call (30 Dec). A transfer that starts in one record of the GS ring and ends in a later one cannot go in one go
   (gs_fx.inc); in a village fight ~1000 such pieces a frame each went through gif_feed, gs_image, trx_tag_data, lu_add_piece and a hold of their own.
   The same steps here in one loop. S: the record's pieces, from quadword x (in piece i) at most m quadwords of image data; own: pieces whose hold has
   gone to the upload. Returns the quadwords taken, at most to the transfer's end; 0: the usual way. CON_NOREFRUN=1: off; CON_REFRUN_TOGGLE=1: off in
   every other 1200 vblanks; CON_REFRUNCHECK=1: each piece's tag also the usual way */
static unsigned long rr_n[2], rr_bad;
int gs_rr_on = 1;
uint32_t gs_refs_run(const FxSrc *S, uint32_t i, uint32_t x, uint32_t m, uint8_t *own) {
    static int on = -1, tg, chk; if (on < 0) { on = !getenv("CON_NOREFRUN") && !getenv("CON_NOUPTAG") && !getenv("CON_IMGVERIFY"); tg = on && getenv("CON_REFRUN_TOGGLE"); chk = getenv("CON_REFRUNCHECK") != NULL; }
    if (tg) { extern unsigned long long hw_frames; on = (int)((hw_frames / 300) & 1) == 0; }
    gs_rr_on = on; if (!on || trx_dir != 0 || !lu_cur_active) return 0;
    WS(13); extern int sn_hash(const void *d, uint32_t k, uint32_t *a, uint32_t *b);
    uint32_t left = (uint32_t)((lu_cur_total - lu_cur_bytes) >> 4), x0 = x, pc = lu_pc_head; if (((lu_cur_total | lu_cur_bytes) & 15) || !left) return 0;
    if (trx_first) trx_tag_first();
    if (!lu_cur_bytes) fx_dr = gs_rec_no;
    if (m > left) m = left;
    uint32_t h = trx_tag, rl = trx_rel, off = (uint32_t)lu_cur_bytes; const uint32_t end = x + m;
    for (; x < end; i++) {
        while (S->at[i + 1] <= x) i++;
        uint32_t q = x - S->at[i], k = S->at[i + 1] - x, ha, hb; if (k > end - x) k = end - x;
        if (pc - lu_pc_tail >= LU_MAX_PIECES) break;
        const uint8_t *d = (const uint8_t *)(S->p[i] + 4 * q);
        if (h) { const uint32_t n = 2 * k, h0 = h, rl0 = rl;
            if (n <= 2048 && sn_hash(d, n, &ha, &hb)) { rl = ((rl ^ ha) * 16777619u ^ hb ^ n) * 16777619u; h = ((h ^ ha) * 16777619u ^ hb ^ n) * 16777619u; }
            else { const uint32_t v[4] = { (uint32_t)(uintptr_t)d, (uint32_t)((uint64_t)(uintptr_t)d >> 32), S->st[i], n }; for (int j = 0; j < 4; j++) { h = (h ^ v[j]) * 16777619u; rl = (rl ^ v[j]) * 16777619u; } }
            h |= 1; trx_tag_left -= n;
            if (__builtin_expect(chk, 0)) { extern int gs_img_ref; extern uint32_t gs_img_stamp, gs_img_cap; trx_tag = h0; trx_rel = rl0; trx_tag_left += n; gs_img_ref = 1; gs_img_stamp = S->st[i]; gs_img_cap = ~0u; trx_tag_data(d, (int)n); gs_img_ref = 0; if (trx_tag != h || trx_rel != rl) rr_bad++; } }
        if (__builtin_expect(lu_chk, 0)) { lu_ref_image((const uint64_t *)(const void *)d, (int)(2 * k)); lu_ph[pc & LU_PMASK] = lu_hash(d, k * 16); }
        if (!own[i] && x + k == S->at[i + 1] && (!q || gs_infl_same(d, S->p[i]))) own[i] = 1; else gs_infl_add(d, k * 16, 1);
        LuPiece *p = &lu_pieces[pc++ & LU_PMASK]; p->ptr = d; p->byte_off = off; p->byte_len = k * 16; p->is_ref = 1;
        off += k * 16; x += k;
    }
    trx_tag = h; trx_rel = rl; gs_writes += 2 * (x - x0); lu_st_ref_kb += (x - x0) >> 6; rr_n[0]++; rr_n[1] += pc - lu_pc_head;
    lu_tab[lu_head & LU_MASK].np += pc - lu_pc_head; lu_pc_head = pc; lu_cur_bytes = off;
    if (lu_cur_bytes == lu_cur_total) lu_commit_cur();
    return x - x0;
}
static int lu_entry_hits_bm(const LuEntry *e, const uint32_t *bm) {
    if (e->g) { for (uint32_t k = 0; k < e->g->nh; k++) if (gs_infl_hits_bm(e->g->h[k].p, e->g->h[k].len, bm)) return 1; return 0; }
    for (uint32_t k = 0; k < e->np; k++) {
        const LuPiece *p = &lu_pieces[(e->p0 + k) & LU_PMASK];
        if (p->is_ref && gs_infl_hits_bm(p->ptr, p->byte_len, bm)) return 1;
    }
    return 0;
}
void gs_lu_who(uint32_t pg) {                              /* a page wait that does not end: the recorded pieces on that page */
    uint32_t bm[256] = {0}; bm[pg >> 5] = 1u << (pg & 31);
    for (uint32_t i = 0; i < LU_MAX_PIECES; i++) if (lu_pieces[i].is_ref && gs_infl_hits_bm(lu_pieces[i].ptr, lu_pieces[i].byte_len, bm)) {
        int own = -1; for (uint32_t t = lu_tail; t != lu_head; t++) { const LuEntry *e = &lu_tab[t & LU_MASK]; if (((i - e->p0) & LU_PMASK) < e->np) own = (int)e->refs; }
        fprintf(stderr, "[ref]   piece %u (%u bytes), its upload has %d blocks left (-1: none), pieces %u..%u\n", i, lu_pieces[i].byte_len, own, lu_pc_tail & LU_PMASK, lu_pc_head & LU_PMASK); }
}
void gs_lu_release_pages(void) {
    extern uint32_t lu_rel_pg[EE_PAGES / 32], lu_rel_any;
    uint32_t bm[EE_PAGES / 32];
    __atomic_store_n(&lu_rel_any, 0, __ATOMIC_SEQ_CST);
    int any = 0;
    for (int i = 0; i < EE_PAGES / 32; i++) { bm[i] = __atomic_exchange_n(&lu_rel_pg[i], 0, __ATOMIC_SEQ_CST); if (bm[i]) any = 1; }
    if (!any || !lu_inited) return;
    if (lu_cur_active && lu_entry_hits_bm(&lu_tab[lu_head & LU_MASK], bm)) { lu_st_rel_tx++; lu_flush_cur(); }
    for (uint32_t t = lu_tail; t != lu_head; t++) {
        LuEntry *e = &lu_tab[t & LU_MASK];
        if (e->refs && lu_entry_hits_bm(e, bm)) { lu_st_rel_tx++; lu_materialize_entry(t, 0); }
    }
    lu_trim_tail();
}
static void lu_stats(void) {
    if (!lu_inited || lu_off) return;
    fprintf(stderr, "  [lazyup] deferred %lu tx (%llu KB), eager %lu tx (%llu KB); copied %llu KB, in-place %llu KB; blocks: %lu superseded, %lu materialized, %lu evicted; time: record %.3f s, materialize %.3f s; peak buf %llu KB / tab %llu; rel %lu\n",
            lu_st_def_tx, (unsigned long long)lu_st_def_kb, lu_st_eager_tx, (unsigned long long)lu_st_eager_kb,
            (unsigned long long)lu_st_copy_kb, (unsigned long long)lu_st_ref_kb,
            lu_st_drop_blk, lu_st_mat_blk, lu_st_evict_blk, lu_st_rec_ns / 1e9, lu_st_mat_ns / 1e9,
            (unsigned long long)(lu_st_peak_buf >> 10), (unsigned long long)lu_st_peak_tab, lu_st_rel_tx);
    { static const char *wn[8] = {"other", "texture", "clut", "rtup", "shadow", "eager", "hwreg", "evict"};
      fprintf(stderr, "  [lazyup] materialize by caller:");
      for (int i = 0; i < 8; i++) if (lu_why_blk[i]) fprintf(stderr, " %s %.3f s / %lu blk,", wn[i], lu_why_ns[i] / 1e9, lu_why_blk[i]);
      fprintf(stderr, " eager-dropped %lu blk\n", lu_st_edrop); lu_st_edrop = 0; memset(lu_why_ns, 0, sizeof lu_why_ns); memset(lu_why_blk, 0, sizeof lu_why_blk); }
    if (lu_chk) fprintf(stderr, "  [lucheck] %lu blocks ok, %lu bad (%lu under an incomplete upload, redone and right)\n", lu_st_chk_ok, lu_st_chk_bad, lu_st_under);
    lu_st_def_tx = lu_st_eager_tx = lu_st_drop_blk = lu_st_mat_blk = lu_st_evict_blk = lu_st_rel_tx = 0;
    lu_st_def_kb = lu_st_eager_kb = lu_st_copy_kb = lu_st_ref_kb = lu_st_rec_ns = lu_st_mat_ns = lu_st_peak_buf = lu_st_peak_tab = 0;
}
static void trx_pixel(uint32_t v) {
    if (trx_y >= (int)tx_rrh) return;
    px_wr(tx_dpsm, tx_dbp, tx_dbw, (tx_dx + trx_x) & 2047, (tx_dy + trx_y) & 2047, v);
    if (++trx_x >= (int)tx_rrw) { trx_x = 0; if (++trx_y >= (int)tx_rrh) trx_done(); }
}

static void hwreg_(uint64_t d);
static void hwreg(uint64_t d) { if (trx_dir != 0) return; if (lu_cur_active) lu_flush_cur(); if (__builtin_expect(lu_chk, 0)) lu_ref_hwreg(d); PROF_START(t); hwreg_(d); PROF_END(PROF_GS_XFER, t); }
static void hwreg_(uint64_t d) {
    uint32_t dpsm = tx_dpsm;
    switch (dpsm) {
    case CT32:                                                   /* fast path: the usual upload format */
        for (int k = 0; k < 2; k++) {
            if (trx_y >= (int)tx_rrh) return;
            gs_vram[a32(tx_dbp, tx_dbw, (tx_dx + trx_x) & 2047, (tx_dy + trx_y) & 2047, 0)] = (uint32_t)(d >> (32 * k));
            if (++trx_x >= (int)tx_rrw) { trx_x = 0; if (++trx_y >= (int)tx_rrh) trx_done(); }
        }
        break;
    case Z32: trx_pixel((uint32_t)d); trx_pixel((uint32_t)(d >> 32)); break;
    case CT24: case Z24:
        for (int i = 0; i < 8; i++) {
            trx_buf[trx_bn++] = (uint8_t)(d >> (8 * i));
            if (trx_bn == 3) { trx_pixel(trx_buf[0] | trx_buf[1] << 8 | (uint32_t)trx_buf[2] << 16); trx_bn = 0; }
        }
        break;
    case CT16: case CT16S: case Z16: case Z16S: for (int i = 0; i < 4; i++) trx_pixel((uint16_t)(d >> (16 * i))); break;
    case T8: case T8H: for (int i = 0; i < 8; i++) trx_pixel((uint8_t)(d >> (8 * i))); break;
    case T4: case T4HL: case T4HH: for (int i = 0; i < 16; i++) trx_pixel((uint32_t)(d >> (4 * i)) & 15); break;
    default: trx_pixel((uint32_t)d); trx_pixel((uint32_t)(d >> 32)); break;
    }
}

/* IMAGE data in bulk (GIF DMA): PSMCT32 rows go 8 pixels (one block row) per address computation */
static void image_ct32(const uint32_t *p, int np) {
    while (np > 0) {
        uint32_t x = (tx_dx + trx_x) & 2047, y = (tx_dy + trx_y) & 2047;
        int run = (int)tx_rrw - trx_x;
        if (!(x & 7) && run >= 8 && np >= 8 && x + 8 <= 2048) {
            uint32_t b = (tx_dbp + (y & ~31u) * tx_dbw + ((x >> 1) & ~31u) + bt32[(y >> 3) & 3][(x >> 3) & 7]) << 6;
            const uint8_t *ct = ct32[y & 7];
            for (int k = 0; k < 8; k++) gs_vram[(b + ct[k]) & 0xfffff] = p[k];
            p += 8; np -= 8; trx_x += 8;
        } else { gs_vram[a32(tx_dbp, tx_dbw, x, y, 0)] = *p++; np--; trx_x++; }
        if (trx_x >= (int)tx_rrw) { trx_x = 0; if (++trx_y >= (int)tx_rrh) { trx_done(); return; } }
    }
}
#ifdef __ARM_NEON
/* PSMCT32 in whole 2-row columns (64 bytes of local memory each). ~2 MB a frame, nearly all the game uploads: the Vita
   spent ~74 ms a frame on it, most likely on cache misses, so source and destination are prefetched */
static int image_cols32(const uint8_t *p, int n) {
    uint32_t w = tx_rrw, y = tx_dy + trx_y, stride = 4 * w, nb = w >> 3, bo[256 + 4];
    if (trx_x || (y & 1) || !w || ((w | tx_dx) & 7) || tx_dx + w > 2048 || tx_dy + tx_rrh > 2048) return 0;
    uint32_t cols = (tx_rrh - trx_y) >> 1, have = (uint32_t)n * 8 / (2 * stride);
    if (cols > have) cols = have;
    for (uint32_t c = 0; c < cols; c++, y += 2, p += 2 * stride) {
        if (!c || !(y & 7)) {                                /* a new row of blocks: their addresses */
            for (uint32_t i = 0; i < nb; i++) { uint32_t x = tx_dx + 8 * i; bo[i] = ((tx_dbp + (y & ~31u) * tx_dbw + ((x >> 1) & ~31u) + bt32[(y >> 3) & 3][(x >> 3) & 7]) << 8) & 0x3fffff; }
            for (uint32_t i = 0; i < 4; i++) bo[nb + i] = bo[nb - 1];
        }
        const uint32_t *a = (const uint32_t *)p, *b = (const uint32_t *)(p + stride);
        for (uint32_t i = 0; i < nb; i++, a += 8, b += 8) {
            uint8_t *o = vram8 + bo[i] + (y & 6) * 32, *nx = vram8 + bo[i + 4] + (y & 6) * 32;
            __builtin_prefetch(a + 64); __builtin_prefetch(b + 64);
            __builtin_prefetch(nx, 1); __builtin_prefetch(nx + 32, 1);
            uint32x4_t a0 = vld1q_u32(a), a1 = vld1q_u32(a + 4), b0 = vld1q_u32(b), b1 = vld1q_u32(b + 4);
            uint32_t *q = (uint32_t *)o;
            vst1q_u32(q, vcombine_u32(vget_low_u32(a0), vget_low_u32(b0))); vst1q_u32(q + 4, vcombine_u32(vget_high_u32(a0), vget_high_u32(b0)));
            vst1q_u32(q + 8, vcombine_u32(vget_low_u32(a1), vget_low_u32(b1))); vst1q_u32(q + 12, vcombine_u32(vget_high_u32(a1), vget_high_u32(b1)));
        }
    }
    trx_y += (int)(2 * cols);
    if (cols && trx_y >= (int)tx_rrh) trx_done();
    return (int)(cols * 2 * stride / 8);
}
/* Whole 4-row columns of PSMT8 / PSMT4. From the start of a row only (both functions); returns the 64-bit words
   used, the rest takes the per-pixel loops.
   CON_NOIMGFAST=1: loops only; CON_IMGCHECK=1: compare and time both at startup */
static int img_fast = -1;
static int image_cols(const uint8_t *p, int n) {
    int t4 = tx_dpsm == T4;
    uint32_t w = tx_rrw, y = tx_dy + trx_y, stride = t4 ? w >> 1 : w, bw = tx_dbw >> 1;
    if (img_fast < 0) img_fast = getenv("CON_NOIMGFAST") == NULL;
    if (!img_fast) return 0;
    if (tx_dpsm == CT32) return image_cols32(p, n);
    if (trx_x || (y & 3) || !w || ((w | tx_dx) & (t4 ? 31 : 15)) || tx_dx + w > 2048 || tx_dy + tx_rrh > 2048) return 0;
    uint32_t cols = (tx_rrh - trx_y) >> 2, have = (uint32_t)n * 8 / (4 * stride);
    if (cols > have) cols = have;
    for (uint32_t c = 0; c < cols; c++, y += 4, p += 4 * stride) {
        int odd = y >> 2 & 1;                                /* odd columns have the other row pair rotated */
        for (uint32_t i = 0; i < stride; i += 16) {
            uint32_t x = tx_dx + (t4 ? i * 2 : i), b;
            if (t4) b = tx_dbp + ((y >> 2) & ~31u) * bw + ((x >> 2) & ~31u) + bt16[(y >> 4) & 7][(x >> 5) & 3];
            else b = tx_dbp + ((y >> 1) & ~31u) * bw + ((x >> 2) & ~31u) + bt32[(y >> 4) & 3][(x >> 4) & 7];
            uint8_t *o = vram8 + (((b << 8) + (y & 12) * 16) & 0x3fffff);
            uint8x16_t r0 = vld1q_u8(p + i), r1 = vld1q_u8(p + i + stride), r2 = vld1q_u8(p + i + 2 * stride), r3 = vld1q_u8(p + i + 3 * stride);
            uint8x8x4_t d, e;
            if (t4) {
#define ROT(v) vreinterpretq_u8_u16(vrev32q_u16(vreinterpretq_u16_u8(v)))
                if (odd) { r0 = ROT(r0); r1 = ROT(r1); } else { r2 = ROT(r2); r3 = ROT(r3); }
#undef ROT
                /* even / odd pixels of a row pair, each a 4x4 byte transpose, then interleaved by 32 bits */
#define PAIR(a, c, out) do { \
                uint8x16_t ev = vsliq_n_u8(a, c, 4), od = vsriq_n_u8(c, a, 4); \
                uint8x8x2_t z = vzip_u8(vget_low_u8(ev), vget_high_u8(ev)), k = vzip_u8(vget_low_u8(od), vget_high_u8(od)); \
                z = vzip_u8(z.val[0], z.val[1]); k = vzip_u8(k.val[0], k.val[1]); \
                uint32x2x2_t u = vzip_u32(vreinterpret_u32_u8(z.val[0]), vreinterpret_u32_u8(k.val[0])), v = vzip_u32(vreinterpret_u32_u8(z.val[1]), vreinterpret_u32_u8(k.val[1])); \
                out.val[0] = vreinterpret_u8_u32(u.val[0]); out.val[1] = vreinterpret_u8_u32(u.val[1]); \
                out.val[2] = vreinterpret_u8_u32(v.val[0]); out.val[3] = vreinterpret_u8_u32(v.val[1]); } while (0)
                PAIR(r0, r2, d); PAIR(r1, r3, e);
#undef PAIR
            } else {
#define ROT(v) vreinterpretq_u8_u32(vrev64q_u32(vreinterpretq_u32_u8(v)))
                if (odd) { r0 = ROT(r0); r1 = ROT(r1); } else { r2 = ROT(r2); r3 = ROT(r3); }
#undef ROT
#define PAIR(a, c, out) do { \
                uint8x16x2_t z = vzipq_u8(a, c); \
                uint16x8x2_t k = vzipq_u16(vreinterpretq_u16_u8(z.val[0]), vreinterpretq_u16_u8(z.val[1])); \
                out.val[0] = vreinterpret_u8_u16(vget_low_u16(k.val[0])); out.val[1] = vreinterpret_u8_u16(vget_high_u16(k.val[0])); \
                out.val[2] = vreinterpret_u8_u16(vget_low_u16(k.val[1])); out.val[3] = vreinterpret_u8_u16(vget_high_u16(k.val[1])); } while (0)
                PAIR(r0, r2, d); PAIR(r1, r3, e);
#undef PAIR
            }
            for (int k = 0; k < 4; k++) { vst1_u8(o + 16 * k, d.val[k]); vst1_u8(o + 16 * k + 8, e.val[k]); }
        }
    }
    trx_y += (int)(4 * cols);
    if (cols && trx_y >= (int)tx_rrh) trx_done();
    return (int)(cols * 4 * stride / 8);
}
#endif
uint64_t up_ns[64], up_n[64], up_px[64];      /* CON_TIMING: bulk uploads by format: time, pieces, 64-bit words */
static void gs_image_(const uint64_t *d, int n);
/* Data pieces that end inside a row group (pieces split at RAM pages: gif.c) keep the rest here until the group is
   whole, so the column paths (image_cols) take it rather than the per-pixel loops. */
static uint64_t img_carry[2048]; static uint32_t img_carry_n;   /* bytes */
static void gs_image_carry(const uint64_t *d, int n) {
#ifdef __ARM_NEON
    uint32_t w = tx_rrw, y = tx_dy + trx_y, f = tx_dpsm, unit = f == CT32 ? 8 * w : f == T8 ? 4 * w : f == T4 ? 2 * w : 0;
    int ok = unit && img_fast > 0 && !trx_x && unit <= sizeof img_carry && tx_dx + w <= 2048 && tx_dy + tx_rrh <= 2048 &&
             (f == CT32 ? !(y & 1) && !((w | tx_dx) & 7) : !(y & 3) && !((w | tx_dx) & (f == T4 ? 31 : 15)));
    if (!ok) { if (img_carry_n) { uint32_t c = img_carry_n; img_carry_n = 0; gs_image_(img_carry, (int)(c / 8)); } gs_image_(d, n); return; }
    const uint8_t *p = (const uint8_t *)d; uint32_t bytes = (uint32_t)n * 8;
    uint32_t left = (tx_rrh - trx_y) * (f == T4 ? w / 2 : f == T8 ? w : 4 * w), need = unit < left ? unit : left;
    if (img_carry_n) {
        uint32_t k = need - img_carry_n < bytes ? need - img_carry_n : bytes;
        memcpy((uint8_t *)img_carry + img_carry_n, p, k); img_carry_n += k; p += k; bytes -= k;
        if (img_carry_n < need) return;
        img_carry_n = 0; gs_image_(img_carry, (int)(need / 8));
        if (!bytes || trx_dir != 0 || trx_y >= (int)tx_rrh) return;
        left = (tx_rrh - trx_y) * (f == T4 ? w / 2 : f == T8 ? w : 4 * w);
    }
    uint32_t whole = bytes >= left ? bytes : bytes / unit * unit;   /* the transfer's last data goes whole */
    if (whole) gs_image_((const uint64_t *)p, (int)(whole / 8));
    if (bytes > whole && trx_dir == 0 && trx_y < (int)tx_rrh) { memcpy(img_carry, p + whole, bytes - whole); img_carry_n = bytes - whole; }
#else
    gs_image_(d, n);
#endif
}
void gs_image(const uint64_t *d, int n) { WS(14);
    gs_writes += n;
    if (trx_dir != 0 || trx_y >= (int)tx_rrh) return;
    trx_tag_data(d, n);
    if (__builtin_expect(lu_chk, 0)) lu_ref_image(d, n);
    static int vf = -1; static uint64_t *vb; static uint32_t vn, vcap; static unsigned long vok, vbad;   /* CON_IMGVERIFY: read each upload back */
    if (vf < 0) vf = getenv("CON_IMGVERIFY") != NULL;
    uint32_t sx = tx_dx, sy = tx_dy, sw = tx_rrw, sh = tx_rrh, sp = tx_dpsm, sbp = tx_dbp, sbw = tx_dbw;
    if (vf > 0) { if (!trx_x && !trx_y && !img_carry_n && !vn && !lu_cur_bytes) vn = 0; if (vn + n > vcap) vb = realloc(vb, (vcap = (vn + n) * 2) * 8); memcpy(vb + vn, d, (size_t)n * 8); vn += n; }
    uint64_t t = prof_on ? prof_clock() : 0; int f = tx_dpsm & 63;
    int lazy = lu_cur_active && lu_add_piece(d, n);
    if (!lazy) gs_image_carry(d, n);
    if (vf > 0 && trx_dir != 0 && (sp == CT32 || sp == T8 || sp == T4)) {
        lu_materialize(trx_b0, trx_b1);
        int bad = 0; const uint8_t *b8 = (const uint8_t *)vb;
        for (uint32_t y = 0; y < sh && !bad; y++) for (uint32_t x = 0; x < sw; x++) { size_t i = (size_t)y * sw + x;
            uint32_t want = sp == CT32 ? ((const uint32_t *)vb)[i] : sp == T8 ? b8[i] : (b8[i >> 1] >> ((i & 1) * 4)) & 15;
            if (px_rd(sp, sbp, sbw, (sx + x) & 2047, (sy + y) & 2047) != want) { bad = 1; break; } }
        if (bad) { vbad++; if (vbad < 10) fprintf(stderr, "[imgverify] wrong: psm %x bp %x bw %u at %u,%u size %ux%u\n", sp, sbp, sbw, sx, sy, sw, sh); } else vok++;
        if ((vok + vbad) % 5000 == 0) fprintf(stderr, "[imgverify] %lu right, %lu wrong\n", vok, vbad);
        vn = 0; }
    if (t) { uint64_t dt = prof_sub(prof_clock() - t); prof_ns[PROF_GS_XFER] += dt; if (!lazy) { up_ns[f] += dt; up_n[f]++; up_px[f] += n; lu_st_eager_kb += (uint64_t)n >> 7; } }
}
#ifdef __ARM_NEON
static inline void t4_px(const uint8_t *rp, uint32_t x, uint32_t y, uint32_t k) {
    uint32_t a = a4(tx_dbp, tx_dbw, x & 2047, y);
    uint8_t *b = &vram8[a >> 1], v = (rp[k >> 1] >> ((k & 1) * 4)) & 15;
    *b = (a & 1) ? (uint8_t)((*b & 0x0f) | (v << 4)) : (uint8_t)((*b & 0xf0) | v);
}
/* PSMT4 host -> local, 4 rows at a time: rows y and y+2 share bytes, so one row alone is not
   contiguous; the transform is the one image_cols uses (validated by CON_IMGCHECK). Full
   32-pixel block rows are transformed, the row ends stay per pixel (nibble read-modify-write). */
static int image_t4_group(const uint8_t *p, int left) {
    uint32_t w = tx_rrw, y0 = trx_y;
    if (img_fast <= 0) return 0;                    /* CON_NOIMGFAST / CON_IMGCHECK's reference pass */
    if (trx_x || (w & 1) || y0 + 3 >= tx_rrh || (int)(4 * w) > left) return 0;
    if (((tx_dy + y0) & 3) || tx_dx + w > 2048 || tx_dy + tx_rrh > 2048) return 0;
    uint32_t xs = (tx_dx + 31) & ~31u, xe = (tx_dx + w) & ~31u, rowb = w >> 1;
    if (xe < xs + 32) return 0;
    for (uint32_t r = 0; r < 4; r++) {
        const uint8_t *rp = p + r * rowb; uint32_t yy = (tx_dy + y0 + r) & 2047;
        for (uint32_t x = tx_dx; x < xs; x++) t4_px(rp, x, yy, x - tx_dx);
        for (uint32_t x = xe; x < tx_dx + w; x++) t4_px(rp, x, yy, x - tx_dx);
    }
#define ROT(v) vreinterpretq_u8_u16(vrev32q_u16(vreinterpretq_u16_u8(v)))
#define PAIR(a, c, out) do { \
        uint8x16_t ev = vsliq_n_u8(a, c, 4), od = vsriq_n_u8(c, a, 4); \
        uint8x8x2_t z = vzip_u8(vget_low_u8(ev), vget_high_u8(ev)), k = vzip_u8(vget_low_u8(od), vget_high_u8(od)); \
        z = vzip_u8(z.val[0], z.val[1]); k = vzip_u8(k.val[0], k.val[1]); \
        uint32x2x2_t u = vzip_u32(vreinterpret_u32_u8(z.val[0]), vreinterpret_u32_u8(k.val[0])), v = vzip_u32(vreinterpret_u32_u8(z.val[1]), vreinterpret_u32_u8(k.val[1])); \
        out.val[0] = vreinterpret_u8_u32(u.val[0]); out.val[1] = vreinterpret_u8_u32(u.val[1]); \
        out.val[2] = vreinterpret_u8_u32(v.val[0]); out.val[3] = vreinterpret_u8_u32(v.val[1]); } while (0)
    int odd = (int)(((tx_dy + y0) >> 2) & 1);
    for (uint32_t x = xs; x < xe; x += 32) {
        uint32_t bo = (x - tx_dx) >> 1;
        uint8x16_t r0 = vld1q_u8(p + bo), r1 = vld1q_u8(p + rowb + bo), r2 = vld1q_u8(p + 2 * rowb + bo), r3 = vld1q_u8(p + 3 * rowb + bo);
        if (odd) { r0 = ROT(r0); r1 = ROT(r1); } else { r2 = ROT(r2); r3 = ROT(r3); }
        uint8x8x4_t dd, ee;
        PAIR(r0, r2, dd); PAIR(r1, r3, ee);
        uint32_t b = a4(tx_dbp, tx_dbw, x, (tx_dy + y0) & 2047) >> 9;
        uint8_t *o = vram8 + ((b << 8) + ((y0 + tx_dy) & 12) * 16);
        for (int k = 0; k < 4; k++) { vst1_u8(o + 16 * k, dd.val[k]); vst1_u8(o + 16 * k + 8, ee.val[k]); }
    }
#undef PAIR
#undef ROT
    trx_y += 4;
    if (trx_y >= (int)tx_rrh) trx_done();
    return 1;
}
#endif
static void image_t4(const uint8_t *p, int np) {
    int i = 0;
    while (i < np && trx_dir == 0) {
#ifdef __ARM_NEON
        if (image_t4_group(p + (i >> 1), np - i)) { i += 4 * (int)tx_rrw; continue; }
#endif
        uint32_t x = (tx_dx + trx_x) & 2047, y = (tx_dy + trx_y) & 2047;
        uint32_t a = a4(tx_dbp, tx_dbw, x, y); uint8_t *b = &vram8[a >> 1], v = (p[i >> 1] >> ((i & 1) * 4)) & 15;
        *b = (a & 1) ? (uint8_t)((*b & 0x0f) | (v << 4)) : (uint8_t)((*b & 0xf0) | v);
        i++;
        if (++trx_x >= (int)tx_rrw) { trx_x = 0; if (++trx_y >= (int)tx_rrh) { trx_done(); break; } }
    }
}
static void gs_image_(const uint64_t *d, int n) {
#ifdef __ARM_NEON
    if (tx_dpsm == CT32 || tx_dpsm == T8 || tx_dpsm == T4) { int k = image_cols((const uint8_t *)d, n); d += k; n -= k; if (!n || trx_dir != 0) return; }
#endif
    /* one loop per format (no per-pixel switch); others go a 64-bit word at a time */
#define IMG_LOOP(NP, ...) for (int i = 0, np = (NP); i < np; i++) { uint32_t x = (tx_dx + trx_x) & 2047, y = (tx_dy + trx_y) & 2047; __VA_ARGS__; \
        if (++trx_x >= (int)tx_rrw) { trx_x = 0; if (++trx_y >= (int)tx_rrh) { trx_done(); break; } } }
    const uint8_t *p8 = (const uint8_t *)d; const uint16_t *p16 = (const uint16_t *)d;
    if (tx_dpsm == CT32) image_ct32((const uint32_t *)d, 2 * n);
    else if (tx_dpsm == T8) IMG_LOOP(8 * n, vram8[a8(tx_dbp, tx_dbw, x, y)] = p8[i])
    else if (tx_dpsm == T4) image_t4(p8, 16 * n);
    else if (tx_dpsm == CT16) IMG_LOOP(4 * n, vram16[a16(tx_dbp, tx_dbw, x, y, 0, 0)] = p16[i])
    else for (int i = 0; i < n && trx_dir == 0; i++) hwreg_(d[i]);
#undef IMG_LOOP
}

#ifdef __ARM_NEON
/* CON_IMGCHECK=1: the NEON uploads against the per-pixel loops, on random rectangles cut into random pieces, then both timed */
void gs_imgcheck(void) {
    enum { N = 512 * 512 * 4 }; static const uint8_t fm[3] = {CT32, T8, T4};
    uint8_t *src = malloc(N), *ref = malloc(sizeof gs_vram); int bad = 0, gpu = gs_gpu; uint32_t s = 1;
#define RND(m) ((s = s * 1103515245u + 12345u) >> 8) % (m)
    if (!src || !ref) { free(src); free(ref); return; }
    for (int i = 0; i < N; i++) src[i] = (uint8_t)(RND(256));
    gs_gpu = 0;                                              /* local memory only: no render target bookkeeping */
    for (int it = 0; it < 603; it++) {
        int big = it >= 600; uint64_t ns[2];
        tx_dpsm = fm[it % 3]; tx_dbp = big ? 0 : RND(0x4000); tx_dbw = big ? 8 : 2 + 2 * (RND(4));
        uint32_t g = tx_dpsm == T4 ? 32 : tx_dpsm == T8 ? 16 : 8;
        tx_rrw = big ? 512 : RND(4) ? g * (1 + RND(8)) : 8 * (1 + RND(20)); tx_rrh = big ? 512 : 1 + RND(70);
        tx_dx = big ? 0 : RND(4) ? g * (RND(4)) : 2 * (RND(40)); tx_dy = big ? 0 : RND(3) ? 4 * (RND(20)) : RND(60);
        int nw = (int)((tx_rrw * tx_rrh * (tx_dpsm == T4 ? 1 : tx_dpsm == T8 ? 2 : 8) / 2 + 7) / 8); uint32_t s0 = s;
        for (int f = 0; f < 2; f++) {
            memset(gs_vram, 0x5a, sizeof gs_vram); s = s0; img_fast = f; trx_dir = 0; trx_x = trx_y = 0;
            uint64_t t = k_now_ns();
            for (int o = 0; o < nw;) { int k = big ? nw : 1 + RND(400); if (k > nw - o) k = nw - o; gs_image((const uint64_t *)src + o, k); o += k; }
            ns[f] = k_now_ns() - t;
            if (!f) memcpy(ref, gs_vram, sizeof gs_vram);
            else if (memcmp(ref, gs_vram, sizeof gs_vram)) { if (!bad++) fprintf(stderr, "[imgcheck] WRONG: psm %x bp %x bw %u at %u,%u size %ux%u\n", tx_dpsm, tx_dbp, tx_dbw, tx_dx, tx_dy, tx_rrw, tx_rrh); }
        }
        if (big) fprintf(stderr, "[imgcheck] psm %x 512x512: loops %.2f ms, NEON %.2f ms\n", tx_dpsm, ns[0] / 1e6, ns[1] / 1e6);
    }
#undef RND
    fprintf(stderr, "[imgcheck] %d of 603 uploads differ\n", bad);
    memset(gs_vram, 0, sizeof gs_vram); memset(up_n, 0, sizeof up_n); memset(up_ns, 0, sizeof up_ns); memset(up_px, 0, sizeof up_px);
    trx_dir = 3; trx_x = trx_y = 0; gs_gpu = gpu; gs_writes = 0; img_fast = -1; free(src); free(ref);
}
#endif
/* A recorded transfer changes nothing until its data is complete, so its blocks are marked once, then (lu_commit_cur).
   If something looks at GS memory before that, or the data ends up written directly, the start's marks are made now. */
static void trx_mark_start(void) { WS(15);
    if (trx_b1 >= trx_b0 && trx_b1 < 16384) {                /* the span is wider than the rect */
        memcpy(tag_save + trx_b0, blk_tag + trx_b0, (trx_b1 - trx_b0 + 1) * 4); trx_saved = 1; }
    clr_code = 1; gpu_vram_written(trx_b0, trx_b1); clr_code = 3;
}
static void trx_late_start(void) { trx_pend = 0; txf_late++; trx_mark_start(); }
/* transfers that were not recorded, by shape (CON_TIMING) */
static struct { uint32_t f, bw, x, y, w, h, n; } eg_t[64]; static unsigned long eg_lost;
static void eg_count(void) {
    for (int i = 0; i < 64; i++) {
        if (!eg_t[i].n) { eg_t[i].f = tx_dpsm; eg_t[i].bw = tx_dbw; eg_t[i].x = tx_dx; eg_t[i].y = tx_dy; eg_t[i].w = tx_rrw; eg_t[i].h = tx_rrh; }
        if (eg_t[i].f == tx_dpsm && eg_t[i].bw == tx_dbw && eg_t[i].x == tx_dx && eg_t[i].y == tx_dy && eg_t[i].w == tx_rrw && eg_t[i].h == tx_rrh) { eg_t[i].n++; return; }
    }
    eg_lost++;
}
static void txf_stats(void) {
    fprintf(stderr, "  [txfast] %s: palettes kept %lu, new %lu, untagged %lu, flushed first %lu; transfers: marked early %lu, written directly after all %lu; check %lu right, %lu wrong\n",
            txf_on ? "on" : "off", txf_hit, txf_miss, txf_untag, txf_nodefer, txf_late, txf_one, txf_ok, txf_bad);
    fprintf(stderr, "  [dense] transfers marked in stretches %lu (%lu blocks in %lu), by the layout %lu (%lu), block by block %lu (%lu); layouts worked out %lu, all forgotten %lu times\n", dn_n[0], dn_b[0], dn_r, dn_n[1], dn_b[1], dn_n[2], dn_b[2], tl_new, tl_reset); tl_new = tl_reset = 0; dn_r = 0; memset(dn_n, 0, sizeof dn_n); memset(dn_b, 0, sizeof dn_b);
    fprintf(stderr, "  [uptail] %s: %lu recorded with a partial last row, %lu blocks tagged by their bytes; pending blocks written out for a tag of their own %lu; part blocks kept pending %lu (over a pending one %lu, over another part one %lu), written at once %lu, put together later %lu, what lay below written out %lu\n", upt_on ? "on" : "off", upt_n, upt_btag, tag_own, pt_n[0], pt_n[1], pt_n[2], pt_n[3], pt_n[4], pt_n[5]); upt_n = upt_btag = tag_own = 0; memset(pt_n, 0, sizeof pt_n);
    fprintf(stderr, "  [clutlu] palettes read from their upload %lu, from GS memory %lu\n", cl_lu, cl_vr); cl_lu = cl_vr = 0;
    txf_hit = txf_miss = txf_untag = txf_nodefer = txf_late = txf_one = 0;
    fprintf(stderr, "  [txfast] not recorded (format/width x,y size: count), %lu more:", eg_lost); eg_lost = 0;
    for (int n = 0; n < 8; n++) { int b = -1; for (int i = 0; i < 64; i++) if (eg_t[i].n && (b < 0 || eg_t[i].n > eg_t[b].n)) b = i;
        if (b < 0) break; fprintf(stderr, " %02x/%u %u,%u %ux%u: %u,", eg_t[b].f, eg_t[b].bw, eg_t[b].x, eg_t[b].y, eg_t[b].w, eg_t[b].h, eg_t[b].n); eg_t[b].n = 0; }
    fprintf(stderr, "\n"); memset(eg_t, 0, sizeof eg_t);
}
static uint64_t ts_ns[6]; static unsigned long ts_n, ts_ev; static uint64_t ts_evw;   /* CON_GSPHASE: transfer start by part */
#define TS(k) do { if (tst) { uint64_t z_ = k_now_ns(); ts_ns[k] += z_ - tst; tst = z_; } } while (0)
int gs_runlog;                                              /* CON_RUNLOG=1: the transfers of each texture list the first time it comes (gif.c run_feed) */
static void trx_start(uint32_t dir) { WS(16);
    if (__builtin_expect(gs_runlog, 0)) fprintf(stderr, " %x/%d:%x %d,%d %dx%d%s;", F(bitbltbuf, 32, 14), F(bitbltbuf, 48, 6), F(bitbltbuf, 56, 6), F(trxpos, 32, 11), F(trxpos, 48, 11), F(trxreg, 0, 12), F(trxreg, 32, 12), lu_cur_active ? " CUT" : "");
    extern int gph_on; uint64_t tst = gph_on > 0 ? k_now_ns() : 0; ts_n++;
    txf_tick();
    if (lu_cur_active) lu_flush_cur();
    trx_pend = 0;
    trx_dir = dir & 3; trx_x = trx_y = 0; trx_bn = 0; trx_saved = 0;
    tx_dbp = F(bitbltbuf, 32, 14); tx_dbw = F(bitbltbuf, 48, 6); tx_dpsm = F(bitbltbuf, 56, 6);
    tx_rrw = F(trxreg, 0, 12); tx_rrh = F(trxreg, 32, 12); tx_dx = F(trxpos, 32, 11); tx_dy = F(trxpos, 48, 11);
    lu_ref_dir = trx_dir; lu_ref_x = lu_ref_y = lu_ref_bn = 0;
    lu_ref_dbp = tx_dbp; lu_ref_dbw = tx_dbw; lu_ref_dpsm = tx_dpsm;
    lu_ref_rrw = tx_rrw; lu_ref_rrh = tx_rrh; lu_ref_dx = tx_dx; lu_ref_dy = tx_dy;
    if (gs_gpu && trx_dir == 2 && gpu_sh_copy(F(bitbltbuf, 0, 14), F(bitbltbuf, 16, 6), F(bitbltbuf, 24, 6), F(trxpos, 0, 11), F(trxpos, 16, 11),
            F(bitbltbuf, 32, 14), F(bitbltbuf, 48, 6), F(bitbltbuf, 56, 6), F(trxpos, 32, 11), F(trxpos, 48, 11), F(trxreg, 0, 12), F(trxreg, 32, 12))) {
        trx_dir = 3; return;                              /* copied on the GPU into the shadow (gs_gpu.inc) */
    }
    if (gs_gpu) {
        if (!lu_inited) lu_init();
        TS(0); gpu_flush(); TS(1);
        uint32_t dx = F(trxpos, 32, 11), dy = F(trxpos, 48, 11), w = F(trxreg, 0, 12), h = F(trxreg, 32, 12);
        uint32_t sx = F(trxpos, 0, 11), sy = F(trxpos, 16, 11);
        if (trx_dir != 0) { uint32_t s0, s1; blk_range(F(bitbltbuf, 24, 6), F(bitbltbuf, 0, 14), F(bitbltbuf, 16, 6), sx, sy, sx + w - 1, sy + h - 1, &s0, &s1); (void)s0; (void)s1; gpu_vram_need_rect(F(bitbltbuf, 24, 6), F(bitbltbuf, 0, 14), F(bitbltbuf, 16, 6), sx, sy, sx + w - 1, sy + h - 1);
            if (DBGENV("CON_GPULOG")) fprintf(stderr, "[gpu] transfer dir %d src %x/%d psm %x (%d,%d) -> dst %x/%d psm %x (%d,%d) %dx%d\n", trx_dir,
                F(bitbltbuf, 0, 14), F(bitbltbuf, 16, 6), F(bitbltbuf, 24, 6), sx, sy, F(bitbltbuf, 32, 14), F(bitbltbuf, 48, 6), F(bitbltbuf, 56, 6), dx, dy, w, h); }
        if (trx_dir == 0 || trx_dir == 2) {
            img_carry_n = 0; trx_first = 1; trx_tl = NULL;
            int rec = trx_dir == 0 && lu_eligible(), bbw = 0, bbh = 0;
            if (rec) { trx_blk((int)tx_dpsm & 63, &bbw, &bbh); trx_tl = trx_layout((int)tx_dpsm & 63, (uint32_t)bbw, (uint32_t)bbh); }
            if (trx_tl) { trx_b0 = tx_dbp + trx_tl->a0; trx_b1 = tx_dbp + trx_tl->a1; if (trx_b1 > 16383) trx_b1 = 16383; if (trx_b0 > 16383) trx_b0 = 16383; }
            else blk_range(F(bitbltbuf, 56, 6), F(bitbltbuf, 32, 14), F(bitbltbuf, 48, 6), dx, dy, dx + w - 1, dy + h - 1, &trx_b0, &trx_b1);
            if (rec && txf_on) { sh_overwritten(trx_b0, trx_b1); trx_pend = 1; }   /* the shadow goes back before the new data comes */
            else if (rec) trx_mark_start();
            TS(2);
            if (trx_dir == 0 && !rec) eg_count();
            if (rec) { TS(3); lu_begin_cur(); TS(4);
                /* (23 Dec) what its commit will touch, fetched while its data is noted: big tables, a miss each (~9 us a commit on the Vita) */
                __builtin_prefetch(&up_u[tx_dbp & 16383], 1); __builtin_prefetch(&up_nd[un_h & (UN_N - 1)], 1); __builtin_prefetch(&lu_tab[(lu_head + 1) & LU_MASK], 1);
                if (trx_b0 < 16384) { uint32_t o = blk_lu[trx_b0]; __builtin_prefetch(&blk_lu[trx_b0 + 16], 1); if (o != LU_NONE) { __builtin_prefetch(&lu_tab[o & LU_MASK], 1); } } }
            else {                                          /* first what is pending there goes (a block written out gets its old tag), then the marks */
                if (trx_dir == 0 && !lu_off && lu_eager_dest()) lu_st_eager_tx++;
                else { int w0 = lu_why; lu_why = 5; lu_materialize(trx_b0, trx_b1); lu_why = w0; if (trx_dir == 0) lu_st_eager_tx++; TS(5); }
                trx_mark_start();
            }
        }
    }
    if (DBGENV("CON_RTLOG")) { static uint64_t seen[128]; static int ns; extern unsigned long long hw_frames;
        uint64_t k = bitbltbuf ^ (uint64_t)trx_dir << 62 ^ trxreg * 31;
        int f = 0; for (int i = 0; i < ns; i++) if (seen[i] == k) f = 1;
        if (!f && ns < 128) { seen[ns++] = k;
            fprintf(stderr, "[rt] frame %llu transfer dir %d src %x/%d psm %x (%d,%d) -> dst %x/%d psm %x (%d,%d) %dx%d\n", hw_frames, trx_dir,
                F(bitbltbuf, 0, 14), F(bitbltbuf, 16, 6), F(bitbltbuf, 24, 6), F(trxpos, 0, 11), F(trxpos, 16, 11),
                F(bitbltbuf, 32, 14), F(bitbltbuf, 48, 6), F(bitbltbuf, 56, 6), F(trxpos, 32, 11), F(trxpos, 48, 11), F(trxreg, 0, 12), F(trxreg, 32, 12)); } }
    { uint32_t dbp = F(bitbltbuf, 32, 14);
      if (dbp >= 0x3400 && dbp < 0x3580 && DBGENV("CON_GSLOG")) { static int k; if (k++ < 30)
        fprintf(stderr, "[gs] transfer dir %d: src %x/%d psm %x (%d,%d) -> dst %x/%d psm %x (%d,%d) size %dx%d\n", trx_dir,
            F(bitbltbuf, 0, 14), F(bitbltbuf, 16, 6), F(bitbltbuf, 24, 6), F(trxpos, 0, 11), F(trxpos, 16, 11),
            dbp, F(bitbltbuf, 48, 6), F(bitbltbuf, 56, 6), F(trxpos, 32, 11), F(trxpos, 48, 11), F(trxreg, 0, 12), F(trxreg, 32, 12)); } }
    if (trx_dir == 2) {                                   /* local -> local */
        uint32_t sbp = F(bitbltbuf, 0, 14), sbw = F(bitbltbuf, 16, 6), spsm = F(bitbltbuf, 24, 6);
        uint32_t dbp = F(bitbltbuf, 32, 14), dbw = F(bitbltbuf, 48, 6), dpsm = F(bitbltbuf, 56, 6);
        uint32_t sx = F(trxpos, 0, 11), sy = F(trxpos, 16, 11), dx = F(trxpos, 32, 11), dy = F(trxpos, 48, 11);
        uint32_t w = F(trxreg, 0, 12), h = F(trxreg, 32, 12);
        for (uint32_t y = 0; y < h; y++)
            for (uint32_t x = 0; x < w; x++)
                px_wr(dpsm, dbp, dbw, (dx + x) & 2047, (dy + y) & 2047, px_rd(spsm, sbp, sbw, (sx + x) & 2047, (sy + y) & 2047));
        trx_dir = 3;
        if (gs_gpu) gpu_vram_written(trx_b0, trx_b1);
    } else if (trx_dir == 1) {
        static int warned;
        if (!warned++) fprintf(stderr, "[gs] local->host transfer not supported\n");
        trx_dir = 3;
    }
}

/* ---------------- drawing ---------------- */
typedef struct {
    int x, y;                  /* 12.4 fixed, offset already subtracted */
    uint32_t z;
    float r, g, b, a, f;
    float s, t, q;             /* STQ */
    float u, v;                /* UV in texels */
    uint32_t rgba;             /* r, g, b, a bytes: the GPU path's colour (r..a above: the software rasterizer's) */
} Vtx;
static Vtx vq[3]; static int vn;
static uint32_t vq_gen[3];                   /* st_gen at which gs_gpu.inc converted vq[i]; 0 = stale */
static void vq_shift(int to, int from);

/* per-draw state */
static struct {
    Ctx *c;
    int tme, fge, abe, iip, fst;
    int fpsm; uint32_t fbp, fbw, fbmsk;
    int zpsm; uint32_t zbp; int zmsk, zte, ztst;
    int ate, atst, aref, afail, date, datm;
    int ba, bb, bc, bd; uint32_t bfix;
    int tpsm, tw, th, tcc, tfx, cpsm, csa; uint32_t tbp, tbw;
    int wms, wmt, minu, maxu, minv, maxv, linear;
    int mxl, mmin, lcm, lsh; float k; uint32_t mtbp[7], mtbw[7];
    int sx0, sx1, sy0, sy1;
} D;

static inline uint32_t from16(uint32_t v) {
    uint32_t r = (v & 31) << 3, g = ((v >> 5) & 31) << 3, b = ((v >> 10) & 31) << 3;
    uint32_t a = (v & 0x8000) ? F(texa, 32, 8) : ((texa & 0x8000) && !(v & 0x7fff)) ? 0 : F(texa, 0, 8);
    return r | g << 8 | b << 16 | a << 24;
}
static inline uint32_t to16(uint32_t c) {
    return ((c >> 3) & 31) | ((c >> 11) & 31) << 5 | ((c >> 19) & 31) << 10 | ((c >> 31) & 1) << 15;
}

static uint32_t texel(int l, int u, int v) {
    int tw = D.tw >> l, th = D.th >> l;
    if (tw < 1) tw = 1; if (th < 1) th = 1;
    u = D.wms == 0 ? u & (tw - 1) : D.wms == 1 ? (u < 0 ? 0 : u >= tw ? tw - 1 : u)
      : D.wms == 2 ? (u < (D.minu >> l) ? (D.minu >> l) : u > (D.maxu >> l) ? (D.maxu >> l) : u) : ((u & (D.minu >> l)) | (D.maxu >> l));
    v = D.wmt == 0 ? v & (th - 1) : D.wmt == 1 ? (v < 0 ? 0 : v >= th ? th - 1 : v)
      : D.wmt == 2 ? (v < (D.minv >> l) ? (D.minv >> l) : v > (D.maxv >> l) ? (D.maxv >> l) : v) : ((v & (D.minv >> l)) | (D.maxv >> l));
    uint32_t x = (uint32_t)u & 2047, y = (uint32_t)v & 2047;
    uint32_t raw = px_rd(D.tpsm, D.mtbp[l], D.mtbw[l], x, y);
    switch (D.tpsm) {
    case CT32: return raw;
    case CT24: return (raw & 0xffffff) | (((texa & 0x8000) && !(raw & 0xffffff)) ? 0 : F(texa, 0, 8) << 24);
    case CT16: case CT16S: return from16(raw);
    case T8: case T8H: case T4: case T4HL: case T4HH: {
        if (D.cpsm == 0 || D.cpsm == 1) {
            int i = (D.tpsm == T8 || D.tpsm == T8H) ? (int)raw : D.csa % 16 * 16 + (int)raw;
            return clut[i & 255] | (uint32_t)clut[256 + (i & 255)] << 16;
        }
        int i = (D.tpsm == T8 || D.tpsm == T8H) ? (int)raw : D.csa * 16 + (int)raw;
        return from16(clut[i & 511]);
    }
    }
    return raw;
}

static uint32_t sample(float u, float v, float q) {
    int linear = D.linear, lv = 0;
    if (D.mxl > 0 || D.mmin) {
        float lod = D.lcm ? D.k : log2f(1.0f / (fabsf(q) > 1e-20f ? fabsf(q) : 1e-20f)) * (float)(1 << D.lsh) + D.k;
        if (lod > 0) {                                               /* minification */
            linear = D.mmin == 1 || D.mmin >= 4;
            if (D.mmin >= 2) {
                int l = (int)(lod + 0.5f);
                lv = l > D.mxl ? D.mxl : l;
                if (lv) { float sc = 1.0f / (float)(1 << lv); u *= sc; v *= sc; }
            }
        }
    }
    if (!linear) return texel(lv, (int)floorf(u), (int)floorf(v));
    u -= 0.5f; v -= 0.5f;
    int iu = (int)floorf(u), iv = (int)floorf(v);
    int fu = (int)((u - iu) * 256), fv = (int)((v - iv) * 256);
    uint32_t c00 = texel(lv, iu, iv), c10 = texel(lv, iu + 1, iv), c01 = texel(lv, iu, iv + 1), c11 = texel(lv, iu + 1, iv + 1);
    uint32_t out = 0;
    for (int s = 0; s < 32; s += 8) {
        int a = (c00 >> s) & 255, b = (c10 >> s) & 255, c = (c01 >> s) & 255, d = (c11 >> s) & 255;
        int top = a * (256 - fu) + b * fu, bot = c * (256 - fu) + d * fu;
        out |= (uint32_t)(((top * (256 - fv) + bot * fv) >> 16) & 255) << s;
    }
    return out;
}

/* One fragment through the pixel pipeline. Colors 0-255, alpha 0-255 (0x80 = 1.0). */
uint32_t gs_cur_prog;
static void frag(int x, int y, uint32_t z, int r, int g, int b, int a, float u, float v, float q, int fog) {
    if (x < D.sx0 || x > D.sx1 || y < D.sy0 || y > D.sy1) return;
    if (D.tme) {
        uint32_t t = sample(u, v, q);
        { static int vis = -1; if (vis < 0) vis = getenv("CON_UVVIS") ? atoi(getenv("CON_UVVIS")) : 0;
          if (vis == 2 && (prim & 7) >= 3 && (prim & 7) <= 5) { uint32_t h = gs_cur_prog * 2654435761u; t = (h >> 8 & 255) | (h >> 16 & 255) << 8 | (h >> 24) << 16 | 0x80u << 24; }
          if (vis == 1 && (prim & 7) >= 3 && (prim & 7) <= 5) { float uu = D.fst ? u : u, vv = v; int cu = (int)(uu / D.tw * 255) & 255, cv = (int)(vv / D.th * 255) & 255; t = cu | cv << 8 | 0x80u << 24; } }
        int tr = t & 255, tg = (t >> 8) & 255, tb = (t >> 16) & 255, ta = t >> 24;
        switch (D.tfx) {
        case 0: r = tr * r >> 7; g = tg * g >> 7; b = tb * b >> 7; if (D.tcc) a = ta * a >> 7; break;
        case 1: r = tr; g = tg; b = tb; if (D.tcc) a = ta; break;
        case 2: r = (tr * r >> 7) + a; g = (tg * g >> 7) + a; b = (tb * b >> 7) + a; if (D.tcc) a = ta + a; break;
        default: r = (tr * r >> 7) + a; g = (tg * g >> 7) + a; b = (tb * b >> 7) + a; if (D.tcc) a = ta; break;
        }
        if (r > 255) r = 255; if (g > 255) g = 255; if (b > 255) b = 255; if (a > 255) a = 255;
    }
    if (D.fge) {
        int fr = F(fogcol, 0, 8), fgc = F(fogcol, 8, 8), fb = F(fogcol, 16, 8);
        r = (fog * r + (255 - fog) * fr) >> 8; g = (fog * g + (255 - fog) * fgc) >> 8; b = (fog * b + (255 - fog) * fb) >> 8;
    }
    int write_fb = 1, write_z = !D.zmsk, rgb_only = 0;
    if (D.ate) {
        int pass;
        switch (D.atst) {
        case 0: pass = 0; break; case 1: pass = 1; break;
        case 2: pass = a < D.aref; break; case 3: pass = a <= D.aref; break;
        case 4: pass = a == D.aref; break; case 5: pass = a >= D.aref; break;
        case 6: pass = a > D.aref; break; default: pass = a != D.aref; break;
        }
        { static int afv = -1; if (afv < 0) afv = getenv("CON_AFVIS") != NULL;
          if (afv && !pass && D.tme && (prim & 7) >= 3 && (prim & 7) <= 5) { pass = 1; r = 255; g = 0; b = 255; } }
        if (!pass) switch (D.afail) {
            case 0: return;
            case 1: write_z = 0; break;
            case 2: write_fb = 0; break;
            default: write_z = 0; rgb_only = 1; break;
            }
    }
    int is16 = D.fpsm == CT16 || D.fpsm == CT16S;
    uint32_t fx = (uint32_t)x & 2047, fy = (uint32_t)y & 2047;
    uint32_t dst = px_rd(D.fpsm, D.fbp, D.fbw, fx, fy);
    uint32_t dc = is16 ? (((dst & 31) << 3) | (((dst >> 5) & 31) << 11) | (((dst >> 10) & 31) << 19) | ((dst & 0x8000) ? 0x80000000u : 0)) : dst;
    if (D.fpsm == CT24) dc = (dc & 0xffffff) | 0x80000000u;
    if (D.date) { int abit = is16 ? (dst >> 15) & 1 : (int)(dst >> 31); if (abit != D.datm) return; }
    if (D.zte) {
        uint32_t zmax = D.zpsm == Z32 ? 0xffffffffu : D.zpsm == Z24 ? 0xffffff : 0xffff;
        if (z > zmax) z = zmax;
        if (D.ztst != 1) {
            if (D.ztst == 0) return;
            uint32_t zd = px_rd(D.zpsm, D.zbp, D.fbw, fx, fy);
            if (D.zpsm == Z24) zd &= 0xffffff;
            if (D.ztst == 2 ? z < zd : z <= zd) return;
        }
    } else write_z = 0;
    if (D.abe && (!(pabe & 1) || (a & 0x80))) {
        int dr = dc & 255, dg = (dc >> 8) & 255, db = (dc >> 16) & 255, ad = dc >> 24;
        int A[3] = {r, dr, 0}, Bv[3] = {g, dg, 0}, Cv[3] = {b, db, 0};
        int cc = D.bc == 0 ? a : D.bc == 1 ? ad : (int)D.bfix;
        int ia = D.ba > 2 ? 2 : D.ba, ib = D.bb > 2 ? 2 : D.bb, id = D.bd > 2 ? 2 : D.bd;
        r = ((A[ia] - A[ib]) * cc >> 7) + A[id];
        g = ((Bv[ia] - Bv[ib]) * cc >> 7) + Bv[id];
        b = ((Cv[ia] - Cv[ib]) * cc >> 7) + Cv[id];
    }
    if (colclamp & 1) {
        r = r < 0 ? 0 : r > 255 ? 255 : r; g = g < 0 ? 0 : g > 255 ? 255 : g; b = b < 0 ? 0 : b > 255 ? 255 : b;
    } else { r &= 255; g &= 255; b &= 255; }
    a &= 255;
    if (D.c->fba & 1) a |= 0x80;
    if (write_fb) {
        uint32_t c = (uint32_t)r | (uint32_t)g << 8 | (uint32_t)b << 16 | (uint32_t)a << 24;
        uint32_t m = D.fbmsk | (rgb_only ? 0xff000000u : 0);
        c = (c & ~m) | (dc & m);
        px_wr(D.fpsm, D.fbp, D.fbw, fx, fy, is16 ? to16(c) : c);
    }
    if (write_z) px_wr(D.zpsm, D.zbp, D.fbw, fx, fy, z);
}

static void setup_draw(void) { WS(17);
    uint32_t p = (prmodecont & 1) ? (uint32_t)prim : ((uint32_t)prim & 7) | ((uint32_t)prmode & 0x7f8);
    Ctx *c = &ctx[(p >> 9) & 1];
    D.c = c;
    D.iip = (p >> 3) & 1; D.tme = (p >> 4) & 1; D.fge = (p >> 5) & 1; D.abe = (p >> 6) & 1; D.fst = (p >> 8) & 1;
    D.fbp = F(c->frame, 0, 9) * 32; D.fbw = F(c->frame, 16, 6); D.fpsm = F(c->frame, 24, 6); D.fbmsk = F(c->frame, 32, 32);
    D.zbp = F(c->zbuf, 0, 9) * 32; D.zpsm = F(c->zbuf, 24, 4) | 0x30; D.zmsk = F(c->zbuf, 32, 1);
    D.ate = F(c->test, 0, 1); D.atst = F(c->test, 1, 3); D.aref = F(c->test, 4, 8); D.afail = F(c->test, 12, 2);
    D.date = F(c->test, 14, 1); D.datm = F(c->test, 15, 1); D.zte = F(c->test, 16, 1); D.ztst = F(c->test, 17, 2);
    D.ba = F(c->alpha, 0, 2); D.bb = F(c->alpha, 2, 2); D.bc = F(c->alpha, 4, 2); D.bd = F(c->alpha, 6, 2); D.bfix = F(c->alpha, 32, 8);
    D.tbp = F(c->tex0, 0, 14); D.tbw = F(c->tex0, 14, 6); D.tpsm = F(c->tex0, 20, 6);
    int tw = F(c->tex0, 26, 4), th = F(c->tex0, 30, 4);
    D.tw = 1 << (tw > 10 ? 10 : tw); D.th = 1 << (th > 10 ? 10 : th);
    D.tcc = F(c->tex0, 34, 1); D.tfx = F(c->tex0, 35, 2); D.cpsm = F(c->tex0, 51, 4); D.csa = F(c->tex0, 56, 5);
    D.wms = F(c->clamp, 0, 2); D.wmt = F(c->clamp, 2, 2);
    D.minu = F(c->clamp, 4, 10); D.maxu = F(c->clamp, 14, 10); D.minv = F(c->clamp, 24, 10); D.maxv = F(c->clamp, 34, 10);
    D.linear = F(c->tex1, 5, 1);
    D.lcm = F(c->tex1, 0, 1); D.mxl = F(c->tex1, 2, 3); if (D.mxl > 6) D.mxl = 6;
    D.mmin = F(c->tex1, 6, 3); D.lsh = F(c->tex1, 19, 2);
    D.k = (float)((int32_t)(F(c->tex1, 32, 12) << 20) >> 20) / 16.0f;
    D.mtbp[0] = D.tbp; D.mtbw[0] = D.tbw;
    if (D.mxl) {
        if (F(c->tex1, 9, 1)) {                                         /* MTBA: levels 1-3 follow level 0 */
            static const int bpp[64] = {[CT32] = 32, [CT24] = 32, [CT16] = 16, [CT16S] = 16, [T8] = 8, [T4] = 4, [T8H] = 32, [T4HL] = 32, [T4HH] = 32};
            uint32_t bp = D.tbp, bw = D.tbw; int w = D.tw, h = D.th, b = bpp[D.tpsm] ? bpp[D.tpsm] : 32;
            for (int l = 1; l <= 3; l++) {
                bp += (uint32_t)((long)w * h * b / 8 / 256); w >>= 1; h >>= 1; bw = bw > 1 ? bw >> 1 : 1;
                D.mtbp[l] = bp; D.mtbw[l] = bw;
            }
        } else {
            D.mtbp[1] = F(c->miptbp1, 0, 14); D.mtbw[1] = F(c->miptbp1, 14, 6);
            D.mtbp[2] = F(c->miptbp1, 20, 14); D.mtbw[2] = F(c->miptbp1, 34, 6);
            D.mtbp[3] = F(c->miptbp1, 40, 14); D.mtbw[3] = F(c->miptbp1, 54, 6);
        }
        D.mtbp[4] = F(c->miptbp2, 0, 14); D.mtbw[4] = F(c->miptbp2, 14, 6);
        D.mtbp[5] = F(c->miptbp2, 20, 14); D.mtbw[5] = F(c->miptbp2, 34, 6);
        D.mtbp[6] = F(c->miptbp2, 40, 14); D.mtbw[6] = F(c->miptbp2, 54, 6);
    }
    D.sx0 = F(c->scissor, 0, 11); D.sx1 = F(c->scissor, 16, 11); D.sy0 = F(c->scissor, 32, 11); D.sy1 = F(c->scissor, 48, 11);
    if (D.fbw == 0) D.fbw = 1;
}

static inline void tex_at(const Vtx *v, float *u, float *w) {
    if (D.fst) { *u = v->u; *w = v->v; }
    else { float q = v->q != 0 ? v->q : 1e-6f; *u = v->s / q * D.tw; *w = v->t / q * D.th; }
}

/* ---- row-parallel execution of large primitives: rows of one primitive never overlap ---- */
#include <pthread.h>
#define GS_WORKERS 7
typedef void (*RowFn)(const void *st, int y0, int y1);
static struct { pthread_mutex_t m; pthread_cond_t go, done; int gen, left, started; RowFn fn; const void *st; int y0, y1; } P =
    {PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, PTHREAD_COND_INITIALIZER};
static void slice(int k, int *a, int *b) { int h = P.y1 - P.y0; *a = P.y0 + h * k / (GS_WORKERS + 1); *b = P.y0 + h * (k + 1) / (GS_WORKERS + 1); }
static void *gs_worker(void *arg) {
    int k = (int)(intptr_t)arg, seen = 0;
    for (;;) {
        pthread_mutex_lock(&P.m);
        while (P.gen == seen) pthread_cond_wait(&P.go, &P.m);
        seen = P.gen;
        pthread_mutex_unlock(&P.m);
        int a, b; slice(k, &a, &b);
        if (a < b) P.fn(P.st, a, b);
        pthread_mutex_lock(&P.m);
        if (--P.left == 0) pthread_cond_signal(&P.done);
        pthread_mutex_unlock(&P.m);
    }
    return NULL;
}
static void run_rows(RowFn fn, const void *st, int y0, int y1, long pixels) {   /* rows [y0, y1) */
    if (pixels < 16384 || y1 - y0 < 16) { fn(st, y0, y1); return; }
    if (!P.started) {
        P.started = 1;
        for (int k = 1; k <= GS_WORKERS; k++) { pthread_t t; pthread_create(&t, NULL, gs_worker, (void *)(intptr_t)k); }
    }
    pthread_mutex_lock(&P.m);
    P.fn = fn; P.st = st; P.y0 = y0; P.y1 = y1; P.left = GS_WORKERS; P.gen++;
    pthread_cond_broadcast(&P.go);
    pthread_mutex_unlock(&P.m);
    int a, b; slice(0, &a, &b);
    if (a < b) fn(st, a, b);
    pthread_mutex_lock(&P.m);
    while (P.left) pthread_cond_wait(&P.done, &P.m);
    pthread_mutex_unlock(&P.m);
}

typedef struct { int x0, y0, px0, px1; float u0, v0, dudx, dvdy; uint32_t z; int r, g, b, a, f; float q; } SpriteSt;
static void sprite_rows(const void *p, int ya, int yb) {
    const SpriteSt *s = p;
    for (int y = ya; y < yb; y++) {
        float v = s->v0 + (y * 16 - s->y0) * s->dvdy / 16.0f;
        for (int x = s->px0; x < s->px1; x++) {
            float u = s->u0 + (x * 16 - s->x0) * s->dudx / 16.0f;
            frag(x, y, s->z, s->r, s->g, s->b, s->a, u, v, s->q, s->f);
        }
    }
}

static void draw_sprite(const Vtx *a, const Vtx *b) {
    int x0 = a->x, x1 = b->x, y0 = a->y, y1 = b->y;
    float u0, v0, u1, v1;
    tex_at(a, &u0, &v0); tex_at(b, &u1, &v1);
    if (x0 > x1) { int t = x0; x0 = x1; x1 = t; float f = u0; u0 = u1; u1 = f; }
    if (y0 > y1) { int t = y0; y0 = y1; y1 = t; float f = v0; v0 = v1; v1 = f; }
    int px0 = (x0 + 15) >> 4, px1 = (x1 + 15) >> 4, py0 = (y0 + 15) >> 4, py1 = (y1 + 15) >> 4;
    if (px0 < D.sx0) px0 = D.sx0; if (px1 > D.sx1 + 1) px1 = D.sx1 + 1;
    if (py0 < D.sy0) py0 = D.sy0; if (py1 > D.sy1 + 1) py1 = D.sy1 + 1;
    if (px0 >= px1 || py0 >= py1) return;
    SpriteSt s = {x0, y0, px0, px1, u0, v0, x1 > x0 ? (u1 - u0) * 16.0f / (x1 - x0) : 0, y1 > y0 ? (v1 - v0) * 16.0f / (y1 - y0) : 0,
                  b->z, (int)b->r, (int)b->g, (int)b->b, (int)b->a, (int)b->f, b->q};
    if (DBGENV("CON_GSLOG") && (px1 - px0) * (py1 - py0) > 20000) {
        static uint64_t seen[64]; static int ns;
        uint64_t key = (uint64_t)D.fbp << 40 ^ (uint64_t)D.tbp << 20 ^ D.tme << 1 ^ D.abe ^ (uint64_t)D.tpsm << 8 ^ (uint64_t)D.fpsm << 14 ^ (uint64_t)D.linear << 3;
        int found = 0; for (int i = 0; i < ns; i++) if (seen[i] == key) found = 1;
        if (!found && ns < 64) { seen[ns++] = key;
            fprintf(stderr, "[gs] sprite %dx%d at %d,%d fb %x/%d psm %x tme %d tex %x/%d psm %x %dx%d linear %d tfx %d abe %d (%d %d %d %d fix %d) zte %d ztst %d ate %d fst %d uv %.1f,%.1f-%.1f,%.1f rgba %d %d %d %d\n",
                px1 - px0, py1 - py0, px0, py0, D.fbp, D.fbw * 64, D.fpsm, D.tme, D.tbp, D.tbw * 64, D.tpsm, D.tw, D.th, D.linear, D.tfx,
                D.abe, D.ba, D.bb, D.bc, D.bd, D.bfix, D.zte, D.ztst, D.ate, D.fst, u0, v0, u1, v1, s.r, s.g, s.b, s.a); }
    }
    run_rows(sprite_rows, &s, py0, py1, (long)(px1 - px0) * (py1 - py0));
}

typedef struct {
    const Vtx *a, *b, *c;
    int px0, px1, py0;
    int64_t ex[3], ey[3], e0[3]; int bias[3];
    float inv, fr, fg, fb, fa, ua[3], va[3];
} TriSt;

static inline int64_t fdiv64(int64_t n, int64_t d) { int64_t q = n / d; if ((n % d != 0) && ((n < 0) != (d < 0))) q--; return q; }   /* floor */

static void tri_rows(const void *p, int ya, int yb) {
    const TriSt *t = p;
    const Vtx *a = t->a, *b = t->b, *c = t->c;
    int flat = !D.iip;
    for (int y = ya; y < yb; y++) {
        int64_t wr[3]; int xl = t->px0, xr = t->px1;
        for (int e = 0; e < 3; e++) {
            wr[e] = t->e0[e] + t->ex[e] * 16 * (y - t->py0);
            int64_t w = wr[e] + t->bias[e], step = t->ey[e] * 16;              /* w(x) = w - step * (x - px0) >= 0 */
            if (step > 0) { int64_t m = t->px0 + fdiv64(w, step); if (m < xr) xr = (int)(m < -1 ? -1 : m); }
            else if (step < 0) { int64_t m = t->px0 - fdiv64(w, step); if (m > xl) xl = (int)(m > 1 << 20 ? 1 << 20 : m); }
            else if (w < 0) { xl = 1; xr = 0; }
        }
        for (int x = xl; x <= xr; x++) {
            int64_t w0 = wr[0] - t->ey[0] * 16 * (x - t->px0), w1 = wr[1] - t->ey[1] * 16 * (x - t->px0);
            float l0 = w0 * t->inv, l1 = w1 * t->inv, l2 = 1.0f - l0 - l1;
            double zd = (double)a->z * l0 + (double)b->z * l1 + (double)c->z * l2;
            uint32_t z = zd <= 0 ? 0 : zd >= 4294967295.0 ? 0xffffffffu : (uint32_t)zd;
            int r, g, bl, al;
            if (flat) { r = (int)t->fr; g = (int)t->fg; bl = (int)t->fb; al = (int)t->fa; }
            else {
                r = (int)(a->r * l0 + b->r * l1 + c->r * l2); g = (int)(a->g * l0 + b->g * l1 + c->g * l2);
                bl = (int)(a->b * l0 + b->b * l1 + c->b * l2); al = (int)(a->a * l0 + b->a * l1 + c->a * l2);
            }
            int fog = D.fge ? (int)(a->f * l0 + b->f * l1 + c->f * l2) : 0;
            float u = 0, v = 0, q = 1;
            if (D.tme) {
                u = t->ua[0] * l0 + t->ua[1] * l1 + t->ua[2] * l2; v = t->va[0] * l0 + t->va[1] * l1 + t->va[2] * l2;
                q = a->q * l0 + b->q * l1 + c->q * l2;
                if (!D.fst) {
                    if (q == 0) q = 1e-6f;
                    u = u / q * D.tw; v = v / q * D.th;
                }
            }
            frag(x, y, z, r, g, bl, al, u, v, q, fog);
        }
    }
}

static void draw_tri(const Vtx *a, const Vtx *b, const Vtx *c) {
    { static int skip = -2; if (skip == -2) { const char *e = getenv("CON_SKIP"); skip = e ? atoi(e) : -1; }
      if (skip == 1 && D.tme && D.abe) return;
      if (skip == 2 && D.tme && !D.abe) return;
      if (skip == 3 && D.tme && D.c == &ctx[1]) return;
      if (skip == 4 && D.tme && D.c == &ctx[0] && D.abe) return; }
    int64_t area = (int64_t)(b->x - a->x) * (c->y - a->y) - (int64_t)(b->y - a->y) * (c->x - a->x);
    if (area == 0) return;
    TriSt t;
    t.fr = c->r; t.fg = c->g; t.fb = c->b; t.fa = c->a;      /* flat shading: the last vertex's color */
    if (area < 0) { const Vtx *x = b; b = c; c = x; area = -area; }
    int minx = a->x < b->x ? a->x : b->x; if (c->x < minx) minx = c->x;
    int maxx = a->x > b->x ? a->x : b->x; if (c->x > maxx) maxx = c->x;
    int miny = a->y < b->y ? a->y : b->y; if (c->y < miny) miny = c->y;
    int maxy = a->y > b->y ? a->y : b->y; if (c->y > maxy) maxy = c->y;
    int px0 = (minx + 15) >> 4, px1 = maxx >> 4, py0 = (miny + 15) >> 4, py1 = maxy >> 4;
    if (px0 < D.sx0) px0 = D.sx0; if (px1 > D.sx1) px1 = D.sx1;
    if (py0 < D.sy0) py0 = D.sy0; if (py1 > D.sy1) py1 = D.sy1;
    if (px0 > px1 || py0 > py1) return;
    const Vtx *V[3] = {a, b, c};
    t.a = a; t.b = b; t.c = c; t.px0 = px0; t.px1 = px1; t.py0 = py0;
    for (int e = 0; e < 3; e++) {                       /* edge e is opposite vertex e: from V[e+1] to V[e+2] */
        const Vtx *p = V[(e + 1) % 3], *q = V[(e + 2) % 3];
        t.ex[e] = q->x - p->x; t.ey[e] = q->y - p->y;
        t.e0[e] = t.ex[e] * ((int64_t)py0 * 16 - p->y) - t.ey[e] * ((int64_t)px0 * 16 - p->x);
        t.bias[e] = (t.ey[e] < 0 || (t.ey[e] == 0 && t.ex[e] > 0)) ? 0 : -1;   /* top-left rule */
    }
    t.inv = 1.0f / (float)area;
    for (int i = 0; i < 3; i++) { if (D.fst) { t.ua[i] = V[i]->u; t.va[i] = V[i]->v; } else { t.ua[i] = V[i]->s; t.va[i] = V[i]->t; } }
    run_rows(tri_rows, &t, py0, py1 + 1, (long)(area >> 9));
}

static void draw_line(const Vtx *a, const Vtx *b) {
    float x0 = a->x / 16.0f, y0 = a->y / 16.0f, x1 = b->x / 16.0f, y1 = b->y / 16.0f;
    int n = (int)fmaxf(fabsf(x1 - x0), fabsf(y1 - y0));
    if (n < 1) n = 1;
    float ua, va, ub, vb; tex_at(a, &ua, &va); tex_at(b, &ub, &vb);
    for (int i = 0; i <= n; i++) {
        float t = (float)i / n;
        const Vtx *cv = D.iip ? NULL : b;
        int r = cv ? (int)cv->r : (int)(a->r + (b->r - a->r) * t), g = cv ? (int)cv->g : (int)(a->g + (b->g - a->g) * t);
        int bl = cv ? (int)cv->b : (int)(a->b + (b->b - a->b) * t), al = cv ? (int)cv->a : (int)(a->a + (b->a - a->a) * t);
        uint32_t z = (uint32_t)(a->z + ((double)b->z - a->z) * t);
        frag((int)floorf(x0 + (x1 - x0) * t + 0.5f), (int)floorf(y0 + (y1 - y0) * t + 0.5f), z, r, g, bl, al,
             ua + (ub - ua) * t, va + (vb - va) * t, a->q + (b->q - a->q) * t, (int)(a->f + (b->f - a->f) * t));
    }
}

unsigned long long gs_prims;
static void gpu_prim(int type, const Vtx *a, const Vtx *b, const Vtx *c);
#define SPR_REGS 0x43431ull                      /* RGBAQ UV XYZF2 UV XYZF2: a sprite */
#define SPR_REGS2 0x5353ull                      /* UV XYZ2 UV XYZ2 */
static int sprite_run(const uint32_t *q, int loops, int col); static void gl_note(uint64_t regs, int nreg, unsigned pr, int nq);
static int strip_run(const uint32_t *q, int loops, uint64_t regs, int nreg);   /* gs_gpu.inc */
static inline int d_prim_verts(int type) { return type == 0 ? 1 : type <= 2 ? 2 : 3; }
static void __attribute__((noinline, cold)) kick_debug(int type) {   /* the per-prim debug logs, off the vertex path */
        if (DBGENV("CON_RTLOG")) {                       /* render-target / render-to-texture survey */
            static uint64_t seen[256]; static int ns; extern unsigned long long hw_frames;
            static uint32_t fbs[16]; static int nfb; int isfb = 0;
            { int f = 0; for (int i = 0; i < nfb; i++) { if (fbs[i] == D.fbp) f = 1; if (D.tme && D.tbp >= fbs[i] && D.tbp < fbs[i] + 0x800) isfb = 1; }
              if (!f && nfb < 16) fbs[nfb++] = D.fbp; }
            if (hw_frames > 2500 || isfb) {
            uint64_t k = (uint64_t)D.fbp | (uint64_t)D.fbw << 14 | (uint64_t)D.fpsm << 20 | (uint64_t)(D.zte ? D.zbp | 0x8000 : 0) << 26 |
                         (uint64_t)(D.zte ? D.zpsm : 0) << 42 | (uint64_t)(D.tme ? D.tbp | 0x8000 : 0) << 48 | (uint64_t)D.c->fba << 63;
            if (!isfb) k &= ~(0xffffull << 48);
            uint64_t k2 = k ^ (uint64_t)(D.tme ? D.tpsm : 0) * 0x9e3779b97f4a7c15ull ^ (uint64_t)D.tbw * 0x51ull ^ (uint64_t)(D.abe * 16 + D.ba * 64 + D.bb * 256 + D.bc * 1024 + D.bd * 4096) * 0x1234567ull ^ D.ate * 0x777ull ^ D.atst * 0x31ull;
            int f = 0; for (int i = 0; i < ns; i++) if (seen[i] == k2) f = 1;
            if (!f && ns < 256) { seen[ns++] = k2;
                fprintf(stderr, "[rt] frame %llu prim %d fb %x/%d psm %x msk %x | z %s %x psm %x ztst %d zmsk %d | tex %s %x/%d psm %x %dx%d cpsm %x | abe %d %d%d%d%d fix %x ate %d atst %d afail %d date %d fba %d sc %d,%d-%d,%d\n",
                    hw_frames, type, D.fbp, D.fbw, D.fpsm, D.fbmsk, D.zte ? "on" : "off", D.zbp, D.zpsm, D.ztst, D.zmsk,
                    D.tme ? "on" : "off", D.tbp, D.tbw, D.tpsm, D.tw, D.th, D.cpsm, D.abe, D.ba, D.bb, D.bc, D.bd, D.bfix, D.ate, D.atst, D.afail, D.date,
                    (int)(D.c->fba & 1), D.sx0, D.sy0, D.sx1, D.sy1); } } }
        { static int on = -1; extern unsigned long long hw_frames; if (on < 0) on = getenv("CON_TEXDUMP") != NULL;
          extern uint32_t gs_cur_prog;
          if (on && D.tme && hw_frames > 3000 && type >= 3 && type <= 5 && gs_cur_prog == 0x220 && D.c == &ctx[0]) {
            static uint64_t seen[256]; static int ns; uint64_t key = D.c->tex0 & 0x1fffffffffffffull; int f = 0;
            for (int i = 0; i < ns; i++) if (seen[i] == key) f = 1;
            if (!f && ns < 60) { seen[ns++] = key; void gs_dump_tex(int); gs_dump_tex((int)(D.c - ctx)); setup_draw(); } } }
        { extern uint32_t gs_cur_prog; extern unsigned long long hw_frames;
          static unsigned long n220; static int fl_n; if (gs_cur_prog == 0x220) n220++;
          if (n220 > 200000 && fl_n < 3000 && DBGENV("CON_FRAMELOG")) { static uint64_t last[5]; uint64_t cur[5] = {gs_cur_prog, D.c->tex0, D.c->alpha, D.c->test, prim};
            if (memcmp(cur, last, sizeof cur)) { memcpy(last, cur, sizeof cur); fl_n++;
              fprintf(stderr, "[fl] prog %x prim %llx type %d ctx %d tex0 %016llx tcc %d tfx %d alpha %d%d%d%d fix %d ate %d atst %d aref %d afail %d zte %d ztst %d zmsk %d fbp %x fbmsk %x abe %d\n",
                gs_cur_prog, (unsigned long long)prim, type, (int)(D.c - ctx), (unsigned long long)D.c->tex0, D.tcc, D.tfx, D.ba, D.bb, D.bc, D.bd, D.bfix, D.ate, D.atst, D.aref, D.afail, D.zte, D.ztst, D.zmsk, D.fbp, D.fbmsk, D.abe); } }
          if (gs_cur_prog == 0x220 && hw_frames > 3000 && DBGENV("CON_STATELOG")) { static uint64_t seen[64][4]; static int ns;
            uint64_t k0 = D.c->tex0, k1 = D.c->alpha, k2 = D.c->test, k3 = prim; int f = 0;
            for (int i = 0; i < ns; i++) if (seen[i][0] == k0 && seen[i][1] == k1 && seen[i][2] == k2 && seen[i][3] == k3) f = 1;
            if (!f && ns < 64) { seen[ns][0] = k0; seen[ns][1] = k1; seen[ns][2] = k2; seen[ns][3] = k3; ns++;
              fprintf(stderr, "[state] ctx %d prim %llx tex0 %016llx (psm %x tcc %d tfx %d) tex1 %llx alpha %llx (%d%d%d%d fix %d) test %llx (ate %d atst %d aref %d afail %d date %d zte %d ztst %d) zbuf %llx frame %llx texa %llx pabe %d fba %d fogcol %llx\n",
                (int)(D.c - ctx), (unsigned long long)prim, (unsigned long long)D.c->tex0, D.tpsm, D.tcc, D.tfx, (unsigned long long)D.c->tex1, (unsigned long long)D.c->alpha, D.ba, D.bb, D.bc, D.bd, D.bfix,
                (unsigned long long)D.c->test, D.ate, D.atst, D.aref, D.afail, (int)F(D.c->test, 14, 1), D.zte, D.ztst, (unsigned long long)D.c->zbuf, (unsigned long long)D.c->frame, (unsigned long long)texa, (int)(pabe & 1), (int)F(D.c->fba, 0, 1), (unsigned long long)fogcol); } } }
        if (D.fbp == 0x3480 && DBGENV("CON_GSLOG")) { static int k; if (k++ < 40)
            fprintf(stderr, "[gs] draw to 3480: prim %llx type %d fbw %d fpsm %x tme %d tex %x/%d psm %x %dx%d cbp %x cpsm %x csa %d tfx %d tcc %d abe %d (%d%d%d%d fix %d) ate %d atst %d aref %x zte %d ztst %d fbmsk %x  v0 %d,%d uv %.1f,%.1f  v1 %d,%d uv %.1f,%.1f rgba %.0f %.0f %.0f %.0f wms %d wmt %d\n",
                (unsigned long long)prim, type, D.fbw, D.fpsm, D.tme, D.tbp, D.tbw, D.tpsm, D.tw, D.th, F(D.c->tex0, 37, 14), D.cpsm, D.csa, D.tfx, D.tcc, D.abe, D.ba, D.bb, D.bc, D.bd, D.bfix,
                D.ate, D.atst, D.aref, D.zte, D.ztst, D.fbmsk, vq[0].x >> 4, vq[0].y >> 4, vq[0].u, vq[0].v, vq[1].x >> 4, vq[1].y >> 4, vq[1].u, vq[1].v, vq[1].r, vq[1].g, vq[1].b, vq[1].a, D.wms, D.wmt); }
    }
static void vertex_kick(uint32_t x, uint32_t y, uint32_t z, uint32_t f, int draw) {
    Ctx *c = &ctx[(((prmodecont & 1) ? prim : prmode) >> 9) & 1];
    Vtx v;
    v.x = (int)x - (int)F(c->xyoffset, 0, 16); v.y = (int)y - (int)F(c->xyoffset, 32, 16); v.z = z;
    v.rgba = rgba; v.f = (float)f;
    if (!gs_gpu) { v.r = rgba & 255; v.g = (rgba >> 8) & 255; v.b = (rgba >> 16) & 255; v.a = rgba >> 24; }
    v.s = cur_s; v.t = cur_t; v.q = cur_q;
    v.u = (cur_uv & 0x3fff) / 16.0f; v.v = ((cur_uv >> 16) & 0x3fff) / 16.0f;
    int type = prim & 7;
    vq_gen[vn] = 0;                                      /* its GPU conversion is stale (gs_gpu.inc) */
    vq[vn++] = v;
    int need = type == 0 ? 1 : (type == 1 || type == 2 || type == 6) ? 2 : type == 7 ? 99 : 3;
    if (vn < need) return;
    if (draw) { if (d_gen != st_gen || !gs_gpu) { setup_draw(); d_gen = st_gen; } gs_prims++;
        static int dbg = -1;
        if (dbg < 0) dbg = getenv("CON_RTLOG") || getenv("CON_TEXDUMP") || getenv("CON_FRAMELOG") || getenv("CON_STATELOG") || getenv("CON_GSLOG");
        if (dbg) kick_debug(type);
    }
    if (gs_gpu) {
        if (draw) {
            PROF_START(t);
            switch (type) {
            case 0: gpu_prim(0, &vq[0], NULL, NULL); break;
            case 1: case 2: gpu_prim(type, &vq[0], &vq[1], NULL); break;
            case 3: case 4: case 5: gpu_prim(3, &vq[0], &vq[1], &vq[2]); break;
            case 6: gpu_prim(6, &vq[0], &vq[1], NULL); break;
            }
            PROF_END(type == 6 ? PROF_GS_SPRITE : PROF_GS_TRI, t);
        }
        switch (type) {
        case 2: vq[0] = vq[1]; vq_shift(0, 1); vn = 1; break;
        case 4: vq[0] = vq[1]; vq[1] = vq[2]; vq_shift(0, 1); vq_shift(1, 2); vn = 2; break;
        case 5: vq[1] = vq[2]; vq_shift(1, 2); vn = 2; break;
        default: vn = 0; break;
        }
        return;
    }
    switch (type) {
    case 0: if (draw) frag(vq[0].x >> 4, vq[0].y >> 4, vq[0].z, (int)vq[0].r, (int)vq[0].g, (int)vq[0].b, (int)vq[0].a, vq[0].u, vq[0].v, vq[0].q, (int)vq[0].f); vn = 0; break;
    case 1: if (draw) draw_line(&vq[0], &vq[1]); vn = 0; break;
    case 2: if (draw) draw_line(&vq[0], &vq[1]); vq[0] = vq[1]; vn = 1; break;
    case 3: if (draw) { PROF_START(t); draw_tri(&vq[0], &vq[1], &vq[2]); PROF_END(PROF_GS_TRI, t); } vn = 0; break;
    case 4: if (draw) { PROF_START(t); draw_tri(&vq[0], &vq[1], &vq[2]); PROF_END(PROF_GS_TRI, t); } vq[0] = vq[1]; vq[1] = vq[2]; vn = 2; break;
    case 5: if (draw) { PROF_START(t); draw_tri(&vq[0], &vq[1], &vq[2]); PROF_END(PROF_GS_TRI, t); } vq[1] = vq[2]; vn = 2; break;
    case 6: if (draw) { PROF_START(t); draw_sprite(&vq[0], &vq[1]); PROF_END(PROF_GS_SPRITE, t); } vn = 0; break;
    default: vn = 0; break;
    }
}

/* debug: write the texture a context points at to frames/tex_<n>.bmp */
void disp_write_bmp(const char *path, const uint32_t *px, int w, int h);
void gs_dump_tex(int ci) {
    lu_materialize(0, 16383);
    static int n;
    Ctx *c = &ctx[ci];
    uint64_t sp = prim; prim = (uint64_t)ci << 9 | 0x10; uint64_t spm = prmodecont; prmodecont = 1;
    setup_draw(); prim = sp; prmodecont = spm;
    static uint32_t buf[1024 * 1024];
    int dw = D.tw < D.tbw * 64 ? D.tw : D.tbw * 64, dh = D.th < 512 ? D.th : 512;
    for (int y = 0; y < dh; y++) for (int x = 0; x < dw; x++) { uint32_t t = texel(0, x, y); buf[y * dw + x] = ((t & 255) << 16) | (t & 0xff00) | ((t >> 16) & 255); }
    { int hist[256] = {0}; for (int y = 0; y < D.th; y++) for (int x = 0; x < D.tw; x++) hist[texel(0, x, y) >> 24]++;
      fprintf(stderr, "[gs] tex_%d alpha:", n); for (int i = 0; i < 256; i++) if (hist[i]) fprintf(stderr, " %02x:%d", i, hist[i]); fprintf(stderr, "\n"); }
    char path[64]; snprintf(path, sizeof path, "frames/tex_%d.bmp", n++);
    disp_write_bmp(path, buf, dw, dh);
    fprintf(stderr, "[gs] %s: tex0 %016llx tex1 %016llx clamp %016llx (tbp %x tbw %d psm %x %dx%d cbp %x cpsm %x csm %d csa %d)\n", path,
            (unsigned long long)c->tex0, (unsigned long long)c->tex1, (unsigned long long)c->clamp, D.tbp, D.tbw, D.tpsm, D.tw, D.th,
            F(c->tex0, 37, 14), D.cpsm, F(c->tex0, 55, 1), D.csa);
}

/* ---------------- register writes ---------------- */
unsigned long long gs_writes, gs_finishes;

void gs_tag_start(void) { cur_q = 1.0f; st_q = 1.0f; }

static void gs_write_(int reg, uint64_t v);
uint64_t gw_ns[128], gw_n[128];                 /* CON_GSPHASE: register writes other than vertex data, by register */
void gs_write(int reg, uint64_t v) {
    extern int gph_on;
    if (gph_on > 0 && reg > 0x05 && reg != 0x0a && reg != 0x0c && reg != 0x0d) { uint64_t t0 = k_now_ns(); gs_write_(reg, v); gw_ns[reg & 127] += k_now_ns() - t0; gw_n[reg & 127]++; return; }
    gs_write_(reg, v);
}
static void gs_write_(int reg, uint64_t v) {
    gs_writes++;
    if (reg > 0x05 && reg != 0x0a && reg != 0x0c && reg != 0x0d && reg != 0x54) st_gen++;
    switch (reg) {
    case 0x00: if ((v & 0x7ff) != prim) { st_gen++; pr_gen++; } prim = v & 0x7ff; vn = 0; break;
    case 0x01: rgba = (uint32_t)v; cur_q = u2f((uint32_t)(v >> 32)); break;
    case 0x02: cur_s = u2f((uint32_t)v); cur_t = u2f((uint32_t)(v >> 32)); break;
    case 0x03: cur_uv = (uint32_t)v & 0x3fff3fff; break;
    case 0x04: vertex_kick(F(v, 0, 16), F(v, 16, 16), F(v, 32, 24), F(v, 56, 8), 1); cur_fog = F(v, 56, 8); break;
    case 0x05: vertex_kick(F(v, 0, 16), F(v, 16, 16), F(v, 32, 32), cur_fog, 1); break;
    case 0x0c: vertex_kick(F(v, 0, 16), F(v, 16, 16), F(v, 32, 24), F(v, 56, 8), 0); cur_fog = F(v, 56, 8); break;
    case 0x0d: vertex_kick(F(v, 0, 16), F(v, 16, 16), F(v, 32, 32), cur_fog, 0); break;
    case 0x06: case 0x07: ctx[reg - 6].tex0 = v; clut_load(v); break;
    case 0x08: case 0x09: ctx[reg - 8].clamp = v; break;
    case 0x0a: cur_fog = F(v, 56, 8); break;
    case 0x14: case 0x15: ctx[reg - 0x14].tex1 = v; break;
    case 0x16: case 0x17: {                    /* TEX2: replaces the CLUT fields of TEX0 */
        uint64_t m = (0x3full << 20) | (0x7ffffffull << 37);   /* PSM, CBP, CPSM, CSM, CSA, CLD */
        Ctx *c = &ctx[reg - 0x16];
        c->tex0 = (c->tex0 & ~m) | (v & m);
        clut_load(c->tex0);
        break;
    }
    case 0x18: case 0x19: ctx[reg - 0x18].xyoffset = v; break;
    case 0x34: case 0x35: ctx[reg - 0x34].miptbp1 = v; break;
    case 0x36: case 0x37: ctx[reg - 0x36].miptbp2 = v; break;
    case 0x1a: prmodecont = v; break;
    case 0x1b: prmode = v; break;
    case 0x1c: texclut = v; break;
    case 0x3b: if (gs_gpu && texa != v) gpu_flush(); texa = v; break;
    case 0x3d: fogcol = v; break;
    case 0x40: case 0x41: ctx[reg - 0x40].scissor = v; break;
    case 0x42: case 0x43: ctx[reg - 0x42].alpha = v; break;
    case 0x45: dthe = v; break;
    case 0x46: colclamp = v; break;
    case 0x47: case 0x48: ctx[reg - 0x47].test = v; break;
    case 0x49: pabe = v; break;
    case 0x4a: case 0x4b: ctx[reg - 0x4a].fba = v; break;
    case 0x4c: case 0x4d: ctx[reg - 0x4c].frame = v; break;
    case 0x4e: case 0x4f: ctx[reg - 0x4e].zbuf = v; break;
    case 0x50: bitbltbuf = v; break;
    case 0x51: trxpos = v; break;
    case 0x52: trxreg = v; break;
    case 0x53: trx_start((uint32_t)v); break;
    case 0x54: hwreg(v); break;
    case 0x60: gs_raise(0); break;                                  /* SIGNAL */
    case 0x61: { extern int gs_fin_early; gs_finishes++;                   /* FINISH (raised already if found as it was queued) */
        int e = __atomic_load_n(&gs_fin_early, __ATOMIC_SEQ_CST);
        while (e > 0 && !__atomic_compare_exchange_n(&gs_fin_early, &e, e - 1, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {}
        if (e <= 0) gs_raise(1);
        break; }
    default: break;
    }
}

static inline __attribute__((always_inline)) void packed1(int r, uint64_t lo, uint64_t hi) {
    switch (r) {
    case 0x0: gs_write(0x00, lo & 0x7ff); break;
    case 0x1:                                                       /* RGBAQ: one byte per word, Q from ST */
        rgba = (uint32_t)(lo & 255) | (uint32_t)((lo >> 32) & 255) << 8 | (uint32_t)(hi & 255) << 16 | (uint32_t)((hi >> 32) & 255) << 24;
        cur_q = st_q; break;
    case 0x2: cur_s = u2f((uint32_t)lo); cur_t = u2f((uint32_t)(lo >> 32)); st_q = u2f((uint32_t)hi); break;
    case 0x3: cur_uv = (uint32_t)(lo & 0x3fff) | (uint32_t)((lo >> 32) & 0x3fff) << 16; break;
    case 0x4: cur_fog = F(hi, 36, 8);
        vertex_kick(F(lo, 0, 16), F(lo, 32, 16), F(hi, 4, 24), cur_fog, !((hi >> 47) & 1)); break;
    case 0x5: vertex_kick(F(lo, 0, 16), F(lo, 32, 16), (uint32_t)hi, cur_fog, !((hi >> 47) & 1)); break;
    case 0xa: cur_fog = F(hi, 36, 8); break;
    case 0xc: cur_fog = F(hi, 36, 8); vertex_kick(F(lo, 0, 16), F(lo, 32, 16), F(hi, 4, 24), cur_fog, 0); break;
    case 0xd: vertex_kick(F(lo, 0, 16), F(lo, 32, 16), (uint32_t)hi, cur_fog, 0); break;
    default: gs_write(r, lo); break;                                /* TEX0, CLAMP: the 64-bit register as is */
    }
}
void gs_packed(int r, uint64_t lo, uint64_t hi) { packed1(r, lo, hi); }

/* n PACKED quadwords of one GIFtag in a row (the GIF's per-quadword step, without a call per quadword); *ri: register index */
void gs_packed_n(const uint32_t *q, int n, uint64_t regs, int nreg, int *ri) { WS(18);
    int i = *ri;
    extern int gph_on; extern uint64_t gph_ns[10], gph_n[10];
    if (gph_on < 0) gph_on = getenv("CON_GSPHASE") != NULL;
    if (!i && n >= nreg && gs_gpu) { uint64_t t0 = gph_on > 0 ? k_now_ns() : 0; static const uint32_t rcp[17] = {0, 0, 2147483648u + 1, 1431655766u, 1073741824u + 1, 858993460u, 715827883u, 613566757u, 536870913u,
                                         477218589u, 429496730u, 390451573u, 357913942u, 330382100u, 306783379u, 286331154u, 268435457u};
        int l = nreg == 1 ? n : (int)(((uint64_t)(uint32_t)n * rcp[nreg]) >> 32);
        if (nreg != 1 || (regs & 15) != 0xe) l = (prim & 7) == 6 && nreg == 5 && (regs & 0xfffff) == SPR_REGS ? sprite_run(q, l, 1) : (prim & 7) == 6 && nreg == 4 && (regs & 0xffff) == SPR_REGS2 ? sprite_run(q, l, 0) : strip_run(q, l, regs, nreg);
        else l = 0;                                          /* A+D writes, mostly */   /* n / nreg without a divide call */ q += 4 * nreg * l; n -= nreg * l;
        if (t0) { gph_ns[0] += k_now_ns() - t0; gph_n[0]++; } }
    uint64_t t1 = gph_on > 0 && n > 0 ? k_now_ns() : 0; if (prof_on > 0 && n > 0) gl_note(regs, nreg, prim & 7, n);
    for (; n > 0; n--, q += 4) {
        GPLD_ROW(q); int r = (int)(regs >> (4 * i)) & 15;
        if (++i == nreg) i = 0;
        uint64_t lo = q[0] | (uint64_t)q[1] << 32, hi = q[2] | (uint64_t)q[3] << 32;
        if (r == 0xe) gs_write((int)(hi & 0xff), lo);               /* A+D */
        else if (r != 0xf) packed1(r, lo, hi);
    }
    if (t1) { gph_ns[4] += k_now_ns() - t1; gph_n[4]++; }
    *ri = i;
}

/* ---------------- display ---------------- */
static uint32_t out_px[1024 * 1024];

static void gpu_vsync(uint32_t fbp, uint32_t fbw, int psm, int dbx, int dby, int w, int h);
unsigned long long gs_pace[8];   /* game frames that took 0..6, 7+ vblanks */
unsigned long long gs_flips;
/* CON_DISPLOG: per vblank, the display's settings and what was drawn since the last one (target: batches, lowest line), kept
   for the last 16 and printed around a change of the display mode; the EE's side (hw.c) is noted with it */
static struct { unsigned long long f; uint64_t fb, sm; int n; struct { uint32_t bp, k, y1; } t[6]; } dlr[16]; static unsigned dl_i, dl_go; static int dl_on = -1;
void dl_draw(uint32_t bp, uint32_t y1) {
    if (dl_on < 0) dl_on = getenv("CON_DISPLOG") != NULL; if (dl_on <= 0) return;
    __typeof__(&dlr[0]) d = &dlr[dl_i & 15]; int i = 0; while (i < d->n && d->t[i].bp != bp) i++; if (i == 6) return;
    if (i == d->n) { d->n++; d->t[i].bp = bp; d->t[i].k = d->t[i].y1 = 0; } d->t[i].k++; if (y1 > d->t[i].y1) d->t[i].y1 = y1;
}
static void dl_print(unsigned i) { __typeof__(&dlr[0]) d = &dlr[i & 15]; char b[200]; int n = 0; b[0] = 0;
    for (int k = 0; k < d->n; k++) n += snprintf(b + n, sizeof b - n, " %x:%u/%u", d->t[k].bp, d->t[k].k, d->t[k].y1);
    fprintf(stderr, "[dl] %u shows %x mode %llx; drawn before it:%s\n", i, (unsigned)(d->fb & 0x1ff) * 32, (unsigned long long)d->sm, b); }
static void dl_vsync(uint64_t fb, uint64_t sm) {
    if (dl_on <= 0) return; __typeof__(&dlr[0]) d = &dlr[dl_i & 15]; d->fb = fb; d->sm = sm;
    if (dl_i && dlr[(dl_i - 1) & 15].sm != sm) { for (unsigned k = dl_i >= 13 ? dl_i - 13 : 0; k < dl_i; k++) dl_print(k); dl_go = 6; }
    if (dl_go) { dl_go--; dl_print(dl_i); }
    dl_i++; dlr[dl_i & 15].n = 0;
}
uint64_t vs_t_now;                                   /* when the game's side reached the vblank being shown */
void gs_vsync(void) {
    PROF_START(t0); { extern uint64_t vs_tq[256]; static uint32_t r; vs_t_now = vs_tq[r++ & 255]; }
    extern uint64_t gs_priv_snap[];                 /* gif.c: the registers as of this vblank */
    uint64_t pmode = gs_priv_snap[0], smode2 = gs_priv_snap[4];
    int circ = (pmode & 1) ? 0 : (pmode & 2) ? 1 : -1;
    if (circ < 0) return;
    uint64_t fb = gs_priv_snap[0xe + 4 * circ], dsp = gs_priv_snap[0x10 + 4 * circ];
    uint32_t fbp = F(fb, 0, 9) * 32, fbw = F(fb, 9, 6), psm = F(fb, 15, 5), dbx = F(fb, 32, 11), dby = F(fb, 43, 11);
    int magh = F(dsp, 23, 4) + 1, magv = F(dsp, 27, 2) + 1;
    int w = (F(dsp, 32, 12) + 1) / magh, h = (F(dsp, 44, 11) + 1) / magv;
    if ((smode2 & 3) == 3) h /= 2;                     /* interlaced field mode: half the lines per field */
    if (w > 1024) w = 1024; if (h > 1024) h = 1024;
    if (w <= 0 || h <= 0) return;
    dl_vsync(fb, smode2);
    static uint64_t last_fb, last_dsp;
    { static int dl = -1; static uint64_t ld, ls; extern unsigned long long hw_frames; if (dl < 0) dl = getenv("CON_DISPLOG") != NULL;   /* CON_DISPLOG: changes of the display's size or mode */
      if (dl && (dsp != ld || smode2 != ls)) { fprintf(stderr, "[disp] vblank %llu: %dx%d, fb %llx, display %llx, smode2 %llx\n", hw_frames, w, h, (unsigned long long)fb, (unsigned long long)dsp, (unsigned long long)smode2); ld = dsp; ls = smode2;
#ifdef __vita__
        extern int disp_force; disp_force = 24;
#endif
      } }
    if (fb != last_fb) { gs_flips++;                  /* the game shows a new buffer: one game frame */
        extern unsigned long long hw_frames; static unsigned long long last_vb;   /* CON_TIMING: vblanks per game frame */
        unsigned long long d = hw_frames - last_vb; last_vb = hw_frames; gs_pace[d < 7 ? d : 7]++; }
    if (fb != last_fb || dsp != last_dsp) {
        last_fb = fb; last_dsp = dsp;
        if (k_verbose) fprintf(stderr, "[gs] display %d: buffer %x width %d psm %x at (%d,%d), %dx%d, pmode %llx smode2 %llx\n",
                circ + 1, fbp, fbw * 64, psm, dbx, dby, w, h, (unsigned long long)pmode, (unsigned long long)smode2);
    }
    if (gs_gpu) { gpu_vsync(fbp, fbw, (int)psm, (int)dbx, (int)dby, w, h); PROF_END(PROF_GS_VSYNC, t0); return; }
    lu_materialize(0, 16383);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            uint32_t c = px_rd(psm == 2 || psm == 0xa ? psm : psm == 1 ? CT24 : CT32, fbp, fbw, dbx + x, dby + y), o;
            if (psm == 2 || psm == 0xa) o = ((c & 31) << 19) | (((c >> 5) & 31) << 11) | (((c >> 10) & 31) << 3);
            else o = ((c & 255) << 16) | (c & 0xff00) | ((c >> 16) & 255);
            out_px[y * w + x] = o;
        }
    disp_present(out_px, w, h);
    PROF_END(PROF_GS_VSYNC, t0);
}

unsigned long fxw[16][3][4]; uint32_t gs_rec_no; unsigned long fxz[8][3]; unsigned long fxs[16][5]; uint32_t gs_rec_kind, gs_rec_len;
static void fx_stats(void);
#include "font_hi.h"
#include "gs_gpu.inc"
#include "gs_lists.inc"
void gs_init(void) {
#ifdef __ARM_NEON
    if (getenv("CON_IMGCHECK")) gs_imgcheck();
#endif
    gpu_init();
}

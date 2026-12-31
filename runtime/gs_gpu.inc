/* CON_STRIPPROF: sampled phase timing of strip_run (1 call in 32, every vertex of it), clock cost taken out */
static int sp_on = -1, sp_act; static uint64_t sp_last, sp_ns[8], sp_reads, sp_verts, sp_calls, sp_tris;
static double sp_clk;                                    /* average cost of one prof_clock() call, ns */
#define SP(k) do { if (sp_act) { uint64_t t_ = prof_clock(); sp_ns[k] += t_ - sp_last; sp_last = t_; sp_reads++; } } while (0)
/* GS -> GPU front end. Included at the end of gs.c (uses its registers, D, px_rd/px_wr, CLUT).
 * Turns primitives into batches of GVtx for the render thread, keeps render targets (RTs) on the GPU and
 * a texture cache of RGBA8 images decoded from gs_vram, and keeps gs_vram and the RTs coherent:
 *  - a draw makes its RT "dirty" (the GPU copy is newer than gs_vram);
 *  - anything that reads gs_vram where a dirty RT lives (texture decode, CLUT load, transfers, display
 *    fallback) first reads the RT back (gpu_vram_need);
 *  - writes to gs_vram (transfers) bump per-block generations (texture cache invalidation) and re-upload
 *    RTs they touch (gpu_vram_written).
 * Conventions: RT alpha = min(a, 0x80) / 0x80; textures keep the raw GS alpha byte. */
#include "gpu.h"
int gph_on = -1; uint64_t gph_ns[10], gph_n[10];   /* CON_GSPHASE */
static unsigned long mf_split, mf_a, mf_env, mf_lt, mf_both;   /* what breaks a mesh batch */
static unsigned long st_ok_loops, st_rej_prim, st_rej_regs, st_rej_fst, st_rej_iip, st_rej_vq;   /* strip fast path */
static struct { uint64_t regs; unsigned pr; int nreg; } gl_k[16]; static unsigned long gl_n[16], gl_q[16];
static void gl_note(uint64_t regs, int nreg, unsigned pr, int nq) {   /* the lists that go through the general path */
    regs &= nreg < 16 ? (1ull << (4 * nreg)) - 1 : ~0ull; if (nreg == 1 && regs == 0xe) pr = 0;
    for (int i = 0; i < 16; i++) { if (!gl_n[i]) { gl_k[i].regs = regs; gl_k[i].pr = pr; gl_k[i].nreg = nreg; } else if (gl_k[i].regs != regs || gl_k[i].nreg != nreg || gl_k[i].pr != pr) continue;
        gl_n[i]++; gl_q[i] += (unsigned long)nq; return; }
}
static int spr_on = -1, spr_tg, spr_chk;
static uint64_t dcp[4]; static unsigned dcp_max, dcp_n, dcp_nmax; static unsigned long long dcp_f;   /* decoding, ns: finding the blocks and their hashes, unpacking, the rest; the most in one vblank */
static unsigned long spr_lists, spr_n, spr_adc, spr_rej[8];  /* sprite_run: lists, sprites drawn, not drawn, lists it left to the general path */
static unsigned long sr_last5, sr_lastc, sr_lastd, sr_lastx, sr_extra, sr_multi;   /* why a register list is rejected */
static unsigned long sr_last_hist[16], sr_ad[256];
uint64_t gph_ty_ns[16], gph_ty_n[16], gph_pg_ns[0x800], gph_pg_n[0x800];
uint64_t gr_ns[64], gr_n[64], gr_q[64], gr_tags[64];   /* CON_GSPHASE: GIF records by path x first tag kind */   /* CON_GSPHASE: by record type, by VU1 program (kicks) */

int gs_gpu;
static int gpu_log;
#define GLOG(...) do { if (gpu_log) fprintf(stderr, __VA_ARGS__); } while (0)
#define ONCE(...) do { static int once_; if (!once_++) fprintf(stderr, __VA_ARGS__); } while (0)

/* ---------------- VRAM block generations ---------------- */
static uint32_t vg_page[512], vepoch = 1;                    /* vg_blk: gs.c */

static void psm_page(int psm, uint32_t bw, int *pw, int *ph, uint32_t *ppr) {
    switch (psm) {
    case CT16: case CT16S: case Z16: case Z16S: *pw = 64; *ph = 64; *ppr = bw; break;
    case T8: *pw = 128; *ph = 64; *ppr = bw >> 1; break;
    case T4: *pw = 128; *ph = 128; *ppr = bw >> 1; break;
    default: *pw = 64; *ph = 32; *ppr = bw; break;
    }
    if (*ppr < 1) *ppr = 1;
}
/* exact block range [b0, b1] holding the pixels of rect (x0,y0)-(x1,y1): walks the rect block by block */
static uint32_t blk_of(int psm, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y) {
    x &= 2047; y &= 2047;
    switch (psm) {
    case CT16: return a16(bp, bw, x, y, 0, 0) >> 7;
    case CT16S: return a16(bp, bw, x, y, 1, 0) >> 7;
    case Z16: return a16(bp, bw, x, y, 0, 1) >> 7;
    case Z16S: return a16(bp, bw, x, y, 1, 1) >> 7;
    case T8: return a8(bp, bw, x, y) >> 8;
    case T4: return a4(bp, bw, x, y) >> 9;
    case Z32: case Z24: return a32(bp, bw, x, y, 1) >> 6;
    default: return a32(bp, bw, x, y, 0) >> 6;
    }
}
static void blk_range_(int psm, uint32_t bp, uint32_t bw, int x0, int y0, int x1, int y1, uint32_t *b0, uint32_t *b1);
/* the range relative to the base depends only on the rest: remembered, as the same rects come all the time */
static void blk_range(int psm, uint32_t bp, uint32_t bw, int x0, int y0, int x1, int y1, uint32_t *b0, uint32_t *b1) {
    static struct { uint32_t k0, k1, k2, lo, hi; } tb[512];
    if (!txf_on || (x0 | y0) < 0 || x1 < x0 || y1 < y0 || (x1 | y1) > 4095) { blk_range_(psm, bp, bw, x0, y0, x1, y1, b0, b1); return; }
    uint32_t k0 = (uint32_t)psm | bw << 8 | 1u << 31, k1 = (uint32_t)x0 | (uint32_t)y0 << 16, k2 = (uint32_t)x1 | (uint32_t)y1 << 16;
    uint32_t h = (k0 * 0x9E3779B1u ^ k1 * 0x85EBCA6Bu ^ k2 * 0xC2B2AE35u); h = (h ^ h >> 15) >> 7 & 511;
    if (tb[h].k0 != k0 || tb[h].k1 != k1 || tb[h].k2 != k2) { blk_range_(psm, 0, bw, x0, y0, x1, y1, &tb[h].lo, &tb[h].hi); tb[h].k0 = k0; tb[h].k1 = k1; tb[h].k2 = k2; }
    uint32_t lo = bp + tb[h].lo, hi = bp + tb[h].hi;
    *b0 = lo > 16383 ? 16383 : lo; *b1 = hi > 16383 ? 16383 : hi;
    if (txf_chk) { uint32_t c0, c1; blk_range_(psm, bp, bw, x0, y0, x1, y1, &c0, &c1);
        if (c0 == *b0 && c1 == *b1) txf_ok++; else { txf_bad++; if (txf_bad < 10) fprintf(stderr, "[txfast] block range differs: psm %x bp %x bw %u %d,%d-%d,%d\n", psm, bp, bw, x0, y0, x1, y1); } }
}
static void blk_range_(int psm, uint32_t bp, uint32_t bw, int x0, int y0, int x1, int y1, uint32_t *b0, uint32_t *b1) {
    int bwid, bhgt;
    switch (psm) {
    case CT16: case CT16S: case Z16: case Z16S: bwid = 16; bhgt = 8; break;
    case T8: bwid = 16; bhgt = 16; break;
    case T4: bwid = 32; bhgt = 16; break;
    default: bwid = 8; bhgt = 8; break;
    }
    if (x1 < x0) x1 = x0; if (y1 < y0) y1 = y0;
    if (x1 - x0 > 2047) x1 = x0 + 2047; if (y1 - y0 > 2047) y1 = y0 + 2047;
    uint32_t lo = ~0u, hi = 0;
    /* block sizes are powers of 2: masks, not % (a call on the A9); negative starts keep C's round toward zero */
    int ys = y0 >= 0 ? (y0 & -bhgt) : y0 - y0 % bhgt, xs = x0 >= 0 ? (x0 & -bwid) : x0 - x0 % bwid;
    for (int y = ys; y <= y1; y += bhgt)
        for (int x = xs; x <= x1; x += bwid) {
            uint32_t b = bp + ((blk_of(psm, bp, bw, (uint32_t)x, (uint32_t)y) - bp) & 16383);   /* from the base: no wrap */
            if (b < lo) lo = b; if (b > hi) hi = b;
        }
    /* shortcut: blocks past the end of VRAM (they wrap to its start) are left out, as min / max over the wrapped
       addresses gave nearly all of VRAM: each check of such a texture read back every target and rehashed 4 MB
       (the Vita's slow stretches, ~140 readbacks per 5 s). Use two ranges if a texture really samples the wrap. */
    *b0 = lo > 16383 ? 16383 : lo; *b1 = hi > 16383 ? 16383 : hi;
}
/* calls fn on every block of rect (x0,y0)-(x1,y1) */
static void blk_walk(int psm, uint32_t bp, uint32_t bw, int x0, int y0, int x1, int y1, void (*fn)(uint32_t)) {
    int bwid = (psm == CT16 || psm == CT16S || psm == Z16 || psm == Z16S || psm == T8) ? 16 : psm == T4 ? 32 : 8;
    int bhgt = (psm == T8 || psm == T4) ? 16 : 8;
    for (int y = y0 - y0 % bhgt; y <= y1; y += bhgt)
        for (int x = x0 - x0 % bwid; x <= x1; x += bwid) fn(blk_of(psm, bp, bw, (uint32_t)x, (uint32_t)y) & 16383);
}
static void vg_mark(uint32_t b0, uint32_t b1) {
    vepoch++;
    for (uint32_t p = b0 >> 5; p <= b1 >> 5; p++) vg_page[p] = vepoch;
    for (uint32_t b = b0; b <= b1; b++) if (blk_lu[b] == LU_NONE) { vg_blk[b] = vepoch; blk_tag[b] = 0; blk_clr[b] = clr_code; }   /* (a pending block's data is elsewhere: untouched) */
}
static void vg_mark_keep(uint32_t b0, uint32_t b1) {          /* for a recorded upload: its blocks' versions are with its entry */
    vepoch++; for (uint32_t p = b0 >> 5; p <= b1 >> 5; p++) vg_page[p] = vepoch;
}
static int vg_newer(uint32_t b0, uint32_t b1, uint32_t stamp) {
    for (uint32_t p = b0 >> 5; p <= b1 >> 5; p++) {
        if (vg_page[p] <= stamp) continue;
        uint32_t lo = p * 32 > b0 ? p * 32 : b0, hi = p * 32 + 31 < b1 ? p * 32 + 31 : b1;
        for (uint32_t b = lo, s, o = LU_NONE; b <= hi; b++) { s = blk_lu[b]; if (s >= LU_MAX) { if (vg_blk[b] > stamp) return 1; } else if (s != o) { if (lu_tab[s].vg > stamp) return 1; o = s; } }
    }
    return 0;
}

/* ---------------- render targets ---------------- */
#define NRT 32
typedef struct { int used; uint32_t fbp, fbw; int psm, cls, aw, ah, uw, uh, dirty, need_up, upx, holes; uint32_t rb0, rb1, rkey, up0, up1;
                 int mx0, my0, mx1, my1; } RT;   /* upx: columns left of it are redrawn since the pending blocks came (rt_up_drawn); m*: rect whose blocks are marked GPU-newer (empty: mx1 < mx0) */
static uint8_t blk_gpu[16384];        /* block's newest data is in an RT on the GPU */
static void blk_set_gpu(uint32_t b) { blk_gpu[b] = 1; tag_put(b, 0); blk_clr[b] = 4; vg_blk[b] = vepoch; vg_page[b >> 5] = vepoch; }
static void blk_clr_gpu(uint32_t b) { blk_gpu[b] = 0; }
static RT rtv[NRT];
static void rt_up_pending(int i); static unsigned long upd_n, upd_up; static int upd_on = -1, upd_tg;   /* rt_up_drawn */
static uint32_t rt_gen = 1;           /* bumped when RTs are created, dropped or resized */

static void rt_blocks(RT *r, uint32_t *b0, uint32_t *b1) {
    uint32_t k = (uint32_t)r->uh << 20 | (uint32_t)r->uw << 8 | (uint32_t)r->psm;
    if (r->rkey != k) { r->rkey = k; blk_range(r->psm, r->fbp, r->fbw, 0, 0, r->uw - 1, r->uh - 1, &r->rb0, &r->rb1); }
    *b0 = r->rb0; *b1 = r->rb1;
}
static int overlap(uint32_t a0, uint32_t a1, uint32_t b0, uint32_t b1) { return a0 <= b1 && b0 <= a1; }

static inline uint8_t a_to_rt(uint32_t a) { return (uint8_t)(a >= 128 ? 255 : (a * 255 + 64) / 128); }
static inline uint32_t a_from_rt(uint32_t A) { return (A * 128 + 127) / 255; }

static void rt_upload(int id, int y0, int y1) {               /* gs_vram -> RT rows [y0, y1), used width */
    RT *r = &rtv[id];
    if (y1 <= y0) return;
    { uint32_t b0, b1; blk_range(r->psm, r->fbp, r->fbw, 0, y0, r->uw - 1, y1 - 1, &b0, &b1); lu_materialize(b0, b1); }
    int w = r->uw, h = y1 - y0;
    uint32_t *px = gq_pxalloc((size_t)w * h * 4);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            uint32_t v = px_rd(r->psm, r->fbp, r->fbw, x, y0 + y), o;
            if (r->cls == 16) o = ((v & 31) << 3) | (((v >> 5) & 31) << 11) | (((v >> 10) & 31) << 19) | ((v & 0x8000) ? 0xff000000u : 0);
            else if (r->psm == CT24) o = (v & 0xffffff) | 0xff000000u;
            else o = (v & 0xffffff) | (uint32_t)a_to_rt(v >> 24) << 24;
            px[y * w + x] = o;
        }
    GCmd c = {C_RTUP}; c.id = id; c.x = 0; c.y = y0; c.w = w; c.h = h; c.px = px;
    gq_push(&c);
}

static unsigned long long n_readbacks;
/* RT pixels as read back (rows of stride px) -> gs_vram rect at (x0, y0) */
static void rt_rect_from_px(int id, const uint32_t *px, int stride, int x0, int y0, int w, int h) {
    RT *r = &rtv[id];
    { uint32_t b0, b1; blk_range(r->psm, r->fbp, r->fbw, x0, y0, x0 + w - 1, y0 + h - 1, &b0, &b1); lu_materialize(b0, b1); }
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            uint32_t v = px[y * stride + x], a = a_from_rt(v >> 24);
            if (r->cls == 16) px_wr(r->psm, r->fbp, r->fbw, x0 + x, y0 + y, to16((v & 0xffffff) | (a >= 0x80 ? 0x80000000u : 0)));
            else px_wr(r->psm, r->fbp, r->fbw, x0 + x, y0 + y, (v & 0xffffff) | a << 24);
        }
}
/* ---- shadow: a GPU image of one small VRAM area (dbp, dbw, psm; SH_H rows) that local -> local copies out of render
   targets land in, without a readback (the heat haze copies ~6 framebuffer patches a frame and draws with them).
   It lives outside the RT table (the area may sit inside another target's memory, not page-aligned to it): draws
   sample it as a texture; anything else that reads the area writes it back to gs_vram first (sh_touch), and CPU
   writes that cover it make it obsolete (sh_overwritten). CON_NOSHADOW=1: off. */
#define SH_ID NRT                       /* its GL render-target slot */
#define SH_H 128                         /* (64 before 23 Dec: zoomed in, the heat haze takes larger pieces) */
static struct { int on, alloc_w, w, cls, psm; uint32_t bp, bw, b0, b1; int mx0, my0, mx1, my1; int view, vox, voy, part, holes, blank; } sh;
/* The blocks only the shadow has (22 Dec). An upload over some of them takes those out, and the shadow goes back only when
   one still in is read: it used to go back at every upload that touched a part of its area, a wait for the GPU of ~13 ms in
   each frame (the scratch patch and the textures of the next frame share memory). part: some taken out since the last copy
   into it (no longer good as a texture); holes: since it was made. CON_SHOLD=1: as before. */
static uint8_t sh_live[16384]; static uint16_t sh_bl[512]; static int sh_n, sh_old = -1; static unsigned long sh_cut, sh_gone;
static void blk_walk(int psm, uint32_t bp, uint32_t bw, int x0, int y0, int x1, int y1, void (*fn)(uint32_t));
static uint32_t bhv[16384], bhe[16384];                      /* (tx_hash) */
/* Its blocks have a tag of their own, always the same at one address: to a texture they lie in by chance they are left over from
   something else, which it does not sample (txm_sampled), so it needs neither their bytes nor a hash of them. Only one
   that starts where the shadow does, with nothing uploaded there since, really reads the picture copied. */
static uint32_t sh_tag; static int sh_quiet;
static void sh_add(uint32_t b) { if (!sh_live[b] && sh_n < 512) { sh_live[b] = 1; sh_bl[sh_n++] = (uint16_t)b; } }
static void sh_addm(uint32_t b) { sh_add(b); tag_put(b, sh_tag); vg_blk[b] = vepoch; vg_page[b >> 5] = vepoch; blk_clr[b] = 5; bhv[b] = sh_tag; bhe[b] = vepoch + 1; }
static void sh_mark(int psm, uint32_t bp, uint32_t bw, int x0, int y0, int x1, int y1) {
    if (sh_old) return;
    vepoch++; sh_tag = ((bp ^ 0x5eadu) * 16777619u ^ bw) * 16777619u | 1; up_begin(bp, bw); up_note_(sh_tag, bp, sh_tag * 5, 0); up_u[bp & 16383].used = 1;
    blk_walk(psm, bp, bw, x0, y0, x1, y1, sh_addm);
}
static int sh_mine(uint32_t tbp, uint32_t b) { return sh_live[b] && up_mine(up_find(tag_of(b)), tbp); }
static void sh_kill(uint32_t b) { sh_live[b] = 0; }
static void sh_clear(void) { for (int i = 0; i < sh_n; i++) sh_live[sh_bl[i]] = 0; sh_n = 0; }
static void sh_trim(void) { int m = 0; for (int i = 0; i < sh_n; i++) if (sh_live[sh_bl[i]]) sh_bl[m++] = sh_bl[i]; sh_n = m; }
static int sh_in(uint32_t b0, uint32_t b1) {
    if (!sh.on || b0 > sh.b1 || sh.b0 > b1) return 0;
    if (sh_old) return 1;
    for (int i = 0; i < sh_n; i++) if (sh_bl[i] >= b0 && sh_bl[i] <= b1) return 1;
    return 0;
}
static int sh_in_list(uint32_t tbp, const uint16_t *bl, int n, uint32_t b0, uint32_t b1) {   /* does a texture at tbp read the shadow's picture? */
    if (!sh.on || b0 > sh.b1 || sh.b0 > b1) return 0;
    if (sh_old) return 1;
    for (int i = 0; i < n; i++) if (sh_mine(tbp, bl[i])) return 1;
    return 0;
}
/* The snapshot: once per game frame, one GPU copy of the source target.
   Copies inside it then cost nothing: the shadow becomes a view of it (shadow(x, y) = snapshot(x + vox, y + voy))
   instead of a GPU copy each, as each copy is a render-target switch (a scene end) in vitaGL. The snapshot is the
   whole target (the heat haze copies come from all over it). Later copies of the frame see the target as at the
   first one; areas around a copy read the snapshot. CON_NOGSNAP=1: off. */
#define GS_ID (NRT + 1)
#define SNAP_W 1280
#define SNAP_H 512
static struct { int alloc, src; unsigned long long frame; uint32_t gen; int x0, y0, x1, y1; } gs = {0, -1, 0, 0, 0, 0, -1, -1};
static unsigned long long n_gsnaps;
static unsigned long long n_shcopies, n_shback;
static void gpu_vram_written(uint32_t b0, uint32_t b1);
/* who asked for the readbacks: the drawing thread waits for the GPU at each ("[rbwhy]" in the 5 s report) */
static struct { const char *why; uint32_t fbp, b0, b1; uint16_t fbw, uh, cls; unsigned n; uint64_t ns; int x0, y0, x1, y1; } rbw_t[16]; static int rbw_n; static unsigned rbw_more;
static const char *rb_why = "?"; static uint32_t rb_b0, rb_b1; static int sh_line;
static void rbw_note(const char *why, uint32_t fbp, uint32_t fbw, int uh, int cls, int x0, int y0, int x1, int y1, uint64_t ns) {
    int i = 0; for (; i < rbw_n; i++) if (rbw_t[i].why == why && rbw_t[i].fbp == fbp && rbw_t[i].fbw == fbw && rbw_t[i].cls == cls && rbw_t[i].b0 == rb_b0 && rbw_t[i].b1 == rb_b1) break;
    if (i == rbw_n) { if (i == 16) { rbw_more++; return; } rbw_n++; rbw_t[i].why = why; rbw_t[i].fbp = fbp; rbw_t[i].fbw = (uint16_t)fbw; rbw_t[i].cls = (uint16_t)cls; rbw_t[i].b0 = rb_b0; rbw_t[i].b1 = rb_b1; rbw_t[i].n = 0; rbw_t[i].ns = 0; }
    rbw_t[i].n++; rbw_t[i].ns += ns; rbw_t[i].uh = (uint16_t)uh; rbw_t[i].x0 = x0; rbw_t[i].y0 = y0; rbw_t[i].x1 = x1; rbw_t[i].y1 = y1;
}
static unsigned long rth_n, rth_trim, rth_free, rth_drop;                        /* rt_take */
static void sc_report(void);
static void rbw_report(void) {
    for (int i = 0; i < rbw_n; i++) fprintf(stderr, "  [rbwhy] %s: %u times %.0f ms, target %x/%u %d bit, %d rows, last rect %d,%d-%d,%d; blocks wanted %x-%x\n", rbw_t[i].why, rbw_t[i].n, rbw_t[i].ns / 1e6, rbw_t[i].fbp, rbw_t[i].fbw, rbw_t[i].cls, rbw_t[i].uh, rbw_t[i].x0, rbw_t[i].y0, rbw_t[i].x1, rbw_t[i].y1, rbw_t[i].b0, rbw_t[i].b1);
    if (rbw_more) fprintf(stderr, "  [rbwhy] and %u more\n", rbw_more);
    if (sh_cut || sh_gone) fprintf(stderr, "  [shadow] uploads that took some of its blocks out %lu, all that were left %lu\n", sh_cut, sh_gone); sh_cut = sh_gone = 0;
    if (rth_n || rth_drop) fprintf(stderr, "  [rthand] target rows taken from another on the GPU %lu times (%lu of those gone, %lu shorter), through gs_vram %lu\n", rth_n, rth_free, rth_trim, rth_drop); rth_n = rth_free = rth_trim = rth_drop = 0;
    sc_report();
    rbw_n = 0; rbw_more = 0;
}
static void sh_writeback(void) { WS(32);                             /* shadow -> gs_vram, then off */
    if (!sh.on) return;
    sh.on = 0;
    if (sh.mx1 >= sh.mx0 && (sh_old || sh_n)) {
        int w = sh.mx1 - sh.mx0 + 1, h = sh.my1 - sh.my0 + 1;
        uint32_t *px = gq_pxalloc((size_t)w * h * 4);
        volatile int done = 0;
        GCmd c = {C_RTREAD}; c.id = sh.view ? GS_ID : SH_ID; c.x = sh.mx0 + (sh.view ? sh.vox : 0); c.y = sh.my0 + (sh.view ? sh.voy : 0);
        c.w = w; c.h = h; c.px = px; c.done = &done;
        uint64_t t0 = k_now_ns(); gq_push(&c); gq_wait(&done);
        rbw_note(sh_line ? "shadow, read" : "shadow, written over in part", sh.bp, sh.bw, sh_line ? sh_line : h, sh.cls, sh.mx0, sh.my0, sh.mx1, sh.my1, k_now_ns() - t0);
        if (sh_old) lu_materialize(sh.b0, sh.b1); else lu_materialize_list(sh_bl, sh_n, sh.b0, sh.b1);
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++) {
                if (!sh_old && !sh_live[blk_of(sh.psm, sh.bp, sh.bw, (uint32_t)(sh.mx0 + x), (uint32_t)(sh.my0 + y)) & 16383]) continue;
                uint32_t v = px[y * w + x], a = a_from_rt(v >> 24);
                if (sh.cls == 16) px_wr(sh.psm, sh.bp, sh.bw, sh.mx0 + x, sh.my0 + y, to16((v & 0xffffff) | (a >= 0x80 ? 0x80000000u : 0)));
                else px_wr(sh.psm, sh.bp, sh.bw, sh.mx0 + x, sh.my0 + y, (v & 0xffffff) | a << 24);
            }
        gq_pxfree(px);
        n_readbacks++; n_shback++;
        clr_code = 5; if (sh_old) gpu_vram_written(sh.b0, sh.b1); else for (int i = 0; i < sh_n; i++) gpu_vram_written(sh_bl[i], sh_bl[i]);
        clr_code = 3;                                        /* targets over the area and cached textures refresh */
    }
    sh_clear(); st_gen++;
}
#define sh_touch(b0, b1) sh_touch_(b0, b1, __LINE__)
static void sh_touch_(uint32_t b0, uint32_t b1, int line) {
    if (!sh_quiet && sh_in(b0, b1)) {
        if (gpu_log) fprintf(stderr, "[gpu] shadow %x-%x (bp %x psm %x) written back: blocks %x-%x read (line %d)\n", sh.b0, sh.b1, sh.bp, sh.psm, b0, b1, line);
        sh_line = line; rb_b0 = b0; rb_b1 = b1; sh_writeback(); sh_line = 0;
    }
}
static void sh_overwritten(uint32_t b0, uint32_t b1) { WS(33);
    if (!sh.on || b0 > sh.b1 || sh.b0 > b1) return;
    int f = (int)tx_dpsm;
    if (!sh_old && (f == CT32 || f == CT16 || f == CT16S || f == T8 || f == T4)) {   /* (the others leave some bits as they were) */
        blk_walk(f, tx_dbp, tx_dbw, (int)tx_dx, (int)tx_dy, (int)(tx_dx + tx_rrw) - 1, (int)(tx_dy + tx_rrh) - 1, sh_kill);
        int n = sh_n; sh_trim(); if (n != sh_n) { sh.part = sh.holes = 1; sh_cut++; st_gen++; if (!sh_n) { sh.on = 0; sh_gone++; } }
        return;
    }
    if (b0 <= sh.b0 && b1 >= sh.b1) { sh.on = 0; sh_clear(); }               /* all of it written again: the shadow is simply obsolete */
    else { static int lg = -1; static int nlg; if (lg < 0) lg = getenv("CON_SHLOG") != NULL;
        if (lg && nlg++ < 60) fprintf(stderr, "[sh] f%llu shadow bp %x/%d psm %x %x-%x written back for a transfer %x/%u psm %x at %u,%u %ux%u, blocks %x-%x\n", n_shcopies, sh.bp, (int)sh.bw, sh.psm, sh.b0, sh.b1, tx_dbp, tx_dbw, tx_dpsm, tx_dx, tx_dy, tx_rrw, tx_rrh, b0, b1);
        rb_b0 = b0; rb_b1 = b1; sh_writeback(); }
}

static void rt_readback_rect(int id, int x0, int y0, int x1, int y1);
static void rt_readback(int id) {                            /* RT -> gs_vram: the GPU-newer rect */
    RT *r = &rtv[id];
    if (!r->dirty) return;
    if (r->mx1 >= r->mx0) {
        rt_readback_rect(id, r->mx0, r->my0, r->mx1, r->my1);
        blk_walk(r->psm, r->fbp, r->fbw, r->mx0, r->my0, r->mx1, r->my1, blk_clr_gpu);
        GLOG("[gpu] readback RT %d (fbp %x) rect %d,%d-%d,%d\n", id, r->fbp, r->mx0, r->my0, r->mx1, r->my1);
    }
    r->mx0 = r->my0 = 0; r->mx1 = r->my1 = -1;
    r->dirty = 0;
}

/* read back only rect (x0,y0)-(x1,y1) of a dirty RT into gs_vram; the RT stays dirty elsewhere */
static void rt_readback_rect(int id, int x0, int y0, int x1, int y1) {
    RT *r = &rtv[id];
    if (x1 > r->uw - 1) x1 = r->uw - 1; if (y1 > r->uh - 1) y1 = r->uh - 1;
    if (x0 > x1 || y0 > y1) return;
    int w = x1 - x0 + 1, h = y1 - y0 + 1;
    uint32_t *px = gq_pxalloc((size_t)w * h * 4);
    volatile int done = 0;
    GCmd c = {C_RTREAD}; c.id = id; c.x = x0; c.y = y0; c.w = w; c.h = h; c.px = px; c.done = &done;
    uint64_t t0 = k_now_ns();
    gq_push(&c);
    gq_wait(&done);
    rbw_note(rb_why, r->fbp, r->fbw, r->uh, r->cls, x0, y0, x1, y1, k_now_ns() - t0);
    rt_rect_from_px(id, px, w, x0, y0, w, h);
    gq_pxfree(px);
    n_readbacks++;
}

/* VRAM->VRAM copies out of a dirty RT: only the first one in a frame waits for the GPU; the rest read
   their small rect as is (the heat haze grabs ~15 patches a frame; a sync or a full-frame read costs
   tens of ms on the Vita). shortcut: later copies may miss draws queued after that sync; small copies only */
static unsigned long long tc_frame;
static int snap_id = -1; static unsigned long long snap_frame; static uint32_t snap_gen;
static int snap_x0, snap_y0, snap_x1 = -1, snap_y1 = -1;      /* this frame's snapshot (in gs_vram) */
static int prev_x0, prev_y0, prev_x1 = -1, prev_y1 = -1, prev_id = -1; static unsigned long long prev_frame;   /* last frame's copies */
static void snap_grow(int *a0, int *b0, int *a1, int *b1, int x0, int y0, int x1, int y1) {
    if (*a1 < *a0) { *a0 = x0; *b0 = y0; *a1 = x1; *b1 = y1; return; }
    if (x0 < *a0) *a0 = x0; if (y0 < *b0) *b0 = y0; if (x1 > *a1) *a1 = x1; if (y1 > *b1) *b1 = y1;
}
static unsigned long long game_frame(void) {      /* the game's frame count (engineFrameEnd calls); vblanks if not found */
    static int efe = -2;
    if (efe == -2) { efe = -1; for (int i = 0; i < ee_func_count; i++) if (ee_func_table[i].name && !strcmp(ee_func_table[i].name, "engineFrameEnd")) efe = i; }
    return efe >= 0 ? ee_prof[efe] : tc_frame;
}
static void rt_snap_rect(int id, int x0, int y0, int x1, int y1) {
    RT *r = &rtv[id];
    unsigned long long gf = game_frame();
    static int noun = -1; if (noun < 0) noun = getenv("CON_NOSNAPUNION") != NULL;
    int small = (x1 - x0 + 1) * (y1 - y0 + 1) <= 64 * 64;
    if (small && snap_id == id && snap_frame == gf && snap_gen == rt_gen) {
        snap_grow(&prev_x0, &prev_y0, &prev_x1, &prev_y1, x0, y0, x1, y1);   /* remembered for the next frame */
        if (!noun && x0 >= snap_x0 && y0 >= snap_y0 && x1 <= snap_x1 && y1 <= snap_y1) return;   /* in the snapshot: gs_vram has it */
    } else {
        /* the frame's first copy out of this target: one synced read, of this rect and of where last frame's small
           copies were (they come from about the same place each frame), so the rest need no GPU read at all */
        int a0 = x0, b0 = y0, a1 = x1, b1 = y1;
        if (!noun && small && prev_id == id && gf - prev_frame == 1 && prev_x1 >= prev_x0) {
            snap_grow(&a0, &b0, &a1, &b1, prev_x0 - 16, prev_y0 - 16, prev_x1 + 16, prev_y1 + 16);
            if (a0 < 0) a0 = 0; if (b0 < 0) b0 = 0;
            if ((a1 - a0 + 1) * (b1 - b0 + 1) > 512 * 256) { a0 = x0; b0 = y0; a1 = x1; b1 = y1; }   /* spread out: just this rect */
        }
        if (gpu_log) fprintf(stderr, "[gpu] snap RT %d frame %llu rect %d,%d-%d,%d (copy %d,%d-%d,%d)\n", id, gf, a0, b0, a1, b1, x0, y0, x1, y1);
        rt_readback_rect(id, a0, b0, a1, b1);
        snap_x0 = a0; snap_y0 = b0; snap_x1 = a1; snap_y1 = b1;
        snap_id = id; snap_frame = gf; snap_gen = rt_gen;
        prev_id = id; prev_frame = gf; prev_x0 = 0; prev_x1 = -1;
        if (small) snap_grow(&prev_x0, &prev_y0, &prev_x1, &prev_y1, x0, y0, x1, y1);
        return;
    }
    if (x1 > r->uw - 1) x1 = r->uw - 1; if (y1 > r->uh - 1) y1 = r->uh - 1;
    if (x0 > x1 || y0 > y1) return;
    int w = x1 - x0 + 1, h = y1 - y0 + 1;
    uint32_t px[64 * 64];
    volatile int done = 0;
    GCmd c = {C_RTREAD}; c.id = id; c.id2 = 1; c.x = x0; c.y = y0; c.w = w; c.h = h; c.px = px; c.done = &done;
    gq_push(&c);
    gq_wait(&done);
    rt_rect_from_px(id, px, w, x0, y0, w, h);
}

/* gs_vram reads of a rectangle: partial readback when it lies in a dirty RT with the same layout */
static void gpu_vram_need_rect(int psm, uint32_t bp, uint32_t bw, int x0, int y0, int x1, int y1) {
    uint32_t b0, b1;
    blk_range(psm, bp, bw, x0, y0, x1, y1, &b0, &b1);
    lu_materialize(b0, b1);
    sh_touch(b0, b1);
    int cls = (psm == CT16 || psm == CT16S) ? 16 : (psm == CT32 || psm == CT24) ? 32 : 0;
    for (int i = 0; i < NRT; i++) {
        RT *r = &rtv[i];
        if (!r->used || !r->dirty) continue;
        uint32_t a0, a1; rt_blocks(r, &a0, &a1);
        if (!overlap(a0, a1, b0, b1)) continue;
        if (bp == r->fbp && bw == r->fbw && cls == r->cls) { rb_why = "copy"; rb_b0 = 0; rb_b1 = 0; rt_snap_rect(i, x0, y0, x1, y1); }
        else { GLOG("[gpu] need %x-%x (rect) hits RT %d\n", b0, b1, i); rb_why = "rect"; rb_b0 = b0; rb_b1 = b1; rt_readback(i); }
    }
}

static const char *drop_why = "drop";
static void rt_drop(int id) {
    gpu_flush();
    rt_gen++;
    rb_why = drop_why; rt_readback(id);
    GCmd c = {C_RTFREE}; c.id = id; gq_push(&c);
    GLOG("[gpu] drop RT %d fbp %x\n", id, rtv[id].fbp);
    rtv[id].used = 0;
}

/* other RTs overlapping r's VRAM range are written back and dropped */
static void rt_evict_overlaps(int id) {
    uint32_t a0, a1; rt_blocks(&rtv[id], &a0, &a1);
    for (int i = 0; i < NRT; i++) {
        if (i == id || !rtv[i].used) continue;
        uint32_t b0, b1; rt_blocks(&rtv[i], &b0, &b1);
        if (overlap(a0, a1, b0, b1)) { GLOG("[gpu] transfer %x-%x drops RT %d\n", b0, b1, i); rb_b0 = a0; rb_b1 = a1; drop_why = "overlapped by a new target"; rt_drop(i); drop_why = "drop"; }
    }
}

/* Rows [y0, y1) of target id, new to it, get their pixels: from another target that has them, by a GPU copy (22 Dec: the game changes between
   two half-height buffers and one full one; each time the old ones went through gs_vram, up to 16 waits for the GPU and a hitch
   of 50 - 80 ms), else from gs_vram. What it takes from the other is no longer that one's. CON_NORTHAND=1: as before. */
static int rth_on = -1;
static void rt_take(int id, int y0, int y1) {
    RT *r = &rtv[id]; int ph = r->cls == 16 ? 64 : 32; uint32_t b0, b1; uint8_t got[2048 / 32 + 1]; memset(got, 0, sizeof got);
    blk_range(r->psm, r->fbp, r->fbw, 0, y0, r->uw - 1, y1 - 1, &b0, &b1); sh_touch(b0, b1);
    int m = 0, mx0 = 0, my0 = 0, mx1 = 0, my1 = 0;
    for (int j = 0; j < NRT; j++) {
        RT *q = &rtv[j]; if (j == id || !q->used) continue;
        uint32_t a0, a1; rt_blocks(q, &a0, &a1); if (!overlap(a0, a1, b0, b1)) continue;
        int pr = (int)r->fbw * 32, d = (int)q->fbp - (int)r->fbp, off = d / pr * ph, s0 = off > y0 ? off : y0, s1 = off + q->uh < y1 ? off + q->uh : y1;
        if (q->fbw != r->fbw || q->cls != r->cls || q->psm != r->psm || q->uw != r->uw || d % pr || s1 <= s0 || (s0 | s1) & 31 || s1 != off + q->uh) {   /* another layout, or not its end */
            rb_b0 = b0; rb_b1 = b1; drop_why = "overlapped by a new target"; rt_drop(j); drop_why = "drop"; rth_drop++; continue; }
        rt_up_pending(j); rth_n++;
        GCmd c = {C_RTCOPY}; c.id = j; c.id2 = id; c.x = 0; c.y = s0 - off; c.w = r->uw; c.h = s1 - s0; c.dx = 0; c.dy = s0; gq_push(&c);
        for (int y = s0; y < s1; y += 32) got[y >> 5] = 1;
        if (q->dirty && q->mx1 >= q->mx0 && q->my1 + off >= s0) {   /* drawn there: newer than gs_vram, now in this one */
            int x0 = q->mx0, z0 = q->my0 + off > s0 ? q->my0 + off : s0, x1 = q->mx1, z1 = q->my1 + off;
            if (!m) { m = 1; mx0 = x0; my0 = z0; mx1 = x1; my1 = z1; } else { if (x0 < mx0) mx0 = x0; if (z0 < my0) my0 = z0; if (x1 > mx1) mx1 = x1; if (z1 > my1) my1 = z1; } }
        if (s0 <= off) { GCmd f = {C_RTFREE}; f.id = j; gq_push(&f); q->used = 0; rth_free++; }
        else { q->uh = q->ah = s0 - off; rth_trim++; if (q->my1 >= q->uh) q->my1 = q->uh - 1; if (q->my1 < q->my0) { q->mx0 = q->my0 = 0; q->mx1 = q->my1 = -1; q->dirty = 0; } }
    }
    for (int y = y0; y < y1; ) {
        if (got[y >> 5]) { y += 32; continue; }
        int z = y; while (z < y1 && !got[z >> 5]) z += 32; if (z > y1) z = y1;
        rt_upload(id, y, z); y = z;
    }
    if (m) {                                                  /* as at the end of gpu_flush */
        if (r->mx1 >= r->mx0) { if (r->mx0 < mx0) mx0 = r->mx0; if (r->my0 < my0) my0 = r->my0; if (r->mx1 > mx1) mx1 = r->mx1; if (r->my1 > my1) my1 = r->my1; }
        vepoch++; st_gen++; blk_walk(r->psm, r->fbp, r->fbw, mx0, my0, mx1, my1, blk_set_gpu);
        r->mx0 = mx0; r->my0 = my0; r->mx1 = mx1; r->my1 = my1; r->dirty = 1; r->holes = 0;
    }
    rt_gen++;
}
/* The height a target gets when it must have need_h rows: down to the end of the scissor at once (a clear in strips made it grow
   five times), unless that would take the memory of a target the rows needed do not touch */
static int rt_rows(uint32_t fbp, uint32_t fbw, int psm, int id, int need_h) {
    int h = (D.sy1 + 1 + 31) & ~31; if (h <= need_h || h > 512) return need_h;
    uint32_t a0, a1, b0, b1, c0, c1; blk_range(psm, fbp, fbw, 0, 0, (int)fbw * 64 - 1, need_h - 1, &a0, &a1); blk_range(psm, fbp, fbw, 0, 0, (int)fbw * 64 - 1, h - 1, &b0, &b1);
    for (int i = 0; i < NRT; i++) { if (i == id || !rtv[i].used) continue; rt_blocks(&rtv[i], &c0, &c1); if (overlap(b0, b1, c0, c1) && !overlap(a0, a1, c0, c1)) return need_h; }
    return h;
}

static int rt_get(uint32_t fbp, uint32_t fbw, int psm, int need_w, int need_h) { WS(36);
    if (rth_on < 0) rth_on = getenv("CON_NORTHAND") == NULL;
    int cls = (psm == CT16 || psm == CT16S) ? 16 : 32;
    if (!fbw) fbw = 1;
    if (need_h < 1) need_h = 1; if (need_h > 2048) need_h = 2048;
    need_w = (int)fbw * 64;                                   /* whole rows: growing costs a readback + upload */
    need_h = (need_h + 31) & ~31; if (need_h > 2048) need_h = 2048;
    for (int i = 0; i < NRT; i++) {
        RT *r = &rtv[i];
        if (!r->used || r->fbp != fbp) continue;
        if (r->fbw != fbw || r->cls != cls) { rb_b0 = fbw; rb_b1 = (uint32_t)cls; drop_why = "same place, other width or format"; rt_drop(i); drop_why = "drop"; break; }
        { uint32_t a0, a1; rt_blocks(r, &a0, &a1); sh_touch(a0, a1); }   /* drawing over the shadow's area */
        if ((r->psm == CT16S) != (psm == CT16S)) rt_gen++; r->psm = psm;        /* its pending blocks: rt_up_drawn, once the primitive is known */
        if (need_h > r->uh || need_w > r->uw) {
            rt_up_pending(i);
            gpu_flush();
            rt_gen++;
            if (rth_on && need_w <= r->uw) need_h = rt_rows(fbp, fbw, psm, i, need_h);
            if (need_h > r->ah) {
                int ah = (need_h + 15) & ~15;               /* exact (16-row) heights: see rt_alloc */
                GCmd c = {C_RTNEW}; c.id = i; c.id2 = i; c.w = r->aw; c.h = ah; gq_push(&c);
                r->ah = ah;
            }
            int oh = r->uh, ow = r->uw;
            if (rth_on && need_w <= r->uw) { r->uh = need_h; rt_take(i, oh, need_h); return i; }
            if (need_h > r->uh) r->uh = need_h;
            if (need_w > r->uw) r->uw = need_w;
            rt_gen++;                                       /* (rt_mask goes by the size) */
            uint32_t b0, b1; rt_blocks(r, &b0, &b1);
            rt_evict_overlaps(i);
            gpu_vram_need_except(b0, b1, i);
            (void)ow; (void)oh;
            rb_why = "grown"; rb_b0 = 0; rb_b1 = (uint32_t)need_h; rt_readback(i);                                    /* keep what the GPU drew, then refresh all from gs_vram */
            rt_upload(i, 0, r->uh);
        }
        return i;
    }
    gpu_flush();
    rt_gen++;
    int id = -1;
    for (int i = 0; i < NRT; i++) if (!rtv[i].used) { id = i; break; }
    if (id < 0) { id = 0; rt_drop(0); }
    if (rth_on) need_h = rt_rows(fbp, fbw, psm, id, need_h);
    RT *r = &rtv[id];
    memset(r, 0, sizeof *r);
    r->used = 1; r->fbp = fbp; r->fbw = fbw; r->psm = psm; r->cls = cls;
    r->aw = r->fbw * 64; r->ah = (need_h + 15) & ~15;   /* not a power of 2: a 256-row target for a 224-row frame showed 32 rows shifted under Vita3K */ r->uh = need_h; r->uw = need_w;
    r->mx1 = r->my1 = -1;
    GCmd c = {C_RTNEW}; c.id = id; c.id2 = -1; c.w = r->aw; c.h = r->ah; gq_push(&c);
    if (rth_on) { rt_take(id, 0, need_h); return id; }
    rt_evict_overlaps(id);
    { uint32_t b0, b1; rt_blocks(r, &b0, &b1); gpu_vram_need_except(b0, b1, id); }
    rt_upload(id, 0, need_h);
    GLOG("[gpu] new RT %d fbp %x fbw %d psm %x %dx%d used %dx%d\n", id, fbp, fbw, psm, r->aw, r->ah, r->uw, r->uh);
    return id;
}

/* reads of gs_vram in [b0, b1]: write back dirty RTs there first */
static void gpu_vram_need_except(uint32_t b0, uint32_t b1, int except) { WS(34);
    lu_materialize(b0, b1);
    sh_touch(b0, b1);
    for (int i = 0; i < NRT; i++) {
        if (i == except || !rtv[i].used || !rtv[i].dirty) continue;
        uint32_t a0, a1; rt_blocks(&rtv[i], &a0, &a1);
        if (!overlap(a0, a1, b0, b1)) continue;
        uint32_t lo = b0 > a0 ? b0 : a0, hi = b1 < a1 ? b1 : a1, k;
        for (k = lo; k <= hi && !blk_gpu[k]; k++) {}
        if (k > hi) continue;
        GLOG("[gpu] need %x-%x (%s) hits RT %d %x-%x\n", b0, b1, need_why, i, a0, a1); rb_why = need_why; rb_b0 = b0; rb_b1 = b1; rt_readback(i);
    }
}
static void gpu_vram_need(uint32_t b0, uint32_t b1) { gpu_vram_need_except(b0, b1, -1); }

/* the targets on each page of 32 blocks, a bit each, worked out again when the table changes: ~400 transfers a frame ask,
 * nearly all of them away from any target */
static uint32_t rt_pm[512], rt_pmgen;
static uint32_t rt_mask(uint32_t b0, uint32_t b1) {
    if (rt_pmgen != rt_gen) {
        memset(rt_pm, 0, sizeof rt_pm); rt_pmgen = rt_gen;
        for (int i = 0; i < NRT; i++) if (rtv[i].used) {
            uint32_t a0, a1; rt_blocks(&rtv[i], &a0, &a1);
            for (uint32_t p = a0 >> 5; p <= a1 >> 5; p++) rt_pm[p] |= 1u << i;
        }
    }
    uint32_t m = 0; for (uint32_t p = b0 >> 5; p <= b1 >> 5; p++) m |= rt_pm[p];
    return m;
}
static int rt_maybe(uint32_t b0, uint32_t b1) { return rt_mask(b0, b1) != 0; }

/* gs_vram in [b0, b1] is being written by the CPU side (transfers). RTs there get the written blocks
 * uploaded once the transfer is complete (no readback: the rest of a partly written block may go stale). */
static void gpu_vram_written_(uint32_t b0, uint32_t b1, int keep);
static void gpu_vram_written(uint32_t b0, uint32_t b1) { gpu_vram_written_(b0, b1, 0); }
static void gpu_vram_written_keep(uint32_t b0, uint32_t b1) { gpu_vram_written_(b0, b1, 1); }
static void gpu_vram_written_(uint32_t b0, uint32_t b1, int keep) { WS(35);
    sh_overwritten(b0, b1);
    st_gen++;                                                /* cached texture lookups may be stale */
    if (keep) vg_mark_keep(b0, b1); else vg_mark(b0, b1);
    memset(blk_gpu + b0, 0, b1 - b0 + 1);
    for (uint32_t m = rt_mask(b0, b1); m; m &= m - 1) {
        int i = __builtin_ctz(m); RT *r = &rtv[i];
        uint32_t a0, a1; rt_blocks(r, &a0, &a1);
        if (!overlap(a0, a1, b0, b1)) continue;
        uint32_t lo = b0 > a0 ? b0 : a0, hi = b1 < a1 ? b1 : a1;
        if (r->upx) rt_up_pending(i);
        if (!r->need_up) { r->up0 = lo; r->up1 = hi; } else { if (lo < r->up0) r->up0 = lo; if (hi > r->up1) r->up1 = hi; }
        r->need_up = 1; r->holes = 1; r->mx0 = r->my0 = 0; r->mx1 = r->my1 = -1;
    }
}
/* a local -> local transfer out of a dirty render target into a small area, same format: a GPU copy into the shadow.
   0: not handled (the caller copies in gs_vram, reading the target back) */
static int sc_why;                                            /* why the last copy was not done on the GPU */
static int gpu_sh_copy_(uint32_t sbp, uint32_t sbw, int spsm, int sx, int sy, uint32_t dbp, uint32_t dbw, int dpsm, int dx, int dy, int w, int h) {
    static int off = -1; if (off < 0) off = getenv("CON_NOSHADOW") != NULL;
    static int shb = -1; if (shb < 0) shb = getenv("CON_NOSHBIG") == NULL;   /* 23 Dec: pieces up to 128 x 128 are views of the snapshot too */
    sc_why = 1; if (off || spsm != dpsm || (spsm != CT16 && spsm != CT32) || w <= 0 || h <= 0 || !sbw || !dbw || dbw > 4) return 0;
    sc_why = 2; if (dx + w > (int)dbw * 64 || dy + h > (shb ? SH_H : 64)) return 0;
    int cls = spsm == CT16 ? 16 : 32, src = -1;
    for (int i = 0; i < NRT; i++) {
        RT *r = &rtv[i];
        if (r->used && r->dirty && r->fbp == sbp && r->fbw == sbw && r->cls == cls) { src = i; break; }
    }
    sc_why = 3; if (src < 0 || sx + w > rtv[src].uw || sy + h > rtv[src].uh) return 0;
    static int nogs = -1; if (nogs < 0) nogs = getenv("CON_NOGSNAP") != NULL;
    if (sh_old < 0) sh_old = getenv("CON_SHOLD") != NULL;
    int snapv = !nogs && w * h <= (shb ? 128 * SH_H : 64 * 64) && rtv[src].uw <= SNAP_W && rtv[src].uh <= SNAP_H;
    if (sh.on && (sh.bp != dbp || sh.bw != dbw || sh.psm != dpsm)) { sh_line = 1; rb_b0 = dbp; rb_b1 = (uint32_t)sh_n; sh_writeback(); sh_line = 0; }   /* another area: one shadow at a time */
    if (sh.on && (sh.holes || sh.blank) && (!snapv || !sh.view)) { sh_line = 2; sh_writeback(); sh_line = 0; }   /* its own pixels are out of date there: made anew */
    if (!sh.on) {
        uint32_t b0, b1, a0, a1;
        blk_range(dpsm, dbp, dbw, 0, 0, (int)dbw * 64 - 1, SH_H - 1, &b0, &b1);
        rt_blocks(&rtv[src], &a0, &a1);
        sc_why = 4; if (overlap(a0, a1, b0, b1)) return 0;   /* inside the source target */
        sc_why = 5; { uint32_t c0 = b0, c1 = b1; if (snapv && !sh_old && shb) blk_range(dpsm, dbp, dbw, dx, dy, dx + w - 1, dy + h - 1, &c0, &c1);   /* (a view has only the copy's own blocks) */
            /* a small target drawn before this copy (a character's shadow, fbp 3ee0): the copy goes over it, so its blocks here are no longer the newest */
            if (snapv && !sh_old && shb) blk_walk(dpsm, dbp, dbw, dx, dy, dx + w - 1, dy + h - 1, blk_clr_gpu);
            for (uint32_t k = c0; k <= c1; k++) if (blk_gpu[k]) {
                static int lg = -1, nlg; if (lg < 0) lg = getenv("CON_SHLOG") != NULL;
                if (lg && nlg++ < 40) for (int i = 0; i < NRT; i++) { uint32_t t0, t1; if (!rtv[i].used) continue; rt_blocks(&rtv[i], &t0, &t1); if (k >= t0 && k <= t1) fprintf(stderr, "[sh] copy %dx%d to %x/%u %d,%d (blocks %x-%x): block %x is newer in target %d fbp %x/%u psm %x %dx%d, drawn %d,%d-%d,%d dirty %d\n", w, h, dbp, dbw, dx, dy, c0, c1, k, i, rtv[i].fbp, rtv[i].fbw, rtv[i].psm, rtv[i].uw, rtv[i].uh, rtv[i].mx0, rtv[i].my0, rtv[i].mx1, rtv[i].my1, rtv[i].dirty); }
                return 0; } }   /* a target holds newer data there */
        gpu_flush();
        int aw = (int)dbw * 64;
        if (snapv && !sh_old) { sh.blank = 1; goto made; }    /* a view of the snapshot: what is around the copies does not come from the shadow's own image */
        sh.blank = 0;
        if (sh.alloc_w != aw) { GCmd c = {C_RTNEW}; c.id = SH_ID; c.id2 = -1; c.w = aw; c.h = SH_H; gq_push(&c); sh.alloc_w = aw; }
        { extern int lu_why; int w0 = lu_why; lu_why = 4; lu_materialize(b0, b1); lu_why = w0; }
        uint32_t *px = gq_pxalloc((size_t)aw * SH_H * 4);         /* the area as gs_vram has it */
        for (int y = 0; y < SH_H; y++)
            for (int x = 0; x < aw; x++) {
                uint32_t v = px_rd(dpsm, dbp, dbw, x, y), o;
                if (cls == 16) o = ((v & 31) << 3) | (((v >> 5) & 31) << 11) | (((v >> 10) & 31) << 19) | ((v & 0x8000) ? 0xff000000u : 0);
                else o = (v & 0xffffff) | (uint32_t)a_to_rt(v >> 24) << 24;
                px[y * aw + x] = o;
            }
        GCmd c = {C_RTUP}; c.id = SH_ID; c.x = 0; c.y = 0; c.w = aw; c.h = SH_H; c.px = px; gq_push(&c);
    made:
        if (gpu_log) fprintf(stderr, "[gpu] shadow on at %x bw %d psm %x (copy from RT %d %d,%d %dx%d)\n", dbp, dbw, dpsm, src, sx, sy, w, h);
        sh.on = 1; sh.bp = dbp; sh.bw = dbw; sh.psm = dpsm; sh.cls = cls; sh.w = aw; sh.b0 = b0; sh.b1 = b1;
        sh.mx0 = sh.my0 = 0; sh.mx1 = sh.my1 = -1; sh.view = 0; sh.holes = 0; sh_clear();
    }
    sh.part = 0;
    unsigned long long gf = game_frame();
    int x1 = sx + w - 1, y1 = sy + h - 1;
    if (snapv) {
        int in = gs.src == src && gs.frame == gf && gs.gen == rt_gen && sx >= gs.x0 && sy >= gs.y0 && x1 <= gs.x1 && y1 <= gs.y1;
        if (!in) {                                          /* the frame's first copy out of this target: snapshot all of it */
            int a0 = 0, b0 = 0, a1 = rtv[src].uw - 1, b1 = rtv[src].uh - 1;
            gpu_flush();
            if (!gs.alloc) { GCmd c = {C_RTNEW}; c.id = GS_ID; c.id2 = -1; c.w = SNAP_W; c.h = SNAP_H; gq_push(&c); gs.alloc = 1; }
            rt_up_pending(src);
            GCmd c = {C_RTCOPY}; c.id = src; c.id2 = GS_ID; c.x = a0; c.y = b0; c.w = a1 - a0 + 1; c.h = b1 - b0 + 1; c.dx = 0; c.dy = 0;
            gq_push(&c);
            if (gpu_log) fprintf(stderr, "[gpu] gpu snap RT %d frame %llu rect %d,%d-%d,%d (copy %d,%d-%d,%d)\n", src, gf, a0, b0, a1, b1, sx, sy, x1, y1);
            gs.src = src; gs.frame = gf; gs.gen = rt_gen; gs.x0 = a0; gs.y0 = b0; gs.x1 = a1; gs.y1 = b1;
            n_gsnaps++;
        }
        /* the shadow is now this view; what it held elsewhere is taken from the snapshot too (close enough: the
           heat haze copies come to the same corner, each the next one's size or near it) */
        sh.view = 1; sh.vox = sx - dx - gs.x0; sh.voy = sy - dy - gs.y0;
        if (sh.mx1 < sh.mx0) { sh.mx0 = dx; sh.my0 = dy; sh.mx1 = dx + w - 1; sh.my1 = dy + h - 1; }
        else snap_grow(&sh.mx0, &sh.my0, &sh.mx1, &sh.my1, dx, dy, dx + w - 1, dy + h - 1);
        if (sh.mx0 + sh.vox < 0 || sh.my0 + sh.voy < 0 || sh.mx1 + sh.vox >= SNAP_W || sh.my1 + sh.voy >= SNAP_H) {   /* the view would leave the snapshot */
            sh.mx0 = dx; sh.my0 = dy; sh.mx1 = dx + w - 1; sh.my1 = dy + h - 1; sh_clear();
        }
        sh_mark(dpsm, dbp, dbw, dx, dy, dx + w - 1, dy + h - 1);
        st_gen++;
        n_shcopies++;
        return 1;
    }
    if (sh.view) {                                          /* a plain copy into a view: the shadow gets the view's pixels first */
        gpu_flush();
        GCmd c = {C_RTCOPY}; c.id = GS_ID; c.id2 = SH_ID; c.x = sh.mx0 + sh.vox; c.y = sh.my0 + sh.voy;
        c.w = sh.mx1 - sh.mx0 + 1; c.h = sh.my1 - sh.my0 + 1; c.dx = sh.mx0; c.dy = sh.my0; gq_push(&c);
        sh.view = 0;
    }
    gpu_flush();
    rt_up_pending(src);
    GCmd c = {C_RTCOPY}; c.id = src; c.id2 = SH_ID; c.x = sx; c.y = sy; c.w = w; c.h = h; c.dx = dx; c.dy = dy;
    gq_push(&c);
    if (sh.mx1 < sh.mx0) { sh.mx0 = dx; sh.my0 = dy; sh.mx1 = dx + w - 1; sh.my1 = dy + h - 1; }
    else { if (dx < sh.mx0) sh.mx0 = dx; if (dy < sh.my0) sh.my0 = dy; if (dx + w - 1 > sh.mx1) sh.mx1 = dx + w - 1; if (dy + h - 1 > sh.my1) sh.my1 = dy + h - 1; }
    sh_mark(dpsm, dbp, dbw, dx, dy, dx + w - 1, dy + h - 1);
    st_gen++;
    n_shcopies++;
    return 1;
}

/* the copies that went through gs_vram, by kind ("[slowcopy]" in the 5 s report) */
static struct { uint32_t sbp, dbp; uint8_t sbw, dbw, spsm, dpsm; uint16_t w, h; unsigned n, why; } sc_t[12]; static int sc_n; static unsigned sc_more;
/* A whole-width copy from a target to where another is (or would be): the game's motion blur first copies the last picture shown
   into the next one's buffer (doSuperSample), 640 x 224. It went through gs_vram, a wait for the GPU and 143,360 pixels turned
   twice, in each frame of a camera zoom. CON_NORTCOPY=1: as before. */
static unsigned long n_rtcopies;
static int gpu_rt_copy(uint32_t sbp, uint32_t sbw, int spsm, int sx, int sy, uint32_t dbp, uint32_t dbw, int dpsm, int dx, int dy, int w, int h) {
    static int off = -1; if (off < 0) off = getenv("CON_NORTCOPY") != NULL;
    if (off || spsm != dpsm || (spsm != CT16 && spsm != CT32) || h < 32 || dbw < 5 || dx || w != (int)dbw * 64 || sx || sbw != dbw || dy + h > 512) return 0;
    int src = -1, cls = spsm == CT16 ? 16 : 32; uint32_t a0, a1, b0, b1;
    for (int i = 0; i < NRT; i++) if (rtv[i].used && rtv[i].dirty && rtv[i].fbp == sbp && rtv[i].fbw == sbw && rtv[i].cls == cls && rtv[i].psm == spsm) { src = i; break; }
    if (src < 0 || w > rtv[src].uw || sy + h > rtv[src].uh) return 0;
    rt_blocks(&rtv[src], &a0, &a1); blk_range(dpsm, dbp, dbw, dx, dy, dx + w - 1, dy + h - 1, &b0, &b1);
    if (overlap(a0, a1, b0, b1)) return 0;
    gpu_flush();
    int sy1 = D.sy1; D.sy1 = 0;                               /* (rt_rows: the scissor has nothing to do with this one) */
    int id = rt_get(dbp, dbw, dpsm, w, dy + h); D.sy1 = sy1;
    if (id == src || !rtv[src].used || rtv[src].fbp != sbp) return 0;   /* (the table was full) */
    RT *r = &rtv[id]; if (r->need_up) rt_up_pending(id);
    rt_up_pending(src);
    GCmd c = {C_RTCOPY}; c.id = src; c.id2 = id; c.x = sx; c.y = sy; c.w = w; c.h = h; c.dx = dx; c.dy = dy; gq_push(&c);
    vepoch++; st_gen++; blk_walk(r->psm, r->fbp, r->fbw, dx, dy, dx + w - 1, dy + h - 1, blk_set_gpu);   /* as at the end of gpu_flush */
    if (r->mx1 >= r->mx0) { if (r->mx0 > dx) r->mx0 = dx; if (r->my0 > dy) r->my0 = dy; if (r->mx1 < dx + w - 1) r->mx1 = dx + w - 1; if (r->my1 < dy + h - 1) r->my1 = dy + h - 1; }
    else { r->mx0 = dx; r->my0 = dy; r->mx1 = dx + w - 1; r->my1 = dy + h - 1; }
    r->dirty = 1; n_rtcopies++;
    return 1;
}
static int gpu_sh_copy(uint32_t sbp, uint32_t sbw, int spsm, int sx, int sy, uint32_t dbp, uint32_t dbw, int dpsm, int dx, int dy, int w, int h) {
    if (gpu_sh_copy_(sbp, sbw, spsm, sx, sy, dbp, dbw, dpsm, dx, dy, w, h) || gpu_rt_copy(sbp, sbw, spsm, sx, sy, dbp, dbw, dpsm, dx, dy, w, h)) return 1;
    int i = 0; for (; i < sc_n; i++) if (sc_t[i].sbp == sbp && sc_t[i].dbp == dbp && sc_t[i].sbw == sbw && sc_t[i].dbw == dbw && sc_t[i].spsm == spsm && sc_t[i].dpsm == dpsm) break;
    if (i == sc_n) { if (i == 12) { sc_more++; return 0; } sc_n++; sc_t[i].sbp = sbp; sc_t[i].dbp = dbp; sc_t[i].sbw = (uint8_t)sbw; sc_t[i].dbw = (uint8_t)dbw; sc_t[i].spsm = (uint8_t)spsm; sc_t[i].dpsm = (uint8_t)dpsm; sc_t[i].w = sc_t[i].h = 0; sc_t[i].n = sc_t[i].why = 0; }
    sc_t[i].n++; sc_t[i].why |= 1u << sc_why; if (w > sc_t[i].w) sc_t[i].w = (uint16_t)w; if (h > sc_t[i].h) sc_t[i].h = (uint16_t)h;
    return 0;
}

static void sc_report(void) {
    for (int i = 0; i < sc_n; i++) fprintf(stderr, "  [slowcopy] %u times %x/%u psm %x -> %x/%u psm %x, up to %ux%u, why %x\n", sc_t[i].n, sc_t[i].sbp, sc_t[i].sbw, sc_t[i].spsm, sc_t[i].dbp, sc_t[i].dbw, sc_t[i].dpsm, sc_t[i].w, sc_t[i].h, sc_t[i].why);
    if (n_rtcopies) fprintf(stderr, "  [rtcopy] whole pictures copied on the GPU %lu\n", n_rtcopies); n_rtcopies = 0;
    if (sc_more) fprintf(stderr, "  [slowcopy] and %u more\n", sc_more); sc_n = 0; sc_more = 0;
}

static void rt_upload_rect(int id, int x0, int y0, int x1, int y1) {
    RT *r = &rtv[id];
    { uint32_t b0, b1; blk_range(r->psm, r->fbp, r->fbw, x0, y0, x1, y1, &b0, &b1);
      extern int lu_why; int w0 = lu_why; lu_why = 3; lu_materialize(b0, b1); lu_why = w0; }
    int w = x1 - x0 + 1, h = y1 - y0 + 1;
    uint32_t *px = gq_pxalloc((size_t)w * h * 4);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            uint32_t v = px_rd(r->psm, r->fbp, r->fbw, x0 + x, y0 + y), o;
            if (r->cls == 16) o = ((v & 31) << 3) | (((v >> 5) & 31) << 11) | (((v >> 10) & 31) << 19) | ((v & 0x8000) ? 0xff000000u : 0);
            else if (r->psm == CT24) o = (v & 0xffffff) | 0xff000000u;
            else o = (v & 0xffffff) | (uint32_t)a_to_rt(v >> 24) << 24;
            px[y * w + x] = o;
        }
    GCmd c = {C_RTUP}; c.id = id; c.x = x0; c.y = y0; c.w = w; c.h = h; c.px = px;
    gq_push(&c);
}
/* blocks written by transfers since: upload them before the RT's GPU copy is used (drawn to, sampled, shown).
   Lazy because streamed textures often overwrite an RT's area many times before it is used again. */
static void rt_up_pending(int i) {
    RT *r = &rtv[i];
    if (!r->need_up) return;
    gpu_flush();
    {
        int cx = r->upx; r->need_up = r->upx = 0;
        int bw = r->cls == 16 ? 16 : 8, bh = 8, x0 = 1 << 30, y0 = 1 << 30, x1 = -1, y1 = -1;
        for (int y = 0; y < r->uh; y += bh)
            for (int x = 0; x < r->uw; x += bw) {
                uint32_t b = blk_of(r->psm, r->fbp, r->fbw, (uint32_t)x, (uint32_t)y);
                if (b < r->up0 || b > r->up1) continue;
                if (x < x0) x0 = x; if (y < y0) y0 = y;
                if (x + bw - 1 > x1) x1 = x + bw - 1; if (y + bh - 1 > y1) y1 = y + bh - 1;
            }
        if (x0 < cx) x0 = cx;                                 /* redrawn already */
        if (x1 < x0) return;
        if (x1 > r->uw - 1) x1 = r->uw - 1; if (y1 > r->uh - 1) y1 = r->uh - 1;
        rt_upload_rect(i, x0, y0, x1, y1);
        GLOG("[gpu] RT %d: transfer blocks %x-%x uploaded as %d,%d-%d,%d\n", i, r->up0, r->up1, x0, y0, x1, y1);
    }
}

/* ---------------- texture cache ---------------- */
#ifdef __vita__
#define TC_MAX 3072                       /* (2048 until 24 Dec: full in fights, 300 textures decoded again in 5 s) */ /* (900 until 22 Dec: Vita3K's texture cache broke past ~1000 live textures, so CON_TEXN=899 there) */
#define TC_TEXEL_CAP (10u << 20)         /* 40 MB of GPU textures on the Vita: at 32 the village kept evicting and decoding the same ones */
#else
#define TC_MAX 4000
#define TC_TEXEL_CAP (32u << 20)
#endif
#define TC_BUCKETS 4096
typedef struct { int used; uint64_t k1, k2, vhash; int x0, y0, x1, y1; uint32_t stamp, checked, b0, b1, tags, pxh; int mode, nb; uint32_t *bt, *bh, *br; unsigned long long last; int next, next2, moved, g[4]; size_t texels; } TexE;   /* br: the upload each block was decoded from, without its address; 0: from another texture's */
static unsigned long long n_hash_bytes;
static uint64_t vram_hash_(uint32_t b0, uint32_t b1) {          /* blocks are contiguous 256-byte runs */
    const uint64_t *p = (const uint64_t *)gs_vram + (size_t)b0 * 32, *e = (const uint64_t *)gs_vram + (size_t)(b1 + 1) * 32;
#ifdef __ARM_NEON
    /* four lanes of four words; the shift carries high bits down, else two changed top bits (alpha) cancel out */
    const uint32_t *q = (const uint32_t *)p, *qe = (const uint32_t *)e;
    static const uint32_t seed[4] = {0x9E3779B9u, 0x7F4A7C15u, 0xC2B2AE3Du, 0x27D4EB4Fu};
    uint32x4_t m = vdupq_n_u32(0x9E3779B1u), v[4]; for (int k = 0; k < 4; k++) v[k] = vaddq_u32(vld1q_u32(seed), vdupq_n_u32((uint32_t)k));
    for (; q < qe; q += 16) {
        __builtin_prefetch(q + 64); __builtin_prefetch(q + 72);
        for (int k = 0; k < 4; k++) { uint32x4_t t = vmulq_u32(veorq_u32(v[k], vld1q_u32(q + 4 * k)), m); v[k] = veorq_u32(t, vshrq_n_u32(t, 15)); }
    }
    for (int k = 1; k < 4; k++) { uint32x4_t t = vmulq_u32(veorq_u32(v[0], v[k]), m); v[0] = veorq_u32(t, vshrq_n_u32(t, 15)); }
    return vgetq_lane_u64(vreinterpretq_u64_u32(v[0]), 0) ^ vgetq_lane_u64(vreinterpretq_u64_u32(v[0]), 1) * 0x100000001B3ull;
#endif
    uint64_t h0 = 0x9E3779B97F4A7C15ull, h1 = 0xC2B2AE3D27D4EB4Full;
    for (; p < e; p += 2) { h0 = (h0 ^ p[0]) * 0x100000001B3ull; h1 = (h1 ^ p[1]) * 0x100000001B3ull; }
    return h0 ^ (h1 << 1);
}
static uint64_t vram_hash(uint32_t b0, uint32_t b1) { WS(21); n_hash_bytes += (b1 - b0 + 1) * 256ull; return vram_hash_(b0, b1); }
static unsigned long long n_hash_saves, n_tag_saves; static unsigned long tag_miss[3], clr_n[8], tag_bad;
static void clr_hist(uint32_t b0, uint32_t b1) { for (uint32_t b = b0; b <= b1; b++) if (!tag_of(b)) { clr_n[blk_clr[b] & 7]++; return; } }
static uint32_t tags_of(uint32_t b0, uint32_t b1) { WS(26);          /* the upload tags over [b0, b1]; 0: some block has none */
    uint32_t h = 2166136261u;
    for (uint32_t b = b0; b <= b1; b++) { uint32_t q = tag_of(b); if (!q) return 0; h = (h ^ q) * 16777619u; }
    return h | 1;
}
/* a texture's range can hold blocks no upload ever writes (past a 376-pixel row): untagged, they had the whole texture
   hashed at every check. Their bytes are in gs_vram now (gpu_vram_need was called): tag them by those. */
static void tag_rest(uint32_t b0, uint32_t b1) {
    if (!upt_on) return;
    for (uint32_t b = b0; b <= b1; b++) if (!blk_tag[b] && !blk_gpu[b] && blk_lu[b] == LU_NONE) { tag_put(b, blk_bytes_tag(b)); upt_btag++; }
}
/* Texture versions. The game streams many textures through the same addresses, so one entry per address and palette was
   decoded again at every change, over the largest area ever drawn from there, though the same contents had been decoded
   before. Now each contents keeps its own entry, and is recognised by the tags of just the blocks its area covers, not of
   the whole address span (which holds parts of other textures). A new entry's area reaches to the ends of the uploads it
   lies in. The cache may use more of the GPU memory that stood free. CON_NOTXVER=1: off; CON_TXVER_TOGGLE=1: on / off every
   20 s; CON_TXVERCHECK=1: every 8th use of a kept texture is decoded again and compared; CON_TEXCAP: millions of texels. */
static int p8_on, p8_tg = -1, txv_mode;   /* CON_P8=1: palettized textures stay so (off: Vita3K draws them slowly, not measured on the Vita); CON_P8_TOGGLE=1: on / off every 40 s */
static int txv_on = -1, txv_tg, txv_chk, txv_w, txv_h; static uint32_t txv_cap; static unsigned long txv_ok, txv_bad, txv_grow, txv_newv, txv_first, txv_evict, txv_nox;
static TexE tce[TC_MAX]; static uint32_t tc_la[TC_MAX];   /* tc_la: frame of the last use + 1, 0 free: evictions and new entries look here, not through the entries */
static unsigned long long tc_frame;
static uint32_t tc_ver[TC_MAX];                              /* a texture's picture: another number after each decode, patch or end */
static void tc_use(TexE *e) { e->last = tc_frame; tc_la[e - tce] = (uint32_t)tc_frame + 1; }
static int tc_head[TC_BUCKETS], tc_head2[TC_BUCKETS], tc_count;   /* 2: by all but the address */ static size_t tc_texels;
static unsigned long long tc_frame, n_decodes, n_decoded_texels;
void gs_tex_counts(uint64_t *d, uint64_t *t) { *d = n_decodes; *t = n_decoded_texels; }

static uint32_t tex_conv(uint32_t raw, int tpsm, int cpsm, int csa) {
    switch (tpsm) {
    case CT32: return raw;
    case CT24: return (raw & 0xffffff) | (((texa & 0x8000) && !(raw & 0xffffff)) ? 0 : F(texa, 0, 8) << 24);
    case CT16: case CT16S: return from16(raw);
    case T8: case T8H: case T4: case T4HL: case T4HH: {
        int eight = tpsm == T8 || tpsm == T8H;
        if (cpsm == 0 || cpsm == 1) {
            int i = eight ? (int)raw : csa % 16 * 16 + (int)raw;
            return clut[i & 255] | (uint32_t)clut[256 + (i & 255)] << 16;
        }
        return from16(clut[(eight ? (int)raw : csa * 16 + (int)raw) & 511]);
    }
    }
    return raw;
}

static void tc_init(void) { for (int i = 0; i < TC_BUCKETS; i++) tc_head[i] = tc_head2[i] = -1; }
static int tc_bucket(uint64_t k1, uint64_t k2) { return (int)(((k1 * 0x9E3779B97F4A7C15ull) ^ (k2 * 0xC2B2AE3D27D4EB4Full)) >> 52) & (TC_BUCKETS - 1); }

static void tc_unlink(int i) {
    int b = tc_bucket(tce[i].k1, tce[i].k2), *pp = &tc_head[b];
    while (*pp != i) pp = &tce[*pp].next;
    *pp = tce[i].next;
}
#define K1R(k1) ((k1) & ~(uint64_t)0x3fff)                    /* the key without the address */
static void tc_link2(int i) { int b = tc_bucket(K1R(tce[i].k1), tce[i].k2); tce[i].next2 = tc_head2[b]; tc_head2[b] = i; }
static void tc_unlink2(int i) {
    int *pp = &tc_head2[tc_bucket(K1R(tce[i].k1), tce[i].k2)];
    while (*pp != i) pp = &tce[*pp].next2;
    *pp = tce[i].next2;
}
static void tc_free(int i) {
    tc_unlink(i); tc_unlink2(i);
    tc_texels -= tce[i].texels; free(tce[i].bt); tce[i].bt = NULL;
    tce[i].used = 0; tc_la[i] = 0; tc_count--; tc_ver[i]++;
    GCmd c = {C_TEXFREE}; c.id = i; gq_push(&c);
}
static void tc_evict(void) {                                   /* least recently used, not used this frame */
    int best = -1;
    uint32_t lo = (uint32_t)tc_frame + 1;
    for (int i = 0; i < TC_MAX; i++) if (tc_la[i] - 1u < lo - 1u) { lo = tc_la[i]; best = i; }
    if (best >= 0) tc_free(best);
}

typedef struct { int tbp, tbw, tpsm, cpsm, csa; } TexSrc;

static uint16_t xb[4096];
/* the blocks of a texture's area into xb, row by row; -1: not a plain layout (then its whole address span) */
static int tx_blocks(const TexSrc *t, int x0, int y0, int x1, int y1) {
    int f = t->tpsm, bw, bh;
    if (f == T8) bw = 16, bh = 16; else if (f == T4) bw = 32, bh = 16; else if (f == CT32) bw = 8, bh = 8; else if (f == CT16 || f == CT16S) bw = 16, bh = 8; else return -1;
    if (!t->tbw || ((f == T8 || f == T4) && (t->tbw & 1)) || x1 > 2047 || y1 > 2047) return -1;
    int xa = x0 & -bw, ya = y0 & -bh, nx = (x1 - xa) / bw + 1, ny = (y1 - ya) / bh + 1, n = 0;
    if (nx * ny > 4096) return -1;
    for (int y = 0; y < ny; y++) for (int x = 0; x < nx; x++) xb[n++] = (uint16_t)lu_blk_of(f, (uint32_t)t->tbp, (uint32_t)t->tbw, (uint32_t)(xa + x * bw), (uint32_t)(ya + y * bh));
    return n;
}
static uint32_t tags_ofx(int n) { uint32_t h = 2166136261u; for (int i = 0; i < n; i++) { uint32_t g = tag_of(xb[i]); if (!g) return 0; h = (h ^ g) * 16777619u; } return h | 1; }
/* A hash per block, kept until the block is written again: a block seen before needs no look at its bytes. Those listed
   (all in [b0, b1]) get theirs, and a tag if they had none; their bytes are in gs_vram after it if want. */
struct HashJob { const uint16_t *bl; int n; };
static void hash_part(void *a, uint32_t k) { const struct HashJob *j = a;
    for (int i = (int)k * 32, e = i + 32 < j->n ? i + 32 : j->n; i < e; i++) { uint32_t b = j->bl[i]; if (bhe[b] != vg_of(b) + 1) { uint64_t h = vram_hash_(b, b); bhv[b] = (uint32_t)(h ^ h >> 32); __atomic_store_n(&bhe[b], vg_of(b) + 1, __ATOMIC_RELEASE); } } }
static void tx_hash(const TexSrc *t, const uint16_t *bl, int n, uint32_t b0, uint32_t b1, int want) {
    static uint16_t ls[4096]; int m = 0;
    int sl = sh.on && !sh_old && sh_n && b0 <= sh.b1 && sh.b0 <= b1;
    for (int i = 0; i < n; i++) { uint32_t b = bl[i];
        if (sl && sh_live[b] && !sh_mine((uint32_t)t->tbp, b)) { if (!tag_of(b)) tag_put(b, sh_tag); if (bhe[b] != vg_of(b) + 1) { bhv[b] = sh_tag; bhe[b] = vg_of(b) + 1; } continue; }
        if (want || !tag_of(b) || bhe[b] != vg_of(b) + 1) ls[m++] = (uint16_t)b; }
    if (!m) return;
    lu_materialize_list(ls, m, b0, b1);
    if (sh_in_list((uint32_t)t->tbp, ls, m, b0, b1)) sh_touch(b0, b1);
    if (rt_maybe(b0, b1)) for (int i = 0; i < m; i++) if (blk_gpu[ls[i]]) { gpu_vram_need(b0, b1); break; }
    if (m >= 64 && par_ok()) { struct HashJob j = {ls, m}; par_run(hash_part, &j, (uint32_t)(m + 31) / 32); }
    for (int i = 0; i < m; i++) { uint32_t b = ls[i];
        if (bhe[b] != vg_of(b) + 1) { uint64_t h = vram_hash(b, b); bhv[b] = (uint32_t)(h ^ h >> 32); bhe[b] = vg_of(b) + 1; }
        if (upt_on && !blk_tag[b] && !blk_gpu[b] && blk_lu[b] == LU_NONE) { tag_put(b, blk_bytes_tag(b)); upt_btag++; } }
}
static void tc_pixels(const TexSrc *t, uint32_t *px, int ex0, int ey0, int w, int h) {
    int fmt = t->tpsm, ispal = fmt == T8 || fmt == T8H || fmt == T4 || fmt == T4HL || fmt == T4HH;
    uint32_t pal[256], bp = (uint32_t)t->tbp, bw = (uint32_t)t->tbw, x0 = (uint32_t)ex0;
    if (ispal) for (int i = 0; i < (fmt == T8 || fmt == T8H ? 256 : 16); i++) pal[i] = tex_conv((uint32_t)i, fmt, t->cpsm, t->csa);
    for (int y = 0; y < h; y++) {                                /* one loop per format: no per-texel switch */
        uint32_t *row = px + (size_t)y * w, yy = (uint32_t)(ey0 + y) & 2047;
        switch (fmt) {
        case T8: for (int x = 0; x < w; x++) row[x] = pal[vram8[a8(bp, bw, (x0 + x) & 2047, yy)]]; break;
        case T4: for (int x = 0; x < w; x++) { uint32_t n = a4(bp, bw, (x0 + x) & 2047, yy); row[x] = pal[(vram8[n >> 1] >> ((n & 1) * 4)) & 15]; } break;
        case CT32: for (int x = 0; x < w; x++) row[x] = gs_vram[a32(bp, bw, (x0 + x) & 2047, yy, 0)]; break;
        case CT16: for (int x = 0; x < w; x++) row[x] = from16(vram16[a16(bp, bw, (x0 + x) & 2047, yy, 0, 0)]); break;
        default:
            for (int x = 0; x < w; x++) {
                uint32_t raw = px_rd(fmt, bp, bw, (x0 + x) & 2047, yy);
                row[x] = ispal ? pal[raw & 255] : tex_conv(raw, fmt, t->cpsm, t->csa);
            }
        }
    }
}
/* 8 and 4 bit textures kept as they are, a byte per texel after the palette: a quarter of the memory, and the GPU looks the
   colours up. Block by block within a row. Default since 22 Dec: as RGBA the cache (64 MB) stood full on the Vita and new areas evicted and
   decoded 700-1100 textures in 5 s. In Vita3K it is slower: CON_NOP8=1 there for timing. CON_NOP8=1: as RGBA. */
#ifdef __ARM_NEON
/* 4 rows of a block (the 64 bytes at s; odd: rows 4-7 or 12-15 of it) as a byte per texel, st bytes from row to row: what lu_swizzle_blk does, backwards */
static inline void ix8_4(const uint8_t *s, uint8_t *o, size_t st, int odd) {
#define ROT(v) vreinterpretq_u8_u32(vrev64q_u32(vreinterpretq_u32_u8(v)))
    uint8x16_t a = vld1q_u8(s), b = vld1q_u8(s + 16), c = vld1q_u8(s + 32), d = vld1q_u8(s + 48);
    uint8x16x2_t p = vuzpq_u8(vcombine_u8(vget_low_u8(a), vget_low_u8(b)), vcombine_u8(vget_low_u8(c), vget_low_u8(d)));
    uint8x16x2_t q = vuzpq_u8(vcombine_u8(vget_high_u8(a), vget_high_u8(b)), vcombine_u8(vget_high_u8(c), vget_high_u8(d)));
    uint8x8x2_t x0 = vuzp_u8(vget_low_u8(p.val[0]), vget_high_u8(p.val[0])), x2 = vuzp_u8(vget_low_u8(p.val[1]), vget_high_u8(p.val[1]));
    uint8x8x2_t x1 = vuzp_u8(vget_low_u8(q.val[0]), vget_high_u8(q.val[0])), x3 = vuzp_u8(vget_low_u8(q.val[1]), vget_high_u8(q.val[1]));
    uint8x16_t r0 = vcombine_u8(x0.val[0], x0.val[1]), r1 = vcombine_u8(x1.val[0], x1.val[1]), r2 = vcombine_u8(x2.val[0], x2.val[1]), r3 = vcombine_u8(x3.val[0], x3.val[1]);
    if (odd) { r0 = ROT(r0); r1 = ROT(r1); } else { r2 = ROT(r2); r3 = ROT(r3); }
    vst1q_u8(o, r0); vst1q_u8(o + st, r1); vst1q_u8(o + 2 * st, r2); vst1q_u8(o + 3 * st, r3);
#undef ROT
}
static inline void ix4_2(const uint8_t *s, uint8_t *o, uint8_t *o2, int odd) {   /* rows y and y + 2, 32 texels each: the first 8 of every 16 bytes */
#define ROT(v) vreinterpretq_u8_u16(vrev32q_u16(vreinterpretq_u16_u8(v)))
    uint32x2x2_t u = vuzp_u32(vreinterpret_u32_u8(vld1_u8(s)), vreinterpret_u32_u8(vld1_u8(s + 16))), v = vuzp_u32(vreinterpret_u32_u8(vld1_u8(s + 32)), vreinterpret_u32_u8(vld1_u8(s + 48)));
    uint8x8x2_t z = vuzp_u8(vreinterpret_u8_u32(u.val[0]), vreinterpret_u8_u32(v.val[0])), k = vuzp_u8(vreinterpret_u8_u32(u.val[1]), vreinterpret_u8_u32(v.val[1]));
    z = vuzp_u8(z.val[0], z.val[1]); k = vuzp_u8(k.val[0], k.val[1]);
    const uint8x16_t ev = vcombine_u8(z.val[0], z.val[1]), od = vcombine_u8(k.val[0], k.val[1]), m = vdupq_n_u8(15);
    uint8x16_t a0 = vandq_u8(ev, m), a1 = vandq_u8(od, m), c0 = vshrq_n_u8(ev, 4), c1 = vshrq_n_u8(od, 4);
    if (odd) { a0 = ROT(a0); a1 = ROT(a1); } else { c0 = ROT(c0); c1 = ROT(c1); }
    uint8x16x2_t a = vzipq_u8(a0, a1), c = vzipq_u8(c0, c1);
    vst1q_u8(o, a.val[0]); vst1q_u8(o + 16, a.val[1]); vst1q_u8(o2, c.val[0]); vst1q_u8(o2 + 16, c.val[1]);
#undef ROT
}
#endif
static void tc_index_px(const TexSrc *t, uint8_t *o, int ex0, int ey0, int w, int h) {
    int t8 = t->tpsm == T8, bw = t8 ? 16 : 32; uint32_t bp = (uint32_t)t->tbp, tw = (uint32_t)t->tbw; 
#ifdef __ARM_NEON
    /* whole blocks across: 4 rows at a time (23 Dec: ~50 ns a texel on the Vita with the copy before it, a frame of 50 ms when a new view brought large textures) */
    if (!(ex0 & (bw - 1)) && !(w & (bw - 1))) {
        for (; h >= 4 && !(ey0 & 3); ) {
            int n = (16 - (ey0 & 15)) >> 2, g = (ey0 & 15) >> 2; if (n > h >> 2) n = h >> 2;                 /* groups of 4 rows in this row of blocks */
            for (int x = 0; x < w; x += bw) {
                const uint8_t *s = vram8 + ((size_t)lu_blk_of(t->tpsm, bp, tw, (uint32_t)(ex0 + x), (uint32_t)ey0) << 8); GPLD(s + 256); GPLD(s + 288);
                for (int k = 0; k < n; k++) { uint8_t *d = o + x + (size_t)4 * k * w; const uint8_t *q = s + 64 * (g + k); int odd = (g + k) & 1;
                    if (t8) ix8_4(q, d, (size_t)w, odd); else { ix4_2(q, d, d + 2 * w, odd); ix4_2(q + 8, d + w, d + 3 * w, odd); } }
            }
            o += (size_t)4 * n * w; ey0 += 4 * n; h -= 4 * n;
        }
    }
#endif
    for (int y = ey0; y < ey0 + h; y++) for (int x = ex0; x < ex0 + w; ) {
        int a = x & (bw - 1), e = bw; if (x - a + bw > ex0 + w) e = ex0 + w - (x - a);
        const uint8_t *s = vram8 + ((size_t)lu_blk_of(t->tpsm, bp, tw, (uint32_t)x, (uint32_t)y) << 8);
        if (t8) { const uint8_t *c = ct8[y & 15];
            if (!a && e == 16) { for (int i = 0; i < 16; i += 4) { o[i] = s[c[i]]; o[i + 1] = s[c[i + 1]]; o[i + 2] = s[c[i + 2]]; o[i + 3] = s[c[i + 3]]; } o += 16; }
            else for (int i = a; i < e; i++) *o++ = s[c[i]]; }
        else { const uint16_t *c = ct4[y & 15]; for (int i = a; i < e; i++) { uint32_t n = c[i]; *o++ = (s[n >> 1] >> ((n & 1) * 4)) & 15; } }
        x += e - a;
    }
}
struct IdxJob { const TexSrc *t; uint8_t *o; int x0, y0, w, h; };       /* a part: a row of blocks */
static void idx_part(void *a, uint32_t k) { const struct IdxJob *j = a; int y = k ? (j->y0 & -16) + 16 * (int)k : j->y0, e = (j->y0 & -16) + 16 * (int)k + 16; if (e > j->y0 + j->h) e = j->y0 + j->h;
    tc_index_px(j->t, j->o + (size_t)(y - j->y0) * j->w, j->x0, y, j->w, e - y); }
static void tc_index(const TexSrc *t, uint32_t *px, int ex0, int ey0, int w, int h) {
    int np = t->tpsm == T8 ? 256 : 16; for (int i = 0; i < 256; i++) px[i] = i < np ? tex_conv((uint32_t)i, t->tpsm, t->cpsm, t->csa) : 0;
    if (h >= 32 && w * h >= 8192 && par_ok()) { struct IdxJob j = {t, (uint8_t *)(px + 256), ex0, ey0, w, h}; par_run(idx_part, &j, (uint32_t)(ey0 + h - (ey0 & -16) + 15) >> 4); return; }
    tc_index_px(t, (uint8_t *)(px + 256), ex0, ey0, w, h);
}
static uint32_t px_sum(const uint32_t *p, size_t n) { uint32_t h = 2166136261u; for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 16777619u; return h; }
static void txv_verify(const TexE *e, const TexSrc *t);
static void txv_own(TexE *e, const TexSrc *t, int n) {        /* xb: the entry's blocks */
    uint32_t g = 0, r = 0;
    for (int i = 0; i < n; i++) { uint32_t q = tag_of(xb[i]); if (q != g) { const UpInf *u = q ? up_find(q) : NULL; g = q; r = up_mine(u, (uint32_t)t->tbp) ? u->rel : 0; } e->br[i] = r; }
}
/* CON_MISSTAT=1: is what was just decoded in the cache already, under another address or palette? */
static int ms_on; static struct { uint64_t img, all; int id; } cs_k[TC_MAX]; static unsigned long cs_n, cs_live, cs_livei, cs_ev, cs_evi, cs_part, cs_f[8]; static uint64_t cs_tx, cs_txl, cs_txli;
static uint64_t cs_seen[2][1 << 15];
static int cs_put(int w, uint64_t k) { uint32_t h = (uint32_t)(k >> 40) & 32767; for (int i = 0; i < 8; i++) { uint64_t *q = &cs_seen[w][(h + i) & 32767]; if (*q == k) return 1; if (!*q) { *q = k; return 0; } } cs_seen[w][h] = k; return 0; }
static void cs_note(int id, const TexSrc *t, int w, int h, const uint32_t *px, int p8) {
    TexE *e = &tce[id]; cs_n++; cs_tx += (unsigned)(w * h); cs_f[t->tpsm == T8 ? 0 : t->tpsm == T4 ? 1 : t->tpsm == CT32 ? 2 : t->tpsm == CT16 ? 3 : t->tpsm == CT24 ? 4 : 5]++; if (e->nb <= 0) { cs_part++; cs_k[id].img = 0; return; }
    int bw = t->tpsm == T4 ? 32 : t->tpsm == CT32 ? 8 : 16, bh = t->tpsm == T8 || t->tpsm == T4 ? 16 : 8;
    uint64_t k = (e->vhash ^ ((uint64_t)w << 40 | (uint64_t)h << 20 | (uint64_t)(e->x0 & (bw - 1)) << 8 | (uint64_t)(e->y0 & (bh - 1)) << 4 | (uint64_t)t->tpsm)) * 0x9E3779B97F4A7C15ull | 1, a = k;
    if (p8) { uint64_t p = 14695981039346656037ull; for (int i = 0; i < 256; i++) p = (p ^ px[i]) * 0x100000001B3ull; a = (k ^ p) * 0x9E3779B97F4A7C15ull | 1; }
    { static int lg = -2; if (lg == -2) lg = getenv("CON_MISSLOG") ? atoi(getenv("CON_MISSLOG")) : -1;   /* CON_MISSLOG=<first frame>: 40 frames of decodes, one a line */
      if (lg >= 0 && (int)tc_frame >= lg && (int)tc_frame < lg + 40) {
        uint32_t tg[8], nt[8]; int m = 0, n = e->nb; for (int i = 0; i < n; i++) { uint32_t g = e->bt[i]; int j = 0; while (j < m && tg[j] != g) j++; if (j == m) { if (m == 8) continue; tg[m] = g; nt[m++] = 0; } nt[j]++; }
        int b = 0; for (int j = 1; j < m; j++) if (nt[j] > nt[b]) b = j; uint64_t mh = 1; for (int i = 0; i < n; i++) if (e->bt[i] == tg[b]) mh = (mh ^ e->bh[i]) * 0x100000001B3ull;
        fprintf(stderr, "[dec] f%llu %x/%d psm %x size %dx%d area %d,%d-%d,%d pal %08x blocks %d, uploads %d%s, largest %u, its bytes %08x, all %08x\n", tc_frame, t->tbp, t->tbw, t->tpsm, txv_w, txv_h, e->x0, e->y0, e->x1, e->y1, (unsigned)(e->k2 ^ e->k2 >> 32), n, m, m == 8 ? "+" : "", m ? nt[b] : 0, (unsigned)(mh ^ mh >> 32), (unsigned)(e->vhash ^ e->vhash >> 32)); } }
    int l = 0, li = 0; for (int i = 0; i < TC_MAX; i++) if (i != id && tce[i].used && cs_k[i].img == k) { li = 1; if (cs_k[i].all == a) l = 1; }
    int sa = cs_put(0, a), si = cs_put(1, k);
    if (l) cs_live++, cs_txl += (unsigned)(w * h); else if (li) cs_livei++, cs_txli += (unsigned)(w * h); else if (sa) cs_ev++; else if (si) cs_evi++;
    cs_k[id].img = k; cs_k[id].all = a;
}
static void cs_stats(void) {
    fprintf(stderr, "  [content] %lu decodes (T8 %lu, T4 %lu, CT32 %lu, CT16 %lu, CT24 %lu, other %lu), %.1f Mtexels: the same picture is kept already %lu (%.1f), the same with another palette %lu (%.1f); had been before %lu, with another palette %lu; no block list %lu\n",
            cs_n, cs_f[0], cs_f[1], cs_f[2], cs_f[3], cs_f[4], cs_f[5], cs_tx / 1e6, cs_live, cs_txl / 1e6, cs_livei, cs_txli / 1e6, cs_ev, cs_evi, cs_part);
    cs_n = cs_live = cs_livei = cs_ev = cs_evi = cs_part = 0; cs_tx = cs_txl = cs_txli = 0; memset(cs_f, 0, sizeof cs_f);
}

static void tc_decode(int i, const TexSrc *t) { WS(24); uint64_t dt0 = k_now_ns(), dt1, dt2;
    extern int lu_why; int why0 = lu_why; lu_why = 1;
    TexE *e = &tce[i]; tc_ver[i]++; 
    int w = e->x1 - e->x0 + 1, h = e->y1 - e->y0 + 1; par_pick((uint32_t)w * (uint32_t)h);
    blk_range(t->tpsm, t->tbp, t->tbw, e->x0, e->y0, e->x1, e->y1, &e->b0, &e->b1);
    need_why = "texture"; GLOG("[gpu] decode tex %x/%d psm %x rect %d,%d-%d,%d\n", t->tbp, t->tbw, t->tpsm, e->x0, e->y0, e->x1, e->y1);
    int nb = txv_on > 0 ? tx_blocks(t, e->x0, e->y0, e->x1, e->y1) : -1; uint64_t vh = 0; e->mode = txv_mode;
    if (nb >= 0) tx_hash(t, xb, nb, e->b0, e->b1, 1); else { gpu_vram_need(e->b0, e->b1); if (txv_on > 0) txv_nox++; }
    PROF_START(t0);
    int p8 = nb >= 0 && p8_on && (t->tpsm == T8 || t->tpsm == T4); dt1 = k_now_ns();
    uint32_t *px = gq_pxalloc(p8 ? 1024 + (size_t)w * h : (size_t)w * h * 4);
    if (p8) { tc_index(t, px, e->x0, e->y0, w, h);
        if (txv_chk) { const uint8_t *q = (const uint8_t *)(px + 256); uint32_t a = 2166136261u; for (size_t k = 0; k < (size_t)w * h; k++) a = (a ^ px[q[k]]) * 16777619u; e->pxh = a; if (sh_old || !sh_in(e->b0, e->b1)) txv_verify(e, t); } }   /* (a screen copy there: its bytes are only now fetched, for the check) */
    else { tc_pixels(t, px, e->x0, e->y0, w, h); if (txv_chk) e->pxh = px_sum(px, (size_t)w * h); }
    PROF_END(PROF_GS_TEX, t0); dt2 = k_now_ns();
    tc_texels -= e->texels; e->texels = p8 ? (size_t)w * h / 4 + 256 : (size_t)w * h; tc_texels += e->texels;   /* memory, in RGBA texels */
    e->stamp = e->checked = vepoch; e->moved = 0; e->g[0] = e->x0; e->g[1] = e->y0; e->g[2] = e->x1; e->g[3] = e->y1;
    if (nb >= 0) { e->tags = tags_ofx(nb); if (nb != e->nb || !e->bt) { free(e->bt); e->bt = malloc((size_t)nb * 12); }
        e->nb = e->bt ? nb : 0; e->bh = e->bt + nb; e->br = e->bt + 2 * nb; if (e->bt) txv_own(e, t, nb); vh = 14695981039346656037ull;
        if (e->bt) for (int k = 0; k < nb; k++) { e->bt[k] = tag_of(xb[k]); e->bh[k] = bhv[xb[k]]; vh = (vh ^ e->bh[k]) * 0x100000001B3ull; } e->vhash = vh; }
    else { e->vhash = vram_hash(e->b0, e->b1); tag_rest(e->b0, e->b1); e->tags = tags_of(e->b0, e->b1); }
    if (ms_on > 0) cs_note(i, t, w, h, px, p8);
    GCmd c = {C_TEX}; c.id = i; c.id2 = p8; c.w = w; c.h = h; c.px = px;
    gq_push(&c);
    n_decodes++; n_decoded_texels += (size_t)w * h;
    { static uint64_t in; extern unsigned long long hw_frames; uint64_t e_ = k_now_ns(); dcp[0] += dt1 - dt0; dcp[1] += dt2 - dt1; dcp[2] += e_ - dt2; if (dcp_f != hw_frames) in = 0, dcp_n = 0, dcp_f = hw_frames; in += e_ - dt0; if (in / 1000 > dcp_max) dcp_max = (unsigned)(in / 1000); if (++dcp_n > dcp_nmax) dcp_nmax = dcp_n; }
    par_note((uint32_t)w * (uint32_t)h, k_now_ns() - dt0);
    if (par_tg) { const int k_ = w * h < 16384 ? 0 : w * h < 65536 ? 1 : w * h < 200000 ? 2 : 3; par_ns[par_now][k_] += k_now_ns() - dt0; par_tx[par_now][k_] += (uint64_t)w * h; par_ph[par_now][0] += dt1 - dt0; par_ph[par_now][1] += dt2 - dt1; }
    par_now = 0;
    lu_why = why0;
}

/* CON_TAGSTAT=1: textures whose tags did not match, by place and shape: how often, how often the bytes were the same */
static int tgs_on = -1; static struct { uint32_t tbp, tbw, psm, b0, b1, n, same, dec, un; int w, h; } tgs[256];
static void tgs_note(const TexSrc *t, const TexE *e, int same, int untagged, int dec) {
    for (int i = 0; i < 256; i++) {
        if (!tgs[i].n) { tgs[i].tbp = t->tbp; tgs[i].tbw = t->tbw; tgs[i].psm = t->tpsm; tgs[i].b0 = e->b0; tgs[i].b1 = e->b1; tgs[i].w = e->x1 - e->x0 + 1; tgs[i].h = e->y1 - e->y0 + 1; }
        if (tgs[i].tbp == (uint32_t)t->tbp && tgs[i].psm == (uint32_t)t->tpsm && tgs[i].b0 == e->b0 && tgs[i].b1 == e->b1) { tgs[i].n++; tgs[i].same += same; tgs[i].dec += dec; tgs[i].un += untagged; return; }
    }
}
static void tgs_stats(void) {
    if (tgs_on <= 0) return;
    for (int n = 0; n < 14; n++) { int b = -1; for (int i = 0; i < 256; i++) if (tgs[i].n && (b < 0 || tgs[i].n * (tgs[i].b1 - tgs[i].b0 + 1) > tgs[b].n * (tgs[b].b1 - tgs[b].b0 + 1))) b = i;
        if (b < 0) break; fprintf(stderr, "  [tagstat] tex %x/%u psm %x %dx%d blocks %x-%x: %u checks, bytes same %u, untagged %u, new decodes %u\n", tgs[b].tbp, tgs[b].tbw, tgs[b].psm, tgs[b].w, tgs[b].h, tgs[b].b0, tgs[b].b1, tgs[b].n, tgs[b].same, tgs[b].un, tgs[b].dec); tgs[b].n = 0; }
    memset(tgs, 0, sizeof tgs);
}
/* CON_MISSTAT=1: what each texture decode was for: area needed / decoded, and whether the same bytes for that place were
   decoded before (needed area; whole area) */
static int ms_on = -1; static uint64_t ms_seen[4][1 << 14]; static unsigned long ms_pal, ms_pal2, ms_fmt[4], ms_n[2], ms_s0[2], ms_s1[2], ms_tags[6]; static uint64_t ms_need, ms_dec, ms_rep;
static int ms_put(int w, uint64_t k) { k |= 1; uint32_t h = (uint32_t)(k ^ k >> 32) * 0x9E3779B1u >> 18; for (int i = 0; i < 16; i++, h = (h + 1) & 16383) { if (ms_seen[w][h] == k) return 1; if (!ms_seen[w][h]) { ms_seen[w][h] = k; return 0; } } ms_seen[w][h] = k; return 0; }
static void ms_note(uint64_t k1, uint64_t k2, const TexSrc *t, const int *n, const TexE *e, int isnew) {   /* after the decode: gs_vram holds the area */
    uint32_t b0, b1; blk_range(t->tpsm, t->tbp, t->tbw, n[0], n[1], n[2], n[3], &b0, &b1);
    uint64_t k = k1 * 0x9E3779B97F4A7C15ull ^ k2 * 0xC2B2AE3D27D4EB4Full, hb = n_hash_bytes;
    uint64_t a = (vram_hash(b0, b1) ^ k) * 0x100000001B3ull ^ ((uint64_t)b0 << 32 | b1), b = (e->vhash ^ k) * 0x100000001B3ull ^ ((uint64_t)e->b0 << 32 | e->b1); n_hash_bytes = hb;
    int sa = ms_put(0, a), sb = ms_put(1, b); uint64_t na = (uint64_t)(n[2] - n[0] + 1) * (n[3] - n[1] + 1);
    { uint32_t used = 2166136261u; int f = t->tpsm, n16 = 0; if (f == T8 || f == T4) { n16 = f == T4 ? 1 : 16; int c0 = f == T4 ? (t->cpsm < 2 ? t->csa & 15 : t->csa) : 0;
          for (int i = 0; i < n16; i++) { used = (used ^ clut_bh[(c0 + i) & 31]) * 16777619u; if (t->cpsm < 2) used = (used ^ clut_bh[16 + ((c0 + i) & 15)]) * 16777619u; } }
      ms_fmt[f == T8 ? (t->cpsm < 2 ? 0 : 1) : f == T4 ? 2 : 3]++;
      uint64_t c = (e->vhash ^ k1 * 0x9E3779B97F4A7C15ull) * 0x100000001B3ull ^ ((uint64_t)e->b0 << 32 | e->b1); int sc = ms_put(2, c), sd = ms_put(3, c ^ (uint64_t)used * 0xC2B2AE3D27D4EB4Full);
      if (!sb) { ms_pal += sc; ms_pal2 += sd; } }
    ms_n[isnew]++; ms_s0[isnew] += sa; ms_s1[isnew] += sb; ms_need += na; ms_dec += e->texels; if (sa) ms_rep += e->texels;
    uint32_t tg[5]; int nt = 0; for (uint32_t q = b0; q <= b1 && nt < 5; q++) { int f = 0; for (int i = 0; i < nt; i++) f |= tg[i] == tag_of(q); if (!f) tg[nt++] = tag_of(q); } ms_tags[nt]++;
    static int nl; if (nl < 60 && tc_frame > 2400 && e->texels > 60000) { nl++; fprintf(stderr, "[miss] f%llu tex %x/%d psm %x clut %08x needed %d,%d-%d,%d decoded %d,%d-%d,%d blocks %x-%x, tags in needed %d, seen %d/%d, %s\n", tc_frame, t->tbp, t->tbw, t->tpsm, (unsigned)k2, n[0], n[1], n[2], n[3], e->x0, e->y0, e->x1, e->y1, e->b0, e->b1, nt, sa, sb, isnew ? "new entry" : "again"); }
}
/* CON_MISSTAT: of a large texture decoded again, which blocks changed since its last decode */
static void ms_change(const TexSrc *t, const TexE *e) {
    static struct { uint32_t tbp, h[4096]; int n, x0, y0; } L[4]; static int nl, nx; if (e->texels < 20000 && (e->x1 - e->x0) * (e->y1 - e->y0) < 200000) return;
    int n = tx_blocks(t, e->x0, e->y0, e->x1, e->y1); if (n <= 0 || nl > 40) return;
    int k; for (k = 0; k < 4 && !(L[k].tbp == (uint32_t)t->tbp && L[k].n == n && L[k].x0 == e->x0 && L[k].y0 == e->y0); k++) {}
    int old = k < 4; if (!old) k = nx++ & 3;
    int bw = t->tpsm == T4 ? 32 : 16, cols = e->x1 / bw - e->x0 / bw + 1, ch = 0, x0 = 9999, y0 = 9999, x1 = -1, y1 = -1; char row[80]; int rows[80] = {0};
    for (int i = 0; i < n; i++) { uint32_t h = (uint32_t)vram_hash(xb[i], xb[i]); if (old && h != L[k].h[i]) { int x = i % cols, y = i / cols; ch++; if (y < 80) rows[y]++; if (x < x0) x0 = x; if (x > x1) x1 = x; if (y < y0) y0 = y; if (y > y1) y1 = y; } L[k].h[i] = h; }
    L[k].tbp = (uint32_t)t->tbp; L[k].n = n; L[k].x0 = e->x0; L[k].y0 = e->y0;
    if (old && tc_frame > 2400) { nl++; int nr = n / cols; for (int y = 0; y < nr && y < 79; y++) row[y] = rows[y] > 9 ? '#' : (char)('0' + rows[y]); row[nr < 79 ? nr : 79] = 0;
        fprintf(stderr, "[chg] f%llu %x/%d %dx%d blocks: %d of %d changed, columns %d-%d of %d, rows %d-%d of %d; per row %s; %x %u\n", tc_frame, t->tbp, t->tbw, e->x1 - e->x0 + 1, e->y1 - e->y0 + 1, ch, n, x0, x1, cols, y0, y1, nr, row, 0, 0); }
}
static void mw_stats(void);
static void ms_stats(void) {
    if (ms_on <= 0) return; mw_stats();
    cs_stats();
    fprintf(stderr, "  [misstat] decodes: new entry %lu (seen before: needed area %lu, whole %lu), again %lu (%lu, %lu); Mtexels needed %.2f, decoded %.2f, of those seen before %.2f; transfers in the needed area 1: %lu 2: %lu 3: %lu 4: %lu 5+: %lu; not seen whole, but the same texels with another palette %lu, and the same colours in use %lu; formats T8/32 %lu T8/16 %lu T4 %lu other %lu\n",
            ms_n[1], ms_s0[1], ms_s1[1], ms_n[0], ms_s0[0], ms_s1[0], ms_need / 1e6, ms_dec / 1e6, ms_rep / 1e6, ms_tags[1], ms_tags[2], ms_tags[3], ms_tags[4], ms_tags[5], ms_pal, ms_pal2, ms_fmt[0], ms_fmt[1], ms_fmt[2], ms_fmt[3]); ms_pal = ms_pal2 = 0; memset(ms_fmt, 0, sizeof ms_fmt);
    memset(ms_n, 0, sizeof ms_n); memset(ms_s0, 0, sizeof ms_s0); memset(ms_s1, 0, sizeof ms_s1); memset(ms_tags, 0, sizeof ms_tags); ms_need = ms_dec = ms_rep = 0;
}
static unsigned long txu_chk, txu_bad;
static unsigned long txm_try, txm_ok, txm_unk, txm_cand, txm_chk, txm_bad, txm_smp[5], txm_fill, txm_fb;
static unsigned long txv_shd;
static unsigned long txv_patch, txv_pblk, txv_pall;
static void txv_tick(void) {
    extern unsigned long long hw_frames;
    if (txv_on < 0) { txv_on = getenv("CON_NOTXVER") == NULL; txv_tg = getenv("CON_TXVER_TOGGLE") != NULL; txv_chk = getenv("CON_TXVERCHECK") != NULL;
        txv_cap = getenv("CON_TEXCAP") ? (uint32_t)atoi(getenv("CON_TEXCAP")) << 20 : TC_TEXEL_CAP / 10 * 16; }
    if (txv_tg) txv_on = (int)((hw_frames / 1200) & 1) == 0;
    if (p8_tg < 0) { p8_on = gpu_has_p8 && getenv("CON_NOP8") == NULL; p8_tg = gpu_has_p8 && getenv("CON_P8_TOGGLE") != NULL; }
    if (p8_tg) p8_on = (int)((hw_frames / 2400) & 1) == 0;   /* half as often as the versions: on with 8 bit, off, on without, off */
    txv_mode = txv_on | (txv_on && p8_on) << 1;
}
static void mst_stats(void);
static void txv_stats(void) {
    if (txv_on < 0) return;
    fprintf(stderr, "  [txver] %s%s: %lu first seen, %lu more versions, %lu grown, %lu evicted, %lu by whole span, %lu patched (%lu of %lu blocks); check %lu right, %lu differ only where a screen copy lies, %lu wrong; %d kept, %.1f of %.1f Mtexels\n", txv_on ? "on" : "off", txv_on && p8_on ? " (8 bit)" : "", txv_first, txv_newv, txv_grow, txv_evict, txv_nox, txv_patch, txv_pblk, txv_pall, txv_ok, txv_shd, txv_bad,
            tc_count, tc_texels / 1048576.0, (txv_on ? txv_cap : TC_TEXEL_CAP) / 1048576.0);
    rbw_report();
    fprintf(stderr, "  [txuse] known by their uploads %lu (%lu by the map of their blocks, %lu of them checked), looked up %lu (nodes %lu); no number: no uploads %lu, one not followed %lu, too long ago %lu, gone %lu, blocks taken %lu, a part block %lu; check %lu right, %lu wrong\n", txu_n[0], txu_n[9], txu_n[10], txu_n[1], txu_n[8], txu_n[2], txu_n[3], txu_n[4], txu_n[5], txu_n[6], txu_n[7], txu_chk, txu_bad); memset(txu_n, 0, sizeof txu_n);
    fprintf(stderr, "  [txmove] looked for %lu, found %lu (candidates %lu; not taken: a block of unknown origin %lu), of those with new pieces %lu (%lu blocks); check %lu right, %lu wrong; points drawn on its own blocks %lu, on left over ones %lu, outside %lu, past the end of an upload %lu, of an older use %lu\n", txm_try, txm_ok, txm_cand, txm_unk, txm_fill, txm_fb, txm_chk, txm_bad, txm_smp[0], txm_smp[1], txm_smp[2], txm_smp[3], txm_smp[4]);
    txm_try = txm_ok = txm_cand = txm_unk = txm_fill = txm_fb = 0;
    txv_first = txv_newv = txv_grow = txv_evict = txv_nox = txv_patch = txv_pblk = txv_pall = 0;
}
static void txv_verify(const TexE *e, const TexSrc *t) {        /* the kept texture against one decoded now */
    int w = e->x1 - e->x0 + 1, h = e->y1 - e->y0 + 1; need_why = "check"; sh_quiet = 1; gpu_vram_need(e->b0, e->b1); sh_quiet = 0;
    uint32_t *p = malloc((size_t)w * h * 4); if (!p) return;
    tc_pixels(t, p, e->x0, e->y0, w, h);
    if (px_sum(p, (size_t)w * h) == e->pxh) txv_ok++; else {
        /* blocks of a small screen copy inside the area hold a constant tag (sh_tag): other bytes there are no fault, the texture does not
           sample them (txm_sampled checks that) */
        int n = e->bt ? tx_blocks(t, e->x0, e->y0, e->x1, e->y1) : -1, ns = 0, no = 0; char at[80] = ""; int al = 0;
        for (int i = 0; i < n && i < e->nb; i++) { uint32_t b = xb[i]; uint64_t v = vram_hash(b, b); if ((uint32_t)(v ^ v >> 32) == e->bh[i]) continue; const UpInf *u = up_find(tag_of(b));
            if (u && u->rel == tag_of(b) * 5) ns++; else { no++; if (al < 60) al += snprintf(at + al, sizeof at - al, " %x", b); } }
        if (n > 0 && ns && !no) { txv_shd++; free(p); return; }
        txv_bad++; if (txv_bad < 10) fprintf(stderr, "[txver] %d blocks of a screen copy, %d others:%s\n", ns, no, at);
        if (txv_bad < 10) fprintf(stderr, "[txver] kept texture differs: %x/%d psm %x %d,%d-%d,%d blocks %x-%x\n", t->tbp, t->tbw, t->tpsm, e->x0, e->y0, e->x1, e->y1, e->b0, e->b1); }
    free(p);
}
static int tx_same(const TexSrc *t, int f, int bw, int bh, int x, int y, int dx, int dy) {       /* is the next block over from the same upload? */
    uint32_t a = tag_of(lu_blk_of(f, (uint32_t)t->tbp, (uint32_t)t->tbw, (uint32_t)x, (uint32_t)y));
    return a && a == tag_of(lu_blk_of(f, (uint32_t)t->tbp, (uint32_t)t->tbw, (uint32_t)(x + dx * bw), (uint32_t)(y + dy * bh)));
}
/* the blocks of entry e whose bytes are not those it was decoded from, into dl (places in its area); xb: its blocks now */
static uint16_t dl[4096]; static unsigned long txv_patch, txv_pblk, txv_pall;
static int txv_diff(TexE *e, const TexSrc *t, int *n) {
    static uint16_t ls[4096]; int m = 0, k = 0;
    if ((*n = tx_blocks(t, e->x0, e->y0, e->x1, e->y1)) < 0 || !e->bt || e->nb != *n) return -1;
    for (int i = 0; i < *n; i++) { uint32_t g = tag_of(xb[i]); if (!g || g != e->bt[i]) { dl[m] = (uint16_t)i; ls[m++] = xb[i]; } }
    tx_hash(t, ls, m, e->b0, e->b1, 0);
    for (int i = 0; i < m; i++) { int j = dl[i]; if (bhv[ls[i]] == e->bh[j]) e->bt[j] = tag_of(ls[i]); else dl[k++] = (uint16_t)j; }
    return k;
}
static void txv_dopatch(int id, const TexSrc *t, int n, int k, int fill) { WS(25);   /* the k blocks in dl decoded into entry id's texture */
    static uint16_t ls[4096]; TexE *e = &tce[id]; tc_ver[id]++; int f = t->tpsm, bw = f == T4 ? 32 : f == CT32 ? 8 : 16, bh = f == T8 || f == T4 ? 16 : 8, p8 = p8_on && (f == T8 || f == T4), es = p8 ? 1 : 4;
    int xa = e->x0 & -bw, ya = e->y0 & -bh, cols = (e->x1 - xa) / bw + 1;
    for (int i = 0; i < k; i++) ls[i] = xb[dl[i]];
    tx_hash(t, ls, k, e->b0, e->b1, 1);
    PROF_START(t0);
    uint32_t *px = gq_pxalloc(4 + (size_t)k * (8 + (size_t)bw * bh * es)), *hd = px; *hd++ = (uint32_t)k; uint8_t *o = (uint8_t *)(hd + 2 * k);
    for (int i = 0; i < k; i++) {
        int j = dl[i], x0 = xa + j % cols * bw, y0 = ya + j / cols * bh, x1 = x0 + bw - 1, y1 = y0 + bh - 1;
        if (x0 < e->x0) x0 = e->x0; if (y0 < e->y0) y0 = e->y0; if (x1 > e->x1) x1 = e->x1; if (y1 > e->y1) y1 = e->y1;
        int w = x1 - x0 + 1, h = y1 - y0 + 1;
        *hd++ = (uint32_t)(x0 - e->x0) | (uint32_t)(y0 - e->y0) << 16; *hd++ = (uint32_t)w | (uint32_t)h << 16;
        if (p8) tc_index_px(t, o, x0, y0, w, h); else tc_pixels(t, (uint32_t *)o, x0, y0, w, h);
        o += ((size_t)w * h * es + 3) & ~(size_t)3;
        e->bt[j] = tag_of(ls[i]); e->bh[j] = bhv[ls[i]]; { const UpInf *u = up_find(e->bt[j]); e->br[j] = up_mine(u, (uint32_t)t->tbp) ? u->rel : 0; }
    }
    PROF_END(PROF_GS_TEX, t0);
    e->tags = tags_ofx(n); e->stamp = e->checked = vepoch; tc_use(e);
    GCmd c = {C_TEXPATCH}; c.id = id; c.id2 = fill; c.px = px; gq_push(&c);
    txv_patch++; txv_pblk += (unsigned)k; txv_pall += (unsigned)n;
    if (txv_chk && !e->moved) {                                  /* a fresh decode, compared by the render thread */
        int w = e->x1 - e->x0 + 1, h = e->y1 - e->y0 + 1; need_why = "check"; sh_quiet = 1; gpu_vram_need(e->b0, e->b1); sh_quiet = 0;
        uint32_t *q = gq_pxalloc((p8 ? 1024 + (size_t)w * h : (size_t)w * h * 4) + 4);
        if (p8) { tc_index(t, q, e->x0, e->y0, w, h); const uint8_t *u = (const uint8_t *)(q + 256); uint32_t a = 2166136261u; for (size_t z = 0; z < (size_t)w * h; z++) a = (a ^ q[u[z]]) * 16777619u; e->pxh = a; }
        else { tc_pixels(t, q, e->x0, e->y0, w, h); e->pxh = px_sum(q, (size_t)w * h); }
        GCmd d = {C_TEXCMP}; d.id = id; d.id2 = p8; d.w = w; d.h = h; d.px = q; gq_push(&d);
    }
}
/* The game moves its textures about: a texture used in this frame at one address is at another in the next. It uploads only the
   parts of its picture that are used, so the rest of the area holds what other textures left there, and the picture looked new
   each time (22 Dec: 2000 decodes in 5 s while walking in the village). Here a kept texture, of any address, is taken when every
   block of the area wanted that was uploaded for this texture (to this base address) is the same upload as it was decoded from,
   and every other block there was last written before the texture's newest upload, so is left over. The kept texture then
   changes its address, and is known to be right for the area wanted (g*), not for all it holds. CON_NOTXMOVE=1: off. */
static inline uint32_t tx_own(const TexSrc *t, uint32_t b) {  /* the upload block b came from, if it was one for this texture */
    static uint32_t g, d, r, z; uint32_t q = tag_of(b); if (!q) return 0;
    if (q != g || d != (uint32_t)t->tbp || z != up_seq) { const UpInf *u = up_find(q); g = q; d = (uint32_t)t->tbp; z = up_seq; r = up_mine(u, d) ? u->rel : 0; }
    return r;
}
static int txv_moved(uint64_t k1, uint64_t k2, const TexSrc *t, int x0, int y0, int x1, int y1) {
    static uint32_t rl[4096]; static uint16_t ul[4096], uj[4096], mb[4096];
    int f = t->tpsm, bw = f == T4 ? 32 : f == CT32 ? 8 : 16, bh = f == T8 || f == T4 ? 16 : 8;
    if (sh.on && sh_old) return -1;
    int n = tx_blocks(t, x0, y0, x1, y1), ax = -1; if (n < 0) return -1;
    if (sh_in_list((uint32_t)t->tbp, xb, n, 0, 16383)) return -1;
    txm_try++;
    int nu = 0;                                               /* blocks of unknown origin: must have the bytes the texture was decoded from */
    for (int i = 0; i < n; i++) { uint32_t b = xb[i], r = tx_own(t, b); rl[i] = r; if (r) { if (ax < 0) ax = i; } else if (!blk_gpu[b] && !up_find(tag_of(b))) { ul[nu] = xb[i]; uj[nu++] = (uint16_t)i; } }
    if (ax < 0) { txm_unk++; return -1; }
    int xa = x0 & -bw, ya = y0 & -bh, nx = (x1 - xa) / bw + 1, ny = n / nx, best = -1, bm = 1 << 30, bo = 0, bc = 1;
    for (int i = tc_head2[tc_bucket(K1R(k1), k2)]; i >= 0; i = tce[i].next2) {
        TexE *e = &tce[i];
        if (K1R(e->k1) != K1R(k1) || e->k2 != k2 || e->mode != txv_mode || !e->bt || e->nb <= 0 || x0 < e->x0 || y0 < e->y0 || x1 > e->x1 || y1 > e->y1) continue;
        int xe = e->x0 & -bw, ye = e->y0 & -bh, cols = (e->x1 - xe) / bw + 1, o = (ya - ye) / bh * cols + (xa - xe) / bw, m = 0;
        txm_cand++;
        for (int y = 0, k = 0; y < ny && m >= 0; y++) { const uint32_t *q = e->br + o + y * cols; for (int x = 0; x < nx; x++, k++) if (rl[k] && rl[k] != q[x]) { if (q[x]) { m = -1; break; } m++; } }
        if (m < 0 || m >= n - n / 4 || m >= bm) continue;     /* another picture there; or little of this one */
        if (nu) { uint32_t c0, c1; blk_range(f, t->tbp, t->tbw, x0, y0, x1, y1, &c0, &c1); tx_hash(t, ul, nu, c0, c1, 0);
            for (int k = 0; k < nu; k++) { int z = o + uj[k] / nx * cols + uj[k] % nx; if (bhv[ul[k]] != e->bh[z]) { if (e->br[z]) { m = -1; txm_unk++; break; } m++; } } }
        if (m < 0 || m >= bm) continue;
        best = i; bm = m; bo = o; bc = cols; if (!m) break;
    }
    if (best < 0) return -1;
    TexE *e = &tce[best]; uint32_t c0, c1; int m = 0; blk_range(f, t->tbp, t->tbw, e->x0, e->y0, e->x1, e->y1, &c0, &c1);
    for (int k = 0; k < nu; k++) rl[uj[k]] = 1;               /* (compared by bytes) */
    if (bm) for (int k = 0; k < n; k++) if (rl[k]) { int z = bo + k / nx * bc + k % nx; if (rl[k] == 1 ? bhv[xb[k]] != e->bh[z] : rl[k] != e->br[z]) { mb[m++] = (uint16_t)z; rl[k] = 0; } }
    if (txv_chk) {                                            /* the bytes of the blocks taken as the same */
        static uint16_t ls[4096]; static int lj[4096]; int q = 0; for (int k = 0; k < n; k++) if (rl[k]) { const UpInf *u = up_find(tag_of(xb[k])); if (u && up_cov[u - up_inf[0] >> 2][u - up_inf[0] & 3]) continue; ls[q] = xb[k]; lj[q++] = bo + k / nx * bc + k % nx; }
        tx_hash(t, ls, q, c0, c1, 1); int bad = 0; for (int k = 0; k < q; k++) bad |= bhv[ls[k]] != e->bh[lj[k]]; if (bad) txm_bad++; else txm_chk++; }
    int en = tx_blocks(t, e->x0, e->y0, e->x1, e->y1); if (en != e->nb) return -1;
    if (e->k1 != k1) { tc_unlink(best); e->k1 = k1; int b = tc_bucket(k1, k2); e->next = tc_head[b]; tc_head[b] = best; e->g[0] = e->g[1] = 9999; e->g[2] = e->g[3] = -1; }
    if (e->stamp != vepoch || !(x0 >= e->g[0] && y0 >= e->g[1] && x1 <= e->g[2] && y1 <= e->g[3])) e->g[0] = x0, e->g[1] = y0, e->g[2] = x1, e->g[3] = y1;   /* what was known of the rest is out of date */
    e->b0 = c0; e->b1 = c1; for (int k = 0; k < en; k++) e->bt[k] = tag_of(xb[k]);
    e->tags = tags_ofx(en); e->stamp = e->checked = vepoch; e->moved = 1; tc_use(e); txm_ok++;
    if (m) { memcpy(dl, mb, (size_t)m * 2); txv_dopatch(best, t, en, m, 1); txm_fill++; txm_fb += (unsigned)m; }   /* pieces of the picture it did not have: nothing drawn so far used them */
    return best;
}
/* a new texture: out to the ends of what was uploaded for it, so that the next draw does not need it larger (at most lim times the area wanted) */
static void txv_whole(const TexSrc *t, int *x0, int *y0, int *x1, int *y1, int lim) {
    int f = t->tpsm, bw = f == T4 ? 32 : f == CT32 ? 8 : 16, bh = f == T8 || f == T4 ? 16 : 8, mx = txv_w - 1, my = txv_h - 1;
    if (tx_blocks(t, *x0, *y0, *x1, *y1) < 0 || *x1 > mx || *y1 > my || mx > 2047 || my > 2047 || mx > t->tbw * 64 * (f == CT32 || f == CT16 || f == CT16S ? 1 : 1) - 1 + 64) return;
    int a0 = *x0 & -bw, c0 = *y0 & -bh, a1 = *x1 | (bw - 1), c1 = *y1 | (bh - 1), more = 1; const int64_t cap = (int64_t)lim * (*x1 - *x0 + 1) * (*y1 - *y0 + 1);
    int wm = t->tbw * 64 - 1; if (wm > mx) wm = mx;            /* (past the buffer's width it repeats) */
#define OWN(x, y) tx_own(t, lu_blk_of(f, (uint32_t)t->tbp, (uint32_t)t->tbw, (uint32_t)(x), (uint32_t)(y)))
    while (more) {
        more = 0;
        if (c1 + bh <= (my | (bh - 1)) && (int64_t)(a1 - a0 + 1) * (c1 + bh - c0 + 1) <= cap) for (int x = a0; x <= a1; x += bw) if (OWN(x, c1 + 1)) { c1 += bh; more = 1; break; }
        if (a1 + bw <= (wm | (bw - 1)) && (int64_t)(a1 + bw - a0 + 1) * (c1 - c0 + 1) <= cap) for (int y = c0; y <= c1; y += bh) if (OWN(a1 + 1, y)) { a1 += bw; more = 1; break; }
        if (c0 >= bh && (int64_t)(a1 - a0 + 1) * (c1 - c0 + bh + 1) <= cap) for (int x = a0; x <= a1; x += bw) if (OWN(x, c0 - 1)) { c0 -= bh; more = 1; break; }
        if (a0 >= bw && (int64_t)(a1 - a0 + bw + 1) * (c1 - c0 + 1) <= cap) for (int y = c0; y <= c1; y += bh) if (OWN(a0 - 1, y)) { a0 -= bw; more = 1; break; }
    }
#undef OWN
    if (a1 > mx) a1 = mx; if (c1 > my) c1 = my;
    if (a0 < *x0) *x0 = a0; if (c0 < *y0) *y0 = c0; if (a1 > *x1) *x1 = a1; if (c1 > *y1) *y1 = c1;
}
/* CON_MISSTAT=1: why a texture was decoded: its picture is new, had another palette, was dropped, or is kept but was not taken */
static uint64_t mw_seen[2][1 << 15]; static unsigned long mwy_n[8]; static uint64_t mwy_tx[8];
static int mw_put(int w, uint64_t k) { k = (k ^ k >> 29) * 0xBF58476D1CE4E5B9ull | 1; uint32_t h = (uint32_t)(k >> 40) & 32767; for (int i = 0; i < 8; i++, h = (h + 1) & 32767) { if (mw_seen[w][h] == k) return 1; if (!mw_seen[w][h]) break; } mw_seen[w][h] = k; return 0; }
static void ms_why(int id, const TexSrc *t, const int *nd) {
    const TexE *e = &tce[id]; int n = tx_blocks(t, nd[0], nd[1], nd[2], nd[3]), why = 0, f = t->tpsm, bw = f == T4 ? 32 : f == CT32 ? 8 : 16, bh = f == T8 || f == T4 ? 16 : 8, ax = -1; uint32_t ar = 0;
    for (int i = 0; i < n && ax < 0; i++) if ((ar = tx_own(t, xb[i])) != 0) ax = i;
    if (ax < 0) why = 0;
    else {
        int xa = nd[0] & -bw, ya = nd[1] & -bh, nx = (nd[2] - xa) / bw + 1; ax = (xa + ax % nx * bw) | (ya + ax / nx * bh) << 16;
        uint64_t k = K1R(e->k1) * 0x9E3779B97F4A7C15ull ^ (uint64_t)ar << 20 ^ (uint64_t)ax; int pal = mw_put(0, k), same = mw_put(1, k ^ e->k2 * 0xC2B2AE3D27D4EB4Full);
        if (!pal) why = 1; else if (!same) why = 2;
        else { why = 3;
            for (int i = tc_head2[tc_bucket(K1R(e->k1), e->k2)]; i >= 0; i = tce[i].next2) { const TexE *g = &tce[i]; int x = ax & 65535, y = ax >> 16; if (i == id || K1R(g->k1) != K1R(e->k1) || g->k2 != e->k2 || !g->bt || g->nb <= 0) continue;
                if ((x | (bw - 1)) < g->x0 || (y | (bh - 1)) < g->y0 || x > g->x1 || y > g->y1) continue;
                int gx = g->x0 & -bw, gy = g->y0 & -bh, c = (g->x1 - gx) / bw + 1; if (g->br[(y - gy) / bh * c + (x - gx) / bw] != ar) continue;
                int w = nd[0] < g->x0 || nd[1] < g->y0 || nd[2] > g->x1 || nd[3] > g->y1 ? 4 : 5; if (w > why) why = w;
                static int pr; if (w == 5 && txv_chk && tc_frame > 2400 && pr < 10) { pr++; int c0 = 0, c1 = 0; uint32_t s0 = ~0u, s1 = 0, d0 = ~0u, d1 = 0;
                    fprintf(stderr, "[why] f%llu %x/%d psm %x wanted %d,%d-%d,%d kept %d,%d-%d,%d, now %u; map (= same, - left over, digits: uploads ago differs):\n", tc_frame, t->tbp, t->tbw, f, nd[0], nd[1], nd[2], nd[3], g->x0, g->y0, g->x1, g->y1, up_seq);
                    for (int k = 0; k < n; k++) { uint32_t b = xb[k]; int X = xa + k % nx * bw, Y = ya + k / nx * bh; const UpInf *u = up_find(tag_of(b)); uint32_t r = tx_own(t, b), q = g->br[(Y - gy) / bh * c + (X - gx) / bw];
                        if (!(k % nx)) fprintf(stderr, "[why]   ");
                        if (!r) fprintf(stderr, u ? "    -" : "    ?"); else if (r == q) { c0++; if (u->seq < s0) s0 = u->seq; if (u->seq > s1) s1 = u->seq; fprintf(stderr, " =%3u", up_seq - u->seq); } else { c1++; if (u->seq < d0) d0 = u->seq; if (u->seq > d1) d1 = u->seq; fprintf(stderr, " %4u", up_seq - u->seq); }
                        if (k % nx == nx - 1) fprintf(stderr, "\n"); }
                    fprintf(stderr, "[why]   same %d (%u-%u ago), differ %d (%u-%u ago)\n", c0, up_seq - s1, up_seq - s0, c1, up_seq - d1, up_seq - d0);
                    for (uint32_t z = 0, p2 = 0; z < 4096 && z < up_ln && p2 < 12; z++) { uint32_t j = (up_ln - 1 - z) & 4095; if (up_log[j].dbp == (uint32_t)t->tbp) { p2++; fprintf(stderr, "[why]   upload %u ago: %x/%u psm %x at %u,%u size %ux%u tag %x\n", up_seq - up_log[j].seq, up_log[j].dbp, up_log[j].dbw, up_log[j].psm, up_log[j].x, up_log[j].y, up_log[j].w, up_log[j].h, up_log[j].tag); } } }
            } }
    }
    mwy_n[why]++; mwy_tx[why] += e->texels;
}
static void mw_stats(void) {
    static const char *nm[6] = {"no upload of its own", "new picture", "another palette", "was dropped", "kept, but a smaller area", "kept, but another block differs"};
    fprintf(stderr, "  [misswhy]"); for (int i = 0; i < 6; i++) fprintf(stderr, " %s %lu (%.2f M)%s", nm[i], mwy_n[i], mwy_tx[i] / 1e6, i < 5 ? "," : "\n"); memset(mwy_n, 0, sizeof mwy_n); memset(mwy_tx, 0, sizeof mwy_tx);
}
/* The letters' sheet (font_hi.c) is always taken whole, 256 x 144: the renderer knows it only so. A look at its first rows, once for an upload */
static int txv_sheet(const TexSrc *t) {
    static uint32_t seen[256], hit[8]; static int nh; static uint32_t px[256 + 256 * 144 / 4]; int n;
    if (t->tpsm != T8 && t->tpsm != T4) return 0;
    if ((n = tx_blocks(t, 0, 0, 255, 143)) < 0) return 0;
    uint32_t tg = tag_of(xb[0]) ^ (uint32_t)t->tbp * 0x9E3779B1u ^ (uint32_t)t->csa << 20; if (!tag_of(xb[0])) return 0;
    for (int i = 0; i < 8; i++) if (hit[i] == tg) return 1;
    if (seen[tg >> 24 ^ (tg & 255)] == tg) return 0;
    uint32_t b0, b1; blk_range(t->tpsm, t->tbp, t->tbw, 0, 0, 255, 143, &b0, &b1);
    tx_hash(t, xb, n, b0, b1, 1); tc_index(t, px, 0, 0, 256, 144);
    if (font_hi(px + 256, px, 256, 144)) { hit[nh++ & 7] = tg; return 1; }
    seen[tg >> 24 ^ (tg & 255)] = tg; return 0;
}
static int txv_get(uint64_t k1, uint64_t k2, const TexSrc *t, int x0, int y0, int x1, int y1) { WS(23);
    int b = tc_bucket(k1, k2), grow = -1, any = 0; const int nd[4] = { x0, y0, x1, y1 }; up_u[t->tbp & 16383].used = 1;
    if (ms_on < 0) ms_on = getenv("CON_MISSTAT") != NULL;
    for (int i = tc_head[b]; i >= 0; i = tce[i].next) {          /* a version whose blocks are as they were */
        TexE *e = &tce[i];
        if (e->k1 != k1 || e->k2 != k2 || e->mode != txv_mode) continue;
        any = 1;
        int covers = x0 >= e->g[0] && y0 >= e->g[1] && x1 <= e->g[2] && y1 <= e->g[3], valid = e->checked == vepoch || !vg_newer(e->b0, e->b1, e->stamp);
        if (!valid && e->tags) {
            int n = tx_blocks(t, e->x0, e->y0, e->x1, e->y1);
            uint32_t g = (n >= 0 ? sh_in_list((uint32_t)t->tbp, xb, n, e->b0, e->b1) : sh_in(e->b0, e->b1)) ? 0 : n >= 0 ? tags_ofx(n) : tags_of(e->b0, e->b1);
            if (g && g == e->tags) { valid = 1; e->stamp = vepoch; n_tag_saves++; }
        }
        if (!valid) continue;
        e->checked = vepoch;
        if (covers) { tc_use(e); if (txv_chk && !e->moved) { static unsigned k; if (!(k++ & 7)) txv_verify(e, t); } return i; }
        if (grow < 0 && !e->moved) grow = i;
    }
    { static int mv = -1; if (mv < 0) mv = getenv("CON_NOTXMOVE") == NULL; if (mv && upt_on) { int i = txv_moved(k1, k2, t, x0, y0, x1, y1); if (i >= 0) return i; } }
    int sheet = -1;
#define SHEET() if (sheet < 0 && (sheet = txv_w == 256 && txv_h >= 128 && txv_h <= 256 && y1 < 144 && x1 < 256 && txv_sheet(t)) > 0) x0 = y0 = 0, x1 = 255, y1 = 143
    if (any) {                                                   /* against each version's blocks: same bytes, or how many differ */
        int nv = 0, old = -1, rec = -1, n, k; static int maxv = -1; if (maxv < 0) maxv = getenv("CON_TEXVERS") ? atoi(getenv("CON_TEXVERS")) : 3;
        for (int i = tc_head[b]; i >= 0; i = tce[i].next) {
            TexE *e = &tce[i];
            if (e->k1 != k1 || e->k2 != k2 || e->mode != txv_mode || i == grow) continue;
            if (rec < 0 || e->last > tce[rec].last) rec = i;
            if (e->checked == vepoch || !(x0 >= e->g[0] && y0 >= e->g[1] && x1 <= e->g[2] && y1 <= e->g[3]) || (k = txv_diff(e, t, &n)) < 0) continue;
            if (!k) { e->tags = tags_ofx(n); e->stamp = e->checked = vepoch; tc_use(e); n_hash_saves++; if (txv_chk && !e->moved) txv_verify(e, t); return i; }
            nv++; if (e->last + 6 <= tc_frame && (old < 0 || e->last < tce[old].last)) old = i;
        }
        SHEET();
        if (grow < 0 && nv >= maxv && old >= 0) {                /* enough versions: the oldest one, idle for some frames, becomes this one */
            k = txv_diff(&tce[old], t, &n);
            if (k * 2 <= n && !(tce[old].x1 == 255 && tce[old].y1 == 143 && !tce[old].x0 && !tce[old].y0)) { txv_dopatch(old, t, n, k, 0); return old; }
            tc_use(&tce[old]); tc_decode(old, t); if (ms_on > 0) ms_why(old, t, nd); return old;
        }
        if (grow < 0 && rec >= 0 && !sheet) {                              /* a new version: the area of the last one, unless far larger than needed */
            TexE *e = &tce[rec]; int a0 = e->x0 < x0 ? e->x0 : x0, c0 = e->y0 < y0 ? e->y0 : y0, a1 = e->x1 > x1 ? e->x1 : x1, c1 = e->y1 > y1 ? e->y1 : y1;
            if ((int64_t)(a1 - a0 + 1) * (c1 - c0 + 1) <= 4ll * (x1 - x0 + 1) * (y1 - y0 + 1)) x0 = a0, y0 = c0, x1 = a1, y1 = c1;
        }
    }
    SHEET();
#undef SHEET
    if (grow >= 0) {                                             /* these contents, a larger area */
        TexE *e = &tce[grow];
        if (e->x0 > x0) e->x0 = x0; if (e->y0 > y0) e->y0 = y0; if (e->x1 < x1) e->x1 = x1; if (e->y1 < y1) e->y1 = y1;
        tc_use(e); txv_grow++; tc_decode(grow, t); if (ms_on > 0) { ms_note(k1, k2, t, nd, e, 0); ms_why(grow, t, nd); } return grow;
    }
    { static int lim = -1; if (lim < 0) lim = getenv("CON_TXWHOLE") ? atoi(getenv("CON_TXWHOLE")) : 4; if (lim > 0 && upt_on && !sheet) txv_whole(t, &x0, &y0, &x1, &y1, lim); }
    if (!sheet && tx_blocks(t, x0, y0, x1, y1) >= 0) {           /* new: out to the ends of the uploads at its corners */
        int f = t->tpsm, bw = f == T4 ? 32 : f == CT32 ? 8 : 16, bh = f == T8 || f == T4 ? 16 : 8, mx = txv_w - 1, my = txv_h - 1, v;
        if (x1 <= mx && y1 <= my && mx <= 2047 && my <= 2047) {
            int a0 = x0, c0 = y0, a1 = x1, c1 = y1;
            for (v = x0 & -bw; v >= bw && tx_same(t, f, bw, bh, v, y0, -1, 0); v -= bw) a0 = v - bw;
            for (v = y0 & -bh; v >= bh && tx_same(t, f, bw, bh, x0, v, 0, -1); v -= bh) c0 = v - bh;
            for (v = x1 & -bw; v + bw <= mx && tx_same(t, f, bw, bh, v, y1, 1, 0); v += bw) a1 = v + 2 * bw - 1;
            for (v = y1 & -bh; v + bh <= my && tx_same(t, f, bw, bh, x1, v, 0, 1); v += bh) c1 = v + 2 * bh - 1;
            a1 = a1 > mx ? mx : a1; c1 = c1 > my ? my : c1;
            static int lim = -1; if (lim < 0) lim = getenv("CON_TXVEXT") ? atoi(getenv("CON_TXVEXT")) : 0;   /* at most this many times the area needed */
            if ((int64_t)(a1 - a0 + 1) * (c1 - c0 + 1) <= (int64_t)lim * (x1 - x0 + 1) * (y1 - y0 + 1)) x0 = a0, y0 = c0, x1 = a1, y1 = c1;
        }
    }
    static int nmax = -1; if (nmax < 0) nmax = getenv("CON_TEXN") ? atoi(getenv("CON_TEXN")) : TC_MAX - 1;   /* CON_TEXN: textures kept at most */
    /* past the cap (24 Dec) as long as GPU memory stands free: 10 MB stay so. CON_TEXFREE=<MB>: another margin; -1: the cap alone */
    static int mfree = -2; if (mfree == -2) mfree = getenv("CON_TEXFREE") ? atoi(getenv("CON_TEXFREE")) : getenv("CON_TEXCAP") ? -1 : 10;
    extern volatile uint32_t gmem_free_b;
    while (tc_count >= nmax || (tc_texels > txv_cap && (mfree < 0 || gmem_free_b < (uint32_t)mfree << 20 || tc_texels > txv_cap + (6u << 20)))) { int c0 = tc_count; tc_evict(); if (tc_count == c0) break; txv_evict++; }
    /* free, but in small pieces (gxm_be.inc): some old textures go, two for each new one, until a large one fits again */
    { extern volatile uint32_t gmem_big_b; if (gmem_big_b < 4u << 20 && tc_texels > 6u << 20) for (int k = 0; k < 2; k++) { int c0 = tc_count; tc_evict(); if (tc_count == c0) break; txv_evict++; } }
    int i = 0; while (tc_la[i]) i++;
    TexE *e = &tce[i]; memset(e, 0, sizeof *e);
    e->used = 1; e->k1 = k1; e->k2 = k2; e->x0 = x0; e->y0 = y0; e->x1 = x1; e->y1 = y1; tc_use(e);
    e->next = tc_head[b]; tc_head[b] = i; tc_link2(i); tc_count++; if (any) txv_newv++; else txv_first++;
    tc_decode(i, t); if (ms_on > 0) { ms_note(k1, k2, t, nd, e, !any); ms_why(i, t, nd); ms_change(t, e); }
    return i;
}
/* A texture known by the number of its uploads (up_hash, 22 Dec): what was found, or decoded, for a number is right for it the next time,
   at any address. Before, every texture was known again by the tags of its blocks: ~60,000 of them looked up a frame. A place in this
   table: the texture and its version, and the area it is known to be right for. CON_NOTXUSE=1: off. */
#define TXU_N 4096
static struct { uint64_t k; uint32_t ver, last; int16_t id, g[4], a; } txu[TXU_N]; static int txu_on = -1;
/* (23 Dec) A large texture is drawn in pieces, each with an area of its own; with only the last area kept, every piece of it was looked up the
   long way in every frame (12-130 a frame). So a number whose texture is asked for in a second area gets a map of its blocks known to be right: a look
   up proves whole blocks, and that holds as long as the number and the version do. Up to 64 x 64 blocks, 256 maps, the oldest goes.
   CON_NOTXAREA=1: off; CON_TXVERCHECK=1 compares the bytes. */
static struct { uint64_t k, r[64]; uint32_t ver; int16_t id; } txa[256]; static uint32_t txa_at; static int txa_on = -1;
static int txa_blocks(int f, int x0, int y0, int x1, int y1, int *r0, int *r1, uint64_t *m) {
    int sx = f == T4 ? 5 : f == CT32 ? 3 : 4, sy = f == T8 || f == T4 ? 4 : 3;
    if (x0 < 0 || y0 < 0 || x1 < x0 || y1 < y0 || x1 >> sx > 63 || y1 >> sy > 63) return 0;
    *r0 = y0 >> sy; *r1 = y1 >> sy; *m = (~0ull >> (63 - ((x1 >> sx) - (x0 >> sx)))) << (x0 >> sx); return 1;
}
static struct { int hit, g[4]; } *txu_ck;                    /* CON_TXVERCHECK: by texture, the area of a hit (txm_sampled) */
static uint64_t txu_key(uint64_t k1, uint64_t k2, uint64_t h) {
    h = (h ^ K1R(k1)) * 0x9E3779B97F4A7C15ull; h ^= h >> 32; h = (h ^ k2) * 0xC2B2AE3D27D4EB4Full; h ^= h >> 29; return (h ^ (uint64_t)txv_mode) * 0x9E3779B97F4A7C15ull | 1;
}
static void txu_verify(const TexE *e, const TexSrc *t, int x0, int y0, int x1, int y1) {     /* the bytes of its own blocks */
    static uint16_t ls[4096]; static int lj[4096]; uint32_t c0, c1; int f = t->tpsm, bw = f == T4 ? 32 : f == CT32 ? 8 : 16, bh = f == T8 || f == T4 ? 16 : 8, q = 0, bad = 0;
    int n = tx_blocks(t, x0, y0, x1, y1); if (n < 0 || !e->bt || e->nb <= 0) return;
    int xa = x0 & -bw, ya = y0 & -bh, nx = (x1 - xa) / bw + 1, xe = e->x0 & -bw, ye = e->y0 & -bh, cols = (e->x1 - xe) / bw + 1, o = (ya - ye) / bh * cols + (xa - xe) / bw;
    for (int k = 0; k < n; k++) { const UpInf *u = up_find(tag_of(xb[k])); if (!tx_own(t, xb[k]) || u && up_cov[u - up_inf[0] >> 2][u - up_inf[0] & 3]) continue; ls[q] = xb[k]; lj[q++] = o + k / nx * cols + k % nx; }
    blk_range(f, t->tbp, t->tbw, x0, y0, x1, y1, &c0, &c1); tx_hash(t, ls, q, c0, c1, 1);
    for (int k = 0; k < q; k++) bad += bhv[ls[k]] != e->bh[lj[k]];
    if (bad) { if (txu_bad++ < 10) fprintf(stderr, "[txuse] WRONG: %x/%d psm %x area %d,%d-%d,%d: %d of %d blocks differ\n", t->tbp, t->tbw, f, x0, y0, x1, y1, bad, q); } else txu_chk++;
}
static int txu_get(uint64_t k1, uint64_t k2, const TexSrc *t, int x0, int y0, int x1, int y1) { WS(23);
    if (txu_on < 0) { txu_on = getenv("CON_NOTXUSE") == NULL && getenv("CON_NOTXMOVE") == NULL && upt_on; if (txv_chk) txu_ck = calloc(TC_MAX, sizeof *txu_ck); }
    uint64_t h = txu_on && !sh_old ? up_hash((uint32_t)t->tbp) : 0, k = 0; uint32_t s = 0, w = 0;
    if (h) {
        k = txu_key(k1, k2, h); s = (uint32_t)(k >> 40) & (TXU_N - 1) & ~3u; w = s; uint32_t age = 0;
        for (uint32_t i = s; i < s + 4; i++) {
            if (txu[i].k == k && txu[i].ver == tc_ver[txu[i].id]) {
                if (x0 >= txu[i].g[0] && y0 >= txu[i].g[1] && x1 <= txu[i].g[2] && y1 <= txu[i].g[3]) {
                    int id = txu[i].id; txu[i].last = (uint32_t)tc_frame; up_u[t->tbp & 16383].used = 1; tc_use(&tce[id]); txu_n[0]++;
                    if (txu_ck) { txu_ck[id].hit = 1; for (int z = 0; z < 4; z++) txu_ck[id].g[z] = txu[i].g[z]; static unsigned c; if (!(c++ & 7)) txu_verify(&tce[id], t, x0, y0, x1, y1); }
                    return id; }
                if (txa_on < 0) txa_on = getenv("CON_NOTXAREA") == NULL;
                int id = txu[i].id, a = txu[i].a, r0, r1; uint64_t m; const TexE *e = &tce[id];
                if (txa_on && txa[a].k == k && txa[a].ver == txu[i].ver && txa[a].id == id && x0 >= e->x0 && y0 >= e->y0 && x1 <= e->x1 && y1 <= e->y1 && txa_blocks(t->tpsm, x0, y0, x1, y1, &r0, &r1, &m)) {
                    while (r0 <= r1 && (txa[a].r[r0] & m) == m) r0++;
                    if (r0 > r1) { txu[i].last = (uint32_t)tc_frame; up_u[t->tbp & 16383].used = 1; tc_use(&tce[id]); txu_n[0]++; txu_n[9]++;
                        if (txu_ck) { txu_ck[id].hit = 1; txu_ck[id].g[0] = x0; txu_ck[id].g[1] = y0; txu_ck[id].g[2] = x1; txu_ck[id].g[3] = y1; static unsigned c; if (!(c++ & 7)) { txu_verify(&tce[id], t, x0, y0, x1, y1); txu_n[10]++; } }
                        return id; } }
                if (txa_on <= 0) { w = i; age = ~0u; } }
            if (age != ~0u) { uint32_t a = !txu[i].k || txu[i].ver != tc_ver[txu[i].id] ? 1u << 30 : (uint32_t)tc_frame - txu[i].last + 1; if (a > age) { age = a; w = i; } }
        }
        txu_n[1]++;
    }
    int id = txv_get(k1, k2, t, x0, y0, x1, y1);
    if (id >= 0 && txu_ck) txu_ck[id].hit = 0;
    if (h && id >= 0) { const int *g = tce[id].g; if (x0 >= g[0] && y0 >= g[1] && x1 <= g[2] && y1 <= g[3] && g[0] >= 0 && g[2] < 4096 && g[3] < 4096) {
        if (txa_on > 0) for (uint32_t i = s; i < s + 4; i++) if (txu[i].k == k && txu[i].ver == tc_ver[id] && txu[i].id == id) { w = i; break; }     /* else it goes beside the others: two kept textures, each right for its own part, used to push each other out */
        if (txa_on > 0 && txu[w].k == k && txu[w].ver == tc_ver[id] && txu[w].id == id) {      /* another area of the same: both are right */
            int a = txu[w].a, r0, r1; uint64_t m;
            if (txa[a].k != k || txa[a].ver != tc_ver[id] || txa[a].id != id) { a = (int)(txa_at++ & 255); memset(&txa[a], 0, sizeof txa[a]); txa[a].k = k; txa[a].ver = tc_ver[id]; txa[a].id = (int16_t)id; txu[w].a = (int16_t)a;
                if (txa_blocks(t->tpsm, txu[w].g[0], txu[w].g[1], txu[w].g[2], txu[w].g[3], &r0, &r1, &m)) for (; r0 <= r1; r0++) txa[a].r[r0] |= m; }
            if (txa_blocks(t->tpsm, g[0], g[1], g[2], g[3], &r0, &r1, &m)) for (; r0 <= r1; r0++) txa[a].r[r0] |= m;
        }
        txu[w].k = k; txu[w].ver = tc_ver[id]; txu[w].last = (uint32_t)tc_frame; txu[w].id = (int16_t)id; for (int z = 0; z < 4; z++) txu[w].g[z] = (int16_t)g[z]; } }
    return id;
}
static int tc_get(uint64_t k1, uint64_t k2, const TexSrc *t, int x0, int y0, int x1, int y1) { WS(22);
    txv_tick();
    if (txv_on) { if (trx_pend) trx_late_start(); return txu_get(k1, k2, t, x0, y0, x1, y1); }
    if (trx_pend) trx_late_start();
    if (ms_on < 0) ms_on = getenv("CON_MISSTAT") != NULL;
    const int nd[4] = { x0, y0, x1, y1 };
    int b = tc_bucket(k1, k2);
    for (int i = tc_head[b]; i >= 0; i = tce[i].next) {
        TexE *e = &tce[i];
        if (e->k1 != k1 || e->k2 != k2 || e->mode != txv_mode) continue;
        tc_use(e);
        int valid = e->checked == vepoch || !vg_newer(e->b0, e->b1, e->stamp);
        if (!valid) {                                            /* written since: same bytes again? */
            PROF_START(t0);
            uint32_t tg = e->tags ? tags_of(e->b0, e->b1) : 0;
            if (tg && tg == e->tags && !sh_in(e->b0, e->b1)) { valid = 1; e->stamp = vepoch; n_tag_saves++;
                static int ck = -1; if (ck < 0) ck = getenv("CON_UPTAGCHECK") != NULL;
                if (ck) { need_why = "texture check"; gpu_vram_need(e->b0, e->b1);
                    if (vram_hash(e->b0, e->b1) != e->vhash) { static int nb; tag_bad++; if (nb++ < 10) fprintf(stderr, "[uptag] tags equal, contents differ: tex %x blocks %x-%x\n", (unsigned)t->tbp, e->b0, e->b1); } } }
            else {
                need_why = "texture check"; gpu_vram_need(e->b0, e->b1);
                if (tag_miss[!e->tags ? 0 : !tg ? 1 : 2]++, 0) {}
                else if (!e->tags && (clr_hist(e->b0, e->b1), 0)) {}
                else if (vram_hash(e->b0, e->b1) == e->vhash) { valid = 1; e->stamp = vepoch; n_hash_saves++; tag_rest(e->b0, e->b1); e->tags = tags_of(e->b0, e->b1); }
                if (tgs_on < 0) tgs_on = getenv("CON_TAGSTAT") != NULL;
                if (tgs_on > 0) tgs_note(t, e, valid, !tg, 0);
            }
            PROF_END(PROF_GS_TEX, t0);
        }
        if (valid) e->checked = vepoch;
        int covers = x0 >= e->x0 && y0 >= e->y0 && x1 <= e->x1 && y1 <= e->y1;
        if (valid && covers) return i;
        /* grow to the union (also when the contents changed: the next draws tend to need the old area too) */
        if (e->x0 < x0) x0 = e->x0; if (e->y0 < y0) y0 = e->y0;
        if (e->x1 > x1) x1 = e->x1; if (e->y1 > y1) y1 = e->y1;
        e->x0 = x0; e->y0 = y0; e->x1 = x1; e->y1 = y1;
        tc_decode(i, t); if (ms_on > 0) ms_note(k1, k2, t, nd, e, 0);
        return i;
    }
    while (tc_count >= TC_MAX - 1 || tc_texels > TC_TEXEL_CAP) { int c0 = tc_count; tc_evict(); if (tc_count == c0) break; }
    int i = 0;
    while (tc_la[i]) i++;
    TexE *e = &tce[i];
    memset(e, 0, sizeof *e);
    e->used = 1; e->k1 = k1; e->k2 = k2; e->x0 = x0; e->y0 = y0; e->x1 = x1; e->y1 = y1; tc_use(e);
    e->next = tc_head[b]; tc_head[b] = i; tc_link2(i); tc_count++;
    tc_decode(i, t); if (ms_on > 0) ms_note(k1, k2, t, nd, e, 1);
    if (tgs_on > 0) tgs_note(t, e, 0, 0, 1);
    return i;
}

static unsigned long long n_flushes, n_prims_gpu, n_states;
static unsigned long sir_n, sir_b, sir_cut;              /* sprites sent as records, their batches, sprites that could not show */
static int spr_st = -1; static unsigned long sst[12], sso[12];      /* CON_SPRSTAT */
static unsigned long long n_drop;            /* triangles dropped: nothing inside the scissor, or no area */
static unsigned long long mesh_n, mesh_fb;   /* gs_mesh: records drawn, fed back */
static const MeshE *bst; static void st_stats(void);         /* the batch is this one mesh, which is in GPU memory already */
static unsigned long long gmw_n, gmw_off, gmw_b, gmw_p, gmw_r, gmw_eye, gmw_far;
static void tgs_stats(void), ms_stats(void), txv_stats(void);
static int two_on = -1; static unsigned long long two_p, two_b, two_t;   /* pairs, draws, draws split because the last mesh stayed single */
void gpu_stats(void) {                           /* CON_TIMING: texture cache work in the last 5 s */
    { extern unsigned long gm_n[], gm_built, gm_resets; extern uint32_t gm_used, gm_count; static unsigned long o[6], ob; static unsigned long long on, oo, obt, op;
      { extern unsigned long gm_why[16]; if (gm_why[1] | gm_why[2] | gm_why[3] | gm_why[4] | gm_why[5] | gm_why[6] | gm_why[7] | gm_why[8] | gm_why[9]) {
          fprintf(stderr, "  [gpumesh] new meshes with no GPU form, by cause:"); for (int k = 1; k < 16; k++) if (gm_why[k]) { fprintf(stderr, " %d: %lu", k, gm_why[k]); gm_why[k] = 0; } fprintf(stderr, "\n"); } }
      { extern unsigned long gm_farn; if (gm_farn) { fprintf(stderr, "  [gpumesh] %lu new meshes past 16 bits, shifted\n", gm_farn); gm_farn = 0; } }
      if (gm_built) fprintf(stderr, "  [gpumesh] %lu on the GPU (%llu drawn, %llu off screen); on the CPU: %lu form, %lu eye plane, %lu guard band, %lu lights, %lu other; %lu built, %u kept in %u KB; %llu batches, %.1f matrices each\n",
          gm_n[0] - o[0], gmw_n - on, gmw_off - oo, gm_n[1] - o[1], gm_n[2] - o[2], gm_n[3] - o[3], gm_n[4] - o[4], gm_n[5] - o[5], gm_built - ob, gm_count, gm_used >> 10, gmw_b - obt, gmw_b > obt ? (double)(gmw_p - op) / (gmw_b - obt) : 0.0);
      memcpy(o, gm_n, sizeof o); ob = gm_built; on = gmw_n; oo = gmw_off; obt = gmw_b; op = gmw_p; fprintf(stderr, "  [meshref] %llu batches by reference; %llu meshes drawn across the eye plane, %llu behind it or beyond the far one\n", gmw_r, gmw_eye, gmw_far); gmw_r = gmw_eye = gmw_far = 0; st_stats();
      { extern unsigned long gm_moves, gm_mv_n, gm_mv_drop, rp_moves, rp_mv_n, rp_mv_drop; extern uint64_t gm_mv_ns, gm_mv_wait, rp_mv_ns, rp_mv_wait;
        extern void rv_stats(void); rv_stats();
        extern uint64_t gm_tb[3]; if (gm_tb[2]) fprintf(stderr, "  [build] %u meshes: decode %.1f ms, fill %.1f ms\n", (unsigned)gm_tb[2], gm_tb[0] / 1e6, gm_tb[1] / 1e6); gm_tb[0] = gm_tb[1] = gm_tb[2] = 0;
        if (gm_moves || rp_moves) fprintf(stderr, "  [segs] mesh store: %lu segments emptied, %lu meshes moved, %lu dropped, %.1f ms, waited %.1f ms; replay records: %lu segments, %lu moved, %lu dropped, %.1f ms, waited %.1f ms\n",
            gm_moves, gm_mv_n, gm_mv_drop, gm_mv_ns / 1e6, gm_mv_wait / 1e6, rp_moves, rp_mv_n, rp_mv_drop, rp_mv_ns / 1e6, rp_mv_wait / 1e6);
        gm_moves = gm_mv_n = gm_mv_drop = rp_moves = rp_mv_n = rp_mv_drop = 0; gm_mv_ns = gm_mv_wait = rp_mv_ns = rp_mv_wait = 0; }
      { extern unsigned long gm_hk, gm_hq, gm_kn, gm_bm, gm_probe, gm_hby[4]; fprintf(stderr, "  [gpumesh] hashed %lu (%lu qw, %lu key2 probes; per-frame data %lu, recording %lu, after a refusal %lu, static not replayed %lu), known %lu; %lu matrices in records\n", gm_hk, gm_hq, gm_probe, gm_hby[0], gm_hby[1], gm_hby[2], gm_hby[3], gm_kn, gm_bm); memset(gm_hby, 0, sizeof gm_hby); gm_hk = gm_hq = gm_kn = gm_bm = gm_probe = 0; }
      { extern unsigned long gm_ivok, gm_ivx, gm_ivbad; fprintf(stderr, "  [boxiv] decided by the bound %lu, by the exact box %lu, bound wrong %lu\n", gm_ivok, gm_ivx, gm_ivbad); gm_ivok = gm_ivx = gm_ivbad = 0; } }
    fprintf(stderr, "  [two] %s: %llu meshes in both passes at once, in %llu draws; %llu ended with a single one\n", two_on > 0 ? "on" : "off", two_p, two_b, two_t); two_p = two_b = two_t = 0;
    fprintf(stderr, "  [gpumesh] mesh flushes: split %lu, xyoffset %lu, env %lu, light %lu (both %lu)\n", mf_split, mf_a, mf_env, mf_lt, mf_both);
    mf_split = mf_a = mf_env = mf_lt = mf_both = 0;
    fprintf(stderr, "  [strip] ran %lu loops; rejected: prim %lu, regs %lu, fixed ST %lu, flat %lu, pending UV %lu\n",
            st_ok_loops, st_rej_prim, st_rej_regs, st_rej_fst, st_rej_iip, st_rej_vq);
    fprintf(stderr, "  [strip] reg list: last XYZ2 %lu, XYZF3 %lu, XYZ3 %lu, other %lu; extra reg %lu, multi RGBAQ/UV %lu\n",
            sr_last5, sr_lastc, sr_lastd, sr_lastx, sr_extra, sr_multi);
    { fprintf(stderr, "  [strip] last register of rejected lists:"); for (int i = 0; i < 16; i++) if (sr_last_hist[i]) fprintf(stderr, " %x: %lu,", i, sr_last_hist[i]); fprintf(stderr, "\n"); }
    { fprintf(stderr, "  [strip] A+D register in rejected lists:"); for (int i = 0; i < 256; i++) if (sr_ad[i]) fprintf(stderr, " %02x: %lu,", i, sr_ad[i]); fprintf(stderr, "\n"); memset(sr_ad, 0, sizeof sr_ad); }
    if (sst[0]) fprintf(stderr, "  [sprstat] outside: left %lu, right %lu, above %lu, below %lu; by < 4 pixels %lu, < 8 %lu, < 16 %lu, < 32 %lu, < 64 %lu, more %lu; with colours %lu, without %lu\n", sso[0], sso[1], sso[2], sso[3], sso[4], sso[5], sso[6], sso[7], sso[8], sso[9], sso[10], sso[11]), memset(sso, 0, sizeof sso), fprintf(stderr, "  [sprstat] %lu sprites in %lu lists: outside %lu, no size %lu, no strength %lu, black %lu; pixels < 2: %lu, < 16: %lu, < 64: %lu, < 1024: %lu, more %lu; in lists where none shows %lu\n", sst[0], sst[11], sst[1], sst[2], sst[3], sst[4], sst[5], sst[6], sst[7], sst[8], sst[9], sst[10]); memset(sst, 0, sizeof sst);
    par_stats(); if (dcp[1]) fprintf(stderr, "  [decode] ms: blocks and hashes %.1f, unpacking %.1f, the rest %.1f; at most %.1f ms and %u textures in a vblank\n", dcp[0] / 1e6, dcp[1] / 1e6, dcp[2] / 1e6, dcp_max / 1e3, dcp_nmax); memset(dcp, 0, sizeof dcp); dcp_max = dcp_nmax = 0;
    if (sir_n || sir_cut) fprintf(stderr, "  [sprinst] %lu sprites in records, %lu batches; %lu could not show\n", sir_n, sir_b, sir_cut); sir_n = sir_b = sir_cut = 0;
    fprintf(stderr, "  [sprites] %s: %lu lists, %lu sprites (and %lu not drawn); left to the general path: pending %lu, no UV %lu, texture shift %lu;", spr_on > 0 ? "on" : "off", spr_lists, spr_n, spr_adc, spr_rej[0], spr_rej[1], spr_rej[2]);
    for (int i = 0; i < 16; i++) if (gl_n[i]) fprintf(stderr, " %u:%llx/%d %lu (%lu),", gl_k[i].pr, (unsigned long long)gl_k[i].regs, gl_k[i].nreg, gl_n[i], gl_q[i]);   /* the other register lists: PRIM type, registers, how many (quadwords) */
    fprintf(stderr, "\n"); spr_lists = spr_n = spr_adc = 0; memset(spr_rej, 0, sizeof spr_rej); memset(gl_n, 0, sizeof gl_n); memset(gl_q, 0, sizeof gl_q);
    st_ok_loops = st_rej_prim = st_rej_regs = st_rej_fst = st_rej_iip = st_rej_vq = 0;
    sr_last5 = sr_lastc = sr_lastd = sr_lastx = sr_extra = sr_multi = 0; memset(sr_last_hist, 0, sizeof sr_last_hist);
    static unsigned long long d0, t0, h0, p0, s0, f0;
    fprintf(stderr, "  textures: %llu decodes (%llu texels), %llu hash saves, %d cached (%lu texels); prims %llu (and %llu not visible, dropped), state recomputes %llu, batches %llu\n",
            n_decodes - d0, n_decoded_texels - t0, n_hash_saves - h0, tc_count, (unsigned long)tc_texels, n_prims_gpu - p0, n_drop, n_states - s0, n_flushes - f0); n_drop = 0;
    fprintf(stderr, "  uploads by format (time / pieces / KB):");
    for (int k = 0; k < 64; k++) if (up_n[k]) { fprintf(stderr, " %02x %.3f s / %llu / %llu,", k, up_ns[k] / 1e9, (unsigned long long)up_n[k], (unsigned long long)up_px[k] >> 7); up_n[k] = up_ns[k] = up_px[k] = 0; }
    fprintf(stderr, " %llu KB hashed for texture checks, %llu checks by upload tags (%lu transfers tagged)\n", (unsigned long long)n_hash_bytes >> 10, n_tag_saves, n_tagged); n_hash_bytes = 0; n_tag_saves = 0; n_tagged = 0;
    fprintf(stderr, "  [uptag] pieces: copied+hashed %lu, in place but new %lu, transfers unaligned %lu, copied too big %lu, in place %lu; checks missed: entry untagged %lu, blocks untagged %lu, differ %lu\n", tag_why[0], tag_why[1], tag_why[2], tag_why[3], tag_why[5], tag_miss[0], tag_miss[1], tag_miss[2]); memset(tag_why, 0, sizeof tag_why); memset(tag_miss, 0, sizeof tag_miss);
    if (tag_bad) fprintf(stderr, "  [uptag] %lu tag matches with different contents\n", tag_bad); tag_bad = 0;
    fprintf(stderr, "  [uptag] first untagged block cleared by: never %lu, transfer start %lu, transfer end %lu, other %lu, gpu target %lu, copy %lu\n", clr_n[0], clr_n[1], clr_n[2], clr_n[3], clr_n[4], clr_n[5]); memset(clr_n, 0, sizeof clr_n);
    lu_stats(); fx_stats(); txf_stats(); tgs_stats(); ms_stats(); txv_stats(); mst_stats();
    if (ts_n && ts_ns[1]) fprintf(stderr, "  [trxstart] %lu: before %.3f s, pending draw %.3f, marking %.3f, odd rows %.3f, begin %.3f (%lu evictions, %llu blocks walked), direct %.3f\n", ts_n, ts_ns[0] / 1e9, ts_ns[1] / 1e9, ts_ns[2] / 1e9, ts_ns[3] / 1e9, ts_ns[4] / 1e9, lu_ev_n, (unsigned long long)lu_ev_blk, ts_ns[5] / 1e9);
    memset(ts_ns, 0, sizeof ts_ns); ts_n = lu_ev_n = 0; lu_ev_blk = 0; { extern void sn_stats(void); sn_stats(); }
    { extern unsigned long rq_w[8][4]; fprintf(stderr, "  [ch2 KB] by tag kind (short/kind/young/ref):"); for (int i = 0; i < 8; i++) if (rq_w[i][0] | rq_w[i][1] | rq_w[i][2] | rq_w[i][3]) fprintf(stderr, " %d: %lu/%lu/%lu/%lu", i, rq_w[i][0] >> 8, rq_w[i][1] >> 8, rq_w[i][2] >> 8, rq_w[i][3] >> 8); fprintf(stderr, "\n"); memset(rq_w, 0, sizeof rq_w); }
    { extern void ws_stats(void); ws_stats(); }
    fprintf(stderr, "  [updrop] %s: %lu target uploads dropped before a full clear, %lu done\n", upd_on > 0 ? "on" : "off", upd_n, upd_up); upd_n = upd_up = 0;
    if (gph_on > 0) {
        static const char *gn[7] = {"strip_run", "slow state checks (with flushes)", "flushes", "gsw records", "general prims", "strip main loops", "input touch"};
        fprintf(stderr, "  [gsphase]");
        for (int k = 0; k < 7; k++) fprintf(stderr, " %s %.3f s / %llu,", gn[k], gph_ns[k] / 1e9, (unsigned long long)gph_n[k]);
        fprintf(stderr, " main-loop vertices %llu; kicks of 0210 %.3f s / %llu, other kicks %.3f s / %llu\n", (unsigned long long)gph_ns[7],
                gph_ns[8] / 1e9, (unsigned long long)gph_n[8], gph_ns[9] / 1e9, (unsigned long long)gph_n[9]);
        { extern uint64_t gw_ns[128], gw_n[128];            /* CON_GSPHASE: register writes other than vertex data */
          fprintf(stderr, "  [gsphase] register writes:");
          for (int k = 0; k < 128; k++) if (gw_n[k]) fprintf(stderr, " %02x %.3f s/%llu,", k, gw_ns[k] / 1e9, (unsigned long long)gw_n[k]);
          fprintf(stderr, "\n"); memset(gw_ns, 0, sizeof gw_ns); memset(gw_n, 0, sizeof gw_n); }
        fprintf(stderr, "  [gsphase] by record type:");
        for (int k = 0; k < 16; k++) if (gph_ty_n[k]) fprintf(stderr, " %d: %.3f s / %llu,", k, gph_ty_ns[k] / 1e9, (unsigned long long)gph_ty_n[k]);
        fprintf(stderr, "\n  [gsphase] kicks by VU1 program:");
        for (int n = 0; n < 8; n++) { int b = -1; for (int i = 0; i < 0x800; i++) if (gph_pg_n[i] && (b < 0 || gph_pg_ns[i] > gph_pg_ns[b])) b = i;
            if (b < 0) break; fprintf(stderr, " %04x %.3f s / %llu,", b << 3, gph_pg_ns[b] / 1e9, (unsigned long long)gph_pg_n[b]); gph_pg_n[b] = 0; gph_pg_ns[b] = 0; }
        fprintf(stderr, "\n"); memset(gph_ty_ns, 0, sizeof gph_ty_ns); memset(gph_ty_n, 0, sizeof gph_ty_n); memset(gph_pg_ns, 0, sizeof gph_pg_ns); memset(gph_pg_n, 0, sizeof gph_pg_n);
        {   static const char *kn[16] = {"point", "line", "line strip", "tri", "tri strip", "tri fan", "sprite", "regs (A+D)", "cont. packed", "cont. reglist", "cont. image", "cont. image", "reglist", "image", "?", "?"};
            fprintf(stderr, "  [gifrec] GIF records (path:first tag: time / records / qwords / tags):");
            for (int n = 0; n < 12; n++) { int b = -1; for (int i = 0; i < 64; i++) if (gr_n[i] && (b < 0 || gr_ns[i] > gr_ns[b])) b = i;
                if (b < 0) break; fprintf(stderr, " P%d %s %.3f s / %llu / %llu / %llu,", b >> 4, kn[b & 15], gr_ns[b] / 1e9, (unsigned long long)gr_n[b], (unsigned long long)gr_q[b], (unsigned long long)gr_tags[b]); gr_n[b] = 0; gr_ns[b] = 0; }
            { extern uint64_t gw_ns[128], gw_n[128]; fprintf(stderr, "\n  [gsreg] register writes (reg: time / count):");
              for (int n = 0; n < 10; n++) { int b = -1; for (int i = 0; i < 128; i++) if (gw_n[i] && (b < 0 || gw_ns[i] > gw_ns[b])) b = i;
                  if (b < 0) break; fprintf(stderr, " %02x %.3f s / %llu,", b, gw_ns[b] / 1e9, (unsigned long long)gw_n[b]); gw_n[b] = 0; gw_ns[b] = 0; }
              memset(gw_n, 0, sizeof gw_n); memset(gw_ns, 0, sizeof gw_ns); }
            { extern uint64_t cl_ns[4], cl_n, cl_same; fprintf(stderr, "\n  [clut] %llu loads (%llu left the CLUT unchanged): flush %.3f s, vram need %.3f s, reads %.3f s, hash %.3f s",
                (unsigned long long)cl_n, (unsigned long long)cl_same, cl_ns[0] / 1e9, cl_ns[1] / 1e9, cl_ns[2] / 1e9, cl_ns[3] / 1e9); memset(cl_ns, 0, sizeof cl_ns); cl_n = cl_same = 0; }
            fprintf(stderr, "\n"); memset(gr_ns, 0, sizeof gr_ns); memset(gr_q, 0, sizeof gr_q); memset(gr_tags, 0, sizeof gr_tags); memset(gr_n, 0, sizeof gr_n); }
        fprintf(stderr, "  [gsmesh] %llu packets drawn as whole meshes, %llu not\n", mesh_n, mesh_fb); mesh_n = mesh_fb = 0; memset(gph_ns, 0, sizeof gph_ns); memset(gph_n, 0, sizeof gph_n);
    }
    if (sp_on > 0 && sp_verts) {
        static const char *nm[8] = {"call setup", "unpack+convert", "bbox+prim_state", "batch/idx alloc", "uv bounds+emit", "window move", "call end", "?"};
        double ovh = sp_clk * sp_reads, tot = 0; for (int k = 0; k < 7; k++) tot += sp_ns[k];
        fprintf(stderr, "  [stripprof] %llu calls, %llu vertices, %llu triangles sampled; clock %.0f ns/read; ns per vertex:", (unsigned long long)sp_calls,
                (unsigned long long)sp_verts, (unsigned long long)sp_tris, sp_clk);
        for (int k = 0; k < 7; k++) fprintf(stderr, " %s %.0f,", nm[k], (sp_ns[k] - ovh * sp_ns[k] / (tot > 0 ? tot : 1)) / sp_verts);
        fprintf(stderr, " total %.0f (raw %.0f)\n", (tot - ovh) / sp_verts, tot / sp_verts);
        memset(sp_ns, 0, sizeof sp_ns); sp_reads = sp_verts = sp_calls = sp_tris = 0;
    }
    d0 = n_decodes; t0 = n_decoded_texels; h0 = n_hash_saves; p0 = n_prims_gpu; s0 = n_states; f0 = n_flushes;
}

/* ---------------- batches ---------------- */
typedef struct {
    GDraw d;
    int skip, pass2, p2cmask, p2zwrite;
    int tcache;                       /* texture comes from the cache (resolved at flush) */
    uint64_t k1, k2; TexSrc src; int tw, th, wms, wmt;
    int minu, maxu, minv, maxv;
} BState;
static BState bs, cs;
/* CON_SPLITLOG: why batches end (which state differs from the batch's), counted per category; "only" = the sole difference */
static const char *sp_name[] = {"target", "prim", "texture", "tex coords/region", "filter/wrap", "shader key", "blend", "depth",
    "colour mask", "scissor", "alpha ref", "texa", "fog colour", "2-pass"};
#define SP_N 14
static unsigned long long sp_any[SP_N], sp_only[SP_N], sp_splits, sp_multi;
static int spl_on = -1; static unsigned long long fs_site_n[4096]; static int fs_site_id[4096];
static void sp_count(const BState *a, const BState *b) {
    const GDraw *x = &a->d, *y = &b->d; int m[SP_N] = {0};
    m[0] = x->rt != y->rt;
    m[1] = x->prim != y->prim;
    m[2] = x->tex != y->tex || x->tex_rt != y->tex_rt || a->tcache != b->tcache || a->k1 != b->k1 || a->k2 != b->k2 || memcmp(&a->src, &b->src, sizeof a->src);
    m[3] = memcmp(x->texscale, y->texscale, sizeof x->texscale) || memcmp(x->texorg, y->texorg, sizeof x->texorg) || memcmp(x->texsize, y->texsize, sizeof x->texsize)
        || memcmp(x->region, y->region, sizeof x->region) || a->tw != b->tw || a->th != b->th || a->wms != b->wms || a->wmt != b->wmt
        || a->minu != b->minu || a->maxu != b->maxu || a->minv != b->minv || a->maxv != b->maxv;
    m[4] = x->linear != y->linear || x->wrap_s != y->wrap_s || x->wrap_t != y->wrap_t;
    m[5] = x->key != y->key;
    m[6] = x->blend != y->blend || x->beq != y->beq || x->bsrc != y->bsrc || x->bdst != y->bdst || x->fix != y->fix;
    m[7] = x->ztest != y->ztest || x->zfunc != y->zfunc || x->zwrite != y->zwrite;
    m[8] = x->cmask != y->cmask;
    m[9] = memcmp(x->sc, y->sc, sizeof x->sc) != 0;
    m[10] = x->aref != y->aref;
    m[11] = x->ta0 != y->ta0 || x->ta1 != y->ta1;
    m[12] = memcmp(x->fogcol, y->fogcol, sizeof x->fogcol) != 0;
    m[13] = a->pass2 != b->pass2 || a->p2cmask != b->p2cmask || a->p2zwrite != b->p2zwrite || a->skip != b->skip;
    int n = 0, last = 0;
    for (int i = 0; i < SP_N; i++) if (m[i]) { sp_any[i]++; n++; last = i; }
    sp_splits++;
    if (n == 1) sp_only[last]++; else if (n > 1) sp_multi++;
}
static void sp_report(void);
static void sp_tick(void) {                                    /* every 5 s */
    extern uint64_t k_now_ns(void); static uint64_t t0; static unsigned long long fl0;
    uint64_t t = k_now_ns(); if (!t0) t0 = t;
    if (t - t0 < 5000000000ull) return;
    t0 = t;
    fprintf(stderr, "[split] %llu flushes in all\n", n_flushes - fl0); fl0 = n_flushes;
    sp_report();
}
static void sp_report(void) {
    if (spl_on <= 0) return;
    fprintf(stderr, "[split] %llu state splits (%llu with several differences); any/only:", sp_splits, sp_multi);
    for (int i = 0; i < SP_N; i++) if (sp_any[i]) fprintf(stderr, " %s %llu/%llu,", sp_name[i], sp_any[i], sp_only[i]);
    fprintf(stderr, "\n[split] flushes by call site (gs.c line, or gs_gpu.inc line + 100000):");
    for (int i = 0; i < 4096; i++) if (fs_site_n[i]) { fprintf(stderr, " %d: %llu,", fs_site_id[i], fs_site_n[i]); fs_site_n[i] = 0; }
    fprintf(stderr, "\n");
    memset(sp_any, 0, sizeof sp_any); memset(sp_only, 0, sizeof sp_only); sp_splits = sp_multi = 0;
}

static uint32_t bn;                   /* vertices in the batch */
static int bspr, want_spr;                                      /* the batch is GSpr sprites (K_SPR) */
static int bmesh, want_mesh, bplit; static uint32_t pal_n, bmv, bmi; static int bref; static MeshU *bmu;   /* the batch is model meshes (gs_mesh_gpu): matrices used, uniforms */
static uint32_t bi;                   /* triangle indices in the batch (relative to its first vertex) */
static int bx0, by0, bx1, by1;        /* batch bounding box in pixels */
static float bu0, bu1, bv0, bv1; static int bfull_u, bfull_v;


/* Two passes in one draw (CON_GXM; K_TWO). Program 0220 draws each piece of a shiny model twice in a row: its reflection
   (opaque, UV from the normals), then its own texture blended on top, with no register written between; the PRIM's
   context switches the state. So every piece cost two draws and two state derivations. When a mesh repeats the last one
   with the second state, the batch is marked: every mesh in it is drawn with bs, then bs2, by one shader, and the
   following pieces join. CON_NOTWO=1: off; CON_TWO_TOGGLE=1: off in every other 1200 vblanks; CON_TWOCHECK=1 (gxm_be.inc) */
static int btwo, bt_open;                       /* bt_open: the batch's last mesh had no second pass yet */
static BState bs2; static float bt_env[4]; static MeshRef *bt_f; static uint32_t bt_rg, bt_rt, bt_prim;   /* bs2 holds while these stand */
static float b2u0, b2u1, b2v0, b2v1; static int b2full_u, b2full_v;
static uint32_t dm_gen, dm_rg, dm_prim, cm_st, cm_rt, cm_rg, cm_prim;   /* what D and cs were derived from, if no one derived them since */
static GVtx *batch_room(uint32_t n);

static void bounds_reset(void) { bu0 = bv0 = 1e30f; bu1 = bv1 = -1e30f; bfull_u = bfull_v = 0; bx0 = by0 = 1 << 30; bx1 = by1 = -(1 << 30); }

static void tex_rect_axis(int full, float lo, float hi, int size, int mode, int rmin, int rmax, int *a, int *b) {
    if (mode == 2) { *a = rmax; *b = rmax | rmin; }              /* region repeat: (u & min) | max */
    else if (mode == 1) { *a = rmin; *b = rmax; }                /* region clamp */
    else if (full || lo > hi) { *a = 0; *b = size - 1; }
    else {
        int l = (int)floorf(lo) - 1, h = (int)ceilf(hi) + 1;
        if (l < 0) l = 0; if (h > size - 1) h = size - 1;
        if (l > h) { l = 0; h = size - 1; }
        *a = l; *b = h;
    }
    if (*a < 0) *a = 0; if (*b > 2047) *b = 2047; if (*b < *a) *b = *a;
}

/* does the pending batch sample through the CLUT? only then must a CLUT change flush it */
static int gpu_batch_uses_clut(void) {
    if (!bn || !bs.tcache) return 0;
    int f = bs.src.tpsm, g = btwo ? bs2.src.tpsm : f;
    if (g == T8 || g == T8H || g == T4 || g == T4HL || g == T4HH) return 1;
    return f == T8 || f == T8H || f == T4 || f == T4HL || f == T4HH;
}

/* CON_GSPHASE: unsampled GS worker phase times (clock reads per call / flush / slow state check, not per vertex) */
static inline uint64_t gph_t(void) { return gph_on > 0 ? k_now_ns() : 0; }
#define GPH(k, t0) do { if (t0) { gph_ns[k] += k_now_ns() - (t0); gph_n[k]++; } } while (0)
static void gpu_flush_at_(int site);
static void gpu_flush_at(int site) { uint64_t t0 = gph_t(); gpu_flush_at_(site); GPH(2, t0); }
/* CON_MESHSTAT=1: what the model batches repeat, what splits them, how few there could be, and where a mesh record's time goes */
static int mst_on = -1; static uint64_t mst_sig, mst_ns[5], mst_fl; static unsigned long mst_nr, mst_c[24]; static uint64_t mst_by[4];
typedef struct { GDraw d; int pass2, plit; float a[4], env[4]; uint64_t lt; } MstKey;
static MstKey mst_prev; static int mst_have;                  /* the batch before, if it was a mesh batch */
#define MST_T (1u << 16)
static struct { uint64_t k; uint32_t f, win; } mst_t[2][MST_T]; static uint32_t mst_win = 1;
static struct { uint64_t k; } mst_run[512]; static int mst_rn;   /* the states of the run of opaque mesh batches */
static uint64_t mst_h(uint64_t h, const void *p, size_t n) { const uint8_t *b = p; for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 0x100000001B3ull; return h; }
static int mst_seen(int t, uint64_t k, int *first) {          /* seen in the last second; first: not yet in this window */
    if (!k) k = 1; uint32_t i = (uint32_t)(k ^ k >> 32) & (MST_T - 1); int n = 0;
    while (mst_t[t][i].k && mst_t[t][i].k != k && n++ < 64) i = (i + 1) & (MST_T - 1);
    int s = mst_t[t][i].k == k && (uint32_t)tc_frame - mst_t[t][i].f <= 60 && (uint32_t)tc_frame != 0; *first = !(mst_t[t][i].k == k && mst_t[t][i].win == mst_win);
    mst_t[t][i].k = k; mst_t[t][i].f = (uint32_t)tc_frame; mst_t[t][i].win = mst_win; return s;
}
/* pairs: a batch with the same meshes, places and matrices as the one before (a surface drawn twice: two textures). Units: a pair
   or a lone batch; ul: how many are left if units one after another with the same states were one draw (60000 vertices at most) */
static struct { uint64_t geo, dk, uk; int un, paired; uint32_t nv; GDraw d; uint64_t mh[MESH_PAL]; int mn; } mst_u;
static struct { uint64_t h[64]; int n; } mst_pl[3]; static const int mst_pm[3] = {16, 32, 64};   /* joined draws with at most this many matrices */ static unsigned long mst_uc[8], mst_sr, mst_sv, mst_tv;
static struct { GDraw a, b; float ea[4], eb[4]; unsigned long n; int p2; } mst_pk[24]; static int mst_pn; static float mst_ea[4];
static void mst_unit(uint64_t key, uint32_t nv) {
    for (int k = 0; k < 3; k++) { int add = 0, nw = key != mst_u.uk || mst_u.nv + nv >= 60000;
        for (int i = 0; i < mst_u.mn; i++) { int j = 0; while (j < mst_pl[k].n && mst_pl[k].h[j] != mst_u.mh[i]) j++; if (j == mst_pl[k].n) add++; }
        if (nw || mst_pl[k].n + add > mst_pm[k]) { mst_uc[4 + k]++; mst_pl[k].n = 0; }
        for (int i = 0; i < mst_u.mn; i++) { int j = 0; while (j < mst_pl[k].n && mst_pl[k].h[j] != mst_u.mh[i]) j++; if (j == mst_pl[k].n) mst_pl[k].h[mst_pl[k].n++] = mst_u.mh[i]; } }
    mst_uc[2]++; if (key != mst_u.uk || mst_u.nv + nv >= 60000) { mst_uc[3]++; mst_u.nv = 0; } mst_u.uk = key; mst_u.nv += nv; }
static void mst_close(void) { if (mst_u.un) mst_unit(mst_u.dk, (uint32_t)mst_u.un); mst_u.un = 0; }   /* the batch waiting for its second pass had none */
static void mst_pair(const GCmd *c, int mesh) {
    if (!mesh) { mst_close(); mst_u.uk = 0; return; }
    mst_tv += (unsigned)c->id2; uint64_t geo = mst_h(mst_sig, bmu->m, 64 * pal_n), dk = mst_h(1 + bs.pass2, &c->d, sizeof c->d); dk = mst_h(dk, bmu->env, 16); dk = mst_h(dk, bmu->lt, sizeof bmu->lt); mst_uc[0]++;
    if (mst_u.un && mst_u.geo == geo) {
        mst_sr += c->vcnt - MESH_UV; mst_sv += (unsigned)c->id2; mst_uc[1]++; mst_unit(mst_h(mst_u.dk, &dk, 8), (uint32_t)c->id2); mst_u.un = 0;
        GDraw a = mst_u.d, b = c->d; GDraw *q[2] = {&a, &b}; for (int i = 0; i < 2; i++) { q[i]->tex = 0; memset(q[i]->texorg, 0, 8); memset(q[i]->texscale, 0, 8); memset(q[i]->texsize, 0, 8); memset(q[i]->region, 0, 16); q[i]->wrap_s = q[i]->wrap_t = 0; }
        int i = 0; while (i < mst_pn && (memcmp(&mst_pk[i].a, &a, sizeof a) || memcmp(&mst_pk[i].b, &b, sizeof b) || memcmp(mst_pk[i].ea, mst_ea, 16) || mst_pk[i].p2 != bs.pass2)) i++;
        if (i == mst_pn && i < 24) { mst_pn++; mst_pk[i].a = a; mst_pk[i].b = b; memcpy(mst_pk[i].ea, mst_ea, 16); memcpy(mst_pk[i].eb, bmu->env, 16); mst_pk[i].p2 = bs.pass2; mst_pk[i].n = 0; } if (i < 24) mst_pk[i].n++;
        return;
    }
    mst_close(); mst_u.mn = (int)pal_n; for (uint32_t i = 0; i < pal_n; i++) mst_u.mh[i] = mst_h(1, bmu->m[i], 64); mst_u.geo = geo; mst_u.dk = dk; mst_u.un = c->id2; mst_u.d = c->d; memcpy(mst_ea, bmu->env, 16);
}
static void mst_batch(const GCmd *c) {
    mst_pair(c, bmesh);
    if (!bmesh) { mst_c[1]++; mst_have = 0; mst_rn = 0; return; }
    int first; uint64_t by = (uint64_t)c->id2 * 32 + (uint64_t)c->icnt * 2; mst_c[0]++; mst_by[0] += by;
    if (mst_seen(0, mst_sig, &first)) { mst_c[2]++; mst_by[1] += by; } if (first) { mst_c[3]++; mst_by[2] += by; }
    mst_sig = 14695981039346656037ull;
    MstKey k; memset(&k, 0, sizeof k); k.d = c->d; k.pass2 = bs.pass2; k.plit = bplit; memcpy(k.a, bmu->a, 16); memcpy(k.env, bmu->env, 16); k.lt = mst_h(1, bmu->lt, sizeof bmu->lt);
    if (mst_have) {
        MstKey *p = &mst_prev; int sd = !memcmp(&p->d, &k.d, sizeof k.d) && p->pass2 == k.pass2, env = memcmp(p->env, k.env, 16) != 0, lt = p->lt != k.lt, a = memcmp(p->a, k.a, 16) != 0, pl = p->plit != k.plit;
        mst_c[4]++;
        if (sd) { mst_c[5]++; if (env) mst_c[6]++; if (lt) mst_c[7]++; if (a) mst_c[8]++; if (pl) mst_c[9]++; if (!env && !lt && !a && !pl) mst_c[10]++; }
        else { if (p->d.tex != k.d.tex || p->d.tex_rt != k.d.tex_rt) mst_c[11]++; else if (memcmp(p->d.texorg, k.d.texorg, sizeof k.d.texorg) || p->d.wrap_s != k.d.wrap_s || p->d.wrap_t != k.d.wrap_t || memcmp(p->d.texsize, k.d.texsize, sizeof k.d.texsize)) mst_c[12]++;
               else if (p->d.key != k.d.key) mst_c[13]++; else mst_c[14]++;
               if (env) mst_c[15]++; }
    }
    if (c->d.blend) { mst_rn = 0; mst_c[17]++; }              /* a barrier: what is before it must be drawn first */
    else { uint64_t h = mst_h(k.plit + 2 * k.pass2, &k.d, sizeof k.d); int i = 0; mst_c[18]++; while (i < mst_rn && mst_run[i].k != h) i++; if (i == mst_rn) { mst_c[16]++; if (mst_rn < 512) mst_run[mst_rn++].k = h; } }
    mst_prev = k; mst_have = 1;
}
static void mst_stats(void) {
    if (mst_on <= 0) return; unsigned long *c = mst_c;
    fprintf(stderr, "  [meshstat] mesh batches %lu (%.1f MB), others %lu; same meshes and matrix places as a batch of the last second %lu (%.1f MB), different ones in this window %lu (%.1f MB); meshes %lu, different ones %lu (%.1f MB)\n", c[0], mst_by[0] / 1048576.0, c[1], c[2], mst_by[1] / 1048576.0, c[3], mst_by[2] / 1048576.0, mst_nr, c[20], mst_by[3] / 1048576.0);
    fprintf(stderr, "  [meshstat] mesh batch after mesh batch %lu: same state %lu (env differs %lu, lights %lu, offset %lu, kind %lu, none: full %lu); else texture %lu, its area %lu, shader %lu, other %lu (env too %lu)\n", c[4], c[5], c[6], c[7], c[8], c[9], c[10], c[11], c[12], c[13], c[14], c[15]);
    fprintf(stderr, "  [meshstat] opaque mesh batches %lu in %lu states between barriers, blended %lu\n", c[18], c[16], c[17]);
    fprintf(stderr, "  [meshstat] a mesh record's time: state and screen test %.3f s, constants and matrix search %.3f, draw state %.3f, matrices and reference %.3f, bounds %.3f; of all that flushes %.3f\n", mst_ns[0] / 1e9, mst_ns[1] / 1e9, mst_ns[2] / 1e9, mst_ns[3] / 1e9, mst_ns[4] / 1e9, mst_fl / 1e9);
    fprintf(stderr, "  [meshpair] mesh batches %lu: %lu pairs (the same geometry twice), so %lu surfaces; joined with equal neighbours: %lu draws; at most 16 / 32 / 64 matrices each: %lu / %lu / %lu; second passes: %lu mesh records of %lu, %lu vertices of %lu\n", mst_uc[0], mst_uc[1], mst_uc[2], mst_uc[3], mst_uc[4], mst_uc[5], mst_uc[6], mst_sr, mst_nr, mst_sv, mst_tv); mst_sr = mst_sv = mst_tv = 0;
    for (int i = 0; i < mst_pn; i++) if (mst_pk[i].n > 20) { fprintf(stderr, "  [meshpair] x%lu:", mst_pk[i].n); for (int k = 0; k < 2; k++) { const GDraw *d = k ? &mst_pk[i].b : &mst_pk[i].a; const float *e = k ? mst_pk[i].eb : mst_pk[i].ea;
        fprintf(stderr, " %s key %x rt%d blend %d eq %d src %d dst %d fix %.2f aref %.0f mask %x z %d/%d write %d linear %d env %.0f/%.0f%s", k ? "| then" : "first", d->key, d->rt, d->blend, d->beq, d->bsrc, d->bdst, d->fix, d->aref, d->cmask, d->ztest, d->zfunc, d->zwrite, d->linear, e[0], e[2], k && mst_pk[i].p2 ? " two-pass" : ""); } fprintf(stderr, "\n"); }
    mst_nr = 0; mst_pn = 0; memset(mst_uc, 0, sizeof mst_uc);
    memset(mst_c, 0, sizeof mst_c); memset(mst_by, 0, sizeof mst_by); memset(mst_ns, 0, sizeof mst_ns); mst_fl = 0; mst_win++;
}
#define MST(k) do { if (mt) { uint64_t z_ = k_now_ns(); mst_ns[k] += z_ - mt; mt = z_; } } while (0)
/* CON_TXVERCHECK=1: points inside the batch's triangles must not lie on blocks of a moved texture that were taken for left over */
static void texel_uv(const GVtx *o, float *u, float *v);
static void txm_sampled(const TexE *e, const BState *s) {
    const int *eg = txu_ck && txu_ck[e - tce].hit ? txu_ck[e - tce].g : e->g;
    if (bspr || !txv_chk || eg == e->g && !e->moved || s->wms >= 2 || s->wmt >= 2 || bmesh && !bref || bs.d.prim != GP_TRI) return;
    const TexSrc *t = &s->src; static uint32_t tick; if (tick++ & 3) return;
    static const float bc[4][3] = {{.34f, .33f, .33f}, {.9f, .05f, .05f}, {.05f, .9f, .05f}, {.05f, .05f, .9f}};
    const GVtx *vb = bmesh ? NULL : gq_valloc(0, 1); const uint16_t *ib = bmesh ? NULL : gq_ialloc(0, 1); const MeshRef *mr = (const MeshRef *)((const GVtx *)bmu + MESH_UV);
    if (!bmesh && (!vb || !ib)) return;
    for (uint32_t m = 0, nm = bmesh ? (uint32_t)bn - MESH_UV : 1; m < nm; m++) {
        const MeshE *me = bmesh ? mr[m].e : NULL; uint32_t ni = me ? me->ni : bi; if (me && me->env[s == &bs2]) continue;
        for (uint32_t i = 0; i + 2 < ni; i += 3) {
            float U[3], V[3]; for (int k = 0; k < 3; k++) if (me) { const MVtx *v = &me->v[me->ix[i + k]]; U[k] = v->uv[0] / 16.f; V[k] = v->uv[1] / 16.f; } else texel_uv(&vb[ib[i + k]], &U[k], &V[k]);
            for (int q = 0; q < 4; q++) { int x = (int)floorf(U[0] * bc[q][0] + U[1] * bc[q][1] + U[2] * bc[q][2]), y = (int)floorf(V[0] * bc[q][0] + V[1] * bc[q][1] + V[2] * bc[q][2]);
                if (s->wms == 0) x &= s->tw - 1; else x = x < 0 ? 0 : x >= s->tw ? s->tw - 1 : x; if (s->wmt == 0) y &= s->th - 1; else y = y < 0 ? 0 : y >= s->th ? s->th - 1 : y;
                if (x < eg[0] || y < eg[1] || x > eg[2] || y > eg[3]) { txm_smp[2]++; continue; }
                uint32_t b = lu_blk_of(t->tpsm, (uint32_t)t->tbp, (uint32_t)t->tbw, (uint32_t)x, (uint32_t)y);
                const UpInf *w = up_find(tag_of(b)); uint32_t c = w ? up_cov[w - up_inf[0] >> 2][w - up_inf[0] & 3] : 0; int f = t->tpsm, bx = x & (f == T4 ? 31 : f == CT32 ? 7 : 15), by = y & (f == T8 || f == T4 ? 15 : 7); uint32_t cy = (uint32_t)by / (f == T8 || f == T4 ? 4 : 2);
                if (w && w->dbp == (uint32_t)t->tbp && !up_mine(w, w->dbp)) { if (txm_smp[4]++ < 10) fprintf(stderr, "[txmove] SAMPLED an older use: %x/%d psm %x at %d,%d block %x, upload %u, this use from %u, now %u, mesh %d\n", t->tbp, t->tbw, f, x, y, b, w->seq, up_u[w->dbp & 16383].gs, up_seq, bmesh); }
                else if (c && w->dbp == (uint32_t)t->tbp && (cy < (c >> 8 & 255) || cy > c >> 24)) { static uint32_t sn[6]; static int sk; int seen = 0; for (int z = 0; z < 6; z++) seen |= sn[z] == b; if (!(txm_smp[3]++ < 1 || !(txm_smp[3] % 97) && !seen && sk < 6)) continue; sn[sk++] = b;
                    fprintf(stderr, "[txmove] SAMPLED past an upload's end: %x/%d psm %x at %d,%d block %x (in the block %d,%d, written %d,%d-%d,%d) mesh %d, area %d,%d-%d,%d, now %u\n", t->tbp, t->tbw, f, x, y, b, bx, by, c & 255, c >> 8 & 255, c >> 16 & 255, c >> 24, bmesh, e->g[0], e->g[1], e->g[2], e->g[3], up_seq);
                    for (uint32_t z = 0, pr = 0; z < 4096 && z < up_ln && pr < 14; z++) { uint32_t i = (up_ln - 1 - z) & 4095, hit = 0; int ff = (int)up_log[i].psm & 63, bw, bh; if (!trx_blk(ff, &bw, &bh)) continue;
                        for (uint32_t yy = up_log[i].y & -bh; yy < up_log[i].y + up_log[i].h; yy += bh) for (uint32_t xx = up_log[i].x & -bw; xx < up_log[i].x + up_log[i].w; xx += bw) hit |= lu_blk_of(ff, up_log[i].dbp, up_log[i].dbw, xx & 2047, yy & 2047) == b;
                        if (hit || up_log[i].dbp == (uint32_t)t->tbp && z < 200) { pr++; fprintf(stderr, "[txmove]    %s upload %u: %x/%u psm %x at %u,%u size %ux%u tag %x\n", hit ? "here" : "same address", up_log[i].seq, up_log[i].dbp, up_log[i].dbw, up_log[i].psm, up_log[i].x, up_log[i].y, up_log[i].w, up_log[i].h, up_log[i].tag); } } }
                else if (w ? w->dbp == (uint32_t)t->tbp : !blk_gpu[b]) txm_smp[0]++; else { if (txm_smp[1]++ < 12) { const UpInf *u = up_find(tag_of(b)); fprintf(stderr, "[txmove] SAMPLED left over: %x/%d psm %x size %dx%d at %d,%d block %x from upload to %x (%u uploads ago), area %d,%d-%d,%d mesh %d\n", t->tbp, t->tbw, t->tpsm, s->tw, s->th, x, y, b, u ? u->dbp : 0, u ? up_seq - u->seq : 0, e->g[0], e->g[1], e->g[2], e->g[3], bmesh); } } }
        }
    }
}
static void gpu_flush_at_(int site) { WS(27);
    if (!bn) return;
    if (dl_on) dl_draw(rtv[bs.d.rt].fbp, D.sy1);
    if (spl_on < 0) { spl_on = getenv("CON_SPLITLOG") != NULL; fprintf(stderr, "[split] log %s\n", spl_on ? "on" : "off"); }
    if (spl_on > 0) { static unsigned long long nf; nf++;
        extern unsigned long long hw_frames; static int sq = -1, sqn; if (sq < 0) sq = getenv("CON_SPLITSEQ") ? atoi(getenv("CON_SPLITSEQ")) : 0;   /* CON_SPLITSEQ=<vblank>: the next 2600 draws */
        if (sq && hw_frames >= (unsigned)sq && sqn++ < 2600)
            fprintf(stderr, "[seq] site %d v%d rt %d key %x tex %s %x/%d psm %x clut %x blend %d %d%d%d aref %.0f z %d/%d tri %d box %d,%d-%d,%d mesh %d/%u\n", site, bn, bs.d.rt, bs.d.key,
                    bs.tcache ? "c" : bs.d.tex_rt ? "rt" : "-", bs.src.tbp, bs.src.tbw, bs.src.tpsm, bs.src.csa, bs.d.blend, bs.d.beq, bs.d.bsrc, bs.d.bdst, bs.d.aref, bs.d.ztest, bs.d.zwrite, bs.d.prim, bx0, by0, bx1, by1, bmesh, (unsigned)pal_n);
        sp_tick(); int h = (site * 2654435761u) >> 20 & 4095; while (fs_site_id[h] && fs_site_id[h] != site) h = (h + 1) & 4095; fs_site_id[h] = site; fs_site_n[h]++; }
    if (btwo && bt_open) {                                    /* the last mesh got no second pass: a draw of its own after the others */
        static MeshU mu; MeshRef f = *bt_f; mu = *bmu; float b[4] = {bu0, bu1, bv0, bv1}; int x[6] = {bx0, by0, bx1, by1, bfull_u, bfull_v}; uint32_t pn = pal_n;
        bn--; bmv -= f.e->nv; bmi -= f.e->ni; bt_open = 0; two_t++;
        gpu_flush_at_(site);
        bmu = (MeshU *)batch_room(MESH_UV + 1); *bmu = mu; f.base = 0; *(MeshRef *)((GVtx *)bmu + MESH_UV) = f;
        bn = MESH_UV + 1; bmv = f.e->nv; bmi = f.e->ni; pal_n = pn;
        bu0 = b[0]; bu1 = b[1]; bv0 = b[2]; bv1 = b[3]; bx0 = x[0]; by0 = x[1]; bx1 = x[2]; by1 = x[3]; bfull_u = x[4]; bfull_v = x[5];
    }
    GCmd c = {C_DRAW};
    c.d = bs.d;
    if (btwo) {                                               /* both looked up before either is described: the second lookup may grow the first's entry */
        int r[2][4], id[2];
        tex_rect_axis(bfull_u, bu0, bu1, bs.tw, 0, 0, 0, &r[0][0], &r[0][1]); tex_rect_axis(bfull_v, bv0, bv1, bs.th, 0, 0, 0, &r[0][2], &r[0][3]);
        tex_rect_axis(b2full_u, b2u0, b2u1, bs2.tw, 0, 0, 0, &r[1][0], &r[1][1]); tex_rect_axis(b2full_v, b2v0, b2v1, bs2.th, 0, 0, 0, &r[1][2], &r[1][3]);
        for (int k = 0; k < 3; k++) {                         /* again if the second lookup dropped the first's entry */
            const BState *s = k & 1 ? &bs2 : &bs; const int *q = r[k & 1];
            if (k == 2 && tce[id[0]].used && tce[id[0]].k1 == bs.k1 && tce[id[0]].k2 == bs.k2) break;
            txv_w = s->tw; txv_h = s->th; id[k & 1] = tc_get(s->k1, s->k2, &s->src, q[0], q[2], q[1], q[3]);
        }
        const TexE *e = &tce[id[0]], *g = &tce[id[1]]; if (txv_chk) txm_sampled(e, &bs), txm_sampled(g, &bs2);
        c.d.tex = id[0]; c.d.texorg[0] = (float)e->x0; c.d.texorg[1] = (float)e->y0;
        c.d.wrap_s = bs.wms == 0 && e->x0 == 0 && e->x1 == bs.tw - 1; c.d.wrap_t = bs.wmt == 0 && e->y0 == 0 && e->y1 == bs.th - 1;
        c.t2.tex = id[1]; c.t2.texorg[0] = (float)g->x0; c.t2.texorg[1] = (float)g->y0; c.t2.linear = bs2.d.linear;
        c.t2.wrap_s = bs2.wms == 0 && g->x0 == 0 && g->x1 == bs2.tw - 1; c.t2.wrap_t = bs2.wmt == 0 && g->y0 == 0 && g->y1 == bs2.th - 1;
        memcpy(c.t2.texscale, bs2.d.texscale, 8); c.t2.aref = bs2.d.aref; memcpy(c.t2.env, bt_env, 16);
        c.d.key |= K_TWO; two_b++;
    } else if (bs.tcache) {
        int x0, x1, y0, y1;
        int mu = bs.wms == 2 ? 1 : bs.wms == 3 ? 2 : 0, mv = bs.wmt == 2 ? 1 : bs.wmt == 3 ? 2 : 0;
        tex_rect_axis(bfull_u, bu0, bu1, bs.tw, mu, bs.minu, bs.maxu, &x0, &x1);
        tex_rect_axis(bfull_v, bv0, bv1, bs.th, mv, bs.minv, bs.maxv, &y0, &y1);
#ifndef __vita__
        /* A few digits can request only a narrow slice of the font. Keep
           both fields available for reconstruction, even on the first draw. */
        if ((bs.d.key & K_UV_BOUNDS) && bs.tw == 256 && bs.th == 256 && bn >= 12) {
            const GVtx *v = &gq_vring[gq_vpos() % GQ_VERTS];
            const uint16_t *ix = bi ? &gq_iring[gq_ipos() % GQ_IDX] : NULL;
            int stride = glyph_stride(v, ix, bi ? bi : bn, bs.th);
            if (stride > 70) {
                x0 = y0 = 0;
                x1 = 255;
                if (y1 < 2 * stride - 1) y1 = 2 * stride - 1;
            }
        }
#endif
        txv_w = bs.tw; txv_h = bs.th;
        int id = tc_get(bs.k1, bs.k2, &bs.src, x0, y0, x1, y1);
        TexE *e = &tce[id]; if (txv_chk) txm_sampled(e, &bs);
        c.d.tex = id;
        c.d.texorg[0] = (float)e->x0; c.d.texorg[1] = (float)e->y0;
        c.d.wrap_s = bs.wms == 0 && e->x0 == 0 && e->x1 == bs.tw - 1;
        c.d.wrap_t = bs.wmt == 0 && e->y0 == 0 && e->y1 == bs.th - 1;
    }
    if (bspr) { c.d.key |= K_SPR; sir_b++; }
    if (bmesh) { c.d.key |= bplit ? K_MESH | K_PLIT : K_MESH; c.id = (int)pal_n; if (bref) { c.id2 = (int)bmv; gmw_r++; if (bst) c.px = (uint32_t *)(void *)bst->v; } gmw_b++; gmw_p += pal_n; }
    c.vofs = gq_vpos(); c.vcnt = bn; c.iofs = gq_ipos(); c.icnt = bmesh && bref ? bmi : bi;
    if (mst_on > 0) mst_batch(&c);
    gq_push(&c);
    if (bs.pass2) { c.d.key |= K_AINV; c.d.cmask = (uint8_t)bs.p2cmask; c.d.zwrite = (uint8_t)bs.p2zwrite; gq_push(&c); }
    gq_vcommit(bn); gq_icommit(bi);
    bn = 0; bi = 0; bmv = bmi = 0; btwo = bt_open = 0; bst = NULL;
    n_flushes++;
    RT *r = &rtv[bs.d.rt];
    int x0 = bx0 > bs.d.sc[0] ? bx0 : bs.d.sc[0], y0 = by0 > bs.d.sc[1] ? by0 : bs.d.sc[1];
    int x1 = bx1 < bs.d.sc[2] ? bx1 : bs.d.sc[2], y1 = by1 < bs.d.sc[3] ? by1 : bs.d.sc[3];
    if (x1 > r->uw - 1) x1 = r->uw - 1; if (y1 > r->uh - 1) y1 = r->uh - 1;
    if (x0 < 0) x0 = 0; if (y0 < 0) y0 = 0;
    if (x0 <= x1 && y0 <= y1 && !(r->mx1 >= r->mx0 && x0 >= r->mx0 && y0 >= r->my0 && x1 <= r->mx1 && y1 <= r->my1)) {
        if (r->mx1 >= r->mx0) {                               /* grow the marked rect to the union */
            if (r->mx0 < x0) x0 = r->mx0; if (r->my0 < y0) y0 = r->my0;
            if (r->mx1 > x1) x1 = r->mx1; if (r->my1 > y1) y1 = r->my1;
        }
        vepoch++; st_gen++;
        blk_walk(r->psm, r->fbp, r->fbw, x0, y0, x1, y1, blk_set_gpu);
        r->mx0 = x0; r->my0 = y0; r->mx1 = x1; r->my1 = y1;
        r->dirty = 1; r->holes = 0;
    }
    bounds_reset();
}

/* blend (A - B) * C + D -> GL factors; returns 0 if the result is the source colour (no blending needed) */
static int map_blend(GDraw *d, int *aout_fix) {
    int A = D.ba, B = D.bb, C = D.bc, Dd = D.bd;
    if (A == 3) A = 2; if (B == 3) B = 2; if (Dd == 3) Dd = 2;
    int ms = (A == 0) - (B == 0), ds = Dd == 0, md = (A == 1) - (B == 1), dd = Dd == 1;
    int lit = -1, cf = GB_SA;                             /* lit: C is the literal 0 or 1; else factor cf */
    *aout_fix = 0;
    if (C == 2) { if (D.bfix >= 128) lit = 1; else if (D.bfix == 0) lit = 0; else { *aout_fix = 1; cf = GB_SA; } }
    else if (C == 1) cf = GB_DA;
    int f[2], neg[2], m[2] = {ms, md}, dv[2] = {ds, dd};
    for (int k = 0; k < 2; k++) {
        neg[k] = 0;
        if (lit >= 0) {
            int v = m[k] * lit + dv[k];
            if (v < 0) { neg[k] = 1; v = -v; }
            if (v > 1) ONCE("[gpu] blend coefficient 2 approximated as 1 (%d%d%d%d)\n", D.ba, D.bb, D.bc, D.bd);
            f[k] = v ? GB_ONE : GB_ZERO;
        } else if (m[k] == 0) f[k] = dv[k] ? GB_ONE : GB_ZERO;
        else if (m[k] == 1) { f[k] = dv[k] ? GB_ONE : cf; if (dv[k]) ONCE("[gpu] blend 1+C approximated as 1 (%d%d%d%d)\n", D.ba, D.bb, D.bc, D.bd); }
        else if (dv[k]) f[k] = cf + 1;                           /* 1 - C */
        else { f[k] = cf; neg[k] = 1; }
    }
    d->bsrc = (uint8_t)f[0]; d->bdst = (uint8_t)f[1];
    d->beq = neg[0] ? GE_RSUB : neg[1] ? GE_SUB : GE_ADD;
    if (neg[0] && neg[1]) ONCE("[gpu] blend with both terms negative\n");
    if (d->beq == GE_ADD && f[0] == GB_ONE && f[1] == GB_ZERO) return 0;
    return 1;
}

static void gpu_state(int type, BState *s, int ext_w, int ext_h) { WS(28);
    memset(s, 0, sizeof *s);
    GDraw *d = &s->d;
    d->prim = type == 0 ? GP_POINT : type <= 2 ? GP_LINE : GP_TRI;
    if (ext_w > D.sx1 + 1) ext_w = D.sx1 + 1; if (ext_h > D.sy1 + 1) ext_h = D.sy1 + 1;
    int rt = rt_get(D.fbp, D.fbw, D.fpsm, ext_w, ext_h);
    RT *r = &rtv[rt];
    d->rt = rt;
    d->sc[0] = D.sx0; d->sc[1] = D.sy0; d->sc[2] = D.sx1 < r->aw - 1 ? D.sx1 : r->aw - 1; d->sc[3] = D.sy1 < r->ah - 1 ? D.sy1 : r->ah - 1;
    uint32_t key = 0;
    if (D.tme) {
        key |= K_TME | K_TFX(D.tfx) | (D.tcc ? K_TCC : 0);
        d->linear = D.linear;
        d->texscale[0] = D.fst ? 1.0f : (float)D.tw; d->texscale[1] = D.fst ? 1.0f : (float)D.th;
        int tcls = (D.tpsm == CT16 || D.tpsm == CT16S) ? 16 : (D.tpsm == CT32 || D.tpsm == CT24) ? 32 : 0;
        int found = -1;
        if (sh.on && sh.part && D.tbp == sh.bp && D.tbw == sh.bw && D.tpsm == sh.psm) { sh_line = 3; sh_writeback(); sh_line = 0; }
        if (sh.on && D.tbp == sh.bp && D.tbw == sh.bw && D.tpsm == sh.psm && D.th <= SH_H) {   /* the shadow */
            d->tex_rt = 1;
            if (sh.view) { d->tex = GS_ID; d->texorg[0] = (float)-sh.vox; d->texorg[1] = (float)-sh.voy; }
            else { d->tex = SH_ID; d->texorg[0] = d->texorg[1] = 0; }
            key |= K_RTA(sh.cls == 32 ? 1 : 2);
            if (sh.cls == 16 && (texa & 0x8000)) key |= K_TEXA0;
            d->ta0 = (float)F(texa, 0, 8); d->ta1 = (float)F(texa, 32, 8);
            goto tex_done;
        }
        for (int i = 0; i < NRT; i++) {
            if (!rtv[i].used) continue;
            uint32_t a0, a1; rt_blocks(&rtv[i], &a0, &a1);
            if (D.tbp >= a0 && D.tbp <= a1) { found = i; break; }
        }
        RT *tr = found >= 0 ? &rtv[found] : NULL;
        if (tr && tcls == tr->cls && D.tbw == tr->fbw && (D.tbp - tr->fbp) % 32 == 0) {
            { uint32_t a0, a1; rt_blocks(tr, &a0, &a1); sh_touch(a0, a1); }
            rt_up_pending(found);
            uint32_t pg = (D.tbp - tr->fbp) / 32;
            int ox = (int)(pg % tr->fbw) * 64, oy = (int)(pg / tr->fbw) * (tr->cls == 16 ? 64 : 32);
            d->tex_rt = 1; d->tex = found;
            d->texorg[0] = (float)-ox; d->texorg[1] = (float)-oy;
            key |= K_RTA(tr->cls == 32 ? 1 : 2);
            if (tr->cls == 16 && (texa & 0x8000)) key |= K_TEXA0;
            if (D.tpsm == CT24) key = (key & ~K_RTA(3)) | K_RTA(2);   /* 24-bit: alpha from TEXA */
            d->ta0 = (float)F(texa, 0, 8); d->ta1 = (float)(D.tpsm == CT24 ? F(texa, 0, 8) : F(texa, 32, 8));
            if (D.wms >= 2 || D.wmt >= 2) ONCE("[gpu] region clamp/repeat on a render-target texture ignored\n");
        } else {
            if (tr && tr->dirty && gpu_log > 1) { GLOG("[gpu] texture %x psm %x reads RT %d (fbp %x psm %x) in another layout\n", D.tbp, D.tpsm, found, tr->fbp, tr->psm); }
            s->tcache = 1;
            int pal = D.tpsm == T8 || D.tpsm == T8H || D.tpsm == T4 || D.tpsm == T4HL || D.tpsm == T4HH;
            s->src.tbp = (int)D.tbp; s->src.tbw = (int)D.tbw; s->src.tpsm = D.tpsm; s->src.cpsm = pal ? D.cpsm : 0; s->src.csa = pal ? D.csa : 0;
            s->k1 = (uint64_t)D.tbp | (uint64_t)D.tbw << 14 | (uint64_t)D.tpsm << 20 | (uint64_t)s->src.cpsm << 26 | (uint64_t)s->src.csa << 30;
            int uses_texa = D.tpsm == CT24 || D.tpsm == CT16 || D.tpsm == CT16S || (pal && D.cpsm >= 2);
            s->k2 = (pal ? clut_hash : 0) ^ (uses_texa ? (texa & 0xff000080ffull) * 0x100000001b3ull : 0);
            s->tw = D.tw; s->th = D.th; s->wms = D.wms; s->wmt = D.wmt;
            s->minu = D.minu; s->maxu = D.maxu; s->minv = D.minv; s->maxv = D.maxv;
            if (D.wms == 2) { key |= K_WMS(1); d->region[0] = (float)D.minu; d->region[1] = (float)D.maxu; }
            if (D.wms == 3) { key |= K_WMS(2); d->region[0] = (float)D.minu; d->region[1] = (float)D.maxu; }
            if (D.wmt == 2) { key |= K_WMT(1); d->region[2] = (float)D.minv; d->region[3] = (float)D.maxv; }
            if (D.wmt == 3) { key |= K_WMT(2); d->region[2] = (float)D.minv; d->region[3] = (float)D.maxv; }
        }
    tex_done:
        if (D.mxl > 0 && D.mmin >= 2) ONCE("[gpu] mipmapping not done on the GPU yet (level 0 only)\n");
    }
    if (D.fge && !DBGENV("CON_NOFOG")) {   /* CON_NOFOG: debug */ key |= K_FGE; d->fogcol[0] = (float)F(fogcol, 0, 8); d->fogcol[1] = (float)F(fogcol, 8, 8); d->fogcol[2] = (float)F(fogcol, 16, 8); }
    /* colour mask */
    int cmask = 15;
    if (r->cls == 16) {
        if ((D.fbmsk & 0xf8) == 0xf8) cmask &= ~1; if ((D.fbmsk & 0xf800) == 0xf800) cmask &= ~2;
        if ((D.fbmsk & 0xf80000) == 0xf80000) cmask &= ~4; if (D.fbmsk & 0x80000000u) cmask &= ~8;
    } else {
        for (int k = 0; k < 4; k++) if (((D.fbmsk >> (8 * k)) & 255) == 255) cmask &= ~(1 << k);
        if (D.fpsm == CT24) cmask &= ~8;
    }
    if (D.fbmsk && cmask == 15) ONCE("[gpu] partial FBMSK %x not emulated\n", D.fbmsk);
    /* depth */
    if (D.zte) { d->ztest = 1; d->zfunc = (uint8_t)D.ztst; d->zwrite = !D.zmsk; }
    /* blending and written alpha */
    int aout_fix = 0, uses_as = 0;
    if (D.abe) {
        d->blend = (uint8_t)map_blend(d, &aout_fix);
        uses_as = d->blend && (d->bsrc == GB_SA || d->bsrc == GB_1MSA || d->bdst == GB_SA || d->bdst == GB_1MSA) && !aout_fix;
        if (pabe & 1) ONCE("[gpu] PABE not emulated\n");
    }
    if (!(colclamp & 1)) ONCE("[gpu] COLCLAMP off (wrap) not emulated\n");
    if (D.date) ONCE("[gpu] destination alpha test not emulated\n");
    int aout = 0;
    if (aout_fix) { aout = 1; d->fix = D.bfix / 128.0f; cmask &= ~8; }
    else if (uses_as) aout = 0;
    else if (D.c->fba & 1) aout = 2;
    else if (r->cls == 16) aout = 3;
    key |= K_AOUT(aout);
    /* alpha test */
    int atst = (!D.ate || D.atst == 1) ? 1 : D.atst;
    int zw = d->zwrite;
    if (atst == 0) {                                        /* NEVER: every pixel takes the AFAIL path */
        atst = 1;
        switch (D.afail) {
        case 0: s->skip = 1; break;
        case 1: zw = 0; break;
        case 2: cmask = 0; break;
        default: cmask &= 7; zw = 0; break;
        }
        d->zwrite = (uint8_t)zw;
    } else if (atst != 1 && D.afail) {
        s->pass2 = 1;
        int c2 = cmask, z2 = zw;
        switch (D.afail) { case 1: z2 = 0; break; case 2: c2 = 0; break; default: c2 &= 7; z2 = 0; break; }
        s->p2cmask = c2; s->p2zwrite = z2;
    }
    key |= K_ATST(atst);
    d->aref = (float)D.aref;
    d->cmask = (uint8_t)cmask;
#ifndef __vita__
    /* UI sheets include two fields stacked vertically. The quarter-texel bias
       on their edges leaks into the next field when the PC smooths them. */
    if (type == 6 && D.tme && D.fst && !D.linear && !D.fge && !d->tex_rt &&
        D.wms < 2 && D.wmt < 2 && !want_spr)
        key |= K_UV_BOUNDS;
#endif
    d->key = key;
}

#ifndef __vita__
/* Corners are TL, TR, BL, BR. After computing cache bounds, pass the
   diagonal corner through the existing vertex format without enlarging it. */
static inline void sprite_bounds(GVtx *v) {
    for (int i = 0; i < 4; i++) {
        v[i].q = v[3-i].s;
        v[i].f = v[3-i].t;
    }
}
#endif

static inline float zmax_of(int zpsm) { return zpsm == Z32 ? 4294967295.0f : zpsm == Z24 ? 16777215.0f : 65535.0f; }

static void cvt(GVtx *o, const Vtx *v, const Vtx *col, float zinv, uint32_t zmax) {
    o->x = v->x * (1.0f / 16) + 0.5f; o->y = v->y * (1.0f / 16) + 0.5f;
    uint32_t z = v->z > zmax ? zmax : v->z;
    o->z = (float)z * zinv;
    memcpy(o->c, &col->rgba, 4);
    o->f = v->f;
    if (D.fst) { o->s = v->u; o->t = v->v; o->q = 1; }
    else { o->s = v->s; o->t = v->t; o->q = v->q != 0 ? v->q : 1e-6f; }
}

static void texel_uv(const GVtx *o, float *u, float *v) {
    if (D.fst) { *u = o->s; *v = o->t; }
    else { float r = 1.0f / o->q; *u = o->s * r * D.tw; *v = o->t * r * D.th; }
}

/* vq[] converted for the GPU: a strip or fan triangle reuses two of its three vertices (valid while st_gen holds) */
static GVtx vq_g[3]; static float vq_u[3], vq_v[3];
static void vq_shift(int to, int from) { vq_g[to] = vq_g[from]; vq_u[to] = vq_u[from]; vq_v[to] = vq_v[from]; vq_gen[to] = vq_gen[from]; }

/* texel-space bounds of one primitive's vertices (U, V: their texel coordinates); shifts repeat-mode coordinates into the first period */
static void prim_bounds_uv(GVtx *o, int n, const float *U, const float *V) {
    for (int axis = 0; axis < 2; axis++) {
        const float *X = axis ? V : U; float size = (float)(axis ? D.th : D.tw);
        int mode = axis ? D.wmt : D.wms;
        float mn = X[0], mx = X[0];
        for (int i = 1; i < n; i++) { if (X[i] < mn) mn = X[i]; if (X[i] > mx) mx = X[i]; }
        int *full = axis ? &bfull_v : &bfull_u;
        if (!(mn > -1e6f && mx < 1e6f)) { *full = 1; continue; }
        if (mode == 0) {
            float k = mn >= 0 && mn < size ? 0 : floorf(mn / size);   /* floorf is a libm call on the Vita */
            if (k != 0) {
                for (int i = 0; i < n; i++) {
                    if (D.fst) { if (axis) o[i].t -= k * size; else o[i].s -= k * size; }
                    else { if (axis) o[i].t -= k * o[i].q; else o[i].s -= k * o[i].q; }
                }
                mn -= k * size; mx -= k * size;
            }
            if (mx > size) *full = 1;
        } else if (mode == 1) { if (mn < 0) mn = 0; if (mx > size - 1) mx = size - 1; }
        if (axis) { if (mn < bv0) bv0 = mn; if (mx > bv1) bv1 = mx; }
        else { if (mn < bu0) bu0 = mn; if (mx > bu1) bu1 = mx; }
    }
}

static void prim_bounds(GVtx *o, int n) {
    float U[4], V[4];
    for (int i = 0; i < n; i++) texel_uv(&o[i], &U[i], &V[i]);
    prim_bounds_uv(o, n, U, V);
}

static uint16_t *idx_room(uint32_t n) {     /* call after batch_room: a flush here keeps the vertices it gave (they open the next batch) */
    uint16_t *p = gq_ialloc(bi, n);
    if (!p) { gpu_flush(); p = gq_ialloc(0, n); }
    return p;
}
/* would prim_bounds_uv move these texel coordinates (repeat mode, outside the first period)? */
static int uv_shifts(int n, const float *U, const float *V) {
    for (int axis = 0; axis < 2; axis++) {
        const float *X = axis ? V : U; float size = (float)(axis ? D.th : D.tw);
        if ((axis ? D.wmt : D.wms) != 0) continue;
        float mn = X[0], mx = X[0];
        for (int i = 1; i < n; i++) { if (X[i] < mn) mn = X[i]; if (X[i] > mx) mx = X[i]; }
        if (mn > -1e6f && mx < 1e6f && !(mn >= 0 && mn < size)) return 1;
    }
    return 0;
}
static GVtx *batch_room(uint32_t n) {
    GVtx *p = bn < 60000 ? gq_valloc(bn, n) : NULL;
    if (!p) { gpu_flush(); p = gq_valloc(0, n); }
    return p;
}

/* the batch state for one primitive (bounds nx..mx, ny..my in 12.4) and the dirty rectangle; 0: skip it */
static uint32_t ps_st, ps_rt; static int ps_kind = -1, ps_same;
static unsigned long long ps_seq;              /* prim_state calls: the strip fast check is armed by one and lapses at the next */
/* The target is about to be drawn to: the blocks transfers wrote there since go to the GPU first, except where solid sprites
   cover them before anything else is drawn. The game keeps its small targets (128x128 shadows) where it streams textures and
   clears them before use, in columns from the left: each upload converted 16K pixels for nothing. CON_NOUPDROP=1: off,
   CON_UPDROP_TOGGLE=1: off in every other 1200 vblanks. */
static void rt_up_drawn(int type, int nx, int ny, int mx, int my) {
    RT *r = &rtv[cs.d.rt]; const GDraw *d = &cs.d; extern unsigned long long hw_frames;
    if (upd_on < 0) { upd_on = getenv("CON_NOUPDROP") == NULL; upd_tg = upd_on && getenv("CON_UPDROP_TOGGLE") != NULL; }
    if (upd_tg) upd_on = (int)((hw_frames / 1200) & 1) == 0;
    if (upd_on && type == 6 && nx <= r->upx * 16 && ny <= 0 && !(mx & 15) && my >= r->uh * 16 && d->sc[0] <= 0 && d->sc[1] <= 0 && d->sc[2] >= r->uw - 1 && d->sc[3] >= r->uh - 1
        && d->cmask == 15 && !D.fbmsk && !d->blend && !cs.pass2 && !cs.skip && (d->key & K_ATST(7)) == K_ATST(1) && (!d->ztest || d->zfunc == GZ_ALWAYS)) {
        if (mx >> 4 > r->upx) r->upx = mx >> 4;
        if (r->upx >= r->uw) { r->need_up = r->upx = 0; upd_n++; }
        return;
    }
    upd_up++; rt_up_pending(d->rt);
}
static inline int prim_state(int type, int nx, int ny, int mx, int my) {
    ps_seq++;
    if (bn && (bmesh != want_mesh || bspr != want_spr)) gpu_flush();
    bmesh = want_mesh; bspr = want_spr;
    {   /* the derived state only changes with the GS registers, the RT table or the primitive class */
        int kind = type == 6 ? 3 : type == 0 ? 0 : type <= 2 ? 1 : 2, ew = (mx + 15) / 16 + 1, eh = (my + 15) / 16 + 1;
        if (ew > D.sx1 + 1) ew = D.sx1 + 1; if (eh > D.sy1 + 1) eh = D.sy1 + 1;   /* as gpu_state clamps it: else offscreen vertices recompute every prim */
        RT *cr = ps_kind >= 0 ? &rtv[cs.d.rt] : NULL;
        if (ps_st != st_gen || ps_rt != rt_gen || ps_kind != kind || !cr || ew > cr->uw || eh > cr->uh) {
            gpu_state(type, &cs, ew, eh); n_states++;
            ps_st = st_gen; ps_rt = rt_gen; ps_kind = kind; ps_same = 0;
        }
        if (cs.skip) return 0;
        if (rtv[cs.d.rt].need_up) rt_up_drawn(type, nx, ny, mx, my);
        if (bn && !ps_same && memcmp(&cs, &bs, sizeof cs)) {
            if (spl_on < 0) spl_on = getenv("CON_SPLITLOG") != NULL;
            if (spl_on) { sp_count(&cs, &bs); sp_tick(); }
            gpu_flush();
        }
        if (!bn) bs = cs;
        ps_same = 1;                                         /* bs == cs until the state is recomputed */
    }
    if (nx >> 4 < bx0) bx0 = nx >> 4; if (ny >> 4 < by0) by0 = ny >> 4;
    if ((mx + 15) >> 4 > bx1) bx1 = (mx + 15) >> 4; if ((my + 15) >> 4 > by1) by1 = (my + 15) >> 4;
    return 1;
}

static void gpu_prim(int type, const Vtx *a, const Vtx *b, const Vtx *c) { WS(29);
    n_prims_gpu++;
    int mx = a->x, my = a->y, nv = type == 6 ? 2 : d_prim_verts(type);
    if (nv > 1) { if (b->x > mx) mx = b->x; if (b->y > my) my = b->y; }
    if (nv > 2) { if (c->x > mx) mx = c->x; if (c->y > my) my = c->y; }
    int nx = a->x, ny = a->y;
    if (nv > 1) { if (b->x < nx) nx = b->x; if (b->y < ny) ny = b->y; }
    if (nv > 2) { if (c->x < nx) nx = c->x; if (c->y < ny) ny = c->y; }
    if (!prim_state(type, nx, ny, mx, my)) return;
    uint32_t zmax = D.zpsm == Z32 ? 0xffffffffu : D.zpsm == Z24 ? 0xffffff : 0xffff;
    float zinv = D.zpsm == Z32 ? 1.0f / 4294967295.0f : D.zpsm == Z24 ? 1.0f / 16777215.0f : 1.0f / 65535.0f;   /* the depth buffer has 24 bits: float is enough */
    if (type == 6) {                                         /* sprite: two triangles */
        float u0, v0, u1, v1;
        tex_at(a, &u0, &v0); tex_at(b, &u1, &v1);
        GVtx q[4];
        const Vtx *cc[4] = {a, b, a, b};
        for (int i = 0; i < 4; i++) cvt(&q[i], cc[i], b, zinv, zmax);
        float xs[2] = {a->x * (1.0f / 16) + 0.5f, b->x * (1.0f / 16) + 0.5f}, ys[2] = {a->y * (1.0f / 16) + 0.5f, b->y * (1.0f / 16) + 0.5f};
        float us[2] = {u0, u1}, vs[2] = {v0, v1};
        float sz = b->z > zmax ? 1.0f : (float)b->z * zinv;
        for (int i = 0; i < 4; i++) {
            int ix = i & 1, iy = i >> 1;
            q[i].x = xs[ix]; q[i].y = ys[iy]; q[i].z = sz; q[i].f = b->f;
            if (D.fst) { q[i].s = us[ix]; q[i].t = vs[iy]; }
            else { q[i].s = us[ix] / D.tw; q[i].t = vs[iy] / D.th; }
            q[i].q = 1;
        }
        if (bs.tcache) {
            /* bounds in texel units: UV mode as is; STQ mode the s,t above are already normalised (q = 1) */
            prim_bounds(q, 4);
        }
#ifndef __vita__
        if (bs.d.key & K_UV_BOUNDS) sprite_bounds(q);
#endif
        GVtx *o = batch_room(6); uint16_t *ix = idx_room(6);
        o[0] = q[0]; o[1] = q[1]; o[2] = q[2]; o[3] = q[1]; o[4] = q[3]; o[5] = q[2];
        for (int i = 0; i < 6; i++) ix[i] = (uint16_t)(bn + i);
        bn += 6; bi += 6;
        return;
    }
    int n = d_prim_verts(type);
    const Vtx *vv[3] = {a, b, c};
    const Vtx *col = vv[n - 1];
    GVtx *o = batch_room((uint32_t)n);                       /* written in place: the ring is the batch */
    if (n == 3) { uint16_t *ix = idx_room(3); ix[0] = (uint16_t)bn; ix[1] = (uint16_t)(bn + 1); ix[2] = (uint16_t)(bn + 2); bi += 3; }
    float U[3], V[3];
    for (int i = 0; i < n; i++) {
        int k = (int)(vv[i] - vq);
        if (vq_gen[k] != st_gen) { cvt(&vq_g[k], vv[i], vv[i], zinv, zmax); texel_uv(&vq_g[k], &vq_u[k], &vq_v[k]); vq_gen[k] = st_gen; }
        o[i] = vq_g[k]; U[i] = vq_u[k]; V[i] = vq_v[k];
        if (!D.iip) memcpy(o[i].c, &col->rgba, 4);
    }
    if (bs.tcache) prim_bounds_uv(o, n, U, V);
    bn += (uint32_t)n;
}

/* CON_STRIPREC=file: record CON_STRIPREC_N strip_run calls (whole, no flush inside) from frame CON_STRIPREC_AT on,
   with a hash of what they emitted, for the replay benchmark (stripbench.c) */
static FILE *sr_f; static int sr_on = -1, sr_left; static unsigned long long sr_at;
static uint32_t sr_h, sr_tris, sr_verts, sr_bn0;
static inline void sr_hash(const void *p, size_t n) { const uint8_t *b = p; for (size_t i = 0; i < n; i++) sr_h = (sr_h ^ b[i]) * 16777619u; }

/* prim_bounds_uv for one triangle in UV mode (D.fst), from its integer texel coordinates (texels * 16, the raw UV
   register; texture sizes are powers of two, so this is exact). o: the triangle's own copies to shift, or NULL when
   no axis needs a shift (REPEAT with the smallest coordinate inside the texture) */
static inline void strip_bounds_uv(GVtx *o, int umn, int umx, int vmn, int vmx) {
    for (int axis = 0; axis < 2; axis++) {
        int mn = axis ? vmn : umn, mx = axis ? vmx : umx, size16 = (axis ? D.th : D.tw) << 4, mode = axis ? D.wmt : D.wms;
        if (mode == 0) {
            if (mn >= size16) {                              /* mn >= 0: floor(mn / size) */
                int k = mn / size16; float ks = (float)(k * (size16 >> 4));
                for (int i = 0; i < 3; i++) { if (axis) o[i].t -= ks; else o[i].s -= ks; }
                mn -= k * size16; mx -= k * size16;
            }
            if (mx > size16) { if (axis) bfull_v = 1; else bfull_u = 1; }
        } else if (mode == 1) { if (mx > size16 - 16) mx = size16 - 16; }
        float fmn = (float)mn * (1.0f / 16), fmx = (float)mx * (1.0f / 16);
        if (axis) { if (fmn < bv0) bv0 = fmn; if (fmx > bv1) bv1 = fmx; }
        else { if (fmn < bu0) bu0 = fmn; if (fmx > bu1) bu1 = fmx; }
    }
}

/* PACKED triangle strips in UV mode (UV, RGBAQ, XYZF2 per loop, XYZF2 last): vertex_kick + gpu_prim fused, each vertex
   converted once straight from the registers. Handles whole loops at the start of q; returns how many (0: not this shape).
   The last three vertices sit in slots; W[i] is the slot of window position i (0 the oldest), so moving the window
   rotates three slot numbers instead of copying every per-vertex array. CON_STRIPCHK compares each vertex with the
   general path's conversion, and each triangle with the old shifting window and float bounds code */
static int drop_on = -1;                     /* CON_NODROP=1: draw them anyway */
static inline int out_code(int x, int y) {   /* sides of the scissor the vertex is beyond (12.4) */
    return (x < D.sx0 << 4) | (x > D.sx1 << 4) << 1 | (y < D.sy0 << 4) << 2 | (y > D.sy1 << 4) << 3;
}
static inline int no_area(int x0, int y0, int x1, int y1, int x2, int y2) { return (int64_t)(x1 - x0) * (y2 - y0) == (int64_t)(x2 - x0) * (y1 - y0); }
static int strip_run(const uint32_t *q, int loops, uint64_t regs, int nreg) { WS(30);
    static uint64_t ok_regs; static int ok_nreg, s_rgba, s_uv, dbg = -1;
    if (dbg < 0) dbg = getenv("CON_RTLOG") || getenv("CON_TEXDUMP") || getenv("CON_FRAMELOG") || getenv("CON_STATELOG") || getenv("CON_GSLOG") || getenv("CON_SOFTGS");
    if (sp_on < 0) {
        sp_on = getenv("CON_STRIPPROF") != NULL;
        if (sp_on) { uint64_t a = prof_clock(), b = a; for (int i = 0; i < 100000; i++) b = prof_clock(); sp_clk = (double)(b - a) / 100000; }
    }
    static unsigned sp_n; sp_act = 0;
    if (sp_on && !(++sp_n & 31)) { sp_act = 1; sp_last = prof_clock(); sp_calls++; }
    if (dbg || (prim & 7) != 4) { sp_act = 0; st_rej_prim++; return 0; }
    if (regs != ok_regs || nreg != ok_nreg) {                /* the register list: once per new list */
        int nr = 0, nu = 0, last = (int)((regs >> (4 * (nreg - 1))) & 15), bad = last != 4;
        s_rgba = s_uv = -1;
        for (int i = 0; i < nreg - 1; i++) { int r = (int)(regs >> (4 * i)) & 15;
            if (r == 1) { s_rgba = i; nr++; } else if (r == 3) { s_uv = i; nu++; } else if (r != 0xf) bad = 1; }
        if (bad || nr > 1 || nu > 1) {
            sr_last_hist[last & 15]++;
            if (last == 0xe) sr_ad[q[4 * (nreg - 1) + 2] & 0xff]++;
            if (last == 5) sr_last5++; else if (last == 0xc) sr_lastc++; else if (last == 0xd) sr_lastd++; else if (last != 4) sr_lastx++;
            if (nr > 1 || nu > 1) sr_multi++;
            { int ex = 0; for (int i = 0; i < nreg - 1; i++) { int r = (int)(regs >> (4 * i)) & 15; if (r != 0xf && r != 1 && r != 3) ex = 1; } if (ex) sr_extra++; }
            ok_nreg = 0; sp_act = 0; st_rej_regs++; return 0;
        }
        ok_regs = regs; ok_nreg = nreg;
    }
    if (d_gen != st_gen) { setup_draw(); d_gen = st_gen; }
    if (!D.fst || !D.iip) { sp_act = 0; if (!D.fst) st_rej_fst++; else st_rej_iip++; return 0; }
    static int chk = -1; if (chk < 0) chk = getenv("CON_STRIPCHK") != NULL;
    static int vfy = -1; if (vfy < 0) vfy = getenv("CON_STRIPVERIFY") != NULL;   /* the new loop against the old code (stripbench.c) */
    Ctx *c = &ctx[(((prmodecont & 1) ? prim : prmode) >> 9) & 1];
    int offx = (int)F(c->xyoffset, 0, 16), offy = (int)F(c->xyoffset, 32, 16);
    uint32_t zmax = D.zpsm == Z32 ? 0xffffffffu : D.zpsm == Z24 ? 0xffffff : 0xffff;
    float zinv = D.zpsm == Z32 ? 1.0f / 4294967295.0f : D.zpsm == Z24 ? 1.0f / 16777215.0f : 1.0f / 65535.0f;
    GVtx G[3]; Vtx VQ[3]; int X[3], Y[3], UI[3], VI[3], fresh[3] = {0, 0, 0}; uint32_t RZ[3], RC[3], RF[3];
    int P[3] = {0, 0, 0}; unsigned long long EP[3] = {~0ull, ~0ull, ~0ull};   /* where each vertex sits in the batch, and in which batch */
    int W[3] = {0, 1, 2};
    const uint32_t *q0 = q; int vn0 = vn;
    for (int k = 0; k < vn; k++) {                           /* the pending strip vertices (from before) */
        if (vq_gen[k] != st_gen) { cvt(&vq_g[k], &vq[k], &vq[k], zinv, zmax); texel_uv(&vq_g[k], &vq_u[k], &vq_v[k]); vq_gen[k] = st_gen; }
        float u16 = vq_u[k] * 16, v16 = vq_v[k] * 16;        /* their texel coordinates as integers (else: the general path) */
        if (!(u16 >= 0 && u16 < 16384 && v16 >= 0 && v16 < 16384) || u16 != (float)(int)u16 || v16 != (float)(int)v16) { sp_act = 0; st_rej_vq++; return 0; }
        G[k] = vq_g[k]; VQ[k] = vq[k]; X[k] = vq[k].x; Y[k] = vq[k].y; UI[k] = (int)u16; VI[k] = (int)v16;
    }
    GVtx PG[3]; int32_t PE[3][4]; int sr_snap = sr_on > 0 || vfy;   /* CON_STRIPREC: the pending vertices as they came in */
    if (sr_snap) for (int k = 0; k < vn; k++) { PG[k] = G[k]; PE[k][0] = X[k]; PE[k][1] = Y[k]; PE[k][2] = UI[k]; PE[k][3] = VI[k]; }
    PROF_START(t);
    SP(0);
    if (sr_on < 0) { const char *f = getenv("CON_STRIPREC"); sr_on = 0;
        if (f && (sr_f = fopen(f, "wb"))) { sr_on = 1; sr_left = getenv("CON_STRIPREC_N") ? atoi(getenv("CON_STRIPREC_N")) : 1000;
            sr_at = getenv("CON_STRIPREC_AT") ? strtoull(getenv("CON_STRIPREC_AT"), 0, 10) : 0; } }
    extern unsigned long long hw_frames;
    int rec = sr_snap && sr_left > 0 && hw_frames >= sr_at && !chk;
    unsigned long long sr_fl0 = n_flushes, sr_p0 = gs_prims;
    if (rec) { sr_h = 2166136261u; sr_tris = sr_verts = 0; sr_bn0 = bn; }
    const int tw16 = D.tw << 4, th16 = D.th << 4, rep_u = D.wms == 0, rep_v = D.wmt == 0;
    /* fast state check (below): armed by the strip's last slow check, kept across calls while nothing else ran
       prim_state (ps_seq) and the flush count, state and target generations hold. CON_NOFSKEEP=1: per call only. */
    static int fs_ok = 0, fs_xl = 0, fs_yl = 0; static unsigned long long fs_fl = 0, fs_seq = 0;
    static int nofk = -1; if (nofk < 0) nofk = getenv("CON_NOFSKEEP") != NULL;
    if (nofk || fs_seq != ps_seq || chk) fs_ok = 0;
    GVtx SG[3]; float SU[3], SV[3];                          /* CON_STRIPCHK: the old shifting window */
    if (chk) for (int k = 0; k < vn; k++) { SG[k] = vq_g[k]; SU[k] = vq_u[k]; SV[k] = vq_v[k]; }
    int n = vn;
    /* the main loop: room for the whole call reserved at once; batch size, counters, bounds and current values in
       locals, written back (SYNC) before anything that can flush and read again (LOAD) after it */
    GVtx *vbase = NULL; uint16_t *ibase = NULL; uint32_t vb0 = 0, ib0 = 0;
    int newp = !chk && !rec && !sp_act && bn + 3u * (uint32_t)loops < 60000 && gq_reserve(bn, bi, 3u * (uint32_t)loops, &vbase, &ibase);
    uint32_t vh = 2166136261u, vtris = 0; unsigned long long vfl0 = n_flushes, vp0 = gs_prims;   /* CON_STRIPVERIFY */
    float vB0[4] = {bu0, bu1, bv0, bv1}; int vI0[6] = {bx0, by0, bx1, by1, bfull_u, bfull_v};   /* CON_STRIPVERIFY */
    if (newp && gph_on > 0 && getenv("CON_GSTOUCH")) {     /* experiment: read the input first, timed apart */
        uint64_t tt = k_now_ns(); volatile uint32_t acc = 0; const uint32_t *e = q + 4 * nreg * loops;
        for (const uint32_t *p = q; p < e; p += 8) acc += *p;
        GPH(6, tt); }
    uint64_t lt0 = gph_t();
    if (newp && gph_on > 0 && getenv("CON_GSPRIVOUT")) {    /* experiment (breaks the picture): output to a private buffer */
        static GVtx pv[3 * 65536]; static uint16_t pi[3 * 65536];
        if (3 * loops < 3 * 65536) { vbase = pv; ibase = pi; } }
    if (newp) {
        uint32_t lbn = bn, lbi = bi; unsigned np = 0; vb0 = bn; ib0 = bi;
        int lx0 = bx0, ly0 = by0, lx1 = bx1, ly1 = by1, tc = bs.tcache;
        int au0 = 1 << 30, au1 = -(1 << 30), av0 = 1 << 30, av1 = -(1 << 30), fu = 0, fv = 0;
        uint32_t uv = cur_uv, col = rgba, fog = cur_fog, EN[3] = {0, 0, 0}, PN[3] = {0, 0, 0};   /* EN: in this batch already */
        const int clu = D.wms == 1, clv = D.wmt == 1, tws = __builtin_ctz((unsigned)tw16), ths = __builtin_ctz((unsigned)th16);
        const int lvfy = vfy;
        /* the fast state check's global part (flush count, state and target generations) only changes in the slow
           path below: kept in a local, re-read there */
        int fsv = fs_ok && fs_fl == n_flushes && ps_st == st_gen && ps_rt == rt_gen, lfx = fs_xl, lfy = fs_yl;
#define SYNC() do { bn = lbn; bi = lbi; bx0 = lx0; by0 = ly0; bx1 = lx1; by1 = ly1; cur_uv = uv; rgba = col; cur_fog = fog; \
            gs_prims += np; n_prims_gpu += np; np = 0; bfull_u |= fu; bfull_v |= fv; fu = fv = 0; \
            if (au0 <= au1) { if (au0 * (1.0f / 16) < bu0) bu0 = au0 * (1.0f / 16); if (au1 * (1.0f / 16) > bu1) bu1 = au1 * (1.0f / 16); } \
            if (av0 <= av1) { if (av0 * (1.0f / 16) < bv0) bv0 = av0 * (1.0f / 16); if (av1 * (1.0f / 16) > bv1) bv1 = av1 * (1.0f / 16); } \
            au0 = av0 = 1 << 30; au1 = av1 = -(1 << 30); } while (0)
#define LOAD() do { lbn = bn; lbi = bi; lx0 = bx0; ly0 = by0; lx1 = bx1; ly1 = by1; tc = bs.tcache; } while (0)
        /* CK: the vertex passed the fast state check under the current arming (reset by any slow check or flush). A
           triangle whose vertices are all in the batch or checked, except the new one, needs only that one checked,
           and its bounds are the batch's bounds grown by each vertex as it is emitted (the others are in already).
           Triangles that may need a texture shift, or fail the check, take the general code. CON_NOPERVTX=1: off. */
        static int nopv = -1; if (nopv < 0) nopv = getenv("CON_NOPERVTX") != NULL;
        int CK[3] = {0, 0, 0}, OC[3] = {0, 0, 0}; unsigned nd = 0;
        if (drop_on < 0) drop_on = getenv("CON_NODROP") == NULL;
        const int drop = drop_on && !lvfy;
        for (int k = 0; k < n; k++) OC[k] = out_code(X[k], Y[k]);
        for (int l = 0; l < loops; l++, q += 4 * nreg) {
            GPLD(q + 64);
            if (s_uv >= 0) { const uint32_t *w = q + 4 * s_uv; uv = (w[0] & 0x3fff) | (w[1] & 0x3fff) << 16; }
            if (s_rgba >= 0) { const uint32_t *w = q + 4 * s_rgba; col = (w[0] & 255) | (w[1] & 255) << 8 | (w[2] & 255) << 16 | (w[3] & 255) << 24; cur_q = st_q; }
            const uint32_t *w = q + 4 * (nreg - 1);
            uint32_t z = (w[2] >> 4) | (w[3] & 0xf) << 28; z &= 0xffffff;
            fog = (w[3] >> 4) & 255;
            int s = W[n];
            GVtx *g = &G[s];
            X[s] = (int)(w[0] & 0xffff) - offx; Y[s] = (int)(w[1] & 0xffff) - offy;
            UI[s] = (int)(uv & 0x3fff); VI[s] = (int)((uv >> 16) & 0x3fff);
            g->x = X[s] * (1.0f / 16) + 0.5f; g->y = Y[s] * (1.0f / 16) + 0.5f;
            g->z = (float)(z > zmax ? zmax : z) * zinv;
            memcpy(g->c, &col, 4);
            g->f = (float)fog;
            g->s = UI[s] * (1.0f / 16); g->t = VI[s] * (1.0f / 16); g->q = 1;
            fresh[s] = 1; RZ[s] = z; RC[s] = col; RF[s] = fog; EN[s] = 0; CK[s] = 0; OC[s] = out_code(X[s], Y[s]);
            if (++n < 3) continue;
            int s0 = W[0], s1 = W[1], s2 = W[2], dr = !((w[3] >> 15) & 1);
            if (dr && drop && ((OC[s0] & OC[s1] & OC[s2]) || no_area(X[s0], Y[s0], X[s1], Y[s1], X[s2], Y[s2]))) { dr = 0; nd++; }
            if (dr && !nopv && fsv && lbn && vbase
                && (CK[s0] || (X[s0] < lfx && Y[s0] < lfy)) && (CK[s1] || (X[s1] < lfx && Y[s1] < lfy)) && X[s2] < lfx && Y[s2] < lfy
                && !(tc && ((rep_u && UI[s2] >= tw16) || (rep_v && VI[s2] >= th16)))) {
                np++;
                GVtx *o = vbase + (lbn - vb0); uint16_t *ix = ibase + (lbi - ib0); int m = 0;
#define PV_EMIT(S_) do { int s_ = (S_); if (!EN[s_]) { o[m] = G[s_]; PN[s_] = lbn + m++; EN[s_] = 1; \
                    int x_ = X[s_], y_ = Y[s_]; if (x_ >> 4 < lx0) lx0 = x_ >> 4; if (y_ >> 4 < ly0) ly0 = y_ >> 4; \
                    if ((x_ + 15) >> 4 > lx1) lx1 = (x_ + 15) >> 4; if ((y_ + 15) >> 4 > ly1) ly1 = (y_ + 15) >> 4; \
                    if (tc) { int u_ = UI[s_], v_ = VI[s_]; if (rep_u && u_ > tw16) fu = 1; if (rep_v && v_ > th16) fv = 1; \
                        if (clu && u_ > tw16 - 16) u_ = tw16 - 16; if (clv && v_ > th16 - 16) v_ = th16 - 16; \
                        if (UI[s_] < au0) au0 = UI[s_]; if (u_ > au1) au1 = u_; if (VI[s_] < av0) av0 = VI[s_]; if (v_ > av1) av1 = v_; } } } while (0)
                PV_EMIT(s0); PV_EMIT(s1); PV_EMIT(s2);
#undef PV_EMIT
                CK[s0] = CK[s1] = CK[s2] = 1;
                ix[0] = (uint16_t)PN[s0]; ix[1] = (uint16_t)PN[s1]; ix[2] = (uint16_t)PN[s2];
                if (lvfy) { uint16_t r[3] = {(uint16_t)(ix[0] - vb0), (uint16_t)(ix[1] - vb0), (uint16_t)(ix[2] - vb0)};
                    for (size_t b = 0; b < (size_t)m * sizeof(GVtx); b++) vh = (vh ^ ((const uint8_t *)o)[b]) * 16777619u;
                    for (size_t b = 0; b < sizeof r; b++) vh = (vh ^ ((const uint8_t *)r)[b]) * 16777619u; vtris++; }
                lbn += (uint32_t)m; lbi += 3;
            } else if (dr) {
                np++;
                int mx = X[s0], my = Y[s0], nx = X[s0], ny = Y[s0];
                if (X[s1] > mx) mx = X[s1]; if (Y[s1] > my) my = Y[s1]; if (X[s1] < nx) nx = X[s1]; if (Y[s1] < ny) ny = Y[s1];
                if (X[s2] > mx) mx = X[s2]; if (Y[s2] > my) my = Y[s2]; if (X[s2] < nx) nx = X[s2]; if (Y[s2] < ny) ny = Y[s2];
                int ok_ = 1;
                if (fsv && lbn && mx < lfx && my < lfy) {
                    if (nx >> 4 < lx0) lx0 = nx >> 4; if (ny >> 4 < ly0) ly0 = ny >> 4;
                    if ((mx + 15) >> 4 > lx1) lx1 = (mx + 15) >> 4; if ((my + 15) >> 4 > ly1) ly1 = (my + 15) >> 4;
                } else {
                    SYNC(); unsigned long long fl0 = n_flushes; uint64_t pt0 = gph_t();
                    ok_ = prim_state(3, nx, ny, mx, my); GPH(1, pt0);
                    fs_ok = 0;
                    if (ok_ && ps_kind == 2 && ps_same && !cs.skip) {
                        RT *cr = &rtv[cs.d.rt];
                        if (cr->uw >= 1 && cr->uh >= 1) {
                            fs_ok = 1; fs_fl = n_flushes; fs_seq = ps_seq;
                            fs_xl = D.sx1 + 1 > cr->uw ? 16 * cr->uw - 15 : 1 << 30;
                            fs_yl = D.sy1 + 1 > cr->uh ? 16 * cr->uh - 15 : 1 << 30;
                        }
                    }
                    LOAD();
                    fsv = fs_ok && fs_fl == n_flushes && ps_st == st_gen && ps_rt == rt_gen; lfx = fs_xl; lfy = fs_yl;
                    CK[0] = CK[1] = CK[2] = 0;
                    if (n_flushes != fl0) {                  /* a new batch: reserve again, else one triangle at a time */
                        EN[0] = EN[1] = EN[2] = 0; uint32_t need = 3u * (uint32_t)(loops - l);
                        if (!(lbn + need < 60000 && gq_reserve(lbn, lbi, need, &vbase, &ibase))) vbase = NULL;
                        vb0 = lbn; ib0 = lbi;
                    }
                }
                if (ok_) {
                    GVtx *o; uint16_t *ix;
                    if (vbase) { o = vbase + (lbn - vb0); ix = ibase + (lbi - ib0); }
                    else {
                        SYNC(); unsigned long long fl0 = n_flushes;
                        o = batch_room(3); ix = idx_room(3);
                        LOAD(); if (n_flushes != fl0) EN[0] = EN[1] = EN[2] = 0;
                        fsv = fs_ok && fs_fl == n_flushes && ps_st == st_gen && ps_rt == rt_gen; CK[0] = CK[1] = CK[2] = 0;
                    }
                    int m = 0;
                    if (tc) {
                        int umn = UI[s0], umx = UI[s0], vmn = VI[s0], vmx = VI[s0];
                        if (UI[s1] < umn) umn = UI[s1]; if (UI[s1] > umx) umx = UI[s1]; if (UI[s2] < umn) umn = UI[s2]; if (UI[s2] > umx) umx = UI[s2];
                        if (VI[s1] < vmn) vmn = VI[s1]; if (VI[s1] > vmx) vmx = VI[s1]; if (VI[s2] < vmn) vmn = VI[s2]; if (VI[s2] > vmx) vmx = VI[s2];
                        int shu = rep_u && umn >= tw16, shv = rep_v && vmn >= th16;
                        if (shu || shv) {                    /* shifted texture coordinates: this triangle's own copies */
                            o[0] = G[s0]; o[1] = G[s1]; o[2] = G[s2];
                            if (shu) { int k = umn >> tws; float ks = (float)(k * D.tw); o[0].s -= ks; o[1].s -= ks; o[2].s -= ks; umn -= k << tws; umx -= k << tws; }
                            if (shv) { int k = vmn >> ths; float ks = (float)(k * D.th); o[0].t -= ks; o[1].t -= ks; o[2].t -= ks; vmn -= k << ths; vmx -= k << ths; }
                            ix[0] = (uint16_t)lbn; ix[1] = (uint16_t)(lbn + 1); ix[2] = (uint16_t)(lbn + 2); m = -3;
                        }
                        if (rep_u && umx > tw16) fu = 1; if (rep_v && vmx > th16) fv = 1;
                        if (clu && umx > tw16 - 16) umx = tw16 - 16; if (clv && vmx > th16 - 16) vmx = th16 - 16;
                        if (umn < au0) au0 = umn; if (umx > au1) au1 = umx; if (vmn < av0) av0 = vmn; if (vmx > av1) av1 = vmx;
                    }
                    if (m == 0) {                            /* a vertex goes into the batch once, its triangles index it */
                        if (!EN[s0]) { o[m] = G[s0]; PN[s0] = lbn + m++; EN[s0] = 1; }
                        if (!EN[s1]) { o[m] = G[s1]; PN[s1] = lbn + m++; EN[s1] = 1; }
                        if (!EN[s2]) { o[m] = G[s2]; PN[s2] = lbn + m++; EN[s2] = 1; }
                        ix[0] = (uint16_t)PN[s0]; ix[1] = (uint16_t)PN[s1]; ix[2] = (uint16_t)PN[s2];
                    } else m = 3;
                    if (lvfy) { uint16_t r[3] = {(uint16_t)(ix[0] - vb0), (uint16_t)(ix[1] - vb0), (uint16_t)(ix[2] - vb0)};
                        for (size_t b = 0; b < (size_t)m * sizeof(GVtx); b++) vh = (vh ^ ((const uint8_t *)o)[b]) * 16777619u;
                        for (size_t b = 0; b < sizeof r; b++) vh = (vh ^ ((const uint8_t *)r)[b]) * 16777619u; vtris++; }
                    lbn += (uint32_t)m; lbi += 3;
                }
            }
            int fr = W[0]; W[0] = W[1]; W[1] = W[2]; W[2] = fr;
            n = 2;
        }
        SYNC(); n_drop += nd;
#undef SYNC
#undef LOAD
        if (vfy && n_flushes == vfl0 && gs_prims - vp0 == vtris) {
            extern void strip_verify(const int32_t *h, uint64_t regs, float zinv, const GVtx *pg, const int32_t (*pe)[4], const uint32_t *q, uint32_t hash,
                                     const float *b0, const int *i0, const float *b1, const int *i1);
            int32_t h[12] = {loops, nreg, offx, offy, (int32_t)zmax, D.tw, D.th, D.wms, D.wmt, bs.tcache, vn0, 0};
            float vB1[4] = {bu0, bu1, bv0, bv1}; int vI1[6] = {bx0, by0, bx1, by1, bfull_u, bfull_v};
            strip_verify(h, regs, zinv, PG, (const int32_t (*)[4])PE, q0, vh, vB0, vI0, vB1, vI1);
        }
    }
    if (newp) { GPH(5, lt0); if (lt0) gph_ns[7] += (uint64_t)loops; }
    if (!newp)
    for (int l = 0; l < loops; l++, q += 4 * nreg) {
        GPLD(q + 64);
        if (s_uv >= 0) { const uint32_t *w = q + 4 * s_uv; cur_uv = (w[0] & 0x3fff) | (w[1] & 0x3fff) << 16; }
        if (s_rgba >= 0) { const uint32_t *w = q + 4 * s_rgba; rgba = (w[0] & 255) | (w[1] & 255) << 8 | (w[2] & 255) << 16 | (w[3] & 255) << 24; cur_q = st_q; }
        const uint32_t *w = q + 4 * (nreg - 1);              /* XYZF2: x, y 16 bits; z 24 bits from bit 4 of word 2; f; ADC bit 15 of word 3 */
        uint32_t z = (w[2] >> 4) | (w[3] & 0xf) << 28; z &= 0xffffff;
        cur_fog = (w[3] >> 4) & 255;
        int s = W[n];
        GVtx *g = &G[s];
        X[s] = (int)(w[0] & 0xffff) - offx; Y[s] = (int)(w[1] & 0xffff) - offy;
        g->x = X[s] * (1.0f / 16) + 0.5f; g->y = Y[s] * (1.0f / 16) + 0.5f;
        g->z = (float)(z > zmax ? zmax : z) * zinv;
        memcpy(g->c, &rgba, 4);
        g->f = (float)cur_fog;
        UI[s] = (int)(cur_uv & 0x3fff); VI[s] = (int)((cur_uv >> 16) & 0x3fff);
        g->s = UI[s] / 16.0f; g->t = VI[s] / 16.0f; g->q = 1;
        fresh[s] = 1; RZ[s] = z; RC[s] = rgba; RF[s] = cur_fog;
        if (chk) {                                           /* the general path's conversion of the same vertex */
            static unsigned long bad, all; Vtx v = {0}; GVtx o; float u, vv;
            v.x = X[s]; v.y = Y[s]; v.z = z; v.rgba = rgba; v.f = (float)cur_fog; v.s = cur_s; v.t = cur_t; v.q = cur_q;
            v.u = (cur_uv & 0x3fff) / 16.0f; v.v = ((cur_uv >> 16) & 0x3fff) / 16.0f;
            cvt(&o, &v, &v, zinv, zmax); texel_uv(&o, &u, &vv);
            if (memcmp(&o, g, sizeof o) || u != UI[s] / 16.0f || vv != VI[s] / 16.0f) bad++;
            if (!(++all & 0xfffff)) fprintf(stderr, "[stripchk] %lu vertices, %lu differ\n", all, bad);
            SG[n] = *g; SU[n] = UI[s] / 16.0f; SV[n] = VI[s] / 16.0f;
        }
        SP(1); if (sp_act) sp_verts++;
        if (++n < 3) continue;
        int s0 = W[0], s1 = W[1], s2 = W[2];
        if (!((w[3] >> 15) & 1)) {                           /* ADC clear: draw (vertex_kick + gpu_prim type 3) */
            gs_prims++; n_prims_gpu++;
            int mx = X[s0], my = Y[s0], nx = X[s0], ny = Y[s0];
            if (X[s1] > mx) mx = X[s1]; if (Y[s1] > my) my = Y[s1]; if (X[s1] < nx) nx = X[s1]; if (Y[s1] < ny) ny = Y[s1];
            if (X[s2] > mx) mx = X[s2]; if (Y[s2] > my) my = Y[s2]; if (X[s2] < nx) nx = X[s2]; if (Y[s2] < ny) ny = Y[s2];
            int ok_;
            if (fs_ok && fs_fl == n_flushes && ps_st == st_gen && ps_rt == rt_gen && bn && mx < fs_xl && my < fs_yl && !chk) {
                /* same state as the last full check: prim_state would only grow the batch bounds */
                if (nx >> 4 < bx0) bx0 = nx >> 4; if (ny >> 4 < by0) by0 = ny >> 4;
                if ((mx + 15) >> 4 > bx1) bx1 = (mx + 15) >> 4; if ((my + 15) >> 4 > by1) by1 = (my + 15) >> 4;
                ok_ = 1;
            } else {
                int fast = fs_ok && fs_fl == n_flushes && ps_st == st_gen && ps_rt == rt_gen && bn && mx < fs_xl && my < fs_yl;
                unsigned long long st0 = n_states, fl0 = n_flushes;
                ok_ = prim_state(3, nx, ny, mx, my);
                if (chk) {                                   /* the fast path must only have skipped a no-op */
                    static unsigned long fbad, fall;
                    if (fast) { fall++; if (!ok_ || n_states != st0 || n_flushes != fl0) fbad++;
                        if (!(fall & 0xfffff)) fprintf(stderr, "[stripchk] %lu fast state checks, %lu wrong\n", fall, fbad); }
                }
                fs_ok = 0;
                if (ok_ && ps_kind == 2 && ps_same && !cs.skip) {   /* arm the fast path for the next triangles */
                    RT *cr = &rtv[cs.d.rt];
                    if (cr->uw >= 1 && cr->uh >= 1) {
                        fs_ok = 1; fs_fl = n_flushes; fs_seq = ps_seq;
                        fs_xl = D.sx1 + 1 > cr->uw ? 16 * cr->uw - 15 : 1 << 30;   /* ew > uw: prim_state recomputes */
                        fs_yl = D.sy1 + 1 > cr->uh ? 16 * cr->uh - 15 : 1 << 30;
                    }
                }
            }
            SP(2);
            if (ok_) {
                GVtx *o = batch_room(3); uint16_t *ix = idx_room(3); SP(3); if (sp_act) sp_tris++;
                int umn = UI[s0], umx = UI[s0], vmn = VI[s0], vmx = VI[s0], shifted = 0;
                if (bs.tcache) {
                    if (UI[s1] < umn) umn = UI[s1]; if (UI[s1] > umx) umx = UI[s1]; if (UI[s2] < umn) umn = UI[s2]; if (UI[s2] > umx) umx = UI[s2];
                    if (VI[s1] < vmn) vmn = VI[s1]; if (VI[s1] > vmx) vmx = VI[s1]; if (VI[s2] < vmn) vmn = VI[s2]; if (VI[s2] > vmx) vmx = VI[s2];
                    shifted = (rep_u && umn >= tw16) || (rep_v && vmn >= th16);   /* as uv_shifts */
                }
                GVtx RO[3]; float rb[4]; int rf[2], rsh = 0;  /* CON_STRIPCHK: the old code's answer */
                if (chk && bs.tcache) {
                    float b0[4] = {bu0, bu1, bv0, bv1}; int f0[2] = {bfull_u, bfull_v};
                    rsh = uv_shifts(3, SU, SV);
                    RO[0] = SG[0]; RO[1] = SG[1]; RO[2] = SG[2];
                    prim_bounds_uv(RO, 3, SU, SV);
                    rb[0] = bu0; rb[1] = bu1; rb[2] = bv0; rb[3] = bv1; rf[0] = bfull_u; rf[1] = bfull_v;
                    bu0 = b0[0]; bu1 = b0[1]; bv0 = b0[2]; bv1 = b0[3]; bfull_u = f0[0]; bfull_v = f0[1];
                }
                if (shifted) {                               /* shifted texture coordinates: this triangle's own copies */
                    o[0] = G[s0]; o[1] = G[s1]; o[2] = G[s2];
                    strip_bounds_uv(o, umn, umx, vmn, vmx);
                    ix[0] = (uint16_t)bn; ix[1] = (uint16_t)(bn + 1); ix[2] = (uint16_t)(bn + 2); bn += 3;
                    if (rec) { uint16_t r[3] = {(uint16_t)(ix[0] - sr_bn0), (uint16_t)(ix[1] - sr_bn0), (uint16_t)(ix[2] - sr_bn0)};
                        sr_hash(o, 3 * sizeof(GVtx)); sr_hash(r, sizeof r); sr_tris++; sr_verts += 3; }
                } else {                                      /* a vertex goes into the batch once, its triangles index it */
                    int m = 0;
                    if (EP[s0] != n_flushes) { o[m] = G[s0]; P[s0] = bn + m++; EP[s0] = n_flushes; }
                    if (EP[s1] != n_flushes) { o[m] = G[s1]; P[s1] = bn + m++; EP[s1] = n_flushes; }
                    if (EP[s2] != n_flushes) { o[m] = G[s2]; P[s2] = bn + m++; EP[s2] = n_flushes; }
                    if (bs.tcache) strip_bounds_uv(NULL, umn, umx, vmn, vmx);   /* bounds only: nothing to shift */
                    ix[0] = (uint16_t)P[s0]; ix[1] = (uint16_t)P[s1]; ix[2] = (uint16_t)P[s2]; bn += (uint32_t)m;
                    if (rec) { uint16_t r[3] = {(uint16_t)(ix[0] - sr_bn0), (uint16_t)(ix[1] - sr_bn0), (uint16_t)(ix[2] - sr_bn0)};
                        sr_hash(o, (size_t)m * sizeof(GVtx)); sr_hash(r, sizeof r); sr_tris++; sr_verts += (uint32_t)m; }
                }
                if (chk) {
                    static unsigned long tbad, tall; int bad = memcmp(&G[s0], &SG[0], sizeof(GVtx)) || memcmp(&G[s1], &SG[1], sizeof(GVtx)) || memcmp(&G[s2], &SG[2], sizeof(GVtx));
                    if (bs.tcache) {
                        bad |= rsh != shifted || rb[0] != bu0 || rb[1] != bu1 || rb[2] != bv0 || rb[3] != bv1 || rf[0] != bfull_u || rf[1] != bfull_v;
                        if (shifted) bad |= memcmp(o, RO, sizeof RO) != 0;
                    }
                    if (bad) tbad++;
                    if (!(++tall & 0x3ffff)) fprintf(stderr, "[stripchk] %lu triangles, %lu differ from the old code\n", tall, tbad);
                }
                bi += 3;
            }
            SP(4);
        }
        int fr = W[0]; W[0] = W[1]; W[1] = W[2]; W[2] = fr; EP[fr] = ~0ull;   /* the oldest slot takes the next vertex */
        if (chk) { SG[0] = SG[1]; SG[1] = SG[2]; SU[0] = SU[1]; SU[1] = SU[2]; SV[0] = SV[1]; SV[1] = SV[2]; }
        n = 2;
        SP(5);
    }
    for (int k = 0; k < n; k++) {                            /* leave vq[] as vertex_kick would have */
        int s = W[k];
        vq_g[k] = G[s]; vq_u[k] = UI[s] / 16.0f; vq_v[k] = VI[s] / 16.0f;
        if (fresh[s]) { Vtx *v = &vq[k];
            v->x = X[s]; v->y = Y[s]; v->z = RZ[s]; v->rgba = RC[s]; v->f = (float)RF[s]; v->s = cur_s; v->t = cur_t; v->q = cur_q;
            v->u = UI[s] / 16.0f; v->v = VI[s] / 16.0f; }
        else vq[k] = VQ[s];
        vq_gen[k] = st_gen;
    }
    if (rec && n_flushes == sr_fl0 && gs_prims - sr_p0 == sr_tris) {                        /* inputs, then the expected output */
        int32_t h[12] = {loops, nreg, offx, offy, (int32_t)zmax, D.tw, D.th, D.wms, D.wmt, bs.tcache, vn0, 0};
        fwrite("STRP", 1, 4, sr_f); fwrite(h, sizeof h, 1, sr_f); fwrite(&regs, 8, 1, sr_f); fwrite(&zinv, 4, 1, sr_f);
        for (int k = 0; k < vn0; k++) { fwrite(&PG[k], sizeof(GVtx), 1, sr_f); fwrite(PE[k], sizeof PE[k], 1, sr_f); }
        fwrite(q0, 16, (size_t)loops * nreg, sr_f);
        uint32_t o3[3] = {sr_tris, sr_verts, sr_h}; fwrite(o3, sizeof o3, 1, sr_f);
        if (--sr_left == 0) { fclose(sr_f); sr_f = NULL; fprintf(stderr, "[striprec] done\n"); }
    }
    vn = n;
    SP(6); sp_act = 0;
    PROF_END(PROF_GS_TRI, t);
    st_ok_loops += (unsigned long)loops;
    return loops;
}

/* A whole PATH1 packet that is one triangle strip in UV mode (tag with PRE; UV, RGBAQ, XYZF2 per vertex; EOP), as the
   skinned-model programs send: one pass for the triangles it draws (ADC) and their bounds, one state check for the
   whole mesh instead of one per triangle, then the vertices converted as strip_run converts them and the indices
   written. 0: not this packet or not here (debug modes, another state, a texture shift): the GIF path takes it.
   CON_NOGSMESH=1: off; CON_GSMESH_TOGGLE=1: off in every other 20 s (A/B in one run). */
/* PACKED sprite lists in UV mode: RGBAQ UV XYZF2 UV XYZF2 per sprite (the particles, VU1 program 00c0, 30 a packet) and
   UV XYZ2 UV XYZ2 (program 0180, 32 a packet, 17-26 packets a frame everywhere). One pass for the drawn ones and their bounds, one state
   check for the list, then four vertices and six indices each, as gpu_prim's sprite would make them (it wrote six vertices).
   Whole loops at the start of q; returns how many. CON_NOSPRRUN=1: off, CON_SPRRUN_TOGGLE=1: off in every other 1200 vblanks,
   CON_SPRCHECK=1: every list is drawn the old way and each sprite compared. */
/* w: the sprite's first quadword that is not its colour (UV XYZ UV XYZ); w - 4 its RGBAQ when col is 1 */
static inline __attribute__((always_inline)) void spr_quad(const uint32_t *w, int col, GVtx *o, int offx, int offy, uint32_t zmax, float zinv) {
    uint32_t z = col ? (w[14] >> 4) & 0xffffff : w[14]; float fz = (float)(z > zmax ? zmax : z) * zinv, ff = col ? (float)((w[15] >> 4) & 255) : (float)cur_fog;
#ifdef __ARM_NEON
    float *p = (float *)o;
    uint32x4_t xy = vcombine_u32(vld1_u32(w + 4), vld1_u32(w + 12)), uv = vcombine_u32(vld1_u32(w), vld1_u32(w + 8));
    float32x4_t P = vmlaq_n_f32(vdupq_n_f32(0.5f), vcvtq_f32_s32(vsubq_s32(vreinterpretq_s32_u32(vandq_u32(xy, vdupq_n_u32(0xffff))), vcombine_s32(vset_lane_s32(offy, vdup_n_s32(offx), 1), vset_lane_s32(offy, vdup_n_s32(offx), 1)))), 1.0f / 16);
    float32x4_t T = vmulq_n_f32(vcvtq_f32_u32(vandq_u32(uv, vdupq_n_u32(0x3fff))), 1.0f / 16);
    uint32x2_t c = col ? vreinterpret_u32_u8(vmovn_u16(vcombine_u16(vmovn_u32(vld1q_u32(w - 4)), vdup_n_u16(0)))) : vdup_n_u32(rgba);
    float32x2_t zc = vset_lane_f32(fz, vreinterpret_f32_u32(vdup_lane_u32(c, 0)), 0), qf = vset_lane_f32(ff, vdup_n_f32(1.0f), 1);
    float32x2_t a = vget_low_f32(P), b = vget_high_f32(P), ta = vget_low_f32(T), tb = vget_high_f32(T);
    const uint32x2_t m0 = vcreate_u32(0xffffffffull);                /* the first lane of one, the second of the other */
    vst1q_f32(p, vcombine_f32(a, zc)); vst1q_f32(p + 4, vcombine_f32(ta, qf));
    vst1q_f32(p + 8, vcombine_f32(vbsl_f32(m0, b, a), zc)); vst1q_f32(p + 12, vcombine_f32(vbsl_f32(m0, tb, ta), qf));
    vst1q_f32(p + 16, vcombine_f32(vbsl_f32(m0, a, b), zc)); vst1q_f32(p + 20, vcombine_f32(vbsl_f32(m0, ta, tb), qf));
    vst1q_f32(p + 24, vcombine_f32(b, zc)); vst1q_f32(p + 28, vcombine_f32(tb, qf));
#else
    float x[2] = {((int)(w[4] & 0xffff) - offx) * (1.0f / 16) + 0.5f, ((int)(w[12] & 0xffff) - offx) * (1.0f / 16) + 0.5f};
    float y[2] = {((int)(w[5] & 0xffff) - offy) * (1.0f / 16) + 0.5f, ((int)(w[13] & 0xffff) - offy) * (1.0f / 16) + 0.5f};
    float s[2] = {(int)(w[0] & 0x3fff) * (1.0f / 16), (int)(w[8] & 0x3fff) * (1.0f / 16)}, t[2] = {(int)(w[1] & 0x3fff) * (1.0f / 16), (int)(w[9] & 0x3fff) * (1.0f / 16)};
    uint32_t c = col ? (w[-4] & 255) | (w[-3] & 255) << 8 | (w[-2] & 255) << 16 | (w[-1] & 255) << 24 : rgba;
    for (int k = 0; k < 4; k++, o++) { o->x = x[k & 1]; o->y = y[k >> 1]; o->z = fz; memcpy(o->c, &c, 4);
        o->s = s[k & 1]; o->t = t[k >> 1]; o->q = 1; o->f = ff; }
#endif
}
/* CON_SPRSTAT=1: which sprites could show at all: outside the scissor, no size, no strength, how large; whole lists of such */
static void spr_note(const uint32_t *w, int S, const uint8_t *id, uint32_t n, int col, int ox, int oy, int sx0, int sx1, int sy0, int sy1) {
    unsigned dead = 0;
    for (uint32_t k = 0; k < n; k++) { const uint32_t *v = w + S * id[k]; int x0 = (int)(v[4] & 0xffff) - ox, y0 = (int)(v[5] & 0xffff) - oy, x1 = (int)(v[12] & 0xffff) - ox, y1 = (int)(v[13] & 0xffff) - oy, t;
        if (x0 > x1) t = x0, x0 = x1, x1 = t; if (y0 > y1) t = y0, y0 = y1, y1 = t; int A = (int)((x1 - x0) >> 4) * ((y1 - y0) >> 4), d = 1;
        if (x1 <= sx0 * 16 || y1 <= sy0 * 16 || x0 >= (sx1 + 1) * 16 || y0 >= (sy1 + 1) * 16) { sst[1]++; sso[x1 <= sx0 * 16 ? 0 : x0 >= (sx1 + 1) * 16 ? 1 : y1 <= sy0 * 16 ? 2 : 3]++; int m = 0, e = x1 <= sx0 * 16 ? sx0 * 16 - x1 : x0 >= (sx1 + 1) * 16 ? x0 - sx1 * 16 : y1 <= sy0 * 16 ? sy0 * 16 - y1 : y0 - sy1 * 16; while (m < 5 && e >> (6 + m)) m++; sso[4 + m]++; sso[col ? 10 : 11]++; } else if (x1 == x0 || y1 == y0) sst[2]++; else if (col && !(v[-1] & 255)) sst[3]++; else if (col && !((v[-4] | v[-3] | v[-2]) & 255)) sst[4]++; else d = 0, sst[A < 2 ? 5 : A < 16 ? 6 : A < 64 ? 7 : A < 1024 ? 8 : 9]++;
        dead += (unsigned)d; }
    sst[0] += n; if (dead == n) sst[10] += n; sst[11]++;
}
/* the same as one record (K_SPR) */
static inline __attribute__((always_inline)) void spr_rec(const uint32_t *w, int col, GSpr *o, int offx, int offy, uint32_t zmax, float zinv) {
#ifdef __ARM_NEON
    uint32x4_t xy = vcombine_u32(vld1_u32(w + 4), vld1_u32(w + 12)), uv = vcombine_u32(vld1_u32(w), vld1_u32(w + 8)); int32x2_t of = vset_lane_s32(offy, vdup_n_s32(offx), 1);
    int16x4_t P = vmovn_s32(vsubq_s32(vreinterpretq_s32_u32(vandq_u32(xy, vdupq_n_u32(0xffff))), vcombine_s32(of, of))), T = vreinterpret_s16_u16(vmovn_u32(vandq_u32(uv, vdupq_n_u32(0x3fff))));
    uint32x2_t zf = vld1_u32(w + 14), c;
    if (col) { zf = vand_u32(vshr_n_u32(zf, 4), vcreate_u32(0x000000ff00ffffffull)); c = vreinterpret_u32_u8(vmovn_u16(vcombine_u16(vmovn_u32(vld1q_u32(w - 4)), vdup_n_u16(0)))); }
    else { zf = vset_lane_u32((uint32_t)cur_fog, zf, 1); c = vdup_n_u32(rgba); }
    float32x2_t f = vmul_f32(vcvt_f32_u32(vmin_u32(zf, vset_lane_u32(zmax, vdup_n_u32(255), 0))), vset_lane_f32(zinv, vdup_n_f32(1.0f), 0));
    vst1q_s16(o->p, vcombine_s16(P, T)); vst1q_f32(&o->z, vcombine_f32(f, vreinterpret_f32_u32(vset_lane_u32(0, c, 1))));
#else
    GVtx q[4]; spr_quad(w, col, q, offx, offy, zmax, zinv);
    for (int k = 0; k < 2; k++) { o->p[2 * k] = (int16_t)((int)(w[4 + 8 * k] & 0xffff) - offx); o->p[2 * k + 1] = (int16_t)((int)(w[5 + 8 * k] & 0xffff) - offy); o->uv[2 * k] = (int16_t)(w[8 * k] & 0x3fff); o->uv[2 * k + 1] = (int16_t)(w[1 + 8 * k] & 0x3fff); }
    o->z = q[0].z; o->f = q[0].f; memcpy(o->c, q[0].c, 4); o->pad = 0;
#endif
}
/* the picture's window for the particle program (vu_native.c): the largest of the last 32 - 64 vblanks; it grows at once */
volatile uint32_t spr_win[2];
static inline void spr_window(uint32_t x0, uint32_t x1, uint32_t y0, uint32_t y1) {
    extern unsigned long long hw_frames; static uint32_t w[2][4], ep; const uint32_t e = (uint32_t)(hw_frames >> 5); int ch = 0;
    if (x0 > 0xffff || x1 > 0xffff || y0 > 0xffff || y1 > 0xffff) { x0 = y0 = 1; x1 = y1 = 0xffff; }
    if (e != ep) { memcpy(w[1], w[0], sizeof w[1]); if (e != ep + 1) memset(w[1], 0, sizeof w[1]); const uint32_t n[4] = {x0, x1, y0, y1}; memcpy(w[0], n, sizeof n); ep = e; ch = 1; }
    if (x0 < w[0][0]) w[0][0] = x0, ch = 1; if (x1 > w[0][1]) w[0][1] = x1, ch = 1; if (y0 < w[0][2]) w[0][2] = y0, ch = 1; if (y1 > w[0][3]) w[0][3] = y1, ch = 1;
    if (!ch) return;
    uint32_t a = w[0][0], b = w[0][1], c = w[0][2], d = w[0][3]; if (w[1][1]) { if (w[1][0] < a) a = w[1][0]; if (w[1][1] > b) b = w[1][1]; if (w[1][2] < c) c = w[1][2]; if (w[1][3] > d) d = w[1][3]; }
    spr_win[0] = a | b << 16; spr_win[1] = c | d << 16;
}
static int si_on = -1, si_tg, si_cut = 1;         /* CON_NOSPRINST=1: sprites as quads; CON_SPRINST_TOGGLE=1: in every other 1200 vblanks; CON_NOSPRCUT=1: also those that cannot show */
static inline __attribute__((always_inline)) int sprite_run_(const uint32_t *q, int loops, const int col) {
    const int S = col ? 20 : 16;                             /* words a sprite */
    if (spr_on < 0) { spr_tg = getenv("CON_SPRRUN_TOGGLE") != NULL; spr_chk = getenv("CON_SPRCHECK") != NULL;
        spr_on = !(getenv("CON_NOSPRRUN") || getenv("CON_RTLOG") || getenv("CON_TEXDUMP") || getenv("CON_FRAMELOG") || getenv("CON_STATELOG") || getenv("CON_GSLOG") || getenv("CON_SOFTGS")); if (!spr_on) spr_tg = 0; }
    extern unsigned long long hw_frames;
    if (si_on < 0) { si_tg = getenv("CON_SPRINST_TOGGLE") != NULL; si_on = getenv("CON_NOSPRINST") == NULL; si_cut = getenv("CON_NOSPRCUT") == NULL; }
    if (si_tg) si_on = (int)((hw_frames / 1200) & 1) == 0;
    if (spr_tg) spr_on = (int)((hw_frames / 1200) & 1) == 0;
    if (!spr_on) return 0;
    if (vn) { spr_rej[0]++; return 0; }
    if (d_gen != st_gen) { setup_draw(); d_gen = st_gen; }
    if (!D.fst) { spr_rej[1]++; return 0; }
    Ctx *c = &ctx[(((prmodecont & 1) ? prim : prmode) >> 9) & 1];
    int offx = (int)F(c->xyoffset, 0, 16), offy = (int)F(c->xyoffset, 32, 16);
    uint32_t zmax = D.zpsm == Z32 ? 0xffffffffu : D.zpsm == Z24 ? 0xffffff : 0xffff;
    float zinv = D.zpsm == Z32 ? 1.0f / 4294967295.0f : D.zpsm == Z24 ? 1.0f / 16777215.0f : 1.0f / 65535.0f;
    if (spr_chk) {
        static unsigned long all[2], bad, bb; const uint32_t *w = q + 4 * col;
        for (int l = 0; l < loops; l++, w += S) {
            float b0[4] = {bu0, bu1, bv0, bv1}; int f0[2] = {bfull_u, bfull_v}; unsigned long long fl = n_flushes; uint32_t n0 = bn;
            for (int k = -col; k < 4; k++) packed1((int)((col ? SPR_REGS : SPR_REGS2 << 4) >> (4 * (k + 1))) & 15, w[4 * k] | (uint64_t)w[4 * k + 1] << 32, w[4 * k + 2] | (uint64_t)w[4 * k + 3] << 32);
            if ((w[15] >> 15 & 1) || fl != n_flushes || bn != n0 + 6) continue;
            GVtx *r = gq_valloc(n0, 6), m[4]; spr_quad(w, col, m, offx, offy, zmax, zinv); static const uint8_t ti[6] = {0, 1, 2, 1, 3, 2};
            int un = w[0] & 0x3fff, ux = w[8] & 0x3fff, vn_ = w[1] & 0x3fff, vx = w[9] & 0x3fff, t; if (un > ux) t = un, un = ux, ux = t; if (vn_ > vx) t = vn_, vn_ = vx, vx = t;
            if ((D.wms == 0 && un >= D.tw << 4) || (D.wmt == 0 && vn_ >= D.th << 4)) continue;
            GSpr g; spr_rec(w, col, &g, offx, offy, zmax, zinv); int gd = g.z != m[0].z || g.f != m[0].f || memcmp(g.c, m[0].c, 4);
            if (abs((int)(w[4] & 0xffff) - offx) < 32768 && abs((int)(w[12] & 0xffff) - offx) < 32768 && abs((int)(w[5] & 0xffff) - offy) < 32768 && abs((int)(w[13] & 0xffff) - offy) < 32768)
                for (int k = 0; k < 4; k++) gd |= g.p[k & 1 ? 2 : 0] / 16.f + 0.5f != m[k].x || g.p[k >> 1 ? 3 : 1] / 16.f + 0.5f != m[k].y || g.uv[k & 1 ? 2 : 0] / 16.f != m[k].s || g.uv[k >> 1 ? 3 : 1] / 16.f != m[k].t;
            static unsigned long gb; if (gd && gb++ < 8) fprintf(stderr, "[sprcheck] record differs: %d %d %d %d z %g f %g / %g %g z %g f %g\n", g.p[0], g.p[1], g.p[2], g.p[3], g.z, g.f, m[0].x, m[0].y, m[0].z, m[0].f);
#ifndef __vita__
            if (bs.d.key & K_UV_BOUNDS) sprite_bounds(m);
#endif
            all[col]++; int d = 0; for (int k = 0; k < 6; k++) d |= memcmp(&r[k], &m[ti[k]], sizeof(GVtx)) != 0;
            if (d && bad++ < 8) fprintf(stderr, "[sprcheck] sprite differs: %g %g %g %g %g %g / %g %g %g %g %g %g\n", r[4].x, r[4].y, r[4].z, r[4].s, r[4].t, r[4].f, m[3].x, m[3].y, m[3].z, m[3].s, m[3].t, m[3].f);
            if (bs.tcache) { float b1[4] = {bu0, bu1, bv0, bv1}; int f1[2] = {bfull_u, bfull_v}; bu0 = b0[0]; bu1 = b0[1]; bv0 = b0[2]; bv1 = b0[3]; bfull_u = f0[0]; bfull_v = f0[1];
                strip_bounds_uv(NULL, un, ux, vn_, vx); if (b1[0] != bu0 || b1[1] != bu1 || b1[2] != bv0 || b1[3] != bv1 || f1[0] != bfull_u || f1[1] != bfull_v) bb++;
                bu0 = b1[0]; bu1 = b1[1]; bv0 = b1[2]; bv1 = b1[3]; bfull_u = f1[0]; bfull_v = f1[1]; }
            if (!(all[col] % 20000)) fprintf(stderr, "[sprcheck] %lu particles, %lu of the others, %lu differ, %lu with other texture bounds\n", all[1], all[0], bad, bb);
        }
        return loops;
    }
    if (col) { uint32_t x = (uint32_t)(offx + ((int)F(c->scissor, 0, 11) << 4)), y = (uint32_t)(offy + ((int)F(c->scissor, 32, 11) << 4)); spr_window(x, (uint32_t)(offx + ((int)F(c->scissor, 16, 11) << 4) + 16), y, (uint32_t)(offy + ((int)F(c->scissor, 48, 11) << 4) + 16)); }
    for (int done = 0; done < loops; ) {
        int m = loops - done > 256 ? 256 : loops - done; const uint32_t *w = q + S * done + 4 * col;
        uint8_t id[256]; uint32_t n = 0, cut = 0; int nx, ny, mx, my, tun, tvn, un, vn_, ux, vx;
        /* between these edges (12.4, the GS's own coordinates) a sprite can show; the pixel at x is in it when x0 <= x < x1 */
        const uint32_t cx0 = (uint32_t)(offx + ((int)F(c->scissor, 0, 11) << 4)), cx1 = (uint32_t)(offx + ((int)F(c->scissor, 16, 11) << 4)), cy0 = (uint32_t)(offy + ((int)F(c->scissor, 32, 11) << 4)), cy1 = (uint32_t)(offy + ((int)F(c->scissor, 48, 11) << 4)); const int doc = si_cut && !spr_st;
#define SPR_OUT(w) (doc && ({ uint32_t a_ = (w)[4] & 0xffff, b_ = (w)[12] & 0xffff, c_ = (w)[5] & 0xffff, d_ = (w)[13] & 0xffff; \
            (a_ > b_ ? (a_ <= cx0 || b_ > cx1) : (b_ <= cx0 || a_ > cx1 || a_ == b_)) || (c_ > d_ ? (c_ <= cy0 || d_ > cy1) : (d_ <= cy0 || c_ > cy1 || c_ == d_)); }))
#ifdef __ARM_NEON
        uint32x2_t pn = vdup_n_u32(~0u), px = vdup_n_u32(0), tn = pn, tx = px, tm = px;   /* tm: the largest of the sprites' smallest texel coordinates */
        const uint32x2_t mp = vdup_n_u32(0xffff), mt = vdup_n_u32(0x3fff);
        for (int k = 0; k < m; k++, w += S) {
            GPLD(w + 80); if (k & 1 || !col) GPLD(w + 88);
            if (w[15] >> 15 & 1) continue;
            if (SPR_OUT(w)) { cut++; continue; }
            id[n++] = (uint8_t)k;
            uint32x2_t a = vand_u32(vld1_u32(w + 4), mp), b = vand_u32(vld1_u32(w + 12), mp), s = vand_u32(vld1_u32(w), mt), t = vand_u32(vld1_u32(w + 8), mt), l = vmin_u32(s, t);
            pn = vmin_u32(pn, vmin_u32(a, b)); px = vmax_u32(px, vmax_u32(a, b)); tn = vmin_u32(tn, l); tm = vmax_u32(tm, l); tx = vmax_u32(tx, vmax_u32(s, t));
        }
        uint32_t r[10]; vst1_u32(r, pn); vst1_u32(r + 2, px); vst1_u32(r + 4, tn); vst1_u32(r + 6, tx); vst1_u32(r + 8, tm);
        nx = (int)r[0]; ny = (int)r[1]; mx = (int)r[2]; my = (int)r[3]; un = (int)r[4]; vn_ = (int)r[5]; ux = (int)r[6]; vx = (int)r[7]; tun = (int)r[8]; tvn = (int)r[9];
#else
        nx = ny = un = vn_ = 1 << 30; mx = my = ux = vx = tun = tvn = 0;
        for (int k = 0; k < m; k++, w += S) {
            if (w[15] >> 15 & 1) continue;
            if (SPR_OUT(w)) { cut++; continue; }
            id[n++] = (uint8_t)k;
            for (int e = 0; e < 2; e++) { int x = (int)(w[4 + 8 * e] & 0xffff), y = (int)(w[5 + 8 * e] & 0xffff), u = (int)(w[8 * e] & 0x3fff), v = (int)(w[1 + 8 * e] & 0x3fff);
                if (x < nx) nx = x; if (x > mx) mx = x; if (y < ny) ny = y; if (y > my) my = y; if (u < un) un = u; if (u > ux) ux = u; if (v < vn_) vn_ = v; if (v > vx) vx = v; }
            int u0 = (int)(w[0] & 0x3fff), u1 = (int)(w[8] & 0x3fff), v0 = (int)(w[1] & 0x3fff), v1 = (int)(w[9] & 0x3fff);
            if (u1 < u0) u0 = u1; if (v1 < v0) v0 = v1; if (u0 > tun) tun = u0; if (v0 > tvn) tvn = v0;
        }
#endif
        if (n) {
            if ((D.wms == 0 && tun >= D.tw << 4) || (D.wmt == 0 && tvn >= D.th << 4)) { spr_rej[2]++; return done; }   /* a texture shift: one at a time */
            if (spr_st < 0) spr_st = getenv("CON_SPRSTAT") != NULL;
            if (spr_st) spr_note(q + S * done + 4 * col, S, id, n, col, offx, offy, (int)F(c->scissor, 0, 11), (int)F(c->scissor, 16, 11), (int)F(c->scissor, 32, 11), (int)F(c->scissor, 48, 11));
            GVtx *vb; uint16_t *ib;
            if (si_on > 0 && gpu_has_spr && (prim >> 4 & 1) && (n >= 6 || (bn && bspr)) && nx - offx >= -32768 && ny - offy >= -32768 && mx - offx <= 32767 && my - offy <= 32767) {
                want_spr = 1;
                if (bn && (bn + n >= 60000 || !gq_reserve(bn, bi, n, &vb, &ib))) gpu_flush();
                int ok = prim_state(6, nx - offx, ny - offy, (mx - offx) | 1, (my - offy) | 1);
                if (ok && bs.tcache) {
                    GSpr *o = (GSpr *)batch_room(n); for (uint32_t k = 0; k < n; k++, o++) spr_rec(q + S * (done + id[k]) + 4 * col, col, o, offx, offy, zmax, zinv);
                    bn += n; strip_bounds_uv(NULL, un, ux, vn_, vx); ok = 0; sir_n += n;
                }
                want_spr = 0;
                if (!ok) goto put;
            }
            if (bn && (bn + 4 * n >= 60000 || !gq_reserve(bn, bi, 6 * n, &vb, &ib))) gpu_flush();
            if (prim_state(6, nx - offx, ny - offy, (mx - offx) | 1, (my - offy) | 1)) {   /* | 1: never a sprite that covers whole pixel columns (rt_up_drawn) */
                GVtx *o = batch_room(4 * n); uint16_t *ix = idx_room(6 * n); uint32_t b = bn;
                for (uint32_t k = 0; k < n; k++, o += 4, ix += 6, b += 4) {
                    spr_quad(q + S * (done + id[k]) + 4 * col, col, o, offx, offy, zmax, zinv);
#ifndef __vita__
                    if (bs.d.key & K_UV_BOUNDS) sprite_bounds(o);
#endif
                    ix[0] = (uint16_t)b; ix[1] = (uint16_t)(b + 1); ix[2] = (uint16_t)(b + 2); ix[3] = (uint16_t)(b + 1); ix[4] = (uint16_t)(b + 3); ix[5] = (uint16_t)(b + 2);
                }
                bn += 4 * n; bi += 6 * n;
                if (bs.tcache) strip_bounds_uv(NULL, un, ux, vn_, vx);
            }
            put: gs_prims += n; n_prims_gpu += n; spr_n += n;
        }
        done += m; spr_adc += (unsigned long)m - n - cut; sir_cut += cut;
    }
    /* the registers as the list leaves them */
    const uint32_t *w = q + S * (loops - 1) + 4 * col;
    if (col) { rgba = (w[-4] & 255) | (w[-3] & 255) << 8 | (w[-2] & 255) << 16 | (w[-1] & 255) << 24; cur_q = st_q; cur_fog = (w[15] >> 4) & 255; }
    cur_uv = (w[8] & 0x3fff) | (w[9] & 0x3fff) << 16;
    spr_lists++;
    return loops;
}
static int sprite_run(const uint32_t *q, int loops, int col) { WS(29); return col ? sprite_run_(q, loops, 1) : sprite_run_(q, loops, 0); }

static int gs_mesh_(const uint32_t *q, uint32_t nq);
uint32_t gs_mesh_prog; static int mw_why; static unsigned long long mw_n[4][8];   /* CON_MESHWHY: rejections by program (0210, 0220, other) and reason */
int gs_mesh(const uint32_t *q, uint32_t nq) {
    mw_why = 0; int k = gs_mesh_(q, nq); if (k) mesh_n++; else mesh_fb++;
    if (DBGENV("CON_MESHWHY")) {
        int p = gs_mesh_prog == 0x210 ? 0 : gs_mesh_prog == 0x220 ? 1 : 2; mw_n[p][k ? 7 : mw_why]++;
        { static int shown; if (p == 1 && !k && shown < 12) { shown++; fprintf(stderr, "[meshwhy] 0220 reject %d: nq %u tag %08x %08x %08x %08x; next %08x %08x %08x %08x\n", mw_why, nq, q[0], q[1], q[2], q[3], q[4], q[5], q[6], q[7]); } }
        static unsigned long long nn; if (++nn % 200000 == 0) { static const char *pn[3] = {"0210", "0220", "other"};
            static const char *rn[8] = {"debug", "tag/format", "toggle", "not a strip", "fst/iip", "texture shift", "?", "ACCEPTED"};
            for (int i = 0; i < 3; i++) { fprintf(stderr, "[meshwhy] %s:", pn[i]); for (int r = 0; r < 8; r++) if (mw_n[i][r]) fprintf(stderr, " %s %llu,", rn[r], mw_n[i][r]); fprintf(stderr, "\n"); }
            memset(mw_n, 0, sizeof mw_n); }
    }
    return k;
}
static int gs_mesh_(const uint32_t *q, uint32_t nq) { WS(31);
    static int dbg = -1, tg;
    if (dbg < 0) { dbg = getenv("CON_RTLOG") || getenv("CON_TEXDUMP") || getenv("CON_FRAMELOG") || getenv("CON_STATELOG") || getenv("CON_GSLOG")
                    || getenv("CON_SOFTGS") || getenv("CON_STRIPCHK") || getenv("CON_STRIPREC") || getenv("CON_STRIPVERIFY") || getenv("CON_NOGSMESH");
                   tg = getenv("CON_GSMESH_TOGGLE") != NULL; }
    if (dbg || !gs_gpu) return 0;
    uint32_t nl = q[0] & 0x7fff;
    /* PACKED, PRE, EOP; per vertex UV, RGBAQ, XYZF2 last, and at most one NOP (0220 sends f,3,1,4 or 3,f,1,4) */
    uint32_t nreg = q[1] >> 28, regs = q[2];
    if (!(q[0] >> 15 & 1) || !(q[1] >> 14 & 1) || (q[1] >> 26 & 3) != 0 || (nreg != 3 && nreg != 4) || q[3] || nl < 3 || nl > 1024 || nq != 1 + nreg * nl) { mw_why = 1; return 0; }
    int OU = -1, OC = -1, OX = -1, S = 4 * (int)nreg;
    for (uint32_t i = 0; i < nreg; i++) { uint32_t r = regs >> (4 * i) & 15;
        if (r == 3 && OU < 0) OU = 4 * i; else if (r == 1 && OC < 0) OC = 4 * i; else if (r == 4 && i == nreg - 1) OX = 4 * i; else if (r != 15 || nreg == 3) { mw_why = 1; return 0; } }
    if (OU < 0 || OC < 0 || OX < 0) { mw_why = 1; return 0; }
    if (nreg == 4) {   /* CON_MESH4_TOGGLE: the 4-register layout (0220) off in every other 1200 vblanks (A/B; tgparse "async" = on) */
        static int t4 = -1, last = -1; extern unsigned long long hw_frames; if (t4 < 0) t4 = getenv("CON_MESH4_TOGGLE") != NULL;
        if (t4) { int on = (int)((hw_frames / 1200) & 1) == 0; if (on != last) { last = on; fprintf(stderr, "[dmaasync] %s at vblank %llu\n", on ? "async" : "sync", hw_frames); }
                  if (!on) { mw_why = 2; return 0; } }
    }
    if (tg && (k_now_ns() / 20000000000ull) % 2 == 0) { mw_why = 2; return 0; }
    uint32_t pr = (q[1] >> 15) & 0x7ff;
    if ((pr & 7) != 4) { mw_why = 3; return 0; }
    gs_write(0x00, pr); gs_tag_start();                  /* the tag's PRE: as the GIF would (and again if it goes back) */
    if (d_gen != st_gen) { setup_draw(); d_gen = st_gen; }
    if (!D.fst || !D.iip) { mw_why = 4; return 0; }
    const uint32_t *P = q + 4;                            /* vertex k at P + S*k: UV at +OU, RGBAQ at +OC, XYZF2 at +OX (words) */
    static uint16_t tri[3 * 1024], id[1024], ord[1024]; static uint8_t oc[1024];   /* id: place among the drawn vertices; ord: back */
    Ctx *c = &ctx[(((prmodecont & 1) ? prim : prmode) >> 9) & 1];
    int offx = (int)F(c->xyoffset, 0, 16), offy = (int)F(c->xyoffset, 32, 16);
    if (drop_on < 0) drop_on = getenv("CON_NODROP") == NULL;
    for (uint32_t k = 0; k < nl; k++) { GPLD(P + S * k + 64); oc[k] = (uint8_t)out_code((int)(P[S * k + OX] & 0xffff) - offx, (int)(P[S * k + OX + 1] & 0xffff) - offy); }
    int nx = 1 << 30, ny = 1 << 30, mx = -1, my = -1, un = 1 << 30, ux = -1, vn_ = 1 << 30, vx = -1, tu = -1, tv = -1;
    uint32_t nt = 0, nu = 0, nd = 0, added = 0;
    for (uint32_t k = 2; k < nl; k++) {
        if (P[S * k + OX + 3] >> 15 & 1) continue;          /* ADC: no triangle */
        const uint32_t *a = P + S * (k - 2), *b = a + S, *c = b + S;
        if (drop_on && ((oc[k - 2] & oc[k - 1] & oc[k]) || no_area((int)(a[OX] & 0xffff), (int)(a[OX + 1] & 0xffff), (int)(b[OX] & 0xffff), (int)(b[OX + 1] & 0xffff), (int)(c[OX] & 0xffff), (int)(c[OX + 1] & 0xffff)))) { nd++; continue; }
        int ua = a[OU] & 0x3fff, ub = b[OU] & 0x3fff, uc = c[OU] & 0x3fff, va = a[OU + 1] & 0x3fff, vb = b[OU + 1] & 0x3fff, vc = c[OU + 1] & 0x3fff;
        int tun = ua < ub ? ua : ub, tvn = va < vb ? va : vb; if (uc < tun) tun = uc; if (vc < tvn) tvn = vc;
        if (tun > tu) tu = tun; if (tvn > tv) tv = tvn;
        for (uint32_t j = added > k - 2 ? added : k - 2; j <= k; j++) {   /* each drawn vertex into the bounds once */
            const uint32_t *w = P + S * j; int x = w[OX] & 0xffff, y = w[OX + 1] & 0xffff, u = w[OU] & 0x3fff, v = w[OU + 1] & 0x3fff;
            if (x < nx) nx = x; if (x > mx) mx = x; if (y < ny) ny = y; if (y > my) my = y;
            if (u < un) un = u; if (u > ux) ux = u; if (v < vn_) vn_ = v; if (v > vx) vx = v;
            id[j] = (uint16_t)nu; ord[nu++] = (uint16_t)j;
        }
        tri[3 * nt] = id[k - 2]; tri[3 * nt + 1] = id[k - 1]; tri[3 * nt + 2] = id[k]; nt++;
        added = k + 1;
    }
    if (nt && ((D.wms == 0 && tu >= D.tw << 4) || (D.wmt == 0 && tv >= D.th << 4))) { mw_why = 5; return 0; }
    n_drop += nd;
    uint32_t zmax = D.zpsm == Z32 ? 0xffffffffu : D.zpsm == Z24 ? 0xffffff : 0xffff;
    float zinv = D.zpsm == Z32 ? 1.0f / 4294967295.0f : D.zpsm == Z24 ? 1.0f / 16777215.0f : 1.0f / 65535.0f;
    if (nt) {
        uint64_t pt0 = gph_t();
        GVtx *vb; uint16_t *ib; uint32_t need = nu > 3 * nt ? nu : 3 * nt;
        if (bn && (bn + nu >= 60000 || !gq_reserve(bn, bi, need, &vb, &ib))) gpu_flush();
        int ok = prim_state(3, nx - offx, ny - offy, mx - offx, my - offy);
        GPH(1, pt0);
        if (ok) {
            GVtx *o = batch_room(nu); uint16_t *ix = idx_room(3 * nt);
            for (uint32_t k = 0; k < nu; k++, o++) {
                const uint32_t *w = P + S * ord[k]; uint32_t z = (w[OX + 2] >> 4) & 0xffffff;
                o->x = ((int)(w[OX] & 0xffff) - offx) * (1.0f / 16) + 0.5f; o->y = ((int)(w[OX + 1] & 0xffff) - offy) * (1.0f / 16) + 0.5f;
                o->z = (float)(z > zmax ? zmax : z) * zinv;
                o->c[0] = (uint8_t)w[OC]; o->c[1] = (uint8_t)w[OC + 1]; o->c[2] = (uint8_t)w[OC + 2]; o->c[3] = (uint8_t)w[OC + 3];
                o->s = (int)(w[OU] & 0x3fff) * (1.0f / 16); o->t = (int)(w[OU + 1] & 0x3fff) * (1.0f / 16); o->q = 1;
                o->f = (float)((w[OX + 3] >> 4) & 255);
            }
            uint32_t b = bn;
            for (uint32_t j = 0; j < 3 * nt; j++) ix[j] = (uint16_t)(b + tri[j]);
            bn += nu; bi += 3 * nt;
            if (bs.tcache) strip_bounds_uv(NULL, un, ux, vn_, vx);
        }
        gs_prims += nt; n_prims_gpu += nt;
    }
    /* the registers and pending strip vertices as the packet leaves them */
    const uint32_t *L = P + S * (nl - 1);
    cur_uv = (L[OU] & 0x3fff) | (L[OU + 1] & 0x3fff) << 16; rgba = (L[OC] & 255) | (L[OC + 1] & 255) << 8 | (L[OC + 2] & 255) << 16 | (L[OC + 3] & 255) << 24;
    cur_fog = (L[OX + 3] >> 4) & 255; cur_q = st_q;
    vn = 0;
    for (uint32_t k = nl - 2; k < nl; k++) {
        const uint32_t *w = P + S * k; Vtx *v = &vq[vn];
        v->r = v->g = v->b = v->a = 0;                         /* every field set: no memset call */
        v->x = (int)(w[OX] & 0xffff) - offx; v->y = (int)(w[OX + 1] & 0xffff) - offy; v->z = (w[OX + 2] >> 4) & 0xffffff;
        v->rgba = (w[OC] & 255) | (w[OC + 1] & 255) << 8 | (w[OC + 2] & 255) << 16 | (w[OC + 3] & 255) << 24; v->f = (float)((w[OX + 3] >> 4) & 255);
        v->s = cur_s; v->t = cur_t; v->q = cur_q; v->u = (w[OU] & 0x3fff) / 16.0f; v->v = (w[OU + 1] & 0x3fff) / 16.0f;
        vq_gen[vn++] = 0;
    }
    return 1;
}

/* the CLUT source [b0, b1] holds no GPU-drawn data that a flush or readback would still have to bring in */
/* blocks with upload tags hold uploaded data, whatever target spans them (drawing there clears the tag at the flush):
   only the batch not flushed yet can still draw over them. Whole page rows of its box, or of the scissor for meshes. */
static int clut_batch_clear(uint32_t b0, uint32_t b1) { WS(38);
    if (!bn) return 1;
    const RT *r = &rtv[bs.d.rt];
    int y0 = bs.d.sc[1], y1 = bs.d.sc[3];
    if (!bmesh) { if (by0 > y0) y0 = by0; if (by1 < y1) y1 = by1; }
    if (y1 > r->uh - 1) y1 = r->uh - 1; if (y0 < 0) y0 = 0;
    if (y0 > y1) return 1;
    int ph = r->cls == 16 ? 64 : 32; uint32_t row = r->fbw * 32;
    return !overlap(r->fbp + (uint32_t)(y0 / ph) * row, r->fbp + (uint32_t)(y1 / ph + 1) * row - 1, b0, b1);
}
static int clut_tag_ok(uint32_t b0, uint32_t b1) { return !sh_in(b0, b1); }
static int clut_noflush_ok(uint32_t b0, uint32_t b1) {
    if (!rt_maybe(b0, b1)) return 1;
    for (int i = 0; i < NRT; i++) {
        if (!rtv[i].used) continue;
        uint32_t a0, a1; rt_blocks(&rtv[i], &a0, &a1);
        if (!overlap(a0, a1, b0, b1)) continue;
        if (rtv[i].dirty || (bn && bs.d.rt == i)) return 0;
    }
    return 1;
}

static void gpu_init(void) {
    gs_gpu = getenv("CON_SOFTGS") == NULL;
    gpu_log = getenv("CON_GPULOG") ? atoi(getenv("CON_GPULOG")) : 0;   /* 2: also every texture read of a target in another layout */
    if (!gs_gpu) return;
    lu_init();
    tc_init();
    bounds_reset();
    gq_start();
}

int disp_frame_begin(void);
void disp_frame_dump(const uint32_t *xrgb, int w, int h);
void disp_poll_input(void);

/* vblank: show the display buffer. Returns 1 if handled. */
static int pr_skip = -1;                                       /* CON_NOPRSKIP: present every vblank */
static void gpu_vsync(uint32_t fbp, uint32_t fbw, int psm, int dbx, int dby, int w, int h) {
    gpu_flush();
    tc_frame++;
    { extern volatile int tex_fail[64]; extern volatile unsigned tex_fail_n; static unsigned seen; unsigned n = __atomic_load_n(&tex_fail_n, __ATOMIC_ACQUIRE);
      if (n != seen) { for (unsigned k = n - seen > 64 ? n - 64 : seen; k != n; k++) { int i = tex_fail[k % 64]; if (i >= 0 && i < TC_MAX && tce[i].used) tc_free(i); }
          seen = n; for (int k = 0; k < 24; k++) { int c0 = tc_count; tc_evict(); if (tc_count == c0) break; } } }
    if (pr_skip < 0) pr_skip = getenv("CON_NOPRSKIP") == NULL;
    /* The renderer behind (22 Dec, menus on the Vita): the queue to it is bounded by commands, and a menu frame has only ~155, so ~1 s of
       frames piled up in it. This frame was then dropped (CON_NOPACE=1: still): 29 frames a second drawn, 1.7 shown, each a second late.
       Now a present waits for the one before it (gq_pace), and with it the game, as on the PS2. */
    static int pace = -1; if (pace < 0) pace = getenv("CON_NOPACE") == NULL; extern uint64_t vs_t_now; extern unsigned gq_dropped;
    if (!pace && gq_presents_in_flight() > 1) { gq_dropped++; disp_poll_input(); return; }
    int dump = disp_frame_begin();
    int cls = (psm == 2 || psm == 0xa) ? 16 : 32;
    int found = -1;
    for (int i = 0; i < NRT; i++) if (rtv[i].used && rtv[i].fbp == fbp && rtv[i].fbw == fbw && rtv[i].cls == cls) { found = i; break; }
    if (found >= 0 && dbx + w <= rtv[found].aw && dby + h <= rtv[found].ah) {
        rt_up_pending(found);
        /* nothing drawn into or uploaded to the shown target since the last present of this same rectangle: the screen already shows it.
           The game draws a frame every ~3 vblanks; re-presenting it cost the render thread ~8 ms each in Vita3K. */
        static unsigned long long pr_work = ~0ull; static int pr_key[5];
        int key[5] = {found, dbx, dby, w, h};
        { static int pl = -1; static unsigned np, nw, nk, nsk, nsmall; if (pl < 0) pl = getenv("CON_PRLOG") != NULL;
          if (pl) { int same = !memcmp(key, pr_key, sizeof key); if (gq_rtgen[found] == pr_work && same) nsk++; else { np++; if (!same) nk++; else { nw++; if (gq_rtgen[found] - pr_work < 20) nsmall++; } }
            if (np + nsk >= 300) { fprintf(stderr, "[prlog] presents %u (target changed %u, same target with new work %u, of which <20 cmds %u), skipped %u\n", np, nk, nw, nsmall, nsk); np = nw = nk = nsk = nsmall = 0; } } }
        if (!dump && pr_skip && gq_rtgen[found] == pr_work && !memcmp(key, pr_key, sizeof key)) { disp_poll_input(); return; }
        pr_work = gq_rtgen[found]; memcpy(pr_key, key, sizeof key);
        {   /* CON_FRAMEPROF: per presented frame, its length in vblanks and each thread's busy time over it */
            static int fp = -1; if (fp < 0) fp = getenv("CON_FRAMEPROF") != NULL;
            if (fp) {
                extern unsigned long long hw_frames; extern uint64_t k_idle_ns, gsw_idle_ns, dj_busy_ns, dj_span_last, k_now_ns(void); uint64_t gq_render_idle_ns(void);
                static unsigned long long f0, rep0; static uint64_t t0, ei0, gi0, ri0, db0;
                static double acc[5][6]; static unsigned cnt[5];
                uint64_t t = k_now_ns(), ei = k_idle_ns, gi = gsw_idle_ns, ri = gq_render_idle_ns(), db = dj_busy_ns;
                if (t0) {
                    int b = (int)(hw_frames - f0); if (b > 4) b = 4; if (b < 0) b = 0;
                    double dt = (t - t0) / 1e6;
                    acc[b][0] += dt - (ei - ei0) / 1e6; acc[b][1] += (db - db0) / 1e6; acc[b][2] += dj_span_last / 1e6;
                    acc[b][3] += dt - (gi - gi0) / 1e6; acc[b][4] += dt - (ri - ri0) / 1e6; acc[b][5] += dt; cnt[b]++;
                }
                f0 = hw_frames; t0 = t; ei0 = ei; gi0 = gi; ri0 = ri; db0 = db;
                if (hw_frames - rep0 >= 300) {
                    rep0 = hw_frames;
                    fprintf(stderr, "[frameprof] frames by vblanks: ms per frame busy (EE, draw thread, draw span, GS worker, render) / frame length\n");
                    for (int k = 1; k < 5; k++) if (cnt[k]) fprintf(stderr, "[frameprof]   %d%s vblanks: %u frames; EE %.1f, draw %.1f, span %.1f, GS %.1f, render %.1f / %.1f\n", k, k == 4 ? "+" : "", cnt[k],
                        acc[k][0] / cnt[k], acc[k][1] / cnt[k], acc[k][2] / cnt[k], acc[k][3] / cnt[k], acc[k][4] / cnt[k], acc[k][5] / cnt[k]);
                    memset(acc, 0, sizeof acc); memset(cnt, 0, sizeof cnt);
                }
            }
        }
        if (pace) gq_pace();
        GCmd c = {C_PRESENT}; c.id = found; c.x = dbx; c.y = dby; c.w = w; c.h = h; c.vofs = vs_t_now;
        volatile int done = 0;
        uint32_t *px = NULL;
        if (dump) { px = gq_pxalloc((size_t)w * h * 4); c.px = px; c.done = &done; }
        gq_push(&c);
        if (dump) {
            gq_wait(&done);
            for (int i = 0; i < w * h; i++) { uint32_t v = px[i]; px[i] = ((v & 255) << 16) | (v & 0xff00) | ((v >> 16) & 255); }
            disp_frame_dump(px, w, h);
            gq_pxfree(px);
        }
    } else {
        /* a static screen (boot logo, loading): reconverting it every vblank starved the EE on the Vita */
        static unsigned long long pix_gen = ~0ull; static uint32_t pix_key[7];
        uint32_t key[7] = {fbp, fbw, (uint32_t)psm, (uint32_t)dbx, (uint32_t)dby, (uint32_t)w, (uint32_t)h};
        if (!dump && gs_writes == pix_gen && !memcmp(key, pix_key, sizeof key)) { disp_poll_input(); return; }
        pix_gen = gs_writes; memcpy(pix_key, key, sizeof key);
        uint32_t b0, b1;
        blk_range(cls == 16 ? CT16 : CT32, fbp, fbw, dbx, dby, dbx + w - 1, dby + h - 1, &b0, &b1);
        gpu_vram_need(b0, b1);
        uint32_t *px = gq_pxalloc((size_t)w * h * 4);
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++) {
                uint32_t c = px_rd(cls == 16 ? psm : psm == 1 ? CT24 : CT32, fbp, fbw, dbx + x, dby + y), o;
                if (cls == 16) o = ((c & 31) << 19) | (((c >> 5) & 31) << 11) | (((c >> 10) & 31) << 3);
                else o = ((c & 255) << 16) | (c & 0xff00) | ((c >> 16) & 255);
                out_px[y * w + x] = o;
                px[y * w + x] = ((o >> 16) & 255) | (o & 0xff00) | ((o & 255) << 16) | 0xff000000u;
            }
        if (dump) disp_frame_dump(out_px, w, h);
        if (pace) gq_pace();
        GCmd c = {C_PRESENT_PIX}; c.w = w; c.h = h; c.px = px; c.vofs = vs_t_now;
        gq_push(&c);
    }
    disp_poll_input();
    if (gpu_log && tc_frame % 300 == 0)
        fprintf(stderr, "[gpu] frame %llu: prims %llu flushes %llu tex decodes %llu (%llu texels) hash saves %llu cache %d entries %zu texels readbacks %llu shadow copies %llu writebacks %llu snapshots %llu\n",
                tc_frame, n_prims_gpu, n_flushes, n_decodes, n_decoded_texels, n_hash_saves, tc_count, tc_texels, n_readbacks, n_shcopies, n_shback, n_gsnaps);
}

/* a model mesh (hle_mesh.c: VU1 programs 0210 / 0220 / 0230): its inputs into the batch, the vertex shader does the rest */
void gs_mesh_flush(void) { if (bn && bmesh) gpu_flush(); }     /* the batch must not outlive its meshes (hle_mesh.c) */
void gs_mark(volatile int *done) { GCmd c = {C_MARK}; c.done = done; gq_push(&c); }      /* set when the renderer is past all before it */
static int mref_want(void) {                                  /* CON_NOMESHREF=1: copy through the ring; CON_MESHREF_TOGGLE=1: off in every other 10 s */
#ifdef CON_GXM
    static int on = -1, tog; if (on < 0) { on = !getenv("CON_NOMESHREF"); tog = getenv("CON_MESHREF_TOGGLE") != NULL; }
    return on && !(tog && (k_now_ns() / 10000000000ull) % 2 == 0);
#else
    return 0;
#endif
}
static int two_want(void) {
#ifdef CON_GXM
    static int tg; extern unsigned long long hw_frames;
    if (two_on < 0) { two_on = getenv("CON_NOTWO") == NULL; tg = two_on && getenv("CON_TWO_TOGGLE") != NULL; }
    if (tg) two_on = (int)((hw_frames / 1200) & 1) == 0;
    return two_on;
#else
    return 0;
#endif
}
/* n quadwords equal? */
static inline int eq_q(const void *a, const void *b, int n) {
#ifdef __ARM_NEON
    const uint32_t *x = a, *y = b;
    for (; n >= 4; n -= 4, x += 16, y += 16) {
        uint32x4_t d = vorrq_u32(vorrq_u32(veorq_u32(vld1q_u32(x), vld1q_u32(y)), veorq_u32(vld1q_u32(x + 4), vld1q_u32(y + 4))),
                                 vorrq_u32(veorq_u32(vld1q_u32(x + 8), vld1q_u32(y + 8)), veorq_u32(vld1q_u32(x + 12), vld1q_u32(y + 12))));
        uint32x2_t h = vorr_u32(vget_low_u32(d), vget_high_u32(d)); if (vget_lane_u64(vreinterpret_u64_u32(h), 0)) return 0;
    }
    for (; n > 0; n--, x += 4, y += 4) { uint32x4_t d = veorq_u32(vld1q_u32(x), vld1q_u32(y));
        uint32x2_t h = vorr_u32(vget_low_u32(d), vget_high_u32(d)); if (vget_lane_u64(vreinterpret_u64_u32(h), 0)) return 0; }
    return 1;
#else
    return !memcmp(a, b, (size_t)n * 16);
#endif
}
static uint32_t pal_h[MESH_PAL];                              /* a key per matrix of the batch's palette: most differ here already */
static inline uint32_t mat_key(const float *m) { const uint32_t *w = (const uint32_t *)m; uint32_t h = w[0] ^ (w[5] << 7 | w[5] >> 25) ^ w[12]; return (h ^ (h << 13 | h >> 19)) + w[13] * 5 + w[14] * 9; }
static void uv2_add(const MeshE *e) {                         /* the second texture's bounds, as after "placed" */
    int fu = bs2.wms == 0 && e->tu >= bs2.tw << 4, fv = bs2.wmt == 0 && e->tv >= bs2.th << 4;
    for (int a = 0; a < 2; a++) {
        int size = (a ? bs2.th : bs2.tw) << 4, mn = a ? e->vn : e->un, mx = a ? e->vx : e->ux, mode = a ? bs2.wmt : bs2.wms;
        if (a ? fv : fu) { if (a) b2full_v = 1; else b2full_u = 1; mn = mx = 0; }
        if (mode == 0) { if (mn >= size) { int k = mn / size; mn -= k * size; mx -= k * size; } if (mx > size) { if (a) b2full_v = 1; else b2full_u = 1; } }
        else if (mx > size - 16) mx = size - 16;
        float lo = (float)mn * (1.0f / 16), hi = (float)mx * (1.0f / 16);
        if (a) { if (lo < b2v0) b2v0 = lo; if (hi > b2v1) b2v1 = hi; } else { if (lo < b2u0) b2u0 = lo; if (hi > b2u1) b2u1 = hi; }
    }
}
/* is this record the second pass over the pending batch's last mesh? then it needs no draw of its own (PRIM is written, D not derived) */
static float cur_lt[LT_N][4] __attribute__((aligned(16))); static uint32_t cur_ver, b_ltver;   /* the lights of the last record that had them; the version the batch's are known equal to */
static int two_second(const MeshE *e, int rpl, const float *env, const float (*rm)[16]) { WS(37);
    const MeshRef *f = bt_f;
    if (f->e != e || rpl != bplit || env[0] != 0 || (!btwo && bn != MESH_UV + 1)) return 0;
    if (b_ltver != cur_ver) { if (!eq_q(cur_lt, bmu->lt, sizeof bmu->lt / 16)) return 0; b_ltver = cur_ver; }
    for (uint32_t k = 0; k < e->nb; k++) if (!eq_q(bmu->m[f->map[k]], rm[k], 4)) return 0;
    if (!(btwo && bt_rg == st_gen - pr_gen && bt_rt == rt_gen && bt_prim == (uint32_t)prim && !memcmp(bt_env, env, 16))) {
        if (d_gen != st_gen) { setup_draw(); d_gen = st_gen; }
        if (!D.fst || !D.iip || D.fge) return 0;
        const Ctx *c = &ctx[(((prmodecont & 1) ? prim : prmode) >> 9) & 1];
        float a[3] = {2048.5f - (int)F(c->xyoffset, 0, 16) * (1.0f / 16), 2048.5f - (int)F(c->xyoffset, 32, 16) * (1.0f / 16), D.zpsm == Z32 ? 1.0f / 4294967295.0f : D.zpsm == Z24 ? 1.0f / 16777215.0f : 1.0f / 65535.0f};
        if (memcmp(a, bmu->a, sizeof a)) return 0;
        const RT *cr = &rtv[bs.d.rt];                         /* the first pass has made the target large enough */
        gpu_state(3, &cs, cr->uw < D.sx1 + 1 ? cr->uw : D.sx1 + 1, cr->uh < D.sy1 + 1 ? cr->uh : D.sy1 + 1); n_states++;
        rt_up_pending(cs.d.rt);
        ps_st = st_gen; ps_rt = rt_gen; ps_kind = 2; ps_same = 0;
        if (!bn) return 0;                                    /* deriving it flushed the batch */
        if (btwo) { if (memcmp(&cs, &bs2, sizeof cs) || memcmp(bt_env, env, 16)) return 0; }
        else {
            const GDraw *p = &bs.d, *q = &cs.d;
            if (cs.skip || !bs.tcache || !cs.tcache || bs.pass2 || cs.pass2 || p->key != TWO_K1 || q->key != TWO_K2) return 0;
            if (p->blend || !q->blend || q->beq != GE_ADD || q->bsrc != GB_ONE || q->bdst != GB_SA) return 0;
            if (p->rt != q->rt || p->prim != q->prim || p->cmask != 15 || q->cmask != 15 || memcmp(p->sc, q->sc, sizeof p->sc)) return 0;
            if (!p->ztest || !q->ztest || p->zfunc != GZ_GEQUAL || q->zfunc != GZ_GEQUAL || !p->zwrite || !q->zwrite) return 0;
            bs2 = cs; memcpy(bt_env, env, 16); btwo = 1; b2u0 = b2v0 = 1e30f; b2u1 = b2v1 = -1e30f; b2full_u = b2full_v = 0;
        }
        bt_rg = st_gen - pr_gen; bt_rt = rt_gen; bt_prim = (uint32_t)prim;
    }
    uv2_add(e); bt_open = 0; two_p++; gmw_n++;
    gs_prims += e->ni / 3; n_prims_gpu += e->ni / 3;
    return 1;
}
/* a mesh whose box reaches the eye plane (23 Dec: the shader drops its triangles that do): 0 if nothing of it can be on the screen. Every
   bone's box wholly beyond one side of the scissor, by the plane through the eye, or behind the eye or the far plane */
static int mesh_eye(const MeshE *e, const float (*rm)[16], const float s[4]) {
    int out = 63;
    for (int g = 0; g < e->nb && out; g++) {
        const float *M = rm[g], *c = e->c[g], *x = e->e[g]; int o = 0;
        for (int p = 0; p < 6; p++) {                        /* f = a point's x - s w (y, z, w): its largest value over the box, and below 0 it is out */
            int j = p < 2 ? 0 : p < 4 ? 1 : p - 2; float k = p < 4 ? s[p] : 0, sg = p == 1 || p == 3 ? -1.0f : 1.0f;
            float f = M[12 + j] - k * M[15], r = 0; for (int i = 0; i < 3; i++) { float a = M[4 * i + j] - k * M[4 * i + 3]; f += a * c[i]; r += fabsf(a * x[i]); }
            if (f * sg + r < 0) o |= 1 << p; }
        out &= o; }
    return !out;
}
/* the screen box of a mesh record the DMA thread left without one: gm_box_iv's bound, x and y only, from the record's matrices.
   Returns 0 when the box reaches the eye plane (no box then), 2 when it lies beyond the far plane */
static int mesh_bb_(const MeshE *e, const float (*rm)[16], float bb[4]) {
    float x0 = 1e30f, y0 = 1e30f, x1 = -1e30f, y1 = -1e30f; int far = 1;
    for (int g = 0; g < e->nb; g++) {
        const float *M = rm[g], *c = e->c[g], *x = e->e[g]; float o[4], R[4];
        for (int j = 0; j < 4; j++) { o[j] = M[12 + j] + M[j] * c[0] + M[4 + j] * c[1] + M[8 + j] * c[2]; R[j] = fabsf(M[j] * x[0]) + fabsf(M[4 + j] * x[1]) + fabsf(M[8 + j] * x[2]); }
        if (!(o[3] - R[3] > 0)) return 0; if (!(o[2] + R[2] < 0)) far = 0;
        float il = 1.0f / (o[3] - R[3]), ih = 1.0f / (o[3] + R[3]), lx = o[0] - R[0], hx = o[0] + R[0], ly = o[1] - R[1], hy = o[1] + R[1];
        float a = lx * il, b = lx * ih; if (a > b) a = b; if (a < x0) x0 = a;
        a = hx * il; b = hx * ih; if (a < b) a = b; if (a > x1) x1 = a;
        a = ly * il; b = ly * ih; if (a > b) a = b; if (a < y0) y0 = a;
        a = hy * il; b = hy * ih; if (a < b) a = b; if (a > y1) y1 = a;
    }
    bb[0] = x0 - 1; bb[1] = y0 - 1; bb[2] = x1 + 1; bb[3] = y1 + 1;
    for (int k = 0; k < 4; k++) bb[k] = !(bb[k] >= -8192) ? -8192 : bb[k] > 8192 ? 8192 : bb[k];
    return 1 + far;
}
#ifdef __ARM_NEON
/* the same with the four divisions as one reciprocal (two steps: within 1e-6, the box has a pixel to spare) */
static int mesh_bb(const MeshE *e, const float (*rm)[16], float bb[4]) {
    float32x2_t mn = vdup_n_f32(1e30f), mx = vdup_n_f32(-1e30f), wl = mn, zh = mx;
    for (int g = 0; g < e->nb; g++) {
        const float *M = rm[g]; float32x4_t c = vld1q_f32(e->c[g]), x = vld1q_f32(e->e[g]), m0 = vld1q_f32(M), m1 = vld1q_f32(M + 4), m2 = vld1q_f32(M + 8);
        float32x4_t o = vmlaq_lane_f32(vmlaq_lane_f32(vmlaq_lane_f32(vld1q_f32(M + 12), m0, vget_low_f32(c), 0), m1, vget_low_f32(c), 1), m2, vget_high_f32(c), 0);
        float32x4_t R = vaddq_f32(vaddq_f32(vabsq_f32(vmulq_lane_f32(m0, vget_low_f32(x), 0)), vabsq_f32(vmulq_lane_f32(m1, vget_low_f32(x), 1))), vabsq_f32(vmulq_lane_f32(m2, vget_high_f32(x), 0)));
        float32x4_t lo = vsubq_f32(o, R), hi = vaddq_f32(o, R);
        float32x2_t w = vzip_f32(vget_high_f32(lo), vget_high_f32(hi)).val[1], r = vrecpe_f32(w);      /* 1 / (w - R), 1 / (w + R) */
        wl = vmin_f32(wl, w); zh = vmax_f32(zh, vget_high_f32(hi));                                     /* the least w (both lanes hold ends of w); the largest z */
        r = vmul_f32(vrecps_f32(w, r), r); r = vmul_f32(vrecps_f32(w, r), r);
        float32x2_t a = vmul_lane_f32(vget_low_f32(lo), r, 0), b = vmul_lane_f32(vget_low_f32(lo), r, 1), p = vmul_lane_f32(vget_low_f32(hi), r, 0), q = vmul_lane_f32(vget_low_f32(hi), r, 1);
        mn = vmin_f32(mn, vmin_f32(a, b)); mx = vmax_f32(mx, vmax_f32(p, q));
    }
    float32x4_t v = vcombine_f32(vsub_f32(mn, vdup_n_f32(1)), vadd_f32(mx, vdup_n_f32(1))), L = vdupq_n_f32(8192);
    vst1q_f32(bb, vmaxq_f32(vminq_f32(v, L), vnegq_f32(L)));
    float t[2]; vst1_f32(t, vzip_f32(wl, zh).val[0]); int ret = !(t[0] > 0) ? 0 : t[1] < 0 ? 2 : 1;
    static int ck = -1; if (ck < 0) ck = getenv("CON_BBCHECK") != NULL;      /* against the plain one */
    if (ck) { static unsigned long n, bad; float z[4]; int d = mesh_bb_(e, rm, z) != ret; if (ret) for (int k = 0; k < 4; k++) d |= !(fabsf(z[k] - bb[k]) <= 0.25f + fabsf(z[k]) * 1e-4f); n++;
        if (d && bad++ < 10) fprintf(stderr, "[bbcheck] differs: %g %g %g %g, plain %g %g %g %g\n", bb[0], bb[1], bb[2], bb[3], z[0], z[1], z[2], z[3]);
        if (n % 200000 == 0) fprintf(stderr, "[bbcheck] %lu boxes, %lu differ\n", n, bad); }
    return ret;
}
#else
#define mesh_bb mesh_bb_
#endif
static void mesh_one(const MeshE *e, int pass, int rpl, const float *rb, const float *env, const float (*rm)[16], int nolim, uint64_t mt, uint64_t mf0);
/* The world comes as ~290 replayed pieces a frame, of ~7 meshes each that never change against each other (23 Dec). They were placed, tested
   and joined one by one here (~9 ms a frame on the Vita in the heavy places) and copied into the ring by the render thread, 3 MB a frame.
   Now a piece seen for the third time gets its runs of meshes (nothing between them, the same PRIM, at most 16 matrices) put together as
   one mesh each, in GPU memory, where they stay: one test, one draw, nothing to copy. A run is drawn whole when any of it may be on the
   screen. The store: ST_NS parts filled in turn; the next one is emptied when one is begun, and at most ST_FRAME bytes are written a frame,
   so the GPU is long done with what goes. Known by contents (PBat.ck), so a piece recorded again finds its runs.
   CON_STATIC=0: off; CON_STATIC_TOGGLE=1: off in every other 1200 vblanks; CON_STCHECK=1: compared with the meshes; CON_STATICMB: size */
#define ST_NS 10
#define ST_FRAME (256u << 10)
typedef struct { uint64_t ck; StSeg *s; uint32_t last; uint16_t ns; uint8_t part, uses; } StE;
static StE st_t[2048][4]; static uint32_t st_cur, st_gw, st_hw, st_bytes, st_fr; static int st_on = -1, st_tg, st_ck;
static unsigned long st_n[6];                              /* pieces: drawn by runs, not there yet, without a run; built, meshes in them, parts emptied */
static unsigned long st_okn, st_bad;
#ifdef CON_GXM
extern uint8_t *gx_stm, *gx_sth; extern uint32_t gx_stsz, gx_sthsz; void gx_mesh_copy(const MeshRef *f, uint32_t n, void *m, uint16_t *im);
static void st_empty(uint32_t p) { for (int i = 0; i < 2048; i++) for (int k = 0; k < 4; k++) if (st_t[i][k].s && st_t[i][k].part == p) memset(&st_t[i][k], 0, sizeof(StE)); st_n[5]++; }
/* the runs of piece b: put into s (its heads) and g (GPU memory); with g NULL only counted: bytes in *need */
static MeshRef st_ref[96];
static uint32_t st_make(const PBat *b, StSeg *s, uint8_t *g, uint32_t *need, uint32_t *nmesh) {
    uint32_t ns = 0, by = 0, nm = 0;
    for (uint32_t i = 0; i < b->n; ) {
        uint32_t kind = b->ent[i].a & 3; const MeshE *f = b->ent[i].p; if (!kind || !f->ni) { i++; continue; }
        uint8_t mi[MESH_MAXB]; uint32_t nb = 0, nv = 0, ni = 0, j = i, nr = 0; float lo[MESH_MAXB][3], hi[MESH_MAXB][3]; int un = 1 << 30, ux = -(1 << 30), vn_ = un, vx = ux, tu = 0, tv = 0;
        for (; j < b->n; j++) {
            const PEnt *x = &b->ent[j]; const MeshE *e = x->p; if ((x->a & 3) != kind) break;
            if (!e->ni) break;
            if (e->prim[0] != f->prim[0] || e->env[0] != f->env[0] || (kind == 2 && (e->prim[1] != f->prim[1] || e->env[1] != f->env[1])) || nv + e->nv >= 60000) break;
            const uint8_t *q = b->mi + (x->a >> 2); uint8_t map[MESH_MAXB] = {0}; uint32_t n0 = nb, k = 0;
            for (; k < e->nb; k++) { uint32_t z = 0; while (z < nb && mi[z] != q[k]) z++; if (z == nb) { if (nb == MESH_MAXB) break; mi[nb] = q[k]; for (int a = 0; a < 3; a++) lo[nb][a] = 1e30f, hi[nb][a] = -1e30f; nb++; } map[k] = (uint8_t)z; }
            if (k < e->nb) { nb = n0; break; }
            if (g) { MeshRef *r = &st_ref[nr]; r->e = e; r->base = nv; memcpy(r->map, map, sizeof map);
                for (k = 0; k < e->nb; k++) for (int a = 0; a < 3; a++) { float p = e->c[k][a] - e->e[k][a], w = e->c[k][a] + e->e[k][a]; if (p < lo[map[k]][a]) lo[map[k]][a] = p; if (w > hi[map[k]][a]) hi[map[k]][a] = w; } }
            nr++; nv += e->nv; ni += e->ni; if (e->un < un) un = e->un; if (e->ux > ux) ux = e->ux; if (e->vn < vn_) vn_ = e->vn; if (e->vx > vx) vx = e->vx; if (e->tu > tu) tu = e->tu; if (e->tv > tv) tv = e->tv;
        }
        uint32_t sz = (nv * (uint32_t)sizeof(MVtx) + ni * 2 + 63) & ~63u;
        if (g) {
            StSeg *o = &s[ns]; MeshE *e = &o->sm; memset(o, 0, sizeof *o); o->i0 = (uint16_t)i; o->i1 = (uint16_t)j; o->kind = (uint8_t)kind; memcpy(o->mi, mi, nb); o->contig = 1; for (uint32_t k = 1; k < nb; k++) if (mi[k] != mi[0] + k) o->contig = 0;
            e->ok = e->st = 1; memcpy(e->env, f->env, 2); memcpy(e->prim, f->prim, sizeof e->prim); e->nb = (uint16_t)nb; e->nv = nv; e->ni = ni; e->un = un; e->ux = ux; e->vn = vn_; e->vx = vx; e->tu = tu; e->tv = tv;
            for (uint32_t k = 0; k < nb; k++) { e->c[k][3] = 1; for (int a = 0; a < 3; a++) { if (lo[k][a] > hi[k][a]) continue; float c = (lo[k][a] + hi[k][a]) * 0.5f, x = (hi[k][a] - lo[k][a]) * 0.5f; e->c[k][a] = c; e->e[k][a] = x + (fabsf(c) + x) * 1e-6f; } }
            e->v = (MVtx *)(void *)(g + by); e->ix = (uint16_t *)(void *)(e->v + nv); gx_mesh_copy(st_ref, nr, e->v, e->ix); }
        ns++; by += sz; nm += nr; i = j; }
    *need = by; if (nmesh) *nmesh = nm; return ns;
}
static void st_check(const PBat *b, const StE *t) {          /* the kept runs against the meshes, vertex by vertex */
    int good = 1; const float eps = 1e-3f;
    for (uint32_t r = 0; r < t->ns; r++) { const StSeg *s = &t->s[r]; const MeshE *g = &s->sm; uint32_t nv = 0, ni = 0;
        for (uint32_t i = s->i0; i < s->i1; i++) { const PEnt *x = &b->ent[i]; const MeshE *e = x->p; const uint8_t *q = b->mi + (x->a >> 2); if ((x->a & 3) != s->kind || e->prim[0] != g->prim[0]) { good = 0; break; }
            for (uint32_t k = 0; k < e->nv; k++) { MVtx o = e->v[k], w = g->v[nv + k]; if (memcmp(&o, &w, 24)) good = 0;
                for (int z = 0; z < 4; z++) { int m = o.b[z], y = w.b[z]; if (y >= g->nb || (o.w[z] && s->mi[y] != q[m])) { good = 0; continue; } if (!o.w[z]) continue;
                    for (int a = 0; a < 3; a++) if (fabsf(o.p[a] * (1.0f / 16) + (a < 2 ? o.p3 : 0) - g->c[y][a]) > g->e[y][a] + eps * (1 + fabsf(g->c[y][a]))) good = 0; } }
            for (uint32_t k = 0; k < e->ni; k++) if (g->ix[ni + k] != e->ix[k] + nv) good = 0;
            nv += e->nv; ni += e->ni; }
        if (nv != g->nv || ni != g->ni) good = 0; }
    if (good) st_okn++; else if (st_bad++ < 5) fprintf(stderr, "[static] piece %llx: its runs are not its meshes\n", (unsigned long long)b->ck);
}
const StSeg *st_get(const PBat *b, uint32_t *ns) {
    if (st_on < 0) { const char *x = getenv("CON_STATIC"); st_on = gx_stm && mref_want() && !(x && x[0] == '0'); st_tg = st_on && getenv("CON_STATIC_TOGGLE") != NULL; st_ck = getenv("CON_STCHECK") != NULL; }
    if (st_tg) { extern unsigned long long hw_frames; int on = (hw_frames / 1200) % 2 == 0; if (on != st_on) { st_on = on; fprintf(stderr, "[c9] %s at vblank %llu\n", on ? "on" : "off", hw_frames); } }
    if (!st_on || !b->ck) return NULL;
    StE *w = st_t[(uint32_t)(b->ck >> 20) & 2047], *t = NULL; for (int k = 0; k < 4; k++) if (w[k].ck == b->ck) { t = &w[k]; break; }
    if (!t) { t = w; for (int k = 0; k < 4; k++) { if (!w[k].ck) { t = &w[k]; break; } if ((uint32_t)tc_frame - w[k].last > (uint32_t)tc_frame - t->last) t = &w[k]; }
        memset(t, 0, sizeof *t); t->ck = b->ck; }
    t->last = (uint32_t)tc_frame;
    if (!t->s) {
        if (t->uses < 255) t->uses++; st_n[1]++;
        if (t->uses < 3 || t->uses == 255) return NULL;       /* 255: it has no run, or too large a one */
        if (st_fr != (uint32_t)tc_frame) { st_fr = (uint32_t)tc_frame; st_bytes = 0; }
        uint32_t need, nm, n = st_make(b, NULL, NULL, &need, &nm), hs = (n * (uint32_t)sizeof(StSeg) + 63) & ~63u, gp = gx_stsz / ST_NS & ~4095u, hp = gx_sthsz / ST_NS & ~4095u;
        if (!n || need > gp / 4 || hs > hp / 4) { t->uses = 254; return NULL; }
        if (st_bytes && st_bytes + need > ST_FRAME) { t->uses--; return NULL; }
        if (st_gw + need > gp || st_hw + hs > hp) { st_cur = (st_cur + 1) % ST_NS; st_gw = st_hw = 0; st_empty((st_cur + 1) % ST_NS); }
        t->s = (StSeg *)(void *)(gx_sth + st_cur * hp + st_hw); t->part = (uint8_t)st_cur; t->ns = (uint16_t)st_make(b, t->s, gx_stm + st_cur * gp + st_gw, &need, NULL);
        st_gw += need; st_hw += hs; st_bytes += need; st_n[3]++; st_n[4] += nm;
    }
    st_n[0]++; if (st_ck) st_check(b, t);
    *ns = t->ns; return t->s;
}
static void st_stats(void) { if (st_on < 0) return;
    fprintf(stderr, "  [static] %s: %lu pieces drawn by their runs, %lu not; %lu built (%lu meshes), part %u of %d, %u KB in it, %lu emptied so far", st_on ? "on" : "off", st_n[0], st_n[1], st_n[3], st_n[4], st_cur, ST_NS, st_gw >> 10, st_n[5]);
    if (st_ck) fprintf(stderr, "; check: %lu right, %lu wrong", st_okn, st_bad); fprintf(stderr, "\n"); memset(st_n, 0, 5 * sizeof st_n[0]); }
#else
const StSeg *st_get(const PBat *b, uint32_t *ns) { (void)b; (void)ns; return NULL; }
static void st_stats(void) { }
#endif
void gs_mesh_lights(const void *lt);
void gs_mesh_gpu(const void *rec) {
    const MeshRec *r = rec; const MeshE *e = r->e;
    if (mst_on < 0) { mst_on = getenv("CON_MESHSTAT") != NULL; mst_sig = 14695981039346656037ull; }
    uint64_t mt = mst_on > 0 ? k_now_ns() : 0, mf0 = mst_on > 0 ? gph_ns[2] : 0;
    if (r->plit & 4) { static unsigned long n, bad; n++; if (memcmp(cur_lt, r->lt, sizeof cur_lt)) bad++;
        if (n % 100000 == 0) fprintf(stderr, "[ltcheck] %lu records whose lights would be left out: %lu differ from the kept ones\n", n, bad); }
    else if (!(r->plit & MR_SAMELT)) gs_mesh_lights(r->lt);
    mesh_one(e, r->pass, r->plit & 1, r->bb, r->env, MR_M(r), r->plit & MR_NOLIM, mt, mf0);
}
void gs_mesh_lights(const void *lt) { memcpy(cur_lt, lt, sizeof cur_lt); cur_ver++; }
void gs_mesh_one(const MeshE *e, int pass, int pl, const float *env, const float (*rm)[16], int nolim) {   /* a mesh of a replayed piece (gif.c gsw_piece) */
    static const float nobb[4] = {__builtin_nanf(""), 0, 0, 0};
    mesh_one(e, pass, pl, nobb, env, rm, nolim, mst_on > 0 ? k_now_ns() : 0, mst_on > 0 ? gph_ns[2] : 0);
}
/* a patch of water (hle_water.c): the mesh, clip pass or not, the matrix. Its colour is RGBAQ's, as the light all around */
unsigned long gs_wat_seen;                                    /* (in the report) */
void gs_water(const void *rec) { unsigned long long p0 = gs_prims;
    static const float e0[4] = {0, 0, 0, 1.0f / 16}; static float lt[LT_N][4] __attribute__((aligned(16))), kept[LT_N][4] __attribute__((aligned(16)));
    const uint32_t *r = rec; const MeshE *e = (const MeshE *)(uintptr_t)r[0]; float m[1][16] __attribute__((aligned(16))); memcpy(m, r + 4, 64);
    for (int k = 0; k < 4; k++) lt[0][k] = (float)(rgba >> 8 * k & 255);
    memcpy(kept, cur_lt, sizeof kept); gs_mesh_lights(lt);
    gs_mesh_one(e, 0, 0, e0, (const float (*)[16])m, (int)r[1]);
    gs_wat_seen += gs_prims != p0;
    gs_mesh_lights(kept);                                     /* (the next records may say: the same lights as before) */
}
static void mesh_one(const MeshE *e, int pass, int rpl, const float *rb, const float *env, const float (*rm)[16], int nolim, uint64_t mt, uint64_t mf0) {
    gs_write(0x00, e->prim[pass]); gs_tag_start(); vn = 0;
    if (!e->ni) return;
    if (bn && bmesh && bref && bt_open && two_want()) { if (two_second(e, rpl, env, rm)) return; }
    if (btwo && bt_open) gpu_flush();
    WSL(42); 
    if (dm_rg == st_gen - pr_gen && dm_prim == (uint32_t)prim) {   /* only PRIM went back and forth since: D and cs still hold */
        if (d_gen == dm_gen) d_gen = st_gen;
        if (ps_st == cm_st && ps_kind == 2 && cm_rg == dm_rg && cm_prim == dm_prim && cm_rt == rt_gen && ps_rt == rt_gen) ps_st = cm_st = st_gen;
    }
    if (d_gen != st_gen) { setup_draw(); d_gen = st_gen; }
    dm_gen = d_gen; dm_rg = st_gen - pr_gen; dm_prim = (uint32_t)prim;
    if (!D.fst || !D.iip || D.fge) { ONCE("[gpumesh] PRMODE overrides the mesh's PRIM: not drawn\n"); return; }
    Ctx *c = &ctx[(((prmodecont & 1) ? prim : prmode) >> 9) & 1];
    int offx = (int)F(c->xyoffset, 0, 16), offy = (int)F(c->xyoffset, 32, 16);
    float bb_[4];
    if (rb[0] != rb[0]) { int k = mesh_bb(e, rm, bb_); rb = bb_;
        if (k == 2) { gmw_far++; return; }                    /* wholly beyond the far plane */
        if (!k) { float sc[4] = {D.sx0 + offx * (1.0f / 16) - 2049, D.sx1 + offx * (1.0f / 16) - 2046, D.sy0 + offy * (1.0f / 16) - 2049, D.sy1 + offy * (1.0f / 16) - 2046};
            if (!mesh_eye(e, rm, sc)) { gmw_far++; return; } gmw_eye++; bb_[0] = bb_[1] = -2048; bb_[2] = bb_[3] = 2047; } }
    int x0 = (int)((rb[0] + 2048) * 16) - offx, y0 = (int)((rb[1] + 2048) * 16) - offy, x1 = (int)((rb[2] + 2048) * 16) - offx, y1 = (int)((rb[3] + 2048) * 16) - offy;
    if (x1 < D.sx0 * 16 || y1 < D.sy0 * 16 || x0 > D.sx1 * 16 + 16 || y0 > D.sy1 * 16 + 16) { gmw_off++; return; }
    MST(0);
    WSL(43); 
    float ua[4], zinv = D.zpsm == Z32 ? 1.0f / 4294967295.0f : D.zpsm == Z24 ? 1.0f / 16777215.0f : 1.0f / 65535.0f;
    ua[0] = 2048.5f - offx * (1.0f / 16); ua[1] = 2048.5f - offy * (1.0f / 16); ua[2] = zinv; ua[3] = nolim ? 30000.0f : 1000.0f;
    uint32_t mh[MESH_MAXB]; for (int k = 0; k < e->nb; k++) mh[k] = mat_key(rm[k]);
    if (bn && bmesh && (bst || e->st)) gpu_flush();
    uint32_t need = e->nv > e->ni ? e->nv : e->ni; GVtx *vb; uint16_t *ib;
    uint8_t map[MESH_MAXB] = {0}; uint32_t pn = 0; WSL(44); 
    for (int again = 0; ; again = 1) {                        /* the mesh's matrices in the batch's palette */
        pn = bn && bmesh ? pal_n : 0;
        if (pn) {
            int ltd = 0;
            if (bplit != rpl || !eq_q(ua, bmu->a, 1) || !eq_q(env, bmu->env, 1) || (b_ltver != cur_ver && (ltd = !eq_q(cur_lt, bmu->lt, sizeof bmu->lt / 16)))) {
                int de = memcmp(env, bmu->env, sizeof bmu->env) != 0, dl = ltd;
                mf_split += bplit != rpl; mf_a += memcmp(ua, bmu->a, sizeof ua) != 0; mf_env += de; mf_lt += dl; mf_both += de && dl;
                gpu_flush(); continue; }
            b_ltver = cur_ver;
        }
        uint32_t k = 0, nw = pn;
        for (; k < e->nb; k++) {
            uint32_t j = pn; while (j-- > 0) if (pal_h[j] == mh[k] && eq_q(bmu->m[j], rm[k], 4)) break;
            if (j == (uint32_t)-1) { if (nw == MESH_PAL) break; j = nw++; }
            map[k] = (uint8_t)j;
        }
        if (bn && (k < e->nb || (pn && bref ? bmv : bn) + e->nv >= 60000 || !gq_reserve(bn, bi, pn && bref ? 1 : need, &vb, &ib))) { gpu_flush(); continue; }
        break;
    }
    MST(1);
    WSL(45); 
    want_mesh = 1; int ok = prim_state(3, x0 < 0 ? 0 : x0, y0 < 0 ? 0 : y0, x1, y1); want_mesh = 0;
    cm_st = ps_st; cm_rt = ps_rt; cm_rg = dm_rg; cm_prim = dm_prim;
    MST(2);
    if (!ok) return;
    WSL(46); 
    if (!bn) {                                                /* a new batch: prim_state may just have flushed the one the map is for */
        for (int k = 0; k < e->nb; k++) map[k] = (uint8_t)k;
        pn = 0; bref = mref_want(); bmu = (MeshU *)batch_room(MESH_UV + (bref ? 1 : e->nv)); memcpy(bmu->a, ua, sizeof ua); memcpy(bmu->env, env, sizeof bmu->env); memcpy(bmu->lt, cur_lt, sizeof bmu->lt); b_ltver = cur_ver; bn = MESH_UV; pal_n = 0; bplit = rpl; bst = e->st ? e : NULL;
    }
    for (int k = 0; k < e->nb; k++) if (map[k] >= pal_n) { memcpy(bmu->m[map[k]], rm[k], 64); pal_h[map[k]] = mh[k]; pal_n = map[k] + 1u; }
    if (bref) {
        MeshRef *f = (MeshRef *)batch_room(1); f->e = e; f->base = bmv; memcpy(f->map, map, sizeof f->map); bt_f = f; bt_open = 1;
        if (mst_on > 0) { uint64_t q[4] = {(uint64_t)(uintptr_t)e, f->base, 0, 0}; memcpy(q + 2, map, 16); mst_sig = mst_h(mst_sig, q, sizeof q); mst_nr++;
            int first; mst_seen(1, (uint64_t)(uintptr_t)e, &first); if (first) { mst_c[20]++; mst_by[3] += e->nv * 32 + e->ni * 2; } }
        bn++; bmv += e->nv; bmi += e->ni; gmw_n++;
        goto placed;
    }
    MVtx *o = (MVtx *)batch_room(e->nv); uint16_t *ix = idx_room(e->ni);
    memcpy(o, e->v, e->nv * sizeof(MVtx));
    uint32_t nv = e->nv;
    if (e->nb == 1) { if (map[0]) for (uint32_t k = 0; k < nv; k++) o[k].b[0] = map[0]; }
    else {
        int ident = 1;
        for (uint32_t k = 0; k < e->nb; k++) if (map[k] != k) { ident = 0; break; }
        if (!ident) {
#ifdef __ARM_NEON
            /* 4 vertices at a time: each b[4] sits at the same offset of its 32-byte MVtx; the map is at
               most 16 entries, so two 8-byte NEON tables cover it (vtbx keeps the lane when out of range) */
            uint8x8_t t0 = vld1_u8(map), t1 = vld1_u8(map + 8), eight = vdup_n_u8(8), z = vdup_n_u8(0);
            uint32_t k = 0;
            for (; k + 4 <= nv; k += 4) {
                uint32_t w[4]; 
                memcpy(&w[0], o[k].b, 4); memcpy(&w[1], o[k + 1].b, 4); memcpy(&w[2], o[k + 2].b, 4); memcpy(&w[3], o[k + 3].b, 4);
                uint8x16_t B = vld1q_u8((const uint8_t *)w);
                uint8x8_t i0 = vget_low_u8(B), i1 = vget_high_u8(B);
                uint8x8_t r0 = vtbx1_u8(vtbx1_u8(z, t0, i0), t1, vsub_u8(i0, eight));
                uint8x8_t r1 = vtbx1_u8(vtbx1_u8(z, t0, i1), t1, vsub_u8(i1, eight));
                vst1_u8((uint8_t *)w, r0); vst1_u8((uint8_t *)w + 8, r1);
                memcpy(o[k].b, &w[0], 4); memcpy(o[k + 1].b, &w[1], 4); memcpy(o[k + 2].b, &w[2], 4); memcpy(o[k + 3].b, &w[3], 4);
            }
            for (; k < nv; k++) { uint8_t *b = o[k].b; b[0] = map[b[0]]; b[1] = map[b[1]]; b[2] = map[b[2]]; b[3] = map[b[3]]; }
#else
            for (uint32_t k = 0; k < nv; k++) { uint8_t *b = o[k].b; b[0] = map[b[0]]; b[1] = map[b[1]]; b[2] = map[b[2]]; b[3] = map[b[3]]; }
#endif
        }
    }
    uint32_t b = bn - MESH_UV;
    for (uint32_t k = 0; k < e->ni; k++) ix[k] = (uint16_t)(b + e->ix[k]);
    bn += e->nv; bi += e->ni; gmw_n++;
placed:
    MST(3); WSL(47); 
    if (bs.tcache) {
        int fu = e->env[pass] || (D.wms == 0 && e->tu >= D.tw << 4), fv = e->env[pass] || (D.wmt == 0 && e->tv >= D.th << 4);
        if (fu) bfull_u = 1; if (fv) bfull_v = 1;             /* the whole texture: the hardware repeats it */
        strip_bounds_uv(NULL, fu ? 0 : e->un, fu ? 0 : e->ux, fv ? 0 : e->vn, fv ? 0 : e->vx);
    }
    gs_prims += e->ni / 3; n_prims_gpu += e->ni / 3;
    MST(4); if (mt && gph_ns[2] >= mf0) mst_fl += gph_ns[2] - mf0;
}

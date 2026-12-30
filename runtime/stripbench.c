/* CON_STRIPBENCH=file: replay benchmark of the GS strip loop (strip_run in gs_gpu.inc, its main path: the fast state
 * check taken, no flush). The file comes from CON_STRIPREC. Every variant replays all recorded calls many times with one
 * clock read at each end, so it works on the Vita, where a clock read costs ~1 us. Variant 0 is a copy of the real
 * code and is checked against the hash the real code recorded; the others are rewrites (same hash required) or
 * ablations (a step skipped, to see what it costs; hash differs). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "kernel.h"
#include "gpu.h"

typedef struct {
    int32_t loops, nreg, offx, offy, zmax, tw, th, wms, wmt, tcache, vn, pad;
    uint64_t regs; float zinv;
    GVtx pg[3]; int32_t pe[3][4];
    const uint32_t *q;
    uint32_t tris, verts, hash;
} Rec;

/* the batch and its rings, as gs_gpu.inc / gl_render.c keep them */
#define BQ_VERTS (1u << 18)
#define BQ_IDX (BQ_VERTS * 2)
static GVtx *bq_v; static uint16_t *bq_i;          /* allocated by strip_bench: no room for them in the image */
static uint64_t vq_w, vq_r, iq_w, iq_r;
static uint32_t bn, bi; static unsigned long long n_flushes, gs_prims, n_prims_gpu;
static int bx0, by0, bx1, by1; static float bu0, bu1, bv0, bv1; static int bfull_u, bfull_v;
static uint32_t cur_uv, rgba, cur_fog;
static int tw, th, wms, wmt;                  /* D.tw D.th D.wms D.wmt of the call being replayed */
static uint32_t h_; static int hashing;
static inline void hsh(const void *p, size_t n) { const uint8_t *b = p; for (size_t i = 0; i < n; i++) h_ = (h_ ^ b[i]) * 16777619u; }

__attribute__((noinline)) GVtx *sb_valloc(uint32_t have, uint32_t n) {
    uint64_t pos = vq_w + have;
    if (pos % BQ_VERTS + n > BQ_VERTS) { if (have) return NULL; vq_w = pos = pos + (BQ_VERTS - pos % BQ_VERTS); }
    if (pos + n - vq_r > BQ_VERTS) vq_r = pos;    /* the render thread: always caught up */
    return &bq_v[pos % BQ_VERTS];
}
__attribute__((noinline)) uint16_t *sb_ialloc(uint32_t have, uint32_t n) {
    uint64_t pos = iq_w + have;
    if (pos % BQ_IDX + n > BQ_IDX) { if (have) return NULL; iq_w = pos = pos + (BQ_IDX - pos % BQ_IDX); }
    if (pos + n - iq_r > BQ_IDX) iq_r = pos;
    return &bq_i[pos % BQ_IDX];
}
static void bounds_reset(void) { bu0 = bv0 = 1e30f; bu1 = bv1 = -1e30f; bfull_u = bfull_v = 0; bx0 = by0 = 1 << 30; bx1 = by1 = -(1 << 30); }
__attribute__((noinline)) void sb_flush(void) { vq_w += bn; iq_w += bi; bn = bi = 0; n_flushes++; bounds_reset(); }
static GVtx *batch_room(uint32_t n) { GVtx *p = bn < 60000 ? sb_valloc(bn, n) : NULL; if (!p) { sb_flush(); p = sb_valloc(0, n); } return p; }
static uint16_t *idx_room(uint32_t n) { uint16_t *p = sb_ialloc(bi, n); if (!p) { sb_flush(); p = sb_ialloc(0, n); } return p; }

static inline void strip_bounds_uv(GVtx *o, int umn, int umx, int vmn, int vmx) {
    for (int axis = 0; axis < 2; axis++) {
        int mn = axis ? vmn : umn, mx = axis ? vmx : umx, size16 = (axis ? th : tw) << 4, mode = axis ? wmt : wms;
        if (mode == 0) {
            if (mn >= size16) {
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

/* variant flags */
enum { V_NOUVB = 1, V_NOCVT = 2, V_NOEMIT = 4, V_NOTRI = 8, V_FLATALLOC = 16 };

static inline __attribute__((always_inline)) void run(const Rec *r, const int V) {
    const uint32_t *q = r->q; int loops = r->loops, nreg = r->nreg, offx = r->offx, offy = r->offy;
    uint32_t zmax = (uint32_t)r->zmax; float zinv = r->zinv;
    int s_rgba = -1, s_uv = -1;
    for (int i = 0; i < nreg - 1; i++) { int rr = (int)(r->regs >> (4 * i)) & 15; if (rr == 1) s_rgba = i; else if (rr == 3) s_uv = i; }
    tw = r->tw; th = r->th; wms = r->wms; wmt = r->wmt;
    const int tcache = (V & V_NOUVB) ? 0 : r->tcache;
    GVtx G[3]; int X[3], Y[3], UI[3], VI[3];
    int P[3] = {0, 0, 0}; unsigned long long EP[3] = {~0ull, ~0ull, ~0ull};
    int W[3] = {0, 1, 2};
    for (int k = 0; k < r->vn; k++) { G[k] = r->pg[k]; X[k] = r->pe[k][0]; Y[k] = r->pe[k][1]; UI[k] = r->pe[k][2]; VI[k] = r->pe[k][3]; }
    const int tw16 = tw << 4, th16 = th << 4, rep_u = wms == 0, rep_v = wmt == 0;
    int n = r->vn;
    for (int l = 0; l < loops; l++, q += 4 * nreg) {
        if (s_uv >= 0) { const uint32_t *w = q + 4 * s_uv; cur_uv = (w[0] & 0x3fff) | (w[1] & 0x3fff) << 16; }
        if (s_rgba >= 0) { const uint32_t *w = q + 4 * s_rgba; rgba = (w[0] & 255) | (w[1] & 255) << 8 | (w[2] & 255) << 16 | (w[3] & 255) << 24; }
        const uint32_t *w = q + 4 * (nreg - 1);
        uint32_t z = (w[2] >> 4) | (w[3] & 0xf) << 28; z &= 0xffffff;
        cur_fog = (w[3] >> 4) & 255;
        int s = W[n];
        GVtx *g = &G[s];
        X[s] = (int)(w[0] & 0xffff) - offx; Y[s] = (int)(w[1] & 0xffff) - offy;
        UI[s] = (int)(cur_uv & 0x3fff); VI[s] = (int)((cur_uv >> 16) & 0x3fff);
        if (!(V & V_NOCVT)) {
            g->x = X[s] * (1.0f / 16) + 0.5f; g->y = Y[s] * (1.0f / 16) + 0.5f;
            g->z = (float)(z > zmax ? zmax : z) * zinv;
            memcpy(g->c, &rgba, 4);
            g->f = (float)cur_fog;
            g->s = UI[s] / 16.0f; g->t = VI[s] / 16.0f; g->q = 1;
        }
        if (++n < 3) continue;
        int s0 = W[0], s1 = W[1], s2 = W[2];
        if (!(V & V_NOTRI) && !((w[3] >> 15) & 1)) {
            gs_prims++; n_prims_gpu++;
            int mx = X[s0], my = Y[s0], nx = X[s0], ny = Y[s0];
            if (X[s1] > mx) mx = X[s1]; if (Y[s1] > my) my = Y[s1]; if (X[s1] < nx) nx = X[s1]; if (Y[s1] < ny) ny = Y[s1];
            if (X[s2] > mx) mx = X[s2]; if (Y[s2] > my) my = Y[s2]; if (X[s2] < nx) nx = X[s2]; if (Y[s2] < ny) ny = Y[s2];
            if (nx >> 4 < bx0) bx0 = nx >> 4; if (ny >> 4 < by0) by0 = ny >> 4;
            if ((mx + 15) >> 4 > bx1) bx1 = (mx + 15) >> 4; if ((my + 15) >> 4 > by1) by1 = (my + 15) >> 4;
            GVtx *o; uint16_t *ix;
            if (V & V_FLATALLOC) {                       /* ring position in 32 bits, no call: room checked once per call */
                o = &bq_v[(uint32_t)(vq_w + bn) & (BQ_VERTS - 1)]; ix = &bq_i[(uint32_t)(iq_w + bi) & (BQ_IDX - 1)];
            } else { o = batch_room(3); ix = idx_room(3); }
            int umn = UI[s0], umx = UI[s0], vmn = VI[s0], vmx = VI[s0], shifted = 0;
            if (tcache) {
                if (UI[s1] < umn) umn = UI[s1]; if (UI[s1] > umx) umx = UI[s1]; if (UI[s2] < umn) umn = UI[s2]; if (UI[s2] > umx) umx = UI[s2];
                if (VI[s1] < vmn) vmn = VI[s1]; if (VI[s1] > vmx) vmx = VI[s1]; if (VI[s2] < vmn) vmn = VI[s2]; if (VI[s2] > vmx) vmx = VI[s2];
                shifted = (rep_u && umn >= tw16) || (rep_v && vmn >= th16);
            }
            if (shifted) {
                o[0] = G[s0]; o[1] = G[s1]; o[2] = G[s2];
                strip_bounds_uv(o, umn, umx, vmn, vmx);
                ix[0] = (uint16_t)bn; ix[1] = (uint16_t)(bn + 1); ix[2] = (uint16_t)(bn + 2);
                if (hashing) { uint16_t rr[3] = {ix[0], ix[1], ix[2]}; hsh(o, 3 * sizeof(GVtx)); hsh(rr, sizeof rr); }
                bn += 3;
            } else {
                int m = 0;
                if (V & V_NOEMIT) {
                    if (EP[s0] != n_flushes) { P[s0] = bn + m++; EP[s0] = n_flushes; }
                    if (EP[s1] != n_flushes) { P[s1] = bn + m++; EP[s1] = n_flushes; }
                    if (EP[s2] != n_flushes) { P[s2] = bn + m++; EP[s2] = n_flushes; }
                } else {
                    if (EP[s0] != n_flushes) { o[m] = G[s0]; P[s0] = bn + m++; EP[s0] = n_flushes; }
                    if (EP[s1] != n_flushes) { o[m] = G[s1]; P[s1] = bn + m++; EP[s1] = n_flushes; }
                    if (EP[s2] != n_flushes) { o[m] = G[s2]; P[s2] = bn + m++; EP[s2] = n_flushes; }
                }
                if (tcache) strip_bounds_uv(NULL, umn, umx, vmn, vmx);
                ix[0] = (uint16_t)P[s0]; ix[1] = (uint16_t)P[s1]; ix[2] = (uint16_t)P[s2];
                if (hashing) { uint16_t rr[3] = {ix[0], ix[1], ix[2]}; hsh(o, (size_t)m * sizeof(GVtx)); hsh(rr, sizeof rr); }
                bn += (uint32_t)m;
            }
            bi += 3;
        }
        int fr = W[0]; W[0] = W[1]; W[1] = W[2]; W[2] = fr; EP[fr] = ~0ull;
        n = 2;
    }
}

/* the rewrite: room for the whole call reserved once, bounds as integers in registers (folded in at the end),
   counters and current values in locals */
static __attribute__((noinline)) void run_new(const Rec *r) {
    const uint32_t *q = r->q; int loops = r->loops, nreg = r->nreg, offx = r->offx, offy = r->offy;
    uint32_t zmax = (uint32_t)r->zmax; float zinv = r->zinv;
    int s_rgba = -1, s_uv = -1;
    for (int i = 0; i < nreg - 1; i++) { int rr = (int)(r->regs >> (4 * i)) & 15; if (rr == 1) s_rgba = i; else if (rr == 3) s_uv = i; }
    tw = r->tw; th = r->th; wms = r->wms; wmt = r->wmt;
    const int tcache = r->tcache;
    /* reserve: as batch_room/idx_room would give without a flush for every triangle of this call */
    uint32_t need = 3u * (uint32_t)loops;
    uint64_t vp = vq_w + bn, ip = iq_w + bi;
    if (!(bn + need < 60000 && vp % BQ_VERTS + need <= BQ_VERTS && vp + need - vq_r <= BQ_VERTS &&
          ip % BQ_IDX + need <= BQ_IDX && ip + need - iq_r <= BQ_IDX)) { run(r, 0); return; }
    GVtx *vb = &bq_v[vp % BQ_VERTS] - bn; uint16_t *ib = &bq_i[ip % BQ_IDX] - bi;   /* indexed by bn / bi */
    uint32_t lbn = bn, lbi = bi;
    GVtx G[3]; int X[3], Y[3], UI[3], VI[3];
    uint32_t P[3] = {0, 0, 0}, EP[3] = {0, 0, 0};            /* EP: 1 = in this batch already */
    int W[3] = {0, 1, 2};
    for (int k = 0; k < r->vn; k++) { G[k] = r->pg[k]; X[k] = r->pe[k][0]; Y[k] = r->pe[k][1]; UI[k] = r->pe[k][2]; VI[k] = r->pe[k][3]; }
    const int tw16 = tw << 4, th16 = th << 4, rep_u = wms == 0, rep_v = wmt == 0, clu = wms == 1, clv = wmt == 1;
    int au0 = 1 << 30, au1 = -(1 << 30), av0 = 1 << 30, av1 = -(1 << 30), fu = 0, fv = 0;
    int lx0 = bx0, ly0 = by0, lx1 = bx1, ly1 = by1;
    uint32_t uv = cur_uv, col = rgba, fog = cur_fog; unsigned np = 0;
    int n = r->vn;
    for (int l = 0; l < loops; l++, q += 4 * nreg) {
        if (s_uv >= 0) { const uint32_t *w = q + 4 * s_uv; uv = (w[0] & 0x3fff) | (w[1] & 0x3fff) << 16; }
        if (s_rgba >= 0) { const uint32_t *w = q + 4 * s_rgba; col = (w[0] & 255) | (w[1] & 255) << 8 | (w[2] & 255) << 16 | (w[3] & 255) << 24; }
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
        EP[s] = 0;
        if (++n < 3) continue;
        int s0 = W[0], s1 = W[1], s2 = W[2];
        if (!((w[3] >> 15) & 1)) {
            np++;
            int mx = X[s0], my = Y[s0], nx = X[s0], ny = Y[s0];
            if (X[s1] > mx) mx = X[s1]; if (Y[s1] > my) my = Y[s1]; if (X[s1] < nx) nx = X[s1]; if (Y[s1] < ny) ny = Y[s1];
            if (X[s2] > mx) mx = X[s2]; if (Y[s2] > my) my = Y[s2]; if (X[s2] < nx) nx = X[s2]; if (Y[s2] < ny) ny = Y[s2];
            if (nx >> 4 < lx0) lx0 = nx >> 4; if (ny >> 4 < ly0) ly0 = ny >> 4;
            if ((mx + 15) >> 4 > lx1) lx1 = (mx + 15) >> 4; if ((my + 15) >> 4 > ly1) ly1 = (my + 15) >> 4;
            uint16_t *ix = ib + lbi;
            if (tcache) {
                int umn = UI[s0], umx = UI[s0], vmn = VI[s0], vmx = VI[s0];
                if (UI[s1] < umn) umn = UI[s1]; if (UI[s1] > umx) umx = UI[s1]; if (UI[s2] < umn) umn = UI[s2]; if (UI[s2] > umx) umx = UI[s2];
                if (VI[s1] < vmn) vmn = VI[s1]; if (VI[s1] > vmx) vmx = VI[s1]; if (VI[s2] < vmn) vmn = VI[s2]; if (VI[s2] > vmx) vmx = VI[s2];
                if ((rep_u && umn >= tw16) || (rep_v && vmn >= th16)) {   /* shifted: this triangle's own copies */
                    GVtx *o = vb + lbn; o[0] = G[s0]; o[1] = G[s1]; o[2] = G[s2];
                    if (rep_u && umn >= tw16) { int k = umn / tw16; float ks = (float)(k * tw); o[0].s -= ks; o[1].s -= ks; o[2].s -= ks; umn -= k * tw16; umx -= k * tw16; }
                    if (rep_v && vmn >= th16) { int k = vmn / th16; float ks = (float)(k * th); o[0].t -= ks; o[1].t -= ks; o[2].t -= ks; vmn -= k * th16; vmx -= k * th16; }
                    ix[0] = (uint16_t)lbn; ix[1] = (uint16_t)(lbn + 1); ix[2] = (uint16_t)(lbn + 2);
                    if (hashing) { uint16_t rr[3] = {ix[0], ix[1], ix[2]}; hsh(o, 3 * sizeof(GVtx)); hsh(rr, sizeof rr); }
                    lbn += 3; lbi += 3;
                    if (rep_u && umx > tw16) fu = 1; if (rep_v && vmx > th16) fv = 1;
                    if (clu && umx > tw16 - 16) umx = tw16 - 16; if (clv && vmx > th16 - 16) vmx = th16 - 16;
                    if (umn < au0) au0 = umn; if (umx > au1) au1 = umx; if (vmn < av0) av0 = vmn; if (vmx > av1) av1 = vmx;
                    goto next;
                }
                if (rep_u && umx > tw16) fu = 1; if (rep_v && vmx > th16) fv = 1;
                if (clu && umx > tw16 - 16) umx = tw16 - 16; if (clv && vmx > th16 - 16) vmx = th16 - 16;
                if (umn < au0) au0 = umn; if (umx > au1) au1 = umx; if (vmn < av0) av0 = vmn; if (vmx > av1) av1 = vmx;
            }
            {
                GVtx *o = vb + lbn; int m = 0;
                if (!EP[s0]) { o[m] = G[s0]; P[s0] = lbn + m++; EP[s0] = 1; }
                if (!EP[s1]) { o[m] = G[s1]; P[s1] = lbn + m++; EP[s1] = 1; }
                if (!EP[s2]) { o[m] = G[s2]; P[s2] = lbn + m++; EP[s2] = 1; }
                ix[0] = (uint16_t)P[s0]; ix[1] = (uint16_t)P[s1]; ix[2] = (uint16_t)P[s2];
                if (hashing) { uint16_t rr[3] = {ix[0], ix[1], ix[2]}; hsh(o, (size_t)m * sizeof(GVtx)); hsh(rr, sizeof rr); }
                lbn += (uint32_t)m; lbi += 3;
            }
        }
    next:;
        int fr = W[0]; W[0] = W[1]; W[1] = W[2]; W[2] = fr;
        n = 2;
    }
    bn = lbn; bi = lbi; gs_prims += np; n_prims_gpu += np; cur_uv = uv; rgba = col; cur_fog = fog;
    bx0 = lx0; by0 = ly0; bx1 = lx1; by1 = ly1;
    if (au0 <= au1) { if (au0 * (1.0f / 16) < bu0) bu0 = au0 * (1.0f / 16); if (au1 * (1.0f / 16) > bu1) bu1 = au1 * (1.0f / 16); }
    if (av0 <= av1) { if (av0 * (1.0f / 16) < bv0) bv0 = av0 * (1.0f / 16); if (av1 * (1.0f / 16) > bv1) bv1 = av1 * (1.0f / 16); }
    bfull_u |= fu; bfull_v |= fv;
}
static void run_32(const Rec *R, int nr) { for (int i = 0; i < nr; i++) run_new(&R[i]); }

#define VARIANTS(X) X(0, "copy of the real code") X(32, "rewrite") X(16, "ring position inline, 32-bit") \
    X(1, "skip: texture bounds") X(2, "skip: float conversion") X(4, "skip: vertex copy to batch") \
    X(8, "skip: all triangle work (unpack + window only)")
#define DEF(v, name) static __attribute__((noinline)) void run_##v(const Rec *R, int nr) { for (int i = 0; i < nr; i++) run(&R[i], v); }
DEF(0, 0) DEF(1, 0) DEF(2, 0) DEF(4, 0) DEF(8, 0) DEF(16, 0)

void strip_bench(const char *path) {
    bq_v = malloc(sizeof(GVtx) * BQ_VERTS); bq_i = malloc(sizeof(uint16_t) * BQ_IDX);
    if (!bq_v || !bq_i) { fprintf(stderr, "[stripbench] out of memory\n"); return; }
    FILE *f = fopen(path, "rb");
    if (!f) { fprintf(stderr, "[stripbench] cannot open %s\n", path); return; }
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *buf = malloc((size_t)sz); if (fread(buf, 1, (size_t)sz, f) != (size_t)sz) { fclose(f); return; } fclose(f);
    int cap = 4096, nr = 0; Rec *R = malloc(sizeof(Rec) * cap);
    uint64_t nverts = 0, ntris = 0;
    for (long p = 0; p + 4 <= sz && !memcmp(buf + p, "STRP", 4);) {
        Rec *r = &R[nr]; p += 4;
        memcpy(&r->loops, buf + p, 48); p += 48; memcpy(&r->regs, buf + p, 8); p += 8; memcpy(&r->zinv, buf + p, 4); p += 4;
        for (int k = 0; k < r->vn; k++) { memcpy(&r->pg[k], buf + p, sizeof(GVtx)); p += sizeof(GVtx); memcpy(r->pe[k], buf + p, 16); p += 16; }
        r->q = (const uint32_t *)(buf + p); p += 16L * r->loops * r->nreg;
        memcpy(&r->tris, buf + p, 12); p += 12;
        nverts += r->loops; ntris += r->tris;
        if (++nr == cap) { cap *= 2; R = realloc(R, sizeof(Rec) * cap); }
    }
    fprintf(stderr, "[stripbench] %d calls, %llu vertices, %llu triangles\n", nr, (unsigned long long)nverts, (unsigned long long)ntris);
    /* check variant 0 against the real code, call by call (each from an empty batch, as relative indices) */
    int bad = 0;
    for (int i = 0; i < nr; i++) {
        bn = bi = 0; vq_w = vq_r = iq_w = iq_r = 0; n_flushes = 0; bounds_reset();
        h_ = 2166136261u; hashing = 1; run(&R[i], 0); hashing = 0;
        if (h_ != R[i].hash) bad++;
    }
    fprintf(stderr, "[stripbench] copy vs real code: %d of %d calls differ\n", bad, nr);
#define TIME(v, name) { \
        uint32_t hall = 0; for (int i = 0; i < nr; i++) { bn = bi = 0; vq_w = vq_r = iq_w = iq_r = 0; n_flushes = 0; bounds_reset(); \
            h_ = 2166136261u; hashing = 1; if ((v) == 32) run_new(&R[i]); else run(&R[i], v); hashing = 0; hall = hall * 31 + h_; } \
        bn = bi = 0; vq_w = vq_r = iq_w = iq_r = 0; bounds_reset(); run_##v(R, nr); \
        int reps = 0; uint64_t t0 = k_now_ns(), t1; \
        do { for (int k = 0; k < 4; k++) { run_##v(R, nr); if ((v) & 48) { vq_w += bn; iq_w += bi; bn = bi = 0; } } reps += 4; t1 = k_now_ns(); } while (t1 - t0 < 1500000000ull); \
        double ns = (double)(t1 - t0) / reps; \
        fprintf(stderr, "[stripbench] %-48s %7.1f ns/vertex %7.1f ns/triangle  output %08x\n", name, ns / nverts, ns / ntris, hall); }
    VARIANTS(TIME)
    free(R); free(buf);
}

/* CON_STRIPVERIFY: strip_run's main loop (gs_gpu.inc) hands over each whole call it drew with no flush, with a hash of
   what it emitted; the copy of the old code above replays the call and must give the same */
void strip_verify(const int32_t *h, uint64_t regs, float zinv, const GVtx *pg, const int32_t (*pe)[4], const uint32_t *q, uint32_t hash,
                  const float *b0, const int *i0, const float *b1, const int *i1) {
    static unsigned long all, bad, bbad;
    if (!bq_v) { bq_v = malloc(sizeof(GVtx) * BQ_VERTS); bq_i = malloc(sizeof(uint16_t) * BQ_IDX); }
    Rec r; memcpy(&r.loops, h, 48); r.regs = regs; r.zinv = zinv;
    for (int k = 0; k < r.vn; k++) { r.pg[k] = pg[k]; memcpy(r.pe[k], pe[k], 16); }
    r.q = q;
    bn = bi = 0; vq_w = vq_r = iq_w = iq_r = 0; n_flushes = 0; bounds_reset();
    h_ = 2166136261u; hashing = 1; run(&r, 0); hashing = 0;
    all++; if (h_ != hash) bad++;
    /* bounds: before the call merged with the old code's for the call alone must give what the new loop left */
    float e[4] = {b0[0] < bu0 ? b0[0] : bu0, b0[1] > bu1 ? b0[1] : bu1, b0[2] < bv0 ? b0[2] : bv0, b0[3] > bv1 ? b0[3] : bv1};
    int ei[6] = {i0[0] < bx0 ? i0[0] : bx0, i0[1] < by0 ? i0[1] : by0, i0[2] > bx1 ? i0[2] : bx1, i0[3] > by1 ? i0[3] : by1, i0[4] | bfull_u, i0[5] | bfull_v};
    if (memcmp(e, b1, sizeof e) || memcmp(ei, i1, sizeof ei)) bbad++;
    if (!(all & 0x3ffff)) fprintf(stderr, "[stripverify] %lu calls compared with the old code, %lu differ in output, %lu in bounds\n", all, bad, bbad);
}

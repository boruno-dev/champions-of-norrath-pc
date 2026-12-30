/* ---- texture data that comes again and again, put down in one go (24 Dec) ----
 * A texture comes as many transfers, each a rectangle of its own: 2-7 in a texture list (gif.c RunM: links of 4 KB), dozens in a texture that lies in
 * RAM in one block of up to 500 KB. As transfers they cost the GS worker ~20 us apiece on the Vita: the tags between the data are cache misses, and each
 * has its own entry, tag, holds and marks. What a block of data does does not change while its pages do not, so it is worked out once (fx_build):
 * its whole transfers, by base address, become one pending upload each, made of several rectangles (LuEntry.g), with one tag, one mark over the
 * blocks, few holds. The data before the first and after the last whole transfer goes the usual way. The number of a texture's uploads (up_hash)
 * comes out the same either way, as each rectangle's own number goes into it. CON_NOFX=1: off (CON_NOFXREF=1: only for the blocks). CON_FXCHECK=1: the
 * usual way for all, and what it did compared with what this would have done. CON_TXCHECK=1, CON_LUCHECK=1 check the blocks and their data as for the others. */
typedef struct { uint16_t dx, dy, w, h; uint32_t base, rel; } FxRect;      /* base: where its data starts in the upload's; rel: its number (trx_rel) */
typedef struct { const uint8_t *p; uint32_t off, len; } FxPc;
typedef struct { const uint8_t *p; uint32_t len, take; } FxHold;           /* the pages kept while the upload is pending; take: not a hold the data came with */
struct FxGrp { uint32_t prt, inh, dbp, dbw, lo, hi, n, nrun, nrect, npc, nh, rel; FxRect *r; FxPc *pc; FxHold *h; uint16_t (*run)[2]; };
struct RunFx { uint32_t left0, bbk, inh, tries, a, b, ng, own0, own1, refs, dead; RunFx *next, *more; uint64_t bb, tp, tr; int nloop, eop, flg, nreg; uint64_t regs; FxGrp g[]; };
/* inh: the base address is the one set before the data (a texture goes to another place each time), bbk: its width and format there; a, b: the first
   quadword done here, the first after it; own0..own1: links whose hold goes to the uploads; refs: uploads pending that are made of it */
/* prt: the last rectangle's rows past its whole block rows (LuEntry.prt); an upload ends with it */
#define FX_GRP 64
#define FX_RECT 1024
#define FX_PC 2048
#define FX_RUN 8192
static unsigned long fx_n[2], fx_nt[2], fx_ng, fx_built, fx_no[4], fx_ok, fx_bad, fx_live; static uint64_t fx_mem;
static RunFx *fx_trash;                                     /* given up by the game thread (gif.c run_try) */
#define FNV(h, v) (((h) ^ (uint32_t)(v)) * 16777619u)
static void fx_drop(RunFx *f) { while (f) { RunFx *m = f->more; f->dead = 1; if (!f->refs) { fx_live--; free(f); } f = m; } }
void gs_fx_trash(RunFx *f) { if (!f) return; f->next = __atomic_load_n(&fx_trash, __ATOMIC_RELAXED); while (!__atomic_compare_exchange_n(&fx_trash, &f->next, f, 1, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) ; }
static void fx_empty(void) { if (!__atomic_load_n(&fx_trash, __ATOMIC_RELAXED)) return; RunFx *f = __atomic_exchange_n(&fx_trash, NULL, __ATOMIC_ACQUIRE); while (f) { RunFx *n = f->next; fx_drop(f); f = n; } }
static const uint8_t *fx_row(const FxGrp *g, uint32_t off, uint32_t len, uint8_t tmp[32]) {     /* as lu_get_row */
    static struct { const FxGrp *lg; uint32_t li, pad[14]; } cu[2]; const int me = par_me(); uint32_t li = cu[me].li, i = cu[me].lg == g && li < g->npc && g->pc[li].off <= off ? li : 0;
    while (i + 1 < g->npc && g->pc[i].off + g->pc[i].len <= off) i++;
    cu[me].lg = g; cu[me].li = i; uint32_t in = off - g->pc[i].off; if (in + len <= g->pc[i].len) return g->pc[i].p + in;
    for (uint32_t k = 0; k < len && i < g->npc; i++) { in = off + k - g->pc[i].off; uint32_t n = g->pc[i].len - in; if (n > len - k) n = len - k; memcpy(tmp + k, g->pc[i].p + in, n); k += n; }
    return tmp;
}
static const FxRect *fx_rect(const FxGrp *g, uint32_t x, uint32_t y) {      /* the one with this block */
    static struct { const FxGrp *lg; uint32_t li, pad[14]; } cu[2]; const int me = par_me(); uint32_t li = cu[me].li, k = cu[me].lg == g && li < g->nrect ? li : 0;
    for (uint32_t n = 0; n < g->nrect && !(x - g->r[k].dx < g->r[k].w && y - g->r[k].dy < g->r[k].h); n++) if (++k == g->nrect) k = 0;
    cu[me].lg = g; cu[me].li = k; return &g->r[k];
}
static void fx_release(LuEntry *e) {
    RunFx *f = e->f; const FxGrp *g = e->g; __atomic_thread_fence(__ATOMIC_RELEASE);
    for (uint32_t k = 0; k < g->nh; k++) gs_infl_sub(g->h[k].p, g->h[k].len);
    e->g = NULL; e->f = NULL; if (!--f->refs && f->dead) { fx_live--; free(f); }
}

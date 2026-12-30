/* the second half of gs_fx.inc: needs the rest of gs.c */
typedef struct { uint32_t pos, have, inh; uint64_t bb, tp, tr; } FxCar;      /* where a part starts, and the registers there */
static RunFx *fx_part(const FxSrc *S, uint32_t left0, uint64_t bb0, FxCar *car) {
    static FxGrp g[FX_GRP]; static FxRect rc[FX_RECT]; static FxPc pc[FX_PC]; static uint16_t pw[FX_PC]; static FxHold ho[FX_PC]; static uint16_t runs[FX_RUN][2]; static uint8_t at[16384];
    uint32_t n = S->n, end = S->at[n], ci = 0, pos = car->pos, ng = 0, nrc = 0, npc = 0, nru = 0, nho = 0, have = car->have, ghi = 0, inh = car->inh; uint64_t bb = car->bb, tp = car->tp, tr = car->tr;
    RunFx h; memset(&h, 0, sizeof h); h.left0 = left0; h.bbk = (uint32_t)(bb0 >> 48); h.a = h.b = pos;
#define PC(k) ({ uint32_t k_ = (k); while (S->at[ci] > k_) ci--; while (S->at[ci + 1] <= k_) ci++; ci; })      /* the piece with quadword k */
#define QW(k) ({ uint32_t q_ = (k); PC(q_); S->p[ci] + 4 * (q_ - S->at[ci]); })
/* the last upload's stretches of blocks, once it has all its rectangles */
#define FX_RUNS() do { FxGrp *e = &g[ng - 1]; e->run = runs + nru; e->nrun = 0; for (uint32_t o = 0; o <= ghi; o++) if (at[o]) { uint32_t s_ = o; while (o <= ghi && at[o]) o++; \
        if (nru + e->nrun < FX_RUN) { e->run[e->nrun][0] = (uint16_t)s_; e->run[e->nrun][1] = (uint16_t)(o - s_); } e->nrun++; } nru += e->nrun; } while (0)
    while (pos < end) {
        uint64_t b_ = bb, p_ = tp, r_ = tr; uint32_t hv = have, ih = inh; int go = 0;
        uint32_t x = pos; const uint32_t *q; uint32_t nl, flg, nreg, c; uint64_t rg, all;
    tag:q = QW(x); nl = q[0] & 0x7fff; flg = q[1] >> 26 & 3; nreg = q[1] >> 28; if (!nreg) nreg = 16;
        rg = q[2] | (uint64_t)q[3] << 32; all = nreg == 16 ? ~0ull : (1ull << 4 * nreg) - 1;
        if (flg || (q[1] >> 14 & 1) || (rg & all) != (0xeeeeeeeeeeeeeeeeull & all) || !nl) break;
        c = nl * nreg; x++; if (x + c >= end) break;
        for (uint32_t k = 0; k < c; k++, x++) { q = QW(x); uint64_t v = q[0] | (uint64_t)q[1] << 32;
            switch (q[2] & 0xff) { case 0x50: b_ = v; ih = 0; break; case 0x51: p_ = v; hv |= 2; break; case 0x52: r_ = v; hv |= 4; break; case 0x3f: break;
                case 0x53: go = k == c - 1 && !(v & 3) ? 1 : -1; break; default: go = -1; } if (go < 0) break; }
        if (go == 0) goto tag;                               /* registers only: with the next */
        if (go != 1 || hv != 7) break;
        uint32_t dbp = F(b_, 32, 14), dbw = F(b_, 48, 6), dx = F(p_, 32, 11), dy = F(p_, 48, 11), w = F(r_, 0, 12), ht = F(r_, 32, 12);
        if (F(b_, 56, 6) != CT32 || !dbw || !w || !ht || ((dx | dy | w) & 7) || ht < 8 || dx + w > dbw * 64 || dx + w > 2048 || dy + ht > 2048 || (((dy + ht - 1) >> 5) * dbw + ((dx + w - 1) >> 6) + 1) * 32 > 16384) {
            /* not one for here (an odd size mostly): this part ends before it, or starts after it */
            if (ng) break;
            uint32_t f_ = F(b_, 56, 6), bp = f_ == CT32 ? 32 : f_ == CT24 ? 24 : f_ == CT16 || f_ == CT16S ? 16 : f_ == T8 || f_ == T8H ? 8 : f_ == T4 || f_ == T4HL || f_ == T4HH ? 4 : 0, t = (w * ht * bp + 127) / 128, got = 0; int ok = t != 0;
            while (ok && got < t) { if (x >= end) { ok = 0; break; } q = QW(x); nl = q[0] & 0x7fff; if ((q[1] >> 27 & 1) == 0 || (q[1] >> 14 & 1) || !nl || nl > t - got || x + 1 + nl > end) ok = 0; else { got += nl; x += 1 + nl; } }
            if (!ok) break;
            bb = b_; tp = p_; tr = r_; have = hv; inh = ih; pos = x; h.a = h.b = x; continue;
        }
        if (nrc == FX_RECT) break;
        /* its data: one or more IMAGE tags, all in this block */
        uint32_t total = w * ht / 4, got = 0, pc0 = npc, tq = 0; int bad = 0;
        uint32_t rel = 2166136261u, v6[6] = { dbw, CT32, dx, dy, w, ht }; for (int i = 0; i < 6; i++) rel = FNV(rel, v6[i]);
        int same = ng && !g[ng - 1].prt && g[ng - 1].inh == ih && g[ng - 1].dbp == dbp && g[ng - 1].dbw == dbw; uint32_t base = same ? rc[nrc - 1].base + (uint32_t)rc[nrc - 1].w * rc[nrc - 1].h * 4 : 0;
        while (got < total && !bad) {
            if (x >= end) { bad = 1; break; }
            q = QW(x); nl = q[0] & 0x7fff; if ((q[1] >> 27 & 1) == 0 || (q[1] >> 14 & 1) || !nl || nl > total - got || x + 1 + nl > end) { bad = 1; break; }
            tq = x++;
            while (nl) { uint32_t l = PC(x), k = S->at[l + 1] - x, ha, hb; if (k > nl) k = nl; if (npc == FX_PC) { bad = 1; break; }
                const uint8_t *d = (const uint8_t *)QW(x); uint32_t s = S->st[l];
                if (2 * k <= 2048 && sn_hash(d, 2 * k, &ha, &hb)) rel = ((rel ^ ha) * 16777619u ^ hb ^ 2 * k) * 16777619u;      /* as trx_tag_data */
                else { rel = FNV(rel, (uintptr_t)d); rel = FNV(rel, (uint64_t)(uintptr_t)d >> 32); rel = FNV(rel, s); rel = FNV(rel, 2 * k); }
                pw[npc] = (uint16_t)l; pc[npc].p = d; pc[npc].off = base + got * 16; pc[npc++].len = k * 16; got += k; x += k; nl -= k; }
        }
        if (bad) { npc = pc0; break; }
        /* its blocks: none may be another's of the same upload, else it starts one of its own */
        uint32_t dup = 0, hi = 0, prt = ht & 7, hw = ht - prt;
        if (same) { for (uint32_t y = 0; y < ht; y += 8)      /* (its part row too) */
            for (uint32_t z = 0; z < w; z += 8) dup |= at[lu_blk_of(CT32, 0, dbw, dx + z, dy + y)]; if (dup) same = 0; }
        if (!same) {
            if (ng) FX_RUNS();
            if (ng == FX_GRP || nru > FX_RUN / 2) { npc = pc0; ghi = 0; memset(at, 0, sizeof at); goto full; }
            memset(at, 0, sizeof at); ghi = 0; memset(&g[ng], 0, sizeof g[0]); g[ng].inh = ih; g[ng].dbp = dbp; g[ng].dbw = dbw; g[ng].r = rc + nrc; g[ng].pc = pc + pc0; ng++;
            if (base) { for (uint32_t i = pc0; i < npc; i++) pc[i].off -= base; base = 0; } }
        for (uint32_t y = 0; y < hw; y += 8) for (uint32_t z = 0; z < w; z += 8) { uint32_t o = lu_blk_of(CT32, 0, dbw, dx + z, dy + y); at[o] = 1; if (o > hi) hi = o; }
        if (hi > ghi) ghi = hi;
        FxGrp *e = &g[ng - 1]; e->prt = prt; if (prt) { e->lo = ~0u; for (uint32_t z = 0; z < w; z += 8) { uint32_t o = lu_blk_of(CT32, 0, dbw, dx + z, dy + hw); if (o < e->lo) e->lo = o; if (o > e->hi) e->hi = o; } }
        FxRect *r = &rc[nrc++]; r->dx = (uint16_t)dx; r->dy = (uint16_t)dy; r->w = (uint16_t)w; r->h = (uint16_t)hw; r->base = base; r->rel = rel;
        e->nrect++; e->npc += npc - pc0; e->n += w * hw / 64;
        bb = b_; tp = p_; tr = r_; have = hv; inh = ih; pos = x; h.b = x;
        q = QW(tq); h.nloop = (int)(q[0] & 0x7fff); h.eop = (int)(q[0] >> 15 & 1); h.flg = (int)(q[1] >> 26 & 3); h.nreg = (int)(q[1] >> 28); if (!h.nreg) h.nreg = 16; h.regs = q[2] | (uint64_t)q[3] << 32;
    }
    if (ng) FX_RUNS();
full:
    if (nru > FX_RUN) ng = 0;
    static int lg = -1; if (lg < 0) lg = getenv("CON_FXLOG") ? atoi(getenv("CON_FXLOG")) : 0;
    if (lg > 0) { lg--; fprintf(stderr, "[fxlog] %u pieces, left %u: done to %u of %u, %u uploads of %u rectangles; next:", n, left0, h.b, end, ng, nrc); for (uint32_t k = h.b; k < h.b + 8 && k < end; k++) { const uint32_t *q = QW(k); fprintf(stderr, " %08x %08x %08x %08x |", q[0], q[1], q[2], q[3]); } fprintf(stderr, "\n"); }
    car->pos = ng ? h.b : end; car->have = have; car->inh = inh; car->bb = bb; car->tp = tp; car->tr = tr;
    h.ng = ng; h.bb = bb; h.tp = tp; h.tr = tr; h.inh = inh;
    if (ng) { h.own0 = PC(h.a); if (S->at[h.own0] < h.a) h.own0++; h.own1 = h.b == end ? n : PC(h.b); if (h.own1 < h.own0) h.own1 = h.own0; }      /* the pieces all of it */
    uint32_t seen = 0, pl = ~0u, pg = ~0u;
    for (uint32_t i = 0; i < ng; i++) { FxGrp *e = &g[i]; e->h = ho + nho;
        for (uint32_t k = 0; k < e->npc; k++) { const FxPc *c = &e->pc[k]; uint32_t l = pw[c - pc]; int wh = l >= h.own0 && l < h.own1;
            if (l == pl && pg == i) { FxHold *z = &ho[nho - 1]; if (z->take) z->len = (uint32_t)(c->p + c->len - z->p); continue; }
            if (wh && l != pl) { ho[nho].p = (const uint8_t *)S->p[l]; ho[nho].len = 16 * (S->at[l + 1] - S->at[l]); ho[nho++].take = 0; seen++; }
            else { ho[nho].p = c->p; ho[nho].len = c->len; ho[nho++].take = 1; }
            pl = l; pg = i; }
        e->nh = (uint32_t)(ho + nho - e->h); }
    if (seen != h.own1 - h.own0) { h.ng = ng = 0; h.b = h.a; }      /* a piece without data: nothing to keep its hold for (does not happen) */
    if (!ng) nrc = npc = nru = nho = 0;
    size_t sz = sizeof h + ng * sizeof g[0] + nrc * sizeof rc[0] + npc * sizeof pc[0] + nho * sizeof ho[0] + nru * 4u; RunFx *f = malloc(sz); if (!f) return NULL;
    memcpy(f, &h, sizeof h); memcpy(f->g, g, ng * sizeof g[0]); fx_mem += sz; fx_live++;
    FxPc *P = (FxPc *)(void *)(f->g + ng); FxHold *H = (FxHold *)(void *)(P + npc); FxRect *R = (FxRect *)(void *)(H + nho); uint16_t (*U)[2] = (uint16_t (*)[2])(void *)(R + nrc);
    memcpy(P, pc, npc * sizeof *P); memcpy(H, ho, nho * sizeof *H); memcpy(R, rc, nrc * sizeof *R); memcpy(U, runs, nru * 4u);
    for (uint32_t i = 0; i < ng; i++) { FxGrp *e = &f->g[i]; e->r = R + (e->r - rc); e->pc = P + (e->pc - pc); e->h = H + (e->h - ho); e->run = U + (e->run - runs);
        { uint32_t lo = e->run[0][0], hi = e->run[e->nrun - 1][0] + e->run[e->nrun - 1][1] - 1u; if (!e->prt || lo < e->lo) e->lo = lo; if (!e->prt || hi > e->hi) e->hi = hi; }
        uint32_t t = 2166136261u; for (uint32_t k = 0; k < e->nrect; k++) { t = FNV(t, e->r[k].rel); t ^= t >> 15; } e->rel = t; }
#undef QW
#undef PC
#undef FX_RUNS
    fx_built++; return f;
}
/* its parts, the one after the other (->more); the data between them goes the usual way */
static RunFx *fx_build(const FxSrc *S, uint32_t left0, uint64_t bb0) {
    FxCar c = { left0, 1, 1, bb0, 0, 0 }; RunFx *f = fx_part(S, left0, bb0, &c), *z = f;
    while (z && z->ng && c.pos < S->at[S->n]) { RunFx *m = fx_part(S, left0, bb0, &c); if (m && !m->ng) { fx_drop(m); m = NULL; } z = z->more = m; }
    return f;
}
/* CON_LUCHECK's memory gets the data too */
static void fx_ref(const FxGrp *g, uint32_t dbp) {
    for (uint32_t i = 0, k = 0; i < g->nrect; i++) { const FxRect *r = &g->r[i]; uint32_t ht = r->h + (i + 1 == g->nrect ? g->prt : 0), e = r->base + (uint32_t)r->w * ht * 4;
        lu_ref_dir = 0; lu_ref_x = lu_ref_y = lu_ref_bn = 0; lu_ref_dbp = dbp; lu_ref_dbw = g->dbw; lu_ref_dpsm = CT32; lu_ref_rrw = r->w; lu_ref_rrh = ht; lu_ref_dx = r->dx; lu_ref_dy = r->dy;
        for (; k < g->npc && g->pc[k].off < e; k++) lu_ref_image((const uint64_t *)(const void *)g->pc[k].p, (int)(g->pc[k].len / 8)); }
    lu_ref_dir = 3;
}
static int fx_can(const RunFx *f) {
    if (!gs_gpu || lu_off || !lu_inited || !lu_buf || !txf_on || !upt_on || lu_cur_active || trx_pend || trx_dir == 0) return 0;
    for (uint32_t i = 0; i < f->ng; i++) { uint32_t d = f->g[i].inh ? F(bitbltbuf, 32, 14) : f->g[i].dbp; if (d + f->g[i].hi >= 16384 || (sh.on && d + f->g[i].lo <= sh.b1 && sh.b0 <= d + f->g[i].hi)) return 0; }
    return 1;
}
static void fx_apply(RunFx *f, int kind) { WS(50);
    txf_tick(); gpu_flush();
    img_carry_n = 0; trx_first = 0; trx_tl = NULL; trx_saved = 0; trx_x = trx_y = 0; trx_bn = 0; trx_dir = 3; trx_tag = 0;
    const uint32_t cur = F(bitbltbuf, 32, 14); if (!f->inh) bitbltbuf = f->bb; trxpos = f->tp; trxreg = f->tr;
    for (uint32_t i = 0; i < f->ng; i++) {
        const FxGrp *g = &f->g[i]; uint32_t dbp = g->inh ? cur : g->dbp, b0 = dbp + g->lo, b1 = dbp + g->hi, tag = FNV(FNV(g->rel, dbp), g->dbw); tag = (tag ^ tag >> 15) | 1;
        while (lu_head - lu_tail >= LU_MAX - 1) { lu_ev_n++; lu_materialize_entry(lu_tail, 1); }
        if (__builtin_expect(lu_chk, 0)) fx_ref(g, dbp);
        const FxRect *z = &g->r[g->nrect - 1]; tx_dbp = dbp; tx_dbw = g->dbw; tx_dpsm = CT32; tx_dx = z->dx; tx_dy = z->dy; tx_rrw = z->w; tx_rrh = z->h + g->prt; trx_b0 = b0; trx_b1 = b1;
        clr_code = 2; gpu_vram_written_keep(b0, b1); clr_code = 3;
        uint32_t slot = lu_head & LU_MASK; LuEntry *e = &lu_tab[slot];
        e->dbp = dbp; e->dbw = g->dbw; e->dpsm = CT32; e->dx = z->dx; e->dy = z->dy; e->rrw = z->w; e->rrh = z->h; e->prt = g->prt; e->stride = (uint32_t)z->w * 4; e->b0 = b0; e->b1 = b1;
        e->bw = e->bh = 8; e->p0 = lu_pc_head; e->np = 0; e->buf_start = lu_buf_w; e->tg = tag; e->vg = vepoch; e->refs = 0; e->g = g; e->f = f; f->refs++;
        for (uint32_t k = 0; k < g->nh; k++) if (g->h[k].take) gs_infl_add(g->h[k].p, g->h[k].len, 1);
        up_begin(dbp, g->dbw); dr_dbp = dbp; dr_vg = up_u[dbp & 16383].vg0;
        for (uint32_t r = 0; r < g->nrun; r++) lu_mark_dense(dbp + g->run[r][0], g->run[r][1], slot);
        lu_drop_n(); e->refs = g->n;
        if (txf_chk) { int bad = 0; uint32_t n = 0;
            for (uint32_t k = 0; k < g->nrect; k++) for (uint32_t y = 0; y < g->r[k].h; y += 8) for (uint32_t x = 0; x < g->r[k].w; x += 8) {
                uint32_t b = lu_blk_of(CT32, dbp, g->dbw, g->r[k].dx + x, g->r[k].dy + y), bx, by; lu_blk_xy(e, b, &bx, &by); n++;
                if (blk_lu[b] != slot || bx != g->r[k].dx + x || by != g->r[k].dy + y || tag_of(b) != tag || vg_of(b) != vepoch) bad = 1; }
            if (n != e->refs) bad = 1; if (bad) { if (txf_bad++ < 5) fprintf(stderr, "[txcheck] WRONG: a list's %u rectangles at %x\n", g->nrect, dbp); } else txf_ok++; }
        if (e->prt) lu_lastrow(e, slot, tag, dr_dbp, dr_vg);
        e->n0 = e->refs; n_tagged++; up_note_(tag, dbp, g->rel, 0);
        if (txv_chk) for (uint32_t k = 0; k < g->nrect; k++) { tx_dx = g->r[k].dx; tx_dy = g->r[k].dy; tx_rrw = g->r[k].w; tx_rrh = g->r[k].h + (k + 1 == g->nrect ? g->prt : 0); up_logit(tag); }
        { UpUse *u = &up_u[dbp & 16383]; for (uint32_t k = 0; k + 1 < g->nrect; k++) { u->h = (u->h ^ g->r[k].rel) * 0x100000001B3ull; u->h ^= u->h >> 29; } }
        up_add(dbp, g->r[g->nrect - 1].rel, lu_head, 1);
        lu_head++; if (lu_head - lu_tail > lu_st_peak_tab) lu_st_peak_tab = lu_head - lu_tail;
        lu_st_def_tx += g->nrect; lu_st_def_kb += (uint64_t)g->n >> 2; lu_st_ref_kb += (uint64_t)g->n >> 2; fx_nt[kind] += g->nrect;
    }
    lu_trim_tail(); fx_n[kind]++; fx_ng += f->ng;
}
/* CON_FXCHECK=1: the transfers just made the usual way (fx_log, from lu_commit_cur) against the list's, block by block and byte by byte */
static struct { uint32_t dbp, dbw, dx, dy, w, h, rel, lu; } fx_log[FX_RECT + 64]; static uint32_t fx_ln;
static void fx_note(const LuEntry *e) { if (fx_ln < FX_RECT + 64) { fx_log[fx_ln].dbp = e->dbp; fx_log[fx_ln].dbw = e->dbw; fx_log[fx_ln].dx = e->dx; fx_log[fx_ln].dy = e->dy; fx_log[fx_ln].w = e->rrw; fx_log[fx_ln].h = e->rrh + e->prt; fx_log[fx_ln].rel = trx_rel; fx_log[fx_ln].lu = lu_head; } fx_ln++; }
static uint32_t fx_dbp;                                     /* the base address before the list */
static void fx_compare(const RunFx *f) {
    uint32_t j = 0; int bad = 0;
    for (uint32_t i = 0; i < f->ng; i++) { const FxGrp *g = &f->g[i]; uint32_t dbp = g->inh ? fx_dbp : g->dbp;
        for (uint32_t k = 0; k < g->nrect; k++, j++) { const FxRect *r = &g->r[k];
            if (j >= fx_ln || fx_log[j].dbp != dbp || fx_log[j].dbw != g->dbw || fx_log[j].dx != r->dx || fx_log[j].dy != r->dy || fx_log[j].w != r->w || fx_log[j].h != r->h + (k + 1 == g->nrect ? g->prt : 0) || fx_log[j].rel != r->rel) { bad = 1; break; }
            const LuEntry *e = &lu_tab[fx_log[j].lu & LU_MASK]; if (e->p0 + e->np != lu_pc_head && fx_log[j].lu + 1 == lu_head) bad = 2;
            uint32_t o = 0, q = 0; for (uint32_t z = 0; z < e->np && fx_log[j].lu - lu_tail < lu_head - lu_tail; z++) { const LuPiece *p = &lu_pieces[(e->p0 + z) & LU_PMASK]; while (q < g->npc && g->pc[q].off < r->base + o) q++;
                if (q == g->npc || g->pc[q].p != p->ptr || g->pc[q].len != p->byte_len) { bad = 3; break; } o += p->byte_len; } } }
    if (!bad && j != fx_ln) bad = 4;
    if (!bad && ((!f->inh && bitbltbuf != f->bb) || trxpos != f->tp || trxreg != f->tr)) bad = 5;
    if (bad) { if (fx_bad++ < 10) fprintf(stderr, "[fxcheck] WRONG (%d): %u groups, transfer %u of %u\n", bad, f->ng, j, fx_ln); } else fx_ok++;
}
static int fx_on = -1, fx_onr; static uint64_t fxb_ns, fxb_q; static unsigned long fxb_n[3];
static RunFx *fx_have(RunFx *f, const FxSrc *S, uint32_t left0, RunFx **slot) {
    if (!f || f->left0 != left0 || f->bbk != (uint32_t)(bitbltbuf >> 48)) {
        uint32_t tr = f ? f->tries + 1 : 0; if (tr > 40) { fx_no[0]++; return NULL; }                /* (it starts in the middle of other data each time) */
        uint64_t t0 = k_now_ns(); RunFx *z = fx_build(S, left0, bitbltbuf); fxb_ns += k_now_ns() - t0; fxb_q += S->at[S->n]; if (f) fxb_n[f->left0 != left0 ? 0 : 1]++; else fxb_n[2]++; if (!z) return NULL; z->tries = tr; fx_drop(f); *slot = f = z;
    }
    if (!f->ng) { fx_no[1]++; return NULL; }
    return f;
}
static void fx_init(void) { fx_on = !getenv("CON_NOFX") && !getenv("CON_IMGVERIFY") && !getenv("CON_NOUPTAG") && !getenv("CON_NODENSE"); fx_onr = fx_on && !getenv("CON_NOFXREF"); fx_chk = getenv("CON_FXCHECK") != NULL; }
/* what is known of a texture list; NULL: the usual way */
RunFx *gs_fx_get(RunFx **slot, const FxSrc *S, uint32_t left0) {
    if (fx_on < 0) fx_init(); if (!fx_on || !gs_gpu) return NULL;
    fx_empty(); return fx_have(*slot, S, left0, slot);
}
/* the same for a block of data read in place (gif.c li_*): known by its pieces, worked out when it comes the second time */
static struct { uint64_t key; uint32_t used; RunFx *f; } *fxr; static unsigned long fx_r[8];
#define FXR_N 2048u                                         /* sets of 4 */
RunFx *gs_fx_ref(const FxSrc *S, uint32_t left0) {
    static uint32_t clk; if (fx_on < 0) fx_init();
    uint32_t n = S->at[S->n]; fx_rs = n < 24 ? 0 : left0 >= n ? 2 : 5; fx_r[fx_rs]++;
    if (!fx_onr || !gs_gpu || fx_rs != 5) return NULL;
    if (!fxr && !(fxr = calloc(FXR_N, sizeof *fxr))) { fx_onr = 0; return NULL; }
    uint64_t h = 0x9E3779B97F4A7C15ull ^ n;
    for (uint32_t i = 0; i < S->n; i++) { h = (h ^ (uintptr_t)S->p[i]) * 0xD6E8FEB86659FD93ull; h ^= h >> 32; h = (h ^ ((uint64_t)S->st[i] << 32 | S->at[i + 1])) * 0xD6E8FEB86659FD93ull; h ^= h >> 32; }
    uint32_t s = ((uint32_t)h & (FXR_N / 4 - 1)) << 2, w = s; clk++;
    for (uint32_t i = s; i < s + 4; i++) { if (fxr[i].key == h) { fxr[i].used = clk; return fx_have(fxr[i].f, S, left0, &fxr[i].f); } if ((int32_t)(fxr[i].used - fxr[w].used) < 0) w = i; }
    fx_drop(fxr[w].f); fxr[w].f = NULL; fxr[w].key = h; fxr[w].used = clk; fx_r[6]++; fx_rs = 6; return NULL;
}
RunFx *gs_fx_more(const RunFx *f) { return f->more; }
void gs_fx_span(const RunFx *f, uint32_t *a, uint32_t *b, uint32_t *own0, uint32_t *own1) { *a = f->a; *b = f->b; *own0 = f->own0; *own1 = f->own1; }
int gs_fx_do(RunFx *f, int kind, int *nloop, int *eop, int *flg, int *nreg, uint64_t *regs) {
    if (!fx_can(f)) { fx_no[2]++; return 0; }
    if (__builtin_expect(fx_chk, 0)) { fx_ln = 0; fx_dbp = F(bitbltbuf, 32, 14); return 2; }
    fx_apply(f, kind); cur_q = 1.0f; st_q = 1.0f; *nloop = f->nloop; *eop = f->eop; *flg = f->flg; *nreg = f->nreg; *regs = f->regs; return 1;
}
void gs_fx_end(const RunFx *f) { fx_compare(f); }
static void fx_stats(void) {
    if (fxb_ns) fprintf(stderr, "  [fxbuild] %.2f ms, %llu quadwords; again as the data before ended elsewhere %lu, as the format was another %lu; new %lu\n", fxb_ns / 1e6, (unsigned long long)fxb_q, fxb_n[0], fxb_n[1], fxb_n[2]); fxb_ns = fxb_q = 0; memset(fxb_n, 0, sizeof fxb_n);
    { extern int rf_on; extern uint64_t rf_ns[2][5], rf_c[2][5]; if (rf_on > 0) for (int k = 0; k < 2; k++) if (rf_c[k][4]) { fprintf(stderr, "  [rfprof] %s:", k ? "off" : "on"); static const char *const n[5] = {"lookup", "one go", "pieces", "tags", "end"};
        for (int j = 0; j < 5; j++) { fprintf(stderr, " %s %.2f ms / %llu,", n[j], rf_ns[k][j] / 1e6, (unsigned long long)rf_c[k][j]); rf_ns[k][j] = rf_c[k][j] = 0; } fprintf(stderr, "\n"); } }
    if (rr_n[0]) fprintf(stderr, "  [refrun] %lu pieces in %lu calls, %lu tags differ\n", rr_n[1], rr_n[0], rr_bad); rr_n[0] = rr_n[1] = 0;
    { extern unsigned long fxw[16][3][4]; for (int k = 0; k < 16; k++) for (int w = 0; w < 3; w++) if (fxw[k][w][0]) { unsigned long *z = fxw[k][w];
        fprintf(stderr, "  [fxwhy] kind %d, %s: %lu transfers, %.1f pieces and %.1f KB each, %lu of an odd shape\n", k, w == 0 ? "begun before, data all here" : w == 1 ? "all here" : "data over several records", z[0], (double)z[1] / z[0], (double)z[2] / z[0], z[3]); memset(z, 0, 4 * sizeof *z); } }
    { extern unsigned long fxz[8][3]; if (fxs[12][0]) { fprintf(stderr, "  [fxstat] blocks: small %lu, all of it the last's data %lu, tried %lu (first seen %lu); transfers by it (aligned, odd, data from before):", fx_r[0], fx_r[2], fx_r[5], fx_r[6]);
        for (int k = 0; k < 8; k++) fprintf(stderr, " %d: %lu %lu %lu,", k, fxz[k][0], fxz[k][1], fxz[k][2]); fprintf(stderr, "\n"); } memset(fxz, 0, sizeof fxz); memset(fx_r, 0, sizeof fx_r); }
    for (int k = 0; k < 16; k++) if (fxs[k][0]) { fprintf(stderr, "  [fxstat] record kind %d: %lu transfers, %.0f quadwords each, records of %.0f; %lu began a texture\n", k, fxs[k][0], (double)fxs[k][1] / fxs[k][0], (double)fxs[k][2] / fxs[k][0], fxs[k][3]); memset(fxs[k], 0, sizeof fxs[k]); }
    if (fx_n[0] || fx_n[1] || fx_no[0] || fx_no[1] || fx_no[2] || fx_ok || fx_bad) fprintf(stderr, "  [fx] put down in one go: %lu texture lists (%lu transfers), %lu blocks of data (%lu transfers), %lu uploads; worked out %lu (%lu kept, %llu KB so far); the usual way: start keeps changing %lu, nothing whole in it %lu, not now %lu; check %lu right, %lu wrong\n",
        fx_n[0], fx_nt[0], fx_n[1], fx_nt[1], fx_ng, fx_built, fx_live, (unsigned long long)(fx_mem >> 10), fx_no[0], fx_no[1], fx_no[2], fx_ok, fx_bad);
    fx_n[0] = fx_n[1] = fx_nt[0] = fx_nt[1] = fx_ng = fx_built = fx_no[0] = fx_no[1] = fx_no[2] = 0;
}

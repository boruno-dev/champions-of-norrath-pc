/* EE hardware registers: timers, interrupt controller, DMA controller, GS privileged registers, vblank.
 * Registers without a model read back what was last written; each address is logged once. */
#include <stdio.h>
#include <stdlib.h>
#include "kernel.h"
#include "gs.h"

uint32_t hw_intc_stat, hw_intc_mask, hw_dmac_stat;
uint32_t hw_intc_edge, hw_dmac_edge;     /* raised since the kernel last delivered them */
uint64_t hw_gs_csr;

static uint32_t io[0x10000 / 4];          /* 0x10000000 - 0x1000ffff, word-indexed */
uint64_t hw_gs_priv[0x2000 / 8];       /* 0x12000000 - 0x12001fff */

/* ---------------- first-access log ---------------- */
static uint32_t seen[8192];
static void note(R5900 *c, uint32_t a, int bits, int write, uint64_t v) {
    if (!k_verbose) return;
    uint32_t key = (a & ~1u) | (write & 1) | 0x80000000u;   /* addresses are aligned: bit 0 carries read/write */
    uint32_t h = (key * 2654435761u) >> 19;
    for (;;) {
        if (seen[h] == key) return;
        if (!seen[h]) break;
        h = (h + 1) & 8191;
    }
    seen[h] = key;
    fprintf(stderr, "[hw] %s%d %08x %s %llx (ra=%08x)\n", write ? "write" : "read", bits, a, write ? "<-" : "->",
            (unsigned long long)v, (uint32_t)c->r[31]);
}

/* ---------------- timers ---------------- */
typedef struct { uint32_t mode, comp, hold, base_count; uint64_t base_ns, last_ticks; } Timer;
static Timer tm[4];
static const double tm_rate[4] = {147456000.0, 9216000.0, 576000.0, 15734.264};
static int timer_index(uint32_t a) {
    switch (a & 0xfffff800u) { case 0x10000000u: return 0; case 0x10000800u: return 1; case 0x10001000u: return 2; case 0x10001800u: return 3; }
    return -1;
}
static uint64_t timer_ticks(Timer *t, uint64_t now) {
    if (!(t->mode & 0x80)) return t->last_ticks;               /* counting stopped */
    return (uint64_t)((double)(now - t->base_ns) * tm_rate[t->mode & 3] / 1e9);
}
static uint32_t timer_period(Timer *t) { return (t->mode & 0x40) ? (t->comp ? t->comp : 0x10000) : 0x10000; }
static uint32_t timer_count(Timer *t, uint64_t now) { return (uint32_t)((t->base_count + timer_ticks(t, now)) % timer_period(t)); }
static void timer_rebase(Timer *t, uint64_t now, uint32_t count) { t->base_count = count & 0xffff; t->base_ns = now; t->last_ticks = 0; }

static void timers_update(uint64_t now) {
    for (int i = 0; i < 4; i++) {
        Timer *t = &tm[i];
        if (!(t->mode & 0x80)) continue;
        uint64_t n = timer_ticks(t, now);
        if (n == t->last_ticks) continue;
        uint64_t v0 = t->base_count + t->last_ticks, v1 = t->base_count + n;
        int cmp = 0, ovf = 0;
        if (t->mode & 0x40) {                                    /* ZRET: counter resets on reaching COMP */
            uint32_t p = timer_period(t);
            cmp = v1 / p != v0 / p;
        } else {
            uint64_t c = t->comp;
            cmp = (v1 >= c && v0 < c) || (v1 - v0 >= 0x10000) || ((v0 >> 16) != (v1 >> 16) && (v1 & 0xffff) >= c);
            ovf = (v0 >> 16) != (v1 >> 16);
        }
        t->last_ticks = n;
        if (n > (1ull << 40)) timer_rebase(t, now, timer_count(t, now));
        uint32_t raise = 0;
        if (cmp && (t->mode & 0x100) && !(t->mode & 0x400)) { t->mode |= 0x400; raise = 1; }
        if (ovf && (t->mode & 0x200) && !(t->mode & 0x800)) { t->mode |= 0x800; raise = 1; }
        if (raise) { __atomic_fetch_or(&hw_intc_stat, 1u << (INTC_TIM0 + i), __ATOMIC_SEQ_CST); __atomic_fetch_or(&hw_intc_edge, 1u << (INTC_TIM0 + i), __ATOMIC_SEQ_CST); }
    }
}

static uint32_t t0_mark;
void hw_t0_mark_now(void) { t0_mark = timer_count(&tm[0], k_now_ns()); }
/* ---------------- vblank ---------------- */
#define VBLANK_PERIOD_NS 16683350ull       /* 59.94 Hz */
#define VBLANK_LEN_NS 1430000ull
static uint64_t next_vbon, next_vbof; uint64_t hw_period = VBLANK_PERIOD_NS;      /* hw_period: shorter while the PC version shows more than 60 pictures a second (hle_fps.c) */
unsigned long long hw_frames;
#ifdef _WIN32
uint64_t hw_next_vblank_ns(void) { return next_vbon; }
#endif

/* The game ahead of the clock (24 Dec). Its vblanks came at the real times, so what a short frame left over was slept away and a single frame of
   40 ms always cost the screen a third vblank. Now, while the game has nothing to do but wait for a vblank, that one may come up to hw_lead
   vblanks early (CON_LEAD; 2 on the Vita, 0: off); they are never late as long as the lead lasts, so a long frame uses it up instead, and the next short ones win it back.
   The game still sees 2 vblanks a frame. The frames finished early wait on the display's side (even_wait). Only in the engine's 30 fps mode
   (hle_fps30 sets lead_sema each frame): loads, movies and menus of another kind run by the real clock. */
int hw_lead = -1; volatile int lead_sema; unsigned long long lead_frame; unsigned long lead_n; static uint64_t lead_by;
int hw_lead_on(void) { if (hw_lead < 0) { const char *e = getenv("CON_LEAD");
#ifdef __vita__
        hw_lead = e ? atoi(e) : 2;
#else
        hw_lead = e ? atoi(e) : 0;
#endif
        if (hw_lead < 0) hw_lead = 0; if (hw_lead > 4) hw_lead = 4; } return hw_lead; }
void hw_update(uint64_t now);
/* kernel.c: no EE thread can run and the main one waits for this semaphore */
void hw_idle(uint64_t now, int sema) {
    if (sema && sema == lead_sema && hw_frames - lead_frame < 4 && now < next_vbon && now + (uint64_t)hw_lead_on() * VBLANK_PERIOD_NS >= next_vbon) {
        if (next_vbof) hw_update(next_vbof);           /* the last one's end first */
        lead_by = next_vbon - now; lead_n++; }
    hw_update(now); }
uint32_t ee_mem_low = ~0u; extern uint8_t *ee_ram;
void hw_update(uint64_t now) {
    if (now + lead_by >= next_vbon) {
        if (now > next_vbon + 10 * hw_period) next_vbon = now;    /* far behind (debugger, load): skip */
        /* atomic: the GS worker thread sets bits here too */
        __atomic_fetch_or(&hw_intc_stat, 1u << INTC_VBON, __ATOMIC_SEQ_CST); __atomic_fetch_or(&hw_intc_edge, 1u << INTC_VBON, __ATOMIC_SEQ_CST);
        __atomic_fetch_or(&hw_gs_csr, 8, __ATOMIC_SEQ_CST);                /* VSINT */
        __atomic_fetch_xor(&hw_gs_csr, 1ull << 13, __ATOMIC_SEQ_CST);      /* FIELD */
        next_vbof = (lead_by ? now : next_vbon) + (hw_period < 4 * VBLANK_LEN_NS ? hw_period / 4 : VBLANK_LEN_NS); lead_by = 0;
        next_vbon += hw_period;
        { uint32_t f; memcpy(&f, ee_ram + 0x483b28, 4); if (f && f < ee_mem_low) ee_mem_low = f; }     /* the game's own free memory (memAlloc's count) */
        hw_frames++; ee_gen = (uint32_t)hw_frames; if (!ee_gen) ee_gen = 1;
        { extern void k_stack_young(uint32_t gen); k_stack_young(ee_gen); }       /* before the new gen is visible to stores */
        memset(ee_pg.ok, 0, EE_TOP >> 12);       /* every page is to be marked again (only this thread sets marks) */
        gsw_vsync();
    }
    if (next_vbof && now >= next_vbof) { __atomic_fetch_or(&hw_intc_stat, 1u << INTC_VBOF, __ATOMIC_SEQ_CST); __atomic_fetch_or(&hw_intc_edge, 1u << INTC_VBOF, __ATOMIC_SEQ_CST); next_vbof = 0; }
    timers_update(now);
}

/* the time in vblanks, in ns: hw_frames whole ones, and what has gone of this one (more than one: not delivered yet) */
int64_t hw_vb_time(void) { return (int64_t)hw_frames * (int64_t)VBLANK_PERIOD_NS + (int64_t)(k_now_ns() + VBLANK_PERIOD_NS - next_vbon); }

/* the same by the vblanks the game has had: while it is ahead, the last one's time */
int64_t hw_vb_game(void) { int64_t t = hw_vb_time(), g = (int64_t)hw_frames * (int64_t)VBLANK_PERIOD_NS; return t > g ? t : g; }

void hw_init(void) {
    next_vbon = k_now_ns() + VBLANK_PERIOD_NS;
    hw_intc_mask = 0;
}

/* ---------------- DMA ---------------- */
static const uint32_t dma_base[10] = {0x10008000, 0x10009000, 0x1000a000, 0x1000b000, 0x1000b400,
                                      0x1000c000, 0x1000c400, 0x1000c800, 0x1000d000, 0x1000d400};
static const char *dma_name[10] = {"VIF0", "VIF1", "GIF", "fromIPU", "toIPU", "SIF0", "SIF1", "SIF2", "fromSPR", "toSPR"};
#define IO(a) io[((a) & 0xffff) >> 2]

static void dma_start(R5900 *c, int ch) {
    uint32_t b = dma_base[ch];
    uint32_t chcr = IO(b), madr = IO(b + 0x10), qwc = IO(b + 0x20) & 0xffff, sadr = IO(b + 0x80) & 0x3ff0;
    int mode = (chcr >> 2) & 3;
    static unsigned long long count[10];
    if (ch == 8 || ch == 9) {
        if (mode != 0) { if (!count[ch]++) fprintf(stderr, "[hw] %s DMA in chain mode not emulated yet\n", dma_name[ch]); }
        else {
            for (uint32_t i = 0; i < qwc * 16; i += 4) {
                uint32_t s = (sadr + i) & 0x3fff;
                if (ch == 8) ee_wr32(c, (madr & 0x7fffffffu) + i, *(uint32_t *)(c->spr + s));
                else *(uint32_t *)(c->spr + s) = ee_rd32(c, (madr & 0x7fffffffu) + i);
            }
            IO(b + 0x10) = madr + qwc * 16; IO(b + 0x80) = sadr + qwc * 16; IO(b + 0x20) = 0;
        }
    } else if (ch <= 2) {
        if (gif_dma(c, ch, chcr, madr, qwc, IO(b + 0x30))) return;   /* runs on the DMA thread: STR stays on until then */
    } else if (!count[ch]++) {
        fprintf(stderr, "[hw] first %s DMA (chcr %08x madr %08x qwc %x): not emulated, data dropped\n",
                dma_name[ch], chcr, madr, qwc);
    }
    (void)chcr;
    hw_dma_done(ch);
}

void hw_dma_done(int ch) {
    __atomic_fetch_and(&IO(dma_base[ch]), ~0x100u, __ATOMIC_SEQ_CST);   /* STR cleared: finished */
    __atomic_fetch_or(&hw_dmac_stat, 1u << ch, __ATOMIC_SEQ_CST);
    __atomic_fetch_or(&hw_dmac_edge, 1u << ch, __ATOMIC_SEQ_CST);
    k_wake();
}

/* ---------------- register access ---------------- */
static uint64_t io_read(R5900 *c, uint32_t a, int bytes) {
    int ti = timer_index(a);
    if (ti >= 0 && (a & 0x7ff) < 0x40) { uint64_t now = k_now_ns();   /* the clock is a system call: for the timers only */
        Timer *t = &tm[ti];
        switch (a & 0x7f0) {
        case 0x00: timers_update(now);
            if (ti == 0 && k_cur_is_decoder()) {   /* see CON_DECODER_ENTRY; its slice of a frame is ~16 ms in timer ticks: here at most CON_TEXDEC_MS (5) */
                static int q8; if (!q8) { double ms = getenv("CON_TEXDEC_MS") ? atof(getenv("CON_TEXDEC_MS")) :
#ifdef __vita__
                    5.0;
#else
                    60.0;      /* a PC unpacks all that is asked for at once: no holes in the ground while the camera turns */
#endif
                    q8 = (int)(16.3 / (ms > 0.5 ? ms : 0.5) * 256); if (q8 < 1) q8 = 1; }
                uint32_t d = ((timer_count(t, now) - t0_mark) & 0xffff) * (uint32_t)q8 >> 8; return d > 0xffff ? 0xffff : d;
            }
            return timer_count(t, now);
        case 0x10: timers_update(now); return t->mode;
        case 0x20: return t->comp;
        case 0x30: return t->hold;
        }
    }
    switch (a) {
    case 0x1000f000: return hw_intc_stat;
    case 0x1000f010: return hw_intc_mask;
    case 0x1000e010: return hw_dmac_stat;
    case 0x1000f230: return IO(a) | 0x70000;            /* SIF SMFLG: IOP up */
    case 0x10003020: return 0;                           /* GIF_STAT: idle */
    case 0x10003800: case 0x10003c00: return 0;          /* VIF0/VIF1_STAT: idle */
    }
    if (bytes == 8) return IO(a) | (uint64_t)IO(a + 4) << 32;
    uint32_t w = IO(a & ~3u) >> ((a & 3) * 8);
    return bytes == 4 ? w : bytes == 2 ? (w & 0xffff) : (w & 0xff);
}

static void io_write(R5900 *c, uint32_t a, uint64_t v, int bytes) {
    uint32_t v32 = (uint32_t)v;
    int ti = timer_index(a);
    if (ti >= 0 && (a & 0x7ff) < 0x40) { uint64_t now = k_now_ns();
        Timer *t = &tm[ti];
        timers_update(now);
        switch (a & 0x7f0) {
        case 0x00: timer_rebase(t, now, v32); return;
        case 0x10: {
            uint32_t cnt = timer_count(t, now);
            uint32_t flags = (t->mode & 0xc00) & ~(v32 & 0xc00);      /* writing 1 clears a flag */
            t->mode = (v32 & 0x3ff) | flags;
            timer_rebase(t, now, cnt);
            return; }
        case 0x20: t->comp = v32 & 0xffff; return;
        case 0x30: t->hold = v32 & 0xffff; return;
        }
    }
    switch (a) {
    case 0x1000f000: __atomic_fetch_and(&hw_intc_stat, ~v32, __ATOMIC_SEQ_CST); return;
    case 0x1000f010: hw_intc_mask ^= v32 & 0x7fff; return;
    case 0x1000e010: {                                   /* the DMA thread sets bits concurrently */
        uint32_t o = __atomic_load_n(&hw_dmac_stat, __ATOMIC_SEQ_CST), n;
        do n = (o & ~(v32 & 0x3ff)) ^ (v32 & 0x3ff0000); while (!__atomic_compare_exchange_n(&hw_dmac_stat, &o, n, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST));
        return; }
    }
    if (bytes == 8) { IO(a) = v32; IO(a + 4) = (uint32_t)(v >> 32); }
    else if (bytes == 4) IO(a) = v32;
    else {
        uint32_t sh = (a & 3) * 8, m = (bytes == 2 ? 0xffffu : 0xffu) << sh;
        IO(a & ~3u) = (IO(a & ~3u) & ~m) | ((v32 << sh) & m);
    }
    for (int ch = 0; ch < 10; ch++)
        if (a == dma_base[ch] && (v32 & 0x100)) dma_start(c, ch);
}

/* VU memories: VU0 code 0x11000000, VU0 data 0x11004000, VU1 code 0x11008000, VU1 data 0x1100c000 */
void dj_drain(void); int dj_vu1_store(uint32_t off, const void *v, int size);
static uint8_t *vu_mem(R5900 *c, uint32_t p, int size) {
    if (p >= 0x11000000u && p + size <= 0x11001000u) return hw_vu0_code + (p & 0xfff);
    if (p >= 0x11004000u && p + size <= 0x11005000u) return c->vu0mem + (p & 0xfff);
    if (p >= 0x11008000u && p < 0x11010000u) { extern void rv_sync_mem(void); dj_drain(); rv_sync_mem(); }     /* VU1: the DMA thread may still be using it */
    if (p >= 0x11008000u && p + size <= 0x1100c000u) return hw_vu1_code + (p & 0x3fff);
    if (p >= 0x1100c000u && p + size <= 0x11010000u) return hw_vu1_data + (p & 0x3fff);
    return 0;
}

void vu0_code_dirty(void), vu1_code_dirty(void);
static void vu_code_written(uint32_t p) {           /* an EE store into VU code memory: translated programs must be looked up again */
    if (p >= 0x11000000u && p < 0x11001000u) vu0_code_dirty();
    else if (p >= 0x11008000u && p < 0x1100c000u) vu1_code_dirty();
}
static uint32_t phys(uint32_t a) { return a >= 0x80000000u ? a & 0x1fffffffu : a & 0x1fffffffu; }

uint64_t ee_hw_read_np(R5900 *c, uint32_t a, int size);
uint64_t ee_hw_read(R5900 *c, uint32_t a, int size) {
    if (--ee_poll_budget < 0) ee_poll(c);
    return ee_hw_read_np(c, a, size);
}
uint64_t ee_hw_read_np(R5900 *c, uint32_t a, int size) {        /* ee.h's load slow path: no interrupt poll */
    uint32_t p = phys(a);
    uint64_t v;
    if (p >= 0x10000000u && p < 0x10010000u) v = io_read(c, p, size);
    else if (p >= 0x12000000u && p < 0x12002000u) {
        if (p == 0x12001000u) v = hw_gs_csr | 0x551b0000ull;            /* CSR: GS revision/id in the top half */
        else v = hw_gs_priv[(p & 0x1fff) >> 3];
        if (size < 8) v = (v >> ((p & 7) * 8)) & (size == 4 ? 0xffffffffull : size == 2 ? 0xffff : 0xff);
    } else if (vu_mem(c, p, size)) { uint8_t *m = vu_mem(c, p, size); v = 0; memcpy(&v, m, size); }
    else if (p >= 0x1fc00000u && p < 0x20000000u) v = 0;              /* BIOS ROM: none */
    else {
        fprintf(stderr, "[hw] read%d of unmapped address %08x (ra=%08x)\n", size * 8, a, (uint32_t)c->r[31]);
        v = 0;
    }
    note(c, p, size * 8, 0, v);
    return v;
}

void ee_hw_write(R5900 *c, uint32_t a, uint64_t v, int size) {
    uint32_t p = phys(a);
    note(c, p, size * 8, 1, v);
    if (p >= 0x10000000u && p < 0x10010000u) io_write(c, p, v, size);
    else if (p >= 0x12000000u && p < 0x12002000u) {
        if (p == 0x12001000u) { __atomic_fetch_and(&hw_gs_csr, ~(v & 0x1f), __ATOMIC_SEQ_CST); if (v & 0x200) __atomic_store_n(&hw_gs_csr, 0, __ATOMIC_SEQ_CST); return; }   /* write 1 clears; RESET */
        if (p == 0x12001010u) hw_gs_imr = (uint32_t)v;                                              /* IMR */
        { static int dl = -1; if (dl < 0) dl = getenv("CON_DISPLOG") != NULL;   /* the game changes the display mode */
          if (dl && p == 0x12000020u && v != hw_gs_priv[4]) fprintf(stderr, "[dl] EE sets mode %llx at vblank %llu + %.1f ms (ra=%08x)\n", (unsigned long long)v, hw_frames, (k_now_ns() + VBLANK_PERIOD_NS - next_vbon) / 1e6, (uint32_t)c->r[31]); }
        hw_gs_priv[(p & 0x1fff) >> 3] = v;
    } else if (p >= 0x1100c000u && p + size <= 0x11010000u && dj_vu1_store(p & 0x3fff, &v, size)) ;   /* VU1 data: queued with the DMA work */
    else if (vu_mem(c, p, size)) { memcpy(vu_mem(c, p, size), &v, size); vu_code_written(p); }
    else fprintf(stderr, "[hw] write%d of unmapped address %08x = %llx (ra=%08x)\n", size * 8, a, (unsigned long long)v, (uint32_t)c->r[31]);
}

void ee_hw_read128(R5900 *c, uint32_t a, q128 *v) {
    uint8_t *m = vu_mem(c, phys(a), 16);
    if (m) { memcpy(v, m, 16); return; }
    v->d[0] = ee_hw_read(c, a, 8);
    v->d[1] = ee_hw_read(c, a + 8, 8);
}
void ee_hw_write128(R5900 *c, uint32_t a, const q128 *v) {
    uint32_t p = phys(a);
    if (p >= 0x1100c000u && p + 16 <= 0x11010000u && dj_vu1_store(p & 0x3fff, v, 16)) return;
    if (vu_mem(c, p, 16)) { memcpy(vu_mem(c, p, 16), v, 16); vu_code_written(p); return; }
    if (p >= 0x10004000u && p < 0x10008000u) {                           /* VIF0/VIF1/GIF/IPU FIFOs */
        static int warned;
        if (!warned++) fprintf(stderr, "[hw] FIFO write at %08x: graphics data dropped until the GS side exists\n", p);
        return;
    }
    ee_hw_write(c, a, v->d[0], 8);
    ee_hw_write(c, a + 8, v->d[1], 8);
}

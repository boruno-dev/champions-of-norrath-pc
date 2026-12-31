/* tools/narrowcheck: runs every function of a generated file twice, as emitted and as tools/narrow.py rewrote it, from the same
   random start states, and compares what each did: its calls (with every register at each call), its stores outside main RAM,
   the main RAM pages it wrote and, when it returned, the whole CPU state. Built for the PC (x86) by run.py with CON_NARROW_TEST
   (EE_PROF counts entries) and CON_SPSLOW (stack stores take the ordinary path, so every RAM store reports its page). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <setjmp.h>
#include <stddef.h>
#include "ee.h"

int ee_poll_budget;
int ee_fexact;                              /* 0: the run-time float switch's fast side (bench variant "before") */
uint32_t ee_prof[65536];
volatile uint32_t ee_fn;
struct EePg ee_pg;

#ifdef NARROW_BENCH
#define NV 8
typedef struct { const char *name; EEFn v[NV]; } Test;
extern const int nvar;
extern const char *const vnames[];
#else
typedef struct { const char *name; EEFn o, n; } Test;
#endif
extern const Test tests[];
extern const int ntests;

static jmp_buf jb;
static uint64_t lg;
static long n_poll, n_enter, n_ops, n_calls;
static uint8_t *pristine, vu0[4096], vu0p[4096], *spr;
static uint8_t touched[8192];
static int tlist[8192], tn;

static inline uint64_t mix(uint64_t x) {
    x ^= x >> 33; x *= 0xff51afd7ed558ccdULL; x ^= x >> 33; x *= 0xc4ceb9fe1a85ec53ULL; x ^= x >> 33; return x;
}
static FILE *trf;
static void L(uint64_t v) { if (trf) fprintf(trf, "%016llx\n", (unsigned long long)v); lg = mix(lg ^ v) + 0x9e3779b97f4a7c15ULL; }
#include <stdarg.h>
static uint8_t *ram;
void ee_lab(const char *f, ...) { if (trf) { const char *w = getenv("NCWATCH"); if (w) fprintf(trf, "@%08x ", *(uint32_t *)(ram + strtoul(w, 0, 16))); va_list ap; va_start(ap, f); vfprintf(trf, f, ap); va_end(ap); } }
static void stop(int why) { longjmp(jb, why); }
static void op(void) { if (++n_ops > 300000) stop(4); }

#ifdef NARROW_BENCH
#define POLL_EVERY 64
#else
#define POLL_EVERY 0
#endif
void ee_poll(R5900 *c) { (void)c; ee_poll_budget = POLL_EVERY; if (++n_poll > 5000 / (POLL_EVERY + 1)) stop(2); }
void ee_test_enter(void) { if (++n_enter > 5000) stop(3); }
static void touch(uint32_t pg) { if (pg < 8192 && !touched[pg]) { touched[pg] = 1; tlist[tn++] = (int)pg; } }
/* random start states give unaligned addresses: a store may run into the next page */
void ee_pg_slow(uint32_t pg) { touch(pg); touch((pg + 1) & 8191); }      /* (not counted by op(): the rewrite has fewer stack stores) */
void ee_trace(R5900 *c, int idx) { (void)c; (void)idx; }

/* Memory: main RAM and its mirrors 0x2..., 0x3... with GUARD bytes around it, and the scratchpad likewise, are linear, for the
   emitted code (which gets here with them) as for a host pointer that runs over the end. ee_xl takes bases up to half a guard
   out. What the rewrite does further out than that faults (outcome 7 + 1): not compared. */
#define GUARD 0x100000
static int in_win(uint32_t a, uint32_t g, uint8_t **p) {
    uint32_t t = a >> 28;
    if (t == 7 || t == 6) { int64_t o = (int64_t)a - 0x70000000; if (o >= -(int64_t)g && o < 0x4000 + (int64_t)g) { *p = spr + o; return 2; } return 0; }
    int64_t o = t == 0 ? (int64_t)a : t == 15 ? (int64_t)(int32_t)a : t == 2 || t == 3 ? (int64_t)(a & 0x0fffffff) : -1ll << 40;
    if (t == 1 || t == 2) { int64_t q = (int64_t)a - ((int64_t)(t + 1) << 28); if (q >= -(int64_t)g) o = q; }
    if (o >= -(int64_t)g && o < 0x02000000 + (int64_t)g) { *p = ram + o; return 1; }
    return 0;
}
static uint8_t *win(uint32_t a, int size, int store) {
    uint8_t *p = 0; int k = in_win(a, GUARD - 64, &p);
    if (k == 1 && store) for (int i = 0; i < size; i += size > 1 ? size - 1 : 1) if (p + i >= ram && p + i < ram + 0x02000000) touch((uint32_t)(p + i - ram) >> 12);
    return k ? p : 0;
}
uint8_t *ee_xl(const R5900 *c, uint32_t a) { uint8_t *p = 0; (void)c; return in_win(a, GUARD / 2, &p) ? p : 0; }
EE_OUT(EE_OUT_IMPL)

uint64_t ee_rd_slow(R5900 *c, uint32_t a, int size) {
    uint8_t *p = win(a, size, 0);
    if (p) { uint64_t v = 0; memcpy(&v, p, (size_t)size); return v; }
    (void)c; op(); uint64_t v = mix(a * 0x100000001ULL + (uint64_t)size);
    if (size < 8) v &= (1ULL << (size * 8)) - 1;
    return v;
}
uint64_t ee_rd_slow_np(R5900 *c, uint32_t a, int size) { return ee_rd_slow(c, a, size); }   /* ee.h's ARM load slow path */
void ee_wr_slow(R5900 *c, uint32_t a, uint64_t v, int size) {
    uint8_t *p = win(a, size, 1);
    if (p) { memcpy(p, &v, (size_t)size); return; }
    (void)c; op(); if (size < 8) v &= (1ULL << (size * 8)) - 1;
    L(a); L(v); L((uint64_t)size);
}
void ee_rd128_slow(R5900 *c, uint32_t a, q128 *v) { uint8_t *p = win(a, 16, 0); if (p) { memcpy(v, p, 16); return; } (void)c; op(); v->d[0] = mix(a); v->d[1] = mix(a + 1ULL); }
void ee_wr128_slow(R5900 *c, uint32_t a, const q128 *v) { uint8_t *p = win(a, 16, 1); if (p) { memcpy(p, v, 16); return; } (void)c; op(); L(a); L(v->d[0]); L(v->d[1]); }

/* as runtime/ee.c */
uint64_t ee_ldu_slow(R5900 *c, uint32_t a) { return ee_ldr_v(c, ee_ldl_v(c, 0, a + 7), a); }
void ee_sdu_slow(R5900 *c, uint32_t a, uint64_t v) { ee_sdl_v(c, v, a + 7); ee_sdr_v(c, v, a); }
uint32_t ee_lwu_slow(R5900 *c, uint32_t a) { return (uint32_t)ee_lwr_v(c, ee_lwl_v(c, 0, a + 3), a); }
void ee_swu_slow(R5900 *c, uint32_t a, uint32_t v) { ee_swl_v(c, v, a + 3); ee_swr_v(c, v, a); }

static void regs_log(R5900 *c) {
    for (int i = 1; i < 32; i++) { L(c->r[i]); L(c->rh[i]); }
    L(c->hi); L(c->lo); L(c->hi1); L(c->lo1); L(c->sa);
    for (int i = 0; i < 32; i++) L(c->fpr[i].u);
    L(c->fcr31);
}
/* a value of one of the shapes registers hold: sign-extended 32-bit (canonical), zero-extended, any 64-bit, small, RAM pointer */
static uint64_t pick(uint64_t h) {
    uint64_t v = h >> 8;
#ifdef NARROW_BENCH
    if ((h & 7) < 4) h = h & 1 ? 5 : 4;              /* (what the game has: pointers and small numbers) */
#endif
    if ((h & 7) > 4 && !(h >> 56 & 7)) {             /* into the mirrors and the scratchpad */
        uint32_t a = (uint32_t)(v % 0x01ff0000u) & ~3u;
        switch (h >> 60) { case 0: case 1: case 2: case 3: case 4: case 5: case 6: case 7: case 8: return 0x30000000u | a; case 9: case 10: return 0x20000000u | a;
                           default: return 0x70000000u | (a & 0x3fff); }
    }
    switch (h & 7) {
    case 0: case 1: return (uint64_t)(int64_t)(int32_t)(uint32_t)v;
    case 2: return (uint32_t)v;
    case 3: return v * 0x9e3779b97f4a7c15ULL;
    case 4: return v & 63;
    default: return (v % 0x01ff0000u) & ~3u;
    }
}
#ifdef NARROW_ABI
/* the calling-convention check (run.py --abi): after every call the dead registers get marked values (the same in both runs, so
   a function that reads one behaves differently from the emitted code, whose c->r[] has the mark); a call is logged with the
   arguments the callee may read, minus those that hold a mark in the emitted code's run (its dead registers) */
#define MARK 0x5ead0000u
int ee_noslot;                         /* the emitted code's dropped saves go to C variables, not to the stack (run.py put_back) */
void ee_kept(R5900 *c, uint64_t *r, uint32_t *f, int back, uint32_t not) {
    static const int k[9] = {16, 17, 18, 19, 20, 21, 22, 23, 30};
    for (int i = 0; i < 9; i++) if (back) { if (!((not >> k[i]) & 1)) c->r[k[i]] = r[i]; } else r[i] = c->r[k[i]];
    for (int i = 0; i < 12; i++) if (back) c->fpr[20 + i].u = f[i]; else f[i] = c->fpr[20 + i].u;
}
static uint32_t n_mark; static int second; static uint32_t rec[4096][2];
void ee_poison(R5900 *c) {
    static const int clob[] = {1, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 24, 25};
    n_mark++;
    for (unsigned k = 0; k < sizeof clob / sizeof clob[0]; k++) { uint64_t h = mix(n_mark * 64ULL + k); c->r[clob[k]] = (uint64_t)(MARK | (h & 0xffff)) << 32 | MARK | (uint32_t)(h >> 16 & 0xffff); }
    for (int k = 2; k < 20; k++) c->fpr[k].u = MARK | (uint32_t)(mix(n_mark * 64ULL + 32 + k) & 0xffff);
    uint64_t h = mix(n_mark * 64ULL + 63);
    c->hi = h; c->lo = mix(h); c->hi1 = mix(h + 1); c->lo1 = mix(h + 2); c->fcr31 = h & 1 ? c->fcr31 | FPU_C : c->fcr31 & ~FPU_C;
}
void stub_abi(R5900 *c, uint32_t id, uint32_t gm, uint32_t fm) {
    op(); if (++n_calls > 2000) stop(5);
    uint32_t *m = rec[n_calls];
    if (!second) {
        m[0] = m[1] = 0;
        for (int i = 1; i < 32; i++) if (((gm >> i) & 1) && ((uint32_t)c->r[i] & 0xffff0000u) != MARK) m[0] |= 1u << i;
        for (int i = 0; i < 32; i++) if (((fm >> i) & 1) && (c->fpr[i].u & 0xffff0000u) != MARK) m[1] |= 1u << i;
    }
    L(0xca11000000000000ULL + id);
    for (int i = 1; i < 32; i++) if ((m[0] >> i) & 1) L(c->r[i]);
    for (int i = 0; i < 32; i++) if ((m[1] >> i) & 1) L(c->fpr[i].u);
    L(c->r[29]); L(c->r[28]);
    uint64_t h = lg;
    ee_poison(c);
    h = mix(h); c->r[2] = pick(h); h = mix(h); c->r[3] = pick(h);
    for (int i = 0; i < 2; i++) { h = mix(h); c->fpr[i].f = (float)((int64_t)(h % 2000001) - 1000000) / 1000.0f; }
}
void stub_call(R5900 *c, uint32_t id) { stub_abi(c, id, 0x00000ff0u, 0x000ff000u); }
void ee_premark(R5900 *c, uint32_t through) {          /* v0, v1, f0, f1 before a call that must not count on them */
    for (int k = 0; k < 4; k++) if (!((through >> k) & 1)) {
        uint64_t h = mix(n_mark * 64ULL + 50 + (uint64_t)k);
        if (k < 2) c->r[2 + k] = (uint64_t)(MARK | (h & 0xffff)) << 32 | MARK | (uint32_t)(h >> 16 & 0xffff); else c->fpr[k - 2].u = MARK | (uint32_t)(h & 0xffff);
    }
}
void ee_call_tail(R5900 *c, uint32_t a) {               /* a jump through a register: the kept registers must be the caller's again */
    static const int k[9] = {16, 17, 18, 19, 20, 21, 22, 23, 30};
    for (int i = 0; i < 9; i++) L(c->r[k[i]]);
    for (int i = 20; i < 32; i++) L(c->fpr[i].u);
    stub_call(c, a); stop(6);
}
void ee_call_none(R5900 *c, uint32_t a) { (void)c; L(a); stop(6); }        /* a switch without that case: never in the game */
#define regs_log(c) ((void)0)
#elif defined(NARROW_BENCH)
void stub_call(R5900 *c, uint32_t id) {          /* cheap: the generated code is what is timed */
    op(); if (++n_calls > 2000) stop(5);
    uint32_t h = (id + (uint32_t)n_calls) * 0x9e3779b9u; h ^= h >> 15; h *= 0x85ebca6bu;
    lg = (lg ^ id ^ (uint32_t)c->r[29]) * 0x100000001b3ull;
    c->r[2] = h & 0x10000 ? (h >> 4) % 0x01ff0000u & ~15u : h >> 26; c->r[3] = h & 0x20000 ? (h >> 5) % 0x01ff0000u & ~15u : h >> 25 & 63;
}
#else
void stub_call(R5900 *c, uint32_t id) {
    op(); if (++n_calls > 2000) stop(5);
    L(0xca11000000000000ULL + id);
    regs_log(c);
    static const int clob[] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 24, 25};
    uint64_t h = lg;
    for (unsigned k = 0; k < sizeof clob / sizeof clob[0]; k++) { h = mix(h + k); c->r[clob[k]] = pick(h); }
    c->hi = mix(h + 100); c->lo = mix(h + 101);
}
#endif
void ee_call(R5900 *c, uint32_t addr) { stub_call(c, addr); }
void ee_syscall(R5900 *c) { stub_call(c, 0x5c); }
void ee_break(R5900 *c) { regs_log(c); stop(6); }
void ee_unimpl(R5900 *c, uint32_t addr, uint32_t word) { L(addr); L(word); regs_log(c); stop(7); }
uint32_t ee_mfc0(R5900 *c, int reg) { (void)c; return (uint32_t)mix(0xc0 + (uint64_t)reg); }
void ee_mtc0(R5900 *c, int reg, uint32_t v) { (void)c; L(0xc1); L((uint64_t)reg); L(v); }
void ee_cop0_op(R5900 *c, uint32_t op_) { regs_log(c); L(op_); }
static void vcall(R5900 *c, int imm) { L(0xcab); L((uint64_t)imm); for (int i = 0; i < 32; i++) for (int k = 0; k < 4; k++) L(c->vf[i].u[k]); }
void vu0_vcallms(R5900 *c, int dest, int ft, int fs, int fd, int bc, int fsf, int ftf, int imm) {
    (void)dest; (void)ft; (void)fs; (void)fd; (void)bc; (void)fsf; (void)ftf; vcall(c, imm); }
void vu0_vcallmsr(R5900 *c, int dest, int ft, int fs, int fd, int bc, int fsf, int ftf, int imm) {
    (void)dest; (void)ft; (void)fs; (void)fd; (void)bc; (void)fsf; (void)ftf; vcall(c, imm + 0x10000); }
int ee_cpcond0(R5900 *c) { (void)c; L(0xcc0); return (int)(lg & 1); }

static void init_state(R5900 *c, uint64_t seed) {
    memset(c, 0, sizeof *c);
    uint64_t h = seed;
    for (int i = 1; i < 32; i++) { h = mix(h + i); c->r[i] = pick(h); h = mix(h); c->rh[i] = h; }
    c->r[29] = 0x01f00000u - ((h >> 20) & 0xff0);                 /* sp */
    h = mix(h); c->r[28] = (h % 0x01ff0000u) & ~15u;                /* gp */
    h = mix(h); c->hi = h; h = mix(h); c->lo = h; h = mix(h); c->hi1 = h; h = mix(h); c->lo1 = h; c->sa = (uint32_t)h & 127;
    for (int i = 0; i < 32; i++) { h = mix(h); float f = (float)((int64_t)(h % 2000001) - 1000000) / 1000.0f; c->fpr[i].f = f; }
    h = mix(h); c->fcr31 = (h & 1) ? FPU_C : 0;
    for (int i = 1; i < 32; i++) for (int k = 0; k < 4; k++) { h = mix(h); c->vf[i].f[k] = (float)((int64_t)(h % 20001) - 10000) / 100.0f; }
    c->vf[0].f[3] = 1.0f;
    for (int i = 0; i < 16; i++) { h = mix(h); c->vi[i] = (uint32_t)h & 0xffff; }
    c->vi[0] = 0;
}

typedef struct { int why; uint64_t log, mem; R5900 c; } Res;
#ifdef NARROW_ABI
/* the caller of the function sees: v0, v1, f0, f1, the kept registers, VU0, the FPU accumulator */
static const char *abi_diff(const R5900 *a, const R5900 *b) {
    static char t[96];
    for (int i = 0; i < 32; i++) {
        int kept = (i >= 16 && i < 24) || (i >= 28 && i < 31);
        if ((kept || i == 2 || i == 3) && a->r[i] != b->r[i]) { sprintf(t, "register r%d %016llx vs %016llx", i, (unsigned long long)a->r[i], (unsigned long long)b->r[i]); return t; }
        if (kept && a->rh[i] != b->rh[i]) { sprintf(t, "high half of r%d", i); return t; }
        if ((i < 2 || i >= 20) && a->fpr[i].u != b->fpr[i].u) { sprintf(t, "register f%d %08x vs %08x", i, a->fpr[i].u, b->fpr[i].u); return t; }
    }
    if (memcmp(&a->facc, &b->facc, sizeof a->facc)) return "facc";
    if (memcmp(a->vf, b->vf, sizeof a->vf) || memcmp(a->vi, b->vi, sizeof a->vi)) return "VU0 registers";
    return 0;
}
#endif
static uint8_t *snap; static int snap_list[8192], snap_n;
static int check_all; static long unmarked;
#ifndef NARROW_BENCH
#include <windows.h>
static void faulted(void) { stop(8); }
static LONG CALLBACK on_fault(EXCEPTION_POINTERS *x) {              /* an access far outside: ends the run */
    if (x->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION) return EXCEPTION_CONTINUE_SEARCH;
    uint8_t *a = (uint8_t *)x->ExceptionRecord->ExceptionInformation[1];
    if (!(a >= ram - 0x40000000ll && a < ram + 0x80000000ll) && !(a >= spr - 0x40000000ll && a < spr + 0x40000000ll)) return EXCEPTION_CONTINUE_SEARCH;
    x->ContextRecord->Rip = (DWORD64)(uintptr_t)faulted; x->ContextRecord->Rsp = (x->ContextRecord->Rsp & ~15ull) - 40;
    return EXCEPTION_CONTINUE_EXECUTION;
}
static uint8_t *zone(size_t size) {                                 /* 1 GB before, 2 GB after: nothing there but the zone itself */
    uint8_t *p = VirtualAlloc(0, 0xc0000000ull, MEM_RESERVE, PAGE_NOACCESS);
    if (!p || !VirtualAlloc(p + 0x40000000 - GUARD, size + 2 * GUARD, MEM_COMMIT, PAGE_READWRITE)) { printf("no memory\n"); exit(2); }
    return p + 0x40000000;
}
#endif

static void run(EEFn f, const R5900 *in, Res *res) {
    for (int k = 0; k < tn; k++) { memcpy(ram + (size_t)tlist[k] * 4096, pristine + (size_t)tlist[k] * 4096, 4096); touched[tlist[k]] = 0; }
    tn = 0;
    memcpy(vu0, vu0p, sizeof vu0); memset(spr - GUARD, 0, 0x4000 + 2 * GUARD); memset(ram - GUARD, 0, GUARD); memset(ram + 0x02000000, 0, GUARD);
    static R5900 c;
    c = *in; c.ram = ram; c.spr = spr; c.vu0mem = vu0;
    lg = 0; n_poll = n_enter = n_ops = n_calls = 0; ee_poll_budget = 0;
#ifdef NARROW_ABI
    n_mark = 0;
    uint32_t sp = (uint32_t)in->r[29], dead = sp - 0x100000;      /* below $sp: dead once the function has returned */
#endif
    int why = setjmp(jb);
    if (!why) f(&c);
    res->why = why; res->log = lg; res->c = c;
    /* the pages written, in address order */
    uint64_t m = 0;
    for (int p = 0; p < 8192; p++) if (touched[p]) {
#ifdef NARROW_ABI
        uint32_t pa = (uint32_t)p * 4096;
        if ((pa + 4096 > dead && pa <= sp) || !memcmp(ram + pa, pristine + pa, 4096)) continue;     /* (marked, not written: ee_pg_slow) */
#endif
        m = mix(m ^ (uint64_t)p);
        const uint64_t *w = (const uint64_t *)(ram + (size_t)p * 4096);
        for (int k = 0; k < 512; k++) m = mix(m ^ w[k]) + (uint64_t)k;
    }
#ifdef NARROW_ABI
    for (uint32_t x = sp; x < (sp & ~4095u) + 4096; x += 8) m = mix(m ^ *(const uint64_t *)(ram + x)) + x;      /* the caller's part of its page */
#endif
    const uint64_t *w = (const uint64_t *)vu0;
    for (int k = 0; k < 512; k++) m = mix(m ^ w[k]) + (uint64_t)k;
    for (int g = 0; g < 3; g++) {                                  /* the guard zones, the scratchpad */
        const uint64_t *z = (const uint64_t *)(g == 0 ? ram - GUARD : g == 1 ? ram + 0x02000000 : spr - GUARD);
        for (int k = 0; k < (g < 2 ? GUARD : 0x4000 + 2 * GUARD) / 8; k++) if (z[k]) m = mix(m ^ z[k]) + (uint64_t)(k + g * 0x1000000);
    }
    res->mem = m;
    if (check_all) for (int p = 0; p < 8192; p++) if (!touched[p] && memcmp(ram + (size_t)p * 4096, pristine + (size_t)p * 4096, 4096)) {
        if (res->why != 8 && !unmarked++) for (int k = 0; k < 4096; k += 4) {                 /* a store without its page check */
            uint32_t x, y; memcpy(&x, pristine + (size_t)p * 4096 + k, 4); memcpy(&y, ram + (size_t)p * 4096 + k, 4);
            if (x != y) { printf("  not marked: %08x: %08x (was %08x), sp %08x gp %08x, outcome %d\n", p * 4096 + k, y, x, (uint32_t)in->r[29], (uint32_t)in->r[28], res->why); break; }
        }
        touch((uint32_t)p);
    }
}

#ifdef NARROW_BENCH
/* the Vita / Vita3K timing build (bench.py): every function from the same start states, as emitted and as narrowed, timed
   pass by pass; both passes start from the same RAM and must end with the same calls, stores and RAM */
#include <psp2/kernel/processmgr.h>
int main(void) {
    FILE *o = fopen("ux0:data/conr/bench.txt", "w");
    const int K = 8, R = 5;
    ram = (uint8_t *)(((uintptr_t)malloc(0x02000000 + 2 * GUARD + 4096) + 4095) & ~(uintptr_t)4095) + GUARD; pristine = malloc(0x02000000);
    spr = (uint8_t *)(((uintptr_t)calloc(1, 0x4000 + 2 * GUARD + 64) + 63) & ~(uintptr_t)63) + GUARD;
    uint32_t *pw = (uint32_t *)pristine;
    for (uint32_t i = 0; i < 0x02000000 / 4; i++) {                 /* mostly pointers (16-byte aligned: ldrd), small numbers, floats */
        uint64_t h = mix(i + 12345);
        pw[i] = (h & 7) < 5 ? (uint32_t)((h >> 8) % 0x01ff0000u) & ~15u : (h & 7) < 7 ? (uint32_t)(h >> 40) & 0xf0 : 0x3f000000u | (uint32_t)(h >> 40);
    }
    for (int i = 0; i < 4096; i++) vu0p[i] = (uint8_t)mix(i + 777);
    for (int i = 0; i < 8192; i++) ee_pg.ok[i] = 1;        /* stores take the fast path */
    R5900 *ins = malloc(sizeof(R5900) * (size_t)ntests * K);
    for (int t = 0; t < ntests; t++) {
        uint64_t hs = 0; for (const char *p = tests[t].name; *p; p++) hs = mix(hs ^ (uint8_t)*p);
        for (int s = 0; s < K; s++) init_state(&ins[t * K + s], hs + (uint64_t)s * 0x1234567ULL);
    }
    fprintf(o, "functions %d, start states %d each\n", ntests, K); fflush(o);
    static R5900 c;
    const char *const *vn = vnames;
    uint64_t tot[NV] = {0}, ref_logs = 0, ref_m = 0; int bad = 0;
    for (int r = 0; r < R; r++) for (int vv = 0; vv < nvar; vv++) {
        int v = (vv + r) % nvar;
        memcpy(ram, pristine, 0x02000000); memcpy(vu0, vu0p, sizeof vu0); memset(spr, 0, 0x4000);
        uint64_t logs = 0; long ret = 0, polls = 0, calls = 0;
        uint64_t t0 = sceKernelGetProcessTimeWide();
        for (int t = 0; t < ntests; t++) for (int s = 0; s < K; s++) {
            c = ins[t * K + s]; c.ram = ram; c.spr = spr; c.vu0mem = vu0;
            lg = 0; n_poll = n_enter = n_ops = n_calls = 0; ee_poll_budget = POLL_EVERY;
            if (!setjmp(jb)) { tests[t].v[v](&c); ret++; }
            logs = mix(logs ^ lg); polls += n_poll * POLL_EVERY; calls += n_calls;
        }
        uint64_t us = sceKernelGetProcessTimeWide() - t0;
        uint64_t m = 0; const uint64_t *w = (const uint64_t *)ram;
        for (size_t k = 0; k < 0x02000000 / 8; k += 7) m = mix(m ^ w[k]);
        if (r) tot[v] += us;                          /* pass 0: Vita3K also compiles the code */
        if (!r && !vv) { ref_logs = logs; ref_m = m; } else if (logs != ref_logs || m != ref_m) bad++;
        fprintf(o, "pass %d %s: %llu us, returned %ld, loops %ld, calls %ld, log %08x, RAM %08x\n", r, vn[v],
               (unsigned long long)us, ret, polls, calls, (unsigned)logs, (unsigned)m);
        fflush(o);
    }
    for (int v = 0; v < nvar; v++)
        fprintf(o, "total %s: %llu us (%+.1f%%)\n", vn[v], (unsigned long long)tot[v], 100.0 * ((double)tot[v] - (double)tot[0]) / (double)tot[0]);
    fprintf(o, "(totals leave out pass 0; %% against the first line)\n%d of %d passes ended with another log or RAM (the calling-convention variants leave other values in dead registers and stack slots)\ndone\n",
            bad, R * nvar - 1);
    fclose(o);
    return 0;
}
#else
int main(int argc, char **argv) {
    int K = argc > 1 ? atoi(argv[1]) : 20, verbose = argc > 2 ? atoi(argv[2]) : 0;
    ram = zone(0x02000000); spr = zone(0x4000); AddVectoredExceptionHandler(1, on_fault); pristine = malloc(0x02000000); snap = malloc(0x02000000);
    uint32_t *pw = (uint32_t *)pristine;
    for (uint32_t i = 0; i < 0x02000000 / 4; i++) {
        uint64_t h = mix(i + 12345);
        pw[i] = (h & 3) == 0 ? (uint32_t)((h >> 8) % 0x01ff0000u) & ~3u : (h & 3) == 1 ? (uint32_t)(h >> 40) & 0xff : (uint32_t)(h >> 16);
        if ((h & 3) == 0 && !(h >> 60)) pw[i] |= h >> 59 & 1 ? 0x30000000u : 0x20000000u;
    }
    memcpy(ram, pristine, 0x02000000);
    for (int i = 0; i < 4096; i++) vu0p[i] = (uint8_t)mix(i + 777);
    long bad = 0, runs = 0, returned = 0, stopped[16] = {0}, n_far = 0, skipped = 0, untested = 0;
    static Res a, b;
    const char *trn = getenv("NCTRACE");
    for (int t = 0; t < ntests; t++) {
        uint64_t hs = 0; for (const char *p = tests[t].name; *p; p++) hs = mix(hs ^ (uint8_t)*p);
        int fbad = 0; long sk0 = skipped;
        for (int s = 0; s < K && (!fbad || getenv("NCALL")); s++) {
            static R5900 in;
            init_state(&in, hs + (uint64_t)s * 0x1234567ULL);
#ifdef NARROW_ABI
            static Res x;
            second = 0; ee_noslot = 0; run(tests[t].o, &in, &x); ee_noslot = 1;      /* with the slots: only counted, below */
#endif
            if (trn && !strcmp(trn, tests[t].name)) trf = fopen("trace_o.txt", "w");
            run(tests[t].o, &in, &a);
            if (trf) { fclose(trf); trf = fopen("trace_n.txt", "w"); }
#ifdef NARROW_ABI
            if (a.why != x.why || a.log != x.log || a.mem != x.mem || (!a.why && abi_diff(&a.c, &x.c))) skipped++;
#endif
            if (verbose) { snap_n = 0; for (int p = 0; p < 8192; p++) if (touched[p]) { memcpy(snap + (size_t)snap_n * 4096, ram + (size_t)p * 4096, 4096); snap_list[snap_n++] = p; } }
#ifdef NARROW_ABI
            second = 1;
#endif
            check_all = s < 4; long um = unmarked;
            run(tests[t].n, &in, &b); check_all = 0;
            if (trf) { fclose(trf); trf = 0; }
            runs++; if (!a.why) returned++; else stopped[a.why & 15]++;
            const char *what = 0; int reg = -1;
            if (b.why == 8) { n_far++; continue; }
            if (unmarked != um) what = "page not marked";
            else if (a.why != b.why) what = "outcome";
            else if (a.log != b.log) what = "calls/stores";
            else if (a.mem != b.mem) what = "RAM";
#ifdef NARROW_ABI
            else if (!a.why) what = abi_diff(&a.c, &b.c);
#endif
            else if (!a.why) {
                for (int i = 0; i < 32 && reg < 0; i++) if (a.c.r[i] != b.c.r[i]) reg = i;
                if (reg >= 0) what = "register";
                else if (memcmp(&a.c, &b.c, offsetof(R5900, ram))) what = "other state";
            }
            if (what) {
                bad += !fbad; if (fbad++) continue;
                printf("MISMATCH %s seed %d: %s", tests[t].name, s, what);
                if (reg >= 0) printf(" r%d %016llx vs %016llx", reg, (unsigned long long)a.c.r[reg], (unsigned long long)b.c.r[reg]);
                if (!strcmp(what, "outcome")) printf(" (%d vs %d)", a.why, b.why);
                printf("\n");
                if (verbose && !strcmp(what, "RAM")) {
                    int shown = 0;
                    for (int k = -GUARD; k < 0x4000 + GUARD && shown < 12; k += 4) if (*(uint32_t *)(spr + k)) { printf("  spr %x: %08x\n", k, *(uint32_t *)(spr + k)); shown++; }
                    for (int q = 0; q < snap_n && shown < 12; q++) {
                        int p = snap_list[q];
                        if (!touched[p]) { printf("  page %x written by the first run only\n", p); shown++; continue; }
                        for (int k = 0; k < 4096 && shown < 12; k += 4) {
                            uint32_t x, y; memcpy(&x, snap + (size_t)q * 4096 + k, 4); memcpy(&y, ram + (size_t)p * 4096 + k, 4);
                            if (x != y) { printf("  %08x: %08x vs %08x (pristine %08x)\n", p * 4096 + k, x, y, *(uint32_t *)(pristine + (size_t)p * 4096 + k)); shown++; }
                        }
                    }
                }
            }
        }
        if (skipped > sk0) { untested++; if (skipped - sk0 > K / 4) printf("slots %s: %ld of %d runs read or overwrite a save slot\n", tests[t].name, skipped - sk0, K); }
        if (fbad > 1) printf("  %s: %d of %d runs\n", tests[t].name, fbad, K);
        if (verbose > 1) printf("%s ok\n", tests[t].name);
    }
    printf("functions %d, runs %ld (returned %ld; stopped: polls %ld, recursion %ld, ops %ld, calls %ld, break/unimpl %ld), too far out %ld, slot-dependent runs %ld in %ld functions, mismatching functions %ld\n",
           ntests, runs, returned, stopped[2], stopped[3], stopped[4], stopped[5], stopped[6] + stopped[7], n_far, skipped, untested, bad);
    return bad ? 1 : 0;
}
#endif

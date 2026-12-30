/* Runtime for recompiled R5900 (PS2 EE) code: CPU state, memory access, and instruction helpers.
 * Portable C99: no __int128 (the PS Vita's 32-bit ARM compiler has none), little-endian host assumed
 * (x86 and ARM are, like the EE). */
#pragma once
#include <stdint.h>
#include <string.h>
#include <math.h>

typedef union { float f; uint32_t u; int32_t s; } fpr_t;
typedef union { float f[4]; uint32_t u[4]; int32_t s[4]; } vf_t;
typedef union { uint8_t b[16]; int8_t sb[16]; uint16_t h[8]; int16_t sh[8]; uint32_t w[4]; int32_t sw[4]; uint64_t d[2]; } q128;

typedef struct R5900 {
    uint64_t r[32];        /* GPR bits 0..63 (r[0] is never written) */
    uint64_t rh[32];       /* GPR bits 64..127 (MMI / LQ / SQ) */
    uint64_t hi, lo, hi1, lo1;
    uint32_t sa, pc;
    fpr_t fpr[32];
    float facc;
    uint32_t fcr31;
    vf_t vf[32];           /* VU0 float registers; vf[0] = (0,0,0,1) */
    vf_t vacc;
    uint32_t vi[16];
    float vq, vI;
    uint32_t vstatus, vmac, vclip, vR, vcmsar0;
    uint32_t cop0[32];
    uint8_t *ram;          /* 32 MB main RAM */
    uint8_t *spr;          /* 16 KB scratchpad at 0x70000000 */
    uint8_t *vu0mem;       /* 4 KB VU0 data memory */
} R5900;

typedef void (*EEFn)(R5900 *);
typedef struct { uint32_t addr; EEFn fn; const char *name; } EEFunc;
extern const EEFunc ee_func_table[];
extern const int ee_func_count;

#define FPU_C (1u << 23)

/* interrupt / thread-switch point at every loop head of the generated code */
extern int ee_poll_budget;
void ee_poll(R5900 *c);
/* per-function call counters (index = position in ee_func_table), read by the watchdog */
extern uint32_t ee_prof[];
extern volatile uint32_t ee_fn;              /* eesamp.c: the last game function entered */
#ifdef CON_PROF_EXCL   /* profiling build only (vita/build_prof): ee_fn returns to the caller when a function returns */
static inline void ee_fn_back(uint32_t *p) { ee_fn = *p; }
#define EE_PROF(i) uint32_t ee_fn_prev __attribute__((cleanup(ee_fn_back))) = ee_fn; (ee_prof[i]++, ee_fn = (i))
#elif defined(CON_NARROW_TEST)   /* tools/narrowcheck: counts function entries to stop runaway recursion */
void ee_test_enter(void);
#define EE_PROF(i) (ee_prof[i]++, ee_fn = (i), ee_test_enter())
#elif defined(__arm__) && !defined(CON_EEPROF)   /* Vita release (22 Dec): only engineFrameEnd is counted (game frames); -DCON_EEPROF
    brings back the counts of every function and the EE sampler's function names (two stores and a load in every call) */
#define EE_PROF_FRAME 1319
#define EE_PROF(i) do { if ((i) == EE_PROF_FRAME) ee_prof[i]++; } while (0)
#else
#define EE_PROF(i) (ee_prof[i]++, ee_fn = (i))
#endif
void ee_trace(R5900 *c, int idx);           /* logs a call of a function listed in tools/trace.txt */
#define EE_POLL(c) do { if (--ee_poll_budget < 0) ee_poll(c); } while (0)

/* ---- implemented in ee.c ---- */
void ee_call(R5900 *c, uint32_t addr);
void ee_syscall(R5900 *c);
/* the game's one setjmp (megatileGenerate, the maker of the random maps: a layout that does not work out starts over by longjmp). The
   game's own code saves and restores the PS2 registers; these take the host's stack back with them (runtime/hle_game.c, tools/hle_patch.py) */
#ifdef __arm__
int ee_setjmp(uint32_t *b) __attribute__((returns_twice)); void ee_longjmp(uint32_t *b) __attribute__((noreturn));
extern uint32_t ee_jb[32];
#else
#ifdef __aarch64__                          /* no built-in one there */
#include <setjmp.h>
#define ee_setjmp(b) _setjmp(b)
#define ee_longjmp(b) longjmp(b, 1)
extern jmp_buf ee_jb;
#else
#define ee_setjmp(b) __builtin_setjmp(b)
#define ee_longjmp(b) __builtin_longjmp(b, 1)
extern void *ee_jb[8];
#endif
#endif
void ee_break(R5900 *c);
void ee_unimpl(R5900 *c, uint32_t addr, uint32_t word);
uint32_t ee_mfc0(R5900 *c, int reg);
void ee_mtc0(R5900 *c, int reg, uint32_t v);
void ee_cop0_op(R5900 *c, uint32_t word);
int ee_cpcond0(R5900 *c);
uint64_t ee_hw_read(R5900 *c, uint32_t a, int size);
void ee_hw_write(R5900 *c, uint32_t a, uint64_t v, int size);
void ee_hw_read128(R5900 *c, uint32_t a, q128 *v);
void ee_hw_write128(R5900 *c, uint32_t a, const q128 *v);
void vu0_vcallms(R5900 *c, int dest, int ft, int fs, int fd, int bc, int fsf, int ftf, int imm);
void vu0_vcallmsr(R5900 *c, int dest, int ft, int fs, int fd, int bc, int fsf, int ftf, int imm);

/* ---------------- memory ---------------- */
/* (24 Dec) The PS2 has 32 MB. 8 MB more lie behind them for the cache of unpacked textures (runtime/hle_game.c, CON_TEXCACHE), so the game's own 32 MB have
   room for the levels; the game is not told (GetMemorySize, the stacks: still 32 MB). EE_PAGES: entries of the tables by page, a power of 2 (addresses are masked with it) */
#define EE_TOP 0x02800000u
#define EE_PAGES 16384
extern uint32_t ee_gen, ee_pgw[EE_PAGES];   /* gif.c: the vblank each 4 KB page of RAM was last written (graphics data by reference) */
extern uint8_t ee_watch[EE_PAGES]; void ee_watch_all(uint32_t pg);   /* gif.c: pages whose stores are noted one by one (kept copies): 0, or the slot */
extern uint32_t ee_infl[EE_PAGES]; void ee_infl_wait(uint32_t pg);   /* gif.c: queued graphics jobs reading a page in place: a write waits */
#define EE_PGW(c, p) do { size_t o_ = (size_t)((uint8_t *)(p) - (c)->ram); if (o_ < EE_TOP) { \
    if (__builtin_expect(ee_infl[o_ >> 12] != 0, 0)) ee_infl_wait((uint32_t)(o_ >> 12)); ee_pgw[o_ >> 12] = ee_gen; if (__builtin_expect(ee_watch[o_ >> 12], 0)) ee_watch_all((uint32_t)(o_ >> 12)); } } while (0)
static inline uint8_t *ee_ptr(R5900 *c, uint32_t a) {
    if (a < EE_TOP) return c->ram + a;
    uint32_t seg = a >> 28;
    if (seg == 7) return (a & 0x0fffc000u) == 0 ? c->spr + (a & 0x3fff) : 0;
    if (seg == 2 || seg == 3) a &= 0x0fffffffu;          /* uncached / accelerated mirrors */
    else if (seg >= 8) a &= 0x1fffffffu;                 /* kseg0 / kseg1 */
    return a < EE_TOP ? c->ram + a : 0;
}
#define EE_RD(T, N, SZ) static inline T ee_rd##N(R5900 *c, uint32_t a) { \
    uint8_t *p = ee_ptr(c, a); T v; \
    if (p) { memcpy(&v, p, sizeof v); return v; } return (T)ee_hw_read(c, a, SZ); }
#define EE_WR(T, N, SZ) static inline void ee_wr##N(R5900 *c, uint32_t a, T v) { \
    uint8_t *p = ee_ptr(c, a); if (p) { EE_PGW(c, p); memcpy(p, &v, sizeof v); } else ee_hw_write(c, a, v, SZ); }
#ifndef CON_SLOWRD
/* Game code: main RAM inline (4 instructions a load), everything else (mirrors, scratchpad, hardware) out of line in
   ee.c (ee_rd_slow...): the same results as ee_ptr, without its segment decoding copied into every access.
   CON_SLOWRD (build flag): the old inline forms. */
uint64_t ee_rd_slow(R5900 *c, uint32_t a, int size); void ee_wr_slow(R5900 *c, uint32_t a, uint64_t v, int size);
void ee_rd128_slow(R5900 *c, uint32_t a, q128 *v); void ee_wr128_slow(R5900 *c, uint32_t a, const q128 *v);
/* a store's page bookkeeping: one load and compare when the page is already marked written this vblank and holds no queued
   graphics data (ee_pg.ok[pg] != 0; hw.c clears the table at each vblank); else ee_pg_slow (gif.c) waits for the holds and marks it. A new hold clears ok. */
extern struct EePg { uint8_t ok[EE_PAGES]; } ee_pg; void ee_pg_slow(uint32_t pg);
/* the same for a watched page (gif.c, 22 Dec), which never gets its ok mark: also notes which 256-byte parts are written. _a: an aligned store at
   a; _n: n bytes from a, up to the page's end; ee_pg_slow: all of the page (a constant address: its check stands for later stores in the page too) */
void ee_pg_slow_a(uint32_t a); void ee_pg_slow_n(uint32_t a, uint32_t n);
#define EE_PGWA(a) do { uint32_t pg_ = (a) >> 12; \
    if (__builtin_expect(!((volatile uint8_t *)ee_pg.ok)[pg_], 0)) ee_pg_slow_n(a, 8); } while (0)
#undef EE_RD
#undef EE_WR
#define EE_RAMB(c) ((c)->ram)
#if defined(__arm__) && !defined(CON_RDSLOW_CALL)
/* (22 Dec) A load's slow path (scratchpad, mirrors, hardware: rare) as an ordinary call makes GCC assume all memory changed, so
   after every load c->ram and every c->r[] value it held are loaded again. Called from asm that clobbers no memory, they stay in
   registers. ee_rd_slow_np changes nothing the game code reads: guest RAM, R5900 and ee_pg are untouched (it never polls for
   interrupts, unlike ee_hw_read: loops poll at their heads). Game code: -5% instructions. CON_RDSLOW_CALL (build flag): the call. */
uint64_t ee_rd_slow_np(R5900 *c, uint32_t a, int size);
static inline uint64_t ee_rd_slow_nc(R5900 *c, uint32_t a, int size) {
    register uint32_t r0 __asm__("r0") = (uint32_t)(uintptr_t)c; register uint32_t r1 __asm__("r1") = a; register uint32_t r2 __asm__("r2") = (uint32_t)size;
    __asm__ volatile("bl ee_rd_slow_np" : "+r"(r0), "+r"(r1), "+r"(r2) : : "r3", "ip", "lr", "cc",
        "d0", "d1", "d2", "d3", "d4", "d5", "d6", "d7", "d16", "d17", "d18", "d19", "d20", "d21", "d22", "d23",
        "d24", "d25", "d26", "d27", "d28", "d29", "d30", "d31");
    return (uint64_t)r1 << 32 | r0;
}
#define EE_RDSLOW ee_rd_slow_nc
#else
#define EE_RDSLOW ee_rd_slow
#endif
/* (22 Dec) c->ram read before the range test, so loads in a row share it (game code -1.1%; the same for stores is worse) */
#define EE_RD(T, N, SZ) static inline T ee_rd##N(R5900 *c, uint32_t a) { T v; uint8_t *ram_ = EE_RAMB(c); \
    if (__builtin_expect(a < EE_TOP, 1)) { memcpy(&v, ram_ + a, sizeof v); return v; } return (T)EE_RDSLOW(c, a, SZ); }
#define EE_WR(T, N, SZ) static inline void ee_wr##N(R5900 *c, uint32_t a, T v) { \
    if (__builtin_expect(a < EE_TOP, 1)) { EE_PGWA(a); memcpy(EE_RAMB(c) + a, &v, sizeof v); } else ee_wr_slow(c, a, v, SZ); }
EE_RD(uint8_t, 8, 1)  EE_RD(uint16_t, 16, 2) EE_RD(uint32_t, 32, 4) EE_RD(uint64_t, 64, 8)
EE_WR(uint8_t, 8, 1)  EE_WR(uint16_t, 16, 2) EE_WR(uint32_t, 32, 4) EE_WR(uint64_t, 64, 8)
static inline void ee_rd128(R5900 *c, uint32_t a, q128 *v) {
    a &= ~15u; if (__builtin_expect(a < EE_TOP, 1)) memcpy(v, c->ram + a, 16); else ee_rd128_slow(c, a, v);
}
static inline void ee_wr128(R5900 *c, uint32_t a, const q128 *v) {
    a &= ~15u; if (__builtin_expect(a < EE_TOP, 1)) { EE_PGWA(a); memcpy(c->ram + a, v, 16); } else ee_wr128_slow(c, a, v);
}
#else
EE_RD(uint8_t, 8, 1)  EE_RD(uint16_t, 16, 2) EE_RD(uint32_t, 32, 4) EE_RD(uint64_t, 64, 8)
EE_WR(uint8_t, 8, 1)  EE_WR(uint16_t, 16, 2) EE_WR(uint32_t, 32, 4) EE_WR(uint64_t, 64, 8)

static inline void ee_rd128(R5900 *c, uint32_t a, q128 *v) {
    uint8_t *p = ee_ptr(c, a & ~15u);
    if (p) memcpy(v, p, 16); else ee_hw_read128(c, a & ~15u, v);
}
static inline void ee_wr128(R5900 *c, uint32_t a, const q128 *v) {
    uint8_t *p = ee_ptr(c, a & ~15u);
    if (p) { EE_PGW(c, p); memcpy(p, v, 16); } else ee_hw_write128(c, a & ~15u, v);
}
#endif
/* Stores through $sp (22 Dec; ~48% of the game's stores): the stack is never sent by reference, so no page bookkeeping.
   The kernel keeps every thread's stack pages marked as written this vblank (k_stack_young, from hw.c's vblank), so the
   capture always copies them and the kept-copy compares always run. CON_SPSLOW (build flag): the ordinary stores. */
#if !defined(CON_SLOWRD) && !defined(CON_SPSLOW)
#define EE_WRS(T, N, SZ) static inline void ee_wr##N##s(R5900 *c, uint32_t a, T v) { \
    if (__builtin_expect(a < EE_TOP, 1)) memcpy(c->ram + a, &v, sizeof v); else ee_wr_slow(c, a, v, SZ); }
EE_WRS(uint8_t, 8, 1) EE_WRS(uint16_t, 16, 2) EE_WRS(uint32_t, 32, 4) EE_WRS(uint64_t, 64, 8)
static inline void ee_sqs(R5900 *c, int rt, uint32_t a) { q128 v; v.d[0] = c->r[rt]; v.d[1] = c->rh[rt];
    a &= ~15u; if (__builtin_expect(a < EE_TOP, 1)) memcpy(c->ram + a, &v, 16); else ee_wr128_slow(c, a, &v); }
#else
#define ee_wr8s ee_wr8
#define ee_wr16s ee_wr16
#define ee_wr32s ee_wr32
#define ee_wr64s ee_wr64
#define ee_sqs ee_sq
#endif
static inline void ee_lq(R5900 *c, int rt, uint32_t a) { q128 v; ee_rd128(c, a, &v); c->r[rt] = v.d[0]; c->rh[rt] = v.d[1]; }
static inline void ee_sq(R5900 *c, int rt, uint32_t a) { q128 v; v.d[0] = c->r[rt]; v.d[1] = c->rh[rt]; ee_wr128(c, a, &v); }
static inline void ee_lqc2(R5900 *c, int ft, uint32_t a) { q128 v; ee_rd128(c, a, &v); if (ft) memcpy(&c->vf[ft], &v, 16); }
static inline void ee_sqc2(R5900 *c, int ft, uint32_t a) { q128 v; memcpy(&v, &c->vf[ft], 16); ee_wr128(c, a, &v); }

/* unaligned loads/stores (little-endian semantics, as PCSX2) */
static inline void ee_lwl(R5900 *c, int rt, uint32_t a) {
    static const uint32_t M[4] = {0x00ffffff, 0x0000ffff, 0x000000ff, 0}; static const int S[4] = {24, 16, 8, 0};
    int s = a & 3; uint32_t m = ee_rd32(c, a & ~3u);
    if (rt) c->r[rt] = (uint64_t)(int64_t)(int32_t)(((uint32_t)c->r[rt] & M[s]) | (m << S[s]));
}
static inline void ee_lwr(R5900 *c, int rt, uint32_t a) {
    static const uint32_t M[4] = {0, 0xff000000, 0xffff0000, 0xffffff00}; static const int S[4] = {0, 8, 16, 24};
    int s = a & 3; uint32_t m = ee_rd32(c, a & ~3u);
    if (!rt) return;
    if (s == 0) c->r[rt] = (uint64_t)(int64_t)(int32_t)m;
    else c->r[rt] = (c->r[rt] & 0xffffffff00000000ull) | (((uint32_t)c->r[rt] & M[s]) | (m >> S[s]));
}
static inline void ee_ldl(R5900 *c, int rt, uint32_t a) {
    int s = a & 7; uint64_t m = ee_rd64(c, a & ~7u);
    uint64_t mask = 0x00ffffffffffffffull >> (s * 8);
    if (rt) c->r[rt] = (c->r[rt] & mask) | (m << (56 - s * 8));
}
static inline void ee_ldr(R5900 *c, int rt, uint32_t a) {
    int s = a & 7; uint64_t m = ee_rd64(c, a & ~7u);
    uint64_t mask = s ? ~0ull << ((8 - s) * 8) : 0;
    if (rt) c->r[rt] = (c->r[rt] & mask) | (m >> (s * 8));
}
static inline void ee_swl(R5900 *c, int rt, uint32_t a) {
    static const uint32_t M[4] = {0xffffff00, 0xffff0000, 0xff000000, 0}; static const int S[4] = {24, 16, 8, 0};
    int s = a & 3; uint32_t m = ee_rd32(c, a & ~3u);
    ee_wr32(c, a & ~3u, (m & M[s]) | ((uint32_t)c->r[rt] >> S[s]));
}
static inline void ee_swr(R5900 *c, int rt, uint32_t a) {
    static const uint32_t M[4] = {0, 0xff, 0xffff, 0xffffff}; static const int S[4] = {0, 8, 16, 24};
    int s = a & 3; uint32_t m = ee_rd32(c, a & ~3u);
    ee_wr32(c, a & ~3u, (m & M[s]) | ((uint32_t)c->r[rt] << S[s]));
}
static inline void ee_sdl(R5900 *c, int rt, uint32_t a) {
    int s = a & 7; uint64_t m = ee_rd64(c, a & ~7u);
    uint64_t mask = s == 7 ? 0 : ~0ull << ((s + 1) * 8);
    ee_wr64(c, a & ~7u, (m & mask) | (c->r[rt] >> (56 - s * 8)));
}
static inline void ee_sdr(R5900 *c, int rt, uint32_t a) {
    int s = a & 7; uint64_t m = ee_rd64(c, a & ~7u);
    uint64_t mask = s ? (1ull << (s * 8)) - 1 : 0;
    ee_wr64(c, a & ~7u, (m & mask) | (c->r[rt] << (s * 8)));
}

/* ---- value forms for tools/narrow_abi.py (22 Dec): the register's old value in, its new value out, no c->r[] ---- */
static inline uint64_t ee_ldl_v(R5900 *c, uint64_t r, uint32_t a) { int s = a & 7; uint64_t m = ee_rd64(c, a & ~7u); return (r & (0x00ffffffffffffffull >> (s * 8))) | (m << (56 - s * 8)); }
static inline uint64_t ee_ldr_v(R5900 *c, uint64_t r, uint32_t a) { int s = a & 7; uint64_t m = ee_rd64(c, a & ~7u); return (r & (s ? ~0ull << ((8 - s) * 8) : 0)) | (m >> (s * 8)); }
static inline void ee_sdl_v(R5900 *c, uint64_t r, uint32_t a) { int s = a & 7; uint64_t m = ee_rd64(c, a & ~7u); ee_wr64(c, a & ~7u, (m & (s == 7 ? 0 : ~0ull << ((s + 1) * 8))) | (r >> (56 - s * 8))); }
static inline void ee_sdr_v(R5900 *c, uint64_t r, uint32_t a) { int s = a & 7; uint64_t m = ee_rd64(c, a & ~7u); ee_wr64(c, a & ~7u, (m & (s ? (1ull << (s * 8)) - 1 : 0)) | (r << (s * 8))); }
static inline uint64_t ee_lwl_v(R5900 *c, uint64_t r, uint32_t a) { int s = (a & 3) * 8; uint32_t m = ee_rd32(c, a & ~3u); return (uint64_t)(int64_t)(int32_t)(((uint32_t)r & (uint32_t)(0x00ffffffull >> s)) | (m << (24 - s))); }
static inline uint64_t ee_lwr_v(R5900 *c, uint64_t r, uint32_t a) { int s = (a & 3) * 8; uint32_t m = ee_rd32(c, a & ~3u); if (!s) return (uint64_t)(int64_t)(int32_t)m;
    return (r & 0xffffffff00000000ull) | (((uint32_t)r & (0xffffffffu << (32 - s))) | (m >> s)); }
static inline void ee_swl_v(R5900 *c, uint32_t r, uint32_t a) { int s = (a & 3) * 8; uint32_t m = ee_rd32(c, a & ~3u); ee_wr32(c, a & ~3u, (m & (uint32_t)(0xffffff00ull << s)) | (r >> (24 - s))); }
static inline void ee_swr_v(R5900 *c, uint32_t r, uint32_t a) { int s = (a & 3) * 8; uint32_t m = ee_rd32(c, a & ~3u); ee_wr32(c, a & ~3u, (m & ((1u << s) - 1)) | (r << s)); }
/* the pair ldl a+7 / ldr a (sdl / sdr, lwl a+3 / lwr a, swl / swr): one unaligned access. The slow forms: outside main RAM */
uint64_t ee_ldu_slow(R5900 *c, uint32_t a); void ee_sdu_slow(R5900 *c, uint32_t a, uint64_t v);
uint32_t ee_lwu_slow(R5900 *c, uint32_t a); void ee_swu_slow(R5900 *c, uint32_t a, uint32_t v);
#if !defined(CON_SLOWRD)
static inline uint64_t ee_ldu(R5900 *c, uint32_t a) { if (__builtin_expect(a < (EE_TOP - 8u), 1)) { uint64_t v; memcpy(&v, c->ram + a, 8); return v; } return ee_ldu_slow(c, a); }
static inline void ee_sdu(R5900 *c, uint32_t a, uint64_t v) { if (__builtin_expect(a < (EE_TOP - 8u), 1)) { EE_PGWA(a); if (__builtin_expect((a & 0xfff) > 0xff8, 0)) EE_PGWA(a + 7); memcpy(c->ram + a, &v, 8); } else ee_sdu_slow(c, a, v); }
static inline uint32_t ee_lwu(R5900 *c, uint32_t a) { if (__builtin_expect(a < (EE_TOP - 8u), 1)) { uint32_t v; memcpy(&v, c->ram + a, 4); return v; } return ee_lwu_slow(c, a); }
static inline void ee_swu(R5900 *c, uint32_t a, uint32_t v) { if (__builtin_expect(a < (EE_TOP - 8u), 1)) { EE_PGWA(a); if (__builtin_expect((a & 0xfff) > 0xffc, 0)) EE_PGWA(a + 3); memcpy(c->ram + a, &v, 4); } else ee_swu_slow(c, a, v); }
#else
#define ee_ldu ee_ldu_slow
#define ee_sdu ee_sdu_slow
#define ee_lwu ee_lwu_slow
#define ee_swu ee_swu_slow
#endif
/* FPU loads / stores without a trip through an integer register (lwc1 / swc1 addresses are aligned on the PS2) */
typedef float __attribute__((may_alias)) ee_f32a;
static inline float ee_u2f(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }
static inline uint32_t ee_f2u(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
#if defined(__arm__) && !defined(CON_SLOWRD)
static inline float ee_rdf(R5900 *c, uint32_t a) { if (__builtin_expect(a < EE_TOP && !(a & 3), 1)) return *(const ee_f32a *)(c->ram + a); return ee_u2f(ee_rd32(c, a)); }
static inline void ee_wrf(R5900 *c, uint32_t a, float v) { if (__builtin_expect(a < EE_TOP && !(a & 3), 1)) { EE_PGWA(a); *(ee_f32a *)(c->ram + a) = v; } else ee_wr32(c, a, ee_f2u(v)); }
static inline void ee_wrfs(R5900 *c, uint32_t a, float v) { if (__builtin_expect(a < EE_TOP && !(a & 3), 1)) *(ee_f32a *)(c->ram + a) = v; else ee_wr32s(c, a, ee_f2u(v)); }
#else
static inline float ee_rdf(R5900 *c, uint32_t a) { return ee_u2f(ee_rd32(c, a)); }
static inline void ee_wrf(R5900 *c, uint32_t a, float v) { ee_wr32(c, a, ee_f2u(v)); }
static inline void ee_wrfs(R5900 *c, uint32_t a, float v) { ee_wr32s(c, a, ee_f2u(v)); }
#endif

/* ---- game code through host pointers (22 Dec; written by tools/narrow_abi.py) ----
   A base register is translated once, when it is first used: pN = the host address for rN (main RAM inline; its mirrors, where the
   game builds its display lists, and the scratchpad by ee_xl). Every access through it is then one load or store. ee_xl gives 0
   for hardware addresses: the function goes on in its slow copy (labels LS_..., accesses ee_..._o: the ordinary ones as calls).
   A store's page is checked before it, once for a run of stores next to each other (EE_PGC, EE_PGC2); stack stores need none. */
typedef uint16_t __attribute__((may_alias)) ee_u16a; typedef uint32_t __attribute__((may_alias)) ee_u32a; typedef uint64_t __attribute__((may_alias)) ee_u64a;
typedef struct { uint32_t v; } __attribute__((packed, may_alias)) ee_u32p; typedef struct { uint64_t v; } __attribute__((packed, may_alias)) ee_u64p;
typedef struct { uint16_t v; } __attribute__((packed, may_alias)) ee_u16p; typedef struct { float v; } __attribute__((packed, may_alias)) ee_f32p;
uint8_t *ee_xl(const R5900 *c, uint32_t a) __attribute__((const));
#define EE_XL(p, r) (__builtin_expect((r) < EE_TOP, 1) ? ((p) = rb_ + (r), 1) : ((p) = ee_xl(c, (r))) != 0)
#define EE_L8(p) (*(const uint8_t *)(p))
#define EE_S8(p, x) (*(uint8_t *)(p) = (x))
#if defined(__arm__)       /* aligned, as on the PS2 (it traps on others) */
#define EE_L16(p) (*(const ee_u16a *)(p))
#define EE_L32(p) (*(const ee_u32a *)(p))
#define EE_L64(p) (*(const ee_u64a *)(p))
#define EE_LF(p) (*(const ee_f32a *)(p))
#define EE_S16(p, x) (*(ee_u16a *)(p) = (x))
#define EE_S32(p, x) (*(ee_u32a *)(p) = (x))
#define EE_S64(p, x) (*(ee_u64a *)(p) = (x))
#define EE_SF(p, x) (*(ee_f32a *)(p) = (x))
#else                      /* tools/narrowcheck starts from random addresses */
#define EE_L16(p) (((const ee_u16p *)(p))->v)
#define EE_L32(p) (((const ee_u32p *)(p))->v)
#define EE_L64(p) (((const ee_u64p *)(p))->v)
#define EE_LF(p) (((const ee_f32p *)(p))->v)
#define EE_S16(p, x) (((ee_u16p *)(p))->v = (x))
#define EE_S32(p, x) (((ee_u32p *)(p))->v = (x))
#define EE_S64(p, x) (((ee_u64p *)(p))->v = (x))
#define EE_SF(p, x) (((ee_f32p *)(p))->v = (x))
#endif
#define EE_LU32(p) (((const ee_u32p *)(p))->v)
#define EE_LU64(p) (((const ee_u64p *)(p))->v)
#define EE_SU32(p, x) (((ee_u32p *)(p))->v = (x))
#define EE_SU64(p, x) (((ee_u64p *)(p))->v = (x))
#define EE_A16(p) ((uint8_t *)((uintptr_t)(p) & ~(uintptr_t)15))           /* (RAM and scratchpad start on 16 bytes: ee.c) */
static inline void ee_lq_p(R5900 *c, int rt, const uint8_t *p) { const ee_u64a *q = (const ee_u64a *)EE_A16(p); uint64_t a = q[0], b = q[1]; c->r[rt] = a; c->rh[rt] = b; }
static inline void ee_sq_p(R5900 *c, int rt, uint8_t *p) { ee_u64a *q = (ee_u64a *)EE_A16(p); uint64_t a = c->r[rt], b = c->rh[rt]; q[0] = a; q[1] = b; }
static inline void ee_lqc2_p(R5900 *c, int ft, const uint8_t *p) { if (ft) memcpy(&c->vf[ft], __builtin_assume_aligned(EE_A16(p), 8), 16); }
static inline void ee_sqc2_p(R5900 *c, int ft, uint8_t *p) { memcpy(__builtin_assume_aligned(EE_A16(p), 8), &c->vf[ft], 16); }
#if !defined(CON_SLOWRD)
#define EE_PGC(a) do { uint32_t pc_ = ((uint32_t)(a) >> 12) & (EE_PAGES - 1u); \
    if (__builtin_expect(!((volatile uint8_t *)ee_pg.ok)[pc_], 0)) { if (__builtin_constant_p(a)) ee_pg_slow(pc_); else ee_pg_slow_a((uint32_t)(a)); } } while (0)
#define EE_PGCN(a, n) do { uint32_t an_ = (a), pn_ = (an_ >> 12) & (EE_PAGES - 1u); if (__builtin_expect(!((volatile uint8_t *)ee_pg.ok)[pn_], 0)) ee_pg_slow_n(an_, (n)); } while (0)
#define EE_PGC2(a, n) do { uint32_t a2_ = (a); EE_PGCN(a2_, n); if (__builtin_expect((a2_ & 0xfff) > 0x1000u - (n), 0)) EE_PGCN((a2_ + (n) - 1) & ~0xfffu, ((a2_ + (n) - 1) & 0xfff) + 1); } while (0)
#ifdef CON_SPSLOW
#define EE_PGS(a) EE_PGC(a)
#else
#define EE_PGS(a) ((void)0)
#endif
#endif
#define EE_OUT(X) X(uint32_t, ee_rd8_o, (R5900 *c, uint32_t a), return ee_rd8(c, a)) X(uint32_t, ee_rd16_o, (R5900 *c, uint32_t a), return ee_rd16(c, a)) \
    X(uint32_t, ee_rd32_o, (R5900 *c, uint32_t a), return ee_rd32(c, a)) X(uint64_t, ee_rd64_o, (R5900 *c, uint32_t a), return ee_rd64(c, a)) \
    X(void, ee_wr8_o, (R5900 *c, uint32_t a, uint32_t v), ee_wr8(c, a, (uint8_t)v)) X(void, ee_wr16_o, (R5900 *c, uint32_t a, uint32_t v), ee_wr16(c, a, (uint16_t)v)) \
    X(void, ee_wr32_o, (R5900 *c, uint32_t a, uint32_t v), ee_wr32(c, a, v)) X(void, ee_wr64_o, (R5900 *c, uint32_t a, uint64_t v), ee_wr64(c, a, v)) \
    X(void, ee_lq_o, (R5900 *c, int rt, uint32_t a), ee_lq(c, rt, a)) X(void, ee_sq_o, (R5900 *c, int rt, uint32_t a), ee_sq(c, rt, a)) \
    X(void, ee_lqc2_o, (R5900 *c, int ft, uint32_t a), ee_lqc2(c, ft, a)) X(void, ee_sqc2_o, (R5900 *c, int ft, uint32_t a), ee_sqc2(c, ft, a)) \
    X(uint64_t, ee_ldu_o, (R5900 *c, uint32_t a), return ee_ldu(c, a)) X(void, ee_sdu_o, (R5900 *c, uint32_t a, uint64_t v), ee_sdu(c, a, v)) \
    X(uint32_t, ee_lwu_o, (R5900 *c, uint32_t a), return ee_lwu(c, a)) X(void, ee_swu_o, (R5900 *c, uint32_t a, uint32_t v), ee_swu(c, a, v))
#define EE_OUT_DECL(T, N, A, B) T N A __attribute__((cold));
EE_OUT(EE_OUT_DECL)
#define EE_OUT_IMPL(T, N, A, B) __attribute__((noinline)) T N A { B; }       /* EE_OUT(EE_OUT_IMPL) in ee.c (tools/narrowcheck: mock.c) */

/* ---------------- multiply / divide ---------------- */
#define SX32(x) ((uint64_t)(int64_t)(int32_t)(x))
static inline void ee_setlohi(R5900 *c, int pipe, int rd, uint64_t p) {
    uint64_t lo = SX32((uint32_t)p), hi = SX32((uint32_t)(p >> 32));
    if (pipe) { c->lo1 = lo; c->hi1 = hi; } else { c->lo = lo; c->hi = hi; }
    if (rd) c->r[rd] = lo;
}
static inline void ee_mult(R5900 *c, int rd, int rs, int rt) { ee_setlohi(c, 0, rd, (uint64_t)((int64_t)(int32_t)c->r[rs] * (int32_t)c->r[rt])); }
static inline void ee_multu(R5900 *c, int rd, int rs, int rt) { ee_setlohi(c, 0, rd, (uint64_t)(uint32_t)c->r[rs] * (uint32_t)c->r[rt]); }
static inline void ee_mult1(R5900 *c, int rd, int rs, int rt) { ee_setlohi(c, 1, rd, (uint64_t)((int64_t)(int32_t)c->r[rs] * (int32_t)c->r[rt])); }
static inline void ee_multu1(R5900 *c, int rd, int rs, int rt) { ee_setlohi(c, 1, rd, (uint64_t)(uint32_t)c->r[rs] * (uint32_t)c->r[rt]); }
static inline void ee_madd(R5900 *c, int rd, int rs, int rt) {
    int64_t acc = (int64_t)(((uint64_t)(uint32_t)c->hi << 32) | (uint32_t)c->lo);
    ee_setlohi(c, 0, rd, (uint64_t)(acc + (int64_t)(int32_t)c->r[rs] * (int32_t)c->r[rt]));
}
static inline void ee_maddu(R5900 *c, int rd, int rs, int rt) {
    uint64_t acc = ((uint64_t)(uint32_t)c->hi << 32) | (uint32_t)c->lo;
    ee_setlohi(c, 0, rd, acc + (uint64_t)(uint32_t)c->r[rs] * (uint32_t)c->r[rt]);
}
static inline void ee_madd1(R5900 *c, int rd, int rs, int rt) {
    int64_t acc = (int64_t)(((uint64_t)(uint32_t)c->hi1 << 32) | (uint32_t)c->lo1);
    ee_setlohi(c, 1, rd, (uint64_t)(acc + (int64_t)(int32_t)c->r[rs] * (int32_t)c->r[rt]));
}
static inline void ee_maddu1(R5900 *c, int rd, int rs, int rt) {
    uint64_t acc = ((uint64_t)(uint32_t)c->hi1 << 32) | (uint32_t)c->lo1;
    ee_setlohi(c, 1, rd, acc + (uint64_t)(uint32_t)c->r[rs] * (uint32_t)c->r[rt]);
}
static inline void ee_divx(R5900 *c, int pipe, int rs, int rt, int sgn) {
    uint64_t *lo = pipe ? &c->lo1 : &c->lo, *hi = pipe ? &c->hi1 : &c->hi;
    if (sgn) {
        int32_t s = (int32_t)c->r[rs], t = (int32_t)c->r[rt];
        if (t == 0) { *lo = SX32(s < 0 ? 1 : 0xffffffffu); *hi = SX32(s); }
        else if (s == INT32_MIN && t == -1) { *lo = SX32(INT32_MIN); *hi = 0; }
        else { *lo = SX32(s / t); *hi = SX32(s % t); }
    } else {
        uint32_t s = (uint32_t)c->r[rs], t = (uint32_t)c->r[rt];
        if (t == 0) { *lo = SX32(0xffffffffu); *hi = SX32(s); }
        else { *lo = SX32(s / t); *hi = SX32(s % t); }
    }
}
static inline void ee_div(R5900 *c, int rd, int rs, int rt) { (void)rd; ee_divx(c, 0, rs, rt, 1); }
static inline void ee_divu(R5900 *c, int rd, int rs, int rt) { (void)rd; ee_divx(c, 0, rs, rt, 0); }
static inline void ee_div1(R5900 *c, int rd, int rs, int rt) { (void)rd; ee_divx(c, 1, rs, rt, 1); }
static inline void ee_divu1(R5900 *c, int rd, int rs, int rt) { (void)rd; ee_divx(c, 1, rs, rt, 0); }

/* ---------------- FPU (EE floats: no Inf/NaN/denormals) ---------------- */
#ifdef EE_FCOUNT                                    /* PC study build: how often the clamps change a value */
extern unsigned long long ee_fc_over, ee_fc_den, ee_fc_opinf, ee_fc_opden, ee_fc_ops, ee_fc_opnan; extern uint32_t ee_fc_nanfn, ee_fc_overfn;
#define EE_FC(x) (x)
#else
#define EE_FC(x) ((void)0)
#endif
static inline float ee_fclamp(float x) {
    uint32_t u; memcpy(&u, &x, 4);
    EE_FC(ee_fc_ops++); EE_FC((u & 0x7f800000u) == 0x7f800000u ? (ee_fc_over++, ee_fc_overfn = ee_fn) : 0); EE_FC((u & 0x7f800000u) == 0 && (u & 0x7fffff) ? ee_fc_den++ : 0);
    uint32_t e = u & 0x7f800000u;
    if (e == 0x7f800000u) u = (u & 0x80000000u) | 0x7f7fffffu;
    else if (e == 0) u &= 0x80000000u;
    memcpy(&x, &u, 4); return x;
}
static inline float ee_fop(float x) {               /* an operand: exponent 255 as +-max (the CPU's NaN rules differ) */
    uint32_t u; memcpy(&u, &x, 4);
    EE_FC((u & 0x7f800000u) == 0x7f800000u ? ee_fc_opinf++ : 0); EE_FC((u & 0x7f800000u) == 0x7f800000u && (u & 0x7fffff) ? (ee_fc_opnan++, ee_fc_nanfn = ee_fn) : 0); EE_FC((u & 0x7f800000u) == 0 && (u & 0x7fffff) ? ee_fc_opden++ : 0);
    if ((u & 0x7f800000u) == 0x7f800000u) { u = (u & 0x80000000u) | 0x7f7fffffu; memcpy(&x, &u, 4); }
    return x;
}
/* The FPU ops of game code use these (tools/emit_c.py). On the Vita the clamps are skipped: in an EE_FCOUNT study of
   600M results they changed nothing but denormals (flushed by FPSCR.FZ instead, set by ee_fpu_setup) outside
   quatNormalize, which keeps the exact forms. CON_EEFCLAMP=1 restores them everywhere. The PC build always clamps. */
extern int ee_fexact;
void ee_fpu_setup(void);
#if defined(__arm__) && !defined(CON_FEXACT_SWITCH)   /* (22 Dec) the default, fixed at build time: game code -16% */
#define ee_fopF(x) (x)
#define ee_fclampF(x) (x)
#elif defined(__arm__)                               /* CON_FEXACT_SWITCH (build flag): CON_EEFCLAMP=1 works again */
#define ee_fopF(x) (__builtin_expect(ee_fexact, 0) ? ee_fop(x) : (x))
#define ee_fclampF(x) (__builtin_expect(ee_fexact, 0) ? ee_fclamp(x) : (x))
#else
#define ee_fopF(x) ee_fop(x)
#define ee_fclampF(x) ee_fclamp(x)
#endif
static inline float ee_fdiv(R5900 *c, float a, float b) {
    (void)c;
    if (b == 0.0f) { uint32_t ua, ub, r; memcpy(&ua, &a, 4); memcpy(&ub, &b, 4);
        r = ((ua ^ ub) & 0x80000000u) | 0x7f7fffffu; float f; memcpy(&f, &r, 4); return f; }
    return ee_fclamp(a / b);
}
static inline int32_t ee_cvtw(float f) {
    uint32_t u; memcpy(&u, &f, 4);
    if ((u & 0x7f800000u) >= 0x4f000000u) return (u & 0x80000000u) ? INT32_MIN : INT32_MAX;
    return (int32_t)f;
}
static inline uint32_t ee_cfc1(R5900 *c, int n) { return n == 0 ? 0x2e30u : n == 31 ? c->fcr31 : 0; }
static inline void ee_ctc1(R5900 *c, int n, uint32_t v) { if (n == 31) c->fcr31 = v; }

/* ---------------- COP2 transfers ---------------- */
static inline void ee_qmfc2(R5900 *c, int rt, int fs) { q128 v; memcpy(&v, &c->vf[fs], 16); if (rt) { c->r[rt] = v.d[0]; c->rh[rt] = v.d[1]; } }
static inline void ee_qmtc2(R5900 *c, int rt, int fs) { q128 v; v.d[0] = c->r[rt]; v.d[1] = c->rh[rt]; if (fs) memcpy(&c->vf[fs], &v, 16); }
static inline uint32_t ee_cfc2(R5900 *c, int n) {
    if (n < 16) return c->vi[n] & 0xffff;
    switch (n) { case 16: return c->vstatus; case 17: return c->vmac; case 18: return c->vclip;
        case 20: return c->vR; case 21: { uint32_t u; memcpy(&u, &c->vI, 4); return u; }
        case 22: { uint32_t u; memcpy(&u, &c->vq, 4); return u; } default: return 0; }
}
void vu1_cmsar1(uint32_t v);
static inline void ee_ctc2(R5900 *c, int n, uint32_t v) {
    if (n > 0 && n < 16) { c->vi[n] = v & 0xffff; return; }
    switch (n) { case 16: c->vstatus = v; break; case 18: c->vclip = v; break; case 20: c->vR = v; break;
        case 21: memcpy(&c->vI, &v, 4); break; case 22: memcpy(&c->vq, &v, 4); break;
        case 27: c->vcmsar0 = v; break; case 31: vu1_cmsar1(v); break; default: break; }
}
static inline int ee_cpcond2(R5900 *c) { (void)c; return 0; }

/* ---------------- VU0 macro mode ---------------- */
#define VU_ARGS R5900 *c, int dest, int ft, int fs, int fd, int bc, int fsf, int ftf, int imm
#define VU_UNUSED (void)dest; (void)ft; (void)fs; (void)fd; (void)bc; (void)fsf; (void)ftf; (void)imm
#define VU_FOR(i) for (int i = 0; i < 4; i++) if (dest & (8 >> i))
static inline void vu_store(R5900 *c, int reg, int dest, const float *v) {
    if (reg == 0) return;
    VU_FOR(i) c->vf[reg].f[i] = ee_fclamp(v[i]);
}
/* fd = fs OP ft[bc] / ft / Q / I, optionally through ACC */
#define VU_BIN(NAME, EXPR, SRC, TOACC) static inline void vu0_##NAME(VU_ARGS) { VU_UNUSED; float r[4]; \
    for (int i = 0; i < 4; i++) { float a = ee_fop(c->vf[fs].f[i]); float b = ee_fop(SRC); float acc = c->vacc.f[i]; (void)acc; r[i] = EXPR; } \
    if (TOACC) { VU_FOR(i) c->vacc.f[i] = ee_fclamp(r[i]); } else vu_store(c, fd, dest, r); }
#define VU_SET(OP, EXPR) \
    VU_BIN(v##OP, EXPR, c->vf[ft].f[i], 0) VU_BIN(v##OP##bc, EXPR, c->vf[ft].f[bc], 0) \
    VU_BIN(v##OP##q, EXPR, c->vq, 0) VU_BIN(v##OP##i, EXPR, c->vI, 0) \
    VU_BIN(v##OP##a, EXPR, c->vf[ft].f[i], 1) VU_BIN(v##OP##abc, EXPR, c->vf[ft].f[bc], 1) \
    VU_BIN(v##OP##aq, EXPR, c->vq, 1) VU_BIN(v##OP##ai, EXPR, c->vI, 1)
VU_SET(add, a + b)
VU_SET(sub, a - b)
VU_SET(mul, a * b)
VU_SET(madd, acc + a * b)
VU_SET(msub, acc - a * b)
VU_BIN(vmax, a > b ? a : b, c->vf[ft].f[i], 0) VU_BIN(vmaxbc, a > b ? a : b, c->vf[ft].f[bc], 0)
VU_BIN(vmaxi, a > b ? a : b, c->vI, 0)
VU_BIN(vmini, a < b ? a : b, c->vf[ft].f[i], 0) VU_BIN(vminibc, a < b ? a : b, c->vf[ft].f[bc], 0)
VU_BIN(vminii, a < b ? a : b, c->vI, 0)
#define VU_OPS float s[3] = {ee_fop(c->vf[fs].f[0]), ee_fop(c->vf[fs].f[1]), ee_fop(c->vf[fs].f[2])}, \
                      t[3] = {ee_fop(c->vf[ft].f[0]), ee_fop(c->vf[ft].f[1]), ee_fop(c->vf[ft].f[2])};
static inline void vu0_vopmula(VU_ARGS) { VU_UNUSED; VU_OPS
    c->vacc.f[0] = ee_fclamp(s[1] * t[2]); c->vacc.f[1] = ee_fclamp(s[2] * t[0]); c->vacc.f[2] = ee_fclamp(s[0] * t[1]); }
static inline void vu0_vopmsub(VU_ARGS) { VU_UNUSED; VU_OPS float r[4];
    r[0] = c->vacc.f[0] - s[1] * t[2]; r[1] = c->vacc.f[1] - s[2] * t[0]; r[2] = c->vacc.f[2] - s[0] * t[1]; r[3] = 0;
    vu_store(c, fd, dest & 0xe, r); }
static inline void vu0_vmove(VU_ARGS) { VU_UNUSED; float r[4]; memcpy(r, c->vf[fs].f, 16); if (ft) VU_FOR(i) c->vf[ft].f[i] = r[i]; }
static inline void vu0_vmr32(VU_ARGS) { VU_UNUSED; const float *s = c->vf[fs].f; float r[4] = {s[1], s[2], s[3], s[0]};
    if (ft) VU_FOR(i) c->vf[ft].f[i] = r[i]; }
static inline void vu0_vabs(VU_ARGS) { VU_UNUSED; float r[4]; for (int i = 0; i < 4; i++) r[i] = fabsf(c->vf[fs].f[i]); vu_store(c, ft, dest, r); }
#define VU_ITOF(N, SC) static inline void vu0_vitof##N(VU_ARGS) { VU_UNUSED; if (!ft) return; \
    VU_FOR(i) c->vf[ft].f[i] = (float)c->vf[fs].s[i] / (SC); }
#define VU_FTOI(N, SC) static inline void vu0_vftoi##N(VU_ARGS) { VU_UNUSED; if (!ft) return; \
    VU_FOR(i) { float v = ee_fop(c->vf[fs].f[i]) * (SC); c->vf[ft].s[i] = v >= 2147483647.0f ? INT32_MAX : v <= -2147483648.0f ? INT32_MIN : (int32_t)v; } }
VU_ITOF(0, 1.0f) VU_ITOF(4, 16.0f) VU_ITOF(12, 4096.0f) VU_ITOF(15, 32768.0f)
VU_FTOI(0, 1.0f) VU_FTOI(4, 16.0f) VU_FTOI(12, 4096.0f) VU_FTOI(15, 32768.0f)
static inline void vu0_vdiv(VU_ARGS) { VU_UNUSED; c->vq = ee_fdiv(c, ee_fop(c->vf[fs].f[fsf]), ee_fop(c->vf[ft].f[ftf])); }
static inline void vu0_vsqrt(VU_ARGS) { VU_UNUSED; c->vq = sqrtf(fabsf(ee_fop(c->vf[ft].f[ftf]))); }
static inline void vu0_vrsqrt(VU_ARGS) { VU_UNUSED; c->vq = ee_fdiv(c, ee_fop(c->vf[fs].f[fsf]), sqrtf(fabsf(ee_fop(c->vf[ft].f[ftf])))); }
static inline void vu0_vwaitq(VU_ARGS) { VU_UNUSED; }
static inline void vu0_vnop(VU_ARGS) { VU_UNUSED; }
static inline void vu0_vclipw(VU_ARGS) { VU_UNUSED; float w = fabsf(c->vf[ft].f[3]); const float *s = c->vf[fs].f;
    uint32_t f = 0; if (s[0] > w) f |= 1; if (s[0] < -w) f |= 2; if (s[1] > w) f |= 4; if (s[1] < -w) f |= 8;
    if (s[2] > w) f |= 16; if (s[2] < -w) f |= 32; c->vclip = ((c->vclip << 6) | f) & 0xffffff; }
static inline void vu0_viadd(VU_ARGS) { VU_UNUSED; if (fd) c->vi[fd] = (c->vi[fs] + c->vi[ft]) & 0xffff; }
static inline void vu0_visub(VU_ARGS) { VU_UNUSED; if (fd) c->vi[fd] = (c->vi[fs] - c->vi[ft]) & 0xffff; }
static inline void vu0_viaddi(VU_ARGS) { VU_UNUSED; if (ft) c->vi[ft] = (c->vi[fs] + imm) & 0xffff; }
static inline void vu0_viand(VU_ARGS) { VU_UNUSED; if (fd) c->vi[fd] = c->vi[fs] & c->vi[ft]; }
static inline void vu0_vior(VU_ARGS) { VU_UNUSED; if (fd) c->vi[fd] = c->vi[fs] | c->vi[ft]; }
static inline void vu0_vmtir(VU_ARGS) { VU_UNUSED; if (ft) c->vi[ft] = c->vf[fs].u[fsf] & 0xffff; }
static inline void vu0_vmfir(VU_ARGS) { VU_UNUSED; if (ft) VU_FOR(i) c->vf[ft].s[i] = (int16_t)c->vi[fs]; }

/* ---------------- MMI (128-bit integer) ---------------- */
static inline q128 mmi_get(R5900 *c, int r) { q128 v; v.d[0] = c->r[r]; v.d[1] = c->rh[r]; return v; }
static inline void mmi_put(R5900 *c, int r, const q128 *v) { if (r) { c->r[r] = v->d[0]; c->rh[r] = v->d[1]; } }
#define MMI_FN(NAME, ...) static inline void mmi_##NAME(R5900 *c, int rd, int rs, int rt, int sa) { \
    q128 s = mmi_get(c, rs), t = mmi_get(c, rt), d = mmi_get(c, rd); (void)s; (void)t; (void)sa; __VA_ARGS__; mmi_put(c, rd, &d); }
static inline int16_t sat16(int32_t v) { return v > 32767 ? 32767 : v < -32768 ? -32768 : (int16_t)v; }
MMI_FN(paddh, for (int i = 0; i < 8; i++) d.h[i] = s.h[i] + t.h[i])
MMI_FN(psubh, for (int i = 0; i < 8; i++) d.h[i] = s.h[i] - t.h[i])
MMI_FN(paddsh, for (int i = 0; i < 8; i++) d.sh[i] = sat16(s.sh[i] + t.sh[i]))
MMI_FN(psubsh, for (int i = 0; i < 8; i++) d.sh[i] = sat16(s.sh[i] - t.sh[i]))
MMI_FN(paddw, for (int i = 0; i < 4; i++) d.w[i] = s.w[i] + t.w[i])
MMI_FN(psubw, for (int i = 0; i < 4; i++) d.w[i] = s.w[i] - t.w[i])
MMI_FN(padduw, for (int i = 0; i < 4; i++) { uint64_t v = (uint64_t)s.w[i] + t.w[i]; d.w[i] = v > 0xffffffffu ? 0xffffffffu : (uint32_t)v; })
MMI_FN(paddb, for (int i = 0; i < 16; i++) d.b[i] = s.b[i] + t.b[i])
MMI_FN(psubb, for (int i = 0; i < 16; i++) d.b[i] = s.b[i] - t.b[i])
MMI_FN(pcgth, for (int i = 0; i < 8; i++) d.h[i] = s.sh[i] > t.sh[i] ? 0xffff : 0)
MMI_FN(pcgtw, for (int i = 0; i < 4; i++) d.w[i] = s.sw[i] > t.sw[i] ? 0xffffffffu : 0)
MMI_FN(pceqh, for (int i = 0; i < 8; i++) d.h[i] = s.h[i] == t.h[i] ? 0xffff : 0)
MMI_FN(pceqw, for (int i = 0; i < 4; i++) d.w[i] = s.w[i] == t.w[i] ? 0xffffffffu : 0)
MMI_FN(pminh, for (int i = 0; i < 8; i++) d.sh[i] = s.sh[i] < t.sh[i] ? s.sh[i] : t.sh[i])
MMI_FN(pmaxh, for (int i = 0; i < 8; i++) d.sh[i] = s.sh[i] > t.sh[i] ? s.sh[i] : t.sh[i])
MMI_FN(pminw, for (int i = 0; i < 4; i++) d.sw[i] = s.sw[i] < t.sw[i] ? s.sw[i] : t.sw[i])
MMI_FN(pmaxw, for (int i = 0; i < 4; i++) d.sw[i] = s.sw[i] > t.sw[i] ? s.sw[i] : t.sw[i])
MMI_FN(psllh, for (int i = 0; i < 8; i++) d.h[i] = t.h[i] << (sa & 15))
MMI_FN(psrlh, for (int i = 0; i < 8; i++) d.h[i] = t.h[i] >> (sa & 15))
MMI_FN(psrah, for (int i = 0; i < 8; i++) d.sh[i] = t.sh[i] >> (sa & 15))
MMI_FN(psllw, for (int i = 0; i < 4; i++) d.w[i] = t.w[i] << sa)
MMI_FN(psrlw, for (int i = 0; i < 4; i++) d.w[i] = t.w[i] >> sa)
MMI_FN(psraw, for (int i = 0; i < 4; i++) d.sw[i] = t.sw[i] >> sa)
MMI_FN(pand, d.d[0] = s.d[0] & t.d[0]; d.d[1] = s.d[1] & t.d[1])
MMI_FN(por, d.d[0] = s.d[0] | t.d[0]; d.d[1] = s.d[1] | t.d[1])
MMI_FN(pxor, d.d[0] = s.d[0] ^ t.d[0]; d.d[1] = s.d[1] ^ t.d[1])
MMI_FN(pnor, d.d[0] = ~(s.d[0] | t.d[0]); d.d[1] = ~(s.d[1] | t.d[1]))
MMI_FN(pcpyld, d.d[0] = t.d[0]; d.d[1] = s.d[0])
MMI_FN(pcpyud, d.d[0] = s.d[1]; d.d[1] = t.d[1])
MMI_FN(pcpyh, for (int i = 0; i < 4; i++) { d.h[i] = t.h[0]; d.h[4 + i] = t.h[4]; })
MMI_FN(pextlb, for (int i = 0; i < 8; i++) { d.b[2 * i] = t.b[i]; d.b[2 * i + 1] = s.b[i]; })
MMI_FN(pextub, for (int i = 0; i < 8; i++) { d.b[2 * i] = t.b[8 + i]; d.b[2 * i + 1] = s.b[8 + i]; })
MMI_FN(pextlh, for (int i = 0; i < 4; i++) { d.h[2 * i] = t.h[i]; d.h[2 * i + 1] = s.h[i]; })
MMI_FN(pextuh, for (int i = 0; i < 4; i++) { d.h[2 * i] = t.h[4 + i]; d.h[2 * i + 1] = s.h[4 + i]; })
MMI_FN(pextlw, d.w[0] = t.w[0]; d.w[1] = s.w[0]; d.w[2] = t.w[1]; d.w[3] = s.w[1])
MMI_FN(pextuw, d.w[0] = t.w[2]; d.w[1] = s.w[2]; d.w[2] = t.w[3]; d.w[3] = s.w[3])
MMI_FN(ppach, for (int i = 0; i < 4; i++) { d.h[i] = t.h[2 * i]; d.h[4 + i] = s.h[2 * i]; })
MMI_FN(ppacb, for (int i = 0; i < 8; i++) { d.b[i] = t.b[2 * i]; d.b[8 + i] = s.b[2 * i]; })
MMI_FN(ppacw, d.w[0] = t.w[0]; d.w[1] = t.w[2]; d.w[2] = s.w[0]; d.w[3] = s.w[2])
MMI_FN(plzcw, for (int i = 0; i < 2; i++) { uint32_t v = s.w[i], sign = v >> 31; int n = 0;
    while (n < 32 && ((v >> (31 - n)) & 1) == sign) n++; d.w[i] = n - 1; })
static inline void mmi_qfsrv(R5900 *c, int rd, int rs, int rt, int sa) {
    (void)sa; q128 s = mmi_get(c, rs), t = mmi_get(c, rt), d; uint8_t buf[32];
    memcpy(buf, t.b, 16); memcpy(buf + 16, s.b, 16);
    int sh = (c->sa & 0xff) / 8; memcpy(d.b, buf + (sh & 31), sh <= 16 ? 16 : 32 - sh);
    if (sh > 16) memset(d.b + (32 - sh), 0, sh - 16);
    mmi_put(c, rd, &d);
}
/* PMFHL / PMTHL: move between rd and the 128-bit HI/LO pair (LO = lo:lo1, HI = hi:hi1); sa selects the format */
static inline void mmi_pmfhl(R5900 *c, int rd, int rs, int rt, int sa) {
    (void)rs; (void)rt; q128 d, L, H;
    L.d[0] = c->lo; L.d[1] = c->lo1; H.d[0] = c->hi; H.d[1] = c->hi1;
    switch (sa) {
    case 0: d.w[0] = L.w[0]; d.w[1] = H.w[0]; d.w[2] = L.w[2]; d.w[3] = H.w[2]; break;           /* LW */
    case 1: d.w[0] = L.w[1]; d.w[1] = H.w[1]; d.w[2] = L.w[3]; d.w[3] = H.w[3]; break;           /* UW */
    case 2: for (int i = 0; i < 2; i++) { int64_t v = (int64_t)(((uint64_t)H.w[2 * i] << 32) | L.w[2 * i]);   /* SLW */
                int32_t s = v > INT32_MAX ? INT32_MAX : v < INT32_MIN ? INT32_MIN : (int32_t)v; d.d[i] = (uint64_t)(int64_t)s; } break;
    case 3: d.h[0] = L.h[0]; d.h[1] = L.h[2]; d.h[2] = H.h[0]; d.h[3] = H.h[2];                    /* LH */
            d.h[4] = L.h[4]; d.h[5] = L.h[6]; d.h[6] = H.h[4]; d.h[7] = H.h[6]; break;
    case 4: for (int i = 0; i < 4; i++) { d.sh[2 * i] = sat16(L.sw[i]); d.sh[2 * i + 1] = sat16(H.sw[i]); } break;  /* SH */
    default: return;   /* reserved format */
    }
    mmi_put(c, rd, &d);
}
static inline void mmi_pmthl(R5900 *c, int rd, int rs, int rt, int sa) {
    (void)rd; (void)rt; q128 s = mmi_get(c, rs), L, H;
    if (sa != 0) return;
    L.d[0] = c->lo; L.d[1] = c->lo1; H.d[0] = c->hi; H.d[1] = c->hi1;
    L.w[0] = s.w[0]; H.w[0] = s.w[1]; L.w[2] = s.w[2]; H.w[2] = s.w[3];
    c->lo = L.d[0]; c->lo1 = L.d[1]; c->hi = H.d[0]; c->hi1 = H.d[1];
}

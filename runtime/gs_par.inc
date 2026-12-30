/* (30 Dec) Bursts of new textures on two cores. A new view brings 1-7 million texels in one frame; the GS worker copied, hashed and unpacked all of
   them itself while the core of the render thread stood idle for two thirds of a frame. par_run cuts such a loop into parts that write apart from
   each other: a helper on the fourth core and the caller take them one by one, and the caller goes on when all are done. Nothing outlives the call.
   Without a fourth core: off. Whether it pays only the Vita can tell (in Vita3K, on any core: a third less time for large ones), so it tries both on
   textures picked at random and keeps the quicker one (par_pick). CON_NOPAR=1: off; CON_PAR=1: on; CON_PAR_TOGGLE=1: never decides, times of both in [partog]; CON_PARANY=1: on any core (Vita3K has no fourth) */
#include <pthread.h>
typedef void (*ParFn)(void *, uint32_t);
static struct { uint64_t st __attribute__((aligned(64))); ParFn fn; void *arg; uint32_t done __attribute__((aligned(64))); int sleeps; } par;       /* st: run number, parts, next part */
static int par_on = -1, par_tg, par_now, par_best = -1; static uintptr_t par_lo; static unsigned long par_n, par_parts, par_help, par_woke; static uint64_t par_wait, par_ns[2][4], par_tx[2][4], par_ph[2][2], par_wk;
static pthread_mutex_t par_mx = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t par_cv = PTHREAD_COND_INITIALIZER;
static inline int par_me(void) { char c; __asm__("" :: "r"(&c)); return (uintptr_t)&c - par_lo < (64u << 10); }    /* 1: on the helper's stack */
static int par_take(uint32_t *n) {
    uint64_t s = __atomic_load_n(&par.st, __ATOMIC_ACQUIRE); uint32_t k = 0;
    for (;;) { uint32_t i = s & 0xffff; if (i >= (s >> 16 & 0xffff)) break;
        if (!__atomic_compare_exchange_n(&par.st, &s, s + 1, 1, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) continue;
        par.fn(par.arg, i); k++; __atomic_add_fetch(&par.done, 1, __ATOMIC_RELEASE); s = __atomic_load_n(&par.st, __ATOMIC_ACQUIRE); }
    *n += k; return k != 0;
}
static void *par_main(void *a) {
    (void)a; char here; __atomic_store_n(&par_lo, (uintptr_t)&here - (60u << 10), __ATOMIC_RELEASE);
    { extern void k_cpu_reg(int); k_cpu_reg(1); }
#ifdef __vita__
    { extern int plat_par_thread(void); if (!plat_par_thread()) { __atomic_store_n(&par_on, 0, __ATOMIC_RELEASE); return NULL; } }
#endif
    __atomic_store_n(&par_on, 1, __ATOMIC_RELEASE);
    for (;;) { uint32_t n = 0; uint64_t t = k_now_ns();
        do { if (par_take(&n)) t = k_now_ns(); } while (k_now_ns() - t < 30000);          /* a texture is two or three runs: awake between them */
        par_help += n; pthread_mutex_lock(&par_mx); __atomic_store_n(&par.sleeps, 1, __ATOMIC_SEQ_CST);
        for (;;) { uint64_t s = __atomic_load_n(&par.st, __ATOMIC_SEQ_CST); if ((s & 0xffff) < (s >> 16 & 0xffff) || par.sleeps == 2) break; pthread_cond_wait(&par_cv, &par_mx); }
        __atomic_store_n(&par.sleeps, 0, __ATOMIC_SEQ_CST); pthread_mutex_unlock(&par_mx); }
    return NULL;
}
static uint64_t par_ans[2], par_atx[2];
static void par_wake(void) {
    if (__atomic_load_n(&par.sleeps, __ATOMIC_SEQ_CST)) { uint64_t t = k_now_ns(); pthread_mutex_lock(&par_mx); if (par.sleeps == 1) par.sleeps = 2; pthread_cond_signal(&par_cv); pthread_mutex_unlock(&par_mx); par_woke++; par_wk += k_now_ns() - t; }
}
static int par_ok(void) {
    if (par_on == -1) { par_on = -2; par_tg = getenv("CON_PAR_TOGGLE") != NULL; if (getenv("CON_PAR")) par_best = 1; if (getenv("CON_NOPAR")) par_on = 0;
        else { pthread_t th; pthread_attr_t at; pthread_attr_init(&at); pthread_attr_setstacksize(&at, 64 << 10); if (pthread_create(&th, &at, par_main, NULL)) par_on = 0; } }
    return par_now && __atomic_load_n(&par_on, __ATOMIC_ACQUIRE) == 1;
}
/* a texture of tx texels is about to be made: shared or alone; par_note: how long it took */
static void par_pick(uint32_t tx) {
    static uint32_t r = 1; par_now = 1; if (!par_ok() || tx < 16384) { par_now = 0; return; }
    if (par_best < 0 || par_tg) { r = r * 1664525u + 1013904223u; par_now = r >> 30 & 1; } else par_now = par_best;
    if (par_now) par_wake();
}
static void par_note(uint32_t tx, uint64_t ns) {
    if (par_best >= 0 || par_tg || tx < 16384 || __atomic_load_n(&par_on, __ATOMIC_ACQUIRE) != 1) return;
    par_ans[par_now] += ns; par_atx[par_now] += tx;
    if (par_atx[0] > 12000000 && par_atx[1] > 12000000) { double s = par_ans[1] / (double)par_atx[1], a = par_ans[0] / (double)par_atx[0]; par_best = s < a * 0.95;
        fprintf(stderr, "[par] new textures: %.2f ns a texel on two cores, %.2f on one: %s from here on\n", s, a, par_best ? "two" : "one"); }
}
static void par_run(ParFn fn, void *arg, uint32_t n) {
    static uint32_t no; uint32_t mine = 0; par.fn = fn; par.arg = arg; __atomic_store_n(&par.done, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&par.st, (uint64_t)++no << 32 | n << 16, __ATOMIC_SEQ_CST);
    par_wake();
    par_take(&mine); par_n++; par_parts += n;
    if (__atomic_load_n(&par.done, __ATOMIC_ACQUIRE) < n) { uint64_t t = k_now_ns(); while (__atomic_load_n(&par.done, __ATOMIC_ACQUIRE) < n) ; par_wait += k_now_ns() - t; }
}
static void par_stats(void) {
    if (par_n) fprintf(stderr, "  [par] %lu loops shared, %lu parts, the helper did %lu (woken %lu times, %.2f ms); waited for its last part %.2f ms\n", par_n, par_parts, par_help, par_woke, par_wk / 1e6, par_wait / 1e6); par_wk = 0;
    if (par_tg) for (int k = 0; k < 4; k++) fprintf(stderr, "  [partog] size %d: shared %.3f ms for %.3f M texels, alone %.3f ms for %.3f M\n", k, par_ns[1][k] / 1e6, par_tx[1][k] / 1e6, par_ns[0][k] / 1e6, par_tx[0][k] / 1e6);
    if (par_tg) fprintf(stderr, "  [parph] shared %.3f copy and hash, %.3f unpack; alone %.3f, %.3f\n", par_ph[1][0] / 1e6, par_ph[1][1] / 1e6, par_ph[0][0] / 1e6, par_ph[0][1] / 1e6); memset(par_ph, 0, sizeof par_ph);
    par_n = par_parts = par_help = par_woke = 0; par_wait = 0; memset(par_ns, 0, sizeof par_ns); memset(par_tx, 0, sizeof par_tx);
}

/* Stand-in for the PS2 EE kernel: threads, semaphores, interrupt handlers, alarms and the other syscalls.
 *
 * Every EE thread runs on its own host thread, but only one runs at a time: the kernel hands a baton
 * (g_cur) from thread to thread, so scheduling follows the PS2 rules (strict priority, no time slicing,
 * lower number = higher priority). A thread can be switched out wherever the generated code calls into
 * the runtime: syscalls, hardware register accesses, and the poll at every loop head (EE_POLL). Those are
 * also the points where interrupts (vblank, timers, DMA) are delivered.
 */
#include <stdio.h>
#include <stdlib.h>
#include <pthread.h>
#include <time.h>
#ifdef _WIN32
#include <windows.h>
#endif
#include "kernel.h"
#include "waits.h"
#ifdef __vita__
void pgo_dump(void) __attribute__((weak));
#define PGO_DUMP() do { if (pgo_dump) pgo_dump(); } while (0)
#else
#define PGO_DUMP() ((void)0)
#endif

int k_verbose = 1;
int ee_poll_budget = 4096;

/* ---------------- time ---------------- */
uint64_t k_now_ns(void) {                 /* a clock read costs ~0.5 µs in Vita3K: keep it off per-item paths */
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + ts.tv_nsec;
}
void k_sleep_us(int us) {
#ifdef _WIN32
    Sleep(us >= 1000 ? us / 1000 : 0);
#else
    struct timespec ts = {us / 1000000, (us % 1000000) * 1000L};   /* long is 32-bit on the Vita */
    nanosleep(&ts, 0);
#endif
}

/* ---------------- threads ---------------- */
#define MAX_THREADS 256
#define MAX_SEMAS 512
#define MAX_HANDLERS 64
#define MAX_ALARMS 64
enum { TS_RUN = 1, TS_READY = 2, TS_WAIT = 4, TS_SUSPEND = 8, TS_DORMANT = 0x10 };
enum { WT_NONE = 0, WT_SLEEP = 1, WT_SEMA = 2, WT_DELAY = 3 };
#define KE_SEMA_ZERO (-419)
#define KE_RELEASE_WAIT (-418)
#define KE_WAIT_DELETE (-425)
#define KE_ERROR (-1)

typedef struct {
    int used, status, prio, init_prio, wait_type, wait_id, wakeups, suspended;
    uint32_t entry, stack, stack_size, gp, attr, option;
    uint64_t seq, wait_seq;
    int32_t wait_ret;
    int gen;            /* bumped when terminated: a parked host thread of an older generation exits */
    int has_host;
    R5900 ctx;
    pthread_cond_t cv;
} KThread;

typedef struct { int used, count, max, init; uint32_t attr, option; } KSema;
typedef struct { int used, cause, enabled; uint32_t fn, arg, gp; int kind; } KHandler;   /* kind 0 INTC, 1 DMAC */
typedef struct { int used; uint64_t due; uint32_t fn, a0, a1, a2, gp; } KAlarm;   /* alarms and deferred callbacks */

volatile uint32_t wait_t0[4];
static KThread T[MAX_THREADS];
static KSema S[MAX_SEMAS];
static KHandler H[MAX_HANDLERS];
static KAlarm A[MAX_ALARMS];
static int g_cur = 1;
uint64_t prof_ns[PROF_N];
int prof_on;
uint64_t prof_clock(void) { return k_now_ns(); }
uint64_t prof_ovh;
#ifdef __vita__
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/cpu.h>
/* pthreads get the default affinity; EE, GS worker and render thread each get a core of their own */
/* CPU time each thread really ran, from the system (22 Dec): a thread that waits is not busy whatever our own counters say.
   Kinds: 0 the game's threads, 1 GS worker, 2 DMA/VU1, 3 render, 4 sound and disc, 5 samplers. */
static struct { int tid, kind; uint64_t last; } cpu_t[96]; static int cpu_n;
void k_cpu_reg(int kind) {
    int id = sceKernelGetThreadId(), i = 0; for (; i < cpu_n && i < 96; i++) if (cpu_t[i].tid == id) return;
    i = __atomic_fetch_add(&cpu_n, 1, __ATOMIC_SEQ_CST); if (i < 96) { cpu_t[i].kind = kind; cpu_t[i].tid = id; }
}
static void cpu_report(unsigned frames) {
    static uint64_t t0; uint64_t now = k_now_ns(), sum[6] = {0}; double s = t0 ? (now - t0) / 1e9 : 5; t0 = now; int n = cpu_n < 96 ? cpu_n : 96, bad = 0;
    for (int i = 0; i < n; i++) { if (!cpu_t[i].tid) continue; SceKernelThreadInfo f; memset(&f, 0, sizeof f); f.size = sizeof f;
        if (sceKernelGetThreadInfo(cpu_t[i].tid, &f) < 0) { bad++; continue; }
        uint64_t r; memcpy(&r, &f.runClocks, sizeof r); if (r > cpu_t[i].last) sum[cpu_t[i].kind] += r - cpu_t[i].last; cpu_t[i].last = r; }
    fprintf(stderr, "  [cpu] ran, ms a frame: game %.1f, GS worker %.1f, DMA %.1f, render %.1f, sound and disc %.1f, samplers and log %.1f; of %.1f (%d threads, %d gone)\n",
            sum[0] / 1e3 / (frames ? frames : 1), sum[1] / 1e3 / (frames ? frames : 1), sum[2] / 1e3 / (frames ? frames : 1), sum[3] / 1e3 / (frames ? frames : 1), sum[4] / 1e3 / (frames ? frames : 1), sum[5] / 1e3 / (frames ? frames : 1), s * 1e3 / (frames ? frames : 1), n, bad);
}
void k_pin_core(int core) { if (core < 2) k_cpu_reg(core); sceKernelChangeThreadCpuAffinityMask(sceKernelGetThreadId(), SCE_KERNEL_CPU_MASK_USER_0 << core); }
/* where the render thread (w 0) and the DMA/VU1 thread (w 1) may run. CON_CORES: 0 both on core 2, 1 render on
   the EE's core 0, 2 render on either, 3 both on either, 4 (default) render alone on the fourth core (CPU3, reserved
   for the system unless a plugin such as CapUnlocker opens it; refused: mode 2). CON_CORES_TEST=1: the next one after every timing report */
static int cores_tid[2], cores_mode = -1;
static void cores_set(int w) {
    static const uint8_t mask[5][2] = {{4, 4}, {1, 4}, {5, 4}, {5, 5}, {8, 4}};
    if (cores_tid[w]) { int r = sceKernelChangeThreadCpuAffinityMask(cores_tid[w], mask[cores_mode][w] * SCE_KERNEL_CPU_MASK_USER_0);
        if (r < 0) { fprintf(stderr, "[cores] mode %d refused: %x%s\n", cores_mode, r, cores_mode == 4 ? " (no fourth core: mode 2)" : "");
            if (cores_mode == 4) { cores_mode = 2; cores_set(0); cores_set(1); } }
        else if (cores_mode == 4 && w == 0) fprintf(stderr, "[cores] render thread on the fourth core\n"); }
}
void k_cores_join(int w) {
    if (cores_mode < 0) cores_mode = getenv("CON_CORES") ? atoi(getenv("CON_CORES")) % 5 : 4;
    k_cpu_reg(w ? 2 : 3); cores_tid[w] = sceKernelGetThreadId(); cores_set(w);
}
static void cores_report(void) {
    static int test = -1; if (test < 0) test = getenv("CON_CORES_TEST") != NULL;
    fprintf(stderr, "[cores] the window below ran in mode %d\n", cores_mode);
    if (test && cores_mode >= 0) { cores_mode = (cores_mode + 1) % 5; cores_set(0); cores_set(1); }
}
#else
void k_pin_core(int core) { (void)core; }
void k_cpu_reg(int kind) { (void)kind; }
static void cpu_report(unsigned frames) { (void)frames; }
void k_cores_join(int w) { (void)w; }
static void cores_report(void) {}
#endif
static uint64_t g_seq;
static pthread_mutex_t g_k = PTHREAD_MUTEX_INITIALIZER;
static int g_in_intr, g_need_resched, g_ie = 1;
static R5900 g_ictx;                     /* registers for interrupt handlers */
static uint32_t g_vsync_flag_addr, g_vsync_csr_addr;
static uint32_t g_osd_config = 1u << 16; /* language: English */
static uint32_t g_heap_end = 0x01f00000;
static uint32_t g_sif_reg[32];
static uint64_t g_next_check;

#define IRQ_STACK_TOP 0x0007ff00u        /* the BIOS kernel's RAM area (0 - 0x7ffff) is free here */

static R5900 *cur(void) { return &T[g_cur].ctx; }
static int tid_of(int id) { return id == 0 ? g_cur : id; }
/* ee.h ee_wr32s: stores through $sp skip the page bookkeeping, so every stack's pages are marked written at each vblank
   (the threads' stacks, the interrupt stack in the BIOS area, the first stack below 32 MB) */
void k_stack_young(uint32_t gen) {
    extern uint32_t ee_pgw[EE_PAGES]; extern void ee_watch_never(uint32_t pg);
    for (uint32_t pg = 0; pg < 0x80000u >> 12; pg++) ee_pgw[pg] = gen;
    for (uint32_t pg = 0x01fe0000u >> 12; pg < 8192; pg++) ee_pgw[pg] = gen;
    for (int i = 1; i < MAX_THREADS; i++) { const KThread *t = &T[i]; if (!t->used || !t->stack_size) continue;
        uint32_t lo = t->stack, hi = t->stack + t->stack_size; if (lo >= 0x02000000u || hi > 0x02000000u || hi <= lo) continue;
        for (uint32_t pg = lo >> 12; pg <= (hi - 1) >> 12; pg++) { ee_pgw[pg] = gen; if (ee_watch[pg]) ee_watch_never(pg); } }
}
static int valid_tid(int id) { return id > 0 && id < MAX_THREADS && T[id].used; }

static void init_ctx(R5900 *c, const R5900 *proto) {
    memset(c, 0, sizeof *c);
    c->ram = proto->ram; c->spr = proto->spr; c->vu0mem = proto->vu0mem;
    c->vf[0].f[3] = 1.0f;
}

/* best runnable thread: lowest priority number, then earliest to become ready */
static int pick(void) {
    int best = -1;
    for (int i = 1; i < MAX_THREADS; i++) {
        KThread *t = &T[i];
        if (!t->used || t->suspended || (t->status != TS_RUN && t->status != TS_READY)) continue;
        if (best < 0 || t->prio < T[best].prio || (t->prio == T[best].prio && t->seq < T[best].seq)) best = i;
    }
    return best;
}

static void *host_main(void *p);
static void deliver_interrupts(R5900 *c);
static void dump_threads(void);

/* Called with g_k held by the running thread `self` after its state changed. Runs whichever thread
 * should run; returns once `self` runs again (or at once if `self` is dormant: the caller then exits). */
uint64_t k_idle_ns;                           /* no EE thread could run (CON_TIMING, CON_FRAMEPROF) */
static uint64_t k_idle_why[1024];             /* that time by the main thread's wait (type * 256 + id) */
/* idle EE: wait up to us, or until another thread raises something (k_wake) */
static pthread_mutex_t kw_m = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t kw_c = PTHREAD_COND_INITIALIZER; static int kw_flag, kw_sl;
#if defined(_WIN32) && defined(CREATE_WAITABLE_TIMER_HIGH_RESOLUTION)
#define KW_WIN_TIMER 2  /* kw_sl: 0 running, 1 condition variable, 2 interruptible timer */
static HANDLE kw_timer, kw_event;

/* One EE thread runs at a time. Keep its auto-reset wake event alive for
   the process lifetime, since a worker can still be about to signal it. */
static void kw_init(void) {
    kw_timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                      TIMER_MODIFY_STATE | SYNCHRONIZE);
    if (!kw_timer) return;
    kw_event = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!kw_event) { CloseHandle(kw_timer); kw_timer = NULL; }
}

static void kw_precise(int us) {
    if (__atomic_exchange_n(&kw_flag, 0, __ATOMIC_SEQ_CST)) return;
    uint64_t now = k_now_ns(), vb = hw_next_vblank_ns();
    if (vb <= now) return;

    /* Keep polling for non-video interrupts. Only spin for the last
       120 us of a vblank that falls inside this poll. */
    const uint64_t spin = 120000;
    uint64_t limit = now + (uint64_t)us * 1000;
    uint64_t until = vb - now > spin ? vb - spin : now;
    if (until > limit) until = limit;

    /* Publish the wait before rechecking the flag so a concurrent DMA
       completion either sets the event or skips the wait entirely. */
    __atomic_store_n(&kw_sl, KW_WIN_TIMER, __ATOMIC_SEQ_CST);
    if (!__atomic_load_n(&kw_flag, __ATOMIC_SEQ_CST)) {
        now = k_now_ns();
        if (now < until) {
            LARGE_INTEGER due;
            due.QuadPart = -(LONGLONG)((until - now + 99) / 100); /* relative, 100 ns units */
            HANDLE handles[] = {kw_event, kw_timer};
            DWORD result = WAIT_FAILED;
            if (SetWaitableTimer(kw_timer, &due, 0, NULL, NULL, FALSE))
                result = WaitForMultipleObjects(2, handles, FALSE, 10);
            if (result == WAIT_OBJECT_0) goto done;
            if (result != WAIT_OBJECT_0 + 1) {
                /* Recheck interrupts now. Subsequent polls use the original wait. */
                CloseHandle(kw_timer);
                kw_timer = NULL;
                goto done;
            }
        }
        if (vb <= limit)
            while (!__atomic_load_n(&kw_flag, __ATOMIC_SEQ_CST) && k_now_ns() < vb) YieldProcessor();
    }
done:
    __atomic_store_n(&kw_sl, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&kw_flag, 0, __ATOMIC_SEQ_CST);
}
#endif

/* Check the flag first: most DMA completions happen while the EE runs. */
void k_wake(void) {
    __atomic_store_n(&kw_flag, 1, __ATOMIC_SEQ_CST);
    int sleeping = __atomic_load_n(&kw_sl, __ATOMIC_SEQ_CST);
    if (!sleeping) return;
#ifdef KW_WIN_TIMER
    if (sleeping == KW_WIN_TIMER) { SetEvent(kw_event); return; }
#endif
    pthread_mutex_lock(&kw_m); pthread_cond_signal(&kw_c); pthread_mutex_unlock(&kw_m);
}
static void k_idle_wait(int us) {
#ifdef KW_WIN_TIMER
    if (kw_timer) { kw_precise(us); return; }
#endif
    pthread_mutex_lock(&kw_m); __atomic_store_n(&kw_sl, 1, __ATOMIC_SEQ_CST);
    if (!__atomic_load_n(&kw_flag, __ATOMIC_SEQ_CST)) {
        struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += us * 1000L; if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
        pthread_cond_timedwait(&kw_c, &kw_m, &ts);
    }
    __atomic_store_n(&kw_sl, 0, __ATOMIC_SEQ_CST); __atomic_store_n(&kw_flag, 0, __ATOMIC_SEQ_CST);
    pthread_mutex_unlock(&kw_m);
}
/* vq_main (hle_game.c) has a texture ready: the game's decompressor, asleep until the next frame, goes on at once - but only while no thread of the game has
   anything to do: it never takes time from a frame that is being worked on. g_k held */
volatile int k_dec_wake; static void make_ready(int id, int32_t ret);
static uint64_t sw_t, sw_ns, sw_max; uint64_t sw_all_ns; static unsigned sw_n, sw_long;      /* from one game thread letting go to the next one running: [switch] */
static int k_dec_go(void) {
    if (!__atomic_load_n(&k_dec_wake, __ATOMIC_ACQUIRE)) return 0;
    __atomic_store_n(&k_dec_wake, 0, __ATOMIC_SEQ_CST);
    for (int i = 1; i < MAX_THREADS; i++) if (T[i].used && T[i].entry == CON_DECODER_ENTRY && T[i].status == TS_WAIT && T[i].wait_type == WT_SLEEP) { make_ready(i, i); return 1; }
    return 0;
}
static void k_dispatch(int self) {
    int mygen = T[self].gen;
    uint64_t idle_since = 0;
    int fresh = 1;
    for (;;) {
        int best = pick(); if (best < 0 && k_dec_go()) best = pick();
        if (best < 0 && fresh) {                      /* an interrupt already raised (a finished DMA) may wake someone: no sleep first */
            fresh = 0;
            pthread_mutex_unlock(&g_k);
            { extern void hw_idle(uint64_t, int); hw_idle(k_now_ns(), T[1].status == TS_WAIT && T[1].wait_type == WT_SEMA ? T[1].wait_id : 0); }   /* a vblank it waits for may come early (hw.c) */
            deliver_interrupts(&T[self].ctx);
            pthread_mutex_lock(&g_k);
            continue;
        }
        if (best < 0) {                               /* nothing can run: let time pass until an interrupt helps */
            if (!idle_since) idle_since = k_now_ns();
            else if (k_now_ns() - idle_since > 10000000000ull) {
                fprintf(stderr, "[k] deadlock: every thread has waited 10 s with nothing to wake it\n");
                dump_threads();
                exit(5);
            }
            pthread_mutex_unlock(&g_k);
            { EE_PH_IN(5, 0); uint64_t t = k_now_ns(); WAIT_IN(0, t); k_idle_wait(500); t = k_now_ns() - t; WAIT_OUT(0); k_idle_ns += t; EE_PH_OUT();
              int w = T[1].wait_type * 256 + (T[1].wait_id & 255); k_idle_why[w & 1023] += t; }   /* what the main thread waits for */
            extern void hw_idle(uint64_t, int); hw_idle(k_now_ns(), T[1].status == TS_WAIT && T[1].wait_type == WT_SEMA ? T[1].wait_id : 0);
            deliver_interrupts(&T[self].ctx);
            pthread_mutex_lock(&g_k);
            continue;
        }
        if (best == self) { T[self].status = TS_RUN; g_cur = self; return; }
        T[best].status = TS_RUN;
        g_cur = best;
        if (!T[best].has_host) {
            pthread_t th; pthread_attr_t at;
            pthread_attr_init(&at);
#ifdef __vita__
            pthread_attr_setstacksize(&at, 2u << 20);      /* shortcut: 2 MB; raise if deep game recursion overflows */
#else
            pthread_attr_setstacksize(&at, 64u << 20);
#endif
            T[best].has_host = 1;
            if (pthread_create(&th, &at, host_main, (void *)(intptr_t)best)) { fprintf(stderr, "[k] pthread_create failed\n"); exit(1); }
            pthread_detach(th);
        } else {
            sw_t = k_now_ns(); pthread_cond_signal(&T[best].cv);
        }
        if (T[self].status == TS_DORMANT || T[self].gen != mygen) return;
        while (g_cur != self || T[self].gen != mygen) {
            if (T[self].gen != mygen) { pthread_mutex_unlock(&g_k); pthread_exit(0); }
            pthread_cond_wait(&T[self].cv, &g_k);
        }
        if (sw_t) { uint64_t d = k_now_ns() - sw_t; sw_t = 0; sw_n++; sw_ns += d; sw_all_ns += d; if (d > sw_max) sw_max = d; sw_long += d > 2000000; }
        return;
    }
}

static void exit_current(void) {         /* g_k held; the current thread ends and its host thread returns */
    int self = g_cur;
    T[self].status = TS_DORMANT;
    T[self].has_host = 0;
    T[self].gen++;
    k_dispatch(self);
}

int ee_fexact = 1;
void ee_fpu_setup(void) {                   /* on every host thread that runs game code */
    static int init; if (!init) { init = 1;
#if defined(__arm__)
        ee_fexact = getenv("CON_EEFCLAMP") != NULL;
#ifndef CON_FEXACT_SWITCH
        if (ee_fexact) fprintf(stderr, "[fpu] CON_EEFCLAMP needs a build with -DCON_FEXACT_SWITCH: ignored\n");
        ee_fexact = 0;                      /* game code has the fast forms only: keep flush-to-zero as they expect */
#endif
#endif
    }
#if defined(__arm__)
    if (!ee_fexact) { uint32_t f; __asm__ volatile("vmrs %0, fpscr" : "=r"(f)); f |= 1u << 24; __asm__ volatile("vmsr fpscr, %0" : : "r"(f)); }   /* FZ */
#endif
}
static void *host_main(void *p) {
    int id = (int)(intptr_t)p;
    k_pin_core(0);
    ee_fpu_setup();
    pthread_mutex_lock(&g_k);
    while (g_cur != id) pthread_cond_wait(&T[id].cv, &g_k);
    KThread *t = &T[id];
    uint32_t entry = t->entry;
    pthread_mutex_unlock(&g_k);
    if (k_verbose) fprintf(stderr, "[k] thread %d starts at %08x (priority %d)\n", id, entry, t->prio);
    ee_call(&t->ctx, entry);
    pthread_mutex_lock(&g_k);
    if (k_verbose) fprintf(stderr, "[k] thread %d returned from its entry: exits\n", id);
    exit_current();
    pthread_mutex_unlock(&g_k);
    return 0;
}

static void make_ready(int id, int32_t ret) {
    KThread *t = &T[id];
    t->wait_type = WT_NONE;
    t->wait_ret = ret;
    t->status = TS_READY;
    t->seq = ++g_seq;
    g_need_resched = 1;
}

/* after a syscall that may have readied a better thread */
static void maybe_switch(void) {
    if (g_in_intr || !g_need_resched) return;
    g_need_resched = 0;
    T[g_cur].status = TS_READY;
    k_dispatch(g_cur);
}

uint32_t k_cur_ra(void) { return (uint32_t)T[g_cur].ctx.r[31]; }   /* the sampler's (eesamp.c): the return address of the last call made */
int k_cur_is_decoder(void) { return T[g_cur].entry == CON_DECODER_ENTRY; }

static int32_t block_current(int type, int id) {
    KThread *t = &T[g_cur];
    if (g_in_intr) return KE_ERROR;
    t->status = TS_WAIT;
    t->wait_type = type;
    t->wait_id = id;
    t->wait_seq = ++g_seq;
    k_dispatch(g_cur);
    return t->wait_ret;
}

/* the game's texture decompressor (CON_DECODER_ENTRY): how long it ran at each wakeup */
uint64_t txd_all_ns; static uint64_t txd_t0, txd_ns, txd_max; static unsigned txd_n, txd_h[5];
static void txd_sleep(void) {
    if (!txd_t0) return;
    uint64_t d = k_now_ns() - txd_t0; txd_t0 = 0; txd_all_ns += d;
    if (d < 100000) return;                                   /* nothing to do */
    txd_n++; txd_ns += d; if (d > txd_max) txd_max = d;
    txd_h[d < 2000000 ? 0 : d < 5000000 ? 1 : d < 10000000 ? 2 : d < 15000000 ? 3 : 4]++;
}
void k_txd_report(void) {
    if (sw_n) fprintf(stderr, "  [switch] %u changes between the game's threads, %.0f us each, %.1f ms at most, %u over 2 ms (%.0f ms in all)\n", sw_n, sw_ns / 1e3 / sw_n, sw_max / 1e6, sw_long, sw_ns / 1e6);
    sw_n = sw_long = 0; sw_ns = sw_max = 0;
    if (!txd_n) return;
    fprintf(stderr, "  [texdec] the game's texture decompressor: %.0f ms in %u wakeups with work, longest %.1f ms; up to 2 ms %u, 5 ms %u, 10 ms %u, 15 ms %u, longer %u\n",
            txd_ns / 1e6, txd_n, txd_max / 1e6, txd_h[0], txd_h[1], txd_h[2], txd_h[3], txd_h[4]);
    { extern unsigned vq_n, vq_full; extern uint64_t vq_ns; fprintf(stderr, "  [texdec] vq: %u calls, %u without room, %.0f ms\n", vq_n, vq_full, vq_ns / 1e6); vq_n = vq_full = 0; vq_ns = 0; }
    { extern void ah_report(void), vq_side_report(void); vq_side_report(); ah_report(); }
    txd_n = 0; txd_ns = txd_max = 0; memset(txd_h, 0, sizeof txd_h);
}
const char *ee_func_name(uint32_t addr, uint32_t *start);
static void dump_threads(void) {
    static const char *wt[] = {"-", "sleep", "sema", "delay"};
    for (int i = 1; i < MAX_THREADS; i++) {
        KThread *t = &T[i];
        if (!t->used) continue;
        uint32_t st = 0, ra = (uint32_t)t->ctx.r[31];
        const char *fn = ee_func_name(ra, &st);
        fprintf(stderr, "  thread %d: entry %08x prio %d status %x wait %s %d, ra=%08x (%s+%x)%s\n", i, t->entry, t->prio, t->status,
                wt[t->wait_type], t->wait_id, ra, fn ? fn : "?", ra - st, i == g_cur ? " <- current" : "");
    }
    fprintf(stderr, "  INTC stat %x mask %x, interrupts %s\n", hw_intc_stat, hw_intc_mask, g_ie ? "enabled" : "disabled");
}

/* ---------------- interrupts ---------------- */
static uint32_t g_hfn, g_hcause;                      /* CON_SEMALOG: the handler running */
static int32_t call_handler(uint32_t fn, uint32_t gp, uint32_t a0, uint32_t a1, uint32_t a2) {
    R5900 *ic = &g_ictx;
    g_hfn = fn; g_hcause = a0;
    init_ctx(ic, &T[1].ctx);
    ic->r[4] = a0; ic->r[5] = a1; ic->r[6] = a2;
    ic->r[28] = gp;
    ic->r[29] = IRQ_STACK_TOP;
    g_in_intr++;
    uint64_t pt = prof_on && g_in_intr == 1 ? prof_clock() : 0;
    ee_call(ic, fn);
    if (pt) prof_ns[PROF_INTR] += prof_clock() - pt;
    g_in_intr--;
    return (int32_t)ic->r[2];
}

static void run_handlers(int kind, int cause) {
    for (int i = 0; i < MAX_HANDLERS; i++)
        if (H[i].used && H[i].enabled && H[i].kind == kind && H[i].cause == cause)
            call_handler(H[i].fn, H[i].gp, cause, H[i].arg, 0);
}

/* Deliver pending INTC / DMAC interrupts and due alarms (without switching threads). */
static void deliver_interrupts_(R5900 *c);
static void deliver_interrupts(R5900 *c) { EE_PH_IN(0, 0); deliver_interrupts_(c); EE_PH_OUT(); }   /* handlers: game code */
static void deliver_interrupts_(R5900 *c) {
    (void)c;
    if (g_in_intr || !g_ie) return;
    for (int guard = 0; guard < 8; guard++) {
        /* Interrupts are edge-triggered here: a handler runs once per event, and the INTC_STAT / D_STAT bit
         * stays set for code that polls it (sceGsSyncV clears the vblank bit, then waits for it). */
        uint32_t pend = __atomic_exchange_n(&hw_intc_edge, 0, __ATOMIC_SEQ_CST) & hw_intc_mask;   /* the GS worker raises edges too */
        uint32_t dpend = __atomic_exchange_n(&hw_dmac_edge, 0, __ATOMIC_SEQ_CST) & (hw_dmac_stat >> 16) & 0x3ff;   /* the DMA thread raises edges too */
        uint64_t now = k_now_ns();
        int alarm = -1;
        for (int i = 0; i < MAX_ALARMS; i++) if (A[i].used && A[i].due <= now) { alarm = i; break; }
        if (!pend && !dpend && alarm < 0) return;
        for (int cause = 0; cause < 15; cause++) {
            if (!(pend & (1u << cause))) continue;
            if (cause == INTC_VBON && g_vsync_flag_addr) {
                ee_wr32(cur(), g_vsync_flag_addr, 1);
                if (g_vsync_csr_addr) ee_wr64(cur(), g_vsync_csr_addr, hw_gs_csr);
            }
            run_handlers(0, cause);
        }
        for (int ch = 0; ch < 10; ch++)
            if (dpend & (1u << ch)) run_handlers(1, ch);
        if (alarm >= 0) {
            KAlarm a = A[alarm];
            A[alarm].used = 0;
            if (a.fn) call_handler(a.fn, a.gp, a.a0, a.a1, a.a2);
            else if (T[a.a0].status == TS_WAIT && T[a.a0].wait_type == WT_DELAY) make_ready(a.a0, 0);   /* k_delay_current */
        }
    }
}

void k_tick(R5900 *c) {
    uint64_t now = k_now_ns();
    if (now < g_next_check && !__atomic_load_n(&hw_dmac_edge, __ATOMIC_RELAXED)) return;   /* a finished DMA: its handler chains the next one */
    g_next_check = now + 100000;          /* at most every 0.1 ms */
    if (g_in_intr) return;
    hw_update(now);
    deliver_interrupts(c);
    if (g_need_resched && !g_in_intr) {
        pthread_mutex_lock(&g_k);
        maybe_switch();
        pthread_mutex_unlock(&g_k);
    }
}

void ee_poll(R5900 *c) {
    ee_poll_budget = 4096;
    k_tick(c);
}

/* ---------------- syscalls ---------------- */
static unsigned long long g_syscall_seen[256], g_syscalls_total;
static const char *syscall_name(int n) {
    switch (n) {
    case 1: return "ResetEE"; case 2: return "SetGsCrt"; case 4: return "Exit"; case 6: return "LoadExecPS2"; case 7: return "ExecPS2";
    case 16: return "AddIntcHandler"; case 17: return "RemoveIntcHandler"; case 18: return "AddDmacHandler";
    case 19: return "RemoveDmacHandler"; case 20: return "EnableIntc"; case 21: return "DisableIntc";
    case 22: return "EnableDmac"; case 23: return "DisableDmac"; case 26: return "iEnableIntc"; case 27: return "iDisableIntc";
    case 28: return "iEnableDmac"; case 29: return "iDisableDmac"; case 32: return "CreateThread";
    case 33: return "DeleteThread"; case 34: return "StartThread"; case 35: return "ExitThread"; case 36: return "ExitDeleteThread";
    case 37: return "TerminateThread"; case 38: return "iTerminateThread"; case 39: return "DisableDispatchThread";
    case 40: return "EnableDispatchThread"; case 41: return "ChangeThreadPriority"; case 42: return "iChangeThreadPriority";
    case 43: return "RotateThreadReadyQueue"; case 44: return "iRotateThreadReadyQueue"; case 45: return "ReleaseWaitThread";
    case 46: return "iReleaseWaitThread"; case 47: return "GetThreadId"; case 48: return "ReferThreadStatus";
    case 49: return "iReferThreadStatus"; case 50: return "SleepThread"; case 51: return "WakeupThread";
    case 52: return "iWakeupThread"; case 53: return "CancelWakeupThread"; case 54: return "iCancelWakeupThread";
    case 55: return "SuspendThread"; case 56: return "iSuspendThread"; case 57: return "ResumeThread"; case 58: return "iResumeThread";
    case 59: return "JoinThread"; case 60: return "SetupThread"; case 61: return "SetupHeap"; case 62: return "EndOfHeap";
    case 64: return "CreateSema"; case 65: return "DeleteSema"; case 66: return "SignalSema"; case 67: return "iSignalSema";
    case 68: return "WaitSema"; case 69: return "PollSema"; case 70: return "iPollSema"; case 71: return "ReferSemaStatus";
    case 72: return "iReferSemaStatus"; case 74: return "SetOsdConfigParam"; case 75: return "GetOsdConfigParam";
    case 76: return "GetGsHParam"; case 77: return "GetGsVParam"; case 78: return "SetGsHParam"; case 79: return "SetGsVParam";
    case 90: return "kCopy (patched)"; case 91: return "GetEntryAddress (patched)"; case 92: return "EnableIntcHandler";
    case 93: return "DisableIntcHandler"; case 94: return "EnableDmacHandler"; case 95: return "DisableDmacHandler";
    case 96: return "KSeg0"; case 97: return "EnableCache"; case 98: return "DisableCache"; case 99: return "GetCop0";
    case 100: return "FlushCache"; case 102: return "CpuConfig"; case 103: return "iGetCop0"; case 104: return "iFlushCache";
    case 107: return "sceSifStopDma"; case 108: return "SetCPUTimerHandler"; case 109: return "SetCPUTimer";
    case 112: return "GsGetIMR"; case 113: return "GsPutIMR"; case 115: return "SetVSyncFlag"; case 116: return "SetSyscall";
    case 117: return "_print"; case 118: return "sceSifDmaStat"; case 119: return "sceSifSetDma"; case 120: return "sceSifSetDChain";
    case 121: return "sceSifSetReg"; case 122: return "sceSifGetReg"; case 123: return "ExecOSD"; case 124: return "Deci2Call";
    case 125: return "PSMode"; case 126: return "MachineType"; case 127: return "GetMemorySize"; case 130: return "InitTLB";
    case 131: return "FindAddress"; case 252: return "SetAlarm"; case 253: return "ReleaseAlarm";
    case 254: return "iSetAlarm"; case 255: return "iReleaseAlarm"; default: return "?";
    }
}

static int add_handler(int kind, int cause, uint32_t fn, int next, uint32_t arg, uint32_t gp) {
    (void)next;
    for (int i = 0; i < MAX_HANDLERS; i++)
        if (!H[i].used) { H[i] = (KHandler){1, cause, 1, fn, arg, gp, kind}; return i + 1; }
    return KE_ERROR;
}

static int64_t do_syscall(R5900 *c, int idx) {
    uint32_t a0 = (uint32_t)c->r[4], a1 = (uint32_t)c->r[5], a2 = (uint32_t)c->r[6], a3 = (uint32_t)c->r[7];
    switch (idx) {
    /* --- program control --- */
    case 4: case 6: case 7: case 123:
        fprintf(stderr, "[k] %s called: the program ends here\n", syscall_name(idx));
        exit(0);
    case 60: {                                   /* SetupThread(gp, stack, size, args, root) */
        uint32_t base = a1 == 0xffffffffu ? 0x02000000u - a2 : a1;
        uint32_t sp = base + a2 - 0x2a0;
        T[1].gp = a0; T[1].stack = base; T[1].stack_size = a2;
        g_heap_end = base;
        if (a3) {                                /* argc / argv for main */
            static const char arg0[] = "cdrom0:\\SLUS_205.65;1";
            ee_wr32(c, a3, 1);
            ee_wr32(c, a3 + 4, a3 + 0x44);
            for (unsigned i = 0; i < sizeof arg0; i++) ee_wr8(c, a3 + 0x44 + i, arg0[i]);
        }
        return sp; }
    case 61: if (a1 != 0xffffffffu) g_heap_end = a0 + a1; return a0;       /* SetupHeap */
    case 62: return g_heap_end;                                             /* EndOfHeap */
    case 127: return 0x02000000;                                            /* GetMemorySize */
    case 126: case 125: case 102: return 0;
    case 100: case 104: case 97: case 98: case 130: return 0;               /* caches, TLB */
    case 1: case 3: return 0;
    case 2: return 0;                                                       /* SetGsCrt */
    case 112: return hw_gs_imr;
    case 113: { uint32_t o = hw_gs_imr; hw_gs_imr = a0; return o; }
    case 115: g_vsync_flag_addr = a0; g_vsync_csr_addr = a1; return 0;      /* SetVSyncFlag */
    case 74: g_osd_config = ee_rd32(c, a0); return 0;
    case 75: ee_wr32(c, a0, g_osd_config); return 0;
    case 116: return 0;                                                     /* SetSyscall: patches are not needed */
    case 90: {                                                              /* kCopy(dst, src, n): libkernel patch install */
        for (uint32_t i = 0; i < a2; i += 4) ee_wr32(c, a0 + i, ee_rd32(c, a1 + i));
        return 0; }
    case 91: return 0;
    case 117: {                                                             /* _print: kernel printf (format only) */
        char buf[256]; int i = 0;
        for (; i < 255 && (buf[i] = (char)ee_rd8(c, a0 + i)); i++) {}
        buf[i] = 0; fprintf(stdout, "%s", buf); fflush(stdout); return 0; }
    case 124: return 0;                                                     /* Deci2Call: no debugger */
    case 99: case 103: return ee_mfc0(c, (int)a0);
    /* --- SIF (the IOP side is replaced at library level; these keep low-level callers happy) --- */
    case 118: return -1;                                                    /* sceSifDmaStat: transfer finished */
    case 119: {                                                             /* sceSifSetDma(descs, n): EE -> IOP memory */
        static int id = 1;
        for (uint32_t i = 0; i < a1; i++)
            iop_dma_from_ee(c, ee_rd32(c, a0 + 16 * i), ee_rd32(c, a0 + 16 * i + 4), ee_rd32(c, a0 + 16 * i + 8));
        return id++; }
    case 120: case 107: return 0;
    case 121: g_sif_reg[a0 & 31] = a1; return 0;
    case 122: return a0 == 4 ? (g_sif_reg[4] | 0x70000) : g_sif_reg[a0 & 31];
    /* --- interrupts --- */
    case 16: return add_handler(0, (int)a0, a1, (int)a2, a3, (uint32_t)c->r[28]);
    case 18: return add_handler(1, (int)a0, a1, (int)a2, a3, (uint32_t)c->r[28]);
    case 17: case 19: if (a1 >= 1 && a1 <= MAX_HANDLERS) H[a1 - 1].used = 0; return 0;
    case 20: case 26: { int was = (hw_intc_mask >> a0) & 1; hw_intc_mask |= 1u << a0; return !was; }
    case 21: case 27: { int was = (hw_intc_mask >> a0) & 1; hw_intc_mask &= ~(1u << a0); return was; }
    case 22: case 28: { int was = (hw_dmac_stat >> (16 + a0)) & 1; hw_dmac_stat |= 1u << (16 + a0); return !was; }
    case 23: case 29: { int was = (hw_dmac_stat >> (16 + a0)) & 1; hw_dmac_stat &= ~(1u << (16 + a0)); return was; }
    case 92: case 94: if (a1 >= 1 && a1 <= MAX_HANDLERS) H[a1 - 1].enabled = 1; return 0;
    case 93: case 95: if (a1 >= 1 && a1 <= MAX_HANDLERS) H[a1 - 1].enabled = 0; return 0;
    case 252: case 254: {                                                   /* SetAlarm(hsyncs, handler, arg) */
        for (int i = 0; i < MAX_ALARMS; i++)
            if (!A[i].used) {
                A[i] = (KAlarm){1, k_now_ns() + (uint64_t)(a0 & 0xffff) * 63556ull, a1, i + 1, a0 & 0xffff, a2, (uint32_t)c->r[28]};
                return i + 1;
            }
        return KE_ERROR; }
    case 253: case 255: if (a0 >= 1 && a0 <= MAX_ALARMS) A[a0 - 1].used = 0; return 0;
    /* --- threads --- */
    case 32: {                                                              /* CreateThread(param) */
        for (int i = 2; i < MAX_THREADS; i++) {
            if (T[i].used) continue;
            KThread *t = &T[i];
            int gen = t->gen;
            pthread_cond_t cv = t->cv;
            memset(t, 0, sizeof *t);
            t->gen = gen + 1; t->cv = cv;
            t->used = 1; t->status = TS_DORMANT;
            t->entry = ee_rd32(c, a0 + 4); t->stack = ee_rd32(c, a0 + 8); t->stack_size = ee_rd32(c, a0 + 12);
            t->gp = ee_rd32(c, a0 + 16); t->init_prio = t->prio = (int)ee_rd32(c, a0 + 20);
            t->attr = ee_rd32(c, a0 + 28); t->option = ee_rd32(c, a0 + 32);
            return i;
        }
        return KE_ERROR; }
    case 34: {                                                              /* StartThread(id, arg) */
        if (!valid_tid(a0) || T[a0].status != TS_DORMANT) return KE_ERROR;
        KThread *t = &T[a0];
        init_ctx(&t->ctx, &T[1].ctx);
        t->ctx.r[4] = a1;
        t->ctx.r[28] = t->gp;
        t->ctx.r[29] = t->stack + t->stack_size - 0x2a0;
        t->prio = t->init_prio;
        t->wakeups = 0;
        make_ready(a0, 0);
        return a0; }
    case 35: case 36: exit_current(); pthread_mutex_unlock(&g_k); pthread_exit(0); return 0;
    case 33: if (!valid_tid(a0) || T[a0].status != TS_DORMANT) return KE_ERROR; T[a0].used = 0; return a0;
    case 37: case 38: {                                                     /* TerminateThread */
        if (!valid_tid(a0) || (int)a0 == g_cur) return KE_ERROR;
        KThread *t = &T[a0];
        t->status = TS_DORMANT; t->wait_type = WT_NONE;
        if (t->has_host) { t->has_host = 0; t->gen++; pthread_cond_signal(&t->cv); }
        return a0; }
    case 39: case 40: return 0;
    case 41: case 42: {                                                     /* ChangeThreadPriority(id, prio) */
        int id = tid_of((int)a0);
        if (!valid_tid(id)) return KE_ERROR;
        int old = T[id].prio;
        T[id].prio = (int)a1;
        if (T[id].status == TS_READY) T[id].seq = ++g_seq;
        g_need_resched = 1;
        return old; }
    case 43: case 44: {                                                     /* RotateThreadReadyQueue(prio) */
        int prio = (int)a0, first = -1;
        if (T[g_cur].prio == prio && !g_in_intr) first = g_cur;
        else for (int i = 1; i < MAX_THREADS; i++)
            if (T[i].used && T[i].status == TS_READY && T[i].prio == prio && (first < 0 || T[i].seq < T[first].seq)) first = i;
        if (first >= 0) T[first].seq = ++g_seq;
        g_need_resched = 1;
        return 0; }
    case 45: case 46:                                                       /* ReleaseWaitThread */
        if (!valid_tid(a0) || T[a0].status != TS_WAIT) return KE_ERROR;
        make_ready(a0, KE_RELEASE_WAIT); return a0;
    case 47: return g_in_intr ? KE_ERROR : g_cur;
    case 48: case 49: {                                                     /* ReferThreadStatus(id, info) */
        int id = tid_of((int)a0);
        if (!valid_tid(id)) return KE_ERROR;
        KThread *t = &T[id];
        if (a1) {
            uint32_t v[12] = {t->status, t->entry, t->stack, t->stack_size, t->gp, t->init_prio, t->prio,
                              t->attr, t->option, t->wait_type, t->wait_id, t->wakeups};
            for (int i = 0; i < 12; i++) ee_wr32(c, a1 + 4 * i, v[i]);
        }
        return t->status; }
    case 50: {                                                              /* SleepThread */
        int32_t r = g_cur; int dec = T[g_cur].entry == CON_DECODER_ENTRY;
        if (dec) txd_sleep();
        if (T[g_cur].wakeups > 0) T[g_cur].wakeups--;
        else if (block_current(WT_SLEEP, 0) != 0) r = T[g_cur].wait_ret;
        if (dec) { hw_t0_mark_now(); txd_t0 = k_now_ns(); }
        return r; }
    case 51: case 52: {                                                     /* WakeupThread */
        if (!valid_tid(a0)) return KE_ERROR;
        KThread *t = &T[a0];
        if (t->status == TS_WAIT && t->wait_type == WT_SLEEP) make_ready(a0, a0);
        else t->wakeups++;
        return a0; }
    case 53: case 54: { int id = tid_of((int)a0); if (!valid_tid(id)) return KE_ERROR; int n = T[id].wakeups; T[id].wakeups = 0; return n; }
    case 55: case 56: if (!valid_tid(a0)) return KE_ERROR; T[a0].suspended = 1; return a0;
    case 57: case 58: if (!valid_tid(a0)) return KE_ERROR; T[a0].suspended = 0; g_need_resched = 1; return a0;
    case 59: return 0;
    /* --- semaphores --- */
    case 64: {                                                              /* CreateSema(param) */
        for (int i = 1; i < MAX_SEMAS; i++)
            if (!S[i].used) {
                S[i] = (KSema){1, (int)ee_rd32(c, a0 + 8), (int)ee_rd32(c, a0 + 4), (int)ee_rd32(c, a0 + 8), ee_rd32(c, a0 + 16), ee_rd32(c, a0 + 20)};
                return i;
            }
        return KE_ERROR; }
    case 65: {                                                              /* DeleteSema */
        if (a0 >= MAX_SEMAS || !S[a0].used) return KE_ERROR;
        for (int i = 1; i < MAX_THREADS; i++)
            if (T[i].used && T[i].status == TS_WAIT && T[i].wait_type == WT_SEMA && T[i].wait_id == (int)a0) make_ready(i, KE_WAIT_DELETE);
        S[a0].used = 0; return a0; }
    case 66: case 67: {                                                     /* SignalSema */
        if (a0 >= MAX_SEMAS || !S[a0].used) return KE_ERROR;
        { static int on = -1; if (on < 0) on = getenv("CON_SEMALOG") != NULL;
          if (on && (a0 == 4 || a0 == 10)) { static unsigned n; uint32_t st = 0; const char *fn = g_in_intr ? ee_func_name(g_hfn, &st) : ee_func_name((uint32_t)c->r[31], &st);
            if (n++ % 500 < 6) fprintf(stderr, "[sema] %u signalled %s %s (cause %u) t=%.3f ms\n", a0, g_in_intr ? "by handler" : "by thread code at", fn ? fn : "?", g_hcause, k_now_ns() / 1e6); } }
        int w = -1;
        for (int i = 1; i < MAX_THREADS; i++)
            if (T[i].used && T[i].status == TS_WAIT && T[i].wait_type == WT_SEMA && T[i].wait_id == (int)a0 &&
                (w < 0 || T[i].wait_seq < T[w].wait_seq)) w = i;
        if (w >= 0) make_ready(w, a0); else S[a0].count++;
        return a0; }
    case 68:                                                                /* WaitSema */
        if (a0 >= MAX_SEMAS || !S[a0].used) return KE_ERROR;
        if (S[a0].count > 0) { S[a0].count--; return a0; }
        return block_current(WT_SEMA, a0);
    case 69: case 70:                                                       /* PollSema */
        if (a0 >= MAX_SEMAS || !S[a0].used) return KE_ERROR;
        if (S[a0].count > 0) { S[a0].count--; return a0; }
        return KE_SEMA_ZERO;
    case 71: case 72: {                                                     /* ReferSemaStatus */
        if (a0 >= MAX_SEMAS || !S[a0].used) return KE_ERROR;
        int waiting = 0;
        for (int i = 1; i < MAX_THREADS; i++)
            if (T[i].used && T[i].status == TS_WAIT && T[i].wait_type == WT_SEMA && T[i].wait_id == (int)a0) waiting++;
        ee_wr32(c, a1, S[a0].count); ee_wr32(c, a1 + 4, S[a0].max); ee_wr32(c, a1 + 8, S[a0].init);
        ee_wr32(c, a1 + 12, waiting); ee_wr32(c, a1 + 16, S[a0].attr); ee_wr32(c, a1 + 20, S[a0].option);
        return a0; }
    default:
        return -2;                                                          /* "not implemented" marker */
    }
}

void ee_syscall(R5900 *c) {
    int n = (int)(int32_t)(uint32_t)c->r[3];
    int idx = n < 0 ? -n : n;
    if (!g_in_intr) k_tick(c);
    pthread_mutex_lock(&g_k);
    g_syscalls_total++;
    int64_t ret = do_syscall(c, idx);
    if (ret == -2 && idx != 91) {
        static int warned[256];
        if (idx < 256 && !warned[idx]++) fprintf(stderr, "[k] syscall %d (%s) not implemented, returns 0 (pc~%08x)\n", n, syscall_name(idx), c->pc);
        ret = 0;
    }
    if (idx < 256) {
        unsigned long long k = ++g_syscall_seen[idx];
        if (k_verbose >= 2 || (k_verbose && k <= 2))
            fprintf(stderr, "[k] %s(%x, %x, %x) -> %llx  [thread %d, pc~%08x]\n", syscall_name(idx), (uint32_t)c->r[4],
                    (uint32_t)c->r[5], (uint32_t)c->r[6], (unsigned long long)ret, g_cur, c->pc);
    }
    c->r[2] = (uint64_t)ret;
    maybe_switch();
    pthread_mutex_unlock(&g_k);
}

/* ---------------- COP0 ---------------- */
uint32_t ee_mfc0(R5900 *c, int reg) {
    if (reg == 9) return (uint32_t)(k_now_ns() * 294912ull / 1000000ull);    /* Count at 294.912 MHz */
    if (reg == 12) return (c->cop0[12] & ~0x10001u) | (g_ie ? 0x10001u : 1u);
    if (reg == 15) return 0x2e20;
    return c->cop0[reg];
}
void ee_mtc0(R5900 *c, int reg, uint32_t v) {
    c->cop0[reg] = v;
    if (reg == 12) g_ie = (v >> 16) & 1;
}
void ee_cop0_op(R5900 *c, uint32_t word) {
    if (word == 0x42000039u) g_ie = 0;                                  /* di */
    else if (word == 0x42000038u) { g_ie = 1; g_next_check = 0; k_tick(c); }   /* ei */
}
int ee_cpcond0(R5900 *c) { (void)c; return 1; }        /* DMA finished */

/* Run fn(a0, a1, a2) in interrupt context after delay_ns (completion callbacks of the IOP stand-ins). */
void k_schedule_call(uint64_t delay_ns, uint32_t fn, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t gp) {
    for (int i = 0; i < MAX_ALARMS; i++)
        if (!A[i].used) { A[i] = (KAlarm){1, k_now_ns() + delay_ns, fn, a0, a1, a2, gp}; g_next_check = 0; return; }
    fprintf(stderr, "[k] callback queue full: dropped call to %08x\n", fn);
}

/* Block the running thread for ns (IOP stand-ins use it so a synchronous RPC takes time, as on the PS2). */
void k_delay_current(uint64_t ns) {
    if (g_in_intr) return;
    pthread_mutex_lock(&g_k);
    k_schedule_call(ns, 0, g_cur, 0, 0, 0);
    block_current(WT_DELAY, 0);
    pthread_mutex_unlock(&g_k);
}

/* ---------------- watchdog: what is running, every 5 s ---------------- */
const char *ee_func_name(uint32_t addr, uint32_t *start);
extern unsigned long long hw_frames;

static void *watchdog(void *p) {
#ifdef __vita__
    k_cpu_reg(5); sceKernelChangeThreadPriority(sceKernelGetThreadId(), 189);   /* only in time nobody else wants */
#endif
    prof_on = getenv("CON_TIMING") && atoi(getenv("CON_TIMING"));   /* CON_TIMING=0 with CON_SITES=1: the profile by labels only */
    if (prof_on) {                                /* calibrate: the clock is a costly call on the Vita and in Vita3K */
        uint64_t best = ~0ull;
        for (int i = 0; i < 1000; i++) { uint64_t a = prof_clock(), b = prof_clock(); if (b - a < best) best = b - a; }
        prof_ovh = best;
        fprintf(stderr, "[timing] clock call %llu ns\n", (unsigned long long)best);
    }
    (void)p;
    unsigned long long last_sys = 0, last_frames = 0;
    int exit_after = getenv("CON_EXIT_AFTER") ? atoi(getenv("CON_EXIT_AFTER")) : 0, elapsed = 0;   /* test aid: seconds */
    for (;;) {
        k_sleep_us(5000000);
        elapsed += 5;
        if (exit_after && elapsed >= exit_after) { PGO_DUMP(); fprintf(stderr, "[k] CON_EXIT_AFTER reached\n"); exit(0); }
        R5900 *c = g_in_intr ? &g_ictx : &T[g_cur].ctx;
        uint32_t ra = (uint32_t)c->r[31], st = 0;
        const char *fn = ee_func_name(ra, &st);
        extern unsigned long long gs_flips; static unsigned long long last_flips;
        cores_report();
        fprintf(stderr, "[watchdog] %llu game frames, ", gs_flips - last_flips); last_flips = gs_flips;
        static unsigned cpu_fr;
        { static int efe = -2; static uint32_t last_efe;   /* engineFrameEnd calls: game frames also where the display buffer never changes (gameplay) */
          if (efe == -2) { efe = -1; for (int i = 0; i < ee_func_count; i++) if (ee_func_table[i].name && !strcmp(ee_func_table[i].name, "engineFrameEnd")) efe = i;
#ifdef EE_PROF_FRAME
            if (efe != EE_PROF_FRAME) fprintf(stderr, "[k] engineFrameEnd is function %d, not %d: fix EE_PROF_FRAME in ee.h (frame counts are wrong)\n", efe, EE_PROF_FRAME);
#endif
          }
          if (efe >= 0) { fprintf(stderr, "%u engine frames, ", cpu_fr = ee_prof[efe] - last_efe); last_efe = ee_prof[efe]; } }
        fprintf(stderr, "%s %d, ra=%08x (in %s+%x), %llu syscalls and %llu vblanks in the last 5 s; "
                "%llu GS register writes, %llu FINISH, %llu VU1 program starts so far\n",
                g_in_intr ? "interrupt over thread" : "thread", g_cur, ra, fn ? fn : "?", ra - st,
                g_syscalls_total - last_sys, hw_frames - last_frames, gs_writes, gs_finishes, vif_mscals);
        last_sys = g_syscalls_total; last_frames = hw_frames;
        {
            static const char *pn[PROF_N] = {"VU1", "VU0", "GS triangles", "GS sprites", "GS transfers", "display", "of which textures", "EE DMA (with VU1)", "VIF unpacks", "XGKICK packets", "interrupt handlers (with the DMA they start)", "DMA chain capture on the EE", "of which counting walk", "of which waiting for ring space", "EE waiting: DMA queue full", "EE waiting: VU1 drain"};
            extern unsigned long long vu_total_instrs; static unsigned long long last_vi;
            fprintf(stderr, "  VU instructions in the last 5 s: %llu", vu_total_instrs - last_vi); last_vi = vu_total_instrs;
            { extern unsigned long long vu1_native_runs, vu1_interp_runs, vu1_bails; static unsigned long long ln, li, lb;
              fprintf(stderr, " (VU1 runs: %llu translated, %llu interpreted, %llu bailed)", vu1_native_runs - ln, vu1_interp_runs - li, vu1_bails - lb);
              ln = vu1_native_runs; li = vu1_interp_runs; lb = vu1_bails; }
            fprintf(stderr, "; time:");
            for (int i = 0; i < PROF_N; i++) { fprintf(stderr, " %s %.2f s%s", pn[i], prof_ns[i] / 1e9, i + 1 < PROF_N ? "," : "\n"); prof_ns[i] = 0; }
            { extern unsigned long vu1_uploads, mc_rows, mc_seen, mc_sent; { extern unsigned long pt_runs, pt_drawn, pt_no; if (pt_runs | pt_no) fprintf(stderr, "  [particles] %lu lists of 30 natively, %lu sent; %lu by the program\n", pt_runs, pt_drawn, pt_no); pt_runs = pt_drawn = pt_no = 0; } fprintf(stderr, "  [vucode] uploads of VU1 code: %lu; automap: %lu rows, %lu cells, %lu of them drawn\n", vu1_uploads, mc_rows, mc_seen, mc_sent); vu1_uploads = mc_rows = mc_seen = mc_sent = 0; }
        }
        { extern uint64_t gsw_idle_ns, gsw_full_ns, dj_idle_ns; static uint64_t i0, f0, k0, d0;
          fprintf(stderr, "  idle: EE %.2f s, GS worker %.2f s; DMA thread %.2f s; EE waiting for the GS worker %.2f s\n",
                  (k_idle_ns - k0) / 1e9, (gsw_idle_ns - i0) / 1e9, (dj_idle_ns - d0) / 1e9, (gsw_full_ns - f0) / 1e9);
          k0 = k_idle_ns; i0 = gsw_idle_ns; f0 = gsw_full_ns; d0 = dj_idle_ns;
          { extern void iso_ra_report(void); iso_ra_report(); { extern void hle_cdReport(void); hle_cdReport(); } k_txd_report(); }
          static const char *wn[] = {"running", "sleep", "sema", "delay"};
          fprintf(stderr, "  EE idle while the main thread waits on:");
          for (int k = 0; k < 3; k++) { int b = 0; for (int j = 1; j < 1024; j++) if (k_idle_why[j] > k_idle_why[b]) b = j;
              if (!k_idle_why[b]) break; fprintf(stderr, " %s %d %.2f s;", wn[(b >> 8) & 3], b & 255, k_idle_why[b] / 1e9); k_idle_why[b] = 0; }
          memset(k_idle_why, 0, sizeof k_idle_why); fprintf(stderr, "\n"); }
        { extern unsigned long long gs_pace[8]; static unsigned long long p0[8];   /* frame pacing: game frames by vblanks taken */
          fprintf(stderr, "  vblanks per game frame:"); for (int i = 1; i < 8; i++) if (gs_pace[i] - p0[i]) fprintf(stderr, " %d%s: %llu", i, i == 7 ? "+" : "", gs_pace[i] - p0[i]);
          fprintf(stderr, "\n"); memcpy(p0, gs_pace, sizeof p0); }
        cpu_report(cpu_fr); { extern void spu_report(unsigned); spu_report(cpu_fr); }
        { extern void gq_stats(void); gq_stats(); }
        { extern void gpu_stats(void); gpu_stats(); }
        { extern void vu_prof_report(void), hle_water_report(void); vu_prof_report(); hle_water_report(); }
        { extern void ee_samp_report(void); ee_samp_report();
        { void libcount_report(void); libcount_report(); }   /* prints only in a LIBCOUNT build */
#ifdef EE_FCOUNT
        { extern unsigned long long ee_fc_over, ee_fc_den, ee_fc_opinf, ee_fc_opden, ee_fc_ops, ee_fc_opnan; extern uint32_t ee_fc_nanfn, ee_fc_overfn;
          fprintf(stderr, "  [fcount] EE float results %llu: overflow %llu (last in %s), denormal %llu; operands Inf/NaN pattern %llu (NaN %llu, last in %s), denormal %llu\n", ee_fc_ops, ee_fc_over,
                  ee_fc_over ? ee_func_table[ee_fc_overfn].name : "-", ee_fc_den, ee_fc_opinf, ee_fc_opnan, ee_fc_opnan ? ee_func_table[ee_fc_nanfn].name : "-", ee_fc_opden); }
#endif
 }
        if (k_verbose || prof_on) dump_threads();
        if (k_verbose) {                           /* most-called functions in the last 5 s */
            static uint32_t prev[65536];
            int top[200] = {0}; uint32_t topn[200] = {0};
            for (int i = 0; i < ee_func_count; i++) {
                uint32_t d = ee_prof[i] - prev[i]; prev[i] = ee_prof[i];
                for (int k = 0; k < 200; k++) if (d > topn[k]) {
                    memmove(top + k + 1, top + k, (199 - k) * sizeof top[0]); memmove(topn + k + 1, topn + k, (199 - k) * sizeof topn[0]);
                    top[k] = i; topn[k] = d; break;
                }
            }
            fprintf(stderr, "  most called:");
            for (int k = 0; k < 200 && topn[k]; k++) fprintf(stderr, " %s %u%s", ee_func_table[top[k]].name, topn[k], k % 5 == 4 ? "\n             " : ",");
            fprintf(stderr, "\n");
        }
    }
    return 0;
}

/* ---------------- start-up ---------------- */
R5900 *k_init(uint8_t *ram, uint8_t *spr, uint8_t *vu0mem) {
    for (int i = 0; i < MAX_THREADS; i++) pthread_cond_init(&T[i].cv, 0);
    KThread *m = &T[1];
    m->used = 1; m->status = TS_RUN; m->prio = m->init_prio = 0; m->has_host = 1;
    m->ctx.ram = ram; m->ctx.spr = spr; m->ctx.vu0mem = vu0mem;
    m->ctx.vf[0].f[3] = 1.0f;
    g_cur = 1;
    hw_init();
#ifdef KW_WIN_TIMER
    kw_init();
#endif
    pthread_t wd;
    pthread_create(&wd, 0, watchdog, 0);
    pthread_detach(wd);
    return &m->ctx;
}

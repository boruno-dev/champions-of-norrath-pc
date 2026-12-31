/* Internal interface between the stand-in PS2 kernel (kernel.c) and the hardware registers (hw.c). */
#pragma once
#include "ee.h"

/* time */
uint64_t k_now_ns(void);
void k_sleep_us(int us);

/* interrupt controller state (owned by hw.c) */
extern uint32_t hw_intc_stat, hw_intc_mask;       /* INTC_STAT / INTC_MASK: bit n = cause n */
extern uint32_t hw_dmac_stat;
extern uint32_t hw_intc_edge, hw_dmac_edge;          /* newly raised: delivered once, stat bits stay for polling */                     /* D_STAT: bits 0-9 channel done, 16-25 channel mask */
extern uint64_t hw_gs_csr;
void hw_update(uint64_t now);                     /* advance timers and vblank to `now`, raising INTC bits */
#ifdef _WIN32
uint64_t hw_next_vblank_ns(void);
#endif
void hw_init(void);

/* graphics front end (gif.c) */
extern uint8_t hw_vu0_code[0x1000], hw_vu1_code[0x4000], hw_vu1_data[0x4000];
extern uint32_t hw_gs_imr;
extern unsigned long long gs_writes, gs_finishes, vif_mscals;
int gif_dma(R5900 *c, int ch, uint32_t chcr, uint32_t madr, uint32_t qwc, uint32_t tadr);   /* 1: queued to the DMA thread, hw_dma_done() ends it */
void hw_dma_done(int ch);                  /* hw.c: a DMA finished (any thread): STR off, D_STAT, interrupt */
void k_wake(void);                         /* kernel.c: something may have woken an EE thread (interrupt raised by another thread) */

/* kernel */
R5900 *k_init(uint8_t *ram, uint8_t *spr, uint8_t *vu0mem);   /* returns the main thread's context */
void k_tick(R5900 *c);                             /* deliver due interrupts; may switch threads */
extern int k_verbose;
void k_delay_current(uint64_t ns);
void k_schedule_call(uint64_t delay_ns, uint32_t fn, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t gp);

/* IOP stand-ins (iop.c) */
void iop_init(const char *iso_path);
void iop_dma_from_ee(R5900 *c, uint32_t ee_src, uint32_t iop_dst, uint32_t size);

enum { INTC_GS = 0, INTC_SBUS = 1, INTC_VBON = 2, INTC_VBOF = 3, INTC_VIF0 = 4, INTC_VIF1 = 5, INTC_VU0 = 6,
       INTC_VU1 = 7, INTC_IPU = 8, INTC_TIM0 = 9, INTC_TIM1 = 10, INTC_TIM2 = 11, INTC_TIM3 = 12 };

/* coarse time accounting (ns), printed by the watchdog */
enum { PROF_VU1, PROF_VU0, PROF_GS_TRI, PROF_GS_SPRITE, PROF_GS_XFER, PROF_GS_VSYNC, PROF_GS_TEX, PROF_DMA, PROF_UNPACK, PROF_KICK, PROF_INTR, PROF_CAP, PROF_CAPCOUNT, PROF_CAPWAIT, PROF_QWAIT, PROF_DRAIN, PROF_N };   /* GS_TEX: decode + content checks, inside GS_TRI; DMA: VIF/GIF DMA chains on the EE, VU1 runs included */
extern uint64_t prof_ns[PROF_N];
uint64_t prof_clock(void);
extern volatile uint32_t ee_ph;              /* eesamp.c (CON_EESAMP): the EE's phase, kind << 24 | detail */
/* the async DMA thread (gif.c dj_main) has its own phase, told apart by its stack range: one subtract and compare */
extern volatile uint32_t dj_ph; extern uintptr_t dj_stk_lo, dj_stk_n;
static inline volatile uint32_t *ph_ptr(void) { uintptr_t sp = (uintptr_t)__builtin_frame_address(0); return sp - dj_stk_lo < dj_stk_n ? &dj_ph : &ee_ph; }
#define EE_PH_IN(kind, d) volatile uint32_t *ph_p_ = ph_ptr(); uint32_t ph_sv_ = *ph_p_; *ph_p_ = (uint32_t)(kind) << 24 | (d)
#define EE_PH_OUT() (*ph_p_ = ph_sv_)
void k_pin_core(int core);                  /* Vita: run the calling thread on user core 0-2 only (no-op elsewhere) */
extern int prof_on;                         /* CON_TIMING=1 */
/* times 1 call in 16 and scales: clock_gettime per triangle / upload qword cost more than the work on the Vita */
#define PROF_START(v) static unsigned v##_n; uint64_t v = (prof_on && !(++v##_n & 15)) ? prof_clock() : 0
extern uint64_t prof_ovh;                   /* cost of one prof_clock() call, taken out of every sample */
#define PROF_END(i, v) ((v) ? (void)(prof_ns[i] += prof_sub(prof_clock() - (v)) * 16) : (void)0)
static inline uint64_t prof_sub(uint64_t d) { return d > prof_ovh ? d - prof_ovh : 0; }


/* CoN's texDecompressThread decodes textures only while timer 0 (reset at frame start) < 0x2048: spare time in a
 * PS2-speed frame. A slower host never has any, so the world textures never decode and the scenery is not drawn.
 * That thread reads timer 0 counted from its last wakeup instead: a per-frame decode slice on any host. */
#define CON_DECODER_ENTRY 0x0016f8b8u
int k_cur_is_decoder(void);
void hw_t0_mark_now(void);

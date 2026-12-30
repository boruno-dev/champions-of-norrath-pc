/* GS (Graphics Synthesizer) in software, and the display backend it hands finished frames to. */
#ifndef GS_H
#define GS_H
#include <stdint.h>

extern uint32_t gs_vram[1 << 20];          /* 4 MB local memory */
extern uint64_t hw_gs_priv[0x2000 / 8];     /* privileged registers 0x12000000-0x12001fff (hw.c) */

void gs_write(int reg, uint64_t v);         /* general register write (A+D address) */
void gs_image(const uint64_t *d, int n);   /* n 64-bit words of IMAGE data (same as n HWREG writes) */
void gs_packed(int r, uint64_t lo, uint64_t hi);
void gs_packed_n(const uint32_t *q, int n, uint64_t regs, int nreg, int *ri);   /* n PACKED quadwords of one tag */   /* GIF PACKED register descriptor 0-0xd */
void gs_tag_start(void);                    /* a GIFtag was read: Q resets to 1.0 */
void gs_vsync(void);                        /* vblank: read out the display buffer (GS worker) */
void gsw_vsync(void);                       /* gif.c: queue a vblank for the GS worker */
void gs_raise(int bit);                     /* gif.c: CSR event + GS interrupt */

/* CON_SITES=1: what the GS worker is doing. Its parts label themselves for the time they run (WS(n), names in ws_names.h) and
   another thread reads the label every 100 us (gif.c), so the profile costs a byte store per call, not two clock reads */
extern volatile uint8_t ws_site;
static inline void ws_end(uint8_t *o) { ws_site = *o; }
#define WS(n) __attribute__((cleanup(ws_end))) uint8_t ws_old_ = ws_site; ws_site = (n)

#define WSL(n) (ws_site = (n))                 /* a step inside a labelled function: until its end or the next one */

/* The GS worker's reading ahead (22 Dec): its records come from another core and its tables are spread, and the A9 fetches nothing by
   itself (the same gave the DMA thread 3 ms a frame on the Vita). CON_NOGSPLD=1: off. Far: 256 bytes on, for data read in a row. */
extern int gs_pld;
#define GPLD(p) do { if (gs_pld) __builtin_prefetch(p); } while (0)
#define GPLD_ROW(q) do { if (gs_pld && !((uintptr_t)(q) & 31)) __builtin_prefetch((const uint8_t *)(q) + 256); } while (0)

/* display backend (win_display.c on PC) */
void disp_init(void);
void disp_present(const uint32_t *xrgb, int w, int h);   /* 0x00RRGGBB pixels, row-major */

extern uint16_t iop_pad_buttons;            /* active low, iop.c */
extern uint8_t iop_pad_sticks[4];
#endif

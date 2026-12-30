/* VU0 / VU1 microprogram interpreter (vu.c) and the VIF / GIF hooks it uses (gif.c). */
#ifndef VU_H
#define VU_H
#include <stdint.h>
#include "ee.h"

typedef struct VU {
    vf_t vf[32], acc;
    uint16_t vi[16];
    float q, p, i, q_pend, p_pend;
    int q_wait, p_wait;
    uint32_t r, mac, status, clip;
    uint8_t *mem, *code;
    uint32_t mem_mask, code_mask;
    uint32_t pc, top, itop;
    int id, running;
    unsigned long long instrs;
    uint64_t cycle, q_done, p_done;
    uint64_t vf_ready[32][4];                /* cycle each field's pending write completes */
    struct { uint64_t at; uint32_t mac, st, clipf; int kind; } fq[16];   /* flag writes in flight */
    int fq_head, fq_n;
} VU;

extern VU vu1;
extern uint8_t hw_vu0_code[0x1000], hw_vu1_code[0x4000], hw_vu1_data[0x4000];
void vu_run(VU *v, uint32_t pc);           /* run from byte address pc until the E bit */
void vu1_init(void);
void vu0_run_ee(R5900 *c, uint32_t addr);  /* VU0 microprogram on the EE's COP2 registers */
void gif_path1(uint32_t qaddr);            /* XGKICK: GIF packet from VU1 memory */
#endif

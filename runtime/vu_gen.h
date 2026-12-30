/* Interface to the translated VU1 microprograms (out/vu1_gen.c, made by tools/vu_translate.py). */
#ifndef VU_GEN_H
#define VU_GEN_H
#include "vu.h"
typedef void (*VuFn)(VU *v);
typedef struct { uint64_t hash; uint32_t pc; VuFn fn; } VuProg;
extern const VuProg vu1_progs[];
extern const int vu1_nprogs;
extern const VuProg vu0_progs[];   /* out/vu0_gen.c: VU0 microprograms called from the EE */
extern const int vu0_nprogs;
#endif

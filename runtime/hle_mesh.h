/* High-level model of the skinned-mesh VU1 program 0210 (see hle_mesh.c) */
#ifndef HLE_MESH_H
#define HLE_MESH_H
#include <stdint.h>
#include "vu.h"

#define HLE_MAXV 256                  /* vertices per call */
#define HLE_MAXS 512                  /* output slots per packet */
typedef struct { uint8_t nb; uint16_t ma[4]; uint32_t w[4]; } HleVert;   /* matrices (VU qword addresses) and weights (0..255) */
typedef struct { int16_t rv, xv; int32_t w; } HleSlot;                   /* the vertex in the slot's RGBA / XYZ, XYZ w word */
typedef struct {
    uint32_t n, top, vi3, ns, clip;
    uint32_t tag[4];
    HleVert v[HLE_MAXV];
    HleSlot s[HLE_MAXS];
} HleMesh;

int hle0210_build(const VU *v, const uint8_t *m, HleMesh *h);
void hle0210_eval_vertex(const VU *v, const uint8_t *m, const HleMesh *h, int i, uint32_t rgba[4], uint32_t xyz[3]);
int hle0210_run(VU *v);
int hle0220_run(VU *v);             /* program 0220 natively (0: run the program instead) */             /* stage A: the program run natively (0: run the program instead) */
int hle_gpumesh(VU *v, uint32_t prog);   /* 0210 / 0220 / 0230 queued for the GPU (0: run it here) */
void hle0230_check(const VU *before, const uint8_t *m_before, const uint8_t *m_after);
void hle0210_check(const VU *before, const uint8_t *m_before, const uint8_t *m_after);
#endif

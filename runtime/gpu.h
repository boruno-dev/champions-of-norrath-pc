/* GS on the GPU: the command queue between the GS front end (gs.c / gs_gpu.inc, runs on the EE threads)
 * and the render thread (gl_render.c), which owns the GL context (desktop GL on the PC, vitaGL on the Vita). */
#ifndef GPU_H
#define GPU_H
#include <stdint.h>

/* Vertex in render-target pixels (GS coordinates + 0.5), z normalised to 0..1, raw GS colour bytes,
 * texture S T Q (UV mode: u v 1 in texels) and the raw fog value 0..255. */
typedef struct { float x, y, z; uint8_t c[4]; float s, t, q, f; } GVtx;
#ifndef __vita__
/* Text batches draw the integer-offset field first, followed by the
   quarter-texel field. The same glyph appears at the same screen position. */
static inline int glyph_stride(const GVtx *v, const uint16_t *ix, unsigned n, int height) {
    if (n < 12 || n % 6) return 0;
    const GVtx *a = v + (ix ? ix[0] : 0);
    if (a->t != (int)a->t || a->t < 16) return 0;
    for (unsigned i = 6; i < n; i += 6) {
        const GVtx *b = v + (ix ? ix[i] : i);
        if (a->x != b->x || a->y != b->y || a->s != b->s) continue;
        float delta = a->t - b->t + .25f;
        if (delta >= 16 && delta * 2 <= height && delta == (int)delta) return (int)delta;
    }
    return 0;
}
#endif

enum { GP_TRI, GP_LINE, GP_POINT };

/* shader variant key */
#define K_TME      (1u << 0)
#define K_TFX(n)   ((uint32_t)(n) << 1)     /* 2 bits */
#define K_TCC      (1u << 3)
#define K_FGE      (1u << 4)
#define K_ATST(n)  ((uint32_t)(n) << 5)     /* 3 bits: GS ATST, 1 (ALWAYS) = no test */
#define K_AINV     (1u << 8)                /* invert the alpha test (second AFAIL pass) */
#define K_WMS(n)   ((uint32_t)(n) << 9)     /* 2 bits: 0 hardware, 1 region clamp, 2 region repeat */
#define K_WMT(n)   ((uint32_t)(n) << 11)
#define K_RTA(n)   ((uint32_t)(n) << 13)    /* 2 bits: texture is a render target: 1 32-bit, 2 16-bit (TEXA) */
#define K_AOUT(n)  ((uint32_t)(n) << 15)    /* 2 bits: written alpha: 0 a/128, 1 FIX/128, 2 1.0, 3 a >= 0x80 */
#define K_TEXA0    (1u << 17)               /* 16-bit RT texture: AEM (black -> alpha 0) */
#define K_SCIS     (1u << 18)               /* scissor box smaller than the target: tested in the shader */
#define K_PLIT     (1u << 20)               /* with K_MESH: point lights (VU1 program 0230) */
#define K_TWO      (1u << 21)               /* with K_MESH (CON_GXM): two passes over the same meshes in one draw: see Tex2 */
#define K_MESH     (1u << 19)               /* vertices are a MeshU then MVtx: skinned, lit and projected in the vertex shader */

#define K_SPR      (1u << 22)               /* vertices are GSpr: one a sprite, its corners made in the vertex shader (gpu_has_spr) */
#ifndef __vita__
#define K_UV_BOUNDS (1u << 23)             /* PC: opposite UV corner in the unused sprite Q and fog fields */
#endif
/* A sprite in the place of one vertex (30 Dec: 32 bytes for the GS worker to write and the render thread to copy, not 140): both corners in 1/16
   pixel from the target's origin, both texture coordinates in 1/16 texel, depth, fog, colour */
typedef struct { int16_t p[4], uv[4]; float z, f; uint8_t c[4]; uint32_t pad; } GSpr;
extern int gpu_has_spr;

/* Model meshes drawn from their inputs (VU1 programs 0210 / 0220: hle_mesh.c makes them, gs_gpu.inc batches them) */
typedef struct { int16_t p[3], p3, n[3], n3; uint8_t w[4]; int16_t uv[2]; uint8_t b[4]; uint32_t pad; } MVtx;   /* the size of a GVtx; w: weights / 255, b: matrices; p3: added to x and y, whole units (a place past 16 bits: gm_fill) */
#define MESH_MAXB 16                        /* matrices per mesh */
#define MESH_PAL  16                        /* matrices per batch (about 3 are used; every draw copies the whole array) */
#define LT_N 14                             /* rows of lt */
typedef struct {                            /* a batch's uniforms: in the vertex ring before its vertices */
    float a[4];                             /* x, y offset to target pixels; z to 0..1; how far from the centre a vertex may lie (1000, as the clip pass) */
    float env[4];                           /* UV = normal.xy * env.xy + env.z + uv * env.w */
    float lt[LT_N][4];                      /* ambient, light directions (3 columns), light colours (4); K_PLIT: positions for
                                               directions, then radius^2, falloff scale, least N.L; 0240: vf14, vf17 (its glow layer's UV from the normal); the last is unused (size) */
    float m[MESH_PAL][16];
} MeshU;
/* CON_GXM: a batch's meshes by reference, one ring slot each after the MeshU: the render thread copies e's vertices and
   indices straight into GPU memory (through the ring they were copied twice). GCmd.id2: the vertices in all, 0: no references */
typedef struct { const struct MeshE_ *e; uint32_t base; uint8_t map[MESH_MAXB]; uint32_t pad[(24 - sizeof(void *)) / 4 - 3]; } MeshRef;
#define MESH_UV (sizeof(MeshU) / sizeof(GVtx))   /* its size in ring vertices */
typedef struct MeshE_ {
    uint64_t k1, k2; uint32_t nl, clen;     /* content keys, strip length, command list length */
    uint32_t last, size; struct MeshE_ *fwd;   /* the store (hle_mesh.c gm_evict): vblank of its last use, bytes with its data, where it was moved */
    uint8_t ok, env[2], st; uint16_t nb, prim[2], ma[MESH_MAXB];      /* st: a run of a piece's meshes as one (gs_gpu.inc st_get), v and ix in GPU memory */
    float c[MESH_MAXB][4], e[MESH_MAXB][4]; /* per matrix: centre and half size of its vertices' box */
    uint8_t lnb; uint16_t lma[4]; uint32_t lw[4];   /* the matrix the program ends with (hle_mesh.c) */
    uint32_t nv, ni; int un, ux, vn, vx, tu, tv;   /* UV range (1/16 texel); tu, tv: the largest triangle minimum */
    MVtx *v; uint16_t *ix;
} MeshE;
typedef struct { float bb[4]; const MeshE *e; uint16_t pass, plit; float env[4] __attribute__((aligned(16))); float lt[LT_N][4], m[][16]; } MeshRec;   /* GSW_MESH */
/* plit bit 1: the lights are those of the last record that had them, and the matrices start where lt would be (most records:
   192 bytes less to write and to compare). CON_NOLTSAME=1: every record has its lights */
#define MR_SAMELT 2
/* a set of water heights as a mesh (hle_water.c): 31 x 31 points, 30 x 30 squares; the indices, the same for all, after the last one */
#define WAT_NV 961
#define WAT_NI 5400
#define WAT_SZ ((WAT_NV * 32 + 63) & ~63)
#define MR_NOLIM 8                          /* the program ran without its clip pass (gl_render.c, the mesh shader) */
/* A replayed piece (gif.c rp_try) as one record, GSW_PIECE, instead of one MeshRec per mesh and pass: all its meshes share the lights and
   take their matrices from the few quadwords the EE sent before it, and nothing in the piece changes them. PBat: made once, when the
   piece is recorded. Record: h[2] = first entry | end << 16; PRec, the env pass's packet (10 quadwords, if two), the lights (LT_N, unless
   PR_SAMELT), the matrices (nmat). The worker draws the entries as the old records would have. CON_NOPIECE=1: a record per mesh. */
typedef struct { const void *p; uint32_t a; } PEnt;         /* a mesh: MeshE, prog >> 4 & 3 (1: 0210, 2: 0220, or 0240 if the piece is pl, 3: 0230) | its place in mi << 2; GS packets: the data, quadwords << 2 */
typedef struct PBat { uint32_t n; uint16_t nmat; uint8_t pl, two; uint16_t nm; const PEnt *ent; const uint8_t *mi; const uint16_t *ma; float (*box)[4]; uint64_t ck; } PBat;   /* ck: what its meshes are and where their matrices, hashed */   /* nm: meshes; two: some mesh is drawn in two passes; box: centre, half size per matrix, all its meshes */
typedef struct { const PBat *b; uint32_t f, npk; uint32_t pad[sizeof(void *) == 8 ? 4 : 1]; float env[4]; } PRec;   /* 32 (PC: 48) bytes */
/* a run of a piece's meshes as one mesh: entries i0 .. i1 - 1, its matrices the piece's mi[]; contig: those lie in a row */
typedef struct { uint16_t i0, i1; uint8_t kind, contig, mi[MESH_MAXB]; MeshE sm; } StSeg;
#define PR_SAMELT 1
#define PR_NOLIM 2
#define MR_M(r) ((r)->plit & MR_SAMELT ? (const float (*)[16])(const void *)(r)->lt : (const float (*)[16])(r)->m)

typedef struct {
    int rt, prim;
    int tex, tex_rt;                  /* texture id from the cache, or a render target id */
    int linear, wrap_s, wrap_t;       /* wrap: 1 = repeat, 0 = clamp to edge */
    uint32_t key;
    float texscale[2], texorg[2], texsize[2], region[4];
    float aref, fix, ta0, ta1, fogcol[3];
    uint8_t blend, beq, bsrc, bdst;   /* GPU_B* enums below */
    uint8_t cmask, ztest, zfunc, zwrite;
    int sc[4];                        /* scissor x0 y0 x1 y1, inclusive */
} GDraw;

enum { GB_ZERO, GB_ONE, GB_SA, GB_1MSA, GB_DA, GB_1MDA };   /* blend factors */
enum { GE_ADD, GE_SUB, GE_RSUB };                            /* blend equations */
enum { GZ_NEVER, GZ_ALWAYS, GZ_GEQUAL, GZ_GREATER };

extern volatile uint8_t rs_site;           /* gif.c (CON_SITES): 1 + the render thread's command */
enum { C_DRAW, C_TEX, C_TEXFREE, C_RTNEW, C_RTFREE, C_RTUP, C_RTREAD, C_PRESENT, C_PRESENT_PIX, C_SYNC, C_RTCOPY, C_TEXPATCH, C_TEXCMP, C_MARK };   /* C_MARK: nothing but its done flag */   /* C_TEXPATCH: rects of a texture (px: count; x | y << 16, w | h << 16 each; then their texels, each padded to 4 bytes); C_TEXCMP: check, px as C_TEX */
extern int gpu_has_p8;                /* the backend takes palettized textures (gxm_be.inc) */
/* K_TWO: the second pass, blended onto the first (Cs + Cd * As, alpha test LESS aref, the key TWO_K2); its UV = normal.xy * env.xy + ... as MeshU's */
#define TWO_K1 (K_TME | K_ATST(1) | K_AOUT(3))
#define TWO_K2 (K_TME | K_TFX(3) | K_TCC | K_ATST(2))
typedef struct { int tex, linear, wrap_s, wrap_t; float texorg[2], texscale[2], aref, env[4]; } Tex2;
#ifndef __vita__
typedef struct { int mode, vsync, cap; uint32_t steps, frames; int have_steps, have_frames; } PerfSnapshot;
#endif
typedef struct {
    int op;
    GDraw d;
#ifdef __vita__
    Tex2 t2;
#else
    union { Tex2 t2; PerfSnapshot perf; }; /* Presents never use the second texture. */
#endif
    uint64_t vofs; uint32_t vcnt;     /* C_DRAW: vertices in the ring */
    uint64_t iofs; uint32_t icnt;     /* C_DRAW: triangle indices (relative to vofs) in the index ring; 0: draw vcnt vertices as they are */
    int id, id2, x, y, w, h;          /* C_DRAW with K_MESH: id matrices; C_TEX: id w h px (id2 1: 8-bit, px is 256 palette words, then w * h indices; only if gpu_has_p8); C_RTNEW: id w h (id2: copy from, -1 none); C_RTUP/C_RTREAD: rect; C_RTREAD id2 1: skip the GPU sync */
    int dx, dy;                       /* C_RTCOPY: rect x y w h of RT id copied to (dx, dy) of RT id2 */
    uint32_t *px;                     /* RGBA8 pixels (C_TEX / C_RTUP / C_PRESENT_PIX: freed by the render thread) */
    volatile int *done;               /* set to 1 when the command has run (C_RTREAD, C_PRESENT with px, C_SYNC) */
} GCmd;

#ifdef __vita__
#define GQ_VERTS (1u << 18)                /* 8 MB vertex ring */
#else
#define GQ_VERTS (1u << 20)
#endif
extern GVtx gq_vring[GQ_VERTS];
#define GQ_IDX (GQ_VERTS * 2)
extern uint16_t gq_iring[GQ_IDX];

void gq_start(void);                         /* starts the render thread (it creates the window / context) */
uint64_t gq_vpos(void);                      /* absolute ring position where the current batch starts */
GVtx *gq_valloc(uint32_t have, uint32_t n);  /* room for n more vertices after the batch's first `have`; NULL: flush first */
void gq_vcommit(uint32_t n);                 /* the batch (n vertices) was queued */
uint64_t gq_ipos(void);                      /* the same for the index ring */
uint16_t *gq_ialloc(uint32_t have, uint32_t n);
int gq_reserve(uint32_t vhave, uint32_t ihave, uint32_t n, GVtx **v, uint16_t **i);   /* room for a run of triangles at once, or 0 */
void gq_icommit(uint32_t n);
void gq_push(const GCmd *c);
void gq_pxfree(void *p);
void *gq_pxalloc(size_t n);                 /* pixels for a command: waits for the queue to drain when memory is short */
void gq_drain(void);                         /* wait until the render thread has run every queued command */
void gq_wait(volatile int *done);            /* wait for a command's done flag */
int gq_presents_in_flight(void);
void gq_pace(void);                          /* before a present: waits until the last one was drawn (no frames pile up) */
extern unsigned long long gq_work;
#define GQ_RTGEN 256
extern unsigned long long gq_rtgen[GQ_RTGEN];

/* platform glue for the render thread */
int plat_gl_init(int visible);
void plat_gl_swap(void);
void plat_gl_pump(void);
void plat_gl_size(int *w, int *h);
void *plat_gl_proc(const char *name);
#endif

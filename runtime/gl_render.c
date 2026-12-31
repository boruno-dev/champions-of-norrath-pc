#include <stddef.h>
/* Render thread: executes the GS command queue with OpenGL (desktop GL 2.1 + FBOs on the PC, vitaGL on the
 * Vita). Everything here uses only what vitaGL implements: GLSL shaders, FBOs with one colour attachment,
 * glBlendFuncSeparate / glBlendEquationSeparate, client-side vertex arrays. */
#include <stdio.h>
#include <stdlib.h>
#ifdef __vita__
#include <malloc.h>
#endif
#include <string.h>
#include <math.h>
#ifdef __ARM_NEON
#include <arm_neon.h>
#endif
#include <pthread.h>
#include "gpu.h"
#include "waits.h"
#include "font_hi.h"

#ifdef CON_GXM
#include <psp2/gxm.h>
#include <psp2/display.h>
#include <psp2/common_dialog.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/io/stat.h>
#include <vitashark.h>
#define GLFN(ret, name, args)
#elif defined __vita__
#include <vitaGL.h>
#define GLFN(ret, name, args)
#else
#ifdef _WIN32
#include <windows.h>
#include <GL/gl.h>
#else
#include <SDL_opengl.h>
#ifndef APIENTRY
#define APIENTRY
#endif
#endif
typedef char GLchar;
#define GL_FRAGMENT_SHADER 0x8B30
#define GL_VERTEX_SHADER 0x8B31
#define GL_COMPILE_STATUS 0x8B81
#define GL_LINK_STATUS 0x8B82
#define GL_FRAMEBUFFER 0x8D40
#define GL_RENDERBUFFER 0x8D41
#define GL_COLOR_ATTACHMENT0 0x8CE0
#define GL_DEPTH_ATTACHMENT 0x8D00
#define GL_DEPTH_COMPONENT24 0x81A6
#define GL_FRAMEBUFFER_COMPLETE 0x8CD5
#define GL_FUNC_ADD 0x8006
#define GL_FUNC_SUBTRACT 0x800A
#define GL_FUNC_REVERSE_SUBTRACT 0x800B
#define GL_CLAMP_TO_EDGE 0x812F
#define GL_TEXTURE0 0x84C0
#define GL_ARRAY_BUFFER 0x8892
#define GLFUNCS \
    X(GLuint, glCreateShader, (GLenum)) X(void, glShaderSource, (GLuint, GLsizei, const GLchar *const *, const GLint *)) \
    X(void, glCompileShader, (GLuint)) X(void, glGetShaderiv, (GLuint, GLenum, GLint *)) \
    X(void, glGetShaderInfoLog, (GLuint, GLsizei, GLsizei *, GLchar *)) X(GLuint, glCreateProgram, (void)) \
    X(void, glAttachShader, (GLuint, GLuint)) X(void, glBindAttribLocation, (GLuint, GLuint, const GLchar *)) \
    X(void, glLinkProgram, (GLuint)) X(void, glGetProgramiv, (GLuint, GLenum, GLint *)) \
    X(void, glGetProgramInfoLog, (GLuint, GLsizei, GLsizei *, GLchar *)) X(void, glUseProgram, (GLuint)) \
    X(GLint, glGetUniformLocation, (GLuint, const GLchar *)) X(void, glUniform1i, (GLint, GLint)) \
    X(void, glUniform1f, (GLint, GLfloat)) X(void, glUniform2f, (GLint, GLfloat, GLfloat)) \
    X(void, glUniform3f, (GLint, GLfloat, GLfloat, GLfloat)) X(void, glUniform4f, (GLint, GLfloat, GLfloat, GLfloat, GLfloat)) \
    X(void, glVertexAttribPointer, (GLuint, GLint, GLenum, GLboolean, GLsizei, const void *)) \
    X(void, glEnableVertexAttribArray, (GLuint)) X(void, glGenFramebuffers, (GLsizei, GLuint *)) \
    X(void, glBindFramebuffer, (GLenum, GLuint)) X(void, glFramebufferTexture2D, (GLenum, GLenum, GLenum, GLuint, GLint)) \
    X(void, glFramebufferRenderbuffer, (GLenum, GLenum, GLenum, GLuint)) X(void, glGenRenderbuffers, (GLsizei, GLuint *)) \
    X(void, glBindRenderbuffer, (GLenum, GLuint)) X(void, glRenderbufferStorage, (GLenum, GLenum, GLsizei, GLsizei)) \
    X(GLenum, glCheckFramebufferStatus, (GLenum)) X(void, glDeleteFramebuffers, (GLsizei, const GLuint *)) \
    X(void, glDeleteRenderbuffers, (GLsizei, const GLuint *)) X(void, glBlendFuncSeparate, (GLenum, GLenum, GLenum, GLenum)) \
    X(void, glBlendEquationSeparate, (GLenum, GLenum)) X(void, glActiveTexture, (GLenum)) X(void, glBindBuffer, (GLenum, GLuint))
#define X(ret, name, args) static ret (APIENTRY *p_##name) args;
GLFUNCS
#undef X
#endif
#ifndef __vita__
#define glCreateShader p_glCreateShader
#define glShaderSource p_glShaderSource
#define glCompileShader p_glCompileShader
#define glGetShaderiv p_glGetShaderiv
#define glGetShaderInfoLog p_glGetShaderInfoLog
#define glCreateProgram p_glCreateProgram
#define glAttachShader p_glAttachShader
#define glBindAttribLocation p_glBindAttribLocation
#define glLinkProgram p_glLinkProgram
#define glGetProgramiv p_glGetProgramiv
#define glGetProgramInfoLog p_glGetProgramInfoLog
#define glUseProgram p_glUseProgram
#define glGetUniformLocation p_glGetUniformLocation
#define glUniform1i p_glUniform1i
#define glUniform1f p_glUniform1f
#define glUniform2f p_glUniform2f
#define glUniform3f p_glUniform3f
#define glUniform4f p_glUniform4f
#define glVertexAttribPointer p_glVertexAttribPointer
#define glEnableVertexAttribArray p_glEnableVertexAttribArray
#define glGenFramebuffers p_glGenFramebuffers
#define glBindFramebuffer p_glBindFramebuffer
#define glFramebufferTexture2D p_glFramebufferTexture2D
#define glFramebufferRenderbuffer p_glFramebufferRenderbuffer
#define glGenRenderbuffers p_glGenRenderbuffers
#define glBindRenderbuffer p_glBindRenderbuffer
#define glRenderbufferStorage p_glRenderbufferStorage
#define glCheckFramebufferStatus p_glCheckFramebufferStatus
#define glDeleteFramebuffers p_glDeleteFramebuffers
#define glDeleteRenderbuffers p_glDeleteRenderbuffers
#define glBlendFuncSeparate p_glBlendFuncSeparate
#define glBlendEquationSeparate p_glBlendEquationSeparate
#define glActiveTexture p_glActiveTexture
#define glBindBuffer p_glBindBuffer
#define glClearDepthf(d) glClearDepth(d)
#endif

/* ================================================================ queue */
GVtx gq_vring[GQ_VERTS];
#define GQ_CMDS 16384
static GCmd cq[GQ_CMDS];
static uint64_t cq_w, cq_r;                          /* command counters */
static uint64_t vq_w, vq_r;                          /* vertex positions: next free / first still in use */
static volatile int presents;
/* The counters as the other side sees them (their low halves: a 64-bit load is two on the Vita). The lock and the condition
   variables are only for sleeping: whoever goes to sleep says so first, then looks once more; the other side publishes its
   progress, then looks whether anyone sleeps (all sequentially consistent, so one of the two notices). */
static uint32_t cqw_p, cqr_p; static int r_sleep, w_wait;
static pthread_mutex_t qm = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t q_put = PTHREAD_COND_INITIALIZER, q_got = PTHREAD_COND_INITIALIZER;

#define Q_WAIT(cond) do { pthread_mutex_lock(&qm); __atomic_add_fetch(&w_wait, 1, __ATOMIC_SEQ_CST); __atomic_thread_fence(__ATOMIC_SEQ_CST); \
        while (cond) pthread_cond_wait(&q_got, &qm); __atomic_sub_fetch(&w_wait, 1, __ATOMIC_SEQ_CST); pthread_mutex_unlock(&qm); } while (0)
uint64_t gq_vpos(void) { return vq_w; }
int gq_presents_in_flight(void) { return presents; }
unsigned gq_dropped; static int p_wait; static pthread_cond_t q_pres = PTHREAD_COND_INITIALIZER; static uint64_t pace_ns; static unsigned pace_n;

uint64_t k_now_ns(void);
static uint64_t fb_n, fb_ns;                     /* CON_TIMING: draws that sample their own target (copies) */
extern int prof_on;                           /* CON_TIMING=1 (kernel.c) */
static uint64_t ee_wait_ns;   /* CON_TIMING: time the EE side blocks on the render thread */
#include "gs.h"
GVtx *gq_valloc(uint32_t have, uint32_t n) { WS(40);
    uint64_t pos = vq_w + have;
    if (vq_w % GQ_VERTS + have + n > GQ_VERTS) {       /* would cross the end of the ring (or start past it: the batch ends exactly there) */
        if (have) return NULL;                          /* the caller flushes the batch and asks again */
        vq_w = pos = pos + (GQ_VERTS - pos % GQ_VERTS);
    }
    if (pos + n - vq_r > GQ_VERTS) {
        WS(48); uint64_t t0 = k_now_ns(); Q_WAIT(pos + n - vq_r > GQ_VERTS); ee_wait_ns += k_now_ns() - t0;
    }
    return &gq_vring[pos % GQ_VERTS];
}
void gq_vcommit(uint32_t n) { vq_w += n; }

uint16_t gq_iring[GQ_IDX];
static uint64_t iq_w, iq_r;                          /* index positions: next free / first still in use */
uint64_t gq_ipos(void) { return iq_w; }
uint16_t *gq_ialloc(uint32_t have, uint32_t n) { WS(41);     /* as gq_valloc */
    uint64_t pos = iq_w + have;
    if (iq_w % GQ_IDX + have + n > GQ_IDX) {
        if (have) return NULL;
        iq_w = pos = pos + (GQ_IDX - pos % GQ_IDX);
    }
    if (pos + n - iq_r > GQ_IDX) {
        WS(48); uint64_t t0 = k_now_ns(); Q_WAIT(pos + n - iq_r > GQ_IDX); ee_wait_ns += k_now_ns() - t0;
    }
    return &gq_iring[pos % GQ_IDX];
}
void gq_icommit(uint32_t n) { iq_w += n; }
/* room for n more vertices and n more indices after the batch's first vhave / ihave, if gq_valloc / gq_ialloc would give
   it for every triangle with no flush and no wait (no ring end crossed, the render thread far enough ahead) */
int gq_reserve(uint32_t vhave, uint32_t ihave, uint32_t n, GVtx **v, uint16_t **i) {
    uint64_t vp = vq_w + vhave, ip = iq_w + ihave;
    if (vq_w % GQ_VERTS + vhave + n > GQ_VERTS || vp + n - vq_r > GQ_VERTS || iq_w % GQ_IDX + ihave + n > GQ_IDX || ip + n - iq_r > GQ_IDX) return 0;
    *v = &gq_vring[vp % GQ_VERTS]; *i = &gq_iring[ip % GQ_IDX];
    return 1;
}

unsigned long long gq_work;
unsigned long long gq_rtgen[GQ_RTGEN];          /* per render target: commands that change it, pushed so far (pushing thread only) */                     /* commands other than presents pushed so far (pushing thread only) */
#ifndef __vita__
static PerfSnapshot perf_snapshot(void);
#endif
void gq_push(const GCmd *c) { WS(39);
    if ((uint32_t)cq_w - __atomic_load_n(&cqr_p, __ATOMIC_ACQUIRE) >= GQ_CMDS) {   /* the clock only when it waits (a read costs ~0.5 µs on the Vita) */
        WS(48); uint64_t t0 = k_now_ns(); Q_WAIT(cq_w - cq_r >= GQ_CMDS); ee_wait_ns += k_now_ns() - t0;
    }
    cq[cq_w % GQ_CMDS] = *c;
#ifndef __vita__
    if (c->op == C_PRESENT || c->op == C_PRESENT_PIX)
        cq[cq_w % GQ_CMDS].perf = perf_snapshot();
#endif
    if (c->op == C_PRESENT || c->op == C_PRESENT_PIX) __atomic_add_fetch(&presents, 1, __ATOMIC_SEQ_CST); else gq_work++;
    { int t = c->op == C_DRAW ? c->d.rt : c->op == C_RTCOPY ? c->id2 : (c->op == C_RTUP || c->op == C_RTNEW || c->op == C_RTFREE) ? c->id : -1;
      if (t >= 0 && t < GQ_RTGEN) gq_rtgen[t]++; }
    cq_w++;
    __atomic_store_n(&cqw_p, (uint32_t)cq_w, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&r_sleep, __ATOMIC_SEQ_CST)) { pthread_mutex_lock(&qm); pthread_cond_signal(&q_put); pthread_mutex_unlock(&qm); }
}
/* Pixels for the render thread. Its queue is bounded by commands, not bytes: queued texture and target pixels can
   fill the heap (an area change crashed in tc_decode). Out of memory, wait until the queue is empty (it frees them). */
static size_t px_peak_wait;
int gpu_has_p8, gpu_has_spr;
/* One block set aside at the start for the large ones (30 Dec): the heap is in small pieces after a while, and 1.8 MB in one piece was
   not to be had with 19 MB free (khathuun_katnn after 20 minutes: the game ended). Used first, so the large ones break up the heap less. */
enum { PX_RES = 3 << 20, PX_BIG = 256 << 10 };
static uint8_t *px_res; static int px_res_used; static unsigned px_res_n, px_res_busy;
static void px_res_make(void) { if (!getenv("CON_NOPXRES")) px_res = malloc(PX_RES); }
static void *px_take(size_t n) {
#ifdef __vita__
    static pthread_once_t once = PTHREAD_ONCE_INIT; pthread_once(&once, px_res_make);
    if (px_res && n <= PX_RES && !__atomic_exchange_n(&px_res_used, 1, __ATOMIC_ACQUIRE)) { __atomic_add_fetch(&px_res_n, 1, __ATOMIC_RELAXED); return px_res; }
    if (px_res) __atomic_add_fetch(&px_res_busy, 1, __ATOMIC_RELAXED);
#endif
    (void)n; return NULL;
}
void gq_pxfree(void *p) { if (p && p == px_res) __atomic_store_n(&px_res_used, 0, __ATOMIC_RELEASE); else free(p); }
void *gq_pxalloc(size_t n) {
    void *p = n >= PX_BIG ? px_take(n) : NULL;
    if (!p) p = malloc(n);
    if (p) return p;
    Q_WAIT(cq_r != cq_w);
    px_peak_wait++;
    if (!(p = malloc(n)) && !(p = px_take(n))) {
#ifdef __vita__
        struct mallinfo mi = mallinfo();
        fprintf(stderr, "[gpu] out of memory: %lu bytes for pixels; heap %lu KB in use, %lu KB free\n", (unsigned long)n, (unsigned long)mi.uordblks >> 10, (unsigned long)mi.fordblks >> 10);
#else
        fprintf(stderr, "[gpu] out of memory: %lu bytes for pixels\n", (unsigned long)n);
#endif
        exit(4);
    }
    return p;
}
void gq_drain(void) {
    Q_WAIT(cq_r != cq_w);
}
void gq_pace(void) {
    if (!__atomic_load_n(&presents, __ATOMIC_SEQ_CST)) return;
    WS(49); uint64_t t0 = k_now_ns(); pthread_mutex_lock(&qm); __atomic_store_n(&p_wait, 1, __ATOMIC_SEQ_CST);   /* its own condition: q_got is signalled after every command */
    while (__atomic_load_n(&presents, __ATOMIC_SEQ_CST)) pthread_cond_wait(&q_pres, &qm);
    __atomic_store_n(&p_wait, 0, __ATOMIC_SEQ_CST); pthread_mutex_unlock(&qm);
    pace_ns += k_now_ns() - t0; pace_n++;
}
void gq_wait(volatile int *done) { WS(48);
    uint64_t t0 = k_now_ns(); Q_WAIT(!*done); ee_wait_ns += k_now_ns() - t0;
}

#ifndef CON_GXM
volatile int tex_fail[64]; volatile unsigned tex_fail_n; volatile uint32_t gmem_big_b = ~0u, gmem_free_b;                 /* the Vita's only (gxm_be.inc): 0 here, the texture cache keeps to its cap */
/* ================================================================ GL objects */
#define MAX_TEX 8192
#define MAX_RT 64
static GLuint tex_hi[FH_N], tex_name[MAX_TEX]; static int is_hi(GLuint t) { for (int i = 0; i < FH_N; i++) if (t && t == tex_hi[i]) return 1; return 0; } static int tex_w[MAX_TEX], tex_h[MAX_TEX];
static struct { GLuint tex, fbo, depth; int w, h, sx, sy; } rts[MAX_RT];      /* w x h as the game sees it, sx, sy times as many pixels (the PC version's resolution) */
#ifndef __vita__
#include "pc.h"
#include <unistd.h>
static int out_w = 640, out_h = 224;
/* 1280 x 448 is what the game draws the world into, 640 x 224 what it shows: both get at least the pixels of the picture on the screen; smaller targets (shadows, glows) stay */
static int tex_max = 4096;                         /* (GL_MAX_TEXTURE_SIZE; targets stay under 80 million pixels, or two or three of them fill a graphics card) */
static void rt_scale(int w, int *sx, int *sy) {
    int bw = w >= 1024 ? 1280 : w >= 512 ? 640 : 0, bh = bw / 640 * 224; if (!bw) { *sx = *sy = 1; return; }
    int x = (out_w + bw - 1) / bw, y = (out_h + bh - 1) / bh; if (x < 1) x = 1; if (y < 1) y = 1;
    while (x > 1 && bw * x > tex_max) x--; while (y > 1 && (bh * y > tex_max / 2 || (double)bw * x * bh * y > 80e6)) y--;
    while (x > 1 && (double)bw * x * bh * y > 80e6) x--; *sx = x; *sy = y; }
#else
static void rt_scale(int w, int *sx, int *sy) { (void)w; *sx = *sy = 1; }
#endif
static GLuint scratch_tex, copy_tex; static int copy_w, copy_h;
static int win_w, win_h;

/* texture parameters belong to the texture object: skip them when the same texture is
   bound with the same settings again (draws repeat their state many times a frame) */
static GLuint tp_tex = 0xffffffffu; static int tp_lin, tp_ws, tp_wt;
static void tex_params(GLuint t, int linear, int ws, int wt) {
    if (t == tp_tex && linear == tp_lin && ws == tp_ws && wt == tp_wt) return;
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, is_hi(t) ? GL_LINEAR_MIPMAP_LINEAR : linear ? GL_LINEAR : GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, linear || is_hi(t) ? GL_LINEAR : GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, ws ? GL_REPEAT : GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, wt ? GL_REPEAT : GL_CLAMP_TO_EDGE);
    tp_tex = t; tp_lin = linear; tp_ws = ws; tp_wt = wt;
}

#endif
/* ================================================================ shaders */
#ifdef __vita__
/* vitaGL's GLSL path needs SceShaccCgExt (missing), so the Vita build feeds Cg: a prelude maps the
   GLSL names the shared fragment body uses */
#define CG_PRE "#define vec2 float2\n#define vec3 float3\n#define vec4 float4\n#define texture2D tex2D\n" \
    "float mod(float x, float y) { return x - y * floor(x / y); }\n"
#define FS_MAIN "void main(float4 v_col : TEXCOORD2, float3 v_stq : TEXCOORD0, float v_fog : TEXCOORD1, float2 v_xy : TEXCOORD3, out float4 gl_FragColor : COLOR) {\n"
/* EXACT (CON_EXACTSH=1, for fs_body): everything as sent, interpolated straight across the screen, the pixel shader divides. Else, for fs_fast,
   what a pixel shader need not do: the texture coordinate is final (u_tm: scale, offset) and the GPU's own perspective does the division
   (w = 1 / Q; u_wq 0, 1: no Q, w = 1), so the texture is fetched before the shader starts; the colour comes scaled (u_ck: rgb, alpha,
   alpha's offset and limit), the fog as a factor */
/* CLIP: the scissor as four clip planes (the GPU cuts the triangles there, exactly: a pixel is in when its centre is), rather than a test
   and a discard in every pixel, which also keep the GPU from skipping hidden pixels. u_clip: x0, y0, x1, y1 */
#define CLIP_OUT "\n#ifdef VXY\n  , out float2 v_xy : TEXCOORD3\n#endif\n#ifdef CLIP\n  , out float c0 : CLP0, out float c1 : CLP1, out float c2 : CLP2, out float c3 : CLP3\n#endif\n  "
#define CLIP_SET(xy, w) "#ifdef VXY\n  v_xy = " xy ";\n#endif\n#ifdef CLIP\n  c0 = (" xy ".x - u_clip.x) * " w "; c1 = (u_clip.z - " xy ".x) * " w "; c2 = (" xy ".y - u_clip.y) * " w "; c3 = (u_clip.w - " xy ".y) * " w ";\n#endif\n"
static const char *vs_src =
    "uniform float2 u_vp, u_wq; uniform float4 u_tm, u_ck, u_clip;\n"
    "void main(float3 a_pos, float4 a_col, float3 a_stq, float a_fog, out float4 gl_Position : POSITION,\n"
    "#ifdef EXACT\n  out float3 v_stq : TEXCOORD0,\n#else\n  out float2 v_stq : TEXCOORD0,\n#endif\n"
    "  out float4 v_col : TEXCOORD2, out float v_fog : TEXCOORD1" CLIP_OUT ") {\n"
    "  float4 p = float4(a_pos.x * u_vp.x - 1.0, a_pos.y * u_vp.y - 1.0, 1.0 - a_pos.z, 1.0);\n"   /* GXM clips z to [0, w]; 1 - z: see zf */
    "#ifdef EXACT\n  gl_Position = p; v_col = a_col; v_stq = a_stq; v_fog = a_fog;\n"
    "#else\n  float q = a_stq.z * u_wq.x + u_wq.y; q = 1.0 / (abs(q) < 1e-20 ? 1.0 : q);\n"   /* (some draws send Q = 0: their texture does not matter, their pixels do) */
    "  gl_Position = p * abs(q); v_stq = a_stq.xy * q * u_tm.xy + u_tm.zw; v_fog = a_fog / 256.0;\n"
    "  v_col = float4(a_col.xyz * u_ck.x, min(a_col.w * u_ck.y + u_ck.z, u_ck.w));\n#endif\n"
    CLIP_SET("a_pos.xy", "gl_Position.w")
    "}\n";
/* K_SPR: a GSpr an instance; a_cor: which corner. The rest as vs_src, with q 1 */
static const char *vs_spr_src =
    "uniform float2 u_vp; uniform float4 u_tm, u_ck, u_clip;\n"
    "void main(float4 a_xy, float4 a_uv, float4 a_col, float2 a_zf, float2 a_cor, out float4 gl_Position : POSITION,\n"
    "#ifdef EXACT\n  out float3 v_stq : TEXCOORD0,\n#else\n  out float2 v_stq : TEXCOORD0,\n#endif\n"
    "  out float4 v_col : TEXCOORD2, out float v_fog : TEXCOORD1" CLIP_OUT ") {\n"
    "  float2 xy = (a_xy.xy + (a_xy.zw - a_xy.xy) * a_cor) * 0.0625 + 0.5, uv = (a_uv.xy + (a_uv.zw - a_uv.xy) * a_cor) * 0.0625;\n"
    "  gl_Position = float4(xy.x * u_vp.x - 1.0, xy.y * u_vp.y - 1.0, 1.0 - a_zf.x, 1.0);\n"
    "#ifdef EXACT\n  v_col = a_col; v_stq = float3(uv, 1.0); v_fog = a_zf.y;\n"
    "#else\n  v_stq = uv * u_tm.xy + u_tm.zw; v_fog = a_zf.y / 256.0;\n"
    "  v_col = float4(a_col.xyz * u_ck.x, min(a_col.w * u_ck.y + u_ck.z, u_ck.w));\n#endif\n"
    CLIP_SET("xy", "1.0")
    "}\n";
/* K_MESH: VU1 programs 0210 / 0220 (hle_mesh.c has the maths), to the GS's 1/16 pixel and whole depth steps */
static const char *vs_mesh_src =
    "uniform float4 u_vp, u_a, u_env, u_tm, u_ck, u_clip, u_tw[4]; uniform float4 u_lt[13]; uniform float4 u_m[64];\n"
    "void main(float4 a_pos, float4 a_col, float4 a_nrm, float2 a_uv, float4 a_bi, out float4 gl_Position : POSITION,\n"
    "#ifdef TWO\n  out float2 v_stq : TEXCOORD0, out float2 v_uv2 : TEXCOORD4,\n#elif defined(EXACT)\n  out float3 v_stq : TEXCOORD0,\n#else\n  out float2 v_stq : TEXCOORD0,\n#endif\n"
    "  out float4 v_col : TEXCOORD2, out float v_fog : TEXCOORD1\n#ifdef BADCLP\n  , out float cb : BADCLP\n#endif\n" CLIP_OUT ") {\n"
    "  int4 b = int4(a_bi * 4.0 + 0.5);\n"
    "  float4 m0 = u_m[b.x] * a_col.x + u_m[b.y] * a_col.y + u_m[b.z] * a_col.z + u_m[b.w] * a_col.w;\n"
    "  float4 m1 = u_m[b.x + 1] * a_col.x + u_m[b.y + 1] * a_col.y + u_m[b.z + 1] * a_col.z + u_m[b.w + 1] * a_col.w;\n"
    "  float4 m2 = u_m[b.x + 2] * a_col.x + u_m[b.y + 2] * a_col.y + u_m[b.z + 2] * a_col.z + u_m[b.w + 2] * a_col.w;\n"
    "  float4 m3 = u_m[b.x + 3] * a_col.x + u_m[b.y + 3] * a_col.y + u_m[b.z + 3] * a_col.z + u_m[b.w + 3] * a_col.w;\n"
    "  float3 p = float3(a_pos.xy * 0.0625 + a_pos.ww, a_pos.z * 0.0625), n = a_nrm.xyz / 32768.0;\n"
    "  float4 P = m0 * p.x + m1 * p.y + m2 * p.z + m3;\n"
    "  float3 N = m0.xyz * n.x + m1.xyz * n.y + m2.xyz * n.z;\n"
    "#ifdef PLIT\n"                          /* 0230: lights in the model's space; the normal is a signed byte, hence 255 / 32768 */
    "  float4 dx = u_lt[1] - p.x, dy = u_lt[2] - p.y, dz = u_lt[3] - p.z, d2 = dx * dx + dy * dy + dz * dz;\n"
    "  float4 L = (dx * n.x + dy * n.y + dz * n.z) * 255.0 / sqrt(max(d2, 1e-6));\n"
    "  float4 D = min(max((d2 - u_lt[8]) * u_lt[9], 0.0) * min(max(L, u_lt[10]), 1.0), 1.0);\n"
    "#else\n"
    "  float4 D = max(u_lt[1] * N.x + u_lt[2] * N.y + u_lt[3] * N.z, 0.0);\n"
    "#endif\n"
    "  float4 C = u_lt[0] + u_lt[4] * D.x + u_lt[5] * D.y + u_lt[6] * D.z + u_lt[7] * D.w;\n"
    "  float3 X = P.xyz / P.w; X.z *= 1.4210854715202004e-14;\n"        /* 2^-46: GS z */
    "#ifdef PLIT\n"                          /* 0240: the glow layer's UV, by the normal and the place on the screen */
    "  float2 E = (u_lt[11].xy * a_nrm.x + u_lt[11].zw * a_nrm.y + u_lt[12].xy * a_nrm.z) / 16.0 + u_lt[12].zw + X.xy * 0.07;\n"
    "#else\n  float2 E = N.xy;\n#endif\n"
    /* The program's clip pass marks every triangle with a vertex beyond the far plane, behind the eye (z < 0 there too) or 1000 pixels
       from the centre as not drawn. Here such a vertex lies far outside a clip plane of its own (BADCLP), which leaves nothing of its triangles (1e-7
       of their size), so that no mesh has to go back to the CPU for it (23 Dec). Not by the near plane: the depth is clamped there, not cut,
       at least in Vita3K. That has no clip planes either: there the vertex is nowhere (u_vp.z, not a number), and the GPU of a PC drops the
       triangle. gxm_be.inc mc_test tries at the start whether it works */
    "  bool bad = !(P.w > 0.0 && X.z >= -0.03 && abs(X.x) <= u_a.w && abs(X.y) <= u_a.w);\n"
    "  float2 xy = bad ? u_a.xy : floor(X.xy * 16.0 + 0.5) / 16.0 + u_a.xy;\n"
    "  float z = min(floor(X.z) * u_a.z, 1.0);\n"
    "  gl_Position = float4(xy.x * u_vp.x - 1.0, xy.y * u_vp.y - 1.0, 1.0 - z, 1.0);\n"
    "#ifdef BADCLP\n  cb = bad ? -10000.0 : 0.001;\n#else\n  if (bad) gl_Position = u_vp.zzzz;\n#endif\n"
    "#ifdef EXACT\n  v_col = floor(clamp(C, 0.0, 255.0) + 0.5) / 255.0; v_fog = 0.0;\n"
    "#else\n  C = clamp(C, 0.0, 255.0) / 255.0; v_fog = 0.0; v_col = float4(C.xyz * u_ck.x, min(C.w * u_ck.y + u_ck.z, u_ck.w));\n#endif\n"
    CLIP_SET("xy", "1.0")
    "#ifdef TWO\n  v_stq = E * u_tw[0].xy + a_uv * u_tw[0].zw + u_tw[1].xy; v_uv2 = E * u_tw[2].xy + a_uv * u_tw[2].zw + u_tw[3].xy;\n"
    "#elif defined(EXACT)\n  v_stq = float3(E * u_env.xy + u_env.z + a_uv * u_env.w, 1.0);\n#else\n  v_stq = (E * u_env.xy + u_env.z + a_uv * u_env.w) * u_tm.xy + u_tm.zw;\n#endif\n"
    "}\n";
#else
#define SPR_VARYING "\n#ifdef SPR_BOUNDS\nuniform vec2 u_field;\nvarying vec4 v_bounds;\n#endif\n"
/* Only the stacked field layout uses the quarter-texel origin and the
   second field from H to 2H. Leave glyphs and other atlas rectangles
   at their interpolated UVs. For fields, compare Y against the integer
   scissor before the GS half-pixel translation, so clipped rows meet. */
#define SPR_COORDS \
    "#ifdef SPR_BOUNDS\n" \
    "  vec2 uv = a_stq.xy, opposite = vec2(a_stq.z, a_fog);\n" \
    "  vec2 lo = min(uv, opposite), hi = max(uv, opposite);\n" \
    "  if (uv.y < opposite.y) gl_Position.y -= u_field.y * u_vp.y;\n" \
    "  v_bounds = vec4(lo, hi);\n" \
    "  if (u_field.x > 0.0 || (lo.x == 0.25 && fract(hi.x) == 0.25 && (lo.y == 0.25 || (lo.y > 0.0 && hi.y == 2.0 * lo.y)))) {\n" \
    "    vec2 first = floor(lo) + 0.5;\n" \
    "    v_bounds = vec4(first, max(first, floor(hi) - 0.5));\n" \
    "    v_xy.y -= 0.5;\n" \
    "  }\n" \
    "  v_stq = vec3(uv, 1.0);\n" \
    "#endif\n"
#define FS_MAIN SPR_VARYING "varying vec4 v_col; varying vec3 v_stq; varying float v_fog; varying vec2 v_xy;\nvoid main() {\n"
static const char *vs_src =
    "attribute vec3 a_pos; attribute vec4 a_col; attribute vec3 a_stq; attribute float a_fog;\n"
    "uniform vec2 u_vp;\n"
    SPR_VARYING "varying vec4 v_col; varying vec3 v_stq; varying float v_fog; varying vec2 v_xy;\n"
    "void main() {\n"
    "  gl_Position = vec4(a_pos.x * u_vp.x - 1.0, a_pos.y * u_vp.y - 1.0, a_pos.z * 2.0 - 1.0, 1.0);\n"
    "  v_col = a_col; v_stq = a_stq; v_fog = a_fog; v_xy = a_pos.xy;\n" SPR_COORDS
    "}\n";
/* CON_VITAZ=1: the Vita build's depth convention (1 - z, LEQUAL, clear 1), to test it on the PC */
static const char *vs_src_vz =
    "attribute vec3 a_pos; attribute vec4 a_col; attribute vec3 a_stq; attribute float a_fog;\n"
    "uniform vec2 u_vp;\n"
    SPR_VARYING "varying vec4 v_col; varying vec3 v_stq; varying float v_fog; varying vec2 v_xy;\n"
    "void main() {\n"
    "  gl_Position = vec4(a_pos.x * u_vp.x - 1.0, a_pos.y * u_vp.y - 1.0, (1.0 - a_pos.z) * 2.0 - 1.0, 1.0);\n"
    "  v_col = a_col; v_stq = a_stq; v_fog = a_fog; v_xy = a_pos.xy;\n" SPR_COORDS
    "}\n";
#endif

static const char *fs_body =
    "uniform sampler2D u_tex; uniform vec2 u_texscale, u_texorg, u_texinv; uniform vec4 u_region;\n"
    "uniform float u_aref, u_fix, u_ta0, u_ta1; uniform vec3 u_fogcol; uniform vec4 u_sc;\n"
    FS_MAIN
    "#if SCIS\n  if (v_xy.x < u_sc.x || v_xy.y < u_sc.y || v_xy.x >= u_sc.z || v_xy.y >= u_sc.w) discard;\n#endif\n"
    "  vec4 c = floor(v_col * 255.0 + 0.5);\n"
    "#if TME\n"
    "  vec2 uv = v_stq.xy / v_stq.z * u_texscale;\n"
    "#if WMS == 1\n  uv.x = clamp(uv.x, u_region.x, u_region.y + 0.999);\n"
    "#elif WMS == 2\n  uv.x = mod(floor(uv.x), u_region.x + 1.0) + u_region.y + 0.5;\n#endif\n"
    "#if WMT == 1\n  uv.y = clamp(uv.y, u_region.z, u_region.w + 0.999);\n"
    "#elif WMT == 2\n  uv.y = mod(floor(uv.y), u_region.z + 1.0) + u_region.w + 0.5;\n#endif\n"
#ifndef __vita__
    "#if WMS == 3\n  uv.x = min(uv.x, u_region.x);\n#endif\n"
    "#ifdef SPR_BOUNDS\n"
    "  if (u_field.x > 0.0) uv -= vec2(0.25, v_bounds.y > 1.0 ? u_field.x : 0.25);\n"
    "  else uv = clamp(uv, v_bounds.xy, v_bounds.zw);\n"
    "#endif\n"
#endif
    "  vec4 t = texture2D(u_tex, (uv - u_texorg) * u_texinv);\n"
    "#if RTA == 1\n  t.a = t.a * (128.0 / 255.0);\n"
    "#elif RTA == 2\n  t.a = (t.a >= 0.5 ? u_ta1 : u_ta0) / 255.0;\n"
    "#if TEXA0\n  if (t.a < 0.5 && t.r + t.g + t.b < 3.0 / 255.0) t.a = 0.0;\n#endif\n"
    "#endif\n"
    "  t = floor(t * 255.0 + 0.5);\n"
    "#if TFX == 0\n  c.rgb = floor(t.rgb * c.rgb / 128.0);\n#if TCC\n  c.a = floor(t.a * c.a / 128.0);\n#endif\n"
    "#elif TFX == 1\n  c.rgb = t.rgb;\n#if TCC\n  c.a = t.a;\n#endif\n"
    "#elif TFX == 2\n  c.rgb = floor(t.rgb * c.rgb / 128.0) + c.a;\n#if TCC\n  c.a = t.a + c.a;\n#endif\n"
    "#else\n  c.rgb = floor(t.rgb * c.rgb / 128.0) + c.a;\n#if TCC\n  c.a = t.a;\n#endif\n#endif\n"
    "  c = min(c, 255.0);\n"
    "#endif\n"
    "#if FGE\n  c.rgb = floor((v_fog * c.rgb + (255.0 - v_fog) * u_fogcol) / 256.0);\n#endif\n"
    "#if ATST != 1\n"
    "  bool ok =\n"
    "#if ATST == 0\n    false;\n#elif ATST == 2\n    c.a < u_aref;\n#elif ATST == 3\n    c.a <= u_aref;\n"
    "#elif ATST == 4\n    c.a == u_aref;\n#elif ATST == 5\n    c.a >= u_aref;\n#elif ATST == 6\n    c.a > u_aref;\n"
    "#else\n    c.a != u_aref;\n#endif\n"
    "#if AINV\n  if (ok) discard;\n#else\n  if (!ok) discard;\n#endif\n"
    "#endif\n"
    "#if AOUT == 0\n  float a = min(c.a / 128.0, 1.0);\n#elif AOUT == 1\n  float a = u_fix;\n"
    "#elif AOUT == 2\n  float a = 1.0;\n#else\n  float a = c.a >= 128.0 ? 1.0 : 0.0;\n#endif\n"
    "  gl_FragColor = vec4(c.rgb / 255.0, a);\n"
    "}\n";

#ifdef CON_GXM
/* The Vita's pixel shaders (23 Dec). fs_body does the GS's whole numbers step by step: ~33 instructions a pixel, ~4 ms of the GPU for one layer
   over the whole picture. Here in half precision, 0..1 instead of 0..255, without the GS's rounding down (a result is off by one step at
   most), and with all that is the same for a whole triangle done before (vs_src): 3-6 instructions. K: 255 / 128, S: the alpha as a
   blend factor, already in it when it is tested (do_draw scales the limit). A limit is 0.2 of a step low, for half precision's sake.
   The alpha test is a plain "if": through a bool the compiler makes nine instructions of it. CON_EXACTSH=1: fs_body, to compare. */
static int sh_exact(void);
static const char *fs_fast =
    "uniform sampler2D u_tex; uniform float2 u_texorg, u_texinv; uniform float4 u_region;\n"
    "uniform half u_aref, u_fix, u_ta0, u_ta1; uniform half3 u_fogcol; uniform float4 u_sc;\n"
    "#if AOUT == 0\n#define S 1.9921875\n#else\n#define S 1.0\n#endif\n"
    "void main(half4 v_col : TEXCOORD2, float2 v_stq : TEXCOORD0, half v_fog : TEXCOORD1,\n#if SCIS\n  float4 at : WPOS,\n#endif\n  out half4 gl_FragColor : COLOR) {\n"
    "#if SCIS\n  if (any(at.xy < u_sc.xy) || any(at.xy >= u_sc.zw)) discard;\n#endif\n"
    "  half4 c = v_col;\n"
    "#if TME\n"
    "#if WMS == 0 && WMT == 0\n  half4 t = tex2D(u_tex, v_stq);\n"
    "#else\n  float2 uv = v_stq;\n"
    "#if WMS == 1\n  uv.x = clamp(uv.x, u_region.x, u_region.y);\n"                       /* (the limits in the units uv has: do_draw) */
    "#elif WMS == 2\n  uv.x = mod(floor(uv.x), u_region.x + 1.0) + u_region.y + 0.5;\n#endif\n"
    "#if WMT == 1\n  uv.y = clamp(uv.y, u_region.z, u_region.w);\n"
    "#elif WMT == 2\n  uv.y = mod(floor(uv.y), u_region.z + 1.0) + u_region.w + 0.5;\n#endif\n"
    "#if WMS == 2 || WMT == 2\n  uv = (uv - u_texorg) * u_texinv;\n#endif\n"
    "  half4 t = tex2D(u_tex, uv);\n#endif\n"
    "#if TCC\n#if RTA == 1\n  t.a = t.a * 0.5019608;\n"
    "#elif RTA == 2\n  t.a = t.a >= 0.5 ? u_ta1 : u_ta0;\n"
    "#if TEXA0\n  if (t.a < 0.5 && t.r + t.g + t.b < 0.0117) t.a = 0.0;\n#endif\n"
    "#endif\n#endif\n"
    "#if TFX == 0\n#if TCC\n  c = t * c;\n#else\n  c.rgb = t.rgb * c.rgb;\n#endif\n"
    "#elif TFX == 1\n  c.rgb = t.rgb;\n#if TCC\n  c.a = t.a * S;\n#endif\n"
    "#elif TFX == 2\n  c.rgb = t.rgb * c.rgb + c.a;\n#if TCC\n  c.a = (t.a + c.a) * S;\n#else\n  c.a = c.a * S;\n#endif\n"
    "#else\n  c.rgb = t.rgb * c.rgb + c.a;\n#if TCC\n  c.a = t.a * S;\n#else\n  c.a = c.a * S;\n#endif\n#endif\n"
    "#endif\n"
    "#if ATST == 0\n#define OK false\n#elif ATST == 1\n#define OK true\n#elif ATST == 2 || ATST == 3\n#define OK (c.a < u_aref)\n#elif ATST == 5 || ATST == 6\n#define OK (c.a >= u_aref)\n"
    "#elif ATST == 4\n#define OK (abs(c.a - u_aref) < 0.0019608)\n#else\n#define OK (abs(c.a - u_aref) >= 0.0019608)\n#endif\n"
    "#if ATST == 0 || ATST == 1\n#if (ATST == 0) != (AINV != 0)\n  discard;\n#endif\n#elif AINV\n  if (OK) discard;\n#elif ATST == 2 || ATST == 3\n  if (c.a >= u_aref) discard;\n"
    "#elif ATST == 5 || ATST == 6\n  if (c.a < u_aref) discard;\n#else\n  if (!OK) discard;\n#endif\n"
    "#if FGE\n  c.rgb = min(c.rgb, 1.0) * v_fog + u_fogcol * (0.99609375 - v_fog);\n#endif\n"
    "#if AOUT == 1\n  c.a = u_fix;\n"
    "#elif AOUT == 2\n  c.a = 1.0;\n#elif AOUT == 3\n#if (TME == 0 || (TFX <= 1 && TCC == 0)) && ATST == 1\n  c.a = max(c.a, 0.0);\n#else\n  c.a = max(c.a * 1020.0 - 508.5, 0.0);\n#endif\n#endif\n"
    "  gl_FragColor = min(c, 1.0);\n"
    "}\n";
static const char *fs_two_fast =
    "uniform sampler2D u_tex, u_tex2; uniform half u_aref2; uniform float4 u_sc;\n"
    "void main(half4 c : TEXCOORD2, float2 v_stq : TEXCOORD0, float2 v_uv2 : TEXCOORD4,\n#if SCIS\n  float4 at : WPOS,\n#endif\n  out half4 gl_FragColor : COLOR) {\n"
    "  half4 t = tex2D(u_tex, v_stq), s = tex2D(u_tex2, v_uv2);\n"
    "#if SCIS\n  if (any(at.xy < u_sc.xy) || any(at.xy >= u_sc.zw)) discard;\n#endif\n"
    "  half4 r = min(half4(t.rgb * c.rgb, max(c.a * 1020.0 - 508.5, 0.0)), 1.0);\n"
    "  if (s.a < u_aref2) {\n"
    "    s.a = min(s.a * 1.9921875, 1.0);\n"
    "    r = half4(min(s.rgb * c.rgb + c.a, 1.0) + r.rgb * s.a, s.a);\n"
    "  }\n"
    "  gl_FragColor = min(r, 1.0);\n"
    "}\n";
static int cl_ok; static int sh_clip(void) { return cl_ok && !sh_exact(); }     /* the scissor by clip planes (cl_test) */
/* what the vertex shader does to the colour for a key: u_ck */
static void sh_ck(uint32_t key, float ck[4]) {
    const float K = 255.0f / 128; int tme = key & K_TME, tfx = key >> 1 & 3, tcc = (key & K_TCC) != 0, ao = key >> 15 & 3; float S = ao == 0 ? K : 1;
    ck[0] = tme && tfx != 1 ? K : 1; ck[1] = 1; ck[2] = 0; ck[3] = 4;
    if (key & K_TWO) return;                                /* (c.a is added to the second pass, tested for the first) */
    if (!tme || (tfx <= 1 && !tcc)) ck[1] = S;               /* the vertex alpha goes straight out */
    else if (tfx == 0) ck[1] = K * S;
    if (ao == 3 && (!tme || (tfx <= 1 && !tcc)) && (key >> 5 & 7) == 1) { ck[1] = 255; ck[2] = -127; ck[3] = 1000; }    /* a >= 0x80: 127 -> 0, 128 -> 1; the pixel shader cuts at 0 and 1 */
}
static int sh_ex = -1; static int sh_exact(void) { if (sh_ex < 0) sh_ex = getenv("CON_EXACTSH") != NULL; return sh_ex; }     /* (CON_SHCHECK sets it for one draw) */
/* K_TWO: fs_body with the key TWO_K1, then with TWO_K2 blended onto it as the hardware would (the first result and the
   blend factor go through 8 bits) where its alpha test passes. Both reads take their coordinate straight from the vertex
   shader, so the GPU fetches them ahead. Vita3K draws it right only with its texture cache on: off, all units share a texture */
static const char *fs_two =
    "uniform sampler2D u_tex, u_tex2; uniform float u_aref2; uniform float4 u_sc;\n"
    "void main(float4 v_col : TEXCOORD2, float2 v_stq : TEXCOORD0, float2 v_uv2 : TEXCOORD4, float2 v_xy : TEXCOORD3, out float4 gl_FragColor : COLOR) {\n"
    "  float4 t = floor(tex2D(u_tex, v_stq) * 255.0 + 0.5), s = floor(tex2D(u_tex2, v_uv2) * 255.0 + 0.5);\n"
    "#if SCIS\n  if (v_xy.x < u_sc.x || v_xy.y < u_sc.y || v_xy.x >= u_sc.z || v_xy.y >= u_sc.w) discard;\n#endif\n"
    "  float4 c = floor(v_col * 255.0 + 0.5);\n"
    "  float3 r = min(floor(t.rgb * c.rgb / 128.0), 255.0);\n"
    "  float a = c.a >= 128.0 ? 1.0 : 0.0;\n"
    "  if (s.a < u_aref2) {\n"
    "    a = min(s.a / 128.0, 1.0);\n"
    "    r = min(min(floor(s.rgb * c.rgb / 128.0) + c.a, 255.0) + floor(r * floor(a * 255.0 + 0.5) / 255.0 + 0.5), 255.0);\n"
    "  }\n"
    "  gl_FragColor = float4(r / 255.0, a);\n"
    "}\n";
#endif

#ifdef __vita__
static const char *blit_vs =
    "void main(float3 a_pos, float3 a_stq, out float4 gl_Position : POSITION, out float2 v_uv : TEXCOORD0) {\n"
    "  gl_Position = float4(a_pos, 1.0); v_uv = a_stq.xy; }\n";
static const char *blit_fs =
    "float4 main(float2 v_uv : TEXCOORD0, uniform sampler2D u_tex) : COLOR { return float4(tex2D(u_tex, v_uv).rgb, 1.0); }\n";
static const char *copy_fs =
    "float4 main(float2 v_uv : TEXCOORD0, uniform sampler2D u_tex) : COLOR { return tex2D(u_tex, v_uv); }\n";
#else
static const char *blit_vs =
    "attribute vec3 a_pos; attribute vec3 a_stq; varying vec2 v_uv;\n"
    "void main() { gl_Position = vec4(a_pos.xy, 0.0, 1.0); v_uv = a_stq.xy; }\n";
static const char *blit_fs =
    "uniform sampler2D u_tex; varying vec2 v_uv;\n"
    "void main() { gl_FragColor = vec4(texture2D(u_tex, v_uv).rgb, 1.0); }\n";
static const char *down_fs =                                  /* the mean of what lies under a pixel of the screen: u_px, its size in the picture */
    "uniform sampler2D u_tex; uniform vec2 u_px; varying vec2 v_uv;\n"
    "void main() { vec3 s = vec3(0.0); for (int j = 0; j < 4; j++) for (int i = 0; i < 4; i++) s += texture2D(u_tex, v_uv + (vec2(float(i), float(j)) - 1.5) * 0.25 * u_px).rgb; gl_FragColor = vec4(s / 16.0, 1.0); }\n";
static const char *copy_fs =
    "uniform sampler2D u_tex; varying vec2 v_uv;\n"
    "void main() { gl_FragColor = texture2D(u_tex, v_uv); }\n";
#endif

#ifdef CON_GXM
#include "gxm_be.inc"
#else
typedef struct { uint32_t key; GLuint prog; GLint vp, tex, texscale, texorg, texinv, region, aref, fix, ta0, ta1, fogcol, sc, ma, menv, mlt, mm;
#ifndef __vita__
    GLint field_height;
#endif
} Prog;
#define MAX_PROG 512
static Prog progs[MAX_PROG]; static int nprogs;
static GLuint blit_prog, copy_prog; static GLint blit_tex;
#ifndef __vita__
static GLuint down_prog; static GLint down_px;
#endif

static GLuint compile(GLenum type, const char *hdr, const char *src) {
#ifdef __vita__
    GLuint s = glCreateShader(type == GL_VERTEX_SHADER ? GL_CG_VERTEX_SHADER_EXT : GL_CG_FRAGMENT_SHADER_EXT);
#else
    GLuint s = glCreateShader(type);
#endif
    const char *parts[2] = {hdr, src};
    glShaderSource(s, 2, parts, NULL);
    glCompileShader(s);
    GLint ok; glGetShaderiv(s, GL_COMPILE_STATUS, &ok);

    if (!ok) { char log[2048]; glGetShaderInfoLog(s, sizeof log, NULL, log); fprintf(stderr, "[gl] shader compile failed:\n%s\n%s", log, hdr); exit(3); }
    return s;
}
static GLuint link_prog(GLuint vs, GLuint fs, const char *vs_src) {
    static const char *attr[7] = {"a_pos", "a_col", "a_stq", "a_fog", "a_nrm", "a_uv", "a_bi"};   /* the last three: K_MESH */
    GLuint p = glCreateProgram();
    glAttachShader(p, vs); glAttachShader(p, fs);
    for (int i = 0; i < 7; i++)          /* vitaGL crashes binding a name the shader lacks */
        if (strstr(vs_src, attr[i])) glBindAttribLocation(p, i < 4 ? i : i - 2, attr[i]);
    glLinkProgram(p);
    GLint ok; glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) { char log[2048]; glGetProgramInfoLog(p, sizeof log, NULL, log); fprintf(stderr, "[gl] link failed: %s\n", log); exit(3); }
    return p;
}
#ifdef __vita__
#define GLSL_HDR CG_PRE
#else
#define GLSL_HDR "#version 120\n"
#endif

static GLuint vs_main;
static Prog *get_prog(uint32_t key) {
    for (int i = 0; i < nprogs; i++) if (progs[i].key == key) return &progs[i];
    if (nprogs == MAX_PROG) { fprintf(stderr, "[gl] too many shader variants\n"); exit(3); }
    char hdr[512];
    snprintf(hdr, sizeof hdr, GLSL_HDR "#define TME %d\n#define TFX %d\n#define TCC %d\n#define FGE %d\n#define ATST %d\n#define AINV %d\n"
             "#define WMS %d\n#define WMT %d\n#define RTA %d\n#define AOUT %d\n#define TEXA0 %d\n#define SCIS %d\n",
             !!(key & K_TME), (key >> 1) & 3, !!(key & K_TCC), !!(key & K_FGE), (key >> 5) & 7, !!(key & K_AINV),
             (key >> 9) & 3, (key >> 11) & 3, (key >> 13) & 3, (key >> 15) & 3, !!(key & K_TEXA0), !!(key & K_SCIS));
    if (!vs_main) vs_main = compile(GL_VERTEX_SHADER, GLSL_HDR, vs_src);
#ifndef __vita__
    GLuint vs = vs_main;
    if (key & K_UV_BOUNDS) {
        static GLuint sprite_vs;
        if (!sprite_vs) sprite_vs = compile(GL_VERTEX_SHADER, GLSL_HDR "#define SPR_BOUNDS\n", vs_src);
        vs = sprite_vs;
        strcat(hdr, "#define SPR_BOUNDS\n");
    }
#endif
    Prog *p = &progs[nprogs++];
    p->key = key;
#ifdef __vita__
    static GLuint vs_meshes[2]; GLuint vs_mesh = 0;
    if (key & K_MESH) { int pl = (key & K_PLIT) != 0; if (!vs_meshes[pl]) vs_meshes[pl] = compile(GL_VERTEX_SHADER, pl ? GLSL_HDR "#define PLIT\n" : GLSL_HDR, vs_mesh_src); vs_mesh = vs_meshes[pl]; }
    if (key & K_MESH) p->prog = link_prog(vs_mesh, compile(GL_FRAGMENT_SHADER, hdr, fs_body), vs_mesh_src); else
    p->prog = link_prog(vs_main, compile(GL_FRAGMENT_SHADER, hdr, fs_body), vs_src);
#else
    p->prog = link_prog(vs, compile(GL_FRAGMENT_SHADER, hdr, fs_body), vs_src);
#endif
#define U(f, n) p->f = glGetUniformLocation(p->prog, n)
    U(vp, "u_vp"); U(tex, "u_tex"); U(texscale, "u_texscale"); U(texorg, "u_texorg"); U(texinv, "u_texinv"); U(region, "u_region");
#ifndef __vita__
    if (key & K_UV_BOUNDS) U(field_height, "u_field");
#endif
    U(aref, "u_aref"); U(fix, "u_fix"); U(ta0, "u_ta0"); U(ta1, "u_ta1"); U(fogcol, "u_fogcol"); U(sc, "u_sc");
#ifdef __vita__
    if (key & K_MESH) { U(ma, "u_a"); U(menv, "u_env"); U(mlt, "u_lt"); U(mm, "u_m"); }
#endif
#undef U
    glUseProgram(p->prog);
    glUniform1i(p->tex, 0);
    return p;
}

/* ================================================================ state */
static const GLenum bf[] = {GL_ZERO, GL_ONE, GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_DST_ALPHA, GL_ONE_MINUS_DST_ALPHA};
static const GLenum be[] = {GL_FUNC_ADD, GL_FUNC_SUBTRACT, GL_FUNC_REVERSE_SUBTRACT};
#ifdef __vita__
/* depth cleared to 0 with GEQUAL tests failed all 3D on vitaGL; store 1 - z, clear to 1 and flip the tests */
static const GLenum zf[] = {GL_NEVER, GL_ALWAYS, GL_LEQUAL, GL_LESS};
#define Z_CLEAR 1
#else
static GLenum zf[] = {GL_NEVER, GL_ALWAYS, GL_GEQUAL, GL_GREATER};
static float Z_CLEAR = 0;
#endif
static int cur_rt = -2;

/* cached GL state: the draws repeat the same blend / depth / mask settings, and each redundant
   driver call costs a fixed few microseconds on the Vita */
static int cs_blend = -1; static GLenum cs_bsrc, cs_bdst, cs_asrc, cs_adst, cs_beqr, cs_beqa;
static int cs_depth = -1; static GLenum cs_zf; static int cs_zmask = -1, cs_cmask = -1;
static void st_zmask(int m) { if (cs_zmask != m) { glDepthMask(m); cs_zmask = m; } }
static void st_cmask(int m) { if (cs_cmask != m) { glColorMask(m & 1, (m >> 1) & 1, (m >> 2) & 1, (m >> 3) & 1); cs_cmask = m; } }
static void st_blend(int on, GLenum src, GLenum dst, GLenum asrc, GLenum adst, GLenum eqr, GLenum eqa) {
    if (!on) { if (cs_blend != 0) { glDisable(GL_BLEND); cs_blend = 0; } return; }
    if (cs_blend != 1) { glEnable(GL_BLEND); cs_blend = 1; }
    if (cs_bsrc != src || cs_bdst != dst || cs_asrc != asrc || cs_adst != adst) {
        glBlendFuncSeparate(src, dst, asrc, adst); cs_bsrc = src; cs_bdst = dst; cs_asrc = asrc; cs_adst = adst;
    }
    if (cs_beqr != eqr || cs_beqa != eqa) { glBlendEquationSeparate(eqr, eqa); cs_beqr = eqr; cs_beqa = eqa; }
}
static void st_depth(int on, GLenum fn, int mask) {
    if (!on) { if (cs_depth != 0) { glDisable(GL_DEPTH_TEST); cs_depth = 0; } return; }
    if (cs_depth != 1) { glEnable(GL_DEPTH_TEST); cs_depth = 1; }
    if (cs_zf != fn) { glDepthFunc(fn); cs_zf = fn; }
    st_zmask(mask);
}
static Prog *cur_prog;

static void read_rect_s(int id, int x, int y, int w, int h, uint32_t *px, int sync);
#define read_rect(id, x, y, w, h, px) read_rect_s(id, x, y, w, h, px, 1)
/* CON_RTSEQ=n: every n-th presented frame, the render-target sequence: target(draws, sampled targets) */
static int rs_on = -1, rs_draws, rs_cnt; static char rs_buf[8192]; static size_t rs_len; static uint64_t rs_samp;
static void rs_seg_end(void) {
    if (cur_rt < -1 || rs_len > sizeof rs_buf - 200) return;
    rs_len += snprintf(rs_buf + rs_len, sizeof rs_buf - rs_len, " %d(%d", cur_rt, rs_draws);
    for (int i = 0; i < 64; i++) if (rs_samp >> i & 1) rs_len += snprintf(rs_buf + rs_len, sizeof rs_buf - rs_len, " t%d", i);
    rs_len += snprintf(rs_buf + rs_len, sizeof rs_buf - rs_len, ")");
    rs_draws = 0; rs_samp = 0;
}
static void bind_rt(int id) {
    if (id == cur_rt) return;
    if (rs_on < 0) rs_on = getenv("CON_RTSEQ") ? atoi(getenv("CON_RTSEQ")) : 0;
    if (rs_on) rs_seg_end();
    cur_rt = id;
    if (id < 0) { glBindFramebuffer(GL_FRAMEBUFFER, 0); return; }
    glBindFramebuffer(GL_FRAMEBUFFER, rts[id].fbo);
    { static int ft = -1; if (ft < 0) ft = getenv("CON_FILLTEST") != NULL;   /* test: the 1280-wide world target drawn into a quarter of its pixels (picture wrong) */
      if (ft && rts[id].w >= 1024) glViewport(0, 0, rts[id].w / 2, rts[id].h / 2); else glViewport(0, 0, rts[id].w * rts[id].sx, rts[id].h * rts[id].sy); }
#ifndef __vita__
    glLineWidth((float)rts[id].sy); glPointSize((float)rts[id].sy);
#endif
}

#ifdef __vita__
static size_t sc_used, sc_peak;              /* scratch bytes since the last present; the most before any present (gq_stats) */
static void *scratch(size_t n) {
    n = (n + 15) & ~(size_t)15;              /* an odd index count left the next vertices 2-byte aligned: GXM wants floats on 4 */
    sc_used += n; if (sc_used > sc_peak) sc_peak = sc_used;
    return vglAllocFromScratch(n);
}
#endif
/* Point the vertex attributes at n vertices. On the Vita each draw gets its own copy in vitaGL's scratch pool
   (kept for 3 frames), bound through a buffer object: vitaGL read some client-side arrays only once the GPU ran
   the draw, by when the ring (or the stack quad) held other data, and those draws came out black. glBufferData
   on one shared buffer was no better: it updated the buffer in place under draws still queued */
static void set_verts(const GVtx *v, uint32_t n) {
#ifdef __vita__
    static GLuint vbo; if (!vbo) glGenBuffers(1, &vbo);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    void *m = scratch((size_t)n * sizeof(GVtx)); memcpy(m, v, (size_t)n * sizeof(GVtx));
    vglBufferData(GL_ARRAY_BUFFER, m);
    const char *b = NULL;               /* offsets into the buffer */
#else
    const char *b = (const char *)v; (void)n;
#endif
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(GVtx), b + offsetof(GVtx, x));
    glVertexAttribPointer(1, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(GVtx), b + offsetof(GVtx, c));
    glVertexAttribPointer(2, 3, GL_FLOAT, GL_FALSE, sizeof(GVtx), b + offsetof(GVtx, s));
    glVertexAttribPointer(3, 1, GL_FLOAT, GL_FALSE, sizeof(GVtx), b + offsetof(GVtx, f));
}
#ifdef __vita__
/* vitaGL keeps every draw's uniforms in one 2 MB ring that wraps over blocks the GPU still reads: a frame of mesh
   palettes is more than that (bands of garbage). Linked with --wrap: they come from the per-frame pool instead */
void *__wrap_vglReserveUniformCircularPoolBuffer(uint32_t size) { return scratch(size); }
static void set_mesh(const Prog *p, const GVtx *v, uint32_t n, int nb) {   /* a K_MESH batch: its uniforms, then its vertices */
    const MeshU *u = (const MeshU *)v;
    glUniform4fv(p->ma, 1, u->a); glUniform4fv(p->menv, 1, u->env); glUniform4fv(p->mlt, p->key & K_PLIT ? 11 : 8, u->lt[0]); glUniform4fv(p->mm, 4 * nb, u->m[0]);
    set_verts(v + MESH_UV, n - MESH_UV);                  /* the copy; then the layout */
    const char *b = NULL;
    glVertexAttribPointer(0, 4, GL_SHORT, GL_FALSE, sizeof(MVtx), b + offsetof(MVtx, p));
    glVertexAttribPointer(1, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(MVtx), b + offsetof(MVtx, w));
    glVertexAttribPointer(2, 4, GL_SHORT, GL_FALSE, sizeof(MVtx), b + offsetof(MVtx, n));
    glVertexAttribPointer(3, 2, GL_SHORT, GL_FALSE, sizeof(MVtx), b + offsetof(MVtx, uv));
    glVertexAttribPointer(4, 4, GL_UNSIGNED_BYTE, GL_FALSE, sizeof(MVtx), b + offsetof(MVtx, b));
    glEnableVertexAttribArray(4);
}
#endif
static void draw_indexed(const uint16_t *ix, uint32_t n) {
#ifdef __vita__
    static GLuint ibo; if (!ibo) glGenBuffers(1, &ibo);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ibo);
    void *m = scratch((size_t)n * 2); memcpy(m, ix, (size_t)n * 2);
    vglBufferData(GL_ELEMENT_ARRAY_BUFFER, m);
    ix = NULL;
#endif
    glDrawElements(GL_TRIANGLES, (GLsizei)n, GL_UNSIGNED_SHORT, ix);
}

static void rt_new(int id, int w, int h, int from) {
    GLuint t, f, d; int sx_, sy_; rt_scale(w, &sx_, &sy_); const int pw = w * sx_, ph = h * sy_;
    glGenTextures(1, &t);
    glBindTexture(GL_TEXTURE_2D, t);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, pw, ph, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    tex_params(t, 0, 0, 0);
    glGenRenderbuffers(1, &d);
    glBindRenderbuffer(GL_RENDERBUFFER, d);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, pw, ph);
    glGenFramebuffers(1, &f);
    glBindFramebuffer(GL_FRAMEBUFFER, f);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t, 0);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, d);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) fprintf(stderr, "[gl] FBO %d incomplete\n", id);
    glDisable(GL_SCISSOR_TEST);
    st_cmask(15); st_zmask(1);
    glClearColor(0, 0, 0, 0); glClearDepthf(Z_CLEAR);
    glViewport(0, 0, pw, ph);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    if (from >= 0 && rts[from].tex) {                    /* keep the old contents (the target grew) */
        glUseProgram(blit_prog); cur_prog = NULL;
        st_blend(0, 0, 0, 0, 0, 0, 0); st_depth(0, 0, 0);
        glBindTexture(GL_TEXTURE_2D, rts[from].tex);
        float sx = (float)rts[from].w / w * 2 - 1, sy = (float)rts[from].h / h * 2 - 1;
        GVtx q[4] = {{-1, -1, 0, {0}, 0, 0, 1, 0}, {sx, -1, 0, {0}, 1, 0, 1, 0}, {-1, sy, 0, {0}, 0, 1, 1, 0}, {sx, sy, 0, {0}, 1, 1, 1, 0}};
        set_verts(q, 4);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    }
    if (rts[id].tex) {
        glDeleteTextures(1, &rts[id].tex); glDeleteRenderbuffers(1, &rts[id].depth); glDeleteFramebuffers(1, &rts[id].fbo);
    }
    rts[id].tex = t; rts[id].fbo = f; rts[id].depth = d; rts[id].w = w; rts[id].h = h; rts[id].sx = sx_; rts[id].sy = sy_;
    cur_rt = -2;
    bind_rt(id);
}

static unsigned long long n_draws, n_verts;

/* CON_DRAWPROF: render thread time per draw by phase (target + program, texture, state, vertices, draw call) */
static int hz_on = -1; static unsigned long long hz_n, hz_draws, hz_late, hz_ns, hz_waits, hz_worst;   /* CON_HOIST (below) */
static const uint16_t *mg_ix; static uint32_t mg_icnt; static int mg_on = -1; static unsigned long long mg_in, mg_out; static uint64_t mg_ns;               /* mg_run's index list for the draw being run */
static uint64_t n_verts_dp, loop_ns; static int dp_on = -1; static uint64_t dp_ns[7], dp_n, dp_t, dp_rtsw;
static Prog *vp_prog; static float vp_x, vp_y;      /* u_vp last set, per program */
#define DP(i) do { if (dp_on) { uint64_t t_ = k_now_ns(); dp_ns[i] += t_ - dp_t; dp_t = t_; } } while (0)
#ifndef __vita__
#include "sprite_hd.inc"

typedef struct { GLuint name; int rows; } FontLink;
static FontLink font_link[MAX_TEX];

static GLuint font_texture(const uint32_t *pixels, int height, int stride, uint32_t version) {
    static uint32_t versions[FH_N];
    static int heights[FH_N];
    if (!version) return 0;
    int k = 0;
    while (k < FH_N && versions[k]) {
        if (versions[k] == version && heights[k] == height) return tex_hi[k];
        ++k;
    }
    if (k == FH_N) return 0;
    uint32_t *m = font_make(pixels, NULL, height, stride);
    if (!m) return 0;
    glGenTextures(1, &tex_hi[k]);
    glBindTexture(GL_TEXTURE_2D, tex_hi[k]);
    glTexParameteri(GL_TEXTURE_2D, 0x8191 /* GL_GENERATE_MIPMAP */, 1);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 256 * FH_S, height * FH_S, 0, GL_RGBA, GL_UNSIGNED_BYTE, m);
    free(m);
    versions[k] = version;
    heights[k] = height;
    return tex_hi[k];
}

/* A growing texture can contain the same font under several upload sizes.
   Infer its field stride from two draws of the same character. Use only
   the font rows for the cache key and retain the original for other art. */
static GLuint font_for_draw(const GDraw *d, const GVtx *v, const uint16_t *ix, unsigned n, int *height) {
    FontLink *link = &font_link[d->tex];
    if (link->rows < 0 || d->texorg[0] || d->texorg[1] ||
        d->texscale[0] != 1 || d->texscale[1] != 1) return 0;
    if (!link->rows) {
        int stride = glyph_stride(v, ix, n, *height);
        if (!stride) return 0;
        uint32_t *pixels = sprite_pixels(d->tex, 256, stride);
        if (!pixels) return 0;
        link->name = font_texture(pixels, stride * 2, stride, font_version(pixels, NULL, stride));
        free(pixels);
        link->rows = link->name ? stride * 2 : -1;
        if (!link->name) return 0;
    }
    for (unsigned i = 0; i < n; ++i) {
        float t = sprite_vertex(v, ix, i)->t;
        if (t < 0 || t > link->rows) return 0;
    }
    *height = link->rows;
    return link->name;
}

static void draw_run(const GCmd *c, const uint16_t *ix, unsigned count) {
#else
static void do_draw(const GCmd *c) {
#endif
    const GDraw *d = &c->d;
    if (d->rt < 0 || !rts[d->rt].fbo) return;
    if (dp_on < 0) dp_on = getenv("CON_DRAWPROF") != NULL;
    if (dp_on) { dp_t = k_now_ns(); dp_n++; if (cur_rt != d->rt) dp_rtsw++; }
    bind_rt(d->rt);
    DP(0);                                                /* render-target bind (the ping-pong) */
    /* the scissor box, clamped to the target. In the shader, not glScissor: vitaGL put the box in the wrong place
       on our targets (HUD bar fills and floor pieces vanished, off-screen passes leaked) */
    int w = rts[d->rt].w, h = rts[d->rt].h;
    int x0 = d->sc[0] < 0 ? 0 : d->sc[0], y0 = d->sc[1] < 0 ? 0 : d->sc[1];
    int x1 = d->sc[2] >= w ? w - 1 : d->sc[2], y1 = d->sc[3] >= h ? h - 1 : d->sc[3];
    if (x1 < x0 || y1 < y0) return;                        /* nothing on the target */
#ifndef __vita__
    const GVtx *v = &gq_vring[c->vofs % GQ_VERTS];
    static SpritePanel panel;
    if ((d->key & K_UV_BOUNDS) && d->blend) {
        y1 = sprite_panel_clip(&panel, d, v, ix, count, y1);
    } else panel.state = 0;
#endif
    int scis = x0 > 0 || y0 > 0 || x1 < w - 1 || y1 < h - 1;
    uint32_t key = d->key | (scis ? K_SCIS : 0);
#ifndef __vita__
    float tile_edge = 0;
    static SpriteJoin join;
    if (!(key & K_UV_BOUNDS)) join.state = 0;
    if (count == SPR_QUAD && d->prim == GP_TRI && !d->tex_rt && d->blend &&
        (key & K_TME) && !(key & (K_UV_BOUNDS | K_SPR | K_FGE | K_WMS(3))) &&
        d->texscale[0] == 1 && !d->texorg[0]) {
        tile_edge = sprite_tile_edge(sprite_vertex(v, ix, 0), sprite_vertex(v, ix, 4), tex_w[d->tex]);
        if (tile_edge) key |= K_WMS(3);
    }
#endif
    Prog *p = get_prog(key);
    if (p != cur_prog) { glUseProgram(p->prog); cur_prog = p; }
    { float vx = 2.0f / rts[d->rt].w, vy = 2.0f / rts[d->rt].h;
      if (p != vp_prog || vx != vp_x || vy != vp_y) { glUniform2f(p->vp, vx, vy); vp_prog = p; vp_x = vx; vp_y = vy; } }
    DP(1);
    if (key & K_TME) {
        GLuint t; int tw, th;
        if (d->tex_rt) {
            int r = d->tex;
            t = rts[r].tex; tw = rts[r].w; th = rts[r].h;
            if (r == d->rt) {                       /* sampling the target being drawn: copy it first */
                static int nofb = -1; if (nofb < 0) nofb = getenv("CON_NOFEEDBACK") != NULL;   /* debug */
                if (nofb) return;
                uint64_t fb0 = k_now_ns();
                const int cw_ = tw * rts[r].sx, ch_ = th * rts[r].sy; if (!copy_tex || copy_w != cw_ || copy_h != ch_) {
                    if (!copy_tex) glGenTextures(1, &copy_tex);
                    glBindTexture(GL_TEXTURE_2D, copy_tex);
                    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, cw_, ch_, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
                    copy_w = cw_; copy_h = ch_;
                }
#ifdef __vita__
                {   /* vitaGL's glCopyTexSubImage2D is a readback too: copy with the corrected one */
                    static uint32_t *tmp; static int tmp_n;
                    if (tmp_n < tw * th) { free(tmp); tmp = malloc((size_t)tw * th * 4); tmp_n = tw * th; }
                    read_rect(r, 0, 0, tw, th, tmp);
                    bind_rt(d->rt);
                    glBindTexture(GL_TEXTURE_2D, copy_tex);   /* in place: the readback's glFinish ran every draw that read the old copy.
                                                                 New storage each time was freed only at the next present: a stretch of
                                                                 many copies and few frames used up the memory pool (crash on the Vita) */
                    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, tw, th, GL_RGBA, GL_UNSIGNED_BYTE, tmp);
                }
#else
                glBindTexture(GL_TEXTURE_2D, copy_tex);
                glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0, tw * rts[r].sx, th * rts[r].sy);
#endif
                t = copy_tex;
                fb_n++; fb_ns += k_now_ns() - fb0;
            }
        } else { t = tex_name[d->tex]; tw = tex_w[d->tex]; th = tex_h[d->tex]; }
#ifndef __vita__
        int linear = d->linear, wrap_s = d->wrap_s, wrap_t = d->wrap_t;
        /* Smooth unfiltered HUD textures when the render target is enlarged. */
        static int nosm = -1;
        if (nosm < 0) nosm = getenv("CON_NOSMOOTH") != NULL;
        if (!nosm && !d->tex_rt && rts[d->rt].sx * rts[d->rt].sy > 1) linear = 1;
        if (key & K_UV_BOUNDS) {
            GLuint font = !d->tex_rt && tw == 256 && th > 144 && th <= 256 ? font_for_draw(d, v, ix, count, &th) : 0;
            if (font) t = font;
            SpriteEntry *hd = font ? NULL : sprite_prepare(d, v, ix, &count);
            int extend = hd && sprite_join(&join, d, sprite_vertex(v, ix, 0), 2 * hd->h);
            if (!hd) join.state = 0;
            glUniform2f(p->field_height, hd ? (float)hd->h : 0.f, (float)extend);
            if (hd) {
                t = hd->name;
                tw = hd->w;
                th = hd->h;
                linear = 1;
                wrap_s = wrap_t = 0;
            }
        }
        glBindTexture(GL_TEXTURE_2D, t);
        tex_params(t, linear, wrap_s, wrap_t);
#else
        glBindTexture(GL_TEXTURE_2D, t);
        tex_params(t, d->linear, d->wrap_s, d->wrap_t);
#endif
        glUniform2f(p->texscale, d->texscale[0], d->texscale[1]);
        glUniform2f(p->texorg, d->texorg[0], d->texorg[1]);
        glUniform2f(p->texinv, 1.0f / tw, 1.0f / th);
#ifdef __vita__
        glUniform4f(p->region, d->region[0], d->region[1], d->region[2], d->region[3]);
#else
        glUniform4f(p->region, tile_edge ? tile_edge : d->region[0], d->region[1], d->region[2], d->region[3]);
#endif
        glUniform1f(p->ta0, d->ta0); glUniform1f(p->ta1, d->ta1);
    }
    DP(2);
    glUniform1f(p->aref, d->aref);
    glUniform1f(p->fix, d->fix);
    glUniform3f(p->fogcol, d->fogcol[0], d->fogcol[1], d->fogcol[2]);
    /* masked channels also keep the target through the blend (ZERO, ONE): a colour mask alone left alpha-only
       passes painting black on the Vita */
    int rgb_on = (d->cmask & 7) != 0, a_on = (d->cmask & 8) != 0;
    if (d->blend || !rgb_on || !a_on)
        st_blend(1, !rgb_on ? GL_ZERO : d->blend ? bf[d->bsrc] : GL_ONE, !rgb_on ? GL_ONE : d->blend ? bf[d->bdst] : GL_ZERO,
                 a_on ? GL_ONE : GL_ZERO, a_on ? GL_ZERO : GL_ONE, rgb_on && d->blend ? be[d->beq] : GL_FUNC_ADD, GL_FUNC_ADD);
    else st_blend(0, 0, 0, 0, 0, 0, 0);
    st_cmask(d->cmask);
    if (d->ztest) st_depth(1, zf[d->zfunc], d->zwrite); else st_depth(0, 0, 0);
    if (scis) glUniform4f(p->sc, (float)x0, (float)y0, (float)(x1 + 1), (float)(y1 + 1));
    DP(3);
#ifdef __vita__
    const GVtx *v = &gq_vring[c->vofs % GQ_VERTS];

    if (key & K_MESH) set_mesh(p, v, c->vcnt, c->id); else
#endif
    set_verts(v, c->vcnt);
    DP(4);
#ifdef __vita__
    if (mg_ix) draw_indexed(mg_ix, mg_icnt);              /* a merged draw (mg_run) */
    else if (c->icnt) draw_indexed(&gq_iring[c->iofs % GQ_IDX], c->icnt);
#else
    if (ix) draw_indexed(ix, count);
#endif
    else glDrawArrays(d->prim == GP_TRI ? GL_TRIANGLES : d->prim == GP_LINE ? GL_LINES : GL_POINTS, 0, (GLsizei)c->vcnt);
    {   /* CON_DRAWEXTRA=n (experiment): n more draws with the same state and no pixels (a degenerate triangle) */
        static int extra = -1; if (extra < 0) extra = getenv("CON_DRAWEXTRA") ? atoi(getenv("CON_DRAWEXTRA")) : 0;
        static const uint16_t z3[3] = {0, 0, 0};
        int on = extra;   /* CON_DRAWEXTRA_TOGGLE: only in every other 10 s stretch (to compare within one scene) */
        static int tog = -1; if (tog < 0) tog = getenv("CON_DRAWEXTRA_TOGGLE") != NULL;
        if (tog && (k_now_ns() / 10000000000ull) % 2 == 0) on = 0;
        for (int k = 0; k < on; k++) draw_indexed(z3, 3);
    }
    n_draws++; n_verts += c->vcnt; n_verts_dp += c->vcnt;
    if (rs_on > 0) { rs_draws++; if (d->tex_rt && d->tex < 64) rs_samp |= 1ull << d->tex;
        if (d->rt != 0 && rs_len < sizeof rs_buf - 200) rs_len += snprintf(rs_buf + rs_len, sizeof rs_buf - rs_len, " [v%u key %x tex %d%s z%d bl%d sc%d,%d-%d,%d]", c->vcnt, d->key, d->tex, d->tex_rt ? "rt" : "", d->ztest, d->blend, d->sc[0], d->sc[1], d->sc[2], d->sc[3]); }
    DP(5);
}

#ifndef __vita__
static void do_draw(const GCmd *c) {
    const uint16_t *ix = mg_ix ? mg_ix : c->icnt ? &gq_iring[c->iofs % GQ_IDX] : NULL;
    unsigned n = mg_ix ? mg_icnt : c->icnt ? c->icnt : c->vcnt;
    const GDraw *d = &c->d;
    if ((d->key & K_UV_BOUNDS) && n % SPR_PAIR == SPR_QUAD && n > SPR_PAIR &&
        sprite_candidate(d) && !font_link[d->tex].name) {
        unsigned cut = sprite_split(&gq_vring[c->vofs % GQ_VERTS], ix, n,
                                    tex_w[d->tex], tex_h[d->tex]);
        if (cut) {
            /* Preserve order. Indexed runs share the original vertex base. */
            GCmd part = *c;
            if (!ix) part.vcnt = cut;
            draw_run(&part, ix, cut);
            if (!ix) { part.vofs += cut; part.vcnt = n - cut; }
            draw_run(&part, ix ? ix + cut : NULL, n - cut);
            return;
        }
    }
    draw_run(c, ix, n);
}
#endif

/* RT id rect (x, y, w, h) -> RT id2 at (dx, dy), texel for texel (a GS local -> local transfer kept on the GPU) */
static void rt_copy(GCmd *c) {
    bind_rt(c->id2);
    if (rs_on > 0) { rs_draws++; rs_samp |= 1ull << c->id; }
    float W = (float)rts[c->id2].w, H = (float)rts[c->id2].h, sw = (float)rts[c->id].w, sh = (float)rts[c->id].h;
    float x0 = c->dx * 2 / W - 1, x1 = (c->dx + c->w) * 2 / W - 1, y0 = c->dy * 2 / H - 1, y1 = (c->dy + c->h) * 2 / H - 1;
    float u0 = c->x / sw, u1 = (c->x + c->w) / sw, v0 = c->y / sh, v1 = (c->y + c->h) / sh;
    GVtx q[4] = {{x0, y0, 0, {0}, u0, v0, 1, 0}, {x1, y0, 0, {0}, u1, v0, 1, 0}, {x0, y1, 0, {0}, u0, v1, 1, 0}, {x1, y1, 0, {0}, u1, v1, 1, 0}};
    st_blend(0, 0, 0, 0, 0, 0, 0); st_depth(0, 0, 0); st_cmask(15);
    glUseProgram(copy_prog); cur_prog = NULL;
    glBindTexture(GL_TEXTURE_2D, rts[c->id].tex);
    tex_params(rts[c->id].tex, 0, 0, 0);
    set_verts(q, 4);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

#ifndef __vita__
/* a quad of texture t (u0..v1) over all of the bound target */
static void full_quad(GLuint t, float u0, float v0, float u1, float v1, int linear) {
    glDisable(GL_SCISSOR_TEST); st_blend(0, 0, 0, 0, 0, 0, 0); st_depth(0, 0, 0); st_cmask(15);
    GVtx q[4] = {{-1, -1, 0, {0}, u0, v0, 1, 0}, {1, -1, 0, {0}, u1, v0, 1, 0}, {-1, 1, 0, {0}, u0, v1, 1, 0}, {1, 1, 0, {0}, u1, v1, 1, 0}};
    glUseProgram(copy_prog); cur_prog = NULL; glBindTexture(GL_TEXTURE_2D, t); tex_params(t, linear, 0, 0); set_verts(q, 4); glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}
static struct { GLuint tex, fbo; int w, h; } aux[2];                /* 0 reading a scaled target back, 1 the picture as a file */
static void aux_bind(int k, int w, int h) {
    if (!aux[k].tex) { glGenTextures(1, &aux[k].tex); glGenFramebuffers(1, &aux[k].fbo); }
    glBindFramebuffer(GL_FRAMEBUFFER, aux[k].fbo); cur_rt = -2;
    if (aux[k].w != w || aux[k].h != h) {
        glBindTexture(GL_TEXTURE_2D, aux[k].tex); glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL); tex_params(aux[k].tex, 0, 0, 0);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, aux[k].tex, 0); aux[k].w = w; aux[k].h = h; }
    glViewport(0, 0, w, h);
}
extern unsigned long long ws_seen, hw_frames; volatile int pc_shot;
#include "performance.inc"
static void picture(GLuint t, int tw, int th, int x, int y, int w, int h, int W, int H) {      /* the game's picture in its shape, in the middle of W x H */
    glViewport(0, 0, W, H); glDisable(GL_SCISSOR_TEST); st_blend(0, 0, 0, 0, 0, 0, 0); st_depth(0, 0, 0); st_cmask(15);
    glClearColor(0, 0, 0, 1); glClear(GL_COLOR_BUFFER_BIT);
    float ar = (float)W / H, want = hw_frames - ws_seen < 180 ? pc_aspect() : 4.0f / 3, sx = 1, sy = 1;       /* films and the like, not drawn by the engine: 4:3 */
    if (ar > want * 1.005f) sx = want / ar; else if (ar < want / 1.005f) sy = ar / want;
    float ex = w / 640.0f * 1.5f, ey = h / 448.0f * 1.5f;                  /* the outermost lines, which a television did not show: the game leaves scraps there */
    float u0 = (x + ex) / tw, u1 = (x + w - ex) / tw, v0 = (y + ey) / th, v1 = (y + h - ey) / th;
    GVtx q[4] = {{-sx, sy, 0, {0}, u0, v0, 1, 0}, {sx, sy, 0, {0}, u1, v0, 1, 0}, {-sx, -sy, 0, {0}, u0, v1, 1, 0}, {sx, -sy, 0, {0}, u1, v1, 1, 0}};
    glUseProgram(down_prog); glUniform2f(down_px, (u1 - u0) / (W * sx), (v1 - v0) / (H * sy)); cur_prog = NULL; glBindTexture(GL_TEXTURE_2D, t); tex_params(t, 1, 0, 0); set_verts(q, 4); glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}
static void blit_to_window(GLuint t, int tw, int th, int x, int y, int w, int h, const GCmd *c) {
    static int every = -1; static unsigned n; if (every < 0) every = getenv("CON_SHOT") ? atoi(getenv("CON_SHOT")) : 0;    /* CON_SHOT=<n>: every n-th picture as it is on the screen, frames/w*.bmp; F12: one */
    if (every && ++n % every == 0) pc_shot = 1;
    if (pc_shot) { pc_shot = 0; int W = pc_cfg.w, H = pc_cfg.h; uint32_t *px = malloc((size_t)W * H * 4), *o = malloc((size_t)W * H * 4); static unsigned k; char f[64]; extern void disp_write_bmp(const char *, const uint32_t *, int, int);
        if (px && o) { aux_bind(1, W, H); picture(t, tw, th, x, y, w, h, W, H); glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, px);
            for (int j = 0; j < H; j++) for (int i = 0; i < W; i++) { uint32_t v = px[(H - 1 - j) * W + i]; o[j * W + i] = (v & 255) << 16 | (v & 0xff00) | (v >> 16 & 255); }
            if (every) snprintf(f, sizeof f, "frames/w%06u.bmp", (unsigned)hw_frames); else do snprintf(f, sizeof f, "frames/shot%03u.bmp", ++k); while (k < 999 && access(f, 0) == 0);
            disp_write_bmp(f, o, W, H); fprintf(stderr, "[gl] %s\n", f); }
        free(px); free(o); }
    bind_rt(-1);
    plat_gl_size(&win_w, &win_h);
    picture(t, tw, th, x, y, w, h, win_w, win_h);
    /* Scale the presented rectangle, excluding unused backing texture rows. */
    if (c->perf.mode) {
        int rt = c->op == C_PRESENT ? c->id : -1;
        perf_draw(win_w, win_h, rt < 0 ? w : w * rts[rt].sx, rt < 0 ? h : h * rts[rt].sy, c->perf);
    } else perf_history.last = 0;
    plat_gl_swap(); plat_gl_pump();
    sprite_sync();
    if (pc_cfg.w * pc_cfg.scale != out_w || pc_cfg.h * pc_cfg.scale != out_h) {        /* another resolution: every target that wants another number of pixels moves over, with its picture */
        out_w = pc_cfg.w * pc_cfg.scale; out_h = pc_cfg.h * pc_cfg.scale; { GLint m = 0; glGetIntegerv(GL_MAX_TEXTURE_SIZE, &m); if (m > 0) tex_max = m; }
        for (int i = 0; i < MAX_RT; i++) if (rts[i].tex) { int a, b; rt_scale(rts[i].w, &a, &b); if (a != rts[i].sx || b != rts[i].sy) rt_new(i, rts[i].w, rts[i].h, i); }
        tp_tex = 0xffffffffu; { int a, b; rt_scale(1280, &a, &b); fprintf(stderr, "[gl] picture %d x %d, drawn at %d x %d\n", pc_cfg.w, pc_cfg.h, 1280 * a, 448 * b); }
    }
}
#else
static void blit_to_window(GLuint t, int tw, int th, int x, int y, int w, int h) {
    bind_rt(-1);
    plat_gl_size(&win_w, &win_h);
    glViewport(0, 0, win_w, win_h);
    glDisable(GL_SCISSOR_TEST); st_blend(0, 0, 0, 0, 0, 0, 0); st_depth(0, 0, 0);
    st_cmask(15);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    /* keep 4:3 */
    float ar = (float)win_w / win_h, sx = 1, sy = 1;
    if (ar > 4.0f / 3) sx = (4.0f / 3) / ar; else sy = ar / (4.0f / 3);
    float u0 = (float)x / tw, u1 = (float)(x + w) / tw, v0 = (float)y / th, v1 = (float)(y + h) / th;
    GVtx q[4] = {{-sx, sy, 0, {0}, u0, v0, 1, 0}, {sx, sy, 0, {0}, u1, v0, 1, 0}, {-sx, -sy, 0, {0}, u0, v1, 1, 0}, {sx, -sy, 0, {0}, u1, v1, 1, 0}};
    glUseProgram(blit_prog); cur_prog = NULL;
    glBindTexture(GL_TEXTURE_2D, t);
    tex_params(t, 1, 0, 0);
    set_verts(q, 4);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    plat_gl_swap();
#ifdef __vita__
    sc_used = 0;
#endif
}

#endif
static void read_rect_s(int id, int x, int y, int w, int h, uint32_t *px, int sync) {
    bind_rt(id);
    glPixelStorei(GL_PACK_ALIGNMENT, 4);
#ifdef __vita__
    /* vitaGL's readback skips the wait for queued draws. Row order matches desktop GL: an earlier
       row flip here turned every readback (and the frame dumps) upside down. */
    if (sync) glFinish();
    glReadPixels(x, y, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px);
#else
    (void)sync;
    if (rts[id].sx * rts[id].sy > 1) {                     /* back to the game's own size */
        const float W = (float)rts[id].w, H = (float)rts[id].h; aux_bind(0, w, h); full_quad(rts[id].tex, x / W, y / H, (x + w) / W, (y + h) / H, 0); x = y = 0; }
    glReadPixels(x, y, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px);
#endif
}

#endif   /* CON_GXM */

uint64_t k_now_ns(void);
static uint64_t op_ns[16], op_n[16], wait_ns, wait_all_ns;
uint64_t gq_render_idle_ns(void) { return wait_all_ns; }   /* CON_TIMING: render thread time per command kind */
#ifndef CON_GXM
static unsigned tex_errs;                        /* texture uploads GL refused (out of memory on the Vita) */
#endif
void gq_stats(void) {
    static const char *nm[] = {"draw", "tex", "texfree", "rtnew", "rtfree", "rtup", "rtread", "present", "present_pix", "sync", "rtcopy", "texpatch", "texcmp"};
    { uint64_t ex = 0; for (int i = 0; i < 16; i++) ex += op_ns[i];
      fprintf(stderr, "  render thread: %.2f s total, of which outside waits and commands (queue locks) %.2f s\n", loop_ns / 1e9, ((double)loop_ns - wait_ns - ex) / 1e9); loop_ns = 0; }
    fprintf(stderr, "  render thread: idle %.2f s, EE blocked on it %.2f s;", wait_ns / 1e9, ee_wait_ns / 1e9); wait_ns = ee_wait_ns = 0;
    for (int i = 0; i < 13; i++) if (op_n[i]) { fprintf(stderr, " %s %llu/%.2f s", nm[i], (unsigned long long)op_n[i], op_ns[i] / 1e9); op_n[i] = op_ns[i] = 0; }
    fprintf(stderr, " self-copies %llu/%.2f s\n", (unsigned long long)fb_n, fb_ns / 1e9); fb_n = fb_ns = 0;
    if (mg_on > 0 && mg_in) { fprintf(stderr, "  [merge] %llu draws ran as %llu, grouping %.2f s\n", mg_in, mg_out, mg_ns / 1e9); mg_in = mg_out = 0; mg_ns = 0; }
    if (hz_on > 0) { fprintf(stderr, "  [hoist] %llu passes (%llu draws) ran ahead, %llu in their place; waited for them %llu times, %.1f ms each, %.1f at most\n", hz_n, hz_draws, hz_late, hz_waits, hz_waits ? hz_ns / 1e6 / hz_waits : 0, hz_worst / 1e6);
        hz_n = hz_draws = hz_late = hz_ns = hz_waits = hz_worst = 0; }
    if (dp_on > 0 && dp_n) {
        static const char *pn[6] = {"bind target", "program+vp", "texture", "state", "vertices", "draw call"};
        fprintf(stderr, "  [drawprof] %llu draws, %llu target switches; us per draw:", (unsigned long long)dp_n, (unsigned long long)dp_rtsw);
        for (int i = 0; i < 6; i++) fprintf(stderr, " %s %.1f,", pn[i], dp_ns[i] / 1e3 / dp_n);
        fprintf(stderr, " verts/draw %.1f\n", (double)n_verts_dp / dp_n);
        memset(dp_ns, 0, sizeof dp_ns); dp_n = dp_rtsw = 0; n_verts_dp = 0;
    }
#ifdef __vita__
    { void plat_gxm_report(void); plat_gxm_report(); }
#endif
#ifdef CON_GXM
    gxm_stats();
#elif defined __vita__
    fprintf(stderr, "  gpu memory free: vram %u KB, ram %u KB, phycont %u KB; failed texture uploads %u; most scratch before a present %u KB\n", (unsigned)(vglMemFree(VGL_MEM_VRAM) >> 10),
            (unsigned)(vglMemFree(VGL_MEM_RAM) >> 10), (unsigned)(vglMemFree(VGL_MEM_PHYCONT) >> 10), tex_errs, (unsigned)(sc_peak >> 10)); sc_peak = 0;
#endif
#ifdef __vita__
    { struct mallinfo mi = mallinfo(); fprintf(stderr, "  heap: %lu KB in use, %lu KB free, %lu waits for pixel memory; the large block used %u times, taken already %u\n", (unsigned long)mi.uordblks >> 10, (unsigned long)mi.fordblks >> 10, (unsigned long)px_peak_wait, px_res_n, px_res_busy); }
#endif
}
/* Small passes first (the Vita's default; CON_NOHOIST=1: off, CON_HOIST=1: on elsewhere): draws into a small render target that start by
   clearing all of it (the game's shadows, 128x128, one a character: clear, draw, then the frame samples it, 8-15 a frame) run ahead, each
   into a spare target, so the frame's big target is not switched away from: each return to it is a scene that reads and writes all its
   pixels and depths, 7 MB (23 Dec: ~100 MB a frame with a dozen characters). When the queue reaches such a pass in order, the spare and the
   target swap objects: what comes later sees the pass's result. hz_hold: the big target is not opened before as many passes are queued
   as the frame before had, or the frame's end, or the GS worker waits for this thread. */
#define HZ_POOL0 40                                   /* spare target slots HZ_POOL0 .. MAX_RT - 1 */
static int8_t hz_mark[GQ_CMDS]; static uint8_t hz_slot[GQ_CMDS];
static uint8_t hz_busy[MAX_RT]; static uint16_t hz_texgen[MAX_TEX]; static uint16_t hz_gen;
static void exec(GCmd *c);
static int hz_clears(const GCmd *e, int w, int h) {   /* does this draw overwrite all of a w x h target? */
    const GDraw *d = &e->d;
    static int dbg0 = 20;
    if (dbg0 > 0 && getenv("CON_HOISTLOG")) { dbg0--; fprintf(stderr, "[hoist] cand %dx%d key %x blend %d cmask %d ztest %d sc %d,%d-%d,%d icnt %u\n", w, h, d->key, d->blend, d->cmask, d->ztest, d->sc[0], d->sc[1], d->sc[2], d->sc[3], e->icnt); }
    if ((d->key & (K_TME | K_SPR)) || ((d->key >> 5) & 7) != 1 || d->blend || d->cmask != 15 || (d->ztest && d->zfunc != GZ_ALWAYS) || d->prim != GP_TRI) return 0;
    if (d->sc[0] > 0 || d->sc[1] > 0 || d->sc[2] < w - 1 || d->sc[3] < h - 1) return 0;
    float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
    for (uint32_t k = 0; k < e->vcnt; k++) {
        const GVtx *v = &gq_vring[(e->vofs + k) % GQ_VERTS];
        if (v->x < x0) x0 = v->x; if (v->x > x1) x1 = v->x; if (v->y < y0) y0 = v->y; if (v->y > y1) y1 = v->y;
    }
    static int dbg = 20;
    if (dbg > 0 && getenv("CON_HOISTLOG")) { dbg--; fprintf(stderr, "[hoist] clear? %dx%d v%u bbox %.1f,%.1f-%.1f,%.1f\n", w, h, e->vcnt, x0, y0, x1, y1); }
    return x0 <= 0.5f && y0 <= 0.5f && x1 >= w - 0.5f && y1 >= h - 0.5f;
}
static void hz_scan(uint64_t from, uint64_t to) {
    if (++hz_gen == 0) { memset(hz_texgen, 0, sizeof hz_texgen); hz_gen = 1; }
    if (to - from > 8192) to = from + 8192;
    for (uint64_t pos = from; pos < to; pos++) {
        GCmd *e = &cq[pos % GQ_CMDS];
        if (hz_mark[pos % GQ_CMDS]) continue;
        if (e->op == C_TEX || e->op == C_TEXFREE || e->op == C_TEXPATCH || e->op == C_TEXCMP) { if (e->id >= 0 && e->id < MAX_TEX) hz_texgen[e->id] = hz_gen; continue; }
        if (e->op == C_RTCOPY || e->op == C_RTUP || (e->op == C_RTREAD && e->id2 == 1)) continue;   /* by id at their turn: fine */
        if (e->op != C_DRAW) return;                   /* presents, syncs, target changes: stop there */
        int R = e->d.rt;
        if (R < 0 || R >= HZ_POOL0 || !rts[R].fbo) continue;
        int w = rts[R].w, h = rts[R].h;
        if (w > 256 || h > 256) continue;
        if (pos > from && cq[(pos - 1) % GQ_CMDS].op == C_DRAW && cq[(pos - 1) % GQ_CMDS].d.rt == R) continue;   /* not a pass start */
        if (!hz_clears(e, w, h)) continue;
        uint64_t end = pos + 1;                        /* the pass: draws into R from here */
        int ok = 1;
        for (; end < to; end++) {
            GCmd *f = &cq[end % GQ_CMDS];
            if (f->op != C_DRAW || f->d.rt != R) break;
            if (f->d.tex_rt || (f->d.ztest && f->d.zfunc != GZ_ALWAYS && !(e->d.ztest && e->d.zwrite))) { ok = 0; break; }      /* (a spare's old depths are not the target's) */
            if ((f->d.key & K_TME) && f->d.tex >= 0 && f->d.tex < MAX_TEX && hz_texgen[f->d.tex] == hz_gen) { ok = 0; break; }
        }
        if (!ok || end >= to) continue;                /* the pass may go on past what is queued */
        int q = -1;
        for (int i = HZ_POOL0; i < MAX_RT; i++) if (!hz_busy[i] && rts[i].fbo && rts[i].w == w && rts[i].h == h) { q = i; break; }
        if (q < 0) for (int i = HZ_POOL0; i < MAX_RT; i++) if (!hz_busy[i] && !rts[i].fbo) { rt_new(i, w, h, -1); q = i; break; }
        if (q < 0) return;                             /* no spare left */
        hz_busy[q] = 1;
        for (uint64_t k = pos; k < end; k++) {
            GCmd tmp = cq[k % GQ_CMDS]; tmp.d.rt = q;
            exec(&tmp);
            hz_mark[k % GQ_CMDS] = k == pos ? 1 : -1;
        }
        hz_slot[pos % GQ_CMDS] = (uint8_t)q;
        hz_n++; hz_draws += end - pos;
        pos = end - 1;
    }
}
static unsigned hz_seen, hz_want;                     /* small passes reached since the last present; in the frame before */
static int hz_small(const GCmd *c) { return c->op == C_DRAW && c->d.rt >= 0 && c->d.rt < HZ_POOL0 && rts[c->d.rt].fbo && rts[c->d.rt].w <= 256 && rts[c->d.rt].h <= 256; }
static void hz_hold(uint64_t from) {
    unsigned need = hz_want > hz_seen ? hz_want - hz_seen : 0, got = 0; if (!need) return;
    uint64_t p = from, t0 = 0; int prev = -1;           /* prev: the small target the command before p draws to */
    for (;;) {
        uint64_t to = cq_r + (uint32_t)(__atomic_load_n(&cqw_p, __ATOMIC_ACQUIRE) - (uint32_t)cq_r);
        for (; p < to; p++) {
            const GCmd *e = &cq[p % GQ_CMDS];
            if (e->op == C_PRESENT || e->op == C_PRESENT_PIX || e->op == C_SYNC || e->op == C_RTNEW || e->op == C_RTFREE || (e->op == C_RTREAD && e->id2 != 1)) goto out;
            if (e->op != C_DRAW) continue;
            if (prev >= 0 && e->d.rt != prev && ++got >= need) goto out;
            prev = hz_small(e) ? e->d.rt : -1;
        }
        uint64_t t = k_now_ns(); if (!t0) { t0 = t; WAIT_IN(3, t); }
        if (__atomic_load_n(&w_wait, __ATOMIC_SEQ_CST) || t - t0 > 40000000 || p - cq_r > GQ_CMDS / 4 * 3) break;
        struct timespec ts = {0, 400000}; nanosleep(&ts, NULL);
    }
out:if (t0) { WAIT_OUT(3); uint64_t d = k_now_ns() - t0; wait_ns += d; wait_all_ns += d; hz_ns += d; hz_waits++; if (d > hz_worst) hz_worst = d; }
}
static void hz_reach(uint64_t pos) {                  /* the queue reached a pass that ran ahead: the target takes its result */
    if (hz_mark[pos % GQ_CMDS] == 1) {
        int R = cq[pos % GQ_CMDS].d.rt, q = hz_slot[pos % GQ_CMDS];
#ifdef CON_GXM
        static int chk = -1; if (chk < 0) chk = getenv("CON_HZCHECK") != NULL;
        if (chk) {                                     /* the pass again, in its place: the same pixels? */
            static unsigned long n, bad; int X = MAX_RT + 1, w = rts[q].w, h = rts[q].h; if (rts[X].w != w || rts[X].h != h) { rt_free(X); rt_alloc(X, w, h, 1); }
            uint64_t k = pos; do { GCmd t = cq[k % GQ_CMDS]; t.d.rt = X; do_draw(&t); k++; } while (hz_mark[k % GQ_CMDS] == -1);
            end_scene(); sceGxmFinish(gx); int d = 0; for (int i = 0; i < STRIDE(rts[q].pw) * h; i++) d += ((const uint32_t *)rts[q].px)[i] != ((const uint32_t *)rts[X].px)[i];
            n++; if (d) { if (bad++ < 5) fprintf(stderr, "[hzcheck] pass %lu into %d: %d of %d pixels differ, %d draws\n", n, R, d, w * h, (int)(k - pos)); } if (n % 1000 == 0) fprintf(stderr, "[hzcheck] %lu passes, %lu differ\n", n, bad);
        }
#endif
        __typeof__(rts[0]) t = rts[R]; rts[R] = rts[q]; rts[q] = t;
        hz_busy[q] = 0;
        if (cur_rt == R || cur_rt == q) cur_rt = -2;
    }
    hz_mark[pos % GQ_CMDS] = 0;
}

/* CON_SEQ=1: every 300th frame, the order of its passes: target, size, draws, microseconds after the frame's first command */
static int sq_on = -1;
static void sq_note(const GCmd *c) {
    static struct { int rt, w, h, op; unsigned n, us; } q[96]; static int n; static uint64_t t0; static unsigned long fr;
    if (c->op == C_PRESENT || c->op == C_PRESENT_PIX) {
        if (++fr % 300 < 2) { fprintf(stderr, "[seq] frame %lu, present %d at %u us:", fr, c->id, (unsigned)((k_now_ns() - t0) / 1000)); for (int i = 0; i < n; i++) if (q[i].op == C_DRAW) fprintf(stderr, " %d(%dx%d) %u draws @%u;", q[i].rt, q[i].w, q[i].h, q[i].n, q[i].us); else fprintf(stderr, " op%d %d->%d x%u;", q[i].op, q[i].w, q[i].rt, q[i].n); fputc('\n', stderr); }
        n = 0; return;
    }
    int rt = c->op == C_DRAW ? c->d.rt : c->op == C_RTCOPY ? c->id2 : c->op == C_RTREAD || c->op == C_RTUP ? c->id : -1; if (rt < 0) return;
    if (!n) t0 = k_now_ns();
    if (n && q[n - 1].op == c->op && q[n - 1].rt == rt) { q[n - 1].n++; return; }
    if (n == 96) return;
    q[n].rt = rt; q[n].op = c->op; q[n].n = 1; q[n].us = (unsigned)((k_now_ns() - t0) / 1000); q[n].w = c->op == C_DRAW ? rts[rt].w : c->id; q[n++].h = rts[rt].h;
}

/* Draw merging (PC: on, CON_NOMERGE=1: off; Vita: off, CON_MERGE=1: on). The game draws the ground per piece in two passes (an opaque texture, then a
   blended one), so same-state draws alternate and each piece costs two draw calls; Vita3K charges ~60 us a call.
   Looking ahead through the queued draws into one target, a draw joins an earlier draw with the same state when no
   draw in between covers the same pixels: a grid of the target's pixels keeps, per pixel, the latest group drawn there, and a draw may only join a group at or after that. Groups then run
   in order, each as one indexed draw over the vertex ring span of its members. */
#define MG_MAXW 1024
#define MG_CELL 1
static uint8_t mg_done[GQ_CMDS];
/* grid: per pixel, the latest group drawn there, stored as mg_base + group + 1 (older windows' values are all
   <= mg_base, so a window needs no clear); both the test and the update are plain max operations over row spans */
static uint16_t *mg_grid; static int mg_gw, mg_gh; static uint32_t mg_base;
static uint32_t *mg_spans; static int mg_nspans, mg_capspans = 1 << 15;   /* row << 22 | x0 << 11 | x1 */
static int mg_maxcell;
static float mg_area(const GCmd *e) {                     /* the summed box area of a draw's triangles, in pixels */
    const GVtx *v = &gq_vring[e->vofs % GQ_VERTS]; float a = 0;
    uint32_t n = e->icnt ? e->icnt : e->vcnt / 3 * 3;
    const uint16_t *ix = e->icnt ? &gq_iring[e->iofs % GQ_IDX] : NULL;
    for (uint32_t k = 0; k + 2 < n; k += 3) {
        const GVtx *p = &v[ix ? ix[k] : k], *q = &v[ix ? ix[k + 1] : k + 1], *r = &v[ix ? ix[k + 2] : k + 2];
#define MN(a, b) ((a) < (b) ? (a) : (b))
#define MX(a, b) ((a) > (b) ? (a) : (b))
        float x0 = MN(p->x, MN(q->x, r->x)), x1 = MX(p->x, MX(q->x, r->x));
        float y0 = MN(p->y, MN(q->y, r->y)), y1 = MX(p->y, MX(q->y, r->y));
#undef MN
#undef MX
        a += (x1 - x0) * (y1 - y0);
    }
    return a;
}
/* the pixels a triangle covers: pixel centres (x + 0.5, y + 0.5) inside or on its edges (on an edge: counted for
   both neighbours, so a shared edge can only block a merge, never let a real overlap through); each row's span is
   max-tested against the grid and recorded */
static inline void mg_span(int r, int x0, int x1) {
    const uint16_t *g = &mg_grid[r * mg_gw];
    uint32_t m = 0;
    int x = x0;
#ifdef __ARM_NEON
    if (x1 - x0 >= 15) {
        uint16x8_t vm = vdupq_n_u16(0);
        for (; x + 7 <= x1; x += 8) vm = vmaxq_u16(vm, vld1q_u16(g + x));
        uint16x4_t h = vpmax_u16(vget_low_u16(vm), vget_high_u16(vm)); h = vpmax_u16(h, h); h = vpmax_u16(h, h);
        m = vget_lane_u16(h, 0);
    }
#endif
    for (; x <= x1; x++) if (g[x] > m) m = g[x];
    if (m > mg_base && (int)(m - mg_base - 1) > mg_maxcell) mg_maxcell = (int)(m - mg_base - 1);
    if (mg_nspans < mg_capspans) mg_spans[mg_nspans] = (uint32_t)r << 22 | (uint32_t)x0 << 11 | (uint32_t)x1;
    mg_nspans++;
}
static inline int mg_floor(float v) {                 /* floor without a libm call (ARMv7 has no rounding op); |v| < 32768 */
    if (!(v > -32768.f)) return -32768; if (v > 32767.f) return 32767;
    return (int)(v + 32768.f) - 32768;
}
static inline void mg_tri(const GVtx *a, const GVtx *b, const GVtx *c) {
    const GVtx *t;
    if (b->y < a->y) { t = a; a = b; b = t; }
    if (c->y < a->y) { t = a; a = c; c = t; }
    if (c->y < b->y) { t = b; b = c; c = t; }
    float y0 = a->y, y2 = c->y;
    if (y2 <= y0) return;
    int r0 = -mg_floor(0.5f - y0), r1 = mg_floor(y2 - 0.5f);
    if (r0 < 0) r0 = 0; if (r1 >= mg_gh) r1 = mg_gh - 1;
    float il = (c->x - a->x) / (y2 - y0);                     /* the long edge a-c */
    float iu = b->y > y0 ? (b->x - a->x) / (b->y - y0) : 0, id = c->y > b->y ? (c->x - b->x) / (c->y - b->y) : 0;
    for (int r = r0; r <= r1; r++) {
        float py = r + 0.5f;
        float xl = a->x + (py - y0) * il, xs;
        if (py < b->y || (py == b->y && b->y == c->y)) xs = b->y > y0 ? a->x + (py - y0) * iu : b->x;
        else xs = c->y > b->y ? b->x + (py - b->y) * id : b->x;
        float lo = xl < xs ? xl : xs, hi = xl < xs ? xs : xl;
        int x0 = -mg_floor(0.5f - lo), x1 = mg_floor(hi - 0.5f);
        if (x0 < 0) x0 = 0; if (x1 >= mg_gw) x1 = mg_gw - 1;
        if (x0 <= x1) mg_span(r, x0, x1);
    }
}
static void mg_draw_tris(const GCmd *e) {   /* every triangle of a draw */
    const GVtx *v = &gq_vring[e->vofs % GQ_VERTS];
    if (e->icnt) {
        const uint16_t *ix = &gq_iring[e->iofs % GQ_IDX];
        for (uint32_t k = 0; k + 2 < e->icnt; k += 3) mg_tri(&v[ix[k]], &v[ix[k + 1]], &v[ix[k + 2]]);
    } else for (uint32_t k = 0; k + 2 < e->vcnt; k += 3) mg_tri(&v[k], &v[k + 1], &v[k + 2]);
}
static void mg_fill(uint16_t val) {                   /* the recorded spans take this value where it is higher */
    for (int i = 0; i < mg_nspans; i++) {
        uint32_t sp = mg_spans[i];
        uint16_t *g = &mg_grid[(sp >> 22) * mg_gw];
        int x = sp >> 11 & 2047, x1 = sp & 2047;
#ifdef __ARM_NEON
        uint16x8_t vv = vdupq_n_u16(val);
        for (; x + 7 <= x1; x += 8) vst1q_u16(g + x, vmaxq_u16(vld1q_u16(g + x), vv));
#endif
        for (; x <= x1; x++) if (g[x] < val) g[x] = val;
    }
}
static void exec(GCmd *c);
static void mg_run(uint64_t from, uint64_t to) {
    static uint64_t wpos[MG_MAXW]; static int grp[MG_MAXW], gfirst[MG_MAXW]; static uint16_t *ixbuf; static uint32_t ixcap;
    GCmd *c0 = &cq[from % GQ_CMDS];
    int R = c0->d.rt;
    if (R < 0 || R >= MAX_RT || !rts[R].fbo) return;
    int n = 0;
    for (uint64_t pos = from; pos < to && n < MG_MAXW; pos++) {
        GCmd *e = &cq[pos % GQ_CMDS];
        if (e->op != C_DRAW || e->d.rt != R || e->d.prim != GP_TRI || (e->d.key & (K_MESH | K_SPR)) || (e->d.tex_rt && e->d.tex == R) || hz_mark[pos % GQ_CMDS]) break;
        if (e->vofs % GQ_VERTS + e->vcnt > GQ_VERTS) break;
        wpos[n++] = pos;
    }
    if (n < 2) return;
    int gw = (rts[R].w + MG_CELL - 1) / MG_CELL, gh = (rts[R].h + MG_CELL - 1) / MG_CELL;
    if (gw > 2048 || gh > 1024) { static int warned; if (!warned++) fprintf(stderr, "[merge] target %dx%d too big\n", gw, gh); return; }
    if (!mg_grid || gw * gh > mg_gw * mg_gh) { free(mg_grid); mg_grid = calloc((size_t)gw * gh, 2); mg_base = 0; }
    else if (gw != mg_gw) { memset(mg_grid, 0, (size_t)mg_gw * mg_gh * 2); mg_base = 0; }   /* row stride changed */
    mg_gw = gw; mg_gh = gh;
    mg_base += MG_MAXW;                                   /* values from earlier windows are all <= the new base */
    if (mg_base > 65535 - MG_MAXW) { memset(mg_grid, 0, (size_t)gw * gh * 2); mg_base = 0; }
    if (!mg_spans) mg_spans = malloc((size_t)mg_capspans * 4);
    int ng = 0, barrier = -1;                           /* barrier: the last big draw's group (it counts as covering everything) */
    uint64_t t0 = k_now_ns();
    for (int k = 0; k < n; k++) {
        GCmd *e = &cq[wpos[k] % GQ_CMDS];
        mg_maxcell = barrier; mg_nspans = 0;
        int big = mg_area(e) > 32768;                    /* not rasterised: too slow (menus and cutscenes draw full-screen layers) */
        if (big) mg_maxcell = ng - 1;
        else mg_draw_tris(e);
        int g = -1;
        static int noro = -1; if (noro < 0) noro = getenv("CON_MERGE_NOREORDER") != NULL;   /* debug: only consecutive draws */
        if (noro && mg_maxcell < ng - 1) mg_maxcell = ng - 1;
        for (int j = ng - 1; j >= 0 && j > mg_maxcell - 1 && j >= ng - 32; j--)   /* a group at or after the last one under it */
            if (j >= mg_maxcell && !memcmp(&cq[wpos[gfirst[j]] % GQ_CMDS].d, &e->d, sizeof e->d)) { g = j; break; }
        if (g < 0) { g = ng; gfirst[ng++] = k; }
        grp[k] = g;
        if (big) { barrier = g; continue; }
        if (mg_nspans > mg_capspans) barrier = g;          /* too many spans to record: treat as covering everything */
        else mg_fill((uint16_t)(mg_base + g + 1));
    }
    mg_ns += k_now_ns() - t0;
    /* run the groups in order */
    for (int gi = 0; gi < ng; gi++) {
        uint64_t base = ~0ull, end = 0; uint32_t nix = 0; int members = 0;
        for (int k = gfirst[gi]; k < n; k++) if (grp[k] == gi) {
            GCmd *e = &cq[wpos[k] % GQ_CMDS];
            if (e->vofs < base) base = e->vofs; if (e->vofs + e->vcnt > end) end = e->vofs + e->vcnt;
            nix += e->icnt ? e->icnt : e->vcnt / 3 * 3; members++;
        }
        int ok = members > 1 && end - base <= 65535 && base % GQ_VERTS + (end - base) <= GQ_VERTS;
        if (ok) {
            if (nix > ixcap) { ixcap = nix * 2; ixbuf = realloc(ixbuf, ixcap * 2); }
            uint32_t m = 0;
            for (int k = gfirst[gi]; k < n; k++) if (grp[k] == gi) {
                GCmd *e = &cq[wpos[k] % GQ_CMDS];
                uint16_t off = (uint16_t)(e->vofs - base);
                if (e->icnt) { const uint16_t *ix = &gq_iring[e->iofs % GQ_IDX]; for (uint32_t i = 0; i < e->icnt; i++) ixbuf[m++] = (uint16_t)(ix[i] + off); }
                else for (uint32_t i = 0; i < e->vcnt / 3 * 3; i++) ixbuf[m++] = (uint16_t)(i + off);
            }
            GCmd tmp = cq[wpos[gfirst[gi]] % GQ_CMDS];
            tmp.vofs = base; tmp.vcnt = (uint32_t)(end - base);
            mg_ix = ixbuf; mg_icnt = m;
            exec(&tmp);
            mg_ix = NULL;
            mg_out++;
        } else
            for (int k = gfirst[gi]; k < n; k++) if (grp[k] == gi) { exec(&cq[wpos[k] % GQ_CMDS]); mg_out++; }
    }
    for (int k = 0; k < n; k++) mg_done[wpos[k] % GQ_CMDS] = 1;
    mg_in += n;
}

static void exec_op(GCmd *c);
static void exec(GCmd *c) {
    static int gllog = -1; if (gllog < 0) gllog = getenv("CON_GLLOG") ? atoi(getenv("CON_GLLOG")) : 0;
    if (gllog > 0) { gllog--; fprintf(stderr, "[gl] op %d\n", c->op); }
    int op = c->op;
    { extern int gq_cur_op; extern uint64_t gq_cur_t; gq_cur_t = k_now_ns(); gq_cur_op = op; }   /* for the report of a long wait (gif.c) */
    if (!prof_on) { exec_op(c); op_n[op]++; { extern int gq_cur_op; gq_cur_op = -1; } return; }
    uint64_t t0 = k_now_ns();
    exec_op(c);
    op_ns[op] += k_now_ns() - t0; op_n[op]++; { extern int gq_cur_op; gq_cur_op = -1; }
}
#ifndef CON_GXM
static void exec_op(GCmd *c) {
    switch (c->op) {
    case C_DRAW: do_draw(c); break;
    case C_TEX: {
        int id = c->id;
#ifndef __vita__
        sprite_forget(id);
        font_link[id] = (FontLink){0};
        if (is_hi(tex_name[id])) tex_name[id] = 0;
        uint32_t version = font_hi(c->px, NULL, c->w, c->h);
        GLuint font = version ? font_texture(c->px, 144, 70, version) : 0;
        if (font) {
            if (tex_name[id]) glDeleteTextures(1, &tex_name[id]);
            tex_name[id] = font; tex_w[id] = c->w; tex_h[id] = c->h;
            tp_tex = 0xffffffffu; gq_pxfree(c->px); break;
        }
#endif
        if (!tex_name[id]) { glGenTextures(1, &tex_name[id]); tex_w[id] = tex_h[id] = 0; }
        glBindTexture(GL_TEXTURE_2D, tex_name[id]);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        while (glGetError() != GL_NO_ERROR) {}
#ifndef __vita__
        { static int to = -1; static unsigned n; if (to < 0) to = getenv("CON_TEXOUT") != NULL;      /* CON_TEXOUT=1: tests: every texture as it comes, frames/t*.bmp (alpha beside it) */
          if (to && c->w * c->h <= 1 << 20) { extern void disp_write_bmp(const char *, const uint32_t *, int, int); uint32_t h = 2166136261u, *o = malloc((size_t)c->w * c->h * 8); char f[80];
            for (int i = 0; i < c->w * c->h; i++) h = (h ^ c->px[i]) * 16777619u;
            for (int y = 0; y < c->h; y++) for (int x = 0; x < c->w; x++) { uint32_t v = c->px[y * c->w + x], a = v >> 24; o[2 * c->w * y + x] = (v & 255) << 16 | (v & 0xff00) | (v >> 16 & 255); o[2 * c->w * y + c->w + x] = a * 0x10101u; }
            snprintf(f, sizeof f, "frames/t%05u_%u_%dx%d_%08x.bmp", n++, (unsigned)hw_frames, c->w, c->h, h); disp_write_bmp(f, o, 2 * c->w, c->h); free(o); } }
#endif
#ifdef __vita__
        /* vitaGL updates a texture in place: draws already queued this frame would sample the new contents.
           New storage instead (the old one is freed once the GPU is done with it) */
        static int force = -1; if (force < 0) force = getenv("CON_TEXINPLACE") != NULL;   /* test: the low-memory path always */
        int low = force || vglMemFree(VGL_MEM_RAM) < (16u << 20);       /* old storage is freed only at the next present */
        if (low && tex_w[id] == c->w && tex_h[id] == c->h) glFinish();   /* then nothing queued reads it: update in place */
        if (!low || tex_w[id] != c->w || tex_h[id] != c->h) {
#else
        if (tex_w[id] != c->w || tex_h[id] != c->h) {
#endif
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, c->w, c->h, 0, GL_RGBA, GL_UNSIGNED_BYTE, c->px);
            tex_w[id] = c->w; tex_h[id] = c->h;
        } else glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, c->w, c->h, GL_RGBA, GL_UNSIGNED_BYTE, c->px);
        { GLenum e = glGetError(); if (e != GL_NO_ERROR) { if (tex_errs++ < 5) fprintf(stderr, "[gl] texture %dx%d upload failed: %x\n", c->w, c->h, e); tex_w[id] = tex_h[id] = 0; } }
#ifndef __vita__
        if (sprite_keep(c)) break;
#endif
        gq_pxfree(c->px);
        break;
    }
    case C_TEXFREE:
#ifndef __vita__
        sprite_forget(c->id);
        font_link[c->id] = (FontLink){0};
#endif
        if (tex_name[c->id]) { if (!is_hi(tex_name[c->id])) glDeleteTextures(1, &tex_name[c->id]); tex_name[c->id] = 0; tex_w[c->id] = tex_h[c->id] = 0; tp_tex = 0xffffffffu; } break;
    case C_RTNEW: rt_new(c->id, c->w, c->h, c->id2); break;
    case C_RTFREE:
        if (rts[c->id].tex) { glDeleteTextures(1, &rts[c->id].tex); glDeleteRenderbuffers(1, &rts[c->id].depth); glDeleteFramebuffers(1, &rts[c->id].fbo); tp_tex = 0xffffffffu; }
        memset(&rts[c->id], 0, sizeof rts[0]); cur_rt = -2;
        break;
    case C_RTUP:
#ifndef __vita__
        if (rts[c->id].sx * rts[c->id].sy > 1) {
            static GLuint up; if (!up) glGenTextures(1, &up);
            glBindTexture(GL_TEXTURE_2D, up); glPixelStorei(GL_UNPACK_ALIGNMENT, 4); glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, c->w, c->h, 0, GL_RGBA, GL_UNSIGNED_BYTE, c->px);
            bind_rt(c->id); glViewport(c->x * rts[c->id].sx, c->y * rts[c->id].sy, c->w * rts[c->id].sx, c->h * rts[c->id].sy); full_quad(up, 0, 0, 1, 1, 0); cur_rt = -2;
            gq_pxfree(c->px); break;
        }
#endif
        glBindTexture(GL_TEXTURE_2D, rts[c->id].tex);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        glTexSubImage2D(GL_TEXTURE_2D, 0, c->x, c->y, c->w, c->h, GL_RGBA, GL_UNSIGNED_BYTE, c->px);
        gq_pxfree(c->px);
        break;
    case C_RTREAD: read_rect_s(c->id, c->x, c->y, c->w, c->h, c->px, c->id2 != 1); break;   /* id2 1: no GPU sync */
    case C_PRESENT:
        { static int ps = -1; if (ps < 0) ps = getenv("CON_PRESENTSLEEP") ? atoi(getenv("CON_PRESENTSLEEP")) : 0;   /* debug: let the queue fill */
          if (ps) { struct timespec ts = {0, ps * 1000000L}; nanosleep(&ts, NULL); } }
        if (rs_on > 0) {
            rs_seg_end();
            if (++rs_cnt % rs_on == 0) {
                fprintf(stderr, "[rtseq] sizes:");
                for (int i = 0; i < MAX_RT; i++) if (rts[i].fbo) fprintf(stderr, " %d=%dx%d", i, rts[i].w, rts[i].h);
                fprintf(stderr, "\n[rtseq]%s\n", rs_buf);
            }
            rs_len = 0; rs_buf[0] = 0;
        }
        if (c->px) read_rect(c->id, c->x, c->y, c->w, c->h, c->px);
#ifdef __vita__
        blit_to_window(rts[c->id].tex, rts[c->id].w, rts[c->id].h, c->x, c->y, c->w, c->h);
#else
        blit_to_window(rts[c->id].tex, rts[c->id].w, rts[c->id].h, c->x, c->y, c->w, c->h, c);
#endif
        break;
    case C_PRESENT_PIX:
        if (!scratch_tex) glGenTextures(1, &scratch_tex);
        glBindTexture(GL_TEXTURE_2D, scratch_tex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, c->w, c->h, 0, GL_RGBA, GL_UNSIGNED_BYTE, c->px);
        gq_pxfree(c->px);
#ifdef __vita__
        blit_to_window(scratch_tex, c->w, c->h, 0, 0, c->w, c->h);
#else
        blit_to_window(scratch_tex, c->w, c->h, 0, 0, c->w, c->h, c);
#endif
        break;
    case C_SYNC: glFinish(); break;
    case C_RTCOPY: rt_copy(c); break;
    }
}
#endif   /* CON_GXM */

static int headless;
static void *render_main(void *arg) {
    { extern void k_cores_join(int); k_cores_join(0); }
#ifndef __vita__
    sprite_sync();
    if (getenv("CON_VITAZ")) { vs_src = vs_src_vz; zf[2] = GL_LEQUAL; zf[3] = GL_LESS; Z_CLEAR = 1; }
#endif
    (void)arg;
#ifdef CON_GXM
    { void plat_shark_log(void); plat_shark_log(); }
    gxm_init();
#else
    if (!plat_gl_init(!headless)) { fprintf(stderr, "[gl] could not create a GL context\n"); exit(3); }
#ifndef __vita__
#define X(ret, name, args) p_##name = (ret (APIENTRY *) args)plat_gl_proc(#name); if (!p_##name) { fprintf(stderr, "[gl] missing %s\n", #name); exit(3); }
    GLFUNCS
#undef X
#endif
    fprintf(stderr, "[gl] %s / %s\n", (const char *)glGetString(GL_RENDERER), (const char *)glGetString(GL_VERSION));
    for (int i = 0; i < 4; i++) glEnableVertexAttribArray(i);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glActiveTexture(GL_TEXTURE0);
    blit_prog = link_prog(compile(GL_VERTEX_SHADER, GLSL_HDR, blit_vs), compile(GL_FRAGMENT_SHADER, GLSL_HDR, blit_fs), blit_vs);
    blit_tex = glGetUniformLocation(blit_prog, "u_tex");
    copy_prog = link_prog(compile(GL_VERTEX_SHADER, GLSL_HDR, blit_vs), compile(GL_FRAGMENT_SHADER, GLSL_HDR, copy_fs), blit_vs);
    glUseProgram(blit_prog); glUniform1i(blit_tex, 0);
#ifndef __vita__
    down_prog = link_prog(compile(GL_VERTEX_SHADER, GLSL_HDR, blit_vs), compile(GL_FRAGMENT_SHADER, GLSL_HDR, down_fs), blit_vs);
    glUseProgram(down_prog); glUniform1i(glGetUniformLocation(down_prog, "u_tex"), 0); down_px = glGetUniformLocation(down_prog, "u_px"); glUseProgram(blit_prog);
#endif
    glClearDepthf(Z_CLEAR);
    if (getenv("CON_GLTEST")) {                 /* does readback row y match render row y (GL bottom-up)? */
        static const uint32_t red = 0xff0000ff; GLuint rt_save = cur_rt;
        GLuint t1; glGenTextures(1, &t1); glBindTexture(GL_TEXTURE_2D, t1);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, &red); tex_params(t1, 0, 0, 0);
        rt_new(MAX_RT - 1, 64, 64, -1); bind_rt(MAX_RT - 1);
        glDisable(GL_DEPTH_TEST); glDisable(GL_BLEND); glDisable(GL_SCISSOR_TEST);
        glClearColor(0, 0, 0, 1); glClear(GL_COLOR_BUFFER_BIT);
        static const float q[4][3] = {{-1, -1, 0}, {1, -1, 0}, {-1, -0.5f, 0}, {1, -0.5f, 0}};   /* GL rows 0..15 */
        glUseProgram(blit_prog); glBindTexture(GL_TEXTURE_2D, t1);
        glBindBuffer(GL_ARRAY_BUFFER, 0);
        glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 0, q); glVertexAttribPointer(2, 3, GL_FLOAT, GL_FALSE, 0, q);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        uint32_t lo, hi; read_rect(MAX_RT - 1, 8, 2, 1, 1, &lo); read_rect(MAX_RT - 1, 8, 61, 1, 1, &hi);
        fprintf(stderr, "[gl] readback test: row 2 = %08x, row 61 = %08x (%s)\n", lo, hi,
                lo == red ? "GL order" : hi == red ? "FLIPPED" : "unknown");
        (void)rt_save; cur_rt = -2; bind_rt(-1);
    }
#endif
    fprintf(stderr, "[gl] ready\n");
    uint64_t l0 = k_now_ns();
    for (;;) {
        if (prof_on) { uint64_t l1 = k_now_ns(); loop_ns += l1 - l0; l0 = l1; }   /* CON_TIMING: all of the render thread's time */
#define Q_EMPTY() (__atomic_load_n(&cqw_p, __ATOMIC_SEQ_CST) == (uint32_t)cq_r)
        uint64_t w0 = Q_EMPTY() ? k_now_ns() : 0; if (w0) { rs_site = 0; WAIT_IN(3, w0); }             /* the clock only when it waits */
        while (Q_EMPTY()) {
            plat_gl_pump();
            pthread_mutex_lock(&qm);
            __atomic_store_n(&r_sleep, 1, __ATOMIC_SEQ_CST);
            if (Q_EMPTY()) {
                struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
                ts.tv_nsec += 2000000; if (ts.tv_nsec >= 1000000000) { ts.tv_sec++; ts.tv_nsec -= 1000000000; }
                pthread_cond_timedwait(&q_put, &qm, &ts);
            }
            __atomic_store_n(&r_sleep, 0, __ATOMIC_SEQ_CST);
            pthread_mutex_unlock(&qm);
        }
        if (w0) { WAIT_OUT(3); uint64_t d = k_now_ns() - w0; wait_ns += d; wait_all_ns += d; }
        GCmd *c = &cq[cq_r % GQ_CMDS]; rs_site = (uint8_t)(c->op + 1);
        uint64_t pos = cq_r, wpos = pos + (uint32_t)(__atomic_load_n(&cqw_p, __ATOMIC_ACQUIRE) - (uint32_t)pos);
        if (hz_on < 0) { hz_on = getenv("CON_NOHOIST") ? 0 : getenv("CON_HOIST") != NULL;
#ifdef CON_GXM
            if (!getenv("CON_NOHOIST")) hz_on = 1;
#endif
            sq_on = getenv("CON_SEQ") != NULL; }
#ifdef __vita__
        if (mg_on < 0) mg_on = getenv("CON_MERGE") || getenv("CON_MERGE_TOGGLE");   /* a real draw call costs ~6 us: grouping costs more than it saves */
#else
        if (mg_on < 0) mg_on = getenv("CON_NOMERGE") == NULL;
#endif
        if (sq_on) sq_note(c);
        if (hz_on) {
            static int last = -1; int sm = hz_small(c) ? c->d.rt : -1; if (c->op == C_DRAW) { if (sm >= 0 && sm != last) { hz_seen++; if (!hz_mark[pos % GQ_CMDS]) hz_late++; } last = sm; }
            else if (c->op == C_PRESENT || c->op == C_PRESENT_PIX) { hz_want = hz_seen; hz_seen = 0; }
        }
        if (hz_mark[pos % GQ_CMDS]) hz_reach(pos);
        else if (mg_done[pos % GQ_CMDS]) mg_done[pos % GQ_CMDS] = 0;      /* ran merged */
        else {
            if (hz_on && c->op == C_DRAW && c->d.rt != cur_rt && c->d.rt >= 0 && rts[c->d.rt].w > 256) {
                hz_hold(pos + 1); wpos = pos + (uint32_t)(__atomic_load_n(&cqw_p, __ATOMIC_ACQUIRE) - (uint32_t)pos); hz_scan(pos + 1, wpos);
            }
            static int mg_tog = -1; if (mg_tog < 0) mg_tog = getenv("CON_MERGE_TOGGLE") != NULL;   /* off in every other 10 s (A/B in one scene) */
            if (mg_on && !hz_on && c->op == C_DRAW && !(mg_tog && (k_now_ns() / 10000000000ull) % 2 == 0)) mg_run(pos, wpos);
            if (mg_done[pos % GQ_CMDS]) mg_done[pos % GQ_CMDS] = 0; else exec(c);
        }
        if (c->op == C_DRAW) { vq_r = c->vofs; iq_r = c->iofs; }   /* a following pass may reuse this draw's vertices */
        if (c->op == C_PRESENT || c->op == C_PRESENT_PIX) { __atomic_sub_fetch(&presents, 1, __ATOMIC_SEQ_CST);
            if (__atomic_load_n(&p_wait, __ATOMIC_SEQ_CST)) { pthread_mutex_lock(&qm); pthread_cond_signal(&q_pres); pthread_mutex_unlock(&qm); } }
        { static int slow = -1; if (slow < 0) slow = getenv("CON_RSLOW") ? atoi(getenv("CON_RSLOW")) : 0;      /* test aid: a slow renderer, us per draw (spinning: a sleep is too coarse) */
          if (slow && c->op == C_DRAW) { uint64_t e = k_now_ns() + (uint64_t)slow * 1000; while (k_now_ns() < e) ; } }
        if (c->done) *c->done = 1;
        cq_r++;
        __atomic_store_n(&cqr_p, (uint32_t)cq_r, __ATOMIC_SEQ_CST);
        if (__atomic_load_n(&w_wait, __ATOMIC_SEQ_CST)) { pthread_mutex_lock(&qm); pthread_cond_broadcast(&q_got); pthread_mutex_unlock(&qm); }
    }
    return NULL;
}

void gq_start(void) {
    headless = getenv("CON_NOWINDOW") != NULL;
    pthread_t t; pthread_attr_t at; pthread_attr_init(&at);
    pthread_attr_setstacksize(&at, 8u << 20);     /* the Vita shader compiler recurses deeply */
    pthread_create(&t, &at, render_main, NULL);
}

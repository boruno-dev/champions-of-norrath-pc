/* Sharp letters. The game's letters are one texture, 256 wide: a texel is two pixels wide, and the picture's even lines read one copy of
   glyph rows, the odd lines another. Together they hold twice the lines either has. When that texture comes by, both copies are replaced with
   one picture of the letters made from both, FH_S times as fine, whose edges are cut at half of the brightness around them. Made once,
   from the texture itself; a draw costs what it did. The pad's buttons are only made finer, not cut. CON_NOFONTHI=1: off */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "font_hi.h"
#define W 256
#ifdef __vita__
#define R 140              /* rows of both copies */

#endif
/* The font can occupy the top of a taller sheet. Look for opaque and
   clear texels only a letter's edge apart in the two copies, black where it is clear. 0: not the letters, else a number for this version */
#ifdef __vita__
static uint32_t is_font(const uint32_t *px, const uint32_t *pal) {
#else
uint32_t font_version(const uint32_t *px, const uint32_t *pal, int stride) {
    if (stride < 16 || stride > 128 || getenv("CON_NOFONTHI")) return 0;
    const int R = 2 * stride;
#endif
    uint32_t h = 2166136261u; int in = 0, odd = 0, dirt = 0; const uint8_t *q = (const uint8_t *)px;
#define T(i) (pal ? pal[q[i]] : px[i])
    for (int i = 0; i < W * R / 2; i++) {
        uint32_t v = T(i), u = T(i + W * R / 2); int a = v >> 30 != 0, b = u >> 30 != 0;           /* alpha 64 and more */
        in += a; odd += a != b; if (!(v >> 24) && (v & 0xe0e0e0)) dirt++;
        h = ((h ^ v) * 16777619u ^ u) * 16777619u;
        if (i == W * 12 && (in < W * 2 || odd > W * 3)) return 0;
    }
#undef T
    if (getenv("CON_FONTLOG")) fprintf(stderr, "[font] %08x: %d in, %d odd, %d dirt\n", h, in, odd, dirt);
    return in > W * R / 8 && in < W * R * 3 / 8 && odd < W * R / 2 / 7 && dirt < 64 ? h | 1 : 0;
}
/* where output place i of n * f lies: four neighbours and their weights; cubic (a = -0.5) or linear */
static void at(int i, int f, int n, int cubic, int o[4], float k[4]) {
    float x = (i + 0.5f) / f - 0.5f; int b = (int)floorf(x); x -= b;
    if (cubic) { k[0] = ((-0.5f * x + 1) * x - 0.5f) * x; k[1] = (1.5f * x - 2.5f) * x * x + 1; k[2] = ((-1.5f * x + 2) * x + 0.5f) * x; k[3] = (0.5f * x - 0.5f) * x * x; }
    else { k[0] = k[3] = 0; k[1] = 1 - x; k[2] = x; }
    for (int j = 0; j < 4; j++) { int p = b - 1 + j; o[j] = p < 0 ? 0 : p >= n ? n - 1 : p; }
}
/* row i of a plane made finer */
#ifdef __vita__
static void uprow(const float *s, float *d, int i, int cubic) {
#else
static void uprow(const float *s, float *d, int i, int cubic, int R) {
#endif
    float t[W], k[4]; int o[4]; at(i, FH_S / 2, R, cubic, o, k);
    for (int x = 0; x < W; x++) t[x] = s[o[0] * W + x] * k[0] + s[o[1] * W + x] * k[1] + s[o[2] * W + x] * k[2] + s[o[3] * W + x] * k[3];
    for (int x = 0; x < W * FH_S; x++) { at(x, FH_S, W, cubic, o, k); d[x] = t[o[0]] * k[0] + t[o[1]] * k[1] + t[o[2]] * k[2] + t[o[3]] * k[3]; }
}
#ifdef __vita__
static void most(const float *s, float *d, int ry, int rx) {
#else
static void most(const float *s, float *d, int ry, int rx, int R) {
#endif
    for (int y = 0; y < R; y++) for (int x = 0; x < W; x++) { float m = 0;
        for (int j = y - ry; j <= y + ry; j++) for (int i = x - rx; i <= x + rx; i++) if (j >= 0 && j < R && i >= 0 && i < W && s[j * W + i] > m) m = s[j * W + i];
        d[y * W + x] = m; }
}
static float clamp(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }
static float cut(float v, float m, float k) { if (m < 60) m = 60; return clamp((v / m - 0.5f) * k + 0.5f, 0, 1); }

uint32_t font_hi(const uint32_t *px, const uint32_t *pal, int w, int h) {
#ifdef __vita__
    static int off = -1;
    if (off < 0) off = getenv("CON_NOFONTHI") != NULL;
    return !off && w == W && h == 144 ? is_font(px, pal) : 0;
#else
    return w == W && h == 144 ? font_version(px, pal, 70) : 0;
#endif
}
#ifdef __vita__
/* the finer texture, W * FH_S wide and 144 * FH_S high; free() it */
uint32_t *font_make(const uint32_t *px, const uint32_t *pal) {
#else
/* the finer texture, W * FH_S wide and height * FH_S high; free() it */
uint32_t *font_make(const uint32_t *px, const uint32_t *pal, int height, int stride) {
    if (stride < 16 || stride > 128 || height < 2 * stride || height > 256) return NULL;
    const int R = 2 * stride;
#endif
    const int S = FH_S, N = W * S, H = R * S / 2; const size_t n = (size_t)N * H;
#ifdef __vita__
    float *p = malloc(sizeof(float) * (W * R * 10 + N * 7)); uint32_t *o = calloc((size_t)N * 144 * S, 4);
#else
    float *p = malloc(sizeof(float) * (W * R * 10 + N * 7)); uint32_t *o = calloc((size_t)N * height * S, 4);
#endif
    if (!p || !o) { free(p); free(o); return NULL; }
    float *P[7], *U[7], *l = p + W * R * 7, *ch = l + W * R, *cm = ch + W * R;                      /* r g b a, most light, most alpha, how much a letter */
    for (int i = 0; i < 7; i++) { P[i] = p + i * W * R; U[i] = p + W * R * 10 + i * N; }
    for (int y = 0; y < R; y++) for (int x = 0; x < W; x++) {
        int from = ((y & 1) * (R / 2) + y / 2) * W + x, i = y * W + x; uint32_t v = pal ? pal[((const uint8_t *)px)[from]] : px[from]; float mx = 0, mn = 255;
        for (int c = 0; c < 4; c++) P[c][i] = (float)(v >> 8 * c & 255);
        for (int c = 0; c < 3; c++) { if (P[c][i] > mx) mx = P[c][i]; if (P[c][i] < mn) mn = P[c][i]; }
        l[i] = mx; ch[i] = mx - mn;
    }
#ifdef __vita__
    most(l, P[4], 2, 1); most(P[3], P[5], 2, 1); most(l, P[6], 5, 3); most(ch, cm, 5, 4);
#else
    most(l, P[4], 2, 1, R); most(P[3], P[5], 2, 1, R); most(l, P[6], 5, 3, R); most(ch, cm, 5, 4, R);
#endif
    for (int i = 0; i < W * R; i++) P[6][i] = P[6][i] > 150 && cm[i] < 24;
    for (int y = 0; y < H; y++) {
#ifdef __vita__
        for (int i = 0; i < 7; i++) uprow(P[i], U[i], y, i < 4);
#else
        for (int i = 0; i < 7; i++) uprow(P[i], U[i], y, i < 4, R);
#endif
        for (int i = 0; i < N; i++) {
            float r = clamp(U[0][i], 0, 255), g = clamp(U[1][i], 0, 255), b = clamp(U[2][i], 0, 255), a = clamp(U[3][i], 0, 128), q = U[6][i];
            float L = r > g ? r : g; if (b > L) L = b;
            float c = cut(L, U[4][i], FH_K), v = c * U[4][i], e = 128 * cut(a, U[5][i], FH_K * 0.8f); if (e < 128 * c) e = 128 * c;
            r += (v - r) * q; g += (v - g) * q; b += (v - b) * q; a += (e - a) * q;
            o[(size_t)y * N + i] = (uint32_t)(r + 0.5f) | (uint32_t)(g + 0.5f) << 8 | (uint32_t)(b + 0.5f) << 16 | (uint32_t)(a + 0.5f) << 24;
        }
    }
    memcpy(o + n, o, n * 4); free(p); return o;
}

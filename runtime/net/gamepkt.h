/* Is a packet of the game's own well formed? The game's receivers believe every count in a packet; this goes over the same bytes the same way without
   writing anything, and says no where the game would run past a buffer, loop for ever or use a player that does not exist.
   What a packet may do to memory is limited anyway: the game's code only reaches the PS2's 32 MB. This keeps a bad packet from crashing or hanging a game. */
#ifndef GAMEPKT_H
#define GAMEPKT_H
#include <stdint.h>
#include <string.h>
typedef struct { int nplay, from; uint32_t going, left; int32_t mine; const uint32_t *hand; } GpCtx;      /* going: players being taken out, a bit each; mine: this console's own last step; left: bytes of a hero or world still to come from this machine; hand: the game's 16 message handlers */
static inline uint32_t gp16(const uint8_t *p) { return p[0] | p[1] << 8; }
static inline uint32_t gp32(const uint8_t *p) { return gp16(p) | gp16(p + 2) << 16; }
typedef struct { const uint8_t *p; int pos, end, bad; } GpBits;                     /* 16-bit words, highest bit first */
static uint32_t gpb(GpBits *b, int n) { uint32_t v = 0; if (b->pos + n > b->end) { b->bad = 1; return 0; } while (n--) { v = v << 1 | (gp16(b->p + (b->pos >> 4) * 2) >> (15 - (b->pos & 15)) & 1); b->pos++; } return v; }
static int gp_stick(GpBits *b, int total) {                                      /* analDecompress: one stick axis */
    uint8_t v[256]; int i = 0, run = 0, any = 0; if (total <= 0) return 1;
    do {
        if (run) { run++; v[i] = (uint8_t)gpb(b, 1); if (v[i++]) any = 1; if (b->bad) return 0; if (run != 6) continue; run = any; any = 0; continue; }
        int n = (int)gpb(b, 5); if (b->bad || i + n > total) return 0; memset(v + i, 0, n); i += n; if (i == total) break; if (n == 31) continue;
        v[i++] = 1; run = 1; any = 0;
    } while (i < total);
    for (i = 0; i < total && !v[i]; i++) ;
    if (i == total) return 1; gpb(b, 1);
    while (i < total) { int n = (int)gpb(b, 3); if (b->bad) return 0; while (n--) { if (i >= total) return 0; for (i++; i < total && !v[i]; i++) ; } }
    return 1;
}
static int gp_steps(GpBits *b, int total) {                                       /* the buttons, sticks and sums of `total` steps */
    int i = 0, n; gpb(b, 16);
    for (;;) { n = (int)gpb(b, 5); if (b->bad || (i += n) > total) return 0; if (i == total) break; if (n != 31) gpb(b, 4); }
    for (int k = 0; k < 4; k++) if (!gp_stick(b, total)) return 0;
    for (i = 0; i < total;) { n = (int)gpb(b, 5); if (b->bad || (i += n) > total) return 0; if (i == total) break; if (n == 31) continue; gpb(b, gpb(b, 1) ? 9 : 16); i++; }
    gpb(b, 1);
    for (i = 0;;) { n = (int)gpb(b, 5); if (b->bad || (i += n) > total) return 0; if (i == total) break; }
    return gpb(b, 16) == 0xa5a5 && !b->bad;                                       /* the sender's end mark */
}
static int gp_ptr(const uint8_t *p) { uint32_t a = gp32(p); return a >= 0x100000 && a < 0x2000000 && !(a & 3); }
static int gp_msg(const GpCtx *g, int type, const uint8_t *m, int n) {
#define PL(o) (n > (o) && m[o] < g->nplay)
    if (type >= 16 || !g->hand[type] || n < 1) return 0;
    switch (g->hand[type]) {
    case 0x18e470: case 0x1c8070: case 0x2cd130: return 1;                        /* film seen, waiting, headsets: nothing to go wrong */
    case 0x1ac6c8: switch (m[0]) {                                               /* bags and equipment */
        case 1: case 2: return n >= 8 && gp16(m + 2) < (unsigned)g->nplay && gp_ptr(m + 4);
        case 0: return n >= 13 && PL(1) && (int32_t)gp32(m + 4) >= -1 && (int32_t)gp32(m + 4) < 256;
        case 10: return 1; default: return m[0] < 10 && PL(1); }
    case 0x1b2028: if (m[0] > 1) return 1; return m[0] ? n >= 8 && PL(1) : n >= 13 && PL(1) && gp32(m + 4) < 256;      /* shop */
    case 0x1c1cc8: switch (m[0]) {                                               /* screen */
        case 0: case 1: case 2: return PL(1);
        case 4: return n >= 8 && gp_ptr(m + 4);
        case 5: return PL(1) && (g->from == 0 || m[1] == g->from);               /* "player left": only about oneself, or from the host */
        case 6: return g->from == 0 && n > 1 && n <= 72 && memchr(m + 1, 0, n - 1);              /* everybody to a level: the developers' menu; the host at most */
        default: return 1; }
    case 0x1d1c80: if (m[0]) return m[0] < 5; { int l = n > 1 ? m[1] : 255, o = (2 + l + 3) & ~3; return l <= 100 && n >= o + 8 && gp_ptr(m + o); }      /* talking to somebody */
    case 0x2ca8d0: return n >= 4 && n <= 126 && m[2] < g->nplay;                  /* chat */
    }
    return 0;
#undef PL
}
static int gp_launch(const GpCtx *g, const uint8_t *p, int n) {                      /* netDoNewLaunch: heroes and the world go round */
    if (n < 16) return 0; uint32_t t = gp32(p + 4), a = gp32(p + 8);
    if (gp32(p) != (uint32_t)g->from || t > 8) return 0;
    if (t == 2) return a == 41 || a == 23984 || (g->from == 0 && a > 0 && a <= 0xb29c8);       /* a new hero, one of the memory card; the host's world */
    if (t == 4) return (uint32_t)(n - 12) <= g->left || !g->left;
    return 1;
}
/* 1: right; 0: wrong; 2: not now (about taking out a player: only the host may begin that) */
static int gp_ok(const GpCtx *g, const uint8_t *p, int n) {
    if (n < 4 || n > 1400) return 0; uint32_t id = gp32(p);
    if (id < 9) return gp_launch(g, p, n);
    if (id == 0xbd43) return 1;
    if (id == 0xbd41) return n < 8 ? 0 : g->from && gp32(p + 4) & ~g->going & 15 ? 2 : 1;
    if (id != 0xbd42 && id != 0xbd3f) return 0;                                  /* 0xbd44 and on: headset sound, not used here */
    if (n < 16 || p[8] >= g->nplay) return 0;
    if (p[8] != g->from && !(g->going >> p[8] & 1)) return id == 0xbd42 ? 2 : 0;      /* for others one speaks only when they are being taken out: their last steps */
    { int32_t st = (int32_t)gp32(p + 4), d = (int32_t)((uint32_t)st - (uint32_t)g->mine); if (d < -250 || d > 250) return 2;
      if (id == 0xbd3f && d + (int8_t)p[11] > 1) return 0;                          /* has seen steps of ours that do not exist: we would never send them again */
      if (id == 0xbd42 && p[9] >= g->nplay) return 2; }
    if (!p[10]) return 1;                                                           /* no steps: the game does not look at the rest */
    uint8_t b[1400 + 8]; memcpy(b, p, n); memset(b + n, 0, 8);
    int total = p[10], o = 12;
    if (id == 0xbd42) o += total * 12;
    else { GpBits r = { b + 12, 0, (n - 12) * 8, 0 }; if (!gp_steps(&r, total)) return 0; o += (r.pos + 7) >> 3; }
    o = (o + 3) & ~3; if (o + 4 > n) return 0;
    uint32_t w = gp32(b + o); o += 4; if (w == 0xbd40) { if (o + 12 > n) return 0; o += 12; }
    while (o != n) {
        if (o + 2 > n) return 0; int l = b[o + 1]; o += 2; if (o + l > n) return 0;
        for (int k = 0; k < l;) { if (k + 2 > l || k + 2 + b[o + k + 1] > l || !gp_msg(g, b[o + k], b + o + k + 2, b[o + k + 1])) return 0; k += 2 + b[o + k + 1]; }
        o += l;
    }
    return 1;
}
#endif

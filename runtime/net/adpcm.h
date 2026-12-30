/* IMA ADPCM, 4 bits a sample. A packet stands alone: predictor (2), step index (1), 512 samples (256): 32 ms at 16 kHz */
#ifndef ADPCM_H
#define ADPCM_H
#include <stdint.h>
#define AD_N 512
#define AD_LEN (3 + AD_N / 2)
static const int16_t ad_step[89] = {7,8,9,10,11,12,13,14,16,17,19,21,23,25,28,31,34,37,41,45,50,55,60,66,73,80,88,97,107,118,130,143,157,173,190,209,230,253,279,307,337,371,408,449,494,544,598,658,724,796,876,963,1060,1166,1282,1411,1552,1707,1878,2066,2272,2499,2749,3024,3327,3660,4026,4428,4871,5358,5894,6484,7132,7845,8630,9493,10442,11487,12635,13899,15289,16818,18500,20350,22385,24623,27086,29794,32767};
static const int8_t ad_idx[8] = {-1, -1, -1, -1, 2, 4, 6, 8};
static int ad_go(int *p, int *i, int n) { int s = ad_step[*i], d = s >> 3; if (n & 4) d += s; if (n & 2) d += s >> 1; if (n & 1) d += s >> 2; *p += n & 8 ? -d : d; if (*p > 32767) *p = 32767; if (*p < -32768) *p = -32768; *i += ad_idx[n & 7]; if (*i < 0) *i = 0; if (*i > 88) *i = 88; return *p; }
static void ad_enc(int st[2], const int16_t *x, uint8_t *o) {
    o[0] = st[0]; o[1] = st[0] >> 8; o[2] = st[1];
    for (int k = 0; k < AD_N; k++) { int d = x[k] - st[0], n = 0, s = ad_step[st[1]]; if (d < 0) { n = 8; d = -d; } if (d >= s) { n |= 4; d -= s; } if (d >= s >> 1) { n |= 2; d -= s >> 1; } if (d >= s >> 2) n |= 1; ad_go(&st[0], &st[1], n); if (k & 1) o[3 + k / 2] |= n << 4; else o[3 + k / 2] = n; }
}
static int ad_dec(const uint8_t *b, int n, int16_t *o) {
    if (n != AD_LEN || b[2] > 88) return -1;
    int p = (int16_t)(b[0] | b[1] << 8), i = b[2]; for (int k = 0; k < AD_N; k++) o[k] = ad_go(&p, &i, b[3 + k / 2] >> (k & 1) * 4 & 15);
    return 0;
}
/* what arrived from one player, waiting to be played: starts with three packets in hand, a missing one is silence */
typedef struct { int16_t b[8 * AD_N]; unsigned w, r; uint16_t seq; int on; } AdBuf;
static void ad_put(AdBuf *a, uint16_t seq, const int16_t *x) {
    int d = (int16_t)(seq - a->seq); if (a->w != a->r && d <= 0 && d > -50) return;                       /* late */
    int miss = a->w != a->r && d > 1 && d <= 4 ? d - 1 : 0; a->seq = seq;
    for (int m = 0; m <= miss; m++) { if (a->w - a->r > 7 * AD_N) a->r += AD_N; for (int k = 0; k < AD_N; k++) a->b[(a->w + k) % (8 * AD_N)] = m < miss ? 0 : x[k]; a->w += AD_N; }
}
static int ad_get(AdBuf *a, int *mix, int n) { if (!a->on && a->w - a->r >= 3 * AD_N) a->on = 1; if (!a->on) return 0; if (a->w - a->r < (unsigned)n) { a->on = 0; a->r = a->w; return 0; } for (int k = 0; k < n; k++) mix[k] += a->b[(a->r + k) % (8 * AD_N)]; a->r += n; return 1; }
#endif

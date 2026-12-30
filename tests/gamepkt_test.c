/* Throws made-up and damaged packets at runtime/net/gamepkt.h: it must never read outside, never hang.  gcc -O2 -fsanitize=undefined ... && run */
#include <stdio.h>
#include <stdlib.h>
#include "../runtime/net/gamepkt.h"
static unsigned long long s = 88172645463325252ull; static unsigned rn(void) { s ^= s << 13; s ^= s >> 7; s ^= s << 17; return (unsigned)(s >> 11); }
static uint8_t w[2048]; static int wp; static void put(uint32_t v, int n) { while (n--) { if (v >> n & 1) w[(wp >> 4) * 2 + (wp & 15 ? !((wp & 15) >> 3) : 1)] |= 1 << (7 - (wp & 7)); wp++; } }
int main(void) {
    uint32_t h[16] = {0x18e470, 0x2cd130, 0x1d1c80, 0x1c1cc8, 0x1c8070, 0x1ac6c8, 0x2ca8d0, 0x1b2028}; GpCtx g = {4, 1, 0, 700, 9, h}; int ok = 0, all = 0;
    /* a right one: one step, no buttons, still sticks, one chat line */
    uint8_t *p = malloc(1400); memset(p, 0, 1400); p[0] = 0x3f; p[1] = 0xbd; p[4] = 9; p[8] = 1; p[10] = 1;
    put(0, 16); put(1, 5); for (int k = 0; k < 4; k++) put(1, 5); put(1, 5); put(0, 1); put(1, 5); put(0xa5a5, 16); memcpy(p + 12, w, 60); int n = 12 + ((wp + 7) >> 3); n = (n + 3) & ~3; memset(p + n, 255, 4); n += 4;
    uint8_t m[] = {0, 7, 6, 5, 1, 1, 2, 'a', 0}; memcpy(p + n, m, 9); n += 9;
    if (!gp_ok(&g, p, n)) { puts("FAIL: a right packet is refused"); return 1; }
    p[11] = 5; if (1 == gp_ok(&g, p, n) == 1) { puts("FAIL: steps that do not exist"); return 1; } p[11] = 0;
    p[8] = 2; if (1 == gp_ok(&g, p, n)) { puts("FAIL: speaks for another"); return 1; } p[8] = 1;
    p[n - 9 + 2] = 9; if (1 == gp_ok(&g, p, n)) { puts("FAIL: unknown message"); return 1; } p[n - 9 + 2] = 6;
    for (int cut = 1; cut < 9; cut++) if (1 == gp_ok(&g, p, n - cut) && cut != 9) { printf("FAIL: cut by %d\n", cut); return 1; }
    for (int i = 0; i < 20000000; i++) { int k = i & 1 ? n : 4 + rn() % 300; uint8_t *q = malloc(k); if (i & 1) { memcpy(q, p, k); for (int j = 1 + rn() % 4; j--;) q[4 + rn() % (k - 4)] = rn(); }
        else { for (int j = 0; j < k; j++) q[j] = rn() & (rn() & 1 ? 255 : 15); uint32_t id[] = {0xbd3f, 0xbd42, 0xbd41, 2, 4}; uint32_t v = id[rn() % 5]; memcpy(q, &v, 4); if (k > 8) q[8] = 1; }
        g.from = rn() % 4; ok += gp_ok(&g, q, k) == 1; all++; free(q); }
    printf("OK: %d packets, %d let through\n", all, ok); return 0;
}

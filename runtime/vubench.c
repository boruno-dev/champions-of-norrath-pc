/* CON_VUBENCH=file: replay benchmark of the costliest VU1 programs (0210 / 0220 / 0230 of image 768edc5a61221fd9).
 * The file comes from CON_VUREC. Each record is restored (state and data memory, not timed), then one program is run
 * and timed alone. Variant "live" is the game's own translated function; the others come from out/vub_gen.inc
 * (tools/bench/vub_make.py): copies of the translated code built with other helper macros or translator flags.
 * Exact variants give the live hash; ablations don't. CON_VUBENCH_REPS: passes over the records (default 5). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "kernel.h"
#include "vu.h"
#include "vu_gen.h"

uint64_t prof_clock(void);
extern int vub_on; extern unsigned long long vub_kicks;
typedef struct { const char *name; VuFn f210, f220, f230; } VbVar;
extern const VbVar vub_vars[]; extern const int vub_nvars;

static uint32_t fnv(uint32_t h, const void *p, size_t n) { const uint8_t *b = p; for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 16777619u; return h; }

void vu_bench(const char *path) {
    FILE *f = fopen(path, "rb"); if (!f) { fprintf(stderr, "[vubench] no %s\n", path); return; }
    uint32_t hd[2]; if (fread(hd, 4, 2, f) != 2 || hd[0] != 0x56554231u || hd[1] != sizeof(VU)) { fprintf(stderr, "[vubench] bad file\n"); return; }
    if (fread(hw_vu1_code, 1, 0x4000, f) != 0x4000) return;
    int cap = 4096, n = 0; uint32_t *pcs = malloc(cap * 4); VU *vs = malloc(cap * sizeof(VU)); uint8_t *mems = malloc((size_t)cap * 0x4000);
    while (n < cap && fread(&pcs[n], 4, 1, f) == 1 && fread(&vs[n], sizeof(VU), 1, f) == 1 && fread(mems + (size_t)n * 0x4000, 1, 0x4000, f) == 0x4000) n++;
    fclose(f);
    int reps = getenv("CON_VUBENCH_REPS") ? atoi(getenv("CON_VUBENCH_REPS")) : 5;
    VuFn live[3] = {0};
    for (int i = 0; i < vu1_nprogs; i++) if (vu1_progs[i].hash == 0x768edc5a61221fd9ull) {
        if (vu1_progs[i].pc == 0x210) live[0] = vu1_progs[i].fn; if (vu1_progs[i].pc == 0x220) live[1] = vu1_progs[i].fn; if (vu1_progs[i].pc == 0x230) live[2] = vu1_progs[i].fn; }
    int cnt[3] = {0}; for (int r = 0; r < n; r++) cnt[pcs[r] == 0x210 ? 0 : pcs[r] == 0x220 ? 1 : 2]++;
    fprintf(stderr, "[vubench] %d records (0210 %d, 0220 %d, 0230 %d), %d passes\n", n, cnt[0], cnt[1], cnt[2], reps);
    static VU v; static uint8_t mem[0x4000] __attribute__((aligned(16)));
    uint32_t ref = 0;
    vub_on = 1;
    for (int kk = -1; kk <= vub_nvars; kk++) {
        int k = kk == vub_nvars ? -1 : kk;               /* live first (the reference hash) and again last (warm) */
        VuFn fn[3]; const char *nm = k < 0 ? "live" : vub_vars[k].name;
        if (k < 0) memcpy(fn, live, sizeof fn); else { fn[0] = vub_vars[k].f210; fn[1] = vub_vars[k].f220; fn[2] = vub_vars[k].f230; }
        uint64_t ns[3] = {~0ull, ~0ull, ~0ull}; uint32_t h = 2166136261u;
        for (int rep = -1; rep < reps; rep++) {          /* pass -1: untimed warm-up (Vita3K compiles code on first use); then the best pass */
            uint64_t pn[3] = {0};
            for (int r = 0; r < n; r++) {
                int w = pcs[r] == 0x210 ? 0 : pcs[r] == 0x220 ? 1 : 2;
                v = vs[r]; v.mem = mem; v.code = hw_vu1_code; memcpy(mem, mems + (size_t)r * 0x4000, 0x4000);
                vub_kicks = 0;
                uint64_t t0 = prof_clock(); fn[w](&v); pn[w] += prof_clock() - t0;
                if (rep == 0) { h = fnv(h, v.vf, sizeof v.vf); h = fnv(h, &v.acc, sizeof v.acc); h = fnv(h, v.vi, sizeof v.vi);
                    h = fnv(h, &v.clip, 4); h = fnv(h, mem, 0x4000); h = fnv(h, &vub_kicks, 8); }
            }
            if (rep >= 0) for (int w = 0; w < 3; w++) if (pn[w] < ns[w]) ns[w] = pn[w];
        }
        if (kk < 0) ref = h;
        fprintf(stderr, "[vubench] %-28s 0210 %6.2f us  0220 %6.2f us  0230 %6.2f us  total %7.1f ms  %s\n", nm,
                ns[0] / 1e3 / (cnt[0] ? cnt[0] : 1), ns[1] / 1e3 / (cnt[1] ? cnt[1] : 1), ns[2] / 1e3 / (cnt[2] ? cnt[2] : 1),
                (ns[0] + ns[1] + ns[2]) / 1e6, h == ref ? "exact" : "DIFFERS");
    }
    vub_on = 0;
}

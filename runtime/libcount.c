/* LIBCOUNT build only (cmake -DLIBCOUNT=ON links with --wrap for these): counts calls to small library routines
   by caller address, to find the ones on hot paths. The watchdog prints the top callers every 5 s as offsets from
   ee_samp_report (map them with nm on the ELF). Without the wrap flags nothing here is used. */
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <time.h>
#define LC_N 4096
static uintptr_t lc_pc[LC_N]; static uint32_t lc_n[LC_N]; static uint8_t lc_k[LC_N];
static const char *lc_name[] = {"memcpy", "memset", "memmove", "idivmod", "uidivmod", "idiv", "uidiv", "uldivmod", "ldivmod", "clock_gettime", "k_now_ns"};
static inline void lc_hit(uintptr_t pc, int k) {
    uint32_t h = (uint32_t)(pc * 2654435761u) >> 20;
    for (int i = 0; i < 16; i++, h = (h + 1) & (LC_N - 1)) {
        if (lc_pc[h] == pc) { lc_n[h]++; return; }
        if (!lc_pc[h]) { lc_pc[h] = pc; lc_k[h] = (uint8_t)k; lc_n[h] = 1; return; }
    }
}
#ifdef LIBCOUNT_WRAP
#define RA ((uintptr_t)__builtin_return_address(0))
void *__real_memcpy(void *, const void *, size_t); void *__wrap_memcpy(void *d, const void *s, size_t n) { lc_hit(RA, 0); return __real_memcpy(d, s, n); }
void *__real_memset(void *, int, size_t); void *__wrap_memset(void *d, int c, size_t n) { lc_hit(RA, 1); return __real_memset(d, c, n); }
void *__real_memmove(void *, const void *, size_t); void *__wrap_memmove(void *d, const void *s, size_t n) { lc_hit(RA, 2); return __real_memmove(d, s, n); }
/* the EABI divide helpers return {quotient, remainder} in r0:r1, as a 64-bit return does */
uint64_t __real___aeabi_idivmod(int, int); uint64_t __wrap___aeabi_idivmod(int a, int b) { lc_hit(RA, 3); return __real___aeabi_idivmod(a, b); }
uint64_t __real___aeabi_uidivmod(unsigned, unsigned); uint64_t __wrap___aeabi_uidivmod(unsigned a, unsigned b) { lc_hit(RA, 4); return __real___aeabi_uidivmod(a, b); }
int __real___aeabi_idiv(int, int); int __wrap___aeabi_idiv(int a, int b) { lc_hit(RA, 5); return __real___aeabi_idiv(a, b); }
unsigned __real___aeabi_uidiv(unsigned, unsigned); unsigned __wrap___aeabi_uidiv(unsigned a, unsigned b) { lc_hit(RA, 6); return __real___aeabi_uidiv(a, b); }
int __real_clock_gettime(clockid_t, struct timespec *); int __wrap_clock_gettime(clockid_t c, struct timespec *t) { lc_hit(RA, 9); return __real_clock_gettime(c, t); }
#endif
void ee_samp_report(void);
void libcount_report(void) {

    uint32_t tot[11] = {0};
    for (int i = 0; i < LC_N; i++) if (lc_pc[i]) tot[lc_k[i]] += lc_n[i];
    { uint32_t a = 0; for (int k = 0; k < 11; k++) a += tot[k]; if (!a) return; }
    fprintf(stderr, "  [libcount] calls in 5 s:"); for (int k = 0; k < 11; k++) if (tot[k]) fprintf(stderr, " %s %u;", lc_name[k], tot[k]);
    fprintf(stderr, "\n  [libcount] top callers (offset from ee_samp_report):");
    for (int n = 0; n < 30; n++) { int b = -1; for (int i = 0; i < LC_N; i++) if (lc_n[i] && (b < 0 || lc_n[i] > lc_n[b])) b = i;
        if (b < 0) break; fprintf(stderr, " %s@%+ld %u;", lc_name[lc_k[b]], (long)(lc_pc[b] - (uintptr_t)ee_samp_report), lc_n[b]); lc_n[b] = 0; }
    fprintf(stderr, "\n");
    memset(lc_n, 0, sizeof lc_n);
}

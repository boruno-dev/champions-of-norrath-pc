/* Runtime entry: ELF loading, function lookup for indirect calls, and catch-alls. */
#include <stdio.h>
#include <stdlib.h>
#ifdef _WIN32
#include <windows.h>
#endif
#include "kernel.h"
#include "gs.h"
#ifdef EE_FCOUNT
unsigned long long ee_fc_over, ee_fc_den, ee_fc_opinf, ee_fc_opden, ee_fc_ops, ee_fc_opnan; uint32_t ee_fc_nanfn, ee_fc_overfn;   /* ee.h: the float clamp study */
#endif
#include "vu.h"

uint32_t ee_prof[65536];

/* text at an EE address, if it looks like ASCII or UTF-16 text */
static int ee_text(R5900 *c, uint32_t a, char *out, int n) {
    if ((a & 0x1fffffff) < 0x100000) return 0;        /* coordinates and flags, not strings: below the game's image */
    uint8_t *p = ee_ptr(c, a);
    if (!p || !ee_ptr(c, a + 64)) return 0;
    int wide = p[0] >= 0x20 && p[0] < 0x7f && p[1] == 0 && p[2] >= 0x20 && p[3] == 0;
    int i = 0, k = 0;
    for (; k < n - 1; i += wide ? 2 : 1) {
        uint8_t ch = p[i];
        if (!ch || (wide && p[i + 1])) break;
        if (ch < 0x20 && ch != '\n') return 0;
        if (ch >= 0x7f) { if (!wide) return 0; ch = '?'; }
        out[k++] = ch == '\n' ? '|' : (char)ch;
    }
    out[k] = 0;
    return k >= 3;
}

/* recent text printed by the game (for the input script's waittext) */
#define TXT_N 64
static struct { char s[96]; unsigned long long frame; } txt_ring[TXT_N];
static int txt_pos;
extern unsigned long long hw_frames;
void ee_text_dump(void) {
    for (int i = 0; i < TXT_N; i++) if (txt_ring[i].s[0]) fprintf(stderr, "  ring %llu \"%s\"\n", txt_ring[i].frame, txt_ring[i].s);
}
int ee_text_seen(const char *sub, unsigned long long since) {
    for (int i = 0; i < TXT_N; i++) if (txt_ring[i].frame >= since && txt_ring[i].s[0] && strstr(txt_ring[i].s, sub)) return 1;
    return 0;
}
void ee_trace(R5900 *c, int idx) {
    static uint32_t calls[65536];
    static int verbose = -1;
    if (verbose < 0) verbose = getenv("CON_TRACE") != NULL;
    for (int r = 4; r < 8; r++) {
        char s[96];
        if (ee_text(c, (uint32_t)c->r[r], s, sizeof s)) {
            int dup = 0;
            for (int i = 0; i < TXT_N; i++) if (!strcmp(txt_ring[i].s, s)) { txt_ring[i].frame = hw_frames; dup = 1; break; }
            if (!dup) { snprintf(txt_ring[txt_pos].s, sizeof txt_ring[0].s, "%s", s); txt_ring[txt_pos].frame = hw_frames; txt_pos = (txt_pos + 1) % TXT_N; }
            break;
        }
    }
    if (!verbose) return;
    uint32_t n = ++calls[idx];
    if (n > 20 && n % 600) return;
    fprintf(stderr, "[trace] %s #%u(", ee_func_table[idx].name, n);
    for (int r = 4; r < 8; r++) {
        char s[96];
        uint32_t v = (uint32_t)c->r[r];
        if (ee_text(c, v, s, sizeof s)) fprintf(stderr, "%s\"%s\"", r > 4 ? ", " : "", s);
        else fprintf(stderr, "%s%x", r > 4 ? ", " : "", v);
    }
    fprintf(stderr, ") ra=%08x\n", (uint32_t)c->r[31]);
}

/* ---------------- function lookup ---------------- */
static const EEFunc *ee_find(uint32_t addr) {
    int lo = 0, hi = ee_func_count - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (ee_func_table[mid].addr == addr) return &ee_func_table[mid];
        if (ee_func_table[mid].addr < addr) lo = mid + 1; else hi = mid - 1;
    }
    return 0;
}

void ee_call(R5900 *c, uint32_t addr) {
    const EEFunc *f = ee_find(addr);
    if (!f) {
        fprintf(stderr, "[ee] call to 0x%08x: no function there (ra=0x%08x) - stopping\n", addr, (uint32_t)c->r[31]);
        exit(2);
    }
    f->fn(c);
}

/* name of the function containing addr (nearest entry at or below it) */
const char *ee_func_name(uint32_t addr, uint32_t *start) {
    int lo = 0, hi = ee_func_count - 1, best = -1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (ee_func_table[mid].addr <= addr) { best = mid; lo = mid + 1; } else hi = mid - 1;
    }
    if (best < 0) return 0;
    *start = ee_func_table[best].addr;
    return ee_func_table[best].name;
}

void ee_break(R5900 *c) { fprintf(stderr, "[ee] break at %08x (ra=%08x)\n", c->pc, (uint32_t)c->r[31]); }
void ee_unimpl(R5900 *c, uint32_t addr, uint32_t word) {
    fprintf(stderr, "[ee] unimplemented instruction %08x at %08x (ra=%08x)\n", word, addr, (uint32_t)c->r[31]);
}

void vu0_vcallms(R5900 *c, int dest, int ft, int fs, int fd, int bc, int fsf, int ftf, int imm) {
    (void)dest; (void)ft; (void)fs; (void)fd; (void)bc; (void)fsf; (void)ftf;
    vu0_run_ee(c, (uint32_t)imm * 8);
}
void vu0_vcallmsr(R5900 *c, int dest, int ft, int fs, int fd, int bc, int fsf, int ftf, int imm) {
    (void)dest; (void)ft; (void)fs; (void)fd; (void)bc; (void)fsf; (void)ftf; (void)imm;
    vu0_run_ee(c, (c->vcmsar0 & 0xffff) * 8);
}
void dj_drain(void);
void vu1_cmsar1(uint32_t v) { dj_drain(); vu_run(&vu1, (v & 0xffff) * 8); }

/* ---------------- ELF loading and entry ---------------- */
static uint32_t rd32le(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint16_t rd16le(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }

/* the 32 MB of main RAM: on a 4 KB boundary, with 64 KB of slack at both ends (a base register inside RAM may be used with a
   16-bit offset without another check: ee.h, game code through host pointers) */
#ifdef __vita__
/* The log: lines go to memory, a thread of the lowest priority writes them to the card four times a second. Each fprintf used to be a
   write of its own by whoever printed: a report every 5 s is 60 lines, it took 4 - 7 s on the Vita and held up threads that
   had a line to print (22 Dec: the longest gap between frames was 100 - 600 ms in every window). CON_LOGSYNC=1: as before. */
#include <pthread.h>
#include <unistd.h>
#include <psp2/kernel/threadmgr.h>
static char lg_buf[2][256 << 10]; static size_t lg_n[2]; static int lg_i, lg_lost; static pthread_mutex_t lg_m = PTHREAD_MUTEX_INITIALIZER, lg_wm = PTHREAD_MUTEX_INITIALIZER; static int lg_fd = -1;
static _ssize_t lg_write(struct _reent *r, void *ck, const char *p, _READ_WRITE_BUFSIZE_TYPE n) {
    (void)r; (void)ck; pthread_mutex_lock(&lg_m);
    if (lg_n[lg_i] + (size_t)n <= sizeof lg_buf[0]) { memcpy(lg_buf[lg_i] + lg_n[lg_i], p, (size_t)n); lg_n[lg_i] += (size_t)n; } else lg_lost++;
    pthread_mutex_unlock(&lg_m); return (_ssize_t)n;
}
static void lg_flush(void) {
    pthread_mutex_lock(&lg_wm);
    pthread_mutex_lock(&lg_m); int k = lg_i; size_t n = lg_n[k]; int lost = lg_lost; lg_i ^= 1; lg_n[lg_i] = 0; lg_lost = 0; pthread_mutex_unlock(&lg_m);
    if (n) write(lg_fd, lg_buf[k], n);
    if (lost) { char t[64]; int m = snprintf(t, sizeof t, "[log] %d pieces lost: buffer full\n", lost); write(lg_fd, t, (size_t)m); }
    pthread_mutex_unlock(&lg_wm);
}
static void *lg_main(void *p) {
    (void)p; extern void k_cpu_reg(int); k_cpu_reg(5); sceKernelChangeThreadPriority(sceKernelGetThreadId(), 190);
    for (;;) { sceKernelDelayThread(250000); lg_flush(); }
    return NULL;
}
static void lg_start(void) {
    lg_fd = fileno(stderr); if (lg_fd < 0) return;
    stderr->_write = lg_write; atexit(lg_flush);
    pthread_t t; pthread_create(&t, NULL, lg_main, NULL); pthread_detach(t);
}
#endif
uint8_t *ee_ram;                                      /* (for the tests that need the game's executable) */
int ee_ram_ext = 1;                                   /* the 8 MB behind the PS2's 32 are there (EE_TOP) */
static uint8_t *ram_new(void) {
#ifdef __vita__                                       /* a block of its own, 1 MB aligned: larger pages, if the system gives them (mem_bench says) */
    extern uint8_t *plat_ram(uint32_t); uint8_t *p = plat_ram(EE_TOP + 0x20000 + 4096);
    if (!p) { ee_ram_ext = 0; if (!(p = plat_ram(0x02000000u + 0x20000 + 4096))) p = calloc(1, 0x02000000u + 0x20000 + 4096); }
#else
    uint8_t *p = calloc(1, EE_TOP + 0x20000 + 4096);
#endif
    if (!p) { fprintf(stderr, "[ee] no memory for main RAM\n"); exit(1); }
    return (uint8_t *)(((uintptr_t)p + 4095) & ~(uintptr_t)4095) + 0x10000;
}
#if defined(_WIN32) || defined(__vita__)
int main(int argc, char **argv) {
#else
int con_main(int argc, char **argv) {                 /* on a thread of its own; main: sdl_main.c */
#endif
    /* usage: conr.exe <SLUS_205.65> <disc image .iso> [verbosity 0-2] */
#ifdef __vita__
    const char *elf = "ux0:data/conr/SLUS_205.65", *isop = "ux0:data/conr/conr.iso";
    k_verbose = 0; { extern void plat_folder(void); plat_folder(); }
    freopen("ux0:data/conr/" CON_LOG, "w", stderr); setvbuf(stderr, 0, _IONBF, 0);
    FILE *ef = fopen("ux0:data/conr/env.txt", "r");   /* no environment on the Vita: KEY=VAL lines */
    for (static char ln[8192]; ef && fgets(ln, sizeof ln, ef);) {
        char *eq = strchr(ln, '='); if (!eq) continue;
        *eq = 0; eq[strcspn(eq + 1, "\r\n") + 1] = 0; setenv(ln, eq + 1, 1);
    }
    if (ef) fclose(ef);
    if (!getenv("CON_LOGSYNC")) lg_start();
#else
    const char *elf = argc > 1 ? argv[1] : "SLUS_205.65";
    const char *isop = argc > 2 ? argv[2] : "conr.iso";
#ifdef _WIN32
    if (argc < 2) {                                   /* started by a double click: everything lies beside the program */
        char d[MAX_PATH]; GetModuleFileNameA(NULL, d, sizeof d); char *b = strrchr(d, '\\'); if (b) *b = 0; SetCurrentDirectoryA(d);
        freopen("log.txt", "w", stderr); setvbuf(stderr, 0, _IONBF, 0);
        if (GetFileAttributesA(elf) == INVALID_FILE_ATTRIBUTES || GetFileAttributesA(isop) == INVALID_FILE_ATTRIBUTES) {
            MessageBoxA(NULL, "Two files of your own copy of the game (USA) have to lie beside this program:\n\nSLUS_205.65\nconr.iso\n\nThe setup guide says how to get them.", "Champions of Norrath", MB_ICONINFORMATION); return 1; }
    }
    if (!getenv("CON_REPLAY")) putenv("CON_REPLAY=1");
#endif
#endif
    if (argc > 3) k_verbose = atoi(argv[3]);
    if (getenv("CON_VERBOSE")) k_verbose = atoi(getenv("CON_VERBOSE"));
    iop_init(isop);
    disp_init();
    if (getenv("CON_VUBENCH")) { extern void vu_bench(const char *); vu_bench(getenv("CON_VUBENCH")); exit(0); }
    if (getenv("CON_STRIPBENCH")) { extern void strip_bench(const char *); strip_bench(getenv("CON_STRIPBENCH")); exit(0); }
    { extern void gs_init(void); gs_init(); }
    { extern void prof_start(void); prof_start(); }
    vu1_init();
#ifdef _WIN32
    timeBeginPeriod(1);                               /* 1 ms sleep granularity for the idle loop */
#endif
    setvbuf(stdout, 0, _IONBF, 0);
    FILE *f = fopen(elf, "rb");
    if (!f) { fprintf(stderr, "cannot open %s\n", elf); return 1; }
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *img = malloc(sz);
    if (fread(img, 1, sz, f) != (size_t)sz) { fprintf(stderr, "read error\n"); return 1; }
    fclose(f);

    R5900 *c = k_init(ram_new(), (uint8_t *)(((uintptr_t)calloc(1, 0x4000 + 64) + 63) & ~(uintptr_t)63), calloc(1, 0x1000));
    ee_ram = c->ram;
#ifdef __vita__
    { extern void mem_bench(const uint8_t *); mem_bench(ee_ram); }
#endif
    uint32_t entry = rd32le(img + 24), phoff = rd32le(img + 28);
    int phnum = rd16le(img + 44), phent = rd16le(img + 42);
    for (int i = 0; i < phnum; i++) {
        const uint8_t *ph = img + phoff + i * phent;
        if (rd32le(ph) != 1) continue;                     /* PT_LOAD */
        uint32_t off = rd32le(ph + 4), va = rd32le(ph + 8), fsz = rd32le(ph + 16), msz = rd32le(ph + 20);
        memcpy(c->ram + (va & 0x01ffffff), img + off, fsz);
        memset(c->ram + (va & 0x01ffffff) + fsz, 0, msz - fsz);
    }
    fprintf(stderr, "[ee] %s loaded, entry %08x\n", elf, entry);
    c->r[29] = 0x01ff0000;   /* provisional stack until SetupThread */
    { extern void ee_samp_start(void); ee_samp_start(); ee_fpu_setup(); }
#ifdef _WIN32
    if (getenv("CON_SAMPLE_EE")) { extern void prof_sample_ee(void); prof_sample_ee(); }   /* CON_SAMPLE on the main EE thread */
#endif
    ee_call(c, entry);
    fprintf(stderr, "[ee] main thread returned from the entry point (v0=%llx)\n", (unsigned long long)c->r[2]);
    return 0;
}

/* the out-of-line half of ee_rdN / ee_wrN / ee_rd128 / ee_wr128 (ee.h): addresses outside main RAM's first mirror */
uint64_t ee_rd_slow(R5900 *c, uint32_t a, int size) {
    uint8_t *p = ee_ptr(c, a);
    if (!p) return ee_hw_read(c, a, size);
    switch (size) { case 1: return *p; case 2: { uint16_t v; memcpy(&v, p, 2); return v; } case 4: { uint32_t v; memcpy(&v, p, 4); return v; }
                    default: { uint64_t v; memcpy(&v, p, 8); return v; } }
}
uint64_t ee_hw_read_np(R5900 *c, uint32_t a, int size);
/* ee.h, game code through host pointers: the host address for a base register outside main RAM (0: hardware or nothing there) */
__attribute__((noinline, const)) uint8_t *ee_xl(const R5900 *c, uint32_t a) { return ee_ptr((R5900 *)c, a); }
EE_OUT(EE_OUT_IMPL)
/* unaligned pairs outside main RAM (ee.h ee_ldu...): the two halves as the PS2 does them */
uint64_t ee_ldu_slow(R5900 *c, uint32_t a) { return ee_ldr_v(c, ee_ldl_v(c, 0, a + 7), a); }
void ee_sdu_slow(R5900 *c, uint32_t a, uint64_t v) { ee_sdl_v(c, v, a + 7); ee_sdr_v(c, v, a); }
uint32_t ee_lwu_slow(R5900 *c, uint32_t a) { return (uint32_t)ee_lwr_v(c, ee_lwl_v(c, 0, a + 3), a); }
void ee_swu_slow(R5900 *c, uint32_t a, uint32_t v) { ee_swl_v(c, v, a + 3); ee_swr_v(c, v, a); }
uint64_t ee_rd_slow_np(R5900 *c, uint32_t a, int size) {        /* ee.h: as ee_rd_slow, without the interrupt poll */
    uint8_t *p = ee_ptr(c, a);
    if (!p) return ee_hw_read_np(c, a, size);
    switch (size) { case 1: return *p; case 2: { uint16_t v; memcpy(&v, p, 2); return v; } case 4: { uint32_t v; memcpy(&v, p, 4); return v; }
                    default: { uint64_t v; memcpy(&v, p, 8); return v; } }
}
/* EE_PGW for a store of n <= 16 bytes: a watched page (gif.c) notes the 256-byte part, not the whole page (45,000 stores in 5 s come here through RAM's mirrors) */
int ee_infl_beside(uint32_t a, uint32_t n);
static inline void pgw_n(R5900 *c, uint8_t *p, uint32_t n) {
    size_t o = (size_t)(p - c->ram); if (o >= EE_TOP) return; uint32_t pg = (uint32_t)(o >> 12);
    if (__builtin_expect(ee_watch[pg], 0)) { ee_pg_slow_n((uint32_t)o, n); return; }
    if (__builtin_expect(ee_infl[pg] != 0, 0) && !ee_infl_beside((uint32_t)o, n)) ee_infl_wait(pg); ee_pgw[pg] = ee_gen;
}
void ee_wr_slow(R5900 *c, uint32_t a, uint64_t v, int size) {
    uint8_t *p = ee_ptr(c, a);
    if (!p) { ee_hw_write(c, a, v, size); return; }
    pgw_n(c, p, (uint32_t)size);
    switch (size) { case 1: *p = (uint8_t)v; break; case 2: { uint16_t x = (uint16_t)v; memcpy(p, &x, 2); break; }
                    case 4: { uint32_t x = (uint32_t)v; memcpy(p, &x, 4); break; } default: memcpy(p, &v, 8); }
}
void ee_rd128_slow(R5900 *c, uint32_t a, q128 *v) { uint8_t *p = ee_ptr(c, a); if (p) memcpy(v, p, 16); else ee_hw_read128(c, a, v); }
void ee_wr128_slow(R5900 *c, uint32_t a, const q128 *v) { uint8_t *p = ee_ptr(c, a); if (p) { pgw_n(c, p, 16); memcpy(p, v, 16); } else ee_hw_write128(c, a, v); }

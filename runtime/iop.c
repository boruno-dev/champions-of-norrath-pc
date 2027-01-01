#include <pthread.h>
/* Stand-ins for the IOP side (the PS2's I/O processor and its drivers), replacing the EE libraries that
 * talk to it: SIF RPC and module loading, the disc (sceCd*, read from the ISO image), the file API
 * (sceOpen...), pads, memory cards and the multitap. Each hle_X replaces the game function X (tools/hle.txt).
 * Arguments arrive in a0-a3 (r4-r7), t0-t3 (r8-r11), then the stack; the result goes in v0 (r2). */
#include <stdio.h>
#include <stdlib.h>
#include <ctype.h>
#include <time.h>
#ifdef __vita__
#include <psp2/rtc.h>
#endif
#include "kernel.h"

#define A0 ((uint32_t)c->r[4])
#define A1 ((uint32_t)c->r[5])
#define A2 ((uint32_t)c->r[6])
#define A3 ((uint32_t)c->r[7])
#define T0 ((uint32_t)c->r[8])
#define T1 ((uint32_t)c->r[9])
#define T2 ((uint32_t)c->r[10])
#define T3 ((uint32_t)c->r[11])
#define RET(v) (c->r[2] = (uint64_t)(int64_t)(int32_t)(v))

static void ee_str(R5900 *c, uint32_t a, char *out, int n) {
    int i = 0;
    for (; i < n - 1 && (out[i] = (char)ee_rd8(c, a + i)); i++) {}
    out[i] = 0;
}
static void ee_write(R5900 *c, uint32_t a, const void *src, uint32_t n) {
    const uint8_t *s = src;
    uint8_t *p = ee_ptr(c, a);
    if (p && ee_ptr(c, a + n - 1) == p + n - 1) { for (uint32_t k = 0; k < n; k += 4096) EE_PGW(c, p + k); EE_PGW(c, p + n - 1); memcpy(p, s, n); return; }
    for (uint32_t i = 0; i < n; i++) ee_wr8(c, a + i, s[i]);
}

/* ---------------- IOP memory (target of SIF DMA, IOP heap, sceCdReadIOPm) ---------------- */
#define IOP_RAM_SIZE 0x200000u
static uint8_t iop_ram[IOP_RAM_SIZE];
static uint8_t *iop_ptr(uint32_t a, uint32_t n) {
    a &= 0x1fffff;
    return a + n <= IOP_RAM_SIZE ? iop_ram + a : 0;
}
uint8_t *iop_mem(uint32_t a, uint32_t n) { return iop_ptr(a, n); }
void iop_dma_from_ee(R5900 *c, uint32_t ee_src, uint32_t iop_dst, uint32_t size) {
    uint8_t *d = iop_ptr(iop_dst, size);
    if (!d) return;
    for (uint32_t i = 0; i < size; i++) d[i] = ee_rd8(c, ee_src + i);
}

static void iso_check(uint32_t lsn, const void *buf, uint32_t count) {   /* CON_ISOCHECK: hash reads past 4 GB (debug) */
    static int on = -1, n; if (on < 0) on = getenv("CON_ISOCHECK") != NULL;
    if (!on || n >= 3000) return;
    uint32_t h = 2166136261u; const uint8_t *b = buf; for (uint32_t i = 0; i < count * 2048; i++) h = (h ^ b[i]) * 16777619u;
    fprintf(stderr, "[iso] read lsn %x x%u hash %08x\n", lsn, count, h); n++;
}
/* ---------------- disc image ---------------- */
/* Two handles: 0 for the callers, 1 for the read-ahead thread (no shared file position). */
#ifdef __vita__
/* the image is larger than 4 GB and newlib's off_t is 32-bit here: use the system's 64-bit reads */
#include <psp2/io/fcntl.h>
static SceUID iso_fd[3] = {-1, -1, -1};
static int iso_open_h(int h, const char *p) { iso_fd[h] = sceIoOpen(p, SCE_O_RDONLY, 0); return iso_fd[h] >= 0; }
static int raw_read_(int h, uint32_t lsn, uint32_t count, void *buf) {
    if (iso_fd[h] < 0) return 0;
    return sceIoPread(iso_fd[h], buf, count * 2048, (SceOff)lsn * 2048) == (int)(count * 2048);
}
#else
static FILE *iso_f[3];
static int iso_open_h(int h, const char *p) { iso_f[h] = fopen(p, "rb"); return iso_f[h] != NULL; }
static int raw_read_(int h, uint32_t lsn, uint32_t count, void *buf) {
    FILE *f = iso_f[h];
    if (!f || fseeko64(f, (int64_t)lsn * 2048, SEEK_SET)) return 0;
    return fread(buf, 2048, count, f) == count;
}
#endif
/* (24 Dec) Damaged pieces. A copy of the image on a memory card can go bad in places without a read error: one 32 KB cluster of the Vita's was
   foreign data, and the game hung on the animation in it. isofix.bin, beside the image, holds good copies, used in place of what is read
   there (tools/isofix.py make): "CISOFIX1", how many, their numbers (32 KB pieces), their contents. The image itself is never written.
   CON_ISOSCAN=1: once, at start, the whole image is compared with iso32k.crc (a CRC-32 per piece, tools/isofix.py crc) and the bad pieces
   are listed in isoscan.txt; no scan while that file is there; START: not now */
#define FIX_SZ 32768u
static uint32_t fix_n, *fix_at; static uint8_t *fix_d;
static FILE *iso_side(const char *iso, const char *name, const char *mode) {   /* a file in the image's folder */
    char p[512]; const char *s = strrchr(iso, '/'); snprintf(p, sizeof p, "%.*s%s", s ? (int)(s + 1 - iso) : 0, iso, name); return fopen(p, mode); }
static void fix_load(const char *iso) {
    FILE *f = iso_side(iso, "isofix.bin", "rb"); if (!f) return;
    char m[8]; uint32_t n = 0;
    if (fread(m, 1, 8, f) == 8 && !memcmp(m, "CISOFIX1", 8) && fread(&n, 4, 1, f) == 1 && n && n <= 256 && (fix_at = malloc(4 * n)) && (fix_d = malloc(n * FIX_SZ))
        && fread(fix_at, 4, n, f) == n && fread(fix_d, FIX_SZ, n, f) == n) fix_n = n;
    fclose(f); fprintf(stderr, "[iso] isofix.bin: %u of %u pieces in use\n", fix_n, n);
}
static int raw_read(int h, uint32_t lsn, uint32_t count, void *buf) {
    int ok = raw_read_(h, lsn, count, buf);
    if (!ok) { static int k; if (k++ < 20) fprintf(stderr, "[iso] READ ERROR at lsn %x x%u\n", lsn, count); }
    for (uint32_t i = 0; i < fix_n; i++) { uint32_t a = fix_at[i] * 16, lo = lsn > a ? lsn : a, hi = lsn + count < a + 16 ? lsn + count : a + 16;
        if (lo < hi) memcpy((uint8_t *)buf + (size_t)(lo - lsn) * 2048, fix_d + i * FIX_SZ + (lo - a) * 2048, (hi - lo) * 2048); }
    return ok;
}
static uint32_t crc_piece(const uint8_t *p) {                 /* CRC-32 (zlib's), 8 bytes at a time */
    static uint32_t t[8][256]; if (!t[0][1]) { for (uint32_t i = 0; i < 256; i++) { uint32_t c = i; for (int k = 0; k < 8; k++) c = c >> 1 ^ (c & 1 ? 0xedb88320u : 0); t[0][i] = c; }
        for (int j = 1; j < 8; j++) for (int i = 0; i < 256; i++) t[j][i] = t[j - 1][i] >> 8 ^ t[0][t[j - 1][i] & 255]; }
    uint32_t c = ~0u; for (uint32_t i = 0; i < FIX_SZ; i += 8) { uint32_t a, b; memcpy(&a, p + i, 4); memcpy(&b, p + i + 4, 4); a ^= c;
        c = t[7][a & 255] ^ t[6][a >> 8 & 255] ^ t[5][a >> 16 & 255] ^ t[4][a >> 24] ^ t[3][b & 255] ^ t[2][b >> 8 & 255] ^ t[1][b >> 16 & 255] ^ t[0][b >> 24]; }
    return ~c;
}
static void iso_scan(const char *iso) {
    if (!getenv("CON_ISOSCAN")) return;
    extern uint64_t k_now_ns(void); FILE *f = iso_side(iso, "isoscan.txt", "rb"); if (f) { fclose(f); return; }
    if (!(f = iso_side(iso, "iso32k.crc", "rb"))) { fprintf(stderr, "[isoscan] no iso32k.crc\n"); return; }
    fseek(f, 0, SEEK_END); uint32_t n = (uint32_t)ftell(f) / 4, *t = malloc(4 * n + 4), *bad = malloc(4 * 4096), nb = 0; fseek(f, 0, SEEK_SET); uint8_t *b = malloc(32 * FIX_SZ);
    int go = t && bad && b && n && fread(t, 4, n, f) == n; fclose(f); uint64_t t0 = k_now_ns();
    for (uint32_t p = 0; go && p < n; p += 32) {
        uint32_t k = n - p < 32 ? n - p : 32; int ok = raw_read(0, p * 16, k * 16, b);
        for (uint32_t i = 0; i < k; i++) if ((!ok && !raw_read(0, (p + i) * 16, 16, b + i * FIX_SZ)) || crc_piece(b + i * FIX_SZ) != t[p + i]) {
            int again = raw_read(0, (p + i) * 16, 16, b + i * FIX_SZ) && crc_piece(b + i * FIX_SZ) == t[p + i];       /* right the second time? */
            fprintf(stderr, "[isoscan] piece %u (lsn %x) is bad%s\n", p + i, (p + i) * 16, again ? " only at times" : ""); if (nb < 4096) bad[nb++] = p + i; }
#ifdef __vita__
        { extern int plat_scan(uint32_t, uint32_t, uint32_t); if (!(p & 1023) && plat_scan(p, n, nb)) go = 0; }
#endif
    }
#ifdef __vita__
    { extern int plat_scan(uint32_t, uint32_t, uint32_t); plat_scan(0, 0, 0); }
#endif
    fprintf(stderr, "[isoscan] %s: %u pieces, %u bad, %u s\n", go ? "done" : "stopped", n, nb, (unsigned)((k_now_ns() - t0) / 1000000000u));
    if (go && (f = iso_side(iso, "isoscan.txt", "wb"))) { fprintf(f, "%u pieces checked, %u bad\n", n, nb); for (uint32_t i = 0; i < nb; i++) fprintf(f, "%u\n", bad[i]); fclose(f); }
    free(t); free(bad); free(b);
}
static const char *iso_path_s;
static int iso_open(const char *p) { iso_path_s = p; return iso_open_h(0, p); }

/* (22 Dec) Read-ahead. On the Vita a disc read blocks the calling thread (the EE) on the memory card: ~3 ms a frame in play
   (sceCdReadIOPm / sceCdRead streaming, profile of 22 Dec), which Vita3K's host files hide. A read that continues an earlier
   one starts a stream: a background thread reads the next block, and reads served from blocks are a copy. The image never
   changes, so a block cannot be stale. CON_ISORA=0: off; CON_ISORA_TOGGLE=1: on / off every 40 s ([ra] lines);
   CON_RACHECK=1: every read served from blocks is read again directly and compared. */
#define RA_SLOTS 8
#define RA_MAX 128                                   /* sectors per block at most (256 KB) */
typedef struct { uint32_t lsn, n, use; int st; uint8_t *buf; } RaSlot;   /* st: 0 free, 1 queued, 2 loading, 3 ready */
static RaSlot ra[RA_SLOTS];
static pthread_mutex_t ra_mx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t ra_cv = PTHREAD_COND_INITIALIZER, ra_done = PTHREAD_COND_INITIALIZER;
static int ra_on = -1, ra_tog, ra_chk; static uint32_t ra_clock, ra_ends[8], ra_ei;
static struct { uint32_t reads, sect, hit_reads, hit_sect, part, waits, direct, direct_sect, pref, pref_sect, pref_fail, chk_ok, chk_bad, sz[5];
                uint64_t direct_ns, wait_ns; } ra_st;
static void *ra_main(void *a) {
    { extern void k_cpu_reg(int); k_cpu_reg(4); }
#ifdef __vita__
    { extern void plat_side_thread(void); plat_side_thread(); }
#endif
    (void)a;
    pthread_mutex_lock(&ra_mx);
    for (;;) {
        int i = 0;
        while (i < RA_SLOTS && ra[i].st != 1) i++;
        if (i == RA_SLOTS) { pthread_cond_wait(&ra_cv, &ra_mx); continue; }
        ra[i].st = 2;
        uint32_t lsn = ra[i].lsn, n = ra[i].n; uint8_t *b = ra[i].buf;
        pthread_mutex_unlock(&ra_mx);
        int ok = raw_read(1, lsn, n, b);
        pthread_mutex_lock(&ra_mx);
        ra[i].st = ok ? 3 : 0;
        if (!ok) ra_st.pref_fail++;
        pthread_cond_broadcast(&ra_done);
    }
    return NULL;
}
static void ra_queue(uint32_t lsn, uint32_t n) {     /* ra_mx held */
    for (int i = 0; i < RA_SLOTS; i++) if (ra[i].st && lsn >= ra[i].lsn && lsn < ra[i].lsn + ra[i].n) return;   /* there or coming */
    int v = -1;
    for (int i = 0; i < RA_SLOTS && v < 0; i++) if (!ra[i].st) v = i;
    if (v < 0) for (int i = 0; i < RA_SLOTS; i++) if (ra[i].st == 3 && (v < 0 || ra[i].use < ra[v].use)) v = i;
    if (v < 0) return;
    if (!ra[v].buf && !(ra[v].buf = malloc(RA_MAX * 2048))) return;
    ra[v].lsn = lsn; ra[v].n = n; ra[v].st = 1; ra[v].use = ++ra_clock;
    ra_st.pref++; ra_st.pref_sect += n;
    pthread_cond_signal(&ra_cv);
}
uint64_t iso_all_ns;                                 /* the game's time in disc reads, in all */
static pthread_t cda_th; static int cda_up;          /* the thread of the reads beside the game (below): not the game's time */
#define ISO_MINE() (!(cda_up && pthread_equal(pthread_self(), cda_th)))
void iso_ra_report(void) {
    if (!ra_st.reads && !ra_tog) return;
    fprintf(stderr, "  [isora] %s: %u reads (%u sectors; sizes 1: %u, 2-15: %u, 16-63: %u, 64-127: %u, 128+: %u), from blocks %u whole + %u partly (%u sectors), "
            "waited for a block %u times %.1f ms; direct %u (%u sectors) %.1f ms; blocks read ahead %u (%u sectors, %u failed); check %u same, %u differ\n",
            ra_on > 0 ? "on" : "off", ra_st.reads, ra_st.sect, ra_st.sz[0], ra_st.sz[1], ra_st.sz[2], ra_st.sz[3], ra_st.sz[4], ra_st.hit_reads, ra_st.part,
            ra_st.hit_sect, ra_st.waits, ra_st.wait_ns / 1e6, ra_st.direct, ra_st.direct_sect, ra_st.direct_ns / 1e6, ra_st.pref, ra_st.pref_sect, ra_st.pref_fail,
            ra_st.chk_ok, ra_st.chk_bad);
    memset(&ra_st, 0, sizeof ra_st);
}
static int iso_read(uint32_t lsn, uint32_t count, void *buf) {
    extern uint64_t k_now_ns(void);
    if (ra_on < 0) {
        const char *e = getenv("CON_ISORA");
        ra_on = !(e && e[0] == '0'); ra_tog = getenv("CON_ISORA_TOGGLE") != NULL; ra_chk = getenv("CON_RACHECK") != NULL;
        if ((ra_on || ra_tog) && iso_path_s && iso_open_h(1, iso_path_s)) {
            pthread_t th; pthread_attr_t at; pthread_attr_init(&at); pthread_attr_setstacksize(&at, 64 << 10);
            if (pthread_create(&th, &at, ra_main, NULL)) ra_on = ra_tog = 0;
        } else ra_on = ra_tog = 0;
    }
    if (ra_tog) { extern unsigned long long hw_frames; int on = (hw_frames / 2400) % 2 == 0;
        if (on != ra_on) { ra_on = on; fprintf(stderr, "[ra] %s at vblank %llu\n", on ? "on" : "off", hw_frames); } }
    const uint32_t lsn0 = lsn, count0 = count; uint8_t *out = buf;
    ra_st.reads++; ra_st.sect += count; ra_st.sz[count == 1 ? 0 : count < 16 ? 1 : count < 64 ? 2 : count < 128 ? 3 : 4]++;
    int seq = 0, ok = 1, used = 0;
    if (ra_on) {
        pthread_mutex_lock(&ra_mx);
        for (int i = 0; i < 8; i++) if (ra_ends[i] == lsn) seq = 1;   /* continues an earlier read */
        while (count) {
            int s = -1;
            for (int i = 0; i < RA_SLOTS && s < 0; i++) if (ra[i].st && lsn >= ra[i].lsn && lsn < ra[i].lsn + ra[i].n) s = i;
            if (s < 0) break;
            if (ra[s].st != 3) {                         /* queued or loading: wait for it */
                uint64_t t = k_now_ns(); ra_st.waits++;
                while (ra[s].st == 1 || ra[s].st == 2) pthread_cond_wait(&ra_done, &ra_mx);
                uint64_t d_ = k_now_ns() - t; ra_st.wait_ns += d_; if (ISO_MINE()) iso_all_ns += d_;
                continue;                                /* look again (it may have failed) */
            }
            uint32_t end = ra[s].lsn + ra[s].n, k = end - lsn; if (k > count) k = count;
            memcpy(out, ra[s].buf + (size_t)(lsn - ra[s].lsn) * 2048, (size_t)k * 2048);
            ra[s].use = ++ra_clock; ra_st.hit_sect += k; used = 1;
            lsn += k; out += (size_t)k * 2048; count -= k;
            ra_queue(end, ra[s].n);                      /* keep one block ahead of the reader */
            seq = 1;
        }
        pthread_mutex_unlock(&ra_mx);
    }
    if (used) { if (count) ra_st.part++; else ra_st.hit_reads++; }
    if (count) {
        uint64_t t = k_now_ns();
        ok = raw_read(ISO_MINE() ? 0 : 2, lsn, count, out);         /* a handle of its own for the reads beside the game: two reads through one can take each other's place in the file */
        uint64_t d_ = k_now_ns() - t; ra_st.direct_ns += d_; if (ISO_MINE()) iso_all_ns += d_; ra_st.direct++; ra_st.direct_sect += count;
        if (ra_on && ok && seq) {
            uint32_t n = count * 4; n = n < 32 ? 32 : n > RA_MAX ? RA_MAX : n;
            pthread_mutex_lock(&ra_mx); ra_queue(lsn + count, n); pthread_mutex_unlock(&ra_mx);
        }
    }
    if (ra_on) { pthread_mutex_lock(&ra_mx); ra_ends[ra_ei++ & 7] = lsn0 + count0; pthread_mutex_unlock(&ra_mx); }
    if (ra_chk && used && ok) {
        uint8_t *t = malloc((size_t)count0 * 2048);
        if (t && raw_read(0, lsn0, count0, t)) { if (memcmp(t, buf, (size_t)count0 * 2048)) ra_st.chk_bad++; else ra_st.chk_ok++; }
        free(t);
    }
    iso_check(lsn0, buf, count0);
    return ok;
}
static uint32_t le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

/* Find a file on the disc. Accepts "cdrom0:\\DIR\\FILE.EXT;1", "\\DIR\\FILE.EXT;1", "dir/file.ext". */
/* The disc has two layers, each a volume of its own: the levels from gothic1 on (acts after the lava caves) lie on the second only.
   Its first sector (files there are numbered from it; its volume descriptor is 16 on, right behind the first volume), or 0 */
static uint32_t iso_layer1(void) {
    static uint32_t at = 1;
    if (at == 1) { uint8_t sec[2048]; at = 0;
        if (iso_read(16, 1, sec)) { uint32_t n = le32(sec + 80); if (n > 16 && iso_read(n, 1, sec) && !memcmp(sec + 1, "CD001", 5)) at = n - 16; }
        uint32_t end = at ? at + le32(sec + 80) - 1 : 0; int whole = at && iso_read(end, 1, sec);
        fprintf(stderr, "[iso] second layer: %s\n", !at ? "NOT THERE: the levels from gothic1 on cannot load (conr.iso must be the whole 8.3 GB image)" : whole ? "there, the image is whole" : "there, but the image ENDS TOO EARLY"); }
    return at;
}
static int iso_find_from(uint32_t base, const char *path, uint32_t *lsn, uint32_t *size) {
    uint8_t sec[2048];
    if (!iso_read(base + 16, 1, sec)) return 0;
    uint32_t dlsn = base + le32(sec + 156 + 2), dsize = le32(sec + 156 + 10);
    const char *p = strchr(path, ':');
    p = p ? p + 1 : path;
    for (;;) {
        while (*p == '\\' || *p == '/') p++;
        char comp[128]; int n = 0;
        while (*p && *p != '\\' && *p != '/' && *p != ';' && n < 127) comp[n++] = *p++;
        comp[n] = 0;
        while (*p == ';' || isdigit((unsigned char)*p)) { if (*p == ';') { p++; while (isdigit((unsigned char)*p)) p++; } else break; }
        int last = !*p || ((*p == '\\' || *p == '/') && !p[1]);
        if (!n) { *lsn = dlsn; *size = dsize; return 1; }
        int found = 0;
        for (uint32_t off = 0; off < dsize && !found; off += 2048) {
            if (!iso_read(dlsn + off / 2048, 1, sec)) return 0;
            for (uint32_t i = 0; i < 2048 && sec[i];) {
                const uint8_t *r = sec + i;
                int nl = r[32];
                char name[128]; int k;
                for (k = 0; k < nl && k < 127 && r[33 + k] != ';'; k++) name[k] = (char)r[33 + k];
                name[k] = 0;
                if (k && name[k - 1] == '.') name[k - 1] = 0;
                if (nl > 1 && !strcasecmp(name, comp)) {
                    dlsn = base + le32(r + 2); dsize = le32(r + 10); found = 1;
                    if (last) { *lsn = dlsn; *size = dsize; return 1; }
                    break;
                }
                i += r[0];
            }
        }
        if (!found) return 0;
    }
}
static int iso_find(const char *path, uint32_t *lsn, uint32_t *size) { return iso_find_from(0, path, lsn, size); }

void spu_init(void);
void iop_init(const char *iso_path) {
    spu_init();
    if (!iso_open(iso_path)) fprintf(stderr, "[iop] cannot open disc image %s: disc reads will fail\n", iso_path);
    else { fprintf(stderr, "[iop] disc image %s\n", iso_path); fix_load(iso_path); iso_scan(iso_path); }
}

/* ---------------- SIF RPC and modules ---------------- */
#define MAX_CLIENTS 64
static struct { uint32_t addr, server; } clients[MAX_CLIENTS];
static int nclients;
static uint32_t client_server(uint32_t addr) {
    for (int i = 0; i < nclients; i++) if (clients[i].addr == addr) return clients[i].server;
    return 0;
}

void hle_sceSifBindRpc(R5900 *c) {
    uint32_t cl = A0, server = A1;
    int i;
    for (i = 0; i < nclients && clients[i].addr != cl; i++) {}
    if (i == nclients && nclients < MAX_CLIENTS) nclients++;
    clients[i].addr = cl; clients[i].server = server;
    for (int k = 0; k < 10; k++) ee_wr32(c, cl + 4 * k, 0);
    ee_wr32(c, cl + 0x10, server);
    ee_wr32(c, cl + 0x24, 0x00180000u | (server & 0xffff));    /* "serve": non-zero means bound */
    if (k_verbose) fprintf(stderr, "[iop] bound RPC server %08x (client %08x)\n", server, cl);
    RET(0);
}

/* ---- libsd over RPC (sdrdrv, server 0x80000701): commands are the sceSdRemote numbers ---- */
extern pthread_mutex_t audio_lock;
void sd_init(void); void sd_set_param(uint32_t, uint32_t); uint32_t sd_get_param(uint32_t);
void sd_set_switch(uint32_t, uint32_t); uint32_t sd_get_switch(uint32_t);
void sd_set_addr(uint32_t, uint32_t); uint32_t sd_get_addr(uint32_t);
void sd_set_core_attr(uint32_t, uint32_t); uint32_t sd_get_core_attr(uint32_t);
void sd_trans(int write, uint8_t *mem, uint32_t spu_addr, uint32_t size);
extern int spu_log;
static uint32_t sd_batch(uint32_t batch, uint32_t ret, uint32_t n) {
    uint8_t *b = iop_ptr(batch, n * 8);
    if (!b) return 0;
    for (uint32_t i = 0; i < n; i++, b += 8) {
        uint16_t fn = (uint16_t)(b[0] | b[1] << 8), e = (uint16_t)(b[2] | b[3] << 8);
        uint32_t v = le32(b + 4), r = 0;
        switch (fn) {
        case 1: sd_set_param(e, v); break;
        case 2: sd_set_switch(e, v); break;
        case 3: sd_set_addr(e, v); break;
        case 4: sd_set_core_attr(e, v); break;
        case 0x11: r = sd_get_param(e); break;
        case 0x12: r = sd_get_switch(e); break;
        case 0x13: r = sd_get_addr(e); break;
        case 0x14: r = sd_get_core_attr(e); break;
        default: if (spu_log) fprintf(stderr, "[spu] batch function %x not handled\n", fn);
        }
        uint8_t *rp = ret ? iop_ptr(ret + 4 * i, 4) : 0;
        if (rp && fn >= 0x11) memcpy(rp, &r, 4);
    }
    return n;
}
static uint32_t sdr_call(R5900 *c, uint32_t fno, uint32_t send) {
    uint32_t a[6];
    for (int i = 0; i < 6; i++) a[i] = ee_rd32(c, send + 4 + 4 * i);
    uint32_t r = 0;
    extern void audio_lock_ee(void); extern int audio_tag; audio_tag = (fno >> 4) & 31; audio_lock_ee();
    switch (fno & 0xfff0) {
    case 0x8000: sd_init(); break;
    case 0x8010: sd_set_param(a[0], a[1]); break;
    case 0x8020: r = sd_get_param(a[0]); break;
    case 0x8030: sd_set_switch(a[0], a[1]); break;
    case 0x8040: r = sd_get_switch(a[0]); break;
    case 0x8050: sd_set_addr(a[0], a[1]); break;
    case 0x8060: r = sd_get_addr(a[0]); break;
    case 0x8070: sd_set_core_attr(a[0], a[1]); break;
    case 0x8080: r = sd_get_core_attr(a[0]); break;
    case 0x80b0: case 0x80c0: r = sd_batch(a[0], a[1], a[2]); break;
    case 0x80d0: {                                   /* sceSdVoiceTrans(ch, mode, iop, spu, size) */
        uint8_t *m = iop_ptr(a[2], a[4]);
        if (m) sd_trans(!(a[1] & 1), m, a[3], a[4]);
        r = a[4];
        break;
    }
    case 0x80f0: r = 1; break;                       /* transfer status: done */
    case 0x8190: case 0x81a0: case 0x81b0: break;    /* effect mode/attributes: the game keeps reverb off (mode 0) */
    default:
        if (spu_log) fprintf(stderr, "[spu] sdr command %x (%x %x %x %x %x %x | %x) not handled\n", fno, a[0], a[1], a[2], a[3], a[4], a[5], ee_rd32(c, send));
    }
    pthread_mutex_unlock(&audio_lock);
    return r;
}

int iopm_rpc(uint32_t sid, uint32_t fno, const uint8_t *send, uint32_t ssize, uint8_t *recv, uint32_t rsize);
void hle_sceSifCallRpc(R5900 *c) {
    uint32_t cl = A0, fno = A1, recv = T1, rsize = T2, endf = T3;
    uint32_t efarg = ee_rd32(c, (uint32_t)c->r[29]);
    uint32_t server = client_server(cl);
    static struct { uint32_t server, fno; } seen[256];
    static int nseen;
    int s;
    for (s = 0; s < nseen && !(seen[s].server == server && seen[s].fno == fno); s++) {}
    if (s == nseen && nseen < 256) {
        nseen++; seen[s].server = server; seen[s].fno = fno;
        if (k_verbose && server != 0x80000701u && server != 0x163a5u)
            fprintf(stderr, "[iop] RPC %08x function %x (send %x bytes, receive %x bytes): no driver, answers zeros\n", server, fno, T0, rsize);
    }
    if (k_verbose >= 2) fprintf(stderr, "[rpc] %08x %x send %x@%x recv %x@%x mode %x\n", server, fno, A3, T0, rsize, recv, A2);
    /* the send and receive buffers may be the same memory: read the arguments first */
    if (server == 0x80000701u) {
        uint32_t r = sdr_call(c, fno, A3);
        if (recv && rsize) for (uint32_t i = 0; i < rsize; i += 4) ee_wr32(c, recv + i, 0);
        if (recv && rsize >= 4) ee_wr32(c, recv, r);
    } else if (server == 0x163a5u) {                /* HELLO.IRX, run by iop_cpu.c */
        uint8_t sb[256], rb[256];
        uint32_t ss = T0 > 256 ? 256 : T0, rs = rsize > 256 ? 256 : rsize;
        for (uint32_t i = 0; i < ss; i++) sb[i] = ee_rd8(c, A3 + i);
        if (iopm_rpc(server, fno, sb, ss, rb, rs) && recv) for (uint32_t i = 0; i < rs; i++) ee_wr8(c, recv + i, rb[i]);
    } else if (recv && rsize) for (uint32_t i = 0; i < rsize; i += 4) ee_wr32(c, recv + i, 0);
    /* answers some drivers must give for the game to go on */
    if (server == 0x50494c42u && fno == 0x10 && rsize >= 12) ee_wr32(c, recv + 8, 0x01090400u);   /* lgaud.irx: version 1.09.004 */
    /* IOP turnaround: 0.2 ms, except the USB keyboard/mouse driver, which answers once per USB poll (frame) */
    uint64_t delay = server == 0x61766973u ? 16683350ull : 200000ull;
    if (endf) k_schedule_call(delay, endf, efarg, 0, 0, (uint32_t)c->r[28]);
    /* synchronous call: the caller waits for the IOP. CON_RPCSYNC_US sets that wait (default 0, was 200 µs; the USB poll
       keeps its frame); CON_RPC_TOGGLE=1 alternates it with the default every 10 s (A/B in one scene) */
    static long sync_us = -2; static int rpc_tog;
    if (sync_us == -2) { const char *e = getenv("CON_RPCSYNC_US"); sync_us = e ? atol(e) : 0; rpc_tog = getenv("CON_RPC_TOGGLE") != NULL; }   /* default 0 (22 Dec): the 200 us made the game thread sleep 5-7 ms a frame in Vita3K (~7 stream calls a frame), with no work for the EE meanwhile */
    uint64_t sdelay = delay;
    if (sync_us >= 0 && server != 0x61766973u && !(rpc_tog && (k_now_ns() / 10000000000ull) % 2 == 0)) sdelay = (uint64_t)sync_us * 1000;
    { extern int con_ab4old(void); if (con_ab4old() == 1) sdelay = delay; }    /* (CON_AB4OLD state 1: everything as before) */
    if (!(A2 & 1)) { if (sdelay) k_delay_current(sdelay); }
    RET(0);
}

void hle_sceSifCheckStatRpc(R5900 *c) { RET(0); }
void hle_sceSifInitRpc(R5900 *c) { RET(0); }
void hle_sceSifInitCmd(R5900 *c) { RET(0); }
void hle_sceSifExitRpc(R5900 *c) { RET(0); }
void hle_sceSifSendCmd(R5900 *c) { RET(1); }
void hle_sceSifRebootIop(R5900 *c) { char s[128]; ee_str(c, A0, s, sizeof s); fprintf(stderr, "[iop] reboot IOP with %s\n", s); RET(1); }
void hle_sceSifResetIop(R5900 *c) { RET(1); }
void hle_sceSifSyncIop(R5900 *c) { RET(1); }
void hle_sceSifIsAliveIop(R5900 *c) { RET(1); }
void hle_sceSifInitIopHeap(R5900 *c) { RET(0); }

static int next_module = 1;
int iopm_load(const char *name, const uint8_t *d, uint32_t size, uint32_t base);
void hle_sceSifLoadModule(R5900 *c) {
    char s[160]; ee_str(c, A0, s, sizeof s);
    uint32_t lsn, size;
    if (strstr(s, "HELLO.IRX") && iso_find(s, &lsn, &size)) {     /* the game's own stream module: run it */
        uint8_t *d = malloc((size + 2047) & ~2047u);
        int ok = d && iso_read(lsn, (size + 2047) / 2048, d) && iopm_load(s, d, size, 0x0f0000);
        free(d);
        if (ok) { RET(next_module++); return; }
    }
    fprintf(stderr, "[iop] load module %s -> id %d (stand-in)\n", s, next_module);
    RET(next_module++);
}
void hle_sceSifLoadStartModule(R5900 *c) {
    char s[160]; ee_str(c, A0, s, sizeof s);
    fprintf(stderr, "[iop] load+start module %s -> id %d (stand-in)\n", s, next_module);
    if (A3) ee_wr32(c, A3, 0);
    RET(next_module++);
}
void hle_sceSifLoadModuleBuffer(R5900 *c) {
    fprintf(stderr, "[iop] load module from IOP memory %08x -> id %d (stand-in)\n", A0, next_module);
    RET(next_module++);
}
void hle_sceSifLoadStartModuleBuffer(R5900 *c) {
    fprintf(stderr, "[iop] load+start module from IOP memory %08x -> id %d (stand-in)\n", A0, next_module);
    if (A3) ee_wr32(c, A3, 0);
    RET(next_module++);
}
void hle_sceSifStopModule(R5900 *c) { RET(0); }
void hle_sceSifUnloadModule(R5900 *c) { RET(0); }
void hle_sceSifSearchModuleByName(R5900 *c) { RET(-1); }

/* IOP heap: first-fit over a block list kept in address order (the game frees and re-allocates
   its stream buffers at every sound reset) */
#define HEAP_BASE 0x100000u
#define HEAP_END (IOP_RAM_SIZE - 0x10000)
#define NHB 256
static struct { uint32_t a, n; } hb[NHB];       /* allocated blocks */
static int nhb;
static uint32_t iop_alloc(uint32_t size) {
    size = (size + 63) & ~63u;
    uint32_t a = HEAP_BASE; int i;
    for (i = 0; i < nhb; i++) { if (hb[i].a - a >= size) break; a = hb[i].a + hb[i].n; }
    if (nhb == NHB || a + size > HEAP_END) { fprintf(stderr, "[iop] IOP heap exhausted (%x bytes asked)\n", size); return 0; }
    memmove(&hb[i + 1], &hb[i], (nhb - i) * sizeof hb[0]);
    hb[i].a = a; hb[i].n = size; nhb++;
    return a;
}
static int iop_free(uint32_t a) {
    for (int i = 0; i < nhb; i++) if (hb[i].a == (a & 0x1fffff)) { memmove(&hb[i], &hb[i + 1], (nhb - i - 1) * sizeof hb[0]); nhb--; return 0; }
    return -1;
}
static uint32_t heap_max_free(void) {
    uint32_t a = HEAP_BASE, best = 0;
    for (int i = 0; i < nhb; i++) { if (hb[i].a - a > best) best = hb[i].a - a; a = hb[i].a + hb[i].n; }
    return HEAP_END - a > best ? HEAP_END - a : best;
}
static uint32_t heap_total_free(void) { uint32_t u = 0; for (int i = 0; i < nhb; i++) u += hb[i].n; return HEAP_END - HEAP_BASE - u; }
void hle_sceSifAllocIopHeap(R5900 *c) { RET(iop_alloc(A0)); }
void hle_sceSifAllocSysMemory(R5900 *c) { RET(iop_alloc(A1)); }
void hle_sceSifFreeIopHeap(R5900 *c) { RET(iop_free(A0)); }
void hle_sceSifFreeSysMemory(R5900 *c) { RET(iop_free(A0)); }
void hle_sceSifQueryMaxFreeMemSize(R5900 *c) { RET(heap_max_free()); }
void hle_sceSifQueryTotalFreeMemSize(R5900 *c) { RET(heap_total_free()); }
void hle_sceSifLoadIopHeap(R5900 *c) {
    char s[160]; uint32_t lsn, size;
    ee_str(c, A0, s, sizeof s);
    uint8_t *d;
    if (!iso_find(s, &lsn, &size) || !(d = iop_ptr(A1, (size + 2047) & ~2047u))) {
        fprintf(stderr, "[iop] sceSifLoadIopHeap %s: not found\n", s); RET(-1); return;
    }
    iso_read(lsn, (size + 2047) / 2048, d);
    RET(0);
}
void hle_sceSifGetOtherData(R5900 *c) {                /* (rd, iop src, ee dest, size, mode) */
    uint8_t *s = iop_ptr(A1, A3);
    if (s) ee_write(c, A2, s, A3);
    RET(0);
}

/* ---------------- disc (libcdvd) ---------------- */
static uint32_t cd_callback, cd_callback_gp, cd_st_pos, cd_st_bufmax = 0x80;
static void cd_done(R5900 *c, int func) {
    if (cd_callback) k_schedule_call(0, cd_callback, func, 0, 0, cd_callback_gp);
    (void)c;
}
void hle_sceCdInit(R5900 *c) { RET(1); }
void hle_sceCdInitEeCB(R5900 *c) { RET(0); }
void hle_sceCdMmode(R5900 *c) { RET(1); }
void hle_sceCdDiskReady(R5900 *c) { RET(2); }               /* SCECdComplete */
void hle_sceCdNcmdDiskReady(R5900 *c) { RET(2); }
/* Reads beside the game (30 Dec). sceCdRead and sceCdReadIOPm only start a read on the PS2: the game asks sceCdSync(1) once a frame (cdProcess) whether
   it is over. Here they read at once, and the game thread stood still for 16-60 ms on the Vita's card, the longest frames in play (log of 25a). Now a thread
   of its own reads, straight into the game's memory: the pages are marked written before it starts (what still waits to be drawn out of them is
   settled then) and again when the game hears of the end. One read at a time, as the drive. Online the game waits as before: the consoles must see the end of a
   read in the same frame. A caller that asks again and again within one frame waits for the end instead, and
   while a level loads (no world drawn) the reads are done at once as before.
   CON_CDSYNC=1: as before; CON_CDLATE=<ms>: tests: every read takes that much longer. */
static struct { int st; uint32_t lsn, n; uint8_t *dst; int ee, ok; uint64_t t0; } cda; static int cda_on = -1, cda_err; static unsigned cda_polls; static unsigned long long cda_frame;
static struct { unsigned n, sect, waits; uint64_t ns, max, wait_ns; } cda_s;
static pthread_mutex_t cda_mx = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t cda_go = PTHREAD_COND_INITIALIZER, cda_end = PTHREAD_COND_INITIALIZER;
extern uint64_t k_now_ns(void); extern unsigned long long hw_frames; extern void k_wake(void); extern int hle_netLive(void);
static void *cda_main(void *a) {
    { extern void k_cpu_reg(int); k_cpu_reg(4); }
#ifdef __vita__
    { extern void plat_side_thread(void); plat_side_thread(); }
#endif
    static int late = -1; if (late < 0) late = getenv("CON_CDLATE") ? atoi(getenv("CON_CDLATE")) : 0;
    (void)a; pthread_mutex_lock(&cda_mx);
    for (;;) {
        while (cda.st != 1) pthread_cond_wait(&cda_go, &cda_mx);
        pthread_mutex_unlock(&cda_mx);
        uint32_t l = cda.lsn, n = cda.n; uint8_t *d = cda.dst; int ok = 1;
        while (n && ok) { uint32_t k = n > 64 ? 64 : n; ok = iso_read(l, k, d); l += k; d += (size_t)k * 2048; n -= k; }
        if (late) { struct timespec ts = {late / 1000, late % 1000 * 1000000L}; nanosleep(&ts, NULL); }
        pthread_mutex_lock(&cda_mx); cda.ok = ok; __atomic_store_n(&cda.st, 2, __ATOMIC_RELEASE);
        pthread_cond_broadcast(&cda_end); k_wake();
    }
    return NULL;
}
static void cda_mark(R5900 *c) { if (cda.ee) for (uint32_t k = 0, n = cda.n * 2048; k < n; k += 4096) { EE_PGW(c, cda.dst + k); EE_PGW(c, cda.dst + (k + 4095 < n ? k + 4095 : n - 1)); } }
/* on the game's threads: a finished read is handed over; 1: one is still going on */
static int cda_poll(R5900 *c, int wait) {
    int st = __atomic_load_n(&cda.st, __ATOMIC_ACQUIRE); if (!st) return 0;
    if (st == 1 && wait) { uint64_t t = k_now_ns(); pthread_mutex_lock(&cda_mx); while (cda.st == 1) pthread_cond_wait(&cda_end, &cda_mx); pthread_mutex_unlock(&cda_mx);
        t = k_now_ns() - t; iso_all_ns += t; cda_s.wait_ns += t; cda_s.waits++; st = 2; }
    if (st == 1) return 1;
    cda_mark(c); uint64_t t = k_now_ns() - cda.t0; cda_s.ns += t; if (t > cda_s.max) cda_s.max = t; cda_s.n++; cda_s.sect += cda.n;
    if (!cda.ok) { cda_err = 1; fprintf(stderr, "[iop] disc read of sector %x x%x failed\n", cda.lsn, cda.n); }
    __atomic_store_n(&cda.st, 0, __ATOMIC_RELEASE); cd_done(c, 1); return 0;
}
static int cda_start(R5900 *c, uint32_t lsn, uint32_t n, uint8_t *dst, int ee) {
    if (cda_on < 0 && ra_on >= 0) { cda_on = getenv("CON_CDSYNC") == NULL && iso_open_h(2, iso_path_s); if (cda_on) { pthread_attr_t at; pthread_attr_init(&at); pthread_attr_setstacksize(&at, 64 << 10);
        if (pthread_create(&cda_th, &at, cda_main, NULL)) cda_on = 0; else cda_up = 1; } }
    if (cda_on < 1 || !dst || !n) return 0;
    cda_poll(c, 1); if (hle_netLive()) return 0;
    { extern unsigned long long world_at; static int all = -1; if (all < 0) all = getenv("CON_CDALL") != NULL;       /* no world on the screen: a level is loading, hundreds of reads, and each would cost it a frame more */
      if (!all && hw_frames - world_at > 8) return 0; }
    cda.lsn = lsn; cda.n = n; cda.dst = dst; cda.ee = ee; cda.t0 = k_now_ns(); cda_err = 0; cda_polls = 0; cda_mark(c);
    pthread_mutex_lock(&cda_mx); __atomic_store_n(&cda.st, 1, __ATOMIC_RELEASE); pthread_cond_signal(&cda_go); pthread_mutex_unlock(&cda_mx); return 1;
}
void hle_cdReport(void) { if (!cda_s.n) return;
    fprintf(stderr, "  [cd] %u reads beside the game (%u sectors), %.1f ms each, %.1f at most; the game waited for %u of them, %.1f ms\n", cda_s.n, cda_s.sect, cda_s.ns / 1e6 / cda_s.n, cda_s.max / 1e6, cda_s.waits, cda_s.wait_ns / 1e6);
    memset(&cda_s, 0, sizeof cda_s); }
void hle_sceCdGetError(R5900 *c) { int e = cda_err; cda_err = 0; RET(e ? 0x30 : 0); }
void hle_sceCdSync(R5900 *c) {                    /* (0, 0x10: wait for the end; 1, 0x11: ask) -> 1: busy */
    if (!__atomic_load_n(&cda.st, __ATOMIC_ACQUIRE)) { RET(0); return; }
    if (cda_frame != hw_frames) { cda_frame = hw_frames; cda_polls = 0; }
    RET(cda_poll(c, !(A0 & 1) || ++cda_polls > 2));
}
void hle_sceCdSyncS(R5900 *c) { hle_sceCdSync(c); }
void hle_sceCdPowerOff(R5900 *c) { RET(1); }
void hle_sceCdPOffCallback(R5900 *c) { RET(0); }
void hle_sceCdCallback(R5900 *c) { uint32_t old = cd_callback; cd_callback = A0; cd_callback_gp = (uint32_t)c->r[28]; RET(old); }
void hle_sceCdReadDvdDualInfo(R5900 *c) {             /* (is it dual, first sector of layer 1). CON_ONELAYER=1: as before 23 Dec, the second was missing */
    uint32_t l1 = getenv("CON_ONELAYER") ? 0 : iso_layer1(); if (A0) ee_wr32(c, A0, l1 != 0); if (A1) ee_wr32(c, A1, l1); RET(1); }

static void search(R5900 *c, uint32_t fp, uint32_t namep, int layer) {
    char s[160]; uint32_t lsn, size;
    ee_str(c, namep, s, sizeof s);
    uint32_t base = layer ? iso_layer1() : 0;       /* the sector handed back counts from the start of the disc */
    if ((layer && !base) || !iso_find_from(base, s, &lsn, &size)) {
        if (k_verbose) fprintf(stderr, "[iop] sceCdSearchFile %s: not on the disc\n", s);
        RET(0); return;
    }
    ee_wr32(c, fp, lsn); ee_wr32(c, fp + 4, size);
    const char *b = strrchr(s, '\\'); b = b ? b + 1 : s;
    for (int i = 0; i < 16; i++) ee_wr8(c, fp + 8 + i, i < (int)strlen(b) ? b[i] : 0);
    if (k_verbose >= 2) fprintf(stderr, "[iop] sceCdSearchFile %s -> sector %x, %x bytes\n", s, lsn, size);
    RET(1);
}
void hle_sceCdSearchFile(R5900 *c) { search(c, A0, A1, 0); }
void hle_sceCdLayerSearchFile(R5900 *c) { search(c, A0, A1, (int32_t)A2 == 1); if ((int32_t)A2 == 1) fprintf(stderr, "[iso] the game opens the second layer: %s\n", (uint32_t)c->r[2] ? "found" : "NOT FOUND"); }

static int cd_read_to_ee(R5900 *c, uint32_t lsn, uint32_t n, uint32_t buf) {
    static uint8_t tmp[2048 * 64];
    while (n) {
        uint32_t k = n > 64 ? 64 : n;
        if (!iso_read(lsn, k, tmp)) return 0;
        ee_write(c, buf, tmp, k * 2048);
        lsn += k; buf += k * 2048; n -= k;
    }
    return 1;
}
void hle_sceCdRead(R5900 *c) {                    /* (lsn, sectors, buf, mode) */
    if (k_verbose >= 2) fprintf(stderr, "[iop] sceCdRead sector %x x%x -> %08x\n", A0, A1, A2);
    { uint8_t *d = ee_ptr(c, A2); if (d && A1 && ee_ptr(c, A2 + A1 * 2048 - 1) == d + A1 * 2048 - 1 && (size_t)(d - c->ram) < EE_TOP && cda_start(c, A0, A1, d, 1)) { RET(1); return; } }
    if ((uint64_t)A2 + (uint64_t)A1 * 2048 > EE_TOP) {                      /* past the game's memory: a wrong size; without this it was written byte by byte into nowhere, for minutes */
        char nm[160]; ee_str(c, (uint32_t)c->r[18], nm, sizeof nm); static int k; if (k++ < 20) fprintf(stderr, "[iop] sceCdRead of sector %x x%x -> %08x goes past the memory; the lump: %s\n", A0, A1, A2, nm); }
    int ok = cd_read_to_ee(c, A0, A1, A2);
    if (!ok) fprintf(stderr, "[iop] sceCdRead sector %x x%x failed\n", A0, A1);
    cd_done(c, 1);
    RET(ok);
}
void hle_sceCdReadIOPm(R5900 *c) {
    uint8_t *d = iop_ptr(A2, A1 * 2048);
    if (cda_start(c, A0, A1, d, 0)) { RET(1); return; }
    int ok = d && iso_read(A0, A1, d);
    cd_done(c, 1);
    RET(ok);
}
/* The time as the player's clock shows it. The Vita's C library knows no time zone: localtime gives world time there, the system has the zone */
static struct tm local_tm(time_t t) {
    struct tm r = *localtime(&t);
#ifdef __vita__
    SceDateTime d; SceRtcTick u, l; u.tick = (SceUInt64)t * 1000000u + 62135596800000000ull;      /* microseconds since the year 1 (Vita3K's sceRtcSetTime_t overflows) */
    if (sceRtcConvertUtcToLocalTime(&u, &l) >= 0 && sceRtcSetTick(&d, &l) >= 0) {
        r.tm_year = d.year - 1900; r.tm_mon = d.month - 1; r.tm_mday = d.day; r.tm_hour = d.hour; r.tm_min = d.minute; r.tm_sec = d.second; }
#endif
    return r;
}
void hle_sceCdReadClock(R5900 *c) {
    struct tm now = local_tm(time(0)), *tm = &now;
#define BCD(x) (uint8_t)(((x) / 10) << 4 | ((x) % 10))
    uint8_t v[8] = {0, BCD(tm->tm_sec), BCD(tm->tm_min), BCD(tm->tm_hour), 0, BCD(tm->tm_mday), BCD(tm->tm_mon + 1), BCD(tm->tm_year % 100)};
    ee_write(c, A0, v, 8);
    RET(1);
}
/* streaming: read straight from the image */
void hle_sceCdStInit(R5900 *c) { cd_st_bufmax = A0 ? A0 : 0x80; RET(1); }
void hle_sceCdStStart(R5900 *c) { cd_st_pos = A0; RET(1); }
void hle_sceCdStSeek(R5900 *c) { cd_st_pos = A0; RET(1); }
void hle_sceCdStSeekF(R5900 *c) { cd_st_pos = A0; RET(1); }
void hle_sceCdStStop(R5900 *c) { RET(1); }
void hle_sceCdStPause(R5900 *c) { RET(1); }
void hle_sceCdStResume(R5900 *c) { RET(1); }
void hle_sceCdStStat(R5900 *c) { RET(cd_st_bufmax); }
void hle_sceCdStRead(R5900 *c) {                  /* (sectors, buf, mode, err*) */
    /* cdProcess's streams in play (mode 0: what is there is taken, 0 is "nothing yet", asked again next frame): beside the game too, all that is asked for in one read (in pieces, each would cost a frame). A film's reads stay */
    uint32_t gp = (uint32_t)c->r[28]; static int stream; static uint32_t sn;
    if (A2 == 0 && A0 && ee_rd8(c, gp - 14835) && ee_rd32(c, gp - 14824) == A1) {
        if (__atomic_load_n(&cda.st, __ATOMIC_ACQUIRE) && stream && cda.lsn == cd_st_pos && cda.dst == ee_ptr(c, A1)) {
            if (cda_frame != hw_frames) { cda_frame = hw_frames; cda_polls = 0; }
            if (cda_poll(c, ++cda_polls > 2)) { if (A3) ee_wr32(c, A3, 0); RET(0); return; }
            stream = 0; int e = cda_err; cda_err = 0; if (A3) ee_wr32(c, A3, e ? 0x30 : 0); if (!e) cd_st_pos += sn; RET(e ? 0 : sn); return; }
        uint8_t *d = ee_ptr(c, A1); sn = A0 > 1024 ? 1024 : A0;
        if (d && ee_ptr(c, A1 + sn * 2048 - 1) == d + sn * 2048 - 1 && (size_t)(d - c->ram) < EE_TOP && cda_start(c, cd_st_pos, sn, d, 1)) { stream = 1; if (A3) ee_wr32(c, A3, 0); RET(0); return; }
    }
    int ok = cd_read_to_ee(c, cd_st_pos, A0, A1);
    if (A3) ee_wr32(c, A3, ok ? 0 : 0x30);
    cd_st_pos += A0;
    RET(ok ? A0 : 0);
}

/* ---------------- file API (sceOpen ...) ---------------- */
#define MAX_FILES 32
static struct { int used; uint32_t lsn, size, pos; } files[MAX_FILES];
void hle_sceOpen(R5900 *c) {
    char s[160]; uint32_t lsn, size;
    ee_str(c, A0, s, sizeof s);
    if (strncasecmp(s, "cdrom", 5) != 0 || !iso_find(s, &lsn, &size)) {
        fprintf(stderr, "[iop] sceOpen %s (flags %x): not available\n", s, A1);
        RET(-2); return;
    }
    for (int i = 3; i < MAX_FILES; i++)
        if (!files[i].used) { files[i].used = 1; files[i].lsn = lsn; files[i].size = size; files[i].pos = 0; RET(i); return; }
    RET(-24);
}
void hle_sceClose(R5900 *c) { if (A0 < MAX_FILES) files[A0].used = 0; RET(0); }
void hle_sceRead(R5900 *c) {                      /* (fd, buf, n) */
    uint32_t fd = A0, buf = A1, n = A2;
    if (fd >= MAX_FILES || !files[fd].used) { RET(-9); return; }
    if (files[fd].pos >= files[fd].size) { RET(0); return; }
    if (n > files[fd].size - files[fd].pos) n = files[fd].size - files[fd].pos;
    uint8_t sec[2048];
    uint32_t done = 0;
    while (done < n) {
        uint32_t p = files[fd].pos + done, off = p % 2048, k = 2048 - off;
        if (k > n - done) k = n - done;
        if (!iso_read(files[fd].lsn + p / 2048, 1, sec)) break;
        ee_write(c, buf + done, sec + off, k);
        done += k;
    }
    files[fd].pos += done;
    RET(done);
}
void hle_sceWrite(R5900 *c) {
    uint32_t fd = A0, buf = A1, n = A2;
    if (fd == 1 || fd == 2) {
        for (uint32_t i = 0; i < n; i++) fputc(ee_rd8(c, buf + i), stdout);
        RET(n); return;
    }
    RET(-9);
}
void hle_sceLseek(R5900 *c) {                     /* (fd, offset, whence) */
    uint32_t fd = A0; int32_t off = (int32_t)A1;
    if (fd >= MAX_FILES || !files[fd].used) { RET(-9); return; }
    int64_t p = A2 == 0 ? off : A2 == 1 ? (int64_t)files[fd].pos + off : (int64_t)files[fd].size + off;
    if (p < 0) p = 0;
    files[fd].pos = (uint32_t)p;
    RET(files[fd].pos);
}
void hle_sceIoctl(R5900 *c) { RET(0); }
void hle_sceFsInit(R5900 *c) { RET(0); }
void hle_sceFsReset(R5900 *c) { RET(0); }

/* ---------------- pads ---------------- */
#ifdef _WIN32
#include "local_pad.h"
static int pad_connected(unsigned port, unsigned slot) {
    return !port && (!slot || (slot < 4 && local_coop() && local_pad[slot].connected));
}
#endif
void hle_scePadInit(R5900 *c) { RET(1); }
void hle_scePadInit2(R5900 *c) { RET(1); }
void hle_scePadEnd(R5900 *c) { RET(1); }
void hle_scePadPortOpen(R5900 *c) { RET(1); }
void hle_scePadPortClose(R5900 *c) { RET(1); }
#ifdef _WIN32
void hle_scePadGetState(R5900 *c) { RET(pad_connected(A0, A1) ? 6 : 0); }
#else
void hle_scePadGetState(R5900 *c) { RET(A0 == 0 && A1 == 0 ? 6 : 0); }   /* STABLE / DISCONNECTED */
#endif
void hle_scePadGetReqState(R5900 *c) { RET(0); }                          /* COMPLETE */
void hle_scePadSetReqState(R5900 *c) { RET(0); }
void hle_scePadGetPortMax(R5900 *c) { RET(2); }
#ifdef _WIN32
void hle_scePadGetSlotMax(R5900 *c) { RET(!A0 && local_coop() ? 4 : 1); }
#else
void hle_scePadGetSlotMax(R5900 *c) { RET(1); }
#endif
void hle_scePadGetModVersion(R5900 *c) { RET(0x0400); }
void hle_scePadInfoMode(R5900 *c) {               /* (port, slot, term, offs) */
    int term = (int)A2, offs = (int32_t)A3;
    switch (term) {
    case 1: case 2: RET(7); return;               /* current ID / extended ID: DualShock */
    case 3: RET(1); return;                       /* current mode offset */
    case 4: RET(offs == -1 ? 2 : offs == 0 ? 4 : 7); return;
    }
    RET(0);
}
void hle_scePadSetMainMode(R5900 *c) { RET(1); }
void hle_scePadInfoAct(R5900 *c) { RET((int32_t)A2 == -1 ? 2 : 1); }
void hle_scePadSetActAlign(R5900 *c) { RET(1); }
void hle_scePadSetActDirect(R5900 *c) {           /* (port, slot, data[6]): the small motor on or off, the big one's strength */
#ifdef _WIN32
    if (pad_connected(A0, A1)) local_rumble(A1, ee_rd8(c, A2) & 1, ee_rd8(c, A2 + 1));
#elif !defined(__vita__)
    extern void pc_rumble(int, int); if (A0 == 0 && A1 == 0) pc_rumble(ee_rd8(c, A2) & 1, ee_rd8(c, A2 + 1));
#endif
    RET(1);
}
void hle_scePadInfoPressMode(R5900 *c) { RET(1); }
#ifdef _WIN32
static int pressure[4];
void hle_scePadEnterPressMode(R5900 *c) { if (!A0 && A1 < 4) pressure[A1] = 1; RET(1); }
void hle_scePadExitPressMode(R5900 *c) { if (!A0 && A1 < 4) pressure[A1] = 0; RET(1); }
#else
static int pad_press_mode;
void hle_scePadEnterPressMode(R5900 *c) { pad_press_mode = 1; RET(1); }
void hle_scePadExitPressMode(R5900 *c) { pad_press_mode = 0; RET(1); }
#endif
void hle_scePadSetButtonInfo(R5900 *c) { RET(1); }
void hle_scePadGetButtonMask(R5900 *c) { RET(-1); }
void hle_scePadSetVrefParam(R5900 *c) { RET(1); }
void hle_scePadSetWarningLevel(R5900 *c) { RET(0); }
uint16_t iop_pad_buttons = 0xffff;                /* active low */
uint8_t iop_pad_sticks[4] = {0x80, 0x80, 0x80, 0x80};
extern unsigned long long hw_frames;
/* CON_INPUT=file: scripted input for unattended tests. Each line: <frames> <buttons|-> [lx ly [rx ry]], buttons joined
 * with '+' from: select l3 r3 start up right down left l2 r2 l1 r1 triangle circle cross square.
 * "tap <n> <buttons> [period]" = n taps (4 frames down, rest up). "goto <line>" loops. Timing counts vblanks. */
typedef struct { int frames; uint16_t buttons; uint8_t lx, ly; char *wait; uint8_t rx, ry; } InStep;   /* rx, ry: distance from the middle (0x80), so 0 when not given */
int ee_text_seen(const char *sub, unsigned long long since);
static InStep *in_steps; static int in_n = -1;
static uint16_t in_parse_buttons(const char *t) {
    static const char *names[16] = {"select", "l3", "r3", "start", "up", "right", "down", "left", "l2", "r2", "l1", "r1", "triangle", "circle", "cross", "square"};
    uint16_t b = 0xffff; char tmp[256]; snprintf(tmp, sizeof tmp, "%s", t);
    for (char *tok = strtok(tmp, "+"); tok; tok = strtok(NULL, "+"))
        for (int i = 0; i < 16; i++) if (!strcmp(tok, names[i])) b &= (uint16_t)~(1u << i);
    return b;
}
int iop_script_on;                                /* a CON_INPUT script is running: the platform pad poll stays off */
static void in_load(void) {
    in_n = 0;
    const char *path = getenv("CON_INPUT");
    if (!path) return;
    FILE *f = fopen(path, "r");
    if (!f) { fprintf(stderr, "[iop] cannot open input script %s\n", path); return; }
    int cap = 0; char line[256];
    while (fgets(line, sizeof line, f)) {
        char w0[64] = "", w1[128] = "", w2[64] = "", w3[64] = "", w4[16] = "", w5[16] = "";
        if (line[0] == '#' || sscanf(line, "%63s %127s %63s %63s %15s %15s", w0, w1, w2, w3, w4, w5) < 2) continue;
        if (!strcmp(w0, "until")) {                /* until <text> <n>: unless the text was printed in the last 60 vblanks (slow targets draw rarely), repeat the previous n steps */
            if (in_n == cap) { cap = cap ? cap * 2 : 256; in_steps = realloc(in_steps, cap * sizeof *in_steps); } in_steps[in_n].rx = in_steps[in_n].ry = 0;
            for (char *q = w1; *q; q++) if (*q == '_') *q = ' ';
            in_steps[in_n].frames = -atoi(w2); in_steps[in_n].buttons = 0xffff; in_steps[in_n].lx = in_steps[in_n].ly = 0x80;
            in_steps[in_n].wait = strdup(w1); in_n++;
            continue;
        }
        if (!strcmp(w0, "skipunless")) {           /* skipunless <text> <n>: skip the next n steps unless the text was printed lately */
            if (in_n == cap) { cap = cap ? cap * 2 : 256; in_steps = realloc(in_steps, cap * sizeof *in_steps); } in_steps[in_n].rx = in_steps[in_n].ry = 0;
            for (char *q = w1; *q; q++) if (*q == '_') *q = ' ';
            in_steps[in_n].frames = -100000 - atoi(w2); in_steps[in_n].buttons = 0xffff; in_steps[in_n].lx = in_steps[in_n].ly = 0x80;
            in_steps[in_n].wait = strdup(w1); in_n++;
            continue;
        }
        if (!strcmp(w0, "waittext")) {             /* waittext <text, '_' for spaces> [timeout frames]: hold until printed */
            if (in_n == cap) { cap = cap ? cap * 2 : 256; in_steps = realloc(in_steps, cap * sizeof *in_steps); } in_steps[in_n].rx = in_steps[in_n].ry = 0;
            for (char *q = w1; *q; q++) if (*q == '_') *q = ' ';
            in_steps[in_n].frames = w2[0] ? atoi(w2) : 36000; in_steps[in_n].buttons = 0xffff; in_steps[in_n].lx = in_steps[in_n].ly = 0x80;
            in_steps[in_n].wait = strdup(w1); in_n++;
            continue;
        }
        int reps = 1, down = atoi(w0), up = 0; uint16_t bt; uint8_t lx = 0x80, ly = 0x80;
        if (!strcmp(w0, "tap")) { reps = atoi(w1); bt = in_parse_buttons(w2); down = 8; up = (w3[0] ? atoi(w3) : 16) - 8; }
        else { bt = !strcmp(w1, "-") ? 0xffff : in_parse_buttons(w1); if (w2[0]) { lx = (uint8_t)strtol(w2, 0, 16); ly = (uint8_t)strtol(w3, 0, 16); } }
        for (int r = 0; r < reps; r++)
            for (int k = 0; k < (up > 0 ? 2 : 1); k++) {
                if (in_n == cap) { cap = cap ? cap * 2 : 256; in_steps = realloc(in_steps, cap * sizeof *in_steps); } in_steps[in_n].rx = in_steps[in_n].ry = 0;
                in_steps[in_n].frames = k ? up : down; in_steps[in_n].buttons = k ? 0xffff : bt; in_steps[in_n].lx = lx; in_steps[in_n].ly = ly;
                if (w5[0]) { in_steps[in_n].rx = (uint8_t)(strtol(w4, 0, 16) ^ 0x80); in_steps[in_n].ry = (uint8_t)(strtol(w5, 0, 16) ^ 0x80); }
                in_steps[in_n].wait = NULL; in_n++;
            }
    }
    fclose(f);
    fprintf(stderr, "[iop] input script %s: %d steps\n", path, in_n);
    iop_script_on = in_n > 0;
}
static int in_apply(void) {
    static unsigned long long start; static int cur, at;
    if (in_n < 0) in_load();
    if (in_n == 0) return 0;
    if (!start) { start = hw_frames; at = 0; cur = 0; }
    unsigned long long t = hw_frames - start;
    for (;;) {
        if (cur >= in_n) break;
        InStep *st = &in_steps[cur];
        if (st->frames <= -100000) {               /* skipunless */
            int seen = ee_text_seen(st->wait, hw_frames > 60 ? hw_frames - 60 : 0);
            cur += 1 + (seen ? 0 : -100000 - st->frames);
            at = (int)t;
            continue;
        }
        if (st->frames < 0) {                      /* until */
            if (ee_text_seen(st->wait, hw_frames > 60 ? hw_frames - 60 : 0)) { fprintf(stderr, "[iop] input: saw \"%s\" at frame %llu\n", st->wait, hw_frames); cur++; }
            else cur += st->frames;
            if (cur < 0) cur = 0;
            at = (int)t;
            continue;
        }
        int done = t >= (unsigned long long)(at + st->frames);
        if (st->wait && !done && ee_text_seen(st->wait, hw_frames > 60 ? hw_frames - 60 : 0)) {
            fprintf(stderr, "[iop] input: saw \"%s\" at frame %llu\n", st->wait, hw_frames); done = 1; at = (int)t; cur++; continue; }
        if (st->wait && done) { void ee_text_dump(void); fprintf(stderr, "[iop] input: timed out waiting for \"%s\" at frame %llu\n", st->wait, hw_frames); ee_text_dump(); }
        if (!done) break;
        at += st->frames; cur++;
    }
    if (cur >= in_n) { iop_script_on = 0; return 0; }   /* script over: real controls again */
    { static int lg = -1, was = -1; if (lg < 0) lg = getenv("CON_INLOG") != NULL; if (lg && cur != was) { was = cur; const InStep *st = &in_steps[cur]; fprintf(stderr, "[in] vblank %llu: %d of %04x, left %02x %02x, right %02x %02x\n", hw_frames, st->frames, (uint16_t)~st->buttons, st->lx, st->ly, st->rx ^ 0x80, st->ry ^ 0x80); } }
    iop_pad_buttons = in_steps[cur].buttons; iop_pad_sticks[2] = in_steps[cur].lx; iop_pad_sticks[3] = in_steps[cur].ly;
    iop_pad_sticks[0] = in_steps[cur].rx ^ 0x80; iop_pad_sticks[1] = in_steps[cur].ry ^ 0x80;
    return 1;
}
void hle_scePadRead(R5900 *c) {                   /* (port, slot, data[32]) */
    uint8_t d[32] = {0};
    static int first = 1, autopress = -1;
    if (first) { first = 0; fprintf(stderr, "[iop] game reads the pad (port %d)\n", A0); }
    if (autopress < 0) autopress = getenv("CON_AUTOPRESS") ? atoi(getenv("CON_AUTOPRESS")) : 0;
    { extern void gs_frame_limit(void); if (A0 == 0 && A1 == 0) gs_frame_limit(); }
#ifdef _WIN32
    static uint8_t pc_d[4][32];
    extern int pc_nostep;
    if (!pad_connected(A0, A1)) { ee_write(c, A2, d, 32); RET(0); return; }
    if (pc_nostep) { ee_write(c, A2, pc_d[A1], 32); RET(!A1 || pc_d[A1][1] != 0); return; }
    /* Only P1 polls all devices and applies scripted input. */
    if (A1) goto pack_pad;
#elif !defined(__vita__)
    static uint8_t pc_d[32]; extern int pc_nostep; if (pc_nostep && A0 == 0 && A1 == 0) { ee_write(c, A2, pc_d, 32); RET(1); return; }      /* a picture between two steps (hle_fps.c) */
#endif
    if (A0 == 0 && A1 == 0) {                      /* in control of the character: no menu, shop, talk, film or loading (the rear pad counts only then) */
        extern void plat_pad_now(int playing); static int was = -1;
        int play = !ee_rd32(c, 0x483f14) && !ee_rd32(c, 0x483f1c) && !ee_rd8(c, 0x483f45) && !ee_rd32(c, 0x483f2c)    /* gamePause, gameControlPaused, interfaceOn, shopRunning */
                && !ee_rd32(c, 0x483f30) && !ee_rd8(c, 0x484318) && !ee_rd32(c, 0x484cd4) && !ee_rd32(c, 0x485ec4);      /* frontEndRunning, cutMode, gameLevelLoading, playerSelRunning */
        if (play != was) { static int k; was = play; if (k++ < 40) fprintf(stderr, "[pad] %s at vblank %llu\n", play ? "in play: the rear pad counts" : "menu, talk or loading: the rear pad does nothing", hw_frames); }
        plat_pad_now(play);
        static int cl = -1; static unsigned cn; if (cl < 0) cl = getenv("CON_CAMLOG") ? atoi(getenv("CON_CAMLOG")) : 0;   /* CON_CAMLOG=<n>: the camera, every n reads */
        uint32_t cam = ee_rd32(c, 0x484f50);
#ifdef CON_GXM
        { extern volatile int ev_turn; int s = cam ? (int)ee_rd32(c, cam + 60) : 0; ev_turn = !play ? -1 : s > 60 || s < -60; }      /* the camera turns ([event], gxm_be.inc) */
#endif
        if (cl && cam && cn++ % cl == 0) { uint32_t p = 0x34beb8 + 104 * ee_rd32(c, cam + 64); union { uint32_t u; float f; } x = {ee_rd32(c, p + 28)}, y = {ee_rd32(c, p + 32)}, z = {ee_rd32(c, cam + 156)};
            fprintf(stderr, "[cam] vblank %llu: play %d, raw pad %04x %02x %02x, buttons %x pressed %x, right stick %.2f %.2f, yaw %04x speed %d turning %d to %04x, +100 %d +156 %.2f locked %d, level flags %08x, mode %x\n", hw_frames, play,
                    (uint16_t)~iop_pad_buttons, iop_pad_sticks[0], iop_pad_sticks[1], ee_rd32(c, p + 8), ee_rd32(c, p + 12), x.f, y.f, ee_rd16(c, cam + 104), (int)ee_rd32(c, cam + 60), (int)ee_rd32(c, cam + 56), ee_rd16(c, cam + 138), (int)ee_rd32(c, cam + 100), z.f, ee_rd8(c, cam + 352), ee_rd32(c, 0x4844c0), ee_rd32(c, cam));
            float vm[12], ps[3]; for (int i = 0; i < 12; i++) { x.u = ee_rd32(c, 0x37ef00 + 4 * i); vm[i] = x.f; } for (int i = 0; i < 3; i++) { x.u = ee_rd32(c, 0x37ee80 + 4 * i); ps[i] = x.f; }
            fprintf(stderr, "[camv] vblank %llu: view %.2f %.2f %.2f | %.2f %.2f %.2f | %.2f %.2f %.2f, from %.1f %.1f %.1f\n", hw_frames, vm[0], vm[1], vm[2], vm[4], vm[5], vm[6], vm[8], vm[9], vm[10], ps[0], ps[1], ps[2]); } }
    if (in_apply()) {}
    else if (autopress == 1) {                         /* test aid: tap START, then CROSS, every 2 s */
        unsigned long long f = hw_frames % 240;
        iop_pad_buttons = f < 6 ? 0xfff7 : (f >= 120 && f < 126) ? 0xbfff : 0xffff;
    } else if (autopress == 2) {                  /* test aid: START, ~22 taps of RIGHT, CROSS, every 4 s */
        unsigned long long f = hw_frames % 240;
        iop_pad_buttons = f < 6 ? 0xfff7 : (f >= 20 && f < 200 && f % 8 < 3) ? 0xffdf : (f >= 220 && f < 226) ? 0xbfff : 0xffff;
    } else if (autopress == 3) {                  /* test aid (in game): walk with the left stick, attack with CROSS */
        unsigned long long f = hw_frames % 600;
        static const uint8_t dir[4][2] = {{0x80, 0x00}, {0xff, 0x80}, {0x80, 0xff}, {0x00, 0x80}};
        iop_pad_sticks[2] = dir[(hw_frames / 600) % 4][0]; iop_pad_sticks[3] = dir[(hw_frames / 600) % 4][1];
        iop_pad_buttons = (f % 60 < 4) ? 0xbfff : 0xffff;
    }
#ifdef _WIN32
pack_pad:;
    int pad_press_mode = pressure[A1];
#else
    if (A0 != 0 || A1 != 0) { ee_write(c, A2, d, 32); RET(0); return; }
#endif
    d[1] = pad_press_mode ? 0x79 : 0x73;          /* DualShock 2: pressure mode / analog mode */
#ifdef _WIN32
    uint16_t buttons = A1 ? (uint16_t)~local_pad[A1].buttons : iop_pad_buttons;
    d[2] = (uint8_t)buttons; d[3] = (uint8_t)(buttons >> 8);
    memcpy(d + 4, A1 ? local_pad[A1].sticks : iop_pad_sticks, 4);
#else
    d[2] = (uint8_t)iop_pad_buttons; d[3] = (uint8_t)(iop_pad_buttons >> 8);
    memcpy(d + 4, iop_pad_sticks, 4);
#endif
    if (pad_press_mode) {                         /* pressures: right left up down, triangle circle cross square, L1 R1 L2 R2 */
        static const uint16_t bit[12] = {0x20, 0x80, 0x10, 0x40, 0x1000, 0x2000, 0x4000, 0x8000, 0x400, 0x800, 0x100, 0x200};
#ifdef _WIN32
        for (int i = 0; i < 12; i++) d[8 + i] = (buttons & bit[i]) ? 0 : 0xff;
#else
        for (int i = 0; i < 12; i++) d[8 + i] = (iop_pad_buttons & bit[i]) ? 0 : 0xff;
#endif
    }
#ifdef _WIN32
    memcpy(pc_d[A1], d, 32);
#elif !defined(__vita__)
    memcpy(pc_d, d, 32);
#endif
    ee_write(c, A2, d, 32);
    RET(1);
}

/* ---------------- multitap ---------------- */
void hle_sceMtapInit(R5900 *c) { RET(1); }
void hle_sceMtapPortOpen(R5900 *c) { RET(1); }
void hle_sceMtapPortClose(R5900 *c) { RET(1); }
#ifdef _WIN32
void hle_sceMtapGetConnection(R5900 *c) { RET(!A0 && local_coop()); }
#else
void hle_sceMtapGetConnection(R5900 *c) { RET(0); }
#endif
void hle_sceMtapChangeThreadPriority(R5900 *c) { RET(0); }

/* ---------------- memory card: slot 1 is a formatted 8 MB card kept in the folder memcard/ ----------------
 * Each call does its work at once and leaves the result for sceMcSync, like the real asynchronous API. */
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef _WIN32
#include <direct.h>
#define mc_mkdir(p) _mkdir(p)
#else
#define mc_mkdir(p) mkdir(p, 0777)
#endif
static int mc_pending, mc_cmd, mc_result, mc_seen_card;
static char mc_cwd[256] = "/";
static FILE *mc_fd[16];
#define MC_NOCARD (-10)
#define MC_NOENTRY (-4)
static void mc_req(int cmd, int result) {
    static int n;
    if (k_verbose >= 2 || (k_verbose && n++ < 30)) fprintf(stderr, "[iop] memory card command %d -> %d\n", cmd, result);
    mc_pending = 1; mc_cmd = cmd; mc_result = result;
}
#ifdef __vita__
#define MC_ROOT "ux0:data/conr/memcard"
#else
#define MC_ROOT "memcard"
#endif
static void mc_root(char *out, int n) { snprintf(out, n, MC_ROOT); mc_mkdir(out); }
/* memory card path (absolute or relative to the current directory) -> host path */
static void mc_path(R5900 *c, uint32_t namep, char *out, int n) {
    char name[256], full[512], root[64];
    ee_str(c, namep, name, sizeof name);
    if (name[0] == '/') snprintf(full, sizeof full, "%s", name);
    else snprintf(full, sizeof full, "%s%s%s", mc_cwd, mc_cwd[strlen(mc_cwd) - 1] == '/' ? "" : "/", name);
    mc_root(root, sizeof root);
    snprintf(out, n, "%s%s", root, full);
}
static int is_dir(const char *p) { struct stat st; return !stat(p, &st) && S_ISDIR(st.st_mode); }

void hle_sceMcInit(R5900 *c) { RET(0); }
void hle_sceMcEnd(R5900 *c) { RET(0); }
void hle_sceMcChangeThreadPriority(R5900 *c) { RET(0); }
void hle_sceMcGetSlotMax(R5900 *c) { RET(1); }
void hle_sceMcGetInfo(R5900 *c) {                 /* (port, slot, type*, free*, format*) */
    if (A0 != 0) { if (A2) ee_wr32(c, A2, 0); mc_req(1, MC_NOCARD); RET(0); return; }
    if (A2) ee_wr32(c, A2, 2);                    /* PS2 memory card */
    if (A3) ee_wr32(c, A3, 7800);                 /* free space in KB clusters */
    if (T0) ee_wr32(c, T0, 1);                    /* formatted */
    mc_req(1, mc_seen_card ? 0 : -1);             /* first time: "a formatted card was inserted" */
    mc_seen_card = 1;
    RET(0);
}
void hle_sceMcOpen(R5900 *c) {                    /* (port, slot, name, mode) */
    char p[512]; mc_path(c, A2, p, sizeof p);
    int mode = (int)A3, fd;
    for (fd = 0; fd < 16 && mc_fd[fd]; fd++) {}
    if (fd == 16) { mc_req(2, -7); RET(0); return; }
    FILE *f = fopen(p, "r+b");
    if (!f && (mode & 0x200)) f = fopen(p, "w+b");
    if (!f && !(mode & 2)) f = fopen(p, "rb");
    if (!f) { mc_req(2, MC_NOENTRY); RET(0); return; }
    mc_fd[fd] = f;
    if (k_verbose) fprintf(stderr, "[iop] memory card open %s (mode %x) -> fd %d\n", p, mode, fd);
    mc_req(2, fd); RET(0);
}
void hle_sceMcClose(R5900 *c) { if (A0 < 16 && mc_fd[A0]) { fclose(mc_fd[A0]); mc_fd[A0] = 0; mc_req(3, 0); } else mc_req(3, MC_NOENTRY); RET(0); }
void hle_sceMcSeek(R5900 *c) {                    /* (fd, offset, whence) */
    if (A0 >= 16 || !mc_fd[A0]) { mc_req(4, MC_NOENTRY); RET(0); return; }
    fseek(mc_fd[A0], (int32_t)A1, (int)A2);
    mc_req(4, (int)ftell(mc_fd[A0])); RET(0);
}
void hle_sceMcRead(R5900 *c) {                    /* (fd, buf, size) */
    if (A0 >= 16 || !mc_fd[A0]) { mc_req(5, MC_NOENTRY); RET(0); return; }
    uint8_t *tmp = malloc(A2 ? A2 : 1);
    int n = (int)fread(tmp, 1, A2, mc_fd[A0]);
    if (n > 0) ee_write(c, A1, tmp, n);
    free(tmp);
    mc_req(5, n); RET(0);
}
void hle_sceMcWrite(R5900 *c) {                   /* (fd, buf, size) */
    if (A0 >= 16 || !mc_fd[A0]) { mc_req(6, MC_NOENTRY); RET(0); return; }
    uint8_t *tmp = malloc(A2 ? A2 : 1);
    for (uint32_t i = 0; i < A2; i++) tmp[i] = ee_rd8(c, A1 + i);
    int n = (int)fwrite(tmp, 1, A2, mc_fd[A0]);
    free(tmp);
    mc_req(6, n); RET(0);
}
void hle_sceMcFlush(R5900 *c) { if (A0 < 16 && mc_fd[A0]) fflush(mc_fd[A0]); mc_req(10, 0); RET(0); }
void hle_sceMcMkdir(R5900 *c) {                   /* (port, slot, name) */
    char p[512]; mc_path(c, A2, p, sizeof p);
    if (is_dir(p)) { mc_req(11, MC_NOENTRY); RET(0); return; }
    mc_req(11, mc_mkdir(p) == 0 ? 0 : MC_NOENTRY); RET(0);
}
void hle_sceMcChdir(R5900 *c) {                   /* (port, slot, newdir, olddir out) */
    char name[256], p[512];
    if (A3) for (int i = 0; i <= (int)strlen(mc_cwd); i++) ee_wr8(c, A3 + i, mc_cwd[i]);
    ee_str(c, A2, name, sizeof name);
    mc_path(c, A2, p, sizeof p);
    if (!is_dir(p)) { mc_req(12, MC_NOENTRY); RET(0); return; }
    if (name[0] == '/') snprintf(mc_cwd, sizeof mc_cwd, "%s", name);
    else if (!strcmp(name, "..")) { char *s2 = strrchr(mc_cwd, '/'); if (s2 && s2 != mc_cwd) *s2 = 0; else strcpy(mc_cwd, "/"); }
    else if (strcmp(name, ".")) { size_t l = strlen(mc_cwd); snprintf(mc_cwd + l, sizeof mc_cwd - l, "%s%s", mc_cwd[l - 1] == '/' ? "" : "/", name); }
    mc_req(12, 0); RET(0);
}
static int wild(const char *p, const char *s) {
    if (!*p) return !*s;
    if (*p == '*') return wild(p + 1, s) || (*s && wild(p, s + 1));
    if (*s && (*p == '?' || toupper((unsigned char)*p) == toupper((unsigned char)*s))) return wild(p + 1, s + 1);
    return 0;
}
static void mc_entry(R5900 *c, uint32_t at, const char *name, uint32_t size, int dir, time_t t) {      /* t: when it was written; the game shows it beside the save */
    struct tm wr = local_tm(t), *tm = &wr;
    uint8_t e[64] = {0};
    uint8_t dt[8] = {0, (uint8_t)tm->tm_sec, (uint8_t)tm->tm_min, (uint8_t)tm->tm_hour, (uint8_t)tm->tm_mday, (uint8_t)(tm->tm_mon + 1),
                     (uint8_t)((tm->tm_year + 1900) & 0xff), (uint8_t)((tm->tm_year + 1900) >> 8)};
    memcpy(e, dt, 8); memcpy(e + 8, dt, 8);
    memcpy(e + 16, &size, 4);
    uint16_t attr = dir ? 0x8427 : 0x8497; memcpy(e + 20, &attr, 2);
    strncpy((char *)e + 32, name, 31);
    ee_write(c, at, e, 64);
}
void hle_sceMcGetDir(R5900 *c) {                  /* (port, slot, pattern, mode, maxent, table) */
    char pat[256], p[512], dirp[512];
    uint32_t maxent = T0, table = T1;
    if (A3 != 0) { mc_req(13, 0); RET(0); return; }          /* continuation: everything was returned at once */
    ee_str(c, A2, pat, sizeof pat);
    mc_path(c, A2, p, sizeof p);
    char *slash = strrchr(p, '/');
    const char *mask = slash ? slash + 1 : p;
    snprintf(dirp, sizeof dirp, "%.*s", slash ? (int)(slash - p) : 0, p);
    int n = 0;
    DIR *d = opendir(dirp[0] ? dirp : MC_ROOT);
    if (!d) { mc_req(13, MC_NOENTRY); RET(0); return; }
    int sub = strcmp(dirp, MC_ROOT) != 0;
    struct dirent *de;
    for (int k = 0; sub && k < 2 && (uint32_t)n < maxent; k++)   /* PS2 folders list . and ..; the Vita's readdir omits them */
        if (wild(mask, k ? ".." : ".")) mc_entry(c, table + 64 * n++, k ? ".." : ".", 0, 1, time(0));
    while ((de = readdir(d)) && (uint32_t)n < maxent) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        if (!wild(mask, de->d_name)) continue;
        char fp[800]; struct stat st;
        snprintf(fp, sizeof fp, "%s/%s", dirp, de->d_name);
        if (stat(fp, &st)) { if (k_verbose) fprintf(stderr, "[iop] memory card stat %s failed\n", fp); continue; }
        if (k_verbose) fprintf(stderr, "[iop] memory card entry %s %d\n", de->d_name, (int)st.st_size);
        mc_entry(c, table + 64 * n, de->d_name, S_ISDIR(st.st_mode) ? 0 : (uint32_t)st.st_size, S_ISDIR(st.st_mode), st.st_mtime);
        n++;
    }
    closedir(d);
    if (k_verbose) fprintf(stderr, "[iop] memory card list %s -> %d entries\n", pat, n);
    mc_req(13, n); RET(0);
}
void hle_sceMcSetFileInfo(R5900 *c) { mc_req(14, 0); RET(0); }
void hle_sceMcDelete(R5900 *c) {
    char p[512]; mc_path(c, A2, p, sizeof p);
    int r = is_dir(p) ? rmdir(p) : remove(p);
    mc_req(15, r == 0 ? 0 : MC_NOENTRY); RET(0);
}
void hle_sceMcFormat(R5900 *c) { mc_req(16, 0); RET(0); }
void hle_sceMcUnformat(R5900 *c) { mc_req(17, 0); RET(0); }
void hle_sceMcGetEntSpace(R5900 *c) { mc_req(18, 0x200); RET(0); }
void hle_sceMcRename(R5900 *c) {                  /* (port, slot, old, new name) */
    char a[512], b[512], nn[256];
    mc_path(c, A2, a, sizeof a);
    ee_str(c, A3, nn, sizeof nn);
    snprintf(b, sizeof b, "%s", a);
    char *sl = strrchr(b, '/'); if (sl) snprintf(sl + 1, sizeof b - (sl + 1 - b), "%s", nn);
    mc_req(19, rename(a, b) == 0 ? 0 : MC_NOENTRY); RET(0);
}
void hle_sceMcSync(R5900 *c) {                    /* (mode, cmd*, result*) */
    if (!mc_pending) { RET(-1); return; }
    if (A1) ee_wr32(c, A1, mc_cmd);
    if (A2) ee_wr32(c, A2, mc_result);
    mc_pending = 0;
    RET(1);
}

/* ---------------- debug console (Deci2 TTY): printed to stdout ---------------- */
void hle_sceTtyWrite(R5900 *c) {                  /* (buf, len) */
    for (uint32_t i = 0; i < A1; i++) fputc(ee_rd8(c, A0 + i), stdout);
    RET(A1);
}
void hle_sceTtyRead(R5900 *c) { RET(0); }

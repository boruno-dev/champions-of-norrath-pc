/*
 * Runs small IOP modules (IRX) as they are: an R3000 interpreter over iop_ram, with the module's
 * imports (libsd, thbase, sifcmd, ...) answered natively. Used for the game's own stream module
 * HELLO.IRX, which feeds music and speech into SPU voices from an IOP alarm. Its code is short
 * and only runs at RPC calls and alarm ticks, so interpretation costs next to nothing.
 *
 * The module is linked at load time (R_MIPS_32/26/HI16/LO16 relocations against the load base).
 * Import stubs are recognised by address: reaching one runs the native function and returns.
 * Threads are not modelled: StartThread runs the thread's entry at once, sceSifRpcLoop returns,
 * DelayThread returns at once. SetAlarm handlers run from the SPU mixer thread on the sample
 * clock (36.864 MHz IOP ticks = 768 per 48 kHz sample). Callers hold audio_lock.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>

extern pthread_mutex_t audio_lock;
uint8_t *iop_mem(uint32_t a, uint32_t n);         /* iop.c */
void sd_set_param(uint32_t e, uint32_t v);         /* spu2.c */
uint32_t sd_get_param(uint32_t e);
void sd_set_switch(uint32_t e, uint32_t v);
uint32_t sd_get_switch(uint32_t e);
void sd_set_addr(uint32_t e, uint32_t a);
uint32_t sd_get_addr(uint32_t e);
void sd_trans(int write, uint8_t *mem, uint32_t spu_addr, uint32_t size);
extern int k_verbose;

#define RET_MAGIC 0x1ffff0u
#define NIMP 64
static struct { uint32_t addr; char lib[9]; int idx; } imps[NIMP];
static int nimp; static uint32_t imp_lo = 1, imp_hi;                /* the stubs lie together: few addresses need the search */
static uint32_t gp_reg[32], hi, lo, pc;

typedef struct { uint32_t sid, func, buf; } RpcServ;
static RpcServ servs[4]; static int nserv;
static struct { uint32_t handler, arg; uint64_t due; int on; } alarm_;
static uint32_t thread_entry;

static uint8_t *ram_;                                               /* IOP RAM, 2 MB (iop.c): every address wraps in it, as iop_mem's do */
#define IR(a, al) (ram_ + ((a) & 0x1fffff & ~(uint32_t)((al) - 1)))
static inline uint32_t rd32(uint32_t a) { return *(uint32_t *)IR(a, 4); }
static inline void wr32(uint32_t a, uint32_t v) { *(uint32_t *)IR(a, 4) = v; }
static inline uint8_t rd8(uint32_t a) { return *IR(a, 1); }
static inline void wr8(uint32_t a, uint8_t v) { *IR(a, 1) = v; }
static inline uint16_t rd16(uint32_t a) { return *(uint16_t *)IR(a, 2); }
static inline void wr16(uint32_t a, uint16_t v) { *(uint16_t *)IR(a, 2) = v; }

static void run(uint32_t entry);

static void iop_printf(void) {
    if (k_verbose < 2) return;
    char fmt[200]; int k = 0;
    for (uint32_t a = gp_reg[4]; k < 199 && (fmt[k] = (char)rd8(a)); a++, k++) {}
    fmt[k] = 0;
    fprintf(stderr, "[irx] "); fprintf(stderr, fmt, gp_reg[5], gp_reg[6], gp_reg[7]);
}

/* native import: returns value for v0 */
static uint32_t do_import(int i) {
    uint32_t *r = gp_reg, a0 = r[4], a1 = r[5], a2 = r[6], a3 = r[7];
    const char *lib = imps[i].lib; int n = imps[i].idx;
    if (!strcmp(lib, "libsd")) switch (n) {
        case 5: sd_set_param(a0, a1); return 0;
        case 6: return sd_get_param(a0);
        case 7: sd_set_switch(a0, a1); return 0;
        case 8: return sd_get_switch(a0);
        case 9: sd_set_addr(a0, a1); return 0;
        case 10: return sd_get_addr(a0);
        case 17: {                                      /* sceSdVoiceTrans(ch, mode, iop, spu, size) */
            uint32_t size = rd32(r[29] + 16);
            uint8_t *m = iop_mem(a2, size);
            if (m) sd_trans(!(a1 & 1), m, a3, size);
            return size;
        }
        case 19: return 1;                              /* sceSdVoiceTransStatus: done */
    }
    if (!strcmp(lib, "intrman")) return 0;
    if (!strcmp(lib, "stdio")) { iop_printf(); return 0; }
    if (!strcmp(lib, "sysclib")) {
        if (n == 14) { for (uint32_t k = 0; k < a2; k++) wr8(a0 + k, (uint8_t)a1); return a0; }
        return 0;
    }
    if (!strcmp(lib, "sifcmd")) {
        if (n == 17 && nserv < 4) { servs[nserv].sid = a1; servs[nserv].func = a2; servs[nserv].buf = a3; nserv++; }
        return 0;
    }
    if (!strcmp(lib, "thbase")) switch (n) {
        case 4: thread_entry = rd32(a0 + 8); return 1;
        case 6: if (thread_entry) { uint32_t save[32]; memcpy(save, r, sizeof save); r[4] = a1; run(thread_entry); memcpy(r, save, sizeof save); } return 0;
        case 20: return 1;
        case 33: return 0;
        case 35: alarm_.handler = a1; alarm_.arg = a2; alarm_.on = 1; alarm_.due = 0; {
            extern uint64_t spu_samples; alarm_.due = spu_samples * 768 + rd32(a0); } return 0;
        case 37: if (alarm_.handler == a0) alarm_.on = 0; return 0;
        case 39: wr32(a1, (uint32_t)((uint64_t)a0 * 36864 / 1000)); wr32(a1 + 4, 0); return 0;
    }
    if (!strcmp(lib, "modload")) return (uint32_t)-1;
    fprintf(stderr, "[irx] import %s#%d not provided\n", lib, n);
    return 0;
}

int64_t iopm_steps;
static void run(uint32_t entry) {
    uint32_t *r = gp_reg;
    uint32_t save_ra = r[31];
    r[31] = RET_MAGIC; pc = entry;
    uint32_t npc = pc + 4;
    for (int64_t guard = 0; guard < 50000000; guard++) {
        if (pc == RET_MAGIC) break;
        int im = -1;
        if (pc - imp_lo <= imp_hi - imp_lo) for (int k = 0; k < nimp; k++) if (imps[k].addr == pc) { im = k; break; }
        if (im >= 0) { r[2] = do_import(im); pc = r[31]; npc = pc + 4; r[0] = 0; continue; }
        uint32_t w = rd32(pc);
        uint32_t op = w >> 26, rs = (w >> 21) & 31, rt = (w >> 16) & 31, rd = (w >> 11) & 31, sa = (w >> 6) & 31;
        int32_t imm = (int16_t)w; uint32_t uimm = w & 0xffff;
        uint32_t next = npc + 4, tgt = 0; int br = 0;
        iopm_steps++;
        switch (op) {
        case 0:
            switch (w & 63) {
            case 0: r[rd] = r[rt] << sa; break;
            case 2: r[rd] = r[rt] >> sa; break;
            case 3: r[rd] = (uint32_t)((int32_t)r[rt] >> sa); break;
            case 4: r[rd] = r[rt] << (r[rs] & 31); break;
            case 6: r[rd] = r[rt] >> (r[rs] & 31); break;
            case 7: r[rd] = (uint32_t)((int32_t)r[rt] >> (r[rs] & 31)); break;
            case 8: tgt = r[rs]; br = 1; break;
            case 9: tgt = r[rs]; br = 1; r[rd] = npc + 4; break;
            case 12: case 13: break;                                       /* syscall/break */
            case 16: r[rd] = hi; break; case 17: hi = r[rs]; break;
            case 18: r[rd] = lo; break; case 19: lo = r[rs]; break;
            case 24: { int64_t p = (int64_t)(int32_t)r[rs] * (int32_t)r[rt]; lo = (uint32_t)p; hi = (uint32_t)(p >> 32); break; }
            case 25: { uint64_t p = (uint64_t)r[rs] * r[rt]; lo = (uint32_t)p; hi = (uint32_t)(p >> 32); break; }
            case 26: if (r[rt] && !((int32_t)r[rs] == INT32_MIN && (int32_t)r[rt] == -1)) { lo = (uint32_t)((int32_t)r[rs] / (int32_t)r[rt]); hi = (uint32_t)((int32_t)r[rs] % (int32_t)r[rt]); } break;
            case 27: if (r[rt]) { lo = r[rs] / r[rt]; hi = r[rs] % r[rt]; } break;
            case 32: case 33: r[rd] = r[rs] + r[rt]; break;
            case 34: case 35: r[rd] = r[rs] - r[rt]; break;
            case 36: r[rd] = r[rs] & r[rt]; break;
            case 37: r[rd] = r[rs] | r[rt]; break;
            case 38: r[rd] = r[rs] ^ r[rt]; break;
            case 39: r[rd] = ~(r[rs] | r[rt]); break;
            case 42: r[rd] = (int32_t)r[rs] < (int32_t)r[rt]; break;
            case 43: r[rd] = r[rs] < r[rt]; break;
            default: fprintf(stderr, "[irx] unknown special %08x at %x\n", w, pc);
            }
            break;
        case 1: {
            int cond = (rt & 1) ? (int32_t)r[rs] >= 0 : (int32_t)r[rs] < 0;
            if (rt & 16) r[31] = npc + 4;
            if (cond) { tgt = npc + (imm << 2); br = 1; }
            break;
        }
        case 2: tgt = (npc & 0xf0000000) | ((w & 0x3ffffff) << 2); br = 1; break;
        case 3: tgt = (npc & 0xf0000000) | ((w & 0x3ffffff) << 2); br = 1; r[31] = npc + 4; break;
        case 4: if (r[rs] == r[rt]) { tgt = npc + (imm << 2); br = 1; } break;
        case 5: if (r[rs] != r[rt]) { tgt = npc + (imm << 2); br = 1; } break;
        case 6: if ((int32_t)r[rs] <= 0) { tgt = npc + (imm << 2); br = 1; } break;
        case 7: if ((int32_t)r[rs] > 0) { tgt = npc + (imm << 2); br = 1; } break;
        case 8: case 9: r[rt] = r[rs] + (uint32_t)imm; break;
        case 10: r[rt] = (int32_t)r[rs] < imm; break;
        case 11: r[rt] = r[rs] < (uint32_t)imm; break;
        case 12: r[rt] = r[rs] & uimm; break;
        case 13: r[rt] = r[rs] | uimm; break;
        case 14: r[rt] = r[rs] ^ uimm; break;
        case 15: r[rt] = uimm << 16; break;
        case 16: break;                                                    /* cop0 */
        case 32: r[rt] = (uint32_t)(int8_t)rd8(r[rs] + imm); break;
        case 33: r[rt] = (uint32_t)(int16_t)rd16(r[rs] + imm); break;
        case 34: { uint32_t a = r[rs] + imm, sh = (a & 3) * 8, m = rd32(a); r[rt] = (r[rt] & (0x00ffffffu >> sh)) | (m << (24 - sh)); break; }  /* lwl */
        case 35: r[rt] = rd32(r[rs] + imm); break;
        case 36: r[rt] = rd8(r[rs] + imm); break;
        case 37: r[rt] = rd16(r[rs] + imm); break;
        case 38: { uint32_t a = r[rs] + imm, sh = (a & 3) * 8, m = rd32(a); r[rt] = (r[rt] & (0xffffff00u << (24 - sh))) | (m >> sh); break; }   /* lwr */
        case 40: wr8(r[rs] + imm, (uint8_t)r[rt]); break;
        case 41: wr16(r[rs] + imm, (uint16_t)r[rt]); break;
        case 42: { uint32_t a = r[rs] + imm, sh = (a & 3) * 8, m = rd32(a); wr32(a, (m & (0xffffff00u << sh)) | (r[rt] >> (24 - sh))); break; }  /* swl */
        case 43: wr32(r[rs] + imm, r[rt]); break;
        case 46: { uint32_t a = r[rs] + imm, sh = (a & 3) * 8, m = rd32(a); wr32(a, (m & (0x00ffffffu >> (24 - sh))) | (r[rt] << sh)); break; } /* swr */
        default: fprintf(stderr, "[irx] unknown op %08x at %x\n", w, pc);
        }
        r[0] = 0;
        pc = npc; npc = br ? tgt : next;
    }
    r[31] = save_ra;
}

static uint32_t call(uint32_t fn, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
    uint32_t *r = gp_reg;
    uint32_t sp = r[29];
    r[29] = 0x1fe000; r[4] = a0; r[5] = a1; r[6] = a2; r[7] = a3;
    run(fn);
    r[29] = sp;
    return r[2];
}

/* ---------------- loader ---------------- */
static uint32_t le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }

/* links an IRX image at base and runs its start(); returns 0 if it is not a usable IRX */
int iopm_load(const char *name, const uint8_t *d, uint32_t size, uint32_t base) {
    ram_ = iop_mem(0, 4);
    if (size < 52 || le32(d) != 0x464c457f || le16(d + 16) != 0xff80) return 0;
    uint32_t shoff = le32(d + 32); int shnum = le16(d + 48);
    uint32_t entry = le32(d + 24), img_end = 0;
    const uint8_t *sh = d + shoff;
    for (int i = 0; i < shnum; i++) {                 /* copy PROGBITS, zero NOBITS */
        const uint8_t *s = sh + i * 40;
        uint32_t type = le32(s + 4), flags = le32(s + 8), addr = le32(s + 12), off = le32(s + 16), sz = le32(s + 20);
        if (!(flags & 2)) continue;                    /* SHF_ALLOC */
        uint8_t *m = iop_mem(base + addr, sz);
        if (!m) return 0;
        if (type == 8) memset(m, 0, sz); else memcpy(m, d + off, sz);
        if (addr + sz > img_end) img_end = addr + sz;
    }
    for (int i = 0; i < shnum; i++) {                 /* relocations (REL against the image) */
        const uint8_t *s = sh + i * 40;
        if (le32(s + 4) != 9) continue;
        uint32_t off = le32(s + 16), sz = le32(s + 20), tsec = le32(s + 28);
        uint32_t taddr = le32(sh + tsec * 40 + 12);
        for (uint32_t k = 0; k < sz; k += 8) {
            uint32_t ro = le32(d + off + k), type = d[off + k + 4] & 255, a = base + taddr + ro;
            uint32_t w = rd32(a);
            if (type == 2) wr32(a, w + base);
            else if (type == 4) wr32(a, (w & 0xfc000000u) | (((w & 0x3ffffff) + (base >> 2)) & 0x3ffffff));
            else if (type == 5) {                      /* HI16: pair with the next LO16 */
                uint32_t lo_w = 0;
                for (uint32_t j = k + 8; j < sz; j += 8) if ((d[off + j + 4] & 255) == 6) { lo_w = rd32(base + taddr + le32(d + off + j)); break; }
                uint32_t v = ((w & 0xffff) << 16) + (uint32_t)(int16_t)lo_w + base;
                wr32(a, (w & 0xffff0000u) | (((v + 0x8000) >> 16) & 0xffff));
            } else if (type == 6) wr32(a, (w & 0xffff0000u) | ((w + base) & 0xffff));
        }
    }
    /* import tables: 0x41e00000, 0, version, name[8], then (jr ra; li zero, n) pairs */
    for (uint32_t a = 0; a + 20 < img_end; a += 4) {
        if (rd32(base + a) != 0x41e00000u || rd32(base + a + 4) != 0) continue;
        char lib[9]; for (int k = 0; k < 8; k++) lib[k] = (char)rd8(base + a + 12 + k); lib[8] = 0;
        uint32_t j = a + 20;
        while (rd32(base + j) == 0x03e00008u && nimp < NIMP) {
            imps[nimp].addr = base + j; memcpy(imps[nimp].lib, lib, 9); imps[nimp].idx = rd32(base + j + 4) & 0xffff; if (!nimp || base + j < imp_lo) imp_lo = base + j; if (!nimp || base + j > imp_hi) imp_hi = base + j; nimp++;
            j += 8;
        }
        a = j;
    }
    fprintf(stderr, "[iop] %s: running the module itself (%u bytes at %06x, %d imports)\n", name, img_end, base, nimp);
    pthread_mutex_lock(&audio_lock);
    call(base + entry, 0, 0, 0, 0);
    pthread_mutex_unlock(&audio_lock);
    return 1;
}

/* RPC to a server the module registered: copies send data to its buffer, runs the handler and
   copies the answer back. Returns 0 if no module serves sid. */
int iopm_rpc(uint32_t sid, uint32_t fno, const uint8_t *send, uint32_t ssize, uint8_t *recv, uint32_t rsize) {
    for (int i = 0; i < nserv; i++) {
        if (servs[i].sid != sid) continue;
        extern void audio_lock_ee(void); extern int audio_tag; audio_tag = 31; audio_lock_ee();
        uint8_t *b = iop_mem(servs[i].buf, ssize);
        if (b && ssize) memcpy(b, send, ssize);
        uint32_t ret = call(servs[i].func, fno, servs[i].buf, ssize, 0);
        uint8_t *rp = iop_mem(ret, rsize);
        if (recv && rsize) { if (rp) memcpy(recv, rp, rsize); else memset(recv, 0, rsize); }
        pthread_mutex_unlock(&audio_lock);
        return 1;
    }
    return 0;
}

/* called with audio_lock held, every few samples */
void iopm_alarms(uint64_t now_samples) {
    uint64_t now = now_samples * 768;
    for (int n = 0; alarm_.on && now >= alarm_.due && n < 4; n++) {
        uint32_t next = call(alarm_.handler, alarm_.arg, 0, 0, 0);
        if (!next) { alarm_.on = 0; break; }
        alarm_.due += next;
        if (alarm_.due + 768 * 4800 < now) alarm_.due = now;     /* fell far behind: resync */
    }
}

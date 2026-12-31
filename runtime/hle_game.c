/* Native versions of hot game functions (22 Dec). tools/hle_patch.py renames the generated function to f_<addr>_gen and puts a
   wrapper in its place: the native version runs when it can (it returns 1), else the generated one. Each one does exactly what
   the generated code does to memory and to the registers the game reads after the call (v0); the caller-saved temporaries it
   leaves differ (dead after a call in GCC-compiled code). Floats: the same operations in the same order, and the ARM build
   already runs EE floats as plain IEEE floats (ee.h ee_fopF), so the results are the same bit for bit.
   CON_HLEGCHECK=1: run the generated function as well and compare v0 ("[hlegame]" lines). CON_NOHLEG=1: always the generated one. */
#ifdef _WIN32
#include "local_pad.h"
#endif
#ifdef __vita__
#include <psp2/kernel/threadmgr.h>
#else
#define sceKernelDelayThread(us) ((void)(us))
#endif
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include "ee.h"

/* ---- a save loaded from the pause menu. 24 Dec, seen on the Vita: the game froze. loadPlayerLumps keeps the heroes' pieces of SELECT.LMP that are in
   memory when the classes stay the same, but the pieces also go by the looks (Player + 32..35: head, hair, skin). For a hero of the same class with
   other looks Player::Player then missed a piece and loaded all of SELECT.LMP: 11 MB, no room, to address 0. Now other looks load the pieces
   again, the way the game does it for another class. */
static int looks_new;
int hle_loadPlayerLumps(R5900 *c) {
    static int8_t had[4][4]; int n = (int)ee_rd32(c, (uint32_t)c->r[28] - 13496); looks_new = 0;
    for (int i = 0; i < n && i < 4; i++) for (int k = 0; k < 4; k++) {
        int8_t v = (int8_t)ee_rd8(c, 0x408600 + i * 23984 + 32 + k);
        if (v != had[i][k] && v != -1) looks_new = 1;           /* -1: there is no such piece (loadPlayerLumps writes it) */
        had[i][k] = v; }
    fprintf(stderr, "[looks] %d heroes, the first %d %d %d %d: %s\n", n, had[0][0], had[0][1], had[0][2], had[0][3], looks_new ? "new" : "as before");
    return 0;
}
int hle_playerCheckArmorCacheRaces(R5900 *c) {     /* asked by loadPlayerLumps only: may the pieces in memory stay? 0: load them all again */
    if (!looks_new) return 0;
    looks_new = 0; if (getenv("CON_NOLOOKS")) return 0;
    c->r[2] = 0; return 1;
}

/* ---- setjmp / longjmp. 23 Dec, seen on the Vita: after the elevator of Kelethin a wall stood where the map should be. megatileGenerate
   tries layouts and longjmps back to its start from anywhere below when one fails; the generated longjmp only returned to its caller, which went on
   with the registers of the start: the first failed try became the map. The SDK's own setjmp leaves out d8-d15, which its callers own. */
#ifdef __arm__
uint32_t ee_jb[32];
__attribute__((naked, noinline)) int ee_setjmp(uint32_t *b) {
    __asm__("mov ip, sp\n stmia r0!, {r4-r11, ip, lr}\n vstmia r0, {d8-d15}\n mov r0, #0\n bx lr\n");
}
__attribute__((naked, noinline)) void ee_longjmp(uint32_t *b) {
    __asm__("ldmia r0!, {r4-r11, ip, lr}\n mov sp, ip\n vldmia r0, {d8-d15}\n mov r0, #1\n bx lr\n");
}
#elif defined __aarch64__
jmp_buf ee_jb;
#else
void *ee_jb[8];
#endif
static unsigned mg_tries;                             /* layouts thrown away for the map being made */
static struct { uint32_t ra; unsigned n; } mg_why[20];   /* by the place that gave up */
void f_00303930_gen(R5900 *c);
__attribute__((noinline)) int hle_longjmp(R5900 *c) {
    static int off = -1; if (off < 0) off = getenv("CON_NOLONGJMP") != NULL;   /* =1: as before 23 Dec */
    if (off) return 0;
    uint32_t ra = (uint32_t)c->r[31]; int i = 0; while (i < 19 && mg_why[i].ra && mg_why[i].ra != ra) i++;
    mg_why[i].ra = ra; mg_why[i].n++;
    if (++mg_tries % 100 == 0) { fprintf(stderr, "[map] %u layouts thrown away so far, from", mg_tries); for (i = 0; i < 20 && mg_why[i].ra; i++) fprintf(stderr, " %x: %u", mg_why[i].ra, mg_why[i].n); fprintf(stderr, "\n"); }
    f_00303930_gen(c); ee_longjmp(ee_jb);
}
void f_0025e3a8_gen(R5900 *c);
int hle_megatile(R5900 *c) {
    extern uint64_t k_now_ns(void); uint64_t t = k_now_ns(); uint32_t sp = (uint32_t)c->r[29]; mg_tries = 0; memset(mg_why, 0, sizeof mg_why);
    if (getenv("CON_MGSEED")) { uint32_t s = (uint32_t)c->r[28] - 15256; ee_wr32(c, s, ee_rd32(c, s) + 0x9e3779b1u * (uint32_t)atoi(getenv("CON_MGSEED"))); }
    f_0025e3a8_gen(c);
    fprintf(stderr, "[map] random map made in %.1f ms, %u layouts thrown away%s\n", (k_now_ns() - t) / 1e6, mg_tries, (uint32_t)c->r[29] == sp ? "" : "; STACK OFF");
    return 1;
}
/* CON_WARP=<level>[,<vblank>][;<level>...]: tests: goes to these levels one after the other (newLevel, what the elevator's script calls), each 75 frames
   after the one before is there. CON_MGSEED=<n>: other random maps */
static void mg_warp(R5900 *c) {
    static const char *p; static int on = -1; extern unsigned long long hw_frames; void f_0017fea0(R5900 *c);
    if (on < 0) { p = getenv("CON_WARP"); on = p && *p; }
    if (!on) return;
    char n[32]; unsigned v = 0; if (sscanf(p, "%31[^,;],%u", n, &v) < 1) { on = 0; return; }
    static int films;                                         /* a film is waited for, but not for ever */
    static int calm, cut = -1; if (cut < 0) cut = getenv("CON_WARPCUT") != NULL;   /* a film (cutMode) is waited for; CON_WARPCUT=1: not */
    if (ee_rd32(c, 0x484cd4) || ee_rd8(c, 0x34b660) || (!cut && ee_rd8(c, 0x484318) && ++films < 900)) calm = 0; else { if (!ee_rd8(c, 0x484318)) films = 0; calm++; }   /* gameLevelLoading, the level asked for */
    static int stay; if (!stay) stay = getenv("CON_WARPSTAY") ? atoi(getenv("CON_WARPSTAY")) : 75;    /* CON_WARPSTAY=<frames>: in each level */
    if (hw_frames > 3600 && (int32_t)ee_rd32(c, 0x408600 + 172) <= 0) calm = 0;       /* dead: the game loads the level again; a jump now loses the hero */
    if (hw_frames < v || calm < (hw_frames < 3600 ? 75 : stay)) return;
    calm = 0;
    static R5900 s; s = *c; uint32_t a = (uint32_t)c->r[29] - 256; for (unsigned i = 0; i <= strlen(n); i++) ee_wr8(c, a + i, n[i]);
    c->r[29] = (int32_t)(a - 64); c->r[4] = (int32_t)a; f_0017fea0(c); *c = s;
    fprintf(stderr, "[map] on to %s at vblank %u (difficulty %d)\n", n, (unsigned)hw_frames, (int)ee_rd32(c, (uint32_t)c->r[28] - 11544));
    p = strchr(p, ';'); if (p) p++; else on = 0;
}

/* CON_SHOP=<vblank>: tests: opens the shop then, by the call the shopkeepers' scripts make */
static void mg_shop(R5900 *c) {
    static int at = -1; extern unsigned long long hw_frames; void f_0013b640(R5900 *c); if (at < 0) at = getenv("CON_SHOP") ? atoi(getenv("CON_SHOP")) : 0;
    if (!at || hw_frames < (unsigned)at || ee_rd32(c, 0x484cd4)) return;
    at = 0; static R5900 s; s = *c; c->r[29] = (int32_t)((uint32_t)c->r[29] - 256); f_0013b640(c); *c = s; fprintf(stderr, "[shop] opened at vblank %u, running %u\n", (unsigned)hw_frames, ee_rd32(c, 0x483f2c));
}
#ifdef __vita__
/* The touch buttons' page (29 Dec): the entry "Vibration" of both Options menus (pause menu, start menu; a Vita has no motor) is "Touch Buttons..." and
   opens a page of the game's own menu kind: where L2 / R2 / L3 / R3 are looked for, and what they do. menuDraw prints a text that is no key ("menu_...") as
   it stands. The page's texts and table are at 0xa0000, below the program, where nothing else is. An entry's type: 0 text, 3 on / off, 5 grey and skipped by
   the cursor: the explanation's lines are 5 while the cursor moves and 0 while they are drawn. The choice is kept in ux0:data/conr/touch.txt */
#define TB_MENU 0xa0000u
#define TB_TEXT 0xa0200u
#define TB_LABEL 0xa0f00u
#define TB_VAL 0xa0f80u
#define TB_N 9
static int tb_mode = -1, tb_open; static unsigned long long tb_seen; extern unsigned long long hw_frames;
int touch_mode(void) {                                        /* 0 screen and rear pad, 1 screen, 2 rear pad */
    if (tb_mode < 0) {
        int m = 0; FILE *f = fopen("ux0:data/conr/touch.txt", "r"); if (f) { if (fscanf(f, "%d", &m) != 1 || m < 0 || m > 2) m = 0; fclose(f); }
        else if (getenv("CON_REARPAD") && !atoi(getenv("CON_REARPAD"))) m = 1;
        tb_mode = m;
    }
    return tb_mode;
}
static void tb_str(R5900 *c, uint32_t a, const char *s) { do ee_wr8(c, a++, (uint8_t)*s); while (*s++); }
static void tb_fill(R5900 *c) {
    static const char *const m[3] = {"Touch Buttons : Screen and Rear", "Touch Buttons : Screen Only", "Touch Buttons : Rear Pad Only"}; int k = touch_mode();
    const char *t[TB_N] = {m[k], "Top Left: L2, Mana Potion", "Top Right: R2, Health Potion", "Bottom Left: L3, Camera Behind You", "Bottom Right: R3, Map",
        k == 2 ? "Screen: Off" : "Screen: Touch or Hold a Corner", k == 1 ? "Rear Pad: Off" : "Rear Pad: One Short Tap, Only in Play", "What They Do Can Change in Controls", "Back"};
    for (int i = 0; i < TB_N; i++) { uint32_t e = TB_MENU + 16 * i; tb_str(c, TB_TEXT + 64 * i, t[i]); ee_wr32(c, e, TB_TEXT + 64 * i); ee_wr32(c, e + 8, TB_VAL + 4 * i); ee_wr32(c, e + 12, 0); }
    ee_wr32(c, TB_MENU + 16 * TB_N, 0);
}
static void tb_types(R5900 *c, int draw) { for (int i = 0; i < TB_N; i++) ee_wr32(c, TB_MENU + 16 * i + 4, draw ? 0 : i == 0 || i == TB_N - 1 ? 3 : 5); }
static uint32_t tb_entry(R5900 *c, uint32_t menu) {           /* the menu's entry that opens the page, 0: another menu */
    for (int i = 0; i < 16; i++) {
        uint32_t e = menu + 16 * i, s = ee_rd32(c, e); if (!s) return 0;
        if (s == TB_LABEL) return e;
        const char *k = "menu_vibration"; int j = 0; while (k[j] && ee_rd8(c, s + j) == (uint8_t)k[j]) j++;
        if (k[j] || ee_rd8(c, s + j)) continue;
        tb_str(c, TB_LABEL, "Touch Buttons..."); ee_wr32(c, e, TB_LABEL); ee_wr32(c, e + 4, 3); ee_wr32(c, e + 8, TB_VAL + 64); ee_wr32(c, TB_VAL + 64, 0); return e;
    }
    return 0;
}
void hle_netFrame(R5900 *c);
void f_00192f38_gen(R5900 *c); void f_001934a8_gen(R5900 *c);
int hle_menuDraw(R5900 *c) {
    uint32_t e = tb_entry(c, (uint32_t)c->r[6]); if (!e) return 0;
    if (tb_open && hw_frames - tb_seen > 20) tb_open = 0;     /* the menu was closed meanwhile */
    if (tb_open) { tb_types(c, 1); c->r[6] = TB_MENU; f_001934a8_gen(c); return 1; }
    ee_wr32(c, e + 4, 0); f_001934a8_gen(c); ee_wr32(c, e + 4, 3); return 1;
}
int hle_menuRun(R5900 *c) {
    uint32_t menu = (uint32_t)c->r[4], pad = (uint32_t)c->r[5], e = tb_entry(c, menu); if (!e) return 0;
    if (tb_open && hw_frames - tb_seen > 20) tb_open = 0;
    tb_seen = hw_frames;
    if (!tb_open) {
        f_00192f38_gen(c);
        if (ee_rd32(c, TB_VAL + 64)) { ee_wr32(c, TB_VAL + 64, 0); tb_open = 1; tb_fill(c); ee_wr32(c, TB_MENU + 16 * TB_N + 4, 0); for (int i = 0; i < TB_N; i++) ee_wr32(c, TB_VAL + 4 * i, 0); }
        return 1;
    }
    uint32_t hit = 0, rep = 0, back = ee_rd32(c, (uint32_t)c->r[28] - 14760);
    for (int i = 0; i < (pad ? 1 : 4); i++) { uint32_t p = (pad ? pad : 0x34beb8u) + 88 * i; hit |= ee_rd32(c, p + 12); rep |= ee_rd32(c, p + 16); }
    tb_types(c, 0); c->r[4] = TB_MENU; f_00192f38_gen(c);
    if (ee_rd32(c, TB_VAL)) {
        ee_wr32(c, TB_VAL, 0); tb_mode = (touch_mode() + (rep & 0x408000u ? 2 : 1)) % 3; tb_fill(c); fprintf(stderr, "[pad] touch buttons: %d (0 both, 1 screen, 2 rear pad)\n", tb_mode);
        FILE *f = fopen("ux0:data/conr/touch.txt", "w"); if (f) { fprintf(f, "%d\n", tb_mode); fclose(f); }
    }
    if (ee_rd32(c, TB_VAL + 4 * (TB_N - 1)) || (hit & back)) { ee_wr32(c, TB_VAL + 4 * (TB_N - 1), 0); tb_open = 0; }
    for (int i = 0; i < 4; i++) for (int k = 12; k <= 16; k += 4) { ee_wr32(c, 0x34beb8u + 88 * i + k, 0); ee_wr32(c, 0x332fd0u + 88 * i + k, 0); }   /* the menu behind the page sees no button */
    while (ee_rd32(c, menu)) menu += 16;
    c->r[2] = ee_rd32(c, menu + 4) & 0x7f; return 1;          /* its cursor stays where it is */
}
#else
void hle_netFrame(R5900 *c);            /* the PC version has its own pages there: hle_pcmenu.c */
#endif

/* CON_OBJLOG=<vblanks>: tests: every so often the player's place and the objects of the level's grid (120 x 120 lists), by what runs them.
   CON_PLACE="<vblank>,x,y,z[;...]": puts the player there. CON_MAPMODE=<0 full, 1 corner, 2 off>: holds the automap there */
static void mg_objects(R5900 *c) {
    static int ol = -1; static unsigned long long at; static const char *pl; extern unsigned long long hw_frames; const char *ee_func_name(uint32_t, uint32_t *);
    static int mm = -2; if (mm == -2) mm = getenv("CON_MAPMODE") ? atoi(getenv("CON_MAPMODE")) : -1;
    if (mm >= 0) ee_wr32(c, (uint32_t)c->r[28] - 10944, (uint32_t)mm);
    static int god = -1; if (god < 0) god = getenv("CON_GOD") != NULL;      /* CON_GOD=1: tests: the first player's health stays full */
    if (god && hw_frames > 3300 && !ee_rd32(c, 0x483f30) && !ee_rd32(c, 0x484cd4) && !ee_rd32(c, 0x485ec4)) {   /* not in the front end, loading or making a hero */
        uint32_t h = ee_rd32(c, 0x408600 + 172), m = ee_rd32(c, 0x408600 + 176); if ((int32_t)h > 0 && (int32_t)m > 0) { ee_wr32(c, 0x408600 + 172, 0x461c3c00); ee_wr32(c, 0x408600 + 176, 0x461c3c00); }   /* 9999: one hit can take more than a new hero has */
    }
    if (ol < 0) { ol = getenv("CON_OBJLOG") ? atoi(getenv("CON_OBJLOG")) : 0; pl = getenv("CON_PLACE"); }
    uint32_t me = ee_rd32(c, 0x408600 + 21872); if (!me || me > 0x01ffff00u) return;
    unsigned v; float x, y, z;
    if (pl && sscanf(pl, "%u,%f,%f,%f", &v, &x, &y, &z) == 4 && hw_frames >= v) {
        { uint32_t u; memcpy(&u, &x, 4); ee_wr32(c, me + 16, u); memcpy(&u, &y, 4); ee_wr32(c, me + 20, u); memcpy(&u, &z, 4); ee_wr32(c, me + 24, u); } fprintf(stderr, "[obj] vblank %u: the player put at %.0f %.0f %.0f\n", (unsigned)hw_frames, x, y, z);
        pl = strchr(pl, ';'); if (pl) pl++;
    }
    /* CON_HUNT=<vblanks>: tests: that often the player is put beside the nearest character not seen yet (then, beside other objects), so a run sees a whole level and its fights */
    static int hunt = -1; static unsigned long long hat; static uint32_t seen[512]; static unsigned nseen, hlv; static float hrun = -1, gx, gy, gz, gpx, gpy, gpz; static int gliding, gmid; if (hrun < 0) hrun = getenv("CON_HUNTRUN") ? (float)atof(getenv("CON_HUNTRUN")) : 0; if (hunt < 0) hunt = getenv("CON_HUNT") ? atoi(getenv("CON_HUNT")) : 0;
    if (hunt && hw_frames > 3500 && !ee_rd32(c, 0x483f30) && !ee_rd32(c, 0x484cd4) && !ee_rd32(c, 0x485ec4) && !ee_rd8(c, 0x484318)) {
        #define RF(a) ({ uint32_t u_ = ee_rd32(c, (a)); float f_; memcpy(&f_, &u_, 4); f_; })
        if (hw_frames >= hat) {
            hat = hw_frames + (unsigned)hunt; float px = RF(me + 16), py = RF(me + 20), bd = 1e30f; uint32_t best = 0; int bc = 0; const char *bn = "?"; unsigned nc = 0;
            for (uint32_t g = 0; g < 120 * 120; g++) for (uint32_t e = ee_rd32(c, 0x4fc0c0 + 4 * g), k = 0; e && e < 0x01ffff00u && k < 200; e = ee_rd32(c, e), k++) {
                uint32_t o = ee_rd32(c, e + 12); if (!o || o > 0x01ffff00u || o == me) continue;
                uint32_t vt = ee_rd32(c, o + 72), f = vt && vt < 0x01ffff00u ? ee_rd32(c, vt + 12) : 0, st; const char *nm = f ? ee_func_name(f, &st) : NULL;
                if (!nm || !strncmp(nm, "Player", 6) || !strncmp(nm, "Jump", 4) || !strncmp(nm, "Push", 4) || !strncmp(nm, "Trigger", 7) || !strncmp(nm, "char", 4)) continue;
                int cr = (ee_rd32(c, o + 12) & 0x20) && strncmp(nm, "Critter", 7) && strncmp(nm, "NPC", 3); nc += cr; unsigned i = 0; while (i < nseen && seen[i] != o) i++; if (i < nseen) continue;
                float dx = RF(o + 16) - px, dy = RF(o + 20) - py, d = dx * dx + dy * dy;
                if (cr > bc || (cr == bc && d < bd)) { bc = cr; bd = d; best = o; bn = nm; }
            }
            if (best && nseen < 512) {
                float x = RF(best + 16) + 40, y = RF(best + 20), z = RF(best + 24); uint32_t u; seen[nseen++] = best;
                if (hrun > 0) { gx = x; gy = y; gz = z; gliding = 1; hat = hw_frames + 100000; fprintf(stderr, "[hunt] vblank %u: runs to %.*s at %.0f %.0f %.0f, %u characters here, %u seen\n", (unsigned)hw_frames, (int)strcspn(bn, ":"), bn, x, y, z, nc, nseen); goto hunted; }
                memcpy(&u, &x, 4); ee_wr32(c, me + 16, u); memcpy(&u, &y, 4); ee_wr32(c, me + 20, u); memcpy(&u, &z, 4); ee_wr32(c, me + 24, u);
                fprintf(stderr, "[hunt] vblank %u: beside %.*s at %.0f %.0f %.0f, %u characters here, %u seen\n", (unsigned)hw_frames, (int)strcspn(bn, ":"), bn, x, y, z, nc, nseen);
            } else if (nseen) { nseen = 0; fprintf(stderr, "[hunt] all seen, again (%u)\n", ++hlv); }
        }
        hunted:;
        if (gliding) {                                             /* CON_HUNTRUN=<units a frame>: it runs there instead, straight through walls, so that the level loads as in play */
            float px = RF(me + 16), py = RF(me + 20), pz = RF(me + 24); if (!gmid) { gpx = px; gpy = py; gpz = pz; gmid = 1; }
            float dx = gx - gpx, dy = gy - gpy, d = __builtin_sqrtf(dx * dx + dy * dy), k = d > hrun ? hrun / d : 1; gpx += dx * k; gpy += dy * k; gpz += (gz - gpz) * k; uint32_t u;
            memcpy(&u, &gpx, 4); ee_wr32(c, me + 16, u); memcpy(&u, &gpy, 4); ee_wr32(c, me + 20, u); memcpy(&u, &gpz, 4); ee_wr32(c, me + 24, u);
            if (k == 1) { gliding = gmid = 0; hat = hw_frames + (unsigned)hunt; }
        }
        #undef RF
    } else if (hunt && ee_rd32(c, 0x484cd4)) { nseen = 0; hat = 0; gliding = gmid = 0; }
    if (!ol || hw_frames < at) return;
    at = hw_frames + (unsigned)ol;
#define OF(a) ({ uint32_t u_ = ee_rd32(c, (a)); float f_; memcpy(&f_, &u_, 4); f_; })
    fprintf(stderr, "[obj] vblank %u, player %.0f %.0f %.0f:", (unsigned)hw_frames, OF(me + 16), OF(me + 20), OF(me + 24)); int n = 0;
    for (uint32_t g = 0; g < 120 * 120; g++) for (uint32_t e = ee_rd32(c, 0x4fc0c0 + 4 * g), k = 0; e && e < 0x01ffff00u && k < 200; e = ee_rd32(c, e), k++) {
        uint32_t o = ee_rd32(c, e + 12); if (!o || o > 0x01ffff00u) continue;
        uint32_t vt = ee_rd32(c, o + 72), f = vt && vt < 0x01ffff00u ? ee_rd32(c, vt + 12) : 0, st; const char *nm = f ? ee_func_name(f, &st) : NULL;
        n++; fprintf(stderr, " %s@%.0f,%.0f,%.0f", nm ? nm : "?", OF(o + 16), OF(o + 20), OF(o + 24)); if (n % 12 == 0) fprintf(stderr, "\n[obj]");
    }
    fprintf(stderr, " | %d objects\n", n);
#undef OF
}
static int hle_on = -1, hle_chk;
static unsigned long chk_ok, chk_bad, n_native[4], n_gen[4];             /* CON_HLEGCHECK: calls run natively / left to the generated code, per function */
static int left(int fn, uint32_t why) {                                 /* the generated code runs this call */
    if (hle_chk) { if (n_gen[fn]++ < 5) fprintf(stderr, "[hlegame] function %d left to the generated code, address %08x\n", fn, why); }
    return 0;
}
static inline int hle_ready(void) {
    if (hle_on < 0) { hle_on = getenv("CON_NOHLEG") == NULL; hle_chk = getenv("CON_HLEGCHECK") != NULL; }
    return hle_on;
}
typedef float __attribute__((may_alias)) fram;                     /* (a direct aligned VFP load: memcpy went through an integer register) */
static inline float rdf(const uint8_t *ram, uint32_t a) { return *(const fram *)(ram + a); }
static inline int in_ram(uint32_t a) { return a >= 0x8000u && a <= 0x01fffd00u; }   /* a - 0x4000 .. a + 0x300 is main RAM; the game's stack is its last KBs (boxes at 0x1fffa08) */
static void chk_report(int fn, uint64_t want, uint64_t got) {
    extern unsigned long long hw_frames; static unsigned long long f0;
    n_native[fn]++;
    if (want == got) chk_ok++; else { chk_bad++; if (chk_bad <= 20) fprintf(stderr, "[hlegame] function %d: generated %016llx, native %016llx\n", fn, (unsigned long long)want, (unsigned long long)got); }
    if (hw_frames - f0 >= 600) { f0 = hw_frames; fprintf(stderr, "[hlegame] %lu same, %lu differ; native / left: box test %lu / %lu, position visible %lu / %lu\n",
        chk_ok, chk_bad, n_native[0], n_gen[0], n_native[1], n_gen[1]); }
}

/* worldClipCubeToFrustum (0x177ed0): a0 = the box (6 floats, picked by the plane's index bytes), a1 = planes already known
   inside. For each of the 6 frustum planes not in a1: the box's far corner behind the plane -> return 0; its near corner
   in front -> the plane's bit is set. Returns a1 | those bits. Tables: index bytes at 0x6ec790 (3 per plane), planes at
   0x37eea0 (x, y, z, d). 3.0 ms/frame on the Vita (22 Dec profile). */
static uint64_t wcf_native(const uint8_t *ram, uint32_t box, uint64_t mask, int *out) {
    const int8_t *ix = (const int8_t *)(ram + 0x6ec790);
    const uint8_t *pl = ram + 0x37eea0;
    for (int i = 0; i < 6; i++, ix += 3, pl += 16) {
        if ((int32_t)(uint32_t)mask >> i & 1) continue;
        int b0 = ix[0], b1 = ix[1], b2 = ix[2];
        int n0 = (int8_t)(uint8_t)(b0 ^ 1), n1 = (int8_t)(uint8_t)(b1 ^ 1), n2 = (int8_t)(uint8_t)(b2 ^ 1);
        float px = rdf(pl, 0), py = rdf(pl, 4), pz = rdf(pl, 8), pd = rdf(pl, 12);
        float a = pd + px * rdf(ram, box + 4 * b0);
        a = a + py * rdf(ram, box + 4 * b1 + 8);
        a = a + pz * rdf(ram, box + 4 * b2 + 16);
        float b = pd + px * rdf(ram, box + 4 * n0);
        b = b + py * rdf(ram, box + 4 * n1 + 8);
        b = b + pz * rdf(ram, box + 4 * n2 + 16);
        if (a < 0.0f) { *out = 0; return 0; }
        if (0.0f <= b) mask |= (uint64_t)(int64_t)(int32_t)(1u << i);
    }
    *out = 1; return mask;
}
void f_00177ed0_gen(R5900 *c);
int hle_worldClipCubeToFrustum(R5900 *c) {
    if (!hle_ready()) return 0;
    uint32_t box = (uint32_t)c->r[4];
    if (!in_ram(box) || (box & 3)) return left(0, box);          /* (the index bytes reach +-0x200 around it; scratchpad etc.: the generated code) */
    int full; uint64_t r = wcf_native(c->ram, box, c->r[5], &full);
    if (hle_chk) { uint64_t a4 = c->r[4], a5 = c->r[5]; f_00177ed0_gen(c); chk_report(0, c->r[2], r); c->r[4] = a4; c->r[5] = a5; }
    c->r[2] = r;
    return 1;
}

/* gamePositionVisible (0x1cd898): a0 = a position (x, y), f12 = a margin. One view (byte at gp-16167 set): whether the
   position is within f12 of the view centre at 0x37ee90 on x and y. Else for each player slot (count at gp-13496, slot i's
   object pointer at 0x40db70 + 23984 * i): whether it is within f12 of that object's x, y (+16, +20). Returns 0 or 1
   (a count below 0 gives 1, as the generated code does). 0.51 ms/frame on the Vita. */
void f_001cd898_gen(R5900 *c);
int hle_gamePositionVisible(R5900 *c) {
    if (!hle_ready()) return 0;
    const uint8_t *ram = c->ram; uint32_t gp = (uint32_t)c->r[28], pos = (uint32_t)c->r[4];
    if (!in_ram(gp) || !in_ram(pos) || (pos & 3)) return left(1, pos);
    float m = c->fpr[12].f; uint64_t r;
    if ((int8_t)ram[gp - 16167]) {
        float px = rdf(ram, pos), cx = rdf(ram, 0x37ee90); r = 0;
        if (px <= cx + m && cx - m <= px) { float cy = rdf(ram, 0x37ee94), py = rdf(ram, pos + 4); if (py <= cy + m && cy - m <= py) r = 1; }
    } else {
        int32_t n; memcpy(&n, ram + gp - 13496, 4);
        if (n <= 0) r = n != 0;
        else {
            if (n > 64) return left(1, (uint32_t)n);                                       /* (more slots than the game has: the generated code) */
            r = 0;
            for (int32_t i = 0; i < n; i++) {
                uint32_t p; memcpy(&p, ram + 0x40db70 + 23984u * (uint32_t)i, 4);
                if (!p) continue;
                if (!in_ram(p) || (p & 3)) return left(1, p);
                float x = rdf(ram, p + 16), px = rdf(ram, pos);
                if (!(px <= x + m) || !(x - m <= px)) continue;
                float y = rdf(ram, p + 20), py = rdf(ram, pos + 4);
                if (!(py <= y + m)) continue;
                if (y - m <= py) { r = 1; break; }
            }
        }
    }
    if (hle_chk) { f_001cd898_gen(c); chk_report(1, c->r[2], r); }
    c->r[2] = r;
    return 1;
}

/* vqDecompress (0x1712f8): a0 = a texture, a1 = its page number; decodes it into the game's cache of unpacked textures and
   returns 1 (0: no free cache pages). Runs on the game's texDecompressThread, which sleeps when the frame's slice is used up.
   On the Vita this was the drop when walking into new areas (22 Dec): the generated code took up to a whole slice (16 ms) of
   every frame, several emulated vector instructions for each 2 x 2 texels.
   The data: 256 colours, then two Huffman tables and streams: the codebook (4 texels an entry), and a bit stream of rectangles
   of 16 x 16 blocks; each block is 64 codes, from this stream or from another place in the texture pages (flag bit). Codes are
   canonical, first bit highest, lengths rising from L0; processHuffman (0x1711d0) unpacks a table to 0x37dd00 (what to take
   off a code of 32 - i bits; [0] = 33 - L0) and 0x37dd80 (first code of each length >> 2, four by four backwards).
   Here: a 10 bit lookup for the codes, and the texels go straight to their places. Same memory afterwards, except the
   thread's own stack and the texels outside a texture whose size is not a multiple of 16.
   CON_NOVQN=1: the generated one. CON_VQHASH=1: each texture is unpacked again by the generated code and
   the two compared ("[vqcheck]" lines). */
uint64_t k_now_ns(void);
void f_001711d0(R5900 *c), f_0016f5e8(R5900 *c), f_002d5000(R5900 *c), f_001712f8_gen(R5900 *c);
unsigned vq_n, vq_full, vq_fulls; uint64_t vq_ns;
typedef struct { uint32_t len, px; } VqE;                         /* code length (0: longer than the table), the value */
typedef struct { uint32_t g0, thr[32], sub[33]; VqE e[1024]; } VqT;
static VqT vq_a, vq_b; static int vq_hs;
#define VQ_LOCKED -14670
#define VQ_CLEARING -14616
static inline uint32_t be32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return __builtin_bswap32(v); }
static inline uint32_t vq_peek(const uint8_t *p, uint32_t pos) { p += pos >> 3; uint32_t s = pos & 7; return be32(p) << s | (uint32_t)p[4] >> (8 - s); }
static uint32_t vq_slow(const VqT *t, uint32_t v, uint32_t *len) {   /* one code from the 32 bits in v */
    uint32_t k = 0; while (k < 31 && (int32_t)t->thr[k] <= (int32_t)(v >> 2)) k++;
    uint32_t sh = (t->g0 - k) & 31; *len = 32 - sh;
    return (v >> sh) - t->sub[sh];
}
/* processHuffman's output as a lookup; cb: the value is the codebook entry instead of the number */
static void vq_load(R5900 *c, VqT *t) {
    t->g0 = ee_rd32(c, 0x37dd00);
    for (int i = 0; i < 32; i++) { t->sub[i] = ee_rd32(c, 0x37dd00 + 4 * i); t->thr[i] = ee_rd32(c, 0x37dd80 + 4 * ((i & ~3) + 3 - (i & 3))); }
}
static void vq_fill(VqT *t, const uint8_t *cb) {
    for (uint32_t i = 0; i < 1024;) {
        uint32_t len, sym = vq_slow(t, i << 22, &len);
        if (len > 10) { t->e[i++].len = 0; continue; }
        VqE e = { len, sym };
        if (cb) memcpy(&e.px, cb + 4 * (size_t)(sym & 0xffff), 4);
        uint32_t n = 1u << (10 - len); do t->e[i++] = e; while (--n && i < 1024);
    }
}
/* The cache of unpacked textures: 5 MB of the game's memory on the PS2, 1280 pages of 4 KB. Some views need more (the picture is wider here too), and pieces of the
   world then stay away for seconds. Here it is up to 8 MB (CON_TEXCACHE KB, 8160; 0: as the original) behind the PS2's 32 MB (EE_TOP, ee.h), and the game's memory
   has 5 MB more room for the levels; the table of the pages (uncompMap) does not fit its old place then and lies behind the pages. The generated code that walks the table reads uc_off and uc_pages: tools/hle_patch.py. */
int uc_off = 24192, uc_pages = 1280;
#define UCMAP (0x6e0000u + (uint32_t)uc_off)
void f_00144368(R5900 *c); void f_00144558(R5900 *c);
int hle_textureFreeCacheBuffer(R5900 *c) {
    uint32_t gp = (uint32_t)c->r[28], b = ee_rd32(c, gp - 14668);
    uc_off = 24192; uc_pages = 1280; if (!b) return 1;            /* the old table is empty: nothing wrote there since the last textureClear, or it is cleared below */
    for (int i = 0; i < 1280; i++) { ee_wr32(c, UCMAP + 8 * i, 0); ee_wr32(c, UCMAP + 8 * i + 4, 0); }
    ee_wr32(c, gp - 14660, 0); if (b < 0x02000000u) { c->r[4] = (uint64_t)(int64_t)(int32_t)b; f_00144558(c); } ee_wr32(c, gp - 14668, 0); ee_wr32(c, gp - 14664, 0); return 1;
}
extern int ee_ram_ext;
int hle_textureAllocateCacheBuffer(R5900 *c) {
    static int kb = -1; if (kb < 0) { kb = getenv("CON_TEXCACHE") ? atoi(getenv("CON_TEXCACHE")) : 8160; if (kb < 5120 || !ee_ram_ext || getenv("CON_NOVQN") || getenv("CON_VQHASH")) kb = 0; }     /* (the generated unpacker knows only the old place) */
    if (!kb) return 0;
    uint32_t gp = (uint32_t)c->r[28], b = ee_rd32(c, gp - 14668); int pages = kb / 4 > 2040 ? 2040 : kb / 4;
    if (b) hle_textureFreeCacheBuffer(c);
    b = 0x02000000u; uint32_t al = b; ee_wr32(c, gp - 14668, b); ee_wr32(c, gp - 14664, al); ee_wr32(c, gp - 4220, al + 112);
    uc_pages = pages; uc_off = (int)(al + 112 + (uint32_t)pages * 4096 - 0x6e0000u); for (int i = 0; i < pages; i++) { ee_wr32(c, UCMAP + 8 * i, 0); ee_wr32(c, UCMAP + 8 * i + 4, 0); }
    ee_wr32(c, gp - 14660, 0); fprintf(stderr, "[texcache] %d pages at %08x, their table at %08x\n", pages, al + 112, UCMAP); return 1;
}
static int vq_late(R5900 *c, uint32_t gp) {                       /* the slice is used up (never while someone waits for the texture) */
    if ((ee_rd8(c, gp + VQ_LOCKED) | ee_rd8(c, gp + VQ_CLEARING)) & 255) return 0;
    return (ee_rd32(c, gp - 13692) ? 0x495cu : 0x24aeu) < ee_rd32(c, 0x10000000u);
}
static uint32_t vq_hash(R5900 *c, uint32_t tx, uint32_t src, uint32_t gp) {
    uint32_t cache = ee_rd32(c, gp - 4220), e = UCMAP + ((int32_t)(ee_rd32(c, tx + 0x14) - cache) >> 12) * 8, h = 2166136261u, sh = h; int n = 0;
    for (int i = 0; i < 256; i++) sh = (sh ^ ee_rd32(c, src + 1024 + 4 * i)) * 16777619u;
    for (; e && n < uc_pages; e = ee_rd32(c, e + 4), n++) {
        uint32_t pg = cache + ((e - UCMAP) >> 3) * 0x1000, w = ee_rd32(c, pg), q = w & 0xffff; h = (h ^ w) * 16777619u;
        for (uint32_t i = 0; i < q * 4 && i < 1020; i++) h = (h ^ ee_rd32(c, pg + 16 + 4 * i)) * 16777619u;
    }
    fprintf(stderr, "[vqhash] %dx%d source %08x: %d pages, %08x\n", (int16_t)ee_rd16(c, tx), (int16_t)ee_rd16(c, tx + 2), sh, n, h);
    return h;
}
/* where each of a code's four texels goes, for a row of blocks of so many bytes a line: the unpacking table backwards; 1: every texel has one place */
static int vq_places(const uint8_t *un, int stride, uint16_t (*at)[4]) {
    uint16_t inv[256]; int bij = 1; memset(inv, 0xff, sizeof inv);
    for (int i = 0; i < 256; i++) inv[un[i]] = (uint16_t)((i >> 5) * stride + (i & 31));
    for (int i = 0; i < 256; i++) bij &= inv[i] != 0xffff;
    for (int i = 0; i < 64; i++) { int o = (i >> 3) * 32 + (i & 7) * 2; at[i][0] = inv[o]; at[i][1] = inv[o + 1]; at[i][2] = inv[o + 16]; at[i][3] = inv[o + 17]; }
    return bij;
}
/* The unpacking beside the game (30 Dec). One texture is ~6 ms of work on the Vita, all of it on the game's core: a third of the game thread's frames over 33 ms
   (log of 25a) had 5 to 21 ms of it. Now a thread of its own does the reading of the codes (codebook and texels, into vj.out), while the game's decompressor
   thread sleeps as it does when its slice is over; what stays with it is the pages of the cache, the packets and a copy. The data stays where it is meanwhile: the
   game waits for texturesAreDecompressing before it clears textures, as ever. When somebody waits for the texture (texture lock, clearing) the thread does not
   sleep but waits. At most CON_VQCAP (4) textures a frame, or the GS side gets too many new ones at once.
   CON_VQSIDE=0: as before; CON_VQHASH=1 compares it with the generated code. */
#include <pthread.h>
typedef struct { int16_t x0, y0, x1, y1; } VqR;
static struct { volatile int st; uint8_t *ram; const uint8_t *cs, *ts; uint32_t nvec, tw, th, sbase; const uint8_t *pgmap; int zero, one, abs;      /* st: 0 idle, 1 to do, 2 done, 3 done, but did not fit */
    uint8_t *out; uint32_t cap, used; int nr; VqR r[512]; } vj;
static uint8_t vs_tmp[256]; static VqT vs_a, vs_b; static pthread_mutex_t vj_mx = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t vj_go = PTHREAD_COND_INITIALIZER, vj_end = PTHREAD_COND_INITIALIZER;
static struct { unsigned n, waits, over, held; uint64_t ns, max, wait_ns, prep, copy; uint32_t big; } vs_s; extern volatile int k_dec_wake; extern void k_wake(void);
#define VJ_RAM(a) (vj.ram + ((a) < EE_TOP - 4096u ? (a) : 0u))
static int vq_slow_us = -1;                               /* CON_VQSLOW=<us>: tests: that much longer for each KB unpacked, both ways (the Vita: ~100) */
static void vq_lag(int nb) { if (vq_slow_us < 0) vq_slow_us = getenv("CON_VQSLOW") ? atoi(getenv("CON_VQSLOW")) : 0; if (vq_slow_us) { uint64_t e = k_now_ns() + (uint64_t)vq_slow_us * 250ull * (unsigned)nb; while (k_now_ns() < e) ; } }
static int vj_work(void) {
    uint8_t *cb = vj.ram + 0x355d00; const uint8_t *st = vj.cs; uint32_t pos = 0;
    if (vj.zero) memset(cb, 0, 4 * (size_t)vj.nvec);
    else { vq_fill(&vs_a, NULL);
        for (uint32_t i = 0; i < vj.nvec; i++) { uint32_t v = 0;
            for (int j = 0; j < 4; j++) { uint32_t w = vq_peek(st, pos); VqE e = vs_a.e[w >> 22]; if (!e.len) e.px = vq_slow(&vs_a, w, &e.len); pos += e.len; v |= (e.px & 255) << (8 * j); }
            memcpy(cb + 4 * i, &v, 4); } }
    vq_fill(&vs_b, cb);
    const int tw = (int)vj.tw, th = (int)vj.th, nx = (tw + 15) / 16, ny = (th + 15) / 16; uint32_t bw = 1, bh = 1;
    if (nx > 1) do bw++; while (1 << bw <= nx);
    if (ny > 1) do bh++; while (1 << bh <= ny);
    const uint8_t *un = vj.ram + 0x6e9080; uint8_t *tmp = vs_tmp; static uint16_t at[64][4]; int stride = -1, bij = 0;
    st = vj.ts; pos = 0; vj.used = 0; vj.nr = 0;
    for (;;) {
        int x0 = (int)(vq_peek(st, pos) >> (32 - bw)); pos += bw; int y0 = (int)(vq_peek(st, pos) >> (32 - bh)); pos += bh;
        int x1 = (int)(vq_peek(st, pos) >> (32 - bw)); pos += bw; int y1 = (int)(vq_peek(st, pos) >> (32 - bh)); pos += bh;
        if (x1 < x0) return 2;
        int nb = x1 - x0; uint32_t need = y1 > y0 ? (uint32_t)(nb * (y1 - y0)) * 256 : 0; if (vj.nr >= 512 || vj.used + need > vj.cap) return 3;
        vj.r[vj.nr++] = (VqR){(int16_t)x0, (int16_t)y0, (int16_t)x1, (int16_t)y1};
        if (stride != nb * 32) { stride = nb * 32; bij = vq_places(un, stride, at); }
        for (int y = y0; y < y1; y++) {
            vq_lag(nb); uint8_t *row = vj.out + vj.used; vj.used += (uint32_t)nb * 256; int ye = y * 16 + 16 < th ? y * 16 + 16 : th;
            for (int x = x0; x < x1; x++) {
                int xe = x * 16 + 16 < tw ? x * 16 + 16 : tw; const uint8_t *s = st; uint32_t ps; int other = (int32_t)vq_peek(st, pos) < 0; pos++;
                if (other) { uint32_t v = vq_peek(st, pos) >> 8, by = v >> 3; pos += 24;
                    s = VJ_RAM(vj.abs ? vj.sbase + by : vj.sbase + ((uint32_t)vj.pgmap[v >> 20] << 17) + (by & 0x1ffff)); ps = (v & 7) + 1; }
                else ps = pos;
                uint8_t *d = row + (uint32_t)(x - x0) * 32;
                if (xe - x * 16 == 16 && ye - y * 16 == 16 && bij && !vj.one) {
                    const uint16_t (*t)[4] = (const uint16_t (*)[4])at;
                    for (int i = 0; i < 64; i++, t++) {
                        const uint8_t *z = s + (ps >> 3); uint32_t w = be32(z) << (ps & 7), px; VqE e = vs_b.e[w >> 22]; px = e.px;
                        if (__builtin_expect(!e.len, 0)) { uint32_t k = vq_slow(&vs_b, vq_peek(s, ps), &e.len); memcpy(&px, cb + 4 * (size_t)(k & 0xffff), 4); }
                        ps += e.len; d[(*t)[0]] = (uint8_t)px; d[(*t)[1]] = (uint8_t)(px >> 8); d[(*t)[2]] = (uint8_t)(px >> 16); d[(*t)[3]] = (uint8_t)(px >> 24);
                    }
                    if (vq_hs) for (int i = 0; i < 256; i++) tmp[un[i]] = d[(i >> 5) * stride + (i & 31)];
                } else {
                    for (int cy = y * 16, r = 0; cy < ye; cy += 2, r++) for (int cx = x * 16, o = r * 32; cx < xe; cx += 2, o += 2) {
                        uint32_t k = 0, len = 0; if (!vj.one) { k = vq_slow(&vs_b, vq_peek(s, ps), &len); ps += len; }
                        const uint8_t *z = cb + 4 * (size_t)(k & 0xffff); tmp[o] = z[0]; tmp[o + 1] = z[1]; tmp[o + 16] = z[2]; tmp[o + 17] = z[3]; }
                    for (int i = 0; i < 256; i++) d[(i >> 5) * stride + (i & 31)] = tmp[un[i]];
                }
                if (!other && !vj.one) pos = ps;
            }
        }
    }
}
static void *vj_main(void *a) {
    { extern void k_cpu_reg(int); k_cpu_reg(4); }
#ifdef __vita__
    { extern void plat_side_thread(void); plat_side_thread(); }
#endif
    (void)a; pthread_mutex_lock(&vj_mx);
    for (;;) {
        while (vj.st != 1) pthread_cond_wait(&vj_go, &vj_mx);
        pthread_mutex_unlock(&vj_mx); uint64_t t = k_now_ns(); int r = vj_work(); t = k_now_ns() - t; vs_s.ns += t; if (t > vs_s.max) vs_s.max = t;
        pthread_mutex_lock(&vj_mx); __atomic_store_n(&vj.st, r, __ATOMIC_RELEASE); pthread_cond_broadcast(&vj_end); __atomic_store_n(&k_dec_wake, 1, __ATOMIC_SEQ_CST); k_wake();
    }
    return NULL;
}
static int vq_side_on(void) {
    static int on = -1; if (on < 0) { const char *e = getenv("CON_VQSIDE"); on = !(e && e[0] == '0');
#ifndef __vita__
        if (!e) on = 0;                                   /* a PC unpacks them at once: beside the game it is one at a time, and holes until then */
#endif
       
        vj.cap = 320 << 10; if (on && !(vj.out = malloc(vj.cap))) on = 0;
        if (on) { pthread_t th; pthread_attr_t at; pthread_attr_init(&at); pthread_attr_setstacksize(&at, 64 << 10); if (pthread_create(&th, &at, vj_main, NULL)) on = 0; } }
    return on; }
#define VQ_HURRY() ((ee_rd8(c, gp + VQ_LOCKED) | ee_rd8(c, gp + VQ_CLEARING)) & 255)
static int vq_side_run(R5900 *c, uint32_t tx, uint32_t page, uint32_t h1, uint32_t h2, uint32_t nvec, const uint8_t *cs, uint32_t gp) {
    extern unsigned long long hw_frames; static unsigned long long at[8]; static int ai, cap = -1; if (cap < 0) { cap = getenv("CON_VQCAP") ? atoi(getenv("CON_VQCAP")) : 4; if (cap < 1) cap = 1; if (cap > 8) cap = 8; }
    uint64_t t = k_now_ns(); int pg = (int8_t)ee_rd8(c, 0x34c030 + page);
    for (int i = 0; i < 0x28000; i += 4096) if ((uint32_t)i < 4 * nvec) EE_PGW(c, c->ram + 0x355d00 + i);
    if (nvec) EE_PGW(c, c->ram + 0x355d00 + 4 * nvec - 1);
    vj.ram = c->ram; vj.cs = cs; vj.nvec = nvec; vj.tw = (uint32_t)(int16_t)ee_rd16(c, tx); vj.th = (uint32_t)(int16_t)ee_rd16(c, tx + 2); vj.zero = ee_rd32(c, h1) == 0;
    if (!vj.zero) { c->r[4] = (uint64_t)(int64_t)(int32_t)h1; f_001711d0(c); vq_load(c, &vs_a); }
    c->r[4] = (uint64_t)(int64_t)(int32_t)h2; f_001711d0(c); vq_load(c, &vs_b); vj.one = ee_rd32(c, h2) == 0;
    vj.ts = ee_ptr(c, ee_rd32(c, tx + 0x10) + 4); if (!vj.ts) vj.ts = c->ram;
    vj.abs = pg >= 9; vj.sbase = pg < 9 ? ee_rd32(c, ee_rd32(c, gp - 13648) + 124) : ee_rd32(c, 0x355c70 + pg * 4); vj.pgmap = c->ram + 0x6e8680 + (pg < 9 ? pg * 128 : 0);
    if (vq_hs) for (int i = 0; i < 256; i++) vs_tmp[i] = (uint8_t)ee_rd8(c, (uint32_t)c->r[29] + 80 + i);
    vs_s.prep += k_now_ns() - t; int spins = 0; unsigned long long sf = hw_frames;      /* woken again and again within a frame: the game does nothing but wait for textures (loading) */
    pthread_mutex_lock(&vj_mx); vj.st = 1; pthread_cond_signal(&vj_go); pthread_mutex_unlock(&vj_mx);
    for (;;) {
        int st = __atomic_load_n(&vj.st, __ATOMIC_ACQUIRE), full = hw_frames - at[(ai - cap) & 7] < 2, hurry = VQ_HURRY() != 0 || spins > 3;
        if (st > 1 && (!full || hurry)) break;
        if (hurry) { t = k_now_ns(); pthread_mutex_lock(&vj_mx); while (vj.st == 1) pthread_cond_wait(&vj_end, &vj_mx); pthread_mutex_unlock(&vj_mx); vs_s.waits++; vs_s.wait_ns += k_now_ns() - t; }
        else { vs_s.held += st > 1; f_002d5000(c); if (hw_frames != sf) { sf = hw_frames; spins = 0; } else spins++; }
    }
    at[ai++ & 7] = hw_frames; vs_s.n++; if (vj.used > vs_s.big) vs_s.big = vj.used; int ok = vj.st == 2; vj.st = 0; if (!ok) vs_s.over++; return ok;
}
void vq_side_report(void) { if (!vs_s.n) return;
    fprintf(stderr, "  [texdec] beside the game: %u textures, %.1f ms each, %.1f at most (%u KB at most); prepared in %.2f ms each; the game waited for %u of them, %.1f ms; put off a frame %u; did not fit %u\n", vs_s.n, vs_s.ns / 1e6 / vs_s.n, vs_s.max / 1e6,
        vs_s.big >> 10, vs_s.prep / 1e6 / vs_s.n, vs_s.waits, vs_s.wait_ns / 1e6, vs_s.held, vs_s.over); memset(&vs_s, 0, sizeof vs_s); }
static int vq_run(R5900 *c, uint32_t tx, uint32_t page) {
    const uint32_t gp = (uint32_t)c->r[28], sp0 = (uint32_t)c->r[29], sp = sp0 - 528, MAP = UCMAP;
    c->r[29] = (uint64_t)(int64_t)(int32_t)sp;
    ee_wr32(c, gp - 14564, tx);                                   /* texDecodeStarted */
    uint32_t cache = ee_rd32(c, gp - 4220); int spin = (int)ee_rd32(c, gp - 14660), n = 0;
    for (int need = 64; need > 0; need--) {                       /* 64 pages of the cache: free or not drawn for 3 frames */
        uint32_t t = ee_rd32(c, MAP + spin * 8); int fr = (int)ee_rd32(c, gp - 13640) - 3;
        while (t && fr < (int)ee_rd32(c, t + 0x1c)) {
            if (++spin >= uc_pages) spin = 0;
            if (n++ >= uc_pages - 1) { ee_wr32(c, gp - 14564, 0); return 0; }
            t = ee_rd32(c, MAP + spin * 8);
        }
        if (t) {
            uint32_t e = MAP + (uint32_t)((int32_t)(ee_rd32(c, t + 0x14) - cache) >> 12) * 8; ee_wr32(c, t + 0x14, 0);
            if (e) { ee_wr32(c, e, 0); while ((e = ee_rd32(c, e + 4))) ee_wr32(c, e, 0); }
        }
        if (++spin >= uc_pages) spin = 0;
        if (n++ >= uc_pages - 1) { ee_wr32(c, gp - 14564, 0); return 0; }
    }
    ee_wr8(c, gp - 14671, 1);                                     /* texturesAreDecompressing */
    const uint32_t P = sp, C200 = sp + 0x10, C1FC = sp + 0x14, C1F8 = sp + 0x18, SPR = 0x70000000u;   /* putBlock's in and out variables */
    ee_wr32(c, C1FC, C200); ee_wr32(c, C1F8, 0);
    uint32_t src = ee_rd32(c, ee_rd32(c, tx + 0x10));
    ee_wr32(c, gp - 4236, src);                                   /* curVqPalette */
    static const uint64_t hd[12] = { 0x1000000000008004ull, 0xe, 0x1000000000000ull, 0x50, 0, 0x51, 0x1000000010ull, 0x52, 0, 0x53, 0x800000000008040ull, 0 };
    for (int i = 0; i < 12; i++) ee_wr64(c, SPR + 8 * i, hd[i]);
    uint32_t ncol = ee_rd16(c, src), nvec = ee_rd16(c, src + 2);
    for (int y = 0, k = 0; y < 16; y++) for (int x = 0; x < 16; x++, k++)
        ee_wr32(c, SPR + 0x60 + 4 * ((x & 7) + (y >> 1) * 32 + (y & 1) * 8 + (x >> 3) * 16), ee_rd32(c, src + 4 + 4 * k));
    uint32_t h1 = src + 4 + 4 * ncol, q;
    while (vq_late(c, gp)) f_002d5000(c);
    q = h1 + 4; while (ee_rd32(c, q + 4) != 0xffffffffu) q += 8;
    uint32_t h2 = q + 8;
    q = h2 + 4; while (ee_rd32(c, q + 4) != 0xffffffffu) q += 8;
    const uint8_t *st = ee_ptr(c, q + 8); if (!st) st = c->ram; uint32_t pos = 0; int side = 0;
    if (vq_side_on() && nvec <= 40960) side = vq_side_run(c, tx, page, h1, h2, nvec, st, gp);          /* 1: the texels are in vj.out */
    const uint8_t *cb = c->ram + 0x355d00;
    if (!side) {
    /* the codebook */
    c->r[4] = (uint64_t)(int64_t)(int32_t)h1; f_001711d0(c);
    if (ee_rd32(c, h1) == 0) for (uint32_t i = 0; i < nvec; i++) ee_wr32(c, 0x355d00 + 4 * i, 0);
    else {
        vq_load(c, &vq_a); vq_fill(&vq_a, NULL);
        for (uint32_t i = 0; i < nvec; i++) {
            if (!(i & 63)) while (vq_late(c, gp)) f_002d5000(c);
            uint32_t v = 0;
            for (int j = 0; j < 4; j++) {
                uint32_t w = vq_peek(st, pos); VqE e = vq_a.e[w >> 22];
                if (!e.len) e.px = vq_slow(&vq_a, w, &e.len);
                pos += e.len; v |= (e.px & 255) << (8 * j);
            }
            ee_wr32(c, 0x355d00 + 4 * i, v);
        }
    }
    c->r[4] = (uint64_t)(int64_t)(int32_t)h2; f_001711d0(c);
    vq_load(c, &vq_b); vq_fill(&vq_b, cb); }
    int one = ee_rd32(c, h2) == 0;
    uint32_t pk = SPR + 0x460; int tw = (int16_t)ee_rd16(c, tx), th = (int16_t)ee_rd16(c, tx + 2);
    ee_wr64(c, pk, 0x1000000000008001ull); ee_wr64(c, pk + 8, 0xe); ee_wr64(c, pk + 16, (uint64_t)(int64_t)((tw + 0x7f) >> 7) << 48); ee_wr64(c, pk + 24, 0x50); pk += 32;
    while (vq_late(c, gp)) f_002d5000(c);
    uint32_t bw = 1, bh = 1; int nx = (tw + 15) / 16, ny = (th + 15) / 16;
    if (nx > 1) do bw++; while (1 << bw <= nx);
    if (ny > 1) do bh++; while (1 << bh <= ny);
    st = ee_ptr(c, ee_rd32(c, tx + 0x10) + 4); if (!st) st = c->ram; pos = 0;
    const uint8_t *un = c->ram + 0x6e9080; static uint8_t tmp[256]; static uint16_t at[64][4]; int stride = -1, bij = 0;
    if (vq_hs) for (int i = 0; i < 256; i++) tmp[i] = (uint8_t)ee_rd8(c, sp + 80 + i);   /* (what stands there on the original's stack) */
    const uint8_t *so = vj.out; int nr = 0;
    for (;;) {
        int x0, y0, x1, y1;
        if (side) { if (nr >= vj.nr) break; x0 = vj.r[nr].x0; y0 = vj.r[nr].y0; x1 = vj.r[nr].x1; y1 = vj.r[nr].y1; nr++; }
        else {
            x0 = (int)(vq_peek(st, pos) >> (32 - bw)); pos += bw; y0 = (int)(vq_peek(st, pos) >> (32 - bh)); pos += bh;
            x1 = (int)(vq_peek(st, pos) >> (32 - bw)); pos += bw; y1 = (int)(vq_peek(st, pos) >> (32 - bh)); pos += bh; }
        if (x1 < x0) break;
        int nb = x1 - x0;
        ee_wr64(c, pk, 0x1000000000008003ull); ee_wr64(c, pk + 8, 0xe); ee_wr64(c, pk + 16, (uint64_t)(int64_t)(nb * 8) | (uint64_t)(int64_t)((y1 - y0) * 8) << 32); ee_wr64(c, pk + 24, 0x52);
        ee_wr64(c, pk + 32, (uint64_t)(int64_t)(x0 << 3) << 32 | (uint64_t)(int64_t)(y0 << 3) << 48); ee_wr64(c, pk + 40, 0x51); ee_wr64(c, pk + 48, 0); ee_wr64(c, pk + 56, 0x53);
        ee_wr64(c, pk + 64, (uint64_t)(int64_t)(nb * (y1 - y0) * 16) | 0x800000000008000ull); ee_wr64(c, pk + 72, 0); pk += 80;
        if (stride != nb * 32) { stride = nb * 32; bij = vq_places(un, stride, at); }
        for (int y = y0; y < y1; y++) {
            EE_POLL(c);
            while (vq_late(c, gp)) f_002d5000(c);
            uint32_t d0 = pk; pk += (uint32_t)nb * 256;
            if (side) {
                uint32_t o = d0 & 0x3fff, n = (uint32_t)nb * 256, k = 0x4000 - o < n ? 0x4000 - o : n; memcpy(c->spr + o, so, k); if (k < n) memcpy(c->spr, so + k, n - k); so += n;
            } else { vq_lag(nb);
            int ye = y * 16 + 16 < th ? y * 16 + 16 : th;
            for (int x = x0; x < x1; x++) {
                int xe = x * 16 + 16 < tw ? x * 16 + 16 : tw;
                const uint8_t *s = st; uint32_t ps = pos;
                int other = (int32_t)vq_peek(st, pos) < 0; pos++;
                if (other) {                                      /* the block's codes are elsewhere: a bit address in the texture pages */
                    uint32_t v = vq_peek(st, pos) >> 8, by = v >> 3, a; pos += 24; int pg = (int8_t)ee_rd8(c, 0x34c030 + page);
                    if (pg < 9) a = ee_rd32(c, ee_rd32(c, gp - 13648) + 124) + ((uint32_t)(uint8_t)ee_rd8(c, 0x6e8680 + (v >> 20) + pg * 128) << 17) + (by & 0x1ffff);
                    else a = ee_rd32(c, 0x355c70 + pg * 4) + by;
                    s = ee_ptr(c, a); if (!s) s = c->ram; ps = (v & 7) + 1;
                } else ps = pos;
                uint8_t *d = c->spr + ((d0 + (uint32_t)(x - x0) * 32) & 0x3fff);
                int full = xe - x * 16 == 16 && ye - y * 16 == 16 && bij && ((d0 + (uint32_t)(x - x0) * 32) & 0x3fff) + 7 * stride + 32 <= 0x4000;
                if (full && !one) {
                    const uint16_t (*t)[4] = (const uint16_t (*)[4])at;
                    for (int i = 0; i < 64; i++, t++) {
                        const uint8_t *z = s + (ps >> 3); uint32_t w = be32(z) << (ps & 7), px; VqE e = vq_b.e[w >> 22];
                        px = e.px;
                        if (__builtin_expect(!e.len, 0)) { uint32_t k = vq_slow(&vq_b, vq_peek(s, ps), &e.len); memcpy(&px, cb + 4 * (size_t)(k & 0xffff), 4); }
                        ps += e.len;
                        d[(*t)[0]] = (uint8_t)px; d[(*t)[1]] = (uint8_t)(px >> 8); d[(*t)[2]] = (uint8_t)(px >> 16); d[(*t)[3]] = (uint8_t)(px >> 24);
                    }
                    if (vq_hs) for (int i = 0; i < 256; i++) tmp[un[i]] = d[(i >> 5) * stride + (i & 31)];   /* what the original leaves outside a texture: the last block's */
                } else {
                    for (int cy = y * 16, r = 0; cy < ye; cy += 2, r++) for (int cx = x * 16, o = r * 32; cx < xe; cx += 2, o += 2) {
                        uint32_t k = 0, len = 0; if (!one) { k = vq_slow(&vq_b, vq_peek(s, ps), &len); ps += len; }
                        const uint8_t *z = cb + 4 * (size_t)(k & 0xffff); tmp[o] = z[0]; tmp[o + 1] = z[1]; tmp[o + 16] = z[2]; tmp[o + 17] = z[3];
                    }
                    for (int i = 0; i < 256; i++) c->spr[(d0 + (uint32_t)(x - x0) * 32 + (uint32_t)((i >> 5) * stride + (i & 31))) & 0x3fff] = tmp[un[i]];
                }
                if (!other && !one) pos = ps;
            } }
            while ((int32_t)(pk - SPR) > 0x1000) {
                ee_wr32(c, P, pk); c->r[4] = (uint64_t)(int64_t)(int32_t)tx; c->r[5] = (uint64_t)(int64_t)(int32_t)P; c->r[6] = (uint64_t)(int64_t)(int32_t)C1F8; c->r[7] = (uint64_t)(int64_t)(int32_t)C1FC; c->r[8] = 0;
                f_0016f5e8(c); pk = ee_rd32(c, P);
            }
        }
    }
    do {
        ee_wr32(c, P, pk); c->r[4] = (uint64_t)(int64_t)(int32_t)tx; c->r[5] = (uint64_t)(int64_t)(int32_t)P; c->r[6] = (uint64_t)(int64_t)(int32_t)C1F8; c->r[7] = (uint64_t)(int64_t)(int32_t)C1FC; c->r[8] = 1;
        f_0016f5e8(c); pk = ee_rd32(c, P);
    } while ((int32_t)(pk - SPR) > 0);
    ee_wr32(c, tx + 0x14, ee_rd32(c, C200)); ee_wr32(c, ee_rd32(c, C1F8), 0);
    ee_wr32(c, gp - 14564, 0);
    c->r[29] = (uint64_t)(int64_t)(int32_t)sp0;
    return 1;
}
int hle_vqDecompress(R5900 *c) {
    static int on = -1; if (on < 0) { on = getenv("CON_NOVQN") == NULL; vq_hs = getenv("CON_VQHASH") ? atoi(getenv("CON_VQHASH")) : 0; }
    uint32_t tx = (uint32_t)c->r[4], src = ee_rd32(c, ee_rd32(c, tx + 0x10)); uint64_t t = k_now_ns(), sp = c->r[29], pg = c->r[5];
    if (on) { int r = vq_run(c, tx, (uint32_t)c->r[5]); c->r[29] = sp; c->r[2] = (uint64_t)r; } else f_001712f8_gen(c);
    vq_ns += k_now_ns() - t; vq_n++;
    /* No room: every page of the cache is of a texture drawn in the last 3 frames. The game's thread asks again at once, a thousand times until its slice
       is over (khathuun_kattwo: 8 ms of every frame, standing still), but pages only get free when the game thread runs, which waits for this one. So:
       to sleep as at the end of the slice, one try a frame (23 Dec). CON_NOVQSLEEP=1: not */
    if (!c->r[2]) { static int ns = -1; if (ns < 0) ns = getenv("CON_NOVQSLEEP") != NULL; vq_full++; vq_fulls++; uint32_t gp = (uint32_t)c->r[28];
        if (!ns && !((ee_rd8(c, gp + VQ_LOCKED) | ee_rd8(c, gp + VQ_CLEARING)) & 255)) { f_002d5000(c); c->r[2] = 0; } }
    if (vq_hs && c->r[2]) {
        uint32_t a = vq_hash(c, tx, src, (uint32_t)c->r[28]), b; static unsigned ok, bad;
        if (on) { c->r[4] = (uint64_t)(int64_t)(int32_t)tx; c->r[5] = pg; f_001712f8_gen(c); c->r[29] = sp;
            if (c->r[2]) { b = vq_hash(c, tx, src, (uint32_t)c->r[28]); if (a == b) ok++; else bad++; fprintf(stderr, "[vqcheck] %u textures the same, %u differ\n", ok, bad); } }
    }
    return 1;
}

/* ---------------- 16:9 (23 Dec) ----------------
 * The game draws a 4:3 picture into 1280 x 448. For a 16:9 screen the picture is shown over the whole width and
 *  - the world gets more to the left and right: the x scale of the three projection matrix makers (x 0.7556 = 4:3 / 960:544) and
 *    the x of the culling frustum (/ 0.7556);
 *  - what is drawn flat (HUD, text, menus) keeps its shape: the x of its packets' vertices is squeezed by the same factor just before
 *    drawAddToList takes the packet (the DMA may start at once, so not after it). About the middle of the screen; in the HUD
 *    (runHUD) what lies on the left or right goes with that edge; over an object of the world (names, damage numbers, their place
 *    comes from the projection) about its own middle. Untextured rectangles over the whole width (fades, bars) stay.
 * CON_WIDE=0: 4:3 with black sides, as before. */
#define GLISTP 0x4844c8u
static int ws_on_ = -1;
int ws_on(void) {
    if (ws_on_ < 0) {
        const char *e = getenv("CON_WIDE");
#ifdef __vita__
        ws_on_ = e ? atoi(e) != 0 : 1;
#else
        ws_on_ = (e ? atoi(e) != 0 : 1) && !getenv("CON_SOFTGS");
#endif
    }
    return ws_on_;
}
#ifdef __vita__
#define WS_K ((4.0f / 3) / (960.0f / 544))
#else                                                    /* the PC version: the shape of the chosen resolution, 4:3 and wider; taken over between two pictures */
static float ws_k = 1; float pc_aspect(void);
#define WS_K ws_k
#endif
#define WS_X0 0x5800                                     /* the left edge in the GS's 12.4 coordinates; 1280 pixels wide */
#define WS_W (1280 * 16)
static int ws_flat, ws_ctx;                              /* in one of the flat drawing functions; 0 screen, 1 HUD, 2 over an object */
int ws_flat_now(void) { return ws_flat && ws_on(); }
unsigned long long ws_seen;                              /* the vblank of the last frame drawn wide (the presenter shows others 4:3: movies) */
static unsigned long ws_np[3], ws_nw, ws_nmap; static int ws_mapc;   /* in map::draw: what stays where it is */
typedef struct { int x0, x1; } WsBox;
static inline int ws_map(int x, int c) { return c + (int)((float)(x - c) * WS_K + (x >= c ? 0.5f : -0.5f)); }
/* goes over the GIF data [p, e): w = 0 finds the x range of the vertices, 1 squeezes them about c */
static void ws_walk(uint8_t *p, uint8_t *e, WsBox *b, int w, int c, int sc) {
#define VX(q) do { uint16_t v_; memcpy(&v_, (q), 2); if (!w) { if (v_ < b->x0) b->x0 = v_; if (v_ > b->x1) b->x1 = v_; } else { v_ = (uint16_t)ws_map(v_, c); memcpy((q), &v_, 2); } } while (0)
    while (p + 16 <= e) {
        uint64_t lo, hi; memcpy(&lo, p, 8); memcpy(&hi, p + 8, 8); p += 16;
        uint32_t n = lo & 0x7fff, flg = lo >> 58 & 3, nr = lo >> 60 & 15; if (!nr) nr = 16;
        if (flg == 0) {
            for (uint32_t i = 0; i < n; i++) for (uint32_t r = 0; r < nr; r++, p += 16) {
                if (p + 16 > e) return;
                uint32_t g = hi >> (r * 4) & 15;
                if (g == 5 || g == 4) VX(p);
                else if (g == 14) {
                    uint8_t a = p[8];
                    if (a == 5 || a == 4 || a == 0x0c || a == 0x0d) VX(p);
                    else if ((a == 0x40 || a == 0x41) && w && sc) {      /* the scissor, unless it is the whole width */
                        uint16_t x0, x1; memcpy(&x0, p, 2); memcpy(&x1, p + 2, 2);
                        if (x0 > 0 || x1 < 1279) { int m = (c - WS_X0) / 16; x0 = (uint16_t)(m + (int)floorf((x0 - m) * WS_K)); x1 = (uint16_t)(m + (int)ceilf((x1 - m) * WS_K)); if (x1 > 1279) x1 = 1279; memcpy(p, &x0, 2); memcpy(p + 2, &x1, 2); }
                    }
                }
            }
        } else if (flg == 1) {
            for (uint32_t i = 0; i < n * nr; i++, p += 8) {
                if (p + 8 > e) return;
                uint32_t g = hi >> (i % nr * 4) & 15;
                if (g == 5 || g == 4) VX(p);
            }
            if (n * nr & 1) p += 8;
        } else p += (size_t)n * 16;
    }
#undef VX
}
extern unsigned long long hw_frames;
void f_0015eb80_gen(R5900 *c);
int hle_drawAddToList(R5900 *c) {                        /* (packet, bucket, texture, record, ..): the packet ends at glistp */
    if (!ws_flat || !ws_on()) return 0;
    uint32_t a = (uint32_t)c->r[4] & 0x1ffffff, g; memcpy(&g, c->ram + GLISTP, 4); g &= 0x1ffffff;   /* (0x3...: uncached) */
    if (a < 0x8000 || g <= a + 32 || g > 0x02000000 || g - a > 0x40000) return 0;
    uint32_t v; memcpy(&v, c->ram + a + 12, 4);
    if (v >> 24 != 0x50) return 0;                       /* not one DIRECT */
    uint32_t q = v & 0xffff; if (!q) q = 0x10000;
    uint8_t *p = c->ram + a + 16, *e = p + (size_t)q * 16; if (e > c->ram + g) e = c->ram + g;
    ws_seen = hw_frames;
    if (c->ram[0x4866cc] && (uint32_t)c->r[6] != 0x8dd280u) return 0;   /* the loading screen (coreLoadingScreenRunning): only its title; the map scrolling behind goes on past the sides */
    WsBox b = {0x10000, -1};
    if (ws_mapc) {                                       /* the automap: its icons' vertices, or the scissor and the place, column and row steps of its cells */
        ws_walk(p, e, &b, 1, ws_mapc, 1);
        uint8_t *k = p + (size_t)q * 16 + 16; uint32_t u; if (k + 8 + 4 + 48 <= c->ram + g && (memcpy(&u, k + 8, 4), u == 0x6c0f0000u)) {
            float f, m = ws_mapc / 16.0f; k += 12; ws_nmap++;
            memcpy(&f, k, 4); f = m + (f - m) * WS_K; memcpy(k, &f, 4);
            for (int i = 1; i < 3; i++) { memcpy(&f, k + 16 * i, 4); f *= WS_K; memcpy(k + 16 * i, &f, 4); }
        }
        return 0;
    }
    ws_walk(p, e, &b, 0, 0, 0);
    if (b.x1 < 0) return 0;
    if (!(uint32_t)c->r[6] && b.x0 <= WS_X0 + 16 && b.x1 >= WS_X0 + WS_W - 48) { ws_nw++; return 0; }   /* no texture, the whole width */
    int m = WS_X0 + WS_W / 2;
    if (ws_ctx == 2) m = (b.x0 + b.x1) / 2;
#ifdef _WIN32
    /* The inner co-op frames reach the center gap. Keep them with their
       fills and badges, allowing for transparent padding across the middle. */
    else if (ws_ctx == 1 && local_coop()) {
        int mid = (b.x0 + b.x1) / 2;
        if (b.x1 <= m || (mid < m - WS_W / 20 && b.x1 <= m + WS_W / 40)) m = WS_X0;
        else if (b.x0 >= m || (mid > m + WS_W / 20 && b.x0 >= m - WS_W / 40)) m = WS_X0 + WS_W;
    }
#endif
    else if (ws_ctx == 1) { if (b.x1 < WS_X0 + WS_W * 45 / 100) m = WS_X0; else if (b.x0 > WS_X0 + WS_W * 55 / 100) m = WS_X0 + WS_W; }
    ws_np[ws_ctx]++;
    ws_walk(p, e, &b, 1, m, ws_ctx != 2);
    return 0;
}
#define WS_FLAT(addr) void f_##addr##_gen(R5900 *c); int hle_ws_##addr(R5900 *c) { if (!ws_on()) return 0; int o = ws_flat; ws_flat = 1; f_##addr##_gen(c); ws_flat = o; return 1; }
#define WS_CTX(addr, k) void f_##addr##_gen(R5900 *c); int hle_ws_##addr(R5900 *c) { if (!ws_on()) return 0; int o = ws_ctx; ws_ctx = k; f_##addr##_gen(c); ws_ctx = o; return 1; }
WS_FLAT(0016d6d8) WS_FLAT(0016d978) WS_FLAT(0016e658) WS_FLAT(0016e860) WS_FLAT(0016ec08) WS_FLAT(0016e448) WS_FLAT(0016e050) WS_FLAT(00172f88)
/* map::draw(this, position, icon callback, angle, centre x, centre y, zoom, radius x, radius y, ..): the automap. All of it goes about one
   place, the edge it is near to or the middle (its cells are drawn by a VU1 program: ws_map_cells) */
void f_0015c628_gen(R5900 *c);
/* map::draw sends the cells in strips of 29 columns, each with all rows in reach of the window. Called at the start of each strip (tools/
   hle_patch.py): the rows from the first to the last with something to see (vu_map_cells: strength 8), strips without any left out.
   Returns the first row, -1: no strip left. The function's locals: 312 the strip's first column, 284 the end of the columns, 280 and 288 the rows */
static int ms_first, ms_r0, ms_r1; static unsigned long ms_rows, ms_all;
int ee_map_strip(R5900 *c, uint32_t sp) {
    static int off = -1; if (off < 0) off = getenv("CON_NOMAPCELLS") != NULL;
    if (ms_first) { ms_first = 0; ms_r0 = (int)ee_rd32(c, sp + 280); ms_r1 = (int)ee_rd32(c, sp + 288); }
    if (off || ms_r0 < 0 || ms_r1 > 216) return (int)ee_rd32(c, sp + 280);
    const int end = (int)ee_rd32(c, sp + 284);
    for (int x = (int)ee_rd32(c, sp + 312); x < end; x += 29) {
        int w = end - x < 30 ? end - x : 30, a = -1, b = -1; if (x < 0 || x + w > 216) return (int)ee_rd32(c, sp + 280);
        for (int r = ms_r0; r < ms_r1; r++) {
            const uint8_t *p = c->ram + 0x3347c0 + (r * 216 + x) * 2; uint32_t o = 0, v; int i = 0;
            for (; i + 2 <= w; i += 2) { memcpy(&v, p + 2 * i, 4); o |= v; } if (i < w) o |= (uint32_t)p[2 * i + 1] << 8;
            if (o & 0xf800f800u) { if (a < 0) a = r; b = r; }
        }
        ms_all += (unsigned long)(ms_r1 - ms_r0); if (a < 0) continue;
        a = a > ms_r0 ? a - 1 : a; b = b + 2 < ms_r1 ? b + 2 : ms_r1; ms_rows += (unsigned long)(b - a);   /* a quad has corners in the row above it */
        ee_wr32(c, sp + 312, (uint32_t)x); ee_wr32(c, sp + 280, (uint32_t)a); ee_wr32(c, sp + 288, (uint32_t)b);
        return a;
    }
    return -1;
}
int hle_ws_0015c628(R5900 *c) {
    ms_first = 1;
    { static int n = -1; if (n < 0) n = getenv("CON_MAPDUMP") ? atoi(getenv("CON_MAPDUMP")) : 0;   /* the 216 x 216 cells at the n-th call */
      if (n > 0 && !--n) { FILE *f = fopen("ux0:data/conr/mapcells.bin", "wb"); if (f) { fwrite(c->ram + 0x3347c0, 1, 216 * 216 * 2, f); fclose(f); }
          fprintf(stderr, "[map] draw: centre %.1f %.1f, zoom %.3f, radius %.1f %.1f\n", c->fpr[12].f, c->fpr[13].f, c->fpr[14].f, c->fpr[15].f, c->fpr[16].f); } }
    if (!ws_on()) return 0;
    /* centre 0: the big map, in the middle. 200 of 320: the small one, squeezed towards the edge; between them it slides, so does the fixed point */
    float cx = c->fpr[12].f; if (!(cx >= -200 && cx <= 200)) cx = cx > 0 ? 200 : -200;
    int o = ws_flat; ws_flat = 1; ws_mapc = WS_X0 + WS_W / 2 + (int)(cx * (320.0f / 200) * 32); f_0015c628_gen(c); ws_flat = o; ws_mapc = 0; return 1;
}
WS_CTX(001c2480, 1) WS_CTX(001a1e58, 0)   /* runHUD, Player::playerItemScan ("Talk to ..", at the bottom); then what floats over objects: the msg_draw of FlyingText, NPC, Player, Gnome, GnomeNavigator, Rondo; drawGold */
volatile unsigned ev_hit;   /* the vblank somebody was last hurt ([event], gxm_be.inc): Creature::newDamageHandler, Player::playerDamageHandler */
int hle_evHit(R5900 *c) { (void)c; ev_hit = (unsigned)hw_frames; return 0; }
WS_CTX(001d9460, 2)
WS_CTX(001c45d0, 2) WS_CTX(00196fc8, 2) WS_CTX(002013d0, 2) WS_CTX(00201df8, 2) WS_CTX(00231ac0, 2) WS_CTX(002329a0, 2)
int hle_wsMakeView(R5900 *c) { if (ws_on()) { c->fpr[12].f *= WS_K; ws_seen = hw_frames; } return 0; }          /* matMake*ViewMatrix(m, x scale, ..) */
int hle_wsSetFrustum(R5900 *c) { if (ws_on()) c->fpr[13].f *= 1.0f / WS_K; return 0; }                       /* worldSetFrustum(fov, x, clip fov, y) */
void ws_report(void) {
    if (ws_np[0] + ws_np[1] + ws_np[2] + ws_nw) fprintf(stderr, "  [wide] flat packets squeezed: screen %lu, HUD %lu, over objects %lu; whole width kept %lu\n", ws_np[0], ws_np[1], ws_np[2], ws_nw);
    if (ws_nmap) fprintf(stderr, "  [wide] strips of the automap squeezed: %lu; rows of cells sent %lu of %lu\n", ws_nmap, ms_rows, ms_all); ws_nmap = ms_rows = ms_all = 0;
    ws_np[0] = ws_np[1] = ws_np[2] = ws_nw = 0;
}

/* ---- the game's 30 fps mode, kept (engineFrameEnd). The engine has two: 60 (three 640 x 224 pictures) and, once 30 frames came
   late, 30 (one 640 x 448 picture, up to two steps of game time per frame); frames that take the EE under one vblank bring the
   first back. On the Vita that means going to and fro, each time with other picture buffers and other text. engineSetVideoMode's
   own conditions hold here too (not at boot, not during a blend). CON_FPS30=0 / 1; default: on the Vita */
/* A late frame pays only what it is late (23 Dec). engineFrameEnd waits for a vblank after every frame (the PS2 had room for two whole pictures
   only and copied one over the other right behind the beam), so 34 ms of work became 50 on the Vita: fights with 28-33 ms a frame on the game
   thread ran at 22 fps, and a single long frame was a jerk though the next had 9 ms to spare. Here the screen gets a copy of its own at the
   next vblank anyway. Frames are due every 2 vblanks: one that is done in time waits as before; a late one goes on at once and the next is still
   due 2 vblanks after this one was. Late by a vblank or more: whole vblanks are written off. The game's time goes by what was due, not by when it
   got there. tools/hle_patch.py puts ee_frame_late in front of the wait and ee_frame_steps behind the division. CON_NOCATCHUP=1: the old way;
   CON_CATCHUP_TOGGLE=1: both in turn, 10 s each. CON_BUSYGAME=<a>,<b>: tests: every frame a to b ms longer. */
#define VBP 16683350ll
extern int64_t hw_vb_time(void), hw_vb_game(void); static int fl_on = -1, fl_steps; static int64_t fl_due; static unsigned fl_n, fl_late, fl_lost; static double fl_ms; static unsigned fl_one;
#ifndef __vita__
extern int pc_hi; int pc_two;                            /* the PC version: whole pictures always (the other mode draws every second line in turn: they flicker, and letters lose half of their lines); pc_two: 30 a second */
#endif
int ee_frame_late(R5900 *c) {
    static int tog; if (fl_on < 0) { fl_on = getenv("CON_NOCATCHUP") == NULL; tog = getenv("CON_CATCHUP_TOGGLE") != NULL; }
    if (tog) { int o = !(hw_frames / 600 & 1); if (o != fl_on) { fl_on = o; fprintf(stderr, "[catchup] %s at vblank %llu\n", o ? "on" : "off", hw_frames); } }
    fl_steps = 0; if (!fl_on || !ee_rd32(c, 0x4843e4)) { fl_due = 0; return 0; }          /* fullFrameMode: the 30 fps mode only */
#ifndef __vita__
    if (pc_hi) { fl_due = 0; return 0; }                    /* above 60: a picture every (short) vblank, the steps by the clock (hle_fps.c) */
    const int nv = pc_two ? 2 : 1;
#else
    const int nv = 2;
#endif
    int64_t t = hw_vb_game(), was = fl_due, due = was + nv * VBP; fl_n++;
    if (!was || t - due > 6 * VBP || t < due - nv * VBP) { fl_due = (t / VBP + 1) * VBP; return 0; }        /* the start, a load */
    if (t < due) { fl_due = (t / VBP + 1) * VBP; fl_one += due - fl_due >= VBP; if (fl_due > due) fl_due = due; fl_steps = (int)((fl_due - was) / VBP); return 0; }
    int64_t l = (t - due) / VBP; fl_late++; fl_lost += (unsigned)l; fl_ms += (double)(t - due) / 1e6; fl_due = due + l * VBP; fl_steps = nv + (int)l;
    ee_wr32(c, (uint32_t)c->r[28] - 13696, 0); return 1;
}
uint32_t ee_frame_steps(uint32_t n) { return fl_steps > 0 ? (uint32_t)fl_steps : n; }
void frame_late_report(void) { extern unsigned long lead_n; if (fl_n) fprintf(stderr, "  [catchup] %u frames, %u late (%.1f ms on average) went on at once, %u vblanks written off; %lu vblanks given early, %u frames of one\n", fl_n, fl_late, fl_late ? fl_ms / fl_late : 0, fl_lost, lead_n, fl_one); lead_n = fl_one = 0; fl_n = fl_late = fl_lost = 0; fl_ms = 0; }
/* CON_LAG=<dma>,<gs>,<render>: tests: that many ms (half to one and a half times) more a frame for each of these threads, as the Vita is slow with them */
/* CON_SPIKE=<game>,<dma>,<gs>,<render>,<every>: tests: that many ms more for each thread in one frame of so many */
static int spike(int t) {
    static int v[5] = {-1}; if (v[0] < 0) { int a[5] = {0, 0, 0, 0, 60}; const char *e = getenv("CON_SPIKE"); if (e) sscanf(e, "%d,%d,%d,%d,%d", a, a + 1, a + 2, a + 3, a + 4); for (int i = 4; i >= 0; i--) v[i] = a[i]; }
    static unsigned n[4]; if (!v[t] || ++n[t] % (unsigned)v[4]) return 0; if (t) sceKernelDelayThread((unsigned)v[t] * 1000); return v[0]; }
void frame_lag(int t) {
    static int v[3] = {-1}; if (v[0] < 0) { int a[3] = {0, 0, 0}; const char *e = getenv("CON_LAG"); if (e) sscanf(e, "%d,%d,%d", a, a + 1, a + 2); v[1] = a[1]; v[2] = a[2]; v[0] = a[0]; }
    spike(t + 1); if (v[t] <= 0) return; static uint32_t s[3] = {1, 2, 3}; s[t] = s[t] * 1103515245u + 12345u; sceKernelDelayThread((unsigned)v[t] * (500 + (s[t] >> 8) % 1000)); }
static void busy_game(R5900 *c) {
    static int a = -1, b; if (a < 0) { const char *e = getenv("CON_BUSYGAME"); a = b = 0; if (e) { a = atoi(e); e = strchr(e, ','); b = e ? atoi(e + 1) : a; } }
    static int nl = -1, live; if (nl < 0) nl = getenv("CON_BUSYNET") ? atoi(getenv("CON_BUSYNET")) : 0; if (nl) { extern int hle_netLive(void); live = hle_netLive() ? live + 1 : 0; if (live < nl) return; }      /* CON_BUSYNET=<n>: tests: only from the n-th frame of an online game */
    int sp = spike(0); if (sp) { int64_t e = hw_vb_time() + sp * 1000000ll; while (hw_vb_time() < e) { EE_POLL(c); } }
    if (!a && !b) return; static uint32_t s = 1; s = s * 1103515245u + 12345u; int64_t e = hw_vb_time() + a * 1000000ll + (b > a ? (int64_t)(s >> 8) % ((b - a) * 1000000ll) : 0);
    while (hw_vb_time() < e) { EE_POLL(c); }
}
int hle_fps30(R5900 *c) {
    static int on = -1; mg_warp(c); mg_shop(c); hle_netFrame(c);
#ifndef __vita__
    ws_k = (4.0f / 3) / pc_aspect();
#endif
    mg_objects(c); busy_game(c);
    if (on < 0) {
        const char *e = getenv("CON_FPS30");
#ifdef __vita__
        on = e ? atoi(e) : 1;
#else
        on = e ? atoi(e) : 0;
#endif
    }
#ifndef __vita__
    { extern int fps_frame(R5900 *c); pc_two = fps_frame(c); if (!getenv("CON_FPS30")) on = 1; }
#endif
    if (!on) return 0;
    { extern volatile int lead_sema; extern unsigned long long lead_frame; lead_frame = hw_frames; lead_sema = ee_rd32(c, 0x4843e4) ? (int)ee_rd32(c, (uint32_t)c->r[28] - 3988) : 0; }   /* hw_idle */
    if (!ee_rd32(c, 0x4843e4)) {                              /* fullFrameMode */
        if (!ee_rd32(c, 0x48441c) && (int32_t)ee_rd32(c, 0x484428) > 0x7f) {   /* engineDisable30fps, compositeAlpha */
            ee_wr32(c, 0x4843e4, 1); ee_wr32(c, 0x4843e0, 0); ee_wr32(c, 0x484474, 1);   /* fullFrameMode, trippleBufferMode, engineFullFrameMode */
        }
    }
    else ee_wr32(c, (uint32_t)c->r[28] - 13700, 0);           /* switchToHalfCounter: vblanks won so far */
    return 0;
}

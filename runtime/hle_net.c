/* Online play (29 Dec). The PS2 game: Sony's lobby (launchSRS, a program of its own; its servers are gone) only filled in a block of settings at 0x333130:
   how many players, which one this console is, where the others are. From there on the game's own code does everything over four calls of the SDK's network
   library: netDoNewLaunch sends every hero to everybody, netGameStep sends the buttons, runs the game a little ahead and puts it right.
   Here the lobby is ours (the pages below; sessions, passwords and encryption: net/conet.c; the Vita's side: net/netvita.c, net/voice.c) and those calls go
   through it. The game sees made-up addresses: 10.77.0.<player + 1>, port 3000. */
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include "ee.h"
#if defined(__vita__) || defined(_WIN32)
#include "net/plat.h"
#include "net/gamepkt.h"
#define NB 0x333130u                                          /* the block */
#define GP(o) ((uint32_t)c->r[28] + (o))
#define RET(v) do { c->r[2] = (uint64_t)(int64_t)(int32_t)(v); return 1; } while (0)
#define ADR 0x0a4d0001u
extern unsigned long long hw_frames;
static int game, me, nplay; static const char *lost; static int bad[CN_MAXP], out_[CN_MAXP], alone; static unsigned nt_tx, nt_rx, nt_bad, st_same, st_diff;      /* game: the players are fixed, the game's own code talks */

int hle_netLive(void) { return game; }
/* ---- the SDK's calls */
int hle_netInitLib(R5900 *c) { RET(game ? 0 : -1); }
int hle_netModule(R5900 *c) { if (!game) return 0; RET(-1); }                      /* sceSifSearchModuleByName: no modem */
int hle_netIfList(R5900 *c) { ee_wr32(c, (uint32_t)c->r[6], 1); RET(1); }
int hle_netIfCtl(R5900 *c) { uint32_t a = (uint32_t)c->r[8]; for (int i = 0; i < 16; i++) ee_wr8(c, a + i, 0); ee_wr32(c, a + 4, ADR + me); RET(0); }      /* 9: this console's address */
int hle_netCreate(R5900 *c) { RET(1); }
int hle_netSendTo(R5900 *c) {
    uint32_t p = (uint32_t)c->r[7], n = (uint32_t)c->r[8]; int to = (int)(ee_rd32(c, (uint32_t)c->r[10] + 4) - ADR); static uint8_t b[CN_GAMEMAX];
    if (!game || to < 0 || to >= nplay || to == me || n > CN_GAMEMAX) RET(n);
    for (uint32_t i = 0; i < n; i++) b[i] = ee_rd8(c, p + i);
    static int bt = -1; if (bt < 0) { const char *s = getenv("CON_NETBAD"); bt = s ? atoi(s) : 0; }      /* test: every n-th packet of play is damaged on purpose */
    if (bt && n > 12 && b[1] == 0xbd && nt_tx > 300 && nt_tx % bt == 0) for (int i = 0; i < 6; i++) b[8 + rand() % (n - 8)] = (uint8_t)rand();
    np_lock(); cn_game_send(np, to, b, n); np_unlock(); nt_tx++; RET(n);
}
int hle_netRecvFrom(R5900 *c) {
    uint32_t p = (uint32_t)c->r[7], max = (uint32_t)c->r[8], a = (uint32_t)c->r[10], port = (uint32_t)c->r[11]; static uint8_t b[CN_GAMEMAX]; int f = 0, n = -1;
    if (game) { np_lock(); n = cn_game_recv(np, &f, b, max > CN_GAMEMAX ? CN_GAMEMAX : (int)max); np_unlock(); }
    if (n < 0 || f >= nplay) RET(-541);
    uint32_t hand[16]; for (int i = 0; i < 16; i++) hand[i] = ee_rd32(c, 0x4f3ed0 + 4 * i);
    uint32_t go = 0; for (int i = 0; i < nplay; i++) if (ee_rd8(c, 0x4e2280 + 17632 * i + 17621) || ee_rd8(c, 0x4e2280 + 17632 * i + 17622)) go |= 1u << i;
    GpCtx g = { nplay, f, go, ee_rd32(c, 0x333278 + 252 * f + 60), (int32_t)ee_rd32(c, GP(-16820)), hand };
    int ok = gp_ok(&g, b, n); if (ok == 2) { static unsigned late; if (late++ < 40) fprintf(stderr, "[net] not now: id %x from %d, %d bytes, step %d (here %d), %02x %02x %02x %02x, going %x\n", gp32(b), f, n, gp32(b + 4), g.mine, b[8], b[9], b[10], b[11], go); return hle_netRecvFrom(c); }
    if (!ok) {                                    /* cannot be a mistake of the line, every packet is signed: a changed game, or a bug */
        nt_bad++; if (bad[f]++ < 5) fprintf(stderr, "[net] BAD game packet from player %d: id %x, %d bytes, %02x %02x %02x %02x\n", f, gp32(b), n, b[8], b[9], b[10], b[11]);
        if (getenv("CON_NETBAD")) { char x[256]; for (int i = 0; i < n && i < 120; i++) sprintf(x + 2 * i, "%02x", b[i]); fprintf(stderr, "[net] BADHEX %s\n", x); }
        if (me == 0 && bad[f] == 5) { fprintf(stderr, "[net] player %d is sent away\n", f); np_lock(); cn_kick(np, f); np_unlock(); }
        return hle_netRecvFrom(c);
    }
    for (int i = 0; i < n; i++) ee_wr8(c, p + i, b[i]);
    for (int i = 0; i < 16; i += 4) ee_wr32(c, a + i, 0);
    ee_wr32(c, a + 4, ADR + f); if (port) ee_wr32(c, port, 3000);
    nt_rx++; RET(n);
}
/* the USB headset's code (commProcessReal, every frame of a network game) looks for the headset for ever: there is none, voice goes another way */
int hle_commProcess(R5900 *c) { (void)c; return 1; }
/* compareStatePackets(mine, theirs, machine): the game's own check that two consoles are in step (a sum over the state of a step) */
int hle_cmpState(R5900 *c) {
    uint32_t a = (uint32_t)c->r[4], b = (uint32_t)c->r[5]; if (!ee_rd32(c, a)) return 0;
    if (ee_rd32(c, a + 8) == ee_rd32(c, b + 8)) st_same++;
    else if (st_diff++ < 40) fprintf(stderr, "[net] OUT OF STEP with machine %d: step %x, %08x %08x against %08x %08x, frame %llu\n", (int)c->r[6], ee_rd32(c, a), ee_rd32(c, a + 4), ee_rd32(c, a + 8), ee_rd32(c, b + 4), ee_rd32(c, b + 8), hw_frames);
    return 0;
}
/* ---- drawing, with the game's own fonts and frames. Texts are laid down at 0xa1000 (below the program, unused) */
#define TX 0xa1000u
void f_00172bc8(R5900 *c); void f_00172f88(R5900 *c); void f_001743c8(R5900 *c); void f_00174420(R5900 *c); void f_00172728(R5900 *c); void f_0016ec08(R5900 *c); void f_00165dc0(R5900 *c); void f_0024d308(R5900 *c);
void f_001ca528(R5900 *c); void f_002caab8(R5900 *c); void f_0012a190(R5900 *c); void f_001351c0(R5900 *c); void f_001c7600(R5900 *c); void f_001c75b0(R5900 *c);
#define YEL 0x8040c8e0u
#define GRY 0x80606060u
#define WHT 0x80a0a0a0u
#define GRN 0x8040a040u
#define RED 0x804040c0u
static void wr_s(R5900 *c, uint32_t a, const char *s) { do ee_wr8(c, a++, (uint8_t)*s); while (*s++); }
static R5900 keep; static void in(R5900 *c) { keep = *c; c->r[29] = (int32_t)((uint32_t)c->r[29] - 128); } static void back(R5900 *c) { *c = keep; }
#define A(i, v) c->r[4 + (i)] = (int64_t)(int32_t)(v)
static void text(R5900 *c, int x, int y, uint32_t col, int mid, const char *f, ...) {
    static unsigned k; char t[200]; va_list v; va_start(v, f); vsnprintf(t, sizeof t, f, v); va_end(v); if (!t[0]) return;
    uint32_t a = TX + 256 * (k++ % 32); wr_s(c, a, t); in(c);
    A(0, ee_rd32(c, GP(-11596))); A(1, 7); A(2, col); A(3, -1); f_00172bc8(c); A(0, x); A(1, y); A(2, a); A(3, 10000); if (mid) f_00174420(c); else f_001743c8(c);
    f_00172f88(c); back(c);
}
static void boxz(R5900 *c, int x, int y, int w, int h, uint32_t col, int z) { in(c); A(0, x); A(1, y); A(2, x + w); A(3, y + h); A(4, z); A(5, col); f_0016ec08(c); back(c); }
static void box(R5900 *c, int x, int y, int w, int h, uint32_t col) { boxz(c, x, y, w, h, col, 6); }
static void panel(R5900 *c, int x, int y, int w, int h) { boxz(c, x + 8, y + 8, w - 16, h - 16, 0x72101408u, 5); in(c); A(0, x); A(1, y); A(2, w); A(3, h); A(4, 6); A(5, 0x80808080u); A(6, 0); A(7, 1); ee_wr32(c, (uint32_t)c->r[29], 0); f_00172728(c); back(c); }
static void click(R5900 *c) { in(c); c->r[4] = 0x4844f0; c->r[5] = 0x464450; f_00165dc0(c); if (c->r[2]) { c->r[4] = c->r[2]; c->r[5] = 0; c->fpr[12].f = 1; f_0024d308(c); } back(c); }

static int touch_mid(void);
/* the same for the PC version's pages in Options (hle_pcmenu.c) */
void ui_text(R5900 *c, int x, int y, uint32_t col, int mid, const char *t) { text(c, x, y, col, mid, "%s", t); }
void ui_box(R5900 *c, int x, int y, int w, int h, uint32_t col) { boxz(c, x, y, w, h, col, 5); }
void ui_panel(R5900 *c, int x, int y, int w, int h) { panel(c, x, y, w, h); }
void ui_click(R5900 *c) { click(c); }
#ifdef __vita__
#define THIS_ "console"
#define T_HOLD "To talk: hold the top middle of the touch screen."
#define T_PLAY1 "Tap the top middle of the screen to write, hold it to talk."
#define T_PLAY2 "Tap the top middle of the screen to write."
#define T_WIFI "Turn on Wi-Fi in the Vita's settings and try again."
#else
#include "pc.h"
void ime_show(char *title, char *text, int n);
static char th_[3][96]; static const char *hint(int i) { snprintf(th_[i], 96, i == 0 ? "To talk: hold %s." : i == 1 ? "%s: write   %s, held: talk" : "%s: write", pc_keyname(pc_cfg.key[i ? A_WRITE : A_TALK]), pc_keyname(pc_cfg.key[A_TALK])); return th_[i]; }
#define THIS_ "computer"
#define T_HOLD hint(0)
#define T_PLAY1 hint(1)
#define T_PLAY2 hint(2)
#define T_WIFI "Connect it and try again."
/* what is being typed: no system keyboard here */
static void typing(R5900 *c) {
    if (ime_on != 1) return; char a[128], b[128]; ime_show(a, b, 128); size_t n = strlen(b); const char *s = n > 46 ? b + n - 46 : b; char t[64]; snprintf(t, sizeof t, "%s%s", s, np_ms() / 400 & 1 ? "_" : " ");
    panel(c, 70, 170, 500, 100); text(c, 320, 188, YEL, 1, "%s", a); text(c, 96, 214, WHT, 0, "%s", t); text(c, 320, 242, GRY, 1, "Enter: done    Esc: cancel    Ctrl+V: paste");
}
#endif
/* ---- the pages */
enum { U_OFF, U_SETUP, U_LOBBY, U_BROWSE, U_JOINING, U_TOLD };
enum { K_NONE, K_NAME, K_PASS, K_JPASS, K_ADDR, K_CHAT };
static const char *const dif[4] = {"", "Adventurer", "Champion", "Legend"}, *const race[5] = {"Barbarian", "Wood Elf", "High Elf", "Erudite", "Dark Elf"}, *const vm[3] = {"hold to talk", "always on", "off"};
static const char *const why[] = {"", "No answer from the session.", "Wrong password.", "The session is full.", "That game has already started.", "The other console runs another version of the game.", "The session turns players away right now: too many tries. Wait a little.", "The connection was lost.", "The host closed the session.", "The host sent you away."};
static int ui, kb, cur, confirm, leader; static char sname[CN_NAME], spass[33], told[2][80], hname[CN_HERO], jname[CN_NAME]; static int maxp = 4, inet = 1, hcls, hlev, hdif; static uint8_t pick[16]; static CnAddr jaddr; static int jsid, jrelay;
static struct { uint8_t from; char t[CN_TEXT + 1]; } log_[5]; static int logn;
static void say(const char *a, const char *b) { snprintf(told[0], 80, "%s", a); snprintf(told[1], 80, "%s", b ? b : ""); }
static void note(int from, const char *t) {                   /* a long line takes several */
    do { int n = (int)strlen(t), k = n; if (n > 44) { k = 44; while (k > 20 && t[k] != ' ') k--; if (k == 20) k = 44; }
        if (logn == 5) { memmove(log_, log_ + 1, sizeof log_[0] * 4); logn--; } log_[logn].from = from; snprintf(log_[logn].t, sizeof log_[0].t, "%.*s", k, t); logn++; t += k; while (*t == ' ') t++; from |= 128; } while (*t);
}
static void foot(R5900 *c, const char *t) { text(c, 320, 412, 0x80466464u, 1, "%s", t); }
static void bars(R5900 *c, int x, int y, int ms) {            /* the ping: four bars and the number */
    int n = ms < 0 ? 0 : ms < 60 ? 4 : ms < 120 ? 3 : ms < 200 ? 2 : 1; uint32_t col = n >= 3 ? 0x8040c040u : n == 2 ? 0x8030b0d0u : 0x803030d0u;
    for (int i = 0; i < 4; i++) box(c, x + 6 * i, y + 11 - 3 * i, 4, 4 + 3 * i, i < n ? col : 0x60303030u);
    if (ms >= 0) text(c, x + 28, y, WHT, 0, "%d", ms > 999 ? 999 : ms);
}
static void hero_in(R5900 *c) {                               /* the hero of this console, from the block the game's setSRSInfo fills in */
    in(c); f_001ca528(c); back(c); char k[40]; int i;
    for (i = 0; i < CN_HERO - 1; i++) { uint8_t b = ee_rd8(c, NB + 135 + i); if (!b) break; hname[i] = b >= 32 && b < '{' ? (char)b : '?'; } hname[i] = 0;
    for (i = 0; i < 39; i++) k[i] = (char)ee_rd8(c, NB + 199 + i);
    k[39] = 0; hcls = 0; for (int r = 0; r < 10; r++) { uint32_t p = ee_rd32(c, 0x4293e8 + 4 * r); int j = 0; while (k[j] && ee_rd8(c, p + j) == (uint8_t)k[j]) j++; if (!k[j] && !ee_rd8(c, p + j) && j) hcls = r; }
    hlev = ee_rd8(c, NB + 295); if (getenv("CON_NETDIF")) ee_wr32(c, GP(-11544), atoi(getenv("CON_NETDIF"))); hdif = (int)ee_rd32(c, GP(-11544)); if (hdif < 1 || hdif > 3) hdif = 1;
    fprintf(stderr, "[net] hero ready: class %d, level %d, difficulty %d, flags %x\n", hcls, hlev, hdif, ee_rd8(c, NB));
}
static void me_ready(int r) { snprintf(np->hero.name, CN_HERO, "%s", hname); np->hero.cls = hcls; np->hero.level = hlev; np->hero.ready = r; }      /* locked */
static void leave(R5900 *c) {                                 /* back to "Join Existing Game / Create New Game" */
    np_close(); uint32_t r = ee_rd32(c, GP(-3836)); if (r) ee_wr8(c, r, 0); ee_wr32(c, GP(-11852), 0x428760); ee_wr32(c, GP(-11856), 2); ui = U_OFF; game = 0; kb = K_NONE; memset(spass, 0, sizeof spass);
}
static void go(R5900 *c) {                                    /* everybody is ready: the game's own launch */
    int n; np_lock(); me = np->my; n = nplay = np->n; np_unlock(); game = 1; st_same = st_diff = nt_tx = nt_rx = nt_bad = 0; alone = 0; lost = 0; memset(bad, 0, sizeof bad); memset(out_, 0, sizeof out_);
    ee_wr8(c, NB + 4, n); ee_wr8(c, NB + 5, 0); ee_wr8(c, NB + 6, me);
    for (int i = 0; i < 4; i++) { int v = i < n; uint8_t ip[4] = {10 * v, 77 * v, 0, (i + 1) * v}; for (int k = 0; k < 4; k++) { ee_wr8(c, NB + 263 + 4 * i + k, ip[k]); ee_wr8(c, NB + 279 + 4 * i + k, ip[k]); } ee_wr32(c, NB + 296 + 4 * i, 3000); ee_wr32(c, NB + 312 + 4 * i, 3000); }
    fprintf(stderr, "[net] start: player %d of %d, frame %llu\n", me, n, hw_frames); ui = U_OFF; ee_wr32(c, GP(-11856), ee_rd32(c, GP(-11856)) + 1);
}
static int locks(R5900 *c, int x, int y) { box(c, x + 2, y + 1, 8, 2, YEL); box(c, x + 1, y + 2, 2, 5, YEL); box(c, x + 9, y + 2, 2, 5, YEL); box(c, x, y + 7, 12, 8, YEL); return 0; }
static void keyboard(R5900 *c) {
    char t[CN_TEXT + 1]; int r = ime_poll(t, sizeof t), k = kb; if (!r) return;
    kb = K_NONE; if (r < 0) return;
    if (k == K_NAME) snprintf(sname, sizeof sname, "%.24s", t); else if (k == K_PASS) snprintf(spass, sizeof spass, "%.32s", t);
    else if (k == K_CHAT) { np_lock(); cn_say(np, t); np_unlock(); }
    else if (k == K_ADDR) { memset(&jaddr, 0, sizeof jaddr); if (np_addr(t, &jaddr.ip, &jaddr.port)) { say("That is no address.", "It looks like 203.0.113.7:36100. The host sees it on the session's page."); ui = U_TOLD; leader = U_BROWSE; return; } jsid = 0; snprintf(jname, sizeof jname, "%s", "the address"); kb = K_JPASS; ime_open("Password (leave empty if there is none)", "", 32, 0); }
    else if (k == K_JPASS) { np_lock(); cn_join(np, &jaddr, jsid ? pick : NULL, t); me_ready(0); np_unlock(); ui = U_JOINING; }
    memset(t, 0, sizeof t); (void)c;
}
static void ask(int k, const char *title, const char *t, int max, int num) { if (!ime_open(title, t, max, num)) kb = k; }

static void p_setup(R5900 *c, uint32_t hit, int up, int dn, int side) {
    static const char *const l[7] = {"Session Name", "Password", "Players", "Seen By", "Voice Chat", "", "Create Session"};
    panel(c, 90, 60, 460, 300); text(c, 320, 78, YEL, 1, "Create Online Session");
    if (up) do cur = (cur + 6) % 7; while (cur == 5);
    if (dn) do cur = (cur + 1) % 7; while (cur == 5);
    if (hit & 0x40 && cur == 0) ask(K_NAME, "Session name", sname, 24, 0);
    if (hit & 0x40 && cur == 1) ask(K_PASS, "Password (empty: everybody may join)", spass, 32, 0);
    int d = side ? side : (hit & 0x40) ? 1 : 0;
    if (cur == 2 && d) maxp = 2 + (maxp - 2 + 3 + d) % 3;
    if (cur == 3 && d) inet ^= 1;
    if (cur == 4 && d) { np_set.voice = (np_set.voice + 3 + d) % 3; np_save(); }
    for (int i = 0; i < 7; i++) { uint32_t k = i == cur ? YEL : WHT; int y = 112 + 28 * i; if (i == 6) { text(c, 320, y, k, 1, "%s", l[i]); continue; } text(c, 120, y, k, 0, "%s", l[i]);
        if (i == 0) text(c, 290, y, k, 0, "%s", sname); if (i == 1) text(c, 290, y, k, 0, "%.*s", spass[0] ? (int)strlen(spass) > 16 ? 16 : (int)strlen(spass) : 4, spass[0] ? "****************" : "none"); if (i == 2) text(c, 290, y, k, 0, "up to %d", maxp);
        if (i == 3) text(c, 290, y, k, 0, "%s", inet ? "internet + network" : "same network only"); if (i == 4) text(c, 290, y, k, 0, "%s", vm[np_set.voice]); }
    text(c, 120, 252, GRY, 0, "%s, for heroes around level %d", dif[hdif], hlev);
    text(c, 320, 322, GRY, 1, "%s", cur == 3 && inet ? "Players on the internet can see your address." : cur == 4 ? T_HOLD : "");
    foot(c, "~ Select    { Back");
    if (hit & 0x40 && cur == 6) { snprintf(np_set.name, sizeof np_set.name, "%s", sname); np_save(); np_lock(); me_ready(1); cn_host(np, sname, spass, hdif, hlev, maxp, inet); np_unlock(); np_inet = inet; logn = 0; ui = U_LOBBY; cur = 0; voice_run(1); fprintf(stderr, "[net] hosting, up to %d, %s, %s\n", maxp, inet ? "internet" : "same network", spass[0] ? "password" : "open"); }
}
static void ips(char *o, uint32_t ip, int port) { sprintf(o, "%u.%u.%u.%u:%d", ip >> 24, ip >> 16 & 255, ip >> 8 & 255, ip & 255, port); }
static void p_lobby(R5900 *c, uint32_t hit, int up, int dn) {
    CnHero h[4]; int n, my, mode, err, started, seen, rdy, all = 1; char nm[CN_NAME], t[40]; uint32_t pip; int pport; CnChat q;
    np_lock(); mode = np->mode; err = np->err; n = np->n; my = np->my; started = np->started; memcpy(h, np->roster, sizeof h); memcpy(nm, np->sname, sizeof nm); pip = np->pubip; pport = np->pubport; seen = np->mok && np->now - np->mok < 40000; rdy = np->hero.ready; if (mode == CN_JOINED) h[0].ping = np->c[0].ping;
    while (cn_heard(np, &q)) note(q.from, q.text);
    np_unlock();
    if (mode == CN_IDLE) { say(why[err > 0 && err < 10 ? err : 7], ""); leader = U_BROWSE; ui = U_TOLD; return; }
    if (started) { go(c); return; }
    int host = mode == CN_HOST; if (cur >= n) cur = n - 1; if (up && cur) cur--; if (dn && cur < n - 1) cur++;
    for (int i = 1; i < n; i++) all &= h[i].ready;
    panel(c, 50, 36, 540, 350); text(c, 320, 52, YEL, 1, "%s", nm); text(c, 80, 78, GRY, 0, "Player"); text(c, 230, 78, GRY, 0, "Class"); text(c, 345, 78, GRY, 0, "Level"); text(c, 410, 78, GRY, 0, "Ping");
    for (int i = 0; i < 4; i++) { int y = 98 + 22 * i; if (i >= n) { text(c, 80, y, GRY, 0, "%s", i < (host ? maxp : 0) ? "open" : ""); continue; }
        uint32_t k = host && i == cur && i ? YEL : WHT; text(c, 80, y, k, 0, "%s", h[i].name[0] ? h[i].name : "..."); text(c, 230, y, k, 0, "%s", race[h[i].cls / 2 % 5]); text(c, 345, y, k, 0, "%d", h[i].level);
        if (host ? i : i == 0) bars(c, 410, y, h[i].ping); else if (!host && i != my && h[i].ping) bars(c, 410, y, h[i].ping + (h[0].ping > 0 ? h[0].ping : 0));
        int sp = voice_heard[i] && np_ms() - voice_heard[i] < 400; if (i == my) sp = voice_sending; if (sp) text(c, 60, y, GRN, 0, "*");
        text(c, 490, y, i == 0 || h[i].ready ? GRN : RED, 0, "%s", i == 0 ? "Host" : h[i].ready ? "Ready" : "Waiting"); }
    if (host) {
        ips(t, np_ip, np_port); text(c, 80, 194, WHT, 0, "Same network:"); text(c, 230, 194, YEL, 0, "%s", t);
        if (inet) { uint32_t a = np_up > 0 && np_upip ? np_upip : pip; int p = np_up > 0 ? np_upport : pport; if (a) ips(t, a, p); text(c, 80, 212, WHT, 0, "Internet:"); text(c, 230, 212, YEL, 0, "%s", a ? t : "looking...");
            text(c, 80, 230, GRY, 0, "%s", np_up > 0 ? "Open: friends can join with this address." : np_up == 0 ? "Asking your router to let players in..." : seen ? "Friends join through the session list." : "Your router lets nobody in: needs a list server.");
            if (np_set.server[0]) text(c, 80, 246, seen ? GRN : RED, 0, "%s", seen ? "On the internet session list." : np_srv < 0 ? "The list server was not found." : "Waiting for the list server..."); } }
    for (int i = 0; i < logn; i++) { int f = log_[i].from & 127; if (log_[i].from & 128) text(c, 100, 268 + 18 * i, f == my ? GRY : WHT, 0, "%s", log_[i].t); else text(c, 80, 268 + 18 * i, f == my ? GRY : WHT, 0, "%s: %s", f < n ? h[f].name : "?", log_[i].t); }
    if (confirm) { panel(c, 170, 170, 300, 90); text(c, 320, 195, YEL, 1, "%s", host ? "Close the session?" : "Leave the session?"); text(c, 320, 222, WHT, 1, "~ Yes    { No"); if (hit & 0x40) { leave(c); confirm = 0; } if (hit & 0x20) confirm = 0; return; }
    if (host) foot(c, n < 2 ? "Waiting for players...    } Write    { Close" : !all ? "Waiting until everybody is ready    | Send Away    } Write    { Close" : "~ Start Game    | Send Away    } Write    { Close"); else foot(c, rdy ? "~ Not Ready    } Write    { Leave" : "~ Ready    } Write    { Leave");
    if (hit & 0x20) confirm = 1;
    if (hit & 0x80) ask(K_CHAT, "Message", "", CN_TEXT, 0);
    if (hit & 0x10 && host && cur > 0) { np_lock(); cn_kick(np, cur); np_unlock(); }
    if (hit & 0x40) { np_lock(); if (host) cn_start(np); else me_ready(!rdy); np_unlock(); }
}
static int by_ping(const void *a, const void *b) { const CnSess *x = a, *y = b; int p = x->have ? x->ping : 9999, q = y->have ? y->ping : 9999; return p != q ? p - q : memcmp(x->i.sid, y->i.sid, 16); }
static void p_browse(R5900 *c, uint32_t hit, int up, int dn) {
    static CnSess s[32]; static unsigned at; int n = 0, seen; np_lock(); if (np->mode != CN_IDLE) cn_leave(np); cn_browse(np, 1); for (int i = 0; i < 32; i++) if (np->s[i].used && np->s[i].have) s[n++] = np->s[i]; int more = 0; for (int i = 0; i < 32; i++) more += np->s[i].used && !np->s[i].have; seen = np->mok && np->now - np->mok < 15000; np_unlock();
    qsort(s, n, sizeof s[0], by_ping); at++; cur = 0; for (int i = 0; i < n; i++) if (!memcmp(s[i].i.sid, pick, 16)) cur = i;
    if (up && cur) cur--;
    if (dn && cur < n - 1) cur++;
    if (n) memcpy(pick, s[cur].i.sid, 16);
    panel(c, 30, 40, 580, 340); text(c, 320, 56, YEL, 1, "Online Sessions"); text(c, 52, 82, GRY, 0, "Session"); text(c, 240, 82, GRY, 0, "Difficulty"); text(c, 342, 82, GRY, 0, "Level"); text(c, 400, 82, GRY, 0, "Players"); text(c, 510, 82, GRY, 0, "Ping");
    int top = cur > 9 ? cur - 9 : 0;
    for (int i = top; i < n && i < top + 10; i++) { int y = 104 + 23 * (i - top); CnInfo *q = &s[i].i; uint32_t k = i == cur ? YEL : q->players >= q->max ? GRY : WHT; if (i == cur) boxz(c, 44, y - 2, 552, 20, 0x50406048u, 5);
        text(c, 52, y, k, 0, "%s", q->name[0] ? q->name : "(no name)"); text(c, 240, y, k, 0, "%s", dif[q->diff & 3]); text(c, 350, y, abs(q->level - hlev) > 8 ? RED : k, 0, "%d", q->level); text(c, 412, y, k, 0, "%d / %d", q->players, q->max); if (q->locked) locks(c, 480, y); bars(c, 510, y, s[i].ping); }
    if (!n) { text(c, 320, 180, WHT, 1, "%s", at < 180 ? "Looking for sessions..." : more ? "Trying to reach the sessions of the list..." : "No sessions found."); text(c, 320, 204, GRY, 1, "Everybody on the same network is found by itself."); }
    text(c, 320, 346, np_set.server[0] && !seen ? RED : GRY, 1, "%s", !np_set.server[0] ? "Same network only: no internet list is set up." : seen ? "Same network and internet." : np_srv < 0 ? "The internet list server was not found." : "The internet list server does not answer yet.");
    foot(c, n ? "~ Join    | Join by Address    { Back" : "| Join by Address    { Back");
    if (confirm) { panel(c, 150, 170, 340, 90); text(c, 320, 195, YEL, 1, "Go back? This hero is lost if not saved."); text(c, 320, 222, WHT, 1, "~ Yes    { No"); if (hit & 0x40) { leave(c); confirm = 0; } if (hit & 0x20) confirm = 0; return; }
    if (hit & 0x20) { confirm = 1; return; }
    if (hit & 0x10) { ask(K_ADDR, "Address of the host, like 203.0.113.7:36100", "", 21, 0); return; }
    if (hit & 0x40 && n) { CnSess *q = &s[cur]; jaddr = q->a; jsid = 1; jrelay = q->a.via; snprintf(jname, sizeof jname, "%s", q->i.name);
        if (q->i.players >= q->i.max) { say(why[CN_EFULL], ""); ui = U_TOLD; leader = U_BROWSE; }
        else if (q->i.locked) ask(K_JPASS, "Password", "", 32, 0);
        else { np_lock(); cn_join(np, &jaddr, pick, ""); me_ready(0); np_unlock(); ui = U_JOINING; } }
}
static void p_joining(R5900 *c, uint32_t hit) {
    int m, e; np_lock(); m = np->mode; e = np->err; np_unlock(); panel(c, 150, 160, 340, 110); text(c, 320, 190, YEL, 1, "Joining %s...", jname); text(c, 320, 222, WHT, 1, "{ Cancel");
    if (m == CN_JOINED) { ui = U_LOBBY; logn = 0; cur = 0; voice_run(1); fprintf(stderr, "[net] joined%s, frame %llu\n", jrelay ? " through the list server" : "", hw_frames); }
    else if (m == CN_IDLE) { fprintf(stderr, "[net] not joined: %d\n", e); say(why[e > 0 && e < 10 ? e : 1], ""); ui = U_TOLD; leader = U_BROWSE; }
    else if (hit & 0x20) { np_lock(); cn_leave(np); np_unlock(); ui = U_BROWSE; }
}
int hle_runFrontEnd(R5900 *c) {
    int st = (int)ee_rd32(c, GP(-11856)); static int was = -1; if (st != was) fprintf(stderr, "[net] start menu state %d, frame %llu\n", st, hw_frames); was = st;
    if (!ui) {
        if (game && st <= 2) { game = 0; np_close(); }          /* the game is over, or never began */
        if (st != 11 && st != 17) return 0;
        uint32_t rdy = ee_rd32(c, GP(-3836)); if (!rdy || !ee_rd8(c, rdy)) return 0;
        hero_in(c); int e = np_open(); cur = 0; confirm = 0; kb = K_NONE; memset(pick, 0, 16); leader = U_OFF;
        if (e) { say(e == 1 ? "This " THIS_ " is not connected to a network." : "The network could not be used.", T_WIFI); ui = U_TOLD; }
        else if (st == 17) { ui = U_SETUP; if (np_set.name[0]) snprintf(sname, sizeof sname, "%.24s", np_set.name); else snprintf(sname, sizeof sname, "%.12s's game", hname); }
        else ui = U_BROWSE; }
    uint32_t hit = 0, rep = 0; for (int i = 0; i < 4; i++) { hit |= ee_rd32(c, 0x34beb8u + 88 * i + 12); rep |= ee_rd32(c, 0x34beb8u + 88 * i + 16); }
    if (ime_on || kb) { hit = rep = 0; keyboard(c); } else if (ui == U_LOBBY && touch_mid()) ask(K_CHAT, "Message", "", CN_TEXT, 0);
    int up = !!(rep & 0x101000), dn = !!(rep & 0x204000), sd = rep & 0x408000 ? -1 : rep & 0x802000 ? 1 : 0; if (confirm) up = dn = 0;
    if (up | dn | sd || hit & 0x70) click(c);
    int host = st == 17;
    switch (ui) {
    case U_SETUP: if (confirm) { p_setup(c, 0, 0, 0, 0); panel(c, 150, 170, 340, 90); text(c, 320, 195, YEL, 1, "Go back? A new hero is lost."); text(c, 320, 222, WHT, 1, "~ Yes    { No"); if (hit & 0x40) { confirm = 0; leave(c); } else if (hit & 0x20) confirm = 0; }
        else if (hit & 0x20) confirm = 1; else p_setup(c, hit, up, dn, sd);
        break;
    case U_LOBBY: p_lobby(c, hit, up, dn); break;
    case U_BROWSE: p_browse(c, hit, up, dn); break;
    case U_JOINING: p_joining(c, hit); break;
    case U_TOLD: panel(c, 100, 150, 440, 130); text(c, 320, 180, YEL, 1, "%s", told[0]); text(c, 320, 204, WHT, 1, "%s", told[1]); text(c, 320, 240, WHT, 1, "~ OK");
        if (hit & 0x60) { if (leader == U_OFF) leave(c); else { ui = host ? U_SETUP : U_BROWSE; cur = 0; voice_run(0); } } break;
    }
#ifndef __vita__
    typing(c);
#endif
    return 1;
}
/* ---- while playing: a tap on the top middle of the screen opens the keyboard, a finger held there talks. Typed lines go the game's own way (textSend; they
   show where the PS2 game showed them); the line being typed is at 0x8d88b8: length with the cursor, the cursor's place, the player, the text */
#ifdef __vita__
#include <psp2/touch.h>
static int touch_mid(void) {                                  /* 1: a tap just ended; voice_key while held */
    static int id = -1; static unsigned t0; SceTouchData t; memset(&t, 0, sizeof t); if (sceTouchPeek(SCE_TOUCH_PORT_FRONT, &t, 1) < 1) return 0;
    for (unsigned i = 0; i < t.reportNum && i < 8; i++) {
        if (id >= 0 && t.report[i].id == id) { if (np_ms() - t0 >= 300) voice_key = 1; return 0; }
        if (id < 0 && t.report[i].x > 640 && t.report[i].x < 1280 && t.report[i].y < 300) { id = t.report[i].id; t0 = np_ms(); return 0; } }
    int tap = id >= 0 && !voice_key && np_ms() - t0 < 300; id = -1; voice_key = 0; return tap;
}
#else
static int touch_mid(void) { voice_key = pc_held(A_TALK); return pc_tap(A_WRITE); }
#endif
static void chat_send(R5900 *c, const char *s) {
    uint32_t b = 0x8d88b8; int n = (int)strlen(s); if (n > 110) n = 110;
    if (n < 1 || ee_rd32(c, GP(-3140))) return;               /* the last line is still on its way */
    for (int i = 0; i < n; i++) { char ch = s[i]; ee_wr8(c, b + 3 + i, ch < 32 || ch >= '{' ? '?' : ch); }
    ee_wr8(c, b + 3 + n, 32); ee_wr8(c, b + 4 + n, 0); ee_wr8(c, b, n + 1); ee_wr8(c, b + 1, n); in(c); f_002caab8(c); back(c); fprintf(stderr, "[net] said %d letters\n", n);
}
static unsigned long long since;
int hle_textDraw(R5900 *c) {                                  /* textMessageDraw, once a picture of a network game */
    if (!game) return 0;
    ee_wr32(c, GP(-5140), 1);                                 /* "there is a keyboard" */
    if (!since) since = hw_frames;
    if (hw_frames - since < 900) text(c, 320, 60, WHT, 1, "%s", np_set.voice == V_HOLD ? T_PLAY1 : T_PLAY2);
    CnHero h[4]; np_lock(); memcpy(h, np->roster, sizeof h); np_unlock();
#ifndef __vita__
    typing(c);
#endif
    int y = 80; if (voice_sending) { text(c, 320, y, GRN, 1, "You are talking"); y += 16; }
    for (int i = 0; i < nplay; i++) if (i != me && voice_heard[i] && np_ms() - voice_heard[i] < 400) { text(c, 320, y, GRN, 1, "%s is talking", h[i].name); y += 16; }
    if (alone && alone < 360) { alone++; text(c, 320, 100, YEL, 1, "%s", lost ? lost : why[np->err > 0 && np->err < 10 ? np->err : 7]); }
    return 0;
}
/* somebody is gone: the host has the game take that player out (netKickPlayer, what "kick player" in the pause menu does: every console at the same step).
   Without the host nobody can pass packets on: the game goes on alone (netDisconnect) */
static void gone(R5900 *c) {
    /* the consoles wait for each other for ever once they do not agree any more (somebody's changed game, or a fault of ours): give up instead */
    static int step; static unsigned t0; int s = (int)ee_rd32(c, GP(-16812)); if (s != step || !t0) { step = s; t0 = np_ms() | 1; }
    if (!alone && (int)(np_ms() - t0) > (st_diff ? 10000 : 90000)) { fprintf(stderr, "[net] stuck at step %d, out of step %u: giving up, frame %llu\n", s, st_diff, hw_frames); lost = "The consoles no longer agree. You go on alone."; t0 = 0; np_lock(); cn_leave(np); np_unlock(); }
    /* sent away by the host (gp-16824): the original froze for ten seconds, then went to the title and lost everything since the last save */
    if (me && !alone && ee_rd8(c, GP(-16824))) { fprintf(stderr, "[net] sent away by the host, frame %llu\n", hw_frames); lost = "The host sent you away. You go on alone."; np_lock(); cn_leave(np); np_unlock(); }
    /* alone: the others' heroes fall, as that of a player who leaves does; else save points wait for them and they take their share of the experience */
    if (alone && alone < 360) for (int i = 0; i < nplay; i++) { uint32_t q = 0x410000 - 31232 + 23984 * i, o = i == me ? 0 : ee_rd32(c, q + 21872);
        if (o && ee_u2f(ee_rd32(c, q + 172)) > 0) { ee_wr32(c, o + 12, ee_rd32(c, o + 12) & ~0x600000u); ee_wr32(c, o + 192, 0x49742400u); } }
    int on[CN_MAXP], h; np_lock(); h = np->mode; for (int i = 1; i < CN_MAXP; i++) on[i] = np->c[i - 1].on; np_unlock();
    if (me == 0 && h == CN_HOST) { for (int i = 1; i < nplay; i++) if (!on[i] && !out_[i]) { out_[i] = 1; fprintf(stderr, "[net] player %d is gone, frame %llu\n", i, hw_frames); in(c); c->r[4] = i; f_0012a190(c); back(c); } }
    else if (h == CN_IDLE && !alone) { alone = 1; fprintf(stderr, "[net] the session is gone, frame %llu\n", hw_frames); in(c); f_001351c0(c); back(c); }
}
/* ---- once a frame of the running game */
void hle_netFrame(R5900 *c) {
    if (!game) { since = 0; return; }
    static int lv = -1; if (lv < 0) lv = getenv("CON_NETLEAVE") ? atoi(getenv("CON_NETLEAVE")) : 0; if (lv > 0 && !--lv) { np_lock(); cn_leave(np); np_unlock(); }      /* tests: leaves after n frames */
    static int kk = -1; if (kk < 0) kk = getenv("CON_NETKICK") ? atoi(getenv("CON_NETKICK")) : 0; if (kk > 0 && !--kk) { np_lock(); cn_kick(np, 2); np_unlock(); }
    static const char *wp; static int wk, wn; if (!wk) { wk = 1; wp = getenv("CON_NETWARP"); }      /* tests: "<frame> <level> ...": the host takes everybody to these levels */
    if (wp && me == 0) { int at, k; char l[32]; wn++; if (sscanf(wp, "%d %31s%n", &at, l, &k) == 2) { if (wn >= at) { wp += k; in(c); wr_s(c, TX, l); c->r[4] = TX; f_001c75b0(c); back(c); fprintf(stderr, "[test] everybody to %s, frame %llu\n", l, hw_frames); } } else wp = 0; }
    gone(c);
    static unsigned n; static int tst = -1; if (tst < 0) tst = getenv("CON_NETSAY") ? atoi(getenv("CON_NETSAY")) : 0;      /* tests: writes every n frames */
    int tap = touch_mid(); if (getenv("CON_VOICETEST")) voice_key = (n / 150) & 1;
    if (kb == K_CHAT) { char t[CN_TEXT + 1]; int r = ime_poll(t, sizeof t); if (r) kb = K_NONE; if (r > 0) chat_send(c, t); }
    else if (tap || (tst && n % tst == tst - 1)) ask(K_CHAT, "Message", "", 110, 0);
    if (++n % 300) return;
    if (getenv("CON_NETSTAT")) for (int i = 0; i < nplay; i++) { uint32_t q = 0x410000 - 31232 + 23984 * i, o = ee_rd32(c, q + 21872);
        fprintf(stderr, "[stat] player %d: life %.0f, level %d, exp %d, gold %d, busy %x\n", i, ee_u2f(ee_rd32(c, q + 172)), ee_rd8(c, q + 89), (int)ee_rd32(c, q + 92), (int)ee_rd32(c, q + 232), o ? ee_rd32(c, o + 12) >> 20 & 15 : 0); }
    np_lock(); int p = np->c[0].ping, g = np->st_gdrop, b = np->st_bad; np_unlock();
    if (getenv("CON_NETSTAT")) { fprintf(stderr, "[live] %d:", (int)ee_rd32(c, GP(-10924))); for (int i = 0; i < 4; i++) fprintf(stderr, " %d(%x)", (int)ee_rd32(c, 0x42a3e8 + 4 * i), ee_rd32(c, 0x408600 + 23984 * i + 21872)); fprintf(stderr, "\n"); }
    fprintf(stderr, "[net] frame %llu: %u out %u in, machines %d, step %d, players %d, in step %u, out %u; ping %d, packets dropped %d, forged %d, malformed %u; text %d, difficulty %d\n", hw_frames, nt_tx, nt_rx, (int)ee_rd32(c, GP(-16788)), (int)ee_rd32(c, GP(-16812)), (int)ee_rd32(c, GP(-13496)), st_same, st_diff, p, g, b, nt_bad, (int)ee_rd32(c, GP(-15040)), (int)ee_rd32(c, GP(-11544)));
}
#else
#define N(x) int x(R5900 *c) { (void)c; return 0; }
N(hle_netInitLib) N(hle_netModule) N(hle_netIfList) N(hle_netIfCtl) N(hle_netCreate) N(hle_netSendTo) N(hle_netRecvFrom) N(hle_runFrontEnd) N(hle_commProcess) N(hle_cmpState) N(hle_textDraw)
void hle_netFrame(R5900 *c) { (void)c; }
int hle_netLive(void) { return 0; }
#endif

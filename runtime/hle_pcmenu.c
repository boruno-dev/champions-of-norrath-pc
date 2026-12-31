/* The PC version's pages in Options (start menu and pause menu): the entry "Vibration" is "PC Settings..." there; vibration itself is a line of that page.
   The page takes the place of the menu while it is open; drawn with the game's own fonts and frames (hle_net.c ui_*). Settings: win_input.c, settings.txt */
#ifndef __vita__
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ee.h"
#include "pc.h"
void ui_text(R5900 *c, int x, int y, uint32_t col, int mid, const char *t); void ui_box(R5900 *c, int x, int y, int w, int h, uint32_t col); void ui_panel(R5900 *c, int x, int y, int w, int h); void ui_click(R5900 *c);
void f_00192f38_gen(R5900 *c); void f_001934a8_gen(R5900 *c); extern unsigned long long hw_frames;
#define YEL 0x8040c8e0u
#define GRY 0x80606060u
#define WHT 0x80a0a0a0u
#define LABEL 0xa0f00u
#define VAL 0xa0fc0u
static const struct { const char *n; short r[7][2]; } shape[] = {
    {"4:3", {{800, 600}, {1024, 768}, {1280, 960}, {1600, 1200}, {1920, 1440}}}, {"16:10", {{1280, 800}, {1440, 900}, {1680, 1050}, {1920, 1200}, {2560, 1600}}},
    {"16:9", {{1280, 720}, {1366, 768}, {1600, 900}, {1920, 1080}, {2560, 1440}, {3200, 1800}, {3840, 2160}}}, {"21:9", {{1720, 720}, {2560, 1080}, {3440, 1440}, {3840, 1600}, {5120, 2160}}},
    {"32:9", {{2560, 720}, {3840, 1080}, {5120, 1440}, {7680, 2160}}}, {"48:9 (three screens)", {{3840, 720}, {5760, 1080}, {7680, 1440}, {11520, 2160}}}};
#define NS ((int)(sizeof shape / sizeof *shape))
static int page, cur, kcur, was_bind; static unsigned long long seen; static uint32_t vib;
static int s_of(void) { float a = (float)pc_cfg.w / pc_cfg.h, d = 99; int b = 0; for (int i = 0; i < NS; i++) { float e = fabsf(a - (float)shape[i].r[1][0] / shape[i].r[1][1]); if (e < d) d = e, b = i; } return b; }
static int nr(int s) { int n = 0; while (n < 7 && shape[s].r[n][0]) n++; return n; }
static void res(int s, int d) {                                 /* d: the next (or, in another shape, 0: the one as high as now) */
    int n = nr(s), b = 0, e = 1 << 30; for (int i = 0; i < n; i++) { int q = abs(shape[s].r[i][1] - pc_cfg.h) * 64 + abs(shape[s].r[i][0] - pc_cfg.w) / 64; if (q < e) e = q, b = i; }
    b = (b + d + n) % n; pc_cfg.w = shape[s].r[b][0]; pc_cfg.h = shape[s].r[b][1]; pc_apply = 1; pc_save();
}
static uint32_t entry(R5900 *c, uint32_t menu) {                /* the menu's entry that opens the page, 0: another menu */
    for (int i = 0; i < 16; i++) {
        uint32_t e = menu + 16 * i, s = ee_rd32(c, e); if (!s) return 0;
        if (s == LABEL) return e;
        const char *k = "menu_vibration"; int j = 0; while (k[j] && ee_rd8(c, s + j) == (uint8_t)k[j]) j++;
        if (k[j] || ee_rd8(c, s + j)) continue;
        vib = ee_rd32(c, e + 8); const char *l = "PC Settings..."; for (j = 0; j < 15; j++) ee_wr8(c, LABEL + j, (uint8_t)l[j]);
        ee_wr32(c, e, LABEL); ee_wr32(c, e + 4, 3); ee_wr32(c, e + 8, VAL); ee_wr32(c, VAL, 0); return e;
    }
    return 0;
}
enum { R_SHAPE, R_RES, R_SCALE, R_HD, R_FULL, R_FPS, R_SYNC, R_OVERLAY, R_MOUSE, R_VIB, R_KEYS, R_BACK, R_N };
static void draw_settings(R5900 *c) {
    static const char *const l[R_N] = {"Screen Shape", "Resolution", "Internal Resolution", "HD Sprites", "Display", "Frame Rate Limit", "V-Sync", "Performance Overlay", "Mouse Speed", "Vibration", "Keyboard and Mouse...", "Back"}; char t[64];
    ui_panel(c, 70, 50, 500, 340); ui_text(c, 320, 70, YEL, 1, "PC Settings");
    for (int i = 0; i < R_N; i++) { int y = 98 + 250 * i / (R_N - 1); uint32_t k = i == cur ? YEL : WHT; if (i >= R_KEYS) { ui_text(c, 320, y, k, 1, l[i]); continue; }
        if (i == R_SHAPE) snprintf(t, 64, "%s", shape[s_of()].n); else if (i == R_RES) snprintf(t, 64, "%d x %d", pc_cfg.w, pc_cfg.h); else if (i == R_FULL) snprintf(t, 64, "%s", pc_mode[pc_cfg.full]);
        else if (i == R_SCALE) { if (pc_cfg.scale == 1) snprintf(t, 64, "1x"); else snprintf(t, 64, "%dx (%d x %d)", pc_cfg.scale, pc_cfg.w * pc_cfg.scale, pc_cfg.h * pc_cfg.scale); } else if (i == R_FPS) { if (pc_cfg.fps) snprintf(t, 64, "%d", pc_cfg.fps); else snprintf(t, 64, "Unlimited"); } else if (i == R_SYNC) snprintf(t, 64, "%s", pc_cfg.vsync ? "On" : "Off");
        else if (i == R_OVERLAY) snprintf(t, 64, "%s", pc_overlay() == PERF_DETAILED ? "Detailed" : pc_overlay() ? "FPS" : "Off");
        else if (i == R_HD) snprintf(t, 64, "%s", pc_hd_override ? "Off (override)" : pc_hd_sprites() ? "On" : "Off");
        else if (i == R_MOUSE) { if (pc_cfg.mouse) snprintf(t, 64, "%d", pc_cfg.mouse); else snprintf(t, 64, "off"); } else snprintf(t, 64, "%s", vib && ee_rd32(c, vib) ? "On" : "Off");
        ui_text(c, 110, y, k, 0, l[i]); ui_text(c, 316, y, k, 0, t); }
}
static void draw_keys(R5900 *c) {
    ui_panel(c, 14, 26, 612, 400); ui_text(c, 320, 42, YEL, 1, "Keyboard and Mouse");
    for (int i = 0; i < A_N; i++) { int x = i < 13 ? 36 : 340, y = 68 + 22 * (i % 13), w = pc_bind == i + 1; uint32_t k = i == kcur ? YEL : WHT;
        if (i == kcur) ui_box(c, x - 6, y - 2, 280, 20, 0x50406048u);
        ui_text(c, x, y, k, 0, pc_act[i]); ui_text(c, x + 178, y, w ? 0x8040c040u : pc_cfg.key[i] ? k : 0x804040c0u, 0, w ? "press a key" : pc_keyname(pc_cfg.key[i])); }
    ui_text(c, 180, 364, kcur == A_N ? YEL : WHT, 1, "Default Keys"); ui_text(c, 460, 364, kcur == A_N + 1 ? YEL : WHT, 1, "Back");
    ui_text(c, 320, 392, GRY, 1, "In menus: Mouse Buttons, Wheel, WASD, Enter, Esc, Q, E, F, R");
}
int hle_menuDraw(R5900 *c) {
    uint32_t e = entry(c, (uint32_t)c->r[6]); if (!e) return 0;
    if (page && hw_frames - seen > 20) page = 0;                /* the menu was closed meanwhile */
    if (page) { if (page == 1) draw_settings(c); else draw_keys(c); return 1; }
    ee_wr32(c, e + 4, 0); f_001934a8_gen(c); ee_wr32(c, e + 4, 3); return 1;
}
int hle_menuRun(R5900 *c) {
    uint32_t menu = (uint32_t)c->r[4], pad = (uint32_t)c->r[5], e = entry(c, menu); if (!e) return 0;
    if (page && hw_frames - seen > 20) page = 0;
    seen = hw_frames;
    if (!page) {
        pc_bind = 0; f_00192f38_gen(c);
        if (ee_rd32(c, VAL)) { ee_wr32(c, VAL, 0); page = 1; cur = 0; }
        return 1;
    }
    uint32_t hit = 0, rep = 0; for (int i = 0; i < (pad ? 1 : 4); i++) { uint32_t p = (pad ? pad : 0x34beb8u) + 88 * i; hit |= ee_rd32(c, p + 12); rep |= ee_rd32(c, p + 16); }
    int up = !!(rep & 0x101000), dn = !!(rep & 0x204000), sd = rep & 0x408000 ? -1 : rep & 0x802000 ? 1 : 0, ok = !!(hit & 0x40), back = !!(hit & 0x20);
    if (was_bind && !pc_bind) { pc_save(); ui_click(c); } was_bind = pc_bind;
    if (!pc_bind) {
        if (up | dn | sd | ok | back) ui_click(c);
        if (page == 1) {
            if (up) cur = (cur + R_N - 1) % R_N; if (dn) cur = (cur + 1) % R_N;
            int d = sd ? sd : ok; if (d) switch (cur) {
            case R_SHAPE: res((s_of() + d + NS) % NS, 0); break;
            case R_RES: res(s_of(), d); break;
            case R_SCALE: pc_cfg.scale = (pc_cfg.scale - 1 + d + 4) % 4 + 1; pc_save(); break;
            case R_HD:
                if (!pc_hd_override) { pc_set_hd_sprites(!pc_hd_sprites()); pc_save(); }
                break;
            case R_FULL: pc_cfg.full = (pc_cfg.full + d + PM_N) % PM_N; pc_apply = 1; pc_save(); break;
            case R_FPS: { static const short f[] = {30, 60, 75, 90, 120, 144, 165, 180, 240, 360, 0}; int b = 1; for (int i = 0; i < 11; i++) if (f[i] == pc_cfg.fps) b = i; pc_cfg.fps = f[(b + d + 11) % 11]; pc_save(); break; }
            case R_SYNC: pc_cfg.vsync ^= 1; pc_save(); break;
            case R_OVERLAY: pc_set_overlay((pc_overlay() + d + PERF_MODES) % PERF_MODES); pc_save(); break;
            case R_MOUSE: pc_cfg.mouse = (pc_cfg.mouse + d + 11) % 11; pc_save(); break;
            case R_VIB: if (vib) ee_wr32(c, vib, !ee_rd32(c, vib)); break;
            case R_KEYS: if (ok) page = 2, kcur = 0; break;
            case R_BACK: if (ok) page = 0; break; }
            if (back) page = 0;
        } else {
            int n = A_N; if (kcur >= n) { if (up) kcur = kcur == n ? 12 : n - 1; if (dn) kcur = kcur == n ? 0 : 13; if (sd) kcur ^= n ^ (n + 1); }
            else { if (up) kcur = kcur % 13 ? kcur - 1 : n + kcur / 13; if (dn) kcur = kcur % 13 < 12 ? kcur + 1 : n + kcur / 13; if (sd) kcur = (kcur + 13) % n; }
            if (ok) { if (kcur < n) { was_bind = pc_bind = kcur + 1; } else if (kcur == n) { int m = pc_cfg.mouse; pc_defaults(); pc_cfg.mouse = m; pc_save(); } else page = 1; }
            if (hit & 0x10 && kcur < n) { pc_cfg.key[kcur] = 0; pc_save(); }
            if (back) page = 1;
        }
    }
    for (int i = 0; i < 4; i++) for (int k = 12; k <= 16; k += 4) { ee_wr32(c, 0x34beb8u + 88 * i + k, 0); ee_wr32(c, 0x332fd0u + 88 * i + k, 0); }   /* the menu behind the page sees no button */
    while (ee_rd32(c, menu)) menu += 16;
    c->r[2] = ee_rd32(c, menu + 4) & 0x7f; return 1;            /* its cursor stays where it is */
}
#endif

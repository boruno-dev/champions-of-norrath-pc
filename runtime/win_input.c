/* The PC version's settings file, keyboard, mouse and controller (Linux and macOS: the system's side of them is in sdl_main.c).
 * In play every action has its own key (Options -> PC Settings... -> Keyboard and Mouse); in menus the keys are fixed: WASD / arrows / wheel move, left
 * button / Enter / Space accept, right button / Esc / Backspace go back, Q and E the tabs, F and R the two other buttons, 1 and 3 L2 / R2.
 * A controller (XInput or DualShock 4 on Windows) works beside them all the time; what its buttons do is changed on the game's own Controls page.
 * CON_KEYTEST=<file>: tests: lines "<vblank> + <key>", "- <key>", "m <dx> <dy>" (a key: a name as in settings.txt) */
#ifdef _WIN32
#include <windows.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "gs.h"
#include "pc.h"
#ifndef _WIN32
#include <pthread.h>
#include "sdl_keys.h"
#endif
#include <math.h>

#ifndef __vita__
int pc_hd_override;
#endif
PcCfg pc_cfg; volatile int pc_bind, pc_apply, pc_play, pc_focused; int pc_desk_w = 1280, pc_desk_h = 720;
const char *const pc_mode[PM_N] = {"Window", "Borderless Window", "Borderless Full Screen", "Full Screen"}; static const char *const mode_id[PM_N] = {"window", "borderless_window", "borderless_fullscreen", "fullscreen"};
extern unsigned long long hw_frames;
#define WUP 256
#define WDN 257
const char *const pc_act[A_N] = {"Move Up", "Move Down", "Move Left", "Move Right", "Camera Left", "Camera Right", "Zoom In", "Zoom Out", "Attack", "Spell 1", "Spell 2", "Use / Pick Up", "Block",
    "Change Weapon", "Health Potion", "Mana Potion", "Camera Behind", "Map", "Character", "Pause", "D-Pad Up", "D-Pad Down", "D-Pad Left", "D-Pad Right", "Online: Write", "Online: Talk"};
static const char *const act_id[A_N] = {"up", "down", "left", "right", "camera_left", "camera_right", "zoom_in", "zoom_out", "attack", "spell1", "spell2", "use", "block",
    "weapon", "health", "mana", "camera_behind", "map", "character", "pause", "dpad_up", "dpad_down", "dpad_left", "dpad_right", "write", "talk"};
static const uint16_t def[A_N] = {'W', 'S', 'A', 'D', 0, 0, WUP, WDN, VK_LBUTTON, VK_RBUTTON, VK_SPACE, 'E', VK_LSHIFT, 'Q', 'R', 'F', 'V', VK_TAB, 'C', VK_ESCAPE, VK_UP, VK_DOWN, VK_LEFT, VK_RIGHT, 'T', 'G'};
static const uint16_t bit[A_N] = {0, 0, 0, 0, 0, 0, 0, 0, 1 << 14, 1 << 13, 1 << 12, 1 << 15, 1 << 11, 1 << 10, 1 << 9, 1 << 8, 1 << 1, 1 << 2, 1 << 0, 1 << 3, 1 << 4, 1 << 6, 1 << 7, 1 << 5, 0, 0};
static const struct { uint16_t k; const char *n; } names[] = {{VK_LBUTTON, "Left Mouse"}, {VK_RBUTTON, "Right Mouse"}, {VK_MBUTTON, "Middle Mouse"}, {VK_XBUTTON1, "Mouse 4"}, {VK_XBUTTON2, "Mouse 5"}, {WUP, "Wheel Up"}, {WDN, "Wheel Down"},
    {VK_BACK, "Backspace"}, {VK_TAB, "Tab"}, {VK_RETURN, "Enter"}, {VK_ESCAPE, "Esc"}, {VK_SPACE, "Space"}, {VK_PRIOR, "Page Up"}, {VK_NEXT, "Page Down"}, {VK_END, "End"}, {VK_HOME, "Home"}, {VK_LEFT, "Left"}, {VK_UP, "Up"},
    {VK_RIGHT, "Right"}, {VK_DOWN, "Down"}, {VK_INSERT, "Insert"}, {VK_DELETE, "Delete"}, {VK_LSHIFT, "Left Shift"}, {VK_RSHIFT, "Right Shift"}, {VK_LCONTROL, "Left Ctrl"}, {VK_RCONTROL, "Right Ctrl"}, {VK_LMENU, "Left Alt"},
    {VK_RMENU, "Right Alt"}, {VK_CAPITAL, "Caps Lock"}, {VK_PAUSE, "Pause"}, {VK_MULTIPLY, "Num *"}, {VK_ADD, "Num +"}, {VK_SUBTRACT, "Num -"}, {VK_DECIMAL, "Num ."}, {VK_DIVIDE, "Num /"}};
#ifndef _WIN32
#define MAPVK_VK_TO_CHAR 2
static int MapVirtualKeyA(int k, int how) { (void)how; for (unsigned i = 0; i < sizeof vk_sign / sizeof *vk_sign; i++) if (vk_sign[i].vk == k) return vk_sign[i].ch; return 0; }
#endif
const char *pc_keyname(int k) {
    static char b[8][16]; static int n; char *o = b[n++ & 7];
    if (!k) return "none";
    for (unsigned i = 0; i < sizeof names / sizeof *names; i++) if (names[i].k == k) return names[i].n;
    if ((k >= '0' && k <= '9') || (k >= 'A' && k <= 'Z')) snprintf(o, 16, "%c", k);
    else if (k >= VK_NUMPAD0 && k <= VK_NUMPAD9) snprintf(o, 16, "Num %d", k - VK_NUMPAD0);
    else if (k >= VK_F1 && k <= VK_F24) snprintf(o, 16, "F%d", k - VK_F1 + 1);
    else { int c = MapVirtualKeyA(k, MAPVK_VK_TO_CHAR) & 0xff; if (c > 32 && c < '{') snprintf(o, 16, "%c", c); else snprintf(o, 16, "Key %d", k); }      /* the game's font: { | } ~ are its buttons */
    return o;
}
static int key_of(const char *s) {
    if (!strcasecmp(s, "none")) return 0;
    int k = 0; if (sscanf(s, "Key %d", &k) == 1 && k > 0 && k < 256) return k;
    for (k = 1; k < 258; k++) if (!strcasecmp(pc_keyname(k), s)) return k;
    return -1;
}
void pc_defaults(void) { memcpy(pc_cfg.key, def, sizeof def); pc_cfg.mouse = 5; }
#define FILE_ "settings.txt"
static void clampcfg(void) { if (pc_cfg.w < 640) pc_cfg.w = 640; if (pc_cfg.h < 360) pc_cfg.h = 360; if (pc_cfg.w > 15360) pc_cfg.w = 15360; if (pc_cfg.h > 4320) pc_cfg.h = 4320; if (pc_cfg.mouse < 0 || pc_cfg.mouse > 10) pc_cfg.mouse = 5; if (pc_cfg.scale < 1 || pc_cfg.scale > 4) pc_cfg.scale = 1; if (pc_cfg.fps < 0) pc_cfg.fps = 60; if (pc_cfg.fps > 1000) pc_cfg.fps = 1000; if (pc_cfg.fps) { if (pc_cfg.fps < 45) pc_cfg.fps = 30; else if (pc_cfg.fps < 60) pc_cfg.fps = 60; } }
void pc_load(void) {
#ifndef __vita__
    pc_hd_override = getenv("CON_NOSPRITEHD") || getenv("CON_NOSMOOTH");
    pc_set_hd_sprites(1);
#endif
    pc_defaults(); pc_cfg.full = PM_BORDERLESS; pc_cfg.fps = 60; pc_cfg.vsync = 0; pc_set_overlay(PERF_OFF); pc_cfg.scale = 1; pc_cfg.w = pc_desk_w; pc_cfg.h = pc_desk_h;
    FILE *f = fopen(FILE_, "r"); char l[128]; int isnew = !f;
    while (f && fgets(l, sizeof l, f)) {
        char *v = strchr(l, '='); if (l[0] == '#' || !v) continue;
        *v++ = 0; v[strcspn(v, "\r\n")] = 0;
        if (!strcmp(l, "resolution")) { int w, h; if (sscanf(v, "%dx%d", &w, &h) == 2) { pc_cfg.w = w; pc_cfg.h = h; } }
        else if (!strcmp(l, "performance_overlay")) { int mode = atoi(v); pc_set_overlay(mode >= PERF_OFF && mode < PERF_MODES ? mode : PERF_OFF); }
#ifndef __vita__
        else if (!strcmp(l, "hd_sprites")) pc_set_hd_sprites(strcmp(v, "0") != 0);
#endif
        else if (!strcmp(l, "display")) { for (int i = 0; i < PM_N; i++) if (!strcmp(v, mode_id[i])) pc_cfg.full = i; } else if (!strcmp(l, "internal_resolution")) pc_cfg.scale = atoi(v); else if (!strcmp(l, "fps_cap")) pc_cfg.fps = atoi(v); else if (!strcmp(l, "vsync")) pc_cfg.vsync = atoi(v) != 0; else if (!strcmp(l, "mouse_speed")) pc_cfg.mouse = atoi(v);
        else for (int i = 0; i < A_N; i++) if (!strcmp(l, act_id[i])) { int k = key_of(v); if (k >= 0) pc_cfg.key[i] = (uint16_t)k; }
    }
    if (f) fclose(f);
    clampcfg(); if (isnew && !getenv("CON_NOWINDOW")) pc_save();
    const char *e = getenv("CON_RES"); int w, h; if (e && sscanf(e, "%dx%d", &w, &h) == 2) { pc_cfg.w = w; pc_cfg.h = h; pc_cfg.full = getenv("CON_MODE") ? atoi(getenv("CON_MODE")) & 3 : 0; clampcfg(); }      /* CON_RES=3440x1440: tests */
}
void pc_save(void) {
    FILE *f = fopen(FILE_, "w"); if (!f) return;
    fprintf(f, "# Champions of Norrath, PC version. All of this can be set in the game: Options -> PC Settings...\n# resolution: any size; the picture takes its shape, from 4:3 up\nresolution=%dx%d\n# display: window, borderless_window, borderless_fullscreen, fullscreen\ndisplay=%s\n# internal_resolution: 1 to 4: the picture is drawn that many times finer than it is shown (smoother edges, more work for the graphics card)\ninternal_resolution=%d\n# fps_cap: 30, 60 or more; 0: no limit. The game itself always runs at the same speed\nfps_cap=%d\nvsync=%d\nmouse_speed=%d\n",
            pc_cfg.w, pc_cfg.h, mode_id[pc_cfg.full], pc_cfg.scale, pc_cfg.fps, pc_cfg.vsync, pc_cfg.mouse);
    fprintf(f, "performance_overlay=%d\n", pc_overlay());
#ifndef __vita__
    fprintf(f, "hd_sprites=%d\n", pc_hd_sprites());
#endif
    for (int i = 0; i < A_N; i++) fprintf(f, "%s=%s\n", act_id[i], pc_keyname(pc_cfg.key[i]));
    fclose(f);
}
float pc_aspect(void) { float a = (float)pc_cfg.w / pc_cfg.h; return a < 4.0f / 3 ? 4.0f / 3 : a; }

/* ---- what is down. The window's thread writes, the game's thread reads once a frame; a tap between two reads still counts (hit) */
static uint8_t down[258], hit[258], mute[258]; static int mdx, wheel_t[2];
#ifdef _WIN32
static CRITICAL_SECTION cs; static int cs_ok;
static void lock(void) { if (!cs_ok) { InitializeCriticalSection(&cs); cs_ok = 1; } EnterCriticalSection(&cs); }
static void unlock(void) { LeaveCriticalSection(&cs); }
#else
static pthread_mutex_t cs = PTHREAD_MUTEX_INITIALIZER;
static void lock(void) { pthread_mutex_lock(&cs); }
static void unlock(void) { pthread_mutex_unlock(&cs); }
#endif
/* text entry (sessions, chat): what the Vita's keyboard does there */
volatile int ime_on; static char ime_s[256], ime_title[64]; static int ime_max, ime_num, ime_res; static const char *ime_test;
int ime_open(const char *title, const char *text, int max, int number) {
    static int first = 1; if (first) { first = 0; ime_test = getenv("CON_IMETEST"); }
    if (ime_test && *ime_test) { ime_on = 2; return 0; }
    if (ime_on) return -1;
    lock(); snprintf(ime_title, sizeof ime_title, "%s", title); snprintf(ime_s, sizeof ime_s, "%s", text); ime_max = max > 250 ? 250 : max; ime_num = number; ime_res = 0; ime_on = 1; unlock(); return 0;
}
int ime_poll(char *o, int size) {
    if (ime_on == 2) { int i = 0; while (*ime_test && *ime_test != '|') { if (i < size - 1) o[i++] = *ime_test; ime_test++; } o[i] = 0; if (*ime_test) ime_test++; ime_on = 0; return 1; }
    if (!ime_on) return -1;
    if (!ime_res) return 0;
    lock(); int r = ime_res; if (r > 0) snprintf(o, size, "%s", ime_s); memset(ime_s, 0, sizeof ime_s); ime_on = 0; memcpy(mute, down, sizeof mute); memset(hit, 0, sizeof hit); unlock(); return r;
}
void ime_show(char *title, char *text, int n) { lock(); snprintf(title, n, "%s", ime_title); snprintf(text, n, "%s", ime_s); unlock(); }
static void ime_char(int ch) {
    size_t n = strlen(ime_s);
    if (ch == 13) ime_res = 1; else if (ch == 27) ime_res = -1; else if (ch == 8) { if (n) ime_s[n - 1] = 0; }
    else if (ch == 22) {                                      /* Ctrl+V: addresses */
#ifdef _WIN32
        if (OpenClipboard(NULL)) { HANDLE h = GetClipboardData(CF_TEXT); const char *p = h ? GlobalLock(h) : NULL; for (; p && *p && *p != '\r' && *p != '\n'; p++) if (*p >= 32 && *p < '{') ime_char(*p); if (p) GlobalUnlock(h); CloseClipboard(); }
#else
        char *c = sdl_clip(); for (const char *p = c; p && *p && *p != '\r' && *p != '\n'; p++) if (*p >= 32 && *p < '{') ime_char(*p); free(c);
#endif
    }
    else if (ch >= 32 && ch < '{' && (int)n < ime_max) { ime_s[n] = (char)ch; ime_s[n + 1] = 0; }
}
static void set(int k, int on) {
    if (k <= 0 || k > 257) return;
    if (pc_bind && on) { int a = pc_bind - 1;                /* the page waits for the action's new key; the one that had it loses it */
        if (k != VK_ESCAPE || a == A_PAUSE) { for (int i = 0; i < A_N; i++) if (pc_cfg.key[i] == k) pc_cfg.key[i] = 0; pc_cfg.key[a] = (uint16_t)k; }
        down[k] = mute[k] = k < WUP; pc_bind = 0; return; }
    if (on && !down[k] && !mute[k]) hit[k] = 1;
    down[k] = on && k < WUP; if (!on) mute[k] = 0;
}
static void wheel(int d) { int k = d > 0 ? WUP : WDN; set(k, 1); if (wheel_t[k - WUP] < 24) wheel_t[k - WUP] += 6; }
#ifdef _WIN32
#define A2 (sizeof(RAWINPUT) + 64)
void pc_msg(unsigned m, uint64_t wp, int64_t lp) {
    lock();
    switch (m) {
    case WM_KEYDOWN: case WM_KEYUP: case WM_SYSKEYDOWN: case WM_SYSKEYUP: { int k = (int)wp, on = m == WM_KEYDOWN || m == WM_SYSKEYDOWN, sc = lp >> 16 & 255, ext = lp >> 24 & 1;
        if (k == VK_SHIFT) k = MapVirtualKeyA(sc, MAPVK_VSC_TO_VK_EX); else if (k == VK_CONTROL) k = ext ? VK_RCONTROL : VK_LCONTROL; else if (k == VK_MENU) k = ext ? VK_RMENU : VK_LMENU;
        if (ime_on == 1) { if (!on) down[k & 255] = 0; break; }
        if (on && (lp >> 30 & 1)) break;                      /* repeats: the game does its own */
        set(k, on); break; }
    case WM_CHAR: if (ime_on == 1 && !ime_res) ime_char((int)wp); break;
    case WM_LBUTTONDOWN: set(VK_LBUTTON, 1); break; case WM_LBUTTONUP: set(VK_LBUTTON, 0); break;
    case WM_RBUTTONDOWN: set(VK_RBUTTON, 1); break; case WM_RBUTTONUP: set(VK_RBUTTON, 0); break;
    case WM_MBUTTONDOWN: set(VK_MBUTTON, 1); break; case WM_MBUTTONUP: set(VK_MBUTTON, 0); break;
    case WM_XBUTTONDOWN: set(HIWORD(wp) == 1 ? VK_XBUTTON1 : VK_XBUTTON2, 1); break; case WM_XBUTTONUP: set(HIWORD(wp) == 1 ? VK_XBUTTON1 : VK_XBUTTON2, 0); break;
    case WM_MOUSEWHEEL: wheel((short)HIWORD(wp)); break;
    case WM_INPUT: { static union { RAWINPUT r; uint8_t b[A2]; } u; UINT n = sizeof u; if (GetRawInputData((HRAWINPUT)lp, RID_INPUT, &u, &n, sizeof(RAWINPUTHEADER)) != (UINT)-1 && u.r.header.dwType == RIM_TYPEMOUSE && !(u.r.data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE)) mdx += u.r.data.mouse.lLastX; break; }
    }
    unlock();
}
#else
void pc_ev_key(int vk, int on, int repeat) { lock(); if (ime_on == 1) { if (!on) down[vk & 255] = 0; } else if (!on || !repeat) set(vk, on); unlock(); }
void pc_ev_char(int ch) { lock(); if (ime_on == 1 && !ime_res) ime_char(ch); unlock(); }
void pc_ev_wheel(int d) { lock(); wheel(d); unlock(); }
void pc_ev_mouse(int dx) { lock(); mdx += dx; unlock(); }
#endif
void pc_focus(int on) { lock(); pc_focused = on; memset(down, 0, sizeof down); memset(hit, 0, sizeof hit); memset(mute, 0, sizeof mute); mdx = 0; unlock(); }

/* ---- controllers */
#ifdef _WIN32
#include "ds4_usb.h"
#include "local_pad.h"
typedef struct { WORD wButtons; BYTE bLeftTrigger, bRightTrigger; SHORT sThumbLX, sThumbLY, sThumbRX, sThumbRY; } XPad;
typedef struct { DWORD dwPacketNumber; XPad Gamepad; } XState;
static DWORD (WINAPI *xget)(DWORD, XState *); static DWORD (WINAPI *xset)(DWORD, WORD *);
static uint8_t stick(SHORT v, int invert) { int s = (v >> 8) + 128; if (invert) s = 255 - s; if (s > 104 && s < 152) s = 128; return (uint8_t)s; }
static uint16_t xdecode(XState xs, uint8_t st[4]) {
    static const uint16_t x[14][2] = {{0x20, 0}, {0x40, 1}, {0x80, 2}, {0x10, 3}, {1, 4}, {8, 5}, {2, 6}, {4, 7}, {0x100, 10}, {0x200, 11}, {0x8000, 12}, {0x2000, 13}, {0x1000, 14}, {0x4000, 15}};
    uint16_t b = 0; for (int i = 0; i < 14; i++) if (xs.Gamepad.wButtons & x[i][0]) b |= 1 << x[i][1];
    if (xs.Gamepad.bLeftTrigger > 64) b |= 1 << 8;
    if (xs.Gamepad.bRightTrigger > 64) b |= 1 << 9;
    uint8_t lx = stick(xs.Gamepad.sThumbLX, 0), ly = stick(xs.Gamepad.sThumbLY, 1), rx = stick(xs.Gamepad.sThumbRX, 0), ry = stick(xs.Gamepad.sThumbRY, 1);
    if (lx != 128 || ly != 128) { st[2] = lx; st[3] = ly; }
    if (rx != 128 || ry != 128) { st[0] = rx; st[1] = ry; }
    return b;
}
LocalPad local_pad[4];

/* Once attached, keep the multitap until exit so a disconnect cannot
   change the game's port mapping while a session is in progress. */
static int multitap;
int local_coop(void) { return multitap; }

/* 0 is empty, 1..4 are XInput, 5..8 are DS4. Never shift a live player. */
static int source[4], vibration[4];

static void rumble_locked(int slot, int small, int big) {
    int id = source[slot];
    if (id > 4) motors_set(&ds4[id - 5], small, big);
    else if (id && xset && vibration[slot] != (small << 8 | big)) {
        WORD v[2] = {(WORD)(big * 257), (WORD)(small ? 0xa000 : 0)};
        if (!xset(id - 1, v)) vibration[slot] = small << 8 | big;
    }
}

void local_rumble(int slot, int small, int big) {
    AcquireSRWLockExclusive(&motor_lock);
    if (!pc_focused) small = big = 0;
    rumble_locked(slot, small, big);
    ReleaseSRWLockExclusive(&motor_lock);
}

void pc_rumble(int small, int big) {
    for (int i = 0; i < 4; ++i) local_rumble(i, small, big);
}

static void close_pads(void) {
    pc_rumble(0, 0);
    for (int i = 0; i < 4; ++i) ds4_close(&ds4[i]);
}

static int next_device(const LocalPad devices[9], const int used[9]) {
    int wireless = 0;
    for (int id = 1; id <= 8; ++id) {
        if (used[id] || !devices[id].connected) continue;
        if (id <= 4 || !ds4[id - 5].bluetooth) return id;
        if (!wireless) wireless = id;
    }
    return wireless;
}

static void assign_pads(const LocalPad devices[9]) {
    int used[9] = {0};
    AcquireSRWLockExclusive(&motor_lock);
    for (int i = 0; i < 4; ++i) {
        if (source[i] && !devices[source[i]].connected) {
            fprintf(stderr, "[pad] P%d disconnected\n", i + 1);
            source[i] = vibration[i] = 0;
        }
        used[source[i]] = 1;
    }
    for (int i = 0; i < 4; ++i) {
        if (!source[i]) {
            int id = next_device(devices, used);
            if (id) {
                const char *kind = id <= 4 ? "XInput" : ds4[id - 5].bluetooth ? "Bluetooth DS4" : "USB DS4";
                source[i] = id;
                used[id] = 1;
                fprintf(stderr, "[pad] P%d = %s %d\n", i + 1, kind, (id - 1) % 4 + 1);
            }
        }
        local_pad[i] = devices[source[i]];
        if (!pc_focused || pc_bind || ime_on == 1) {
            local_pad[i].buttons = 0;
            memset(local_pad[i].sticks, 128, 4);
        }
    }
    if (source[1]) multitap = 1;
    ReleaseSRWLockExclusive(&motor_lock);
}

static uint16_t controller(uint8_t st[4]) {
    static int init, disabled, active[4];
    static DWORD next;
    if (!init) {
        init = 1;
        disabled = getenv("CON_NOPAD") != NULL;
        if (!disabled) {
            HMODULE x = LoadLibraryA("xinput1_4.dll");
            if (!x) x = LoadLibraryA("xinput9_1_0.dll");
            if (x) {
                xget = (void *)GetProcAddress(x, "XInputGetState");
                xset = (void *)GetProcAddress(x, "XInputSetState");
            }
            atexit(close_pads);
        }
    }
    if (disabled) return 0;
    DWORD now = GetTickCount();
    int scan = !next || (LONG)(now - next) >= 0;
    if (scan) next = now + 1500;
    LocalPad devices[9] = {0};
    for (int j = 0; j <= 8; ++j) memset(devices[j].sticks, 128, 4);
    int count = 0;
    /* Avoid probing unused XInput slots while all seats are occupied. */
    int full = 1;
    for (int i = 0; i < 4; ++i) if (!source[i]) full = 0;
    for (int j = 0; xget && j < 4; ++j) {
        if (!active[j] && (!scan || full)) continue;
        XState xs;
        if ((active[j] = !xget(j, &xs))) {
            devices[j+1].connected = 1;
            devices[j+1].buttons = xdecode(xs, devices[j+1].sticks);
            ++count;
        }
    }
    if (scan && count < 4) {
        int open = 0;
        for (int i = 0; i < 4; ++i) open += ds4[i].input != NULL;
        if (open + count < 4) ds4_find();
    }
    for (int j = 0; j < 4; ++j) {
        devices[j+5].buttons = ds4_poll(&ds4[j], devices[j+5].sticks);
        devices[j+5].connected = ds4[j].input != NULL;
    }
    assign_pads(devices);
    for (int j = 0; j < 4; ++j)
        if (local_pad[0].sticks[j] != 128) st[j] = local_pad[0].sticks[j];
    return local_pad[0].buttons;
}
#else
static uint16_t controller(uint8_t st[4]) { uint16_t b = 0; return sdl_pad(&b, st) ? b : 0; }
void pc_rumble(int s, int b) { sdl_rumble(s, b); }
#endif

static void keytest(void) {
    static FILE *f; static int init; static unsigned at; static char op, arg[32]; static int have; if (!init) { init = 1; const char *e = getenv("CON_KEYTEST"); if (e) f = fopen(e, "r"); if (f) pc_focused = 1; }
    while (f) {
        if (!have) { char l[96]; if (!fgets(l, sizeof l, f)) { fclose(f); f = NULL; return; } arg[0] = 0; if (sscanf(l, "%u %c %31[^\r\n]", &at, &op, arg) < 3) continue; have = 1; }
        if (hw_frames < at) return;
        have = 0; int dx = 0, k; fprintf(stderr, "[keytest] vblank %u: %c %s\n", (unsigned)hw_frames, op, arg);
        lock(); if (op == 'm') { sscanf(arg, "%d", &dx); mdx += dx; } else if (op == 't') { for (char *p = arg; *p; p++) ime_char(*p == '$' ? 13 : *p); } else if ((k = key_of(arg)) > 0) { set(k, op == '+'); if (k >= WUP) wheel_t[k - WUP] += 6; } else fprintf(stderr, "[keytest] no such key\n"); unlock();
    }
}
static uint8_t tap[A_N], held[A_N];
int pc_tap(int a) { int r = tap[a]; tap[a] = 0; return r; }
int pc_held(int a) { return held[a]; }
static int D(int k) { return k && ((down[k] && !mute[k]) || hit[k]); }
void disp_poll_input(void) {}                                 /* read when the game asks for the pad: not a frame old */
void plat_pad_now(int playing) {
    static int was = -1; static float turn; uint16_t b = 0; uint8_t st[4] = {128, 128, 128, 128};      /* RX RY LX LY */
    keytest(); lock();
    enum { overlay_key = VK_F1 + 2 };  /* F3 on Windows and SDL */
    int toggle = pc_focused && !ime_on && !pc_bind && hit[overlay_key];
    if (toggle) {
        for (int i = 0; i < A_N; ++i) if (pc_cfg.key[i] == overlay_key) toggle = 0;
        if (toggle) pc_set_overlay((pc_overlay() + 1) % PERF_MODES);
    }
    if (playing != was) {                                     /* a key that opened a menu does nothing in it until it is pressed again; walking goes on */
        was = pc_play = playing; for (int k = 1; k < 258; k++) if (down[k]) mute[k] = !(playing && (k == pc_cfg.key[A_UP] || k == pc_cfg.key[A_DOWN] || k == pc_cfg.key[A_LEFT] || k == pc_cfg.key[A_RIGHT])); memset(hit, 0, sizeof hit); mdx = 0; turn = 0; }
    memset(held, 0, sizeof held);
    if (pc_focused && !ime_on && !pc_bind) {
        const uint16_t *K = pc_cfg.key;
        if (playing) {
            int x = D(K[A_RIGHT]) - D(K[A_LEFT]), y = D(K[A_DOWN]) - D(K[A_UP]); st[2] = 128 + (x > 0 ? 127 : 0) - (x < 0 ? 128 : 0); st[3] = 128 + (y > 0 ? 127 : 0) - (y < 0 ? 128 : 0);
            if (x && y) { st[2] = 128 + x * 90; st[3] = 128 + y * 90; }
            for (int a = A_ATTACK; a < A_N; a++) if (D(K[a])) { b |= bit[a]; held[a] = 1; }
            for (int a = A_WRITE; a <= A_TALK; a++) if (K[a] && hit[K[a]]) tap[a] = 1;
            /* the mouse turns the camera through the right stick: the farther it went since the last picture, the farther the stick; what is beyond the stick's reach is kept for the next ones */
            turn += mdx * pc_cfg.mouse * .9f; if (turn > 400) turn = 400; if (turn < -400) turn = -400;
            float t = turn > 87 ? 87 : turn < -87 ? -87 : turn; turn -= t; int rx = fabsf(t) < 1 ? 0 : (int)(t > 0 ? t + 40 : t - 40);      /* (the game ignores the first 40) */
            if (D(K[A_CAML])) rx = -127; if (D(K[A_CAMR])) rx = 127;
            int z = 0; for (int i = 0; i < 2; i++) { int k = K[A_ZIN + i], on = k >= WUP ? wheel_t[k - WUP] > 0 : D(k); if (on) z = i ? 1 : -1; }
            st[0] = (uint8_t)(128 + rx); st[1] = (uint8_t)(128 + 127 * z);
        } else {
            static const struct { uint16_t k, b; } M[] = {{'W', 1 << 4}, {VK_UP, 1 << 4}, {WUP, 1 << 4}, {'S', 1 << 6}, {VK_DOWN, 1 << 6}, {WDN, 1 << 6}, {'A', 1 << 7}, {VK_LEFT, 1 << 7}, {'D', 1 << 5}, {VK_RIGHT, 1 << 5},
                {VK_RETURN, 1 << 14}, {VK_SPACE, 1 << 14}, {VK_LBUTTON, 1 << 14}, {VK_ESCAPE, 1 << 13}, {VK_BACK, 1 << 13}, {VK_RBUTTON, 1 << 13}, {'Q', 1 << 10}, {'E', 1 << 11}, {'F', 1 << 15}, {'R', 1 << 12}, {'1', 1 << 8}, {'3', 1 << 9}, {VK_F1, 1 << 3}};
            int fixed = 0; for (unsigned i = 0; i < sizeof M / sizeof *M; i++) { if (D(M[i].k)) b |= M[i].b; if (M[i].k == K[A_CHAR]) fixed |= 1; if (M[i].k == K[A_PAUSE]) fixed |= 2; }
            if (!(fixed & 1) && D(K[A_CHAR])) b |= bit[A_CHAR]; if (!(fixed & 2) && D(K[A_PAUSE])) b |= bit[A_PAUSE];      /* the key that opened it closes it */
        }
    }
    for (int i = 0; i < 2; i++) if (wheel_t[i] > 0) wheel_t[i]--;
    mdx = 0; memset(hit, 0, sizeof hit); unlock();
    if (toggle) pc_save();
    b |= controller(st);
    static int off; if (ime_on == 1 || pc_bind) off = 1; else if (!b) off = 0; if (off) { b = 0; memset(st, 128, 4); }      /* writing, or a new key is asked for */
    extern int iop_script_on; if (iop_script_on) return;      /* CON_INPUT drives the pad */
    iop_pad_buttons = (uint16_t)~b; memcpy(iop_pad_sticks, st, 4);
}

/* Linux and macOS: the program's start, window, OpenGL context, keyboard, mouse, controller and sound through SDL 2. Windows: win_display.c, win_audio.c.
 * macOS lets only the program's first thread touch windows, so that thread does nothing else: the game runs on one of its own (con_main, ee.c), and the
 * render thread draws into the context made here.
 * CON_NOWINDOW=1: no window; CON_DUMP=N: frames/NNNNNN.bmp every N frames; F12: a picture; Alt+Enter: window / full screen */
#ifndef _WIN32
#define SDL_MAIN_HANDLED
#include <SDL.h>
#include <stdio.h>
#include <string.h>
#include <signal.h>
#include <sys/stat.h>
#include "gs.h"
#include "pc.h"
#include "sdl_keys.h"

static SDL_Window *win; static SDL_GLContext ctx; static volatile int gl_want, gl_state;      /* gl_want: 1 hidden, 2 shown; gl_state: 1 there, -1 failed */
static volatile int size_w = 640, size_h = 480, minimized; static float dpi = 1;              /* dpi: real pixels in one unit of the window system */
static int dump_every, have_video; static unsigned long long nframes;
static volatile int leaving, left; int con_exit_code; static pthread_t main_th;
extern volatile int pc_shot;

void disp_write_bmp(const char *path, const uint32_t *px, int w, int h) {
    FILE *f = fopen(path, "wb"); if (!f) return;
    int stride = (w * 3 + 3) & ~3; uint32_t size = 54 + stride * h; uint8_t hd[54] = {'B', 'M'};
    memcpy(hd + 2, &size, 4); hd[10] = 54; hd[14] = 40; memcpy(hd + 18, &w, 4); memcpy(hd + 22, &h, 4); hd[26] = 1; hd[28] = 24; fwrite(hd, 1, 54, f);
    uint8_t *row = calloc(1, stride);
    for (int y = h - 1; row && y >= 0; y--) { for (int x = 0; x < w; x++) { uint32_t c = px[y * w + x]; row[x * 3] = c & 255; row[x * 3 + 1] = c >> 8 & 255; row[x * 3 + 2] = c >> 16 & 255; } fwrite(row, 1, stride, f); }
    free(row); fclose(f);
}

/* ---- the window */
static void sizes(void) { int w = 0, h = 0; if (!win) return; SDL_GL_GetDrawableSize(win, &w, &h); if (w > 0 && h > 0) { size_w = w; size_h = h; } }
static void place(void) {                                     /* as the settings want it (win_display.c does the same) */
    SDL_SetWindowFullscreen(win, 0); int d = SDL_GetWindowDisplayIndex(win); if (d < 0) d = 0;
    if (pc_cfg.full == PM_FULL) {
        SDL_DisplayMode want = {0, (int)(pc_cfg.w / dpi + .5f), (int)(pc_cfg.h / dpi + .5f), 0, NULL}, got; SDL_DisplayMode now; if (!SDL_GetDesktopDisplayMode(d, &now)) want.refresh_rate = now.refresh_rate;
        int ok = SDL_GetClosestDisplayMode(d, &want, &got) != NULL && got.w == want.w && got.h == want.h; if (ok) SDL_SetWindowDisplayMode(win, &got);
        int r = SDL_SetWindowFullscreen(win, ok ? SDL_WINDOW_FULLSCREEN : SDL_WINDOW_FULLSCREEN_DESKTOP);
        fprintf(stderr, "[disp] full screen %d x %d: %s\n", pc_cfg.w, pc_cfg.h, r ? SDL_GetError() : ok ? "switched" : "not a resolution of this screen, shown in the screen's own"); sizes(); return; }
    if (pc_cfg.full == PM_BORDERLESS) { if (SDL_SetWindowFullscreen(win, SDL_WINDOW_FULLSCREEN_DESKTOP)) fprintf(stderr, "[disp] full screen: %s\n", SDL_GetError()); sizes(); return; }
    int frame = pc_cfg.full == PM_WINDOW; SDL_Rect a = {0, 0, 1280, 720}; if (frame) SDL_GetDisplayUsableBounds(d, &a); else SDL_GetDisplayBounds(d, &a);
    SDL_SetWindowBordered(win, frame ? SDL_TRUE : SDL_FALSE); int bar = frame ? 32 : 0, aw = a.w, ah = a.h - bar, w = (int)(pc_cfg.w / dpi + .5f), h = (int)(pc_cfg.h / dpi + .5f);
    if (w > aw) { h = h * aw / w; w = aw; } if (h > ah) { w = w * ah / h; h = ah; }
    SDL_SetWindowSize(win, w, h); SDL_SetWindowPosition(win, a.x + (a.w - w) / 2, a.y + bar + (ah - h) / 2); sizes();
}
static int make_window(int visible) {                         /* 1: it is there, and its context belongs to nobody */
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 2); SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 1); SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1); SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 24); SDL_GL_SetAttribute(SDL_GL_STENCIL_SIZE, 8);
    win = SDL_CreateWindow("Champions of Norrath", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, 960, 720, SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI | SDL_WINDOW_HIDDEN);
    if (!win || !(ctx = SDL_GL_CreateContext(win))) { fprintf(stderr, "[disp] no window with OpenGL: %s\n", SDL_GetError()); return 0; }
    SDL_GL_MakeCurrent(win, NULL);
    if (visible) { SDL_ShowWindow(win); place(); SDL_RaiseWindow(win); }
    sizes(); return 1;
}
/* the render thread's side (gl_render.c) */
int plat_gl_init(int visible) {
    if (!have_video) return 0;
    gl_want = visible ? 2 : 1; while (!gl_state) SDL_Delay(2);
    if (gl_state < 0 || SDL_GL_MakeCurrent(win, ctx)) { fprintf(stderr, "[disp] OpenGL: %s\n", SDL_GetError()); con_exit_code = 3; return 0; }
    return 1;
}
void plat_gl_swap(void) { static int v = -1; if (v != pc_cfg.vsync) SDL_GL_SetSwapInterval(v = pc_cfg.vsync); SDL_GL_SwapWindow(win); }
void plat_gl_pump(void) {}                                     /* the first thread does it */
void plat_gl_size(int *w, int *h) { *w = size_w; *h = size_h; }
void *plat_gl_proc(const char *name) { return SDL_GL_GetProcAddress(name); }

/* ---- keys: by the sign on them, as Windows does; on keyboards whose letters or digits are other signs, by their place */
static int vk_of(SDL_Keysym k) {
    static const struct { int s, v; } t[] = {{SDLK_BACKSPACE, VK_BACK}, {SDLK_TAB, VK_TAB}, {SDLK_RETURN, VK_RETURN}, {SDLK_KP_ENTER, VK_RETURN}, {SDLK_ESCAPE, VK_ESCAPE}, {SDLK_SPACE, VK_SPACE}, {SDLK_PAGEUP, VK_PRIOR},
        {SDLK_PAGEDOWN, VK_NEXT}, {SDLK_END, VK_END}, {SDLK_HOME, VK_HOME}, {SDLK_LEFT, VK_LEFT}, {SDLK_UP, VK_UP}, {SDLK_RIGHT, VK_RIGHT}, {SDLK_DOWN, VK_DOWN}, {SDLK_INSERT, VK_INSERT}, {SDLK_DELETE, VK_DELETE},
        {SDLK_LSHIFT, VK_LSHIFT}, {SDLK_RSHIFT, VK_RSHIFT}, {SDLK_LCTRL, VK_LCONTROL}, {SDLK_RCTRL, VK_RCONTROL}, {SDLK_LALT, VK_LMENU}, {SDLK_RALT, VK_RMENU}, {SDLK_CAPSLOCK, VK_CAPITAL}, {SDLK_PAUSE, VK_PAUSE},
        {SDLK_KP_MULTIPLY, VK_MULTIPLY}, {SDLK_KP_PLUS, VK_ADD}, {SDLK_KP_MINUS, VK_SUBTRACT}, {SDLK_KP_PERIOD, VK_DECIMAL}, {SDLK_KP_DIVIDE, VK_DIVIDE}, {SDLK_KP_0, VK_NUMPAD0}};
    int s = k.sym, c = k.scancode;
    for (unsigned i = 0; i < sizeof t / sizeof *t; i++) if (t[i].s == s) return t[i].v;
    if (s >= 'a' && s <= 'z') return s - 32;
    if (s >= '0' && s <= '9') return s;
    if (s >= SDLK_KP_1 && s <= SDLK_KP_9) return VK_NUMPAD0 + 1 + s - SDLK_KP_1;
    if (s >= SDLK_F1 && s <= SDLK_F12) return VK_F1 + s - SDLK_F1;
    if (s >= SDLK_F13 && s <= SDLK_F24) return VK_F1 + 12 + s - SDLK_F13;
    if (c >= SDL_SCANCODE_1 && c <= SDL_SCANCODE_9) return '1' + c - SDL_SCANCODE_1;
    if (c == SDL_SCANCODE_0) return '0';
    for (unsigned i = 0; i < sizeof vk_sign / sizeof *vk_sign; i++) if (vk_sign[i].ch == s) return vk_sign[i].vk;
    if (c >= SDL_SCANCODE_A && c <= SDL_SCANCODE_Z) return 'A' + c - SDL_SCANCODE_A;
    return 0;
}
char *sdl_clip(void) { char *s = SDL_GetClipboardText(), *o = s ? strdup(s) : NULL; SDL_free(s); return o; }

/* ---- the controller: the first one there is. Read here, handed to the game's thread whole */
static SDL_GameController *pad; static pthread_mutex_t pad_mx = PTHREAD_MUTEX_INITIALIZER; static uint16_t pad_b; static uint8_t pad_st[4] = {128, 128, 128, 128}; static int pad_on, rum[2];
static uint8_t stick(int v) { int s = (v >> 8) + 128; if (s > 104 && s < 152) s = 128; return (uint8_t)s; }
static void pad_open(void) { for (int i = 0; !pad && i < SDL_NumJoysticks(); i++) if (SDL_IsGameController(i) && (pad = SDL_GameControllerOpen(i))) fprintf(stderr, "[pad] %s\n", SDL_GameControllerName(pad)); }
static void pad_read(void) {
    static const uint8_t map[14][2] = {{SDL_CONTROLLER_BUTTON_BACK, 0}, {SDL_CONTROLLER_BUTTON_LEFTSTICK, 1}, {SDL_CONTROLLER_BUTTON_RIGHTSTICK, 2}, {SDL_CONTROLLER_BUTTON_START, 3}, {SDL_CONTROLLER_BUTTON_DPAD_UP, 4},
        {SDL_CONTROLLER_BUTTON_DPAD_RIGHT, 5}, {SDL_CONTROLLER_BUTTON_DPAD_DOWN, 6}, {SDL_CONTROLLER_BUTTON_DPAD_LEFT, 7}, {SDL_CONTROLLER_BUTTON_LEFTSHOULDER, 10}, {SDL_CONTROLLER_BUTTON_RIGHTSHOULDER, 11},
        {SDL_CONTROLLER_BUTTON_Y, 12}, {SDL_CONTROLLER_BUTTON_B, 13}, {SDL_CONTROLLER_BUTTON_A, 14}, {SDL_CONTROLLER_BUTTON_X, 15}};
    uint16_t b = 0; uint8_t st[4] = {128, 128, 128, 128}; static const uint8_t ax[4] = {SDL_CONTROLLER_AXIS_RIGHTX, SDL_CONTROLLER_AXIS_RIGHTY, SDL_CONTROLLER_AXIS_LEFTX, SDL_CONTROLLER_AXIS_LEFTY};
    if (pad && !SDL_GameControllerGetAttached(pad)) { fprintf(stderr, "[pad] the controller is gone\n"); SDL_GameControllerClose(pad); pad = NULL; pad_open(); }
    if (pad) { for (int i = 0; i < 14; i++) if (SDL_GameControllerGetButton(pad, map[i][0])) b |= 1 << map[i][1];
        if (SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_TRIGGERLEFT) > 8192) b |= 1 << 8;
        if (SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_TRIGGERRIGHT) > 8192) b |= 1 << 9;
        for (int i = 0; i < 4; i++) st[i] = stick(SDL_GameControllerGetAxis(pad, ax[i])); }
    pthread_mutex_lock(&pad_mx); pad_on = pad != NULL; pad_b = b; memcpy(pad_st, st, 4); int s = rum[0], g = rum[1]; pthread_mutex_unlock(&pad_mx);
    static int ls, lg; static uint32_t t; if (!pc_focused) s = g = 0;      /* SDL's vibration ends by itself: asked for again every second */
    if (pad && (s != ls || g != lg || ((s || g) && SDL_GetTicks() - t > 1000))) { ls = s; lg = g; t = SDL_GetTicks(); SDL_GameControllerRumble(pad, (uint16_t)(g * 257), s ? 0xa000 : 0, 1500); }
}
int sdl_pad(uint16_t *b, uint8_t st[4]) {
    pthread_mutex_lock(&pad_mx); int on = pad_on; *b = pad_b; if (pad_st[2] != 128 || pad_st[3] != 128) { st[2] = pad_st[2]; st[3] = pad_st[3]; } if (pad_st[0] != 128 || pad_st[1] != 128) { st[0] = pad_st[0]; st[1] = pad_st[1]; }
    pthread_mutex_unlock(&pad_mx); return on;
}
void sdl_rumble(int s, int g) { pthread_mutex_lock(&pad_mx); rum[0] = s; rum[1] = g; pthread_mutex_unlock(&pad_mx); }

/* ---- sound: 48 kHz stereo; at most 64 ms wait in the queue */
static SDL_AudioDeviceID snd;
int plat_audio_open(int rate) {
    SDL_AudioSpec w; memset(&w, 0, sizeof w); w.freq = rate; w.format = AUDIO_S16SYS; w.channels = 2; w.samples = 512;
    if (!(snd = SDL_OpenAudioDevice(NULL, 0, &w, NULL, 0))) { fprintf(stderr, "[audio] no device: %s\n", SDL_GetError()); return 0; }
    SDL_PauseAudioDevice(snd, 0); return 1;
}
void plat_audio_write(const int16_t *s, int frames) {
    uint32_t lim = 5 * 512 * 4, q; int t = 0; while ((q = SDL_GetQueuedAudioSize(snd)) > lim && t++ < 300) SDL_Delay(1);
    if (q > lim) SDL_ClearQueuedAudio(snd);                    /* the device stands still (unplugged): the game does not */
    SDL_QueueAudio(snd, s, frames * 4);
}

/* ---- the first thread */
static void put_back(void) { if (have_video) { SDL_SetRelativeMouseMode(SDL_FALSE); if (win) SDL_SetWindowFullscreen(win, 0); } }     /* the screen as it was */
static void at_exit(void) {                                    /* exit() from any thread: the others still run, so nothing is taken down under them */
    if (pthread_equal(pthread_self(), main_th)) put_back(); else { leaving = 1; for (int i = 0; i < 100 && !left; i++) usleep(10000); }
    fflush(NULL); _exit(con_exit_code);
}
static void event(SDL_Event *e) {
    switch (e->type) {
    case SDL_QUIT: exit(0);
    case SDL_WINDOWEVENT: switch (e->window.event) {
        case SDL_WINDOWEVENT_SIZE_CHANGED: sizes(); break;
        case SDL_WINDOWEVENT_FOCUS_GAINED: pc_focus(1); break;
        case SDL_WINDOWEVENT_FOCUS_LOST: pc_focus(0); break;
        case SDL_WINDOWEVENT_MINIMIZED: minimized = 1; break;
        case SDL_WINDOWEVENT_RESTORED: case SDL_WINDOWEVENT_MAXIMIZED: minimized = 0; sizes(); break; } break;
    case SDL_KEYDOWN: case SDL_KEYUP: { int on = e->type == SDL_KEYDOWN, v = vk_of(e->key.keysym), rep = e->key.repeat, m = e->key.keysym.mod;
        if (on && v == VK_RETURN && (m & (KMOD_ALT | KMOD_GUI))) { if (!rep) { static int last = PM_BORDERLESS; if (pc_cfg.full >= PM_BORDERLESS) { last = pc_cfg.full; pc_cfg.full = PM_WINDOW; } else pc_cfg.full = last; pc_apply = 1; pc_save(); } break; }
        if (v == VK_F12) { if (on && !rep) pc_shot = 1; break; }
        if (on && (m & (KMOD_CTRL | KMOD_GUI)) && v == 'V') pc_ev_char(22);
        if (on && (v == VK_BACK || v == VK_RETURN || v == VK_ESCAPE)) pc_ev_char(v);
        if (v) pc_ev_key(v, on, rep); break; }
    case SDL_TEXTINPUT: for (const char *p = e->text.text; *p; p++) if ((unsigned char)*p < 128) pc_ev_char(*p); break;
    case SDL_MOUSEBUTTONDOWN: case SDL_MOUSEBUTTONUP: { static const uint8_t v[6] = {0, VK_LBUTTON, VK_MBUTTON, VK_RBUTTON, VK_XBUTTON1, VK_XBUTTON2}; if (e->button.button < 6) pc_ev_key(v[e->button.button], e->type == SDL_MOUSEBUTTONDOWN, 0); break; }
    case SDL_MOUSEWHEEL: { int d = e->wheel.direction == SDL_MOUSEWHEEL_FLIPPED ? -e->wheel.y : e->wheel.y; if (d) pc_ev_wheel(d); break; }
    case SDL_MOUSEMOTION: if (SDL_GetRelativeMouseMode()) pc_ev_mouse(e->motion.xrel); break;
    case SDL_CONTROLLERDEVICEADDED: pad_open(); break;
    }
}
static void loop(void) {
    for (;;) {
        if (leaving) { if (!left) { put_back(); left = 1; } usleep(10000); continue; }
        if (!have_video) { usleep(20000); continue; }
        if (gl_want && !gl_state) gl_state = make_window(gl_want == 2) ? 1 : -1;
        SDL_Event e; if (SDL_WaitEventTimeout(&e, 4)) do event(&e); while (SDL_PollEvent(&e));
        if (gl_want != 2 || !win) continue;
        if (pc_apply && !minimized) { pc_apply = 0; place(); }
        SDL_bool want = pc_play && pc_focused && pc_cfg.mouse && !minimized ? SDL_TRUE : SDL_FALSE; if (SDL_GetRelativeMouseMode() != want) SDL_SetRelativeMouseMode(want);
        pad_read();
    }
}
static int g_argc; static char **g_argv; int con_main(int, char **);
static void *game(void *x) { (void)x; con_exit_code = con_main(g_argc, g_argv); exit(con_exit_code); return NULL; }
static void folder(void) {                                     /* the program's own; on macOS the one the .app lies in */
    char *b = SDL_GetBasePath(), *a; if (!b) return;
    if ((a = strstr(b, ".app/Contents/"))) { while (a > b && a[-1] != '/') a--; *a = 0; }
    if (*b && chdir(b)) fprintf(stderr, "[disp] cannot enter the program's folder\n");
    SDL_free(b);
}
int main(int argc, char **argv) {
    main_th = pthread_self(); g_argc = argc; g_argv = argv; SDL_SetMainReady(); signal(SIGPIPE, SIG_IGN);      /* a router that hangs up (net/upnp.c) does not end the game */
    if (argc > 1 && !strncmp(argv[1], "-psn", 4)) g_argc = argc = 1;      /* macOS, older ones: started from the Finder */
    int quiet = getenv("CON_NOWINDOW") != NULL, soft = getenv("CON_SOFTGS") != NULL;
    if (argc < 2) {
        folder(); if (!freopen("log.txt", "w", stderr)) return 1; setvbuf(stderr, 0, _IONBF, 0);
        if (access("SLUS_205.65", R_OK) || access("conr.iso", R_OK)) {
            fprintf(stderr, "SLUS_205.65 or conr.iso is missing\n");
            SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_INFORMATION, "Champions of Norrath", "Two files of your own copy of the game (USA) have to lie beside this program:\n\nSLUS_205.65\nconr.iso\n\nThe setup guide says how to get them.", NULL); return 1; }
    }
    setenv("CON_REPLAY", "1", 0); atexit(at_exit);
    if (!(quiet && soft)) {
        if (SDL_Init(SDL_INIT_VIDEO)) fprintf(stderr, "[disp] SDL: %s\n", SDL_GetError());
        else { have_video = 1; SDL_DisplayMode m = {0, pc_desk_w, pc_desk_h, 0, NULL}; if (!SDL_GetDesktopDisplayMode(0, &m)) { pc_desk_w = m.w; pc_desk_h = m.h; }
            SDL_Window *t = SDL_CreateWindow("", 0, 0, 64, 64, SDL_WINDOW_OPENGL | SDL_WINDOW_HIDDEN | SDL_WINDOW_ALLOW_HIGHDPI); int w = 0, h = 0, ww = 0, wh = 0;       /* a Retina screen: twice the pixels */
            if (t) { SDL_GL_GetDrawableSize(t, &w, &h); SDL_GetWindowSize(t, &ww, &wh); if (ww > 0 && w > ww) { dpi = (float)w / ww; pc_desk_w = (int)(m.w * dpi + .5f); pc_desk_h = (int)(m.h * dpi + .5f); } SDL_DestroyWindow(t); } }
    }
    if (!quiet && SDL_InitSubSystem(SDL_INIT_AUDIO)) fprintf(stderr, "[audio] SDL: %s\n", SDL_GetError());
    if (!quiet && !getenv("CON_NOPAD") && SDL_InitSubSystem(SDL_INIT_GAMECONTROLLER)) fprintf(stderr, "[pad] SDL: %s\n", SDL_GetError());
    pthread_t t; pthread_attr_t at; pthread_attr_init(&at); pthread_attr_setstacksize(&at, 64u << 20);
    if (pthread_create(&t, &at, game, NULL)) { fprintf(stderr, "no thread for the game\n"); return 1; }
    loop(); return 0;
}

/* ---- the picture's other ways (gs.c): files, and nothing on the screen without OpenGL */
void disp_init(void) {                                         /* on the game's thread */
    pc_load(); dump_every = getenv("CON_DUMP") ? atoi(getenv("CON_DUMP")) : 0;
    if (dump_every || !getenv("CON_NOWINDOW") || getenv("CON_SHOT")) mkdir("frames", 0777);
}
int disp_frame_begin(void) { nframes++; return dump_every && nframes % dump_every == 0; }
void disp_frame_dump(const uint32_t *px, int w, int h) { char p[64]; snprintf(p, sizeof p, "frames/%06llu.bmp", nframes); disp_write_bmp(p, px, w, h); }
void disp_present(const uint32_t *px, int w, int h) { if (disp_frame_begin()) disp_frame_dump(px, w, h); }
#endif

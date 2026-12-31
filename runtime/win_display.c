/* PC display backend: a Win32 window drawn with GDI, keyboard / XInput pad, and optional BMP frame dumps.
 * CON_NOWINDOW=1  no window (headless test runs)
 * CON_DUMP=N      write frames/NNNNNN.bmp every N frames
 * F12 saves frames/shot*.bmp, Alt+Enter: window / full screen. The keys and the controller: win_input.c */
#ifdef _WIN32                                    /* Linux and macOS: sdl_main.c */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "gs.h"
#include "pc.h"

static HWND hwnd;
static CRITICAL_SECTION lock;
static uint32_t *front; static int fw, fh;
static int headless, dump_every, gl_mode;
static HDC gl_dc; static HMODULE gl_lib;
static unsigned long long nframes;

void disp_write_bmp(const char *path, const uint32_t *px, int w, int h);
static void mode_back(void);
static void write_bmp(const char *path, const uint32_t *px, int w, int h) { disp_write_bmp(path, px, w, h); }
void disp_write_bmp(const char *path, const uint32_t *px, int w, int h) {
    FILE *f = fopen(path, "wb");
    if (!f) return;
    int stride = w * 3 + (4 - w * 3 % 4) % 4;
    uint32_t size = 54 + stride * h;
    uint8_t hd[54] = {'B', 'M'};
    memcpy(hd + 2, &size, 4); hd[10] = 54; hd[14] = 40;
    memcpy(hd + 18, &w, 4); memcpy(hd + 22, &h, 4); hd[26] = 1; hd[28] = 24;
    fwrite(hd, 1, 54, f);
    uint8_t *row = calloc(1, stride);
    for (int y = h - 1; y >= 0; y--) {
        for (int x = 0; x < w; x++) { uint32_t c = px[y * w + x]; row[x * 3] = c & 255; row[x * 3 + 1] = (c >> 8) & 255; row[x * 3 + 2] = (c >> 16) & 255; }
        fwrite(row, 1, stride, f);
    }
    free(row);
    fclose(f);
}

static LRESULT CALLBACK wnd_proc(HWND h, UINT m, WPARAM wp, LPARAM lp) {
    switch (m) {
    case WM_PAINT: {
        if (gl_mode) { ValidateRect(h, NULL); return 0; }
        PAINTSTRUCT ps; HDC dc = BeginPaint(h, &ps);
        RECT r; GetClientRect(h, &r);
        EnterCriticalSection(&lock);
        if (front) {
            BITMAPINFO bi = {0};
            bi.bmiHeader.biSize = sizeof bi.bmiHeader; bi.bmiHeader.biWidth = fw; bi.bmiHeader.biHeight = -fh;
            bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
            SetStretchBltMode(dc, COLORONCOLOR);
            StretchDIBits(dc, 0, 0, r.right, r.bottom, 0, 0, fw, fh, front, &bi, DIB_RGB_COLORS, SRCCOPY);
        }
        LeaveCriticalSection(&lock);
        EndPaint(h, &ps);
        return 0;
    }
    case WM_KEYDOWN: case WM_KEYUP: case WM_SYSKEYDOWN: case WM_SYSKEYUP:
        if (m == WM_SYSKEYDOWN && wp == VK_F4) break;
        if (m == WM_SYSKEYDOWN && wp == VK_RETURN) { if (!(lp >> 30 & 1)) { { static int last = PM_BORDERLESS; if (pc_cfg.full >= PM_BORDERLESS) { last = pc_cfg.full; pc_cfg.full = PM_WINDOW; } else pc_cfg.full = last; } pc_apply = 1; pc_save(); } return 0; }
        if (m == WM_KEYDOWN && wp == VK_F12) { extern volatile int pc_shot; if (gl_mode) pc_shot = 1; else { EnterCriticalSection(&lock); if (front) write_bmp("frames/shot.bmp", front, fw, fh); LeaveCriticalSection(&lock); } return 0; }
        pc_msg(m, wp, lp); return 0;
    case WM_CHAR: case WM_MOUSEWHEEL: pc_msg(m, wp, lp); return 0;
    case WM_LBUTTONDOWN: case WM_RBUTTONDOWN: case WM_MBUTTONDOWN: case WM_XBUTTONDOWN: SetCapture(h); pc_msg(m, wp, lp); return 0;
    case WM_LBUTTONUP: case WM_RBUTTONUP: case WM_MBUTTONUP: case WM_XBUTTONUP: if (!(wp & (MK_LBUTTON | MK_RBUTTON | MK_MBUTTON | MK_XBUTTON1 | MK_XBUTTON2))) ReleaseCapture(); pc_msg(m, wp, lp); return 0;
    case WM_INPUT: pc_msg(m, wp, lp); break;
    case WM_SETFOCUS: pc_focus(1); if (pc_cfg.full == PM_FULL && h == hwnd) pc_apply = 1; return 0;
    case WM_KILLFOCUS: pc_rumble(0, 0); pc_focus(0); if (pc_cfg.full == PM_FULL && h == hwnd) { mode_back(); ShowWindow(h, SW_MINIMIZE); } return 0;      /* the desktop as it was */
    case WM_SETCURSOR: if (LOWORD(lp) == HTCLIENT) { SetCursor(pc_play && pc_focused && pc_cfg.mouse ? NULL : LoadCursor(NULL, IDC_ARROW)); return TRUE; } break;
    case WM_ERASEBKGND: return 1;
    case WM_CLOSE: exit(0);
    }
    return DefWindowProc(h, m, wp, lp);
}

/* the window as the settings want it: the chosen size, smaller (in the same shape) when the desktop has no room for it; or the whole screen. PM_FULL: the
   screen itself goes to the chosen resolution while the game is in front (one the screen does not have: as PM_BORDERLESS). Windows takes it back when the program ends */
static char modescr[CCHDEVICENAME];                       /* the screen that shows another resolution now */
static void mode_back(void) { if (modescr[0]) { ChangeDisplaySettingsExA(modescr, NULL, NULL, 0, NULL); modescr[0] = 0; } }
static void place(HWND w) {
    MONITORINFOEXA mi; memset(&mi, 0, sizeof mi); mi.cbSize = sizeof mi; mode_back(); HMONITOR mo = MonitorFromWindow(w, MONITOR_DEFAULTTONEAREST); GetMonitorInfoA(mo, (MONITORINFO *)&mi);
    if (pc_cfg.full == PM_FULL) {
        DEVMODEA d, best, now; int ok = 0; memset(&now, 0, sizeof now); now.dmSize = sizeof now; EnumDisplaySettingsA(mi.szDevice, ENUM_CURRENT_SETTINGS, &now);
        for (int i = 0; ; i++) { memset(&d, 0, sizeof d); d.dmSize = sizeof d; if (!EnumDisplaySettingsA(mi.szDevice, i, &d)) break;      /* the refresh rate nearest to (and not above) the one in use */
            if ((int)d.dmPelsWidth == pc_cfg.w && (int)d.dmPelsHeight == pc_cfg.h && d.dmBitsPerPel == 32 && d.dmDisplayFrequency <= now.dmDisplayFrequency && (!ok || d.dmDisplayFrequency > best.dmDisplayFrequency)) best = d, ok = 1; }
        int same = (int)now.dmPelsWidth == pc_cfg.w && (int)now.dmPelsHeight == pc_cfg.h, r = 0;
        if (ok && !same) { r = ChangeDisplaySettingsExA(mi.szDevice, &best, NULL, CDS_FULLSCREEN, NULL); if (!r) { snprintf(modescr, sizeof modescr, "%s", mi.szDevice); GetMonitorInfoA(mo, (MONITORINFO *)&mi); } }
        fprintf(stderr, "[disp] full screen %d x %d: %s\n", pc_cfg.w, pc_cfg.h, same ? "the screen's own" : !ok ? "not a resolution of this screen, shown in the screen's own" : r ? "refused" : "switched");
    }
    RECT *m = &mi.rcMonitor, *k = &mi.rcWork; int top = pc_cfg.full == PM_FULL;
    if (pc_cfg.full >= PM_BORDERLESS) { SetWindowLongPtrA(w, GWL_STYLE, WS_POPUP | WS_VISIBLE); SetWindowPos(w, top ? HWND_TOPMOST : HWND_NOTOPMOST, m->left, m->top, m->right - m->left, m->bottom - m->top, SWP_FRAMECHANGED | SWP_NOOWNERZORDER); return; }
    DWORD st = pc_cfg.full == PM_BWINDOW ? WS_POPUP : WS_OVERLAPPEDWINDOW; RECT f = {0, 0, 0, 0}; if (pc_cfg.full == PM_BWINDOW) k = m; else AdjustWindowRect(&f, st, FALSE);
    SetWindowLongPtrA(w, GWL_STYLE, st | WS_VISIBLE);
    int aw = k->right - k->left, ah = k->bottom - k->top, bw = f.right - f.left, bh = f.bottom - f.top, cw = pc_cfg.w, ch = pc_cfg.h;
    if (cw > aw - bw) { ch = ch * (aw - bw) / cw; cw = aw - bw; } if (ch > ah - bh) { cw = cw * (ah - bh) / ch; ch = ah - bh; }
    SetWindowPos(w, HWND_NOTOPMOST, k->left + (aw - cw - bw) / 2, k->top + (ah - ch - bh) / 2, cw + bw, ch + bh, SWP_FRAMECHANGED | SWP_NOOWNERZORDER);
}
static HWND make_window(int visible) {
    WNDCLASSA wc = {0};
    wc.lpfnWndProc = wnd_proc; wc.hInstance = GetModuleHandle(NULL); wc.lpszClassName = "con_gs";
    wc.hCursor = LoadCursor(NULL, IDC_ARROW); wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    wc.hIcon = LoadIconA(wc.hInstance, MAKEINTRESOURCEA(1));      /* icon/conr.rc */
    RegisterClassA(&wc);
    HWND w = CreateWindowA("con_gs", "Champions of Norrath", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, 960, 720, NULL, NULL, wc.hInstance, NULL);
    RAWINPUTDEVICE rd = {1, 2, 0, w}; if (visible) RegisterRawInputDevices(&rd, 1, sizeof rd);
    if (visible) { hwnd = w; place(w); ShowWindow(w, SW_SHOW); SetForegroundWindow(w); }
    return w;
}

static DWORD WINAPI window_thread(LPVOID arg) {
    (void)arg;
    hwnd = make_window(1);
    MSG msg;
    while (GetMessage(&msg, NULL, 0, 0) > 0) { TranslateMessage(&msg); DispatchMessage(&msg); }
    exit(0);
    return 0;
}

/* ---- GL mode: the render thread (gl_render.c) owns the window and the context ---- */
typedef BOOL (WINAPI *SwapFn)(int); static SwapFn swap_iv;
int plat_gl_init(int visible) {
    HWND w = make_window(visible);
    if (!w) return 0;
    gl_dc = GetDC(w);
    PIXELFORMATDESCRIPTOR pfd = {sizeof pfd, 1, PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER, PFD_TYPE_RGBA, 32};
    pfd.cDepthBits = 24; pfd.cStencilBits = 8; pfd.iLayerType = PFD_MAIN_PLANE;
    int pf = ChoosePixelFormat(gl_dc, &pfd);
    if (!pf || !SetPixelFormat(gl_dc, pf, &pfd)) return 0;
    HGLRC rc = wglCreateContext(gl_dc);
    if (!rc || !wglMakeCurrent(gl_dc, rc)) return 0;
    gl_lib = LoadLibraryA("opengl32.dll");
    SwapFn swap = (SwapFn)wglGetProcAddress("wglSwapIntervalEXT");
    swap_iv = swap;                                           /* pacing comes from the emulated vblank; V-Sync: a setting */
    return 1;
}
void plat_gl_swap(void) { static int v = -1; if (swap_iv && v != pc_cfg.vsync) swap_iv(v = pc_cfg.vsync); SwapBuffers(gl_dc); }
void plat_gl_pump(void) {                                      /* messages, a new size, and the mouse: held in the window while playing, free in menus */
    MSG msg; while (PeekMessage(&msg, NULL, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessage(&msg); }
    if (!hwnd) return;
    if (pc_apply && !IsIconic(hwnd)) { pc_apply = 0; place(hwnd); }
    static int held; int want = pc_play && pc_focused && pc_cfg.mouse && !IsIconic(hwnd); RECT r;
    if (want) { GetClientRect(hwnd, &r); MapWindowPoints(hwnd, NULL, (POINT *)&r, 2); int x = (r.left + r.right) / 2, y = (r.top + r.bottom) / 2; RECT c = {x, y, x + 1, y + 1}; static DWORD t; if (!held || GetTickCount() - t > 200) { t = GetTickCount(); ClipCursor(&c); if (!held) SetCursor(NULL); } }
    else if (held) { ClipCursor(NULL); SetCursor(LoadCursor(NULL, IDC_ARROW)); }
    held = want;
}
void plat_gl_size(int *w, int *h) {
    RECT r = {0, 0, 640, 480};
    if (hwnd) GetClientRect(hwnd, &r);
    *w = r.right > 0 ? r.right : 1; *h = r.bottom > 0 ? r.bottom : 1;
}
void *plat_gl_proc(const char *name) {
    void *p = (void *)wglGetProcAddress(name);
    if (!p || p == (void *)1 || p == (void *)2 || p == (void *)3 || p == (void *)-1) p = (void *)GetProcAddress(gl_lib, name);
    return p;
}

void disp_init(void) {
    InitializeCriticalSection(&lock);
    { BOOL (WINAPI *aw)(HANDLE) = (void *)GetProcAddress(GetModuleHandleA("user32.dll"), "SetProcessDpiAwarenessContext"); if (!aw || !aw((HANDLE)-4)) SetProcessDPIAware(); }      /* real pixels, no scaling by Windows */
    pc_desk_w = GetSystemMetrics(SM_CXSCREEN); pc_desk_h = GetSystemMetrics(SM_CYSCREEN); pc_load();
    headless = getenv("CON_NOWINDOW") != NULL;
    gl_mode = getenv("CON_SOFTGS") == NULL;
    dump_every = getenv("CON_DUMP") ? atoi(getenv("CON_DUMP")) : 0;
    if (dump_every || !headless || getenv("CON_SHOT")) CreateDirectoryA("frames", NULL);
    if (!headless && !gl_mode) CreateThread(NULL, 0, window_thread, NULL, 0, NULL);
}

int disp_frame_begin(void) { nframes++; return dump_every && nframes % dump_every == 0; }
void disp_frame_dump(const uint32_t *px, int w, int h) {
    char path[64]; snprintf(path, sizeof path, "frames/%06llu.bmp", nframes);
    write_bmp(path, px, w, h);
}

void disp_present(const uint32_t *px, int w, int h) {
    nframes++;
    if (dump_every && nframes % dump_every == 0) {
        char path[64]; snprintf(path, sizeof path, "frames/%06llu.bmp", nframes);
        write_bmp(path, px, w, h);
    }
    if (headless) return;
    EnterCriticalSection(&lock);
    if (w != fw || h != fh || !front) { free(front); front = malloc((size_t)w * h * 4); fw = w; fh = h; }
    memcpy(front, px, (size_t)w * h * 4);
    LeaveCriticalSection(&lock);
    if (hwnd) InvalidateRect(hwnd, NULL, FALSE);
}
#endif

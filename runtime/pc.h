/* The PC version's settings, keyboard / mouse / controller, and window (win_input.c, win_display.c); the pages in the game's Options: hle_pcmenu.c */
#ifndef PC_H
#define PC_H
#include <stdint.h>
enum { A_UP, A_DOWN, A_LEFT, A_RIGHT, A_CAML, A_CAMR, A_ZIN, A_ZOUT, A_ATTACK, A_SP1, A_SP2, A_ACTION, A_BLOCK,      /* what can be bound */
       A_WEAPON, A_HEALTH, A_MANA, A_CAMB, A_MAP, A_CHAR, A_PAUSE, A_DU, A_DD, A_DL, A_DR, A_WRITE, A_TALK, A_N };
enum { PERF_OFF, PERF_FPS, PERF_DETAILED, PERF_MODES };
typedef struct { int w, h, scale, full, fps, vsync, mouse; uint16_t key[A_N]; int overlay;
#ifndef __vita__
    int hd_sprites;
#endif
} PcCfg;      /* scale: the picture is drawn this many times finer than shown, 1 to 4; full: how the window is shown, PM_*; fps: the most pictures a second, 0 no limit; mouse: speed 0 (off) to 10; key: a Windows virtual key, 256 / 257 the wheel up / down, 0 none */
extern PcCfg pc_cfg;
static inline int pc_overlay(void) {
    return __atomic_load_n(&pc_cfg.overlay, __ATOMIC_RELAXED);
}
static inline void pc_set_overlay(int mode) {
    __atomic_store_n(&pc_cfg.overlay, mode, __ATOMIC_RELAXED);
}
#ifndef __vita__
extern int pc_hd_override;  /* Startup flags force the renderer off without altering the saved preference. */
static inline int pc_hd_sprites(void) {
    return __atomic_load_n(&pc_cfg.hd_sprites, __ATOMIC_RELAXED);
}
static inline void pc_set_hd_sprites(int enabled) {
    __atomic_store_n(&pc_cfg.hd_sprites, enabled, __ATOMIC_RELAXED);
}
#endif
enum { PM_WINDOW, PM_BWINDOW, PM_BORDERLESS, PM_FULL, PM_N }; extern const char *const pc_mode[PM_N];      /* a window; one without a frame; as large as the screen; the screen for itself, in the chosen resolution */
extern const char *const pc_act[A_N];
void pc_load(void); void pc_save(void); void pc_defaults(void);
const char *pc_keyname(int k);
extern volatile int pc_bind;                          /* 1 + the action that waits for its new key; 0 none */
extern volatile int pc_apply;                         /* the window is to follow pc_cfg (done by the thread that owns it) */
float pc_aspect(void);                                /* the picture's shape, at least 4:3 */
void pc_msg(unsigned m, uint64_t wp, int64_t lp);     /* window messages: keys, mouse (Windows; else sdl_keys.h) */
void pc_focus(int on); extern volatile int pc_play, pc_focused;
int pc_tap(int a), pc_held(int a);                    /* A_WRITE, A_TALK */
void pc_rumble(int small_, int big);
extern int pc_desk_w, pc_desk_h;
#endif

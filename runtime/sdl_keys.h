/* Linux and macOS: keys keep the numbers they have on Windows, so settings.txt is the same everywhere */
#ifndef SDL_KEYS_H
#define SDL_KEYS_H
enum { VK_LBUTTON = 1, VK_RBUTTON = 2, VK_MBUTTON = 4, VK_XBUTTON1 = 5, VK_XBUTTON2 = 6, VK_BACK = 8, VK_TAB = 9, VK_RETURN = 13, VK_PAUSE = 0x13, VK_CAPITAL = 0x14, VK_ESCAPE = 0x1b,
       VK_SPACE = 0x20, VK_PRIOR, VK_NEXT, VK_END, VK_HOME, VK_LEFT, VK_UP, VK_RIGHT, VK_DOWN, VK_INSERT = 0x2d, VK_DELETE = 0x2e, VK_NUMPAD0 = 0x60, VK_NUMPAD9 = 0x69, VK_MULTIPLY = 0x6a,
       VK_ADD = 0x6b, VK_SUBTRACT = 0x6d, VK_DECIMAL = 0x6e, VK_DIVIDE = 0x6f, VK_F1 = 0x70, VK_F12 = 0x7b, VK_F24 = 0x87, VK_LSHIFT = 0xa0, VK_RSHIFT, VK_LCONTROL, VK_RCONTROL, VK_LMENU, VK_RMENU };
/* the signs of a US keyboard and their Windows numbers */
static const struct { uint8_t vk; char ch; } vk_sign[] = {{0xba, ';'}, {0xbb, '='}, {0xbc, ','}, {0xbd, '-'}, {0xbe, '.'}, {0xbf, '/'}, {0xc0, '`'}, {0xdb, '['}, {0xdc, '\\'}, {0xdd, ']'}, {0xde, '\''}};
/* win_input.c, for sdl_main.c */
void pc_ev_key(int vk, int on, int repeat); void pc_ev_char(int ch); void pc_ev_wheel(int d); void pc_ev_mouse(int dx);
/* sdl_main.c, for win_input.c */
char *sdl_clip(void);                                        /* the clipboard's text (free it), or NULL */
int sdl_pad(uint16_t *b, uint8_t st[4]);                     /* the controller: buttons as the PS2's bits, sticks RX RY LX LY; 0: none */
void sdl_rumble(int small_, int big);
#endif

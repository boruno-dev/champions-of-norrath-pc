/* Link with the Windows build objects, renaming ee.c main and omitting win_input.o. */
#include <assert.h>
#include "../runtime/win_input.c"
#include "../runtime/ee.h"
extern int pc_nostep;
void hle_scePadRead(R5900 *);
void hle_scePadGetState(R5900 *);
void hle_scePadGetSlotMax(R5900 *);
void hle_scePadEnterPressMode(R5900 *);
void hle_sceMtapGetConnection(R5900 *);
static DWORD motor;
static DWORD WINAPI test_motor(DWORD index, WORD *v) {
    assert(v[0] == 257 && v[1] == 0xa000);
    motor = index;
    return 0;
}
int main(void) {
    R5900 c = {0};
    c.ram = calloc(1, 32 << 20);
    assert(c.ram);
    _putenv("CON_NOPAD=1");
    _putenv("CON_NOFRLIMIT=1");
    pc_focused = 1;
    /* Inject P1 via the script override so no real controller is polled. */
    extern int iop_script_on;
    iop_script_on = 1;
    LocalPad devices[9] = {0};
    ds4[0].bluetooth = 1;
    int ids[4] = {1, 3, 6, 5};
    for (int i = 0; i < 4; ++i) {
        LocalPad *p = &devices[ids[i]];
        p->connected = 1;
        memset(p->sticks, 128, 4);
        if (i < 2) {
            XState xs = {0};
            xs.Gamepad.wButtons = i ? 0x2000 : 0x1000;
            xs.Gamepad.sThumbLX = i ? 16384 : -16384;
            p->buttons = xdecode(xs, p->sticks);
        } else {
            BYTE r[64] = {1, 30+i, 128, 128, 128, i == 2 ? 24 : 136};
            p->buttons = ds4_decode(r, p->sticks);
        }
    }
    hle_scePadGetSlotMax(&c); assert(c.r[2] == 1);
    devices[3].connected = devices[5].connected = devices[6].connected = 0;
    assign_pads(devices);
    hle_sceMtapGetConnection(&c); assert(!c.r[2]);
    hle_scePadGetSlotMax(&c); assert(c.r[2] == 1);
    devices[3].connected = 1;
    assign_pads(devices);
    hle_sceMtapGetConnection(&c); assert(c.r[2] == 1);
    hle_scePadGetSlotMax(&c); assert(c.r[2] == 4);
    devices[3].connected = 0;
    assign_pads(devices);
    hle_scePadGetSlotMax(&c); assert(c.r[2] == 4);
    c.r[5] = 1;
    hle_scePadGetState(&c); assert(!c.r[2]);
    c.r[5] = 0;
    devices[3].connected = devices[5].connected = devices[6].connected = 1;
    assign_pads(devices);
    iop_pad_buttons = (uint16_t)~local_pad[0].buttons;
    memcpy(iop_pad_sticks, local_pad[0].sticks, 4);
    for (int i = 0; i < 4; ++i) assert(source[i] == ids[i]);
    xset = test_motor;
    local_rumble(1, 1, 1);
    assert(motor == 2);
    hle_scePadGetSlotMax(&c); assert(c.r[2] == 4);
    hle_sceMtapGetConnection(&c); assert(c.r[2] == 1);
    c.r[5] = 2;
    hle_scePadEnterPressMode(&c);
    uint8_t saved[4][32];
    for (int i = 0; i < 4; ++i) {
        c.r[5] = i; c.r[6] = 0x10000;
        hle_scePadGetState(&c); assert(c.r[2] == 6);
        hle_scePadRead(&c); assert(c.r[2] == 1);
        uint8_t *d = c.ram + 0x10000;
        assert(d[1] == (i == 2 ? 0x79 : 0x73));
        assert((d[2] | d[3] << 8) == (0xffff ^ local_pad[i].buttons));
        assert(d[6] == (i == 0 ? 64 : i == 1 ? 192 : 30 + i));
        if (i == 2) assert(d[15] == 255 && d[14] == 0);
        memcpy(saved[i], d, 32);
    }
    pc_nostep = 1;
    for (int i = 3; i >= 0; --i) {
        c.r[5] = i;
        local_pad[i].buttons = 0;
        hle_scePadRead(&c);
        assert(!memcmp(saved[i], c.ram + 0x10000, 32));
    }
    /* Pass each index through the recompiled USA game's padGetUnprocessedData. */
    extern void f_00167708(R5900 *);
    c.r[28] = 0x500000;
    c.r[29] = 0x1000000;
    c.ram[c.r[28] - 14736] = 4;
    ee_poll_budget = 100000;
    for (int i = 0; i < 4; ++i) {
        c.r[4] = i;
        c.r[5] = 0x20000;
        f_00167708(&c);
        assert(!memcmp(c.ram + 0x6e0000 + 7360 + 32*i, saved[i], 32));
        assert(c.r[2] == (i == 2)); /* Other slots request pressure mode first. */
    }
    pc_nostep = 0;
    assign_pads(devices);
    for (int i = 0; i < 4; ++i) {
        c.r[4] = i;
        c.r[5] = 0x20000;
        f_00167708(&c);
        assert(c.r[2] == 1);
        assert(c.ram[0x20000] == (uint8_t)~saved[i][3]);
        assert(c.ram[0x20001] == (uint8_t)~saved[i][2]);
        assert(c.ram[0x20002] == saved[i][6]);
    }
    c.r[4] = 0;
    c.r[6] = 0x10000;
    devices[3].connected = 0;
    assign_pads(devices);
    c.r[5] = 1;
    hle_scePadRead(&c); assert(!c.r[2]);
    assert(!source[1] && source[2] == 6 && source[3] == 5);
    devices[4].connected = 1;
    assign_pads(devices);
    assert(source[1] == 4 && source[2] == 6 && source[3] == 5);
    pc_focused = 0;
    assign_pads(devices);
    for (int i = 0; i < 4; ++i) assert(!local_pad[i].buttons && local_pad[i].sticks[2] == 128);
    c.r[5] = 99;
    hle_scePadRead(&c); assert(!c.r[2]);
    c.r[4] = 1;
    hle_sceMtapGetConnection(&c); assert(!c.r[2]);
    free(c.ram);
    puts("Local pad tests passed");
    return 0;
}

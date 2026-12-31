/* Windows: gcc tests/ds4_test.c -o ds4_test.exe && ./ds4_test.exe */
#include <assert.h>
#include "../runtime/ds4_usb.h"

int main(void) {
    BYTE st[4] = {128,128,128,128};
    BYTE r[64] = {1,128,128,128,128,8};
    const int hat[] = {16,48,32,96,64,192,128,144,0};
    const int buttons[] = {1024,2048,0,0,1,8,2,4};
    for (int i = 0; i <= 8; ++i) {
        r[5] = i;
        assert(ds4_decode(r, st) == hat[i]);
    }
    for (int i = 0; i < 4; ++i) {
        r[5] = 8 | (16 << i);
        assert(ds4_decode(r, st) == (32768 >> i));
    }
    r[5] = 8;
    for (int i = 0; i < 8; ++i) {
        r[6] = 1 << i;
        assert(ds4_decode(r, st) == buttons[i]);
    }
    r[6] = 0;
    r[8] = 64; r[9] = 65;
    assert(ds4_decode(r, st) == 512);
    r[8] = 255;
    assert(ds4_decode(r, st) == 768);
    r[1] = 0; r[2] = 255; r[3] = 105; r[4] = 151;
    st[0] = 32; /* neutral stick preserves mouse input */
    ds4_decode(r, st);
    assert(st[0] == 32 && st[1] == 128 && st[2] == 0 && st[3] == 255);
    Ds4 pad = {0};
    pad.bluetooth = 1;
    pad.report[0] = 0x11;
    memcpy(pad.report + 3, r + 1, 9);
    assert(!ds4_unpack(&pad, 10));
    assert(ds4_unpack(&pad, 547));
    assert(!memcmp(pad.latest, r, 10));
    assert(ds4_decode(pad.latest, st) == 768);
    memcpy(pad.report, r, 10);
    assert(ds4_unpack(&pad, 10));
    assert(!memcmp(pad.latest, r, 10));
    pad.bluetooth = 0;
    assert(!ds4_unpack(&pad, 10));
    assert(ds4_unpack(&pad, 64));
    return 0;
}

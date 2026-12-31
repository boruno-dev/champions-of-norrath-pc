/* gcc -std=gnu99 -O2 tests/font_test.c runtime/font_hi.c -o font_test -lm */
#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include "../runtime/font_hi.h"

static void check_sheet(int height, int stride) {
    size_t plane = 256 * stride;
    uint32_t *pixels = calloc(256 * height, sizeof(*pixels));
    assert(pixels);
    assert(!font_version(pixels, NULL, stride));
    for (size_t i = 0; i < plane; i++) {
        if ((i % 8) < 4) pixels[i] = pixels[i + plane] = 0x80ffffff;
    }
    assert(font_version(pixels, NULL, stride));
    if (height == 144) assert(font_hi(pixels, NULL, 256, height) == font_version(pixels, NULL, stride));
    assert(!font_hi(pixels, NULL, 128, height));
    uint32_t *hi = font_make(pixels, NULL, height, stride);
    assert(hi);
    size_t bytes = plane * FH_S * FH_S * sizeof(*hi);
    assert(!memcmp(hi, (unsigned char *)hi + bytes, bytes));
    assert(hi[0] && !hi[6 * FH_S]);
    free(hi);
    free(pixels);
}

int main(void) {
    check_sheet(192, 94);
    check_sheet(256, 94);
    check_sheet(176, 83);
    check_sheet(160, 74);
    check_sheet(144, 70);
    assert(!font_make(NULL, NULL, 175, 94));
    return 0;
}

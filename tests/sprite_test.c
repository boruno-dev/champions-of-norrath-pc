/* gcc -std=gnu99 -O2 -Wall -Wextra tests/sprite_test.c -o sprite_test */
#include <assert.h>
#include "../runtime/sprite_fields.h"

static void reconstruction(void) {
    const uint32_t constant[] = {0x80a04030, 0x80a04030};
    uint32_t *p = sprite_scale(constant, 1, 1);
    assert(p);
    for (int i = 0; i < 16; ++i) assert(p[i] == constant[0]);
    free(p);

    /* Field order 0,2 / 1,3 must produce a monotonic ramp, including edges. */
    const uint32_t rows[] = {0x80000000, 0x80000080, 0x80000040, 0x800000c0};
    p = sprite_scale(rows, 1, 2);
    assert(p && p[0] == rows[0] && p[31] == rows[3]);
    for (int i = 1; i < 32; ++i) assert(p[i] >= p[i - 1]);
    free(p);

    /* Hidden green pigment must never bleed into a translucent red edge. */
    const uint32_t edge[] = {0x800000ff, 0x0000ff00, 0x800000ff, 0x0000ff00};
    p = sprite_scale(edge, 2, 1);
    assert(p && p[0] == edge[0] && !p[7]);
    for (int i = 0; i < 32; ++i) {
        if (p[i] >> 24) assert((p[i] & 0xffffff) == 255);
        if (i % 8) assert((p[i] >> 24) <= (p[i - 1] >> 24));
    }
    free(p);
}

static void batches(void) {
    GVtx v[16] = {0};
    uint16_t ix[] = {0,1,2,1,3,2, 4,5,6,5,7,6, 8,9,10,9,11,10, 12,13,14,13,15,14};
    for (int i = 0; i < 8; ++i) {
        int x = i & 1, y = (i >> 1) & 1;
        float origin = i < 4 ? .25f : 8.f;
        v[i] = (GVtx){x, y, 0, {128,128,128,128}, .25f + 16*x, origin + 8*y,
                       .25f + 16*(1-x), origin + 8*(1-y)};
    }
    /* Complete pairs followed or preceded by one unrelated quad. */
    assert(sprite_split(v, ix, 18, 16, 16) == 12);
    uint16_t leading[18];
    memcpy(leading, ix + 12, 6 * sizeof(*ix));
    memcpy(leading + 6, ix, 12 * sizeof(*ix));
    assert(sprite_split(v, leading, 18, 16, 16) == 6);
    GVtx flat[18];
    for (int i = 0; i < 18; ++i) flat[i] = v[leading[i]];
    assert(sprite_split(flat, NULL, 18, 16, 16) == 6);
    flat[17].x += 1;
    assert(!sprite_split(flat, NULL, 18, 16, 16));
    assert(!sprite_split(v, ix, 12, 16, 16));

    /* The fractional endpoint must agree across fields and fit in the
       upload. The second field still starts on an integer row. */
    GVtx half[8];
    memcpy(half, v, sizeof(half));
    for (int i = 0; i < 8; ++i) {
        if (i & 2) half[i].t += .5f;
        else half[i].f += .5f;
    }
    SpriteField cropped;
    assert(sprite_fields(half, ix, 12, 16, 17, &cropped));
    assert(cropped.w == 16 && cropped.h == 8);
    assert(!sprite_fields(half, ix, 12, 16, 16, &cropped));
    half[4].f -= .5f;
    assert(!sprite_fields(half, ix, 12, 16, 17, &cropped));
    /* A horizontal flip puts the high U at the first vertex. The
       second field must still match the first at every corner. */
    SpriteField mirrored;
    for (int i = 0; i < 8; ++i) {
        float u = v[i].s;
        v[i].s = v[i].q;
        v[i].q = u;
    }
    assert(sprite_fields(v, ix, 12, 18, 17, &mirrored));
    assert(mirrored.w == 16 && mirrored.h == 8);
    assert(!sprite_fields(v, ix, 12, 15, 17, &mirrored));
    v[4].s = .25f;
    assert(!sprite_fields(v, ix, 12, 18, 17, &mirrored));
    v[4].s = 16.25f;
    for (int i = 0; i < 8; ++i) {
        float u = v[i].s;
        v[i].s = v[i].q;
        v[i].q = u;
    }
    memcpy(v + 8, v, 8 * sizeof(*v));
    SpriteField f;
    assert(sprite_fields(v, ix, 24, 18, 17, &f) && f.w == 16 && f.h == 8);
    assert(!sprite_fields(v, ix, 6, 16, 16, &f));
    assert(!sprite_fields(v, ix, 12, 16, 15, &f));
    assert(!sprite_fields(v, ix, 12, 15, 16, &f));
    /* Alternating one and two copies must yield the same draw count.
       A changed tint, depth, or position is a distinct pass. */
    for (unsigned frame = 0; frame < 400; ++frame) {
        unsigned n = frame % 2 ? 24 : 12;
        assert((sprite_duplicate(v, ix, n, 1) ? SPR_PAIR : n) == SPR_PAIR);
    }
    assert(!sprite_duplicate(v, ix, 24, 0));
    assert(!sprite_duplicate(v, NULL, 24, 1));
    v[13].c[3]--;
    assert(!sprite_duplicate(v, ix, 24, 1));
    v[13].c[3]++;
    v[12].z = .5f;
    assert(!sprite_duplicate(v, ix, 24, 1));
    v[12].z = 0;
    v[15].x += 1;
    assert(!sprite_duplicate(v, ix, 24, 1));
    assert(!sprite_fields(v, ix, 24, 16, 16, &f));
    assert(sprite_fields(v, ix, 12, 16, 16, &f));
    v[4].t += .25f;
    assert(!sprite_fields(v, ix, 12, 16, 16, &f));
}

static int panel_draw(SpritePanel *panel, float x, int y, int count, int bottom, int alpha) {
    GVtx v[24] = {0};
    GDraw d = {.key = K_UV_BOUNDS, .blend = 1, .sc = {95, 40, 167, bottom}};
    const int corner[] = {0,1,2,1,3,2};
    for (int i = 0; i < count * SPR_PAIR; i++) {
        int a = corner[i % 6] & 1, b = corner[i % 6] >> 1;
        float t = i % SPR_PAIR < 6 ? .25f : 8.f;
        v[i] = (GVtx){x + 24*(a-i/SPR_PAIR), y + .5f + 16*b, 0, {0,0,0,alpha},
                      .25f + 16*a, t + 8*b, .25f + 16*(1-a), t + 8*(1-b)};
    }
    return sprite_panel_clip(panel, &d, v, NULL, count * SPR_PAIR, bottom);
}

static void panels(void) {
    SpritePanel panel = {0};
    assert(panel_draw(&panel, 144,55,2,69,64) == 69);
    assert(panel_draw(&panel, 144,40,2,53,64) == 54);
    assert(panel_draw(&panel, 168,40,1,447,64) == 54);
    assert(panel_draw(&panel, 96,40,1,447,64) == 54);
    assert(panel_draw(&panel, 96,55,1,447,64) == 447);
    /* Separate submissions and a partial tile at the right edge. */
    assert(panel_draw(&panel, 143.5f,55,1,69,64) == 69);
    assert(panel_draw(&panel, 119.5f,55,1,69,64) == 69);
    assert(panel_draw(&panel, 143.5f,40,1,53,64) == 54);
    assert(panel_draw(&panel, 119.5f,40,1,53,64) == 54);
    assert(panel_draw(&panel, 168,40,1,447,64) == 54);
    assert(panel_draw(&panel, 95.5f,40,1,447,64) == 54);
    /* Isolated strips, unrelated colors and other clip boundaries stay intact. */
    assert(panel_draw(&panel, 144,40,2,53,64) == 53);
    assert(panel_draw(&panel, 144,55,2,69,64) == 69);
    assert(panel_draw(&panel, 144,40,2,53,32) == 53);
    assert(panel_draw(&panel, 144,55,2,69,64) == 69);
    assert(panel_draw(&panel, 144,40,2,52,64) == 52);
}

static void seams(void) {
    GVtx a = {.x=-609.5f, .y=58.5f, .s=.5f, .t=.5f, .q=1};
    GVtx b = {.x=670.5f, .y=388.125f, .s=320, .t=333, .q=1};
    assert(sprite_tile_edge(&a, &b, 323) == 319.5f);
    assert(!sprite_tile_edge(&a, &b, 320));
    b.s = 319.5f;
    assert(!sprite_tile_edge(&a, &b, 323));

    /* A side tile may end flush or the batch may start with an earlier
       tile. The clip still leaves the same one-row gap. */
    for (int y = 262; y <= 310; y += 16) {
        SpriteJoin p = {0};
        GDraw d = {.blend=1, .sc={242, 230, 577, 309}};
        a.c[3] = 128; a.x = 243; a.y = y + .5f;
        assert(!sprite_join(&p, &d, &a, 16));
        d.sc[2] = 553; d.sc[3] = 326;
        a.x = 531; a.y = 311.5f;
        assert(sprite_join(&p, &d, &a, 16));
    }
    /* Translucent panels have the same seam. Reject unrelated strips. */
    for (int alpha = 0; alpha <= 128; alpha += 8) {
        SpriteJoin p = {0};
        GDraw d = {.blend=1, .sc={172,149,629,253}};
        a.x = 172.5f; a.y = 245.5f; a.c[3] = 120;
        assert(!sprite_join(&p, &d, &a, 16));
        d.sc[2] = 605; d.sc[3] = 269;
        a.x = 604.5f; a.y = 255.5f; a.c[3] = alpha;
        assert(sprite_join(&p, &d, &a, 16) == (alpha == 120));
        d.sc[3] = 447;
        a.x = 606;
        assert(sprite_join(&p, &d, &a, 16) == (alpha == 120));
        a.x = 172.5f;
        assert(sprite_join(&p, &d, &a, 16) == (alpha == 120));
    }
    /* Captured popovers: the short body is flush, the tall one skips a row. */
    for (int gap = 0; gap <= 1; gap++) {
        SpriteJoin p = {0};
        int top = gap ? 230 : 229, end = gap ? 329 : 289;
        GDraw d = {.blend=1, .sc={242, top, 577, end}};
        a.c[3] = 128;
        a.x = 243;
        a.y = gap ? 326.5f : 277.5f;
        assert(!sprite_join(&p, &d, &a, 16));
        d.sc[2] = 553; d.sc[3] += 16;
        a.x = 531; a.y = end + 1.5f + gap;
        assert(sprite_join(&p, &d, &a, 16) == gap);
        d.sc[3] = end; a.y = top + .5f;
        assert(!sprite_join(&p, &d, &a, 16));
        d.sc[3] = 447; a.x = 553.5f;
        assert(!sprite_join(&p, &d, &a, 16));
        a.y = end + 1.5f + gap;
        assert(sprite_join(&p, &d, &a, 16) == gap);
        a.x = 243;
        assert(sprite_join(&p, &d, &a, 16) == gap);
        assert(!sprite_join(&p, &d, &a, 16));
    }
}

int main(void) {
    GVtx glyphs[12] = {0};
    glyphs[0].t = 114;
    glyphs[6].t = 20.25f;
    assert(glyph_stride(glyphs, NULL, 12, 192) == 94);
    assert(glyph_stride(glyphs, NULL, 12, 256) == 94);
    assert(!glyph_stride(glyphs, NULL, 12, 176));
    glyphs[6].x = 1;
    assert(!glyph_stride(glyphs, NULL, 12, 256));
    seams();
    panels();
    reconstruction();
    batches();
    return 0;
}

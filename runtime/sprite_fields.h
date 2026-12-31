/* CPU-side field reconstruction. No GL state or texture ownership here. */
#ifndef SPRITE_FIELDS_H
#define SPRITE_FIELDS_H
#include <stdlib.h>
#include <string.h>
#include "gpu.h"

enum {
    SPR_SCALE = 4, SPR_QUAD = 6, SPR_PAIR = 2 * SPR_QUAD,
    SPR_MAX_SIDE = 1024, SPR_MAX_AREA = 512 * 512
};

typedef struct { int w, h; } SpriteField;

static const GVtx *sprite_vertex(const GVtx *v, const uint16_t *ix, unsigned i) {
    return v + (ix ? ix[i] : i);
}

/* Each quad carries its opposite UV in Q and fog. Validate every triangle
   in the batch before rebasing any coordinates, including merged draws. */
static int sprite_fields(const GVtx *v, const uint16_t *ix, unsigned n,
                         int width, int height, SpriteField *field) {
    if (!n || n % SPR_PAIR || width > SPR_MAX_SIDE || height > SPR_MAX_SIDE) return 0;
    const GVtx *first = sprite_vertex(v, ix, 0);
    const float bias = .25f;
    /* Mirrored quads start at the high U. Preserve the original UV order
       for sampling and use the right edge only to determine width. */
    float right_u = first->s > first->q ? first->s : first->q;
    if (!(right_u >= 1 + bias && right_u <= width + bias &&
          first->f >= 1 + bias && first->f <= height * .5f + bias)) return 0;
    int w = (int)right_u, h = (int)first->f;
    /* Half-row endpoints share the same integer row stride. Only read
       complete rows, with the HD sampler clamping the trailing half. */
    float extra = first->f - (h + bias);
    if (extra != 0 && extra != .5f) return 0;
    if (w * h > SPR_MAX_AREA) return 0;

    for (unsigned i = 0; i < n; i += SPR_PAIR) {
        for (unsigned j = i; j < i + SPR_QUAD; ++j) {
            const GVtx *a = sprite_vertex(v, ix, j);
            const GVtx *b = sprite_vertex(v, ix, j + SPR_QUAD);
            if (a->x != b->x || a->y != b->y || a->s != b->s || a->q != b->q) return 0;
            int left = a->s == bias && a->q == w + bias;
            int right = a->q == bias && a->s == w + bias;
            int top = a->t == bias && a->f == h + bias + extra && b->t == h && b->f == 2 * h + extra;
            int bottom = a->f == bias && a->t == h + bias + extra && b->f == h && b->t == 2 * h + extra;
            if (!(left || right) || !(top || bottom)) return 0;
        }
    }
    *field = (SpriteField){w, h};
    return 1;
}

/* Only split if removing exactly one edge quad leaves a unique valid
   field run. An interior mismatch or two possible splits stays untouched. */
static unsigned sprite_split(const GVtx *v, const uint16_t *ix, unsigned n,
                             int width, int height) {
    if (n < SPR_PAIR + SPR_QUAD || n % SPR_PAIR != SPR_QUAD) return 0;
    SpriteField f;
    unsigned len = n - SPR_QUAD;
    int prefix = sprite_fields(v, ix, len, width, height, &f);
    int suffix = sprite_fields(ix ? v : v + SPR_QUAD, ix ? ix + SPR_QUAD : NULL,
                               len, width, height, &f);
    if (prefix == suffix) return 0;
    return prefix ? len : SPR_QUAD;
}

/* Some frames submit the same blended pair twice, changing the opacity
   of every soft edge. Only discard a complete, identical indexed repeat. */
static int sprite_duplicate(const GVtx *v, const uint16_t *ix, unsigned n, int blend) {
    if (!blend || !ix || n != 2 * SPR_PAIR) return 0;
    for (unsigned i = 0; i < SPR_PAIR; ++i)
        if (memcmp(v + ix[i], v + ix[i + SPR_PAIR], sizeof(*v))) return 0;
    return 1;
}

/* A two-row panel is drawn bottom first. The rows overlap by one GS line,
   but the upper strip's scissor ends one line short of the lower strip.
   Its unscissored end caps instead blend twice. Give the shared row to
   the bottom strip across the entire width, including both caps. */
typedef struct {
    int state, rt, top, join, left, right, width, height;
    uint8_t color[4];
} SpritePanel;

static int sprite_panel_clip(SpritePanel *p, const GDraw *d, const GVtx *v,
                             const uint16_t *ix, unsigned n, int end) {
    int state = p->state;
    p->state = 0;
    SpriteField field;
    if (!n || n % SPR_PAIR) return end;
    const GVtx *a = sprite_vertex(v, ix, 0);
    if (!a->c[3] || a->c[3] >= 128 ||
        !sprite_fields(v, ix, n, SPR_MAX_SIDE, SPR_MAX_SIDE, &field)) return end;
    const GVtx *b = sprite_vertex(v, ix, 4);
    int w = (int)(b->x - a->x), h = 2 * field.h, y = (int)a->y;
    if (w <= 0 || b->x - a->x != w || a->y != y + .5f || b->y != a->y + h) return end;
    for (unsigned i = SPR_PAIR; i < n; i += SPR_PAIR) {
        const GVtx *tl = sprite_vertex(v, ix, i);
        const GVtx *br = sprite_vertex(v, ix, i+4);
        if (tl->y != a->y || br->y != b->y || br->x - tl->x != w ||
            memcmp(a->c, tl->c, 4)) return end;
    }

    /* The renderer may split either row between draws. The scissor gives
       the whole strip, even when the rightmost tile is only partly visible. */
    if (d->sc[1] + h == y + 1 && end == y + h - 2 && d->sc[2] - d->sc[0] >= w) {
        *p = (SpritePanel){1, d->rt, d->sc[1], y, d->sc[0], d->sc[2]+1, w, h, {0}};
        memcpy(p->color, a->c, 4);
        return end;
    }
    if (!state || d->rt != p->rt || w != p->width || h != p->height ||
        y != p->top || y + h != p->join + 1 || memcmp(a->c, p->color, 4)) return end;
    if (state <= 2 && d->sc[0] == p->left && d->sc[2]+1 == p->right &&
        d->sc[1] == p->top && end == p->join - 2) {
        p->state = 2;
    } else {
        /* Left cap positions can be fractional after aspect correction. */
        if (state < 2 || n != SPR_PAIR || end < p->join ||
            (a->x != p->right && (a->x < p->left || a->x > p->left + 1))) return end;
        if (state == 2) p->state = 3;
    }
    return p->join - 1;
}

/* The clip rectangle, not the last side tile, determines the final
   visible body row. The strip and its two corners share the same Y. */
typedef struct { int state, rt, top, end, left, right, h, alpha; } SpriteJoin;
static int sprite_join(SpriteJoin *p, const GDraw *d, const GVtx *a, int h) {
    int y = (int)a->y, end = d->sc[3];
    if (!d->blend || !a->c[3] || a->y != y + .5f) {
        p->state = 0;
        return 0;
    }
    if (p->state && d->rt == p->rt && h == p->h && a->c[3] == p->alpha) {
        int at_join = y == p->end + 2;
        if (p->state == 1 && at_join && d->sc[0] == p->left &&
            d->sc[1] == p->top && d->sc[2] < p->right &&
            end >= y + h - 2 && end <= y + h - 1) {
            p->right = d->sc[2] + 1;
            p->state = 2;
            return 1;
        }
        if (p->state == 2) {
            if (y == p->top || y == p->top + 1) return 0;
            if (at_join && end >= y + h - 2 &&
                ((a->x >= p->left && a->x <= p->left + 1) ||
                 (a->x >= p->right - 1 && a->x <= p->right))) {
                if (a->x <= p->left + 1) p->state = 0;
                return 1;
            }
        }
    }
    p->state = 0;
    if (y > d->sc[1] && d->sc[1] + h < end && y <= end + 1 &&
        a->x >= d->sc[0] && a->x <= d->sc[0] + 1)
        *p = (SpriteJoin){1, d->rt, d->sc[1], end, d->sc[0], d->sc[2], h, a->c[3]};
    return 0;
}

/* Enlarged scrolling tiles end at an integer U just before texture
   padding. Bilinear filtering must stop at the last texel centre. */
static float sprite_tile_edge(const GVtx *a, const GVtx *b, int width) {
    if (a->s != .5f || a->t != .5f || a->q != 1 || b->q != 1 ||
        b->s < 2 || b->s >= width || b->s != (int)b->s ||
        b->x - a->x < 2 * b->s || b->y <= a->y) return 0;
    return b->s - .5f;
}

typedef struct { float c[4]; } SpritePixel;

/* Centre-aligned Catmull-Rom with replicated borders. Clamp to the centre
   interval so a high-contrast edge cannot introduce a halo. */
static SpritePixel sprite_sample(const SpritePixel *p, int n, int stride, int pos, int scale) {
    int centre = pos + scale / 2;
    int i = centre / scale - 1;
    float t = (centre % scale + .5f) / scale;
    const SpritePixel *a = p + (i > 0 ? i - 1 : 0) * stride;
    const SpritePixel *b = p + (i < 0 ? 0 : i) * stride;
    const SpritePixel *c = p + (i + 1 < n ? i + 1 : n - 1) * stride;
    const SpritePixel *d = p + (i + 2 < n ? i + 2 : n - 1) * stride;
    SpritePixel out;
    for (int k = 0; k < 4; ++k) {
        float x = a->c[k], y = b->c[k], z = c->c[k], w = d->c[k];
        float v = y + .5f * t * ((z - x) + t * ((2*x - 5*y + 4*z - w) + t * (3*(y - z) + w - x)));
        float lo = y < z ? y : z, hi = y > z ? y : z;
        out.c[k] = v < lo ? lo : v > hi ? hi : v;
    }
    return out;
}

/* Input is two tightly packed fields validated by sprite_fields. Interleave
   even and odd rows, filter premultiplied RGBA and return straight RGBA. */
static uint32_t *sprite_scale(const uint32_t *src, int w, int h) {
    int width = SPR_SCALE * w, rows = 2 * h;
    SpritePixel *tmp = malloc(sizeof(*tmp) * (width * rows + w));
    uint32_t *out = malloc(sizeof(*out) * width * SPR_SCALE * h);
    if (!tmp || !out) { free(tmp); free(out); return NULL; }
    SpritePixel *line = tmp + width * rows;
    for (int y = 0; y < rows; ++y) {
        const uint32_t *row = src + ((y & 1) * h + y / 2) * w;
        for (int x = 0; x < w; ++x) {
            float alpha = row[x] >> 24;
            line[x].c[3] = alpha;
            for (int k = 0; k < 3; ++k) line[x].c[k] = alpha * ((row[x] >> (8 * k)) & 255);
        }
        for (int x = 0; x < width; ++x)
            tmp[y * width + x] = sprite_sample(line, w, 1, x, SPR_SCALE);
    }
    for (int y = 0; y < SPR_SCALE * h; ++y) for (int x = 0; x < width; ++x) {
        SpritePixel p = sprite_sample(tmp + x, rows, width, y, SPR_SCALE / 2);
        float alpha = p.c[3];
        uint32_t value = (uint32_t)(alpha + .5f) << 24;
        if (alpha > 0) for (int k = 0; k < 3; ++k) {
            float v = p.c[k] / alpha;
            value |= (uint32_t)(v > 255 ? 255 : v + .5f) << (8 * k);
        }
        out[y * width + x] = value;
    }
    free(tmp);
    return out;
}
#endif

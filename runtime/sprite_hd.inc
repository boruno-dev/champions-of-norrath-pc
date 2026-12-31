/* Desktop GL, render thread only. The base texture remains available to
   non-sprite draws. A recycled GS ID must never select stale field data. */
#include "sprite_fields.h"

enum {
    SPR_SLOTS = 192, SPR_LIMIT = 64 * 1024 * 1024,
    SPR_RECENT = 8, SPR_UPLOAD_LIMIT = 1024 * 1024
};

typedef struct {
    GLuint name;
    int w, h;
    uint32_t *pixels;
    uint64_t used;
} SpriteEntry;

typedef struct {
    SpriteEntry entries[SPR_SLOTS], *link[MAX_TEX];
    struct { int id; uint32_t *px; } recent[SPR_RECENT];
    uint64_t clock;
    size_t bytes;
    int next;
} SpriteCache;

static SpriteCache *sprites;

/* Only switch between frames. The render thread owns both the CPU
   copies and GL names, including any uploads waiting for a first draw. */
static void sprite_sync(void) {
    int enabled = !pc_hd_override && pc_hd_sprites();
    if (enabled == (sprites != NULL)) return;
    if (enabled) {
        sprites = calloc(1, sizeof(*sprites));
        return;
    }
    for (int i = 0; i < SPR_RECENT; ++i) gq_pxfree(sprites->recent[i].px);
    for (int i = 0; i < SPR_SLOTS; ++i) {
        SpriteEntry *e = &sprites->entries[i];
        if (e->name) glDeleteTextures(1, &e->name);
        free(e->pixels);
    }
    tp_tex = 0xffffffffu;
    free(sprites);
    sprites = NULL;
}

/* Keep ordinary uploads briefly to avoid synchronous GL readback. The
   shared reserve must always go back to the GS producer immediately. */
static uint32_t *sprite_take(int id) {
    for (int i = 0; i < SPR_RECENT; ++i) {
        if (sprites->recent[i].id != id || !sprites->recent[i].px) continue;
        uint32_t *p = sprites->recent[i].px;
        sprites->recent[i].px = NULL;
        return p;
    }
    return NULL;
}

static void sprite_forget(int id) {
    if (!sprites) return;
    sprites->link[id] = NULL;
    gq_pxfree(sprite_take(id));
}

static int sprite_keep(const GCmd *c) {
    if (!sprites || !c->px || (void *)c->px == px_res || !tex_w[c->id] ||
        c->w > SPR_MAX_SIDE || c->h > SPR_MAX_SIDE ||
        (size_t)c->w * c->h * sizeof(*c->px) > SPR_UPLOAD_LIMIT) return 0;
    int i = sprites->next;
    sprites->next = (i + 1) % SPR_RECENT;
    gq_pxfree(sprites->recent[i].px);
    sprites->recent[i].id = c->id;
    sprites->recent[i].px = c->px;
    return 1;
}

/* Trim the GS padding before comparison. Both upload paths return a
   malloc-owned buffer with exactly the active rows. */
static uint32_t *sprite_pixels(int id, int w, int h) {
    int stride = tex_w[id];
    uint32_t *src = sprites ? sprite_take(id) : NULL;
    if (!src) {
        src = malloc((size_t)stride * tex_h[id] * sizeof(*src));
        if (!src) return NULL;
        glBindTexture(GL_TEXTURE_2D, tex_name[id]);
        glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, src);
        if (glGetError() != GL_NO_ERROR) { free(src); return NULL; }
    }
    if (stride == w && tex_h[id] == 2 * h) return src;
    uint32_t *packed = malloc(2 * h * w * sizeof(*packed));
    if (packed) for (int y = 0; y < 2 * h; ++y)
        memcpy(packed + y * w, src + y * stride, w * sizeof(*src));
    free(src);
    return packed;
}

/* Account for two source fields on the CPU and one scaled texture on the GPU. */
static size_t sprite_bytes(int w, int h) {
    return sizeof(uint32_t) * w * h * (2 + SPR_SCALE * SPR_SCALE);
}

static SpriteEntry *sprite_slot(size_t bytes) {
    if (bytes > SPR_LIMIT) return NULL;
    for (;;) {
        SpriteEntry *vacant = NULL, *oldest = NULL;
        for (int i = 0; i < SPR_SLOTS; ++i) {
            SpriteEntry *e = &sprites->entries[i];
            if (!e->name) vacant = e;
            else if (!oldest || e->used < oldest->used) oldest = e;
        }
        if (vacant && sprites->bytes + bytes <= SPR_LIMIT) return vacant;
        if (!oldest) return NULL;
        for (int i = 0; i < MAX_TEX; ++i)
            if (sprites->link[i] == oldest) sprites->link[i] = NULL;
        sprites->bytes -= sprite_bytes(oldest->w, oldest->h);
        glDeleteTextures(1, &oldest->name);
        tp_tex = 0xffffffffu;
        free(oldest->pixels);
        *oldest = (SpriteEntry){0};
    }
}

static SpriteEntry *sprite_lookup(int id, int w, int h) {
    SpriteEntry *e = sprites->link[id];
    if (e && e->w == w && e->h == h) {
        e->used = ++sprites->clock;
        return e;
    }
    uint32_t *src = sprite_pixels(id, w, h);
    if (!src) return NULL;
    for (int i = 0; i < SPR_SLOTS; ++i) {
        e = &sprites->entries[i];
        if (e->w == w && e->h == h && !memcmp(e->pixels, src, 2 * w * h * sizeof(*src))) {
            free(src);
            e->used = ++sprites->clock;
            sprites->link[id] = e;
            return e;
        }
    }
    uint32_t *up = sprite_scale(src, w, h);
    size_t bytes = sprite_bytes(w, h);
    if (!up || !(e = sprite_slot(bytes))) { free(up); free(src); return NULL; }
    GLuint name = 0;
    glGenTextures(1, &name);
    if (name) {
        glBindTexture(GL_TEXTURE_2D, name);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, SPR_SCALE * w, SPR_SCALE * h,
                     0, GL_RGBA, GL_UNSIGNED_BYTE, up);
    }
    free(up);
    if (glGetError() != GL_NO_ERROR || !name) {
        if (name) glDeleteTextures(1, &name);
        free(src);
        return NULL;
    }
    *e = (SpriteEntry){name, w, h, src, ++sprites->clock};
    sprites->bytes += bytes;
    return e;
}

static int sprite_candidate(const GDraw *d) {
    return sprites && !d->tex_rt && d->prim == GP_TRI && !d->texorg[0] && !d->texorg[1] &&
           d->texscale[0] == 1 && d->texscale[1] == 1 && !is_hi(tex_name[d->tex]);
}

static SpriteEntry *sprite_prepare(const GDraw *d, const GVtx *v, const uint16_t *ix, unsigned *count) {
    if (!sprite_candidate(d)) return NULL;
    int id = d->tex;
    SpriteField field;
    if (!sprite_fields(v, ix, *count, tex_w[id], tex_h[id], &field) ||
        SPR_SCALE * field.w > tex_max || SPR_SCALE * field.h > tex_max) return NULL;
    SpriteEntry *entry = sprite_lookup(id, field.w, field.h);
    if (entry && sprite_duplicate(v, ix, *count, d->blend)) *count = SPR_PAIR;
    return entry;
}

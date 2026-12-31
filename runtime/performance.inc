/* Presentation statistics. All history and GL resources belong to the render thread. */
enum { PERF_N = 600, PERF_W = 166, PERF_H = 128 };
typedef struct {
    double ms[PERF_N];
    uint32_t steps[PERF_N], frames[PERF_N], last_steps, last_frames;
    int head, count;
    uint64_t last;
} PerfHistory;

static void perf_sample(PerfHistory *p, uint64_t now, uint32_t steps, uint32_t frames) {
    if (!p->last || now <= p->last || now - p->last > 2000000000ull) {
        p->head = p->count = 0;
    } else {
        p->ms[p->head] = (now - p->last) / 1e6;
        /* Unsigned differences also cover counter wrap. */
        p->steps[p->head] = steps - p->last_steps;
        p->frames[p->head] = frames - p->last_frames;
        p->head = (p->head + 1) % PERF_N;
        if (p->count < PERF_N) p->count++;
    }
    p->last = now;
    p->last_steps = steps;
    p->last_frames = frames;
}

static double perf_recent(const PerfHistory *p, int age) {
    return p->ms[(p->head + PERF_N - 1 - age) % PERF_N];
}

typedef struct { double ms, steps, frames; } PerfRates;

static PerfRates perf_rates(const PerfHistory *p) {
    double elapsed = 0, steps = 0, frames = 0;
    int n = 0;
    while (n < p->count && elapsed < 1000) {
        int i = (p->head + PERF_N - 1 - n) % PERF_N;
        elapsed += p->ms[i];
        ++n;
        steps += p->steps[i];
        frames += p->frames[i];
    }
    if (!n) return (PerfRates){0};
    return (PerfRates){elapsed / n, 1000 * steps / elapsed, 1000 * frames / elapsed};
}

static int perf_desc(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return (x < y) - (x > y);
}

static double perf_low(const PerfHistory *p) {
    if (p->count < 100) return 0;
    double sorted[PERF_N], sum = 0;
    int n = (p->count + 99) / 100;
    memcpy(sorted, p->ms, p->count * sizeof(double));
    qsort(sorted, p->count, sizeof(double), perf_desc);
    for (int i = 0; i < n; ++i) sum += sorted[i];
    return 1000 * n / sum;
}

#ifndef PERF_TEST
#include "ee.h"

/* Read the same per-function counters as the watchdog. Resolve by name
   once so changes to the generated function order cannot change labels. */
static const uint32_t *perf_counter(const char *name) {
#ifndef EE_PROF_FRAME
    for (int i = 0; i < ee_func_count; ++i)
        if (ee_func_table[i].name && !strcmp(ee_func_table[i].name, name)) return &ee_prof[i];
#endif
    return NULL;
}

typedef struct { int window_w, window_h, source_w, source_h; } PerfSizes;
/* Small column bitmap alphabet, low bit at top. RGBA bytes on little-endian PCs. */
static uint32_t perf_pixels[PERF_H][PERF_W];
static const uint32_t mint = 0xffbbf479, ink = 0xfffafff4, dim = 0xffc3ad95;
static void perf_text(int x, int y, const char *s, uint32_t color) {
    static const char keys[] = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ.%-";
    static const uint8_t glyph[][5] = {
        {62,65,65,65,62},{0,66,127,64,0},{98,81,73,73,70},{34,65,73,73,54},
        {24,20,18,127,16},{39,69,69,69,57},{62,73,73,73,50},{1,113,9,5,3},
        {54,73,73,73,54},{38,73,73,73,62},
        {126,9,9,9,126},{127,73,73,73,54},{62,65,65,65,34},{127,65,65,34,28},
        {127,73,73,73,65},{127,9,9,9,1},{62,65,73,73,58},{127,8,8,8,127},
        {0,65,127,65,0},{32,64,65,63,1},{127,8,20,34,65},{127,64,64,64,64},
        {127,2,12,2,127},{127,4,8,16,127},{62,65,65,65,62},{127,9,9,9,6},
        {62,65,81,33,94},{127,9,25,41,70},{38,73,73,73,50},{1,1,127,1,1},
        {63,64,64,64,63},{31,32,64,32,31},{127,32,24,32,127},{99,20,8,20,99},
        {3,4,120,4,3},{97,81,73,69,67},{0,96,96,0,0},{35,19,8,100,98},{8,8,8,8,8}
    };
    for (; *s && x + 5 <= PERF_W; ++s, x += 6) {
        const char *key = strchr(keys, *s);
        if (!key) continue;
        for (int i = 0; i < 5; ++i)
            for (int j = 0; j < 7; ++j)
                if (glyph[key - keys][i] & (1 << j)) perf_pixels[y+j][x+i] = color;
    }
}

static void perf_row(int y, const char *label, const char *value) {
    perf_text(8, y, label, dim);
    perf_text(PERF_W - 7 - 6 * (int)strlen(value), y, value, ink);
}

/* Sample on the game thread before publishing the command to the renderer. */
static PerfSnapshot perf_snapshot(void) {
    static const uint32_t *steps, *frames;
    static int resolved;
    int mode = pc_overlay();
    if (!mode) return (PerfSnapshot){0};
    if (!resolved) {
        steps = perf_counter("coreGameStep");
        frames = perf_counter("engineFrameEnd");
        resolved = 1;
    }
    return (PerfSnapshot){mode, pc_cfg.vsync, pc_cfg.fps, steps ? *steps : 0,
                          frames ? *frames : 0, steps != NULL, frames != NULL};
}

static void perf_panel(const PerfHistory *p, PerfSnapshot stats, int w, int h, PerfSizes size) {
    char s[32];
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x)
            perf_pixels[y][x] = x < 2 ? mint : 0xe01c140e;
    PerfRates rate = perf_rates(p);
    double ms = rate.ms;
    if (ms) snprintf(s, sizeof s, "PRESENT %.1f FPS", 1000 / ms);
    else strcpy(s, "PRESENT -- FPS");
    perf_text(8, 6, s, mint);
    if (stats.mode == PERF_FPS) return;
    if (ms) snprintf(s, sizeof s, "%.2f MS", ms);
    else strcpy(s, "-- MS");
    perf_text(w - 7 - 6 * (int)strlen(s), 6, s, ink);
    enum { graph_width = 120, left = (PERF_W - graph_width) / 2 };
    for (int i = 0; i < graph_width && i < p->count; ++i) {
        double t = perf_recent(p, i);
        int height = (int)(t * .6 + .5);
        if (height > 24) height = 24;
        for (int j = 0; j < height; ++j)
            perf_pixels[41-j][left + graph_width - 1 - i] = t > 33.34 ? 0xff619dff : 0xff98bb44;
    }
    for (int i = left; i < left + graph_width; i += 2) perf_pixels[32][i] = dim;
    double low = perf_low(p);
    if (low) snprintf(s, sizeof s, "%.1f FPS", low);
    else strcpy(s, "--");
    perf_row(48, "1% LOW", s);
    if (ms && stats.have_frames) snprintf(s, sizeof s, "%.1f FPS", rate.frames);
    else strcpy(s, "--");
    perf_row(59, "ENGINE", s);
    if (ms && stats.have_steps) snprintf(s, sizeof s, "%.1f HZ", rate.steps);
    else strcpy(s, "--");
    perf_row(70, "GAME STEPS", s);
    snprintf(s, sizeof s, "%dX%d", size.window_w, size.window_h);
    perf_row(83, "WINDOW", s);
    snprintf(s, sizeof s, "%dX%d", size.source_w, size.source_h);
    perf_row(94, "SOURCE", s);
    perf_row(105, "V-SYNC SET", stats.vsync ? "ON" : "OFF");
    if (stats.cap) snprintf(s, sizeof s, "%d FPS", stats.cap);
    else strcpy(s, "UNLIMITED");
    perf_row(116, "CAP SET", s);
}

static PerfHistory perf_history;
static void perf_draw(int width, int height, int source_w, int source_h, PerfSnapshot stats) {
    static GLuint tex;
    static int previous;
    static uint64_t updated;
    int mode = stats.mode;
    if (width <= 0 || height <= 0) {
        perf_history.last = 0;
        return;
    }
    uint64_t now = k_now_ns();
    perf_sample(&perf_history, now, stats.steps, stats.frames);
    int w = mode == PERF_FPS ? 124 : PERF_W, h = mode == PERF_FPS ? 19 : PERF_H;
    if (!tex) glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    if (!perf_history.count || mode != previous || now - updated >= 200000000ull) {
        perf_panel(&perf_history, stats, w, h, (PerfSizes){width, height, source_w, source_h});
        if (!updated)
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, PERF_W, PERF_H, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, PERF_W, h, GL_RGBA, GL_UNSIGNED_BYTE, perf_pixels);
        previous = mode;
        updated = now;
    }
    tex_params(tex, 0, 0, 0);
    int scale = (height + 270) / 540;
    if (scale < 1) scale = 1;
    while (scale > 1 && (w + 16) * scale > width) --scale;
    float dx = 2.f * scale / width, dy = 2.f * scale / height;
    /* Anchor both modes to the upper right, clear of the player's health and mana. */
    float r = 1 - 8*dx, l = r - w*dx, top = 1 - 8*dy, bottom = top - h*dy;
    float u = (float)w / PERF_W, v = (float)h / PERF_H;
    GVtx q[4] = {{l,top,0,{0},0,0,1,0},{r,top,0,{0},u,0,1,0},
                 {l,bottom,0,{0},0,v,1,0},{r,bottom,0,{0},u,v,1,0}};
    glUseProgram(copy_prog);
    cur_prog = NULL;
    st_blend(1, GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA, GL_FUNC_ADD, GL_FUNC_ADD);
    set_verts(q, 4);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    st_blend(0, 0, 0, 0, 0, 0, 0);
}
#endif

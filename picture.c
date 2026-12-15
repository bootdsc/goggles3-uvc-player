// picture: see picture.h.
#include "picture.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// ------------------------------------------------------------------ settings and colour tables
void pic_defaults(pic_set *s) { memset(s, 0, sizeof *s); s->range = 1; s->tune = 2; }   // PINK

static const char *const wb_names[3] = { "warm", "neutral", "cool" };
const char *pic_wb_name(int wb) { return wb_names[(wb < -1 ? -1 : wb > 1 ? 1 : wb) + 1]; }

static int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

static const char *const tune_names[PIC_TUNE_AUTO + 1] = { "OFF", "CHIME", "PINK", "WOO", "AUTO" };
const char *pic_tune_name(int t) { return tune_names[clampi(t, 0, PIC_TUNE_AUTO)]; }

int pic_load(pic_set *s, const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    char buf[256]; size_t n = fread(buf, 1, sizeof buf - 1, f); fclose(f);
    buf[n] = 0;
    for (char *save = NULL, *tok = strtok_r(buf, " \t\r\n", &save); tok; tok = strtok_r(NULL, " \t\r\n", &save)) {
        char *eq = strchr(tok, '=');
        if (!eq) continue;
        *eq++ = 0;
        if (!strcmp(tok, "bright")) s->bright = clampi(atoi(eq), -PIC_STEPS, PIC_STEPS);
        else if (!strcmp(tok, "contrast")) s->contrast = clampi(atoi(eq), -PIC_STEPS, PIC_STEPS);
        else if (!strcmp(tok, "sat")) s->sat = clampi(atoi(eq), -PIC_STEPS, PIC_STEPS);
        else if (!strcmp(tok, "wb")) { for (int i = 0; i < 3; i++) if (!strcmp(eq, wb_names[i])) s->wb = i - 1; }
        else if (!strcmp(tok, "tune")) s->tune = clampi(atoi(eq), 0, PIC_TUNE_AUTO);
        else if (!strcmp(tok, "fps")) s->fps = atoi(eq) != 0;
        else if (!strcmp(tok, "sbs")) s->sbs = atoi(eq) != 0;
        else if (!strcmp(tok, "cam")) s->cam = atoi(eq) >= 100;
    }
    return 0;
}

int pic_save(const pic_set *s, const char *path) {
    char tmp[256]; snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *f = fopen(tmp, "w");
    if (!f) return -1;
    fprintf(f, "bright=%d contrast=%d sat=%d wb=%s tune=%d fps=%d sbs=%d cam=%d\n", s->bright, s->contrast, s->sat, pic_wb_name(s->wb), s->tune, s->fps, s->sbs, PIC_CAM_FPS(s->cam));
    if (fclose(f)) return -1;
    return rename(tmp, path);
}

static uint8_t to8(double v) { return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v + 0.5); }

// Steps: brightness 3 Y levels, contrast 4 %, saturation 5 %, white balance 6 chroma levels.
void pic_build(const pic_set *s, pic_lut *l) {
    double mid = s->range ? 125.5 : 127.5, c = 1.0 + 0.04 * s->contrast;
    double cs = (s->range ? 224.0 / 255.0 : 1.0) * (1.0 + 0.05 * s->sat);
    int du = 6 * s->wb, dv = -6 * s->wb;          // warm: less blue (U down), more red (V up)
    for (int i = 0; i < 256; i++) {
        double y = s->range ? 16.0 + i * 219.0 / 255.0 : i;
        l->y[i] = to8(mid + (y - mid) * c + 3.0 * s->bright);
        l->u[i] = to8(128.0 + (i - 128) * cs + du);
        l->v[i] = to8(128.0 + (i - 128) * cs + dv);
    }
}

#ifdef __aarch64__
#include <arm_neon.h>
// 256-entry table lookup, 16 bytes at a time: four 64-byte TBL lookups (an index out of a
// lookup's range gives 0 there, so OR-ing the four gives the one that matched).
typedef struct { uint8x16x4_t q[4]; } lut256;
static void lut_load(lut256 *t, const uint8_t *tab) { for (int k = 0; k < 4; k++) t->q[k] = vld1q_u8_x4(tab + 64 * k); }
static inline uint8x16_t lut16(const lut256 *t, uint8x16_t i) {
    const uint8x16_t k64 = vdupq_n_u8(64);
    uint8x16_t r = vqtbl4q_u8(t->q[0], i);
    i = vsubq_u8(i, k64); r = vorrq_u8(r, vqtbl4q_u8(t->q[1], i));
    i = vsubq_u8(i, k64); r = vorrq_u8(r, vqtbl4q_u8(t->q[2], i));
    i = vsubq_u8(i, k64); r = vorrq_u8(r, vqtbl4q_u8(t->q[3], i));
    return r;
}
#endif

void pic_apply(const pic_lut *l, uint8_t *y, uint8_t *uv, int w, int h, int stride) {
#ifdef __aarch64__
    lut256 ty, tu, tv;
    lut_load(&ty, l->y); lut_load(&tu, l->u); lut_load(&tv, l->v);
#endif
    for (int j = 0; j < h; j++) {
        uint8_t *r = y + (size_t)j * stride;
        int i = 0;
#ifdef __aarch64__
        for (; i + 16 <= w; i += 16) vst1q_u8(r + i, lut16(&ty, vld1q_u8(r + i)));
#endif
        for (; i < w; i++) r[i] = l->y[r[i]];
    }
    for (int j = 0; j < h / 2; j++) {
        uint8_t *r = uv + (size_t)j * stride;
        int i = 0;
#ifdef __aarch64__
        for (; i + 32 <= w; i += 32) {
            uint8x16x2_t c = vld2q_u8(r + i);
            c.val[0] = lut16(&tu, c.val[0]); c.val[1] = lut16(&tv, c.val[1]);
            vst2q_u8(r + i, c);
        }
#endif
        for (; i + 2 <= w; i += 2) { r[i] = l->u[r[i]]; r[i + 1] = l->v[r[i + 1]]; }
    }
}

void pic_menu_step(pic_set *s, int row, int dir) {
    if (row == 0) s->bright = clampi(s->bright + dir, -PIC_STEPS, PIC_STEPS);
    else if (row == 1) s->contrast = clampi(s->contrast + dir, -PIC_STEPS, PIC_STEPS);
    else if (row == 2) s->sat = clampi(s->sat + dir, -PIC_STEPS, PIC_STEPS);
    else if (row == 3) s->wb = (s->wb + 1 + dir + 3) % 3 - 1;          // warm, neutral, cool, round
    else if (row == MENU_TUNE_ROW) {                                  // OFF, PINK, WOO, round (slot 1 is not offered)
        static const int sel[] = { 0, 2, 3 };
        int n = (int)(sizeof sel / sizeof sel[0]), i = 0;
        for (int k = 0; k < n; k++) if (sel[k] == s->tune) i = k;
        s->tune = sel[(i + dir + n) % n];
    }
    else if (row == MENU_FPS_ROW) s->fps = !s->fps;
    else if (row == MENU_SBS_ROW) s->sbs = !s->sbs;
    else if (row == MENU_CAM_ROW) s->cam = !s->cam;
}

// ------------------------------------------------------------------ drawing primitives
static int rnd(double v) { return (int)floor(v + 0.5); }

static int clip(const pic_img *p, int *x0, int *y0, int *x1, int *y1) {
    if (*x0 < 0) *x0 = 0;
    if (*y0 < 0) *y0 = 0;
    if (*x1 > p->w) *x1 = p->w;
    if (*y1 > p->h) *y1 = p->h;
    return *x0 < *x1 && *y0 < *y1;
}

// Solid colour in [x0,x1) x [y0,y1).
static void fill(pic_img *p, int x0, int y0, int x1, int y1, int Y, int U, int V) {
    if (!clip(p, &x0, &y0, &x1, &y1)) return;
    for (int j = y0; j < y1; j++) memset(p->y + (size_t)j * p->stride + x0, Y, (size_t)(x1 - x0));
    for (int j = y0 / 2; j < (y1 + 1) / 2; j++) {
        uint8_t *c = p->uv + (size_t)j * p->stride;
        for (int i = x0 / 2; i < (x1 + 1) / 2; i++) { c[2 * i] = (uint8_t)U; c[2 * i + 1] = (uint8_t)V; }
    }
}

// Darker box behind the menu: Y halved, colour halfway to grey.
static void dim(pic_img *p, int x0, int y0, int x1, int y1) {
    if (!clip(p, &x0, &y0, &x1, &y1)) return;
    for (int j = y0; j < y1; j++) {
        uint8_t *r = p->y + (size_t)j * p->stride;
        for (int i = x0; i < x1; i++) r[i] = (uint8_t)(r[i] >> 1);
    }
    for (int j = y0 / 2; j < (y1 + 1) / 2; j++) {
        uint8_t *c = p->uv + (size_t)j * p->stride;
        for (int i = x0 & ~1; i < ((x1 + 1) & ~1); i++) c[i] = (uint8_t)((c[i] + 128) >> 1);
    }
}

// Add light: Y up by add (saturating), colour toward white in proportion.
static void glow(pic_img *p, int x0, int y0, int x1, int y1, int add) {
    if (add <= 0 || !clip(p, &x0, &y0, &x1, &y1)) return;
    if (add > 255) add = 255;
    for (int j = y0; j < y1; j++) {
        uint8_t *r = p->y + (size_t)j * p->stride;
        for (int i = x0; i < x1; i++) { int v = r[i] + add; r[i] = (uint8_t)(v > 255 ? 255 : v); }
    }
    for (int j = y0 / 2; j < (y1 + 1) / 2; j++) {
        uint8_t *c = p->uv + (size_t)j * p->stride;
        for (int i = x0 & ~1; i < ((x1 + 1) & ~1); i++) c[i] = (uint8_t)(c[i] + (((128 - c[i]) * add) >> 8));
    }
}

// ------------------------------------------------------------------ 5x7 font
static const struct { char c; uint8_t r[7]; } font[] = {
    { ' ', { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 } }, { '+', { 0x00, 0x04, 0x04, 0x1F, 0x04, 0x04, 0x00 } },
    { '-', { 0x00, 0x00, 0x00, 0x1F, 0x00, 0x00, 0x00 } }, { '>', { 0x08, 0x04, 0x02, 0x01, 0x02, 0x04, 0x08 } },
    { '<', { 0x02, 0x04, 0x08, 0x10, 0x08, 0x04, 0x02 } }, { ':', { 0x00, 0x0C, 0x0C, 0x00, 0x0C, 0x0C, 0x00 } },
    { '.', { 0x00, 0x00, 0x00, 0x00, 0x00, 0x0C, 0x0C } }, { '/', { 0x00, 0x01, 0x02, 0x04, 0x08, 0x10, 0x00 } },
    { '0', { 0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E } }, { '1', { 0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E } },
    { '2', { 0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F } }, { '3', { 0x1F, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0E } },
    { '4', { 0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02 } }, { '5', { 0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E } },
    { '6', { 0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E } }, { '7', { 0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08 } },
    { '8', { 0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E } }, { '9', { 0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C } },
    { 'A', { 0x0E, 0x11, 0x11, 0x11, 0x1F, 0x11, 0x11 } }, { 'B', { 0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E } },
    { 'C', { 0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E } }, { 'D', { 0x1C, 0x12, 0x11, 0x11, 0x11, 0x12, 0x1C } },
    { 'E', { 0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F } }, { 'F', { 0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10 } },
    { 'G', { 0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0F } }, { 'H', { 0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11 } },
    { 'I', { 0x0E, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E } }, { 'J', { 0x07, 0x02, 0x02, 0x02, 0x02, 0x12, 0x0C } },
    { 'K', { 0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11 } }, { 'L', { 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F } },
    { 'M', { 0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11 } }, { 'N', { 0x11, 0x11, 0x19, 0x15, 0x13, 0x11, 0x11 } },
    { 'O', { 0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E } }, { 'P', { 0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10 } },
    { 'Q', { 0x0E, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0D } }, { 'R', { 0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11 } },
    { 'S', { 0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E } }, { 'T', { 0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04 } },
    { 'U', { 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E } }, { 'V', { 0x11, 0x11, 0x11, 0x11, 0x11, 0x0A, 0x04 } },
    { 'W', { 0x11, 0x11, 0x11, 0x15, 0x15, 0x15, 0x0A } }, { 'X', { 0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11 } },
    { 'Y', { 0x11, 0x11, 0x11, 0x0A, 0x04, 0x04, 0x04 } }, { 'Z', { 0x1F, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1F } },
};

static const uint8_t *glyph(char c) {
    if (c >= 'a' && c <= 'z') c = (char)(c - 32);
    for (size_t i = 0; i < sizeof font / sizeof font[0]; i++) if (font[i].c == c) return font[i].r;
    return font[0].r;
}

// Text with its top left at (x, y), u pixels per font dot (fractional is fine: both eyes then
// get the same layout in proportion to their size). Each character is 6 dots wide.
static void text(pic_img *p, double x, double y, double u, const char *t, int Y, int U, int V) {
    for (int i = 0; t[i]; i++) {
        const uint8_t *g = glyph(t[i]);
        for (int r = 0; r < 7; r++)
            for (int c = 0; c < 5; c++)
                if (g[r] & (0x10 >> c))
                    fill(p, rnd(x + (i * 6 + c) * u), rnd(y + r * u), rnd(x + (i * 6 + c + 1) * u), rnd(y + (r + 1) * u), Y, U, V);
    }
}

// ------------------------------------------------------------------ menu
void osd_menu(pic_img *p, const pic_set *s, int row) {
    static const char *const names[MENU_ROWS] = { "BRIGHTNESS", "CONTRAST", "SATURATION", "WHITE BALANCE", "BOOT TUNE", "FPS COUNTER", "3D SPLIT", "CAMERA FPS" };
    const int cols = 25, lines = MENU_ROWS + 1;
    double u = p->w / 340.0, bw = cols * 6 * u, bh = (lines * 10 + 3) * u;
    double bx = (p->w - bw) / 2, by = p->h * 0.86 - bh;
    dim(p, rnd(bx), rnd(by), rnd(bx + bw), rnd(by + bh));
    text(p, bx + 6 * u, by + 3 * u, u, "VIDEO DSP SETTINGS", 173, 67, 173);      // amber title
    for (int r = 0; r < MENU_ROWS; r++) {
        char val[16], line[40];
        if (r == 3) snprintf(val, sizeof val, "%s", pic_wb_name(s->wb));
        else if (r == MENU_TUNE_ROW) snprintf(val, sizeof val, "%s", pic_tune_name(s->tune));
        else if (r == MENU_FPS_ROW) snprintf(val, sizeof val, "%s", s->fps ? "ON" : "OFF");
        else if (r == MENU_SBS_ROW) snprintf(val, sizeof val, "%s", s->sbs ? "ON" : "OFF");
        else if (r == MENU_CAM_ROW) snprintf(val, sizeof val, "%s", s->cam ? "100" : "AUTO");
        else {
            int v = r == 0 ? s->bright : r == 1 ? s->contrast : s->sat;
            snprintf(val, sizeof val, v ? "%+d" : "0", v);
        }
        snprintf(line, sizeof line, "%c %-13s %7s", r == row ? '>' : ' ', names[r], val);
        int Y = r == row ? 235 : 150;
        text(p, bx + 6 * u, by + (3 + (r + 1) * 10) * u, u, line, Y, 128, 128);
    }
}

// ------------------------------------------------------------------ info line (top left)
// Blend toward (Y, U, V) by a256 / 256 in [x0,x1) x [y0,y1).
static void blend(pic_img *p, int x0, int y0, int x1, int y1, int Y, int U, int V, int a256) {
    if (!clip(p, &x0, &y0, &x1, &y1)) return;
    for (int j = y0; j < y1; j++) {
        uint8_t *r = p->y + (size_t)j * p->stride;
        for (int i = x0; i < x1; i++) r[i] = (uint8_t)(r[i] + (((Y - r[i]) * a256) >> 8));
    }
    for (int j = y0 / 2; j < (y1 + 1) / 2; j++) {
        uint8_t *c = p->uv + (size_t)j * p->stride;
        for (int i = x0 / 2; i < (x1 + 1) / 2; i++) {
            c[2 * i] = (uint8_t)(c[2 * i] + (((U - c[2 * i]) * a256) >> 8));
            c[2 * i + 1] = (uint8_t)(c[2 * i + 1] + (((V - c[2 * i + 1]) * a256) >> 8));
        }
    }
}

void osd_info(pic_img *p, const char *t, double alpha) {
    if (alpha <= 0) return;
    int a = alpha >= 1 ? 256 : (int)(alpha * 256);
    double u = p->w / 640.0, x = 8 * u, y = 8 * u;      // 3 px per font dot at 1920 wide: small, still sharp
    int n = (int)strlen(t);
    if (a >= 256) {
        // Fully shown (the FPS line): an opaque box and the text, writes only. In net mode -Z the
        // picture is the decoder's own uncached buffer, where reading back is slow.
        fill(p, rnd(x), rnd(y), rnd(x + (n * 6 + 5) * u), rnd(y + 13 * u), 16, 128, 128);
        text(p, x + 3 * u, y + 3 * u, u, t, 173, 67, 173);
        return;
    }
    // fading (the start-up line): box half dark like the menu, then the text in amber
    blend(p, rnd(x), rnd(y), rnd(x + (n * 6 + 5) * u), rnd(y + 13 * u), 16, 128, 128, a / 2);
    for (int i = 0; i < n; i++) {
        const uint8_t *g = glyph(t[i]);
        for (int r = 0; r < 7; r++)
            for (int c = 0; c < 5; c++)
                if (g[r] & (0x10 >> c))
                    blend(p, rnd(x + (3 + i * 6 + c) * u), rnd(y + (3 + r) * u), rnd(x + (3 + i * 6 + c + 1) * u),
                          rnd(y + (3 + r + 1) * u), 173, 67, 173, a);
    }
}

// ------------------------------------------------------------------ iris
// Span of the circle (cx, cy, rad) on row yc, in [*a, *b). Empty when *a >= *b.
static void span(double cx, double cy, double rad, double yc, int lim, int *a, int *b) {
    double d2 = rad * rad - (yc - cy) * (yc - cy);
    if (d2 <= 0) { *a = *b = 0; return; }
    double d = sqrt(d2);
    *a = rnd(cx - d); *b = rnd(cx + d);
    if (*a < 0) *a = 0;
    if (*b > lim) *b = lim;
}

void osd_iris(pic_img *p, double f) {
    if (f >= 1) return;
    if (f < 0) f = 0;
    double cx = p->w / 2.0, cy = p->h / 2.0, rad = f * sqrt(cx * cx + cy * cy), ring = p->w / 150.0;
    double rin = rad > ring ? rad - ring : 0;
    for (int j = 0; j < p->h; j++) {
        uint8_t *r = p->y + (size_t)j * p->stride;
        int a, b, ia, ib;
        span(cx, cy, rad, j + 0.5, p->w, &a, &b);
        span(cx, cy, rin, j + 0.5, p->w, &ia, &ib);
        if (a >= b) { memset(r, 16, (size_t)p->w); continue; }
        memset(r, 16, (size_t)a); memset(r + b, 16, (size_t)(p->w - b));
        if (ia >= ib) { ia = ib = (a + b) / 2; }
        memset(r + a, 173, (size_t)(ia - a)); memset(r + ib, 173, (size_t)(b - ib));      // amber rim
    }
    for (int j = 0; j < p->h / 2; j++) {
        uint8_t *c = p->uv + (size_t)j * p->stride;
        int a, b, ia, ib, w2 = p->w / 2;
        span(cx / 2, cy / 2, rad / 2, j + 0.5, w2, &a, &b);
        span(cx / 2, cy / 2, rin / 2, j + 0.5, w2, &ia, &ib);
        if (a >= b) a = b = w2;
        if (ia >= ib) { ia = ib = (a + b) / 2; }
        for (int i = 0; i < w2; i++) {
            if (i < a || i >= b) { c[2 * i] = 128; c[2 * i + 1] = 128; }
            else if (i < ia || i >= ib) { c[2 * i] = 67; c[2 * i + 1] = 173; }
        }
    }
}

// The waiting screen (hdmiin wait). OLED care (house rule: no static element that does not flip
// colours): the whole frame is dim, neutral, rolling scan lines so every pixel cycles, and the
// text drifts and the title cycles colour. No solid backing anywhere. This OVERWRITES the frame,
// so the caller draws the menu (if open) after it.
void osd_wait(pic_img *p, double t) {
    int w = p->w, h = p->h;
    for (int j = 0; j < h; j++) {                                   // scan lines, scrolling down ~90 px/s
        double s = 0.5 + 0.5 * sin((j + t * 90.0) * (M_PI / 8.0));
        memset(p->y + (size_t)j * p->stride, 18 + (int)(14 * s), (size_t)w);   // dim: Y 18..32
    }
    for (int j = 0; j < (h + 1) / 2; j++) memset(p->uv + (size_t)j * p->stride, 128, (size_t)w);  // neutral grey, no tint
    double u = w / 340.0, u1 = 2 * u;
    char l1[16]; int dots = (int)(t * 2) % 4;
    snprintf(l1, sizeof l1, "NO CAMERA%.*s%*s", dots, "...", 3 - dots, "");     // width fixed: no jitter
    static const char *const l2 = "PLUG IN A USB CAMERA OR CAPTURE CARD";
    static const char *const l3 = "UP / DOWN  SETTINGS";
    static const char *const l4 = "PRESS BACK 3 TIMES TO EXIT";
    double dx = 16 * u * cos(t * 0.53), dy = 11 * u * sin(t * 0.71);
    int U1 = 128 + (int)(70 * cos(t * 0.9)), V1 = 128 + (int)(70 * sin(t * 0.9));
    text(p, dx + (w - 12 * 6 * u1) / 2, dy + h * 0.26, u1, l1, 205, U1, V1);
    text(p, dx + (w - (double)strlen(l2) * 6 * u) / 2, dy + h * 0.42, u, l2, 215, 128, 128);
    text(p, dx + (w - (double)strlen(l3) * 6 * u) / 2, dy + h * 0.52, u, l3, 175, 128, 128);
    text(p, dx + (w - (double)strlen(l4) * 6 * u) / 2, dy + h * 0.60, u, l4, 175, 128, 128);
}

// ------------------------------------------------------------------ splash
// A four-armed sparkle of size rad at (x, y), brightness 0..1.
static void star(pic_img *p, double x, double y, double rad, double inten) {
    int add = (int)(255 * inten), th = rnd(rad * 0.07) > 1 ? rnd(rad * 0.07) : 1;
    for (int k = 1; k <= 4; k++) {
        double l = rad * k / 4.0;
        int a = add / (k + 1);
        glow(p, rnd(x - l), rnd(y) - th, rnd(x + l), rnd(y) + th, a);
        glow(p, rnd(x) - th, rnd(y - l), rnd(x) + th, rnd(y + l), a);
    }
    int core = rnd(rad * 0.18);
    glow(p, rnd(x) - core, rnd(y) - core, rnd(x) + core, rnd(y) + core, add);
}

// ------------------------------------------------------------------ stroke font (the splash's second line)
// Bold slanted line letters, a deliberate contrast to the dot font. Each glyph is up to 3
// polylines on a 4 x 6 grid (y down); a point with x < 0 ends a polyline. Only the letters
// the splash uses.
typedef struct { char c; float pt[14][2]; } sglyph;
static const sglyph sfont[] = {
    { 'H', { { 0, 0 }, { 0, 6 }, { -1, 0 }, { 4, 0 }, { 4, 6 }, { -1, 0 }, { 0, 3 }, { 4, 3 }, { -2, 0 } } },
    { 'A', { { 0, 6 }, { 2, 0 }, { 4, 6 }, { -1, 0 }, { 0.83f, 3.5f }, { 3.17f, 3.5f }, { -2, 0 } } },
    { 'C', { { 4, 0.6f }, { 3, 0 }, { 1, 0 }, { 0, 1 }, { 0, 5 }, { 1, 6 }, { 3, 6 }, { 4, 5.4f }, { -2, 0 } } },
    { 'K', { { 0, 0 }, { 0, 6 }, { -1, 0 }, { 4, 0 }, { 0, 3.5f }, { -1, 0 }, { 1.2f, 2.45f }, { 4, 6 }, { -2, 0 } } },
    { 'E', { { 4, 0 }, { 0, 0 }, { 0, 6 }, { 4, 6 }, { -1, 0 }, { 0, 3 }, { 3, 3 }, { -2, 0 } } },
    { 'V', { { 0, 0 }, { 2, 6 }, { 4, 0 }, { -2, 0 } } },
    { 'R', { { 0, 6 }, { 0, 0 }, { 3, 0 }, { 4, 1 }, { 4, 2 }, { 3, 3 }, { 0, 3 }, { -1, 0 }, { 2, 3 }, { 4, 6 }, { -2, 0 } } },
    { 'Y', { { 0, 0 }, { 2, 3 }, { 4, 0 }, { -1, 0 }, { 2, 3 }, { 2, 6 }, { -2, 0 } } },
    { 'T', { { 0, 0 }, { 4, 0 }, { -1, 0 }, { 2, 0 }, { 2, 6 }, { -2, 0 } } },
    { 'I', { { 1, 0 }, { 3, 0 }, { -1, 0 }, { 2, 0 }, { 2, 6 }, { -1, 0 }, { 1, 6 }, { 3, 6 }, { -2, 0 } } },
    { 'N', { { 0, 6 }, { 0, 0 }, { 4, 6 }, { 4, 0 }, { -2, 0 } } },
    { 'G', { { 4, 1 }, { 3, 0 }, { 1, 0 }, { 0, 1 }, { 0, 5 }, { 1, 6 }, { 3, 6 }, { 4, 5 }, { 4, 3 }, { 2.5f, 3 }, { -2, 0 } } },
};
#define SADV 6.0      // grid units from one letter to the next
#define SSPACE 4.0    // a space
#define SSLANT 0.22   // italic: x shift per grid unit of height

static double stroke_width(const char *t) {
    double w = 0;
    for (int i = 0; t[i]; i++) w += t[i] == ' ' ? SSPACE : SADV;
    return w - (SADV - 4) + 6 * SSLANT;
}

// A line of thickness th from (x0,y0) to (x1,y1) with round ends, stamped as discs so thick
// diagonals stay smooth.
static void line(pic_img *p, double x0, double y0, double x1, double y1, double th, int Y, int U, int V) {
    double dx = x1 - x0, dy = y1 - y0, len = sqrt(dx * dx + dy * dy), r = th / 2;
    int n = (int)(len / (th * 0.2)) + 1;
    for (int i = 0; i <= n; i++) {
        double x = x0 + dx * i / n, y = y0 + dy * i / n;
        for (int j = -(int)r; j <= (int)r; j++) {
            double h = sqrt(r * r - (double)j * j);
            fill(p, rnd(x - h), rnd(y) + j, rnd(x + h), rnd(y) + j + 1, Y, U, V);
        }
    }
}

// Text with its top left at (x, y), g pixels per grid unit; only the first nshow letters.
static void stroke_text(pic_img *p, double x, double y, double g, const char *t, int nshow, int Y, int U, int V) {
    double th = g > 2 ? g : 2;                                   // bold: a full grid unit
    for (int i = 0; t[i] && i < nshow; i++) {
        if (t[i] == ' ') { x += SSPACE * g; continue; }
        const sglyph *s = NULL;
        for (size_t k = 0; k < sizeof sfont / sizeof sfont[0]; k++) if (sfont[k].c == t[i]) s = &sfont[k];
        if (s)
            for (int k = 0; s->pt[k][0] > -2 && k + 1 < 14; k++) {
                const float *a = s->pt[k], *b = s->pt[k + 1];
                if (a[0] < 0 || b[0] < 0) continue;
                line(p, x + (a[0] + (6 - a[1]) * SSLANT) * g, y + a[1] * g,
                        x + (b[0] + (6 - b[1]) * SSLANT) * g, y + b[1] * g, th, Y, U, V);
            }
        x += SADV * g;
    }
}

// "CYBERDECK CAFE" in amber dots, a white shimmer band running through it, a sparkle shooting
// across, "HACK EVERYTHING" typed out underneath in bold slanted amber letters, then all of it
// collapses into a flare at the centre, where the feed opens (osd_iris).
void osd_splash(pic_img *p, double t) {
    static const char *const msg = "CYBERDECK CAFE", *const sub = "HACK EVERYTHING";
    for (int j = 0; j < p->h; j++) memset(p->y + (size_t)j * p->stride, 16, (size_t)p->w);
    for (int j = 0; j < p->h / 2; j++) memset(p->uv + (size_t)j * p->stride, 128, (size_t)p->w);
    double W = p->w, H = p->h, cx = W / 2, cy0 = H / 2;
    int n = (int)strlen(msg);
    double tw = n * 6 - 1, u = 0.72 * W / tw;
    double k = 1, a = t < 0.25 ? t / 0.25 : 1;
    if (t > SPLASH_S - 0.4) { double q = (t - (SPLASH_S - 0.4)) / 0.4; if (q > 1) q = 1; k = 1 - q * q; }
    // Second line: typed out from 0.3 s to 0.75 s, centred under the title, collapsing with it.
    double sw = stroke_width(sub), g = 0.40 * W / sw * k;
    int ns = (int)strlen(sub), shown = t < 0.3 ? 0 : (int)((t - 0.3) / 0.45 * ns) + 1;
    if (shown > 0 && k > 0.01)
        stroke_text(p, cx - sw * g / 2, cy0 + 3.0 * u * k, g, sub, shown, 173, 67, 173);   // title amber
    double cy = cy0 - 3.0 * u * k;                               // the title sits above centre
    double sweep = fmod(t / 0.6, 1.0) * (tw + 20) - 10;          // shimmer band, in font dots
    double dot = u * k * 0.86;                                   // small gaps: an LED-sign look
    for (int i = 0; i < n && k > 0.01; i++) {
        const uint8_t *g = glyph(msg[i]);
        double wave = 0.35 * sin(t * 7 + i * 0.7);
        for (int r = 0; r < 7; r++)
            for (int c = 0; c < 5; c++) {
                if (!(g[r] & (0x10 >> c))) continue;
                double ux = i * 6 + c, uy = r + wave, d = fabs(ux + 0.6 * uy - sweep), sh = d < 4 ? 1 - d / 4 : 0;
                double Y = 173 + (235 - 173) * sh, U = 67 + (128 - 67) * sh, V = 173 + (128 - 173) * sh;
                Y = 16 + (Y - 16) * a; U = 128 + (U - 128) * a; V = 128 + (V - 128) * a;
                double px = cx + (ux - tw / 2) * u * k, py = cy + (uy - 3.5) * u * k;
                fill(p, rnd(px), rnd(py), rnd(px + dot), rnd(py + dot), (int)Y, (int)U, (int)V);
            }
    }
    double sr = W / 40;
    if (t >= 0.25 && t <= 0.95) {                                // the sparkle shoots across, with a tail
        for (int j = 6; j >= 0; j--) {
            double q = (t - 0.25) / 0.7 - j * 0.025;
            if (q < 0) continue;
            double sx = -0.05 * W + q * 1.1 * W, sy = cy + 0.12 * H - 0.3 * H * sin(q * M_PI);
            star(p, sx, sy, sr * (1 - j * 0.12), 1 - j * 0.14);
        }
    }
    if (t > SPLASH_S - 0.4) {                                    // collapse into a flare
        double q = (t - (SPLASH_S - 0.4)) / 0.4; if (q > 1) q = 1;
        star(p, cx, cy, sr * (0.5 + 1.5 * q), 1);
    }
}

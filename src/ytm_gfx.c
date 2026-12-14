#include "ytm_gfx.h"
#include "liby1.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <math.h>

#define STB_TRUETYPE_IMPLEMENTATION
#include "stb_truetype.h"

#define STBI_NO_SIMD
#define STBI_ONLY_JPEG
#define STBI_ONLY_PNG
#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"

#define NANOSVG_IMPLEMENTATION
#include "nanosvg.h"

#define NANOSVGRAST_IMPLEMENTATION
#include "nanosvgrast.h"

static uint32_t fb[UI_W * UI_H];
static char g_data_dir[256] = "/mnt/sdcard/.ytm";
static int g_cx0 = 0, g_cy0 = 0, g_cx1 = UI_W, g_cy1 = UI_H;

static bool     g_marquee_active = false;
static bool     g_marquee_overflowed = false;
static uint64_t g_marquee_reset_ms = 0;

static uint64_t ytm_gfx_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

void gfx_marquee_begin_frame(void) { g_marquee_overflowed = false; g_marquee_active = false; }
void gfx_marquee_reset(void)       { g_marquee_reset_ms = ytm_gfx_now_ms(); }
void gfx_set_marquee_active(bool a){ g_marquee_active = a; }
bool gfx_marquee_needs_redraw(void){ return g_marquee_overflowed; }

void gfx_set_clip(int x0, int y0, int x1, int y1)
{
    g_cx0 = x0 < 0 ? 0 : x0;
    g_cy0 = y0 < 0 ? 0 : y0;
    g_cx1 = x1 > UI_W ? UI_W : x1;
    g_cy1 = y1 > UI_H ? UI_H : y1;
}

void gfx_reset_clip(void)
{
    g_cx0 = 0; g_cy0 = 0; g_cx1 = UI_W; g_cy1 = UI_H;
}

static inline void blend_px(int x, int y, uint32_t color, uint8_t alpha)
{
    if (x < g_cx0 || x >= g_cx1 || y < g_cy0 || y >= g_cy1 || alpha == 0)
        return;
    uint8_t ca = (uint8_t)(color >> 24);
    uint32_t a = ((uint32_t)alpha * (uint32_t)ca) / 255U;
    if (a == 0) return;
    uint32_t *dst = &fb[y * UI_W + x];
    if (a >= 255U) {
        *dst = 0xFF000000U | (color & 0x00FFFFFFU);
        return;
    }
    uint32_t d = *dst;
    uint32_t inv = 255U - a;
    uint32_t r = (((color >> 16) & 0xFF) * a + ((d >> 16) & 0xFF) * inv) / 255U;
    uint32_t g = (((color >> 8)  & 0xFF) * a + ((d >> 8)  & 0xFF) * inv) / 255U;
    uint32_t b = ((color & 0xFF)         * a + (d & 0xFF)         * inv) / 255U;
    *dst = 0xFF000000U | (r << 16) | (g << 8) | b;
}

/* =========================================================================
 * Fonts (Roboto Primary + Wanted Sans Korean Fallback)
 * ========================================================================= */
struct font_slot {
    unsigned char *data;
    stbtt_fontinfo info;
    bool           loaded;
};
static struct font_slot g_roboto[3];
static struct font_slot g_ko_fallback[2];

#define GLYPH_CACHE_BITS 11
#define GLYPH_CACHE_SIZE (1 << GLYPH_CACHE_BITS)
#define GLYPH_CACHE_MASK (GLYPH_CACHE_SIZE - 1)

struct glyph_ent {
    uint32_t cp;
    uint16_t sz10;
    uint8_t  weight;
    bool     valid;
    int      w, h, xoff, yoff, adv;
    uint8_t *alpha;
};
static struct glyph_ent g_glyphs[GLYPH_CACHE_SIZE];

static unsigned char *read_file_all(const char *path, size_t *out_sz)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    if (sz <= 0 || sz > 16 * 1024 * 1024) { fclose(f); return NULL; }
    rewind(f);
    unsigned char *buf = (unsigned char *)malloc((size_t)sz + 1);
    if (!buf) { fclose(f); return NULL; }
    size_t nr = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    buf[nr] = 0;
    if (out_sz) *out_sz = nr;
    return buf;
}

static bool load_font_file(struct font_slot *slot, const char *path)
{
    unsigned char *data = read_file_all(path, NULL);
    if (!data) return false;
    if (!stbtt_InitFont(&slot->info, data, stbtt_GetFontOffsetForIndex(data, 0))) {
        free(data);
        return false;
    }
    slot->data = data;
    slot->loaded = true;
    return true;
}

/* =========================================================================
 * SVG Icon Cache
 * ========================================================================= */
#define ICON_CACHE_MAX 64
struct icon_ent {
    char     name[48];
    int      size;
    bool     valid;
    uint8_t *alpha;
};
static struct icon_ent g_icons[ICON_CACHE_MAX];
static int g_icon_next = 0;
static NSVGrasterizer *g_rast = NULL;

/* =========================================================================
 * Cover Art Cache (LRU)
 * ========================================================================= */
#define ART_CACHE_MAX 48
struct art_ent {
    char      path[256];
    int       w, h;
    uint32_t  tint;
    uint32_t *argb;
    bool      valid;
};
static struct art_ent g_art[ART_CACHE_MAX];
static int g_art_next = 0;

bool gfx_init(const char *data_dir)
{
    if (data_dir && data_dir[0])
        snprintf(g_data_dir, sizeof(g_data_dir), "%s", data_dir);

    g_rast = nsvgCreateRasterizer();

    char p[320];
    snprintf(p, sizeof(p), "%s/fonts/Roboto-Regular.ttf", g_data_dir);
    load_font_file(&g_roboto[0], p);
    snprintf(p, sizeof(p), "%s/fonts/Roboto-Medium.ttf", g_data_dir);
    if (!load_font_file(&g_roboto[1], p)) g_roboto[1] = g_roboto[0];
    snprintf(p, sizeof(p), "%s/fonts/Roboto-Bold.ttf", g_data_dir);
    if (!load_font_file(&g_roboto[2], p)) g_roboto[2] = g_roboto[1];

    /* Korean fallback (Wanted Sans) */
    const char *ko_reg[] = { "WantedSans-Regular.ttf", NULL };
    const char *ko_bld[] = { "WantedSans-SemiBold.ttf", "WantedSans-Bold.ttf", "WantedSans-Regular.ttf", NULL };
    for (int i = 0; ko_reg[i]; i++) {
        snprintf(p, sizeof(p), "%s/fonts/%s", g_data_dir, ko_reg[i]);
        if (load_font_file(&g_ko_fallback[0], p)) break;
    }
    for (int i = 0; ko_bld[i]; i++) {
        snprintf(p, sizeof(p), "%s/fonts/%s", g_data_dir, ko_bld[i]);
        if (load_font_file(&g_ko_fallback[1], p)) break;
    }
    if (!g_ko_fallback[1].loaded) g_ko_fallback[1] = g_ko_fallback[0];
    return g_roboto[0].loaded || g_ko_fallback[0].loaded;
}

void gfx_shutdown(void)
{
    for (int i = 0; i < GLYPH_CACHE_SIZE; i++) {
        free(g_glyphs[i].alpha);
        g_glyphs[i].alpha = NULL;
        g_glyphs[i].valid = false;
    }
    for (int i = 0; i < ICON_CACHE_MAX; i++) {
        free(g_icons[i].alpha);
        g_icons[i].alpha = NULL;
        g_icons[i].valid = false;
    }
    for (int i = 0; i < ART_CACHE_MAX; i++) {
        free(g_art[i].argb);
        g_art[i].argb = NULL;
        g_art[i].valid = false;
    }
    if (g_rast) { nsvgDeleteRasterizer(g_rast); g_rast = NULL; }
}

void gfx_present(void)
{
    y1_fb_present_xrgb8888(fb);
}

void gfx_clear(uint32_t color)
{
    uint32_t c = 0xFF000000U | (color & 0x00FFFFFFU);
    for (int i = 0; i < UI_W * UI_H; i++)
        fb[i] = c;
}

static inline void fill_span_fast(int py, int x0, int x1, uint32_t color)
{
    if (py < g_cy0 || py >= g_cy1) return;
    if (x0 < g_cx0) x0 = g_cx0;
    if (x1 > g_cx1) x1 = g_cx1;
    if (x0 >= x1) return;
    uint32_t a = (color >> 24) & 0xFFU;
    if (a == 0) return;
    uint32_t *row = fb + py * UI_W;
    if (a == 255) {
        for (int px = x0; px < x1; px++) row[px] = color;
        return;
    }
    uint32_t ia = 256U - a;
    uint32_t sr = ((color >> 16) & 0xFFU) * a;
    uint32_t sg = ((color >> 8)  & 0xFFU) * a;
    uint32_t sb = (color & 0xFFU) * a;
    for (int px = x0; px < x1; px++) {
        uint32_t d = row[px];
        uint32_t dr = (sr + ((d >> 16) & 0xFFU) * ia) >> 8;
        uint32_t dg = (sg + ((d >> 8)  & 0xFFU) * ia) >> 8;
        uint32_t db = (sb + (d & 0xFFU) * ia) >> 8;
        row[px] = 0xFF000000U | (dr << 16) | (dg << 8) | db;
    }
}

void gfx_fill_rect(int x, int y, int w, int h, uint32_t color)
{
    int x0 = x < g_cx0 ? g_cx0 : x;
    int y0 = y < g_cy0 ? g_cy0 : y;
    int x1 = (x + w) > g_cx1 ? g_cx1 : (x + w);
    int y1 = (y + h) > g_cy1 ? g_cy1 : (y + h);
    if (x0 >= x1 || y0 >= y1) return;
    for (int py = y0; py < y1; py++)
        fill_span_fast(py, x0, x1, color);
}

void gfx_fill_vgradient(int x, int y, int w, int h, uint32_t top_argb, uint32_t bot_argb)
{
    if (h <= 0 || w <= 0) return;
    int a0 = (top_argb >> 24) & 0xFF, r0 = (top_argb >> 16) & 0xFF, g0 = (top_argb >> 8) & 0xFF, b0 = top_argb & 0xFF;
    int a1 = (bot_argb >> 24) & 0xFF, r1 = (bot_argb >> 16) & 0xFF, g1 = (bot_argb >> 8) & 0xFF, b1 = bot_argb & 0xFF;
    int x0 = x < g_cx0 ? g_cx0 : x;
    int x1 = (x + w) > g_cx1 ? g_cx1 : (x + w);
    if (x0 >= x1) return;
    int denom = (h > 1) ? (h - 1) : 1;
    int row0 = (y < g_cy0) ? (g_cy0 - y) : 0;
    int row1 = (y + h > g_cy1) ? (g_cy1 - y) : h;
    for (int row = row0; row < row1; row++) {
        uint32_t a = (uint32_t)(a0 + ((a1 - a0) * row) / denom);
        if (a == 0) continue;
        uint32_t r = (uint32_t)(r0 + ((r1 - r0) * row) / denom);
        uint32_t g = (uint32_t)(g0 + ((g1 - g0) * row) / denom);
        uint32_t b = (uint32_t)(b0 + ((b1 - b0) * row) / denom);
        uint32_t col = (a << 24) | (r << 16) | (g << 8) | b;
        fill_span_fast(y + row, x0, x1, col);
    }
}

static inline float sd_rrect(float px, float py, float hw, float hh, float r)
{
    float qx = fabsf(px) - hw + r;
    float qy = fabsf(py) - hh + r;
    float mx = qx > 0.0f ? qx : 0.0f;
    float my = qy > 0.0f ? qy : 0.0f;
    float mn = qx > qy ? qx : qy;
    return sqrtf(mx * mx + my * my) + (mn < 0.0f ? mn : 0.0f) - r;
}

void gfx_fill_round_rect(int x, int y, int w, int h, int r, uint32_t color)
{
    if (w <= 0 || h <= 0) return;
    if (r <= 0) { gfx_fill_rect(x, y, w, h, color); return; }
    if (r * 2 > w) r = w / 2;
    if (r * 2 > h) r = h / 2;
    if (((color >> 24) & 0xFFU) == 0) return;

    /* Fast interior band (zero sqrtf calls!) */
    int mid_y0 = y + r;
    int mid_y1 = y + h - r;
    if (mid_y0 < mid_y1)
        gfx_fill_rect(x, mid_y0, w, mid_y1 - mid_y0, color);

    /* Top & bottom bands: fast center span + AA only on the 4 tiny r*r corners */
    float rf = (float)r;
    float cx_l = (float)(x + r);
    float cx_r = (float)(x + w - r);
    float cy_t = (float)(y + r);
    float cy_b = (float)(y + h - r);

    for (int row = 0; row < r; row++) {
        int py_t = y + row;
        int py_b = y + h - 1 - row;
        /* Center horizontal strip between corners */
        fill_span_fast(py_t, x + r, x + w - r, color);
        if (py_b != py_t)
            fill_span_fast(py_b, x + r, x + w - r, color);

        float dy_t = (py_t + 0.5f) - cy_t;
        float dy_b = (py_b + 0.5f) - cy_b;
        for (int col = 0; col < r; col++) {
            int px_l = x + col;
            int px_r = x + w - 1 - col;
            float dx_l = (px_l + 0.5f) - cx_l;
            float dx_r = (px_r + 0.5f) - cx_r;
            float dt = sqrtf(dx_l * dx_l + dy_t * dy_t) - rf;
            if (dt <= -0.5f) {
                blend_px(px_l, py_t, color, 255);
                if (px_r != px_l) blend_px(px_r, py_t, color, 255);
            } else if (dt < 0.5f) {
                uint8_t aa = (uint8_t)((0.5f - dt) * 255.0f);
                blend_px(px_l, py_t, color, aa);
                if (px_r != px_l) blend_px(px_r, py_t, color, aa);
            }
            if (py_b != py_t) {
                float db = sqrtf(dx_r * dx_r + dy_b * dy_b) - rf;
                if (db <= -0.5f) {
                    blend_px(px_l, py_b, color, 255);
                    if (px_r != px_l) blend_px(px_r, py_b, color, 255);
                } else if (db < 0.5f) {
                    uint8_t aa = (uint8_t)((0.5f - db) * 255.0f);
                    blend_px(px_l, py_b, color, aa);
                    if (px_r != px_l) blend_px(px_r, py_b, color, aa);
                }
            }
        }
    }
}

void gfx_stroke_round_rect(int x, int y, int w, int h, int r, int thickness, uint32_t color)
{
    if (w <= 0 || h <= 0 || thickness <= 0) return;
    if (r * 2 > w) r = w / 2;
    if (r * 2 > h) r = h / 2;
    if (r <= 1) {
        gfx_fill_rect(x, y, w, thickness, color);
        gfx_fill_rect(x, y + h - thickness, w, thickness, color);
        gfx_fill_rect(x, y + thickness, thickness, h - 2 * thickness, color);
        gfx_fill_rect(x + w - thickness, y + thickness, thickness, h - 2 * thickness, color);
        return;
    }

    int pad = r + thickness;
    if (pad * 2 > w) pad = w / 2;
    if (pad * 2 > h) pad = h / 2;

    /* 4 straight border edges (zero sqrtf calls, zero work on interior!) */
    if (w > 2 * pad) {
        gfx_fill_rect(x + pad, y, w - 2 * pad, thickness, color);
        gfx_fill_rect(x + pad, y + h - thickness, w - 2 * pad, thickness, color);
    }
    if (h > 2 * pad) {
        gfx_fill_rect(x, y + pad, thickness, h - 2 * pad, color);
        gfx_fill_rect(x + w - thickness, y + pad, thickness, h - 2 * pad, color);
    }

    /* AA corner arcs only inside the 4 tiny pad*pad corner boxes */
    float cx = x + w * 0.5f, cy = y + h * 0.5f;
    float hw = w * 0.5f, hh = h * 0.5f;
    float rf = (float)r, th = (float)thickness;
    int boxes[4][4] = {
        { x - 1,         y - 1,         x + pad,     y + pad     },
        { x + w - pad,   y - 1,         x + w + 1,   y + pad     },
        { x - 1,         y + h - pad,   x + pad,     y + h + 1   },
        { x + w - pad,   y + h - pad,   x + w + 1,   y + h + 1   },
    };
    for (int b = 0; b < 4; b++) {
        int bx0 = boxes[b][0] < g_cx0 ? g_cx0 : boxes[b][0];
        int by0 = boxes[b][1] < g_cy0 ? g_cy0 : boxes[b][1];
        int bx1 = boxes[b][2] > g_cx1 ? g_cx1 : boxes[b][2];
        int by1 = boxes[b][3] > g_cy1 ? g_cy1 : boxes[b][3];
        for (int py = by0; py < by1; py++) {
            float dy = (py + 0.5f) - cy;
            for (int px = bx0; px < bx1; px++) {
                float d = sd_rrect((px + 0.5f) - cx, dy, hw, hh, rf);
                if (d <= 0.5f && d >= -(th + 0.5f)) {
                    float a_out = d < -0.5f ? 1.0f : (0.5f - d);
                    float a_in  = d > -(th - 0.5f) ? 1.0f : (d + th + 0.5f);
                    float a = a_out < a_in ? a_out : a_in;
                    if (a > 0.0f) blend_px(px, py, color, (uint8_t)(a * 255.0f));
                }
            }
        }
    }
}

void gfx_fill_circle(int cx, int cy, int r, uint32_t color)
{
    gfx_fill_round_rect(cx - r, cy - r, r * 2, r * 2, r, color);
}

void gfx_fill_triangle_right(int cx, int cy, int size, uint32_t color)
{
    int half_h = size / 2;
    int x0 = cx - size / 3;
    int x1 = cx + (size * 2) / 3;
    if (x1 <= x0) return;
    for (int py = cy - half_h; py <= cy + half_h; py++) {
        float frac = 1.0f - fabsf((float)(py - cy)) / (float)(half_h > 0 ? half_h : 1);
        int rx = x0 + (int)roundf(frac * (float)(x1 - x0));
        for (int px = x0; px <= rx; px++)
            blend_px(px, py, color, 255);
    }
}

void gfx_draw_ytm_logo(int x, int y, int size_px)
{
    static uint8_t *s_logo_rgba = NULL;
    static int s_logo_sz = 0;

    if (!g_rast || size_px <= 0) return;
    if (!s_logo_rgba || s_logo_sz != size_px) {
        char p[320];
        snprintf(p, sizeof(p), "%s/icons/ytm_logo.svg", g_data_dir);
        unsigned char *svg = read_file_all(p, NULL);
        if (svg) {
            NSVGimage *img = nsvgParse((char *)svg, "px", 96.0f);
            free(svg);
            if (img && img->width > 0.0f) {
                uint8_t *rgba = (uint8_t *)malloc((size_t)size_px * (size_t)size_px * 4);
                if (rgba) {
                    nsvgRasterize(g_rast, img, 0.0f, 0.0f, (float)size_px / img->width,
                                  rgba, size_px, size_px, size_px * 4);
                    free(s_logo_rgba);
                    s_logo_rgba = rgba;
                    s_logo_sz = size_px;
                }
            }
            if (img) nsvgDelete(img);
        }
    }

    if (s_logo_rgba && s_logo_sz == size_px) {
        for (int r = 0; r < size_px; r++) {
            int dy = y + r;
            if (dy < g_cy0 || dy >= g_cy1) continue;
            const uint8_t *row = s_logo_rgba + (size_t)r * (size_t)size_px * 4;
            for (int c = 0; c < size_px; c++) {
                uint8_t a = row[c * 4 + 3];
                if (!a) continue;
                uint32_t col = 0xFF000000U |
                               ((uint32_t)row[c * 4 + 0] << 16) |
                               ((uint32_t)row[c * 4 + 1] << 8)  |
                               ((uint32_t)row[c * 4 + 2]);
                blend_px(x + c, dy, col, a);
            }
        }
        return;
    }

    /* Fallback if ytm_logo.svg is missing */
    int r = size_px / 2;
    int cx = x + r, cy = y + r;
    gfx_fill_circle(cx, cy, r, YTM_RED);
    int ir = (r * 52) / 100;
    gfx_stroke_round_rect(cx - ir, cy - ir, ir * 2, ir * 2, ir, 1, YTM_WHITE);
    gfx_fill_triangle_right(cx, cy, (size_px * 38) / 100, YTM_WHITE);
}

void gfx_draw_explicit_badge(int x, int y, uint32_t bg, uint32_t fg)
{
    gfx_fill_round_rect(x, y, 15, 15, 3, bg);
    gfx_draw_text(x + 4, y + 1, "E", 12.5f, YTM_FONT_BOLD, fg);
}

/* =========================================================================
 * UTF-8 + Text Rendering (Roboto + Korean fallback)
 * ========================================================================= */
static uint32_t next_utf8(const char **p)
{
    const unsigned char *s = (const unsigned char *)*p;
    if (!*s) return 0;
    uint32_t cp = 0;
    if (s[0] < 0x80) { cp = s[0]; *p += 1; }
    else if ((s[0] & 0xE0) == 0xC0 && s[1]) {
        cp = ((s[0] & 0x1F) << 6) | (s[1] & 0x3F); *p += 2;
    } else if ((s[0] & 0xF0) == 0xE0 && s[1] && s[2]) {
        cp = ((s[0] & 0x0F) << 12) | ((s[1] & 0x3F) << 6) | (s[2] & 0x3F); *p += 3;
    } else if ((s[0] & 0xF8) == 0xF0 && s[1] && s[2] && s[3]) {
        cp = ((s[0] & 0x07) << 18) | ((s[1] & 0x3F) << 12) | ((s[2] & 0x3F) << 6) | (s[3] & 0x3F); *p += 4;
    } else { cp = '?'; *p += 1; }
    return cp;
}

static const struct glyph_ent *get_glyph(uint32_t cp, float size_px, enum ytm_font_weight w)
{
    uint16_t sz10 = (uint16_t)roundf(size_px * 10.0f);
    uint32_t h = (cp * 2654435761U) ^ ((uint32_t)sz10 * 40503U) ^ ((uint32_t)w * 97U);
    struct glyph_ent *e = &g_glyphs[h & GLYPH_CACHE_MASK];
    if (e->valid && e->cp == cp && e->sz10 == sz10 && e->weight == (uint8_t)w)
        return e;

    struct font_slot *fs = &g_roboto[w <= YTM_FONT_BOLD ? w : YTM_FONT_REGULAR];
    int gi = fs->loaded ? stbtt_FindGlyphIndex(&fs->info, (int)cp) : 0;
    if (gi == 0) {
        struct font_slot *fb_ko = &g_ko_fallback[w >= YTM_FONT_MEDIUM ? 1 : 0];
        if (fb_ko->loaded) {
            gi = stbtt_FindGlyphIndex(&fb_ko->info, (int)cp);
            if (gi != 0) fs = fb_ko;
        }
    }
    if (!fs->loaded) return NULL;

    free(e->alpha);
    e->alpha = NULL;
    e->valid = false;

    float scale = stbtt_ScaleForPixelHeight(&fs->info, size_px);
    int adv = 0, lsb = 0;
    stbtt_GetGlyphHMetrics(&fs->info, gi, &adv, &lsb);
    int gw = 0, gh = 0, xoff = 0, yoff = 0;
    uint8_t *bmp = stbtt_GetGlyphBitmap(&fs->info, scale, scale, gi, &gw, &gh, &xoff, &yoff);

    e->cp = cp;
    e->sz10 = sz10;
    e->weight = (uint8_t)w;
    e->w = gw;
    e->h = gh;
    e->xoff = xoff;
    e->yoff = yoff;
    e->adv = (int)roundf((float)adv * scale);
    e->alpha = bmp;
    e->valid = true;
    return e;
}

int gfx_text_width(const char *utf8, float size_px, enum ytm_font_weight w)
{
    if (!utf8) return 0;
    size_px *= y1_a11y_font_scale();
    int x = 0;
    const char *p = utf8;
    while (*p) {
        uint32_t cp = next_utf8(&p);
        const struct glyph_ent *g = get_glyph(cp, size_px, w);
        if (g) x += g->adv;
    }
    return x;
}

void gfx_draw_text(int x, int y, const char *utf8, float size_px,
                   enum ytm_font_weight w, uint32_t color)
{
    if (!utf8 || !*utf8) return;
    size_px *= y1_a11y_font_scale();
    int hc = y1_a11y_high_contrast_mode();
    if (hc == Y1_HC_AMBER) color = 0xFFFFB000U;
    else if (hc != Y1_HC_OFF && (color == YTM_TEXT_DIM || color == YTM_TEXT_MUTED)) color = YTM_WHITE;
    int baseline = y + (int)roundf(size_px * 0.82f);
    int pen = x;
    const char *p = utf8;
    while (*p) {
        uint32_t cp = next_utf8(&p);
        const struct glyph_ent *g = get_glyph(cp, size_px, w);
        if (!g) continue;
        if (g->alpha && g->w > 0 && g->h > 0) {
            int gx = pen + g->xoff;
            int gy = baseline + g->yoff;
            for (int r = 0; r < g->h; r++) {
                int dy = gy + r;
                if (dy < g_cy0 || dy >= g_cy1) continue;
                const uint8_t *row = g->alpha + r * g->w;
                for (int c = 0; c < g->w; c++) {
                    if (row[c]) blend_px(gx + c, dy, color, row[c]);
                }
            }
        }
        pen += g->adv;
    }
}

void gfx_draw_text_ellipsize(int x, int y, int max_w, const char *utf8, float size_px,
                             enum ytm_font_weight w, uint32_t color)
{
    if (!utf8 || !*utf8 || max_w <= 0) return;
    if (y1_a11y_high_contrast() && (color == YTM_TEXT_DIM || color == YTM_TEXT_MUTED))
        color = YTM_WHITE;
    int full_w = gfx_text_width(utf8, size_px, w);
    if (full_w <= max_w) {
        gfx_draw_text(x, y, utf8, size_px, w, color);
        if (g_marquee_active && y1_a11y_button_shapes())
            gfx_fill_rect(x, y + (int)size_px + 2, full_w, 2, color);
        return;
    }
    if (g_marquee_active) {
        g_marquee_overflowed = true;
        int overflow = full_w - max_w + 4;
        uint64_t elapsed = ytm_gfx_now_ms() - g_marquee_reset_ms;
        int scroll_px = 0;
        if (y1_a11y_reduce_motion()) {
            scroll_px = ((elapsed / 1800ULL) % 2ULL) ? overflow : 0;
        } else {
            int spd = y1_a11y_marquee_speed_px();
            uint64_t hold_ms = 550ULL;
            uint64_t pan_ms  = ((uint64_t)overflow * 1000ULL) / (uint64_t)spd;
            if (pan_ms < 350ULL) pan_ms = 350ULL;
            uint64_t cycle = hold_ms + pan_ms + hold_ms + pan_ms;
            uint64_t pos = elapsed % cycle;
            if (pos <= hold_ms) scroll_px = 0;
            else if (pos < hold_ms + pan_ms) scroll_px = (int)(((pos - hold_ms) * (uint64_t)overflow) / pan_ms);
            else if (pos <= hold_ms + pan_ms + hold_ms) scroll_px = overflow;
            else scroll_px = overflow - (int)(((pos - (hold_ms + pan_ms + hold_ms)) * (uint64_t)overflow) / pan_ms);
        }
        int px0 = g_cx0, px1 = g_cx1;
        int nx0 = x < px0 ? px0 : x;
        int nx1 = (x + max_w) > px1 ? px1 : (x + max_w);
        if (nx1 > nx0) {
            g_cx0 = nx0;
            g_cx1 = nx1;
            gfx_draw_text(x - scroll_px, y, utf8, size_px, w, color);
            if (y1_a11y_button_shapes())
                gfx_fill_rect(nx0, y + (int)size_px + 2, nx1 - nx0, 2, color);
        }
        g_cx0 = px0;
        g_cx1 = px1;
        return;
    }
    int ew = gfx_text_width("...", size_px, w);
    int limit = max_w - ew;
    char buf[256];
    size_t pos = 0;
    int cur_w = 0;
    const char *p = utf8;
    while (*p && pos + 8 < sizeof(buf)) {
        const char *prev = p;
        uint32_t cp = next_utf8(&p);
        const struct glyph_ent *g = get_glyph(cp, size_px, w);
        int adv = g ? g->adv : 0;
        if (cur_w + adv > limit) break;
        size_t n = (size_t)(p - prev);
        memcpy(buf + pos, prev, n);
        pos += n;
        cur_w += adv;
    }
    memcpy(buf + pos, "...", 4);
    gfx_draw_text(x, y, buf, size_px, w, color);
}

/* =========================================================================
 * Official Lucide SVG Icon Rendering
 * ========================================================================= */
void gfx_draw_icon(const char *name, int x, int y, int size_px, uint32_t color)
{
    if (!name || !name[0] || size_px <= 0 || !g_rast) return;
    struct icon_ent *ic = NULL;
    for (int i = 0; i < ICON_CACHE_MAX; i++) {
        if (g_icons[i].valid && g_icons[i].size == size_px && strcmp(g_icons[i].name, name) == 0) {
            ic = &g_icons[i];
            break;
        }
    }
    if (!ic) {
        char path[320];
        snprintf(path, sizeof(path), "%s/icons/%s.svg", g_data_dir, name);
        unsigned char *svg = read_file_all(path, NULL);
        if (!svg) return;
        for (char *q = (char *)svg; (q = strstr(q, "currentColor")) != NULL; q += 12)
            memcpy(q, "#ffffff     ", 12);
        NSVGimage *img = nsvgParse((char *)svg, "px", 96.0f);
        free(svg);
        if (!img || img->width <= 0.0f) { if (img) nsvgDelete(img); return; }

        uint8_t *rgba  = (uint8_t *)malloc((size_t)size_px * (size_t)size_px * 4);
        uint8_t *alpha = (uint8_t *)malloc((size_t)size_px * (size_t)size_px);
        if (!rgba || !alpha) { free(rgba); free(alpha); nsvgDelete(img); return; }
        nsvgRasterize(g_rast, img, 0.0f, 0.0f, (float)size_px / img->width, rgba, size_px, size_px, size_px * 4);
        nsvgDelete(img);
        for (int i = 0; i < size_px * size_px; i++) alpha[i] = rgba[i * 4 + 3];
        free(rgba);

        int slot = g_icon_next;
        g_icon_next = (g_icon_next + 1) % ICON_CACHE_MAX;
        free(g_icons[slot].alpha);
        snprintf(g_icons[slot].name, sizeof(g_icons[slot].name), "%s", name);
        g_icons[slot].size = size_px;
        g_icons[slot].alpha = alpha;
        g_icons[slot].valid = true;
        ic = &g_icons[slot];
    }

    for (int r = 0; r < size_px; r++) {
        int dy = y + r;
        if (dy < g_cy0 || dy >= g_cy1) continue;
        const uint8_t *arow = ic->alpha + r * size_px;
        for (int c = 0; c < size_px; c++) {
            if (arow[c]) blend_px(x + c, dy, color, arow[c]);
        }
    }
}

uint32_t gfx_lerp_argb(uint32_t a, uint32_t b, float t)
{
    if (t <= 0.0f) return a;
    if (t >= 1.0f) return b;
    uint32_t aa = (a >> 24) & 0xFF, ar = (a >> 16) & 0xFF, ag = (a >> 8) & 0xFF, ab = a & 0xFF;
    uint32_t ba = (b >> 24) & 0xFF, br = (b >> 16) & 0xFF, bg = (b >> 8) & 0xFF, bb = b & 0xFF;
    uint32_t oa = (uint32_t)(aa + (float)((int)ba - (int)aa) * t);
    uint32_t or_ = (uint32_t)(ar + (float)((int)br - (int)ar) * t);
    uint32_t og = (uint32_t)(ag + (float)((int)bg - (int)ag) * t);
    uint32_t ob = (uint32_t)(ab + (float)((int)bb - (int)ab) * t);
    return (oa << 24) | (or_ << 16) | (og << 8) | ob;
}

void gfx_draw_battery(int x, int y, int size_px, int pct, bool charging)
{
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    const char *ico;
    uint32_t col = YTM_WHITE;
    if (charging) {
        col = 0xFF69F0AEU; /* Material Green A200 while charging */
        if (pct >= 95)      ico = "battery_charging_full";
        else if (pct >= 85) ico = "battery_charging_90";
        else if (pct >= 70) ico = "battery_charging_80";
        else if (pct >= 55) ico = "battery_charging_60";
        else if (pct >= 40) ico = "battery_charging_50";
        else if (pct >= 25) ico = "battery_charging_30";
        else                ico = "battery_charging_20";
    } else {
        if (pct <= 15) col = 0xFFFF5252U; /* Material Red A200 on low battery */
        if (pct >= 92)      ico = "battery_full";
        else if (pct >= 78) ico = "battery_6_bar";
        else if (pct >= 64) ico = "battery_5_bar";
        else if (pct >= 50) ico = "battery_4_bar";
        else if (pct >= 36) ico = "battery_3_bar";
        else if (pct >= 22) ico = "battery_2_bar";
        else if (pct >= 10) ico = "battery_1_bar";
        else                ico = "battery_0_bar";
    }
    gfx_draw_icon(ico, x, y, size_px, col);
}

void gfx_draw_spinner(int cx, int cy, int r, float angle_rad, uint32_t color)
{
    /* Material 3 smooth 250-degree rotating arc */
    int steps = 36;
    float sweep = 4.35f; /* ~250 deg */
    for (int i = 0; i < steps; i++) {
        float a = angle_rad + (sweep * (float)i) / (float)steps;
        int px = cx + (int)roundf(cosf(a) * (float)r);
        int py = cy + (int)roundf(sinf(a) * (float)r);
        gfx_fill_circle(px, py, 2, color);
    }
}

/* =========================================================================
 * Cover Art Cache + Fullbleed Now Playing
 * ========================================================================= */
static const struct art_ent *get_art(const char *path, int dst_w, int dst_h)
{
    if (!path || !path[0]) return NULL;
    for (int i = 0; i < ART_CACHE_MAX; i++) {
        if (g_art[i].valid && g_art[i].w == dst_w && g_art[i].h == dst_h &&
            strcmp(g_art[i].path, path) == 0)
            return &g_art[i];
    }
    int sw = 0, sh = 0, comp = 0;
    unsigned char *rgba = stbi_load(path, &sw, &sh, &comp, 4);
    if (!rgba || sw <= 0 || sh <= 0) { if (rgba) stbi_image_free(rgba); return NULL; }

    uint32_t *dst = (uint32_t *)malloc((size_t)dst_w * (size_t)dst_h * sizeof(uint32_t));
    if (!dst) { stbi_image_free(rgba); return NULL; }

    /* Center-crop cover fit */
    float scale = fmaxf((float)dst_w / (float)sw, (float)dst_h / (float)sh);
    float cw = (float)dst_w / scale;
    float ch = (float)dst_h / scale;
    float sx0 = ((float)sw - cw) * 0.5f;
    float sy0 = ((float)sh - ch) * 0.5f;

    uint64_t sr = 0, sg = 0, sb = 0, cnt = 0;
    for (int y = 0; y < dst_h; y++) {
        int sy = (int)(sy0 + ((float)y + 0.5f) * ch / (float)dst_h);
        if (sy < 0) sy = 0; if (sy >= sh) sy = sh - 1;
        const unsigned char *srow = rgba + (size_t)sy * (size_t)sw * 4;
        for (int x = 0; x < dst_w; x++) {
            int sx = (int)(sx0 + ((float)x + 0.5f) * cw / (float)dst_w);
            if (sx < 0) sx = 0; if (sx >= sw) sx = sw - 1;
            const unsigned char *p = srow + sx * 4;
            dst[y * dst_w + x] = 0xFF000000U | ((uint32_t)p[0] << 16) | ((uint32_t)p[1] << 8) | p[2];
            if ((x & 3) == 0 && (y & 3) == 0) {
                sr += p[0]; sg += p[1]; sb += p[2]; cnt++;
            }
        }
    }
    stbi_image_free(rgba);

    /* Darkened dominant tint for YouTube Music scrim */
    uint32_t tr = cnt ? (uint32_t)((sr / cnt) * 42 / 100) : 32;
    uint32_t tg = cnt ? (uint32_t)((sg / cnt) * 32 / 100) : 14;
    uint32_t tb = cnt ? (uint32_t)((sb / cnt) * 36 / 100) : 18;
    uint32_t tint = 0xFF000000U | (tr << 16) | (tg << 8) | tb;

    int slot = g_art_next;
    g_art_next = (g_art_next + 1) % ART_CACHE_MAX;
    free(g_art[slot].argb);
    snprintf(g_art[slot].path, sizeof(g_art[slot].path), "%s", path);
    g_art[slot].w = dst_w;
    g_art[slot].h = dst_h;
    g_art[slot].tint = tint;
    g_art[slot].argb = dst;
    g_art[slot].valid = true;
    return &g_art[slot];
}

bool gfx_draw_art_rounded(const char *path, int x, int y, int w, int h, int r, uint32_t *out_tint)
{
    const struct art_ent *a = get_art(path, w, h);
    if (!a || !a->argb) return false;
    if (out_tint) *out_tint = a->tint;
    if (r * 2 > w) r = w / 2;
    if (r * 2 > h) r = h / 2;

    float rf = (float)r;
    int px_clip0 = (x < g_cx0) ? (g_cx0 - x) : 0;
    int px_clip1 = (x + w > g_cx1) ? (g_cx1 - x) : w;
    if (px_clip0 >= px_clip1) return true;

    for (int py = 0; py < h; py++) {
        int dy = y + py;
        if (dy < g_cy0 || dy >= g_cy1) continue;
        const uint32_t *srow = a->argb + py * w;
        uint32_t *drow = fb + dy * UI_W;

        if (py >= r && py < h - r) {
            /* Fast full-width memcpy (zero sqrtf!) */
            memcpy(drow + x + px_clip0, srow + px_clip0,
                   (size_t)(px_clip1 - px_clip0) * sizeof(uint32_t));
        } else {
            /* Middle straight strip via memcpy */
            int mid0 = r > px_clip0 ? r : px_clip0;
            int mid1 = (w - r) < px_clip1 ? (w - r) : px_clip1;
            if (mid0 < mid1) {
                memcpy(drow + x + mid0, srow + mid0,
                       (size_t)(mid1 - mid0) * sizeof(uint32_t));
            }
            /* Only 2 tiny r-pixel corner spans */
            float cy_c = (py < r) ? rf : (float)(h - r);
            float dy_c = ((float)py + 0.5f) - cy_c;
            for (int px = px_clip0; px < r && px < px_clip1; px++) {
                float dx_c = ((float)px + 0.5f) - rf;
                float d = sqrtf(dx_c * dx_c + dy_c * dy_c) - rf;
                if (d <= -0.5f) drow[x + px] = srow[px];
                else if (d < 0.5f) blend_px(x + px, dy, srow[px], (uint8_t)((0.5f - d) * 255.0f));
            }
            int rx0 = (w - r) > px_clip0 ? (w - r) : px_clip0;
            for (int px = rx0; px < px_clip1; px++) {
                float dx_c = ((float)px + 0.5f) - (float)(w - r);
                float d = sqrtf(dx_c * dx_c + dy_c * dy_c) - rf;
                if (d <= -0.5f) drow[x + px] = srow[px];
                else if (d < 0.5f) blend_px(x + px, dy, srow[px], (uint8_t)((0.5f - d) * 255.0f));
            }
        }
    }
    return true;
}

bool gfx_draw_art_fullbleed(const char *path, uint32_t *out_tint)
{
    const struct art_ent *a = get_art(path, UI_W, UI_H);
    if (!a || !a->argb) return false;
    if (out_tint) *out_tint = a->tint;
    memcpy(fb, a->argb, (size_t)UI_W * (size_t)UI_H * sizeof(uint32_t));
    return true;
}

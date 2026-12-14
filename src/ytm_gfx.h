#ifndef YTM_GFX_H
#define YTM_GFX_H

#include <stdbool.h>
#include <stdint.h>

#define UI_W 480
#define UI_H 360

/* YouTube Music Dark Palette */
#define YTM_BG          0xFF030303U
#define YTM_SURFACE     0xFF181818U
#define YTM_SURFACE_HI  0xFF282828U
#define YTM_RED         0xFFFF0000U
#define YTM_WHITE       0xFFFFFFFFU
#define YTM_TEXT_DIM    0xFFB3B3B3U
#define YTM_TEXT_MUTED  0xFF8E8E8EU

enum ytm_font_weight {
    YTM_FONT_REGULAR = 0,
    YTM_FONT_MEDIUM  = 1,
    YTM_FONT_BOLD    = 2
};

bool gfx_init(const char *data_dir);
void gfx_shutdown(void);
void gfx_present(void);
void gfx_set_clip(int x0, int y0, int x1, int y1);
void gfx_reset_clip(void);
void gfx_marquee_begin_frame(void);
void gfx_marquee_reset(void);
void gfx_set_marquee_active(bool active);
bool gfx_marquee_needs_redraw(void);

void gfx_clear(uint32_t color);
void gfx_fill_rect(int x, int y, int w, int h, uint32_t color);
void gfx_fill_vgradient(int x, int y, int w, int h, uint32_t top_argb, uint32_t bot_argb);
void gfx_fill_round_rect(int x, int y, int w, int h, int r, uint32_t color);
void gfx_stroke_round_rect(int x, int y, int w, int h, int r, int thickness, uint32_t color);
void gfx_fill_circle(int cx, int cy, int r, uint32_t color);
void gfx_fill_triangle_right(int cx, int cy, int size, uint32_t color);

int  gfx_text_width(const char *utf8, float size_px, enum ytm_font_weight w);
void gfx_draw_text(int x, int y, const char *utf8, float size_px,
                   enum ytm_font_weight w, uint32_t color);
void gfx_draw_text_ellipsize(int x, int y, int max_w, const char *utf8, float size_px,
                             enum ytm_font_weight w, uint32_t color);

void gfx_draw_icon(const char *name, int x, int y, int size_px, uint32_t color);
void gfx_draw_battery(int x, int y, int size_px, int pct, bool charging);
void gfx_draw_spinner(int cx, int cy, int r, float angle_rad, uint32_t color);
uint32_t gfx_lerp_argb(uint32_t a, uint32_t b, float t);
void gfx_draw_ytm_logo(int x, int y, int size_px);
void gfx_draw_explicit_badge(int x, int y, uint32_t bg, uint32_t fg);

/* Cached cover art blitting (returns dominant dark RGB tint if out_tint != NULL) */
bool gfx_draw_art_rounded(const char *path, int x, int y, int w, int h, int r, uint32_t *out_tint);
bool gfx_draw_art_fullbleed(const char *path, uint32_t *out_tint);

#endif /* YTM_GFX_H */

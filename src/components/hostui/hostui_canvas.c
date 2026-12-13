#include "hostui_canvas.h"
#include "font5x7.h"

#include <string.h>

#define CELL_W 6   /* 5 px glyph + 1 px gap */

static inline void plot(uint8_t *fb, int x, int y, uint8_t ink)
{
    if (x < 0 || x >= HOSTUI_CANVAS_W || y < 0 || y >= HOSTUI_CANVAS_H) return;
    const int i = y * HOSTUI_CANVAS_STRIDE + (x >> 3);
    const uint8_t bit = (uint8_t)(0x80u >> (x & 7));
    if (ink) fb[i] |= bit;
    else     fb[i] &= (uint8_t)~bit;
}

void hostui_cv_clear(uint8_t *fb, uint8_t ink)
{
    memset(fb, ink ? 0xFF : 0x00, HOSTUI_CANVAS_BYTES);
}

void hostui_cv_pixel(uint8_t *fb, int x, int y, uint8_t ink)
{
    plot(fb, x, y, ink);
}

void hostui_cv_fill(uint8_t *fb, int x, int y, int w, int h, uint8_t ink)
{
    if (w <= 0 || h <= 0) return;
    for (int yy = y; yy < y + h; yy++)
        for (int xx = x; xx < x + w; xx++)
            plot(fb, xx, yy, ink);
}

void hostui_cv_hline(uint8_t *fb, int x, int y, int w, uint8_t ink)
{
    hostui_cv_fill(fb, x, y, w, 1, ink);
}

void hostui_cv_vline(uint8_t *fb, int x, int y, int h, uint8_t ink)
{
    hostui_cv_fill(fb, x, y, 1, h, ink);
}

void hostui_cv_invert(uint8_t *fb, int x, int y, int w, int h)
{
    if (w <= 0 || h <= 0) return;
    for (int yy = y; yy < y + h; yy++) {
        for (int xx = x; xx < x + w; xx++) {
            if (xx < 0 || xx >= HOSTUI_CANVAS_W || yy < 0 || yy >= HOSTUI_CANVAS_H)
                continue;
            fb[yy * HOSTUI_CANVAS_STRIDE + (xx >> 3)] ^= (uint8_t)(0x80u >> (xx & 7));
        }
    }
}

/* Draw one glyph. Undefined/control bytes draw '?' so a corrupt filename or a
 * non-ASCII byte is visible instead of silently collapsing the line. Space is
 * a blank cell (the table intentionally has no glyph for it). */
static void draw_glyph(uint8_t *fb, int x, int y, char c, uint8_t ink)
{
    if (c == ' ') return;
    const char *const *g = font5x7_glyph(c);
    if (!g) g = font5x7_glyph('?');
    if (!g) return;
    for (int ry = 0; ry < FONT5X7_H; ry++) {
        const char *row = g[ry];
        if (!row) continue;
        for (int rx = 0; rx < FONT5X7_W && row[rx]; rx++)
            if (row[rx] == '#')
                plot(fb, x + rx, y + ry, ink);
    }
}

int hostui_cv_text(uint8_t *fb, int x, int y, const char *s, uint8_t ink)
{
    if (!s) return 0;
    int cx = x;
    for (const char *p = s; *p; p++) {
        draw_glyph(fb, cx, y, *p, ink);
        cx += CELL_W;
    }
    return cx - x;
}

int hostui_cv_textn(uint8_t *fb, int x, int y, const char *s, int max_chars,
                    uint8_t ink)
{
    if (!s || max_chars <= 0) return 0;
    int cx = x;
    for (int i = 0; s[i] && i < max_chars; i++) {
        draw_glyph(fb, cx, y, s[i], ink);
        cx += CELL_W;
    }
    return cx - x;
}

void hostui_cv_text_center(uint8_t *fb, int y, const char *s, uint8_t ink)
{
    if (!s) return;
    int n = (int)strlen(s);
    int w = n > 0 ? n * CELL_W - 1 : 0;
    int x = (HOSTUI_CANVAS_W - w) / 2;
    if (x < 0) x = 0;
    hostui_cv_textn(fb, x, y, s, n, ink);
}

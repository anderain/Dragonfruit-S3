#pragma once

#include <stdint.h>
#include <stdbool.h>

#define HOSTUI_CANVAS_W      160
#define HOSTUI_CANVAS_H      160
#define HOSTUI_CANVAS_STRIDE 20
#define HOSTUI_CANVAS_BYTES  (HOSTUI_CANVAS_STRIDE * HOSTUI_CANVAS_H)

/* 160x160 1bpp text/primitives. 1 = ink (black), 0 = paper. The buffer layout
 * matches the Palm framebuffer that display_show_screen() samples. */
void hostui_cv_clear(uint8_t *fb, uint8_t ink);
void hostui_cv_pixel(uint8_t *fb, int x, int y, uint8_t ink);
void hostui_cv_fill(uint8_t *fb, int x, int y, int w, int h, uint8_t ink);
void hostui_cv_hline(uint8_t *fb, int x, int y, int w, uint8_t ink);
void hostui_cv_vline(uint8_t *fb, int x, int y, int h, uint8_t ink);
void hostui_cv_invert(uint8_t *fb, int x, int y, int w, int h);

/* Draw a NUL-terminated string; returns the advance width in pixels. */
int hostui_cv_text(uint8_t *fb, int x, int y, const char *s, uint8_t ink);

/* Draw at most max_chars (use for filenames/lines that must stay in a cell). */
int hostui_cv_textn(uint8_t *fb, int x, int y, const char *s, int max_chars,
                    uint8_t ink);

/* Center a string in the 160 px width at row y. */
void hostui_cv_text_center(uint8_t *fb, int y, const char *s, uint8_t ink);

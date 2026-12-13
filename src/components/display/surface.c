#include "surface.h"
#include "silkscreen.h"

/* Palm LCD surface geometry (fixed by the device/ROM). The silkscreen overlay
 * sits at palm-y 160.., so REGION_SILK subtracts PALM_H to index silk rows. */
#define SURFACE_PALM_H       160
#define SURFACE_PALM_STRIDE  (LAYOUT_PALM_W / 8)   /* 20 bytes/row */

/* --- silkscreen: native-resolution supersampled source -------------------
 * The silk artwork is SILK_SS x finer than the Palm's 160x60 silk surface
 * (480x180, the panel's native pixel grid at the stock 3x layout). A panel
 * pixel therefore maps to a palm pixel PLUS a subpixel; that subpixel is what
 * preserves the printed detail instead of magnifying 160x60 into 3x3 blocks.
 *
 * Silk is only composed at init and after wake (the live refresh loop blits
 * REGION_SCREEN only), so the per-pixel inverse below is not on a hot path. */
static int silk_sample_panel(const region_t *r, const uint8_t *silk,
                             int panel_x, int panel_y)
{
    int box_w, box_h;
    layout_region_box(r, &box_w, &box_h);
    const int dx = panel_x - r->panel_x;
    const int dy = panel_y - r->panel_y;
    if (dx < 0 || dy < 0 || dx >= box_w || dy >= box_h)
        return 0;

    const int ew = r->palm_w * r->scale_x;
    const int eh = r->palm_h * r->scale_y;
    int u, v, su, sv;

    switch (r->rot) {
    case ROT_0:
        u = dx / r->scale_x;              su = dx % r->scale_x;
        v = dy / r->scale_y;              sv = dy % r->scale_y;
        break;
    case ROT_90:
        u = (ew - 1 - dy) / r->scale_x;   su = (ew - 1 - dy) % r->scale_x;
        v = dx / r->scale_y;              sv = dx % r->scale_y;
        break;
    case ROT_180:
        u = (ew - 1 - dx) / r->scale_x;   su = (ew - 1 - dx) % r->scale_x;
        v = (eh - 1 - dy) / r->scale_y;   sv = (eh - 1 - dy) % r->scale_y;
        break;
    default: /* ROT_270 */
        u = dy / r->scale_x;              su = dy % r->scale_x;
        v = (eh - 1 - dx) / r->scale_y;   sv = (eh - 1 - dx) % r->scale_y;
        break;
    }

    /* Clamp like layout_region_panel_to_palm (box_w may be rounded up by <=3). */
    if (u < 0) u = 0; else if (u >= r->palm_w) u = r->palm_w - 1;
    if (v < 0) v = 0; else if (v >= r->palm_h) v = r->palm_h - 1;

    /* Map the subpixel to the supersampled source (nearest; exact at scale 3). */
    const int sx = (r->palm_x + u) * SILK_SS + (su * SILK_SS) / r->scale_x;
    const int sy = (r->palm_y + v - SURFACE_PALM_H) * SILK_SS +
                   (sv * SILK_SS) / r->scale_y;
    if (sx < 0 || sx >= SILK_W || sy < 0 || sy >= SILK_H)
        return 0;

    const uint8_t byte = silk[sy * SILK_STRIDE + (sx >> 3)];
    return (byte >> (7 - (sx & 7))) & 1;
}

/* LCD framebuffer sample: 160x160 source, magnified by the layout scale. */
static inline int screen_sample(const uint8_t *screen_fb, int palm_x, int palm_y)
{
    const uint8_t byte = screen_fb[palm_y * SURFACE_PALM_STRIDE + (palm_x >> 3)];
    return (byte >> (7 - (palm_x & 7))) & 1;
}

int surface_sample(const region_t *r, const uint8_t *screen_fb,
                   const uint8_t *silk_bmp, int palm_x, int palm_y)
{
    if (r->kind == REGION_SILK) {
        /* No panel coordinate here: take the centre subpixel of the palm cell. */
        const int sx = palm_x * SILK_SS + SILK_SS / 2;
        const int sy = (palm_y - SURFACE_PALM_H) * SILK_SS + SILK_SS / 2;
        if (sx < 0 || sx >= SILK_W || sy < 0 || sy >= SILK_H) return 0;
        const uint8_t byte = silk_bmp[sy * SILK_STRIDE + (sx >> 3)];
        return (byte >> (7 - (sx & 7))) & 1;
    }
    if (r->kind != REGION_SCREEN) return 0;   /* forward-safe: REGION_ACTION etc. */
    return screen_sample(screen_fb, palm_x, palm_y);
}

void surface_fill_row(const region_t *r, const uint8_t *screen_fb,
                      const uint8_t *silk_bmp, int row,
                      uint8_t *out, int *out_w)
{
    int box_w, box_h;
    layout_region_box(r, &box_w, &box_h);
    (void)box_h;                                   /* row is supplied by the caller */
    *out_w = box_w;

    /* Silkscreen: per-pixel, subpixel-exact (static draw only). */
    if (r->kind == REGION_SILK) {
        for (int ox = 0; ox < box_w; ox++) {
            out[ox] = silk_sample_panel(r, silk_bmp,
                                        r->panel_x + ox, r->panel_y + row)
                    ? 0x00 : 0xFF;
        }
        return;
    }

    /* LCD fast path: the inverse map is separable along a row (90 deg rotation
     * steps + integer scale), so sample one Palm pixel and replicate it `period`
     * times instead of running the full inverse per panel pixel. This is the
     * dominant cost of a refresh: the whole 480x480 region is recomposed on
     * every update, and the per-pixel inverse (two divisions + a switch) made
     * it ~150 ms regardless of how small the dirty rectangle was. */
    layout_row_map_t m;
    if (layout_region_row_map(r, row, &m)) {
        int var = m.start;
        int ox = 0;
        while (ox < box_w) {
            int palm_x = m.fixed_is_x ? m.fixed : var;
            int palm_y = m.fixed_is_x ? var : m.fixed;
            const uint8_t ink = screen_sample(screen_fb, palm_x, palm_y)
                              ? 0x00 : 0xFF;
            int end = ox + m.period;
            if (end > box_w) end = box_w;
            do { out[ox++] = ink; } while (ox < end);

            /* Clamp like the per-pixel inverse does, for the <=3 columns that
             * box_w rounding may append past the source extent. */
            var += m.step;
            if (var < m.var_lo)      var = m.var_lo;
            else if (var > m.var_hi) var = m.var_hi;
        }
        return;
    }

    /* Fallback (invalid rotation/scale): exact per-pixel inverse. */
    for (int ox = 0; ox < box_w; ox++) {
        int palm_x, palm_y;
        layout_region_panel_to_palm(r, r->panel_x + ox, r->panel_y + row,
                                    &palm_x, &palm_y);   /* always in-box */
        out[ox] = screen_sample(screen_fb, palm_x, palm_y) ? 0x00 : 0xFF;
    }
}

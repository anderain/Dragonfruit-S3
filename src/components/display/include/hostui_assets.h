#pragma once

#include <stdint.h>

/* Generated 1bpp assets for the host UI (top/bottom bars and the Palm
 * silkscreen). hostui_assets.c is produced by tools/import_assets.py from the
 * design BMPs in assets/; do not edit that file by hand.
 *
 * Images are stored in USER (portrait) orientation, row-major, MSB first,
 * stride = (w + 7) / 8. Bit 1 = ink (black), 0 = paper (white). The renderer
 * rotates them 90 degrees into the panel's landscape buffer. */

typedef struct {
    uint16_t w;
    uint16_t h;
    const uint8_t *bits;
} hostui_img_t;

typedef enum {
    HOSTUI_IMG_MENU = 0,
    HOSTUI_IMG_LOGO,
    HOSTUI_IMG_REFRESH,
    HOSTUI_IMG_POWER,
    HOSTUI_IMG_DATE,
    HOSTUI_IMG_ADDR,
    HOSTUI_IMG_UP,
    HOSTUI_IMG_DOWN,
    HOSTUI_IMG_TODO,
    HOSTUI_IMG_MEMO,
    HOSTUI_IMG_SILK,
    HOSTUI_IMG_COUNT
} hostui_img_id_t;

/* Returns NULL for an out-of-range id. */
const hostui_img_t *hostui_img(hostui_img_id_t id);

#pragma once

#include <stdint.h>

/* Synthesized silkscreen overlay, **native panel resolution**: 480x180, 1bpp,
 * 1 = black ink. It represents the 160x60 Palm silk surface at 3x (the same
 * magnification as the LCD), but is sampled 1:1 so the printed artwork is not
 * limited to 160x60 blocks. Palm-y of row r is 160 + r/3; stride is SILK_STRIDE.
 *
 * On a real Palm IIIx the silkscreen graphics (the Graffiti writing area and the
 * Home/Menu/Calc/Find buttons) are printed on the case, not part of the LCD
 * framebuffer, yet the digitizer treats them as one continuous surface with the
 * 160x160 LCD directly above. The emulator therefore draws its own static
 * overlay here and injects taps on it as ordinary pen points.
 *
 * The artwork itself is imported from assets/asset_silk_480x180.bmp by
 * tools/import_assets.py (see hostui_assets.h); silkscreen_build() just copies
 * it. Pure C with no ESP / IT8951 dependencies, so the device path and the host
 * UI renderer share it. */
#define SILK_SS      3                          /* source pixels per palm pixel */
#define SILK_W       (160 * SILK_SS)            /* 480 */
#define SILK_H       (60 * SILK_SS)             /* 180 */
#define SILK_STRIDE  (SILK_W / 8)               /* 60 bytes/row */
#define SILK_BYTES   (SILK_H * SILK_STRIDE)     /* 10800 */

/* Fill `bmp` (must hold >= SILK_BYTES) with the imported artwork. */
void silkscreen_build(uint8_t *bmp);

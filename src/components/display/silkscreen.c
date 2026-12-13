#include "silkscreen.h"
#include "hostui_assets.h"
#include <string.h>

/* The silkscreen is imported artwork now (assets/asset_silk_480x180.bmp packed
 * into hostui_assets.c). This used to render the icons procedurally at 160x60,
 * which limited the printed artwork to 3x3 blocks once the panel magnified it;
 * the native 480x180 source keeps the detail the case actually has. */
void silkscreen_build(uint8_t *bmp)
{
    const hostui_img_t *img = hostui_img(HOSTUI_IMG_SILK);
    if (img && img->bits && img->w == SILK_W && img->h == SILK_H) {
        memcpy(bmp, img->bits, SILK_BYTES);
    } else {
        memset(bmp, 0, SILK_BYTES);   /* missing asset: blank silk */
    }
}

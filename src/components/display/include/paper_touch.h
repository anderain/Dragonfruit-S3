#pragma once

#include <stdbool.h>

/* Read one touch point from M5GFX's PaperS3 GT911 driver, in native panel
 * coordinates (0..959 X, 0..539 Y after rotation 1). Returns true while a
 * finger is down. Thread-safe with the display task via an internal mutex. */
bool paper_touch_read(int *x, int *y);

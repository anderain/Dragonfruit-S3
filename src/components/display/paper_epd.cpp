/*
 * PaperS3 EPD backend for Dragonfruit.
 *
 * This file deliberately keeps the old IT8951 API surface (it8951_*.h) so the
 * portable display/layout/silkscreen/refresh policy in display.c can remain
 * unchanged while the physical panel changes from M5Paper's IT8951 to
 * PaperS3's raw ED047TC1 driven by M5GFX's Panel_EPD.
 *
 * Dragonfruit's display.c produces 4bpp, MSB-first data: 0xF = white,
 * 0x0 = black. The full-panel image buffer below is in that exact format.
 */

#include <M5GFX.h>

#include <stdint.h>
#include <stddef.h>
#include <string.h>

#include "esp_err.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

extern "C" {
#include "it8951.h"
#include "paper_touch.h"
}

static const char *TAG = "paper_epd";

static constexpr int PANEL_W = 960;
static constexpr int PANEL_H = 540;
static constexpr int PANEL_STRIDE = PANEL_W / 2;   /* 4bpp: 2 pixels/byte */
static constexpr size_t PANEL_BYTES = (size_t)PANEL_STRIDE * PANEL_H;

/* M5GFX's background "epd" writer task ships at priority 2. Our emulator task
 * runs at 5 on the same core, so the writer must sit above it to get the panel
 * scanned at full rate (see it8951_init). */
static constexpr UBaseType_t EPD_TASK_PRIO = 6;

static M5GFX s_lcd;
static bool s_lcd_ready;
static SemaphoreHandle_t s_lcd_lock;
static uint8_t *s_full;       /* full-panel 4bpp image buffer */
static uint8_t *s_region;     /* contiguous region copy for M5GFX */
static uint8_t *s_shadow;     /* last image actually pushed to the panel */
static uint16_t s_area_x, s_area_y, s_area_w, s_area_h, s_area_row;
static uint32_t s_pushes;
static uint32_t s_ghost_cleans;

static inline void lcd_lock(void)
{
    if (s_lcd_lock != nullptr)
        xSemaphoreTake(s_lcd_lock, portMAX_DELAY);
}

static inline void lcd_unlock(void)
{
    if (s_lcd_lock != nullptr)
        xSemaphoreGive(s_lcd_lock);
}

static m5gfx::epd_mode_t map_mode(uint16_t mode)
{
    switch (mode) {
    case IT8951_MODE_DU:
    case IT8951_MODE_A2:
        /* Live updates. epd_text (12 steps) took ~22 s for a full 480x480
         * region on PaperS3 before the writer-priority fix; the 5-step fastest
         * waveform is the only one fast enough for interaction, and the idle
         * de-ghost tier cleans up the residue it leaves. */
        return m5gfx::epd_mode_t::epd_fastest;
    case IT8951_MODE_GL16:
        /* Explicit de-ghost repaint (Dragonfruit's idle clean). Only the
         * 20-step quality LUT really clears residue, but at ~1.34 s a full
         * clean is long enough to swallow a tap if it fires while the user is
         * thinking. Run quality once every four cleans and the 8-step fast
         * waveform (~0.54 s) in between: ghosting still gets bounded, and the
         * device never sits that long on a single repaint. */
        return ((++s_ghost_cleans & 3) == 0) ? m5gfx::epd_mode_t::epd_quality
                                             : m5gfx::epd_mode_t::epd_fast;
    case IT8951_MODE_INIT:
        /* Full-panel clear / the host UI's manual "refresh": always the
         * quality waveform, that is the point of the operation. */
        return m5gfx::epd_mode_t::epd_quality;
    case IT8951_MODE_GC16:
    default:
        /* Boot frames: the shortest waveform, so the several full-screen
         * frames Palm OS draws before the launcher appear quickly. Later GC16
         * redraws (app switch, wake) use 8-step fast for a little more drive
         * without paying quality's ~1.34 s. */
        return (s_pushes < 40) ? m5gfx::epd_mode_t::epd_fastest
                               : m5gfx::epd_mode_t::epd_fast;
    }
}

static inline uint8_t *row_ptr(uint16_t y)
{
    return s_full + (size_t)y * PANEL_STRIDE;
}

static inline uint8_t *shadow_ptr(uint16_t y)
{
    return s_shadow + (size_t)y * PANEL_STRIDE;
}

static void push_rect(uint16_t x, uint16_t y, uint16_t w, uint16_t h,
                      m5gfx::epd_mode_t mode)
{
    if (!s_lcd_ready || s_full == nullptr || s_region == nullptr ||
        s_shadow == nullptr || w == 0 || h == 0)
        return;
    if (x >= PANEL_W || y >= PANEL_H)
        return;
    if (x + w > PANEL_W) w = PANEL_W - x;
    if (y + h > PANEL_H) h = PANEL_H - y;

    /* M5GFX takes a contiguous image with no source stride. Copy the requested
     * rectangle out of the full-panel buffer. x/w are 4-pixel aligned in
     * Dragonfruit, so the byte offsets are exact. */
    const size_t dst_pitch = w / 2;
    const size_t src_x = x / 2;
    for (uint16_t r = 0; r < h; r++) {
        memcpy(s_region + (size_t)r * dst_pitch,
               row_ptr(y + r) + src_x, dst_pitch);
    }

    const int64_t t0 = esp_timer_get_time();
    lcd_lock();
    s_lcd.setEpdMode(mode);
    /* Dragonfruit's 4bpp convention: 0xF = white, 0x0 = black.
     * pushGrayscaleImage maps the maximum nibble to forecolor and zero to
     * backcolor, so fore must be white and back black. */
    s_lcd.pushGrayscaleImage(x, y, w, h, s_region,
                             lgfx::grayscale_4bit,
                             lgfx::colors::TFT_WHITE, lgfx::colors::TFT_BLACK);
    s_lcd.waitDisplay();
    lcd_unlock();

    /* Remember what the panel now shows, so the next update can be reduced to
     * its actual changed bounding box. */
    for (uint16_t r = 0; r < h; r++) {
        memcpy(shadow_ptr(y + r) + src_x,
               row_ptr(y + r) + src_x, dst_pitch);
    }

    const int64_t dt_us = esp_timer_get_time() - t0;
    s_pushes++;
    /* Keep the serial log out of the hot path: every push costs a few ms of
     * UART at 115200. Log the boot sequence, anything anomalously slow, and a
     * periodic sample so the timing model stays visible during normal use. */
    if (s_pushes <= 20 || dt_us >= 500000 || (s_pushes % 50) == 0) {
        ESP_LOGI(TAG, "push %ux%u @%u,%u mode=%d %lld ms (n=%lu)",
                 (unsigned)w, (unsigned)h, (unsigned)x, (unsigned)y,
                 (int)mode, (long long)(dt_us / 1000),
                 (unsigned long)s_pushes);
    }
}

/* Find the changed bounding box between s_full and s_shadow inside the
 * requested rectangle. Returns false if they are identical. X is aligned to
 * 4-pixel boundaries for the EPD source-driver load area. */
static bool find_dirty(uint16_t x, uint16_t y, uint16_t w, uint16_t h,
                       uint16_t *out_x, uint16_t *out_y,
                       uint16_t *out_w, uint16_t *out_h)
{
    if (s_full == nullptr || s_shadow == nullptr || w == 0 || h == 0)
        return false;
    if (x >= PANEL_W || y >= PANEL_H)
        return false;
    if (x + w > PANEL_W) w = PANEL_W - x;
    if (y + h > PANEL_H) h = PANEL_H - y;

    int min_x = PANEL_W, max_x = -1, min_y = PANEL_H, max_y = -1;
    const int bx0 = x / 2;
    const int bx1 = (x + w - 1) / 2;

    for (int row = 0; row < h; row++) {
        const uint8_t *a = row_ptr((uint16_t)(y + row));
        const uint8_t *b = shadow_ptr((uint16_t)(y + row));
        for (int bx = bx0; bx <= bx1; bx++) {
            const uint8_t diff = (uint8_t)(a[bx] ^ b[bx]);
            if (!diff)
                continue;
            const int px = bx * 2;
            if (diff & 0xF0) {
                if (px < min_x) min_x = px;
                if (px > max_x) max_x = px;
                if ((int)y + row < min_y) min_y = (int)y + row;
                if ((int)y + row > max_y) max_y = (int)y + row;
            }
            if (diff & 0x0F) {
                if (px + 1 < min_x) min_x = px + 1;
                if (px + 1 > max_x) max_x = px + 1;
                if ((int)y + row < min_y) min_y = (int)y + row;
                if ((int)y + row > max_y) max_y = (int)y + row;
            }
        }
    }
    if (max_x < min_x || max_y < min_y)
        return false;

    min_x &= ~3;
    max_x = (max_x + 4) & ~3;      /* exclusive */
    if (max_x > PANEL_W) max_x = PANEL_W;
    if (min_y < 0) min_y = 0;
    max_y += 1;
    if (max_y > PANEL_H) max_y = PANEL_H;

    *out_x = (uint16_t)min_x;
    *out_y = (uint16_t)min_y;
    *out_w = (uint16_t)(max_x - min_x);
    *out_h = (uint16_t)(max_y - min_y);
    return true;
}

extern "C" esp_err_t it8951_init(it8951_dev_info_t *info)
{
    if (info == nullptr)
        return ESP_ERR_INVALID_ARG;

    memset(info, 0, sizeof(*info));

    if (s_lcd_lock == nullptr)
        s_lcd_lock = xSemaphoreCreateMutex();

    /* Fixed board: skip the I2C/GT911 autodetect probe and bring up the
     * PaperS3 parallel EPD bus directly. */
    auto detect = s_lcd.getDetectConfig();
    detect.fixed_board = m5gfx::board_t::board_M5PaperS3;
    s_lcd.setDetectConfig(detect);

    s_lcd_ready = s_lcd.begin();
    if (!s_lcd_ready) {
        ESP_LOGE(TAG, "M5GFX begin() failed");
        return ESP_FAIL;
    }

    /* M5GFX's Panel_EPD creates a background "epd" writer task that scans the
     * whole panel once per LUT step (~5 x 540 lines for epd_fastest, ~67 ms
     * per step at the 16 MHz bus). It is created on core 1 at priority 2 --
     * the same core as our priority-5 m68k task, which only yields ~1 ms every
     * 20 ms. That starves the writer by ~20x: a 332x441 fastest update measured
     * 6.6 s instead of ~0.35 s.
     *
     * Runtime core migration is not available in IDF's FreeRTOS (SMP-only API),
     * so instead raise the writer above the emulator. While a frame is actually
     * scanning, the panel is the bottleneck anyway, so a ~0.35 s emulator pause
     * per push costs nothing the panel could have shown; between pushes the
     * writer blocks on its queue and the emulator runs at full speed. */
    TaskHandle_t epd_task = xTaskGetHandle("epd");
    if (epd_task != nullptr) {
        if (uxTaskPriorityGet(epd_task) < EPD_TASK_PRIO)
            vTaskPrioritySet(epd_task, EPD_TASK_PRIO);
        ESP_LOGI(TAG, "EPD writer task prio -> %u (so panel scans preempt the "
                      "emulator)", (unsigned)uxTaskPriorityGet(epd_task));
    } else {
        ESP_LOGW(TAG, "EPD writer task 'epd' not found; panel updates will "
                      "contend with the emulator core");
    }
    s_lcd.setRotation(1);          /* PaperS3 native landscape: 960x540 */
    s_lcd.setColorDepth(8);        /* Panel_EPD internally uses grayscale_8bit */
    s_lcd.setEpdMode(m5gfx::epd_mode_t::epd_quality);

    const int w = s_lcd.width();
    const int h = s_lcd.height();
    if (w != PANEL_W || h != PANEL_H) {
        ESP_LOGE(TAG, "unexpected panel size %dx%d (expected %dx%d)",
                 w, h, PANEL_W, PANEL_H);
    }

    s_full = (uint8_t *)heap_caps_malloc(PANEL_BYTES, MALLOC_CAP_SPIRAM);
    if (s_full == nullptr)
        s_full = (uint8_t *)heap_caps_malloc(PANEL_BYTES, MALLOC_CAP_8BIT);
    s_region = (uint8_t *)heap_caps_malloc(PANEL_BYTES, MALLOC_CAP_SPIRAM);
    if (s_region == nullptr)
        s_region = (uint8_t *)heap_caps_malloc(PANEL_BYTES, MALLOC_CAP_8BIT);
    s_shadow = (uint8_t *)heap_caps_malloc(PANEL_BYTES, MALLOC_CAP_SPIRAM);
    if (s_shadow == nullptr)
        s_shadow = (uint8_t *)heap_caps_malloc(PANEL_BYTES, MALLOC_CAP_8BIT);

    if (s_full == nullptr || s_region == nullptr || s_shadow == nullptr) {
        ESP_LOGE(TAG, "framebuffer allocation failed (%u bytes x3)",
                 (unsigned)PANEL_BYTES);
        if (s_full) { heap_caps_free(s_full); s_full = nullptr; }
        if (s_region) { heap_caps_free(s_region); s_region = nullptr; }
        if (s_shadow) { heap_caps_free(s_shadow); s_shadow = nullptr; }
        return ESP_ERR_NO_MEM;
    }

    memset(s_full, 0xFF, PANEL_BYTES);   /* 0xF = white */
    memset(s_shadow, 0xFF, PANEL_BYTES); /* M5GFX begin() left the panel white */

    info->panel_w = (uint16_t)w;
    info->panel_h = (uint16_t)h;
    info->img_buf_addr = 0;
    strncpy(info->fw_version, "M5GFX", sizeof(info->fw_version) - 1);
    strncpy(info->lut_version, "Panel_EPD", sizeof(info->lut_version) - 1);

    ESP_LOGI(TAG, "PaperS3 EPD ready: %dx%d, %u-byte buffers",
             w, h, (unsigned)PANEL_BYTES);
    return ESP_OK;
}

extern "C" void it8951_clear(uint16_t mode)
{
    if (s_full == nullptr)
        return;
    memset(s_full, 0xFF, PANEL_BYTES);   /* white */
    push_rect(0, 0, PANEL_W, PANEL_H, map_mode(mode));
}

extern "C" void it8951_load_area_start(uint16_t x, uint16_t y,
                                       uint16_t w, uint16_t h)
{
    s_area_x = x;
    s_area_y = y;
    s_area_w = w;
    s_area_h = h;
    s_area_row = 0;
}

extern "C" void it8951_load_pixels(const uint8_t *data_4bpp, size_t len)
{
    if (s_full == nullptr || data_4bpp == nullptr || s_area_row >= s_area_h)
        return;

    const size_t pitch = PANEL_STRIDE;
    size_t off = (size_t)s_area_x / 2;
    size_t max_bytes = (size_t)s_area_w / 2;
    if (len > max_bytes)
        len = max_bytes;
    if (off + len > pitch)
        len = pitch - off;

    uint8_t *dst = row_ptr((uint16_t)(s_area_y + s_area_row)) + off;
    memcpy(dst, data_4bpp, len);
    s_area_row++;
}

extern "C" void it8951_load_end(void)
{
    /* All rows were already committed into s_full by it8951_load_pixels(). */
}

extern "C" void it8951_display_area(uint16_t x, uint16_t y,
                                    uint16_t w, uint16_t h, uint16_t mode)
{
    uint16_t dx, dy, dw, dh;
    if (find_dirty(x, y, w, h, &dx, &dy, &dw, &dh)) {
        push_rect(dx, dy, dw, dh, map_mode(mode));
        return;
    }

    /* No pixel changed. DU is a no-op; GC16/GL16/INIT is Dragonfruit's
     * explicit idle de-ghost repaint and must still reach the panel. */
    if (mode == IT8951_MODE_GC16 || mode == IT8951_MODE_GL16 ||
        mode == IT8951_MODE_INIT) {
        push_rect(x, y, w, h, map_mode(mode));
    } else {
        ESP_LOGD(TAG, "skip unchanged %ux%u @%u,%u mode=%u",
                 (unsigned)w, (unsigned)h, (unsigned)x, (unsigned)y,
                 (unsigned)mode);
    }
}

extern "C" void it8951_wait_ready(void)
{
    if (!s_lcd_ready)
        return;
    lcd_lock();
    s_lcd.waitDisplay();
    lcd_unlock();
}

extern "C" bool paper_touch_read(int *x, int *y)
{
    if (!s_lcd_ready || x == nullptr || y == nullptr)
        return false;

    lcd_lock();
    int px = 0, py = 0;
    const uint_fast8_t count = s_lcd.getTouch(&px, &py);
    lcd_unlock();

    if (count == 0)
        return false;
    *x = px;
    *y = py;
    return true;
}

extern "C" void it8951_fill_area(uint16_t x, uint16_t y,
                                 uint16_t w, uint16_t h, uint8_t pix4)
{
    if (s_full == nullptr || w == 0 || h == 0)
        return;
    if (x >= PANEL_W || y >= PANEL_H)
        return;
    if (x + w > PANEL_W) w = PANEL_W - x;
    if (y + h > PANEL_H) h = PANEL_H - y;

    const size_t bytes = (size_t)w / 2;
    for (uint16_t r = 0; r < h; r++)
        memset(row_ptr(y + r) + (x / 2), pix4, bytes);
}

extern "C" void it8951_display_force(uint16_t x, uint16_t y,
                                    uint16_t w, uint16_t h, uint16_t mode)
{
    /* Host UI "refresh": repaint the requested rectangle with the given waveform
     * even when the shadow says nothing changed. */
    push_rect(x, y, w, h, map_mode(mode));
}

extern "C" int64_t it8951_display_timed(uint16_t x, uint16_t y,
                                        uint16_t w, uint16_t h, uint16_t mode)
{
    /* Benchmark intentionally forces the whole requested area, bypassing the
     * dirty-rect optimisation. */
    const int64_t t0 = esp_timer_get_time();
    push_rect(x, y, w, h, map_mode(mode));
    return esp_timer_get_time() - t0;
}

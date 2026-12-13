#pragma once

#include "esp_err.h"
#include "sdmmc_cmd.h"

/* ------------------------------------------------------------------ *
 *  microSD mount helper, the single owner of the SD wiring.
 *
 *  PaperS3: the card is on SPI2_HOST (CLK 39 / MOSI 38 / MISO 40 / CS 47),
 *  independent of the raw parallel EPD. The bus is initialized lazily by the
 *  first mount and kept alive across mount/unmount cycles. Both rom_loader and
 *  config/installer use this so the mount sequence (and its retry) lives in
 *  one place.
 * ------------------------------------------------------------------ */

/* FAT mount point shared by every SD user; build paths as M5_SD_MOUNT_POINT "/file". */
#define M5_SD_MOUNT_POINT "/sdcard"

/* Mount the microSD at M5_SD_MOUNT_POINT. The card may need a few attempts
 * after power-up, so this retries before giving up. On ESP_OK *out_card holds
 * the mounted card (hand it back to m5_sd_unmount); on failure nothing is left
 * mounted and the last error is returned. */
esp_err_t m5_sd_mount(sdmmc_card_t **out_card);

/* Unmount the card from m5_sd_mount. The SPI bus stays initialized for later
 * mounts. */
void m5_sd_unmount(sdmmc_card_t *card);

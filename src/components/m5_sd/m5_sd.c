#include "m5_sd.h"

#include "esp_log.h"
#include "esp_vfs_fat.h"
#include "driver/spi_master.h"
#include "driver/sdspi_host.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "m5_sd";

/* PaperS3 microSD is on its own SPI2 bus, independent of the EPD (which is a
 * raw parallel panel on PaperS3). The M5Paper reference target shared SPI3 with
 * the IT8951; this backend does not. */
#define SD_HOST    SPI2_HOST
#define SD_CS_GPIO GPIO_NUM_47
#define SD_CLK     GPIO_NUM_39
#define SD_MOSI    GPIO_NUM_38
#define SD_MISO    GPIO_NUM_40

#define SD_MOUNT_ATTEMPTS 4
#define SD_RETRY_DELAY_MS 40

static bool s_bus_inited;

static esp_err_t sd_bus_init(void)
{
    if (s_bus_inited)
        return ESP_OK;

    const spi_bus_config_t bus_cfg = {
        .mosi_io_num     = SD_MOSI,
        .miso_io_num     = SD_MISO,
        .sclk_io_num     = SD_CLK,
        .quadwp_io_num   = -1,
        .quadhd_io_num   = -1,
        .max_transfer_sz = 4000,
    };

    esp_err_t err = spi_bus_initialize(SD_HOST, &bus_cfg, SDSPI_DEFAULT_DMA);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "SPI2 bus init failed: %s", esp_err_to_name(err));
        return err;
    }
    s_bus_inited = true;
    return ESP_OK;
}

esp_err_t m5_sd_mount(sdmmc_card_t **out_card)
{
    if (out_card) *out_card = NULL;

    esp_err_t err = sd_bus_init();
    if (err != ESP_OK)
        return err;

    sdmmc_host_t host = SDSPI_HOST_DEFAULT();
    host.slot = SD_HOST;

    sdspi_device_config_t slot = SDSPI_DEVICE_CONFIG_DEFAULT();
    slot.gpio_cs = SD_CS_GPIO;
    slot.host_id = SD_HOST;

    esp_vfs_fat_sdmmc_mount_config_t mcfg = {
        .format_if_mount_failed = false,
        .max_files              = 4,  /* ROM + config + installer/backup */
        .allocation_unit_size   = 0,
    };

    sdmmc_card_t *card = NULL;
    err = ESP_FAIL;
    for (int attempt = 0; attempt < SD_MOUNT_ATTEMPTS; attempt++) {
        err = esp_vfs_fat_sdspi_mount(M5_SD_MOUNT_POINT, &host, &slot, &mcfg, &card);
        if (err == ESP_OK) break;
        ESP_LOGW(TAG, "SD mount attempt %d/%d failed: %s",
                 attempt + 1, SD_MOUNT_ATTEMPTS, esp_err_to_name(err));
        vTaskDelay(pdMS_TO_TICKS(SD_RETRY_DELAY_MS));
    }
    if (err != ESP_OK) return err;

    if (out_card) *out_card = card;
    return ESP_OK;
}

void m5_sd_unmount(sdmmc_card_t *card)
{
    esp_vfs_fat_sdcard_unmount(M5_SD_MOUNT_POINT, card);
}

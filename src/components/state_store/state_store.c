#include "state_store.h"

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "bus.h"
#include "m5_sd.h"

static const char *TAG = "state";

#define ST_DIR    M5_SD_MOUNT_POINT "/state"
#define ST_SLOT_A ST_DIR "/ram.a"
#define ST_SLOT_B ST_DIR "/ram.b"

#define ST_MAGIC   0x4D415244u   /* "DRAM" */
#define ST_VERSION 1

/* Little-endian on the card (both ends are Xtensa); the header is validated
 * field by field, so a layout change bumps ST_VERSION and old images are simply
 * ignored (falls back to a cold boot). */
typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t hdr_bytes;
    uint32_t ram_bytes;
    uint32_t rom_crc;    /* CRC32 of the ROM: a different ROM invalidates it */
    uint32_t seq;
    uint32_t crc;        /* CRC32 of the RAM payload that follows */
    uint32_t flags;      /* reserved (bit 0 reserved for "boot verified") */
    uint32_t reserved[2];
} st_hdr_t;

static const char *const ST_PATHS[2] = { ST_SLOT_A, ST_SLOT_B };

static uint32_t s_crc_table[256];
static bool     s_crc_ready;
static uint32_t s_last_seq;

const char *state_store_result_str(state_store_result_t r)
{
    switch (r) {
    case STATE_OK:       return "ok";
    case STATE_NO_SD:    return "no SD card";
    case STATE_NO_IMAGE: return "no image";
    case STATE_BAD_IMAGE:return "bad image";
    case STATE_IO:       return "I/O error";
    }
    return "?";
}

uint32_t state_store_last_seq(void) { return s_last_seq; }

/* ---- CRC32 (reflected, 0xEDB88320; the usual zip/ethernet polynomial) ---- */

static void crc_init(void)
{
    if (s_crc_ready) return;
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int k = 0; k < 8; k++)
            c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        s_crc_table[i] = c;
    }
    s_crc_ready = true;
}

static uint32_t crc32_buf(const uint8_t *p, size_t n)
{
    crc_init();
    uint32_t c = 0xFFFFFFFFu;
    while (n--)
        c = s_crc_table[(c ^ *p++) & 0xFFu] ^ (c >> 8);
    return ~c;
}

/* ---- slot headers ---- */

static bool read_header(const char *path, st_hdr_t *h)
{
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    size_t n = fread(h, 1, sizeof(*h), f);
    fclose(f);
    return n == sizeof(*h)
        && h->magic == ST_MAGIC
        && h->version == ST_VERSION
        && h->hdr_bytes == (uint16_t)sizeof(*h)
        && h->ram_bytes == (uint32_t)BUS_RAM_SIZE;
}

/* ---- load ---- */

state_store_result_t state_store_load_ram(void)
{
    sdmmc_card_t *card = NULL;
    if (m5_sd_mount(&card) != ESP_OK) {
        ESP_LOGW(TAG, "no SD card; cold boot");
        return STATE_NO_SD;
    }

    st_hdr_t hdr[2];
    bool valid[2];
    for (int i = 0; i < 2; i++)
        valid[i] = read_header(ST_PATHS[i], &hdr[i]);

    int order[2] = { 0, 1 };
    if (valid[0] && valid[1] && hdr[1].seq > hdr[0].seq) {
        order[0] = 1;
        order[1] = 0;
    }

    uint8_t *ram = bus_ram_ptr();
    state_store_result_t res = valid[0] || valid[1] ? STATE_BAD_IMAGE : STATE_NO_IMAGE;

    /* A snapshot is only meaningful for the same ROM: the storage heap layout
     * and every absolute local ID come from it. */
    const uint32_t rom_crc = crc32_buf(bus_rom_ptr(), bus_rom_size());

    for (int k = 0; k < 2; k++) {
        int i = order[k];
        if (!valid[i]) continue;
        if (hdr[i].rom_crc != rom_crc) {
            ESP_LOGW(TAG, "slot %s was saved with a different ROM; skipping",
                     ST_PATHS[i]);
            continue;
        }

        FILE *f = fopen(ST_PATHS[i], "rb");
        if (!f) continue;
        if (fseek(f, (long)sizeof(st_hdr_t), SEEK_SET) != 0) { fclose(f); continue; }
        size_t n = fread(ram, 1, BUS_RAM_SIZE, f);
        fclose(f);
        if (n != (size_t)BUS_RAM_SIZE) {
            ESP_LOGW(TAG, "slot %s short read (%u/%u); trying next",
                     ST_PATHS[i], (unsigned)n, (unsigned)BUS_RAM_SIZE);
            continue;
        }
        uint32_t crc = crc32_buf(ram, BUS_RAM_SIZE);
        if (crc != hdr[i].crc) {
            ESP_LOGW(TAG, "slot %s CRC %08lX != %08lX; trying next",
                     ST_PATHS[i], (unsigned long)crc, (unsigned long)hdr[i].crc);
            continue;
        }
        s_last_seq = hdr[i].seq;
        ESP_LOGI(TAG, "resumed RAM image: seq=%lu, %u bytes, from %s",
                 (unsigned long)hdr[i].seq, (unsigned)BUS_RAM_SIZE, ST_PATHS[i]);
        res = STATE_OK;
        break;
    }

    if (res != STATE_OK) {
        /* Whatever we just read (or failed to read) left the RAM dirty. Put it
         * back to its power-on contents so the caller's cold path is valid. */
        bus_ram_cold_clear();
        if (res == STATE_BAD_IMAGE)
            ESP_LOGW(TAG, "no valid RAM image; cold boot");
    }

    m5_sd_unmount(card);
    return res;
}

/* ---- save ---- */

state_store_result_t state_store_save_ram(void)
{
    sdmmc_card_t *card = NULL;
    if (m5_sd_mount(&card) != ESP_OK) {
        ESP_LOGW(TAG, "no SD card; state not saved");
        return STATE_NO_SD;
    }
    mkdir(ST_DIR, 0777);   /* harmless if it already exists */

    st_hdr_t hdr[2];
    bool valid[2];
    for (int i = 0; i < 2; i++)
        valid[i] = read_header(ST_PATHS[i], &hdr[i]);

    uint32_t max_seq = 0;
    for (int i = 0; i < 2; i++)
        if (valid[i] && hdr[i].seq > max_seq) max_seq = hdr[i].seq;

    /* Target the slot that is NOT the newest: a torn write then still leaves the
     * previous good image in the other slot. */
    int target;
    if (!valid[0])      target = 0;
    else if (!valid[1]) target = 1;
    else                target = (hdr[0].seq <= hdr[1].seq) ? 0 : 1;

    st_hdr_t out;
    memset(&out, 0, sizeof(out));
    out.magic     = ST_MAGIC;
    out.version   = ST_VERSION;
    out.hdr_bytes = (uint16_t)sizeof(out);
    out.ram_bytes = (uint32_t)BUS_RAM_SIZE;
    out.rom_crc   = crc32_buf(bus_rom_ptr(), bus_rom_size());
    out.seq       = max_seq + 1;
    out.crc       = crc32_buf(bus_ram_ptr(), BUS_RAM_SIZE);

    char tmp[64];
    snprintf(tmp, sizeof(tmp), "%s.tmp", ST_PATHS[target]);

    const int64_t t0 = esp_timer_get_time();
    FILE *f = fopen(tmp, "wb");
    if (!f) {
        ESP_LOGE(TAG, "open %s failed", tmp);
        m5_sd_unmount(card);
        return STATE_IO;
    }

    bool written = fwrite(&out, 1, sizeof(out), f) == sizeof(out)
                && fwrite(bus_ram_ptr(), 1, BUS_RAM_SIZE, f) == BUS_RAM_SIZE;
    if (fclose(f) != 0) written = false;

    if (written) {
        /* rename() cannot replace an existing name on FATFS. Removing the old
         * target first still leaves the OTHER slot valid if power is lost here. */
        remove(ST_PATHS[target]);
        if (rename(tmp, ST_PATHS[target]) != 0) written = false;
    }
    if (!written) {
        remove(tmp);
        m5_sd_unmount(card);
        ESP_LOGE(TAG, "state save failed (slot %d)", target);
        return STATE_IO;
    }

    m5_sd_unmount(card);   /* flush FAT/directory entries to the card */
    s_last_seq = out.seq;
    ESP_LOGI(TAG, "saved RAM image: seq=%lu, %u bytes, slot %d (%lld ms)",
             (unsigned long)out.seq, (unsigned)BUS_RAM_SIZE, target,
             (long long)((esp_timer_get_time() - t0) / 1000));
    return STATE_OK;
}

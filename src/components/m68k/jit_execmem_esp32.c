/* jit_execmem_esp32.c — executable-memory backend for Espressif Xtensa SoCs
 * (classic ESP32 LX6 and ESP32-S3 LX7).
 *
 * g_code (returned to the caller as the cache base) is an EXECUTABLE
 * (instruction-bus) address. Instructions and data live at different addresses
 * in internal D/IRAM, so code is written through the DATA alias of each word's
 * instruction address (esp_ptr_diram_iram_to_dram). On the classic ESP32 the two
 * aliases are additionally word-inverted, which the helper accounts for
 * (SOC_DIRAM_INVERTED = 1); on the S3 they differ only by a constant offset.
 *
 * Where the cache comes from differs by chip:
 *  - classic ESP32: heap_caps_malloc(MALLOC_CAP_EXEC) carves it out of D/IRAM.
 *  - ESP32-S3: the device enables CONFIG_ESP_SYSTEM_MEMPROT by default, which
 *    removes the executable heap (CONFIG_HEAP_HAS_EXEC_HEAP=n), so
 *    MALLOC_CAP_EXEC does not even exist. The pool is therefore reserved
 *    statically in internal DRAM (.bss) and executed via its DIRAM instruction
 *    alias, which is mapped executable regardless of section placement.
 *
 * IRAM tolerates only 32-bit stores, so the finished block is word-copied in
 * (see backend_finalize). g_diram is the only state kept here; the cache
 * base/size and the segmented-ring policy over it live in the neutral
 * m68k_jit_cache.c. */

#include <stdint.h>
#include <stddef.h>
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_memory_utils.h"
#include "esp_log.h"
#include "jit_execmem.h"

static const char *TAG = "m68kjit";

/* A failing exec probe faults before any task can react, so a wrong assumption
 * about executable memory would reboot-loop the device. Keep an attempt counter
 * in RTC (no-init) memory: two consecutive failures disable the JIT for the rest
 * of the boot and the interpreter runs. A power cycle clears the RTC domain and
 * allows another attempt.
 *
 * The magic embeds a probe generation: bump it whenever the probe itself
 * changes, otherwise a stale fail counter (RTC survives a flash reset) would
 * keep the fixed build from ever trying the JIT. */
#define PROBE_GUARD_MAGIC 0x4A495431u   /* "JIT1": generation 1 of the probe */
RTC_NOINIT_ATTR static uint32_t s_probe_magic;
RTC_NOINIT_ATTR static uint32_t s_probe_fails;

static bool probe_may_run(void)
{
    if (s_probe_magic != PROBE_GUARD_MAGIC) {
        s_probe_magic = PROBE_GUARD_MAGIC;
        s_probe_fails = 0;
    }
    if (s_probe_fails >= 2) {
        ESP_LOGE(TAG, "exec probe failed %u boots in a row; JIT stays off "
                      "(power-cycle to retry)", (unsigned)s_probe_fails);
        return false;
    }
    s_probe_fails++;
    return true;
}

static void probe_passed(void)
{
    s_probe_fails = 0;
}

#if defined(CONFIG_IDF_TARGET_ESP32S3)
/* Smaller than the classic ESP32 pool but comfortably above the measured
 * working set: the internal DIRAM also backs every FreeRTOS task stack and DMA
 * descriptor, and the boot log reports ~190 KB of internal heap free after this
 * reserve (96 KB), so there is headroom. 8 segments x 12 KB keeps the block
 * eviction count near zero while resident. */
#define JIT_CACHE_BYTES (96 * 1024)
static uint32_t s_pool[JIT_CACHE_BYTES / 4] __attribute__((aligned(16)));
#else
#define JIT_CACHE_BYTES (104 * 1024)    /* design size; shrinks if EXEC heap is tighter */
#endif

static bool g_diram;            /* true => write via the data alias */

void jit_exec_write_word(uint32_t instr_addr, uint32_t w)
{
    volatile uint32_t *p = g_diram
        ? (volatile uint32_t *)esp_ptr_diram_iram_to_dram((void *)(uintptr_t)instr_addr)
        : (volatile uint32_t *)(uintptr_t)instr_addr;
    *p = w;
}

void jit_exec_icache_sync(void)
{
    __asm__ __volatile__("isync");
}

#if defined(__XTENSA__)
/* Executability probe: write `int f(void) { return 42; }`, call it, and check
 * the result. Guards against an address-aliasing or cache-coherency mistake
 * turning a bad execmem assumption into a crash on the first translated block:
 * if the probe fails the JIT simply stays disabled and the interpreter runs.
 *
 * Bytes rather than pre-packed words, because the 24-bit Xtensa encoding is
 * easy to get wrong by hand (a mis-placed nibble turns `movi` into a 16-bit
 * load and faults). With entry's immediates as MSB, little-endian instruction
 * words read:
 *   36 41 00   entry a1, 32
 *   22 A0 2A   movi  a2, 42     // (0xA << 12) | (42 << 16) | (2 << 4) | 2
 *   1D F0      retw.n
 */
static bool exec_probe(uint8_t *code)
{
    static const uint8_t probe_code[8] = {
        0x36, 0x41, 0x00, 0x22, 0xA0, 0x2A, 0x1D, 0xF0,
    };

    for (int i = 0; i < 8; i += 4) {
        uint32_t w = (uint32_t)probe_code[i]
                   | ((uint32_t)probe_code[i + 1] << 8)
                   | ((uint32_t)probe_code[i + 2] << 16)
                   | ((uint32_t)probe_code[i + 3] << 24);
        jit_exec_write_word((uint32_t)(uintptr_t)code + (uint32_t)i, w);
    }
    jit_exec_icache_sync();

    int (*fn)(void) = (int (*)(void))(void *)code;
    int v = fn();
    return v == 42;
}
#endif

jit_exec_region_t jit_exec_alloc(size_t min_bytes)
{
    jit_exec_region_t r = { NULL, 0 };

#if defined(CONFIG_IDF_TARGET_ESP32S3)
    if (min_bytes > JIT_CACHE_BYTES) {
        ESP_LOGE(TAG, "static exec pool %uB < worst-case need %uB",
                 (unsigned)JIT_CACHE_BYTES, (unsigned)min_bytes);
        return r;
    }
    if (!esp_ptr_in_diram_dram(s_pool)) {
        ESP_LOGE(TAG, "exec pool landed outside internal DRAM (%p); JIT disabled",
                 (void *)s_pool);
        return r;
    }
    uint8_t *iram = (uint8_t *)esp_ptr_diram_dram_to_iram(s_pool);
    g_diram = true;                    /* writes go through the DRAM alias */
    if (!probe_may_run())
        return r;
    ESP_LOGI(TAG, "JIT exec pool: %uKB static, dram %p / iram %p",
             (unsigned)(JIT_CACHE_BYTES / 1024), (void *)s_pool, (void *)iram);

#if defined(__XTENSA__)
    if (!exec_probe(iram)) {
        ESP_LOGE(TAG, "exec probe failed (iram %p); JIT disabled", (void *)iram);
        return r;
    }
    probe_passed();
#endif

    r.base = iram;
    r.size = JIT_CACHE_BYTES;
    ESP_LOGI(TAG, "internal heap free after JIT reserve: %u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    return r;
#else
    /* Floor the allocation so every segment can hold one worst-case block; below
     * this the JIT would "succeed" but silently drop every block too big for a
     * segment. Better to fail here and fall back cleanly to the interpreter. */
    size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_EXEC);
    ESP_LOGI(TAG, "EXEC heap: total free=%u, largest block=%u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_EXEC), (unsigned)largest);
    size_t want = JIT_CACHE_BYTES;
    if (want > largest) want = (largest > min_bytes) ? (largest - 4096) : 0;

    uint8_t *code = NULL;
    while (want >= min_bytes) {
        code = heap_caps_malloc(want, MALLOC_CAP_EXEC);
        if (code && esp_ptr_executable(code)) break;
        if (code) { heap_caps_free(code); code = NULL; }
        want -= 8192;
    }
    if (!code) {
        ESP_LOGE(TAG, "exec cache alloc failed (largest EXEC blk=%u, need >=%u)",
                 (unsigned)largest, (unsigned)min_bytes);
        return r;
    }

    g_diram = esp_ptr_in_diram_iram(code);

#if defined(__XTENSA__)
    if (!probe_may_run()) {
        heap_caps_free(code);
        return r;
    }
    if (!exec_probe(code)) {
        ESP_LOGE(TAG, "exec probe failed (code %p, diram=%d); JIT disabled",
                 code, (int)g_diram);
        heap_caps_free(code);
        return r;
    }
    probe_passed();
#endif

    r.base = code;
    r.size = (int)want;
    ESP_LOGI(TAG, "JIT exec cache: %dKB @ %p (%s)",
             (int)want / 1024, code,
             g_diram ? "D/IRAM data-alias writes" : "linear IRAM");
    return r;
#endif
}

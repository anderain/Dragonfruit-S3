#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_heap_caps.h"
#include "esp_sleep.h"
#include "driver/gpio.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"

#include "m68k.h"
#include "bus.h"
#include "dragonball.h"
#include "display.h"
#include "input.h"
#include "debug_console.h"
#include "serial_bridge.h"
#include "rom_loader.h"
#include "layout.h"
#include "palm_config.h"
#include "installer.h"
#include "backup.h"
#include "state_store.h"
#include "hostui.h"

static const char *TAG = "emu";

/* M1 display bring-up: initialize the PaperS3 panel and show a message, then
 * halt before touching the SD card or the emulator. Set to 0 for the normal
 * Palm OS boot once the panel backend has been verified on hardware. */
#ifndef DFRUIT_DISPLAY_SMOKE_TEST
#define DFRUIT_DISPLAY_SMOKE_TEST 0
#endif

m68k_cpu_t *cpup;
#define cpu (*cpup)
static volatile uint32_t total_cycles = 0;

/* M5Paper middle button = GPIO38 (active-low, external pull-up): the power/
 * wake-sleep button and the light-sleep wake source. */
#define PIN_BTN_POWER  GPIO_NUM_38
#define POWER_HOLD_MS  1000     /* >=1s hold to wake from light sleep */

/* MC68EZ328 core clock. The IIIx clocks the DragonBall EZ at 16.58 MHz; the cpu
 * task runs CYCLES_PER_BATCH (~1 ms of emulated time) per iteration and reports
 * the live "% of real" readout against CPU_MHZ. */
#define CPU_HZ            16580000
#define CPU_MHZ           16.58
#define CYCLES_PER_BATCH  (CPU_HZ / 1000)   /* ~1 ms of emulated time */

/* Hold serial pass-through across a brief UARTEN drop so the ROM's mid-open
 * reconfigure blips (UARTEN low for ~tens of ms) don't tear the bridge down. */
#define SERIAL_OFF_DEBOUNCE_MS  250

/* Light-sleep coordination. The CPU task is the sole sleep driver; before it
 * calls esp_light_sleep_start() it asks the display + input tasks to park at a
 * loop boundary (so neither is mid SPI/I2C) and waits for both to acknowledge
 * via the event group. */
static volatile bool      esp32_powersave_requested = false;
static volatile bool      display_park_requested = false;   /* menu drawing: display only */
static EventGroupHandle_t park_eg = NULL;

/* Panel-refresh gate (toggled by the `disp on|off` debug-console command). When
 * off, the display task blanks the e-ink once and then stops refreshing it — used
 * during long-running tests to spare e-ink wear while the emulator and the
 * serial console keep running. Default on. */
volatile bool g_display_enabled = true;

/* One-shot e-ink waveform timing benchmark (debug-console `wavetime`). Set by
 * the console; serviced by the display task (the sole IT8951 SPI owner) which
 * runs display_run_waveform_benchmark() and clears it. */
volatile bool g_wave_benchmark_request = false;
#define PARK_DISPLAY  (1 << 0)
#define PARK_INPUT    (1 << 1)
#define PARK_ALL      (PARK_DISPLAY | PARK_INPUT)

/* --- PDB/PRC auto-install (components/installer) ---------------------------
 * Files in /install on the SD are buffered into PSRAM at boot and installed by
 * the cpu task (via the shared installer_pump) once the OS is up. All of the
 * install runtime state lives in one struct (install_runtime_t, see installer.h):
 * the cpu task is the sole writer of every field except `force` (the console's
 * `install now`), which is why only `force` is volatile. The warm-reset request
 * is intentionally a separate flag — it is not install state (the `reset` console
 * command drives it too). */
install_runtime_t g_install = { .last = INSTALLER_OK };
volatile bool g_warm_reset_request = false;        /* console "reset" / batch reset-after-install */

/* --- Backup / restore (components/installer backup engine) -----------------
 * The console requests a backup or restore by writing g_backup.arg then setting
 * a request flag; the cpu task (sole CPU-state writer) services it between
 * batches, parking the display+input tasks for the SD window — exactly like the
 * warm reset. Only the two request booleans + arg cross threads; the rest is
 * cpu-task-private and read racily by `backup status`. */
backup_runtime_t g_backup = { .last = BACKUP_OK };

/* M5 "suspend to SD": the console's `save` command sets this; the cpu task (the
 * sole writer of emulated RAM) services it when the emulated CPU is stopped so
 * the storage heap is not mid-update. */
volatile bool g_state_save_request = false;

/* Host UI bar actions (input.c -> tasks). The cpu task services menu/resume/
 * power; the display task services refresh. g_host_menu_active is read by the
 * input task to turn any tap into "resume", and g_emu_paused gates the batch
 * loop. */
volatile bool g_host_menu_req = false;
volatile bool g_host_resume_req = false;
volatile bool g_host_power_req = false;
volatile bool g_host_refresh_req = false;
volatile bool g_host_menu_active = false;
static volatile bool g_emu_paused = false;

/* Host menu runtime (MENU overlay + /install browser). The page state/renderer
 * live in components/hostui. These buffers are deliberately PSRAM-backed: their
 * ~8 KB used to sit in internal .bss and shrank the internal heap enough that
 * the 16 KB CPU task stack could no longer be allocated (a silent boot failure:
 * the emulated Palm never ran and the display waited for a framebuffer forever). */
static hostui_t *g_ui = NULL;
static uint8_t  *g_menu_fb = NULL;
static uint8_t  *g_menu_img = NULL;
static size_t    g_menu_img_size = 0;
static uint8_t   g_menu_fast_draws = 0;
static install_dir_entry_t *g_menu_scan = NULL;

/* Restore lifecycle (cpu task only): a restore that touched any DB must reboot
 * before the OS can use the new databases, and the resulting RAM must be
 * committed to /state after the reboot so a later reset does not load the
 * pre-restore snapshot and silently undo the restore. */
static bool g_restore_reboot_pending = false;
static bool g_post_restore_save = false;

/* Yield hook the installer calls every 32 records so a large .pdb install can't
 * starve the core-1 idle task past the 5 s task-watchdog window. */
static void installer_yield_cb(void) { vTaskDelay(1); }

/* Big-endian stores into the raw RAM image at a byte offset (wb16/wb32 from bus.h). */
static void ram_w32(uint8_t *r, uint32_t off, uint32_t v) { wb32(r + off, v); }
static void ram_w16(uint8_t *r, uint32_t off, uint16_t v) { wb16(r + off, v); }

#define SAFE_RTE_ADDR 0x001F0100

static void setup_exception_vectors(void)
{
    uint8_t *ram = bus_ram_ptr();
    ram_w16(ram, SAFE_RTE_ADDR, 0x4E73);
    for (int vec = 2; vec < 256; vec++)
        ram_w32(ram, vec * 4, SAFE_RTE_ADDR);
}

/* Enqueue a key via the ROM's EvtEnqueueKey trap (0xA12D), resolved live from
 * the trap table (globals + selector*4), and wake the CPU to drain it. MUST run
 * on the cpu_task — the sole writer of CPU state. Returns the resolved handler
 * address, or 0 if the trap table isn't ready. Shared by the Home/Power buttons
 * and the debug console's key injection. */
static uint32_t inject_key_event(uint16_t ascii, uint16_t keycode, uint16_t modifiers)
{
    uint8_t *r = bus_ram_ptr();
    #define RDK(off) (((uint32_t)r[(off)]<<24)|((uint32_t)r[(off)+1]<<16)| \
                      ((uint32_t)r[(off)+2]<<8)|r[(off)+3])
    uint32_t globals = RDK(0x122);
    if (!globals || globals + 0x12D*4 + 4 >= BUS_RAM_SIZE) return 0;
    uint32_t h = RDK(globals + 0x12D*4);   /* EvtEnqueueKey A12D */
    #undef RDK
    if (!bus_addr_in_rom(h)) return 0;
    cpu.regs.stopped = false;              /* ensure awake to drain the event */
    m68k_key_enqueue(&cpu, h, ascii, keycode, modifiers);
    return h;
}

/* Wake the emulated Palm from its PLL-off STOP by pulsing the scanned-matrix
 * POWER key — the only authentic wake source. Runs inline on the CPU task (the
 * sole writer of CPU state) and mirrors the cpu_task batch step.
 *
 * Crucially we do NOT clear cpu.regs.stopped ourselves: the m68k STOP idle loop
 * (m68k.c) must see INT_KB pending via irq_callback, clear 'stopped', run the
 * resume_callback (db_cpu_resume clears DISPLL), and TAKE the KB interrupt so
 * the ROM's wake ISR runs. Forcing 'stopped=false' here skips the ISR and runs
 * the post-STOP instruction raw, which crashes the ROM (bad PC). */
static void wake_emulated_device(void)
{
    db_kbd_set(KBD_KEY_POWER, true);
    /* Hold the matrix POWER key through the FULL ROM wake sequence (~60 ms,
     * matching the verified console power_matrix_pulse). Do NOT gate on
     * db_is_asleep(): DISPLL clears at the very first instant of wake, long
     * before HwrSleep finishes consuming the key. Releasing that early leaves a
     * stray vchrHardPower press that the now-awake OS reads as a sleep request,
     * which re-sleeps the device immediately (toggle loop). */
    for (int i = 0; i < 130; i++) {        /* ~520k cycles ~= 60 ms */
        m68k_execute(&cpu, 4000);          /* idle loop takes INT_KB */
        db_timer_advance(4000);
        m68k_set_irq(&cpu, db_interrupt_pending_level());
    }
    db_kbd_set(KBD_KEY_POWER, false);
    for (int i = 0; i < 20; i++) {         /* let the key-up register */
        m68k_execute(&cpu, 4000);
        db_timer_advance(4000);
        m68k_set_irq(&cpu, db_interrupt_pending_level());
    }
}

/* Ask the display + input tasks to park at a loop boundary and wait for both to
 * ack, so neither is mid SPI/I2C (nor mid-read of db) while the cpu task does
 * something disruptive. Returns true if both parked within the timeout; on
 * failure it clears the request so any partially-parked task resumes. Shared by
 * the light-sleep path and the warm reset. MUST be called from the cpu task. */
static bool park_io_tasks(uint32_t timeout_ms)
{
    if (!park_eg) return false;
    xEventGroupClearBits(park_eg, PARK_ALL);
    esp32_powersave_requested = true;
    EventBits_t b = xEventGroupWaitBits(park_eg, PARK_ALL, pdFALSE, pdTRUE,
                                        pdMS_TO_TICKS(timeout_ms));
    if ((b & PARK_ALL) != PARK_ALL) {
        esp32_powersave_requested = false;     /* let a partially-parked task resume */
        return false;
    }
    return true;
}

/* Release the display + input tasks parked by park_io_tasks. */
static void unpark_io_tasks(void)
{
    esp32_powersave_requested = false;
    if (park_eg) xEventGroupClearBits(park_eg, PARK_ALL);
}

/* Park only the display task for a menu redraw. The input task keeps sampling
 * so taps during the ~0.3 s e-ink push are queued instead of lost. MUST be
 * called from the cpu task. */
static bool park_display_task(uint32_t timeout_ms)
{
    if (!park_eg) return false;
    xEventGroupClearBits(park_eg, PARK_DISPLAY);
    display_park_requested = true;
    EventBits_t b = xEventGroupWaitBits(park_eg, PARK_DISPLAY, pdFALSE, pdTRUE,
                                        pdMS_TO_TICKS(timeout_ms));
    if (!(b & PARK_DISPLAY)) {
        display_park_requested = false;
        return false;
    }
    return true;
}

static void unpark_display_task(void)
{
    display_park_requested = false;
    if (park_eg) xEventGroupClearBits(park_eg, PARK_DISPLAY);
}

/* Warm ("soft") reset core, driven from the cpu task (the sole CPU-state writer):
 * re-init the EZ328 peripherals and re-run the 68k reset vector WITHOUT clearing RAM,
 * so storage databases survive and the ROM warm-boots. ASSUMES the display+input tasks
 * are already parked — dragonball_init memsets db (transiently zeroing the LCD
 * framebuffer address), so the display task must not be mid-read. The JIT exec cache
 * stays valid because the ROM is unchanged. */
static void warm_reset_core(void)
{
    ESP_LOGI(TAG, "warm reset: rebooting emulated Palm (RAM/databases preserved)");
    dragonball_init();
    m68k_warm_reset(&cpu);
    m68k_set_irq(&cpu, db_interrupt_pending_level());
}

/* Warm reset for callers that are NOT already parked: the `reset` console command and
 * the install reset-after-install path (both via g_warm_reset_request). Parks the I/O
 * tasks across the reset, then unparks; proceeds even on a park timeout — the user-
 * visible reset matters more than a rare torn read. (battery_task is not parked,
 * matching the sleep path; its db writes are benign and re-issued each cycle, and the
 * ADS7846 battery sample is a spi.c file-static dragonball_init does NOT clear, so the
 * warm reboot can't trip the low-battery shutdown.) The backup/restore paths instead
 * call warm_reset_core directly inside their existing park window (see run_br_engine),
 * which avoids an unpark-then-repark that the just-woken tasks can't ack in time. */
static void do_warm_reset(void)
{
    if (!park_io_tasks(1000))
        ESP_LOGW(TAG, "warm reset: I/O tasks did not park in time; proceeding anyway");
    warm_reset_core();
    unpark_io_tasks();
}

/* Readiness gate shared by the console (run_sd_op) and button (run_br_with_confirm)
 * backup/restore paths: both drive Palm ROM traps, so the OS must be up and the
 * dynamic heap functional. Backup verifies the enumerate/read traps (backup_os_ready),
 * restore the install traps (installer_os_ready); both then probe the heap. */
static bool run_br_ready(bool restore)
{
    /* UIInitialize is the authoritative gate: the dispatch table resolves earlier,
     * so probing the heap before the OS finishes UI init can corrupt it. */
    if (db_is_asleep() || !m68k_ui_initialized()) return false;
    bool ready = restore ? installer_os_ready() : backup_os_ready();
    return ready && installer_probe_heap(&cpu);
}

/* Run the backup/restore engine with the display+input tasks ALREADY parked (the SD
 * shares the display SPI bus), tally the result into g_backup, and decide whether the
 * emulated Palm must warm-reset. Shared by run_sd_op and run_br_with_confirm so the
 * load-bearing reset decision lives in exactly one place. Returns the engine result.
 *
 * A restore swaps databases the live OS may still reference by a cached LocalID (e.g.
 * Saved Preferences) -> dangling refs -> "Invalid chunk ptr"/"Chunk under-locked"
 * crashes on the next access. So after a restore that touched ANY database we warm-
 * reset (serviced just after, in cpu_task) to rebuild the dynamic heap and re-read
 * every DB fresh. We key on ok>0 || fail>0 (not just ok>0) because
 * installer_install_image deletes the existing DB BEFORE recreating it and only rolls
 * back the NEW db on failure — a delete-then-fail (counted in fail) still mutated
 * storage and must reset. The restore runs entirely in cpu-task trap subcalls, so the
 * OS event loop never executes between the DB swap and the reset. We're already parked,
 * so do the reset INLINE (warm_reset_core) rather than via g_warm_reset_request: that
 * deferred path would unpark then immediately re-park, which the just-woken I/O tasks
 * can't ack within do_warm_reset's 1 s window ("I/O tasks did not park in time"). */
static backup_result_t run_br_engine(bool restore, const char *name,
                                     bool defer_reset)
{
    const char *what = restore ? "restore" : "backup";
    g_backup.phase = BR_RUNNING;
    int ok = 0, fail = 0, skipped = 0;
    bool need_reset = false;
    backup_result_t r = restore
        ? backup_restore_from_sd(&cpu, name, &ok, &fail, &need_reset)
        : backup_run_to_sd(&cpu, name, &ok, &fail, &skipped);
    g_backup.ok = ok; g_backup.fail = fail; g_backup.skipped = skipped;
    g_backup.last = r; g_backup.phase = BR_DONE;
    ESP_LOGI(TAG, "%s complete: %d ok, %d failed, %d skipped (%s)%s",
             what, ok, fail, skipped, backup_result_str(r),
             (restore && defer_reset && (need_reset || ok > 0 || fail > 0))
                 ? " — reset deferred" : "");
    if (restore && (need_reset || ok > 0 || fail > 0)) {
        if (!defer_reset) {
            warm_reset_core();         /* tasks already parked by the caller */
            g_post_restore_save = true; /* commit the restored RAM after boot */
        }
    }
    return r;
}

/* Service a console-requested backup or restore (BR_REQ_BACKUP/BR_REQ_RESTORE),
 * filtered by `name` (a snapshot of g_backup.arg; NULL/"" = all). Runs on the cpu
 * task. Readiness-gated, then parks the display+input tasks across the SD window
 * (shared SPI bus); on a park timeout it ABORTS as busy rather than racing a
 * concurrent IT8951 transaction (mirroring maybe_enter_light_sleep). The engine call
 * + tally + warm-reset decision are shared with the button path via run_br_engine. */
static void run_sd_op(int kind, const char *name)
{
    const bool restore = (kind == BR_REQ_RESTORE);
    const char *what = restore ? "restore" : "backup";

    if (!run_br_ready(restore)) {
        g_backup.last = BACKUP_ERR_NOT_READY;
        g_backup.phase = BR_DONE;
        ESP_LOGW(TAG, "%s: OS not ready", what);
        return;
    }
    if (!park_io_tasks(1000)) {           /* shared SPI bus — do NOT proceed unparked */
        g_backup.last = BACKUP_ERR_BUSY;
        g_backup.phase = BR_DONE;
        ESP_LOGW(TAG, "%s: I/O tasks did not park; aborting (retry)", what);
        return;
    }
    run_br_engine(restore, name, false);
    unpark_io_tasks();
}

/* On-device backup/restore triggered by a >=1s hold of the UP (backup) / DOWN
 * (restore) side button (latched in input.c, drained in cpu_task). Like run_sd_op it
 * runs on the cpu task, but wraps run_br_engine in an on-panel confirmation UI inside a
 * SINGLE park window: a 3..1 countdown the user must keep HOLDING through (releasing
 * cancels — a dead-man's switch, since restore is destructive), then the engine, then a
 * result screen. Every e-ink draw and SD access happens with the display+input tasks
 * parked, so nothing races the shared SPI bus. */
static void run_br_with_confirm(bool restore)
{
    const char *what  = restore ? "RESTORE" : "BACKUP";
    const int   which = restore ? 1 : 0;            /* button to poll: 1=DOWN, 0=UP */

    /* Readiness — surface "not ready" on the panel (there's no serial reader in the
     * field), but only if we can park to draw safely. */
    if (!run_br_ready(restore)) {
        g_backup.last = BACKUP_ERR_NOT_READY;
        g_backup.phase = BR_DONE;
        ESP_LOGW(TAG, "%s: OS not ready", what);
        if (park_io_tasks(1000)) {
            char m[32]; snprintf(m, sizeof(m), "%s\nNOT READY", what);
            display_show_message(m);
            vTaskDelay(pdMS_TO_TICKS(1500));
            display_resume_after_wake();
            unpark_io_tasks();
        }
        return;
    }

    if (!park_io_tasks(1000)) {                     /* shared SPI bus — abort, don't race */
        g_backup.last = BACKUP_ERR_BUSY;
        g_backup.phase = BR_DONE;
        ESP_LOGW(TAG, "%s: I/O tasks did not park; aborting", what);
        return;
    }

    /* Confirm countdown: hold to confirm, release to cancel. Every digit frame uses the
     * fast A2 waveform so the cancel poll starts promptly and the ~3 s feels like 3 s (a
     * GC16 frame would block ~2-5 s before the first poll); the closing result/resume
     * GC16 clears any A2 ghosting. Require a few consecutive not-held samples before
     * cancelling so a contact bounce / momentary lift can't abort the op. */
    bool committed = true;
    for (int n = 3; n >= 1 && committed; n--) {
        char m[32]; snprintf(m, sizeof(m), "%s\n\nHOLD: %d", what, n);
        display_show_message_fast(m);
        int misses = 0;
        for (int t = 0; t < 50; t++) {              /* ~1 s dwell, polling the held button */
            if (!input_button_held(which)) {
                if (++misses >= 3) { committed = false; break; }   /* ~60 ms release debounce */
            } else {
                misses = 0;
            }
            vTaskDelay(pdMS_TO_TICKS(20));
        }
    }
    if (!committed) {
        ESP_LOGI(TAG, "%s cancelled (button released)", what);
        g_backup.phase = BR_IDLE;                   /* not a completed op — keep `backup status` honest */
        display_show_message("CANCELLED");
        vTaskDelay(pdMS_TO_TICKS(1200));
        display_resume_after_wake();
        unpark_io_tasks();
        return;
    }

    /* Run the engine (it mounts/unmounts the SD itself). Show a holding message first
     * since the engine blocks for seconds with no panel update. */
    display_show_message(restore ? "RESTORING\n\nPLEASE WAIT" : "BACKING UP\n\nPLEASE WAIT");
    backup_result_t r = run_br_engine(restore, NULL, false);

    char m[48];
    if (r == BACKUP_OK) snprintf(m, sizeof(m), "%s DONE\n\n%d OK %d FAIL", what, g_backup.ok, g_backup.fail);
    else                snprintf(m, sizeof(m), "%s\nFAILED\n\n%s", what, backup_result_str(r));
    display_show_message(m);                        /* GC16 for clarity */
    vTaskDelay(pdMS_TO_TICKS(2500));

    /* Repaint and release the I/O tasks: a backup returns to the live Palm screen; a
     * restore that warm-reset inside run_br_engine boots fresh on the next batch. The
     * full GC16 forced here is fine — we unpark exactly once (no re-park to race). */
    display_resume_after_wake();
    unpark_io_tasks();
}

/* When the emulated device is in PLL-off sleep, power the ESP32 down into light
 * sleep (preserving RAM/CPU state and PSRAM). Quiesce the display+input tasks,
 * blank the panel, arm the power button as the wake source, and sleep. On a
 * deliberate >=1s button hold, repaint and wake the emulated device; a shorter
 * bump just re-sleeps. Called once per batch from the CPU task. */
static void maybe_enter_light_sleep(void)
{
#if defined(CONFIG_IDF_TARGET_ESP32S3)
    /* PaperS3's power button is owned by the PMS150G power controller, not a
     * plain GPIO like the M5Paper's GPIO38. Keep the emulated Palm's STOP state
     * but do not put the ESP32 into light sleep until the PaperS3 power path is
     * implemented. */
    return;
#endif
    if (!park_eg || !db_is_asleep() || !cpu.regs.stopped)
        return;

    /* Ask display + input to park at a loop boundary, then wait for both acks so
     * neither is mid SPI/I2C when we cut the clocks. */
    if (!park_io_tasks(3000)) {
        ESP_LOGW(TAG, "SLEEP ESP32 abort: tasks did not park");
        return;                            /* retry next batch */
    }

    display_blank_for_sleep();             /* tied to ESP32 power-down, not emu sleep */

    /* The same long-hold that triggered sleep is often still pressing GPIO38 when
     * we get here. Since GPIO38 is the wake source, wait for it to be released
     * first so the tail of the sleep-hold can't immediately bounce us awake.
     * Bounded so a stuck read still lets us sleep. */
    for (int i = 0; i < 150 && gpio_get_level(PIN_BTN_POWER) == 0; i++)
        vTaskDelay(pdMS_TO_TICKS(20));

    esp_sleep_pd_config(ESP_PD_DOMAIN_VDDSDIO, ESP_PD_OPTION_ON);  /* keep PSRAM */
    gpio_wakeup_enable(PIN_BTN_POWER, GPIO_INTR_LOW_LEVEL);
    esp_sleep_enable_gpio_wakeup();

    for (;;) {
        ESP_LOGI(TAG, "SLEEP ESP32 ENTER");
        esp_light_sleep_start();           /* whole SoC halts; resumes here on wake */

        /* Woke because the power button (GPIO38) went low. Require a >=1s hold to
         * treat it as a deliberate wake; otherwise re-sleep (bump rejection). */
        bool held = true;
        for (int i = 0; i < POWER_HOLD_MS / 20; i++) {
            if (gpio_get_level(PIN_BTN_POWER) != 0) { held = false; break; }
            vTaskDelay(pdMS_TO_TICKS(20));
        }
        if (held) break;
        ESP_LOGI(TAG, "SLEEP ESP32 wake bump (<1s) — back to sleep");
    }
    gpio_wakeup_disable(PIN_BTN_POWER);
    ESP_LOGI(TAG, "SLEEP ESP32 WAKE PC=%08lX", (unsigned long)cpu.regs.pc);

    /* Wait for the wake-hold to be released before waking the emulated device,
     * so a still-held button can't bleed into post-wake input polling or bounce
     * the device straight back into the sleep/wake loop. Bounded. */
    for (int i = 0; i < 250 && gpio_get_level(PIN_BTN_POWER) == 0; i++)
        vTaskDelay(pdMS_TO_TICKS(20));

    /* Repaint and wake the emulated device while the display task is still parked
     * (so the silkscreen redraw doesn't race the task's own SPI), then release. */
    display_resume_after_wake();
    wake_emulated_device();
    unpark_io_tasks();
}

/* Host POWER button: persist the emulated RAM, show the status over the Palm
 * screen area, then drop the ESP32 into deep sleep. The PaperS3 has no power
 * button (only the EN/reset pin), so deep sleep is the "off" state; pressing
 * reset boots again and main.c restores the saved RAM. Never returns. */
static void host_power_off(void)
{
    ESP_LOGI(TAG, "POWER button: saving RAM, then deep sleep");
    const bool parked = park_io_tasks(1000);
    if (parked)
        display_show_message("SAVING...\n\nPLEASE WAIT");

    state_store_result_t sr = state_store_save_ram();
    ESP_LOGI(TAG, "power-off state save: %s (seq %lu)",
             state_store_result_str(sr), (unsigned long)state_store_last_seq());

    if (parked) {
        display_show_message(sr == STATE_OK
                             ? "POWER OFF\n\nPRESS RESET\nTO START"
                             : "SAVE FAILED\n\nPOWER OFF");
        vTaskDelay(pdMS_TO_TICKS(1500));
    }
    esp_deep_sleep_start();
}

/* ------------------------------------------------------------------ *
 *  Host menu (MENU overlay + /install browser + PDB/PRC installer)
 *
 *  All of this runs on the cpu task while g_emu_paused is set: the page state
 *  machine is pure (components/hostui), while the SD/install/save side effects
 *  stay here. Only the display task is parked for a redraw; input keeps
 *  sampling so taps are queued rather than lost behind the e-ink push.
 * ------------------------------------------------------------------ */

static void menu_free_pending(void)
{
    if (g_menu_img) {
        heap_caps_free(g_menu_img);
        g_menu_img = NULL;
    }
    g_menu_img_size = 0;
}

/* Render the current page and push it. A2 is used for navigation; every 10th
 * fast frame and all open/close/result frames use GC16 to clear residue. */
static void menu_render(bool clean)
{
    if (!clean && ++g_menu_fast_draws >= 10) clean = true;
    if (clean) g_menu_fast_draws = 0;

    hostui_render(g_ui, g_menu_fb);
    if (!park_display_task(1000)) {
        ESP_LOGW(TAG, "menu: display task did not park; redraw skipped");
        return;
    }
    display_show_screen(g_menu_fb, clean);
    unpark_display_task();
}

static void menu_render_quality(void)
{
    g_menu_fast_draws = 0;
    hostui_render(g_ui, g_menu_fb);
    if (!park_display_task(1000)) {
        ESP_LOGW(TAG, "menu: display task did not park; quality redraw skipped");
        return;
    }
    display_show_screen_quality(g_menu_fb);
    unpark_display_task();
}

static void menu_open(void)
{
    if (g_host_menu_active) return;
    if (!g_ui || !g_menu_fb || !g_menu_scan) {
        ESP_LOGE(TAG, "MENU unavailable (PSRAM buffers not allocated)");
        return;
    }
    g_emu_paused = true;
    g_host_menu_active = true;
    menu_free_pending();

    hostui_enter(g_ui);
    char l3[40], l4[40];
    snprintf(l3, sizeof l3, "JIT %s", g_m68k_accel_mode ? "ON" : "OFF");
    unsigned psram_mb = (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) /
                                   (1024u * 1024u));
    snprintf(l4, sizeof l4, "SEQ %lu PSRAM %uM",
             (unsigned long)state_store_last_seq(), psram_mb);
    hostui_set_about(g_ui, "DRAGONFRUIT-S3", "PALM IIIX 3.1", l3, l4);

    menu_render(true);
    ESP_LOGI(TAG, "menu: emulation paused");
}

static void menu_close(void)
{
    if (g_restore_reboot_pending) {
        ESP_LOGW(TAG, "menu close blocked: restore reboot pending");
        return;
    }
    menu_free_pending();
    g_menu_fast_draws = 0;

    const bool parked = park_display_task(1000);
    if (!parked)
        ESP_LOGW(TAG, "menu: display task did not park on close; restarting repaint anyway");
    display_resume_after_wake();      /* full GC16 frame + bars */
    g_host_menu_active = false;
    g_emu_paused = false;
    if (parked) unpark_display_task();
    ESP_LOGI(TAG, "menu: emulation resumed");
}

static void menu_scan(void)
{
    menu_render(false);               /* the BUSY page set by hostui_tap */

    int n = installer_list_dir("/install", g_menu_scan, HOSTUI_MAX_ENTRIES);
    if (n == -2) {
        hostui_set_result(g_ui, false, "SD ERROR", "CHECK THE CARD", "",
                          HOSTUI_BACK_FILES);
        menu_render(false);
        return;
    }
    if (n < 0) n = 0;                 /* missing /install -> empty list */

    hostui_clear_entries(g_ui);
    int added = 0;
    for (int i = 0; i < n; i++) {
        if (!g_menu_scan[i].installable) continue;
        if (!hostui_add_entry(g_ui, g_menu_scan[i].name, g_menu_scan[i].size))
            break;
        added++;
    }
    hostui_files_ready(g_ui);
    ESP_LOGI(TAG, "menu: %d installable file(s) in /install", added);
    menu_render(false);
}

static void menu_prepare(void)
{
    menu_render(false);

    if (g_ui->file_size > INSTALL_MAX_FILE_BYTES) {
        char l2[40];
        snprintf(l2, sizeof l2, "MAX %uK", (unsigned)(INSTALL_MAX_FILE_BYTES / 1024));
        hostui_set_result(g_ui, false, "TOO BIG", g_ui->file_name, l2,
                          HOSTUI_BACK_FILES);
        menu_render(false);
        return;
    }

    char path[192];
    snprintf(path, sizeof path, "/install/%s", g_ui->file_name);
    size_t sz = 0;
    uint8_t *buf = installer_read_file(path, &sz);
    if (!buf) {
        hostui_set_result(g_ui, false, "READ FAILED", g_ui->file_name, "",
                          HOSTUI_BACK_FILES);
        menu_render(false);
        return;
    }

    char db[32] = { 0 };
    if (!installer_peek_image(buf, sz, db)) {
        heap_caps_free(buf);
        hostui_set_result(g_ui, false, "NOT A PALM DB", g_ui->file_name, "",
                          HOSTUI_BACK_FILES);
        menu_render(false);
        return;
    }

    /* A sleeping Palm cannot answer DmFindDatabase nor accept the install. */
    if (db_is_asleep()) wake_emulated_device();
    bool replace = installer_db_exists(&cpu, db);

    menu_free_pending();
    g_menu_img = buf;
    g_menu_img_size = sz;
    hostui_set_confirm(g_ui, g_ui->file_name, (uint32_t)sz, db, replace);
    menu_render(false);
}

static void menu_install(void)
{
    menu_render(false);

    if (!g_menu_img) {
        hostui_set_result(g_ui, false, "NO FILE", "", "", HOSTUI_BACK_FILES);
        menu_render(false);
        return;
    }
    if (g_install.phase == INST_WAIT || g_install.phase == INST_RUN) {
        hostui_set_result(g_ui, false, "PLEASE WAIT", "AUTO-INSTALL BUSY", "",
                          HOSTUI_BACK_FILES);
        menu_free_pending();
        menu_render(false);
        return;
    }

    if (db_is_asleep()) wake_emulated_device();
    bool ready = installer_os_ready() && m68k_ui_initialized();
    if (ready) ready = installer_probe_heap(&cpu);
    if (!ready) {
        hostui_set_result(g_ui, false, "NOT READY", "PALM OS IS STILL", "BOOTING",
                          HOSTUI_BACK_FILES);
        menu_free_pending();
        menu_render(false);
        return;
    }

    char db[32] = { 0 };
    installer_result_t r = installer_install_image(&cpu, g_menu_img,
                                                   g_menu_img_size, db);
    menu_free_pending();

    if (r == INSTALLER_OK) {
        installer_refresh_launcher(&cpu);
        hostui_set_result(g_ui, true, "INSTALLED", db, "", HOSTUI_BACK_FILES);
        menu_render(false);
    } else if (r == INSTALLER_NEEDS_RESET) {
        hostui_set_result(g_ui, true, "INSTALLED", db, "RESTARTING...",
                          HOSTUI_BACK_FILES);
        menu_render(true);
        menu_close();
        do_warm_reset();              /* update every cached DB reference */
    } else {
        char l2[40], l3[40];
        snprintf(l2, sizeof l2, "%s", installer_result_str(r));
        snprintf(l3, sizeof l3, "STEP %d ERR %04X",
                 g_installer_last_fail_step, g_installer_last_dm_err);
        hostui_set_result(g_ui, false, "INSTALL FAILED", l2, l3,
                          HOSTUI_BACK_FILES);
        menu_render(false);
    }
}

static void menu_save(void)
{
    menu_render(false);               /* the BUSY page set by hostui_tap */
    state_store_result_t sr = state_store_save_ram();

    char l2[40];
    if (sr == STATE_OK)
        snprintf(l2, sizeof l2, "SEQ %lu", (unsigned long)state_store_last_seq());
    else
        snprintf(l2, sizeof l2, "%s", state_store_result_str(sr));
    hostui_set_result(g_ui, sr == STATE_OK,
                      sr == STATE_OK ? "SAVED" : "SAVE FAILED", "RAM IMAGE", l2,
                      HOSTUI_BACK_MENU);
    if (sr == STATE_OK) g_post_restore_save = false;   /* manual commit supersedes */
    ESP_LOGI(TAG, "menu save: %s", state_store_result_str(sr));
    menu_render(true);
}

/* Drop taps/keys that landed while a blocking SD operation ran. */
static void menu_flush_events(void)
{
    int16_t x, y;
    int key;
    while (input_pop_menu_tap(&x, &y)) {}
    while (input_pop_menu_key(&key)) {}
}

/* Wake a sleeping Palm, then require the same readiness gate as the console
 * backup/restore path (UIInitialize + heap probe). */
static bool menu_br_ready(bool restore)
{
    if (db_is_asleep()) wake_emulated_device();
    return run_br_ready(restore);
}

static void menu_backup(void)
{
    menu_render(false);               /* the BUSY page set by hostui_tap */
    menu_free_pending();

    if (g_install.phase == INST_WAIT || g_install.phase == INST_RUN) {
        hostui_set_result(g_ui, false, "PLEASE WAIT", "AUTO-INSTALL BUSY", "",
                          HOSTUI_BACK_MENU);
        menu_render(false);
        return;
    }
    if (!menu_br_ready(false)) {
        hostui_set_result(g_ui, false, "NOT READY", "WAIT FOR LAUNCHER", "",
                          HOSTUI_BACK_MENU);
        menu_render(false);
        return;
    }
    if (!park_io_tasks(1000)) {
        hostui_set_result(g_ui, false, "BUSY", "TRY AGAIN", "", HOSTUI_BACK_MENU);
        menu_render(false);
        return;
    }

    backup_result_t r = run_br_engine(false, NULL, false);
    unpark_io_tasks();
    menu_flush_events();

    char l1[40], l2[40];
    snprintf(l1, sizeof l1, "%d OK %d FAIL", g_backup.ok, g_backup.fail);
    if (r != BACKUP_OK)
        snprintf(l2, sizeof l2, "%s", backup_result_str(r));
    else if (g_backup.skipped > 0)
        snprintf(l2, sizeof l2, "%d SKIPPED (ROM)", g_backup.skipped);
    else
        l2[0] = '\0';

    const char *title = (r != BACKUP_OK) ? "BACKUP FAILED"
                      : (g_backup.fail > 0) ? "BACKUP PARTIAL" : "BACKUP DONE";
    hostui_set_result(g_ui, r == BACKUP_OK && g_backup.fail == 0,
                      title, l1, l2, HOSTUI_BACK_MENU);
    menu_render(true);
}

static void menu_restore(void)
{
    menu_render(false);
    menu_free_pending();

    if (g_install.phase == INST_WAIT || g_install.phase == INST_RUN) {
        hostui_set_result(g_ui, false, "PLEASE WAIT", "AUTO-INSTALL BUSY", "",
                          HOSTUI_BACK_MENU);
        menu_render(false);
        return;
    }
    if (!menu_br_ready(true)) {
        hostui_set_result(g_ui, false, "NOT READY", "WAIT FOR LAUNCHER", "",
                          HOSTUI_BACK_MENU);
        menu_render(false);
        return;
    }
    if (!park_io_tasks(1000)) {
        hostui_set_result(g_ui, false, "BUSY", "TRY AGAIN", "", HOSTUI_BACK_MENU);
        menu_render(false);
        return;
    }

    /* Defer the reset so the result page can show the counts first. Any DB
     * touched (ok or fail) forces a reboot: install replaces databases in place
     * and the running OS must not reuse cached LocalIDs. */
    backup_result_t r = run_br_engine(true, NULL, true);
    unpark_io_tasks();
    menu_flush_events();

    char l1[40], l2[40];
    snprintf(l1, sizeof l1, "%d OK %d FAIL", g_backup.ok, g_backup.fail);

    if (g_backup.ok + g_backup.fail == 0) {
        hostui_set_result(g_ui, false,
                          (r == BACKUP_OK) ? "NO BACKUPS" : "RESTORE FAILED",
                          (r == BACKUP_OK) ? "/BACKUP IS EMPTY" : backup_result_str(r),
                          (r == BACKUP_OK) ? "" : l1,
                          HOSTUI_BACK_MENU);
        menu_render(true);
        return;
    }

    g_restore_reboot_pending = true;
    if (r != BACKUP_OK)
        snprintf(l2, sizeof l2, "%s", backup_result_str(r));
    else
        snprintf(l2, sizeof l2, "STATE SAVED AFTER BOOT");
    const char *title = (r != BACKUP_OK) ? "RESTORE FAILED"
                      : (g_backup.fail > 0) ? "RESTORE PARTIAL" : "RESTORE DONE";
    hostui_set_result(g_ui, r == BACKUP_OK && g_backup.fail == 0,
                      title, l1, l2, HOSTUI_BACK_REBOOT);
    menu_render(true);
}

/* Called from the reboot-only result page. The restore already changed storage
 * RAM, so this is the only safe way out: warm-reset the emulated Palm and let
 * the post-boot commit write the restored RAM to /state. */
static void menu_reboot_after_restore(void)
{
    g_restore_reboot_pending = false;
    g_post_restore_save = true;

    const bool parked = park_io_tasks(1000);
    if (!parked)
        ESP_LOGW(TAG, "restore reboot: I/O tasks did not park; proceeding");
    else {
        display_show_message("RESTORE DONE\n\nPALM RESETTING...");
        /* Re-arm the first full repaint and restore the bars/silk; the screen
         * keeps the message until the rebooting OS sets a new framebuffer. */
        display_resume_after_wake();
    }

    warm_reset_core();
    g_host_menu_active = false;
    g_emu_paused = false;
    unpark_io_tasks();

    ESP_LOGI(TAG, "menu: restore committed; warm reset, state save after boot");
}

static void menu_execute(hostui_cmd_t cmd)
{
    switch (cmd) {
    case HOSTUI_CMD_RESUME:
        if (g_restore_reboot_pending) {
            ESP_LOGW(TAG, "restore pending: REBOOT required");
            break;
        }
        menu_close();
        break;
    case HOSTUI_CMD_SAVE:    menu_save(); break;
    case HOSTUI_CMD_REFRESH: menu_render_quality(); break;
    case HOSTUI_CMD_POWER:   host_power_off(); break;
    case HOSTUI_CMD_SCAN:    menu_scan(); break;
    case HOSTUI_CMD_PREPARE: menu_prepare(); break;
    case HOSTUI_CMD_INSTALL: menu_install(); break;
    case HOSTUI_CMD_BACKUP:  menu_backup(); break;
    case HOSTUI_CMD_RESTORE: menu_restore(); break;
    case HOSTUI_CMD_REBOOT:  menu_reboot_after_restore(); break;
    case HOSTUI_CMD_NONE:
    default:                 menu_render(false); break;
    }
}

static void menu_service(void)
{
    if (g_host_power_req) {
        g_host_power_req = false;
        host_power_off();             /* does not return */
    }
    if (g_host_resume_req) {
        g_host_resume_req = false;
        if (g_restore_reboot_pending) {
            ESP_LOGW(TAG, "restore pending: REBOOT required");
            return;
        }
        menu_close();
        return;
    }

    int16_t x, y;
    int key;
    hostui_cmd_t cmd = HOSTUI_CMD_NONE;
    bool handled = false;
    if (input_pop_menu_tap(&x, &y)) {
        cmd = hostui_tap(g_ui, x, y);
        handled = true;
        ESP_LOGI(TAG, "menu tap %d,%d -> %d", (int)x, (int)y, (int)cmd);
    } else if (input_pop_menu_key(&key)) {
        cmd = hostui_key(g_ui, key);
        handled = true;
        ESP_LOGI(TAG, "menu key %d -> %d", key, (int)cmd);
    }
    if (!handled) return;

    menu_execute(cmd);

    /* A blocking action (scan/read/install/save/backup/restore) can take
     * seconds. Drop taps that landed while it ran. */
    if (cmd != HOSTUI_CMD_NONE)
        menu_flush_events();
}

static void cpu_task(void *param)
{
    const int cycles_per_batch = CYCLES_PER_BATCH;
    uint32_t last_log_cycles = 0;

    ESP_LOGI(TAG, "CPU task started on core %d", xPortGetCoreID());

    /* Per-batch counters feeding the live "EMU x.xx MHz (% of real)" readout
     * below: meas_sb_total counts sub-batches, meas_sb_idle those entered while
     * the emulated CPU was stopped (the idle fraction). */
    static uint32_t meas_sb_total = 0, meas_sb_idle = 0;
    TickType_t meas_last_tick = xTaskGetTickCount();
    TickType_t last_yield_tick = meas_last_tick;

    for (;;) {
        /* Host UI: menu (pause), resume, power off. These run before the batch
         * loop so a paused emulator still services them. */
        if (g_host_menu_req) {
            g_host_menu_req = false;
            if (!g_host_menu_active) menu_open();
        }
        if (g_host_menu_active) {
            menu_service();
            if (g_host_menu_active) {
                vTaskDelay(pdMS_TO_TICKS(20));
                continue;
            }
        }
        if (g_host_resume_req) g_host_resume_req = false;   /* stale toggle */
        if (g_host_power_req) {
            g_host_power_req = false;
            host_power_off();                     /* does not return */
        }
        if (g_emu_paused) {
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }

        const int sub_batch = 4000;
        int remaining = cycles_per_batch;
        while (remaining > 0) {
            int n = (remaining < sub_batch) ? remaining : sub_batch;
            bool was_stopped = cpu.regs.stopped;
            m68k_execute(&cpu, n);
            meas_sb_total++;
            if (was_stopped) meas_sb_idle++;

            /* Check interrupts BEFORE timer advance so that lower-priority
             * interrupts (e.g. PEN at level 5) can fire in the window after
             * the timer ISR clears INT_TMR but before timer re-raises it. */
            db_timer_advance(n);

            int irq = db_interrupt_pending_level();
            m68k_set_irq(&cpu, irq);

            remaining -= n;
        }
        total_cycles += cycles_per_batch;

        /* Inject queued pen taps via the ROM's EvtEnqueuePenPoint trap — the
         * device-independent path (the raw pen-IRQ digitizer path re-enters
         * the AMXHardwareEZ pen handler and fatal-errors on the IIIx). Resolve
         * the handlers from the live trap table (globals + selector*4).
         *
         * No SR-mask gate: EvtEnqueuePenPoint is exactly what the real pen ISR
         * calls, so it is safe at any interrupt level, and m68k_pen_tap saves/
         * restores the full CPU state around a self-contained subcall. Gating
         * on (SR mask == 0) blocked every tap on the Setup calibration screen,
         * which runs at IPL>=4. After enqueuing we force the CPU awake so its
         * event loop drains the point even if it was dozing in a STOP loop —
         * mimicking the wake the real pen IRQ would cause. This runs on the
         * CPU task, the sole writer of cpu state. */
        input_pen_event_t pev;
        if (input_pop_pen_event(&pev) && !db_is_asleep()) {
            /* A pen tap cannot wake a sleeping IIIx (authentic) — when asleep
             * the event is popped and dropped, never injected, so it can't
             * force the CPU out of STOP. Only the POWER key (matrix KB
             * interrupt) wakes from deep sleep. */
            uint8_t *r = bus_ram_ptr();
            #define RDRAM32(off) (((uint32_t)r[(off)]<<24)|((uint32_t)r[(off)+1]<<16)| \
                                  ((uint32_t)r[(off)+2]<<8)|r[(off)+3])
            uint32_t globals = RDRAM32(0x122);
            if (globals && globals + 0x273*4 + 4 < BUS_RAM_SIZE) {
                uint32_t evtEnq = RDRAM32(globals + 0x126*4);  /* EvtEnqueuePenPoint A126 */
                uint32_t penRaw = RDRAM32(globals + 0x273*4);  /* PenScreenToRaw     A273 */
                if (bus_addr_in_rom(evtEnq)) {
                    m68k_pen_tap(&cpu, evtEnq,
                                 bus_addr_in_rom(penRaw) ? penRaw : 0,
                                 pev.x, pev.y, pev.pen_up);
                    cpu.regs.stopped = false;   /* wake to drain the new event */
                    /* Only log stroke endpoints — pen-down (with full coords)
                     * is logged on the input side; logging every streamed move
                     * point here would flood UART0 and stall this task. */
                    if (pev.pen_up)
                        ESP_LOGI(TAG, "pen UP -> evtEnq=%08lX", (unsigned long)evtEnq);
                }
            }
            #undef RDRAM32
        }

        /* Power button (awake long-hold): inject vchrHardPower so the running OS
         * sleeps. The ROM's own matrix scan decodes this key but the running
         * event loop never acts on that event; the syscall path is the one that
         * is processed. Waking uses the matrix key instead. */
        if (input_pop_power_key()) {
            uint32_t h = inject_key_event(0x0208 /*vchrHardPower*/, 0, 0x0008 /*commandKeyMask*/);
            if (h) ESP_LOGI(TAG, "POWER key injected -> EvtEnqueueKey=%08lX", (unsigned long)h);
        }

        /* On-device backup/restore: a >=1s hold of the UP (backup) / DOWN
         * (restore) side button latched a request in the input task; service it
         * here (sole CPU-state writer) with the confirm-countdown + engine. Runs
         * BEFORE the warm-reset check below so a restored reset-after-install DB
         * reboots the same loop, exactly like run_sd_op. */
        int br = input_pop_br_request();
        if (br != INPUT_BR_NONE)
            run_br_with_confirm(br == INPUT_BR_RESTORE);

        /* Debug-console key injection: same path, arbitrary key. */
        input_key_event_t kev;
        while (input_pop_key(&kev)) {
            uint32_t h = inject_key_event(kev.ascii, kev.keycode, kev.modifiers);
            if (h) ESP_LOGI(TAG, "console key %04X injected -> EvtEnqueueKey=%08lX",
                            kev.ascii, (unsigned long)h);
        }

        /* UART RX: bytes pushed by a producer (the serial bridge, or the debug
         * console's serrx) into the RX ring. Re-evaluate INT_UART here on the CPU
         * task (the sole writer of interrupt state) and wake a light doze so the
         * SerialMgr wakeup handler runs — mirroring the pen/key paths. */
        if (db_uart_rx_ring_nonempty()) {
            db_uart_update_irq();
            extern dragonball_state_t db;
            if (db.ustcnt & USTCNT_RXEN)
                cpu.regs.stopped = false;
        }

        /* Serial pass-through auto-switch (honored only in AUTO mode). The bridge
         * follows the LEVEL of the ROM's serial-port-open state, asserted every
         * batch (serial_bridge_request self-dedups, so this is cheap). A level
         * drive — not an edge — is deliberate: the ROM toggles USTCNT_UARTEN
         * several times while opening the port (verified on device: 0000->E508,
         * E508->0508, 0508->E508 within ~50 ms as it reconfigures baud/bits), and
         * clears it (E508->6508) when the HotSync app closes. An edge trigger could
         * desync on those blips or across a sleep/wake; re-asserting the truth each
         * batch cannot. Gate on the UMISC IrDA bit so an IR beam (same UART in IrDA
         * mode) is not mistaken for a wired serial sync.
         *
         * INVARIANT: nothing on the host may write UART0 while the bridge is active
         * — the console forwards every received byte into the emulated serial port,
         * so stray host writes get injected into a live HotSync session and hold it
         * open (this stranded the console during bring-up: console polling kept
         * resetting HotSync's receive wait, so UARTEN never cleared). */
        {
            extern dragonball_state_t db;
            /* Don't bridge for an IrDA beam or a loopback self-test (both reuse the
             * UART): those are not a wired serial session. */
            bool serial_open = (db.ustcnt & USTCNT_UARTEN) &&
                               !(db.umisc & (UMISC_IRDA_EN | UMISC_LOOP));
            /* ON is immediate (lossless — flips before the first byte). OFF is
             * debounced: revert only once the port has stayed closed for
             * SERIAL_OFF_DEBOUNCE_MS, so a mid-open UARTEN blip is absorbed instead
             * of thrashing bridge_enter/exit (baud + log-gag flips, dropped bytes).
             * A real close is sustained, so it still reverts after the window. */
            static bool      off_armed = false;
            static TickType_t off_at   = 0;
            if (serial_open) {
                off_armed = false;
                serial_bridge_request(true);
            } else if (!off_armed) {
                off_armed = true;
                off_at = xTaskGetTickCount();
            } else if (xTaskGetTickCount() - off_at >= pdMS_TO_TICKS(SERIAL_OFF_DEBOUNCE_MS)) {
                serial_bridge_request(false);
            }
        }

        /* PDB/PRC auto-install. Driven by the shared installer_pump (the same
         * driver the host harness uses): it waits for the OS to settle (boot->UI
         * framebuffer switch), functionally probes the dynamic heap, then installs
         * one buffered database per batch (a full emulation batch runs between
         * calls so the OS commits each). Source files are left in /install and
         * re-installed every boot — correct here because the emulated RAM is
         * volatile (see installer.h). Runs on the cpu task — the sole writer of
         * CPU state — like the pen/key injection above. */
        if (g_install.phase == INST_WAIT || g_install.phase == INST_RUN) {
            installer_pump_result_t pr = installer_pump(
                &g_install.set, &cpu, installer_os_ready(),
                db_lcd_framebuffer_addr(), g_install.force, &g_install.pump);
            if (pr.attempted) {
                g_install.phase = INST_RUN;
                g_install.last  = pr.attempted->result;
                if (pr.attempted->status == IMG_INSTALLED) {
                    g_install.ok++;
                    ESP_LOGI(TAG, "install %s ('%s'): %s", pr.attempted->name,
                             pr.attempted->dbname, installer_result_str(pr.attempted->result));
                } else {
                    g_install.fail++;
                    ESP_LOGW(TAG, "install %s ('%s'): %s (giving up at step %d, dmErr=0x%04X)",
                             pr.attempted->name, pr.attempted->dbname,
                             installer_result_str(pr.attempted->result),
                             g_installer_last_fail_step, g_installer_last_dm_err);
                }
            }
            if (pr.status == 1) {
                ESP_LOGI(TAG, "auto-install complete: %d ok, %d failed%s",
                         g_install.ok, g_install.fail,
                         pr.need_warm_reset ? " — warm reset" : "");
                /* A reset-after-install DB supersedes the launcher kick (the warm
                 * reboot repaints everything); both run on this cpu task. */
                if (pr.need_warm_reset)        g_warm_reset_request = true;
                else if (pr.need_launcher_kick) installer_refresh_launcher(&cpu);
                g_install.phase = INST_DONE;
                g_install.force = false;
            }
        }

        /* Console-requested backup / restore (one-shot). Serviced here on the cpu
         * task — the sole CPU-state writer — and BEFORE the warm-reset check so a
         * restored reset-after-install DB is rebooted the same loop. The console
         * publishes arg then req (with a barrier); we acquire req, barrier, snapshot
         * arg into a local (so the op can't read a torn/clobbered shared arg), run,
         * then clear req LAST — holding the busy-lock for the whole op. */
        int br_req = g_backup.req;
        if (br_req != BR_REQ_NONE) {
            __sync_synchronize();                       /* acquire: pair with console release */
            char name[sizeof(g_backup.arg)];
            snprintf(name, sizeof(name), "%s", g_backup.arg);
            run_sd_op(br_req, name[0] ? name : NULL);
            g_backup.req = BR_REQ_NONE;                 /* release the busy-lock */
        }

        /* Warm reset request (install reset-after-install, or the `reset` console
         * command). Serviced here on the cpu task between batches. */
        if (g_warm_reset_request) {
            do_warm_reset();
            g_warm_reset_request = false;
        }

        /* A restore that warm-reset must commit the restored RAM to /state once
         * the Palm has finished booting; otherwise a later reset would load the
         * pre-restore snapshot and silently undo the restore. */
        if (g_post_restore_save &&
            !db_is_asleep() &&
            db_lcd_framebuffer_addr() != 0 &&
            m68k_ui_initialized()) {
            g_post_restore_save = false;
            g_state_save_request = true;
            ESP_LOGI(TAG, "restore: UI is up; committing restored RAM to /state");
        }

        /* Console `save`: persist the emulated RAM to SD. Wait for the emulated
         * CPU to STOP (Palm idle) so the storage heap is not captured mid-update;
         * give up waiting after ~200 ms and snapshot anyway. The POWER button
         * uses the same save path (host_power_off). */
        if (g_state_save_request) {
            static uint32_t save_wait;
            if (!cpu.regs.stopped && save_wait < 100) {
                save_wait++;
            } else {
                save_wait = 0;
                g_state_save_request = false;
                g_post_restore_save = false;
                state_store_result_t sr = state_store_save_ram();
                ESP_LOGI(TAG, "state save: %s (seq %lu)",
                         state_store_result_str(sr),
                         (unsigned long)state_store_last_seq());
            }
        }

        /* [sleep diag] Log PLL-off sleep transitions so on-device serial reveals
         * whether/how often the device wakes during deep sleep and what is
         * pending at the wake edge (IPR identifies the source). Edge-triggered,
         * checked once per batch — negligible overhead. */
        {
            static bool was_asleep = false;
            bool now_asleep = db_is_asleep();
            if (now_asleep != was_asleep) {
                extern dragonball_state_t db;
                ESP_LOGI(TAG, "SLEEP %s PC=%08lX IPR=%08lX IMR=%08lX cyc=%lu",
                         now_asleep ? "ENTER" : "WAKE",
                         (unsigned long)cpu.regs.pc, (unsigned long)db.ipr,
                         (unsigned long)db.imr, (unsigned long)total_cycles);
                was_asleep = now_asleep;
            }
        }

        /* If the emulated device is in PLL-off sleep, power the ESP32 down into
         * light sleep until the power button is held. Blocks here until wake. */
        maybe_enter_light_sleep();

        /* Once-per-second heartbeat: tells us whether the CPU is progressing,
         * idling in STOP, or stuck with interrupts pending. */
        {
            static TickType_t last_hb_tick = 0;
            TickType_t hb_now = xTaskGetTickCount();
            if (last_hb_tick == 0) last_hb_tick = hb_now;
            if ((hb_now - last_hb_tick) >= pdMS_TO_TICKS(1000)) {
                last_hb_tick = hb_now;
                extern dragonball_state_t db;
                ESP_LOGI(TAG, "HB pc=%08lX stopped=%d pend=%d ipr=%08lX imr=%08lX tctl=%04X cyc=%lu",
                         (unsigned long)cpu.regs.pc, (int)cpu.regs.stopped,
                         (int)cpu.regs.pending_irq, (unsigned long)db.ipr,
                         (unsigned long)db.imr, (unsigned)db.tctl,
                         (unsigned long)total_cycles);
            }
        }

        if (total_cycles - last_log_cycles > cycles_per_batch * 2000) {
            uint32_t cyc_delta = total_cycles - last_log_cycles;
            last_log_cycles = total_cycles;
            TickType_t now_tick = xTaskGetTickCount();
            double secs = (double)((now_tick - meas_last_tick) * portTICK_PERIOD_MS) / 1000.0;
            uint32_t idle_pct = meas_sb_total ? (meas_sb_idle * 100 / meas_sb_total) : 0;
            uint32_t fb = db_lcd_framebuffer_addr();
            extern dragonball_state_t db;
            if (idle_pct >= 90) {
                /* The emulated Palm is dozing (idle event loop / pre-sleep). The
                 * MHz figure then tracks the slow idle clock, not JIT throughput,
                 * so report idleness rather than a misleading "% of real". */
                ESP_LOGI(TAG, "EMU idle (%lu%% dozing) | PC=%08lX SR=%04X cyc=%lu FB=%08lX",
                         (unsigned long)idle_pct, (unsigned long)cpu.regs.pc, cpu.regs.sr,
                         (unsigned long)total_cycles, (unsigned long)fb);
            } else {
                double mhz = secs > 0 ? (double)cyc_delta / secs / 1e6 : 0;
                ESP_LOGI(TAG, "EMU %.2f MHz (target %.2f, %.0f%% of real) idle=%lu%% | PC=%08lX SR=%04X cyc=%lu FB=%08lX",
                         mhz, CPU_MHZ, mhz / CPU_MHZ * 100.0, (unsigned long)idle_pct,
                         (unsigned long)cpu.regs.pc, cpu.regs.sr,
                         (unsigned long)total_cycles, (unsigned long)fb);
            }
            meas_last_tick = now_tick;
            meas_sb_total = 0;
            meas_sb_idle = 0;
        }

        /* Feed IDLE1 regularly. The original 250 ms cadence is too close to
         * the task-watchdog edge on the ESP32-S3 (and a STOP idle loop can
         * spend a long time in one m68k_execute call). 20 ms costs only a few
         * percent and keeps the watchdog and input path responsive. */
        TickType_t now_y = xTaskGetTickCount();
        if ((now_y - last_yield_tick) >= pdMS_TO_TICKS(20)) {
            last_yield_tick = now_y;
            vTaskDelay(1);
        }
    }
}

static void input_task(void *param)
{
    ESP_LOGI(TAG, "Input task started on core %d", xPortGetCoreID());
    for (;;) {
        if (esp32_powersave_requested) {
            xEventGroupSetBits(park_eg, PARK_INPUT);
            while (esp32_powersave_requested) vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        input_poll();
        /* 10 ms => ~100 Hz, matching the Palm IIIx's native digitizer sampling
         * (the ROM re-samples the pen on its 100 Hz Timer-1 system tick). The
         * GT911/I2C cost per poll is sub-millisecond and runs on core 0, off the
         * CPU-bound core. (FreeRTOS tick is 1 kHz here, so 10 ms is exact.) */
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

/* --- Battery: read the real M5Paper pack and report it as the Palm battery ---
 *
 * The M5Paper measures its battery on GPIO35 (ADC1 channel 7) through a 1:2
 * resistive divider, so the true pack voltage is 2x the pin voltage. We map that
 * onto the 12-bit ADS7846 battery sample the ROM reads (level = sample>>4, dead
 * below ~125). The window below is an honest Li-ion map: a genuinely flat pack
 * lands below the shutdown threshold so Palm OS runs its own low-battery path. */
#define BAT_ADC_CHANNEL  ADC_CHANNEL_2   /* GPIO3 on ADC1 (PaperS3) */
#define BAT_MV_FULL      4200            /* ~100% -> level ~255 (sample 0xFF0) */
#define BAT_MV_EMPTY     3300            /* dead  -> level ~110 (< 125 thresh)  */
#define BAT_LEVEL_FULL   255
#define BAT_LEVEL_EMPTY  110
#define BAT_ADC_SAMPLES  8               /* averaged per reading */

static adc_oneshot_unit_handle_t bat_adc;
static adc_cali_handle_t         bat_cali;
static bool                      bat_cali_ok;

/* Convert a true pack voltage (mV) to the 12-bit ADS7846 sample (level<<4). */
static uint16_t battery_mv_to_sample(int mv)
{
    int level;
    if (mv >= BAT_MV_FULL)       level = BAT_LEVEL_FULL;
    else if (mv <= BAT_MV_EMPTY) level = BAT_LEVEL_EMPTY;
    else level = BAT_LEVEL_EMPTY + (mv - BAT_MV_EMPTY) *
                 (BAT_LEVEL_FULL - BAT_LEVEL_EMPTY) / (BAT_MV_FULL - BAT_MV_EMPTY);
    int sample = level << 4;             /* ROM reads level = sample >> 4 */
    if (sample > 0x0FFF) sample = 0x0FFF;
    if (sample < 0)      sample = 0;
    return (uint16_t)sample;
}

static void battery_init(void)
{
    adc_oneshot_unit_init_cfg_t unit_cfg = { .unit_id = ADC_UNIT_1 };
    if (adc_oneshot_new_unit(&unit_cfg, &bat_adc) != ESP_OK) {
        ESP_LOGW(TAG, "battery: ADC unit init failed; using default sample");
        bat_adc = NULL;
        return;
    }
    adc_oneshot_chan_cfg_t chan_cfg = {
        .atten    = ADC_ATTEN_DB_12,     /* full ~0..3.1V at the pin */
        .bitwidth = ADC_BITWIDTH_12,
    };
    adc_oneshot_config_channel(bat_adc, BAT_ADC_CHANNEL, &chan_cfg);

    /* The ADC calibration scheme is target-specific: the classic ESP32 has only
     * line fitting; newer parts (e.g. the ESP32-P4) use curve fitting. Pick
     * whichever the target's esp_adc provides. */
#if ADC_CALI_SCHEME_CURVE_FITTING_SUPPORTED
    adc_cali_curve_fitting_config_t cali_cfg = {
        .unit_id  = ADC_UNIT_1,
        .chan     = BAT_ADC_CHANNEL,
        .atten    = ADC_ATTEN_DB_12,
        .bitwidth = ADC_BITWIDTH_12,
    };
    bat_cali_ok = (adc_cali_create_scheme_curve_fitting(&cali_cfg, &bat_cali) == ESP_OK);
#elif ADC_CALI_SCHEME_LINE_FITTING_SUPPORTED
    adc_cali_line_fitting_config_t cali_cfg = {
        .unit_id  = ADC_UNIT_1,
        .atten    = ADC_ATTEN_DB_12,
        .bitwidth = ADC_BITWIDTH_12,
    };
    bat_cali_ok = (adc_cali_create_scheme_line_fitting(&cali_cfg, &bat_cali) == ESP_OK);
#else
    bat_cali_ok = false;
#endif
    if (!bat_cali_ok)
        ESP_LOGW(TAG, "battery: ADC calibration unavailable; readings approximate");
}

static void battery_task(void *param)
{
    battery_init();
    if (!bat_adc) vTaskDelete(NULL);   /* no ADC: leave the default sample */

    for (;;) {
        if (esp32_powersave_requested) {     /* don't read across light sleep */
            vTaskDelay(pdMS_TO_TICKS(200));
            continue;
        }
        int raw_sum = 0, ok = 0;
        for (int i = 0; i < BAT_ADC_SAMPLES; i++) {
            int raw;
            if (adc_oneshot_read(bat_adc, BAT_ADC_CHANNEL, &raw) == ESP_OK) {
                raw_sum += raw; ok++;
            }
        }
        if (ok) {
            int raw = raw_sum / ok;
            int pin_mv = raw;
            if (bat_cali_ok) adc_cali_raw_to_voltage(bat_cali, raw, &pin_mv);
            int pack_mv = pin_mv * 2;                  /* undo the 1:2 divider */
            uint16_t sample = battery_mv_to_sample(pack_mv);
            db_spi_set_battery_sample(sample);
            ESP_LOGI(TAG, "battery: %d mV -> sample 0x%03X (level %d)",
                     pack_mv, sample, sample >> 4);
        }
        vTaskDelay(pdMS_TO_TICKS(10000));   /* battery moves slowly */
    }
}

/* How often the display task checks Palm's framebuffer for changes. This is the
 * change-DETECTION rate, decoupled from the actual e-ink push rate: a check is a cheap
 * ~3 KB memcmp, while pushes are paced by the panel's waveform via it8951_wait_ready()
 * inside region_load(). Polling fast keeps the quiescence settle in display_refresh()
 * cheap (it costs ~one poll of latency) so a settled redraw appears ~30 ms after Palm
 * stops drawing instead of ~60 ms, while still never showing a half-drawn frame. It
 * runs on core 0, off the emulator core, so 30 ms costs nothing in emulation speed. */
#define DISPLAY_POLL_MS 30

static void display_task(void *param)
{
    ESP_LOGI(TAG, "Display task waiting for framebuffer...");

    /* Service a waveform benchmark even before the OS programs the framebuffer:
     * the EPD + silkscreen are already up (display_init/display_draw_static in
     * app_main), so the timing run does not need a booted Palm. */
    while (db_lcd_framebuffer_addr() == 0) {
        if (esp32_powersave_requested) {
            if (park_eg) xEventGroupSetBits(park_eg, PARK_DISPLAY);
            while (esp32_powersave_requested) vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        if (display_park_requested) {
            if (park_eg) xEventGroupSetBits(park_eg, PARK_DISPLAY);
            while (display_park_requested) vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        if (g_host_menu_active) {
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        if (g_wave_benchmark_request) {
            display_run_waveform_benchmark();
            g_wave_benchmark_request = false;
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }

    ESP_LOGI(TAG, "Framebuffer at 0x%08lX, starting display updates",
             (unsigned long)db_lcd_framebuffer_addr());

    bool disp_was_on = true;
    for (;;) {
        if (esp32_powersave_requested) {
            if (park_eg) xEventGroupSetBits(park_eg, PARK_DISPLAY);
            while (esp32_powersave_requested) vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        if (display_park_requested) {
            if (park_eg) xEventGroupSetBits(park_eg, PARK_DISPLAY);
            while (display_park_requested) vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        /* The host menu owns the screen while it is open; repainting the Palm
         * framebuffer here would draw over it (and installing changes that
         * framebuffer behind the overlay). Resume via display_resume_after_wake. */
        if (g_host_menu_active) {
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        if (g_wave_benchmark_request) {
            display_run_waveform_benchmark();   /* runs on this task = sole SPI owner */
            g_wave_benchmark_request = false;
            continue;
        }
        if (g_host_refresh_req) {
            g_host_refresh_req = false;
            if (g_display_enabled) display_force_refresh();
        }
        bool on = g_display_enabled;
        if (on) {
            if (!disp_was_on) display_resume_after_wake();  /* re-enabled: clean full repaint */
            display_refresh();
        } else if (disp_was_on) {
            display_blank_for_sleep();   /* disabled: blank the panel once, then idle (no wear) */
        }
        disp_was_on = on;
        /* Poll fast while the panel is live (cheap memcmp; pushes self-pace on the
         * waveform). When the panel is disabled there is nothing to detect, so idle
         * slowly. */
        vTaskDelay(pdMS_TO_TICKS(on ? DISPLAY_POLL_MS : 200));
    }
}

/* Create a task and make a failure visible. xTaskCreatePinnedToCore's return
 * used to be ignored: when the internal heap could not supply the 16 KB CPU
 * stack, the emulated Palm simply never ran and the display waited forever for
 * a framebuffer. Logging (and halting on the CPU task) turns that into an
 * actionable boot error. */
static BaseType_t create_pinned_task(TaskFunction_t fn, const char *name,
                                     uint32_t stack_bytes, UBaseType_t prio,
                                     BaseType_t core)
{
    BaseType_t r = xTaskCreatePinnedToCore(fn, name, stack_bytes, NULL, prio,
                                           NULL, core);
    if (r != pdPASS)
        ESP_LOGE(TAG, "task '%s' (%u B, core %d) create failed",
                 name, (unsigned)stack_bytes, (int)core);
    return r;
}

void app_main(void)
{
    /* Reserve the JIT's executable cache first, while the internal D/IRAM (SRAM1)
     * region is still unfragmented — later display/SD/bus allocations otherwise
     * split it, shrinking the cache and emulation speed. Codegen runs only once
     * the cpu task samples a hot PC, long after this, so the ROM need not be loaded
     * yet. The 68k->Xtensa burst JIT is interpreter-primary; set g_m68k_accel_mode
     * = 0 for the pure interpreter.
     *
     * The execmem backend now covers the ESP32-S3 as well as the classic ESP32:
     * S3 D/IRAM needs the data-alias write path but no word inversion, and it
     * probes a tiny generated function before enabling anything, so a bad
     * executable-memory assumption degrades to the interpreter instead of
     * crashing on the first translated block. */
    g_m68k_accel_mode = 1;
    if (g_m68k_accel_mode)
        m68k_jit_init();

    esp_err_t err = display_init();
    bool display_ok = (err == ESP_OK);
    if (!display_ok)
        ESP_LOGW(TAG, "Display init failed: %s (continuing without display)",
                 esp_err_to_name(err));

    ESP_LOGI(TAG, "=== Dragonfruit (Palm IIIx emulator) ===");

    ESP_LOGI(TAG, "Free heap: %lu bytes", (unsigned long)esp_get_free_heap_size());
    ESP_LOGI(TAG, "Free PSRAM: %lu bytes",
             (unsigned long)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));

    /* Establish the screen layout before anything is drawn or any touch is
     * mapped. Read the optional /palm.cfg off the SD (it shares the display SPI
     * bus, so this must run after display_init); fall back to the stock portrait
     * layout if the card/file is absent or the config is invalid. The layout is
     * set even when the display failed, because input.c still maps touches
     * through it. Then draw the static silkscreen for the active layout. */
    int serial_mode = SERIAL_MODE_AUTO;
    int serial_baud = 57600;       /* the Palm HotSync default; PC end must match */
    {
        uint16_t pw = 960, ph = 540;
        if (display_ok) display_get_panel_size(&pw, &ph);

        static char cfg_text[LAYOUT_CFG_MAX];
        size_t cfg_len = 0;
        config_load_result_t cr = config_load_from_sd(cfg_text, sizeof(cfg_text), &cfg_len);
        if (cr == CONFIG_OK) {
            layout_load(cfg_text, pw, ph);      /* logs applied/invalid itself */
        } else {
            layout_use_default(pw, ph);
            /* Tuck the Palm band under the host top bar, leaving the same gap
             * above it as the bottom bar leaves below the silk. Only the default
             * layout is shifted: a custom palm.cfg expresses an explicit
             * placement and must be left alone. */
            layout_set_top_inset(DISPLAY_HOST_TOP_INSET + DISPLAY_HOST_PALM_GAP);
        }

        /* Same /palm.cfg also carries the serial-bridge settings (see
         * serial_bridge.h): serial.mode = auto|console|passthrough, serial.baud. */
        if (cr == CONFIG_OK) {
            char v[24];
            if (config_get_value(cfg_text, "serial.mode", v, sizeof v)) {
                int m = serial_bridge_parse_mode(v);
                if (m >= 0) serial_mode = m;
                else ESP_LOGW(TAG, "serial.mode '%s' invalid; using auto", v);
            }
            if (config_get_value(cfg_text, "serial.baud", v, sizeof v)) {
                long b = strtol(v, NULL, 0);
                if (b >= 300 && b <= 921600) serial_baud = (int)b;
                else ESP_LOGW(TAG, "serial.baud '%s' out of range; using %d", v, serial_baud);
            }
        }

        if (display_ok) display_draw_static();
    }

#if DFRUIT_DISPLAY_SMOKE_TEST
    if (display_ok) {
        ESP_LOGI(TAG, "M1 display smoke test: showing message and halting");
        display_show_message("Dragonfruit-S3\n\nHELLO WORLD");
        for (;;) vTaskDelay(pdMS_TO_TICKS(1000));
    }
    ESP_LOGE(TAG, "M1 display smoke test: display_init failed");
    for (;;) vTaskDelay(pdMS_TO_TICKS(1000));
#endif

    /* The ROM lives on the SD card (/palm.rom), not embedded in the firmware.
     * Load it into PSRAM; on any failure show why on the e-ink and halt — there
     * is nothing to emulate without a ROM. Keep display_init() first: on the
     * M5Paper reference target SD shares the display SPI bus; on PaperS3 the SD
     * uses its own SPI2 bus, but the ordering is harmless. */
    uint8_t *rom_data = NULL;
    size_t   rom_size = 0;
    rom_load_result_t lr = rom_load_from_sd(&rom_data, &rom_size);
    if (lr != ROM_LOAD_OK) {
        const char *msg;
        switch (lr) {
        case ROM_LOAD_NO_SD:
            msg = "NO SD CARD\n\nINSERT A FAT\nSD CARD WITH\n/PALM.ROM\nAND RESET";
            break;
        case ROM_LOAD_NO_FILE:
            msg = "PALM.ROM\nNOT FOUND\n\nCOPY ROM TO\n/PALM.ROM\nON SD CARD\nAND RESET";
            break;
        default:
            msg = "BAD PALM.ROM\n\nNOT A VALID\nIIIX ROM\n\nREPLACE AND\nRESET";
            break;
        }
        ESP_LOGE(TAG, "ROM load failed (%d) - halting", (int)lr);
        if (display_ok)
            display_show_message(msg);
        return;   /* no tasks started -> device sits on the message until reset */
    }
    ESP_LOGI(TAG, "ROM loaded from SD: %u bytes", (unsigned)rom_size);

    /* While the display SPI bus is still free (before any task starts), scan the
     * SD's /install directory for PDB/PRC files and buffer them into PSRAM. The
     * cpu task installs them once the OS has booted; files stay in /install and
     * re-install every boot. That model exists because the emulated RAM is
     * volatile -- but when a persisted RAM image is restored below, the OS
     * already owns those databases, and re-installing would delete and recreate
     * them (wiping their data). So the scan is skipped on a resumed boot: a
     * cold boot (delete /sdcard/state) is the way to (re)run /install. */
    bus_init(rom_data, rom_size);
    dragonball_init();

    /* M5: resume the persisted emulated RAM, the equivalent of a real Palm's
     * battery-backed RAM. On success the caller warm-boots instead of cold. */
    state_store_result_t st = state_store_load_ram();
    const bool resumed = (st == STATE_OK);
    if (!resumed && st != STATE_NO_IMAGE && st != STATE_NO_SD)
        ESP_LOGW(TAG, "state image rejected (%s); cold boot", state_store_result_str(st));

    if (!resumed) {
        installer_scan_sd(&g_install.set);
        g_install.phase = g_install.set.count ? INST_WAIT : INST_IDLE;
    }
    g_installer_yield = installer_yield_cb;

    /* Menu state/canvas/scan scratch live in PSRAM. Keeping them out of the
     * internal .bss preserves the contiguous block the 16 KB CPU task stack
     * needs; a failure here only disables the host menu. */
    g_ui = heap_caps_calloc(1, sizeof(*g_ui), MALLOC_CAP_SPIRAM);
    g_menu_fb = heap_caps_malloc(HOSTUI_CANVAS_BYTES, MALLOC_CAP_SPIRAM);
    g_menu_scan = heap_caps_malloc(sizeof(*g_menu_scan) * HOSTUI_MAX_ENTRIES,
                                   MALLOC_CAP_SPIRAM);
    if (!g_ui || !g_menu_fb || !g_menu_scan) {
        ESP_LOGE(TAG, "menu buffer allocation failed; MENU disabled");
        if (g_ui) { heap_caps_free(g_ui); g_ui = NULL; }
        if (g_menu_fb) { heap_caps_free(g_menu_fb); g_menu_fb = NULL; }
        if (g_menu_scan) { heap_caps_free(g_menu_scan); g_menu_scan = NULL; }
    }

    cpup = heap_caps_calloc(1, sizeof(m68k_cpu_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!cpup) { ESP_LOGE(TAG, "CPU alloc fail"); return; }

    m68k_init(&cpu);
    cpu.irq_callback = db_interrupt_pending_level;
    cpu.tick_callback = db_timer_advance;
    cpu.wake_callback = db_iwr_wake_pending;
    cpu.vector_base_callback = db_int_vector_base;
    cpu.resume_callback = db_cpu_resume;
    setup_exception_vectors();

    if (resumed) {
        /* RAM holds the previous session's storage heap; a warm reset re-runs
         * the ROM boot code, which finds the databases intact (this is exactly
         * what the reset button on a real Palm does). */
        m68k_warm_reset(&cpu);
        ESP_LOGI(TAG, "CPU: warm boot from RAM image seq=%lu, PC=%08lX",
                 (unsigned long)state_store_last_seq(),
                 (unsigned long)cpu.regs.pc);
    } else {
        uint32_t init_ssp = bus_read32(0x00000000);
        uint32_t reset_pc = bus_read32(0x00000004);

        cpu.regs.sr = SR_S | SR_I2 | SR_I1 | SR_I0;
        cpu.regs.a[7] = init_ssp;
        cpu.regs.ssp = init_ssp;
        cpu.regs.pc = reset_pc;

        ESP_LOGI(TAG, "CPU cold boot: PC=%08lX SSP=%08lX",
                 (unsigned long)cpu.regs.pc,
                 (unsigned long)cpu.regs.a[7]);
    }

    input_init();

    park_eg = xEventGroupCreate();
    if (!park_eg) ESP_LOGW(TAG, "park event group alloc failed; light sleep disabled");

    ESP_LOGI(TAG, "internal heap before tasks: free=%u largest=%u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));

    BaseType_t cpu_task_ok = create_pinned_task(cpu_task, "cpu", 16384, 5, 1);
    if (cpu_task_ok != pdPASS) {
        ESP_LOGW(TAG, "retrying CPU task with a 12 KB stack");
        cpu_task_ok = create_pinned_task(cpu_task, "cpu", 12288, 5, 1);
    }
    if (cpu_task_ok != pdPASS) {
        ESP_LOGE(TAG, "CPU task creation failed; halting");
        if (display_ok)
            display_show_message("CPU TASK FAILED\n\nOUT OF MEMORY\n\nRESET");
        for (;;) vTaskDelay(pdMS_TO_TICKS(1000));
    }
    (void)create_pinned_task(display_task, "display", 8192, 3, 0);
    (void)create_pinned_task(input_task, "input", 4096, 4, 0);
    (void)create_pinned_task(battery_task, "battery", 4096, 2, 0);

    debug_console_start();   /* serial command console on UART0 */
    serial_bridge_init(serial_mode, serial_baud);  /* shares UART0; parks the console while bridging */

    ESP_LOGI(TAG, "Emulator running");
}

#pragma once

#include "esp_err.h"
#include <stdint.h>
#include <stdbool.h>

/* Initialize the IT8951 hardware (SPI bus, panel clear). Does NOT draw the
 * silkscreen — the caller establishes the layout first, then calls
 * display_draw_static(). The SD card (ROM + /palm.cfg) shares this SPI bus, so
 * display_init() must run before any SD access. */
esp_err_t display_init(void);

/* Real panel dimensions from the IT8951 (valid after display_init succeeds).
 * The caller uses these to size the layout. */
void display_get_panel_size(uint16_t *w, uint16_t *h);

/* Build + draw the static silkscreen overlay for the active layout. Call once
 * after the layout is established (default or loaded from SD config). */
void display_draw_static(void);

void display_refresh(void);

/* Render a short status/error message centered on the Palm-screen area and push
 * it with a full GC16 refresh. '\n' starts a new line; text is drawn uppercase
 * in a small built-in font. Used for the fatal "no ROM on SD" screens at boot,
 * so it must be safe to call before any tasks start (display_init must have
 * succeeded first — it shares the SPI bus). Keep each line <= ~13 chars. */
void display_show_message(const char *msg);

/* Same as display_show_message but pushed with the fast 2-level (A2) waveform
 * (~155 ms vs GC16's ~465 ms on this panel — see docs/paper-s3-refresh-timings.md)
 * — used for the backup/restore confirm countdown where the digits update roughly once a
 * second. May leave light ghosting that a following GC16 (e.g. display_resume_after_wake)
 * clears. */
void display_show_message_fast(const char *msg);

/* Push a caller-owned 160x160 1bpp Palm canvas (stride 20, MSB-first,
 * 1 = ink) into every REGION_SCREEN of the active layout. `clean` selects the
 * GC16 quality waveform (menu open/close and periodic de-ghost) instead of the
 * fast A2 waveform used for selection/list updates. The display task must be
 * parked; the host menu's active flag keeps display_refresh() from repainting
 * the Palm framebuffer over the menu. */
void display_show_screen(const uint8_t *fb, bool clean);

/* Same as display_show_screen() but with the quality waveform (IT8951 INIT):
 * the host menu's manual REFRESH / de-ghost action. Use sparingly (~1.3 s on
 * PaperS3). */
void display_show_screen_quality(const uint8_t *fb);

/* Sleep coordination (called from the CPU task around esp_light_sleep_start,
 * while the display task is parked so there is no concurrent SPI). */
void display_blank_for_sleep(void);
void display_resume_after_wake(void);

/* --- Host UI bars -------------------------------------------------------
 * The layout only covers the Palm surface. On the PaperS3 panel the strips to
 * the left and right of every region are free; because the panel is presented
 * rotated 90 deg CCW, they become the TOP and BOTTOM edges in portrait. The
 * firmware draws imported 1bpp artwork there (menu/logo/refresh on top,
 * power/date/address/scroll/todo/memo on the bottom).
 *
 * Taps in those strips never reach the emulated digitizer: input.c asks
 * display_host_hit() and dispatches the action instead. */
#define DISPLAY_HOST_TOP_INSET 96   /* panel px reserved for the top bar */
#define DISPLAY_HOST_PALM_GAP  26   /* whitespace between a bar and the Palm band */
typedef enum {
    HOST_ACT_NONE = 0,
    HOST_ACT_MENU,        /* pause emulation, show the (empty) menu */
    HOST_ACT_REFRESH,     /* full-panel GC16 repaint (de-ghost) */
    HOST_ACT_POWER,       /* save RAM, then power the device off */
    HOST_ACT_DATEBOOK,    /* vchrHard1 */
    HOST_ACT_ADDRESS,     /* vchrHard2 */
    HOST_ACT_TODO,        /* vchrHard3 */
    HOST_ACT_MEMO,        /* vchrHard4 */
    HOST_ACT_PAGE_UP,     /* vchrPageUp */
    HOST_ACT_PAGE_DOWN,   /* vchrPageDown */
} host_action_t;

/* Draw both bars and push them. Call with the display task parked (or before
 * any task starts), from display_draw_static / display_resume_after_wake. */
void display_host_bars_draw(void);

/* Map a panel-space touch to a host action, or HOST_ACT_NONE. Cheap; safe to
 * call from the input task. */
host_action_t display_host_hit(int panel_x, int panel_y);

/* Repaint the whole panel with GC16 from the backend's composed image (clears
 * ghosting). MUST run on the display task, the sole panel owner. */
void display_force_refresh(void);

/* Measure and log (over serial, as "= WAVE ..." lines) how long each IT8951
 * waveform mode takes to complete, for the full panel and the live screen
 * region. MUST be called from the display task (sole IT8951 owner) — main.c
 * services the debug-console `wavetime` request from there. Flashes the panel
 * and restores the live screen + silkscreen when done. */
void display_run_waveform_benchmark(void);

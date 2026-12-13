#pragma once

/* Host-side menu and /install file browser.
 *
 * This module is pure C (no ESP-IDF, no SD, no emulator state): it owns the
 * page state machine and renders into a 160x160 1bpp Palm canvas. main.c feeds
 * it taps/keys, executes the HOSTUI_CMD_* commands it returns, and calls the
 * set_* functions with the results. Keeping the policy here makes the menu
 * testable on the host harness.
 *
 * Pages:
 *   MENU          Resume / Files / Save RAM / Backup / Restore / Refresh / About / Power
 *   FILES         flat listing of /install (.prc/.pdb/.pqa only)
 *   CONFIRM       file name/size/DB name + replace warning + Install/Cancel
 *   BACKUP_CONFIRM    "back up all user data to /backup?"
 *   RESTORE_CONFIRM1  first restore warning ("continue")
 *   RESTORE_CONFIRM2  final restore warning ("restore")
 *   BUSY          transient "READING..." / "SAVING..." / "INSTALLING..."
 *   RESULT        success/failure; back target Files, Menu or Reboot
 *   ABOUT         version/JIT/state information
 *   POWER         power-off confirmation
 */

#include <stdint.h>
#include <stdbool.h>

#include "hostui_canvas.h"

#define HOSTUI_MAX_ENTRIES 16
#define HOSTUI_NAME_MAX    128

typedef struct {
    char     name[HOSTUI_NAME_MAX];
    uint32_t size;
} hostui_entry_t;

typedef enum {
    HOSTUI_PAGE_MENU = 0,
    HOSTUI_PAGE_FILES,
    HOSTUI_PAGE_CONFIRM,
    HOSTUI_PAGE_BACKUP_CONFIRM,
    HOSTUI_PAGE_RESTORE_CONFIRM1,
    HOSTUI_PAGE_RESTORE_CONFIRM2,
    HOSTUI_PAGE_BUSY,
    HOSTUI_PAGE_RESULT,
    HOSTUI_PAGE_ABOUT,
    HOSTUI_PAGE_POWER,
} hostui_page_t;

typedef enum {
    HOSTUI_CMD_NONE = 0,
    HOSTUI_CMD_RESUME,    /* close the menu and resume emulation */
    HOSTUI_CMD_SAVE,      /* save the emulated RAM image */
    HOSTUI_CMD_REFRESH,   /* repaint the current page with GC16 */
    HOSTUI_CMD_POWER,     /* save + deep sleep (does not return) */
    HOSTUI_CMD_SCAN,      /* main: list /install into the menu */
    HOSTUI_CMD_PREPARE,   /* main: read+validate file_name, then set_confirm */
    HOSTUI_CMD_INSTALL,   /* main: install the prepared image */
    HOSTUI_CMD_BACKUP,    /* main: write RAM databases to /backup */
    HOSTUI_CMD_RESTORE,   /* main: restore /backup into RAM */
    HOSTUI_CMD_REBOOT,    /* main: warm reset after a restore */
} hostui_cmd_t;

/* What the left button of the result page does. HOSTUI_BACK_REBOOT replaces
 * the two-button layout with a single [REBOOT] button (a restore that changed
 * databases must not resume the OS without a warm reset). */
typedef enum {
    HOSTUI_BACK_FILES = 0,
    HOSTUI_BACK_MENU,
    HOSTUI_BACK_REBOOT,
} hostui_result_back_t;

typedef enum {
    HOSTUI_KEY_UP = 1,
    HOSTUI_KEY_DOWN,
    HOSTUI_KEY_BACK,
    HOSTUI_KEY_REFRESH,
} hostui_key_t;

typedef struct {
    hostui_page_t page;
    int  menu_sel;                 /* 0..7 on the menu page */
    hostui_entry_t entries[HOSTUI_MAX_ENTRIES];
    int  entry_count;
    int  list_first;               /* first visible row */
    int  list_sel;                 /* selected entry (absolute index) */
    char file_name[HOSTUI_NAME_MAX];
    char db_name[33];
    uint32_t file_size;
    bool replace;                  /* same-named DB exists */
    char busy_text[40];
    char result_title[24];
    char result_line1[40];
    char result_line2[40];
    bool result_ok;
    hostui_result_back_t result_back;
    char about[4][40];
} hostui_t;

void hostui_init(hostui_t *ui);
void hostui_enter(hostui_t *ui);      /* reset to the main menu page */

/* Feed a tap in Palm-screen coordinates (0..159). Returns the command main.c
 * should execute; navigation-only taps return HOSTUI_CMD_NONE (render after). */
hostui_cmd_t hostui_tap(hostui_t *ui, int x, int y);

/* Feed a hardware/menu key (HOSTUI_KEY_*). Same return contract. */
hostui_cmd_t hostui_key(hostui_t *ui, int key);

/* Render the current page into a HOSTUI_CANVAS_BYTES buffer. */
void hostui_render(const hostui_t *ui, uint8_t fb[HOSTUI_CANVAS_BYTES]);

/* Result plumbing used by main.c after executing a command. */
void hostui_clear_entries(hostui_t *ui);
bool hostui_add_entry(hostui_t *ui, const char *name, uint32_t size);
void hostui_files_ready(hostui_t *ui);
void hostui_set_busy(hostui_t *ui, const char *text);
void hostui_set_confirm(hostui_t *ui, const char *file, uint32_t size,
                        const char *db, bool replace);
void hostui_set_result(hostui_t *ui, bool ok, const char *title,
                       const char *line1, const char *line2,
                       hostui_result_back_t back);
void hostui_set_about(hostui_t *ui, const char *l1, const char *l2,
                      const char *l3, const char *l4);

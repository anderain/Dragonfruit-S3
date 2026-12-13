/* Host-side tests for the pure menu/page state machine and canvas. Build/run
 * through the CMake host build (test_hostui target); no ESP-IDF, no SD and no
 * emulator core are needed. */

#include "hostui.h"
#include "hostui_canvas.h"

#include <stdio.h>
#include <string.h>

static int failures = 0;

#define CHECK(cond) do { \
    if (!(cond)) { \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        failures++; \
    } \
} while (0)

static hostui_t ui;
static uint8_t canvas[HOSTUI_CANVAS_BYTES];

static void reset(void)
{
    hostui_init(&ui);
    hostui_enter(&ui);
}

/* Tap the centre of menu row `row` (rows start at y=16, pitch 14). */
static hostui_cmd_t tap_menu_row(int row)
{
    return hostui_tap(&ui, 80, 16 + row * 14 + 6);
}

static void add_files(int n)
{
    hostui_clear_entries(&ui);
    for (int i = 0; i < n; i++) {
        char name[64];
        snprintf(name, sizeof name, "FILE%02d.PRC", i);
        CHECK(hostui_add_entry(&ui, name, (uint32_t)(i + 1) * 1024));
    }
    hostui_files_ready(&ui);
}

static void test_menu(void)
{
    reset();
    CHECK(ui.page == HOSTUI_PAGE_MENU);
    CHECK(ui.menu_sel == 0);

    CHECK(tap_menu_row(0) == HOSTUI_CMD_RESUME);
    CHECK(tap_menu_row(1) == HOSTUI_CMD_SCAN);
    CHECK(ui.page == HOSTUI_PAGE_BUSY);
    CHECK(strstr(ui.busy_text, "INSTALL") != NULL);

    reset();
    CHECK(tap_menu_row(2) == HOSTUI_CMD_SAVE);

    reset();
    CHECK(tap_menu_row(3) == HOSTUI_CMD_NONE);
    CHECK(ui.page == HOSTUI_PAGE_BACKUP_CONFIRM);
    CHECK(hostui_tap(&ui, 40, 140) == HOSTUI_CMD_BACKUP);
    CHECK(ui.page == HOSTUI_PAGE_BUSY);

    reset();
    CHECK(tap_menu_row(4) == HOSTUI_CMD_NONE);
    CHECK(ui.page == HOSTUI_PAGE_RESTORE_CONFIRM1);
    CHECK(hostui_tap(&ui, 40, 140) == HOSTUI_CMD_NONE);
    CHECK(ui.page == HOSTUI_PAGE_RESTORE_CONFIRM2);
    CHECK(hostui_tap(&ui, 40, 140) == HOSTUI_CMD_RESTORE);
    CHECK(ui.page == HOSTUI_PAGE_BUSY);

    /* Restore confirm 2 back arrow returns to confirm 1. */
    reset();
    CHECK(tap_menu_row(4) == HOSTUI_CMD_NONE);
    CHECK(hostui_tap(&ui, 40, 140) == HOSTUI_CMD_NONE);
    CHECK(hostui_tap(&ui, 5, 5) == HOSTUI_CMD_NONE);
    CHECK(ui.page == HOSTUI_PAGE_RESTORE_CONFIRM1);

    reset();
    CHECK(tap_menu_row(5) == HOSTUI_CMD_REFRESH);

    reset();
    CHECK(tap_menu_row(6) == HOSTUI_CMD_NONE);
    CHECK(ui.page == HOSTUI_PAGE_ABOUT);
    CHECK(hostui_tap(&ui, 80, 140) == HOSTUI_CMD_NONE);
    CHECK(ui.page == HOSTUI_PAGE_MENU);

    reset();
    CHECK(tap_menu_row(7) == HOSTUI_CMD_NONE);
    CHECK(ui.page == HOSTUI_PAGE_POWER);
    CHECK(hostui_tap(&ui, 40, 140) == HOSTUI_CMD_POWER);

    /* Title back arrow: menu -> resume; files -> menu. */
    reset();
    CHECK(hostui_tap(&ui, 5, 5) == HOSTUI_CMD_RESUME);
    reset();
    add_files(3);
    CHECK(hostui_tap(&ui, 5, 5) == HOSTUI_CMD_NONE);
    CHECK(ui.page == HOSTUI_PAGE_MENU);
}

static void test_files(void)
{
    reset();
    add_files(10);
    CHECK(ui.page == HOSTUI_PAGE_FILES);
    CHECK(ui.entry_count == 10);
    CHECK(ui.list_first == 0);

    /* Rows are complete; tap row 2 selects FILE02.PRC. */
    CHECK(hostui_tap(&ui, 30, 16 + 2 * 14 + 6) == HOSTUI_CMD_PREPARE);
    CHECK(strcmp(ui.file_name, "FILE02.PRC") == 0);
    CHECK(ui.page == HOSTUI_PAGE_BUSY);

    /* Footer right pages forward, footer left pages back. */
    ui.page = HOSTUI_PAGE_FILES;
    CHECK(hostui_tap(&ui, 140, 140) == HOSTUI_CMD_NONE);
    CHECK(ui.list_first == 8);
    CHECK(hostui_tap(&ui, 20, 140) == HOSTUI_CMD_NONE);
    CHECK(ui.list_first == 0);

    /* Key navigation pages the list (the bottom bar's scroll buttons). */
    CHECK(hostui_key(&ui, HOSTUI_KEY_DOWN) == HOSTUI_CMD_NONE);
    CHECK(ui.list_first == 8);
    CHECK(hostui_key(&ui, HOSTUI_KEY_UP) == HOSTUI_CMD_NONE);
    CHECK(ui.list_first == 0);

    /* Confirm page: Install / Cancel. */
    ui.page = HOSTUI_PAGE_FILES;
    hostui_set_confirm(&ui, "TEST.PRC", 4096, "TESTDB", true);
    CHECK(ui.page == HOSTUI_PAGE_CONFIRM);
    CHECK(hostui_tap(&ui, 140, 140) == HOSTUI_CMD_NONE);
    CHECK(ui.page == HOSTUI_PAGE_FILES);
    hostui_set_confirm(&ui, "TEST.PRC", 4096, "TESTDB", true);
    CHECK(hostui_tap(&ui, 40, 140) == HOSTUI_CMD_INSTALL);
    CHECK(ui.page == HOSTUI_PAGE_BUSY);

    /* Result page: Files / Resume. */
    hostui_set_result(&ui, true, "INSTALLED", "TESTDB", "", HOSTUI_BACK_FILES);
    CHECK(ui.page == HOSTUI_PAGE_RESULT);
    CHECK(hostui_tap(&ui, 40, 140) == HOSTUI_CMD_NONE);
    CHECK(ui.page == HOSTUI_PAGE_FILES);
    hostui_set_result(&ui, true, "INSTALLED", "TESTDB", "", HOSTUI_BACK_FILES);
    CHECK(hostui_tap(&ui, 140, 140) == HOSTUI_CMD_RESUME);

    /* Backup result returns to MENU. */
    hostui_set_result(&ui, true, "BACKUP DONE", "10 OK 0 FAIL", "",
                      HOSTUI_BACK_MENU);
    CHECK(hostui_tap(&ui, 40, 140) == HOSTUI_CMD_NONE);
    CHECK(ui.page == HOSTUI_PAGE_MENU);

    /* Restore result is reboot-only: no RESUME, no back-arrow escape. */
    hostui_set_result(&ui, true, "RESTORE DONE", "10 OK 0 FAIL",
                      "STATE SAVED AFTER BOOT", HOSTUI_BACK_REBOOT);
    CHECK(hostui_tap(&ui, 140, 140) == HOSTUI_CMD_NONE);
    CHECK(hostui_tap(&ui, 5, 5) == HOSTUI_CMD_NONE);
    CHECK(ui.page == HOSTUI_PAGE_RESULT);
    CHECK(hostui_tap(&ui, 40, 140) == HOSTUI_CMD_REBOOT);
}

static void test_render(void)
{
    reset();
    memset(canvas, 0xAA, sizeof canvas);
    hostui_render(&ui, canvas);
    /* The title bar is filled black (white glyphs sit on top). Check the
     * far-right edge, away from the title text. */
    for (int y = 0; y < 12; y++) {
        const int x = HOSTUI_CANVAS_W - 1;
        CHECK((canvas[y * HOSTUI_CANVAS_STRIDE + (x >> 3)] &
               (0x80u >> (x & 7))) != 0);
    }

    /* Long names are truncated, never read past the cell. */
    hostui_clear_entries(&ui);
    char longname[200];
    memset(longname, 'A', sizeof longname - 1);
    longname[sizeof longname - 1] = '\0';
    CHECK(hostui_add_entry(&ui, longname, 123456));
    hostui_files_ready(&ui);
    hostui_render(&ui, canvas);

    /* Every page renders without touching memory outside the canvas. We cannot
     * prove that here, but at least exercise each one. */
    hostui_set_confirm(&ui, longname, 123456, "LONGDBNAME", true);
    hostui_render(&ui, canvas);

    ui.page = HOSTUI_PAGE_BACKUP_CONFIRM;
    hostui_render(&ui, canvas);
    ui.page = HOSTUI_PAGE_RESTORE_CONFIRM1;
    hostui_render(&ui, canvas);
    ui.page = HOSTUI_PAGE_RESTORE_CONFIRM2;
    hostui_render(&ui, canvas);

    hostui_set_busy(&ui, "INSTALLING");
    hostui_render(&ui, canvas);
    hostui_set_result(&ui, false, "INSTALL FAILED", "DATA MANAGER ERROR",
                      "STEP 8 ERR 0205", HOSTUI_BACK_FILES);
    hostui_render(&ui, canvas);
    hostui_set_result(&ui, true, "RESTORE DONE", "10 OK 0 FAIL",
                      "STATE SAVED AFTER BOOT", HOSTUI_BACK_REBOOT);
    hostui_render(&ui, canvas);
    ui.page = HOSTUI_PAGE_ABOUT;
    hostui_render(&ui, canvas);
    ui.page = HOSTUI_PAGE_POWER;
    hostui_render(&ui, canvas);
}

int main(void)
{
    test_menu();
    test_files();
    test_render();
    if (failures) {
        printf("%d hostui test(s) failed\n", failures);
        return 1;
    }
    printf("ALL HOSTUI TESTS PASSED\n");
    return 0;
}

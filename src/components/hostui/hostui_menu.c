#include "hostui.h"
#include "hostui_canvas.h"

#include <stddef.h>
#include <stdio.h>
#include <string.h>

#define TITLE_H       12
#define ROW_Y0        16
#define ROW_H         14
#define ROW_TEXT_DY   3
#define ROWS_PER_PAGE 8
#define FOOTER_Y      138
#define BTN_Y         132
#define BTN_H         18
#define TEXT_COLS     25

#define MENU_ITEMS 8
static const char *const MENU_LABEL[MENU_ITEMS] = {
    "RESUME",
    "FILES / INSTALL",
    "SAVE RAM",
    "BACKUP DBs",
    "RESTORE DBs",
    "REFRESH SCREEN",
    "ABOUT",
    "POWER OFF",
};

static void copy_str(char *dst, size_t n, const char *src)
{
    if (n == 0) return;
    if (!src) { dst[0] = '\0'; return; }
    size_t i = 0;
    for (; src[i] && i + 1 < n; i++) dst[i] = src[i];
    dst[i] = '\0';
}

static void draw_title(uint8_t *fb, const char *title)
{
    hostui_cv_fill(fb, 0, 0, HOSTUI_CANVAS_W, TITLE_H, 1);
    hostui_cv_text(fb, 3, 2, "<", 0);
    hostui_cv_textn(fb, 11, 2, title, 24, 0);
}

static void draw_button(uint8_t *fb, int x, int y, int w, const char *label)
{
    hostui_cv_fill(fb, x, y, w, BTN_H, 1);
    int tw = (int)strlen(label) * 6 - 1;
    int tx = x + (w - tw) / 2;
    if (tx < x + 2) tx = x + 2;
    hostui_cv_text(fb, tx, y + 5, label, 0);
}

static void fmt_size(char *out, size_t n, uint32_t sz)
{
    if (sz >= 1024u * 1024u)
        snprintf(out, n, "%lu.%luM", (unsigned long)(sz / (1024u * 1024u)),
                 (unsigned long)((sz / (1024u * 1024u / 10u)) % 10u));
    else if (sz >= 1024u)
        snprintf(out, n, "%luK", (unsigned long)(sz / 1024u));
    else
        snprintf(out, n, "%luB", (unsigned long)sz);
}

static void draw_menu(uint8_t *fb, const hostui_t *ui)
{
    draw_title(fb, "MENU");
    for (int i = 0; i < MENU_ITEMS; i++) {
        int y = ROW_Y0 + i * ROW_H;
        bool sel = (i == ui->menu_sel);
        if (sel) hostui_cv_fill(fb, 2, y, 156, ROW_H - 1, 1);
        hostui_cv_textn(fb, 6, y + ROW_TEXT_DY, MENU_LABEL[i], 24,
                        sel ? 0 : 1);
    }
    hostui_cv_text(fb, 4, FOOTER_Y + 8, "TAP A ROW TO SELECT", 1);
}

static void draw_files(uint8_t *fb, const hostui_t *ui)
{
    draw_title(fb, "/INSTALL");

    if (ui->entry_count == 0) {
        hostui_cv_text_center(fb, 52, "NO FILES", 1);
        hostui_cv_text_center(fb, 68, "COPY .PRC/.PDB", 1);
        hostui_cv_text_center(fb, 80, "TO /INSTALL", 1);
    } else {
        for (int row = 0; row < ROWS_PER_PAGE; row++) {
            int idx = ui->list_first + row;
            if (idx >= ui->entry_count) break;
            int y = ROW_Y0 + row * ROW_H;
            bool sel = (idx == ui->list_sel);
            if (sel) hostui_cv_fill(fb, 2, y, 156, ROW_H - 1, 1);
            uint8_t ink = sel ? 0 : 1;
            hostui_cv_textn(fb, 4, y + ROW_TEXT_DY, ui->entries[idx].name, 19, ink);
            char sz[12];
            fmt_size(sz, sizeof sz, ui->entries[idx].size);
            int sw = (int)strlen(sz) * 6 - 1;
            hostui_cv_text(fb, 156 - sw, y + ROW_TEXT_DY, sz, ink);
        }
    }

    int pages = (ui->entry_count + ROWS_PER_PAGE - 1) / ROWS_PER_PAGE;
    if (pages < 1) pages = 1;
    int page = ui->list_first / ROWS_PER_PAGE + 1;
    char pg[24];
    snprintf(pg, sizeof pg, "%u/%u", (unsigned)page, (unsigned)pages);
    hostui_cv_text(fb, 4, FOOTER_Y, "<", 1);
    hostui_cv_text_center(fb, FOOTER_Y, pg, 1);
    hostui_cv_text(fb, 148, FOOTER_Y, ">", 1);
}

static void draw_confirm(uint8_t *fb, const hostui_t *ui)
{
    draw_title(fb, "INSTALL");
    hostui_cv_textn(fb, 4, 20, ui->file_name, TEXT_COLS, 1);

    char sz[20];
    fmt_size(sz, sizeof sz, ui->file_size);
    char line[40];
    snprintf(line, sizeof line, "%s TO PALM", sz);
    hostui_cv_textn(fb, 4, 34, line, TEXT_COLS, 1);

    if (ui->db_name[0]) {
        snprintf(line, sizeof line, "DB: %s", ui->db_name);
        hostui_cv_textn(fb, 4, 52, line, TEXT_COLS, 1);
    }
    if (ui->replace) {
        hostui_cv_textn(fb, 4, 66, "! REPLACES EXISTING", TEXT_COLS, 1);
        hostui_cv_textn(fb, 4, 78, "  DATABASE", TEXT_COLS, 1);
    }

    draw_button(fb, 8, BTN_Y, 68, "INSTALL");
    draw_button(fb, 84, BTN_Y, 68, "CANCEL");
}

static void draw_backup_confirm(uint8_t *fb)
{
    draw_title(fb, "BACKUP");
    hostui_cv_textn(fb, 4, 26, "PIM + FLAGGED DBs", TEXT_COLS, 1);
    hostui_cv_textn(fb, 4, 42, "TO /BACKUP", TEXT_COLS, 1);
    hostui_cv_textn(fb, 4, 62, "OVERWRITES SAME NAMES", TEXT_COLS, 1);
    draw_button(fb, 8, BTN_Y, 68, "BACKUP");
    draw_button(fb, 84, BTN_Y, 68, "CANCEL");
}

static void draw_restore_confirm1(uint8_t *fb)
{
    draw_title(fb, "RESTORE");
    hostui_cv_textn(fb, 4, 26, "FROM /BACKUP", TEXT_COLS, 1);
    hostui_cv_textn(fb, 4, 42, "REPLACES RAM DATA", TEXT_COLS, 1);
    hostui_cv_textn(fb, 4, 62, "BACK UP FIRST IF NEEDED", TEXT_COLS, 1);
    hostui_cv_textn(fb, 4, 78, "UP TO 16 FILES", TEXT_COLS, 1);
    draw_button(fb, 8, BTN_Y, 68, "CONTINUE");
    draw_button(fb, 84, BTN_Y, 68, "CANCEL");
}

static void draw_restore_confirm2(uint8_t *fb)
{
    draw_title(fb, "RESTORE?");
    hostui_cv_textn(fb, 4, 34, "THIS CANNOT BE UNDONE", TEXT_COLS, 1);
    hostui_cv_textn(fb, 4, 52, "STATE SAVED AFTER BOOT", TEXT_COLS, 1);
    draw_button(fb, 8, BTN_Y, 68, "RESTORE");
    draw_button(fb, 84, BTN_Y, 68, "CANCEL");
}

static void draw_busy(uint8_t *fb, const hostui_t *ui)
{
    draw_title(fb, "PLEASE WAIT");
    hostui_cv_text_center(fb, 68, ui->busy_text, 1);
    hostui_cv_text_center(fb, 92, "DO NOT TOUCH", 1);
}

static void draw_result(uint8_t *fb, const hostui_t *ui)
{
    draw_title(fb, ui->result_title[0] ? ui->result_title : "RESULT");
    hostui_cv_textn(fb, 4, 24, ui->result_line1, TEXT_COLS, 1);
    hostui_cv_textn(fb, 4, 38, ui->result_line2, TEXT_COLS, 1);

    if (ui->result_back == HOSTUI_BACK_REBOOT) {
        draw_button(fb, 28, BTN_Y, 104, "REBOOT");
    } else {
        draw_button(fb, 8, BTN_Y, 68,
                    ui->result_back == HOSTUI_BACK_MENU ? "MENU" : "FILES");
        draw_button(fb, 84, BTN_Y, 68, "RESUME");
    }
}

static void draw_about(uint8_t *fb, const hostui_t *ui)
{
    draw_title(fb, "ABOUT");
    for (int i = 0; i < 4; i++)
        hostui_cv_textn(fb, 4, 22 + i * 14, ui->about[i], TEXT_COLS, 1);
    draw_button(fb, 46, BTN_Y, 68, "BACK");
}

static void draw_power(uint8_t *fb)
{
    draw_title(fb, "POWER OFF");
    hostui_cv_text_center(fb, 40, "POWER OFF?", 1);
    hostui_cv_text_center(fb, 58, "SAVE RAM + SLEEP", 1);
    draw_button(fb, 8, BTN_Y, 68, "OFF");
    draw_button(fb, 84, BTN_Y, 68, "CANCEL");
}

void hostui_init(hostui_t *ui)
{
    if (!ui) return;
    memset(ui, 0, sizeof *ui);
    ui->page = HOSTUI_PAGE_MENU;
    copy_str(ui->about[0], sizeof ui->about[0], "DRAGONFRUIT-S3");
    copy_str(ui->about[1], sizeof ui->about[1], "PALM IIIX 3.1");
    copy_str(ui->about[2], sizeof ui->about[2], "JIT");
    copy_str(ui->about[3], sizeof ui->about[3], "");
}

void hostui_enter(hostui_t *ui)
{
    if (!ui) return;
    char about[4][40];
    memcpy(about, ui->about, sizeof about);
    memset(ui, 0, sizeof *ui);
    memcpy(ui->about, about, sizeof about);
    ui->page = HOSTUI_PAGE_MENU;
    ui->menu_sel = 0;
}

void hostui_clear_entries(hostui_t *ui)
{
    ui->entry_count = 0;
    ui->list_first = 0;
    ui->list_sel = 0;
    ui->page = HOSTUI_PAGE_FILES;
}

bool hostui_add_entry(hostui_t *ui, const char *name, uint32_t size)
{
    if (!ui || !name || ui->entry_count >= HOSTUI_MAX_ENTRIES) return false;
    hostui_entry_t *e = &ui->entries[ui->entry_count];
    copy_str(e->name, sizeof e->name, name);
    e->size = size;
    ui->entry_count++;
    return true;
}

void hostui_files_ready(hostui_t *ui)
{
    ui->page = HOSTUI_PAGE_FILES;
    ui->list_first = 0;
    ui->list_sel = 0;
}

void hostui_set_busy(hostui_t *ui, const char *text)
{
    ui->page = HOSTUI_PAGE_BUSY;
    copy_str(ui->busy_text, sizeof ui->busy_text, text);
}

void hostui_set_confirm(hostui_t *ui, const char *file, uint32_t size,
                        const char *db, bool replace)
{
    ui->page = HOSTUI_PAGE_CONFIRM;
    copy_str(ui->file_name, sizeof ui->file_name, file);
    ui->file_size = size;
    copy_str(ui->db_name, sizeof ui->db_name, db);
    ui->replace = replace;
}

void hostui_set_result(hostui_t *ui, bool ok, const char *title,
                       const char *line1, const char *line2,
                       hostui_result_back_t back)
{
    ui->page = HOSTUI_PAGE_RESULT;
    ui->result_ok = ok;
    ui->result_back = back;
    copy_str(ui->result_title, sizeof ui->result_title, title);
    copy_str(ui->result_line1, sizeof ui->result_line1, line1);
    copy_str(ui->result_line2, sizeof ui->result_line2, line2);
}

void hostui_set_about(hostui_t *ui, const char *l1, const char *l2,
                      const char *l3, const char *l4)
{
    copy_str(ui->about[0], sizeof ui->about[0], l1);
    copy_str(ui->about[1], sizeof ui->about[1], l2);
    copy_str(ui->about[2], sizeof ui->about[2], l3);
    copy_str(ui->about[3], sizeof ui->about[3], l4);
}

static hostui_cmd_t back_action(hostui_t *ui)
{
    switch (ui->page) {
    case HOSTUI_PAGE_MENU:    return HOSTUI_CMD_RESUME;
    case HOSTUI_PAGE_FILES:   ui->page = HOSTUI_PAGE_MENU; return HOSTUI_CMD_NONE;
    case HOSTUI_PAGE_CONFIRM: ui->page = HOSTUI_PAGE_FILES; return HOSTUI_CMD_NONE;
    case HOSTUI_PAGE_BACKUP_CONFIRM:
        ui->page = HOSTUI_PAGE_MENU;
        return HOSTUI_CMD_NONE;
    case HOSTUI_PAGE_RESTORE_CONFIRM1:
        ui->page = HOSTUI_PAGE_MENU;
        return HOSTUI_CMD_NONE;
    case HOSTUI_PAGE_RESTORE_CONFIRM2:
        ui->page = HOSTUI_PAGE_RESTORE_CONFIRM1;
        return HOSTUI_CMD_NONE;
    case HOSTUI_PAGE_RESULT:
        if (ui->result_back == HOSTUI_BACK_REBOOT)
            return HOSTUI_CMD_NONE;       /* a restore must be rebooted */
        ui->page = (ui->result_back == HOSTUI_BACK_MENU) ? HOSTUI_PAGE_MENU
                                                         : HOSTUI_PAGE_FILES;
        return HOSTUI_CMD_NONE;
    case HOSTUI_PAGE_ABOUT:   ui->page = HOSTUI_PAGE_MENU; return HOSTUI_CMD_NONE;
    case HOSTUI_PAGE_POWER:   ui->page = HOSTUI_PAGE_MENU; return HOSTUI_CMD_NONE;
    case HOSTUI_PAGE_BUSY:
    default:                  return HOSTUI_CMD_NONE;
    }
}

static void list_page(hostui_t *ui, int dir)
{
    if (ui->entry_count == 0) return;
    int pages = (ui->entry_count + ROWS_PER_PAGE - 1) / ROWS_PER_PAGE;
    int page = ui->list_first / ROWS_PER_PAGE;
    page += dir;
    if (page < 0) page = 0;
    if (page >= pages) page = pages - 1;
    ui->list_first = page * ROWS_PER_PAGE;
    if (ui->list_sel < ui->list_first) ui->list_sel = ui->list_first;
    if (ui->list_sel >= ui->list_first + ROWS_PER_PAGE)
        ui->list_sel = ui->list_first + ROWS_PER_PAGE - 1;
    if (ui->list_sel >= ui->entry_count) ui->list_sel = ui->entry_count - 1;
}

static hostui_cmd_t menu_row(hostui_t *ui, int row)
{
    ui->menu_sel = row;
    switch (row) {
    case 0: return HOSTUI_CMD_RESUME;
    case 1:
        ui->page = HOSTUI_PAGE_BUSY;
        copy_str(ui->busy_text, sizeof ui->busy_text, "READING /INSTALL");
        return HOSTUI_CMD_SCAN;
    case 2:
        ui->page = HOSTUI_PAGE_BUSY;
        copy_str(ui->busy_text, sizeof ui->busy_text, "SAVING RAM");
        return HOSTUI_CMD_SAVE;
    case 3: ui->page = HOSTUI_PAGE_BACKUP_CONFIRM;  return HOSTUI_CMD_NONE;
    case 4: ui->page = HOSTUI_PAGE_RESTORE_CONFIRM1; return HOSTUI_CMD_NONE;
    case 5: return HOSTUI_CMD_REFRESH;
    case 6: ui->page = HOSTUI_PAGE_ABOUT; return HOSTUI_CMD_NONE;
    case 7: ui->page = HOSTUI_PAGE_POWER; return HOSTUI_CMD_NONE;
    default: return HOSTUI_CMD_NONE;
    }
}

hostui_cmd_t hostui_tap(hostui_t *ui, int x, int y)
{
    if (!ui) return HOSTUI_CMD_NONE;
    if (y < TITLE_H && x < 20)
        return back_action(ui);       /* title bar back arrow */

    switch (ui->page) {
    case HOSTUI_PAGE_MENU: {
        int row = (y - ROW_Y0) / ROW_H;
        if (y >= ROW_Y0 && row >= 0 && row < MENU_ITEMS)
            return menu_row(ui, row);
        return HOSTUI_CMD_NONE;
    }
    case HOSTUI_PAGE_FILES: {
        if (y >= FOOTER_Y - 4) {
            list_page(ui, x < 80 ? -1 : 1);
            return HOSTUI_CMD_NONE;
        }
        int row = (y - ROW_Y0) / ROW_H;
        int idx = ui->list_first + row;
        if (y >= ROW_Y0 && row >= 0 && row < ROWS_PER_PAGE &&
            idx >= 0 && idx < ui->entry_count) {
            ui->list_sel = idx;
            copy_str(ui->file_name, sizeof ui->file_name, ui->entries[idx].name);
            ui->file_size = ui->entries[idx].size;
            ui->page = HOSTUI_PAGE_BUSY;
            copy_str(ui->busy_text, sizeof ui->busy_text, "READING FILE");
            return HOSTUI_CMD_PREPARE;
        }
        return HOSTUI_CMD_NONE;
    }
    case HOSTUI_PAGE_CONFIRM:
        if (y >= BTN_Y && y < BTN_Y + BTN_H) {
            if (x >= 8 && x < 76) {
                ui->page = HOSTUI_PAGE_BUSY;
                copy_str(ui->busy_text, sizeof ui->busy_text, "INSTALLING");
                return HOSTUI_CMD_INSTALL;
            }
            if (x >= 84 && x < 152)
                ui->page = HOSTUI_PAGE_FILES;
        }
        return HOSTUI_CMD_NONE;
    case HOSTUI_PAGE_BACKUP_CONFIRM:
        if (y >= BTN_Y && y < BTN_Y + BTN_H) {
            if (x >= 8 && x < 76) {
                ui->page = HOSTUI_PAGE_BUSY;
                copy_str(ui->busy_text, sizeof ui->busy_text, "BACKING UP");
                return HOSTUI_CMD_BACKUP;
            }
            if (x >= 84 && x < 152)
                ui->page = HOSTUI_PAGE_MENU;
        }
        return HOSTUI_CMD_NONE;
    case HOSTUI_PAGE_RESTORE_CONFIRM1:
        if (y >= BTN_Y && y < BTN_Y + BTN_H) {
            if (x >= 8 && x < 76)
                ui->page = HOSTUI_PAGE_RESTORE_CONFIRM2;
            else if (x >= 84 && x < 152)
                ui->page = HOSTUI_PAGE_MENU;
        }
        return HOSTUI_CMD_NONE;
    case HOSTUI_PAGE_RESTORE_CONFIRM2:
        if (y >= BTN_Y && y < BTN_Y + BTN_H) {
            if (x >= 8 && x < 76) {
                ui->page = HOSTUI_PAGE_BUSY;
                copy_str(ui->busy_text, sizeof ui->busy_text, "RESTORING");
                return HOSTUI_CMD_RESTORE;
            }
            if (x >= 84 && x < 152)
                ui->page = HOSTUI_PAGE_MENU;
        }
        return HOSTUI_CMD_NONE;
    case HOSTUI_PAGE_RESULT:
        if (y >= BTN_Y && y < BTN_Y + BTN_H) {
            if (ui->result_back == HOSTUI_BACK_REBOOT) {
                if (x >= 28 && x < 132) return HOSTUI_CMD_REBOOT;
                return HOSTUI_CMD_NONE;
            }
            if (x >= 8 && x < 76) {
                ui->page = (ui->result_back == HOSTUI_BACK_MENU) ? HOSTUI_PAGE_MENU
                                                                 : HOSTUI_PAGE_FILES;
                return HOSTUI_CMD_NONE;
            }
            if (x >= 84 && x < 152) return HOSTUI_CMD_RESUME;
        }
        return HOSTUI_CMD_NONE;
    case HOSTUI_PAGE_ABOUT:
        if (y >= BTN_Y && y < BTN_Y + BTN_H && x >= 46 && x < 114) {
            ui->page = HOSTUI_PAGE_MENU;
            return HOSTUI_CMD_NONE;
        }
        return HOSTUI_CMD_NONE;
    case HOSTUI_PAGE_POWER:
        if (y >= BTN_Y && y < BTN_Y + BTN_H) {
            if (x >= 8 && x < 76) return HOSTUI_CMD_POWER;
            if (x >= 84 && x < 152)
                ui->page = HOSTUI_PAGE_MENU;
        }
        return HOSTUI_CMD_NONE;
    case HOSTUI_PAGE_BUSY:
    default:
        return HOSTUI_CMD_NONE;
    }
}

hostui_cmd_t hostui_key(hostui_t *ui, int key)
{
    if (!ui) return HOSTUI_CMD_NONE;
    switch (key) {
    case HOSTUI_KEY_BACK:
        return back_action(ui);
    case HOSTUI_KEY_REFRESH:
        return HOSTUI_CMD_REFRESH;
    case HOSTUI_KEY_UP:
    case HOSTUI_KEY_DOWN: {
        int dir = (key == HOSTUI_KEY_UP) ? -1 : 1;
        if (ui->page == HOSTUI_PAGE_MENU) {
            ui->menu_sel += dir;
            if (ui->menu_sel < 0) ui->menu_sel = 0;
            if (ui->menu_sel >= MENU_ITEMS) ui->menu_sel = MENU_ITEMS - 1;
        } else if (ui->page == HOSTUI_PAGE_FILES && ui->entry_count > 0) {
            list_page(ui, dir);
        }
        return HOSTUI_CMD_NONE;
    }
    default:
        return HOSTUI_CMD_NONE;
    }
}

void hostui_render(const hostui_t *ui, uint8_t fb[HOSTUI_CANVAS_BYTES])
{
    if (!ui || !fb) return;
    hostui_cv_clear(fb, 0);
    switch (ui->page) {
    case HOSTUI_PAGE_MENU:    draw_menu(fb, ui); break;
    case HOSTUI_PAGE_FILES:   draw_files(fb, ui); break;
    case HOSTUI_PAGE_CONFIRM: draw_confirm(fb, ui); break;
    case HOSTUI_PAGE_BACKUP_CONFIRM:   draw_backup_confirm(fb); break;
    case HOSTUI_PAGE_RESTORE_CONFIRM1: draw_restore_confirm1(fb); break;
    case HOSTUI_PAGE_RESTORE_CONFIRM2: draw_restore_confirm2(fb); break;
    case HOSTUI_PAGE_BUSY:    draw_busy(fb, ui); break;
    case HOSTUI_PAGE_RESULT:  draw_result(fb, ui); break;
    case HOSTUI_PAGE_ABOUT:   draw_about(fb, ui); break;
    case HOSTUI_PAGE_POWER:   draw_power(fb); break;
    default: break;
    }
}

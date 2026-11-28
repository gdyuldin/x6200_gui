#include "settings_widgets.h"

#include <algorithm>
#include <string>
#include <vector>

#include <dirent.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

extern "C" {
#include "../main.h"
#include "../radio.h"
#include "../scheduler.h"
#include "../msg.h"
#include "../events.h"
#include "../buttons.h"
#include "../keyboard.h"
#include "../lock_manager.h"
}

#define FW_PATH "/usr/share/x6200/fw"
#define FW_REBOOT_DELAY_MS 1000

enum FwState {
    FW_LIST,
    FW_CONFIRM,
    FW_RUNNING,
    FW_ERROR,
};

static lv_obj_t    *fw_grid;
static lv_obj_t    *fw_version;
static lv_obj_t    *fw_status;
static lv_obj_t    *fw_bar;
static lv_obj_t    *fw_table;
static lv_timer_t  *fw_reboot_timer;

static FwState  fw_state = FW_LIST;
static int      fw_selected_file = -1;
static int      fw_restart_row = -1;
static bool     fw_finalized = false;
static bool     fw_ui_blocked = false;
static bool     fw_prev_freq_lock = false;

static std::vector<std::string> fw_files;

/* The upgrade notifier runs on the updater thread; the latest message is kept
 * here and a single refresh is queued, so a burst of progress updates cannot
 * flood the scheduler queue or touch LVGL off the main thread. */
static pthread_mutex_t      fw_mutex = PTHREAD_MUTEX_INITIALIZER;
static x6200_fw_upgrade_msg_t fw_latest;
static bool                 fw_refresh_queued = false;

static void fw_scan_files(void);
static void fw_show_list(void);
static void fw_show_confirm(int index);
static void fw_fill_list_table(bool with_restart);
static void fw_layout(void);
static void fw_status_set(const char *text);
static void fw_key_cb(lv_event_t *e);
static void fw_notify(x6200_fw_upgrade_msg_t msg);
static void fw_refresh_cb(void *arg);

/***** FILE LIST *****/

static bool fw_is_xgf(const char *name) {
    size_t len = strlen(name);

    return len > 4 && strcasecmp(name + len - 4, ".xgf") == 0;
}

static void fw_scan_files(void) {
    fw_files.clear();

    DIR *dp = opendir(FW_PATH);

    if (!dp) {
        return;
    }

    struct dirent *ep;

    while ((ep = readdir(dp)) != NULL) {
        if (!fw_is_xgf(ep->d_name)) {
            continue;
        }

        char path[512];
        int  written = snprintf(path, sizeof(path), "%s/%s", FW_PATH, ep->d_name);

        if (written < 0 || (size_t)written >= sizeof(path)) {
            continue;
        }

        struct stat st;

        if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
            continue;
        }

        fw_files.emplace_back(ep->d_name);
    }

    closedir(dp);

    std::sort(fw_files.begin(), fw_files.end());
}

/***** TABLE *****/

static void fw_table_remove(void) {
    if (!fw_table) {
        return;
    }

    lv_group_remove_obj(fw_table);
    lv_obj_del(fw_table);
    fw_table = NULL;
}

static void fw_table_new(void) {
    fw_table_remove();

    lv_obj_t *table = lv_table_create(fw_grid);

    fw_table = table;

    lv_obj_remove_style(table, NULL, LV_STATE_ANY | LV_PART_MAIN);

    lv_obj_set_style_bg_opa(table, LV_OPA_60, LV_PART_MAIN);
    lv_obj_set_style_bg_color(table, lv_color_black(), LV_PART_MAIN);
    lv_obj_set_style_border_width(table, 0, LV_PART_MAIN);
    lv_obj_set_style_radius(table, 4, LV_PART_MAIN);

    lv_table_set_col_cnt(table, 1);
    lv_table_set_col_width(table, 0, DIALOG_WIDTH - 66);

    lv_obj_set_style_border_width(table, 0, LV_PART_ITEMS);
    lv_obj_set_style_bg_opa(table, LV_OPA_TRANSP, LV_PART_ITEMS);
    lv_obj_add_style(table, &style.text_base_color, LV_PART_ITEMS);
    lv_obj_set_style_pad_top(table, 4, LV_PART_ITEMS);
    lv_obj_set_style_pad_bottom(table, 4, LV_PART_ITEMS);
    lv_obj_set_style_pad_left(table, 8, LV_PART_ITEMS);
    lv_obj_set_style_pad_right(table, 8, LV_PART_ITEMS);
    lv_obj_set_style_text_font(table, &sony_24, LV_PART_ITEMS);

    lv_obj_set_style_text_color(table, lv_color_black(), LV_PART_ITEMS | LV_STATE_EDITED);
    lv_obj_set_style_bg_color(table, lv_color_white(), LV_PART_ITEMS | LV_STATE_EDITED);
    lv_obj_set_style_bg_opa(table, 128, LV_PART_ITEMS | LV_STATE_EDITED);

    lv_obj_add_event_cb(table, fw_key_cb, LV_EVENT_KEY, NULL);
    lv_group_add_obj(keyboard_group, table);
    lv_group_set_editing(keyboard_group, true);
}

static void fw_fill_list_table(bool with_restart) {
    fw_table_new();

    int count = (int)fw_files.size();
    int rows = (count == 0 ? 1 : count) + (with_restart ? 1 : 0);

    lv_table_set_row_cnt(fw_table, (uint16_t)rows);

    int row = 0;

    if (count == 0) {
        lv_table_set_cell_value(fw_table, 0, 0, "No .xgf firmware files");
        row = 1;
    } else {
        for (int i = 0; i < count; i++) {
            lv_table_set_cell_value(fw_table, (uint16_t)i, 0, fw_files[i].c_str());
        }
        row = count;
    }

    fw_restart_row = -1;

    if (with_restart) {
        lv_table_set_cell_value(fw_table, (uint16_t)row, 0, "Restart");
        fw_restart_row = row;
    }
}

/***** LAYOUT / STATE *****/

static void fw_status_set(const char *text) {
    if (fw_status) {
        lv_label_set_text(fw_status, text);
    }
}

static void fw_layout(void) {
    if (!fw_version || !fw_status || !fw_bar) {
        return;
    }

    lv_obj_set_width(fw_status, lv_pct(100));
    lv_obj_update_layout(fw_grid);

    lv_obj_align(fw_status, LV_ALIGN_BOTTOM_LEFT, 0, 0);

    lv_obj_set_size(fw_bar, lv_pct(100), 24);
    lv_obj_align_to(fw_bar, fw_status, LV_ALIGN_OUT_TOP_LEFT, 0, -8);

    if (fw_state == FW_RUNNING) {
        lv_obj_clear_flag(fw_status, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(fw_bar, LV_OBJ_FLAG_HIDDEN);
        return;
    }

    lv_obj_add_flag(fw_bar, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(fw_status, LV_OBJ_FLAG_HIDDEN);

    if (fw_table) {
        lv_coord_t content_h = lv_obj_get_content_height(fw_grid);
        lv_coord_t table_h = content_h - lv_obj_get_height(fw_version) - lv_obj_get_height(fw_status) - 16;

        if (table_h < 60) {
            table_h = 60;
        }

        lv_obj_set_size(fw_table, lv_pct(100), table_h);
        lv_obj_align_to(fw_table, fw_version, LV_ALIGN_OUT_BOTTOM_LEFT, 0, 8);
    }
}

static void fw_show_list(void) {
    fw_scan_files();

    fw_state = FW_LIST;
    fw_selected_file = -1;
    fw_finalized = false;

    fw_fill_list_table(false);
    fw_status_set("Select a .xgf file and press MFK");
    fw_layout();
}

static void fw_show_confirm(int index) {
    fw_selected_file = index;
    fw_state = FW_CONFIRM;
    fw_finalized = false;

    fw_table_new();
    lv_table_set_row_cnt(fw_table, 2);
    lv_table_set_cell_value(fw_table, 0, 0, "Upgrade");
    lv_table_set_cell_value(fw_table, 1, 0, "Cancel");

    if (fw_status) {
        lv_label_set_text_fmt(fw_status, "Flash %s?  Upgrade / Cancel", fw_files[index].c_str());
    }

    fw_layout();
}

/***** PROGRESS UI *****/

static const char *fw_stage_text(x6200_fw_upgrade_code_t code) {
    switch (code) {
        case X6200_FW_UPGRADE_TRIGGER:
            return "Triggering bootloader...";
        case X6200_FW_UPGRADE_CONNECT:
            return "Connecting to bootloader...";
        case X6200_FW_UPGRADE_ERASE:
            return "Erasing flash...";
        case X6200_FW_UPGRADE_XMODEM_START:
            return "Starting transfer...";
        case X6200_FW_UPGRADE_SENDING:
            return "Sending firmware...";
        case X6200_FW_UPGRADE_REBOOT:
            return "Rebooting BASE...";
        case X6200_FW_UPGRADE_DONE:
            return "Firmware updated";
        default:
            return "Upgrading...";
    }
}

static const char *fw_error_text(x6200_fw_upgrade_code_t code) {
    switch (code) {
        case X6200_FW_UPGRADE_ERR_FILE:
            return "file error";
        case X6200_FW_UPGRADE_ERR_UART:
            return "UART error";
        case X6200_FW_UPGRADE_ERR_TRIGGER:
            return "bootloader trigger failed";
        case X6200_FW_UPGRADE_ERR_CONNECT:
            return "bootloader connect failed";
        case X6200_FW_UPGRADE_ERR_ERASE:
            return "flash erase failed";
        case X6200_FW_UPGRADE_ERR_XMODEM_START:
            return "transfer start failed";
        case X6200_FW_UPGRADE_ERR_SENDING:
            return "firmware send failed";
        case X6200_FW_UPGRADE_ERR_REBOOT:
            return "BASE reboot failed";
        default:
            return "unknown error";
    }
}

static void fw_reboot_cb(lv_timer_t *timer) {
    (void)timer;

    fw_reboot_timer = NULL;
    app_is_running = 0;
}

static void fw_ui_done(void) {
    if (fw_bar) {
        lv_bar_set_value(fw_bar, 100, LV_ANIM_OFF);
    }
    fw_status_set("Firmware updated. Restarting...");

    msg_update_text_fmt("Firmware updated - restarting app");

    if (fw_reboot_timer) {
        lv_timer_del(fw_reboot_timer);
        fw_reboot_timer = NULL;
    }

    fw_reboot_timer = lv_timer_create(fw_reboot_cb, FW_REBOOT_DELAY_MS, NULL);
    lv_timer_set_repeat_count(fw_reboot_timer, 1);
}

static void fw_ui_error(x6200_fw_upgrade_code_t code) {
    fw_state = FW_ERROR;

    if (!fw_grid) {
        return;
    }

    fw_scan_files();
    fw_fill_list_table(true);

    if (fw_status) {
        lv_label_set_text_fmt(fw_status, "Upgrade failed: %s. Pick a file or Restart.", fw_error_text(code));
    }

    fw_layout();
}

static void fw_refresh_cb(void *arg) {
    (void)arg;

    x6200_fw_upgrade_msg_t msg;

    pthread_mutex_lock(&fw_mutex);
    msg = fw_latest;
    fw_refresh_queued = false;
    pthread_mutex_unlock(&fw_mutex);

    if (msg.code >= X6200_FW_UPGRADE_ERR_FILE) {
        if (fw_finalized) {
            return;
        }
        fw_finalized = true;
        fw_ui_error(msg.code);
        return;
    }

    if (msg.code == X6200_FW_UPGRADE_DONE) {
        if (fw_finalized) {
            return;
        }
        fw_finalized = true;
        fw_ui_done();
        return;
    }

    if (!fw_status) {
        return;
    }

    if (msg.code == X6200_FW_UPGRADE_SENDING) {
        if (fw_bar) {
            lv_bar_set_value(fw_bar, msg.progress, LV_ANIM_OFF);
        }
        lv_label_set_text_fmt(fw_status, "Sending firmware... %d%%", msg.progress);
        fw_layout();
        return;
    }

    if (msg.code == X6200_FW_UPGRADE_REBOOT && fw_bar) {
        lv_bar_set_value(fw_bar, 100, LV_ANIM_OFF);
    }

    fw_status_set(fw_stage_text(msg.code));
    fw_layout();
}

/* Runs on the updater thread: never touch LVGL here. */
static void fw_notify(x6200_fw_upgrade_msg_t msg) {
    pthread_mutex_lock(&fw_mutex);
    fw_latest = msg;

    bool queue = !fw_refresh_queued;

    if (queue) {
        fw_refresh_queued = true;
    }
    pthread_mutex_unlock(&fw_mutex);

    if (queue) {
        scheduler_put_noargs(fw_refresh_cb);
    }
}

/***** ACTIONS *****/

static void fw_block_ui(bool block) {
    if (block) {
        if (!fw_ui_blocked) {
            fw_prev_freq_lock = lm_get_freq();
            fw_ui_blocked = true;
        }
        lm_set_freq(true);
    } else if (fw_ui_blocked) {
        lm_set_freq(fw_prev_freq_lock);
        fw_ui_blocked = false;
    }

    buttons_page_t *pg = buttons_get_cur_page();

    if (!pg) {
        return;
    }

    for (uint8_t i = 0; i < BUTTONS; i++) {
        if (pg->items[i]) {
            buttons_disabled(pg->items[i], block);
        }
    }
}

static void fw_start_upgrade(void) {
    if (fw_selected_file < 0 || fw_selected_file >= (int)fw_files.size()) {
        return;
    }

    char path[512];

    snprintf(path, sizeof(path), "%s/%s", FW_PATH, fw_files[fw_selected_file].c_str());

    fw_state = FW_RUNNING;
    fw_finalized = false;

    fw_table_remove();
    if (fw_bar) {
        lv_bar_set_value(fw_bar, 0, LV_ANIM_OFF);
    }
    fw_status_set("Starting firmware upgrade...");
    fw_layout();

    fw_block_ui(true);
    radio_set_suspended(true);

    if (!x6200_base_firmware_upgrade(path, fw_notify)) {
        radio_set_suspended(false);
        fw_block_ui(false);
        fw_show_list();
        fw_status_set("Cannot start firmware upgrade");
        fw_layout();
    }
}

static void fw_activate(void) {
    if (!fw_table) {
        return;
    }

    uint16_t row = 0;
    uint16_t col = 0;

    lv_table_get_selected_cell(fw_table, &row, &col);

    if (row == LV_TABLE_CELL_NONE) {
        row = 0;
    }

    int count = (int)fw_files.size();

    switch (fw_state) {
        case FW_LIST:
            if (count > 0 && row < count) {
                fw_show_confirm((int)row);
            }
            break;

        case FW_CONFIRM:
            if (row == 0) {
                fw_start_upgrade();
            } else {
                fw_show_list();
            }
            break;

        case FW_ERROR:
            if (fw_restart_row >= 0 && row == fw_restart_row) {
                app_is_running = 0;
            } else if (count > 0 && row < count) {
                fw_show_confirm((int)row);
            }
            break;

        case FW_RUNNING:
            break;
    }
}

static void fw_key_cb(lv_event_t *e) {
    uint32_t key = *((uint32_t *)lv_event_get_param(e));

    switch (key) {
        case LV_KEY_ENTER:
            fw_activate();
            break;

        case LV_KEY_ESC:
            if (fw_state == FW_LIST || fw_state == FW_CONFIRM) {
                dialog_destruct();
            }
            break;

        case KEY_VOL_LEFT_EDIT:
        case KEY_VOL_LEFT_SELECT:
            if (fw_state == FW_LIST || fw_state == FW_CONFIRM) {
                radio_change_vol(-1);
            }
            break;

        case KEY_VOL_RIGHT_EDIT:
        case KEY_VOL_RIGHT_SELECT:
            if (fw_state == FW_LIST || fw_state == FW_CONFIRM) {
                radio_change_vol(1);
            }
            break;
    }
}

/***** PAGE *****/

void make_info_page(SettingsPage &page) {
    page.destroy();

    /* The previous grid (and its widgets) is gone. */
    fw_grid = NULL;
    fw_version = NULL;
    fw_status = NULL;
    fw_bar = NULL;
    fw_table = NULL;
    fw_state = FW_LIST;
    fw_selected_file = -1;
    fw_restart_row = -1;
    fw_finalized = false;

    lv_obj_t *grid = lv_obj_create(page.dialog->obj);

    page.grid = grid;
    fw_grid = grid;

    lv_obj_set_size(grid, lv_pct(100), lv_pct(100));
    lv_obj_set_style_border_width(grid, 0, LV_PART_MAIN);
    lv_obj_add_style(grid, &style.text_base_color, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(grid, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_pad_hor(grid, 30, 0);
    lv_obj_set_style_pad_ver(grid, 40, 0);

    fw_version = lv_label_create(grid);
    lv_obj_set_style_text_line_space(fw_version, 0, LV_PART_MAIN);
    lv_obj_set_style_text_font(fw_version, &sony_32, LV_PART_MAIN);
    lv_obj_set_style_text_line_space(fw_version, 5, LV_PART_MAIN);
    lv_obj_set_width(fw_version, lv_pct(100));
    lv_label_set_long_mode(fw_version, LV_LABEL_LONG_WRAP);

    x6200_base_info_t info;

    if (x6200_control_get_base_info(&info)) {
        lv_label_set_text_fmt(fw_version,
                              "App %s\n"
                              "BASE %s (%s)\n"
                              "Hardware %s\n"
                              "FPGA %s",
                              VERSION, info.fw_ver, info.fw_date, info.hw_ver, info.fpga_ver);
    } else {
        lv_label_set_text_fmt(fw_version, "App %s\nBASE %s", VERSION, x6200_control_get_fw_version());
    }

    fw_status = lv_label_create(grid);
    lv_obj_set_style_text_font(fw_status, &sony_24, LV_PART_MAIN);
    lv_obj_set_width(fw_status, lv_pct(100));
    lv_label_set_long_mode(fw_status, LV_LABEL_LONG_WRAP);

    fw_bar = lv_bar_create(grid);
    lv_obj_remove_style_all(fw_bar);
    lv_obj_set_style_border_color(fw_bar, lv_palette_main(LV_PALETTE_BLUE), 0);
    lv_obj_set_style_border_width(fw_bar, 2, 0);
    lv_obj_set_style_pad_all(fw_bar, 4, 0);
    lv_obj_set_style_radius(fw_bar, 4, 0);
    lv_obj_set_style_bg_opa(fw_bar, LV_OPA_TRANSP, 0);
    lv_obj_set_style_bg_opa(fw_bar, LV_OPA_COVER, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(fw_bar, lv_palette_main(LV_PALETTE_BLUE), LV_PART_INDICATOR);
    lv_obj_set_style_radius(fw_bar, 3, LV_PART_INDICATOR);
    lv_bar_set_range(fw_bar, 0, 100);
    lv_bar_set_value(fw_bar, 0, LV_ANIM_OFF);

    fw_show_list();
}

#include "settings_widgets.h"

#include <stdio.h>

extern "C" {
#include "../buttons.h"
#include "../events.h"
#include "../keyboard.h"
#include "../radio.h"
}

/* Calibration tab: a one-column list of calibrations; opening one shows its
 * form. The form applies unsaved values to the radio at once and writes them to
 * cfg (and the DB) only on Save. */

namespace {

enum CalState {
    CAL_LIST,
    CAL_BIAS,
};

struct CalEntry {
    const char *name;
    void (*open)(void);
};

constexpr int32_t kBiasMin = 0;
constexpr int32_t kBiasMax = 4095;

lv_obj_t *cal_grid         = nullptr;
lv_obj_t *cal_table        = nullptr;
lv_obj_t *cal_values_label = nullptr;
lv_obj_t *cal_msg_label    = nullptr;
CalState  cal_state        = CAL_LIST;

buttons_page_t *cal_prev_buttons_page = nullptr;

int32_t cal_saved_drive = 0;
int32_t cal_saved_final = 0;
int32_t cal_work_drive  = 0;
int32_t cal_work_final  = 0;
bool    cal_active      = false;

void cal_show_list(void);
void cal_bias_open(void);
void cal_bias_exit(void);
void cal_bias_save(void);
void cal_bias_toggle(void);

const CalEntry cal_entries[] = {
    {"PA quiescent currents", cal_bias_open},
};

const size_t cal_entry_count = sizeof(cal_entries) / sizeof(cal_entries[0]);

/***** FORM BUTTONS *****/

button_data_t cal_btn_empty_1 = {.type = BTN_EMPTY};
button_data_t cal_btn_empty_2 = {.type = BTN_EMPTY};

void cal_start_stop_press_cb(button_data_t *data) {
    (void)data;
    cal_bias_toggle();
}

const char *cal_start_stop_label_getter(void) {
    return cal_active ? "Stop" : "Start";
}

void cal_save_press_cb(button_data_t *data) {
    (void)data;
    cal_bias_save();
}

void cal_exit_press_cb(button_data_t *data) {
    (void)data;
    cal_bias_exit();
}
button_data_t cal_btn_start_stop = {
    .type = BTN_TEXT_FN, .label_fn = cal_start_stop_label_getter, .press = cal_start_stop_press_cb};
button_data_t cal_btn_save = {.type = BTN_TEXT, .label = "Save", .press = cal_save_press_cb};
button_data_t cal_btn_exit = {.type = BTN_TEXT, .label = "Exit", .press = cal_exit_press_cb};

buttons_page_t cal_bias_page = {
    {&cal_btn_empty_1, &cal_btn_empty_2, &cal_btn_start_stop, &cal_btn_save, &cal_btn_exit}
};

void cal_buttons_save_context(void) {
    if (!cal_prev_buttons_page) {
        cal_prev_buttons_page = buttons_get_cur_page();
    }
    buttons_load_page(&cal_bias_page);
}

void cal_buttons_restore(void) {
    if (cal_prev_buttons_page) {
        buttons_load_page(cal_prev_buttons_page);
        cal_prev_buttons_page = nullptr;
    }
}

/***** VALUE HELPERS *****/

int32_t cal_clamp(int32_t v) {
    if (v < kBiasMin) {
        return kBiasMin;
    }
    if (v > kBiasMax) {
        return kBiasMax;
    }
    return v;
}

void cal_bias_values_refresh(void) {
    if (cal_values_label) {
        lv_label_set_text_fmt(cal_values_label, "Drive %d     Final %d", (int)cal_work_drive, (int)cal_work_final);
    }
}

void cal_adjust(int32_t *value, int32_t delta) {
    int32_t next = cal_clamp(*value + delta);

    if (next == *value) {
        return;
    }
    *value = next;

    radio_bias_apply((uint16_t)cal_work_drive, (uint16_t)cal_work_final);
    cal_bias_values_refresh();
}

/***** TABLE *****/

lv_obj_t *cal_table_create(lv_obj_t *parent) {
    lv_obj_t *table = lv_table_create(parent);

    lv_obj_remove_style(table, nullptr, LV_STATE_ANY | LV_PART_MAIN);

    lv_obj_set_style_bg_opa(table, LV_OPA_60, LV_PART_MAIN);
    lv_obj_set_style_bg_color(table, lv_color_black(), LV_PART_MAIN);
    lv_obj_set_style_border_width(table, 0, LV_PART_MAIN);
    lv_obj_set_style_radius(table, 4, LV_PART_MAIN);

    lv_table_set_col_cnt(table, 1);
    lv_table_set_col_width(table, 0, SCREEN_WIDTH - 60);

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

    lv_obj_add_event_cb(
        table,
        [](lv_event_t *e) {
            uint32_t key = *((uint32_t *)lv_event_get_param(e));

            switch (key) {
                case LV_KEY_ENTER:
                    {
                        uint16_t row = 0;
                        uint16_t col = 0;

                        if (!cal_table) {
                            break;
                        }
                        lv_table_get_selected_cell(cal_table, &row, &col);
                        if (row == LV_TABLE_CELL_NONE) {
                            row = 0;
                        }
                        if (row < cal_entry_count) {
                            cal_entries[row].open();
                        }
                        break;
                    }

                case LV_KEY_ESC:
                    dialog_destruct();
                    break;

                case KEY_VOL_LEFT_EDIT:
                case KEY_VOL_LEFT_SELECT:
                    radio_change_vol(-1);
                    break;

                case KEY_VOL_RIGHT_EDIT:
                case KEY_VOL_RIGHT_SELECT:
                    radio_change_vol(1);
                    break;
            }
        },
        LV_EVENT_KEY, nullptr);

    return table;
}

void cal_show_list(void) {
    cal_state        = CAL_LIST;
    cal_table        = nullptr;
    cal_values_label = nullptr;
    cal_msg_label    = nullptr;

    lv_obj_clean(cal_grid);
    lv_group_remove_obj(cal_grid);

    lv_obj_t *title = lv_label_create(cal_grid);

    lv_obj_set_style_text_font(title, &sony_32, LV_PART_MAIN);
    lv_label_set_text(title, "Calibrations");
    lv_obj_align(title, LV_ALIGN_TOP_LEFT, 0, 0);

    cal_table = cal_table_create(cal_grid);

    lv_obj_set_size(cal_table, lv_pct(100), (lv_coord_t)(cal_entry_count * 56 + 8));
    lv_obj_align_to(cal_table, title, LV_ALIGN_OUT_BOTTOM_LEFT, 0, 8);

    lv_table_set_row_cnt(cal_table, (uint16_t)cal_entry_count);

    for (size_t i = 0; i < cal_entry_count; i++) {
        lv_table_set_cell_value(cal_table, (uint16_t)i, 0, cal_entries[i].name);
    }

    lv_group_add_obj(keyboard_group, cal_table);
    lv_group_focus_obj(cal_table);
    lv_group_set_editing(keyboard_group, true);
}

/***** FORM *****/

void cal_bias_exit(void) {
    if (cal_state != CAL_BIAS) {
        return;
    }

    if (cal_active) {
        radio_set_calibration(false);
        cal_active = false;
    }
    radio_bias_apply((uint16_t)cal_saved_drive, (uint16_t)cal_saved_final);
    cal_work_drive = cal_saved_drive;
    cal_work_final = cal_saved_final;

    cal_show_list();
    cal_buttons_restore();
}

void cal_bias_save(void) {
    if (cal_state != CAL_BIAS) {
        return;
    }

    cfg.calibration.bias_drive()->set(cal_work_drive);
    cfg.calibration.bias_final()->set(cal_work_final);

    cal_saved_drive = cal_work_drive;
    cal_saved_final = cal_work_final;

    if (cal_msg_label) {
        lv_label_set_text(cal_msg_label, "Bias saved");
    }
}

void cal_bias_key_cb(lv_event_t *e) {
    uint32_t key = *((uint32_t *)lv_event_get_param(e));

    if (cal_state != CAL_BIAS) {
        return;
    }

    switch (key) {
        case LV_KEY_LEFT:
            cal_adjust(&cal_work_drive, -1);
            break;

        case LV_KEY_RIGHT:
            cal_adjust(&cal_work_drive, 1);
            break;

        case LV_KEY_UP:
            cal_adjust(&cal_work_final, 1);
            break;

        case LV_KEY_DOWN:
            cal_adjust(&cal_work_final, -1);
            break;

        case LV_KEY_ESC:
            cal_bias_exit();
            break;

        case KEY_VOL_LEFT_EDIT:
        case KEY_VOL_LEFT_SELECT:
            radio_change_vol(-1);
            break;

        case KEY_VOL_RIGHT_EDIT:
        case KEY_VOL_RIGHT_SELECT:
            radio_change_vol(1);
            break;
    }
}

void cal_bias_toggle(void) {
    if (cal_state != CAL_BIAS) {
        return;
    }
    cal_active = !cal_active;
    radio_set_calibration(cal_active);
    buttons_refresh(&cal_btn_start_stop);
}

void cal_bias_open(void) {
    cal_state       = CAL_BIAS;
    cal_saved_drive = cfg.calibration.bias_drive()->get();
    cal_saved_final = cfg.calibration.bias_final()->get();
    cal_work_drive  = cal_saved_drive;
    cal_work_final  = cal_saved_final;
    cal_active      = false;
    cal_table       = nullptr;

    lv_obj_clean(cal_grid);
    radio_bias_apply((uint16_t)cal_work_drive, (uint16_t)cal_work_final);

    lv_obj_t *title = lv_label_create(cal_grid);

    lv_obj_set_style_text_font(title, &sony_32, LV_PART_MAIN);
    lv_label_set_text(title, "PA quiescent currents");
    lv_obj_align(title, LV_ALIGN_TOP_LEFT, 0, 0);

    cal_values_label = lv_label_create(cal_grid);
    lv_obj_set_style_text_font(cal_values_label, &sony_32, LV_PART_MAIN);
    lv_obj_align_to(cal_values_label, title, LV_ALIGN_OUT_BOTTOM_LEFT, 0, 16);

    cal_msg_label = lv_label_create(cal_grid);
    lv_obj_set_style_text_font(cal_msg_label, &sony_24, LV_PART_MAIN);
    lv_obj_align_to(cal_msg_label, cal_values_label, LV_ALIGN_OUT_BOTTOM_LEFT, 0, 16);
    lv_label_set_text(cal_msg_label, "Target for currents: drive - 100 - 120 mA, final: 400-600 mA");

    lv_obj_t *help = lv_label_create(cal_grid);

    lv_obj_set_style_text_font(help, &sony_24, LV_PART_MAIN);
    lv_obj_set_width(help, lv_pct(100));
    lv_label_set_long_mode(help, LV_LABEL_LONG_WRAP);
    lv_label_set_text(help, "MFK outer: Drive\nMFK inner: Final");
    lv_obj_align(help, LV_ALIGN_BOTTOM_LEFT, 0, 0);

    cal_bias_values_refresh();

    lv_group_add_obj(keyboard_group, cal_grid);
    lv_group_focus_obj(cal_grid);
    lv_group_set_editing(keyboard_group, true);

    cal_buttons_save_context();
}

/***** PAGE TEARDOWN *****/

void cal_cleanup(void) {
    if (cal_state != CAL_BIAS) {
        return;
    }

    if (cal_active) {
        radio_set_calibration(false);
        cal_active = false;
    }
    radio_bias_apply((uint16_t)cal_saved_drive, (uint16_t)cal_saved_final);

    cal_state        = CAL_LIST;
    cal_table        = nullptr;
    cal_values_label = nullptr;
    cal_msg_label    = nullptr;

    cal_buttons_restore();
}

} // namespace

void make_calibrations_page(SettingsPage &page) {
    page.destroy();

    cal_grid         = nullptr;
    cal_table        = nullptr;
    cal_values_label = nullptr;
    cal_msg_label    = nullptr;
    cal_state        = CAL_LIST;
    cal_active       = false;

    lv_obj_t *grid = lv_obj_create(page.dialog->obj);

    page.grid = grid;
    cal_grid  = grid;

    lv_obj_set_size(grid, lv_pct(100), lv_pct(100));
    lv_obj_set_style_border_width(grid, 0, LV_PART_MAIN);
    lv_obj_add_style(grid, &style.text_base_color, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(grid, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_pad_hor(grid, 30, 0);
    lv_obj_set_style_pad_ver(grid, 40, 0);
    lv_obj_clear_flag(grid, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_add_event_cb(grid, cal_bias_key_cb, LV_EVENT_KEY, nullptr);

    page.cleanup = cal_cleanup;

    cal_show_list();
}

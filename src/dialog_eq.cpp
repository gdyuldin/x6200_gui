/*
 *  SPDX-License-Identifier: LGPL-2.1-or-later
 *
 *  Xiegu X6200 LVGL GUI
 *
 *  Copyright (c) 2025 Georgy Dyuldin aka R2RFE
 */

#include "dialog_eq.h"

#include <array>
#include <cstdint>
#include <cstdio>

#include "cfg/cfg_api.h"

extern "C" {
    #include "radio.h"
    #include "events.h"
    #include "keyboard.h"
    #include "styles.h"
    #include "voice.h"
}

typedef enum {
    EQ_TYPE_RX,
    EQ_TYPE_RX_WFM,
    EQ_TYPE_MIC,
} eq_type_t;

static void construct_cb(lv_obj_t *parent);
static void destruct_cb();
static void key_cb(lv_event_t * e);

static const char *rx_eq_en_label_getter();
static const char *mic_eq_en_label_getter();

static void update_freq_labels(eq_type_t eq_type);

static void rx_eq_press_cb(button_data_t *item);
static void rx_eq_en_press_cb(button_data_t *item);
static void mic_eq_press_cb(button_data_t *item);
static void mic_eq_en_press_cb(button_data_t *item);
static void reset_press_cb(button_data_t *item);

static void slider_update_cb(lv_event_t * e);

static void on_mode_change(Subject * subj, void *user_data);
static void on_rx_en_change(Subject * subj, void *user_data);

static eq_type_t get_rx_eq_type();

/* Owns the five bands of the active set. The dialog keeps the MFK keys on a
 * single focusable object (below), so the sliders are visual indicators only
 * and are deliberately kept out of keyboard_group. */
class EQControl {
    eq_type_t                     eq_type = EQ_TYPE_RX;
    std::array<ParamInt *, 5>     values{};
    std::array<Subscription, 5>   value_subs;
    ParamInt                     *eq_en = nullptr;

    static std::array<lv_obj_t *, 5> sliders;
    static std::array<lv_obj_t *, 5> labels;
    static int                       selected;

  public:
    void set_type(eq_type_t t) {
        if ((t != eq_type) || !values[0]) {
            const cfg_eq_band_refs_t *eq_cfg;

            eq_type = t;
            switch (eq_type) {
                case EQ_TYPE_MIC:
                    eq_cfg = &cfg.eq.mic;
                    break;
                case EQ_TYPE_RX_WFM:
                    eq_cfg = &cfg.eq.rx_wfm;
                    break;
                default:
                    eq_cfg = &cfg.eq.rx;
                    break;
            }

            eq_en     = eq_cfg->en();
            values[0] = eq_cfg->p1();
            values[1] = eq_cfg->p2();
            values[2] = eq_cfg->p3();
            values[3] = eq_cfg->p4();
            values[4] = eq_cfg->p5();
            for (size_t i = 0; i < values.size(); i++) {
                value_subs[i] = Subscription(values[i]->subscribe(on_control_change, (void *)i));
            }
            refresh();
        }
    }

    void clear() {
        for (auto &s : value_subs) {
            s.reset();
        }
        values.fill(nullptr);
        eq_en = nullptr;
        sliders.fill(nullptr);
        labels.fill(nullptr);
    }

    void set_slider_label(lv_obj_t *slider, lv_obj_t *value_label, uint8_t p) {
        sliders[p] = slider;
        labels[p]  = value_label;
    }

    int32_t get(uint8_t p) {
        return values[p]->get();
    }

    void set(uint8_t p, int32_t val) {
        if (val != 0 && eq_en) {
            eq_en->set(true);
        }
        values[p]->set(val);
    }

    void reset() {
        for (auto val : values) {
            val->set(0);
        }
    }

    void step(int dir) {
        if (values[selected]) {
            set(selected, get(selected) + dir);
        }
    }

    void select(int dir) {
        selected = (selected + dir + (int)sliders.size()) % (int)sliders.size();
        update_selection();
    }

    void refresh() {
        for (size_t i = 0; i < values.size(); i++) {
            update_one(i);
        }
        update_selection();
    }

    eq_type_t get_eq_type() {
        return eq_type;
    }

    static void on_control_change(Subject *s, void *user_data) {
        uint8_t   i      = (uint32_t)(uintptr_t)user_data;
        lv_obj_t *slider = sliders[i];
        if (!slider) {
            return;
        }
        int32_t new_val = ((SubjectInt *)s)->get();
        if (lv_slider_get_value(slider) != new_val) {
            lv_slider_set_value(slider, new_val, LV_ANIM_OFF);
        }
        if (labels[i]) {
            lv_label_set_text_fmt(labels[i], "%d", new_val);
        }
    }

  private:
    void update_one(size_t i) {
        if (!sliders[i]) {
            return;
        }
        lv_obj_t *slider = sliders[i];
        int32_t   val    = values[i]->get();
        lv_slider_set_value(slider, val, LV_ANIM_OFF);
        if (labels[i]) {
            lv_label_set_text_fmt(labels[i], "%d", val);
        }
    }

    static void update_selection() {
        for (size_t i = 0; i < sliders.size(); i++) {
            if (!sliders[i]) {
                continue;
            }
            bool sel = ((int)i == selected);
            lv_obj_set_style_outline_width(sliders[i], sel ? 2 : 0, 0);
            lv_obj_set_style_outline_color(sliders[i], lv_color_make(0xFF, 0xFF, 0x30), 0);
        }
    }
};

static EQControl controls;
std::array<lv_obj_t *, 5> EQControl::sliders;
std::array<lv_obj_t *, 5> EQControl::labels;
int EQControl::selected = 0;

static const char * freqs[] = {"300", "700", "1200", "1800", "2300"};
static const char * freqs_wfm[] = {"50", "300", "1500", "5000", "12000"};
static lv_obj_t* freq_labels[5];

static Subscription mode_obs;
static Subscription rx_en_obs;
static Subscription rx_wfm_en_obs;

static button_data_t btn_rx_eq = {
    .type  = BTN_TEXT,
    .label = "RX EQ",
    .press = rx_eq_press_cb,
};
static button_data_t btn_rx_eq_en = {
    .type  = BTN_TEXT_FN,
    .label_fn = rx_eq_en_label_getter,
    .press = rx_eq_en_press_cb,
    .subj = (Subject*)cfg.cur.mode()
};
static button_data_t btn_mic_eq = {
    .type  = BTN_TEXT,
    .label = "MIC EQ",
    .press = mic_eq_press_cb,
};
static button_data_t btn_mic_eq_en = {
    .type  = BTN_TEXT_FN,
    .label_fn = mic_eq_en_label_getter,
    .press = mic_eq_en_press_cb,
    .subj = (Subject*)cfg.eq.mic.en(),
};
static button_data_t btn_reset = {
    .type  = BTN_TEXT,
    .label = "Reset",
    .press = reset_press_cb,
};

static buttons_page_t btn_page = {
    {
     &btn_rx_eq,
     &btn_rx_eq_en,
     &btn_mic_eq,
     &btn_mic_eq_en,
     &btn_reset,
     }
};

static dialog_t dialog = {
    .obj          = NULL,
    .construct_cb = construct_cb,
    .destruct_cb  = destruct_cb,
    .rotary_cb    = NULL,
    .btn_page     = &btn_page,
    .prev_page    = NULL,
    .key_cb       = key_cb,
    .mic_step_cb  = NULL,
    .vm_toggle_cb = NULL,
    .run          = false,
};


dialog_t *dialog_eq = &dialog;

static void construct_cb(lv_obj_t *parent) {
    eq_type_t rx_eq_type = get_rx_eq_type();
    controls.set_type(rx_eq_type);
    buttons_mark(&btn_rx_eq, true);
    buttons_mark(&btn_mic_eq, false);

    lv_obj_t *obj = lv_obj_create(parent);
    dialog.obj = obj;

    static lv_coord_t col_dsc[] = {LV_GRID_FR(1), LV_GRID_FR(1), LV_GRID_FR(1), LV_GRID_FR(1), LV_GRID_FR(1), LV_GRID_TEMPLATE_LAST};
    static lv_coord_t row_dsc[] = {LV_GRID_FR(1), 200, LV_GRID_FR(1), LV_GRID_TEMPLATE_LAST};

    lv_obj_add_style(obj, &style.eq, 0);

    lv_obj_set_style_grid_column_dsc_array(obj, col_dsc, 0);
    lv_obj_set_style_grid_row_dsc_array(obj, row_dsc, 0);
    lv_obj_set_style_pad_row(obj, 0, 0);
    lv_obj_set_style_pad_column(obj, 0, 0);
    lv_obj_set_size(obj, 600, 300);
    lv_obj_set_scrollbar_mode(obj, LV_SCROLLBAR_MODE_OFF);
    lv_obj_clear_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_center(obj);

    lv_obj_set_layout(obj, LV_LAYOUT_GRID);

    /* Both MFK rings arrive on this single focusable object: outer as
     * LV_KEY_LEFT/RIGHT (band value), inner as LV_KEY_UP/DOWN (band
     * selection). The encoder only emits LEFT/RIGHT in edit mode, so the
     * group must be editing while the dialog is open. Sliders stay out of
     * keyboard_group. */
    lv_group_add_obj(keyboard_group, obj);
    lv_group_set_editing(keyboard_group, true);
    lv_obj_add_event_cb(obj, key_cb, LV_EVENT_KEY, NULL);

    lv_obj_t *slider;
    lv_obj_t *value_label;
    lv_obj_t *label;

    for (size_t i = 0; i < 5; i++)
    {
        value_label = lv_label_create(obj);
        lv_label_set_text_fmt(value_label, "%d", controls.get(i));
        lv_obj_set_grid_cell(value_label, LV_GRID_ALIGN_CENTER, i, 1, LV_GRID_ALIGN_CENTER, 0, 1);

        slider = lv_slider_create(obj);
        lv_slider_set_range(slider, -10, 10);
        lv_slider_set_value(slider, controls.get(i), LV_ANIM_OFF);
        lv_obj_set_size(slider, 10, 150);
        lv_obj_set_style_pad_all(slider, 0, 0);
        lv_obj_set_grid_cell(slider, LV_GRID_ALIGN_CENTER, i, 1, LV_GRID_ALIGN_CENTER, 1, 1);
        lv_obj_set_user_data(slider, (void*)i);
        lv_obj_add_event_cb(slider, slider_update_cb, LV_EVENT_VALUE_CHANGED, (void*)value_label);

        label = lv_label_create(obj);
        lv_obj_set_style_pad_all(label, 0, 0);
        lv_obj_set_grid_cell(label, LV_GRID_ALIGN_CENTER, i, 1, LV_GRID_ALIGN_CENTER, 2, 1);
        freq_labels[i] = label;

        controls.set_slider_label(slider, value_label, i);
    }

    update_freq_labels(rx_eq_type);
    controls.refresh();

    mode_obs        = Subscription(cfg.cur.mode()->subscribe_delayed(on_mode_change, nullptr));
    rx_en_obs       = Subscription(cfg.eq.rx.en()->subscribe_delayed(on_rx_en_change, nullptr));
    rx_wfm_en_obs   = Subscription(cfg.eq.rx_wfm.en()->subscribe_delayed(on_rx_en_change, nullptr));
}

static void destruct_cb() {
    controls.clear();
    mode_obs.reset();
    rx_en_obs.reset();
    rx_wfm_en_obs.reset();
}


static void key_cb(lv_event_t * e) {
    uint32_t key = *((uint32_t *)lv_event_get_param(e));

    switch (key) {
        case LV_KEY_LEFT:
            controls.step(-1);
            break;

        case LV_KEY_RIGHT:
            controls.step(+1);
            break;

        case LV_KEY_UP:
            controls.select(+1);
            break;

        case LV_KEY_DOWN:
            controls.select(-1);
            break;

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
}

static const char* rx_eq_en_label_getter() {
    static char buf[22];
    if (cfg.cur.mode()->get() == x6100_mode_wfm) {
        sprintf(buf, "RX EQ:\n%s", cfg.eq.rx_wfm.en()->get() ? "On": "Off");

    } else {
        sprintf(buf, "RX EQ:\n%s", cfg.eq.rx.en()->get() ? "On": "Off");
    }
    return buf;
}

static const char* mic_eq_en_label_getter() {
    static char buf[22];
    sprintf(buf, "MIC EQ:\n%s", cfg.eq.mic.en()->get() ? "On": "Off");
    return buf;
}

static void update_freq_labels(eq_type_t eq_type) {
    decltype(freqs)* freq_arr;
    if (eq_type == EQ_TYPE_RX_WFM) {
        freq_arr = &freqs_wfm;
    } else {
        freq_arr = &freqs;
    }
    for (size_t i = 0; i < 5; i++) {
        lv_label_set_text(freq_labels[i], (*freq_arr)[i]);
    }
}

static void rx_eq_press_cb(button_data_t *item) {
    eq_type_t eq_type = get_rx_eq_type();
    controls.set_type(eq_type);
    update_freq_labels(eq_type);
    buttons_mark(&btn_mic_eq, false);
    buttons_mark(item, true);
}

static void rx_eq_en_press_cb(button_data_t *item) {
    ParamInt *subj;
    if (cfg.cur.mode()->get() == x6100_mode_wfm) {
        subj = cfg.eq.rx_wfm.en();
    } else {
        subj = cfg.eq.rx.en();
    }
    subj->set(!subj->get());
    buttons_refresh(item);
}

static void mic_eq_press_cb(button_data_t *item) {
    controls.set_type(EQ_TYPE_MIC);
    update_freq_labels(EQ_TYPE_MIC);
    buttons_mark(&btn_rx_eq, false);
    buttons_mark(item, true);
}

static void mic_eq_en_press_cb(button_data_t *item) {
    cfg.eq.mic.en()->set(!cfg.eq.mic.en()->get());
    buttons_refresh(item);
}

static void reset_press_cb(button_data_t *item) {
    (void)item;
    controls.reset();
}

static void slider_update_cb(lv_event_t * e) {
    lv_obj_t *obj = lv_event_get_target(e);
    size_t p = (size_t)lv_obj_get_user_data(obj);
    int32_t val = lv_slider_get_value(obj);
    controls.set(p, val);
}

static void on_mode_change(Subject * subj, void *user_data) {
    (void)subj;
    (void)user_data;
    if (controls.get_eq_type() != EQ_TYPE_MIC) {
        eq_type_t eq_type = get_rx_eq_type();
        controls.set_type(eq_type);
        update_freq_labels(eq_type);
    }
}

static void on_rx_en_change(Subject *subj, void *user_data) {
    (void)subj;
    (void)user_data;
    buttons_refresh(&btn_rx_eq_en);
}

static eq_type_t get_rx_eq_type() {
    if (cfg.cur.mode()->get() == x6100_mode_wfm) {
        return EQ_TYPE_RX_WFM;
    } else {
        return EQ_TYPE_RX;
    }
}

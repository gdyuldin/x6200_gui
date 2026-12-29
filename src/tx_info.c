/*
 *  SPDX-License-Identifier: LGPL-2.1-or-later
 *
 *  Xiegu X6200 LVGL GUI
 *
 *  Copyright (c) 2022-2023 Belousov Oleg aka R1CBU
 */

#include "tx_info.h"

#include <stdio.h>
#include <string.h>
#include <math.h>

#include "events.h"
#include "msg_tiny.h"
#include "cfg/cfg_api.h"
#include "scheduler.h"
#include "styles.h"
#include "util.h"

#define UPDATE_UI_MS 40

static const float min_pwr = 0.0f;
static const float max_pwr = 8.0f;

static const float min_lvl = 0.0f;
static const float max_lvl = 18.0f;
static const float lvl_digital_offset = -6.0f;

static const float min_swr = 1.0f;
static const float max_swr = 5.0f;

static float pwr  = 0.0f;
static float lvl_target;
static float lvl;
static float lvl_peak;
static float vswr = 0.0f;
static float alc;

static uint8_t msg_id;

static uint64_t prev_ui_update = 0;

static x6200_mode_t cur_mode;

static bool dialog_run = false;

static lv_obj_t     *obj;

/* One thick PWR bar with its 0-8 W scale and a peak tick, LVL, SWR and ALC as
 * thin bars below, in the stock meter's colours (seg_color). The box takes the
 * meter and frequency boxes' width (the dial hides during TX), in the small top
 * bar's height, so it never hangs over the spectrum or an app's waterfall. Bar
 * positions are in the box's content area (620 x 58). */
enum { ROW_PWR, ROW_LVL, ROW_SWR, ROW_ALC, ROWS };
#define PEAK_HOLD_MS 1000
#define PEAK_FALL    20      /* segments a second the peak falls after the hold */
#define LVL_FALL_STEP      1.0f   /* dB per update at the ~20 Hz telemetry rate */
#define LVL_PEAK_HOLD      20     /* updates (~1 s) */
#define LVL_PEAK_FALL_STEP 1.5f   /* dB per update at the ~20 Hz telemetry rate */
#define CW_HOLD_MS   1000    /* CW: TX and RX at every pause in the keying, so the
                              * meter stays up this long after the last element */

static const struct {
    lv_coord_t x, y, w, h;  /* the bar */
    lv_coord_t seg, gap;    /* one LED segment, the gap after it */
} bar_geo[ROWS] = {
    { 50, 14, 552, 22, 6, 2 },
    { 50, 43, 144, 12, 4, 2 },
    {254, 43, 144, 12, 4, 2 },
    {458, 43, 144, 12, 4, 2 },
};

static const float max_alc = 10.0f;

static lv_obj_t *bars[ROWS];
static int16_t   lit[ROWS];     /* segments lit in each bar, as last drawn */
static int16_t   peak;          /* PWR's peak segment, held PEAK_HOLD_MS */
static int16_t   peak_held;     /* where it was when the hold started */
static uint32_t  peak_time;
static int16_t   lvl_peak_seg;
static uint8_t   lvl_peak_hold;
static bool      swr_gray;      /* the SWR colour setting, read once a redraw */
static lv_timer_t *cw_hold;

static int16_t segments(int row) {
    return bar_geo[row].w / (bar_geo[row].seg + bar_geo[row].gap);
}

static bool lvl_is_digital(void) {
    return cur_mode == x6200_mode_lsb_dig || cur_mode == x6200_mode_usb_dig;
}

static float lvl_scale_min(void) {
    return min_lvl + (lvl_is_digital() ? lvl_digital_offset : 0.0f);
}

static void on_cur_mode_change(Subject *subj, void *user_data);

/* The S-meter and the dial follow these (meter.c, freq_info.cpp) */
static void hide(void) {
    lv_timer_pause(cw_hold);
    if (!lv_obj_has_flag(obj, LV_OBJ_FLAG_HIDDEN)) {
        lv_obj_add_flag(obj, LV_OBJ_FLAG_HIDDEN);
        lv_msg_send(MSG_TX_INFO_HIDE, NULL);
    }
}

static void cw_hold_cb(lv_timer_t *t) {
    hide();
}

static void tx_cb(void * s, lv_msg_t * msg) {
    lv_timer_pause(cw_hold);
    if (!lv_obj_has_flag(obj, LV_OBJ_FLAG_HIDDEN)) {
        return;                 /* CW: the next element within the hold */
    }
    pwr  = 0.0f;
    vswr = 0.0f;
    alc  = 0.0f;
    peak = 0;
    lvl_target    = NAN;
    lvl           = lvl_scale_min();
    lvl_peak      = lvl;
    lvl_peak_seg  = 0;
    lvl_peak_hold = 0;
    memset(lit, 0, sizeof(lit));  /* not the last transmission's bars */

    lv_obj_clear_flag(obj, LV_OBJ_FLAG_HIDDEN);
    lv_msg_send(MSG_TX_INFO_SHOW, NULL);
}

static void rx_cb(void * s, lv_msg_t * msg) {
    x6100_mode_t mode = cparam_i_get(cfg.cur.mode());   /* cur_mode is set only on a change */

    if (mode == x6100_mode_cw || mode == x6100_mode_cwr) {
        lv_timer_reset(cw_hold);
        lv_timer_resume(cw_hold);
    } else {
        hide();
    }
}

static void update_tx_info(void *arg) {
    if (lv_obj_has_flag(obj, LV_OBJ_FLAG_HIDDEN)) {
        return;
    }

    if (isnan(lvl_target)) {
        lvl           = lvl_scale_min();
        lvl_peak      = lvl;
        lvl_peak_hold = 0;
    } else {
        if (lvl_target > lvl) {
            lvl = lvl_target;
        } else {
            lvl = LV_MAX(lvl_target, lvl - LVL_FALL_STEP);
        }

        if (lvl >= lvl_peak) {
            lvl_peak      = lvl;
            lvl_peak_hold = LVL_PEAK_HOLD;
        } else if (lvl_peak_hold > 0) {
            lvl_peak_hold--;
        } else {
            lvl_peak = LV_MAX(lvl, lvl_peak - LVL_PEAK_FALL_STEP);
        }
    }

    float lvl_min  = lvl_scale_min();
    float lvl_span = max_lvl - min_lvl;
    float frac[ROWS] = {
        (pwr - min_pwr) / (max_pwr - min_pwr),
        (lvl - lvl_min) / lvl_span,
        (vswr - min_swr) / (max_swr - min_swr),
        alc / max_alc,
    };
    for (int row = 0; row < ROWS; row++) {
        int16_t now = (int16_t)(segments(row) * LV_CLAMP(0.0f, frac[row], 1.0f) + 0.5f);

        if (now != lit[row]) {
            lit[row] = now;
            lv_obj_invalidate(bars[row]);
        }
    }

    int16_t lvl_peak_now = (int16_t)(segments(ROW_LVL) * LV_CLAMP(0.0f, (lvl_peak - lvl_min) / lvl_span, 1.0f) + 0.5f);
    if (lvl_peak_now != lvl_peak_seg) {
        lvl_peak_seg = lvl_peak_now;
        lv_obj_invalidate(bars[ROW_LVL]);
    }

    /* The peak holds, then falls by time (not by packet, whose rate varies) */
    int16_t new_peak = peak;
    if (lit[ROW_PWR] >= peak) {
        new_peak  = lit[ROW_PWR];
        peak_held = lit[ROW_PWR];
        peak_time = lv_tick_get();
    } else {
        uint32_t t = lv_tick_elaps(peak_time);
        if (t > PEAK_HOLD_MS) {
            new_peak = LV_MAX(lit[ROW_PWR], peak_held - (int16_t)((t - PEAK_HOLD_MS) * PEAK_FALL / 1000));
        }
    }
    if (new_peak != peak) {
        peak = new_peak;
        lv_obj_invalidate(bars[ROW_PWR]);
    }

    if (param_i_get(cfg.ui.mag_alc()) && !dialog_run) {
        msg_tiny_set_text_fmt("ALC: %.1f", alc);
    }
}

static void on_dialog_start(void *s, lv_msg_t *msg) {
    dialog_run = true;
}

static void on_dialog_stop(void *s, lv_msg_t *msg) {
    dialog_run = false;
}

/* The stock meter's colours: PWR (and ALC, which had no bar) grey; LVL green,
 * yellow and red in thirds; SWR green up to 2, yellow up to 3, red above. */
static lv_color_t seg_color(int row, float f) {
    switch (row) {
        case ROW_LVL:
            if (f >= 2.0f / 3.0f) return lv_color_hex(0xAA0000);
            if (f >= 1.0f / 3.0f) return lv_color_hex(0xAAAA00);
            return lv_color_hex(0x00CC00);
        case ROW_SWR:
            if (f > 0.5f) return lv_color_hex(0xAA0000);
            if (f > 0.25f) return lv_color_hex(0xAAAA00);
            return swr_gray ? lv_color_hex(0xAAAAAA) : lv_color_hex(0x00CC00);
        default:
            return lv_color_hex(0xAAAAAA);
    }
}

static void bar_draw_cb(lv_event_t *e) {
    int                row      = (int)(intptr_t)lv_event_get_user_data(e);
    lv_draw_ctx_t     *draw_ctx = lv_event_get_draw_ctx(e);
    lv_area_t          coords;
    lv_draw_rect_dsc_t dsc;
    lv_coord_t         step = bar_geo[row].seg + bar_geo[row].gap;

    int16_t            n    = segments(row);

    lv_obj_get_coords(bars[row], &coords);
    swr_gray = param_i_get(cfg.ui.swr_color()) == SWR_GRAY;

    int16_t peak_mark = row == ROW_PWR ? peak : (row == ROW_LVL ? lvl_peak_seg : 0);

    lv_draw_rect_dsc_init(&dsc);
    for (int16_t i = 0; i < n; i++) {
        lv_color_t c = seg_color(row, (float)i / n);
        lv_area_t  a;

        a.x1 = coords.x1 + i * step;
        a.x2 = a.x1 + bar_geo[row].seg - 1;
        a.y1 = coords.y1;
        a.y2 = coords.y2;
        dsc.bg_opa = LV_OPA_80;         /* lit, as the stock bars */
        if (peak_mark > 0 && i == peak_mark - 1 && peak_mark > lit[row]) {
            if (row == ROW_PWR) {
                c = lv_color_white();
            }
        } else if (i >= lit[row]) {
            c = lv_color_darken(c, 212);
            dsc.bg_opa = LV_OPA_COVER;
        }
        dsc.bg_color = c;
        lv_draw_rect(draw_ctx, &dsc, &a);
    }
}

static lv_obj_t *add_label(lv_coord_t x, lv_coord_t y, lv_coord_t w, const lv_font_t *font,
                           lv_text_align_t align, const char *text) {
    lv_obj_t *l = lv_label_create(obj);

    lv_obj_add_style(l, &style.text_base_color, LV_PART_MAIN);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_align(l, align, 0);
    lv_obj_set_width(l, w);
    lv_obj_set_pos(l, x, y);
    lv_label_set_text(l, text);
    return l;
}

lv_obj_t *tx_info_init(lv_obj_t *parent) {
    obj = lv_obj_create(parent);
    lv_obj_remove_style_all(obj);
    lv_obj_add_style(obj, &style.tx_info, 0);
    lv_obj_set_scrollbar_mode(obj, LV_SCROLLBAR_MODE_OFF);
    lv_obj_clear_flag(obj, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_add_flag(obj, LV_OBJ_FLAG_HIDDEN);

    cur_mode      = cparam_i_get(cfg.cur.mode());
    lvl_target    = NAN;
    lvl           = lvl_scale_min();
    lvl_peak      = lvl;
    lvl_peak_seg  = 0;
    lvl_peak_hold = 0;

    cw_hold = lv_timer_create(cw_hold_cb, CW_HOLD_MS, NULL);
    lv_timer_pause(cw_hold);

    for (int row = 0; row < ROWS; row++) {
        bars[row] = lv_obj_create(obj);
        lv_obj_remove_style_all(bars[row]);
        lv_obj_set_pos(bars[row], bar_geo[row].x, bar_geo[row].y);
        lv_obj_set_size(bars[row], bar_geo[row].w, bar_geo[row].h);
        lv_obj_clear_flag(bars[row], LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_event_cb(bars[row], bar_draw_cb, LV_EVENT_DRAW_MAIN, (void *)(intptr_t)row);
    }

    /* PWR's scale, 0-8 W over the thick bar */
    for (int w = 0; w <= max_pwr; w += 2) {
        lv_coord_t x = bar_geo[ROW_PWR].x + bar_geo[ROW_PWR].w * w / max_pwr;
        lv_obj_t  *l = add_label(x - 15, -4, 30, &sony_14, LV_TEXT_ALIGN_CENTER, "");

        lv_label_set_text_fmt(l, "%d", w);
        lv_obj_add_style(l, &style.text_muted_color, LV_PART_MAIN);
    }

    add_label(0, 10, 48, &sony_22, LV_TEXT_ALIGN_LEFT, "PWR");
    add_label(0, 40, 48, &sony_22, LV_TEXT_ALIGN_LEFT, "LVL");
    add_label(204, 40, 48, &sony_22, LV_TEXT_ALIGN_LEFT, "SWR");
    add_label(408, 40, 48, &sony_22, LV_TEXT_ALIGN_LEFT, "ALC");

    lv_msg_subscribe(MSG_RADIO_TX, tx_cb, NULL);
    lv_msg_subscribe(MSG_RADIO_RX, rx_cb, NULL);
    lv_msg_subscribe(MSG_DIALOG_START, on_dialog_start, NULL);
    lv_msg_subscribe(MSG_DIALOG_STOP, on_dialog_stop, NULL);

    subject_subscribe((Subject*)cfg.cur.mode(), on_cur_mode_change, NULL);

    return obj;
}

void tx_info_update(float p, float s, float a, float l) {
    const float beta = 0.9f;

    s = LV_MIN(max_swr, s);

    lvl_target = l;

    switch (cur_mode) {
        case x6200_mode_lsb_dig:
        case x6200_mode_usb_dig:
        case x6200_mode_cw:
        case x6200_mode_cwr:
        case x6200_mode_nfm:
            pwr  = p;
            alc  = a;
            vswr = s;
            break;
        default:
            if (pwr < p) {
                pwr = p;
            } else {
                pwr += (p - pwr) * (1 - beta);
            }
            lpf(&alc, a, beta, 0.0f);
            lpf(&vswr, s, beta, 0.0f);
    }
    msg_id++;
    scheduler_put_noargs(update_tx_info);
}

bool tx_info_refresh(uint8_t *prev_msg_id, float *alc_p, float *pwr_p, float *vswr_p) {
    if (*prev_msg_id == msg_id) {
        return false;
    }
    if (alc_p)
        *alc_p = alc;
    if (pwr_p)
        *pwr_p = pwr;
    if (vswr_p)
        *vswr_p = vswr;
    *prev_msg_id = msg_id;
    return true;
}


static void on_cur_mode_change(Subject *subj, void *user_data) {
    cur_mode = cparam_i_get(cfg.cur.mode());
}

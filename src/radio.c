/*
 *  SPDX-License-Identifier: LGPL-2.1-or-later
 *
 *  Xiegu X6100 LVGL GUI
 *
 *  Copyright (c) 2022-2023 Belousov Oleg aka R1CBU
 */

/*********************
 *      INCLUDES
 *********************/
#include "radio.h"

#include <unistd.h>
#include <stdio.h>
#include <stdint.h>
#include <pthread.h>
#include <string.h>
#include <time.h>
#include <math.h>

#include <aether_radio/x6200_control/control.h>
#include <aether_radio/x6200_control/low/flow.h>
#include <aether_radio/x6100_control/low/gpio.h>

#include "audio.h"
#include "cfg/cfg_api.h"
#include "cfg/db.h"
#include "globals.h"
#include "util.h"
#include "voice.h"
#include "dsp.h"
#include "hkey.h"
#include "tx_info.h"
#include "cw.h"
#include "pubsub_ids.h"
#include "scheduler.h"
#include "diag_log.h"
#include "port/radio_caps.h"
#include "meter.h"
#include "clock.h"
#include "msg.h"

/*********************
 *      DEFINES
 *********************/

#define FLOW_RESTART_TIMEOUT 300
#define IDLE_TIMEOUT        (1000)

/* Battery voltage in 0.1 V units; LOW + HYSTERESIS = HIGH. */
#define LOW_BATTERY_VBAT_LOW     60
#define LOW_BATTERY_HYSTERESIS   2
#define LOW_BATTERY_VBAT_HIGH    (LOW_BATTERY_VBAT_LOW + LOW_BATTERY_HYSTERESIS)

/**********************
 *      MACROS
 **********************/

#define WITH_RADIO_LOCK(fn) radio_lock(); fn; radio_unlock();

/**********************
 *      TYPEDEFS
 **********************/

/**********************
 *  STATIC PROTOTYPES
 **********************/

static void on_change_bool(Subject *subj, void *user_data);
static void radio_lock();
static void radio_unlock();

static void on_vfo_freq_change(Subject *subj, void *user_data);
static void on_vfo_mode_change(Subject *subj, void *user_data);
static void on_vfo_agc_change(Subject *subj, void *user_data);
static void on_vfo_att_change(Subject *subj, void *user_data);
static void on_vfo_pre_change(Subject *subj, void *user_data);
static void on_low_filter_change(Subject *subj, void *user_data);
static void on_high_filter_change(Subject *subj, void *user_data);
static void on_mode_demod_tap(Subject *subj, void *user_data);

static void on_if_shift_change(Subject *subj, void *user_data);
static void on_band_change(Subject *subj, void *user_data);
static void update_agc_time(Subject *subj, void *user_data);
static void on_atu_network_change(Subject *subj, void *user_data);
static void on_change_comp_ratio(Subject *subj, void *user_data);
static void base_control_command(Subject *subj, void *user_data);
static void on_fw_zoom_change(Subject *subj, void *user_data);

static void on_change_float(Subject *subj, void *user_data);
static void on_change_uint32(Subject *subj, void *user_data);
static void on_change_int32(Subject *subj, void *user_data);
static void on_change_uint16(Subject *subj, void *user_data);
static void on_change_uint8(Subject *subj, void *user_data);
static void on_change_int8(Subject *subj, void *user_data);
static void on_volume_change(Subject *subj, void *user_data);
static void on_change_squelch(Subject *subj, void *user_data);
static void radio_apply_dnf(Subject *subj, void *user_data);

static void recover_processing_audio_inputs();
static bool radio_tick();
static void * radio_thread(void *arg);

static void recompute_display_freqs(void);
static void recompute_subj_cb(Subject *subj, void *user_data);

static bool radio_enable_ext(void);
static void radio_store_flow_common(const x6200_telemetry_t *t);

static void on_ext_telemetry(const x6200_telemetry_t *pack, void *user);
static bool radio_read_telemetry(x6200_telemetry_t *out);
static void radio_thread_wait(void);

/**********************
 *  STATIC VARIABLES
 **********************/

static pthread_mutex_t  control_mux;
static pthread_t        radio_pthread;
static bool             radio_pthread_started = false;

static x6200_flow_t    *pack;
static x6200_telemetry_t telemetry;
static int8_t           audio_in_lvl;
static int              sql_mute_state = -1;    /* effective mode squelch-closed flag, -1 before the first report */

/* Ext firmware: the flow library owns the UART threads and publishes
 * telemetry from its own dispatcher; the radio thread consumes the latest
 * packet it left here. */
static bool             ext_flow = false;
static pthread_mutex_t  telem_mux = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t   telem_cond = PTHREAD_COND_INITIALIZER;
static x6200_telemetry_t telem_latest;
static bool             telem_pending = false;

/* Set while a firmware upgrade owns the UART/I2C: the whole radio tick (flow
 * reads, link restart, idle commands) is skipped. */
static volatile bool    radio_suspended = false;

/* Set while the PA bias calibration mode is active: application TX commands are
 * refused (the firmware still protects hardware PTT). */
static volatile bool    radio_calibration_active = false;

static radio_state_t    state = RADIO_RX;
static uint64_t         now_time;
static uint64_t         prev_time;
static uint64_t         idle_time;

/* 1KO125 diagnostics (diag_log.h): what the APP asked the BASE for */
static volatile bool    diag_cmd_ptt, diag_cmd_modem, diag_cmd_key, diag_cmd_other;
static char             diag_cmd_src[32] = "none";  /* a copy: the thread may be gone when it is read */
static pthread_mutex_t  diag_src_mutex = PTHREAD_MUTEX_INITIALIZER;
static volatile uint64_t diag_cmd_time;
static uint64_t         diag_tx_start;
static float            diag_tx_max_pwr;
static bool             diag_noresp_logged;
static volatile bool    diag_tx_seen;       /* the BASE went TX since the last ON command */
static bool             diag_tx_logged;     /* this TX is in ptt.log (not CW) */

/* Before the command: what the APP asked for, so the BASE's answer is matched to it */
static void diag_tx_note(bool on, volatile bool *flag) {
    pthread_mutex_lock(&diag_src_mutex);
    diag_source_copy(diag_cmd_src, sizeof(diag_cmd_src));
    pthread_mutex_unlock(&diag_src_mutex);
    *flag = on;
    if (on) diag_tx_seen = false;
    diag_cmd_time = get_time();
    diag_noresp_logged = false;
}

static void diag_cmd_src_get(char *dst, size_t size) {
    pthread_mutex_lock(&diag_src_mutex);
    snprintf(dst, size, "%s", diag_cmd_src);
    pthread_mutex_unlock(&diag_src_mutex);
}

/* After the command: its line in ptt.log (queued, never waits for the SD card) */
static void diag_tx_log(const char *what, bool on) {
    char src[32];
    diag_source_copy(src, sizeof(src));
    diag_ptt_log("CMD  %-10s %-3s  src=%-14s  freq=%d mode=%d pwr=%.1f", what, on ? "ON" : "OFF", src,
                 (int)cparam_i_get(cfg.cur.fg_freq()), (int)cparam_i_get(cfg.cur.mode()), param_f_get(cfg.pwr()));
}
static bool             mute = false;
static bool             low_power = false;

static pthread_mutex_t  swrscan_cb_mux = PTHREAD_MUTEX_INITIALIZER;
static radio_swrscan_cb_t swrscan_cb = NULL;

static pthread_mutex_t  power_cb_mux = PTHREAD_MUTEX_INITIALIZER;
static radio_power_cb_t power_cb = NULL;

static cfloat           samples_buf[RADIO_SAMPLES*2];

static uint32_t min_tx;
static uint32_t max_tx;

SubjectInt *radio_fg_freq_subj = NULL;
SubjectInt *radio_bg_freq_subj = NULL;

/**********************
 *   GLOBAL FUNCTIONS
 **********************/

void radio_bb_reset() {
    x6100_gpio_set(x6100_pin_bb_reset, 1);
    usleep(100000);
    x6100_gpio_set(x6100_pin_bb_reset, 0);
}

static void recompute_display_freqs(void) {
    bool split   = param_i_get(cfg.band.split());
    int32_t fg   = cparam_i_get(cfg.cur.fg_freq());
    int32_t bg   = cparam_i_get(cfg.cur.bg_freq());
    bool is_tx   = state == RADIO_TX;

    if (split && is_tx) {
        subject_i_set(radio_fg_freq_subj, bg);
        subject_i_set(radio_bg_freq_subj, fg);
    } else {
        subject_i_set(radio_fg_freq_subj, fg);
        subject_i_set(radio_bg_freq_subj, bg);
    }
}

static void recompute_subj_cb(Subject *subj, void *user_data) {
    (void)subj; (void)user_data;
    recompute_display_freqs();
}

static void init_display_freqs(void) {
    radio_fg_freq_subj = subject_i_create(14100000);
    radio_bg_freq_subj = subject_i_create(14150000);

    subject_subscribe((Subject*)cfg.cur.fg_freq(), recompute_subj_cb, NULL);
    subject_subscribe((Subject*)cfg.cur.bg_freq(), recompute_subj_cb, NULL);
    subject_subscribe((Subject*)cfg.band.split(), recompute_subj_cb, NULL);

    recompute_display_freqs();
}

/* Switch to the ext COBS stream when the base firmware supports it.
 * Probing only reads the layout word and leaves the firmware untouched; if it
 * fails (no extended page, or a layout the host does not know) the radio stays
 * on the default SLIP/OEM flow and no ext call is made.
 *
 * The ext stream carries telemetry, RX audio (DEMOD/MIC) and TX audio
 * (PLAY/TXIN) over the flow link. RX/TX audio only exists while the library's
 * reader/writer threads run, and the blocking flow_read*() calls stop working
 * then, so telemetry is delivered through the callback instead.
 *
 * All of it is one-way until the base is reflashed, so this runs once at
 * startup. Probing only reads the layout word; when it fails the radio stays
 * on the default SLIP/OEM flow and PulseAudio. */
static bool radio_enable_ext(void) {
    x6200_ext_caps_t caps;

    if (!x6200_control_ext_probe(&caps)) {
        return false;
    }
    if (!x6200_control_ext_enter(&caps)) {
        LV_LOG_WARN("Ext stream: enter failed; staying on the default flow");
        return false;
    }
    radio_caps_set_ext(true);
    if (!x6200_control_ext_set_routes(X6200_ROUTE_DEMOD)) {
        LV_LOG_WARN("Ext stream: set routes failed; staying on the default flow");
        return false;
    }
    if (!x6200_control_ext_set_telemetry_profile(1)) {
        return false;
    }

    /* Processed audio keeps the existing DSP contract (filters, volume); raw
     * demodulator output is for the digital modes' own detection. */
    x6200_control_ext_set_demod_tap(X6200_DEMOD_TAP_AUDIO);

    x6200_flow_set_telemetry_callback(on_ext_telemetry, NULL);

    /* The audio handle opens before the flow starts; a failure there leaves
     * telemetry working but no UART audio. */
    audio_ext_start();

    if (!x6200_flow_start()) {
        LV_LOG_ERROR("Failed to start the ext flow threads");
        return true; /* stream is one-way; keep the telemetry callback */
    }

    ext_flow = true;
    LV_LOG_INFO("Ext stream enabled: %u Hz, %u samples/frame",
                caps.audio_sample_rate, caps.audio_frame_samples);
    return true;
}

/* Telemetry dispatcher thread: keep only the newest packet and wake the radio
 * thread, which owns the DSP and UI-facing work. */
static void on_ext_telemetry(const x6200_telemetry_t *pack, void *user) {
    (void)user;

    pthread_mutex_lock(&telem_mux);
    telem_latest  = *pack;
    telem_pending = true;
    pthread_cond_signal(&telem_cond);
    pthread_mutex_unlock(&telem_mux);
}

static bool radio_read_telemetry(x6200_telemetry_t *out) {
    if (!ext_flow) {
        return x6200_flow_read_telemetry(out);
    }

    bool have;

    pthread_mutex_lock(&telem_mux);
    have = telem_pending;
    if (have) {
        *out           = telem_latest;
        telem_pending  = false;
    }
    pthread_mutex_unlock(&telem_mux);

    return have;
}

/* Ext mode: wake for a packet, or after a short timeout so the radio thread
 * still runs the idle and flow-restart checks when telemetry stops. */
static void radio_thread_wait(void) {
    if (!ext_flow) {
        return;
    }

    struct timespec ts;

    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_nsec += 50 * 1000 * 1000;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000L;
    }

    pthread_mutex_lock(&telem_mux);
    if (!telem_pending) {
        pthread_cond_timedwait(&telem_cond, &telem_mux, &ts);
    }
    pthread_mutex_unlock(&telem_mux);
}

void radio_init() {
    init_display_freqs();

    if (!x6100_gpio_init())
        return;

    x6100_gpio_set(x6100_pin_morse_key, 1);     /* Morse key off */

    if (!x6200_flow_init())
        return;
    uint8_t cnt = 0;
    while (!x6100_control_init()) {
        usleep(100000 << cnt);
        if (cnt < 8) cnt++;
        if (cnt == 6) {
            LV_LOG_ERROR("Reset BB");
            radio_bb_reset();
            usleep(1000000);
        }
    }

    radio_enable_ext();
}

void radio_start() {
    const radio_caps_t *caps = radio_caps();

    pack = malloc(sizeof(x6200_flow_t));

    subject_subscribe_and_notify((Subject*)cfg.band.vfoa_freq(), on_vfo_freq_change, (void*)X6100_VFO_A);
    subject_subscribe_and_notify((Subject*)cfg.band.vfob_freq(), on_vfo_freq_change, (void*)X6100_VFO_B);

    subject_subscribe_and_notify((Subject*)cfg.band.vfoa_mode(), on_vfo_mode_change, (void*)X6100_VFO_A);
    subject_subscribe_and_notify((Subject*)cfg.band.vfob_mode(), on_vfo_mode_change, (void*)X6100_VFO_B);

    subject_subscribe_and_notify((Subject*)cfg.band.vfoa_agc(), on_vfo_agc_change, (void*)X6100_VFO_A);
    subject_subscribe_and_notify((Subject*)cfg.band.vfob_agc(), on_vfo_agc_change, (void*)X6100_VFO_B);

    subject_subscribe_and_notify((Subject*)cfg.band.vfoa_att(), on_vfo_att_change, (void*)X6100_VFO_A);
    subject_subscribe_and_notify((Subject*)cfg.band.vfob_att(), on_vfo_att_change, (void*)X6100_VFO_B);

    subject_subscribe_and_notify((Subject*)cfg.band.vfoa_pre(), on_vfo_pre_change, (void*)X6100_VFO_A);
    subject_subscribe_and_notify((Subject*)cfg.band.vfob_pre(), on_vfo_pre_change, (void*)X6100_VFO_B);

    subject_subscribe_and_notify((Subject*)cfg.band.current_vfo(), on_change_uint32, x6100_control_vfo_set);
    subject_subscribe_and_notify((Subject*)cfg.band.split(), on_change_uint8, x6100_control_split_set);
    subject_subscribe_and_notify((Subject*)cfg.rfgain(), on_change_uint8, x6100_control_rfg_set);

    if (caps->if_shift) {
        subject_subscribe_and_notify((Subject*)cfg.band.if_shift(), on_if_shift_change, NULL);
    }

    subject_subscribe((Subject*)cfg.cur.agc(), update_agc_time, NULL);
    subject_subscribe_and_notify((Subject*)cfg.cur.mode(), update_agc_time, NULL);

    subject_subscribe((Subject*)cfg.filter.low(), on_low_filter_change, NULL);
    subject_subscribe_and_notify((Subject*)cfg.cur.mode(), on_low_filter_change, NULL);
    subject_subscribe((Subject*)cfg.filter.high(), on_high_filter_change, NULL);
    subject_subscribe_and_notify((Subject*)cfg.cur.mode(), on_high_filter_change, NULL);
    subject_subscribe_and_notify((Subject*)cfg.cur.mode(), on_mode_demod_tap, NULL);

    subject_subscribe_and_notify((Subject*)cfg.volume(), on_volume_change, NULL);
    subject_subscribe_and_notify((Subject*)cfg.cur.sql(), on_change_squelch, NULL);
    subject_subscribe_and_notify((Subject*)cfg.pwr(), on_change_float, x6100_control_txpwr_set);
    subject_subscribe_and_notify((Subject*)cfg.atu_enabled(), on_change_uint8, x6100_control_atu_set);
    cfg_atu_network_subscribe(on_atu_network_change, NULL);
    on_atu_network_change(NULL, NULL);

    /* Compressor */
    subject_subscribe_and_notify((Subject*)cfg.dsp.comp(), on_change_comp_ratio, NULL);
    if (caps->comp_threshold) {
        subject_subscribe_and_notify((Subject*)cfg.dsp.comp_threshold_offset(), on_change_float, x6100_control_comp_threshold_set);
    }

    /* VOX */
    subject_subscribe_and_notify((Subject*)cfg.vox.on(), on_change_uint8, x6100_control_vox_set);
    subject_subscribe_and_notify((Subject*)cfg.vox.gain(), on_change_uint8, x6100_control_vox_gain_set);
    subject_subscribe_and_notify((Subject*)cfg.vox.ag(), on_change_uint8, x6100_control_vox_ag_set);
    subject_subscribe_and_notify((Subject*)cfg.vox.delay(), on_change_uint16, x6100_control_vox_delay_set);

    subject_subscribe_and_notify((Subject*)cfg.mic(), on_change_uint8, x6100_control_mic_set);
    subject_subscribe_and_notify((Subject*)cfg.hmic(), on_change_uint8, x6100_control_hmic_set);
    subject_subscribe_and_notify((Subject*)cfg.imic(), on_change_uint8, x6100_control_imic_set);
    subject_subscribe_and_notify((Subject*)cfg.moni(), on_change_uint8, x6100_control_moni_set);

    subject_subscribe_and_notify((Subject*)cfg.rit(), base_control_command, (void*)x6100_rit);
    subject_subscribe_and_notify((Subject*)cfg.xit(), base_control_command, (void*)x6100_xit);

    if (caps->tx_filter) {
        subject_subscribe_and_notify((Subject*)cfg.dsp.tx_filter_low(), on_change_uint16, x6100_control_tx_filter_low_set);
        subject_subscribe_and_notify((Subject*)cfg.dsp.tx_filter_high(), on_change_uint16, x6100_control_tx_filter_high_set);
    }

    if (caps->cessb) {
        subject_subscribe_and_notify((Subject*)cfg.dsp.cessb_on(), on_change_bool, x6100_control_cessb_set);
        subject_subscribe_and_notify((Subject*)cfg.dsp.cessb_power_up(), on_change_float, x6100_control_cessb_power_up_set);
    }

    /* Equalizer: RX general, RX WFM and MIC are independent five-band sets. */
    subject_subscribe_and_notify((Subject*)cfg.eq.rx.en(), on_change_bool, x6100_control_rx_eq_set);
    subject_subscribe_and_notify((Subject*)cfg.eq.rx.p1(), on_change_int8, x6100_control_rx_eq_p1_set);
    subject_subscribe_and_notify((Subject*)cfg.eq.rx.p2(), on_change_int8, x6100_control_rx_eq_p2_set);
    subject_subscribe_and_notify((Subject*)cfg.eq.rx.p3(), on_change_int8, x6100_control_rx_eq_p3_set);
    subject_subscribe_and_notify((Subject*)cfg.eq.rx.p4(), on_change_int8, x6100_control_rx_eq_p4_set);
    subject_subscribe_and_notify((Subject*)cfg.eq.rx.p5(), on_change_int8, x6100_control_rx_eq_p5_set);
    subject_subscribe_and_notify((Subject*)cfg.eq.rx_wfm.en(), on_change_bool, x6100_control_rx_eq_wfm_set);
    subject_subscribe_and_notify((Subject*)cfg.eq.rx_wfm.p1(), on_change_int8, x6100_control_rx_eq_wfm_p1_set);
    subject_subscribe_and_notify((Subject*)cfg.eq.rx_wfm.p2(), on_change_int8, x6100_control_rx_eq_wfm_p2_set);
    subject_subscribe_and_notify((Subject*)cfg.eq.rx_wfm.p3(), on_change_int8, x6100_control_rx_eq_wfm_p3_set);
    subject_subscribe_and_notify((Subject*)cfg.eq.rx_wfm.p4(), on_change_int8, x6100_control_rx_eq_wfm_p4_set);
    subject_subscribe_and_notify((Subject*)cfg.eq.rx_wfm.p5(), on_change_int8, x6100_control_rx_eq_wfm_p5_set);
    subject_subscribe_and_notify((Subject*)cfg.eq.mic.en(), on_change_bool, x6100_control_mic_eq_set);
    subject_subscribe_and_notify((Subject*)cfg.eq.mic.p1(), on_change_int8, x6100_control_mic_eq_p1_set);
    subject_subscribe_and_notify((Subject*)cfg.eq.mic.p2(), on_change_int8, x6100_control_mic_eq_p2_set);
    subject_subscribe_and_notify((Subject*)cfg.eq.mic.p3(), on_change_int8, x6100_control_mic_eq_p3_set);
    subject_subscribe_and_notify((Subject*)cfg.eq.mic.p4(), on_change_int8, x6100_control_mic_eq_p4_set);
    subject_subscribe_and_notify((Subject*)cfg.eq.mic.p5(), on_change_int8, x6100_control_mic_eq_p5_set);

    subject_subscribe_and_notify((Subject*)cfg.cw.key_tone(), on_change_uint16, x6100_control_key_tone_set);
    subject_subscribe_and_notify((Subject*)cfg.cw.key_speed(), on_change_uint8, x6100_control_key_speed_set);
    subject_subscribe_and_notify((Subject*)cfg.cw.key_mode(), on_change_uint8, x6100_control_key_mode_set);
    subject_subscribe_and_notify((Subject*)cfg.cw.iambic_mode(), on_change_uint8, x6100_control_iambic_mode_set);
    subject_subscribe_and_notify((Subject*)cfg.cw.key_vol(), on_change_uint16, x6100_control_key_vol_set);
    subject_subscribe_and_notify((Subject*)cfg.cw.key_train(), on_change_uint8, x6100_control_key_train_set);
    subject_subscribe_and_notify((Subject*)cfg.cw.qsk_time(), on_change_uint16, x6100_control_qsk_time_set);
    subject_subscribe_and_notify((Subject*)cfg.cw.key_ratio(), on_change_float, x6100_control_key_ratio_set);
    subject_subscribe_and_notify((Subject*)cfg.cw.peak_on(), on_change_bool, x6100_control_cw_peak_set);
    subject_subscribe_and_notify((Subject*)cfg.cw.peak_q(), on_change_uint8, x6100_control_cw_peak_q_set);

    subject_subscribe_and_notify((Subject*)cfg.agc.hang(), on_change_uint8, x6100_control_agc_hang_set);
    subject_subscribe_and_notify((Subject*)cfg.agc.threshold(), on_change_uint8, x6100_control_agc_threshold_set);
    subject_subscribe_and_notify((Subject*)cfg.agc.slope(), on_change_uint8, x6100_control_agc_slope_set);

    subject_subscribe_and_notify((Subject*)cfg.dsp.dnf(), radio_apply_dnf, NULL);
    subject_subscribe_and_notify((Subject*)cfg.dsp.dnf_auto(), radio_apply_dnf, NULL);
    subject_subscribe_and_notify((Subject*)cfg.dsp.dnf_center(), on_change_uint16, x6100_control_dnf_center_set);
    subject_subscribe_and_notify((Subject*)cfg.dsp.dnf_width(), on_change_uint16, x6100_control_dnf_width_set);
    subject_subscribe_and_notify((Subject*)cfg.dsp.nb(), on_change_uint8, x6100_control_nb_set);
    subject_subscribe_and_notify((Subject*)cfg.dsp.nb_level(), on_change_uint8, x6100_control_nb_level_set);
    subject_subscribe_and_notify((Subject*)cfg.dsp.nb_width(), on_change_uint8, x6100_control_nb_width_set);
    subject_subscribe_and_notify((Subject*)cfg.dsp.nr(), on_change_uint8, x6100_control_nr_set);
    subject_subscribe_and_notify((Subject*)cfg.dsp.nr_level(), on_change_uint8, x6100_control_nr_level_set);

    // X6200: the span is driven directly through x6200_control_fft_dec_set
    // (see radio_apply_bandwidth).  No X6100 BASE-version gate.
    subject_subscribe_and_notify((Subject*)cfg.mode.zoom(), on_fw_zoom_change, NULL);

    x6100_control_charger_set(param_i_get(cfg.radio.charger()) == RADIO_CHARGER_ON);
    subject_subscribe_and_notify((Subject*)cfg.calibration.bias_drive(), on_change_uint16, x6100_control_bias_drive_set);
    subject_subscribe_and_notify((Subject*)cfg.calibration.bias_final(), on_change_uint16, x6100_control_bias_final_set);

    subject_subscribe_and_notify((Subject*)cfg.radio.spmode(), on_change_bool, x6100_control_spmode_set);
    subject_subscribe_and_notify((Subject*)cfg.radio.line_in(), on_change_uint8, x6100_control_linein_set);
    subject_subscribe_and_notify((Subject*)cfg.radio.line_out(), on_change_uint8, x6100_control_lineout_set);

    prev_time = get_time();
    idle_time = prev_time;

    pthread_mutex_init(&control_mux, NULL);

    int rc = pthread_create(&radio_pthread, NULL, radio_thread, NULL);

    if (rc != 0) {
        LV_LOG_ERROR("Can't start radio thread: %d", rc);
    } else {
        radio_pthread_started = true;
    }
}

void radio_shutdown() {
    if (!radio_pthread_started) {
        return;
    }

    pthread_join(radio_pthread, NULL);
    radio_pthread_started = false;

    if (ext_flow) {
        audio_ext_shutdown(); /* drains the audio queue while the flow runs */
        x6200_flow_stop();
        ext_flow = false;
    }
}

radio_state_t radio_get_state() {
    return state;
}

void radio_set_suspended(bool on) {
    radio_suspended = on;
}

void radio_set_calibration(bool on) {
    if (on) {
        radio_calibration_active = true;
        WITH_RADIO_LOCK(x6100_control_calibration_set(true));
    } else {
        WITH_RADIO_LOCK(x6100_control_calibration_set(false));
        radio_calibration_active = false;
    }
}

void radio_bias_apply(uint16_t drive, uint16_t final) {
    radio_lock();
    x6100_control_bias_drive_set(drive);
    x6100_control_bias_final_set(final);
    radio_unlock();
}

void radio_set_freq(int32_t freq) {
    if (!radio_check_freq(freq)) {
        LV_LOG_ERROR("Freq %i incorrect", freq);
        return;
    }
    x6100_vfo_t vfo = param_i_get(cfg.band.current_vfo());
    int32_t shift = cfg_transverter_shift_for(freq);
    WITH_RADIO_LOCK(x6100_control_vfo_freq_set(vfo, freq - shift));
}

bool radio_check_freq(int32_t freq) {
    return cfg_is_valid_hw_freq(freq);
}

/* Bluetooth listening: see radio_set_volume_sink() in radio.h. The
 * mutex keeps a volume change and the hand-over from crossing, so the
 * speaker can never be left at a volume while the headphones play. */
static pthread_mutex_t   vol_sink_mux = PTHREAD_MUTEX_INITIALIZER;
static radio_vol_sink_t  vol_sink = NULL;

static void on_volume_change(Subject *subj, void *user_data) {
    int32_t new_val = subject_i_get((SubjectInt*)subj);

    (void)user_data;
    pthread_mutex_lock(&vol_sink_mux);
    if (vol_sink) {
        vol_sink(new_val);
        new_val = 0;
    }
    WITH_RADIO_LOCK(x6100_control_rxvol_set(new_val));
    pthread_mutex_unlock(&vol_sink_mux);
}

void radio_set_volume_sink(radio_vol_sink_t fn) {
    int32_t vol;

    pthread_mutex_lock(&vol_sink_mux);
    vol_sink = fn;
    vol = mute ? 0 : param_i_get(cfg.volume());
    if (fn) {
        fn(vol);
        vol = 0;
    }
    WITH_RADIO_LOCK(x6100_control_rxvol_set(vol));
    pthread_mutex_unlock(&vol_sink_mux);
}

uint16_t radio_change_vol(int16_t df) {
    int32_t vol = param_i_get(cfg.volume());
    if (df == 0) {
        return vol;
    }

    mute = false;

    uint16_t new_val = limit(vol + df, 0, 100);

    if (new_val != vol) {
        param_i_set(cfg.volume(), new_val);
    };

    return new_val;
}

void radio_change_mute() {
    pthread_mutex_lock(&vol_sink_mux);
    mute = !mute;
    if (vol_sink) {
        /* Bluetooth listening: mute the headphones, speaker stays 0. */
        vol_sink(mute ? 0 : param_i_get(cfg.volume()));
    } else {
        x6100_control_rxvol_set(mute ? 0 : param_i_get(cfg.volume()));
    }
    pthread_mutex_unlock(&vol_sink_mux);
}

void radio_start_atu() {
    if (state == RADIO_RX) {
        state = RADIO_ATU_START;
    }
}

bool radio_start_swrscan() {
    if (state != RADIO_RX) {
        return false;
    }

    cparam_i_set(cfg.cur.mode(), x6100_mode_am);
    diag_tx_note(true, &diag_cmd_other);
    radio_lock();
    x6100_control_txpwr_set(5.0f);
    x6100_control_swrscan_set(true);
    radio_unlock();
    diag_tx_log("SWR SCAN", true);
    state = RADIO_SWRSCAN;

    return true;
}

void radio_stop_swrscan() {
    if (state == RADIO_SWRSCAN) {
        state = RADIO_RX;
        diag_tx_note(false, &diag_cmd_other);
        radio_lock();
        x6100_control_swrscan_set(false);
        x6100_control_txpwr_set(param_f_get(cfg.pwr()));
        radio_unlock();
        diag_tx_log("SWR SCAN", false);
    }
}

void radio_swrscan_set_cb(radio_swrscan_cb_t cb) {
    pthread_mutex_lock(&swrscan_cb_mux);
    swrscan_cb = cb;
    pthread_mutex_unlock(&swrscan_cb_mux);
}

void radio_power_set_cb(radio_power_cb_t cb) {
    pthread_mutex_lock(&power_cb_mux);
    power_cb = cb;
    pthread_mutex_unlock(&power_cb_mux);
}

void radio_set_pwr(float d) {
    WITH_RADIO_LOCK(x6100_control_txpwr_set(d));
}

void radio_set_tx_filter(uint16_t low, uint16_t high) {
    radio_lock();
    x6100_control_tx_filter_low_set(low);
    x6100_control_tx_filter_high_set(high);
    radio_unlock();
}

void radio_set_rx_dsp_off(bool off) {
    radio_lock();
    x6100_control_nr_set(!off && param_i_get(cfg.dsp.nr()));
    x6100_control_nb_set(!off && param_i_get(cfg.dsp.nb()));
    x6100_control_dnf_mode_set(!off && param_i_get(cfg.dsp.dnf()),
                               !off && param_i_get(cfg.dsp.dnf_auto()));
    radio_unlock();
}

x6100_vfo_t radio_toggle_vfo() {
    x6100_vfo_t new_vfo = (param_i_get(cfg.band.current_vfo()) == X6100_VFO_A) ? X6100_VFO_B : X6100_VFO_A;

    param_i_set(cfg.band.current_vfo(), new_vfo);
    // TODO: move to another file
    voice_say_text_fmt("V F O %s", (new_vfo == X6100_VFO_A) ? "A" : "B");

    return new_vfo;
}

void radio_poweroff() {
    if (param_i_get(cfg.radio.charger()) == RADIO_CHARGER_SHADOW) {
        WITH_RADIO_LOCK(x6100_control_charger_set(true));
    }
    state = RADIO_POWEROFF;
}

void radio_set_charger(bool on) {
    WITH_RADIO_LOCK(x6100_control_charger_set(on));
}

void radio_set_ptt(bool tx) {
    if (tx && radio_calibration_active) {
        return;
    }
    diag_tx_note(tx, &diag_cmd_ptt);
    WITH_RADIO_LOCK(x6100_control_ptt_set(tx));
    diag_tx_log("PTT", tx);
}

void radio_set_modem(bool tx) {
    static bool modem_txin = false;

    if (tx && radio_calibration_active) {
        return;
    }
    diag_tx_note(tx, &diag_cmd_modem);
    WITH_RADIO_LOCK(x6100_control_modem_set(tx));

    /* Ext stream: while the modem is on, this app's audio is TX injection
     * (TXIN). Keep the request balanced across the repeated on/off commands. */
    if (tx != modem_txin) {
        modem_txin = tx;
        if (tx) {
            audio_ext_route_acquire(X6200_ROUTE_TXIN);
        } else {
            audio_ext_route_release(X6200_ROUTE_TXIN);
        }
    }
    diag_tx_log("MODEM", tx);
}

void radio_speaker_play(bool on) {
    WITH_RADIO_LOCK(audio_set_play_mode(on ? AUDIO_PLAY_ON : AUDIO_PLAY_OFF));
}

void radio_set_morse_key(bool on) {
    if (on && radio_calibration_active) {
        return;
    }
    diag_cmd_key = on;          /* not logged: one line per dot and dash */
    x6100_gpio_set(x6100_pin_morse_key, on ? 0 : 1);
}

/**********************
 *   STATIC FUNCTIONS
 **********************/

 static void radio_lock() {
    pthread_mutex_lock(&control_mux);
}

static void radio_unlock() {
    idle_time = get_time();
    pthread_mutex_unlock(&control_mux);
}

static void on_change_bool(Subject *subj, void *user_data) {
    int32_t new_val = subject_i_get((SubjectInt*)subj);
    void (*fn)(bool) = (void (*)(bool))user_data;
    if (fn == x6100_control_spmode_set) {
        // function expect true for phone mode (not speaker)
        new_val = !new_val;
    }
    WITH_RADIO_LOCK(fn(new_val));
}

static void on_change_uint8(Subject *subj, void *user_data) {
    int32_t new_val = subject_i_get((SubjectInt*)subj);
    void (*fn)(uint8_t) = (void (*)(uint8_t))user_data;
    WITH_RADIO_LOCK(fn(new_val));
}

/* EQ bands are signed (-10..10); the hardware setters take int8_t. */
static void on_change_int8(Subject *subj, void *user_data) {
    int32_t new_val = subject_i_get((SubjectInt*)subj);
    void (*fn)(int8_t) = (void (*)(int8_t))user_data;
    WITH_RADIO_LOCK(fn((int8_t)new_val));
}


static void on_change_squelch(Subject *subj, void *user_data) {
    (void)user_data;
    uint8_t val = subject_i_get((SubjectInt*)subj);
    switch (cparam_i_get(cfg.cur.mode())) {
        case x6100_mode_nfm:
        case x6100_mode_wfm:
            WITH_RADIO_LOCK(x6200_control_sql_fm_set(val));
            break;
        default:
            WITH_RADIO_LOCK(x6200_control_sql_set(val));
            break;
    }
}

static void radio_apply_dnf(Subject *subj, void *user_data) {
    (void)subj;
    (void)user_data;
    WITH_RADIO_LOCK(x6100_control_dnf_mode_set(param_i_get(cfg.dsp.dnf()),
                                               param_i_get(cfg.dsp.dnf_auto())));
}

static void on_change_uint16(Subject *subj, void *user_data) {
    int32_t new_val = subject_i_get((SubjectInt*)subj);
    void (*fn)(uint16_t) = (void (*)(uint16_t))user_data;
    WITH_RADIO_LOCK(fn(new_val));
}

static void on_change_uint32(Subject *subj, void *user_data) {
    int32_t new_val = subject_i_get((SubjectInt*)subj);
    void (*fn)(uint32_t) = (void (*)(uint32_t))user_data;
    WITH_RADIO_LOCK(fn(new_val));
}

static void on_change_int32(Subject *subj, void *user_data) {
    int32_t new_val = subject_i_get((SubjectInt*)subj);
    void (*fn)(int32_t) = (void (*)(int32_t))user_data;
    WITH_RADIO_LOCK(fn(new_val));
}

static void on_change_float(Subject *subj, void *user_data) {
    float new_val = subject_f_get((SubjectFloat*)subj);
    void (*fn)(float) = (void (*)(float))user_data;
    WITH_RADIO_LOCK(fn(new_val));
}

static void on_vfo_freq_change(Subject *subj, void *user_data) {
    x6100_vfo_t vfo = (x6100_vfo_t )user_data;
    int32_t new_val;
    if (vfo == X6100_VFO_A) {
        new_val = param_i_get(cfg.band.vfoa_freq());
    } else {
        new_val = param_i_get(cfg.band.vfob_freq());
    }
    int32_t shift = cfg_transverter_shift_for(new_val);
    shift += param_i_get(cfg.band.if_shift());
    WITH_RADIO_LOCK(x6100_control_vfo_freq_set(vfo, new_val - shift));
    LV_LOG_USER("Radio set vfo %i freq=%i (%i)", vfo, new_val, new_val - shift);
}

static void on_vfo_mode_change(Subject *subj, void *user_data) {
    x6100_vfo_t vfo = (x6100_vfo_t )user_data;
    int32_t new_val = subject_i_get((SubjectInt*)subj);
    WITH_RADIO_LOCK(x6100_control_vfo_mode_set(vfo, new_val));
    LV_LOG_USER("Radio set vfo %i mode=%i", vfo, new_val);;
}

/* The digital modes run their own detection on the raw demodulator output;
 * everything else needs the processed audio the DSP contract is built on. */
static void on_mode_demod_tap(Subject *subj, void *user_data) {
    (void)subj;
    (void)user_data;

    if (!ext_flow) {
        return;
    }

    x6100_mode_t mode = cparam_i_get(cfg.cur.mode());
    x6200_demod_tap_t tap = (mode == x6100_mode_lsb_dig || mode == x6100_mode_usb_dig)
                                ? X6200_DEMOD_TAP_DEMOD
                                : X6200_DEMOD_TAP_AUDIO;

    WITH_RADIO_LOCK(x6200_control_ext_set_demod_tap(tap));
}

static void on_vfo_agc_change(Subject *subj, void *user_data) {
    x6100_vfo_t vfo = (x6100_vfo_t )user_data;
    int32_t new_val = subject_i_get((SubjectInt*)subj);
    WITH_RADIO_LOCK(x6100_control_vfo_agc_set(vfo, new_val));
    LV_LOG_USER("Radio set vfo %i agc=%i", vfo, new_val);
}

static void update_agc_time(Subject *subj, void *user_data) {
    x6100_agc_t     agc = cparam_i_get(cfg.cur.agc());
    x6100_mode_t    mode = cparam_i_get(cfg.cur.mode());
    uint16_t        agc_time = 500;

    switch (agc) {
        case x6100_agc_off:
            agc_time = 1000;
            break;

        case x6100_agc_slow:
            agc_time = 1000;
            break;

        case x6100_agc_fast:
            agc_time = 100;
            break;

        case x6100_agc_auto:
            switch (mode) {
                case x6100_mode_lsb:
                case x6100_mode_lsb_dig:
                case x6100_mode_usb:
                case x6100_mode_usb_dig:
                    agc_time = 500;
                    break;

                case x6100_mode_cw:
                case x6100_mode_cwr:
                    agc_time = 100;
                    break;

                case x6100_mode_am:
                case x6100_mode_sam:
                case x6100_mode_nfm:
                case x6100_mode_wfm:
                    agc_time = 1000;
                    break;
            }
            break;
    }
    WITH_RADIO_LOCK(x6100_control_agc_time_set(agc_time));
    LV_LOG_USER("Radio set agc time=%u for agc: %i\n", agc_time, agc);
}

static void on_vfo_att_change(Subject *subj, void *user_data) {
    x6100_vfo_t vfo = (x6100_vfo_t )user_data;
    int32_t new_val = subject_i_get((SubjectInt*)subj);
    WITH_RADIO_LOCK(x6100_control_vfo_att_set(vfo, new_val));
    LV_LOG_USER("Radio set vfo %i att=%i", vfo, new_val);
}

static void on_vfo_pre_change(Subject *subj, void *user_data) {
    x6100_vfo_t vfo = (x6100_vfo_t )user_data;
    int32_t new_val = subject_i_get((SubjectInt*)subj);
    WITH_RADIO_LOCK(x6100_control_vfo_pre_set(vfo, new_val));
    LV_LOG_USER("Radio set vfo %i pre=%i", vfo, new_val);
}

static void on_atu_network_change(Subject *subj, void *user_data) {
    (void)subj;
    (void)user_data;
    uint32_t new_val = cfg_atu_get_network();
    WITH_RADIO_LOCK(x6100_control_cmd(x6100_atu_network, new_val));
    LV_LOG_USER("Radio set atu network=%u", new_val);
}

static void on_low_filter_change(Subject *subj, void *user_data) {
    x6100_mode_t mode = cparam_i_get(cfg.cur.mode());
    if ((mode == x6100_mode_am) || (mode == x6100_mode_sam) || (mode == x6100_mode_nfm) ||
        (mode == x6100_mode_wfm)) {
        // No update low on AM/SAM/NFM/WFM, low should be -high
        return;
    }
    int32_t low = cparam_i_get(cfg.filter.low());
    LV_LOG_USER("Set low filter: %i", low);
    radio_lock();
    x6200_control_rx_filter_set_low(low);
    radio_unlock();
}

static void on_high_filter_change(Subject *subj, void *user_data) {
    int32_t high = cparam_i_get(cfg.filter.high());
    switch (cparam_i_get(cfg.cur.mode())) {
        case x6100_mode_am:
        case x6100_mode_sam:
        case x6100_mode_nfm:
        case x6100_mode_wfm:
            // For AM/SAM/NFM/WFM BASE uses absolute low and high values to choose LPF filters for I and Q
            LV_LOG_USER("Set filters: %i, %i", -high, high);
            radio_lock();
            x6200_control_rx_filter_set(-high, high);
            radio_unlock();
            return;
    }
    LV_LOG_USER("Set high filter: %i", high);
    radio_lock();
    x6200_control_rx_filter_set_high(high);
    radio_unlock();
}

static void on_change_comp_ratio(Subject *subj, void *user_data) {
    uint8_t ratio = subject_i_get((SubjectInt*)subj);
    if (ratio < 1) {
        ratio = 1;
    }
    if (ratio == 1) {
        // invert
        WITH_RADIO_LOCK(x6100_control_comp_set(false));
    } else {
        radio_lock();
        x6100_control_comp_set(true);
        x6100_control_comp_level_set((x6100_comp_level_t)(ratio - 2));
        radio_unlock();
    }
}

/* X6200 bandwidth: fft_dec 0..3 = 384/192/96/48 kHz, fft_zoom_cw halves the
 * span further in CW/CWR.  Both are exponents driven by the UX "zoom" value (a
 * power of two): fft_dec saturates at 3 and the remaining steps feed
 * fft_zoom_cw.  Non-CW modes always send fft_zoom_cw = 0. */
static void radio_apply_bandwidth(void) {
    int32_t zoom = param_i_get(cfg.mode.zoom());
    uint8_t exp = 0;

    while ((zoom > 1) && (exp < 6)) {
        exp++;
        zoom >>= 1;
    }

    uint8_t fft_dec = (exp > 3) ? 3 : exp;

    x6100_mode_t mode = (x6100_mode_t) cparam_i_get(cfg.cur.mode());
    bool is_cw = (mode == x6100_mode_cw) || (mode == x6100_mode_cwr);
    uint8_t cw_zoom = (is_cw && (exp > 3)) ? (uint8_t) (exp - 3) : 0;

    // WFM cannot be demodulated below a 192 kHz span: fft_dec is 0 or 1 only.
    if ((mode == x6100_mode_wfm) && (fft_dec > 1)) {
        fft_dec = 1;
    }

    radio_lock();
    x6200_control_fft_dec_set(fft_dec);
    x6200_control_fft_zoom_cw_set(cw_zoom);
    radio_unlock();

    dsp_set_bandwidth(fft_dec, cw_zoom);
}

static void on_fw_zoom_change(Subject *subj, void *user_data) {
    (void) subj;
    (void) user_data;
    radio_apply_bandwidth();
}

static void on_if_shift_change(Subject *subj, void *user_data) {
    int32_t shift = subject_i_get((SubjectInt*)subj);
    int32_t cur_freq = cparam_i_get(cfg.cur.fg_freq());

    LV_LOG_USER("Shift: %d, cur_freq: %d\n", shift, cur_freq);
    if (shift != 0) {
        radio_lock();
        x6100_control_if_shift_freq_set(shift);
        x6100_control_if_shift_set(true);
        radio_unlock();
    } else {
        WITH_RADIO_LOCK(x6100_control_if_shift_set(false));
    }
    x6100_vfo_t vfo = param_i_get(cfg.band.current_vfo());
    on_vfo_freq_change(NULL, (void*)vfo);
}

static void base_control_command(Subject *subj, void *user_data) {
    uint32_t val = subject_i_get((SubjectInt*)subj);
    x6100_cmd_enum_t cmd = (x6100_cmd_enum_t)user_data;
    WITH_RADIO_LOCK(x6100_control_cmd(cmd, val));
}

/**
 * Restore "listening" of main board and USB soundcard after ATU
 */
static void recover_processing_audio_inputs() {
    usleep(10000);
    x6100_vfo_t vfo = param_i_get(cfg.band.current_vfo());
    diag_ptt_log("CMD  ATU end: MODEM pulse 50 ms at 0.1 W (audio inputs recovery)");
    radio_lock();
    x6100_control_vfo_mode_set(vfo, x6100_mode_usb_dig);
    x6100_control_txpwr_set(0.1f);
    x6100_control_modem_set(true);
    usleep(50000);
    x6100_control_modem_set(false);
    x6100_control_txpwr_set(param_f_get(cfg.pwr()));
    x6100_control_vfo_mode_set(vfo, cparam_i_get(cfg.cur.mode()));
    radio_unlock();
}

/* Copy the fields shared by the OEM and v1 packets into `pack` so the rest of
 * radio_tick reads one layout. The spectrum carries no such shared copy: the
 * v1 bin count and S-meter/noise fields differ and are handled at the read. */
static void radio_store_flow_common(const x6200_telemetry_t *t) {
    if (t->format == X6200_TELEMETRY_V1) {
        const x6200_telemetry_flow_v1_t *v1 = &t->pack.v1;

        pack->flag       = v1->flag;
        pack->tx_power   = v1->tx_power;
        pack->vswr       = v1->vswr;
        pack->alc_level  = v1->alc_level;
        pack->vext       = v1->vext;
        pack->vbat       = v1->vbat;
        pack->batcap     = v1->batcap;
        pack->atu_params = v1->atu_params;
        pack->hkey       = v1->hkey;
        pack->tx_audio_level = v1->tx_audio_level;
    } else {
        memcpy(pack, &t->pack.oem, sizeof(*pack));
    }
}

/* The base reports one squelch-closed bit per mode family; hand the effective
 * one to the UI thread only when it changes. */
static void radio_publish_sql_mute(void) {
    bool fm;

    switch (cparam_i_get(cfg.cur.mode())) {
        case x6100_mode_nfm:
        case x6100_mode_wfm:
            fm = true;
            break;
        default:
            fm = false;
            break;
    }

    bool muted = fm ? pack->flag.sql_fm_mute : pack->flag.sql_mute;

    if ((int)muted != sql_mute_state) {
        sql_mute_state = muted;
        scheduler_msg_send(MSG_SQL_MUTE, (void *)(uintptr_t)muted);
    }
}

static bool radio_tick() {
    if (now_time < prev_time) {
        prev_time = now_time;
    }

    int32_t d = now_time - prev_time;

    if (radio_read_telemetry(&telemetry)) {
        radio_store_flow_common(&telemetry);
        prev_time = now_time;
        radio_publish_sql_mute();

        static uint8_t delay;

        if (delay++ > 10) {
            delay = 0;

            pthread_mutex_lock(&power_cb_mux);
            if (power_cb) {
                radio_power_t power = {
                    .vext     = pack->vext * 0.1f,
                    .vbat     = pack->vbat * 0.1f,
                    .cap      = pack->batcap,
                    .charging = pack->flag.charging,
                };
                power_cb(&power);
            }
            pthread_mutex_unlock(&power_cb_mux);

            bool no_vext    = !pack->flag.vext;
            bool enter_low  = no_vext && (pack->vbat <= LOW_BATTERY_VBAT_LOW);
            bool leave_low  = pack->flag.vext || (pack->vbat >= LOW_BATTERY_VBAT_HIGH);

            if (!low_power && enter_low) {
                low_power = true;
                scheduler_msg_send(MSG_LOW_POWER, (void*)(uintptr_t)low_power);
            } else if (low_power && leave_low) {
                low_power = false;
                scheduler_msg_send(MSG_LOW_POWER, (void*)(uintptr_t)low_power);
            }
        }
        /* X6200: the BASE already sends a computed spectrum (uint8 bins,
         * DC-centred). Hand the raw bins straight to the DSP pipeline; no FFT
         * is run. The S-meter level comes from the flow dbm.
         *
         * v1 carries 1024 bins, the frame centre frequency and the real span
         * directly, so the spectrum/waterfall can follow tuning without waiting
         * for the app's own bandwidth bookkeeping; it also reports the noise
         * and S-meter already calibrated. The OEM packet has none of that and
         * keeps the old path (512 bins, no base freq, app-side width). */
        uint16_t       n;
        const uint8_t *samples;
        int16_t        dbm;
        uint32_t       base_freq;
        uint32_t       width_hz;
        int16_t        noise_dbm;

        if (telemetry.format == X6200_TELEMETRY_V1) {
            const x6200_telemetry_flow_v1_t *v1 = &telemetry.pack.v1;

            n         = X6200_TELEMETRY_FLOW_V1_FFT_BINS;
            samples   = v1->samples;
            dbm       = -(int16_t)v1->dbm;
            base_freq = v1->freq;
            width_hz  = (v1->bw_exp < 32) ? (FFT_FULL_WIDTH_HZ >> v1->bw_exp) : 0;
            noise_dbm = v1->noise_dbm;
        } else {
            n         = RADIO_SAMPLES;
            samples   = telemetry.pack.oem.samples;
            dbm       = -(int16_t)telemetry.pack.oem.dbm;
            base_freq = 0;
            width_hz  = 0;
            noise_dbm = DSP_NOISE_UNKNOWN;
        }

        dsp_bins(samples, n, pack->flag.tx, base_freq, dbm, width_hz, noise_dbm);

        meter_set_alerts(pack->flag.adc_overload, pack->flag.pa_high_temp);
        clock_set_power_alerts(pack->flag.dc_in_too_low,
                               pack->flag.battery_high_temp,
                               pack->flag.battery_low_temp,
                               pack->flag.battery_not_found);
        msg_set_auto_off(pack->flag.auto_off_active, pack->shutdown_count);

        switch (state) {
            case RADIO_RX:
                if (pack->flag.tx) {
                    bool cmd = diag_cmd_ptt || diag_cmd_modem || diag_cmd_key || diag_cmd_other;
                    int  m   = (int)cparam_i_get(cfg.cur.mode());
                    char src[32];
                    diag_cmd_src_get(src, sizeof(src));
                    diag_tx_seen    = true;
                    diag_tx_start   = now_time;
                    diag_tx_max_pwr = 0.0f;
                    /* CW is not logged: a TX for every element with QSK, keyer or paddle */
                    diag_tx_logged  = !(m == x6100_mode_cw || m == x6100_mode_cwr || diag_cmd_key);
                    if (!diag_tx_logged) {
                        /* nothing */
                    } else if (cmd) {
                        diag_ptt_log("BASE TX ON   commanded by %s (%.1f s before)  freq=%d mode=%d",
                                     src, (now_time - diag_cmd_time) / 1000.0f,
                                     (int)cparam_i_get(cfg.cur.fg_freq()), (int)cparam_i_get(cfg.cur.mode()));
                    } else {
                        diag_ptt_log("BASE TX ON   NOT COMMANDED by the APP (mic PTT, PTT jack or BASE)  "
                                     "freq=%d mode=%d pwr=%.1f  last cmd: %s %.1f s ago",
                                     (int)cparam_i_get(cfg.cur.fg_freq()), (int)cparam_i_get(cfg.cur.mode()),
                                     param_f_get(cfg.pwr()), src, (now_time - diag_cmd_time) / 1000.0f);
                    }
                    state = RADIO_TX;
                    scheduler_msg_send(MSG_RADIO_TX, NULL);
                    recompute_display_freqs();
                }
                break;

            case RADIO_TX:
                if (!pack->flag.tx) {
                    if (!diag_tx_logged) {
                        /* CW: not logged */
                    } else if (diag_cmd_ptt || diag_cmd_modem || diag_cmd_other) {
                        char src[32];
                        diag_cmd_src_get(src, sizeof(src));
                        diag_ptt_log("BASE TX OFF  after %.1f s, max power %.1f W, while TX was still commanded "
                                     "by %s (SWR protection or the BASE)",
                                     (now_time - diag_tx_start) / 1000.0f, diag_tx_max_pwr, src);
                    } else {
                        diag_ptt_log("BASE TX OFF  after %.1f s, max power %.1f W", (now_time - diag_tx_start) / 1000.0f,
                                     diag_tx_max_pwr);
                    }
                    state = RADIO_RX;
                    scheduler_msg_send(MSG_RADIO_RX, NULL);
                    recompute_display_freqs();
                } else {
                    float lvl = pack->tx_audio_level != -128 ? (float)pack->tx_audio_level * 0.2f : NAN;
                    // printf("%d, %d\n", pack->tx_power, pack->alc_level);
                    if (pack->tx_power * 0.1f > diag_tx_max_pwr) diag_tx_max_pwr = pack->tx_power * 0.1f;
                    tx_info_update(pack->tx_power * 0.1f, pack->vswr * 0.1f, pack->alc_level * 0.1f, lvl);
                }
                break;

            case RADIO_ATU_START:
                diag_tx_note(true, &diag_cmd_other);
                WITH_RADIO_LOCK(x6100_control_atu_tune(true));
                diag_tx_log("ATU TUNE", true);
                state = RADIO_ATU_WAIT;
                break;

            case RADIO_ATU_WAIT:
                if (pack->flag.tx) {
                    scheduler_msg_send(MSG_RADIO_TX, NULL);
                    state = RADIO_ATU_RUN;
                }
                break;

            case RADIO_ATU_RUN:
                if (pack->flag.atu_status && !pack->flag.tx) {
                    cfg_atu_save_network(pack->atu_params);
                    diag_tx_note(false, &diag_cmd_other);
                    WITH_RADIO_LOCK(x6100_control_atu_tune(false));
                    diag_tx_log("ATU TUNE", false);
                    param_i_set(cfg.atu_enabled(), true);
                    recover_processing_audio_inputs();
                    scheduler_msg_send(MSG_RADIO_RX, NULL);

                    // TODO: change with observer on atu->loaded change
                    WITH_RADIO_LOCK(x6100_control_cmd(x6100_atu_network, pack->atu_params));
                    state = RADIO_RX;
                    recompute_display_freqs();
                } else if (pack->flag.tx) {
                    tx_info_update(pack->tx_power * 0.1f, pack->vswr * 0.1f, pack->alc_level * 0.1f, NAN);
                }
                break;

            case RADIO_SWRSCAN:
                pthread_mutex_lock(&swrscan_cb_mux);
                if (swrscan_cb) {
                    swrscan_cb(pack->vswr * 0.1f);
                }
                pthread_mutex_unlock(&swrscan_cb_mux);
                break;

            case RADIO_POWEROFF:
                /* Send poweroff to init process */
                kill(1, SIGUSR2);
                state = RADIO_OFF;
                break;

            case RADIO_OFF:
                break;
        }

        /* TX asked for, but the BASE never went TX (relay without TX?). Not after the
         * BASE dropped a TX itself (SWR protection): that has its own TX OFF line. */
        if ((diag_cmd_ptt || diag_cmd_modem) && state == RADIO_RX && !diag_tx_seen && !diag_noresp_logged &&
            now_time - diag_cmd_time > 1500) {
            char src[32];
            diag_cmd_src_get(src, sizeof(src));
            diag_ptt_log("BASE did NOT go TX 1.5 s after the command of %s", src);
            diag_noresp_logged = true;
        }

        hkey_put(pack->hkey);
        power_key_put(pack->flag.power_key);
    } else {
        if (d > FLOW_RESTART_TIMEOUT) {
            LV_LOG_WARN("Flow reset");
            prev_time = now_time;
            x6200_flow_restart();
            dsp_reset();
        }
        return true;
    }
    return false;
}

static void * radio_thread(void *arg) {
    while (app_is_running) {
        if (radio_suspended) {
            usleep(20 * 1000);
            continue;
        }

        radio_thread_wait();

        now_time = get_time();

        radio_tick();

        int32_t idle = now_time - idle_time;

        if (idle > IDLE_TIMEOUT) {
            WITH_RADIO_LOCK(x6100_control_idle());

            idle_time = now_time;
        }
    }

    return NULL;
}

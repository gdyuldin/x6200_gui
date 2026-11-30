/*
 * X6200 port layer: x6100_control high-level API -> x6200_control.
 *
 * Every function below is a thin static-inline adapter.  Commands that
 * X6200 does not expose are kept as no-ops (marked TODO(port)) so shared
 * code compiles; they should be revisited when the corresponding feature
 * is needed on X6200.
 */

#pragma once

#include "aether_radio/x6100_control/low/control.h"
#include <aether_radio/x6200_control/control.h>

/* ---- VFO ---- */

static inline void x6100_control_vfo_set(x6100_vfo_t vfo) {
    x6200_control_vfo_set((x6200_vfo_t) vfo);
}

static inline void x6100_control_vfo_ham_band_set(x6100_vfo_t vfo, bool is_ham_band) {
    (void) vfo; (void) is_ham_band;   /* TODO(port): no X6200 equivalent */
}

static inline void x6100_control_vfo_mode_set(x6100_vfo_t vfo, x6100_mode_t mode) {
    x6200_control_vfo_mode_set((x6200_vfo_t) vfo, x6100_to_x6200_mode(mode));
}

static inline void x6100_control_vfo_agc_set(x6100_vfo_t vfo, x6100_agc_t agc) {
    x6200_control_vfo_agc_set((x6200_vfo_t) vfo, (x6200_agc_t) agc);
}

static inline void x6100_control_vfo_freq_set(x6100_vfo_t vfo, uint32_t freq) {
    x6200_control_vfo_freq_set((x6200_vfo_t) vfo, freq);
}

static inline void x6100_control_vfo_att_set(x6100_vfo_t vfo, x6100_att_t att) {
    x6200_control_vfo_att_set((x6200_vfo_t) vfo, (x6200_att_t) att);
}

static inline void x6100_control_vfo_pre_set(x6100_vfo_t vfo, x6100_pre_t pre) {
    x6200_control_vfo_pre_set((x6200_vfo_t) vfo, (x6200_pre_t) pre);
}

/* ---- Radio ---- */

static inline void x6100_control_rfg_set(uint8_t rfg)  { x6200_control_rfg_set(rfg); }
static inline void x6100_control_txpwr_set(float pwr)  { x6200_control_txpwr_set(pwr); }
static inline void x6100_control_sql_set(uint8_t sql)  { x6200_control_sql_set(sql); }

static inline void x6100_control_fftdec_set(uint8_t val) { x6200_control_fft_dec_set(val); }

static inline void x6100_control_adc_dac_gain_set(float gain_db) { (void) gain_db; } /* TODO(port) */
static inline void x6100_control_dac_gain_set(float gain_db)     { (void) gain_db; } /* TODO(port) */
static inline void x6100_control_bf16_flow_set(bool on)          { (void) on; }      /* TODO(port) */
static inline void x6100_control_fm_emp(bool on)                 { (void) on; }      /* TODO(port) */
static inline void x6100_control_if_shift_set(bool on)           { (void) on; }      /* TODO(port) */
static inline void x6100_control_if_shift_freq_set(int32_t freq) { (void) freq; }    /* TODO(port) */

/* ---- Sound ---- */

static inline void x6100_control_rxvol_set(uint8_t vol)  { x6200_control_rxvol_set(vol); }
static inline void x6100_control_record_set(bool on)     { x6200_control_record_set(on); }
static inline void x6100_control_spmode_set(bool phone)  { x6200_control_spmode_set(phone); }
static inline void x6100_control_moni_set(uint16_t level){ x6200_control_monitor_level_set((uint8_t) level); }

/* ---- TX/RX filters ---- */

static inline void x6100_control_tx_filter_low_set(uint16_t freq)  { x6200_control_ext_set_tx_filter_low(freq); }
static inline void x6100_control_tx_filter_high_set(uint16_t freq) { x6200_control_ext_set_tx_filter_high(freq); }

static inline void x6100_control_cessb_set(bool on)          { x6200_control_ext_set_cessb_enable(on); }
static inline void x6100_control_cessb_power_up_set(float v) { x6200_control_ext_set_cessb_level(v); }

/* ---- Equalizer (RX / RX WFM / MIC) ---- */

static inline void x6100_control_rx_eq_set(bool on)              { x6200_control_rx_eq_set(on); }
static inline void x6100_control_rx_eq_p1_set(int8_t level)      { x6200_control_rx_eq_p1_set(level); }
static inline void x6100_control_rx_eq_p2_set(int8_t level)      { x6200_control_rx_eq_p2_set(level); }
static inline void x6100_control_rx_eq_p3_set(int8_t level)      { x6200_control_rx_eq_p3_set(level); }
static inline void x6100_control_rx_eq_p4_set(int8_t level)      { x6200_control_rx_eq_p4_set(level); }
static inline void x6100_control_rx_eq_p5_set(int8_t level)      { x6200_control_rx_eq_p5_set(level); }
static inline void x6100_control_rx_eq_wfm_set(bool on)          { x6200_control_rx_eq_wfm_set(on); }
static inline void x6100_control_rx_eq_wfm_p1_set(int8_t level)  { x6200_control_rx_eq_wfm_p1_set(level); }
static inline void x6100_control_rx_eq_wfm_p2_set(int8_t level)  { x6200_control_rx_eq_wfm_p2_set(level); }
static inline void x6100_control_rx_eq_wfm_p3_set(int8_t level)  { x6200_control_rx_eq_wfm_p3_set(level); }
static inline void x6100_control_rx_eq_wfm_p4_set(int8_t level)  { x6200_control_rx_eq_wfm_p4_set(level); }
static inline void x6100_control_rx_eq_wfm_p5_set(int8_t level)  { x6200_control_rx_eq_wfm_p5_set(level); }
static inline void x6100_control_mic_eq_set(bool on)             { x6200_control_mic_eq_set(on); }
static inline void x6100_control_mic_eq_p1_set(int8_t level)     { x6200_control_mic_eq_p1_set(level); }
static inline void x6100_control_mic_eq_p2_set(int8_t level)     { x6200_control_mic_eq_p2_set(level); }
static inline void x6100_control_mic_eq_p3_set(int8_t level)     { x6200_control_mic_eq_p3_set(level); }
static inline void x6100_control_mic_eq_p4_set(int8_t level)     { x6200_control_mic_eq_p4_set(level); }
static inline void x6100_control_mic_eq_p5_set(int8_t level)     { x6200_control_mic_eq_p5_set(level); }

/* ---- Operation ---- */

static inline void x6100_control_ptt_set(bool on)        { x6200_control_ptt_set(on); }
static inline void x6100_control_atu_tune(bool on)       { x6200_control_atu_tune(on); }
static inline void x6100_control_poweroff(void)          { x6200_control_poweroff(); }
static inline void x6100_control_split_set(bool on)      { x6200_control_split_set(on); }
static inline void x6100_control_atu_set(bool on)        { x6200_control_atu_set(on); }
static inline void x6100_control_modem_set(bool on)      { x6200_control_modem_set(on); }
static inline void x6100_control_swrscan_set(bool on)    { x6200_control_swrscan_set(on); }
static inline void x6100_control_calibration_set(bool on){ x6200_control_calibration_set(on); }
static inline void x6100_control_charger_set(bool on)    { x6200_control_charger_set(on); }
static inline void x6100_control_bias_drive_set(uint16_t x) { x6200_control_bias_drive_set(x); }
static inline void x6100_control_bias_final_set(uint16_t x) { x6200_control_bias_final_set(x); }
static inline void x6100_control_tx_i_offset_set(int32_t o) { (void) o; }  /* TODO(port) */
static inline void x6100_control_tx_q_offset_set(int32_t o) { (void) o; }  /* TODO(port) */

/* ---- Keyer ---- */

static inline void x6100_control_key_speed_set(uint8_t wpm)              { x6200_control_key_speed_set(wpm); }
static inline void x6100_control_key_mode_set(x6100_key_mode_t mode)     { x6200_control_key_mode_set((x6200_key_mode_t) mode); }
static inline void x6100_control_iambic_mode_set(x6100_iambic_mode_t m)  { x6200_control_iambic_mode_set((x6200_iambic_mode_t) m); }
static inline void x6100_control_key_tone_set(uint16_t tone)             { x6200_control_key_tone_set(tone); }
static inline void x6100_control_key_vol_set(uint16_t vol)               { x6200_control_key_vol_set(vol); }
static inline void x6100_control_key_train_set(bool train)               { x6200_control_key_train_set(train); }
static inline void x6100_control_qsk_time_set(uint16_t time)             { x6200_control_qsk_time_set(time); }
static inline void x6100_control_key_ratio_set(float ratio)              { x6200_control_key_ratio_set(ratio); }
static inline void x6100_control_cw_peak_set(bool on)                    { x6200_control_ext_set_cw_peak_enable(on); }
static inline void x6100_control_cw_peak_q_set(uint8_t q)                { x6200_control_ext_set_cw_peak_q(q); }

/* ---- Line ---- */

static inline void x6100_control_linein_set(uint8_t gain)  { x6200_control_linein_set(gain); }
static inline void x6100_control_lineout_set(uint8_t gain) { x6200_control_lineout_set(gain); }
static inline void x6100_control_iqout_set(bool on)        { x6200_control_iqout_set(on); }

/* ---- Mic ---- */

static inline void x6100_control_imic_set(uint8_t gain)              { x6200_control_imic_set(gain); }
static inline void x6100_control_hmic_set(uint8_t gain)              { x6200_control_hmic_set(gain); }
static inline void x6100_control_mic_set(x6100_mic_sel_t mic)        { x6200_control_mic_set((x6200_mic_sel_t) mic); }

/* ---- DSP ---- */

/* X6200 has one 3-state notch mode; X6100 splits it into an enable
 * (`dnf_set`) and a separate auto-tracking flag (`dnf_update_set`).  The
 * enable gates the notch, auto wins over manual. */
static inline void x6100_control_dnf_mode_set(bool enable, bool auto_) {
    x6200_dnf_mode_t mode = x6200_dnf_off;

    if (enable) {
        mode = auto_ ? x6200_dnf_auto : x6200_dnf_manual;
    }
    x6200_control_dnf_set(mode);
}

static inline void x6100_control_dnf_set(bool on)                    { x6200_control_dnf_set(on ? x6200_dnf_manual : x6200_dnf_off); }
static inline void x6100_control_dnf_center_set(uint16_t freq)       { x6200_control_dnf_center_set(freq); }
static inline void x6100_control_dnf_width_set(uint16_t hz)          { x6200_control_dnf_width_set(hz); }
static inline void x6100_control_dnf_update_set(bool on)             { (void) on; }   /* TODO(port): folded into x6100_control_dnf_mode_set */

static inline void x6100_control_nb_set(bool on)                     { x6200_control_nb_set(on); }
static inline void x6100_control_nb_level_set(uint8_t level)         { x6200_control_nb_level_set(level); }
static inline void x6100_control_nb_width_set(uint8_t hz)            { x6200_control_nb_width_set(hz); }
static inline void x6100_control_nr_set(bool on)                     { x6200_control_nr_set(on); }
static inline void x6100_control_nr_level_set(uint8_t level)         { x6200_control_nr_level_set(level); }

/* ---- AGC ---- */

static inline void x6100_control_agc_hang_set(bool on)      { (void) on; }    /* TODO(port) */
static inline void x6100_control_agc_threshold_set(uint8_t db) { (void) x6200_control_ext_set_agc_threshold(db); }
static inline void x6100_control_agc_slope_set(uint8_t db)  { (void) db; }    /* TODO(port) */
static inline void x6100_control_agc_time_set(uint16_t ms)  { x6200_control_agc_time_set(ms); }
static inline void x6100_control_agc_time_slow_set(uint16_t ms) { x6200_control_agc_time_set(ms); } /* TODO(port) */
static inline void x6100_control_agc_time_mid_set(uint16_t ms)  { x6200_control_agc_time_set(ms); } /* TODO(port) */
static inline void x6100_control_agc_time_fast_set(uint16_t ms) { x6200_control_agc_time_set(ms); } /* TODO(port) */

/* ---- VOX ---- */

static inline void x6100_control_vox_set(bool on)          { x6200_control_vox_set(on); }
static inline void x6100_control_vox_ag_set(uint8_t level) { x6200_control_vox_ag_set(level); }
static inline void x6100_control_vox_delay_set(uint16_t ms){ x6200_control_vox_delay_set(ms); }
static inline void x6100_control_vox_gain_set(uint8_t lvl) { x6200_control_vox_gain_set(lvl); }

/* ---- RIT/XIT ---- */

static inline void x6100_control_rit_set(int16_t val) { x6200_control_rit_set(val); }
static inline void x6100_control_xit_set(int16_t val) { x6200_control_xit_set(val); }

/* ---- COMP ---- */

static inline void x6100_control_comp_set(bool on)                       { x6200_control_comp_set(on); }
static inline void x6100_control_comp_level_set(x6100_comp_level_t lvl)  { x6200_control_comp_level_set((x6200_comp_level_t) lvl); }
static inline void x6100_control_comp_threshold_set(float t)             { (void) t; }   /* TODO(port) */
static inline void x6100_control_comp_makeup_set(float t)                { (void) t; }   /* TODO(port) */

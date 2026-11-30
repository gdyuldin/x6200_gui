/*
 * X6200 port layer: x6100_control low-level API -> x6200_control.
 *
 * Enums are re-declared with the X6100 names so shared code compiles
 * unchanged.  Modes follow the X6200 numbering (sam=7, nfm=8, wfm=9) so the
 * values held by settings and sent to the BASE are the X6200 ones;
 * translation to the X6200 enum is done at the call sites below.
 */

#pragma once

#include "aether_radio/x6100_control/api.h"
#include <aether_radio/x6200_control/low/control.h>

#include <stdbool.h>
#include <stdint.h>

typedef enum {
    X6100_VFO_A = 0,
    X6100_VFO_B
} x6100_vfo_t;

typedef enum {
    x6100_agc_off = 0,
    x6100_agc_slow = 1,
    x6100_agc_fast = 2,
    x6100_agc_auto = 3
} x6100_agc_t;

typedef enum {
    x6100_att_off = 0,
    x6100_att_on = 1
} x6100_att_t;

/* Mode set for shared code, using the X6200 numbering directly (sam=7,
 * nfm=8, wfm=9). */
typedef enum {
    x6100_mode_lsb = 0,
    x6100_mode_lsb_dig = 1,
    x6100_mode_usb = 2,
    x6100_mode_usb_dig = 3,
    x6100_mode_cw = 4,
    x6100_mode_cwr = 5,
    x6100_mode_am = 6,
    x6100_mode_sam = 7,
    x6100_mode_nfm = 8,
    x6100_mode_wfm = 9
} x6100_mode_t;

typedef enum {
    x6100_pre_off = 0,
    x6100_pre_on = 1
} x6100_pre_t;

typedef enum {
    x6100_key_manual = 0,
    x6100_key_auto_left = 1,
    x6100_key_auto_right = 2
} x6100_key_mode_t;

typedef enum {
    x6100_iambic_a = 0,
    x6100_iambic_b = 1,
    x6100_ultimatic = 2
} x6100_iambic_mode_t;

typedef enum {
    x6100_mic_builtin = 0,
    x6100_mic_handle,
    x6100_mic_auto
} x6100_mic_sel_t;

typedef enum {
    x6100_comp_off = 0,
    x6100_comp_1_2,
    x6100_comp_1_4,
    x6100_comp_1_8
} x6100_comp_level_t;

typedef struct {
    uint8_t major;
    uint8_t minor;
    uint8_t patch;
    uint8_t rev;
} x6100_base_ver_t;

/* Register command enum, kept for source compatibility with X6100 radio.c.
 * Only the commands actually used by shared code are mapped; the rest are
 * accepted but ignored (see x6100_control_cmd()). */
typedef enum {
    x6100_vfoa_ham_band = 0,
    x6100_vfoa_freq, x6100_vfoa_att, x6100_vfoa_pre, x6100_vfoa_mode, x6100_vfoa_agc,
    x6100_vfob_ham_band = 6,
    x6100_vfob_freq, x6100_vfob_att, x6100_vfob_pre, x6100_vfob_mode, x6100_vfob_agc,
    x6100_sple_atue_trx = 12,
    x6100_vi_vm, x6100_rxvol, x6100_rfg_txpwr,
    x6100_reg_16 = 16, x6100_atu_network = 17,
    x6100_flow_fm_emp = 18, x6100_dac_adc_offsets = 19,
    x6100_ling_loutg_imicg_hmicg = 20,
    x6100_micsel_pttmode_chge_spmode_auxiqgen_sqlthr,
    x6100_voxg_voxag_voxdly_voxe,
    x6100_nrthr_nbw_nbthr_nre_nbe,
    x6100_dnfcnt_dnfwidth_dnfe,
    x6100_cmplevel_cmpe,
    x6100_agcknee_agcslope_agchang = 27, x6100_agctime, x6100_monilevel,
    x6100_ks_km_kimb_cwtone_cwvol_cwtrain = 33, x6100_qsktime_kr,
    x6100_if_shift, x6100_cw_peak_cessb,
    x6100_tx_filter = 38,
    x6100_biasdrive_biasfinal = 41, x6100_rit, x6100_xit,
    x6100_filter1_low, x6100_filter1_high, x6100_filter2_low, x6100_filter2_high,
    x6100_rphscmp = 48, x6100_rmagcmp, x6100_txiofs, x6100_txqofs,
    x6100_pwrsync = 53, x6100_last = 55
} x6100_cmd_enum_t;

static inline bool x6100_control_init(void) { return x6200_control_init(); }

static inline void x6100_control_idle(void) { x6200_control_idle(); }

static inline bool x6100_control_set_band(uint32_t freq) { return false; }

static inline x6200_mode_t x6100_to_x6200_mode(x6100_mode_t m) {
    switch (m) {
        case x6100_mode_lsb:     return x6200_mode_lsb;
        case x6100_mode_lsb_dig: return x6200_mode_lsb_dig;
        case x6100_mode_usb:     return x6200_mode_usb;
        case x6100_mode_usb_dig: return x6200_mode_usb_dig;
        case x6100_mode_cw:      return x6200_mode_cw;
        case x6100_mode_cwr:     return x6200_mode_cwr;
        case x6100_mode_am:      return x6200_mode_am;
        case x6100_mode_sam:     return x6200_mode_sam;
        case x6100_mode_nfm:     return x6200_mode_nfm;
        case x6100_mode_wfm:     return x6200_mode_wfm;
    }
    return x6200_mode_usb;
}

/* X6200 has no BASE version register exposed; X6100 firmware-version gates
 * (rev >= 3) are X6100-specific.  Report a modern rev so shared code takes
 * the patched path.  TODO(port): refine once X6200 exposes its version. */
static inline x6100_base_ver_t x6100_control_get_base_ver(void) {
    x6100_base_ver_t v = { .major = 0, .minor = 0, .patch = 0, .rev = 3 };
    return v;
}

static inline char *x6100_control_get_fw_version_str(void) {
    return x6200_control_get_fw_version();
}

static inline bool x6100_control_cmd(x6100_cmd_enum_t cmd, uint32_t arg) {
    /* Only the commands used by shared TX/radio paths are translated. */
    switch (cmd) {
        case x6100_atu_network:
            return x6200_control_cmd(x6200_atu_network, arg);
        default:
            return false;   /* not present/needed on X6200 */
    }
}

static inline uint32_t x6100_control_get(x6100_cmd_enum_t cmd) {
    (void) cmd;
    return 0;
}

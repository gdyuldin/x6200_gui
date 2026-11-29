/*
 * X6200 runtime capabilities.
 *
 * A single source of truth for what the attached base firmware exposes, so
 * shared code asks "is this feature here?" instead of guessing from a BASE
 * version. The set is fixed at startup from the extended-page probe.
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool cessb;
    bool tx_filter;
    bool if_shift;
    bool comp_threshold;
    bool comp_makeup;
    bool fm_emphasis;
    bool band_out_gain_corr;
    bool tx_iq_offset;
    bool tx_codec_gain;
    bool bf16_flow;
    bool dnf_auto;
    bool audio_mic_boost;
    /* Low edge (dB) of the TX spectrum/waterfall levels; the span is shared. */
    float tx_level_min;
    /* Native RX-only VHF range (0 = the board has none). */
    int32_t native_vhf_min_hz;
    int32_t native_vhf_max_hz;
} radio_caps_t;

const radio_caps_t *radio_caps(void);

/* Call once after the extended control page has been entered successfully. */
void radio_caps_set_ext(bool ext);

#ifdef __cplusplus
}
#endif
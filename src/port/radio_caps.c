#include "radio_caps.h"

static radio_caps_t caps = {
    .dnf_auto          = true,
    .audio_mic_boost   = true,
    .tx_level_min      = -55.0f,
    .native_vhf_min_hz = 88000000,
    .native_vhf_max_hz = 136000000,
};

const radio_caps_t *radio_caps(void) {
    return &caps;
}

void radio_caps_set_ext(bool ext) {
    caps.cessb            = ext;
    caps.tx_filter        = ext;
    caps.audio_mic_boost  = !ext;
    /* TODO(port): IF shift and the compressor threshold join the ext feature
     * set when their extended commands land. */
}
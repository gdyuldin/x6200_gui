/*
 * X6200 port layer: x6100_control flow header -> x6200_control.
 *
 * The HKEY codes differ between X6100 and X6200, so they are NOT aliased:
 * the raw X6200 code is decoded in src/port/hkey_map.c.
 *
 * NOTE: the flow *payload* is fundamentally different and is NOT shimmed:
 * X6100 sends raw IQ (_Complex float samples[512]) and the CPU does the
 * FFT, while X6200 sends ready spectrum/waterfall bins (uint8 samples[512]).
 * files that consume the flow (radio.c) are ported separately, not here.
 */

#pragma once

#include "aether_radio/x6100_control/api.h"
#include <aether_radio/x6200_control/low/flow.h>

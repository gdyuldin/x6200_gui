/*
 * X6200 port layer: x6100_control flow header -> x6200_control.
 *
 * The HKEY codes are identical on both radios, so they are aliased here.
 *
 * NOTE: the flow *payload* is fundamentally different and is NOT shimmed:
 * X6100 sends raw IQ (_Complex float samples[512]) and the CPU does the
 * FFT, while X6200 sends ready spectrum/waterfall bins (uint8 samples[512]).
 * files that consume the flow (radio.c) are ported separately, not here.
 */

#pragma once

#include "aether_radio/x6100_control/api.h"
#include <aether_radio/x6200_control/low/flow.h>

#define X6100_HKEY_SPCH   X6200_HKEY_SPCH
#define X6100_HKEY_TUNER  X6200_HKEY_TUNER
#define X6100_HKEY_XFC    X6200_HKEY_XFC
#define X6100_HKEY_UP     X6200_HKEY_UP
#define X6100_HKEY_DOWN   X6200_HKEY_DOWN
#define X6100_HKEY_VM     X6200_HKEY_VM
#define X6100_HKEY_NW     X6200_HKEY_NW
#define X6100_HKEY_F1     X6200_HKEY_F1
#define X6100_HKEY_F2     X6200_HKEY_F2
#define X6100_HKEY_1      X6200_HKEY_1
#define X6100_HKEY_2      X6200_HKEY_2
#define X6100_HKEY_3      X6200_HKEY_3
#define X6100_HKEY_4      X6200_HKEY_4
#define X6100_HKEY_5      X6200_HKEY_5
#define X6100_HKEY_6      X6200_HKEY_6
#define X6100_HKEY_7      X6200_HKEY_7
#define X6100_HKEY_8      X6200_HKEY_8
#define X6100_HKEY_9      X6200_HKEY_9
#define X6100_HKEY_DOT    X6200_HKEY_DOT
#define X6100_HKEY_0      X6200_HKEY_0
#define X6100_HKEY_CE     X6200_HKEY_CE
#define X6100_HKEY_MODE   X6200_HKEY_MODE
#define X6100_HKEY_FIL    X6200_HKEY_FIL
#define X6100_HKEY_GENE   X6200_HKEY_GENE
#define X6100_HKEY_FINP   X6200_HKEY_FINP

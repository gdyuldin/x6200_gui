/*
 * X6200 hand-mic key map.
 *
 * Turns the raw HKEY code from the telemetry flow into the board-neutral
 * HKEY_* set from events.h. Kept in the port layer so the shared hkey state
 * machine and main_screen carry no X6200 code values.
 */

#pragma once

#include <stdint.h>

#include "../events.h"

#ifdef __cplusplus
extern "C" {
#endif

hkey_t port_hkey_decode(uint32_t raw);

#ifdef __cplusplus
}
#endif

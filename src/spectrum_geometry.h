/*
 *  SPDX-License-Identifier: LGPL-2.1-or-later
 *
 *  Xiegu X6200 LVGL GUI
 *
 *  The frequency window a spectrum-style view is drawn with: its centre and
 *  span. Published from the frame the view renders, so every overlay follows
 *  the same geometry as the spectrum and the waterfall.
 */

#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    int32_t center_hz;
    int32_t span_hz;
} spectrum_geometry_t;

typedef void (*spectrum_geometry_listener_t)(void);

/* Publish the geometry of the frame now being drawn. Must be called from the
 * LVGL thread (listeners run synchronously). A span of 0 is ignored. */
void spectrum_geometry_publish(int32_t center_hz, uint32_t span_hz);

/* Thread-safe snapshot; span_hz is 0 until a frame has been published. */
spectrum_geometry_t spectrum_geometry_get(void);

/* Map a frequency to a pixel in a view `width` wide, and back. Unclipped. */
int32_t spectrum_geometry_freq_to_x(const spectrum_geometry_t *geometry, int32_t freq_hz, int32_t width);
int32_t spectrum_geometry_x_to_freq(const spectrum_geometry_t *geometry, int32_t x, int32_t width);

/* Callbacks are called (on the publishing thread) when the geometry changes.
 * Subscribe and unsubscribe from the LVGL thread, during init. */
void spectrum_geometry_subscribe(spectrum_geometry_listener_t listener);
void spectrum_geometry_unsubscribe(spectrum_geometry_listener_t listener);

#ifdef __cplusplus
}
#endif

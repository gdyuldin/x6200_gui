/*
 *  SPDX-License-Identifier: LGPL-2.1-or-later
 *
 *  Xiegu X6200 LVGL GUI
 *
 *  Shared frequency geometry of the spectrum and the overlays drawn over it.
 */

#include "spectrum_geometry.h"

#include <atomic>

#define SPECTRUM_GEOMETRY_LISTENERS 8

static std::atomic<int32_t> latest_center_hz{0};
static std::atomic<int32_t> latest_span_hz{0};

static int32_t published_center_hz = 0;
static int32_t published_span_hz   = 0;

static spectrum_geometry_listener_t listeners[SPECTRUM_GEOMETRY_LISTENERS];

extern "C" void spectrum_geometry_publish(int32_t center_hz, uint32_t span_hz) {
    if (span_hz == 0 || span_hz > INT32_MAX) {
        return;
    }

    const int32_t span = (int32_t)span_hz;

    if (center_hz == published_center_hz && span == published_span_hz) {
        return;
    }

    published_center_hz = center_hz;
    published_span_hz   = span;
    latest_center_hz.store(center_hz, std::memory_order_release);
    latest_span_hz.store(span, std::memory_order_release);

    for (spectrum_geometry_listener_t &listener : listeners) {
        if (listener) {
            listener();
        }
    }
}

extern "C" spectrum_geometry_t spectrum_geometry_get(void) {
    spectrum_geometry_t geometry = {
        .center_hz = latest_center_hz.load(std::memory_order_acquire),
        .span_hz   = latest_span_hz.load(std::memory_order_acquire),
    };

    return geometry;
}

extern "C" int32_t spectrum_geometry_freq_to_x(const spectrum_geometry_t *geometry, int32_t freq_hz, int32_t width) {
    if (!geometry || geometry->span_hz <= 0 || width <= 0) {
        return 0;
    }

    const int64_t delta = (int64_t)freq_hz - geometry->center_hz;

    return (int32_t)(delta * width / geometry->span_hz) + width / 2;
}

extern "C" int32_t spectrum_geometry_x_to_freq(const spectrum_geometry_t *geometry, int32_t x, int32_t width) {
    if (!geometry || geometry->span_hz <= 0 || width <= 0) {
        return geometry ? geometry->center_hz : 0;
    }

    const int64_t delta = (int64_t)(x - width / 2) * geometry->span_hz / width;

    return geometry->center_hz + (int32_t)delta;
}

extern "C" void spectrum_geometry_subscribe(spectrum_geometry_listener_t listener) {
    if (!listener) {
        return;
    }

    for (spectrum_geometry_listener_t &slot : listeners) {
        if (slot == listener) {
            return;
        }
    }

    for (spectrum_geometry_listener_t &slot : listeners) {
        if (!slot) {
            slot = listener;
            return;
        }
    }
}

extern "C" void spectrum_geometry_unsubscribe(spectrum_geometry_listener_t listener) {
    for (spectrum_geometry_listener_t &slot : listeners) {
        if (slot == listener) {
            slot = nullptr;
            return;
        }
    }
}

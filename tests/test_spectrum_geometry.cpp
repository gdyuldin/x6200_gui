/*
 *  SPDX-License-Identifier: LGPL-2.1-or-later
 *
 *  Xiegu X6200 LVGL GUI
 *
 *  The shared frequency geometry of the spectrum views
 *  (src/spectrum_geometry.cpp): the frame centre and span an overlay is
 *  drawn with.
 */

#include <catch2/catch_test_macros.hpp>

#include <cstdlib>

extern "C" {
#include "spectrum_geometry.h"
}

static const int32_t VIEW_WIDTH = 800;

TEST_CASE("a frequency maps to its pixel around the frame centre", "[spectrum_geometry]") {
    const spectrum_geometry_t geometry = {14100000, 384000};

    CHECK(spectrum_geometry_freq_to_x(&geometry, 14100000, VIEW_WIDTH) == VIEW_WIDTH / 2);
    CHECK(spectrum_geometry_freq_to_x(&geometry, 14100000 - 192000, VIEW_WIDTH) == 0);
    CHECK(spectrum_geometry_freq_to_x(&geometry, 14100000 + 192000, VIEW_WIDTH) == VIEW_WIDTH);

    /* 100 kHz above the centre is a quarter of the half-span. */
    CHECK(spectrum_geometry_freq_to_x(&geometry, 14200000, VIEW_WIDTH) == 400 + 100000 * VIEW_WIDTH / 384000);
}

TEST_CASE("x and frequency are inverse mappings", "[spectrum_geometry]") {
    const spectrum_geometry_t geometry = {7050000, 96000};

    for (int32_t x = 0; x <= VIEW_WIDTH; x += 37) {
        const int32_t freq = spectrum_geometry_x_to_freq(&geometry, x, VIEW_WIDTH);
        CHECK(std::abs(spectrum_geometry_freq_to_x(&geometry, freq, VIEW_WIDTH) - x) <= 1);
    }

    CHECK(spectrum_geometry_x_to_freq(&geometry, VIEW_WIDTH / 2, VIEW_WIDTH) == geometry.center_hz);
    CHECK(spectrum_geometry_x_to_freq(&geometry, 0, VIEW_WIDTH) == geometry.center_hz - geometry.span_hz / 2);
}

TEST_CASE("an unpublished or empty geometry maps to the centre", "[spectrum_geometry]") {
    const spectrum_geometry_t none = {0, 0};

    CHECK(spectrum_geometry_freq_to_x(&none, 14100000, VIEW_WIDTH) == 0);
    CHECK(spectrum_geometry_x_to_freq(&none, 0, VIEW_WIDTH) == 0);

    const spectrum_geometry_t geometry = {14100000, 384000};

    CHECK(spectrum_geometry_freq_to_x(&geometry, 14100000, 0) == 0);
    CHECK(spectrum_geometry_x_to_freq(&geometry, 0, 0) == 14100000);
}

static int g_notifications;

static void count_notification(void) {
    g_notifications++;
}

TEST_CASE("publishing keeps the latest geometry and notifies once per change", "[spectrum_geometry]") {
    g_notifications = 0;
    spectrum_geometry_subscribe(count_notification);

    spectrum_geometry_publish(14100000, 384000);
    CHECK(g_notifications == 1);

    spectrum_geometry_publish(14100000, 384000);
    CHECK(g_notifications == 1);

    spectrum_geometry_publish(14100000, 192000);
    CHECK(g_notifications == 2);

    const spectrum_geometry_t geometry = spectrum_geometry_get();
    CHECK(geometry.center_hz == 14100000);
    CHECK(geometry.span_hz == 192000);

    /* A span of 0 is not a valid geometry: keep the previous one. */
    spectrum_geometry_publish(14200000, 0);
    CHECK(g_notifications == 2);

    spectrum_geometry_unsubscribe(count_notification);
    spectrum_geometry_publish(14300000, 96000);
    CHECK(g_notifications == 2);
    CHECK(spectrum_geometry_get().center_hz == 14300000);
}

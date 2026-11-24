/*
 * X6200 port layer: x6100_control gpio API -> x6200_control gpio.
 */

#pragma once

#include "aether_radio/x6100_control/api.h"
#include <aether_radio/x6200_control/low/gpio.h>

#define x6100_pin_wifi       x6200_pin_wifi
#define x6100_pin_usb        x6200_pin_usb
#define x6100_pin_light      x6200_pin_light
#define x6100_pin_morse_key  x6200_pin_morse_key
#define x6100_pin_bb_reset   x6200_pin_bb_reset

static inline bool x6100_gpio_init(void) {
    return x6200_gpio_init();
}

static inline void x6100_gpio_set(int pin, int value) {
    x6200_gpio_set(pin, value);
}

/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include <zephyr/drivers/led_strip.h>

/* Provided by rgb_underglow_reactive.c. */

/** Whether any key is lit, so the LEDs need power even if the layer is dark. */
bool zmk_rgb_reactive_is_active(void);
/** Blend ripples, then the glow of pressed keys, over the pixels of this half. */
void zmk_rgb_reactive_blend(struct led_rgb *pixels, struct led_rgb glow, struct led_rgb ripple);
/** Color of ripples for the output being typed on, 0xRRGGBB. */
uint32_t zmk_rgb_reactive_ripple_color(void);
/** Tell this half which output is being typed on; a change shows a ripple. */
void zmk_rgb_reactive_set_output(uint32_t output);

/* Provided by rgb_underglow.c. */

/** Whether the lights are on with an effect where pressed keys light up. */
bool zmk_rgb_underglow_glow_selected(void);
/** Whether that effect also sends out ripples. */
bool zmk_rgb_underglow_ripple_selected(void);
/** Draw the current pixels again. */
void zmk_rgb_underglow_redraw(void);
void zmk_rgb_set_ext_power(void);

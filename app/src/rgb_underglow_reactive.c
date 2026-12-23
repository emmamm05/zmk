/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

/*
 * Reactive glow on top of the per-layer underglow colors: a key lights up
 * while pressed and fades out once released, optionally sending a ripple out
 * over the keys around it. Only while USB supplies power, and each half of a
 * split keyboard shows its own keys.
 *
 * The listener only marks keys and wakes the work item; all levels are owned
 * by that item, on the low priority queue, so drawing can't delay key presses.
 */

#include <stdlib.h>
#include <string.h>

#include <zephyr/device.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>

#include <dt-bindings/zmk/rgb.h>

#include <zmk/behavior.h>
#include <zmk/endpoints.h>
#include <zmk/event_manager.h>
#include <zmk/events/battery_state_changed.h>
#include <zmk/events/endpoint_changed.h>
#include <zmk/events/position_state_changed.h>
#include <zmk/keymap.h>
#include <zmk/physical_layouts.h>
#include <zmk/rgb_underglow_layer.h>
#include <zmk/rgb_underglow_reactive.h>
#include <zmk/usb.h>
#include <zmk/workqueue.h>

#if IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)
#include <zmk/split/central.h>
#endif

#define NUM_PIXELS DT_PROP(DT_CHOSEN(zmk_underglow), chain_length)
#define FRAME_MS 25
#define LEVEL_MAX 255
#define FADE_STEP MAX(1, LEVEL_MAX * FRAME_MS / CONFIG_ZMK_RGB_UNDERGLOW_REACTIVE_FADE_MS)

static ATOMIC_DEFINE(held, NUM_PIXELS);
static ATOMIC_DEFINE(pressed, NUM_PIXELS); // since the last frame, even if already released
static uint8_t levels[NUM_PIXELS];
static uint8_t ripple_levels[NUM_PIXELS];
static atomic_t active;

bool zmk_rgb_reactive_is_active(void) { return atomic_get(&active); }

static uint8_t mix(uint8_t from, uint8_t to, uint8_t level) {
    return (from * (LEVEL_MAX - level) + to * level) / LEVEL_MAX;
}

static struct led_rgb mix_rgb(struct led_rgb from, struct led_rgb to, uint8_t level) {
    return (struct led_rgb){
        .r = mix(from.r, to.r, level),
        .g = mix(from.g, to.g, level),
        .b = mix(from.b, to.b, level),
    };
}

void zmk_rgb_reactive_blend(struct led_rgb *pixels, struct led_rgb glow, struct led_rgb ripple) {
    for (int i = 0; i < NUM_PIXELS; i++) {
        pixels[i] = mix_rgb(mix_rgb(pixels[i], ripple, ripple_levels[i]), glow, levels[i]);
    }
}

#if IS_ENABLED(CONFIG_ZMK_RGB_UNDERGLOW_RIPPLE)

// All distances are in hundredths of a key width, as in the physical layout.
#define RIPPLE_COUNT 6
#define RIPPLE_WIDTH 130

struct ripple {
    uint16_t age_ms; // RIPPLE_MS or more: free
    uint16_t distance[NUM_PIXELS];
};

static struct ripple ripples[RIPPLE_COUNT] = {
    [0 ... RIPPLE_COUNT - 1] = {.age_ms = CONFIG_ZMK_RGB_UNDERGLOW_RIPPLE_MS}};

// The output being typed on: a Bluetooth profile, or USB.
enum { OUTPUT_BT4 = 3, OUTPUT_USB, OUTPUT_COUNT };

static const uint32_t output_colors[OUTPUT_COUNT] = {
    CONFIG_ZMK_RGB_UNDERGLOW_RIPPLE_COLOR_BT1, CONFIG_ZMK_RGB_UNDERGLOW_RIPPLE_COLOR_BT2,
    CONFIG_ZMK_RGB_UNDERGLOW_RIPPLE_COLOR_BT3, CONFIG_ZMK_RGB_UNDERGLOW_RIPPLE_COLOR_BT4,
    CONFIG_ZMK_RGB_UNDERGLOW_RIPPLE_COLOR_USB,
};
static atomic_t current_output;
static atomic_t output_changed; // show a ripple for it in the next frame

uint32_t zmk_rgb_reactive_ripple_color(void) { return output_colors[atomic_get(&current_output)]; }

struct point {
    int16_t x, y;
};

// Center of the key above a pixel, turned like the thumb keys are. The C
// library has no sin(), and the series is exact enough for these angles.
static struct point pixel_center(int pixel) {
    struct zmk_physical_layout const *const *layouts;
    const int position = rgb_pixel_lookup(pixel);
    if (zmk_physical_layouts_get_list(&layouts) == 0 || position >= layouts[0]->keys_len) {
        return (struct point){0, 0};
    }

    const struct zmk_key_physical_attrs *key = &layouts[0]->keys[position];
    const float x = key->x + key->width / 2, y = key->y + key->height / 2;
    if (key->r == 0) {
        return (struct point){x, y};
    }
    const float a = key->r * (3.14159265f / 18000), a2 = a * a;
    const float sin_a = a * (1 - a2 / 6 * (1 - a2 / 20 * (1 - a2 / 42)));
    const float cos_a = 1 - a2 / 2 * (1 - a2 / 12 * (1 - a2 / 30));
    const float dx = x - key->rx, dy = y - key->ry;
    return (struct point){key->rx + dx * cos_a - dy * sin_a, key->ry + dx * sin_a + dy * cos_a};
}

static uint16_t distance_between(struct point a, struct point b) {
    const uint32_t square = (a.x - b.x) * (a.x - b.x) + (a.y - b.y) * (a.y - b.y);
    uint32_t root = 0;
    for (uint32_t bit = 1 << 11; bit > 0; bit >>= 1) {
        if ((root + bit) * (root + bit) <= square) {
            root += bit;
        }
    }
    return root;
}

static void ripple_start_at(struct point origin) {
    struct ripple *ripple = &ripples[0];
    for (int i = 1; i < RIPPLE_COUNT; i++) {
        if (ripples[i].age_ms > ripple->age_ms) {
            ripple = &ripples[i]; // a free one, or else the oldest
        }
    }
    for (int i = 0; i < NUM_PIXELS; i++) {
        ripple->distance[i] = distance_between(origin, pixel_center(i));
    }
    ripple->age_ms = 0;
}

static void ripple_start(int pixel) { ripple_start_at(pixel_center(pixel)); }

/** A ripple from the middle of this half, in the color of a new output. */
static void ripple_show_output_change(bool enabled) {
    if (!atomic_clear(&output_changed) || !enabled) {
        return;
    }
    int32_t x = 0, y = 0;
    for (int i = 0; i < NUM_PIXELS; i++) {
        const struct point center = pixel_center(i);
        x += center.x;
        y += center.y;
    }
    ripple_start_at((struct point){x / NUM_PIXELS, y / NUM_PIXELS});
}

/** Move every ripple on by a frame; false once none is left. */
static bool ripples_advance(bool enabled) {
    bool any = false;
    memset(ripple_levels, 0, sizeof(ripple_levels));
    for (int r = 0; r < RIPPLE_COUNT; r++) {
        struct ripple *ripple = &ripples[r];
        if (!enabled) {
            ripple->age_ms = CONFIG_ZMK_RGB_UNDERGLOW_RIPPLE_MS;
        }
        if (ripple->age_ms >= CONFIG_ZMK_RGB_UNDERGLOW_RIPPLE_MS) {
            continue;
        }
        any = true;
        ripple->age_ms += FRAME_MS;
        const int left = MAX(0, CONFIG_ZMK_RGB_UNDERGLOW_RIPPLE_MS - ripple->age_ms);
        const int front = ripple->age_ms * CONFIG_ZMK_RGB_UNDERGLOW_RIPPLE_RADIUS /
                          CONFIG_ZMK_RGB_UNDERGLOW_RIPPLE_MS;
        for (int i = 0; i < NUM_PIXELS; i++) {
            const int off = abs(ripple->distance[i] - front);
            if (off < RIPPLE_WIDTH) {
                const int level = LEVEL_MAX * (RIPPLE_WIDTH - off) / RIPPLE_WIDTH * left /
                                  CONFIG_ZMK_RGB_UNDERGLOW_RIPPLE_MS;
                ripple_levels[i] = MAX(ripple_levels[i], level);
            }
        }
    }
    return any;
}

#else

static void ripple_start(int pixel) {}
static void ripple_show_output_change(bool enabled) {}
static bool ripples_advance(bool enabled) { return false; }

#endif // IS_ENABLED(CONFIG_ZMK_RGB_UNDERGLOW_RIPPLE)

static void frame_work_cb(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(frame_work, frame_work_cb);

static void frame_work_cb(struct k_work *work) {
    const bool enabled = zmk_usb_is_powered() && zmk_rgb_underglow_glow_selected();
    const bool ripple = enabled && zmk_rgb_underglow_ripple_selected();
    const bool was_active = atomic_get(&active);
    bool lit = false;

    for (int i = 0; i < NUM_PIXELS; i++) {
        const bool hit = atomic_test_and_clear_bit(pressed, i);
        if (hit && ripple) {
            ripple_start(i);
        }
        if (!enabled) {
            levels[i] = 0;
        } else if (hit || atomic_test_bit(held, i)) {
            levels[i] = LEVEL_MAX;
        } else {
            levels[i] = levels[i] > FADE_STEP ? levels[i] - FADE_STEP : 0;
        }
        lit |= levels[i] > 0;
    }

    ripple_show_output_change(ripple);
    lit |= ripples_advance(ripple);

    if (!lit && !was_active) {
        return;
    }

    atomic_set(&active, lit);
    if (lit && !was_active) {
        zmk_rgb_set_ext_power(); // the layer itself may be dark, with the LEDs off
    }
    zmk_rgb_underglow_redraw();
    if (lit) {
        // Keeps an earlier time set by a key pressed during this frame.
        k_work_schedule_for_queue(zmk_workqueue_lowprio_work_q(), &frame_work, K_MSEC(FRAME_MS));
    } else {
        zmk_rgb_set_ext_power();
    }
}

static int reactive_listener(const zmk_event_t *eh) {
    const struct zmk_position_state_changed *ev = as_zmk_position_state_changed(eh);
    if (ev == NULL) {
        return ZMK_EV_EVENT_BUBBLE;
    }

    for (int i = 0; i < NUM_PIXELS; i++) {
        if (rgb_pixel_lookup(i) != ev->position) {
            continue;
        }
        atomic_set_bit_to(held, i, ev->state);
        if (ev->state) {
            atomic_set_bit(pressed, i);
            // Does nothing while fading: the next frame, at most 25 ms away, picks it up.
            k_work_schedule_for_queue(zmk_workqueue_lowprio_work_q(), &frame_work, K_NO_WAIT);
        }
        break;
    }
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(rgb_reactive, reactive_listener);
ZMK_SUBSCRIPTION(rgb_reactive, zmk_position_state_changed);

#if IS_ENABLED(CONFIG_ZMK_RGB_UNDERGLOW_RIPPLE)

void zmk_rgb_reactive_set_output(uint32_t output) {
    if (output >= OUTPUT_COUNT || atomic_set(&current_output, output) == output) {
        return;
    }
    atomic_set(&output_changed, true);
    k_work_schedule_for_queue(zmk_workqueue_lowprio_work_q(), &frame_work, K_NO_WAIT);
}

#if !IS_ENABLED(CONFIG_ZMK_SPLIT) || IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)

// Only this half knows the output. The other one is told on every change, and
// twice after it connects, as it may not be ready for commands the first time.
#define OUTPUT_SEND_DELAY K_SECONDS(2)
#define OUTPUT_RESEND_DELAY K_SECONDS(8)

static void output_send(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(output_work, output_send);
static atomic_t output_resend;

static void output_send(struct k_work *work) {
    const struct zmk_endpoint_instance selected = zmk_endpoints_selected();
    const uint32_t output = selected.transport == ZMK_TRANSPORT_USB
                                ? OUTPUT_USB
                                : MIN(selected.ble.profile_index, OUTPUT_BT4);
    zmk_rgb_reactive_set_output(output);

#if IS_ENABLED(CONFIG_ZMK_SPLIT)
    struct zmk_behavior_binding binding = {
        .behavior_dev = DEVICE_DT_NAME(DT_NODELABEL(rgb_ug)),
        .param1 = RGB_RIPPLE_OUTPUT_CMD,
        .param2 = output,
    };
    const struct zmk_behavior_binding_event event = {.timestamp = k_uptime_get()};
    for (int i = 0; i < ZMK_SPLIT_CENTRAL_PERIPHERAL_COUNT; i++) {
        zmk_split_central_invoke_behavior(i, &binding, event, true);
    }
#endif
    if (atomic_clear(&output_resend)) {
        k_work_schedule_for_queue(zmk_workqueue_lowprio_work_q(), &output_work,
                                  OUTPUT_RESEND_DELAY);
    }
}

static int output_listener(const zmk_event_t *eh) {
    k_timeout_t delay = K_NO_WAIT;
#if IS_ENABLED(CONFIG_ZMK_SPLIT_BLE_CENTRAL_BATTERY_LEVEL_FETCHING)
    // The other half's battery is read every time it connects.
    if (as_zmk_peripheral_battery_state_changed(eh)) {
        atomic_set(&output_resend, true);
        delay = OUTPUT_SEND_DELAY;
    }
#endif
    k_work_reschedule_for_queue(zmk_workqueue_lowprio_work_q(), &output_work, delay);
    return ZMK_EV_EVENT_BUBBLE;
}

// No event tells which output is used at startup if it is the default one.
static int output_init(void) {
    k_work_schedule_for_queue(zmk_workqueue_lowprio_work_q(), &output_work, OUTPUT_SEND_DELAY);
    return 0;
}
SYS_INIT(output_init, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);

ZMK_LISTENER(rgb_reactive_output, output_listener);
ZMK_SUBSCRIPTION(rgb_reactive_output, zmk_endpoint_changed);
#if IS_ENABLED(CONFIG_ZMK_SPLIT_BLE_CENTRAL_BATTERY_LEVEL_FETCHING)
ZMK_SUBSCRIPTION(rgb_reactive_output, zmk_peripheral_battery_state_changed);
#endif

#endif // !IS_ENABLED(CONFIG_ZMK_SPLIT) || IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)

#endif // IS_ENABLED(CONFIG_ZMK_RGB_UNDERGLOW_RIPPLE)
